#!/bin/sh
set -eu
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
git -C /work/build/linux/sources/libusb archive HEAD | tar -x -C "$work"
cd "$work"
autoreconf -fi
./configure --disable-udev --disable-shared --enable-static
make -j4 -C libusb
mkdir -p /work/build/test
for source in native/usb-tether tests/transport; do
    gcc -Wall -Wextra -Werror -std=c11 -static -Ilibusb "/work/$source.c" \
        libusb/.libs/libusb-1.0.a -pthread -o "/work/build/test/${source##*/}"
done
/work/build/test/transport
test "$(/work/build/test/usb-tether --lease 172.20.10.2 172.20.10.1 255.255.255.240)" = \
    '172.20.10.2 172.20.10.1 28 172.20.10.1'
if /work/build/test/usb-tether --lease 172.20.10.2 10.0.0.1 255.255.255.240; then
    echo 'Accepted an off-link DHCP gateway' >&2
    exit 1
fi
