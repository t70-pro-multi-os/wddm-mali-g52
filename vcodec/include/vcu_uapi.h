/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The /dev/vcu contract between MediaTek's codec daemon (v3avpud) and the
 * kernel side, as the MT6789's kernel defines it (mtk_vcu_controls.h,
 * mtk_vcu.c, vcodec_ipi_msg.h, vdec_ipi_msg.h, venc_ipi_msg.h,
 * mtk-v4l2-controls.h; GPL-2.0). The codec host (vcodec/host) serves it
 * to the stock daemon; the Windows driver (drivers/mtkvcu) is the kernel
 * side. Only what those use is here.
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
typedef __int16 int16_t;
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


/*
 * An encoder instance (venc_ipi_msg.h, vcodec_ipi_msg.h,
 * mtk-v4l2-controls.h, venc_vcu_if.c, venc_common_if.c). The AP opens it
 * with AP_IPIMSG_ENC_INIT on IPI_VENC_COMMON, whose answer names the
 * daemon's instance and its VSI. The AP writes the configuration into the
 * VSI and sends AP_IPIMSG_ENC_SET_PARAM (VENC_SET_PARAM_ENC); the daemon
 * answers with the input sizes it needs and whether it encodes each frame
 * before it answers (sync_mode). Each AP_IPIMSG_ENC_ENCODE names the
 * input frame's planes and the bitstream buffer in the VSI and the
 * message; for a synchronous encoder the answer carries the bitstream's
 * size and whether it is a key frame, otherwise the daemon puts the
 * finished pairs on the VSI's free list and says so with
 * VCU_IPIMSG_ENC_PUT_BUFFER. While it encodes, the daemon asks the AP to
 * check the codec, to power a core (status: the core), to wait for its
 * interrupt and for another bitstream buffer.
 */
enum venc_codec_type { VENC_H264 = 13, VENC_H265, VENC_HEIF, VENC_VP8, VENC_MPEG4, VENC_HYBRID_H264, VENC_H263 };
enum mtk_venc_hw_id { MTK_VENC_CORE_0 = 0, MTK_VENC_CORE_1 = 1, MTK_VENC_CORE_2 = 2, MTK_VENC_HW_NUM = 3 };
#define MTK_MAX_ENC_CODECS_SUPPORT 64
#define VCU_IPIMSG_VENC_SEND_ASYNC_BASE 0x5000

enum venc_ipi_msg_id {
	AP_IPIMSG_ENC_INIT = AP_IPIMSG_VENC_SEND_BASE,
	AP_IPIMSG_ENC_SET_PARAM,
	AP_IPIMSG_ENC_ENCODE,
	AP_IPIMSG_ENC_DEINIT,
	AP_IPIMSG_ENC_QUERY_CAP = AP_IPIMSG_VENC_SEND_BASE + IPIMSG_NO_INST_OFFSET,
	AP_IPIMSG_ENC_BACKUP,
	AP_IPIMSG_ENC_PWR_CTRL,
	AP_IPIMSG_ENC_RESUME,
	AP_IPIMSG_ENC_SET_CONFIG,
	VCU_IPIMSG_ENC_INIT_DONE = VCU_IPIMSG_VENC_ACK_BASE,
	VCU_IPIMSG_ENC_SET_PARAM_DONE,
	VCU_IPIMSG_ENC_ENCODE_DONE,
	VCU_IPIMSG_ENC_DEINIT_DONE,
	VCU_IPIMSG_ENC_TRACE,
	VCU_IPIMSG_ENC_QUERY_CAP_DONE = VCU_IPIMSG_VENC_ACK_BASE + IPIMSG_NO_INST_OFFSET,
	VCU_IPIMSG_ENC_BACKUP_DONE,
	VCU_IPIMSG_ENC_PWR_CTRL_DONE,
	VCU_IPIMSG_ENC_RESUME_DONE,
	VCU_IPIMSG_ENC_SET_CONFIG_DONE,
	VCU_IPIMSG_ENC_POWER_ON = VCU_IPIMSG_VENC_SEND_BASE,
	VCU_IPIMSG_ENC_POWER_OFF,
	VCU_IPIMSG_ENC_PUT_BUFFER,
	VCU_IPIMSG_ENC_MEM_ALLOC,
	VCU_IPIMSG_ENC_MEM_FREE,
	VCU_IPIMSG_ENC_WAIT_ISR,
	VCU_IPIMSG_ENC_CHECK_CODEC_ID,
	VCU_IPIMSG_ENC_GET_BS_BUFFER,
	VCU_IPIMSG_ENC_SMI_BUS_DUMP,
	VCU_ASYNCIPIMSG_ENC_PUT_FRAME_BUFFER = VCU_IPIMSG_VENC_SEND_ASYNC_BASE,
};

enum venc_get_param_type {
	GET_PARAM_VENC_CAP_SUPPORTED_FORMATS,
	GET_PARAM_VENC_CAP_FRAME_SIZES,
	GET_PARAM_VENC_CAP_COMMON,
};

enum venc_set_param_type {
	VENC_SET_PARAM_ENC,
	VENC_SET_PARAM_FORCE_INTRA,
	VENC_SET_PARAM_ADJUST_BITRATE,
	VENC_SET_PARAM_ADJUST_FRAMERATE,
	VENC_SET_PARAM_GOP_SIZE,
	VENC_SET_PARAM_INTRA_PERIOD,
	VENC_SET_PARAM_SKIP_FRAME,
	VENC_SET_PARAM_PREPEND_HEADER,
	VENC_SET_PARAM_TS_MODE,
	VENC_SET_PARAM_SCENARIO,
	VENC_SET_PARAM_NONREFP,
	VENC_SET_PARAM_DETECTED_FRAMERATE,
	VENC_SET_PARAM_RFS_ON,
	VENC_SET_PARAM_PREPEND_SPSPPS_TO_IDR,
	VENC_SET_PARAM_OPERATION_RATE,
	VENC_SET_PARAM_BITRATE_MODE,
	VENC_SET_PARAM_ROI_ON,
	VENC_SET_PARAM_HEIF_GRID_SIZE,
	VENC_SET_PARAM_COLOR_DESC,
	VENC_SET_PARAM_SEC_MODE,
	VENC_SET_PARAM_TSVC,
	VENC_SET_PARAM_NONREFPFREQ,
	VENC_SET_PARAM_ADJUST_MAX_QP,
	VENC_SET_PARAM_ADJUST_MIN_QP,
	VENC_SET_PARAM_ADJUST_I_P_QP_DELTA,
	VENC_SET_PARAM_ADJUST_FRAME_LEVEL_QP,
	VENC_SET_PARAM_ENABLE_HIGHQUALITY,
	VENC_SET_PARAM_ENABLE_DUMMY_NAL,
};

/* venc_bs_mode: what one AP_IPIMSG_ENC_ENCODE writes. */
enum venc_bs_mode {
	VENC_BS_MODE_SPS = 0,
	VENC_BS_MODE_PPS,
	VENC_BS_MODE_SEQ_HDR,
	VENC_BS_MODE_FRAME,
	VENC_BS_MODE_FRAME_FINAL,
	VENC_BS_MODE_THREAD_EXIT,
};

enum venc_ipi_msg_status { VENC_IPI_MSG_STATUS_OK, VENC_IPI_MSG_STATUS_FAIL };

enum venc_ipi_msg_enc_state {
	VEN_IPI_MSG_ENC_STATE_FRAME,
	VEN_IPI_MSG_ENC_STATE_PART,
	VEN_IPI_MSG_ENC_STATE_SKIP,
	VEN_IPI_MSG_ENC_STATE_ERROR,
};

/* config.bitratemode, as V4L2_CID_MPEG_VIDEO_BITRATE_MODE */
enum venc_bitrate_mode { VENC_RC_VBR = 0, VENC_RC_CBR = 1, VENC_RC_CQ = 2 };
/* config.input_fourcc (enum venc_yuv_fmt) */
#define VENC_YUV_FORMAT_I420 3u
#define VENC_YUV_FORMAT_NV12 6u

/* The 64-bit kernel layout of the encoder messages' heads: the AP's sends
 * name the daemon's instance, everything else the AP's (ap_inst_addr, the
 * instance id) and a status. */
struct venc_ap_head {
	uint32_t msg_id;
	uint32_t ctx_id;
	uint64_t vcu_inst_addr;
};

struct venc_msg_head {
	uint32_t msg_id;
	uint32_t ctx_id;
	uint64_t ap_inst_addr;
	int32_t status;
	uint32_t reserved;
};

/* AP_IPIMSG_ENC_INIT: ap_inst_addr and ctx_id the AP's instance id. */
struct venc_ap_ipi_msg_init {
	struct venc_msg_head h;
};

struct venc_ap_ipi_query_cap {
	struct venc_msg_head h;
	uint64_t ap_data_addr;
	uint32_t id;
};

struct venc_vcu_ipi_query_cap_ack {
	struct venc_msg_head h;
	uint64_t ap_data_addr;
	uint64_t vcu_data_addr;
	uint32_t id;
};

/* AP_IPIMSG_ENC_SET_PARAM: data_item values in data. */
struct venc_ap_ipi_msg_set_param {
	struct venc_ap_head h;
	uint32_t param_id;
	uint32_t data_item;
	uint32_t data[8];
	uint32_t reserved;
};

/* AP_IPIMSG_ENC_ENCODE: each plane's bytes and offset, the bitstream
 * buffer's size; the addresses are in the VSI. */
struct venc_ap_ipi_msg_enc {
	struct venc_ap_head h;
	uint32_t input_size[3];
	uint32_t bs_size;
	uint32_t data_offset[3];
	uint8_t fb_num_planes;
	uint8_t bs_mode;
	uint32_t sec_mem_handle;
	uint16_t reserved1;
	uint32_t reserved2;
};

struct venc_ap_ipi_msg_deinit {
	struct venc_ap_head h;
	uint32_t reserved;
};

/* The daemon's messages: a request or an answer with nothing more, or
 * VCU_IPIMSG_ENC_CHECK_CODEC_ID with the codec it found. */
struct venc_vcu_ipi_msg_common {
	struct venc_msg_head h;
	int32_t codec_id;
};

struct venc_vcu_ipi_msg_init {
	struct venc_msg_head h;
	uint64_t vcu_inst_addr;	/* the daemon's instance, and where its VSI is */
};

struct venc_vcu_ipi_msg_set_param {
	struct venc_msg_head h;
	uint32_t param_id;
	uint32_t data_item;
	uint32_t data[6];
};

struct venc_vcu_ipi_msg_enc {
	struct venc_msg_head h;
	uint32_t state;		/* enum venc_ipi_msg_enc_state */
	uint32_t is_key_frm;
	uint32_t bs_size;
};

/* VCU_IPIMSG_ENC_WAIT_ISR: status the core; the answer's irq_status and
 * whether the wait timed out. */
struct venc_vcu_ipi_msg_waitisr {
	struct venc_msg_head h;
	uint32_t irq_status;
	uint32_t timeout;
};

/* VCU_IPIMSG_ENC_GET_BS_BUFFER: the answer names the next bitstream
 * buffer (its IO address and size). */
struct venc_vcu_ipi_msg_get_bs {
	struct venc_msg_head h;
	uint64_t bs_addr;
	uint32_t bs_size;
	int16_t bs_fd;
};

struct v4l2_mtk_color_desc {
	uint32_t color_primaries;
	uint32_t transform_character;
	uint32_t matrix_coeffs;
	uint32_t display_primaries_x[3];
	uint32_t display_primaries_y[3];
	uint32_t white_point_x;
	uint32_t white_point_y;
	uint32_t max_display_mastering_luminance;
	uint32_t min_display_mastering_luminance;
	uint32_t max_content_light_level;
	uint32_t max_pic_light_level;
	uint32_t hdr_type;
	uint32_t full_range;
	uint32_t reserved;
};

/* The encoder's configuration (struct venc_vcu_config, 556 bytes): what
 * the AP writes before VENC_SET_PARAM_ENC, by name; the rest stays 0. */
struct venc_vcu_config {
	uint32_t input_fourcc;
	uint32_t bitrate;	/* bits per second */
	uint32_t pic_w;
	uint32_t pic_h;
	uint32_t buf_w;
	uint32_t buf_h;
	uint32_t gop_size;
	uint32_t intra_period;
	uint32_t framerate;
	uint32_t profile;
	uint32_t level;
	uint32_t wfd;
	uint32_t lowlatencywfd;
	uint32_t operationrate;
	uint32_t scenario;
	uint32_t prependheader;
	uint32_t bitratemode;	/* enum venc_bitrate_mode */
	uint32_t roi_rc_qp;
	uint32_t roion;
	uint32_t heif_grid_size;
	uint32_t resolutionChange;
	uint32_t max_w;
	uint32_t max_h;
	uint32_t num_b_frame;
	uint32_t slbc_ready;
	uint32_t slbc_cpu_used_performance;
	uint32_t i_qp;
	uint32_t p_qp;
	uint32_t b_qp;
	uint32_t svp_mode;
	uint32_t svp_is_hal_secure_handle;
	uint32_t tsvc;
	uint32_t max_qp;
	uint32_t min_qp;
	uint32_t max_qp_1;
	uint32_t min_qp_1;
	uint32_t max_qp_2;
	uint32_t min_qp_2;
	uint32_t i_p_qp_delta;
	uint32_t qp_control_mode;
	uint32_t frame_level_qp;
	int32_t highquality;
	uint32_t dummynal;
	uint32_t slbc_addr;
	uint32_t wpp_mode;
	uint32_t low_latency_mode;
	uint32_t slice_count;
	uint32_t hier_ref_layer;
	uint32_t hier_ref_type;
	uint32_t temporal_layer_pcount;
	uint32_t temporal_layer_bcount;
	uint32_t max_ltr_num;
	uint32_t slice_header_spacing;
	uint32_t sysram_enable;
	uint32_t ctx_id;
	int32_t priority;
	uint32_t codec_fmt;
	int32_t target_freq;
	uint32_t target_bw_factor;
	uint8_t cpu_hint;
	uint32_t mlvec_mode;
	struct v4l2_mtk_color_desc color_desc;
	uint32_t multi_ref[8];		/* struct v4l2_venc_multi_ref */
	uint32_t vui_info[4];		/* struct mtk_venc_vui_info */
	int32_t qpvbr[6];		/* qpvbr_upper_enable ... qpvbr_qp_min_brratio */
	int32_t cb_qp_offset;
	int32_t cr_qp_offset;
	int32_t mbrc_tk_spd;
	int32_t ifrm_q_ltr;
	int32_t pfrm_q_ltr;
	int32_t bfrm_q_ltr;
	int32_t visual_quality[6];	/* struct v4l2_venc_visual_quality */
	int32_t init_qp[4];		/* struct v4l2_venc_init_qp */
	int32_t frame_qp_range[3];	/* struct v4l2_venc_frame_qp_range */
	uint32_t nal_length[2];		/* struct v4l2_venc_nal_length */
	uint8_t use_clean_gop;
	uint32_t adab_info[5];		/* struct v4l2_venc_adab_info */
	int32_t i_frm_sz_ctrl[2];	/* struct v4l2_venc_i_frame_size_control */
	uint32_t compatibility_option;
	uint32_t timing_info;
	uint32_t multiplex_record_enable;
	uint32_t multiplex_record_param[10];
};

#define VENC_MAX_FB_NUM 64	/* VIDEO_MAX_FRAME */
#define VENC_MAX_PLANES 8	/* VIDEO_MAX_PLANES */

/* The frames the encoder is done with, and their bitstreams: buffers by
 * index + 1, as the AP named them. */
struct ring_input_list {
	uint64_t venc_bs_va_list[VENC_MAX_FB_NUM];
	uint64_t venc_fb_va_list[VENC_MAX_FB_NUM];
	uint32_t bs_size[VENC_MAX_FB_NUM];
	uint32_t is_key_frm[VENC_MAX_FB_NUM];
	int32_t read_idx;
	int32_t write_idx;
	int32_t count;
	int32_t reserved;
	int32_t is_last_slice[VENC_MAX_FB_NUM];
	uint32_t flags[VENC_MAX_FB_NUM];
};

/* The encode in progress: the bitstream and frame buffers by index + 1
 * and IO address, each plane's address. */
struct venc_info {
	uint64_t bs_dma;
	uint64_t bs_fd;
	uint64_t fb_dma[VENC_MAX_PLANES];
	uint64_t fb_fd[VENC_MAX_PLANES];
	uint64_t venc_bs_va;
	uint64_t venc_fb_va;
	uint32_t fb_num_planes;
	uint32_t index;
	uint64_t timestamp;
	uint64_t input_addr[3];
	uint64_t bs_addr;
	uint32_t qpmap;
	uint32_t reserved;
};

/* The VSI as the MT6789's kernel lays it out (3016 bytes). */
struct venc_vsi {
	struct venc_vcu_config config;
	uint32_t sizeimage[VENC_MAX_PLANES];	/* the daemon's answer to the configuration */
	struct ring_input_list list_free;
	struct venc_info venc;
	uint32_t sync_mode;
	uint8_t query_encode_param;
	uint32_t meta_size;
	uint64_t meta_addr;
	uint32_t meta_offset;
	uint8_t put_async_handling;
	uint8_t is_aosp_qpmap;
	uint32_t qpmap_size;
	uint64_t qpmap_addr;
	uint32_t adab_size;
	uint64_t adab_addr;
	uint32_t qprects_size;
	uint64_t qprects_addr;
	uint32_t qprects_meta_size;
	uint64_t dynamicparams_addr;
	uint32_t dynamicparams_size;
	uint32_t dynamicparams_offset;
	uint64_t general_buf_dma;
	int32_t general_buf_fd;
	uint32_t general_buf_size;
	uint32_t hw_proc_cnt[MTK_VENC_HW_NUM];
	uint32_t hw_proc_time[MTK_VENC_HW_NUM];
};

VCU_UAPI_CHECK(enc_msg_sizes, sizeof(struct venc_ap_ipi_msg_init) == 24 &&
				      sizeof(struct venc_ap_ipi_msg_set_param) == 64 && sizeof(struct venc_ap_ipi_msg_enc) == 64 &&
				      sizeof(struct venc_ap_ipi_msg_deinit) == 24 &&
				      sizeof(struct venc_vcu_ipi_msg_common) == 32 && sizeof(struct venc_vcu_ipi_msg_init) == 32 &&
				      sizeof(struct venc_vcu_ipi_msg_set_param) == 56 && sizeof(struct venc_vcu_ipi_msg_enc) == 40 &&
				      sizeof(struct venc_vcu_ipi_msg_waitisr) == 32 && sizeof(struct venc_vcu_ipi_msg_get_bs) == 40 &&
				      sizeof(struct venc_ap_ipi_query_cap) == 40 &&
				      sizeof(struct venc_vcu_ipi_query_cap_ack) == 48);
VCU_UAPI_CHECK(enc_msg_fields, VCU_OFF(venc_ap_ipi_msg_set_param, param_id) == 16 &&
				       VCU_OFF(venc_ap_ipi_msg_enc, fb_num_planes) == 44 &&
				       VCU_OFF(venc_ap_ipi_msg_enc, sec_mem_handle) == 48 &&
				       VCU_OFF(venc_vcu_ipi_msg_enc, bs_size) == 32 &&
				       VCU_OFF(venc_vcu_ipi_msg_get_bs, bs_fd) == 36);
VCU_UAPI_CHECK(enc_vsi_parts, sizeof(struct venc_vcu_config) == 556 && sizeof(struct ring_input_list) == 2064 &&
				      sizeof(struct venc_info) == 216 && sizeof(struct v4l2_mtk_color_desc) == 72);
VCU_UAPI_CHECK(enc_vsi_size, sizeof(struct venc_vsi) == 3016);
VCU_UAPI_CHECK(enc_config, VCU_OFF(venc_vcu_config, ctx_id) == 216 && VCU_OFF(venc_vcu_config, mlvec_mode) == 240 &&
				   VCU_OFF(venc_vcu_config, color_desc) == 244 &&
				   VCU_OFF(venc_vcu_config, use_clean_gop) == 472 &&
				   VCU_OFF(venc_vcu_config, multiplex_record_param) == 516);
VCU_UAPI_CHECK(enc_vsi, VCU_OFF(venc_vsi, sizeimage) == 556 && VCU_OFF(venc_vsi, list_free) == 592 &&
				VCU_OFF(venc_vsi, venc) == 2656 && VCU_OFF(venc_vsi, sync_mode) == 2872 &&
				VCU_OFF(venc_vsi, general_buf_dma) == 2976 &&
				VCU_OFF(venc_vsi, hw_proc_time) == 3004);

#endif
