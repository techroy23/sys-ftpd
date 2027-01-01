# sys-ftpd

A lightweight FTP server for the Nintendo Switch that runs in the background as a system module (sysmodule). It keeps running while you play games, so you can browse, copy and delete files on the SD card from any computer on the same network.

This fork (version 1.1.1) is built for current firmware: tested on firmware 23.6.0 with Atmosphère 1.12.3 and libnx 4.12.0.

Program ID: **420000000000000E**

## What is new in 1.1.1

- New overlay page `sys-ftpd.ovl` (copy it to `/switch/.overlays/`): a live transfer HUD with state + percentage, progress bar, bytes done / total, speed, time left, files left, file name and full path. It also carries the On-screen toast toggle.
- On-screen HUD toast while a transfer runs. Ultrahand shows it over any screen, no menu to open (live notification, same look and font size as tailscale-nx's "Connected" toast). Needs Ultrahand 2.7.0 or newer for in-place updates; on older builds a fresh toast is posted whenever the old one times out, so the HUD stays up for the whole transfer.
- New `[HUD] enabled:=1` config key to turn the toast on or off, plus an On-screen toast toggle on the overlay page. sys-ftpd re-reads the key every 2 seconds, so toggling applies without rebooting.
- Transfer speeds are shown in Mbps (megabits per second); sizes stay in KB / MB / GB.
- The overlay page is built with ppkantorski/libultrahand (the libtesla Ultrahand uses), vendored as a git submodule under `ovl/lib/libultrahand`. Details in "Transfer status overlay (.ovl)" below.

## What was new in 1.1.0


- Builds and boots on firmware 23.6.0 / Atmosphère 1.12.3 (libnx 4.12.0, new `threadCreate` signature).
- Fixed the boot crash `2345-0002` (`LibnxError_OutOfMemory`). The BSD socket pool is allocated from the sysmodule heap, and the heap was too small for the pool. The heap is now 2.75 MB and holds a 2 MB pool, with automatic fallback to 1 MB and 512 KB pools if the console refuses a size.
- Fixed a data abort when the diagnostic log file could not be opened (`console_print` no longer touches `stdout`/`stderr`).
- A failed `accept()` no longer stops the server. It keeps serving other clients, and after a real sleep/wake break it rebuilds the listener instead of exiting.
- Stalled data connections now answer `425 can't open data connection` after 5 seconds instead of hanging until the client times out.
- Much faster transfers, close to Sphaira's FTP (see Performance below).
- The controller LED blinks while a data transfer is running. Turn it off with `transfer:=0` in `[LED]`.
- The console is kept awake while a data transfer is running (via the `idle:sys` service, no settings changed).
- Default port is now **5111** so it does not collide with Sphaira / ftpsrv on port 5000.
- Works over Tailscale with sister module `tailscale-nx` (`mitm=homebrew,sys-ftpd`).

## Requirements

- Nintendo Switch with Atmosphère CFW (tested: Atmosphère 1.12.3, firmware 23.6.0).
- Any FTP client on your computer (FileZilla, WinSCP, Cyberduck, or the `ftp` command).
- Only for building: devkitPro with devkitA64 and libnx 4.12.0.

## Install

1. Build the project (see Building) or download a release zip.
2. Copy the `atmosphere` and `config` folders from `out/` to the root of the SD card. Merge with the folders already there.
3. Open `sdmc:/config/sys-ftpd/config.ini` and set `user:=` and `password:=`.
   - Or set `anonymous:=1` to let anyone on your network in without a password. Do not do this on a network you do not trust.
4. Reboot the console into CFW. The sysmodule starts automatically at boot, because `flags/boot2.flag` is part of the install.
5. Connect from your computer:
   - Find the console IP in System Settings -> Internet -> Connection Status (looks like `192.168.1.23`).
   - In your FTP client connect to that IP on port `5111`, with the username and password from `config.ini`.

Installed files:

| File | Purpose |
|---|---|
| `/atmosphere/contents/420000000000000E/exefs.nsp` | the server itself |
| `/atmosphere/contents/420000000000000E/toolbox.json` | title metadata (name and version shown by homebrew tools) |
| `/atmosphere/contents/420000000000000E/flags/boot2.flag` | tells Atmosphère to start the sysmodule at boot |
| `/config/sys-ftpd/config.ini` | settings |
| `/config/sys-ftpd/logs/ftpd.log` | diagnostic log, only written when logging is enabled |

## Configuration

Everything lives in `sdmc:/config/sys-ftpd/config.ini`:

```ini
[User]
user:=jeremy
# user:=abcd -> login username

[Password]
password:=ilovecars
# password:=xyz123 -> login password

[Port]
port:=5111
# port:=5111 -> listen on port 5111 (the console's IP address)
# 5111 is the default so it does not collide with Sphaira / ftpsrv on 5000.

[Anonymous]
anonymous:=0
# anonymous:=1 -> anyone can connect without a password (dangerous)
# anonymous:=0 -> only the correct username + password above can connect

[Pause]
disabled:=0
keycombo:=PLUS+MINUS+X
# disabled:=1 -> the pause hotkey does nothing
# disabled:=0 -> pressing the key combo pauses/resumes the server (default)
# keycombo:=... -> up to 8 keys, separated by '+' or ' '.
#   valid keys: A, B, X, Y, LS, RS, L, R, ZL, ZR, PLUS, MINUS, DLEFT, DUP, DRIGHT, DDOWN

[LED]
led:=1
transfer:=1
# led:=1 -> LED flashes when a client connects (default)
# led:=0 -> no LED flash on connect
# transfer:=1 -> LED blinks while a data transfer is running (default)
# transfer:=0 -> no LED blink during transfers

[HUD]
enabled:=1
# enabled:=1 -> Ultrahand shows an on-screen toast while a data transfer runs (default)
# enabled:=0 -> no on-screen toast (the overlay page still shows the transfer)
```

## Features in detail

### Pause hotkey

Press `PLUS + MINUS + X` on the controller to pause the server and again to resume it. The combination is configurable in `[Pause]` and can be disabled with `disabled:=1`.

### LED feedback

- `[LED] led:=1` flashes the controller LED when a client connects and when it disconnects.
- `[LED] transfer:=1` blinks the LED quickly while a data transfer is running and returns to the normal breathing pattern when it stops. This is only sent when the transfer starts and when it ends, so it costs nothing during the transfer.

Both use `hidsysSetNotificationLedPattern`, so they apply to whatever controller has a notification LED (Pro Controller home LED, Joy-Con). On a Switch Lite there is no LED and the call is simply ignored.

### Keeping the console awake

A system module cannot call `appletSetAutoSleepDisabled()` because that belongs to the applet manager and only apps (Sphaira, games) get it. sys-ftpd instead uses the `idle:sys` service (part of OMM since firmware 14.0.0): while a data transfer is running it sends `ReportUserIsActive` (command 5) when the transfer starts and every 10 seconds after that. That resets the auto-sleep idle counter just like a button press would, without changing any system setting. When no transfer runs, nothing is sent and the console sleeps normally.

### Sleep and wake

If the console sleeps anyway (for example while the server is idle), the network sockets break. On wake the listener's `accept()` fails with `ECONNABORTED`; the server counts those failures, rebuilds the listen socket after 50 failures, and comes back by itself. No reboot is needed. Seen in `ftpd.log`:

```
accept: 113 Software caused connection abort (1)
accept: 113 Software caused connection abort (26)
listener stopped accepting, rebuilding it
exiting ftp server
Waiting for socketExit()...
```

### Access over Tailscale

Install [tailscale-nx](https://github.com/UnderwaterOverground/tailscale-nx) and set `mitm=homebrew,sys-ftpd` in `sdmc:/config/tailscale-nx/config.ini`, then reboot. tailscale-nx takes over sys-ftpd's sockets at boot, so the server is also reachable at the console's tailnet address or hostname (`ftp://nintendo-switch:5111` by default), besides the local network. No sys-ftpd settings need changing: the listen socket already binds all interfaces, and PASV replies use the address the client connected to.

## Transfer status overlay (.ovl)

Two ways to see a transfer: a toast that shows up on its own, and a page you open when you want the details.

### On-screen toast while a transfer runs (Ultrahand notifications)

No menu to open. Ultrahand draws a toast over whatever is on screen when a `.notify` file appears in `sdmc:/config/ultrahand/notifications/`. While a file transfer runs, sys-ftpd posts a live one (font 18, dark Ultrahand frame, same look as tailscale-nx's "Connected" toast) and rewrites it about three times a second:

```
sys-ftpd · Downloading 45% · left 3          (title, bold)
/switch/file.nsp                             (full path, carries the name)
[#####-----] 12.3/27.0 MB · 89.6 Mbps · ETA 12 s
```
Ultrahand fixes the toast box at 448 px wide (NOTIF_WIDTH), and the .notify format has no width key, so the fields are packed into these three rows instead of more lines. Uploads show `sys-ftpd · Uploading · left 3` with the bytes sent and speed on row 3 (FTP never reports the size of an upload before it ends).

Speeds are shown in megabits per second (Mbps = 1e6 bit/s, the network convention); sizes stay in bytes (KB/MB/GB, 1024-based).

Live updates need Ultrahand 2.7.0 or newer (older builds ignore `"update"` and time the toast out after its 5 s).
sys-ftpd checks its `ovlmenu.ovl` for the live-notification key; on an older Ultrahand it simply posts a fresh toast with the current numbers whenever the old one has timed out, so the HUD stays on screen for the whole transfer.
When the transfer ends it is rewritten once with a summary ("Finished file.nsp"), and Ultrahand times it out after five seconds. Dismiss it by hand and sys-ftpd stops updating it until the next transfer. If `/config/ultrahand/notifications` does not exist (Ultrahand not installed) or notifications are muted in Ultrahand, nothing is written that Ultrahand would show. The toast follows the official format documented in `ovl/lib/libultrahand/NOTIFICATIONS.md` ("update" live notifications).

### Turning the HUD off

Two ways, both changing the same key in `sdmc:/config/sys-ftpd/config.ini`:

- On the overlay page: focus **On-screen toast** under the HUD heading and press A to flip it On/Off. The sysmodule re-reads the key every 2 seconds, so the change applies without rebooting (an active toast is taken down at once, and comes back if you flip it on again mid-transfer).
- By hand, in `config.ini`:

```
[HUD]
enabled:=1
```

`enabled:=1` (default) shows the toast while a transfer runs; `enabled:=0` turns the toast off entirely. The overlay page's status block is unaffected.

### Overlay page for details


An optional Tesla / Ultrahand overlay shows what the server is doing while a file moves:

- state (downloading from the console or uploading to it)
- progress bar and percentage
- bytes done / total
- file name and full path
- speed
- estimated time left
- files left (estimated from the last directory listing the client fetched, plus the files already finished)

Install: copy `sys-ftpd.ovl` to `/switch/.overlays/sys-ftpd.ovl` on the SD card, then open it from your overlay menu (Ultrahand or Tesla Menu, usually L + Down + Select). The page is laid out for Tesla's 448x720 overlay column (that is how wide Ultrahand draws overlays), so text wraps or is shortened with `...` to fit that width.

How it works: while a file transfer is running, the sysmodule writes `sdmc:/config/sys-ftpd/status.bin` (a small fixed record, see `source/status.h`) every 250 ms, plus once when the transfer starts and once when it stops. The overlay reads that file 10 times a second and draws the HUD. There is no IPC between the two, so the overlay can be opened or closed at any time and sys-ftpd keeps serving without it.

Build: from the `ovl` folder with devkitPro installed, run `make`. Output is `ovl/out/switch/.overlays/sys-ftpd.ovl`. The overlay is built with `ppkantorski/libultrahand`, vendored as a git submodule in `ovl/lib/libultrahand`.

Limits worth knowing: FTP does not tell the server how big an upload (STOR) will be, so for uploads the total says unknown and the bar follows the bytes actually written. `files left` is an estimate from the last listing the client pulled in this session; clients that list lazily can make it jump.

## Performance

Measured on firmware 23.6.0 against Sphaira's own FTP (which runs `ftpsrv` inside the Sphaira app) over the same Wi-Fi, 50 MB and 100 MB files, interleaved runs so both see the same network conditions:

| Test | sys-ftpd | Sphaira FTP |
|---|---|---|
| Download 50 MB | 43 to 46 Mbit/s | 41 to 59 Mbit/s |
| Download 100 MB | 48 Mbit/s | 49.5 Mbit/s |
| Upload 50 MB | 44 Mbit/s | 48 Mbit/s |

Runs vary by about 20% because of Wi-Fi, and a 100 MB transfer is faster on average than a 50 MB one. All test files were checked with SHA-256 after transfer, and every download and upload matched.

Why the numbers are what they are (short version):

- Downloads are limited by the socket send window. The 2 KB initial send buffer grows on demand, so raising the ceiling to 128 KB is what took downloads from 37 to 44-48 Mbit/s.
- Uploads are limited by how the data gets written to the SD card. Each stdio flush is one synchronous `fsFileWrite`, so the bigger the flush buffer, the fewer calls: 32 KB buffer gave 24 Mbit/s, 64 KB gave 32, 128 KB gave 40, 256 KB gave 44 Mbit/s. Raising the receive window past 64 KB did nothing.
- Memory stays small: `sb_efficiency 8` with 128 KB maximum buffers both ways registers a 2 MB pool inside a 2.75 MB heap (ELF bss 2.84 MB).

Each socket takes its buffers from the pool when it is opened, and a closed socket's buffers come back a few seconds later. A fast burst of many back-to-back transfers can empty the 2 MB pool; the server then answers `425 can't open data connection` until the pool has room again, usually a few seconds later.

## Troubleshooting

**`425 can't open data connection` after lots of quick transfers**
The 2 MB socket pool is temporarily out of room. Wait a few seconds and retry, or close extra FTP clients. This is a limit of the shared BSD socket pool, not a bug.

**The console went to sleep during a long transfer**
Look in `ftpd.log` for `idle:sys ready` and `transfer active: keeping console awake via idle:sys`. If you see `idle:sys unavailable` instead, set Sleep Mode to Never in the console's System Settings for the duration of long transfers. The server itself recovers after any sleep (see Sleep and wake).

**The server is not reachable after a reboot**
Check the console IP and the port in `config.ini`. Also check that `/atmosphere/contents/420000000000000E/exefs.nsp` and `flags/boot2.flag` are on the SD card (the flags folder was missing from earlier releases).

**Console shows a system error at boot after installing sys-ftpd**
Remove `/atmosphere/contents/420000000000000E` from the SD card and reboot. The console boots normally again.

**I need a diagnostic log**
Create an empty file `sdmc:/config/sys-ftpd/logs/ftpd_log_enabled` and reboot. The server then writes to `sdmc:/config/sys-ftpd/logs/ftpd.log`, which is cleared on every boot. The log can be read with Sphaira's FTP or a PC card reader, and by most FTP clients through sys-ftpd too, though sys-ftpd itself answers `450 failed to open file` when its own live log is requested.

**Port 5000 or 5111?**
Sphaira and ftpsrv use port 5000. sys-ftpd defaults to 5111 so both can run at the same time.

## Building from source

Requirements: devkitPro with devkitA64 and libnx 4.12.0 (4.10.0 or newer also works).

```sh
bash build.sh
```

The script runs `make` and prints the outputs:

- `out/atmosphere/contents/420000000000000E/exefs.nsp`
- `out/atmosphere/contents/420000000000000E/toolbox.json`
- `out/atmosphere/contents/420000000000000E/flags/boot2.flag`
- `out/config/sys-ftpd/config.ini`

Copy the contents of `out/` to the SD card root and reboot.

On Windows the script finds `C:/devkitPro` and re-runs itself inside devkitPro's MSYS2 bash, because `make` needs `DEVKITPRO` to be visible there. On Linux or macOS with devkitPro installed, `DEVKITPRO=/opt/devkitpro make` does the same thing.

Project layout:

| Path | Contents |
|---|---|
| `source/main.c` | init, heap and socket pool setup, keep-awake, main loop |
| `source/ftp.c`, `source/ftp.h` | FTP protocol, sessions, socket buffers, transfer loop |
| `source/console.c`, `source/console.h` | diagnostic log |
| `source/led.c`, `source/led.h` | controller LED patterns |
| `source/util.c`, `source/util.h` | pad, pause hotkey, config path |
| `sd_card/` | files copied to the SD card (`config.ini`, `toolbox.json`) |
| `sys-ftpd.json` | program ID and NPDM settings |
| `build.sh` | build script for devkitPro |
| `out/` | build output ready to copy to the SD card (not tracked by git) |

## Credits and references

This fork stands on the work of others. Proper credit and links:

- **[NaGaa95/sphaira](https://github.com/NaGaa95/sphaira)** and the **[ITotalJustice/ftpsrv](https://github.com/ITotalJustice/ftpsrv)** server it ships. Sphaira's FTP was the working reference for this fork and the benchmark it was measured against. The socket settings used here (BSD socket buffer sizing and `sb_efficiency` pool layout, `TCP_NODELAY` without fixed `SO_SNDBUF`/`SO_RCVBUF`, `shutdown()` then `close()`, 64 KB transfer buffers) were derived from what ftpsrv does, which is why the same numbers are reachable from a sysmodule.
- **[jakibaki/sys-ftpd](https://github.com/jakibaki/sys-ftpd)**. The original sys-ftpd project this code is forked from.
- **[cathery/sys-ftpd](https://github.com/cathery/sys-ftpd)** (previously sys-ftpd-light). The upstream base of this repository, and the source of the 1.0.x code, its fixes and its commit history.
- **[mtheall/ftpd](https://github.com/mtheall/ftpd)**. The original FTP app whose command set and behaviour sys-ftpd was modelled on.
- **[UnderwaterOverground/tailscale-nx](https://github.com/UnderwaterOverground/tailscale-nx)**. Tailscale sysmodule and BSD MITM service that lets sys-ftpd be reached over a tailnet.
- **[switchbrew/libnx](https://github.com/switchbrew/libnx)**. The libnx runtime this project is built with.
- **[ppkantorski/Ultrahand-Overlay](https://github.com/ppkantorski/Ultrahand-Overlay)** and **[ppkantorski/libultrahand](https://github.com/ppkantorski/libultrahand)**. The overlay framework the status overlay is built with: an expanded libtesla (originally by WerWolv, [WerWolv/libtesla](https://github.com/WerWolv/libtesla)) plus libultra, used as a git submodule under `ovl/lib/libultrahand`.
- All contributors in the upstream commit history (`cathery`, `jakibaki`, and the others listed by GitHub under contributors).

## License

GPL-3.0. The repository keeps the upstream license file, see [LICENSE](LICENSE). Changes in this fork are released under the same license.
