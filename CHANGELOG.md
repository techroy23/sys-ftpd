# Changelog

What changed in each version of this fork. Newest first.
Release downloads: https://github.com/techroy23/sys-ftpd/releases

## 1.1.1 - 2027-01-01

Everything here is about seeing a transfer while it runs. The server itself
(protocol, speed, stability) is unchanged from 1.1.0.

### Added

- Transfer status file. While a file transfer runs the sysmodule writes
  `sdmc:/config/sys-ftpd/status.bin` (448 bytes: active, upload flag, file
  size, bytes done, session bytes, smoothed speed, files done, files left,
  path, name) every 250 ms, plus once on start and stop. No IPC, either side
  works without the other.
- On-screen toast while a file moves (Ultrahand live notification, same look
  and font size as tailscale-nx's "Connected" toast): `sys-ftpd ·
  Downloading 45% · left 3` / full path / `[#####-----] 12.3/27.0 MB ·
  89.6 Mbps · ETA 12 s`. Rewritten about 3 times a second, a "Finished ...
  left 49 (1 done)" summary follows a batch 2 seconds after the last file,
  dismissed toasts stay down for the rest of the transfer.
- Overlay page `sys-ftpd.ovl` (Tesla / Ultrahand): state + percentage,
  progress bar, bytes done / total, speed, time left, files left, file name,
  full path, plus a HUD section with an On-screen toast switch. Built with
  ppkantorski/libultrahand, added as a git submodule in
  `ovl/lib/libultrahand`.
- `[HUD] enabled:=1|0` in `config.ini` (default on). Re-read every 2 seconds
  while running, so the page switch or a hand edit applies without a reboot.
- `CHANGELOG.md`, `INSTALL.md` and `BUILD.md`; README trimmed down to an
  overview.

### Changed

- Speeds are shown in Mbps (megabits per second, 1 Mbps = 1e6 bit/s) on the
  toast and the overlay page. File sizes stay in KB / MB / GB.
- Toast content is packed into three rows (title: state + percent + files
  left; path; bar + bytes + Mbps + ETA) because Ultrahand fixes the toast box
  at 448 px and the `.notify` format has no width setting.

### Fixed

- Toast vanishing mid-transfer on Ultrahand older than 2.7.0. Those builds
  ignore `"update"` and delete the file after its 5 second duration. sys-ftpd
  now checks `ovlmenu.ovl` for the live-notification key once per boot; on
  older Ultrahand it posts a fresh toast whenever the old one expires, and
  posts the closing summary as its own notification.
- Overlay page drawing over its own header (the custom element took the
  overlay frame's bounds instead of the content area). The page is laid out
  inside the 363 px content width now: text is measured and wraps or ends in
  `...`, nothing is clipped.
- Overlay page flickering to "sys-ftpd is not reporting": a failed read of
  `status.bin` (the sysmodule has the file open while rewriting it) now keeps
  the last sample on screen; the message only appears after 2.5 seconds
  without a readable sample.
- Toast summary always saying `0 done` (completion counters were read after
  the session stopped publishing). Uploads now clear the size field so a
  previous download's size cannot leak in.

## 1.1.0 - 2027-01-01

First release of this fork: sys-ftpd brought up to firmware 23.6.0 /
Atmosphère 1.12.3 with the stability and speed of Sphaira's bundled ftpsrv.

### Added

- Builds with libnx 4.12.0 (new `threadCreate` signature).
- Boots as a background sysmodule with a 2.75 MB heap holding a 2 MB BSD
  socket pool; falls back to 1 MB and 512 KB pools if the console refuses a
  size (no boot abort).
- Controller LED blink during transfers: `[LED] transfer:=1`.
- Console is kept awake while data moves via `idle:sys ReportUserIsActive`
  (no system setting changed).
- Listener rebuilds itself after 50 failed `accept()` calls, which is what
  recovers from sleep/wake without a reboot.
- Stalled data connections answer `425 can't open data connection` after 5
  seconds instead of hanging.
- Default port 5111 so it does not collide with Sphaira's FTP on 5000.
- Tailscale access with tailscale-nx: `mitm=homebrew,sys-ftpd`.

### Changed

- Socket options now match ftpsrv: `TCP_NODELAY` only, `shutdown()` then
  `close()`, 64 KB initial receive window, 128 KB maximum windows both ways,
  256 KB stdio write buffer, 64 KB transfer buffer, 0.1 ms poll while
  transferring.
- Logging opens and closes the log file per line and skips the write when
  `fopen` fails (the old code crashed for good once the log file could not be
  opened).
- A failed `accept()` or an unavailable optional service no longer takes the
  server or console down.
- Measured throughput (50 MB / 100 MB, interleaved with Sphaira's FTP on the
  same Wi-Fi): download 43 to 46 Mbit/s and 48 Mbit/s, upload 44 Mbit/s
  (Sphaira: 41 to 59, 49.5, 48). All transfers SHA-256 matched.

### Fixed

- Boot crash `2345-0002` (`LibnxError_OutOfMemory`) from socket pool setup on
  a too small heap.
- Upload speed stuck around 100 KB/s: `statvfs` ran on every 16 KB chunk.
- Server dying after the console slept.
- Burst of `451`/`425` errors from per socket 16 KB buffer settings.

## Before this fork

Upstream sys-ftpd (cathery/sys-ftpd, previously sys-ftpd-light) and the
original jakibaki/sys-ftpd did not build against libnx 4.12 and did not run on
firmware 23.6.0. For earlier history see the upstream repositories'
commit history.
