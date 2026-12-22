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
        { MT_RDMA_PA, 0x1000u, MT_HAVE_RDMA },
        { MT_MMSYS_PA, 0x1000u, MT_HAVE_MMSYS },
        { MT_PQ_PA, MT_PQ_SIZE, MT_HAVE_PQ },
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

BOOLEAN MtResFullDisplay(ULONG Have)
{
    return (Have & MT_HAVE_DISPLAY_ALL) == MT_HAVE_DISPLAY_ALL;
}

BOOLEAN MtAcpiBufferBounds(ULONG Length, ULONG Count, ULONG Type, ULONG DataLength,
                           ULONG Capacity, ULONG Head, ULONG BufferType, ULONG Min, ULONG Max)
{
    return Count == 1 && Type == BufferType && Head <= Length && Length <= Capacity &&
           DataLength <= Length - Head && Min <= DataLength && DataLength <= Max;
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

ULONG MtOppTopFor(BOOLEAN Read, ULONG Segment)
{
    return Read && (Segment & 0xFFu) == MT_SEGMENT_MT6789T ? MT_OPP_TOP_T : MT_OPP_TOP;
}

static ULONG Le32(const UCHAR *B)
{
    return (ULONG)B[0] | (ULONG)B[1] << 8 | (ULONG)B[2] << 16 | (ULONG)B[3] << 24;
}

NTSTATUS MtDevinfoWord(const UCHAR *Buf, ULONG Len, ULONG Index, ULONG *Value)
{
    ULONG count;

    *Value = 0;
    if (Buf == NULL || Len == 0)
        return STATUS_NOT_FOUND;
    if (Len < 4u)
        return STATUS_INVALID_PARAMETER;
    count = Le32(Buf);
    /* The count first: words beyond the buffer, or more than the stock
     * provider takes, mean it is not LK's devinfo. */
    if (count > MT_DEVINFO_MAX || count > (Len - 4u) / 4u || Index >= count)
        return STATUS_INVALID_PARAMETER;
    *Value = Le32(Buf + 4u + 4u * Index);
    return STATUS_SUCCESS;
}

ULONG MtDvfsTopFrom(NTSTATUS St, const UCHAR *Buf, ULONG Len, ULONG Setting, ULONG *Source, NTSTATUS *Why)
{
    ULONG kind, word = 0, top;

    if (St == STATUS_OBJECT_NAME_NOT_FOUND) {
        kind = MT_TOP_NO_DEVINFO;               /* no DVIN on GPU0 */
    } else if (!NT_SUCCESS(St)) {
        kind = MT_TOP_DEVINFO_BAD;
    } else {
        St = MtDevinfoWord(Buf, Len, MT_DEVINFO_SEGMENT, &word);
        kind = St == STATUS_NOT_FOUND ? MT_TOP_NO_DEVINFO : NT_SUCCESS(St) ? MT_TOP_SEGMENT : MT_TOP_DEVINFO_BAD;
    }
    if (kind != MT_TOP_SEGMENT)
        word = 0;
    top = MtOppTopFor(kind == MT_TOP_SEGMENT, word);
    if (Setting < MT_OPP_COUNT && Setting > top)
        top = Setting;
    *Source = MT_TOP_SOURCE(kind, word, Setting);
    *Why = St;
    return top;
}

/* The stock module's PCW (__gpufreq_calculate_pcw): the rate in 0.1 MHz
 * times the post-divider, 14 fraction bits, over the 26 MHz reference,
 * rounded to the nearest (clk-pll's __mtk_pll_tuning gives the same for
 * every row). The VCO has to stay in 1.5..3.8 GHz. */
ULONG MtPllCon1(ULONG Khz, ULONG Posdiv)
{
    ULONG64 vcoKhz, pcw;

    if (Posdiv > 4)
        return 0;
    vcoKhz = (ULONG64)Khz << Posdiv;
    if (vcoKhz < 1500000 || vcoKhz > 3800000)
        return 0;
    pcw = (((((ULONG64)(Khz / 100) << Posdiv) << 14) / 26) + 5) / 10;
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

/* ---- operating-point changes ---- */

ULONG MtVsramFor(ULONG VgpuUv)
{
    return VgpuUv > MT_VSRAM_FLOOR_UV ? VgpuUv : MT_VSRAM_FLOOR_UV;
}

BOOLEAN MtOppTableValid(void)
{
    for (ULONG i = 0; i < MT_OPP_COUNT; i++) {
        const MT_OPP *o = &MtOpp[i];
        ULONG sel;

        if (MtPllCon1(o->Khz, o->Posdiv) == 0 || o->Posdiv != (o->Khz >= 962000 ? 1u : 2u))
            return FALSE;
        if (!MtRailSel(o->VgpuUv, &sel) || !MtRailSel(o->VsramUv, &sel) || o->VsramUv != MtVsramFor(o->VgpuUv))
            return FALSE;
        if (o->VsramUv < o->VgpuUv || o->VsramUv - o->VgpuUv > MT_BUCK_DIFF_UV)
            return FALSE;
        if (i != 0 && (o->Khz >= MtOpp[i - 1].Khz || o->VgpuUv > MtOpp[i - 1].VgpuUv))
            return FALSE;
    }
    return TRUE;
}

/* Unsigned as in the module: a VSRAM_GPU below the VGPU never qualifies. */
static BOOLEAN BuckPair(ULONG VgpuUv, ULONG VsramUv)
{
    return VsramUv >= VgpuUv && VsramUv - VgpuUv <= MT_BUCK_DIFF_UV;
}

ULONG MtOppSpringUp(ULONG Cur, ULONG Top)
{
    for (ULONG d = Top; d < MT_OPP_COUNT && Cur < MT_OPP_COUNT; d++)
        if (BuckPair(MtOpp[Cur].VgpuUv, MtOpp[d].VsramUv))
            return d;
    return Cur;
}

ULONG MtOppSpringDown(ULONG Cur, ULONG Top)
{
    for (ULONG d = MT_OPP_COUNT; d-- > Top && Cur < MT_OPP_COUNT;)
        if (BuckPair(MtOpp[d].VgpuUv, MtOpp[Cur].VsramUv))
            return d;
    return Cur;
}

ULONG MtSettleUs(ULONG Rail, ULONG FromUv, ULONG ToUv)
{
    ULONG base = Rail == 0 ? 9u : 8u;

    if (ToUv == FromUv)
        return 0;
    return ToUv > FromUv ? (ToUv - FromUv) / 8000u + base : (FromUv - ToUv) / 4000u + base;
}

/* GPU_ACT_REF_POWER 977 mW at GPU_ACT_REF_FREQ 1100000 kHz and
 * GPU_ACT_REF_VOLT 85000 (10 uV), each ratio in whole percent. */
ULONG MtOppPowerMw(ULONG Opp)
{
    ULONG64 f, v;

    if (Opp >= MT_OPP_COUNT)
        return 0;
    f = (ULONG64)MtOpp[Opp].Khz * 100u / 1100000u;
    v = (ULONG64)(MtOpp[Opp].VgpuUv / 10u) * 100u / 85000u;
    return (ULONG)(977u * f * v * v / (100u * 100u * 100u));
}

ULONG MtOppCapMw(ULONG Percent, ULONG Top)
{
    const ULONG low = MtOppPowerMw(MT_OPP_FIXED);

    return low + (MtOppPowerMw(Top < MT_OPP_FIXED ? Top : MT_OPP_FIXED) - low) * (Percent < 100 ? Percent : 100u) / 100u;
}

ULONG MtOppCapPercent(ULONG Percent, ULONG Top)
{
    const ULONG mw = MtOppCapMw(Percent, Top);

    while (Top < MT_OPP_FIXED && MtOppPowerMw(Top) > mw)
        Top++;
    return Top < MT_OPP_FIXED ? Top : MT_OPP_FIXED;
}

/* ---- the governor ---- */

void MtGovSample(MT_GOV *G, ULONG64 BusyUs, ULONG64 SpanUs)
{
    ULONG i = G->Taken % MT_GOV_HISTORY;

    if (SpanUs == 0)
        return;
    if (BusyUs > SpanUs)
        BusyUs = SpanUs;
    G->Util[i] = (UCHAR)(BusyUs * 100u / SpanUs);
    G->SpanUs[i] = SpanUs > 0xFFFFFFFFu ? 0xFFFFFFFFu : (ULONG)SpanUs;
    G->Taken++;
}

/* gpu_util_history_query_loading: newest first, the oldest sample cut to
 * what is left of the window. */
ULONG MtGovLoad(const MT_GOV *G)
{
    ULONG64 sum = 0, time = 0, load;
    ULONG n = G->Taken < MT_GOV_HISTORY ? G->Taken : MT_GOV_HISTORY;

    for (ULONG k = 0; k < n && time < MT_GOV_WINDOW_US; k++) {
        ULONG i = (G->Taken - 1u - k) % MT_GOV_HISTORY;
        ULONG64 d = G->SpanUs[i], left = MT_GOV_WINDOW_US - time;

        if (d > left)
            d = left;
        sum += (ULONG64)G->Util[i] * d;
        time += d;
    }
    load = time != 0 ? sum / time : 0;
    return load > 100 ? 100u : (ULONG)load;
}

/* ged_dvfs.c: _init_loading_ud_table's thresholds for the row, then the
 * loading-based policy's four cases in its order. */
ULONG MtGovDecide(const MT_GOV *G, ULONG Cur, ULONG Ceiling, ULONG Floor, ULONG *Load)
{
    ULONG load = MtGovLoad(G), up = 100u - MT_GOV_MARGIN, high, low, row;
    LONG next;

    if (Floor > MT_OPP_FIXED)
        Floor = MT_OPP_FIXED;
    if (Ceiling > Floor)
        Ceiling = Floor;
    if (Cur > MT_OPP_FIXED)
        Cur = MT_OPP_FIXED;
    row = Cur < MT_OPP_FIXED ? Cur : MT_OPP_FIXED - 1u;
    high = up < MT_GOV_ULTRA_HIGH ? up : MT_GOV_ULTRA_HIGH;
    low = up * MtOpp[row + 1].Khz / MtOpp[row].Khz;
    if (low < MT_GOV_ULTRA_LOW)
        low = MT_GOV_ULTRA_LOW;
    next = (LONG)Cur;
    if (load >= MT_GOV_ULTRA_HIGH)
        next -= (LONG)MT_GOV_ULTRA_HIGH_STEP;
    else if (load < MT_GOV_ULTRA_LOW)
        next += (LONG)MT_GOV_ULTRA_LOW_STEP;
    else if (load >= high)
        next -= 1;
    else if (load <= low)
        next += 1;
    if (next < (LONG)Ceiling)
        next = (LONG)Ceiling;
    if (next > (LONG)Floor)
        next = (LONG)Floor;
    if (Load != NULL)
        *Load = load;
    return (ULONG)next;
}

/* ---- the GPU's busy time ---- */

void MtLoadRun(MT_LOAD *L, ULONG64 Now)
{
    if (L->Running)
        return;
    InterlockedIncrement(&L->Seq);
    L->Since = Now;
    L->Running = TRUE;
    InterlockedIncrement(&L->Seq);
}

void MtLoadIdle(MT_LOAD *L, ULONG64 Now)
{
    if (!L->Running)
        return;
    InterlockedIncrement(&L->Seq);
    if (Now > L->Since)
        L->Done += Now - L->Since;
    L->Running = FALSE;
    InterlockedIncrement(&L->Seq);
}

BOOLEAN MtLoadBusy(MT_LOAD *L, ULONG64 Now, ULONG64 *Busy)
{
    for (ULONG i = 0; i < MT_LOAD_TRIES; i++) {
        LONG seq = InterlockedCompareExchange(&L->Seq, 0, 0);
        ULONG64 done, since;
        BOOLEAN running;

        if (seq & 1) {
            YieldProcessor();
            continue;
        }
        done = L->Done;
        since = L->Since;
        running = L->Running;
        KeMemoryBarrier();
        if (InterlockedCompareExchange(&L->Seq, 0, 0) == seq) {
            *Busy = done + (running && Now > since ? Now - since : 0);
            return TRUE;
        }
    }
    return FALSE;
}

/* ---- the firmware framebuffer ---- */

#define MT_FB_MAX_BYTES         (64u * 1024u * 1024u)

BOOLEAN MtFwGpuRails(const UCHAR *Buf, ULONG Len, ULONG Uv[2])
{
    ULONG w[MT_FWGPU_BYTES / 4];
    const ULONG *rail = &w[0x44 / 4];

    Uv[0] = Uv[1] = 0;
    if (Buf == NULL || Len != sizeof(w))
        return FALSE;
    RtlCopyMemory(w, Buf, sizeof(w));
    /* "T70G", version 1 with the power-on built in, result 1 (GpuPowerDxe.c
     * REC_*, RES_POWERED); a rail's word: bit 31 on, 30 read, uV below. */
    if (w[0] != 0x47303754u || w[1] != 0x101u || w[2] != 1 || rail[0] >> 30 != 3 || rail[1] >> 30 != 3)
        return FALSE;
    Uv[0] = rail[0] & 0xFFFFFFu;
    Uv[1] = rail[1] & 0xFFFFFFu;
    return TRUE;
}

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
    case MT_STEP_RPM_OFF:
    case MT_STEP_RPM_ON:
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

    return (s >= MT_STEP_RAIL_SELECT && s <= MT_STEP_CLEAR) || (s >= 0x50u && s <= 0x60u) ||
           s == MT_STEP_SPM_ENTER || s == MT_STEP_SPM_LEAVE || s == MT_STEP_SCAN_MODE || s == MT_STEP_PANEL_PWM ||
           s == MT_STEP_PANEL_DSI || s == MT_STEP_RPM_OFF || s == MT_STEP_RPM_ON;
}

/* The build that wrote entry Seq (its Who): V[0] of its session's START, at
 * or before it. 0 when that has left the ring, and for malikm, whose START
 * has something else there. */
static ULONG StartBuild(const MT_REC_HEADER *H, ULONG Oldest, ULONG Seq, ULONG Who)
{
    const MT_REC_ENTRY *e = (const MT_REC_ENTRY *)(H + 1);

    if ((UCHAR)Who != 'W' || Seq > (ULONG)H->Next)
        return 0;
    for (; Seq >= Oldest; Seq--) {
        const MT_REC_ENTRY *x = &e[(Seq - 1) % MT_REC_CAPACITY];
        if (x->Seq == Seq && x->Step == MT_STEP_START && ((ULONG)x->Writer | (ULONG)x->Session << 8) == (USHORT)Who)
            return (USHORT)x->V[0];
    }
    return 0;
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
            G->Who = (USHORT)x->V[2];
            G->Build = x->V[2] >> 16;
            if (G->Build == 0)
                G->Build = StartBuild(h, oldest, G->Seq, G->Who);
            return;
        }
        if (!MtStepInSequence(step))
            continue;
        G->Hung = (x->Step & MT_STEP_BEGIN) != 0;
        G->Step = step;
        G->Seq = seq;
        G->Who = (ULONG)x->Writer | (ULONG)x->Session << 8;
        G->Build = StartBuild(h, oldest, seq, G->Who);
        return;
    }
}

void MtProbationCount(const MT_GUARD_IO *Io, ULONG Build, MT_PROBATION *P)
{
    ULONG limit = 0, boots = 0, build = 0;

    RtlZeroMemory(P, sizeof(*P));
    if (Io == NULL || Io->ProbRead == NULL || Io->ProbWrite == NULL ||
        !Io->ProbRead(Io->Ctx, &limit, &boots, &build) || limit == 0)
        return;
    if (build != Build)
        boots = 0;
    P->Set = TRUE;
    P->Limit = limit;
    P->Boots = boots == 0xFFFFFFFFu ? boots : boots + 1;
    P->Written = Io->ProbWrite(Io->Ctx, P->Boots, Build);
}

BOOLEAN MtProbationRefuses(const MT_PROBATION *P)
{
    return P->Set && (!NT_SUCCESS(P->Written) || P->Boots >= P->Limit);
}

NTSTATUS MtGuardDecide(const MT_GUARD *G, ULONG Build, const MT_GUARD_IO *Io, BOOLEAN Probation, ULONG V[4])
{
    ULONG value = 0;
    BOOLEAN set = Io != NULL && Io->Read(Io->Ctx, &value) && value == 1;

    V[0] = G->Step;
    V[1] = G->Seq;
    V[2] = G->Who | G->Build << 16;
    if (!G->Hung) {
        /* The override is left for a start the probation lets go on. */
        if (Probation) {
            V[3] = MT_GUARD_PROBATION;
            return MT_GUARD_STATUS;
        }
        V[3] = set && NT_SUCCESS(Io->Clear(Io->Ctx)) ? MT_GUARD_STALE : MT_GUARD_GO;
        return STATUS_SUCCESS;
    }
    /* Another build's hang says nothing of this one. */
    if ((USHORT)Build != 0 && G->Build != 0 && (USHORT)Build != G->Build && !Probation) {
        if (set)
            (void)Io->Clear(Io->Ctx);
        V[3] = MT_GUARD_OTHER;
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

NTSTATUS MtGuardRun(const MT_GUARD *G, ULONG Build, const MT_GUARD_IO *Io,
                    void (*Rec)(void *Ctx, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D),
                    void *RecCtx, BOOLEAN *Trial)
{
    MT_PROBATION p;
    ULONG v[4];
    NTSTATUS st;

    /* The count is on disk before the verdict, and so before anything of
     * the GPU's power or the display: a start that hangs or leaves the
     * panel dark has been counted. */
    MtProbationCount(Io, Build, &p);
    if (p.Set)
        Rec(RecCtx, MT_STEP_PROBATION, p.Written, p.Boots, p.Limit, Build, 0);
    st = MtGuardDecide(G, Build, Io, MtProbationRefuses(&p), v);
    Rec(RecCtx, MT_STEP_GUARD, st, v[0], v[1], v[2], v[3]);
    *Trial = p.Set || v[3] == MT_GUARD_OVERRIDE || v[3] == MT_GUARD_OTHER;
    return st;
}
