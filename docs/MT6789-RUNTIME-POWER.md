# The MT6789 GPU's runtime power (maliwddm)

maliwddm powers the GPU off whenever it is idle, not only when the adapter
leaves D0. That is WDDM runtime power management: the adapter declares
power components with F-states, dxgkrnl decides when each is idle, and the
power framework (PoFx) asks the driver for F1 (off) and for F0 (on) again
before the component is used. The deepest Modern Standby state needs the
GPU off while the screen is on and nothing renders.

The code:

| File | What |
|---|---|
| `drivers/maliwddm/fstate_calc.h` | the design, the numbers, the state machine's interface |
| `drivers/maliwddm/fstate_calc.c` | the state machine; no WDK call, so `tests/fstate-host` runs it on Linux |
| `drivers/maliwddm/fstate_mt6789.c` | what dxgkrnl is told, the two DDIs, the worker thread, the adapter's steps |
| `drivers/maliwddm/command.c` | `MwCommandGpuQuiesce` and `MwCommandGpuRelease`, the held queue in `Kick`, `SyncReset` while held, `MwCommandGpuRecover` |

The power-off and power-on themselves are the ones a stop and a start use:
`MkGpuCoresOff` and `MtPowerOff`, `MtPowerOn` and `MkGpuInit`, through
SPM0's MFG lease ([MT6789-POWER.md](MT6789-POWER.md)). Between uses
`MtPowerOff` leaves both rails on. The next power-on then needs nothing of
the PMIC, so a PMIC transfer that is refused cannot cost a frame. The
rails go off in D3 and at the stop.

## Runtime power components

The first component is the GPU engine.

| | |
|---|---|
| Index | 0 |
| ComponentType | `DXGK_POWER_COMPONENT_ENGINE`, NodeIndex 0 (the job manager) |
| Name | "Mali-G57 MC2 job manager" |
| ComponentGuid | {F01AE6C0-703B-41C0-A0C5-937FF36F3427} |
| States | F0 (powered), F1 (caches cleaned, cores, MFG0 to MFG3 and the clocks off; both rails on) |
| Flags | DriverCompletesFStateTransition |
| Providers | none |

DriverCompletesFStateTransition is set because the F-state DDI can come at
DISPATCH_LEVEL and SPM0's lease works only at PASSIVE_LEVEL
(`drivers/common/MfgPowerInterface.h`). The DDI hands the request to a
worker thread, and the worker calls `DxgkCbCompleteFStateTransition` when
the GPU is where the F-state says, or cannot be brought there. The call
must come in every case: without it
[deadlocks might occur](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/nc-d3dkmddi-dxgkcb_completefstatetransition),
and no new request comes. TransitionTo_F0_OnDx is not set: D3 can
come in F1, and the driver handles that (below). NoDebounce is not set:
PoFx's debounce is wanted.

### Internal monitor

The full MT6789 display adapter also reports component 1. It maps
`DXGK_POWER_COMPONENT_MONITOR` to VidPN target 0, the same ID that
`MwQueryChildRelations` reports. Its GUID is
`{A5DC61F6-C6AB-4FAE-905A-60246F8B3334}`. The monitor has only F0 and
no GPU provider dependency. The backlight and GPIOs still follow the
child's SetPowerState. No separate monitor F-state worker touches them.
Its power draw is unmeasured, so it reports `PO_FX_UNKNOWN_POWER`.
The DSI panel cannot self-refresh. `MONITOR_REFRESH` would require that
capability. Render-only builds keep the engine alone.

Build 67 recorded 55 adapter-only D3/D0 pairs in a retained interval of
about 180 seconds while the child stayed lit. A D0 handoff must output
black until Windows restores visibility. On an otherwise static desktop
the display may still be active when the engine is idle. The separate
mapping lets dxgkrnl track display idleness independently of the engine.
The ARM64 test replays the black interval and verifies the descriptors.
It cannot predict the real Windows power manager's D3 decisions.
For hardware validation compare `PANEL_POWER`, `SCAN_POWER`, and
`SCAN_VISIBILITY` during screen-on idle and actual sleep.

- [Runtime component mappings](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/ns-d3dkmddi-_dxgk_power_runtime_component)
- [Monitor and monitor-refresh components](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmddi/ne-d3dkmddi-_dxgk_power_component_type)
- [WDDM visibility on D0](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/plug-and-play--pnp--start-and-stop-cases)
- [Idle state power](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/ns-wdm-_po_fx_component_idle_state)

### Other components

- A component for the copy node. The copy node exists only in WDDM 2.x
  probe builds, and its paging work is done on the CPU (`drivers/maliwddm/wddm2x.c`).
- A D3-transition component. It is not documented.

## The numbers

| Number | Value | Source |
|---|---|---|
| F1 TransitionLatency | 5 ms (50000 in 100 ns units) | An upper limit, not a measurement. The fixed waits of a power-on over the kept rails are 452 us (`tests/mt6789-host` counts them), and it makes no PMIC transfer. Add the register accesses, `MkGpuInit` (the GPU's reset, its cores and L2) and the worker waking. The tablet's own time is in RPM_ON. |
| Hold-off | 10 ms | The stock kbase's: 25 ticks (`DEFAULT_PM_POWEROFF_TICK_SHADER`, `platform/mt6789/Kbuild:35`) of 400 us (`mali_kbase_config_defaults.h:111`). The tablet's own module sets the same two numbers (`mali_kbase_mt6789_a16w_jm.ko`, `kbase_pm_state_machine_init`, `.text+0x36fb4`). The 100 ms of `KBASE_PLATFORM_SUSPEND_DELAY` (`mali_kbase_config_mt6789.c:53`) do not count here. Only the runtime-PM callbacks use them, and those need the property `sleep-mode-enable` (`:512-549`), which the tablet's device tree does not have. |
| Break-even | 30 ms | An estimate. An off and an on cost about 2 mJ of CPU time when the PMIC's transfers are part of them, so less now. The GPU idle but powered leaks 71 mW (`GPU_LEAKAGE_POWER` in the stock kernel's `gpufreq_mt6789.h`). 2 mJ / 71 mW is about 28 ms. |
| F1 ResidencyRequirement | 40 ms (400000 in 100 ns units) | The hold-off plus the break-even: the GPU stays on for the first 10 ms of F1. |
| F0 NominalPower | 284000 uW | The stock power model (`__gpufreq_get_dyn_pgpu` in the stock kernel's gpufreq_mt6789.c) at the fixed point, 390 MHz and 675 mV: 977 mW x 35 / 100 x (79 / 100) squared, with the stock integer steps. That gives 213 mW dynamic. Add 71 mW leakage. |
| F1 NominalPower | 0 | The domains are off. The stock model has no number for the rails without a load. Only F0's has to be other than 0 (`d3dkmddi.h`, `DXGK_POWER_RUNTIME_STATE`). |
| Retry | 10 ms | An off refused because work is in flight is tried again. |

The WDDM 1.3 FState test in the HLK wants a measured F1 to F0 time of at
most 110% of the declared latency. Each F0 slower than the declared 5 ms is
counted, and recorded at counts 1, 2, 4, 8 and so on (RPM_SLOW).

D0 is another matter: there the rails come back too, with 24 PMIC
transfers and the two rails' enable times
([MT6789-POWER.md](MT6789-POWER.md)). No F-state's latency covers that.

## The transitions

| Event | What happens |
|---|---|
| F1 | Completed at once. The GPU stays on. |
| F1 for 10 ms, in D0 | Off: inside the interrupt's lock and MmuLock the GPU is marked not ready (`MkGpuStop`) and submissions are held (`GpuHeld`). This is refused while a chain runs or anything is queued, and tried again in 10 ms. Then `MkGpuCoresOff`, then `MtPowerOff` with the rails kept. |
| F0, GPU on | Completed at once. |
| F0, GPU off, in D0 | `MtPowerOn`, `MkGpuInit`, the queue released, then completed. |
| A submission, GPU off | Held. `Kick` asks the DPC to wake the worker, which powers the GPU on as for F0 if the work still waits by then. A submission with no GPU work completes as before. |
| A preemption request, GPU off | Answered at once: nothing held has run. |
| D3 | The same off, without the refusal (dxgkrnl has the node idle), and the rails with it. With the GPU already off in F1, the rails alone. |
| D0 | On if the component is in F0 or work is queued. In F1 it stays off, rails included, until it is needed. |
| A reset (TDR, or after a fault), GPU on | Done at PASSIVE_LEVEL by the DDI's thread or the worker. Submissions are held until it ends. If the GPU does not come back, its power is taken off (reason 6 in RPM_OFF) and the next use powers it on again. |
| A reset (TDR) while held | No bringup: the GPU is off or half way. The power-on starts it from reset anyway. RPM_TDR is recorded. |
| The stop | The worker ends first. A request it had not run is completed, then the stop powers the GPU off as before, the rails too. |

### When a step fails

A failure takes the GPU away for as long as it lasts, not until the next
boot. That is how the stock driver does it: `pm_callback_power_on_nolock`
logs "GPU fail to power on" and returns, and the next use asks again
(`mali_kbase_config_mt6789.c:150`).

- A power-on that fails is undone by `MtPowerOn` itself. If `MkGpuInit`
  fails, the cores, the domains and the rails are taken down here. An F0
  that asked for it is completed all the same.
- What waits goes on waiting, and every later use tries again: an F0, D0, a
  submission. One refused step then costs a retry and no frame.
- If nothing asks again, dxgkrnl's timeout comes for the work that waits
  and empties the queue. If the next power-on fails too, what waits
  completes without running, and so does what comes, until a power-on
  succeeds. So a GPU that stays away costs one timeout and not one after
  another: Windows stops with a blue screen on
  [the sixth within a minute](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/timeout-detection-and-recovery).
- An off that fails part way leaves the GPU off as far as it got. The next
  power-on surveys the registers and clears what is left first.
- A lease SPM0 no longer honours (an off it could not confirm) ends the
  tries: submissions complete without running until the next start.

What always holds, and what `tests/fstate-host` checks after every event:

- The GPU is marked not ready, inside the interrupt's lock and MmuLock,
  before its cores go down. Nothing reads its registers after that until
  `MkGpuInit` has run on a powered GPU.
- Nothing is left half on after a failed step.
- Every request is completed exactly once, whatever failed.
- A reset never brings up a held GPU.
- In D0 with the component in F0, the GPU is on unless its last power-on
  failed.
- In D0 work waits only after a power-on that failed, and only until a
  reset has come for it.

## Threads and locks

- `MwSetPowerComponentFState` (DISPATCH_LEVEL or below) stores the request
  under a spin lock and signals the worker. Without a worker (before the
  start, after the stop, `RuntimePower` 0) it completes the request inline.
- The worker runs at priority 16 (`LOW_REALTIME_PRIORITY`), PASSIVE_LEVEL.
  It holds a mutex while the state machine runs. SetPowerState and the
  stop take the same mutex. It calls `DxgkCbCompleteFStateTransition`
  after letting the mutex go.
- A reset (`MwResetFromTimeout`, `MwResetEngine`, or the worker's after a
  fault) runs between `MwFsRecoveryBegin` and `MwFsRecoveryEnd`: no lock is
  held while the GPU resets, and F-states, D-states and the stop wait until
  it is over. `SyncReset` and the quiesce both run inside the interrupt's
  lock, so each sees the GPU either on or held.
- `MwPowerRuntimeControlRequest` answers dxgkrnl's
  PREPARE_TO_START, STARTED and STOPPED notices with success and records
  each one. Anything else is `STATUS_NOT_SUPPORTED`: no PEP knows this GPU.

## The record

The steps are listed in [MT6789-RECORD.md](MT6789-RECORD.md) (0xC0 to
0xCA).

Writing the ring to the disk takes tens of milliseconds and up to seconds
on the tablet's card, and dxgkrnl waits for the F0, the D-state and the
reset calls. So once the start is done a work item writes the ring, and
none of these calls waits for it
([When an entry reaches the disk](MT6789-RECORD.md#when-an-entry-reaches-the-disk)).
The one exception is below: the BEGIN of the first transitions.

A power-on makes about 40 entries and an off about 20. Recording every idle
period that way would wrap the ring within a dozen cycles and keep the disk
busy while the system tries to idle. So:

- In full, step by step, as at a start:
  - the first four transitions between uses of each start: two offs and
    two ons
  - the first four D-state changes of each start, counted apart
  - the same numbers again after a first failure
  - with `RuntimePowerTrace` 1, everything
- Otherwise the worker thread's entries that succeeded are dropped and
  counted (`MT_REC.Quieted`), and `MwLog` writes nothing from it. While the
  same transition goes on failing, its failing steps are dropped too: the
  first failure has them. What is still written:
  - RPM_OFF and RPM_ON at counts 1, 2, 4, 8 and so on, and in a row of
    failures at its 1st, 2nd, 4th and so on
  - RPM_F, RPM_WAKE, RPM_BUSY and RPM_SLOW at their own powers of two
  The first job after a quiet power-on is not recorded again.

The start guard ([MT6789-RECORD.md](MT6789-RECORD.md#the-start-guard))
reads the sequence steps the record holds:

- The BEGIN of an off or an on between uses that is recorded in full is on
  the disk before the GPU is touched. A hang in it is then the newest
  sequence entry, and the next start is refused, as for a hang in a start.
  These are the first transitions the hardware goes through, and only
  their F0 waits for the disk.
- A refused start never declares runtime power, so no runtime power-on
  runs without the guard's verdict. The override's one try runs it as
  usual.
- A quiet transition writes no BEGIN, so the guard does not see a hang in
  one. A hang that repeats shows in the first ones. One that comes only now
  and then does not stop the next boot. For a round that has to catch it,
  set `RuntimePowerTrace` 1.
- D3, D0 and a reset wait for no disk, so a hang in one may leave no
  BEGIN. The next boot does not repeat it by itself.

RPM_STOP at the stop counts the offs, the ons, the longest F0 and the
entries left out.

## Settings

Under Device Parameters, read once at the start
([SETTINGS.md](SETTINGS.md)):

| Name | Default | Meaning |
|---|---|---|
| `RuntimePower` | 1 | 0: no runtime power management is declared. The GPU goes off only outside D0, as before. |
| `RuntimePowerTrace` | 0 | 1: every transition in full in the record. |

## What the host tests show

`tests/fstate-host` (CI) runs `fstate_calc.c` against a model of the
adapter:

- idle, hold-off, off, submission, on; F0 inside the hold-off; a slow F0
- a failure at every step of the off and of the on, once and for good
- a GPU that stays away, and one that comes back
- a reset that does not bring the GPU back, and a reset inside every step
- D3 and D0 in each F-state, with the rails
- the stop with a request pending
- the record's detail and summary entries

Then a random run of 400000 events with the rules above checked after each.

`tests/mt6789-host` runs the power sequences themselves over the kept rails
(no PMIC transfer, 452 us of fixed waits) and what the record writes when:
nothing of a transition reaches the disk between its BEGIN and its end.

None of this is proof on the tablet.

## What only the tablet can show

- Whether dxgkrnl on this build accepts the start with runtime power
  declared, at interface 1.3 and at 2.x, and calls
  `DxgkDdiPowerRuntimeControlRequest` as expected.
- Whether PoFx asks for F0 before every submission. RPM_WAKE counts the
  submissions that found the GPU off without one.
- How long PoFx waits, after the node goes idle, before it asks for F1.
  Together with the 10 ms hold-off that sets how often the GPU cycles.
- The real F0 time against the declared 5 ms (RPM_ON's microseconds,
  RPM_SLOW).
- Whether D3 comes in F1, and how D0 follows.
- What the quiet record leaves out in practice, and how often the
  summaries come.
- The power saved. Only the stock model's numbers are behind the declared
  values.
