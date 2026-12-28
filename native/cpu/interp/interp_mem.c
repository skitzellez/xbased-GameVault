/*
 * xbased native core — the interpreter's guest memory accessors.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Every guest access the interpreter makes is one of these: a single plain
 * load or store of the guest address (+ the guest's base), in a section of
 * their own, so that a host fault there is known for a guest access (a
 * device register, a dirty-tracked or missing page). The core then replays
 * the one host instruction or takes the fault as the guest's.
 */
#include <stdbool.h>
#include <stdint.h>

uint8_t *g_nc_imem_base;

#ifdef __APPLE__
#define NC_IMEM __attribute__((section("__TEXT,nc_imem,regular,pure_instructions"), noinline, used))
#elif defined(_WIN32)
/* (PE: a section's parts go in the order of what follows the $) */
#define NC_IMEM __attribute__((section("nc_imem$m"), noinline, used))
#else
#define NC_IMEM __attribute__((section("nc_imem"), noinline, used))
#endif

static inline volatile void *at(uint32_t ea)
{
    return (volatile void *)((uintptr_t)g_nc_imem_base + ea);
}

typedef uint16_t __attribute__((aligned(1), may_alias)) u16u;
typedef uint32_t __attribute__((aligned(1), may_alias)) u32u;
typedef uint64_t __attribute__((aligned(1), may_alias)) u64u;

NC_IMEM uint8_t nc_imem_rd8(uint32_t ea)
{
    return *(volatile uint8_t *)at(ea);
}

NC_IMEM uint16_t nc_imem_rd16(uint32_t ea)
{
    return *(volatile u16u *)at(ea);
}

NC_IMEM uint32_t nc_imem_rd32(uint32_t ea)
{
    return *(volatile u32u *)at(ea);
}

NC_IMEM uint64_t nc_imem_rd64(uint32_t ea)
{
    return *(volatile u64u *)at(ea);
}

NC_IMEM void nc_imem_wr8(uint32_t ea, uint8_t v)
{
    *(volatile uint8_t *)at(ea) = v;
}

NC_IMEM void nc_imem_wr16(uint32_t ea, uint16_t v)
{
    *(volatile u16u *)at(ea) = v;
}

NC_IMEM void nc_imem_wr32(uint32_t ea, uint32_t v)
{
    *(volatile u32u *)at(ea) = v;
}

NC_IMEM void nc_imem_wr64(uint32_t ea, uint64_t v)
{
    *(volatile u64u *)at(ea) = v;
}

#ifdef _WIN32
/* (no names of the linker's for a section's bounds: its first and last parts) */
__attribute__((section("nc_imem$a"), noinline, used)) static void __start_nc_imem(void)
{
}
__attribute__((section("nc_imem$z"), noinline, used)) static void __stop_nc_imem(void)
{
}
#elif defined(__APPLE__)
/* (Mach-O: the linker's names for a section's bounds) */
extern const char __start_nc_imem[] __asm("section$start$__TEXT$nc_imem");
extern const char __stop_nc_imem[] __asm("section$end$__TEXT$nc_imem");
#else
extern const char __start_nc_imem[], __stop_nc_imem[];
#endif

bool nc_imem_owns(uintptr_t pc)
{
    return pc >= (uintptr_t)__start_nc_imem && pc < (uintptr_t)__stop_nc_imem;
}
