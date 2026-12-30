#!/system/bin/sh
# The service. All the work is in bin/usb-tether, which keeps the pid that NEMESIS stops.
export PATH=/data/nemesis/bin:/sbin:/vendor/bin:/system/sbin:/system/bin:/system/xbin
base=/data/nemesis/apps/nemesis.usb.tether
trap '' USR1  # A changed setting. They are all read when the service starts.
umask 077
mkdir -p "$base/runtime" "$base/pairing"
chmod 0755 "$base/bin/usb-tether" "$base/bin/udhcpc" "$base/bin/usbmuxd"
exec "$base/bin/usb-tether" --run "$base"
