# The MT6789 panel

maliwddm drives the T70 Pro's internal panel beyond scanout: Windows'
brightness, a brightness cap for thermal management, and the panel off and
on with the display (idle timeout, power button, cover, Modern Standby,
hibernation). The rest of GPU0 is in docs/MT6789-POWER.md; what each step
records is in docs/MT6789-RECORD.md (steps 0x80 to 0x96).

| File | |
|---|---|
| `drivers/maliwddm/panel_calc.h`, `panel_calc.c` | the curve, DISP_PWM0's values, the sequences; no WDK call, so `tests/panel-host` runs them |
| `drivers/maliwddm/panel_mt6789.c` | the Windows side: GPU0's resources, the connections, the interfaces, the DDI hooks |
| `tests/panel-host` | the host test, in CI |

## The hardware

The panel is a CYX CV101WU LH1038B (2240x1400, 302 x 188 mm) on eDP. DSI0
feeds a DSI-to-eDP bridge; the stock driver calls it IT6151, the chip is a
GSV1173 (its firmware updater is in the same driver), at address 0x58 on
I2C5. The panel has no DCS: nothing is sent over the DSI link to turn it
off or on, and the stock driver writes nothing to the bridge either. It is
all pins, the link and the PWM.

Sources, in the T70 Pro's `kernel_device_modules-6.12` (branch `t70pro`)
and the stock firmware's device tree:

| What | Where |
|---|---|
| power sequence | kernel `drivers/gpu/drm/panel/panel-along_cyx_cv101wu_lh1038b.c` (b11ed2d): `lcm_power_ctrl`, `jdi_prepare`, `jdi_enable`, `jdi_disable`, `jdi_unprepare` |
| bridge | kernel `drivers/gpu/drm/panel/lcm_it6151_edp.c`, `gsv1173_update.c` (ceaa72a): `get_edpic_info`, `DDCRead` |
| pins | DT `panel1@0` under `dsi@14013000` |
| backlight | DT `/mtk-leds/backlight`: `pwms = <&disp_pwm0 0 39385>`, `led-mode = 5`, max-brightness 255, max-hw-brightness 2047 |
| curve and cap | kernel `drivers/leds/leds-mtk.c` (cfebdf9): `brightness_maptolevel`, `mtk_set_hw_brightness`, `set_max_brightness`; kernel `drivers/leds/leds-mtk-pwm.c` |
| PWM registers | kernel `drivers/pwm/pwm-mtk-disp.c` (`mt6799_pwm_data`, which mt6789 uses): `mtk_disp_pwm_apply` |
| PWM clock | kernel `drivers/clk/mediatek/clk-mt6789.c`: `disp_pwm_sel` |
| thermal cap | kernel `drivers/thermal/mediatek/backlight_cooling.c`: percent = 100 - state, then `setMaxBrightness` |
| DSI ULPS | kernel `drivers/gpu/drm/mediatek/mediatek_v2/mtk_dsi.c`: `mtk_dsi_stop_vdo_mode`, `mtk_dsi_enter_ulps`, `mtk_dsi_exit_ulps` |
| LK's panel and DSI operations | Mu-Silicium `Silicon/MediaTek/MediaTekPkg/Library/FramebufferCoreLib/MtkPanelCore.c` and `MtkDsiCore.c` (ports of LK's own operations, which this follows for the DSI side; nothing in UEFI calls them today, see Conflicts) |

The panel's pins (all on `\_SB.GPO0`, active high):

| Role | Pin | DT property |
|---|---|---|
| edp_en | 37 | `edp_en-gpios` (bridge output enable) |
| edp_rst | 43 | `edp_rst-gpios` (bridge reset) |
| bl_power | 15 | `bl_power-gpios` (backlight power) |
| avdd | 3 | `avdd-gpios` |
| vdd18 | 155 | `vdd18-gpios` |
| vdd33 | 49 | `vdd33-gpios` |
| avee | 153 | `avee-gpios` |
| vdd12 | 36 | `vdd12-gpios` |

`reset-gpios` (85) is used only by a debug command in the stock driver
(`mtk_debug.c` LCM_RESET) and is left alone.

## Off and on

How far an off goes is the registry setting `PanelOffLevel` under the
driver's key, 1 by default, lowered to what GPU0 gives:

| Depth | Off does | Needs |
|---|---|---|
| 0 | DISP_PWM0 off | DISP_PWM0 |
| 1 | and edp_en, bl_power low | the two GpioIo connections |
| 2 | and the DSI link stopped, the rails off | all eight, and DSI0 streaming at the start |

Depth 2 stays opt-in pending a hardware trial. The bridge boots its
own firmware from flash. Its optional I2C connection is used for health
reads only. As in `mtk_output_dsi_enable`, the lanes reach LP-11 before
`drm_panel_prepare` releases the reset. They enter ULPS after unprepare.

Off (child `DxgkDdiSetPowerState` to D3), at depth 2, as `jdi_disable` and
`jdi_unprepare` order it:

| | Step | Wait after | Stock |
|---|---|---|---|
| 1 | DISP_PWM0 `EN` cleared | | `led_pwm_set` with 0: `pwm_disable` |
| 2 | edp_en 0 | 50 ms | `jdi_unprepare` |
| 3 | bl_power 0 | 10 ms | `jdi_unprepare` |
| 4 | Stop video, wait up to 50 ms for idle, clear VM start and high-speed transmission | 1 ms | `mtk_dsi_stop_vdo_mode` |
| 5 | edp_rst 0, vdd12 0, avee 0 | 10 ms | `lcm_power_ctrl(0)` |
| 6 | vdd33 0 | 5 ms | |
| 7 | vdd18 0 | 10 ms | |
| 8 | avdd 0, start the 510 ms rail timer | | |
| 9 | Enter ULPS, data lane then clock | 1 ms | LK operation 8 |

On, when both the child and adapter request D0

| | Step | Wait after | Stock |
|---|---|---|---|
| 1 | Wait for the remainder of the 510 ms gap since avdd went off | | `jdi_unprepare` |
| 2 | Check static timing, exit ULPS with wake-up period 179, reset the engine, verify LP-11 with video stopped | 1 ms during wake | `mtk_dsi_exit_ulps` |
| 3 | edp_rst 1 | 2 ms | `lcm_power_ctrl(1)` |
| 4 | avdd 1, vdd18 1, vdd33 1, avee 1, vdd12 1, edp_rst 0 | | |
| 5 | bl_power 1 | | `jdi_prepare` |
| 6 | Restore the video mode, enable high speed, start video and verify readback | 500 ms | LK operations 3 and 4, `jdi_enable` |
| 7 | edp_en 1 | | |
| 8 | DISP_PWM0 at the level Windows set | | |

At depth 1 an off is steps 1 to 3 and an on is bl_power 1, 500 ms, edp_en
1, the PWM; at depth 0 only the PWM.

Where this differs from the stock driver, and why:

- The PWM goes off first and on last. In Android the LED class does that
  around blank and unblank; here it is part of the sequence.
- The 510 ms at the end of `jdi_unprepare` is a gap before the next on,
  so an off returns at once.
- `jdi_enable`'s 500 ms is waited in the call, not in delayed work: a
  screen-on takes about half a second, as in Android.
- The MIPI TX PHY (0x11F60000) is not GPU0's: it stays powered, the lanes
  held in ULPS (LP-00) by DSI0's own PHY control registers, which is what
  the LK driver does before it powers the PHY down. The rest of the display
  pipeline (OVL, MMSYS) is not touched.
- The pins are written through GpioClx, never by mapping the GPIO block.

### When a step fails

Nothing is left half done. A sequence that fails goes back to where it
started, recorded as PANEL_UNWIND:

| Fails | Goes back to |
|---|---|
| edp_en or bl_power, off | restore the pins, hold the PWM off while power is down |
| the backlight's connections will not open, off | dark by the PWM alone (depth 0 for this off) |
| the rails' connections will not open, off | dark with the backlight off |
| DSI0 never idle, off | video back on, dark with the backlight off |
| DSI timing unreadable, on | keep the backlight off and retry on a later D0 |
| a rail, off | the rails on again, the link restarted, dark with the backlight off |
| a rail, the link or the backlight, on | off: backlight pins, link stopped, rails off |
| edp_en or bl_power, on at depth 1 | dark |

If the way back fails too the state is "broken": the next off or on then
runs every step, from wherever the pins are. Stop and removal turn the panel
on again before the connections close, also when the adapter is out of D0,
so Basic Display or the next start finds it lit; the pins keep their levels
after a close (`IoRestrictionNoneAndPreserve`).

DSI0's registers are read and written only while MMSYS passes its clock
(`MtdDsiClocked`). Without one they count as unreadable.

### Standby, the cover, hibernation

- The display going off for any reason reaches the driver as the child's
  D3: the idle timeout, the power button, Modern Standby entry, and the
  cover (LID0, PNP0C0D, makes Windows turn the display off; no lid DDI is
  needed). Windows takes no failure from `DxgkDdiSetPowerState`; a failed
  sequence is in the record.
- A child power-down turns the backlight off, and so does the adapter's
  own for a system transition. Not for a hibernation: Windows shows its
  progress after the adapter was told, and the driver "should not power down
  the display adapter"
  ([DxgkDdiSetPowerState](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/dispmprt/nc-dispmprt-dxgkddi_set_power_state)).
  Adapter-only idle keeps the current panel state too. Child power and
  brightness changes while the adapter is away take effect on D0.
- On adapter D0 after a system transition the driver reads the current
  PWM and DSI registers and keeps the rail timer. A hibernate request can
  be cancelled. The action alone tells us nothing about whether firmware ran.
- If DISP_PWM0 has no clock then (GPU0's `BLRD`, below), nothing is touched:
  what was asked is kept, PANEL_PWM and PANEL_POWER have
  `STATUS_DEVICE_NOT_READY`, and the next call, the child's or the stop's,
  tries again.
- If a previously streaming link has stopped or its settings changed,
  the driver checks the static video and PHY timing against the takeover
  snapshot, even at depth 0 or 1. It stops video before restoring changed
  fields, verifies readback and restarts video before lighting the panel.
  A shallow wake keeps the bridge rails up. A missing DSI resource leaves
  the PWM-only path available. Unreadable registers, a fully cleared timing
  bank or a failed restore keep the display dark for a later D0 retry.
  This path requires powered display clocks and PHY. It cannot recover
  loss of the whole display power domain.
- GPU runtime power is described in [MT6789-RUNTIME-POWER.md](MT6789-RUNTIME-POWER.md).
- CommitVidPn's `PathPowerTransition` is the display code's; presents
  complete while the panel is off.

### The bugcheck screen

[DxgkDdiSystemDisplayEnable](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/dispmprt/nc-dispmprt-dxgkddi_system_display_enable)
is to fail if the driver cannot power the display on. A lit panel needs
nothing. One that is dark by the PWM alone is lit with one write of the
level (`PnlBugcheck`). One with its backlight power or its rails off needs
the GPIO controller's driver and up to a second, and neither can be had in a
stopped system: the call fails.

## Brightness

`DXGK_BRIGHTNESS_INTERFACE_2` (and 1), levels 0 to 100. The level Windows
sets goes through the stock arithmetic:

1. brightness = (level x 255 + 50) / 100, at least 1. Windows' lowest level
   must stay visible; the stock driver's 0 is off.
2. `brightness_maptolevel`: hw = (2047 x brightness + 127) / 255.
3. `mtk_set_hw_brightness`: hw capped at cap% x 2047 / 100, at least 1,
   then the Teclast curve: 2047 / 15 + (hw x 79 + 50) / 100. 100% gives
   1753 of 2047.
4. `led_pwm_set`: duty = 39385 ns x hw / 2047.
5. `mtk_disp_pwm_apply`: high = duty x clock / (1e9 x (divider + 1)).

DISP_PWM0 is GPU0's memory range at 0x1100E000, found by address. GPU0's
`BLRD` says whether its mux and gates pass a clock, and is asked before the
first access at the start and in D0: without one the block does not answer
(Mu-Silicium's MtkDisplay asks the same, `BacklightClockReady`). Only
`CON_1`'s high width, the commit pulse and `EN` are written. The divider
(`CON_0`) and the period (`CON_1` [11:0]) the firmware left name the clock
in use, since each parent of `disp_pwm_sel` gives 39385 ns its own pair:

| Clock | Divider | Period |
|---|---|---|
| 26 MHz | 0 | 1023 |
| 104 MHz | 1 | 2047 |
| 130 MHz | 1 | 2559 |
| 65 MHz | 0 | 2559 |
| 16.25 MHz | 0 | 639 |

With a known pair the register values are the stock driver's to the bit.
With another, the period is kept and the duty set as its share of it. With
none (period 0) at initial takeover, the 26 MHz pair is written once.
If a later D0 finds a cleared period, the next enable restores the saved
divider and period. A valid new pair is adopted. The level the firmware
left is Windows' default level, for AC and DC alike.

Changes ramp over 8 steps of 15 ms (as backlight.c does on the RK3576)
unless Windows turns smoothing off. Upstream's Rockchip backlight code
finds no resource on the MT6789 and stays off. Battery saver's dimming is
Windows' own; the stock battery manager's 70% cap below 20% charge is not
copied.

## The thermal cap

maliwddm answers `GUID_THERMAL_COOLING_INTERFACE` for the adapter
(`QUERY_INTERFACE.DeviceUid` = `DISPLAY_ADAPTER_HW_ID`). Windows' thermal
manager queries it for every device listed in a thermal zone's `_TZD`,
and calls `PassiveCooling` with a percentage when the zone passes its
`_PSV`: 100 is no limit. The percentage is the cap of step 3 above, as the
stock backlight cooler's `setMaxBrightness`. At 0% the backlight stays at
the lowest level, not off: Windows asks that the minimum stay visible.
Each change is recorded (PANEL_CAP).

How the WoA thermal side drives it: the skin zone SKN0 lists GPU0 in its
`_TZD`. The zone's passive algorithm (`_TC1`, `_TC2`, `_TSP`) then sets
one percentage for everything in it, the CPUs of `_PSL` and the backlight
alike; a device in several zones gets the lowest, so GPU0 belongs in one
zone only. The zone's `_DSM` function 1 (minimum throttle) can keep the
percentage from going below a floor, for the CPUs and the backlight
together.

The other route Windows offers, a monitor device in `_TZD` whose
throttling monitor.sys applies through the brightness interface, needs an
ACPI child device for the panel under GPU0 and leaves the curve and the
100-nit floor to monitor.sys. It is not used.

## What ACPI gives

In Silicium-ACPI's `Platforms/Teclast/t70pro/DSDT.asl`:

- `\_SB.GPU0` lists DISP_PWM0, DSI0 and the eight pins as `GpioIo`
  connections to GPO0 (`IoRestrictionNoneAndPreserve`: a closed pin keeps its
  last level). `PNLG` returns their pin numbers in the order of the list, by
  which the driver tells the connections apart. The start fails unless all
  eight are there (`MwPanelCheckAcpi`); they are opened when the display
  first goes off.
- `SKN0` lists GPU0 in its `_TZD`, for the cap, and no other zone does.
- `I2C5` is there, but GPU0 lists no connection to the bridge. Only the
  bridge's chip number and firmware version would be read through one, at the
  start and after each on (PANEL_BRIDGE). To have them, add to GPU0's `_CRS`
  (stock `i2c@11017000`, 400 kHz):

  ```asl
  I2cSerialBusV2 (0x58, ControllerInitiated, 400000,
      AddressingMode7Bit, "\\_SB.I2C5", 0, ResourceConsumer, , Exclusive, )
  ```

### Conflicts

- No other device in the DSDT has pins 3, 15, 36, 37, 43, 49, 153 or 155 as
  a resource. The other GPIO users are LID0's hall sensor (0), the charger
  interrupt (12), the touch interrupt (9), USB0's charger pins (48, 86),
  the SD card detect (7) and HXT0's reset (152, read through an
  OperationRegion).
- Some AML reads the GPIO block's registers directly, and none of it
  writes a panel pin. USB0's UGIO reads the DIR and DOUT registers of
  bank 1 and MODE 0x360, which cover pins 36, 37, 43 and 49. HXT0's HTGP
  reads MODE 0x430, which covers 153 and 155.
- Pin 15 is also the enable pin of the stock DT's `rt5133@18` on I2C5,
  which is disabled in the stock firmware. Nothing in Windows drives it.
- LK lights the panel, not UEFI. GpioPlatformDxe installs the panel-board
  protocol, but only tests call it, and it returns EFI_ABORTED after
  ExitBootServices. The one UEFI writer of a panel pin is charger mode
  (DeviceBootManagerLib, ChargerMode.c), which drives pin 15 in a loop
  that ends only in a cold reset or a shutdown, so Windows never starts
  after it. Pin 152 is only leased and read in UEFI, by the touch probe
  and HimaxTouchDxe, and both stop at ExitBootServices.
- I2C5 has no other user (rt5133 disabled). The bridge's firmware updater
  (registers 0x2D, 0x22, 0x2C, 0x30, 0x40, 0x80, 0x2F) is never written.
- DSI0 is shared with the display code, which uses `DSI_INTEN` for
  frame-done and clears that bit and the underrun's in `DSI_INTSTA`: this
  code only reads `DSI_INTSTA`. While the panel is off at depth 2 the link
  sends no frames.

## Tested on the host, and only on the tablet

`make -C tests/panel-host run` (in CI) checks:

- the curve against values worked from the stock drivers' arithmetic, at
  every clock, with and without a cap; that it rises with the level, falls
  with the cap and is never dark; PnlPercentOf as its inverse;
- the stock (divider, period) of each clock, and telling them apart from
  what the firmware left;
- DISP_PWM0's writes, in order, to the bit, the bits outside the fields
  kept, `CON_0` written once and only when the firmware left nothing;
- `PNLG`'s pin list, with a pin twice or not the panel's refused;
- the exact order and waits of an off and an on at each depth, the 510 ms
  gap, the record entries;
- a failure at every pin write of an off and of an on, a pin that keeps
  failing, connections that will not open, a DSI engine that stays busy, a
  link that does not restart, and a return from a system transition with the
  link up or down: after each sequence the model's pins, link and backlight
  are what the state says, and the next sequences work;
- a hibernation, the adapter or the monitor told first: the panel lit until
  the power goes unless the monitor was turned off, and found again after;
- DISP_PWM0 or DSI0 without its clock in D0: nothing written, and lit once
  the clock is there;
- the bugcheck's light in every state: lit, lit by one write, or refused
  with nothing touched.

Only the tablet can show:

- that GPU0's connection resources reach the driver in dxgkrnl's
  translated resource list, and that the resource hub opens them;
- what MtkGpio does to a pin when an output connection opens (the driver
  opens them only while the panel is dark);
- DISP_PWM0's clock and whether its pad is muxed to the PWM: the first
  PANEL_PWM entry shows what `BLRD` said and what the firmware left;
- whether that clock, DSI0's and the link are there at once in D0 after a
  sleep and a hibernation (PANEL_PWM, PANEL_FOUND, PANEL_POWER);
- whether the lanes in ULPS and back bring the picture back without
  restarting the rest of the pipeline, and how long the bridge takes;
- whether the touch controller (HXT0) shares the panel's rails, which a
  depth 2 off turns off;
- the brightness Windows shows against the stock one, and the cap from a
  real skin temperature.
