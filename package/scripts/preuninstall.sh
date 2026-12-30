#!/system/bin/sh
# Waits for the service's own cleanup, and does what that has left.
base=/data/nemesis/apps/nemesis.usb.tether
exec "$base/bin/usb-tether" --down "$base"
