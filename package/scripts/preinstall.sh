#!/system/bin/sh
if [ "$(getprop ro.build.version.sdk)" != 19 ] ||
   [ "$(getprop ro.product.cpu.abi)" != armeabi-v7a ]; then
    echo 'YAWL USB Tether requires a 32-bit ARM KitKat (API 19) Gen5W head unit.'
    exit 1
fi
