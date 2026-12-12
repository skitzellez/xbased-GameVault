/*
 * xbased native core — the LAN backend (net=lan): the console's Ethernet on a
 * UDP socket, one frame a datagram (as xemu's UDP tunnel carries them), so
 * the consoles on a local network form one Ethernet segment (system link).
 *
 * Broadcast and multicast frames (system link's discovery) go to the
 * broadcast address of each of this device's networks (lanbcast= names one
 * instead), to every peer named in the options and to the consoles heard
 * from outside the local network (a VPN's: one console naming the other is
 * enough); a frame to a MAC seen before goes straight to the address it came
 * from, one not seen yet is flooded as a broadcast is. Each network's own
 * address, not 255.255.255.255: that one leaves by a single interface, from
 * whichever of its addresses the system picks, and a console on the network
 * of another can't answer it (a PC sharing its connection has two on one
 * adapter: the other console's replies went to the shared one's address).
 * The named peers get a hello every HELLO_S (a frame of our own type, never
 * delivered) so that they hear of us while the game sends nothing. Frames the
 * console sent itself (its broadcasts come back) are dropped. Every console
 * uses the same port.
 */
#include "native/net/net.h"
#include "native/core/nc.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MACS 64
#define MAC_TTL_S 300
#define HELLO_S 10
#define HELLO_TYPE 0x88B5               /* IEEE 802 local experimental */
#define NETS 8                          /* the networks broadcast to */
#define NETS_S 30                       /* how often they're looked up again */

typedef struct Station {
    uint8_t mac[6];
    struct sockaddr_in at;
    time_t seen;
    bool remote;                        /* outside the local network: flooded to */
} Station;

static struct {
    int fd;
    struct sockaddr_in bcast;           /* lanbcast='s, else 255.255.255.255 */
    struct sockaddr_in net[NETS];       /* each network's broadcast address */
    unsigned nets;
    time_t nets_at;                     /* when they were looked up */
    uint8_t own[6];                     /* the console's MAC (its frames' source) */
    bool own_known;
    Station st[MACS];
    time_t hello;                       /* the last hello sent */
    uint64_t flooded, unicast, dropped_own;
} g_lan = { .fd = -1 };

static bool lan_init(void)
{
    const NcNetConfig *c = nc_net_config();
    g_lan.fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (g_lan.fd < 0) {
        nc_log("xbased-native-net", "lan: socket: %s", strerror(nc_net_errno()));
        return false;
    }
    nc_net_nonblock(g_lan.fd);
    const int one = 1;
    setsockopt(g_lan.fd, SOL_SOCKET, SO_REUSEADDR, (const void *)&one, sizeof(one));
    setsockopt(g_lan.fd, SOL_SOCKET, SO_BROADCAST, (const void *)&one, sizeof(one));
    const int buf = 1 << 20;
    setsockopt(g_lan.fd, SOL_SOCKET, SO_RCVBUF, (const void *)&buf, sizeof(buf));
    struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(c->lan_port), .sin_addr.s_addr = INADDR_ANY };
    if (bind(g_lan.fd, (struct sockaddr *)&me, sizeof(me)) != 0) {
        nc_log("xbased-native-net", "lan: port %u: %s", c->lan_port, strerror(nc_net_errno()));
        nc_net_close(g_lan.fd);
        g_lan.fd = -1;
        return false;
    }
    g_lan.bcast = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(c->lan_port),
                                        .sin_addr.s_addr = c->lan_bcast ? c->lan_bcast : INADDR_BROADCAST };
    char b[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &g_lan.bcast.sin_addr, b, sizeof(b));
    if (c->lan_bcast) {
        nc_log("xbased-native-net", "lan: UDP port %u, broadcast to %s (/%d), %u peers named", c->lan_port, b,
               __builtin_popcount(ntohl(c->lan_mask)), c->npeers);
    } else {
        nc_log("xbased-native-net", "lan: UDP port %u, broadcast to each network's address, %u peers named",
               c->lan_port, c->npeers);
    }
    return true;
}

/* The broadcast address of each IPv4 network this device is on (loopback and
 * point-to-point ones left out), looked up again every NETS_S for a network
 * joined or left; 255.255.255.255 when there's none. */
static void networks(void)
{
    const time_t now = time(NULL);
    if (g_lan.nets && now - g_lan.nets_at < NETS_S) {
        return;
    }
    g_lan.nets_at = now;
    struct sockaddr_in net[NETS];
    unsigned n = 0;
    struct ifaddrs *list;
    if (getifaddrs(&list) == 0) {
        for (const struct ifaddrs *i = list; i && n < NETS; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_netmask) {
                continue;
            }
            const uint32_t a = ntohl(((const struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
            const uint32_t m = ntohl(((const struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr);
            if ((a >> 24) == 127 || !m || ~m < 3) {
                continue;                   /* loopback, no network, /31 or /32 */
            }
            const uint32_t b = htonl(a | ~m);
            bool seen = false;
            for (unsigned k = 0; k < n && !seen; k++) {
                seen = net[k].sin_addr.s_addr == b;
            }
            if (!seen) {
                net[n++] = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = g_lan.bcast.sin_port,
                                                 .sin_addr.s_addr = b };
            }
        }
        freeifaddrs(list);
    }
    if (!n) {
        net[n++] = g_lan.bcast;
    }
    if (n != g_lan.nets || memcmp(net, g_lan.net, n * sizeof(net[0]))) {
        char all[NETS * (INET_ADDRSTRLEN + 2)] = "";
        for (unsigned k = 0; k < n; k++) {
            char a[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &net[k].sin_addr, a, sizeof(a));
            snprintf(all + strlen(all), sizeof(all) - strlen(all), "%s%s", k ? ", " : "", a);
        }
        nc_log("xbased-native-net", "lan: broadcasts to %s", all);
    }
    memcpy(g_lan.net, net, n * sizeof(net[0]));
    g_lan.nets = n;
}

static void send_to(const struct sockaddr_in *to, const uint8_t *frame, size_t len)
{
    if (sendto(g_lan.fd, (const void *)frame, len, 0, (const struct sockaddr *)to, sizeof(*to)) < 0 &&
        nc_net_errno() != EAGAIN) {
        static unsigned s_logged;
        if (s_logged++ < 8) {
            nc_log("xbased-native-net", "lan: send: %s", strerror(nc_net_errno()));
        }
    }
}

static bool named(const struct sockaddr_in *a)
{
    const NcNetConfig *c = nc_net_config();
    for (unsigned i = 0; i < c->npeers; i++) {
        if (c->peer_ip[i] == a->sin_addr.s_addr && htons(c->peer_port[i]) == a->sin_port) {
            return true;
        }
    }
    return false;
}

static void to_peers(const uint8_t *frame, size_t len)
{
    const NcNetConfig *c = nc_net_config();
    for (unsigned i = 0; i < c->npeers; i++) {
        const struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(c->peer_port[i]),
                                        .sin_addr.s_addr = c->peer_ip[i] };
        send_to(&to, frame, len);
    }
}

static void flood(const uint8_t *frame, size_t len)
{
    if (nc_net_config()->lan_bcast) {
        send_to(&g_lan.bcast, frame, len);
    } else {
        networks();
        for (unsigned i = 0; i < g_lan.nets; i++) {
            send_to(&g_lan.net[i], frame, len);
        }
    }
    to_peers(frame, len);
    const time_t now = time(NULL);
    for (unsigned i = 0; i < MACS; i++) {
        const Station *s = &g_lan.st[i];
        if (s->remote && s->seen && now - s->seen < MAC_TTL_S && !named(&s->at)) {
            send_to(&s->at, frame, len);
        }
    }
    g_lan.flooded++;
}

static void hello(void)
{
    uint8_t f[60] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    memcpy(f + 6, g_lan.own, 6);
    f[12] = HELLO_TYPE >> 8;
    f[13] = HELLO_TYPE & 0xff;
    memcpy(f + 14, "xbased hello", 12);
    to_peers(f, sizeof(f));
    g_lan.hello = time(NULL);
}

static bool is_hello(const uint8_t *frame, size_t len)
{
    return len >= 26 && frame[12] == (HELLO_TYPE >> 8) && frame[13] == (HELLO_TYPE & 0xff) &&
           !memcmp(frame + 14, "xbased hello", 12);
}

static Station *station(const uint8_t *mac)
{
    const time_t now = time(NULL);
    for (unsigned i = 0; i < MACS; i++) {
        if (g_lan.st[i].seen && now - g_lan.st[i].seen < MAC_TTL_S && !memcmp(g_lan.st[i].mac, mac, 6)) {
            return &g_lan.st[i];
        }
    }
    return NULL;
}

/* Our MAC: the NIC's station address, else the first frame's source. */
static bool own(const uint8_t *frame)
{
    if (g_lan.own_known) {
        return true;
    }
    if (!nc_net_mac(g_lan.own)) {
        if (!frame) {
            return false;
        }
        memcpy(g_lan.own, frame + 6, 6);
    }
    g_lan.own_known = true;
    nc_log("xbased-native-net", "lan: this console is %02x:%02x:%02x:%02x:%02x:%02x", g_lan.own[0], g_lan.own[1],
           g_lan.own[2], g_lan.own[3], g_lan.own[4], g_lan.own[5]);
    return true;
}

static void lan_input(const uint8_t *frame, size_t len)
{
    if (len < 14) {
        return;
    }
    own(frame);
    const Station *s = (frame[0] & 1) ? NULL : station(frame);
    if (s) {
        send_to(&s->at, frame, len);
        g_lan.unicast++;
    } else {
        flood(frame, len);
    }
}

static void learn(const uint8_t *mac, const struct sockaddr_in *from)
{
    if (mac[0] & 1) {
        return;                         /* not a station's address */
    }
    const NcNetConfig *c = nc_net_config();
    const bool remote = c->lan_mask && (from->sin_addr.s_addr & c->lan_mask) != (c->lan_bcast & c->lan_mask);
    const time_t now = time(NULL);
    Station *free_slot = NULL, *oldest = &g_lan.st[0];
    for (unsigned i = 0; i < MACS; i++) {
        Station *s = &g_lan.st[i];
        if (s->seen && !memcmp(s->mac, mac, 6)) {
            if (s->at.sin_addr.s_addr != from->sin_addr.s_addr || s->at.sin_port != from->sin_port) {
                char a[INET_ADDRSTRLEN];
                inet_ntop(AF_INET, &from->sin_addr, a, sizeof(a));
                nc_log("xbased-native-net", "lan: %02x:%02x:%02x:%02x:%02x:%02x now at %s:%u", mac[0], mac[1], mac[2],
                       mac[3], mac[4], mac[5], a, ntohs(from->sin_port));
            }
            s->at = *from;
            s->seen = now;
            s->remote = remote;
            return;
        }
        if (!s->seen && !free_slot) {
            free_slot = s;
        }
        if (s->seen < oldest->seen) {
            oldest = s;
        }
    }
    Station *s = free_slot ? free_slot : oldest;
    memcpy(s->mac, mac, 6);
    s->at = *from;
    s->seen = now;
    s->remote = remote;
    char a[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &from->sin_addr, a, sizeof(a));
    nc_log("xbased-native-net", "lan: console %02x:%02x:%02x:%02x:%02x:%02x at %s:%u%s", mac[0], mac[1], mac[2], mac[3],
           mac[4], mac[5], a, ntohs(from->sin_port), remote ? " (outside the local network)" : "");
}

static int lan_fill(struct pollfd *fds, int max, int *timeout_ms)
{
    fds[0] = (struct pollfd){ .fd = g_lan.fd, .events = POLLIN };
    return 1;
}

/* Whether a is one of this device's addresses. */
static bool local_address(const struct sockaddr_in *a)
{
    struct ifaddrs *list;
    if (getifaddrs(&list) != 0) {
        return true;                        /* can't tell: say nothing */
    }
    bool mine = false;
    for (const struct ifaddrs *i = list; i && !mine; i = i->ifa_next) {
        mine = i->ifa_addr && i->ifa_addr->sa_family == AF_INET &&
               ((const struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr == a->sin_addr.s_addr;
    }
    freeifaddrs(list);
    return mine;
}

/* A frame with our MAC from another device: a console with this one's
 * EEPROM (a hard disk's copy restored on two), which neither hears. */
static void twin(const struct sockaddr_in *from)
{
    static uint32_t s_self, s_told;     /* our broadcasts' source; the one logged */
    if (from->sin_addr.s_addr == s_self || from->sin_addr.s_addr == s_told) {
        return;
    }
    if (local_address(from)) {
        s_self = from->sin_addr.s_addr;
        return;
    }
    s_told = from->sin_addr.s_addr;
    char a[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &from->sin_addr, a, sizeof(a));
    nc_log("xbased-native-net", "lan: the console at %s has this one's MAC (its EEPROM a copy of this one's): "
           "they can't see each other", a);
}

static void lan_poll(struct pollfd *fds, int n)
{
    if (nc_net_config()->npeers && time(NULL) - g_lan.hello >= HELLO_S && own(NULL)) {
        hello();
    }
    if (!(fds[0].revents & POLLIN)) {
        return;
    }
    uint8_t buf[NC_NET_FRAME_MAX + 64];
    for (unsigned i = 0; i < 256; i++) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        const ssize_t r = recvfrom(g_lan.fd, (void *)buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        if (r < 0) {
            break;
        }
        if (r < 14 || r > NC_NET_FRAME_MAX) {
            continue;                       /* not one of our frames */
        }
        if (g_lan.own_known && !memcmp(buf + 6, g_lan.own, 6)) {
            g_lan.dropped_own++;            /* our own broadcast, back */
            twin(&from);
            continue;
        }
        learn(buf + 6, &from);
        if (!is_hello(buf, (size_t)r)) {
            nc_net_deliver(buf, (size_t)r);
        }
    }
}

const NcNetBackend nc_net_lan = {
    .name = "lan",
    .init = lan_init,
    .input = lan_input,
    .fill = lan_fill,
    .poll = lan_poll,
};
