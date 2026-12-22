# T70 Pro GPU ACPI contract

`GPU0` (`ACPI\HANA678E`) is the sole display adapter: no other device has a
display class or lists one of its ranges, which Mu-Silicium's
`verify-acpi.py` checks. Its `_CRS`
contains Mali, MFG_TOP, MMSYS, OVL, RDMA, colour, DSI and PWM ranges
([the list](MT6789.md#gpu0-in-acpi)), the
GPU/MMU/JOB interrupts, and eight `GpioIo` connections to `GPO0`. `PNLG`
names the pins in connection order. `DFBI`, `EDID` and `DVIN` each return one
ACPI buffer. `DRDY` and `BLRD` return an integer: one when the firmware's
handoff record is valid, and one when DISP_PWM0's mux and gates also pass a
clock. Evaluate `BLRD` before the first access to the PWM. `SPM0` supplies the
MFG power lease; GPU0's `_DEP` names it.

`_CLS` is 03/02/00. Windows' own display.inf does not match that subclass, so
without a driver of ours GPU0 stays idle and Microsoft Basic Display draws on
`ROOT\BasicDisplay`, as it does when a start fails. The three interrupts are
level triggered, and Windows starts a miniport on GPU0 only if it registers an
interrupt routine; a display-only driver returns FALSE from it.

The GPO0 connection resources themselves describe the GPIO controller
dependency. VCU0 is a separately started codec/IOMMU provider: the display
binds its IOMMU lease when it appears and releases it when it leaves; it does
not make GPU0's enumeration contingent on the codec service. See the
[Windows ACPI dependency description](https://learn.microsoft.com/en-us/windows-hardware/drivers/bringup/device-management-namespace-objects).

Before firmware-framebuffer ownership, maliwddm checks every display range,
eight distinct GPIO connection IDs, PNLG's eight unique roles, and the live
SPM0 MFG interface/lease. A missing requirement fails StartDevice before
display takeover. It does not open or toggle a panel pin during this check.
ACPI output-buffer consumers check Signature, one argument, Type, Length and
DataLength against both the returned bytes and the allocation. Missing VCU0
later is recorded as reduced scanout capability, not called acceleration.

The Windows ARM64 integration package pairs this driver with GpuPowerDxe
and the GPIO, SPM and VCU drivers. Rendering and sleep/resume checks
require a T70 Pro.
