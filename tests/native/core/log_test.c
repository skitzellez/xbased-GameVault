/*
 * A log line made on the guest's thread with its MMX registers in use
 * (native/core/log.c): the registers as they were, the line's decimals
 * right.
 */
#include "native/core/nc.h"

static int g_fail;

#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);      \
            g_fail++;                                               \
        }                                                           \
    } while (0)

int main(void)
{
#ifdef __x86_64__
    FILE *f = tmpfile();
    if (!f) {
        printf("skip: no temporary file\n");
        return 0;
    }
    nc_log_set_file(f);
    uint64_t in[8], out[8];
    for (int i = 0; i < 8; i++) {
        in[i] = 0x0123456789ABCDEFull * (uint64_t)(i + 1);
    }
    __asm__ volatile("movq 0(%0), %%mm0; movq 8(%0), %%mm1; movq 16(%0), %%mm2; movq 24(%0), %%mm3;"
                     "movq 32(%0), %%mm4; movq 40(%0), %%mm5; movq 48(%0), %%mm6; movq 56(%0), %%mm7"
                     : : "r"(in) : "memory");
    nc_log("test", "%.1f us, %d of %s", 1234.56, 7, "it");
    __asm__ volatile("movq %%mm0, 0(%0); movq %%mm1, 8(%0); movq %%mm2, 16(%0); movq %%mm3, 24(%0);"
                     "movq %%mm4, 32(%0); movq %%mm5, 40(%0); movq %%mm6, 48(%0); movq %%mm7, 56(%0); emms"
                     : : "r"(out) : "memory");
    nc_log_set_file(NULL);
    CHECK(!memcmp(in, out, sizeof(in)));
    char line[128] = "";
    rewind(f);
    CHECK(fgets(line, sizeof(line), f) && !strcmp(line, "test: 1234.6 us, 7 of it\n"));
    printf("%s", line);
    fclose(f);
#else
    printf("skip: the guest's registers aren't the processor's here\n");
#endif
    printf(g_fail ? "%d checks failed\n" : "all passed\n", g_fail);
    return g_fail != 0;
}
