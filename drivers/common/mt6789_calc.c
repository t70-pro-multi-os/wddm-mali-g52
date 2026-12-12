// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789's tables and checks (mt6789.h): no WDK call beyond the
 * interlocked operations, so tests/mt6789-host builds this file as it is.
 */
#define MT6789_NO_HOST
#include "mt6789.h"

/* ---- resources ---- */

NTSTATUS MtResPick(const MT_RES *Res, ULONG Count, MT_RES_PICK *Pick)
{
    static const struct { ULONG64 Pa; ULONG Size; ULONG Have; } known[] = {
        { MT_GPU_PA, MT_GPU_SIZE, MT_HAVE_GPU },
        { MT_MFGTOP_PA, MT_MFGTOP_SIZE, MT_HAVE_MFGTOP },
        { MT_OVL_PA, 0x2000u, MT_HAVE_OVL },
        { MT_DSI_PA, 0x1000u, MT_HAVE_DSI },
        { MT_PWM_PA, 0x1000u, MT_HAVE_PWM },
    };
    BOOLEAN twice = FALSE;

    RtlZeroMemory(Pick, sizeof(*Pick));
    for (ULONG i = 0; i < Count; i++) {
        ULONG k;
        for (k = 0; k < ARRAYSIZE(known); k++)
            if (Res[i].Start == known[k].Pa)
                break;
        if (k == ARRAYSIZE(known)) {
            Pick->Unknown++;
            continue;
        }
        if (Res[i].Length < known[k].Size) {
            Pick->Short++;
            continue;
        }
        if (Pick->Have & known[k].Have)
            twice = TRUE;
        Pick->Have |= known[k].Have;
        if (known[k].Have == MT_HAVE_GPU)
            Pick->Gpu = i;
        else if (known[k].Have == MT_HAVE_MFGTOP)
            Pick->MfgTop = i;
    }
    if (twice || (Pick->Have & (MT_HAVE_GPU | MT_HAVE_MFGTOP)) != (MT_HAVE_GPU | MT_HAVE_MFGTOP))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    return STATUS_SUCCESS;
}

/* ---- the operating points ---- */

/* kHz, VGPU and VSRAM_GPU in uV, post-divider as 2^n: the 45 rows of the
 * stock table in its order (the module keeps the rails in 10 uV). */
const MT_OPP MtOpp[MT_OPP_COUNT] = {
    { 1100000, 900000, 900000, 1 }, { 1086000, 893750, 893750, 1 }, { 1072000, 887500, 887500, 1 },
    { 1058000, 881250, 881250, 1 }, { 1045000, 875000, 875000, 1 }, { 1031000, 868750, 868750, 1 },
    { 1017000, 862500, 862500, 1 }, { 1003000, 856250, 856250, 1 }, {  990000, 850000, 850000, 1 },
    {  976000, 843750, 843750, 1 }, {  962000, 831250, 831250, 1 }, {  948000, 825000, 825000, 2 },
    {  935000, 818750, 818750, 2 }, {  921000, 812500, 812500, 2 }, {  907000, 806250, 806250, 2 },
    {  893000, 800000, 800000, 2 }, {  880000, 793750, 793750, 2 }, {  868000, 787500, 787500, 2 },
    {  857000, 781250, 781250, 2 }, {  846000, 775000, 775000, 2 }, {  835000, 768750, 768750, 2 },
    {  823000, 762500, 762500, 2 }, {  812000, 756250, 756250, 2 }, {  801000, 756250, 756250, 2 },
    {  790000, 750000, 750000, 2 }, {  778000, 743750, 750000, 2 }, {  767000, 737500, 750000, 2 },
    {  756000, 731250, 750000, 2 }, {  745000, 725000, 750000, 2 }, {  733000, 718750, 750000, 2 },
    {  722000, 712500, 750000, 2 }, {  711000, 706250, 750000, 2 }, {  700000, 700000, 750000, 2 },
    {  674000, 700000, 750000, 2 }, {  648000, 700000, 750000, 2 }, {  622000, 693750, 750000, 2 },
    {  596000, 693750, 750000, 2 }, {  570000, 693750, 750000, 2 }, {  545000, 687500, 750000, 2 },
    {  519000, 687500, 750000, 2 }, {  493000, 687500, 750000, 2 }, {  467000, 681250, 750000, 2 },
    {  441000, 681250, 750000, 2 }, {  415000, 681250, 750000, 2 }, {  390000, 675000, 750000, 2 },
};

/* The stock module's PCW (__gpufreq_compute_pcw): kHz times the
 * post-divider, 14 fraction bits, over the 26 MHz reference, truncated.
 * The VCO has to stay in 1.5..3.8 GHz. */
ULONG MtPllCon1(ULONG Khz, ULONG Posdiv)
{
    ULONG64 vcoKhz, pcw;

    if (Posdiv > 4)
        return 0;
    vcoKhz = (ULONG64)Khz << Posdiv;
    if (vcoKhz < 1500000 || vcoKhz > 3800000)
        return 0;
    pcw = (vcoKhz << 14) / 26000;
    if (pcw > 0x3FFFFF)
        return 0;
    return (Posdiv << 24) | (ULONG)pcw;
}

ULONG MtPllHz(ULONG Con1)
{
    ULONG64 vco = (26000000ULL * (Con1 & 0x3FFFFFu)) >> 14;
    return (ULONG)(vco >> ((Con1 >> 24) & 7u));
}

BOOLEAN MtRailSel(ULONG Uv, ULONG *Sel)
{
    if (Uv < 500000 || (Uv - 500000) % 6250 != 0 || (Uv - 500000) / 6250 > 0x7F)
        return FALSE;
    *Sel = (Uv - 500000) / 6250;
    return TRUE;
}

BOOLEAN MtRailPairInTable(ULONG VgpuUv, ULONG VsramUv)
{
    for (ULONG i = 0; i < MT_OPP_COUNT; i++)
        if (MtOpp[i].VgpuUv == VgpuUv && MtOpp[i].VsramUv == VsramUv)
            return TRUE;
    return FALSE;
}

BOOLEAN MtRailInTable(ULONG Rail, ULONG Uv)
{
    for (ULONG i = 0; i < MT_OPP_COUNT; i++)
        if ((Rail == 0 ? MtOpp[i].VgpuUv : MtOpp[i].VsramUv) == Uv)
            return TRUE;
    return FALSE;
}

/* ---- the firmware framebuffer ---- */

#define MT_FB_MAX_BYTES         (64u * 1024u * 1024u)

BOOLEAN MtDfbiValid(const MT_DFBI *D)
{
    ULONG64 end;

    if (D->Ready != 1 || D->Revision != 1 || D->Format != 1 || D->Reserved != 0)
        return FALSE;
    if (D->Base < 0x40000000ULL || (D->Base & 4095) != 0 || D->Base >= (1ULL << 36))
        return FALSE;
    if (D->RegionSize > (1ULL << 36) - D->Base || D->RegionSize > MT_FB_MAX_BYTES)
        return FALSE;
    end = D->Base + D->RegionSize;
    if (D->Base < 0x43F80000ULL && end > 0x43F7F000ULL)
        return FALSE;   /* the firmware's own record page */
    if (D->Width == 0 || D->Height == 0 || D->Width > 4096 || D->Height > 4096)
        return FALSE;
    if (D->Pitch < D->Width * 4 || (D->Pitch & 3) != 0 || D->Pitch > 65536)
        return FALSE;
    return (ULONG64)D->Pitch * D->Height <= D->RegionSize;
}

ULONG MtFbFormat(ULONG D3dFormat, ULONG Width, ULONG Pitch)
{
    switch (D3dFormat) {
    case MT_D3DFMT_A8R8G8B8:
    case MT_D3DFMT_X8R8G8B8:
        return D3dFormat;
    case MT_D3DFMT_R8G8B8:
        /* 24-bit by name, 32-bit in memory: only when the pitch says so. */
        return Width != 0 && Width <= 16384 && Pitch == Width * 4 ? MT_D3DFMT_X8R8G8B8 : 0;
    default:
        return 0;
    }
}

ULONG MtFbCompare(const MT_DFBI *D, ULONG64 Pa, ULONG Width, ULONG Height, ULONG Pitch, ULONG D3dFormat)
{
    ULONG diff = 0;

    if (D->Base != Pa)
        diff |= MT_FB_DIFF_BASE;
    if (D->Width != Width)
        diff |= MT_FB_DIFF_WIDTH;
    if (D->Height != Height)
        diff |= MT_FB_DIFF_HEIGHT;
    if (D->Pitch != Pitch)
        diff |= MT_FB_DIFF_PITCH;
    if (MtFbFormat(D3dFormat, Width, Pitch) == 0)
        diff |= MT_FB_DIFF_FORMAT;  /* DFBI Format 1 is 32-bit BGRX */
    if ((ULONG64)Pitch * Height > D->RegionSize)
        diff |= MT_FB_DIFF_SIZE;
    return diff;
}

/* ---- the record ---- */

void MtRecAdopt(PUCHAR Buf, ULONG Bytes)
{
    MT_REC_HEADER *h = (MT_REC_HEADER *)Buf;

    if (Bytes != MT_REC_BYTES || h->Magic != MT_REC_MAGIC || h->Version != MT_REC_VERSION ||
        h->HeaderSize != sizeof(MT_REC_HEADER) || h->EntrySize != sizeof(MT_REC_ENTRY) ||
        h->Capacity != MT_REC_CAPACITY) {
        RtlZeroMemory(Buf, MT_REC_BYTES);
        h->Magic = MT_REC_MAGIC;
        h->Version = MT_REC_VERSION;
        h->HeaderSize = sizeof(MT_REC_HEADER);
        h->EntrySize = sizeof(MT_REC_ENTRY);
        h->Capacity = MT_REC_CAPACITY;
    }
    h->Session++;
}

ULONG MtRecAppend(PUCHAR Buf, UCHAR Writer, ULONG Step, NTSTATUS Status, ULONG TimeMs,
                  ULONG A, ULONG B, ULONG C, ULONG D)
{
    MT_REC_HEADER *h = (MT_REC_HEADER *)Buf;
    ULONG seq = (ULONG)InterlockedIncrement(&h->Next);
    MT_REC_ENTRY *e = (MT_REC_ENTRY *)(Buf + sizeof(*h)) + (seq - 1) % MT_REC_CAPACITY;

    /* Seq 0 marks the entry as being written; the real one goes in last,
     * so a copy taken meanwhile shows the entry missing, not mixed. */
    e->Seq = 0;
    KeMemoryBarrier();
    e->Writer = Writer;
    e->Session = (UCHAR)h->Session;
    e->Step = (USHORT)Step;
    e->Status = (ULONG)Status;
    e->TimeMs = TimeMs;
    e->V[0] = A;
    e->V[1] = B;
    e->V[2] = C;
    e->V[3] = D;
    KeMemoryBarrier();
    e->Seq = seq;
    return seq;
}

NTSTATUS MtGpuTimeCheck(BOOLEAN Running, ULONG64 GpuWindow, ULONG64 CntWindow, LONG64 GapLag, ULONG64 CntGap)
{
    ULONG64 skew = GpuWindow > CntWindow ? GpuWindow - CntWindow : CntWindow - GpuWindow;
    ULONG64 lag = GapLag < 0 ? (ULONG64)-GapLag : (ULONG64)GapLag;

    if (!Running)
        return STATUS_IO_TIMEOUT;
    if (CntWindow == 0)
        return STATUS_INVALID_PARAMETER;
    if (GpuWindow == 0)
        return STATUS_DEVICE_NOT_READY;
    if (skew > CntWindow / 100)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (lag > CntGap / 100 + 16)
        return STATUS_NOT_SUPPORTED;
    return STATUS_SUCCESS;
}

BOOLEAN MtRecHard(ULONG Step, NTSTATUS Status)
{
    ULONG s = Step & ~MT_STEP_BEGIN;

    if ((Step & MT_STEP_BEGIN) != 0 || !NT_SUCCESS(Status))
        return TRUE;
    switch (s) {
    case MT_STEP_ON_DONE:
    case MT_STEP_OFF_DONE:
    case MT_STEP_UNWIND:
    case MT_STEP_CLEAR:
    case MT_STEP_START_DONE:
    case MT_STEP_STOP:
    case MT_STEP_GUARD:
    case MT_STEP_PROBATION:
    case 0x57u:                 /* MK_STEP_GPU_READY: the GPU's start came back */
    case 0x58u:                 /* MK_STEP_GPU_OFF: its cores went down */
        return TRUE;
    default:
        return FALSE;
    }
}

/* ---- the start guard ---- */

BOOLEAN MtStepInSequence(ULONG Step)
{
    ULONG s = Step & ~MT_STEP_BEGIN;

    return (s >= MT_STEP_RAIL_SELECT && s <= MT_STEP_CLEAR) || (s >= 0x50u && s <= 0x60u);
}

void MtGuardScan(const UCHAR *Buf, MT_GUARD *G)
{
    const MT_REC_HEADER *h = (const MT_REC_HEADER *)Buf;
    const MT_REC_ENTRY *e = (const MT_REC_ENTRY *)(Buf + sizeof(*h));
    ULONG next = (ULONG)h->Next;
    ULONG oldest = next > MT_REC_CAPACITY ? next - MT_REC_CAPACITY + 1 : 1;

    RtlZeroMemory(G, sizeof(*G));
    /* Newest first. oldest is at least 1, so seq stops at 0 at the latest. */
    for (ULONG seq = next; seq >= oldest; seq--) {
        const MT_REC_ENTRY *x = &e[(seq - 1) % MT_REC_CAPACITY];
        ULONG step = x->Step & ~MT_STEP_BEGIN;

        if (x->Seq != seq)
            continue;
        if (step == MT_STEP_GUARD) {
            /* One that let its start go on says nothing: what came after
             * it does. Nor does one the probation refused: nothing had
             * hung. One that refused for a hang carries the step. */
            if (NT_SUCCESS((NTSTATUS)x->Status) || x->V[3] == MT_GUARD_PROBATION)
                continue;
            G->Hung = TRUE;
            G->Step = x->V[0];
            G->Seq = x->V[1];
            G->Who = x->V[2];
            return;
        }
        if (!MtStepInSequence(step))
            continue;
        G->Hung = (x->Step & MT_STEP_BEGIN) != 0;
        G->Step = step;
        G->Seq = seq;
        G->Who = (ULONG)x->Writer | (ULONG)x->Session << 8;
        return;
    }
}

void MtProbationCount(const MT_GUARD_IO *Io, MT_PROBATION *P)
{
    ULONG limit = 0, boots = 0;

    RtlZeroMemory(P, sizeof(*P));
    if (Io == NULL || Io->ProbRead == NULL || Io->ProbWrite == NULL || !Io->ProbRead(Io->Ctx, &limit, &boots) ||
        limit == 0)
        return;
    P->Set = TRUE;
    P->Limit = limit;
    P->Boots = boots == 0xFFFFFFFFu ? boots : boots + 1;
    P->Written = Io->ProbWrite(Io->Ctx, P->Boots);
}

BOOLEAN MtProbationRefuses(const MT_PROBATION *P)
{
    return P->Set && (!NT_SUCCESS(P->Written) || P->Boots >= P->Limit);
}

NTSTATUS MtGuardDecide(const MT_GUARD *G, const MT_GUARD_IO *Io, BOOLEAN Probation, ULONG V[4])
{
    ULONG value = 0;
    BOOLEAN set = Io != NULL && Io->Read(Io->Ctx, &value) && value == 1;

    V[0] = G->Step;
    V[1] = G->Seq;
    V[2] = G->Who;
    if (!G->Hung) {
        /* The override is left for a start the probation lets go on. */
        if (Probation) {
            V[3] = MT_GUARD_PROBATION;
            return MT_GUARD_STATUS;
        }
        V[3] = set && NT_SUCCESS(Io->Clear(Io->Ctx)) ? MT_GUARD_STALE : MT_GUARD_GO;
        return STATUS_SUCCESS;
    }
    /* A hang's refusal, also when the probation refuses too: the GUARD
     * entry carries the step either way, and an override is kept for a
     * start that can use it. */
    if (!set || Probation) {
        V[3] = MT_GUARD_REFUSED;
        return MT_GUARD_STATUS;
    }
    /* Gone from the disk before the try, or no try: a try that hangs
     * again must not be tried again at the next boot. */
    if (!NT_SUCCESS(Io->Clear(Io->Ctx))) {
        V[3] = MT_GUARD_UNCLEARED;
        return MT_GUARD_STATUS;
    }
    V[3] = MT_GUARD_OVERRIDE;
    return STATUS_SUCCESS;
}

NTSTATUS MtGuardRun(const MT_GUARD *G, const MT_GUARD_IO *Io,
                    void (*Rec)(void *Ctx, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D),
                    void *RecCtx)
{
    MT_PROBATION p;
    ULONG v[4];
    NTSTATUS st;

    /* The count is on disk before the verdict, and so before anything of
     * the GPU's power or the display: a start that hangs or leaves the
     * panel dark has been counted. */
    MtProbationCount(Io, &p);
    if (p.Set)
        Rec(RecCtx, MT_STEP_PROBATION, p.Written, p.Boots, p.Limit, 0, 0);
    st = MtGuardDecide(G, Io, MtProbationRefuses(&p), v);
    Rec(RecCtx, MT_STEP_GUARD, st, v[0], v[1], v[2], v[3]);
    return st;
}
