/* SPDX-License-Identifier: GPL-2.0 */
/*
 * mtkvcu.sys's device interface for the codec service, the Windows form
 * of /dev/vcu. Only SYSTEM may open it, one handle at a time (the INF
 * sets both). No Windows header is needed: vcuhost includes this too.
 */
#ifndef MTKVCU_IOCTL_H
#define MTKVCU_IOCTL_H

/* The kernel build has no <stdint.h> of its own (the compiler's is the
 * user-mode runtime's), so mtkvcu gets the few types it needs here. */
#ifdef _KERNEL_MODE
#ifndef VCU_KERNEL_STDINT
#define VCU_KERNEL_STDINT
typedef signed __int8 int8_t;
typedef unsigned __int8 uint8_t;
typedef unsigned __int16 uint16_t;
typedef __int32 int32_t;
typedef unsigned __int32 uint32_t;
typedef __int64 int64_t;
typedef unsigned __int64 uint64_t;
#endif
#else
#include <stdint.h>
#endif

/* {320afe6d-2f93-4e20-9647-ef713955f1a9} */
#define MTKVCU_INTERFACE_GUID_INIT \
	{ 0x320afe6d, 0x2f93, 0x4e20, { 0x96, 0x47, 0xef, 0x71, 0x39, 0x55, 0xf1, 0xa9 } }

/* CTL_CODE(FILE_DEVICE_UNKNOWN, fn, METHOD_BUFFERED, FILE_ANY_ACCESS) */
#define MTKVCU_CTL(fn) ((0x22u << 16) | ((uint32_t)(fn) << 2))

/* One /dev/vcu ioctl: cmd is its Linux number (vcu_uapi.h), arg its
 * structure in and out, result the value the Linux ioctl would return
 * (0 or a negative errno). */
#define IOCTL_MTKVCU_CALL MTKVCU_CTL(0x900)
#define MTKVCU_ARG_MAX 256
struct mtkvcu_call {
	uint32_t cmd;
	int32_t result;
	unsigned char arg[MTKVCU_ARG_MAX];
};

/* The service's buffers (VCU_MVA_ALLOCATION, VCU_PA_ALLOCATION) at a time:
 * the stock daemon takes 27 for an H.264 decoder and 24 for an HEVC one. */
#define MTKVCU_SERVICE_BUFFERS 512u

/* The daemon's shared memory is its library's writable data where it is
 * (the SHMEM_COMMIT mapping over it, see vcodec/host/vcu_fake.c): the
 * driver locks those pages of the caller and reads the messages' data
 * there. Once per handle. */
#define IOCTL_MTKVCU_SHMEM MTKVCU_CTL(0x901)
struct mtkvcu_shmem {
	uint64_t va;
	uint64_t len;
};

/* A buffer of the driver's in the service's address space: the stock
 * files map a picture's data by the IO address its message carries. In:
 * offset, that address (below 4 GiB the codecs' bank is added), and len,
 * all of it in one live buffer. Out: va, which is there until the driver
 * frees the buffer or the handle closes; there is no unmap. Never
 * registers: those take the transfers below. */
#define IOCTL_MTKVCU_MAP MTKVCU_CTL(0x902)
struct mtkvcu_map {
	uint64_t offset;
	uint64_t len;
	uint64_t va;
};

/* LK's devinfo as VCU0's DVIN gave it at the start
 * (drivers/mtkvcu/vcu_devinfo.h), which the service serves as
 * /proc/device-tree/chosen/atag,devinfo. Out: the bytes, at most
 * MTKVCU_DEVINFO_MAX; the request's information is their length, 0 when
 * there is none (then no file). */
#define IOCTL_MTKVCU_DEVINFO MTKVCU_CTL(0x903)
#define MTKVCU_DEVINFO_MAX 1604

/* A copied, flat GCE command batch. The request is followed by count ops;
 * the nested daemon pointer never crosses the service boundary. */
#define IOCTL_MTKVCU_GCE_SUBMIT MTKVCU_CTL(0x904)
struct mtkvcu_gce_submit {
	uint64_t handle;
	uint32_t order, codec, core, count;
};
struct mtkvcu_gce_op {
	uint64_t addr, data;
	uint32_t mask, dma_offset, dma_size;
	uint8_t opcode, reserved[3];
};
struct mtkvcu_gce_reply {
	int32_t result;
};

/* CPU register transfers through the VDEC driver's kernel mappings. An
 * offset is relative to the MT6789 VDEC aperture in the stock VCU node.
 * QUERY takes zero fields and returns the supported ABI in value.
 * READ takes a zero value and returns the word. WRITE takes the word.
 * The same service process must own the live decoder hardware lock for
 * transfers. No address in the driver's address space is returned. */
#define IOCTL_MTKVCU_VDEC_REG32 MTKVCU_CTL(0x905)
#define MTKVCU_VDEC_REG_BASE 0x16000000ull
#define MTKVCU_VDEC_REG_BYTES 0x40000u
#define MTKVCU_VDEC_REG_ABI 1u
enum mtkvcu_vdec_reg_op { MTKVCU_VDEC_REG_QUERY, MTKVCU_VDEC_REG_READ, MTKVCU_VDEC_REG_WRITE };
struct mtkvcu_vdec_reg32 {
	uint32_t offset, op, value, reserved;
};

#endif
