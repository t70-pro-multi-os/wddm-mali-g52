/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The encoder's AP side, as venc_vcu_if.c and venc_common_if.c are on
 * Android, with no operating system in it: mtkvcu.sys runs it for the
 * encode requests and vcuhost runs it in user space against the daemon,
 * so the host tests exercise the code the driver uses.
 *
 * An instance is the stock kernel's encoder context. AP_IPIMSG_ENC_INIT
 * opens it and maps the daemon's VSI; the configuration goes into the VSI
 * before VENC_SET_PARAM_ENC, whose answer says what the input planes
 * must hold and whether the daemon encodes before it answers. Each encode
 * names the input frame and the bitstream buffer in the VSI and sends
 * AP_IPIMSG_ENC_ENCODE. Finished bitstreams come back on the VSI's free
 * list with their frame, size and key flag: a synchronous encoder's after
 * the encode, an asynchronous one's whenever it sends
 * VCU_IPIMSG_ENC_PUT_BUFFER; both are moved to the instance's own list
 * at once, as mtk_enc_put_buf does, and taken from there. While it
 * encodes, the daemon asks on the same IPI id to check the codec, to
 * power a core and let it go, to wait for its interrupt and for another
 * bitstream buffer; those are answered here, through venc_core_ops for
 * what needs the system.
 *
 * The VSI is in the service's memory: every index, size and count read
 * from it is checked before it is used, and only buffers the AP gave and
 * has not had back are taken from it.
 */
#ifndef VENC_CORE_H
#define VENC_CORE_H

#include "vcu_core.h"

#define VENC_CORE_INSTS 16
#define VENC_E_ENCODE (-5)		/* EIO: the daemon failed the message */
#define VENC_IRQ_TIMEOUT_MS 500		/* WAIT_INTR_TIMEOUT_MS */
#define VENC_DONE_MAX VENC_MAX_FB_NUM

struct venc_core_ops {
	/* The encoder core (MTK_VENC_CORE_0, _1) on for a frame, and off
	 * after it. 0, or a negative errno, which the daemon is given. */
	int (*hw_lock)(void *ctx, uint32_t instance, unsigned core);
	int (*hw_unlock)(void *ctx, uint32_t instance, unsigned core);
	/* core's done interrupt: 0 and its status, or -1 when it did not
	 * come in timeout_ms. */
	int (*wait_irq)(void *ctx, uint32_t owner, unsigned core, unsigned timeout_ms, uint32_t *irq_status);
	/* The instance table: held to find an instance and for its lists,
	 * never across a wait. */
	void (*lock)(void *ctx);
	void (*unlock)(void *ctx);
	/* A short sleep: closing an instance waits with it for the daemon's
	 * requests still being answered. */
	void (*pause)(void *ctx);
};

/* An input frame: its index (below VENC_MAX_FB_NUM), each plane's IO
 * address, bytes and offset of the picture in it, and its time. */
struct venc_frame {
	uint32_t index;
	uint32_t planes;	/* 1 to 3 */
	uint64_t dma[3];
	uint32_t size[3];
	uint32_t offset[3];
	uint64_t timestamp;
};

/* A bitstream buffer: its index (below VENC_MAX_FB_NUM), IO address and
 * size. */
struct venc_bs {
	uint32_t index;
	uint64_t dma;
	uint32_t size;
};

/* A finished bitstream (venc_done_result): the buffer, the frame it came
 * from (VENC_NONE for a header or a drained frame), its bytes, whether it
 * is a key frame, whether the frame is done with (its last slice), the
 * daemon's flags. */
#define VENC_NONE 0xFFFFFFFFu
struct venc_done {
	uint32_t bs;
	uint32_t frame;
	uint32_t bytes;
	uint32_t key;
	uint32_t last;
	uint32_t flags;
};

/* The encoder's configuration as the AP sets it (venc_enc_param). */
struct venc_param {
	uint32_t input_fourcc;	/* VENC_YUV_FORMAT_NV12 ... */
	uint32_t profile;	/* the codec's, as config.profile wants it */
	uint32_t level;
	uint32_t width, height;	/* the picture */
	uint32_t buf_width;	/* the input planes' luma stride, pixels */
	uint32_t buf_height;	/* and luma rows */
	uint32_t framerate;	/* frames per second */
	uint32_t gop_size;
	uint32_t intra_period;
	uint32_t bitrate;	/* bits per second */
	uint32_t bitratemode;	/* enum venc_bitrate_mode */
	uint32_t num_b_frame;
	uint32_t i_qp, p_qp, b_qp;
	uint32_t max_qp, min_qp;
	uint32_t prependheader;	/* parameter sets before every key frame */
	uint32_t scenario;
	uint32_t operationrate;
	const struct v4l2_mtk_color_desc *color_desc;	/* NULL: none */
};

struct venc_core;

struct venc_inst {
	struct venc_core *core;
	uint32_t id;		/* ctx_id and ap_inst_addr, never 0 */
	uint32_t codec;		/* VENC_H264, VENC_H265 */
	uint64_t vcu_inst;	/* the daemon's instance (INIT_DONE) */
	struct venc_vsi *vsi;	/* in the shared memory; NULL until INIT_DONE */
	int32_t failure;	/* the status of the daemon's last answer */
	uint32_t sync;		/* the daemon's sync_mode after the configuration */
	uint32_t sizeimage[VENC_MAX_PLANES];
	/* The last ENCODE_DONE: its state, bytes and key flag. */
	uint32_t state, bytes, key;
	/* The buffers the encoder has and has not given back (bit i: index
	 * i), and each bitstream buffer's size. */
	uint64_t frames_out, bs_out;
	uint32_t bs_size[VENC_MAX_FB_NUM];
	/* The bitstream buffers GET_BS_BUFFER hands out, in order. */
	struct venc_bs spare[4];
	uint32_t spares;
	/* Finished bitstreams moved off the VSI, oldest first. */
	struct venc_done done[VENC_DONE_MAX];
	uint32_t done_rd, done_n;
	/* Counters: PUT_BUFFER, codec checks the AP refused, list entries
	 * and requests it could not use, GET_BS_BUFFER with none to give. */
	uint32_t puts, codec_refused, bad, no_bs;
	uint32_t users;		/* requests being answered (the table's lock) */
};

struct venc_core {
	struct vcu_core *vcu;
	const struct venc_core_ops *ops;
	void *ctx;
	struct venc_inst *inst[VENC_CORE_INSTS];
	uint32_t next_id;
	/* Counters: interrupt waits and their time-outs, power-ons the
	 * system refused, messages for no instance. */
	uint32_t irq_waits, irq_timeouts, lock_refused, orphans;
};

/* Registers the encoder's handler for IPI_VENC_COMMON. */
void venc_core_init(struct venc_core *e, struct vcu_core *vcu, const struct venc_core_ops *ops, void *ctx);

/* AP_IPIMSG_ENC_INIT for codec (VENC_H264, VENC_H265). 0, VCU_E_* or
 * VENC_E_ENCODE (in->failure says why). */
int venc_inst_open(struct venc_core *e, struct venc_inst *in, uint32_t codec, int64_t timeout_ms);
/* AP_IPIMSG_ENC_DEINIT; the instance is gone after it whatever the answer. */
int venc_inst_close(struct venc_inst *in, int64_t timeout_ms);

/* The configuration into the VSI and VENC_SET_PARAM_ENC; then in->sync
 * and in->sizeimage are the daemon's. */
int venc_inst_configure(struct venc_inst *in, const struct venc_param *p, int64_t timeout_ms);
/* AP_IPIMSG_ENC_SET_PARAM for a change while encoding: id, and its
 * values as venc_vcu_if.c sends them (VENC_SET_PARAM_FORCE_INTRA none,
 * ADJUST_BITRATE bits per second, ADJUST_FRAMERATE frames per second,
 * GOP_SIZE, INTRA_PERIOD, BITRATE_MODE, PREPEND_SPSPPS_TO_IDR one,
 * ADJUST_MAX_QP and ADJUST_MIN_QP one, sent three times). */
int venc_inst_set_param(struct venc_inst *in, uint32_t id, uint32_t value, int64_t timeout_ms);

/* AP_IPIMSG_ENC_ENCODE: mode VENC_BS_MODE_SEQ_HDR (bs only),
 * VENC_BS_MODE_FRAME (fb into bs) or VENC_BS_MODE_FRAME_FINAL (the end of
 * the stream: fb and bs may be NULL). Neither buffer may be one the
 * encoder still has. A synchronous encoder's results are on the
 * instance's list after it; an asynchronous one's come later. */
int venc_inst_encode(struct venc_inst *in, uint32_t mode, const struct venc_frame *fb, const struct venc_bs *bs,
		     int64_t timeout_ms);
/* A bitstream buffer for GET_BS_BUFFER (an asynchronous encoder's next
 * output). 0, or VCU_E_INVAL when it is in use or there is no room. */
int venc_inst_give_bs(struct venc_inst *in, const struct venc_bs *bs);

/* The oldest finished bitstream: 1 and *d, or 0 when there is none. */
int venc_inst_take(struct venc_inst *in, struct venc_done *d);

#endif
