/* SPDX-License-Identifier: GPL-2.0 */
#pragma once

struct sim_stats {
    unsigned jobs[3], writes, faults, resets, as_updates, flushes;
    unsigned tiles, soft_stops, hard_stops, stops_ignored;
    unsigned hard_resets, as_commands, cleans, cleans_cores_on, l2_offs;
    /* Each of these should stay 0. */
    unsigned bad_config, flush_without_lock, started_while_locked, started_unpowered;
    unsigned started_while_active, bad_power_off, unmasked_unready;
    unsigned cycle_starts, cycle_stops;
};

extern ULONG sim_regs[0x20000 / 4];
/* After sim_hold(), a WRITE_VALUE job stops before its write, its slot
 * active, until sim_release(): a job that runs exactly as long as a test
 * needs, however fast or loaded the machine is. sim_wait_held() waits, up
 * to Seconds, for a job to be stopped there, and says whether one is. */
void sim_hold(void);
void sim_release(void);
int sim_wait_held(unsigned Seconds);
/* Tiles a fragment job may run per start (0: all); sim_run gives more. */
extern ULONG sim_tile_budget;
void sim_run(unsigned slot, ULONG tiles);
extern struct sim_stats sim;
void sim_reset(void);
/* What a GPU reset leaves in JM, SHADER, TILER and L2_MMU_CONFIG; how long
 * a soft and a hard one take, in ms, negative for ever. */
extern ULONG sim_cfg[4];
extern int sim_reset_ms[2];
/* AS_STATUS stays active from the next AS0 command until a GPU reset. */
extern int sim_as_stuck;
/* The driver's Ready: an interrupt mask opened while it is FALSE counts in
 * unmasked_unready (its ISR would not take the interrupt). */
extern BOOLEAN *sim_ready;
void sim_gpu_fault(ULONG status, ULONG64 address);
/* The cores a job may name: what the driver powers of SHADER_PRESENT. */
#ifdef MALI_SOC_MT6789
#define SIM_CORES(present)  ((present) & 0x5u)
#else
#define SIM_CORES(present)  (present)
#endif
/* The cycle counter and the system timestamp: GPU_STATUS bit 6 while
 * started; the timestamp advances by sim_ts_step at each read of either
 * word while the counter runs (so a carry can fall between two reads),
 * and stands still while it is stopped. */
extern int sim_cycle_on;
extern ULONG64 sim_ts, sim_ts_step;
/* The GPU of a SoC (MK_SOC_RK3576, MK_SOC_RK3566): sim_reset with its
 * feature registers. */
void sim_reset_soc(ULONG soc);
void *sim_translate(ULONG64 va, int write, ULONG64 *leaf);
