/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_VCODEC_POWER_INTERFACE_H
#define MTK_VCODEC_POWER_INTERFACE_H
#include <wdm.h>

/* The video codec lease on SPM0. The provider owns the shared gate,
 * the DISP parent and Vcore policy. Calls require PASSIVE_LEVEL.
 * Enter/Leave bracket one hardware transition on the same thread.
 * ParentGet holds the active DISP domain through ParentPut. A client
 * must obtain the parent before changing power or clocks. */
static const GUID GUID_DEVINTERFACE_MTK_VCODEC_POWER =
    {0x540d435f,0x9bbb,0x4124,{0x94,0x5d,0x7a,0xc6,0x4c,0x3a,0x06,0x89}};
static const GUID GUID_MTK_VCODEC_POWER_INTERFACE_V1 =
    {0xdf484ee7,0x8ae1,0x467b,{0x88,0x19,0x1c,0x26,0x12,0xeb,0xb9,0xd3}};
#define MTK_VCODEC_POWER_INTERFACE_VERSION 1U
/* V2 adds a read-only MAINPLL snapshot and gated codec mux selection. */
#define MTK_VCODEC_POWER_CLOCK_VERSION 2U
#define MTK_VCODEC_POWER_GCE_VERSION 3U
typedef enum {
    MtkVcodecPowerSpm=0,       /* 0x10006000 */
    MtkVcodecPowerInfra=1,     /* 0x10001000 */
    MtkVcodecPowerTopckgen=2,  /* 0x10000000 */
    MtkVcodecPowerApmixed=3    /* 0x1000c000, read-only MAINPLL in V2 */
} MTK_VCODEC_POWER_REGION;
#define MTK_VCODEC_POWER_REGIONS 4U
typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Acquire)(PVOID Context,PULONGLONG Token);
    NTSTATUS (NTAPI *Enter)(PVOID Context,ULONGLONG Token);
    NTSTATUS (NTAPI *Read32)(PVOID Context,ULONGLONG Token,MTK_VCODEC_POWER_REGION Region,ULONG Offset,PULONG Value);
    NTSTATUS (NTAPI *Write32)(PVOID Context,ULONGLONG Token,MTK_VCODEC_POWER_REGION Region,ULONG Offset,ULONG Value);
    NTSTATUS (NTAPI *ParentGet)(PVOID Context,ULONGLONG Token);
    NTSTATUS (NTAPI *ParentPut)(PVOID Context,ULONGLONG Token);
    NTSTATUS (NTAPI *SetVcoreFloor)(PVOID Context,ULONGLONG Token,ULONG Microvolts);
    VOID (NTAPI *Leave)(PVOID Context,ULONGLONG Token,BOOLEAN Quarantine);
    NTSTATUS (NTAPI *Release)(PVOID Context,ULONGLONG Token);
} MTK_VCODEC_POWER_INTERFACE;

typedef struct {
    MTK_VCODEC_POWER_INTERFACE Codec;
    NTSTATUS (NTAPI *SetGceClocks)(PVOID Context,ULONGLONG Token,BOOLEAN Enable);
} MTK_VCODEC_POWER_GCE_INTERFACE;
#endif
