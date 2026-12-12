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
  with `BEGIN`, one whose status is a failure, and the end of each sequence
  (ON_DONE, OFF_DONE, UNWIND, CLEAR, GPU_READY, GPU_OFF, START_DONE, STOP,
  GUARD, PROBATION) are also flushed to disk (`ZwFlushKey`) before the
  driver goes on.
  So the step that hangs is on disk, and a sequence that came back is on
  disk as having come back: a record whose last entry of the sequences is
  a BEGIN means a hang there, which the start guard relies on.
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
| 0x02 | RESOURCES | both | found (1 Mali, 2 MFG_TOP, 4 OVL, 8 DSI, 0x10 DISP_PWM) | memory ranges | ranges at no known address | known ranges shorter than the block |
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
| 0x72 | GUARD | both | the step the guard found | its Seq | its Writer \| Session << 8 | verdict (below) |
| 0x73 | PROBATION | both | this start's count | the limit (`Mt6789Probation`) | | |

| 0x74 | GPU_TIME | W | `CNTFRQ_EL0` | `GPU_TIMESTAMP` ticks over a 2 ms window, the cycle counter running | `CNTVCT_EL0` ticks over the same window | across a 2 ms gap with the counter stopped, `GPU_TIMESTAMP` ticks less `CNTVCT_EL0` ticks (signed) |
| 0x75 | GPU_TIME_BASE | W | `GPU_TIMESTAMP` less `CNTVCT_EL0`, low | high | `QueryPerformanceFrequency` | `CNTVCT_EL0` ticks over the gap |

maliwddm takes the lease at the first power-on; malikm in PrepareHardware.
GPU_TIME and GPU_TIME_BASE come once the GPU is up, before START_DONE:
maliwddm's look at what `DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP_FREQUENCY`
(`CNTFRQ_EL0`) promises panvk. GPU_TIME's status is `MtGpuTimeCheck`'s:
`STATUS_SUCCESS` when the timestamp moved at the timer's rate (within 1%)
and kept up with it across the gap, so it is the system count; else
`STATUS_IO_TIMEOUT` (GPU_STATUS never showed the counter running),
`STATUS_DEVICE_NOT_READY` (the timestamp did not move, or with V[1..3] 0
the GPU was not up), `STATUS_DEVICE_CONFIGURATION_ERROR` (another rate) or
`STATUS_NOT_SUPPORTED` (a count of its own that stands still while the
counter is stopped). GUARD comes right after START, before anything of the GPU's power or the
display; its status is `STATUS_SUCCESS` when the start goes on and
`STATUS_DEVICE_HARDWARE_ERROR` when the guard refused it. PROBATION comes
between them while the driver is on probation (below); its status is that
of writing the count.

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

## The start guard

maliwddm starts at every boot, so a power sequence that hangs the SoC
would hang every boot after it too. Each driver's start therefore reads the
record first (`MtGuardScan`, on the ring as it was read back, before the
start's own entries) and decides (`MtGuardDecide`) before it touches SPM0,
MFG_TOP or the GPU.

The scan goes from the newest entry back and stops at the first entry of
the sequences: the power steps 0x20 to 0x41 and the GPU's 0x50 to 0x60. A
BEGIN entry there means that step hung. Any other entry there means the
sequence came back that far, and nothing hung. A GUARD entry that refused
a start also stops the scan, and carries the step it refused on. So every
later start refuses too, also after the BEGIN itself has left the ring. A
GUARD entry that let its start go on is passed over, and so are slots
being written when the value was saved (Seq 0), and a GUARD entry of the
probation's (verdict 5: nothing had hung). Entries outside the sequences
(the start, the display, the lease, D-states, the stop) do not count.

GUARD's V[3]:

| Verdict | | The start |
|---|---|---|
| 0 | nothing hung | goes on |
| 1 | a step hung, no override | fails |
| 2 | a step hung, the override was 1 and is deleted | goes on, once |
| 3 | a step hung, the override could not be deleted | fails |
| 4 | nothing hung; an override left set is deleted | goes on |
| 5 | nothing hung; the probation refuses | fails |

V[0] to V[2] name the step: the one that hung, or for a start that goes on
the newest that came back (0 when the ring has none).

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
  the basic display driver can go on using the display. The status is a
  plain error, not `STATUS_GRAPHICS_STALE_MODESET` (which says the mode was
  changed). In dxgkrnl (`DpiFdoStartAdapter`, read in 10.0.26100.10248),
  a failed DxgkDdiStartDevice goes to the common failure exit. That exit
  reports the device failed (`IoInvalidateDeviceState`) and calls no stop
  DDI: its "stop the adapter" flag is set only after the driver's start
  returned success. So dxgkrnl never asks maliwddm for a framebuffer it
  did not take. RemoveDevice then closes the record (`STOP`). GPU0's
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

While it is there, each start, right after START, reads
`Mt6789ProbationBoots` (0 when it is not there), writes it back one more
and flushes the key (`MtProbationCount`), and records PROBATION. Only then
comes the verdict, so a start that hangs or leaves the panel dark has been
counted. The start whose count reaches N, or whose count could not be
written, fails with verdict 5, as a refused start fails: before the
display is taken or the GPU's power touched. With N = 3 the start right
after the install (if Windows starts the driver then) is 1 and the reboot
2; with the panel dark, one or two restarts by hand bring Windows up on
the basic display driver.

The scripts delete both values once the screen has been seen to work
(`b-check.ps1`), when round B is undone (`b-recover.ps1`), and at the end
of round A. Without `Mt6789Probation` nothing is counted, and a count left
behind is not read. A refusal of the probation carries nothing: the next
start after the values are gone goes on. When a step hung as well, the
verdict is 1, which carries the step as always; an override is neither
used nor deleted at a start the probation refuses.

## Reading the verdict

`tools/mt6789-record.py` prints, under the record's header, what the next
start's guard will find. It prints `start guard: THE NEXT START REFUSES:
seq N <step> ...` and how to override it, or `the next start goes on`.
In a start's summary it prints `REFUSED BY THE START GUARD` or `started on
the override`, and for a start on probation `on probation: start B of N`
and, for the one it refused, `REFUSED BY THE PROBATION`. Read from an
offline `SYSTEM` hive, it also prints each control set's guard values:
`Mt6789Guard`, an override still set, and the probation's count.

## A start, as it should read

maliwddm, the GPU coming up from what the firmware left:

```
W 0x01 START, 0x72 GUARD (V3 = 0), 0x02 RESOURCES (V0 = 0x1F), 0x0A POST_DISPLAY, 0x0B POST_FB,
  0x0C DFBI, 0x0D DFBI_FB (V0 = 0), 0x0E EDID,
  0x09 MFGTOP_MAP, 0x03 SPM_FIND (V0 = 1), 0x04 SPM_QUERY, 0x05 SPM_ACQUIRE,
  0x06 SPM_ENTER, 0x10..0x13 the survey, 0x20..0x2E each step, 0x2F ON_DONE,
  0x07 SPM_LEAVE, 0x50..0x57 the GPU, 0x0F START_DONE
```

A record that stops at a BEGIN entry names the step that hung; one that
stops elsewhere ran out of time before the next flush (an entry made at
`PASSIVE_LEVEL` that is not a BEGIN, a failure or the end of a sequence is
written but not flushed).
