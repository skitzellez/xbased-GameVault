/*
 * xbased native core — files, devices and the object namespace.
 *
 * Devices: \Device\CdRom0 is the title's disc (XDVDFS, read-only);
 * \Device\Harddisk0\PartitionN are host directories (hdd root/PartitionN),
 * matched case-insensitively as FATX does. \??\X: names are symbolic links
 * (IoCreateSymbolicLink); D: starts out at the disc.
 *
 * Xbox names are ANSI: OBJECT_ATTRIBUTES { RootDirectory, ObjectName
 * (ANSI_STRING*), Attributes }; FILE_DIRECTORY_INFORMATION carries ANSI
 * names. I/O completes synchronously: IoStatusBlock and the event are set
 * before the call returns; an APC completion routine is queued to the
 * caller's thread, a completion port's packet to its port.
 */
#include "native/kernel/kernel.h"
#include "native/kernel/host_name.h"
#include "native/arcade/chihiro.h"
#include "native/core/devenv.h"
#include "native/core/irq.h"
#include "native/core/memfs.h"
#include "native/core/xdvdfs.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include "hw/xbox/hle/prop.h"

#define STATUS_NO_MORE_FILES          0x80000006u
#define STATUS_INVALID_DEVICE_REQUEST 0xC0000010u
#define STATUS_END_OF_FILE            0xC0000011u
#define STATUS_NO_SUCH_FILE           0xC000000Fu
#define STATUS_ACCESS_DENIED          0xC0000022u
#define STATUS_BUFFER_TOO_SMALL       0xC0000023u
#define STATUS_OBJECT_NAME_INVALID    0xC0000033u
#define STATUS_OBJECT_NAME_NOT_FOUND  0xC0000034u
#define STATUS_OBJECT_NAME_COLLISION  0xC0000035u
#define STATUS_OBJECT_PATH_NOT_FOUND  0xC000003Au
#define STATUS_DELETE_PENDING         0xC0000056u
#define STATUS_SHARING_VIOLATION      0xC0000043u
#define STATUS_MEDIA_WRITE_PROTECTED  0xC00000A2u
#define STATUS_NO_MEDIA_IN_DEVICE     0xC0000013u
#define STATUS_FILE_IS_A_DIRECTORY    0xC00000BAu
#define STATUS_NOT_A_DIRECTORY        0xC0000103u
#define STATUS_DIRECTORY_NOT_EMPTY    0xC0000101u

#define FILE_SUPERSEDE    0
#define FILE_OPEN         1
#define FILE_CREATE       2
#define FILE_OPEN_IF      3
#define FILE_OVERWRITE    4
#define FILE_OVERWRITE_IF 5
#define FILE_DIRECTORY_FILE     0x01u
#define FILE_SYNCHRONOUS_IO     0x30u /* _ALERT 0x10, _NONALERT 0x20 */
#define FILE_NON_DIRECTORY_FILE 0x40u
#define FILE_NO_INTERMEDIATE_BUFFERING 0x08u
#define STATUS_PENDING          0x00000103u

/* OBJECT_ATTRIBUTES.RootDirectory pseudo-handles (ObDosDevicesDirectory). */
#define OB_DOS_DEVICES 0xFFFFFFFDu

#define FILE_ATTRIBUTE_READONLY  0x01u
#define FILE_ATTRIBUTE_DIRECTORY 0x10u
#define FILE_ATTRIBUTE_NORMAL    0x80u

#define DISC_TIME 0x01C0739BEB8F8000ull /* 2001-01-01 */

/* F_MBCOM: a Chihiro's media board communication area (\??\mbcom:), its
 * offsets the board's registers and mailboxes (arcade/chihiro.c); F_MBSYS
 * its storage (\??\mbsys:), kept in a file */
enum FileKind { F_DISC, F_HOST, F_VOLUME, F_LINK, F_MBCOM, F_MBSYS };
#define DEV_MBCOM (-3)
#define DEV_MBSYS (-4)
#define MBCOM_DEVICE "\\Device\\MediaBoard\\Partition1"
#define MBSYS_DEVICE "\\Device\\MediaBoard\\System"
struct DirEntry;

typedef struct NcFile {
    bool used;
    enum FileKind kind;
    char path[512];      /* canonical device path */
    NcDiscFile disc;     /* F_DISC */
    char host[512];      /* F_HOST: host path */
    int fd;              /* F_HOST files */
    bool is_dir;
    uint64_t pos;
    unsigned dir_next;   /* directory enumeration */
    char mask[128];
    int partition;       /* F_VOLUME: -1 disc, else partition number */
    /* Opened with an overwrite disposition: the old contents moved to a side
     * file outside the partitions, and the file itself is empty on the host
     * from the start, so the disk always holds what the guest sees. FATX
     * doesn't zero what a file grows back into: growing it again (SetEndOfFile,
     * a write past the end) brings the old bytes back in that range (Forza
     * trims its unpacked cabs so). The side file goes when the handle closes;
     * one a dead process left behind is swept at the next overwrite. */
    char old_path[320];  /* "" = none */
    uint64_t old_size;
    /* Share access, as IoCheckShareAccess keeps it (F_HOST files): the
     * reading, writing and deleting this handle was granted (SHARE_*), and
     * which of them it lets other handles have (its ShareAccess). 0 granted:
     * it takes no part (attributes only). */
    uint8_t share_granted, share_allowed;
    bool wrote;          /* written through this handle: synced when it closes */
    uint64_t wrote_ns;   /* the last time, in the guest's time (file_wrote) */
    /* its size as last read (file_size), good while g_size_gen is size_gen:
     * a read asked the host each time, a trip to the server from a network
     * folder (#770) */
    uint64_t size_cache;
    uint32_t size_gen;
    /* A directory's enumeration works on a snapshot taken when it starts:
     * XDeleteSaveGame deletes each file as the listing returns it, and a live
     * listing shifted under it and skipped every other file. */
    struct DirEntry *listing;
    unsigned nlisting;
    /* Opened without FILE_SYNCHRONOUS_IO_*: a read or write with an event or
     * APC (on the disc, any) that completes reports STATUS_PENDING, as the
     * Xbox's DMA disk and DVD transfers do, with its result in the
     * IoStatusBlock (io_finish); a write only with no_buffering. */
    bool async;
    /* The handle may change the file's data or size (its DesiredAccess has
     * FILE_WRITE_DATA / FILE_APPEND_DATA, GENERIC_WRITE / _ALL or
     * MAXIMUM_ALLOWED): writes and SetEndOfFile through one that can't are
     * refused, as the Xbox kernel refuses them (handle_can_write). */
    bool can_write;
    /* Deleted through this handle (FileDispositionInformation): the file
     * stays, as the Xbox's does, until the last handle on it closes. Sudeki
     * deletes its boot.baf with a handle on it still open: unlinked at
     * once, a savestate's copy of the drive left it out, and the state
     * couldn't reopen it. */
    bool del;
    /* Opened with FILE_NO_INTERMEDIATE_BUFFERING: its writes go to the disk
     * and pend (async). Without it they go through the file system's cache
     * and complete in the call, as on the Xbox: Breakdown copies an area to
     * its cache partition in 16 KiB overlapped writes and takes a write that
     * pends for a failed one; its copy stopped after the first, and the area
     * then loaded from a file of zeros (no room drawn, nor in cutscenes). */
    bool no_buffering;
} NcFile;

/* DesiredAccess bits that grant writing the data. */
#define ACCESS_WRITES (0x00000002u /* FILE_WRITE_DATA */ | 0x00000004u /* FILE_APPEND_DATA */ | \
                       0x40000000u /* GENERIC_WRITE */ | 0x10000000u /* GENERIC_ALL */ |       \
                       0x02000000u /* MAXIMUM_ALLOWED */)

/* The share bits (FILE_SHARE_READ, _WRITE, _DELETE) a DesiredAccess counts
 * for, as IoCheckShareAccess has them: reading or executing the data,
 * writing or appending it, deleting the file. */
#define SHARE_READ   1u
#define SHARE_WRITE  2u
#define SHARE_DELETE 4u

static uint8_t share_granted(uint32_t access)
{
    uint8_t g = 0;
    if (access & (0x00000001u /* FILE_READ_DATA */ | 0x00000020u /* FILE_EXECUTE */ | 0x80000000u /* GENERIC_READ */ |
                  0x20000000u /* GENERIC_EXECUTE */)) {
        g |= SHARE_READ;
    }
    if (access & (0x00000002u /* FILE_WRITE_DATA */ | 0x00000004u /* FILE_APPEND_DATA */ | 0x40000000u /* GENERIC_WRITE */)) {
        g |= SHARE_WRITE;
    }
    if (access & 0x00010000u /* DELETE */) {
        g |= SHARE_DELETE;
    }
    if (access & (0x10000000u /* GENERIC_ALL */ | 0x02000000u /* MAXIMUM_ALLOWED: all of it granted */)) {
        g |= SHARE_READ | SHARE_WRITE | SHARE_DELETE;
    }
    return g;
}

/* Open files at once: as many as the handle table's fixed part (a file's
 * slot isn't its handle: the object keeps it, FO_INDEX). Fatal Frame opens
 * most of its disc's 1821 files as it boots and keeps them open; at 1024 the
 * rest failed (insufficient resources), and the load waited for one
 * forever. Untouched slots cost nothing: a slot is cleared as it is taken
 * (file_new). */
#define MAX_FILES NC_HANDLES_FIXED
#define MAX_LINKS 64
/* FILE_OBJECT as the Xbox lays it out: Type +0, FsContext +8, Lock (a
 * KEVENT) +0x28, Event (a KEVENT, NC_FO_EVENT) +0x38; past its 0x48 bytes,
 * our file index, then the file system's control block FsContext points at.
 * XAPI's XGetFilePhysicalSortKey reads it by the volume's name: GDFX, the
 * start sector at +0; FATX, flags at +0 (bit 0: no key) and the first
 * cluster at +0x1C. */
#define FILE_OBJECT_SIZE 0x70u
#define FO_FSCONTEXT 0x08u
#define FO_LOCK 0x28u
#define FO_INDEX 0x48u
#define FO_FCB 0x4Cu
#define FCB_FATX_FLAGS 0x00u
#define FCB_FATX_CLUSTER 0x1Cu

static NcFile g_files[MAX_FILES];
/* past the last one of them used since the run or its state began: a walk
 * over the open files goes no further */
static int g_files_end;
/* Moved on by every write and size change of a hard disk file, on any
 * thread: the sizes the handles keep (NcFile.size_cache) are read again */
static uint32_t g_size_gen = 1;

static void sizes_changed(void)
{
    __atomic_add_fetch(&g_size_gen, 1, __ATOMIC_RELEASE);
}
/* Console timing: each open file's pages in the file system's cache, those
 * its last read from the drive brought in ([lo, hi), FS_PAGE pages). A read
 * inside them takes no drive time; not kept in states. */
#define FS_PAGE 4096u
static struct FsCache {
    uint64_t lo, hi;
} g_fs_cache[MAX_FILES];
/* Each open file's I/O completion port (FileCompletionInformation): its
 * object and key, where its reads and writes queue a packet as they
 * complete; in a state with the ports (PORT). */
static NcFilePort g_file_port[MAX_FILES];

NcFilePort *nc_io_file_port(unsigned i)
{
    return i < MAX_FILES ? &g_file_port[i] : NULL;
}

int nc_io_async_slot(NcKernel *k, uint32_t object)
{
    const uint32_t i = nc_vm_rd32(k->vm, object + FO_INDEX);
    return i < MAX_FILES && g_files[i].used && g_files[i].async ? (int)i : -1;
}

typedef struct NcLink {
    char name[64];
    char target[256];
} NcLink;

static NcLink g_links[MAX_LINKS];
/* The links a title may make for itself, there before it does (the console has
 * none till then): its own takes their place. Not in the states: titles make
 * them as they start. */
static bool g_link_ours[MAX_LINKS];
/* Kept for the process: the app sets it (nc_io_set_hdd_root), not a run. */
static char g_hdd_root[256] = "/data/local/tmp/native/hdd";

/* Sectors per cluster a partition was last formatted with (its FATX
 * superblock): one for each number a path can name (device_of: Partition0
 * to Partition9, the retail disk's six and a larger disk's F: and G:). With
 * six, a superblock written to Partition6 and up stored its cluster size
 * past the table. */
#define PART_NUMBERS 10
/* A memory unit in a controller (#533): \Device\MU_n, XAPI's name for it
 * (one for each slot), the folder mu beside the hard disk's (part_dir) and
 * this number past the partitions'. Only with mu=1 (NC_MU), as its USB
 * device is plugged in (dev/xmu.c): one unit, whichever n the title opens.
 * 8 MB, as FATX lays it out: the superblock and the FAT in the first 8 KB,
 * 511 clusters of 16 KB after them, one the root folder's. */
#define PART_MU PART_NUMBERS
#define MU_BYTES 0x800000ull
#define MU_CLUSTERS 511u
static uint32_t g_cluster_sectors[PART_NUMBERS + 1];
/* The retail hard disk's layout (8 GB, 512-byte sectors, E: last): partition
 * 0 is the config area, 1 the data drive (E:), 2 the system drive (C:), 3-5
 * the title cache drives. Offset and length per partition. */
static const uint64_t k_partitions[6][2] = {
    {0x00000000ull, 0x00080000ull},  {0xABE80000ull, 0x1312D6000ull}, {0x8CA80000ull, 0x1F400000ull},
    {0x00080000ull, 0x2EE00000ull}, {0x2EE80000ull, 0x2EE00000ull},  {0x5DC80000ull, 0x2EE00000ull},
};
/* E: as the retail disk has it, or larger (hdde=, #777): the console's 4.5
 * GiB fill up with downloaded content, its folder having no limit of its
 * own. The data drive is the disk's last partition, so the disk grows with
 * it; a larger E: reports what the host drive has free at most, as any. */
static uint64_t g_e_bytes = 0x1312D6000ull;

void nc_io_set_e_size(unsigned gib)
{
    const uint64_t b = (uint64_t)gib << 30;
    g_e_bytes = b > k_partitions[1][1] ? b : k_partitions[1][1];
}

static uint64_t part_bytes(int part)
{
    return part == 1 ? g_e_bytes : k_partitions[part][1];
}

static uint64_t hdd_bytes(void)
{
    return k_partitions[1][0] + g_e_bytes;
}
static bool g_trace_io; /* NC_TRACE_IO: every read */

static int g_mu_on = -1;    /* NC_MU, read once a run (a game's option) */

static bool mu_on(void)
{
    if (g_mu_on < 0) {
        const char *e = getenv("NC_MU");
        g_mu_on = e && atoi(e) != 0;
    }
    return g_mu_on;
}

/* The folder a partition's folder and its raw head are in: the hard disk's,
 * or the memory's for the cache drives' (X, Y and Z, the partitions 3 to 5:
 * core/memfs.h). */
const char *nc_io_part_root(int part)
{
    return part >= 3 && part <= 5 ? NC_MEM_ROOT : g_hdd_root;
}

/* A partition's folder (Partition<n> in the hard disk's), or the memory
 * unit's. */
static void part_dir(int part, char *out, size_t cap)
{
    if (part == PART_MU) {
        snprintf(out, cap, "%s/../mu", g_hdd_root);
    } else {
        snprintf(out, cap, "%s/Partition%d", nc_io_part_root(part), part);
    }
}

static void part_prescan(void);
static void part_forget(void);

void nc_io_set_hdd_root(const char *path)
{
#ifdef XBASED_UWP
    nc_io_raw_forget();
#endif
    snprintf(g_hdd_root, sizeof(g_hdd_root), "%s", path);
    part_forget();
    part_prescan();
}

const char *nc_io_hdd_root(void)
{
    return g_hdd_root;
}

/* ------------------------------------------------------------- strings */

static bool prefix_ci(const char *s, const char *p)
{
    for (; *p; s++, p++) {
        if (toupper((unsigned char)*s) != toupper((unsigned char)*p)) {
            return false;
        }
    }
    return true;
}

static void ansi(NcKernel *k, uint32_t str, char *out, size_t cap)
{
    out[0] = 0;
    if (!str) {
        return;
    }
    uint16_t len = *(uint16_t *)nc_vm_host(k->vm, str);
    uint32_t buf = nc_vm_rd32(k->vm, str + 4);
    if (len >= cap) {
        len = (uint16_t)(cap - 1);
    }
    memcpy(out, nc_vm_host(k->vm, buf), len);
    out[len] = 0;
}

static bool wildcard(const char *pat, const char *s)
{
    if (!*pat) {
        return !*s;
    }
    if (*pat == '*') {
        for (;; s++) {
            if (wildcard(pat + 1, s)) {
                return true;
            }
            if (!*s) {
                return false;
            }
        }
    }
    /* A dot followed only by stars also matches the end of a name without
     * one, as on the console: 50 Cent: Bulletproof finds its save data
     * (~P49E71C1B, no extension) with "~*.*", and a plain glob showed every
     * save as damaged. */
    if (*pat == '.' && !*s) {
        const char *q = pat + 1;
        while (*q == '*') {
            q++;
        }
        if (!*q) {
            return true;
        }
    }
    return *s && (*pat == '?' || toupper((unsigned char)*pat) == toupper((unsigned char)*s)) &&
           wildcard(pat + 1, s + 1);
}

/* ----------------------------------------------------------- namespace */

static int link_find(const char *name)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        if (g_links[i].name[0] && strcasecmp(g_links[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static bool link_set(const char *name, const char *target)
{
    int i = link_find(name);
    for (int j = 0; i < 0 && j < MAX_LINKS; j++) {
        if (!g_links[j].name[0]) {
            i = j;
        }
    }
    if (i < 0) {
        return false;
    }
    snprintf(g_links[i].name, sizeof(g_links[i].name), "%s", name);
    snprintf(g_links[i].target, sizeof(g_links[i].target), "%s", target);
    g_link_ours[i] = false;
    nc_log("xbased-native-io", "link %s -> %s", name, target);
    return true;
}

static void link_ours(const char *name, const char *target)
{
    link_set(name, target);
    const int i = link_find(name);
    if (i >= 0) {
        g_link_ours[i] = true;
    }
}

/* Canonical device path: '\' separators, no duplicate separators, '.' and
 * '..' folded, \??\ links resolved. */
static bool canon(const char *in, char *out, size_t cap)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", in);
    for (char *p = tmp; *p; p++) {
        if (*p == '/') {
            *p = '\\';
        }
    }
    if (prefix_ci(tmp, "\\??\\") && isalpha((unsigned char)tmp[4]) && tmp[5] == ':') {
        char name[8] = {'\\', '?', '?', '\\', (char)toupper((unsigned char)tmp[4]), ':', 0};
        int l = link_find(name);
        if (l < 0) {
            return false;
        }
        char joined[512];
        snprintf(joined, sizeof(joined), "%s\\%s", g_links[l].target, tmp + 6);
        snprintf(tmp, sizeof(tmp), "%s", joined);
    } else if (prefix_ci(tmp, "\\??\\")) {
        /* a longer link's name, any case, as the object manager takes it:
         * \??\CdRom0: (XAPI's own), which Xbox Music Mixer probes as
         * \??\CDROM0:\default.xbe, track01.cda and the like to see what disc
         * is in the drive; unresolved it found none and asked again */
        const char *comp = tmp + 4, *end = strchr(comp, '\\');
        const size_t n = end ? (size_t)(end - comp) : strlen(comp);
        char name[64];
        if (n && n < sizeof(name) - 4) {
            snprintf(name, sizeof(name), "\\??\\%.*s", (int)n, comp);
            const int l = link_find(name);
            if (l >= 0) {
                char joined[512];
                snprintf(joined, sizeof(joined), "%s%s", g_links[l].target, end ? end : "");
                snprintf(tmp, sizeof(tmp), "%s", joined);
            }
        }
    }
    /* Fold components. */
    char *parts[64], *save = NULL;
    int n = 0;
    for (char *tok = strtok_r(tmp, "\\", &save); tok; tok = strtok_r(NULL, "\\", &save)) {
        if (!strcmp(tok, ".")) {
            continue;
        }
        if (!strcmp(tok, "..")) {
            if (n) {
                n--;
            }
            continue;
        }
        if (n < 64) {
            parts[n++] = tok;
        }
    }
    size_t len = 0;
    out[0] = 0;
    for (int i = 0; i < n && len < cap - 2; i++) {
        len += (size_t)snprintf(out + len, cap - len, "\\%s", parts[i]);
    }
    if (!n) {
        snprintf(out, cap, "\\");
    }
    return true;
}

/* Which device a canonical path is on: -1 the disc, 0..9 a partition,
 * PART_MU the memory unit, DEV_MBCOM a Chihiro's media board communication
 * area, -2 unknown. rel receives the path inside the device ("" for its
 * root). */
static int device_of(const char *path, const char **rel)
{
    static const char cd[] = "\\Device\\CdRom0";
    static const char mb[] = MBCOM_DEVICE;
    if (nc_chihiro_on() && !strcasecmp(path, mb)) {
        *rel = path + sizeof(mb) - 1;
        return DEV_MBCOM;
    }
    static const char ms[] = MBSYS_DEVICE;
    if (nc_chihiro_on() && !strcasecmp(path, ms)) {
        *rel = path + sizeof(ms) - 1;
        return DEV_MBSYS;
    }
    static const char hd[] = "\\Device\\Harddisk0\\Partition";
    static const char mu[] = "\\Device\\MU_";
    if (prefix_ci(path, mu) && isdigit((unsigned char)path[sizeof(mu) - 1]) && mu_on()) {
        const char *p = path + sizeof(mu);
        if (*p && *p != '\\') {
            return -2;
        }
        *rel = p;
        return PART_MU;
    }
    if (prefix_ci(path, cd) && (!path[sizeof(cd) - 1] || path[sizeof(cd) - 1] == '\\')) {
        *rel = path + sizeof(cd) - 1;
        return -1;
    }
    if (prefix_ci(path, hd) && isdigit((unsigned char)path[sizeof(hd) - 1])) {
        const char *p = path + sizeof(hd) - 1;
        int part = *p - '0';
        p++;
        if (*p && *p != '\\') {
            return -2;
        }
        *rel = p;
        return part;
    }
    return -2;
}

static int host_path(int part, const char *rel, char *out, size_t cap);

bool nc_io_host_file(const char *xbox_path, char *out, size_t n)
{
    char path[512];
    const char *rel;
    if (!canon(xbox_path, path, sizeof(path))) {
        return false;
    }
    const int part = device_of(path, &rel);
    struct stat st;
    return part >= 1 && part <= 5 && *rel && host_path(part, rel, out, n) == 1 && nc_fs_stat(out, &st) == 0 &&
           S_ISREG(st.st_mode);
}

static bool has_fonts(const char *dir)
{
    DIR *d = opendir(dir);
    bool found = false;
    for (struct dirent *e; d && !found && (e = readdir(d));) {
        const size_t n = strlen(e->d_name);
        found = n > 4 && !strcasecmp(e->d_name + n - 4, ".xtf");
    }
    if (d) {
        closedir(d);
    }
    return found;
}

/* The Xbox dashboard on C: is one a disc's dashboard update can run on: xboxdash.xbe and its fonts, in C:\fonts or on
 * C: itself (the older ones). The update writes its screen with them and stops with an unhandled exception when there
 * are none: a stand-in or another program under the dashboard's name (reports 12-22, 12-23: Halo 2, Counter-Strike). */
bool nc_io_dashboard_whole(void)
{
    char host[512], fonts[600];
    if (!nc_io_host_file(NC_DASHBOARD_PATH, host, sizeof(host))) {
        return false;
    }
    char *s = strrchr(host, '/'), *b = strrchr(host, '\\');
    s = b > s ? b : s;
    if (!s) {
        return true;
    }
    *s = 0;
    snprintf(fonts, sizeof(fonts), "%s/fonts", host);
    return has_fonts(fonts) || has_fonts(host);
}

void nc_io_set_launch_dir(const char *dir)
{
    link_set("\\??\\D:", dir);
}

static bool mkdirs(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            nc_fs_mkdir(tmp);
            *p = '/';
        }
    }
    return nc_fs_mkdir(tmp) == 0 || errno == EEXIST;
}

/* The partitions' folders as made, once for each hard disk root (each open
 * made every folder of the path again, from a network folder a trip to the
 * server each, #770), and whether names in them are found whatever their
 * case: a query of a name then tells it's there or not without a listing. */
static struct {
    char made[PART_NUMBERS + 1][512];
    bool ci[PART_NUMBERS + 1];
} g_parts;

static void part_forget(void)
{
    memset(&g_parts, 0, sizeof(g_parts));
}

static void part_made(int part, const char *dir)
{
    if (part < 0 || part > PART_NUMBERS) {
        mkdirs(dir);
        return;
    }
    if (!strcmp(g_parts.made[part], dir) || !mkdirs(dir)) {
        return;
    }
    snprintf(g_parts.made[part], sizeof(g_parts.made[part]), "%s", dir);
    if (nc_mem_path(dir)) {
        g_parts.ci[part] = true;
        return;
    }
#if defined(_WIN32) && !defined(XBASED_UWP)
    /* the folder's own name in the other case found: its file system
     * ignores case (NTFS, a NAS's share as Windows shares are) */
    char up[512], real[512];
    snprintf(up, sizeof(up), "%s", dir);
    char *base = strrchr(up, '/');
    if (base && base[1]) {
        *base++ = 0;
        for (char *c = base; *c; c++) {
            *c = (char)(isupper((unsigned char)*c) ? tolower((unsigned char)*c) : toupper((unsigned char)*c));
        }
        g_parts.ci[part] = nc_find_entry(up, base, real, sizeof(real), NULL) == 1;
    }
#endif
}

/* Host path for a path inside partition part, matching existing names
 * case-insensitively (as the guest names them: host_name.h). Returns 1 if
 * it exists, 0 if only the last component is missing, -1 if a parent is
 * missing; *dir (if given) 1 for a folder, 0 a file, -1 not known. */
static int host_path_dir(int part, const char *rel, char *out, size_t cap, int *dir)
{
    if (dir) {
        *dir = -1;
    }
    part_dir(part, out, cap);
    size_t len = strlen(out);
    if (len >= cap - 1) {
        return -1;
    }
    part_made(part, out);
    const bool ci = part >= 0 && part <= PART_NUMBERS && g_parts.ci[part];
    (void)ci;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", rel);
    char *save = NULL;
    for (char *tok = strtok_r(tmp, "\\", &save); tok; tok = strtok_r(NULL, "\\", &save)) {
        const bool last = !save || !*save;
        const char *match = NULL;
        char guest[512], enc[512];
        nc_name_to_host(tok, enc, sizeof(enc));
        char real[512];
        NcMemInfo mi;
        const bool mem = nc_mem_path(out);
        bool scan = !mem;
        if (mem && nc_mem_find(out, enc, real, sizeof(real), &mi)) {
            match = real;
            if (last && dir) {
                *dir = mi.dir;
            }
        }
#if defined(_WIN32) && !defined(XBASED_UWP)
        /* the name itself asked for, one query, where a listing of the
         * whole folder took several and its every name (#770); a name found
         * as another one (a short 8.3 name), or not found where case counts
         * or with characters the host has as others (host_name.h), goes to
         * the listing still */
        NcEntryInfo ei;
        const int r = mem ? -1 : nc_find_entry(out, enc, real, sizeof(real), &ei);
        if (r == 1) {
            nc_name_from_host(real, guest, sizeof(guest));
            if (nc_name_same(guest, tok)) {
                match = real;
                scan = false;
                if (last && dir) {
                    *dir = ei.dir;
                }
            }
        } else if (r == 0 && ci && !strchr(enc, '=')) {
            scan = false;
        }
#endif
        DIR *d = scan ? opendir(out) : NULL;
        struct dirent *de;
        while (d && (de = readdir(d))) {
            nc_name_from_host(de->d_name, guest, sizeof(guest));
            if (nc_name_same(guest, tok)) {
                match = de->d_name;
                break;
            }
        }
        const size_t add = (size_t)snprintf(out + len, cap - len, "/%s", match ? match : enc);
        if (d) {
            closedir(d);
        }
        if (add >= cap - len) {
            /* longer than a host path is here: no such path. The length was
             * added all the same, and past cap the next component's room
             * (cap - len) wrapped: a path through folders deep enough on the
             * host wrote its next name past out, on the caller's stack. */
            out[len] = 0;
            return -1;
        }
        len += add;
        if (!match) {
            return last ? 0 : -1;
        }
    }
    return 1;
}

static int host_path(int part, const char *rel, char *out, size_t cap)
{
    return host_path_dir(part, rel, out, cap, NULL);
}

/* --------------------------------------------------------- file objects */

static NcFile *file_new(void)
{
    for (int i = 0; i < MAX_FILES; i++) {
        if (!g_files[i].used) {
            memset(&g_files[i], 0, sizeof(g_files[i]));
            g_fs_cache[i] = (struct FsCache){0};
            g_file_port[i] = (NcFilePort){0};
            g_files[i].used = true;
            g_files[i].fd = -1;
            g_files_end = i + 1 > g_files_end ? i + 1 : g_files_end;
            return &g_files[i];
        }
    }
    return NULL;
}

/* An open handle on the host file whose share access the new one's
 * (granted, allowed) conflicts with, or NULL: either wants what the other
 * doesn't share (IoCheckShareAccess). Mission: Impossible - Operation Surma
 * copies its levels to the Z: cache in the background, each copy's file
 * held open unshared until it is complete, and reads a level from the cache
 * only when it can open it: from the disc while its copy goes on. Opened
 * regardless, the copy's empty file was the level, a dirty-disc screen. */
static NcFile *share_conflict(const char *host, uint8_t granted, uint8_t allowed)
{
    if (!granted) {
        return NULL;
    }
    for (int i = 0; i < g_files_end; i++) {
        NcFile *o = &g_files[i];
        if (o->used && o->kind == F_HOST && !o->is_dir && o->share_granted && !strcmp(o->host, host) &&
            ((granted & ~o->share_allowed) || (o->share_granted & ~allowed))) {
            return o;
        }
    }
    return NULL;
}

/* Another open handle on the host file, or NULL; with del: one that
 * deleted it. */
static NcFile *file_other(const NcFile *nf, const char *host, bool del)
{
    for (int i = 0; i < g_files_end; i++) {
        NcFile *o = &g_files[i];
        if (o != nf && o->used && o->kind == F_HOST && !o->is_dir && (o->del || !del) &&
            !strcmp(o->host, host)) {
            return o;
        }
    }
    return NULL;
}

/* A disc file's start sector, as the GDFX control block holds it (what
 * XGetFilePhysicalSortKey returns). TOCA Race Driver 3's .big archives
 * (BIGF) keep, at +0x20 of their header, where they sat on the pressed disc
 * from default.xbe: the low 16 bits of the sector difference, bytes lo hi lo
 * hi, XORed with 538F5B39. Opening one, the title compares it with the two
 * sort keys, and on a rebuilt image (extract-xiso packs the files from
 * sector 265 on) none matched: it dropped the special event its World Tour
 * starts on, and entering World Tour read the empty slot (a fault at
 * 00016E14, the black screen). Such a file gets the sector it had on the
 * pressed disc instead: default.xbe's plus the difference. A disc laid out
 * as pressed gives the same number as its own sector; a file whose header
 * isn't that pattern keeps its sector. */
static uint32_t disc_sort_key(NcKernel *k, const NcFile *nf)
{
    const size_t n = strlen(nf->path);
    uint8_t h[0x24];
    NcDiscFile xbe;
    if (nf->is_dir || nf->disc.size < sizeof(h) || n < 4 || strcasecmp(nf->path + n - 4, ".big") ||
        !nc_disc_read(k->disc, &nf->disc, 0, h, sizeof(h)) || memcmp(h, "BIGF", 4)) {
        return nf->disc.sector;
    }
    const uint32_t e = (h[0x20] | h[0x21] << 8 | h[0x22] << 16 | (uint32_t)h[0x23] << 24) ^ 0x538F5B39u;
    if ((e >> 16) != (e & 0xFFFF) || !nc_disc_find(k->disc, "default.xbe", &xbe)) {
        return nf->disc.sector;
    }
    const uint32_t delta = (e >> 24) | ((e >> 16) & 0xFF) << 8;
    if (((nf->disc.sector - xbe.sector) & 0xFFFF) == delta) {
        return nf->disc.sector;
    }
    return xbe.sector + delta;
}

static uint32_t file_handle(NcKernel *k, NcFile *nf)
{
    uint32_t obj = nc_ob_create(k, nf->kind == F_LINK ? NC_OB_SYMLINK : NC_OB_FILE, FILE_OBJECT_SIZE);
    if (!obj) {
        return 0;
    }
    *(uint16_t *)nc_vm_host(k->vm, obj) = 5; /* IO_TYPE_FILE */
    nc_ke_init_event(k, obj + FO_LOCK, 1, false);
    /* signalled: the create's request completes on it, as NT's (IopParseDevice
     * makes it the create IRP's event), so a file is signalled from its open
     * until an I/O of its own starts. KOF Maximum Impact Maniax closes each
     * file waiting on it with no timeout till it is, a file it read nothing
     * from too: never signalled, it hung on a black screen at boot. */
    nc_ke_init_event(k, obj + NC_FO_EVENT, 0, true);
    nc_vm_wr32(k->vm, obj + FO_INDEX, (uint32_t)(nf - g_files));
    const uint32_t fcb = obj + FO_FCB;
    nc_vm_wr32(k->vm, obj + FO_FSCONTEXT, fcb);
    if (nf->kind == F_DISC) {
        nc_vm_wr32(k->vm, fcb, disc_sort_key(k, nf));
    } else if (nf->kind == F_HOST && !nf->is_dir) {
        /* Host files have no clusters: the inode orders them stably. */
        struct stat st;
        nc_vm_wr32(k->vm, fcb + FCB_FATX_CLUSTER, nc_fs_stat(nf->host, &st) == 0 ? (uint32_t)st.st_ino : 0);
    } else {
        nc_vm_wr32(k->vm, fcb + FCB_FATX_FLAGS, 1);
    }
    return nc_ob_handle(k, obj, nf->kind == F_LINK ? NC_OB_SYMLINK : NC_OB_FILE);
}

static NcFile *file_of(NcKernel *k, uint32_t handle)
{
    enum NcObType type;
    uint32_t obj = nc_ob_lookup(k, handle, &type);
    if (!obj || (type != NC_OB_FILE && type != NC_OB_SYMLINK)) {
        return NULL;
    }
    uint32_t i = nc_vm_rd32(k->vm, obj + FO_INDEX);
    return i < MAX_FILES && g_files[i].used ? &g_files[i] : NULL;
}

/* What the title wrote is on the disk soon after it closes the file, so an
 * app killed or hung later can't leave a half-written save: the closer
 * thread syncs it, closes it and drops its overwritten contents, in that
 * order. On the guest's CPU the sync took 10-110 ms per file with nothing
 * else running, interrupts included: Forza's frames came out late while it
 * wrote its caches and replays. Reopening the path meanwhile reads the same
 * data (the page cache). A full queue closes in place. */
typedef struct CloseJob {
    int fd;              /* -1: only old_path to remove */
    bool sync;           /* to the disk first (the saves' partitions; a cache drive's files aren't) */
    bool tree;           /* old_path a folder, removed whole (a cache drive formatted) */
    char path[64];       /* for the log */
    char old_path[320];
} CloseJob;

/* The queue grows as it must: a full one closed in place, on the guest's
 * CPU, and a sync on a slow drive (a USB hard disk, an SD card) held the
 * whole console for seconds while a game filled its cache. */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    CloseJob *q;
    unsigned cap, head, n;
    bool started;
    bool stop;           /* the run's end (nc_io_stop): the thread goes once the queue is done */
    bool drives;         /* ... and has the cache drives kept then (nc_io_cache_drives_end) */
    bool done;           /* it has gone (nc_io_closes_wait) */
    pthread_t thread;
} g_closer = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER};

static void remove_tree(const char *path, bool self);
static void drives_keep(void);

static void close_now(const CloseJob *j)
{
    if (j->fd >= 0) {
        if (j->sync && nc_fs_fsync(j->fd) != 0) {
            nc_log("xbased-native-io", "sync %s: %s", j->path, strerror(errno));
        }
        nc_fs_close(j->fd);
    }
    if (j->old_path[0]) {
        if (j->tree) {
            remove_tree(j->old_path, true);
        } else {
            nc_fs_unlink(j->old_path);
        }
    }
}

static void *closer_thread(void *arg)
{
    pthread_mutex_lock(&g_closer.mu);
    for (;;) {
        while (!g_closer.n && !g_closer.stop) {
            pthread_cond_wait(&g_closer.cv, &g_closer.mu);
        }
        if (!g_closer.n) {
            break;                      /* stopped, every close done */
        }
        const CloseJob j = g_closer.q[g_closer.head];
        g_closer.head = (g_closer.head + 1) % g_closer.cap;
        g_closer.n--;
        pthread_mutex_unlock(&g_closer.mu);
        close_now(&j);
        pthread_mutex_lock(&g_closer.mu);
    }
    while (g_closer.drives) {
        g_closer.drives = false;
        pthread_mutex_unlock(&g_closer.mu);
        drives_keep();
        pthread_mutex_lock(&g_closer.mu);
    }
    g_closer.done = true;
    pthread_cond_broadcast(&g_closer.cv);
    pthread_mutex_unlock(&g_closer.mu);
    return NULL;
}

/* The closes the last run's end left to the thread (nc_io_stop) all done, ms
 * at most (-1: however long): the next run starts after them, and xbased
 * closes after them. */
void nc_io_closes_wait(int ms)
{
    pthread_mutex_lock(&g_closer.mu);
    if (!g_closer.started || !g_closer.stop) {
        pthread_mutex_unlock(&g_closer.mu);
        return;                         /* (none, or a run's going on) */
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    while (!g_closer.done) {
        if (ms < 0) {
            pthread_cond_wait(&g_closer.cv, &g_closer.mu);
        } else if (pthread_cond_timedwait(&g_closer.cv, &g_closer.mu, &ts) != 0) {
            pthread_mutex_unlock(&g_closer.mu);
            return;
        }
    }
    pthread_mutex_unlock(&g_closer.mu);
    pthread_join(g_closer.thread, NULL);
    free(g_closer.q);
    g_closer.q = NULL;
    g_closer.cap = g_closer.head = g_closer.n = 0;
    g_closer.started = g_closer.stop = g_closer.done = false;
}

static int file_partition(const NcFile *nf);

static void closer_queue(const CloseJob *job)
{
    CloseJob j = *job;
    pthread_mutex_lock(&g_closer.mu);
    if (!g_closer.started && !g_closer.stop) {
        g_closer.started = pthread_create(&g_closer.thread, NULL, closer_thread, NULL) == 0;
    }
    if (g_closer.started && !g_closer.stop && g_closer.n == g_closer.cap) {
        const unsigned cap = g_closer.cap ? g_closer.cap * 2 : 64;
        CloseJob *q = malloc(sizeof(*q) * cap);
        if (q) {
            for (unsigned i = 0; i < g_closer.n; i++) {
                q[i] = g_closer.q[(g_closer.head + i) % g_closer.cap];
            }
            free(g_closer.q);
            g_closer.q = q;
            g_closer.cap = cap;
            g_closer.head = 0;
        }
    }
    const bool queued = g_closer.started && !g_closer.stop && g_closer.n < g_closer.cap;
    if (queued) {
        g_closer.q[(g_closer.head + g_closer.n++) % g_closer.cap] = j;
        pthread_cond_signal(&g_closer.cv);
    }
    pthread_mutex_unlock(&g_closer.mu);
    if (!queued) {
        close_now(&j);
    }
}

static void file_wrote(NcFile *nf)
{
    nf->wrote = true;
    nf->wrote_ns = nc_ke_now_ns();
}

/* A file the title wrote, closed: synced to the disk on the closer thread
 * first if it's on the saves' partitions. A cache drive's (X Y Z, the
 * partitions 3 to 5) isn't: the console wipes them as it likes, and a game
 * filling one (Project Gotham Racing 2's cars) synced file after file. */
static void close_later(const NcFile *nf)
{
    const int part = file_partition(nf);
    CloseJob j = {.fd = nf->fd, .sync = part < 3 || part > 5};
    snprintf(j.path, sizeof(j.path), "%s", nf->path);
    snprintf(j.old_path, sizeof(j.old_path), "%s", nf->old_path);
    if (nc_mem_path(nf->host)) {
        close_now(&j);          /* (nothing to wait for) */
    } else {
        closer_queue(&j);
    }
}

/* NtFlushBuffersFile: the same sync on the closer thread, of a duplicate of
 * the descriptor (the title may close the file meanwhile), in order with the
 * closes. On the guest's CPU it took up to 211 ms (Forza's saves in the
 * menus), nothing else running. */
static void flush_later(const NcFile *nf)
{
    if (nc_mem_path(nf->host)) {
        return;
    }
    NcFile d = *nf;
    d.fd = nc_fs_dup(nf->fd);
    if (d.fd < 0) {
        nc_fs_fsync(nf->fd);
        return;
    }
    d.old_path[0] = 0;          /* the overwritten contents go at the close */
    CloseJob j = {.fd = d.fd, .sync = true};
    snprintf(j.path, sizeof(j.path), "%s", nf->path);
    closer_queue(&j);
}

/* The hard disk's files changed since (a write, a create, a delete, a size or
 * a name set): a partition's use is scanned again at its next query
 * (part_used), else the last scan's stands */
static uint32_t g_hdd_gen = 1;

static void io_drain_file(NcKernel *k, unsigned i);
static int file_partition(const NcFile *nf);
static void part_used_drop(int part, uint64_t size);
static void part_used_none(int part);

void nc_io_close(NcKernel *k, uint32_t object)
{
    uint32_t i = nc_vm_rd32(k->vm, object + FO_INDEX);
    if (i < MAX_FILES && g_files[i].used) {
        io_drain_file(k, i);    /* its reads and writes in flight complete first */
        NcFile *nf = &g_files[i];
        if (nf->fd >= 0 && nf->wrote) {
            close_later(nf);
        } else {
            if (nf->fd >= 0) {
                nc_fs_close(nf->fd);
            }
            if (nf->old_path[0]) {
                nc_fs_unlink(nf->old_path);
            }
        }
        if (nf->del) {
            NcFile *o = file_other(nf, nf->host, false);
            if (o) {
                o->del = true;                      /* the last handle deletes it */
            } else {
                struct stat st;
                const bool had = nc_fs_stat(nf->host, &st) == 0;
                if (nc_fs_unlink(nf->host) == 0 && had) {
                    part_used_drop(file_partition(nf), (uint64_t)st.st_size);
                }
                g_hdd_gen++;
            }
        }
        free(nf->listing);
        nf->listing = NULL;
        nf->used = false;
        if (g_file_port[i].port) {
            nc_ob_dereference(k, g_file_port[i].port);
            g_file_port[i] = (NcFilePort){0};
        }
    }
}

/* pended_status: an overlapped request that pends reads STATUS_PENDING in
 * its IoStatusBlock until it completes, as the console's kernel leaves it:
 * XAPI's ReadFileEx doesn't set the OVERLAPPED itself, and a title that
 * checks it (HasOverlappedIoCompleted) and reuses it took the last read's
 * SUCCESS as this one done. The Nightmare Before Christmas: Oogie's Revenge
 * reads a level's packed file in 256 KiB blocks from threads that end at
 * once, one OVERLAPPED for all, and unpacked a block the drive hadn't read
 * yet: zeros, a fault past its tables as the first level loaded (#326). */
static void io_status(NcKernel *k, uint32_t iosb, uint32_t status, uint32_t info)
{
    if (iosb) {
        nc_vm_wr32(k->vm, iosb, status);
        nc_vm_wr32(k->vm, iosb + 4, info);
    }
}

/* The port an I/O call's completion goes to, or NULL: as NT's
 * IopCompleteRequest, an overlapped one on a file associated with a port,
 * with no APC routine and an ApcContext (XAPI passes the OVERLAPPED there,
 * NULL for an event handle with its low bit set). */
static const NcFilePort *file_port(NcKernel *k, const uint32_t *a)
{
    const NcFile *nf = a[2] || !a[3] ? NULL : file_of(k, a[0]);
    const NcFilePort *fp = nf ? &g_file_port[nf - g_files] : NULL;
    return fp && fp->port && nf->async ? fp : NULL;
}

/* An I/O call finished: a[] is (FileHandle, Event, ApcRoutine, ApcContext,
 * IoStatusBlock, ...), as NtReadFile and its siblings take it. The event is
 * set; the APC routine runs as ApcRoutine(ApcContext, IoStatusBlock, 0) when
 * the caller next waits alertably. */
static void complete(NcKernel *k, const uint32_t *a)
{
    if (a[1]) {
        uint32_t ev = nc_ob_lookup(k, a[1], NULL);
        if (ev) {
            nc_ke_set_event(k, ev);
        }
    } else {
        /* no event of its own: the file object's, which a wait on the file
         * handle waits for (cleared as an I/O starts, set as it completes:
         * ours complete at once) */
        enum NcObType type;
        const uint32_t fo = nc_ob_lookup(k, a[0], &type);
        if (fo && type == NC_OB_FILE) {
            nc_ke_set_event(k, fo + NC_FO_EVENT);
        }
    }
    if (a[2] && k->current) {
        const NcApc apc = {.normal = a[2], .ctx = a[3], .a1 = a[4], .a2 = 0};
        nc_apc_queue(k, k->current, &apc);
    }
    const NcFilePort *fp = file_port(k, a);
    if (fp && a[4]) {
        nc_ke_port_queue(k, fp->port, fp->key, a[3], nc_vm_rd32(k->vm, a[4]), nc_vm_rd32(k->vm, a[4] + 4));
    }
}

/* ------------------------------------------------------- the disc reader */

/* An overlapped disc read (NcFile.async) runs on the reader thread and the
 * call reports STATUS_PENDING at once, as the Xbox's DVD transfers do. Read
 * in place, one from the image on the SD card held the guest's CPU for
 * 10-70 ms, interrupts included: Dead or Alive 2 Ultimate streams during its
 * fights, and each read was a dropped frame. The kernel completes a read on
 * the guest's CPU (nc_io_poll): its IoStatusBlock, then its event (the file
 * object's without one of its own, cleared as the read starts, as NT does)
 * and its APC, queued to the thread that issued it. A full queue reads in
 * place. Overlapped reads of hard disk files go the same way (a duplicate
 * of the descriptor, closed when done): Forza streams its track from the Z:
 * cache during a race, 8-28 ms a read in place, a frame a vblank late now
 * and then. Long synchronous reads go there too, only their thread waiting
 * (NtReadFile, SYNC_LATER_MIN).
 *
 * The reader writes the buffer's physical pages through the RAM view, as a
 * device does: a page the GPU may still read (the HLE GPU's first-write
 * barrier) is waited for there, not on the guest's CPU (Forza's buffers
 * held it 10-19 ms that way, the read itself queued), and the write is
 * reported dirty when the read completes (nc_vm_dma).
 *
 * With console timing a read's bytes land as its drive time runs out, just
 * before it completes: the reader reads them ahead into a buffer of its
 * own (Reader.ahead) and moves them in then. Written at once, they were in
 * memory a whole drive time before the console's drive could have brought
 * them. Tony Hawk's Project 8 draws its loading picture into both frame
 * buffers, one a frame, then reads the loading clip over the picture's
 * memory: the GPU, waiting for the vblank between the two draws, drew the
 * second from the clip's bytes, and a band of noise crossed the loading
 * screen every other frame (#652). */
#define DISC_JOBS 64

/* Console timing (the app's setting, nc_io_set_device_time): a read takes at
 * least a quarter of the time the console's drives take at their best (the
 * whole of it made loads too slow), and the thread that asked waits it
 * out. At the host's speed a load ran without its
 * thread ever waiting, so the game's lower-priority threads didn't run
 * until it was done: Morrowind starts its loading screen's thread as a cell
 * load begins, and on the Xbox the thread sets up its first picture while
 * the load still reads. A load done first (a cell it held) found that
 * setup half done, asked the thread to end and waited for it, while the
 * thread waited for that request to clear: a freeze leaving a building.
 * So every synchronous read the file system's cache doesn't hold goes to
 * the reader, its caller waiting (NtReadFile), and the reader spends a
 * request's time plus the transfer at the drive's rate on each, one at a
 * time. NC_DEVTIME="disc_us,disc_kBps,hdd_us,hdd_kBps" (or the property
 * debug.xbased.devtime, read at boot) tunes the drives. */
static bool g_devtime;
static bool g_devtime_set;      /* the run's options chose (devtime=) */
static int g_devtime_title;     /* a title's own mode (nc_io_title_device_mode): over the options' */
static struct DevRate {
    uint32_t req_us, kbps;
} g_dev_disc = {125, 27600},    /* the DVD drive at 5x: 500 us, 6900 kB/s */
  g_dev_hdd = {50, 80000};      /* the hard disk: 200 us, 20000 kB/s */

/* mode 0 off, 1 a quarter of the drives' time, 2 the drives' own (devtime=) */
static void device_time(int mode)
{
    g_devtime = mode != 0;
    g_dev_disc = mode >= 2 ? (struct DevRate){500, 6900} : (struct DevRate){125, 27600};
    g_dev_hdd = mode >= 2 ? (struct DevRate){200, 20000} : (struct DevRate){50, 80000};
    const char *e = nc_devenv("NC_DEVTIME");
    char v[NC_PROP_VALUE_MAX];
    if (!e && hle_prop_get("debug.xbased.devtime", v) > 0) {
        e = v;
    }
    if (e) {
        sscanf(e, "%u,%u,%u,%u", &g_dev_disc.req_us, &g_dev_disc.kbps, &g_dev_hdd.req_us, &g_dev_hdd.kbps);
    }
    nc_log("xbased-native-io", "console timing %s: disc %u us + %u kB/s, hard disk %u us + %u kB/s",
           g_devtime ? "on" : "off", g_dev_disc.req_us, g_dev_disc.kbps, g_dev_hdd.req_us, g_dev_hdd.kbps);
}

void nc_io_set_device_time(int mode)
{
    g_devtime_set = true;
    device_time(g_devtime_title ? g_devtime_title : mode);  /* the options again (in-game menu): the title's stays */
}

/* The titles that need the drives' own time, whatever the run's options say
 * (a faster disc breaks them):
 * KotOR II's T3-M4 scene on Peragus (the fuel line blown) stays black at any
 * faster disc, as on an Xbox playing it from its hard disk (the players'
 * fix then: that part from the DVD). A quarter of the time wasn't enough.
 * Warrior Within's fall into the ship's hold (its first level) calls through
 * a freed object now and then when its data comes in sooner: from a
 * savestate before it, 5 of 26 loads ended in the title's fault with the
 * disc as fast as the PC reads, 16 of 20 at a quarter of the drive's time,
 * none of 24 at the drive's own. The Sands of Time and The Two Thrones,
 * on its engine, with it. */
int nc_io_title_device_mode(uint32_t title_id, const char *name)
{
    /* every edition: the id the US and PAL discs share, and the name */
    static const struct {
        uint32_t id;
        const char *name;   /* in the certificate's title, any case (NULL: the id only) */
    } k_titles[] = {
        {0x4C410014, "kotor ii"},       /* Star Wars: KotOR II - The Sith Lords */
        {0, "sith lords"},
        /* the Sands of Time trilogy, one engine (each certificate's title
         * starts so): Warrior Within US-059 (Kenshi no Kokoro, Japan, too),
         * The Sands of Time US-029 (USA, Europe), The Two Thrones US-088 */
        {0x5553003B, "prince of persia"},
        {0x5553001D, NULL},
        {0x55530058, NULL},
        /* Tony Hawk's Project 8 (USA, Europe): at a faster disc the loading
         * clip's reads land on the loading picture before it is drawn
         * (#652); the drive's seek too (g_dev_seek_us) */
        {0x4156005E, "project 8"},
    };
    char low[64] = "";
    for (unsigned i = 0; name && name[i] && i < sizeof(low) - 1; i++) {
        low[i] = (char)tolower((unsigned char)name[i]);
    }
    for (unsigned i = 0; i < sizeof(k_titles) / sizeof(k_titles[0]); i++) {
        if ((k_titles[i].id && k_titles[i].id == title_id) || (k_titles[i].name && strstr(low, k_titles[i].name))) {
            return 2;
        }
    }
    return 0;
}

/* The titles whose disc is fast unless their own settings say otherwise
 * (app/win_main.c game_options): Halo 2 formats its secondary cache drive
 * (N:) at every boot, as XMountSecondaryUtilityDrive always does, and copies
 * about 500 MB of maps there from the disc in the background; at the
 * drive's speed a mission started soon after boot waited minutes for it
 * (#517). */
bool nc_io_title_disc_fast(uint32_t title_id)
{
    return title_id == 0x4D530064;      /* Halo 2, every edition */
}

/* The drive's seek, for the titles that need it (nc_io_title_device_time):
 * a disc read that doesn't start where the drive's last one ended takes
 * this long more. The console's drive takes about a tenth of a second to
 * move to another place on the disc; the drive's time here has none (a
 * load would take seconds longer), and these titles get half of it, past
 * the flip a frame waits for with room to spare.
 * Tony Hawk's Project 8 draws its loading picture into its second frame
 * buffer behind the first one's flip, and meanwhile opens the loading clip
 * and reads its header: four small reads the file system's cache already
 * held went into the picture's memory at once, before the GPU drew the
 * second copy, and a thin line of noise lay near the bottom of every other
 * frame of the loading screen (#689, what #652's fix left). On the console
 * the header's first read waits for the seek, and the picture is drawn by
 * then. */
static uint32_t g_dev_seek_us;      /* 0: none */
static uint64_t g_disc_head;        /* the disc's byte after the drive's last read */

static uint32_t title_seek_us(uint32_t title_id, const char *name)
{
    char low[64] = "";
    for (unsigned i = 0; name && name[i] && i < sizeof(low) - 1; i++) {
        low[i] = (char)tolower((unsigned char)name[i]);
    }
    return title_id == 0x4156005E || strstr(low, "project 8") ? 50000 : 0;
}

void nc_io_title_device_time(uint32_t title_id, const char *name)
{
    const int mode = nc_io_title_device_mode(title_id, name);
    g_devtime_title = mode;
    g_dev_seek_us = mode ? title_seek_us(title_id, name) : 0;
    g_disc_head = 0;
    if (g_dev_seek_us) {
        nc_log("xbased-native-io", "console timing: the disc's seek %u ms for %08x", g_dev_seek_us / 1000, title_id);
    }
    if (!mode && !g_devtime_set) {
        device_time(2);     /* the options not saying: the console drive's time (1.0.80) */
    }
    if (mode) {
        nc_log("xbased-native-io", "console timing: the drives' own for %08x (%s)%s", title_id, name ? name : "",
               g_devtime_set ? ", over the options' disc speed" : "");
        device_time(mode);
    }
}

/* The drive's time for n bytes of nf, in microseconds. An overlapped read
 * always takes it, console timing or not (a synchronous one only with it,
 * NtReadFile): it lands a little later than the call, as on the Xbox, where
 * the drive is never done before the title looks. Total Immersion Racing
 * reads its first video's opening 80 KiB overlapped, creates the decoder's
 * textures and polls once (GetOverlappedResult without waiting) before it
 * makes the video's audio stream: done in 2 ms here, the poll found the
 * data, the first frame decoded into the buffer the decoder shares with the
 * track list, and the stream got a format of 0 channels (DirectSound
 * divided by its voice count, the emulator gone at the first logo). */
static uint32_t device_us(const NcFile *nf, uint64_t off, uint32_t n)
{
    const struct DevRate *r = nf->kind == F_DISC ? &g_dev_disc : &g_dev_hdd;
    uint32_t us = r->req_us + (r->kbps ? (uint32_t)((uint64_t)n * 1000 / r->kbps) : 0);
    if (g_dev_seek_us && g_devtime && nf->kind == F_DISC) {
        const uint64_t at = (uint64_t)nf->disc.sector * 2048u + off;
        us += at != g_disc_head ? g_dev_seek_us : 0;
        g_disc_head = at + n;
    }
    return us;
}

/* A read's buffer as guest virtual runs, filled in order: NtReadFile's one,
 * NtReadFileScatter's pages. */
typedef struct IoRun {
    uint32_t va, len;
} IoRun;

typedef struct DiscJob {
    const NcDisc *disc;
    NcDiscFile file;
    int fd;                  /* a hard disk file's (a duplicate), else -1 */
    uint64_t off;
    struct DmaSeg {
        uint8_t *host;       /* the RAM view's */
        uint32_t pa, len;
    } *seg;                  /* the buffer's physical runs */
    unsigned nseg;
    uint64_t gpu;            /* the GPU value to wait for first (nc_vm_dma.fence), or 0 */
    uint32_t va, n;
    uint32_t dev_us;         /* the drive's time for it (console timing), 0: none */
    uint32_t iosb, event, apc, apc_ctx;
    bool event_ref;          /* the event is a handle's object: referenced till it is set, as the
                                console's I/O manager keeps it (a title may close it meanwhile) */
    uint32_t port, port_key; /* its completion port's packet (file_port), port 0: none */
    NcThread *thread;
    uint32_t thread_id;      /* its id then: the slot may hold another thread by the end */
    bool sync;               /* a synchronous handle's: the thread waits for it (nc_ke_block) */
    bool write;              /* a hard disk file's write from the buffer (write_data), not a read */
    uint8_t *data;           /* a write's bytes, taken from the buffer when it was asked (write_snapshot) */
    uint64_t id;             /* its place on its drive (Reader.landed) */
    uint64_t seq;            /* an overlapped one's place among them all (io_complete_done), 0: a synchronous one */
    unsigned slot;           /* its file's slot (g_files), counted in g_file_jobs till it completes */
    bool ok;
    int err;
    char path[64]; /* for the log */
} DiscJob;

/* A drive's worker: the DVD drive's (disc reads), and the hard disk's
 * (its files' reads and writes), each on its own thread as the console's
 * two drives work side by side: a slow hard disk's writes (a USB drive, an
 * SD card) don't hold the disc's reads up, nor its drive time the writes. */
typedef struct Reader {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    DiscJob q[DISC_JOBS];    /* for the reader */
    unsigned head, n;
    DiscJob done[DISC_JOBS]; /* read, for the kernel to complete */
    unsigned ndone;
    unsigned busy;           /* queued, reading or done: at most DISC_JOBS */
    bool started;
    uint64_t next_id;        /* the ids its jobs get, in order */
    uint64_t landed;         /* the last job whose data moved */
    const DiscJob *cur;      /* the job moving its data (the reader's copy), till it landed, or
                                till its bytes read ahead are in memory */
    const uint8_t *ahead;    /* cur's bytes read ahead (console timing), not in memory yet: its
                                runs' in order, got of them read */
    uint32_t got;
    pthread_cond_t landed_cv;
    bool stop;               /* the run's end (nc_io_stop): the thread goes once its queue is done */
    pthread_t thread;
} Reader;

static Reader g_readers[2] = {{PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, .landed_cv = PTHREAD_COND_INITIALIZER},
                              {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, .landed_cv = PTHREAD_COND_INITIALIZER}};
static unsigned g_file_jobs[MAX_FILES];    /* each file's jobs queued and not yet completed (the guest CPU's) */
static uint64_t g_async_seq, g_async_done; /* overlapped jobs queued, and completed in that order (the guest CPU's) */
static bool g_io_hurry;      /* a savestate's drain, the run's end: no drive time left to wait (atomic) */
/* overlapped jobs done, held for those asked before them (io_complete_done;
 * the guest CPU's thread only) */
static DiscJob g_held[2 * DISC_JOBS];
static unsigned g_nheld;
static int g_disc_sync = -1;        /* NC_DISC_SYNC: every disc read in place, as before */
static int g_sync_in_place = -1;    /* NC_SYNC_IN_PLACE: synchronous reads in place, as before (A/B) */

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* A request's drive time, until due (mono_ns), in slices a savestate's drain
 * cuts short: the guest stands still then, and sees the read land as it goes
 * on. The next request waits for it too, as the drive's. */
static void drive_wait(uint64_t due)
{
    for (uint64_t now; !__atomic_load_n(&g_io_hurry, __ATOMIC_ACQUIRE) && (now = mono_ns()) < due;) {
        const uint64_t left = due - now;
        const struct timespec ts = {0, (long)(left < 1000000 ? left : 1000000)};
        nanosleep(&ts, NULL);
    }
}

static void *reader_thread(void *arg)
{
    Reader *const r = arg;
    /* the disc whose folders' tables are read while nothing is asked, from
     * its first read on: each was read on the guest's CPU at the first file
     * opened there, 13 ms and more a folder on a network one */
    const NcDisc *disc = NULL;
    bool walks = true;
    nc_disc_run_thread();
    pthread_mutex_lock(&r->mu);
    for (;;) {
        while (!r->n && !r->stop) {
            if (disc) {
                pthread_mutex_unlock(&r->mu);
                disc = nc_disc_folder_ahead(disc) ? disc : NULL;
                pthread_mutex_lock(&r->mu);
                continue;
            }
            pthread_cond_wait(&r->cv, &r->mu);
        }
        if (!r->n) {
            break;                      /* stopped, every job done */
        }
        DiscJob j = r->q[r->head];
        r->head = (r->head + 1) % DISC_JOBS;
        r->n--;
        r->cur = &j;
        pthread_mutex_unlock(&r->mu);
        if (walks && j.fd < 0) {
            disc = j.disc;
            walks = false;
        }
        const uint64_t due = mono_ns() + nc_speed_host((uint64_t)j.dev_us * 1000);
        /* console timing: the bytes read ahead, into memory once the drive's
         * time is out (no room: straight in, as without it). A buffer whose
         * pages lie apart, too: in one piece, as from a network folder each
         * piece is a trip of its own */
        uint32_t total = 0, got = 0;
        for (unsigned i = 0; i < j.nseg; i++) {
            total += j.seg[i].len;
        }
        uint8_t *ahead = (j.dev_us || j.nseg > 1) && !j.write && total ? malloc(total) : NULL;
        if (!ahead && j.gpu && nc_vm_dma.wait) {
            nc_vm_dma.wait(j.gpu);
        }
        errno = 0;
        j.ok = true;
        uint64_t o = j.off;
        if (j.write) {
            /* in one piece: a drive that writes each call through (a USB
             * disk) took one per page */
            j.ok = nc_fs_pwrite(j.fd, j.data, j.n, (int64_t)o) == (ssize_t)j.n;
            sizes_changed();
        }
        for (unsigned i = 0; !j.write && j.ok && i < j.nseg; i++) {
            if (__atomic_load_n(&r->stop, __ATOMIC_ACQUIRE)) {
                j.ok = false;           /* (the run is over: nobody's) */
                break;
            }
            const struct DmaSeg *g = &j.seg[i];
            uint8_t *to = ahead ? ahead : g->host;
            const uint32_t len = ahead ? total : g->len;
            j.ok = j.fd >= 0 ? nc_fs_pread(j.fd, to, len, (int64_t)o) == (ssize_t)len
                             : nc_disc_read_file(j.disc, &j.file, o, to, len);
            o += len;
            got += j.ok ? len : 0;
            if (ahead) {
                break;
            }
        }
        j.err = j.ok ? 0 : errno;
        free(j.data);
        j.data = NULL;
        pthread_mutex_lock(&r->mu);
        r->landed = j.id;
        r->cur = ahead ? &j : NULL;
        r->ahead = ahead;
        r->got = got;
        pthread_cond_broadcast(&r->landed_cv);
        pthread_mutex_unlock(&r->mu);
        if (j.dev_us) {
            drive_wait(due);
        }
        if (ahead) {
            if (j.gpu && nc_vm_dma.wait) {
                nc_vm_dma.wait(j.gpu);
            }
            /* (under the lock: a write's snapshot finds the bytes either
             * here or in memory, write_snapshot) */
            pthread_mutex_lock(&r->mu);
            for (unsigned i = 0, at = 0; i < j.nseg && at < got; i++) {
                memcpy(j.seg[i].host, ahead + at, j.seg[i].len);
                at += j.seg[i].len;
            }
            r->cur = NULL;
            r->ahead = NULL;
            pthread_mutex_unlock(&r->mu);
            free(ahead);
        }
        pthread_mutex_lock(&r->mu);
        r->done[r->ndone++] = j;
        pthread_mutex_unlock(&r->mu);
        nc_irq_post_work();
        pthread_mutex_lock(&r->mu);
    }
    pthread_mutex_unlock(&r->mu);
    return NULL;
}

/* The buffer's pages stay put while the reader thread writes them: a
 * contiguous allocation relocates virtual pages (vm.c), and a page copied
 * while the read went on lost what the reader wrote after the copy. Pinned
 * and unpinned on the guest's CPU, where relocation runs. */
static void pin_buffer(NcKernel *k, const DiscJob *j, int lock)
{
    for (unsigned i = 0; i < j->nseg; i++) {
        const uint32_t pa = j->seg[i].pa, end = pa + j->seg[i].len;
        for (uint32_t p = pa & ~(NC_PAGE - 1); p < end; p += NC_PAGE) {
            nc_vm_pin(k->vm, p, false, lock);
        }
    }
}

/* Two jobs' buffers share a byte of RAM. */
static bool segs_overlap(const struct DmaSeg *a, unsigned na, const struct DmaSeg *b, unsigned nb)
{
    for (unsigned i = 0; i < na; i++) {
        for (unsigned m = 0; m < nb; m++) {
            if (a[i].pa < b[m].pa + b[m].len && b[m].pa < a[i].pa + a[i].len) {
                return true;
            }
        }
    }
    return false;
}

/* The reads a drive was asked for before now into any of these pages, landed
 * (in the guest CPU's thread, a moment: no drive time). */
static void reads_landed(Reader *r, const struct DmaSeg *seg, unsigned nseg)
{
    pthread_mutex_lock(&r->mu);
    uint64_t last = 0;
    if (r->cur && !r->cur->write && segs_overlap(seg, nseg, r->cur->seg, r->cur->nseg)) {
        last = r->cur->id;
    }
    for (unsigned i = 0; i < r->n; i++) {
        const DiscJob *q = &r->q[(r->head + i) % DISC_JOBS];
        if (!q->write && q->id > last && segs_overlap(seg, nseg, q->seg, q->nseg)) {
            last = q->id;
        }
    }
    while (r->landed < last) {
        pthread_cond_wait(&r->landed_cv, &r->mu);
    }
    pthread_mutex_unlock(&r->mu);
}

/* A write's bytes, taken from its buffer as it is asked for: the console's
 * drive moves them from those physical pages, which nothing else gets till
 * the title frees and the memory manager hands them out again, by then long
 * written. Here the hard disk's thread read the buffer later, when the
 * title might have it for something else already. Rally Fusion: Race of
 * Champions copies its level packs from the disc to the cache drive with
 * an overlapped write it never waits for: it frees the 9 MiB buffer at once
 * and allocates the next pack's there; the copy kept what the buffer held
 * by then from 0x7d7000 on, and the first race's load decompressed that
 * past its buffer (#584). The reads asked before it into those pages land
 * first, as the console's channel serves them in order. */
static uint8_t *write_snapshot(DiscJob *j)
{
    for (unsigned d = 0; d < 2; d++) {
        reads_landed(&g_readers[d], j->seg, j->nseg);
    }
    if (j->gpu && nc_vm_dma.wait) {
        nc_vm_dma.wait(j->gpu);
        j->gpu = 0;
    }
    uint8_t *data = malloc(j->n ? j->n : 1);
    /* a read landed but still ahead (console timing, Reader.ahead) has its
     * bytes there, not in memory yet: taken from there, the drive's time not
     * waited out (the drives' locks held, so none moves in meanwhile) */
    pthread_mutex_lock(&g_readers[0].mu);
    pthread_mutex_lock(&g_readers[1].mu);
    uint32_t at = 0;
    for (unsigned i = 0; data && i < j->nseg; i++) {
        memcpy(data + at, j->seg[i].host, j->seg[i].len);
        at += j->seg[i].len;
    }
    for (unsigned d = 0; data && d < 2; d++) {
        const Reader *r = &g_readers[d];
        if (!r->ahead || !r->cur) {
            continue;
        }
        for (unsigned i = 0, wat = 0; i < j->nseg; wat += j->seg[i].len, i++) {
            const struct DmaSeg *w = &j->seg[i];
            for (unsigned m = 0, rat = 0; m < r->cur->nseg && rat < r->got; rat += r->cur->seg[m].len, m++) {
                const struct DmaSeg *g = &r->cur->seg[m];
                const uint32_t lo = w->pa > g->pa ? w->pa : g->pa;
                const uint32_t hi = w->pa + w->len < g->pa + g->len ? w->pa + w->len : g->pa + g->len;
                if (lo < hi) {
                    memcpy(data + wat + (lo - w->pa), r->ahead + rat + (lo - g->pa), hi - lo);
                }
            }
        }
    }
    pthread_mutex_unlock(&g_readers[1].mu);
    pthread_mutex_unlock(&g_readers[0].mu);
    return data;
}

/* Queues a read of n bytes at off into the buffer's runs (resident and
 * writable); false when it must happen in place. sync: the calling thread
 * waits for it, every other one runs on. dev_us: the drive's time for it. */
static bool disc_read_later(NcKernel *k, const NcFile *nf, const uint32_t *a, const IoRun *run, unsigned nrun,
                            uint64_t off, uint32_t n, bool sync, uint32_t dev_us, bool write)
{
    if (g_disc_sync < 0) {
        g_disc_sync = nc_devenv("NC_DISC_SYNC") != NULL;
    }
    if (g_disc_sync) {
        return false;
    }
    uint32_t event = 0;
    if (a[1]) {
        event = nc_ob_lookup(k, a[1], NULL);
        if (!event) {
            return false;
        }
    } else {
        enum NcObType type;
        const uint32_t fo = nc_ob_lookup(k, a[0], &type);
        if (fo && type == NC_OB_FILE) {
            event = fo + NC_FO_EVENT;
        }
    }
    DiscJob j = {.disc = k->disc, .file = nf->disc, .fd = -1, .off = off, .va = run[0].va, .n = n,
                 .dev_us = dev_us, .iosb = a[4], .event = event, .event_ref = a[1] != 0, .apc = a[2],
                 .apc_ctx = a[3],
                 .thread = k->current, .thread_id = k->current ? k->current->id : 0, .sync = sync,
                 .write = write, .slot = (unsigned)(nf - g_files)};
    snprintf(j.path, sizeof(j.path), "%s", nf->path);
    const NcFilePort *fp = file_port(k, a);
    if (fp) {
        j.port = fp->port;
        j.port_key = fp->key;
    }
    size_t segs = 0;
    for (unsigned r = 0; r < nrun; r++) {
        segs += run[r].len / NC_PAGE + 2;
    }
    j.seg = malloc(sizeof(*j.seg) * segs);
    if (!j.seg) {
        return false;
    }
    for (unsigned r = 0; r < nrun; r++) {
        for (uint32_t va = run[r].va, left = run[r].len; left;) {
            const uint32_t room = NC_PAGE - (va & (NC_PAGE - 1)), chunk = left < room ? left : room;
            const uint32_t pa = nc_vm_phys(k->vm, va);
            if (pa == UINT32_MAX || (uint64_t)pa + chunk > k->vm->phys_end) {
                free(j.seg);
                return false;               /* not all RAM: in place */
            }
            struct DmaSeg *last = j.nseg ? &j.seg[j.nseg - 1] : NULL;
            if (last && last->pa + last->len == pa) {
                last->len += chunk;
            } else {
                j.seg[j.nseg++] = (struct DmaSeg){k->vm->phys + pa, pa, chunk};
            }
            va += chunk;
            left -= chunk;
        }
    }
    if (nf->kind == F_HOST && (j.fd = nc_fs_dup(nf->fd)) < 0) {
        free(j.seg);
        return false;
    }
    for (unsigned i = 0; nc_vm_dma.fence && i < j.nseg; i++) {
        const uint64_t v = nc_vm_dma.fence(j.seg[i].pa, j.seg[i].len);
        j.gpu = v > j.gpu ? v : j.gpu;
    }
    if (write && !(j.data = write_snapshot(&j))) {
        nc_fs_close(j.fd);
        free(j.seg);
        return false;
    }
    Reader *const r = &g_readers[j.fd >= 0];
    pthread_mutex_lock(&r->mu);
    if (!r->started && !r->stop) {
        r->started = pthread_create(&r->thread, NULL, reader_thread, r) == 0;
    }
    const bool queued = r->started && r->busy < DISC_JOBS;
    if (queued) {
        if (j.event_ref) {
            nc_ob_reference(k, event);
        }
        g_file_jobs[j.slot]++;
        pin_buffer(k, &j, 1);
        j.seq = sync ? 0 : ++g_async_seq;
        j.id = ++r->next_id;
        r->q[(r->head + r->n++) % DISC_JOBS] = j;
        r->busy++;
        pthread_cond_signal(&r->cv);
    }
    pthread_mutex_unlock(&r->mu);
    if (!queued) {
        if (j.fd >= 0) {
            nc_fs_close(j.fd);
        }
        free(j.seg);
        free(j.data);
    }
    if (queued && event) {
        nc_ke_clear_event(k, event);
    }
    return queued;
}

static void disc_read_done(NcKernel *k, const DiscJob *j)
{
    if (j->slot < MAX_FILES && g_file_jobs[j->slot]) {
        g_file_jobs[j->slot]--;
    }
    pin_buffer(k, j, -1);
    const bool ok = j->ok;
    const int err = j->err;
    for (unsigned i = 0; !j->write && i < j->nseg; i++) {
        if (nc_vm_dma.wrote) {
            nc_vm_dma.wrote(j->seg[i].pa, j->seg[i].len);    /* what a guest store would mark */
        }
    }
    free(j->seg);
    if (j->fd >= 0) {
        nc_fs_close(j->fd);
    }
    uint32_t st = NC_STATUS_SUCCESS, n = j->n;
    if (!ok) {
        nc_log("xbased-native-io", "%s %s +%llx (%u) %s %08x failed: %s", j->write ? "write" : "read", j->path,
               (unsigned long long)j->off, j->n, j->write ? "from" : "into", j->va, strerror(err));
        st = j->write ? 0xC000007Fu /* STATUS_DISK_FULL */ : 0xC000009Cu; /* STATUS_DEVICE_DATA_ERROR */
        n = 0;
    }
    io_status(k, j->iosb, st, n);
    if (j->event) {
        nc_ke_set_event(k, j->event);
    }
    if (j->event_ref) {
        nc_ob_dereference(k, j->event);
    }
    if (j->sync && j->thread && j->thread->id == j->thread_id && j->thread->state == NC_T_WAITING) {
        nc_ke_wake(k, j->thread, st);   /* its NtReadFile returns now */
    }
    if (j->apc && j->thread && j->thread->id == j->thread_id && j->thread->state != NC_T_FREE &&
        j->thread->state != NC_T_TERMINATED) {
        const NcApc apc = {.normal = j->apc, .ctx = j->apc_ctx, .a1 = j->iosb, .a2 = 0};
        nc_apc_queue(k, j->thread, &apc);
    }
    if (j->port) {
        nc_ke_port_queue(k, j->port, j->port_key, j->apc_ctx, st, n);
    }
}

/* The jobs the drives finished, completed: their IoStatusBlocks, events,
 * APCs, waiting threads. done: room for DISC_JOBS.
 *
 * Overlapped ones complete in the order they were asked for, the two
 * drives' together: the console's DVD drive and hard disk share one IDE
 * channel, which serves one request at a time, in turn. Here each drive
 * has its own thread, and a request one finishes waits (held) for those
 * asked before it on the other. Psychonauts' first boot unpacks its data
 * to the cache drive on a worker that waits (alertably, with no timeout)
 * for its reads' and writes' completion routines, and steps the copy at
 * each one: it reads ahead from the disc and writes its last blocks after
 * the last read, whose completion the console's channel delivers before
 * theirs. With the hard disk on its own, a disc slower than the PC's
 * writes (a slow drive under the image, or console timing at 2.5 MB/s
 * here) had those writes done first; the last read's routine was then the
 * last one, the step it woke left the last block's write for a later
 * step, and nothing woke the worker again: the title stood on its logo
 * with the copy 112640 bytes short (#360; 0 of 3 boots got past it at
 * 2.5 MB/s, 3 of 3 in order). */
static void io_complete_done(NcKernel *k, DiscJob *done)
{
    bool more = false;
    for (unsigned d = 0; d < 2; d++) {
        Reader *const r = &g_readers[d];
        pthread_mutex_lock(&r->mu);
        const unsigned n = r->ndone;
        memcpy(done, r->done, n * sizeof(done[0]));
        r->ndone = 0;
        r->busy -= n;
        pthread_mutex_unlock(&r->mu);
        for (unsigned i = 0; i < n; i++) {
            if (!done[i].seq) {
                disc_read_done(k, &done[i]);
            } else if (g_nheld < sizeof(g_held) / sizeof(g_held[0])) {
                g_held[g_nheld++] = done[i];
                more = true;
            } else {
                disc_read_done(k, &done[i]);    /* (can't be: a drive holds DISC_JOBS at most) */
            }
        }
    }
    while (more) {
        more = false;
        for (unsigned i = 0; i < g_nheld; i++) {
            if (g_held[i].seq <= g_async_done + 1) {
                const DiscJob j = g_held[i];
                g_held[i] = g_held[--g_nheld];
                g_async_done = j.seq > g_async_done ? j.seq : g_async_done;
                disc_read_done(k, &j);
                more = true;
                break;
            }
        }
    }
}

void nc_io_poll(NcKernel *k)
{
    if (!nc_irq_take_work()) {
        return;
    }
    static DiscJob done[DISC_JOBS]; /* the guest CPU's thread only */
    io_complete_done(k, done);
}

/* A file's last handle closes with its reads and writes still in flight:
 * they complete before it goes, as the console's do by then. Oddworld:
 * Stranger's Wrath writes a 512-byte file overlapped and unbuffered, its
 * OVERLAPPED on the stack, and closes it at once without waiting; the
 * write's IoStatusBlock, completed later, landed where the stack then held
 * a saved EBP and a return address, and the thread returned to 0x200 (the
 * byte count) as New Game began (#208). In the guest CPU's thread, which
 * waits here: a moment, on any drive. */
static void io_drain_file(NcKernel *k, unsigned i)
{
    if (!g_file_jobs[i]) {
        return;
    }
    static DiscJob done[DISC_JOBS];
    const uint64_t t0 = mono_ns();
    while (g_file_jobs[i] && mono_ns() - t0 < 10000000000ull) {
        io_complete_done(k, done);
        if (g_file_jobs[i]) {
            usleep(200);
        }
    }
    if (g_file_jobs[i]) {
        nc_log("xbased-native-io", "%s closed with %u requests still in flight after 10 s", g_files[i].path,
               g_file_jobs[i]);
        g_file_jobs[i] = 0;
    }
}

/* This run goes and the next one starts in its place (a title's relaunch, a
 * state loaded; on Windows the two side by side till the next one draws).
 * Every file of the title's is let go of first, as the console's reboot
 * does: the drives' reads and writes finished, then each file closed as
 * the title's close does (written, synced on the saves' partitions, its
 * overwritten contents gone). Kept open here, the next run couldn't empty
 * or overwrite them. Fable reloading after a death formats its cache drive
 * and makes its PageFile.bin again. On a drive that keeps a deleted file's
 * name till its last handle goes (no POSIX deletes: exFAT, FAT32) the name
 * stayed, delete pending, the new file couldn't be made (Permission denied)
 * and the game stopped on a black screen (#740). The guest is stopped or
 * paused for good by then: nothing of it runs after. */
static unsigned files_let_go(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < MAX_FILES; i++) {
        NcFile *nf = &g_files[i];
        if (nf->used && nf->kind == F_HOST && (nf->fd >= 0 || nf->old_path[0])) {
            close_later(nf);
            nf->fd = -1;
            nf->old_path[0] = 0;
            n++;
        }
    }
    return n;
}

/* ---------------------------------------------------------------- open */

static void remove_tree(const char *path, bool self);

/* side files a dead process left were swept (or kept: a savestate's files
 * use theirs) */
static bool g_swept;

/* The logs a run makes only a few of (each run logs as a fresh process did:
 * nc_io_end): opens of the wrong kind (directory or not), of unknown
 * devices, of empty files taken for folders; writes refused; listings with
 * no match; controls not known (each code once). */
static struct {
    unsigned dir_mismatch, unknown_device, lost_folder, refused_write, no_match;
    uint32_t control[16];
} g_io_logs;

/* Moves an overwritten file's old contents to <hdd>/.overwrite (NcFile.old_path),
 * outside every partition, or the memory's for a cache drive's file. The first
 * time in a run, side files a dead process left there go. */
static bool set_aside(const char *host, char *old_path, size_t len)
{
    static unsigned serial;     /* kept for the process: names unique over its runs, as the pid between processes */
    const bool mem = nc_mem_path(host);
    char dir[300];
    snprintf(dir, sizeof(dir), "%s/.overwrite", mem ? NC_MEM_ROOT : g_hdd_root);
    if (!g_swept && !mem) {
        remove_tree(dir, false);
        g_swept = true;
    }
    nc_fs_mkdir(dir);
    snprintf(old_path, len, "%s/%u-%u", dir, (unsigned)getpid(), ++serial);
    if (nc_fs_rename(host, old_path) != 0) {
        nc_log("xbased-native-io", "overwrite %s: keeping its old bytes failed: %s", host, strerror(errno));
        return false;
    }
    return true;
}

/* An overwritten file grown from empty over all its old contents: the side
 * file is what it holds now, put back in its place rather than copied into
 * it (GTA San Andreas grows its 682 MB cache file so at each start, 5.6 s of
 * copying on the Xbox's USB drive). Not with another handle on the file or
 * I/O of its in flight. */
static bool regrow_whole(NcFile *nf, uint64_t to)
{
    const size_t i = (size_t)(nf - g_files);
    if (nf->fd < 0 || to < nf->old_size || (i < MAX_FILES && g_file_jobs[i]) || file_other(nf, nf->host, false)) {
        return false;
    }
    nc_fs_close(nf->fd);
    const bool back = nc_fs_rename(nf->old_path, nf->host) == 0;
    nf->fd = nc_fs_open(nf->host, O_RDWR | O_CLOEXEC);
    if (!back) {
        return false;       /* (the empty file kept: copied into instead) */
    }
    nf->old_path[0] = 0;
    nf->old_size = 0;
    if (nf->fd < 0 || nc_fs_ftruncate(nf->fd, (int64_t)to) != 0) {
        nc_log("xbased-native-io", "%s grown back over its old contents: %s", nf->path, strerror(errno));
    }
    sizes_changed();
    return true;
}

/* An overwritten file growing into [from, to): FATX shows what its clusters
 * held, the old contents (NcFile.old_path). */
static void regrow(NcFile *nf, uint64_t from, uint64_t to)
{
    if (!nf->old_path[0] || from >= nf->old_size) {
        return;
    }
#ifdef XBASED_UWP
    const bool whole = from == 0;
#else
    const bool whole = from == 0 && nc_mem_path(nf->host);
#endif
    if (whole && regrow_whole(nf, to)) {
        return;
    }
    to = to < nf->old_size ? to : nf->old_size;
    const int old = nc_fs_open(nf->old_path, O_RDONLY | O_CLOEXEC);
    if (old < 0) {
        return;
    }
    static uint8_t buf[1u << 16];
    for (uint64_t o = from; o < to;) {
        const size_t want = to - o < sizeof(buf) ? (size_t)(to - o) : sizeof(buf);
        const ssize_t r = nc_fs_pread(old, buf, want, (int64_t)o);
        if (r <= 0 || nc_fs_pwrite(nf->fd, buf, (size_t)r, (int64_t)o) != r) {
            break;
        }
        o += (uint64_t)r;
    }
    sizes_changed();
    nc_fs_close(old);
}

/* name relative to a RootDirectory (ObjectAttributes, a rename's): \?? for
 * XAPI's DOS paths ("D:\x"), else an open directory's path. False when the
 * handle isn't a file's. */
static bool resolve_name(NcKernel *k, uint32_t root, char *name, size_t cap)
{
    char joined[1024];
    if (root == OB_DOS_DEVICES) {
        snprintf(joined, sizeof(joined), "\\??\\%s", name);
    } else if (root) {
        const NcFile *rf = file_of(k, root);
        if (!rf) {
            return false;
        }
        snprintf(joined, sizeof(joined), "%s\\%s", rf->path, name);
    } else {
        return true;
    }
    snprintf(name, cap, "%s", joined);
    return true;
}

/* A disc entry that is an empty file with no extension in its name: the
 * empty folder an image rebuilt from extracted files (an .xiso) wrote as an
 * empty file. It is taken for the empty folder it was, as a folder's
 * attributes, opens and listings answer; a file open (FILE_NON_DIRECTORY_FILE,
 * what CreateFile asks) still opens the empty file. Marvel vs. Capcom 2's
 * common .xiso has Media\sounds so: DirectMusic's loader, given it as its
 * search folder, failed, the game's sound setup stopped before it set up a
 * lock its main loop takes, and the game hung at a black screen (#431).
 * Rayman 3's (World\Sound\French and four more) and Need for Speed
 * Underground's (NIS, MARKERS) are the same; the empty files with an
 * extension the census of our discs found are files (Loading.ini,
 * Dummy.txt, logs). */
static bool disc_lost_folder(const char *name, uint32_t size, uint8_t attr)
{
    return !(attr & 0x10) && !size && name[0] && !strchr(name, '.');
}

static const char *last_name(const char *rel)
{
    const char *s = strrchr(rel, '\\');
    return s ? s + 1 : rel;
}

/* An open whose FILE_DIRECTORY_FILE / FILE_NON_DIRECTORY_FILE doesn't fit
 * what the path is: logged (the first 20), as the title may retry it. */
static uint32_t dir_mismatch(const char *path, uint32_t options, uint32_t st)
{
    if (g_io_logs.dir_mismatch++ < 20) {
        nc_log("xbased-native-io", "open %s (options %x): %s", path, options,
               st == STATUS_FILE_IS_A_DIRECTORY ? "a directory" : "not a directory");
    }
    return st;
}

/* Whether a name is a drive's by itself, with no "\" after it
 * ("\Device\Harddisk0\Partition5", or "\??\Z:" linked to that): the volume,
 * not the folder at its root. FATX and the disc's file system, asked for a
 * folder there (FILE_DIRECTORY_FILE), answer STATUS_NOT_A_DIRECTORY (read in
 * the 4627 kernel; xemu runs it so). A link to a folder ("\??\T:"), or to a
 * drive with its "\", is that folder's. XGetDiskSectorSize("Z:") fails for
 * it, and MechAssault 2 then reads its files 16 KB at a time from places of
 * 16 KB, where a file's end always falls; told 512 bytes it began anywhere,
 * and the read over the end of the fifth mission's file came short: the
 * game's bad disc screen (#363). */
static bool names_volume(const char *name)
{
    if (prefix_ci(name, "\\??\\")) {
        const int l = strpbrk(name + 4, "\\/") ? -1 : link_find(name);
        if (l < 0) {
            return false;
        }
        name = g_links[l].target;
    }
    const size_t n = strlen(name);
    char path[512];
    const char *rel;
    if (!n || name[n - 1] == '\\' || name[n - 1] == '/' || !canon(name, path, sizeof(path))) {
        return false;
    }
    const int dev = device_of(path, &rel);
    return (dev == -1 || dev > 0) && !*rel;
}

/* Opens (and creates) a file for NtCreateFile/NtOpenFile. Returns the status;
 * *info receives the IoStatusBlock information. */
static uint32_t do_open(NcKernel *k, uint32_t access, uint32_t share, uint32_t attrs, uint32_t disposition,
                        uint32_t options, uint32_t *handle, uint32_t *info)
{
    char name[512], path[512];
    ansi(k, nc_vm_rd32(k->vm, attrs + 4), name, sizeof(name));
    const uint32_t root = nc_vm_rd32(k->vm, attrs);
    if (!resolve_name(k, root, name, sizeof(name))) {
        nc_log("xbased-native-io", "open %s relative to handle %08x: not a directory handle", name, root);
        return NC_STATUS_INVALID_HANDLE;
    }
    if (!canon(name, path, sizeof(path))) {
        nc_log("xbased-native-io", "open %s: no such drive", name);
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }
    const char *rel;
    const int dev = device_of(path, &rel);
    *info = 5; /* FILE_DOES_NOT_EXIST */
    NcFile *nf = NULL;
    if ((options & FILE_DIRECTORY_FILE) && names_volume(name)) {
        return dir_mismatch(path, options, STATUS_NOT_A_DIRECTORY);
    }

    if (dev == -2) {
        /* No such object. As the object manager's lookup has it, a name
         * missing from an object directory (\, \??, \Device) is a missing
         * name, one under a missing component a missing path. Titles tell
         * them apart: GTA III probes a bare file name ("\??\x.dds" from
         * CreateFile("x.dds")) and shows its bad-disc screen on a bad path. */
        const char *last = strrchr(path, '\\');
        const size_t at = last ? (size_t)(last - path) : 0;
        const bool in_dir = at == 0 || (at == 3 && !strncmp(path, "\\??", 3)) ||
                            (at == 7 && !strncasecmp(path, "\\Device", 7));
        if (g_io_logs.unknown_device++ < 32) {  /* Sega Golf tries mbsys: on every board read */
            nc_log("xbased-native-io", "open %s: unknown device (a missing %s)", path, in_dir ? "name" : "path");
        }
        return in_dir ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_OBJECT_PATH_NOT_FOUND;
    }
    if (dev == -1) {
        if (k->disc->fd < 0 && !k->disc->ov) {
            return STATUS_NO_MEDIA_IN_DEVICE;   /* the dashboard booted with the tray empty */
        }
        if (disposition != FILE_OPEN && disposition != FILE_OPEN_IF) {
            return STATUS_MEDIA_WRITE_PROTECTED;
        }
        NcDiscFile df;
        if (!nc_disc_find(k->disc, rel, &df)) {
            /* As the console's file system answers: a folder on the way
             * missing (or a file) is a missing path, only the last name
             * missing a missing name. A title on a console set to a
             * language its disc hasn't finds that language's folder missing
             * and goes on as on the console: Fable looks for
             * Data\lang\Spanish\text.biz and plays in English. No
             * other file stands in for it, and the console's language
             * isn't changed for a disc whose folders seem to lack it: Dino
             * Crisis 3's European disc names them en, fr, ge, it, sp and
             * played in English on a console set to Spanish (#433). */
            const char *slash = strrchr(rel, '\\');
            bool path_gone = false;
            if (slash && slash > rel) {
                char parent[512];
                snprintf(parent, sizeof(parent), "%.*s", (int)(slash - rel), rel);
                NcDiscFile pd;
                path_gone = !nc_disc_find(k->disc, parent, &pd) ||
                            !((pd.attr & 0x10) || disc_lost_folder(last_name(parent), pd.size, pd.attr));
            }
            nc_log("xbased-native-io", "open %s: not on the disc%s", path, path_gone ? " (nor its folder)" : "");
            return path_gone ? STATUS_OBJECT_PATH_NOT_FOUND : STATUS_OBJECT_NAME_NOT_FOUND;
        }
        const bool lost = disc_lost_folder(last_name(rel), df.size, df.attr);
        const bool dir = (df.attr & 0x10) || (lost && !(options & FILE_NON_DIRECTORY_FILE));
        if (lost && dir && g_io_logs.lost_folder++ < 5) {
            nc_log("xbased-native-io", "open %s: an empty file with no extension, taken for the empty folder "
                   "a rebuilt image wrote so", path);
        }
        if ((options & FILE_DIRECTORY_FILE) && !dir) {
            return dir_mismatch(path, options, STATUS_NOT_A_DIRECTORY);
        }
        if ((options & FILE_NON_DIRECTORY_FILE) && dir) {
            return dir_mismatch(path, options, STATUS_FILE_IS_A_DIRECTORY);
        }
        nf = file_new();
        if (!nf) {
            return NC_STATUS_INSUFFICIENT_RESOURCES;
        }
        nf->kind = *rel ? F_DISC : F_VOLUME;
        nf->partition = -1;
        nf->disc = df;
        nf->is_dir = dir;
        *info = 1; /* FILE_OPENED */
    } else if (dev == DEV_MBCOM || dev == DEV_MBSYS) {
        nf = file_new();
        if (!nf) {
            return NC_STATUS_INSUFFICIENT_RESOURCES;
        }
        nf->kind = dev == DEV_MBCOM ? F_MBCOM : F_MBSYS;
        nf->partition = -1;
        *info = 1;
    } else if (dev == 0) {
        /* Partition0 is the whole disk, opened raw for its config sectors:
         * they read as zeros (no refurb or cache records) and writes drop. */
        if (*rel) {
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        nf = file_new();
        if (!nf) {
            return NC_STATUS_INSUFFICIENT_RESOURCES;
        }
        nf->kind = F_VOLUME;
        nf->partition = 0;
        *info = 1;
    } else {
        char host[512];
        int hdir;
        int exists = host_path_dir(dev, rel, host, sizeof(host), &hdir);
        if (exists < 0) {
            if (g_trace_io) {
                nc_log("xbased-native-io", "open %s: path not found", path);
            }
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }
        struct stat st;
        bool have_st = false;
        bool is_dir;
        if (exists && hdir >= 0) {
            is_dir = hdir == 1;     /* (as the lookup found it) */
        } else {
            have_st = exists && nc_fs_stat(host, &st) == 0;
            is_dir = have_st && S_ISDIR(st.st_mode);
        }
        if (!*rel) {
            is_dir = true; /* the partition root */
        }
        if (exists && !is_dir && file_other(NULL, host, true)) {
            nc_log("xbased-native-io", "open %s: delete pending", path);
            return STATUS_DELETE_PENDING;
        }
        if (exists && disposition == FILE_CREATE) {
            if (g_trace_io) {
                nc_log("xbased-native-io", "open %s: exists (a new one asked)%s", path, is_dir ? ", a folder" : "");
            }
            return STATUS_OBJECT_NAME_COLLISION;
        }
        if (exists && !is_dir && share_conflict(host, share_granted(access), (uint8_t)(share & 7))) {
            if (g_trace_io) {
                nc_log("xbased-native-io", "open %s: sharing violation", path);
            }
            return STATUS_SHARING_VIOLATION;
        }
        if (!exists && (disposition == FILE_OPEN || disposition == FILE_OVERWRITE)) {
            if (g_trace_io) {
                nc_log("xbased-native-io", "open %s: not found", path);
            }
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        if (exists && is_dir && (options & FILE_NON_DIRECTORY_FILE)) {
            return dir_mismatch(path, options, STATUS_FILE_IS_A_DIRECTORY);
        }
        if (exists && !is_dir && (options & FILE_DIRECTORY_FILE)) {
            return dir_mismatch(path, options, STATUS_NOT_A_DIRECTORY);
        }
        int fd = -1;
        char old_path[320] = "";
        uint64_t old_size = 0;
        if (!exists && (options & FILE_DIRECTORY_FILE)) {
            if (nc_fs_mkdir(host) != 0) {
                return STATUS_ACCESS_DENIED;
            }
            is_dir = true;
            *info = 2; /* FILE_CREATED */
        } else if (!is_dir) {
            int flags = O_RDWR | O_CLOEXEC;
            if (!exists) {
                flags |= O_CREAT;
                *info = 2;
            } else if (disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF ||
                       disposition == FILE_SUPERSEDE) {
                /* Empty now; the old bytes wait in a side file (NcFile.old_path). */
                if (!have_st) {
                    have_st = nc_fs_stat(host, &st) == 0;
                }
                old_size = have_st ? (uint64_t)st.st_size : 0;
                if (!set_aside(host, old_path, sizeof(old_path))) {
                    old_path[0] = '\0';
                }
                flags |= O_CREAT | O_TRUNC;
                *info = disposition == FILE_SUPERSEDE ? 0 : 3;
            } else {
                *info = 1;
            }
            fd = nc_fs_open(host, flags);
            if (flags & O_TRUNC) {
                sizes_changed();        /* (another handle's file emptied) */
            }
            if (fd < 0) {
                nc_log("xbased-native-io", "open %s (%s): %s", path, host, strerror(errno));
                if (old_path[0]) {
                    nc_fs_rename(old_path, host);   /* the file as it was */
                }
                return STATUS_ACCESS_DENIED;
            }
        } else {
            *info = 1;
        }
        nf = file_new();
        if (!nf) {
            if (fd >= 0) {
                nc_fs_close(fd);
            }
            if (old_path[0]) {
                nc_fs_rename(old_path, host);
            }
            return NC_STATUS_INSUFFICIENT_RESOURCES;
        }
        nf->kind = F_HOST;
        nf->partition = dev;
        nf->fd = fd;
        nf->is_dir = is_dir;
        snprintf(nf->old_path, sizeof(nf->old_path), "%s", old_path);
        nf->old_size = old_size;
        snprintf(nf->host, sizeof(nf->host), "%s", host);
        if (!is_dir) {
            nf->share_granted = share_granted(access);
            nf->share_allowed = (uint8_t)(share & 7);
        }
    }
    snprintf(nf->path, sizeof(nf->path), "%s", path);
    nf->async = !(options & FILE_SYNCHRONOUS_IO);
    nf->no_buffering = (options & FILE_NO_INTERMEDIATE_BUFFERING) != 0;
    nf->can_write = (access & ACCESS_WRITES) != 0;
    nc_kernel_trace_trigger(path);
    *handle = file_handle(k, nf);
    if (!*handle) {
        /* no object or no handle left for it: it isn't open. Its slot stayed
         * taken, with its descriptor and its share of the file. */
        if (nf->fd >= 0) {
            nc_fs_close(nf->fd);
        }
        if (nf->old_path[0]) {
            nc_fs_rename(nf->old_path, nf->host);      /* the file as it was */
        }
        nf->used = false;
        nc_log("xbased-native-io", "open %s: no handle left for it", path);
        return NC_STATUS_INSUFFICIENT_RESOURCES;
    }
    nc_log("xbased-native-io", "open %s -> %s%s", path, nf->is_dir ? "dir " : "",
           *info == 2 ? "(created)" : *info == 3 ? "(overwritten)" : *info == 0 ? "(superseded)" : "");
    return NC_STATUS_SUCCESS;
}

/* NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, AllocationSize,
 *   FileAttributes, ShareAccess, CreateDisposition, CreateOptions) */
static uint64_t NtCreateFile(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t h = 0, info = 0;
    uint32_t st = do_open(k, a[1], a[6], a[2], a[7], a[8], &h, &info);
    if (st == NC_STATUS_SUCCESS && info != 1) {     /* created, overwritten, superseded: not FILE_OPENED */
        g_hdd_gen++;
    }
    io_status(k, a[3], st, info);
    if (st == NC_STATUS_SUCCESS) {
        nc_vm_wr32(k->vm, a[0], h);
    }
    return st;
}

/* NtOpenFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, ShareAccess, OpenOptions) */
static uint64_t NtOpenFile(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t h = 0, info = 0;
    uint32_t st = do_open(k, a[1], a[4], a[2], FILE_OPEN, a[5], &h, &info);
    io_status(k, a[3], st, info);
    if (st == NC_STATUS_SUCCESS) {
        nc_vm_wr32(k->vm, a[0], h);
    }
    return st;
}

/* --------------------------------------------------------- read, write */

static uint64_t file_size(const NcFile *cnf)
{
    if (cnf->kind == F_DISC) {
        return cnf->disc.size;
    }
    NcFile *nf = (NcFile *)cnf;     /* (its size_cache only) */
    const uint32_t gen = __atomic_load_n(&g_size_gen, __ATOMIC_ACQUIRE);
    if (nf->fd >= 0 && nf->size_gen == gen) {
        return nf->size_cache;
    }
    struct stat st;
    const uint64_t size = nf->fd >= 0 && nc_fs_fstat(nf->fd, &st) == 0 ? (uint64_t)st.st_size : 0;
    if (nf->fd >= 0) {
        nf->size_cache = size;
        nf->size_gen = gen;
    }
    return size;
}

/* NtReadFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset) */
/* Raw sectors that must survive a reboot: the disk's config area before the
 * first partition (XAPI's cache drive records, refurb info), kept in
 * <hdd>/raw-partition0.bin, and the head of each cache partition (its FATX
 * superblock), in memory with its files. Those records outlive the drives'
 * contents: a title that finds its own there and no file system on the
 * partition formats it. Past RAW_KEEP bytes they read as zeros and writes
 * drop. */
#define RAW_KEEP 0x80000u
#ifdef XBASED_UWP
#define RAW_FILES (PART_NUMBERS + 1)

/* Each file opened once a run, kept open (a cache drive's format wrote it a
 * sector at a time; on the Xbox each open of a file on the USB drive is a
 * quarter second): the descriptor + 1, 0 none yet. */
static int g_raw_fd[RAW_FILES];
static pthread_mutex_t g_raw_mu = PTHREAD_MUTEX_INITIALIZER;

void nc_io_raw_forget(void)
{
    pthread_mutex_lock(&g_raw_mu);
    for (int i = 0; i < RAW_FILES; i++) {
        if (g_raw_fd[i]) {
            nc_fs_close(g_raw_fd[i] - 1);
            g_raw_fd[i] = 0;
        }
    }
    pthread_mutex_unlock(&g_raw_mu);
}
#endif

static void raw_path(int part, char *p, size_t cap)
{
    if (part == PART_MU) {
        snprintf(p, cap, "%s/../mu.raw", g_hdd_root);   /* (not in its folder: no file of the unit's) */
    } else {
        snprintf(p, cap, "%s/raw-partition%d.bin", nc_io_part_root(part), part);
    }
}

/* The memory unit's head before anything was written to it raw: an empty
 * FATX volume's (dev/xmu.c's), the superblock as the dashboard's erase
 * writes it (16 KB clusters, the root at cluster 1, an empty name:
 * FSCTL_READ_VOLUME_METADATA) and the FAT with the root's cluster ended, as
 * much of it as off and len cover. */
static void mu_head(uint64_t off, uint8_t *buf, uint32_t len)
{
    uint8_t head[8192];
    memset(head, 0, sizeof(head));
    memcpy(head, "FATX", 4);
    nc_wr32(head + 4, 0x5842534Du);
    nc_wr32(head + 8, 32);
    nc_wr32(head + 12, 1);
    memset(head + 18, 0xFF, 4096 - 18);   /* as the console formats it: no name */
    nc_wr16(head + 4096, 0xFFF8);
    nc_wr16(head + 4098, 0xFFFF);
    if (off < sizeof(head)) {
        const uint64_t left = sizeof(head) - off;
        memcpy(buf, head + off, (size_t)(len < left ? len : left));
    }
}

static void raw_io(int part, uint64_t off, uint8_t *buf, uint32_t len, bool write)
{
    const uint32_t n = off < RAW_KEEP ? (uint32_t)(RAW_KEEP - off < len ? RAW_KEEP - off : len) : 0;
    if (!write) {
        memset(buf, 0, len);
    }
    char p[320];
    raw_path(part, p, sizeof(p));
#ifdef XBASED_UWP
    if (!n || part < 0 || part >= RAW_FILES) {
        return;
    }
    pthread_mutex_lock(&g_raw_mu);
    int fd = g_raw_fd[part] - 1;
    if (fd < 0) {
        /* (a read makes no file: one not there reads as zeros, the memory
         * unit's as its first format) */
        fd = nc_fs_open(p, write ? O_RDWR | O_CREAT | O_CLOEXEC : O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            pthread_mutex_unlock(&g_raw_mu);
            if (part == PART_MU && !write) {
                mu_head(off, buf, len);
            }
            return;
        }
        g_raw_fd[part] = fd + 1;
#else
    if (!n) {
        return;
    }
    const int fd = nc_fs_open(p, write ? O_RDWR | O_CREAT | O_CLOEXEC : O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (part == PART_MU && !write) {
            mu_head(off, buf, len);
        }
        return;
#endif
    }
    if (write ? nc_fs_pwrite(fd, buf, n, (int64_t)off) != (ssize_t)n : nc_fs_pread(fd, buf, n, (int64_t)off) < 0) {
        nc_log("xbased-native-io", "raw partition%d %s +%llx: %s", part, write ? "write" : "read",
               (unsigned long long)off, strerror(errno));
    }
#ifdef XBASED_UWP
    pthread_mutex_unlock(&g_raw_mu);
#else
    nc_fs_close(fd);
#endif
}

/* --------------------------------------------- the cache drives, kept */

/* What a title leaves on its cache drive is there the next time it runs, as
 * on the console (core/memfs.h has it on the disk between sessions). Whose
 * each drive's files are, and the titles seen to format a drive that was
 * their own already: those ask for a clean one each time they start, as
 * most do, and what they leave isn't worth its write. The notes are a file
 * beside the drives' folders, kept with them. */
#define DRIVES 3                /* X, Y and Z: the partitions 3 to 5 */
#define TABLE_SECTOR 4
#define CLEAN_TITLES 256

typedef struct DriveNotes {
    uint32_t of[DRIVES];        /* 0: no title's, by the console's table */
    uint32_t nclean, clean[CLEAN_TITLES];   /* (the last ones, in a ring) */
} DriveNotes;

static const char k_drive_notes[] = NC_MEM_ROOT "/drives";

static struct {
    DriveNotes note;
    bool before[DRIVES];        /* its files are from before this session */
    bool state;                 /* a savestate brought its own */
    bool clear;                 /* each session begins with them empty */
    uint8_t table[512];         /* the cache table as the session began */
} g_drives;

/* The title the console's cache table gives a drive to (0: none): the
 * disk's sector 4, where each title's own library notes the drive it takes,
 * {signature, version 2} and {title, drive, 1 or 0} for each */
static uint32_t table_title(const uint8_t *table, unsigned drive)
{
    if (nc_rd32(table) == 0x97315286u && nc_rd32(table + 4) == 2) {
        for (unsigned at = 8; at + 12 <= 508; at += 12) {
            if (nc_rd32(table + at) && nc_rd32(table + at + 4) == drive) {
                return nc_rd32(table + at);
            }
        }
    }
    return 0;
}

static bool title_clean(uint32_t title)
{
    const DriveNotes *n = &g_drives.note;
    for (unsigned i = 0; i < CLEAN_TITLES && i < n->nclean; i++) {
        if (n->clean[i] == title) {
            return true;
        }
    }
    return false;
}

static void drive_formatted(uint32_t title, int part)
{
    const unsigned i = (unsigned)part - 3;
    DriveNotes *n = &g_drives.note;
    if (i >= DRIVES) {
        return;
    }
    if (g_drives.before[i] && n->of[i] == title && !title_clean(title)) {
        n->clean[n->nclean++ % CLEAN_TITLES] = title;
    }
    g_drives.before[i] = false;
}

static void drive_empty(unsigned i)
{
    char p[320];
    part_dir(3 + (int)i, p, sizeof(p));
    nc_mem_empty(p);
}

/* the notes, as the drives have them */
static void notes_read(DriveNotes *n)
{
    memset(n, 0, sizeof(*n));
    const int fd = nc_fs_open(k_drive_notes, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (nc_fs_pread(fd, n, sizeof(*n), 0) != (ssize_t)sizeof(*n)) {
            memset(n, 0, sizeof(*n));
        }
        nc_fs_close(fd);
    }
}

void nc_io_cache_drives_begin(const char *hdd, bool clear)
{
#ifdef XBASED_UWP
    nc_io_raw_forget();
#endif
    snprintf(g_hdd_root, sizeof(g_hdd_root), "%s", hdd);
    if (g_drives.state) {
        nc_mem_drop();          /* (its session never got to its end) */
    }
    memset(&g_drives, 0, sizeof(g_drives));
    g_drives.clear = clear;
    char file[300];
    snprintf(file, sizeof(file), "%s/cache-drives.bin", hdd);
    nc_mem_begin(file);
    if (clear) {
        nc_mem_forget();
    }
    raw_io(0, TABLE_SECTOR * 512, g_drives.table, sizeof(g_drives.table), false);
    notes_read(&g_drives.note);
    for (unsigned i = 0; i < DRIVES; i++) {
        const uint32_t now = table_title(g_drives.table, i);
        g_drives.before[i] = now && now == g_drives.note.of[i];
        if (now != g_drives.note.of[i]) {
            /* given to another title since, in a session that kept nothing
             * (or by a version from before the notes): that title takes the
             * drive for its own as it is, so with none of another's files */
            char head[320];
            raw_path(3 + (int)i, head, sizeof(head));
            nc_fs_unlink(head);
            drive_empty(i);
            g_drives.note.of[i] = now;
        }
    }
    part_forget();
}

/* The session's drives to the disk, once the closer has done with the
 * title's files */
static void drives_keep(void)
{
#ifdef XBASED_UWP
    nc_io_raw_forget();
#endif
    if (g_drives.state) {
        /* the disk's are those from before it: their table with them again */
        raw_io(0, TABLE_SECTOR * 512, g_drives.table, sizeof(g_drives.table), true);
    }
    if (g_drives.state || g_drives.clear) {
        g_drives.state = false;
        nc_mem_drop();
        return;
    }
    uint8_t table[sizeof(g_drives.table)];
    raw_io(0, TABLE_SECTOR * 512, table, sizeof(table), false);
    for (unsigned i = 0; i < DRIVES; i++) {
        g_drives.note.of[i] = table_title(table, i);
        if (title_clean(g_drives.note.of[i])) {
            drive_empty(i);
        }
    }
    DriveNotes was;
    notes_read(&was);
    const int fd = memcmp(&was, &g_drives.note, sizeof(was)) ? nc_fs_open(k_drive_notes, O_RDWR | O_CREAT | O_CLOEXEC) : -1;
    if (fd >= 0) {
        nc_fs_pwrite(fd, &g_drives.note, sizeof(g_drives.note), 0);
        nc_fs_close(fd);
    }
    nc_mem_keep();
}

void nc_io_cache_drives_end(void)
{
    pthread_mutex_lock(&g_closer.mu);
    const bool later = g_closer.stop && !g_closer.done;
    g_closer.drives = later;
    pthread_mutex_unlock(&g_closer.mu);
    if (!later) {
        drives_keep();
    }
}

bool nc_io_cache_drives_wait(int ms)
{
    return nc_mem_keep_wait(ms);
}

void nc_io_cache_drives_state(void)
{
    g_drives.state = true;
}

/* ExReadWriteRefurbInfo(RefurbInfo, ValueLength, DoWrite): XBOX_REFURB_INFO
 * { Signature, PowerCycleCount, FirstSetTime } in the config area's sector 3;
 * read without its signature there, zeros. */
#define REFURB_SECTOR    3
#define REFURB_SIGNATURE 0x52465242u    /* 'RFRB' */

static uint64_t ExReadWriteRefurbInfo(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (a[1] != 16) {
        return 0xC000000Du;             /* STATUS_INVALID_PARAMETER */
    }
    uint8_t sector[512];
    raw_io(0, REFURB_SECTOR * 512, sector, sizeof(sector), false);
    uint8_t *info = nc_vm_host(k->vm, a[0]);
    if (a[2] & 0xFF) {
        memcpy(sector, info, 16);
        nc_wr32(sector, REFURB_SIGNATURE);
        raw_io(0, REFURB_SECTOR * 512, sector, sizeof(sector), true);
    } else if (nc_rd32(sector) == REFURB_SIGNATURE) {
        memcpy(info, sector, 16);
    } else {
        memset(info, 0, 16);
    }
    return NC_STATUS_SUCCESS;
}

/* IoDismountVolumeByName(DeviceName): the volumes are host folders, with
 * nothing cached to write back; the dashboard dismounts the disc and the
 * drives it formats. */
static uint64_t IoDismountVolumeByName(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return NC_STATUS_SUCCESS;
}

/* The offset an NtReadFile/NtWriteFile works at: ByteOffset, or the file position. */
static uint64_t io_offset(NcKernel *k, const NcFile *nf, uint32_t byte_offset)
{
    if (byte_offset) {
        const uint64_t o = (uint64_t)nc_vm_rd32(k->vm, byte_offset) | ((uint64_t)nc_vm_rd32(k->vm, byte_offset + 4) << 32);
        if (o != 0xFFFFFFFFFFFFFFFEull) { /* FILE_USE_FILE_POINTER_POSITION */
            return o;
        }
    }
    return nf->pos;
}

/* A read or write through nf ended at end: the file's position goes there
 * through a handle opened for synchronous I/O, as the Xbox's file systems
 * keep it (NT's, FO_SYNCHRONOUS_IO only); an overlapped request names its
 * offset and leaves the position to the title. Burnout 2 reads its 4.6 MiB
 * traffic data in 128 KiB overlapped reads, moving the position itself
 * (SetFilePointer) after each: moved here too, each read came from twice
 * its offset, and the data's pointer walk faulted as the game started. One
 * without an offset of its own (the position's) moves it still. */
static void io_moved(NcKernel *k, NcFile *nf, uint32_t byte_offset, uint64_t end)
{
    const bool named = byte_offset && !(nc_vm_rd32(k->vm, byte_offset) == 0xFFFFFFFEu &&
                                        nc_vm_rd32(k->vm, byte_offset + 4) == 0xFFFFFFFFu);
    if (!nf->async || !named) {
        nf->pos = end;
    }
}

static int partition_root(const NcFile *nf);

/* Ends a read or write: its IoStatusBlock, event and APC, and what it returns.
 * An overlapped request that completes reports STATUS_PENDING (NcFile.async);
 * one that fails up front (end of file) returns the error and, as NT does for
 * a failure before pending, leaves the IoStatusBlock, event and APC alone:
 * XAPI set the OVERLAPPED to STATUS_PENDING, which GetOverlappedResult reads
 * as success. Forza's read-ahead past the end of a file relies on that.
 * The DVD drive pends every transfer, an overlapped one with neither event
 * nor APC too (its completion sets the file object's event): Otogi's stream
 * reader (XDK 5455) counts the bytes only after ERROR_IO_PENDING, through
 * GetOverlappedResult, and took a disc read that succeeded at once as 0 bytes
 * read, a dirty disc. pend: a success may pend (not a read through the cache,
 * disc_cached). A write that bypasses the cache (no_buffering) goes to the
 * disk and pends the same way, with neither event nor APC too: Sniper Elite
 * copies its sound bank to the cache drive in 128 KiB overlapped writes
 * (FILE_FLAG_NO_BUFFERING) and moves on only after ERROR_IO_PENDING and
 * GetOverlappedResult; a write that completed in the call was issued again,
 * at the same offset, forever, and the game stayed on its first screen. */
static uint32_t io_finish(NcKernel *k, const NcFile *nf, const uint32_t *a, uint32_t st, uint32_t n, bool pend)
{
    if (nf->async && st >= 0xC0000000u) {
        return st;
    }
    io_status(k, a[4], st, n);
    complete(k, a);
    const bool device = nf->kind == F_DISC || (nf->kind == F_HOST && nf->no_buffering);
    return pend && nf->async && (a[1] || a[2] || device) ? STATUS_PENDING : st;
}

/* A disc read of part of a sector goes through the file system's cache, which
 * reads in the caller's thread: it completes in the call, overlapped or not
 * (only whole sectors go to the drive and pend). Wreckless reads Font18.xpr's
 * 12-byte header overlapped, then loads the OVERLAPPED's status into a
 * register once and loops while it is STATUS_PENDING: pended, it hung at
 * boot unless the read happened to land before that load. */
#define DISC_SECTOR 2048u

static bool disc_cached(const NcFile *nf, uint64_t off, uint32_t len)
{
    return nf->kind == F_DISC && ((off | len) & (DISC_SECTOR - 1));
}

/* Console timing: the file system's cache holds the n bytes at off (the
 * pages the file's last drive read brought in). */
static bool fs_cache_holds(const NcFile *nf, uint64_t off, uint32_t n)
{
    const struct FsCache *c = &g_fs_cache[nf - g_files];
    return off >= c->lo && off + n <= c->hi;
}

/* A drive read of the n bytes at off brings their pages into the cache, in
 * place of the file's last ones: the bytes the drive transfers. */
static uint32_t fs_cache_fill(const NcFile *nf, uint64_t off, uint32_t n)
{
    struct FsCache *c = &g_fs_cache[nf - g_files];
    c->lo = off & ~(uint64_t)(FS_PAGE - 1);
    c->hi = (off + n + FS_PAGE - 1) & ~(uint64_t)(FS_PAGE - 1);
    return (uint32_t)(c->hi - c->lo);
}

/* A synchronous read this long goes to the reader thread too, the calling
 * thread waiting for it (XAPI's ReadFile on an ordinary handle): in place,
 * every guest thread, the vblank DPC and the interrupts stopped for the
 * whole read (8-70 ms from the SD card, as the overlapped ones were).
 * Shorter ones cost less than the trip to the reader, unless the disc is
 * slow to answer: from an image on a network folder each first read of a file
 * held everything 13 ms, and up to 300 with the network busy (Chaos Theory
 * reads its sound banks' headers as it goes: 4 s in a session). Once
 * SLOW_READS of them took SLOW_READ_NS here they go to the reader too, but
 * for the pages the file's last read brought and those in memory here
 * (disc_cache.h). */
#define SYNC_LATER_MIN 0x8000u
#define SLOW_READ_NS 2000000
#define SLOW_READS 2
static unsigned g_slow_reads;   /* the run's disc reads in place that took so long */

/* The running thread may wait in its call: an ordinary thread at
 * PASSIVE_LEVEL, not a DPC or an ISR. */
static bool can_block(const NcKernel *k)
{
    if (g_sync_in_place < 0) {
        g_sync_in_place = nc_devenv("NC_SYNC_IN_PLACE") != NULL;
    }
    const NcThread *t = k->current;
    return !g_sync_in_place && t && t->state == NC_T_RUNNING && t != k->dpc_thread && t != k->isr_thread && !k->in_isr &&
           !k->redirected && *(const uint8_t *)nc_vm_host(k->vm, k->kpcr_va + 0x24) == 0;
}

/* The runs' first n bytes: how many runs hold them, the last cut to fit. */
static unsigned runs_cut(IoRun *run, unsigned nrun, uint32_t n)
{
    unsigned i = 0;
    for (; i < nrun && n; i++) {
        run[i].len = run[i].len < n ? run[i].len : n;
        n -= run[i].len;
    }
    return i;
}

static bool runs_resident(NcKernel *k, const IoRun *run, unsigned nrun)
{
    for (unsigned i = 0; i < nrun; i++) {
        if (!nc_kernel_resident(k, run[i].va, run[i].len, true)) {
            return false;
        }
    }
    return true;
}

/* A run read again through a host buffer and the RAM view (vm->phys), as the
 * reader thread writes: the guest's view of a page may still refuse a system
 * call's write (ReadFile fails with ERROR_NOACCESS where a store would only
 * fault), and the title saw its disc error. */
static bool read_run_again(NcKernel *k, const NcFile *nf, uint64_t o, uint32_t va, uint32_t len)
{
    uint8_t *tmp = malloc(len);
    bool ok = tmp && (nf->kind == F_DISC ? nc_disc_read_file(k->disc, &nf->disc, o, tmp, len)
                                         : nc_fs_pread(nf->fd, tmp, len, (int64_t)o) == (ssize_t)len);
    for (uint32_t done = 0; ok && done < len;) {
        const uint32_t a = va + done, room = NC_PAGE - (a & (NC_PAGE - 1));
        const uint32_t chunk = len - done < room ? len - done : room;
        const uint32_t pa = nc_vm_phys(k->vm, a);
        if (pa != UINT32_MAX && (uint64_t)pa + chunk <= k->vm->phys_end) {
            const uint64_t gpu = nc_vm_dma.fence ? nc_vm_dma.fence(pa, chunk) : 0;
            if (gpu && nc_vm_dma.wait) {
                nc_vm_dma.wait(gpu);
            }
            memcpy(k->vm->phys + pa, tmp + done, chunk);
            if (nc_vm_dma.wrote) {
                nc_vm_dma.wrote(pa, chunk);
            }
        } else {
            nc_vm_will_write(a, chunk);
            memcpy(nc_vm_host(k->vm, a), tmp + done, chunk);
        }
        done += chunk;
    }
    free(tmp);
    return ok;
}

/* NtReadFile's work for a buffer of runs (len bytes in all): a[] as
 * NtReadFile takes it, its Buffer and Length aside. */
static uint64_t read_runs(NcKernel *k, const uint32_t *a, IoRun *run, unsigned nrun, uint32_t len)
{
    NcFile *nf = file_of(k, a[0]);
    if (!nf) {
        return NC_STATUS_INVALID_HANDLE;
    }
    const uint32_t va0 = nrun ? run[0].va : 0;
    if (nf->kind == F_MBCOM || nf->kind == F_MBSYS) {
        /* the media board's registers and mailboxes, or its storage:
         * answered at once */
        if (!runs_resident(k, run, nrun)) {
            return 0;
        }
        uint64_t o = io_offset(k, nf, a[7]);
        for (unsigned i = 0; i < nrun; i++) {
            nc_vm_will_write(run[i].va, run[i].len);
            if (nf->kind == F_MBCOM) {
                nc_chihiro_com_read((uint32_t)o, nc_vm_host(k->vm, run[i].va), run[i].len);
            } else {
                nc_chihiro_sys_read(o, nc_vm_host(k->vm, run[i].va), run[i].len);
            }
            o += run[i].len;
        }
        if (nf->kind == F_MBSYS) {
            io_moved(k, nf, a[7], o);
        }
        return io_finish(k, nf, a, NC_STATUS_SUCCESS, len, false);
    }
    const int raw = nf->kind == F_VOLUME && nf->partition == 0 ? 0
                  : nf->kind == F_HOST && nf->is_dir ? partition_root(nf) : -1;
    if (raw == 0 || raw >= 3) {
        /* The raw disk's config sectors, or a cache partition read raw. */
        if (!runs_resident(k, run, nrun)) {
            return 0;
        }
        const uint64_t off = io_offset(k, nf, a[7]);
        uint64_t o = off;
        for (unsigned i = 0; i < nrun; i++) {
            nc_vm_will_write(run[i].va, run[i].len);
            raw_io(raw, o, nc_vm_host(k->vm, run[i].va), run[i].len, false);
            o += run[i].len;
        }
        io_moved(k, nf, a[7], off + len);
        if (g_trace_io) {
            nc_log("xbased-native-io", "read %s raw +%llx %u", nf->path, (unsigned long long)off, len);
        }
        return io_finish(k, nf, a, NC_STATUS_SUCCESS, len, true);
    }
    if (nf->is_dir || nf->kind == F_VOLUME) {
        io_status(k, a[4], STATUS_INVALID_DEVICE_REQUEST, 0);
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    uint64_t off = nf->pos;
    if (a[7]) {
        const uint64_t o = (uint64_t)nc_vm_rd32(k->vm, a[7]) | ((uint64_t)nc_vm_rd32(k->vm, a[7] + 4) << 32);
        if (o != 0xFFFFFFFFFFFFFFFEull) { /* FILE_USE_FILE_POINTER_POSITION */
            off = o;
        }
    }
    const uint64_t size = file_size(nf);
    const bool async = nf->async && !disc_cached(nf, off, len);
    uint32_t st = NC_STATUS_SUCCESS, n = 0;
    if (!len) {
        /* Zero bytes succeed, past the end too, as the file systems check
         * the length first: Halo's map streaming queues reads of what is
         * left, 0 at the end, and waits for each one's completion. */
    } else if (off >= size) {
        st = STATUS_END_OF_FILE;
    } else {
        n = (uint32_t)(size - off < len ? size - off : len);
        nrun = runs_cut(run, nrun, n);
        if (!runs_resident(k, run, nrun)) {
            return 0;
        }
        /* console timing: a synchronous read the cache doesn't hold waits for the drive */
        const bool drive = g_devtime && !async && can_block(k) && !fs_cache_holds(nf, off, n);
        /* An overlapped read of a hard disk file through the cache, with
         * neither event nor APC, completes in the call, as io_finish has
         * it in place: the Xbox has no cached asynchronous I/O, only reads
         * past the cache (FILE_FLAG_NO_BUFFERING) pend. On the reader it
         * reported STATUS_PENDING, and a title that takes only TRUE from
         * ReadFile saw it fail: SSX 3 reads its saves that way, closed the
         * file at once and said "Unable to load PLAYER 1" with every save
         * (#707). Its thread waits for the reader now, as a synchronous
         * read's does, and the call returns the read's status. */
        const bool in_call = async && nf->kind == F_HOST && !nf->no_buffering && !a[1] && !a[2];
        const bool pends = async && !in_call;
        const bool slow = !async && nf->kind == F_DISC && g_slow_reads >= SLOW_READS && can_block(k) &&
                          !fs_cache_holds(nf, off, n) && !nc_disc_in_memory(k->disc, &nf->disc, off, n);
        const bool later = pends || ((in_call || n >= SYNC_LATER_MIN) && can_block(k)) || drive || slow;
        const uint32_t fill = (drive || slow) && !async ? fs_cache_fill(nf, off, n) : 0;
        const uint32_t dev_us = async ? device_us(nf, off, n)
                                : drive ? device_us(nf, off & ~(uint64_t)(FS_PAGE - 1), fill) : 0;
        if ((nf->kind == F_DISC || (nf->kind == F_HOST && nf->fd >= 0)) && later &&
            disc_read_later(k, nf, a, run, nrun, off, n, !pends, dev_us, false)) {
            io_moved(k, nf, a[7], off + n);
            if (g_trace_io) {
                nc_log("xbased-native-io", "read %s +%llx %u into %08x%s %s%s%s", nf->path, (unsigned long long)off,
                       n, va0, nrun > 1 ? " (scattered)" : "", pends ? "pending" : "waited for",
                       a[1] ? " event" : "", a[2] ? " apc" : "");
            }
            if (!pends) {
                nc_ke_block(k);         /* the read's status replaces this when it completes */
            } else {
                io_status(k, a[4], STATUS_PENDING, 0);  /* until it completes (pended_status) */
            }
            return STATUS_PENDING;
        }
        const uint64_t t0 = nf->kind == F_DISC ? mono_ns() : 0;
        bool ok = true;
        uint64_t o = off;
        for (unsigned i = 0; ok && i < nrun; i++) {
            uint8_t *h = nc_vm_host(k->vm, run[i].va);
            nc_vm_will_write(run[i].va, run[i].len); /* pread into a protected page fails rather than faults */
            ok = nf->kind == F_DISC ? nc_disc_read_file(k->disc, &nf->disc, o, h, run[i].len)
                                    : nc_fs_pread(nf->fd, h, run[i].len, (int64_t)o) == (ssize_t)run[i].len;
            if (!ok) {
                ok = read_run_again(k, nf, o, run[i].va, run[i].len);
            }
            o += run[i].len;
        }
        g_slow_reads += t0 && mono_ns() - t0 > SLOW_READ_NS;
        if (!ok) {
            nc_log("xbased-native-io", "read %s +%llx (%u) into %08x failed: %s", nf->path, (unsigned long long)off, n,
                   va0, strerror(errno));
            st = 0xC000009Cu; /* STATUS_DEVICE_DATA_ERROR */
            n = 0;
        }
    }
    io_moved(k, nf, a[7], off + n);
    if (g_trace_io) {
        uint8_t b[8] = {0};
        if (n >= 8 && run[0].len >= 8) {
            memcpy(b, nc_vm_host(k->vm, va0), 8);
        }
        nc_log("xbased-native-io", "read %s +%llx %u into %08x -> %08x n=%u%s%s [%02x%02x%02x%02x %02x%02x%02x%02x]",
               nf->path, (unsigned long long)off, len, va0, st, n, a[1] ? " event" : "", a[2] ? " apc" : "",
               b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    }
    return io_finish(k, nf, a, st, n, async);
}

static uint64_t NtReadFile(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    IoRun run = {a[5], a[6]};
    return read_runs(k, a, &run, 1, a[6]);
}

/* NtReadFileScatter(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
 * SegmentArray, Length, ByteOffset): NtReadFile into pages, SegmentArray
 * holding a page's address (FILE_SEGMENT_ELEMENT, 4 bytes on the Xbox) for
 * each page of Length, the device writing whole pages (the address's offset
 * in its page left out). XAPI's ReadFileScatter, for handles opened without
 * the cache: Double-S.T.E.A.L 2's streamer reads 24 pages at a time through
 * it (its requests: an OVERLAPPED, then 25 elements, the last NULL), and the
 * core stopped there as its first scene began. */
static uint64_t NtReadFileScatter(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t len = a[6], pages = (uint32_t)(((uint64_t)len + NC_PAGE - 1) / NC_PAGE);
    if (!nc_kernel_resident(k, a[5], pages * 4, false)) {
        return 0;
    }
    IoRun *run = malloc(sizeof(*run) * (pages ? pages : 1));
    if (!run) {
        return NC_STATUS_INSUFFICIENT_RESOURCES;
    }
    unsigned nrun = 0;
    for (uint32_t i = 0; i < pages; i++) {
        const uint32_t va = nc_vm_rd32(k->vm, a[5] + 4 * i) & ~(NC_PAGE - 1);
        const uint32_t n = len - i * NC_PAGE < NC_PAGE ? len - i * NC_PAGE : NC_PAGE;
        if (nrun && run[nrun - 1].va + run[nrun - 1].len == va) {
            run[nrun - 1].len += n;
        } else {
            run[nrun++] = (IoRun){va, n};
        }
    }
    const uint64_t r = read_runs(k, a, run, nrun, len);
    free(run);
    return r;
}

/* The partition number if nf is a hard disk partition's root, else -1. */
static int partition_root(const NcFile *nf)
{
    const char *rel;
    const int dev = device_of(nf->path, &rel);
    return dev >= 0 && !*rel ? dev : -1;
}

/* The hard disk partition a file is on, else -1. */
static int file_partition(const NcFile *nf)
{
    const char *rel;
    const int dev = device_of(nf->path, &rel);
    return dev >= 0 ? dev : -1;
}

/* A folder emptied at once. On the disk: its contents moved aside (<hdd>/.overwrite)
 * whole, and deleted there on the closer thread. Deleted in place, file by
 * file, a cache drive's format (Project Gotham Racing 2's, as it starts)
 * held the console as long as a slow drive took. In place if the move
 * fails. */
static void empty_later(const char *host)
{
    if (nc_mem_path(host)) {
        g_hdd_gen++;
        nc_mem_empty(host);
        return;
    }
    static unsigned serial;     /* kept for the process: names unique over its runs, as the pid between processes */
    char dir[300], aside[320];
    snprintf(dir, sizeof(dir), "%s/.overwrite", g_hdd_root);
    mkdir(dir, 0775);
    snprintf(aside, sizeof(aside), "%s/format-%u-%u", dir, (unsigned)getpid(), serial++);
    g_hdd_gen++;
    if (rename(host, aside) != 0 || mkdir(host, 0775) != 0) {
        remove_tree(host, false);
        return;
    }
    CloseJob j = {.fd = -1, .tree = true};
    snprintf(j.old_path, sizeof(j.old_path), "%s", aside);
    closer_queue(&j);
}

/* Deletes everything under path (and path itself if self): the disk's. */
static void remove_tree(const char *path, bool self)
{
    DIR *d = opendir(path);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
            continue;
        }
        char p[600];
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", path, de->d_name);
        if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_tree(p, true);
        } else {
            unlink(p);
        }
    }
    if (d) {
        closedir(d);
    }
    if (self) {
        rmdir(path);
    }
}

/* A host file's data or size changed through nf (what: for the log): true
 * if its handle was opened to write. The Xbox kernel refuses the rest
 * (STATUS_ACCESS_DENIED), and titles rely on it: Splinter Cell reads its
 * profile (Profile.inf, 2040 bytes and a 20-byte signature) through a
 * GENERIC_READ handle and then calls SetEndOfFile at the read's end; that
 * fails on the console, and here cut the signature off, so every profile
 * failed to load ("corrupted") the next time. */
static bool handle_can_write(const NcFile *nf, const char *what)
{
    if (nf->can_write) {
        return true;
    }
    if (g_io_logs.refused_write++ < 16) {
        nc_log("xbased-native-io", "%s %s through a handle opened without write access: refused "
               "(first 16 logged)", what, nf->path);
    }
    return false;
}

/* The guest's memory at va for the media board's answers (its hardware
 * test writes "TEST OK" where the game asked), NULL if not mapped. */
static uint8_t *mbcom_host(void *ctx, uint32_t va)
{
    NcKernel *k = ctx;
    return nc_kernel_resident(k, va, 8, true) ? nc_vm_host(k->vm, va) : NULL;
}

/* NtWriteFile's work for len bytes at src (the guest's, read already): a[]
 * as NtWriteFile takes it, its Buffer and Length aside (va: the Buffer, for
 * the trace). */
static uint64_t write_data(NcKernel *k, const uint32_t *a, const uint8_t *src, uint32_t len, uint32_t va,
                           bool later)
{
    g_hdd_gen++;
    NcFile *nf = file_of(k, a[0]);
    if (!nf) {
        return NC_STATUS_INVALID_HANDLE;
    }
    if (nf->kind == F_MBCOM) {
        nc_chihiro_com_write((uint32_t)io_offset(k, nf, a[7]), src, len, mbcom_host, k);
        return io_finish(k, nf, a, NC_STATUS_SUCCESS, len, false);
    }
    if (nf->kind == F_MBSYS) {
        const uint64_t off = io_offset(k, nf, a[7]);
        nc_chihiro_sys_write(off, src, len);
        io_moved(k, nf, a[7], off + len);
        return io_finish(k, nf, a, NC_STATUS_SUCCESS, len, false);
    }
    if (nf->kind == F_VOLUME) {
        if (nf->partition == 0) {
            const uint64_t off = io_offset(k, nf, a[7]);
            raw_io(0, off, (uint8_t *)src, len, true);
            io_moved(k, nf, a[7], off + len);
            if (g_trace_io) {
                nc_log("xbased-native-io", "write %s raw +%llx %u", nf->path, (unsigned long long)off, len);
            }
        }
        return io_finish(k, nf, a, NC_STATUS_SUCCESS, len, true);
    }
    if (nf->kind == F_HOST && nf->is_dir && partition_root(nf) >= 3) {
        /* A cache drive formatted raw (XMountUtilityDrive): the superblock
         * write empties the folder; the head of the partition is kept. */
        const uint64_t o = io_offset(k, nf, a[7]);
        io_moved(k, nf, a[7], o + len);
        raw_io(partition_root(nf), o, (uint8_t *)src, len, true);
        /* The FATX superblock: "FATX", volume id, sectors per cluster. */
        const uint8_t *sb = src;
        if (o == 0 && len >= 12 && !memcmp(sb, "FATX", 4)) {
            const int part = partition_root(nf);
            g_cluster_sectors[part] = nc_rd32(sb + 8);
            nc_log("xbased-native-io", "%s formatted (%u-sector clusters): emptied %s", nf->path,
                   g_cluster_sectors[part], nf->host);
            empty_later(nf->host);
            part_used_none(part);
            drive_formatted(k->title_id, part);
        }
        return io_finish(k, nf, a, NC_STATUS_SUCCESS, len, true);
    }
    if (nf->kind != F_HOST || nf->is_dir || !handle_can_write(nf, "write to")) {
        io_status(k, a[4], STATUS_ACCESS_DENIED, 0);
        return STATUS_ACCESS_DENIED;
    }
    uint64_t off = nf->pos;
    if (a[7]) {
        const uint64_t o = (uint64_t)nc_vm_rd32(k->vm, a[7]) | ((uint64_t)nc_vm_rd32(k->vm, a[7] + 4) << 32);
        if (o == 0xFFFFFFFFFFFFFFFFull) { /* FILE_WRITE_TO_END_OF_FILE */
            off = file_size(nf);
        } else if (o != 0xFFFFFFFFFFFFFFFEull) {
            off = o;
        }
    }
    if (nf->old_path[0]) {
        const uint64_t size = file_size(nf);
        if (off > size) {
            regrow(nf, size, off); /* the gap a write past the end leaves */
        }
    }
    /* On the reader thread, as a read is: the writing thread waits there (a
     * synchronous handle's) and the rest of the title runs on. In place, a
     * slow drive (a USB hard disk, an SD card) held the whole console:
     * Project Gotham Racing 2's intro video stood still for minutes while
     * it copied its cars to its cache. An overlapped write only when it
     * pends on the console too (io_finish): past the cache (no_buffering).
     * One through the cache is done in the caller's thread there, the
     * cache's copy and the disk's write both, event or APC or neither, and
     * completes in the call. Pended, Hunter: The Reckoning - Redeemer took
     * its settings' write (neither) as failed as its first level began ("a
     * problem with the disc"), since 1.0.49; and Breakdown, which copies a
     * level's blocks to the cache drive in 16 KiB overlapped writes with an
     * event, took WriteFile's ERROR_IO_PENDING as a failed copy, kept the
     * first 16 KiB, and loaded the rest as zeros: the player fell through
     * the floor of its first room.
     * One past the cache that grows the file is done in the call too, its
     * thread waiting for the disk, as the XDK's WriteFile has it ("the
     * entire write operation will be performed synchronously" unless the
     * file is already large enough). Winter X Games Snowboarding 2002
     * copies its 55 MB archive to the cache drive in 966 KiB overlapped
     * writes to a new file and moves on only when WriteFile returns TRUE.
     * Pended, each write was issued again, at the same offset, every
     * frame, and the game stayed on a black screen (#723). */
    const bool grows = nf->async && nf->no_buffering && off + len > file_size(nf);
    const bool pend = nf->async && nf->no_buffering && !grows;
    const bool wait = (!nf->async || grows) && can_block(k);
    if (later && len && va && (pend || wait)) {
        const IoRun run = {va, len};
        if (disc_read_later(k, nf, a, &run, 1, off, len, wait, 0, true)) {
            file_wrote(nf);
            io_moved(k, nf, a[7], off + len);
            if (g_trace_io) {
                nc_log("xbased-native-io", "write %s +%llx %u from %08x %s%s%s", nf->path, (unsigned long long)off, len,
                       va, grows ? "waited for (it grows the file)" : wait ? "waited for" : "pending",
                       a[1] ? " event" : "", a[2] ? " apc" : "");
            }
            if (wait) {
                nc_ke_block(k);         /* the write's status replaces this when it completes */
            } else {
                io_status(k, a[4], STATUS_PENDING, 0);  /* until it completes (pended_status) */
            }
            return STATUS_PENDING;
        }
    }
    ssize_t n = nc_fs_pwrite(nf->fd, src, len, (int64_t)off);
    sizes_changed();
    uint32_t st = n == (ssize_t)len ? NC_STATUS_SUCCESS : 0xC000007Fu; /* STATUS_DISK_FULL */
    if (n > 0) {
        file_wrote(nf);
    }
    if (g_trace_io) {
        uint8_t b[8] = {0};
        if (n >= 8) {
            memcpy(b, src, 8);
        }
        nc_log("xbased-native-io", "write %s +%llx %u from %08x -> %08x [%02x%02x%02x%02x %02x%02x%02x%02x]", nf->path,
               (unsigned long long)off, len, va, st, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    }
    io_moved(k, nf, a[7], off + (n > 0 ? (uint64_t)n : 0));
    return io_finish(k, nf, a, st, n > 0 ? (uint32_t)n : 0, pend);   /* cached or growing: in the call */
}

/* NtWriteFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset) */
static uint64_t NtWriteFile(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (!file_of(k, a[0])) {
        return NC_STATUS_INVALID_HANDLE;
    }
    if (!nc_kernel_resident(k, a[5], a[6], false)) {
        return 0;
    }
    nc_vm_will_read(a[5], a[6]); /* pwrite from a page without access fails rather than faults */
    return write_data(k, a, nc_vm_host(k->vm, a[5]), a[6], a[5], true);
}

/* NtWriteFileGather(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
 * SegmentArray, Length, ByteOffset): NtWriteFile from pages, SegmentArray
 * holding a page's address for each page of Length (NtReadFileScatter's
 * other half), gathered here into one buffer. XAPI's WriteFileGather, for
 * handles opened without the cache: Operation Flashpoint: Elite writes its
 * cache files through it in 8 KiB pieces at boot, and the core stopped at
 * the first (a black screen). */
static uint64_t NtWriteFileGather(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t len = a[6], pages = (uint32_t)(((uint64_t)len + NC_PAGE - 1) / NC_PAGE);
    if (!file_of(k, a[0])) {
        return NC_STATUS_INVALID_HANDLE;
    }
    if (!nc_kernel_resident(k, a[5], pages * 4, false)) {
        return 0;
    }
    for (uint32_t i = 0; i < pages; i++) {
        const uint32_t va = nc_vm_rd32(k->vm, a[5] + 4 * i) & ~(NC_PAGE - 1);
        if (!nc_kernel_resident(k, va, len - i * NC_PAGE < NC_PAGE ? len - i * NC_PAGE : NC_PAGE, false)) {
            return 0;
        }
    }
    uint8_t *buf = malloc(len ? len : 1);
    if (!buf) {
        return NC_STATUS_INSUFFICIENT_RESOURCES;
    }
    for (uint32_t i = 0; i < pages; i++) {
        const uint32_t va = nc_vm_rd32(k->vm, a[5] + 4 * i) & ~(NC_PAGE - 1);
        const uint32_t n = len - i * NC_PAGE < NC_PAGE ? len - i * NC_PAGE : NC_PAGE;
        nc_vm_will_read(va, n);
        memcpy(buf + i * NC_PAGE, nc_vm_host(k->vm, va), n);
    }
    const uint64_t r = write_data(k, a, buf, len, pages ? nc_vm_rd32(k->vm, a[5]) : 0, false);
    free(buf);
    return r;
}

/* ---------------------------------------------------------- information */

#ifndef _WIN32
static uint64_t host_time(const struct timespec *t)
{
    return (uint64_t)(t->tv_sec + 11644473600ll) * 10000000ull + (uint64_t)t->tv_nsec / 100;
}
#endif

/* Times, size and attributes common to the information classes. A hard
 * disk file's times are the host's own, as set (FileBasicInformation): on
 * Windows read as the file system keeps them, in UTC. The CRT's stat goes
 * through local time, out with the zone's rules for the file's date and
 * back with today's, and where those differ the time came back an hour
 * off: in Brazil, which kept summer time in January 2001 (the disc's files'
 * date) and keeps none now. Fable compares each file it copied to the Z:
 * cache with its disc original by that time; seen stale, the copy was made
 * again over a file in use, that failed, and Fable formatted the cache and
 * stopped at the dirty disc screen, both regions (#741). */
static void host_times(const char *path, const struct stat *st, uint64_t times[4])
{
#ifdef _WIN32
    (void)st;
    uint64_t ft[3] = {DISC_TIME, DISC_TIME, DISC_TIME};
    nc_file_times(path, ft);
    times[0] = ft[0];
    times[1] = ft[1];
    times[2] = times[3] = ft[2];
#else
    (void)path;
    times[0] = host_time(&st->st_ctim);
    times[1] = host_time(&st->st_atim);
    times[2] = times[3] = host_time(&st->st_mtim);
#endif
}

/* those of a file in memory: created, last read, last written, twice */
static void mem_times(const NcMemInfo *i, uint64_t times[4])
{
    const uint64_t ns[3] = {i->birth_ns, i->atime_ns, i->mtime_ns};
    for (int t = 0; t < 3; t++) {
        times[t] = ns[t] / 100 + 116444736000000000ull;     /* 1601 to 1970 */
    }
    times[3] = times[2];
}

/* those of a host's file or folder by its path; false (errno): not there */
static bool host_facts(const char *host, uint64_t times[4], uint64_t *size, uint32_t *attrs)
{
    if (nc_mem_path(host)) {
        NcMemInfo mi;
        if (!nc_mem_info(host, &mi)) {
            return false;
        }
        mem_times(&mi, times);
        *size = mi.size;
        *attrs = mi.dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        return true;
    }
#if defined(_WIN32) && !defined(XBASED_UWP)
    /* one query for its times and kind (stat, then the times, took two: a
     * trip to the server each from a network folder, #770) */
    NcEntryInfo ei;
    if (nc_file_info(host, &ei) != 0) {
        return false;
    }
    times[0] = ei.ft[0];
    times[1] = ei.ft[1];
    times[2] = times[3] = ei.ft[2];
    *size = ei.dir ? 0 : ei.size;
    *attrs = ei.dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
#else
    struct stat st;
    if (stat(host, &st) != 0) {
        return false;
    }
    host_times(host, &st, times);
    *size = S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size;
    *attrs = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
#endif
    return true;
}

static void file_facts(const NcFile *nf, uint64_t times[4], uint64_t *size, uint32_t *attrs)
{
    if (nf->kind == F_HOST && host_facts(nf->host, times, size, attrs)) {
#if defined(_WIN32) && !defined(XBASED_UWP)
        /* (an open file's size its handle's, as the file system has it this moment) */
        if (nf->fd >= 0 && *attrs == FILE_ATTRIBUTE_NORMAL) {
            *size = file_size(nf);
        }
#endif
        return;
    }
    times[0] = times[1] = times[2] = times[3] = DISC_TIME;
    *size = nf->is_dir ? 0 : file_size(nf);
    *attrs = (nf->is_dir ? FILE_ATTRIBUTE_DIRECTORY : 0) | (nf->kind == F_HOST ? 0 : FILE_ATTRIBUTE_READONLY);
    if (!*attrs) {
        *attrs = FILE_ATTRIBUTE_NORMAL;
    }
}

static void put64(uint8_t *p, uint64_t v)
{
    memcpy(p, &v, 8);
}

/* FILE_NETWORK_OPEN_INFORMATION: four times, AllocationSize, EndOfFile, FileAttributes (0x38). */
static void network_open_info(uint8_t *o, const uint64_t t[4], uint64_t size, uint32_t attrs)
{
    memset(o, 0, 0x38);
    for (int i = 0; i < 4; i++) {
        put64(o + 8 * i, t[i]);
    }
    put64(o + 0x20, nc_align_up((uint32_t)size, 4096));
    put64(o + 0x28, size);
    nc_wr32(o + 0x30, attrs);
}

/* NtQueryInformationFile(FileHandle, IoStatusBlock, FileInformation, Length, FileInformationClass) */
static uint64_t NtQueryInformationFile(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcFile *nf = file_of(k, a[0]);
    if (!nf) {
        return NC_STATUS_INVALID_HANDLE;
    }
    uint8_t o[0x38];                    /* the largest class's; the caller's buffer once it fits */
    uint64_t t[4], size;
    uint32_t attrs, len;
    file_facts(nf, t, &size, &attrs);
    switch (a[4]) {
    case 4: /* FileBasicInformation: times, FileAttributes */
        len = 0x28;
        memset(o, 0, len);
        for (int i = 0; i < 4; i++) {
            put64(o + 8 * i, t[i]);
        }
        nc_wr32(o + 0x20, attrs);
        break;
    case 5: /* FileStandardInformation: AllocationSize, EndOfFile, NumberOfLinks, DeletePending, Directory */
        len = 0x18;
        memset(o, 0, len);
        put64(o, nc_align_up((uint32_t)size, 4096));
        put64(o + 8, size);
        nc_wr32(o + 0x10, 1);
        o[0x15] = nf->is_dir;
        break;
    case 14: /* FilePositionInformation */
        len = 8;
        put64(o, nf->pos);
        break;
    case 6: { /* FileInternalInformation: IndexNumber, one per file on its volume */
        /* GetFileInformationByHandle asks for it and gives up without it,
         * leaving the rest unset: DOA3 sized its cache copy of loadfile.afs
         * from that garbage and waited for the last chunk forever. */
        uint64_t index = 0;
        struct stat st;
        if (nf->kind == F_DISC) {
            index = nf->disc.sector;
        } else if (nf->kind == F_HOST && nc_fs_stat(nf->host, &st) == 0) {
            index = (uint64_t)st.st_ino;
        }
        len = 8;
        put64(o, index);
        break;
    }
    case 34: /* FileNetworkOpenInformation */
        len = 0x38;
        network_open_info(o, t, size, attrs);
        if (g_trace_io) {
            uint64_t v[7];
            memcpy(v, o, sizeof(v));
            nc_log("xbased-native-io", "network open info %s: times %llx %llx %llx %llx alloc %llx size %llx attrs %x",
                   nf->path, (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2],
                   (unsigned long long)v[3], (unsigned long long)v[4], (unsigned long long)v[5], (unsigned)v[6]);
        }
        break;
    case 17: /* FileAlignmentInformation */
        len = 4;
        nc_wr32(o, 0);
        break;
    default:
        nc_log("xbased-native-io", "query information class %u on %s not implemented", a[4], nf->path);
        io_status(k, a[1], 0xC0000003u, 0); /* STATUS_INVALID_INFO_CLASS */
        return 0xC0000003u;
    }
    if (a[3] < len) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    memcpy(nc_vm_host(k->vm, a[2]), o, len);
    io_status(k, a[1], NC_STATUS_SUCCESS, len);
    return NC_STATUS_SUCCESS;
}

/* NtSetInformationFile(FileHandle, IoStatusBlock, FileInformation, Length, FileInformationClass) */
static uint64_t NtSetInformationFile(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcFile *nf = file_of(k, a[0]);
    if (!nf) {
        return NC_STATUS_INVALID_HANDLE;
    }
    g_hdd_gen++;
    const uint8_t *in = nc_vm_host(k->vm, a[2]);
    uint64_t v;
    uint32_t st = NC_STATUS_SUCCESS;
    switch (a[4]) {
    case 14: /* FilePositionInformation */
        memcpy(&v, in, 8);
        nf->pos = v;
        break;
    case 19: /* FileAllocationInformation (the size is FATX's to keep: nothing to do) */
        if (nf->kind == F_HOST && !nf->is_dir && !handle_can_write(nf, "allocation size of")) {
            st = STATUS_ACCESS_DENIED;
        }
        break;
    case 4: /* FileBasicInformation: Creation, LastAccess, LastWrite, Change times; 0 keeps one */
        if (nf->kind == F_HOST && !nf->is_dir) {
            /* Forza's installer stamps each copy with its source's time and
             * recopies a Z: file whose LastWriteTime is over 4 s off it. */
            struct timespec ts[2];
            for (int i = 0; i < 2; i++) {
                memcpy(&v, in + 8 + 8 * i, 8);
                if (v && v != ~0ull) {
                    const int64_t unix100 = (int64_t)v - 116444736000000000ll;
                    ts[i].tv_sec = (time_t)(unix100 / 10000000);
                    ts[i].tv_nsec = (long)(unix100 % 10000000) * 100;
                    if (ts[i].tv_nsec < 0) {
                        ts[i].tv_sec--;
                        ts[i].tv_nsec += 1000000000;
                    }
                } else {
                    ts[i].tv_sec = 0;
                    ts[i].tv_nsec = UTIME_OMIT;
                }
            }
            if ((nf->fd >= 0 ? nc_fs_futimens(nf->fd, ts) : nc_fs_utimens(nf->host, ts)) != 0) {
                nc_log("xbased-native-io", "set times on %s: %s", nf->path, strerror(errno));
            }
        }
        break;
    case 20: { /* FileEndOfFileInformation */
        memcpy(&v, in, 8);
        const uint64_t was = file_size(nf);
        const bool cut = nf->kind == F_HOST && nf->fd >= 0 && handle_can_write(nf, "end of file of") &&
                         nc_fs_ftruncate(nf->fd, (int64_t)v) == 0;
        sizes_changed();
        if (!cut) {
            st = STATUS_ACCESS_DENIED;
        } else {
            file_wrote(nf);
            if (v > was) {
                regrow(nf, was, v);
            }
        }
        break;
    }
    case 30: { /* FileCompletionInformation: Port, Key (CreateIoCompletionPort) */
        enum NcObType type;
        const uint32_t port = nc_ob_lookup(k, nc_rd32(in), &type);
        if (!port || type != NC_OB_IOCOMPLETION) {
            st = NC_STATUS_INVALID_HANDLE;
        } else {
            NcFilePort *fp = &g_file_port[nf - g_files];
            nc_ob_reference(k, port);   /* the file's, until it closes */
            if (fp->port) {
                nc_ob_dereference(k, fp->port);
            }
            *fp = (NcFilePort){port, nc_rd32(in + 4)};
        }
        break;
    }
    case 13: /* FileDispositionInformation: DeleteFile */
        if (nf->kind == F_HOST && !nf->is_dir) {
            nf->del = in[0] != 0;                   /* the file goes at its last close (NcFile.del) */
        }
        if (in[0]) {
            if (nf->kind != F_HOST) {
                st = STATUS_ACCESS_DENIED;
            } else if (nf->is_dir && nc_fs_rmdir(nf->host) != 0) {
                st = errno == ENOTEMPTY ? STATUS_DIRECTORY_NOT_EMPTY : STATUS_ACCESS_DENIED;
            }
            /* deletes are few, and a save that loses a file is hard to trace back */
            char calls[96];
            nc_kernel_frame_chain(k, f, calls, sizeof(calls));
            nc_log("xbased-native-io", "delete %s -> %x (from %08x |%s)", nf->path, st,
                   nc_vm_rd32(k->vm, nc_frame_gpr(f, NC_ESP)), calls);
        }
        break;
    case 10: { /* FileRenameInformation: ReplaceIfExists, RootDirectory, FileName (ANSI_STRING) */
        /* The new name is relative to RootDirectory as an open's is: XAPI's
         * MoveFile passes "Z:\x" under \?? (Riddick's file cache renames each
         * finished X.tmp to X; read as a bare name every rename failed and
         * the cache never completed). */
        char name[1024], path[512], host[512];
        ansi(k, a[2] + 8, name, sizeof(name));
        const char *rel;
        int dev, exists = -1;
        if (nf->kind != F_HOST || !resolve_name(k, nc_rd32(in + 4), name, sizeof(name)) ||
            !canon(name, path, sizeof(path)) || (dev = device_of(path, &rel)) < 1 ||
            (exists = host_path(dev, rel, host, sizeof(host))) < 0) {
            st = exists < 0 && nf->kind == F_HOST ? STATUS_OBJECT_PATH_NOT_FOUND : STATUS_ACCESS_DENIED;
        } else if (exists && !in[0]) {
            st = STATUS_OBJECT_NAME_COLLISION;
        } else if (nc_fs_rename(nf->host, host) != 0) {
            st = errno == EXDEV ? 0xC00000D4u /* STATUS_NOT_SAME_DEVICE */ : STATUS_ACCESS_DENIED;
        } else {
            snprintf(nf->host, sizeof(nf->host), "%s", host);
            snprintf(nf->path, sizeof(nf->path), "%s", path);
        }
        if (st != NC_STATUS_SUCCESS) {
            nc_log("xbased-native-io", "rename %s to %s (replace %u) -> %x", nf->path, name, in[0], st);
        }
        break;
    }
    default:
        nc_log("xbased-native-io", "set information class %u on %s not implemented", a[4], nf->path);
        st = 0xC0000003u;
        break;
    }
    io_status(k, a[1], st, 0);
    return st;
}

/* A partition's cluster size in sectors: from its last format (this boot's,
 * or the superblock kept from an earlier one), else FATX's 16 KiB. */
static uint32_t cluster_sectors(int part)
{
    if (!g_cluster_sectors[part] && part >= 3) {
        uint8_t sb[12];
        raw_io(part, 0, sb, sizeof(sb), false);
        if (!memcmp(sb, "FATX", 4)) {
            g_cluster_sectors[part] = nc_rd32(sb + 8);
        }
    }
    return g_cluster_sectors[part] ? g_cluster_sectors[part] : 32;
}

/* Bytes the files under a partition's directory take, in whole clusters. */
static uint64_t g_usage_bytes, g_usage_cluster;

static int usage_add(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
    if (type == FTW_F) {
        g_usage_bytes += ((uint64_t)st->st_size + g_usage_cluster - 1) / g_usage_cluster * g_usage_cluster;
    }
    return 0;
}

static uint64_t partition_used(int part, uint32_t cluster_bytes)
{
    char dir[300];
    part_dir(part, dir, sizeof(dir));
    if (nc_mem_path(dir)) {
        return nc_mem_usage(dir, cluster_bytes ? cluster_bytes : 16384);
    }
    g_usage_bytes = 0;
    g_usage_cluster = cluster_bytes ? cluster_bytes : 16384;
    nftw(dir, usage_add, 16, FTW_PHYS);
    return g_usage_bytes;
}

/* The partitions' use, scanned by a thread of its own: every partition's as
 * the hard disk is set (nc_io_set_hdd_root), each again once its files have
 * changed (g_hdd_gen), at most every 2 s; a query answers at once with the
 * last scan's, and waits only for a partition's first. A scan walks every
 * file there (a title's saves and caches, everyone's): 230 ms over 4000 files
 * on the title's CPU when the query made it, Test Drive's three at its start. */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv, done;
    bool started;
    uint32_t want;                      /* partitions to scan (bit p) */
    uint64_t used[6], scanned_ns[6];
    uint32_t gen[6];                    /* g_hdd_gen as the scan started */
    uint32_t formats[6];                /* part_used_none's: a scan begun before one is stale */
    bool valid[6];
    bool stop;                          /* the run's end (nc_io_stop): the thread goes, the scans asked dropped */
    pthread_t thread;
} g_pu = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER};

static uint32_t cluster_sectors(int part);

static void *part_scan_thread(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_pu.mu);
    for (;;) {
        while (!g_pu.want && !g_pu.stop) {
            pthread_cond_wait(&g_pu.cv, &g_pu.mu);
        }
        if (g_pu.stop) {
            break;
        }
        const int part = __builtin_ctz(g_pu.want);
        g_pu.want &= ~(1u << part);
        const uint32_t gen = __atomic_load_n(&g_hdd_gen, __ATOMIC_RELAXED);
        const uint32_t formats = g_pu.formats[part];
        pthread_mutex_unlock(&g_pu.mu);
        const uint64_t used = partition_used(part, cluster_sectors(part) * 512u);
        pthread_mutex_lock(&g_pu.mu);
        if (formats != g_pu.formats[part]) {
            pthread_cond_broadcast(&g_pu.done);
            continue;                   /* formatted meanwhile: part_used_none's answer stands */
        }
        g_pu.used[part] = used;
        g_pu.scanned_ns[part] = mono_ns();
        g_pu.gen[part] = gen;
        g_pu.valid[part] = true;
        pthread_cond_broadcast(&g_pu.done);
    }
    pthread_mutex_unlock(&g_pu.mu);
    return NULL;
}

/* (g_pu.mu held) those partitions to the scan */
static void part_scan(uint32_t mask)
{
    if (!g_pu.started && !g_pu.stop) {
        g_pu.started = pthread_create(&g_pu.thread, NULL, part_scan_thread, NULL) == 0;
    }
    g_pu.want |= mask;
    pthread_cond_signal(&g_pu.cv);
}

static void part_prescan(void)
{
    pthread_mutex_lock(&g_pu.mu);
    part_scan(0x3Eu);                   /* partitions 1 - 5 */
    pthread_mutex_unlock(&g_pu.mu);
}

static uint64_t part_used(int part)
{
    pthread_mutex_lock(&g_pu.mu);
    const uint32_t bit = 1u << part;
    if (!g_pu.valid[part]) {
        part_scan(bit);
        while (g_pu.started && !g_pu.valid[part]) {
            pthread_cond_wait(&g_pu.done, &g_pu.mu);
        }
    } else if (g_pu.gen[part] != __atomic_load_n(&g_hdd_gen, __ATOMIC_RELAXED) && !(g_pu.want & bit) &&
               mono_ns() - g_pu.scanned_ns[part] > 2000000000ull) {
        part_scan(bit);                 /* (the answer the last scan's meanwhile) */
    }
    const uint64_t used = g_pu.used[part];
    pthread_mutex_unlock(&g_pu.mu);
    return used;
}

/* A file of size bytes deleted from a partition: its clusters off the use at
 * once, not at a later scan's answer. A title that trims its cache until the
 * drive reports room deletes an entry and asks again (Chase: Hollywood Stunt
 * Driver's loop at 00081210): with the answer from before the deletes it
 * deletes every entry, then hands the empty list's head (null) to its delete
 * and faults. */
static void part_used_drop(int part, uint64_t size)
{
    if (part < 1 || part > 5) {
        return;
    }
    const uint64_t cluster = (uint64_t)cluster_sectors(part) * 512u;
    const uint64_t bytes = cluster ? (size + cluster - 1) / cluster * cluster : size;
    pthread_mutex_lock(&g_pu.mu);
    if (g_pu.valid[part]) {
        g_pu.used[part] = g_pu.used[part] > bytes ? g_pu.used[part] - bytes : 0;
    }
    pthread_mutex_unlock(&g_pu.mu);
}

/* A partition formatted (its folder emptied, empty_later): nothing used, as
 * of now. The scan made as the hard disk was set saw what another title had
 * left on that cache drive, and the answers went on with it after the format:
 * Chase: Hollywood Stunt Driver, given the drive Halo had filled, formatted it
 * and was told 736 MiB of its 750 were used; its loading screen's cache trim
 * then found no entry to delete and faulted (a null read at 00081130). */
static void part_used_none(int part)
{
    if (part < 1 || part > 5) {
        return;
    }
    pthread_mutex_lock(&g_pu.mu);
    g_pu.used[part] = 0;
    g_pu.formats[part]++;
    g_pu.gen[part] = __atomic_load_n(&g_hdd_gen, __ATOMIC_RELAXED);
    g_pu.scanned_ns[part] = mono_ns();
    g_pu.valid[part] = true;
    g_pu.want &= ~(1u << part);
    pthread_cond_broadcast(&g_pu.done);     /* a query waiting for its first scan */
    pthread_mutex_unlock(&g_pu.mu);
}

/* Bytes the memory unit's files take, in whole 16 KB clusters (its folder
 * holds a few saves: walked on each query). */
static uint64_t g_mu_bytes;
static pthread_mutex_t g_mu_walk = PTHREAD_MUTEX_INITIALIZER;

static int mu_add(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
    if (type == FTW_F) {
        g_mu_bytes += ((uint64_t)st->st_size + 16383u) / 16384u * 16384u;
    } else if (type == FTW_D && ftw->level > 0) {
        g_mu_bytes += 16384u;               /* a folder's entries: a cluster of their own */
    }
    return 0;
}

static uint64_t mu_used(void)
{
    char dir[300];
    part_dir(PART_MU, dir, sizeof(dir));
    pthread_mutex_lock(&g_mu_walk);
    g_mu_bytes = 0;
    nftw(dir, mu_add, 16, FTW_PHYS);
    const uint64_t used = g_mu_bytes;
    pthread_mutex_unlock(&g_mu_walk);
    return used;
}

/* Volume information of the volume a file is on; *len receives the bytes written. */
static uint32_t volume_info(NcKernel *k, const NcFile *nf, uint32_t cls, uint32_t buf, uint32_t *len_out)
{
    const bool disc = nf->partition < 0 && nf->kind != F_HOST;
    uint8_t *o = nc_vm_host(k->vm, buf);
    uint32_t len;
    switch (cls) {
    case 1: /* FileFsVolumeInformation: CreationTime, SerialNumber, LabelLength, SupportsObjects, Label */
        len = 0x12;
        memset(o, 0, len);
        put64(o, DISC_TIME);
        nc_wr32(o + 8, disc ? 0x12345678u : 0x5678ABCDu);
        break;
    case 3: /* FileFsSizeInformation: TotalAllocationUnits, AvailableAllocationUnits,
               SectorsPerAllocationUnit, BytesPerSector */
    case 7: { /* FileFsFullSizeInformation: Total, CallerAvailable, ActualAvailable, Sectors, Bytes */
        uint64_t total, avail;
        uint32_t spu, bps;
        if (disc) {
            total = (uint64_t)7 * 1024 * 1024 * 1024 / 2048; /* a full DVD-9 */
            avail = 0;
            spu = 1;
            bps = 2048;
        } else {
#ifdef XBASED_UWP
            /* the host drive's free space caps the partition's; a drive
             * that won't say caps nothing: GTA San Andreas, told 0 on the
             * USB drive, saved nothing */
            struct statvfs vfs;
            const char *root = g_hdd_root;
            const bool known = statvfs(root, &vfs) == 0;
            uint64_t freeb = known ? (uint64_t)vfs.f_bavail * vfs.f_frsize : UINT64_MAX;
#else
            struct statvfs vfs;
            uint64_t freeb = statvfs(g_hdd_root, &vfs) == 0 ? (uint64_t)vfs.f_bavail * vfs.f_frsize : 0;
#endif
            const int part = nf->partition >= 1 && nf->partition <= 5 ? nf->partition : 1;
            if (nf->partition != PART_MU && nc_mem_path(nc_io_part_root(part))) {
                freeb = UINT64_MAX;     /* (its files aren't on the host's drive) */
            }
            spu = cluster_sectors(part);
            bps = 512;
            if (nf->partition == PART_MU) {
                /* the memory unit: its clusters but the root folder's free when
                 * empty, less its files' (the dashboard tells the total less
                 * the root's: 510 blocks, as of a unit the console formatted) */
                const uint64_t used = mu_used() / 16384u + 1;
                spu = 32;
                total = MU_CLUSTERS;
                avail = used < MU_CLUSTERS ? MU_CLUSTERS - used : 0;
                if (freeb / 16384u < avail) {
                    avail = freeb / 16384u;
                }
                goto sized;
            }
            /* The partition's own size, less what its files hold (a title
             * filling a cache drive sees it fill). The folders themselves have
             * no limit: Riddick's file cache copies what it opens and never
             * asks, so it outgrows a 750 MB drive (on hardware it apparently
             * doesn't; how is open). */
            const uint64_t cluster = (uint64_t)spu * 512u, size = part_bytes(part);
            const uint64_t used = part_used(part);
            uint64_t free_part = used < size ? size - used : 0;
            if (freeb < free_part) {
                free_part = freeb;
            }
            total = size / cluster;
            avail = free_part / cluster;
        }
    sized:
        if (cls == 3) {
            len = 0x18;
            put64(o, total);
            put64(o + 8, avail);
            nc_wr32(o + 0x10, spu);
            nc_wr32(o + 0x14, bps);
        } else {
            len = 0x20;
            put64(o, total);
            put64(o + 8, avail);
            put64(o + 0x10, avail);
            nc_wr32(o + 0x18, spu);
            nc_wr32(o + 0x1C, bps);
        }
        break;
    }
    case 4: /* FileFsDeviceInformation: DeviceType, Characteristics */
        len = 8;
        /* FILE_DEVICE_CD_ROM / FILE_DEVICE_MEMORY_UNIT / FILE_DEVICE_DISK */
        nc_wr32(o, disc ? 0x02u : nf->partition == PART_MU ? 0x3Au : 0x07u);
        nc_wr32(o + 4, disc || nf->partition == PART_MU ? 0x01u : 0u); /* FILE_REMOVABLE_MEDIA */
        break;
    case 5: { /* FileFsAttributeInformation: Attributes, MaxComponentNameLength, NameLength, Name */
        /* The Xbox's: GDFX the game disc's (XDVDFS), FATX the hard disk's.
         * XGetFilePhysicalSortKey knows the file control block by this name
         * (FILE_OBJECT_SIZE) and fails for another: with CDFS every disc
         * file's key was -1 (invalid parameter), and Fatal Frame II, which
         * sorts its load queue by them to read in disc order, read in
         * whatever order its sort left. */
        const char *fs = disc ? "GDFX" : "FATX";
        len = 12 + 4;
        nc_wr32(o, 0);
        nc_wr32(o + 4, 42);
        nc_wr32(o + 8, 4);
        memcpy(o + 12, fs, 4);
        break;
    }
    default:
        nc_log("xbased-native-io", "volume information class %u not implemented", cls);
        *len_out = 0;
        return 0xC0000003u;
    }
    *len_out = len;
    return NC_STATUS_SUCCESS;
}

/* NtQueryVolumeInformationFile(FileHandle, IoStatusBlock, FsInformation, Length, FsInformationClass) */
static uint64_t NtQueryVolumeInformationFile(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcFile *nf = file_of(k, a[0]);
    if (!nf) {
        return NC_STATUS_INVALID_HANDLE;
    }
    uint32_t len;
    const uint32_t st = volume_info(k, nf, a[4], a[2], &len);
    if (g_trace_io && (a[4] == 3 || a[4] == 7)) {
        const uint8_t *o = nc_vm_host(k->vm, a[2]);
        uint64_t total, avail;
        memcpy(&total, o, 8);
        memcpy(&avail, o + 8, 8);
        nc_log("xbased-native-io", "volume size of %s: %llu units, %llu free, %u sectors a unit", nf->path,
               (unsigned long long)total, (unsigned long long)avail, nc_rd32(o + (a[4] == 3 ? 0x10 : 0x18)));
    }
    io_status(k, a[1], st, len);
    return st;
}

/* IoQueryVolumeInformation(FileObject, FsInformationClass, Length, FsInformation, ReturnedLength):
 * the same, on a file object from ObReferenceObjectByHandle. */
static uint64_t IoQueryVolumeInformation(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (!a[0] || nc_rd16(nc_vm_host(k->vm, a[0])) != 5) { /* IO_TYPE_FILE */
        return 0xC0000008u; /* STATUS_INVALID_HANDLE */
    }
    const uint32_t i = nc_vm_rd32(k->vm, a[0] + FO_INDEX);
    if (i >= MAX_FILES || !g_files[i].used) {
        return 0xC0000008u;
    }
    uint32_t len;
    const uint32_t st = volume_info(k, &g_files[i], a[1], a[3], &len);
    if (a[4]) {
        nc_vm_wr32(k->vm, a[4], len);
    }
    return st;
}

/* ------------------------------------------------------------ directories */

typedef struct DirEntry {
    char name[64];
    uint64_t size;
    uint64_t times[4];                  /* creation, access, write, change */
    bool dir;
} DirEntry;
/* a listing's entries at most: a folder's whole listing (a disc folder up to
 * NC_DISC_DIR_MAX holds fewer); it grows as it's read. At 2048, Super Monkey
 * Ball Deluxe's media\stage_eu (2538 files) lost its last ones and the game's
 * FindFirstFile("STAGE398.lz") found nothing: GCDVDEmu.cpp's Fatal Error. */
#define LISTING_MAX (1u << 20)

/* A listing holds only the entries its enumeration's mask matches: a
 * FindFirstFile of one name listed the whole folder, a host folder with a
 * stat per entry, and Armed and Dangerous looks each sound up twice in its
 * cache partition (~390 files) as a level loads: 16 ms a call on Windows, the
 * guest's CPU held, the level's first seconds at half its rate (#365). */
typedef struct DirList {
    DirEntry *e;
    unsigned n, cap;
    const char *mask;
} DirList;

static DirEntry *dir_add(DirList *l)
{
    if (l->n == l->cap) {
        const unsigned c = l->cap >= LISTING_MAX / 2 ? LISTING_MAX : l->cap ? l->cap * 2 : 64;
        DirEntry *e = c > l->cap ? realloc(l->e, c * sizeof(DirEntry)) : NULL;
        if (!e) {
            return NULL;
        }
        l->e = e;
        l->cap = c;
    }
    DirEntry *d = &l->e[l->n++];
    d->times[0] = d->times[1] = d->times[2] = d->times[3] = DISC_TIME;
    return d;
}

/* A disc directory's entries (nc_disc_dir_each: its tree in order, then what
 * the tree doesn't reach) */
static bool disc_list_entry(void *ctx, const uint8_t *e)
{
    DirList *l = ctx;
    const uint8_t nlen = e[13];
    char name[sizeof(l->e->name)];
    if (nlen < sizeof(name)) {
        memcpy(name, e + 14, nlen);
        name[nlen] = 0;
        if (!wildcard(l->mask, name)) {
            return false;
        }
        DirEntry *d = dir_add(l);
        if (!d) {
            return true;
        }
        memcpy(d->name, name, nlen + 1u);
        d->size = nc_rd32(e + 8);
        d->dir = (e[12] & 0x10) || disc_lost_folder(name, d->size, e[12]);
    }
    return false;
}

/* A mod's file or folder in a disc folder's listing (nc_disc_overlay_list):
 * a replaced file with its new size, an added one at the end, a disc file
 * gone (one shown under another name) out of it. */
static void ov_entry(void *ctx, const char *name, uint32_t size, bool is_dir, bool gone)
{
    DirList *l = ctx;
    if (!wildcard(l->mask, name)) {
        return;     /* nor was the disc's file it replaces */
    }
    for (unsigned i = 0; i < l->n; i++) {
        if (!strcasecmp(l->e[i].name, name)) {
            if (gone) {
                memmove(&l->e[i], &l->e[i + 1], (l->n - i - 1) * sizeof(*l->e));
                l->n--;
                return;
            }
            l->e[i].size = size;
            l->e[i].dir = is_dir;
            return;
        }
    }
    if (gone) {
        return;
    }
    DirEntry *e = strlen(name) < sizeof(l->e->name) ? dir_add(l) : NULL;
    if (e) {
        snprintf(e->name, sizeof(e->name), "%s", name);
        e->size = size;
        e->dir = is_dir;
    }
}

#if defined(_WIN32) && !defined(XBASED_UWP)
struct HostList {
    DirList *l;
    bool full;
};

static void list_host_entry(void *ud, const char *name, const NcEntryInfo *info)
{
    struct HostList *c = ud;
    char guest[512];
    nc_name_from_host(name, guest, sizeof(guest));
    if (c->full || strlen(guest) >= sizeof(c->l->e->name) || !wildcard(c->l->mask, guest)) {
        return;
    }
    DirEntry *e = dir_add(c->l);
    if (!e) {
        c->full = true;
        return;
    }
    snprintf(e->name, sizeof(e->name), "%s", guest);
    e->dir = info->dir;
    e->size = info->dir ? 0 : info->size;
    e->times[0] = info->ft[0];
    e->times[1] = info->ft[1];
    e->times[2] = e->times[3] = info->ft[2];
}
#endif

static void list_mem_entry(void *ud, const char *name, const NcMemInfo *info)
{
    DirList *l = ud;
    char guest[512];
    nc_name_from_host(name, guest, sizeof(guest));
    DirEntry *e = strlen(guest) < sizeof(l->e->name) && wildcard(l->mask, guest) ? dir_add(l) : NULL;
    if (e) {
        snprintf(e->name, sizeof(e->name), "%s", guest);
        e->dir = info->dir;
        e->size = info->size;
        mem_times(info, e->times);
    }
}

/* the folder's entries into l (l->e: the caller's to free) */
static void list_dir(NcKernel *k, const NcFile *nf, DirList *l)
{
    if (nf->kind != F_HOST) {
        if (nf->disc.size && nf->disc.size <= NC_DISC_DIR_MAX && nf->disc.sector < NC_DISC_OVERLAY) {
            uint8_t *dir = malloc(nf->disc.size);
            if (dir && nc_disc_read(k->disc, &nf->disc, 0, dir, nf->disc.size)) {
                nc_disc_dir_each(dir, nf->disc.size, disc_list_entry, l);
            }
            free(dir);
        }
        const char *rel;
        if (k->disc->ov && device_of(nf->path, &rel) == -1) {
            nc_disc_overlay_list(k->disc, rel, ov_entry, l);
        }
        return;
    }
    if (nc_mem_path(nf->host)) {
        nc_mem_each(nf->host, list_mem_entry, l);
        return;
    }
#if defined(_WIN32) && !defined(XBASED_UWP)
    /* one listing with each entry's kind, size and times (stat and the times
     * for each name were two queries more each, #770) */
    struct HostList c = {l, false};
    if (nc_dir_each(nf->host, list_host_entry, &c) == 0) {
        return;
    }
#endif
    DIR *d = opendir(nf->host);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        char guest[512];
        nc_name_from_host(de->d_name, guest, sizeof(guest));
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") || strlen(guest) >= sizeof(l->e->name) ||
            !wildcard(l->mask, guest)) {
            continue;
        }
        char p[600];
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", nf->host, de->d_name);
        DirEntry *e = dir_add(l);
        if (!e) {
            break;
        }
        snprintf(e->name, sizeof(e->name), "%s", guest);
        const bool there = stat(p, &st) == 0;
        e->dir = there && S_ISDIR(st.st_mode);
        e->size = e->dir || !there ? 0 : (uint64_t)st.st_size;
        if (there) {
            host_times(p, &st, e->times);
        }
    }
    if (d) {
        closedir(d);
    }
}

static int by_write_time(const void *a, const void *b)
{
    const DirEntry *x = *(DirEntry *const *)a, *y = *(DirEntry *const *)b;
    return x->times[2] != y->times[2] ? (x->times[2] > y->times[2]) - (x->times[2] < y->times[2]) : (x > y) - (x < y);
}

/* A title's saves (the folder with its ID as its name), no two written in the
 * same second: a console takes longer than that to make one, but copied here
 * together they were. Tony Hawk's Underground sorts them by that date, equal
 * ones changing places for ever, and never left its loading screen (#646). A
 * later one is given FATX's step, two seconds, after the one before. */
static void saves_apart(const char *path, DirList *l)
{
    const char *id = strrchr(path, '\\');
    if (!id || strlen(id) != 9 || strspn(id + 1, "0123456789abcdefABCDEF") != 8) {
        return;
    }
    DirEntry **d = malloc((l->n + 1) * sizeof(*d));
    unsigned n = 0;
    for (unsigned i = 0; d && i < l->n; i++) {
        if (l->e[i].dir) {
            d[n++] = &l->e[i];
        }
    }
    if (n > 1) {
        qsort(d, n, sizeof(*d), by_write_time);
    }
    const uint64_t sec = 10000000;
    for (unsigned i = 1; i < n; i++) {
        const uint64_t last = d[i - 1]->times[2] / sec;
        if (d[i]->times[2] / sec <= last) {
            d[i]->times[2] = d[i]->times[3] = (last + 2) * sec;
        }
    }
    free(d);
}

/* NtQueryDirectoryFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, FileInformation,
 *   Length, FileInformationClass, FileMask, RestartScan): one entry per call.
 * FILE_DIRECTORY_INFORMATION: NextEntryOffset, FileIndex, four times, EndOfFile, AllocationSize,
 * FileAttributes 0x38, FileNameLength 0x3C, FileName (ANSI) 0x40. */
static uint64_t NtQueryDirectoryFile(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcFile *nf = file_of(k, a[0]);
    if (!nf || !nf->is_dir) {
        return nf ? STATUS_INVALID_DEVICE_REQUEST : NC_STATUS_INVALID_HANDLE;
    }
    if (a[7] != 1) {
        nc_log("xbased-native-io", "directory information class %u not implemented", a[7]);
        return 0xC0000003u;
    }
    char mask[128] = "*";
    if (a[8]) {
        ansi(k, a[8], mask, sizeof(mask));
        if (!mask[0]) {
            snprintf(mask, sizeof(mask), "*"); /* an empty mask matches everything */
        }
    } else if (nf->listing) {
        /* FindNextFile passes no name: the enumeration goes on with its first
         * call's mask, as NT keeps it per handle. Read as '*', Riddick's
         * FindFirstFile("_filler???") / FindNextFile loop deleting its save
         * fillers deleted every file of the save, SaveMeta.xbx and its profile
         * with them, and the next checkpoint failed (a null object, then an
         * unhandled CCException and KeBugCheck). */
        snprintf(mask, sizeof(mask), "%s", nf->mask);
    }
    if ((a[9] & 0xff) || strcmp(mask, nf->mask) != 0 || !nf->listing) {
        /* A new enumeration lists the directory once (NcFile.listing). */
        nf->dir_next = 0;
        snprintf(nf->mask, sizeof(nf->mask), "%s", mask);
        DirList l = {NULL, 0, 0, nf->mask};
        list_dir(k, nf, &l);
        saves_apart(nf->path, &l);
        free(nf->listing);
        nf->listing = l.e ? l.e : malloc(sizeof(DirEntry));
        nf->nlisting = nf->listing ? l.n : 0;
    }
    const DirEntry *entries = nf->listing;
    const unsigned n = nf->nlisting;
    unsigned i = nf->dir_next;
    while (i < n && !wildcard(nf->mask, entries[i].name)) {
        i++;
    }
    uint32_t st;
    if (g_trace_io) {
        nc_log("xbased-native-io", "list %s mask '%s' (%u entries): %s", nf->path, nf->mask, n,
               i < n ? entries[i].name : "no more");
    }
    if (i >= n) {
        st = nf->dir_next == 0 ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
        if (st == STATUS_NO_SUCH_FILE && g_io_logs.no_match++ < 50) {
            nc_log("xbased-native-io", "list %s mask '%s': nothing matches (%u entries)", nf->path, nf->mask, n);
        }
        io_status(k, a[4], st, 0);
        complete(k, a);
        return st;
    }
    nf->dir_next = i + 1;
    const DirEntry *e = &entries[i];
    const uint32_t nlen = (uint32_t)strlen(e->name);
    if (a[6] < 0x40 + nlen) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    uint8_t *o = nc_vm_host(k->vm, a[5]);
    memset(o, 0, 0x40);
    nc_wr32(o + 4, i);
    /* a hard disk entry's times are its file's (file_facts), as a query
     * of the file itself gives them: XFindFirstSaveGame's date of a save is
     * its folder's write time, and at the disc's 2001-01-01 Blade II showed
     * every save as made then (#237) */
    for (int t = 0; t < 4; t++) {
        put64(o + 8 + 8 * t, e->times[t]);
    }
    put64(o + 0x28, e->size);
    put64(o + 0x30, nc_align_up((uint32_t)e->size, 4096));
    nc_wr32(o + 0x38, e->dir ? FILE_ATTRIBUTE_DIRECTORY : (nf->kind == F_HOST ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_READONLY));
    nc_wr32(o + 0x3C, nlen);
    memcpy(o + 0x40, e->name, nlen);
    io_status(k, a[4], NC_STATUS_SUCCESS, 0x40 + nlen);
    complete(k, a);
    return NC_STATUS_SUCCESS;
}

/* ------------------------------------------------------- path operations */

/* The attributes of a file or folder of the hard disk by its name, with one
 * query of the host's. Opened for them (do_open), every folder on its way was
 * looked up and the file itself opened and closed: the console dashboard's
 * Memory page asks for those of every icon it shows, some twenty, at each
 * frame, and its scrolling fell to 34 to 55 fps (#937). False: do_open's to
 * answer, as for a name the host has another way (host_name.h, a short name
 * with its ~) and a file open now (one deleted; its size its handle's). */
static bool host_query(NcKernel *k, uint32_t oa, uint64_t t[4], uint64_t *size, uint32_t *attrs, uint32_t *st)
{
    char name[512], path[512], host[512], enc[512];
    const char *rel;
    ansi(k, nc_vm_rd32(k->vm, oa + 4), name, sizeof(name));
    if (g_trace_io || !resolve_name(k, nc_vm_rd32(k->vm, oa), name, sizeof(name)) ||
        !canon(name, path, sizeof(path))) {
        return false;
    }
    const int part = device_of(path, &rel);
    if (part < 1 || part > PART_NUMBERS || !*rel) {
        return false;
    }
    for (int i = 0; i < g_files_end; i++) {
        const NcFile *o = &g_files[i];
        if (o->used && o->kind == F_HOST && !o->is_dir && nc_name_same(o->path, path)) {
            return false;
        }
    }
    part_dir(part, host, sizeof(host));
    part_made(part, host);
    size_t len = strlen(host);
    snprintf(name, sizeof(name), "%s", rel);
    char *save = NULL;
    for (char *tok = strtok_r(name, "\\", &save); tok; tok = strtok_r(NULL, "\\", &save)) {
        nc_name_to_host(tok, enc, sizeof(enc));
        const size_t n = strlen(enc);
        if (strpbrk(enc, "=~*?/:") || !strcmp(enc, ".") || !strcmp(enc, "..") || len + n + 2 > sizeof(host)) {
            return false;
        }
        host[len++] = '/';
        memcpy(host + len, enc, n + 1);
        len += n;
    }
    if (host_facts(host, t, size, attrs)) {
        *st = NC_STATUS_SUCCESS;
        nc_kernel_trace_trigger(path);
        return true;
    }
    *st = STATUS_OBJECT_NAME_NOT_FOUND;
    return errno == ENOENT && g_parts.ci[part];     /* (case ignored there: it has no other name) */
}

/* NtQueryFullAttributesFile(ObjectAttributes, FileInformation (FILE_NETWORK_OPEN_INFORMATION)) */
static uint64_t NtQueryFullAttributesFile(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint64_t t[4], size;
    uint32_t h = 0, info = 0, attrs, st;
    if (host_query(k, a[0], t, &size, &attrs, &st)) {
        if (st == NC_STATUS_SUCCESS) {
            network_open_info(nc_vm_host(k->vm, a[1]), t, size, attrs);
        }
        return st;
    }
    st = do_open(k, 0, 7, a[0], FILE_OPEN, 0, &h, &info);
    if (st != NC_STATUS_SUCCESS) {
        return st;
    }
    file_facts(file_of(k, h), t, &size, &attrs);
    network_open_info(nc_vm_host(k->vm, a[1]), t, size, attrs);
    nc_ob_close(k, h);
    return NC_STATUS_SUCCESS;
}

/* NtDeleteFile(ObjectAttributes) */
static uint64_t NtDeleteFile(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    g_hdd_gen++;
    char name[512], path[512], host[512];
    ansi(k, nc_vm_rd32(k->vm, a[0] + 4), name, sizeof(name));
    if (!resolve_name(k, nc_vm_rd32(k->vm, a[0]), name, sizeof(name))) {
        return NC_STATUS_INVALID_HANDLE;
    }
    const char *rel;
    int dev;
    if (!canon(name, path, sizeof(path)) || (dev = device_of(path, &rel)) < 1) {
        nc_log("xbased-native-io", "delete %s: no such drive", name);
        return STATUS_ACCESS_DENIED;    /* the disc, the raw disk: no file system to delete in */
    }
    if (host_path(dev, rel, host, sizeof(host)) != 1) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    struct stat st;
    bool dir = nc_fs_stat(host, &st) == 0 && S_ISDIR(st.st_mode);
    NcFile *open_on = dir ? NULL : file_other(NULL, host, false);
    if (open_on) {
        open_on->del = true;                        /* it goes with the last handle on it */
        nc_log("xbased-native-io", "delete %s: at its last close (from %08x)", path,
               nc_vm_rd32(k->vm, nc_frame_gpr(f, NC_ESP)));
        return NC_STATUS_SUCCESS;
    }
    const uint32_t r = (dir ? nc_fs_rmdir(host) : nc_fs_unlink(host)) == 0 ? NC_STATUS_SUCCESS : STATUS_ACCESS_DENIED;
    if (r == NC_STATUS_SUCCESS && !dir) {
        part_used_drop(dev, (uint64_t)st.st_size);
    }
    nc_log("xbased-native-io", "delete %s: %s (from %08x)", path, r == NC_STATUS_SUCCESS ? "done" : strerror(errno),
           nc_vm_rd32(k->vm, nc_frame_gpr(f, NC_ESP)));
    return r;
}

/* NtFlushBuffersFile(FileHandle, IoStatusBlock) */
static uint64_t NtFlushBuffersFile(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcFile *nf = file_of(k, a[0]);
    if (nf && nf->fd >= 0) {
        flush_later(nf);
    }
    io_status(k, a[1], NC_STATUS_SUCCESS, 0);
    return NC_STATUS_SUCCESS;
}

#define IOCTL_DISK_GET_DRIVE_GEOMETRY  0x00070000u
#define IOCTL_DISK_GET_PARTITION_INFO  0x00074004u

/* Disk ioctls on the hard disk's partitions; returns the output length. */
static uint32_t disk_ioctl(const NcFile *nf, uint32_t code, uint8_t *out, uint32_t out_len, uint32_t *status)
{
    const int part = nf->partition;
    if (part == PART_MU) {
        /* the memory unit: 16384 sectors, one partition of all of them */
        if (code == IOCTL_DISK_GET_DRIVE_GEOMETRY && out_len >= 24) {
            put64(out, MU_BYTES / 512);
            nc_wr32(out + 8, 11); /* RemovableMedia */
            nc_wr32(out + 12, 1);
            nc_wr32(out + 16, 1);
            nc_wr32(out + 20, 512);
            return 24;
        }
        if (code == IOCTL_DISK_GET_PARTITION_INFO && out_len >= 32) {
            memset(out, 0, 32);
            put64(out + 8, MU_BYTES);
            out[26] = 1;
            return 32;
        }
        *status = code == IOCTL_DISK_GET_DRIVE_GEOMETRY || code == IOCTL_DISK_GET_PARTITION_INFO
                      ? STATUS_BUFFER_TOO_SMALL : STATUS_INVALID_DEVICE_REQUEST;
        return 0;
    }
    if (part < 0 || part > 5) {
        *status = STATUS_INVALID_DEVICE_REQUEST;
        return 0;
    }
    switch (code) {
    case IOCTL_DISK_GET_DRIVE_GEOMETRY: /* Cylinders, MediaType, TracksPerCylinder, SectorsPerTrack, BytesPerSector */
        if (out_len < 24) {
            break;
        }
        put64(out, hdd_bytes() / 512);
        nc_wr32(out + 8, 12); /* FixedMedia */
        nc_wr32(out + 12, 1);
        nc_wr32(out + 16, 1);
        nc_wr32(out + 20, 512);
        return 24;
    case IOCTL_DISK_GET_PARTITION_INFO: /* StartingOffset, PartitionLength, HiddenSectors,
                                           PartitionNumber, Type, BootIndicator, Recognized, Rewrite */
        if (out_len < 32) {
            break;
        }
        memset(out, 0, 32);
        put64(out, k_partitions[part][0]);
        put64(out + 8, part ? part_bytes(part) : hdd_bytes());
        nc_wr32(out + 16, (uint32_t)(k_partitions[part][0] / 512));
        nc_wr32(out + 20, (uint32_t)part);
        out[26] = 1;
        return 32;
    default:
        *status = STATUS_INVALID_DEVICE_REQUEST;
        return 0;
    }
    *status = STATUS_BUFFER_TOO_SMALL;
    return 0;
}

/* IOCTL_SCSI_PASS_THROUGH_DIRECT to the DVD drive: a SCSI_PASS_THROUGH_DIRECT
 * (0x2C bytes: ScsiStatus +2, DataTransferLength +0xC, DataBuffer +0x14,
 * Cdb +0x1C). XAPI checks the disc with MODE SENSE(10) of the Xbox security
 * page (0x3E, the DVDX2 authentication page) and reboots to the dashboard
 * unless the drive reports the Xbox partition authenticated (Panzer Dragoon
 * Orta, XDK 4928): CDFValid, PartitionArea 1, Authentication. READ DVD
 * STRUCTURE of the security sector gets one the drive makes (xc.c
 * nc_xc_security_sector). Other commands read zeros. */
#define IOCTL_SCSI_PASS_THROUGH_DIRECT 0x4D014u

static void scsi_pass_through(NcKernel *k, uint32_t sptd, uint32_t len)
{
    if (!sptd || len < 0x2C) {
        return;
    }
    const uint8_t *cdb = nc_vm_host(k->vm, sptd + 0x1C);
    const uint32_t n = nc_vm_rd32(k->vm, sptd + 0x0C), buf = nc_vm_rd32(k->vm, sptd + 0x14);
    *(uint8_t *)nc_vm_host(k->vm, sptd + 2) = 0; /* SCSI status: good */
    if (!buf || !n) {
        return;
    }
    uint8_t *d = nc_vm_host(k->vm, buf);
    memset(d, 0, n);
    const uint32_t addr = (uint32_t)cdb[2] << 24 | (uint32_t)cdb[3] << 16 | (uint32_t)cdb[4] << 8 | cdb[5];
    if (cdb[0] == 0xAD && addr == 0xFF02FDFFu && cdb[6] == 0xFE && nc_xc_security_sector(k, d, n)) {
        nc_log("xbased-native-io", "scsi ad: the disc's security sector (%u bytes), the drive's own", n);
    } else if (cdb[0] == 0x5A && (cdb[2] & 0x3F) == 0x3E && n >= 13) {
        d[1] = (uint8_t)(n < 28 ? n - 2 : 26); /* mode data length: past itself */
        d[8] = 0x3E;                           /* the page, 0x12 bytes past its header */
        d[9] = 0x12;
        d[10] = 1;                             /* CDFValid */
        d[11] = 1;                             /* PartitionArea: the Xbox partition */
        d[12] = 1;                             /* Authentication */
    } else {
        nc_log("xbased-native-io", "scsi %02x (%u bytes): zeros", cdb[0], n);
    }
}

/* A cache drive's format (XMountUtilityDrive) locks and dismounts its
 * partition: there's no volume state here to hold or drop. */
#define FSCTL_LOCK_VOLUME     0x00090018u
#define FSCTL_UNLOCK_VOLUME   0x0009001Cu
#define FSCTL_DISMOUNT_VOLUME 0x00090020u

/* A memory unit's metadata: its superblock past the fixed fields (FATX's
 * volume metadata: the unit's name at 16, 32 UTF-16 characters, then the
 * online data), read for XMUNameFromDriveLetter (+16, 64 bytes) and written
 * as the dashboard names it. In: FSCTL_VOLUME_METADATA {ByteOffset,
 * TransferLength, TransferBuffer}, the offset in the superblock. Kept with
 * the unit's other raw sectors (raw_io), the superblock written whole. */
#define FSCTL_READ_VOLUME_METADATA  0x0009411Cu
#define FSCTL_WRITE_VOLUME_METADATA 0x00098120u
#define MU_META_AT 16u      /* the fixed fields before it: signature, id, cluster size, root */

static uint32_t mu_metadata(NcKernel *k, uint32_t in, uint32_t in_len, bool write)
{
    if (in_len < 12) {
        return 0xC000000Du;             /* STATUS_INVALID_PARAMETER */
    }
    const uint32_t off = nc_vm_rd32(k->vm, in), len = nc_vm_rd32(k->vm, in + 4), va = nc_vm_rd32(k->vm, in + 8);
    if (off < MU_META_AT || off > 4096 || len > 4096 - off || !va) {
        return 0xC000000Du;
    }
    uint8_t sb[4096];
    raw_io(PART_MU, 0, sb, sizeof(sb), false);
    if (memcmp(sb, "FATX", 4)) {
        mu_head(0, sb, sizeof(sb));     /* (none kept yet: the first format's) */
    }
    if (write) {
        memcpy(sb + off, nc_vm_host(k->vm, va), len);
        raw_io(PART_MU, 0, sb, sizeof(sb), true);
    } else {
        nc_vm_will_write(va, len);
        memcpy(nc_vm_host(k->vm, va), sb + off, len);
    }
    return NC_STATUS_SUCCESS;
}

/* NtFsControlFile / NtDeviceIoControlFile(FileHandle, Event, ApcRoutine, ApcContext,
 *   IoStatusBlock, ControlCode, InputBuffer, InputBufferLength, OutputBuffer, OutputBufferLength).
 * A code not known here fails as the kernel's own does (zeros and success let a
 * title carry on with them); each told once. 38 titles' first 20 s sent only
 * the ones handled. */
static uint64_t NtControlFile(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcFile *nf = file_of(k, a[0]);
    nc_log("xbased-native-io", "control %08x on %s (in %u, out %u)", a[5], nf ? nf->path : "?", a[7], a[9]);
    uint32_t status = NC_STATUS_SUCCESS, info = 0;
    if (nf && nf->partition >= 0 && (a[5] >> 16) == 7) { /* FILE_DEVICE_DISK */
        info = disk_ioctl(nf, a[5], a[8] ? nc_vm_host(k->vm, a[8]) : NULL, a[8] ? a[9] : 0, &status);
    } else if (a[5] == IOCTL_SCSI_PASS_THROUGH_DIRECT) {
        scsi_pass_through(k, a[6], a[7]);
    } else if (nf && nf->partition == PART_MU &&
               (a[5] == FSCTL_READ_VOLUME_METADATA || a[5] == FSCTL_WRITE_VOLUME_METADATA)) {
        status = mu_metadata(k, a[6], a[7], a[5] == FSCTL_WRITE_VOLUME_METADATA);
    } else if (a[5] != FSCTL_LOCK_VOLUME && a[5] != FSCTL_UNLOCK_VOLUME && a[5] != FSCTL_DISMOUNT_VOLUME) {
        uint32_t *const told = g_io_logs.control;
        unsigned i = 0;
        while (i < 16 && told[i] && told[i] != a[5]) {
            i++;
        }
        if (i < 16 && !told[i]) {
            told[i] = a[5];
            nc_log("xbased-native-io", "control %08x on %s: not known here (invalid device request)", a[5],
                   nf ? nf->path : "?");
        }
        status = STATUS_INVALID_DEVICE_REQUEST;
    }
    io_status(k, a[4], status, info);
    complete(k, a);
    return status;
}

/* IoSynchronousDeviceIoControlRequest(IoControlCode, DeviceObject, InputBuffer, InputBufferLength,
 *   OutputBuffer, OutputBufferLength, ReturnedOutputBufferLength, InternalDeviceIoControl) */
static uint64_t IoSynchronousDeviceIoControlRequest(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_log("xbased-native-io", "device control %08x on device %08x (out %u)", a[0], a[1], a[5]);
    if (a[4] && a[5]) {
        memset(nc_vm_host(k->vm, a[4]), 0, a[5]);
    }
    if (a[6]) {
        nc_vm_wr32(k->vm, a[6], 0);
    }
    return NC_STATUS_SUCCESS;
}

/* -------------------------------------------------------- symbolic links */

/* IoCreateSymbolicLink(SymbolicLinkName, DeviceName): a name already there stays
 * as it was, as on the console (the D: of a title launched from a folder, which
 * its start code would send back to the disc's root). */
static uint64_t IoCreateSymbolicLink(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    char name[64], target[256], canon_target[256];
    ansi(k, a[0], name, sizeof(name));
    ansi(k, a[1], target, sizeof(target));
    if (!canon(target, canon_target, sizeof(canon_target))) {
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }
    /* (its "\" at the end kept: a drive's root folder, not the volume) */
    const size_t n = strlen(target), c = strlen(canon_target);
    if (n && target[n - 1] == '\\' && c > 1 && c + 1 < sizeof(canon_target)) {
        memcpy(canon_target + c, "\\", 2);
    }
    const int had = link_find(name);
    if (had >= 0 && !g_link_ours[had]) {
        nc_log("xbased-native-io", "link %s -> %s: there already, to %s", name, canon_target, g_links[had].target);
        return STATUS_OBJECT_NAME_COLLISION;
    }
    return link_set(name, canon_target) ? NC_STATUS_SUCCESS : NC_STATUS_INSUFFICIENT_RESOURCES;
}

/* IoDeleteSymbolicLink(SymbolicLinkName) */
static uint64_t IoDeleteSymbolicLink(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    char name[64];
    ansi(k, a[0], name, sizeof(name));
    int i = link_find(name);
    if (i < 0) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    g_links[i].name[0] = 0;
    return NC_STATUS_SUCCESS;
}

/* NtOpenSymbolicLinkObject(LinkHandle, ObjectAttributes) */
static uint64_t NtOpenSymbolicLinkObject(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    char name[64];
    ansi(k, nc_vm_rd32(k->vm, a[1] + 4), name, sizeof(name));
    int i = link_find(name);
    if (i < 0) {
        nc_log("xbased-native-io", "symbolic link %s: none", name);
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    NcFile *nf = file_new();
    if (!nf) {
        return NC_STATUS_INSUFFICIENT_RESOURCES;
    }
    nf->kind = F_LINK;
    snprintf(nf->path, sizeof(nf->path), "%s", g_links[i].target);
    nc_vm_wr32(k->vm, a[0], file_handle(k, nf));
    return NC_STATUS_SUCCESS;
}

/* NtQuerySymbolicLinkObject(LinkHandle, LinkTarget (ANSI_STRING), ReturnedLength) */
static uint64_t NtQuerySymbolicLinkObject(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcFile *nf = file_of(k, a[0]);
    if (!nf || nf->kind != F_LINK) {
        return NC_STATUS_INVALID_HANDLE;
    }
    const uint16_t len = (uint16_t)strlen(nf->path);
    const uint16_t max = *(uint16_t *)nc_vm_host(k->vm, a[1] + 2);
    if (a[2]) {
        nc_vm_wr32(k->vm, a[2], len);
    }
    if (max < len) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    memcpy(nc_vm_host(k->vm, nc_vm_rd32(k->vm, a[1] + 4)), nf->path, len);
    *(uint16_t *)nc_vm_host(k->vm, a[1]) = len;
    return NC_STATUS_SUCCESS;
}

/* ------------------------------------------------------- device objects */

/* DEVICE_OBJECT (nxdk xboxkrnl.h, CC0): Type 0x00, Size 0x02, ReferenceCount
 * 0x04, DriverObject 0x08, MountedOrSelfDevice 0x0C, CurrentIrp 0x10, Flags
 * 0x14, DeviceExtension 0x18, DeviceType 0x1C, StartIoFlags 0x1D, StackSize
 * 0x1E, DeletePending 0x1F, SectorSize 0x20, AlignmentRequirement 0x24,
 * DeviceQueue 0x28 (KDEVICE_QUEUE: Type, Size, Busy, DeviceListHead),
 * DeviceLock 0x34 (KEVENT), StartIoKey 0x44; 0x48 bytes, the extension after it. */
#define DEVOBJ_SIZE     0x48u
#define DO_DEVICE_INITIALIZING 0x80u

static struct {
    char name[64];
    uint32_t object;
} g_devices[32];

static uint32_t device_named(const char *path)
{
    for (int i = 0; i < 32; i++) {
        if (g_devices[i].object && !strcasecmp(g_devices[i].name, path)) {
            return g_devices[i].object;
        }
    }
    return 0;
}

static void device_add(const char *path, uint32_t object)
{
    for (int i = 0; i < 32; i++) {
        if (!g_devices[i].object) {
            snprintf(g_devices[i].name, sizeof(g_devices[i].name), "%s", path);
            g_devices[i].object = object;
            return;
        }
    }
    nc_log("xbased-native-io", "device table full: %s not named", path);
}

static uint32_t device_new(NcKernel *k, uint32_t driver, uint32_t ext_size, uint32_t type)
{
    const uint32_t ext = nc_align_up(ext_size, 16);
    const uint32_t d = nc_ob_create(k, NC_OB_DEVICE, DEVOBJ_SIZE + ext);
    if (!d) {
        return 0;
    }
    uint8_t *p = nc_vm_host(k->vm, d);
    *(uint16_t *)p = 3; /* IO_TYPE_DEVICE */
    *(uint16_t *)(p + 2) = (uint16_t)(DEVOBJ_SIZE + ext);
    nc_vm_wr32(k->vm, d + 0x08, driver);
    nc_vm_wr32(k->vm, d + 0x14, DO_DEVICE_INITIALIZING);
    nc_vm_wr32(k->vm, d + 0x18, ext_size ? d + DEVOBJ_SIZE : 0);
    p[0x1C] = (uint8_t)type;
    p[0x1E] = 1; /* StackSize */
    nc_vm_wr32(k->vm, d + 0x24, 0);
    *(int16_t *)(p + 0x28) = 0x14;      /* DeviceQueueObject */
    p[0x2A] = 0x0C / 4;
    nc_vm_wr32(k->vm, d + 0x2C, d + 0x2C);
    nc_vm_wr32(k->vm, d + 0x30, d + 0x2C);
    p[0x34] = 1;                        /* DeviceLock: synchronization event, signaled */
    p[0x36] = 4;
    nc_vm_wr32(k->vm, d + 0x38, 1);
    nc_vm_wr32(k->vm, d + 0x3C, d + 0x3C);
    nc_vm_wr32(k->vm, d + 0x40, d + 0x3C);
    return d;
}

/* IoCreateDevice(DriverObject, DeviceExtensionSize, DeviceName, DeviceType, Exclusive, DeviceObject) */
static uint64_t IoCreateDevice(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    char name[128] = "", path[256] = "";
    if (a[2]) {
        ansi(k, a[2], name, sizeof(name));
        if (!canon(name, path, sizeof(path))) {
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }
        if (device_named(path)) {
            return STATUS_OBJECT_NAME_COLLISION;
        }
    }
    const uint32_t d = device_new(k, a[0], a[1], a[3]);
    if (!d) {
        return NC_STATUS_INSUFFICIENT_RESOURCES;
    }
    if (path[0]) {
        device_add(path, d);
    }
    nc_vm_wr32(k->vm, a[5], d);
    nc_log("xbased-native-io", "device %s created: type %02x, driver %08x, extension %u", path[0] ? path : "(unnamed)",
           a[3], a[0], a[1]);
    return NC_STATUS_SUCCESS;
}

/* IoDeleteDevice(DeviceObject) */
static uint64_t IoDeleteDevice(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    for (int i = 0; i < 32; i++) {
        if (g_devices[i].object == a[0]) {
            g_devices[i].object = 0;
        }
    }
    *((uint8_t *)nc_vm_host(k->vm, a[0]) + 0x1F) = 1; /* DeletePending */
    return 0;
}

/* ObReferenceObjectByName(ObjectName, Attributes, ObjectType, ParseContext, Object): devices only.
 * Created devices by name; the built-in disc and partitions on first reference. */
static uint64_t ObReferenceObjectByName(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    char name[512], path[512];
    ansi(k, a[0], name, sizeof(name));
    const char *rel;
    if (!canon(name, path, sizeof(path))) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    uint32_t d = device_named(path);
    if (!d) {
        if (device_of(path, &rel) == -2 || *rel) {
            nc_log("xbased-native-io", "reference by name %s: not found", name);
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        d = device_new(k, 0, 0, device_of(path, &rel) == -1 ? 0x02 : 0x07);
        if (!d) {
            return NC_STATUS_INSUFFICIENT_RESOURCES;
        }
        device_add(path, d);
    }
    nc_vm_wr32(k->vm, a[4], d);
    return NC_STATUS_SUCCESS;
}

void nc_io_register(NcKernel *k)
{
    g_trace_io = nc_devenv("NC_TRACE_IO") != NULL;
    link_set("\\??\\CdRom0:", "\\Device\\CdRom0");     /* the kernel's own, as on the Xbox (the dashboard's) */
    link_ours("\\??\\D:", "\\Device\\CdRom0");
    if (nc_chihiro_on()) {
        /* a Chihiro's media board: its file system (the game's folder) and
         * its communication area */
        link_ours("\\??\\mbfs:", "\\Device\\CdRom0");
        link_ours("\\??\\mbcom:", MBCOM_DEVICE);
        link_ours("\\??\\mbsys:", MBSYS_DEVICE);
    }
    nc_kernel_impl(k, "ExReadWriteRefurbInfo", ExReadWriteRefurbInfo);
    nc_kernel_impl(k, "IoDismountVolumeByName", IoDismountVolumeByName);

    nc_kernel_impl(k, "NtCreateFile", NtCreateFile);
    nc_kernel_impl(k, "NtOpenFile", NtOpenFile);
    nc_kernel_impl(k, "NtReadFile", NtReadFile);
    nc_kernel_impl(k, "NtReadFileScatter", NtReadFileScatter);
    nc_kernel_impl(k, "NtWriteFileGather", NtWriteFileGather);
    nc_kernel_impl(k, "NtWriteFile", NtWriteFile);
    nc_kernel_impl(k, "NtQueryInformationFile", NtQueryInformationFile);
    nc_kernel_impl(k, "NtSetInformationFile", NtSetInformationFile);
    nc_kernel_impl(k, "NtQueryVolumeInformationFile", NtQueryVolumeInformationFile);
    nc_kernel_impl(k, "NtQueryDirectoryFile", NtQueryDirectoryFile);
    nc_kernel_impl(k, "IoQueryVolumeInformation", IoQueryVolumeInformation);
    nc_kernel_impl(k, "NtQueryFullAttributesFile", NtQueryFullAttributesFile);
    nc_kernel_impl(k, "NtDeleteFile", NtDeleteFile);
    nc_kernel_impl(k, "NtFlushBuffersFile", NtFlushBuffersFile);
    nc_kernel_impl(k, "NtFsControlFile", NtControlFile);
    nc_kernel_impl(k, "NtDeviceIoControlFile", NtControlFile);
    nc_kernel_impl(k, "IoSynchronousDeviceIoControlRequest", IoSynchronousDeviceIoControlRequest);
    nc_kernel_impl(k, "IoCreateSymbolicLink", IoCreateSymbolicLink);
    nc_kernel_impl(k, "IoDeleteSymbolicLink", IoDeleteSymbolicLink);
    nc_kernel_impl(k, "NtOpenSymbolicLinkObject", NtOpenSymbolicLinkObject);
    nc_kernel_impl(k, "NtQuerySymbolicLinkObject", NtQuerySymbolicLinkObject);
    nc_kernel_impl(k, "ObReferenceObjectByName", ObReferenceObjectByName);
    nc_kernel_impl(k, "IoCreateDevice", IoCreateDevice);
    nc_kernel_impl(k, "IoDeleteDevice", IoDeleteDevice);
}

/* ---------------------------------------------------------- savestates */

unsigned nc_io_cache_partitions(void)
{
    /* the utility drive (XMountUtilityDrive's link) and any file open there */
    static const char hd[] = "\\Device\\Harddisk0\\Partition";
    unsigned mask = 0;
    for (unsigned i = 0; i < MAX_LINKS; i++) {
        const char *t = g_links[i].target;
        if (g_links[i].name[0] && prefix_ci(t, hd) && t[sizeof(hd) - 1] >= '3' && t[sizeof(hd) - 1] <= '5') {
            mask |= 1u << (t[sizeof(hd) - 1] - '0');
        }
    }
    for (unsigned i = 0; i < MAX_FILES; i++) {
        const NcFile *nf = &g_files[i];
        if (nf->used && nf->kind == F_HOST && nf->partition >= 3 && nf->partition <= 5) {
            mask |= 1u << nf->partition;
        }
    }
    return mask;
}

typedef struct NcFileState {
    uint32_t nfiles;
} NcFileState;

#define NC_DEF_SECTION FILE
#define NC_DEF_FILE "native/state/file.def"
#include "native/state/def.h"
#include "native/state/sections.h"

const char *nc_io_state_drain(NcKernel *k, uint64_t timeout_ns)
{
    /* The game's own save on E: half written: not a state to come back to
     * (E:\CACHE aside: Live's cache, written once and held open all the run).
     * Left alone for two seconds of the game's time it's whole, its handle
     * just kept: Legacy of Kain: Defiance holds its autosave.dat open all the
     * run, and no state of it could ever be saved (#832). */
    for (unsigned i = 0; i < MAX_FILES; i++) {
        const NcFile *nf = &g_files[i];
        if (nf->used && nf->kind == F_HOST && (nf->partition == 1 || nf->partition == PART_MU) && nf->wrote &&
            nc_ke_now_ns() - nf->wrote_ns < 2000000000ull && !strstr(nf->path, "\\partition1\\CACHE\\") &&
            !strstr(nf->path, "\\Partition1\\CACHE\\")) {
            nc_log("xbased-native-state", "%s is being written", nf->path);
            return "the game is writing its save; try again in a moment";
        }
    }
    /* the reads in flight land, and the kernel completes them (the host's
     * clock: the guest's stands still), the drive's time not waited out */
    __atomic_store_n(&g_io_hurry, true, __ATOMIC_RELEASE);
    for (uint64_t waited = 0;; waited += 1000000) {
        bool idle = true;
        for (unsigned d = 0; d < 2; d++) {
            pthread_mutex_lock(&g_readers[d].mu);
            idle &= g_readers[d].busy == g_readers[d].ndone;
            pthread_mutex_unlock(&g_readers[d].mu);
        }
        if (idle) {
            break;
        }
        if (waited > timeout_ns) {
            __atomic_store_n(&g_io_hurry, false, __ATOMIC_RELEASE);
            return "a disc read did not finish";
        }
        usleep(1000);
    }
    __atomic_store_n(&g_io_hurry, false, __ATOMIC_RELEASE);
    nc_irq_post_work();
    nc_io_poll(k);
    return NULL;
}

/* A state keeps the host files (NcFile.host, old_path) by their place in
 * the hdd folder ("Partition1/CACHE/LocalCache00.bin", ".overwrite/12-3"),
 * so it loads from a copy of the folder elsewhere, or on another system;
 * FILE v1..v3 states hold the absolute path of the folder they were made in. */
static bool is_sep(char c)
{
    return c == '/' || c == '\\';
}

/* The part of an absolute host path under its hdd folder: from the folder's
 * own child (PartitionN, .overwrite) on, or NULL. */
static const char *hdd_child(const char *p)
{
    for (const char *s = p; *s; s++) {
        if (!is_sep(*s)) {
            continue;
        }
        const char *c = s + 1;
        if ((!strncmp(c, "Partition", 9) && isdigit((unsigned char)c[9]) && (!c[10] || is_sep(c[10]))) ||
            (!strncmp(c, ".overwrite", 10) && is_sep(c[10]))) {
            return c;
        }
    }
    return NULL;
}

static void host_to_state(const char *host, char *out, size_t cap)
{
    const size_t n = strlen(g_hdd_root);
    const char *rel = !strncmp(host, g_hdd_root, n) && is_sep(host[n]) ? host + n + 1 : hdd_child(host);
    memset(out, 0, cap);                /* no trace of the folder past the name */
    snprintf(out, cap, "%s", rel ? rel : host);
}

/* The host path of a state's file in this run's hdd folder, or in memory if
 * it's on a cache drive (part, the file's); false if it doesn't fit. */
static bool host_from_state(char *p, size_t cap, int part)
{
    const char *root = nc_io_part_root(part);
    const bool abs = is_sep(p[0]) || (isalpha((unsigned char)p[0]) && p[1] == ':');
    const char *rel = abs ? hdd_child(p) : p;
    if (!p[0] || !rel) {
        return true;                    /* kept as it is */
    }
    char out[600];
    const int n = snprintf(out, sizeof(out), "%s/%s", root, rel);
    if (n < 0 || (size_t)n >= cap) {
        return false;
    }
    for (char *c = out + strlen(root) + 1; *c; c++) {
        if (*c == '\\') {
            *c = '/';
        }
    }
    memcpy(p, out, (size_t)n + 1);
    return true;
}

/* A state is a file that may come from anywhere, and the host paths of the
 * files it has open are opened for reading and writing as it is loaded
 * (and deleted at their close, if it says so) for code the same state
 * brings: one made for it could reach any file of the user's. A path it
 * names has to be inside this run's hdd folder (or in memory), with no ".."
 * on the way. */
static bool host_inside_hdd(const char *p)
{
    if (!p[0]) {
        return true;
    }
    const char *root = nc_mem_path(p) ? NC_MEM_ROOT : g_hdd_root;
    const size_t n = strlen(root);
    if (strncmp(p, root, n) || !is_sep(p[n])) {
        return false;
    }
    for (const char *c = p + n; *c;) {
        while (is_sep(*c)) {
            c++;
        }
        const char *e = c;
        while (*e && !is_sep(*e)) {
            e++;
        }
        if (e - c == 2 && c[0] == '.' && c[1] == '.') {
            return false;
        }
        c = e;
    }
    return true;
}

bool nc_file_state_save(NcBuf *b)
{
    NcFileState st = {0};
    for (unsigned i = 0; i < MAX_FILES; i++) {
        st.nfiles += g_files[i].used;
    }
    nc_rec_put(b, &nc_rec_NcFileState, &st);
    nc_recs_put(b, &nc_rec_NcLink, g_links, sizeof(g_links[0]), MAX_LINKS);
    for (unsigned i = 0; i < MAX_FILES; i++) {
        const NcFile *nf = &g_files[i];
        if (!nf->used) {
            continue;
        }
        NcFile out = *nf;
        host_to_state(nf->host, out.host, sizeof(out.host));
        host_to_state(nf->old_path, out.old_path, sizeof(out.old_path));
        nc_buf_u32(b, i);
        nc_rec_put(b, &nc_rec_NcFile, &out);
        nc_recs_put(b, &nc_rec_DirEntry, nf->listing, sizeof(DirEntry), nf->listing ? nf->nlisting : 0);
    }
    return true;
}

static void file_drop(NcFile *nf)
{
    if (nf->used) {
        if (nf->fd >= 0) {
            nc_fs_close(nf->fd);
        }
        free(nf->listing);
        memset(nf, 0, sizeof(*nf));     /* only those used: the rest stay untouched */
    }
}

bool nc_file_state_load(NcRd *r, unsigned v)
{
    NcFileState st = {0};
    nc_rec_get(r, &nc_rec_NcFileState, &st, v);
    for (unsigned i = 0; i < MAX_FILES; i++) {
        file_drop(&g_files[i]);
    }
    g_files_end = 0;
    memset(g_fs_cache, 0, sizeof(g_fs_cache));
    memset(g_links, 0, sizeof(g_links));
    memset(g_link_ours, 0, sizeof(g_link_ours));
    nc_recs_get(r, &nc_rec_NcLink, g_links, sizeof(g_links[0]), MAX_LINKS, v);
    bool ok = !r->fail && st.nfiles <= MAX_FILES;
    for (unsigned n = 0; ok && n < st.nfiles; n++) {
        const uint32_t i = nc_rd_u32(r);
        if (i >= MAX_FILES || g_files[i].used) {
            ok = false;
            break;
        }
        NcFile *nf = &g_files[i];
        g_files_end = (int)i + 1 > g_files_end ? (int)i + 1 : g_files_end;
        nc_rec_get(r, &nc_rec_NcFile, nf, v);
        nf->path[sizeof(nf->path) - 1] = nf->host[sizeof(nf->host) - 1] = 0;
        nf->mask[sizeof(nf->mask) - 1] = nf->old_path[sizeof(nf->old_path) - 1] = 0;
        nf->listing = NULL;
        if (nf->nlisting > LISTING_MAX) {
            nf->nlisting = 0;           /* longer than a listing gets: a damaged state */
            ok = false;
            break;
        }
        if (nf->nlisting) {
            nf->listing = calloc(nf->nlisting, sizeof(DirEntry));
            if (!nf->listing) {
                ok = false;
                break;
            }
            nc_recs_get(r, &nc_rec_DirEntry, nf->listing, sizeof(DirEntry), nf->nlisting, v);
        }
        nf->fd = -1;
        if (!host_from_state(nf->host, sizeof(nf->host), nf->partition) ||
            !host_from_state(nf->old_path, sizeof(nf->old_path), nf->partition)) {
            nc_state_fail("the hdd folder's path is too long for %s", nf->path);
            ok = false;
            break;
        }
        if (!host_inside_hdd(nf->host) || !host_inside_hdd(nf->old_path)) {
            nc_log("xbased-native-state", "%s: its file %s is outside the hard disk folder", nf->path, nf->host);
            nc_state_fail("the state names a file outside the hard disk folder (%s)", nf->path);
            ok = false;
            break;
        }
        if (nf->kind == F_HOST && !nf->is_dir) {
            nf->fd = nc_fs_open(nf->host, O_RDWR | O_CLOEXEC);
            int err = errno;
            const char *rel;
            char host[512];
            if (nf->fd < 0 && err == ENOENT && device_of(nf->path, &rel) == nf->partition && *rel &&
                host_path(nf->partition, rel, host, sizeof(host)) == 1 && strcmp(host, nf->host)) {
                /* the game's own path, its names matched as the drive has them
                 * (a state from Windows on Linux, whose names are case-sensitive) */
                nf->fd = nc_fs_open(host, O_RDWR | O_CLOEXEC);
                if (nf->fd >= 0) {
                    snprintf(nf->host, sizeof(nf->host), "%s", host);
                } else {
                    err = errno;
                }
            }
            errno = err;
            if (nf->fd < 0 && errno == ENOENT && nf->partition >= 3 && nf->partition <= 5 && v < 2) {
                /* not on the drive as saved (CACHE, restored first): deleted
                 * with this handle open, in a state from before deletes waited
                 * for the last close (NcFile.del). Its bytes weren't kept:
                 * empty, deleted at its last close as it would be now, so the
                 * next state keeps it (Sudeki's boot.baf). */
                nf->fd = nc_fs_open(nf->host, O_RDWR | O_CREAT | O_CLOEXEC);
                if (nf->fd >= 0) {
                    nf->del = true;
                    nc_log("xbased-native-state", "%s: deleted while open when the state was saved; empty",
                           nf->path);
                }
            }
            if (nf->fd < 0 && errno == ENOENT && nf->partition == 1 && device_of(nf->path, &rel) == 1 &&
                !strncasecmp(rel, "\\CACHE\\LocalCache", 17)) {
                /* Xbox Live's ticket caches, which an online title keeps open:
                 * Insignia's Setup Assistant deletes them (Clear Ticket
                 * Cache), and no state from before would load. Empty, the
                 * title signs in for new ones, as after clearing them. */
                char dir[sizeof(nf->host)];
                snprintf(dir, sizeof(dir), "%s", nf->host);
                char *cut = strrchr(dir, '/');
                if (cut) {
                    *cut = 0;
                    nc_fs_mkdir(dir);
                }
                nf->fd = nc_fs_open(nf->host, O_RDWR | O_CREAT | O_CLOEXEC);
                if (nf->fd >= 0) {
                    nc_log("xbased-native-state", "%s: cleared since the state was saved; empty", nf->path);
                }
            }
            if (nf->fd < 0) {
                nc_log("xbased-native-state", "%s (%s) can't be opened again: %s", nf->path, nf->host,
                       strerror(errno));
                if (nf->partition >= 3 && nf->partition <= 5) {
                    nc_state_fail("the game's cache file %s is gone: another game has used its cache drive "
                                  "since this state was saved", nf->path);
                } else {
                    nc_state_fail("a file the game had open, %s, can't be opened (%s)", nf->path, strerror(errno));
                }
                ok = false;
                break;
            }
        }
        if (nf->old_path[0]) {
            struct stat sb;
            if (nc_fs_stat(nf->old_path, &sb) != 0) {
                nc_log("xbased-native-state", "%s: its overwritten bytes (%s) are gone", nf->path, nf->old_path);
                nf->old_path[0] = 0;
                nf->old_size = 0;
            } else {
                g_swept = true;                 /* not this run: the file still needs it */
            }
        }
        if (nc_state_trace()) {
            nc_log("xbased-native-state", "file %u: %s%s%s%s at %llu", i, nf->path, nf->host[0] ? " (" : "",
                   nf->host, nf->host[0] ? ")" : "", (unsigned long long)nf->pos);
        }
    }
    return ok && !r->fail;
}

/* ------------------------------------------------------------ the run's end */

/* A job a drive finished that the guest's CPU won't complete (the run
 * ends): its host side let go of, nothing written to the guest. */
static void job_drop(NcKernel *k, DiscJob *j)
{
    pin_buffer(k, j, -1);
    free(j->seg);
    j->seg = NULL;
    if (j->fd >= 0) {
        nc_fs_close(j->fd);
        j->fd = -1;
    }
    free(j->data);
    j->data = NULL;
}

void nc_io_stop(NcKernel *k)
{
    const uint64_t t0 = mono_ns();
    /* The drives do the writes they were given, without the drive's time
     * (one of the title's save lands whole, as the console's reboot lets
     * it), and their threads go. What was to be read is nobody's now: a
     * game left while it loaded from a network folder waited for all of it. */
    __atomic_store_n(&g_io_hurry, true, __ATOMIC_RELEASE);
    for (unsigned d = 0; d < 2; d++) {
        Reader *r = &g_readers[d];
        pthread_mutex_lock(&r->mu);
        __atomic_store_n(&r->stop, true, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&r->cv);
        const bool started = r->started;
        pthread_mutex_unlock(&r->mu);
        if (started) {
            pthread_join(r->thread, NULL);
        }
        pthread_mutex_lock(&r->mu);
        r->started = false;
        for (unsigned i = 0; i < r->ndone; i++) {
            job_drop(k, &r->done[i]);
        }
        r->ndone = 0;
        r->busy = 0;
        pthread_mutex_unlock(&r->mu);
    }
    for (unsigned i = 0; i < g_nheld; i++) {
        job_drop(k, &g_held[i]);
    }
    g_nheld = 0;
    memset(g_file_jobs, 0, sizeof(g_file_jobs));
    __atomic_store_n(&g_io_hurry, false, __ATOMIC_RELEASE);
    /* the title's files closed as its closes do, by the closer's thread,
     * which goes once every close is done. Not waited for here: after a save
     * they're synced to the disk, as slow as the disk is (an SD card), and
     * the dashboard comes back meanwhile (nc_io_closes_wait). */
    const unsigned n = files_let_go();
    pthread_mutex_lock(&g_closer.mu);
    g_closer.stop = g_closer.started;
    pthread_cond_broadcast(&g_closer.cv);
    pthread_mutex_unlock(&g_closer.mu);
    /* the partitions' scan: the next run asks its own */
    pthread_mutex_lock(&g_pu.mu);
    g_pu.stop = true;
    pthread_cond_broadcast(&g_pu.cv);
    const bool scan = g_pu.started;
    pthread_mutex_unlock(&g_pu.mu);
    if (scan) {
        pthread_join(g_pu.thread, NULL);
    }
    pthread_mutex_lock(&g_pu.mu);
    g_pu.started = false;
    pthread_cond_broadcast(&g_pu.done);
    pthread_mutex_unlock(&g_pu.mu);
#ifdef XBASED_UWP
    nc_io_raw_forget();
#endif
    nc_log("xbased-native-io", "the run ends: the title's files let go of (%u open), the drives' threads gone, %.1f ms",
           n, (double)(mono_ns() - t0) / 1e6);
}

void nc_io_end(void)
{
    for (unsigned i = 0; i < MAX_FILES; i++) {
        file_drop(&g_files[i]);
    }
    g_files_end = 0;
    g_size_gen = 1;
    memset(g_fs_cache, 0, sizeof(g_fs_cache));
    memset(g_file_port, 0, sizeof(g_file_port));
    memset(g_links, 0, sizeof(g_links));
    memset(g_link_ours, 0, sizeof(g_link_ours));
    memset(g_devices, 0, sizeof(g_devices));
    memset(g_cluster_sectors, 0, sizeof(g_cluster_sectors));
    g_e_bytes = k_partitions[1][1];     /* the option's (hdde=), given again before the next boot */
    g_trace_io = false;
    g_mu_on = -1;
    part_forget();
    g_hdd_gen = 1;
    /* console timing: the options' and the title's, given again */
    g_devtime = g_devtime_set = false;
    g_devtime_title = 0;
    g_dev_disc = (struct DevRate){125, 27600};
    g_dev_hdd = (struct DevRate){50, 80000};
    g_dev_seek_us = 0;
    g_disc_head = 0;
    g_slow_reads = 0;
    /* the drives (their mutexes and conditions stay) */
    for (unsigned d = 0; d < 2; d++) {
        Reader *r = &g_readers[d];
        memset(r->q, 0, sizeof(r->q));
        memset(r->done, 0, sizeof(r->done));
        r->head = r->n = r->ndone = r->busy = 0;
        r->started = r->stop = false;
        r->next_id = r->landed = 0;
        r->cur = NULL;
        r->ahead = NULL;
        r->got = 0;
    }
    memset(g_file_jobs, 0, sizeof(g_file_jobs));
    g_async_seq = g_async_done = 0;
    g_io_hurry = false;
    memset(g_held, 0, sizeof(g_held));
    g_nheld = 0;
    g_disc_sync = -1;
    g_sync_in_place = -1;
    g_swept = false;
    memset(&g_io_logs, 0, sizeof(g_io_logs));
    g_usage_bytes = g_usage_cluster = 0;
    g_mu_bytes = 0;
    /* the partitions' use, scanned again (nc_io_set_hdd_root, or each one's first query) */
    g_pu.want = 0;
    memset(g_pu.used, 0, sizeof(g_pu.used));
    memset(g_pu.scanned_ns, 0, sizeof(g_pu.scanned_ns));
    memset(g_pu.gen, 0, sizeof(g_pu.gen));
    memset(g_pu.formats, 0, sizeof(g_pu.formats));
    memset(g_pu.valid, 0, sizeof(g_pu.valid));
    g_pu.started = g_pu.stop = false;
}
