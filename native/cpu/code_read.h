/*
 * xbased native core — the guest code a block looks at each time it runs, on
 * a page the core can't watch for changes (cpu.h NcCpuConfig code_page): as
 * 16-byte reads, which the translators and the interpreter compare with what
 * the block was made from.
 */
#ifndef NATIVE_CPU_CODE_READ_H
#define NATIVE_CPU_CODE_READ_H

#include <cstdint>
#include <vector>

struct CodeRead {
    uint32_t va;
    bool part;              /* the code is only some of its bytes ... */
    uint8_t other[16];      /* ... and these the rest (0xFF) */
};

/* The reads that cover the code [va, va + len), each on one page: a piece of
 * a page shorter than 16 is read with the bytes around it. */
static inline std::vector<CodeRead> code_reads(uint32_t va, uint32_t len)
{
    std::vector<CodeRead> v;
    const uint64_t end = (uint64_t)va + len;
    for (uint64_t at = va; at < end;) {
        const uint64_t page = at & ~0xFFFull;
        const uint64_t stop = end < page + 0x1000 ? end : page + 0x1000;
        CodeRead r {};
        if (stop - at < 16) {
            r.va = (uint32_t)(at <= page + 0xFF0 ? at : page + 0xFF0);
            r.part = true;
            for (unsigned i = 0; i < 16; i++) {
                r.other[i] = r.va + i >= at && r.va + i < stop ? 0 : 0xFF;
            }
            v.push_back(r);
        } else {
            for (; at + 16 < stop; at += 16) {
                r.va = (uint32_t)at;
                v.push_back(r);
            }
            r.va = (uint32_t)(stop - 16);
            v.push_back(r);
        }
        at = stop;
    }
    return v;
}

#endif
