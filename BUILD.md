# Building sys-ftpd

This guide assumes you are on Windows (same as the releases) but lists the
Linux/macOS commands too. Two things get built:

1. the sysmodule (`exefs.nsp`), which is the FTP server, and
2. the overlay page (`sys-ftpd.ovl`), which is optional.

If you only changed something in `source/`, you only need to build the
sysmodule. If you changed the overlay, build both (the overlay reads
`source/status.h` for its struct layout).

## 1. Install devkitPro

Install devkitPro with the official installer from
https://devkitpro.org/wiki/Getting_Started. It brings devkitA64, libnx and
MSYS2 (Windows: `C:\devkitPro`, paste `switch-dev` when asked, or install it
afterwards).

You need these packages (the installer usually gets `switch-dev` for you):

```sh
dkp-pacman -S --needed switch-dev switch-curl switch-zlib switch-mbedtls
```

- `switch-dev`: compiler, libnx 4.12, the `switch.specs` linker settings.
- `switch-curl`, `switch-zlib`, `switch-mbedtls`: only for the overlay
  (`switch-zlib` ships the minizip library the overlay links).

On Windows run `dkp-pacman` from the **MSYS2 (devkitPro)** shell, or add
`C:\devkitPro\msys2\usr\bin` to your PATH. On Linux/macOS use `sudo`.

If you had devkitPro already, update it first: `dkp-pacman -Syu`. An old libnx
(older than 4.10) fails on this source.

## 2. Get the source

```sh
git clone https://github.com/techroy23/sys-ftpd
cd sys-ftpd
```

The overlay uses a library kept in a git submodule. `git clone` does not
download that by default, so either clone with it:

```sh
git clone --recursive https://github.com/techroy23/sys-ftpd
```

or run this once inside the folder:

```sh
git submodule update --init --recursive
```

If you skip it, the sysmodule still builds. The overlay build stops with an
error about `lib/libultrahand`, and this command fixes it.

## 3. Build the sysmodule

On Windows, from git-bash, cmd, or anywhere with a bash:

```sh
bash build.sh
```

The script finds `C:/devkitPro` and re-runs itself inside devkitPro's MSYS2
bash (that is needed because `make` wants `DEVKITPRO` in its own shell).

On Linux or macOS:

```sh
DEVKITPRO=/opt/devkitpro make
```

Either way you end up with, in `out/`:

```
out/atmosphere/contents/420000000000000E/exefs.nsp
out/atmosphere/contents/420000000000000E/toolbox.json
out/atmosphere/contents/420000000000000E/flags/boot2.flag
out/config/sys-ftpd/config.ini
```

Copy those folders to the SD card root and reboot the console. That is all
you need for a working server.

## 4. Build the overlay (optional)

The overlay Makefile needs `DEVKITPRO` and the devkitPro toolchain, so run it
from devkitPro's MSYS2 bash.

Windows: open **MSYS2 (devkitPro)** from the Start menu and type:

```sh
cd /c/Users/<you>/Desktop/sys-ftpd/ovl
make
```

or from your normal git-bash, let devkitPro's bash do it:

```sh
MSYSTEM=MINGW64 "C:/devkitPro/msys2/usr/bin/bash.exe" -lc \
  'cd /c/path/to/sys-ftpd/ovl && export DEVKITPRO=/opt/devkitpro && \
   export PATH=$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:/usr/bin:$PATH && make'
```

Linux or macOS:

```sh
cd ovl && DEVKITPRO=/opt/devkitpro make
```

Output: `ovl/out/switch/.overlays/sys-ftpd.ovl`. Copy it to
`/switch/.overlays/` on the SD card. It shows up in Ultrahand (or Tesla
Menu) as `sys-ftpd`.

To change the version shown in the overlay's metadata, edit `APP_VERSION` in
`ovl/Makefile` (the sysmodule version lives in `sys-ftpd.json`).

## Project layout

| Path | What it is |
|---|---|
| `source/main.c` | init, heap and socket pool setup, keep awake, main loop |
| `source/ftp.c`, `source/ftp.h` | FTP protocol, sessions, socket buffers, transfer loop, status publisher, Ultrahand toast |
| `source/status.h` | the 448-byte transfer status record shared with the overlay |
| `source/console.c`, `source/console.h` | diagnostic log |
| `source/led.c`, `source/led.h` | controller LED patterns |
| `source/util.c`, `source/util.h` | pad and pause hotkey, config path |
| `ovl/source/main.cpp` | the overlay page (status block + HUD toggle) |
| `ovl/Makefile` | overlay build (includes libultrahand's build rules) |
| `ovl/lib/libultrahand` | git submodule: ppkantorski/libultrahand, overlay framework |
| `sd_card/` | files copied into the release (`config.ini`, `toolbox.json`) |
| `sys-ftpd.json` | program ID and NPDM settings |
| `build.sh` | sysmodule build script for devkitPro |
| `out/` | sysmodule build output, ready to copy to the SD card (not tracked by git) |

More reading: [README.md](README.md) (overview), [INSTALL.md](INSTALL.md)
(installing and using), [CHANGELOG.md](CHANGELOG.md) (what changed).

## Builds that fail

- **`Please set DEVKITPRO in your environment`**
  You ran `make` outside devkitPro's shell. Use `bash build.sh` on Windows, or
  open MSYS2 (devkitPro) and export `DEVKITPRO=/opt/devkitpro`.
- **`cannot find -lmbedcrypto` or `-lcurl` when building the overlay**
  Install the overlay packages: `dkp-pacman -S --needed switch-curl switch-zlib switch-mbedtls`.
- **Overlay build complains about `lib/libultrahand/ultrahand_rules.mk`**
  The submodule is missing: `git submodule update --init --recursive`.
- **Errors about `threadCreate` arguments in `source/`**
  libnx is too old. Update devkitPro: `dkp-pacman -Syu`.
- **The build works but the console has no overlay page**
  The overlay lives in `ovl/out/switch/.overlays/sys-ftpd.ovl`. The sysmodule
  build (`out/`) does not contain it.
