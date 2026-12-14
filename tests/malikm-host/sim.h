/* SPDX-License-Identifier: GPL-2.0 */
#pragma once

struct sim_stats {
    unsigned jobs[3], writes, faults, resets, as_updates, flushes;
    unsigned tiles, soft_stops, hard_stops, stops_ignored;
    /* Each of these should stay 0. */
    unsigned bad_config, flush_without_lock, started_while_locked, started_unpowered;
    unsigned started_while_active, bad_power_off;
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
