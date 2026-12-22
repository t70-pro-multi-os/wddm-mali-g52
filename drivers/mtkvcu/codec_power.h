/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_CODEC_POWER_H
#define MTK_CODEC_POWER_H

#include "mtkvcu_ioctl.h"

enum codec_engine { CODEC_VDEC, CODEC_VENC, CODEC_ENGINES };
/* The first four regions match the SPM0 clock-aware power interface. */
enum codec_region { CODEC_SPM, CODEC_INFRA, CODEC_TOP, CODEC_PLL, CODEC_DEC_GATE, CODEC_ENC_GATE };

enum codec_power_result {
	CODEC_POWER_OK = 0,
	CODEC_POWER_IO = -5,
	CODEC_POWER_BUSY = -16,
	CODEC_POWER_OFFLINE = -19,
	CODEC_POWER_INVALID = -22
};

struct codec_power_ops {
	int (*read)(void *, enum codec_region, uint32_t, uint32_t *);
	int (*write)(void *, enum codec_region, uint32_t, uint32_t);
	int (*floor)(void *, uint32_t);
	void (*delay_us)(void *, unsigned);
	/* The larb's ports: 1 with the island up, 0 with its power gone. */
	int (*route)(void *, enum codec_engine, int enable);
};

#define CODEC_KEEPERS 16

struct codec_hold {
	uint32_t owner, refs;
};

struct codec_island {
	uint32_t mux_saved, gate_saved[2], floor_uv, active_owner;
	struct codec_hold idle[CODEC_KEEPERS];
	uint8_t mux_changed, domain_written, sram_written, gates_read, routed;
};

struct codec_power {
	const struct codec_power_ops *ops;
	void *ctx;
	struct codec_island island[CODEC_ENGINES];
	uint32_t floor_uv;
	int faulted;
};

/* Calls are serialized by the client with the SPM0 Enter/Leave bracket.
 * A faulted journal retains the Vcore request until provider withdrawal. */
int codec_power_get(struct codec_power *, enum codec_engine, uint32_t owner, int power_only);
int codec_power_put(struct codec_power *, enum codec_engine, uint32_t owner, int power_only);
int codec_power_drop(struct codec_power *, enum codec_engine, uint32_t owner);
int codec_power_drain(struct codec_power *);

#endif
