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

int main(void) {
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
