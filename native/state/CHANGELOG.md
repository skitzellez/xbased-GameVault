# Savestate changelog

One entry per section version (tools/native/statelock.py).

## ACI, APU, CACHE, FILE, KERN, MISC, MM, NV2A, PAGE, PBD, RAM, THRD, TIMR, USB, VM v1 (2026-10-20)

- first version

## FILE v2 (2026-10-21, after ba8ad66cc6)

- NcFile.del: a file deleted through a handle stays until the last handle on it closes (v1 states: a file deleted while open reopens empty)
- upgraded: v1..v1 states load

## MODS v1 (2026-10-21, after 6abc1f8db4)

- first version

## TIMR v2 (2026-10-22, after ed4707c8ae)

- a timer's APC routine, context and thread (NtSetTimerEx's TimerApcRoutine, delivered at expiry)
- upgraded: v1..v1 states load

## FILE v3 (2026-10-23, after e9b90ac2d6)

- NcFile.no_buffering: a handle opened with FILE_NO_INTERMEDIATE_BUFFERING; only its writes pend (v2 states: buffered, writes complete in the call)
- upgraded: v1..v2 states load

## THRD v2 (2026-10-25, after 8768ba9ef1)

- NcThread.tib_base, frame_top: a thread's stack keeps the Xbox kernel's FX save area (0x210 bytes) under its top; the TIB's StackBase (fs:[4]) and the thread's frames sit under it (v1 states: 0, the stack's old layout, kept)
- upgraded: v1..v1 states load

## KERN v2 (2026-10-26, after a8d491bd5d)

- NcKernel.handles_more: the handle table grows from 4096 slots to 16384 (Super Monkey Ball Deluxe keeps ~6100 files open); its slots past 4096 (v1 states: none, all free)
- upgraded: v1..v1 states load

## MM v2 (2026-10-26, after d5616b97b1)

- Contig.protect: a contiguous block's protection, cache bits included (MmAllocateContiguousMemoryEx's ProtectionType, MmSetAddressProtect), for MmQueryAddressProtect (v1 states: 0, read-write)
- upgraded: v1..v1 states load

## NIC v1 (2026-10-26, after a7063de469)

- first version

## PBD v2 (2026-10-29, after d44f6d0fe3)

- HlePbdState.disp_w, disp_h, disp_moded: the device's display and whether the video mode sized it, for the run that loads the state (the title doesn't set its mode again); v1 states: 0, the display from the first frame swapped as before
- upgraded: v1..v1 states load

## KERN v3 (2026-10-29, after 113a34e7e7)

- the kernel pool's first 64 KiB range sits just above the kernel (physical 0x50000), not 512 KiB under the top reserve (Burnout 2 lays out 0x2377000-0x3F00000 at fixed addresses); a state's boot puts it under the state's process object (v1, v2 states, and states saved since by a run that loaded one: where it was)
- upgraded: v1..v2 states load

## THRD v3 (2026-11-03, after 7a32b4d248)

- NcThread.boost, no_boost: NT's wait boost (a thread a signal woke runs at priority + the signal's increment, up to 15, a step less each quantum that ends) and KeSetDisableBoostThread's flag (v2 states: 0, no boost, boosts on)
- upgraded: v1..v2 states load

## FILE v4 (2026-11-03, after 8cb7c31c13)

- NcFile.host, old_path: kept by their place in the hdd folder (Partition1/..., .overwrite/...), so a state loads from a copy of the folder elsewhere or on another system (v1..v3 states: the absolute path of the folder they were made in, taken from its PartitionN or .overwrite on)
- upgraded: v1..v3 states load

## THRD v4 (2026-11-06, after 719a397617)

- a thread keeps up to 64 exception dispatches and unwinds in progress (seh_more holds those past the first 8): Unreal Engine 2 titles rethrow from each guarded function's catch block, XIII 9 deep at boot
- upgraded: v1..v3 states load

## THRD v5 (2026-11-09, after 457fae3b01)

- NcThread.saturation: KeSetBasePriorityThread's +-16 (+1, -1), for KeQueryBasePriorityThread, which returns it as +-16 as on NT; base priorities stay in 1..15 (v4 states: 0, not saturated)
- upgraded: v1..v4 states load

## THRD v6 (2026-11-10, after f535a59a7e)

- a thread's wait may be a frame latency hold (NcWait.hold, flip_seq): it ends without a status in EAX
- upgraded: v1..v5 states load

## NV2A v2 (2026-11-12, after c4dd93e5da)

- PTIMER's time base (NcNv2aState.pt_set, pt_ticks, pt_ns): the time counts the core clock times 32 * DENOMINATOR / NUMERATOR from where the guest last set or rescaled it (v1: it was the guest's ns, and goes on from there at the console's scale)
- upgraded: v1..v1 states load

## NV2A v3 (2026-11-15, after 330a723943)

- NcNv2aState.av_mode, av_title: the AV mode and the title's own shape (D3DPRESENTFLAG_WIDESCREEN from its presentation parameters), for aspect=auto after a load (v1..v2 states: 0, the shape looked for in the title's memory)
- upgraded: v1..v2 states load

## MM v3 (2026-11-15, after 16a6838a82)

- RoRun list and NcMmState.nro: the pages a title made read-only (PAGE_READONLY / PAGE_EXECUTE_READ), a store to which faults to the title (v2 states: none, every page writable)
- upgraded: v1..v2 states load

## XID v1 (2026-12-07, after 525ac02cfe)

- first version: per port, the Steel Battalion controller's switches, gear lever, radio dial and lights (states from before it load with the controller as it is)

## THRD v7 (2026-12-07, after 79104c1ed8)

- NcThread.wait_irql: the IRQL a thread waited at when it waited at DISPATCH_LEVEL or above (NT's WaitIrql); the KPCR's drops to PASSIVE meanwhile so the idle loop runs DPCs (v6 states: 0, the IRQL stays on the CPU as before)
- upgraded: v1..v6 states load

## ARC v1 (2026-12-08, after 79104c1ed8)

- first version: a Chihiro's media board, JVS I/O board, card reader and the base board's two controllers (an Xbox run's: one byte, none of them)

## HNDL v1 (2026-12-13, after ac8d6a6856)

- first version: the handle table past KERN's 16384 slots, which grows as it fills (Battlestar Galactica leaks an event per rumble, #717); written only when a slot of it is taken, so other states are as before and load in older cores (states from before it: none past KERN's slots)

## ARC v2 (2026-12-24, after 41de894322)

- NcIcCardState: Gundam Battle Operating Simulator's contactless card reader, and the card in its slot (v1 states: the reader as it is)
- upgraded: v1..v1 states load

## KERN v4 (2026-12-26, after ebdc74a548)

- NcKState.audio_flags: the console's audio setting as the title saw it (ESPN NBA 2K5 reads it at every sound; made in stereo and loaded in 5.1, it crashed) (v1..v3 states: the run's own)
- upgraded: v1..v3 states load

## KERN v5 (2026-12-26, after c8913af609)

- NcKState.guest_tsc: RDTSC's count itself; the counter ticks of the host that saved it before (guest_cycles), which another computer read at its own speed (v1..v4 states: this host's ticks, as before)
- upgraded: v1..v4 states load

## PORT v1 (2026-12-26, after a8803e60f1)

- first version: the I/O completion ports, their packets nobody has taken yet, the files they're for and the threads that wait on one (The Thing never heard of a read's end again after a load, #922); written only when there is a port, so other states are as before and load in older cores (states from before it: the ports made again from their handles, empty, each for the file open next to it)

## PBD v3 (2026-12-27, after 47e5906387)

- HlePbState.disp_mode, blank: the video mode's frame buffer pitch, format, rate and width, and the display blanked by the title (v1, v2 states: not known, 0; the mode known again at the title's next AvSetDisplayMode)
- upgraded: v1..v2 states load
