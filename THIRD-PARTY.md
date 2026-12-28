# Third-party sources

The exact Git revisions and BusyBox release used to build the package are in [tools/build-native.sh](tools/build-native.sh). License files and the BusyBox build configuration are included in the package's `licenses/` directory.

- [libusb](https://github.com/libusb/libusb) provides USB host access.
- [usbmuxd](https://github.com/libimobiledevice/usbmuxd), [libimobiledevice](https://github.com/libimobiledevice/libimobiledevice), [libusbmuxd](https://github.com/libimobiledevice/libusbmuxd), [libimobiledevice-glue](https://github.com/libimobiledevice/libimobiledevice-glue), [libplist](https://github.com/libimobiledevice/libplist), and [libtatsu](https://github.com/libimobiledevice/libtatsu) supply the iPhone pairing stack. The local [usbmuxd build adjustment](tools/prepare-usbmuxd.py) constrains the daemon to configurations that expose Apple USB Ethernet and removes automatic kernel driver detachment.
- [BusyBox](https://busybox.net/) supplies the standalone `udhcpc` client.
- Debian Bookworm supplies the ARM GNU C library and OpenSSL used by the static binaries. See the build image and the package's Debian copyright notices for their sources.

The Android and Apple USB transports use the public Linux RNDIS, CDC NCM, and `ipheth` implementations as protocol references. The KitKat routing approach and Store route publication build on [YAWL AA Tunnel 0.3.3](https://github.com/alexkozler/Gen5W-YAWL-AA-Tunnel/blob/20f3d82/package/scripts/network.sh), which is also licensed under AGPL-3.0.
