/*
 * A draw's triangles as strips (pb/strips.h): the triangles a GPU makes of
 * them with primitive restart, in order and corner for corner, against the
 * ones the draw has by itself.
 */
#include <string.h>

#include "hle_test.h"
#include "hw/xbox/hle/pb/strips.h"

#define N 64u

/* the triangles of n indices of prim, as Vulkan's topologies order them
 * (quads as pb/pbres.c makes them); how many */
static uint32_t own(uint32_t prim, const uint32_t *v, uint32_t n, uint32_t (*t)[3])
{
    uint32_t k = 0;
    switch (prim) {
    case 5:
        for (uint32_t i = 0; i + 3 <= n; i += 3, k++) {
            t[k][0] = v[i], t[k][1] = v[i + 1], t[k][2] = v[i + 2];
        }
        break;
    case 6: case 9:
        for (uint32_t i = 0; i + 3 <= n; i++, k++) {
            t[k][0] = v[i], t[k][1] = v[i + 1 + (i & 1)], t[k][2] = v[i + 2 - (i & 1)];
        }
        break;
    case 7: case 10:
        for (uint32_t i = 0; i + 3 <= n; i++, k++) {
            t[k][0] = v[i + 1], t[k][1] = v[i + 2], t[k][2] = v[0];
        }
        break;
    case 8:
        for (uint32_t i = 0; i + 4 <= n; i += 4, k += 2) {
            t[k][0] = v[i], t[k][1] = v[i + 1], t[k][2] = v[i + 2];
            t[k + 1][0] = v[i], t[k + 1][1] = v[i + 2], t[k + 1][2] = v[i + 3];
        }
        break;
    }
    return k;
}

/* the triangles of strips with HLE_STRIP_SEP between them */
static uint32_t strips(const uint32_t *v, uint32_t n, uint32_t (*t)[3])
{
    uint32_t k = 0;
    for (uint32_t a = 0, b; a < n; a = b + 1) {
        for (b = a; b < n && v[b] != HLE_STRIP_SEP; b++) {
        }
        k += own(6, v + a, b - a, t + k);
    }
    return k;
}

static void each_kind(void)
{
    static uint32_t in[N], out[8 * N], a[4 * N][3], b[4 * N][3];
    for (uint32_t i = 0; i < N; i++) {
        in[i] = 1000 + (i * 37) % 101;          /* no two the same beside each other */
    }
    for (uint32_t prim = 0; prim <= 11; prim++) {
        HT_EQ_INT(hle_strips_kind(prim), prim >= 5 && prim <= 10);
        for (uint32_t n = 1; n <= N; n++) {
            const uint32_t room = hle_strips_room(prim, n), ta = own(prim, in, n, a);
            HT_EQ_INT(room != 0, ta != 0);
            if (!room) {
                continue;
            }
            memset(out, 0xAB, sizeof(out));
            memcpy(out, in, n * sizeof(in[0]));
            const uint32_t m = hle_strips_make(prim, out, n);
            HT_CHECK(m <= room);
            for (uint32_t i = room > n ? room : n; i < 8 * N; i++) {
                HT_CHECK(out[i] == 0xABABABABu);    /* nothing past its room */
            }
            HT_EQ_INT(strips(out, m, b), ta);
            HT_CHECK(!memcmp(a, b, ta * sizeof(a[0])));
            HT_EQ_U32(out[m - 1], in[n - 1]);       /* the last vertex, for the current attributes */
        }
    }
}

/* one draw after another, as pb/pbdraw.c joins them */
static void one_after_another(void)
{
    static const uint32_t kind[] = { 6, 5, 8, 5, 7, 9, 10, 6, 5 }, len[] = { 5, 9, 8, 7, 6, 6, 5, 3, 3 };
    static uint32_t all[512], a[256][3], b[256][3];
    uint32_t n = 0, ta = 0, at = 1;
    for (unsigned d = 0; d < 9; d++) {
        if (d) {
            all[n++] = HLE_STRIP_SEP;
        }
        for (uint32_t i = 0; i < len[d]; i++) {
            all[n + i] = at++;
        }
        ta += own(kind[d], all + n, len[d], a + ta);
        n += hle_strips_make(kind[d], all + n, len[d]);
    }
    HT_EQ_INT(strips(all, n, b), ta);
    HT_CHECK(!memcmp(a, b, ta * sizeof(a[0])));
}

int main(void)
{
    HT_RUN(each_kind);
    HT_RUN(one_after_another);
    HT_DONE();
}
