/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VCH_VCU_FAKE_H
#define VCH_VCU_FAKE_H

#include "../include/vcu_uapi.h"

struct vcu_core;

/* A handler returns 0 to acknowledge the message (vcu_ipi_handler). */
typedef int (*vcu_ipi_handler)(void *data, unsigned len, void *priv);

void vcu_fake_init(void);
void vcu_fake_add_devices(void);
void vcu_fake_register(int id, vcu_ipi_handler fn, void *priv);
int vcu_fake_wait_run(int64_t timeout_ms, struct vcu_run_msg *out);
int vcu_fake_send(int id, const void *msg, unsigned len, int64_t timeout_ms);
void *vcu_fake_dm_addr(uint64_t daemon_addr, uint64_t len);
uint64_t vcu_fake_count(unsigned nr);
/* The IPI part itself, for the decoder's AP side (vdec_core). */
struct vcu_core *vcu_fake_core(void);
/* A buffer the daemon can map by its IO address, as the kernel side's
 * bitstream and frame buffers: its address here, or NULL. */
void *vcu_fake_alloc(size_t len, uint64_t *iova);

#endif
