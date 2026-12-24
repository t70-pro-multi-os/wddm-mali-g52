// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/fstate_calc.c on the host, against a model of the
 * adapter: the GPU's power and its rails, cores and ready flag, the
 * submission queue (held while the GPU is off), the job manager's chain, and
 * a fault's or a timeout's reset with what MwFsRecoveryEnd does after it. The
 * model does what fstate_mt6789.c's steps do to the adapter and counts every
 * register access made while the GPU is not powered.
 *
 * The sequences: idle, hold-off, off, a submission, on; F0 inside the
 * hold-off; a failure at every step of the off and the on, once and for good;
 * a reset that does not bring the GPU back; D3 and D0 in each F-state; a
 * reset inside every step; each request completed once; the record's detail
 * and summary entries. Then a long random run with the invariants checked
 * after every event.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MT6789_NO_HOST
#include "fstate_calc.h"

static int fails, checks;

#define CHECK(c, ...)                                                                                              \
    do {                                                                                                           \
        checks++;                                                                                                  \
        if (!(c)) {                                                                                                \
            fails++;                                                                                               \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                            \
            printf(__VA_ARGS__);                                                                                   \
            printf("\n");                                                                                          \
        }                                                                                                          \
    } while (0)

/* ---- the model ---- */

enum { AT_NONE, AT_QUIESCE, AT_CORES, AT_POWEROFF, AT_POWERON, AT_INIT, AT_RELEASE, AT_BRINGUP, AT_COUNT };
static const char *const AtName[AT_COUNT] = { "none", "quiesce", "cores off", "power off", "power on", "init",
                                              "release", "bringup" };

typedef struct {
    ULONG Step;
    NTSTATUS St;
    ULONG A, B, C, D;
} ENTRY;

#define MAX_ENTRIES 8192

typedef struct {
    BOOLEAN Powered, Partial, Cores, Ready, Held, Up, Regs;
    BOOLEAN Rails;              /* on, also with the GPU off */
    BOOLEAN Poisoned;           /* an off that ended Uncertain: the lease is gone */
    BOOLEAN Running, Wake;
    ULONG Queued;               /* submissions with work, the running one included */
    ULONG Ran, Dropped;         /* completed: ran, or without running */
    ULONG Bringups, HeldResets, Tdrs;
    ULONG Violations;
    const char *Violation;
    ULONG FailAt, TdrAt;        /* the next call of this step fails, has a reset inside */
    ULONG FailAlways;           /* every call of this step fails */
    BOOLEAN PoisonNext;         /* the next failed off poisons */
    BOOLEAN Forget;             /* a failed bringup clears GpuUp and releases */
    ULONG Calls[AT_COUNT];
    ULONG64 Now;
    ULONG OnCostUs, OffCostUs;
    ULONG Quiet;                /* FS_REC_* */
    ULONG Quieted;
    ULONG Open;                 /* the transition whose BEGIN has no end yet */
    ENTRY Rec[MAX_ENTRIES];
    ULONG Entries;
} MODEL;

static MODEL M;
static FS S;

static void Violate(const char *What)
{
    M.Violations++;
    if (M.Violation == NULL)
        M.Violation = What;
}

/* The chain started, as Kick does. */
static void Kick(void)
{
    while (!M.Running && M.Queued != 0) {
        if (M.Held && M.Up) {
            M.Wake = TRUE;
            return;
        }
        if (!M.Up || !M.Ready) {
            M.Queued--;
            M.Dropped++;
            continue;
        }
        if (!M.Powered)
            Violate("a chain started with the GPU off");
        M.Running = TRUE;
    }
}

static BOOLEAN Hit(ULONG At);

/* MwCommandGpuRecover, with the GPU marked not ready and submissions held:
 * brought up again and let go; a GPU the state machine took down is left
 * alone; one that does not come up stays held. */
static void Recover(void)
{
    if (!S.D0 || !S.On)
        return;
    M.Bringups++;
    if (!M.Powered)
        Violate("a bringup with the GPU off");
    if (Hit(AT_BRINGUP)) {
        M.Cores = FALSE;
        if (!M.Forget)
            return;
        M.Up = FALSE;
    } else {
        M.Cores = M.Ready = TRUE;
    }
    M.Held = FALSE;
    Kick();
}

/* SyncReset: the queue dropped; the GPU left alone while held. */
static void Tdr(void)
{
    M.Tdrs++;
    M.Running = FALSE;
    M.Queued = 0;
    if (M.Held) {
        M.HeldResets++;
        return;
    }
    if (!M.Regs)
        return;
    M.Ready = FALSE;
    M.Held = TRUE;
    Recover();
}

static BOOLEAN Hit(ULONG At)
{
    M.Calls[At]++;
    if (M.TdrAt == At) {
        M.TdrAt = AT_NONE;
        Tdr();
    }
    if (M.FailAt == At) {
        M.FailAt = AT_NONE;
        return TRUE;
    }
    return M.FailAlways == At;
}

/* MtRecPut with its quiet filter; the order of the transitions' entries. */
static void IoRec(void *Ctx, ULONG Step, NTSTATUS St, ULONG A, ULONG B, ULONG C, ULONG D)
{
    (void)Ctx;
    if (M.Quiet == FS_REC_NONE || (M.Quiet == FS_REC_FAILED && NT_SUCCESS(St))) {
        M.Quieted++;
        return;
    }
    if (Step & MT_STEP_BEGIN) {
        if (M.Open != 0)
            Violate("a BEGIN inside another");
        M.Open = Step & ~MT_STEP_BEGIN;
    } else if (Step == MT_STEP_RPM_OFF || Step == MT_STEP_RPM_ON) {
        if (M.Open != 0 && M.Open != Step)
            Violate("another transition's end");
        M.Open = 0;
    }
    if (M.Entries < MAX_ENTRIES)
        M.Rec[M.Entries++] = (ENTRY){ Step, St, A, B, C, D };
}

/* A step's own entry, as the drivers' (MtPowerOn, MkGpuInit) come. */
static NTSTATUS Entry(ULONG Step, NTSTATUS St)
{
    IoRec(NULL, Step, St, 0, 0, 0, 0);
    return St;
}

static BOOLEAN IoQuiesce(void *Ctx, BOOLEAN Force, ULONG *Running, ULONG *Queued)
{
    (void)Ctx;
    (void)Hit(AT_QUIESCE);
    *Running = M.Running;
    *Queued = M.Queued;
    if (!Force && (M.Running || M.Queued != 0))
        return FALSE;
    /* MkGpuStop; a chain still running is reaped as failed, untouched. */
    M.Ready = FALSE;
    M.Held = TRUE;
    if (M.Running) {
        M.Running = FALSE;
        M.Queued--;
        M.Dropped++;
    }
    return TRUE;
}

static NTSTATUS IoCoresOff(void *Ctx)
{
    (void)Ctx;
    BOOLEAN fail = Hit(AT_CORES);
    if (!M.Powered)
        Violate("cores off with the GPU off");
    if (M.Ready)
        Violate("cores off with the GPU ready");
    if (!M.Held)
        Violate("cores off with submissions not held");
    if (!fail)
        M.Cores = FALSE;
    return Entry(0x58, fail ? STATUS_IO_TIMEOUT : STATUS_SUCCESS);     /* MK_STEP_GPU_OFF */
}

static NTSTATUS IoPowerOff(void *Ctx, BOOLEAN KeepRails)
{
    (void)Ctx;
    BOOLEAN fail = Hit(AT_POWEROFF);
    if (M.Ready)
        Violate("power off with the GPU ready");
    if (KeepRails && !M.Powered)
        Violate("the rails to stay with the GPU off");
    if (!M.Powered && !M.Partial && !M.Rails)
        return STATUS_SUCCESS;
    if (M.Poisoned)
        return Entry(MT_STEP_SPM_ENTER, STATUS_DEVICE_NOT_READY);
    M.Now += M.OffCostUs;
    M.Powered = M.Cores = FALSE;
    /* MtPowerOff stops part way: some of it left on. Uncertain, that is for
     * good; else the rails went. */
    M.Partial = fail;
    M.Poisoned = fail && M.PoisonNext;
    M.Rails = M.Poisoned || (KeepRails && !fail);
    if (M.Poisoned)
        M.PoisonNext = FALSE;
    return Entry(MT_STEP_OFF_DONE, fail ? STATUS_DEVICE_HARDWARE_ERROR : STATUS_SUCCESS);
}

static NTSTATUS IoPowerOn(void *Ctx)
{
    (void)Ctx;
    BOOLEAN fail = Hit(AT_POWERON);
    if (M.Powered)
        return STATUS_SUCCESS;
    if (M.Poisoned)
        return Entry(MT_STEP_SPM_ENTER, STATUS_DEVICE_NOT_READY);
    M.Now += M.OnCostUs;
    /* MtPowerOn clears what it finds on first, and on a failure turns
     * off what it turned on. */
    M.Partial = FALSE;
    M.Rails = M.Powered = !fail;
    M.Cores = FALSE;
    return Entry(MT_STEP_ON_DONE, fail ? STATUS_DEVICE_NOT_READY : STATUS_SUCCESS);
}

static NTSTATUS IoInit(void *Ctx)
{
    (void)Ctx;
    BOOLEAN fail = Hit(AT_INIT);
    if (!M.Powered)
        Violate("init with the GPU off");
    if (!M.Held)
        Violate("init with submissions not held");
    M.Cores = TRUE;
    M.Ready = !fail;
    return Entry(0x57, fail ? STATUS_IO_TIMEOUT : STATUS_SUCCESS);      /* MK_STEP_GPU_READY */
}

static void IoRelease(void *Ctx, BOOLEAN Lost)
{
    (void)Ctx;
    (void)Hit(AT_RELEASE);
    if (Lost == M.Ready)
        Violate("released as lost with the GPU ready, or the other way round");
    M.Held = FALSE;
    Kick();
}

static BOOLEAN IoUp(void *Ctx)
{
    (void)Ctx;
    return M.Up && M.Regs && !M.Poisoned;
}

static BOOLEAN IoWaiting(void *Ctx)
{
    (void)Ctx;
    return M.Queued != 0;
}

static ULONG IoResets(void *Ctx)
{
    (void)Ctx;
    return M.HeldResets;
}

static void IoQuiet(void *Ctx, ULONG Level)
{
    (void)Ctx;
    if ((M.Quiet == FS_REC_ALL) == (Level == FS_REC_ALL))
        Violate("quiet set twice");
    M.Quiet = Level;
}

static ULONG64 IoNowUs(void *Ctx)
{
    (void)Ctx;
    return M.Now;
}

static const FS_IO Io = { NULL,      IoQuiesce, IoCoresOff, IoPowerOff, IoPowerOn, IoInit,
                          IoRelease, IoUp,      IoWaiting,  IoResets,   IoQuiet,   IoNowUs,
                          IoRec };

/* ---- the driver's side: the worker, the D-state path, the resets ---- */

static ULONG Due;                       /* the worker's timed wait, FS_FOREVER none */
static ULONG64 DueAt;
static ULONG Asks, Completes;

static void Started(ULONG Wait)
{
    Due = Wait;
    DueAt = M.Now + (ULONG64)Wait * 1000;
}

/* One pass of the worker. */
static void Worker(BOOLEAN Asked, ULONG Want)
{
    BOOLEAN complete = FALSE, wake = M.Wake;

    M.Wake = FALSE;
    if (Asked)
        Asks++;
    Started(FsRun(&S, Asked, Want, Asked ? M.Now : 0, wake, &complete));
    if (complete)
        Completes++;
    if (complete != Asked)
        Violate("a request completed other than once");
    if (M.Quiet != FS_REC_ALL)
        Violate("quiet left set");
}

static void Ask(ULONG F)
{
    Worker(TRUE, F);
}

/* Time passes; the worker wakes when its wait runs out or work waits. */
static void Advance(ULONG64 Us)
{
    ULONG64 end = M.Now + Us;

    while (Due != FS_FOREVER && DueAt <= end) {
        M.Now = DueAt > M.Now ? DueAt : M.Now;
        Worker(FALSE, 0);
    }
    M.Now = end;
}

/* The F1 hold-off over. */
static void HoldOff(void)
{
    Advance(FS_HOLDOFF_MS * 1000);
}

static void Woken(void)
{
    if (M.Wake)
        Worker(FALSE, 0);
}

static void Submit(void)
{
    M.Queued++;
    Kick();
    Woken();
}

static void ChainDone(void)
{
    if (!M.Running)
        return;
    if (!M.Powered || !M.Ready)
        Violate("a chain ended on a GPU that is not on");
    M.Running = FALSE;
    M.Queued--;
    M.Ran++;
    Kick();
    Woken();
}

static void Dstate(BOOLEAN D0)
{
    FsDstate(&S, D0);
    Worker(FALSE, 0);
}

/* MwFsRecoveryEnd. */
static void RecoveryEnd(void)
{
    if (!M.Ready) {
        FsLost(&S);
        if (M.Queued != 0)
            M.Wake = TRUE;
    }
    Woken();
}

/* dxgkrnl's timeout. */
static void Timeout(void)
{
    Tdr();
    RecoveryEnd();
}

/* The running chain faulted: it is done, the GPU reset for those behind it. */
static void Fault(void)
{
    if (!M.Running)
        return;
    M.Running = FALSE;
    M.Queued--;
    M.Ran++;
    M.Ready = FALSE;
    M.Held = TRUE;
    Recover();
    RecoveryEnd();
}

static void Reset(ULONG OnCostUs, BOOLEAN DetailAll)
{
    memset(&M, 0, sizeof(M));
    M.Powered = M.Rails = M.Cores = M.Ready = M.Up = M.Regs = TRUE;
    M.OnCostUs = OnCostUs;
    M.OffCostUs = 200;
    M.Now = 1000000;
    Asks = Completes = 0;
    FsStart(&S, &Io, TRUE, DetailAll);
    Due = FS_FOREVER;
}

/* What must hold between any two events. */
static void Invariants(const char *Where)
{
    CHECK(M.Violations == 0, "%s: %u violations, first: %s", Where, M.Violations, M.Violation ? M.Violation : "");
    CHECK(!M.Running || (M.Powered && M.Ready), "%s: a chain runs on a GPU that is not on", Where);
    /* A reset holds submissions too; the next one asks for the GPU then. */
    CHECK(!S.Held || M.Held, "%s: held, the adapter not", Where);
    if (S.On)
        CHECK(M.Powered && M.Ready && !M.Held && !M.Partial, "%s: on but powered %u ready %u held %u partial %u",
              Where, M.Powered, M.Ready, M.Held, M.Partial);
    else
        CHECK(!M.Ready && (M.Held || S.OnRow != 0 || !IoUp(NULL)), "%s: off but ready %u held %u up %u", Where,
              M.Ready, M.Held, M.Up);
    CHECK(M.Powered || (!M.Ready && !M.Cores), "%s: ready %u cores %u without power", Where, M.Ready, M.Cores);
    CHECK(S.D0 || !M.Rails || M.Poisoned, "%s: the rails on outside D0", Where);
    CHECK(M.Quiet == FS_REC_ALL, "%s: quiet left set", Where);
    CHECK(M.Open == 0, "%s: a BEGIN without its end", Where);
    CHECK(Asks == Completes, "%s: %u requests, %u completions", Where, Asks, Completes);
}

static ULONG CountStep(ULONG Step)
{
    ULONG n = 0;
    for (ULONG i = 0; i < M.Entries; i++)
        n += M.Rec[i].Step == Step;
    return n;
}

static const ENTRY *LastStep(ULONG Step)
{
    for (ULONG i = M.Entries; i-- > 0;)
        if (M.Rec[i].Step == Step)
            return &M.Rec[i];
    return NULL;
}

/* ---- what dxgkrnl is told ---- */

static void TestDescribe(void)
{
    FS_DESC d;

    CHECK(FsDescribe(0, &d) == STATUS_SUCCESS, "component 0");
    CHECK(d.States == 2, "states %u", d.States);
    CHECK(d.Latency[0] == 0 && d.Residency[0] == 0, "F0 latency and residency 0");
    CHECK(d.Latency[1] == 50000, "F1 latency %llu, 5 ms in 100 ns", (unsigned long long)d.Latency[1]);
    CHECK(d.Residency[1] == 400000, "F1 residency %llu, 40 ms in 100 ns", (unsigned long long)d.Residency[1]);
    CHECK(d.PowerUw[0] == 284000 && d.PowerUw[1] == 0, "power %u %u", d.PowerUw[0], d.PowerUw[1]);
    CHECK(d.Node == 0, "node %u", d.Node);
    CHECK(strlen(d.Name) < 40, "the name fits ComponentName[40]");
    CHECK(FsDescribe(FS_PANEL, &d) == STATUS_SUCCESS, "panel");
    CHECK(d.States == 1 && d.Residency[0] == 0 && d.Latency[0] == 0, "monitor F0 only");
    CHECK(d.PowerUw[0] == 0xffffffffu && strlen(d.Name) < 40, "unmetered panel");
    CHECK(FsDescribe(FS_COMPONENTS, &d) == STATUS_INVALID_PARAMETER, "unknown component");
    CHECK(FsDescribe(0, NULL) == STATUS_INVALID_PARAMETER, "no output");
    CHECK(FsCheck(0, 0) == STATUS_SUCCESS && FsCheck(0, 1) == STATUS_SUCCESS, "F0 and F1");
    CHECK(FsCheck(0, 2) == STATUS_INVALID_PARAMETER, "F2");
    CHECK(FsCheck(FS_PANEL, 0) == STATUS_SUCCESS, "monitor F0");
    CHECK(FsCheck(FS_PANEL, 1) == STATUS_INVALID_PARAMETER, "monitor has no F1");
    CHECK(FsCheck(FS_COMPONENTS, 0) == STATUS_INVALID_PARAMETER, "unknown component");
    /* The stock kbase's 25 ticks of 400 us, and the break-even; latency
     * above the fixed delays of a power-on (mt6789-host: 452 us between
     * uses, 892 us with the rails). */
    CHECK(FS_HOLDOFF_MS * 1000 == 25 * 400, "the hold-off");
    CHECK(FS_F1_RESIDENCY_MS == FS_HOLDOFF_MS + FS_BREAKEVEN_MS, "residency");
    CHECK(FS_F1_LATENCY_US > 892, "latency above the power-on's fixed delays");
}

/* ---- idle, off, a submission, on ---- */

static void TestCycle(void)
{
    const ENTRY *e;

    Reset(1500, FALSE);
    Ask(1);
    CHECK(S.On && S.F == 1, "F1 completed, the GPU still on");
    CHECK(Due == FS_HOLDOFF_MS, "the hold-off %u", Due);
    Advance(FS_HOLDOFF_MS * 500);
    CHECK(S.On && M.Calls[AT_QUIESCE] == 0, "on halfway through the hold-off");
    Advance(FS_HOLDOFF_MS * 500);
    CHECK(!S.On && !M.Powered && M.Held, "off after the hold-off");
    CHECK(M.Rails, "the rails stay on");
    CHECK(Due == FS_FOREVER, "nothing to wait for once off");
    Invariants("off");

    /* A submission with the GPU off: held, the worker woken, the GPU on,
     * then it runs. */
    Submit();
    CHECK(S.On && M.Running && S.Wakes == 1, "a submission powered it on");
    CHECK(Due == FS_HOLDOFF_MS, "the hold-off again after the work, %u", Due);
    e = LastStep(MT_STEP_RPM_ON);
    CHECK(e != NULL && (e->A & 0xFF) == FS_WHY_SUBMIT, "the on for a submission recorded");
    CHECK(LastStep(MT_STEP_RPM_WAKE) != NULL, "the wake recorded");
    Invariants("woken");

    /* A wake for work that no longer waits (preempted, or a reset): no
     * power-on. */
    {
        static MODEL m;
        FS saved = S;
        ULONG ons = M.Calls[AT_POWERON];

        m = M;

        M.Running = FALSE;
        M.Queued = 0;
        HoldOff();
        CHECK(!S.On, "off before the wake");
        M.Queued = 1;
        Kick();
        M.Queued = 0;
        Worker(FALSE, 0);
        CHECK(!S.On && M.Calls[AT_POWERON] == ons, "no power-on with nothing waiting");
        Invariants("stale wake");
        S = saved;
        M = m;
        Due = FS_HOLDOFF_MS;
        DueAt = M.Now + FS_HOLDOFF_MS * 1000;
    }

    /* Busy at the hold-off's end: put back, retried. */
    HoldOff();
    CHECK(S.On && S.Busy == 1 && Due == FS_RETRY_MS, "busy %u due %u", S.Busy, Due);
    e = LastStep(MT_STEP_RPM_BUSY);
    CHECK(e != NULL && e->St == STATUS_DEVICE_BUSY && e->A == 1 && e->B == 1, "the busy entry");
    ChainDone();
    Advance(FS_RETRY_MS * 1000);
    CHECK(!S.On && M.Ran == 1 && M.Dropped == 0, "off after the work, ran %u dropped %u", M.Ran, M.Dropped);
    Invariants("off again");

    /* F0 with the GPU off: on before the completion. */
    Ask(0);
    CHECK(S.On && S.F == 0 && !M.Held, "F0 powered it on");
    e = LastStep(MT_STEP_RPM_F);
    CHECK(e != NULL && e->A == (FS_GPU | 1u << 8 | 0u << 16) && e->B == 2, "the F0 entry");
    CHECK(S.LastOnUs == 1500 && S.Slow == 0, "on in %u us", S.LastOnUs);
    Advance(10000000);
    CHECK(S.On, "F0 stays on");
    Invariants("cycle");
}

/* F0 inside the hold-off: no off, no on. */
static void TestFastPath(void)
{
    Reset(1500, FALSE);
    Ask(1);
    Advance(FS_HOLDOFF_MS * 300);
    Ask(0);
    CHECK(S.On && S.Offs == 0 && S.Ons == 0 && Due == FS_FOREVER, "F0 within the hold-off");
    Advance(1000000);
    CHECK(S.On && M.Calls[AT_QUIESCE] == 0, "nothing touched");
    /* F1 again: the hold-off starts from the new F1. */
    Ask(1);
    Advance(FS_HOLDOFF_MS * 1000 - 1000);
    CHECK(S.On, "on 1 ms before the end of the new hold-off");
    Advance(1000);
    CHECK(!S.On, "off at its end");
    Invariants("fast path");
}

/* A power-on slower than declared. */
static void TestSlow(void)
{
    const ENTRY *e;

    Reset(FS_F1_LATENCY_US + 1000, FALSE);
    Ask(1);
    HoldOff();
    Ask(0);
    CHECK(S.On && S.Slow == 1, "slow %u", S.Slow);
    e = LastStep(MT_STEP_RPM_SLOW);
    CHECK(e != NULL && e->A == FS_F1_LATENCY_US + 1000 && e->B == FS_F1_LATENCY_US, "the slow entry");
    /* A wake is not an F0: not counted. */
    Ask(1);
    HoldOff();
    Submit();
    CHECK(S.On && S.Slow == 1, "a wake is not slow");
    Invariants("slow");
}

/* ---- failures ---- */

static void TestOffFailures(void)
{
    static const ULONG at[] = { AT_CORES, AT_POWEROFF };

    for (ULONG i = 0; i < ARRAYSIZE(at); i++) {
        const ENTRY *e;

        Reset(1500, FALSE);
        Ask(1);
        M.FailAt = at[i];
        HoldOff();
        CHECK(!S.On && S.OffFails == 1, "%s failed: off %u fails %u", AtName[at[i]], S.On, S.OffFails);
        CHECK(!M.Powered && !M.Ready && M.Held, "%s failed: the GPU down as far as it went", AtName[at[i]]);
        CHECK(M.Calls[AT_POWEROFF] == 1, "%s failed: the power domains went anyway", AtName[at[i]]);
        e = LastStep(MT_STEP_RPM_OFF);
        CHECK(e != NULL && !NT_SUCCESS(e->St), "%s failed: recorded", AtName[at[i]]);
        Invariants(AtName[at[i]]);
        /* The next power-on clears what was left and goes on. */
        Submit();
        CHECK(S.On && M.Powered && !M.Partial && M.Running, "%s failed: on again after", AtName[at[i]]);
        Invariants(AtName[at[i]]);
    }

    /* One that ends Uncertain: SPM0's lease is poisoned and no power-on can
     * work. Nothing waits for one, also when a reset has held submissions. */
    Reset(1500, FALSE);
    Ask(1);
    M.FailAt = AT_POWEROFF;
    M.PoisonNext = TRUE;
    HoldOff();
    CHECK(!S.On && M.Poisoned, "poisoned");
    for (ULONG i = 0; i < 4; i++) {
        Submit();
        CHECK(M.Queued == 0 && M.Dropped == i + 1 && M.Calls[AT_POWERON] == 0, "poisoned: submission %u completed", i);
        Timeout();
        if (i == 1)
            Ask(0);
        if (i == 2) {
            Dstate(FALSE);
            Dstate(TRUE);
        }
        Invariants("poisoned");
    }
    CHECK(M.Calls[AT_POWERON] == 0, "poisoned: no power-on");
}

static void TestOnFailures(void)
{
    static const ULONG at[] = { AT_POWERON, AT_INIT };

    for (ULONG i = 0; i < ARRAYSIZE(at); i++) {
        for (ULONG why = 0; why < 3; why++) {
            const ENTRY *e;
            ULONG want = why == 0 ? FS_WHY_F0 : why == 1 ? FS_WHY_SUBMIT : FS_WHY_D0, queued;

            Reset(1500, FALSE);
            Ask(1);
            HoldOff();
            M.Queued = 2;           /* waiting, held */
            M.FailAt = at[i];
            if (why == 0) {
                Ask(0);
            } else if (why == 1) {
                Submit();
            } else {
                Dstate(FALSE);
                Ask(0);             /* not normally asked in D3; the D0 then powers on */
                CHECK(!S.On && M.Calls[AT_POWERON] == 0, "no power-on in D3");
                Dstate(TRUE);
            }
            queued = why == 1 ? 3 : 2;
            CHECK(!S.On && M.Up && S.OnFails == 1, "%s failed (%u): off, not lost", AtName[at[i]], want);
            CHECK(!M.Powered && !M.Partial && !M.Ready && !M.Rails, "%s failed (%u): nothing left on", AtName[at[i]],
                  want);
            CHECK(M.Held && M.Queued == queued && M.Dropped == 0, "%s failed (%u): what waited waits", AtName[at[i]],
                  want);
            e = LastStep(MT_STEP_RPM_ON);
            CHECK(e != NULL && !NT_SUCCESS(e->St) && (e->A & 0xFF) == want &&
                      e->A >> 8 == (at[i] == AT_POWERON ? FS_ON_POWER : FS_ON_INIT),
                  "%s failed (%u): recorded", AtName[at[i]], want);
            Invariants(AtName[at[i]]);
            /* The next use, in any of the three ways, gets it back and all
             * that waited runs. */
            if (i == 0) {
                Submit();
                queued++;
            } else if (S.F == 0) {
                Ask(1);
                Ask(0);
            } else {
                Dstate(FALSE);
                Dstate(TRUE);
            }
            CHECK(S.On && S.OnRow == 0 && M.Running, "%s failed (%u): on at the next use", AtName[at[i]], want);
            while (M.Running)
                ChainDone();
            CHECK(M.Ran == queued && M.Dropped == 0, "%s failed (%u): ran %u, dropped %u", AtName[at[i]], want, M.Ran,
                  M.Dropped);
            Invariants(AtName[at[i]]);
        }
    }
}

/* A power-on that keeps failing: one timeout, then nothing waits any more;
 * every F0 asks again, and the first that works has the GPU back. */
static void TestOnStaysAway(void)
{
    static const ULONG at[] = { AT_POWERON, AT_INIT };

    for (ULONG i = 0; i < ARRAYSIZE(at); i++) {
        ULONG ons, entries;

        Reset(1500, FALSE);
        Ask(1);
        HoldOff();
        M.FailAlways = at[i];
        Submit();
        CHECK(M.Queued == 1 && M.Held, "%s stays away: the first waits", AtName[at[i]]);
        Timeout();
        CHECK(M.HeldResets == 1 && M.Bringups == 0 && M.Queued == 0, "%s stays away: its timeout", AtName[at[i]]);
        Submit();
        CHECK(M.Queued == 0 && M.Dropped == 1 && !M.Held, "%s stays away: the next is let go", AtName[at[i]]);
        CHECK(LastStep(MT_STEP_RPM_ON)->A & FS_ON_LOST, "%s stays away: recorded so", AtName[at[i]]);
        Invariants("stays away");
        ons = M.Calls[AT_POWERON];
        for (ULONG n = 0; n < 100; n++)
            Submit();
        CHECK(M.Dropped == 101 && M.Queued == 0 && M.Calls[AT_POWERON] == ons, "%s stays away: none waits",
              AtName[at[i]]);
        entries = M.Entries;
        for (ULONG n = 0; n < 1000; n++) {
            Ask(1);
            Ask(0);
            Submit();
            CHECK(M.Queued == 0, "%s stays away: none waits after F0", AtName[at[i]]);
            Invariants("stays away");
        }
        CHECK(M.Calls[AT_POWERON] == ons + 1000, "%s stays away: asked for at every F0", AtName[at[i]]);
        CHECK(M.Entries - entries < 80, "%s stays away: %u entries for 1000 tries", AtName[at[i]], M.Entries - entries);
        M.FailAlways = AT_NONE;
        Ask(1);
        Ask(0);
        Submit();
        CHECK(S.On && M.Running && S.OnRow == 0, "%s came back", AtName[at[i]]);
        Invariants("came back");
    }
}

/* A reset that does not bring the GPU back: its power goes, and what waits or
 * comes next runs after a power-on. With Forget, as long as command.c
 * gives the GPU up there, nothing waits either. */
static void TestResetFails(void)
{
    for (ULONG kind = 0; kind < 4; kind++) {
        const ENTRY *e;

        Reset(1500, FALSE);
        M.Forget = kind >> 1;
        M.Queued = 3;
        Kick();
        M.FailAt = AT_BRINGUP;
        if (kind & 1)
            Fault();
        else
            Timeout();
        CHECK(M.Bringups == 1, "reset failed (%u): one bringup", kind);
        e = LastStep(MT_STEP_RPM_OFF);
        CHECK(e != NULL && e->A == FS_WHY_RESET && e->St == STATUS_SUCCESS, "reset failed (%u): powered off", kind);
        Invariants("reset failed");
        if (M.Forget) {
            CHECK(!S.On && !M.Rails && M.Queued == 0, "reset failed (%u): let go", kind);
            Submit();
            CHECK(M.Queued == 0 && !S.On, "reset failed (%u): lost", kind);
        } else if (kind & 1) {
            CHECK(S.On && M.Running && M.Queued == 2 && M.Dropped == 0, "reset failed (%u): the rest runs", kind);
        } else {
            CHECK(!S.On && !M.Rails && M.Held, "reset failed (%u): off and held", kind);
            Submit();
            CHECK(S.On && M.Running, "reset failed (%u): on for the next", kind);
        }
        Invariants("reset failed");
    }
}

/* ---- D3 and D0 ---- */

static void TestDstates(void)
{
    /* D3 in F0: off without asking; D0: on. */
    Reset(1500, FALSE);
    M.Queued = 1;
    M.Running = TRUE;
    Dstate(FALSE);
    CHECK(!S.On && !M.Powered && !M.Rails && M.Held && M.Queued == 0, "D3 in F0 forced off");
    Dstate(TRUE);
    CHECK(S.On && M.Powered && M.Ready, "D0 in F0 on");
    Invariants("D3 D0 in F0");

    /* D3 inside F1's hold-off: off; D0 in F1: stays off until F0. */
    Reset(1500, FALSE);
    Ask(1);
    Advance(FS_HOLDOFF_MS * 200);
    Dstate(FALSE);
    CHECK(!S.On && S.Offs == 1, "D3 in F1 off");
    HoldOff();
    CHECK(S.Offs == 1 && M.Calls[AT_QUIESCE] == 1, "no second off in D3");
    Dstate(TRUE);
    CHECK(!S.On && M.Calls[AT_POWERON] == 0, "D0 in F1 stays off");
    Ask(0);
    CHECK(S.On, "F0 after D0 on");
    Invariants("D3 D0 in F1");

    /* D3 with the GPU already off: its rails go, its cores are not touched; a
     * wake in D3 waits, and D0 in F1 powers on for the work that waits. */
    Reset(1500, FALSE);
    Ask(1);
    HoldOff();
    CHECK(M.Rails, "the rails on between uses");
    Dstate(FALSE);
    CHECK(S.Offs == 2 && M.Calls[AT_CORES] == 1 && !M.Rails, "D3 from F1: the rails");
    Invariants("D3 from F1");
    M.Queued = 1;
    Kick();
    Worker(FALSE, 0);
    CHECK(!S.On && M.Calls[AT_POWERON] == 0, "a wake in D3 waits");
    Dstate(TRUE);
    CHECK(S.On && M.Running, "D0 in F1 with work waiting: on");
    ChainDone();
    HoldOff();
    CHECK(!S.On, "off a hold-off after");
    Dstate(FALSE);
    Dstate(TRUE);
    CHECK(!S.On && M.Calls[AT_POWERON] == 1, "D0 in F1 with nothing waiting: off");
    Invariants("D3 off");

    /* D0 in F1 with the GPU on (D3 never came): the hold-off from D0. */
    Reset(1500, FALSE);
    Ask(1);
    Advance(FS_HOLDOFF_MS * 900);
    Dstate(TRUE);
    Advance(FS_HOLDOFF_MS * 200);
    CHECK(S.On, "the hold-off restarted at D0");
    Advance(FS_HOLDOFF_MS * 800);
    CHECK(!S.On, "off a hold-off after D0");
    Invariants("D0 in F1");

    /* The record: the first of them in full, whatever went before. */
    Reset(1500, FALSE);
    for (ULONG i = 0; i < 10; i++) {
        Ask(1);
        HoldOff();
        Ask(0);
    }
    CHECK(CountStep(MT_STEP_RPM_OFF | MT_STEP_BEGIN) == FS_DETAIL, "between uses: %u",
          CountStep(MT_STEP_RPM_OFF | MT_STEP_BEGIN));
    for (ULONG i = 0; i < 10; i++) {
        Dstate(FALSE);
        Dstate(TRUE);
    }
    CHECK(CountStep(MT_STEP_RPM_OFF | MT_STEP_BEGIN) == 2 * FS_DETAIL &&
              CountStep(MT_STEP_RPM_ON | MT_STEP_BEGIN) == 2 * FS_DETAIL,
          "D-states in full: %u %u", CountStep(MT_STEP_RPM_OFF | MT_STEP_BEGIN),
          CountStep(MT_STEP_RPM_ON | MT_STEP_BEGIN));
    /* 1, 2, 4, 8 and 16 of the 20 offs, and the 11th and 12th in full. */
    CHECK(CountStep(MT_STEP_RPM_OFF) == 7, "offs recorded: %u", CountStep(MT_STEP_RPM_OFF));
}

/* ---- resets ---- */

static void TestResets(void)
{
    for (ULONG at = AT_QUIESCE; at <= AT_RELEASE; at++) {
        /* Inside an off. */
        Reset(1500, FALSE);
        Ask(1);
        M.TdrAt = at;
        HoldOff();
        CHECK(M.Bringups == 0 || at == AT_QUIESCE || at >= AT_POWERON, "reset in %s: no bringup while held",
              AtName[at]);
        Invariants(AtName[at]);
        CHECK(M.Violations == 0, "reset in %s during the off", AtName[at]);

        /* Inside an on, with work waiting. */
        if (S.On) {
            /* The reset came before the off (Quiesce) and was not held. */
            HoldOff();
        }
        M.TdrAt = at;
        M.Tdrs = M.HeldResets = M.Bringups = 0;
        Submit();
        if (at >= AT_POWERON) {
            CHECK(M.Tdrs == 1 && M.HeldResets == 1 && M.Bringups == 0, "reset in %s during the on: held %u up %u",
                  AtName[at], M.HeldResets, M.Bringups);
        }
        CHECK(S.On && M.Up && M.Ready, "reset in %s: on after", AtName[at]);
        Invariants(AtName[at]);
        /* The reset dropped the queue; new work runs. */
        Submit();
        CHECK(M.Running, "reset in %s: work runs after", AtName[at]);
    }
    /* A reset with the GPU off and nothing in flight: no bringup. */
    Reset(1500, FALSE);
    Ask(1);
    HoldOff();
    Timeout();
    CHECK(M.Bringups == 0 && M.HeldResets == 1 && M.Up && M.Calls[AT_POWEROFF] == 1, "a reset while off");
    Ask(0);
    CHECK(S.On, "on after");
    Invariants("reset while off");
    /* With it on: brought up again where it is. */
    Submit();
    Timeout();
    CHECK(S.On && M.Ready && M.Bringups == 1 && M.Calls[AT_POWEROFF] == 1, "a reset while on");
    Invariants("reset while on");
}

/* ---- the stop ---- */

static void TestStop(void)
{
    BOOLEAN complete = FALSE;
    const ENTRY *e;

    Reset(1500, FALSE);
    FsStop(&S, TRUE, 1, 7, &complete);
    CHECK(complete && S.F == 1, "a request pending at the stop completed");
    e = LastStep(MT_STEP_RPM_STOP);
    CHECK(e != NULL && e->D == 7, "the stop recorded");
    FsStop(&S, FALSE, 0, 0, &complete);
    CHECK(!complete, "nothing pending");
}

/* ---- the record ---- */

static void Cycles(ULONG N)
{
    while (N-- > 0) {
        Ask(1);
        HoldOff();
        Ask(0);
    }
}

static void TestRecord(void)
{
    ULONG offs, ons, begins, steps, entries;

    Reset(1500, FALSE);
    Cycles(100);
    CHECK(S.Offs == 100 && S.Ons == 100, "offs %u ons %u", S.Offs, S.Ons);
    offs = CountStep(MT_STEP_RPM_OFF);
    ons = CountStep(MT_STEP_RPM_ON);
    /* 1, 2 in full; then 4, 8, 16, 32, 64. */
    CHECK(offs == 7 && ons == 7, "summary entries: offs %u ons %u", offs, ons);
    CHECK(CountStep(MT_STEP_RPM_OFF | MT_STEP_BEGIN) == FS_DETAIL && CountStep(MT_STEP_OFF_DONE) == FS_DETAIL,
          "BEGIN and step entries only for the detailed: %u", CountStep(MT_STEP_RPM_OFF | MT_STEP_BEGIN));
    CHECK(M.Quieted > 0, "the rest left out");
    CHECK(M.Entries < 64, "%u entries for 100 cycles", M.Entries);

    /* A failure inside a quiet transition still goes in, the step that
     * failed too; the next ones then in full, and no more than that. */
    M.FailAt = AT_CORES;
    Ask(1);
    HoldOff();
    CHECK(LastStep(MT_STEP_RPM_OFF)->St != STATUS_SUCCESS && LastStep(0x58)->St != STATUS_SUCCESS && S.Offs == 101,
          "the failure recorded");
    begins = CountStep(MT_STEP_RPM_ON | MT_STEP_BEGIN);
    steps = CountStep(MT_STEP_ON_DONE);
    Ask(0);
    CHECK(CountStep(MT_STEP_RPM_ON | MT_STEP_BEGIN) == begins + 1 && CountStep(MT_STEP_ON_DONE) == steps + 1,
          "in full after a failure");
    Cycles(20);
    CHECK(CountStep(MT_STEP_RPM_ON | MT_STEP_BEGIN) == begins + FS_DETAIL, "%u of 21 in full",
          CountStep(MT_STEP_RPM_ON | MT_STEP_BEGIN) - begins);

    /* An off that fails every time, the GPU coming back each time. */
    entries = M.Entries;
    M.FailAlways = AT_CORES;
    Cycles(1000);
    CHECK(S.On && S.OffRow == 1000, "in a row %u", S.OffRow);
    CHECK(M.Entries - entries < 80, "%u entries for 1000 failed offs", M.Entries - entries);

    /* RuntimePowerTrace: all of it. */
    Reset(1500, TRUE);
    Cycles(20);
    CHECK(CountStep(MT_STEP_RPM_OFF) == 20 && CountStep(MT_STEP_RPM_ON | MT_STEP_BEGIN) == 20 &&
              CountStep(MT_STEP_RPM_F) == 40 && M.Quieted == 0,
          "trace: everything");
}

/* ---- a long random run ---- */

static ULONG64 Seed = 0x9E3779B97F4A7C15ull;

static ULONG Rand(ULONG N)
{
    Seed = Seed * 6364136223846793005ull + 1442695040888963407ull;
    return (ULONG)(Seed >> 33) % N;
}

/* The last events, printed at the first failure. */
static char Trail[16][128];
static ULONG Trails;

static void Note(ULONG I, ULONG R)
{
    snprintf(Trail[Trails++ % 16], sizeof(Trail[0]),
             "%u: r %u F%u on %u held %u/%u row %u pow %u ready %u run %u q %u fail %u/%u tdr %u poison %u", I, R, S.F,
             S.On, S.Held, M.Held, S.OnRow, M.Powered, M.Ready, M.Running, M.Queued, M.FailAt, M.FailAlways, M.TdrAt,
             M.Poisoned);
}

static ULONG Total[7];

static void Tally(void)
{
    const ULONG v[7] = { S.Offs, S.Ons, S.Busy, S.Wakes, S.OffFails, S.OnFails, M.HeldResets };
    for (ULONG i = 0; i < 7; i++)
        Total[i] += v[i];
}

static void Restart(void)
{
    BOOLEAN complete;

    FsStop(&S, FALSE, 0, 0, &complete);
    Tally();
    M.HeldResets = M.Queued = 0;
    M.Powered = M.Rails = M.Cores = M.Ready = M.Up = TRUE;
    M.Running = M.Held = M.Partial = M.Poisoned = M.PoisonNext = M.Wake = FALSE;
    M.FailAt = M.FailAlways = M.TdrAt = AT_NONE;
    FsStart(&S, &Io, TRUE, FALSE);
    Due = FS_FOREVER;
}

static void TestRandom(void)
{
    BOOLEAN d0 = TRUE;
    ULONG restarts = 0;
    int before = fails;

    Reset(1500, FALSE);
    for (ULONG i = 0; i < 400000 && fails == before; i++) {
        ULONG r = Rand(1000);

        Note(i, r);
        if (M.Entries > MAX_ENTRIES / 2)
            M.Entries = 0;

        if (r < 120) {
            if (d0)
                Ask(Rand(2));
        } else if (r < 300) {
            Advance(Rand(FS_HOLDOFF_MS * 1500));
        } else if (r < 450) {
            if (d0)
                Submit();
        } else if (r < 600) {
            ChainDone();
        } else if (r < 630) {
            d0 = !d0;
            Dstate(d0);
        } else if (r < 660) {
            if (d0)
                Timeout();
        } else if (r < 680) {
            if (d0)
                Fault();
        } else if (r < 690) {
            M.FailAt = 1 + Rand(AT_COUNT - 1);
        } else if (r < 692) {
            M.FailAlways = 1 + Rand(AT_COUNT - 1);
        } else if (r < 700) {
            M.FailAlways = AT_NONE;
        } else if (r < 740) {
            M.TdrAt = 1 + Rand(AT_RELEASE);
        } else if (r < 741) {
            M.PoisonNext = TRUE;
        } else if (r < 760 && M.Poisoned) {
            Restart();
            d0 = TRUE;
            restarts++;
        }
        Invariants("random");
        /* In D0 work waits only for a power-on that has failed, and only until
         * a reset has come for it. */
        if (d0 && M.Queued != 0 && !M.Running)
            CHECK(S.OnRow != 0 && M.Held && M.HeldResets == S.FailResets, "work waits with the GPU off in D0 (%u)", i);
        /* In F0 and D0 the GPU is on unless a power-on failed. */
        if (d0 && S.F == 0 && IoUp(NULL) && !M.Held)
            CHECK(S.On || S.OnRow != 0, "F0 in D0 but off (%u)", i);
    }
    if (fails != before)
        for (ULONG i = 0; i < 16; i++)
            printf("  %s\n", Trail[(Trails + i) % 16]);
    /* Idle in F1 and D0: off a hold-off later. */
    if (M.Poisoned)
        Restart();
    M.FailAt = M.FailAlways = M.TdrAt = AT_NONE;
    Dstate(TRUE);
    Ask(0);
    CHECK(S.On, "at the end: on");
    while (M.Running)
        ChainDone();
    Ask(1);
    Advance((FS_HOLDOFF_MS + FS_RETRY_MS) * 1000);
    CHECK(!S.On && M.Rails, "idle in F1: off");
    Tally();
    printf("random: %u offs, %u ons, %u busy, %u wakes, %u off and %u on failures, %u resets while held, "
           "%u restarts after a lost lease\n",
           Total[0], Total[1], Total[2], Total[3], Total[4], Total[5], Total[6], restarts);
}

int main(void)
{
    TestDescribe();
    TestCycle();
    TestFastPath();
    TestSlow();
    TestOffFailures();
    TestOnFailures();
    TestOnStaysAway();
    TestResetFails();
    TestDstates();
    TestResets();
    TestStop();
    TestRecord();
    TestRandom();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
