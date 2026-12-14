# T70 Pro GPU ACPI contract

`GPU0` (`ACPI\HANA678E`) is the sole WDDM display adapter. Its `_CRS`
contains Mali, MFG_TOP, MMSYS, OVL, RDMA, colour, DSI and PWM ranges, the
GPU/MMU/JOB interrupts, and eight `GpioIo` connections to `GPO0`. `PNLG`
names the pins in connection order. `DFBI`, `EDID` and `DVIN` each return one
ACPI buffer. `SPM0` supplies the MFG power lease; GPU0's `_DEP` names it.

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
