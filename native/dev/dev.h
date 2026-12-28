/*
 * xbased native core — devices behind MMIO windows.
 */
#ifndef NATIVE_DEV_DEV_H
#define NATIVE_DEV_DEV_H

#include "native/core/nc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* NV2A register space at 0xFD000000 and its vblank clock. */
void nc_dev_nv2a_init(void);
/* the RAM size the GPU reports (PFB_CSTATUS: 64 or 128 MiB) */
void nc_dev_nv2a_set_ram(uint32_t bytes);
uint64_t nc_dev_nv2a_vblanks(void);
/* The video mode's refresh rate (50 or 60 Hz): the vblank clock's. */
void nc_dev_nv2a_refresh(unsigned hz);
/* A 50 Hz mode's vblank at 60 Hz from now on (native/kernel/ex.c: a PAL
 * title kept off PAL-60's flag, run at 60 Hz all the same) */
void nc_dev_nv2a_pal60_vblank(bool on);
/* The video mode's frame buffer pitch and format (AvSetDisplayMode): the
 * push-buffer decoder's display size; fb, the frame buffer it shows (a title
 * drawing it with the CPU). */
void nc_dev_nv2a_display_mode(uint32_t pitch, uint32_t xfmt, unsigned hz, uint32_t fb);
/* AV_OPTION_BLANK_SCREEN: the output black while on (the decoder's display) */
void nc_dev_nv2a_display_blank(bool on);
/* The AV mode AvSetDisplayMode last set (0 none): its output kind, the WSS
 * flag and the register table index (the picture's shape: app/present.c) */
void nc_dev_nv2a_av_mode_set(uint32_t mode);
uint32_t nc_dev_nv2a_av_mode(void);
/* The title's own shape, from its D3DPRESENT_PARAMETERS.Flags as D3D set the
 * mode (native/kernel/ex.c): 0 not known, 1 4:3, 2 16:9 (D3DPRESENTFLAG_WIDESCREEN) */
void nc_dev_nv2a_av_title_set(uint32_t shape);
uint32_t nc_dev_nv2a_av_title(void);
/* ... as the title (its id) last had it, in this or an earlier run (0: never seen) */
uint32_t nc_dev_nv2a_av_title_remembered(void);
/* The titles that run at their own frame rate whatever the options say
 * (uncapped, their threads race): 1 for one of them. _pace sets it for the
 * title that boots, the vblank then never comes early for it. */
int nc_dev_nv2a_title_pace_mode(uint32_t title_id, const char *name);
void nc_dev_nv2a_title_pace(uint32_t title_id, const char *name);
/* A mod's vblank: n times the video mode's rate (1-4; before the title boots). */
void nc_dev_nv2a_vblank_multiply(unsigned n);
/* A vsync of the panel the frames are shown on (host monotonic ns, the
 * Choreographer's frame time): the vblank locks to the panel's. */
void nc_dev_nv2a_display_vsync(uint64_t ns);
/* The display's own refresh period (its mode's, ns; 0: unknown): the vblank
 * locks to the vsyncs seen only while they keep to it. */
void nc_dev_nv2a_display_nominal(uint64_t period_ns);
#ifdef XBASED_UWP
/* The display's refresh period as its vsyncs have it (ns; 0: not yet: the
 * Xbox's vsync.c) */
uint64_t nc_dev_nv2a_display_period(void);
#else
/* The display mode's refresh period (ns; 0: not known) */
uint64_t nc_dev_nv2a_mode_period(void);
/* The presenter gives the display a picture for each refresh, and the vsyncs
 * it sees them go on at (hle_host_display_sync) */
void nc_dev_nv2a_display_filled(bool on);
/* The display refreshes as pictures come (G-Sync, FreeSync), as its vsyncs
 * had it when it was last not given one for each */
bool nc_dev_nv2a_display_variable(void);
#endif
/* When the last vblank came (host monotonic ns), and one's period */
uint64_t nc_dev_nv2a_last_vblank(void);
uint64_t nc_dev_nv2a_vblank_period(void);
/* How near whole refreshes a pace must be for its vblanks to keep to them */
uint64_t nc_dev_nv2a_lock_near(uint64_t every);
/* The frame rate lifted: the vblanks come by the game's flips, or by its
 * limit, not by that period */
bool nc_dev_nv2a_uncapped(void);
/* Where the title's movie player counts its reads of the vblanks' count
 * (kernel/fixups.c): while they go on, a movie plays by it and the vblanks
 * come by that period, the frame rate lifted or not. */
void nc_dev_nv2a_movie(const uint32_t *reads);
/* True while the vblank is locked to the display's vsyncs (a fixed refresh
 * rate that a frame is a whole number of). */
bool nc_dev_nv2a_vblank_locked(void);
/* ... the display's refreshes a vblank then (1-4, up to 8 when asked;
 * 0 not locked). */
unsigned nc_dev_nv2a_vblank_refreshes(void);
/* The most refreshes a vblank locks to: 4 (240 Hz at 60), or up to 8 (480
 * Hz) while black frames ask for them (#697). */
void nc_dev_nv2a_set_lock_max(unsigned k);
/* ... and placed for a presenter that shows each frame a lead after its
 * vblank (Windows' frame): frames are shown as they come, at their times. */
bool nc_dev_nv2a_vblank_timed(void);
/* The presenter looked for a new front image (host monotonic ns): the vblank
 * keeps half a panel period from its pickups. */
void nc_dev_nv2a_display_pickup(uint64_t ns);
/* ... and it picked up one that came then */
void nc_dev_nv2a_display_came(uint64_t ns);
#ifdef __ANDROID__
/* The compositor takes what there is so long after each vsync */
void nc_dev_nv2a_display_takes(int64_t after_ns);
#endif
/* The panel's next vsync after `after` (host monotonic ns); 0 if not known. */
uint64_t nc_dev_nv2a_next_vsync(uint64_t after);
/* Register files for the remaining windows (0xFE000000-0xFFFFFFFF). */
void nc_dev_misc_init(void);

/* The MCPX APU (0xFE800000, IRQ 5) over guest RAM (native/dev/apu). */
struct NcVm;
void nc_dev_apu_init(struct NcVm *vm);
/* A CPU thread waits for the GP DSP to take a DirectSound command (the word
 * at host address word to clear): the APU runs its frames to completion
 * meanwhile; returns when the word clears or after about a millisecond. */
void nc_dev_apu_spin_wait(const uint32_t *word);
/* The guest's time left out ns while the guest's CPU was held (host.h
 * hle_host_guest_hold), the APU playing on: its sample counter goes on
 * with it. */
void nc_dev_apu_time_held(uint64_t ns);
/* aci.c: the AC'97 audio codec interface (0xFEC00000, IRQ 6). */
void nc_dev_aci_init(struct NcVm *vm);
/* nvnet.c: the Ethernet controller (0xFEF00000, IRQ 4) and its link state for
 * PhyGetLinkState (XNET_ETHERNET_LINK_*; 0: no link). */
void nc_dev_nvnet_init(struct NcVm *vm);
/* PhyInitialize: the PHY negotiates its link (up a moment later, with its
 * interrupt), as the kernel's has it do. */
void nc_dev_nvnet_phy_init(void);
uint32_t nc_dev_nvnet_link_state(void);

/* x86 I/O ports (IN/OUT); bytes is 1, 2 or 4. */
uint32_t nc_port_in(uint16_t port, unsigned bytes);
void nc_port_out(uint16_t port, unsigned bytes, uint32_t value);
/* the run ended: each port's first accesses logged again */
void nc_port_end(void);

/* The run's end (native/core/core.c nc_core_end), the guest's CPU thread
 * already gone:
 * nc_dev_stop, phase 1 (after nc_hle_stop, before nc_kernel_stop): every
 * device thread joined (the vblank, PTIMER's alarm, AC'97's PCM, the APU's
 * frame, voice workers and drain, OHCI's frames, the NIC's and the
 * network's), the communicator's microphone and earpiece closed, the
 * wheel's forces off. Nothing of the run's devices runs after it, on any
 * thread; the audio output stream (the process's) plays silence.
 * nc_dev_end, phase 2 (after nc_hle_end, before nc_kernel_end): what the
 * run allocated freed and every device's statics as before the first run
 * (the MMIO and interrupt registries too), so the next nc_core_boot's
 * device inits run as in a new process. The next run's options (core/
 * options.c: audio=, hrtf=, net=...) are applied after it. */
void nc_dev_stop(void);
void nc_dev_end(void);
/* each device's part of them (nc_dev_stop / nc_dev_end call these) */
void nc_dev_nv2a_stop(void);
void nc_dev_nv2a_end(void);
void nc_dev_apu_stop(void);
void nc_dev_apu_end(void);
void nc_dev_aci_stop(void);
void nc_dev_aci_end(void);
void nc_dev_nvnet_stop(void);
void nc_dev_nvnet_end(void);

#ifdef __cplusplus
}
#endif

#endif
