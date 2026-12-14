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
 *     the framebuffer's format and DFBI checks, and the record's ring;
 *   - the operating points and DVFS (dvfs.c).
 */
#include <stdio.h>
#include <stddef.h>
#include <pthread.h>
#include "model.h"
#include "malimmu_calc.h"
#include "check.h"

int fails, checks;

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
        ULONG c = MtPllCon1(MtOpp[i].Khz, MtOpp[i].Posdiv), hz = MtPllHz(c), want = MtOpp[i].Khz * 1000u;
        CHECK(c != 0 && (hz > want ? hz - want : want - hz) < 1000, "row %u: CON1 0x%x %u Hz", i, c, hz);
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
        CHECK(!MtResFullDisplay(p.Have), "no PWM must fail display handoff");
        for (ULONG bit = 1; bit <= MT_HAVE_PQ; bit <<= 1)
            CHECK(!MtResFullDisplay(MT_HAVE_DISPLAY_ALL & ~bit), "missing display block 0x%X", (unsigned)bit);
        CHECK(MtResFullDisplay(MT_HAVE_DISPLAY_ALL), "complete accelerated display resources");
        CHECK(MtAcpiBufferBounds(64, 1, 2, 48, 80, 16, 2, 48, 48), "one DFBI buffer");
        CHECK(!MtAcpiBufferBounds(20, 1, 2, 48, 80, 16, 2, 48, 48), "ACPI Length truncates data");
        CHECK(!MtAcpiBufferBounds(64, 2, 2, 48, 80, 16, 2, 48, 48), "extra ACPI argument");
        CHECK(!MtAcpiBufferBounds(64, 1, 0, 48, 80, 16, 2, 48, 48), "not a buffer");
        CHECK(!MtAcpiBufferBounds(88, 1, 2, 48, 80, 16, 2, 48, 48), "Length past allocation");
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

/* ---- the start guard ----
 * MtGuardScan and MtGuardRun as a driver's start runs them (MtRecOpen,
 * then MtGuardStart), on rings the power sequences write through the
 * model, with the override and the probation kept the way the registry
 * keeps them. */

static unsigned char GRing[MT_REC_BYTES];

/* Mt6789GuardOverride: there or not, its value, whether deleting works. */
static struct {
    BOOLEAN Set, ClearFails;
    ULONG Value;
    int Clears;
} Ovr;

static BOOLEAN OvrRead(void *Ctx, ULONG *Value)
{
    (void)Ctx;
    if (!Ovr.Set)
        return FALSE;
    *Value = Ovr.Value;
    return TRUE;
}

static NTSTATUS OvrClear(void *Ctx)
{
    (void)Ctx;
    Ovr.Clears++;
    if (Ovr.ClearFails)
        return STATUS_ACCESS_DENIED;
    Ovr.Set = FALSE;
    return STATUS_SUCCESS;
}

/* Mt6789Probation and Mt6789ProbationBoots: there or not, their values,
 * whether writing works, and where the ring the start writes to was when
 * the count went to the disk. */
static struct {
    BOOLEAN Set, HaveBoots, WriteFails;
    ULONG Limit, Boots;
    int Writes;
    ULONG NextAtWrite;
} Prob;
static const unsigned char *ProbRing;

static BOOLEAN ProbRead(void *Ctx, ULONG *Limit, ULONG *Boots)
{
    (void)Ctx;
    if (!Prob.Set)
        return FALSE;
    *Limit = Prob.Limit;
    *Boots = Prob.HaveBoots ? Prob.Boots : 0;
    return TRUE;
}

static NTSTATUS ProbWrite(void *Ctx, ULONG Boots)
{
    (void)Ctx;
    Prob.Writes++;
    Prob.NextAtWrite = ProbRing ? (ULONG)((const MT_REC_HEADER *)ProbRing)->Next : 0;
    if (Prob.WriteFails)
        return STATUS_ACCESS_DENIED;
    Prob.Boots = Boots;
    Prob.HaveBoots = TRUE;
    return STATUS_SUCCESS;
}

static void ProbSet(ULONG Limit)
{
    memset(&Prob, 0, sizeof(Prob));
    Prob.Set = TRUE;
    Prob.Limit = Limit;
}

static const MT_GUARD_IO OvrIo = { NULL, OvrRead, OvrClear, ProbRead, ProbWrite };

static void OvrSet(ULONG Value)
{
    memset(&Ovr, 0, sizeof(Ovr));
    Ovr.Set = TRUE;
    Ovr.Value = Value;
}

static MT_GUARD GLast;
static ULONG GV[4];

static ULONG GNext(void)
{
    return (ULONG)((MT_REC_HEADER *)GRing)->Next;
}

static MT_REC_ENTRY *GEntry(ULONG Seq)
{
    return (MT_REC_ENTRY *)(GRing + sizeof(MT_REC_HEADER)) + (Seq - 1) % MT_REC_CAPACITY;
}

static void GRec(void *Ctx, ULONG Step, NTSTATUS St, ULONG A, ULONG B, ULONG C, ULONG D)
{
    MtRecAppend(GRing, (UCHAR)(uintptr_t)Ctx, Step, St, 0, A, B, C, D);
}

/* A start: the ring as read back, scanned, START, then MtGuardRun (the
 * probation's count and entry, the verdict and its GUARD entry). GV gets
 * the GUARD entry's values from the ring. */
static NTSTATUS GStart(UCHAR Writer)
{
    const MT_REC_ENTRY *g;
    NTSTATUS st;

    MtRecAdopt(GRing, MT_REC_BYTES);
    MtGuardScan(GRing, &GLast);
    MtRecAppend(GRing, Writer, MT_STEP_START, STATUS_SUCCESS, 0, 0, 0, 0, 0);
    ProbRing = GRing;
    st = MtGuardRun(&GLast, &OvrIo, GRec, (void *)(uintptr_t)Writer);
    ProbRing = NULL;
    g = GEntry(GNext());
    CHECK(g->Step == MT_STEP_GUARD && (NTSTATUS)g->Status == st && g->Writer == Writer,
          "guard: the start's last entry is its GUARD (step 0x%x)", g->Step);
    memcpy(GV, g->V, sizeof(GV));
    return st;
}

static void GPut(UCHAR Writer, ULONG Step, NTSTATUS St)
{
    MtRecAppend(GRing, Writer, Step, St, 0, 0, 0, 0, 0);
}

/* The power sequences and the GPU's start, written into GRing. */
static NTSTATUS GPower(UCHAR Writer, BOOLEAN On)
{
    NTSTATUS st;

    SocRing = GRing;
    SocRingWriter = Writer;
    SocRingT0 = 0;
    st = On ? MtPowerOn(&P) : MtPowerOff(&P);
    SocRing = NULL;
    return st;
}

static void GGpuUp(UCHAR Writer)
{
    GPut(Writer, 0x50u | MT_STEP_BEGIN, STATUS_SUCCESS);
    GPut(Writer, 0x50u, STATUS_SUCCESS);
    GPut(Writer, 0x51u, STATUS_SUCCESS);
    GPut(Writer, 0x57u, STATUS_SUCCESS);
}

/* As the disk holds the ring when the SoC hung right after entry Seq: the
 * ones after it never written. Only for a ring that has not wrapped. */
static void GCut(ULONG Seq)
{
    MT_REC_HEADER *h = (MT_REC_HEADER *)GRing;

    CHECK(GNext() <= MT_REC_CAPACITY, "guard: cut in a wrapped ring");
    for (ULONG s = Seq + 1; s <= GNext(); s++)
        memset(GEntry(s), 0, sizeof(MT_REC_ENTRY));
    h->Next = (LONG)Seq;
}

static unsigned char GTemplate[MT_REC_BYTES];

static int GRefused(ULONG Step, ULONG Seq, ULONG Why)
{
    return GLast.Hung && GLast.Step == Step && GLast.Seq == Seq && GV[0] == Step && GV[1] == Seq &&
           GV[3] == Why;
}

static void TestGuard(void)
{
    ULONG begins = 0, seen = 0;
    NTSTATUS st;

    CHECK(MtRecHard(MT_STEP_MFG_ON(2) | MT_STEP_BEGIN, STATUS_PENDING) &&
              MtRecHard(MT_STEP_SPM_FIND, STATUS_DEVICE_NOT_CONNECTED) && MtRecHard(MT_STEP_GUARD, STATUS_SUCCESS) &&
              MtRecHard(MT_STEP_ON_DONE, STATUS_SUCCESS) && MtRecHard(MT_STEP_OFF_DONE, STATUS_SUCCESS) &&
              MtRecHard(MT_STEP_START_DONE, STATUS_SUCCESS) && MtRecHard(MT_STEP_STOP, STATUS_SUCCESS) &&
              MtRecHard(0x57u, STATUS_SUCCESS) && MtRecHard(0x58u, STATUS_SUCCESS),
          "guard: entries flushed hard");
    CHECK(!MtRecHard(MT_STEP_MFG_ON(2), STATUS_SUCCESS) && !MtRecHard(MT_STEP_SPM_FIND, STATUS_SUCCESS) &&
              !MtRecHard(MT_STEP_START, STATUS_SUCCESS) && !MtRecHard(0x60u, STATUS_SUCCESS),
          "guard: entries written without a flush");
    CHECK(MtStepInSequence(MT_STEP_RAIL_SELECT) && MtStepInSequence(MT_STEP_CLEAR) && MtStepInSequence(0x50u) &&
              MtStepInSequence(0x60u) && MtStepInSequence(MT_STEP_BUS_IDLE | MT_STEP_BEGIN) &&
              !MtStepInSequence(MT_STEP_SURVEY_RAILS) && !MtStepInSequence(MT_STEP_SPM_LEAVE) &&
              !MtStepInSequence(MT_STEP_GUARD) && !MtStepInSequence(MT_STEP_START_DONE),
          "guard: the steps of the sequences");

    /* A ring with nothing in it, and one with starts but no sequence. */
    memset(&Ovr, 0, sizeof(Ovr));
    MtRecAdopt(GRing, 0);
    st = GStart('W');
    CHECK(st == STATUS_SUCCESS && !GLast.Hung && GV[0] == 0 && GV[3] == MT_GUARD_GO, "guard: empty ring 0x%x", st);
    GPut('W', MT_STEP_STOP, STATUS_SUCCESS);
    st = GStart('K');
    CHECK(st == STATUS_SUCCESS && !GLast.Hung && GV[0] == 0 && Ovr.Clears == 0, "guard: no sequence yet");

    /* A clean start: the next one goes on, naming the last step that came
     * back. An override left set is deleted. */
    Fresh(SOC_BOOT);
    CHECK(GPower('W', TRUE) == STATUS_SUCCESS, "guard: clean power-on");
    GGpuUp('W');
    GPut('W', MT_STEP_START_DONE, STATUS_SUCCESS);
    OvrSet(1);
    st = GStart('W');
    CHECK(st == STATUS_SUCCESS && !GLast.Hung && GLast.Step == 0x57u && GV[3] == MT_GUARD_STALE && !Ovr.Set &&
              Ovr.Clears == 1,
          "guard: after a clean start 0x%x step 0x%x verdict %u", st, GLast.Step, GV[3]);
    memset(&Ovr, 0, sizeof(Ovr));

    /* A template with every BEGIN the drivers write: a start from what the
     * firmware leaves (the survey's clear first), the GPU's start, D3
     * (bus idle, protection, the domains), a power-on that unwinds at
     * MFG2. */
    MtRecAdopt(GRing, 0);
    (void)GStart('K');
    Fresh(SOC_BOOT);
    CHECK(GPower('K', TRUE) == STATUS_SUCCESS, "guard: template on");
    GGpuUp('K');
    GPut('K', 0x58u, STATUS_SUCCESS);
    CHECK(GPower('K', FALSE) == STATUS_SUCCESS, "guard: template off");
    Soc.Stuck = STUCK_POWER_ON;
    Soc.StuckArg = 2;
    CHECK(!NT_SUCCESS(GPower('K', TRUE)) && P.FailStep == MT_STEP_MFG_ON(2), "guard: template unwind");
    Soc.Stuck = STUCK_NONE;
    CHECK(GNext() < MT_REC_CAPACITY, "guard: template of %u entries", GNext());
    memcpy(GTemplate, GRing, sizeof(GRing));

    /* The SoC hung at each BEGIN in turn: every later start refuses and
     * names it, for either driver; the refusal itself carries it on. */
    for (ULONG seq = 1; seq <= (ULONG)((MT_REC_HEADER *)GTemplate)->Next; seq++) {
        ULONG step;

        memcpy(GRing, GTemplate, sizeof(GRing));
        if (!(GEntry(seq)->Step & MT_STEP_BEGIN))
            continue;
        step = GEntry(seq)->Step & ~MT_STEP_BEGIN;
        begins++;
        if (step == MT_STEP_CLEAR || step == MT_STEP_UNWIND || step == MT_STEP_BUS_IDLE ||
            step == MT_STEP_BUS_PROTECT || step == MT_STEP_MFG_ON(2) || step == MT_STEP_MFG_OFF(1) || step == 0x50u)
            seen |= 1u << (step & 0x1F);
        GCut(seq);
        memset(&Ovr, 0, sizeof(Ovr));
        st = GStart('W');
        CHECK(st == MT_GUARD_STATUS && GRefused(step, seq, MT_GUARD_REFUSED) &&
                  GV[2] == ('K' | (ULONG)((MT_REC_ENTRY *)(GTemplate + sizeof(MT_REC_HEADER)))[seq - 1].Session << 8),
              "guard: hung at 0x%x (seq %u): 0x%x, hung %d step 0x%x", step, seq, st, GLast.Hung, GLast.Step);
        GPut('W', MT_STEP_STOP, STATUS_SUCCESS);
        st = GStart('K');
        CHECK(st == MT_GUARD_STATUS && GRefused(step, seq, MT_GUARD_REFUSED), "guard: 0x%x refused again", step);
        CHECK(Ovr.Clears == 0, "guard: no override, nothing deleted");
    }
    CHECK(begins >= 25, "guard: %u BEGIN entries in the template", begins);
    CHECK(seen == ((1u << (MT_STEP_CLEAR & 0x1F)) | (1u << (MT_STEP_UNWIND & 0x1F)) |
                   (1u << (MT_STEP_BUS_IDLE & 0x1F)) | (1u << (MT_STEP_BUS_PROTECT & 0x1F)) |
                   (1u << (MT_STEP_MFG_ON(2) & 0x1F)) | (1u << (MT_STEP_MFG_OFF(1) & 0x1F)) | (1u << 0x10)),
          "guard: template covers clear, unwind, bus idle and protect, domains on and off, GPU_ID (0x%x)", seen);

    /* Hung at MFG2: refused boot after boot, also once the BEGIN itself
     * has been overwritten. */
    {
        ULONG hung = 0;

        memcpy(GRing, GTemplate, sizeof(GRing));
        for (ULONG seq = 1; seq <= GNext() && !hung; seq++)
            if (GEntry(seq)->Step == (MT_STEP_MFG_ON(2) | MT_STEP_BEGIN))
                hung = seq;
        GCut(hung);
        for (int boot = 0; boot < 300; boot++) {
            st = GStart(boot & 1 ? 'K' : 'W');
            GPut(boot & 1 ? 'K' : 'W', MT_STEP_STOP, STATUS_SUCCESS);
            if (st != MT_GUARD_STATUS || !GRefused(MT_STEP_MFG_ON(2), hung, MT_GUARD_REFUSED)) {
                CHECK(0, "guard: boot %d after the hang went on (0x%x, step 0x%x)", boot, st, GLast.Step);
                break;
            }
        }
        CHECK(GNext() > hung + MT_REC_CAPACITY, "guard: the BEGIN has left the ring (next %u)", GNext());

        /* A value other than 1 is not an override, and is left alone. */
        OvrSet(2);
        st = GStart('W');
        CHECK(st == MT_GUARD_STATUS && GV[3] == MT_GUARD_REFUSED && Ovr.Set && Ovr.Clears == 0, "guard: value 2");
        /* An override that cannot be deleted is not used. */
        OvrSet(1);
        Ovr.ClearFails = TRUE;
        st = GStart('W');
        CHECK(st == MT_GUARD_STATUS && GRefused(MT_STEP_MFG_ON(2), hung, MT_GUARD_UNCLEARED) && Ovr.Set,
              "guard: undeletable override 0x%x verdict %u", st, GV[3]);
        /* One that can: one try, and it is gone. */
        OvrSet(1);
        st = GStart('W');
        CHECK(st == STATUS_SUCCESS && GRefused(MT_STEP_MFG_ON(2), hung, MT_GUARD_OVERRIDE) && !Ovr.Set &&
                  Ovr.Clears == 1,
              "guard: override 0x%x verdict %u", st, GV[3]);
        /* The try stops before the sequences (SPM0 not there): the guard
         * stays as it was, and the override is spent. */
        GPut('W', MT_STEP_SPM_FIND, STATUS_DEVICE_NOT_CONNECTED);
        GPut('W', MT_STEP_STOP, STATUS_SUCCESS);
        st = GStart('W');
        CHECK(st == MT_GUARD_STATUS && GRefused(MT_STEP_MFG_ON(2), hung, MT_GUARD_REFUSED),
              "guard: a try that did not get there 0x%x", st);
        /* A try that gets through: the next start goes on. */
        OvrSet(1);
        CHECK(GStart('W') == STATUS_SUCCESS && GV[3] == MT_GUARD_OVERRIDE, "guard: second override");
        Fresh(SOC_BOOT);
        CHECK(GPower('W', TRUE) == STATUS_SUCCESS, "guard: the try's power-on");
        GGpuUp('W');
        GPut('W', MT_STEP_START_DONE, STATUS_SUCCESS);
        GPut('W', MT_STEP_STOP, STATUS_SUCCESS);
        memset(&Ovr, 0, sizeof(Ovr));
        st = GStart('W');
        CHECK(st == STATUS_SUCCESS && !GLast.Hung && GLast.Step == 0x57u && GV[3] == MT_GUARD_GO,
              "guard: after a try that came back 0x%x step 0x%x", st, GLast.Step);
    }

    /* A try that hangs somewhere else: the guard names the new step. */
    {
        ULONG guard, hung = 0;

        memcpy(GRing, GTemplate, sizeof(GRing));
        for (ULONG seq = 1; seq <= GNext() && !hung; seq++)
            if (GEntry(seq)->Step & MT_STEP_BEGIN)
                hung = seq;
        GCut(hung);
        hung = 0;
        OvrSet(1);
        CHECK(GStart('W') == STATUS_SUCCESS && GV[3] == MT_GUARD_OVERRIDE, "guard: override for another step");
        guard = GNext();
        Fresh(SOC_BOOT);
        CHECK(GPower('W', TRUE) == STATUS_SUCCESS, "guard: the try's power-on");
        for (ULONG seq = guard + 1; seq <= GNext() && !hung; seq++)
            if (GEntry(seq)->Step == (MT_STEP_MFG_ON(3) | MT_STEP_BEGIN))
                hung = seq;
        CHECK(hung != 0, "guard: no MFG3 BEGIN in the try");
        GCut(hung);
        st = GStart('K');
        CHECK(st == MT_GUARD_STATUS && GRefused(MT_STEP_MFG_ON(3), hung, MT_GUARD_REFUSED) &&
                  GV[2] == ('W' | (ULONG)GEntry(hung)->Session << 8),
              "guard: hung again at MFG3 0x%x step 0x%x", st, GLast.Step);
    }

    /* An entry being written when the value was saved (Seq 0) is passed
     * over: the one before it decides. */
    memcpy(GRing, GTemplate, sizeof(GRing));
    {
        ULONG last = GNext();
        GPut('K', MT_STEP_MFG_ON(0) | MT_STEP_BEGIN, STATUS_PENDING);
        GEntry(last + 1)->Seq = 0;
        MtGuardScan(GRing, &GLast);
        CHECK(GLast.Step == (GEntry(last)->Step & ~MT_STEP_BEGIN) && GLast.Seq == last,
              "guard: a half-written newest entry decided (step 0x%x seq %u)", GLast.Step, GLast.Seq);
    }
}

/* ---- the probation ----
 * Mt6789Probation = N: each start counts itself, on disk before its own
 * entries (and so before anything of the power or the display), and the
 * start whose count reaches N fails without anything having hung. */

/* A start the guard let go on, up and with no stop: the panel stayed dark
 * and the tablet was restarted by its power button. */
static void PUp(UCHAR Writer)
{
    Fresh(SOC_BOOT);
    CHECK(GPower(Writer, TRUE) == STATUS_SUCCESS, "probation: power-on");
    GGpuUp(Writer);
    GPut(Writer, MT_STEP_START_DONE, STATUS_SUCCESS);
}

/* The start's PROBATION entry, right before its GUARD entry, and the
 * count on the disk before both. */
static int PCounted(ULONG Boots, ULONG Limit, NTSTATUS Written)
{
    const MT_REC_ENTRY *e = GEntry(GNext() - 1);

    return e->Step == MT_STEP_PROBATION && (NTSTATUS)e->Status == Written && e->V[0] == Boots && e->V[1] == Limit &&
           GEntry(GNext() - 2)->Step == MT_STEP_START && Prob.NextAtWrite == GNext() - 2;
}

static void TestProbation(void)
{
    MT_PROBATION p;
    NTSTATUS st;
    ULONG hung = 0;

    CHECK(MtRecHard(MT_STEP_PROBATION, STATUS_SUCCESS) && !MtStepInSequence(MT_STEP_PROBATION),
          "probation: its entry is flushed and is none of the sequences'");

    /* Not there, no key, or 0: nothing is written and nothing refuses. */
    memset(&Prob, 0, sizeof(Prob));
    memset(&Ovr, 0, sizeof(Ovr));
    MtProbationCount(&OvrIo, &p);
    CHECK(!p.Set && !MtProbationRefuses(&p) && Prob.Writes == 0, "probation: not set");
    MtProbationCount(NULL, &p);
    CHECK(!p.Set && !MtProbationRefuses(&p), "probation: no key");
    ProbSet(0);
    MtProbationCount(&OvrIo, &p);
    CHECK(!p.Set && !MtProbationRefuses(&p) && Prob.Writes == 0, "probation: a limit of 0 is none");
    /* At its top the count stays there. */
    ProbSet(3);
    Prob.HaveBoots = TRUE;
    Prob.Boots = 0xFFFFFFFFu;
    MtProbationCount(&OvrIo, &p);
    CHECK(p.Set && p.Boots == 0xFFFFFFFFu && MtProbationRefuses(&p) && Prob.Boots == 0xFFFFFFFFu,
          "probation: the count does not wrap");
    /* A limit of 1: the first start is refused. */
    ProbSet(1);
    MtProbationCount(&OvrIo, &p);
    CHECK(p.Set && p.Boots == 1 && MtProbationRefuses(&p) && Prob.Writes == 1, "probation: a limit of 1");

    /* A start with none set writes no PROBATION entry. */
    memset(&Prob, 0, sizeof(Prob));
    MtRecAdopt(GRing, 0);
    st = GStart('W');
    CHECK(st == STATUS_SUCCESS && GV[3] == MT_GUARD_GO && GEntry(GNext() - 1)->Step == MT_STEP_START &&
              Prob.Writes == 0,
          "probation: not set, no entry 0x%x", st);
    PUp('W');

    /* Set to 3 before the first start: starts 1 and 2 go on, each counted
     * before its entries; start 3 fails with the probation's verdict; so
     * does a fourth while the values stay. */
    ProbSet(3);
    for (ULONG n = 1; n <= 4; n++) {
        st = GStart('W');
        CHECK(Prob.Writes == (int)n && Prob.Boots == n && PCounted(n, 3, STATUS_SUCCESS),
              "probation: start %u counted, written before its entries (at %u, next %u)", n, Prob.NextAtWrite,
              GNext());
        if (n < 3) {
            CHECK(st == STATUS_SUCCESS && GV[3] == MT_GUARD_GO && !GLast.Hung, "probation: start %u goes on 0x%x", n,
                  st);
            PUp('W');
        } else {
            CHECK(st == MT_GUARD_STATUS && GV[3] == MT_GUARD_PROBATION && !GLast.Hung && GV[0] == 0x57u &&
                      GEntry(GNext())->Status == (ULONG)MT_GUARD_STATUS,
                  "probation: start %u refused 0x%x verdict %u", n, st, GV[3]);
            GPut('W', MT_STEP_STOP, STATUS_SUCCESS);
        }
    }
    /* The refusals are not carried: the scan finds the last start that came
     * up; and with both values deleted the next start goes on, uncounted. */
    MtGuardScan(GRing, &GLast);
    CHECK(!GLast.Hung && GLast.Step == 0x57u, "probation: a refusal of the probation is passed over (step 0x%x)",
          GLast.Step);
    memset(&Prob, 0, sizeof(Prob));
    st = GStart('W');
    CHECK(st == STATUS_SUCCESS && GV[3] == MT_GUARD_GO && Prob.Writes == 0 &&
              GEntry(GNext() - 1)->Step == MT_STEP_START,
          "probation: deleted, the next start goes on 0x%x", st);
    /* malikm's values are its own: the same for the other writer. */
    ProbSet(3);
    Prob.HaveBoots = TRUE;
    Prob.Boots = 2;
    st = GStart('K');
    CHECK(st == MT_GUARD_STATUS && GV[3] == MT_GUARD_PROBATION && PCounted(3, 3, STATUS_SUCCESS),
          "probation: malikm's third start 0x%x", st);
    GPut('K', MT_STEP_STOP, STATUS_SUCCESS);

    /* A count that cannot be written refuses: the next start could not
     * know of this one. */
    ProbSet(3);
    Prob.WriteFails = TRUE;
    st = GStart('W');
    CHECK(st == MT_GUARD_STATUS && GV[3] == MT_GUARD_PROBATION && PCounted(1, 3, STATUS_ACCESS_DENIED) &&
              !Prob.HaveBoots,
          "probation: unwritten count 0x%x", st);
    GPut('W', MT_STEP_STOP, STATUS_SUCCESS);

    /* An override at a start the probation refuses, nothing hung: kept,
     * neither used nor deleted; the next start without the probation
     * deletes it as stale. */
    ProbSet(1);
    OvrSet(1);
    st = GStart('W');
    CHECK(st == MT_GUARD_STATUS && GV[3] == MT_GUARD_PROBATION && Ovr.Set && Ovr.Clears == 0,
          "probation: override kept 0x%x verdict %u", st, GV[3]);
    GPut('W', MT_STEP_STOP, STATUS_SUCCESS);
    memset(&Prob, 0, sizeof(Prob));
    st = GStart('W');
    CHECK(st == STATUS_SUCCESS && GV[3] == MT_GUARD_STALE && !Ovr.Set, "probation: then stale 0x%x verdict %u", st,
          GV[3]);

    /* A hang and the probation both: the hang's refusal, carried as always,
     * and the override kept for the start after the values are deleted. */
    memcpy(GRing, GTemplate, sizeof(GRing));
    for (ULONG seq = 1; seq <= GNext() && !hung; seq++)
        if (GEntry(seq)->Step == (MT_STEP_MFG_ON(2) | MT_STEP_BEGIN))
            hung = seq;
    GCut(hung);
    ProbSet(3);
    Prob.HaveBoots = TRUE;
    Prob.Boots = 2;
    OvrSet(1);
    st = GStart('W');
    CHECK(st == MT_GUARD_STATUS && GRefused(MT_STEP_MFG_ON(2), hung, MT_GUARD_REFUSED) && Ovr.Set &&
              Ovr.Clears == 0 && PCounted(3, 3, STATUS_SUCCESS),
          "probation: hung and at the limit 0x%x verdict %u", st, GV[3]);
    GPut('W', MT_STEP_STOP, STATUS_SUCCESS);
    memset(&Prob, 0, sizeof(Prob));
    st = GStart('W');
    CHECK(st == STATUS_SUCCESS && GRefused(MT_STEP_MFG_ON(2), hung, MT_GUARD_OVERRIDE) && !Ovr.Set,
          "probation: deleted, the override's try 0x%x verdict %u", st, GV[3]);
    memset(&Ovr, 0, sizeof(Ovr));
}

/* ---- a record as the drivers leave it, for tools/mt6789-record.py ----
 * mt6789-host --record FILE also writes a ring the way the drivers do:
 * MtRecAdopt and MtRecAppend, the power sequences of mt6789_power.c run on
 * the model, and the drivers' own entries as mt6789.c, device.c,
 * mt6789_host.c and maligpu.c make them, the start guard's verdict with
 * them. Four boots: maliwddm, going to D3 and back often enough to wrap
 * the ring; malikm with MFG2 never powering up; maliwddm starting, its
 * first job and its stop; malikm stopping at its first read of GPU_ID, as
 * a hang leaves it. A second file (mt6789-host --record RING GUARD) goes
 * on from there: maliwddm and malikm refused by the start guard, then
 * maliwddm on the override, up again; then maliwddm on a probation of 3,
 * up twice with no stop (a dark panel, restarted by hand), and refused by
 * the probation at the third start. */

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

static MT_GUARD OutGuard;

static void Boot(UCHAR Writer, ULONG T0)
{
    Fresh(SOC_BOOT);
    SocRing = Out;
    SocRingWriter = Writer;
    SocRingT0 = T0;
    MtRecAdopt(Out, MT_REC_BYTES);
    MtGuardScan(Out, &OutGuard);
}

static void PutHook(void *Ctx, ULONG Step, NTSTATUS St, ULONG A, ULONG B, ULONG C, ULONG D)
{
    (void)Ctx;
    Put(Step, St, A, B, C, D);
}

/* MtGuardStart, right after START; Ovr is the override, Prob the
 * probation. */
static NTSTATUS Guard(void)
{
    NTSTATUS st;

    ProbRing = Out;
    st = MtGuardRun(&OutGuard, &OvrIo, PutHook, NULL);
    ProbRing = NULL;
    return st;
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

/* maliwddm's start after the guard, up to the lease (mt6789.c):
 * resources, the display dxgkrnl handed over against DFBI, the panel's
 * EDID. */
static void WddmResources(void)
{
    Put(MT_STEP_RESOURCES, STATUS_SUCCESS, MT_HAVE_GPU | MT_HAVE_MFGTOP | MT_HAVE_OVL | MT_HAVE_DSI | MT_HAVE_PWM, 5,
        0, 0);
    Put(MT_STEP_POST_DISPLAY, STATUS_SUCCESS, 2240, 1400, 8960, MT_D3DFMT_R8G8B8);
    Put(MT_STEP_POST_FB, STATUS_SUCCESS, OUT_FB, 0, MT_D3DFMT_X8R8G8B8, 0);
    Put(MT_STEP_DFBI, STATUS_SUCCESS, 2240u << 16 | 1400, 8960, OUT_FB, 0);
    Put(MT_STEP_DFBI_FB, STATUS_SUCCESS, 0, OUT_FB_SIZE, 1 | 1 << 8 | 1 << 16, 0);
    Put(MT_STEP_EDID, STATUS_SUCCESS, 128, 0x0E4C, 0x7010, 0);
    Attach();
}

/* maliwddm's start: START, the guard going on, the rest. */
static void WddmStart(void)
{
    Put(MT_STEP_START, STATUS_SUCCESS, 14, 0, 0, 0);
    CHECK(Guard() == STATUS_SUCCESS, "record: maliwddm's guard");
    WddmResources();
}

/* maliwddm's look at the GPU's timestamp at a start (MtGpuTimeCheck): a
 * 2 ms window and a 2 ms gap at 13 MHz, the generic timer's rate on the
 * MT6789 (CNTFRQ_EL0, the device tree's arch timer clock-frequency). */
static void TestGpuTime(void)
{
    CHECK(MtGpuTimeCheck(TRUE, 26004, 26001, 3, 26010) == STATUS_SUCCESS, "gpu time: the system count");
    CHECK(MtGpuTimeCheck(TRUE, 26001, 26004, -14, 26010) == STATUS_SUCCESS, "gpu time: read jitter");
    CHECK(MtGpuTimeCheck(FALSE, 26004, 26001, 3, 26010) == STATUS_IO_TIMEOUT, "gpu time: never running");
    CHECK(MtGpuTimeCheck(TRUE, 26004, 0, 3, 0) == STATUS_INVALID_PARAMETER, "gpu time: the timer stands");
    CHECK(MtGpuTimeCheck(TRUE, 0, 26001, -26010, 26010) == STATUS_DEVICE_NOT_READY, "gpu time: frozen");
    /* 26 MHz, or a timestamp at the GPU's clock, against a 13 MHz timer. */
    CHECK(MtGpuTimeCheck(TRUE, 52002, 26001, 0, 26010) == STATUS_DEVICE_CONFIGURATION_ERROR, "gpu time: twice");
    CHECK(MtGpuTimeCheck(TRUE, 26001 + 261, 26001, 0, 26010) == STATUS_DEVICE_CONFIGURATION_ERROR,
          "gpu time: 1%% fast");
    CHECK(MtGpuTimeCheck(TRUE, 26001 + 260, 26001, 0, 26010) == STATUS_SUCCESS, "gpu time: just inside 1%%");
    /* Standing still while stopped: the gap's ticks missing. */
    CHECK(MtGpuTimeCheck(TRUE, 26004, 26001, -26000, 26010) == STATUS_NOT_SUPPORTED, "gpu time: own count");
    CHECK(MtGpuTimeCheck(TRUE, 26004, 26001, 277, 26010) == STATUS_NOT_SUPPORTED, "gpu time: ahead over the gap");
    CHECK(MtGpuTimeCheck(TRUE, 26004, 26001, 276, 26010) == STATUS_SUCCESS, "gpu time: lag at the limit");
    CHECK(!MtRecHard(MT_STEP_GPU_TIME, STATUS_SUCCESS) && MtRecHard(MT_STEP_GPU_TIME, STATUS_NOT_SUPPORTED) &&
          !MtStepInSequence(MT_STEP_GPU_TIME) && !MtStepInSequence(MT_STEP_GPU_TIME_BASE),
          "gpu time: not a sequence step, flushed when it fails");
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
    /* The timestamp: 13 MHz, the system count (GPU_TIMESTAMP 0x1_00000040
     * ahead of CNTVCT_EL0), QueryPerformanceCounter at 13 MHz too. */
    Put(MT_STEP_GPU_TIME, MtGpuTimeCheck(TRUE, 26004, 26001, 3, 26010), 13000000, 26004, 26001, 3);
    Put(MT_STEP_GPU_TIME_BASE, STATUS_SUCCESS, 0x40, 0x1, 13000000, 26010);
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
    CHECK(Guard() == STATUS_SUCCESS && !OutGuard.Hung && OutGuard.Step == MT_STEP_OFF_DONE,
          "record: boot 2 guard, step 0x%x", OutGuard.Step);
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
    Put(MT_STEP_GPU_TIME, MtGpuTimeCheck(TRUE, 26004, 26001, 3, 26010), 13000000, 26004, 26001, 3);
    Put(MT_STEP_GPU_TIME_BASE, STATUS_SUCCESS, 0x40, 0x1, 13000000, 26010);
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
    CHECK(Guard() == STATUS_SUCCESS && !OutGuard.Hung && OutGuard.Step == MT_STEP_OFF_DONE,
          "record: boot 4 guard, step 0x%x", OutGuard.Step);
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

/* After TestRecordFile: boot 4 hung at the BEGIN of GPU_ID. */
static void TestGuardFile(const char *Path)
{
    MT_REC_HEADER *h = (MT_REC_HEADER *)Out;
    ULONG hung = (ULONG)h->Next;
    FILE *f;

    memset(&Ovr, 0, sizeof(Ovr));
    /* Boot 5, maliwddm: refused at START; dxgkrnl's RemoveDevice then
     * closes the record (MwMt6789Close). */
    Boot('W', 7400);
    CHECK(OutGuard.Hung && OutGuard.Step == MK_STEP_GPU_ID && OutGuard.Seq == hung && OutGuard.Who == ('K' | 4u << 8),
          "guard file: boot 5 scan step 0x%x seq %u", OutGuard.Step, OutGuard.Seq);
    Put(MT_STEP_START, STATUS_SUCCESS, 14, 0, 0, 0);
    CHECK(Guard() == MT_GUARD_STATUS, "guard file: boot 5 refused");
    Put(MT_STEP_STOP, STATUS_SUCCESS, 0, 0, 0, 0);

    /* Boot 6, malikm: refused too, on boot 5's GUARD entry. */
    Boot('K', 6900);
    CHECK(OutGuard.Hung && OutGuard.Step == MK_STEP_GPU_ID && OutGuard.Seq == hung, "guard file: boot 6 scan");
    Put(MT_STEP_START, STATUS_SUCCESS, 8, 0, 0, 0);
    CHECK(Guard() == MT_GUARD_STATUS, "guard file: boot 6 refused");
    Put(MT_STEP_STOP, STATUS_SUCCESS, 0, 0, 0, 0);

    /* Boot 7, maliwddm on the override: one try, which comes up. */
    Boot('W', 7300);
    OvrSet(1);
    Put(MT_STEP_START, STATUS_SUCCESS, 14, 0, 0, 0);
    CHECK(Guard() == STATUS_SUCCESS && !Ovr.Set, "guard file: boot 7 override");
    WddmResources();
    CHECK(Leased(TRUE) == STATUS_SUCCESS, "guard file: boot 7 on");
    GpuUp();
    Put(MT_STEP_START_DONE, STATUS_SUCCESS, 1, 3, 1, 1);
    SocRing = NULL;
    {
        MT_GUARD g;
        MtGuardScan(Out, &g);
        CHECK(!g.Hung && g.Step == MK_STEP_GPU_READY && g.Seq == (ULONG)h->Next - 1, "guard file: goes on after");
    }

    /* Boots 8 and 9, maliwddm on a probation of 3: counted, up, and never
     * stopped. Boot 10: the third start, refused by the probation. */
    memset(&Ovr, 0, sizeof(Ovr));
    ProbSet(3);
    for (int boot = 8; boot <= 10; boot++) {
        Boot('W', 7200 + 10 * (ULONG)boot);
        Put(MT_STEP_START, STATUS_SUCCESS, 14, 0, 0, 0);
        if (boot < 10) {
            CHECK(Guard() == STATUS_SUCCESS && Prob.Boots == (ULONG)boot - 7, "guard file: boot %d on probation", boot);
            WddmResources();
            CHECK(Leased(TRUE) == STATUS_SUCCESS, "guard file: boot %d on", boot);
            GpuUp();
            Put(MT_STEP_START_DONE, STATUS_SUCCESS, 1, 3, 1, 1);
        } else {
            CHECK(Guard() == MT_GUARD_STATUS && Prob.Boots == 3, "guard file: boot 10 refused by the probation");
            Put(MT_STEP_STOP, STATUS_SUCCESS, 0, 0, 0, 0);
        }
    }
    SocRing = NULL;
    memset(&Prob, 0, sizeof(Prob));
    {
        MT_GUARD g;
        MtGuardScan(Out, &g);
        CHECK(!g.Hung && g.Step == MK_STEP_GPU_READY, "guard file: goes on after the probation's refusal");
    }
    f = fopen(Path, "wb");
    CHECK(f != NULL && fwrite(Out, 1, sizeof(Out), f) == sizeof(Out) && fclose(f) == 0, "guard file: writing %s",
          Path);
}

int main(int argc, char **argv)
{
    const char *record = NULL, *guard = NULL, *dvfs = NULL;

    if (argc >= 3 && argc <= 5 && !strcmp(argv[1], "--record")) {
        record = argv[2];
        guard = argc >= 4 ? argv[3] : NULL;
        dvfs = argc == 5 ? argv[4] : NULL;
    } else if (argc != 1) {
        fprintf(stderr, "usage: %s [--record RING [GUARD [DVFS]]]\n", argv[0]);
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
    TestGuard();
    TestProbation();
    TestGpuTime();
    TestOppTables();
    TestDevinfo();
    TestGovernor();
    TestOppChanges();
    TestOppFailures();
    TestDvfs();
    if (record)
        TestRecordFile(record);
    if (guard)
        TestGuardFile(guard);
    if (dvfs)
        TestDvfsFile(dvfs);
    printf("%d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
    return fails != 0;
}
