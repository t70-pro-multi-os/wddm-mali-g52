/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The decoder's AP side, as vdec_vcu_if.c and vdec_common_if.c are on
 * Android, with no operating system in it: mtkvcu.sys runs it for the
 * decode requests and vcuhost runs it in user space against the daemon,
 * so the host tests exercise the code the driver uses.
 *
 * An instance is the stock kernel's decoder context. AP_IPIMSG_DEC_INIT
 * opens it and maps the daemon's VSI; each decode names the bitstream
 * buffer and the frame buffer in the VSI and sends AP_IPIMSG_DEC_START;
 * frame buffers come back on the VSI's display list (decoded) and free
 * list (no longer read by the decoder). While it decodes, the daemon asks
 * on the same IPI id to check the codec, to take and let go of the
 * hardware, to wait for its interrupt and to take a frame buffer; those
 * are answered here, through vdec_core_ops for what needs the system.
 *
 * The VSI is in the service's memory: every index and count read from it
 * is checked before it is used.
 */
#ifndef VDEC_CORE_H
#define VDEC_CORE_H

#include "vcu_core.h"

#define VDEC_CORE_INSTS 16
#define VDEC_E_DECODE (-5)		/* EIO: the daemon failed the message */
#define VDEC_IRQ_TIMEOUT_MS 1000	/* WAIT_INTR_TIMEOUT_MS */

struct vdec_core_ops {
	/* The decoder hardware hw (MTK_VDEC_CORE, MTK_VDEC_LAT) on for one
	 * picture, and off after it; power_only: the daemon's request to keep
	 * the core powered between pictures (LOCK_CORE with a payload). 0, or
	 * a negative errno, which the daemon is given in the message. */
	int (*hw_lock)(void *ctx, uint32_t instance, unsigned hw, int power_only);
	int (*hw_unlock)(void *ctx, uint32_t instance, unsigned hw, int power_only);
	/* hw's done interrupt: 0, or -1 when it did not come in timeout_ms. */
	int (*wait_irq)(void *ctx, uint32_t owner, unsigned hw, unsigned timeout_ms);
	/* The instance table: held to find an instance, never across a wait. */
	void (*lock)(void *ctx);
	void (*unlock)(void *ctx);
	/* A short sleep: closing an instance waits with it for the daemon's
	 * requests still being answered. */
	void (*pause)(void *ctx);
};

/* A bitstream buffer: its index (below DEC_MAX_BS_NUM), IO address,
 * allocation capacity, bytes used and flags. */
struct vdec_bs {
	uint32_t index;
	uint64_t dma;
	uint32_t capacity;
	uint32_t bytes;
	uint32_t flags;
};

/* A frame buffer: its index (below DEC_MAX_FB_NUM) and each plane's IO
 * address. */
struct vdec_frame {
	uint32_t index;
	uint64_t dma[2];
};

struct vdec_core;

struct vdec_inst {
	struct vdec_core *core;
	uint32_t id;		/* ctx_id and ap_inst_addr, never 0 */
	uint32_t codec;		/* VDEC_H264 ... */
	uint32_t planes;	/* each frame buffer's planes, 1 or 2 */
	uint64_t vcu_inst;	/* the daemon's instance (INIT_DONE) */
	struct vdec_vsi *vsi;	/* in the shared memory; NULL until INIT_DONE */
	int32_t failure;	/* the status of the daemon's last answer */
	uint32_t pending;	/* AP message awaiting acknowledgement */
	uint64_t decodes;	/* the VSI's timestamp of the next decode */
	/* The frame the next GET_FRAME_BUFFER takes (INPUT_DRIVEN_CB_FRM). */
	struct vdec_frame next;
	int have_next;
	int firmware_releases;	/* use only the VSI's hardware releases */
	/* Counters: PUT_FRAME_BUFFER, codec checks the AP refused, list
	 * entries and requests it could not use. */
	uint32_t puts, codec_refused, bad;
	uint32_t users;		/* requests being answered (the table's lock) */
};

struct vdec_core {
	struct vcu_core *vcu;
	const struct vdec_core_ops *ops;
	void *ctx;
	struct vdec_inst *inst[VDEC_CORE_INSTS];
	uint32_t next_id;
	/* Counters: interrupt waits and their time-outs, hardware locks the
	 * system refused, messages for no instance. */
	uint32_t irq_waits, irq_timeouts, lock_refused, orphans;
};

/* Registers the decoder's handler for IPI_VDEC_COMMON and IPI_VDEC_RESOURCE. */
void vdec_core_init(struct vdec_core *d, struct vcu_core *vcu, const struct vdec_core_ops *ops, void *ctx);

/* AP_IPIMSG_DEC_INIT for codec (VDEC_H264 ...) with frame buffers of
 * planes planes. 0, VCU_E_* or VDEC_E_DECODE (in->failure says why). */
int vdec_inst_open(struct vdec_core *d, struct vdec_inst *in, uint32_t codec, uint32_t planes, int64_t timeout_ms);
/* AP_IPIMSG_DEC_DEINIT; the instance is gone after it whatever the answer. */
int vdec_inst_close(struct vdec_inst *in, int64_t timeout_ms);
/* Close the AP instance without another IPI after loss of the channel. */
void vdec_inst_forget(struct vdec_inst *in);

/* AP_IPIMSG_DEC_START: bs into fb, or with fb NULL only the sequence
 * header, as the stock driver's first decode does (VDEC_RES_CHANGE and the
 * picture's size). *changed: the VSI's vdec_changed_info. When the decode
 * fails or the decoder cannot or will not decode it (VDEC_HW_NOT_SUPPORT,
 * VDEC_NEED_SEQ_HEADER), fb goes back on the free list. */
int vdec_inst_decode(struct vdec_inst *in, const struct vdec_bs *bs, const struct vdec_frame *fb, uint32_t *changed,
		     int64_t timeout_ms);
/* AP_IPIMSG_DEC_RESET: VDEC_FLUSH drops everything, VDEC_DRAIN outputs it. */
int vdec_inst_reset(struct vdec_inst *in, uint32_t type, int64_t timeout_ms);
/* AP_IPIMSG_DEC_SET_PARAM with n (at most 10) values. */
int vdec_inst_set_param(struct vdec_inst *in, uint32_t id, const uint32_t *data, unsigned n, int64_t timeout_ms);

/* The next frame buffer on the display list (disp) or the free list: 1
 * and *e, or 0 when there is none. Entries that name no frame buffer are
 * skipped and counted. */
int vdec_inst_take(struct vdec_inst *in, int disp, struct vdec_fb_entry *e);
int vdec_inst_take_bs(struct vdec_inst *in, uint32_t *index);

/* The caller marks each buffer held before sending it. Release and display
 * are separate events: a displayed buffer can still be a reference, and
 * a released buffer cannot be reused until its pending display is copied. */
struct vdec_queue {
	uint64_t bitstreams, held;
	struct vdec_fb_entry display[DEC_MAX_FB_NUM];
	uint8_t ready[DEC_MAX_FB_NUM];
	uint32_t head, count;
};

int vdec_queue_collect(struct vdec_inst *in, struct vdec_queue *q);
const struct vdec_fb_entry *vdec_queue_peek(const struct vdec_queue *q);
void vdec_queue_pop(struct vdec_queue *q);
/* The sequence: the VSI's picture, crop and DPB size. */
int vdec_inst_pic(struct vdec_inst *in, struct vdec_pic_info *pic, struct vdec_rect *crop, uint32_t *dpb);

#endif
