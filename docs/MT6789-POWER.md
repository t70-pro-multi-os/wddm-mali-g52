# Powering the Mali-G57 on the T70 Pro

The firmware turns the GPU on, at the stock table's lowest point:
Mu-Silicium's `GpuPowerDxe` (`T70_GPU_POWER_ON`, on by default) runs the
stock module's power-on at ReadyToBoot, checks `GPU_ID` and writes what it
found and what it left to a record at `0x43F7F500`. The Windows driver
takes the GPU over as it is when that is just what its own power-on would
leave, and otherwise turns it off and on again. From there it is the
driver's, through the SoC power driver, in the stock order, and every step
is recorded (`MT6789-RECORD.md`, linked below).

The code is shared by both drivers:

| File | |
|---|---|
| `drivers/common/mt6789_power.c` | the sequences and the operating point's changes, against an access interface (no WDK call) |
| `drivers/common/mt6789_calc.c` | the operating table, PLL arithmetic, the governor and the power model, resources by address, framebuffer checks, the record ring |
| `drivers/common/mt6789_host.c` | the Windows side: SPM0's lease, MFG_TOP's mapping, the record in the registry, DVFS's timer and worker |
| `drivers/common/MfgPowerInterface.h` | SPM0's interface, copied unchanged from Mu-Silicium `Windows/MtkSpm` (version 2, asked for below, is in `mt6789.h` until it is there) |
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
- **GPU0** lists the Mali's registers, MFG_TOP and the display's blocks in
  its `_CRS`. The driver takes each range by its address, never by its
  position, and maps MFG_TOP itself.
- **The driver** finds SPM0 by the device interface (exactly one), opens it
  for `FILE_READ_ATTRIBUTES` while it holds the lease, queries the
  interface (version 2 first, then 1; every function of the version
  present) and takes the lease once per start. Version 2, which DVFS
  needs, is not in SPM0 yet ("What SPM0 has to add"). It never maps SPM,
  INFRACFG_AO, TOPCKGEN or APMIXEDSYS, and never calls the PMIC PRM broker
  directly.

Enter holds SPM0's one hardware gate, which the radios', the camera's and
the codecs' power leases wait on too. So between Enter and Leave the record
stays in memory, but for a start on trial, which names the step that hangs
(MT6789-RECORD.md, "When an entry reaches the disk"), and between two uses of
the GPU the PMIC, whose transfers are the slowest part of a sequence, is not
asked at all.

When the GPU is powered:

| | maliwddm | malikm |
|---|---|---|
| Lease taken | StartDevice, after the resources and the guard | PrepareHardware |
| On | StartDevice, before the display is taken over; then at F0, at D0 and for a submission ([MT6789-RUNTIME-POWER.md](MT6789-RUNTIME-POWER.md)) | D0Entry |
| Off, the rails kept | F1, after 10 ms | |
| Off | SetPowerState(adapter, D1 to D3); the stop | D0Exit; a D0Entry that fails |
| Lease given back | the end of the stop, or of a start that failed | ReleaseHardware |
| A power-on that fails | at the start: the start fails and the basic display driver keeps the panel; later: tried again at the next use | D0Entry fails |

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
- **6.12**: MediaTek's `kernel_device_modules-6.12` for the MT6789, the
  tree the T70's kernel fork carries and the one the installed modules
  name in their paths: `gpufreq/v2_legacy/gpufreq_mt6789.[ch]` (its table
  equals KO's), `ged/src/ged_dvfs.c` and `ged/include/ged_global.h` (the
  governor), `clk/mediatek/clk-fhctl*.c` (frequency hopping). KO and the
  stock `fhctl.ko` were checked for the paths DVFS takes: KO calls
  `clk_set_rate` on `clk_fhctl` ("fail to hopping PCW"), and `fhctl.ko`
  carries the MCUPM method the DT selects.

## Where the T70 module differs from MediaTek's source

| | SRC | KO (T70 V1.08) | This driver |
|---|---|---|---|
| Rail order at power on | `vsram_gpu`, then `vgpu` | `vgpu`, then `vsram_gpu` | KO |
| Way enable `INFRA_BCRM +0x4C` [12:11] | written at power on and off | not written | KO |
| `mfg_pll_sel` to MFGPLL | one `clk_set_parent` | `clk_set_parent`, then `CLK_CFG_4` bit 18 checked and retried with 10 us waits | KO |
| BG3D gate | before `mfg_pll_sel` | after `mfg_pll_sel` | KO |
| GPU timestamp `MFG_TOP +0x130` = 3 | separate function | right after the clocks, inside power on | KO |
| Operating table | 45 points, 1100 MHz 850 mV to 390 MHz 625 mV | same 45 frequencies and post-dividers, up to 50 mV more: 1100 MHz 900 mV to 390 MHz 675 mV, `vsram_gpu` 750 mV at the bottom | KO, one row |
| Coherency port `INFRACFG_AO +0x290` bit 9 (`__gpufreq_init_acp`, "disable acp") | at the module's start, after its first power-on | the same (0x33e8 to 0x341c) | KO, looked at after every power-on |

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
| INFRACFG_AO | `0x10001000`: bus protect `+0x2A0/0x2A4/0x228`, `_1 +0x2A8/0x2AC/0x258`, `_2 +0x714/0x718/0x724`; the GPU's coherency port `+0x290`, off with bit 9 | the lease, region 1 |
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

The GPU starts at KO's opp44: 390 MHz (MFGPLL post-divider 4, PCW
`0xF0000`, `CON1` `0x020F0000`), `vgpu` 675 mV (selector 28), `vsram_gpu`
750 mV (selector 40). With DVFS off, the default, nothing changes it. With
DVFS on, the governor below moves it through the stock table. A voltage
outside the table is never written: the selectors come from a row, the
table is checked against the stock rules before DVFS starts
(`MtOppTableValid`), and the host model refuses any other value.

### The table

The stock table, 45 rows (KO, equal to 6.12's `gpufreq_mt6789.h` and to
the DT's `/soc/opp-table0`). `vsram_gpu` is `max(vgpu, 750 mV)`. The
post-divider is 2 from 962 MHz up and 4 below. `CON1` is what the driver
writes, the module's own PCW arithmetic (`__gpufreq_calculate_pcw`:
rounded to the nearest, as `clk-pll.c`); its rate is within 1 kHz of the
row. Model mW is the module's power model (`__gpufreq_get_dyn_pgpu`,
977 mW at 1100 MHz and 850 mV, scaling with f V^2), which the thermal cap
uses.

| Row | MHz | VGPU mV | VSRAM_GPU mV | Post-divider | `MFGPLL_CON1` | Model mW | Segment |
|---|---|---|---|---|---|---|---|
| 0 | 1100 | 900.00 | 900.00 | 2 | `0x01152762` | 1077 | MT6789T only |
| 1 | 1086 | 893.75 | 893.75 | 2 | `0x0114E276` | 1055 | MT6789T only |
| 2 | 1072 | 887.50 | 887.50 | 2 | `0x01149D8A` | 1025 | MT6789T only |
| 3 | 1058 | 881.25 | 881.25 | 2 | `0x0114589E` | 995 | MT6789T only |
| 4 | 1045 | 875.00 | 875.00 | 2 | `0x0114189E` | 965 | MT6789T only |
| 5 | 1031 | 868.75 | 868.75 | 2 | `0x0113D3B1` | 945 | MT6789T only |
| 6 | 1017 | 862.50 | 862.50 | 2 | `0x01138EC5` | 916 | MT6789T only |
| 7 | 1003 | 856.25 | 856.25 | 2 | `0x011349D9` | 889 | both, MT6789 top |
| 8 | 990 | 850.00 | 850.00 | 2 | `0x011309D9` | 879 | both |
| 9 | 976 | 843.75 | 843.75 | 2 | `0x0112C4EC` | 842 | both |
| 10 | 962 | 831.25 | 831.25 | 2 | `0x01128000` | 799 | both |
| 11 | 948 | 825.00 | 825.00 | 4 | `0x02247627` | 790 | both |
| 12 | 935 | 818.75 | 818.75 | 4 | `0x0223F627` | 765 | both |
| 13 | 921 | 812.50 | 812.50 | 4 | `0x02236C4F` | 731 | both |
| 14 | 907 | 806.25 | 806.25 | 4 | `0x0222E276` | 707 | both |
| 15 | 893 | 800.00 | 800.00 | 4 | `0x0222589E` | 699 | both |
| 16 | 880 | 793.75 | 793.75 | 4 | `0x0221D89E` | 676 | both |
| 17 | 868 | 787.50 | 787.50 | 4 | `0x02216276` | 645 | both |
| 18 | 857 | 781.25 | 781.25 | 4 | `0x0220F627` | 622 | both |
| 19 | 846 | 775.00 | 775.00 | 4 | `0x022089D9` | 614 | both |
| 20 | 835 | 768.75 | 768.75 | 4 | `0x02201D8A` | 593 | both |
| 21 | 823 | 762.50 | 762.50 | 4 | `0x021FA762` | 572 | both |
| 22 | 812 | 756.25 | 756.25 | 4 | `0x021F3B14` | 552 | both |
| 23 | 801 | 756.25 | 756.25 | 4 | `0x021ECEC5` | 544 | both |
| 24 | 790 | 750.00 | 750.00 | 4 | `0x021E6276` | 537 | both |
| 25 | 778 | 743.75 | 750.00 | 4 | `0x021DEC4F` | 517 | both |
| 26 | 767 | 737.50 | 750.00 | 4 | `0x021D8000` | 498 | both |
| 27 | 756 | 731.25 | 750.00 | 4 | `0x021D13B1` | 491 | both |
| 28 | 745 | 725.00 | 750.00 | 4 | `0x021CA762` | 472 | both |
| 29 | 733 | 718.75 | 750.00 | 4 | `0x021C313B` | 454 | both |
| 30 | 722 | 712.50 | 750.00 | 4 | `0x021BC4EC` | 437 | both |
| 31 | 711 | 706.25 | 750.00 | 4 | `0x021B589E` | 430 | both |
| 32 | 700 | 700.00 | 750.00 | 4 | `0x021AEC4F` | 413 | both |
| 33 | 674 | 700.00 | 750.00 | 4 | `0x0219EC4F` | 400 | both |
| 34 | 648 | 700.00 | 750.00 | 4 | `0x0218EC4F` | 381 | both |
| 35 | 622 | 693.75 | 750.00 | 4 | `0x0217EC4F` | 358 | both |
| 36 | 596 | 693.75 | 750.00 | 4 | `0x0216EC4F` | 346 | both |
| 37 | 570 | 693.75 | 750.00 | 4 | `0x0215EC4F` | 326 | both |
| 38 | 545 | 687.50 | 750.00 | 4 | `0x0214F627` | 306 | both |
| 39 | 519 | 687.50 | 750.00 | 4 | `0x0213F627` | 293 | both |
| 40 | 493 | 687.50 | 750.00 | 4 | `0x0212F627` | 275 | both |
| 41 | 467 | 681.25 | 750.00 | 4 | `0x0211F627` | 262 | both |
| 42 | 441 | 681.25 | 750.00 | 4 | `0x0210F627` | 250 | both |
| 43 | 415 | 681.25 | 750.00 | 4 | `0x020FF627` | 231 | both |
| 44 | 390 | 675.00 | 750.00 | 4 | `0x020F0000` | 213 | both, fixed point |

The chip's segment picks where the table starts
(`__gpufreq_init_segment_id`): 2 is MT6789T, rows 0 to 44; any other value
is MT6789, rows 7 to 44. When the segment cannot be read the module takes
its engineering segment, from row 0; this driver takes row 7 then, since
an MT6789 may not run row 0. The module also starts at row 7 when the
`gpufreq` node has `max_gpufreq_support_off` (read at 0x2d88 to 0x2de4,
used at 0x342c to 0x345c); the T70's node does not have it, nor the
`aging-load` and `mcl50-load` flags read beside it. The setting
`Mt6789DvfsTop` can only lower the top.

The module reads the segment as the low byte of its `efuse_segment_cell`,
offset `0x78` of the `mediatek,devinfo` nvmem provider. That provider
(`mtk-devinfo.c`) is not the efuse block: it reads offset R as word R / 4
of LK's `/chosen` `atag,devinfo`, so the segment is word 30. LK builds
that property (884 bytes: the count 220, then 220 words, little endian)
from a table of efuse addresses (stock LK, the table at `0x0b2100` filled
by the function at `0x0451f0`, the property written by the one at
`0x0707f0`); word 30 is one of its special entries, the low byte of efuse
`0x11C10050`. The raw efuse word at `0x11C10078` is word 78 and is not
the segment.

The driver reads the same words: the firmware republishes LK's
`atag,devinfo` unchanged, and GPU0's `DVIN` method returns it ("What the
firmware has to publish"). `MtDevinfoWord` checks the count against the
buffer and the stock provider's limit of 400 words; `MtDvfsTopFrom` takes
word 30. No `DVIN`, an empty buffer, a failed evaluation or a malformed
buffer all mean row 7, and DVFS_START records which (MT6789-RECORD.md).

The voltages are the table's as written. Stock lowers them per chip in two
ways, neither applied here (KO 0x36a4 to 0x3d50 and 0x3e68 to 0x3ea4):

- **AVS**. Three efuse words, `0x11C105C0`, `0x5C4` and `0x5C8`, calibrate
  rows 0, 32 and 44 (1100, 700 and 390 MHz). A word of 0 changes nothing.
  Bits 18 to 8 are the row's MHz and have to match it; the low byte times
  6.25 mV is the chip's `vgpu` there, taken only if it is not above the
  table's. An upper one that comes out below the next lower one is put
  12.5 mV above that, and capped again. The rows between lie on a straight
  line, rounded up to 6.25 mV, and `vsram_gpu` is `max(vgpu, 750 mV)`.
- **Aging**, only with the node's `aging-load`: 18.75 mV less for rows
  before 20, 12.5 mV for 20 to 35, 6.25 mV for 36 to 44.

Both only lower a voltage, so the table is the safe side of what stock
runs, at the cost of some power. The words are words 66, 67 and 68 of the
devinfo below (plain copies in LK's table), so AVS needs no other source
when it comes.

No Vcore or DVFSRC coupling: `gpufreq_mt6789.c`, GED and the kbase
platform make no `dvfsrc` or Vcore request for the GPU's rate (GED's
`gpu_bm` only sends the GPU's numbers to the QoS firmware for bandwidth
accounting). The GPU's rails are its own.

### How stock changes it

`__gpufreq_generic_commit_gpu`, followed step for step
(`MtPowerSetOpp`):

- Faster: the rails first, then the frequency. Slower: the frequency
  first, then the rails. So the rails always hold at least what the clock
  running needs.
- The rails move in springboard steps (`__gpufreq_set_springboard`): one
  step never puts `vsram_gpu` more than 200 mV above `vgpu`, nor below it.
  In each step `vsram_gpu` goes before `vgpu` on the way up and after it
  on the way down. A rail that does not move is not written (the
  regulator core skips a selector equal to the current one).
- After each step the longer of the two settle times (`vgpu`: rise
  dV/8 mV per us + 9 us, fall dV/4 + 9; `vsram_gpu`: + 8 instead of + 9),
  then each rail written is read back until it reads the new selector.
- The frequency moves by hopping MFGPLL: `clk_set_rate` on `clk_fhctl`,
  the PLL's DDS slewed to the new PCW with no relock and no mux change.
  Where the post-divider changes (rows 10 and 11), stock writes it after
  the hop on the way up and before it on the way down, then waits 20 us,
  so the clock never passes the faster of the two rows. The module parks
  `mfg_pll_sel` on the 26 MHz reference and relocks only in builds without
  FHCTL; the T70's does have it (DT `fhctl-supply`, method `fhctl-mcupm`),
  and the earlier fork's parking of the mux was not stock.
- Before anything is written the driver reads MFGPLL and both selectors:
  they have to be at the row it has. After the hop it reads `CON1` back:
  it has to be the new row's.

A failure stops the change where it is. By the order above the rails then
still hold at least the clock's row; the record says which part failed
(MT6789-RECORD.md, OPP) and where the rails and the clock are. DVFS stops
until the next start, the GPU keeps running there, and the next power-on
is at the fixed point.

### DVFS

The switch is the `Mt6789Dvfs` setting ([SETTINGS.md](SETTINGS.md)):

| Value | |
|---|---|
| 0, not set | the fixed point, as before DVFS. |
| 1 | DVFS. **The default** since SPM0 publishes version 2. Without it the run degrades to 2. |
| 2 | shadow: the governor runs on the real load and the record says what it would do (OPP entries marked shadow, the summaries); nothing is changed |

SPM0 publishes version 2 (the hop), so DVFS asked for runs for real and
the default in `mt6789.c` is `MT_DVFS_ON`. The safety nets stay: a change
that fails, a register that does not read back, or an opp fault turns DVFS
off for the rest of the start, and `Mt6789Dvfs=0` pins the fixed point.
The first tablet round on a version 2 provider is the round to watch: the
record's DVFS entries and the power and temperature under load are the
evidence for or against leaving it on (below, "Still open").

**The governor** is GED's loading-based policy, as it runs without frame
information (`ged_dvfs.c`, default step mode `0x103`):

- every 2 ms (`GED_DEFAULT_SLIDE_STRIDE_SIZE`) a sample: the share of the
  time a job chain ran. As kbase counts it on a job manager GPU: from a
  chain's start on a slot to its end (maliwddm's job path,
  `MwMt6789Load`).
- the load is the time-weighted mean of the last 8 ms
  (`GED_DEFAULT_SLIDE_WINDOW_SIZE`), newest first, the oldest sample cut
  to the window.
- with the margin 30 (`GED_DVFS_TIMER_BASED_DVFS_MARGIN`): up at 70%,
  down below 70% x the next row's rate / this row's (65 to 69%; the last
  row takes the row before's). Bounds 95 and 20.
- load 95% or more: three rows faster; below 20%: one row slower; at the
  up threshold or more: one row faster; at the down threshold or less:
  one row slower; kept within the fastest row allowed (the cap) and row
  44.

The timer is a high-resolution one at `DISPATCH_LEVEL`; a row it asks
for is changed by a worker thread at `PASSIVE_LEVEL` (real-time priority)
inside the lease. The timer runs only while the GPU is on, and stops at
idle once the GPU is at row 44 with an empty window; the next submission
starts it again. The row is kept across a power-off: the next power-on is
at it, as stock keeps its current point.

**The thermal cap**: Windows' passive cooling percentage is a threshold
"the device must not exceed": 100 no limit, 0 the lowest level, 50 the
heat "roughly halfway between" the two
([DEVICE_PASSIVE_COOLING](https://learn.microsoft.com/en-us/previous-versions/hh698270(v=vs.85))).
So it is a budget that share of the way from row 44's model power to the
top row's, and the cap is the fastest row within it (row 7's 889 mW and
row 44's 213 mW give 551 mW at 50%: row 23, 801 MHz, 544 mW). A faster
row is left at once. The entry is `MwMt6789GpuCap(A, Percent)`, at
`PASSIVE_LEVEL` as Windows calls `PassiveCooling` (the same page: the
mutex below and the lease need it). GPU0 has one cooling interface, which
the panel answers (MT6789-PANEL.md, "The thermal cap"), so the call is
its `PassiveCooling`'s to make: the zone that lists GPU0 in `_TZD` then
limits the backlight and the GPU together. A cap set before the first
power-on is kept for it.

**Entry points** for the rest of maliwddm (runtime power, thermal), all
small and usable from a `PASSIVE_LEVEL` worker that may itself be inside
a power-on or -off: `MwMt6789SetOpp(A, Row)`, `MwMt6789CurrentOpp(A)`
(any IRQL), `MwMt6789GpuCap(A, Percent)`. Power-on, power-off, changes and
the cap are serialised by one mutex in `MT_HOST` (`MtHostPowerOn` and
`MtHostPowerOff` take it too), and the governor's timer is stopped inside
the power-off before the GPU goes down.

malikm stays at the fixed point.

### What SPM0 has to add

The lease already gives the PMIC selector writes (`0x1526` and `0x1BF4`
bits 6 to 0, live, with their readback). Version 2 adds the MFGPLL hop.
The efuse words DVFS needs come from LK's devinfo instead ("What the
firmware has to publish").

MFGPLL's frequency hopping is in the FHCTL block,
`0x1000CE00` (APMIXEDSYS `+0xE00`): MFGPLL is hopper 6, its `CFG`,
`UPDNLMT`, `DDS`, `DVFS`, `MON` at `+0xEB4` to `+0xEC4`, and the block's
`HP_EN`, `CLK_CON`, `RST_CON`, `SLOPE0` and `SLOPE1` at `+0xE00` to
`+0xE14` are shared by every PLL. The DT's method is `fhctl-mcupm`: the
module asks MCUPM to hop (an IPI, `FH_DCTL_CMD_GENERAL_DFS`), and MCUPM
hops the CPU PLLs through the same shared registers. The lease reaches
those offsets, but a read-modify-write of `HP_EN` from the AP can lose
MCUPM's own, so the driver does not hop through `Write32`: the hop is
SPM0's, which owns APMIXEDSYS and can do it the way stock does (the MCUPM
IPI) or, with MCUPM known not to touch FHCTL under Windows, by the AP
flow (`clk-fhctl-ap.c`: DDS synced to the PCW, hopper enabled in `CFG`
and `HP_EN`, the new PCW with `DVFS` bit 31, `MON` polled until it reads
it, the PCW written back to `CON1`, `HP_EN` cleared).

The exact addition, a version 2 of the MFG power interface with a new
GUID. The provider and consumer use the same `MfgPowerInterface.h` layout.
The driver queries version 2 first, then version 1:

```c
/* Version 2: version 1, then the MFGPLL hop. */
static const GUID GUID_MTK_MFG_POWER_INTERFACE_V2 =
    {0x1feeb8e3,0x7008,0x4350,{0x9f,0x81,0x7d,0xbe,0x63,0xe1,0xd9,0xa9}};
#define MTK_MFG_POWER_INTERFACE_VERSION_2 2U
typedef struct {
    MTK_MFG_POWER_INTERFACE V1;     /* Header.Size = sizeof(V2), Version = 2 */
    NTSTATUS (NTAPI *MfgPllHop)(PVOID Context,ULONGLONG Token,ULONG Pcw);
} MTK_MFG_POWER_INTERFACE_V2;
```

- `MfgPllHop`: valid between Enter and Leave, at `PASSIVE_LEVEL`, with
  MFGPLL enabled. Moves MFGPLL's PCW to `Pcw` (bits 21 to 0) by hopping:
  no relock, `mfg_pll_sel`, `MFGPLL_CON0` and the post-divider in
  `MFGPLL_CON1` [26:24] untouched. Returns once `MFGPLL_CON1`'s PCW reads
  `Pcw` (the driver reads it back as well), within a bounded time (stock
  allows the slope `0x6003C97` and polls `MON`). `STATUS_INVALID_PARAMETER`
  for a PCW whose VCO at the current post-divider is outside 1.5 to
  3.8 GHz, or with MFGPLL off; this is an out-of-contract call and may
  poison the lease as other such calls do. Serialised against MCUPM's
  hopping.
- The PMIC: nothing new. The live selector writes `MtPowerSetOpp` makes
  are the ones the executor already allows; a rule that a write moves a
  selector by at most 200 mV (`MT_BUCK_DIFF_UV`), or keeps `0x1BF4` at or
  above `0x1526`, would match what the driver does and could be added.

Without version 2 nothing breaks: DVFS asked for runs as shadow, and the
record's DVFS_START says why (hop no).

### What the firmware has to publish

LK's `atag,devinfo`, unchanged: the firmware keeps LK's boot FDT (as
`MtkUsbPhyPlatform.c` reads it) and publishes the property's 884 bytes
once as `\_SB.DVIF`, a Buffer. GPU0 gets a method that returns it, or an
empty buffer when the firmware published none:

```asl
Method (DVIN, 0, Serialized)
{
    If (CondRefOf (\_SB.DVIF)) {
        Return (\_SB.DVIF)
    }
    Return (Buffer (Zero) {})
}
```

maliwddm evaluates `DVIN` once a start, right after it takes SPM0's lease
(`DvfsStart` in `mt6789.c`, the same way as `DFBI`), at most 1604 bytes
(400 words). Without it DVFS still starts, from row 7.

And `GpuPowerDxe`'s own record, 96 bytes at `0x43F7F500`, as GPU0's
`GPHD`, over the region its `_STA` reads:

```asl
Field (GPHR, DWordAcc, NoLock, Preserve) { GALL, 768 }
Method (GPHD, 0, NotSerialized) { Return (GALL) }
```

maliwddm takes the two rails from it (`MtFwGpuRails`: words `+0x44` and
`+0x48`, read by the firmware after its power-on; bit 31 on, bit 30 read,
the microvolts below) for its first power-on, and only when the record is
whole, was written with the power-on built in and says that the GPU
answered with its ID. Without `GPHD` the first power-on needs the PMIC's
answer, which SPM0 cannot give before Windows opens the PRM interface.

## Power on

`MtPowerOn`, with the lease entered:

1. **Survey**: both status registers, the four `PWR_CON`, the three bus
   protection status registers, `CLK_CFG_4`, MFGPLL, both rails.
   - Everything on just as steps 2 to 10 leave it (the domains, the bus
     released, the ref gate, the mux, MFGPLL at the row's `CON1`, both rails
     enabled, on and reading back the row's voltages): the GPU is **taken
     over** (record step TAKE_OVER) and the sequence goes on at step 11, as
     Linux's regulator core does with a rail it finds on
     (`drivers/regulator/core.c`, `_regulator_do_enable` is not called for
     one). The PMIC's answer for the rails can be missing: SPM0 reaches it
     through PRM, which Windows opens late in a boot. Then the firmware's
     own measurement (`GPHD`, above) stands in, as nothing has changed the
     rails since. Neither: the power-on fails with nothing touched.
   - Off, with the rails kept by the last power-off at this row: the PMIC is
     not asked, and the sequence starts at step 4.
   - Anything else of the GPU's on (a domain, a control bit, the ref gate,
     the mux, the PLL, a rail): all of it is turned off first with the
     power-off below (record step CLEAR).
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
13. **The coherency port off**: INFRACFG_AO `+0x290` bit 9 set if it is not,
    the other bits kept, read back (KO, `__gpufreq_init_acp`). The register
    stays as it is when the GPU goes off.

MFG_TOP is touched only from step 11 on, with every domain on, the ref gate
open, MFGPLL running and selected. Then the driver soft-resets the GPU and
reads `GPU_ID` (`MkGpuInit`).

If any step fails, everything is turned off again with the power-off below
(record step UNWIND) and the failed step's status is returned; the lease
stays usable.

The rails' 200 and 240 us (step 3) are waited, not stalled: a stall holds
the processor and is "typically" for
[less than 50 us](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-kestallexecutionprocessor).
A wait ends on a clock tick, up to 15.6 ms away, so the 100 us and less of
the other steps, which every wake-up of the GPU needs, stay stalls.

## Power off

`MtPowerOff` works from whatever the registers show, so it also clears a
part-way state. Between two uses of the GPU (F1, MT6789-RUNTIME-POWER.md)
it is asked to keep the rails and stops after step 3:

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
   domain is taken down only with its children off. One that has no power
   gives no ack, and none is waited for.
4. **`vsram_gpu` off**, then **`vgpu` off** only if `vsram_gpu` went. Kept on
   between uses, at their voltages, only when every step above worked and
   the rails are known to be at a row: put there or taken over by this
   driver, with no failed change since.

It carries on past a gate, mux, PLL or rail step that fails. It stops
where going on could hang the SoC's bus: the bus not idling, bus
protection not taking, a domain not going off, or the state not readable.
Then the lease is left with quarantine (poisoned) and kept, and no further
sequence runs until SPM0 restarts.

A hang of the SoC leaves a BEGIN entry as the record's last word on the
sequences: the step's own on a trial, else the one of SPM0's Enter. The next
start of either driver reads that before it touches SPM0 or MFG_TOP, and
does not run the sequence again, unless the override asks for one try or the
driver is another build
([MT6789-RECORD.md](MT6789-RECORD.md), "The start guard").

## Differences from the stock driver

- The stock driver waits up to 5 ms per step and carries on after a
  timeout. This driver stops at the first step that does not complete,
  records it and turns off what it turned on.
- DVFS defaults to on. It runs in shadow mode with SPM0 v1 and uses
  the frequency hop with SPM0 v2. An explicit Mt6789Dvfs=0 keeps the fixed
  point. There is no per-chip AVS or aging adjustment. Without the devinfo
  segment the fastest permitted row is 7.
- A failed change stops DVFS until the next start, at the row it reached;
  the stock module logs it and carries on.
- Between uses the rails stay on. The stock module turns them off at every
  power-off (`__gpufreq_power_control`); Linux's panfrost does not touch
  them in its runtime suspend (`panfrost_device_runtime_suspend`) and keeps
  this GPU's on while it is bound (`GPU_PM_SUPPLIES_FIRST`, this tablet's
  6.12 kernel). Here the two rails cost 24 to 26 PMIC transfers through SPM0
  and PRM at a power-on and 10 at a power-off, any of which can be refused
  while the PMIC has another user, and up to a clock tick each for their
  enable times. With the domains off only leakage draws from them. They go
  off with the adapter (D1 to D3) and at the stop.
- A GPU the firmware has turned on at the same point is taken over as it is,
  not turned off and on again.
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

- the step order of power on and power off, from cold, from what LK leaves,
  from a GPU left on and from one left half on;
- the take-over: a GPU on at the fixed point keeps running, with only the
  steps from the BG3D gate on; one that differs in any of 16 ways is turned
  off and on instead; with the PMIC not answering, the firmware's record
  decides, and without it nothing is touched;
- the rails kept between uses: no PMIC transfer at an off or an on, and off
  after a failure, after a failed change and at another row;
- the coherency port: written once, its other bits kept, and a write that
  does not take fails the power-on;
- a domain without power that still has `SRAM_PDN` clear is taken down
  without a wait for its SRAM;
- every single access of power on and power off failing in turn (with each
  error status), and every point the hardware can stick at: nothing that
  was off is left on, the model sees no forbidden order, only the
  stop-class steps poison the lease, and after an ordinary failure the next
  off and on succeed;
- that each step that can hang is preceded by its BEGIN entry;
- `mt6789_host.c` (`host.c`) on a small model of the kernel: SPM0 found,
  queried and leased, or the start's failure with nothing held; no registry
  write while SPM0's lease is entered; what is on the disk when the SoC
  hangs at any access of any sequence; no stall over 100 us and no wait
  shorter than asked, wherever the clock tick falls;
- the start guard on rings the sequences write through the model: a ring
  cut at each BEGIN refuses and names that step for either driver, the
  refusal holds for 300 boots after the BEGIN has left the ring, the
  override gives one try and is deleted first, a try that hangs elsewhere
  names the new step, and a clean start goes on.

For the operating point (`tests/mt6789-host/dvfs.c`) the model also
refuses, at every write while the GPU runs, a rail pair more than 200 mV
apart or `vsram_gpu` under `vgpu`, rails below what the running clock's
row needs, a PCW change through `CON1` and a hop with MFGPLL off or
outside its VCO range. The test checks:

- the table against the stock rules, the module's PCWs, springboards,
  settle times and power model, the segment's top row and the cap's
  lookup;
- the devinfo buffer: words by index as the stock provider reads them,
  the count against the buffer and the 400-word limit, the segment's low
  byte, every way of not having it (no `DVIN`, empty, failed, malformed)
  giving row 7, and `Mt6789DvfsTop` only lowering;
- the governor against GED's four cases at a row, the last row's
  threshold, the bounds, the window and its history, and the busy time
  across chains, including a reader that finds a writer in the middle;
- every change between two rows, for both segments (3469 changes), event
  for event against the stock commit written out on its own in the test
  from `gpufreq_mt6789.c` (selector writes, hop, post-divider, in order),
  with the stock settle times summed exactly, and the next power-on at the
  new row;
- refusals touching nothing: outside the table, above the top, without a
  hop, uncertain, the GPU off (the row kept for the next power-on), and
  the hardware not at the row the driver has;
- every single access of 13 representative changes failing, with and
  without the failing write taking effect (258 runs): no forbidden state,
  the PCW at one of the two rows, the failure recorded, no change after
  it, and the next power-off and power-on (at the fixed point) clean; a
  hop that says done and does not move, and a rail that does not read
  back, stop at the right part;
- the DVFS layer: the switch and its fallbacks, set_opp and its refusals,
  the cap with the GPU on and off, shadow mode touching nothing, the
  governor driving the changes from row 44 to the top and back through
  every row, the cap holding it, a failure turning DVFS off, and the
  records' limits and summaries;
- the decoder on a start with DVFS (`dvfs.bin`, `record-test.py`).

`verify-stock.py` runs the shipped `mtk_gpufreq_mt6789.ko` and this driver's
sequence on the same model and compares what they write;
`verify-start.py` runs the linked ARM64 driver from its start to its first
jobs, with `GpuPowerDxe` run before it.

## Still open

- Nothing of this has run on the tablet. The first start's record shows
  what the firmware leaves and how far the sequence gets.
- DVFS: only the tablet can show the chip's segment (devinfo word 30 as
  the firmware republishes it, and so whether rows 0 to 6 exist on it),
  whether MCUPM hops MFGPLL or leaves FHCTL to the
  AP under Windows (so how SPM0 implements the hop), what one change costs
  through SPM0's gate and the PMIC executor (each change enters the lease,
  and the governor can ask every 2 ms), the governor's decisions on real
  load (shadow mode first), each row's stability under load, and the GPU's
  temperature and power against the fixed point's. The thermal zone that
  lists GPU0 is the WoA thermal side's.
- Whether dxgkrnl connects more than GPU0's first interrupt line. The ISR
  reads the job, MMU and GPU status on any line, and a timer polls the job
  status while work is in flight, so one line is enough.
- How long a power-on takes on the tablet, through SPM0 and with the rails
  kept (RPM_ON's times), against the 5 ms declared to Windows.
