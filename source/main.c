#include <dirent.h>
#include <stdio.h>
#include <string.h>

#include "console.h"
#include "ftp.h"
#include <errno.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdlib.h>
#include <unistd.h>

// only for mkdir, used when creating the "logs" directory
#include <sys/stat.h>

#include <switch.h>

#include "util.h"
#include "led.h"

#include "minIni.h"

/* Process heap. libnx implements the BSD socket pool with tmemCreate(), which
 * allocates the transfer memory with aligned_alloc() from THIS heap, so the
 * socket pool can never be larger than what fits in here. The old 0xA7000
 * (684 KB) heap capped the socket pool at about 512 KB and made the 1-2 MB
 * attempts fail inside socketInitialize with LibnxError_OutOfMemory
 * (2345-0002).
 *
 * Option 2 layout: 2.5 MB holds the 2 MB socket pool (sb_efficiency 8 x
 * (128 KB + 128 KB max)) plus 2 sessions at ~324 KB each (64 KB xfer + 256 KB stdio). */
#define HEAP_SIZE 0x2C0000

// We aren't an applet.
u32 __nx_applet_type = AppletType_None;
// We're a sysmodule and don't need multithreaded FS. Use 1 session instead of default 3.
u32 __nx_fs_num_sessions = 1;

// setup a fake heap
char fake_heap[HEAP_SIZE];

// we override libnx internals to do a minimal init
void __libnx_initheap(void)
{
    extern char* fake_heap_start;
    extern char* fake_heap_end;

    // setup newlib fake heap
    fake_heap_start = fake_heap;
    fake_heap_end = fake_heap + HEAP_SIZE;
}

// Sets up a service whose failure should not bring the whole sysmodule down
// (for example HID on a firmware revision that changed its interface). The
// error is logged when logging is enabled and the server keeps running.
static void tryService(const char* serviceName, Result rc)
{
    if (R_SUCCEEDED(rc))
        return;

    console_print(RED "service %s failed to initialize: 0x%08x\n" RESET, serviceName, rc);
}

// Sets up a service the FTP server cannot run without. A failure here is
// fatal: without these there is nothing to serve.
static void requireService(const char* serviceName, Result rc)
{
    if (R_FAILED(rc))
    {
        console_print(RED "required service %s failed to initialize: 0x%08x\n" RESET, serviceName, rc);
        fatalThrow(rc);
    }
}

// Turns on the diagnostic log before anything else in __appInit runs, so
// service setup and socket pool failures during startup are written to
// ftpd.log instead of being lost.
static void initDiagnosticLog(void)
{
    FILE* marker_file = fopen("sdmc:/config/sys-ftpd/logs/ftpd_log_enabled", "r");
    if (marker_file == NULL)
        return;

    should_log = 1;
    fclose(marker_file);

    mkdir("sdmc:/config/sys-ftpd/logs", 0700);
    unlink("sdmc:/config/sys-ftpd/logs/ftpd.log");
}

/* ---------------------------------------------------------------------------
 * Keeping the console awake during a transfer
 *
 * A sysmodule has no ISelfController, so it cannot call
 * appletSetAutoSleepDisabled(). The idle-detection service (idle:sys, hosted
 * by OMM since 14.0.0) does have a ReportUserIsActive command (#5) that resets
 * the auto-sleep timer, and applet's own ReportUserIsActive simply forwards
 * to it. It takes no input and changes no system settings, so it is safe to
 * call from a sysmodule: while a data transfer is running we report the user
 * as active every few seconds, which keeps the console (and Wi-Fi) awake.
 * ------------------------------------------------------------------------- */

static Service g_idleSysSrv;
static bool g_idleSysAvailable = false;
/*! [LED] transfer: -> blink the controller LED while data is moving */
static bool g_transfer_led_enabled = true;

static void keepAwakeInit(void)
{
    Result rc = smGetService(&g_idleSysSrv, "idle:sys");
    if (R_SUCCEEDED(rc))
    {
        g_idleSysAvailable = true;
        console_print(GREEN "idle:sys ready (keep-awake during transfers)\n" RESET);
    }
    else
    {
        console_print(YELLOW "idle:sys unavailable: 0x%08x (no keep-awake during transfers)\n" RESET, rc);
    }
}

static void keepAwakeExit(void)
{
    if (g_idleSysAvailable)
    {
        serviceClose(&g_idleSysSrv);
        g_idleSysAvailable = false;
    }
}

/*! Report the user as active: resets the auto-sleep idle counter.
 *  @returns true when the service accepted the command */
static bool keepAwakeReport(void)
{
    if (!g_idleSysAvailable)
        return false;

    Result rc = serviceDispatch(&g_idleSysSrv, 5); /* IPolicyManagerSystem::ReportUserIsActive */
    if (R_FAILED(rc))
    {
        console_print(RED "idle:sys ReportUserIsActive failed: 0x%08x\n" RESET, rc);
        return false;
    }
    return true;
}

void __appInit(void)
{
    requireService("sm", smInitialize());
    requireService("fs", fsInitialize());
    requireService("sdmc", fsdevMountSdmc());
    initDiagnosticLog();
    tryService("time", timeInitialize());
    tryService("hid", hidInitialize());
    tryService("hidsys", hidsysInitialize());
    tryService("set", setsysInitialize());
    SetSysFirmwareVersion fw;
    if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw)))
        hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
    setsysExit();
    keepAwakeInit();

    /* Socket buffers. Throughput measured on hardware is roughly
     * window / RTT, so the window sizes are what matter:
     *  - send: 2 KB initial, grows on demand up to 128 KB (download growth
     *    works on the send side)
     *  - receive: 64 KB initial, up to 128 KB. 64 KB initial already gives
     *    the same 34 Mbit/s upload that 96 KB does, and 64 KB keeps ~30
     *    sockets in the pool instead of ~20, so keep it at 64 KB.
     *  - max 128 KB both ways.
     * The registered transfer memory (the pool every socket draws its buffers
     * from) is sb_efficiency * (max tx + max rx) = 8 * 256 KB = 2 MB, and it
     * comes out of the process heap through libnx's tmemCreate(). Every
     * socket starts at 98 KB of the pool (96 KB rx + 2 KB tx), so 2 MB holds
     * about 20 sockets: around 10 back-to-back transfers before the pool has
     * to cool down.
     *
     * A closed socket's buffers are not returned to this pool for tens of
     * seconds, so a burst of transfers only lasts while the pool still has
     * room for the next socket (errno 105 / ENOBUFS otherwise). Each attempt
     * is a plain malloc of the transfer memory: if the heap or the kernel
     * refuses it, socketInitialize fails cleanly and the next smaller size is
     * tried. */
    static const SocketInitConfig socketInitConfigs[] = {
        /* 8 sets -> 2 MB */
        {
            .tcp_tx_buf_size = 0x800,
            .tcp_rx_buf_size = 0x10000,
            .tcp_tx_buf_max_size = 0x20000,
            .tcp_rx_buf_max_size = 0x20000,
            .udp_tx_buf_size = 0,
            .udp_rx_buf_size = 0,
            .sb_efficiency = 8,
            .num_bsd_sessions = 1,
            .bsd_service_type = BsdServiceType_Auto,
        },
        /* 4 sets -> 1 MB */
        {
            .tcp_tx_buf_size = 0x800,
            .tcp_rx_buf_size = 0x10000,
            .tcp_tx_buf_max_size = 0x20000,
            .tcp_rx_buf_max_size = 0x20000,
            .udp_tx_buf_size = 0,
            .udp_rx_buf_size = 0,
            .sb_efficiency = 4,
            .num_bsd_sessions = 1,
            .bsd_service_type = BsdServiceType_Auto,
        },
        /* 2 sets -> 512 KB (smallest, always fits the heap) */
        {
            .tcp_tx_buf_size = 0x800,
            .tcp_rx_buf_size = 0x10000,
            .tcp_tx_buf_max_size = 0x20000,
            .tcp_rx_buf_max_size = 0x20000,
            .udp_tx_buf_size = 0,
            .udp_rx_buf_size = 0,
            .sb_efficiency = 2,
            .num_bsd_sessions = 1,
            .bsd_service_type = BsdServiceType_Auto,
        },
    };

    Result socketInitResult = MAKERESULT(Module_Libnx, LibnxError_BadInput);
    for (size_t configIndex = 0; configIndex < sizeof(socketInitConfigs) / sizeof(socketInitConfigs[0]); ++configIndex)
    {
        socketInitResult = socketInitialize(&socketInitConfigs[configIndex]);
        if (R_SUCCEEDED(socketInitResult))
        {
            console_print(GREEN "socket pool: sb_efficiency %u (%u KB transfer memory)\n" RESET,
                          socketInitConfigs[configIndex].sb_efficiency,
                          socketInitConfigs[configIndex].sb_efficiency * 256);
            break;
        }
        console_print(YELLOW "socketInitialize (sb_efficiency %u) failed: 0x%08x, trying smaller pool\n" RESET,
                      socketInitConfigs[configIndex].sb_efficiency, socketInitResult);
    }
    /* A dead socket service must not take the console down with a fatal error
     * screen; log it and let main() finish quietly if nothing worked. */
    tryService("socket", socketInitResult);
    smExit();
}

void __appExit(void)
{
    keepAwakeExit();
    socketExit();
    hidsysExit();
    hidExit();
    timeExit();
    setsysExit();
    fsdevUnmountAll();
    fsExit();
}

static loop_status_t loop(loop_status_t (*callback)(void))
{
    loop_status_t status = LOOP_CONTINUE;
    bool transfer_keep_awake = false;
    bool previous_transfer_active = false;
    u64 last_keep_awake_tick = 0;

    while (true)
    {
        bool transfer_active = ftp_has_active_transfer();
        ftp_status_publish();

        /* Controller LED: fast blink while bytes move, back to the normal
         * connected pattern when the transfer finishes. Driven on state
         * changes only, because each LED pattern is a hid IPC call. */
        if (transfer_active != previous_transfer_active && g_transfer_led_enabled)
        {
            if (transfer_active)
                flash_led_transfer();
            else
                flash_led_transfer_done();
        }
        previous_transfer_active = transfer_active;

        /* While bytes are moving, tell the idle-detection service the user is
         * active at the start of the transfer and every 10 seconds after, so
         * auto-sleep cannot cut a long transfer (or Wi-Fi) off. */
        if (transfer_active)
        {
            u64 now = armGetSystemTick();
            if (!transfer_keep_awake || armTicksToNs(now - last_keep_awake_tick) >= 10000000000ULL)
            {
                if (keepAwakeReport() && !transfer_keep_awake)
                    console_print(GREEN "transfer active: keeping console awake via idle:sys\n" RESET);
                transfer_keep_awake = true;
                last_keep_awake_tick = now;
            }
        }
        else
        {
            transfer_keep_awake = false;
        }

        /* Poll at 2 ms while a transfer is moving data, 10 ms when idle. */
        svcSleepThread(transfer_active ? 100000L : 10000000L);
        status = callback();
        console_render();
        if (status != LOOP_CONTINUE)
            return status;
        if (isPaused())
            return LOOP_RESTART;
    }
    return LOOP_EXIT;
}

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;

    char buffer[100];
    ini_gets("Pause", "disabled:", "0", buffer, 100, CONFIGPATH);

    // Controller LED blink while a transfer is active ([LED] transfer:).
    char transfer_led_buffer[8];
    ini_gets("LED", "transfer:", "1", transfer_led_buffer, sizeof(transfer_led_buffer), CONFIGPATH);
    g_transfer_led_enabled = (transfer_led_buffer[0] == '1');

    // On-screen HUD toast while a transfer runs ([HUD] enabled:).
    char hud_buffer[8];
    ini_gets("HUD", "enabled:", "1", hud_buffer, sizeof(hud_buffer), CONFIGPATH);
    ftp_set_hud_enabled(hud_buffer[0] == '1');

    initPads();

    //Checks if pausing is disabled in the config file, in which case it skips the entire pause initialization
    if (strncmp(buffer, "1", 4) != 0)
    {
        // A failure here only disables the pause hotkey. The FTP server must
        // still start, so log the error instead of crashing the sysmodule.
        Result rc = pauseInit();
        if (R_FAILED(rc))
            console_print(RED "pause hotkey unavailable: 0x%08x\n" RESET, rc);
    }

    loop_status_t status = LOOP_RESTART;

    ftp_pre_init();
    bool first_attempt = true;
    while (status == LOOP_RESTART)
    {
        /* Do not spin rebuilding the listener after a restart request. */
        if (!first_attempt)
            svcSleepThread(1000000000L);
        first_attempt = false;

        while (isPaused())
        {
            svcSleepThread(1e+9);
        }

        /* initialize ftp subsystem */
        if (ftp_init() == 0)
        {
            /* ftp loop */
            status = loop(ftp_loop);

            /* done with ftp */
            ftp_exit();
        }
        else
            status = LOOP_EXIT;
    }
    ftp_post_exit();

    pauseExit();

    return 0;
}
