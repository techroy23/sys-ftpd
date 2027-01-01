/* sys-ftpd status overlay (Tesla / Ultrahand compatible .ovl)
 *
 * Reads sdmc:/config/sys-ftpd/status.bin, which the sysmodule rewrites while a
 * file transfer is running (see source/status.h), and draws a HUD page:
 *   state + percentage, progress bar, bytes done / total, speed, time left,
 *   files left, file name and full path.
 * Below it a toggle for the on-screen Ultrahand toast ([HUD] enabled: in
 * sdmc:/config/sys-ftpd/config.ini); the sysmodule re-reads that key every 2 s,
 * so flipping it here takes effect without a reboot.
 *
 * Built against ppkantorski/libultrahand (GPL-2.0), the expanded libtesla
 * that Ultrahand-Overlay loads. Neither side talks to the other over IPC:
 * the sysmodule only writes a 448-byte struct, so the overlay can be opened
 * or closed at any time and sys-ftpd keeps working with or without it.
 */
#define TESLA_INIT_IMPL
#include <tesla.hpp>

#include <switch.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>

#include "../../source/status.h"

namespace
{
constexpr uint64_t kPollIntervalNs = 100000000ULL; /* 10 Hz */
constexpr uint64_t kStaleAfterNs = 1500000000ULL;  /* no heartbeat for 1.5 s -> idle */
constexpr uint64_t kStatusMissingGraceNs = 2500000000ULL; /* unreadable this long -> 'not reporting' */
constexpr const char* kConfigPath = "sdmc:/config/sys-ftpd/config.ini";
constexpr u16 kHudBlockHeight = 270;

/* 4-bit RGBA colours (0..15 per channel), the format tsl::Color uses */
constexpr tsl::Color kWhite{0xF, 0xF, 0xF, 0xF};
constexpr tsl::Color kSoft{0xC, 0xC, 0xC, 0xF};
constexpr tsl::Color kIdle{0x9, 0x9, 0x9, 0xF};
constexpr tsl::Color kTrack{0x2, 0x2, 0x2, 0xF};
constexpr tsl::Color kAccent{0x3, 0xC, 0xF, 0xF}; /* cyan for downloads */
constexpr tsl::Color kUpload{0xF, 0xC, 0x6, 0xF}; /* amber for uploads */

/* Sizes in bytes (1 KB = 1024 B). With perSecond the value is a transfer
 * rate, shown in megabits per second instead (network convention:
 * 1 Mbps = 1000000 bit/s), e.g. 3.4 MB/s reads "28.5 Mbps". */
std::string humanBytes(uint64_t bytes, bool perSecond)
{
    char buffer[48];
    if (perSecond)
    {
        const double bits = (double)bytes * 8.0;
        if (bits < 1000.0)
            snprintf(buffer, sizeof(buffer), "%.0f bps", bits);
        else if (bits < 1000000.0)
            snprintf(buffer, sizeof(buffer), "%.0f Kbps", bits / 1000.0);
        else if (bits < 1000000000.0)
            snprintf(buffer, sizeof(buffer), "%.1f Mbps", bits / 1000000.0);
        else
            snprintf(buffer, sizeof(buffer), "%.2f Gbps", bits / 1000000000.0);
        return buffer;
    }
    if (bytes < 1024)
        snprintf(buffer, sizeof(buffer), "%llu B", (unsigned long long)bytes);
    else if (bytes < 1024ULL * 1024ULL)
        snprintf(buffer, sizeof(buffer), "%.0f KB", (double)bytes / 1024.0);
    else if (bytes < 1024ULL * 1024ULL * 1024ULL)
        snprintf(buffer, sizeof(buffer), "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    else
        snprintf(buffer, sizeof(buffer), "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    return buffer;
}

std::string humanTime(uint64_t seconds)
{
    char buffer[48];
    if (seconds < 60)
        snprintf(buffer, sizeof(buffer), "%llu s", (unsigned long long)seconds);
    else if (seconds < 3600)
        snprintf(buffer, sizeof(buffer), "%llu min %llu s", (unsigned long long)(seconds / 60), (unsigned long long)(seconds % 60));
    else
        snprintf(buffer, sizeof(buffer), "%llu h %llu min", (unsigned long long)(seconds / 3600), (unsigned long long)((seconds % 3600) / 60));
    return buffer;
}

/* ---- config.ini: [HUD] enabled: ---- */

std::string readConfigText()
{
    std::string text;
    if (FILE* fp = fopen(kConfigPath, "rb"); fp != NULL)
    {
        char buffer[512];
        size_t got;
        while ((got = fread(buffer, 1, sizeof(buffer), fp)) > 0)
            text.append(buffer, got);
        fclose(fp);
    }
    return text;
}

bool readHudEnabled()
{
    const std::string text = readConfigText();
    bool inHud = false;
    size_t pos = 0;
    while (pos < text.size())
    {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos)
            end = text.size();
        std::string line = text.substr(pos, end - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.pop_back();
        size_t first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t'))
            ++first;
        if (first < line.size() && line[first] == '[')
            inHud = line.compare(first, 5, "[HUD]") == 0;
        else if (inHud && line.compare(first, 7, "enabled") == 0)
        {
            const size_t eq = line.find('=', first);
            if (eq != std::string::npos)
            {
                size_t v = eq + 1;
                while (v < line.size() && (line[v] == ' ' || line[v] == '\t'))
                    ++v;
                return v < line.size() && (line[v] == '1' || line[v] == 't' || line[v] == 'T' || line[v] == 'y' || line[v] == 'Y');
            }
        }
        pos = end + 1;
    }
    return true; /* missing section/key: default on */
}

/* Rewrites only the [HUD] enabled: value; every other line stays as it was.
 * Adds the section at the end when it is missing. */
bool writeHudEnabled(bool enabled)
{
    const std::string text = readConfigText();
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= text.size())
    {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos)
            end = text.size();
        std::string line = text.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!(pos == text.size() && line.empty()))
            lines.push_back(line);
        if (end >= text.size())
            break;
        pos = end + 1;
    }

    bool inHud = false;
    bool done = false;
    for (std::string& line : lines)
    {
        size_t first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t'))
            ++first;
        if (first < line.size() && line[first] == '[')
        {
            inHud = line.compare(first, 5, "[HUD]") == 0;
            continue;
        }
        if (inHud && !done && line.compare(first, 7, "enabled") == 0)
        {
            const size_t eq = line.find('=', first);
            if (eq != std::string::npos)
            {
                line = line.substr(0, eq + 1) + (enabled ? "1" : "0");
                done = true;
            }
        }
    }
    if (!done)
    {
        lines.push_back("[HUD]");
        lines.push_back(std::string("enabled:=") + (enabled ? "1" : "0"));
    }

    std::string out;
    for (const std::string& line : lines)
    {
        out += line;
        out += "\n";
    }
    FILE* fp = fopen(kConfigPath, "wb");
    if (fp == NULL)
        return false;
    fwrite(out.data(), 1, out.size(), fp);
    fclose(fp);
    return true;
}

/* ---- text measuring / fitting ---- */

s32 textWidth(tsl::gfx::Renderer* renderer, const std::string& text, u32 size)
{
    return (s32)renderer->drawString(text, false, 0, 0, size, tsl::style::color::ColorTransparent).first;
}

/* Text shortened with "..." until it fits maxWidth pixels. */
std::string fitText(tsl::gfx::Renderer* renderer, const std::string& text, u32 size, s32 maxWidth)
{
    if (maxWidth <= 0)
        return "";
    if (textWidth(renderer, text, size) <= maxWidth)
        return text;
    std::string cut = text;
    while (cut.size() > 1 && textWidth(renderer, cut + "...", size) > maxWidth)
        cut.pop_back();
    return cut + "...";
}

/* Word-wraps into at most maxLines lines that fit maxWidth pixels. The last
 * line is cut with "..." when the text does not fit completely. */
std::vector<std::string> wrapText(tsl::gfx::Renderer* renderer, const std::string& text, u32 size, s32 maxWidth, size_t maxLines)
{
    std::vector<std::string> lines;
    std::string current;
    size_t i = 0;
    while (i < text.size() && lines.size() < maxLines)
    {
        size_t j = text.find(' ', i);
        if (j == std::string::npos)
            j = text.size();
        std::string word = text.substr(i, j - i);
        if (word.empty())
        {
            i = j + 1;
            continue;
        }
        std::string candidate = current.empty() ? word : current + " " + word;
        if (textWidth(renderer, candidate, size) <= maxWidth)
        {
            current = candidate;
            i = j + 1;
            continue;
        }
        if (!current.empty())
        {
            lines.push_back(current);
            current.clear();
            if (lines.size() >= maxLines)
                break;
            continue; /* retry the word on the next line */
        }
        /* a single word wider than the line: hard cut it */
        std::string cut;
        for (char c : word)
        {
            if (!cut.empty() && textWidth(renderer, cut + c, size) > maxWidth)
                break;
            cut += c;
        }
        lines.push_back(cut);
        i += cut.size();
    }
    if (i < text.size())
    {
        if (!lines.empty())
            lines.back() = fitText(renderer, lines.back() + "...", size, maxWidth);
        else
            lines.push_back(fitText(renderer, text, size, maxWidth));
    }
    else if (!current.empty())
    {
        lines.push_back(current);
    }
    return lines;
}
} // namespace

/* The status block, placed inside a tsl::elm::List (so the page can scroll and
 * carry a focusable toggle under it). The overlay framebuffer is Tesla's
 * 448x720 column, the list is 363 px wide: all text is measured against that
 * width and wraps or gets "...". List::layout() gives every item its x, y,
 * width and height, so layout() here keeps those bounds as they are. */
class TransferHud : public tsl::elm::Element
{
public:
    TransferHud()
    {
        this->m_isItem = false;
        showIdle("No transfer running", "Start a transfer with your FTP client and this page follows it live.");
    }

    void showIdle(const std::string& title, const std::string& hint)
    {
        m_active = false;
        m_progress = 0.0f;
        m_state = title;
        m_hint = hint;
        m_percent.clear();
        m_amount.clear();
        m_speed.clear();
        m_eta.clear();
        m_files.clear();
        m_name.clear();
        m_path.clear();
    }

    void showTransfer(const sysftpd_transfer_status_t& st)
    {
        m_active = true;
        m_upload = st.is_upload != 0;
        m_state = m_upload ? "Uploading" : "Downloading";

        const bool haveSize = st.file_size > 0;
        m_progress = haveSize ? (float)((double)st.file_done / (double)st.file_size) : 0.0f;
        if (m_progress > 1.0f)
            m_progress = 1.0f;
        m_progress = std::round(m_progress * 200.0f) / 200.0f; /* half-percent steps: no jitter */

        if (haveSize)
        {
            m_percent = std::to_string((int)(m_progress * 100.0f)) + "%";
            m_amount = humanBytes(st.file_done, false) + " / " + humanBytes(st.file_size, false);
            if (st.speed_bytes_per_sec > 0 && st.file_done < st.file_size)
                m_eta = "time left " + humanTime((st.file_size - st.file_done) / st.speed_bytes_per_sec);
            else
                m_eta = "time left -";
        }
        else
        {
            m_percent.clear(); /* uploads: no total size known over FTP */
            m_amount = humanBytes(st.file_done, false) + " sent";
            m_eta.clear();
        }

        m_speed = st.speed_bytes_per_sec > 0 ? humanBytes(st.speed_bytes_per_sec, true) : std::string("-");

        if (st.files_left == SYSFTPD_FILES_UNKNOWN)
            m_files = "files left unknown (" + std::to_string(st.files_done) + " done)";
        else
            m_files = "files left " + std::to_string(st.files_left) + " (" + std::to_string(st.files_done) + " done)";

        m_name = st.name[0] != '\0' ? std::string(st.name) : std::string("(unnamed)");
        m_path = st.path[0] != '\0' ? std::string(st.path) : std::string("-");
    }

    virtual tsl::elm::Element* requestFocus(tsl::elm::Element*, tsl::FocusDirection) override
    {
        return nullptr;
    }

    virtual void layout(u16, u16, u16, u16) override
    {
        /* List::layout() already set our bounds; keep them */
    }

    virtual void draw(tsl::gfx::Renderer* renderer) override
    {
        const s32 left = this->getX();
        const s32 width = this->getWidth();
        const s32 right = left + width;
        s32 cursor = this->getY() + 4;

        if (!m_active)
        {
            (void)renderer->drawString(fitText(renderer, m_state, 22, width), false, left, cursor + 22, 22, kWhite);
            cursor += 38;
            for (const std::string& line : wrapText(renderer, m_hint, 16, width, 4))
            {
                (void)renderer->drawString(line, false, left, cursor + 16, 16, kIdle);
                cursor += 23;
            }
            return;
        }

        const tsl::Color accent = m_upload ? kUpload : kAccent;

        /* row 1: state on the left, percentage on the right */
        (void)renderer->drawString(m_state, false, left, cursor + 22, 22, accent);
        if (!m_percent.empty())
            (void)renderer->drawString(m_percent, false, right - textWidth(renderer, m_percent, 22), cursor + 22, 22, accent);
        cursor += 32;

        /* progress bar across the list width */
        const s32 barHeight = 16;
        renderer->drawRoundedRectSingleThreaded(left, cursor, width, barHeight, barHeight / 2, kTrack);
        if (m_progress > 0.0f)
        {
            s32 filled = (s32)((float)width * m_progress);
            if (filled < barHeight)
                filled = barHeight;
            renderer->drawRoundedRectSingleThreaded(left, cursor, filled, barHeight, barHeight / 2, accent);
        }
        cursor += barHeight + 22;

        /* row 2: bytes on the left, speed on the right */
        (void)renderer->drawString(m_amount, false, left, cursor, 18, kWhite);
        (void)renderer->drawString(m_speed, false, right - textWidth(renderer, m_speed, 18), cursor, 18, kSoft);
        cursor += 26;

        /* rows 3/4: time left and files left, one per row so nothing clips */
        if (!m_eta.empty())
        {
            (void)renderer->drawString(m_eta, false, left, cursor, 16, kSoft);
            cursor += 22;
        }
        (void)renderer->drawString(fitText(renderer, m_files, 16, width), false, left, cursor, 16, kSoft);
        cursor += 32;

        /* file name and full path */
        (void)renderer->drawString("FILE", false, left, cursor, 13, kIdle);
        cursor += 6;
        (void)renderer->drawString(fitText(renderer, m_name, 20, width), false, left, cursor + 20, 20, kWhite);
        cursor += 30;
        (void)renderer->drawString("PATH", false, left, cursor, 13, kIdle);
        cursor += 6;
        for (const std::string& line : wrapText(renderer, m_path, 14, width, 2))
        {
            (void)renderer->drawString(line, false, left, cursor + 14, 14, kSoft);
            cursor += 20;
        }
    }

private:
    bool m_active = false;
    bool m_upload = false;
    float m_progress = 0.0f;
    std::string m_state;
    std::string m_hint;
    std::string m_percent;
    std::string m_amount;
    std::string m_speed;
    std::string m_eta;
    std::string m_files;
    std::string m_name;
    std::string m_path;
};

class HudGui : public tsl::Gui
{
public:
    HudGui() {}

    virtual tsl::elm::Element* createUI() override
    {
        auto* frame = new tsl::elm::OverlayFrame("sys-ftpd", "FTP transfer status");
        auto* list = new tsl::elm::List();

        m_hud = new TransferHud();
        list->addItem(m_hud, kHudBlockHeight);

        list->addItem(new tsl::elm::CategoryHeader("HUD"), 33);

        m_hudToggle = new tsl::elm::ToggleListItem("On-screen toast", readHudEnabled());
        m_hudToggle->setStateChangedListener([](bool state) { writeHudEnabled(state); });
        list->addItem(m_hudToggle, tsl::style::ListItemDefaultHeight);

        frame->setContent(list);
        return frame;
    }

    virtual void update() override
    {
        if (m_hud == nullptr)
            return;

        const uint64_t now_ns = armTicksToNs(armGetSystemTick());
        if (now_ns - m_lastPollNs < kPollIntervalNs)
            return;
        m_lastPollNs = now_ns;

        sysftpd_transfer_status_t st;
        bool read_ok = false;
        if (FILE* fp = fopen(SYSFTPD_STATUS_PATH_SDMC, "rb"); fp != NULL)
        {
            read_ok = fread(&st, sizeof(st), 1, fp) == 1;
            fclose(fp);
        }
        const bool valid = read_ok && st.magic == SYSFTPD_STATUS_MAGIC && st.version == SYSFTPD_STATUS_VERSION;

        /* sysftpd rewrites status.bin every 250 ms (open, write, close). If this
         * poll falls inside that window the file refuses to open for a moment;
         * Horizon also refuses stat on a file being written. So a failed read
         * is not news: keep showing the last sample and only say "not
         * reporting" once the file has stayed unreadable for a couple of
         * seconds (or never was readable since the page opened). */
        if (!valid)
        {
            if (!m_haveStatus || now_ns - m_lastStatusOkNs > kStatusMissingGraceNs)
            {
                m_haveStatus = false;
                m_hud->showIdle("sys-ftpd is not reporting", "Status file unreadable: sys-ftpd may not be running, or no transfer has happened since boot.");
            }
            return;
        }
        m_haveStatus = true;
        m_lastStatusOkNs = now_ns;

        const bool stale = now_ns > st.written_tick_ns && (now_ns - st.written_tick_ns) > kStaleAfterNs;
        if (st.active == 0 || stale)
        {
            if (st.active != 0)
                m_hud->showIdle("Transfer stopped", "Status is stale: the sysmodule stopped reporting.");
            else
                m_hud->showIdle("No transfer running", "Start a transfer with your FTP client and this page follows it live.");
            return;
        }

        m_hud->showTransfer(st);
    }

private:
    TransferHud* m_hud = nullptr;
    tsl::elm::ToggleListItem* m_hudToggle = nullptr;
    uint64_t m_lastPollNs = 0;
    uint64_t m_lastStatusOkNs = 0; /* last successful read of status.bin */
    bool m_haveStatus = false;
};

class SysftpdOverlay : public tsl::Overlay
{
public:
    virtual std::unique_ptr<tsl::Gui> loadInitialGui() override
    {
        return initially<HudGui>();
    }
};

int main(int argc, char** argv)
{
    return tsl::loop<SysftpdOverlay>(argc, argv);
}
