/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_MM_IOMMU_INTERFACE_H
#define MTK_MM_IOMMU_INTERFACE_H
#include <wdm.h>

/* The display IOMMU lease, published by mtkvcu (VCU0, ACPI\HANA67C8), the
 * owner of the MT6789 multimedia IOMMU (iommu@14016000) and its SMI larbs.
 * docs/MT6789-DISPLAY.md, "The IOMMU lease", is the contract; MTD_IOMMU in
 * drivers/maliwddm/mtdisp.h is the display's side of it.
 *
 * Discovery: IoGetDeviceInterfaces(GUID_DEVINTERFACE_MTK_MM_IOMMU), then
 * IoGetDeviceObjectPointer on that name (its reference string sends the
 * open to the lease, not to the codec service; kernel-mode opens only),
 * then IRP_MN_QUERY_INTERFACE for GUID_MTK_MM_IOMMU_DISPLAY_INTERFACE_V1,
 * version 1, Size sizeof(MTK_MM_IOMMU_DISPLAY_INTERFACE). Pass the
 * interface's Context to every call. Keep the file object until the end;
 * after Release, call InterfaceDereference. While the interface is
 * referenced mtkvcu refuses to be stopped or removed; when it goes anyway
 * (surprise removal, or a restart), every call fails or does nothing and
 * the lease must be acquired again.
 *
 * Acquire (PASSIVE_LEVEL) reserves the display's window of IO addresses:
 * MTK_MM_IOMMU_DISPLAY_WINDOW bytes, 64 KiB aligned, below 4 GiB, not
 * overlapping [FbPa, FbPa + FbBytes); enters the framebuffer at IO address
 * == physical address and invalidates it before it returns; attaches the
 * window's tables so that Map never allocates; leaves the ports as they
 * are. One lease at a time: STATUS_DEVICE_BUSY while it is held.
 * STATUS_DEVICE_NOT_READY when mtkvcu does not own the IOMMU.
 *
 * Map, Unmap and Invalidate: APC_LEVEL or below; they take mtkvcu's own
 * mutex and never wait on the hardware except Invalidate, which polls the
 * invalidation's completion for at most 1 ms. Map writes 4 KiB entries
 * inside the window only, all or nothing, and makes them visible to the
 * table walker; it does not invalidate. Unmap never fails. Invalidate
 * returns once the range is invalidated, or STATUS_IO_TIMEOUT when the
 * IOMMU did not say so (everything is then invalidated, unconfirmed).
 *
 * Ports: any IRQL up to the display's interrupt. Ovl 0 is OVL0 (larb0
 * ports 1 and 2), 1 is OVL0_2L (larb1 ports 0 and 1). Sets or clears
 * F_MMU_EN on both, in the display's domain; idempotent. If DISP was off
 * and the table with it, a Translate at APC_LEVEL or below puts the table
 * back first; above that it changes nothing and returns
 * STATUS_DEVICE_NOT_READY, as every call without a valid lease does.
 *
 * Faults: DISPATCH_LEVEL or below. Translation faults in the display's
 * domain since Acquire, and the last faulting IO address. The IOMMU's
 * interrupt records and clears them; it never resets the IOMMU or
 * switches a port. A second one within a second turns the interrupt off
 * for 10 s, as in the stock driver: the count stands still, not at zero.
 *
 * Release (PASSIVE_LEVEL): ports still translating go back to bypass,
 * then the window's and the framebuffer's entries go and are invalidated,
 * and the window's tables go back to mtkvcu's pool.
 *
 * Power: the IOMMU and larbs 0 and 1 are in the DISP domain, and either
 * driver may be back in D0 first: mtkvcu puts the table and the leased
 * ports back when it enters D0, or before that in the display's Ports
 * call, which the display makes after every power-on, before it scans out
 * of its window. Over a sleep and a shutdown the lease keeps the table and
 * the ports as they are (docs/MT6789-VIDEO.md, section 3). */
static const GUID GUID_DEVINTERFACE_MTK_MM_IOMMU =
    {0x5988b46a,0x2e4c,0x4521,{0xbd,0x61,0x9f,0x38,0x7e,0x29,0xa9,0xce}};
static const GUID GUID_MTK_MM_IOMMU_DISPLAY_INTERFACE_V1 =
    {0x6941b5a2,0xf179,0x463f,{0xa0,0x34,0xde,0x8f,0x84,0x14,0x98,0x88}};
#define MTK_MM_IOMMU_DISPLAY_VERSION 1U
#define MTK_MM_IOMMU_REFERENCE L"iommu"
#define MTK_MM_IOMMU_DISPLAY_WINDOW 0x8000000U  /* 128 MiB */
typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Acquire)(PVOID Context, ULONGLONG FbPa, ULONG FbBytes, PULONGLONG Token,
                              PULONG WindowBase, PULONG WindowSize);
    NTSTATUS (NTAPI *Map)(PVOID Context, ULONGLONG Token, ULONG Iova, const PFN_NUMBER *Pfn, ULONG Pages);
    VOID (NTAPI *Unmap)(PVOID Context, ULONGLONG Token, ULONG Iova, ULONG Pages);
    NTSTATUS (NTAPI *Invalidate)(PVOID Context, ULONGLONG Token, ULONG Iova, ULONG Bytes);
    NTSTATUS (NTAPI *Ports)(PVOID Context, ULONGLONG Token, ULONG Ovl, BOOLEAN Translate);
    ULONG (NTAPI *Faults)(PVOID Context, ULONGLONG Token, PULONG LastIova);
    VOID (NTAPI *Release)(PVOID Context, ULONGLONG Token);
} MTK_MM_IOMMU_DISPLAY_INTERFACE;
#endif
