#!/usr/bin/env bash
# Build sys-ftpd (sysmodule) with the local devkitPro installation.
#
# devkitPro ships its own MSYS2 environment where DEVKITPRO=/opt/devkitpro and
# the switch_rules makefiles expect that. Running make from git-bash does not
# pass DEVKITPRO through to the compiler, so this script re-executes itself
# inside devkitPro's bash when needed.
set -euo pipefail

ROOT_POSIX="$(cd "$(dirname "$0")" && pwd)"

# ---- find devkitPro -----------------------------------------------------------
DEVKITPRO_WIN=""
if [ -d "C:/devkitPro/devkitA64" ]; then
    DEVKITPRO_WIN="C:/devkitPro"
elif [ -d "/c/devkitPro/devkitA64" ]; then
    DEVKITPRO_WIN="/c/devkitPro"
fi
if [ -z "$DEVKITPRO_WIN" ]; then
    echo "devkitPro not found (looked for C:/devkitPro)" >&2
    exit 1
fi

# ---- re-exec inside devkitPro's MSYS2 bash -----------------------------------
if [ -z "${SYSFTPD_INSIDE_DEVKITPRO:-}" ]; then
    DK_BASH="$DEVKITPRO_WIN/msys2/usr/bin/bash.exe"
    if [ ! -x "$DK_BASH" ]; then
        echo "devkitPro MSYS2 bash not found at $DK_BASH" >&2
        exit 1
    fi
    DEVKITPRO_WIN_NATIVE="$(cygpath -m "$DEVKITPRO_WIN" 2>/dev/null || echo "C:/devkitPro")"
    export SYSFTPD_INSIDE_DEVKITPRO=1
    exec env MSYSTEM=MINGW64 "$DK_BASH" -lc "cd '$ROOT_POSIX' && bash build.sh"
fi

# ---- inside devkitPro bash ---------------------------------------------------
: "${DEVKITPRO:=/opt/devkitpro}"
export DEVKITPRO
export DEVKITARM="$DEVKITPRO/devkitARM"
export PATH="$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:/usr/bin:$PATH"

mkdir -p "$ROOT_POSIX/build"
export TMPDIR="$ROOT_POSIX/build"
export TEMP="$ROOT_POSIX/build"
export TMP="$ROOT_POSIX/build"

cd "$ROOT_POSIX"
make clean
make -j"$(nproc 2>/dev/null || echo 4)"

echo
echo "Build outputs:"
find out -type f | while read -r file; do
    printf '  %s  (%s bytes)\n' "$file" "$(stat -c %s "$file")"
done
