/*
 * xbased HLE GPU — the draw state the Kelvin registers make (hw/xbox/hle/pb/kelvin.c).
 */
#include "hle_test.h"

#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/pb/kelvin.h"
#include "hw/xbox/hle/shader/psh.h"

uint32_t g_hle_run = 1;

void hle_log(const char *tag, const char *fmt, ...)
{
}

/* the render states looked at (5659's numbers) */
enum { RS_ZFUNC = 57, RS_ALPHABLENDENABLE = 59, RS_SRCBLEND = 62, RS_COLORWRITEENABLE = 67, RS_STENCILPASS = 69,
       RS_STENCILENABLE = 144 };

static HleCmdState g_st;

static const HleCmdState *made(void)
{
    hle_kelvin_state(&g_st);
    return &g_st;
}

/* blending on, every channel written, the stencil counting: a shadow volume of Sonic Riders' cutscenes */
static void volume(void)
{
    hle_kelvin_method(0x0304, 1);
    hle_kelvin_method(0x0344, 0x302);
    hle_kelvin_method(0x0348, 0x303);
    hle_kelvin_method(0x0350, 0x8006);
    hle_kelvin_method(0x0358, 0x01010101);
    hle_kelvin_method(0x032C, 1);
    hle_kelvin_method(0x0378, 0x8507);
}

/* The logic operation stands in the blending's place; the depth and the stencil go on. */
static void test_logic_op(void)
{
    hle_kelvin_end();
    volume();
    const HleCmdState *s = made();
    HT_EQ_U32(s->rs[RS_ALPHABLENDENABLE], 1);
    HT_EQ_U32(s->rs[RS_COLORWRITEENABLE], 0x01010101);
    HT_EQ_U32(s->rs[HLE_RS_NV_LOGICOP], 0);

    /* NOOP: no colour written (#591) */
    uint32_t gen = hle_kelvin_state_gen();
    hle_kelvin_method(0x17BC, 1);
    hle_kelvin_method(0x17C0, 0x1505);
    HT_CHECK(hle_kelvin_state_gen() != gen);        /* (a draw after it makes its state again) */
    s = made();
    HT_EQ_U32(s->rs[RS_COLORWRITEENABLE], 0);
    HT_EQ_U32(s->rs[RS_ALPHABLENDENABLE], 0);
    HT_EQ_U32(s->rs[HLE_RS_NV_LOGICOP], 0);
    HT_EQ_U32(s->rs[RS_STENCILENABLE], 1);
    HT_EQ_U32(s->rs[RS_STENCILPASS], 0x8507);

    /* COPY: the draw's colour, unblended (Blinx) */
    hle_kelvin_method(0x17C0, 0x1503);
    s = made();
    HT_EQ_U32(s->rs[RS_COLORWRITEENABLE], 0x01010101);
    HT_EQ_U32(s->rs[RS_ALPHABLENDENABLE], 0);
    HT_EQ_U32(s->rs[HLE_RS_NV_LOGICOP], 0);

    /* the others: the back end's (vk/draw.c LOGIC_OP) */
    for (uint32_t op = 0x1500; op <= 0x150F; op++) {
        if (op == 0x1503 || op == 0x1505) {
            continue;
        }
        hle_kelvin_method(0x17C0, op);
        s = made();
        HT_EQ_U32(s->rs[HLE_RS_NV_LOGICOP], op);
        HT_EQ_U32(s->rs[RS_COLORWRITEENABLE], 0x01010101);
        HT_EQ_U32(s->rs[RS_ALPHABLENDENABLE], 0);
    }

    /* not an operation: refused, the last one kept */
    hle_kelvin_method(0x17C0, 0x1506);
    hle_kelvin_method(0x17C0, 0);
    hle_kelvin_method(0x17C0, 0x1510);
    s = made();
    HT_EQ_U32(s->rs[HLE_RS_NV_LOGICOP], 0x1506);

    /* off: the blending as it was */
    hle_kelvin_method(0x17BC, 0);
    s = made();
    HT_EQ_U32(s->rs[RS_ALPHABLENDENABLE], 1);
    HT_EQ_U32(s->rs[RS_SRCBLEND], 0x302);
    HT_EQ_U32(s->rs[RS_COLORWRITEENABLE], 0x01010101);
    HT_EQ_U32(s->rs[HLE_RS_NV_LOGICOP], 0);
}

/* A value the chip doesn't take leaves the register as it was (Rolling's depth function 0, #791). */
static void test_refused(void)
{
    hle_kelvin_end();
    hle_kelvin_method(0x0354, 0x203);
    hle_kelvin_method(0x0354, 0);
    HT_EQ_U32(made()->rs[RS_ZFUNC], 0x203);
    hle_kelvin_method(0x0354, 0x207);
    HT_EQ_U32(made()->rs[RS_ZFUNC], 0x207);
}

int main(void)
{
    HT_RUN(test_logic_op);
    HT_RUN(test_refused);
    HT_DONE();
}
