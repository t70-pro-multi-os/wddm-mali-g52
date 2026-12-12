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
  GUARD) are also flushed to disk (`ZwFlushKey`) before the driver goes on.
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
| 0x04 | SPM_QUERY | both | interface size | interface version (2 with the hop, 1 without) | | |
| 0x05 | SPM_ACQUIRE | both | | | | |
| 0x06 | SPM_ENTER | both | 1 power on, 0 power off | | | |
| 0x06 | SPM_ENTER, status `STATUS_DEVICE_NOT_READY` | both | lease held | lease poisoned | | |
| 0x06 | SPM_ENTER, failed, V[0] = 2 | W | 2: for a change of the operating point | times refused in a row | lease held | lease poisoned |
| 0x07 | SPM_LEAVE | both | left poisoned | failed step | GPU clock, Hz | 1 power on, 0 power off |
| 0x08 | SPM_RELEASE | both | 1: not given back, the lease is poisoned | | | |
| 0x0F | START_DONE | W | GPU up | interrupt sources | child devices | GPU powered |
| 0x0F | START_DONE | K | GPU ready | interrupts connected | GPU powered | |
| 0x70 | DSTATE | W | from (`DEVICE_POWER_STATE`, 1 = D0) | to | GPU up | GPU powered |
| 0x70 | DSTATE | K | from (`WDF_POWER_DEVICE_STATE`, 1 = D0) | to | | |
| 0x71 | STOP | W | jobs done | jobs failed | GPU resets | |
| 0x71 | STOP | K | | | | |
| 0x72 | GUARD | both | the step the guard found | its Seq | its Writer \| Session << 8 | verdict (below) |

maliwddm takes the lease at the first power-on; malikm in PrepareHardware.
GUARD comes right after START, before anything of the GPU's power; its
status is `STATUS_SUCCESS` when the start goes on and
`STATUS_DEVICE_HARDWARE_ERROR` when the guard refused it.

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

The governor can change the row every 2 ms, and each entry made at
`PASSIVE_LEVEL` writes the 16 KiB value to the registry, so a start
records: DVFS_START; the first 32 changes (OPP) and the first 32 moves of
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
MFG_TOP or the GPU.

The scan goes from the newest entry back and stops at the first entry of
the sequences: the power steps 0x20 to 0x41 and the GPU's 0x50 to 0x60. A
BEGIN entry there means that step hung. Any other entry there means the
sequence came back that far, and nothing hung. A GUARD entry that refused
a start also stops the scan, and carries the step it refused on. So every
later start refuses too, also after the BEGIN itself has left the ring. A
GUARD entry that let its start go on is passed over, and so are slots
being written when the value was saved (Seq 0). Entries outside the
sequences (the start, the display, the lease, D-states, the stop) do not
count.

GUARD's V[3]:

| Verdict | | The start |
|---|---|---|
| 0 | nothing hung | goes on |
| 1 | a step hung, no override | fails |
| 2 | a step hung, the override was 1 and is deleted | goes on, once |
| 3 | a step hung, the override could not be deleted | fails |
| 4 | nothing hung; an override left set is deleted | goes on |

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

`tools/mt6789-record.py` prints, under the record's header, what the next
start's guard will find. It prints `start guard: THE NEXT START REFUSES:
seq N <step> ...` and how to override it, or `the next start goes on`.
In a start's summary it prints `REFUSED BY THE START GUARD` or `started on
the override`.

## A start, as it should read

maliwddm, the GPU coming up from what the firmware left:

```
W 0x01 START, 0x72 GUARD (V3 = 0), 0x02 RESOURCES (V0 = 0x1F), 0x0A POST_DISPLAY, 0x0B POST_FB,
  0x0C DFBI, 0x0D DFBI_FB (V0 = 0), 0x0E EDID,
  0x09 MFGTOP_MAP, 0x03 SPM_FIND (V0 = 1), 0x04 SPM_QUERY, 0x05 SPM_ACQUIRE,
  0xD0 DVFS_START, 0x06 SPM_ENTER, 0x10..0x13 the survey, 0x20..0x2E each
  step, 0x2F ON_DONE, 0x07 SPM_LEAVE, 0x50..0x57 the GPU, 0x0F START_DONE
```

With DVFS on, OPP entries follow as the GPU gets work, then OPP_SUMMARY
entries; DVFS_STOP comes before the power-off at the stop.

A record that stops at a BEGIN entry names the step that hung; one that
stops elsewhere ran out of time before the next flush (an entry made at
`PASSIVE_LEVEL` that is not a BEGIN, a failure or the end of a sequence is
written but not flushed).
