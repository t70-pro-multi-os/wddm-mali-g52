// SPDX-License-Identifier: GPL-2.0
/*
 * A Mali-G52 (or G57) small enough to check malikm against: the registers
 * the driver touches, an MMU that walks the driver's tables for AS0 in the
 * format AS0's registers name (Mali LPAE, or AArch64 4 KiB with a 48-bit
 * input address) as the hardware would, and faults where it would; core
 * power on and off; and a job manager that
 * runs WRITE_VALUE jobs, and fragment jobs of a given number of tiles that
 * can be soft-stopped part way and resumed from JS_TAIL. Physical addresses are host addresses.
 */
#include <stdio.h>
#include <errno.h>
#include <time.h>
#include "mock/ntddk.h"
#include "../../drivers/malikm/malikm.h"
#include "sim.h"

ULONG sim_regs[0x20000 / 4];
struct sim_stats sim;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t held = PTHREAD_COND_INITIALIZER;
static int hold, holding;
static ULONG job_raw, mmu_raw, gpu_raw;
static int as_locked, as_active;
static ULONG64 reset_at;                       /* 0: none under way */
ULONG sim_cfg[4];
int sim_reset_ms[2], sim_as_stuck;
BOOLEAN *sim_ready;
ULONG sim_tile_budget;
int sim_cycle_on;
ULONG64 sim_ts, sim_ts_step = 1;

/* A slot's chain while it is on the "GPU". A chain runs synchronously when
 * it is started, except a fragment job given more tiles than sim_tile_budget:
 * it stays active, part done, until sim_run() gives it more or a stop
 * arrives, which is how a long job and a stop meeting it are modelled. A
 * WRITE_VALUE job started under sim_hold() waits in the start until
 * sim_release(). */
static struct {
    int active;
    ULONG64 jc;                                /* the job being run */
    ULONG tile;                                /* its next tile */
    int flag;                                  /* JOB_CHAIN_FLAG it was started with */
} slot_state[3];

#define R(o) sim_regs[(o) / 4]

void sim_reset(void)
{
    memset(sim_regs, 0, sizeof(sim_regs));
    memset(&sim, 0, sizeof(sim));
    job_raw = mmu_raw = gpu_raw = 0;
    memset(slot_state, 0, sizeof(slot_state));
    sim_tile_budget = 0;
    sim_cycle_on = 0;
    sim_ts = 0;
    sim_ts_step = 1;
    as_locked = as_active = sim_as_stuck = 0;
    reset_at = 0;
    sim_reset_ms[0] = sim_reset_ms[1] = 0;
    sim_ready = NULL;
    sim_cfg[0] = 0x10;                         /* made up, to see what the driver keeps */
    sim_cfg[1] = 0x400;
    sim_cfg[2] = 0x7;
    sim_cfg[3] = 0xFFFFFFFF;
#ifndef SIM_GPU_ID
#define SIM_GPU_ID 0x74021000u  /* Mali-G52 r1p0 (RK3576); the G57 build sets 0x90930010 */
#endif
    R(GPU_ID) = SIM_GPU_ID;
    R(GPU_L2_FEATURES) = 0x07120206;
    R(GPU_CORE_FEATURES) = 0x2;
    R(GPU_TILER_FEATURES) = 0x209;
    R(GPU_MEM_FEATURES) = 0x1;
#ifndef SIM_MMU_FEATURES
#define SIM_MMU_FEATURES 0x2823u    /* 35 VA bits, 40 PA bits; the G57 build: 0x2830 */
#endif
    R(GPU_MMU_FEATURES) = SIM_MMU_FEATURES;
    R(GPU_AS_PRESENT) = 0xff;
    R(GPU_JS_PRESENT) = 0x7;
    R(GPU_SHADER_PRESENT_LO) = 0x7;
    R(GPU_TILER_PRESENT_LO) = 0x1;
    R(GPU_L2_PRESENT_LO) = 0x1;
}

/* RK3576: the values above, read on the board at M3. RK3566:
 * the Mali-G52 1-Core-2EE of mainline's rk356x node (810028668c6d), one
 * shader core and one L2. Its GPU_ID is 0x7402 r1p0 (Mesa's "G52 r1"),
 * as Panfrost read it on the TaishanPi 1M (2026-12-13); every other
 * register is taken as the RK3576's. */
void sim_reset_soc(ULONG soc)
{
    sim_reset();
    if (soc == MK_SOC_RK3566)
        R(GPU_SHADER_PRESENT_LO) = 0x1;
}

/* Walk AS0. Returns the host address, or NULL with the fault recorded. */
/* AS0's format: TRANSCFG's address mode, 0 legacy (Mali LPAE, TRANSTAB's
 * low bits table mode 3) or 6 (AArch64 4 KiB, TRANSTAB only the address).
 * An AArch64 walk starts at level 0 only for a 48-bit input address
 * (INA_BITS 7); anything else is a configuration this walker refuses. */
void *sim_translate(ULONG64 va, int write, ULONG64 *leaf)
{
    ULONG64 t = ((ULONG64)R(AS0 + AS_TRANSTAB_HI) << 32) | R(AS0 + AS_TRANSTAB_LO);
    ULONG cfg = R(AS0 + AS_TRANSCFG_LO);
    ULONG64 memattr = ((ULONG64)R(AS0 + AS_MEMATTR_HI) << 32) | R(AS0 + AS_MEMATTR_LO);
    int a64;

    if ((cfg & 0xF) == 6 && ((cfg >> 6) & 0x1F) == 7 && (t & 0xFFF) == 0)
        a64 = 1;
    else if (cfg == 0 && (t & 3) == 3)
        a64 = 0;
    else
        return NULL;                           /* not a mode this walker knows */
    ULONG64 *table = (ULONG64 *)(uintptr_t)(t & 0xFFFFFFFFF000ull);
    for (int lvl = 0; lvl < 4; lvl++) {
        ULONG64 e = table[(va >> (39 - 9 * lvl)) & 511];
        if (lvl < 3) {
            if ((e & 3) != 3)
                return NULL;
            table = (ULONG64 *)(uintptr_t)(e & 0xFFFFFFFFF000ull);
            continue;
        }
        if (a64) {
            /* AArch64 page: type 3, access flag (bit 10), unprivileged
             * access AP[1] (bit 6), AP[2] (bit 7) read only. Its ATTRINDX
             * must name a write-back MEMATTR byte (bits 7:6 = 2). */
            unsigned idx = (unsigned)(e >> 2) & 7;
            if ((e & 3) != 3 || !(e & (1ull << 10)) || !(e & 0x40) || (write && (e & 0x80)))
                return NULL;
            if (((memattr >> (8 * idx)) & 0xC0) != 0x80)
                return NULL;
        } else {
            /* Mali LPAE leaf: type 1 at level 3, read 0x40, write 0x80. */
            if ((e & 3) != 1 || !(e & 0x40) || (write && !(e & 0x80)))
                return NULL;
        }
        if (leaf)
            *leaf = e;
        return (char *)(uintptr_t)(e & 0xFFFFFFFFF000ull) + (va & 0xFFF);
    }
    return NULL;
}

static void mmu_fault(ULONG64 va)
{
    mmu_raw |= 1;
    R(AS0 + AS_FAULTSTATUS) = 0xC1;            /* translation fault */
    R(AS0 + AS_FAULTADDRESS_LO) = (ULONG)va;
    R(AS0 + AS_FAULTADDRESS_HI) = (ULONG)(va >> 32);
    sim.faults++;
}


static void finish(unsigned slot, ULONG status, int error)
{
    ULONG base = JS_SLOT(slot);
    slot_state[slot].active = 0;
    R(base + JS_STATUS) = status;
    job_raw |= error ? 1u << (16 + slot) : 1u << slot;
}

/* Run the slot's chain from slot_state[slot].jc for at most Budget tiles
 * (0: no limit). Returns 0 when it completed, 1 when it is still active,
 * -1 on an MMU fault (the job then stalls, as on hardware, until the driver
 * resets). */
static int run_chain(unsigned slot, ULONG budget)
{
    ULONG64 jc = slot_state[slot].jc;
    ULONG used = 0;

    for (int n = 0; jc && n < 64; n++) {
        volatile ULONG *h = sim_translate(jc, 1, NULL);
        if (!h || !sim_translate(jc + 63, 1, NULL)) {
            mmu_fault(jc);
            return -1;
        }
        R(JS_SLOT(slot) + JS_HEAD_LO) = (ULONG)jc;
        R(JS_SLOT(slot) + JS_HEAD_HI) = (ULONG)(jc >> 32);
        ULONG type = (h[4] >> 1) & 0x7f;
        if (type == 2) {                       /* WRITE_VALUE */
            ULONG64 target = ((ULONG64)h[9] << 32) | h[8];
            ULONG *dst = sim_translate(target, 1, NULL);
            if (!dst) {
                mmu_fault(target);
                return -1;
            }
            if (h[10] != 6)                    /* only immediate 32 */
                return -1;
            if (hold) {                        /* sim_hold(): lock let go meanwhile */
                holding = 1;
                pthread_cond_broadcast(&held);
                while (hold)
                    pthread_cond_wait(&held, &lock);
                holding = 0;
            }
            *dst = h[12];
            sim.writes++;
        } else if (type == 9) {                /* FRAGMENT, as the simulator has it */
            /* Words 8-9: a ULONG per tile, each tile adds 1 to its own;
             * word 10: tiles. A stopped job continues from its first
             * incomplete task, as the job header says. */
            ULONG64 target = ((ULONG64)h[9] << 32) | h[8];
            ULONG tiles = h[10];
            ULONG t = slot_state[slot].tile;
            if (h[0] == JS_STATUS_STOPPED && t == 0)
                t = h[1];
            for (; t < tiles; t++) {
                if (budget && used == budget) {
                    slot_state[slot].jc = jc;
                    slot_state[slot].tile = t;
                    return 1;
                }
                ULONG *dst = sim_translate(target + 4ull * t, 1, NULL);
                if (!dst) {
                    mmu_fault(target + 4ull * t);
                    return -1;
                }
                (*dst)++;
                used++;
                sim.tiles++;
            }
        }
        slot_state[slot].tile = 0;
        h[0] = JS_STATUS_DONE;                 /* exception status */
        h[1] = 0;
        jc = ((ULONG64)h[7] << 32) | h[6];
    }
    return 0;
}

static void run(unsigned slot, ULONG budget)
{
    int r = run_chain(slot, budget);
    if (r == 0)
        finish(slot, JS_STATUS_DONE, 0);
    else if (r < 0)
        slot_state[slot].active = 0;           /* stalled on the fault */
}

static void start_slot(unsigned slot)
{
    ULONG base = JS_SLOT(slot);
    ULONG64 jc = ((ULONG64)R(base + JS_HEAD_NEXT_HI) << 32) | R(base + JS_HEAD_NEXT_LO);
    ULONG cfg = R(base + JS_CONFIG_NEXT);

    sim.jobs[slot]++;
    if ((cfg & 0xf) != 0 || !(cfg & (3u << 8)) || !(cfg & (3u << 12)))
        sim.bad_config++;                      /* AS0 and both cache flushes */
    if (R(base + JS_AFFINITY_NEXT_LO) != SIM_CORES(R(GPU_SHADER_PRESENT_LO)))
        sim.bad_config++;
    if (as_locked)
        sim.started_while_locked++;
    if (slot_state[slot].active)
        sim.started_while_active++;            /* this driver never queues a second chain */
    slot_state[slot].active = 1;
    slot_state[slot].jc = jc;
    slot_state[slot].tile = 0;
    slot_state[slot].flag = (cfg & JS_CONFIG_JOB_CHAIN_FLAG) != 0;
    R(base + JS_STATUS) = JS_STATUS_ACTIVE;
    run(slot, sim_tile_budget);
}

/* JS_COMMAND: soft and hard stops of the active chain. */
static void slot_command(unsigned slot, ULONG v)
{
    ULONG base = JS_SLOT(slot);
    int soft = v == JS_COMMAND_SOFT_STOP || v == JS_COMMAND_SOFT_STOP_0 || v == JS_COMMAND_SOFT_STOP_1;
    int hard = v == JS_COMMAND_HARD_STOP || v == JS_COMMAND_HARD_STOP_0 || v == JS_COMMAND_HARD_STOP_1;
    int want = v == JS_COMMAND_SOFT_STOP_1 || v == JS_COMMAND_HARD_STOP_1;

    if (!soft && !hard)
        return;
    if (!slot_state[slot].active || ((v >= JS_COMMAND_SOFT_STOP_0) && want != slot_state[slot].flag)) {
        sim.stops_ignored++;
        return;
    }
    if (soft) {
        ULONG64 jc = slot_state[slot].jc;
        volatile ULONG *h = sim_translate(jc, 1, NULL);
        h[0] = JS_STATUS_STOPPED;
        h[1] = slot_state[slot].tile;          /* first incomplete task */
        R(base + JS_HEAD_LO) = R(base + JS_TAIL_LO) = (ULONG)jc;
        R(base + JS_HEAD_HI) = R(base + JS_TAIL_HI) = (ULONG)(jc >> 32);
        sim.soft_stops++;
        finish(slot, JS_STATUS_STOPPED, 1);
    } else {
        sim.hard_stops++;
        finish(slot, JS_STATUS_TERMINATED, 1);
    }
}

void sim_hold(void)
{
    pthread_mutex_lock(&lock);
    hold = 1;
    pthread_mutex_unlock(&lock);
}

void sim_release(void)
{
    pthread_mutex_lock(&lock);
    hold = 0;
    pthread_cond_broadcast(&held);
    pthread_mutex_unlock(&lock);
}

int sim_wait_held(unsigned seconds)
{
    struct timespec dl;
    int r = 0, h;

    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += seconds;
    pthread_mutex_lock(&lock);
    while (!holding && r != ETIMEDOUT)
        r = pthread_cond_timedwait(&held, &lock, &dl);
    h = holding;
    pthread_mutex_unlock(&lock);
    return h;
}

void sim_gpu_fault(ULONG status, ULONG64 address)
{
    pthread_mutex_lock(&lock);
    R(GPU_FAULT_STATUS) = status;
    R(GPU_FAULT_ADDRESS_LO) = (ULONG)address;
    R(GPU_FAULT_ADDRESS_HI) = (ULONG)(address >> 32);
    gpu_raw |= GPU_IRQ_FAULT;
    pthread_mutex_unlock(&lock);
}

void sim_run(unsigned slot, ULONG tiles)
{
    pthread_mutex_lock(&lock);
    if (slot_state[slot].active)
        run(slot, tiles);
    pthread_mutex_unlock(&lock);
}

ULONG READ_REGISTER_ULONG(volatile ULONG *p)
{
    uintptr_t off = (uintptr_t)p - (uintptr_t)sim_regs;
    if (off >= sizeof(sim_regs)) {
        mock_note_read(p);
        return *p;
    }
    pthread_mutex_lock(&lock);
    ULONG v;
    switch (off) {
    case GPU_INT_RAWSTAT:
        if (reset_at != 0 && KeQueryInterruptTime() >= reset_at) {
            gpu_raw |= GPU_IRQ_RESET_COMPLETED;
            reset_at = 0;
        }
        v = gpu_raw;
        break;
    case GPU_INT_STAT:    v = gpu_raw & R(GPU_INT_MASK); break;
    case JOB_INT_RAWSTAT: v = job_raw; break;
    case JOB_INT_STAT:    v = job_raw & R(JOB_INT_MASK); break;
    case MMU_INT_RAWSTAT: v = mmu_raw; break;
    case MMU_INT_STAT:    v = mmu_raw & R(MMU_INT_MASK); break;
    case AS0 + AS_STATUS: v = as_active ? AS_STATUS_ACTIVE : 0; break;
    case GPU_STATUS:      v = sim_cycle_on ? GPU_STATUS_CYCLE_COUNT_ACTIVE : 0; break;
    case GPU_TIMESTAMP_LO:
    case GPU_TIMESTAMP_HI:
        if (sim_cycle_on)
            sim_ts += sim_ts_step;
        v = off == GPU_TIMESTAMP_LO ? (ULONG)sim_ts : (ULONG)(sim_ts >> 32);
        break;
    case JOB_INT_JS_STATE:
        v = 0;
        for (unsigned i = 0; i < 3; i++)
            v |= slot_state[i].active ? 1u << i : 0;
        break;
    default:              v = sim_regs[off / 4]; break;
    }
    pthread_mutex_unlock(&lock);
    return v;
}

void WRITE_REGISTER_ULONG(volatile ULONG *p, ULONG v)
{
    uintptr_t off = (uintptr_t)p - (uintptr_t)sim_regs;
    if (off >= sizeof(sim_regs)) {
        *p = v;
        return;
    }
    pthread_mutex_lock(&lock);
    switch (off) {
    case GPU_CMD:
        if (v == GPU_CMD_SOFT_RESET || v == GPU_CMD_HARD_RESET) {
            int ms = sim_reset_ms[v == GPU_CMD_HARD_RESET];

            if (ms == 0)
                gpu_raw |= GPU_IRQ_RESET_COMPLETED;
            reset_at = ms > 0 ? KeQueryInterruptTime() + (ULONG64)ms * 10000 : 0;
            job_raw = mmu_raw = 0;
            as_locked = as_active = 0;
            memset(slot_state, 0, sizeof(slot_state));
            R(L2_READY_LO) = R(SHADER_READY_LO) = R(TILER_READY_LO) = 0;
            R(GPU_INT_MASK) = R(JOB_INT_MASK) = R(MMU_INT_MASK) = R(GPU_COHERENCY_ENABLE) = 0;
            for (unsigned i = 0; i < 4; i++)
                sim_regs[GPU_JM_CONFIG / 4 + i] = sim_cfg[i];
            sim_cycle_on = 0;
            sim.resets++;
            sim.hard_resets += v == GPU_CMD_HARD_RESET;
        } else if (v == GPU_CMD_CLEAN_INV_CACHES) {
            gpu_raw |= GPU_IRQ_CLEAN_CACHES_COMPLETED;
            sim.cleans++;
            sim.cleans_cores_on += R(SHADER_READY_LO) != 0;
        } else if (v == GPU_CMD_CYCLE_COUNT_START) {
            sim_cycle_on = 1;
            sim.cycle_starts++;
        } else if (v == GPU_CMD_CYCLE_COUNT_STOP) {
            sim_cycle_on = 0;
            sim.cycle_stops++;
        }
        break;
    case GPU_INT_CLEAR: gpu_raw &= ~v; break;
    case JOB_INT_CLEAR: job_raw &= ~v; break;
    case MMU_INT_CLEAR: mmu_raw &= ~v; break;
    case GPU_INT_MASK:
    case JOB_INT_MASK:
    case MMU_INT_MASK:
        sim_regs[off / 4] = v;
        if (v != 0 && sim_ready != NULL && !*sim_ready)
            sim.unmasked_unready++;
        break;
    case L2_PWRON_LO:     R(L2_READY_LO) |= v; break;
    case SHADER_PWRON_LO: R(SHADER_READY_LO) |= v; break;
    case TILER_PWRON_LO:  R(TILER_READY_LO) |= v; break;
    /* Off is only allowed top down: the L2 with cores still on is a
     * transition that never ends (PWRTRANS stays set). */
    case SHADER_PWROFF_LO: R(SHADER_READY_LO) &= ~v; break;
    case TILER_PWROFF_LO:  R(TILER_READY_LO) &= ~v; break;
    case L2_PWROFF_LO:
        sim.l2_offs++;
        if (R(SHADER_READY_LO) || R(TILER_READY_LO)) {
            R(L2_PWRTRANS_LO) |= v;
            sim.bad_power_off++;
        } else {
            R(L2_READY_LO) &= ~v;
        }
        break;
    case AS0 + AS_COMMAND:
        sim.as_commands++;
        as_active = sim_as_stuck;
        if (v == AS_COMMAND_UPDATE)
            sim.as_updates++;
        else if (v == AS_COMMAND_LOCK)
            as_locked = 1;
        else if (v == AS_COMMAND_FLUSH_PT) {
            if (!as_locked)
                sim.flush_without_lock++;
            as_locked = 0;                     /* a flush unlocks */
            sim.flushes++;
        }
        break;
    default:
        sim_regs[off / 4] = v;
        for (unsigned s = 0; s < 3; s++) {
            if (off == JS_SLOT(s) + JS_COMMAND_NEXT && v == JS_COMMAND_START) {
                if (!R(L2_READY_LO) || !R(SHADER_READY_LO))
                    sim.started_unpowered++;
                start_slot(s);
            }
            if (off == JS_SLOT(s) + JS_COMMAND)
                slot_command(s, v);
        }
        break;
    }
    pthread_mutex_unlock(&lock);
}
