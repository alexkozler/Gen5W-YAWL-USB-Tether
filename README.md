# YAWL USB Tether

<img src="icon.svg" width="96" alt="YAWL USB Tether icon">

Gives a Gen5W head unit (Android 4.4.2, 32-bit ARM) the internet of a phone on a USB cable. The phone uses its own USB tethering or Personal Hotspot, no app is needed on it. Experimental.

[Download YAWL USB Tether](https://github.com/alexkozler/Gen5W-YAWL-USB-Tether/releases)

## Install and connect

1. Install the `yawl.usb.tether` package in NEMESIS. Or extract the `YAWL-USB-Tether-…-USB.zip` archive to the root of a FAT32 or exFAT USB drive and install from the drive.
   Up to 0.2.3 the package's ID was `nemesis.usb.tether`. If that one is installed, uninstall it first. NEMESIS does not install them side by side.
2. Android: connect the phone to the head unit's data USB port, then turn on **USB tethering** in its hotspot settings.
3. iPhone: turn on **Personal Hotspot** and **Allow Others to Join**, connect and unlock the phone, and tap **Trust** if it asks. [Apple's instructions](https://support.apple.com/en-us/111785)

The phone's plan has to include hotspot use. Without it the phone still connects, but the carrier drops everything that comes from the head unit. Turning on USB tethering with a computer and the phone's Wi-Fi off shows whether yours works.

The car's own internet connection stays in use until the phone has shown that it passes internet on. It is back when the phone is unplugged, when its internet stops answering, or when the service is stopped.

A Gen5W head unit takes every iPhone on the cable for wired CarPlay, and then the iPhone cannot share its internet. This package therefore switches wired CarPlay off, and with it the music of an iPhone or iPod over USB. Wireless CarPlay works as before, also while the same iPhone shares its internet over the cable. An iPhone that was plugged in while the package was installed has to be unplugged once.

It can be installed beside other packages that bring internet, such as [USB Ethernet](https://github.com/tewan/gen5w-USB-Ethernet) newer than 1.1.4, or YAWL AA Tunnel. One connection is used at a time. If another one goes first, the phone waits behind it, takes nothing, and follows when it ends. A phone decides which USB functions it combines, so tethering may not be available during wired projection.

## Settings

On NEMESIS 1.18 or later, open **My Packages → YAWL USB Tether**.

- **USB tethering** turns everything on or off.
- **NEMESIS Store route** lets the Store load and check for updates over the phone.
- **iPhone: internet instead of wired CarPlay** switches the car's wired CarPlay and USB music off, or on again. An iPhone that is in wired CarPlay at that moment has to be unplugged once.
- **Connection status** shows what the service is doing.

All switches are on by default, and always on with older versions of NEMESIS.

## If it does not work

| Status | What to do |
|---|---|
| Waiting for a USB tethering connection | Turn tethering on after plugging in. Use a data cable and the data USB port. |
| iPhone detected | It does not share its internet yet. Unlock it, tap Trust if it asks, and turn on Personal Hotspot. |
| The car uses the iPhone for wired CarPlay | Unplug it and plug it in again. |
| The phone passes on no internet | Turn on mobile data. Check that the plan includes hotspot. |
| Another connection is used first | Nothing, if that is what you want. To use the phone, unplug the Ethernet adapter or stop the tunnel's link. |
| Some apps' DNS is set by another package | Everything else is online over the phone. These apps look names up the way that package wants. |
| Store route unavailable | Apps are online over the phone. The log says why the Store is not. |

```sh
nemesis log service yawl.usb.tether/tether
ip -4 rule show
ip -4 route show table main
```

## Where it works

In Hyundai, Ioniq, Kia and Genesis cars with a Gen5W head unit, the older (TCC897x) and the newer (TCC803x) one. How the car handles an iPhone on the cable, and what its kernel can do, was checked on a PC in these 23 versions of the car's software:

| | Software |
|---|---|
| Hyundai | North America 260206, 260507, 260903 · Korea 260902, 261103 · Middle East 251202 · India 260430 · Brazil 260415 |
| Ioniq | North America 230616, 231215, 250818, 260507, 260903 |
| Kia | North America 260206, 260507, 260903 · Korea 260902 · Middle East 251202 |
| Genesis | North America 260206, 260507, 260903 · Korea 260902 · Middle East 260326 |

## How it works

The head unit's kernel has no drivers for tethering, or, depending on the version, only one for CDC NCM that nothing in the car uses. `bin/usb-tether` speaks RNDIS, CDC NCM (NTB16), CDC ECM and Apple's USB Ethernet itself, through libusb, and joins the phone to the temporary interface `usbtether0`. It leaves USB interfaces alone that another kernel driver uses, and Ethernet adapters by ASIX and Realtek. For an iPhone, a private `usbmuxd` takes care of the Trust prompt.

The car's `IpodUsbdeviceManager` tells each iPhone to become the USB host, which wired CarPlay needs. `scripts/wired-carplay.sh` disables that one service with Android's package manager, and enables it again when the setting is turned off or the package is uninstalled. No file of the car is changed. Android remembers the switch, so that it also holds while the car starts, and stopping the package's service does not undo it. After uninstalling, wired CarPlay is back from the car's next start. If the package's files were deleted without uninstalling it, this brings it back:

```sh
pm enable com.tcc.IpodUsbdeviceManager/.service.IpodUsbdeviceManager
```

The service sleeps until the kernel or Android reports something: a USB device, a frame, a lease, a changed route, a property. Four things have no event and are timed: trying again after a failure, a phone whose internet has not answered for 10 seconds, an iPhone's hotspot, which has to be asked every 3 seconds whether it is still on, and DNS that another package holds, which is asked for again for about a minute.

`scripts/network.sh` makes the routes. It compares what is there with what should be and writes only the difference, so that a change in the car, such as its Wi-Fi coming up, does not interrupt anything.

- It knows its rules by their table. Other packages may use the same rule numbers.
- An address rule (17709, table 200) lets only the package itself use the phone, for the check whether 1.1.1.1 or 8.8.8.8 answers.
- After that, a rule for all public IPv4 of the head unit (17710, table 201) follows, and netd sends the apps' DNS to these two resolvers. Private networks and those of the car are left out. Devices on the car's hotspot keep the car's modem.
- Android 4.4 keeps one DNS choice for each user and refuses a second one. Users for whom another package has chosen are left out, everybody else is set to the phone.
- For the Store, NEMESIS Manager has to see the phone as the first default route of the main table. Behind another connection it leaves that place to the other one. The original routes are kept in table 202, which is asked before it. While Manager sees the phone, it cannot use the car's modem.

NEMESIS ends a service 0.2 seconds after asking it to stop. A second process therefore waits for the end of the service, however it comes, and takes everything down.

Only IPv4 is supported. An app that insists on an Android network or on one interface does not notice the phone.

## Build and test

`python build.py` needs Docker with Linux containers. It builds the static ARMv7 programs and writes both archives to `dist/`.

The tests run after that. They use a pretend phone on the kernel's virtual USB port (`vhci_hcd`, which Docker Desktop's kernel has), stand-ins for Android's `pm`, `am` and `dumpsys`, and KitKat's own shell and `ip`, from the system image `system-images;android-19;google_apis;x86` of the Android SDK. For their duration, the kernel's drivers do not pick up new USB devices, except in the test of its CDC NCM driver.

```sh
docker build --target test -t nemesis-usb-tether-test tools
docker run --rm --network none --privileged -v "$PWD:/work" -v "/path/to/system.img:/system.img:ro" \
    nemesis-usb-tether-test sh /work/tests/run.sh
```

## Credits

The routes and the Store route build on [YAWL AA Tunnel](https://github.com/alexkozler/Gen5W-YAWL-AA-Tunnel). The USB protocols follow Linux's [RNDIS](https://github.com/torvalds/linux/blob/master/drivers/net/usb/rndis_host.c), [CDC NCM](https://github.com/torvalds/linux/blob/master/drivers/net/usb/cdc_ncm.c) and [ipheth](https://github.com/torvalds/linux/blob/master/drivers/net/usb/ipheth.c) drivers. The interface name is one that [NEMESIS](https://github.com/xwtk/hmg_nemesis) recognizes and [Wireless Projection](https://github.com/xwtk/wireless.projection) leaves free. How it gets along with other internet packages follows suggestions by the author of [gen5w-USB-Ethernet](https://github.com/tewan/gen5w-USB-Ethernet). The programs in the package are listed in [THIRD-PARTY.md](THIRD-PARTY.md).

The package's own code is under [AGPL-3.0](LICENSE).
