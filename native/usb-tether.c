// SPDX-License-Identifier: AGPL-3.0-only
// USB host transports and a nonpersistent Ethernet TAP for the KitKat head unit.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <libusb.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define IFACE "usbtether0"
#define FRAME_MAX 1514
#define RX_MAX 65536
#define CONTROL_TIMEOUT 1000
#define ETH_HEADER 14

enum protocol { RNDIS, ECM, NCM, APPLE };

struct link {
    libusb_device_handle *usb;
    enum protocol protocol;
    int control, data, alternate, mac_string, tap;
    unsigned char input, output, mac[6];
    unsigned out_packet, rx_size, tx_size, tx_align, tx_divisor, tx_remainder;
    uint16_t sequence;
    bool apple_ncm;
    atomic_bool rx_failed;
    atomic_bool received;
};

static volatile sig_atomic_t stopping;
static const char *probe_marker;

static void stop(int sig) {
    (void)sig;
    stopping = 1;
}

static unsigned read16(const unsigned char *p) {
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

static uint32_t read32(const unsigned char *p) {
    return read16(p) | (uint32_t)read16(p + 2) << 16;
}

static void write16(unsigned char *p, unsigned val) {
    p[0] = val;
    p[1] = val >> 8;
}

static void write32(unsigned char *p, uint32_t val) {
    write16(p, val);
    write16(p + 2, val >> 16);
}

struct probe_packet {
    struct in_addr peer;
    unsigned local_port, peer_port, tcp_flags;
};

static unsigned network16(const unsigned char *p) {
    return (unsigned)p[0] << 8 | p[1];
}

static bool parse_probe_packet(const unsigned char *packet, unsigned size, bool outbound,
                               struct probe_packet *probe) {
    if (size < ETH_HEADER + 20 || network16(packet + 12) != 0x0800) return false;
    const unsigned char *ip = packet + ETH_HEADER;
    unsigned header = (ip[0] & 15) * 4;
    unsigned length = network16(ip + 2);
    if ((ip[0] >> 4) != 4 || header < 20 || length < header || length > size - ETH_HEADER ||
        (network16(ip + 6) & 0x1fff)) return false;
    const unsigned char *peer = ip + (outbound ? 16 : 12);
    // Restrict traces to the two public endpoints used by the built-in probes.
    if (read32(peer) != 0x01010101 && read32(peer) != 0x08080808) return false;
    const unsigned char *payload = ip + header;
    unsigned port_offset = outbound ? 2 : 0;
    unsigned peer_port = length >= header + 4 ? network16(payload + port_offset) : 0;
    bool dns = ip[9] == IPPROTO_UDP && peer_port == 53 && length >= header + 8;
    bool tcp = ip[9] == IPPROTO_TCP && peer_port == 443 && length >= header + 20;
    if (!dns && !tcp) return false;
    memcpy(&probe->peer, peer, sizeof(probe->peer));
    probe->local_port = network16(payload + (2 - port_offset));
    probe->peer_port = peer_port;
    probe->tcp_flags = tcp ? payload[13] : 0;
    return true;
}

static bool trace_packet(const unsigned char *packet, unsigned size, bool outbound,
                         struct probe_packet *probe) {
    if (!probe_marker || !parse_probe_packet(packet, size, outbound, probe)) return false;
    FILE *marker = fopen(probe_marker, "r");
    if (!marker) return false;
    unsigned address, local_port, peer_port;
    int fields = fscanf(marker, "%u %u %u", &address, &local_port, &peer_port);
    fclose(marker);
    return fields == 3 && address == ntohl(probe->peer.s_addr) &&
           local_port == probe->local_port && peer_port == probe->peer_port;
}

static void report_trace(const char *direction, const struct probe_packet *probe,
                         const char *result, int bytes, unsigned expected) {
    char address[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &probe->peer, address, sizeof(address));
    if (probe->peer_port == 443) {
        printf("USB probe %s TCP %s:443 local-port=%u flags=0x%02x %s (%d/%u bytes)\n",
               direction, address, probe->local_port, probe->tcp_flags, result, bytes, expected);
    } else {
        printf("USB probe %s DNS %s:53 local-port=%u %s (%d/%u bytes)\n",
               direction, address, probe->local_port, result, bytes, expected);
    }
}

static bool is_apple(const struct libusb_device_descriptor *d) {
    return d->idVendor == 0x05ac && d->idProduct >= 0x1290 && d->idProduct <= 0x12bf;
}

static bool protocol_of(const struct libusb_interface_descriptor *i, bool apple,
                        enum protocol *protocol) {
    unsigned cls = i->bInterfaceClass, sub = i->bInterfaceSubClass, p = i->bInterfaceProtocol;
    if (apple) {
        if (cls != 255 || sub != 253 || p != 1) return false;
        *protocol = APPLE;
    } else if ((cls == 0xe0 && sub == 1 && p == 3) ||
               (cls == 2 && sub == 2 && p == 0xff) ||
               (cls == 0xef && sub == 4 && p == 1)) {
        *protocol = RNDIS;
    } else if (cls == 2 && sub == 0x0d && p == 0) {
        *protocol = NCM;
    } else if (cls == 2 && sub == 6 && p == 0) {
        *protocol = ECM;
    } else {
        return false;
    }
    return true;
}

static bool endpoints(const struct libusb_interface_descriptor *alt, struct link *link) {
    unsigned char in = 0, out = 0;
    unsigned packet = 0;
    for (unsigned n = 0; n < alt->bNumEndpoints; n++) {
        const struct libusb_endpoint_descriptor *ep = &alt->endpoint[n];
        if ((ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) != LIBUSB_TRANSFER_TYPE_BULK)
            continue;
        if (ep->bEndpointAddress & LIBUSB_ENDPOINT_IN) in = ep->bEndpointAddress;
        else {
            out = ep->bEndpointAddress;
            packet = ep->wMaxPacketSize & 0x7ff;
        }
    }
    if (!in || !out || !packet) return false;
    link->data = alt->bInterfaceNumber;
    link->alternate = alt->bAlternateSetting;
    link->input = in;
    link->output = out;
    link->out_packet = packet;
    return true;
}

static bool describe(const struct libusb_config_descriptor *cfg, bool apple, struct link *link) {
    for (unsigned n = 0; n < cfg->bNumInterfaces; n++) {
        const struct libusb_interface *iface = &cfg->interface[n];
        if (!iface->num_altsetting) continue;
        const struct libusb_interface_descriptor *ctrl = &iface->altsetting[0];
        if (!protocol_of(ctrl, apple, &link->protocol)) continue;
        link->control = ctrl->bInterfaceNumber;
        link->mac_string = 0;
        int data = -1;
        for (int pos = 0; pos + 2 <= ctrl->extra_length;) {
            const unsigned char *d = ctrl->extra + pos;
            int length = d[0];
            if (length < 2 || length > ctrl->extra_length - pos) break;
            if (length >= 5 && d[1] == 0x24 && d[2] == 6 && d[3] == link->control)
                data = d[4];  // CDC Union master/slave.
            if (length >= 13 && d[1] == 0x24 && d[2] == 0x0f) link->mac_string = d[3];
            pos += length;
        }
        if (apple) {
            for (int alt = 0; alt < iface->num_altsetting; alt++)
                if (endpoints(&iface->altsetting[alt], link)) return true;
            continue;
        }
        for (unsigned idx = 0; idx < cfg->bNumInterfaces; idx++) {
            const struct libusb_interface *candidate = &cfg->interface[idx];
            for (int a = 0; a < candidate->num_altsetting; a++) {
                const struct libusb_interface_descriptor *alt = &candidate->altsetting[a];
                if (alt->bInterfaceClass != 0x0a) continue;
                // Some RNDIS gadgets omit the CDC union descriptor.
                int expected = data < 0 && link->protocol == RNDIS ? link->control + 1 : data;
                if (alt->bInterfaceNumber == expected && endpoints(alt, link)) return true;
            }
        }
    }
    return false;
}

static int control(struct link *l, unsigned type, unsigned req, unsigned value,
                   unsigned char *data, unsigned length) {
    // Apple's Ethernet vendor requests use index 2, including in configurations
    // where the actual Ethernet interface descriptor has a different number.
    unsigned index = l->protocol == APPLE ? 2 : (unsigned)l->control;
    return libusb_control_transfer(l->usb, type, req, value, index, data, length,
                                   CONTROL_TIMEOUT);
}

static int rndis_command(struct link *l, unsigned char *cmd, unsigned length,
                         unsigned char *reply, unsigned minimum) {
    if (control(l, 0x21, 0, 0, cmd, length) != (int)length) return -1;
    for (int attempt = 0; attempt < 10 && !stopping; attempt++) {
        int n = control(l, 0xa1, 1, 0, reply, 1024);
        if (n >= 16 && read32(reply) == (read32(cmd) | 0x80000000) &&
            read32(reply + 8) == read32(cmd + 8)) {
            unsigned size = read32(reply + 4);
            return size >= minimum && size <= (unsigned)n && !read32(reply + 12)
                ? (int)size : -1;
        }
        if (n == LIBUSB_ERROR_NO_DEVICE) break;
        usleep(20000);
    }
    return -1;
}

static bool setup_rndis(struct link *l) {
    unsigned char reply[1024], request[32] = {0};
    write32(request, 2);  // Initialize.
    write32(request + 4, 24);
    write32(request + 8, 1);
    write32(request + 12, 1);
    write32(request + 20, 16384);
    if (rndis_command(l, request, 24, reply, 52) < 0 || read32(reply + 36) < FRAME_MAX + 44)
        return false;
    l->rx_size = 16384;

    memset(request, 0, sizeof(request));
    write32(request, 4);  // Query the host-side Ethernet address.
    write32(request + 4, 28);
    write32(request + 8, 2);
    write32(request + 12, 0x01010102);  // OID_802_3_CURRENT_ADDRESS.
    int size = rndis_command(l, request, 28, reply, 24);
    if (size >= 30 && read32(reply + 16) == 6 && read32(reply + 20) >= 16 &&
        read32(reply + 20) <= (unsigned)size - 14)
        memcpy(l->mac, reply + 8 + read32(reply + 20), sizeof(l->mac));

    write32(request, 5);  // Set the receive filter.
    write32(request + 4, 32);
    write32(request + 8, 3);
    write32(request + 12, 0x0001010e);  // OID_GEN_CURRENT_PACKET_FILTER.
    write32(request + 16, 4);
    write32(request + 20, 20);
    write32(request + 28, 0x0d);  // Directed, all multicast, broadcast.
    return rndis_command(l, request, 32, reply, 16) >= 0;
}

static bool valid_alignment(unsigned val) {
    return val >= 4 && val <= 256 && !(val & (val - 1));
}

static bool setup_ncm(struct link *l) {
    unsigned char params[28] = {0};
    if (control(l, 0xa1, 0x80, 0, params, sizeof(params)) < (int)sizeof(params) ||
        !(read16(params + 2) & 1)) return false;  // Require NTB16.
    // Some gadgets omit SET_NTB_FORMAT when NTB16 is the only supported size.
    if ((read16(params + 2) & 2) && control(l, 0x21, 0x84, 0, NULL, 0) < 0) return false;
    l->rx_size = read32(params + 4);
    if (l->rx_size < 2048) return false;
    if (l->rx_size > 16384) l->rx_size = 16384;
    l->tx_size = read32(params + 16);
    l->tx_divisor = read16(params + 20);
    l->tx_remainder = read16(params + 22);
    l->tx_align = read16(params + 24);
    if (!valid_alignment(l->tx_divisor)) l->tx_divisor = 4;
    if (!valid_alignment(l->tx_align)) l->tx_align = 4;
    if (l->tx_size < FRAME_MAX + 28) return false;
    if (l->tx_remainder >= l->tx_divisor) l->tx_remainder = 0;
    l->tx_remainder = (l->tx_remainder - ETH_HEADER) & (l->tx_divisor - 1);
    unsigned char max_size[4];
    write32(max_size, l->rx_size);
    if (control(l, 0x21, 0x86, 0, max_size, sizeof(max_size)) != (int)sizeof(max_size))
        return false;
    // NTB16 without per-datagram CRC is the default; devices may omit this request.
    (void)control(l, 0x21, 0x8a, 0, NULL, 0);
    return true;
}

static bool valid_mac(const unsigned char *mac) {
    const unsigned char zero[6] = {0};
    return !(mac[0] & 1) && memcmp(mac, zero, sizeof(zero)) != 0;
}

static bool setup(struct link *l) {
    l->rx_size = 16384;
    if (l->protocol == NCM && !setup_ncm(l)) return false;
    if (l->alternate && libusb_set_interface_alt_setting(l->usb, l->data, l->alternate) < 0)
        return false;
    if (l->protocol == RNDIS) return setup_rndis(l);
    if (l->protocol == APPLE) {
        unsigned char reply[64];
        if (control(l, 0xc0, 0, 0, reply, sizeof(reply)) < 6) return false;
        memcpy(l->mac, reply, sizeof(l->mac));
        l->apple_ncm = control(l, 0x41, 4, 0, NULL, 0) == 0;
        l->rx_size = l->apple_ncm ? RX_MAX : FRAME_MAX + 2;
        return valid_mac(l->mac);
    }
    if (l->mac_string) {
        unsigned char str[32];
        if (libusb_get_string_descriptor_ascii(l->usb, l->mac_string, str, sizeof(str)) == 12) {
            for (int i = 0; i < 6; i++) {
                char byte[3] = {(char)str[2 * i], (char)str[2 * i + 1], 0};
                char *end;
                l->mac[i] = strtoul(byte, &end, 16);
                if (end != byte + 2) {
                    memset(l->mac, 0, sizeof(l->mac));
                    break;
                }
            }
        }
    }
    // NCM gadgets without control filters can leave this request unimplemented.
    int r = control(l, 0x21, 0x43, 0x0e, NULL, 0);
    return r == 0 || (l->protocol == NCM && r == LIBUSB_ERROR_PIPE);
}

static int create_tap(const struct link *l) {
    if (if_nametoindex(IFACE)) {
        fprintf(stderr, "%s already exists; waiting for it to be released\n", IFACE);
        return -1;
    }
    int fd = open("/dev/tun", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;

    struct ifreq req = {.ifr_name = IFACE, .ifr_flags = IFF_TAP | IFF_NO_PI | IFF_TUN_EXCL};
    int sock = -1;
    if (ioctl(fd, TUNSETIFF, &req) < 0) goto failed;
    sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0) goto failed;
    req.ifr_hwaddr.sa_family = ARPHRD_ETHER;
    if (valid_mac(l->mac)) memcpy(req.ifr_hwaddr.sa_data, l->mac, 6);
    else {
        // Linux generates a locally administered address when allocating the TAP.
        if (ioctl(sock, SIOCGIFHWADDR, &req) < 0) goto failed;
    }
    if (ioctl(sock, SIOCSIFHWADDR, &req) < 0 || ioctl(sock, SIOCGIFFLAGS, &req) < 0)
        goto failed;
    req.ifr_flags |= IFF_UP;
    if (ioctl(sock, SIOCSIFFLAGS, &req) < 0) goto failed;
    close(sock);
    return fd;

failed:
    perror("configure " IFACE " TAP");
    if (sock >= 0) close(sock);
    close(fd);
    return -1;
}

static void deliver(struct link *l, const unsigned char *packet, unsigned size) {
    if (size < ETH_HEADER || size > FRAME_MAX || (packet[12] == 0x86 && packet[13] == 0xdd)) return;
    struct probe_packet probe;
    bool traced = trace_packet(packet, size, false, &probe);
    ssize_t bytes = write(l->tap, packet, size);
    if (traced) report_trace("RX", &probe, bytes >= 0 ? "TAP write" : strerror(errno), (int)bytes, size);
    if (bytes == (ssize_t)size) atomic_store(&l->received, true);
}

static void receive_ncm(struct link *l, const unsigned char *bytes, unsigned size) {
    if (size < 12 || read32(bytes) != 0x484d434e) return;
    if (l->apple_ncm) {
        // Apple regular tethering has a fixed NDP offset and pointer count.
        // Its lengths are not required to follow standard CDC NCM.
        const unsigned ndp = 12, end = 12 + 8 + 22 * 4;
        if (size < end || read16(bytes + 10) != ndp || read32(bytes + ndp) != 0x304d434e)
            return;
        for (unsigned entry = ndp + 8; entry < end; entry += 4) {
            unsigned offset = read16(bytes + entry), length = read16(bytes + entry + 2);
            if (offset < end || offset > size || length > size - offset || !length) break;
            deliver(l, bytes + offset, length);
        }
        return;
    }
    if (read16(bytes + 4) != 12) return;
    unsigned block = read16(bytes + 8);
    if (block < 12 || block > size) return;
    unsigned ndp = read16(bytes + 10);
    for (unsigned tables = 0; tables < 16 && ndp >= 12 && ndp <= block - 8; tables++) {
        if (read32(bytes + ndp) != 0x304d434e) break;  // NCM0.
        unsigned length = read16(bytes + ndp + 4);
        if (length < 16 || length % 4 || length > block - ndp) break;
        for (unsigned entry = 8; entry + 4 <= length; entry += 4) {
            unsigned offset = read16(bytes + ndp + entry);
            unsigned frame = read16(bytes + ndp + entry + 2);
            if (!offset || !frame) break;
            if (offset >= 12 && offset <= block && frame <= block - offset)
                deliver(l, bytes + offset, frame);
        }
        unsigned next = read16(bytes + ndp + 6);
        if (next == ndp) break;
        ndp = next;
    }
}

static void receive_rndis(struct link *l, const unsigned char *bytes, unsigned size) {
    while (size >= 44 && read32(bytes) == 1) {
        unsigned message = read32(bytes + 4);
        unsigned offset = read32(bytes + 8), length = read32(bytes + 12);
        if (message < 44 || message > size || offset < 36 || offset > message - 8 ||
            length > message - 8 - offset) break;
        deliver(l, bytes + 8 + offset, length);
        bytes += message;
        size -= message;
    }
}

static void *receive_frames(void *arg) {
    struct link *l = arg;
    unsigned char buf[RX_MAX];
    while (!stopping && !atomic_load(&l->rx_failed)) {
        int n = 0;
        int rc = libusb_bulk_transfer(l->usb, l->input, buf, l->rx_size, &n, 400);
        if (rc < 0 && rc != LIBUSB_ERROR_TIMEOUT && rc != LIBUSB_ERROR_INTERRUPTED) {
            if (rc != LIBUSB_ERROR_NO_DEVICE) fprintf(stderr, "USB receive: %s\n", libusb_error_name(rc));
            atomic_store(&l->rx_failed, true);
            break;
        }
        if (n <= 0) continue;
        if (l->protocol == RNDIS) receive_rndis(l, buf, n);
        else if (l->protocol == NCM || l->apple_ncm) receive_ncm(l, buf, n);
        else if (l->protocol == APPLE && n > 2) deliver(l, buf + 2, n - 2);
        else if (l->protocol == ECM) deliver(l, buf, n);
    }
    return NULL;
}

static bool send_frame(struct link *l, const unsigned char *packet, unsigned size) {
    unsigned char wire[FRAME_MAX + 800] = {0};
    unsigned length = size;
    const unsigned char *tx = packet;
    if (l->protocol == RNDIS) {
        length += 44;
        write32(wire, 1);
        write32(wire + 4, length);
        write32(wire + 8, 36);
        write32(wire + 12, size);
        memcpy(wire + 44, packet, size);
        // RNDIS expects a short USB transfer when the message lands on a packet boundary.
        if (length % l->out_packet == 0) length++;
        tx = wire;
    } else if (l->protocol == NCM) {
        unsigned ndp = (12 + l->tx_align - 1) & ~(l->tx_align - 1);
        unsigned offset = ndp + 16;
        offset += (l->tx_remainder - offset) & (l->tx_divisor - 1);
        length = offset + size;
        if (length % l->out_packet == 0) length++;
        if (length > sizeof(wire) || length > l->tx_size) return true;
        write32(wire, 0x484d434e);  // NCMH.
        write16(wire + 4, 12);
        write16(wire + 6, l->sequence++);
        write16(wire + 8, length);
        write16(wire + 10, ndp);
        write32(wire + ndp, 0x304d434e);
        write16(wire + ndp + 4, 16);
        write16(wire + ndp + 8, offset);
        write16(wire + ndp + 10, size);
        memcpy(wire + offset, packet, size);
        tx = wire;
    }
    struct probe_packet probe;
    bool traced = trace_packet(packet, size, true, &probe);
    int count = 0;
    int rc = libusb_bulk_transfer(l->usb, l->output, (unsigned char *)tx, length, &count, 1000);
    if (traced) report_trace("TX", &probe, rc == 0 ? "USB write" : libusb_error_name(rc), count, length);
    if (rc == 0 && l->protocol == ECM && length % l->out_packet == 0)
        rc = libusb_bulk_transfer(l->usb, l->output, wire, 0, &count, 1000);
    // Before iPhone trust has been accepted, or with hotspot disabled, the phone
    // can ignore writes. Keep the TAP alive for subsequent DHCP retries.
    if (rc == 0 || rc == LIBUSB_ERROR_TIMEOUT || rc == LIBUSB_ERROR_INTERRUPTED ||
        (rc == LIBUSB_ERROR_PIPE && l->protocol == APPLE)) return true;
    if (rc != LIBUSB_ERROR_NO_DEVICE) fprintf(stderr, "USB send: %s\n", libusb_error_name(rc));
    return false;
}

static void bridge(struct link *l) {
    static const char *const names[] = {"Android RNDIS", "USB CDC ECM", "Android CDC NCM", "iPhone USB"};
    pthread_t reader;
    if (pthread_create(&reader, NULL, receive_frames, l) != 0) return;
    printf("%s transport ready on %s%s\n", names[l->protocol], IFACE,
           l->apple_ncm ? " (Apple NCM RX)" : "");
    struct pollfd fd = {.fd = l->tap, .events = POLLIN};
    struct timespec now;
    time_t last_carrier = 0;
    unsigned misses = 0;
    while (!stopping && !atomic_load(&l->rx_failed)) {
        if (l->protocol == APPLE && atomic_load(&l->received) &&
            clock_gettime(CLOCK_MONOTONIC, &now) == 0 && now.tv_sec >= last_carrier + 3) {
            unsigned char response[64];
            int count = control(l, 0xc0, 0x45, 0, response, sizeof(response));
            last_carrier = now.tv_sec;
            if ((count == 1 && response[0] == 4) || (count >= 2 && response[1] == 4))
                misses = 0;
            else if (count > 0 && ++misses >= 2) {
                puts("iPhone Personal Hotspot link ended");
                break;
            }
        }
        int ready = poll(&fd, 1, 400);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || fd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        if (!(fd.revents & POLLIN)) continue;
        unsigned char packet[FRAME_MAX + 1];
        ssize_t n = read(l->tap, packet, sizeof(packet));
        if (n >= ETH_HEADER && n <= FRAME_MAX && (packet[12] != 0x86 || packet[13] != 0xdd) &&
            !send_frame(l, packet, (unsigned)n)) break;
    }
    atomic_store(&l->rx_failed, true);
    pthread_join(reader, NULL);
}

static bool usb_link(libusb_device *dev, struct link *l) {
    struct libusb_device_descriptor desc;
    struct libusb_config_descriptor *cfg;
    if (libusb_get_device_descriptor(dev, &desc) < 0 ||
        libusb_get_active_config_descriptor(dev, &cfg) < 0) return false;
    bool match = describe(cfg, is_apple(&desc), l);
    libusb_free_config_descriptor(cfg);
    if (!match) return false;
    int rc = libusb_open(dev, &l->usb);
    if (rc < 0) {
        fprintf(stderr, "Open USB tethering device: %s\n", libusb_error_name(rc));
        return false;
    }
    // libusb's automatic detachment is off. USB interfaces in use by another
    // driver stay with that driver.
    rc = libusb_claim_interface(l->usb, l->control);
    if (rc == 0 && l->data != l->control) rc = libusb_claim_interface(l->usb, l->data);
    bool ready = rc == 0 && setup(l);
    if (!ready) fprintf(stderr, "USB tethering interface unavailable: %s\n",
                        rc == 0 ? "phone did not initialize the link" : libusb_error_name(rc));
    if (ready) {
        l->tap = create_tap(l);
        if (l->tap < 0) perror("open " IFACE " TAP");
        else {
            bridge(l);
            close(l->tap);
        }
    }
    libusb_close(l->usb);
    return ready && l->tap >= 0;
}

static int scan(bool apple_only) {
    libusb_context *context = NULL;
    int rc = libusb_init(&context);
    if (rc < 0) {
        fprintf(stderr, "Initialize USB host support: %s\n", libusb_error_name(rc));
        return 2;
    }
    libusb_device **list;
    ssize_t count = libusb_get_device_list(context, &list);
    bool found = false;
    for (ssize_t n = 0; n < count && !stopping && !found; n++) {
        libusb_device *dev = list[n];
        if (apple_only) {
            struct libusb_device_descriptor desc;
            if (libusb_get_device_descriptor(dev, &desc) < 0 || !is_apple(&desc)) continue;
            for (unsigned idx = 0; idx < desc.bNumConfigurations && !found; idx++) {
                struct libusb_config_descriptor *cfg;
                if (libusb_get_config_descriptor(dev, idx, &cfg) < 0) continue;
                struct link link = {0};
                found = describe(cfg, true, &link);
                libusb_free_config_descriptor(cfg);
            }
        } else {
            struct link link = {0};
            found = usb_link(dev, &link);
        }
    }
    if (count >= 0) libusb_free_device_list(list, 1);
    libusb_exit(context);
    return count < 0 ? 2 : found ? 0 : 1;
}

static bool ipv4(const char *text, uint32_t *n) {
    struct in_addr addr;
    if (inet_pton(AF_INET, text, &addr) != 1) return false;
    *n = ntohl(addr.s_addr);
    return (*n >> 24) && (*n >> 24) != 127 && (*n >> 28) < 14;
}

static int prefix_bits(uint32_t mask) {
    int bits = 0;
    while (mask & 0x80000000) {
        mask <<= 1;
        bits++;
    }
    return mask ? -1 : bits;
}

static int lease(int argc, char **argv) {
    uint32_t client, gateway;
    struct in_addr netmask;
    if (!ipv4(argv[2], &client) || !ipv4(argv[3], &gateway) ||
        inet_pton(AF_INET, argv[4], &netmask) != 1) return 1;
    uint32_t mask = ntohl(netmask.s_addr), network = client & mask;
    int bits = prefix_bits(mask);
    if (bits <= 0 || bits >= 32 || gateway == client || (gateway & mask) != network ||
        (bits <= 30 && (client == network || gateway == network ||
                        client == (network | ~mask) || gateway == (network | ~mask)))) return 1;
    printf("%s %s %d", argv[2], argv[3], bits);
    int servers = 0;
    for (int i = 5; i < argc && servers < 3; i++) {
        uint32_t dns;
        if (ipv4(argv[i], &dns) && dns != client) {
            printf(" %s", argv[i]);
            servers++;
        }
    }
    if (!servers) printf(" %s", argv[3]);
    putchar('\n');
    return 0;
}

static int prefixes(void) {
    struct ifaddrs *list;
    if (getifaddrs(&list) < 0) return 1;
    for (const struct ifaddrs *a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || !a->ifa_netmask || a->ifa_addr->sa_family != AF_INET ||
            !strcmp(a->ifa_name, IFACE)) continue;
        const struct sockaddr_in *ip = (const struct sockaddr_in *)a->ifa_addr;
        const struct sockaddr_in *mask = (const struct sockaddr_in *)a->ifa_netmask;
        int bits = prefix_bits(ntohl(mask->sin_addr.s_addr));
        if (bits <= 0) continue;
        struct in_addr net = {.s_addr = ip->sin_addr.s_addr & mask->sin_addr.s_addr};
        char text[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &net, text, sizeof(text))) printf("%s/%d\n", text, bits);
    }
    freeifaddrs(list);
    return 0;
}

static bool dns_answer(const unsigned char *reply, size_t len,
                       const unsigned char *query, size_t query_len) {
    // A successful response echoes the transaction ID and question and has
    // at least one answer. A truncated or error response does not prove DNS.
    return len >= query_len + 12 && !memcmp(reply, query, 2) &&
           (reply[2] & 0xfa) == 0x80 && (reply[3] & 0x0f) == 0 &&
           reply[4] == 0 && reply[5] == 1 && (reply[6] || reply[7]) &&
           !memcmp(reply + 12, query + 12, query_len - 12);
}

static void mark_probe(const char *path, int fd, const struct sockaddr_in *peer) {
    if (!path) return;
    struct sockaddr_in local;
    socklen_t len = sizeof(local);
    if (getsockname(fd, (struct sockaddr *)&local, &len) < 0) {
        perror("USB probe local port");
        return;
    }
    FILE *marker = fopen(path, "w");
    if (!marker) {
        perror("USB probe marker");
        return;
    }
    fprintf(marker, "%u %u %u\n", ntohl(peer->sin_addr.s_addr), ntohs(local.sin_port), ntohs(peer->sin_port));
    if (fclose(marker) != 0) perror("USB probe marker");
    printf("USB probe to %s:%u uses local port %u\n", inet_ntoa(peer->sin_addr),
           ntohs(peer->sin_port), ntohs(local.sin_port));
}

static int probe_socket(int type, const struct sockaddr_in *source) {
    int fd = socket(AF_INET, type | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("USB probe open socket");
        return -1;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, IFACE, sizeof(IFACE)) < 0)
        perror("USB probe bind to " IFACE);
    else if (bind(fd, (const struct sockaddr *)source, sizeof(*source)) < 0)
        perror("USB probe bind to leased address");
    else return fd;
    close(fd);
    return -1;
}

static int check_dns(const char *source_ip, const char *server_ip, const char *trace) {
    struct sockaddr_in source = {.sin_family = AF_INET};
    struct sockaddr_in server = {.sin_family = AF_INET, .sin_port = htons(53)};
    if (inet_pton(AF_INET, source_ip, &source.sin_addr) != 1 ||
        inet_pton(AF_INET, server_ip, &server.sin_addr) != 1) return 2;
    unsigned char query[] = {
        0, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
        6, 'p', 'o', 'r', 't', 'a', 'l', 4, 'x', 'w', 't', 'k',
        5, 'c', 'l', 'o', 'u', 'd', 0, 0, 1, 0, 1
    };
    int random_fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (random_fd < 0) return 2;
    ssize_t random_size = read(random_fd, query, 2);
    close(random_fd);
    if (random_size != 2) return 2;

    int fd = probe_socket(SOCK_DGRAM, &source);
    if (fd < 0) return 2;
    mark_probe(trace, fd, &server);
    const char *operation = "connect UDP socket";
    if (connect(fd, (const struct sockaddr *)&server, sizeof(server)) < 0) goto socket_error;
    operation = "send query";
    if (send(fd, query, sizeof(query), 0) < 0) goto socket_error;

    struct pollfd waiting = {.fd = fd, .events = POLLIN};
    operation = "wait for reply";
    int ready = poll(&waiting, 1, 1500);
    if (ready < 0) goto socket_error;
    int result = 1;
    if (ready == 0) {
        fprintf(stderr, "Store DNS %s: timed out waiting for a reply\n", server_ip);
    } else {
        unsigned char reply[1232];
        operation = "receive reply";
        ssize_t size = recv(fd, reply, sizeof(reply), MSG_DONTWAIT);
        if (size < 0) goto socket_error;
        if (dns_answer(reply, (size_t)size, query, sizeof(query))) result = 0;
        else fprintf(stderr, "Store DNS %s: received a reply without a usable answer\n", server_ip);
    }
    close(fd);
    if (trace) unlink(trace);
    return result;

socket_error:
    fprintf(stderr, "Store DNS %s: %s: %s\n", server_ip, operation, strerror(errno));
    close(fd);
    if (trace) unlink(trace);
    return 1;
}

static int check_tcp(const char *source_ip, const char *server_ip, const char *trace) {
    struct sockaddr_in source = {.sin_family = AF_INET};
    struct sockaddr_in server = {.sin_family = AF_INET, .sin_port = htons(443)};
    if (inet_pton(AF_INET, source_ip, &source.sin_addr) != 1 ||
        inet_pton(AF_INET, server_ip, &server.sin_addr) != 1) return 2;
    int fd = probe_socket(SOCK_STREAM | SOCK_NONBLOCK, &source);
    if (fd < 0) return 2;
    mark_probe(trace, fd, &server);

    int error = 0;
    if (connect(fd, (const struct sockaddr *)&server, sizeof(server)) != 0) {
        error = errno;
        if (error == EINPROGRESS) {
            struct pollfd waiting = {.fd = fd, .events = POLLOUT};
            int ready = poll(&waiting, 1, 1800);
            socklen_t length = sizeof(error);
            if (ready < 0) error = errno;
            else if (ready == 0) error = ETIMEDOUT;
            else if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) < 0) error = errno;
        }
    }
    close(fd);
    if (trace) unlink(trace);
    printf("USB TCP %s:443: %s\n", server_ip, error ? strerror(error) : "connected");
    return error != 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 2 && !strcmp(argv[1], "--prefixes")) return prefixes();
    if (argc >= 5 && !strcmp(argv[1], "--lease")) return lease(argc, argv);
    if ((argc == 4 || argc == 5) && !strcmp(argv[1], "--check-dns"))
        return check_dns(argv[2], argv[3], argc == 5 ? argv[4] : NULL);
    if (argc == 5 && !strcmp(argv[1], "--check-tcp")) return check_tcp(argv[2], argv[3], argv[4]);
    if (argc == 2 && !strcmp(argv[1], "--apple-present")) return scan(true);
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "--link")) {
        if (argc == 3) probe_marker = argv[2];
        struct sigaction sa = {.sa_handler = stop};
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
        pid_t parent = getppid();
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent || parent == 1) return 2;
        return scan(false);
    }
    fprintf(stderr, "Usage: %s --link [probe-file] | --apple-present | --prefixes | --lease ip gateway mask [dns...]"
            " | --check-dns source-ip server-ip [probe-file] | --check-tcp source-ip server-ip probe-file\n", argv[0]);
    return 2;
}
