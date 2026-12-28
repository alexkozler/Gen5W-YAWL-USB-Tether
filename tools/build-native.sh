#!/bin/sh
set -eu

cd /work
mkdir -p build/linux/sources build/linux/prefix build/linux/bin build/linux/notices
out=/work/build/linux
prefix=$out/prefix
export CC=arm-linux-gnueabihf-gcc
export CFLAGS='-Os -ffunction-sections -fdata-sections'
export LDFLAGS='-Wl,--gc-sections'
export PKG_CONFIG_LIBDIR="$prefix/lib/pkgconfig:/usr/lib/arm-linux-gnueabihf/pkgconfig:/usr/share/pkgconfig"

source_tree() {
    repo=$1 name=$2 commit=$3 version=$4
    cd "$out/sources"
    if [ ! -d "$name/.git" ]; then
        git init -q "$name"
        git -C "$name" remote add origin "$repo"
    fi
    cd "$name"
    if ! git cat-file -e "$commit^{commit}" 2>/dev/null; then
        git fetch -q --depth 1 origin "$commit"
    fi
    git checkout -q --detach "$commit"
    printf '%s\n' "$version" > .tarball-version
}

configure() {
    autoreconf -fi
    ./configure --host=arm-linux-gnueabihf --prefix="$prefix" --disable-shared --enable-static "$@"
}

imobile_source() {
    source_tree "https://github.com/libimobiledevice/$1.git" "$@"
}

build_lib() {
    make -j4
    make install
}

source_tree https://github.com/libusb/libusb.git libusb 15a7ebb4d426c5ce196684347d2b7cafad862626 1.0.29
configure --disable-udev
build_lib
cp COPYING "$out/notices/libusb-COPYING"

imobile_source libplist e1531342fe084781124d2243ccad8d8eca5c9db5 2.7.0
configure --without-cython
build_lib
for license in COPYING*; do cp "$license" "$out/notices/libplist-$license"; done

imobile_source libimobiledevice-glue 752081e9c8aa2351be394fad2a35f4c48541778f 1.3.3
configure
build_lib
cp COPYING "$out/notices/libimobiledevice-glue-COPYING"

imobile_source libusbmuxd 74fa82fe1ef84146d2762d3faa36feca2c3cddf7 2.1.1
configure
build_lib
cp COPYING "$out/notices/libusbmuxd-COPYING"

imobile_source libtatsu 18b5765f4469d3794c3b6be08b98bec33fbeb9d2 1.2.0
configure
make -j4 -C src
make -C src install
make -C include install
cp COPYING "$out/notices/libtatsu-COPYING"

imobile_source libimobiledevice ea579c1ac607e287d171d7eacf42b64fdc6e57ec 1.4.0
configure --without-cython --disable-wireless-pairing
make -j4 -C common
make -j4 -C src
make -C src install
make -C include install
cp COPYING "$out/notices/libimobiledevice-COPYING"

imobile_source usbmuxd 78a75a31a6c016782a7aeb82cc14b331a7adbc83 1.1.1
git restore src/usb.c
python3 /work/tools/prepare-usbmuxd.py
configure --without-udev --without-systemd --with-preflight
# pkg-config's static dependencies include the SSL and threading libraries.
libs=$(pkg-config --static --libs libimobiledevice-1.0 libimobiledevice-glue-1.0 libusb-1.0 libplist-2.0)
make -C src -j4 LDFLAGS="$LDFLAGS -all-static" LIBS="$libs"
install -m 755 src/usbmuxd "$out/bin/usbmuxd"
for license in COPYING*; do cp "$license" "$out/notices/usbmuxd-$license"; done
cp /usr/share/doc/libc6-dev-armhf-cross/copyright "$out/notices/debian-glibc-copyright"
cp /usr/share/doc/libssl-dev/copyright "$out/notices/debian-openssl-copyright"

cd "$out/sources"
if [ ! -f busybox-1.36.1.tar.bz2 ]; then
    curl -fL https://busybox.net/downloads/busybox-1.36.1.tar.bz2 -o busybox-1.36.1.tar.bz2
fi
echo 'b8cc24c9574d809e7279c3be349795c5d5ceb6fdf19ca709f80cde50e47de314  busybox-1.36.1.tar.bz2' | sha256sum -c
tar -xf busybox-1.36.1.tar.bz2
cd busybox-1.36.1
make allnoconfig
sed -i -e 's/# CONFIG_STATIC is not set/CONFIG_STATIC=y/' \
    -e 's/# CONFIG_UDHCPC is not set/CONFIG_UDHCPC=y/' .config
yes '' | make oldconfig >/dev/null
make -j4 CROSS_COMPILE=arm-linux-gnueabihf-
install -m 755 busybox "$out/bin/udhcpc"
cp LICENSE "$out/notices/busybox-LICENSE"
cp .config "$out/notices/busybox.config"

cd /work
"$CC" $CFLAGS $LDFLAGS -std=c11 -Wall -Wextra -Werror -static \
    native/usb-tether.c $(pkg-config --cflags --static --libs libusb-1.0) \
    -pthread -o "$out/bin/usb-tether"
arm-linux-gnueabihf-strip "$out/bin/"*
