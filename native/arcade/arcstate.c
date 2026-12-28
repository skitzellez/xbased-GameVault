/*
 * xbased native core — a Chihiro's devices in a savestate (the ARC section,
 * native/state/arc.def): the media board, the JVS I/O board, the card
 * readers and the base board's two AN2131s. A state is a file that may come
 * from anywhere: what indexes a buffer is checked before it is taken.
 */
#include "native/arcade/arcstate.h"
#include "native/state/sections.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* where a board's endpoints' transfers stood: offsets in the board, -1 none */
typedef struct {
    int32_t in_off[NC_BB_EPS], in_remain[NC_BB_EPS];
    int32_t out_off[NC_BB_EPS], out_remain[NC_BB_EPS];
} NcArcEps;

#define NC_DEF_SECTION ARC
#define NC_DEF_FILE "native/state/arc.def"
#include "native/state/def.h"

/* the board's buffers a transfer goes from or to */
static const struct {
    size_t off, size;
} k_areas[] = {
    {offsetof(NcBoard, nv), sizeof(((NcBoard *)0)->nv)},
    {offsetof(NcBoard, jvs_in), sizeof(((NcBoard *)0)->jvs_in)},
    {offsetof(NcBoard, jvs_out), sizeof(((NcBoard *)0)->jvs_out)},
    {offsetof(NcBoard, uart_buf), sizeof(((NcBoard *)0)->uart_buf)},
    {offsetof(NcBoard, uart0_buf), sizeof(((NcBoard *)0)->uart0_buf)},
};

static int32_t ep_off(const NcBoard *b, const uint8_t *p)
{
    const uint8_t *base = (const uint8_t *)b;
    return p && p >= base && p <= base + sizeof(*b) ? (int32_t)(p - base) : -1;
}

/* a transfer of remain bytes at off: inside one of the buffers (none: off -1) */
static bool ep_fits(int32_t off, int32_t remain)
{
    if (remain < 0) {
        return false;
    }
    if (off == -1) {
        return true;
    }
    for (size_t i = 0; i < sizeof(k_areas) / sizeof(k_areas[0]); i++) {
        if (off >= 0 && (size_t)off >= k_areas[i].off && (size_t)off + (size_t)remain <= k_areas[i].off + k_areas[i].size) {
            return true;
        }
    }
    return false;
}

static void board_save(NcBuf *b, const NcBoard *bd)
{
    NcArcEps e;
    nc_rec_put(b, &nc_rec_NcBoard, bd);
    for (int i = 0; i < NC_BB_EPS; i++) {
        e.in_off[i] = ep_off(bd, bd->in[i].pos);
        e.in_remain[i] = e.in_off[i] < 0 ? 0 : bd->in[i].remain;
        e.out_off[i] = ep_off(bd, bd->out[i].wpos);
        e.out_remain[i] = bd->out[i].remain;
    }
    nc_rec_put(b, &nc_rec_NcArcEps, &e);
}

/* into tmp (a copy of the board), checked; false: not a state's to take */
static bool board_read(NcRd *r, unsigned v, NcBoard *tmp, NcArcEps *e)
{
    memset(e, 0, sizeof(*e));
    nc_rec_get(r, &nc_rec_NcBoard, tmp, v);
    nc_rec_get(r, &nc_rec_NcArcEps, e, v);
    if (r->fail || tmp->jvs_in_len < 0 || tmp->jvs_in_len > (int)sizeof(tmp->jvs_in) || tmp->jvs_out_used < 0 ||
        tmp->jvs_out_used > (int)sizeof(tmp->jvs_out) || tmp->reply_len < 0 || tmp->reply_len > (int)sizeof(tmp->reply) ||
        tmp->step < 0 || tmp->step >= (int)sizeof(tmp->packet)) {
        return false;
    }
    for (int i = 0; i < NC_BB_EPS; i++) {
        if (!ep_fits(e->in_off[i], e->in_remain[i]) || !ep_fits(e->out_off[i], e->out_remain[i])) {
            return false;
        }
    }
    return true;
}

static void board_take(NcBoard *bd, const NcBoard *tmp, const NcArcEps *e)
{
    memcpy(bd, tmp, sizeof(*bd));
    uint8_t *base = (uint8_t *)bd;
    for (int i = 0; i < NC_BB_EPS; i++) {
        bd->in[i].pos = e->in_off[i] < 0 ? NULL : base + e->in_off[i];
        bd->in[i].remain = e->in_remain[i];
        bd->out[i].wpos = e->out_off[i] < 0 ? NULL : base + e->out_off[i];
        bd->out[i].remain = e->out_remain[i];
    }
}

bool nc_arc_state_save(NcBuf *b)
{
    NcMbState *mb = nc_chihiro_state();
    nc_buf_u8(b, mb->on);
    if (!mb->on) {
        return true;
    }
    nc_rec_put(b, &nc_rec_NcMbState, mb);
    NcJvsIo *io = nc_jvs_state_lock();
    nc_rec_put(b, &nc_rec_NcJvsIo, io);
    nc_jvs_state_unlock();
    NcCardState *c = nc_card_state_lock();
    nc_rec_put(b, &nc_rec_NcCardState, c);
    nc_card_state_unlock();
    NcIcCardState *ic = nc_iccard_state_lock();
    nc_rec_put(b, &nc_rec_NcIcCardState, ic);
    nc_iccard_state_unlock();
    for (int i = 0; i < 2; i++) {
        const NcBoard *bd = nc_baseboard_state(i);
        nc_buf_u8(b, bd != NULL);
        if (bd) {
            board_save(b, bd);
        }
    }
    return true;
}

bool nc_arc_state_load(NcRd *r, unsigned v)
{
    NcMbState *mb = nc_chihiro_state();
    const bool was = nc_rd_u8(r);
    if (r->fail || was != mb->on) {
        return false;       /* a Chihiro's state in an Xbox run, or the other way */
    }
    if (!was) {
        return true;
    }
    NcMbState m = *mb;
    nc_rec_get(r, &nc_rec_NcMbState, &m, v);
    NcJvsIo *io = nc_jvs_state_lock();
    NcJvsIo j = *io;
    nc_jvs_state_unlock();
    nc_rec_get(r, &nc_rec_NcJvsIo, &j, v);
    NcCardState *cs = nc_card_state_lock();
    NcCardState *c = malloc(sizeof(*c));
    if (c) {
        *c = *cs;
    }
    nc_card_state_unlock();
    NcIcCardState ic = *nc_iccard_state_lock();
    nc_iccard_state_unlock();
    NcBoard *tmp[2] = {NULL, NULL};
    NcArcEps eps[2];
    bool ok = c != NULL;
    if (ok) {
        nc_rec_get(r, &nc_rec_NcCardState, c, v);
        ok = !r->fail && j.gear >= 0 && j.gear <= 6 && j.start_hold[0] >= 0 && j.start_hold[1] >= 0 &&
             j.start_hold[0] <= 1000 && j.start_hold[1] <= 1000 && c->rx_len >= 0 && c->rx_len <= (int)sizeof(c->rx) &&
             c->tx_len >= 0 && c->tx_len <= (int)sizeof(c->tx) && c->param_len >= 0 &&
             c->param_len <= (int)sizeof(c->param) && c->out_len >= 0 && c->out_len <= (int)sizeof(c->out) && c->step >= 0;
        nc_rec_get(r, &nc_rec_NcIcCardState, &ic, v);
        ok = ok && !r->fail && ic.rx_len >= 0 && ic.rx_len <= (int)sizeof(ic.rx) && ic.tx_len >= 0 &&
             ic.tx_len <= (int)sizeof(ic.tx);
    }
    for (int i = 0; i < 2 && ok; i++) {
        NcBoard *bd = nc_baseboard_state(i);
        const bool had = nc_rd_u8(r);
        if (r->fail || had != (bd != NULL)) {
            ok = false;
            break;
        }
        if (bd) {
            tmp[i] = malloc(sizeof(NcBoard));
            ok = tmp[i] != NULL;
            if (ok) {
                memcpy(tmp[i], bd, sizeof(NcBoard));
                ok = board_read(r, v, tmp[i], &eps[i]);
            }
        }
    }
    if (ok) {
        *mb = m;
        io = nc_jvs_state_lock();
        j.test = io->test;          /* the buttons held now (the state's skipped ones) */
        j.service = io->service;
        j.test_pressed = io->test_pressed;
        *io = j;
        nc_jvs_state_unlock();
        cs = nc_card_state_lock();
        *cs = *c;
        nc_card_state_unlock();
        *nc_iccard_state_lock() = ic;
        nc_iccard_state_unlock();
        for (int i = 0; i < 2; i++) {
            if (tmp[i]) {
                board_take(nc_baseboard_state(i), tmp[i], &eps[i]);
            }
        }
        nc_baseboard_loaded();
    }
    free(c);
    free(tmp[0]);
    free(tmp[1]);
    return ok;
}
