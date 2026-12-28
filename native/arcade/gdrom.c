/*
 * xbased native core — a Sega GD-ROM (gdrom.h).
 *
 * The disc's two areas: the single-density one (a CD's, tracks 1 and 2:
 * a data track with a warning and an audio track) and the high-density
 * one from sector 45000, where the game is. Only the second is read here:
 * its data tracks, each in its own file (.cue, .gdi) or the CHD's third
 * (native/core/chd_image.c). A .cue numbers its tracks by their files'
 * lengths from the first high-density track's index 1 (45000); a .gdi
 * gives each track's first sector.
 */
#include "native/arcade/gdrom.h"
#include "native/arcade/chihiro.h"
#include "native/core/chd_image.h"
#include "native/core/nc.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "native/net/share.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define SECTOR 2048u
#define MAX_TRACKS 8
#define MAX_FILES 256

typedef struct Track {
    int fd;                 /* its file (-1: the CHD's) */
    uint32_t lba, count;    /* its first sector (the disc's numbers), how many */
    uint32_t sector_bytes;  /* 2352 (raw) or 2048 */
    uint32_t data_off;      /* the 2048 bytes' place in a raw sector: 16, 24 for mode 2 */
} Track;

struct NcGdrom {
    Track t[MAX_TRACKS];
    int nt;
    int chd_fd;             /* a CHD's descriptor, else -1 */
    NcGdromInfo info;
    NcGdromFile files[MAX_FILES];
    int nfiles;
};

/* path's extension, lower case ("" none) */
static void ext_of(const char *path, char e[5])
{
    const char *dot = strrchr(path, '.');
    memset(e, 0, 5);
    for (int i = 0; dot && i < 4 && dot[i + 1] && dot[i + 1] != '/' && dot[i + 1] != '\\'; i++) {
        e[i] = (char)tolower((unsigned char)dot[i + 1]);
    }
}

bool nc_gdrom_name(const char *path)
{
    char e[5];
    ext_of(path, e);
    return !strcmp(e, "cue") || !strcmp(e, "gdi") || !strcmp(e, "chd");
}

/* ------------------------------------------------------------ reading */

static bool read_track(NcGdrom *g, const Track *t, uint32_t lba, uint32_t count, uint8_t *out)
{
    if (t->fd < 0) {
        return nc_chd_read(g->chd_fd, out, (size_t)count * SECTOR, (uint64_t)(lba - NC_GDROM_HD_LBA) * SECTOR);
    }
    const uint64_t at = (uint64_t)(lba - t->lba) * t->sector_bytes;
    if (t->sector_bytes == SECTOR) {
        return pread(t->fd, out, (size_t)count * SECTOR, (int64_t)at) == (ssize_t)((size_t)count * SECTOR);
    }
    uint8_t raw[8 * 2352];
    for (uint32_t done = 0; done < count;) {
        const uint32_t n = count - done < 8 ? count - done : 8;
        const size_t want = (size_t)n * t->sector_bytes;
        if (pread(t->fd, raw, want, (int64_t)(at + (uint64_t)done * t->sector_bytes)) != (ssize_t)want) {
            return false;
        }
        for (uint32_t i = 0; i < n; i++) {
            memcpy(out + (size_t)(done + i) * SECTOR, raw + (size_t)i * t->sector_bytes + t->data_off, SECTOR);
        }
        done += n;
    }
    return true;
}

bool nc_gdrom_read(NcGdrom *g, uint32_t lba, uint32_t count, void *buf)
{
    uint8_t *out = buf;
    while (count) {
        const Track *t = NULL;
        for (int i = 0; i < g->nt && !t; i++) {
            t = lba >= g->t[i].lba && lba - g->t[i].lba < g->t[i].count ? &g->t[i] : NULL;
        }
        if (!t) {
            return false;
        }
        const uint32_t left = t->count - (lba - t->lba), n = count < left ? count : left;
        if (!read_track(g, t, lba, n, out)) {
            return false;
        }
        out += (size_t)n * SECTOR;
        lba += n;
        count -= n;
    }
    return true;
}

/* ------------------------------------------------------------ the lists */

static int open_beside(const char *list, const char *name)
{
    char dir[1200], p[1200];
    const char *s1 = strrchr(list, '/'), *s2 = strrchr(list, '\\'), *sl = s1 > s2 ? s1 : s2;
    snprintf(dir, sizeof(dir), "%.*s", sl ? (int)(sl - list + 1) : 1, sl ? list : ".");
    return nc_arc_path(dir, name, p, sizeof(p)) ? open(p, O_RDONLY | O_BINARY) : -1;
}

static uint64_t file_size(int fd)
{
    struct stat st;
    return fd >= 0 && fstat(fd, &st) == 0 ? (uint64_t)st.st_size : 0;
}

/* a raw sector's 2048 bytes: after the sync and header, and a mode 2
 * sector's subheader (its mode byte says) */
static uint32_t raw_data_off(int fd)
{
    uint8_t h[16];
    return pread(fd, h, sizeof(h), 0) == (ssize_t)sizeof(h) && h[15] == 2 ? 24 : 16;
}

static bool add_track(NcGdrom *g, int fd, uint32_t lba, uint32_t sector_bytes, uint32_t data_off)
{
    const uint64_t frames = file_size(fd) / sector_bytes;
    if (g->nt == MAX_TRACKS || !frames || frames > 0xFFFFFFFFu - lba) {
        return false;
    }
    g->t[g->nt++] = (Track){fd, lba, (uint32_t)frames, sector_bytes, data_off};
    return true;
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s)) {
        s++;
    }
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) {
        s[--n] = 0;
    }
    return s;
}

/* Redump's: FILE "x (Track 3).bin" BINARY, TRACK 03 MODE1/2352, INDEX 01
 * 00:00:00, the area's start a REM line before its first track */
static bool parse_cue(NcGdrom *g, const char *path, FILE *f)
{
    char line[1200], file[1024] = "";
    bool hd = false, have_hd = false;
    uint64_t next = 0;      /* the next high-density file's first sector */
    int fd = -1;
    uint32_t bytes = 0, off = 0, mode = 0;  /* the track's: sector bytes, data's place, 0 audio */
    for (int lines = 0; fgets(line, sizeof(line), f) && lines < 400; lines++) {
        char *s = trim(line);
        if (!strncmp(s, "REM HIGH-DENSITY AREA", 21)) {
            hd = have_hd = true;
        } else if (!strncmp(s, "REM SINGLE-DENSITY AREA", 23)) {
            hd = false;
        } else if (!strncmp(s, "FILE ", 5)) {
            char *q1 = strchr(s, '"'), *q2 = q1 ? strrchr(q1 + 1, '"') : NULL;
            if (!q1 || !q2) {
                break;
            }
            snprintf(file, sizeof(file), "%.*s", (int)(q2 - q1 - 1), q1 + 1);
            if (fd >= 0) {
                close(fd);  /* a track without its index 1 */
            }
            fd = -1;
            mode = 0;
        } else if (!strncmp(s, "TRACK ", 6) && hd && fd < 0) {
            const char *m = strchr(s + 6, ' ');
            m = m ? m + 1 : "";
            mode = !strcmp(m, "MODE1/2352") ? 1 : !strcmp(m, "MODE2/2352") ? 2 : !strcmp(m, "MODE1/2048") ? 3 : 0;
            bytes = mode == 3 ? 2048 : 2352;
            off = mode == 2 ? 24 : mode == 1 ? 16 : 0;
            fd = open_beside(path, file);
            if (fd < 0) {
                nc_log("xbased-native", "GD-ROM: %s not found beside its .cue", file);
                break;
            }
        } else if (!strncmp(s, "INDEX 01 ", 9) && hd && fd >= 0) {
            unsigned mm = 0, ss = 0, ff = 0;
            sscanf(s + 9, "%u:%u:%u", &mm, &ss, &ff);
            const uint32_t idx = (mm * 60 + ss) * 75 + ff;
            if (!next) {
                next = NC_GDROM_HD_LBA - (uint64_t)idx;    /* the area's first index 1 is its 45000 */
            }
            const uint64_t frames = file_size(fd) / bytes;
            if (!mode || !add_track(g, fd, (uint32_t)next, bytes, off)) {
                close(fd);  /* audio (its length counted alone), or one too many */
            }
            next += frames;
            fd = -1;
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    return have_hd && g->nt > 0;
}

/* a track a line: number, first sector, type (4 data), sector bytes,
 * file (quoted if it has spaces), offset */
static bool parse_gdi(NcGdrom *g, const char *path, FILE *f)
{
    char line[1200];
    if (!fgets(line, sizeof(line), f) || atoi(line) < 3) {
        return false;
    }
    while (fgets(line, sizeof(line), f)) {
        char *s = trim(line), name[1024];
        unsigned n, lba, type, bytes;
        int used = 0;
        if (sscanf(s, "%u %u %u %u %n", &n, &lba, &type, &bytes, &used) != 4) {
            continue;
        }
        s += used;
        if (*s == '"') {
            char *q = strchr(s + 1, '"');
            if (!q) {
                return false;
            }
            snprintf(name, sizeof(name), "%.*s", (int)(q - s - 1), s + 1);
        } else {
            snprintf(name, sizeof(name), "%.*s", (int)strcspn(s, " \t"), s);
        }
        if (type != 4 || lba < NC_GDROM_HD_LBA || (bytes != 2352 && bytes != 2048)) {
            continue;   /* audio, or the single-density area's */
        }
        const int fd = open_beside(path, name);
        if (fd < 0) {
            nc_log("xbased-native", "GD-ROM: %s not found beside its .gdi", name);
            return false;
        }
        if (!add_track(g, fd, lba, bytes, bytes == 2048 ? 0 : raw_data_off(fd))) {
            close(fd);
            return false;
        }
    }
    return g->nt > 0;
}

/* ------------------------------------------------------------ the disc */

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void field(char *out, size_t n, const uint8_t *p, size_t len)
{
    size_t k = 0;
    for (size_t i = 0; i < len && k + 1 < n; i++) {
        out[k++] = p[i] >= 32 && p[i] < 127 ? (char)p[i] : ' ';
    }
    out[k] = 0;
    /* moved, not printed: an snprintf from inside its own buffer is
     * undefined, and glibc's left it empty, so on Linux every GD-ROM had
     * no serial and the library took it for another machine's disc (#792) */
    const char *t = trim(out);
    memmove(out, t, strlen(t) + 1);
}

/* the area's header (a Dreamcast's IP.BIN's) and its ISO 9660 root */
static bool read_disc(NcGdrom *g)
{
    uint8_t s[SECTOR];
    if (!nc_gdrom_read(g, NC_GDROM_HD_LBA, 1, s) || memcmp(s, "SEGA SEGAKATANA ", 16)) {
        return false;
    }
    NcGdromInfo *in = &g->info;
    field(in->serial, sizeof(in->serial), s + 0x40, 10);
    field(in->version, sizeof(in->version), s + 0x4A, 6);
    field(in->name, sizeof(in->name), s + 0x80, 128);
    char d[9];
    memcpy(d, s + 0x50, 8);
    d[8] = 0;
    const long date = strtol(d, NULL, 10);
    in->year = (int)(date / 10000);
    in->month = (int)(date / 100 % 100);
    in->day = (int)(date % 100);
    if (!nc_gdrom_read(g, NC_GDROM_HD_LBA + 16, 1, s) || memcmp(s, "\x01" "CD001", 6)) {
        return false;
    }
    const uint32_t root = rd32(s + 156 + 2), size = rd32(s + 156 + 10);
    if (!size || size > (1u << 20)) {
        return false;
    }
    const uint32_t secs = (size + SECTOR - 1) / SECTOR;
    uint8_t *dir = malloc((size_t)secs * SECTOR);
    if (!dir || !nc_gdrom_read(g, root, secs, dir)) {
        free(dir);
        return false;
    }
    for (uint32_t o = 0; o < size && g->nfiles < MAX_FILES;) {
        const uint32_t len = dir[o];
        if (!len) {
            o = (o / SECTOR + 1) * SECTOR;      /* the rest of the sector unused */
            continue;
        }
        if (o + len > size || len < 34 || 33u + dir[o + 32] > len) {
            break;
        }
        const uint32_t nl = dir[o + 32];
        if (!(dir[o + 25] & 2) && nl && !(nl == 1 && dir[o + 33] <= 1)) {
            NcGdromFile *e = &g->files[g->nfiles++];
            const uint8_t *nm = dir + o + 33;
            uint32_t k = 0;
            while (k < nl && nm[k] != ';' && k + 1 < sizeof(e->name)) {
                e->name[k] = (char)nm[k];
                k++;
            }
            e->name[k] = 0;
            e->lba = rd32(dir + o + 2);
            e->size = rd32(dir + o + 10);
        }
        o += len;
    }
    free(dir);
    return true;
}

NcGdrom *nc_gdrom_open(const char *path)
{
    if (!nc_gdrom_name(path)) {
        return NULL;
    }
    NcGdrom *g = calloc(1, sizeof(*g));
    if (!g) {
        return NULL;
    }
    g->chd_fd = -1;
    char e[5];
    ext_of(path, e);
    bool ok = false;
    if (!strcmp(e, "chd")) {
        const int fd = open(path, O_RDONLY | O_BINARY);
        if (fd >= 0 && nc_chd_attach(fd) && nc_chd_gdrom(fd)) {
            g->chd_fd = fd;
            g->t[g->nt++] = (Track){-1, NC_GDROM_HD_LBA, (uint32_t)(nc_chd_size(fd) / SECTOR), SECTOR, 0};
            ok = true;
        } else if (fd >= 0) {
            nc_chd_detach(fd);
            close(fd);
        }
    } else {
        FILE *f = fopen(path, "rb");
        if (f) {
            char head[16] = "";
            const size_t n = fread(head, 1, sizeof(head) - 1, f);
            rewind(f);
            /* a list's text; not a CD image someone named .cue */
            ok = n && memchr(head, 0, n) == NULL &&
                 (!strcmp(e, "gdi") ? parse_gdi(g, path, f) : parse_cue(g, path, f));
            fclose(f);
        }
    }
    if (!ok || !read_disc(g)) {
        nc_gdrom_close(g);
        return NULL;
    }
    return g;
}

void nc_gdrom_close(NcGdrom *g)
{
    if (!g) {
        return;
    }
    for (int i = 0; i < g->nt; i++) {
        if (g->t[i].fd >= 0) {
            close(g->t[i].fd);
        }
    }
    if (g->chd_fd >= 0) {
        nc_chd_detach(g->chd_fd);
        close(g->chd_fd);
    }
    free(g);
}

const NcGdromInfo *nc_gdrom_info(const NcGdrom *g)
{
    return &g->info;
}

int nc_gdrom_files(const NcGdrom *g, NcGdromFile *out, int n)
{
    for (int i = 0; i < n && i < g->nfiles; i++) {
        out[i] = g->files[i];
    }
    return g->nfiles;
}

bool nc_gdrom_find(const NcGdrom *g, const char *name, NcGdromFile *out)
{
    for (int i = 0; i < g->nfiles; i++) {
        const char *a = g->files[i].name, *b = name;
        while (*a && toupper((unsigned char)*a) == toupper((unsigned char)*b)) {
            a++;
            b++;
        }
        if (!*a && !*b) {
            *out = g->files[i];
            return true;
        }
    }
    return false;
}
