// SPDX-License-Identifier: AGPL-3.0-only
#define main tether_cli
#include "../native/usb-tether.c"
#undef main
#include <assert.h>

static void expect_frame(int fd, unsigned length) {
    unsigned char bytes[FRAME_MAX];
    assert(read(fd, bytes, sizeof(bytes)) == (ssize_t)length);
    assert(bytes[0] == 0x31 && bytes[12] == 0x08 && bytes[13] == 0x00);
}

static void expect_empty(int fd) {
    unsigned char byte;
    assert(read(fd, &byte, 1) == -1 && errno == EAGAIN);
}

static void frame(unsigned char *dst) {
    memset(dst, 0, 60);
    dst[0] = 0x31;
    dst[12] = 0x08;
}

static void test_dns_reply(void) {
    const unsigned char query[] = {0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                                   1, 'a', 0, 0, 1, 0, 1};
    unsigned char reply[sizeof(query) + 16];
    memcpy(reply, query, sizeof(query));
    memset(reply + sizeof(query), 0, sizeof(reply) - sizeof(query));
    reply[2] = 0x81;
    reply[3] = 0x80;
    reply[7] = 1;
    assert(dns_answer(reply, sizeof(reply), query, sizeof(query)));
    assert(!dns_answer(reply, sizeof(query), query, sizeof(query)));
    reply[3] = 0x83;  // NXDOMAIN.
    assert(!dns_answer(reply, sizeof(reply), query, sizeof(query)));
    reply[3] = 0x80;
    reply[2] |= 2;  // Truncated response.
    assert(!dns_answer(reply, sizeof(reply), query, sizeof(query)));
    reply[2] = 0x81;
    reply[0] ^= 1;
    assert(!dns_answer(reply, sizeof(reply), query, sizeof(query)));
}

static void test_probe_trace(void) {
    unsigned char bytes[ETH_HEADER + 40] = {0};
    bytes[12] = 0x08;
    unsigned char *ip = bytes + ETH_HEADER;
    ip[0] = 0x45;
    ip[3] = 28;
    ip[9] = IPPROTO_UDP;
    memcpy(ip + 16, "\x01\x01\x01\x01", 4);
    unsigned char *payload = ip + 20;
    memcpy(payload, "\xc3\x50\x00\x35", 4);  // Local port 50000, DNS port 53.
    struct probe_packet probe;
    assert(parse_probe_packet(bytes, ETH_HEADER + 28, true, &probe));
    assert(probe.local_port == 50000 && probe.peer_port == 53);
    assert(!parse_probe_packet(bytes, ETH_HEADER + 27, true, &probe));
    assert(!parse_probe_packet(bytes, ETH_HEADER + 28, false, &probe));

    char path[] = "/tmp/yawl-probe-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    assert(dprintf(fd, "%u 50000 53\n", 0x01010101u) > 0);
    close(fd);
    probe_marker = path;
    assert(trace_packet(bytes, ETH_HEADER + 28, true, &probe));
    payload[1]++;
    assert(!trace_packet(bytes, ETH_HEADER + 28, true, &probe));

    ip[3] = 40;
    ip[9] = IPPROTO_TCP;
    memcpy(ip + 12, "\x08\x08\x08\x08", 4);
    memcpy(payload, "\x01\xbb\xc3\x50", 4);  // HTTPS reply to the probe socket.
    payload[13] = 0x12;
    assert(parse_probe_packet(bytes, sizeof(bytes), false, &probe));
    assert(probe.local_port == 50000 && probe.peer_port == 443 && probe.tcp_flags == 0x12);
    assert(!trace_packet(bytes, sizeof(bytes), false, &probe));
    ip[7] = 1;  // Non-initial IP fragment.
    assert(!parse_probe_packet(bytes, sizeof(bytes), false, &probe));
    probe_marker = NULL;
    unlink(path);
}

int main(void) {
    test_dns_reply();
    test_probe_trace();
    int sink[2];
    assert(pipe2(sink, O_NONBLOCK) == 0);
    struct link link = {.tap = sink[1]};

    unsigned char rndis[104] = {0};
    write32(rndis, 1);
    write32(rndis + 4, sizeof(rndis));
    write32(rndis + 8, 36);
    write32(rndis + 12, 60);
    frame(rndis + 44);
    receive_rndis(&link, rndis, sizeof(rndis));
    expect_frame(sink[0], 60);
    receive_rndis(&link, rndis, sizeof(rndis) - 1);
    expect_empty(sink[0]);
    write32(rndis + 8, UINT32_MAX);
    receive_rndis(&link, rndis, sizeof(rndis));
    expect_empty(sink[0]);

    unsigned char ncm[168] = {0};
    write32(ncm, 0x484d434e);
    write16(ncm + 4, 12);
    write16(ncm + 8, sizeof(ncm));
    write16(ncm + 10, 12);
    write32(ncm + 12, 0x304d434e);
    write16(ncm + 16, 16);
    write16(ncm + 20, 108);
    write16(ncm + 22, 60);
    frame(ncm + 108);
    receive_ncm(&link, ncm, sizeof(ncm));
    expect_frame(sink[0], 60);
    receive_ncm(&link, ncm, sizeof(ncm) - 1);
    expect_empty(sink[0]);

    // Apple tethering carries a fixed NDP16 without relying on the standard
    // block and table lengths used by the generic CDC device.
    link.apple_ncm = true;
    write16(ncm + 4, 0);
    write16(ncm + 8, 0);
    write16(ncm + 16, 0);
    receive_ncm(&link, ncm, sizeof(ncm));
    expect_frame(sink[0], 60);
    receive_ncm(&link, ncm, sizeof(ncm) - 1);
    expect_empty(sink[0]);

    close(sink[0]);
    close(sink[1]);
    puts("USB frame parsing passed");
    return 0;
}
