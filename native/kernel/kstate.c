/*
 * xbased native core — the kernel in a savestate: NcKernel's own state, the
 * time and interrupt state of the modules around it (KERN), and the threads
 * (THRD). Thread pointers are stored as slots, CPU contexts by their fields
 * (NcCpuState), never as the JIT's layout.
 *
 * A state is taken where the guest CPU pauses (nc_kernel_pause_point):
 * entering the kernel, the running thread's live frame is at the
 * instruction that entered it, nothing of the call done, so on load the
 * call runs again from the start; idle, every thread is switched out and the
 * scheduler picks again on load.
 */
#include "native/kernel/kernel.h"
#include "native/core/devenv.h"
#include "native/core/irq.h"
#include "native/dev/dev.h"

#include <stdlib.h>
#include <string.h>

typedef struct NcKState {
    uint64_t boot_ns, time_offset, guest_ns;
    uint64_t guest_cycles;          /* before v5: RDTSC's count, in the ticks of the host that saved it */
    bool x87_single;                /* always false (the field stays in the layout) */
    uint32_t av_saved;
    uint8_t isr_line;
    uint32_t irq_enabled, irq_lines;
    uint32_t audio_flags;           /* the console's audio setting, as the title saw it */
    uint64_t guest_tsc;             /* RDTSC's count */
} NcKState;

/* HNDL: the handle table's slots past NcKernel's (ob.c) */
typedef struct NcHandleMore {
    uint32_t slots;                 /* past NC_HANDLES_FIXED */
    uint32_t taken;                 /* the NcHandleAt that follow */
} NcHandleMore;

typedef struct NcHandleAt {
    uint32_t index;                 /* the slot: NC_HANDLES_FIXED and up */
    uint32_t object, type;
} NcHandleAt;

/* PORT: the I/O completion ports (ke.c) and the files they're for (io.c) */
typedef struct NcPortCount {
    uint32_t ports, files, waits;   /* the NcPortAt, NcPortFile and NcPortWait that follow */
} NcPortCount;

typedef struct NcPortAt {
    uint32_t object;
    uint32_t packets;               /* its NcPortPacket, right after it */
} NcPortAt;

typedef struct NcPortFile {
    uint32_t slot;                  /* the open file (FILE's) */
    uint32_t object, key;
} NcPortFile;

typedef struct NcPortWait {
    uint32_t thread;                /* the thread's slot (THRD's) */
    uint32_t out[3];                /* nc_ke_port_out */
} NcPortWait;

typedef struct NcThreadRefs {
    int32_t current, slice_thread, dpc_thread, isr_thread, isr_interrupted, resume_first;
    uint8_t point;
} NcThreadRefs;

#define NC_DEF_SECTION KERN
#define NC_DEF_FILE "native/state/kernel.def"
#include "native/state/def.h"
#undef NC_DEF_SECTION
#undef NC_DEF_FILE
#define NC_DEF_SECTION THRD
#define NC_DEF_FILE "native/state/thread.def"
#include "native/state/def.h"
#undef NC_DEF_SECTION
#undef NC_DEF_FILE
#define NC_DEF_SECTION HNDL
#define NC_DEF_FILE "native/state/handle.def"
#include "native/state/def.h"
#undef NC_DEF_SECTION
#undef NC_DEF_FILE
#define NC_DEF_SECTION PORT
#define NC_DEF_FILE "native/state/port.def"
#include "native/state/def.h"
#include "native/state/sections.h"

/* the capture's: where the guest CPU paused, and the running thread's live
 * frame (entry) */
static uint8_t g_point;
static NcCpuContext g_live;
static int g_live_slot = -1;

void nc_kstate_end(void)
{
    g_point = 0;
    memset(&g_live, 0, sizeof(g_live));
    g_live_slot = -1;
}

void nc_kstate_capture_frame(NcKernel *k, const NcFrame *f, bool idle)
{
    g_point = idle ? NC_STATE_AT_IDLE : NC_STATE_AT_ENTRY;
    g_live_slot = -1;
    if (!idle && k->current) {
        nc_frame_save(f, &g_live);
        g_live_slot = (int)(k->current - k->threads);
    }
}

/* ------------------------------------------------------------------ KERN */

bool nc_kern_state_save(NcBuf *b)
{
    NcKernel *k = nc_state_kernel();
    nc_rec_put(b, &nc_rec_NcKernel, k);
    NcKState s = {0};
    nc_ke_state(&s.boot_ns, &s.time_offset, &s.guest_ns);
    /* RDTSC as the pause began: the time paused so far isn't the guest's */
    s.guest_tsc = nc_cpu_guest_tsc(k->cpu, nc_kernel_pause_cycles());
    s.av_saved = nc_kernel_av_saved();
    s.isr_line = nc_intr_isr_line();
    nc_irq_state(&s.irq_enabled, &s.irq_lines);
    s.audio_flags = nc_kernel_audio_flags(k);
    nc_rec_put(b, &nc_rec_NcKState, &s);
    return true;
}

/* RDTSC's count of a state from before v5, which kept it in ticks of the
 * host's counter: this host's. A state from a computer whose counter goes at
 * another speed has its title's clock jump as it loads (The Thing crashed at
 * once, #922), but nothing in it says whose ticks they are, and one that went
 * on here after it came from another has them apart from the console's time
 * just the same. NC_STATE_CLOCK=up (development builds) takes that time, for
 * a state known to be another computer's. */
static uint64_t old_tsc(uint64_t ticks, uint64_t up_ns)
{
    const char *e = nc_devenv("NC_STATE_CLOCK");
    return e && !strcmp(e, "up") ? (uint64_t)((unsigned __int128)up_ns * 733333333u / 1000000000u)
                                 : (uint64_t)((unsigned __int128)ticks * 733333333u / nc_cpu_host_hz());
}

bool nc_kern_state_load(NcRd *r, unsigned v)
{
    NcKernel *k = nc_state_kernel();
    const uint32_t base = k->xbe_base, size = k->xbe_size, kprocess = k->kprocess;
    nc_rec_get(r, &nc_rec_NcKernel, k, v);
    if (v < 2) {
        memset(k->handles_more, 0, sizeof(k->handles_more));    /* its table ended at NC_HANDLES_V1 */
    }
    if (k->xbe_base != base || k->xbe_size != size || k->kprocess != kprocess) {
        nc_log("xbased-native-state", "the state's image is at %08x+%x (process %08x), this boot's at %08x+%x (%08x)",
               k->xbe_base, k->xbe_size, k->kprocess, base, size, kprocess);
        return false;
    }
    /* A state is a file that may come from anywhere: what indexes the
     * kernel's own tables has to fit them, and the pool's free ranges have
     * to be RAM (an allocation clears its range through the contiguous
     * window). A free count past the list had the allocator read and
     * rewrite the kernel's memory after it as ranges. */
    bool fits = k->pool_nfree <= NC_POOL_RANGES && k->threads_hi <= NC_MAX_THREADS;
    for (unsigned i = 0; fits && i < k->pool_nfree; i++) {
        const NcRange *fr = &k->pool_free[i];
        fits = fr->va >= NC_CONTIG_WINDOW && (uint64_t)(fr->va - NC_CONTIG_WINDOW) + fr->len <= k->vm->ram_size;
    }
    if (!fits) {
        nc_log("xbased-native-state", "kernel: the pool's free list or the thread count doesn't fit (a damaged state)");
        k->pool_nfree = 0;
        k->threads_hi = 0;
        return false;
    }
    NcKState s = {0};
    s.isr_line = 0xFF;
    s.audio_flags = nc_kernel_audio_flags(k);   /* before v4: this run's */
    nc_rec_get(r, &nc_rec_NcKState, &s, v);
    if (r->fail) {
        return false;
    }
    k->nstack_free = 0;                 /* the boot's slots given back, not the state's */
    nc_ke_state_set(s.boot_ns, s.time_offset, s.guest_ns);
    nc_cpu_guest_tsc_set(k->cpu, v < 5 ? old_tsc(s.guest_cycles, s.guest_ns - s.boot_ns) : s.guest_tsc);
    nc_kernel_av_saved_set(s.av_saved);
    nc_intr_isr_line_set(s.isr_line);
    nc_irq_state_set(s.irq_enabled, s.irq_lines);
    /* The title goes on with the audio setting it started with, whatever this
     * run's: ESPN NBA 2K5 asks for it at every sound, and in 5.1 plays its
     * second, surround set of them, which it only makes at its start. A state
     * made in stereo and loaded in 5.1 had it read through a null pointer. */
    nc_kernel_audio_flags_set(k, s.audio_flags);
    nc_log("xbased-native-state", "kernel: guest time %.3f s, %llu kernel calls", s.guest_ns / 1e9,
           (unsigned long long)k->calls);
    return true;
}

static bool kprocess_of(NcRd *r, unsigned v, void *ctx)
{
    NcKernel *k = calloc(1, sizeof(*k));
    if (!k) {
        return false;
    }
    nc_rec_get(r, &nc_rec_NcKernel, k, v);
    *(uint32_t *)ctx = r->fail ? 0 : k->kprocess;
    free(k);
    return true;
}

uint32_t nc_kern_state_kprocess(const char *path)
{
    uint32_t kprocess = 0;
    nc_state_read_section(path, NC_TAG('K', 'E', 'R', 'N'), kprocess_of, &kprocess);
    return kprocess;
}

/* ------------------------------------------------------------------ HNDL */

/* The handle table past NcKernel's slots: in a state only when one of them
 * is taken (nc_hndl_state_wanted), so the states of every title that never
 * filled NcKernel's slots are as before it. */
static uint32_t more_taken(void)
{
    const uint32_t slots = nc_ob_more_slots();
    uint32_t taken = 0;
    for (uint32_t j = 0; j < slots; j++) {
        taken += nc_ob_more_slot(j)->object != 0;
    }
    return taken;
}

bool nc_hndl_state_wanted(void)
{
    return more_taken() != 0;
}

bool nc_hndl_state_save(NcBuf *b)
{
    const NcHandleMore m = {nc_ob_more_slots(), more_taken()};
    nc_rec_put(b, &nc_rec_NcHandleMore, &m);
    for (uint32_t j = 0; j < m.slots; j++) {
        const NcHandle *h = nc_ob_more_slot(j);
        if (h->object) {
            const NcHandleAt a = {NC_HANDLES_FIXED + j, h->object, (uint32_t)h->type};
            nc_rec_put(b, &nc_rec_NcHandleAt, &a);
        }
    }
    return true;
}

bool nc_hndl_state_load(NcRd *r, unsigned v)
{
    NcHandleMore m = {0};
    nc_rec_get(r, &nc_rec_NcHandleMore, &m, v);
    /* a state is a file that may come from anywhere: the slots it names have
     * to be the table's */
    if (r->fail || m.taken > m.slots || !nc_ob_more_reset(m.slots)) {
        nc_ob_more_reset(0);
        nc_log("xbased-native-state", "kernel: the handle table past its first %u slots doesn't fit (a damaged state)",
               NC_HANDLES_FIXED);
        return false;
    }
    for (uint32_t i = 0; i < m.taken; i++) {
        NcHandleAt a = {0};
        nc_rec_get(r, &nc_rec_NcHandleAt, &a, v);
        NcHandle *h = a.index >= NC_HANDLES_FIXED ? nc_ob_more_slot(a.index - NC_HANDLES_FIXED) : NULL;
        if (r->fail || !h || !a.object) {
            nc_ob_more_reset(0);
            nc_log("xbased-native-state", "kernel: a handle past the table's first %u slots isn't one (a damaged state)",
                   NC_HANDLES_FIXED);
            return false;
        }
        *h = (NcHandle){a.object, (enum NcObType)a.type};
    }
    nc_log("xbased-native-state", "kernel: %u handles past the table's first %u slots (%u slots)", m.taken,
           NC_HANDLES_FIXED, m.slots);
    return true;
}

/* a state without the section: none past NcKernel's slots */
void nc_hndl_state_absent(void)
{
    nc_ob_more_reset(0);
}

/* ------------------------------------------------------------------ PORT */

/* The I/O completion ports, the files whose reads they get and the threads
 * that wait on one. States had none of it before: The Thing asks its port
 * for each read's end, and after a load it never came again, so it stopped
 * on a black screen as the next level loaded, however long after (#922). */
bool nc_port_state_wanted(void)
{
    return nc_ke_port(0) != NULL;
}

/* the thread in slot i waits on a port */
static bool waits_on_port(const NcKernel *k, unsigned i)
{
    const NcThread *t = &k->threads[i];
    if (t->state == NC_T_WAITING && t->wait.count == 1) {
        for (unsigned p = 0; nc_ke_port(p); p++) {
            if (nc_ke_port(p)->obj == t->wait.objects[0]) {
                return true;
            }
        }
    }
    return false;
}

bool nc_port_state_save(NcBuf *b)
{
    const NcKernel *k = nc_state_kernel();
    const NcFilePort *fp;
    NcPortCount c = {0};
    while (nc_ke_port(c.ports)) {
        c.ports++;
    }
    for (unsigned i = 0; (fp = nc_io_file_port(i)); i++) {
        c.files += fp->port != 0;
    }
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        c.waits += waits_on_port(k, i);
    }
    nc_rec_put(b, &nc_rec_NcPortCount, &c);
    for (unsigned i = 0; i < c.ports; i++) {
        const NcPort *p = nc_ke_port(i);
        const NcPortAt a = {p->obj, p->n};
        nc_rec_put(b, &nc_rec_NcPortAt, &a);
        for (uint32_t j = 0; j < p->n; j++) {
            nc_rec_put(b, &nc_rec_NcPortPacket, &p->p[(p->head + j) % NC_PORT_PACKETS]);
        }
    }
    for (unsigned i = 0; (fp = nc_io_file_port(i)); i++) {
        if (fp->port) {
            const NcPortFile f = {i, fp->port, fp->key};
            nc_rec_put(b, &nc_rec_NcPortFile, &f);
        }
    }
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        if (waits_on_port(k, i)) {
            NcPortWait w = {.thread = i};
            memcpy(w.out, nc_ke_port_out(i), sizeof(w.out));
            nc_rec_put(b, &nc_rec_NcPortWait, &w);
        }
    }
    return true;
}

static void ports_reset(void)
{
    NcFilePort *fp;
    nc_ke_ports_drop();
    for (unsigned i = 0; (fp = nc_io_file_port(i)); i++) {
        *fp = (NcFilePort){0};
    }
}

static bool ports_read(NcRd *r, unsigned v)
{
    NcPortCount c = {0};
    nc_rec_get(r, &nc_rec_NcPortCount, &c, v);
    for (uint32_t i = 0; i < c.ports; i++) {
        NcPortAt a = {0};
        nc_rec_get(r, &nc_rec_NcPortAt, &a, v);
        NcPort *p = r->fail || !a.object || a.packets > NC_PORT_PACKETS ? NULL : nc_ke_port_add(a.object);
        if (!p) {
            return false;
        }
        nc_recs_get(r, &nc_rec_NcPortPacket, p->p, sizeof(p->p[0]), a.packets, v);
        p->n = a.packets;
    }
    for (uint32_t i = 0; i < c.files; i++) {
        NcPortFile f = {0};
        nc_rec_get(r, &nc_rec_NcPortFile, &f, v);
        NcFilePort *fp = r->fail || !f.object ? NULL : nc_io_file_port(f.slot);
        if (!fp) {
            return false;
        }
        *fp = (NcFilePort){f.object, f.key};
    }
    for (uint32_t i = 0; i < c.waits; i++) {
        NcPortWait w = {0};
        nc_rec_get(r, &nc_rec_NcPortWait, &w, v);
        if (r->fail || w.thread >= NC_MAX_THREADS) {
            return false;
        }
        memcpy(nc_ke_port_out(w.thread), w.out, sizeof(w.out));
    }
    return !r->fail;
}

bool nc_port_state_load(NcRd *r, unsigned v)
{
    ports_reset();
    if (!ports_read(r, v)) {
        ports_reset();
        nc_log("xbased-native-state", "kernel: the I/O completion ports don't fit (a damaged state)");
        return false;
    }
    return true;
}

static const NcHandle *handle_slot(const NcKernel *k, uint32_t i)
{
    return i < NC_HANDLES_FIXED ? &k->handle_table[i] : nc_ob_more_slot(i - NC_HANDLES_FIXED);
}

/* A state without the section: from a title that has no port, or from before
 * it. The ports are its handles', empty, and each one's file is the one open
 * for overlapped I/O next to it in the handle table: the only title seen
 * with ports, The Thing, makes one right after it opens each file. */
void nc_port_state_absent(void)
{
    NcKernel *k = nc_state_kernel();
    const NcHandle *h;
    unsigned ports = 0, files = 0;
    ports_reset();
    for (uint32_t i = 1; (h = handle_slot(k, i)); i++) {
        if (!h->object || h->type != NC_OB_IOCOMPLETION || !nc_ke_port_add(h->object)) {
            continue;
        }
        ports++;
        nc_vm_wr32(k->vm, h->object + 4, 0);    /* its SignalState: the packets it had are lost */
        for (int side = -1; side <= 1; side += 2) {
            const NcHandle *f = handle_slot(k, i + (uint32_t)side);
            const int slot = f && f->object && f->type == NC_OB_FILE ? nc_io_async_slot(k, f->object) : -1;
            NcFilePort *fp = slot >= 0 ? nc_io_file_port((unsigned)slot) : NULL;
            if (fp && !fp->port) {
                *fp = (NcFilePort){h->object, 0};
                nc_ob_reference(k, h->object);
                files++;
                break;
            }
        }
    }
    if (ports) {
        nc_log("xbased-native-state", "kernel: %u I/O completion ports made again, for %u files (an older state)",
               ports, files);
    }
}

/* ------------------------------------------------------------------ THRD */

static int32_t slot_of(const NcKernel *k, const NcThread *t)
{
    return t ? (int32_t)(t - k->threads) : -1;
}

static NcThread *thread_at(NcKernel *k, int32_t slot)
{
    return slot >= 0 && slot < NC_MAX_THREADS && k->threads[slot].state != NC_T_FREE ? &k->threads[slot] : NULL;
}

bool nc_thrd_state_save(NcBuf *b)
{
    NcKernel *k = nc_state_kernel();
    const NcThreadRefs refs = {slot_of(k, k->current),     slot_of(k, k->slice_thread),
                               slot_of(k, k->dpc_thread),  slot_of(k, k->isr_thread),
                               slot_of(k, k->isr_interrupted), slot_of(k, k->resume_first),
                               g_point};
    nc_rec_put(b, &nc_rec_NcThreadRefs, &refs);
    uint32_t n = 0;
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        n += k->threads[i].state != NC_T_FREE;
    }
    nc_buf_u32(b, n);
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        const NcThread *t = &k->threads[i];
        if (t->state == NC_T_FREE) {
            continue;
        }
        nc_buf_u32(b, i);
        nc_rec_put(b, &nc_rec_NcThread, t);
        NcCpuState cs;
        nc_context_export((int)i == g_live_slot ? &g_live : &t->ctx, &cs);
        nc_rec_put(b, &nc_rec_NcCpuState, &cs);
        nc_recs_put(b, &nc_rec_NcApc, t->apcs, sizeof(NcApc), t->apcs ? t->napcs : 0);
    }
    return true;
}

bool nc_thrd_state_load(NcRd *r, unsigned v)
{
    NcKernel *k = nc_state_kernel();
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        free(k->threads[i].apcs);
    }
    memset(k->threads, 0, sizeof(k->threads));
    NcThreadRefs refs = {-1, -1, -1, -1, -1, -1, NC_STATE_AT_ENTRY};
    nc_rec_get(r, &nc_rec_NcThreadRefs, &refs, v);
    const uint32_t n = nc_rd_u32(r);
    if (n > NC_MAX_THREADS) {
        return false;
    }
    for (uint32_t j = 0; j < n; j++) {
        const uint32_t i = nc_rd_u32(r);
        if (i >= NC_MAX_THREADS || k->threads[i].state != NC_T_FREE) {
            return false;
        }
        NcThread *t = &k->threads[i];
        nc_rec_get(r, &nc_rec_NcThread, t, v);
        /* a state is a file that may come from anywhere: the counts that
         * index the thread's own arrays have to fit them (a level of exception
         * dispatch past the last one was written outside the thread) */
        if (t->wait.count > NC_MAX_WAIT_OBJECTS || t->ncallouts > NC_MAX_CALLOUTS || t->apc_nest > NC_MAX_APC_NEST ||
            t->nseh > NC_MAX_SEH || t->napcs > 65536) {
            nc_log("xbased-native-state", "threads: thread %u's counts don't fit (a damaged state)", i);
            memset(t, 0, sizeof(*t));   /* no thread: nothing of it is looked at again */
            return false;
        }
        NcCpuState cs = {0};
        nc_rec_get(r, &nc_rec_NcCpuState, &cs, v);
        nc_context_import(&t->ctx, &cs);
        t->apcs = NULL;
        t->apc_cap = 0;
        if (t->napcs) {
            t->apcs = calloc(t->napcs, sizeof(NcApc));
            if (!t->apcs) {
                return false;
            }
            t->apc_cap = t->napcs;
            nc_recs_get(r, &nc_rec_NcApc, t->apcs, sizeof(NcApc), t->napcs, v);
        }
        if (r->fail || t->state == NC_T_FREE) {
            return false;
        }
    }
    k->current = thread_at(k, refs.current);
    k->slice_thread = thread_at(k, refs.slice_thread);
    k->dpc_thread = thread_at(k, refs.dpc_thread);
    k->isr_thread = thread_at(k, refs.isr_thread);
    k->isr_interrupted = thread_at(k, refs.isr_interrupted);
    k->resume_first = thread_at(k, refs.resume_first);
    k->yield_from = k->yield_to = NULL;     /* a yield's quantum, not kept */
    g_point = refs.point;
    nc_log("xbased-native-state", "threads: %u, current %d (%s)", n, refs.current,
           g_point == NC_STATE_AT_IDLE ? "idle: the scheduler picks first" : "at its kernel entry");
    return true;
}

const NcCpuContext *nc_kstate_start_context(NcKernel *k)
{
    nc_dpc_sync(k);                     /* a state from before the flag had none */
    nc_ps_old_stacks(k);                /* every section loaded: the memory map is the state's */
    const uint32_t mode = nc_dev_nv2a_av_mode();
    if (!nc_dev_nv2a_av_title() || (mode && !(mode & 0x80000000u))) {
        /* a state without the title's shape: its parameters are in its
         * memory; one in a standard-definition mode: the mode says it
         * (Colin McRae Rally 3's and World Racing's kept 4:3, wrong) */
        nc_kernel_av_title_scan(k, NULL);
    }
    NcThread *t = k->current;
    if (g_point == NC_STATE_AT_IDLE || !t || t->state != NC_T_RUNNING) {
        /* Every thread was switched out: the guest CPU starts in the
         * kernel, before its first instruction (an interrupt request), and
         * the scheduler picks the thread. The frame it starts with is the
         * current thread's own saved context, which the scheduler saves
         * back unchanged. */
        if (!t) {
            for (unsigned i = 0; i < NC_MAX_THREADS && !t; i++) {
                t = k->threads[i].state != NC_T_FREE ? &k->threads[i] : NULL;
            }
        }
        k->resched = true;
        nc_cpu_request_interrupt(k->cpu);
    }
    return t ? &t->ctx : NULL;
}
