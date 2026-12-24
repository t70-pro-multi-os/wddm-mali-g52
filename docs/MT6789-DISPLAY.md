# MT6789 display: scan-out modes, rotation and colour

How `maliwddm` puts dxgkrnl's flips on the T70 Pro's internal panel
(`drivers/maliwddm/scanout_mt6789.c`, `iommu_mt6789.c`, `color_mt6789.c`,
with the arithmetic in `mtscan_calc.h`, `mtiova_calc.h` and
`mtcolor_calc.h`), what it needs from GPU0 in ACPI and from the multimedia
IOMMU's owner, and where each fact comes from.

## Sources

| Tag | What |
|---|---|
| DRM | MediaTek's 6.12 kernel modules (`kernel_device_modules`), in the kernel's `drivers/gpu/drm/mediatek/mediatek_v2/`: `platform/mtk_drm_6789.c` and `.h` (the MT6789 data, routing registers), `mtk_disp_ovl.c`, `mtk_disp_rdma.c`, `mtk_dsi.c`, `mtk_drm_crtc.c`, `mtk_disp_ccorr.c`, `mtk_disp_gamma.c`, `mtk_disp_dither.c`, `mtk_disp_color.c`, `mtk_disp_aal.c`, `mtk_disp_postmask.c`, `mtk_disp_inlinerotate.c` |
| CLK | the same kernel's `drivers/clk/mediatek/clk-mt6789-mmsys.c` (MMSYS clock gates) |
| IOMMU | the same kernel's `drivers/iommu/mtk_iommu.c` (`mt6789_data`, `mt6789_multi_dom`, `mtk_iommu_tlb_flush_range_sync`) and the kernel's `drivers/memory/mtk-smi.c` (`SMI_LARB_NONSEC_CON`, `mtk_smi_larb_mt6789`); the DT's `iommu@14016000`, `smi_larb0`, `smi_larb1` and `dt-bindings/memory/mt6789-larb-port.h` |
| DT | the T70 Pro's stock device tree (`dispsys_config@14000000`, `disp_*@1400x000`, `dsi@14013000`, `mdp@1f000000`) |
| LK | the stock LK image's display code: its path table, connect and per-block config routines |
| MU | Mu-Silicium's `MtkDisplayCore.c` (`ReadLkAccessState`), which accepts the firmware's display only on LK's routes 0 and 1 |
| WDK | `d3dkmddi.h`, `d3dukmdt.h`, `d3dkmdt.h` (10.0.26100) |

## What the firmware leaves

- The route is LK's scenario 0, the stock DRM's main path:
  OVL0_2L → OVL0 → RDMA0 (direct link) → COLOR0 → CCORR0 → AAL0 → GAMMA0 →
  POSTMASK0 → DITHER0 → DSI0 (LK path table; DRM `mtk_drm_6789.c` main
  path). MMSYS `0xF0C` = 1 (RDMA0 to COLOR0), `0xF20` bit 0 (DITHER0 to
  DSI0), `0xF30` = 1 (DSI0 from DITHER0). With RDMA0 straight into DSI0
  (scenario 1) `0xF0C` and `0xF30` are 0. MU checks the same.
- DSI0 runs in video mode, 4 lanes. The panel is 2240 x 1400 with 1670
  lines a frame (VSA + VBP 40, VFP about 230). With the DRM's line model (a
  low-power gap every line, PHY timings as LK programs them) a line is
  9.975 µs and a frame 16.659 ms: 60.028 Hz. The driver measures it rather
  than trust this.
- OVL0 and OVL0_2L, RDMA0, DSI0 and the colour blocks all have
  `need_bypass_shadow` on the MT6789 (DRM `mtk_drm_6789.c`; OVL_EN bit 22
  is that bypass, `mtk_disp_ovl.c`). A register takes effect as it is
  written; nothing is latched at the start of a frame. The stock driver
  avoids tearing only by timing: its GCE packet waits for `disp_dsi0_eof`
  before writing (`mtk_drm_crtc.c`, `mtk_crtc_wait_frame_done`).
- One OVL layer reads the GOP framebuffer (`0x7E000000`, pitch 8960). The
  driver finds it by address: the first enabled layer of OVL0 (0 to 3),
  then OVL0_2L (0 and 1), whose `L_ADDR` (`0xF40 + 0x20 n`) is the
  framebuffer's. On the T70 it is OVL0 layer 1 (`0x14005F60`).
- OVL addresses are 32 bits on the MT6789 (`is_support_34bits` false; the
  display IOMMU is left in bypass by the firmware), so whatever OVL reads
  must be below 4 GB.
- OVL's `FLOW_CTRL_DBG` (`0x240`) bits 9:0 are its state: 0x1 idle, 0x2
  waiting for the start of frame, 0x20 fetching (DRM `ovl_printf_status`).
  `ADDCON_DBG` (`0x244`) bits 28:16 are the row it produces. RDMA0's FIFO
  holds about six lines, so OVL runs that far ahead of DSI0 and finishes a
  frame about 70 µs before DSI0's end of frame. `DxgkDdiGetScanLine` is
  answered from the two (`MwScanLine`).

## Mode 0: copy

Every flip is copied by the CPU into the GOP framebuffer the panel shows
(`command.c`, `ShowPrimary`), turned if the path is rotated: at the next
vsync, or at once while dxgkrnl has the vsync off. No display register is
written. This is the fallback whenever a check below fails or `ScanOut` is
0. The T70 trial uses this path by default to keep the layer address fixed
while testing full-panel flicker. Explicit settings are preserved. The GPU
still renders. CPU copy bandwidth increases and the copy can tear while OVL
reads the framebuffer.

When Windows stops VSync notifications, the driver cancels its periodic
timer and checks for a flip already submitted for that tick. The copy
thread rechecks for a newer flip after releasing its busy flag. A late flip
can then finish without a new timer or another desktop update.
See [DxgkDdiControlInterrupt](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkddi_controlinterrupt).

A primary can be the destination of a blit or fill before Windows selects
it for the panel. The MT6789 copy worker keeps updates to hidden and
unselected primaries in their allocations. For a visible, resident primary
in panel orientation it updates the backing pixels and copies each dirty span
to the GOP framebuffer. Revealing the source can then replay that update.
This preserves WDDM black output while the source is hidden.

Build 99 maintains the cache lines intersecting each clipped present
rectangle. Both partial boundary lines are included. Each operation ends
with one DSB for all rows. For a full-width span the existing contiguous
helper suffices. The fixed-address flip path uses one copy for a tightly
packed image with equal pitches, and row copies for padded or cropped
images. The monitor power mapping and scan-out settings are unchanged.

The linked ARM64 test `dirty_spans` updates an 8 by 4 rectangle crossing
a 64-byte boundary on a 1024 by 16 surface. It checks the source and
destination line addresses as well as the pixels. This case took 1,536
cache operations in build 98 and takes 24 in build 99. These are
instruction counts for this rectangle. They do not measure frame rate.

- [Present destination](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/ns-d3dkmddi-_dxgkarg_present)
- [Selected surface](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/ns-d3dkmddi-_dxgkarg_setvidpnsourceaddress)
- [Visibility during display ownership transitions](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/plug-and-play--pnp--start-and-stop-cases)

## Mode 2a: the layer's address switched in the blank

### The buffers

dxgkrnl's primaries are system-memory allocations of the one aperture
segment: their pages are not contiguous, they may be cached for the CPU,
and the UMD writes them on the CPU. OVL needs one contiguous run below
4 GB, not written while it reads. So the driver owns two or three back
buffers of its own (`MmAllocateContiguousMemorySpecifyCache`, below 4 GB,
write-combined like the framebuffer, the framebuffer's size and pitch).
The copy thread copies each flip into one of them, turned for a rotated
path, and the layer's address is switched to it in the vertical blank.

- A back buffer OVL reads (Shown) or is about to read (Pending) is never
  written; the copy waits for a free one.
- The GOP framebuffer is never a back buffer: it is where OVL goes back to
  (a blt to the primary, fallback, D3, stop, bugcheck). A blt, a fallback
  and D3 copy the newest frame there first, the one waiting for the blank or
  else the one on the screen.
- A present that is a blt or a fill to the primary on the screen (GDI's,
  while DWM does not draw) is drawn there by the CPU (`DoPresent`,
  `command.c`). The next flip goes to a back buffer again.
- A copy of a flip older than the one waiting or on the screen is dropped
  when it finishes.
- The GPU is not coherent with the CPU's caches (GPU0's `_CCA` is 0), and
  the driver's own view of a primary is a cached one. So a primary's lines
  leave the caches before the copy reads it (`ReadView`), unless only the
  CPU writes it (`MW_ALLOC_CPU`); else the copy takes 64-byte blocks of an
  older frame, as was seen on the RK3588.
- A primary that OVL can read as it is is scanned in place, with no copy:
  the framebuffer's size, pitch and format, not cached for the CPU, path
  not rotated, and either reached through the display IOMMU
  ([Zero-copy scan-out](#zero-copy-scan-out)) or, with the IOMMU's ports
  bypassed as the firmware leaves them, one contiguous run below 4 GB
  (`MtsDirectWhy`), which VidMm rarely gives. When such a primary loses its
  pages (`UNMAP_APERTURE_SEGMENT`, destroy), OVL goes back to the
  framebuffer with its picture first, under `MmuLock`, before the pages go.
- The vsync reports the flip whose pixels OVL reads (`ShownAddr`), as
  mode 0 does.


### When the address is written

While dxgkrnl wants the vsync, the emulated one (the high-resolution timer,
`VsyncTimer` 1) is aimed at the panel's own blank instead of running at the
mode's nominal period.

1. The phase. Each tick reads `FLOW_CTRL_DBG` and `ADDCON_DBG` between two
   reads of the interrupt time. While OVL fetches, the row and the line
   period place that frame's row 0 in time (`MtsPhaseSample`). Rows within
   16 of either edge are not used. The period is the time from a first row
   0 to the latest agreeing one over the frames between them, so a sample's
   error (a line, the row being whole) is divided by every frame since; it
   is measured again from the latest row 0 every 4096 frames, and the
   longer measure is kept. After eight samples that agree within four
   lines it is locked. Three that disagree in a row start it again. After a
   gap of more than 240 frames (the vsync was off) the lock stays if the
   first sample finds row 0 where the period puts it and the frames between
   can be counted: the period's error, a line at each end of the frames it
   was measured over, adds up to less than half a frame. Otherwise the
   period is kept and only the phase learned again.
2. While learning, each tick comes an eighth of a frame later than the
   period, so the ticks walk through the frame and land in the picture
   (after 90 such ticks, the mode's period). A flip does not wait until one
   of them happens to land in a blank (5).
3. Locked, each tick is aimed 12 rows into the blank, and every eighth
   frame gets one more tick before it, at the middle of the picture, that
   only samples the phase again (`MwScanAim`, `MwScanSample`, `MtsAim`):
   half a picture to spare for a late timer or a phase that moved. A tick
   set less than 600 µs ahead goes to the next frame.
4. At a tick the frame waiting is latched (`MtsLatch`) only if OVL is
   waiting for the start of frame and, with the phase locked and sampled
   in the last two seconds, the next start of frame is more than VSA + VBP
   + 16 rows away. OVL idle (the panel stopped) is always safe. A tick that
   lands up to 400 µs before the blank waits for it. The write
   and its checks run under the interrupt's lock; OVL is read again after
   the write, and a write that OVL may have caught after its start of
   frame is counted (`LateLatch`).
5. No tick is aimed at the blank while the phase is learned, and none comes
   at all while dxgkrnl has the vsync off, as it has on an idle desktop
   ([Saving Energy with VSync Control](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/saving-energy-with-vsync-control)).
   A flip is shown all the same: it wakes the copy thread, which waits for
   the blank itself and makes the switch under the same checks (`Untimed`,
   `LatchUntimed`). The thread sleeps until a millisecond before a blank it
   can predict and polls OVL otherwise. If none comes within 40 ms, the
   switch is made without. The next vsync reports the flip.

### Checks

At the start all of this must hold, or mode 0 stays (the reason is in the
record, `SCAN_CHECK` and `SCAN_MODE`):

- OVL among GPU0's ranges, a layer on that reads the framebuffer, the
  framebuffer below 4 GB. A block whose clock MMSYS gates (`CG_CON0`) is
  taken as missing: a read of it would stop the bus;
- OVL on with its shadow bypassed, the layer not flipped, its pitch, size,
  offset and OVL's ROI the framebuffer's;
- RDMA0 on and in direct link (when listed), DSI0 in video mode;
- OVL seen fetching and waiting within 50 ms, with a plausible row;
- two back buffers at least, the copy thread running.

The first access to these blocks is recorded as begun (`SCAN_MODE`), so a
start that hangs in one of them is found by
[the start guard](MT6789-RECORD.md#the-start-guard).

While running, every eighth vsync, any of these goes back to mode 0 from
the copy thread: the layer's address not what was written (twice in a
row), OVL or the layer no longer as found, OVL underflowing at eight looks
in a row, a flip waiting 2 s for a blank, or the escape asking for it.

The same look counts the underruns of RDMA0 (`INT_STATUS` bits 3 and 4) and
DSI0 (`INTSTA` bit 12) beside OVL's and clears them; they are only recorded
(`SCAN_FLIP` 2, as they double and at the stop). The stock driver has these
interrupts enabled and this one has not. No source says that the bits are
set all the same, so a count of 0 proves nothing.

### Power, stop, bugcheck

- Start: the framebuffer is cleared, and the source is invisible until
  dxgkrnl has the first frame and makes it visible
  ([Plug and Play (PnP) in WDDM 1.2 and later](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/plug-and-play--pnp--start-and-stop-cases),
  "PnP start operation").
- Invisible is black: the framebuffer cleared, OVL there. A flip meanwhile
  is done without being shown, and the newest one goes on the screen when
  the source is visible again, whether or not the vsync is on.
- Leaving D0: OVL to the framebuffer with the picture, FRAME_DONE off, no
  register touched until D0.
- D0 again: the display is asked for again, as
  [DxgkDdiSetPowerState](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/dispmprt/nc-dispmprt-dxgkddi_set_power_state)
  has it, since after a hibernation the firmware and the loader had it
  (`AcquirePostDisplayD0` in GPU0's trace). The screen starts black and
  invisible, as at the start. No register is touched unless every block has
  its clock. The framebuffer must be where it was and the layer read it as
  found, or mode 0. The phase is learned again; FRAME_DONE is enabled again
  if it was.
- Stop: the framebuffer cleared for the next owner ("PnP stop operation",
  the same page), OVL there, the interrupt off, the colour blocks as found,
  the back buffers freed after 40 ms. The colour blocks also when the stop
  comes out of D3, if they have their clocks.
- Bugcheck (`SystemDisplayEnable`): the GPU's chain stopped and its
  interrupts masked, then OVL to the framebuffer at once, without any lock.
  What a dark panel gets is in
  [MT6789-PANEL.md](MT6789-PANEL.md#the-bugcheck-screen).

## Mode 2b: DSI0's frame done

The stock DRM's vblank on the MT6789 is DSI0's `FRAME_DONE` (`INTSTA` bit
4, `mtk_dsi.c`, which calls `mtk_crtc_vblank_irq` for it in video mode). It
comes at the end of the last active line, as the front porch starts, when
OVL has read the whole frame and about 2.3 ms of blank remain.

- Only when GPU0 lists GSIV 333 and DSI0's range, and `ScanOut` is 1.
  Otherwise 2a, with `SCAN_MODE` giving the reason.
- At the start, before the interrupt is connected, DSI0 `INTEN` is set to
  0 and `FRAME_DONE` cleared, then `INTEN` = `FRAME_DONE` only. Nothing
  else this driver does not acknowledge stays enabled: the line is level
  triggered.
- `INTSTA` bits are cleared by writing 0 to them (`writel(~status)` in the
  DRM ISR). The ISR writes `~FRAME_DONE`, which clears that bit and leaves
  every other bit as it is, for anyone who polls them; the look for
  underruns clears bit 12 the same way. Any other enabled source found set
  is disabled.
- On `FRAME_DONE` the ISR latches the waiting frame (OVL is waiting, so it
  is in the blank) and reports the vsync to dxgkrnl itself; the emulated
  vsync stays quiet.
- Probation: 2b starts after three `FRAME_DONE`s within 30 ticks; none and
  the interrupt goes off again (2a). If they stop for 30 ticks while OVL
  runs and the source is visible, back to 2a.
- While dxgkrnl wants no vsync and nothing waits, `FRAME_DONE` is masked
  (an idle desktop takes no interrupt a frame), and unmasked by the next
  tick or flip.

The panel's own code (brightness, panel power, the bridge) must not enable
or clear `FRAME_DONE`; it may poll other `INTSTA` bits and clear them by
writing 0 to just those bits. Nothing may gate MMSYS clocks or the DIS
power domain while this driver scans out without calling
`MwScanPower(A, FALSE)` first.

## Zero-copy scan-out

Without it, a flip that changes the whole screen costs the copy thread a
12.5 MB copy, and at 60 Hz that copy cannot keep up. The stock stack copies
nothing: its OVL reads each gralloc buffer in place through the display
IOMMU. This driver does the same once the IOMMU's owner leases it
(`iommu_mt6789.c`, `mtiova_calc.h`). Until then the copy stays, as it is
today, and it remains the fallback for everything the IOMMU path refuses.

### Why the IOMMU, not contiguous memory

There were two ways to let OVL read a primary where it lies.

(a) **A physically contiguous segment below 4 GB for primaries.** Its
memory would come from a firmware carve-out described to Windows, or from
one contiguous allocation at the start. Rejected, because:

- **New paging operations.** A memory segment is filled and emptied by
  `DXGK_OPERATION_TRANSFER`, `FILL` and `DISCARD_CONTENT`. This driver
  supports none of them (`memory.c`, `wddm2x.c`).
- **Paging and rendering would overlap.** Paging work here runs on the CPU
  when the paging buffer is built, while render submissions run later and
  asynchronously. VidMm assumes paging runs in queue order with the GPU's
  work. Adding a segment would mean putting every paging operation, and
  the aperture unmaps around it, into submission order: a change to the
  GPU queue and memory core that touches all GPU work, which only the
  tablet could prove.
- **Fixed limits.**
  - The segment is a fixed reservation (about 50 MB for four primaries).
    The fifth primary would be copied again.
  - An eviction reads write-combined memory with the CPU at about 100 to
    200 MB/s: 60 to 125 ms per primary.
  - Every placement change remaps the GPU's addresses.
- **`AccessedPhysically` does not help.** It gives contiguous pages only
  in a memory segment, never in system memory (WDK documentation of
  `DXGK_ALLOCATIONINFOFLAGS`).

(b) **OVL reads through the display IOMMU.** Chosen, because:

- It needs no new segment, no change to VidMm's paging, and no reserved
  memory.
- Every primary of the framebuffer's shape qualifies, wherever its pages
  are.
- It is what the stock DRM does on this SoC.
- It is how this driver already scans out on the RK3576 (`scanout.c`: a
  fixed range of IO addresses per primary, filled from the same page list
  at `MAP_APERTURE_SEGMENT`, the firmware framebuffer entered at its own
  address). That design has run on a board.
- The risk sits in one place, the lease, and every failure falls back to
  the copy.

The IOMMU, its SMI larbs and GCE belong to the multimedia driver. So this
driver writes no IOMMU or larb register itself; it asks for what it needs
through a lease ([The IOMMU lease](#the-iommu-lease)). Neither the firmware
nor ACPI needs to change.

### What it costs

One frame is 2240 x 1400 XRGB with a pitch of 8960: 12,544,000 bytes, 3063
pages.

| Per frame | Copy (2a today) | Through the IOMMU |
|---|---|---|
| CPU | reads 12.5 MB of write-combined primary and writes 12.5 MB of write-combined back buffer | one 32-bit register write in the blank, under the interrupt's lock |
| CPU time | at the 160 to 185 MB/s this copy ran at on the RK3576, 68 to 78 ms: about 13 to 15 full-screen frames a second at most | about a microsecond |
| DRAM traffic | 37.6 MB (2.26 GB/s at 60 Hz) | 12.5 MB of OVL reads plus at most about 12 KB of page-table reads (0.75 GB/s at 60 Hz), the same as the stock driver |
| Memory | three back buffers, 37.6 MB | the same back buffers, mapped once; the IO window is address space, not memory; its page tables are the owner's (v7s, 1 KiB per MiB: 128 KiB for 128 MiB) |

Writing a primary's 3063 entries and invalidating that range happens once
per mapping (`MAP_APERTURE_SEGMENT`), never per flip. The MT6789's own copy
time is `T_FlipCopyUsAvg` and `T_FlipCopyUsMax` ([PERF.md](PERF.md));
`T_FlipsScanned` and `SCAN_STOP` count the flips read in place.

### How the driver uses it

1. **Start** (2a or 2b chosen, before anything is published; or later,
   when mtkvcu arrives: [Arrival and departure](#arrival-and-departure)):
   - The lease is acquired. Its window is cut into slots of the
     framebuffer's size rounded to 64 KiB (12 MiB each, ten in 128 MiB).
   - Each back buffer gets a slot, entered and invalidated.
   - In a blank, with OVL on the framebuffer and nothing waiting, OVL's
     ports go to translation. The framebuffer is entered at its own
     address, so the picture does not change. From then on the back
     buffers are named by their slots' addresses.
2. **Map** (`MAP_APERTURE_SEGMENT`, `MmuLock` held): a primary qualifies if
   it has the framebuffer's size, pitch and format and is not cached. It
   gets a free slot; its pages are entered and the range invalidated.
   Only then is the slot ready, and only its own primary's flips may use
   its address.
3. **Flip**: under the interrupt's lock the address must still be readable
   (`MtiReadable`). It is then queued and written in the blank, as in 2a.
   Otherwise the flip is copied.
4. **Unmap**, in this order:
   1. The primary's waiting frame is dropped, and its slot is closed to new
      frames.
   2. If OVL shows the primary, its picture goes into the framebuffer and
      OVL is moved there in a blank.
   3. The entries come out only once OVL neither shows nor waits for the
      slot, and 40 ms have passed since it last left the screen. A write
      late in the blank means OVL may finish one more frame from the old
      address.
   4. The range is invalidated, and only then is the slot free again.
5. **Fault** (the lease's count, checked every eighth vsync):
   - Nothing but the framebuffer is readable from then on, and no slot is
     handed out.
   - The copy thread falls back to mode 0, putting OVL on the framebuffer
     with the picture.
   - The ports go back to bypass in a blank.
6. **D3 and D0**: OVL goes to the framebuffer before D3, as now. In D0 the
   ports' setting is asked for again; the owner restores the IOMMU at the
   power-on itself.
7. **Stop**, or the owner going: OVL goes to the framebuffer, the ports
   to bypass in a blank, every entry comes out, and the lease is given
   back.
8. **Bugcheck**: OVL goes to the framebuffer at once, with no call to the
   lease. The framebuffer's entry is there in either port state.

The invariants of 2a hold:

- **Nothing OVL reads is written.** A primary's pixels are released to the
  renderer only when its flip is reported done. That happens at the write
  that moves OVL off it, as with the contiguous primaries before.
- **The GOP framebuffer is never a slot.** The window may not overlap it
  (`MtiInit`), and its entry is never pointed anywhere else.
- **Registers change only in the blank.** That covers both layer addresses
  and the ports.

The CPU copy remains, automatically, for:

- no lease, `ScanIommu` 0, a window too small, a back buffer that could
  not be entered, or ports that would not switch;
- a primary of another size, pitch or format, a cached one, or a rotated
  path (`MwFlipDegrees`);
- no free slot, or entries that failed;
- an address not readable at the flip (after a fault, or a primary mapped
  before the switch);
- every fallback 2a already has.

`SCAN_IOMMU` (0xAF) records each of these.

### The IOMMU lease

mtkvcu (VCU0) owns the multimedia IOMMU (`iommu@14016000`), the SMI larbs
and GCE, and publishes a lease for them in
`drivers/common/MtkMmIommuInterface.h`, in the style of
`drivers/common/MfgPowerInterface.h`. This section is what the display
needs from that lease. `MTD_IOMMU` in `drivers/maliwddm/mtdisp.h` is the
consumer's side of it, and `Bind` in `iommu_mt6789.c` binds it at the
scan-out's start.

**Facts the lease rests on:**

- **The IOMMU** (kernel `mtk_iommu.c`, `mt6789_data`):
  - ARMv7 short-descriptor page tables with 4-byte entries (`ARM_V7S`, no
    permission bits), one table shared by the domains.
  - The display's domain covers IO addresses 0 to 4 GiB
    (`mt6789_multi_dom`).
  - Range invalidation as `mtk_iommu_tlb_flush_range_sync`
    (`REG_MMU_INVLD_START_A` 0x024 and on).
  - Interrupt: GIC SPI 303, level high (GSIV 335).
- **The larbs** (`smi_larb0` at 0x14003000, `smi_larb1` at 0x14004000, both
  in the DISP power domain): a port translates when bit 0 (`F_MMU_EN`) of
  its `SMI_LARB_NONSEC_CON` (0x380 + 4 x port) is set (kernel
  `mtk-smi.c`). The firmware leaves OVL's ports bypassed.
- **OVL's ports** (`mt6789-larb-port.h`):

  | OVL | Port | Larb | Register |
  |---|---|---|---|
  | OVL0 | `OVL_RDMA0` | larb0 port 2 | `0x14003388` |
  | OVL0 | `OVL_HDR` | larb0 port 1 | `0x14003384` |
  | OVL0_2L | `OVL_2L_RDMA0` | larb1 port 1 | `0x14004384` |
  | OVL0_2L | `OVL_2L_HDR` | larb1 port 0 | `0x14004380` |

  OVL issues 32-bit addresses (`is_support_34bits` false).

**Discovery.** As `mt6789_host.c` finds the MFG power lease:

- `IoGetDeviceInterfaces` for `GUID_DEVINTERFACE_MTK_MM_IOMMU`: exactly
  one path, which ends in the reference string `iommu`;
- `IoGetDeviceObjectPointer` on it, a kernel-mode open that the reference
  string sends to the lease rather than to the codec service;
- `IRP_MN_QUERY_INTERFACE` for `GUID_MTK_MM_IOMMU_DISPLAY_INTERFACE_V1`,
  version 1, at the top of mtkvcu's stack;
- an `INTERFACE` header (`InterfaceReference`, `InterfaceDereference`)
  followed by the calls below, all of them present;
- `Acquire`.

The file object and the interface's reference are held for as long as the
lease is; while they are, mtkvcu refuses to stop. At the scan-out's stop,
and on the way back from any step that failed, the display gives back what
it took in the owner's order: `Release`, `InterfaceDereference`, the file
object. `MtiBind` in `mtiova_calc.h` is that sequence, with the kernel
calls passed in, so the host test fails each step.

The lease is looked for at the adapter's start. If mtkvcu has not started
by then, or does not own the IOMMU because the firmware left a table in
use (`STATUS_DEVICE_NOT_READY`), the display copies as before until a
lease is bound; `SCAN_IOMMU` 1 records the step and the status.

#### Arrival and departure

GPU0 and VCU0 both depend on SPM0 alone, so either may start first, and
mtkvcu may be stopped, disabled or updated while the display runs.

- **Watching.** Once the scan-out is published, the display registers for
  `GUID_DEVINTERFACE_MTK_MM_IOMMU`'s arrivals
  (`IoRegisterPlugPlayNotification`, `EventCategoryDeviceInterfaceChange`).
  If the start found no interface and one is there once the registration
  is in place, that counts as an arrival.
- **Arrival.** The callback opens nothing; it queues a work item. The work
  item, at `PASSIVE_LEVEL` under `IoLock`, binds as the start does
  (`MtiBind`, the window, the back buffers' slots) and moves the scan-out
  from the copy to the IOMMU at the next flip boundary:
  1. The gate shuts (`MTI_SPACE.Moving`): `MtiReadable` refuses all but
     the framebuffer, so every flip goes to the copy thread, which waits
     on `CopyLock` until the change is done.
  2. A frame already waiting is let latch (up to 80 ms).
  3. The picture on the screen goes into the framebuffer and OVL there in
     a blank, as at a fallback.
  4. The ports go to translation in a blank. The framebuffer is entered at
     its own address, so this is one register write per port and the
     picture does not change.
  5. Primaries mapped before get slots and are entered; then the gate
     opens and their flips are read in place again.

  An arrival in D3 waits for D0. One while the display copies on purpose
  (`ScanIommu` 0, after a fault or a fallback) binds nothing.
- **Departure.** Once bound, the display registers for the owner's own
  removal (`EventCategoryTargetDeviceChange` on the lease's file object).
  At `GUID_TARGET_DEVICE_QUERY_REMOVE`, or at
  `GUID_TARGET_DEVICE_REMOVE_COMPLETE` after a surprise removal, it hands
  the lease back before the callback returns: the gate shuts, a waiting
  frame latches, the picture goes to the framebuffer, the ports to bypass
  in a blank, every slot's entries come out, the primaries' slot addresses
  are cleared, then `Release`, `InterfaceDereference` and the file object.
  The owner can then go; the display copies, or reads contiguous
  primaries in place, from then on. A query-remove that comes during a
  change, before this registration, is refused by mtkvcu as any is while
  the interface is referenced.
- **Cancelled.** `GUID_TARGET_DEVICE_REMOVE_CANCELLED` ends that
  registration and binds again, as an arrival. So does a removal that
  completes with another owner's interface already there; otherwise the
  next arrival binds. An arrival during the last owner's removal waits for
  it.
- **Stop.** Both registrations end (`IoUnregisterPlugPlayNotificationEx`,
  after which no callback runs), and the stop waits for a callback or work
  item under way before the lease is given back.

**Locks**, in the order taken: `IoLock` (a mutex, `PASSIVE_LEVEL`: binds,
hand-backs, power changes, the stop), `CopyLock`, `MmuLock`, the
interrupt's lock. The lease, `IoBound` and the window as a whole change
only with the first three held. `MtdIoCheck` (`DISPATCH_LEVEL`, every eighth vsync)
reads the lease under a run-down reference the hand-back waits for. The
lease's state (`MTI_LIFE` in `mtiova_calc.h`: off, waiting, queued,
deferred to D0, bound) decides what each event does; the host test drives
it.

**The calls**, in the order the display uses them:

1. **`Acquire(FbPa, FbBytes) -> Token, WindowBase, WindowSize`**,
   `PASSIVE_LEVEL`.
   - Reserves a window of IO addresses for this lease alone, in the
     display's domain:
     - below 4 GiB and 64 KiB aligned;
     - not overlapping `[FbPa, FbPa + FbBytes)`;
     - large enough for the back buffers and two primaries (60 MiB for
       this panel; the driver refuses less); 128 MiB, ten slots, asked
       for.
   - Enters the GOP framebuffer at IO address == physical address and
     invalidates it before returning.
   - Allocates the window's page tables in advance, so that `Map` never
     allocates.
   - Leaves the ports as they are.
2. **`Map(Token, Iova, Pfn[], Pages)`**, at `APC_LEVEL` or below (the
   display holds `MmuLock`, a fast mutex). It may take the owner's own
   mutex, but it does not wait on hardware.
   - Writes entries for 4 KiB pages inside the window only, and makes them
     visible to the table walker (cleans its cache lines).
   - All or nothing: on failure no entry from this call stays in.
   - Does not invalidate.
3. **`Unmap(Token, Iova, Pages)`**, same IRQL. Removes entries inside the
   window and never fails.
4. **`Invalidate(Token, Iova, Bytes)`**, same IRQL.
   - Invalidates that range of the IOMMU's TLB and returns once the
     invalidation is complete. After that the larbs translate only through
     the current entries.
   - With DISP powered off it returns success, and the owner invalidates
     everything at the next power-on, before any larb traffic.
5. **`Ports(Token, Ovl, Translate)`**: sets or clears `F_MMU_EN` on that
   OVL's two ports.
   - Callable at any IRQL up to the display's interrupt. The display calls
     it under `DxgkCbSynchronizeExecution`, in the blank.
   - Register writes only: no waits, no lock that is unsafe there.
   - Idempotent. The owner updates its saved state with it.
   - With DISP off it only records the setting, and applies it at the next
     power-on.
6. **`Faults(Token, &LastIova) -> Count`**, at `DISPATCH_LEVEL` or below.
   - Returns translation faults on the leased ports since `Acquire`, and
     the last faulting IO address.
   - The owner's ISR (SPI 303) records and clears them. It must not reset
     the IOMMU or switch the ports for them: the display falls back by
     itself.
7. **`Release(Token)`**, `PASSIVE_LEVEL`, in this order:
   1. If the ports still translate, puts them back to bypass at their next
      idle moment, before anything below.
   2. Removes the window's entries and the framebuffer's, and invalidates.
   3. Gives the window's tables back to the owner's pool.

   The display then calls `InterfaceDereference` and closes the file
   object.

**Power.**

- The owner restores the IOMMU (table base, enable, invalidation) and the
  leased ports' setting at every DISP power-on, before OVL fetches.
- It never removes the lease's entries while the lease is held.
- The display moves OVL to the framebuffer before it leaves D0
  (`MwScanPower`), and in D0 asks for the ports' setting again.

**Other users.** Nothing else maps into the window, changes the leased
ports, or moves the framebuffer's entry.

### The copies that remain, and the GPU

With the IOMMU path these copies remain:

- a primary of the rotated size;
- a present with the Rotate flag;
- anything the IOMMU path refuses;
- mode 0.

DWM renders pre-rotated primaries of the panel's size at every rotation,
so the first two are rare.

Moving those copies to the Mali was looked at and not done:

- **From the KMD.** Valhall has no copy engine. A copy is a compute or
  fragment job, so the KMD would need:
  - its own shader binary and job descriptors;
  - GPU mappings of the back buffers;
  - a place on a job slot beside the desktop's work.

  `maliwddm` has no job builder. A bad job would fault or hang the GPU
  under DWM and reset it. That is worse than a slow frame.
- **From the UMD.** The UMD would need the back buffers as allocations it
  can render into, plus a new handshake for when OVL is done with each. It
  is a new interface between UMD and KMD for the rare copies that are left.
- **MDP.** MDP's memory-to-memory path (RDMA to WROT) is the hardware
  rotator. It belongs to the multimedia owner, like the IOMMU, and could
  later take 90 and 270 degrees through a lease of its own.

## Direct and independent flip

On the MT6789 `maliwddm` sets `DXGK_DRIVERCAPS.SupportDirectFlip` and
`FlipCaps.FlipIndependent` (setting `DirectFlip`, default 1). DWM may then
flip a full-screen application's swap chain buffer in place of its own
primary, and with independent flip the OS flips it without DWM composing
at all. Both come to the driver the same way: `SetVidPnSourceAddress` with
an allocation that is not DWM's.

### What OVL can scan out

OVL's layer on the MT6789 (stock `mtk_drm_6789.c`, `mtk_disp_ovl.c`)
reads, linear: RGB565 and BGR565, RGB888 and BGR888, the 32-bit RGBA
orders (RGBA, BGRA, ARGB, ABGR, and the X variants), UYVY and YUYV,
ABGR2101010, ABGR16161616F and C8. It also decodes AFBC 1.2 with MTK's
32x8 tiles (`AFBC_V1_2_MTK_1`). It addresses 32 bits (no 34-bit
addressing on this SoC).

The driver uses one of these: linear 32-bit pixels in the framebuffer's
byte order, `D3DDDIFMT_A8R8G8B8` (21) or `D3DDDIFMT_X8R8G8B8` (22),
B8G8R8A8 in DXGI's terms. This is the layout the firmware set the layer up
for. Every other format would need the layer's format, byte-swap and pitch
fields rewritten with the address in the same blank, and a way back for
the next DWM frame. AFBC also needs Mesa to render AFBC 1.2 with 32x8
tiles, and the layer's decoder (`OVL_DATAPATH_CON`, the header and the
body) programmed. Neither is done.

A flip's allocation, then, is:

- **read in place** if it has the framebuffer's width, height and pitch,
  that format, is not cached by the CPU, and has an address OVL may read:
  a slot in the IOMMU's window through mtkvcu's lease, or one contiguous
  run below 4 GiB without it. This is the same test as for DWM's own
  primaries (`MtsShapeWhy`, "Zero-copy scan-out");
- **copied** into a back buffer if it has that format but not the rest
  (another size, a wider pitch, no slot free, cached). The copy clips or
  turns it as for DWM's primaries;
- **not shown** otherwise (`MtsFlipWhy`): another format, no rows, rows
  shorter than its width or past its end. The flip is reported done with
  the picture as it stands, counted (`FlipCopySkips`) and recorded
  (`SCAN_FLIP` 1). Mode 0's copy, which HDMI also uses, refuses the same
  allocations. `SupportDirectFlip` requires that the KMD never flips
  to an allocation it cannot show; this is how it doesn't. DWM is meant to
  ask first (below), so this is the KMD's last check, not the normal way
  back to composition.

An application's flip model buffers are not primaries: they are shared
resources the application renders into and DWM opens. The UMD marks the
ones DWM may flip to with `MW_ALLOC_SCANOUT` (`include/maliwddm_abi.h`),
and the display gives them a slot of the IOMMU window when they are
mapped, as it does for primaries (`MtsFlippable`; also when the lease
arrives later). The window has ten slots of 12 MiB. Three hold the back
buffers, which leaves seven for DWM's primaries (two or three) and an
application's swap chain. An allocation that finds no slot is copied, and
gets one when a slot is free at its next mapping.

When the buffer OVL shows loses its pages (`MwScanUnmap`: an application
leaves full screen, or its swap chain is resized), OVL goes to the
framebuffer with that buffer's picture copied there. A frame waiting
behind it is another primary's (DWM's next frame) or a back buffer's: it
stays and is shown at the next blank, instead of being reported done
unseen.

### What the UMD must check (`CheckDirectFlipSupport`)

DWM calls the UMD's `pfnCheckDirectFlipSupport` (D3D11.1 DDI,
`D3D11_1DDI_DEVICEFUNCS`) before it presents an application's swap chain
by direct flip, after every mode change, and when it makes its own swap
chain again. dwm.exe has to be given the D3D11.1 DDI for this; on the
D3D10.1 DDI it never asks, and never flips directly. `hResource1` is the
application's resource and `hResource2` DWM's. Set `*pSupported` TRUE
only if all of these hold:

- the application's resource is a shared one whose allocation has
  `MW_ALLOC_SCANOUT` (or a primary), and DWM's is a primary on the same
  `VidPnSourceId`;
- the same width and height, and the framebuffer's (the mode's) size;
- `DXGI_FORMAT_B8G8R8A8_UNORM` or `B8G8R8X8_UNORM`, or their `_SRGB`
  forms (the same bytes);
- one sample, not stereo, one array slice and one mip level;
- linear, with the pitch DWM's own primary has (the width times four,
  rounded up to 64 bytes: 8960 for 2240);
- not CPU-cached (`MW_ALLOC_CACHED` clear).

`D3D11_1DDI_CHECK_DIRECT_FLIP_IMMEDIATE` may be accepted with the rest:
the flip is a change of the layer's address and can be latched at the next
blank like any other.

The KMD can only check what the allocation's private data says. The
shim's primary and shared paths today write `D3DDDIFMT_A8R8G8B8` into
`MW_ALLOCATION_INFO.Format` whatever the resource's format is. For direct
flip they must write the format the resource really has (A8B8G8R8 is 32,
A2B10G10R10 31, A16B16G16R16F 113). Otherwise an RGBA application buffer
is shown with red and blue swapped instead of being refused. The pitch
written must be the real one too (`align(width * 4, 64)` for a linear
shared buffer, not `width * 4`). A buffer with `MW_ALLOC_SCANOUT` must not
be `MW_ALLOC_CACHED`: the display does not read CPU caches, so it would be
copied.

`maliwddm` sees the same `MW_ALLOCATION_INFO` (width, height, pitch,
format, `MW_ALLOC_PRIMARY`, `MW_ALLOC_CACHED`). A UMD check that follows
the list above never meets a flip the KMD refuses. If the two ever
disagree, the KMD's check wins and `SCAN_FLIP` 1 shows the allocation.

### AFBC primaries (not done)

OVL on the MT6789 decodes AFBC 1.2 (stock 6.12 `mtk_disp_ovl.c`,
`compr_l_config_AFBC_V1_2`, `AFBC_V1_2_MTK_1` in `mtk_drm_6789.c`):

- 32x8 superblocks with a 16-byte header each, the headers in row order
  (`pitch / 32 / Bpp * 16` bytes a row of superblocks);
- sparse: each superblock's body has a fixed slot of `32 * 8 * Bpp` bytes,
  at the header size rounded up to 1024 bytes from the buffer's start;
- `YUV_TRANS` (bit 20 of `L_PITCH_MSB`) always set;
- the layer's pitch register takes `pitch * 8` (its bits above 16 in
  `L_PITCH_MSB` 3:0), `L_ADDR` the first superblock's body and
  `LX_HDR_ADDR` / `LX_HDR_PITCH` (0xF44, 0xF48 + 0x20 per layer) its
  header; `SRC_SIZE` and `CLIP` in whole superblocks (half ones in height,
  `2ND_SUBBUF`);
- the decoder is turned on per layer in `OVL_DATAPATH_CON`, bit
  `layer + 4` (`DATAPATH_EXT_CON`, bit `ext layer + 3`), with the
  layer's `SYSRAM_CFG` and `SYSRAM_BUF0/1_ADDR` cleared.

At 2240x1400 the headers take 196,000 bytes, so the body starts at
196,608 and the buffer is 12,740,608 bytes. Panfrost rounds the body to
128 bytes (196,096), so it has to be told the offset.

The scan-out would need:

- a flag for such allocations and a capability the UMD reads before it
  makes an AFBC primary;
- slots of 13 MiB instead of 12 (nine in the window), since such a buffer
  does not fit in a 12 MiB slot;
- the layer's AFBC registers written with the address in the same blank,
  and set back for the next linear frame;
- every path that reads a primary on the CPU refusing an AFBC one, or
  decoding it: the copy into a back buffer, mode 0's copy, the turned
  copy, and the picture copied into the framebuffer on the way back to it
  (`ToFb`, `MwScanUnmap`, D3, the bugcheck screen). A CPU copy of AFBC
  bytes is not a picture;
- the channel order Panfrost writes for `B8G8R8A8` with YTR checked
  against OVL's format on the tablet.

## Rotation

What the hardware can do:

- OVL flips a layer horizontally and vertically, which together are 180°:
  the layer address then points at the picture's last byte (DRM
  `mtk_disp_ovl.c`; the stock driver uses it only for a panel declared
  `MTK_PANEL_ROTATE_180`). There is no 90° or 270° in OVL or RDMA.
- The inline rotator (`mtk_disp_inlinerotate.c`) is not on the MT6789, and
  the DT has no node for it.
- 90° and 270° would need MDP's memory-to-memory path (MDP RDMA0 to WROT0,
  `mdp@1f000000`): its own IOMMU ports, GCE command buffers, and WROT
  programming that lives in MediaTek's user-space library, not in the
  kernel source for this SoC. A whole second driver.
- A GPU blit from the KMD would need a job builder in the kernel driver,
  which `maliwddm` does not have ([the copies that
  remain](#the-copies-that-remain-and-the-gpu)).

So the turn is done by the CPU, in the copy into the back buffer that 2a
makes anyway (`MtsFrameCopy` with `rotate.h`'s `MwRotCopy`, the same
mapping as the Basic Display Driver sample). The copy already happens for
every flip, so turning it costs about the same as not; the result is
switched in the blank like any other frame, so a rotated desktop does not
tear either. The OVL flip would save nothing at 180° except for primaries
read in place, and would add a second piece of layer state to keep right
across fallback, D3 and stop. The rotation caps stay as they were
(`SupportSmoothRotation`, the path's rotation and offset support).

## Colour

### What Windows asks for

At WDDM 2.0 (the default here) Windows sets a gamma ramp per path through
`UpdateActiveVidPnPresentPath`
(`D3DKMDT_VIDPN_PRESENT_PATH.GammaRamp`) when the driver reports
`DXGK_DRIVERCAPS.GammaRampCaps.Gamma_Rgb256x3x16`. Night light is such a
ramp. The 3x4 matrix (`D3DDDI_GAMMARAMP_MATRIX_3x4`, WDDM 2.3) and the
transform with its own gamma (`MATRIX_V2`, WDDM 2.6) are asked for only
from drivers that set them in `ColorTransformCaps` (WDDM 2.2 on, the same
union as `GammaRampCaps`); this driver sets neither, so they are not asked
for, and any such ramp, like `DXGI_1`, is refused with
`STATUS_GRAPHICS_GAMMA_RAMP_NOT_SUPPORTED`.

### What the blocks do with it

A Night light ramp scales each channel by a factor and is otherwise the
identity. That is exactly a diagonal 3x3 matrix, which CCORR0 applies:

- `MtcRampKind` fits a factor per channel through 0 and accepts the ramp
  if every entry is within half an 8-bit step (128 of 65535) of the fit;
  the identity needs nothing; any other shape (a curve, a black level) is
  refused. Factors above 1 are clamped: they could only clip.
- CCORR0 (DRM `mtk_disp_ccorr.c`): nine 13-bit coefficients, 2048 = 1.0,
  two's complement (DT `ccorr-bit` 13), two to a register from `0x80`, the
  first in the upper half. `CFG` (`0x20`): bit 0 relay, bit 1 engine, bit 2
  `GAMMA_OFF` (the matrix on the values as they are, which is what a ramp
  is applied to), bit 10 the 8-bit switch, kept as found. `SIZE` (`0x30`)
  width << 16 | height, `SHADOW` (`0xA0`) bit 2 bypass. The offsets
  (`0x100` to `0x108`) are written 0. The identity ramp puts every
  register back as the firmware left it.
- GAMMA0 is not used: its 12-bit table's word layout on this SoC comes
  from user space in the stock driver and is not in any source here (the
  MT8195 layout is only an inference).
- DITHER0 (`mtk_disp_dither.c`): with `GammaDither` 1, while a scaled ramp
  is on and the firmware left DITHER0 in relay, it gets LK's set for a
  24-bit panel (`REG6` 0x3004, `REG12` 0x11, `REG15` 0x20200001, `REG16`
  0x20202020, engine on, shadow bypassed), and back as found after. Off by
  default: LK's set assumes 10 bits reach DITHER0, the stock kernel's
  (0x40400001 / 0x40404040) 12, and nothing settles which is right for this
  path; a wrong shift would change the whole picture.
- COLOR0, AAL0, GAMMA0 and POSTMASK0 are read for the record and left
  alone. LK's own config routines for these blocks are never reached on
  route 0 (only from a temporary route 3), so their state at handoff is
  whatever lets the picture through now; the record shows it.

### When and whether

- The routing is never changed. Colour is used only if MMSYS says the
  blocks are in the path (route 0), their clocks run (`CG_CON0` mask
  0x16700: AAL0 8, CCORR0 9, COLOR0 10, GAMMA0 13, POSTMASK0 14, DITHER0
  16), and MMSYS, CCORR0, DITHER0 and OVL are among GPU0's ranges. Only
  then is `Gamma_Rgb256x3x16` reported.
- Each set is written in a blank (found as in 2a: OVL waiting, the phase
  if locked; the thread sleeps until a millisecond before the blank), under
  the interrupt's lock. A set that found no blank within 40 ms is written
  anyway and counted.
- Out of D0 a set is kept and written in D0.

## Settings (GPU0's Device Parameters)

| Value | Default | |
|---|---|---|
| `ScanOut` | 0 | 0 keeps the firmware framebuffer. 1 selects 2b if GPU0 has the interrupt, otherwise 2a. 2 selects 2a with the interrupt off. |
| `Gamma` | 1 | 0: no gamma ramp reported or used. |
| `GammaDither` | 0 | 1: DITHER0 to 8 bits while a scaled ramp is on. |
| `ScanIommu` | 1 | 0: never use the display IOMMU's lease; only contiguous primaries below 4 GB are read in place. |
| `DirectFlip` | 1 | 0: `SupportDirectFlip` and `FlipIndependent` not reported; DWM composes every frame. `MW_ALLOC_SCANOUT` allocations still get slots. |

## The scan-out escape (`MW_ESCAPE_SCANOUT`)

`Mode` 0 or 2 asks for mode 0 from now on; 4 and 5 store `ScanOut` 0 or 1
for the next start; 1 and 3 only report. On the MT6789 the fields are:

| Field | |
|---|---|
| `Status` | 1 in 2a or 2b, 4 a back buffer or primary on the screen, 8 in 2b; ~0 without the display blocks |
| `Mmu0Status` | the measured refresh rate, mHz (2a: the phase; 2b: `FRAME_DONE`) |
| `Mmu1Status` | why the mode is not higher (`MTD_WHY_*`, `mtdisp.h`) |
| `Flips` | layer address writes |
| `Maps` | primaries that could be read in place (through the IOMMU or contiguous) |
| `ToFbs` | returns to the framebuffer |
| `Mismatch` | writes OVL may have caught after its start of frame |
| `NoSlot` | flips that found no free back buffer |
| `FbPa` | the framebuffer |
| `Faults` | fallbacks to mode 0 |
| `FaultAddr` | latches put off to the next blank |

The record steps 0xA0 to 0xB0 are in [MT6789-RECORD.md](MT6789-RECORD.md).

## Tested on the host, and only on the tablet

`tests/mtdisplay-host` (CI) checks:

- the phase against a simulated panel at 58, 60, 60.028 and 62.5 Hz on a
  60 Hz mode, with the timer up to 300 µs late and 2 µs read jitter: lock
  within 60 ticks, the rate within 3 mHz, every tick aimed into the blank
  landing in the window OVL is safe in, the learned row 0 within two lines
  of the panel's, the predicted blank right half a second ahead, the lock
  kept over a gap of 10 s, 30 s or an hour whose end the period still
  predicts, learning again and relocking after one it does not (its frames
  no longer countable, or the panel stopped meanwhile) and after a phase
  jump, an outlier not losing the lock;
- the flips: fixed scenarios, then 400,000 random events checking after
  each that no buffer OVL reads or will read is written, that the
  framebuffer is never a back buffer, that addresses are written only in
  a blank and that the screen never goes back to an older flip;
- the turned copy at 0, 90, 180 and 270 degrees against a per-pixel
  reference, at the panel's size and at odd sizes and pitches, and the
  shapes it refuses;
- which primaries may be read in place, and which of a primary's bytes
  leave the CPU's caches before a copy (`MtsStaleBytes`);
- which flips are shown at all (`MtsFlipWhy`): the formats, empty
  allocations, short pitches and allocations shorter than their rows, and
  that whatever may be read in place is shown (200,000 random shapes);
- direct flip through the window: DWM's three primaries and an
  application's four filling the ten slots (the next one copied), flips
  alternating between them read in place, the application's buffer on the
  screen going while DWM's frame waits (that frame kept and shown at the
  next blank), and the application's swap chain made again in the same
  slots;
- the display IOMMU's slots: the window's checks, fixed scenarios (an
  address readable only once entered and invalidated and only for its own
  primary, the hold after a slot leaves the screen, a slot handed out again
  only after its entries are out, the port switches' conditions, a
  fault), then 40 random runs of 40,000 maps, unmaps, flips, copies,
  vsyncs, port switches and faults against a model of the IOMMU's entries
  and of what OVL may still be reading. After every event: what OVL reads,
  may still read and will read next has entries behind it; no slot is
  handed out with entries in; the ports switch only with OVL on the
  framebuffer. The same runs without the hold must find a violation;
- the lease's discovery (`MtiBind`) against an owner that fails each step
  in turn: no interface, two, the list, the open, the query, an interface
  that is shorter, of version 2, missing a call or its dereference, and
  `Acquire` refused (a lease held, the IOMMU not owned, the framebuffer
  refused). Each must return that step's status, make no call after it and
  leave nothing held; a bind that succeeds must hold the file object, the
  reference and the lease, give them back as `Release`, dereference,
  close, and bind again;
- the lease's state (`MTI_LIFE`) against the same owner: there before the
  start, arriving after it, arriving between the start's look and the
  registration, arriving in D3 (bound in D0, and not when D3 comes back
  first), going while scanning (handed back at the query-remove, so
  nothing is held when the callback returns), a cancelled removal, a
  surprise removal, the next owner arriving before the last one's removal
  completes, a failed bind, and 50 arrive-and-remove cycles: never queued
  twice, every bind given back once. Then 200 random runs of 400 such
  events;
- the late bind and the hand-back with the flips going on: 40 random runs
  of 40,000 events, each step of a change an event of its own among maps,
  unmaps, flips, copies, vsyncs, D3 and D0. After every event what OVL
  reads, may still read and will read has entries behind it; no primary
  is read in place while the gate is shut; outside a change every
  primary's address is one OVL can read with the ports as they are; the
  screen never goes back to an older flip; at the end the newest flip is
  shown. The same runs leaving the primaries' slot addresses at the
  hand-back, or changing with a frame waiting, must find a violation;
- every window mtkvcu's rule can hand out (128 MiB at the first 256 MiB
  step from `0x10000000` clear of the framebuffer), with the framebuffer
  at each MiB below 4 GiB, accepted by `MtiInit` with ten slots;
- the ramp's classification, CCORR's packing, two's complement, `CFG`,
  `SIZE`, offsets, DITHER's set, the path and clock checks.

`tests/mt6789-host` checks the new GPU0 ranges are recognised and that
`tools/mt6789-record.py` decodes every new step.

Only the tablet shows: that the layer found is the one the panel shows;
that the line counter reads as described in video mode and the phase locks
on the real panel; that a write in the blank does not tear (and how often
`LateLatch` counts); whether the picture ever underruns, and whether RDMA0
and DSI0 say so; whether `FRAME_DONE` arrives once a frame; the colour
blocks' state at handoff and whether CCORR changes the picture as
expected; the cost of the copies; what a sleep and a hibernation leave of
the framebuffer's address and the blocks' clocks (`SCAN_POWER`).

For the IOMMU path only the tablet shows:

- that mtkvcu owns the IOMMU (`SCAN_IOMMU` 4 at the start, or 12 and 13
  when it starts later; not 1 alone);
- that the arrival is delivered, and the late change to translation does
  not disturb the picture;
- that disabling VCU0 in Device Manager hands the lease back
  (`SCAN_IOMMU` 14 and 7) with no fault and no stall, and enabling it
  binds again;
- that the owner's entries, invalidation and port switch work, and that
  the switch to translation does not disturb the picture;
- that OVL keeps up at 60 Hz through the IOMMU without underflow;
- how long a primary's mapping takes;
- that DISP's power-off and power-on keep the setting and the entries;
- that a full-screen flip at 60 Hz needs no copy (`T_FlipsScanned` against
  `T_FlipCopyUsAvg`, `SCAN_STOP`);
- that no fault is ever counted (`SCAN_IOMMU`).

## What GPU0 lists

GPU0's `_CRS` has every range the modes use
([the contract](MT6789-ACPI-CONTRACT.md), [the list](MT6789.md#gpu0-in-acpi)),
at the stock DT's addresses and sizes: `dispsys_config@14000000`,
`disp_ovl0@14005000`, `disp_ovl0_2l@14006000`, `disp_rdma0@14007000`,
`disp_color0@14009000`, `disp_ccorr0@1400b000`, `disp_aal0@1400c000`,
`disp_gamma0@1400d000`, `disp_postmask0@1400e000`, `disp_dither0@1400f000`
and `dsi@14013000`, each 0x1000 (`0x1400A000` is a reserved node). A block is
found by its address inside any range, never by its place in the list.

- MMSYS, COLOR0, AAL0, GAMMA0 and POSTMASK0 are only read. Written are the
  OVL layer's address, CCORR0 and DITHER0 for a gamma ramp, and DSI0's
  `INTEN` with 2b; the status bits looked at in OVL, RDMA0 and DSI0 are
  cleared. What the panel's code writes to DSI0 is in
  [MT6789-PANEL.md](MT6789-PANEL.md).
- Mode 2b needs DSI0's interrupt too, which GPU0 does not list yet:
  `dsi@14013000` has `interrupts = <0 0x12d 4 0>`, SPI 301, level high,
  GSIV 333.

  ```
  Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 333 } // DSI0 FRAME_DONE
  ```

  It is level triggered, so list it only with a driver that clears `INTSTA`
  in its ISR, as `MwScanIsr` does; one that does not is caught in a storm.
  GPU0's other interrupts are unchanged by it.
- The translated interrupt's vector is recorded (`SCAN_RESOURCES`); the
  driver takes 333 as either the vector or the level, which on the tablet
  will show which Windows gives.

Zero-copy scan-out needs no ACPI or firmware change. GPU0 must not list the
display IOMMU (`0x14016000`), the larbs (`0x14003000`, `0x14004000`) or the
IOMMU's interrupt (GSIV 335): they belong to the device of the IOMMU's
owner, whose lease is the only way this driver reaches them.
