/*
 * xbased HLE GPU — the display images: the frames the render
 * thread writes at its swaps, and the window's presenter (vk/swapchain.c)
 * shows. Slot states are shared by the render thread (write), the timeline
 * watcher (complete), the DPC on the vCPU thread (present) and the window's
 * thread (acquire/release).
 */
#ifndef HW_XBOX_HLE_VK_DISPLAY_H
#define HW_XBOX_HLE_VK_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

/* The front image, the previous one until the presenter releases it, the
 * next frame (done, waiting for its vblank) and the one being rendered: with
 * the guest's lead of 2 swaps, three slots made the render thread wait for
 * a free one nearly every frame. */
#define HLE_DISP_SLOTS 4

/* Once, before the presenter may come (hle_back_start). */
void hle_disp_setup(void);
/* Render thread. */
int hle_disp_init(uint32_t w, uint32_t h);
/* pa: the frame's memory (HleCmdSwap.pa). */
int hle_disp_begin_write(uint32_t swap_id, uint64_t value, uint32_t pa, bool movie);
/* ... its copy submitted: the presenter may take the slot from now on (the
 * one queue puts its reads after the copy). Made front before that (a
 * flip handled while the render thread was still writing it), a slot
 * picked up at once was read before the copy and showed the frame last in
 * it, two swaps old (#790). */
void hle_disp_end_write(int slot);
void hle_disp_size(uint32_t *w, uint32_t *h);
/* Watcher thread. */
void hle_disp_on_complete(uint64_t completed);
/* DPC (vCPU): make the slot holding swap_id the front image. */
bool hle_disp_present(uint32_t swap_id);
/* ... due on screen at due_ns (CLOCK_MONOTONIC; 0: as it comes): the instant
 * the console would show it, the vblank its flip took effect at. The
 * presenter shows it a fixed lead after that instant rather than as it
 * arrives, so the frames on screen are as far apart as the vblanks were. */
bool hle_disp_present_at(uint32_t swap_id, uint64_t due_ns);
/* A present before its frame is written applies when it is (else it is
 * lost): push-buffer mode, where the title's own flips can run ahead of the
 * render thread (uncapped). */
void hle_disp_present_late(bool on);
/* The presenter's thread: a slot it acquired (back_int.h hle_disp_acquire)
 * and submitted its last read of: the render thread may write it again (the
 * one queue puts the write after the read). */
void hle_disp_release(int slot);
/* Render thread, the run's end (nc_hle_end): the front picture kept on
 * screen as swap 0, the other slots free. */
void hle_disp_run_end(void);
/* Between runs (the app's thread): no picture, black from the next refresh. */
void hle_disp_blank(void);

typedef struct HleDispStats {
    uint64_t written, presented, dropped, write_waits;
} HleDispStats;
HleDispStats hle_disp_stats(void);

/* The display's gamma ramp (SetGammaRamp). The Xbox applies it at scanout,
 * so a ramp that changes between swaps shows at once: Forza fades its
 * splash screens in and out with it, each presented once. A consumer that
 * applies the ramp where it draws says so before the first swap and gets
 * frames without it; otherwise the render thread bakes it into each frame. */
void hle_disp_gamma_by_consumer(bool on);
bool hle_disp_gamma_consumer(void);
/* Render thread: the ramp SetGammaRamp set (identity: no change). */
void hle_disp_set_gamma(const uint8_t rgb[3][256], bool identity);
/* Consumer: the ramp, when it changed since *gen (false: unchanged). */
bool hle_disp_gamma(uint8_t rgb[3][256], bool *identity, uint32_t *gen);
/* The ramp's sequence number now (what *gen becomes): a look, no copy. */
uint32_t hle_disp_gamma_seq(void);
/* Identity again (between runs) */
void hle_disp_gamma_reset(void);
/* The presenter's look for a new frame, without taking it: the front one's
 * generation and swap id (false: none, or its picture still being written),
 * and the frames made front so far with when the last of them came
 * (CLOCK_MONOTONIC ns), all of one moment. */
typedef struct HleDispLook {
    uint32_t gen, swap_id;
    uint32_t fronts;
    uint64_t came_ns;
} HleDispLook;
bool hle_disp_front(HleDispLook *l);
/* The presenter, at each look: frames are to come as they are written, not
 * as they are flipped, once the GPU ends each one ns or more after its flip
 * (display.c gpu_ended; 0: always as flipped). */
void hle_disp_early_after(int64_t ns);
/* A wait of up to ms for a frame made front after the first `seen` of them
 * (true: one came), to show each as it comes. */
bool hle_disp_wait_front(uint32_t seen, int ms);

#endif
