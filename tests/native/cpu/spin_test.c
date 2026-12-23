/*
 * Delay loops (cpu/spin.c nc_spin_counter, nc_spin_passes): the loop AFL Live
 * 2003, GTA III and Max Payne 2 wait for the controllers in, its kin, and the
 * count of passes left against the loop run by hand.
 */
#include "native/cpu/spin.h"

#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t g_code[4096];
static bool readable(uint32_t va, uint32_t n) { return va >= 0x1000 && va + n <= 0x1000 + sizeof(g_code); }

static bool found(const char *what, const uint8_t *code, size_t len, const uint32_t gpr[8], uint32_t *ea)
{
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    memset(g_code, 0xCC, sizeof(g_code));
    memcpy(g_code + 0x10, code, len);
    nc_spin_reset();
    uint32_t end = 0;
    if (!nc_spin_analyze(&dec, g_code - 0x1000, 0x1010, readable, &end)) {
        return false;
    }
    CHECK(end == 0x1010 + len, "%s: ends at %x", what, end);
    return nc_spin_counter(0x1010, gpr, ea);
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
    printf("%s (%u counts)\n", g_fail ? "spin_test: FAILED" : "spin_test: ok", n);
    return g_fail != 0;
}
