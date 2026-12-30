# YAWL USB Tether

<img src="icon.svg" width="96" alt="YAWL USB Tether icon">

Experimental USB internet sharing for the 32-bit ARM Gen5W head unit running Android 4.4.2. The package creates the temporary Ethernet interface `usbtether0`. The phone uses its built-in hotspot settings, so there is no companion app.

[Download YAWL USB Tether](https://github.com/alexkozler/Gen5W-YAWL-USB-Tether/releases)

## Install and connect

1. Install `nemesis.usb.tether-0.1.6.zip` in NEMESIS, or extract `YAWL-USB-Tether-0.1.6-USB.zip` to the root of a FAT32 or exFAT USB drive and install from the drive. Version 0.1.6 updates an existing USB Tether installation under the same package ID.
2. On Android, connect a USB data cable to the head unit and enable **USB tethering** in the phone's hotspot settings. The package accepts RNDIS, CDC NCM using NTB16, and CDC Ethernet.
3. On iPhone, enable **Personal Hotspot** and **Allow Others to Join**, then connect and unlock the phone. Tap **Trust** if the iPhone asks whether to trust the head unit. The package stores that host pairing locally in its private data directory. [Apple’s USB hotspot instructions](https://support.apple.com/en-us/111785)
4. In NEMESIS **Services**, look for **YAWL USB Tether**. The service log records when an IPv4 lease is active on `usbtether0` and when the NEMESIS Store default route is published. Open **Store** to test the connection. Unplug the phone, switch off tethering, or stop the service to end the connection.

For the first vehicle test, use the head unit's data USB port while parked and stop any active YAWL AA Tunnel link. Test wired projection and USB tethering separately on that port. The phone chooses its USB functions, and some combinations of projection and tethering are unavailable.

## Package settings

On NEMESIS 1.18.0, open **My Packages → YAWL USB Tether**.

- **USB tethering** turns USB detection and routing on or off. Turning it off releases the USB link and clears the package's routes and DNS mapping.
- **NEMESIS Store route** publishes the USB default for Store downloads and update checks. Turning it off withdraws that default while keeping the existing USB link and app routing active.
- **Connection status** updates as the service waits for a phone or a lease, starts IPv4 routing, and publishes the Store route. Reopening the package page refreshes the status if the service was stopped in Services.

Both switches default to on. A service stopped explicitly in **Services** can be started there again. NEMESIS 1.17.4 uses the default settings and its existing Services and Logs pages. [NEMESIS Package Settings](https://github.com/xwtk/hmg_nemesis/wiki/Package-Settings)

The NEMESIS 1.18.0 Manager page was tested on the KitKat emulator with a simulated USB link. The Store switch changed publication without reconnecting the link. The USB switch tore down and restored the link, and Reset restored both defaults.

## KitKat integration

The package uses a USB host process and Linux TAP, so it can work on Gen5W firmware that lacks RNDIS, CDC NCM, and `ipheth` host drivers. The vehicle kernel still needs USB device access and TAP support. The USB process claims only the Ethernet interfaces and leaves interfaces already claimed by a driver alone. For iPhone, a private `usbmuxd` handles user-approved pairing. It selects a configuration with Apple USB Ethernet without detaching a kernel driver. Apple's regular tethering format uses raw Ethernet for transmit and may use Apple NCM for receive. [Linux ipheth driver](https://github.com/torvalds/linux/blob/master/drivers/net/usb/ipheth.c), [usbmuxd](https://github.com/libimobiledevice/usbmuxd)

The package obtains IPv4 by DHCP and uses policy routes to send public IPv4 over the phone. It configures KitKat's `netd` resolver for UIDs 0–19999 with the same public DNS servers as YAWL AA Tunnel, 1.1.1.1 and 8.8.8.8. This lets connected and private vehicle destinations keep their existing routes, including when a phone advertises a private DNS address. It removes its policy, input filter and DNS mapping on disconnect or stop. It supports IPv4. Apps that require an Android framework network or bind to a particular network can behave differently from ordinary sockets.

Version 0.1.1 uses the `usb` interface prefix that NEMESIS Manager 1.17.4 and 1.18.0 recognize. The separate name leaves `tether` available to wireless projection packages that use it for an external adapter. [Wireless Projection firewall](https://github.com/xwtk/wireless.projection/blob/31eed72ae692f4b7e3691334266ecb17abf7b1b0/svc/fw.sh)

With an active lease, the service can publish a temporary main-table default for the Store and updates. It follows YAWL AA Tunnel's approach by preserving the original routes in a fallback table and keeping Manager traffic off the built-in modem while the USB default is visible. It removes the advertised default and its private rules on disconnect, and withdraws the default if it cannot confirm the stock routes and modem guards. When publication is unavailable, the service log reports that app routing is still active. [YAWL AA Tunnel](https://github.com/alexkozler/Gen5W-YAWL-AA-Tunnel)

## Diagnostics

```sh
nemesis service status nemesis.usb.tether/tether
nemesis log service nemesis.usb.tether/tether
ip -4 addr show dev usbtether0
ip -4 route get 1.1.1.1
ip -4 route show table main
ip -4 rule show
```

A USB transport with no IPv4 lease usually means tethering is off, iPhone trust is pending, or that USB configuration is already in use. On Android, turn on mobile data and choose **USB tethering** after plugging the cable in. On iPhone, unlock the phone and open Personal Hotspot. If the phone reports a trust prompt but the link stays unavailable, unplug and reconnect after accepting it. A live vehicle run with each type of phone is required to verify USB enumeration, carrier-provided internet and coexistence with projection on the target firmware.

For a Store test, the Manager's `/data/nemesis/logs/manager/network.log` should report `allowed` with `iface=usbtether0` when built-in modem use is off and the Store default has been published.

Before publishing the Store route, the service checks that a public resolver returns an answer for the Store hostname on a socket bound to `usbtether0`. Version 0.1.5 explicitly accepts tracked replies arriving on that interface for the leased address. If neither resolver returns an answer, the service logs the DNS probe result, the USB gateway's neighbor state, and the tether input rule counters before retrying. Android chooses the phone's tethering upstream. Testing USB tethering with phone Wi-Fi off can isolate the cellular path. [Pixel tethering help](https://support.google.com/pixelphone/answer/2812516)

Version 0.1.6 traces the first Store DNS check for each USB lease. If both public DNS checks fail, it also tests TCP port 443 on the same two IP addresses. `USB probe TX` records the result of a USB write, and `USB probe RX` records a reply handed to the head unit's TAP interface. The trace matches the probe sockets and records packet metadata without saving payloads.

The Android 4.4.2 emulator verified route publication, a separate `tether` interface, route refresh, and cleanup after unplug. The emulator lacks the firewall owner match, so that test used a firewall fixture. A separate Linux network namespace test verified that the actual owner rules blocked Manager UID traffic on the simulated modem over IPv4 and IPv6. Manager's network check from versions 1.17.4 and 1.18.0 accepted the published emulator route with built-in modem use disabled. Store access over an actual phone connection still needs a vehicle test.

The ARMv7 binaries started under emulation. Host packet tests exercised RNDIS, CDC NCM and Apple's NCM receive framing and rejected malformed frames.

## Build and test

Run `python build.py` from this directory with Docker in Linux container mode. It builds static ARMv7 executables and writes both install archives under `dist/`. The project also includes a host smoke test for RNDIS and NCM framing and DHCP lease validation. Run `tools/test-native.sh` inside the build image with this directory mounted at `/work`, after the native build has populated `build/linux/sources`.

See [third-party sources and licenses](THIRD-PARTY.md). The package's own code is under [AGPL-3.0](LICENSE).
