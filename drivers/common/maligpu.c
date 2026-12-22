// SPDX-License-Identifier: GPL-2.0
/*
 * The Mali GPU itself: see maligpu.h. Moved out of drivers/malikm/gpu.c
 * unchanged in behaviour, so the WDDM driver can share it.
 */
#include "maligpu.h"

/* Poll (reg & mask) == want, 10 us apart, for up to Us microseconds. */
static BOOLEAN Poll(MK_GPU *Gpu, ULONG Off, ULONG Mask, ULONG Want, ULONG Us)
{
    for (ULONG i = 0; i <= Us / 10; i++) {
        if ((MK_RD(Gpu, Off) & Mask) == Want)
            return TRUE;
        KeStallExecutionProcessor(10);
    }
    return FALSE;
}

/* ---- power-up ---- */

enum { STEP_PMU = 1, STEP_ID, STEP_RESET, STEP_POWER, STEP_MMU, STEP_READY };

/* GPU registers are inaccessible before the power domain and bus are
 * ready. Use the Rockchip SoC's PMU or the MT6789 power owner's result. */
#ifdef MALI_SOC_RK3576
static BOOLEAN PmuSaysGpuIsOn(MK_GPU *Gpu)
{
    return MkSocGpuPowered(Gpu->Soc);
}
#else
static BOOLEAN PmuSaysGpuIsOn(MK_GPU *Gpu)
{
    return Gpu->Powered;
}
#endif

static void ReadFeatures(MK_GPU *Gpu)
{
    GPU_FEATURES *f = &Gpu->F;
    ULONG id = MK_RD(Gpu, GPU_ID);

    f->Id = id >> 16;
    f->Revision = id & 0xffff;
    f->L2Features = MK_RD(Gpu, GPU_L2_FEATURES);
    f->CoreFeatures = MK_RD(Gpu, GPU_CORE_FEATURES);
    f->TilerFeatures = MK_RD(Gpu, GPU_TILER_FEATURES);
    f->MemFeatures = MK_RD(Gpu, GPU_MEM_FEATURES);
    f->MmuFeatures = MK_RD(Gpu, GPU_MMU_FEATURES);
    f->ThreadFeatures = MK_RD(Gpu, GPU_THREAD_FEATURES);
    f->MaxThreads = MK_RD(Gpu, GPU_THREAD_MAX_THREADS);
    f->MaxWorkgroupSize = MK_RD(Gpu, GPU_THREAD_MAX_WORKGROUP_SIZE);
    f->MaxBarrierSize = MK_RD(Gpu, GPU_THREAD_MAX_BARRIER_SIZE);
    f->CoherencyFeatures = MK_RD(Gpu, GPU_COHERENCY_FEATURES);   /* G52 has COHERENCY_REG */
    f->AfbcFeatures = MK_RD(Gpu, GPU_AFBC_FEATURES);
    for (ULONG i = 0; i < 4; i++)
        f->TextureFeatures[i] = MK_RD(Gpu, GPU_TEXTURE_FEATURES(i));
    f->AsPresent = MK_RD(Gpu, GPU_AS_PRESENT);
    f->JsPresent = MK_RD(Gpu, GPU_JS_PRESENT);
    for (ULONG i = 0; i < 16; i++)
        if (f->JsPresent & (1u << i))
            f->JsFeatures[i] = MK_RD(Gpu, GPU_JS_FEATURES(i));
    f->ShaderPresent = MK_RD(Gpu, GPU_SHADER_PRESENT_LO) | ((ULONG64)MK_RD(Gpu, GPU_SHADER_PRESENT_HI) << 32);
    f->TilerPresent = MK_RD(Gpu, GPU_TILER_PRESENT_LO) | ((ULONG64)MK_RD(Gpu, GPU_TILER_PRESENT_HI) << 32);
    f->L2Present = MK_RD(Gpu, GPU_L2_PRESENT_LO) | ((ULONG64)MK_RD(Gpu, GPU_L2_PRESENT_HI) << 32);
    f->StackPresent = MK_RD(Gpu, GPU_STACK_PRESENT_LO) | ((ULONG64)MK_RD(Gpu, GPU_STACK_PRESENT_HI) << 32);
    f->ThreadTlsAlloc = MK_RD(Gpu, GPU_THREAD_TLS_ALLOC);
    f->NrCoreGroups = 0;
    for (ULONG64 m = f->L2Present; m != 0; m &= m - 1)
        f->NrCoreGroups++;
}

/* The reset under way, waited for on the raw status. kbase gives a soft and
 * a hard reset 500 ms each (mali_kbase_defs.h RESET_TIMEOUT). The MT6789's
 * callers may sleep and do after the first millisecond; upstream's reset at
 * interrupt level and keep panfrost's 10 ms. */
static BOOLEAN ResetDone(MK_GPU *Gpu)
{
#ifdef MALI_SOC_MT6789
    ULONG64 end = KeQueryInterruptTime() + 500 * 10000ull;
    LARGE_INTEGER ms;

    ms.QuadPart = -10000;
    if (Poll(Gpu, GPU_INT_RAWSTAT, GPU_IRQ_RESET_COMPLETED, GPU_IRQ_RESET_COMPLETED, 1000))
        return TRUE;
    while (KeQueryInterruptTime() < end) {
        (void)KeDelayExecutionThread(KernelMode, FALSE, &ms);
        if (MK_RD(Gpu, GPU_INT_RAWSTAT) & GPU_IRQ_RESET_COMPLETED)
            return TRUE;
    }
    return FALSE;
#else
    return Poll(Gpu, GPU_INT_RAWSTAT, GPU_IRQ_RESET_COMPLETED, GPU_IRQ_RESET_COMPLETED, 10000);
#endif
}

/* 1 if the soft reset completed, 2 if the hard one did, 0 if neither. The
 * interrupts are off from here to IrqsOn. */
static ULONG SoftReset(MK_GPU *Gpu)
{
    ULONG how = 1;

    MK_WR(Gpu, JOB_INT_MASK, 0);
    MK_WR(Gpu, MMU_INT_MASK, 0);
    MK_WR(Gpu, GPU_INT_MASK, 0);
    MK_WR(Gpu, GPU_INT_CLEAR, GPU_IRQ_RESET_COMPLETED);
    MK_WR(Gpu, GPU_CMD, GPU_CMD_SOFT_RESET);
    if (!ResetDone(Gpu)) {
        how = 2;
        MK_WR(Gpu, GPU_CMD, GPU_CMD_HARD_RESET);
        if (!ResetDone(Gpu))
            return 0;
    }
    MK_WR(Gpu, GPU_INT_CLEAR, 0xffffffff);
    return how;
}

/* The end of a bring-up (kbase_pm_enable_interrupts): each block cleared,
 * then unmasked. Ready comes first, or an interrupt that is pending at the
 * unmask finds an ISR that does not take it: the lines are level-triggered. */
static void IrqsOn(MK_GPU *Gpu)
{
    Gpu->AsStuck = FALSE;
    Gpu->Ready = TRUE;
    MK_WR(Gpu, GPU_INT_CLEAR, 0xffffffff);
    MK_WR(Gpu, GPU_INT_MASK, GPU_IRQ_FAULT | GPU_IRQ_MULTIPLE_FAULT);
    MK_WR(Gpu, JOB_INT_CLEAR, 0xffffffff);
    MK_WR(Gpu, JOB_INT_MASK, 0x00070007);   /* done and error, slots 0-2 */
    MK_WR(Gpu, MMU_INT_CLEAR, 0xffffffff);
    MK_WR(Gpu, MMU_INT_MASK, 0xffffffff);
}

/* 0 if all came up, else 1 the L2, 2 the shader cores, 3 the tiler. */
static ULONG GpuPowerOn(MK_GPU *Gpu)
{
    GPU_FEATURES *f = &Gpu->F;
    ULONG tiler = MK_RD(Gpu, GPU_TILER_CONFIG);

#ifdef MALI_SOC_MT6789
    /* The stock kbase on this GPU (kbase_pm_init_hw: kbase_set_sc_quirks,
     * kbase_set_mmu_quirks, kbase_set_gpu_quirks, the coherency mode): each
     * register keeps what the reset left in it, see maligpu.h. */
    ULONG sc = MK_RD(Gpu, GPU_SHADER_CONFIG);
    ULONG mmu = MK_RD(Gpu, GPU_L2_MMU_CONFIG);
    ULONG jm = MK_RD(Gpu, GPU_JM_CONFIG);

    MK_WR(Gpu, GPU_SHADER_CONFIG, sc | SC_VAR_ALGORITHM);
    MK_WR(Gpu, GPU_TILER_CONFIG, tiler);
    MK_WR(Gpu, GPU_L2_MMU_CONFIG, mmu & ~L2_MMU_CONFIG_LIMITS);
    MK_WR(Gpu, GPU_JM_CONFIG, jm | JM_DEFAULT_IDVS_GROUP_SIZE << JM_IDVS_GROUP_SIZE_SHIFT);
    MK_WR(Gpu, GPU_COHERENCY_ENABLE, GPU_COHERENCY_NONE);
    MK_REC(Gpu, MK_STEP_GPU_CONFIG, STATUS_SUCCESS, sc, tiler, mmu, jm);
#else
    /* panfrost_gpu_init_quirks on a G52: no shader quirks, TILER_CONFIG
     * written back as read, the default IDVS group size. */
    MK_WR(Gpu, GPU_TILER_CONFIG, tiler);
    MK_WR(Gpu, GPU_JM_CONFIG, JM_DEFAULT_IDVS_GROUP_SIZE << JM_IDVS_GROUP_SIZE_SHIFT);
#endif

    MK_WR(Gpu, L2_PWRON_LO, (ULONG)f->L2Present);
    if (!Poll(Gpu, L2_READY_LO, 0xffffffff, (ULONG)f->L2Present, 20000))
        return 1;
    MK_WR(Gpu, SHADER_PWRON_LO, (ULONG)f->ShaderPresent);
    if (!Poll(Gpu, SHADER_READY_LO, 0xffffffff, (ULONG)f->ShaderPresent, 20000))
        return 2;
    MK_WR(Gpu, TILER_PWRON_LO, (ULONG)f->TilerPresent);
    return Poll(Gpu, TILER_READY_LO, 0xffffffff, (ULONG)f->TilerPresent, 1000) ? 0 : 3;
}

/* panfrost_mmu.c wait_ready: 100 ms, and the GPU hangs if it is not done by
 * then. */
static BOOLEAN AsWaitReady(MK_GPU *Gpu)
{
    return Poll(Gpu, AS0 + AS_STATUS, AS_STATUS_ACTIVE, 0, 100000);
}

/* panfrost_mmu.c write_cmd: a command only once the last one has ended. */
static BOOLEAN AsCommand(MK_GPU *Gpu, ULONG Cmd)
{
    if (!AsWaitReady(Gpu))
        return FALSE;
    MK_WR(Gpu, AS0 + AS_COMMAND, Cmd);
    return TRUE;
}

/* AS0 in this build's page-table format (malimmu_calc.h): Mali LPAE with
 * TRANSTAB's table and read-inner bits, or AArch64 4 KiB with the mode in
 * TRANSCFG. Memory attributes as Linux programs them for the format; leaf
 * entries use ATTRINDX 1, write-back. */
static BOOLEAN AsEnable(MK_GPU *Gpu)
{
    ULONG64 transtab = MkmTranstab(MK_PT_FORMAT, Gpu->L0Pa);
    ULONG64 memattr = MkmMemattr(MK_PT_FORMAT);
    ULONG64 transcfg = MkmTranscfg(MK_PT_FORMAT);
    BOOLEAN ok;

    MK_WR(Gpu, AS0 + AS_TRANSTAB_LO, (ULONG)transtab);
    MK_WR(Gpu, AS0 + AS_TRANSTAB_HI, (ULONG)(transtab >> 32));
    MK_WR(Gpu, AS0 + AS_MEMATTR_LO, (ULONG)memattr);
    MK_WR(Gpu, AS0 + AS_MEMATTR_HI, (ULONG)(memattr >> 32));
    MK_WR(Gpu, AS0 + AS_TRANSCFG_LO, (ULONG)transcfg);
    MK_WR(Gpu, AS0 + AS_TRANSCFG_HI, (ULONG)(transcfg >> 32));
    ok = AsCommand(Gpu, AS_COMMAND_UPDATE) && AsWaitReady(Gpu);
    MK_REC(Gpu, MK_STEP_GPU_AS, ok ? STATUS_SUCCESS : STATUS_IO_TIMEOUT, (ULONG)transtab, (ULONG)transcfg,
           (ULONG)memattr, (ULONG)(memattr >> 32));
    return ok;
}

/* ---- the cycle counter and the timestamp ---- */

static void CycleStart(MK_GPU *Gpu)
{
    MK_WR(Gpu, GPU_CMD, GPU_CMD_CYCLE_COUNT_START);
}

/* After a reset, which stops the counter: started again for its users. */
static void CycleRestart(MK_GPU *Gpu)
{
    if (Gpu->CycleRefs != 0)
        CycleStart(Gpu);
}

void MkCycleGet(MK_GPU *Gpu)
{
    if (++Gpu->CycleRefs == 1) {
        if (Gpu->Ready)
            CycleStart(Gpu);
    } else if (Gpu->Ready && !(MK_RD(Gpu, GPU_STATUS) & GPU_STATUS_CYCLE_COUNT_ACTIVE)) {
        /* kbase's kick: users, yet the counter is not running. */
        CycleStart(Gpu);
    }
}

void MkCyclePut(MK_GPU *Gpu)
{
    if (Gpu->CycleRefs == 0)
        return;
    if (--Gpu->CycleRefs == 0 && Gpu->Ready)
        MK_WR(Gpu, GPU_CMD, GPU_CMD_CYCLE_COUNT_STOP);
}

BOOLEAN MkCycleActive(MK_GPU *Gpu, ULONG Us)
{
    return (BOOLEAN)(Gpu->Ready && Poll(Gpu, GPU_STATUS, GPU_STATUS_CYCLE_COUNT_ACTIVE, GPU_STATUS_CYCLE_COUNT_ACTIVE, Us));
}

ULONG64 MkTimestamp(MK_GPU *Gpu)
{
    ULONG hi = MK_RD(Gpu, GPU_TIMESTAMP_HI), lo = 0;

    for (ULONG i = 0; i < 4; i++) {
        ULONG again;

        lo = MK_RD(Gpu, GPU_TIMESTAMP_LO);
        again = MK_RD(Gpu, GPU_TIMESTAMP_HI);
        if (again == hi)
            break;
        hi = again;
    }
    return (ULONG64)hi << 32 | lo;
}

BOOLEAN MkGpuBringup(MK_GPU *Gpu)
{
    BOOLEAN ok = TRUE;

    MkGpuStop(Gpu);
#ifdef MALI_SOC_MT6789
    ok = Gpu->Powered;                      /* elsewhere any IRQL: no PMU mapping here */
#endif
    ok = ok && SoftReset(Gpu) != 0 && GpuPowerOn(Gpu) == 0 && AsEnable(Gpu);
    if (ok) {
        CycleRestart(Gpu);
        IrqsOn(Gpu);
    }
    MK_REC(Gpu, MK_STEP_GPU_AGAIN, ok ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY, Gpu->Resets, 0, 0, 0);
    return ok;
}

NTSTATUS MkGpuInit(MK_GPU *Gpu)
{
    ULONG id, how, which, expected;

#ifdef MALI_SOC_RK3576
    if (Gpu->Soc == NULL)
        return STATUS_NOT_SUPPORTED;
    /* A CSF Mali (the RK3588's G610) has no job slots: maliwddm drives it
     * through csfgpu.c, and nothing here may touch it. */
    if (MkSocHas(Gpu->Soc, MK_SOC_CAP_CSF))
        return STATUS_NOT_SUPPORTED;
    expected = Gpu->Soc->Prod;
    MK_LOG(Gpu, L"Soc", Gpu->Soc->Id);
#else
    expected = MALI_GPU_ID;
#endif
    Gpu->JobNoted = FALSE;
    MK_LOG(Gpu, L"Step", STEP_PMU);
    if (!PmuSaysGpuIsOn(Gpu)) {
        MK_REC(Gpu, MK_STEP_GPU_ID, STATUS_DEVICE_NOT_READY, 0, expected, 0, 0);
        return STATUS_DEVICE_NOT_READY;
    }

    MK_LOG(Gpu, L"Step", STEP_ID);
    MK_REC(Gpu, MK_STEP_GPU_ID | MK_STEP_BEGIN, STATUS_SUCCESS, 0, expected, 0, 0);
    id = MK_RD(Gpu, GPU_ID);
    MK_LOG(Gpu, L"GpuId", id);
#ifdef MALI_SOC_RK3576
    if (!MkSocGpuIdOk(Gpu->Soc, id)) {
#else
    if ((id >> 16) != expected) {
#endif
        MK_REC(Gpu, MK_STEP_GPU_ID, STATUS_DEVICE_CONFIGURATION_ERROR, id, expected, 0, 0);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    MK_REC(Gpu, MK_STEP_GPU_ID, STATUS_SUCCESS, id, expected, 0, 0);

    MK_LOG(Gpu, L"Step", STEP_RESET);
    how = SoftReset(Gpu);
    MK_REC(Gpu, MK_STEP_GPU_RESET, how ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY, how,
           MK_RD(Gpu, GPU_INT_RAWSTAT), 0, 0);
    if (how == 0)
        return STATUS_DEVICE_NOT_READY;
    ReadFeatures(Gpu);
    MK_LOG(Gpu, L"ShaderPresent", (ULONG)Gpu->F.ShaderPresent);
    MK_LOG(Gpu, L"MmuFeatures", Gpu->F.MmuFeatures);
    MK_REC(Gpu, MK_STEP_GPU_PRESENT, STATUS_SUCCESS, (ULONG)Gpu->F.ShaderPresent, (ULONG)Gpu->F.TilerPresent,
           (ULONG)Gpu->F.L2Present, (ULONG)Gpu->F.StackPresent);
#ifdef MALI_SOC_MT6789
    if (Gpu->F.ShaderPresent & MT6789_SHADER_CORES)
        Gpu->F.ShaderPresent &= MT6789_SHADER_CORES;
#endif
    /* The tables are four levels deep in both formats (MKM_VA_BITS); an
     * AArch64 walk is that deep only for a 48-bit input address size. */
    {
        NTSTATUS st = MK_PT_FORMAT == MKM_AARCH64_4K && (Gpu->F.MmuFeatures & 0xFF) < MKM_VA_BITS
                          ? STATUS_DEVICE_CONFIGURATION_ERROR : STATUS_SUCCESS;
        MK_REC(Gpu, MK_STEP_GPU_FEATURES, st, Gpu->F.L2Features, Gpu->F.CoreFeatures, Gpu->F.MmuFeatures,
               Gpu->F.AsPresent | Gpu->F.JsPresent << 16);
        if (!NT_SUCCESS(st))
            return st;
    }

    MK_LOG(Gpu, L"Step", STEP_POWER);
    which = GpuPowerOn(Gpu);
    MK_REC(Gpu, MK_STEP_GPU_CORES, which ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS, MK_RD(Gpu, L2_READY_LO),
           MK_RD(Gpu, SHADER_READY_LO), MK_RD(Gpu, TILER_READY_LO), which);
    if (which != 0)
        return STATUS_DEVICE_NOT_READY;

    MK_LOG(Gpu, L"Step", STEP_MMU);
    if (!AsEnable(Gpu))
        return STATUS_DEVICE_NOT_READY;
    CycleRestart(Gpu);
    IrqsOn(Gpu);
    MK_LOG(Gpu, L"Step", STEP_READY);
    MK_REC(Gpu, MK_STEP_GPU_READY, STATUS_SUCCESS, 0, 0, 0, 0);
    return STATUS_SUCCESS;
}

void MkGpuStop(MK_GPU *Gpu)
{
    if (!Gpu->Ready)
        return;
    MK_WR(Gpu, JOB_INT_MASK, 0);
    MK_WR(Gpu, MMU_INT_MASK, 0);
    MK_WR(Gpu, GPU_INT_MASK, 0);
    Gpu->Ready = FALSE;
}

#ifdef MALI_SOC_MT6789
/* The L2 cleaned and invalidated, if it is on: kbase_gpu_start_cache_clean.
 * KBASE_CLEAN_CACHE_TIMEOUT_CYCLES is 12000000, 31 ms at the lowest
 * operating point, 390 MHz. */
static BOOLEAN CleanL2(MK_GPU *Gpu)
{
    BOOLEAN ok;

    if (MK_RD(Gpu, L2_READY_LO) == 0)
        return TRUE;
    MK_WR(Gpu, GPU_INT_CLEAR, GPU_IRQ_CLEAN_CACHES_COMPLETED);
    MK_WR(Gpu, GPU_CMD, GPU_CMD_CLEAN_INV_CACHES);
    ok = Poll(Gpu, GPU_INT_RAWSTAT, GPU_IRQ_CLEAN_CACHES_COMPLETED, GPU_IRQ_CLEAN_CACHES_COMPLETED, 31000);
    MK_WR(Gpu, GPU_INT_CLEAR, GPU_IRQ_CLEAN_CACHES_COMPLETED);
    return ok;
}
#endif

/* The stock kbase's way down for a G57 (mali_kbase_pm_driver.c, the shader
 * and L2 state machines): the L2 cleaned before the shader cores go, whose
 * evictions it can lose (TTRX_921), and again after them; the L2 and the
 * tiler then stay on until the power domains go (GPU2017_1336, l2_always_on).
 * Only with those domains on; nothing is touched on the RK3576, whose
 * firmware keeps them. */
NTSTATUS MkGpuCoresOff(MK_GPU *Gpu)
{
#ifdef MALI_SOC_MT6789
    ULONG which = 0;

    if (Gpu->Regs == NULL || !Gpu->Powered || Gpu->Ready)
        return STATUS_INVALID_DEVICE_STATE;
    if (!CleanL2(Gpu))
        which = 3;
    MK_WR(Gpu, SHADER_PWROFF_LO, (ULONG)Gpu->F.ShaderPresent);
    if (!Poll(Gpu, SHADER_PWRTRANS_LO, 0xffffffff, 0, 2000) || !Poll(Gpu, SHADER_READY_LO, 0xffffffff, 0, 2000))
        which = 1;
    if (!CleanL2(Gpu) && which == 0)
        which = 3;
    MK_REC(Gpu, MK_STEP_GPU_OFF, which ? STATUS_IO_TIMEOUT : STATUS_SUCCESS, MK_RD(Gpu, SHADER_READY_LO),
           MK_RD(Gpu, TILER_READY_LO), MK_RD(Gpu, L2_READY_LO), which);
    return which ? STATUS_IO_TIMEOUT : STATUS_SUCCESS;
#else
    UNREFERENCED_PARAMETER(Gpu);
    return STATUS_SUCCESS;
#endif
}

/* Bits: the slot's done (bit Slot) and error (bit 16 + Slot) interrupts as
 * the caller took them; neither is a job that timed out or faulted the MMU
 * without ending. */
void MkGpuNoteJob(MK_GPU *Gpu, ULONG Slot, ULONG Bits)
{
    NTSTATUS st;

    if (Gpu->JobNoted || Slot >= 3)
        return;
    Gpu->JobNoted = TRUE;
    if (Bits & (1u << (16 + Slot)))
        st = STATUS_UNSUCCESSFUL;
    else if (Bits & (1u << Slot))
        st = STATUS_SUCCESS;
    else
        st = STATUS_IO_TIMEOUT;
    MK_REC(Gpu, MK_STEP_FIRST_JOB, st, Slot, Bits, MK_RD(Gpu, JS_SLOT(Slot) + JS_STATUS), Gpu->LastMmuFault);
}

/* ---- page tables ---- */

static PULONG64 AllocTable(PULONG64 Pa)
{
    PHYSICAL_ADDRESS low, high, skip;
    PVOID p;

    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFFFULL;        /* the GPU sees 40 bits */
    skip.QuadPart = 0;
    /* Uncached, so the GPU's walker sees every write without maintenance. */
    p = MmAllocateContiguousMemorySpecifyCache(PAGE_SIZE, low, high, skip, MmNonCached);
    if (p == NULL)
        return NULL;
    RtlZeroMemory(p, PAGE_SIZE);
    *Pa = (ULONG64)MmGetPhysicalAddress(p).QuadPart;
    return (PULONG64)p;
}

static void FreeTable(PULONG64 T)
{
    if (T != NULL)
        MmFreeContiguousMemorySpecifyCache(T, PAGE_SIZE, MmNonCached);
}

NTSTATUS MkMmuInit(MK_GPU *Gpu)
{
    ULONG64 l1pa;
    SIZE_T bytes = ((SIZE_T)MK_VA_PAGES + 31) / 32 * 4;

    Gpu->L0 = AllocTable(&Gpu->L0Pa);
    Gpu->L1 = AllocTable(&l1pa);
    Gpu->VaBits = (PULONG)ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, 'kmlM');
    if (Gpu->L0 == NULL || Gpu->L1 == NULL || Gpu->VaBits == NULL) {
        MkMmuFree(Gpu);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Gpu->L0[0] = MkmTable(l1pa);
    RtlInitializeBitMap(&Gpu->VaMap, Gpu->VaBits, MK_VA_PAGES);
    RtlClearAllBits(&Gpu->VaMap);
    return STATUS_SUCCESS;
}

void MkMmuFree(MK_GPU *Gpu)
{
    for (ULONG g = 0; g < 4; g++) {
        for (ULONG i = 0; i < 512; i++) {
            FreeTable(Gpu->L3[g][i]);
            Gpu->L3[g][i] = NULL;
        }
        FreeTable(Gpu->L2[g]);
        Gpu->L2[g] = NULL;
    }
    FreeTable(Gpu->L1);
    FreeTable(Gpu->L0);
    Gpu->L1 = Gpu->L0 = NULL;
    if (Gpu->VaBits != NULL)
        ExFreePoolWithTag(Gpu->VaBits, 'kmlM');
    Gpu->VaBits = NULL;
}

/* The L3 table covering Va, created on first use. */
static PULONG64 L3For(MK_GPU *Gpu, ULONG64 Va)
{
    ULONG g = (ULONG)(Va >> 30) & 3, m = (ULONG)(Va >> 21) & 511;
    ULONG64 pa;

    if (Gpu->L2[g] == NULL) {
        Gpu->L2[g] = AllocTable(&pa);
        if (Gpu->L2[g] == NULL)
            return NULL;
        Gpu->L1[g] = MkmTable(pa);
    }
    if (Gpu->L3[g][m] == NULL) {
        Gpu->L3[g][m] = AllocTable(&pa);
        if (Gpu->L3[g][m] == NULL)
            return NULL;
        Gpu->L2[g][m] = MkmTable(pa);
    }
    return Gpu->L3[g][m];
}

BOOLEAN MkMmuReserve(MK_GPU *Gpu, ULONG64 Va, ULONG Pages)
{
    ULONG64 end = Va + ((ULONG64)Pages << PAGE_SHIFT);

    for (ULONG64 at = Va; at < end; at = (at | 0x1FFFFF) + 1)   /* an L3 table maps 2 MB */
        if (L3For(Gpu, at) == NULL)
            return FALSE;
    return TRUE;
}

/* panfrost_mmu.c: lock the region, then flush the page-table caches. The
 * same in both formats (malimmu_calc.h MkmLockRegion). A command that does
 * not end is the GPU hung: nothing more is written to the address space and
 * the owner resets the GPU (MkMmuStuck). */
static void FlushRange(MK_GPU *Gpu, ULONG64 Va, ULONG64 Size)
{
    ULONG64 region;

    if (!Gpu->Ready || Gpu->AsStuck)
        return;
    region = MkmLockRegion(Va, Size);

    MK_WR(Gpu, AS0 + AS_LOCKADDR_LO, (ULONG)region);
    MK_WR(Gpu, AS0 + AS_LOCKADDR_HI, (ULONG)(region >> 32));
    if (!AsCommand(Gpu, AS_COMMAND_LOCK) || !AsCommand(Gpu, AS_COMMAND_FLUSH_PT) || !AsWaitReady(Gpu))
        Gpu->AsStuck = TRUE;
}

BOOLEAN MkVaAlloc(MK_GPU *Gpu, ULONG Pages, BOOLEAN Exec, ULONG64 *Va)
{
    ULONG hint = 0, idx;

    if (Exec && (ULONG64)Pages * PAGE_SIZE > MK_EXEC_WINDOW)
        return FALSE;
    for (ULONG tries = 0; tries < 512; tries++) {
        idx = RtlFindClearBits(&Gpu->VaMap, Pages, hint);
        if (idx == 0xFFFFFFFF)
            return FALSE;
        ULONG64 start = MK_VA_START + ((ULONG64)idx << PAGE_SHIFT);
        ULONG64 last = start + ((ULONG64)Pages << PAGE_SHIFT) - 1;
        if (!Exec || (start / MK_EXEC_WINDOW) == (last / MK_EXEC_WINDOW)) {
            RtlSetBits(&Gpu->VaMap, idx, Pages);
            *Va = start;
            return TRUE;
        }
        hint = (ULONG)(((last & ~(MK_EXEC_WINDOW - 1)) - MK_VA_START) >> PAGE_SHIFT);
    }
    return FALSE;
}

void MkVaFree(MK_GPU *Gpu, ULONG64 Va, ULONG Pages)
{
    RtlClearBits(&Gpu->VaMap, (ULONG)((Va - MK_VA_START) >> PAGE_SHIFT), Pages);
}

NTSTATUS MkMmuMapPages(MK_GPU *Gpu, ULONG64 Va, const PFN_NUMBER *Pfn, ULONG Pages, BOOLEAN NoExec)
{
    for (ULONG i = 0; i < Pages; i++) {
        ULONG64 va = Va + ((ULONG64)i << PAGE_SHIFT);
        PULONG64 l3 = L3For(Gpu, va);
        if (l3 == NULL) {
            /* Undo what was written; the tables themselves stay. */
            for (ULONG j = 0; j < i; j++) {
                ULONG64 v = Va + ((ULONG64)j << PAGE_SHIFT);
                L3For(Gpu, v)[(v >> 12) & 511] = 0;
            }
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        l3[(va >> 12) & 511] = MkPteLeaf((ULONG64)Pfn[i] << PAGE_SHIFT, 0, NoExec);
    }
    MkStoreBarrier();
    FlushRange(Gpu, Va, (ULONG64)Pages << PAGE_SHIFT);
    return STATUS_SUCCESS;
}

/* One entry for every page of a range whose tables exist. */
static void FillPages(MK_GPU *Gpu, ULONG64 Va, ULONG Pages, ULONG64 Entry)
{
    for (ULONG i = 0; i < Pages; i++) {
        ULONG64 va = Va + ((ULONG64)i << PAGE_SHIFT);
        PULONG64 l3 = Gpu->L3[(va >> 30) & 3][(va >> 21) & 511];
        if (l3 != NULL)
            l3[(va >> 12) & 511] = Entry;
    }
    MkStoreBarrier();
    FlushRange(Gpu, Va, (ULONG64)Pages << PAGE_SHIFT);
}

void MkMmuUnmapPages(MK_GPU *Gpu, ULONG64 Va, ULONG Pages)
{
    FillPages(Gpu, Va, Pages, 0);
}

void MkMmuDummyPages(MK_GPU *Gpu, ULONG64 Va, ULONG Pages, PFN_NUMBER Dummy)
{
    FillPages(Gpu, Va, Pages, MkPteLeaf((ULONG64)Dummy << PAGE_SHIFT, 0, TRUE));
}

/* ---- jobs ---- */

void MkJobStart(MK_GPU *Gpu, ULONG Slot, ULONG64 Jc, BOOLEAN ChainFlag)
{
    ULONG cfg = 0 /* AS0 */ | JS_CONFIG_THREAD_PRI(8) |
                JS_CONFIG_START_FLUSH_CLEAN_INVALIDATE | JS_CONFIG_END_FLUSH_CLEAN_INVALIDATE |
                (ChainFlag ? JS_CONFIG_JOB_CHAIN_FLAG : 0);

    MK_WR(Gpu, JS_SLOT(Slot) + JS_HEAD_NEXT_LO, (ULONG)Jc);
    MK_WR(Gpu, JS_SLOT(Slot) + JS_HEAD_NEXT_HI, (ULONG)(Jc >> 32));
    MK_WR(Gpu, JS_SLOT(Slot) + JS_AFFINITY_NEXT_LO, (ULONG)Gpu->F.ShaderPresent);
    MK_WR(Gpu, JS_SLOT(Slot) + JS_AFFINITY_NEXT_HI, (ULONG)(Gpu->F.ShaderPresent >> 32));
    MK_WR(Gpu, JS_SLOT(Slot) + JS_CONFIG_NEXT, cfg);
    MkStoreBarrier();
    MK_WR(Gpu, JS_SLOT(Slot) + JS_COMMAND_NEXT, JS_COMMAND_START);
}

/* What the ISR saw plus what the raw register says now, so a misrouted
 * interrupt only costs latency. The raw bits are acknowledged. */
ULONG MkJobTakeStatus(MK_GPU *Gpu, ULONG Slot)
{
    ULONG mine = (1u << Slot) | (1u << (16 + Slot));
    ULONG bits = (ULONG)InterlockedAnd(&Gpu->JobIrqStatus, ~(LONG)mine) & mine;
    ULONG raw = MK_RD(Gpu, JOB_INT_RAWSTAT) & mine;

    if (raw != 0)
        MK_WR(Gpu, JOB_INT_CLEAR, raw);
    return bits | raw;
}

ULONG MkJobRawStat(MK_GPU *Gpu)
{
    return MK_RD(Gpu, JOB_INT_RAWSTAT);
}

ULONG MkJobSlotStatus(MK_GPU *Gpu, ULONG Slot)
{
    return MK_RD(Gpu, JS_SLOT(Slot) + JS_STATUS);
}

void MkJobHardStop(MK_GPU *Gpu, ULONG Slot)
{
    MK_WR(Gpu, JS_SLOT(Slot) + JS_COMMAND, JS_COMMAND_HARD_STOP);
}

void MkJobSoftStop(MK_GPU *Gpu, ULONG Slot, BOOLEAN ChainFlag)
{
    MK_WR(Gpu, JS_SLOT(Slot) + JS_COMMAND, ChainFlag ? JS_COMMAND_SOFT_STOP_1 : JS_COMMAND_SOFT_STOP_0);
}

ULONG64 MkJobHead(MK_GPU *Gpu, ULONG Slot)
{
    return MK_RD(Gpu, JS_SLOT(Slot) + JS_HEAD_LO) | ((ULONG64)MK_RD(Gpu, JS_SLOT(Slot) + JS_HEAD_HI) << 32);
}

ULONG64 MkJobTail(MK_GPU *Gpu, ULONG Slot)
{
    return MK_RD(Gpu, JS_SLOT(Slot) + JS_TAIL_LO) | ((ULONG64)MK_RD(Gpu, JS_SLOT(Slot) + JS_TAIL_HI) << 32);
}

/* ---- interrupts ---- */

/* One handler for all three lines (job, MMU, GPU): it claims whatever is
 * pending, so a wrong line order in the DSDT costs nothing. */
BOOLEAN MkIsr(MK_GPU *Gpu)
{
    ULONG j, m, g;

    if (!Gpu->Ready)
        return FALSE;
    j = MK_RD(Gpu, JOB_INT_STAT);
    m = MK_RD(Gpu, MMU_INT_STAT);
    g = MK_RD(Gpu, GPU_INT_STAT);
    if ((j | m | g) == 0)
        return FALSE;
    if (j != 0) {
        MK_WR(Gpu, JOB_INT_CLEAR, j);
        InterlockedOr(&Gpu->JobIrqStatus, (LONG)j);
    }
    if (m != 0) {
        Gpu->LastMmuFault = MK_RD(Gpu, AS0 + AS_FAULTSTATUS);
        Gpu->LastFaultAddress = MK_RD(Gpu, AS0 + AS_FAULTADDRESS_LO) |
                                ((ULONG64)MK_RD(Gpu, AS0 + AS_FAULTADDRESS_HI) << 32);
        MK_WR(Gpu, MMU_INT_CLEAR, m);
        InterlockedOr(&Gpu->MmuIrqStatus, (LONG)m);
    }
    if (g != 0) {
        /* panfrost_gpu_irq_handler: what it was, and no more of them until
         * the next bring-up. */
        Gpu->LastGpuFault = MK_RD(Gpu, GPU_FAULT_STATUS);
        Gpu->LastGpuFaultAddress = MK_RD(Gpu, GPU_FAULT_ADDRESS_LO) |
                                   ((ULONG64)MK_RD(Gpu, GPU_FAULT_ADDRESS_HI) << 32);
        MK_WR(Gpu, GPU_INT_MASK, 0);
        MK_WR(Gpu, GPU_INT_CLEAR, g);
        MK_REC(Gpu, MK_STEP_GPU_FAULT, STATUS_UNSUCCESSFUL, Gpu->LastGpuFault, (ULONG)Gpu->LastGpuFaultAddress,
               (ULONG)(Gpu->LastGpuFaultAddress >> 32), g);
    }
    Gpu->Irqs++;
    return TRUE;
}
