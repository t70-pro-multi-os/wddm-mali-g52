// SPDX-License-Identifier: GPL-2.0
/*
 * The kernel side of /dev/vcu inside the host process, for running the
 * stock daemon without the hardware (the build machine, CI, a virtual
 * machine). It keeps mtk_vcu.c's rules for what the daemon sees: the IPI
 * queues and acknowledgements, the shared DMEM mapped through the
 * SHMEM_ALLOC and SHMEM_COMMIT offsets, buffers by IOVA, register windows
 * by physical address. The IPI part is the Windows driver's own code
 * (drivers/mtkvcu/vcu_core.c). Memory stands in for the registers and GCE
 * command lists are recorded, not run.
 */
#include "rt.h"
#include "vcu_fake.h"
#include "vcu_core.h"

struct buf {
	uint64_t iova;
	size_t len;
	void *va;
	struct buf *next;
};

struct regwin {
	uint64_t pa;
	size_t len;
	void *mem;
};

static struct {
	rt_lock lock;
	struct vcu_core core;
	char *dmem;
	rt_lock send_lock[VCU_CODEC_MAX];
	uint32_t map_type;
	uint64_t next_iova;
	struct buf *bufs;
	struct regwin regs[16];
	int nregs;
	volatile uint32_t never;
	uint64_t counts[32];
	int open_count;
} V;

/* The register windows the daemon may map (vcu@16000000's reg list in the
 * stock device tree, and the codec blocks under it). */
static const struct {
	uint64_t pa, len;
} reg_ranges[] = {
	{ 0x16000000, 0x40000 },	/* VDEC: base, sys, VLD, MC, MV, misc */
	{ 0x16080000, 0x2000 },		/* VDEC_FMT */
	{ 0x17000000, 0x40000 },	/* VENC */
	{ 0x17800000, 0x40000 },	/* VENC core 1 range */
	{ 0x1602e000, 0x1000 },		/* larb4 */
	{ 0x17010000, 0x1000 },		/* larb7 */
	{ 0x10228000, 0x4000 },		/* GCE */
};

static int64_t core_now_ms(void *ctx)
{
	(void)ctx;
	return plat_clock_ns(PLAT_CLOCK_MONOTONIC) / 1000000;
}

static int core_wait(void *ctx, unsigned slot, volatile uint32_t *word, uint32_t val, int64_t timeout_ms)
{
	(void)ctx, (void)slot;
	plat_wait32(word, val, timeout_ms < 0 ? -1 : timeout_ms * 1000000);
	return 0;
}

static volatile uint32_t *slot_word(unsigned slot)
{
	struct vcu_core *c = &V.core;

	if (slot < VCU_SLOT_DONE(0))
		return &c->ipi_got[slot];
	if (slot < VCU_SLOT_ACK(0))
		return &c->ipi_done[slot - VCU_SLOT_DONE(0)];
	if (slot < VCU_SLOT_RUN)
		return &c->ack[slot - VCU_SLOT_ACK(0)];
	return &c->run_seen;
}

static void core_wake(void *ctx, unsigned slot)
{
	(void)ctx;
	plat_wake32(slot_word(slot), 0x7fffffff);
}

static void core_lock(void *ctx, unsigned inst)
{
	(void)ctx;
	rt_lock_take(&V.send_lock[inst]);
}

static void core_unlock(void *ctx, unsigned inst)
{
	(void)ctx;
	rt_lock_give(&V.send_lock[inst]);
}

static const struct vcu_core_ops core_ops = {
	core_now_ms, core_wait, core_wake, core_lock, core_unlock,
};

void vcu_fake_init(void)
{
	vcu_core_init(&V.core, &core_ops, 0);
	V.dmem = plat_map(VCU_SHMEM_SIZE, PLAT_R | PLAT_W);
	V.next_iova = 0x10000000;
}

void vcu_fake_register(int id, vcu_ipi_handler fn, void *priv)
{
	vcu_core_register(&V.core, id, fn, priv);
}

int vcu_fake_wait_run(int64_t timeout_ms, struct vcu_run_msg *out)
{
	return vcu_core_wait_run(&V.core, timeout_ms, out) ? -E_TIMEDOUT : 0;
}

void *vcu_fake_dm_addr(uint64_t daemon_addr, uint64_t len)
{
	return vcu_core_dm_addr(&V.core, daemon_addr, len);
}

int vcu_fake_send(int id, const void *msg, unsigned len, int64_t timeout_ms)
{
	int r = vcu_core_send(&V.core, id, msg, len, timeout_ms);

	return r == VCU_E_TIMEDOUT ? -E_TIMEDOUT : r == VCU_E_PERM ? -E_PERM : r ? -E_INVAL : 0;
}

uint64_t vcu_fake_count(unsigned nr)
{
	return nr < 32 ? V.counts[nr] : 0;
}

struct vcu_core *vcu_fake_core(void)
{
	return &V.core;
}

static int64_t alloc_buf(struct mem_obj *m);

void *vcu_fake_alloc(size_t len, uint64_t *iova)
{
	struct mem_obj m;

	memset(&m, 0, sizeof(m));
	m.len = (uint32_t)len;
	if (len > 0xFFFFFFFFu || alloc_buf(&m))
		return 0;
	*iova = m.iova;
	return (void *)(uintptr_t)m.va;
}

/* The device. */
static int dev_open(void *priv)
{
	(void)priv;
	V.open_count++;
	return 0;
}

static void dev_close(void *priv)
{
	(void)priv;
	V.open_count--;
}

static int64_t ipi_get(struct share_obj *obj)
{
	return vcu_core_get(&V.core, obj) ? -E_INVAL : 0;
}

static int64_t ipi_set(struct share_obj *obj)
{
	if (obj->id >= IPI_VCU_INIT && obj->id < IPI_MAX && !V.core.handlers[obj->id].fn)
		rt_logf("vcu: no handler for ipi %d", obj->id);
	return vcu_core_set(&V.core, obj) ? -E_INVAL : 0;
}

static int64_t alloc_buf(struct mem_obj *m)
{
	struct buf *b = rt_calloc(1, sizeof(*b));
	size_t len = ((size_t)m->len + PLAT_PAGE - 1) & ~(size_t)(PLAT_PAGE - 1);

	if (!b || !len)
		return -E_NOMEM;
	b->va = plat_map(len, PLAT_R | PLAT_W);
	if (!b->va) {
		rt_free(b);
		return -E_NOMEM;
	}
	rt_lock_take(&V.lock);
	b->iova = V.next_iova;
	V.next_iova += (len + 0xffff) & ~(uint64_t)0xffff;
	b->len = len;
	b->next = V.bufs;
	V.bufs = b;
	rt_lock_give(&V.lock);
	m->iova = b->iova;
	m->pa = b->iova;
	m->va = (uint64_t)(uintptr_t)b->va;
	return 0;
}

static int64_t free_buf(struct mem_obj *m)
{
	struct buf **pp, *b;

	rt_lock_take(&V.lock);
	for (pp = &V.bufs; (b = *pp); pp = &b->next) {
		if (b->iova == m->iova || (uintptr_t)b->va == m->va) {
			*pp = b->next;
			break;
		}
	}
	rt_lock_give(&V.lock);
	if (!b)
		return -E_INVAL;
	plat_release(b->va, b->len);
	rt_free(b);
	memset(m, 0, sizeof(*m));
	return 0;
}

static struct buf *buf_at(uint64_t iova)
{
	struct buf *b;

	for (b = V.bufs; b; b = b->next)
		if (iova >= b->iova && iova < b->iova + b->len)
			return b;
	return 0;
}

static int64_t dev_ioctl(void *priv, uint64_t req, void *arg)
{
	unsigned nr = VCU_IOC_NR(req);

	(void)priv;
	if (nr < 32)
		V.counts[nr]++;
	switch (req) {
	case VCU_SET_OBJECT:
		return ipi_set(arg);
	case VCU_GET_OBJECT:
		return ipi_get(arg);
	case VCU_SET_MMAP_TYPE:
		if (!arg || ((struct map_obj *)arg)->map_type > MAP_TYPE_SHMEM_MM_PA)
			return -E_INVAL;
		__atomic_store_n(&V.map_type, ((struct map_obj *)arg)->map_type, __ATOMIC_RELEASE);
		return 0;
	case VCU_MVA_ALLOCATION:
	case VCU_UBE_MVA_ALLOCATION:
	case VCU_PA_ALLOCATION:
		return alloc_buf(arg);
	case VCU_MVA_FREE:
	case VCU_UBE_MVA_FREE:
	case VCU_PA_FREE:
		return free_buf(arg);
	case VCU_CACHE_FLUSH_ALL:
	case VCU_CACHE_FLUSH_BUFF:
	case VCU_CACHE_INVALIDATE_BUFF:
		return 0;
	case VCU_GCE_SET_CMD_FLUSH: {
		struct gce_cmdq_obj *o = arg;
		struct gce_cmds *c = (struct gce_cmds *)(uintptr_t)o->cmds_user_ptr;

		rt_logf("vcu: GCE flush, codec %u core %u, %u commands", o->codec_type, o->core_id,
			c ? c->cmd_cnt : 0);
		return 0;
	}
	case VCU_GCE_WAIT_CALLBACK:
		return 0;
	}
	if (nr == VCU_GET_LOG_OBJECT_NR) {
		/* The kernel blocks here until someone sets a log level. */
		for (;;)
			plat_wait32(&V.never, 0, -1);
	}
	if (nr == VCU_SET_LOG_OBJECT_NR)
		return 0;
	rt_logf("vcu: ioctl 0x%llx (nr %u) not handled", (unsigned long long)req, nr);
	return -E_INVAL;
}

static void *dev_mmap(void *priv, void *addr, size_t len, int prot, uint64_t off)
{
	int i;

	uint32_t type = __atomic_load_n(&V.map_type, __ATOMIC_ACQUIRE);

	(void)priv, (void)prot;
	if (!len || off > UINT64_MAX - len)
		return (void *)(intptr_t)-E_INVAL;
	/* VCU_SET_MMAP_TYPE selects a plain IOVA even below 1 GiB.
	 * Resolve an owned allocation before interpreting a register offset. */
	if (type != MAP_TYPE_NONE && off < MAP_SHMEM_MM_BASE) {
		struct buf *b;
		void *p = (void *)(intptr_t)-E_INVAL;

		rt_lock_take(&V.lock);
		b = buf_at(off);
		if (!addr && b && len <= b->len - (off - b->iova))
			p = (char *)b->va + (off - b->iova);
		rt_lock_give(&V.lock);
		return p;
	}
	if (addr && !(off >= MAP_SHMEM_COMMIT_BASE && off + len <= MAP_SHMEM_COMMIT_BASE + VCU_SHMEM_SIZE)) {
		rt_logf("vcu: MAP_FIXED is only for the shared memory");
		return (void *)(intptr_t)-E_INVAL;
	}
	if (off >= MAP_SHMEM_ALLOC_BASE && off + len <= MAP_SHMEM_ALLOC_BASE + VCU_SHMEM_SIZE)
		return V.dmem + (off - MAP_SHMEM_ALLOC_BASE);
	if (off >= MAP_SHMEM_COMMIT_BASE && off + len <= MAP_SHMEM_COMMIT_BASE + VCU_SHMEM_SIZE) {
		if (addr) {
			/*
			 * The daemon's remap_shmem: it copied its library's
			 * data segment into the shared memory through a
			 * SHMEM_ALLOC mapping and now maps the shared memory
			 * over that segment. The segment's pages already hold
			 * the same bytes, so they become the shared memory
			 * where they are; the kernel side reads them there.
			 */
			if (off != MAP_SHMEM_COMMIT_BASE)
				return (void *)(intptr_t)-E_INVAL;
			vcu_core_set_shmem(&V.core, addr, len, (uint64_t)(uintptr_t)addr);
			rt_logf("vcu: shared memory is the daemon's data at %p, 0x%zx bytes", addr, len);
			return addr;
		}
		if (off == MAP_SHMEM_COMMIT_BASE)
			vcu_core_set_shmem(&V.core, V.dmem, VCU_SHMEM_SIZE,
					   (uint64_t)(uintptr_t)V.dmem);
		return V.dmem + (off - MAP_SHMEM_COMMIT_BASE);
	}
	if (off >= MAP_SHMEM_MM_BASE && off < MAP_SHMEM_PA_BASE) {
		uint64_t iova = off - (off >= MAP_SHMEM_MM_CACHEABLE_BASE ? MAP_SHMEM_MM_CACHEABLE_BASE
									     : MAP_SHMEM_MM_BASE);
		struct buf *b = buf_at(iova);

		if (!b || iova + len > b->iova + b->len) {
			rt_logf("vcu: mmap of unknown iova 0x%llx", (unsigned long long)iova);
			return (void *)(intptr_t)-E_INVAL;
		}
		return (char *)b->va + (iova - b->iova);
	}
	if (off < MAP_PA_BASE_1GB) {
		for (i = 0; i < (int)(sizeof(reg_ranges) / sizeof(reg_ranges[0])); i++) {
			if (off >= reg_ranges[i].pa && off + len <= reg_ranges[i].pa + reg_ranges[i].len)
				break;
		}
		if (i == (int)(sizeof(reg_ranges) / sizeof(reg_ranges[0]))) {
			rt_logf("vcu: mmap of 0x%llx+0x%zx is outside the codec's registers",
				(unsigned long long)off, len);
			return (void *)(intptr_t)-E_INVAL;
		}
		for (i = 0; i < V.nregs; i++)
			if (V.regs[i].pa == off && V.regs[i].len == len)
				return V.regs[i].mem;
		if (V.nregs == 16)
			return (void *)(intptr_t)-E_NOMEM;
		V.regs[V.nregs].pa = off;
		V.regs[V.nregs].len = len;
		V.regs[V.nregs].mem = plat_map(len, PLAT_R | PLAT_W);
		rt_logf("vcu: register window 0x%llx+0x%zx (memory in this build)",
			(unsigned long long)off, len);
		return V.regs[V.nregs++].mem;
	}
	rt_logf("vcu: mmap offset 0x%llx not handled", (unsigned long long)off);
	return (void *)(intptr_t)-E_INVAL;
}

static int dev_munmap(void *priv, void *p, size_t len)
{
	(void)priv, (void)p, (void)len;
	return 0;
}

void vcu_fake_add_devices(void)
{
	static const char *const paths[] = { "/dev/vcu", "/dev/vpu" };

	for (unsigned i = 0; i < 2; i++) {
		struct vfs_dev d = {
			.path = paths[i], .open = dev_open, .ioctl = dev_ioctl,
			.mmap = dev_mmap, .munmap = dev_munmap, .close = dev_close,
		};

		vfs_add_dev(&d);
	}
}
