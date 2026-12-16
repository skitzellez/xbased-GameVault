/*
 * xbased native core — the NAT backend (net=nat): the Internet through a
 * user-mode TCP/IP stack (libslirp, as xemu's NAT), so the console reaches
 * Xbox Live through Insignia with no host privileges.
 *
 * The console's network is 10.0.2.0/24: the gateway is 10.0.2.2 and DHCP
 * leases from 10.0.2.15. The DNS server DHCP gives is the configured one
 * itself (dns=, Insignia's by default), outside that network: the queries
 * leave as any UDP does, so libslirp never looks for the host's resolver
 * and the console needs no settings. One
 * host socket serves each port the console sends from, whoever it sends to,
 * and takes datagrams from anyone (Xbox Live's peer-to-peer traffic on UDP
 * 3074). The computer's own loopback stays out of reach.
 *
 * Everything runs on the network thread: libslirp's descriptors join its
 * poll (fill/poll), its timers are checked there, and the guest's frames are
 * handed to it there (input).
 */
#include "native/net/net.h"
#include "native/core/nc.h"

#include <libslirp.h>

#include <arpa/inet.h>
#include <poll.h>
#include <string.h>
#include <time.h>

#define INSIGNIA_DNS "46.101.64.175"
#define TIMERS 4

typedef struct Timer {
    bool used, armed;
    int64_t expire_ms;
    SlirpTimerId id;
    void *cb_opaque;
} Timer;

static struct {
    Slirp *slirp;
    Timer timer[TIMERS];
    struct pollfd *fds;                 /* this round's, while fill and poll run */
    int nfds, maxfds;
    uint64_t overflow;                  /* descriptors that didn't fit */
} g_nat;

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* ------------------------------------- Game Vault: XB Online's lookups */

/*
 * A game Game Vault starts on XB Online (xb.live; its link's xnet=xbl, the accounts switched on the hard disk:
 * app/ui/xemu_import.c, xi_gv_xnet) gets XBASED_GVXNETDNS, XB Online's resolver. A DNS question from the Xbox for a
 * name under xboxlive.com is then sent to that resolver, whatever DNS server the Xbox asks (Insignia's, from DHCP),
 * and the answer comes back looking as if that server sent it. Other names are left alone: XB Online's resolver
 * answers only its own service names. (As Game Vault's xemu does, net/slirp.c.)
 */
typedef struct XnetAsk {
    uint16_t port, id;
    uint32_t orig;
    bool used;
} XnetAsk;
static XnetAsk g_xnet_asks[64];
static unsigned g_xnet_next;
static uint32_t g_xnet_dns;             /* network order, 0: off */
char nc_net_xnet_dns[64];               /* set before the network starts (app/win_main.c, gv_xnet) */

static uint16_t xnet_sum16(const uint8_t *p, size_t len, uint32_t sum)
{
    for (size_t i = 0; i + 1 < len; i += 2) {
        sum += (uint32_t)p[i] << 8 | p[i + 1];
    }
    if (len & 1) {
        sum += (uint32_t)p[len - 1] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)sum;
}

/* IPv4 header and UDP checksums again after an address change */
static void xnet_fix_sums(uint8_t *ip, size_t ihl, size_t total)
{
    ip[10] = ip[11] = 0;
    uint16_t s = (uint16_t)~xnet_sum16(ip, ihl, 0);
    ip[10] = (uint8_t)(s >> 8);
    ip[11] = (uint8_t)s;
    uint8_t *udp = ip + ihl;
    size_t ulen = total - ihl;
    udp[6] = udp[7] = 0;
    uint8_t pseudo[12];
    memcpy(pseudo, ip + 12, 8);
    pseudo[8] = 0;
    pseudo[9] = 17;
    pseudo[10] = (uint8_t)(ulen >> 8);
    pseudo[11] = (uint8_t)ulen;
    uint16_t u = (uint16_t)~xnet_sum16(udp, ulen, xnet_sum16(pseudo, sizeof(pseudo), 0));
    if (!u) {
        u = 0xFFFF;
    }
    udp[6] = (uint8_t)(u >> 8);
    udp[7] = (uint8_t)u;
}

/* the first question's name ends in xboxlive.com */
static bool xnet_live_name(const uint8_t *dns, size_t len)
{
    char name[256];
    size_t at = 12, n = 0;
    if (len < 17 || (dns[4] == 0 && dns[5] == 0)) {
        return false;
    }
    while (at < len && dns[at]) {
        size_t l = dns[at++];
        if (l > 63 || at + l > len || n + l + 1 >= sizeof(name)) {
            return false;
        }
        if (n) {
            name[n++] = '.';
        }
        for (size_t i = 0; i < l; i++) {
            char ch = (char)dns[at + i];
            name[n++] = ch >= 'A' && ch <= 'Z' ? (char)(ch + 32) : ch;
        }
        at += l;
    }
    name[n] = 0;
    return n >= 12 && !strcmp(name + n - 12, "xboxlive.com");
}

/* an Ethernet frame's IPv4/UDP parts; false when it is not IPv4 UDP (or a fragment) */
static bool xnet_udp(const uint8_t *buf, size_t size, size_t *ihl, size_t *total)
{
    if (size < 14 + 20 + 8 || buf[12] != 0x08 || buf[13] != 0x00) {
        return false;
    }
    const uint8_t *ip = buf + 14;
    *ihl = (size_t)(ip[0] & 0x0F) * 4;
    *total = (size_t)ip[2] << 8 | ip[3];
    return (ip[0] >> 4) == 4 && ip[9] == 17 && *ihl >= 20 && *total >= *ihl + 8 && 14 + *total <= size &&
           !(ip[6] & 0x3F) && !ip[7];
}

/* from the Xbox: a Live lookup goes to XB Online's resolver; true when frame (a copy) was changed */
static bool xnet_out(uint8_t *frame, size_t size)
{
    size_t ihl, total;
    if (!g_xnet_dns || !xnet_udp(frame, size, &ihl, &total)) {
        return false;
    }
    const uint8_t *udp = frame + 14 + ihl;
    if ((udp[2] << 8 | udp[3]) != 53 || !xnet_live_name(udp + 8, total - ihl - 8)) {
        return false;
    }
    uint32_t orig;
    memcpy(&orig, frame + 14 + 16, 4);
    if (orig == g_xnet_dns) {
        return false;
    }
    XnetAsk *a = &g_xnet_asks[g_xnet_next++ % (sizeof(g_xnet_asks) / sizeof(g_xnet_asks[0]))];
    a->port = (uint16_t)(udp[0] << 8 | udp[1]);
    a->id = (uint16_t)(udp[8] << 8 | udp[9]);
    a->orig = orig;
    a->used = true;
    memcpy(frame + 14 + 16, &g_xnet_dns, 4);
    xnet_fix_sums(frame + 14, ihl, total);
    return true;
}

/* to the Xbox: that resolver's answer looks as if it came from the server the Xbox asked; true when changed */
static bool xnet_in(uint8_t *frame, size_t size)
{
    size_t ihl, total;
    if (!g_xnet_dns || !xnet_udp(frame, size, &ihl, &total)) {
        return false;
    }
    const uint8_t *udp = frame + 14 + ihl;
    uint32_t src;
    memcpy(&src, frame + 14 + 12, 4);
    if ((udp[0] << 8 | udp[1]) != 53 || src != g_xnet_dns || total < ihl + 8 + 12) {
        return false;
    }
    const uint16_t port = (uint16_t)(udp[2] << 8 | udp[3]), id = (uint16_t)(udp[8] << 8 | udp[9]);
    for (size_t i = 0; i < sizeof(g_xnet_asks) / sizeof(g_xnet_asks[0]); i++) {
        XnetAsk *a = &g_xnet_asks[i];
        if (a->used && a->port == port && a->id == id) {
            a->used = false;
            memcpy(frame + 14 + 12, &a->orig, 4);
            xnet_fix_sums(frame + 14, ihl, total);
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------- libslirp's callbacks */

static slirp_ssize_t cb_send_packet(const void *buf, size_t len, void *opaque)
{
    if (g_xnet_dns && len <= 2048) {
        uint8_t copy[2048];
        memcpy(copy, buf, len);
        if (xnet_in(copy, len)) {
            nc_net_deliver(copy, len);
            return (slirp_ssize_t)len;
        }
    }
    nc_net_deliver(buf, len);
    return (slirp_ssize_t)len;
}

static void cb_guest_error(const char *msg, void *opaque)
{
    nc_log("xbased-native-net", "nat: guest error: %s", msg);
}

static int64_t cb_clock_get_ns(void *opaque)
{
    return now_ns();
}

static void *cb_timer_new_opaque(SlirpTimerId id, void *cb_opaque, void *opaque)
{
    for (unsigned i = 0; i < TIMERS; i++) {
        Timer *t = &g_nat.timer[i];
        if (!t->used) {
            *t = (Timer){ .used = true, .id = id, .cb_opaque = cb_opaque };
            return t;
        }
    }
    nc_log("xbased-native-net", "nat: no timer free");
    return NULL;
}

static void cb_timer_free(void *timer, void *opaque)
{
    if (timer) {
        *(Timer *)timer = (Timer){ 0 };
    }
}

static void cb_timer_mod(void *timer, int64_t expire_ms, void *opaque)
{
    if (timer) {
        ((Timer *)timer)->expire_ms = expire_ms;
        ((Timer *)timer)->armed = true;
    }
}

static void cb_poll_fd(int fd, void *opaque)
{
}

static void cb_notify(void *opaque)
{
    /* nothing to wake: libslirp only ever runs on the network thread */
}

static const SlirpCb g_cb = {
    .send_packet = cb_send_packet,
    .guest_error = cb_guest_error,
    .clock_get_ns = cb_clock_get_ns,
    .timer_free = cb_timer_free,
    .timer_mod = cb_timer_mod,
    .register_poll_fd = cb_poll_fd,
    .unregister_poll_fd = cb_poll_fd,
    .notify = cb_notify,
    .timer_new_opaque = cb_timer_new_opaque,
};

/* ------------------------------------------------------------ backend */

static bool nat_init(void)
{
    const NcNetConfig *c = nc_net_config();
    struct in_addr dns = { .s_addr = c->dns[0] };
    if (!dns.s_addr) {
        inet_pton(AF_INET, INSIGNIA_DNS, &dns);
    }
    SlirpConfig cfg = {
        .version = 4,
        .in_enabled = true,
        .vhostname = "xbased",
        .vnameserver = dns,
        .disable_host_loopback = true,
        .disable_dns = true,            /* dns is a real server: no redirect */
    };
    inet_pton(AF_INET, "10.0.2.0", &cfg.vnetwork);
    inet_pton(AF_INET, "255.255.255.0", &cfg.vnetmask);
    inet_pton(AF_INET, "10.0.2.2", &cfg.vhost);
    inet_pton(AF_INET, "10.0.2.15", &cfg.vdhcp_start);
    g_nat.slirp = slirp_new(&cfg, &g_cb, NULL);
    if (!g_nat.slirp) {
        nc_log("xbased-native-net", "nat: libslirp didn't start");
        return false;
    }
    char b[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &dns, b, sizeof(b));
    nc_log("xbased-native-net", "nat: libslirp %s, 10.0.2.0/24, DNS %s", slirp_version_string(), b);
    /* XB Online (Game Vault's link xnet=xbl, its accounts on the disk): Live lookups to its resolver */
    const char *xd = nc_net_xnet_dns;
    struct in_addr xa;
    g_xnet_dns = xd && xd[0] && inet_pton(AF_INET, xd, &xa) == 1 ? xa.s_addr : 0;
    if (g_xnet_dns) {
        nc_log("xbased-native-net", "nat: XB Online, Xbox Live lookups to %s", xd);
    }
    /* the port forwards (fwd=): the other players' packets to this machine's port reach the Xbox's, and stay open
     * (an unforwarded game's port is closed again after a quiet moment: the online game drops) */
    struct in_addr any = { .s_addr = 0 }, guest;
    inet_pton(AF_INET, "10.0.2.15", &guest);
    for (unsigned i = 0; i < c->nfwd; i++) {
        const int r = slirp_add_hostfwd(g_nat.slirp, c->fwd_udp[i], any, c->fwd_host[i], guest, c->fwd_guest[i]);
        nc_log("xbased-native-net", "nat: forward %s %u -> Xbox %u%s", c->fwd_udp[i] ? "UDP" : "TCP", c->fwd_host[i],
               c->fwd_guest[i], r < 0 ? ": FAILED (the port is taken?)" : "");
    }
    return true;
}

static void nat_input(const uint8_t *frame, size_t len)
{
    if (g_xnet_dns && len <= 2048) {
        uint8_t copy[2048];
        memcpy(copy, frame, len);
        if (xnet_out(copy, len)) {
            slirp_input(g_nat.slirp, copy, (int)len);
            return;
        }
    }
    slirp_input(g_nat.slirp, frame, (int)len);
}

static int add_poll(int fd, int events, void *opaque)
{
    if (g_nat.nfds >= g_nat.maxfds) {
        g_nat.overflow++;
        return -1;
    }
    struct pollfd *p = &g_nat.fds[g_nat.nfds];
    p->fd = fd;
#ifdef _WIN32
    /* WSAPoll takes no POLLPRI (Winsock has no urgent data in poll): asked
     * for a TCP connection's, the whole poll failed with WSAEINVAL, and the
     * network stood still from the guest's first TCP connection on (Insignia's
     * Setup Assistant's registration). QEMU leaves it out on Windows too. */
    events &= ~SLIRP_POLL_PRI;
#endif
    p->events = (short)((events & SLIRP_POLL_IN ? POLLIN : 0) | (events & SLIRP_POLL_OUT ? POLLOUT : 0) |
                        (events & SLIRP_POLL_PRI ? POLLPRI : 0));
    p->revents = 0;
    return g_nat.nfds++;
}

static int get_revents(int idx, void *opaque)
{
    if (idx < 0 || idx >= g_nat.nfds) {
        return 0;
    }
    const short r = g_nat.fds[idx].revents;
    return (r & POLLIN ? SLIRP_POLL_IN : 0) | (r & POLLOUT ? SLIRP_POLL_OUT : 0) |
           (r & POLLPRI ? SLIRP_POLL_PRI : 0) | (r & POLLERR ? SLIRP_POLL_ERR : 0) |
           (r & POLLHUP ? SLIRP_POLL_HUP : 0);
}

static int nat_fill(struct pollfd *fds, int max, int *timeout_ms)
{
    g_nat.fds = fds;
    g_nat.maxfds = max;
    g_nat.nfds = 0;
    uint32_t timeout = (uint32_t)*timeout_ms;
    slirp_pollfds_fill(g_nat.slirp, &timeout, add_poll, NULL);
    const int64_t now = now_ns() / 1000000;
    for (unsigned i = 0; i < TIMERS; i++) {
        const Timer *t = &g_nat.timer[i];
        if (t->used && t->armed) {
            const int64_t left = t->expire_ms > now ? t->expire_ms - now : 0;
            timeout = left < timeout ? (uint32_t)left : timeout;
        }
    }
    *timeout_ms = (int)timeout;
    return g_nat.nfds;
}

static void nat_poll(struct pollfd *fds, int n)
{
    g_nat.fds = fds;
    g_nat.nfds = n;
    slirp_pollfds_poll(g_nat.slirp, 0, get_revents, NULL);
    const int64_t now = now_ns() / 1000000;
    for (unsigned i = 0; i < TIMERS; i++) {
        Timer *t = &g_nat.timer[i];
        if (t->used && t->armed && t->expire_ms <= now) {
            t->armed = false;
            slirp_handle_timer(g_nat.slirp, t->id, t->cb_opaque);
        }
    }
    static unsigned s_logged;
    if (g_nat.overflow && s_logged++ < 8) {
        nc_log("xbased-native-net", "nat: %llu descriptors over the poll's %d", (unsigned long long)g_nat.overflow,
               g_nat.maxfds);
    }
    g_nat.overflow = 0;
}

const NcNetBackend nc_net_nat = {
    .name = "nat",
    .init = nat_init,
    .input = nat_input,
    .fill = nat_fill,
    .poll = nat_poll,
};
