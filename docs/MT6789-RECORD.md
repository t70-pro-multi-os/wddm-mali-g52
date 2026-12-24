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

The video driver, mtkvcu, keeps a record of the same layout in VCU0's
key, with writer `V` and steps 0xE0 to 0xEF
([MT6789-VIDEO.md](MT6789-VIDEO.md) section 5 has their values):

```
HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA67C8\<instance>\Device Parameters
```

`tools/device-round` saves it as `vcu-record.bin` when a round closes.
The decoder below reads it as it reads GPU0's, and in an offline hive it
looks under both keys. mtkvcu has no start guard, so the decoder prints
no `start guard:` line for its record. `make -C tests/mtkvcu-host record` checks the
decoder against mtkvcu's steps.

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

## When an entry reaches the disk

Every entry is added to a copy of the ring in memory, at any IRQL, without
a lock. A hang, a blue screen or a dead battery loses what is only in
memory or only in the registry, so the entries that matter have to reach
the disk. [ZwFlushKey](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-zwflushkey)
does that. It returns once the whole hive is written, which took between 7 ms
and 2.3 s on the tablet, 83 ms in the middle. So it is called only for:

- an entry with `BEGIN`: a step follows that can hang
- a status that is a failure
- the end of a sequence: ON_DONE, OFF_DONE, UNWIND, CLEAR, GPU_READY,
  GPU_OFF, RPM_OFF, RPM_ON, START_DONE, STOP, GUARD, PROBATION

The other entries go to the disk with the next of these. A record whose
newest entry of the sequences is a BEGIN therefore means a hang there,
which the start guard relies on.

When that happens depends on who would have to wait for the disk
(`MT_REC` in `drivers/common/mt6789.h`):

| | |
|---|---|
| A start and a stop | At once, before the driver goes on. |
| A power sequence, SPM_ENTER to SPM_LEAVE | SPM_ENTER's BEGIN is on the disk before SPM0's lease is entered. Then the ring stays in memory until the lease has been left, and is written once. SPM0 also serves the other drivers, and nobody waits for the disk behind its lock. A hang in the sequence shows as SPM_ENTER's BEGIN: that it hung, not where. |
| The same on a trial: under the probation, on the override, or after another build's hang | Every BEGIN at once, before its step. The record then names the step that hung. |
| maliwddm after START_DONE | A work item writes. dxgkrnl's power calls, its resets and the panel's off and on wait for no disk ([power IRPs](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/passing-power-irps) "must not cause long delays"). A BEGIN then waits for the end of its step, so a hang in SetPowerState may leave none. The next boot does not repeat that by itself. |
| maliwddm's first runtime power-offs and power-ons | Their BEGIN is on the disk before the GPU is touched ([MT6789-RUNTIME-POWER.md](MT6789-RUNTIME-POWER.md#the-record)). |
| `DISPATCH_LEVEL` | The work item. |
| Above that (the ISR) | The next DPC queues the work item. |

A start that goes through waits for the disk about ten times.

The drivers open the record before they touch anything, and close it (one
last flush) when they stop or when a start fails.

maliwddm's runtime power leaves out the entries of most of its transitions
([MT6789-RUNTIME-POWER.md](MT6789-RUNTIME-POWER.md#the-record)). What
fails is still written.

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
| 0x04 | 1 | Writer | `W` (0x57) maliwddm, `K` (0x4B) malikm, `V` (0x56) mtkvcu (in its own value) |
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
| 0x04 | SPM_QUERY | both | interface size | interface version (2 with the hop, 1 without) | | |
| 0x05 | SPM_ACQUIRE | both | | | | |
| 0x06 | SPM_ENTER, BEGIN | both | what for: 0 power off, 1 power on, 2 a change of the operating point, 3 power off with the rails kept | | | |
| 0x06 | SPM_ENTER | both | the same | failed, V[0] = 2: times refused in a row | failed: lease held | failed: lease poisoned |
| 0x07 | SPM_LEAVE | both | left poisoned | failed step | GPU clock, Hz | as SPM_ENTER's V[0] |
| 0x08 | SPM_RELEASE | both | 1: not given back, the lease is poisoned | | | |
| 0x0F | START_DONE | W | GPU up | display sources | child devices | GPU powered |
| 0x0F | START_DONE | K | GPU ready | interrupts connected | GPU powered | |
| 0x70 | DSTATE | W | from (`DEVICE_POWER_STATE`, 1 = D0) | to | GPU up | GPU powered |
| 0x70 | DSTATE | K | from (`WDF_POWER_DEVICE_STATE`, 1 = D0) | to | | |
| 0x71 | STOP | W | jobs done | jobs failed | GPU resets | |
| 0x71 | STOP | K | | | | |
| 0x72 | GUARD | both | the step the guard found | its Seq | its Writer \| Session << 8 \| the maliwddm build that wrote it << 16 (0 not known) | verdict (below) |
| 0x73 | PROBATION | both | this start's count | the limit (`Mt6789Probation`) | this driver's build | |
| 0x74 | GPU_TIME | W | `CNTFRQ_EL0` | `GPU_TIMESTAMP` ticks over a 2 ms window, the cycle counter running | `CNTVCT_EL0` ticks over the same window | across a 2 ms gap with the counter stopped, `GPU_TIMESTAMP` ticks less `CNTVCT_EL0` ticks (signed) |
| 0x75 | GPU_TIME_BASE | W | `GPU_TIMESTAMP` less `CNTVCT_EL0`, low | high | `QueryPerformanceFrequency` | `CNTVCT_EL0` ticks over the gap |

maliwddm takes the lease in StartDevice, before the display is taken over;
malikm in PrepareHardware.
GPU_TIME and GPU_TIME_BASE come once the GPU is up, before START_DONE:
maliwddm's look at what `DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP_FREQUENCY`
(`CNTFRQ_EL0`) promises panvk. GPU_TIME's status is `MtGpuTimeCheck`'s:
`STATUS_SUCCESS` when the timestamp moved at the timer's rate (within 1%)
and kept up with it across the gap, so it is the system count; else
`STATUS_IO_TIMEOUT` (GPU_STATUS never showed the counter running),
`STATUS_DEVICE_NOT_READY` (the timestamp did not move, or with V[1..3] 0
the GPU was not up), `STATUS_DEVICE_CONFIGURATION_ERROR` (another rate) or
`STATUS_NOT_SUPPORTED` (a count of its own that stands still while the
counter is stopped).

GUARD comes before anything of the GPU's power or the display is touched:
in malikm right after START, in maliwddm after RESOURCES and PANEL_ACPI. A
maliwddm start without its resources or the panel's pins ends there and is
no try. GUARD's status is `STATUS_SUCCESS` when the start goes on and
`STATUS_DEVICE_HARDWARE_ERROR` when the guard refused it. PROBATION comes
right before GUARD while the driver is on probation (below). Its status is
that of writing the count.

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

### The panel (maliwddm)

`drivers/maliwddm/panel_calc.c` and `panel_mt6789.c`; the sequences are in
docs/MT6789-PANEL.md. Roles are bits: 1 edp_en, 2 edp_rst, 4 bl_power,
8 avdd, 0x10 vdd18, 0x20 vdd33, 0x40 avee, 0x80 vdd12. States: 0 lit,
1 dark, 2 off, 3 broken. Depths: 0 PWM, 1 backlight, 2 panel.

| Step | Name | V[0] | V[1] | V[2] | V[3] |
|---|---|---|---|---|---|
| 0x80 | PANEL_OPEN | roles with a connection | GpioIo connections \| I2C << 8 \| other << 16 | PNLG's pins 1 to 4, a byte each | pins 5 to 8 |
| 0x81 | PANEL_PWM | `DISP_PWM_EN` | `DISP_PWM_CON_0` | `DISP_PWM_CON_1` | source \| firmware level << 8 \| period in use << 16 |
| 0x82 | PANEL_DSI | `DSI_MODE_CTRL` | `DSI_START` | `DSI_PHY_LCCON` \| `DSI_PHY_LD0CON` << 8 | `DSI_INTSTA` |
| 0x83 | PANEL_BRIDGE | chip number | firmware version | tries | 0 at the start, 1 after an on |
| 0x84 | PANEL_LEVEL | Windows level, % | cap, % | high width | 1 dark (remembered for the next on) |
| 0x84 | PANEL_LEVEL, status `STATUS_DEVICE_HARDWARE_ERROR` | level | cap | high width written | `DISP_PWM_CON_1` read back |
| 0x85 | PANEL_CAP | cap, % | cap before | level | high width |
| 0x86 | PANEL_GPIO_OPEN | roles asked | roles open after | roles open before | |
| 0x87 | PANEL_GPIO | role (0 edp_en .. 7 vdd12) | pin | level | write in its list |
| 0x88 | PANEL_OFF_BL | depth | roles written | ms since the off began | |
| 0x89 | PANEL_OFF_DSI | `DSI_MODE_CTRL` before | busy polls (1 ms apart) | `DSI_INTSTA` | `LCCON` \| `LD0CON` << 8 after |
| 0x8A | PANEL_OFF_RAILS | roles written | | ms since the off began | |
| 0x8B | PANEL_OFF | depth reached | state | ms | offs so far |
| 0x8C | PANEL_ON_RAILS | roles written | ms waited for the 510 ms gap | ms since the on began | |
| 0x8D | PANEL_ON_DSI | `DSI_MODE_CTRL` | `DSI_START` | `LCCON` \| `LD0CON` << 8 | `DSI_INTSTA` |
| 0x8E | PANEL_ON_BL | depth | roles written | ms since the on began | |
| 0x8F | PANEL_ON | depth | state | ms | ons so far |
| 0x90 | PANEL_UNWIND | the step that failed | state reached | roles written on the way back | ms waited |
| 0x91 | PANEL_FOUND | state before | state after | `DSI_MODE_CTRL` | `DSI_START` \| roles open << 8 |
| 0x92 | PANEL_STOP | state | offs | ons | unwinds |
| 0x93 | PANEL_ULPS | LCCON | LD0CON | | |
| 0x94 | PANEL_PREPARE | changed mask | remaining mask | LCCON | LD0CON |
| 0x95 | PANEL_POWER | adapter bit 0, D0 bit 1 | power action | adapter off bit 0, child off bit 1 | before \| after << 8 |
| 0x96 | PANEL_TIMING | changed mask | remaining mask | saved VACT_NL | current VACT_NL |
| 0x97 | PANEL_ACPI | roles with a pin | GpioIo connections (must be 8) | PNLG's entries (must be 8) | |

The mask bits follow TXRX_CTRL, PSCTRL, VSA, VBP, VFP, VACT, HSA, HBP, HFP
and PHY_TIMECON0 through 3, in order. All ones signals an invalid read.
PANEL_PREPARE records entry to LP-11 before the bridge is powered.
PANEL_ULPS follows the last rail going off. PANEL_ACPI comes at a start,
before GUARD: a start whose panel pins do not match fails there.

### Runtime power (maliwddm)

`drivers/maliwddm/fstate_calc.c` and `fstate_mt6789.c`; the design and the
numbers are in [MT6789-RUNTIME-POWER.md](MT6789-RUNTIME-POWER.md). Why: 1
F1 and the hold-off over, 2 D3, 3 F0, 4 D0, 5 a submission, 6 a reset that
did not bring the GPU back. A power-on that failed has the step in bits 8
to 15: 1 `MtPowerOn`, 2 `MkGpuInit`. After the first transitions of a start
the others are quiet: their entries, and the power steps inside them, are
left out unless something fails. RPM_OFF, RPM_ON, RPM_F, RPM_WAKE, RPM_BUSY
and RPM_SLOW then come at counts 1, 2, 4, 8 and so on.

| Step | Name | V[0] | V[1] | V[2] | V[3] |
|---|---|---|---|---|---|
| 0xC0 | RPM_DECLARE | runtime power declared | components | F1 latency, us | F1 residency, ms |
| 0xC1 | RPM_F | component \| from << 8 \| to << 16 | GPU on before \| after << 1 | request number | us since asked |
| 0xC2 | RPM_OFF | why | off number | us | longest, us |
| 0xC3 | RPM_ON | why \| failed step << 8 \| 1 << 16: what waited was completed without running | on number | us | us since asked (F0), else the same |
| 0xC4 | RPM_BUSY, status `STATUS_DEVICE_BUSY` | chain running | queued | times put back | why |
| 0xC5 | RPM_WAKE | F-state | wakes | requests | |
| 0xC6 | RPM_SLOW | us since asked | declared us | times slow | on number |
| 0xC7 | RPM_TDR | resets while held | node (0xFFFFFFFF all) | GPU powered | |
| 0xC8 | RPM_CONTROL | the GUID's first 32 bits | in bytes | out bytes | calls |
| 0xC9 | RPM_REFUSED, status `STATUS_INVALID_PARAMETER` | component | F-state | | |
| 0xCA | RPM_STOP | offs | ons | longest F0, us | entries left out |

RPM_OFF and RPM_ON in full have a BEGIN entry with the why and the number.
RPM_REFUSED with `STATUS_DEVICE_NOT_READY` means a fault's reset had no
worker thread to run on.
RPM_DECLARE's status is that of the worker thread's creation.

PANEL_PWM's source: 1 to 5 the 26, 104, 130, 65 and 16.25 MHz parents of
`disp_pwm_sel` (the divider and period the firmware left match that
clock's), 6 none of them (the duty is set as a share of the period), 7 not
programmed (the 26 MHz values are written).

SCAN_MODE's BEGIN (below) comes before the first access to any block of the
display, PANEL_PWM's before the first read of DISP_PWM0, PANEL_DSI's before
the panel's own reads of DSI0. A record that ends at one of them means a
block without a clock was read, and the start guard refuses the next start.
PANEL_PWM without a BEGIN means nothing was read: `STATUS_NOT_FOUND`
without the block's range, `STATUS_DEVICE_NOT_READY` when GPU0's `BLRD`
says that no clock reaches it. It comes again on the return to D0, with a
firmware level of 0.

PANEL_LEVEL is written for the first level Windows sets after the start and
after each on, not for every step of a slider. PANEL_FOUND records what the
adapter finds on return to D0. PANEL_POWER records each request, including
a deferred child request while the adapter is down.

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
| 0xB0 | SCAN_FLIP | event (low byte): 0 the flip caps, 1 a flip not shown, 2 the sums since the start; event 1: why << 8 (1 not 32-bit pixels in the framebuffer's byte order, 2 no rows or columns, 3 rows shorter than the width, 4 rows past the allocation), refusals so far << 16 | 0: `SupportDirectFlip`; 1: the allocation's `D3DDDIFORMAT`; 2: refusals | 0: `FlipIndependent`; 1: width \| height << 16; 2: looks that found an underrun of OVL | 0: the `DirectFlip` setting; 1: pitch; 2: the same of RDMA0 \| of DSI0 << 16 |
| 0xB1 | SCAN_VISIBILITY | source visible | on requests | off requests | flips |
| 0xB2 | SCAN_PAINT | bit 0 visible, bit 1 destination selected | present kind | offscreen primary updates, first four and then powers of two | flips |

SCAN_LOCK is written once per lock. COLOR_SET is written for the first
eight sets and whenever CCORR0 turns on or off; a refused ramp
(`STATUS_GRAPHICS_GAMMA_RAMP_NOT_SUPPORTED`, V[0] its type) for the first
eight. SCAN_ROTATE is written when the turn changes. SCAN_FLIP 0 is
written once per start, at the first caps query; SCAN_FLIP 1 for the first
eight refusals, then every 64th; SCAN_FLIP 2 as the underruns double, and at
the stop if there was a refusal or an underrun. SCAN_IOMMU 8 is written for
the first eight failures. SCAN_MODE has a BEGIN before the first read of the
display's blocks. Its own entry comes last, after the SCAN and COLOR
entries of the start.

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
| 0x10 | SURVEY_SPM | `PWR_STATUS` | `PWR_STATUS_2ND` | `MFG0_PWR_CON` \| `MFG1_PWR_CON` << 16, the low half of each | `MFG2` \| `MFG3` << 16 |
| 0x11 | SURVEY_BUS | bus protect `_1` status (`+0x258`) | status (`+0x228`) | `_2` status (`+0x724`) | |
| 0x12 | SURVEY_CLK | `CLK_CFG_4` | `MFGPLL_CON0` | `MFGPLL_CON1` | `MFGPLL_CON3` |
| 0x13 | SURVEY_RAILS | `vgpu` enable \| status << 16 | `vgpu` selector | `vsram_gpu` enable \| status << 16 | `vsram_gpu` selector \| readback << 16 |
| 0x3D | TAKE_OVER | what the PMIC answered (SURVEY_RAILS' status) | the firmware's `vgpu`, uV (GPU0's `GPHD`; 0: none) | its `vsram_gpu`, uV | `MFGPLL_CON1` |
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
| 0x3C | ACP_OFF | `INFRACFG_AO +0x290` before | after | | |
| 0x2F | ON_DONE | `PWR_STATUS` | `CLK_CFG_4` | `MFGPLL_CON1` | rate, Hz |
| 0x40 | UNWIND | the step that failed | failed step of the power-off | left uncertain | |

A survey that finds the GPU on just as this driver leaves it writes
TAKE_OVER and goes on at BG3D_ON. One that finds anything else on writes
CLEAR around a full power-off first. After an off that kept the rails there
is no SURVEY_RAILS and no rail step: the PMIC is not asked. A failed step is
followed by UNWIND around a full power-off.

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
comes inside MFG_OFF(1). VSRAM_OFF and VGPU_OFF are missing when the rails
are kept between uses. OFF_DONE's status is the first failure; if the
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
| 0x56 | GPU_CONFIG | `SHADER_CONFIG` | `TILER_CONFIG` | `L2_MMU_CONFIG` | `JM_CONFIG`, all as the reset leaves them |
| 0x57 | GPU_READY | | | | |
| 0x58 | GPU_OFF | `SHADER_READY` | `TILER_READY` | `L2_READY` after | what failed: 1 the shader cores, 3 a clean of the L2 |
| 0x59 | GPU_AGAIN | GPU resets | | | |
| 0x5A | GPU_FAULT | `GPU_FAULT_STATUS` | its address, low | high | `GPU_INT_STAT` |
| 0x60 | FIRST_JOB | job slot | done and error bits | `JS_STATUS` | last MMU fault status |

GPU_ID is written with BEGIN before the first read of the GPU: a record
that ends there means the GPU's registers did not answer. FIRST_JOB is the
first job after each power-on, written from the ISR.

### The operating point (maliwddm, `drivers/common/mt6789_power.c`)

DVFS and its records are in [MT6789-POWER.md](MT6789-POWER.md#dvfs).
Rows are the stock table's, 0 (1100 MHz) to 44 (390 MHz). Modes: 0 off
(the fixed point), 1 on, 2 shadow. Parts of a change: 0 none, 1 state
(the rails or MFGPLL were not at the row the driver had), 2 voltage (a
selector write or its readback), 3 post-divider, 4 the hop, 5 rate
(MFGPLL not at the new rate after the hop).

| Step | Name | V[0] | V[1] | V[2] | V[3] |
|---|---|---|---|---|---|
| 0xD0 | DVFS_START | asked \| mode << 8 \| hop << 16 \| table valid << 17 | fastest row | where it came from: 0 no devinfo (GPU0 has no `DVIN`, or it gave an empty buffer), 1 the segment, 2 devinfo unreadable (`DVIN` failed, or its buffer is malformed) \| the segment byte << 8 \| `Mt6789DvfsTop` << 24 (0xFF not set) | the status behind V[2]: `DVIN`'s, `STATUS_NOT_FOUND` for an empty buffer, `STATUS_INVALID_PARAMETER` for a malformed one |
| 0xD1 | OPP | from \| to << 8 \| rail steps << 16 \| part << 24 | `MFGPLL_CON1` after | `vgpu` selector read back \| `vsram_gpu` selector read back << 8 \| row the rails hold << 16 \| row the clock runs at << 24 | us waited for the rails |
| 0xD1 | OPP, shadow | from \| to << 8 \| 1 << 23 | | | |
| 0xD2 | OPP_REFUSED | at \| asked << 8 | fastest row \| ceiling << 8 \| mode << 16 | GPU on \| uncertain << 1 \| an earlier change failed << 2 \| hop << 3 | refusals so far (0: refused by `MtPowerSetOpp` itself) |
| 0xD3 | OPP_CAP | percent | ceiling \| ceiling before << 8 | power budget, mW | row \| shadow row << 8 \| mode << 16 |
| 0xD4 | OPP_SUMMARY | changes | fastest row \| slowest row << 8 \| row now << 16 \| ceiling << 24 | mean load, % \| mode << 8 \| samples << 16 | ms the period covers |
| 0xD5 | DVFS_STOP | changes | refused \| failed << 16 | row \| ceiling << 8 \| mode << 16 \| shadow row << 24 | changes not recorded one by one |

The governor can change the row every 2 ms, and a new entry has the whole
16 KiB value written to the registry again, so a start records: DVFS_START; the first 32 changes (OPP) and the first 32 moves of
the ceiling (OPP_CAP) one by one; every failed change; the first four
refusals; then OPP_SUMMARY at most once a minute, and only when the
minute had a change; and DVFS_STOP, with the totals, when the adapter
stops. None of these is a step of the sequences: no BEGIN, and the start
guard does not look at them. A failed change is flushed like every
failure. DVFS_START with `STATUS_INTERNAL_ERROR` means the table in the
driver broke its own rules (`MtOppTableValid`) and DVFS stayed off.
A DVFS_STOP with a failure right after DVFS_START means the timer or the
worker thread could not be made: the fixed point for that start.

## The start guard

maliwddm starts at every boot, so a power sequence that hangs the SoC
would hang every boot after it too. Each driver's start therefore reads the
record first (`MtGuardScan`, on the ring as it was read back, before the
start's own entries) and decides (`MtGuardDecide`) before it touches SPM0,
MFG_TOP, the GPU or the display.

The scan goes from the newest entry back and stops at the first entry of
the sequences (`MtStepInSequence`):

- the lease around a power sequence: SPM_ENTER, SPM_LEAVE (0x06, 0x07)
- the power steps, 0x20 to 0x41, and the GPU's, 0x50 to 0x60
- the runtime power's RPM_OFF and RPM_ON (0xC2, 0xC3)
- the display's first reads: SCAN_MODE, PANEL_PWM and PANEL_DSI (0xA4,
  0x81, 0x82)

A BEGIN entry there means that step hung. Any other entry there means the
sequence came back that far, and nothing hung. The results of the
display's reads are not flushed by themselves, so a hang anywhere between
them and START_DONE counts as one of theirs. A GUARD entry that refused
a start also stops the scan, and carries the step it refused on. So every
later start refuses too, also after the BEGIN itself has left the ring. A
GUARD entry that let its start go on is passed over, and so are slots
being written when the value was saved (Seq 0), and a GUARD entry of the
probation's (verdict 5: nothing had hung). The other entries (the
resources, D-states, the panel's later off and on, the stop) do not count.

A hang speaks for the build that hung. The guard takes that build from the
hung start's START entry, or from the GUARD entry that carries the step. A
start of another build goes on (verdict 6), step by step on the disk, and is
refused only for a hang of its own. So an update that fixes a hang needs
no override. Where a build is not known (malikm, a local build, a START
that has left the ring), the start is refused.

GUARD's V[3]:

| Verdict | | The start |
|---|---|---|
| 0 | nothing hung | goes on |
| 1 | a step hung, no override | fails |
| 2 | a step hung, the override was 1 and is deleted | goes on, once |
| 3 | a step hung, the override could not be deleted | fails |
| 4 | nothing hung; an override left set is deleted | goes on |
| 5 | nothing hung; the probation refuses | fails |
| 6 | a step hung in another build's start; an override left set is deleted | goes on |

V[0] to V[2] name the step: the one that hung, or for a start that goes on
with nothing hung the newest that came back (0 when the ring has none).

The override is `Mt6789GuardOverride`, a `REG_DWORD` of 1 under the
driver's own service key:

```
HKLM\SYSTEM\CurrentControlSet\Services\maliwddm\Parameters   (or malikm)
```

Only a value of exactly 1 counts. The driver deletes it, and flushes the
key, before it tries; if that fails it does not try (verdict 3). So an
override is good for one start, and a try that hangs again is refused at
the next boot like the first. A try that fails before it reaches a step of
the sequences (SPM0 missing, say) leaves the guard as it was.

When the guard refuses:

- maliwddm's DxgkDdiStartDevice returns `STATUS_DEVICE_HARDWARE_ERROR` from
  `MwMt6789Open`. That is before `DxgkCbAcquirePostDisplayOwnership`, with
  no display, GPU0 or SPM0 register touched, so the panel keeps the GOP
  framebuffer as the firmware set it. This is what Microsoft's WDDM 1.2
  start rules ask of a driver whose start fails on a UEFI system, so that
  the basic display driver can go on using the display
  ([Plug and Play in WDDM 1.2](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/plug-and-play--pnp--start-and-stop-cases)). The status is a
  plain error, not `STATUS_GRAPHICS_STALE_MODESET` (which says the mode was
  changed). In dxgkrnl (`DpiFdoStartAdapter`, read in 10.0.26100.10248),
  a failed DxgkDdiStartDevice goes to the common failure exit. That exit
  reports the device failed (`IoInvalidateDeviceState`) and calls no stop
  DDI: its "stop the adapter" flag is set only after the driver's start
  returned success. So dxgkrnl never asks maliwddm for a framebuffer it
  did not take. The failed start closes the record itself (`STOP`). GPU0's
  trace (`Device Parameters\maliwddm`) gets `Fail_Guard` and
  `Mt6789Guard` with the status.
- malikm's PrepareHardware fails with the same status before the
  resources are mapped or the lease is taken, and writes STOP as it
  releases the record. `Mt6789Guard` in GPU0's Device Parameters has the
  status.

## The probation

A start that goes through but leaves the panel dark hangs no step, so the
guard has nothing to go by, and maliwddm would start the same way at every
boot. So for a driver's first starts the device-round scripts set
`Mt6789Probation`, a `REG_DWORD` N of 1 or more, next to the override:

```
HKLM\SYSTEM\CurrentControlSet\Services\maliwddm\Parameters   (or malikm)
```

While it is there, each start reads `Mt6789ProbationBoots` (0 when it is not
there), writes it back one more, with its own build in
`Mt6789ProbationBuild`, flushes the key (`MtProbationCount`), and records
PROBATION. Only then comes the verdict, so a start that hangs or leaves the
panel dark has been counted. A start of maliwddm that fails before that, for
want of its resources or the panel's pins, touches nothing and is not
counted. The count is one build's: another build starts again at 1, so the
starts of an earlier driver do not use up those of the next. The start
whose count reaches N, or whose count could not be written, fails with
verdict 5, as a refused start fails: before the display is taken or the
GPU's power touched. With N = 3 the start right after the install (if
Windows starts the driver then) is 1 and the reboot 2; with the panel dark,
one or two restarts by hand bring Windows up on the basic display driver.

The scripts delete the three values once the screen has been seen to work
(`b-check.ps1`), when round B is undone (`b-recover.ps1`), and at the end
of round A. Without `Mt6789Probation` nothing is counted, and a count left
behind is not read. A refusal of the probation carries nothing: the next
start after the values are gone goes on. When a step hung as well, the
verdict is 1, which carries the step as always; an override is neither
used nor deleted at a start the probation refuses.

## Reading the verdict

`tools/mt6789-record.py` prints, under the record's header, what the next
start's guard will find. It prints `start guard: THE NEXT START REFUSES:
seq N <step> ...`, the build that hung, and how to override it, or `the next
start goes on`.
In a start's summary it prints `REFUSED BY THE START GUARD` or `started on
the override`, and for a start on probation `on probation: start B of N`
and, for the one it refused, `REFUSED BY THE PROBATION`. Read from an
offline `SYSTEM` hive, it also prints each control set's guard values:
`Mt6789Guard`, an override still set, and the probation's count with its
build.

## A start, as it should read

maliwddm, with the GPU on as the firmware leaves it:

```
W 0x01 START, 0x02 RESOURCES (V0 = 0xFF), 0x97 PANEL_ACPI (V0 = 0xFF), 0x72 GUARD (V3 = 0),
  0x09 MFGTOP_MAP, 0x03 SPM_FIND (V0 = 1), 0x04 SPM_QUERY, 0x05 SPM_ACQUIRE, 0xD0 DVFS_START,
  0x06 SPM_ENTER, 0x10..0x13 the survey, 0x3D TAKE_OVER, 0x2C..0x2E, 0x3C ACP_OFF, 0x2F ON_DONE,
  0x07 SPM_LEAVE, 0x50..0x57 the GPU, 0x74 GPU_TIME, 0x75 GPU_TIME_BASE, 0xC0 RPM_DECLARE,
  0x0A POST_DISPLAY, 0x0B POST_FB, 0x0C DFBI, 0x0D DFBI_FB (V0 = 0), 0x0E EDID,
  the display's (below), 0x80 PANEL_OPEN, 0x81 PANEL_PWM, 0x82 PANEL_DSI, 0x0F START_DONE
```

With the GPU found off, or on in another state, 0x20 to 0x2E come in place
of TAKE_OVER, after a CLEAR if something was on. The whole of the GPU comes
before the display is taken over: if it fails, the screen stays as the
firmware set it.

The display's, in this order: 0xA4 SCAN_MODE's BEGIN, 0xA0 SCAN_RESOURCES,
0xA1 SCAN_FIND, 0xA2 SCAN_CHECK (V0 = 0), 0xA3 SCAN_BUFFERS, 0xAF
SCAN_IOMMU (V0 = 4 with mtkvcu's lease, else 1), 0xAB COLOR_PATH, 0xAC
and 0xAD the colour blocks, 0xA6 SCAN_IRQ (only with GSIV 333), 0xA4
SCAN_MODE (V0 = 2); 0xA5 SCAN_LOCK within a second of the first vsync.
0x60 FIRST_JOB follows with the first work.

With DVFS on, OPP entries follow as the GPU gets work, then OPP_SUMMARY
entries; DVFS_STOP comes before the power-off at the stop.

A record that stops at a BEGIN entry names the step that hung, or at
SPM_ENTER's the sequence; one that stops elsewhere ran out of time before
the next flush (an entry that is not a BEGIN, a failure or the end of a
sequence is written but not flushed).
