// SPDX-License-Identifier: GPL-2.0
/*
 * The kernel side of /dev/vcu inside the host process, for running the
 * stock daemon without the hardware (the build machine, CI, a virtual
 * machine). It keeps mtk_vcu.c's rules for what the daemon sees: the IPI
 * queues and acknowledgements, the shared DMEM mapped through the
 * SHMEM_ALLOC and SHMEM_COMMIT offsets, buffers by IOVA, register windows
 * by physical address. Memory stands in for the registers and GCE
 * command lists are recorded, not run; the hardware path is the Windows
 * driver's (drivers/mtkvcu).
 */
#include "rt.h"
#include "vcu_fake.h"

struct ipi_handler {
	vcu_ipi_handler fn;
	void *priv;
};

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
	char *dmem;
	size_t dmem_len;
	uintptr_t commit_vma;
	struct share_obj user_obj[VCU_CODEC_MAX];
	volatile uint32_t ipi_got[VCU_CODEC_MAX];
	volatile uint32_t ipi_done[VCU_CODEC_MAX];
	volatile uint32_t ack[IPI_MAX];
	struct ipi_handler handlers[IPI_MAX];
	rt_lock send_lock[VCU_CODEC_MAX];
	struct vcu_run_msg run;
	volatile uint32_t run_seen;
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

static int init_handler(void *data, unsigned len, void *priv)
{
	struct vcu_run_msg *r = data;

	(void)len, (void)priv;
	if (V.run_seen && !r->signaled) {
		rt_logf("vcu: the daemon says it is going away");
		return 0;
	}
	V.run = *r;
	V.run.fw_ver[VCU_FW_VER_LEN - 1] = 0;
	__atomic_store_n(&V.run_seen, 1, __ATOMIC_RELEASE);
	plat_wake32(&V.run_seen, 1);
	return 0;
}

void vcu_fake_init(void)
{
	V.dmem = plat_map(VCU_SHMEM_SIZE, PLAT_R | PLAT_W);
	V.dmem_len = VCU_SHMEM_SIZE;
	V.next_iova = 0x10000000;
	V.handlers[IPI_VCU_INIT].fn = init_handler;
}

void vcu_fake_register(int id, vcu_ipi_handler fn, void *priv)
{
	V.handlers[id].fn = fn;
	V.handlers[id].priv = priv;
}

int vcu_fake_wait_run(int64_t timeout_ms, struct vcu_run_msg *out)
{
	int64_t end = plat_clock_ns(PLAT_CLOCK_MONOTONIC) + timeout_ms * 1000000;

	while (!__atomic_load_n(&V.run_seen, __ATOMIC_ACQUIRE)) {
		int64_t left = end - plat_clock_ns(PLAT_CLOCK_MONOTONIC);

		if (left <= 0)
			return -E_TIMEDOUT;
		plat_wait32(&V.run_seen, 0, left);
	}
	*out = V.run;
	return 0;
}

void *vcu_fake_dm_addr(uint64_t daemon_addr)
{
	uint64_t off = daemon_addr - V.commit_vma;

	if (!daemon_addr || !V.commit_vma || off >= V.dmem_len)
		return 0;
	return V.dmem + off;
}

/* vcu_ipi_send: queue the message for the daemon's receive thread, wait
 * for the handler's acknowledgement, then for the thread to come back. */
int vcu_fake_send(int id, const void *msg, unsigned len, int64_t timeout_ms)
{
	unsigned i = ipi_id_to_inst_id(id);
	int64_t end = plat_clock_ns(PLAT_CLOCK_MONOTONIC) + timeout_ms * 1000000;

	if (id <= IPI_VCU_INIT || id >= IPI_MAX || len > SHARE_BUF_SIZE)
		return -E_INVAL;
	if (!V.run_seen)
		return -E_PERM;
	rt_lock_take(&V.send_lock[i]);
	V.ack[id] = 0;
	memcpy(V.user_obj[i].share_buf, msg, len);
	V.user_obj[i].len = len;
	V.user_obj[i].id = id;
	__atomic_store_n(&V.ipi_done[i], 0, __ATOMIC_RELEASE);
	__atomic_store_n(&V.ipi_got[i], 1, __ATOMIC_RELEASE);
	plat_wake32(&V.ipi_got[i], 1);
	while (!__atomic_load_n(&V.ack[id], __ATOMIC_ACQUIRE)) {
		int64_t left = end - plat_clock_ns(PLAT_CLOCK_MONOTONIC);

		if (left <= 0) {
			rt_lock_give(&V.send_lock[i]);
			return -E_TIMEDOUT;
		}
		plat_wait32(&V.ack[id], 0, left);
	}
	V.ack[id] = 0;
	while (!__atomic_load_n(&V.ipi_done[i], __ATOMIC_ACQUIRE)) {
		int64_t left = end - plat_clock_ns(PLAT_CLOCK_MONOTONIC);

		if (left <= 0)
			break;
		plat_wait32(&V.ipi_done[i], 0, left);
	}
	rt_lock_give(&V.send_lock[i]);
	return 0;
}

uint64_t vcu_fake_count(unsigned nr)
{
	return nr < 32 ? V.counts[nr] : 0;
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
	unsigned i = ipi_id_to_inst_id(obj->id);

	if (obj->id < 0 || obj->id >= IPI_MAX)
		return -E_INVAL;
	__atomic_store_n(&V.ipi_done[i], 1, __ATOMIC_RELEASE);
	plat_wake32(&V.ipi_done[i], 1);
	while (!__atomic_load_n(&V.ipi_got[i], __ATOMIC_ACQUIRE))
		plat_wait32(&V.ipi_got[i], 0, -1);
	*obj = V.user_obj[i];
	__atomic_store_n(&V.ipi_got[i], 0, __ATOMIC_RELEASE);
	return 0;
}

static int64_t ipi_set(struct share_obj *obj)
{
	int id = obj->id, non_ack;

	if (id < IPI_VCU_INIT || id >= IPI_MAX)
		return -E_INVAL;
	if (!V.handlers[id].fn) {
		rt_logf("vcu: no handler for ipi %d", id);
		return 0;
	}
	non_ack = V.handlers[id].fn(obj->share_buf, obj->len, V.handlers[id].priv);
	if (id > IPI_VCU_INIT && non_ack == 0) {
		__atomic_store_n(&V.ack[id], 1, __ATOMIC_RELEASE);
		plat_wake32(&V.ack[id], 1);
	}
	return 0;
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
		V.map_type = ((struct map_obj *)arg)->map_type;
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

	(void)priv, (void)prot;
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
			V.dmem = addr;
			V.dmem_len = len;
			V.commit_vma = (uintptr_t)addr;
			rt_logf("vcu: shared memory is the daemon's data at %p, 0x%zx bytes", addr, len);
			return addr;
		}
		V.commit_vma = (uintptr_t)V.dmem + (off - MAP_SHMEM_COMMIT_BASE);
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
