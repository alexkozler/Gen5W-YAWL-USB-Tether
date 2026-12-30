// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>

#define IFACE "usbtether0"

// main.c: the log, with the seconds since power-on.
__attribute__((format(printf, 1, 2))) void say(const char *format, ...);
int64_t now_ms(void);

// property.c: Android's properties.
enum { PROPERTY_SIZE = 92 };
const char *property_get(const char *name, char *value);  // Returns value, which is empty if there is none.
void property_set(const char *name, const char *value);
uint32_t property_serial(void);
void property_wait(uint32_t serial);  // Until any property has changed since property_serial().

// link.c: the phone's Ethernet over USB, joined to the TAP interface.
struct link;
enum { LINK_FDS = 9 };
struct usb_state {
    bool apple;      // An iPhone or iPad is plugged in.
    bool tethering;  // A phone offers its internet.
};
struct usb_state usb_look(void);
struct link *link_open(void);
void link_close(struct link *l);
int link_fds(const struct link *l, struct pollfd *fds);
bool link_step(struct link *l, const struct pollfd *fds, int count);  // False when the link has ended.
int64_t link_due(const struct link *l);  // When link_step has to run without an event, or 0.
void link_gateway(struct link *l, uint32_t gateway);
int64_t link_unanswered(const struct link *l);  // Since when the internet has not answered, or 0.
void link_forgive(struct link *l);

// service.c: the service, and the cleanup after it.
int serve(const char *base);
int clean_up(const char *base);

// tools.c: what udhcpc and network.sh call.
enum { LEASE_FD = 9 };  // Where udhcpc's script reports. udhcpc uses 3 and 4 itself.
int report_lease(const char *event);
int list_networks(void);
int check_internet(const char *source);
