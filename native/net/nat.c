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
    unsigned overflow_logged;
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

/* ------------------------------------- the sign-in's steps, for the log */

/*
 * Where an Xbox Live sign-in stops: the names looked up and their answers, the sign-in servers' (Kerberos, UDP 88)
 * message kinds and error codes, the first packet each way on 3074. Never a message's contents (accounts, keys),
 * nor another player's address.
 */
static unsigned g_live_lines;
static bool g_live_3074[2];
static bool g_live_player;          /* the last sign-in asked for was a player's, not the console's */

/* a DER header at p: its contents' start, *len their length (cut at end); NULL when it isn't one */
static const uint8_t *live_der(const uint8_t *p, const uint8_t *end, uint8_t *tag, size_t *len)
{
    if (end - p < 2) {
        return NULL;
    }
    *tag = *p++;
    size_t n = *p++;
    if (n & 0x80) {
        unsigned k = n & 0x7F;
        if (!k || k > 3 || (size_t)(end - p) < k) {
            return NULL;
        }
        for (n = 0; k; k--) {
            n = n << 8 | *p++;
        }
    }
    *len = n < (size_t)(end - p) ? n : (size_t)(end - p);
    return p;
}

/* a KRB-ERROR's error-code ([6] INTEGER), -1: not found */
static int live_krb_error(const uint8_t *p, const uint8_t *end)
{
    uint8_t tag;
    size_t n;
    if (!(p = live_der(p, end, &tag, &n)) || tag != 0x7E || !(p = live_der(p, p + n, &tag, &n)) || tag != 0x30) {
        return -1;
    }
    end = p + n;
    while (p < end && (p = live_der(p, end, &tag, &n))) {
        if (tag == 0xA6) {
            const uint8_t *q = live_der(p, p + n, &tag, &n);
            int v = 0;
            if (!q || tag != 0x02 || !n || n > 3) {
                return -1;
            }
            for (size_t i = 0; i < n; i++) {
                v = v << 8 | q[i];
            }
            return v;
        }
        p += n;
    }
    return -1;
}

/* the contents of field tag among p..end's, NULL when it isn't there */
static const uint8_t *live_field(const uint8_t *p, const uint8_t *end, uint8_t want, size_t *len)
{
    uint8_t tag;
    while (p && p < end && (p = live_der(p, end, &tag, len))) {
        if (tag == want) {
            return p;
        }
        p += *len;
    }
    return NULL;
}

/* a KRB-ERROR's e-data ([12]), the server's own reason: its size and first bytes. The error's names are other fields. */
static void live_krb_reason(const uint8_t *p, const uint8_t *end, char *out, size_t size)
{
    size_t n;
    out[0] = 0;
    if (!(p = live_field(p, end, 0x7E, &n)) || !(p = live_field(p, p + n, 0x30, &n)) ||
        !(p = live_field(p, p + n, 0xAC, &n)) || !(p = live_field(p, p + n, 0x04, &n))) {
        return;
    }
    int at = snprintf(out, size, ", reason (%u bytes)", (unsigned)n);
    for (size_t i = 0; i < n && i < 32 && at > 0 && (size_t)at + 4 < size; i++) {
        at += snprintf(out + at, size - (size_t)at, "%s%02x", i % 4 ? "" : " ", p[i]);
    }
}

/* part 206's plain line, "Xbox Version=... Title=0x... TitleVersion=...": which game and version the server is told of.
 * Printed from "Xbox Version=" on, so never the signature before it. */
static int live_client_version(const uint8_t *v, size_t n, char *out, size_t size)
{
    static const char key[] = "Xbox Version=";
    const size_t kn = sizeof(key) - 1;
    for (size_t i = 0; i + kn <= n; i++) {
        if (!memcmp(v + i, key, kn)) {
            size_t e = i;
            while (e < n && e - i < 96 && v[e] >= 32 && v[e] < 127) {
                e++;
            }
            return snprintf(out, size, " [%.*s]", (int)(e - i), (const char *)v + i);
        }
    }
    return 0;
}

/* an AS request's shape: signing in as the console or as a player (never which), and its pre-authentication parts'
 * kinds and sizes (never what is in them) */
static void live_as_shape(const uint8_t *p, const uint8_t *end, char *out, size_t size)
{
    size_t n, m;
    out[0] = 0;
    if (!(p = live_field(p, end, 0x6A, &n)) || !(p = live_field(p, p + n, 0x30, &n))) {
        return;
    }
    end = p + n;
    int at = 0;
    const uint8_t *q = live_field(p, end, 0xA4, &m);
    if (q && (q = live_field(q, q + m, 0x30, &m)) && (q = live_field(q, q + m, 0xA1, &m)) &&
        (q = live_field(q, q + m, 0x30, &m)) && (q = live_field(q, q + m, 0xA1, &m)) &&
        (q = live_field(q, q + m, 0x30, &m)) && (q = live_field(q, q + m, 0x1B, &m))) {
        at = snprintf(out, size, ", as %s", m > 3 && !memcmp(q, "SN.", 3) ? "the console" : "a player");
    }
    q = live_field(p, end, 0xA3, &m);
    if (!q || !(q = live_field(q, q + m, 0x30, &m))) {
        return;
    }
    const uint8_t *stop = q + m;
    uint8_t tag;
    while (q < stop && (q = live_der(q, stop, &tag, &m)) && at >= 0 && (size_t)at + 24 < size) {
        size_t tn, vn;
        int kind = 0;
        const uint8_t *t = live_field(q, q + m, 0xA1, &tn), *v = live_field(q, q + m, 0xA2, &vn);
        if (t && (t = live_field(t, t + tn, 0x02, &tn))) {
            for (size_t i = 0; i < tn && i < 3; i++) {
                kind = kind << 8 | t[i];
            }
        }
        if (v) {
            v = live_field(v, v + vn, 0x04, &vn);
        }
        at += snprintf(out + at, size - (size_t)at, ", part %d (%u)", kind, v ? (unsigned)vn : 0u);
        if (kind == 206 && v && at >= 0 && (size_t)at < size) {
            at += live_client_version(v, vn, out + at, size - (size_t)at);
        }
        q += m;
    }
}

static void live_dns(const uint8_t *d, size_t len, bool in)
{
    if (len < 17) {
        return;
    }
    char name[256];
    size_t at = 12, n = 0;
    while (at < len && d[at]) {
        const size_t l = d[at++];
        if (l > 63 || at + l > len || n + l + 2 >= sizeof(name)) {
            return;
        }
        if (n) {
            name[n++] = '.';
        }
        for (size_t i = 0; i < l; i++) {
            const uint8_t ch = d[at + i];
            name[n++] = ch > 32 && ch < 127 ? (char)ch : '?';
        }
        at += l;
    }
    name[n] = 0;
    if (!in) {
        nc_log("xbased-native-net", "live: lookup %s", name);
        return;
    }
    char ip[INET_ADDRSTRLEN] = "no address";
    at += 5;
    for (int a = d[6] << 8 | d[7]; a > 0 && at < len; a--) {
        while (at < len && d[at] && (d[at] & 0xC0) != 0xC0) {
            at += (size_t)d[at] + 1;
        }
        at += at < len && d[at] ? 2 : 1;
        if (at + 10 > len) {
            break;
        }
        const size_t rl = (size_t)d[at + 8] << 8 | d[at + 9];
        if (d[at] == 0 && d[at + 1] == 1 && rl == 4 && at + 14 <= len) {
            inet_ntop(AF_INET, d + at + 10, ip, sizeof(ip));
            break;
        }
        at += 10 + rl;
    }
    nc_log("xbased-native-net", "live: answer %s: %s (code %d)", name, ip, d[3] & 15);
}

void nc_core_live_refused(void);    /* core/core.c */

static void live_note(const uint8_t *f, size_t size, bool in)
{
    if (g_live_lines >= 160 || size < 14 + 20 + 8 || f[12] != 0x08 || f[13] != 0x00) {
        return;
    }
    const uint8_t *ip = f + 14, *end = f + size;
    const size_t ihl = (size_t)(ip[0] & 15) * 4;
    if (ip[0] >> 4 != 4 || ihl < 20 || 14 + ihl + 8 > size || (ip[6] & 0x1F) || ip[7]) {
        return;     /* not IPv4, or a later fragment */
    }
    const uint8_t *u = ip + ihl, *p = u + 8;
    if (ip[9] == 1 && in && u[0] == 3) {
        g_live_lines++;
        nc_log("xbased-native-net", "live: a packet refused on the way (ICMP unreachable, code %d)", u[1]);
        return;
    }
    if (ip[9] != 17) {
        return;
    }
    const int port = in ? u[0] << 8 | u[1] : u[2] << 8 | u[3];
    if (port == 53) {
        g_live_lines++;
        live_dns(p, (size_t)(end - p), in);
    } else if (port == 88) {
        char a[INET_ADDRSTRLEN] = "";
        const uint8_t t = p < end ? *p : 0;
        const char *k = t == 0x6A ? "AS request" : t == 0x6B ? "AS reply (accepted)" : t == 0x6C ? "TGS request"
                      : t == 0x6D ? "TGS reply (accepted)" : t == 0x7E ? "ERROR" : "other";
        inet_ntop(AF_INET, ip + (in ? 12 : 16), a, sizeof(a));
        g_live_lines++;
        char more[288] = "";
        if (t == 0x7E) {
            live_krb_reason(p, end, more, sizeof(more));
            const int code = live_krb_error(p, end);
            nc_log("xbased-native-net", "live: sign-in %s %s: ERROR code %d%s", in ? "from" : "to", a, code, more);
            if (in && code == 12 && g_live_player) {   /* KDC_ERR_POLICY, to a player's sign-in */
                nc_core_live_refused();
            }
        } else {
            if (t == 0x6A) {
                live_as_shape(p, end, more, sizeof(more));
                g_live_player = strstr(more, "as a player") != NULL;
            }
            nc_log("xbased-native-net", "live: sign-in %s %s: %s, %d bytes%s", in ? "from" : "to", a, k,
                   (u[4] << 8 | u[5]) - 8, more);
        }
    } else if (port == 3074 && !g_live_3074[in]) {
        g_live_3074[in] = true;
        g_live_lines++;
        nc_log("xbased-native-net", "live: first packet %s on UDP 3074", in ? "received" : "sent");
    }
}

/* ------------------------------------------------- a port forward that keeps the answers away */

/*
 * A forwarded port is this machine's own port of that number, and the game's packets leave from it. Where the
 * answers to it don't come back (the console's system or the home's router has the port), Xbox Live accepts the
 * sign-in and then never answers. The game sends its first packet to a server five times, two seconds apart: after
 * two with nothing back on the port the forward goes, and the rest leave from a port of their own, as with no fwd=.
 * One answer from the server asked, and the forward stays for good.
 */
#define FWD_TRIES 2
static struct {
    unsigned tries;
    uint32_t to;
    bool settled;           /* an answer came, or the forward is gone */
} g_fwd_try[sizeof(((NcNetConfig *)0)->fwd_host) / sizeof(uint16_t)];

/* the UDP ports and the far address (src: the sender's, else the receiver's) of an Ethernet frame's IPv4 packet;
 * false when it is none */
static bool fwd_udp(const uint8_t *f, size_t size, bool src, uint16_t *from, uint16_t *port, uint32_t *far_ip)
{
    size_t ihl, total;
    if (!xnet_udp(f, size, &ihl, &total)) {
        return false;
    }
    const uint8_t *u = f + 14 + ihl;
    *from = (uint16_t)(u[0] << 8 | u[1]);
    *port = (uint16_t)(u[2] << 8 | u[3]);
    memcpy(far_ip, f + 14 + (src ? 12 : 16), 4);
    return true;
}

static void fwd_in(const uint8_t *f, size_t size)
{
    const NcNetConfig *c = nc_net_config();
    uint16_t from, port;
    uint32_t who;
    if (!fwd_udp(f, size, true, &from, &port, &who)) {
        return;
    }
    for (unsigned i = 0; i < c->nfwd; i++) {
        if (c->fwd_udp[i] && c->fwd_guest[i] == port && g_fwd_try[i].tries && g_fwd_try[i].to == who) {
            g_fwd_try[i].settled = true;
        }
    }
}

/* before the packet goes to libslirp (on the network thread, as all of it) */
static void fwd_out(const uint8_t *f, size_t size)
{
    const NcNetConfig *c = nc_net_config();
    uint16_t from, port;
    uint32_t to;
    if ((f[0] & 1) || !fwd_udp(f, size, false, &from, &port, &to) || (ntohl(to) & 0xFFFFFF00u) == 0x0A000200u) {
        return;     /* every console's (a system link search), or the NAT's own */
    }
    for (unsigned i = 0; i < c->nfwd; i++) {
        if (!c->fwd_udp[i] || c->fwd_guest[i] != from || g_fwd_try[i].settled) {
            continue;
        }
        if (g_fwd_try[i].to != to) {
            g_fwd_try[i].to = to;
            g_fwd_try[i].tries = 0;
        }
        if (g_fwd_try[i].tries++ < FWD_TRIES) {
            continue;
        }
        const struct in_addr any = { .s_addr = 0 };
        g_fwd_try[i].settled = true;
        const int r = slirp_remove_hostfwd(g_nat.slirp, 1, any, c->fwd_host[i]);
        nc_log("xbased-native-net", "nat: no answer on the forwarded UDP %u: the forward %s", c->fwd_host[i],
               r < 0 ? "could not be taken out" : "taken out, trying without");
    }
}

/* ------------------------------------------------- libslirp's callbacks */

static slirp_ssize_t cb_send_packet(const void *buf, size_t len, void *opaque)
{
    live_note(buf, len, true);
    fwd_in(buf, len);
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
    memset(g_fwd_try, 0, sizeof(g_fwd_try));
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
    g_live_lines = 0;       /* (a new run's sign-in, for the log) */
    g_live_3074[0] = g_live_3074[1] = g_live_player = false;
    memset(g_xnet_asks, 0, sizeof(g_xnet_asks));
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
    live_note(frame, len, false);
    fwd_out(frame, len);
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
    if (g_nat.overflow && g_nat.overflow_logged++ < 8) {
        nc_log("xbased-native-net", "nat: %llu descriptors over the poll's %d", (unsigned long long)g_nat.overflow,
               g_nat.maxfds);
    }
    g_nat.overflow = 0;
}

/* libslirp's sockets and memory freed (its timers through cb_timer_free) */
static void nat_end(void)
{
    if (g_nat.slirp) {
        slirp_cleanup(g_nat.slirp);
    }
    memset(&g_nat, 0, sizeof(g_nat));
}

const NcNetBackend nc_net_nat = {
    .name = "nat",
    .init = nat_init,
    .input = nat_input,
    .fill = nat_fill,
    .poll = nat_poll,
    .end = nat_end,
};
