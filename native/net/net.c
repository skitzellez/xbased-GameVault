/*
 * xbased native core — the network thread and the NIC's frame queues (net.h).
 */
#include <stdio.h>
#include "native/net/net.h"
#include "native/core/devenv.h"
#include "native/core/nc.h"
#include "native/kernel/kernel.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "nc_win_net.h"
#else
#include <sys/eventfd.h>
#endif
#include <time.h>
#include <unistd.h>

#define TX_SLOTS 128
#define RX_SLOTS 256
#define MAX_FDS 256                     /* nat: a socket per connection */

typedef struct Frame {
    uint16_t len;
    uint8_t data[NC_NET_FRAME_MAX];
} Frame;

typedef struct Ring {
    Frame *slot;
    unsigned n, head, tail;             /* head - tail frames queued */
    uint64_t dropped;
} Ring;

static struct {
    NcNetMode mode;
    NcNetConfig cfg;
    const NcNetBackend *be;
    bool running;
    bool quit;                          /* nc_net_run_stop: the network thread ends */
    bool thread_on;                     /* the network thread started (joined at the run's stop) */
    pthread_t thread;
    bool stopped;                       /* nc_net_stop done (once a run) */
    bool cond_made;                     /* rx_cond made by nc_net_start (destroyed at the run's end) */
    pthread_mutex_t lock;               /* both rings */
    pthread_cond_t rx_cond;
    Ring tx, rx;
    int wake_fd;                        /* eventfd: frames to send */
    uint8_t mac[6];                     /* the NIC's station address, 0: none yet */
    uint64_t sent, received;
    uint64_t tx_ms, rx_ms;              /* the last frame sent, received for the NIC's address (nc_net_in_play) */
    char pcap_path[128];                /* pcap=: "" none */
    FILE *pcap;                         /* under lock */
    bool twin;                          /* nc_net_found_twin: the run's */
} g_net = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .wake_fd = -1,
    .cfg = { .lan_port = 3075, .kai_port = 34523 },
};

/* the options' defaults, the run's end puts them back (the next run's come
 * after it, as a new process has them) */
static const NcNetConfig k_cfg_default = { .lan_port = 3075, .kai_port = 34523 };

static bool ring_init(Ring *r, unsigned n)
{
    r->slot = calloc(n, sizeof(Frame));
    r->n = n;
    return r->slot != NULL;
}

static bool ring_put(Ring *r, const uint8_t *frame, size_t len)
{
    if (!r->slot || len > NC_NET_FRAME_MAX || r->head - r->tail >= r->n) {
        r->dropped++;
        return false;
    }
    Frame *f = &r->slot[r->head % r->n];
    f->len = (uint16_t)len;
    memcpy(f->data, frame, len);
    r->head++;
    return true;
}

/* ------------------------------------------------------------- options */

static bool parse_ip(const char *s, uint32_t *ip)
{
    struct in_addr a;
    if (inet_pton(AF_INET, s, &a) != 1) {
        return false;
    }
    *ip = a.s_addr;
    return true;
}

static void parse_peers(const char *v)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", v);
    g_net.cfg.npeers = 0;
    for (char *save = NULL, *t = strtok_r(buf, ",", &save); t && g_net.cfg.npeers < 8;
         t = strtok_r(NULL, ",", &save)) {
        char *colon = strchr(t, ':');
        unsigned port = g_net.cfg.lan_port;
        if (colon) {
            *colon = 0;
            port = (unsigned)atoi(colon + 1);
        }
        uint32_t ip;
        if (parse_ip(t, &ip) && port && port < 65536) {
            g_net.cfg.peer_ip[g_net.cfg.npeers] = ip;
            g_net.cfg.peer_port[g_net.cfg.npeers++] = (uint16_t)port;
        }
    }
}

/* fwd=udp:3074,tcp:3074:3075 (a protocol, this machine's port, the Xbox's: the same if left out): nat's port forwards,
 * as xemu's Port Forwarding, so the players' consoles reach the game (Insignia: UDP 3074); "fwd=" none */
static void parse_fwd(const char *s)
{
    g_net.cfg.nfwd = 0;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", s);
    for (char *t = strtok(buf, ", "); t && g_net.cfg.nfwd < 16; t = strtok(NULL, ", ")) {
        int udp = 1;
        if (!strncmp(t, "udp:", 4) || !strncmp(t, "tcp:", 4)) {
            udp = t[0] == 'u';
            t += 4;
        }
        const int h = atoi(t);
        const char *c = strchr(t, ':');
        const int g = c ? atoi(c + 1) : h;
        if (h > 0 && h < 65536 && g > 0 && g < 65536) {
            const unsigned i = g_net.cfg.nfwd++;
            g_net.cfg.fwd_udp[i] = (uint8_t)udp;
            g_net.cfg.fwd_host[i] = (uint16_t)h;
            g_net.cfg.fwd_guest[i] = (uint16_t)g;
        }
    }
}

bool nc_net_option(const char *arg)
{
    if (!strncmp(arg, "net=", 4)) {
        const char *v = arg + 4;
        g_net.mode = !strcmp(v, "nat") ? NC_NET_NAT : !strcmp(v, "lan") ? NC_NET_LAN
                     : !strcmp(v, "kai") ? NC_NET_KAI : NC_NET_OFF;
    } else if (!strncmp(arg, "dns=", 4)) {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s", arg + 4);
        char *comma = strchr(buf, ',');
        if (comma) {
            *comma = 0;
            parse_ip(comma + 1, &g_net.cfg.dns[1]);
        }
        parse_ip(buf, &g_net.cfg.dns[0]);
    } else if (!strncmp(arg, "lanport=", 8)) {
        const int p = atoi(arg + 8);
        if (p > 0 && p < 65536) {
            g_net.cfg.lan_port = (uint16_t)p;
        }
    } else if (!strncmp(arg, "lanbcast=", 9)) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%s", arg + 9);
        char *slash = strchr(buf, '/');
        if (slash) {
            *slash = 0;
            const int bits = atoi(slash + 1);
            if (bits > 0 && bits <= 32) {
                g_net.cfg.lan_mask = htonl(bits == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> bits));
            }
        }
        parse_ip(buf, &g_net.cfg.lan_bcast);
    } else if (!strncmp(arg, "lanpeers=", 9)) {
        parse_peers(arg + 9);
    } else if (!strncmp(arg, "kai=", 4)) {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s", arg + 4);
        char *colon = strchr(buf, ':');
        if (colon) {
            *colon = 0;
            const int p = atoi(colon + 1);
            g_net.cfg.kai_port = p > 0 && p < 65536 ? (uint16_t)p : g_net.cfg.kai_port;
        }
        snprintf(g_net.cfg.kai_host, sizeof(g_net.cfg.kai_host), "%s", buf);
        g_net.cfg.kai_ip = 0;
        parse_ip(buf, &g_net.cfg.kai_ip);       /* else a name, looked up as it connects */
    } else if (!strncmp(arg, "fwd=", 4)) {
        parse_fwd(arg + 4);
    } else if (!strncmp(arg, "pcap=", 5)) {
        snprintf(g_net.pcap_path, sizeof(g_net.pcap_path), "%s", arg + 5);
    } else {
        return false;
    }
    return true;
}

NcNetMode nc_net_mode(void)
{
    return g_net.mode;
}

const NcNetConfig *nc_net_config(void)
{
    return &g_net.cfg;
}

bool nc_net_link(void)
{
    return __atomic_load_n(&g_net.running, __ATOMIC_ACQUIRE);
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)(ts.tv_nsec / 1000000);
}

/* (the far end's timeouts are seconds: a match drops a console silent for
 * a few, while one in a game sends and hears many frames a second) */
#define IN_PLAY_MS 3000

bool nc_net_in_play(void)
{
    if (!nc_net_link()) {
        return false;
    }
    pthread_mutex_lock(&g_net.lock);
    const uint64_t tx = g_net.tx_ms, rx = g_net.rx_ms;
    pthread_mutex_unlock(&g_net.lock);
    const uint64_t now = now_ms();
    return tx && rx && now - tx < IN_PLAY_MS && now - rx < IN_PLAY_MS;
}

/* ---------------------------------------------------------- the capture */

static void pcap_open(void)
{
    if (!g_net.pcap_path[0]) {
        return;
    }
    g_net.pcap = fopen(g_net.pcap_path, "wb");
    if (!g_net.pcap) {
        nc_log("xbased-native-net", "pcap: %s: %s", g_net.pcap_path, strerror(errno));
        return;
    }
    /* magic, version 2.4, GMT offset, accuracy, snapshot length, Ethernet */
    const uint32_t head[6] = { 0xA1B2C3D4, 0x00040002, 0, 0, 65535, 1 };
    fwrite(head, sizeof(head), 1, g_net.pcap);
    fflush(g_net.pcap);
    nc_log("xbased-native-net", "pcap: frames to %s", g_net.pcap_path);
}

/* A frame to the capture; under lock. */
static void pcap_frame(const uint8_t *frame, size_t len)
{
    if (!g_net.pcap) {
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    const uint32_t rec[4] = { (uint32_t)ts.tv_sec, (uint32_t)(ts.tv_nsec / 1000), (uint32_t)len, (uint32_t)len };
    fwrite(rec, sizeof(rec), 1, g_net.pcap);
    fwrite(frame, len, 1, g_net.pcap);
    fflush(g_net.pcap);
}

/* ---------------------------------------------------------- the queues */

void nc_net_send(const uint8_t *frame, size_t len)
{
    if (!nc_net_link()) {
        return;
    }
    const uint64_t t = now_ms();
    pthread_mutex_lock(&g_net.lock);
    const bool ok = ring_put(&g_net.tx, frame, len);
    g_net.tx_ms = t;
    pthread_mutex_unlock(&g_net.lock);
    if (ok) {
        const uint64_t one = 1;
#ifdef _WIN32
        (void)one;
        nc_eventfd_write(g_net.wake_fd);
#else
        (void)!write(g_net.wake_fd, &one, sizeof(one));
#endif
    }
}

void nc_net_set_mac(const uint8_t mac[6])
{
    pthread_mutex_lock(&g_net.lock);
    memcpy(g_net.mac, mac, 6);
    pthread_mutex_unlock(&g_net.lock);
}

bool nc_net_mac(uint8_t mac[6])
{
    static const uint8_t none[6];
    pthread_mutex_lock(&g_net.lock);
    memcpy(mac, g_net.mac, 6);
    pthread_mutex_unlock(&g_net.lock);
    return memcmp(mac, none, 6) != 0;
}

void nc_net_found_twin(void)
{
    if (__atomic_exchange_n(&g_net.twin, true, __ATOMIC_ACQ_REL)) {
        return;
    }
    char p[330];
    snprintf(p, sizeof(p), "%s/eeprom.renew", nc_io_hdd_root());
    FILE *f = fopen(p, "wb");
    if (f) {
        fclose(f);
    }
    nc_log("xbased-native-net", "a new identity for this console the next time it starts (%s)", f ? "asked" : "can't ask");
}

bool nc_net_twin(void)
{
    return __atomic_load_n(&g_net.twin, __ATOMIC_ACQUIRE);
}

void nc_net_deliver(const uint8_t *frame, size_t len)
{
    const uint64_t t = now_ms();
    pthread_mutex_lock(&g_net.lock);
    pcap_frame(frame, len);
    /* (broadcasts are every console's: other games on the network, a lobby
     * searched; frames to the NIC's own address are a game with it) */
    if (len >= 6 && !(frame[0] & 1) && !memcmp(frame, g_net.mac, 6)) {
        g_net.rx_ms = t;
    }
    if (ring_put(&g_net.rx, frame, len)) {
        g_net.received++;
        pthread_cond_signal(&g_net.rx_cond);
    }
    pthread_mutex_unlock(&g_net.lock);
}

size_t nc_net_peek(void)
{
    pthread_mutex_lock(&g_net.lock);
    const Ring *r = &g_net.rx;
    const size_t len = r->head != r->tail ? r->slot[r->tail % r->n].len : 0;
    pthread_mutex_unlock(&g_net.lock);
    return len;
}

size_t nc_net_recv(uint8_t *buf, size_t cap)
{
    size_t len = 0;
    pthread_mutex_lock(&g_net.lock);
    Ring *r = &g_net.rx;
    if (r->head != r->tail) {
        const Frame *f = &r->slot[r->tail % r->n];
        len = f->len <= cap ? f->len : 0;
        memcpy(buf, f->data, len);
        r->tail++;
    }
    pthread_mutex_unlock(&g_net.lock);
    return len;
}

void nc_net_wait_rx(uint64_t timeout_ns)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += (time_t)(timeout_ns / 1000000000);
    ts.tv_nsec += (long)(timeout_ns % 1000000000);
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&g_net.lock);
    if (g_net.rx.head == g_net.rx.tail) {
        pthread_cond_timedwait(&g_net.rx_cond, &g_net.lock, &ts);
    }
    pthread_mutex_unlock(&g_net.lock);
}

/* ---------------------------------------------------------- the thread */

static void *net_thread(void *arg)
{
    const NcNetBackend *be = g_net.be;
    static Frame f;                     /* (scratch: the one thread's) */
    struct pollfd fds[MAX_FDS];
    time_t last_log = 0;
    while (!__atomic_load_n(&g_net.quit, __ATOMIC_ACQUIRE)) {
        fds[0] = (struct pollfd){ .fd = g_net.wake_fd, .events = POLLIN };
        int timeout = 1000;
        const int n = be->fill(fds + 1, MAX_FDS - 1, &timeout);
        if (nc_net_poll(fds, (nfds_t)(1 + n), timeout) < 0 && nc_net_errno() != EINTR) {
            nc_log("xbased-native-net", "poll: %s", strerror(nc_net_errno()));
            usleep(10000);
            continue;
        }
        if (fds[0].revents & POLLIN) {
#ifdef _WIN32
            nc_eventfd_read(g_net.wake_fd);
#else
            uint64_t v;
            (void)!read(g_net.wake_fd, &v, sizeof(v));
#endif
        }
        for (;;) {                      /* the guest's frames, one at a time */
            pthread_mutex_lock(&g_net.lock);
            Ring *r = &g_net.tx;
            const bool any = r->head != r->tail;
            if (any) {
                f = r->slot[r->tail % r->n];
                r->tail++;
                pcap_frame(f.data, f.len);
            }
            pthread_mutex_unlock(&g_net.lock);
            if (!any) {
                break;
            }
            g_net.sent++;
            be->input(f.data, f.len);
        }
        be->poll(fds + 1, n);
        const time_t now = time(NULL);
        if (now - last_log >= 30) {
            last_log = now;
            nc_log("xbased-native-net", "%s: %llu frames sent, %llu received (dropped: %llu out, %llu in)", be->name,
                   (unsigned long long)g_net.sent, (unsigned long long)g_net.received,
                   (unsigned long long)g_net.tx.dropped, (unsigned long long)g_net.rx.dropped);
        }
    }
    return NULL;
}

void nc_net_stop(void)
{
    if (!__atomic_load_n(&g_net.running, __ATOMIC_ACQUIRE) || !g_net.be->stop ||
        __atomic_exchange_n(&g_net.stopped, true, __ATOMIC_ACQ_REL)) {
        return;
    }
    g_net.be->stop();
}

static void wake(void)
{
#ifdef _WIN32
    nc_eventfd_write(g_net.wake_fd);
#else
    const uint64_t one = 1;
    (void)!write(g_net.wake_fd, &one, sizeof(one));
#endif
}

void nc_net_run_stop(void)
{
    if (g_net.thread_on) {
        __atomic_store_n(&g_net.quit, true, __ATOMIC_RELEASE);
        wake();                         /* out of its poll (a second at most otherwise) */
        pthread_join(g_net.thread, NULL);
        g_net.thread_on = false;
    }
    nc_net_stop();                      /* kai: the engine lets this run's client go */
    __atomic_store_n(&g_net.running, false, __ATOMIC_RELEASE);
    /* the NIC's thread may still wait for a frame (nvnet.c stops it first) */
    pthread_mutex_lock(&g_net.lock);
    if (g_net.cond_made) {
        pthread_cond_broadcast(&g_net.rx_cond);
    }
    pthread_mutex_unlock(&g_net.lock);
}

void nc_net_run_end(void)
{
    if (g_net.be && g_net.be->end) {
        g_net.be->end();                /* its sockets closed, libslirp freed */
    }
    if (g_net.wake_fd >= 0) {
        nc_net_close(g_net.wake_fd);
    }
    if (g_net.pcap) {
        fclose(g_net.pcap);
    }
    free(g_net.tx.slot);
    free(g_net.rx.slot);
    if (g_net.cond_made) {
        pthread_cond_destroy(&g_net.rx_cond);
    }
    g_net.mode = NC_NET_OFF;
    g_net.cfg = k_cfg_default;
    g_net.be = NULL;
    __atomic_store_n(&g_net.running, false, __ATOMIC_RELEASE);
    g_net.quit = false;
    g_net.thread_on = false;
    g_net.stopped = false;
    g_net.cond_made = false;
    memset(&g_net.tx, 0, sizeof(g_net.tx));
    memset(&g_net.rx, 0, sizeof(g_net.rx));
    g_net.wake_fd = -1;
    memset(g_net.mac, 0, sizeof(g_net.mac));
    g_net.sent = g_net.received = 0;
    g_net.tx_ms = g_net.rx_ms = 0;
    g_net.pcap_path[0] = 0;
    g_net.pcap = NULL;
    __atomic_store_n(&g_net.twin, false, __ATOMIC_RELEASE);
}

void nc_net_start(void)
{
    /* nc_net_wait_rx's deadline is CLOCK_MONOTONIC's: the condition's clock too
     * (with CLOCK_REALTIME's it was long past, and the NIC's thread spun) */
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (!g_net.cond_made) {
        pthread_cond_init(&g_net.rx_cond, &attr);
        g_net.cond_made = true;
    }
    pthread_condattr_destroy(&attr);
    /* debug: NC_NET="option option ..." over the front end's */
    const char *env = nc_devenv("NC_NET");
    if (env) {
        char buf[256];
        snprintf(buf, sizeof(buf), "%s", env);
        for (char *save = NULL, *t = strtok_r(buf, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
            nc_net_option(t);
        }
    }
    const NcNetBackend *be = g_net.mode == NC_NET_NAT   ? &nc_net_nat
                             : g_net.mode == NC_NET_LAN ? &nc_net_lan
                             : g_net.mode == NC_NET_KAI ? &nc_net_kai
                                                        : NULL;
    if (!be) {
        nc_log("xbased-native-net", "network off: the NIC has no link");
        return;
    }
#ifdef _WIN32
    g_net.wake_fd = nc_eventfd();
#else
    g_net.wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
#endif
    if (g_net.wake_fd < 0 || !ring_init(&g_net.tx, TX_SLOTS) || !ring_init(&g_net.rx, RX_SLOTS) || !be->init()) {
        nc_log("xbased-native-net", "%s: couldn't start: the NIC has no link", be->name);
        return;
    }
    g_net.be = be;
    pcap_open();
    if (pthread_create(&g_net.thread, NULL, net_thread, NULL) != 0) {
        nc_log("xbased-native-net", "%s: no thread: the NIC has no link", be->name);
        return;
    }
    g_net.thread_on = true;
    __atomic_store_n(&g_net.running, true, __ATOMIC_RELEASE);
    nc_log("xbased-native-net", "%s: started", be->name);
}
