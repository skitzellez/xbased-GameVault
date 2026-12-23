/*
 * The NAT backend (net/net.c, net/nat.c, libslirp) from the console's side:
 * frames sent and received as the NIC's, checked on every system the app
 * runs on, whose sockets differ.
 *
 *   nettest [HOST]
 *
 * DHCP and ARP, then against servers of its own on this computer's address:
 * UDP (a datagram in one frame, one in three, as Xbox Live's tickets come,
 * and one from a port never sent to), TCP (an echo of 200 KB) and a ping. With
 * HOST, the DNS server given is asked for that name too.
 */
#include "native/net/net.h"

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const uint8_t k_me[6] = { 0x00, 0x50, 0xF2, 0x01, 0x02, 0x03 };
static uint8_t g_gw[6];
static uint32_t g_ip, g_dns, g_host;    /* network order */
static uint8_t f[NC_NET_FRAME_MAX];
static int g_bad;

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static unsigned get16(const uint8_t *p) { return (unsigned)(p[0] << 8 | p[1]); }

static uint32_t sum(uint32_t s, const uint8_t *p, size_t n)
{
    for (; n > 1; p += 2, n -= 2) {
        s += get16(p);
    }
    return n ? s + (uint32_t)(p[0] << 8) : s;
}

static unsigned fold(uint32_t s)
{
    while (s >> 16) {
        s = (s & 0xFFFF) + (s >> 16);
    }
    return ~s & 0xFFFF;
}

static void check(bool ok, const char *what, double ms)
{
    printf("%-5s %-46s %.1f ms\n", ok ? "ok" : "BAD", what, ms);
    fflush(stdout);
    g_bad += !ok;
}

/* an IP datagram, in as many frames as it takes */
static void send_ip(uint32_t dst, int proto, const uint8_t *data, size_t len)
{
    static unsigned id;
    id++;
    for (size_t off = 0; off < len || !off; off += 1480) {
        const size_t n = len - off < 1480 ? len - off : 1480;
        memset(f, 0, 34);
        memcpy(f, g_gw, 6);
        memcpy(f + 6, k_me, 6);
        put16(f + 12, 0x0800);
        f[14] = 0x45;
        put16(f + 16, (unsigned)(20 + n));
        put16(f + 18, id);
        put16(f + 20, (unsigned)(off / 8) | (off + n < len ? 0x2000 : 0));
        f[22] = 64;
        f[23] = (uint8_t)proto;
        memcpy(f + 26, &g_ip, 4);
        memcpy(f + 30, &dst, 4);
        put16(f + 24, fold(sum(0, f + 14, 20)));
        memcpy(f + 34, data + off, n);
        nc_net_send(f, 34 + n < 60 ? 60 : 34 + n);
        if (!len) {
            break;
        }
    }
}

static size_t with_sum(uint8_t *seg, size_t len, uint32_t dst, int proto, int at)
{
    put16(seg + at, 0);
    uint32_t s = sum(0, (const uint8_t *)&g_ip, 4);
    s = sum(s, (const uint8_t *)&dst, 4) + (uint32_t)proto + (uint32_t)len;
    put16(seg + at, fold(sum(s, seg, len)));
    return len;
}

static void send_udp(uint32_t dst, int sport, int dport, const uint8_t *data, size_t len)
{
    static uint8_t seg[8192];
    put16(seg, (unsigned)sport);
    put16(seg + 2, (unsigned)dport);
    put16(seg + 4, (unsigned)(8 + len));
    memcpy(seg + 8, data, len);
    send_ip(dst, 17, seg, with_sum(seg, 8 + len, dst, 17, 6));
}

/* the next IP datagram to us of that protocol, put together; its payload's
 * length (with its own header), -1 at the deadline */
static int recv_ip(int proto, uint8_t *out, size_t cap, uint32_t *src, double until)
{
    size_t total = 0, have = 0;
    while (now() < until) {
        nc_net_wait_rx(20000000);
        const size_t n = nc_net_recv(f, sizeof(f));
        if (n < 34 || get16(f + 12) != 0x0800 || f[23] != proto || memcmp(f, k_me, 6)) {
            continue;
        }
        const unsigned hl = (f[14] & 15) * 4, off = (get16(f + 20) & 0x1FFF) * 8, len = get16(f + 16) - hl;
        if (fold(sum(0, f + 14, hl)) != 0 || off + len > cap) {
            printf("      a bad IP header or length (%u at %u)\n", len, off);
            continue;
        }
        memcpy(out + off, f + 14 + hl, len);
        memcpy(src, f + 26, 4);
        have += len;
        if (!(get16(f + 20) & 0x2000)) {
            total = off + len;
        }
        if (total && have >= total) {
            return (int)total;
        }
    }
    return -1;
}

static int recv_udp(int port, uint8_t *out, size_t cap, uint32_t *src, int *sport, double until)
{
    static uint8_t seg[8192];
    int n;
    while ((n = recv_ip(17, seg, sizeof(seg), src, until)) >= 8) {
        if ((int)get16(seg + 2) == port) {
            const size_t len = (size_t)n - 8;
            memcpy(out, seg + 8, len < cap ? len : cap);
            *sport = (int)get16(seg);
            return (int)len;
        }
    }
    return -1;
}

static bool dhcp(void)
{
    uint8_t d[300], r[1500];
    uint32_t server = 0;
    for (int step = 0; step < 2; step++) {
        memset(d, 0, sizeof(d));
        d[0] = 1; d[1] = 1; d[2] = 6; d[7] = 9;
        memcpy(d + 28, k_me, 6);
        memcpy(d + 236, "\x63\x82\x53\x63\x35\x01", 6);
        d[242] = step ? 3 : 1;
        uint8_t *o = d + 243;
        if (step) {
            *o++ = 50; *o++ = 4; memcpy(o, &g_ip, 4); o += 4;
            *o++ = 54; *o++ = 4; memcpy(o, &server, 4); o += 4;
        }
        *o = 255;
        const uint32_t me = g_ip;
        g_ip = 0;
        memset(g_gw, 0xFF, 6);
        send_udp(0xFFFFFFFFu, 68, 67, d, sizeof(d));
        g_ip = me;
        const double until = now() + 2000;
        bool got = false;
        while (!got && now() < until) {
            nc_net_wait_rx(20000000);
            const size_t n = nc_net_recv(r, sizeof(r));
            if (n < 34 + 8 + 240 || r[23] != 17 || get16(r + 36) != 68) {
                continue;
            }
            memcpy(g_gw, r + 6, 6);
            memcpy(&g_ip, r + 42 + 16, 4);
            memcpy(&server, r + 26, 4);
            for (const uint8_t *p = r + 42 + 240; p < r + n && *p != 255; p += p[1] + 2) {
                if (*p == 6) {
                    memcpy(&g_dns, p + 2, 4);
                }
            }
            got = true;
        }
        if (!got) {
            return false;
        }
    }
    return true;
}

/* ---- the servers on this computer */

static int g_udp, g_tcp;
static struct sockaddr_in g_udp_peer;

static void *udp_echo(void *arg)
{
    char b[8192];
    for (;;) {
        socklen_t l = sizeof(g_udp_peer);
        const int n = (int)recvfrom(g_udp, b, sizeof(b), 0, (struct sockaddr *)&g_udp_peer, &l);
        if (n < 0) {
            return NULL;
        }
        sendto(g_udp, b, (size_t)n, 0, (struct sockaddr *)&g_udp_peer, l);
    }
}

static void *tcp_echo(void *arg)
{
    const int s = (int)accept(g_tcp, NULL, NULL);
    char b[4096];
    int n;
    while (s >= 0 && (n = (int)recv(s, b, sizeof(b), 0)) > 0) {
        for (int k = 0; k < n;) {
            const int w = (int)send(s, b + k, (size_t)(n - k), 0);
            if (w <= 0) {
                return NULL;
            }
            k += w;
        }
    }
    nc_net_close(s);
    return NULL;
}

static int server(int type)
{
    const int s = (int)socket(AF_INET, type, 0);
    struct sockaddr_in a = { .sin_family = AF_INET };
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || (type == SOCK_STREAM && listen(s, 1) != 0)) {
        printf("no server socket\n");
        exit(2);
    }
    return s;
}

static int port_of(int s)
{
    struct sockaddr_in a;
    socklen_t l = sizeof(a);
    getsockname(s, (struct sockaddr *)&a, &l);
    return ntohs(a.sin_port);
}

/* this computer's own address: the one it would go out by */
static uint32_t own_address(void)
{
    const int s = (int)socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53) };
    inet_pton(AF_INET, "192.0.2.1", &a.sin_addr);
    socklen_t l = sizeof(a);
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0 || getsockname(s, (struct sockaddr *)&a, &l) != 0) {
        return 0;
    }
    nc_net_close(s);
    return a.sin_addr.s_addr;
}

/* ---- TCP, the least of it: segments in order, each acknowledged */

static void send_tcp(int dport, uint32_t seq, uint32_t ack, int flags, const uint8_t *data, size_t len)
{
    static uint8_t s[1500];
    memset(s, 0, 20);
    put16(s, 1234);
    put16(s + 2, (unsigned)dport);
    put16(s + 4, seq >> 16); put16(s + 6, seq & 0xFFFF);
    put16(s + 8, ack >> 16); put16(s + 10, ack & 0xFFFF);
    s[12] = 0x50;
    s[13] = (uint8_t)flags;
    put16(s + 14, 16384);
    if (len) {
        memcpy(s + 20, data, len);
    }
    send_ip(g_host, 6, s, with_sum(s, 20 + len, g_host, 6, 16));
}

static bool tcp(int dport, size_t bytes)
{
    static uint8_t r[2048], out[1400];
    uint32_t seq = 1000, ack = 0, src;
    size_t sent = 0, got = 0;
    bool up = false, fin = false, ok = true;
    send_tcp(dport, seq++, 0, 2, NULL, 0);
    double until = now() + 10000;
    while (now() < until) {
        const int n = recv_ip(6, r, sizeof(r), &src, now() + 500);
        if (n < 20) {
            continue;
        }
        const uint32_t s = (uint32_t)get16(r + 4) << 16 | get16(r + 6), a = (uint32_t)get16(r + 8) << 16 | get16(r + 10);
        const int hl = (r[12] >> 4) * 4, len = n - hl;
        if (r[13] & 4) {
            printf("      reset\n");
            return false;
        }
        if (!up) {
            ack = s + 1;
            up = true;
            send_tcp(dport, seq, ack, 16, NULL, 0);
        } else if (s == ack) {
            for (int k = 0; k < len; k++, got++) {
                ok &= r[hl + k] == (uint8_t)(got * 7 + (got >> 8));
            }
            ack += (uint32_t)len + (r[13] & 1);
            if (r[13] & 1) {
                send_tcp(dport, seq, ack, 16, NULL, 0);
                return ok && got == bytes;
            }
            if (len) {
                send_tcp(dport, seq, ack, 16, NULL, 0);
            }
        }
        while (sent < bytes && seq - a < 5600) {
            const size_t k = bytes - sent < sizeof(out) ? bytes - sent : sizeof(out);
            for (size_t i = 0; i < k; i++) {
                out[i] = (uint8_t)((sent + i) * 7 + ((sent + i) >> 8));
            }
            send_tcp(dport, seq, ack, 24, out, k);
            seq += (uint32_t)k;
            sent += k;
        }
        if (got == bytes && !fin) {
            fin = true;
            send_tcp(dport, seq++, ack, 17, NULL, 0);
        }
    }
    printf("      %zu of %zu bytes back\n", got, bytes);
    return false;
}

static void dns(const char *host)
{
    uint8_t q[300] = { 0x12, 0x34, 1, 0, 0, 1 }, r[1500], *p = q + 12;
    for (const char *s = host; *s;) {
        const size_t n = strcspn(s, ".");
        *p++ = (uint8_t)n;
        memcpy(p, s, n);
        p += n;
        s += n + (s[n] == '.');
    }
    *p++ = 0;
    p[1] = 1; p[3] = 1;
    p += 4;
    const double t = now();
    uint32_t src;
    int sport, n = -1;
    for (int k = 0; k < 3 && n < 12; k++) {
        send_udp(g_dns, 3075, 53, q, (size_t)(p - q));
        n = recv_udp(3075, r, sizeof(r), &src, &sport, now() + 2000);
    }
    char what[80];
    if (n > 16 && get16(r + 6)) {
        snprintf(what, sizeof(what), "DNS %.30s: %d.%d.%d.%d", host, r[n - 4], r[n - 3], r[n - 2], r[n - 1]);
    } else {
        snprintf(what, sizeof(what), "DNS %.30s: %s", host, n < 12 ? "no answer" : "no address");
    }
    check(n > 16 && get16(r + 6), what, now() - t);
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    WSADATA wd;
    WSAStartup(0x202, &wd);
#endif
    nc_net_option("net=nat");
    nc_net_start();
    nc_net_set_mac(k_me);
    double t = now();
    const bool up = dhcp();
    char a[32] = "", b[32] = "", what[96];
    inet_ntop(AF_INET, &g_ip, a, sizeof(a));
    inet_ntop(AF_INET, &g_dns, b, sizeof(b));
    snprintf(what, sizeof(what), "DHCP: %s, DNS %s", a, b);
    check(up, what, now() - t);
    if (!up) {
        return 1;
    }
    g_host = own_address();
    inet_ntop(AF_INET, &g_host, a, sizeof(a));
    printf("this computer: %s\n", a);
    g_udp = server(SOCK_DGRAM);
    g_tcp = server(SOCK_STREAM);
    pthread_t th;
    pthread_create(&th, NULL, udp_echo, NULL);
    pthread_create(&th, NULL, tcp_echo, NULL);

    static uint8_t d[4096], r[8192];
    for (size_t i = 0; i < sizeof(d); i++) {
        d[i] = (uint8_t)(i * 13 + (i >> 8));
    }
    uint32_t src;
    int sport, n;
    static const int k_len[] = { 64, 1400, 2900, 4000 };
    for (int i = 0; i < 4; i++) {
        double worst = 0;
        bool ok = true;
        for (int k = 0; k < 20; k++) {
            t = now();
            send_udp(g_host, 3074, port_of(g_udp), d, (size_t)k_len[i]);
            n = recv_udp(3074, r, sizeof(r), &src, &sport, t + 1500);
            ok &= n == k_len[i] && src == g_host && sport == port_of(g_udp) && !memcmp(r, d, (size_t)n);
            worst = now() - t > worst ? now() - t : worst;
        }
        snprintf(what, sizeof(what), "UDP %d bytes there and back, 20 times: worst", k_len[i]);
        check(ok, what, worst);
    }
    /* the same port to the console from someone it never spoke to */
    const int other = server(SOCK_DGRAM);
    t = now();
    sendto(other, (const char *)d, 100, 0, (struct sockaddr *)&g_udp_peer, sizeof(g_udp_peer));
    n = recv_udp(3074, r, sizeof(r), &src, &sport, t + 1500);
    check(n == 100 && sport == port_of(other), "UDP from another port", now() - t);

    t = now();
    const bool tok = tcp(port_of(g_tcp), 200000);
    check(tok, "TCP, 200000 bytes echoed", now() - t);

    uint8_t e[64] = { 8, 0, 0, 0, 0x55, 0xAA, 0, 1 };
    for (int i = 8; i < 64; i++) {
        e[i] = (uint8_t)i;
    }
    put16(e + 2, fold(sum(0, e, 64)));
    t = now();
    send_ip(g_host, 1, e, sizeof(e));
    n = recv_ip(1, r, sizeof(r), &src, t + 2000);
    snprintf(what, sizeof(what), "ping: %d bytes back, type %d id %04x", n, n > 0 ? r[0] : -1, n > 8 ? get16(r + 4) : 0);
    check(n == 64 && r[0] == 0 && !memcmp(r + 4, e + 4, 60), what, now() - t);

    t = now();
    nc_net_wait_rx(200000000);          /* (nothing comes: it sleeps its time) */
    check(now() - t > 150 && now() - t < 400, "the wait for a frame", now() - t);

    for (int i = 1; i < argc; i++) {
        dns(argv[i]);
    }
    printf(g_bad ? "%d BAD\n" : "all right\n", g_bad);
    return g_bad != 0;
}
