/*
 * xbased native core — XBE loader.
 *
 * Header fields beyond hle_xbe_parse (offsets from the base address):
 *   0x12C TLS directory VA, 0x130 PE stack commit size.
 *
 * As the Xbox kernel loads an XBE, the headers and the preloaded sections
 * get memory and the rest of the image is address space only, until
 * XeLoadSection (ex.c) brings a section in; XeUnloadSection gives its pages
 * back. Titles with many sections count on that memory (Fable preloads 15
 * of 107: backing the whole image left it 4 MiB short in gameplay).
 */
#include "native/core/xbe_load.h"
#include "native/core/memfs.h"
#include "native/core/mods.h"

#include <fcntl.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "native/net/share.h"

#define XBE_SECTIONS     0x120
#define XBE_TLS_DIR      0x12C
#define XBE_STACK_COMMIT 0x130
#define XBE_IMPORTS      0x15C   /* the imports from libraries other than the kernel */
#define SEC_HDR_SIZE     0x38
#define SEC_REFS         0x18

bool nc_xbe_back(NcVm *vm, uint32_t va, uint32_t len)
{
    const uint64_t end = nc_align_up((uint64_t)va + len, NC_PAGE);
    for (uint64_t p = va & ~(NC_PAGE - 1); p < end;) {
        if (nc_vm_phys(vm, (uint32_t)p) != UINT32_MAX) {
            p += NC_PAGE;
            continue;
        }
        uint64_t q = p;
        while (q < end && nc_vm_phys(vm, (uint32_t)q) == UINT32_MAX) {
            q += NC_PAGE;
        }
        if (!nc_vm_alloc_at(vm, (uint32_t)p, (uint32_t)(q - p), NULL)) {
            return false;
        }
        p = q;
    }
    return true;
}

static char g_host[512];        /* the booted XBE's host file, when it has one */

bool nc_xbe_host_read(int fd, uint64_t off, void *buf, size_t len)
{
    if (nc_fs_pread(fd, buf, len, (int64_t)off) != (ssize_t)len) {
        return false;
    }
    nc_mods_host_patch(g_host, off, buf, len);
    return true;
}

/* The XBE's bytes: from its host file, or the disc. */
static bool xbe_read(const NcDisc *disc, const NcXbe *x, uint64_t off, void *buf, size_t len)
{
#ifdef NC_VM_GROUPS
    if (g_nc_grp > 1 && len) {
        /* (host pages larger than the guest's: one whose neighbour is closed
         * fails a read into it, a copy's stores are made by the host) */
        uint8_t *tmp = malloc(len);
        bool ok = false;
        if (tmp) {
            ok = x->fd >= 0 ? nc_xbe_host_read(x->fd, off, tmp, len) : nc_disc_read(disc, &x->file, off, tmp, len);
            if (ok) {
                memcpy(buf, tmp, len);
            }
            free(tmp);
        }
        return ok;
    }
#endif
    if (x->fd >= 0) {
        return nc_xbe_host_read(x->fd, off, buf, len);
    }
    return nc_disc_read(disc, &x->file, off, buf, len);
}

bool nc_xbe_load(NcVm *vm, const NcDisc *disc, const char *path, NcKernel *k, NcXbe *out)
{
    memset(out, 0, sizeof(*out));
    out->fd = -1;
    g_host[0] = 0;                  /* (an earlier XBE's, an earlier run's: not this one's) */
    static const char cd[] = "\\Device\\CdRom0";
    char host[512];
    struct stat st;
    if (nc_io_host_file(path, host, sizeof(host))) {
        snprintf(g_host, sizeof(g_host), "%s", host);
        out->fd = nc_fs_open(host, O_RDONLY | O_CLOEXEC);
        if (out->fd < 0 || nc_fs_fstat(out->fd, &st) != 0 || st.st_size > UINT32_MAX) {
            nc_log("xbased-native", "xbe: %s (%s) can't be opened", path, host);
            return false;
        }
        out->file.size = (uint32_t)st.st_size;
    } else if (!nc_disc_find(disc, !strncasecmp(path, cd, sizeof(cd) - 1) ? path + sizeof(cd) - 1 : path,
                             &out->file)) {
        nc_log("xbased-native", "xbe: %s not on the disc", path);
        return false;
    }

    uint8_t probe[0x180];
    if (out->file.size < sizeof(probe) || !xbe_read(disc, out, 0, probe, sizeof(probe))) {
        return false;
    }
    const uint32_t base = nc_rd32(probe + 0x104);
    const uint32_t hdr_size = nc_rd32(probe + 0x108);
    const uint32_t image_size = nc_rd32(probe + 0x10C);
    if (hdr_size < sizeof(probe) || hdr_size > out->file.size || base & (NC_PAGE - 1)) {
        nc_log("xbased-native", "xbe: bad header (base %08x, headers %u)", base, hdr_size);
        return false;
    }

    /* an image lives in the title's part of the address space (retail and
     * debug XBEs are at 0x00010000): one that names the kernel's half would
     * have its headers read over the kernel's own memory */
    if (base < 0x10000u || (uint64_t)base + (image_size > hdr_size ? image_size : hdr_size) > 0x7FFE0000u) {
        nc_log("xbased-native", "xbe: an image of %u KiB at %08x isn't in the title's address space",
               (image_size > hdr_size ? image_size : hdr_size) >> 10, base);
        return false;
    }
    const uint32_t span = nc_align_up(image_size > hdr_size ? image_size : hdr_size, NC_PAGE);
    if (!nc_xbe_back(vm, base, hdr_size)) {
        return false;
    }
    uint8_t *hdr = nc_vm_host(vm, base);
    if (!xbe_read(disc, out, 0, hdr, hdr_size)) {
        return false;
    }
    int rc = hle_xbe_parse(hdr, hdr_size, &out->info);
    if (rc != HLE_XBE_OK) {
        nc_log("xbased-native", "xbe: parse failed (%d)", rc);
        return false;
    }
    const HleXbeInfo *x = &out->info;
    out->tls_dir = nc_rd32(hdr + XBE_TLS_DIR);
    out->stack_commit = nc_rd32(hdr + XBE_STACK_COMMIT);

    unsigned loaded = 0;
    for (unsigned i = 0; i < x->nsections; i++) {
        const HleXbeSection *s = &x->sections[i];
        if (!(s->flags & HLE_XBE_SEC_PRELOAD)) {
            continue; /* XeLoadSection brings it in */
        }
        if ((uint64_t)s->va + s->vsize > (uint64_t)base + span || s->va < base) {
            nc_log("xbased-native", "xbe: section %s outside the image", s->name);
            return false;
        }
        if (!nc_xbe_back(vm, s->va, s->vsize)) {
            nc_log("xbased-native", "xbe: no memory for section %s", s->name);
            return false;
        }
        uint32_t n = s->raw_size < s->vsize ? s->raw_size : s->vsize;
        if (n && !xbe_read(disc, out, s->raw_off, nc_vm_host(vm, s->va), n)) {
            nc_log("xbased-native", "xbe: read of section %s failed", s->name);
            return false;
        }
        /* Loaded once, as XeLoadSection counts: an XeUnloadSection frees it. */
        nc_vm_wr32(vm, nc_rd32(hdr + XBE_SECTIONS) + i * SEC_HDR_SIZE + SEC_REFS, 1);
        loaded++;
    }
    uint32_t backed = 0;
    for (uint32_t p = base; p < base + span; p += NC_PAGE) {
        backed += nc_vm_phys(vm, p) != UINT32_MAX ? NC_PAGE : 0;
    }

    /* Kernel thunk table: 0x80000000 | ordinal entries, zero-terminated. */
    for (uint32_t t = x->kernel_thunk;; t += 4) {
        if (nc_vm_phys(vm, t) == UINT32_MAX || nc_vm_phys(vm, t + 3) == UINT32_MAX) {
            /* not in what was loaded (a damaged header, or a table in a
             * section that isn't preloaded): read anyway, it faulted here */
            nc_log("xbased-native", "xbe: the kernel thunk table at %08x isn't in the loaded image", t);
            return false;
        }
        uint32_t v = nc_vm_rd32(vm, t);
        if (!v) {
            break;
        }
        if (!(v & 0x80000000u)) {
            nc_log("xbased-native", "xbe: thunk %08x is not an ordinal import (%08x)", t, v);
            return false;
        }
        unsigned ordinal = v & 0x7FFFFFFFu;
        uint32_t target = nc_kernel_resolve(k, ordinal);
        if (!target) {
            nc_log("xbased-native", "xbe: import of unknown kernel ordinal %u", ordinal);
            return false;
        }
        nc_vm_wr32(vm, t, target);
        out->thunks++;
    }

    /* A development build's imports from other libraries: {thunks, name}
     * entries, zero-ended, each a table of ordinals like the kernel's. The
     * debug monitor's (xbdm.dll) get stubs where there are some
     * (nc_kernel_xbdm_stub); the rest stay as they are, told now. */
    const uint32_t imp = nc_rd32(hdr + XBE_IMPORTS);
    for (uint32_t e = imp; e && nc_vm_phys(vm, e) != UINT32_MAX && nc_vm_phys(vm, e + 7) != UINT32_MAX &&
                           nc_vm_rd32(vm, e); e += 8) {
        const uint32_t thunk = nc_vm_rd32(vm, e), name_va = nc_vm_rd32(vm, e + 4);
        char lib[32] = "";
        for (unsigned i = 0; i + 1 < sizeof(lib) && nc_vm_phys(vm, name_va + 2 * i + 1) != UINT32_MAX; i++) {
            const uint16_t ch = (uint16_t)(nc_vm_rd32(vm, name_va + 2 * i) & 0xFFFF);
            if (!ch) {
                break;
            }
            lib[i] = ch < 0x80 ? (char)ch : '?';
        }
        const bool xbdm = !strcasecmp(lib, "xbdm.dll");
        for (uint32_t t = thunk; nc_vm_phys(vm, t) != UINT32_MAX && nc_vm_phys(vm, t + 3) != UINT32_MAX; t += 4) {
            const uint32_t v = nc_vm_rd32(vm, t);
            if (!v) {
                break;
            }
            const char *fn = NULL;
            const uint32_t stub = xbdm && (v & 0x80000000u) ? nc_kernel_xbdm_stub(k, v & 0x7FFFFFFFu, &fn) : 0;
            if (stub) {
                nc_vm_wr32(vm, t, stub);
                nc_log("xbased-native-imports", "title %08x imports %s ordinal %u (%s): a stub, the debug "
                       "monitor isn't here", x->title_id, lib, v & 0x7FFFFFFFu, fn);
            } else {
                nc_log("xbased-native-imports", "title %08x imports %s %s%u, not here (a call to it stops "
                       "the game)", x->title_id, lib, (v & 0x80000000u) ? "ordinal " : "name at ",
                       (v & 0x80000000u) ? v & 0x7FFFFFFFu : v);
            }
        }
    }

    char imports[1024] = "", missing[1024] = "";
    size_t n = 0, nm = 0;
    unsigned nmissing = 0;
    for (uint32_t t = x->kernel_thunk; nc_vm_rd32(vm, t) && n < sizeof(imports) - 8; t += 4) {
        uint32_t target = nc_vm_rd32(vm, t);
        for (unsigned o = 1; o < NC_KORDINAL_MAX; o++) {
            if (nc_kernel_resolve(k, o) == target) {
                n += (size_t)snprintf(imports + n, sizeof(imports) - n, "%s%u", n ? "," : "", o);
                const NcKExport *e = nc_kernel_export(o);
                if (e->abi != NC_KABI_DATA && !nc_kernel_implemented(k, o)) {
                    nmissing++;
                    if (nm < sizeof(missing) - 40) {
                        nm += (size_t)snprintf(missing + nm, sizeof(missing) - nm, "%s%s", nm ? ", " : "", e->name);
                    }
                }
                break;
            }
        }
    }

    nc_log("xbased-native",
           "stage S0 xbe loaded: title %08x base %08x image %u KiB (%u KiB in memory), %u/%u sections, "
           "entry %08x, %u kernel imports, tls %08x",
           x->title_id, base, span >> 10, backed >> 10, loaded, x->nsections, x->entry, out->thunks,
           out->tls_dir);
    nc_log("xbased-native-imports", "title %08x %s", x->title_id, imports);
    if (nmissing) {
        /* told now, not at the call (that stops the game) */
        nc_log("xbased-native-imports", "title %08x imports %u kernel functions not implemented here: %s",
               x->title_id, nmissing, missing);
    }
    return true;
}
