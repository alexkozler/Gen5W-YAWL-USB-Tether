// SPDX-License-Identifier: AGPL-3.0-only
// What a phone sends is not trusted. Whole, cut and random blocks go through the parsers of link.c, built with the
// compiler's memory checks. Each starts at the end of its own allocation, so that one byte too far is found.
#include "../native/link.c"
#include <assert.h>

int64_t now_ms(void) {
    return 1;
}

void say(const char *format, ...) {
    (void)format;
}

static int sink[2];

static unsigned delivered(void) {
    unsigned char bytes[FRAME_MAX + 1];
    unsigned count = 0;
    for (ssize_t size; (size = read(sink[0], bytes, sizeof(bytes))) > 0; count++)
        assert(size >= ETH_HEADER && size <= FRAME_MAX);
    assert(errno == EAGAIN);
    return count;
}

static unsigned parse(enum protocol protocol, bool apple_ncm, const unsigned char *block, unsigned size) {
    struct link l = {.protocol = protocol, .apple_ncm = apple_ncm, .tap = sink[1]};
    unsigned char *copy = malloc(size ? size : 1);
    memcpy(copy, block, size);
    receive(&l, copy, size);
    free(copy);
    return delivered();
}

static unsigned build(enum protocol protocol, bool apple_ncm, unsigned char *block) {
    memset(block, 0, 256);
    if (protocol == RNDIS) {
        for (int i = 0; i < 2; i++, block += 104) {
            write32(block, 1);
            write32(block + 4, 104);
            write32(block + 8, 36);
            write32(block + 12, 60);
        }
        return 208;
    }
    if (protocol == NCM || apple_ncm) {
        write32(block, 0x484d434e);
        write16(block + 10, 12);
        write32(block + 12, 0x304d434e);
        if (!apple_ncm) {  // An iPhone leaves these lengths out.
            write16(block + 4, 12);
            write16(block + 8, 228);
            write16(block + 16, 20);
        }
        for (int i = 0; i < 2; i++) {
            write16(block + 20 + i * 4, 108 + i * 60);
            write16(block + 22 + i * 4, 60);
        }
        return 228;
    }
    return protocol == APPLE ? 62 : 60;
}

static unsigned random_number(void) {
    static uint32_t x = 2463534242;
    x ^= x << 13;
    x ^= x >> 17;
    return x ^= x << 5;
}

static void test(const char *name, enum protocol protocol, bool apple_ncm, unsigned frames) {
    unsigned char block[4096];
    unsigned size = build(protocol, apple_ncm, block);
    assert(parse(protocol, apple_ncm, block, size) == frames);
    for (unsigned cut = 0; cut < size; cut++) assert(parse(protocol, apple_ncm, block, cut) <= frames);
    for (int round = 0; round < 300000; round++) {
        size = build(protocol, apple_ncm, block);
        for (unsigned n = random_number() % 6 + 1; n; n--) {
            unsigned at = random_number() % (random_number() % 2 ? 48 : size), val = random_number();
            if (random_number() % 2) write16(block + at, val % 3 ? val % 256 : val);
            else write32(block + at, val % 3 ? val % 256 : val);
        }
        parse(protocol, apple_ncm, block, random_number() % 4 ? size : random_number() % size);
    }
    printf("%s frames passed\n", name);
}

static void test_wants_answer(void) {
    struct link l = {0};
    unsigned char frame[ETH_HEADER + 45] = {[12] = 8, [ETH_HEADER] = 0x45, [ETH_HEADER + 3] = 40, [ETH_HEADER + 9] = 6,
                                            [ETH_HEADER + 16] = 8, [ETH_HEADER + 32] = 0x50, [ETH_HEADER + 33] = 0x10};
    memcpy(&l.gateway, "\x0a\0\0\1", 4);
    assert(!wants_answer(&l, frame, ETH_HEADER + 40));  // A bare acknowledgement ends a connection.
    frame[ETH_HEADER + 33] = 2;
    assert(wants_answer(&l, frame, ETH_HEADER + 40));
    frame[ETH_HEADER + 33] = 0x10;
    frame[ETH_HEADER + 3] = 45;
    assert(wants_answer(&l, frame, ETH_HEADER + 45));
    memcpy(frame + ETH_HEADER + 16, &l.gateway, 4);
    assert(!wants_answer(&l, frame, ETH_HEADER + 45));  // The phone itself is not the internet.
    frame[ETH_HEADER + 16] = 239;
    assert(!wants_answer(&l, frame, ETH_HEADER + 45));  // Nobody has to answer a multicast.
}

int main(void) {
    assert(pipe2(sink, O_NONBLOCK | O_DIRECT) == 0);  // O_DIRECT keeps the frames apart.
    test("RNDIS", RNDIS, false, 2);
    test("NCM", NCM, false, 2);
    test("ECM", ECM, false, 1);
    test("iPhone", APPLE, false, 1);
    test("iPhone NCM", APPLE, true, 2);
    test_wants_answer();
    return 0;
}
