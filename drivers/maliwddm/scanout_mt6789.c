// SPDX-License-Identifier: GPL-2.0
/* Scan-out on the MediaTek MT6789 (Teclast T70 Pro): the scanout.c API,
 * with nothing scanned out by the driver.
 *
 * The firmware (LK, then the Mu-Silicium GOP) leaves the panel running in
 * DSI video mode from the GOP framebuffer, which dxgkrnl hands over
 * (display.c MwDisplayStart). Every flip is copied by the CPU into that
 * framebuffer (command.c); no display register is read or written, and the
 * ScanOut setting and escape turn nothing on. Showing a primary in place
 * (the OVL layer's address switched in the vertical blank) is a later
 * step: it needs GPU0's OVL and DSI ranges, contiguous memory for the
 * primaries and the frame-done interrupt together. */
#include "maliwddm.h"

#ifdef MALI_SOC_MT6789

void MwScanStart(MW_ADAPTER *A)
{
    A->ScanReady = FALSE;
    A->ScanPaging = FALSE;
    A->ScanShowing = FALSE;
    A->ScanOn = 0;
    A->VopVa = NULL;
    A->ScanTables = NULL;
    A->ScanTablesPa.QuadPart = 0;
    for (ULONG i = 0; i < MW_SCAN_SLOTS; i++)
        A->ScanSlot[i] = NULL;
    A->ScanSetting = FALSE;
    MwLog(A, L"ScanOutAtStart", 0);
}

void MwScanStop(MW_ADAPTER *A)
{
    A->ScanReady = FALSE;
    A->ScanOn = 0;
    A->ScanShowing = FALSE;
}

/* The GOP framebuffer is always what the panel shows. */
void MwScanToFb(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

ULONG MwScanWhy(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(P);
    return MW_SCAN_WHY_OFF;
}

BOOLEAN MwScanUsable(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(P);
    return FALSE;
}

void MwScanCheck(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

ULONG MwScanMmuStatus(MW_ADAPTER *A, ULONG Which, ULONG *FaultAddr)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Which);
    *FaultAddr = 0;
    return 0xFFFFFFFFu;
}

void MwScanPower(MW_ADAPTER *A, BOOLEAN On)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(On);
}

BOOLEAN MwScanFlip(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(P);
    return FALSE;
}

/* HdmiExtend's second source (scanout.c on the RK3576): the MT6789 has no
 * HDMI, so there is never a second source to show. */
ULONG MwScan2Why(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(P);
    return MW_SCAN_WHY_OFF;
}

BOOLEAN MwScan2Flip(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(P);
    return FALSE;
}

void MwScan2ToFb(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwScanWinToFb(MW_ADAPTER *A, ULONG Mst, ULONG Cfg, ULONG Pa)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Mst);
    UNREFERENCED_PARAMETER(Cfg);
    UNREFERENCED_PARAMETER(Pa);
}

/* No scaler is set up on the MT6789: only the firmware's own size. */
BOOLEAN MwScanScale(MW_ADAPTER *A, UINT Width, UINT Height, UINT How)
{
    UNREFERENCED_PARAMETER(How);
    return Width == A->Fb.Width && Height == A->Fb.Height;
}

void MwScanNativeWindow(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

/* A primary keeps VidMm's pages; its flips are copied. */
void MwScanMap(MW_ADAPTER *A, MW_ALLOCATION *P, PPFN_NUMBER Pfn, ULONG Pages)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(P);
    UNREFERENCED_PARAMETER(Pfn);
    UNREFERENCED_PARAMETER(Pages);
}

void MwScanUnmap(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    P->ScanIova = 0;
}

/* MW_ESCAPE_SCANOUT: nothing to turn on; read as not available. */
NTSTATUS MwScanSet(MW_ADAPTER *A, MW_ESCAPE_SCANOUT_DATA *D)
{
    D->Status = 0xFFFFFFFFu;
    D->Mmu0Status = D->Mmu1Status = 0xFFFFFFFFu;
    D->Flips = A->ScanFlips;
    D->Maps = A->ScanMaps;
    D->ToFbs = A->ScanToFbs;
    D->Mismatch = A->ScanMismatch;
    D->NoSlot = A->ScanNoSlot;
    D->FbPa = A->Fb.PhysicAddress.LowPart;
    D->Faults = 0;
    D->FaultAddr = 0;
    return STATUS_SUCCESS;
}

#endif /* MALI_SOC_MT6789 */
