# Device round: malikm and maliwddm on the T70 Pro's GPU0

Scripts for the runs of the drivers on the MT6789 (docs:
[MT6789.md](../../docs/MT6789.md), [MT6789-POWER.md](../../docs/MT6789-POWER.md),
[MT6789-RECORD.md](../../docs/MT6789-RECORD.md)). Run these scripts from Windows PowerShell 5.1 or PowerShell 7.
Windows requests administrator approval when needed. Cancelling the request
stops the round before it changes the device.

```
powershell -NoProfile -ExecutionPolicy Bypass -File <bundle>\device-round\a-malikm.ps1
```

Every step prints its name and writes it to `round.log` before it runs
(written through to the disk), so a run that hangs the tablet still shows
which step it was in, and the driver's own record shows how far inside the
step it got. The results stay on the tablet, in `<bundle>\results`; they
are fetched from Ubuntu on the same tablet ("What to send back").

## What has to be there first

- The firmware with the MT6789 GPU0: `_DEP` on SPM0, every range of
  [MT6789.md](../../docs/MT6789.md) ("GPU0 in ACPI") in `_CRS`, `DFBI` and
  `EDID`; Mu-Silicium's MtkSpm running on SPM0. maliwddm fails before it takes
  the display when a range is missing, and malikm needs the first two.
- For round A no other package for GPU0 in the driver store: maliwddm,
  MtkDisplay (it outranks malikm) or the old MtkMali packages.
- Test signing on (the packages are test-signed).
- The bundle, one folder anywhere on the Windows volume (`C:\mali-round`,
  say, so that Ubuntu finds the results at one place):

| Folder | |
|---|---|
| `device-round` | these scripts |
| `malikm` | the signed malikm package (`malikm.inf`, `malikm.sys`, `malikm.cat`) |
| `tools\arm64` | `m3test.exe`, `m5test.exe`, `d3dprobe.exe`, `fl11test.exe`, `indirecttest.exe`, `emucheck.exe`, `gltri.exe`, `vkprobe.exe` |
| `tools\mesa` | Mesa's `libgallium_d3d10.dll` (Panfrost and softpipe), `triangle.exe`, `present.exe`, `copytest.exe`, `gsso.exe` |
| `tools\x64`, `tools\x86` | `emucheck.exe` and that architecture's `libgallium_d3d10.dll` |
| `tools\vcredist` | `vc_redist.arm64.exe`, installed by round A when the VC++ runtime is missing |
| `results` | made by the scripts: one folder per run and a zip of it |

## Order

| # | | Time | Then |
|---|---|---|---|
| 1 | `a-malikm.ps1`: the GPU alone, without the display. Optional | 5 to 10 min | `results\A-*.zip` is fetched from Ubuntu |
| 2 | `Install.cmd` of the signed graphics set (Mu-Silicium, `Windows/Setup/WoaUpdate/README.md`), then Restart | 2 min | wait for the screen |
| 3 | `b-check.ps1` | 5 to 10 min, then a question | `results\B-*.zip` is fetched from Ubuntu |
| - | `b-recover.ps1` | 1 min, then it restarts Windows | when the screen stayed dark, or round B is done |

## The probation

A new driver that starts without a hang but leaves the panel dark would
start the same way at every boot, and nobody at the tablet could run
anything. So what installs a driver puts it on probation before its first
start: `Mt6789Probation` = 3 under the driver's service key, by the graphics
set for each new maliwddm and by `a-malikm.ps1` for malikm (`-Probation N`
for another count, `-Probation 0` for none). Every start of the driver that
finds its resources counts itself, on the disk before it touches the GPU or
the display, and the third start is refused: the driver fails before it takes
the display, and Windows comes up on the basic display driver with the
picture the firmware set. The count is one build's; another build's first
start is start 1 again.
`b-check.ps1`, or the set's `Confirm-Graphics.cmd`, deletes the probation once
the person at the tablet has said the screen works; `b-recover.ps1` and the
end of round A delete it too
([MT6789-RECORD.md](../../docs/MT6789-RECORD.md), "The probation").

## Round A: `a-malikm.ps1`

malikm alone on GPU0. Nothing is installed when a check fails (exit 2).
Round A does not touch the display: the screen stays as it is throughout.

| Step | What it shows |
|---|---|
| driver packages | every package of ours or for GPU0, with oemN, DriverVer and CatalogFile; stops on another driver for GPU0 |
| GPU0, resources, SPM0 | the firmware's GPU0 is there with the Mali (`0x13000000`) and MFG_TOP (`0x13FBF000`) ranges, and exactly one enabled SPM0 MFG power interface |
| install malikm | GPU0 disabled, the package installed, malikm put on probation, GPU0 enabled; the start (SPM0 lease, power on at 390 MHz, GPU_ID 0x9093, reset, MMU) completes: GPU0 is OK with the `malikm` service |
| service Start 4 | from here, a hang does not come back at every boot: Windows does not load malikm again until it is reinstalled |
| m3test | one job on the G57 through malikm alone, the value read back |
| triangle | softpipe (the tools work, no GPU), Panfrost, Panfrost with `PAN_MESA_DEBUG=sync` (every job waited for, GPU faults reported); with `MALIKM_TRACE=1` when the synced one fails |
| present | the GDI present path, to be judged by eye: a small window titled `mali-present` opens at the top left corner of the screen, its inside red, then green, then blue, about a second each, and closes. Note anything else (a white, black or torn inside, no window) |
| m4-trace | the triangle's image (`m4-trace\panfrost.ppm`, `softpipe.ppm`) and pandecode's dump of the job chains |
| copytest, gsso | GPU copies with the pixels checked; geometry shaders and stream output refused cleanly |
| fl11test, indirecttest | as Chromium's GPU process (`--type=gpu-process`): shader model 5 and indirect draws at 11_0 |
| emucheck | ARM64, x64 and x86 processes, each with its own DLL (x64 and x86: for information) |
| stop | GPU0 disabled: malikm's stop and power-off run and are recorded; then malikm leaves the store, and its probation values are deleted |

The Mesa tests are skipped when GPU0 did not start or `m3test` failed
(`-Force` runs them). `-KeepInstalled` leaves malikm installed and running,
with its service back to Start 3.

If the tablet stops answering during round A, see "When the tablet hangs".

## Round B: the graphics set, the restart, `b-check.ps1`

maliwddm takes GPU0 and the display. The signed graphics set is the one way
it is installed: `Install.cmd`, after Windows approval, stages maliwddm and mtkvcu
of one build and puts a new maliwddm on probation, and Windows installs them
as it restarts. For the user-mode driver's logs make the folder `C:\mali\log`
before that. After the restart there are two ways it goes:

- **The screen comes up** (the sign-in screen, then the desktop). Sign in,
  open PowerShell and run `b-check.ps1`. Leave the tablet
  alone while it runs; at the end it asks `화면이 보이면 Y` ("if you can see
  the screen, Y"). Type `Y` and Enter when the screen showed the desktop
  and the tests without anything wrong: that deletes the probation, and
  maliwddm starts at every boot from then on. Any other answer keeps the
  probation, so that the third start brings Windows up on the basic display
  driver.
- **The screen stays dark** (no sign-in screen a few minutes after the
  restart). Hold the power button until the tablet turns off (about 10
  seconds), then press it again to start. Do that again if the screen
  stays dark once more: at the third start of maliwddm at the latest, it
  refuses, and Windows comes up on the basic display driver with the
  firmware's picture. Then sign in, run `b-check.ps1` (it collects
  everything; GPU0 is not running, so it does not ask), then
  `b-recover.ps1`.

`b-check.ps1`:

| Step | What it shows |
|---|---|
| the boot | the boot time, and an unexpected shutdown before it |
| GPU0, its ranges, adapters | problem codes, the ranges this firmware gives GPU0 and maliwddm needs, the adapters dxgkrnl made, the current mode, the monitor, dxdiag, the display class keys (UMD, OpenGL and Vulkan names) |
| record, UMD logs | the record of the boot's start (a refused one too), and the UMD's log of every process since the boot (`dwm.exe`, `LogonUI.exe`) |
| m5test | one job through the D3DKMT calls alone (the m5-wddm-check); `m5test wddm`: the WDDM version the driver chose |
| d3dprobe | what DXGI and D3D11 give on each adapter |
| drawing | emucheck (ARM64, x64; x86 for information), triangle, copytest, gsso on the Mali adapter; fl11test, indirecttest, gltri (OpenGL), vkprobe (Vulkan, as a program sees it: without `PAN_I_WANT_A_BROKEN_VULKAN_DRIVER`, five seconds of frames, a compute shader's result read back from host-cached memory and the CPU's read rate there and uncached; then maximized through the D3D11 swap chain and through the CPU one) for information |
| the screen | asked only when GPU0 runs with maliwddm and a probation is set: `Y` deletes both drivers' probation values (`-NoPrompt`: not asked, kept) |

The drawing tests are skipped when `m5test` failed (`-Force` runs them).
`dwm.exe` keeps writing its UMD log until the next boot; after that,
`C:\mali\log` can be deleted.

## Undoing round B: `b-recover.ps1`

At the tablet, after `b-check.ps1`, when the screen stayed dark and the
probation brought Windows up on the basic display driver, or when round B
is done: disables GPU0, takes every maliwddm and malikm package out of the
store (Windows would go on to the next older one otherwise), deletes the
probation values of both drivers, enables GPU0 again and restarts Windows in
20 seconds. The desktop is then the basic display driver's, or MtkDisplay's
when that package is in the store.

## When the tablet hangs

`round.log` ends at `STEP nn begin: ...`. Hold the power button until the
tablet turns off, then start it again. A driver that hangs while it starts
would start again at every boot (malikm only until round A's "service
Start 4" step; maliwddm always). Two things stop that:

- the start guard (below): after a hang inside a power sequence or a first
  read of the GPU or the display, the next start refuses and leaves both
  alone;
- the probation: whatever the hang, the third start refuses.

So Windows comes up again by the third start at the latest, with GPU0
failed (a problem code in Device Manager). With maliwddm the panel is on
the basic display driver. Then:

- round A: do not run `a-malikm.ps1` again (it would put malikm on a new
  probation and start it). The round's folder `results\A-<time>` has
  `round.log` (no zip: the round did not end); it and the record are
  fetched from Ubuntu ("What to send back"). malikm stays installed and
  refused until the next round.
- round B: `b-check.ps1`, then `b-recover.ps1`, as above.

If Windows still does not come up (no probation, or a hang before the driver
counts its start), switch maliwddm off from outside. The driver is not a boot
driver and its service has ErrorControl 0, so Windows starts without it, on
the basic display driver.

From Ubuntu on the same tablet, with `ntfs-3g` (its kernel has no NTFS
driver): rename the driver's file in the driver store. Come there by the power
button or by Restart: after "Shut down" with fast startup the volume is
hibernated and `ntfs-3g` mounts it read-only.

```
lsblk -o NAME,FSTYPE,LABEL,SIZE /dev/mmcblk0      # the large ntfs partition, not SHARE
sudo mkdir -p /mnt/windows
sudo ntfs-3g /dev/mmcblk0pN /mnt/windows
for d in /mnt/windows/Windows/System32/DriverStore/FileRepository/maliwddm.inf_arm64_*; do
  sudo mv -n "$d/maliwddm.sys" "$d/maliwddm.sys.off"
done
sync; sudo umount /mnt/windows
```

GPU0 then has [problem code 39](https://learn.microsoft.com/windows-hardware/drivers/install/cm-prob-driver-failed-load).
This is what Microsoft documents; it has not been tried on the tablet. Name
the files `maliwddm.sys` again before `b-recover.ps1` or an installation.

From WinPE or with the SD in another Windows computer, in the offline
`SYSTEM` hive:

```
reg load HKLM\T70 X:\Windows\System32\config\SYSTEM
reg query HKLM\T70\Select /v Current
reg add HKLM\T70\ControlSet001\Services\maliwddm /v Start /t REG_DWORD /d 4 /f
reg export "HKLM\T70\ControlSet001\Enum\ACPI\HANA678E\0\Device Parameters" X:\mali\record-offline.reg
reg unload HKLM\T70
```

(the control set `Select\Current` names; `malikm` instead of `maliwddm`
for round A). `reg load` replays the hive's logs, so the export has the
record's last entries. GPU0 then has problem code 32 until the next
installation. Only Windows writes to the hive; from Linux it is read, never
written (below).

The boot image from before GPU0 had all its ranges switches maliwddm off too:
it fails its resource check there.

## The start guard

Each start of malikm or maliwddm that finds its resources reads the record
before it touches the GPU's power or the display. If the newest entry of the
guarded steps (the power sequences, the GPU's start and stop, its runtime
power, the display's first reads) is a BEGIN (a step that never came back),
or a refusal of an earlier start, it does not power the GPU. It writes a
GUARD entry naming that step and fails the start: GPU0 shows a problem code.
The driver's own status, `STATUS_DEVICE_HARDWARE_ERROR` (`0xC0000483`), is in
the GUARD entry and in `Mt6789Guard` under GPU0's Device Parameters
(maliwddm: its `maliwddm` subkey). maliwddm fails before it takes the
display, so the basic display driver keeps the panel
([MT6789-RECORD.md](../../docs/MT6789-RECORD.md), "The start guard"). A start
the probation refuses fails the same way, with its own verdict (5); nothing
of it is carried to later starts. A hang speaks for the maliwddm build that
hung: another build's start goes on (verdict 6), so the set that mends it
needs no override.

To see what the guard will do, decode the record (from the running
Windows, from `record-*.bin` in a run's zip, or offline):

```
reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E\0\Device Parameters" /v Mt6789Record > record.txt
python3 tools/mt6789-record.py record.txt --summary
```

The line under the header says `start guard: THE NEXT START REFUSES: seq
N <step> by <driver>, session byte S did not come back`, or `the next
start goes on`. mtkvcu's record (`vcu-record.bin`) has no guard and gets
no such line. A start's summary says `REFUSED BY THE START GUARD: <step>
at seq N` when it was refused, `started on the override` when it was let
through, `on probation: start B of N` for each start on probation and
`REFUSED BY THE PROBATION` for the one the probation refused.

Each round's `summary.txt` has the same `start guard:` lines under its
first two, from the newest record the round read (`guard.ps1` works them
out the decoder's way, since the tablet has no Python; CI checks the two
agree), and a `guard values:` line, read as the round ends: each driver's
`Mt6789Guard` (`0` went on, else the status it refused with), any
`Mt6789GuardOverride` still set, and the probation (`probation 2 of 3
starts counted for build 1001; the next start, 3 of 3, is refused`). Every
"record" step in `round.log` gives the verdict of the record it saved.

To let the next start of the same build try once anyway (after a change
outside the driver that should fix the hang, a new firmware say), set the
override on the driver that is installed, `maliwddm` or `malikm`, in an elevated PowerShell window.

```
reg add HKLM\SYSTEM\CurrentControlSet\Services\maliwddm\Parameters /v Mt6789GuardOverride /t REG_DWORD /d 1 /f
```

then restart, or disable and enable GPU0. Offline, in the loaded hive:

```
reg add HKLM\T70\ControlSet001\Services\maliwddm\Parameters /v Mt6789GuardOverride /t REG_DWORD /d 1 /f
```

(the control set `Select\Current` names). The driver deletes the value
before it tries, so it is used once: a try that hangs again is refused at
the boot after, and needs a new override. GUARD's verdict 2 in the
record marks the try. If the value is still there after a start, the
start did not reach the guard (the driver did not load), deleting it
failed (verdict 3, and that start was refused), or the probation refused
that start (it keeps the override for a later one). Only a value of 1
counts.

## What to send back

Each run leaves its folder and a zip of it in `<bundle>\results`
(`A-*.zip`, `B-*.zip`, `R-*.zip`): `round.log`, `summary.txt`,
each program's output, the record (`record-*.bin` and `record-*.reg`),
VCU0's record (`vcu-record.bin` and `vcu-record.reg`) when present,
device and driver state, events, the end of `setupapi.dev.log`,
minidumps. A run that did not end has its folder and no zip. After a hang,
also the `SYSTEM` hive with its `.LOG1` and `.LOG2`.

They are fetched from Ubuntu on the same tablet, with the Windows
partition mounted read-only (`lsblk -f` shows it: the large `ntfs` partition
of the Windows SD). Nothing is written to it:

```
sudo mkdir -p /mnt/windows
sudo ntfs-3g -o ro /dev/<windows partition> /mnt/windows
mkdir -p ~/t70-results
sudo cp -r /mnt/windows/<bundle>/results/. ~/t70-results/
cd /mnt/windows/Windows/System32/config
sudo cp SYSTEM SYSTEM.LOG1 SYSTEM.LOG2 ~/t70-results/
cd ~
sudo chown -R "$USER" ~/t70-results
sudo umount /mnt/windows
```

The copies are decoded on the tablet's Ubuntu or on any computer they are
taken to, with Python and regipy (in a venv, for one):

```
python3 -m venv ~/regipy && ~/regipy/bin/pip install regipy
~/regipy/bin/python tools/mt6789-record.py ~/t70-results/SYSTEM --apply-logs
```

`--apply-logs` replays `SYSTEM.LOG1` and `SYSTEM.LOG2` into a temporary
copy (Windows leaves the newest changes in the logs after a restart by the
power button) and prints the record as the hive file has it and as the
logs make it, with each control set's guard values (`Mt6789Guard`, the
override, the probation's count).

The record decodes on any computer with Python:

```
python3 tools/mt6789-record.py record-m3test.bin
python3 tools/mt6789-record.py record-offline.reg --summary
python3 tools/mt6789-record.py SYSTEM --apply-logs
```
