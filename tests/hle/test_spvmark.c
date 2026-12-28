/* shader/spvmark.h: a shader's SPIR-V with a constant nothing uses. */
#include "hle_test.h"
#include "hw/xbox/hle/shader/spvmark.h"

int main(void)
{
    /* magic, version, generator, bound, schema; a capability, a memory
     * model, void, a 16-bit int, a 32-bit float, its vector */
    static const uint32_t k[] = { 0x07230203u, 0x10600u, 0, 9, 0, 2u << 16 | 17, 1, 3u << 16 | 14, 0, 1,
                                  2u << 16 | 19, 2, 4u << 16 | 21, 3, 16, 0, 3u << 16 | 22, 4, 32,
                                  4u << 16 | 23, 5, 4, 4 };
    enum { N = sizeof(k) / 4 };
    uint32_t m[N + HLE_SPV_MARK_WORDS];
    HT_CHECK(hle_spv_mark(m, k, N, 7));
    HT_CHECK(m[3] == 10);                               /* one id more */
    HT_CHECK(m[4] == 0 && memcmp(m + 5, k + 5, 14 * 4) == 0);   /* up to the float: as it was */
    HT_CHECK(m[19] == (4u << 16 | 43) && m[20] == 4 && m[21] == 9 && m[22] == 7);
    HT_CHECK(memcmp(m + 23, k + 19, 4 * 4) == 0);       /* and the rest */
    /* no 32-bit type; an instruction that runs past the end; not SPIR-V */
    HT_CHECK(!hle_spv_mark(m, k, 16, 7));
    HT_CHECK(!hle_spv_mark(m, k, 18, 7));
    static const uint32_t k_other[] = { 1, 2, 3, 4, 5, 6 };
    HT_CHECK(!hle_spv_mark(m, k_other, 6, 7));
    HT_DONE();
}
