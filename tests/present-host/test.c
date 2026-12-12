/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Blt presents in queue order (drivers/maliwddm/present_calc.h) on the
 * host. The model below is command.c's node-0 queue cut down to what
 * decides the order: Kick's walk of the head, FinishPreempt, the reset,
 * the GPU going down, and the copy thread's take and end of a present.
 * Each event is logged; the checks read the log.
 *
 * What must hold:
 *  - a present is carried out once every chain submitted before it has
 *    ended, and not before;
 *  - it does not wait for anything submitted after it, and no chain
 *    submitted after it starts while it is carried out;
 *  - fences complete in submission order, a present's after its end;
 *  - a present being carried out is never handed back to a preemption,
 *    nor is the request answered meanwhile; one not yet started may be;
 *  - after a reset, the end of a present taken before it completes
 *    nothing;
 *  - with the GPU down, chains are dropped and presents still carried out.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/maliwddm/present_calc.h"

static int checks, fails;
#define CHECK(c, ...)                                                    \
    do {                                                                 \
        checks++;                                                        \
        if (!(c)) {                                                      \
            fails++;                                                     \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                  \
            printf(__VA_ARGS__);                                         \
            printf("\n");                                                \
        }                                                                \
    } while (0)

/* ---- the model ---- */

#define DEPTH 16
#define MAXF 4096

enum { EV_SUBMIT, EV_START, EV_END, EV_BEGIN, EV_DONE, EV_COMPLETE, EV_BACK, EV_ANSWER, EV_RESET };

typedef struct {
    unsigned fence, count, next, ps;
} SUB;

static SUB q[DEPTH];
static unsigned qhead, qcount, nextfence, gen;
static int running, gpu_up, wake;
static int preempt, slice;
static unsigned preempt_fence;
/* The copy thread: what it took, and whether it looks again (after an end). */
static int taken, again;
static unsigned taken_fence, taken_gen;

/* The log. */
static struct {
    int ev;
    unsigned fence, gen;
} ev[1 << 20];
static unsigned nev;

/* Per fence: chains, whether it has a present, and what happened. */
static struct {
    unsigned chains, present, gen;
    int submitted, completed, back, begun, done, started_chains;
} f[MAXF];

static void log_ev(int e, unsigned fence)
{
    if (nev < sizeof(ev) / sizeof(ev[0])) {
        ev[nev].ev = e;
        ev[nev].fence = fence;
        ev[nev].gen = gen;
        nev++;
    }
}

static void reset_model(void)
{
    memset(q, 0, sizeof(q));
    memset(f, 0, sizeof(f));
    qhead = qcount = 0;
    nextfence = 1;
    gen = 0;
    running = wake = preempt = taken = again = 0;
    gpu_up = 1;
    slice = 1;
    nev = 0;
}

static void finish_preempt(void)
{
    while (qcount != 0) {
        SUB *s = &q[qhead];
        if ((int)(s->fence - preempt_fence) >= 0)
            break;
        CHECK(s->ps != MW_PS_HANDED && s->ps != MW_PS_RUNNING,
              "fence %u handed back while its present is being carried out", s->fence);
        f[s->fence].back = 1;
        log_ev(EV_BACK, s->fence);
        qhead = (qhead + 1) % DEPTH;
        qcount--;
    }
    log_ev(EV_ANSWER, preempt_fence);
    preempt = 0;
}

/* command.c Kick, with what does not decide the order left out. */
static void kick(void)
{
    int held = 0;

    while (!running && qcount != 0) {
        SUB *s = &q[qhead];
        unsigned next = MwHeadNext(gpu_up && s->next < s->count, s->ps);

        if (next == MW_HEAD_PRESENT) {
            s->ps = MW_PS_HANDED;
            s->next = s->count;
            wake = 1;
        }
        if (next == MW_HEAD_PRESENT || next == MW_HEAD_HOLD) {
            held = 1;
            break;
        }
        if (next == MW_HEAD_COMPLETE) {
            f[s->fence].completed = 1;
            log_ev(EV_COMPLETE, s->fence);
            qhead = (qhead + 1) % DEPTH;
            qcount--;
            continue;
        }
        if (preempt && slice) {
            finish_preempt();
            continue;
        }
        s->next++;
        running = 1;
        f[s->fence].started_chains++;
        log_ev(EV_START, s->fence);
    }
    if (!running && !held && preempt)
        finish_preempt();
}

static int submit(unsigned chains, int present)
{
    SUB *s;

    if (qcount == DEPTH || nextfence >= MAXF)
        return 0;
    s = &q[(qhead + qcount) % DEPTH];
    memset(s, 0, sizeof(*s));
    s->fence = nextfence++;
    s->count = chains;
    s->ps = present ? MW_PS_WAITING : MW_PS_NONE;
    f[s->fence].chains = chains;
    f[s->fence].present = (unsigned)present;
    f[s->fence].gen = gen;
    f[s->fence].submitted = 1;
    qcount++;
    log_ev(EV_SUBMIT, s->fence);
    kick();
    return 1;
}

/* The running chain ends (done or failed). */
static void chain_end(int failed)
{
    if (!running)
        return;
    running = 0;
    log_ev(EV_END, q[qhead].fence);
    if (failed)
        q[qhead].next = q[qhead].count;
    kick();
}

/* MwCommandGpuStop under a chain, then Reap: failed, the rest dropped. */
static void gpu_down(void)
{
    gpu_up = 0;
    chain_end(1);
    kick();
}

static void gpu_on(void)
{
    gpu_up = 1;
    kick();
}

static void preempt_request(unsigned fence)
{
    preempt = 1;
    preempt_fence = fence;
    if (!running)
        kick();
}

/* SyncReset. */
static void reset(void)
{
    running = 0;
    qhead = qcount = 0;
    preempt = 0;
    gen++;
    log_ev(EV_RESET, 0);
}

/* The copy thread: SyncPresentTake ... SyncPresentEnd. It takes when
 * woken (the event stays set while it is busy) and again straight after
 * each end (PresentsInOrder's loop). */
static int worker_take(void)
{
    if (taken || (!wake && !again))
        return 0;
    wake = again = 0;
    if (qcount == 0)
        return 0;
    if (!MwPresentTake(&q[qhead].ps))
        return 0;
    taken = 1;
    taken_fence = q[qhead].fence;
    taken_gen = gen;
    f[taken_fence].begun = 1;
    log_ev(EV_BEGIN, taken_fence);
    return 1;
}

static void worker_end(void)
{
    SUB *s = &q[qhead];

    if (!taken)
        return;
    taken = 0;
    again = 1;
    f[taken_fence].done = 1;
    log_ev(EV_DONE, taken_fence);
    if (MwPresentEnd(qcount != 0 && gen == taken_gen && s->fence == taken_fence, &s->ps))
        kick();
}

static void worker_all(void)
{
    while (worker_take())
        worker_end();
}

/* ---- checks on the log ---- */

static void check_log(const char *what)
{
    unsigned last_complete = 0, g = 0;
    int bad_order = 0, bad_begin = 0, bad_during = 0, bad_complete = 0;
    /* fence being carried out, 0 none */
    unsigned in_present = 0;

    for (unsigned i = 0; i < nev; i++) {
        unsigned fe = ev[i].fence;

        switch (ev[i].ev) {
        case EV_RESET:
            g++;
            last_complete = 0;
            in_present = 0;
            break;
        case EV_COMPLETE:
            if (last_complete != 0 && fe <= last_complete)
                bad_order++;
            last_complete = fe;
            /* a present's fence after its end, in the same generation */
            if (f[fe].present) {
                int ended = 0;
                for (unsigned j = 0; j < i; j++)
                    if (ev[j].ev == EV_DONE && ev[j].fence == fe && ev[j].gen == ev[i].gen)
                        ended = 1;
                if (!ended)
                    bad_complete++;
            }
            break;
        case EV_BEGIN:
            /* Every earlier fence of this generation, submitted before and
             * not handed back, has completed. */
            for (unsigned j = 0; j < i; j++) {
                unsigned e2 = ev[j].fence;
                if (ev[j].ev != EV_SUBMIT || ev[j].gen != ev[i].gen || e2 >= fe)
                    continue;
                int ok = 0;
                for (unsigned k = j; k < i; k++)
                    if ((ev[k].ev == EV_COMPLETE || ev[k].ev == EV_BACK) && ev[k].fence == e2 &&
                        ev[k].gen == ev[i].gen)
                        ok = 1;
                if (!ok)
                    bad_begin++;
            }
            in_present = fe;
            break;
        case EV_DONE:
            if (in_present == fe)
                in_present = 0;
            break;
        case EV_START:
            if (in_present != 0)
                bad_during++;
            break;
        case EV_ANSWER:
            if (in_present != 0)
                bad_during++;
            break;
        default:
            break;
        }
    }
    (void)g;
    CHECK(bad_order == 0, "%s: fences out of order %d times", what, bad_order);
    CHECK(bad_begin == 0, "%s: a present carried out before %d earlier fences", what, bad_begin);
    CHECK(bad_during == 0, "%s: %d chains started or answers given while a present was carried out", what,
          bad_during);
    CHECK(bad_complete == 0, "%s: %d present fences completed before the present", what, bad_complete);
}

/* ---- scenarios ---- */

static void first_index(int e, unsigned fence, unsigned *out)
{
    *out = 0xFFFFFFFFu;
    for (unsigned i = 0; i < nev; i++)
        if (ev[i].ev == e && ev[i].fence == fence) {
            *out = i;
            return;
        }
}

/* Chains, a present, more chains: the present after the first, before the
 * second, which waits for it. */
static void in_order(void)
{
    unsigned b, e, s3, c2, c3;

    reset_model();
    submit(2, 0);           /* 1 */
    submit(0, 1);           /* 2: the present */
    submit(3, 0);           /* 3 */
    CHECK(running && !wake && !f[2].begun, "the present waits for fence 1's chains");
    chain_end(0);
    CHECK(running && !wake, "and for its second chain");
    chain_end(0);
    CHECK(!running && wake && f[1].completed && !f[2].completed && f[3].started_chains == 0,
          "fence 1 done: the present is handed over, fence 3 waits");
    CHECK(worker_take() && f[2].begun, "the copy thread takes it");
    CHECK(!running && f[3].started_chains == 0, "nothing starts while it is carried out");
    submit(1, 0);           /* 4, while it is carried out */
    CHECK(!running, "nor after a new submission");
    worker_end();
    CHECK(f[2].completed && running && f[3].started_chains == 1, "its fence completes, then fence 3 starts");
    while (running)
        chain_end(0);
    CHECK(f[3].completed && f[4].completed && qcount == 0, "the rest completes");
    first_index(EV_BEGIN, 2, &b);
    first_index(EV_DONE, 2, &e);
    first_index(EV_START, 3, &s3);
    first_index(EV_COMPLETE, 2, &c2);
    first_index(EV_COMPLETE, 3, &c3);
    CHECK(b < e && e < c2 && c2 < s3 && s3 < c3, "begin %u, end %u, its fence %u, fence 3 starts %u, completes %u", b,
          e, c2, s3, c3);
    check_log("in order");
}

/* A present on an idle GPU, with later work queued: carried out at once. */
static void not_held_by_later(void)
{
    reset_model();
    submit(0, 1);           /* 1 */
    CHECK(wake, "an idle queue hands it over at once");
    submit(4, 0);           /* 2 */
    submit(0, 1);           /* 3 */
    CHECK(!running && f[2].started_chains == 0, "later chains wait behind it");
    CHECK(worker_take() && f[1].begun && !f[2].completed, "carried out without waiting for fence 2");
    worker_end();
    CHECK(f[1].completed && running, "fence 2 starts after it");
    for (int i = 0; i < 4; i++)
        chain_end(0);
    CHECK(f[2].completed && wake && !f[3].completed, "the second present after fence 2");
    worker_all();
    CHECK(f[3].completed && qcount == 0, "and completes");
    check_log("not held by later");
}

/* Two presents back to back: one at a time, in order. */
static void back_to_back(void)
{
    reset_model();
    submit(1, 0);
    submit(0, 1);
    submit(0, 1);
    chain_end(0);
    CHECK(worker_take() && f[2].begun && !f[3].begun, "the first present");
    CHECK(!worker_take(), "the second is not taken while the first is carried out");
    worker_end();
    CHECK(f[2].completed && wake && q[qhead].fence == 3, "then the second is handed over");
    worker_all();
    CHECK(f[3].completed, "and completes");
    check_log("back to back");
}

/* Preemption: a present handed over holds the answer; one queued behind
 * a chain is handed back with it. */
static void preemption(void)
{
    reset_model();
    submit(0, 1);           /* 1, handed over at once */
    submit(2, 0);           /* 2 */
    CHECK(worker_take(), "the present is taken");
    preempt_request(3);
    CHECK(preempt && !f[1].back, "no answer while it is carried out");
    worker_end();
    CHECK(f[1].completed && !preempt && f[2].back, "after it: the answer, fence 2 handed back");

    reset_model();
    submit(2, 0);           /* 1 */
    submit(0, 1);           /* 2 */
    preempt_request(3);
    chain_end(0);           /* stops at the boundary */
    CHECK(!preempt && f[1].back && f[2].back && !f[2].begun, "a present not yet reached goes back with it");
    CHECK(submit(0, 1) && wake, "the scheduler's resubmission is carried out");
    worker_all();
    CHECK(f[3].completed, "and completes");
    check_log("preemption");
}

/* A reset while a present is carried out: its end completes nothing. */
static void reset_under_present(void)
{
    reset_model();
    submit(0, 1);           /* 1 */
    CHECK(worker_take(), "taken");
    reset();
    submit(1, 0);           /* 2 */
    CHECK(running, "work after the reset runs");
    worker_end();
    CHECK(!f[1].completed && f[2].started_chains == 1 && !f[2].completed, "the old present's end completes nothing");
    chain_end(0);
    CHECK(f[2].completed, "the new work completes");

    /* a new present already at the head when the old one ends */
    reset_model();
    submit(0, 1);           /* 1 */
    CHECK(worker_take(), "taken");
    reset();
    submit(0, 1);           /* 2, handed over */
    worker_end();           /* the old one */
    CHECK(!f[1].completed && !f[2].completed && q[qhead].ps == MW_PS_HANDED, "the new one is still to do");
    worker_all();
    CHECK(f[2].completed && f[2].begun, "and is done");
    check_log("reset");
}

/* The GPU down: chains dropped, presents still carried out, in order. */
static void gpu_down_presents(void)
{
    reset_model();
    submit(3, 0);           /* 1 */
    submit(0, 1);           /* 2 */
    submit(2, 0);           /* 3 */
    submit(0, 1);           /* 4 */
    gpu_down();
    CHECK(f[1].completed && wake && !f[3].completed, "fence 1 dropped, the present handed over");
    worker_all();
    CHECK(f[2].completed && f[3].completed && f[4].completed && f[3].started_chains == 0,
          "fence 3 dropped after it, the second present done");
    gpu_on();
    submit(1, 0);
    CHECK(running, "work runs again");
    chain_end(0);
    check_log("GPU down");
}

/* Everything at random: submissions, chain ends and faults, the copy
 * thread late or early, preemption, resets, the GPU going down. */
static void random_runs(void)
{
    unsigned seed = 12345;
    unsigned presents = 0;

    for (int run = 0; run < 400; run++) {
        reset_model();
        slice = run & 1;
        for (int step = 0; step < 3000 && nextfence < MAXF - 8; step++) {
            seed = seed * 1103515245u + 12345u;
            unsigned r = (seed >> 16) % 100;
            if (r < 30)
                submit((seed >> 8) % 4, ((seed >> 4) & 3) == 0);
            else if (r < 55)
                chain_end(((seed >> 6) % 50) == 0);
            else if (r < 70)
                (void)worker_take();
            else if (r < 85)
                worker_end();
            else if (r < 88)
                preempt_request(nextfence);
            else if (r < 89 && ((seed >> 3) % 8) == 0)
                reset();
            else if (r < 90)
                gpu_down();
            else if (r < 93)
                gpu_on();
        }
        /* Drain: the GPU up, chains end, the copy thread serves. */
        gpu_on();
        for (int i = 0; i < 100000 && (qcount != 0 || taken); i++) {
            if (running)
                chain_end(0);
            worker_take();
            worker_end();
            if (!running && qcount != 0 && !wake && !taken)
                kick();
        }
        CHECK(qcount == 0 && !taken && !running, "run %d did not drain: %u queued", run, qcount);
        /* Every submission completed, went back, or was cut by a reset;
         * every present that completed was carried out. */
        for (unsigned fe = 1; fe < nextfence; fe++) {
            int cut = f[fe].gen != gen;
            CHECK(f[fe].completed || f[fe].back || cut, "run %d: fence %u lost", run, fe);
            CHECK(!f[fe].completed || !f[fe].present || f[fe].done, "run %d: present %u completed undone", run,
                  fe);
            if (f[fe].present && f[fe].done)
                presents++;
        }
        check_log("random");
    }
    CHECK(presents > 1000, "only %u presents carried out", presents);
    printf("random: %u presents carried out\n", presents);
}

static void decisions(void)
{
    CHECK(MwHeadNext(1, MW_PS_WAITING) == MW_HEAD_START, "chains first");
    CHECK(MwHeadNext(0, MW_PS_NONE) == MW_HEAD_COMPLETE, "no present: complete");
    CHECK(MwHeadNext(0, MW_PS_WAITING) == MW_HEAD_PRESENT, "a waiting present: hand over");
    CHECK(MwHeadNext(0, MW_PS_HANDED) == MW_HEAD_HOLD && MwHeadNext(0, MW_PS_RUNNING) == MW_HEAD_HOLD,
          "handed or running: hold");
    CHECK(MwHeadNext(1, MW_PS_HANDED) == MW_HEAD_HOLD && MwHeadNext(1, MW_PS_RUNNING) == MW_HEAD_HOLD,
          "handed or running: hold, even with chains and the GPU back");
    CHECK(MwHeadNext(0, MW_PS_DONE) == MW_HEAD_COMPLETE, "done: complete");
    unsigned st = MW_PS_WAITING;
    CHECK(!MwPresentTake(&st) && st == MW_PS_WAITING, "not handed: not taken");
    st = MW_PS_HANDED;
    CHECK(MwPresentTake(&st) && st == MW_PS_RUNNING && !MwPresentTake(&st), "taken once");
    CHECK(!MwPresentEnd(0, &st) && st == MW_PS_RUNNING, "not the head: nothing");
    CHECK(MwPresentEnd(1, &st) && st == MW_PS_DONE && !MwPresentEnd(1, &st), "ended once");
}

int main(void)
{
    decisions();
    in_order();
    not_held_by_later();
    back_to_back();
    preemption();
    reset_under_present();
    gpu_down_presents();
    random_runs();
    printf("%d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
    return fails != 0;
}
