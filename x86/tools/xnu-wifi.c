// SPDX-License-Identifier: GPL-2.0-only
/*
 * The radio of XnuWiFi, the hosted macOS's Wi-Fi card: what it asks for on /dev/xnu-chan3 (x86/kexts/XnuWiFi/link.h) is
 * done here with Linux's driver, through nl80211.
 *
 *   xnu-wifi [-c CHANNEL] INTERFACE      (root: a scan needs it)
 *
 * Scans go through INTERFACE, Linux's own, which stays connected. For a join macOS gets a station of its own on the same
 * radio, "xnuwl0" with macOS's address: wpa_supplicant connects it (the key goes there through its control socket, and
 * nowhere else), and its frames go to macOS and back as they are. Linux has no address on it and forwards nothing from it.
 *
 *   xnu-wifi -t INTERFACE                says what macOS would be told, from the last scan; needs no root
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ethtool.h>
#include <linux/genetlink.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/nl80211.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../kexts/XnuWiFi/link.h"

static int chan = -1, test;
static unsigned ifindex;
static char ifname[IFNAMSIZ];
static uint16_t family;
static uint32_t scan_group;

static void say(const char *f, ...)
{
    va_list a;
    va_start(a, f);
    fputs("xnu-wifi: ", stderr);
    vfprintf(stderr, f, a);
    fputc('\n', stderr);
    va_end(a);
}

/* ---- netlink, the little of it that is needed */

struct msg { struct nlmsghdr n; struct genlmsghdr g; char b[4096]; };

static void *put(struct msg *m, int type, const void *data, size_t size)
{
    struct nlattr *a = (void *)((char *)m + NLMSG_ALIGN(m->n.nlmsg_len));
    a->nla_type = type;
    a->nla_len = NLA_HDRLEN + size;
    if (size)
        memcpy(a + 1, data, size);
    m->n.nlmsg_len = NLMSG_ALIGN(m->n.nlmsg_len) + NLA_ALIGN(a->nla_len);
    return a;
}

static void end(struct msg *m, struct nlattr *nest) { nest->nla_len = (char *)m + m->n.nlmsg_len - (char *)nest; }

static void begin(struct msg *m, uint16_t fam, int cmd, int flags)
{
    memset(m, 0, sizeof(*m));
    m->n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
    m->n.nlmsg_type = fam;
    m->n.nlmsg_flags = NLM_F_REQUEST | flags;
    m->g.cmd = cmd;
    m->g.version = 1;
}

static void parse(struct nlattr **t, int max, const void *data, int size)
{
    const struct nlattr *a = data;
    memset(t, 0, sizeof(*t) * (max + 1));
    for (; size >= NLA_HDRLEN && a->nla_len >= NLA_HDRLEN && a->nla_len <= size;
         size -= NLA_ALIGN(a->nla_len), a = (void *)((char *)a + NLA_ALIGN(a->nla_len)))
        if ((a->nla_type & NLA_TYPE_MASK) <= max)
            t[a->nla_type & NLA_TYPE_MASK] = (struct nlattr *)a;
}
#define DATA(a) ((void *)((char *)(a) + NLA_HDRLEN))
#define SIZE(a) ((int)(a)->nla_len - NLA_HDRLEN)
#define EACH(a, nest) int left_ = SIZE(nest); left_ >= NLA_HDRLEN && (a)->nla_len >= NLA_HDRLEN && (a)->nla_len <= left_; \
        left_ -= NLA_ALIGN((a)->nla_len), (a) = (void *)((char *)(a) + NLA_ALIGN((a)->nla_len))
static uint32_t u32(struct nlattr *a) { uint32_t v = 0; if (a && SIZE(a) >= 4) memcpy(&v, DATA(a), 4); return v; }
static uint16_t u16(struct nlattr *a) { uint16_t v = 0; if (a && SIZE(a) >= 2) memcpy(&v, DATA(a), 2); return v; }

static int nl_open(void)
{
    struct sockaddr_nl a = {.nl_family = AF_NETLINK};
    struct timeval t = {2, 0};
    int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC), big = 1 << 20;
    if (s < 0 || bind(s, (void *)&a, sizeof(a)))
        return -1;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
    return s;
}

/* sends m and hands every answer to got(); 0 or -errno. A socket of its own: the answers never mix with events */
static int ask(struct msg *m, void (*got)(struct nlattr **, void *), void *arg)
{
    static char b[1 << 17];
    int s = nl_open(), r = -EIO;
    if (s < 0)
        return -errno;
    m->n.nlmsg_flags |= NLM_F_ACK;
    if (send(s, m, m->n.nlmsg_len, 0) < 0)
        r = -errno;
    else
        for (;;) {
            int n = recv(s, b, sizeof(b), 0);
            if (n <= 0) {
                r = n ? -errno : -EIO;
                break;
            }
            for (struct nlmsghdr *h = (void *)b; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
                if (h->nlmsg_type == NLMSG_ERROR) {
                    r = ((struct nlmsgerr *)NLMSG_DATA(h))->error;
                    goto out;
                }
                if (h->nlmsg_type == NLMSG_DONE) {
                    r = 0;
                    goto out;
                }
                struct nlattr *t[NL80211_ATTR_MAX + 1];
                parse(t, NL80211_ATTR_MAX, (char *)NLMSG_DATA(h) + GENL_HDRLEN, h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN));
                if (got)
                    got(t, arg);
            }
        }
out:
    close(s);
    return r;
}

static void got_family(struct nlattr **t, void *arg)
{
    (void)arg;
    family = u16(t[CTRL_ATTR_FAMILY_ID]);
    if (t[CTRL_ATTR_MCAST_GROUPS]) {
        struct nlattr *g = DATA(t[CTRL_ATTR_MCAST_GROUPS]);
        for (EACH(g, t[CTRL_ATTR_MCAST_GROUPS])) {
            struct nlattr *x[CTRL_ATTR_MCAST_GRP_MAX + 1];
            parse(x, CTRL_ATTR_MCAST_GRP_MAX, DATA(g), SIZE(g));
            if (x[CTRL_ATTR_MCAST_GRP_NAME] && !strcmp(DATA(x[CTRL_ATTR_MCAST_GRP_NAME]), "scan"))
                scan_group = u32(x[CTRL_ATTR_MCAST_GRP_ID]);
        }
    }
}

/* ---- to macOS */

static void tell(int type, const void *body, size_t size)
{
    char b[XW_MAX] = {0};
    struct xw_head h = {sizeof(h) + size, type, 0};
    size_t all = (h.length + 3) & ~3u, done = 0;
    if (all > sizeof(b) || test)
        return;
    memcpy(b, &h, sizeof(h));
    memcpy(b + sizeof(h), body, size);
    while (done < all) {                /* all of it: half a message would spoil every one after it */
        ssize_t n = write(chan, b + done, all - done);
        if (n > 0) {
            done += n;
        } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
            return;                     /* macOS is gone: the read says so */
        } else {
            struct pollfd p = {chan, POLLOUT, 0};
            if (poll(&p, 1, 2000) == 0 && !done)
                return;
        }
    }
}

static int number(unsigned mhz)     /* 0: not one macOS is told of (6 GHz) */
{
    if (mhz == 2484)
        return 14;
    if (mhz >= 2412 && mhz <= 2472)
        return (mhz - 2407) / 5;
    return mhz >= 5180 && mhz <= 5885 ? (int)(mhz - 5000) / 5 : 0;
}

struct radio { struct xw_radio r; struct xw_channel c[64]; };

static void got_wiphy(struct nlattr **t, void *arg)
{
    struct radio *r = arg;
    if (!t[NL80211_ATTR_WIPHY_BANDS])
        return;
    struct nlattr *band = DATA(t[NL80211_ATTR_WIPHY_BANDS]);
    for (EACH(band, t[NL80211_ATTR_WIPHY_BANDS])) {
        struct nlattr *b[NL80211_BAND_ATTR_MAX + 1];
        parse(b, NL80211_BAND_ATTR_MAX, DATA(band), SIZE(band));
        if (!b[NL80211_BAND_ATTR_FREQS])
            continue;
        struct nlattr *f = DATA(b[NL80211_BAND_ATTR_FREQS]);
        for (EACH(f, b[NL80211_BAND_ATTR_FREQS])) {
            struct nlattr *x[NL80211_FREQUENCY_ATTR_MAX + 1];
            parse(x, NL80211_FREQUENCY_ATTR_MAX, DATA(f), SIZE(f));
            int n = number(u32(x[NL80211_FREQUENCY_ATTR_FREQ]));
            if (!n || x[NL80211_FREQUENCY_ATTR_DISABLED] || r->r.count >= 64)
                continue;
            struct xw_channel *c = &r->c[r->r.count++];
            c->number = n;
            c->flags = (x[NL80211_FREQUENCY_ATTR_RADAR] ? XW_DFS : 0) | (x[NL80211_FREQUENCY_ATTR_NO_IR] ? XW_PASSIVE : 0);
        }
    }
}

static void got_reg(struct nlattr **t, void *arg)
{
    struct radio *r = arg;
    if (t[NL80211_ATTR_REG_ALPHA2] && !t[NL80211_ATTR_WIPHY])
        memcpy(r->r.country, DATA(t[NL80211_ATTR_REG_ALPHA2]), 2);
}

static void radio(void)
{
    struct radio r = {0};
    struct msg m;
    begin(&m, family, NL80211_CMD_GET_WIPHY, NLM_F_DUMP);
    put(&m, NL80211_ATTR_IFINDEX, &ifindex, 4);
    put(&m, NL80211_ATTR_SPLIT_WIPHY_DUMP, 0, 0);
    int e = ask(&m, got_wiphy, &r);
    begin(&m, family, NL80211_CMD_GET_REG, 0);
    ask(&m, got_reg, &r);
    if (r.r.country[0] < 'A')           /* "00", the world's */
        memcpy(r.r.country, "US", 2);
    say("%u channels, country %.2s%s%s", r.r.count, r.r.country, e ? ": " : "", e ? strerror(-e) : "");
    tell(XW_RADIO, &r, sizeof(r.r) + r.r.count * sizeof(r.c[0]));
}

static void got_bss(struct nlattr **t, void *arg)
{
    struct nlattr *b[NL80211_BSS_MAX + 1], *ies;
    struct { struct xw_beacon h; uint8_t ies[XW_IES]; } x = {0};
    if (!t[NL80211_ATTR_BSS])
        return;
    parse(b, NL80211_BSS_MAX, DATA(t[NL80211_ATTR_BSS]), SIZE(t[NL80211_ATTR_BSS]));
    ies = b[NL80211_BSS_INFORMATION_ELEMENTS] ? b[NL80211_BSS_INFORMATION_ELEMENTS] : b[NL80211_BSS_BEACON_IES];
    int n = number(u32(b[NL80211_BSS_FREQUENCY]));
    if (!n || !ies || SIZE(ies) > XW_IES || !b[NL80211_BSS_BSSID] || u32(b[NL80211_BSS_SEEN_MS_AGO]) > 30000)
        return;
    memcpy(x.h.bssid, DATA(b[NL80211_BSS_BSSID]), 6);
    x.h.channel = n;
    x.h.rssi = (int32_t)u32(b[NL80211_BSS_SIGNAL_MBM]) / 100;
    if (!b[NL80211_BSS_SIGNAL_MBM])
        x.h.rssi = -60;
    x.h.interval = u16(b[NL80211_BSS_BEACON_INTERVAL]);
    x.h.capability = u16(b[NL80211_BSS_CAPABILITY]);
    x.h.ieLength = SIZE(ies);
    memcpy(x.ies, DATA(ies), SIZE(ies));
    tell(XW_BEACON, &x, sizeof(x.h) + x.h.ieLength);
    ++*(int *)arg;
}

/* the beacon of one network, for who has just joined it */
static const uint8_t *only;
static void got_one(struct nlattr **t, void *arg)
{
    struct nlattr *b[NL80211_BSS_MAX + 1];
    if (!t[NL80211_ATTR_BSS])
        return;
    parse(b, NL80211_BSS_MAX, DATA(t[NL80211_ATTR_BSS]), SIZE(t[NL80211_ATTR_BSS]));
    if (b[NL80211_BSS_BSSID] && !*(int *)arg && !memcmp(DATA(b[NL80211_BSS_BSSID]), only, 6))
        got_bss(t, arg);
}

static void results(void)
{
    int n = 0;
    struct msg m;
    begin(&m, family, NL80211_CMD_GET_SCAN, NLM_F_DUMP);
    put(&m, NL80211_ATTR_IFINDEX, &ifindex, 4);
    int e = ask(&m, got_bss, &n);
    int32_t status = e;
    tell(XW_SCANNED, &status, 4);
    say("%d networks for macOS%s%s", n, e ? ": " : "", e ? strerror(-e) : "");
}

static int scan(const struct xw_scan *q)
{
    struct msg m;
    begin(&m, family, NL80211_CMD_TRIGGER_SCAN, 0);
    put(&m, NL80211_ATTR_IFINDEX, &ifindex, 4);
    struct nlattr *nest = put(&m, NL80211_ATTR_SCAN_SSIDS, 0, 0);
    put(&m, 1, "", 0);                  /* any network, and a hidden one by its name */
    if (q->ssidLength && q->ssidLength <= 32)
        put(&m, 2, q->ssid, q->ssidLength);
    end(&m, nest);
    return ask(&m, 0, 0);
}

static double now(void);

#include "xnu-wifi-join.h"

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    int o, channel = XW_CHANNEL;
    while ((o = getopt(argc, argv, "c:t")) != -1)
        if (o == 'c')
            channel = atoi(optarg);
        else if (o == 't')
            test = 1;
        else
            return 2;
    if (optind + 1 != argc || !(ifindex = if_nametoindex(argv[optind]))) {
        say("which Wi-Fi interface? (%s)", optind < argc ? argv[optind] : "none named");
        return 2;
    }
    snprintf(ifname, sizeof(ifname), "%s", argv[optind]);
    struct msg m;
    begin(&m, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, 0);
    put(&m, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
    int e = ask(&m, got_family, 0);
    if (!family) {
        say("no nl80211: %s", strerror(-e));
        return 1;
    }
    if (test) {
        radio();
        results();
        return 0;
    }
    char path[32];
    snprintf(path, sizeof(path), "/dev/xnu-chan%d", channel);
    if ((chan = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC)) < 0) {
        say("%s: %s", path, strerror(errno));
        return 1;
    }
    int events = nl_open();
    if (events < 0 || setsockopt(events, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &scan_group, 4)) {
        say("no scan events: %s", strerror(errno));
        return 1;
    }
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    double due = 0;                     /* a scan macOS waits for: by then it gets what there is */
    static uint8_t in[16 * XW_MAX];
    size_t have = 0;
    for (;;) {
        struct pollfd p[4] = {{chan, POLLIN, 0}, {events, POLLIN, 0}, {join.monitor, POLLIN, 0}, {join.packets, POLLIN, 0}};
        poll(p, 4, due || join.state == JOINING ? 200 : 1000);
        if (stopping)
            break;
        if (p[2].revents)
            join_events();
        if (p[3].revents)
            join_frames();
        join_tick();
        if (p[1].revents & POLLIN) {
            static char b[1 << 16];
            int n = recv(events, b, sizeof(b), MSG_DONTWAIT);
            for (struct nlmsghdr *h = (void *)b; n > 0 && NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
                int c = ((struct genlmsghdr *)NLMSG_DATA(h))->cmd;
                if (due && h->nlmsg_type == family && (c == NL80211_CMD_NEW_SCAN_RESULTS || c == NL80211_CMD_SCAN_ABORTED)) {
                    due = 0;
                    results();
                }
            }
        }
        if (due && now() > due) {
            due = 0;
            results();
        }
        if (!(p[0].revents & (POLLIN | POLLHUP | POLLERR)))
            continue;
        ssize_t n = read(chan, in + have, sizeof(in) - have);
        if (n == 0)
            break;                      /* macOS is gone */
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR)
                continue;
            break;
        }
        have += n;
        size_t at = 0;
        while (have - at >= sizeof(struct xw_head)) {
            struct xw_head h;
            memcpy(&h, in + at, sizeof(h));
            if (h.length < sizeof(h) || h.length > XW_MAX) {
                at = have;
                break;
            }
            if (have - at < ((h.length + 3) & ~3u))
                break;
            if (h.type == XW_HELLO)
                radio();
            if (h.type == XW_SCAN && h.length == sizeof(h) + sizeof(struct xw_scan)) {
                struct xw_scan q;
                memcpy(&q, in + at + sizeof(h), sizeof(q));
                e = scan(&q);
                if (e && e != -EBUSY)   /* busy: someone's scan runs, its results are as good */
                    say("scan: %s", strerror(-e));
                due = now() + (e && e != -EBUSY ? 0.01 : 12);
            }
            if (h.type == XW_JOIN && h.length == sizeof(h) + sizeof(struct xw_join)) {
                struct xw_join q;
                memcpy(&q, in + at + sizeof(h), sizeof(q));
                join_start(&q);
                explicit_bzero(&q, sizeof(q));
                explicit_bzero(in + at, h.length);
            }
            if (h.type == XW_LEAVE)
                join_stop();
            if (h.type == XW_FRAME)
                join_send(in + at + sizeof(h), h.length - sizeof(h));
            at += h.length + (-h.length & 3);
        }
        memmove(in, in + at, have - at);
        have -= at;
    }
    join_end();
    say("%s", stopping ? "stopped" : "macOS is gone");
    return 0;
}
