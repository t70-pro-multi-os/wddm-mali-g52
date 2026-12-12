/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The /dev/vcu contract between MediaTek's codec daemon (v3avpud) and the
 * kernel side, as the MT6789's kernel defines it (mtk_vcu_controls.h,
 * mtk_vcu.c, vcodec_ipi_msg.h, vdec_ipi_msg.h; GPL-2.0). The codec host
 * (vcodec/host) serves it to the stock daemon; the Windows driver
 * (drivers/mtkvcu) is the kernel side. Only what those use is here.
 */
#ifndef VCU_UAPI_H
#define VCU_UAPI_H

/* The kernel build has no <stdint.h> of its own (the compiler's is the
 * user-mode runtime's), so mtkvcu gets the few types it needs here. */
#ifdef _KERNEL_MODE
#ifndef VCU_KERNEL_STDINT
#define VCU_KERNEL_STDINT
typedef unsigned __int8 uint8_t;
typedef __int32 int32_t;
typedef unsigned __int32 uint32_t;
typedef __int64 int64_t;
typedef unsigned __int64 uint64_t;
#endif
#else
#include <stdint.h>
#endif

/* ioctl numbers, Linux encoding: dir << 30 | size << 16 | 'v' << 8 | nr. */
#define VCU_IOC(dir, nr, size) (((uint32_t)(dir) << 30) | ((uint32_t)(size) << 16) | (0x76u << 8) | (nr))
#define VCU_IOC_W 1u
#define VCU_IOC_R 2u
#define VCU_IOC_WR 3u
#define VCU_IOC_NR(c) ((c) & 0xffu)

#define SHARE_BUF_SIZE 64
#define VCODEC_CMDQ_CMD_MAX 2048

struct share_obj {
	int32_t id;
	uint32_t len;
	unsigned char share_buf[SHARE_BUF_SIZE];
};

struct mem_obj {
	uint64_t iova;
	uint32_t len;
	uint64_t pa;
	uint64_t va;
};

struct map_obj {
	uint32_t map_buf;
	uint32_t map_type;
	uint64_t reserved;
};

struct gce_cmds {
	uint8_t cmd[VCODEC_CMDQ_CMD_MAX];
	uint64_t addr[VCODEC_CMDQ_CMD_MAX];
	uint64_t data[VCODEC_CMDQ_CMD_MAX];
	uint32_t mask[VCODEC_CMDQ_CMD_MAX];
	uint32_t dma_offset[VCODEC_CMDQ_CMD_MAX];
	uint32_t dma_size[VCODEC_CMDQ_CMD_MAX];
	uint32_t cmd_cnt;
};

struct gce_cmdq_obj {
	uint64_t cmds_user_ptr;
	uint64_t gce_handle;
	uint32_t flush_order;
	uint32_t codec_type;
	uint32_t core_id;
	uint32_t secure;
};

struct gce_obj {
	uint64_t gce_handle;
	uint32_t flush_order;
	uint32_t codec_type;
};

enum gce_cmd_id {
	CMD_READ = 0,
	CMD_WRITE,
	CMD_POLL_REG,
	CMD_WAIT_EVENT,
	CMD_MEM_MV,
	CMD_POLL_ADDR,
	CMD_SEC_WRITE,
	CMD_MAX
};

#define VCU_SET_OBJECT VCU_IOC(VCU_IOC_W, 0, sizeof(struct share_obj))
#define VCU_MVA_ALLOCATION VCU_IOC(VCU_IOC_WR, 1, sizeof(struct mem_obj))
#define VCU_MVA_FREE VCU_IOC(VCU_IOC_WR, 2, sizeof(struct mem_obj))
#define VCU_CACHE_FLUSH_ALL VCU_IOC(VCU_IOC_WR, 3, sizeof(struct mem_obj))
#define VCU_CACHE_FLUSH_BUFF VCU_IOC(VCU_IOC_WR, 4, sizeof(struct mem_obj))
#define VCU_CACHE_INVALIDATE_BUFF VCU_IOC(VCU_IOC_WR, 5, sizeof(struct mem_obj))
#define VCU_PA_ALLOCATION VCU_IOC(VCU_IOC_WR, 6, sizeof(struct mem_obj))
#define VCU_PA_FREE VCU_IOC(VCU_IOC_WR, 7, sizeof(struct mem_obj))
#define VCU_GCE_SET_CMD_FLUSH VCU_IOC(VCU_IOC_W, 8, sizeof(struct gce_cmdq_obj))
#define VCU_GCE_WAIT_CALLBACK VCU_IOC(VCU_IOC_W, 9, sizeof(struct gce_obj))
#define VCU_GET_OBJECT VCU_IOC(VCU_IOC_WR, 10, sizeof(struct share_obj))
#define VCU_GET_LOG_OBJECT_NR 11
#define VCU_SET_LOG_OBJECT_NR 12
#define VCU_SET_MMAP_TYPE VCU_IOC(VCU_IOC_W, 13, sizeof(struct map_obj))
#define VCU_UBE_MVA_ALLOCATION VCU_IOC(VCU_IOC_WR, 17, sizeof(struct mem_obj))
#define VCU_UBE_MVA_FREE VCU_IOC(VCU_IOC_WR, 18, sizeof(struct mem_obj))

/* mmap offsets (the page offset times the page size). */
#define VCU_SHMEM_SIZE 0x80000u
#define MAP_PA_BASE_1GB 0x40000000ull		/* below: register windows */
#define MAP_SHMEM_ALLOC_BASE 0x80000000ull
#define MAP_SHMEM_COMMIT_BASE 0x88000000ull
#define MAP_SHMEM_MM_BASE 0x2000000000ull
#define MAP_SHMEM_MM_CACHEABLE_BASE 0x4000000000ull
#define MAP_SHMEM_PA_BASE 0x8000000000ull
#define MAP_TYPE_NONE 0
#define MAP_TYPE_SHMEM_MM 1
#define MAP_TYPE_SHMEM_MM_CACHEABLE 2
#define MAP_TYPE_SHMEM_MM_PA 3

/* IPI channels and the daemon's three receive queues. */
enum ipi_id {
	IPI_VCU_INIT = 0,
	IPI_VDEC_COMMON,
	IPI_VDEC_RESOURCE,
	IPI_VENC_COMMON,
	IPI_MDP,
	IPI_MDP_1,
	IPI_MDP_2,
	IPI_MDP_3,
	IPI_CAMERA,
	IPI_MAX = 20,
};
enum vcu_codec_ipi_type { VCU_VDEC = 0, VCU_VENC, VCU_RESOURCE, VCU_CODEC_MAX };

#if defined(_MSC_VER) && !defined(__cplusplus)
#define VCU_INLINE static __inline
#else
#define VCU_INLINE static inline
#endif

VCU_INLINE unsigned int ipi_id_to_inst_id(int id)
{
	if (id == IPI_VDEC_RESOURCE)
		return VCU_RESOURCE;
	if (id < IPI_VENC_COMMON && id >= IPI_VCU_INIT)
		return VCU_VDEC;
	return VCU_VENC;
}

/* IPI_VCU_INIT: the daemon's hello (and, with signaled 0, its goodbye). */
#define VCU_FW_VER_LEN 16
struct vcu_run_msg {
	uint32_t signaled;
	char fw_ver[VCU_FW_VER_LEN];
	uint32_t dec_capability;
	uint32_t enc_capability;
};

/* Message id bases. */
#define IPIMSG_NO_INST_OFFSET 0x100
#define AP_IPIMSG_VDEC_SEND_BASE 0xA000
#define VCU_IPIMSG_VDEC_ACK_BASE 0xB000
#define VCU_IPIMSG_VDEC_SEND_BASE 0xC000
#define AP_IPIMSG_VDEC_ACK_BASE 0xD000
#define VCU_IPIMSG_VDEC_SEND_ASYNC_BASE 0xE000
#define AP_IPIMSG_VENC_SEND_BASE 0x1000
#define VCU_IPIMSG_VENC_ACK_BASE 0x2000
#define VCU_IPIMSG_VENC_SEND_BASE 0x3000
#define AP_IPIMSG_VENC_ACK_BASE 0x4000

enum vdec_ipi_msg_id {
	AP_IPIMSG_DEC_INIT = AP_IPIMSG_VDEC_SEND_BASE,
	AP_IPIMSG_DEC_START,
	AP_IPIMSG_DEC_DEINIT,
	AP_IPIMSG_DEC_RESET,
	AP_IPIMSG_DEC_SET_PARAM,
	AP_IPIMSG_DEC_FRAME_BUFFER,
	AP_IPIMSG_DEC_QUERY_CAP = AP_IPIMSG_VDEC_SEND_BASE + IPIMSG_NO_INST_OFFSET,
	AP_IPIMSG_DEC_BACKUP,
	AP_IPIMSG_DEC_RESUME,
	AP_IPIMSG_DEC_PWR_CTRL,
	VCU_IPIMSG_DEC_INIT_DONE = VCU_IPIMSG_VDEC_ACK_BASE,
	VCU_IPIMSG_DEC_START_DONE,
	VCU_IPIMSG_DEC_DEINIT_DONE,
	VCU_IPIMSG_DEC_RESET_DONE,
	VCU_IPIMSG_DEC_SET_PARAM_DONE,
	VCU_IPIMSG_DEC_DONE,
	VCU_IPIMSG_DEC_QUERY_CAP_DONE = VCU_IPIMSG_VDEC_ACK_BASE + IPIMSG_NO_INST_OFFSET,
	VCU_IPIMSG_DEC_BACKUP_DONE,
	VCU_IPIMSG_DEC_RESUME_DONE,
	VCU_IPIMSG_DEC_PWR_CTRL_DONE,
	VCU_IPIMSG_DEC_PUT_FRAME_BUFFER = VCU_IPIMSG_VDEC_SEND_BASE,
	VCU_IPIMSG_DEC_LOCK_CORE,
	VCU_IPIMSG_DEC_UNLOCK_CORE,
	VCU_IPIMSG_DEC_LOCK_LAT,
	VCU_IPIMSG_DEC_UNLOCK_LAT,
	VCU_IPIMSG_DEC_MEM_ALLOC,
	VCU_IPIMSG_DEC_MEM_FREE,
	VCU_IPIMSG_DEC_WAITISR,
	VCU_IPIMSG_DEC_CHECK_CODEC_ID,
	VCU_IPIMSG_DEC_GET_KERNEL_PARAM,
	VCU_IPIMSG_DEC_SMI_DBG_DUMP,
	VCU_IPIMSG_DEC_GET_FRAME_BUFFER,
	VCU_IPIMSG_DEC_SLICE_DONE_ISR,
};

enum vdec_get_param_type {
	GET_PARAM_VDEC_CAP_SUPPORTED_FORMATS,
	GET_PARAM_VDEC_CAP_FRAME_SIZES,
	GET_PARAM_VDEC_CAP_FRAMEINTERVALS,
	GET_PARAM_VDEC_CAP_MAX_BUF_INFO,
};

/* 64-bit kernel layout of the decoder messages' common head. */
struct vdec_msg_head {
	uint32_t msg_id;
	uint32_t ctx_id;
	uint64_t ap_inst_addr;
	int32_t status;
	uint32_t reserved;
};

struct vdec_ap_ipi_query_cap {
	struct vdec_msg_head h;
	uint64_t ap_data_addr;
	uint32_t id;
};

struct vdec_vcu_ipi_query_cap_ack {
	struct vdec_msg_head h;
	uint64_t ap_data_addr;
	uint64_t vcu_data_addr;
	uint32_t id;
};

struct vdec_vcu_ipi_ack {
	struct vdec_msg_head h;
	int32_t id;
	uint32_t data;
	uint64_t payload;
};

#define MTK_MAX_DEC_CODECS_SUPPORT 128

struct mtk_video_fmt {
	uint32_t fourcc;
	uint32_t type;		/* 0 coded (decoder input), 1 encoder output, 2 frame */
	uint32_t num_planes;
	uint32_t reserved;
};

struct mtk_codec_framesizes {
	uint32_t fourcc;
	uint32_t profile;
	uint32_t level;
	uint32_t reserved;
	struct {
		uint32_t min_width, max_width, step_width;
		uint32_t min_height, max_height, step_height;
	} stepwise;
};

#endif
