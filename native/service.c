// SPDX-License-Identifier: AGPL-3.0-only
// The service. It sleeps until something happens: a USB device comes or goes, udhcpc has a lease, a script has ended,
// a setting or one of the head unit's networks changes, the phone has data. settle() then takes the next step.
// Until Android has started it only takes care of iPhones: 4.4's iptables has no lock, and netd still writes its rules.
// Only what nothing reports has a time: trying again after a failure, DNS that another package may give back, and a phone
// whose internet no longer answers.
#define _GNU_SOURCE
#include "usb-tether.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fib_rules.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

enum { FIRST_TABLE = 200, LAST_TABLE = 202 };  // network.sh's routing tables.
enum { RETRY_FIRST = 2000, RETRY_LAST = 60000, SILENCE = 10000 };  // ms
// How network.sh ends. The last three can come together. Anything else is a failure.
enum { DONE = 0, NO_INTERNET = 2, NOT_FIRST = 4, NO_STORE_ROUTE = 8, SHARED_DNS = 16 };
enum { SIGNALS, LEASES, DEVICES, NETWORKS, SOURCES };

#define BOOTED "sys.boot_completed"
#define PORT "/devices/virtual/android_usb/android0"  // The head unit's USB port as a device.

static struct {
    const char *base, *id;
    int fds[SOURCES], lease_pipe, alive, lock;
    bool enabled, store, iphone;  // The package's settings.
    bool look;                  // USB has to be looked at again.
    struct usb_state usb;
    struct link *link;
    unsigned interface;         // The TAP's index, also after it is gone.
    char lease[40];             // "address gateway", or empty.
    char routed[40];            // The lease that network.sh has set up, or empty.
    bool stale, check, broken;  // What is set up: compare it again, ask the internet too, take it down first.
    int result;                 // How the last sync ended, or -1.
    pid_t script, dhcp, mux, report, boot, wired;
    const char *wired_carplay;  // What wired-carplay.sh was told last.
    bool carplay;               // The car has made an iPhone the USB host, for wired CarPlay.
    bool cleaning;              // The script takes everything down, or the last one did.
    int64_t retry_at;
    int retry_delay;
    const char *reported;
} s;

static char *path_of(char *out, size_t size, const char *name) {
    snprintf(out, size, "%s/%s", s.base, name);
    return out;
}

#define PATH_OF(name) path_of((char[256]){0}, 256, name)

static void unblock_signals(void) {
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
}

// NETWORK holds the cleanup back until it has ended, WIRED the next service and an uninstall. The others end with this one.
enum role { NETWORK, WIRED, DHCP, HELPER };

static pid_t spawn(char *const argv[], enum role role) {
    pid_t parent = getpid(), pid = fork();
    if (pid < 0) say("Start %s: %s", argv[0], strerror(errno));
    if (pid) return pid > 0 ? pid : 0;
    unblock_signals();
    if (role == NETWORK) fcntl(s.alive, F_SETFD, 0);
    else if (role == WIRED) fcntl(s.lock, F_SETFD, 0);
    else if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent) _exit(1);
    if (role == DHCP) {
        dup2(s.lease_pipe, LEASE_FD);
        fcntl(LEASE_FD, F_SETFD, 0);
    }
    execvp(argv[0], argv);
    say("Start %s: %s", argv[0], strerror(errno));
    _exit(127);
}

// A part of the service that waits for one of Android's properties, as a process of its own. It keeps the lock only.
static pid_t watcher(void (*watch)(void)) {
    pid_t parent = getpid(), pid = fork();
    if (pid < 0) say("Start a watcher: %s", strerror(errno));
    if (pid) return pid > 0 ? pid : 0;
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent) _exit(1);
    for (int fd = 3; fd < 256; fd++)
        if (fd != s.lock) close(fd);
    watch();
    _exit(0);
}

static void again_later(void) {
    s.retry_at = now_ms() + s.retry_delay;
    if ((s.retry_delay *= 2) > RETRY_LAST) s.retry_delay = RETRY_LAST;
}

static void again_now(void) {
    s.retry_at = 0;
    s.retry_delay = RETRY_FIRST;
}

// --- Settings and status

static void read_settings(void) {
    char path[256], line[256];
    bool store = s.store;
    s.enabled = s.store = s.iphone = true;
    snprintf(path, sizeof(path), "/data/nemesis/settings/%s", s.id);
    FILE *file = fopen(path, "re");
    while (file && fgets(line, sizeof(line), file)) {
        if (!strcmp(line, "enabled=0\n")) s.enabled = false;
        if (!strcmp(line, "store-route=0\n")) s.store = false;
        if (!strcmp(line, "iphone=0\n")) s.iphone = false;
    }
    if (file) fclose(file);
    if (s.store != store) s.result = -1;  // Not done yet.
}

static bool succeeded(int result) {
    return result >= 0 && !(result & ~(NOT_FIRST | NO_STORE_ROUTE | SHARED_DNS));
}

static bool in_use(void) { return succeeded(s.result) && !(s.result & NOT_FIRST); }

#define ACTIVE(store) (s.result & SHARED_DNS ? "IPv4 active. " store " Some apps' DNS is set by another package." \
                                             : "IPv4 active. " store)

static const char *status(void) {
    if (!s.enabled) return "USB tethering is off.";
    if (!s.link && s.carplay)
        return s.iphone ? "The car uses the iPhone for wired CarPlay. Unplug it and plug it in again."
                        : "The car uses the iPhone for wired CarPlay.";
    if (!*s.lease && s.usb.apple)
        return "iPhone detected. Unlock it, tap Trust if it asks, and turn on Personal Hotspot.";
    if (!s.link) return "Waiting for a USB tethering connection.";
    if (!*s.lease) return "USB detected. Waiting for an IPv4 lease.";
    if (s.result == NO_INTERNET)
        return "The phone is connected but passes on no internet. Check its mobile data and that its plan includes hotspot.";
    if (!succeeded(s.result)) return "Configuring IPv4 routing.";
    if (s.result & NOT_FIRST) return "The phone is ready. Another connection is used first.";
    if (s.result & NO_STORE_ROUTE) return ACTIVE("Store route unavailable.");
    return s.store ? ACTIVE("Store route published.") : ACTIVE("Store route is off.");
}

// Tells NEMESIS Manager, one report at a time so that the last one stays.
static void report(void) {
    const char *now = status();
    if (s.report || now == s.reported) return;
    s.reported = now;
    say("Status: %s", now);
    FILE *file = fopen(PATH_OF("runtime/status"), "we");
    if (file) {
        fprintf(file, "%s\n", now);
        fclose(file);
    }
    char settings[256];
    snprintf(settings, sizeof(settings), "/data/nemesis/settings/%s", s.id);
    if (access(settings, R_OK) == 0)  // NEMESIS before 1.18 has no settings.
        s.report = spawn((char *[]){"nemesis", "setting", "set", "--quiet", (char *)s.id, "status", (char *)now, NULL},
                         HELPER);
}

// --- Android

static void wait_for_boot(void) {
    char value[PROPERTY_SIZE];
    unblock_signals();
    for (;;) {
        uint32_t serial = property_serial();
        if (*property_get(BOOTED, value)) return;
        property_wait(serial);
    }
}

// --- Links and routes

static int route_socket(void) {
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);
    struct sockaddr_nl address = {.nl_family = AF_NETLINK,
                                  .nl_groups = RTMGRP_IPV4_ROUTE | RTMGRP_IPV4_RULE | RTMGRP_IPV4_IFADDR};
    if (fd >= 0 && bind(fd, (struct sockaddr *)&address, sizeof(address)) == 0) return fd;
    say("Network changes cannot be followed: %s", strerror(errno));
    if (fd >= 0) close(fd);
    return -1;
}

static unsigned attribute(const struct nlmsghdr *message, size_t header, int type) {
    const struct rtattr *a = (const struct rtattr *)((const char *)NLMSG_DATA(message) + NLMSG_ALIGN(header));
    int left = (int)message->nlmsg_len - (int)NLMSG_SPACE(header);
    for (; RTA_OK(a, left); a = RTA_NEXT(a, left))
        if (a->rta_type == type && RTA_PAYLOAD(a) >= sizeof(unsigned)) return *(const unsigned *)RTA_DATA(a);
    return 0;
}

static bool our_table(unsigned table) {
    return table >= FIRST_TABLE && table <= LAST_TABLE;
}

// Whether a message is about a route, rule or address that only network.sh makes.
static bool ours(const struct nlmsghdr *message) {
    const void *data = NLMSG_DATA(message);
    switch (message->nlmsg_type) {
        case RTM_NEWADDR: case RTM_DELADDR:
            return ((const struct ifaddrmsg *)data)->ifa_index == s.interface;
        case RTM_NEWROUTE: case RTM_DELROUTE:
            return our_table(((const struct rtmsg *)data)->rtm_table) ||
                   attribute(message, sizeof(struct rtmsg), RTA_OIF) == s.interface;
        case RTM_NEWRULE: case RTM_DELRULE:
            return our_table(((const struct fib_rule_hdr *)data)->table);
        default: return true;
    }
}

// While a script runs, the changes to our own routes are its work. Otherwise somebody else has touched them.
// What has failed is tried again at once: a change elsewhere may be what it needs.
static void read_route_changes(void) {
    _Alignas(struct nlmsghdr) char buf[8192];
    for (;;) {
        ssize_t size = recv(s.fds[NETWORKS], buf, sizeof(buf), 0);
        if (size < 0) {
            if (errno == ENOBUFS) s.stale = true;  // Some were lost.
            else if (errno != EINTR) return;
            continue;
        }
        for (const struct nlmsghdr *m = (void *)buf; NLMSG_OK(m, size); m = NLMSG_NEXT(m, size))
            if (!s.script || !ours(m)) {
                s.stale = true;
                s.retry_at = 0;
            }
    }
}

static void drop_link(void) {
    link_close(s.link);
    s.link = NULL;
    if (s.dhcp) kill(s.dhcp, SIGTERM);
    *s.lease = 0;
    if (succeeded(s.result)) again_now();  // What waits is only about DNS.
    s.result = -1;
    if (s.fds[NETWORKS] >= 0) close(s.fds[NETWORKS]);
    s.fds[NETWORKS] = -1;
    s.look = true;
    say("The USB link has ended");
}

static void raise_link(void) {
    s.link = link_open();
    if (!s.link) {
        again_later();
        return;
    }
    s.interface = if_nametoindex(IFACE);
    char *self = PATH_OF("bin/usb-tether");
    s.dhcp = spawn((char *[]){PATH_OF("bin/udhcpc"), "-f", "-i", IFACE, "-s", self, "-t", "3", "-T", "3", "-A", "8",
                              NULL}, DHCP);
}

static void run_network(bool clean) {
    char address[40], *gateway;
    s.cleaning = clean;
    if (clean) {
        s.script = spawn((char *[]){"/system/bin/sh", PATH_OF("scripts/network.sh"), (char *)s.base, "down", NULL}, NETWORK);
        return;
    }
    if (s.fds[NETWORKS] < 0) s.fds[NETWORKS] = route_socket();
    strcpy(s.routed, s.lease);
    strcpy(address, s.lease);
    gateway = strchr(address, ' ');
    *gateway++ = 0;
    s.script = spawn((char *[]){"/system/bin/sh", PATH_OF("scripts/network.sh"), (char *)s.base, "sync", address, gateway,
                                s.store ? "1" : "0", s.check ? "check" : NULL, NULL}, NETWORK);
    s.stale = s.check = false;
}

static void network_done(int result) {
    if (s.fds[NETWORKS] >= 0) read_route_changes();  // The script's own are all here by now.
    s.script = 0;
    if (s.cleaning) {
        s.broken = result != DONE;
        if (s.broken) again_later();
        else *s.routed = 0;
        return;
    }
    if (s.link && !in_use()) link_forgive(s.link);  // What was sent before does not count.
    bool worked = succeeded(s.result), works = succeeded(result);
    s.result = strcmp(s.routed, s.lease) ? -1 : result;  // Not that of a lease that has come meanwhile.
    if (works != worked || (works && !(result & SHARED_DNS))) again_now();
    if (!works) {
        s.broken = result != NO_INTERNET;
        again_later();
    } else if (result & SHARED_DNS && s.retry_delay < RETRY_LAST) {
        again_later();  // Only for a minute: some packages keep an app's DNS for good.
    }
}

// --- What happened

static void read_signals(void) {
    struct signalfd_siginfo info;
    while (read(s.fds[SIGNALS], &info, sizeof(info)) == sizeof(info)) {
        if (info.ssi_signo == SIGTERM || info.ssi_signo == SIGINT) {
            say("Stopped");
            exit(0);  // NEMESIS allows 0.2 s. The guard takes the routes down.
        }
        if (info.ssi_signo == SIGUSR1) {
            read_settings();
            again_now();
            s.look = s.stale = true;
        }
    }
    int result;
    for (pid_t pid; (pid = waitpid(-1, &result, WNOHANG)) > 0;) {
        if (pid == s.script) network_done(WIFEXITED(result) ? WEXITSTATUS(result) : 1);
        else if (pid == s.report) s.report = 0;
        else if (pid == s.mux) {
            s.mux = 0;
            s.look |= result == 0;  // It was stopped, not broken. An iPhone may be back already.
        } else if (pid == s.wired) {
            s.wired = 0;
        } else if (pid == s.boot) {
            s.boot = 0;
            say("Ready");
        } else if (pid == s.dhcp) {
            s.dhcp = 0;
            if (s.link) {
                drop_link();
                again_later();
            }
        }
    }
}

static void read_leases(void) {
    char text[128];
    ssize_t size = read(s.fds[LEASES], text, sizeof(text) - 1);
    if (size <= 0 || !s.link) return;
    text[size] = 0;
    // Several may have come at once. The last one counts.
    char *line = strtok(text, "\n"), *last = line;
    while ((line = strtok(NULL, "\n"))) last = line;
    if (!last || !strcmp(last, s.lease)) return;
    if (!strchr(last, ' ')) last = "";
    snprintf(s.lease, sizeof(s.lease), "%s", last);
    s.result = -1;
    if (!*s.lease) return;
    const char *space = strchr(s.lease, ' ');
    say("Lease: %.*s via %s", (int)(space - s.lease), s.lease, space + 1);
    struct in_addr gateway = {0};
    inet_pton(AF_INET, space + 1, &gateway);
    link_gateway(s.link, gateway.s_addr);
    s.stale = true;
    again_now();
}

static void read_port(void) {
    char state[16] = "";
    FILE *file = fopen("/sys" PORT "/state", "re");
    if (!file) return;
    s.carplay = fgets(state, sizeof(state), file) && !strcmp(state, "CONFIGURED\n");
    fclose(file);
}

#define HAS(what) memmem(text, size, what, sizeof(what) - 1)

static void read_devices(void) {
    char text[4096];
    for (ssize_t size; (size = recv(s.fds[DEVICES], text, sizeof(text), 0)) > 0 || errno == ENOBUFS;) {
        if (size > 0 && HAS("@" PORT "\0")) s.carplay = HAS("USB_STATE=CONFIGURED\0");
        bool plug = size > 0 && (!strncmp(text, "add@", 4) || !strncmp(text, "remove@", 7)) && HAS("SUBSYSTEM=usb\0");
        if (size <= 0) read_port();
        if (plug || size <= 0) {  // Or some were lost.
            s.look = true;
            again_now();
        }
    }
}

// --- The next step

static void settle(void) {
    if (s.boot) return;
    const char *wired_carplay = s.enabled && s.iphone ? "off" : "on";
    if (!s.wired && wired_carplay != s.wired_carplay) {
        s.wired_carplay = wired_carplay;
        s.wired = spawn((char *[]){"/system/bin/sh", PATH_OF("scripts/wired-carplay.sh"), (char *)wired_carplay, NULL},
                        WIRED);
    }
    if (s.retry_at && now_ms() >= s.retry_at) {
        s.retry_at = 0;
        s.stale = true;
    }
    if (s.link && !s.enabled) drop_link();
    if (s.look) {
        s.look = false;
        struct usb_state usb = usb_look();
        if (!s.iphone && !s.link && usb.apple) usb = (struct usb_state){0};
        if (usb.apple != s.usb.apple) say(usb.apple ? "An iPhone is plugged in" : "The iPhone has left the USB port");
        if (usb.tethering && !s.usb.tethering) say("The phone offers its internet");
        s.usb = usb;
        // usbmuxd handles the iPhone's Trust prompt and pairing.
        bool mux = s.enabled && s.usb.apple;
        if (mux && !s.mux) {
            char *socket = PATH_OF("runtime/usbmuxd");
            char address[300];
            snprintf(address, sizeof(address), "UNIX:%s", socket);
            setenv("USBMUXD_SOCKET_ADDRESS", address, 1);
            setenv("USBMUXD_DEFAULT_DEVICE_MODE", "0", 1);
            s.mux = spawn((char *[]){PATH_OF("bin/usbmuxd"), "-S", socket, "-P", "NONE", "-C", PATH_OF("pairing"),
                                     NULL}, HELPER);
        } else if (!mux && s.mux) {
            kill(s.mux, SIGTERM);
        }
    }
    if (s.script) return;
    if (*s.routed && (s.broken || strcmp(s.routed, s.lease))) {
        if (!s.cleaning || !s.retry_at) run_network(true);  // Only a cleanup that has failed waits.
    } else if (s.retry_at && !succeeded(s.result)) {
        return;
    } else if (*s.lease && s.stale) {
        run_network(false);
    } else if (!s.link && !s.dhcp && s.enabled && s.usb.tethering) {
        raise_link();
    }
}

static int time_left(void) {
    int64_t due = s.script ? 0 : s.retry_at, now = now_ms();
    if (s.link) {
        int64_t link = link_due(s.link);
        if (link && (!due || link < due)) due = link;
        int64_t silent = !s.script && in_use() ? link_unanswered(s.link) : 0;
        if (silent) {
            silent += SILENCE;
            if (now >= silent) {
                say("The internet has not answered for %d s", SILENCE / 1000);
                link_forgive(s.link);
                s.stale = s.check = true;
                return 0;
            }
            if (!due || silent < due) due = silent;
        }
    }
    return !due ? -1 : due <= now ? 0 : (int)(due - now);
}

static void loop(void) {
    struct pollfd fds[SOURCES + LINK_FDS];
    for (;;) {
        settle();
        if (!s.boot) report();
        int count = SOURCES, timeout = time_left();
        for (int i = 0; i < SOURCES; i++) fds[i] = (struct pollfd){.fd = s.fds[i], .events = POLLIN};
        if (s.link) count += link_fds(s.link, fds + SOURCES);
        if (poll(fds, count, timeout) < 0) {
            if (errno == EINTR) continue;
            say("Wait: %s", strerror(errno));
            exit(1);
        }
        // The link first: the others may close it.
        if (s.link && !link_step(s.link, fds + SOURCES, count - SOURCES)) {
            drop_link();
            again_later();
        }
        if (fds[DEVICES].revents) read_devices();
        if (fds[LEASES].revents) read_leases();
        if (fds[NETWORKS].revents && s.fds[NETWORKS] >= 0) read_route_changes();
        if (fds[SIGNALS].revents) read_signals();
    }
}

// --- Start and cleanup

// Waits for a service or cleanup that still runs. The lock goes with the last process that has it.
static int lock(const char *base) {
    char path[256];
    snprintf(path, sizeof(path), "%s/runtime/lock", base);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    while (flock(fd, LOCK_EX) < 0)
        if (errno != EINTR) return -1;
    return fd;
}

static bool anything_set_up(void) {
    return access(PATH_OF("runtime/active"), F_OK) == 0;
}

static int take_down(void) {
    if (!anything_set_up()) return 0;
    fcntl(s.lock, F_SETFD, 0);  // The script keeps the lock until it is done.
    execl("/system/bin/sh", "sh", PATH_OF("scripts/network.sh"), s.base, "down", (char *)NULL);
    return 1;
}

int clean_up(const char *base) {
    s.base = base;
    s.lock = lock(base);
    if (s.lock < 0) return 0;
    return take_down();
}

// NEMESIS stops a service with SIGTERM and 0.2 s later with SIGKILL. This process outlives it, waits until the last
// script has ended as well, and takes down what is set up.
static void leave_guard(void) {
    int alive[2];
    if (pipe2(alive, O_CLOEXEC) < 0) goto failed;
    pid_t pid = fork();
    if (pid < 0) goto failed;
    if (pid == 0) {
        char byte;
        close(alive[1]);
        setsid();
        signal(SIGTERM, SIG_IGN);
        signal(SIGINT, SIG_IGN);
        while (read(alive[0], &byte, 1) < 0 && errno == EINTR) {}
        _exit(take_down());
    }
    close(alive[0]);
    s.alive = alive[1];
    return;

failed:
    say("Start the guard: %s", strerror(errno));
    exit(1);
}

int serve(const char *base) {
    s.base = base;
    s.id = strrchr(base, '/') + 1;
    s.fds[NETWORKS] = -1;
    s.result = -1;
    again_now();
    s.lock = lock(base);
    if (s.lock < 0) {
        say("%s/runtime/lock: %s", base, strerror(errno));
        return 1;
    }
    leave_guard();

    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGUSR1);
    sigaddset(&signals, SIGCHLD);
    sigprocmask(SIG_BLOCK, &signals, NULL);
    s.fds[SIGNALS] = signalfd(-1, &signals, SFD_NONBLOCK | SFD_CLOEXEC);

    int leases[2];
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK, .nl_groups = 1};
    s.fds[DEVICES] = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (s.fds[SIGNALS] < 0 || s.fds[DEVICES] < 0 || bind(s.fds[DEVICES], (struct sockaddr *)&kernel, sizeof(kernel)) < 0 ||
        pipe2(leases, O_CLOEXEC | O_NONBLOCK) < 0) {
        say("Start: %s", strerror(errno));
        return 1;
    }
    s.fds[LEASES] = leases[0];
    s.lease_pipe = leases[1];

    char booted[PROPERTY_SIZE];
    read_settings();
    read_port();
    if (anything_set_up()) strcpy(s.routed, "?");  // Left by a run whose cleanup did not finish.
    s.look = true;
    if (*property_get(BOOTED, booted)) say("Ready");
    else s.boot = watcher(wait_for_boot);
    loop();
    return 0;
}
