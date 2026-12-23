/*
 * xbased native core — the XLink Kai backend (net=kai): system link over the
 * Internet through an XLink Kai engine on the local network (Windows, macOS,
 * Linux, a Raspberry Pi), port 34523.
 *
 * The engine's DDS protocol (XLink Kai's Emulator Integration Protocol page,
 * Dolphin's XLINK_KAI_BBA.cpp), one UDP datagram each:
 *   connect;<id>;xbased;<zeros>          us, until the engine answers
 *   connected;<id>;                      the engine: frames flow
 *   e;e;<Ethernet frame>                 both ways
 *   keepalive;                           the engine, every 30 s: echoed back
 *   disconnect;<id>;                     us, an attempt let go
 *   disconnected;<id>;<reason>;          the engine let that connection go
 *   message;... chat;... directmessage;...   the engine's texts (logged)
 * A datagram that is a bare Ethernet frame is taken too (xemu sends the
 * engine its frames without the protocol). Only the engine's datagrams are
 * read. The engine may be named (kai=HOST): looked up then.
 *
 * The engine takes a connect with an identifier it holds as a new client of
 * that name and lets the earlier one go (disconnected). The same name for
 * every connect looped: asked again after 10 s with nothing from the engine
 * (an arena with nobody else in it), the engine let the first connection go,
 * that disconnected had us ask again, which let the second go, and so on as
 * fast as the two could answer: Halo 2's system link never saw a game, the
 * engine listed xbased connecting every second and the log grew to 140 MB
 * (#642). Each connect has a name of its own now (xbased-<this run's>-<n>):
 * the engine's answers are told apart (the first attempt it takes is ours,
 * however late, any other it takes let go, the others' disconnected not
 * ours), none is sent while connected, and the
 * engine counts as lost only after LOST_MS without a datagram (its
 * keepalives missed): then connected again, the last name let go first.
 */
#include "native/net/net.h"
#include "native/core/nc.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CONNECT_EVERY_MS 2000
#define LOST_MS 75000                   /* two and a half of the engine's keepalives */

static struct {
    int fd;
    struct sockaddr_in engine;
    bool found;                         /* engine: its address known */
    uint32_t run;                       /* this run's part of the names */
    unsigned attempt;                   /* the last connect's number */
    char id[40];                        /* its name: xbased-<run>-<attempt> */
    bool connected;
    uint64_t asked;                     /* the last connect sent (ms, 0: none) */
    uint64_t heard;                     /* the engine's last datagram (ms) */
    unsigned send_logged, name_logged, gone_logged;     /* the logs' counts (a few each) */
} g_kai = { .fd = -1 };

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void send_raw(const void *p, size_t len)
{
    if (!g_kai.found) {
        return;
    }
    if (sendto(g_kai.fd, p, len, 0, (const struct sockaddr *)&g_kai.engine, sizeof(g_kai.engine)) < 0 &&
        nc_net_errno() != EAGAIN) {
        if (g_kai.send_logged++ < 8) {
            nc_log("xbased-native-net", "kai: send: %s", strerror(nc_net_errno()));
        }
    }
}

/* disconnect;<id>; (an attempt of ours the engine may hold) */
static void let_go(const char *id)
{
    char b[64];
    const int n = snprintf(b, sizeof(b), "disconnect;%s;", id);
    send_raw(b, (size_t)n);
}

/* The engine's address: given, or its name looked up (on the network
 * thread, as it connects: a name server can take its time). */
static bool find_engine(void)
{
    const NcNetConfig *c = nc_net_config();
    uint32_t ip = c->kai_ip;
    if (!ip) {
        struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *res = NULL;
        const int e = getaddrinfo(c->kai_host, NULL, &hints, &res);
        if (e || !res) {
            if (g_kai.name_logged++ < 4) {
                nc_log("xbased-native-net", "kai: no address for %s: %s", c->kai_host, gai_strerror(e));
            }
            return false;
        }
        ip = ((const struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr;
        freeaddrinfo(res);
    }
    g_kai.engine = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(c->kai_port), .sin_addr.s_addr = ip };
    g_kai.found = true;
    char a[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &g_kai.engine.sin_addr, a, sizeof(a));
    nc_log("xbased-native-net", "kai: engine at %s:%u, we are xbased-%08x", a, c->kai_port, g_kai.run);
    return true;
}

/* A connect under a new name (the engine's answers to the last ones told
 * apart from its) */
static void ask(void)
{
    g_kai.asked = now_ms();
    if (g_kai.found || find_engine()) {
        snprintf(g_kai.id, sizeof(g_kai.id), "xbased-%08x-%u", g_kai.run, ++g_kai.attempt);
        char b[96];
        const int n = snprintf(b, sizeof(b), "connect;%s;xbased;0000000000000000000000000000000000000000", g_kai.id);
        send_raw(b, (size_t)n);
    }
}

/* The process ending (nc_net_stop): the engine told, not left to find us
 * gone by its keepalives. The app's exit and a game's restart end the
 * process without atexit's handlers, so this went unsent and every run
 * stayed among the engine's connected applications (#642): the last name
 * let go, connected or still asked for (an answer on its way). */
static void kai_stop(void)
{
    if (g_kai.found && g_kai.attempt) {
        char id[sizeof(g_kai.id)];
        memcpy(id, g_kai.id, sizeof(id));          /* (the network thread may be naming the next) */
        id[sizeof(id) - 1] = 0;
        let_go(id);
        nc_log("xbased-native-net", "kai: %s let go", id);
    }
}

static bool kai_init(void)
{
    const NcNetConfig *c = nc_net_config();
    if (!c->kai_host[0]) {
        nc_log("xbased-native-net", "kai: no engine address (kai=HOST)");
        return false;
    }
    g_kai.fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (g_kai.fd < 0) {
        nc_log("xbased-native-net", "kai: socket: %s", strerror(nc_net_errno()));
        return false;
    }
    nc_net_nonblock(g_kai.fd);
    g_kai.run = arc4random();
    /* (an exit that runs them; once for the process, whatever its runs) */
    static bool s_atexit;
    if (!s_atexit) {
        s_atexit = true;
        atexit(nc_net_stop);
    }
    return true;                        /* the first connect from the network thread */
}

static void kai_end(void)
{
    if (g_kai.fd >= 0) {
        nc_net_close(g_kai.fd);
    }
    memset(&g_kai, 0, sizeof(g_kai));
    g_kai.fd = -1;
}

static void kai_input(const uint8_t *frame, size_t len)
{
    uint8_t buf[NC_NET_FRAME_MAX + 4];
    if (len > NC_NET_FRAME_MAX || !g_kai.connected) {
        return;                         /* (not connected: the engine would only answer disconnected) */
    }
    memcpy(buf, "e;e;", 4);
    memcpy(buf + 4, frame, len);
    send_raw(buf, len + 4);
}

static int kai_fill(struct pollfd *fds, int max, int *timeout_ms)
{
    fds[0] = (struct pollfd){ .fd = g_kai.fd, .events = POLLIN };
    *timeout_ms = CONNECT_EVERY_MS;
    return 1;
}

static bool starts(const uint8_t *p, size_t n, const char *s)
{
    const size_t k = strlen(s);
    return n >= k && !memcmp(p, s, k);
}

/* the name in "<word>;<name>;..." ("" when there is none: an older engine's
 * bare word) */
static void field1(const uint8_t *p, size_t n, char *out, size_t on)
{
    size_t i = 0, k = 0;
    while (i < n && p[i] != ';') {
        i++;
    }
    for (i++; i < n && p[i] != ';' && k + 1 < on; i++) {
        out[k++] = (char)p[i];
    }
    out[k] = 0;
}

static void kai_poll(struct pollfd *fds, int n)
{
    const uint64_t now = now_ms();
    if (g_kai.connected && now - g_kai.heard >= LOST_MS) {
        nc_log("xbased-native-net", "kai: nothing from the engine in %u s: connecting again", LOST_MS / 1000);
        let_go(g_kai.id);
        g_kai.connected = false;
        g_kai.asked = 0;
    }
    if (!g_kai.connected && (!g_kai.asked || now - g_kai.asked >= CONNECT_EVERY_MS)) {
        ask();
    }
    if (!(fds[0].revents & POLLIN)) {
        return;
    }
    uint8_t buf[NC_NET_FRAME_MAX + 64];
    for (unsigned i = 0; i < 256; i++) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        const ssize_t r = recvfrom(g_kai.fd, (void *)buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &fl);
        if (r <= 0) {
            break;
        }
        if (from.sin_addr.s_addr != g_kai.engine.sin_addr.s_addr || from.sin_port != g_kai.engine.sin_port) {
            continue;                       /* not the engine's */
        }
        g_kai.heard = now_ms();
        const size_t len = (size_t)r;
        char name[40];
        if (len > 4 && buf[2] == 'e' && buf[3] == ';') {
            if (len - 4 <= NC_NET_FRAME_MAX) {
                nc_net_deliver(buf + 4, len - 4);
            }
        } else if (starts(buf, len, "keepalive")) {
            send_raw(buf, len);
        } else if (starts(buf, len, "connected")) {
            field1(buf, len, name, sizeof(name));
            char mine[24];
            snprintf(mine, sizeof(mine), "xbased-%08x-", g_kai.run);
            if (!g_kai.connected && (!name[0] || !strncmp(name, mine, strlen(mine)))) {
                /* the first attempt the engine takes, the last or an earlier
                 * one answered late (an engine slower than CONNECT_EVERY_MS) */
                if (name[0]) {
                    snprintf(g_kai.id, sizeof(g_kai.id), "%s", name);
                }
                nc_log("xbased-native-net", "kai: connected to the engine as %s", g_kai.id);
                g_kai.connected = true;
            } else if (name[0] && strcmp(name, g_kai.id)) {
                let_go(name);               /* another attempt of ours it took as well */
            }
        } else if (starts(buf, len, "disconnected")) {
            field1(buf, len, name, sizeof(name));
            if (g_kai.connected && (!name[0] || !strcmp(name, g_kai.id))) {
                /* the engine let us go (restarted, or told to): connected
                 * again after CONNECT_EVERY_MS */
                buf[len] = 0;
                if (g_kai.gone_logged++ < 8) {
                    nc_log("xbased-native-net", "kai: the engine let us go (%s)", (const char *)buf);
                }
                g_kai.connected = false;
                g_kai.asked = now_ms();
            }
        } else if (starts(buf, len, "message;") || starts(buf, len, "chat;") || starts(buf, len, "directmessage;")) {
            buf[len] = 0;
            nc_log("xbased-native-net", "kai: %s", (const char *)buf);
        } else if (len >= 14 && len <= NC_NET_FRAME_MAX) {
            nc_net_deliver(buf, len);       /* a bare frame */
        }
    }
}

const NcNetBackend nc_net_kai = {
    .name = "kai",
    .init = kai_init,
    .input = kai_input,
    .fill = kai_fill,
    .poll = kai_poll,
    .stop = kai_stop,
    .end = kai_end,
};
