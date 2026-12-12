# MT6789 display: scan-out modes, rotation and colour

How `maliwddm` puts dxgkrnl's flips on the T70 Pro's internal panel
(`drivers/maliwddm/scanout_mt6789.c`, `color_mt6789.c`, with the arithmetic
in `mtscan_calc.h` and `mtcolor_calc.h`), what it needs from GPU0 in ACPI,
and where each fact comes from.

## Sources

| Tag | What |
|---|---|
| DRM | MediaTek's 6.12 kernel modules (`kernel_device_modules`), in the kernel's `drivers/gpu/drm/mediatek/mediatek_v2/`: `platform/mtk_drm_6789.c` and `.h` (the MT6789 data, routing registers), `mtk_disp_ovl.c`, `mtk_disp_rdma.c`, `mtk_dsi.c`, `mtk_drm_crtc.c`, `mtk_disp_ccorr.c`, `mtk_disp_gamma.c`, `mtk_disp_dither.c`, `mtk_disp_color.c`, `mtk_disp_aal.c`, `mtk_disp_postmask.c`, `mtk_disp_inlinerotate.c` |
| CLK | the same kernel's `drivers/clk/mediatek/clk-mt6789-mmsys.c` (MMSYS clock gates) |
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
  frame about 70 µs before DSI0's end of frame.

## Mode 0: copy

Every flip is copied by the CPU into the GOP framebuffer the panel shows
(`command.c`, `ShowPrimary`), turned if the path is rotated. No display
register is written. This is the fallback whenever a check below fails or
`ScanOut` is 0. It can tear: the copy runs while OVL reads.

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
  (fallback, D3, stop, bugcheck), with the picture on the screen copied
  there first.
- A copy of a flip older than the one waiting or on the screen is dropped
  when it finishes.
- A primary that OVL can read as it is (`MtsDirectWhy`: one contiguous run
  below 4 GB, the framebuffer's size, pitch and format, not cached for the
  CPU, path not rotated) is scanned in place, with no copy. In practice
  VidMm rarely gives a primary that. When such a primary loses its pages
  (`UNMAP_APERTURE_SEGMENT`, destroy), OVL goes back to the framebuffer
  with its picture first, under `MmuLock`, before the pages go.
- The vsync reports the flip whose pixels OVL reads (`ShownAddr`), as
  mode 0 does.

A zero-copy path for every flip would need primaries in physically
contiguous memory: a `PopulatedFromSystemMemory` memory segment, or a
segment backed by a contiguous carve-out, with primaries placed there. That
is a memory-manager change for later; the back buffers make 2a correct
first.

### When the address is written

The emulated vsync (the high-resolution timer, `VsyncTimer` 1) is aimed at
the panel's own blank instead of running at the mode's nominal period.

1. The phase. Each tick reads `FLOW_CTRL_DBG` and `ADDCON_DBG` between two
   reads of the interrupt time. While OVL fetches, the row and the line
   period place that frame's row 0 in time (`MtsPhaseSample`). Rows within
   16 of either edge are not used. Two frames give the period; after eight
   samples that agree within four lines it is locked, and each agreeing
   sample trims it by a quarter of its error. Three that disagree in a row
   start it again; a gap of more than 240 frames keeps the period and
   re-learns only the phase.
2. While learning, each tick comes an eighth of a frame later than the
   period, so the ticks walk through the frame and land in the picture
   (after 90 such ticks, the mode's period).
3. Locked, each tick is aimed 12 rows into the blank, and every eighth 32
   rows before the picture ends, to sample the phase again (`MwScanAim`,
   `MtsAim`). A tick set less than 600 µs ahead goes to the next frame.
4. At a tick the frame waiting is latched (`MtsLatch`) only if OVL is
   waiting for the start of frame and, with the phase locked and sampled
   in the last two seconds, the next start of frame is more than VSA + VBP
   + 16 rows away. OVL idle (the panel stopped) is always safe. A sampling
   tick that lands up to 400 µs before the blank waits for it. The write
   and its checks run under the interrupt's lock; OVL is read again after
   the write, and a write that OVL may have caught after its start of
   frame is counted (`LateLatch`).

### Checks

At the start, any of these keeps mode 0 (the reason is in the record,
`SCAN_CHECK` and `SCAN_MODE`):

- OVL among GPU0's ranges, its clock not gated (MMSYS `CG_CON0`, when MMSYS
  is listed), a layer on that reads the framebuffer, the framebuffer below
  4 GB;
- OVL on with its shadow bypassed, the layer not flipped, its pitch, size,
  offset and OVL's ROI the framebuffer's;
- RDMA0 on and in direct link (when listed), DSI0 in video mode;
- OVL seen fetching and waiting within 50 ms, with a plausible row;
- two back buffers at least, the copy thread running.

While running, every eighth vsync, any of these goes back to mode 0 from
the copy thread: the layer's address not what was written (twice in a
row), OVL or the layer no longer as found, OVL underflowing at eight looks
in a row, a flip waiting 2 s for a blank, or the escape asking for it.

### Power, stop, bugcheck

- Leaving D0: OVL to the framebuffer with the picture, FRAME_DONE off, no
  register touched until D0.
- D0 again: the layer must read the framebuffer as found, or mode 0. The
  phase is learned again; FRAME_DONE is enabled again if it was.
- Stop: OVL to the framebuffer with the picture, the interrupt off, the
  colour blocks as found, the back buffers freed after 40 ms.
- Bugcheck (`SystemDisplayEnable`): OVL to the framebuffer at once,
  without any lock.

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
  every other bit as it is, for anyone who polls them. Any other enabled
  source found set is disabled.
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
  which `maliwddm` does not have.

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
| `ScanOut` | 1 | 0: mode 0 only. 1: 2b if GPU0 has the interrupt, else 2a. 2: 2a, the interrupt left off. |
| `Gamma` | 1 | 0: no gamma ramp reported or used. |
| `GammaDither` | 0 | 1: DITHER0 to 8 bits while a scaled ramp is on. |

## The scan-out escape (`MW_ESCAPE_SCANOUT`)

`Mode` 0 or 2 asks for mode 0 from now on; 4 and 5 store `ScanOut` 0 or 1
for the next start; 1 and 3 only report. On the MT6789 the fields are:

| Field | |
|---|---|
| `Status` | 1 in 2a or 2b, 4 a back buffer or primary on the screen, 8 in 2b; ~0 without the display blocks |
| `Mmu0Status` | the measured refresh rate, mHz (2a: the phase; 2b: `FRAME_DONE`) |
| `Mmu1Status` | why the mode is not higher (`MTD_WHY_*`, `mtdisp.h`) |
| `Flips` | layer address writes |
| `Maps` | primaries that could be read in place |
| `ToFbs` | returns to the framebuffer |
| `Mismatch` | writes OVL may have caught after its start of frame |
| `NoSlot` | flips that found no free back buffer |
| `FbPa` | the framebuffer |
| `Faults` | fallbacks to mode 0 |
| `FaultAddr` | latches put off to the next blank |

The record steps 0xA0 to 0xAE are in [MT6789-RECORD.md](MT6789-RECORD.md).

## Tested on the host, and only on the tablet

`tests/mtdisplay-host` (CI) checks:

- the phase against a simulated panel at 58, 60, 60.028 and 62.5 Hz on a
  60 Hz mode, with the timer up to 300 µs late and 2 µs read jitter: lock
  within 60 ticks, the rate within 3 mHz, every tick aimed into the blank
  landing in the window OVL is safe in, the predicted blank right half a
  second ahead, relocking after a 10 s gap and after a phase jump, an
  outlier not losing the lock;
- the flips: fixed scenarios, then 400,000 random events checking after
  each that no buffer OVL reads or will read is written, that the
  framebuffer is never a back buffer, that addresses are written only in
  a blank and that the screen never goes back to an older flip;
- the turned copy at 0, 90, 180 and 270 degrees against a per-pixel
  reference, at the panel's size and at odd sizes and pitches, and the
  shapes it refuses;
- which primaries may be read in place;
- the ramp's classification, CCORR's packing, two's complement, `CFG`,
  `SIZE`, offsets, DITHER's set, the path and clock checks.

`tests/mt6789-host` checks the new GPU0 ranges are recognised and that
`tools/mt6789-record.py` decodes every new step.

Only the tablet shows: that the layer found is the one the panel shows;
that the line counter reads as described in video mode and the phase locks
on the real panel; that a write in the blank does not tear (and how often
`LateLatch` counts); whether `FRAME_DONE` arrives once a frame; the colour
blocks' state at handoff and whether CCORR changes the picture as
expected; the cost of the copies.

## ACPI needs (GPU0, `_CRS`)

GPU0 now lists the Mali, MFG_TOP, OVL0 and OVL0_2L (`0x14005000`,
0x2000), DSI0 (`0x14013000`, 0x1000), DISP_PWM0 and GSIV 428 to 430. Mode
2a works with that as it is: the RDMA0 check and the clock checks are
skipped when their ranges are missing.

For the full checks, colour and 2b, add:

```
Memory32Fixed (ReadWrite, 0x14000000, 0x1000) // MMSYS config: routing and clock gates, read only
Memory32Fixed (ReadWrite, 0x14007000, 0x1000) // RDMA0, read only
Memory32Fixed (ReadWrite, 0x14009000, 0x7000) // COLOR0 .. DITHER0 (0x1400A000 unused)
Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 333 } // DSI0 FRAME_DONE
```

- Addresses and sizes as the stock DT: `dispsys_config@14000000` 0x1000,
  `disp_rdma0@14007000`, `disp_color0@14009000`, `disp_ccorr0@1400b000`,
  `disp_aal0@1400c000`, `disp_gamma0@1400d000`, `disp_postmask0@1400e000`,
  `disp_dither0@1400f000`, each 0x1000 (`0x1400A000` is a reserved node).
  OVL0's range may instead grow to 0x3000 to take in RDMA0; the driver
  finds each block by address inside any range.
- `dsi@14013000` has `interrupts = <0 0x12d 4 0>`: SPI 301, level high,
  GSIV 333. List it only together with DSI0's range and a `maliwddm` that
  has 2b; GPU0's other interrupts are unchanged.
- MMSYS and RDMA0 are only read. Only CCORR0 and DITHER0 (and OVL's layer
  address, DSI0's `INTEN`/`INTSTA`) are written.
- No other device in the DSDT claims these ranges (DISP lists only its
  handoff record). Ranges added for the panel's own needs go in the same
  `_CRS`.
- The translated interrupt's vector is recorded (`SCAN_RESOURCES`); the
  driver takes 333 as either the vector or the level, which on the tablet
  will show which Windows gives.
