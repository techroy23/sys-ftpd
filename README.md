# sys-ftpd

![sys-ftpd banner](assets/banner.png)

A small FTP server that runs in the background on a Nintendo Switch. It starts
with the console, keeps working while you play games, and lets you browse,
upload and download files on the SD card from any computer on your network (or
over Tailscale if you use it).

This fork is built for current firmware. Tested on firmware 23.6.0 with
Atmosphère 1.12.3 and libnx 4.12.0.

- Version: **1.1.1** (changes in each release: [CHANGELOG.md](CHANGELOG.md))
- Sysmodule program ID: `420000000000000E`
- Default port: **5111** (so it does not collide with Sphaira's FTP on 5000)

## What you get

- Any FTP client works (FileZilla, WinSCP, Cyberduck, plain `ftp`). 50 MB and
  100 MB transfers, SHA-256 checked after copying.
- Survives sleep and wake on its own. No reboot needed after the console
  wakes up.
- Keeps the console awake while a transfer runs, so long copies are not cut
  off by auto sleep.
- Blinks the controller LED while data is moving. Can be turned off.
- A HUD for transfers: an on-screen toast appears by itself while a file
  moves (through Ultrahand), and an optional overlay page has the full
  details.
- Throughput close to Sphaira's own FTP, measured side by side (table below).

## Get it running

1. Download the latest release zip: https://github.com/techroy23/sys-ftpd/releases/latest
2. Unzip it to the root of your SD card. The `atmosphere`, `config` and
   `switch` folders merge with the ones already there.
3. Open `config/sys-ftpd/config.ini` and set `user:=` and `password:=`. They
   are empty by default, so nobody can log in until you do.
4. Reboot the console into CFW, then point your FTP client at
   `<console IP>:5111` with those credentials.

Step by step install, config reference, overlay setup and things that go
wrong: **[INSTALL.md](INSTALL.md)**.

## Settings at a glance

Everything lives in `sdmc:/config/sys-ftpd/config.ini` and is commented there.

| Section | Key | Default | Meaning |
|---|---|---|---|
| `[User]` | `user:` | empty | login username |
| `[Password]` | `password:` | empty | login password |
| `[Port]` | `port:` | `5111` | listen port |
| `[Anonymous]` | `anonymous:` | `0` | `1` lets anyone in without a password (do not use on networks you do not trust) |
| `[Pause]` | `disabled:`, `keycombo:` | `0`, `PLUS+MINUS+X` | pause/resume the server with a button combo |
| `[LED]` | `led:`, `transfer:` | `1`, `1` | LED flash on connect, LED blink while transferring |
| `[HUD]` | `enabled:` | `1` | on-screen toast while a transfer runs |

## Speed

Measured on firmware 23.6.0 against Sphaira's FTP over the same Wi-Fi, 50 MB
and 100 MB files, runs interleaved so both see the same conditions:

| Test | sys-ftpd | Sphaira FTP |
|---|---|---|
| Download 50 MB | 43 to 46 Mbit/s | 41 to 59 Mbit/s |
| Download 100 MB | 48 Mbit/s | 49.5 Mbit/s |
| Upload 50 MB | 44 Mbit/s | 48 Mbit/s |

Wi-Fi alone swings these by around 20%, and 100 MB files come out a bit
faster than 50 MB ones. Every transferred file was checked with SHA-256 and
matched.

## More

- [INSTALL.md](INSTALL.md): how to get the latest release and install it,
  connect, overlay page, config, troubleshooting.
- [CHANGELOG.md](CHANGELOG.md): what changed in 1.1.1, 1.1.0 and before.
- [BUILD.md](BUILD.md): how to build the sysmodule and the overlay yourself
  with devkitPro.
- [sd_card/config/sys-ftpd/config.ini](sd_card/config/sys-ftpd/config.ini):
  the sample config that ships in the zip.

## Credits

This fork stands on other people's work:

- [NaGaa95/sphaira](https://github.com/NaGaa95/sphaira) and the
  [ITotalJustice/ftpsrv](https://github.com/ITotalJustice/ftpsrv) server it
  ships. Sphaira's FTP was the working reference for this fork and the
  benchmark it was measured against.
- [jakibaki/sys-ftpd](https://github.com/jakibaki/sys-ftpd), the original
  sys-ftpd this code is forked from.
- [cathery/sys-ftpd](https://github.com/cathery/sys-ftpd) (formerly
  sys-ftpd-light), the upstream base of this repository.
- [mtheall/ftpd](https://github.com/mtheall/ftpd), [tailscale-nx](https://github.com/UnderwaterOverground/tailscale-nx)
  and [libnx](https://github.com/switchbrew/libnx).
- [ppkantorski/Ultrahand-Overlay](https://github.com/ppkantorski/Ultrahand-Overlay),
  [ppkantorski/libultrahand](https://github.com/ppkantorski/libultrahand) and
  [WerWolv/libtesla](https://github.com/WerWolv/libtesla) for the overlay
  framework and the notification format.

## License

GPL-3.0. See [LICENSE](LICENSE). Changes in this fork are released under the
same license.
