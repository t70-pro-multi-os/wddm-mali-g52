// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789 code on the host: drivers/common/mt6789_power.c against a
 * model of the SoC (model.c), and mt6789_calc.c and malimmu_calc.h as they
 * are. Run under ASan/UBSan. What is checked:
 *
 *   - the power sequence's order, from a cold SoC, from what the firmware
 *     leaves, from a GPU left on and from one left half on;
 *   - a failure at every single access of power-on and power-off, and every
 *     point the hardware can stick at: nothing new is left on, nothing is
 *     done in an order the hardware would not survive, and only the steps
 *     where going on could hang the bus leave the lease poisoned;
 *   - the page-table encodings of both formats, GPU0's resources by address,
 *     the framebuffer's format and DFBI checks, and the record's ring.
 */
#include <stdio.h>
#include <stddef.h>
#include <pthread.h>
#include "model.h"
#include "malimmu_calc.h"

static int fails, checks;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);             \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* ---- the tables ---- */

static void TestTables(void)
{
    const MT_OPP *o = &MtOpp[MT_OPP_FIXED];
    ULONG sel;

    CHECK(o->Khz == 390000 && o->VgpuUv == 675000 && o->VsramUv == 750000 && o->Posdiv == 2, "fixed point");
    CHECK(MtPllCon1(390000, 2) == 0x020F0000, "390 MHz CON1 0x%x", MtPllCon1(390000, 2));
    CHECK(MtPllHz(0x020F0000) == 390000000, "390 MHz back %u", MtPllHz(0x020F0000));
    CHECK(MtRailSel(675000, &sel) && sel == 28, "VGPU selector");
    CHECK(MtRailSel(750000, &sel) && sel == 40, "VSRAM selector");
    CHECK(!MtRailSel(676000, &sel) && !MtRailSel(400000, &sel) && !MtRailSel(1300000, &sel), "off-step voltages");
    for (ULONG i = 0; i < MT_OPP_COUNT; i++) {
        ULONG c = MtPllCon1(MtOpp[i].Khz, MtOpp[i].Posdiv), hz = MtPllHz(c);
        CHECK(c != 0 && hz <= MtOpp[i].Khz * 1000u && MtOpp[i].Khz * 1000u - hz < 2000, "row %u: CON1 0x%x %u Hz", i,
              c, hz);
        CHECK(MtRailSel(MtOpp[i].VgpuUv, &sel) && MtRailSel(MtOpp[i].VsramUv, &sel), "row %u off-step", i);
        CHECK(MtOpp[i].VsramUv >= MtOpp[i].VgpuUv, "row %u: VSRAM below VGPU", i);
        CHECK(i == 0 || MtOpp[i].Khz < MtOpp[i - 1].Khz, "row %u out of order", i);
    }
    CHECK(MtOpp[10].Khz == 962000 && MtOpp[10].VgpuUv == 831250 && MtOpp[10].Posdiv == 1, "row 10 as stock");
    CHECK(MtRailPairInTable(675000, 750000) && !MtRailPairInTable(675000, 675000), "pairs");
    CHECK(MtRailInTable(0, 900000) && !MtRailInTable(0, 650000) && !MtRailInTable(1, 700000), "columns");
}

/* ---- page tables ---- */

static void TestMmu(void)
{
    const mkm_u64 pa = 0x12345000ULL;

    CHECK(MkmTable(pa) == (pa | 3), "table");
    CHECK(MkmLeaf(MKM_AARCH64_4K, pa, 0, 0) == (pa | 0xF47), "a64 rw");
    CHECK(MkmLeaf(MKM_AARCH64_4K, pa, 1, 0) == (pa | 0xFC7), "a64 ro");
    CHECK(MkmLeaf(MKM_AARCH64_4K, pa, 0, 1) == (pa | 0xF47 | 3ULL << 53), "a64 nx");
    CHECK(MkmLeaf(MKM_LPAE, pa, 0, 0) == (pa | 0x2C5), "lpae rw");
    CHECK(MkmLeaf(MKM_LPAE, pa, 1, 0) == (pa | 0x245), "lpae ro");
    CHECK(MkmLeaf(MKM_LPAE, pa, 0, 1) == (pa | 0x2C5 | 1ULL << 54), "lpae nx");
    CHECK(MkmLeaf(MKM_AARCH64_4K, pa | 0xFFF | 1ULL << 50, 0, 0) == (pa | 0xF47), "address bits only");
    for (int f = 0; f < 2; f++)
        for (int ro = 0; ro < 2; ro++)
            for (int nx = 0; nx < 2; nx++) {
                int a = MkmLeafAccess(f, MkmLeaf(f, pa, ro, nx));
                CHECK(a == (1 | (ro ? 0 : 2) | (nx ? 0 : 4)), "format %d ro %d nx %d: access %d", f, ro, nx, a);
            }
    CHECK(MkmLeafAccess(MKM_AARCH64_4K, pa | 0xB47) == 0, "no access flag: not mapped");
    CHECK(MkmMemattr(MKM_AARCH64_4K) == 0x4C4C4C4C8C4C8F4CULL, "a64 memattr 0x%llx",
          (unsigned long long)MkmMemattr(MKM_AARCH64_4K));
    CHECK(MkmMemattr(MKM_LPAE) == 0x00888D88ULL, "lpae memattr");
    CHECK(MkmMairToMemattr(MKM_A64_MAIR, 1) == 0x4C4C4C4C9C4C9F4CULL, "coherent memattr");
    CHECK(MkmTranscfg(MKM_AARCH64_4K) == 0x420001C6ULL, "a64 transcfg");
    CHECK(MkmTranscfg(MKM_LPAE) == 0, "lpae transcfg");
    CHECK(MkmTranstab(MKM_AARCH64_4K, 0x80001000ULL) == 0x80001000ULL, "a64 transtab");
    CHECK(MkmTranstab(MKM_LPAE, 0x80001000ULL) == 0x80001007ULL, "lpae transtab");
    CHECK(MkmLockRegion(0x1000, 0x1000) == 0xE, "lock 4K");
    CHECK(MkmLockRegion(0x10000000, 0x200000) == 0x10000014ULL, "lock 2M");
    CHECK(MkmLockRegion(0x0FFFF000, 0x2000) == 0x1C, "lock across 256M");
}

/* ---- resources ---- */

static void TestResources(void)
{
    const MT_RES all[] = {
        { MT_GPU_PA, 0x4000 }, { MT_MFGTOP_PA, 0x1000 }, { MT_OVL_PA, 0x2000 }, { MT_DSI_PA, 0x1000 },
        { MT_PWM_PA, 0x1000 },
    };
    MT_RES r[6];
    MT_RES_PICK p;

    CHECK(MtResPick(all, 5, &p) == STATUS_SUCCESS && p.Gpu == 0 && p.MfgTop == 1 && p.Have == 0x1F, "in order");
    for (int i = 0; i < 5; i++)
        r[i] = all[4 - i];
    CHECK(MtResPick(r, 5, &p) == STATUS_SUCCESS && p.Gpu == 4 && p.MfgTop == 3, "reversed");
    /* The upstream layout's second range is a backlight PWM; here it is
     * named by its address and nothing else. */
    r[0] = all[0];
    r[1] = all[4];
    r[2] = all[1];
    CHECK(MtResPick(r, 3, &p) == STATUS_SUCCESS && p.Gpu == 0 && p.MfgTop == 2 && (p.Have & MT_HAVE_PWM), "PWM second");
    CHECK(MtResPick(all, 1, &p) == STATUS_DEVICE_CONFIGURATION_ERROR && p.Have == MT_HAVE_GPU, "no MFG_TOP");
    r[0] = all[0];
    r[0].Length = 0x1000;
    r[1] = all[1];
    CHECK(MtResPick(r, 2, &p) == STATUS_DEVICE_CONFIGURATION_ERROR && p.Short == 1, "short GPU");
    r[0] = all[0];
    r[1] = all[1];
    r[2] = all[0];
    CHECK(MtResPick(r, 3, &p) == STATUS_DEVICE_CONFIGURATION_ERROR, "GPU twice");
    r[2].Start = 0x11000000;
    CHECK(MtResPick(r, 3, &p) == STATUS_SUCCESS && p.Unknown == 1, "unknown range");
    CHECK(MtResPick(r, 0, &p) == STATUS_DEVICE_CONFIGURATION_ERROR && p.Have == 0, "none");
    /* maliwddm's scan-out and colour ranges (docs/MT6789-DISPLAY.md), and
     * OVL0 and OVL0_2L listed together with RDMA0. */
    {
        const MT_RES disp[] = {
            { MT_GPU_PA, 0x4000 }, { MT_MFGTOP_PA, 0x1000 }, { MT_OVL_PA, 0x3000 }, { MT_DSI_PA, 0x1000 },
            { MT_MMSYS_PA, 0x1000 }, { MT_PQ_PA, 0x7000 }, { MT_RDMA_PA, 0x1000 },
        };
        CHECK(MtResPick(disp, 7, &p) == STATUS_SUCCESS && p.Unknown == 0 && p.Short == 0 &&
                  p.Have == (MT_HAVE_GPU | MT_HAVE_MFGTOP | MT_HAVE_OVL | MT_HAVE_DSI | MT_HAVE_MMSYS | MT_HAVE_PQ |
                             MT_HAVE_RDMA),
              "display ranges: 0x%X", (unsigned)p.Have);
        CHECK(MtResPick(disp, 6, &p) == STATUS_SUCCESS && !(p.Have & MT_HAVE_RDMA), "RDMA0 inside OVL's range");
        r[0] = disp[0];
        r[1] = disp[1];
        r[2] = disp[5];
        r[2].Length = 0x5000;
        CHECK(MtResPick(r, 3, &p) == STATUS_SUCCESS && p.Short == 1 && !(p.Have & MT_HAVE_PQ), "colour range short");
    }
}

/* ---- the framebuffer ---- */

static void TestFramebuffer(void)
{
    const MT_DFBI good = { 1, 1, 0x7E000000ULL, 8960ULL * 1400, 2240, 1400, 8960, 1, 0 };
    MT_DFBI d;

    CHECK(MtDfbiValid(&good), "panel DFBI");
#define BAD(field, value, what) do { d = good; d.field = value; CHECK(!MtDfbiValid(&d), what); } while (0)
    BAD(Ready, 0, "not ready");
    BAD(Revision, 2, "revision");
    BAD(Format, 2, "format");
    BAD(Reserved, 1, "reserved");
    BAD(Base, 0x3FFFF000ULL, "below DRAM");
    BAD(Base, 0x7E000800ULL, "unaligned");
    BAD(Base, 1ULL << 36, "past 36 bits");
    BAD(Base, 0x43F00000ULL, "over the firmware record page");
    BAD(RegionSize, 65ULL << 20, "past 64 MiB");
    BAD(RegionSize, 8960ULL * 1399, "smaller than the picture");
    BAD(Pitch, 8956, "pitch below width");
    BAD(Pitch, 8962, "pitch not words");
    BAD(Width, 0, "no width");
    BAD(Height, 4097, "too tall");
#undef BAD
    d = good;
    d.Pitch = 65540;
    d.RegionSize = 65540ULL * 10;
    d.Height = 10;
    CHECK(!MtDfbiValid(&d), "pitch past 64 KiB");

    CHECK(MtFbFormat(MT_D3DFMT_X8R8G8B8, 2240, 8960) == MT_D3DFMT_X8R8G8B8, "X8R8G8B8");
    CHECK(MtFbFormat(MT_D3DFMT_A8R8G8B8, 2240, 8960) == MT_D3DFMT_A8R8G8B8, "A8R8G8B8");
    CHECK(MtFbFormat(MT_D3DFMT_R8G8B8, 2240, 8960) == MT_D3DFMT_X8R8G8B8, "R8G8B8 at 4 bytes a pixel");
    CHECK(MtFbFormat(MT_D3DFMT_R8G8B8, 2240, 6720) == 0, "R8G8B8 packed");
    CHECK(MtFbFormat(MT_D3DFMT_R8G8B8, 2240, 9216) == 0, "R8G8B8 padded");
    CHECK(MtFbFormat(MT_D3DFMT_R8G8B8, 0, 0) == 0, "R8G8B8 empty");
    CHECK(MtFbFormat(23, 2240, 4480) == 0, "R5G6B5");

    CHECK(MtFbCompare(&good, 0x7E000000ULL, 2240, 1400, 8960, MT_D3DFMT_X8R8G8B8) == 0, "agree");
    CHECK(MtFbCompare(&good, 0x7E000000ULL, 2240, 1400, 8960, MT_D3DFMT_R8G8B8) == 0, "agree as R8G8B8");
    CHECK(MtFbCompare(&good, 0x7F000000ULL, 2240, 1400, 8960, MT_D3DFMT_X8R8G8B8) == MT_FB_DIFF_BASE, "base");
    CHECK(MtFbCompare(&good, 0x7E000000ULL, 1400, 2240, 5600, MT_D3DFMT_X8R8G8B8) ==
              (MT_FB_DIFF_WIDTH | MT_FB_DIFF_HEIGHT | MT_FB_DIFF_PITCH), "portrait");
    CHECK(MtFbCompare(&good, 0x7E000000ULL, 2240, 1600, 8960, MT_D3DFMT_X8R8G8B8) ==
              (MT_FB_DIFF_HEIGHT | MT_FB_DIFF_SIZE), "taller than the region");
    CHECK(MtFbCompare(&good, 0x7E000000ULL, 2240, 1400, 6720, MT_D3DFMT_R8G8B8) ==
              (MT_FB_DIFF_PITCH | MT_FB_DIFF_FORMAT), "packed 24-bit");
}

/* ---- the record ---- */

static unsigned char Ring[MT_REC_BYTES];

static void *Writer(void *Arg)
{
    ULONG id = (ULONG)(uintptr_t)Arg;
    for (ULONG i = 0; i < 100; i++)
        MtRecAppend(Ring, 'K', 0x50, STATUS_SUCCESS, i, id, i, ~i, id ^ i);
    return NULL;
}

static void TestRecord(void)
{
    MT_REC_HEADER *h = (MT_REC_HEADER *)Ring;
    MT_REC_ENTRY *e = (MT_REC_ENTRY *)(Ring + sizeof(*h));
    pthread_t t[4];
    int seen[401] = { 0 }, torn = 0;

    CHECK(MT_REC_BYTES == 16384, "16 KiB");
    CHECK(offsetof(MT_REC_HEADER, Next) == 12 && offsetof(MT_REC_HEADER, Session) == 16, "header layout");
    CHECK(offsetof(MT_REC_ENTRY, Step) == 6 && offsetof(MT_REC_ENTRY, Status) == 8 && offsetof(MT_REC_ENTRY, V) == 16,
          "entry layout");

    memset(Ring, 0xA5, sizeof(Ring));
    MtRecAdopt(Ring, 0);
    CHECK(h->Magic == MT_REC_MAGIC && h->Version == 1 && h->HeaderSize == 32 && h->EntrySize == 32 &&
          h->Capacity == MT_REC_CAPACITY && h->Next == 0 && h->Session == 1, "fresh ring");
    CHECK(MtRecAppend(Ring, 'W', MT_STEP_START, STATUS_SUCCESS, 5, 1, 2, 3, 4) == 1, "first seq");
    CHECK(e[0].Seq == 1 && e[0].Writer == 'W' && e[0].Session == 1 && e[0].Step == 1 && e[0].TimeMs == 5 &&
          e[0].V[3] == 4, "first entry");
    MtRecAdopt(Ring, MT_REC_BYTES);
    CHECK(h->Next == 1 && h->Session == 2, "continued: next %d session %u", (int)h->Next, h->Session);
    for (ULONG i = 0; i < 600; i++)
        MtRecAppend(Ring, 'K', MT_STEP_BEGIN | 0x23, STATUS_PENDING, i, i, 0, 0, 0);
    CHECK(h->Next == 601, "next %d", (int)h->Next);
    {
        ULONG lo = 0xFFFFFFFF, hi = 0;
        for (ULONG i = 0; i < MT_REC_CAPACITY; i++) {
            lo = e[i].Seq < lo ? e[i].Seq : lo;
            hi = e[i].Seq > hi ? e[i].Seq : hi;
            CHECK(e[i].Seq == 0 || (e[i].Seq - 1) % MT_REC_CAPACITY == i, "entry %u holds seq %u", i, e[i].Seq);
        }
        CHECK(lo == 601 - MT_REC_CAPACITY + 1 && hi == 601, "kept %u..%u", lo, hi);
    }
    h->Magic = 0;
    MtRecAdopt(Ring, MT_REC_BYTES);
    CHECK(h->Next == 0 && h->Session == 1 && e[5].Seq == 0, "a foreign value starts over");
    MtRecAdopt(Ring, MT_REC_BYTES - 32);
    CHECK(h->Next == 0 && h->Session == 1, "a short value starts over");

    for (int i = 0; i < 4; i++)
        pthread_create(&t[i], NULL, Writer, (void *)(uintptr_t)i);
    for (int i = 0; i < 4; i++)
        pthread_join(t[i], NULL);
    CHECK(h->Next == 400, "concurrent next %d", (int)h->Next);
    for (ULONG i = 0; i < 400; i++) {
        if (e[i].Seq >= 1 && e[i].Seq <= 400)
            seen[e[i].Seq]++;
        if (e[i].V[2] != ~e[i].V[1] || e[i].V[3] != (e[i].V[0] ^ e[i].V[1]))
            torn++;
    }
    for (int s = 1; s <= 400; s++)
        CHECK(seen[s] == 1, "seq %d seen %d times", s, seen[s]);
    CHECK(torn == 0, "%d torn entries", torn);
}

/* ---- power ---- */

static MT_POWER P;

static void Fresh(int State)
{
    SocReset(State);
    memset(&P, 0, sizeof(P));
    SocIo(&P.Io);
}

/* The record without BEGIN entries, from index From. */
static int Ends(unsigned From, ULONG *Out, int Max)
{
    int n = 0;
    for (unsigned i = From; i < Soc.Steps && i < 1024 && n < Max; i++)
        if (!(Soc.Step[i] & MT_STEP_BEGIN))
            Out[n++] = Soc.Step[i];
    return n;
}

/* Each of these ends only after its BEGIN entry. */
static int Risky(ULONG S)
{
    return (S >= MT_STEP_VGPU_ON && S <= MT_STEP_BUS_RELEASE) || S == MT_STEP_PLL_ON || S == MT_STEP_MUX_PLL ||
           S == MT_STEP_BG3D_ON || S == MT_STEP_MFGTOP_CONFIG || S == MT_STEP_MFGTOP_DCM || S == MT_STEP_BUS_IDLE ||
           S == MT_STEP_BUS_PROTECT;
}

static void CheckBegins(const char *What)
{
    for (unsigned i = 0; i < Soc.Steps && i < 1024; i++) {
        ULONG s = Soc.Step[i];
        if ((s & MT_STEP_BEGIN) || !Risky(s))
            continue;
        int found = 0;
        for (unsigned j = i; j-- > 0;) {
            if (Soc.Step[j] == (s | MT_STEP_BEGIN)) {
                found = 1;
                break;
            }
            if (!(Soc.Step[j] & MT_STEP_BEGIN))
                break;
        }
        CHECK(found, "%s: step 0x%x without its BEGIN", What, s);
    }
}

static const ULONG OnOrder[] = {
    MT_STEP_SURVEY_SPM, MT_STEP_SURVEY_BUS, MT_STEP_SURVEY_CLK, MT_STEP_SURVEY_RAILS, MT_STEP_RAIL_SELECT,
    MT_STEP_VGPU_ON, MT_STEP_VSRAM_ON, MT_STEP_MFG_ON(0), MT_STEP_MFG_ON(1), MT_STEP_BUS_RELEASE, MT_STEP_REF_ON,
    MT_STEP_MFG_ON(2), MT_STEP_MFG_ON(3), MT_STEP_PLL_PROGRAM, MT_STEP_PLL_ON, MT_STEP_MUX_PLL, MT_STEP_BG3D_ON,
    MT_STEP_MFGTOP_CONFIG, MT_STEP_MFGTOP_DCM, MT_STEP_ON_DONE,
};
static const ULONG OffOrder[] = {
    MT_STEP_BUS_IDLE, MT_STEP_BG3D_OFF, MT_STEP_MUX_REF, MT_STEP_PLL_OFF, MT_STEP_MFG_OFF(3), MT_STEP_MFG_OFF(2),
    MT_STEP_REF_OFF, MT_STEP_BUS_PROTECT, MT_STEP_MFG_OFF(1), MT_STEP_MFG_OFF(0), MT_STEP_VSRAM_OFF,
    MT_STEP_VGPU_OFF, MT_STEP_OFF_DONE,
};

static void TestPowerOrder(void)
{
    ULONG got[64];
    NTSTATUS st;
    int n;

    Fresh(SOC_COLD);
    st = MtPowerOn(&P);
    CHECK(st == STATUS_SUCCESS && P.On && P.Hz == 390000000, "cold on: 0x%x step 0x%x", st, P.FailStep);
    CHECK(SocAllOn(), "cold on: not all on");
    CHECK(Soc.Violations == 0, "cold on: %s", Soc.FirstViolation);
    n = Ends(0, got, 64);
    CHECK(n == (int)ARRAYSIZE(OnOrder) && !memcmp(got, OnOrder, sizeof(OnOrder)), "on order (%d steps)", n);
    for (int i = 0; i < n && i < (int)ARRAYSIZE(OnOrder); i++)
        if (got[i] != OnOrder[i]) {
            printf("  step %d: 0x%x, want 0x%x\n", i, got[i], OnOrder[i]);
            break;
        }
    CheckBegins("cold on");
    CHECK(Soc.Us < 100000, "cold on took %llu us", Soc.Us);
    CHECK((Soc.Sel[0] & ~0x7F) == 0x0180 && (Soc.Sel[1] & ~0x7F) == 0x8000, "selector high bits kept");
    CHECK(Soc.Top[0x20 / 4] == 0x3C00000 && Soc.Top[0xB0 / 4] == 0x80000 && Soc.Top[0xB4 / 4] == 0x10 &&
          Soc.Top[0x24 / 4] == 1 && Soc.Top[0xF60 / 4] == 1, "MFG_TOP configuration");

    unsigned mark = Soc.Steps;
    st = MtPowerOff(&P);
    CHECK(st == STATUS_SUCCESS && !P.On && P.Hz == 0 && !P.Uncertain, "off: 0x%x step 0x%x", st, P.FailStep);
    CHECK(SocAllOff(), "off: 0x%x still on", SocOnSet());
    CHECK(Soc.Violations == 0, "off: %s", Soc.FirstViolation);
    CHECK(Soc.Mfg1WentOff && (Soc.ProtA & 0x600000) && (Soc.ProtB & 0x200000) && (Soc.ProtC & 0xE0) == 0xE0,
          "MFG1's bus protected after");
    n = Ends(mark, got, 64);
    CHECK(n == (int)ARRAYSIZE(OffOrder) && !memcmp(got, OffOrder, sizeof(OffOrder)), "off order (%d steps)", n);
    for (int i = 0; i < n && i < (int)ARRAYSIZE(OffOrder); i++)
        if (got[i] != OffOrder[i]) {
            printf("  step %d: 0x%x, want 0x%x\n", i, got[i], OffOrder[i]);
            break;
        }
    CheckBegins("off");

    /* From each state something can be left in: clear, then on, then off. */
    for (int s = SOC_BOOT; s < SOC_STATES; s++) {
        Fresh(s);
        st = MtPowerOn(&P);
        CHECK(st == STATUS_SUCCESS && SocAllOn(), "state %d on: 0x%x step 0x%x", s, st, P.FailStep);
        CHECK(Soc.Violations == 0, "state %d on: %s", s, Soc.FirstViolation);
        {
            int cleared = 0;
            for (unsigned i = 0; i < Soc.Steps && i < 1024; i++)
                cleared |= Soc.Step[i] == MT_STEP_CLEAR;
            CHECK(cleared, "state %d: nothing cleared first", s);
        }
        st = MtPowerOff(&P);
        CHECK(st == STATUS_SUCCESS && SocAllOff() && Soc.Violations == 0, "state %d off: 0x%x 0x%x %s", s, st,
              SocOnSet(), Soc.FirstViolation);
    }

    /* Twice on is once; off from off touches nothing. */
    Fresh(SOC_COLD);
    (void)MtPowerOn(&P);
    {
        unsigned calls = Soc.Calls;
        CHECK(MtPowerOn(&P) == STATUS_SUCCESS && Soc.Calls == calls, "second on did something");
    }
    (void)MtPowerOff(&P);
    (void)MtPowerOff(&P);
    CHECK(SocAllOff() && Soc.Violations == 0, "second off: %s", Soc.FirstViolation);
}

static int StopStep(ULONG S)
{
    return S == MT_STEP_BUS_IDLE || S == MT_STEP_BUS_PROTECT || (S >= MT_STEP_MFG_OFF(0) && S <= MT_STEP_MFG_OFF(3)) ||
           S == MT_STEP_OFF_DONE;
}

static const NTSTATUS Errors[] = { STATUS_DEVICE_BUSY, STATUS_IO_TIMEOUT, STATUS_ACCESS_DENIED,
                                   STATUS_DEVICE_HARDWARE_ERROR };

static void TestPowerFailures(void)
{
    int runs = 0, uncertain = 0;

    for (int s = 0; s < SOC_STATES; s++) {
        unsigned total;
        ULONG before;

        Fresh(s);
        (void)MtPowerOn(&P);
        total = Soc.Calls;
        for (unsigned k = 1; k <= total; k++) {
            NTSTATUS st;
            Fresh(s);
            before = SocOnSet();
            Soc.FailAt = k;
            Soc.FailStatus = Errors[k % ARRAYSIZE(Errors)];
            st = MtPowerOn(&P);
            runs++;
            CHECK(Soc.Violations == 0, "state %d, access %u fails: %s", s, k, Soc.FirstViolation);
            CHECK(Soc.Us < 2000000, "state %d, access %u: %llu us", s, k, Soc.Us);
            if (NT_SUCCESS(st)) {
                /* Only an access for the record after the last step. */
                CHECK(SocAllOn(), "state %d, access %u: success but not on", s, k);
                continue;
            }
            CHECK(!P.On && P.FailStep != 0, "state %d, access %u: no failed step", s, k);
            CHECK((SocOnSet() & ~before) == 0, "state %d, access %u: 0x%x newly on", s, k, SocOnSet() & ~before);
            if (P.FailStep >= MT_STEP_RAIL_SELECT && P.FailStep <= MT_STEP_ON_DONE)
                CHECK(SocAllOff() && !P.Uncertain, "state %d, access %u (step 0x%x): 0x%x left on", s, k, P.FailStep,
                      SocOnSet());
            if (P.Uncertain) {
                uncertain++;
                CHECK(StopStep(P.FailStep), "state %d, access %u: poisoned at step 0x%x", s, k, P.FailStep);
                CHECK(MtPowerOn(&P) == STATUS_INVALID_DEVICE_STATE && MtPowerOff(&P) == STATUS_INVALID_DEVICE_STATE,
                      "a poisoned sequence ran again");
                continue;
            }
            /* What the driver does next: off at stop, and a later start. */
            Soc.FailAt = 0;
            CHECK(MtPowerOff(&P) == STATUS_SUCCESS && SocAllOff(), "state %d, access %u: off after: 0x%x", s, k,
                  SocOnSet());
            CHECK(MtPowerOn(&P) == STATUS_SUCCESS && SocAllOn(), "state %d, access %u: on again", s, k);
            CHECK(Soc.Violations == 0, "state %d, access %u, after: %s", s, k, Soc.FirstViolation);
        }
    }

    /* Power-off from on, every access failing in turn. */
    {
        unsigned total;
        Fresh(SOC_ON);
        (void)MtPowerOff(&P);
        total = Soc.Calls;
        for (unsigned k = 1; k <= total; k++) {
            NTSTATUS st;
            Fresh(SOC_ON);
            Soc.FailAt = k;
            Soc.FailStatus = Errors[k % ARRAYSIZE(Errors)];
            st = MtPowerOff(&P);
            runs++;
            CHECK(Soc.Violations == 0, "off, access %u fails: %s", k, Soc.FirstViolation);
            if (NT_SUCCESS(st)) {
                CHECK(SocAllOff(), "off, access %u: success but 0x%x on", k, SocOnSet());
                continue;
            }
            if (P.Uncertain) {
                uncertain++;
                CHECK(StopStep(P.FailStep), "off, access %u: poisoned at step 0x%x", k, P.FailStep);
                continue;
            }
            Soc.FailAt = 0;
            CHECK(MtPowerOff(&P) == STATUS_SUCCESS && SocAllOff() && Soc.Violations == 0,
                  "off, access %u: second off 0x%x %s", k, SocOnSet(), Soc.FirstViolation);
        }
    }
    printf("power: %d single-failure runs, %d left the lease poisoned\n", runs, uncertain);
}

static void TestPowerStuck(void)
{
    static const struct {
        int Stuck, Arg, State, On;
        ULONG Step;
        int Uncertain;
    } t[] = {
        { STUCK_POWER_ON, 0, SOC_COLD, 1, MT_STEP_MFG_ON(0), 0 },
        { STUCK_POWER_ON, 1, SOC_COLD, 1, MT_STEP_MFG_ON(1), 0 },
        { STUCK_POWER_ON, 2, SOC_COLD, 1, MT_STEP_MFG_ON(2), 0 },
        { STUCK_POWER_ON, 3, SOC_COLD, 1, MT_STEP_MFG_ON(3), 0 },
        { STUCK_SRAM_ACK, 0, SOC_COLD, 1, MT_STEP_MFG_ON(0), 0 },
        { STUCK_SRAM_ACK, 1, SOC_COLD, 1, MT_STEP_MFG_ON(1), 0 },
        { STUCK_SRAM_ACK, 3, SOC_COLD, 1, MT_STEP_MFG_ON(3), 0 },
        { STUCK_PROT_CLEAR, 0, SOC_COLD, 1, MT_STEP_BUS_RELEASE, 0 },
        { STUCK_REF, 0, SOC_COLD, 1, MT_STEP_REF_ON, 0 },
        { STUCK_MAINPLL, 0, SOC_COLD, 1, MT_STEP_REF_ON, 0 },
        { STUCK_PLL, 0, SOC_COLD, 1, MT_STEP_PLL_ON, 0 },
        { STUCK_MUX, 0, SOC_COLD, 1, MT_STEP_MUX_PLL, 0 },
        { STUCK_BG3D, 0, SOC_COLD, 1, MT_STEP_BG3D_ON, 0 },
        { STUCK_TOP_CFG, 0, SOC_COLD, 1, MT_STEP_MFGTOP_CONFIG, 0 },
        { STUCK_DCM, 0, SOC_COLD, 1, MT_STEP_MFGTOP_DCM, 0 },
        { STUCK_RAIL_ON, 0, SOC_COLD, 1, MT_STEP_VGPU_ON, 0 },
        { STUCK_RAIL_ON, 1, SOC_COLD, 1, MT_STEP_VSRAM_ON, 0 },
        { STUCK_DA, 1, SOC_COLD, 1, MT_STEP_VSRAM_ON, 0 },
        { STUCK_IDLE, 0, SOC_ON, 0, MT_STEP_BUS_IDLE, 1 },
        { STUCK_PROT_SET, 0, SOC_ON, 0, MT_STEP_BUS_PROTECT, 1 },
        { STUCK_SRAM_UNACK, 2, SOC_ON, 0, MT_STEP_MFG_OFF(2), 1 },
        { STUCK_SRAM_UNACK, 0, SOC_ON, 0, MT_STEP_MFG_OFF(0), 1 },
        { STUCK_POWER_OFF, 3, SOC_ON, 0, MT_STEP_MFG_OFF(3), 1 },
        { STUCK_POWER_OFF, 1, SOC_ON, 0, MT_STEP_MFG_OFF(1), 1 },
        { STUCK_RAIL_OFF, 1, SOC_ON, 0, MT_STEP_VSRAM_OFF, 0 },
        { STUCK_RAIL_OFF, 0, SOC_ON, 0, MT_STEP_VGPU_OFF, 0 },
        /* The stuck point met by a power-on's survey: cleared first. */
        { STUCK_IDLE, 0, SOC_ON, 1, MT_STEP_BUS_IDLE, 1 },
        { STUCK_RAIL_OFF, 1, SOC_BOOT, 1, MT_STEP_VSRAM_OFF, 0 },
    };

    for (unsigned i = 0; i < ARRAYSIZE(t); i++) {
        NTSTATUS st;
        ULONG before;
        Fresh(t[i].State);
        Soc.Stuck = t[i].Stuck;
        Soc.StuckArg = t[i].Arg;
        if (t[i].Stuck == STUCK_MAINPLL) {
            Soc.Clk |= 0x10000;
            Soc.Main0 = 0;
        }
        before = SocOnSet();
        st = t[i].On ? MtPowerOn(&P) : MtPowerOff(&P);
        CHECK(!NT_SUCCESS(st) && P.FailStep == t[i].Step && P.Uncertain == t[i].Uncertain,
              "stuck %d/%d: 0x%x at step 0x%x, poisoned %d", t[i].Stuck, t[i].Arg, st, P.FailStep, P.Uncertain);
        CHECK(Soc.Violations == 0, "stuck %d/%d: %s", t[i].Stuck, t[i].Arg, Soc.FirstViolation);
        CHECK(Soc.Us < 200000, "stuck %d/%d: %llu us", t[i].Stuck, t[i].Arg, Soc.Us);
        if (t[i].On && !t[i].Uncertain && t[i].State == SOC_COLD)
            CHECK(SocAllOff(), "stuck %d/%d: 0x%x left on", t[i].Stuck, t[i].Arg, SocOnSet());
        CHECK((SocOnSet() & ~before) == 0, "stuck %d/%d: 0x%x newly on", t[i].Stuck, t[i].Arg, SocOnSet() & ~before);
        if (t[i].Stuck == STUCK_RAIL_OFF && t[i].Arg == 1)
            CHECK((Soc.En[0] & 1) && Soc.On[0], "VGPU went off under a VSRAM_GPU that stayed on");
        CheckBegins("stuck");
    }
}

/* ---- a record as the drivers leave it, for tools/mt6789-record.py ----
 * mt6789-host --record FILE also writes a ring the way the drivers do:
 * MtRecAdopt and MtRecAppend, the power sequences of mt6789_power.c run on
 * the model, and the drivers' own entries as mt6789.c, device.c,
 * mt6789_host.c and maligpu.c make them. Four boots: maliwddm, going to
 * D3 and back often enough to wrap the ring; malikm with MFG2 never
 * powering up; maliwddm starting, its first job and its stop; malikm
 * stopping at its first read of GPU_ID, as a hang leaves it. */

static unsigned char Out[MT_REC_BYTES];

/* maligpu.h's steps; that header needs more of the WDK than mock/ has. */
#define MK_STEP_BEGIN           MT_STEP_BEGIN
#define MK_STEP_GPU_ID          0x50u
#define MK_STEP_GPU_RESET       0x51u
#define MK_STEP_GPU_PRESENT     0x52u
#define MK_STEP_GPU_FEATURES    0x53u
#define MK_STEP_GPU_CORES       0x54u
#define MK_STEP_GPU_AS          0x55u
#define MK_STEP_GPU_READY       0x57u
#define MK_STEP_GPU_OFF         0x58u
#define MK_STEP_FIRST_JOB       0x60u

#define OUT_FB          0x7E000000u
#define OUT_FB_SIZE     0x00C00000u

static void Put(ULONG Step, NTSTATUS St, ULONG A, ULONG B, ULONG C, ULONG D)
{
    MtRecAppend(Out, SocRingWriter, Step, St, SocRingT0 + (ULONG)(Soc.Us / 1000), A, B, C, D);
}

static void Boot(UCHAR Writer, ULONG T0)
{
    Fresh(SOC_BOOT);
    SocRing = Out;
    SocRingWriter = Writer;
    SocRingT0 = T0;
    MtRecAdopt(Out, MT_REC_BYTES);
}

/* MtHostAttach: MFG_TOP mapped, SPM0 found and queried, the lease taken. */
static void Attach(void)
{
    Put(MT_STEP_MFGTOP_MAP, STATUS_SUCCESS, (ULONG)MT_MFGTOP_PA, 0, 0, 0);
    Put(MT_STEP_SPM_FIND, STATUS_SUCCESS, 1, 0, 0, 0);
    Put(MT_STEP_SPM_QUERY, STATUS_SUCCESS, 0x58, 1, 0, 0);
    Put(MT_STEP_SPM_ACQUIRE, STATUS_SUCCESS, 0, 0, 0, 0);
}

/* mt6789_host.c Run. */
static NTSTATUS Leased(BOOLEAN On)
{
    NTSTATUS st;
    Put(MT_STEP_SPM_ENTER, STATUS_SUCCESS, On, 0, 0, 0);
    st = On ? MtPowerOn(&P) : MtPowerOff(&P);
    Put(MT_STEP_SPM_LEAVE, st, P.Uncertain, P.FailStep, P.Hz, On);
    return st;
}

/* MkGpuInit on a G57 MC2 that answers. */
static void GpuUp(void)
{
    Put(MK_STEP_GPU_ID | MK_STEP_BEGIN, STATUS_SUCCESS, 0, 0x9093, 0, 0);
    Put(MK_STEP_GPU_ID, STATUS_SUCCESS, 0x90930010, 0x9093, 0, 0);
    Put(MK_STEP_GPU_RESET, STATUS_SUCCESS, 1, 0x100, 0, 0);
    Put(MK_STEP_GPU_PRESENT, STATUS_SUCCESS, 0x5, 0x1, 0x1, 0x5);
    Put(MK_STEP_GPU_FEATURES, STATUS_SUCCESS, 0x07120206, 0x1, 0x2830, 0xFF | 0x7 << 16);
    Put(MK_STEP_GPU_CORES, STATUS_SUCCESS, 0x1, 0x5, 0x1, 0);
    Put(MK_STEP_GPU_AS, STATUS_SUCCESS, 0x40000003, 0x00000006, 0x88888888, 0x88888888);
    Put(MK_STEP_GPU_READY, STATUS_SUCCESS, 0, 0, 0, 0);
}

static void GpuDown(void)
{
    Put(MK_STEP_GPU_OFF, STATUS_SUCCESS, 0, 0, 0, 0);
}

/* maliwddm's start up to the lease (mt6789.c): resources, the display
 * dxgkrnl handed over against DFBI, the panel's EDID. */
static void WddmStart(void)
{
    Put(MT_STEP_START, STATUS_SUCCESS, 14, 0, 0, 0);
    Put(MT_STEP_RESOURCES, STATUS_SUCCESS, MT_HAVE_GPU | MT_HAVE_MFGTOP | MT_HAVE_OVL | MT_HAVE_DSI | MT_HAVE_PWM, 5,
        0, 0);
    Put(MT_STEP_POST_DISPLAY, STATUS_SUCCESS, 2240, 1400, 8960, MT_D3DFMT_R8G8B8);
    Put(MT_STEP_POST_FB, STATUS_SUCCESS, OUT_FB, 0, MT_D3DFMT_X8R8G8B8, 0);
    Put(MT_STEP_DFBI, STATUS_SUCCESS, 2240u << 16 | 1400, 8960, OUT_FB, 0);
    Put(MT_STEP_DFBI_FB, STATUS_SUCCESS, 0, OUT_FB_SIZE, 1 | 1 << 8 | 1 << 16, 0);
    Put(MT_STEP_EDID, STATUS_SUCCESS, 128, 0x0E4C, 0x7010, 0);
    Attach();
}

static void TestRecordFile(const char *Path)
{
    MT_REC_HEADER *h = (MT_REC_HEADER *)Out;
    MT_REC_ENTRY *e = (MT_REC_ENTRY *)(Out + sizeof(*h));
    NTSTATUS st;
    FILE *f;

    /* Boot 1, maliwddm: the display handed over, the GPU from what the
     * firmware left, six trips to D3 and back, then the stop. */
    Boot('W', 7400);
    WddmStart();
    st = Leased(TRUE);
    CHECK(st == STATUS_SUCCESS, "record: first power-on 0x%x", st);
    GpuUp();
    Put(MT_STEP_START_DONE, STATUS_SUCCESS, 1, 3, 1, 1);
    Put(MK_STEP_FIRST_JOB, STATUS_SUCCESS, 1, 0x2, 0, 0);
    for (int i = 0; i < 6; i++) {
        SocRingT0 += 60000;
        Put(MT_STEP_DSTATE, STATUS_SUCCESS, 1, 4, 1, 1);
        GpuDown();
        CHECK(Leased(FALSE) == STATUS_SUCCESS, "record: off %d", i);
        SocRingT0 += 5000;
        Put(MT_STEP_DSTATE, STATUS_SUCCESS, 4, 1, 0, 0);
        CHECK(Leased(TRUE) == STATUS_SUCCESS, "record: on %d", i);
        GpuUp();
    }
    SocRingT0 += 30000;
    GpuDown();
    (void)Leased(FALSE);
    Put(MT_STEP_STOP, STATUS_SUCCESS, 5210, 0, 0, 0);
    Put(MT_STEP_SPM_RELEASE, STATUS_SUCCESS, 0, 0, 0, 0);

    /* Boot 2, malikm: MFG2 never says it is on; the sequence unwinds, D0
     * entry fails, the lease goes back. */
    Boot('K', 6900);
    Put(MT_STEP_START, STATUS_SUCCESS, 8, 0, 0, 0);
    Put(MT_STEP_RESOURCES, STATUS_SUCCESS, MT_HAVE_GPU | MT_HAVE_MFGTOP | MT_HAVE_OVL | MT_HAVE_DSI | MT_HAVE_PWM, 5,
        0, 0);
    Attach();
    Put(MT_STEP_DSTATE, STATUS_SUCCESS, 5, 1, 0, 0);
    Soc.Stuck = STUCK_POWER_ON;
    Soc.StuckArg = 2;
    st = Leased(TRUE);
    CHECK(!NT_SUCCESS(st) && P.FailStep == MT_STEP_MFG_ON(2), "record: MFG2 0x%x step 0x%x", st, P.FailStep);
    Soc.Stuck = STUCK_NONE;
    Put(MT_STEP_SPM_RELEASE, STATUS_SUCCESS, 0, 0, 0, 0);
    Put(MT_STEP_STOP, STATUS_SUCCESS, 0, 0, 0, 0);

    /* Boot 3, maliwddm: up, its first job, then disabled: D3, the GPU
     * off, the stop. */
    Boot('W', 7300);
    WddmStart();
    CHECK(Leased(TRUE) == STATUS_SUCCESS, "record: boot 3 on");
    GpuUp();
    Put(MT_STEP_START_DONE, STATUS_SUCCESS, 1, 3, 1, 1);
    Put(MK_STEP_FIRST_JOB, STATUS_SUCCESS, 1, 0x2, 0x1, 0);
    SocRingT0 += 20000;
    Put(MT_STEP_DSTATE, STATUS_SUCCESS, 1, 4, 1, 1);
    GpuDown();
    (void)Leased(FALSE);
    Put(MT_STEP_STOP, STATUS_SUCCESS, 96, 0, 0, 0);
    Put(MT_STEP_SPM_RELEASE, STATUS_SUCCESS, 0, 0, 0, 0);

    /* Boot 4, malikm: powered, then nothing after the BEGIN of the first
     * read of GPU_ID. */
    Boot('K', 7100);
    Put(MT_STEP_START, STATUS_SUCCESS, 8, 0, 0, 0);
    Put(MT_STEP_RESOURCES, STATUS_SUCCESS, MT_HAVE_GPU | MT_HAVE_MFGTOP | MT_HAVE_OVL | MT_HAVE_DSI | MT_HAVE_PWM, 5,
        0, 0);
    Attach();
    Put(MT_STEP_DSTATE, STATUS_SUCCESS, 5, 1, 0, 0);
    CHECK(Leased(TRUE) == STATUS_SUCCESS, "record: boot 4 on");
    Put(MK_STEP_GPU_ID | MK_STEP_BEGIN, STATUS_SUCCESS, 0, 0x9093, 0, 0);
    SocRing = NULL;

    {
        ULONG last = ((ULONG)h->Next - 1) % MT_REC_CAPACITY;
        CHECK(h->Session == 4 && (ULONG)h->Next > MT_REC_CAPACITY, "record: session %u, next %d", h->Session,
              (int)h->Next);
        CHECK(e[last].Seq == (ULONG)h->Next && e[last].Writer == 'K' && e[last].Session == 4 &&
                  e[last].Step == (MK_STEP_GPU_ID | MK_STEP_BEGIN),
              "record: last entry");
    }
    f = fopen(Path, "wb");
    CHECK(f != NULL && fwrite(Out, 1, sizeof(Out), f) == sizeof(Out) && fclose(f) == 0, "record: writing %s", Path);
    printf("record: %d entries over %u starts, %u kept, in %s\n", (int)h->Next, h->Session, MT_REC_CAPACITY, Path);
}

int main(int argc, char **argv)
{
    const char *record = NULL;

    if (argc == 3 && !strcmp(argv[1], "--record"))
        record = argv[2];
    else if (argc != 1) {
        fprintf(stderr, "usage: %s [--record FILE]\n", argv[0]);
        return 2;
    }
    TestTables();
    TestMmu();
    TestResources();
    TestFramebuffer();
    TestRecord();
    TestPowerOrder();
    TestPowerFailures();
    TestPowerStuck();
    if (record)
        TestRecordFile(record);
    printf("%d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
    return fails != 0;
}
