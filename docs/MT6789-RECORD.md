# The MT6789 start record

Both drivers on the T70 Pro's GPU0 (`maliwddm`, and `malikm` when it is
bound instead) keep a record of what each start, power change and stop did,
in the registry, so a start that hangs the tablet can still be read on the
next boot. Every value is a raw register or status: nothing is interpreted
before it is written.

## Where

One `REG_BINARY` value, `Mt6789Record`, 16384 bytes, in GPU0's Device
Parameters key:

```
HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E\<instance>\Device Parameters
```

It can be read from the running Windows (`reg query ... /v Mt6789Record`)
or offline from the `SYSTEM` hive (`reg load`, or any hive reader) after a
hang.

`tools/mt6789-record.py` prints it decoded, start by start: step names,
status names, the register fields below. It reads the raw value, a
`reg export` or `reg query` of the key, or an offline `SYSTEM` hive (with
regipy). A hive copied from a Windows that did not shut down cleanly may
have the last entries only in its `.LOG1`/`.LOG2`: `reg load` replays them,
`--apply-logs` replays them with regipy. CI checks the decoder on a record
the host model writes the way the drivers do
(`make -C tests/mt6789-host record`), and on the same record saved by
Windows as a hive.

## When it is written

- Every entry is added to a copy in memory, at any IRQL, without a lock.
- At `PASSIVE_LEVEL` the whole value is written straight away. An entry
  with `BEGIN`, and one whose status is a failure, is also flushed to disk
  (`ZwFlushKey`) before the driver goes on, so the step that hangs is on
  disk.
- At `DISPATCH_LEVEL` a work item writes and flushes it.
- Above that (the ISR) the entry waits for the next DPC, which queues the
  work item.
- The drivers open the record before they touch anything, and close it
  (one last flush) when they stop.

## Layout

All fields little endian. The header, 32 bytes:

| Offset | Size | Field | |
|---|---|---|---|
| 0x00 | 4 | Magic | `0x47523754` ("T7RG") |
| 0x04 | 2 | Version | 1 |
| 0x06 | 2 | HeaderSize | 32 |
| 0x08 | 2 | EntrySize | 32 |
| 0x0A | 2 | Capacity | 511 |
| 0x0C | 4 | Next | entries written since the ring was made |
| 0x10 | 4 | Session | starts since the ring was made |
| 0x14 | 12 | Reserved | 0 |

Then 511 entries of 32 bytes. Entry number `Next` went to slot
`(Next - 1) % 511`; the oldest is the next slot after it once the ring
has wrapped.

| Offset | Size | Field | |
|---|---|---|---|
| 0x00 | 4 | Seq | its number (1, 2, ...); 0 while it was being written |
| 0x04 | 1 | Writer | `W` (0x57) maliwddm, `K` (0x4B) malikm |
| 0x05 | 1 | Session | the header's Session when it was written, low byte |
| 0x06 | 2 | Step | below, with `0x8000` (BEGIN) set on the entry made before the step |
| 0x08 | 4 | Status | NTSTATUS; on a BEGIN entry `0x00000103` (pending), or 0 for GPU_ID |
| 0x0C | 4 | TimeMs | interrupt time, ms since boot |
| 0x10 | 16 | V[0..3] | the step's values |

A value whose header does not match this layout (or of another size) is
started over; a matching one is kept and continued, so starts from
several boots line up by Session.

To decode: sort the slots with a nonzero Seq by Seq. A start's entries
share one Session. The last entry of a start that hung is a BEGIN entry;
its step is the one that did not come back.

## Steps

### The start, the lease and the stop

| Step | Name | Writer | V[0] | V[1] | V[2] | V[3] |
|---|---|---|---|---|---|---|
| 0x01 | START | W | build number of maliwddm | | | |
| 0x01 | START | K | resources in the list | | | |
| 0x02 | RESOURCES | both | found (1 Mali, 2 MFG_TOP, 4 OVL, 8 DSI, 0x10 DISP_PWM, 0x20 RDMA0, 0x40 MMSYS, 0x80 COLOR0 to DITHER0) | memory ranges | ranges at no known address | known ranges shorter than the block |
| 0x09 | MFGTOP_MAP | both | MFG_TOP address, low | high | | |
| 0x03 | SPM_FIND | both | SPM0 interfaces found (must be 1) | | | |
| 0x04 | SPM_QUERY | both | interface size | interface version | | |
| 0x05 | SPM_ACQUIRE | both | | | | |
| 0x06 | SPM_ENTER | both | 1 power on, 0 power off | | | |
| 0x06 | SPM_ENTER, status `STATUS_DEVICE_NOT_READY` | both | lease held | lease poisoned | | |
| 0x07 | SPM_LEAVE | both | left poisoned | failed step | GPU clock, Hz | 1 power on, 0 power off |
| 0x08 | SPM_RELEASE | both | 1: not given back, the lease is poisoned | | | |
| 0x0F | START_DONE | W | GPU up | interrupt sources | child devices | GPU powered |
| 0x0F | START_DONE | K | GPU ready | interrupts connected | GPU powered | |
| 0x70 | DSTATE | W | from (`DEVICE_POWER_STATE`, 1 = D0) | to | GPU up | GPU powered |
| 0x70 | DSTATE | K | from (`WDF_POWER_DEVICE_STATE`, 1 = D0) | to | | |
| 0x71 | STOP | W | jobs done | jobs failed | GPU resets | |
| 0x71 | STOP | K | | | | |

maliwddm takes the lease at the first power-on; malikm in PrepareHardware.

### The display (maliwddm)

| Step | Name | V[0] | V[1] | V[2] | V[3] |
|---|---|---|---|---|---|
| 0x0A | POST_DISPLAY | width | height | pitch | the format dxgkrnl reported (D3DDDIFMT) |
| 0x0B | POST_FB | framebuffer address, low | high | the format used (0: none) | target id |
| 0x0C | DFBI | width << 16 \| height | pitch | base, low | base, high |
| 0x0D | DFBI_FB | what differs from dxgkrnl's (1 base, 2 width, 4 height, 8 pitch, 0x10 format, 0x20 past the region) | region size, low | ready \| revision << 8 \| format << 16 | region size, high |
| 0x0E | EDID | bytes read | manufacturer (bytes 8 and 9) | product (bytes 10 and 11) | |

POST_DISPLAY's status is that of `DxgkCbAcquirePostDisplayOwnership`.
DFBI's is `STATUS_INVALID_PARAMETER` if the method's record fails
MtkDisplay's checks. A format of 20 (R8G8B8) with a pitch of four bytes a
pixel is used as 22 (X8R8G8B8).

### Scan-out and colour (maliwddm)

Steps 0xA0 to 0xBF are the display's; 0x80 to 0x9F are the panel's, 0xC0
to 0xCF runtime power's, 0xD0 to 0xDF DVFS's and 0xE0 to 0xEF video's.
[MT6789-DISPLAY.md](MT6789-DISPLAY.md) explains the modes. Blocks are
`1 << n`: 0 OVL0, 1 OVL0_2L, 2 RDMA0, 3 DSI0, 4 MMSYS, 5 COLOR0, 6 CCORR0,
7 AAL0, 8 GAMMA0, 9 POSTMASK0, 10 DITHER0. Modes: 0 copy, 2 2a (blank),
3 2b (frame done). A why is `MTD_WHY_*` in `drivers/maliwddm/mtdisp.h`.

| Step | Name | V[0] | V[1] | V[2] | V[3] |
|---|---|---|---|---|---|
| 0xA0 | SCAN_RESOURCES | blocks mapped (clocks not gated) | GPU0's interrupts \| GSIV 333 among them << 16 | first interrupt's vector | last interrupt's vector |
| 0xA1 | SCAN_FIND | found: OVL (0 OVL0, 1 OVL0_2L) \| layer << 4 \| `SRC_CON` << 8; not found (`STATUS_NOT_FOUND`): `SRC_CON` << 8 | `OVL_EN` | found: `L_CON`; not: layer 0's address | found: `L_PITCH`; not: layer 1's address |
| 0xA2 | SCAN_CHECK | why (0: all passed) | RDMA0 `GLOBAL_CON` (~0: not read) | DSI0 `MODE_CTRL` (~0: not read) | OVL states seen (1 idle, 2 waiting, 0x20 fetching) \| highest row << 16 |
| 0xA3 | SCAN_BUFFERS | back buffers | bytes each | first's address | last's address |
| 0xA4 | SCAN_MODE | mode | why not higher | `ScanOut` \| blocks << 8 | lines a frame \| active lines << 16 |
| 0xA5 | SCAN_LOCK | refresh rate, mHz | largest residual, 100 ns | samples | times learned again \| samples skipped << 16 |
| 0xA6 | SCAN_IRQ | 1 enabled, 2 arrives (2b), 3 never arrived (2a), 4 stopped (2a) | `FRAME_DONE`s | DSI0 `INTEN` (1, 2) or `INTSTA` (3, 4) | 3: ticks waited; else mHz |
| 0xA7 | SCAN_FALLBACK | why | from mode | address writes | latches put off |
| 0xA8 | SCAN_ROTATE | degrees the copy turns | 1 copied as it is, 2 copied turned | primary width << 16 \| height | the path's rotation |
| 0xA9 | SCAN_POWER | 0 leaving D0, 1 in D0 | mode | `FRAME_DONE` to enable again | why (D0: a fallback's) |
| 0xAA | SCAN_STOP | address writes | copies | latches put off \| late writes << 16 | read in place \| stale copies << 16 |
| 0xAB | COLOR_PATH | MMSYS `0xF0C` \| `0xF20` << 8 \| `0xF28` << 16 \| `0xF30` << 24 (low bytes) | `CG_CON0` | in the path \| usable << 1 \| why << 8 (0 usable, 1 `Gamma` 0, 2 ranges, 3 not in the path, 4 clocks) | blocks mapped |
| 0xAC | COLOR_STATE | CCORR0 `CFG` \| `EN` << 31 | CCORR0 `SIZE` | GAMMA0 `CFG` \| `EN` << 31 | DITHER0 `CFG` \| `EN` << 31 |
| 0xAD | COLOR_STATE2 | COLOR0 `CFG_MAIN` | AAL0 `CFG` \| `EN` << 31 | POSTMASK0 `CFG` \| `EN` << 31 | DITHER0 `REG15` |
| 0xAE | COLOR_SET | ramp type \| kind << 8 (0 identity, 1 gains, 2 other) \| in a blank << 16 \| DITHER0 set << 17 | red coefficient \| green << 16 (2048 = 1.0) | blue coefficient | sets so far |
| 0xAF | SCAN_IOMMU | event: 0 `ScanIommu` 0, 1 no lease, 2 window refused, 3 a back buffer's entries failed, 4 ports translate, 5 ports not switched, 6 fault, 7 ports bypass again, 8 a primary's entries failed, 9 lease given back, 10 a slot kept, 11 ports not set again in D0, 12 the owner's interface arrived, 13 bound late, 14 the owner going, 15 an arrival deferred to D0, 16 a notification not registered | 1: the step it stopped at (1 the owner's interface: none, or more than one; 2 its open; 3 `IRP_MN_QUERY_INTERFACE`; 4 the interface's size, version or calls; 5 `Acquire`); 2: why (1 small, 2 past 4 GiB, 3 over the framebuffer, 4 alignment); 3: back buffer; 4: window base; 5: 1 OVL not on the framebuffer, 2 no blank, 3 `Ports` failed; 6: faults; 7: why; 8, 10: slot; 9: slots taken; 12: the lease's state before (0 off, 1 waiting, 2 queued, 3 deferred to D0, 4 bound); 13: window base; 14: 1 query-remove, 2 removal complete, 3 removal cancelled; 15: arrivals deferred so far; 16: 0 the interface's arrivals, 1 the owner's removal | 1: the owner's interfaces found; 2: base; 3: slot; 4: size; 5: to translation; 6: last IO address; 7: after a fault; 8: failures; 9: emptied \| kept << 16; 10: kept; 12: arrivals; 13: size; 14: the lease's state before | 1 (steps 4 and 5): the interface's version \| size << 16; 2: size; 4: slots \| back buffers << 8; 5: ports translate now; 7: 0 at a fallback, 1 at the stop, 2 the owner going, 3 a late bind undone; 9: no slot \| flips refused << 16; 12: 1 a bind queued; 13: slots \| back buffers << 8 \| primaries read in place << 16; 14: 1 the lease handed back |
| 0xB0 | SCAN_FLIP | event (low byte): 0 the flip caps, 1 a flip not shown, 2 at the stop; event 1: why << 8 (1 not 32-bit pixels in the framebuffer's byte order, 2 no rows or columns, 3 rows shorter than the width, 4 rows past the allocation), refusals so far << 16 | 0: `SupportDirectFlip`; 1: the allocation's `D3DDDIFORMAT`; 2: refusals | 0: `FlipIndependent`; 1: width \| height << 16 | 0: the `DirectFlip` setting; 1: pitch |

SCAN_LOCK is written once per lock. COLOR_SET is written for the first
eight sets and whenever CCORR0 turns on or off; a refused ramp
(`STATUS_GRAPHICS_GAMMA_RAMP_NOT_SUPPORTED`, V[0] its type) for the first
eight. SCAN_ROTATE is written when the turn changes. SCAN_FLIP 0 is
written once per start, at the first caps query; SCAN_FLIP 1 for the first
eight refusals, then every 64th. SCAN_IOMMU 8 is written for the first
eight failures.

SCAN_IOMMU 1's status says why there is no lease: `STATUS_NOT_FOUND`
with no owner started (mtkvcu not installed, or not started yet: 12 and 13
follow when it does), `STATUS_DEVICE_BUSY` a lease held already,
`STATUS_DEVICE_NOT_READY` the owner does not own the IOMMU (the firmware
left a table in use), `STATUS_NOINTERFACE` an interface of another shape.
SCAN_IOMMU 16's status is that of `IoRegisterPlugPlayNotification`.

### Power on

Each step has a BEGIN entry before it and its own entry after.

| Step | Name | V[0] | V[1] | V[2] | V[3] |
|---|---|---|---|---|---|
| 0x10 | SURVEY_SPM | `PWR_STATUS` | `PWR_STATUS_2ND` | `MFG0_PWR_CON` \| `MFG1_PWR_CON` << 16 | `MFG2` \| `MFG3` << 16 |
| 0x11 | SURVEY_BUS | bus protect `_1` status (`+0x258`) | status (`+0x228`) | `_2` status (`+0x724`) | |
| 0x12 | SURVEY_CLK | `CLK_CFG_4` | `MFGPLL_CON0` | `MFGPLL_CON1` | `MFGPLL_CON3` |
| 0x13 | SURVEY_RAILS | `vgpu` enable \| status << 16 | `vgpu` selector | `vsram_gpu` enable \| status << 16 | `vsram_gpu` selector \| readback << 16 |
| 0x41 | CLEAR | failed step of the power-off | left uncertain | | |
| 0x20 | RAIL_SELECT | `vgpu` selector before | after | `vsram_gpu` selector before | after |
| 0x21 | VGPU_ON | enable register before | status register | readback register | selector wanted |
| 0x22 | VSRAM_ON | enable register before | status register | readback register | selector wanted |
| 0x23 to 0x26 | MFG_ON(0 to 3) | `PWR_STATUS` | `PWR_STATUS_2ND` | `PWR_CON` before | `PWR_CON` after (0 if not started) |
| 0x27 | BUS_RELEASE | `_1` status | status | `_2` status | |
| 0x28 | REF_ON | `CLK_CFG_4` before | after | `MAINPLL_CON0` | `MAINPLL_CON3` |
| 0x29 | PLL_PROGRAM | `MFGPLL_CON1` before | after | `CON0` | `CON3` |
| 0x2A | PLL_ON | `CON0` | `CON1` | `CON3` | rate, Hz |
| 0x2B | MUX_PLL | `CLK_CFG_4` | retries (0: the first set took; 7: none did) | | |
| 0x2C | BG3D_ON | BG3D gate status | | | |
| 0x2D | MFGTOP_CONFIG | `+0x20` | `+0xB0` | `+0xB4` | `+0x24` \| `+0xF60` << 16 |
| 0x2E | MFGTOP_DCM | `+0x130` | | | |
| 0x2F | ON_DONE | `PWR_STATUS` | `CLK_CFG_4` | `MFGPLL_CON1` | rate, Hz |
| 0x40 | UNWIND | the step that failed | failed step of the power-off | left uncertain | |

A survey that finds anything on writes CLEAR around a full power-off first.
A failed step is followed by UNWIND around a full power-off.

### Power off

| Step | Name | V[0] | V[1] | V[2] | V[3] |
|---|---|---|---|---|---|
| 0x30 | BUS_IDLE | 1 | `MFG_TOP +0x178` | | |
| 0x31 | BG3D_OFF | BG3D gate status | | | |
| 0x32 | MUX_REF | `CLK_CFG_4` before | after | | |
| 0x33 | PLL_OFF | `CON0` before | `CON3` before | `CON0` after | `CON3` after |
| 0x37 to 0x34 | MFG_OFF(3 to 0) | `PWR_STATUS` | `PWR_STATUS_2ND` | `PWR_CON` before | `PWR_CON` after |
| 0x38 | BUS_PROTECT | 0, or the step (1 to 4) that did not take | `_1` status | status | `_2` status |
| 0x39 | REF_OFF | `CLK_CFG_4` before | after | | |
| 0x3A | VSRAM_OFF | enable register before | after | status register | |
| 0x3B | VGPU_OFF | enable register before | after | status register | |
| 0x3F | OFF_DONE | `PWR_STATUS` | `CLK_CFG_4` | `MFGPLL_CON0` | first failed step |

BUS_IDLE and BG3D_OFF appear only when the GPU was fully on. BUS_PROTECT
comes inside MFG_OFF(1). OFF_DONE's status is the first failure; if the
state could not even be read, V[0] to V[3] are `PWR_STATUS`,
`PWR_STATUS_2ND`, `CLK_CFG_4` and `MFGPLL_CON0` as far as they were read.

### The GPU (both drivers, `drivers/common/maligpu.c`)

| Step | Name | V[0] | V[1] | V[2] | V[3] |
|---|---|---|---|---|---|
| 0x50 | GPU_ID | `GPU_ID` read | `GPU_ID` expected | | |
| 0x51 | GPU_RESET | 1 soft, 2 hard, 0 neither | `GPU_INT_RAWSTAT` | | |
| 0x52 | GPU_PRESENT | `SHADER_PRESENT` | `TILER_PRESENT` | `L2_PRESENT` | `STACK_PRESENT` (low words) |
| 0x53 | GPU_FEATURES | `L2_FEATURES` | `CORE_FEATURES` | `MMU_FEATURES` | `AS_PRESENT` \| `JS_PRESENT` << 16 |
| 0x54 | GPU_CORES | `L2_READY` | `SHADER_READY` | `TILER_READY` | the one that did not come up |
| 0x55 | GPU_AS | `TRANSTAB` | `TRANSCFG` | `MEMATTR` low | `MEMATTR` high |
| 0x57 | GPU_READY | | | | |
| 0x58 | GPU_OFF | `SHADER_READY` | `TILER_READY` | `L2_READY` after | the one that did not go |
| 0x59 | GPU_AGAIN | GPU resets | | | |
| 0x60 | FIRST_JOB | job slot | done and error bits | `JS_STATUS` | last MMU fault status |

GPU_ID is written with BEGIN before the first read of the GPU: a record
that ends there means the GPU's registers did not answer. FIRST_JOB is the
first job after each power-on, written from the ISR.

## A start, as it should read

maliwddm, the GPU coming up from what the firmware left:

```
W 0x01 START, 0x02 RESOURCES (V0 = 0x1F), 0x0A POST_DISPLAY, 0x0B POST_FB,
  0x0C DFBI, 0x0D DFBI_FB (V0 = 0), 0x0E EDID,
  0x09 MFGTOP_MAP, 0x03 SPM_FIND (V0 = 1), 0x04 SPM_QUERY, 0x05 SPM_ACQUIRE,
  0x06 SPM_ENTER, 0x10..0x13 the survey, 0x20..0x2E each step, 0x2F ON_DONE,
  0x07 SPM_LEAVE, 0x50..0x57 the GPU, 0x0F START_DONE
```

and, from the display's start, in this order: 0xA0 SCAN_RESOURCES,
0xA1 SCAN_FIND, 0xA2 SCAN_CHECK (V0 = 0), 0xA3 SCAN_BUFFERS, 0xAF
SCAN_IOMMU (V0 = 4 with mtkvcu's lease, else 1), 0xAB COLOR_PATH, 0xAC
and 0xAD the colour blocks, 0xA6 SCAN_IRQ (only with GSIV 333), 0xA4
SCAN_MODE (V0 = 2); 0xA5 SCAN_LOCK within a second of the first vsync.

A record that stops at a BEGIN entry names the step that hung; one that
stops elsewhere ran out of time before the next flush (an entry made at
`PASSIVE_LEVEL` without BEGIN or a failure is written but not flushed).
