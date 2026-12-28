/*
 * xbased dev builds — what a run leaves behind (leakcheck.h).
 */
#ifdef XBASED_DEVCTL
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE     /* (dl_iterate_phdr) */
#endif
#include "native/app/leakcheck.h"
#include "native/core/core.h"
#include "native/core/devenv.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <link.h>
#endif

#define MAX_RANGES 8

static struct {
    bool checked, on;
    unsigned runs;
    uintptr_t base;             /* the program's (or libmain.so's) load address */
    unsigned n;
    struct {
        uintptr_t rva;
        size_t len;
        uint8_t *copy;
    } r[MAX_RANGES];
} g_lk;

static void add_range(uintptr_t rva, size_t len)
{
    if (g_lk.n < MAX_RANGES && len) {
        g_lk.r[g_lk.n].rva = rva;
        g_lk.r[g_lk.n].len = len;
        g_lk.n++;
    }
}

#ifdef _WIN32
static void find_ranges(void)
{
    uint8_t *m = (uint8_t *)GetModuleHandleA(NULL);
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(m + ((const IMAGE_DOS_HEADER *)m)->e_lfanew);
    const IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
    g_lk.base = (uintptr_t)m;
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++, s++) {
        if ((s->Characteristics & IMAGE_SCN_MEM_WRITE) &&
            (!strncmp((const char *)s->Name, ".data", 8) || !strncmp((const char *)s->Name, ".bss", 8))) {
            add_range(s->VirtualAddress, s->Misc.VirtualSize);
        }
    }
}
#else
/* the object holding this code (the program, or Android's libmain.so):
 * its load bias (dlpi_addr; the offsets are its own addresses, as nm gives
 * them), then its writable segments */
static int phdr_one(struct dl_phdr_info *info, size_t size, void *arg)
{
    (void)size;
    const uintptr_t code = (uintptr_t)arg;
    bool ours = false;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        const uintptr_t lo = info->dlpi_addr + p->p_vaddr;
        ours |= p->p_type == PT_LOAD && code >= lo && code < lo + p->p_memsz;
    }
    if (!ours) {
        return 0;
    }
    g_lk.base = info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type == PT_LOAD && (p->p_flags & PF_W)) {
            add_range(p->p_vaddr, p->p_memsz);
        }
    }
    return 1;
}

static void find_ranges(void)
{
    dl_iterate_phdr(phdr_one, (void *)(uintptr_t)find_ranges);
}
#endif

void nc_leak_run_start(void)
{
    if (!g_lk.checked) {
        g_lk.checked = true;
        const char *e = nc_devenv("XBASED_LEAKCHECK");
        g_lk.on = e && atoi(e) != 0;
    }
    if (!g_lk.on || g_lk.runs) {
        return;     /* (the copy once: before the first run) */
    }
    find_ranges();
    for (unsigned i = 0; i < g_lk.n; i++) {
        g_lk.r[i].copy = malloc(g_lk.r[i].len);
        if (g_lk.r[i].copy) {
            memcpy(g_lk.r[i].copy, (const void *)(g_lk.base + g_lk.r[i].rva), g_lk.r[i].len);
        }
    }
}

void nc_leak_run_end(const char *data_dir, const char *title)
{
    if (!g_lk.on) {
        return;
    }
    nc_core_left_wait();    /* (the run's last, let go behind its end) */
    g_lk.runs++;
    char path[1200];
    snprintf(path, sizeof(path), "%sleaks.txt", data_dir);
    FILE *f = fopen(path, g_lk.runs == 1 ? "w" : "a");
    if (!f) {
        return;
    }
    fprintf(f, "run %u %s\n", g_lk.runs, title && title[0] ? title : "-");
    unsigned ranges = 0;
    for (unsigned i = 0; i < g_lk.n; i++) {
        const uint8_t *now = (const uint8_t *)(g_lk.base + g_lk.r[i].rva), *was = g_lk.r[i].copy;
        if (!was) {
            continue;
        }
        size_t at = 0;
        const size_t len = g_lk.r[i].len;
        while (at < len) {
            if (now[at] == was[at]) {
                at++;
                continue;
            }
            size_t end = at + 1;
            /* (bytes 8 apart or nearer: one range) */
            while (end < len && (now[end] != was[end] || (end + 8 < len && memcmp(now + end, was + end, 8)))) {
                end++;
            }
            fprintf(f, "%llx %llx\n", (unsigned long long)(g_lk.r[i].rva + at), (unsigned long long)(end - at));
            ranges++;
            at = end;
        }
    }
    fprintf(f, "end %u\n", ranges);
    fclose(f);
}
#endif
