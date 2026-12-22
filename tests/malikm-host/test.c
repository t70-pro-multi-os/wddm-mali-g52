// SPDX-License-Identifier: GPL-2.0
/*
 * malikm on the host: drivers/malikm/gpu.c and uapi.c built against a mock
 * WDK (mock/), driving a simulated G52 (sim.c) that walks the driver's own
 * page tables and runs WRITE_VALUE jobs. Run under ASan/UBSan, so a buffer
 * freed while a job still uses it, a leak at file cleanup or a wrong PTE
 * shows up here rather than as a bugcheck on the board.
 */
#include <stdio.h>
#include <unistd.h>
#include "mock/ntddk.h"
#include "../../drivers/malikm/malikm.h"
#include "sim.h"

static DEVICE_CONTEXT dev;
static FILE_CONTEXT file;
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

/* As the shim marshals: the struct, then its arrays, offsets in the struct. */
static int drm(ULONG nr, void *arg, size_t size, const void *extra, size_t elen)
{
    unsigned char *buf = calloc(1, size + elen + 8);
    memcpy(buf, arg, size);
    if (elen)
        memcpy(buf + size, extra, elen);
    int r = MkDrmIoctl(&dev, &file, nr, buf, size + elen);
    memcpy(arg, buf, size);
    free(buf);
    return r;
}

static int create_bo(ULONG size, ULONG flags, mk_u32 *h, mk_u64 *va)
{
    MK_CREATE_BO c = {size, flags, 0, 0, 0};
    int r = drm(MALIKM_NR_PANFROST_CREATE_BO, &c, sizeof(c), NULL, 0);
    *h = c.handle;
    *va = c.offset;
    return r;
}

static volatile ULONG *map_bo(mk_u32 h, mk_u64 size)
{
    MK_MMAP_BO m = {h, 0, 0};
    if (drm(MALIKM_NR_PANFROST_MMAP_BO, &m, sizeof(m), NULL, 0))
        return NULL;
    MALIKM_MAP map = {m.offset, size, 0};
    if (MkMap(&dev, &file, &map))
        return NULL;
    return (volatile ULONG *)(uintptr_t)map.Address;
}

static void write_job(volatile ULONG *job, mk_u64 target, ULONG value)
{
    memset((void *)job, 0, 64);
    job[4] = 1u | (2u << 1) | (1u << 16);
    job[8] = (ULONG)target;
    job[9] = (ULONG)(target >> 32);
    job[10] = 6;
    job[12] = value;
}

static int submit(mk_u64 jc, const mk_u32 *bos, ULONG nbos, mk_u32 out, ULONG reqs)
{
    MK_SUBMIT s = {0};
    s.jc = jc;
    s.bo_handles = sizeof(s);
    s.bo_handle_count = nbos;
    s.out_sync = out;
    s.requirements = reqs;
    return drm(MALIKM_NR_PANFROST_SUBMIT, &s, sizeof(s), bos, nbos * 4);
}

static int sync_wait(mk_u32 h, mk_s64 timeout_ns, ULONG flags)
{
    MK_SYNCOBJ_WAIT w = {0};
    w.handles = sizeof(w);
    w.count_handles = 1;
    w.flags = flags;
    w.timeout_nsec = timeout_ns;
    return drm(MALIKM_NR_SYNCOBJ_WAIT, &w, sizeof(w), &h, 4);
}

static mk_u32 sync_create(ULONG flags)
{
    MK_SYNCOBJ_CREATE c = {0, flags};
    drm(MALIKM_NR_SYNCOBJ_CREATE, &c, sizeof(c), NULL, 0);
    return c.handle;
}

static int gem_close(mk_u32 h)
{
    MK_GEM_CLOSE c = {h, 0};
    return drm(MALIKM_NR_GEM_CLOSE, &c, sizeof(c), NULL, 0);
}

static mk_u64 param(ULONG p, int *r)
{
    MK_GET_PARAM g = {p, 0, 0};
    *r = drm(MALIKM_NR_PANFROST_GET_PARAM, &g, sizeof(g), NULL, 0);
    return g.value;
}

#define SEC 1000000000LL

/* Once the job is held on the GPU (sim_hold), and so the worker is done
 * with the job before it, hold the device lock, let the job end, and come
 * back once the worker waits for the lock to complete it. The job's fence
 * (Seq) must not be seen yet: the closed BOs it was the last to use are
 * freed under the lock before its end is published. With Rehold, the next
 * job is held too before the lock is let go. */
static void end_held_job(ULONG64 Seq, int Rehold, const char *What)
{
    LARGE_INTEGER guard;

    guard.QuadPart = -10LL * 10000000;          /* 10 s: only if the worker is lost */
    CHECK(sim_wait_held(10), "%s: never held on the GPU", What);
    ExAcquireFastMutex(&dev.Lock);
    KeClearEvent(&MockLockWaited);
    __atomic_store_n(&MockLockWatch, &dev.Lock, __ATOMIC_SEQ_CST);
    sim_release();
    CHECK(KeWaitForSingleObject(&MockLockWaited, Executive, KernelMode, FALSE, &guard) == STATUS_SUCCESS,
          "%s: the worker never came to the device lock", What);
    CHECK((ULONG64)__atomic_load_n(&dev.CompletedSeq, __ATOMIC_SEQ_CST) < Seq,
          "%s: its fence was seen before its closed BOs were freed", What);
    __atomic_store_n(&MockLockWatch, NULL, __ATOMIC_SEQ_CST);
    if (Rehold)
        sim_hold();
    ExReleaseFastMutex(&dev.Lock);
}
#ifndef SIM_GPU_ID
#define SIM_GPU_ID 0x74021000u
#endif

/* The record hook (MK_GPU.Rec): the steps in order. */
static struct { ULONG step; NTSTATUS st; ULONG v[4]; } rec[64];
static unsigned nrec;
static void rec_hook(void *owner, ULONG step, NTSTATUS st, ULONG a, ULONG b, ULONG c, ULONG d)
{
    (void)owner;
    if (nrec < 64) {
        rec[nrec].step = step;
        rec[nrec].st = st;
        rec[nrec].v[0] = a, rec[nrec].v[1] = b, rec[nrec].v[2] = c, rec[nrec].v[3] = d;
    }
    nrec++;
}

/* AS0 as the format of this build has it (malimmu_calc.h; panfrost's
 * mmu_cfg_init_mali_lpae and mmu_cfg_init_aarch64_4k, written out). */
static void check_as0(void)
{
    ULONG64 tt = ((ULONG64)sim_regs[(AS0 + AS_TRANSTAB_HI) / 4] << 32) | sim_regs[(AS0 + AS_TRANSTAB_LO) / 4];
    ULONG64 ma = ((ULONG64)sim_regs[(AS0 + AS_MEMATTR_HI) / 4] << 32) | sim_regs[(AS0 + AS_MEMATTR_LO) / 4];
    ULONG64 tc = ((ULONG64)sim_regs[(AS0 + AS_TRANSCFG_HI) / 4] << 32) | sim_regs[(AS0 + AS_TRANSCFG_LO) / 4];
#ifdef MALI_SOC_MT6789
    CHECK((tt & 0xFFF) == 0 && tt == dev.Gpu.L0Pa, "transtab 0x%llx", (unsigned long long)tt);
    CHECK(ma == 0x4C4C4C4C8C4C8F4CULL, "memattr 0x%llx", (unsigned long long)ma);
    CHECK(tc == 0x420001C6ULL, "transcfg 0x%llx", (unsigned long long)tc);
#else
    CHECK(tt == (dev.Gpu.L0Pa | 7), "transtab 0x%llx", (unsigned long long)tt);
    CHECK(ma == 0x00888D88ULL, "memattr 0x%llx", (unsigned long long)ma);
    CHECK(tc == 0, "transcfg 0x%llx", (unsigned long long)tc);
#endif
}

/* The cycle counter and the timestamp (maligpu.c), as maliwddm uses them
 * around a chain that asks for them and for a timestamp read. */
static void cycle_counter(void)
{
    MK_GPU *g = &dev.Gpu;
    unsigned starts = sim.cycle_starts, stops = sim.cycle_stops;
    ULONG64 t0, t1;

    CHECK(g->CycleRefs == 0 && !sim_cycle_on && !MkCycleActive(g, 20), "counter off at first");
    sim_ts = 1000;
    t0 = MkTimestamp(g);
    t1 = MkTimestamp(g);
    CHECK(t0 == 1000 && t1 == 1000, "a stopped timestamp stands: %llu %llu", (unsigned long long)t0,
          (unsigned long long)t1);
    MkCycleGet(g);
    CHECK(sim_cycle_on && sim.cycle_starts == starts + 1 && MkCycleActive(g, 100), "the first user starts it");
    MkCycleGet(g);
    CHECK(sim.cycle_starts == starts + 1 && g->CycleRefs == 2, "a second user starts nothing");
    t0 = MkTimestamp(g);
    t1 = MkTimestamp(g);
    CHECK(t1 > t0, "a running timestamp moves: %llu %llu", (unsigned long long)t0, (unsigned long long)t1);
    MkCyclePut(g);
    CHECK(sim_cycle_on && sim.cycle_stops == stops, "one user left: still running");

    /* A reset stops it; MkGpuBringup starts it again for its user. */
    CHECK(MkGpuBringup(g) && sim_cycle_on && sim.cycle_starts == starts + 2, "started again after a reset: %u",
          sim.cycle_starts - starts);
    /* Stopped without the driver knowing: the next user starts it. */
    sim_cycle_on = 0;
    MkCycleGet(g);
    CHECK(sim_cycle_on && sim.cycle_starts == starts + 3, "a user finding it stopped starts it");
    MkCyclePut(g);
    MkCyclePut(g);
    CHECK(!sim_cycle_on && sim.cycle_stops == stops + 1 && g->CycleRefs == 0, "the last user stops it");
    MkCyclePut(g);
    CHECK(sim.cycle_stops == stops + 1 && g->CycleRefs == 0, "a put too many writes nothing");
    CHECK(MkGpuBringup(g) && !sim_cycle_on && sim.cycle_starts == starts + 3, "no users: not started after a reset");
    /* The ISR masks IRQs and leaves the GPU not ready; only the later
     * PASSIVE recovery is allowed to publish readiness and run work. */
    MkGpuStop(g);
    CHECK(!g->Ready, "fault IRQ masks the GPU before deferred recovery");
#ifdef MALI_SOC_MT6789
    g->Powered = FALSE;
    CHECK(!MkGpuBringup(g) && !g->Ready, "powered-off recovery stays unavailable");
    g->Powered = TRUE;
#endif
    CHECK(MkGpuBringup(g) && g->Ready, "PASSIVE recovery restores readiness");

    /* A carry between the reads (each read moves the simulated counter by
     * one): HI 1, LO 0xFFFFFFFF, HI 2, so LO and HI again, 0x2_00000001;
     * LO then HI once would have given 0x2_FFFFFFFF. Then HI 2, LO 0,
     * HI 3: 0x3_00000002, not 0x2_00000000. */
    MkCycleGet(g);
    sim_ts = 0x1FFFFFFFDull;
    t0 = MkTimestamp(g);
    CHECK(t0 == 0x200000001ull, "a carry between LO and HI: 0x%llx", (unsigned long long)t0);
    sim_ts = 0x2FFFFFFFEull;
    t0 = MkTimestamp(g);
    CHECK(t0 == 0x300000002ull, "a carry between HI and LO: 0x%llx", (unsigned long long)t0);
    MkCyclePut(g);
    CHECK(!sim_cycle_on && g->CycleRefs == 0, "off at last");

    /* Not ready (the GPU going down): counted, no register written, and
     * started by the bringup that makes it ready again. */
    g->Ready = FALSE;
    MkCycleGet(g);
    CHECK(!sim_cycle_on && g->CycleRefs == 1 && sim.cycle_starts == starts + 4, "counted while not ready");
    g->Ready = TRUE;
    CHECK(MkGpuBringup(g) && sim_cycle_on && sim.cycle_starts == starts + 5, "started by the bringup");
    MkCyclePut(g);
    CHECK(!sim_cycle_on && g->CycleRefs == 0, "off again");
}

/* The configuration registers after a bring-up, with sim_cfg's values left
 * in them by the reset: the stock kbase on the G57 (kbase_set_sc_quirks,
 * kbase_set_mmu_quirks, kbase_set_gpu_quirks, kbase_pm_cache_snoop_enable's
 * coherency mode), panfrost_gpu_init_quirks on the G52. */
static void check_config(const char *When)
{
    const ULONG jm = sim_regs[GPU_JM_CONFIG / 4], sc = sim_regs[GPU_SHADER_CONFIG / 4];
    const ULONG tiler = sim_regs[GPU_TILER_CONFIG / 4], mmu = sim_regs[GPU_L2_MMU_CONFIG / 4];
    const ULONG snoop = sim_regs[GPU_COHERENCY_ENABLE / 4];

#ifdef MALI_SOC_MT6789
    CHECK(jm == 0x000F0010 && sc == 0x20000400 && tiler == 0x7 && mmu == 0xFFFC007F && snoop == 31,
#else
    CHECK(jm == 0x000F0000 && sc == 0x400 && tiler == 0x7 && mmu == 0xFFFFFFFF && snoop == 0,
#endif
          "%s: JM 0x%x SHADER 0x%x TILER 0x%x L2_MMU 0x%x COHERENCY %u", When, jm, sc, tiler, mmu, snoop);
}

/* What the driver does when the GPU does not do its part: a reset that
 * takes its time or never ends, an address-space command that never ends,
 * a GPU fault, no memory for a page table. With the worker idle. */
static void gpu_trouble(void)
{
    MK_GPU *g = &dev.Gpu;
    ULONG64 va, leaf = 0;
    PFN_NUMBER *pfn = calloc(1024, sizeof(*pfn));
    void *page = aligned_alloc(PAGE_SIZE, PAGE_SIZE), *dummy = aligned_alloc(PAGE_SIZE, PAGE_SIZE);
    unsigned cmds, flushes, hard = sim.hard_resets;

    CHECK(MkGpuBringup(g), "bringup");
    check_config("after a recovery");

#ifdef MALI_SOC_MT6789
    /* kbase waits 500 ms for a reset: 20 ms is a soft reset that works. */
    sim_reset_ms[0] = 20;
    CHECK(MkGpuBringup(g) && g->Ready && sim.hard_resets == hard, "a soft reset of 20 ms: %u hard", sim.hard_resets - hard);
    sim_reset_ms[0] = -1;
    CHECK(MkGpuBringup(g) && g->Ready && sim.hard_resets == ++hard, "the hard reset works where the soft does not");
#endif
    sim_reset_ms[0] = sim_reset_ms[1] = -1;
    CHECK(!MkGpuBringup(g) && !g->Ready && sim.hard_resets == ++hard, "a reset that never ends: ready %d", g->Ready);
    CHECK(sim_regs[GPU_INT_MASK / 4] == 0 && sim_regs[JOB_INT_MASK / 4] == 0 && sim_regs[MMU_INT_MASK / 4] == 0,
          "an interrupt open on a GPU that is not back");
    sim_reset_ms[0] = sim_reset_ms[1] = 0;
    CHECK(MkGpuBringup(g) && g->Ready, "and back");

    /* A map that crosses into three L3 tables (2 MB each). MkMmuReserve
     * makes them, or says it cannot; after it a map needs no memory. */
    for (ULONG i = 0; i < 1024; i++)
        pfn[i] = (uintptr_t)page >> PAGE_SHIFT;
    CHECK(MkVaAlloc(g, 0x40000, FALSE, &va), "1 GB of addresses");
    MkVaFree(g, va, 0x40000);
    va = ((va + 0x3FFFFFFF) & ~0x3FFFFFFFull) - 0x1000;     /* no table yet from here */
    mock_no_contiguous = 1;
    CHECK(!MkMmuReserve(g, va, 1024), "reserved without memory");
    mock_no_contiguous = 0;
    CHECK(MkMmuReserve(g, va, 1024), "reserve");
    mock_no_contiguous = 1;
    CHECK(MkMmuMapPages(g, va, pfn, 1024, TRUE) == STATUS_SUCCESS, "a map after its reserve");
    mock_no_contiguous = 0;
    CHECK(sim_translate(va, 1, NULL) == page && sim_translate(va + 1023 * 0x1000ull, 1, NULL) == page, "mapped");

    /* What VidMm unmaps reads and writes its dummy page, never executes it. */
    MkMmuDummyPages(g, va, 1024, (uintptr_t)dummy >> PAGE_SHIFT);
    CHECK(sim_translate(va, 1, &leaf) == dummy && (leaf & MK_PTE_XN) &&
          sim_translate(va + 1023 * 0x1000ull, 1, NULL) == dummy, "dummy page: leaf 0x%llx", (unsigned long long)leaf);
    MkMmuUnmapPages(g, va, 1024);
    CHECK(sim_translate(va, 0, NULL) == NULL, "unmapped");

    /* An AS0 command that never ends (panfrost_mmu.c wait_ready): nothing
     * is written over it, the flag asks for a reset, which clears it. */
    sim_as_stuck = 1;
    cmds = sim.as_commands;
    flushes = sim.flushes;
    CHECK(!MkMmuStuck(g), "stuck before anything");
    MkMmuUnmapPages(g, va, 1);
    CHECK(MkMmuStuck(g) && sim.as_commands == cmds + 1 && sim.flushes == flushes, "%u commands, %u flushes",
          sim.as_commands - cmds, sim.flushes - flushes);
    MkMmuUnmapPages(g, va, 1);
    CHECK(sim.as_commands == cmds + 1, "a command over a stuck one");
    CHECK(!MkGpuBringup(g) && !g->Ready && !MkMmuStuck(g), "ready with AS0 stuck");
    sim_as_stuck = 0;
    CHECK(MkGpuBringup(g) && !MkMmuStuck(g), "unstuck by a reset");
    MkMmuUnmapPages(g, va, 1);
    CHECK(sim.flushes == flushes + 1 && !MkMmuStuck(g), "flushing again");

    /* A GPU fault (panfrost_gpu_irq_handler): recorded, and masked until the
     * next bring-up. */
    nrec = 0;
    sim_gpu_fault(0x88, 0x1234567890ull);
    CHECK(MkIsr(g), "the fault is ours");
    CHECK(nrec == 1 && rec[0].step == MK_STEP_GPU_FAULT && rec[0].v[0] == 0x88 && rec[0].v[1] == 0x34567890 &&
          rec[0].v[2] == 0x12 && rec[0].v[3] == GPU_IRQ_FAULT, "fault record: %u, step 0x%x", nrec, rec[0].step);
    CHECK(g->LastGpuFault == 0x88 && g->LastGpuFaultAddress == 0x1234567890ull, "fault kept");
    sim_gpu_fault(0x88, 0);
    CHECK(!MkIsr(g) && nrec == 1, "a masked fault");
    CHECK(MkGpuBringup(g) && !MkIsr(g) && sim_regs[GPU_INT_MASK / 4] == (GPU_IRQ_FAULT | GPU_IRQ_MULTIPLE_FAULT),
          "open again");
    free(pfn);
    free(page);
    free(dummy);
}

/* Run the complete host suite for one SoC GPU or the MT6789 compile-time
 * fixture. */
static void suite(const MK_SOC *soc)
{
    int r;
    ULONG present = soc == NULL || soc->Id != MK_SOC_RK3566 ? 0x7 : 0x1, shaders = SIM_CORES(present);
    int maps0, reads0;
    unsigned steps;

    printf("== %ls (%ls)\n", soc ? soc->Name : L"MT6789", soc ? soc->Hid : L"HANA678E");
    memset(&dev, 0, sizeof(dev));
    memset(&file, 0, sizeof(file));
    if (soc)
        sim_reset_soc(soc->Id);
    else
        sim_reset();
    mock_log_reset();
    dev.Gpu.Soc = soc;
    dev.Gpu.Regs = sim_regs;
    dev.Gpu.RegsLength = sizeof(sim_regs);
    sim_ready = &dev.Gpu.Ready;
    ExInitializeFastMutex(&dev.Lock);
    KeInitializeSpinLock(&dev.QueueLock);
    InitializeListHead(&dev.Queue);
    InitializeListHead(&dev.Zombies);
    KeInitializeEvent(&dev.QueueEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&dev.JobIrqEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&dev.ProgressEvent, NotificationEvent, FALSE);
    InitializeListHead(&file.Mappings);
    nrec = 0;
    memset(rec, 0, sizeof(rec));
    dev.Gpu.Rec = rec_hook;
    CHECK(MkMmuInit(&dev.Gpu) == STATUS_SUCCESS, "MmuInit");
    maps0 = mock_maps;
    reads0 = mock_reads;
#ifdef MALI_SOC_MT6789
    /* Not powered: no GPU register is read. */
    sim_regs[GPU_ID / 4] = 0xDEADBEEF;
    CHECK(MkGpuInit(&dev.Gpu) == STATUS_DEVICE_NOT_READY && !dev.Gpu.Ready, "GpuInit unpowered");
    CHECK(nrec == 1 && rec[0].step == MK_STEP_GPU_ID && rec[0].st == STATUS_DEVICE_NOT_READY, "unpowered record");
    CHECK(!MkGpuBringup(&dev.Gpu) && sim.resets == 0, "Bringup unpowered");
    sim_regs[GPU_ID / 4] = SIM_GPU_ID;
    nrec = 0;
    dev.Gpu.Powered = TRUE;
#endif
    CHECK(MkGpuInit(&dev.Gpu) == STATUS_SUCCESS, "GpuInit");
#ifdef MALI_SOC_MT6789
    CHECK(mock_maps == maps0 && mock_reads == reads0, "MT6789 init did not map a PMU");
#else
    /* Power-up looked at this SoC's PMU and nothing else: one page, read
     * at its PD_GPU status and bus idle registers (malisoc.c's row; for
     * the RK3576 the page and the two reads it always made). */
    CHECK(mock_maps == maps0 + 1 && mock_map_pa[maps0] == soc->PmuPa, "maps %d, first 0x%llx",
          mock_maps - maps0, (unsigned long long)mock_map_pa[maps0]);
    if (soc->Id == MK_SOC_RK3576)
        CHECK(mock_reads == reads0 + 2 && mock_read_pa[reads0] == 0x27380230ull &&
              mock_read_pa[reads0 + 1] == 0x27380120ull, "RK3576 PMU reads %d", mock_reads - reads0);
    else
        CHECK(mock_reads == reads0 + 3 && mock_read_pa[reads0] == 0xFDD90098ull &&
              mock_read_pa[reads0 + 1] == 0xFDD90060ull && mock_read_pa[reads0 + 2] == 0xFDD90068ull,
              "RK3566 PMU reads %d", mock_reads - reads0);
#endif
    CHECK(dev.Gpu.Ready, "not ready");
    check_as0();
    check_config("after the start");
    {
        static const ULONG want[] = {
            MK_STEP_GPU_ID | MK_STEP_BEGIN, MK_STEP_GPU_ID, MK_STEP_GPU_RESET, MK_STEP_GPU_PRESENT,
            MK_STEP_GPU_FEATURES,
#ifdef MALI_SOC_MT6789
            MK_STEP_GPU_CONFIG,
#endif
            MK_STEP_GPU_CORES, MK_STEP_GPU_AS, MK_STEP_GPU_READY,
        };
        int same;

        steps = sizeof(want) / sizeof(want[0]);
        same = nrec == steps;
        for (unsigned i = 0; same && i < nrec; i++)
            same = rec[i].step == want[i] && rec[i].st == STATUS_SUCCESS;
        CHECK(same, "start record: %u steps", nrec);
        CHECK(rec[1].v[0] == SIM_GPU_ID && rec[2].v[0] == 1 && rec[3].v[0] == present && rec[steps - 3].v[3] == 0,
              "record values");
#ifdef MALI_SOC_MT6789
        CHECK(rec[5].v[0] == 0x400 && rec[5].v[1] == 0x7 && rec[5].v[2] == 0xFFFFFFFF && rec[5].v[3] == 0x10,
              "the configuration as the reset left it");
#endif
        CHECK(rec[steps - 3].v[1] == shaders, "cores on 0x%x", rec[steps - 3].v[1]);
    }
    CHECK(MkWorkerStart(&dev) == STATUS_SUCCESS, "WorkerStart");
    CHECK(sim.as_updates == 1, "AS0 programmed %u times", sim.as_updates);

    /* GET_PARAM, as Linux reports this G52. */
#ifndef SIM_PROD
#define SIM_PROD 0x7402
#define SIM_REV 0x1000
#endif
    CHECK(param(0, &r) == SIM_PROD && r == 0, "prod id");
    CHECK(param(1, &r) == SIM_REV, "revision");
    CHECK(param(2, &r) == shaders, "shader present");
#ifndef SIM_MMU_FEATURES
#define SIM_MMU_FEATURES 0x2823u
#endif
    CHECK(param(12, &r) == SIM_MMU_FEATURES, "mmu features");
    CHECK(param(38, &r) == 1, "core groups");
    param(41, &r);
    CHECK(r == -MK_EINVAL, "timestamp is past 1.1: %d", r);

    /* One BO, one WRITE_VALUE job on each slot. */
    mk_u32 bo, s = sync_create(0);
    mk_u64 va;
    CHECK(create_bo(4096, 0, &bo, &va) == 0, "create_bo");
    CHECK(va >= MK_VA_START && va < MK_VA_END, "va 0x%llx", (unsigned long long)va);
    volatile ULONG *cpu = map_bo(bo, 4096);
    CHECK(cpu != NULL, "map");
    for (ULONG reqs = 0; reqs < 2; reqs++) {
        write_job(cpu, va + 0x100, 0xC0FFEE00 | reqs);
        CHECK(submit(va, &bo, 1, s, reqs) == 0, "submit");
        CHECK(sync_wait(s, SEC, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0, "wait");
        CHECK(cpu[0x40] == (0xC0FFEE00 | reqs), "value 0x%x", cpu[0x40]);
        CHECK(cpu[0] == 1, "exception status %u", cpu[0]);
    }
    CHECK(sim.jobs[0] == 1 && sim.jobs[1] == 1, "slots %u %u (FS must go to 0)", sim.jobs[0], sim.jobs[1]);
    CHECK(nrec == steps + 1 && rec[steps].step == MK_STEP_FIRST_JOB && rec[steps].st == STATUS_SUCCESS &&
          rec[steps].v[0] == 1 && rec[steps].v[1] == 2, "first job record: %u entries", nrec);

    MK_WAIT_BO wb = {bo, 0, 0};
    CHECK(drm(MALIKM_NR_PANFROST_WAIT_BO, &wb, sizeof(wb), NULL, 0) == 0, "WAIT_BO idle");

    /* 1000 jobs back to back. */
    int bad = 0;
    for (ULONG i = 0; i < 1000; i++) {
        write_job(cpu, va + 0x100, i);
        if (submit(va, &bo, 1, s, 0) || sync_wait(s, SEC, 1) || cpu[0x40] != i)
            bad++;
    }
    CHECK(bad == 0, "%d of 1000 jobs wrong", bad);
    cycle_counter();

    /* Executable BOs stay inside one 16 MB window; NOEXEC ones get XN. */
    for (int i = 0; i < 24; i++) {
        mk_u32 h;
        mk_u64 v;
        CHECK(create_bo(3 << 20, 0, &h, &v) == 0, "exec bo %d", i);
        CHECK((v >> 24) == ((v + (3 << 20) - 1) >> 24), "exec bo at 0x%llx crosses 16 MB",
              (unsigned long long)v);
        ULONG64 leaf = 0;
        CHECK(sim_translate(v, 0, &leaf) && !(leaf & MK_PTE_XN), "exec leaf 0x%llx", (unsigned long long)leaf);
        CHECK((leaf & ~MKM_PA_MASK) == (MK_PT_FORMAT == MKM_AARCH64_4K ? 0xF47ULL : 0x2C5ULL), "leaf bits 0x%llx",
              (unsigned long long)leaf);
    }
    {
        mk_u32 h;
        mk_u64 v;
        ULONG64 leaf = 0;
        CHECK(create_bo(8192, PANFROST_BO_NOEXEC, &h, &v) == 0, "noexec");
        CHECK(sim_translate(v + 4096, 1, &leaf) && (leaf & MK_PTE_XN), "noexec leaf 0x%llx",
              (unsigned long long)leaf);
    }

    /* Heap BOs: must be NOEXEC, rounded to 2 MB, not mappable. */
    {
        mk_u32 h;
        mk_u64 v;
        CHECK(create_bo(5000, PANFROST_BO_HEAP, &h, &v) == -MK_EINVAL, "heap without noexec");
        CHECK(create_bo(5000, PANFROST_BO_HEAP | PANFROST_BO_NOEXEC, &h, &v) == 0, "heap");
        CHECK(sim_translate(v + 0x1FF000, 1, NULL) != NULL, "heap rounded to 2 MB");
        MK_MMAP_BO m = {h, 0, 0};
        CHECK(drm(MALIKM_NR_PANFROST_MMAP_BO, &m, sizeof(m), NULL, 0) == -MK_EINVAL, "heap mmap");
    }

    /* A BO closed while a queued job still uses it lives until the job ran,
     * and is gone before the job's fence is seen. The job ahead of it is
     * held on the GPU, so the second is still queued at the close. */
    {
        mk_u32 x, sh = sync_create(0), sx = sync_create(0);
        mk_u64 vx;
        CHECK(create_bo(4096, 0, &x, &vx) == 0, "zombie bo");
        volatile ULONG *cx = map_bo(x, 4096);
        write_job(cx, vx + 0x100, 0x5A5A5A5A);
        write_job(cpu, va + 0x100, 1);
        sim_hold();
        CHECK(submit(va, &bo, 1, sh, 0) == 0, "held job");
        ULONG64 held = (ULONG64)dev.SubmittedSeq;
        CHECK(submit(vx, &x, 1, sx, 0) == 0, "zombie job");
        ULONG64 zombie = (ULONG64)dev.SubmittedSeq;
        CHECK(MkUnmap(&dev, &file, (PVOID)cx) == 0, "unmap");
        CHECK(gem_close(x) == 0, "close while queued");
        CHECK(!IsListEmpty(&dev.Zombies), "BO freed while a queued job uses it");
        end_held_job(held, 1, "the job ahead");
        CHECK(sync_wait(sh, 2 * SEC, 1) == 0, "held job wait");
        CHECK(!IsListEmpty(&dev.Zombies), "BO freed when the job ahead of its own ended");
        end_held_job(zombie, 0, "the zombie job");
        CHECK(sync_wait(sx, 2 * SEC, 1) == 0, "zombie job wait");
        CHECK(IsListEmpty(&dev.Zombies), "zombie never reaped");
    }

    /* A job that faults: the driver times out, resets, and carries on. */
    {
        mk_u32 sf = sync_create(0);
        write_job(cpu, 0xF0000000ull, 7);       /* nothing mapped there */
        CHECK(submit(va, &bo, 1, sf, 0) == 0, "faulting submit");
        CHECK(sync_wait(sf, 5 * SEC, 1) == 0, "faulting job completes");
        CHECK(dev.JobsTimedOut == 1 && dev.Gpu.Resets == 1, "timed out %u resets %u",
              dev.JobsTimedOut, dev.Gpu.Resets);
        CHECK(sim.faults >= 1, "no MMU fault seen");
        write_job(cpu, va + 0x100, 0xAB);
        CHECK(submit(va, &bo, 1, sf, 0) == 0 && sync_wait(sf, SEC, 1) == 0 && cpu[0x40] == 0xAB,
              "job after reset: 0x%x", cpu[0x40]);
    }

    /* Syncobj semantics, as drm_syncobj.c. */
    {
        mk_u32 a = sync_create(0), b = sync_create(DRM_SYNCOBJ_CREATE_SIGNALED);
        CHECK(sync_wait(a, 0, 1) == -MK_EINVAL, "no fence, no WAIT_FOR_SUBMIT");
        CHECK(sync_wait(a, 0, 1 | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) == -MK_ETIME, "wait for submit, poll");
        CHECK(sync_wait(b, 0, 1) == 0, "created signalled");
        MK_SYNCOBJ_ARRAY arr = {sizeof(arr), 1, 0};
        CHECK(drm(MALIKM_NR_SYNCOBJ_SIGNAL, &arr, sizeof(arr), &a, 4) == 0 && sync_wait(a, 0, 1) == 0, "signal");
        CHECK(drm(MALIKM_NR_SYNCOBJ_RESET, &arr, sizeof(arr), &a, 4) == 0 && sync_wait(a, 0, 1) == -MK_EINVAL, "reset");
        MALIKM_SYNCOBJ_SEQ q = {a, 0, 0};
        CHECK(drm(MALIKM_NR_SYNCOBJ_EXPORT_SEQ, &q, sizeof(q), NULL, 0) == -MK_EINVAL, "export without fence");
        q.Seq = MALIKM_SEQ_LATEST;
        CHECK(drm(MALIKM_NR_SYNCOBJ_IMPORT_SEQ, &q, sizeof(q), NULL, 0) == 0, "import latest");
        CHECK(drm(MALIKM_NR_SYNCOBJ_EXPORT_SEQ, &q, sizeof(q), NULL, 0) == 0 &&
              q.Seq == (ULONG64)dev.SubmittedSeq, "export %llu", (unsigned long long)q.Seq);
        CHECK(sync_wait(a, SEC, 1) == 0, "imported fence signalled");
    }

    /* Bad input. */
    {
        mk_u32 none = 999;
        CHECK(submit(va, &none, 1, 0, 0) == -MK_ENOENT, "unknown BO");
        CHECK(submit(0, &bo, 1, 0, 0) == -MK_EINVAL, "jc 0");
        CHECK(gem_close(999) == -MK_EINVAL, "close unknown");
        MK_SUBMIT sb = {0};
        sb.jc = va;
        sb.bo_handle_count = 4;
        sb.bo_handles = sizeof(sb);            /* but no array sent */
        CHECK(drm(MALIKM_NR_PANFROST_SUBMIT, &sb, sizeof(sb), NULL, 0) == -MK_EFAULT, "array outside the buffer");
        CHECK(drm(0x77, &sb, sizeof(sb), NULL, 0) == -MK_ENOSYS, "unknown ioctl");
    }

    /* Soft-stop and resume, with maligpu's job helpers and nothing else on
     * the slots (the worker is idle and touches them only for its own jobs): a long fragment job is stopped
     * part way, another chain runs, the first resumes from JS_TAIL and
     * finishes, and every tile ran exactly once. maliwddm's scheduler
     * (command.c) is not built here; this is the hardware side it uses. */
    {
        const ULONG tiles = 100;
        volatile ULONG *count = cpu + 0x400 / 4;
        ULONG bits, ignored0 = sim.stops_ignored, soft0 = sim.soft_stops, hard0 = sim.hard_stops;

        memset((void *)cpu, 0, 4096);
        cpu[4] = 1u | (9u << 1) | (1u << 16);  /* fragment, as the simulator has it */
        cpu[8] = (ULONG)(va + 0x400);
        cpu[9] = (ULONG)((va + 0x400) >> 32);
        cpu[10] = tiles;
        write_job(cpu + 0x200 / 4, va + 0x300, 0x600DF00D);
        (void)MkJobTakeStatus(&dev.Gpu, 0);

        sim_tile_budget = 10;
        MkJobStart(&dev.Gpu, 0, va, FALSE);
        CHECK(MkJobSlotStatus(&dev.Gpu, 0) == JS_STATUS_ACTIVE, "long job not active: 0x%x",
              MkJobSlotStatus(&dev.Gpu, 0));
        CHECK(MkJobTakeStatus(&dev.Gpu, 0) == 0, "long job finished early");
        MkJobSoftStop(&dev.Gpu, 0, TRUE);      /* the other chain flag: no effect */
        CHECK(sim.stops_ignored == ignored0 + 1 && MkJobSlotStatus(&dev.Gpu, 0) == JS_STATUS_ACTIVE,
              "stop for the other chain flag acted (ignored %u)", sim.stops_ignored - ignored0);
        sim_run(0, 15);
        MkJobSoftStop(&dev.Gpu, 0, FALSE);
        bits = MkJobTakeStatus(&dev.Gpu, 0);
        CHECK(bits == (1u << 16), "soft-stop: job irq bits 0x%x, want the error bit", bits);
        CHECK(MkJobSlotStatus(&dev.Gpu, 0) == JS_STATUS_STOPPED, "status 0x%x after soft-stop",
              MkJobSlotStatus(&dev.Gpu, 0));
        ULONG64 tail = MkJobTail(&dev.Gpu, 0);
        CHECK(tail == va && MkJobHead(&dev.Gpu, 0) == tail, "tail 0x%llx head 0x%llx",
              (unsigned long long)tail, (unsigned long long)MkJobHead(&dev.Gpu, 0));
        CHECK(cpu[0] == JS_STATUS_STOPPED && cpu[1] == 25, "header status %u first incomplete %u",
              cpu[0], cpu[1]);
        int ran = 0;
        for (ULONG t = 0; t < tiles; t++)
            ran += count[t];
        CHECK(ran == 25 && count[24] == 1 && count[25] == 0, "%d tiles ran before the stop", ran);

        /* The waiting chain, with the other chain flag. */
        MkJobStart(&dev.Gpu, 0, va + 0x200, TRUE);
        bits = MkJobTakeStatus(&dev.Gpu, 0);
        CHECK(bits == 1u && cpu[0x300 / 4] == 0x600DF00D, "second chain: bits 0x%x value 0x%x",
              bits, cpu[0x300 / 4]);

        /* Resume the first from its tail. */
        sim_tile_budget = 0;
        MkJobStart(&dev.Gpu, 0, tail, FALSE);
        bits = MkJobTakeStatus(&dev.Gpu, 0);
        CHECK(bits == 1u && MkJobSlotStatus(&dev.Gpu, 0) == JS_STATUS_DONE, "resume: bits 0x%x status 0x%x",
              bits, MkJobSlotStatus(&dev.Gpu, 0));
        int once = 0;
        for (ULONG t = 0; t < tiles; t++)
            once += count[t] == 1;
        CHECK(once == (int)tiles && cpu[0] == JS_STATUS_DONE, "%d of %u tiles ran exactly once", once, tiles);

        /* A stop that arrives after the chain finished does nothing. */
        MkJobSoftStop(&dev.Gpu, 0, FALSE);
        CHECK(MkJobTakeStatus(&dev.Gpu, 0) == 0 && sim.stops_ignored == ignored0 + 2, "late stop acted");

        /* A hard stop ends the chain for good. */
        cpu[0] = cpu[1] = 0;
        sim_tile_budget = 5;
        MkJobStart(&dev.Gpu, 0, va, TRUE);
        MkJobHardStop(&dev.Gpu, 0);
        bits = MkJobTakeStatus(&dev.Gpu, 0);
        CHECK(bits == (1u << 16) && MkJobSlotStatus(&dev.Gpu, 0) == JS_STATUS_TERMINATED,
              "hard stop: bits 0x%x status 0x%x", bits, MkJobSlotStatus(&dev.Gpu, 0));
        sim_tile_budget = 0;
        CHECK(sim.soft_stops == soft0 + 1 && sim.hard_stops == hard0 + 1 && sim.started_while_active == 0,
              "stops %u/%u, started while active %u", sim.soft_stops - soft0, sim.hard_stops - hard0,
              sim.started_while_active);
    }

    /* The process exits with BOs, a mapping and syncobjs still open. */
    MkFileCleanup(&dev, &file);
    MkWorkerStop(&dev);
    CHECK(IsListEmpty(&dev.Zombies), "zombies left after cleanup and idle");
    gpu_trouble();
    MkGpuStop(&dev.Gpu);
#ifdef MALI_SOC_MT6789
    /* The L2 cleaned with the shader cores on (TTRX_921) and again once they
     * are off; it stays on until the driver takes the power away
     * (GPU2017_1336). With the L2 off already, no clean. */
    CHECK(MkGpuCoresOff(&dev.Gpu) == STATUS_SUCCESS, "CoresOff");
    CHECK(sim_regs[SHADER_READY_LO / 4] == 0 && sim.cleans == 2 && sim.cleans_cores_on == 1 && sim.l2_offs == 0,
          "shader ready 0x%x, %u cleans, %u with the cores on, L2 off %u", sim_regs[SHADER_READY_LO / 4], sim.cleans,
          sim.cleans_cores_on, sim.l2_offs);
    sim_regs[L2_READY_LO / 4] = 0;
    CHECK(MkGpuCoresOff(&dev.Gpu) == STATUS_SUCCESS && sim.cleans == 2, "a clean of an L2 that is off");
#endif
    MkMmuFree(&dev.Gpu);

    CHECK(sim.bad_config == 0, "bad JS config/affinity %u", sim.bad_config);
    CHECK(sim.flush_without_lock == 0, "FLUSH_PT without LOCK %u", sim.flush_without_lock);
    CHECK(sim.started_while_locked == 0, "job started with AS locked %u", sim.started_while_locked);
    CHECK(sim.started_unpowered == 0, "job started unpowered %u", sim.started_unpowered);
    CHECK(sim.unmasked_unready == 0, "%u interrupt masks opened before the ISR takes them", sim.unmasked_unready);

    /* Nothing of the other SoC was ever mapped: on the RK3566 no 0x27xxxxxx
     * page (DRAM there), on the RK3576 no 0xFDxxxxxx one. */
    if (soc)
        for (int i = 0; i < mock_maps; i++)
            CHECK(mock_map_pa[i] == soc->PmuPa, "mapped 0x%llx on %ls",
                  (unsigned long long)mock_map_pa[i], soc->Name);
    printf("%ls: jobs %u/%u, writes %u, MMU flushes %u, resets %u\n",
           soc ? soc->Name : L"MT6789", sim.jobs[0], sim.jobs[1], sim.writes, sim.flushes, sim.resets);
}

#ifndef MALI_SOC_MT6789
static const wchar_t ids3566[] = L"ACPI\\VEN_RKCP&DEV_6402\0ACPI\\RKCP6402\0*RKCP6402\0";
static const wchar_t ids3576[] = L"ACPI\\RKCP7402\0*RKCP7402\0";
static const wchar_t idsOther[] = L"ACPI\\RKCP7403\0*RKCP7403\0";
static const wchar_t idsLong[] = L"ACPI\\RKCP64020\0ACPI\\XRKCP6402\0";
static const wchar_t ids3588[] = L"ACPI\\RKCP7410\0*RKCP7410\0";

/* The table, and refusing what it does not know before touching anything. */
static void socs(void)
{
    const MK_SOC *a = MkSocById(MK_SOC_RK3576), *b = MkSocById(MK_SOC_RK3566);
    int maps0;

    printf("== the SoC table\n");
    CHECK(a && b && a != b, "rows");
    CHECK(MkSocByHardwareIds(ids3566, sizeof(ids3566)) == b, "RKCP6402 is the RK3566");
    CHECK(MkSocByHardwareIds(ids3576, sizeof(ids3576)) == a, "RKCP7402 is the RK3576");
    CHECK(MkSocByHardwareIds(idsOther, sizeof(idsOther)) == NULL, "RKCP7403 is no GPU");
    CHECK(MkSocByHardwareIds(idsLong, sizeof(idsLong)) == NULL, "no prefix or suffix match");
    CHECK(MkSocByHardwareIds(L"acpi\\rkcp6402\0", sizeof(L"acpi\\rkcp6402\0")) == b, "case");
    mock_hwids = ids3566;
    mock_hwids_bytes = sizeof(ids3566);
    CHECK(MkSocFromPdo((PDEVICE_OBJECT)1) == b, "from the PDO");
    mock_hwids = NULL;
    CHECK(MkSocFromPdo((PDEVICE_OBJECT)1) == NULL, "no hardware ID");

    /* mainline: gpu@fde60000 size 0x4000, GIC_SPI 40/41/39; rk3576 gpu@27800000. */
    CHECK(b->GpuPa == 0xFDE60000ull && b->GpuSize == 0x4000, "RK3566 GPU block");
    CHECK(b->Gsiv[0] == 40 + 32 && b->Gsiv[1] == 41 + 32 && b->Gsiv[2] == 39 + 32, "RK3566 GSIVs");
    CHECK(MkSocGpuRegsOk(b, 0xFDE60000ull, 0x4000) && !MkSocGpuRegsOk(b, 0x27800000ull, 0x4000) &&
          !MkSocGpuRegsOk(a, 0xFDE60000ull, 0x4000) && MkSocGpuRegsOk(a, 0x27800000ull, 0x20000) &&
          !MkSocGpuRegsOk(NULL, 0xFDE60000ull, 0x4000), "GPU blocks");
    CHECK(MkSocGpuIdOk(a, 0x74021000) && !MkSocGpuIdOk(a, 0x72120000) && !MkSocGpuIdOk(a, 0x70021000),
          "RK3576 takes 0x7402 only, as before");
    CHECK(MkSocGpuIdOk(b, 0x74021000) && MkSocGpuIdOk(b, 0x72120000) && !MkSocGpuIdOk(b, 0x70010000) &&
          !MkSocGpuIdOk(b, 0x90010000), "RK3566 takes a G52 as Panfrost does");
    CHECK(MkSocMaxHz(b) == 800000000u && MkSocMaxHz(a) == 950000000u, "OPP maxima");
    CHECK(MkSocHas(a, MK_SOC_CAP_RK3576_DISPLAY | MK_SOC_CAP_RK3576_GPUCLK | MK_SOC_CAP_VDPU383) &&
          !MkSocHas(b, MK_SOC_CAP_RK3576_DISPLAY) && !MkSocHas(b, MK_SOC_CAP_RK3576_GPUCLK) &&
          !MkSocHas(b, MK_SOC_CAP_VDPU383) && MkSocHas(b, MK_SOC_CAP_RK3568_DISPLAY) &&
          !MkSocHas(a, MK_SOC_CAP_RK3568_DISPLAY) && !MkSocHas(NULL, 0), "capabilities");

    /* The RK3588 (G610, CSF): maliwddm's csfgpu.c only, never the G52 path. */
    {
        const MK_SOC *c = MkSocById(MK_SOC_RK3588);

        CHECK(c && c != a && c != b, "RK3588 row");
        CHECK(MkSocByHardwareIds(ids3588, sizeof(ids3588)) == c, "RKCP7410 is the RK3588");
        CHECK(c->GpuPa == 0xFB000000ull && c->GpuSize == 0x200000 && c->Gsiv[0] == 92 + 32 &&
              c->Gsiv[1] == 93 + 32 && c->Gsiv[2] == 94 + 32, "RK3588 GPU block and GSIVs");
        CHECK(MkSocGpuRegsOk(c, 0xFB000000ull, 0x200000) && !MkSocGpuRegsOk(c, 0xFB000000ull, 0x4000),
              "a CSF GPU needs its whole block");
        CHECK(MkSocGpuIdOk(c, 0xa8670005) && !MkSocGpuIdOk(c, 0x74021000), "G610 GPU_ID");
        CHECK(MkSocHas(c, MK_SOC_CAP_CSF) && !MkSocHas(a, MK_SOC_CAP_CSF) && !MkSocHas(b, MK_SOC_CAP_CSF) &&
              !MkSocHas(c, MK_SOC_CAP_RK3576_DISPLAY) && !MkSocHas(c, MK_SOC_CAP_RK3576_GPUCLK) &&
              !MkSocHas(c, MK_SOC_CAP_VDPU383) && !MkSocHas(c, MK_SOC_CAP_RK3568_DISPLAY), "RK3588 caps");
        CHECK(MkSocHas(c, MK_SOC_CAP_VDPU381) && !MkSocHas(a, MK_SOC_CAP_VDPU381) &&
              !MkSocHas(b, MK_SOC_CAP_VDPU381), "the VDPU381 is the RK3588's only");
        CHECK(MkSocMaxHz(c) == 1000000000u, "RK3588 OPP maximum");
        memset(&dev, 0, sizeof(dev));
        sim_reset_soc(MK_SOC_RK3576);
        mock_log_reset();
        dev.Gpu.Regs = sim_regs;
        dev.Gpu.Soc = c;
        CHECK(MkGpuInit(&dev.Gpu) == STATUS_NOT_SUPPORTED && sim.resets == 0 && sim.writes == 0 &&
              !dev.Gpu.Ready, "the G52 bring-up refuses a CSF GPU without touching it");
    }

    /* No SoC: refused, nothing mapped, no GPU register touched. */
    memset(&dev, 0, sizeof(dev));
    sim_reset_soc(MK_SOC_RK3576);
    mock_log_reset();
    dev.Gpu.Regs = sim_regs;
    maps0 = mock_maps;
    CHECK(MkGpuInit(&dev.Gpu) == STATUS_NOT_SUPPORTED && mock_maps == maps0 && !dev.Gpu.Ready,
          "unknown SoC accepted");

    /* PD_GPU off, or its bus idle: refused after the PMU read alone. */
    for (int s = 0; s < 2; s++) {
        const MK_SOC *soc = s ? b : a;
        for (int what = 0; what < 3; what++) {
            ULONG *pmu = s ? mock_pmu_rk3568 : mock_pmu_rk3576;
            if (what == 2 && soc->PmuBusMask[1] == 0)
                continue;
            mock_log_reset();
            sim_reset_soc(soc->Id);
            memset(&dev, 0, sizeof(dev));
            dev.Gpu.Regs = sim_regs;
            dev.Gpu.Soc = soc;
            if (what == 0)
                pmu[soc->PmuStatus / 4] = soc->PmuStatusMask;
            else
                pmu[soc->PmuBus[what - 1] / 4] = soc->PmuBusMask[what - 1];
            CHECK(MkGpuInit(&dev.Gpu) == STATUS_DEVICE_NOT_READY && sim.resets == 0 && sim.writes == 0,
                  "%ls: GPU touched with the PMU saying %d", soc->Name, what);
        }
    }
    /* A GPU_ID the row does not take: refused before a reset. */
    mock_log_reset();
    sim_reset_soc(MK_SOC_RK3566);
    sim_regs[GPU_ID / 4] = 0x90010000;
    memset(&dev, 0, sizeof(dev));
    dev.Gpu.Regs = sim_regs;
    dev.Gpu.Soc = b;
    CHECK(MkGpuInit(&dev.Gpu) == STATUS_DEVICE_CONFIGURATION_ERROR && sim.resets == 0, "G57 on the RK3566");
}

#endif /* !MALI_SOC_MT6789 */

int main(void)
{
#ifdef MALI_SOC_MT6789
    suite(NULL);
#else
    socs();
    suite(MkSocById(MK_SOC_RK3576));
    suite(MkSocById(MK_SOC_RK3566));
#endif
    printf("%d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
    return fails != 0;
}
