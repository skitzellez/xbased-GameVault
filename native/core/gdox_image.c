/*
 * xbased native core — a disc in a compatible drive (gdox_image.h): GDOX's
 * drive list and sources (its optical.h, source.h), one drive open at a
 * time per process, its reads one at a time (a lock), the game partition's
 * sectors through a 64 KiB read-ahead.
 */
#include "native/core/devenv.h"
#include "native/core/gdox_image.h"
#include "native/core/nc.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "native/net/share.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#ifdef NC_HAVE_GDOX
#include "gdox/optical.h"
#include "gdox/source.h"

static const char k_marker[] = "XBASED-GDOX 1\n";
#define SECTOR      2048u
#define AHEAD       32u                 /* sectors read at once for a small read */
#define XGD1_BASE   UINT64_C(198144)    /* a full dump's game partition (XGD1) */
static const uint8_t k_magic[20] = "MICROSOFT*XBOX*MEDIA";

typedef struct Drive {
    char id[1024];
    bool fake;
    int ffd;                    /* the fake's image */
    double mbps;                /* the fake's speed (0: as fast as the file) */
    gdox_sector_source src;     /* a real drive's, the whole disc */
    uint64_t base, sectors;     /* the game partition, in the disc's sectors */
    uint8_t vd[SECTOR];         /* its volume descriptor as opened: the same disc again */
    uint8_t *ahead;
    uint64_t ahead_lba;
    uint32_t ahead_n;
    int refs;
    int readers;                /* nc_gdox_read's inside (g_mu) */
    volatile int quit;          /* given back (nc_gdox_shutdown): its reads fail, its waits end */
    bool orphan;                /* ... and freed by its last reader */
    pthread_mutex_t mu;
} Drive;

#define MAX_FDS 32
static struct {
    int fd;
    Drive *d;
} g_fds[MAX_FDS];
static Drive *g_drive;          /* the one open (a disc at a time) */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_waiting, g_abort;
static int g_err;
static char g_err_msg[400];
static char g_list_told[200];   /* (the drive list's last failure, logged once) */

bool nc_gdox_built(void)
{
    return true;
}

static void set_err(int code, const char *msg)
{
    g_err = code;
    snprintf(g_err_msg, sizeof(g_err_msg), "%s", msg ? msg : "");
}

int nc_gdox_last_error(char *msg, size_t n)
{
    if (msg && n) {
        snprintf(msg, n, "%s", g_err_msg);
    }
    return g_err;
}

static void nap_ms(unsigned ms)
{
    const struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------ the fake */

static const char *fake_path(void)
{
    const char *p = nc_devenv("XBASED_GDOX_FAKE");
    return p && *p ? p : NULL;
}

static bool fake_present(void)
{
    char out[1100];
    snprintf(out, sizeof(out), "%s.out", fake_path());
    struct stat st;
    return stat(out, &st) != 0;
}

static bool pread_all(int fd, void *buf, size_t len, uint64_t off)
{
    uint8_t *p = buf;
    while (len) {
        const ssize_t n = pread(fd, p, len, (off_t)off);
        if (n <= 0) {
            if (n == 0) {
                memset(p, 0, len);
                return true;
            }
            return false;
        }
        p += n;
        len -= (size_t)n;
        off += (uint64_t)n;
    }
    return true;
}

/* ------------------------------------------------------------ drives */

int nc_gdox_list(NcGdoxDrive *out, int max, bool query, const char *skip_id)
{
    int n = 0;
    if (fake_path() && n < max) {
        NcGdoxDrive *o = &out[n++];
        memset(o, 0, sizeof(*o));
        snprintf(o->id, sizeof(o->id), "fake:%s", fake_path());
        snprintf(o->name, sizeof(o->name), "XBASED FAKE DRIVE");
        o->accessible = true;
        o->can_eject = true;
        o->fake = true;
        o->media_known = query;
        o->media = query && fake_present();
    }
    gdox_optical_device *devs = malloc(sizeof(*devs) * GDOX_OPTICAL_MAX_DEVICES);
    if (!devs) {
        return n;
    }
    size_t cnt = 0;
    gdox_error e;
    gdox_error_clear(&e);
    const char *skip[1] = {skip_id};
    const gdox_optical_media_query q = {query, skip_id && *skip_id ? skip : NULL, skip_id && *skip_id ? 1u : 0u};
    if (!gdox_optical_list_devices_filtered(devs, GDOX_OPTICAL_MAX_DEVICES, &cnt, &q, &e)) {
        if (strcmp(g_list_told, e.message)) {
            snprintf(g_list_told, sizeof(g_list_told), "%s", e.message);
            nc_log("xbased-native", "drives: GDOX's list failed: %s", e.message);
        }
        free(devs);
        return n;
    }
    for (size_t i = 0; i < cnt && n < max; i++) {
        if (devs[i].drive == GDOX_OPTICAL_DRIVE_NONE) {
            continue;
        }
        NcGdoxDrive *o = &out[n++];
        memset(o, 0, sizeof(*o));
        snprintf(o->id, sizeof(o->id), "%s", devs[i].id);
        snprintf(o->name, sizeof(o->name), "%s", devs[i].name[0] ? devs[i].name : gdox_optical_drive_name(devs[i].drive));
        o->accessible = devs[i].accessible;
        o->media_known = devs[i].media_status_known;
        o->media = devs[i].media_present;
        o->can_eject = gdox_optical_drive_can_eject(devs[i].drive);
    }
    free(devs);
    return n;
}

/* GDOX's device for id (its list asked again, no disc commands) */
static bool find_device(const char *id, gdox_optical_device *dev)
{
    gdox_optical_device *devs = malloc(sizeof(*devs) * GDOX_OPTICAL_MAX_DEVICES);
    size_t cnt = 0;
    gdox_error e;
    gdox_error_clear(&e);
    if (!devs || !gdox_optical_list_devices(devs, GDOX_OPTICAL_MAX_DEVICES, &cnt, false, &e)) {
        set_err(NC_GDOX_FAILED, devs ? e.message : "out of memory");
        free(devs);
        return false;
    }
    bool found = false;
    for (size_t i = 0; i < cnt && !found; i++) {
        if (!strcmp(devs[i].id, id)) {
            *dev = devs[i];
            found = true;
        }
    }
    free(devs);
    if (!found) {
        set_err(NC_GDOX_FAILED, "the drive isn't connected");
    }
    return found;
}

bool nc_gdox_eject(const char *id)
{
    if (!strncmp(id, "fake:", 5)) {
        char out[1100];
        snprintf(out, sizeof(out), "%s.out", id + 5);
        FILE *f = fopen(out, "wb");
        return f && fclose(f) == 0;
    }
    gdox_optical_device dev;
    if (!find_device(id, &dev)) {
        return false;
    }
    gdox_error e;
    gdox_error_clear(&e);
    if (!gdox_optical_drive_can_eject(dev.drive)) {
        return false;
    }
    if (!gdox_optical_eject_device(&dev, &e)) {
        nc_log("xbased-native", "drive %s: eject failed: %s", dev.name, e.message);
        return false;
    }
    return true;
}

/* ------------------------------------------------------------ open, close */

/* n sectors of the whole disc at lba (the drive's own retries inside) */
static bool raw_read(Drive *d, uint64_t lba, uint32_t n, uint8_t *buf)
{
    if (d->fake) {
        if (!fake_present()) {
            return false;
        }
        if (d->mbps > 0) {
            nap_ms((unsigned)(n * (double)SECTOR / (d->mbps * 1e6) * 1000));
        }
        return pread_all(d->ffd, buf, (size_t)n * SECTOR, lba * SECTOR);
    }
    gdox_error e;
    gdox_error_clear(&e);
    if (!gdox_source_read(&d->src, lba, n, buf, (size_t)n * SECTOR, &e)) {
        nc_log("xbased-native", "drive: reading %u sectors at %llu failed: %s", n, (unsigned long long)lba,
               e.message);
        return false;
    }
    return true;
}

static void close_source(Drive *d)
{
    if (d->fake) {
        if (d->ffd >= 0) {
            close(d->ffd);
        }
        d->ffd = -1;
        return;
    }
    for (int i = 0; i < 3 && gdox_source_is_valid(&d->src); i++) {
        gdox_error e;
        gdox_error_clear(&e);
        if (gdox_source_close(&d->src, &e)) {
            break;
        }
        nc_log("xbased-native", "drive: giving it back failed (%s)%s", e.message,
               i == 2 ? ": unplug it and plug it in again to clear its state" : ", again");
    }
}

/* The disc in d->id opened, its game partition found (d->base, d->sectors, d->vd) */
static bool open_source(Drive *d)
{
    d->ffd = -1;
    uint64_t total = 0;
    if (d->fake) {
        d->ffd = open(d->id + 5, O_RDONLY | O_BINARY);
        struct stat st;
        if (d->ffd < 0 || fstat(d->ffd, &st) != 0 || !fake_present()) {
            set_err(NC_GDOX_FAILED, "the fake drive's image can't be read");
            close_source(d);
            return false;
        }
        total = (uint64_t)st.st_size / SECTOR;
        const char *mb = nc_devenv("XBASED_GDOX_FAKE_MBPS");
        d->mbps = mb ? atof(mb) : 0;
    } else {
        gdox_optical_device dev;
        if (!find_device(d->id, &dev)) {
            return false;
        }
        if (!dev.accessible) {
            set_err(NC_GDOX_NO_ACCESS, "");
            return false;
        }
        gdox_optical_media_info info;
        gdox_error e;
        gdox_error_clear(&e);
        memset(&info, 0, sizeof(info));
        memset(&d->src, 0, sizeof(d->src));
        /* as GDOX's player opens it: 3 retries, 20 s for the drive to be ready */
        if (!gdox_optical_open_device_media(&dev, 3, 20000, &d->src, &info, &e)) {
            nc_log("xbased-native", "drive %s: can't open its disc: %s", dev.name, e.message);
            set_err(NC_GDOX_FAILED, e.message);
            close_source(d);
            return false;
        }
        if (info.profile != GDOX_OPTICAL_MEDIA_XGD1) {
            nc_log("xbased-native", "drive %s: not an original Xbox disc (GDOX profile %d)", dev.name, (int)info.profile);
            set_err(NC_GDOX_NOT_XBOX, "");
            close_source(d);
            return false;
        }
        total = gdox_source_sector_count(&d->src);
        d->base = info.game_partition_lba;
    }
    /* the XDVDFS volume: a full disc's game partition (a drive's: GDOX's
     * base, else XGD1's), or at the start (an XISO, the fake's) */
    const uint64_t bases[3] = {d->fake ? 0 : d->base ? d->base : XGD1_BASE, XGD1_BASE, d->fake ? XGD1_BASE : 0};
    bool found = false;
    for (int i = 0; i < 3 && !found; i++) {
        if (bases[i] + 33 > total || !raw_read(d, bases[i] + 32, 1, d->vd)) {
            continue;
        }
        if (!memcmp(d->vd, k_magic, 20) && !memcmp(d->vd + 0x7EC, k_magic, 20)) {
            d->base = bases[i];
            found = true;
        }
    }
    if (!found) {
        nc_log("xbased-native", "drive: no Xbox game partition on its disc");
        set_err(NC_GDOX_NOT_XBOX, "");
        close_source(d);
        return false;
    }
    d->sectors = total - d->base;
    d->ahead_n = 0;
    set_err(NC_GDOX_OK, "");
    nc_log("xbased-native", "drive: disc open, game partition at sector %llu, %llu MiB", (unsigned long long)d->base,
           (unsigned long long)(d->sectors * SECTOR >> 20));
    return true;
}

/* ------------------------------------------------------------ the disc taken out */

static bool disc_there(Drive *d)
{
    if (d->fake) {
        return fake_present();
    }
    NcGdoxDrive list[8];
    const int n = nc_gdox_list(list, 8, true, NULL);
    for (int i = 0; i < n; i++) {
        if (!strcmp(list[i].id, d->id)) {
            return list[i].media_known && list[i].media;
        }
    }
    return false;
}

/* A read failed: the disc out, the read waits for the same disc to come
 * back (the drive opened again); false: it's there (a read error), or the
 * drive was given back (the run's or the process's end) or the wait let go. */
static bool wait_for_disc(Drive *d)
{
    if (!d->fake) {
        gdox_media_observation ob;
        if (gdox_source_observe_media(&d->src, &ob) && ob.readiness == GDOX_MEDIA_READINESS_PRESENT &&
            ob.event == GDOX_MEDIA_EVENT_NONE) {
            return false;
        }
    } else if (fake_present()) {
        return false;
    }
    nc_log("xbased-native", "drive: the disc was taken out, waiting for it");
    g_waiting = 1;
    close_source(d);
    uint8_t vd[SECTOR];
    memcpy(vd, d->vd, SECTOR);
    bool back = false;
    while (!d->quit && !g_abort && !back) {
        nap_ms(500);
        if (d->quit || g_abort || !disc_there(d)) {
            continue;
        }
        if (!open_source(d)) {
            nap_ms(1500);
            continue;
        }
        if (memcmp(vd, d->vd, SECTOR)) {
            nc_log("xbased-native", "drive: another disc went in, still waiting for the game's");
            close_source(d);
            memcpy(d->vd, vd, SECTOR);
            nap_ms(1500);
            continue;
        }
        back = true;
    }
    g_waiting = 0;
    if (back) {
        nc_log("xbased-native", "drive: the disc is back");
    }
    return back;
}

bool nc_gdox_waiting(void)
{
    return g_waiting != 0;
}

void nc_gdox_abort_wait(void)
{
    g_abort = 1;
}

/* ------------------------------------------------------------ descriptors */

bool nc_gdox_marker_write(const char *path, const char *id)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        return false;
    }
    const bool ok = fputs(k_marker, f) >= 0 && fputs(id, f) >= 0 && fputs("\n", f) >= 0;
    return fclose(f) == 0 && ok;
}

static bool marker_of(const char *head, size_t n, char *id, size_t cap)
{
    if (n < sizeof(k_marker) || memcmp(head, k_marker, sizeof(k_marker) - 1)) {
        return false;
    }
    const char *p = head + sizeof(k_marker) - 1;
    const size_t l = strcspn(p, "\r\n");
    if (!l || l >= cap) {
        return false;
    }
    memcpy(id, p, l);
    id[l] = 0;
    return true;
}

bool nc_gdox_marker_id(const char *path, char *id, size_t n)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    char head[sizeof(k_marker) + 1100];
    const size_t got = fread(head, 1, sizeof(head) - 1, f);
    fclose(f);
    head[got] = 0;
    return marker_of(head, got, id, n);
}

static Drive *drive_of(int fd)
{
    for (int i = 0; i < MAX_FDS; i++) {
        if (g_fds[i].d && g_fds[i].fd == fd) {
            return g_fds[i].d;
        }
    }
    return NULL;
}

bool nc_gdox_attach(int fd)
{
    char head[sizeof(k_marker) + 1100];
    memset(head, 0, sizeof(head));
    const ssize_t n = fd >= 0 ? pread(fd, head, sizeof(head) - 1, 0) : -1;
    char id[1024];
    if (n <= 0 || !marker_of(head, (size_t)n, id, sizeof(id))) {
        return false;
    }
    pthread_mutex_lock(&g_mu);
    Drive *d = g_drive;
    if (d && strcmp(d->id, id)) {
        d = NULL;       /* another drive's (one at a time) */
    }
    if (!d && !g_drive) {
        d = calloc(1, sizeof(*d));
        if (d) {
            snprintf(d->id, sizeof(d->id), "%s", id);
            d->fake = !strncmp(id, "fake:", 5);
            d->ahead = malloc(AHEAD * SECTOR);
            pthread_mutex_init(&d->mu, NULL);
            g_abort = 0;
            if (!d->ahead || !open_source(d)) {
                pthread_mutex_destroy(&d->mu);
                free(d->ahead);
                free(d);
                d = NULL;
            } else {
                g_drive = d;
            }
        }
    }
    int slot = -1;
    for (int i = 0; d && i < MAX_FDS && slot < 0; i++) {
        if (!g_fds[i].d) {
            slot = i;
        }
    }
    if (slot >= 0) {
        g_fds[slot].fd = fd;
        g_fds[slot].d = d;
        d->refs++;
    }
    pthread_mutex_unlock(&g_mu);
    return slot >= 0;
}

static void drive_free(Drive *d)
{
    pthread_mutex_lock(&d->mu);
    close_source(d);
    pthread_mutex_unlock(&d->mu);
    pthread_mutex_destroy(&d->mu);
    free(d->ahead);
    free(d);
}

void nc_gdox_detach(int fd)
{
    Drive *gone = NULL;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < MAX_FDS; i++) {
        if (g_fds[i].d && g_fds[i].fd == fd) {
            Drive *d = g_fds[i].d;
            g_fds[i].d = NULL;
            if (--d->refs == 0) {
                if (g_drive == d) {
                    g_drive = NULL;
                }
                if (d->readers) {
                    d->quit = 1;        /* (freed by the last read inside) */
                    d->orphan = true;
                } else {
                    gone = d;
                }
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
    if (gone) {
        drive_free(gone);
    }
}

bool nc_gdox_is(int fd)
{
    pthread_mutex_lock(&g_mu);
    const bool is = drive_of(fd) != NULL;
    pthread_mutex_unlock(&g_mu);
    return is;
}

uint64_t nc_gdox_size(int fd)
{
    pthread_mutex_lock(&g_mu);
    Drive *d = drive_of(fd);
    const uint64_t size = d ? d->sectors * SECTOR : 0;
    pthread_mutex_unlock(&g_mu);
    return size;
}

/* n sectors of the game partition at lba, the disc waited for if it's taken out */
static bool part_read(Drive *d, uint64_t lba, uint32_t n, uint8_t *buf)
{
    for (;;) {
        if (raw_read(d, d->base + lba, n, buf)) {
            return true;
        }
        if (d->quit || g_abort || !wait_for_disc(d)) {
            return false;
        }
    }
}

bool nc_gdox_read(int fd, void *buf, size_t len, uint64_t off)
{
    pthread_mutex_lock(&g_mu);
    Drive *d = drive_of(fd);
    if (d) {
        d->readers++;
    }
    pthread_mutex_unlock(&g_mu);
    if (!d) {
        return false;
    }
    uint8_t *p = buf;
    bool ok = !d->quit;
    pthread_mutex_lock(&d->mu);
    const uint64_t end = d->sectors * SECTOR;
    while (len && ok) {
        if (off >= end) {
            memset(p, 0, len);  /* zeros past the partition's end, as a file's reads give */
            break;
        }
        const uint64_t lba = off / SECTOR;
        const uint32_t in = (uint32_t)(off % SECTOR);
        if (d->ahead_n && lba >= d->ahead_lba && lba < d->ahead_lba + d->ahead_n) {
            /* from the read-ahead */
            const uint64_t at = (lba - d->ahead_lba) * SECTOR + in, have = (uint64_t)d->ahead_n * SECTOR - at;
            const size_t c = len < have ? len : (size_t)have;
            memcpy(p, d->ahead + at, c);
            p += c;
            len -= c;
            off += c;
            continue;
        }
        if (!in && len >= AHEAD * SECTOR) {
            /* whole sectors, a big read: straight into the buffer */
            uint64_t ns = len / SECTOR;
            ns = ns > 1024 ? 1024 : ns;
            ns = lba + ns > d->sectors ? d->sectors - lba : ns;
            ok = part_read(d, lba, (uint32_t)ns, p);
            p += ns * SECTOR;
            len -= (size_t)(ns * SECTOR);
            off += ns * SECTOR;
            continue;
        }
        /* a small or unaligned read: the sectors from here read ahead */
        uint64_t ns = AHEAD;
        ns = lba + ns > d->sectors ? d->sectors - lba : ns;
        d->ahead_n = 0;
        ok = part_read(d, lba, (uint32_t)ns, d->ahead);
        if (ok) {
            d->ahead_lba = lba;
            d->ahead_n = (uint32_t)ns;
        }
    }
    pthread_mutex_unlock(&d->mu);
    pthread_mutex_lock(&g_mu);
    const bool last = --d->readers == 0 && d->orphan;
    pthread_mutex_unlock(&g_mu);
    if (last) {
        drive_free(d);              /* (given back while this read ran) */
    }
    return ok;
}

void nc_gdox_shutdown(void)
{
    pthread_mutex_lock(&g_mu);
    Drive *d = g_drive;
    g_drive = NULL;
    for (int i = 0; i < MAX_FDS; i++) {
        g_fds[i].d = NULL;
    }
    bool now = false;
    if (d) {
        /* its reads fail from here and a wait for its disc lets go; freed
         * here, or by the last read still inside */
        d->quit = 1;
        d->orphan = true;
        now = d->readers == 0;
    }
    g_abort = 0;
    g_err = 0;
    g_err_msg[0] = 0;
    g_list_told[0] = 0;
    pthread_mutex_unlock(&g_mu);
    if (d) {
        pthread_mutex_lock(&d->mu);
        close_source(d);            /* (given back now, its reader or not) */
        pthread_mutex_unlock(&d->mu);
    }
    if (now) {
        drive_free(d);
    }
}

#else   /* no drives in this build */

bool nc_gdox_built(void)
{
    return false;
}
int nc_gdox_list(NcGdoxDrive *out, int max, bool query, const char *skip_id)
{
    (void)out, (void)max, (void)query, (void)skip_id;
    return 0;
}
bool nc_gdox_eject(const char *id)
{
    (void)id;
    return false;
}
bool nc_gdox_marker_write(const char *path, const char *id)
{
    (void)path, (void)id;
    return false;
}
bool nc_gdox_marker_id(const char *path, char *id, size_t n)
{
    (void)path, (void)id, (void)n;
    return false;
}
bool nc_gdox_attach(int fd)
{
    (void)fd;
    return false;
}
void nc_gdox_detach(int fd)
{
    (void)fd;
}
bool nc_gdox_is(int fd)
{
    (void)fd;
    return false;
}
bool nc_gdox_read(int fd, void *buf, size_t len, uint64_t off)
{
    (void)fd, (void)buf, (void)len, (void)off;
    return false;
}
uint64_t nc_gdox_size(int fd)
{
    (void)fd;
    return 0;
}
bool nc_gdox_waiting(void)
{
    return false;
}
void nc_gdox_abort_wait(void)
{
}
int nc_gdox_last_error(char *msg, size_t n)
{
    if (msg && n) {
        msg[0] = 0;
    }
    return 0;
}
void nc_gdox_shutdown(void)
{
}

#endif
