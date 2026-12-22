// SPDX-License-Identifier: GPL-2.0
/* Windows service transport for the two names used by v3avpud. One open
 * file object owns the daemon's shared pages and every IPI receiver. */
#include "rt.h"
#include "vcu_driver.h"
#include "vcu_uapi.h"
#include "mtkvcu_ioctl.h"
#include "mmu_core.h"

static struct {
	intptr_t file;
	uint8_t *dmem;
} service;

/* Frequently requested objects are mapped a page at a time. Only return
 * virtual addresses from allocations made by this service process, or from
 * mtkvcu for a buffer of its own.
 *
 * Their memory is write-combined, as mtk_vcu.c maps it (2338, 2389): the
 * stock files make no cache request for what they allocate as uncached, and
 * the allocation does not say which it is (libvcodec_utility_v3a.so
 * 0x14af8-0x14b54 decides only when it maps). */
#define SERVICE_PROT (PLAT_R | PLAT_W | PLAT_WC)
static struct {
	uintptr_t va;
	uint64_t iova;
	size_t bytes;
} buffers[MTKVCU_SERVICE_BUFFERS];
static struct {
	uintptr_t va;
	uint64_t pa;
	size_t bytes;
	uint32_t len;
} pa_buffers[MTKVCU_SERVICE_BUFFERS];
static rt_lock buffer_lock;
static uint32_t map_type;

static void *owned_buffer(uint64_t off, size_t len)
{
	void *address = (void *)(intptr_t)-E_INVAL;

	off = mmu_codec_address(off);
	rt_lock_take(&buffer_lock);
	for (unsigned i = 0; i < MTKVCU_SERVICE_BUFFERS; ++i) {
		if (buffers[i].va && mmu_codec_inside(buffers[i].iova, buffers[i].bytes, off, len)) {
			address = (void *)(buffers[i].va + (uintptr_t)(off - buffers[i].iova));
			break;
		}
	}
	rt_lock_give(&buffer_lock);
	return address;
}

/* PA allocations have their own inventory: their address is physical,
 * and must never be matched against the MVA table above. */
static void *owned_pa_buffer(uint64_t off, size_t len)
{
	void *address = (void *)(intptr_t)-E_INVAL;

	rt_lock_take(&buffer_lock);
	for (unsigned i = 0; i < MTKVCU_SERVICE_BUFFERS; ++i) {
		if (pa_buffers[i].va && mmu_codec_inside(pa_buffers[i].pa, pa_buffers[i].bytes, off, len)) {
			address = (void *)(pa_buffers[i].va + (uintptr_t)(off - pa_buffers[i].pa));
			break;
		}
	}
	rt_lock_give(&buffer_lock);
	return address;
}

/* A buffer by its IO address: the service's own, or the driver's for a
 * picture, which mtkvcu then maps here. */
static void *map_buffer(uint64_t off, size_t len)
{
	struct mtkvcu_map req = { .offset = off, .len = len };
	void *address = owned_buffer(off, len);
	uint32_t got = 0;
	int rc;

	if ((intptr_t)address != -E_INVAL)
		return address;
	rc = plat_vcu_ioctl(service.file, IOCTL_MTKVCU_MAP, &req, sizeof(req), &req, sizeof(req), &got);
	if (rc < 0)
		return (void *)(intptr_t)rc;
	return got == sizeof(req) && req.va ? (void *)(uintptr_t)req.va : (void *)(intptr_t)-E_IO;
}

static int64_t service_buffer(struct mtkvcu_call *call, struct mem_obj *obj, int allocate)
{
	struct mem_obj m = *obj;
	size_t bytes = 0;
	uint8_t *p = NULL;
	unsigned i;
	uint32_t got = 0;
	int rc = -E_INVAL;

	rt_lock_take(&buffer_lock);
	for (i = 0; i < MTKVCU_SERVICE_BUFFERS; ++i) {
		if (allocate ? !buffers[i].va : buffers[i].va && buffers[i].iova == mmu_codec_address(obj->iova))
			break;
	}
	if (i == MTKVCU_SERVICE_BUFFERS) {
		rc = allocate ? -E_NOMEM : -E_INVAL;
		goto out;
	}
	if (allocate) {
		if (!m.len || m.len > MMU_CODEC_BYTES)
			goto out;
		bytes = (m.len + PLAT_PAGE - 1) & ~(size_t)(PLAT_PAGE - 1);
		p = plat_map(bytes, SERVICE_PROT);
		if (!p) {
			rc = -E_NOMEM;
			goto out;
		}
		m.va = (uintptr_t)p;
		m.iova = m.pa = 0;
	} else {
		m.va = buffers[i].va;
		m.iova = buffers[i].iova;
	}
	memcpy(call->arg, &m, sizeof(m));
	rc = plat_vcu_ioctl(service.file, IOCTL_MTKVCU_CALL, call, sizeof(*call), call, sizeof(*call), &got);
	if (!rc)
		rc = got == sizeof(*call) ? call->result : -E_IO;
	if (rc) {
		if (p)
			plat_release(p, bytes);
		goto out;
	}
	memcpy(&m, call->arg, sizeof(m));
	if (allocate) {
		if (m.va != (uintptr_t)p || !m.iova || m.len != obj->len) {
			/* The system buffer did not round trip. Do not reuse pages
			 * which the device may have retained. */
			rc = -E_IO;
			goto out;
		}
		buffers[i].va = (uintptr_t)p;
		buffers[i].iova = m.iova;
		buffers[i].bytes = bytes;
	} else {
		plat_release((void *)buffers[i].va, buffers[i].bytes);
		memset(&buffers[i], 0, sizeof(buffers[i]));
	}
	*obj = m;
out:
	rt_lock_give(&buffer_lock);
	return rc;
}

/* Allocate and own one page for a stock VCU_PA_ALLOCATION. The stock free
 * names it by pa, with that in iova too and the page's length
 * (libvcodec_utility_v3a.so 0x15264-0x152d0; mtk_vcodec_mem.c:579). */
static int64_t service_pa_buffer(struct mtkvcu_call *call, struct mem_obj *obj, int allocate)
{
	struct mem_obj m = *obj;
	size_t bytes = PLAT_PAGE;
	uint8_t *p = NULL;
	unsigned i;
	uint32_t got = 0;
	int rc = -E_INVAL;

	if (!allocate && !obj->pa)
		return -E_INVAL;
	rt_lock_take(&buffer_lock);
	for (i = 0; i < MTKVCU_SERVICE_BUFFERS; ++i) {
		if (allocate ? !pa_buffers[i].va : pa_buffers[i].va && pa_buffers[i].pa == obj->pa)
			break;
	}
	if (i == MTKVCU_SERVICE_BUFFERS) {
		rc = allocate ? -E_NOMEM : -E_INVAL;
		goto out;
	}
	if (allocate) {
		if (!m.len || m.len > PLAT_PAGE)
			goto out;
		p = plat_map(bytes, SERVICE_PROT);
		if (!p) {
			rc = -E_NOMEM;
			goto out;
		}
		m.va = (uintptr_t)p;
		m.iova = 0;
		m.pa = 0;
	} else {
		m.va = pa_buffers[i].va;
		m.iova = 0;
		m.pa = pa_buffers[i].pa;
		m.len = pa_buffers[i].len;
	}
	memcpy(call->arg, &m, sizeof(m));
	rc = plat_vcu_ioctl(service.file, IOCTL_MTKVCU_CALL, call, sizeof(*call), call, sizeof(*call), &got);
	if (!rc)
		rc = got == sizeof(*call) ? call->result : -E_IO;
	if (rc) {
		if (p)
			plat_release(p, bytes);
		goto out;
	}
	memcpy(&m, call->arg, sizeof(m));
	if (allocate) {
		if (m.va != (uintptr_t)p || !m.pa || m.iova || m.len != obj->len) {
			/* The driver may have pinned this page; do not recycle it. */
			rc = -E_IO;
			goto out;
		}
		pa_buffers[i].va = (uintptr_t)p;
		pa_buffers[i].pa = m.pa;
		pa_buffers[i].bytes = bytes;
		pa_buffers[i].len = m.len;
	} else {
		plat_release((void *)pa_buffers[i].va, pa_buffers[i].bytes);
		memset(&pa_buffers[i], 0, sizeof(pa_buffers[i]));
	}
	*obj = m;
out:
	rt_lock_give(&buffer_lock);
	return rc;
}

/* Flatten the stock ioctl's nested gce_cmds into one owned request. Once
 * built, the buffer contains no caller pointers and is not changed during
 * DeviceIoControl. */
static int64_t service_gce_submit(const void *arg)
{
	struct gce_cmdq_obj obj;
	const struct gce_cmds *cmds;
	struct mtkvcu_gce_submit *request;
	struct mtkvcu_gce_op *ops;
	struct mtkvcu_gce_reply reply = {0};
	uintptr_t address;
	uint32_t count, got = 0;
	size_t bytes;
	int rc;

	if (!arg)
		return -E_INVAL;
	memcpy(&obj, arg, sizeof(obj));
	if (obj.secure)
		return -E_ACCES;
	if ((uint64_t)(uintptr_t)obj.cmds_user_ptr != obj.cmds_user_ptr)
		return -E_INVAL;
	address = (uintptr_t)obj.cmds_user_ptr;
	if (address < PLAT_PAGE || (address & (_Alignof(struct gce_cmds) - 1)) ||
	    address > UINTPTR_MAX - sizeof(struct gce_cmds))
		return -E_INVAL;
	cmds = (const struct gce_cmds *)address;
	memcpy(&count, (const uint8_t *)cmds + offsetof(struct gce_cmds, cmd_cnt), sizeof(count));
	if (count > VCODEC_CMDQ_CMD_MAX ||
	    (uint64_t)count > (UINT32_MAX - sizeof(*request)) / sizeof(*ops))
		return -E_INVAL;

	bytes = sizeof(*request) + (size_t)count * sizeof(*ops);
	request = rt_malloc(bytes);
	if (!request)
		return -E_NOMEM;
	request->handle = obj.gce_handle;
	request->order = obj.flush_order;
	request->codec = obj.codec_type;
	request->core = obj.core_id;
	request->count = count;
	ops = (struct mtkvcu_gce_op *)(request + 1);
	for (uint32_t i = 0; i < count; ++i) {
		struct mtkvcu_gce_op op = {0};

		op.addr = cmds->addr[i];
		op.data = cmds->data[i];
		op.mask = cmds->mask[i];
		op.dma_offset = cmds->dma_offset[i];
		op.dma_size = cmds->dma_size[i];
		op.opcode = cmds->cmd[i];
		if (op.opcode >= CMD_MAX) {
			rc = -E_INVAL;
			goto out;
		}
		if (op.opcode == CMD_SEC_WRITE) {
			rc = -E_ACCES;
			goto out;
		}
		if (op.dma_size && op.dma_offset > UINT32_MAX - op.dma_size) {
			rc = -E_INVAL;
			goto out;
		}
		ops[i] = op;
	}

	rc = plat_vcu_ioctl(service.file, IOCTL_MTKVCU_GCE_SUBMIT, request, (uint32_t)bytes,
			    &reply, sizeof(reply), &got);
	if (rc >= 0)
		rc = got == sizeof(reply) ? reply.result : -E_IO;
out:
	rt_free(request);
	return rc;
}

static int64_t service_ioctl(void *opaque, uint64_t cmd, void *arg)
{
	struct mtkvcu_call call = {0};
	uint32_t got = 0, len = (cmd >> 16) & 0x3fffu;
	unsigned nr = VCU_IOC_NR(cmd);
	int rc;

	(void)opaque;
	if (cmd > UINT32_MAX || ((cmd >> 8) & 255) != 'v')
		return -E_NOTTY;
	if (nr == VCU_GET_LOG_OBJECT_NR || nr == VCU_SET_LOG_OBJECT_NR || cmd == VCU_CACHE_FLUSH_ALL)
		len = 0; /* no payload in the Windows log-wait contract, nor in mtk_vcu.c:2784 */
	if (len > sizeof(call.arg) || (len && !arg))
		return -E_INVAL;
	if (nr == VCU_IOC_NR(VCU_GCE_SET_CMD_FLUSH)) {
		if (cmd != VCU_GCE_SET_CMD_FLUSH || len != sizeof(struct gce_cmdq_obj))
			return -E_INVAL;
		return service_gce_submit(arg);
	}
	if (cmd == VCU_SET_MMAP_TYPE) {
		uint32_t kind = ((struct map_obj *)arg)->map_type;
		if (kind > MAP_TYPE_SHMEM_MM_PA)
			return -E_INVAL;
		__atomic_store_n(&map_type, kind, __ATOMIC_RELEASE);
		return 0;
	}
	call.cmd = (uint32_t)cmd;
	if (cmd == VCU_MVA_ALLOCATION || cmd == VCU_UBE_MVA_ALLOCATION)
		return service_buffer(&call, arg, 1);
	if (cmd == VCU_MVA_FREE || cmd == VCU_UBE_MVA_FREE)
		return service_buffer(&call, arg, 0);
	if (cmd == VCU_PA_ALLOCATION)
		return service_pa_buffer(&call, arg, 1);
	if (cmd == VCU_PA_FREE)
		return service_pa_buffer(&call, arg, 0);
	if (len)
		memcpy(call.arg, arg, len);
	rc = plat_vcu_ioctl(service.file, IOCTL_MTKVCU_CALL, &call, sizeof(call), &call, sizeof(call), &got);
	if (rc < 0)
		return rc;
	if (got != sizeof(call) || call.cmd != cmd)
		return -E_IO;
	/* The daemon also reads answers to its CHECK_CODEC_ID request in
	 * SET_OBJECT's buffer even though Linux encodes it as write-only. */
	if (call.result >= 0 && (cmd == VCU_SET_OBJECT || (cmd & ((uint64_t)VCU_IOC_R << 30))) && len)
		memcpy(arg, call.arg, len);
	return call.result;
}

static void *service_map(void *opaque, void *addr, size_t len, int prot, uint64_t off)
{
	uint32_t got = 0;
	void *page;
	int rc;

	(void)opaque;
	if (!len || off > UINT64_MAX - len || (prot & PLAT_X))
		return (void *)(intptr_t)-E_INVAL;
	uint32_t type = __atomic_load_n(&map_type, __ATOMIC_ACQUIRE);
	if (type == MAP_TYPE_SHMEM_MM || type == MAP_TYPE_SHMEM_MM_CACHEABLE)
		return addr ? (void *)(intptr_t)-E_INVAL : map_buffer(off, len);
	/* The library maps a page it allocated by the plain physical address,
	 * with no type set (0x14d98-0x14de8; mtk_vcu.c:2324). */
	page = addr ? (void *)(intptr_t)-E_INVAL : owned_pa_buffer(off, len);
	if ((intptr_t)page != -E_INVAL)
		return page;
	if (off >= MAP_SHMEM_MM_BASE && off < MAP_SHMEM_PA_BASE) {
		uint64_t base = off >= MAP_SHMEM_MM_CACHEABLE_BASE ? MAP_SHMEM_MM_CACHEABLE_BASE : MAP_SHMEM_MM_BASE;
		return addr ? (void *)(intptr_t)-E_INVAL : map_buffer(off - base, len);
	}
	if (off == MAP_SHMEM_COMMIT_BASE && len <= VCU_SHMEM_SIZE) {
		/* remap_shmem commits the library's writable segment in place.
		 * Only the service's existing pages are ever passed to KMDF. */
		uint8_t *p = addr ? addr : service.dmem;
		struct mtkvcu_shmem req = { (uintptr_t)p, len };
		rc = plat_vcu_ioctl(service.file, IOCTL_MTKVCU_SHMEM, &req, sizeof(req), 0, 0, &got);
		if (rc < 0 || got)
			return (void *)(intptr_t)(rc < 0 ? rc : -E_IO);
		return p;
	}
	if (addr)
		return (void *)(intptr_t)-E_INVAL;
	if (off >= MAP_SHMEM_ALLOC_BASE && off + len <= MAP_SHMEM_ALLOC_BASE + VCU_SHMEM_SIZE)
		return service.dmem + (off - MAP_SHMEM_ALLOC_BASE);
	if (off >= MTKVCU_VDEC_REG_BASE && off + len <= MTKVCU_VDEC_REG_BASE + MTKVCU_VDEC_REG_BYTES) {
		struct mtkvcu_vdec_reg32 req = {0};
		uint32_t offset = (uint32_t)(off - MTKVCU_VDEC_REG_BASE);

		if (((offset | len) & (PLAT_PAGE - 1)) ||
		    (prot != PLAT_R && prot != (PLAT_R | PLAT_W)))
			return (void *)(intptr_t)-E_INVAL;
		rc = plat_vcu_ioctl(service.file, IOCTL_MTKVCU_VDEC_REG32, &req, sizeof(req), &req, sizeof(req), &got);
		if (rc < 0)
			return (void *)(intptr_t)rc;
		if (got != sizeof(req) || req.op != MTKVCU_VDEC_REG_QUERY || req.offset || req.reserved ||
		    req.value != MTKVCU_VDEC_REG_ABI)
			return (void *)(intptr_t)-E_IO;
		return plat_vcu_reg_map(service.file, offset, len, prot);
	}
	return (void *)(intptr_t)-E_INVAL;
}

static int service_unmap(void *opaque, void *ptr, size_t len)
{
	/* The committed data belongs to the library. Release only the
	 * register-window markers that the service reserved. */
	int r;

	(void)opaque;
	r = plat_vcu_reg_unmap(ptr, len);
	return r < 0 ? r : 0;
}

int vcu_service_start(intptr_t file)
{
	static const char *const names[] = { "/dev/vcu", "/dev/vpu" };

	if (file < 0 || service.dmem)
		return -E_INVAL;
	service.dmem = plat_map(VCU_SHMEM_SIZE, PLAT_R | PLAT_W);
	if (!service.dmem)
		return -E_NOMEM;
	service.file = file;
	for (unsigned i = 0; i < 2; ++i) {
		struct vfs_dev dev = { .path = names[i], .ioctl = service_ioctl,
				       .mmap = service_map, .munmap = service_unmap };
		vfs_add_dev(&dev);
	}
	return 0;
}
