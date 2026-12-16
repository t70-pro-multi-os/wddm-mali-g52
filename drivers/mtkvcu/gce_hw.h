/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_VCU_GCE_HW_H
#define MTK_VCU_GCE_HW_H

#include "gce_core.h"

struct vcu_gce_io {
	void *context;
	uint32_t (*read)(void *, uint32_t);
	void (*write)(void *, uint32_t, uint32_t);
	void (*delay)(void *, unsigned);
	void (*publish)(void *);
};

struct vcu_gce_hw {
	const struct vcu_gce_io *io;
	unsigned thread;
	uint32_t start, end, cookie;
	int armed;
};

/* All operations require a held clock lease. A failed start can leave an
 * armed channel, whose buffers must stay pinned until stop is proven. */
int vcu_gce_channels_idle(const struct vcu_gce_io *, uint32_t codec);
int vcu_gce_start(struct vcu_gce_hw *, unsigned, uint64_t, unsigned);
int vcu_gce_poll(struct vcu_gce_hw *);
int vcu_gce_stop(struct vcu_gce_hw *);
void vcu_gce_clear_events(const struct vcu_gce_io *, uint32_t codec);

#endif
