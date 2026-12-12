// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/fstate_calc.c on the host, against a model of the
 * adapter: the GPU's power, cores and ready flag, the submission queue
 * (held while the GPU is off), the job manager's chain, and SyncReset. The
 * model does what fstate_mt6789.c's steps do to the adapter and counts
 * every register access made while the GPU is not powered.
 *
 * The sequences: idle, hold-off, off, a submission, on; F0 inside the
 * hold-off; a failure at every step of the off and the on; D3 and D0 in
 * each F-state; a reset inside every step; each request completed once;
 * the record's detail and summary entries. Then a long random run with the
 * invariants checked after every event.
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

enum { AT_NONE, AT_QUIESCE, AT_CORES, AT_POWEROFF, AT_POWERON, AT_INIT, AT_RELEASE, AT_COUNT };
static const char *const AtName[AT_COUNT] = { "none", "quiesce", "cores off", "power off", "power on", "init",
                                              "release" };

typedef struct {
    ULONG Step;
    NTSTATUS St;
    ULONG A, B, C, D;
} ENTRY;

#define MAX_ENTRIES 8192

typedef struct {
    BOOLEAN Powered, Partial, Cores, Ready, Held, Up, Regs;
    BOOLEAN Running, Wake;
    ULONG Queued;               /* submissions with work, the running one included */
    ULONG Ran, Dropped;         /* completed: ran, or without running */
    ULONG Bringups, HeldResets, Tdrs;
    ULONG Violations;
    const char *Violation;
    ULONG FailAt, TdrAt;        /* the next call of this step fails, has a reset inside */
    ULONG Calls[AT_COUNT];
    ULONG64 Now;
    ULONG OnCostUs, OffCostUs;
    BOOLEAN Quiet;
    ULONG Quieted;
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

/* SyncReset: the queue dropped; the GPU brought up again unless held. */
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
    M.Bringups++;
    /* MkGpuBringup: FALSE without power, no register touched. */
    if (!M.Powered) {
        M.Up = FALSE;
        return;
    }
    M.Cores = M.Ready = M.Up = TRUE;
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
    return FALSE;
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
    if (fail)
        return STATUS_IO_TIMEOUT;
    M.Cores = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS IoPowerOff(void *Ctx)
{
    (void)Ctx;
    BOOLEAN fail = Hit(AT_POWEROFF);
    if (M.Ready)
        Violate("power off with the GPU ready");
    if (!M.Powered && !M.Partial)
        return STATUS_SUCCESS;
    M.Now += M.OffCostUs;
    M.Powered = M.Cores = FALSE;
    /* MtPowerOff stops part way: some of it left on. */
    M.Partial = fail;
    return fail ? STATUS_DEVICE_HARDWARE_ERROR : STATUS_SUCCESS;
}

static NTSTATUS IoPowerOn(void *Ctx)
{
    (void)Ctx;
    BOOLEAN fail = Hit(AT_POWERON);
    if (M.Powered)
        return STATUS_SUCCESS;
    M.Now += M.OnCostUs;
    /* MtPowerOn clears what it finds on first, and on a failure turns
     * off what it turned on. */
    M.Partial = FALSE;
    if (fail)
        return STATUS_DEVICE_NOT_READY;
    M.Powered = TRUE;
    M.Cores = FALSE;
    return STATUS_SUCCESS;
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
    if (fail)
        return STATUS_IO_TIMEOUT;
    M.Ready = TRUE;
    return STATUS_SUCCESS;
}

static void IoRelease(void *Ctx, BOOLEAN Lost)
{
    (void)Ctx;
    (void)Hit(AT_RELEASE);
    if (Lost && M.Up)
        Violate("released as lost with the GPU up");
    M.Held = FALSE;
    Kick();
}

static BOOLEAN IoUp(void *Ctx)
{
    (void)Ctx;
    return M.Up && M.Regs;
}

static BOOLEAN IoWaiting(void *Ctx)
{
    (void)Ctx;
    return M.Queued != 0;
}

static void IoLose(void *Ctx)
{
    (void)Ctx;
    M.Up = FALSE;
}

static void IoQuiet(void *Ctx, BOOLEAN On)
{
    (void)Ctx;
    if (M.Quiet == On)
        Violate("quiet set twice");
    M.Quiet = On;
}

static ULONG64 IoNowUs(void *Ctx)
{
    (void)Ctx;
    return M.Now;
}

/* MtRecPut with its quiet filter. */
static void IoRec(void *Ctx, ULONG Step, NTSTATUS St, ULONG A, ULONG B, ULONG C, ULONG D)
{
    (void)Ctx;
    if (M.Quiet && NT_SUCCESS(St)) {
        M.Quieted++;
        return;
    }
    if (M.Entries < MAX_ENTRIES)
        M.Rec[M.Entries++] = (ENTRY){ Step, St, A, B, C, D };
}

static const FS_IO Io = { NULL,      IoQuiesce, IoCoresOff, IoPowerOff, IoPowerOn, IoInit,
                          IoRelease, IoUp,      IoWaiting,  IoLose,     IoQuiet,   IoNowUs,
                          IoRec };

/* ---- the driver's side: the worker, the D-state path ---- */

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
    if (M.Quiet)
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

static void Submit(void)
{
    M.Queued++;
    Kick();
    if (M.Wake)
        Worker(FALSE, 0);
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
    if (M.Wake)
        Worker(FALSE, 0);
}

static void Dstate(BOOLEAN D0)
{
    FsDstate(&S, D0);
    Worker(FALSE, 0);
}

static void Reset(ULONG OnCostUs, BOOLEAN DetailAll)
{
    memset(&M, 0, sizeof(M));
    M.Powered = M.Cores = M.Ready = M.Up = M.Regs = TRUE;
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
    CHECK(S.Held == M.Held, "%s: held %u, the adapter's %u", Where, S.Held, M.Held);
    if (S.On)
        CHECK(M.Powered && M.Ready && !M.Held && !M.Partial, "%s: on but powered %u ready %u held %u partial %u",
              Where, M.Powered, M.Ready, M.Held, M.Partial);
    else
        CHECK(!M.Ready && (M.Held || !M.Up), "%s: off but ready %u held %u up %u", Where, M.Ready, M.Held, M.Up);
    CHECK(M.Powered || (!M.Ready && !M.Cores), "%s: ready %u cores %u without power", Where, M.Ready, M.Cores);
    CHECK(!M.Quiet, "%s: quiet left set", Where);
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
    CHECK(d.Residency[1] == 1300000, "F1 residency %llu, 130 ms in 100 ns", (unsigned long long)d.Residency[1]);
    CHECK(d.PowerUw[0] == 284000 && d.PowerUw[1] == 0, "power %u %u", d.PowerUw[0], d.PowerUw[1]);
    CHECK(d.Node == 0, "node %u", d.Node);
    CHECK(strlen(d.Name) < 40, "the name fits ComponentName[40]");
    CHECK(FsDescribe(1, &d) == STATUS_INVALID_PARAMETER, "component 1");
    CHECK(FsDescribe(0, NULL) == STATUS_INVALID_PARAMETER, "no output");
    CHECK(FsCheck(0, 0) == STATUS_SUCCESS && FsCheck(0, 1) == STATUS_SUCCESS, "F0 and F1");
    CHECK(FsCheck(0, 2) == STATUS_INVALID_PARAMETER, "F2");
    CHECK(FsCheck(1, 0) == STATUS_INVALID_PARAMETER, "component 1");
    /* Residency: the hold-off and the break-even; latency above the
     * fixed delays of a power-on (mt6789-host: 892 us). */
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
    Advance(50000);
    CHECK(S.On && M.Calls[AT_QUIESCE] == 0, "on halfway through the hold-off");
    Advance(50000);
    CHECK(!S.On && !M.Powered && M.Held, "off after the hold-off");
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
        Advance(FS_HOLDOFF_MS * 1000);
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
    Advance(100000);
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
    Advance(30000);
    Ask(0);
    CHECK(S.On && S.Offs == 0 && S.Ons == 0 && Due == FS_FOREVER, "F0 within the hold-off");
    Advance(1000000);
    CHECK(S.On && M.Calls[AT_QUIESCE] == 0, "nothing touched");
    /* F1 again: the hold-off starts from the new F1. */
    Ask(1);
    Advance(99000);
    CHECK(S.On, "on 99 ms into the new hold-off");
    Advance(1000);
    CHECK(!S.On, "off at 100 ms");
    Invariants("fast path");
}

/* A power-on slower than declared. */
static void TestSlow(void)
{
    const ENTRY *e;

    Reset(FS_F1_LATENCY_US + 1000, FALSE);
    Ask(1);
    Advance(FS_HOLDOFF_MS * 1000);
    Ask(0);
    CHECK(S.On && S.Slow == 1, "slow %u", S.Slow);
    e = LastStep(MT_STEP_RPM_SLOW);
    CHECK(e != NULL && e->A == FS_F1_LATENCY_US + 1000 && e->B == FS_F1_LATENCY_US, "the slow entry");
    /* A wake is not an F0: not counted. */
    Ask(1);
    Advance(FS_HOLDOFF_MS * 1000);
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
        Advance(FS_HOLDOFF_MS * 1000);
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
}

static void TestOnFailures(void)
{
    static const ULONG at[] = { AT_POWERON, AT_INIT };

    for (ULONG i = 0; i < ARRAYSIZE(at); i++) {
        for (ULONG why = 0; why < 3; why++) {
            const ENTRY *e;
            ULONG want = why == 0 ? FS_WHY_F0 : why == 1 ? FS_WHY_SUBMIT : FS_WHY_D0;

            Reset(1500, FALSE);
            Ask(1);
            Advance(FS_HOLDOFF_MS * 1000);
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
            CHECK(!S.On && !M.Up && S.OnFails == 1, "%s failed (%u): lost", AtName[at[i]], want);
            CHECK(!M.Powered && !M.Partial && !M.Ready, "%s failed (%u): nothing left on", AtName[at[i]], want);
            CHECK(!M.Held && M.Queued == 0 && M.Dropped >= 2, "%s failed (%u): what waited completed",
                  AtName[at[i]], want);
            e = LastStep(MT_STEP_RPM_ON);
            CHECK(e != NULL && !NT_SUCCESS(e->St) && (e->A & 0xFF) == want &&
                      e->A >> 8 == (at[i] == AT_POWERON ? FS_ON_POWER : FS_ON_INIT),
                  "%s failed (%u): recorded", AtName[at[i]], want);
            Invariants(AtName[at[i]]);
            /* Lost: no more power-ons, submissions complete without running. */
            ULONG ons = M.Calls[AT_POWERON];
            Submit();
            Ask(0);
            Dstate(FALSE);
            Dstate(TRUE);
            CHECK(M.Calls[AT_POWERON] == ons && !M.Powered && M.Ran == 0, "%s failed (%u): stays off",
                  AtName[at[i]], want);
            Invariants(AtName[at[i]]);
        }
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
    CHECK(!S.On && !M.Powered && M.Held && M.Queued == 0, "D3 in F0 forced off");
    Dstate(TRUE);
    CHECK(S.On && M.Powered && M.Ready, "D0 in F0 on");
    Invariants("D3 D0 in F0");

    /* D3 inside F1's hold-off: off; D0 in F1: stays off until F0. */
    Reset(1500, FALSE);
    Ask(1);
    Advance(20000);
    Dstate(FALSE);
    CHECK(!S.On && S.Offs == 1, "D3 in F1 off");
    Advance(FS_HOLDOFF_MS * 1000);
    CHECK(S.Offs == 1 && M.Calls[AT_QUIESCE] == 1, "no second off in D3");
    Dstate(TRUE);
    CHECK(!S.On && M.Calls[AT_POWERON] == 0, "D0 in F1 stays off");
    Ask(0);
    CHECK(S.On, "F0 after D0 on");
    Invariants("D3 D0 in F1");

    /* D3 with the GPU already off: nothing; a wake in D3 waits, and D0 in
     * F1 powers on for the work that waits. */
    Reset(1500, FALSE);
    Ask(1);
    Advance(FS_HOLDOFF_MS * 1000);
    Dstate(FALSE);
    CHECK(S.Offs == 1 && M.Calls[AT_QUIESCE] == 1, "D3 off already");
    M.Queued = 1;
    Kick();
    Worker(FALSE, 0);
    CHECK(!S.On && M.Calls[AT_POWERON] == 0, "a wake in D3 waits");
    Dstate(TRUE);
    CHECK(S.On && M.Running, "D0 in F1 with work waiting: on");
    ChainDone();
    Advance(FS_HOLDOFF_MS * 1000);
    CHECK(!S.On, "off a hold-off after");
    Dstate(FALSE);
    Dstate(TRUE);
    CHECK(!S.On && M.Calls[AT_POWERON] == 1, "D0 in F1 with nothing waiting: off");
    Invariants("D3 off");

    /* D0 in F1 with the GPU on (D3 never came): the hold-off from D0. */
    Reset(1500, FALSE);
    Ask(1);
    Advance(90000);
    Dstate(TRUE);
    Advance(20000);
    CHECK(S.On, "the hold-off restarted at D0");
    Advance(80000);
    CHECK(!S.On, "off a hold-off after D0");
    Invariants("D0 in F1");

    /* The record: D-state transitions always in full. */
    Reset(1500, FALSE);
    for (ULONG i = 0; i < 10; i++) {
        Dstate(FALSE);
        Dstate(TRUE);
    }
    CHECK(CountStep(MT_STEP_RPM_OFF) == 10 && CountStep(MT_STEP_RPM_ON) == 10, "D-states recorded: %u %u",
          CountStep(MT_STEP_RPM_OFF), CountStep(MT_STEP_RPM_ON));
    CHECK(M.Quieted == 0, "nothing left out");
}

/* ---- resets ---- */

static void TestResets(void)
{
    for (ULONG at = AT_QUIESCE; at < AT_COUNT; at++) {
        /* Inside an off. */
        Reset(1500, FALSE);
        Ask(1);
        M.TdrAt = at;
        Advance(FS_HOLDOFF_MS * 1000);
        CHECK(M.Bringups == 0 || at == AT_QUIESCE || at >= AT_POWERON, "reset in %s: no bringup while held",
              AtName[at]);
        Invariants(AtName[at]);
        CHECK(M.Violations == 0, "reset in %s during the off", AtName[at]);

        /* Inside an on, with work waiting. */
        if (S.On) {
            /* The reset came before the off (Quiesce) and was not held. */
            Advance(FS_HOLDOFF_MS * 1000);
        }
        M.TdrAt = at;
        M.Tdrs = M.HeldResets = M.Bringups = 0;
        Submit();
        if (at >= AT_POWERON && at <= AT_RELEASE) {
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
    Advance(FS_HOLDOFF_MS * 1000);
    Tdr();
    CHECK(M.Bringups == 0 && M.HeldResets == 1 && M.Up, "a reset while off");
    Ask(0);
    CHECK(S.On, "on after");
    Invariants("reset while off");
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

static void TestRecord(void)
{
    ULONG offs, ons;

    Reset(1500, FALSE);
    for (ULONG i = 0; i < 100; i++) {
        Ask(1);
        Advance(FS_HOLDOFF_MS * 1000);
        Ask(0);
    }
    CHECK(S.Offs == 100 && S.Ons == 100, "offs %u ons %u", S.Offs, S.Ons);
    offs = CountStep(MT_STEP_RPM_OFF);
    ons = CountStep(MT_STEP_RPM_ON);
    /* 1, 2 in full; then 4, 8, 16, 32, 64. */
    CHECK(offs == 7 && ons == 7, "summary entries: offs %u ons %u", offs, ons);
    CHECK(CountStep(MT_STEP_RPM_OFF | MT_STEP_BEGIN) == FS_DETAIL, "BEGIN entries only for the detailed: %u",
          CountStep(MT_STEP_RPM_OFF | MT_STEP_BEGIN));
    CHECK(M.Quieted > 0, "the rest left out");
    CHECK(M.Entries < 64, "%u entries for 100 cycles", M.Entries);

    /* A failure inside a quiet transition still goes in, and from then on
     * every transition in full. */
    M.FailAt = AT_CORES;
    Ask(1);
    Advance(FS_HOLDOFF_MS * 1000);
    CHECK(LastStep(MT_STEP_RPM_OFF)->St != STATUS_SUCCESS && S.Offs == 101, "the failure recorded");
    ULONG quieted = M.Quieted, begins = CountStep(MT_STEP_RPM_ON | MT_STEP_BEGIN);
    Ask(0);
    CHECK(M.Quieted == quieted && CountStep(MT_STEP_RPM_ON | MT_STEP_BEGIN) == begins + 1, "in full after a failure");

    /* RuntimePowerTrace: all of it. */
    Reset(1500, TRUE);
    for (ULONG i = 0; i < 20; i++) {
        Ask(1);
        Advance(FS_HOLDOFF_MS * 1000);
        Ask(0);
    }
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
static char Trail[16][96];
static ULONG Trails;

static void Note(ULONG I, ULONG R)
{
    snprintf(Trail[Trails++ % 16], sizeof(Trail[0]),
             "%u: r %u F%u on %u held %u up %u pow %u ready %u run %u q %u fail %u tdr %u", I, R, S.F, S.On, M.Held,
             M.Up, M.Powered, M.Ready, M.Running, M.Queued, M.FailAt, M.TdrAt);
}

static ULONG Total[7];

static void Tally(void)
{
    const ULONG v[7] = { S.Offs, S.Ons, S.Busy, S.Wakes, S.OffFails, S.OnFails, M.HeldResets };
    for (ULONG i = 0; i < 7; i++)
        Total[i] += v[i];
}

static void TestRandom(void)
{
    BOOLEAN d0 = TRUE;
    ULONG lost = 0;
    int before = fails;

    Reset(1500, FALSE);
    for (ULONG i = 0; i < 400000 && fails == before; i++) {
        ULONG r = Rand(100);

        Note(i, r);

        if (r < 12) {
            if (d0)
                Ask(Rand(2));
        } else if (r < 30) {
            Advance(Rand(150000));
        } else if (r < 45) {
            if (d0)
                Submit();
        } else if (r < 60) {
            ChainDone();
        } else if (r < 63) {
            d0 = !d0;
            Dstate(d0);
            if (d0 && S.F == 0 && M.Up)
                CHECK(S.On, "D0 in F0 with the GPU up: on (%u)", i);
        } else if (r < 66) {
            if (d0)
                Tdr();
        } else if (r < 67) {
            M.FailAt = 1 + Rand(AT_COUNT - 1);
        } else if (r < 71) {
            M.TdrAt = 1 + Rand(AT_COUNT - 1);
        } else if (r < 73 && !M.Up) {
            /* A start again: the GPU back. */
            if (M.Running || M.Queued)
                continue;
            BOOLEAN complete;
            FsStop(&S, FALSE, 0, 0, &complete);
            Tally();
            M.HeldResets = 0;
            M.Up = M.Powered = M.Cores = M.Ready = TRUE;
            M.Held = M.Partial = FALSE;
            FsStart(&S, &Io, TRUE, FALSE);
            Due = FS_FOREVER;
            d0 = TRUE;
            lost++;
        }
        Invariants("random");
        /* Nothing waits on a GPU that could be on. */
        if (d0 && M.Up && M.Queued != 0 && !M.Running)
            CHECK(!M.Held && M.Ready, "work waits with the GPU off in D0 (%u)", i);
        /* In F0 and D0 the GPU is on unless lost. */
        if (d0 && S.F == 0 && M.Up)
            CHECK(S.On, "F0 in D0 but off (%u)", i);
    }
    if (fails != before)
        for (ULONG i = 0; i < 16; i++)
            printf("  %s\n", Trail[(Trails + i) % 16]);
    /* Idle in F1 and D0: off a hold-off later. */
    if (!M.Up) {
        M.Up = M.Powered = M.Cores = M.Ready = TRUE;
        M.Held = M.Partial = FALSE;
        FsStart(&S, &Io, TRUE, FALSE);
        Due = FS_FOREVER;
    }
    if (!d0)
        Dstate(TRUE);
    while (M.Running)
        ChainDone();
    M.Queued = 0;
    M.FailAt = M.TdrAt = AT_NONE;
    Ask(1);
    Advance((FS_HOLDOFF_MS + FS_RETRY_MS) * 1000);
    CHECK(!S.On || !M.Up, "idle in F1: off");
    Tally();
    printf("random: %u offs, %u ons, %u busy, %u wakes, %u off and %u on failures, %u resets while held, "
           "%u restarts after a loss\n",
           Total[0], Total[1], Total[2], Total[3], Total[4], Total[5], Total[6], lost);
}

int main(void)
{
    TestDescribe();
    TestCycle();
    TestFastPath();
    TestSlow();
    TestOffFailures();
    TestOnFailures();
    TestDstates();
    TestResets();
    TestStop();
    TestRecord();
    TestRandom();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
