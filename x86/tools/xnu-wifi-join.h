/* SPDX-License-Identifier: GPL-2.0-only */
/* xnu-wifi.c's joins: macOS's own station on Linux's radio, connected by a wpa_supplicant of its own. */

#define STATION "xnuwl0"
#define RUN "/run/xnu-wifi"                     /* root's alone: wpa_supplicant's control socket */

enum { IDLE, JOINING, JOINED };
static struct {
    int state, monitor, control, packets;
    int borrowed, have_saved_mac;
    pid_t supplicant;
    unsigned index;                             /* the station's; 0: none */
    char dev[IFNAMSIZ];
    uint8_t saved_mac[6];
    struct xw_join q;                           /* without its key */
    double due, signal;
    uint32_t beacons;
} join = {.monitor = -1, .control = -1, .packets = -1, .dev = STATION};

static volatile sig_atomic_t stopping;
static void stop(int s) { (void)s; stopping = 1; }

static void write_file(const char *path, const char *text)
{
    int f = open(path, O_WRONLY | O_CLOEXEC);
    if (f < 0 || write(f, text, strlen(text)) < 0)
        say("%s: %s", path, strerror(errno));
    if (f >= 0)
        close(f);
}

/* one request to wpa_supplicant; its answer, or "" */
static const char *supplicant(const char *f, ...)
{
    static char answer[4096];
    char ask[512];
    va_list a;
    va_start(a, f);
    int n = vsnprintf(ask, sizeof(ask), f, a);
    va_end(a);
    while (recv(join.control, answer, sizeof(answer), MSG_DONTWAIT) > 0)
        ;                                       /* a late answer to an older request */
    struct pollfd p = {join.control, POLLIN, 0};
    ssize_t got = -1;
    if (send(join.control, ask, n, 0) == n && poll(&p, 1, 3000) > 0)
        got = recv(join.control, answer, sizeof(answer) - 1, MSG_DONTWAIT);
    explicit_bzero(ask, sizeof(ask));
    answer[got > 0 ? got : 0] = 0;
    return answer;
}

static int control_open(const char *mine)
{
    struct sockaddr_un me = {.sun_family = AF_UNIX}, it = {.sun_family = AF_UNIX};
    int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    snprintf(it.sun_path, sizeof(it.sun_path), RUN "/%s", join.dev);
    snprintf(me.sun_path, sizeof(me.sun_path), RUN "/%s", mine);
    unlink(me.sun_path);
    if (s >= 0 && !bind(s, (void *)&me, sizeof(me)) && !connect(s, (void *)&it, sizeof(it)))
        return s;
    if (s >= 0)
        close(s);
    return -1;
}

static int link_set(const uint8_t *address, int up)
{
    struct ifreq r = {0};
    snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", join.dev);
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), e = 0;
    if (address) {
        r.ifr_hwaddr.sa_family = 1;             /* Ethernet */
        memcpy(r.ifr_hwaddr.sa_data, address, 6);
        if (ioctl(s, SIOCSIFHWADDR, &r))
            e = -errno;
    } else if (ioctl(s, SIOCGIFFLAGS, &r)) {
        e = -errno;
    } else {
        r.ifr_flags = up ? r.ifr_flags | IFF_UP : r.ifr_flags & ~IFF_UP;
        if (ioctl(s, SIOCSIFFLAGS, &r))
            e = -errno;
    }
    close(s);
    return e;
}

static void got_index(struct nlattr **t, void *arg) { *(unsigned *)arg = u32(t[NL80211_ATTR_IFINDEX]); }

static void station_delete(void)
{
    struct msg m;
    unsigned i = if_nametoindex(STATION);
    if (i) {
        begin(&m, family, NL80211_CMD_DEL_INTERFACE, 0);
        put(&m, NL80211_ATTR_IFINDEX, &i, 4);
        ask(&m, 0, 0);
    }
    join.index = 0;
}

static void set_net_sysctls(const char *dev, const char *dis_v6, const char *arp_ig)
{
    char p[128];
    snprintf(p, sizeof(p), "/proc/sys/net/ipv6/conf/%s/disable_ipv6", dev);
    write_file(p, dis_v6);
    snprintf(p, sizeof(p), "/proc/sys/net/ipv4/conf/%s/forwarding", dev);
    write_file(p, "0");
    snprintf(p, sizeof(p), "/proc/sys/net/ipv4/conf/%s/arp_ignore", dev);
    write_file(p, arp_ig);
}

static void setup_iface(const char *dev)
{
    /* nothing of it is for Linux: no addresses, nothing forwarded, no answers to ARP */
    set_net_sysctls(dev, "1", "8");
    /* frames as the radio got them, not merged into ones longer than macOS takes */
    static const uint32_t merged[] = {ETHTOOL_SGRO, ETHTOOL_SGSO, ETHTOOL_STSO};
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    for (unsigned i = 0; i < 3; i++) {
        struct ethtool_value off = {merged[i], 0};
        struct ifreq r = {0};
        snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", dev);
        r.ifr_data = (void *)&off;
        if (ioctl(s, SIOCETHTOOL, &r) && merged[i] == ETHTOOL_SGRO)
            say("GRO stays on: %s", strerror(errno));
    }
    close(s);
}

/* the station, with macOS's address, down */
static int station_make(const uint8_t *address)
{
    struct msg m;
    uint32_t kind = NL80211_IFTYPE_STATION;
    station_delete();                           /* one that an earlier run left */
    begin(&m, family, NL80211_CMD_NEW_INTERFACE, 0);
    put(&m, NL80211_ATTR_IFINDEX, &ifindex, 4);
    put(&m, NL80211_ATTR_IFNAME, STATION, sizeof(STATION));
    put(&m, NL80211_ATTR_IFTYPE, &kind, 4);
    put(&m, NL80211_ATTR_MAC, address, 6);
    int e = ask(&m, got_index, &join.index);
    if (e)
        return e;
    join.index = if_nametoindex(STATION);
    setup_iface(STATION);
    return 0;
}

static int supplicant_start(void)
{
    char sock_path[sizeof(RUN) + IFNAMSIZ + 2];
    mkdir(RUN, 0700);
    snprintf(sock_path, sizeof(sock_path), RUN "/%s", join.dev);
    unlink(sock_path);
    int f = open(RUN "/conf", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    dprintf(f, "ctrl_interface=" RUN "\nap_scan=1\np2p_disabled=1\nupdate_config=0\n");      /* no key in it, ever */
    close(f);
    if (!(join.supplicant = fork())) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        execlp("wpa_supplicant", "wpa_supplicant", "-q", "-Dnl80211", "-i", join.dev, "-c", RUN "/conf", (char *)0);
        _exit(127);
    }
    for (int i = 0; i < 100; i++) {
        usleep(50000);
        if (waitpid(join.supplicant, 0, WNOHANG)) {
            join.supplicant = 0;
            return -ENOENT;
        }
        if ((join.control = control_open("control")) >= 0)
            break;
    }
    join.monitor = join.control < 0 ? -1 : control_open("monitor");
    if (join.monitor < 0 || send(join.monitor, "ATTACH", 6, 0) != 6)
        return -ETIMEDOUT;
    return 0;
}

static void supplicant_stop(void)
{
    if (join.supplicant > 0) {
        kill(join.supplicant, SIGTERM);
        for (int i = 0; i < 40 && !waitpid(join.supplicant, 0, WNOHANG); i++) {
            usleep(50000);
            if (i == 38)
                kill(join.supplicant, SIGKILL);
        }
    }
    join.supplicant = 0;
    if (join.control >= 0)
        close(join.control);
    if (join.monitor >= 0)
        close(join.monitor);
    join.control = join.monitor = -1;
}

static void run(const char *const *argv)
{
    pid_t p = fork();
    if (!p) {
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    waitpid(p, 0, 0);
}

static void host_managed(const char *dev, const char *mode)
{
    if (!access("/run/NetworkManager", F_OK)) {
        const char *const cmd[] = {"nmcli", "dev", "set", dev, "managed", mode, 0};
        run(cmd);
    }
}

/* The end of a join or of a link: the station and its wpa_supplicant go, and the key with them */
static void join_stop(void)
{
    if (join.state != IDLE)
        say("macOS's station is off");
    join.state = IDLE;
    if (join.packets >= 0)
        close(join.packets);
    join.packets = -1;
    supplicant_stop();
    if (join.borrowed) {
        link_set(0, 0);
        if (join.have_saved_mac)
            link_set(join.saved_mac, 0);
        set_net_sysctls(join.dev, "0", "0");
        link_set(0, 1);
        host_managed(join.dev, "yes");
        join.borrowed = 0;
        join.have_saved_mac = 0;
        join.index = 0;
    } else if (join.index) {
        station_delete();
    }
}

#define NM_CONF "/run/NetworkManager/conf.d/xnu-wifi.conf"

static int borrow_host(void)
{
    join.borrowed = 1;
    join.index = ifindex;
    snprintf(join.dev, sizeof(join.dev), "%s", ifname);
    host_managed(join.dev, "no");
    const char *const flush[] = {"ip", "addr", "flush", "dev", join.dev, 0};
    run(flush);
    link_set(0, 0);
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s >= 0) {
        struct ifreq r = {0};
        snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", join.dev);
        if (!ioctl(s, SIOCGIFHWADDR, &r)) {
            memcpy(join.saved_mac, r.ifr_hwaddr.sa_data, 6);
            join.have_saved_mac = 1;
        }
        close(s);
    }
    setup_iface(join.dev);
    return 0;
}

/* NetworkManager would connect any new station to the networks it knows: not this one */
static void nm(int on)
{
    static const char *const reload[] = {"nmcli", "general", "reload", "conf", 0};
    static int told;
    if (access("/run/NetworkManager", F_OK) || on == told)
        return;
    told = on;
    if (on) {
        mkdir("/run/NetworkManager/conf.d", 0755);
        int f = open(NM_CONF, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        dprintf(f, "[device-xnu-wifi]\nmatch-device=interface-name:" STATION "\nmanaged=0\n");
        close(f);
    } else {
        unlink(NM_CONF);
    }
    run(reload);
}

static void join_end(void)
{
    join_stop();
    nm(0);
}

static void answer(int type, uint32_t why, uint16_t reason)
{
    struct xw_link l = {join.q.number, {0}, reason, why};
    memcpy(l.bssid, join.q.bssid, 6);
    tell(type, &l, sizeof(l));
}

static void join_failed(uint32_t why, uint16_t reason, const char *text)
{
    say("the join failed: %s (reason %u)", text, reason);
    answer(XW_FAILED, why, reason);
    join_stop();
}

static void hex(char *out, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        sprintf(out + 2 * i, "%02x", b[i]);
    out[2 * n] = 0;
}

static void join_start(struct xw_join *q)
{
    char ssid[65], key[65];
    int e;
    join_stop();
    join.q = *q;
    explicit_bzero(join.q.key, 32);
    if (!q->ssidLength || q->ssidLength > 32 || (q->own[0] & 1) || q->security > XW_PSK) {
        join_failed(XW_WHY_LINUX, 0, "a request that makes no sense");
        return;
    }
    join.state = JOINING;
    join.due = now() + 25;
    snprintf(join.dev, sizeof(join.dev), "%s", STATION);
    join.borrowed = 0;
    join.have_saved_mac = 0;
    nm(1);
    e = station_make(q->own);
    if (e) {
        say("station %s unavailable (%s); borrowing %s", STATION, strerror(-e), ifname);
        e = borrow_host();
    }
    /* the address once more, as one that was set: udev gives a new device its own otherwise (MACAddressPolicy) */
    if (e || (e = link_set(q->own, 0)) || (e = link_set(0, 1)) || (e = supplicant_start())) {
        join_failed(XW_WHY_LINUX, 0, strerror(-e));
        return;
    }
    const uint8_t *b = q->bssid;
    hex(ssid, q->ssid, q->ssidLength);
    int ok = !strncmp(supplicant("ADD_NETWORK"), "0", 1) && !strncmp(supplicant("SET_NETWORK 0 ssid %s", ssid), "OK", 2) &&
             !strncmp(supplicant("SET_NETWORK 0 scan_ssid 1"), "OK", 2) &&
             !strncmp(supplicant("SET_NETWORK 0 bssid %02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4], b[5]), "OK", 2);
    if (ok && q->security == XW_PSK) {
        hex(key, q->key, 32);
        ok = !strncmp(supplicant("SET_NETWORK 0 key_mgmt WPA-PSK WPA-PSK-SHA256"), "OK", 2) &&
             !strncmp(supplicant("SET_NETWORK 0 ieee80211w 1"), "OK", 2) && !strncmp(supplicant("SET_NETWORK 0 psk %s", key), "OK", 2);
        explicit_bzero(key, sizeof(key));
    } else if (ok) {
        ok = !strncmp(supplicant("SET_NETWORK 0 key_mgmt NONE"), "OK", 2);
    }
    if (!ok || strncmp(supplicant("SELECT_NETWORK 0"), "OK", 2)) {
        join_failed(XW_WHY_LINUX, 0, "wpa_supplicant did not take the network");
        return;
    }
    say("macOS joins a network (%s)", q->security == XW_PSK ? "WPA2" : "open");
}

static int packets_open(void)
{
    struct sockaddr_ll a = {.sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL), .sll_ifindex = (int)join.index};
    int big = 4 << 20, s = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (s < 0)
        return -1;
    setsockopt(s, SOL_SOCKET, SO_RCVBUFFORCE, &big, sizeof(big));
    if (!bind(s, (void *)&a, sizeof(a)))
        return s;
    close(s);
    return -1;
}

static unsigned word(const char *s, const char *name)
{
    const char *at = strstr(s, name);
    return at ? (unsigned)atoi(at + strlen(name)) : 0;
}

static void join_events(void)
{
    char b[4096];
    ssize_t n;
    while (join.monitor >= 0 && (n = recv(join.monitor, b, sizeof(b) - 1, MSG_DONTWAIT)) > 0) {
        b[n] = 0;
        if (strstr(b, "CTRL-EVENT-CONNECTED") && join.state == JOINING) {
            if ((join.packets = packets_open()) < 0) {
                join_failed(XW_WHY_LINUX, 0, strerror(errno));
                return;
            }
            join.state = JOINED;
            join.signal = join.beacons = 0;
            say("macOS is connected");
            answer(XW_JOINED, 0, 0);
            struct msg m;
            int found = 0;
            only = join.q.bssid;
            for (int own = 1; own >= 0 && !found; own--) {
                begin(&m, family, NL80211_CMD_GET_SCAN, NLM_F_DUMP);
                put(&m, NL80211_ATTR_IFINDEX, own ? &join.index : &ifindex, 4);
                ask(&m, got_one, &found);
            }
            if (!found)
                say("the network's beacon is not known to Linux");
        } else if (strstr(b, "reason=WRONG_KEY") && join.state == JOINING) {
            join_failed(XW_WHY_KEY, 15, "wrong password");
        } else if ((strstr(b, "CTRL-EVENT-ASSOC-REJECT") || strstr(b, "CTRL-EVENT-AUTH-REJECT")) && join.state == JOINING) {
            join_failed(XW_WHY_REFUSED, word(b, "status_code="), "the access point refused");
        } else if (strstr(b, "CTRL-EVENT-DISCONNECTED") && join.state == JOINED) {
            uint16_t reason = word(b, "reason=");
            say("the link is over (reason %u)", reason);
            answer(XW_LOST, 0, reason);
            join_stop();
        } else if (strstr(b, "CTRL-EVENT-TERMINATING") && join.state != IDLE) {
            answer(join.state == JOINED ? XW_LOST : XW_FAILED, XW_WHY_LINUX, 0);
            join_stop();
        }
    }
}

static void join_frames(void)
{
    uint8_t b[2048];
    for (int i = 0; i < 256 && join.packets >= 0; i++) {
        struct sockaddr_ll from;
        socklen_t size = sizeof(from);
        ssize_t n = recvfrom(join.packets, b, sizeof(b), MSG_TRUNC, (void *)&from, &size);
        if (n < 0)
            return;
        /* not what macOS sent itself, nor the key handshake, which is wpa_supplicant's */
        if (from.sll_pkttype == PACKET_OUTGOING || n < ETH_HLEN || (b[12] == 0x88 && b[13] == 0x8e))
            continue;
        if (n > ETH_FRAME_LEN) {
            static int said;
            if (!said++)
                say("a frame of %zd bytes: too long for macOS", n);
            continue;
        }
        tell(XW_FRAME, b, n);
    }
}

static void join_send(const uint8_t *frame, size_t size)
{
    if (join.packets < 0 || size < ETH_HLEN || size > ETH_FRAME_LEN || (frame[12] == 0x88 && frame[13] == 0x8e))
        return;
    struct pollfd p = {join.packets, POLLOUT, 0};
    while (send(join.packets, frame, size, MSG_DONTWAIT) < 0 && (errno == EAGAIN || errno == ENOBUFS))
        if (poll(&p, 1, 20) <= 0 || errno == ENOBUFS)
            return;                             /* lost, as on the air: TCP slows down by it */
}

static void got_station(struct nlattr **t, void *arg)
{
    struct xw_signal *s = arg;
    struct nlattr *i[NL80211_STA_INFO_MAX + 1], *r[NL80211_RATE_INFO_MAX + 1];
    if (!t[NL80211_ATTR_STA_INFO])
        return;
    parse(i, NL80211_STA_INFO_MAX, DATA(t[NL80211_ATTR_STA_INFO]), SIZE(t[NL80211_ATTR_STA_INFO]));
    if (i[NL80211_STA_INFO_SIGNAL])
        s->rssi = *(int8_t *)DATA(i[NL80211_STA_INFO_SIGNAL]);
    if (i[NL80211_STA_INFO_BEACON_RX])
        s->beacons = u32(i[NL80211_STA_INFO_BEACON_RX]);
    if (i[NL80211_STA_INFO_TX_BITRATE]) {
        parse(r, NL80211_RATE_INFO_MAX, DATA(i[NL80211_STA_INFO_TX_BITRATE]), SIZE(i[NL80211_STA_INFO_TX_BITRATE]));
        s->rate = u32(r[NL80211_RATE_INFO_BITRATE32]) / 10;
    }
}

static void join_tick(void)
{
    if (join.state == JOINING && now() > join.due) {
        join_failed(XW_WHY_TIMEOUT, 0, "no answer in 25 seconds");
    } else if (join.state == JOINED && now() > join.signal) {
        struct xw_signal s = {.number = join.q.number};
        struct msg m;
        join.signal = now() + 2;
        begin(&m, family, NL80211_CMD_GET_STATION, NLM_F_DUMP);
        put(&m, NL80211_ATTR_IFINDEX, &join.index, 4);
        if (!ask(&m, got_station, &s) && s.rssi)
            tell(XW_SIGNAL, &s, sizeof(s));
    }
}
