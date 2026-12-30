// SPDX-License-Identifier: AGPL-3.0-only
#include "usb-tether.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

int64_t now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * INT64_C(1000) + now.tv_nsec / 1000000;
}

void say(const char *format, ...) {
    char text[512];
    va_list args;
    int64_t now = now_ms();
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    // One write per line: the scripts use the same log.
    printf("[%lld.%02lld] %s\n", (long long)now / 1000, (long long)now % 1000 / 10, text);
    fflush(stdout);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--run")) return serve(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--down")) return clean_up(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--check")) return check_internet(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--networks")) return list_networks();
    if (argc == 2 && argv[1][0] != '-') return report_lease(argv[1]);
    fprintf(stderr, "Usage: %s --run package-dir | --down package-dir | --networks | --check source-address\n"
                    "udhcpc runs it as its script.\n", argv[0]);
    return 2;
}
