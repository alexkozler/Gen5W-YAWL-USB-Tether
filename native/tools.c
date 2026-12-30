// SPDX-License-Identifier: AGPL-3.0-only
// The commands behind udhcpc and network.sh.
#define _GNU_SOURCE
#include "usb-tether.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const char *const RESOLVERS[] = {"1.1.1.1", "8.8.8.8"};

static bool ipv4(const char *text, uint32_t *n) {
    struct in_addr addr;
    if (!text || inet_pton(AF_INET, text, &addr) != 1) return false;
    *n = ntohl(addr.s_addr);
    return (*n >> 24) && (*n >> 24) != 127 && (*n >> 28) < 14;
}

static int prefix_bits(uint32_t mask) {
    int bits = 0;
    for (; mask & 0x80000000; mask <<= 1) bits++;
    return mask ? -1 : bits;
}

// The phone's word is checked before it reaches a script.
static bool valid_lease(const char *ip, const char *router, const char *subnet) {
    uint32_t client, gateway;
    struct in_addr netmask;
    if (!ipv4(ip, &client) || !ipv4(router, &gateway) || !subnet || inet_pton(AF_INET, subnet, &netmask) != 1)
        return false;
    uint32_t mask = ntohl(netmask.s_addr), network = client & mask, broadcast = network | ~mask;
    int bits = prefix_bits(mask);
    if (bits <= 0 || bits >= 32 || gateway == client || (gateway & mask) != network) return false;
    return bits > 30 || (client != network && gateway != network && client != broadcast && gateway != broadcast);
}

// udhcpc runs this as its script, with the lease in the environment. The service reads "address gateway", or "-" when
// there is no lease.
int report_lease(const char *event) {
    char line[64] = "-\n";
    if (!strcmp(event, "leasefail")) {
        say("The phone gives no address yet. Turn USB tethering or Personal Hotspot on, or unlock the iPhone and tap Trust.");
        return 0;
    }
    if (!strcmp(event, "bound") || !strcmp(event, "renew")) {
        const char *ip = getenv("ip"), *subnet = getenv("subnet");
        char *routers = getenv("router");
        const char *router = routers ? strtok(routers, " ") : NULL;
        if (valid_lease(ip, router, subnet)) snprintf(line, sizeof(line), "%s %s\n", ip, router);
        else say("The phone's DHCP lease is not usable");
    }
    return write(LEASE_FD, line, strlen(line)) < 0;
}

// What stays off the phone, as network.sh gives it to ip: "throw <network>", and "from <address>" for the built-in
// modem's own addresses.
int list_networks(void) {
    static const struct { uint32_t network; int bits; } PRIVATE[] = {
        {0x00000000, 8}, {0x0a000000, 8}, {0x64400000, 10}, {0x7f000000, 8}, {0xa9fe0000, 16}, {0xac100000, 12},
        {0xc0a80000, 16}, {0xc6120000, 15}, {0xe0000000, 3}};
    // The names by which NEMESIS knows a built-in modem.
    static const char *const MODEMS[] = {"rmnet", "ccmni", "pdp", "ppp", "wwan", "qmi", "cdma", "uwbr"};
    enum { PRIVATES = sizeof(PRIVATE) / sizeof(*PRIVATE), NAMES = sizeof(MODEMS) / sizeof(*MODEMS) };
    struct ifaddrs *list;
    char text[INET_ADDRSTRLEN];
    if (getifaddrs(&list) < 0) return 1;
    for (int i = 0; i < PRIVATES; i++) {
        struct in_addr net = {.s_addr = htonl(PRIVATE[i].network)};
        printf("throw %s/%d\n", inet_ntop(AF_INET, &net, text, sizeof(text)), PRIVATE[i].bits);
    }
    for (const struct ifaddrs *a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || !a->ifa_netmask || a->ifa_addr->sa_family != AF_INET || !strcmp(a->ifa_name, IFACE))
            continue;
        struct in_addr ip = ((const struct sockaddr_in *)a->ifa_addr)->sin_addr;
        for (int i = 0; i < NAMES; i++)
            if (!strncmp(a->ifa_name, MODEMS[i], strlen(MODEMS[i])))
                printf("from %s\n", inet_ntop(AF_INET, &ip, text, sizeof(text)));
        // A network inside a private range is left out already.
        struct in_addr mask = ((const struct sockaddr_in *)a->ifa_netmask)->sin_addr;
        int bits = prefix_bits(ntohl(mask.s_addr));
        bool covered = bits <= 0;
        for (int i = 0; i < PRIVATES && !covered; i++)
            covered = bits >= PRIVATE[i].bits && !((ntohl(ip.s_addr) ^ PRIVATE[i].network) >> (32 - PRIVATE[i].bits));
        struct in_addr net = {.s_addr = ip.s_addr & mask.s_addr};
        // As ip shows it: a single address without its length.
        if (!covered) printf(bits == 32 ? "throw %s\n" : "throw %s/%d\n", inet_ntop(AF_INET, &net, text, sizeof(text)), bits);
    }
    freeifaddrs(list);
    return 0;
}

static bool is_answer(const unsigned char *reply, ssize_t size, const unsigned char *query, size_t query_size) {
    // Any answer to this very question shows that the resolver was reached, whatever it says.
    return size >= (ssize_t)query_size && !memcmp(reply, query, 2) && (reply[2] & 0x80) &&
           !memcmp(reply + 12, query + 12, query_size - 12);
}

// Asks both public resolvers for the root name servers over the phone. Prints both, the first to answer in front.
int check_internet(const char *source) {
    struct sockaddr_in from = {.sin_family = AF_INET}, to = {.sin_family = AF_INET, .sin_port = htons(53)};
    unsigned char query[17] = {[2] = 1, [5] = 1, [14] = 2, [16] = 1}, reply[1500];
    int random = open("/dev/urandom", O_RDONLY | O_CLOEXEC), fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (inet_pton(AF_INET, source, &from.sin_addr) != 1 || random < 0 || read(random, query, 2) != 2 || fd < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, IFACE, sizeof(IFACE)) < 0 ||
        bind(fd, (const struct sockaddr *)&from, sizeof(from)) < 0) {
        fprintf(stderr, "Internet check: %s\n", strerror(errno));
        return 2;
    }
    for (int i = 0; i < 2; i++) {
        inet_pton(AF_INET, RESOLVERS[i], &to.sin_addr);
        (void)!sendto(fd, query, sizeof(query), 0, (const struct sockaddr *)&to, sizeof(to));
    }
    struct pollfd waiting = {.fd = fd, .events = POLLIN};
    int64_t end = now_ms() + 3000;
    for (int64_t left; (left = end - now_ms()) > 0 && poll(&waiting, 1, (int)left) >= 0;) {
        struct sockaddr_in peer;
        socklen_t length = sizeof(peer);
        ssize_t size = recvfrom(fd, reply, sizeof(reply), MSG_DONTWAIT, (struct sockaddr *)&peer, &length);
        if (size < 0 || !is_answer(reply, size, query, sizeof(query))) continue;
        for (int i = 0; i < 2; i++) {
            if (inet_addr(RESOLVERS[i]) != peer.sin_addr.s_addr) continue;
            printf("%s %s\n", RESOLVERS[i], RESOLVERS[!i]);
            return 0;
        }
    }
    return 1;
}
