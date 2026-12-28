/*
 * xbased HLE GPU — push-buffer mode: the title's own D3D runs as guest code,
 * and the HLE takes what it sends the GPU, the NV2A push buffer, from the
 * host's register model (host.h hle_host_gpu_reg*). A decode thread runs
 * the DMA pusher (pusher.h) from DMA_GET to DMA_PUT on every kick and
 * reports GET as it consumes; the Kelvin methods are drawn (pbdraw.h), and
 * what synchronizes D3D with the GPU takes effect (object binding, Kelvin's
 * semaphore release, the flip counters, traps, reports). It starts with the
 * title (core/title.c).
 */
#ifndef HW_XBOX_HLE_PB_PBMODE_H
#define HW_XBOX_HLE_PB_PBMODE_H

#include <stdbool.h>
#include <stdint.h>

/* Starts push-buffer mode for the title (the decode thread; the host's GPU
 * model hands its push buffer to the HLE from now on). */
void hle_pb_start(void);
void hle_pb_stop(void);
/* The run's end, after hle_pb_stop: every static of the mode reset */
void hle_pb_end(void);
bool hle_pb_active(void);
/* The host: the guest wrote channel 0's DMA_PUT (any thread). */
void hle_pb_kick(void);
/* Any thread: the decoder stops at its next method (pbdraw.c
 * hle_pbd_boundary: what was recorded up to value submitted, a guest
 * thread's landing request served), or at its next pass. */
void hle_pb_boundary_request(uint64_t value);
/* The guest wrote DMA_PUT (its vCPU thread): a kick, and the thread known to
 * the stutter / hang monitor (hitch.h) */
void hle_pb_put(void);
/* The primitive the next SET_BEGIN_END begins, where the methods between the
 * one being decoded and it, all on the 3D object and in the push buffer given
 * already, change nothing (pbdraw.c hle_pbd_same), else 0: pbdraw.c joins
 * such draws. prim: the one being ended; cload: where the next constants go;
 * *to: where that begin's word is in the push buffer, 0 with nothing between. */
uint32_t hle_pb_next_begin(uint32_t prim, uint32_t cload, uint32_t *to);
/* pbdraw.c: a frame swapped went to the display (its flip), for the frame
 * latency (pbmode.c fl_hold). Any thread. */
void hle_pb_frame_flipped(void);
/* pbdraw.c, at a flip of the guest's (its vblank ISR's, the vCPU thread):
 * frame (the frames swapped counting it) shown, swapped (its
 * FLIP_INCREMENT_WRITE decoded) at swap_ns: what a hold cost (pbmode.c) */
void hle_pb_frame_shown(uint32_t frame, int64_t swap_ns);
/* pbdraw.c, at a flip of the guest's: it runs in a software trap's handler
 * (the decoder waits for it, its interrupt not cleared yet or PGRAPH's FIFO
 * access not back); the flip came before its frame's FLIP_INCREMENT_WRITE
 * (the read counter has caught up with the write one). */
bool hle_pb_in_trap(void);
bool hle_pb_flip_ahead(void);
/* The title that boots (native/dev/nv2a.c nc_dev_nv2a_title_pace): its id
 * and its certificate's title, for what the frame latency hold does
 * differently for it (pbmode.c). */
void hle_pb_title(uint32_t title_id, const char *name);
/* The guest is writing DMA_PUT = put (its vCPU thread), before the register
 * holds it: the report scout reads what it pushed (mem/barrier.h
 * hle_barrier_report_pushed) before the decoder can. */
void hle_pb_pushed(uint32_t put);
/* The guest wrote DMA_GET, the channel's or CACHE1's (a reset, a channel
 * set-up): the scout syncs again. */
void hle_pb_get(void);
/* The guest wrote PCRTC_START: the display shows the memory at pa (any
 * thread; the decode thread presents it). */
void hle_pb_display_start(uint32_t pa);
/* AvSetDisplayMode (any thread): its frame buffer's pitch and format, the
 * mode's refresh (50 or 60 Hz) and width when its timing tells it (0: by the
 * pitch); the decoder's display takes its size from them
 * (hle_pb_display_mode_get: 0s while none was set; its return value counts
 * the modes set). */
void hle_pb_display_mode(uint32_t pitch, uint32_t xfmt, unsigned hz, uint32_t w);
uint32_t hle_pb_display_mode_get(uint32_t *pitch, uint32_t *xfmt, unsigned *hz, uint32_t *w);
/* AvSetDisplayMode (any thread), after hle_pb_display_mode: the frame buffer
 * the display scans out; one a title draws with the CPU, having no GPU
 * device, is shown (hle_pbd_cpu_display). */
void hle_pb_display_fb(uint32_t pa);
/* AvSendTVEncoderOption's AV_OPTION_BLANK_SCREEN (any thread): the output
 * black while on, whatever the display scans out (hle_pbd_blank). */
void hle_pb_display_blank(bool on);
/* The vblank thread, each vblank: when the title hasn't flipped for a while,
 * the decode thread looks whether the CPU changed the frame on screen
 * (hle_pbd_scanout). */
void hle_pb_vblank(void);
/* The guest wrote PVIDEO's BUFFER (show: the overlay the registers
 * describe) or STOP (hidden); any thread, the decode thread applies it. */
void hle_pb_overlay_changed(bool show);
/* The guest wrote PFIFO CACHE1's DMA_SUBROUTINE (any thread): the decoder
 * takes it before its next branch or method. */
void hle_pb_subroutine_written(uint32_t v);
/* The guest programmed the DAC's 256 colour entries (PRMDIO palette, R / G
 * / B planes): the display's gamma ramp (any thread; the decode thread
 * applies it). */
void hle_pb_gamma(const uint8_t rgb[3][256]);
/* The guest counted a flip read (PGRAPH's INCREMENT: a vblank's or a trap
 * handler's flip, any thread). */
void hle_pb_flip_read(void);
/* PGRAPH waits in FLIP_STALL for a flip (any thread). */
bool hle_pb_flip_waiting(void);
/* the FLIP_STALLs that waited so far (one a frame, uncapped) */
uint32_t hle_pb_flip_stalls(void);
/* cb runs on the decode thread each time PGRAPH starts waiting in FLIP_STALL
 * (the uncapped vblank's early one, at once rather than at its next look). */
void hle_pb_on_flip_wait(void (*cb)(void));
/* Once a second: kicks, words, the method histogram's top, errors. */
void hle_pb_diag(void);
/* debug (the decode thread): the decoder's GET and the guest's PUT */
void hle_pb_debug_pos(uint32_t *get, uint32_t *put);

#endif
