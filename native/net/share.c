/*
 * xbased native core — network folders (share.h), over libsmb2.
 *
 * A computer (Server) has its folders (Share), and each folder up to CONNS
 * connections, each a thread's at a time: a game being read, the library's
 * scan and the file browser don't wait on one another. A file (File) keeps
 * to the connection it was opened on; that one lost (Wi-Fi gone for a
 * moment, the computer asleep), it is made again and the file opened again
 * on it, for up to AGAIN_MS before the read fails.
 *
 * What a file's reads bring is kept in a few blocks of its own, larger while
 * it is read in a row: a disc image's small reads are a trip to the server
 * each otherwise. A folder's listing brings each entry's kind, size and
 * time: kept a few seconds, it answers for the looks at its files that
 * follow.
 */
#ifdef NC_HAVE_SMB

#define NC_SHARE_OWN    /* the system's functions by their names here */
#include "native/net/share.h"
#include "native/core/nc.h"
#include "native/core/xdvdfs.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>

#include <smb2/smb2.h>
#include <smb2/libsmb2.h>
#include <smb2/smb2-errors.h>

#define CONNS 4                 /* a folder's connections, at most */
#define FDS 4096                /* descriptors looked up (a higher one isn't given) */
#define BLOCKS 6                /* a file's blocks */
#define BLOCK_ROW (512u << 10)  /* read in a row */
#define BLOCK_LONE (64u << 10)  /* here and there */
#define CONNECT_MS 3000         /* to reach the computer */
#define ANSWER_MS 20000         /* an answer: a disk of its asleep takes seconds */
#define AGAIN_MS 20000          /* a file's connection lost: how long it is tried again */
#define OVER_MS 100             /* the run over (nc_disc_over): what its threads wait for from then on */
#define AWAY_MS 5000            /* a computer that didn't answer isn't asked again for this long */
#define LIST_MS 3000            /* a listing given again for */
#define LOOK_MS 10000           /* a listing answering for its files for */
#define LISTS 16                /* listings kept */

typedef struct Server {
    struct Server *next;
    char name[128];
    char ip[64];                /* its address, "" not looked up (or no answer from it) */
    char user[128], pass[128];
    unsigned login;             /* counts nc_share_login's: a connection of an earlier one is made again */
    uint64_t away;              /* no answer: not asked again until then */
} Server;

typedef struct Conn {
    pthread_mutex_t mu;         /* a thread's while it uses it */
    struct smb2_context *c;     /* NULL: not connected */
    unsigned gen;               /* counts its connections: a file opened on an earlier one isn't open */
    unsigned login;
    struct smb2fh *done[32];    /* files closed while another thread had it (g_mu) */
    unsigned done_gen[32], ndone;
} Conn;

typedef struct Share {
    struct Share *next;
    Server *sv;
    char name[128];
    NcShareState state;
    bool tried;                 /* state says how it went */
    Conn conn[CONNS];
} Share;

typedef struct Block {
    uint8_t *p;                 /* BLOCK_ROW bytes (NULL: not used yet) */
    uint64_t off;
    uint32_t len;
    unsigned used;              /* the file's count when last read from */
} Block;

typedef struct File {
    Share *s;
    char *path;                 /* in the share */
    unsigned refs;              /* its descriptors, and the calls using it (g_mu) */
    pthread_mutex_t mu;         /* what follows; taken before its connection's */
    Conn *cn;
    struct smb2fh *fh;          /* open on cn's connection number gen */
    unsigned gen;
    uint64_t size, mtime;
    uint64_t row;               /* where the last bytes asked of the server ended */
    unsigned count;
    Block b[BLOCKS];
} File;

typedef struct Ent {
    char *name;
    uint64_t size, mtime;       /* mtime: ns since 1970 */
    bool dir;
} Ent;

typedef struct List {
    struct List *next;          /* the newest first (g_mu) */
    Share *s;
    char *path;
    Ent *e;
    unsigned n, refs;
    uint64_t at;
} List;

struct NcShareDir {
    DIR *d;                     /* the system's, or */
    List *l;
    unsigned at;
    struct dirent de;
};

/* a request's answer */
typedef struct Wait {
    bool done;
    int status;
    void *data;
} Wait;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;   /* the lists and counts; held for moments, taken last */
static Server *g_servers;
static Share *g_shares;
static List *g_lists;
static File *g_fd[FDS];         /* the shares' files by descriptor (atomic) */
static char g_logins[1200];     /* the logins' file */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void rest_ms(int ms)
{
    const struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------ paths */

bool nc_share_path(const char *path)
{
    return path && !strncasecmp(path, NC_SHARE_SCHEME, sizeof(NC_SHARE_SCHEME) - 1);
}

/* the path's computer, folder and what follows (no separator at its ends,
 * "" the folder itself); false without the first two */
static bool split(const char *path, char *server, size_t ns, char *share, size_t nh, char *rest, size_t nr)
{
    if (!nc_share_path(path)) {
        return false;
    }
    const char *p = path + sizeof(NC_SHARE_SCHEME) - 1;
    char *const out[2] = {server, share};
    const size_t cap[2] = {ns, nh};
    for (int i = 0; i < 2; i++) {
        p += strspn(p, "/\\");
        const size_t n = strcspn(p, "/\\");
        if (!n || n >= cap[i]) {
            return false;
        }
        memcpy(out[i], p, n);
        out[i][n] = 0;
        p += n;
    }
    size_t at = 0;
    while (*(p += strspn(p, "/\\"))) {
        const size_t n = strcspn(p, "/\\");
        if (at + n + 2 > nr) {
            return false;
        }
        if (at) {
            rest[at++] = '/';
        }
        memcpy(rest + at, p, n);
        at += n;
        p += n;
    }
    rest[at] = 0;
    return true;
}

bool nc_share_tidy(const char *typed, char *out, size_t cap)
{
    char server[128], share[128], rest[1024], p[1300];
    typed += strspn(typed, " \t");
    const char *at = nc_share_path(typed) ? typed + sizeof(NC_SHARE_SCHEME) - 1 : typed;
    snprintf(p, sizeof(p), NC_SHARE_SCHEME "%s", at + strspn(at, "/\\"));
    for (size_t n = strlen(p); n && isspace((unsigned char)p[n - 1]); n--) {
        p[n - 1] = 0;
    }
    if (!split(p, server, sizeof(server), share, sizeof(share), rest, sizeof(rest))) {
        return false;
    }
    return (size_t)snprintf(out, cap, NC_SHARE_SCHEME "%s/%s%s%s", server, share, rest[0] ? "/" : "", rest) < cap;
}

bool nc_share_server(const char *path, char *out, size_t cap)
{
    char share[128], rest[1024];
    return split(path, out, cap, share, sizeof(share), rest, sizeof(rest));
}

/* ------------------------------------------------------------ a computer's address */

/* The computers of a home network answer to their names themselves, no name
 * server knowing them: Windows and Samba by NetBIOS, LLMNR and mDNS, a Mac
 * and a NAS by mDNS. All three asked at once, on each network this device is
 * on, the first answer taken. */

/* a name as DNS writes it (its parts' lengths before them) */
static size_t dns_name(uint8_t *p, const char *name)
{
    size_t at = 0;
    while (*name) {
        const size_t n = strcspn(name, ".");
        if (!n || n > 63) {
            return 0;
        }
        p[at++] = (uint8_t)n;
        memcpy(p + at, name, n);
        at += n;
        name += n + (name[n] == '.');
    }
    p[at++] = 0;
    return at;
}

/* past a name at at (a pointer ends it); 0: outside */
static size_t dns_skip(const uint8_t *p, size_t len, size_t at)
{
    while (at < len) {
        if (!p[at]) {
            return at + 1;
        }
        if (p[at] >= 0xC0) {
            return at + 2 <= len ? at + 2 : 0;
        }
        at += (size_t)p[at] + 1;
    }
    return 0;
}

/* an answer's address: DNS's record A (1), NetBIOS's NB (0x20: one or more,
 * two bytes of flags before each). Of several (a computer on more than one
 * network), the one it answered from. */
static bool dns_answer(const uint8_t *p, size_t len, uint16_t id, const struct in_addr *from, char *ip, size_t cap)
{
    const uint8_t *found = NULL;
    if (len < 12 || (p[0] << 8 | p[1]) != id || !(p[2] & 0x80)) {
        return false;
    }
    size_t at = 12;
    for (int q = p[4] << 8 | p[5]; q > 0; q--) {
        at = dns_skip(p, len, at);
        if (!at) {
            return false;
        }
        at += 4;
    }
    for (int a = p[6] << 8 | p[7]; a > 0; a--) {
        at = at < len ? dns_skip(p, len, at) : 0;
        if (!at || at + 10 > len) {
            break;
        }
        const int type = p[at] << 8 | p[at + 1];
        const size_t n = (size_t)(p[at + 8] << 8 | p[at + 9]), skip = type == 0x20 ? 2 : 0;
        at += 10;
        if (at + n > len) {
            break;
        }
        for (size_t k = 0; (type == 1 || type == 0x20) && k + skip + 4 <= n; k += skip + 4) {
            const uint8_t *x = p + at + k + skip;
            found = !found || !memcmp(x, from, 4) ? x : found;
        }
        at += n;
    }
    return found && inet_ntop(AF_INET, found, ip, (socklen_t)cap);
}

static bool lan_name(const char *name, char *ip, size_t cap)
{
    char host[64], local[72];
    const size_t n = strlen(name), l = n > 6 && !strcasecmp(name + n - 6, ".local") ? n - 6 : n;
    if (l >= sizeof(host)) {
        return false;
    }
    snprintf(host, sizeof(host), "%.*s", (int)l, name);
    snprintf(local, sizeof(local), "%s.local", host);
    const uint16_t id = (uint16_t)(now_ms() | 1);
    /* [0] NetBIOS (names of up to 15), [1] LLMNR, [2] mDNS */
    uint8_t ask[3][160];
    size_t len[3] = {0, 0, 0};
    for (int k = 0; k < 3; k++) {
        uint8_t *p = ask[k];
        memset(p, 0, 12);
        p[0] = (uint8_t)(id >> 8), p[1] = (uint8_t)id, p[5] = 1;
        size_t at = 12;
        if (k == 0) {
            if (l > 15) {
                continue;
            }
            p[2] = 1, p[3] = 0x10;      /* a broadcast, recursion wanted */
            p[at++] = 32;
            for (size_t i = 0; i < 16; i++) {
                /* (the sixteenth: a file server's name) */
                const uint8_t c = i == 15 || i >= l ? 0x20 : (uint8_t)toupper((unsigned char)host[i]);
                p[at++] = (uint8_t)('A' + (c >> 4)), p[at++] = (uint8_t)('A' + (c & 15));
            }
            p[at++] = 0;
        } else {
            const size_t d = dns_name(p + at, k == 1 ? host : local);
            if (!d) {
                continue;
            }
            at += d;
        }
        p[at++] = 0, p[at++] = k ? 1 : 0x20, p[at++] = 0, p[at++] = 1;
        len[k] = at;
    }
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return false;
    }
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    const uint64_t t0 = now_ms();
    bool found = false;
    for (int sent = 0; !found && now_ms() - t0 < 1200;) {
        if (now_ms() - t0 >= (uint64_t)sent * 300 && sent < 3) {
            sent++;
            struct ifaddrs *list = NULL;
            if (getifaddrs(&list)) {
                list = NULL;
            }
            for (const struct ifaddrs *i = list; i; i = i->ifa_next) {
                if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_netmask || !(i->ifa_flags & IFF_UP) ||
                    (i->ifa_flags & IFF_LOOPBACK)) {
                    continue;
                }
                const struct in_addr a = ((const struct sockaddr_in *)i->ifa_addr)->sin_addr;
                const uint32_t m = ((const struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr;
                setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &a, sizeof(a));
                struct sockaddr_in to[3] = {
                    {.sin_family = AF_INET, .sin_port = htons(137), .sin_addr.s_addr = a.s_addr | ~m},
                    {.sin_family = AF_INET, .sin_port = htons(5355), .sin_addr.s_addr = htonl(0xE00000FCu)},
                    {.sin_family = AF_INET, .sin_port = htons(5353), .sin_addr.s_addr = htonl(0xE00000FBu)}};
                for (int k = 0; k < 3; k++) {
                    if (len[k]) {
                        (void)!sendto(fd, ask[k], len[k], 0, (const struct sockaddr *)&to[k], sizeof(to[k]));
                    }
                }
            }
            if (list) {
                freeifaddrs(list);
            }
        }
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 50) > 0) {
            uint8_t b[1500];
            struct sockaddr_in from = {0};
            socklen_t fl = sizeof(from);
            const ssize_t r = recvfrom(fd, b, sizeof(b), 0, (struct sockaddr *)&from, &fl);
            found = r > 0 && dns_answer(b, (size_t)r, id, &from.sin_addr, ip, cap);
        }
    }
    close(fd);
    return found;
}

/* name's address: itself when it is one, as the network's own computers say,
 * or the name server's */
static bool address_of(const char *name, char *ip, size_t cap)
{
    struct in_addr a;
    struct in6_addr a6;
    if (inet_pton(AF_INET, name, &a) == 1 || inet_pton(AF_INET6, name, &a6) == 1) {
        snprintf(ip, cap, "%s", name);
        return true;
    }
    const size_t n = strlen(name);
    if ((!strchr(name, '.') || (n > 6 && !strcasecmp(name + n - 6, ".local"))) && lan_name(name, ip, cap)) {
        return true;
    }
    struct addrinfo hint = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *r = NULL;
    const bool ok = !getaddrinfo(name, NULL, &hint, &r) && r &&
                    !getnameinfo(r->ai_addr, r->ai_addrlen, ip, (socklen_t)cap, NULL, 0, NI_NUMERICHOST);
    if (r) {
        freeaddrinfo(r);
    }
    return ok;
}

/* ------------------------------------------------------------ connections */

static Server *server_of(const char *name)     /* g_mu held */
{
    for (Server *v = g_servers; v; v = v->next) {
        if (!strcasecmp(v->name, name)) {
            return v;
        }
    }
    if (!g_servers) {
        signal(SIGPIPE, SIG_IGN);   /* (a connection the computer cut: an error to its next message, not the program's end) */
    }
    Server *v = calloc(1, sizeof(*v));
    if (v) {
        snprintf(v->name, sizeof(v->name), "%s", name);
        v->next = g_servers;
        g_servers = v;
    }
    return v;
}

/* the share a path is in, and the rest of it; NULL: no such path (errno) */
static Share *share_of(const char *path, char *rest, size_t cap)
{
    char server[128], name[128];
    if (!split(path, server, sizeof(server), name, sizeof(name), rest, cap)) {
        errno = ENOENT;
        return NULL;
    }
    pthread_mutex_lock(&g_mu);
    Share *s = g_shares;
    while (s && (strcasecmp(s->name, name) || strcasecmp(s->sv->name, server))) {
        s = s->next;
    }
    Server *v = s ? s->sv : server_of(server);
    if (!s && v && (s = calloc(1, sizeof(*s)))) {
        s->sv = v;
        snprintf(s->name, sizeof(s->name), "%s", name);
        for (int i = 0; i < CONNS; i++) {
            pthread_mutex_init(&s->conn[i].mu, NULL);
        }
        s->next = g_shares;
        g_shares = s;
    }
    pthread_mutex_unlock(&g_mu);
    if (!s) {
        errno = ENOMEM;
    }
    return s;
}

static void on_answer(struct smb2_context *c, int status, void *data, void *ud)
{
    (void)c;
    Wait *w = ud;
    w->done = true;
    w->status = status;
    w->data = data;
}

static void on_closed(struct smb2_context *c, int status, void *data, void *ud)
{
    (void)c, (void)status, (void)data, (void)ud;
}

/* cn's connection gone, with the files open on it (and what was asked and
 * not answered: its Wait must still be there) */
static void conn_drop(Conn *cn)
{
    if (cn->c) {
        smb2_destroy_context(cn->c);
        cn->c = NULL;
    }
}

/* The answer to what was just asked on cn (r: 0 it was), its status; none in
 * ms, or the connection lost: -EIO, and cn has none any more. (With the run
 * over, an answer on its way has OVER_MS: the connection is kept for it.) */
static int answer(Conn *cn, int r, Wait *w, int ms)
{
    const uint64_t t0 = now_ms();
    while (!r && !w->done) {
        const uint64_t t = now_ms() - t0;
        if (t >= (uint64_t)ms || (t >= OVER_MS && nc_disc_over())) {
            r = -EIO;
            break;
        }
        struct pollfd p = {smb2_get_fd(cn->c), (short)smb2_which_events(cn->c), 0};
        const int k = poll(&p, 1, OVER_MS / 2);
        if ((k < 0 && errno != EINTR) || (k > 0 && smb2_service(cn->c, p.revents) < 0 && !w->done)) {
            r = -EIO;
        }
    }
    if (r) {
        conn_drop(cn);
        return -EIO;
    }
    return w->status;
}

/* why the server said no, by its code */
static NcShareState refusal(uint32_t code)
{
    switch (code) {
    case SMB2_STATUS_ACCESS_DENIED:
    case SMB2_STATUS_NETWORK_ACCESS_DENIED:
    case SMB2_STATUS_LOGON_FAILURE:
    case SMB2_STATUS_NO_SUCH_USER:
    case SMB2_STATUS_WRONG_PASSWORD:
    case SMB2_STATUS_ACCOUNT_RESTRICTION:
    case SMB2_STATUS_ACCOUNT_DISABLED:
    case SMB2_STATUS_ACCOUNT_LOCKED_OUT:
    case SMB2_STATUS_PASSWORD_EXPIRED:
    case SMB2_STATUS_INVALID_LOGON_HOURS:
    case SMB2_STATUS_INVALID_LOGON_TYPE:
    case SMB2_STATUS_LOGON_NOT_GRANTED:
    case SMB2_STATUS_LOGON_TYPE_NOT_GRANTED:
        return NC_SHARE_LOGIN;
    case SMB2_STATUS_BAD_NETWORK_NAME:
        return NC_SHARE_NONE;
    default:
        return NC_SHARE_AWAY;
    }
}

/* how it went with s; whether that is news */
static bool state_set(Share *s, NcShareState st)
{
    pthread_mutex_lock(&g_mu);
    const bool news = s->state != st || !s->tried;
    s->state = st;
    s->tried = true;
    pthread_mutex_unlock(&g_mu);
    return news;
}

/* s's folder on cn (held), connected if it isn't: 0, or -errno */
static int conn_up(Share *s, Conn *cn)
{
    Server *v = s->sv;
    char ip[64], user[128], pass[128];
    pthread_mutex_lock(&g_mu);
    const unsigned login = v->login;
    const bool away = !cn->c && now_ms() < v->away, guest = !v->user[0];
    snprintf(ip, sizeof(ip), "%s", v->ip);
    snprintf(user, sizeof(user), "%s", guest ? "guest" : v->user);
    snprintf(pass, sizeof(pass), "%s", v->pass);
    pthread_mutex_unlock(&g_mu);
    if (cn->c && cn->login == login) {
        return 0;
    }
    conn_drop(cn);
    if (nc_disc_over()) {
        return -EHOSTUNREACH;
    }
    if (away) {
        state_set(s, NC_SHARE_AWAY);
        return -EHOSTUNREACH;
    }
    char *name = strchr(user, '\\');           /* DOMAIN\user */
    if (name) {
        *name++ = 0;
    }
    NcShareState st = NC_SHARE_AWAY;
    char why[256] = "no computer of that name answers";
    for (bool known = ip[0] != 0;; known = false) {
        if (!known && !address_of(v->name, ip, sizeof(ip))) {
            break;
        }
        cn->c = smb2_init_context();
        if (!cn->c) {
            return -ENOMEM;
        }
        smb2_set_security_mode(cn->c, SMB2_NEGOTIATE_SIGNING_ENABLED);
        smb2_set_authentication(cn->c, SMB2_SEC_NTLMSSP);
        if (name) {
            smb2_set_domain(cn->c, user);
        }
        smb2_set_password(cn->c, pass);
        const uint64_t t0 = now_ms();
        Wait w = {0};
        char at[72];
        snprintf(at, sizeof(at), strchr(ip, ':') ? "[%s]" : "%s", ip);
        int r = smb2_connect_share_async(cn->c, at, s->name, name ? name : user, on_answer, &w);
        /* the computer reached first, then what it takes to log in */
        while (!r && !w.done) {
            const uint64_t t = now_ms() - t0;
            if (t >= (smb2_get_dialect(cn->c) ? ANSWER_MS : CONNECT_MS) || nc_disc_over()) {
                r = -ETIMEDOUT;
                break;
            }
            if (guest && smb2_get_dialect(cn->c)) {
                /* (a guest's messages have no key to sign them with, also
                 * where the server wants everyone else's signed, as Windows
                 * does; asked for when its first answer came) */
                smb2_set_sign(cn->c, 0);
            }
            struct pollfd p = {smb2_get_fd(cn->c), (short)smb2_which_events(cn->c), 0};
            const int k = poll(&p, 1, OVER_MS / 2);
            if ((k < 0 && errno != EINTR) || (k > 0 && smb2_service(cn->c, p.revents) < 0 && !w.done)) {
                r = -EIO;
            }
        }
        r = r ? r : w.status;
        if (!r) {
            /* a computer that goes away without a word is noticed in seconds */
            const int fd = smb2_get_fd(cn->c), one = 1, idle = 5, each = 2, times = 3;
            setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef __APPLE__
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));
#else
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#endif
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &each, sizeof(each));
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &times, sizeof(times));
#ifdef TCP_USER_TIMEOUT
            const unsigned lost = 8000;
            setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &lost, sizeof(lost));
#endif
            cn->gen++;
            cn->login = login;
            pthread_mutex_lock(&g_mu);
            snprintf(v->ip, sizeof(v->ip), "%s", ip);
            v->away = 0;
            pthread_mutex_unlock(&g_mu);
            if (state_set(s, NC_SHARE_OK)) {
                nc_log("xbased-native", "network folder: %s%s/%s connected (SMB %x, reads of up to %u KiB) in %u ms",
                       NC_SHARE_SCHEME, v->name, s->name, smb2_get_dialect(cn->c),
                       smb2_get_max_read_size(cn->c) >> 10, (unsigned)(now_ms() - t0));
            }
            return 0;
        }
        const uint32_t code = (uint32_t)smb2_get_nterror(cn->c);
        const char *e = smb2_get_error(cn->c);
        snprintf(why, sizeof(why), "%s", e && e[0] ? e : r == -ETIMEDOUT ? "no answer" : strerror(-r));
        /* (no code and refused: let in as a guest with a login that isn't its) */
        st = !w.done ? NC_SHARE_AWAY : code ? refusal(code) : r == -EACCES ? NC_SHARE_LOGIN : NC_SHARE_AWAY;
        conn_drop(cn);
        if (st != NC_SHARE_AWAY || !known) {
            break;
        }
        /* the address it had: its name asked again (another since) */
    }
    if (nc_disc_over()) {
        return -EHOSTUNREACH;       /* (given up: that says nothing of the computer) */
    }
    if (st == NC_SHARE_AWAY) {
        pthread_mutex_lock(&g_mu);
        v->ip[0] = 0;
        v->away = now_ms() + AWAY_MS;
        pthread_mutex_unlock(&g_mu);
    }
    if (state_set(s, st)) {
        nc_log("xbased-native", "network folder: %s%s/%s can't be opened: %.*s", NC_SHARE_SCHEME, v->name, s->name,
               (int)strcspn(why, "\n"), why);
    }
    return st == NC_SHARE_LOGIN ? -EACCES : st == NC_SHARE_NONE ? -ENOENT : -EHOSTUNREACH;
}

/* a connection of s no other thread has, or the first, waited for */
static Conn *conn_take(Share *s)
{
    for (int i = 0; i < CONNS; i++) {
        if (!pthread_mutex_trylock(&s->conn[i].mu)) {
            return &s->conn[i];
        }
    }
    pthread_mutex_lock(&s->conn[0].mu);
    return &s->conn[0];
}

/* fh's end told to the server, its answer read with a later one's */
static void close_fh(Conn *cn, struct smb2fh *fh, unsigned gen)
{
    if (cn->c && fh && cn->gen == gen && !smb2_close_async(cn->c, fh, on_closed, NULL) &&
        smb2_service(cn->c, POLLOUT) < 0) {
        conn_drop(cn);
    }
}

static void conn_give(Conn *cn)
{
    for (;;) {
        pthread_mutex_lock(&g_mu);
        const unsigned n = cn->ndone;
        struct smb2fh *fh = n ? cn->done[n - 1] : NULL;
        const unsigned gen = n ? cn->done_gen[n - 1] : 0;
        cn->ndone = n ? n - 1 : 0;
        pthread_mutex_unlock(&g_mu);
        if (!n) {
            break;
        }
        close_fh(cn, fh, gen);
    }
    pthread_mutex_unlock(&cn->mu);
}

/* a failure of the file's, or the folder's; else the connection's: what it
 * was asked is asked again on a new one */
static bool of_file(int r)
{
    return r == -ENOENT || r == -ENOTDIR || r == -EACCES || r == -EPERM || r == -EISDIR || r == -EINVAL ||
           r == -ENAMETOOLONG || r == -ELOOP || r == -ENOLINK || r == -EBUSY || r == -ETXTBSY || r == -ENOMEM ||
           r == -EHOSTUNREACH;
}

NcShareState nc_share_state(const char *path)
{
    char rest[1024];
    const Share *s = nc_share_path(path) ? share_of(path, rest, sizeof(rest)) : NULL;
    if (!s) {
        return NC_SHARE_OK;
    }
    pthread_mutex_lock(&g_mu);
    const NcShareState st = s->state;
    pthread_mutex_unlock(&g_mu);
    return st;
}

static void login_set(const char *server, const char *user, const char *password)
{
    pthread_mutex_lock(&g_mu);
    Server *v = server_of(server);
    if (v) {
        snprintf(v->user, sizeof(v->user), "%s", user);
        snprintf(v->pass, sizeof(v->pass), "%s", password);
        v->login++;
        v->away = 0;
    }
    pthread_mutex_unlock(&g_mu);
}

void nc_share_login(const char *server, const char *user, const char *password)
{
    login_set(server, user, password);
    char tmp[sizeof(g_logins) + 8];
    snprintf(tmp, sizeof(tmp), "%s.new", g_logins);
    const int fd = g_logins[0] ? open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : -1;
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!f) {
        if (fd >= 0) {
            close(fd);
        }
        return;
    }
    pthread_mutex_lock(&g_mu);
    for (const Server *v = g_servers; v; v = v->next) {
        if (v->user[0]) {
            fprintf(f, "%s\t%s\t%s\n", v->name, v->user, v->pass);
        }
    }
    pthread_mutex_unlock(&g_mu);
    if (fclose(f) || rename(tmp, g_logins)) {
        nc_log("xbased-native", "network folders: the login can't be kept (%s)", strerror(errno));
    }
}

void nc_share_logins(const char *file)
{
    snprintf(g_logins, sizeof(g_logins), "%s", file);
    FILE *f = fopen(file, "r");
    char line[512];
    while (f && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *user = strchr(line, '\t'), *pass = user ? strchr(user + 1, '\t') : NULL;
        if (pass) {
            *user++ = *pass++ = 0;
            login_set(line, user, pass);
        }
    }
    if (f) {
        fclose(f);
    }
}

/* ------------------------------------------------------------ listings */

static uint64_t ns_of(const struct smb2_stat_64 *st)
{
    return st->smb2_mtime * 1000000000ull + st->smb2_mtime_nsec;
}

static void list_put(List *l)
{
    pthread_mutex_lock(&g_mu);
    const bool last = --l->refs == 0;
    pthread_mutex_unlock(&g_mu);
    if (last) {
        for (unsigned i = 0; i < l->n; i++) {
            free(l->e[i].name);
        }
        free(l->e);
        free(l->path);
        free(l);
    }
}

/* path's listing kept, up to ms old; NULL: none */
static List *list_kept(Share *s, const char *path, unsigned ms)
{
    pthread_mutex_lock(&g_mu);
    List *l = g_lists;
    while (l && (l->s != s || strcmp(l->path, path) || now_ms() - l->at > ms)) {
        l = l->next;
    }
    if (l) {
        l->refs++;
    }
    pthread_mutex_unlock(&g_mu);
    return l;
}

static void list_keep(List *l)
{
    pthread_mutex_lock(&g_mu);
    l->refs++;
    l->next = g_lists;
    g_lists = l;
    /* an older one of the folder's leaves, and the oldest past LISTS */
    List *out[2] = {NULL, NULL};
    unsigned n = 1;
    for (List **p = &l->next; *p;) {
        List *o = *p;
        const bool same = o->s == l->s && !strcmp(o->path, l->path);
        if ((same && !out[0]) || (++n > LISTS && !out[1])) {
            *p = o->next;
            out[same && !out[0] ? 0 : 1] = o;
        } else {
            p = &o->next;
        }
    }
    pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < 2; i++) {
        if (out[i]) {
            list_put(out[i]);
        }
    }
}

/* the entries of a folder as the server's listing has them */
static List *list_of(struct smb2_context *c, struct smb2dir *d, Share *s, const char *path)
{
    List *l = calloc(1, sizeof(*l));
    if (l) {
        l->s = s;
        l->refs = 1;
        l->path = strdup(path);
        l->at = now_ms();
    }
    unsigned cap = 0;
    for (struct smb2dirent *e; l && (e = smb2_readdir(c, d));) {
        const uint32_t gone = SMB2_FILE_ATTRIBUTE_HIDDEN | SMB2_FILE_ATTRIBUTE_SYSTEM;
        if (!strcmp(e->name, ".") || !strcmp(e->name, "..") || (e->st.smb2_attributes & gone) == gone) {
            continue;       /* (Windows' own folders on a disk) */
        }
        if (l->n == cap) {
            cap = cap ? cap * 2 : 64;
            Ent *v = realloc(l->e, cap * sizeof(*v));
            if (!v) {
                break;
            }
            l->e = v;
        }
        Ent *x = &l->e[l->n];
        *x = (Ent){strdup(e->name), e->st.smb2_size, ns_of(&e->st), e->st.smb2_type == SMB2_TYPE_DIRECTORY};
        l->n += x->name != NULL;
    }
    smb2_closedir(c, d);
    if (l && !l->path) {
        list_put(l);
        l = NULL;
    }
    return l;
}

/* the folder's listing (list_put's to let go); NULL: errno */
static List *list_get(Share *s, const char *path)
{
    List *l = list_kept(s, path, LIST_MS);
    if (l) {
        return l;
    }
    Conn *cn = conn_take(s);
    int r = -EIO;
    for (int tries = 0; tries < 2 && !of_file(r) && !l; tries++) {
        r = conn_up(s, cn);
        if (!r) {
            Wait w = {0};
            r = answer(cn, smb2_opendir_async(cn->c, path, on_answer, &w), &w, ANSWER_MS);
            if (!r) {
                l = list_of(cn->c, w.data, s, path);
                r = l ? 0 : -ENOMEM;
            } else if (!of_file(r)) {
                conn_drop(cn);
            }
        }
    }
    conn_give(cn);
    if (l || r == -EACCES || r == -EPERM) {
        state_set(s, l ? NC_SHARE_OK : NC_SHARE_LOGIN);     /* (let in, but not to this: another user may be) */
    }
    if (!l) {
        errno = -r;
        return NULL;
    }
    list_keep(l);
    return l;
}

/* path in the listing of its folder, when that is kept: 1 there (*e), 0 not
 * in it, -1 not known */
static int listed(Share *s, const char *path, Ent *e)
{
    char dir[1024];
    const char *b = strrchr(path, '/');
    snprintf(dir, sizeof(dir), "%.*s", b ? (int)(b - path) : 0, path);
    const char *name = b ? b + 1 : path;
    List *l = path[0] ? list_kept(s, dir, LOOK_MS) : NULL;
    if (!l) {
        return -1;
    }
    int r = 0;
    for (unsigned i = 0; i < l->n && !r; i++) {
        if (!strcasecmp(l->e[i].name, name)) {
            *e = l->e[i];
            e->name = NULL;
            r = 1;
        }
    }
    for (const char *p = name; *p && !r; p++) {
        r = (unsigned char)*p >= 0x80 ? -1 : 0;     /* (its case is the server's to compare) */
    }
    list_put(l);
    return r;
}

/* ------------------------------------------------------------ files */

static void stat_fill(struct stat *st, bool dir, uint64_t size, uint64_t mtime)
{
    memset(st, 0, sizeof(*st));
    st->st_mode = dir ? S_IFDIR | 0555 : S_IFREG | 0444;
    st->st_nlink = 1;
    st->st_size = (off_t)size;
    st->st_blksize = 65536;
    st->st_blocks = (blkcnt_t)((size + 511) / 512);
    const struct timespec t = {(time_t)(mtime / 1000000000u), (long)(mtime % 1000000000u)};
#ifdef __APPLE__
    st->st_mtimespec = st->st_ctimespec = st->st_atimespec = t;
#else
    st->st_mtim = st->st_ctim = st->st_atim = t;
#endif
}

int nc_sh_stat(const char *path, struct stat *st)
{
    if (!nc_share_path(path)) {
        return stat(path, st);
    }
    char rest[1024];
    Share *s = share_of(path, rest, sizeof(rest));
    if (!s) {
        return -1;
    }
    Ent e;
    int r = listed(s, rest, &e);
    if (r >= 0) {
        errno = ENOENT;
        if (r) {
            stat_fill(st, e.dir, e.size, e.mtime);
        }
        return r ? 0 : -1;
    }
    Conn *cn = conn_take(s);
    struct smb2_stat_64 x;
    r = -EIO;
    for (int tries = 0; tries < 2 && r && !of_file(r); tries++) {
        r = conn_up(s, cn);
        if (!r) {
            Wait w = {0};
            memset(&x, 0, sizeof(x));
            r = answer(cn, smb2_stat_async(cn->c, rest, &x, on_answer, &w), &w, ANSWER_MS);
            if (r && !of_file(r)) {
                conn_drop(cn);
            }
        }
    }
    conn_give(cn);
    if (r) {
        errno = -r;
        return -1;
    }
    stat_fill(st, x.smb2_type == SMB2_TYPE_DIRECTORY, x.smb2_size, ns_of(&x));
    return 0;
}

/* f open on its connection (both held), opened if it isn't: 0, or -errno */
static int file_up(File *f)
{
    int r = conn_up(f->s, f->cn);
    if (r || (f->fh && f->gen == f->cn->gen)) {
        return r;
    }
    Wait w = {0};
    f->fh = NULL;
    r = answer(f->cn, smb2_open_async(f->cn->c, f->path, O_RDONLY, on_answer, &w), &w, ANSWER_MS);
    if (!r) {
        f->fh = w.data;
        f->gen = f->cn->gen;
        r = f->fh ? 0 : -EIO;
    }
    if (r && !of_file(r)) {
        conn_drop(f->cn);
    }
    return r;
}

/* f held: up to n bytes at off from its computer into b, trying again while
 * it is away; the bytes got (0: the file's end) or -errno */
static int file_get(File *f, uint8_t *b, uint32_t n, uint64_t off)
{
    const uint64_t t0 = now_ms();
    for (;;) {
        while (pthread_mutex_trylock(&f->cn->mu)) {
            if (nc_disc_over()) {
                return -EIO;
            }
            rest_ms(1);         /* (the library's scan has it: a read of its) */
        }
        int r = file_up(f);
        if (!r) {
            Wait w = {0};
            r = answer(f->cn, smb2_pread_async(f->cn->c, f->fh, b, n, off, on_answer, &w), &w, ANSWER_MS);
            if (r < 0 && !of_file(r)) {
                conn_drop(f->cn);
            }
        }
        conn_give(f->cn);
        if (r >= 0 || (of_file(r) && r != -EHOSTUNREACH) || nc_disc_over() || now_ms() - t0 > AGAIN_MS) {
            return r;
        }
        for (int i = 0; i < 6 && !nc_disc_over(); i++) {
            rest_ms(50);
        }
        pthread_mutex_lock(&g_mu);
        f->s->sv->away = 0;     /* (a game waits: asked again now) */
        pthread_mutex_unlock(&g_mu);
    }
}

/* f held: the block with the byte at off, read if none has it; NULL: errno
 * (0: past the file's end) */
static Block *file_block(File *f, uint64_t off, size_t want)
{
    Block *b = &f->b[0];
    for (int i = 0; i < BLOCKS; i++) {
        Block *k = &f->b[i];
        if (k->len && off >= k->off && off < k->off + k->len) {
            k->used = ++f->count;
            return k;
        }
        b = k->used < b->used ? k : b;
    }
    errno = 0;
    if (off >= f->size) {
        return NULL;
    }
    if (!b->p && !(b->p = malloc(BLOCK_ROW))) {
        errno = ENOMEM;
        return NULL;
    }
    /* on from where the last ended (or a little past it, as an image's files
     * lie): a long one; else those around the byte */
    const bool row = off >= f->row && off - f->row <= BLOCK_LONE;
    uint64_t at = row ? off : off & ~(uint64_t)(BLOCK_LONE - 1);
    uint64_t len = row ? BLOCK_ROW : BLOCK_LONE;
    if (off + want > at + len) {
        len = off + want - at;
        len = len > BLOCK_ROW ? BLOCK_ROW : len;
    }
    len = len > f->size - at ? f->size - at : len;
    b->len = 0;
    while (b->len < len) {
        const int r = file_get(f, b->p + b->len, (uint32_t)len - b->len, at + b->len);
        if (r <= 0) {
            if (at + b->len > off) {
                break;          /* (what was asked is in it) */
            }
            errno = r ? -r : 0;
            b->len = 0;
            return NULL;
        }
        b->len += (uint32_t)r;
    }
    b->off = at;
    b->used = ++f->count;
    f->row = at + b->len;
    return b;
}

/* the file of a descriptor, kept until file_put; NULL: not a share's */
static File *file_of(int fd)
{
    if (fd < 0 || fd >= FDS || !__atomic_load_n(&g_fd[fd], __ATOMIC_ACQUIRE)) {
        return NULL;
    }
    pthread_mutex_lock(&g_mu);
    File *f = g_fd[fd];
    if (f) {
        f->refs++;
    }
    pthread_mutex_unlock(&g_mu);
    return f;
}

static void file_put(File *f)
{
    pthread_mutex_lock(&g_mu);
    const bool last = --f->refs == 0;
    pthread_mutex_unlock(&g_mu);
    if (!last) {
        return;
    }
    /* closed on the server without waiting for it, nor for the thread that
     * has the connection: a game's end takes no longer from a share */
    Conn *cn = f->cn;
    if (!pthread_mutex_trylock(&cn->mu)) {
        close_fh(cn, f->fh, f->gen);
        conn_give(cn);
    } else {
        pthread_mutex_lock(&g_mu);
        if (f->fh && cn->ndone < sizeof(cn->done) / sizeof(cn->done[0])) {
            cn->done[cn->ndone] = f->fh;
            cn->done_gen[cn->ndone++] = f->gen;
        }
        pthread_mutex_unlock(&g_mu);
    }
    for (int i = 0; i < BLOCKS; i++) {
        free(f->b[i].p);
    }
    pthread_mutex_destroy(&f->mu);
    free(f->path);
    free(f);
}

/* a descriptor for f (its count already taken for it): /dev/null's, or -1 */
static int fd_give(File *f)
{
    const int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (fd < 0 || fd >= FDS) {
        if (fd >= 0) {
            close(fd);
        }
        file_put(f);
        errno = EMFILE;
        return -1;
    }
    pthread_mutex_lock(&g_mu);
    __atomic_store_n(&g_fd[fd], f, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_mu);
    return fd;
}

int nc_sh_open(const char *path, int flags, ...)
{
    if (!nc_share_path(path)) {
        int mode = 0;
        if (flags & O_CREAT) {
            va_list ap;
            va_start(ap, flags);
            mode = va_arg(ap, int);
            va_end(ap);
        }
        return open(path, flags, mode);
    }
    if ((flags & O_ACCMODE) != O_RDONLY) {
        errno = EROFS;
        return -1;
    }
    char rest[1024];
    Share *s = share_of(path, rest, sizeof(rest));
    if (!s) {
        return -1;
    }
    File *f = calloc(1, sizeof(*f));
    if (f) {
        f->path = strdup(rest);
    }
    if (!f || !f->path) {
        free(f);
        errno = ENOMEM;
        return -1;
    }
    f->s = s;
    f->refs = 1;
    f->row = 1;     /* (the first read, at its start: a lone one) */
    pthread_mutex_init(&f->mu, NULL);
    f->cn = conn_take(s);
    int r = -EIO;
    for (int tries = 0; tries < 2 && r && !of_file(r); tries++) {
        r = file_up(f);
    }
    struct smb2_stat_64 st;
    if (!r) {
        /* its size and time: the listing's, or asked */
        Ent e;
        if (listed(s, rest, &e) == 1 && !e.dir) {
            f->size = e.size;
            f->mtime = e.mtime;
        } else {
            Wait w = {0};
            memset(&st, 0, sizeof(st));
            r = answer(f->cn, smb2_fstat_async(f->cn->c, f->fh, &st, on_answer, &w), &w, ANSWER_MS);
            f->size = st.smb2_size;
            f->mtime = ns_of(&st);
            r = !r && st.smb2_type == SMB2_TYPE_DIRECTORY ? -EISDIR : r;
        }
    }
    conn_give(f->cn);
    if (r) {
        file_put(f);
        errno = -r;
        return -1;
    }
    return fd_give(f);
}

int nc_sh_dup(int fd)
{
    File *f = file_of(fd);
    return f ? fd_give(f) : dup(fd);    /* (file_of's count is the new one's) */
}

int nc_sh_close(int fd)
{
    File *f = NULL;
    if (fd >= 0 && fd < FDS && __atomic_load_n(&g_fd[fd], __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&g_mu);
        f = g_fd[fd];
        __atomic_store_n(&g_fd[fd], NULL, __ATOMIC_RELEASE);    /* (before its number is another's) */
        pthread_mutex_unlock(&g_mu);
    }
    const int r = close(fd);
    if (f) {
        file_put(f);
    }
    return r;
}

ssize_t nc_sh_pread(int fd, void *buf, size_t n, off_t off)
{
    File *f = file_of(fd);
    if (!f) {
        return pread(fd, buf, n, off);
    }
    uint8_t *to = buf;
    size_t got = 0;
    int err = 0;
    pthread_mutex_lock(&f->mu);
    while (got < n) {
        const uint64_t at = (uint64_t)off + got;
        const Block *b = file_block(f, at, n - got);
        if (!b) {
            err = errno;
            break;
        }
        const size_t skip = (size_t)(at - b->off), m = b->len - skip < n - got ? b->len - skip : n - got;
        memcpy(to + got, b->p + skip, m);
        got += m;
    }
    pthread_mutex_unlock(&f->mu);
    file_put(f);
    if (!got && err) {
        errno = err;
        return -1;
    }
    return (ssize_t)got;
}

off_t nc_sh_lseek(int fd, off_t off, int whence)
{
    File *f = file_of(fd);
    if (!f) {
        return lseek(fd, off, whence);
    }
    const off_t size = (off_t)f->size;
    file_put(f);
    if (whence != SEEK_END) {
        errno = EINVAL;
        return -1;
    }
    return size + off;
}

int nc_sh_fstat(int fd, struct stat *st)
{
    File *f = file_of(fd);
    if (!f) {
        return fstat(fd, st);
    }
    stat_fill(st, false, f->size, f->mtime);
    file_put(f);
    return 0;
}

bool nc_share_fd_path(int fd, char *out, size_t cap)
{
    File *f = file_of(fd);
    if (!f) {
        return false;
    }
    const int n = snprintf(out, cap, NC_SHARE_SCHEME "%s/%s/%s", f->s->sv->name, f->s->name, f->path);
    file_put(f);
    return n > 0 && (size_t)n < cap;
}

/* ------------------------------------------------------------ stdio, folders */

/* a FILE on a share's descriptor: glibc's cookies, BSD's functions elsewhere */
typedef struct Cookie {
    int fd;
    off_t at;
} Cookie;

#if defined(__linux__) && !defined(__ANDROID__)
static ssize_t ck_read(void *p, char *b, size_t n)
#else
static int ck_read(void *p, char *b, int n)
#endif
{
    Cookie *k = p;
    const ssize_t r = nc_sh_pread(k->fd, b, (size_t)n, k->at);
    k->at += r > 0 ? r : 0;
#if defined(__linux__) && !defined(__ANDROID__)
    return r;
#else
    return (int)r;
#endif
}

static off_t ck_to(Cookie *k, off_t off, int whence)
{
    const off_t to = whence == SEEK_SET ? off : whence == SEEK_CUR ? k->at + off : nc_sh_lseek(k->fd, off, SEEK_END);
    if (to < 0) {
        errno = EINVAL;
        return -1;
    }
    return k->at = to;
}

static int ck_close(void *p)
{
    Cookie *k = p;
    const int r = nc_sh_close(k->fd);
    free(k);
    return r;
}

#if defined(__linux__) && !defined(__ANDROID__)
static int ck_seek(void *p, off64_t *off, int whence)
{
    const off_t r = ck_to(p, (off_t)*off, whence);
    *off = r;
    return r < 0 ? -1 : 0;
}
#else
static fpos_t ck_seek(void *p, fpos_t off, int whence)
{
    return (fpos_t)ck_to(p, (off_t)off, whence);
}
#endif

FILE *nc_sh_fopen(const char *path, const char *mode)
{
    if (!nc_share_path(path)) {
        return fopen(path, mode);
    }
    const int fd = nc_sh_open(path, mode[0] == 'r' && !strchr(mode, '+') ? O_RDONLY : O_RDWR);
    Cookie *k = fd >= 0 ? calloc(1, sizeof(*k)) : NULL;
    FILE *f = NULL;
    if (k) {
        k->fd = fd;
#if defined(__linux__) && !defined(__ANDROID__)
        f = fopencookie(k, "rb", (cookie_io_functions_t){.read = ck_read, .seek = ck_seek, .close = ck_close});
#else
        f = funopen(k, ck_read, NULL, ck_seek, ck_close);
#endif
    }
    if (!f && fd >= 0) {
        nc_sh_close(fd);
        free(k);
    }
    return f;
}

NcShareDir *nc_sh_opendir(const char *path)
{
    NcShareDir *d = calloc(1, sizeof(*d));
    if (!d) {
        return NULL;
    }
    char rest[1024];
    Share *s;
    if (!nc_share_path(path)) {
        d->d = opendir(path);
    } else if ((s = share_of(path, rest, sizeof(rest)))) {
        d->l = list_get(s, rest);
    }
    if (!d->d && !d->l) {
        const int e = errno;
        free(d);
        errno = e;
        return NULL;
    }
    return d;
}

struct dirent *nc_sh_readdir(NcShareDir *d)
{
    if (d->d) {
        return readdir(d->d);
    }
    while (d->at < d->l->n) {
        const Ent *e = &d->l->e[d->at++];
        const size_t n = strlen(e->name);
        if (n < sizeof(d->de.d_name)) {
            memcpy(d->de.d_name, e->name, n + 1);
            d->de.d_type = e->dir ? DT_DIR : DT_REG;
            return &d->de;
        }
    }
    return NULL;
}

int nc_sh_closedir(NcShareDir *d)
{
    const int r = d->d ? closedir(d->d) : 0;
    if (d->l) {
        list_put(d->l);
    }
    free(d);
    return r;
}

#endif /* NC_HAVE_SMB */
