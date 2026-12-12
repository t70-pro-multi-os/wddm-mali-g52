// SPDX-License-Identifier: GPL-2.0
/*
 * The IPI part of /dev/vcu with no operating system in it; see vcu_core.h.
 * The rules are mtk_vcu.c's: one outstanding message per instance, the
 * sender waits for the handler's acknowledgement and then for the daemon
 * to come back for the next message (ipi_done), and IPI_VCU_INIT is never
 * acknowledged.
 */
#include "vcu_core.h"

#ifdef _KERNEL_MODE
#include <ntddk.h>
#define ST(p, v) InterlockedExchange((volatile LONG *)(p), (LONG)(v))
#define LD(p) ((uint32_t)InterlockedCompareExchange((volatile LONG *)(p), 0, 0))
#define COPY(d, s, n) RtlCopyMemory(d, s, n)
#else
#define ST(p, v) __atomic_store_n(p, v, __ATOMIC_SEQ_CST)
#define LD(p) __atomic_load_n(p, __ATOMIC_SEQ_CST)
void *memcpy(void *d, const void *s, __SIZE_TYPE__ n);
#define COPY(d, s, n) memcpy(d, s, n)
#endif

static int init_handler(void *data, unsigned len, void *priv)
{
	struct vcu_core *c = priv;
	const struct vcu_run_msg *r = data;

	if (len < sizeof(*r))
		return VCU_E_INVAL;
	if (!r->signaled) {
		vcu_core_daemon_gone(c);
		return 0;
	}
	COPY(&c->run, r, sizeof(*r));
	c->run.fw_ver[VCU_FW_VER_LEN - 1] = 0;
	ST(&c->run_seen, 1);
	c->ops->wake(c->ctx, VCU_SLOT_RUN);
	return 0;
}

void vcu_core_init(struct vcu_core *c, const struct vcu_core_ops *ops, void *ctx)
{
	unsigned char *p = (unsigned char *)c;
	unsigned i;

	for (i = 0; i < sizeof(*c); i++)
		p[i] = 0;
	c->ops = ops;
	c->ctx = ctx;
	c->handlers[IPI_VCU_INIT].fn = init_handler;
	c->handlers[IPI_VCU_INIT].priv = c;
}

void vcu_core_register(struct vcu_core *c, int id, vcu_core_handler fn, void *priv)
{
	if (id > IPI_VCU_INIT && id < IPI_MAX) {
		c->handlers[id].fn = fn;
		c->handlers[id].priv = priv;
	}
}

/* Wait until *word is nonzero or the deadline passes. */
static int wait_set(struct vcu_core *c, unsigned slot, volatile uint32_t *word, int64_t end)
{
	while (!LD(word)) {
		int64_t left = end < 0 ? -1 : end - c->ops->now_ms(c->ctx);
		int r;

		if (end >= 0 && left <= 0)
			return VCU_E_TIMEDOUT;
		r = c->ops->wait(c->ctx, slot, word, 0, left);
		if (r == VCU_E_INTR)
			return r;
	}
	return 0;
}

int vcu_core_send(struct vcu_core *c, int id, const void *msg, unsigned len, int64_t timeout_ms)
{
	unsigned i;
	int64_t end;
	int r;

	if (id <= IPI_VCU_INIT || id >= IPI_MAX || len > SHARE_BUF_SIZE)
		return VCU_E_INVAL;
	if (LD(&c->run_seen) != 1)
		return VCU_E_PERM;
	i = ipi_id_to_inst_id(id);
	end = c->ops->now_ms(c->ctx) + timeout_ms;
	c->ops->lock(c->ctx, i);
	ST(&c->ack[id], 0);
	COPY(c->user_obj[i].share_buf, msg, len);
	c->user_obj[i].len = len;
	c->user_obj[i].id = id;
	ST(&c->ipi_done[i], 0);
	ST(&c->ipi_got[i], 1);
	c->ops->wake(c->ctx, VCU_SLOT_GOT(i));
	c->sends++;
	r = wait_set(c, VCU_SLOT_ACK(id), &c->ack[id], end);
	if (!r && LD(&c->run_seen) != 1)
		r = VCU_E_PERM;
	if (r) {
		/* Take the message back if the daemon never came for it. */
		ST(&c->ipi_got[i], 0);
		if (r == VCU_E_TIMEDOUT)
			c->timeouts++;
		c->ops->unlock(c->ctx, i);
		return r;
	}
	ST(&c->ack[id], 0);
	/* The daemon is back for the next message; a slow one is not an error. */
	wait_set(c, VCU_SLOT_DONE(i), &c->ipi_done[i], end);
	c->ops->unlock(c->ctx, i);
	return 0;
}

int vcu_core_get(struct vcu_core *c, struct share_obj *obj)
{
	unsigned i;
	int r;

	if (obj->id < 0 || obj->id >= IPI_MAX)
		return VCU_E_INVAL;
	i = ipi_id_to_inst_id(obj->id);
	ST(&c->ipi_done[i], 1);
	c->ops->wake(c->ctx, VCU_SLOT_DONE(i));
	r = wait_set(c, VCU_SLOT_GOT(i), &c->ipi_got[i], -1);
	if (r)
		return r;
	COPY(obj, &c->user_obj[i], sizeof(*obj));
	ST(&c->ipi_got[i], 0);
	return 0;
}

int vcu_core_set(struct vcu_core *c, struct share_obj *obj)
{
	unsigned char buf[SHARE_BUF_SIZE];
	int id = obj->id, r;

	if (id < IPI_VCU_INIT || id >= IPI_MAX || obj->len > SHARE_BUF_SIZE)
		return VCU_E_INVAL;
	if (!c->handlers[id].fn)
		return 0;
	COPY(buf, obj->share_buf, SHARE_BUF_SIZE);
	r = c->handlers[id].fn(buf, obj->len, c->handlers[id].priv);
	COPY(obj->share_buf, buf, SHARE_BUF_SIZE);
	if (id > IPI_VCU_INIT && r == 0) {
		ST(&c->ack[id], 1);
		c->ops->wake(c->ctx, VCU_SLOT_ACK(id));
	}
	return 0;
}

int vcu_core_wait_run(struct vcu_core *c, int64_t timeout_ms, struct vcu_run_msg *out)
{
	int64_t end = timeout_ms < 0 ? -1 : c->ops->now_ms(c->ctx) + timeout_ms;
	int r;

	for (;;) {
		uint32_t s = LD(&c->run_seen);
		int64_t left;

		if (s == 1)
			break;
		left = end < 0 ? -1 : end - c->ops->now_ms(c->ctx);
		if (end >= 0 && left <= 0)
			return VCU_E_TIMEDOUT;
		r = c->ops->wait(c->ctx, VCU_SLOT_RUN, &c->run_seen, s, left);
		if (r == VCU_E_INTR)
			return r;
	}
	COPY(out, &c->run, sizeof(*out));
	return 0;
}

void vcu_core_daemon_gone(struct vcu_core *c)
{
	unsigned k;

	ST(&c->run_seen, 2);
	c->ops->wake(c->ctx, VCU_SLOT_RUN);
	/* Senders waiting for an acknowledgement give up at once. */
	for (k = 0; k < IPI_MAX; k++) {
		ST(&c->ack[k], 1);
		c->ops->wake(c->ctx, VCU_SLOT_ACK(k));
	}
	for (k = 0; k < VCU_CODEC_MAX; k++) {
		ST(&c->ipi_done[k], 1);
		c->ops->wake(c->ctx, VCU_SLOT_DONE(k));
	}
}

void vcu_core_set_shmem(struct vcu_core *c, void *mem, uint64_t len, uint64_t daemon_addr)
{
	c->dmem = mem;
	c->dmem_len = len;
	c->dmem_daemon = daemon_addr;
}

void *vcu_core_dm_addr(struct vcu_core *c, uint64_t daemon_addr, uint64_t len)
{
	uint64_t off = daemon_addr - c->dmem_daemon;

	if (!c->dmem || !daemon_addr || daemon_addr < c->dmem_daemon || off > c->dmem_len ||
	    len > c->dmem_len - off)
		return 0;
	return c->dmem + off;
}
