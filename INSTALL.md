# Install sys-ftpd

This page covers: getting the latest release, copying it to the SD card,
connecting from your PC, the optional overlay page and on-screen toast,
updating, and the usual "why is it not working" answers.

Already have it running and just want the settings? Jump to
[Config reference](#config-reference).

## 1. Download the latest release

Go to https://github.com/techroy23/sys-ftpd/releases/latest and download the
zip file (it is called `sys-ftpd-<version>.zip`, for example
`sys-ftpd-1.1.1.zip`). Download the zip, not the "Source code" links.

What is in the zip:

```
atmosphere/contents/420000000000000E/exefs.nsp      the server
atmosphere/contents/420000000000000E/toolbox.json   name/version for homebrew tools
atmosphere/contents/420000000000000E/flags/boot2.flag   start at boot
config/sys-ftpd/config.ini                          settings
switch/.overlays/sys-ftpd.ovl                       optional status page
```

## 2. Copy it to the SD card

Unzip the file to the root of the SD card. You will end up with `atmosphere`,
`config` and `switch` folders merging into the ones already on the card. Say
yes to overwrite when asked.

Updating from an older version is the same thing: unzip the new zip over the
old files. If you edited `config.ini`, keep your copy; the `[HUD]` section is
new in 1.1.1 and missing keys just use their defaults.

## 3. Set your login

Open `config/sys-ftpd/config.ini` on the SD card with any text editor and fill
in `user:=` and `password:=`:

```ini
[User]
user:=yourname

[Password]
password:=yourpassword
```

They are empty in the zip, so nobody can log in until you set them. If you
really want anyone on your network to connect without a password, set
`anonymous:=1` under `[Anonymous]`. Do not do that on a network you do not
trust.

## 4. Reboot and connect

1. Reboot the console into CFW (Atmosphère). The server starts on its own at
   boot because of `flags/boot2.flag`.
2. On the Switch open **System Settings -> Internet -> Connection Status** and
   write down the IP address. It looks like `192.168.1.23`.
3. On your PC open any FTP client (FileZilla, WinSCP, Cyberduck, or `ftp` in a
   terminal). Host: that IP. Port: **5111**. Username and password: what you
   put in `config.ini`.
4. Browse the SD card: `sdmc:/` is the SD card root.

The default port is 5111 on purpose. Sphaira's own FTP uses 5000, so both can
run at the same time.

## The transfer HUD

There are two ways to see a transfer while it happens. Both are optional and
sys-ftpd works fine without them.

### On-screen toast (needs Ultrahand)

While a file moves, a small box pops up over whatever is on screen:

```
sys-ftpd · Downloading 45% · left 3
/switch/yourfile.nsp
[#####-----] 12.3/27.0 MB · 89.6 Mbps · ETA 12 s
```

It updates a few times a second and fades out a few seconds after the
transfer ends. Uploads show the bytes sent and the speed (FTP never says how
big an upload will be, so no bar or ETA). "files left" is a guess from the
last folder listing your FTP client asked for, so it can jump around with
some clients.

The smooth in-place updates need **Ultrahand 2.7.0 or newer**. To update
Ultrahand, download `ovlmenu.ovl` from the latest
[Ultrahand-Overlay release](https://github.com/ppkantorski/Ultrahand-Overlay/releases)
and replace `/switch/.overlays/ovlmenu.ovl` on the SD card, then reboot. On
older Ultrahand the toast still shows, but refreshes less smoothly (sys-ftpd
detects that and pops a fresh one whenever the old one times out). No
Ultrahand installed: no toast, nothing breaks.

To turn the toast off, see
[Turning the HUD off](#turning-the-hud-off).

### Overlay page

Open your overlay menu and pick **sys-ftpd** (with Ultrahand: L + Down + L3,
with Tesla Menu the combo you normally use). The page shows the same
transfer as the toast, with everything on separate rows: state and percentage,
progress bar, bytes done and total, speed in Mbps, time left, files left, file
name and full path.

The page lives in the zip as `switch/.overlays/sys-ftpd.ovl`. If you only
want the page, copy that one file to `/switch/.overlays/`.

The page is read-only, laid out for the overlay window (448 px wide). Long
paths wrap or end in `...`.

## Turning the HUD off

Two ways, both change the same setting:

- On the overlay page: move to **On-screen toast** under the HUD heading and
  press A. On/Off flips at once. The server re-reads the setting every 2
  seconds, so no reboot is needed; an active toast disappears right away and
  comes back if you switch it on again mid-transfer.
- In `config.ini`:

  ```ini
  [HUD]
  enabled:=1
  ```

  `1` shows the toast, `0` hides it.

The overlay page keeps working either way.

## Pause hotkey

Press **PLUS + MINUS + X** on the controller to pause the server, press it
again to resume. Change the combo or turn it off in `[Pause]`.

## Access over Tailscale

If you use [tailscale-nx](https://github.com/UnderwaterOverground/tailscale-nx),
set `mitm=homebrew,sys-ftpd` in `sdmc:/config/tailscale-nx/config.ini` and
reboot. Then sys-ftpd is also reachable at the console's tailnet address or
name (`ftp://nintendo-switch:5111` by default) from anywhere in your tailnet.
Nothing to change in sys-ftpd itself.

## Config reference

`sdmc:/config/sys-ftpd/config.ini`, all keys commented in the file itself.

| Section | Key | Default | What it does |
|---|---|---|---|
| `[User]` | `user:` | empty | login username |
| `[Password]` | `password:` | empty | login password |
| `[Port]` | `port:` | `5111` | port the server listens on |
| `[Anonymous]` | `anonymous:` | `0` | `1` = anyone can log in without user/password |
| `[Pause]` | `disabled:` | `0` | `1` = the pause hotkey does nothing |
| | `keycombo:` | `PLUS+MINUS+X` | up to 8 keys separated by `+` or a space; valid keys: A, B, X, Y, LS, RS, L, R, ZL, ZR, PLUS, MINUS, DLEFT, DUP, DRIGHT, DDOWN |
| `[LED]` | `led:` | `1` | LED flashes when a client connects |
| | `transfer:` | `1` | LED blinks while data is moving |
| `[HUD]` | `enabled:` | `1` | on-screen toast while a transfer runs |

Changes take effect after a reboot, except `[HUD] enabled:` which the server
re-reads every 2 seconds.

## Things that go wrong

**`425 can't open data connection` after a burst of quick transfers**
The 2 MB socket buffer pool is briefly full. Wait a few seconds and retry, or
close extra FTP clients.

**The console went to sleep in the middle of a long transfer**
The console is kept awake while data is moving via `idle:sys`. Check
`ftpd.log` for `idle:sys ready`. If it says `idle:sys unavailable`, set Sleep
Mode to Never in the console's System Settings while you do long transfers.
The server recovers from any sleep by itself (see below).

**After the console sleeps, FTP stops answering**
It should come back on its own: the server rebuilds its listener after a
sleep break. In the log that shows as
`listener stopped accepting, rebuilding it`.

**No toast while transferring**
Check that `[HUD] enabled:=1`, that Ultrahand is installed, and that
notifications are enabled in Ultrahand (and that `sys-ftpd` is not muted in
its notification settings). The overlay page toggle should read `On`. Also
remember a toast only appears while a real file transfer is running, not
while browsing folders.

**Server not reachable after a reboot**
Check the IP and port in `config.ini`, and check that
`/atmosphere/contents/420000000000000E/exefs.nsp` and
`/atmosphere/contents/420000000000000E/flags/boot2.flag` are on the SD card.

**Console shows a system error at boot after installing**
Delete the folder `/atmosphere/contents/420000000000000E` from the SD card
and reboot. The console boots normally again.

**I need a log for a bug report**
Create an empty file `sdmc:/config/sys-ftpd/logs/ftpd_log_enabled` and
reboot. The server then writes `sdmc:/config/sys-ftpd/logs/ftpd.log` (cleared
each boot). You can pull it through Sphaira's FTP or a PC card reader.
