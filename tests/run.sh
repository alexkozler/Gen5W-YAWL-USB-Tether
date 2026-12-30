#!/bin/sh
# Runs in the test container, see the README. Names of tests can follow: run.sh wifi stop
set -eu
out=/work/build/test
sources=/work/build/linux/sources
mkdir -p "$out/bin"

if [ ! -f "$out/libusb-1.0.a" ]; then
    work=$(mktemp -d)
    git config --global --add safe.directory '*'
    git -C "$sources/libusb" archive HEAD | tar -x -C "$work"
    cd "$work"
    autoreconf -fi
    ./configure --disable-udev --disable-shared --enable-static
    make -j4 -C libusb
    cp libusb/libusb.h libusb/.libs/libusb-1.0.a "$out"
fi
if [ ! -f "$out/bin/udhcpc" ]; then
    work=$(mktemp -d)
    tar -xf "$sources/busybox-1.36.1.tar.bz2" -C "$work" --strip-components=1
    cd "$work"
    cp "$out/../linux/notices/busybox.config" .config
    make -j4
    cp busybox "$out/bin/udhcpc"
fi
# No test needs an iPhone's pairing.
printf '#!/bin/sh\nexec sleep 1000000\n' > "$out/bin/usbmuxd"
chmod 755 "$out/bin/usbmuxd"

cd /work
flags="-g -O1 -std=c11 -Wall -Wextra -Werror -I$out"
gcc $flags -static native/*.c "$out/libusb-1.0.a" -pthread -o "$out/bin/usb-tether"
gcc $flags -fsanitize=address,undefined -fno-sanitize-recover=all tests/frames.c "$out/libusb-1.0.a" -pthread \
    -o "$out/frames"
"$out/frames"
mkdir -p /android
mount -o ro,loop /system.img /android
exec python3 tests/end-to-end.py "$@"
