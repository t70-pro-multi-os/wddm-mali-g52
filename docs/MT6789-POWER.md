# Powering the Mali-G57 on the T70 Pro

The upstream driver expects the firmware to power the GPU (as edk2-rk3576
does for the RK3576). On the T70 Pro the firmware does not: Mu-Silicium's
`GpuPowerDxe` only surveys what the preloader left and records it at
`0x43F7F500`, and GPU0's `_STA` is always present. The Windows driver
powers the GPU itself, through the SoC power driver, in the stock order,
and records every step (`MT6789-RECORD.md`, linked below).

The code is shared by both drivers:

| File | |
|---|---|
| `drivers/common/mt6789_power.c` | the sequences, against an access interface (no WDK call) |
| `drivers/common/mt6789_calc.c` | the operating table, PLL arithmetic, resources by address, framebuffer checks, the record ring |
| `drivers/common/mt6789_host.c` | the Windows side: SPM0's lease, MFG_TOP's mapping, the record in the registry |
| `drivers/common/MfgPowerInterface.h` | SPM0's interface, copied unchanged from Mu-Silicium `Windows/MtkSpm` |
| `drivers/maliwddm/mt6789.c`, `drivers/malikm/device.c` | where each driver starts, stops and changes power |
| `tests/mt6789-host` | the sequences against a model of the SoC, in CI |

See also [MT6789-RECORD.md](MT6789-RECORD.md) for the record.

## Who owns what

- **SPM0** (Mu-Silicium `MtkSpm`, ACPI `SPM0`, which GPU0 depends on with
  `_DEP`) owns SPM, INFRACFG_AO, TOPCKGEN, APMIXEDSYS and the PMIC. It
  publishes the MFG power interface on its device interface
  `GUID_DEVINTERFACE_MTK_MFG_POWER`: one lease (Acquire, Release), Enter
  and Leave around each sequence, Read32 and Write32 of the four regions
  (one dword access each, offsets up to `0xFFC`), and PmicRead16 and
  PmicWrite16 through its PMIC executor. The executor reads `0x28`, the
  rail registers below and their status and readback registers, writes only
  `0x1508` and `0x1BC8` bit 0 and `0x1526` and `0x1BF4` bits 6 to 0, and
  refuses a write that changes any other bit. An access outside the
  contract, or Leave with quarantine, poisons the lease: Enter and Release
  are refused until SPM0 restarts.
- **GPU0** lists the Mali's registers and MFG_TOP in its `_CRS` (and the
  display blocks, which this driver does not use yet). The driver takes
  each range by its address, never by its position, and maps MFG_TOP
  itself.
- **The driver** finds SPM0 by the device interface (exactly one), opens it
  for `FILE_READ_ATTRIBUTES` while it holds the lease, queries the
  interface (version 1, every function present) and takes the lease once
  per start. It never maps SPM, INFRACFG_AO, TOPCKGEN or APMIXEDSYS, and
  never calls the PMIC PRM broker directly.

When the GPU is powered:

| | maliwddm | malikm |
|---|---|---|
| Lease taken | first power-on | PrepareHardware |
| On | StartDevice, before MkGpuInit; SetPowerState(adapter, D0) if the GPU was up | D0Entry |
| Off | SetPowerState(adapter, D1 to D3); the stop | D0Exit; a D0Entry that fails |
| Lease given back | the end of the stop, or RemoveDevice after a failed start | ReleaseHardware |
| A power-on that fails | the GPU stays off, the adapter displays without it | D0Entry fails |

Before the power domains go off the GPU is marked not ready inside the
interrupt's lock (maliwddm) or the device lock (malikm), so no ISR, job
poll or page-table flush reads its registers, and its shader cores, tiler
and L2 are powered down (`MkGpuCoresOff`).

## Sources

No tablet was available while this was written. Every value was checked
against stock sources instead of the hardware:

- **DT**: the T70 Pro's own effective stock device tree (sha256
  `a3dd45e2...`): `/soc/mali@13000000`, `/soc/gpufreq`, `/soc/opp-table0`,
  the MT6366 regulators.
- **SRC**: MediaTek's MT6789 kernel sources (adomerle/android_kernel_mediatek_mt6789,
  `alps-mp-s0.mp1`): `gpufreq_mt6789.[ch]`, `clk-mt6789.c`,
  `clk-mt6789-mfgcfg.c`, `clk-pll.c`, `clk-mux.c`, `mt6358-regulator.c`.
- **KO**: the T70's own `mtk_gpufreq_mt6789.ko`, from the stock package
  `T70Pro(G3D1)_Android 16_V1.08_20260803_ROW_SZ` (`super.img`,
  `vendor_dlkm_a`), disassembled. Its sha256 (`62806856...`) and that of
  `mali_kbase_mt6789_a16w_jm.ko` (`3b5a27d7...`) equal the ones read from
  the tablet's own `vendor_dlkm`, so it is the installed build. Where KO and
  SRC differ, the driver follows KO.
- Mu-Silicium's `MtkMali` (`Mfg.c`) and `GpuPowerDxe`, which run the same
  sequence; where they differ from KO, KO wins.

## Where the T70 module differs from MediaTek's source

| | SRC | KO (T70 V1.08) | This driver |
|---|---|---|---|
| Rail order at power on | `vsram_gpu`, then `vgpu` | `vgpu`, then `vsram_gpu` | KO |
| Way enable `INFRA_BCRM +0x4C` [12:11] | written at power on and off | not written | KO |
| `mfg_pll_sel` to MFGPLL | one `clk_set_parent` | `clk_set_parent`, then `CLK_CFG_4` bit 18 checked and retried with 10 us waits | KO |
| BG3D gate | before `mfg_pll_sel` | after `mfg_pll_sel` | KO |
| GPU timestamp `MFG_TOP +0x130` = 3 | separate function | right after the clocks, inside power on | KO |
| Operating table | 45 points, 1100 MHz 850 mV to 390 MHz 625 mV | same 45 frequencies and post-dividers, up to 50 mV more: 1100 MHz 900 mV to 390 MHz 675 mV, `vsram_gpu` 750 mV at the bottom | KO, one row |

Identical in SRC and KO: the MFG0 to MFG3 sequence (`PWR_CON` `0x308` to
`0x314`, status `0x16C`/`0x170` bits 2 to 5, 10 us polls, 100 us before
`PWR_CLK_DIS`), the MFG1 bus protection, the `mfg_ref_sel` gate between
MFG1 and MFG2, and the `MFG_TOP` writes. The DT operating table
(`/soc/opp-table0`) equals KO's.

## Addresses

| Item | Address | Reached through |
|---|---|---|
| GPU registers | `0x13000000`, 0x4000 | GPU0 `_CRS` |
| MFG_TOP | `0x13FBF000`, 0x1000 | GPU0 `_CRS`, mapped by the driver |
| Interrupts GPU, MMU, JOB | GSIV 428, 429, 430 (stock SPI 396 to 398), level high | GPU0 `_CRS` |
| SPM | `0x10006000`: `PWR_STATUS +0x16C`, `_2ND +0x170`, `MFG0..3_PWR_CON +0x308..0x314` | the lease, region 0 |
| INFRACFG_AO | `0x10001000`: bus protect `+0x2A0/0x2A4/0x228`, `_1 +0x2A8/0x2AC/0x258`, `_2 +0x714/0x718/0x724` | the lease, region 1 |
| TOPCKGEN | `0x10000000`: `CLK_CFG_4 +0x50` (set `+0x54`, clear `+0x58`) | the lease, region 2 |
| APMIXEDSYS | `0x1000C000`: `MFGPLL_CON0 +0x268`, `CON1 +0x26C`, `CON3 +0x274`; `MAINPLL_CON0 +0x340`, `CON3 +0x34C` read only | the lease, region 3 |
| PMIC (MT6366) | rails below | the lease's PMIC calls |

GPU0's ranges are told apart by address only (`MtResPick`): a range is
taken if it starts at a known address and is at least the block's length.
Without the Mali's or MFG_TOP's range, or with either twice, the start
fails and the record says what was found. Upstream's "first memory
resource is the GPU, second is the backlight PWM" is not used on the
MT6789: the second range is MFG_TOP.

## Clocks

| Item | SRC |
|---|---|
| `mfg_ref_sel` | `CLK_CFG_4` [17:16] parent, gate bit 23 |
| `mfg_pll_sel` | `CLK_CFG_4` bit 18: 1 `mfgpll_ck`, 0 `mfg_ref_ck` |
| MFGPLL | enable `CON0` bit 0, power `CON3` bit 0, isolation `CON3` bit 1, post-divider `CON1` [26:24], PCW `CON1` [21:0], change bit 31; F = PCW x 26 MHz / 2^14 / 2^posdiv |
| BG3D gate | `MFG_TOP` status `+0x0`, set `+0x4`, clear `+0x8`, bit 0 |
| PLL enable order | `clk-pll.c mtk_pll_prepare`: CON3 power on, 1 us, isolation off, 1 us, CON0 enable, 20 us |

`mfg_ref_sel` is never reparented, so no `CLK_CFG_UPDATE` write is made
(Linux `clk-mux.c` writes the update bit on enable only after a reparent).
Its parent is left as it is; one other than the 26 MHz crystal needs
MAINPLL running, which is checked (`MAINPLL_CON0` and `CON3`) and never
changed.

## Rails (MT6366, driven as MT6358)

| Rail | Enable | Status | Selector | Readback | Delay | Step |
|---|---|---|---|---|---|---|
| `vgpu` (buck) | `0x1508` bit 0 | `0x1520` bit 0 | `0x1526` [6:0] | `0x1526` [6:0] | 200 us | 6.25 mV from 0.5 V |
| `vsram_gpu` (LDO) | `0x1BC8` bit 0 | `0x1BE4` bit 0 | `0x1BF4` [6:0] | `0x1BE2` [14:8] | 240 us | 6.25 mV from 0.5 V |

The chip id 0x66 bypass list in `mt6358-regulator.c` names only camera rails
and `vldo28`, so the GPU rails are the MT6358 ones. Neither rail is always
on in the stock DT.

## The operating point

One point, KO's opp44: 390 MHz (MFGPLL post-divider 4, PCW `0xF0000`,
`CON1` `0x020F0000`), `vgpu` 675 mV (selector 28), `vsram_gpu` 750 mV
(selector 40). Nothing changes it while the GPU runs; the stock driver's
DVFS (which moves the frequency by hopping MFGPLL) is not done. A voltage
outside the table is never written: the selectors come from that row, the
row is checked against the table before anything is touched, and the host
model refuses any other value.

## Power on

`MtPowerOn`, with the lease entered:

1. **Survey**: both status registers, the four `PWR_CON`, the three bus
   protection status registers, `CLK_CFG_4`, MFGPLL, both rails. If anything
   of the GPU's is on (a domain, a control bit, the ref gate, the mux, the
   PLL, a rail) it is all turned off first with the power-off below
   (record step CLEAR).
2. **Rail selectors** for both rails, while both are off, bits outside
   [6:0] kept, read back.
3. **`vgpu` on**, then **`vsram_gpu` on** (KO's order): enable, the
   regulator's delay, the status bit, then the readback equal to the
   selector.
4. **MFG0**, then **MFG1**: `PWR_ON`, `PWR_ON_2ND`, both status bits, 100 us,
   clear `PWR_CLK_DIS`, clear `PWR_ISO`, set `PWR_RST_B`, clear `SRAM_PDN`,
   `SRAM_PDN_ACK` clear. A domain is started only with its parents on and
   itself off.
5. **MFG1's bus protection released**: `0x80` to `+0x718`, `0x600000` to
   `+0x2A4`, `0x60` to `+0x718`, `0x200000` to `+0x2AC`, then all clear in
   `+0x258`, `+0x228`, `+0x724`.
6. **`mfg_ref_sel` gate on**.
7. **MFG2**, **MFG3** as in 4.
8. **MFGPLL rate**, with the PLL off and not selected: `CON1` post-divider
   and PCW written and read back, then the change bit, 20 us.
9. **MFGPLL on** (`mtk_pll_prepare`'s order) and read back.
10. **`mfg_pll_sel` to MFGPLL**, checked and set again up to six more times
    10 us apart (KO).
11. **BG3D gate on**.
12. **MFG_TOP**: `+0x20 |= 0x3C00000`, `+0xB0 &= ~0x600`, `+0xB4 |= 0x10`,
    `+0xB0` clear bit 8 and set bit 19, `+0x24 |= 1`, `+0xF60 |= 1`, each
    read back; then `+0x130 = 3`.

MFG_TOP is touched only from step 11 on, with every domain on, the ref gate
open, MFGPLL running and selected. Then the driver soft-resets the GPU and
reads `GPU_ID` (`MkGpuInit`).

If any step fails, everything is turned off again with the power-off below
(record step UNWIND) and the failed step's status is returned; the lease
stays usable.

## Power off

`MtPowerOff` works from whatever the registers show, so it also clears a
part-way state:

1. If MFG_TOP is reachable (every domain fully on, the ref gate open,
   MFGPLL running and selected): **bus idle** (`+0xB4 = 1`, `+0x170 = 3`,
   `+0x178` bit 2 set; the stock module waits without a limit), then **BG3D
   gate off**.
2. **`mfg_pll_sel` to `mfg_ref`**, **MFGPLL off** (enable, isolation on,
   power off).
3. **MFG3**, **MFG2**, then the **`mfg_ref_sel` gate off**, then MFG1 after
   its **bus protection** (`0x200000` to `+0x2A8`, `0x60` to `+0x714`,
   `0x600000` to `+0x2A0`, `0x80` to `+0x714`, each waited for), then
   **MFG0**. Each domain: `SRAM_PDN` and its ack, `PWR_ISO`, `PWR_CLK_DIS`,
   clear `PWR_RST_B`, `PWR_ON`, `PWR_ON_2ND`, both status bits clear. A
   domain is taken down only with its children off.
4. **`vsram_gpu` off**, then **`vgpu` off** only if `vsram_gpu` went.

It carries on past a gate, mux, PLL or rail step that fails. It stops
where going on could hang the SoC's bus: the bus not idling, bus
protection not taking, a domain not going off, or the state not readable.
Then the lease is left with quarantine (poisoned) and kept, and no further
sequence runs until SPM0 restarts.

A step that hangs the SoC outright leaves its BEGIN entry as the record's
last word on the sequences. The next start of either driver reads that
before it touches SPM0 or MFG_TOP, and does not run the sequence again
unless the override asks for one try
([MT6789-RECORD.md](MT6789-RECORD.md), "The start guard").

## Differences from the stock driver

- The stock driver waits up to 5 ms per step and carries on after a
  timeout. This driver stops at the first step that does not complete,
  records it and turns off what it turned on.
- One fixed operating point; no DVFS, no per-chip AVS or aging adjustment.
- The selectors are written before the rails are enabled, so `vsram_gpu`
  never runs below `vgpu`.
- `SRAM_PDN_ACK` is not part of a domain's "off" state (Mu-Silicium's
  `Mfg.c` counts it).
- MFG_TOP is never read with MFGPLL off (`Mfg.c` reads it while
  programming the rate).

## Checked on the host

`tests/mt6789-host` runs `mt6789_power.c` against a register-level model of
SPM, the bus protection, TOPCKGEN, MFGPLL, MAINPLL, MFG_TOP and the PMIC
with the executor's policy. The model refuses (and the test fails on) a
domain powered before its parent or with the rails off, a domain taken down
under a child or without isolation, clock off, reset and SRAM down, MFG1's
SRAM down or reset with its bus unprotected, MFG2 or MFG3 powered with the
ref gate closed or MFG1's bus protected, the mux moved to a stopped PLL,
the PLL rate changed while it runs, MFG_TOP touched unclocked, a rail
switched on outside the table or `vsram_gpu` on before `vgpu`, a rail
switched off under a domain, a selector changed while its rail is on, and a
PMIC write that changes bits outside the executor's mask. The test checks:

- the step order of power on and power off, from cold, from what the
  firmware leaves, from a GPU left on and from one left half on;
- every single access of power on and power off failing in turn (with each
  error status), and every point the hardware can stick at: nothing that
  was off is left on, the model sees no forbidden order, only the
  stop-class steps poison the lease, and after an ordinary failure the next
  off and on succeed;
- that each step that can hang is preceded by its BEGIN entry;
- the start guard on rings the sequences write through the model: a ring
  cut at each BEGIN refuses and names that step for either driver, the
  refusal holds for 300 boots after the BEGIN has left the ring, the
  override gives one try and is deleted first, a try that hangs elsewhere
  names the new step, and a clean start goes on.

## Still open

- Nothing of this has run on the tablet. The first start's record shows
  what the preloader leaves and how far the sequence gets.
- Whether dxgkrnl connects more than GPU0's first interrupt line. The ISR
  reads the job, MMU and GPU status on any line, and a timer polls the job
  status while work is in flight, so one line is enough.
- A domain the firmware left unpowered but with `SRAM_PDN` clear is taken
  down by the power-off before power-on; its SRAM ack never sets, so the
  sequence stops there and the lease is poisoned. The stock module would
  carry on. The first record shows whether the preloader leaves that state.
- `GpuPowerDxe` and `Mfg.c` disagree on a `CLK_CFG_UPDATE` write after
  ungating `mfg_ref_sel`; this driver follows Linux `clk-mux.c` and writes
  none. `REF_ON` records `CLK_CFG_4` before and after.
