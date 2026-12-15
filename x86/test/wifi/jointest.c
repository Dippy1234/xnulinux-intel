// SPDX-License-Identifier: GPL-2.0-only
/* A stand-in for XnuWiFi, for xnu-wifi's joins: jointest XNU-WIFI INTERFACE. Expects a WPA2 network "xnu test" (password
 * "correct horse") whose access point is wlan1 of this same Linux, 10.9.0.1. Every step prints ok or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "../../kexts/XnuWiFi/link.h"
#include "pmk.h"        /* static const uint8_t pmk[32]: made by run.sh */

static int fd, bad;
static uint8_t in[1 << 16], body[XW_MAX];
static size_t have;
static const uint8_t own[6] = {2, 0x58, 0x4e, 0x55, 0, 9};
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void check(int ok, const char *what) { printf("%s  %s\n", ok ? "ok  " : "FAIL", what); bad += !ok; fflush(stdout); }

static void tell(int type, const void *b, size_t n)
{
    uint8_t m[XW_MAX] = {0};
    struct xw_head h = {sizeof(h) + n, type, 0};
    size_t all = (h.length + 3) & ~3u, done = 0;
    memcpy(m, &h, sizeof(h));
    memcpy(m + sizeof(h), b, n);
    while (done < all) {
        ssize_t k = write(fd, m + done, all - done);
        if (k > 0) done += k; else usleep(1000);
    }
}

/* the next message into body: its type, 0 when none comes in time */
static int next(double wait, size_t *size)
{
    double end = now() + wait;
    for (;;) {
        struct xw_head h;
        if (have >= sizeof(h)) {
            memcpy(&h, in, sizeof(h));
            size_t all = (h.length + 3) & ~3u;
            if (h.length < sizeof(h) || h.length > XW_MAX) { check(0, "framing"); exit(1); }
            if (have >= all) {
                *size = h.length - sizeof(h);
                memcpy(body, in + sizeof(h), *size);
                memmove(in, in + all, have -= all);
                return h.type;
            }
        }
        struct pollfd p = {fd, POLLIN, 0};
        if (now() > end) return 0;
        if (poll(&p, 1, 100) > 0) {
            ssize_t k = read(fd, in + have, sizeof(in) - have);
            if (k > 0) have += k;
        }
    }
}

static int wait_for(int a, int b, double t, size_t *n)
{
    double end = now() + t;
    int got;
    while (now() < end)
        if ((got = next(end - now(), n)) == a || got == b) return got;
    return 0;
}

static uint16_t sum(const uint8_t *p, size_t n)
{
    uint32_t s = 0;
    for (size_t i = 0; i < n; i += 2) s += p[i] << 8 | (i + 1 < n ? p[i + 1] : 0);
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return htons(~s);
}

int main(int argc, char **argv)
{
    static uint8_t ap[6];
    char name[64];
    size_t n;
    struct termios t;
    int got;
    if (argc != 3) return 2;
    fd = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    grantpt(fd); unlockpt(fd);
    ptsname_r(fd, name, sizeof(name));
    int s = open(name, O_RDWR | O_NOCTTY);
    tcgetattr(s, &t); cfmakeraw(&t); tcsetattr(s, TCSANOW, &t);
    unlink("/dev/xnu-chan9");
    if (symlink(name, "/dev/xnu-chan9")) return 1;
    pid_t child = fork();
    if (!child) { close(fd); close(s); execl(argv[1], argv[1], "-c", "9", argv[2], (char *)0); _exit(127); }

    tell(XW_HELLO, "", 0);
    check(wait_for(XW_RADIO, 0, 5, &n) && ((struct xw_radio *)body)->count > 0, "the radio's channels");
    struct xw_scan q = {0};
    for (int tries = 0; tries < 4 && !ap[0] && !ap[5]; tries++) {
        tell(XW_SCAN, &q, sizeof(q));
        while ((got = wait_for(XW_BEACON, XW_SCANNED, 15, &n)) == XW_BEACON) {
            struct xw_beacon *b = (void *)body;
            if (b->ieLength > 10 && b->ies[1] == 8 && !memcmp(b->ies + 2, "xnu test", 8)) memcpy(ap, b->bssid, 6);
        }
    }
    check(ap[0] || ap[5], "a scan finds the network");

    struct xw_join j = {.number = 1, .ssid = "xnu test", .ssidLength = 8, .security = XW_PSK};
    memcpy(j.own, own, 6); memcpy(j.bssid, ap, 6); memcpy(j.key, pmk, 32);
    j.key[0] ^= 1;
    tell(XW_JOIN, &j, sizeof(j));
    got = wait_for(XW_JOINED, XW_FAILED, 30, &n);
    check(got == XW_FAILED && ((struct xw_link *)body)->why == XW_WHY_KEY, "a wrong key is refused, and said to be wrong");

    for (int round = 2; round < 4; round++) {
        j.number = round; j.key[0] = pmk[0];
        tell(XW_JOIN, &j, sizeof(j));
        got = wait_for(XW_JOINED, XW_FAILED, 30, &n);
        check(got == XW_JOINED && ((struct xw_link *)body)->number == (uint32_t)round, "the right key connects");
        check(wait_for(XW_BEACON, 0, 5, &n) && !memcmp(body, ap, 6), "the network's beacon follows");

        uint8_t arp[42] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, [12] = 8, 6, 0, 1, 8, 0, 6, 4, 0, 1};
        memcpy(arp + 6, own, 6); memcpy(arp + 22, own, 6);
        memcpy(arp + 28, "\x0a\x09\x00\x02", 4); memcpy(arp + 38, "\x0a\x09\x00\x01", 4);
        int answered = 0;
        for (int i = 0; i < 5 && !answered; i++) {
            tell(XW_FRAME, arp, sizeof(arp));
            double end = now() + 1;
            while (!answered && now() < end && wait_for(XW_FRAME, 0, 1, &n))
                answered = n >= 42 && body[12] == 8 && body[13] == 6 && body[21] == 2 && !memcmp(body + 28, "\x0a\x09\x00\x01", 4);
        }
        check(answered, "ARP through the link");
        int back = 0;
        for (int i = 0; i < 200; i++) {
            uint8_t f[1514] = {0}, *ip = f + 14, *ic = f + 34;
            memcpy(f, ap, 6); memcpy(f + 6, own, 6); f[12] = 8;
            ip[0] = 0x45; ip[2] = 1500 >> 8; ip[3] = 1500 & 255; ip[8] = 64; ip[9] = 1;
            memcpy(ip + 12, "\x0a\x09\x00\x02\x0a\x09\x00\x01", 8);
            *(uint16_t *)(ip + 10) = sum(ip, 20);
            ic[0] = 8; ic[7] = i;
            for (int k = 8; k < 1480; k++) ic[k] = k * 7 + i;
            *(uint16_t *)(ic + 2) = sum(ic, 1480);
            tell(XW_FRAME, f, sizeof(f));
            double end = now() + 1;
            while (now() < end && wait_for(XW_FRAME, 0, 1, &n))
                if (n == 1514 && body[23] == 1 && body[34] == 0 && body[41] == i) { back += !memcmp(body + 42, f + 42, 1472); break; }
        }
        printf("      %d of 200 full-size pings came back whole\n", back);
        check(back >= 198, "full-size frames both ways");
        check(wait_for(XW_SIGNAL, 0, 5, &n) && ((struct xw_signal *)body)->rssi < 0, "the signal's strength");
        check(system("ip -br addr show dev xnuwl0 | grep -qE '10\\.|fe80|192'") != 0, "Linux has no address on the station");
        if (round == 2) {
            tell(XW_LEAVE, "", 0);
            sleep(2);
            check(system("ip link show xnuwl0 >/dev/null 2>&1") != 0, "the station is gone after leaving");
        }
    }
    if (system("pkill -f ap.conf")) check(0, "stopping the access point");
    got = wait_for(XW_LOST, 0, 40, &n);
    check(got == XW_LOST && ((struct xw_link *)body)->number == 3, "macOS hears when the access point goes away");
    kill(child, SIGTERM);
    waitpid(child, &got, 0);
    check(WIFEXITED(got) && !WEXITSTATUS(got) && system("pgrep -f [x]nu-wifi/conf >/dev/null"), "a clean end, no wpa_supplicant left");
    check(system("grep -rqsE \"$(cat /pmk.txt)\" /run/xnu-wifi /dev/shm") != 0, "the key is in no file");
    printf("RESULT %s\n", bad ? "FAIL" : "PASS");
    return bad;
}
