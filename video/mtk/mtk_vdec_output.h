/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_VDEC_OUTPUT_H
#define MTK_VDEC_OUTPUT_H

#include <stddef.h>
#include <stdint.h>

#include "mtk_vdec_kmd.h"

typedef struct MtkVdecOutput {
    unsigned width;
    unsigned height;
    unsigned stride;
    unsigned luma_rows;
    size_t bytes;
} MtkVdecOutput;

int mtk_vdec_output_info(const MTK_VDEC_LAYOUT *layout, MtkVdecOutput *output);
int mtk_vdec_output_copy(const MTK_VDEC_LAYOUT *layout,
                         const uint8_t *const planes[2],
                         const size_t capacity[2],
                         uint8_t *destination,
                         size_t destination_capacity);

#endif
