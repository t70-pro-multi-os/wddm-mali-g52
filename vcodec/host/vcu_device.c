// SPDX-License-Identifier: GPL-2.0
/* Windows service transport for the two names used by v3avpud. One open
 * file object owns the daemon's shared pages and every IPI receiver. */
#include "rt.h"
#include "vcu_driver.h"
#include "vcu_uapi.h"
#include "mtkvcu_ioctl.h"

static struct {
	intptr_t file;
	uint8_t *dmem;
} service;

/* Frequently requested objects are mapped a page at a time. Only return
 * virtual addresses from allocations made by this service process. */
#define SERVICE_BUFFERS 128u
static struct {
	uintptr_t va;
	uint64_t iova;
	size_t bytes;
} buffers[SERVICE_BUFFERS];
static rt_lock buffer_lock;
static uint32_t map_type;

static void *owned_buffer(uint64_t off, size_t len)
{
	void *address = (void *)(intptr_t)-E_INVAL;

	rt_lock_take(&buffer_lock);
	for (unsigned i = 0; i < SERVICE_BUFFERS; ++i) {
		uint64_t base = buffers[i].iova;

		if (!buffers[i].va || buffers[i].bytes < len)
			continue;
		if (off <= UINT32_MAX)
			base &= UINT32_MAX;
		if (off >= base && off - base <= buffers[i].bytes - len) {
			address = (void *)(buffers[i].va + (uintptr_t)(off - base));
			break;
		}
	}
	rt_lock_give(&buffer_lock);
	return address;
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
	for (i = 0; i < SERVICE_BUFFERS; ++i) {
		if (allocate ? !buffers[i].va : buffers[i].va && buffers[i].iova == obj->iova)
			break;
	}
	if (i == SERVICE_BUFFERS) {
		rc = allocate ? -E_NOMEM : -E_INVAL;
		goto out;
	}
	if (allocate) {
		if (!m.len || m.len > 64u * 1024 * 1024)
			goto out;
		bytes = (m.len + PLAT_PAGE - 1) & ~(size_t)(PLAT_PAGE - 1);
		p = plat_map(bytes, PLAT_R | PLAT_W);
		if (!p) {
			rc = -E_NOMEM;
			goto out;
		}
		m.va = (uintptr_t)p;
		m.iova = m.pa = 0;
	} else {
		m.va = buffers[i].va;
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

static int64_t service_ioctl(void *opaque, uint64_t cmd, void *arg)
{
	struct mtkvcu_call call = {0};
	uint32_t got = 0, len = (cmd >> 16) & 0x3fffu;
	unsigned nr = VCU_IOC_NR(cmd);
	int rc;

	(void)opaque;
	if (cmd > UINT32_MAX || ((cmd >> 8) & 255) != 'v')
		return -E_NOTTY;
	if (nr == VCU_GET_LOG_OBJECT_NR || nr == VCU_SET_LOG_OBJECT_NR)
		len = 0; /* no payload in the Windows log-wait contract */
	if (len > sizeof(call.arg) || (len && !arg))
		return -E_INVAL;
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
	int rc;

	(void)opaque;
	if (!len || off > UINT64_MAX - len || (prot & PLAT_X))
		return (void *)(intptr_t)-E_INVAL;
	uint32_t type = __atomic_load_n(&map_type, __ATOMIC_ACQUIRE);
	if (type == MAP_TYPE_SHMEM_MM || type == MAP_TYPE_SHMEM_MM_CACHEABLE)
		return addr ? (void *)(intptr_t)-E_INVAL : owned_buffer(off, len);
	if (type == MAP_TYPE_SHMEM_MM_PA)
		return (void *)(intptr_t)-E_INVAL;
	if (off >= MAP_SHMEM_MM_BASE && off < MAP_SHMEM_PA_BASE) {
		uint64_t base = off >= MAP_SHMEM_MM_CACHEABLE_BASE ? MAP_SHMEM_MM_CACHEABLE_BASE : MAP_SHMEM_MM_BASE;
		return addr ? (void *)(intptr_t)-E_INVAL : owned_buffer(off - base, len);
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
	if (off < MAP_PA_BASE_1GB && off + len <= MAP_PA_BASE_1GB) {
		struct mtkvcu_map req = { off, len, 0 };
		rc = plat_vcu_ioctl(service.file, IOCTL_MTKVCU_MAP, &req, sizeof(req), &req, sizeof(req), &got);
		if (rc < 0)
			return (void *)(intptr_t)rc;
		if (got != sizeof(req) || !req.va || req.len != len || req.offset != off)
			return (void *)(intptr_t)-E_IO;
		return (void *)(uintptr_t)req.va;
	}
	return (void *)(intptr_t)-E_INVAL;
}

static int service_unmap(void *opaque, void *ptr, size_t len)
{
	/* The committed data belongs to the library. The handle owns any
	 * mappings that a driver retains for later IPI callbacks. */
	(void)opaque;
	(void)ptr;
	(void)len;
	return 0;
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
