#!/system/bin/sh
# Waits for the service's own cleanup, does what that has left, and gives iPhones back to the car.
base=/data/nemesis/apps/nemesis.usb.tether
result=0
"$base/bin/usb-tether" --down "$base" || result=1
/system/bin/sh "$base/scripts/wired-carplay.sh" allow || result=1
exit $result
