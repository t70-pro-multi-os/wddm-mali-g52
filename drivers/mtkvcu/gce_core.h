/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_VCU_GCE_CORE_H
#define MTK_VCU_GCE_CORE_H

#include "vcu_uapi.h"
#include "mtkvcu_ioctl.h"

/* MT6789 GCE program addresses encode one 8-byte instruction per unit. */
#define VCU_GCE_PC_SHIFT 3u
#define VCU_GCE_BUS_LIMIT (1ull << 35)
#define VCU_GCE_MAX_WORDS (VCODEC_CMDQ_CMD_MAX * 8u + 2u)
#define VCU_GCE_WORD_BYTES 8u

#define VCU_GCE_OK 0
#define VCU_GCE_DENIED (-1)
#define VCU_GCE_IO (-5)
#define VCU_GCE_NOSPACE (-12)
#define VCU_GCE_BUSY (-16)
#define VCU_GCE_INVALID (-22)
#define VCU_GCE_OFFLINE (-95)
#define VCU_GCE_TIMEOUT (-110)

/* Only locked codec-service scratch pages can supply physical operands. */
typedef int (*vcu_gce_owned_fn)(void *, uint64_t, uint32_t);

/* Result is the nonsecure hardware thread or a negative errno. */
int vcu_gce_thread(uint32_t codec, uint32_t core);

/* The output memory belongs to the kernel. packet_pa is the actual bus
 * address where this packet will be staged, used for internal poll jumps.
 * A failure leaves *used at zero, even after a partial emission. */
int vcu_gce_compile(const struct mtkvcu_gce_submit *request, const struct mtkvcu_gce_op *ops,
		    vcu_gce_owned_fn owns, void *context, uint64_t packet_pa,
		    uint64_t *words, unsigned capacity, unsigned *used);

#endif
