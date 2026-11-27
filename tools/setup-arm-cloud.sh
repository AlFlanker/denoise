#!/bin/sh
# Debian 13 amd64 Codex image: install the cross toolchain without root.
set -eu
case "$#:${1:-}" in
    0:|1:--refresh) ;;
    *) echo "Usage: $0 [--refresh]" >&2; exit 2 ;;
esac
. /etc/os-release
if [ "$ID" != debian ] || [ "$VERSION_CODENAME" != trixie ] || [ "$(dpkg --print-architecture)" != amd64 ]; then
    echo 'This cloud installer requires Debian 13 amd64.' >&2
    exit 1
fi

root=/workspace/.gtcrn-tools
mkdir -p "$root/releases"
exec 9>"$root/setup.lock"
flock 9
work=$(mktemp -d "$root/.install.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
cat > "$work/probe.c" <<'PROBE'
#include <math.h>
#include <stdint.h>
volatile float value = 2;
void _start(void) { value = expf(value); }
PROBE

# Invoke tools from the candidate prefix so validation cannot use a system GCC.
verify() (
    prefix=$1
    export LD_LIBRARY_PATH="$prefix/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    "$prefix/usr/bin/arm-none-eabi-gcc" -mcpu=cortex-m7 -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard \
        -nostartfiles --specs=nano.specs --specs=nosys.specs -Wl,--gc-sections \
        "$work/probe.c" -lm -o "$work/probe.elf" &&
        "$prefix/usr/bin/arm-none-eabi-objcopy" -O binary "$work/probe.elf" "$work/probe.bin" &&
        test -s "$work/probe.bin" &&
        "$prefix/usr/bin/arm-none-eabi-size" "$work/probe.elf" &&
        "$prefix/usr/bin/openocd" --version &&
        test -r "$prefix/usr/share/openocd/scripts/board/st_nucleo_h743zi.cfg"
)

if [ "$#" = 0 ] && verify "$root/current" >/dev/null 2>&1; then
    echo "Using $root/current"
    exit 0
fi

# Use Debian's archive keyring and APT's normal Release/Packages checks.
mkdir -p "$work/lists/partial" "$work/cache/partial" "$work/empty"
cat > "$work/sources.list" <<'REPO'
deb [signed-by=/usr/share/keyrings/debian-archive-keyring.gpg] https://deb.debian.org/debian trixie main
REPO
cat > "$work/apt.conf" <<CFG
Dir::Etc::sourcelist "$work/sources.list";
Dir::Etc::sourceparts "$work/empty";
Dir::Etc::parts "$work/empty";
Dir::State::lists "$work/lists";
Dir::Cache::archives "$work/cache";
Dir::Cache::pkgcache "";
Dir::Cache::srcpkgcache "";
Acquire::Languages "none";
CFG
export APT_CONFIG="$work/apt.conf"
cd "$work/cache"
/usr/bin/apt-get update
/usr/bin/apt-get download binutils-arm-none-eabi gcc-arm-none-eabi libnewlib-dev libnewlib-arm-none-eabi \
    openocd libcapstone5 libftdi1-2 libhidapi-hidraw0 libjaylink0 libjim0.83
mkdir "$work/tree"
for archive in ./*.deb; do
    dpkg-deb -x "$archive" "$work/tree"
done
# dpkg-deb does not run the Debian postinst update-alternatives hooks.
ln -s ../../include/newlib "$work/tree/usr/lib/arm-none-eabi/include"
ln -s newlib "$work/tree/usr/lib/arm-none-eabi/lib"
if ! verify "$work/tree" >"$work/verify.log" 2>&1; then
    cat "$work/verify.log" >&2
    exit 1
fi
# A successful refresh switches the complete tree atomically. Keep older
# releases usable by builds which resolved the old prefix before the switch.
release=$(mktemp -d "$root/releases/toolchain.XXXXXXXX")
mv "$work/tree/usr" "$release/"
ln -s "$release" "$work/current"
mv -Tf "$work/current" "$root/current"
echo "Using $root/current"
