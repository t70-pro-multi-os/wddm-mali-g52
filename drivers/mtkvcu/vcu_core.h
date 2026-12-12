/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The IPI part of /dev/vcu, as MediaTek's mtk_vcu.c does it, with no
 * operating system in it: mtkvcu.sys runs it in the kernel and vcuhost's
 * in-process stand-in (vcodec/host/vcu_fake.c) runs it in user space, so
 * the host tests exercise the code the driver uses.
 *
 * Two sides: the AP (the kernel's codec drivers; on Windows the decode
 * and encode requests) sends a message to an instance (VDEC, VENC,
 * resource) and waits for the handler's acknowledgement; the daemon takes
 * the instance's message with GET_OBJECT and answers with SET_OBJECT,
 * which runs the AP's handler for that IPI id.
 */
#ifndef VCU_CORE_H
#define VCU_CORE_H

#include "vcu_uapi.h"

#define VCU_E_PERM (-1)
#define VCU_E_INTR (-4)
#define VCU_E_FAULT (-14)
#define VCU_E_INVAL (-22)
#define VCU_E_TIMEDOUT (-110)

/* Wait slots: one waiter each. */
#define VCU_SLOT_GOT(inst) (inst)
#define VCU_SLOT_DONE(inst) (VCU_CODEC_MAX + (inst))
#define VCU_SLOT_ACK(id) (2 * VCU_CODEC_MAX + (id))
#define VCU_SLOT_RUN (2 * VCU_CODEC_MAX + IPI_MAX)
#define VCU_SLOTS (VCU_SLOT_RUN + 1)

struct vcu_core_ops {
	/* Monotonic milliseconds. */
	int64_t (*now_ms)(void *ctx);
	/* Sleep while *word == val, at most timeout_ms (negative: no limit).
	 * 0 when woken or changed, VCU_E_TIMEDOUT, or VCU_E_INTR when the
	 * waiting thread is being torn down. Spurious returns are allowed. */
	int (*wait)(void *ctx, unsigned slot, volatile uint32_t *word, uint32_t val, int64_t timeout_ms);
	void (*wake)(void *ctx, unsigned slot);
	/* One lock per instance, held across a send. */
	void (*lock)(void *ctx, unsigned inst);
	void (*unlock)(void *ctx, unsigned inst);
};

/* Return 0 to acknowledge the message (ids above IPI_VCU_INIT). */
typedef int (*vcu_core_handler)(void *data, unsigned len, void *priv);

struct vcu_core {
	const struct vcu_core_ops *ops;
	void *ctx;
	struct share_obj user_obj[VCU_CODEC_MAX];
	volatile uint32_t ipi_got[VCU_CODEC_MAX];
	volatile uint32_t ipi_done[VCU_CODEC_MAX];
	volatile uint32_t ack[IPI_MAX];
	struct {
		vcu_core_handler fn;
		void *priv;
	} handlers[IPI_MAX];
	struct vcu_run_msg run;
	volatile uint32_t run_seen;	/* 1 hello, 2 goodbye */
	/* The shared memory: where this side reads it, and where the daemon
	 * has it (the start of its SHMEM_COMMIT mapping). */
	unsigned char *dmem;
	uint64_t dmem_len;
	uint64_t dmem_daemon;
	uint32_t sends, timeouts;
};

void vcu_core_init(struct vcu_core *c, const struct vcu_core_ops *ops, void *ctx);
void vcu_core_register(struct vcu_core *c, int id, vcu_core_handler fn, void *priv);
/* AP side, as vcu_ipi_send. */
int vcu_core_send(struct vcu_core *c, int id, const void *msg, unsigned len, int64_t timeout_ms);
/* Daemon side: VCU_GET_OBJECT (blocks) and VCU_SET_OBJECT, which gives the
 * daemon back the message as the handler left it (its answer to a request
 * such as VCU_IPIMSG_DEC_WAITISR). */
int vcu_core_get(struct vcu_core *c, struct share_obj *obj);
int vcu_core_set(struct vcu_core *c, struct share_obj *obj);
/* The daemon's hello on IPI_VCU_INIT. */
int vcu_core_wait_run(struct vcu_core *c, int64_t timeout_ms, struct vcu_run_msg *out);
/* The daemon is gone: wake everybody, refuse sends until the next hello. */
void vcu_core_daemon_gone(struct vcu_core *c);
void vcu_core_set_shmem(struct vcu_core *c, void *mem, uint64_t len, uint64_t daemon_addr);
/* vcu_mapping_dm_addr: a daemon address inside the shared memory, or NULL. */
void *vcu_core_dm_addr(struct vcu_core *c, uint64_t daemon_addr, uint64_t len);

#endif
