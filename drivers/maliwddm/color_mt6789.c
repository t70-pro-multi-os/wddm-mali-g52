// SPDX-License-Identifier: GPL-2.0
/*
 * Colour on the MediaTek MT6789 (Teclast T70 Pro): the gamma ramp Windows
 * sets (Night light) carried by the colour blocks between RDMA0 and DSI0.
 * docs/MT6789-DISPLAY.md, "Colour", has the sources.
 *
 * LK routes the panel through COLOR0, CCORR0, AAL0, GAMMA0, POSTMASK0 and
 * DITHER0 (its scenario 0, the stock DRM's main path). This file never
 * changes that routing: with RDMA0 straight into DSI0 (LK's scenario 1)
 * the blocks are out of the path, and the ramp is refused.
 *
 * A ramp that scales each channel (Night light's, or the identity) is
 * CCORR0's diagonal (mtcolor_calc.h); while it is not the identity,
 * DITHER0 takes the pipeline's 10 bits to the panel's 8 with the
 * firmware's own settings, if the firmware left it in relay. A ramp of any
 * other shape would need GAMMA0's table, whose word layout on this SoC no
 * source here pins down, and is refused. Every block is otherwise left as
 * the firmware left it, and is put back so at the stop.
 *
 * The blocks bypass their shadow registers: a write takes effect at once,
 * so each set is written in the vertical blank (scanout_mt6789.c
 * MtdWaitBlank), as the stock driver's GCE writes after disp_dsi0_eof.
 */
#include "maliwddm.h"

#ifdef MALI_SOC_MT6789

#include "mtdisp.h"

static void ReadCcorr(PUCHAR B, MTC_CCORR *C)
{
    C->En = MtdR(B, PQ_EN);
    C->Cfg = MtdR(B, PQ_CFG);
    C->Size = MtdR(B, PQ_SIZE);
    C->Shadow = MtdR(B, CCORR_SHADOW);
    for (ULONG i = 0; i < 5; i++)
        C->Coef[i] = MtdR(B, CCORR_COEF(i));
    for (ULONG i = 0; i < 3; i++)
        C->Offset[i] = MtdR(B, CCORR_OFFSET(i));
}

/* Shadow first: with it bypassed, what follows takes effect as written. */
static void WriteCcorr(PUCHAR B, const MTC_CCORR *C)
{
    MtdW(B, CCORR_SHADOW, C->Shadow);
    MtdW(B, PQ_SIZE, C->Size);
    for (ULONG i = 0; i < 5; i++)
        MtdW(B, CCORR_COEF(i), C->Coef[i]);
    for (ULONG i = 0; i < 3; i++)
        MtdW(B, CCORR_OFFSET(i), C->Offset[i]);
    MtdW(B, PQ_CFG, C->Cfg);
    MtdW(B, PQ_EN, C->En);
}

static void ReadDither(PUCHAR B, MTC_DITHER *T)
{
    T->En = MtdR(B, PQ_EN);
    T->Cfg = MtdR(B, PQ_CFG);
    T->Size = MtdR(B, PQ_SIZE);
    T->Shadow = MtdR(B, DITHER_SHADOW);
    for (ULONG i = 0; i < MTC_DITHER_REGS; i++)
        T->Reg[i] = MtdR(B, DITHER_REG(MTC_DITHER_FIRST + i));
}

static void WriteDither(PUCHAR B, const MTC_DITHER *T)
{
    MtdW(B, DITHER_SHADOW, T->Shadow);
    MtdW(B, PQ_SIZE, T->Size);
    for (ULONG i = 0; i < MTC_DITHER_REGS; i++)
        MtdW(B, DITHER_REG(MTC_DITHER_FIRST + i), T->Reg[i]);
    MtdW(B, PQ_CFG, T->Cfg);
    MtdW(B, PQ_EN, T->En);
}

/* StartDevice (MwScanStart): where the colour blocks are in the path,
 * whether their clocks run, and what the firmware left in them. Only
 * read; nothing is written until a ramp that is not the identity. */
void MtdColorStart(MW_ADAPTER *A, MW_MTDISP *D)
{
    PUCHAR mm = D->Blk[MTD_MMSYS];
    MTD_COLOR_FOUND *f = &D->Found;
    ULONG setting = MwSetting(A, L"Gamma", 1), why;

    /* DITHER0 to 8 bits under a scaled ramp: off unless GammaDither is 1.
     * Which width reaches it on this path (LK's set takes 10 bits, the
     * stock kernel's 12) is not settled, and a wrong shift would darken
     * the whole picture; without it the pipeline is truncated as now. */
    D->ColorDither = MwSetting(A, L"GammaDither", 0);
    D->ColorUsable = FALSE;
    if (mm == NULL) {
        D->ColorWhy = MTD_COLOR_WHY_RANGES;
        MwMt6789Rec(A, MT_STEP_COLOR_PATH, STATUS_NOT_FOUND, 0, 0, D->ColorWhy << 8, D->Have);
        return;
    }
    f->RdmaSout = MtdR(mm, MMSYS_RDMA0_SOUT);
    f->DitherMout = MtdR(mm, MMSYS_DITHER0_MOUT);
    f->RdmaSelIn = MtdR(mm, MMSYS_RDMA0_SEL_IN);
    f->DsiSelIn = MtdR(mm, MMSYS_DSI0_SEL_IN);
    f->Cg = MtdR(mm, MMSYS_CG_CON0);
    D->ColorPath = MtcColorPath(f->RdmaSout, f->DitherMout, f->DsiSelIn) != 0;
    if (!D->ColorPath)
        why = MTD_COLOR_WHY_PATH;
    else if (!MtcClocksOn(f->Cg, MMSYS_CG_COLOR_PATH))
        why = MTD_COLOR_WHY_CLOCKS;
    else if (D->Blk[MTD_CCORR] == NULL || D->Blk[MTD_DITHER] == NULL || (D->Ovl == NULL && D->Blk[MTD_OVL] == NULL))
        why = MTD_COLOR_WHY_RANGES;
    else if (setting == 0)
        why = MTD_COLOR_WHY_SETTING;
    else
        why = MTD_COLOR_WHY_OK;
    MwMt6789Rec(A, MT_STEP_COLOR_PATH, STATUS_SUCCESS,
                (f->RdmaSout & 0xFFu) | (f->DitherMout & 0xFFu) << 8 | (f->RdmaSelIn & 0xFFu) << 16 |
                    (f->DsiSelIn & 0xFFu) << 24,
                f->Cg, (D->ColorPath ? 1u : 0) | (why == MTD_COLOR_WHY_OK ? 2u : 0) | why << 8, D->Have);
    /* The blocks' state, each only if its clock runs (MapBlocks dropped
     * the others): for the record, and to put back. */
    if (D->Blk[MTD_CCORR] != NULL)
        ReadCcorr(D->Blk[MTD_CCORR], &D->CcorrFound);
    if (D->Blk[MTD_DITHER] != NULL)
        ReadDither(D->Blk[MTD_DITHER], &D->DitherFound);
    if (D->Blk[MTD_GAMMA] != NULL) {
        f->GammaEn = MtdR(D->Blk[MTD_GAMMA], PQ_EN);
        f->GammaCfg = MtdR(D->Blk[MTD_GAMMA], PQ_CFG);
    }
    if (D->Blk[MTD_COLOR] != NULL)
        f->ColorMain = MtdR(D->Blk[MTD_COLOR], COLOR_CFG_MAIN);
    if (D->Blk[MTD_AAL] != NULL) {
        f->AalEn = MtdR(D->Blk[MTD_AAL], PQ_EN);
        f->AalCfg = MtdR(D->Blk[MTD_AAL], PQ_CFG);
    }
    if (D->Blk[MTD_POSTMASK] != NULL) {
        f->PostmaskEn = MtdR(D->Blk[MTD_POSTMASK], PQ_EN);
        f->PostmaskCfg = MtdR(D->Blk[MTD_POSTMASK], PQ_CFG);
    }
    MwMt6789Rec(A, MT_STEP_COLOR_STATE, STATUS_SUCCESS, D->CcorrFound.Cfg | (D->CcorrFound.En & 1u) << 31,
                D->CcorrFound.Size, f->GammaCfg | (f->GammaEn & 1u) << 31,
                D->DitherFound.Cfg | (D->DitherFound.En & 1u) << 31);
    MwMt6789Rec(A, MT_STEP_COLOR_STATE2, STATUS_SUCCESS, f->ColorMain, f->AalCfg | (f->AalEn & 1u) << 31,
                f->PostmaskCfg | (f->PostmaskEn & 1u) << 31, D->DitherFound.Reg[15 - MTC_DITHER_FIRST]);
    D->ColorWhy = why;
    D->ColorUsable = why == MTD_COLOR_WHY_OK;
}

typedef struct _MTD_COLOR_SET {
    MW_MTDISP *D;
    MTC_CCORR Ccorr;
    MTC_DITHER Dither;
    BOOLEAN WriteDither;
} MTD_COLOR_SET;

static BOOLEAN SyncColorWrite(PVOID Context)
{
    MTD_COLOR_SET *s = (MTD_COLOR_SET *)Context;

    if (s->D->Paused)
        return FALSE;
    WriteCcorr(s->D->Blk[MTD_CCORR], &s->Ccorr);
    if (s->WriteDither)
        WriteDither(s->D->Blk[MTD_DITHER], &s->Dither);
    return TRUE;
}

/* What D->ColorActive and D->ColorGains say, into the blocks, in a blank
 * if one comes within two frames. PASSIVE_LEVEL. TRUE if in a blank. */
static BOOLEAN Apply(MW_ADAPTER *A, MW_MTDISP *D)
{
    MTD_COLOR_SET s;
    BOOLEAN blank;

    RtlZeroMemory(&s, sizeof(s));
    s.D = D;
    s.Ccorr = D->ColorActive ? MtcCcorrGains(&D->CcorrFound, (const mtc_u32 *)D->ColorGains, A->Fb.Width,
                                             A->Fb.Height)
                             : D->CcorrFound;
    if (D->ColorActive && D->ColorDither && !MtcDitherOn(&D->DitherFound)) {
        s.Dither = MtcDither8(&D->DitherFound, A->Fb.Width, A->Fb.Height);
        s.WriteDither = TRUE;
        D->DitherSet = TRUE;
    } else if (D->DitherSet && (!D->ColorActive || !D->ColorDither)) {
        s.Dither = D->DitherFound;
        s.WriteDither = TRUE;
        D->DitherSet = FALSE;
    }
    blank = MtdWaitBlank(A, D, 40000);
    if (!MwSynchronize(A, SyncColorWrite, &s))
        return FALSE;
    if (!blank)
        D->ColorUnsynced++;
    D->ColorSets++;
    return blank;
}

/* The gamma ramp of UpdateActiveVidPnPresentPath (display.c),
 * PASSIVE_LEVEL. */
NTSTATUS MwColorGamma(MW_ADAPTER *A, const D3DKMDT_GAMMA_RAMP *Ramp)
{
    MW_MTDISP *D = A->Mt.Disp;
    ULONG gains[3] = { MTC_Q16_ONE, MTC_Q16_ONE, MTC_Q16_ONE };
    int kind;
    BOOLEAN was, blank = FALSE;
    NTSTATUS st = STATUS_SUCCESS;

    switch (Ramp->Type) {
    case D3DDDI_GAMMARAMP_UNINITIALIZED:
        return STATUS_SUCCESS;
    case D3DDDI_GAMMARAMP_DEFAULT:
        kind = MTC_RAMP_IDENTITY;
        break;
    case D3DDDI_GAMMARAMP_RGB256x3x16: {
        const D3DDDI_GAMMA_RAMP_RGB256x3x16 *r = Ramp->Data.pRgb256x3x16;
        if (r == NULL || Ramp->DataSize < sizeof(*r))
            return STATUS_INVALID_PARAMETER;
        kind = MtcRampKind(r->Red, r->Green, r->Blue, (mtc_u32 *)gains);
        break;
    }
    default:
        kind = MTC_RAMP_OTHER;
        break;
    }
    if (D == NULL || !D->ColorUsable)
        return kind == MTC_RAMP_IDENTITY ? STATUS_SUCCESS : STATUS_GRAPHICS_GAMMA_RAMP_NOT_SUPPORTED;
    if (kind == MTC_RAMP_OTHER) {
        if (++D->ColorRefused <= 8)
            MwMt6789Rec(A, MT_STEP_COLOR_SET, STATUS_GRAPHICS_GAMMA_RAMP_NOT_SUPPORTED, (ULONG)Ramp->Type, 0, 0,
                        D->ColorRefused);
        return STATUS_GRAPHICS_GAMMA_RAMP_NOT_SUPPORTED;
    }
    if (kind == MTC_RAMP_IDENTITY)
        gains[0] = gains[1] = gains[2] = MTC_Q16_ONE;
    was = D->ColorActive;
    if (was == (kind == MTC_RAMP_GAINS) && RtlEqualMemory(gains, D->ColorGains, sizeof(gains)))
        return STATUS_SUCCESS;
    if (!was && kind == MTC_RAMP_IDENTITY) {
        RtlCopyMemory(D->ColorGains, gains, sizeof(gains));
        return STATUS_SUCCESS;
    }
    RtlCopyMemory(D->ColorGains, gains, sizeof(gains));
    D->ColorActive = kind == MTC_RAMP_GAINS;
    /* Out of D0 no register is touched; D0 again writes it (MtdColorResume). */
    if (!D->Paused)
        blank = Apply(A, D);
    if (D->ColorSets <= 8 || was != D->ColorActive)
        MwMt6789Rec(A, MT_STEP_COLOR_SET, st,
                    (ULONG)Ramp->Type | (ULONG)kind << 8 | (blank ? 1u : 0) << 16 | (D->DitherSet ? 1u : 0) << 17,
                    MtcCoefFromGain(gains[0]) | MtcCoefFromGain(gains[1]) << 16, MtcCoefFromGain(gains[2]),
                    D->ColorSets);
    return st;
}

/* DXGK_DRIVERCAPS.GammaRampCaps (adapter.c). */
BOOLEAN MwColorGammaCap(MW_ADAPTER *A)
{
    MW_MTDISP *D = A->Mt.Disp;
    return D != NULL && D->ColorUsable;
}

/* D0 again (MwScanPower): a ramp set before, or during D3, written. */
void MtdColorResume(MW_ADAPTER *A, MW_MTDISP *D)
{
    if (D->ColorUsable && (D->ColorActive || D->DitherSet))
        (void)Apply(A, D);
}

/* The stop: the blocks as the firmware left them. */
void MtdColorStop(MW_ADAPTER *A, MW_MTDISP *D)
{
    if (!D->ColorUsable || D->Paused || (!D->ColorActive && !D->DitherSet))
        return;
    D->ColorActive = FALSE;
    (void)Apply(A, D);
}

#endif /* MALI_SOC_MT6789 */
