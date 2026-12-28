/*
 * The voice processor's reading of a voice's samples (vp.c voice_fill_block),
 * over a guest memory of the test's own: a loop plays every sample of its
 * length whatever the length, a sound and a stream's segments play each of
 * theirs once, a sound started the way DirectSound starts one from a given
 * position plays from there to its end, a loop that starts just before its
 * buffer (-1) plays on round it, and one that starts past its end is silence,
 * not a hang. And which voices are 3D ones: by their list, not their number.
 */
#include "native/dev/apu/vp/vp.c"

#define RAM_SIZE (4u << 20)
#define VOICES 0x10000u         /* the voice table */
#define SGES 0x40000u           /* the buffers' pages */
#define SSLS 0x50000u           /* the streams' segments */
#define NOTIFIERS 0x60000u
#define DATA 0x100000u          /* the samples */
#define V 100                   /* the voice under test: a 2D one */

uint8_t *g_apu_ram;
uint32_t g_apu_ram_size = RAM_SIZE;
MCPXAPUState *g_state;
unsigned g_apu_run = 1;
ApuConfig g_apu_config;
int g_apu_out_channels = 2;
int16_t g_apu_frame6[256][6];
static int g_failed;

void hle_host_mem_set_dirty(uint32_t pa, uint32_t len)
{
    (void)pa;
    (void)len;
}

bool nc_mmio_retry(void)
{
    return false;
}

void nc_log(const char *tag, const char *fmt, ...)
{
    (void)tag;
    (void)fmt;
}

int apu_out_queued(void)
{
    return 0;
}

void apu_cond_init(pthread_cond_t *c)
{
    pthread_cond_init(c, NULL);
}

void apu_thread_start(pthread_t *t, const char *name, void *(*fn)(void *), void *arg, bool joinable)
{
    (void)t;
    (void)name;
    (void)fn;
    (void)arg;
    (void)joinable;
}

static void check(bool ok, const char *what, int a, int b)
{
    if (!ok) {
        printf("FAIL  %s (%d, %d)\n", what, a, b);
        g_failed++;
    }
}

/* sample i of the data, a value of its own */
static int16_t value(uint32_t i)
{
    return (int16_t)(i + 1);
}

/* the voice as a 16-bit mono one over the data, samples 0 to ebo */
static void voice(MCPXAPUState *d, uint32_t flags, uint32_t lbo, uint32_t ebo)
{
    memset(g_apu_ram + VOICES, 0, MCPX_HW_MAX_VOICES * NV_PAVS_SIZE);
    memset(&d->vp.filters[V], 0, sizeof(d->vp.filters[V]));
    voice_set_mask(d, V, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFF,
                   flags | NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28 |
                       (uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30);
    voice_set_mask(d, V, NV_PAVS_VOICE_CUR_PSH_SAMPLE, NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO, lbo);
    voice_set_mask(d, V, NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EBO, ebo);
    voice_set_mask(d, V, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 1);
}

static bool active(MCPXAPUState *d)
{
    return voice_get_mask(d, V, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE) != 0;
}

/* the next sample the voice gives, 0 for silence */
static int next(MCPXAPUState *d, int *at)
{
    MCPXAPUVoiceFilter *vf = &d->vp.filters[V];
    if (*at == NUM_SAMPLES_PER_FRAME) {
        voice_fill_block(d, d->vp.voice_cache, V, vf);
        *at = 0;
    }
    return (int)lrintf(vf->resample_buf[2 * (*at)++] * 32768.0f);
}

static void loops(MCPXAPUState *d)
{
    static const uint32_t starts[] = { 0, 1, 7, 32 };
    for (uint32_t n = 2; n < 1100; n += n < 140 ? 1 : 37) {
        for (unsigned k = 0; k < ARRAY_SIZE(starts); k++) {
            const uint32_t lbo = starts[k];
            if (lbo >= n) {
                continue;
            }
            voice(d, NV_PAVS_VOICE_CFG_FMT_LOOP, lbo, n - 1);
            int at = NUM_SAMPLES_PER_FRAME;
            uint32_t i = 0;
            bool ok = true;
            for (uint32_t s = 0; s < 40 * n && ok; s++) {
                ok = next(d, &at) == value(i);
                i = i + 1 < n ? i + 1 : lbo;
            }
            check(ok && active(d), "a loop misses a sample: its length, its start", (int)n, (int)lbo);
        }
    }
}

static void once(MCPXAPUState *d)
{
    for (uint32_t n = 1; n < 200; n++) {
        voice(d, 0, 0, n - 1);
        int at = NUM_SAMPLES_PER_FRAME;
        bool ok = true;
        for (uint32_t s = 0; s < n + 100; s++) {
            ok &= next(d, &at) == (s < n ? value(s) : 0);
        }
        check(ok && !active(d), "a sound doesn't play each of its samples once: its length", (int)n, 0);
    }
}

/* two segments of a stream, one after the other in the first of its lists */
static void stream(MCPXAPUState *d)
{
    for (uint32_t n = 1; n < 200; n++) {
        voice(d, NV_PAVS_VOICE_CFG_FMT_DATA_TYPE | NV_PAVS_VOICE_CFG_FMT_PERSIST, 0, 0);
        memset(&d->vp.ssl[V], 0, sizeof(d->vp.ssl[V]));
        d->vp.ssl[V].count[0] = 2;
        for (uint32_t s = 0; s < 2; s++) {
            apu_ram_st32(SSLS + 8 * s, DATA + 2 * n * s);
            apu_ram_st32(SSLS + 8 * s + 4, n | NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 16);
        }
        int at = NUM_SAMPLES_PER_FRAME;
        bool ok = true;
        for (uint32_t s = 0; s < 2 * n + 100; s++) {
            ok &= next(d, &at) == (s < 2 * n ? value(s) : 0);
        }
        check(ok && d->vp.ssl[V].ssl_index == 1, "a stream misses a sample: its segments' length", (int)n, 0);
    }
}

static void method(MCPXAPUState *d, uint32_t m, uint32_t arg)
{
    mcpx_apu_vp_write(d, m, arg, 4);
}

/* DirectSound's start of a sound from a position: a loop of its first 33
 * samples until the hardware has the voice, then the sound's own end, then
 * the position */
static void from_position(MCPXAPUState *d, uint32_t n, uint32_t pos, int frames)
{
    const uint32_t fmt = NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28 |
                         (uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30;
    voice(d, 0, 0, n - 1);
    voice_set_mask(d, V, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 0);
    d->regs[NV_PAPU_TVL2D] = 0xFFFF;
    method(d, NV1BA0_PIO_SET_CURRENT_VOICE, V);
    method(d, NV1BA0_PIO_VOICE_LOCK, 1);
    method(d, NV1BA0_PIO_SET_VOICE_CFG_FMT, fmt | NV_PAVS_VOICE_CFG_FMT_LOOP);
    method(d, NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE, 0);
    method(d, NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO, 0x20);
    method(d, NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO, 0);
    method(d, NV1BA0_PIO_VOICE_LOCK, 0);
    method(d, NV1BA0_PIO_SET_ANTECEDENT_VOICE, 1u << ctz32(NV_PAPU_FEAV_LST));
    method(d, NV1BA0_PIO_VOICE_ON, V);
    int at = NUM_SAMPLES_PER_FRAME;
    bool ok = active(d);
    for (int s = 0; s < frames * NUM_SAMPLES_PER_FRAME; s++) {
        ok &= next(d, &at) == value((uint32_t)s % 33);
    }
    check(ok && active(d), "the first 33 samples don't loop: frames, position", frames, (int)pos);
    method(d, NV1BA0_PIO_VOICE_LOCK, 1);
    method(d, NV1BA0_PIO_SET_VOICE_CFG_FMT, fmt);
    method(d, NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE, 0);
    method(d, NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO, n - 1);
    method(d, NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO, 0);
    method(d, NV1BA0_PIO_VOICE_LOCK, 0);
    method(d, NV1BA0_PIO_VOICE_LOCK, 1);
    method(d, NV1BA0_PIO_SET_VOICE_BUF_CBO, pos);
    method(d, NV1BA0_PIO_VOICE_LOCK, 0);
    ok = true;
    for (uint32_t s = pos; s < n + 100; s++) {
        ok &= next(d, &at) == (s < n ? value(s) : 0);
    }
    check(ok && !active(d), "a sound doesn't play from its position to its end: length, position", (int)n, (int)pos);
}

/* a loop's start before the buffer: its 24 bits' top, the samples there first */
static void before(MCPXAPUState *d, uint32_t back)
{
    const uint32_t base = 40, n = 77;
    voice(d, NV_PAVS_VOICE_CFG_FMT_LOOP, 0x1000000u - back, n - 1);
    voice_set_mask(d, V, NV_PAVS_VOICE_CUR_PSL_START, NV_PAVS_VOICE_CUR_PSL_START_BA, 2 * base);
    int at = NUM_SAMPLES_PER_FRAME;
    bool ok = true;
    uint32_t i = base;
    for (uint32_t s = 0; s < 1000; s++) {
        ok &= next(d, &at) == value(i);
        i = i + 1 < base + n ? i + 1 : base - back;
    }
    check(ok && active(d), "a loop that starts before its buffer doesn't go round it: samples before", (int)back, 0);
}

/* Knockout Kings 2002's voice for the right speaker: 2Fh, on the 2D list with
 * no HRTF entry, its second route alone open, into bin 1 at -6 dB. It is heard
 * there as voice 100 is; on the 3D list its first four routes are the ears of
 * an entry it hasn't got. */
static void speaker(MCPXAPUState *d, uint16_t v, int list, bool heard)
{
    static const uint32_t words[][2] = {
        { NV_PAVS_VOICE_CFG_VBIN, 0x0C041422 },
        { NV_PAVS_VOICE_CFG_FMT, 0x5200E00B },
        { NV_PAVS_VOICE_CFG_HRTF_TARGET, HRTF_NULL_HANDLE },
        { NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE },
        { NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL },
        { NV_PAVS_VOICE_PAR_NEXT, 0x95F },
        { NV_PAVS_VOICE_TAR_VOLA, 0x180FFFFF },
        { NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFF },
        { NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFF },
    };
    float bins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME] = { 0 };
    float out[NUM_SAMPLES_PER_FRAME][2], six[NUM_SAMPLES_PER_FRAME][6];
    memset(g_apu_ram + VOICES, 0, MCPX_HW_MAX_VOICES * NV_PAVS_SIZE);
    memset(&d->vp.filters[v], 0, sizeof(d->vp.filters[v]));
    for (unsigned i = 0; i < ARRAY_SIZE(words); i++) {
        voice_set_mask(d, v, words[i][0], 0xFFFFFFFF, words[i][1]);
    }
    for (int f = 0; f < 8; f++) {
        memset(out, 0, sizeof(out));
        memset(six, 0, sizeof(six));
        voice_process(d, d->vp.voice_cache, bins, out, six, v, list);
    }
    float level[2] = { 0 }, others = 0;
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        level[0] = fmaxf(level[0], fabsf(out[i][0]));
        level[1] = fmaxf(level[1], fabsf(out[i][1]));
        for (int ch = 0; ch < 6; ch++) {
            others = ch == 1 ? others : fmaxf(others, fabsf(six[i][ch]));
        }
        check(six[i][1] == out[i][1], "the right speaker of six isn't the right of two: voice, list", v, list);
    }
    /* (sample 255 or so of the data, half as loud) */
    check(heard ? level[1] > 0.003f && level[1] < 0.005f : level[1] == 0.0f,
          "the right speaker's voice: number, list", v, list);
    check(level[0] == 0.0f && others == 0.0f, "the right speaker's voice is heard on another: number, list", v, list);
}

int main(void)
{
    g_apu_ram = calloc(1, RAM_SIZE);
    MCPXAPUState *d = g_state = calloc(1, sizeof(*d));
    d->ram_ptr = g_apu_ram;
    d->ram_size = RAM_SIZE;
    d->regs[NV_PAPU_VPVADDR] = VOICES;
    d->regs[NV_PAPU_VPSGEADDR] = SGES;
    d->regs[NV_PAPU_VPSSLADDR] = SSLS;
    d->regs[NV_PAPU_FENADDR] = NOTIFIERS;
    d->vp.voice_cache = g_apu_ram + VOICES;
    d->vp.ssl_cache = g_apu_ram + SSLS;
    for (uint32_t p = 0; p < 16; p++) {
        apu_ram_st32(SGES + 8 * p, DATA + p * APU_PAGE_SIZE);
    }
    for (uint32_t i = 0; i < 30000; i++) {
        const int16_t s = value(i);
        memcpy(g_apu_ram + DATA + 2 * i, &s, 2);
    }

    loops(d);
    once(d);
    stream(d);
    from_position(d, 5000, 1234, 1);
    from_position(d, 5000, 1, 3);
    from_position(d, 5000, 4999, 2);
    from_position(d, 100, 64, 5);

    before(d, 1);
    before(d, 33);

    attenuation_init();
    filter_coefficient_init();
    lagrange_init();
    d->monitor.point = MCPX_APU_DEBUG_MON_VP;
    g_apu_out_channels = 6;
    speaker(d, 100, VOICE_LIST_2D, true);
    speaker(d, 0x2F, VOICE_LIST_2D, true);
    speaker(d, 0x2F, VOICE_LIST_MP, true);
    speaker(d, 0x2F, VOICE_LIST_3D, false);
    g_apu_out_channels = 2;

    /* a loop that starts past its end */
    voice(d, NV_PAVS_VOICE_CFG_FMT_LOOP, 500, 100);
    int at = NUM_SAMPLES_PER_FRAME;
    for (int s = 0; s < 1000; s++) {
        const int got = next(d, &at);
        check(got == (s <= 100 ? value((uint32_t)s) : 0), "a loop that starts past its end isn't silent after it", s, got);
    }

    printf(g_failed ? "%d failed\n" : "PASS\n", g_failed);
    return g_failed != 0;
}
