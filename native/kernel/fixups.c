/*
 * xbased native core — library code that waits on emulated hardware.
 *
 * DirectSound hands the APU's GP DSP a command through a mailbox in memory
 * and spins until the DSP takes it:
 *
 *     add eax, 0x800
 *     cmp dword [eax+0x10], 0     ; the previous command still pending
 *     jne $-6
 *
 * The emulated GP runs a slice of its program per audio frame unless a CPU
 * waits on it (mcpx_apu_spin_wait: frames then run to completion), so the
 * DSP reaches its command check only every ~40 ms, and the spinning thread
 * (PGR2's audio thread, above the main thread's priority) holds the CPU all
 * that time. QEMU's TCG recognises the spin and tells the APU; here the loop
 * jumps to a stub that asks the kernel (NC_KORDINAL_APU_SPIN) to hurry the
 * APU and wait for the mailbox, the CPU's thread blocked on the host rather
 * than spinning in translated code. The library is the same in every title
 * seen (one copy, in DSOUND). debug.xbased.apuspin=0 turns it off.
 */
#include "native/kernel/kernel.h"
#include "native/dev/dev.h"

#include <stdio.h>
#include <string.h>

#include "native/core/props.h"
#include "hw/xbox/hle/prop.h"

#include "hw/xbox/hle/core/xbe.h"
#include "hw/xbox/hle/host.h"

static const uint8_t k_mailbox_wait[] = {0x05, 0x00, 0x08, 0x00, 0x00,  /* add eax, 0x800 */
                                         0x83, 0x78, 0x10, 0x00,        /* cmp dword [eax+0x10], 0 */
                                         0x75, 0xFA};                   /* jne the cmp */
#define LOOP_OFF 5 /* the cmp */

static bool apu_spin_on(void)
{
    char v[NC_PROP_VALUE_MAX] = "";
    hle_prop_get("debug.xbased.apuspin", v);
    return strcmp(v, "0") != 0;
}

/* The stub for the loop at va (its cmp; 6 bytes):
 *   L: cmp dword [eax+0x10], 0 ; je out ; int 3Fh APU_SPIN ; jmp L
 *   out: jmp va+6 */
static uint32_t mailbox_stub(NcKernel *k, uint32_t va)
{
    uint8_t b[32];
    unsigned n = 0;
    b[n++] = 0x83, b[n++] = 0x78, b[n++] = 0x10, b[n++] = 0x00;
    b[n++] = 0x74, b[n++] = 6; /* je out */
    b[n++] = 0xCD, b[n++] = NC_KCALL_VECTOR;
    b[n++] = NC_KORDINAL_APU_SPIN & 0xFF, b[n++] = NC_KORDINAL_APU_SPIN >> 8;
    b[n++] = 0xEB, b[n++] = (uint8_t)-12; /* jmp L (from offset 12) */
    const unsigned out = n;                /* 12: the je's target */
    const uint32_t stub = nc_kernel_code_alloc(k, out + 5);
    if (!stub) {
        return 0;
    }
    b[n++] = 0xE9;
    const uint32_t rel = (va + 6) - (stub + out + 5);
    memcpy(b + n, &rel, 4);
    n += 4;
    memcpy(nc_vm_host(k->vm, stub), b, n);
    return stub;
}

static bool section_mapped(const NcVm *vm, uint32_t va, uint32_t len)
{
    for (uint32_t p = va & ~(NC_PAGE - 1); p < va + len; p += NC_PAGE) {
        if (nc_vm_phys(vm, p) == UINT32_MAX) {
            return false;
        }
    }
    return true;
}

/* Ultra Bust-A-Move (Europe, 4D4A000C) boots with two publisher logos (the
 * state at 0x506a0, 412 frames, 8.2 s at 50 Hz) while a thread loads its
 * music (the DLS bank and twelve segments). The logos' end opens the
 * "Now loading" screen (0x50550) with its done flag cleared; the boot state
 * (0x4f870) sets that flag once the thread has ended, then starts the logo
 * sequence and the title. The code is written for the console's order, the
 * load outlasting the logos. Here (and in xemu) the load ends at 5.8 s: the
 * flag was set first, the logos' end cleared it, nothing set it again, and
 * the title ran hidden under Now loading for minutes (#225). The boot state's
 * "thread ended" check (call 0x26220) goes to a stub that says not yet until
 * the logos have faded out (their phase 5 past -6), so the boot keeps the
 * console's order: logos, the loading screen while the load runs (none when
 * it is done), then the sequence. A slower load runs as it did. Only this
 * build's bytes; debug.xbased.ubamboot=0 leaves it as it is. */
#define UBAM_TITLE   0x4D4A000Cu
#define UBAM_BOOT    0x4f870u   /* the boot state */
#define UBAM_CHECK   0x4f879u   /* its call 0x26220 (the load thread's exit code) */
#define UBAM_DONE    0x26220u
#define UBAM_LOGOS   0x5077eu   /* the logos' phase 5 */
#define UBAM_STUB    26

static void put_rel(uint8_t *b, unsigned *n, uint8_t op, uint32_t from, uint32_t to);
static uint32_t rel_target(NcKernel *k, uint32_t call);

static const uint8_t k_ubam_boot[] = {
    0xa1, 0x68, 0x04, 0x29, 0x00, 0x85, 0xc0, 0x75, 0x18, 0xe8, 0xa2, 0x69, 0xfd, 0xff, 0x83, 0xf8,
    0x01, 0x75, 0x0b, 0xa3, 0xdc, 0x6a, 0x2b, 0x00, 0xff, 0x05, 0x68, 0x04, 0x29, 0x00, 0x33, 0xc0,
    0xc3, 0x40, 0x83, 0xf8, 0x0a, 0xa3, 0x68, 0x04, 0x29, 0x00, 0x7e, 0xf2, 0xe8, 0x1f, 0x30, 0xfe,
    0xff, 0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3};
static const uint8_t k_ubam_logos[] = {
    0x83, 0xf8, 0x05, 0x0f, 0x85, 0x4c, 0xff, 0xff, 0xff, 0xa1, 0x80, 0x6b, 0x2b, 0x00, 0x83, 0xe8,
    0x06, 0x83, 0xf8, 0xfa, 0xa3, 0x80, 0x6b, 0x2b, 0x00, 0x0f, 0x8d, 0x36, 0xff, 0xff, 0xff, 0x68,
    0x90, 0xf9, 0x04, 0x00, 0xb9, 0xc0, 0x9a, 0x28, 0x00, 0xe8, 0xd4, 0x65, 0x00, 0x00, 0xe8, 0x9f,
    0xfd, 0xff, 0xff, 0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3};

/*   cmp dword [phase], 5 ; jne no ; cmp dword [fade], -6 ; jge no ; jmp 0x26220
 *   no: xor eax, eax ; ret */
static void ubam_stub_bytes(uint32_t stub, uint8_t b[UBAM_STUB])
{
    static const uint8_t head[] = {0x83, 0x3d, 0x78, 0x6b, 0x2b, 0x00, 0x05, 0x75, 0x0e,
                                   0x83, 0x3d, 0x80, 0x6b, 0x2b, 0x00, 0xfa, 0x7d, 0x05};
    unsigned n = sizeof(head);
    memcpy(b, head, n);
    put_rel(b, &n, 0xE9, stub, UBAM_DONE);
    b[n++] = 0x31, b[n++] = 0xc0;
    b[n++] = 0xc3;
}

static bool ubam_matches(NcKernel *k, uint32_t va, const uint8_t *bytes, size_t n)
{
    return section_mapped(k->vm, va, (uint32_t)n) && !memcmp(nc_vm_host(k->vm, va), bytes, n);
}

/* true: the site patched now (code there may need translating again) */
static bool ubam_boot_fixup(NcKernel *k)
{
    if (k->title_id != UBAM_TITLE) {
        return false;
    }
    char v[NC_PROP_VALUE_MAX] = "";
    hle_prop_get("debug.xbased.ubamboot", v);
    if (!strcmp(v, "0") || !ubam_matches(k, UBAM_LOGOS, k_ubam_logos, sizeof(k_ubam_logos))) {
        return false;
    }
    if (!ubam_matches(k, UBAM_BOOT, k_ubam_boot, sizeof(k_ubam_boot))) {
        /* patched already (a savestate of a run that did it): its stub stays */
        const uint8_t *site = nc_vm_host(k->vm, UBAM_CHECK);
        if (site[0] != 0xE8) {
            nc_log("xbased-native", "fixups: Ultra Bust-A-Move's boot state isn't this build's: left as it is");
        }
        return false;
    }
    const uint32_t stub = nc_kernel_code_alloc(k, UBAM_STUB);
    if (!stub) {
        return false;
    }
    uint8_t b[UBAM_STUB];
    ubam_stub_bytes(stub, b);
    memcpy(nc_vm_host(k->vm, stub), b, UBAM_STUB);
    uint8_t *site = nc_vm_host(k->vm, UBAM_CHECK);
    const uint32_t rel = stub - (UBAM_CHECK + 5);
    site[0] = 0xE8;
    memcpy(site + 1, &rel, 4);
    nc_log("xbased-native", "fixups: Ultra Bust-A-Move's boot waits for its logos before its load counts as "
           "done (stub %08x)", stub);
    return true;
}

/* Serious Sam (54540004) runs its game in 20 Hz ticks and draws between
 * them by a lerp factor from the time since a reference, (time, tick):
 *
 *     f = 1 - ((tick - ref_tick) - (now - ref_time)) / 0.05
 *
 * f below 0 or above 1 is clamped and the reference moved to now. Its main
 * loop sets f twice a frame: before the server and session loops process the
 * ticks that came (the old tick) and after them (the new one, what the frame
 * draws with). At 50 Hz a tick spans 2.5 frames, so the ticks come at two
 * phases 10 ms apart, and the two calls' references only fit in one tick
 * when the processing between them takes 10 ms or more. Here it takes 3 ms:
 * every fifth frame the first call clamps and moves the reference one way,
 * the second clamps and moves it back, and the time a frame shows steps by
 * 9 to 30 ms instead of 20 (the camera stutters as it turns, also in xemu,
 * #38). The first call goes to a stub that keeps the reference as it was;
 * its factor is the same, overwritten before the frame is drawn, and the
 * second call alone moves the reference, which then stays in range. Found by
 * its bytes (both regions use the id); debug.xbased.ssamlerp=0 leaves it.
 *
 * The same call begins each frame, and the stub holds it to the flips too.
 * The loop waits on nothing but the visibility tests (its flares), read back
 * one or two frames later, the age changing as the view turns. Here the GPU
 * draws a frame at once and then waits at its flip for the pace's next slot,
 * so a test two frames old is always in, and the frame reading one began
 * 3.5 ms after the last; the next to read a test one frame old waited two
 * slots. The flips stayed 20 ms apart, the frames' times went 3.5 then 40:
 * the camera stood still an image and then moved twice as far, a pair of
 * those every few images of a turn (a quarter of a turn's images at 50 Hz,
 * a fifth at 60). A frame that begins with no flip since the last one began,
 * while flips come, waits for the next flip (the kernel's flip hold: the
 * title's other threads and interrupts go on), three steps at most; with
 * one flip that came right after it (a third of a step), till the next or a
 * step from the last frame's start, since that flip may have been the last
 * frame's own (two in a row after a load or a hitch, and a wait for a third
 * had ended at 50 ms); debug.xbased.ssampace=0 lets them begin as they come. */
#define SSAM_TITLE 0x54540004u
#define SSAM_STUB  62

static int g_ssam_pace = -1;        /* frame starts held to the flips (-1: not read yet) */
static uint64_t g_ssam_start_ns;    /* the last frame's start (the flips' clock) */
static uint32_t g_ssam_start_flips; /* ... and the flips then */

static const uint8_t k_ssam_first_head[] = {0x8b, 0x4e, 0x20,           /* mov ecx, [esi+20h] */
                                            0x52, 0x50, 0xe8};          /* push edx ; push eax ; call */
static const uint8_t k_ssam_first_tail[] = {0x8b, 0x56, 0x20,           /* mov edx, [esi+20h] */
                                            0xd9, 0x82, 0x9c, 0x00, 0x00, 0x00}; /* fld [edx+9Ch] */
static const uint8_t k_ssam_reset1[] = {0x89, 0x71, 0x18, 0x89, 0x51, 0x1c, 0x89, 0x41, 0x20};
static const uint8_t k_ssam_reset2[] = {0x89, 0x71, 0x28, 0x89, 0x51, 0x2c, 0x89, 0x41, 0x30};

static bool code_has(NcKernel *k, uint32_t va, uint32_t len, const uint8_t *bytes, size_t n)
{
    return section_mapped(k->vm, va, len) && memmem(nc_vm_host(k->vm, va), len, bytes, n) != NULL;
}

/* The first call's site, its bytes and the function's (0 when not this code) */
static uint32_t ssam_site(NcKernel *k, uint32_t *setlerp)
{
    const uint32_t base = k->xbe_base;
    const uint32_t nsec = nc_vm_rd32(k->vm, base + 0x11C), secs = nc_vm_rd32(k->vm, base + 0x120);
    uint32_t found = 0;
    for (uint32_t i = 0; i < nsec && i < 256; i++) {
        const uint32_t s = secs + i * 0x38;
        const uint32_t va = nc_vm_rd32(k->vm, s + 0x04), vsize = nc_vm_rd32(k->vm, s + 0x08);
        if (!(nc_vm_rd32(k->vm, s) & 4) || !vsize || !section_mapped(k->vm, va, vsize)) {
            continue;                   /* not code, or not loaded */
        }
        const uint8_t *b = nc_vm_host(k->vm, va), *p = b, *end = b + vsize;
        while ((p = memmem(p, (size_t)(end - p), k_ssam_first_head, sizeof(k_ssam_first_head))) != NULL) {
            const uint32_t at = va + (uint32_t)(p - b);
            p += sizeof(k_ssam_first_head);
            if ((uint32_t)(end - p) < 4 + sizeof(k_ssam_first_tail) ||
                memcmp(p + 4, k_ssam_first_tail, sizeof(k_ssam_first_tail))) {
                continue;
            }
            if (found) {
                return 0;               /* more than one: not the code this is for */
            }
            found = at + 5;
        }
    }
    if (!found) {
        return 0;
    }
    *setlerp = rel_target(k, found);
    return found;
}

static bool ssam_setlerp(NcKernel *k, uint32_t fn)
{
    /* both references' moves, and the two arguments' return, within the function */
    static const uint8_t ret8[] = {0xc2, 0x08, 0x00};
    return section_mapped(k->vm, fn, 0x200) && ((const uint8_t *)nc_vm_host(k->vm, fn))[0] == 0x55 &&
           code_has(k, fn, 0x200, k_ssam_reset1, sizeof(k_ssam_reset1)) &&
           code_has(k, fn, 0x200, k_ssam_reset2, sizeof(k_ssam_reset2)) &&
           code_has(k, fn, 0x200, ret8, sizeof(ret8));
}

/*   int 3Fh FRAME_START (the frame's start, nc_kernel_frame_start)
 *   push ebx ; mov ebx, ecx ; push the reference's six words (+18h..+30h)
 *   push the time (its two words) ; mov ecx, ebx ; call the function
 *   pop the six words back ; pop ebx ; ret 8 */
static void ssam_stub_bytes(uint32_t stub, uint32_t fn, uint8_t b[SSAM_STUB])
{
    static const uint8_t offs[6] = {0x30, 0x2c, 0x28, 0x20, 0x1c, 0x18};
    unsigned n = 0;
    b[n++] = 0xCD, b[n++] = NC_KCALL_VECTOR;
    b[n++] = NC_KORDINAL_FRAME_START & 0xFF, b[n++] = NC_KORDINAL_FRAME_START >> 8;
    b[n++] = 0x53;
    b[n++] = 0x8b, b[n++] = 0xd9;
    for (unsigned i = 0; i < 6; i++) {
        b[n++] = 0xff, b[n++] = 0x73, b[n++] = offs[i];        /* push [ebx+off] */
    }
    for (unsigned i = 0; i < 2; i++) {
        b[n++] = 0xff, b[n++] = 0x74, b[n++] = 0x24, b[n++] = 0x24; /* push [esp+24h] */
    }
    b[n++] = 0x8b, b[n++] = 0xcb;
    put_rel(b, &n, 0xE8, stub, fn);
    for (unsigned i = 6; i-- > 0;) {
        b[n++] = 0x8f, b[n++] = 0x43, b[n++] = offs[i];        /* pop [ebx+off] */
    }
    b[n++] = 0x5b;
    b[n++] = 0xc2, b[n++] = 0x08, b[n++] = 0x00;
}

static bool ssam_pace_on(void)
{
    if (g_ssam_pace < 0) {
        char v[NC_PROP_VALUE_MAX] = "";
        hle_prop_get("debug.xbased.ssampace", v);
        g_ssam_pace = strcmp(v, "0") != 0;
    }
    return g_ssam_pace;
}

/* the call site patched now: its address (code there may need translating again) */
static uint32_t ssam_lerp_fixup(NcKernel *k)
{
    if (k->title_id != SSAM_TITLE) {
        return 0;
    }
    char v[NC_PROP_VALUE_MAX] = "";
    hle_prop_get("debug.xbased.ssamlerp", v);
    uint32_t fn = 0;
    const uint32_t site = strcmp(v, "0") ? ssam_site(k, &fn) : 0;
    if (!site) {
        return 0;
    }
    if (!ssam_setlerp(k, fn)) {
        /* patched already (a savestate of a run that did it): its stub stays */
        if (fn < NC_KERNEL_VA) {
            nc_log("xbased-native", "fixups: Serious Sam's lerp call isn't this code: left as it is");
        }
        return 0;
    }
    const uint32_t stub = nc_kernel_code_alloc(k, SSAM_STUB);
    if (!stub) {
        return 0;
    }
    g_ssam_start_ns = 0;
    g_ssam_start_flips = 0;
    uint8_t b[SSAM_STUB];
    ssam_stub_bytes(stub, fn, b);
    memcpy(nc_vm_host(k->vm, stub), b, SSAM_STUB);
    const uint32_t rel = stub - (site + 5);
    memcpy(nc_vm_host(k->vm, site + 1), &rel, 4);
    nc_log("xbased-native", "fixups: Serious Sam's first lerp of a frame (%08x) keeps its reference (stub %08x)%s",
           site, stub, ssam_pace_on() ? ", its frames begin after a flip" : "");
    return site;
}

/* Serious Sam's frame start (its stub's int): on, or held till the next flip
 * and run again after it */
void nc_kernel_frame_start(NcKernel *k, NcFrame *f)
{
    uint64_t flip_ns, now;
    const uint32_t flips = nc_ke_frame_flips(&flip_ns, &now);
    const int64_t pace = hle_host_flip_min_ns();
    const uint64_t step = pace > 0 ? (uint64_t)pace : 0, s = g_ssam_start_ns;
    const uint32_t since = flips - g_ssam_start_flips;
    /* With flips coming at the pace (none for a step: a load, a pause), and
     * none since the last frame began, till the next (the last frame's or
     * one before it). One right after it began may have been the last
     * frame's own, and nothing more comes till this frame's: a step from
     * its start at most. Two or more, the GPU is past it. */
    uint64_t until = 0;
    if (ssam_pace_on() && step && s && now >= s && flip_ns && now - flip_ns < step) {
        if (since == 0) {
            until = s + 3 * step;
        } else if (since == 1 && flip_ns <= s + step / 3) {
            until = s + step;
        }
    }
    if (until > now && nc_ke_flip_hold(k, flips, until - now)) {
        return;
    }
    g_ssam_start_ns = now;
    g_ssam_start_flips = flips;
    nc_frame_set_eip(f, nc_frame_eip(f) + 4);
}

void nc_kernel_title_fixups(NcKernel *k, const HleXbeInfo *xbe)
{
    ubam_boot_fixup(k);
    ssam_lerp_fixup(k);
    for (unsigned i = 0; i < xbe->nsections; i++) {
        const HleXbeSection *s = &xbe->sections[i];
        if (s->vsize && section_mapped(k->vm, s->va, s->vsize)) {
            nc_kernel_section_fixups(k, s->va, s->vsize, s->name);
        }
    }
    if (!apu_spin_on()) {
        nc_log("xbased-native", "fixups: DirectSound mailbox waits left spinning (debug.xbased.apuspin=0)");
        return;
    }
    unsigned patched = 0;
    for (unsigned i = 0; i < xbe->nsections; i++) {
        const HleXbeSection *s = &xbe->sections[i];
        if (!s->vsize || !section_mapped(k->vm, s->va, s->vsize)) {
            continue; /* not loaded at boot */
        }
        const uint8_t *base = nc_vm_host(k->vm, s->va);
        const uint8_t *p = base, *end = base + s->vsize;
        while ((p = memmem(p, (size_t)(end - p), k_mailbox_wait, sizeof(k_mailbox_wait))) != NULL) {
            const uint32_t va = s->va + (uint32_t)(p - base) + LOOP_OFF;
            const uint32_t stub = mailbox_stub(k, va);
            if (stub) {
                uint8_t *site = nc_vm_host(k->vm, va);
                const uint32_t rel = stub - (va + 5);
                site[0] = 0xE9;
                memcpy(site + 1, &rel, 4);
                site[5] = 0x90;
                patched++;
                nc_log("xbased-native", "fixups: DirectSound mailbox wait at %08x (%s) waits on the APU (stub %08x)",
                       va, s->name, stub);
            }
            p += sizeof(k_mailbox_wait);
        }
    }
    if (!patched) {
        nc_log("xbased-native", "fixups: no DirectSound mailbox wait found");
    }
}

/* XMV's decoder close waits for each of its audio streams to stop before it
 * frees the decoder, where its packets' pdwCompletedSize and pdwStatus are:
 *
 *     call [ecx+0Ch]               ; IDirectSoundStream_GetStatus
 *     test byte [ebp+0Ah], 1       ; DSSTREAMSTATUS_PLAYING
 *     je next
 *     push 1
 *     call Sleep
 *     call DirectSoundDoWork       ; the flushed packets complete here
 *     dec edi                      ; the same stream again
 *   next:
 *     inc edi
 *
 * It counts on the stream still playing at its first look: the console's APU
 * releases a voice turned off at its next frame, 0.67 ms on, and the CPU gets
 * from the flush to here in microseconds. Here the guest can take
 * milliseconds (the code that skips a movie compiled as it first runs), the
 * release's DPC came first, GetStatus said stopped, DirectSoundDoWork never
 * ran and the decoder was freed with the flushed packets still to complete;
 * their completion in the stream's last Release wrote into the freed heap
 * (Soldier of Fortune II, an intro movie skipped). The je goes to a stub that
 * runs DirectSoundDoWork before the next stream: a stopped stream's flushed
 * packets complete there, as when the first look saw it playing. Patched as
 * the code loads: at boot and in XeLoadSection (XMV is a section of its own
 * in some titles, loaded for a movie). */
static const uint8_t k_xmv_wait[] = {0xFF, 0x51, 0x0C,              /* call [ecx+0Ch] */
                                     0xF6, 0x45, 0x0A, 0x01,        /* test byte [ebp+0Ah], 1 */
                                     0x74, 0x0D,                    /* je next */
                                     0x6A, 0x01,                    /* push 1 */
                                     0xE8};                         /* call Sleep */
#define XMV_JE      7   /* the je, patched with a jmp to the stub */
#define XMV_SLEEP   11  /* call Sleep (rel32) */
#define XMV_DOWORK  16  /* call DirectSoundDoWork (rel32) */
#define XMV_DEC     21  /* dec edi: the same stream again */
#define XMV_NEXT    22  /* inc edi: the next stream */

#define XMV_STUB    (2 + 2 + 5 + 5 + 5 + 5 + 5)

/* XMV's player shows a picture once the vblanks since the movie's start say
 * it is due:
 *
 *     lea eax, [ebp-24h]
 *     push eax
 *     call D3DDevice_GetDisplayFieldStatus
 *     mov eax, [ebp-20h]           ; VBlankCount
 *     sub eax, [esi+0B8h]          ; ... at the movie's start
 *
 * and reads the movie's next packet, a handful of pictures and their sound,
 * as the sound of an earlier one ends. With the frame rate lifted a vblank
 * comes as each frame is ready (nv2a.c wait_vblank): the count ran ahead of
 * the sound, and a packet's pictures were all due by the time it was read.
 * Samurai Warriors' movies at Up to 60 showed five pictures in as many
 * refreshes, then the last of them for up to 290 ms (#454). The call goes by
 * a stub that counts it, which tells the vblank's thread that a movie plays
 * (nc_dev_nv2a_movie): the vblanks come at the console's rate meanwhile. The
 * code is the same in every library from 5028 on; the ones before it time
 * the pictures by the CPU's clock and the raster's line. */
static const uint8_t k_xmv_clock[] = {0x8D, 0x45, 0xDC, 0x50, 0xE8};    /* lea ; push ; call */
static const uint8_t k_xmv_clock_tail[] = {0x8B, 0x45, 0xE0, 0x2B, 0x86, 0xB8, 0x00, 0x00, 0x00};
#define XMV_FIELD       4   /* call GetDisplayFieldStatus (rel32) */
#define XMV_FIELD_TAIL  9   /* k_xmv_clock_tail */
#define XMV_CLOCK_STUB  (6 + 5)
#define XMV_READS       (NC_KERNEL_VA + 0xA300u)    /* the reads counted (kernel.c K_DATA_BIG) */

/* The stubs made, by the VA of what jumps to them: a section loaded again
 * reuses its own, when its bytes are still the ones it would get (a
 * savestate's load brings the kernel area of the run that saved it). */
static struct {
    uint32_t site, stub;
} g_xmv_stubs[8];

static uint32_t rel_target(NcKernel *k, uint32_t call)
{
    return call + 5 + nc_vm_rd32(k->vm, call + 1);
}

static void put_rel(uint8_t *b, unsigned *n, uint8_t op, uint32_t from, uint32_t to)
{
    b[(*n)++] = op;
    const uint32_t rel = to - (from + *n + 4);
    memcpy(b + *n, &rel, 4);
    *n += 4;
}

/* The stub for the loop at m (the call [ecx+0Ch]) at stub; the flags of the test still set:
 *   je np ; push 1 ; call Sleep ; call DirectSoundDoWork ; jmp m+21 (dec edi)
 *   np: call DirectSoundDoWork ; jmp m+22 (inc edi) */
static void xmv_wait_bytes(NcKernel *k, uint32_t m, uint32_t stub, uint8_t *b)
{
    const uint32_t sleep = rel_target(k, m + XMV_SLEEP), dowork = rel_target(k, m + XMV_DOWORK);
    unsigned n = 0;
    b[n++] = 0x74, b[n++] = 2 + 5 + 5 + 5; /* je np */
    b[n++] = 0x6A, b[n++] = 0x01;          /* push 1 */
    put_rel(b, &n, 0xE8, stub, sleep);
    put_rel(b, &n, 0xE8, stub, dowork);
    put_rel(b, &n, 0xE9, stub, m + XMV_DEC);
    put_rel(b, &n, 0xE8, stub, dowork);    /* np: */
    put_rel(b, &n, 0xE9, stub, m + XMV_NEXT);
}

/* The stub for the call at m: inc [XMV_READS] ; jmp GetDisplayFieldStatus */
static void xmv_clock_bytes(NcKernel *k, uint32_t m, uint32_t stub, uint8_t *b)
{
    const uint32_t reads = XMV_READS;
    unsigned n = 0;
    b[n++] = 0xFF, b[n++] = 0x05;
    memcpy(b + n, &reads, 4);
    n += 4;
    put_rel(b, &n, 0xE9, stub, rel_target(k, m));
}

/* The stub of len bytes that make() writes for the code at m, site what jumps to it; 0: no room. */
static uint32_t xmv_stub(NcKernel *k, uint32_t site, uint32_t m,
                         void (*make)(NcKernel *k, uint32_t m, uint32_t stub, uint8_t *b), unsigned len)
{
    const unsigned slots = sizeof(g_xmv_stubs) / sizeof(g_xmv_stubs[0]);
    uint8_t b[XMV_STUB];
    unsigned slot = slots;
    for (unsigned i = 0; i < slots && slot == slots; i++) {
        if (g_xmv_stubs[i].site == site) {
            slot = i;
            make(k, m, g_xmv_stubs[i].stub, b);
            if (!memcmp(nc_vm_host(k->vm, g_xmv_stubs[i].stub), b, len)) {
                return g_xmv_stubs[i].stub;
            }
        } else if (!g_xmv_stubs[i].site) {
            slot = i;
        }
    }
    const uint32_t stub = nc_kernel_code_alloc(k, len);
    if (!stub) {
        nc_log("xbased-native", "fixups: XMV's code at %08x left as it is (no room for its stub)", m);
        return 0;
    }
    make(k, m, stub, b);
    memcpy(nc_vm_host(k->vm, stub), b, len);
    if (slot < slots) {
        g_xmv_stubs[slot].site = site;
        g_xmv_stubs[slot].stub = stub;
    }
    return stub;
}

static bool xmv_wait_on(void)
{
    char v[NC_PROP_VALUE_MAX] = "";
    hle_prop_get("debug.xbased.xmvwait", v);
    return strcmp(v, "0") != 0;
}

/* D3DDevice_SetTimerCallback(time, callback, context) refuses a time the
 * TSC has passed (D3DERR_TIME_IN_PAST) and schedules nothing:
 *
 *     rdtsc ; add edi(eax), 40 ; adc ...      ; now + 40 ticks
 *     cmp esi, ecx ; ja ok ; jb past ; cmp ecx, edi ; ja ok
 *   past:
 *     mov cl, bl ; call [KfLowerIrql] ; pop edi ; pop esi ; pop ebp
 *     mov eax, 8876082Ah ; pop ebx ; ret 16
 *   ok:
 *     sub ecx, eax ; sbb esi, edx ; mov edi, ecx ; mov eax, [esp+32] ...
 *
 * A title's periodic callback that schedules its next time from the last
 * (Def Jam: Fight for NY's 60 Hz input timer, its main loop's only update
 * source) stops for good when one call runs a period late: the console's
 * DPC is never that late, the emulation can be (the guest's CPU held up by
 * the host while its time runs on). Its game then never updated again: the
 * intro's movie never ended. The refusal becomes a delay of 0 ticks: the
 * callback comes at once and the title catches up. Patched as the code
 * loads; debug.xbased.d3dtimer=0 leaves it as it is. */
static const uint8_t k_timer_past[] = {0x0F, 0x31, 0x8B, 0xF8, 0x83, 0xC7, 0x28, 0x8B, 0xCA, 0x13, 0xCE,
                                       0x8B, 0x74, 0x24, 0x18, 0x3B, 0xF1, 0x8B, 0x4C, 0x24, 0x14,
                                       0x77, 0x1A, 0x72, 0x04, 0x3B, 0xCF, 0x77, 0x14,
                                       0x8A, 0xCB, 0xFF, 0x15};
static const uint8_t k_timer_past_tail[] = {0x5F, 0x5E, 0x5D, 0xB8, 0x2A, 0x08, 0x76, 0x88, 0x5B, 0xC2, 0x10, 0x00,
                                            0x2B, 0xC8, 0x1B, 0xF2, 0x8B, 0xF9, 0x8B, 0x44, 0x24, 0x20};
#define TIMER_PAST     0x1D  /* past: mov cl, bl */
#define TIMER_TAIL     0x25  /* after the call [KfLowerIrql] */
#define TIMER_PUSH     0x37  /* ok's mov eax, [esp+32]: the arguments pushed */

static bool d3d_timer_on(void)
{
    char v[NC_PROP_VALUE_MAX] = "";
    hle_prop_get("debug.xbased.d3dtimer", v);
    return strcmp(v, "0") != 0;
}

/* past: xor edi, edi ; xor esi, esi ; jmp ok's push (0 ticks from now) */
static unsigned timer_fixups(NcKernel *k, uint32_t va, uint32_t len, const char *name)
{
    if (!d3d_timer_on()) {
        return 0;
    }
    unsigned patched = 0;
    uint8_t *base = nc_vm_host(k->vm, va), *end = base + len, *p = base;
    while ((p = memmem(p, (size_t)(end - p), k_timer_past, sizeof(k_timer_past))) != NULL) {
        if (end - p >= TIMER_TAIL + (long)sizeof(k_timer_past_tail) &&
            !memcmp(p + TIMER_TAIL, k_timer_past_tail, sizeof(k_timer_past_tail))) {
            uint8_t *site = p + TIMER_PAST;
            site[0] = 0x31, site[1] = 0xFF;                     /* xor edi, edi */
            site[2] = 0x31, site[3] = 0xF6;                     /* xor esi, esi */
            site[4] = 0xEB, site[5] = TIMER_PUSH - (TIMER_PAST + 6); /* jmp ok's push */
            patched++;
            nc_log("xbased-native", "fixups: D3D timer callback at %08x (%s) comes at once when its time "
                   "has passed", va + (uint32_t)(p - base), name);
        }
        p += sizeof(k_timer_past);
    }
    return patched;
}

/* The XMV stream waits in [va, va + len): how many were patched. */
static unsigned xmv_fixups(NcKernel *k, uint32_t va, uint32_t len, const char *name)
{
    if (!xmv_wait_on()) {
        return 0;                       /* debug.xbased.xmvwait=0: XMV as it is (A/B) */
    }
    unsigned patched = 0;
    const uint8_t *base = nc_vm_host(k->vm, va), *end = base + len, *p = base;
    while ((p = memmem(p, (size_t)(end - p), k_xmv_wait, sizeof(k_xmv_wait))) != NULL) {
        const uint32_t m = va + (uint32_t)(p - base);
        if (end - p > XMV_NEXT && p[XMV_DOWORK] == 0xE8 && p[XMV_DEC] == 0x4F && p[XMV_NEXT] == 0x47) {
            const uint32_t stub = xmv_stub(k, m + XMV_JE, m, xmv_wait_bytes, XMV_STUB);
            if (stub) {
                uint8_t *site = nc_vm_host(k->vm, m + XMV_JE);
                const uint32_t rel = stub - (m + XMV_JE + 5);
                site[0] = 0xE9;
                memcpy(site + 1, &rel, 4);
                memset(site + 5, 0x90, XMV_DEC - XMV_JE - 5);
                patched++;
                nc_log("xbased-native", "fixups: XMV's stream wait at %08x (%s) runs DirectSoundDoWork for a "
                       "stopped stream too (stub %08x)", m, name, stub);
            }
        }
        p += sizeof(k_xmv_wait);
    }
    return patched;
}

/* The reads of XMV's clock in [va, va + len): how many were patched. */
static unsigned xmv_clock_fixups(NcKernel *k, uint32_t va, uint32_t len, const char *name)
{
    unsigned patched = 0;
    const uint8_t *base = nc_vm_host(k->vm, va), *end = base + len, *p = base;
    while ((p = memmem(p, (size_t)(end - p), k_xmv_clock, sizeof(k_xmv_clock))) != NULL) {
        const uint32_t m = va + (uint32_t)(p - base) + XMV_FIELD;
        if (end - p >= XMV_FIELD_TAIL + (long)sizeof(k_xmv_clock_tail) &&
            !memcmp(p + XMV_FIELD_TAIL, k_xmv_clock_tail, sizeof(k_xmv_clock_tail))) {
            /* (a savestate's: patched when it was saved, its stub with it) */
            const bool done = rel_target(k, m) - NC_KERNEL_VA < NC_KERNEL_SIZE;
            const uint32_t stub = done ? 0 : xmv_stub(k, m, m, xmv_clock_bytes, XMV_CLOCK_STUB);
            if (stub) {
                const uint32_t rel = stub - (m + 5);
                memcpy(nc_vm_host(k->vm, m + 1), &rel, 4);
                patched++;
                nc_log("xbased-native", "fixups: XMV's clock at %08x (%s) tells when a movie plays (stub %08x)",
                       m, name, stub);
            }
            if (stub || done) {
                nc_dev_nv2a_movie((const uint32_t *)nc_vm_host(k->vm, XMV_READS));
            }
        }
        p += sizeof(k_xmv_clock);
    }
    return patched;
}

/* The library code patched as it loads, in [va, va + len): how many sites. */
static unsigned section_fixups(NcKernel *k, uint32_t va, uint32_t len, const char *name)
{
    return xmv_fixups(k, va, len, name) + xmv_clock_fixups(k, va, len, name) + timer_fixups(k, va, len, name);
}

void nc_kernel_section_fixups(NcKernel *k, uint32_t va, uint32_t len, const char *name)
{
    section_fixups(k, va, len, name);
}

/* After a savestate's load: the sections loaded then, as the run that saved
 * them had them (a build before a fixup, unpatched). */
void nc_fixups_end(void)
{
    g_ssam_pace = -1;                   /* read again from the next run's options */
    g_ssam_start_ns = 0;
    g_ssam_start_flips = 0;
    memset(g_xmv_stubs, 0, sizeof(g_xmv_stubs));
}

void nc_kernel_loaded_fixups(NcKernel *k)
{
    const uint32_t base = k->xbe_base;
    const uint32_t nsec = nc_vm_rd32(k->vm, base + 0x11C), secs = nc_vm_rd32(k->vm, base + 0x120);
    for (uint32_t i = 0; i < nsec && i < 256; i++) {
        const uint32_t s = secs + i * 0x38;
        const uint32_t va = nc_vm_rd32(k->vm, s + 0x04), vsize = nc_vm_rd32(k->vm, s + 0x08);
        if (!nc_vm_rd32(k->vm, s + 0x18) || !vsize || !section_mapped(k->vm, va, vsize)) {
            continue;                   /* not loaded */
        }
        const uint32_t name = nc_vm_rd32(k->vm, s + 0x14);
        char nm[9] = "?";
        if (name && nc_vm_phys(k->vm, name) != UINT32_MAX) {
            snprintf(nm, sizeof(nm), "%s", (const char *)nc_vm_host(k->vm, name));
        }
        if (section_fixups(k, va, vsize, nm) && k->cpu) {
            nc_cpu_invalidate(k->cpu, va, vsize);
        }
    }
    if (ubam_boot_fixup(k) && k->cpu) {
        nc_cpu_invalidate(k->cpu, UBAM_CHECK, 5);
    }
    const uint32_t ssam = ssam_lerp_fixup(k);
    if (ssam && k->cpu) {
        nc_cpu_invalidate(k->cpu, ssam, 5);
    }
}

void nc_kernel_apu_spin(NcKernel *k, NcFrame *f)
{
    const uint32_t word = nc_frame_gpr(f, NC_EAX) + 0x10;
    if (nc_vm_phys(k->vm, word) != UINT32_MAX) {
        nc_dev_apu_spin_wait(nc_vm_host(k->vm, word));
    }
    k->apu_spins++;
    nc_frame_set_eip(f, nc_frame_eip(f) + 4); /* past the int: the stub checks again */
}
