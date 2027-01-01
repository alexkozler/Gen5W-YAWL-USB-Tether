#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""The whole package on a pretend head unit with a pretend USB phone (phone.py). Run it with tools/test.sh.

The head unit is this container: a built-in modem (rmnet0) with a working internet connection, KitKat's own shell and ip
from the emulator's system image under /android, and the real service, udhcpc, routing and firewall. Only ndc, nemesis,
pm, am, dumpsys, init's properties (properties.py) and the car's handling of iPhones are stand-ins, and iptables is
Debian's: KitKat's needs a 32-bit kernel. Every test ends with a comparison: nothing of the package may be left.
"""
import contextlib
import fcntl
import glob
import hashlib
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
import traceback

import properties

HERE = os.path.dirname(os.path.abspath(__file__))
APP = "/data/nemesis/apps/yawl.usb.tether"
SETTINGS = "/data/nemesis/settings/yawl.usb.tether"
MANAGER = 10059
PUBLISHED = "IPv4 active. Store route published."
WAITING = "Waiting for a USB tethering connection."
TAKEN = "The car uses the iPhone for wired CarPlay."
NO_INTERNET = "The phone is connected but passes on no internet."
BEHIND = "The phone is ready. Another connection is used first."
AUTOPROBE = "/sys/bus/usb/drivers_autoprobe"
SHELL = "setarch i686 -RLXZ3 /system/bin/sh"  # An old memory layout, for KitKat's programs on a new kernel.
UNINSTALL = f"{SHELL} {APP}/scripts/preuninstall.sh"

NDC = """#!/bin/dash
# netd's answers, and KitKat's list of who asks where for names: an interface with the first and last user on each line.
echo "$*" >> /run/ndc
refused() { echo '400 0 Resolver command failed (Invalid argument)'; exit; }
touch /run/dns
case "$2:$#" in
    clearifaceforuidrange:5) [ ! -e /run/legacy-ndc ] || { echo '500 0 Wrong number of arguments to resolver'; exit; } ;;
    clearifaceforuidrange:4) [ -e /run/legacy-ndc ] || { echo '500 0 Wrong number of arguments to resolver'; exit; } ;;
esac
case "$2" in
    setifaceforuidrange)  # No user twice.
        while read -r name first last; do [ "$4" -gt "$last" ] || [ "$5" -lt "$first" ] || refused; done < /run/dns
        echo "$3 $4 $5" >> /run/dns ;;
    clearifaceforuidrange)  # The first entry of which either end is the same.
        [ -e /run/legacy-ndc ] || shift
        found=
        while read -r name first last; do
            if [ -z "$found" ] && { [ "$first" = "$3" ] || [ "$last" = "$4" ]; }; then found=1; else echo "$name $first $last"; fi
        done < /run/dns > /run/dns.new
        [ "$found" ] || refused
        mv /run/dns.new /run/dns ;;
esac
echo '200 0 Resolver command succeeded'
"""

CAR_SERVICE, CAR_DISABLED = "/run/car-service", "/run/car-disabled"  # It runs. Android keeps it from running.

ANDROID = """#!/bin/dash
# Android's pm, am and dumpsys, as far as they are asked about the car's IpodUsbdeviceManager.
app=com.tcc.IpodUsbdeviceManager
component=$app/$app.service.IpodUsbdeviceManager
echo "${0##*/} $*" >> /run/android
[ "${0##*/}" = dumpsys ] || sleep 0.1
case "${0##*/} $*" in
    "dumpsys package $app")
        echo "Packages:\n  Package [$app] (4200c0a8):\n    User 0:  installed=true blocked=false stopped=false enabled=0"
        [ ! -e /run/car-disabled ] || echo "    disabledComponents:\n      $app.service.IpodUsbdeviceManager"
        [ ! -e /run/car-enabled ] || echo "    enabledComponents:\n      $app.service.IpodUsbdeviceManager" ;;
    "dumpsys activity services $app")
        echo 'ACTIVITY MANAGER SERVICES (dumpsys activity services)'
        if [ -e /run/car-service ]; then echo "  * ServiceRecord{420 u0 $app/.service.IpodUsbdeviceManager}"
        else echo '  (nothing)'; fi ;;
    "pm disable $component")
        [ ! -e /run/no-car-service ] || { echo "Error: Component class does not exist in $app"; exit 1; }
        rm -f /run/car-enabled; touch /run/car-disabled; echo "Component {$app/...} new state: disabled" ;;
    "pm enable $component") rm -f /run/car-disabled; touch /run/car-enabled; echo "Component {$app/...} new state: enabled" ;;
    "am stopservice -n $component") rm -f /run/car-service ;;
    "am startservice -n $component") [ -e /run/car-disabled ] || touch /run/car-service ;;
    *) echo "what?" >&2; exit 1 ;;
esac
"""

NEMESIS = """#!/bin/dash
# Knows the state of the service, and keeps what it is told.
[ "$1 $2" != 'service status' ] || { read -r pid < /run/pid; echo "$3|restart|$(kill -0 $pid && echo running)|$pid"; exit; }
echo "$*" >> /run/nemesis
"""


def run(command, check=True):
    done = subprocess.run(command, shell=True, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if check and done.returncode:
        raise AssertionError(f"{command}: {done.stdout}")
    return done.stdout


def write(path, text, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as file:
        file.write(text)
    os.chmod(path, mode)


def read(path):
    try:
        with open(path) as file:
            return file.read().strip()
    except FileNotFoundError:
        return ""


def wait_for(what, condition, seconds=15):
    start = time.monotonic()
    while not (result := condition()):
        if time.monotonic() - start > seconds:
            raise AssertionError(f"no {what} within {seconds} s; status: {read(APP + '/runtime/status')}\n"
                                 f"{read('/run/log')}")
        time.sleep(0.01)
    return result


# --- The internet behind the modem and behind the phone

def serve_internet(name):
    def dns(address):
        server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        server.bind((address, 53))
        while True:
            query, peer = server.recvfrom(1500)
            answer = b"\xc0\x0c\0\1\0\1\0\0\0\x3c\0\4\xc0\0\2\1"  # 192.0.2.1, whatever was asked.
            server.sendto(query[:2] + b"\x81\x80\0\1\0\1\0\0\0\0" + query[12:] + answer, peer)

    def echo(client):
        with contextlib.suppress(OSError), client, client.makefile("rwb") as stream:
            stream.write(name.encode() + b"\n")
            stream.flush()
            while size := stream.readline():
                stream.write(stream.read(int(size)))
                stream.flush()

    for resolver in "1.1.1.1", "8.8.8.8":
        threading.Thread(target=dns, args=(resolver,), daemon=True).start()
    server = socket.create_server(("8.8.8.8", 9000))
    while True:
        threading.Thread(target=echo, args=(server.accept()[0],), daemon=True).start()


def connect(interface=None, timeout=2.0):
    client = socket.socket()
    client.settimeout(timeout)
    if interface:
        client.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, interface.encode())
    client.connect(("8.8.8.8", 9000))
    stream = client.makefile("rwb")
    return stream, stream.readline().decode().strip()


def way(interface=None):
    """Over whom a new connection goes."""
    try:
        return connect(interface)[1]
    except OSError:
        return "nobody"


def way_as(user, interface):
    script = f"import runpy, os; m = runpy.run_path('{HERE}/end-to-end.py'); os.setuid({user}); print(m['way']('{interface}'))"
    return subprocess.run([sys.executable, "-c", script], text=True, stdout=subprocess.PIPE).stdout.strip()


# --- The head unit

def build_head_unit():
    run(f"mkdir -p {APP}/bin; cp -r /work/package/. {APP}; cp /work/build/test/bin/* {APP}/bin;"
        "mkdir -p /system /run/system; mount -t tmpfs none /run/system; mkdir /run/system/up /run/system/work;"
        "mount -t overlay none -o lowerdir=/android,upperdir=/run/system/up,workdir=/run/system/work /system")
    for tool in "iptables", "ip6tables":
        run(f"rm -f /system/bin/{tool}; ln -s /usr/sbin/{tool}-legacy /system/bin/{tool}")
    run("rm -f /system/bin/ndc")
    write("/system/bin/ndc", NDC, 0o755)
    for tool in "pm", "am", "dumpsys":
        run(f"rm -f /system/bin/{tool}")
        write(f"/system/bin/{tool}", ANDROID, 0o755)
    write(CAR_SERVICE, "")
    properties.start({"sys.boot_completed": "1", "persist.ium.support": "carplay"})
    # KitKat's own programs agree with the stand-in.
    toolbox = "setarch i686 -RLXZ3 /system/bin/toolbox"
    run(f"{toolbox} setprop sys.boot_completed seen")
    assert run(f"{toolbox} getprop sys.boot_completed; {toolbox} getprop persist.ium.support") == "seen\ncarplay\n"
    properties.put("sys.boot_completed", "1")
    write("/data/nemesis/bin/nemesis", NEMESIS, 0o755)
    write("/data/system/packages.list", f"com.nemesis.manager {MANAGER} 0 /data/data/com.nemesis.manager default\n")
    os.makedirs(os.path.dirname(SETTINGS))
    run("[ ! -L /sbin ] || { rm /sbin; mkdir /sbin; }")  # The scripts look there first.

    for name in "modem", "phone":
        run(f"ip netns add {name}; ip -n {name} link set lo up; ip -n {name} addr add 1.1.1.1/32 dev lo;"
            f"ip -n {name} addr add 8.8.8.8/32 dev lo")
        subprocess.Popen(["ip", "netns", "exec", name, sys.executable, __file__, "internet", name])
    run("ip link set lo up; ip link add rmnet0 type veth peer name m0 netns modem; ip link set rmnet0 up;"
        "ip addr add 100.64.0.2/24 dev rmnet0; ip -n modem addr add 100.64.0.1/24 dev m0; ip -n modem link set m0 up;"
        "ip route add default via 100.64.0.1 dev rmnet0;"
        "iptables-legacy -P INPUT ACCEPT; iptables-legacy -t mangle -L; ip6tables-legacy -t mangle -L")
    run("mkdir -p /run/dev /dev/bus/usb; mount -t devtmpfs none /run/dev; mount --bind /run/dev/bus/usb /dev/bus/usb")
    wait_for("internet over the modem", lambda: way() == "modem")


def traces():
    """Everything the package could change."""
    routes = run("ip -4 rule; ip -4 route show table all | grep -v cache; ip -4 addr")
    firewall = run("iptables-legacy-save; ip6tables-legacy-save")
    firewall = "\n".join(line for line in firewall.splitlines() if line and line[0] in "-*")
    return f"{routes}{firewall}\nDNS: {read('/run/dns')}\nactive: {read(APP + '/runtime/active')}" \
           f"\nwired CarPlay: {properties.get('persist.ium.support')}"


class Service:
    def __init__(self, booted=True, **settings):
        self.booted = booted
        self.settings = settings

    def __enter__(self):
        self.log = open("/run/log", "w")
        write(SETTINGS, "enabled=1\nstore-route=1\n" + "".join(f"{n}={v}\n" for n, v in self.settings.items()))
        self.start()
        return self

    def __exit__(self, *_):
        self.kill(signal.SIGTERM)

    def start(self):
        self.process = subprocess.Popen([*SHELL.split(), f"{APP}/svc/tether.sh"], stdout=self.log, stderr=self.log,
                                        start_new_session=True)
        write("/run/pid", f"{self.process.pid}\n")
        if self.booted:
            wait_for("start", lambda: "Ready" in read("/run/log"))

    def kill(self, number):
        with contextlib.suppress(ProcessLookupError):
            self.process.send_signal(number)
        self.process.wait()

    def status(self, text, seconds=15):
        wait_for(f'status "{text}"', lambda: read(f"{APP}/runtime/status").startswith(text), seconds)

    def set(self, **settings):
        write(SETTINGS, "".join(f"{name.replace('_', '-')}={value}\n" for name, value in settings.items()))
        self.hook("settings-changed.sh enabled")

    @staticmethod
    def hook(command):
        return run(f"cd {APP} && PATH=/data/nemesis/bin:$PATH {SHELL} {APP}/scripts/{command}")


@contextlib.contextmanager
def phone(*kind):
    process = subprocess.Popen(["ip", "netns", "exec", "phone", sys.executable, f"{HERE}/phone.py", *(kind or ["ncm"])])
    try:
        yield process
        assert process.poll() is None, "the phone found something wrong"
    finally:
        # First the cable: the kernel would wait for an answer of the phone that is being ended.
        with contextlib.suppress(OSError), open("/sys/devices/platform/vhci_hcd.0/detach", "w") as port:
            port.write("0")  # Fails if the iPhone is the host: it has left the port already.
        process.kill()
        process.wait()
        wait_for("free USB port", lambda: not glob.glob("/sys/devices/platform/vhci_hcd.0/usb*/*-1"))


@contextlib.contextmanager
def connected(protocol="ncm"):
    with Service() as service, phone(protocol):
        service.status(PUBLISHED)
        yield service


class Car(threading.Thread):
    """The car's IpodUsbdeviceManager. While its service runs, it makes each iPhone the USB host for wired CarPlay, a few
    milliseconds after the kernel's report. One that is plugged in already it finds when it starts."""

    def __init__(self):
        super().__init__(daemon=True)
        self.taken, self.running = 0, True

    def __enter__(self):
        self.kernel = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, 15)
        self.kernel.bind((0, 1))
        self.kernel.settimeout(0.01)
        self.start()
        return self

    def __exit__(self, *_):
        self.running = False
        self.join()
        self.kernel.close()

    def port(self, state):  # What the kernel says about the head unit's port as a device.
        path = "/devices/virtual/android_usb/android0"
        self.kernel.sendto(f"change@{path}\0ACTION=change\0DEVPATH={path}\0SUBSYSTEM=android_usb\0USB_STATE={state}\0"
                           .encode(), (0, 1))

    def run(self):
        known = False
        while self.running:
            event = {}
            with contextlib.suppress(TimeoutError):
                event = dict(part.split("=", 1) for part in self.kernel.recv(8192).decode().split("\0") if "=" in part)
            serves = os.path.exists(CAR_SERVICE)
            if serves and not known:
                for device in glob.glob("/sys/devices/platform/vhci_hcd.0/usb*/*-1"):
                    if read(f"{device}/idVendor") == "05ac":
                        self.take(int(read(f"{device}/busnum")), int(read(f"{device}/devnum")))
            elif serves and (event.get("ACTION"), event.get("DEVTYPE")) == ("add", "usb_device") \
                    and event["PRODUCT"].startswith("5ac/"):
                time.sleep(0.005)
                self.take(int(event["BUSNUM"]), int(event["DEVNUM"]))
            known = serves

    def take(self, bus, device):
        with contextlib.suppress(OSError):
            usb = os.open(f"/dev/bus/usb/{bus:03}/{device:03}", os.O_RDWR)
            with contextlib.suppress(OSError):
                fcntl.ioctl(usb, 0xC0185500, struct.pack("BBHHHIxxxxQ", 0x40, 0x51, 1, 0, 0, 1000, 0))  # USBDEVFS_CONTROL
            os.close(usb)
            self.taken += 1
            self.port("CONFIGURED")


def processes():
    """The last pid in this container: each started process and thread takes one."""
    with open("/proc/loadavg") as file:
        return int(file.read().split()[-1])


# --- Tests

def test_protocols():
    for protocol in "ncm", "ecm", "rndis", "apple", "apple-ncm":
        before = traces()
        with Service() as service:
            service.status(WAITING)
            assert way() == "modem"
            start = time.monotonic()
            with phone(protocol):
                service.status(PUBLISHED)
                ready = time.monotonic() - start
                stream, name = connect(timeout=10)
                assert name == "phone"
                start = time.monotonic()
                for size in *range(400, 560), 1446, 1447, 1448, 3000000:  # Around the ends of USB packets.
                    data = os.urandom(size)
                    threading.Thread(target=lambda: (stream.write(b"%d\n" % size + data), stream.flush())).start()
                    assert hashlib.sha1(stream.read(size)).digest() == hashlib.sha1(data).digest(), "damaged data"
                speed = 2 * 3 * 8 / (time.monotonic() - start)
            service.status(WAITING)
            wait_for("cleanup", lambda: traces() == before)
            assert way() == "modem"
        print(f"    {protocol}: ready after {ready:.1f} s, {speed:.0f} Mbit/s through the pretend phone")


def test_adapters():
    """An Ethernet adapter that offers CDC too is no phone."""
    with Service() as service:
        for kind in ("ecm", "0bda:8153"), ("ncm", "0b95:1790"), ("ecm", "2357:0601"):
            with phone(*kind):
                wait_for("adapter", lambda: glob.glob("/sys/bus/usb/devices/*-1:1.1"))
                time.sleep(1)
                service.status(WAITING)
                assert not os.path.exists("/sys/class/net/usbtether0")
        assert "offers its internet" not in read("/run/log")


def test_kernel_driver():
    """Some of the cars' kernels have a driver for CDC NCM. It takes the phone first, and has to give way."""
    driver = "/sys/bus/usb/drivers/cdc_ncm/*-1:*"
    write(AUTOPROBE, "1")
    try:
        with phone():
            wait_for("kernel driver", lambda: glob.glob(driver))
            for _ in range(2):  # The second time after a service that was killed.
                with Service() as service:
                    service.status(PUBLISHED)
                    assert not glob.glob(driver)
                    assert connect(timeout=10)[1] == "phone"
        with Service() as service:
            for _ in range(5):
                with phone():
                    service.status(PUBLISHED)
                service.status(WAITING)
    finally:
        write(AUTOPROBE, "0")


def test_quiet():
    """Without an event nothing runs."""
    with Service() as service:
        service.status(WAITING)
        time.sleep(1)
        before = processes()
        time.sleep(5)
        assert processes() == before, "it works while no phone is there"
        with phone():
            service.status(PUBLISHED)
            stream, _ = connect(timeout=10)
            time.sleep(1)
            before = processes()
            for _ in range(25):  # An app that is in use.
                stream.write(b"5\nhello")
                stream.flush()
                assert stream.read(5) == b"hello"
                time.sleep(0.5)
            assert processes() == before, "it works while nothing changes"


def test_takeover():
    """What goes over the phone, and what does not."""
    with connected():
        assert way() == "phone"
        assert read("/run/dns") == "usbtether0 0 19999"
        assert way("rmnet0") == "modem", "an app that asks for the modem gets it"
        assert way_as(MANAGER, "rmnet0") == "nobody", "Manager must not use the modem"
        assert way_as(MANAGER + 1, "rmnet0") == "modem"
        assert way_as(MANAGER, "") == "phone"
        assert " usbtether0\t00000000" in " " + read("/proc/net/route").splitlines()[1], "Manager does not see the phone"
        assert "dev rmnet0" in run("ip route get 100.64.0.1")


def test_wifi():
    """The car's own hotspot comes and goes. Nothing is set up again, no connection breaks."""
    with connected() as service:
        stream, _ = connect(timeout=10)
        run(": > /run/ndc")
        run("ip netns add client; ip link add wlan0 type veth peer name c0 netns client; ip link set wlan0 up;"
            "ip addr add 192.168.43.1/24 dev wlan0; ip -n client addr add 192.168.43.9/24 dev c0; ip -n client link set c0 up;"
            "ip -n client route add default via 192.168.43.1; ip -n modem route add 192.168.43.0/24 via 100.64.0.2;"
            "echo 1 > /proc/sys/net/ipv4/ip_forward")
        wait_for("copy of the Wi-Fi's route", lambda: "192.168.43.0/24" in run("ip route show table 202"))
        client = run(f"ip netns exec client {sys.executable} -c \"import runpy; "
                     f"print(runpy.run_path('{__file__}')['way']())\"")
        assert client.strip() == "modem", f"the hotspot's clients go over {client}"
        # Public networks in the car: a usual one, one with two addresses, and a single address.
        run("ip addr add 203.0.113.5/24 dev wlan0; ip addr add 203.0.113.6/24 dev wlan0; ip addr add 198.51.100.7/32 dev wlan0")
        exceptions = lambda: re.findall(r"throw (203\.0\.113\S*|198\.51\.100\S*)", run("ip route show table 201"))
        wait_for("exceptions for them", lambda: exceptions() == ["198.51.100.7", "203.0.113.0/24"])
        run("ip addr add 192.168.44.1/24 dev wlan0")  # Another change after it.
        wait_for("copy of its route", lambda: "192.168.44.0/24" in run("ip route show table 202"))
        time.sleep(0.5)
        assert len(exceptions()) == 2, "an exception is gone"
        run("ip netns del client; ip link del wlan0 2>/dev/null; true")
        wait_for("removal", lambda: not re.search(r"203\.0\.113|198\.51\.100|192\.168\.4", run("ip route show table all")))
        time.sleep(0.5)
        assert not read("/run/ndc"), "the DNS was set again"
        stream.write(b"5\nhello")
        stream.flush()
        assert stream.read(5) == b"hello"
        assert way() == "phone"
        service.status(PUBLISHED)


def test_modem_changes():
    """The modem gets another address and loses its route. The copy of the original routes follows."""
    with connected():
        run("ip addr add 100.64.0.3/24 dev rmnet0")
        wait_for("rule for the new address", lambda: "from 100.64.0.3" in run("ip rule"))
        run("ip addr del 100.64.0.3/24 dev rmnet0; ip route del default via 100.64.0.1")
        wait_for("removal", lambda: "from 100.64.0.3" not in run("ip rule") and
                 "100.64.0.1" not in run("ip route show table 202"))
        assert way() == "phone"
        run("ip route prepend default via 100.64.0.1 dev rmnet0")  # In front, as Android does it.
        wait_for("new route", lambda: "100.64.0.1" in run("ip route show table 202"))
        wait_for("the phone in front again", lambda: "usbtether0" in run("ip route show table main").split("\n")[0])
        assert way() == "phone" and way("rmnet0") == "modem"


@contextlib.contextmanager
def no_phone_internet():
    run("ip -n phone addr del 1.1.1.1/32 dev lo; ip -n phone addr del 8.8.8.8/32 dev lo")
    try:
        yield
    finally:
        run("ip -n phone addr add 1.1.1.1/32 dev lo; ip -n phone addr add 8.8.8.8/32 dev lo")


def test_no_internet():
    """A phone that passes on no internet. The car's own connection stays."""
    with Service() as service, phone():
        with no_phone_internet():
            end = time.monotonic() + 6
            while time.monotonic() < end:
                assert way() == "modem", "the car has lost its own connection"
                assert not read("/run/dns")
            service.status(NO_INTERNET)
            assert NO_INTERNET in read("/run/nemesis"), "Manager was not told"
        service.status(PUBLISHED, 10)
        assert way() == "phone"


def test_lost_internet():
    """The phone's internet ends on the way, and comes back."""
    with connected() as service:
        with no_phone_internet():
            start = time.monotonic()
            wait_for("way back to the modem", lambda: way() == "modem", 25)
            print(f"    back on the modem after {time.monotonic() - start:.0f} s")
            service.status(NO_INTERNET)
        service.status(PUBLISHED, 10)
        assert way() == "phone"


def test_settings():
    before = traces()
    with connected() as service:
        service.set(enabled=1, store_route=0)
        service.status("IPv4 active. Store route is off.")
        assert way() == "phone" and "usbtether0" not in run("ip route show table main")
        assert "NTETH_MGR" not in traces()
        service.set(enabled=0, store_route=1)
        service.status("USB tethering is off.")
        wait_for("cleanup", lambda: traces() == before)
        service.set(enabled=1, store_route=1)
        service.status(PUBLISHED)
        assert service.hook("status.sh") == f"status={PUBLISHED}\n"
        service.kill(signal.SIGTERM)
        assert service.hook("status.sh") == "status=USB tethering service is stopped.\n"
        service.set(enabled=0, store_route=1)
        service.start()
        service.status("USB tethering is off.")


def test_stop():
    """However it ends, nothing stays, and it can start again at once."""
    before = traces()
    with connected() as service:
        for number in signal.SIGTERM, signal.SIGKILL, signal.SIGKILL:
            service.kill(number)
            service.start()
            service.status(PUBLISHED)
        service.kill(signal.SIGKILL)
        run(UNINSTALL)  # Comes back when all is done.
        assert traces() == before
        # At any moment while it sets things up.
        for delay in range(0, 600, 25):
            service.start()
            wait_for("first change", lambda: read(f"{APP}/runtime/active"))
            time.sleep(delay / 1000)
            service.kill(signal.SIGKILL)
            run(UNINSTALL)
            assert traces() == before, f"left after {delay} ms:\n{traces()}"


def test_unplugged_while_starting():
    before = traces()
    with Service() as service:
        for delay in range(0, 1000, 125):
            with phone():
                time.sleep(delay / 1000)
            wait_for("cleanup", lambda: traces() == before)
        with phone():
            service.status(PUBLISHED)


def test_old_ndc():
    """KitKat's other form of clearifaceforuidrange."""
    write("/run/legacy-ndc", "")
    try:
        with connected():
            assert read(f"{APP}/runtime/dns") == "0 19999"
        wait_for("cleanup", lambda: not read("/run/dns"))
    finally:
        os.remove("/run/legacy-ndc")


def test_others_rules():
    """Another package uses the same routing table. It is left alone."""
    clean = traces()
    run("ip rule add pref 17000 from 192.0.2.1 lookup 201")
    rules = run("ip rule")
    with Service() as service, phone():
        wait_for("refusal", lambda: "Another package" in read("/run/log"))
        time.sleep(0.5)
        assert way() == "modem", "the car has lost its own connection"
        assert run("ip rule") == rules and not read(f"{APP}/runtime/active"), "something was changed"
        run("ip rule del pref 17000")
        service.status(PUBLISHED, 5)
    wait_for("cleanup", lambda: traces() == clean)


@contextlib.contextmanager
def other_connection(number):
    """Another package's internet, here by the modem. YAWL AA Tunnel's rule has the number 17690, a USB Ethernet adapter's
    7720. Each is asked before this package's."""
    run(f"ip route add default via 100.64.0.1 dev rmnet0 table 77; ip rule add pref {number} iif lo lookup 77")
    try:
        yield
    finally:
        run(f"ip rule del pref {number}; ip route flush table 77")


def test_other_connection():
    """Another package's connection goes first. The phone waits behind it, without taking anything, and follows at once."""
    for number in 17690, 7720:
        with Service() as service:
            with other_connection(number), phone():
                service.status(BEHIND)
                time.sleep(3)
                service.status(BEHIND)
                assert way() == "modem" and not read("/run/dns") and "lookup 201" not in run("ip rule")
                assert read("/run/log").count("goes first") == 1, "it does not wait for an event"
            service.status(WAITING)
            with phone():
                with other_connection(number):
                    service.status(BEHIND)
                service.status(PUBLISHED, 2)
                assert way() == "phone"


def test_other_connection_meanwhile():
    """It comes and goes while the phone is in use. Nothing is set up again, also not when the phone's internet ends."""
    with connected() as service:
        run(": > /run/ndc")
        for _ in range(3):
            with other_connection(7720):
                service.status(BEHIND)
                assert way() == "modem"
            service.status(PUBLISHED, 2)
            assert way() == "phone"
        assert not read("/run/ndc"), "the DNS was set again"
        with other_connection(7720):
            service.status(BEHIND)
            with no_phone_internet():
                assert connect()[1] == "modem"
                time.sleep(11)
                service.status(BEHIND)


def test_first_in_main():
    """The other connection is in the main table too, and checks that it is first there. It is not pushed aside, or both
    would go on for ever. Without it the phone is first again."""
    def first():
        return run("ip route show table main").splitlines()[0]

    other = "default via 100.64.0.9 dev rmnet0 onlink"
    with connected() as service:
        assert "usbtether0" in first()
        with other_connection(7720):
            run(f"ip route prepend {other}")
            service.status(BEHIND)
            time.sleep(1)
            assert "100.64.0.9" in first(), "the other connection was pushed aside"
            run("ip route del default dev usbtether0; ip route add 198.51.100.0/24 dev rmnet0")  # Any change.
            time.sleep(1)
            assert "100.64.0.9" in first(), "the other connection was pushed aside"
            run(f"ip route del {other}")
        service.status(PUBLISHED, 2)
        wait_for("the phone in front", lambda: "usbtether0" in first(), 2)
        run("ip route del 198.51.100.0/24")


def users_by(interface):
    return {user for name, first, last in map(str.split, read("/run/dns").splitlines()) if name == interface
            for user in range(int(first), int(last) + 1)}


def give_back(what):
    """Another package gives DNS back: the lines with this go."""
    write("/run/dns", "".join(f"{line}\n" for line in read("/run/dns").splitlines() if what not in line))


def test_others_dns():
    """Other packages have set the DNS of some users. They keep it, and everybody else asks over the phone."""
    everybody = set(range(20000))
    others = {0, 1013, MANAGER, 10051, 19999}
    for given_back in False, True:
        write("/run/dns", "".join(f"other0 {user} {user}\n" for user in others))
        before = read("/run/dns")
        with Service() as service:
            with phone():
                service.status(f"{PUBLISHED} Some apps' DNS")
                assert way() == "phone"
                assert users_by("usbtether0") == everybody - others and users_by("other0") == others
                if given_back:  # One of them, and then the rest.
                    give_back("other0 10051")
                    wait_for("the first user", lambda: 10051 in users_by("usbtether0"))
                    give_back("other0")
                    wait_for("everybody", lambda: read(f"{APP}/runtime/status") == PUBLISHED, 40)
                    assert users_by("usbtether0") == everybody
            service.status(WAITING)
            wait_for("cleanup", lambda: not users_by("usbtether0"))
            assert read("/run/dns") == ("" if given_back else before), "somebody else's DNS is gone"
        write("/run/dns", "")


def test_others_dns_meanwhile():
    """The phone's internet ends while the others' users are about to be asked for again. That does not wait."""
    write("/run/dns", "other0 10051 10051\n")
    with Service() as service, phone():
        service.status(f"{PUBLISHED} Some apps' DNS")
        time.sleep(7)  # Asked for again after 2, 6, 14 and 30 seconds.
        with no_phone_internet():
            ended = time.monotonic()
            while way() != "modem":
                assert time.monotonic() - ended < 20, "it waits for the DNS"
            service.status(NO_INTERNET)
        service.status(f"{PUBLISHED} Some apps' DNS", 10)
    run(UNINSTALL)
    write("/run/dns", "")


def test_everybodys_dns():
    """Another package has set it for everybody while the phone had no internet yet. It stays, and the car's connection too."""
    with Service() as service, phone():
        with no_phone_internet():
            service.status(NO_INTERNET)
            write("/run/dns", "tunnel 0 19999\n")
        wait_for("refusal", lambda: "DNS: 400" in read("/run/log"))
        time.sleep(0.5)
        assert way() == "modem"
    run(UNINSTALL)
    assert read("/run/dns") == "tunnel 0 19999", "the tunnel's DNS is gone"
    write("/run/dns", "")


def test_others_numbers():
    """Another package's rules have the same numbers. They stay, and do not keep this package from taking its own down."""
    def rules(what):
        for number in 17708, 17709, 17710, 32765:
            run(f"ip rule {what} pref {number} from 192.0.2.1 lookup 78")

    clean = traces()
    for first in True, False:  # They are there before the phone, or come while it is in use.
        if first:
            rules("add")
        with Service() as service:
            with phone():
                service.status(PUBLISHED)
                if not first:
                    rules("add")
                time.sleep(0.5)
                assert way() == "phone"
                service.status(PUBLISHED)
            service.status(WAITING)
            wait_for("cleanup", lambda: not read(f"{APP}/runtime/active"))
            assert run("ip rule").count("lookup 78") == 4, "somebody else's rule is gone"
            rules("del")
            assert traces() == clean


def test_table_in_use():
    """Another package has routes in the table for the Store route. Apps go online without it."""
    run("ip route add blackhole 192.0.2.0/24 table 202")
    with Service() as service, phone():
        service.status("IPv4 active. Store route unavailable.")
        assert way() == "phone"
    run(UNINSTALL)
    assert "192.0.2.0/24" in run("ip route show table 202"), "somebody else's route is gone"
    run("ip route flush table 202")


def wired_carplay():
    """Whether the car's service runs now, and whether it would after a restart."""
    return os.path.exists(CAR_SERVICE), not os.path.exists(CAR_DISABLED)


def java():
    """How often pm and am have been started. Each start costs the car a second of a processor."""
    return len(re.findall("^(pm|am) ", read("/run/android"), re.M))


def test_iphone():
    """The car would take each iPhone for wired CarPlay. Its service is switched off, so each one shares its internet."""
    with Service() as service, Car() as car:
        wait_for("wired CarPlay to be off", lambda: wired_carplay() == (False, False))
        for _ in range(5):
            with phone("apple-ncm"):
                service.status(PUBLISHED)
                assert way() == "phone"
            service.status(WAITING)
        assert not car.taken


def test_iphone_for_carplay():
    """The setting gives iPhones to the car or takes them. One that the car has already stays there until unplugged."""
    with Service(iphone=0) as service, Car() as car:
        with phone("apple-ncm"):
            service.status(TAKEN)
            assert car.taken == 1 and way() == "modem" and not java()
            service.set(enabled=1, iphone=1)
            service.status(TAKEN + " Unplug it")
            wait_for("wired CarPlay to be off", lambda: wired_carplay() == (False, False))
        car.port("DISCONNECTED")
        service.status(WAITING)
        with phone("apple-ncm"):
            service.status(PUBLISHED)
            service.set(enabled=1, iphone=0)
            service.status(TAKEN)
            assert car.taken == 2 and wired_carplay() == (True, True)
        car.port("DISCONNECTED")
        service.set(enabled=1, iphone=1)
        wait_for("wired CarPlay to be off", lambda: wired_carplay() == (False, False))
        service.set(enabled=0, iphone=1)
        wait_for("wired CarPlay to be on", lambda: wired_carplay() == (True, True))


def test_iphone_after_a_restart():
    """Android remembers the switch. The iPhone is plugged in already, and Android is not up yet."""
    with Service():
        wait_for("wired CarPlay to be off", lambda: wired_carplay() == (False, False))
    assert wired_carplay() == (False, False), "the car would take the iPhone at the next start"
    write("/run/android", "")
    properties.put("sys.boot_completed", "")
    with Car() as car, phone("apple-ncm"), Service(booted=False) as service:
        time.sleep(0.5)
        assert not read("/run/log") and not read("/run/android") and not read(f"{APP}/runtime/active"), \
            "it did not wait for Android"
        properties.put("sys.boot_completed", "1")
        service.status(PUBLISHED)
        assert not car.taken and not java()


def test_wired_carplay():
    """However it goes, uninstalling leaves the car as it was."""
    with Service() as service:  # Uninstalled in the middle of switching off.
        wait_for("pm", java)
        service.kill(signal.SIGKILL)
        run(UNINSTALL)
        assert properties.get("persist.ium.support") == "carplay" and wired_carplay()[1]
    run(f"touch {CAR_SERVICE}; rm -f {CAR_DISABLED}")
    with Service() as service:  # The last word counts.
        for iphone in 0, 1, 0, 1, 0:
            service.set(enabled=1, iphone=iphone)
            time.sleep(0.03)
        time.sleep(1.5)
        assert wired_carplay() == (True, True)
    properties.put("persist.ium.support", "none")  # Left by 0.2.1 and a power cut.
    with Service():
        wait_for("CarPlay in the car's menus", lambda: properties.get("persist.ium.support") == "carplay")
    run(UNINSTALL)
    write("/run/no-car-service", "")  # Another car.
    try:
        with Service() as service, phone("apple-ncm"):
            service.status(PUBLISHED)
            assert "cannot be switched off in this car" in read("/run/log")
        assert run(f"{UNINSTALL}; echo $?") == "0\n"
    finally:
        os.remove("/run/no-car-service")


def main():
    if sys.argv[1:2] == ["internet"]:
        serve_internet(sys.argv[2])
    os.environ["PYTHONPATH"] = HERE  # For what runs as another user or elsewhere.
    names = sys.argv[1:]
    build_head_unit()
    untouched = traces()
    failed = 0
    try:
        write(AUTOPROBE, "0")  # Keeps the kernel's own tethering drivers off the pretend phone.
        for name, test in list(globals().items()):
            if not name.startswith("test_") or names and name[5:] not in names:
                continue
            start = time.monotonic()
            print(name[5:].replace("_", " "), flush=True)
            write("/run/android", "")
            run(f"touch {CAR_SERVICE}; rm -f {CAR_DISABLED}")
            try:
                test()
                wait_for("cleanup", lambda: traces() == untouched)
                run(UNINSTALL)
                assert wired_carplay()[1], "wired CarPlay stays off"
                print(f"    passed, {time.monotonic() - start:.0f} s", flush=True)
            except AssertionError as error:
                failed += 1
                line = traceback.extract_tb(error.__traceback__)[1].lineno
                print(f"    FAILED in line {line}: {error}\n--- log\n{read('/run/log')}\n--- cleanup", flush=True)
                print(run(f"{UNINSTALL}; echo ended with $?") + traces(), flush=True)
    finally:
        signal.signal(signal.SIGINT, signal.SIG_IGN)
        write(AUTOPROBE, "1")  # The kernel is the computer's own.
        run("for n in phone modem; do ip netns pids $n; done | xargs -r kill", check=False)
    sys.exit(f"{failed} failed" if failed else 0)


if __name__ == "__main__":
    main()
