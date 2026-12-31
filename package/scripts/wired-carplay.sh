#!/system/bin/sh
# wired-carplay.sh off|on|allow
# The car's IpodUsbdeviceManager makes every iPhone that is plugged in the USB host, for wired CarPlay and USB music. Then
# it is no device any more that could share its internet. Nothing else in the car does that, so this service is switched
# off. Android remembers it: it does not run after a restart either, until it is switched on again.
export PATH=/sbin:/vendor/bin:/system/sbin:/system/bin:/system/xbin
app=com.tcc.IpodUsbdeviceManager
service=$app.service.IpodUsbdeviceManager

switched_off() {
    local state="$(dumpsys package $app)"
    case "${state%%enabledComponents:*}" in *disabledComponents:*$service*) ;; *) return 1 ;; esac
}

# 0.2.1 told the car "none" when it asked for wired CarPlay. A power cut could leave that.
[ "$(getprop persist.ium.support)" != none ] || setprop persist.ium.support carplay

case "$1" in
    off)
        switched_off || pm disable $app/$service
        switched_off || { echo 'Wired CarPlay cannot be switched off in this car'; exit 1; }
        case "$(dumpsys activity services $app)" in *$app/*) am stopservice -n $app/$service ;; esac
        echo 'Wired CarPlay is off' ;;
    on|allow)
        switched_off || exit 0
        pm enable $app/$service
        ! switched_off || { echo 'Wired CarPlay cannot be switched on again'; exit 1; }
        # Not started when an update may follow: an iPhone that is plugged in would go to CarPlay in between.
        [ "$1" = on ] || { echo "Wired CarPlay is on again from the car's next start"; exit 0; }
        am startservice -n $app/$service
        echo 'Wired CarPlay is on' ;;
esac
