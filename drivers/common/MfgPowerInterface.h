/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MFG_POWER_INTERFACE_H
#define MTK_MFG_POWER_INTERFACE_H
#include <wdm.h>

/* Leased MFG power-domain/clock/PMIC-rail access published by the SoC power
 * owner (SPM0) for the MFG resource owner. Discover the provider by its
 * device interface and query its kernel interface on that stack. All calls,
 * including reference management, require PASSIVE_LEVEL.
 *
 * Acquire grants the one exclusive MFG lease; it performs no MMIO and no PMIC
 * transaction. Enter takes the provider's hardware gate (the same gate that
 * serializes the CONN power lease operations) and binds it to the calling
 * thread; every Read32/Write32/PmicRead16/PmicWrite16 is valid only between a
 * successful Enter and the matching Leave, on that thread. Enter can wait
 * boundedly for a concurrent CONN operation; it never waits on the client.
 * Leave cannot fail; Leave with Quarantine, or any out-of-contract access,
 * poisons the MFG lease (further Enter is refused) without disturbing the
 * CONN lease. Read32/Write32 accept dword-aligned offsets up to 0xffc inside
 * the named 4 KiB region and perform exactly one register access; no masking
 * policy is applied here, because the client owns the complete stock MFG
 * sequencing and its authorization proofs. PmicRead16/PmicWrite16 forward to
 * the shared PRM PMIC executor, which enforces its own address policy.
 * The provider performs no register write of its own on this path.
 * Release requires the lease to not be entered; a failed release can be
 * retried with the same token. Surprise removal revokes the token. */
static const GUID GUID_DEVINTERFACE_MTK_MFG_POWER =
    {0x50e6e1fd,0x4b2c,0x4ffc,{0xae,0x53,0x51,0x8e,0x15,0x68,0x30,0xd5}};
static const GUID GUID_MTK_MFG_POWER_INTERFACE_V1 =
    {0x513b61c2,0xfe1b,0x4df1,{0x98,0xf2,0xf7,0xe0,0x17,0x95,0xba,0xb5}};
#define MTK_MFG_POWER_INTERFACE_VERSION 1U
typedef enum {
    MtkMfgPowerSpm=0,       /* 0x10006000 */
    MtkMfgPowerInfra=1,     /* 0x10001000 */
    MtkMfgPowerTopckgen=2,  /* 0x10000000 */
    MtkMfgPowerApmixed=3    /* 0x1000c000 */
} MTK_MFG_POWER_REGION;
#define MTK_MFG_POWER_REGIONS 4U
typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Acquire)(PVOID Context,PULONGLONG Token);
    NTSTATUS (NTAPI *Enter)(PVOID Context,ULONGLONG Token);
    NTSTATUS (NTAPI *Read32)(PVOID Context,ULONGLONG Token,MTK_MFG_POWER_REGION Region,ULONG Offset,PULONG Value);
    NTSTATUS (NTAPI *Write32)(PVOID Context,ULONGLONG Token,MTK_MFG_POWER_REGION Region,ULONG Offset,ULONG Value);
    NTSTATUS (NTAPI *PmicRead16)(PVOID Context,ULONGLONG Token,ULONG Address,PUSHORT Value);
    NTSTATUS (NTAPI *PmicWrite16)(PVOID Context,ULONGLONG Token,ULONG Address,USHORT Value);
    VOID (NTAPI *Leave)(PVOID Context,ULONGLONG Token,BOOLEAN Quarantine);
    NTSTATUS (NTAPI *Release)(PVOID Context,ULONGLONG Token);
} MTK_MFG_POWER_INTERFACE;

/* Version 2 adds the MFGPLL frequency hop for the graphics driver's DVFS:
   the same lease, gate and token discipline, with a bounded FHCTL sequence
   between Enter and Leave on the entering thread. The consumer (maliwddm
   drivers/common/MfgPowerInterface.h) carries the identical definition. */
static const GUID GUID_MTK_MFG_POWER_INTERFACE_V2 =
    {0x1feeb8e3,0x7008,0x4350,{0x9f,0x81,0x7d,0xbe,0x63,0xe1,0xd9,0xa9}};
#define MTK_MFG_POWER_INTERFACE_VERSION_2 2U
typedef struct {
    MTK_MFG_POWER_INTERFACE V1;     /* Header.Size = sizeof(V2), Version = 2 */
    NTSTATUS (NTAPI *MfgPllHop)(PVOID Context,ULONGLONG Token,ULONG Pcw);
} MTK_MFG_POWER_INTERFACE_V2;
#endif
