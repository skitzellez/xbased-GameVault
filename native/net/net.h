/*
 * xbased native core — the network behind the emulated NIC (native/dev/nvnet.c).
 *
 * The NIC hands whole Ethernet frames to the network and takes the frames it
 * received; in between, one host thread runs the backend:
 *
 *   off  no network: the link is down (titles see no cable)
 *   nat  a user-mode TCP/IP stack and NAT (libslirp): DHCP, the Internet;
 *        Xbox Live through Insignia, its DNS server given by DHCP
 *   lan  Ethernet frames in UDP datagrams among the consoles on the local
 *        network (system link): broadcast to the subnet, unicast once a MAC
 *        is known; xemu's UDP tunnel carries the same datagrams, and peers
 *        named directly reach consoles on a VPN (ZeroTier, Tailscale)
 *   kai  system link over the Internet through XLink Kai: frames to and from
 *        a Kai engine on the local network (a PC, a Raspberry Pi), the
 *        emulator protocol Dolphin speaks to it
 *
 * The network thread never touches guest memory: frames go through two
 * queues, guest to network (nc_net_send, any thread) and network to guest
 * (nc_net_recv, the NIC's thread).
 */
#ifndef NATIVE_NET_NET_H
#define NATIVE_NET_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Sockets: descriptors on Linux, Winsock SOCKETs on Windows (their own
 * close, errors and non-blocking switch). */
#ifdef _WIN32
/* compat/win (nc_win_net.h, without Winsock's names here: SOCKET is an
 * unsigned long long) */
int nc_sock_close(unsigned long long s);
int nc_sock_nonblock(unsigned long long s);
int nc_sock_errno(void);
int nc_sock_poll(void *fds, unsigned long n, int timeout);
int nc_sock_udp_quiet(unsigned long long s);
#define nc_net_poll(fds, n, timeout) nc_sock_poll(fds, n, timeout)
#define nc_net_udp_quiet(fd) nc_sock_udp_quiet((unsigned long long)(fd))
#define nc_net_errno() nc_sock_errno()
#define nc_net_close(fd) nc_sock_close((unsigned long long)(fd))
#define nc_net_nonblock(fd) nc_sock_nonblock((unsigned long long)(fd))
#else
#include <errno.h>
#include <unistd.h>
#define nc_net_errno() errno
#define nc_net_poll(fds, n, timeout) poll(fds, n, timeout)
#define nc_net_close(fd) close(fd)
#define nc_net_nonblock(fd) ((void)(fd))
#define nc_net_udp_quiet(fd) ((void)(fd))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum NcNetMode { NC_NET_OFF, NC_NET_NAT, NC_NET_LAN, NC_NET_KAI } NcNetMode;

#define NC_NET_FRAME_MAX 1536           /* an Ethernet frame, header included, no FCS */

/* Options (native/core/options.c), before the boot:
 *   net=off|nat|lan|kai
 *   dns=A.B.C.D[,A.B.C.D]   nat: the DNS servers DHCP gives the guest
 *   lanport=N               lan: the UDP port (all consoles the same)
 *   lanbcast=A.B.C.D[/BITS] lan: the local network's broadcast address
 *                           (and its prefix: who is outside it)
 *   lanpeers=IP[:PORT],...  lan: consoles also reached directly (another
 *                           subnet, a tunnel's far end)
 *   kai=HOST[:PORT]         kai: the XLink Kai engine (port 34523)
 *   pcap=PATH               debug: every frame sent and received, to a
 *                           capture file (Wireshark's)
 * True if arg is one of them. */
bool nc_net_option(const char *arg);
NcNetMode nc_net_mode(void);
/* The boot: the backend's thread starts (nothing in mode off). */
void nc_net_start(void);
/* Whether the NIC's link is up (a backend running). */
bool nc_net_link(void);
/* A game over the network going on: the guest sent frames and others came
 * addressed to it in the last seconds (a match, a lobby joined, Xbox Live's
 * session). The far end doesn't wait for this console: the front end
 * doesn't stop it then (the in-game menu, a pause, the window minimized,
 * #642). */
bool nc_net_in_play(void);
/* The process ending (the app's exit and a run started again end it with
 * neither atexit's handlers nor the network thread's last turn): the backend
 * says goodbye to the far end, once. */
void nc_net_stop(void);
/* A run ending in the process (native/dev nc_dev_stop, after the NIC's
 * thread): the network thread ends and is joined, the backend says goodbye
 * (nc_net_stop), the link goes down. nc_net_run_end (nc_dev_end): the
 * backend's sockets closed and its memory freed, the queues too, the options
 * back at their defaults; nc_net_option and nc_net_start then work as in a
 * new process. */
void nc_net_run_stop(void);
void nc_net_run_end(void);

/* The NIC: a frame to send (copied; dropped when the queue is full). */
void nc_net_send(const uint8_t *frame, size_t len);
/* The NIC: the station address the guest gave it (its frames' source).
 * nc_net_mac: it, copied to mac; false while the guest hasn't set one. */
void nc_net_set_mac(const uint8_t mac[6]);
bool nc_net_mac(uint8_t mac[6]);
/* The backend: another console on the network has this one's MAC (its EEPROM
 * copied with the folder or the hard disk). The next boot gives this one an
 * identity of its own (<hdd>/eeprom.renew, kernel/ex.c); nc_net_twin true
 * for the run, for the app's notice. */
void nc_net_found_twin(void);
bool nc_net_twin(void);
/* The NIC's thread: the oldest frame received, copied to buf (cap bytes);
 * its length, 0 when none. nc_net_peek gives the next one's length without
 * taking it (a frame the guest has no buffer for yet stays queued). */
size_t nc_net_recv(uint8_t *buf, size_t cap);
size_t nc_net_peek(void);
/* The NIC's thread waits for a received frame, at most timeout_ns. */
void nc_net_wait_rx(uint64_t timeout_ns);


/* ---- backends (native/net/nat.c, lan.c) ---- */

struct pollfd;
typedef struct NcNetBackend {
    const char *name;
    bool (*init)(void);
    /* a guest frame, on the network thread */
    void (*input)(const uint8_t *frame, size_t len);
    /* the descriptors to poll (up to max) and the longest wait (ms);
     * returns how many */
    int (*fill)(struct pollfd *fds, int max, int *timeout_ms);
    /* after the poll (the same descriptors, their revents) */
    void (*poll)(struct pollfd *fds, int n);
    /* the process ending, on its thread (nc_net_stop; NULL: nothing to say) */
    void (*stop)(void);
    /* the run ended, the network thread gone: its sockets closed, its state
     * as before init (nc_net_run_end) */
    void (*end)(void);
} NcNetBackend;

extern const NcNetBackend nc_net_nat, nc_net_lan, nc_net_kai;

/* A backend, on the network thread: a frame for the guest. */
void nc_net_deliver(const uint8_t *frame, size_t len);

/* Backends' configuration (the options). */
typedef struct NcNetConfig {
    uint32_t dns[2];                    /* network order, 0: none */
    uint16_t lan_port;
    uint32_t lan_bcast;                 /* network order, 0: 255.255.255.255 */
    uint32_t lan_mask;                  /* network order, 0: not known */
    unsigned npeers;
    uint32_t peer_ip[8];                /* network order */
    uint16_t peer_port[8];
    char kai_host[64];                  /* as given, "" none */
    uint32_t kai_ip;                    /* network order, 0: kai_host is a name */
    uint16_t kai_port;
    unsigned nfwd;                      /* nat's port forwards (fwd=), as xemu's Port Forwarding */
    uint8_t fwd_udp[16];                /* 1 UDP, 0 TCP */
    uint16_t fwd_host[16];              /* this machine's port */
    uint16_t fwd_guest[16];             /* the Xbox's */
} NcNetConfig;
const NcNetConfig *nc_net_config(void);

#ifdef __cplusplus
}
#endif

#endif
