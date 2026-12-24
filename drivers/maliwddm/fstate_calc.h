/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The GPU's runtime power for maliwddm (WDDM runtime power management,
 * F-states), as a state machine that makes no WDK call: tests/fstate-host
 * runs it against a model of the adapter, fstate_mt6789.c gives it the
 * adapter's steps (FS_IO), its worker thread and the DDIs.
 * docs/MT6789-RUNTIME-POWER.md has the design and the source of each number.
 *
 * Target 0 has its own monitor component. Its child power callback owns
 * the backlight. Only engine node 0 (the job manager) uses the worker:
 * F0 the GPU powered,
 * F1 the GPU off. dxgkrnl sees the node's submissions and completions and
 * decides when the component is idle; PoFx then asks for F1, and for F0
 * again before the node is used. Both are answered from a worker thread at
 * PASSIVE_LEVEL, because SPM0's MFG lease works only there and the DDI may
 * come at DISPATCH_LEVEL (DriverCompletesFStateTransition).
 *
 *   F1    completed at once. The GPU stays on until the component has been
 *         in F1 for FS_HOLDOFF_MS, as the stock driver leaves it on after
 *         its last job. Then: the GPU marked not ready and submissions held,
 *         inside the interrupt's lock and the MMU lock, refused if anything
 *         of the GPU's runs or waits; its caches cleaned and its cores down;
 *         MFG0..3 and the clocks off (MtPowerOff, through the lease). Both
 *         rails stay on, so that F0 needs nothing of the PMIC.
 *   F0    with the GPU still on, completed at once; otherwise the power-on
 *         (MtPowerOn) and MkGpuInit first, then the held submissions go.
 *   D3    the same off and the rails with it, without the refusal (dxgkrnl
 *         has the node idle); from F1 the rails alone.
 *   D0    the GPU on again if the component is in F0 or work is queued
 *         (dxgkrnl has none at D3, but a submission held there would
 *         otherwise wait for an F0); in F1 it stays off until PoFx asks for
 *         F0 or a submission comes.
 *
 * A submission that finds the GPU off is held, not completed, and the
 * worker powers the GPU on for it (FS_WHY_SUBMIT) if it still waits then: a
 * preemption is answered without the GPU, and a reset empties the queue.
 * dxgkrnl is expected to ask for F0 first, and the record says when it did
 * not.
 *
 * A power-on or MkGpuInit that fails leaves the GPU off (MtPowerOn turns
 * off what it turned on; after MkGpuInit the cores and the domains are
 * taken down here), and every later use tries again, as the stock kbase
 * does (mali_kbase_config_mt6789.c pm_callback_power_on_nolock: "GPU fail to
 * power on", and the next power-on asks again). What waits goes on waiting,
 * so one refusal costs a retry and no frame. If a reset had to come for it
 * and the next power-on fails too, or the lease is gone (Up FALSE), what
 * waits completes without running, and so does what comes until an F0 or D0
 * gets the GPU back: no timeout after timeout. A reset that does not bring
 * the GPU back (FsLost) takes its power off, and the next use starts it from
 * there. An off that fails part way leaves the GPU off as far as MtPowerOff
 * got; the next power-on surveys the registers and clears what is left
 * first.
 */
#pragma once
#include "mt6789.h"

#define FS_COMPONENTS           2u
#define FS_PANEL                1u      /* internal panel on VidPN target 0 */
#define FS_PANEL_TARGET         0u
#define FS_PANEL_NAME           "T70 internal panel"
#define FS_PANEL_POWER_UW       0xFFFFFFFFu /* PO_FX_UNKNOWN_POWER */
#define FS_GPU                  0u      /* engine node 0 */
#define FS_STATES               2u      /* F0, F1 */

/* The numbers dxgkrnl and PoFx are given (docs/MT6789-RUNTIME-POWER.md). */
#define FS_F1_LATENCY_US        5000u   /* F1 to F0 with the GPU off */
#define FS_HOLDOFF_MS           10u     /* F1 this long before the GPU goes off */
#define FS_BREAKEVEN_MS         30u     /* off this long pays for one off and on */
#define FS_F1_RESIDENCY_MS      (FS_HOLDOFF_MS + FS_BREAKEVEN_MS)
#define FS_F0_POWER_UW          284000u /* the stock power model at 390 MHz, 675 mV */
#define FS_NAME                 "Mali-G57 MC2 job manager"

#define FS_RETRY_MS             10u     /* an off put back (work in flight) is tried again */
#define FS_DETAIL               2u      /* so many offs and ons go in full, at a start and after a first failure */
#define FS_FOREVER              0xFFFFFFFFu

/* Why the GPU's power changes (the record's RPM_OFF and RPM_ON). */
enum {
    FS_WHY_F1 = 1,              /* F1, and the hold-off over */
    FS_WHY_D3,                  /* the adapter leaving D0 */
    FS_WHY_F0,                  /* PoFx asked for F0 */
    FS_WHY_D0,                  /* the adapter back in D0, the component in F0 */
    FS_WHY_SUBMIT,              /* a submission found the GPU off */
    FS_WHY_RESET,               /* a reset did not bring the GPU back */
};

/* The step of a power-on that failed (RPM_ON's A, bits 8..15). */
enum { FS_ON_OK, FS_ON_POWER, FS_ON_INIT };
#define FS_ON_LOST              0x10000u        /* and what waited was let go (RPM_ON's A) */

/* What the record takes of a transition's steps: all, what fails, nothing. */
enum { FS_REC_ALL, FS_REC_FAILED, FS_REC_NONE };

/* What dxgkrnl is told of a component (DXGK_POWER_RUNTIME_COMPONENT). */
typedef struct _FS_DESC {
    ULONG States;
    ULONG64 Latency[FS_STATES];         /* 100 ns units, F0 0 */
    ULONG64 Residency[FS_STATES];       /* 100 ns units, F0 0 */
    ULONG PowerUw[FS_STATES];           /* F0 not 0 */
    ULONG Node;
    const char *Name;
} FS_DESC;

/* STATUS_INVALID_PARAMETER for a component this adapter does not have. */
NTSTATUS FsDescribe(ULONG Component, FS_DESC *D);

typedef struct _FS_IO {
    void *Ctx;
    /* Inside the interrupt's lock and MmuLock: with no chain running and
     * nothing queued (or Force), the GPU marked not ready (its interrupts
     * masked) and submissions held: TRUE. Otherwise nothing is changed and
     * Running and Queued say why. */
    BOOLEAN (*Quiesce)(void *Ctx, BOOLEAN Force, ULONG *Running, ULONG *Queued);
    NTSTATUS (*CoresOff)(void *Ctx);    /* MkGpuCoresOff */
    NTSTATUS (*PowerOff)(void *Ctx, BOOLEAN KeepRails); /* MFG0..3, clocks; else rails too */
    NTSTATUS (*PowerOn)(void *Ctx);     /* rails, MFG0..3, clocks (lease taken if not yet) */
    NTSTATUS (*Init)(void *Ctx);        /* MkGpuInit: reset, cores, address space, ready */
    /* Inside the interrupt's lock: submissions no longer held and the queue
     * started again. Lost: the GPU is gone, what waits completes without
     * running. */
    void (*Release)(void *Ctx, BOOLEAN Lost);
    BOOLEAN (*Up)(void *Ctx);           /* started with a GPU, and the lease holds: it can be powered on */
    BOOLEAN (*Waiting)(void *Ctx);      /* submissions queued */
    ULONG (*Resets)(void *Ctx);         /* resets so far that found submissions held */
    /* Of this thread's entries the record takes FS_REC_* from here on. */
    void (*Quiet)(void *Ctx, ULONG Level);
    ULONG64 (*NowUs)(void *Ctx);
    void (*Rec)(void *Ctx, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D);
} FS_IO;

typedef struct _FS {
    FS_IO Io;
    BOOLEAN On;                 /* the GPU's power is on */
    BOOLEAN Held;               /* submissions held: off, or on its way on */
    BOOLEAN D0;                 /* the adapter in D0 */
    BOOLEAN DetailAll;          /* every transition in full (RuntimePowerTrace) */
    ULONG Full[2];              /* transitions still to go in full: between uses; D3 and D0 */
    ULONG OffRow, OnRow;        /* offs and ons that failed, in a row */
    ULONG FailResets;           /* Resets when the first on of OnRow failed */
    ULONG F;                    /* FS_GPU's F-state, as last completed */
    ULONG64 IdleSince;          /* us: F1 completed, or the last wake in F1 */
    ULONG Requests, Offs, Ons, Busy, Wakes, OffFails, OnFails, Slow;
    ULONG LastOnUs, MaxOnUs, LastOffUs, MaxOffUs;
} FS;

/* The adapter started: On, the GPU powered by StartDevice. */
void FsStart(FS *S, const FS_IO *Io, BOOLEAN On, BOOLEAN DetailAll);

/* Any IRQL: STATUS_INVALID_PARAMETER for a request no component has. */
NTSTATUS FsCheck(ULONG Component, ULONG F);

/* The worker, PASSIVE_LEVEL, serialised with FsDstate and FsStop. Asked:
 * a request for Want, made at AskedUs; Wake: a submission waits for the
 * GPU. *Complete: DxgkCbCompleteFStateTransition is due for FS_GPU.
 * Returns the ms after which to run again with nothing new, FS_FOREVER for
 * none. */
ULONG FsRun(FS *S, BOOLEAN Asked, ULONG Want, ULONG64 AskedUs, BOOLEAN Wake, BOOLEAN *Complete);

/* SetPowerState on the adapter, PASSIVE_LEVEL. */
void FsDstate(FS *S, BOOLEAN D0);

/* The same: a reset ended without a usable GPU. */
void FsLost(FS *S);

/* The adapter stopping: a request not yet run is completed (*Complete) so
 * that dxgkrnl does not wait for it; the GPU is left to the stop. Quieted:
 * the record's entries left out, for the last entry. */
void FsStop(FS *S, BOOLEAN Asked, ULONG Want, ULONG Quieted, BOOLEAN *Complete);
