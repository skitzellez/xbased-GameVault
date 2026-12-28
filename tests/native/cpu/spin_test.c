/*
 * Delay loops (cpu/spin.c nc_spin_counter, nc_spin_passes): the loop AFL Live
 * 2003, GTA III and Max Payne 2 wait for the controllers in, its kin, and the
 * count of passes left against the loop run by hand.
 *
 * Spin-waits: what is one (nc_spin_analyze), and whether a pass comes back
 * (nc_spin_goes_on), each instruction's flags against the host's own.
 */
#include "native/cpu/spin.h"

#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t g_code[4096];
static bool readable(uint32_t va, uint32_t n) { return va >= 0x1000 && va + n <= 0x1000 + sizeof(g_code); }

/* where the loop at 0x1010 ends, 0 if there is none */
static uint32_t looked(const uint8_t *code, size_t len)
{
    static ZydisDecoder dec;                /* (nc_spin_goes_on's too) */
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    memset(g_code, 0xCC, sizeof(g_code));
    memcpy(g_code + 0x10, code, len);
    nc_spin_reset();
    uint32_t end = 0;
    return nc_spin_analyze(&dec, g_code - 0x1000, 0x1010, readable, &end) ? end : 0;
}

static bool found(const char *what, const uint8_t *code, size_t len, const uint32_t gpr[8], uint32_t *ea)
{
    const uint32_t end = looked(code, len);
    if (!end) {
        return false;
    }
    CHECK(end == 0x1010 + len, "%s: ends at %x", what, end);
    return nc_spin_counter(0x1010, gpr, ea);
}

/* guest memory: the two dwords at 0x7FF8 (ebp - 8, ebp - 4) */
static uint8_t g_mem[8];
static uint32_t rd(void *ctx, uint32_t va, unsigned n)
{
    uint32_t v = 0;
    CHECK(ctx == g_mem && va >= 0x7FF8 && va + n <= 0x8000, "reads %x", va);
    memcpy(&v, g_mem + (va - 0x7FF8), n);
    return v;
}

static bool goes_on(const uint32_t gpr[8], uint32_t a, uint32_t b)
{
    memcpy(g_mem, &a, 4);
    memcpy(g_mem + 4, &b, 4);
    return nc_spin_goes_on(0x1010, gpr, rd, g_mem);
}

static unsigned spin_loops(void)
{
    const uint32_t gpr[8] = { 0x11, 0x22, 0x33, 0x44, 0x9000, 0x8000, 0x66, 0x77 };
    unsigned n = 0;

    /* mov eax, [ebp-8] / cmp eax, [ebp-4] / je: goes on while they are the same */
    static const uint8_t k_wait[] = { 0x8B, 0x45, 0xF8, 0x3B, 0x45, 0xFC, 0x74, 0xF8 };
    CHECK(looked(k_wait, sizeof(k_wait)) == 0x1010 + sizeof(k_wait), "a wait not found");
    CHECK(goes_on(gpr, 5, 5) && !goes_on(gpr, 6, 5), "a wait's passes");
    CHECK(!nc_spin_goes_on(0x1011, gpr, rd, g_mem), "no loop there");

    /* a way out in the middle, a way round: mov eax, [ebp-8] / test eax, eax / js out /
     * jz +3 / cmp eax, [ebp-4] / jne: goes on at 0, or while they differ */
    static const uint8_t k_ways[] = { 0x8B, 0x45, 0xF8, 0x85, 0xC0, 0x78, 0x10, 0x74, 0x03, 0x3B, 0x45, 0xFC, 0x75, 0xF2 };
    CHECK(looked(k_ways, sizeof(k_ways)) == 0x1010 + sizeof(k_ways), "a loop with two ways not found");
    CHECK(goes_on(gpr, 1, 2) && !goes_on(gpr, 2, 2) && !goes_on(gpr, 0x80000000u, 2) && !goes_on(gpr, 0, 2),
          "a loop with two ways: its passes");

    /* code that jumps back here from after a jump out, which nothing here
     * reaches (a switch's cases): mov eax, [ebp-8] / cmp eax, 2 / ja out /
     * mov esi, 1 / jmp out / xor edi, edi / jmp back / mov edi, 2 / jmp back */
    static const uint8_t k_case[] = { 0x8B, 0x45, 0xF8, 0x83, 0xF8, 0x02, 0x77, 0x20, 0xBE, 1, 0, 0, 0, 0xEB, 0x30,
                                      0x33, 0xFF, 0xEB, 0xED, 0xBF, 2, 0, 0, 0, 0xEB, 0xE6 };
    CHECK(!looked(k_case, sizeof(k_case)), "a switch's cases taken for a loop");
    /* ... and past a loop's own end they aren't its: je back / jmp out / mov eax, [eax] / jmp back */
    static const uint8_t k_past[] = { 0x8B, 0x45, 0xF8, 0x3B, 0x45, 0xFC, 0x74, 0xF8, 0xEB, 0x20, 0x8B, 0x00, 0xEB, 0xF2 };
    CHECK(looked(k_past, sizeof(k_past)) == 0x1010 + 8, "a wait before other code not found");
    CHECK(goes_on(gpr, 5, 5) && !goes_on(gpr, 6, 5), "a wait before other code: its passes");
    /* a pass that changes a register the next one reads is none */
    static const uint8_t k_count[] = { 0x41, 0x3B, 0x4D, 0xF8, 0x75, 0xFA };
    CHECK(!looked(k_count, sizeof(k_count)), "a count taken for a wait");

    /* loads: movzx, movsx, a high byte, lea, not */
    static const struct { uint8_t code[16]; unsigned len; uint32_t mem, want; } k_load[] = {
        { { 0x0F, 0xB6, 0x45, 0xF9 }, 4, 0x1234F678, 0xF6 }, { { 0x0F, 0xBE, 0x45, 0xF9 }, 4, 0x1234F678, 0xFFFFFFF6u },
        { { 0x0F, 0xB7, 0x45, 0xF8 }, 4, 0x1234F678, 0xF678 }, { { 0x0F, 0xBF, 0x45, 0xF8 }, 4, 0x1234F678, 0xFFFFF678u },
        { { 0x8B, 0x45, 0xF8, 0x8A, 0xC4 }, 5, 0x1234F678, 0x1234F6F6 }, { { 0x8B, 0x45, 0xF8, 0x8A, 0xE0 }, 5, 0x1234F678, 0x12347878 },
        { { 0x8B, 0x45, 0xF8, 0xF7, 0xD0 }, 5, 0x1234F678, 0xEDCB0987u }, { { 0x8B, 0x45, 0xF8, 0x8D, 0x44, 0x88, 5 }, 7, 0x100, 0x18D },
        { { 0x8B, 0x45, 0xF8, 0x66, 0x8B, 0xC1 }, 6, 0x1234F678, 0x12340022 },
    };
    for (unsigned i = 0; i < sizeof(k_load) / sizeof(k_load[0]); i++) {
        uint8_t code[24];
        unsigned len = k_load[i].len;
        memcpy(code, k_load[i].code, len);
        memcpy(code + len, "\x3B\x45\xFC\x74", 4);        /* cmp eax, [ebp-4] / je */
        code[len + 4] = (uint8_t)-(int)(len + 5);
        CHECK(looked(code, len + 5) == 0x1010 + len + 5, "load %u not found", i);
        CHECK(goes_on(gpr, k_load[i].mem, k_load[i].want) && !goes_on(gpr, k_load[i].mem, k_load[i].want ^ 0x100),
              "load %u", i);
        n += 2;
    }

#if defined(__x86_64__)
    /* mov eax, [ebp-8] / op eax, [ebp-4] or op eax / jcc back, every
     * condition by the host's own instruction and its flags */
#define UNDER "\n\tleaq -128(%%rsp), %%rsp\n\t"        /* (past the red zone) */
#define FLAGS UNDER "pushfq\n\tpopq %1\n\tleaq 128(%%rsp), %%rsp"
#define OP2(i, op) case i: __asm__ volatile(op " %2, %0" FLAGS : "+a"(x), "=d"(fl) : "c"(y) : "cc"); break
#define OP1(i, op) case i: __asm__ volatile(op " %0" FLAGS : "+a"(x), "=d"(fl) : : "cc"); break
#define SH(i, op) case i: __asm__ volatile(op " %%cl, %0" FLAGS : "+a"(x), "=d"(fl) : "c"(y) : "cc"); break
#define CC(i, cc) case i: __asm__ volatile(UNDER "pushq %1\n\tpopfq\n\tleaq 128(%%rsp), %%rsp\n\tset" cc " %0" \
                                           : "=a"(go) : "d"(fl) : "cc"); break
    static const struct { const char *name; uint8_t code[3][8]; uint8_t len[3]; bool shift; } k_op[] = {
        /* 32 bits, 16, 8 */
        { "cmp", { { 0x3B, 0x45, 0xFC }, { 0x66, 0x3B, 0x45, 0xFC }, { 0x3A, 0x45, 0xFC } }, { 3, 4, 3 }, false },
        { "sub", { { 0x2B, 0x45, 0xFC }, { 0x66, 0x2B, 0x45, 0xFC }, { 0x2A, 0x45, 0xFC } }, { 3, 4, 3 }, false },
        { "add", { { 0x03, 0x45, 0xFC }, { 0x66, 0x03, 0x45, 0xFC }, { 0x02, 0x45, 0xFC } }, { 3, 4, 3 }, false },
        { "and", { { 0x23, 0x45, 0xFC }, { 0x66, 0x23, 0x45, 0xFC }, { 0x22, 0x45, 0xFC } }, { 3, 4, 3 }, false },
        { "or", { { 0x0B, 0x45, 0xFC }, { 0x66, 0x0B, 0x45, 0xFC }, { 0x0A, 0x45, 0xFC } }, { 3, 4, 3 }, false },
        { "xor", { { 0x33, 0x45, 0xFC }, { 0x66, 0x33, 0x45, 0xFC }, { 0x32, 0x45, 0xFC } }, { 3, 4, 3 }, false },
        { "test", { { 0x85, 0x45, 0xFC }, { 0x66, 0x85, 0x45, 0xFC }, { 0x84, 0x45, 0xFC } }, { 3, 4, 3 }, false },
        { "neg", { { 0xF7, 0xD8 }, { 0x66, 0xF7, 0xD8 }, { 0xF6, 0xD8 } }, { 2, 3, 2 }, false },
        { "shl", { { 0x8B, 0x4D, 0xFC, 0xD3, 0xE0 }, { 0x8B, 0x4D, 0xFC, 0x66, 0xD3, 0xE0 }, { 0x8B, 0x4D, 0xFC, 0xD2, 0xE0 } }, { 5, 6, 5 }, true },
        { "shr", { { 0x8B, 0x4D, 0xFC, 0xD3, 0xE8 }, { 0x8B, 0x4D, 0xFC, 0x66, 0xD3, 0xE8 }, { 0x8B, 0x4D, 0xFC, 0xD2, 0xE8 } }, { 5, 6, 5 }, true },
        { "sar", { { 0x8B, 0x4D, 0xFC, 0xD3, 0xF8 }, { 0x8B, 0x4D, 0xFC, 0x66, 0xD3, 0xF8 }, { 0x8B, 0x4D, 0xFC, 0xD2, 0xF8 } }, { 5, 6, 5 }, true },
        { "inc", { { 0x40 }, { 0x66, 0x40 }, { 0xFE, 0xC0 } }, { 1, 2, 2 }, false },
        { "dec", { { 0x48 }, { 0x66, 0x48 }, { 0xFE, 0xC8 } }, { 1, 2, 2 }, false },
        { "shr 1", { { 0xD1, 0xE8 }, { 0x66, 0xD1, 0xE8 }, { 0xD0, 0xE8 } }, { 2, 3, 2 }, false },
        { "cmp imm", { { 0x83, 0xF8, 0xFE }, { 0x66, 0x83, 0xF8, 0xFE }, { 0x3C, 0xFE } }, { 3, 4, 2 }, false },
        { "bt", { { 0x0F, 0xBA, 0xE0, 13 }, { 0x66, 0x0F, 0xBA, 0xE0, 13 }, { 0 } }, { 4, 5, 0 }, false },
    };
    static const uint32_t k_v[] = { 0, 1, 2, 0x7F, 0x80, 0x81, 0xFE, 0xFF, 0x100, 0x7FFF, 0x8000, 0x8001, 0xFFFF, 0x10000,
                                    0x12345678, 0x7FFFFFFF, 0x80000000u, 0x80000001u, 0xFFFFFF80u, 0xFFFFFFFEu, 0xFFFFFFFFu };
    for (unsigned o = 0; o < sizeof(k_op) / sizeof(k_op[0]); o++) {
        for (unsigned w = 0; w < 3; w++) {
            for (unsigned cc = 0; cc < 16; cc++) {
                const unsigned len = 3 + k_op[o].len[w];
                /* INC and DEC keep the carry the loop never set; BT sets it alone */
                if (len == 3 || ((o == 11 || o == 12) && (cc >> 1 == 1 || cc >> 1 == 3)) || (o == 15 && cc >> 1 != 1)) {
                    continue;
                }
                uint8_t code[16] = { 0x8B, 0x45, 0xF8 };
                memcpy(code + 3, k_op[o].code[w], k_op[o].len[w]);
                code[len] = (uint8_t)(0x70 | cc);
                code[len + 1] = (uint8_t)-(int)(len + 2);
                if (looked(code, len + 2) != 0x1010 + len + 2) {
                    CHECK(false, "%s %u bits, condition %x: not found", k_op[o].name, 32 >> w, cc);
                    continue;
                }
                for (unsigned i = 0; i < sizeof(k_v) / 4; i++) {
                    for (unsigned j = 0; j < sizeof(k_v) / 4; j++) {
                        const uint32_t count = k_v[j] & 31;
                        /* a shift by none leaves the flags the loop never set; by more than
                         * one the overflow means nothing, by the width or more the carry */
                        if (k_op[o].shift && (!count || (count != 1 && (cc < 2 || cc >= 12)) ||
                                              (count >= 32u >> w && (cc >> 1 == 1 || cc >> 1 == 3)))) {
                            continue;
                        }
                        uint32_t x32 = k_v[i], y32 = k_v[j];
                        uint64_t fl = 0;
                        uint8_t go = 0;
#define WIDTH(T, s)                                                                                                   \
    {                                                                                                                 \
        T x = (T)x32, y = (T)y32;                                                                                     \
        const T imm = (T)-2;                                                                                          \
        if (o == 14) {                                                                                                \
            y = imm;                                                                                                  \
        }                                                                                                             \
        switch (o) {                                                                                                  \
        case 14:                                                                                                      \
        OP2(0, "cmp" s); OP2(1, "sub" s); OP2(2, "add" s); OP2(3, "and" s); OP2(4, "or" s); OP2(5, "xor" s);          \
        OP2(6, "test" s); OP1(7, "neg" s); SH(8, "shl" s); SH(9, "shr" s); SH(10, "sar" s); OP1(11, "inc" s);         \
        OP1(12, "dec" s); OP1(13, "shr" s);                                                                           \
        case 15: fl = x32 >> 13 & 1; break;                                                                           \
        }                                                                                                             \
    }
                        if (w == 0) WIDTH(uint32_t, "l") else if (w == 1) WIDTH(uint16_t, "w") else WIDTH(uint8_t, "b")
                        switch (cc) {
                            CC(0, "o"); CC(1, "no"); CC(2, "b"); CC(3, "ae"); CC(4, "e"); CC(5, "ne"); CC(6, "be"); CC(7, "a");
                            CC(8, "s"); CC(9, "ns"); CC(10, "p"); CC(11, "np"); CC(12, "l"); CC(13, "ge"); CC(14, "le"); CC(15, "g");
                        }
                        const bool got = goes_on(gpr, k_v[i], k_v[j]);
                        CHECK(got == (go & 1), "%s %u bits %x, %x, condition %x: %d", k_op[o].name, 32 >> w, k_v[i], k_v[j], cc, got);
                        n++;
                    }
                }
            }
        }
    }
#endif
    return n;
}

/* the passes a loop makes, run by hand (at most a million) */
static uint32_t by_hand(uint32_t c, uint32_t b, int32_t s, int cc)
{
    for (uint32_t n = 1; n < 1000000; n++) {
        const uint32_t was = c;
        c += (uint32_t)s;
        if (cc != 0x75 && (cc == 0x72 || cc == 0x76 || cc == 0x73 || cc == 0x77 ? (s > 0 ? c < was : c > was)
                                                                               : (s > 0 ? (int32_t)c < (int32_t)was
                                                                                        : (int32_t)c > (int32_t)was))) {
            return 0;                   /* wrapped */
        }
        const bool go = cc == 0x72 ? c < b : cc == 0x76 ? c <= b : cc == 0x73 ? c >= b : cc == 0x77 ? c > b :
                        cc == 0x7C ? (int32_t)c < (int32_t)b : cc == 0x7E ? (int32_t)c <= (int32_t)b :
                        cc == 0x7D ? (int32_t)c >= (int32_t)b : cc == 0x7F ? (int32_t)c > (int32_t)b : c != b;
        if (!go) {
            return n;
        }
    }
    return 0;
}

int main(void)
{
    uint32_t gpr[8] = { 0x0FFFFFFF, 1, 2, 3, 0x9000, 0x8000, 6, 7 }, ea = 0;
    int32_t step = 0;

    /* AFL Live 2003, 000bf852; GTA III and Max Payne 2 the same with jl */
    static const uint8_t k_afl[] = { 0x83, 0x45, 0xF8, 0x01, 0x39, 0x45, 0xF8, 0x72, 0xF7 };
    CHECK(found("afl", k_afl, sizeof(k_afl), gpr, &ea) && ea == 0x7FF8, "afl: not found (%x)", ea);
    CHECK(nc_spin_passes(0x1010, gpr, 0, &step) == 0x0FFFFFFF && step == 1, "afl: passes %u", nc_spin_passes(0x1010, gpr, 0, &step));
    CHECK(nc_spin_passes(0x1010, gpr, 0x0FFFFFFE, &step) == 1, "afl: the last");
    CHECK(nc_spin_passes(0x1010, gpr, 0x20000000, &step) == 1, "afl: past it");
    nc_spin_refuse(0x1010);
    CHECK(!nc_spin_counter(0x1010, gpr, &ea), "refused");

    /* the count in a register: a compiler's leftover, left alone */
    static const uint8_t k_reg[] = { 0x83, 0xC0, 0x04, 0x3B, 0xC1, 0x75, 0xF9 }, k_dec[] = { 0x49, 0x75, 0xFD };
    CHECK(!found("reg", k_reg, sizeof(k_reg), gpr, &ea), "add eax, 4 taken");
    CHECK(!found("dec", k_dec, sizeof(k_dec), gpr, &ea), "dec ecx taken");
    /* another variable compared, a locked count, a store in it */
    static const uint8_t k_two[] = { 0x83, 0x45, 0xF8, 0x01, 0x39, 0x45, 0xF4, 0x72, 0xF7 };
    static const uint8_t k_lock[] = { 0xF0, 0xFF, 0x45, 0xF8, 0x39, 0x45, 0xF8, 0x72, 0xF7 };
    static const uint8_t k_store[] = { 0xFF, 0x45, 0xF8, 0x89, 0x08, 0x39, 0x45, 0xF8, 0x72, 0xF6 };
    CHECK(!found("two", k_two, sizeof(k_two), gpr, &ea), "two variables taken");
    CHECK(!found("lock", k_lock, sizeof(k_lock), gpr, &ea), "a locked count taken");
    CHECK(!found("store", k_store, sizeof(k_store), gpr, &ea), "a store taken");

    /* every condition, step and side, against the loop run by hand */
    static const uint8_t k_cc[] = { 0x72, 0x76, 0x73, 0x77, 0x7C, 0x7E, 0x7D, 0x7F, 0x75 };
    static const int8_t k_step[] = { 1, 3, 7, -1, -3, -7 };
    static const uint32_t k_at[] = { 0, 1, 2, 5, 100, 1000, 0x7FFFFFF0u, 0x80000000u, 0x80000010u, 0xFFFFFFF0u, 0xFFFFFFFFu };
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof(k_cc); i++) {
        for (unsigned s = 0; s < sizeof(k_step); s++) {
            const uint8_t code[] = { 0x83, 0x45, 0xF8, (uint8_t)k_step[s], 0x39, 0x45, 0xF8, k_cc[i], 0xF7 };
            if (!found("cc", code, sizeof(code), gpr, &ea)) {
                CHECK(false, "cc %x step %d not found", k_cc[i], k_step[s]);
                continue;
            }
            for (unsigned c = 0; c < sizeof(k_at) / 4; c++) {
                for (unsigned b = 0; b < sizeof(k_at) / 4; b++) {
                    gpr[0] = k_at[b];
                    const uint32_t want = by_hand(k_at[c], k_at[b], k_step[s], k_cc[i]);
                    const uint32_t got = nc_spin_passes(0x1010, gpr, k_at[c], &step);
                    /* (past by_hand's million, or a step that jumps over: 0 or a long one) */
                    if (want ? got != want && !(k_cc[i] == 0x75 && k_step[s] != 1 && k_step[s] != -1 && !got)
                             : got && got < 1000000) {
                        CHECK(false, "cc %x step %d count %x bound %x: %u, by hand %u", k_cc[i], k_step[s], k_at[c],
                              k_at[b], got, want);
                    }
                    n++;
                }
            }
        }
    }
    const unsigned passes = spin_loops();
    printf("%s (%u counts, %u passes)\n", g_fail ? "spin_test: FAILED" : "spin_test: ok", n, passes);
    return g_fail != 0;
}
