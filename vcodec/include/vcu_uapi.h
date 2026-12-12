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

/*
 * A decoder instance (vdec_ipi_msg.h, vcodec_ipi_msg.h, vdec_vcu_if.c,
 * vdec_common_if.c). The AP opens it with AP_IPIMSG_DEC_INIT, whose answer
 * names the daemon's instance and its VSI, a structure in the shared
 * memory both sides read and write; each AP_IPIMSG_DEC_START decodes the
 * bitstream the VSI names into the frame buffer it names. While it
 * decodes, the daemon asks the AP on the same IPI id to check the codec,
 * to take and let go of the hardware and to wait for its interrupt; the
 * AP answers in the message itself (the kernel copies it back).
 */
enum mtk_codec_type { VDEC_H264 = 1, VDEC_H265, VDEC_HEIF, VDEC_VP8, VDEC_VP9, VDEC_MPEG4, VDEC_H263, VDEC_MPEG12 };
enum mtk_vdec_hw_id { MTK_VDEC_CORE = 0, MTK_VDEC_LAT = 1, MTK_VDEC_HW_NUM = 4 };
/* Who brings the frame buffers (vsi.input_driven, set by the daemon):
 * each START, a GET_FRAME_BUFFER request, or AP_IPIMSG_DEC_FRAME_BUFFER. */
enum vdec_input_driven { NON_INPUT_DRIVEN = 0, INPUT_DRIVEN_CB_FRM = 1, INPUT_DRIVEN_PUT_FRM = 2 };
enum vdec_reset_type { VDEC_FLUSH = 0, VDEC_DRAIN = 1, VDEC_DRAIN_EOS = 2 };
/* vsi.dec.vdec_changed_info */
#define VDEC_RES_CHANGE (1u << 0)
#define VDEC_REALLOC_MV_BUF (1u << 1)
#define VDEC_HW_NOT_SUPPORT (1u << 2)
#define VDEC_NEED_SEQ_HEADER (1u << 3)
#define VDEC_NEED_MORE_OUTPUT_BUF (1u << 4)
#define VDEC_CROP_CHANGED (1u << 5)
#define VDEC_OUTPUT_NOT_GENERATED (1u << 6)
/* vdec_fb_entry.flags */
#define VDEC_FB_EOS (1u << 0)
#define VDEC_FB_NO_GENERATED (1u << 1)
#define VDEC_FB_CROP_CHANGED (1u << 2)
/* AP_IPIMSG_DEC_SET_PARAM ids the AP sends (enum vdec_set_param_type). */
#define SET_PARAM_DECODE_MODE 0u
#define SET_PARAM_TOTAL_BITSTREAM_BUFQ_COUNT 8u
#define SET_PARAM_PUT_FB 14u
#define SET_PARAM_NO_REORDER 18u
#define SET_PARAM_DEC_PARAMS 20u

#define DEC_MAX_FB_NUM 64
#define DEC_MAX_BS_NUM 64
#define VDEC_MAX_PLANES 8	/* VIDEO_MAX_PLANES */

/* AP_IPIMSG_DEC_INIT: the head only, ap_inst_addr the AP's instance id. */
struct vdec_ap_ipi_init {
	struct vdec_msg_head h;
};

/* VCU_IPIMSG_DEC_INIT_DONE */
struct vdec_vcu_ipi_init_ack {
	struct vdec_msg_head h;
	uint64_t vcu_inst_addr;	/* the daemon's instance, and where its VSI is */
};

/* AP_IPIMSG_DEC_DEINIT, AP_IPIMSG_DEC_RESET (drain_type). */
struct vdec_ap_ipi_cmd {
	uint32_t msg_id;
	uint32_t ctx_id;
	uint64_t vcu_inst_addr;
	uint32_t drain_type;
	uint32_t reserved;
};

/* AP_IPIMSG_DEC_START: data[0] the bitstream buffer's size, [1] its bytes,
 * [2] its flags, [3..5] the fixed maximum frame size and mode. */
struct vdec_ap_ipi_dec_start {
	uint32_t msg_id;
	uint32_t ctx_id;
	uint64_t vcu_inst_addr;
	uint32_t data[6];
};

/* AP_IPIMSG_DEC_SET_PARAM, and AP_IPIMSG_DEC_FRAME_BUFFER on
 * IPI_VDEC_RESOURCE with a vdec_ipi_fb in data. */
struct vdec_ap_ipi_set_param {
	uint32_t msg_id;
	uint32_t ctx_id;
	uint64_t vcu_inst_addr;
	uint32_t id;
	uint32_t reserved;
	uint32_t data[10];
};

struct vdec_ipi_fb {
	uint64_t vdec_fb_va;	/* the frame buffer's index + 1; 0 none */
	uint64_t y_fb_dma;
	uint64_t c_fb_dma;
	uint64_t dma_general_addr;
	int32_t general_size;
	uint32_t reserved;	/* the frame buffer's index */
};

/* The VSI's lists: frame buffers by index + 1, bitstream buffers the same. */
struct vdec_fb_entry {
	uint64_t vdec_fb_va;
	uint64_t timestamp;
	uint16_t field;
	uint16_t frame_type;
	uint32_t flags;
};

struct ring_bs_list {
	uint64_t vdec_bs_va_list[DEC_MAX_BS_NUM];
	uint32_t read_idx;
	uint32_t write_idx;
	uint32_t count;
	uint32_t reserved;
};

struct ring_fb_list {
	struct vdec_fb_entry fb_list[DEC_MAX_FB_NUM];
	uint32_t read_idx;
	uint32_t write_idx;
	uint32_t count;
	uint32_t reserved;
};

struct mtk_dec_params {
	uint32_t dec_param_change;
	uint32_t decode_mode;
	uint32_t fixed_max_frame_size_width;
	uint32_t fixed_max_frame_size_height;
	uint32_t fixed_max_frame_buffer_mode;
	uint64_t crc_path;
	uint64_t golden_path;
	uint8_t wait_key_frame;
	uint8_t svp_mode;
	uint8_t custom_hdr_mode;
	uint8_t reserved;
	uint32_t operating_rate;
	uint32_t decode_error_handle_mode;
	uint32_t queued_frame_buf_count;
	int32_t priority;
	int32_t slice_count;
	uint32_t vpeek;
	uint32_t linecount_threshold_mode;
};

/* The sequence as the decoder sees it: pic_w and pic_h the picture,
 * buf_w and buf_h the frame buffer's (aligned), fb_sz each plane's bytes,
 * fourcc the frame buffer's layout. */
struct vdec_pic_info {
	uint32_t pic_w;
	uint32_t pic_h;
	uint32_t buf_w;
	uint32_t buf_h;
	uint32_t fb_sz[VDEC_MAX_PLANES];
	uint32_t bitdepth;
	uint32_t layout_mode;
	uint32_t fourcc;
	uint32_t field;
};

struct vdec_dec_info {
	uint32_t dpb_sz;
	uint32_t vdec_changed_info;
	uint64_t bs_dma;
	uint64_t bs_fd;
	uint64_t bs_non_acp_dma;
	uint64_t fb_dma[VDEC_MAX_PLANES];
	uint64_t fb_fd[VDEC_MAX_PLANES];
	uint64_t vdec_bs_va;	/* the bitstream buffer's index + 1 */
	uint64_t vdec_fb_va;	/* the frame buffer's index + 1; 0 none */
	uint32_t fb_num_planes;
	uint32_t index;		/* the frame buffer's index; 0xFF none */
	uint32_t error_map;
	uint32_t error_code[MTK_VDEC_HW_NUM];
	uint64_t timestamp;
};

struct vdec_rect {
	int32_t left, top;
	uint32_t width, height;
};

/* The VSI as the MT6789's kernel lays it out (4944 bytes); the AP uses the
 * fields up to ipi_blocked. */
struct vdec_vsi {
	struct ring_bs_list list_free_bs;
	struct ring_fb_list list_free;
	struct ring_fb_list list_disp;
	struct mtk_dec_params dec_params;
	struct vdec_dec_info dec;
	struct vdec_pic_info pic;
	uint32_t color_desc[18];	/* struct v4l2_mtk_color_desc */
	struct vdec_rect crop;
	uint32_t time_per_frame[2];	/* struct v4l2_fract */
	uint32_t aspect_ratio;
	uint32_t fix_buffers;
	uint32_t interlacing;
	uint32_t codec_type;
	uint8_t input_driven;
	uint8_t output_async;
	uint8_t output_async_handling;
	uint8_t low_pw_mode;
	uint8_t dynamic_low_latency;
	uint8_t in_group;
	uint8_t cpu_hint;
	uint8_t thermal_hint;
	int8_t crc_path[256];
	int8_t golden_path[256];
	uint64_t general_buf_dma;
	int32_t general_buf_fd;
	uint32_t general_buf_size;
	uint64_t meta_buf_dma;
	int32_t meta_buf_fd;
	uint32_t meta_buf_size;
	uint32_t ipi_blocked;
	uint32_t interlacing_fieldseq;
	uint8_t hdr10plus_buf[132];	/* struct hdr10plus_info */
	uint32_t hdr10_info[10];	/* struct v4l2_vdec_hdr10_info */
	uint8_t hdr10_info_valid;
	uint8_t trick_mode;
	uint8_t flush_type;
	uint32_t ctx_id;
	uint32_t hw_proc_cnt[MTK_VDEC_HW_NUM];
	uint32_t hw_proc_time[MTK_VDEC_HW_NUM];
	int32_t op_rate;
	int32_t op_rate_adaptive;
	int32_t priority;
	uint32_t codec_fmt;
	int32_t target_freq;
	uint32_t is_active;
	uint8_t init_boost;
	uint32_t res_info[4];		/* struct vdec_resource_info */
	uint32_t bandwidth_info[8];	/* struct v4l2_vdec_bandwidth_info */
};

/* The kernel's sizes and offsets, checked wherever this is built (in
 * FIELD_OFFSET's form for the kernel build's compiler). */
#define VCU_UAPI_CHECK(name, cond) typedef char vcu_uapi_##name[(cond) ? 1 : -1]
#if defined(_MSC_VER) && !defined(__clang__)
#define VCU_OFF(t, f) ((unsigned long long)&(((struct t *)0)->f))
#else
#define VCU_OFF(t, f) __builtin_offsetof(struct t, f)
#endif
VCU_UAPI_CHECK(msg_sizes, sizeof(struct vdec_ap_ipi_init) == 24 && sizeof(struct vdec_vcu_ipi_init_ack) == 32 &&
				  sizeof(struct vdec_ap_ipi_cmd) == 24 && sizeof(struct vdec_ap_ipi_dec_start) == 40 &&
				  sizeof(struct vdec_ap_ipi_set_param) == 64 && sizeof(struct vdec_vcu_ipi_ack) == 40 &&
				  sizeof(struct vdec_ipi_fb) == 40 && sizeof(struct vdec_ap_ipi_set_param) <= SHARE_BUF_SIZE);
VCU_UAPI_CHECK(vsi_parts, sizeof(struct ring_bs_list) == 528 && sizeof(struct ring_fb_list) == 1552 &&
				  sizeof(struct mtk_dec_params) == 72 && sizeof(struct vdec_dec_info) == 216 &&
				  sizeof(struct vdec_pic_info) == 64);
VCU_UAPI_CHECK(vsi_size, sizeof(struct vdec_vsi) == 4944);
VCU_UAPI_CHECK(vsi_dec, VCU_OFF(vdec_vsi, dec) == 3704 &&
				VCU_OFF(vdec_vsi, pic) == 3920 &&
				VCU_OFF(vdec_vsi, crop) == 4056);
VCU_UAPI_CHECK(vsi_flags, VCU_OFF(vdec_vsi, input_driven) == 4096 &&
				  VCU_OFF(vdec_vsi, general_buf_dma) == 4616 &&
				  VCU_OFF(vdec_vsi, ipi_blocked) == 4648 &&
				  VCU_OFF(vdec_vsi, hdr10_info) == 4788 &&
				  VCU_OFF(vdec_vsi, ctx_id) == 4832 &&
				  VCU_OFF(vdec_vsi, res_info) == 4896);

#endif
