#!/system/bin/sh
export PATH=/sbin:/vendor/bin:/system/sbin:/system/bin:/system/xbin
base=/data/nemesis/apps/nemesis.usb.tether
exec /system/bin/sh "$base/scripts/network.sh" "$base" down
