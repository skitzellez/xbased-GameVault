/*
 * xbased native core — an Xbox memory unit (USB 045e:0280, 8 MB) in a
 * controller's slot (#533).
 *
 * A USB mass storage device, Bulk-Only transport (interface class 8,
 * subclass 6, protocol 0x50): each command a 31-byte block (CBW) on the OUT
 * endpoint, its data either way, and a 13-byte status (CSW) on the IN
 * endpoint. The commands are SCSI's, the ones a USB stick answers, on 16384
 * sectors of 512 bytes. The title's own driver (XAPI's, in its XBE) finds it
 * behind the controller's hub and makes \Device\MU_n of it; the files on it
 * are the kernel's (native/kernel/io.c), a folder like the hard disk's.
 *
 * The sectors here are an empty FATX volume, as the folder's file system
 * would be after a format, kept in memory: what the driver reads to know the
 * unit, and any raw write it makes, land here.
 */
#include "native/dev/usb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EP_IN  1
#define EP_OUT 2
#define MAX_PACKET 64

#define SECTOR 512u
#define SECTORS 16384u  /* 8 MB */

static const uint8_t k_dev_desc[18] = {
    18, 1, 0x10, 0x01,      /* USB 1.1 */
    0, 0, 0, 8,             /* class in the interface; endpoint 0: 8 bytes */
    0x5e, 0x04, 0x80, 0x02, /* 045e:0280 */
    0x00, 0x01,             /* release 1.00 */
    0, 0, 0, 1,             /* no strings; one configuration */
};

static const uint8_t k_cfg_desc[32] = {
    9, 2, 32, 0, 1, 1, 0, 0x80, 50,
    9, 4, 0, 0, 2, 0x08, 0x06, 0x50, 0,
    7, 5, 0x80 | EP_IN, 0x02, MAX_PACKET, 0, 0,
    7, 5, 0x00 | EP_OUT, 0x02, MAX_PACKET, 0, 0,
};

enum { ST_CBW, ST_IN, ST_OUT, ST_CSW };

typedef struct Xmu {
    NcUsbDev dev;
    int st;
    uint32_t tag, want, moved;      /* the command's: its length, the bytes moved so far */
    uint8_t status;                 /* 0 passed, 1 failed */
    uint8_t cb[16];
    uint8_t reply[64];              /* an IN command's answer (not READ's) */
    uint32_t reply_len;
    uint32_t lba, count;            /* READ and WRITE */
    bool read, write;
    uint8_t sense, asc;             /* the last failure, for REQUEST SENSE */
    uint8_t *img;
    struct Xmu *next;               /* the run's memory units (nc_xmu_end) */
} Xmu;

static Xmu *g_xmus;

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* An empty FATX volume: the superblock (signature, volume id, 32-sector
 * clusters, root at cluster 1) padded to 4 KB, the 16-bit FAT after it with
 * the media word and the root's cluster ended, the root's empty cluster. */
static void format_image(uint8_t *img, uint32_t volume_id)
{
    memset(img, 0, (size_t)SECTORS * SECTOR);
    memcpy(img, "FATX", 4);
    nc_wr32(img + 4, volume_id);
    nc_wr32(img + 8, 32);
    nc_wr32(img + 12, 1);
    memset(img + 18, 0xFF, 4096 - 18);   /* as the console formats it: no name */
    uint8_t *fat = img + 4096;
    nc_wr16(fat, 0xFFF8);
    nc_wr16(fat + 2, 0xFFFF);
    memset(img + 8192, 0xFF, 16384);    /* the root directory: its end */
}

static void fail(Xmu *m, uint8_t sense, uint8_t asc)
{
    m->status = 1;
    m->sense = sense;
    m->asc = asc;
}

static void command(Xmu *m)
{
    const uint8_t *cb = m->cb;
    m->status = 0;
    m->reply_len = 0;
    m->read = m->write = false;
    switch (cb[0]) {
    case 0x00: /* TEST UNIT READY */
    case 0x1B: /* START STOP UNIT */
    case 0x1E: /* PREVENT ALLOW MEDIUM REMOVAL */
    case 0x2F: /* VERIFY(10) */
    case 0x35: /* SYNCHRONIZE CACHE(10) */
        break;
    case 0x03: /* REQUEST SENSE */
        memset(m->reply, 0, 18);
        m->reply[0] = 0x70;
        m->reply[2] = m->sense;
        m->reply[7] = 10;
        m->reply[12] = m->asc;
        m->reply_len = 18;
        m->sense = m->asc = 0;
        break;
    case 0x12: /* INQUIRY */
        memset(m->reply, 0, 36);
        m->reply[1] = 0x80;                     /* removable */
        m->reply[2] = 0x02;
        m->reply[3] = 0x02;
        m->reply[4] = 31;
        memcpy(m->reply + 8, "Microsft", 8);
        memcpy(m->reply + 16, "Memory Unit     ", 16);
        memcpy(m->reply + 32, "1.00", 4);
        m->reply_len = 36;
        break;
    case 0x1A: /* MODE SENSE(6): a header, not write protected */
        memset(m->reply, 0, 4);
        m->reply[0] = 3;
        m->reply_len = 4;
        break;
    case 0x5A: /* MODE SENSE(10) */
        memset(m->reply, 0, 8);
        m->reply[1] = 6;
        m->reply_len = 8;
        break;
    case 0x23: /* READ FORMAT CAPACITIES */
        memset(m->reply, 0, 12);
        m->reply[3] = 8;
        put_be32(m->reply + 4, SECTORS);
        m->reply[8] = 0x02;                     /* formatted media */
        m->reply[10] = SECTOR >> 8;
        m->reply_len = 12;
        break;
    case 0x25: /* READ CAPACITY(10): the last sector and the sector size */
        put_be32(m->reply, SECTORS - 1);
        put_be32(m->reply + 4, SECTOR);
        m->reply_len = 8;
        break;
    case 0x08: /* READ(6) */
    case 0x0A: /* WRITE(6) */
        m->lba = ((uint32_t)(cb[1] & 0x1F) << 16) | (uint32_t)cb[2] << 8 | cb[3];
        m->count = cb[4] ? cb[4] : 256;
        m->read = cb[0] == 0x08;
        m->write = !m->read;
        break;
    case 0x28: /* READ(10) */
    case 0x2A: /* WRITE(10) */
        m->lba = be32(cb + 2);
        m->count = (uint32_t)cb[7] << 8 | cb[8];
        m->read = cb[0] == 0x28;
        m->write = !m->read;
        break;
    default:
        nc_log("xbased-native-usb", "memory unit: scsi %02x not known (illegal request)", cb[0]);
        fail(m, 0x05, 0x20);
        break;
    }
    if ((m->read || m->write) && ((uint64_t)m->lba + m->count > SECTORS)) {
        nc_log("xbased-native-usb", "memory unit: sectors %u + %u past the end", m->lba, m->count);
        m->read = m->write = false;
        fail(m, 0x05, 0x21);
    }
}

static void to_csw(Xmu *m)
{
    m->st = ST_CSW;
}

static int data(NcUsbDev *d, bool in, int ep, uint8_t *buf, int len)
{
    Xmu *m = d->opaque;
    if (!in && ep == EP_OUT) {
        if (m->st == ST_OUT) {
            /* WRITE's sectors, as they come */
            const uint32_t n = MIN((uint32_t)len, m->want - m->moved);
            if (m->write) {
                const uint64_t at = (uint64_t)m->lba * SECTOR + m->moved;
                const uint64_t end = (uint64_t)(m->lba + m->count) * SECTOR;
                if (at < end) {
                    memcpy(m->img + at, buf, (size_t)MIN((uint64_t)n, end - at));
                }
            }
            m->moved += n;
            if (m->moved >= m->want) {
                to_csw(m);
            }
            return len;
        }
        if (len != 31 || nc_rd32(buf) != 0x43425355u) {
            nc_log("xbased-native-usb", "memory unit: %d bytes that aren't a command block", len);
            return NC_USB_STALL;
        }
        m->tag = nc_rd32(buf + 4);
        m->want = nc_rd32(buf + 8);
        m->moved = 0;
        memcpy(m->cb, buf + 15, 16);
        m->st = !m->want ? ST_CSW : (buf[12] & 0x80) ? ST_IN : ST_OUT;
        command(m);
        return len;
    }
    if (in && ep == EP_IN) {
        if (m->st == ST_IN) {
            uint32_t have;
            const uint8_t *src;
            if (m->read) {
                const uint32_t total = m->count * SECTOR;
                have = m->moved < total ? total - m->moved : 0;
                src = m->img + (size_t)m->lba * SECTOR + m->moved;
            } else {
                have = m->moved < m->reply_len ? m->reply_len - m->moved : 0;
                src = m->reply + m->moved;
            }
            const uint32_t n = MIN(MIN((uint32_t)len, have), m->want - m->moved);
            memcpy(buf, src, n);
            m->moved += n;
            if (m->moved >= m->want || n < (uint32_t)len) {
                to_csw(m);      /* all of it, or a short packet: the status next */
            }
            return (int)n;
        }
        if (m->st == ST_CSW) {
            if (len < 13) {
                return NC_USB_STALL;
            }
            nc_wr32(buf, 0x53425355u);
            nc_wr32(buf + 4, m->tag);
            nc_wr32(buf + 8, m->want - MIN(m->moved, m->want));
            buf[12] = m->status;
            m->st = ST_CBW;
            return 13;
        }
        return NC_USB_NAK;
    }
    return NC_USB_STALL;
}

/* Class requests: the Bulk-Only reset and the number of units (one). */
static int control(NcUsbDev *d, const uint8_t *setup, uint8_t *buf, int len)
{
    Xmu *m = d->opaque;
    if (setup[0] == 0x21 && setup[1] == 0xFF) {
        m->st = ST_CBW;
        return 0;
    }
    if (setup[0] == 0xA1 && setup[1] == 0xFE) {
        if (len >= 1) {
            buf[0] = 0;
        }
        return len >= 1 ? 1 : 0;
    }
    return NC_USB_STALL;
}

static void reset(NcUsbDev *d)
{
    Xmu *m = d->opaque;
    m->st = ST_CBW;
}

NcUsbDev *nc_xmu_new(void)
{
    Xmu *m = calloc(1, sizeof(*m));
    if (!m || !(m->img = malloc((size_t)SECTORS * SECTOR))) {
        free(m);
        return NULL;
    }
    format_image(m->img, 0x5842534Du);
    m->dev.name = "memory unit";
    m->dev.dev_desc = k_dev_desc;
    m->dev.dev_desc_len = sizeof(k_dev_desc);
    m->dev.cfg_desc = k_cfg_desc;
    m->dev.cfg_desc_len = sizeof(k_cfg_desc);
    m->dev.control = control;
    m->dev.data = data;
    m->dev.reset = reset;
    m->dev.opaque = m;
    m->dev.pending_addr = -1;
    m->next = g_xmus;
    g_xmus = m;
    return &m->dev;
}

/* The run ended (ohci.c nc_dev_ohci_end): its memory units and their
 * images freed */
void nc_xmu_end(void)
{
    while (g_xmus) {
        Xmu *m = g_xmus;
        g_xmus = m->next;
        free(m->img);
        free(m);
    }
}
