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
		/* No page-offset truncation in the AArch64 mmap ABI. */
		uint32_t kind = ((struct map_obj *)arg)->map_type;
		return kind <= MAP_TYPE_SHMEM_MM_PA ? 0 : -E_INVAL;
	}
	call.cmd = (uint32_t)cmd;
	if (len)
		memcpy(call.arg, arg, len);
	rc = plat_vcu_ioctl(service.file, IOCTL_MTKVCU_CALL, &call, sizeof(call), &call, sizeof(call), &got);
	if (rc < 0)
		return rc;
	if (got != sizeof(call) || call.cmd != cmd)
		return -E_IO;
	if (call.result >= 0 && (cmd & ((uint64_t)VCU_IOC_R << 30)) && len)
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
