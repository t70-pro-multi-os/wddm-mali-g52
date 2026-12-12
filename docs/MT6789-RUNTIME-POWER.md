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
| `drivers/maliwddm/command.c` | `MwCommandGpuQuiesce` and `MwCommandGpuRelease`, the held queue in `Kick`, `SyncReset` while held |

The power-off and power-on themselves are the ones a stop and a start use:
`MkGpuCoresOff` and `MtPowerOff`, `MtPowerOn` and `MkGpuInit`, through
SPM0's MFG lease ([MT6789-POWER.md](MT6789-POWER.md)).

## The component

One component, the GPU:

| | |
|---|---|
| Index | 0 |
| ComponentType | `DXGK_POWER_COMPONENT_ENGINE`, NodeIndex 0 (the job manager) |
| Name | "Mali-G57 MC2 job manager" |
| ComponentGuid | {F01AE6C0-703B-41C0-A0C5-937FF36F3427} |
| States | F0 (powered), F1 (cores, MFG0 to MFG3, clocks and both rails off) |
| Flags | DriverCompletesFStateTransition |
| Providers | none |

DriverCompletesFStateTransition is set because the F-state DDI can come at
DISPATCH_LEVEL and SPM0's lease works only at PASSIVE_LEVEL
(`drivers/common/MfgPowerInterface.h`). The DDI hands the request to a
worker thread, and the worker calls `DxgkCbCompleteFStateTransition` when
the GPU is where F-state says. TransitionTo_F0_OnDx is not set: D3 can
come in F1, and the driver handles that (below). NoDebounce is not set:
PoFx's debounce is wanted.

Not declared, and why:

- A monitor or monitor-refresh component. Nothing asks one of an internal
  panel. The panel's off and on already follow the child's SetPowerState
  ([MT6789-PANEL.md](MT6789-PANEL.md)), and a second path would race it.
  A refresh component needs a panel with self-refresh; this one is a DSI
  video-mode panel behind an eDP bridge. With no PEP for the GPU there are
  no constraints for it to report.
- A component for the copy node. The copy node exists only in WDDM 2.x
  probe builds, and its paging work is done on the CPU (`drivers/maliwddm/wddm2x.c`).
- A D3-transition component. It is not documented.

## The numbers

| Number | Value | Source |
|---|---|---|
| F1 TransitionLatency | 5 ms (50000 in 100 ns units) | The power-on's fixed delays are 892 us (`tests/mt6789-host`'s model of `MtPowerOn` counts them). A cold power-on also makes 22 PMIC reads and 4 writes, each a PRM transaction through Mu-Silicium's MtkSpm (PmicPrm.c, polls 10 us apart). At about 0.1 ms each that is 2.6 ms. Add the MMIO, `MkGpuInit` and the worker waking, and round up. |
| Hold-off | 100 ms | The stock kbase's autosuspend delay, `KBASE_PLATFORM_SUSPEND_DELAY` in the stock kernel's `platform/mt6789/mali_kbase_config_mt6789.c`. The MT6789 build does not override it. |
| Break-even | 30 ms | An off and an on cost about 2 mJ of CPU time. The GPU idle but powered leaks 71 mW (`GPU_LEAKAGE_POWER` in the stock kernel's `gpufreq_mt6789.h`). 2 mJ / 71 mW is about 28 ms. |
| F1 ResidencyRequirement | 130 ms (1300000 in 100 ns units) | The hold-off plus the break-even: the GPU stays on for the first 100 ms of F1. |
| F0 NominalPower | 284000 uW | The stock power model (`__gpufreq_get_dyn_pgpu` in the stock kernel's gpufreq_mt6789.c) at the fixed point, 390 MHz and 675 mV: 977 mW x 35 / 100 x (79 / 100) squared, with the stock integer steps. That gives 213 mW dynamic. Add 71 mW leakage. |
| F1 NominalPower | 0 | Rails off. |
| Retry | 10 ms | An off refused because work is in flight is tried again. |

The WDDM 1.3 FState test in the HLK wants a measured F1 to F0 time of at
most 110% of the declared latency. Each F0 slower than the declared 5 ms is
counted, and recorded at counts 1, 2, 4, 8 and so on (RPM_SLOW).

## The transitions

| Event | What happens |
|---|---|
| F1 | Completed at once. The GPU stays on. |
| F1 for 100 ms, in D0 | Off: inside the interrupt's lock and MmuLock the GPU is marked not ready (`MkGpuStop`) and submissions are held (`GpuHeld`). This is refused while a chain runs or anything is queued, and retried in 10 ms. Then `MkGpuCoresOff`, then `MtPowerOff`. |
| F0, GPU on | Completed at once. |
| F0, GPU off, in D0 | `MtPowerOn`, `MkGpuInit`, the queue released, then completed. |
| A submission, GPU off | Held. `Kick` asks the DPC to wake the worker, which powers the GPU on as for F0 if the work still waits by then. A submission with no GPU work completes as before. |
| A preemption request, GPU off | Answered at once: nothing held has run. |
| D3 | The same off, without the refusal: dxgkrnl has the node idle. |
| D0 | On if the component is in F0 or work is queued. In F1 it stays off. |
| A reset (TDR) while held | No bringup: the GPU is off or half way. The power-on starts it from reset anyway. RPM_TDR is recorded. |
| The stop | The worker ends first. A request it had not run is completed, then the stop powers the GPU off as before. |

What always holds, and what `tests/fstate-host` checks after every event:

- The GPU is marked not ready, inside the interrupt's lock and MmuLock,
  before its cores go down. Nothing reads its registers after that until
  `MkGpuInit` has run on a powered GPU.
- Nothing is left half on after a failed step. A power-on that fails is
  undone by `MtPowerOn` itself. If `MkGpuInit` fails, the cores and domains
  are taken down here. Either way the GPU is lost, as after a failed start,
  and submissions complete without running. An off that fails part way
  leaves the GPU held. The next power-on surveys the registers and clears
  what is left first.
- Every request is completed exactly once.
- A reset never brings up a held GPU.
- In D0 with the component in F0, the GPU is on unless it is lost.

## Threads and locks

- `MwSetPowerComponentFState` (DISPATCH_LEVEL or below) stores the request
  under a spin lock and signals the worker. Without a worker (before the
  start, after the stop, `RuntimePower` 0) it completes the request inline.
- The worker runs at priority 16 (`LOW_REALTIME_PRIORITY`), PASSIVE_LEVEL.
  It holds a mutex while the state machine runs. SetPowerState and the
  stop take the same mutex. It calls `DxgkCbCompleteFStateTransition`
  after letting the mutex go.
- The F-state DDIs are not serialized with `DxgkDdiResetFromTimeout`.
  `SyncReset` and the quiesce both run inside the interrupt's lock, and the
  reset leaves a held GPU alone.
- `MwPowerRuntimeControlRequest` answers dxgkrnl's
  PREPARE_TO_START, STARTED and STOPPED notices with success and records
  each one. Anything else is `STATUS_NOT_SUPPORTED`: no PEP knows this GPU.

## The record

The steps are listed in [MT6789-RECORD.md](MT6789-RECORD.md) (0xC0 to
0xCA).

At PASSIVE_LEVEL every record entry rewrites the 16 KB ring in the
registry, and BEGIN entries, failures and the ends of the sequences also
flush the hive. A power-on writes about 40 entries, and an off about 20.
Recording every idle period that way would add hive flushes to each F0,
keep the disk busy while the system tries to idle, and wrap the ring within
a dozen cycles. So:

- In full, step by step, as at a start:
  - the first two offs and the first two ons of each start
  - every D3 and D0
  - every transition after a failure
  - with `RuntimePowerTrace` 1, everything
- Quiet otherwise. The worker thread's successful entries are dropped and
  counted (`MT_REC.Quiet`), and `MwLog` writes nothing from it. What is
  still written:
  - RPM_OFF and RPM_ON at counts 1, 2, 4, 8 and so on
  - RPM_F, RPM_WAKE, RPM_BUSY and RPM_SLOW at their own powers of two
  - every failure
  The first job after a quiet power-on is not recorded again.

The start guard ([MT6789-RECORD.md](MT6789-RECORD.md#the-start-guard))
reads the sequence steps the record holds:

- A hang in a transition recorded in full leaves its BEGIN as the newest
  sequence entry, so the next start is refused, as for a hang in a start.
- A refused start never declares runtime power, so no runtime power-on
  runs without the guard's verdict. The override's one try runs it as
  usual.
- A quiet transition writes no BEGIN entries, so a hang in one is not seen
  by the guard. A hang that repeats shows in the transitions recorded in
  full: the start's own power-on, the first two runtime offs and ons, each
  D-state change. One that comes only now and then does not stop the next
  boot. For a round that has to catch it, set `RuntimePowerTrace` 1.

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
adapter: idle, hold-off, off, submission, on; F0 inside the hold-off; a slow
F0; a failure at every step of the off and the on; D3 and D0 in each
F-state; a reset inside every step; the stop with a request pending; the
record's detail and summary entries. Then a random run of 400000 events
with the invariants above checked after each.

## What only the tablet can show

- Whether dxgkrnl on this build accepts the start with runtime power
  declared, at interface 1.3 and at 2.x, and calls
  `DxgkDdiPowerRuntimeControlRequest` as expected.
- Whether PoFx asks for F0 before every submission. RPM_WAKE counts the
  submissions that found the GPU off without one.
- How long PoFx waits, after the node goes idle, before it asks for F1.
  Together with the 100 ms hold-off that sets how often the GPU cycles.
- The real F0 time against the declared 5 ms (RPM_ON's microseconds,
  RPM_SLOW). It is set mostly by the PMIC transactions through PRM.
- Whether D3 comes in F1, and how D0 follows.
- What the quiet record leaves out in practice, and how often the
  summaries come.
- The power saved. Only the stock model's numbers are behind the declared
  values.
