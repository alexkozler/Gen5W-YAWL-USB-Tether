// SPDX-License-Identifier: AGPL-3.0-only
// The phone's Ethernet over USB (RNDIS, CDC ECM, CDC NCM, iPhone) and a nonpersistent TAP interface.
// The head unit's kernel has no drivers for these, or only the one for CDC NCM, which it does not use. Nothing here
// waits: the service's loop calls link_step when a USB transfer has ended or the TAP has a frame.
#define _GNU_SOURCE
#include "usb-tether.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libusb.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define ETH_HEADER 14
#define FRAME_MAX 1514
#define RX_MAX 65536
#define SETUP_TIMEOUT 1000  // ms, for a phone that does not answer while the link is set up.
#define CARRIER_EVERY 3000  // ms. An iPhone does not report the end of its hotspot, it has to be asked.

enum protocol { RNDIS, ECM, NCM, APPLE };
enum { RX_TRANSFERS = 4, TX_TRANSFERS = 8 };

struct link {
    libusb_context *context;
    libusb_device_handle *usb;
    enum protocol protocol;
    int control, data, alternate, mac_string, tap;
    unsigned char input, output, notify, mac[6];
    unsigned out_packet, rx_size;
    unsigned headroom, ndp;  // Where the frame and NCM's table are in what is sent.
    uint16_t sequence;
    bool apple_ncm, heard, ended;
    struct libusb_transfer *rx[RX_TRANSFERS], *tx[TX_TRANSFERS], *carrier;
    struct libusb_transfer *idle_tx[TX_TRANSFERS];
    unsigned idle;    // How many of tx are in idle_tx.
    unsigned flying;  // Submitted transfers that have not come back.
    unsigned misses;
    int64_t carrier_at, unanswered;
    uint32_t gateway;
    struct pollfd usb_fds[LINK_FDS - 1];
    int usb_count;
};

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

// --- Finding a phone

static bool is_apple(int vendor, int product) {
    return vendor == 0x05ac && product >= 0x1290 && product <= 0x12bf;
}

// Ethernet adapters that speak CDC as well as their own protocol. They are no phones, and another package may use them.
static bool is_adapter(int vendor, int product) {
    return vendor == 0x0b95 || vendor == 0x0bda ||    // ASIX, Realtek.
           (vendor == 0x2357 && product == 0x0601);   // TP-Link UE300.
}

static bool protocol_of(int cls, int sub, int p, enum protocol *protocol) {
    if (cls == 255 && sub == 253 && p == 1) *protocol = APPLE;
    else if ((cls == 0xe0 && sub == 1 && p == 3) || (cls == 2 && sub == 2 && p == 0xff) ||
             (cls == 0xef && sub == 4 && p == 1)) *protocol = RNDIS;
    else if (cls == 2 && sub == 0x0d && p == 0) *protocol = NCM;
    else if (cls == 2 && sub == 6 && p == 0) *protocol = ECM;
    else return false;
    return true;
}

static const char *sysfs(const char *device, const char *name) {
    static char path[300];
    snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/%s", device, name);
    return path;
}

static int sysfs_hex(const char *device, const char *name) {
    int val = -1;
    FILE *file = fopen(sysfs(device, name), "re");
    if (!file) return -1;
    if (fscanf(file, "%x", (unsigned *)&val) != 1) val = -1;
    fclose(file);
    return val;
}

// Interfaces that a kernel driver uses stay with it. Only cdc_ncm, which some versions of the head unit have, gives way.
static bool available(const char *interface) {
    char driver[256];
    ssize_t size = readlink(sysfs(interface, "driver"), driver, sizeof(driver) - 1);
    if (size < 0) return true;
    driver[size] = 0;
    return !strcmp(strrchr(driver, '/') + 1, "cdc_ncm");
}

// Reads sysfs only, so that no device is opened just to see that it is no phone.
struct usb_state usb_look(void) {
    struct usb_state state = {0};
    DIR *devices = opendir("/sys/bus/usb/devices");
    if (!devices) return state;
    for (const struct dirent *d; (d = readdir(devices));) {
        enum protocol protocol;
        if (d->d_name[0] == '.') continue;
        if (!strchr(d->d_name, ':')) {
            state.apple |= is_apple(sysfs_hex(d->d_name, "idVendor"), sysfs_hex(d->d_name, "idProduct"));
        } else if (available(d->d_name)) {
            state.tethering |= protocol_of(sysfs_hex(d->d_name, "bInterfaceClass"),
                                           sysfs_hex(d->d_name, "bInterfaceSubClass"),
                                           sysfs_hex(d->d_name, "bInterfaceProtocol"), &protocol) &&
                               !is_adapter(sysfs_hex(d->d_name, "../idVendor"), sysfs_hex(d->d_name, "../idProduct"));
        }
    }
    closedir(devices);
    return state;
}

static bool endpoints(const struct libusb_interface_descriptor *alt, struct link *l) {
    unsigned char in = 0, out = 0;
    unsigned packet = 0;
    for (unsigned n = 0; n < alt->bNumEndpoints; n++) {
        const struct libusb_endpoint_descriptor *ep = &alt->endpoint[n];
        if ((ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) != LIBUSB_TRANSFER_TYPE_BULK) continue;
        if (ep->bEndpointAddress & LIBUSB_ENDPOINT_IN) in = ep->bEndpointAddress;
        else {
            out = ep->bEndpointAddress;
            packet = ep->wMaxPacketSize & 0x7ff;
        }
    }
    if (!in || !out || !packet) return false;
    l->data = alt->bInterfaceNumber;
    l->alternate = alt->bAlternateSetting;
    l->input = in;
    l->output = out;
    l->out_packet = packet;
    return true;
}

static bool describe(const struct libusb_config_descriptor *cfg, bool apple, struct link *l) {
    for (unsigned n = 0; n < cfg->bNumInterfaces; n++) {
        const struct libusb_interface *iface = &cfg->interface[n];
        if (!iface->num_altsetting) continue;
        const struct libusb_interface_descriptor *ctrl = &iface->altsetting[0];
        if (!protocol_of(ctrl->bInterfaceClass, ctrl->bInterfaceSubClass, ctrl->bInterfaceProtocol, &l->protocol) ||
            (l->protocol == APPLE) != apple) continue;
        l->control = ctrl->bInterfaceNumber;
        if (apple) {
            for (int alt = 0; alt < iface->num_altsetting; alt++)
                if (endpoints(&iface->altsetting[alt], l)) return true;
            continue;
        }
        l->mac_string = 0;
        l->notify = 0;
        for (unsigned e = 0; e < ctrl->bNumEndpoints; e++)
            if ((ctrl->endpoint[e].bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_INTERRUPT)
                l->notify = ctrl->endpoint[e].bEndpointAddress;
        // Some RNDIS gadgets omit the CDC union descriptor.
        int data = l->protocol == RNDIS ? l->control + 1 : -1;
        for (int pos = 0; pos + 2 <= ctrl->extra_length;) {
            const unsigned char *d = ctrl->extra + pos;
            int length = d[0];
            if (length < 2 || length > ctrl->extra_length - pos) break;
            if (length >= 5 && d[1] == 0x24 && d[2] == 6 && d[3] == l->control) data = d[4];  // CDC union.
            if (length >= 13 && d[1] == 0x24 && d[2] == 0x0f) l->mac_string = d[3];
            pos += length;
        }
        for (unsigned i = 0; i < cfg->bNumInterfaces; i++) {
            const struct libusb_interface *candidate = &cfg->interface[i];
            for (int a = 0; a < candidate->num_altsetting; a++) {
                const struct libusb_interface_descriptor *alt = &candidate->altsetting[a];
                if (alt->bInterfaceClass == 0x0a && alt->bInterfaceNumber == data && endpoints(alt, l)) return true;
            }
        }
    }
    return false;
}

// --- Setting the link up

static int control(struct link *l, unsigned type, unsigned req, unsigned value, unsigned char *data, unsigned length) {
    // Apple's Ethernet requests use index 2, also in configurations where the Ethernet interface has another number.
    unsigned index = l->protocol == APPLE ? 2 : (unsigned)l->control;
    return libusb_control_transfer(l->usb, type, req, value, index, data, length, SETUP_TIMEOUT);
}

static int rndis_command(struct link *l, unsigned char *cmd, unsigned length, unsigned char *reply, unsigned minimum) {
    if (control(l, 0x21, 0, 0, cmd, length) != (int)length) return -1;
    for (int attempt = 0; attempt < 10; attempt++) {
        // The phone announces the reply. A gadget that never does is asked after 20 ms all the same.
        unsigned char announced[16];
        int n;
        if (!l->notify) usleep(20000);
        else (void)libusb_interrupt_transfer(l->usb, l->notify, announced, sizeof(announced), &n, 20);
        n = control(l, 0xa1, 1, 0, reply, 1024);
        if (n >= 16 && read32(reply) == (read32(cmd) | 0x80000000) && read32(reply + 8) == read32(cmd + 8)) {
            unsigned size = read32(reply + 4);
            return size >= minimum && size <= (unsigned)n && !read32(reply + 12) ? (int)size : -1;
        }
        if (n == LIBUSB_ERROR_NO_DEVICE) break;
    }
    return -1;
}

static bool setup_rndis(struct link *l) {
    unsigned char reply[1024], request[32] = {0};
    write32(request, 2);  // Initialize.
    write32(request + 4, 24);
    write32(request + 8, 1);
    write32(request + 12, 1);
    write32(request + 20, l->rx_size);
    if (rndis_command(l, request, 24, reply, 52) < 0 || read32(reply + 36) < FRAME_MAX + 44) return false;

    memset(request, 0, sizeof(request));
    write32(request, 4);  // Query the host-side Ethernet address.
    write32(request + 4, 28);
    write32(request + 8, 2);
    write32(request + 12, 0x01010102);  // OID_802_3_CURRENT_ADDRESS.
    int size = rndis_command(l, request, 28, reply, 24);
    if (size >= 30 && read32(reply + 16) == 6 && read32(reply + 20) >= 16 && read32(reply + 20) <= (unsigned)size - 14)
        memcpy(l->mac, reply + 8 + read32(reply + 20), sizeof(l->mac));

    write32(request, 5);  // Set the receive filter.
    write32(request + 4, 32);
    write32(request + 8, 3);
    write32(request + 12, 0x0001010e);  // OID_GEN_CURRENT_PACKET_FILTER.
    write32(request + 16, 4);
    write32(request + 20, 20);
    write32(request + 28, 0x0d);  // Directed, all multicast, broadcast.
    l->headroom = 44;
    return rndis_command(l, request, 32, reply, 16) >= 0;
}

static unsigned alignment(unsigned val) {
    return val >= 4 && val <= 256 && !(val & (val - 1)) ? val : 4;
}

static bool setup_ncm(struct link *l) {
    unsigned char params[28] = {0}, max_size[4];
    if (control(l, 0xa1, 0x80, 0, params, sizeof(params)) < (int)sizeof(params) ||
        !(read16(params + 2) & 1)) return false;  // Require NTB16.
    // Some gadgets omit SET_NTB_FORMAT when NTB16 is the only supported size.
    if ((read16(params + 2) & 2) && control(l, 0x21, 0x84, 0, NULL, 0) < 0) return false;
    uint32_t largest = read32(params + 4);
    if (largest < 2048) return false;
    if (largest < l->rx_size) l->rx_size = largest;
    write32(max_size, l->rx_size);
    if (control(l, 0x21, 0x86, 0, max_size, sizeof(max_size)) != (int)sizeof(max_size)) return false;
    // NTB16 without a CRC per frame is the default, and phones may omit this request.
    (void)control(l, 0x21, 0x8a, 0, NULL, 0);

    // One frame per block, always at the same place: header, table with one entry, frame.
    unsigned align = alignment(read16(params + 24)), divisor = alignment(read16(params + 20));
    unsigned remainder = (read16(params + 22) % divisor - ETH_HEADER) & (divisor - 1);
    l->ndp = (12 + align - 1) & ~(align - 1);
    l->headroom = l->ndp + 16;
    l->headroom += (remainder - l->headroom) & (divisor - 1);
    return read32(params + 16) > l->headroom + FRAME_MAX;
}

static bool valid_mac(const unsigned char *mac) {
    static const unsigned char zero[6];
    return !(mac[0] & 1) && memcmp(mac, zero, sizeof(zero)) != 0;
}

static void read_mac_string(struct link *l) {
    unsigned char text[32];
    unsigned byte[6];
    if (libusb_get_string_descriptor_ascii(l->usb, l->mac_string, text, sizeof(text)) != 12 ||
        sscanf((const char *)text, "%2x%2x%2x%2x%2x%2x", &byte[0], &byte[1], &byte[2], &byte[3], &byte[4],
               &byte[5]) != 6) return;
    for (int i = 0; i < 6; i++) l->mac[i] = byte[i];
}

static bool setup(struct link *l) {
    l->rx_size = 16384;
    if (l->protocol == NCM && !setup_ncm(l)) return false;
    if (l->alternate && libusb_set_interface_alt_setting(l->usb, l->data, l->alternate) < 0) return false;
    if (l->protocol == RNDIS) return setup_rndis(l);
    if (l->protocol == APPLE) {
        unsigned char reply[64];
        if (control(l, 0xc0, 0, 0, reply, sizeof(reply)) < 6) return false;
        memcpy(l->mac, reply, sizeof(l->mac));
        l->apple_ncm = control(l, 0x41, 4, 0, NULL, 0) == 0;
        l->rx_size = l->apple_ncm ? RX_MAX : FRAME_MAX + 2;
        return valid_mac(l->mac);
    }
    if (l->mac_string) read_mac_string(l);
    // NCM gadgets without control filters can leave this request unimplemented.
    int r = control(l, 0x21, 0x43, 0x0e, NULL, 0);
    return r == 0 || (l->protocol == NCM && r == LIBUSB_ERROR_PIPE);
}

static int create_tap(const struct link *l) {
    struct ifreq req = {.ifr_name = IFACE, .ifr_flags = IFF_TAP | IFF_NO_PI | IFF_TUN_EXCL};
    int sock = -1, fd = open("/dev/tun", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0 || ioctl(fd, TUNSETIFF, &req) < 0) goto failed;
    sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0) goto failed;
    // Without an address from the phone the one stays that Linux made up.
    if (valid_mac(l->mac)) {
        req.ifr_hwaddr.sa_family = ARPHRD_ETHER;
        memcpy(req.ifr_hwaddr.sa_data, l->mac, sizeof(l->mac));
        if (ioctl(sock, SIOCSIFHWADDR, &req) < 0) goto failed;
    }
    if (ioctl(sock, SIOCGIFFLAGS, &req) < 0) goto failed;
    req.ifr_flags |= IFF_UP;
    if (ioctl(sock, SIOCSIFFLAGS, &req) < 0) goto failed;
    close(sock);
    return fd;

failed:
    say("Interface " IFACE ": %s", strerror(errno));
    if (sock >= 0) close(sock);
    if (fd >= 0) close(fd);
    return -1;
}

// --- Frames from the phone

static bool is_type(const unsigned char *frame, unsigned type) {
    return frame[12] == type >> 8 && frame[13] == (type & 0xff);
}

static void deliver(struct link *l, const unsigned char *frame, unsigned size) {
    if (size < ETH_HEADER || size > FRAME_MAX || is_type(frame, 0x86dd)) return;
    if (write(l->tap, frame, size) != (ssize_t)size) return;
    l->heard = true;
    // The phone itself answers also when it has no internet.
    if (is_type(frame, 0x0800) && size >= ETH_HEADER + 20 && memcmp(frame + 26, &l->gateway, 4)) l->unanswered = 0;
}

static void receive_apple_ncm(struct link *l, const unsigned char *bytes, unsigned size) {
    // A fixed table offset and entry count. The length fields need not follow standard CDC NCM.
    const unsigned ndp = 12, end = 12 + 8 + 22 * 4;
    if (size < end || read32(bytes) != 0x484d434e || read16(bytes + 10) != ndp || read32(bytes + ndp) != 0x304d434e)
        return;
    for (unsigned entry = ndp + 8; entry < end; entry += 4) {
        unsigned offset = read16(bytes + entry), length = read16(bytes + entry + 2);
        if (offset < end || offset > size || length > size - offset || !length) break;
        deliver(l, bytes + offset, length);
    }
}

static void receive_ncm(struct link *l, const unsigned char *bytes, unsigned size) {
    if (size < 12 || read32(bytes) != 0x484d434e || read16(bytes + 4) != 12) return;
    unsigned block = read16(bytes + 8);
    if (block < 12 || block > size) return;
    unsigned ndp = read16(bytes + 10);
    for (unsigned tables = 0; tables < 16 && ndp >= 12 && ndp + 8 <= block; tables++) {
        if (read32(bytes + ndp) != 0x304d434e) break;  // NCM0.
        unsigned length = read16(bytes + ndp + 4);
        if (length < 16 || length % 4 || length > block - ndp) break;
        for (unsigned entry = 8; entry + 4 <= length; entry += 4) {
            unsigned offset = read16(bytes + ndp + entry);
            unsigned frame = read16(bytes + ndp + entry + 2);
            if (!offset || !frame) break;
            if (offset >= 12 && offset <= block && frame <= block - offset) deliver(l, bytes + offset, frame);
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
        if (message < 44 || message > size || offset < 36 || offset > message - 8 || length > message - 8 - offset)
            break;
        deliver(l, bytes + 8 + offset, length);
        bytes += message;
        size -= message;
    }
}

static void receive(struct link *l, const unsigned char *bytes, unsigned size) {
    switch (l->protocol) {
        case RNDIS: receive_rndis(l, bytes, size); break;
        case NCM: receive_ncm(l, bytes, size); break;
        case ECM: deliver(l, bytes, size); break;
        case APPLE:
            if (l->apple_ncm) receive_apple_ncm(l, bytes, size);
            else if (size > 2) deliver(l, bytes + 2, size - 2);
    }
}

// --- Frames to the phone

// A connection request, TCP data or a DNS question to the internet: something comes back, or the way is broken.
static bool wants_answer(const struct link *l, const unsigned char *frame, unsigned size) {
    const unsigned char *ip = frame + ETH_HEADER;
    if (size < ETH_HEADER + 40 || !is_type(frame, 0x0800) || ip[16] >= 224 || !memcmp(ip + 16, &l->gateway, 4))
        return false;
    unsigned header = (ip[0] & 15) * 4, total = ip[2] << 8 | ip[3];
    if (size < ETH_HEADER + header + 20) return false;
    const unsigned char *payload = ip + header;
    if (ip[9] == 17) return payload[2] == 0 && payload[3] == 53;
    return ip[9] == 6 && ((payload[13] & 2) || total > header + (payload[12] >> 4) * 4);
}

// What is the same in every block that is sent.
static void write_header(const struct link *l, unsigned char *wire) {
    if (l->protocol == RNDIS) {
        write32(wire, 1);
        write32(wire + 8, 36);
    } else if (l->protocol == NCM) {
        write32(wire, 0x484d434e);  // NCMH.
        write16(wire + 4, 12);
        write16(wire + 10, l->ndp);
        write32(wire + l->ndp, 0x304d434e);
        write16(wire + l->ndp + 4, 16);
        write16(wire + l->ndp + 8, l->headroom);
    }
}

// Completes the header in front of a frame and returns the length to send.
static unsigned wrap(struct link *l, unsigned char *wire, unsigned size) {
    if (l->protocol != RNDIS && l->protocol != NCM) return size;
    unsigned message = l->headroom + size, length = message;
    // Both end a block with a short USB packet.
    if (length % l->out_packet == 0) wire[length++] = 0;
    if (l->protocol == RNDIS) {
        write32(wire + 4, message);
        write32(wire + 12, size);
    } else {
        write16(wire + 6, l->sequence++);
        write16(wire + 8, length);
        write16(wire + l->ndp + 10, size);
    }
    return length;
}

static void submit(struct link *l, struct libusb_transfer *t) {
    int rc = libusb_submit_transfer(t);
    if (rc == 0) {
        l->flying++;
        return;
    }
    if (rc != LIBUSB_ERROR_NO_DEVICE) say("USB: %s", libusb_error_name(rc));
    l->ended = true;
}

// Books a transfer that has come back. False when the link is over.
static bool landed(struct link *l, const struct libusb_transfer *t, bool may_fail) {
    l->flying--;
    if (l->ended) return false;
    if (t->status == LIBUSB_TRANSFER_COMPLETED || (may_fail && t->status != LIBUSB_TRANSFER_NO_DEVICE)) return true;
    if (t->status != LIBUSB_TRANSFER_NO_DEVICE) say("USB transfer failed (status %d)", t->status);
    l->ended = true;
    return false;
}

static void LIBUSB_CALL received(struct libusb_transfer *t) {
    struct link *l = t->user_data;
    if (!landed(l, t, false)) return;
    receive(l, t->buffer, t->actual_length);
    submit(l, t);
}

static void LIBUSB_CALL sent(struct libusb_transfer *t) {
    struct link *l = t->user_data;
    l->idle_tx[l->idle++] = t;
    // An iPhone refuses frames until it trusts the head unit and its hotspot is on. The link stays for the next try.
    landed(l, t, l->protocol == APPLE && t->status == LIBUSB_TRANSFER_STALL);
}

static void LIBUSB_CALL carrier_told(struct libusb_transfer *t) {
    struct link *l = t->user_data;
    if (!landed(l, t, true)) return;
    const unsigned char *reply = libusb_control_transfer_get_data(t);
    int count = t->status == LIBUSB_TRANSFER_COMPLETED ? t->actual_length : 0;
    if ((count == 1 && reply[0] == 4) || (count >= 2 && reply[1] == 4)) l->misses = 0;
    else if (count > 0 && ++l->misses >= 2) {
        say("The iPhone's Personal Hotspot has ended");
        l->ended = true;
        return;
    }
    l->carrier_at = now_ms() + CARRIER_EVERY;
}

// The TAP is read straight into free transfers. While all are on their way, frames wait in the TAP's own queue.
static void send_frames(struct link *l) {
    while (l->idle && !l->ended) {
        struct libusb_transfer *t = l->idle_tx[l->idle - 1];
        const unsigned char *frame = t->buffer + l->headroom;
        ssize_t size = read(l->tap, t->buffer + l->headroom, FRAME_MAX + 1);
        if (size < 0) {
            if (errno == EAGAIN || errno == EINTR) return;
            say("Interface " IFACE ": %s", strerror(errno));
            l->ended = true;
            return;
        }
        if (size < ETH_HEADER || size > FRAME_MAX || is_type(frame, 0x86dd)) continue;
        if (!l->unanswered && wants_answer(l, frame, size)) l->unanswered = now_ms();
        t->length = wrap(l, t->buffer, size);
        l->idle--;
        submit(l, t);
    }
}

// --- The link

static struct libusb_transfer *bulk(struct link *l, unsigned char endpoint, unsigned size, libusb_transfer_cb_fn done) {
    struct libusb_transfer *t = libusb_alloc_transfer(0);
    unsigned char *buffer = calloc(1, size);
    if (!t || !buffer) {
        libusb_free_transfer(t);
        free(buffer);
        return NULL;
    }
    libusb_fill_bulk_transfer(t, l->usb, endpoint, buffer, size, done, l, 0);
    t->flags = LIBUSB_TRANSFER_FREE_BUFFER;
    return t;
}

static bool create_transfers(struct link *l) {
    for (int i = 0; i < RX_TRANSFERS; i++)
        if (!(l->rx[i] = bulk(l, l->input, l->rx_size, received))) return false;
    for (int i = 0; i < TX_TRANSFERS; i++) {
        // One byte more shows a frame that is too long, another ends the block with a short packet.
        if (!(l->tx[i] = bulk(l, l->output, l->headroom + FRAME_MAX + 2, sent))) return false;
        if (l->protocol == ECM) l->tx[i]->flags |= LIBUSB_TRANSFER_ADD_ZERO_PACKET;
        write_header(l, l->tx[i]->buffer);
        l->idle_tx[l->idle++] = l->tx[i];
    }
    if (l->protocol == APPLE) {
        unsigned char *buffer = calloc(1, LIBUSB_CONTROL_SETUP_SIZE + 64);
        l->carrier = libusb_alloc_transfer(0);
        if (!l->carrier || !buffer) {
            free(buffer);
            return false;
        }
        libusb_fill_control_setup(buffer, 0xc0, 0x45, 0, 2, 64);
        libusb_fill_control_transfer(l->carrier, l->usb, buffer, carrier_told, l, 0);
        l->carrier->flags = LIBUSB_TRANSFER_FREE_BUFFER;
        l->carrier_at = now_ms() + CARRIER_EVERY;
    }
    return true;
}

static bool connect_phone(struct link *l, libusb_device *dev) {
    static const char *const names[] = {"Android RNDIS", "USB CDC ECM", "Android CDC NCM", "iPhone USB"};
    struct libusb_device_descriptor desc;
    struct libusb_config_descriptor *cfg;
    if (libusb_get_device_descriptor(dev, &desc) < 0 || is_adapter(desc.idVendor, desc.idProduct) ||
        libusb_get_active_config_descriptor(dev, &cfg) < 0) return false;
    bool match = describe(cfg, is_apple(desc.idVendor, desc.idProduct), l);
    libusb_free_config_descriptor(cfg);
    if (!match) return false;

    int rc = libusb_open(dev, &l->usb);
    if (rc == 0 && l->protocol == NCM) libusb_set_auto_detach_kernel_driver(l->usb, 1);  // See available().
    if (rc == 0) rc = libusb_claim_interface(l->usb, l->control);
    if (rc == 0 && l->data != l->control) rc = libusb_claim_interface(l->usb, l->data);
    if (rc < 0 || !setup(l)) {
        say("%s: %s", names[l->protocol], rc < 0 ? libusb_error_name(rc) : "the phone did not start the link");
        return false;
    }
    l->tap = create_tap(l);
    if (l->tap < 0 || !create_transfers(l)) return false;
    for (int i = 0; i < RX_TRANSFERS && !l->ended; i++) submit(l, l->rx[i]);
    if (l->ended) return false;
    say("%s is ready on " IFACE "%s", names[l->protocol], l->apple_ncm ? " (Apple NCM)" : "");
    return true;
}

// Every transfer has to come back before its memory can go.
static void disconnect(struct link *l) {
    l->ended = true;
    if (l->tap >= 0) close(l->tap);  // First: the kernel drops the routes to the phone with it.
    l->tap = -1;
    if (!l->usb) return;
    for (int i = 0; i < RX_TRANSFERS; i++) if (l->rx[i]) libusb_cancel_transfer(l->rx[i]);
    for (int i = 0; i < TX_TRANSFERS; i++) if (l->tx[i]) libusb_cancel_transfer(l->tx[i]);
    if (l->carrier) libusb_cancel_transfer(l->carrier);
    while (l->flying) {
        int rc = libusb_handle_events(l->context);
        if (rc < 0 && rc != LIBUSB_ERROR_INTERRUPTED) break;
    }
    if (!l->flying) {
        for (int i = 0; i < RX_TRANSFERS; i++) libusb_free_transfer(l->rx[i]);
        for (int i = 0; i < TX_TRANSFERS; i++) libusb_free_transfer(l->tx[i]);
        libusb_free_transfer(l->carrier);
    }
    libusb_close(l->usb);
    l->usb = NULL;
}

struct link *link_open(void) {
    libusb_context *context;
    libusb_device **list;
    int rc = libusb_init(&context);
    if (rc < 0) {
        say("USB: %s", libusb_error_name(rc));
        return NULL;
    }
    struct link *l = calloc(1, sizeof(*l));
    bool ready = false;
    ssize_t count = l ? libusb_get_device_list(context, &list) : -1;
    for (ssize_t n = 0; n < count && !ready; n++) {
        *l = (struct link){.context = context, .tap = -1};
        ready = connect_phone(l, list[n]);
        if (!ready) disconnect(l);
    }
    if (count >= 0) libusb_free_device_list(list, 1);
    if (!ready) {
        free(l);
        libusb_exit(context);
        return NULL;
    }
    // The set only changes when a device is opened or closed.
    const struct libusb_pollfd **fds = libusb_get_pollfds(context);
    for (; fds && fds[l->usb_count] && l->usb_count < LINK_FDS - 1; l->usb_count++)
        l->usb_fds[l->usb_count] = (struct pollfd){.fd = fds[l->usb_count]->fd, .events = fds[l->usb_count]->events};
    libusb_free_pollfds(fds);
    return l;
}

void link_close(struct link *l) {
    libusb_context *context = l->context;
    disconnect(l);
    free(l);
    libusb_exit(context);
}

int link_fds(const struct link *l, struct pollfd *fds) {
    fds[0] = (struct pollfd){.fd = l->tap, .events = l->idle ? POLLIN : 0};
    memcpy(fds + 1, l->usb_fds, l->usb_count * sizeof(*fds));
    return l->usb_count + 1;
}

bool link_step(struct link *l, const struct pollfd *fds, int count) {
    bool usb = false;
    for (int i = 1; i < count; i++) usb |= fds[i].revents != 0;
    if (usb) {
        struct timeval none = {0};
        int rc = libusb_handle_events_timeout_completed(l->context, &none, NULL);
        if (rc < 0 && rc != LIBUSB_ERROR_INTERRUPTED) {
            say("USB: %s", libusb_error_name(rc));
            l->ended = true;
        }
    }
    if (fds[0].revents & ~POLLIN) l->ended = true;  // Someone has removed the interface.
    else if (fds[0].revents) send_frames(l);
    if (link_due(l) && now_ms() >= l->carrier_at && !l->ended) {
        l->carrier_at = 0;  // Set again by the answer.
        submit(l, l->carrier);
    }
    return !l->ended;
}

int64_t link_due(const struct link *l) {
    return l->heard ? l->carrier_at : 0;
}

void link_gateway(struct link *l, uint32_t gateway) {
    l->gateway = gateway;
}

int64_t link_unanswered(const struct link *l) {
    return l->unanswered;
}

void link_forgive(struct link *l) {
    l->unanswered = 0;
}
