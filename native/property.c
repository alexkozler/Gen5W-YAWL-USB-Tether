// SPDX-License-Identifier: AGPL-3.0-only
// Android's properties, as KitKat's own C library reads and sets them. A program that asks for one starts too late for
// what the service needs them for. All programs read them in one shared piece of memory, and only init writes there.
#define _GNU_SOURCE
#include "usb-tether.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

enum { AREA_MAGIC = 0x504f5250 };

struct area {
    uint32_t used, serial, magic, version, reserved[28];  // The serial changes with every property.
    char data[];
};

// The parts of the names form trees: "sys" has "boot_completed" and "usb" as its children, sorted by left and right.
struct part {
    uint8_t length, reserved[3];
    uint32_t property, left, right, children;  // Offsets in the data, or 0.
    char name[];
};

struct property {
    uint32_t serial;  // The length of the value in the top byte. The lowest bit is set while init writes.
    char value[PROPERTY_SIZE];
};

static const struct area *area(void) {
    static const struct area *map;
    static size_t size;
    struct stat info;
    if (map) return map;
    int fd = open("/dev/__properties__", O_RDONLY | O_CLOEXEC);
    if (fd >= 0 && fstat(fd, &info) == 0 && (size = info.st_size) > sizeof(struct area)) {
        const struct area *found = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
        if (found != MAP_FAILED && found->magic == AREA_MAGIC) map = found;
    }
    if (fd >= 0) close(fd);
    if (map) return map;
    say("Android's properties cannot be read");
    exit(1);
}

static const struct property *find(const char *name) {
    const char *data = area()->data;
    const struct part *part = (const void *)data;
    for (;;) {
        size_t length = strcspn(name, ".");
        uint32_t next = __atomic_load_n(&part->children, __ATOMIC_ACQUIRE);
        for (;;) {
            if (!next) return NULL;
            part = (const void *)(data + next);
            int order = length != part->length ? (int)length - part->length : strncmp(name, part->name, length);
            if (!order) break;
            next = __atomic_load_n(order < 0 ? &part->left : &part->right, __ATOMIC_ACQUIRE);
        }
        if (!name[length]) break;
        name += length + 1;
    }
    uint32_t at = __atomic_load_n(&part->property, __ATOMIC_ACQUIRE);
    return at ? (const void *)(data + at) : NULL;
}

const char *property_get(const char *name, char *value) {
    const struct property *p = find(name);
    uint32_t serial;
    *value = 0;
    if (!p) return value;
    do {
        while ((serial = __atomic_load_n(&p->serial, __ATOMIC_ACQUIRE)) & 1)
            syscall(SYS_futex, &p->serial, FUTEX_WAIT, serial, NULL, NULL, 0);
        memcpy(value, p->value, PROPERTY_SIZE);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
    } while (serial != __atomic_load_n(&p->serial, __ATOMIC_RELAXED));
    value[PROPERTY_SIZE - 1] = 0;
    return value;
}

// Runs in signal handlers too.
void property_set(const char *name, const char *value) {
    struct {
        uint32_t command;
        char name[32], value[PROPERTY_SIZE];
    } message = {.command = 1};
    struct sockaddr_un init = {.sun_family = AF_UNIX, .sun_path = "/dev/socket/property_service"};
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    strncpy(message.name, name, sizeof(message.name) - 1);
    strncpy(message.value, value, sizeof(message.value) - 1);
    // init closes the connection once the property is set.
    if (fd < 0 || connect(fd, (struct sockaddr *)&init, sizeof(init)) < 0 ||
        send(fd, &message, sizeof(message), MSG_NOSIGNAL) != sizeof(message) || recv(fd, &message, 1, 0) < 0)
        say("Set %s: %s", name, strerror(errno));
    if (fd >= 0) close(fd);
}

uint32_t property_serial(void) {
    return __atomic_load_n(&area()->serial, __ATOMIC_ACQUIRE);
}

void property_wait(uint32_t serial) {
    syscall(SYS_futex, &area()->serial, FUTEX_WAIT, serial, NULL, NULL, 0);
}
