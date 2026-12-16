/* SPDX-License-Identifier: GPL-2.0 */
#include "mtk_vdec_output.h"

#include <stdint.h>
#include <string.h>

#define MTK_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | \
     ((uint32_t)(d) << 24))

#define FOURCC_NV12 MTK_FOURCC('N', 'V', '1', '2')
#define FOURCC_NV12M MTK_FOURCC('N', 'M', '1', '2')
#define FOURCC_P010 MTK_FOURCC('P', '0', '1', '0')
#define FOURCC_MM21 MTK_FOURCC('M', 'M', '2', '1')

static int checked_multiply(size_t left, size_t right, size_t *product)
{
    if (right != 0 && left > SIZE_MAX / right)
        return -1;

    *product = left * right;
    return 0;
}

static int valid_crop(const MTK_VDEC_LAYOUT *layout)
{
    uint64_t crop_right;
    uint64_t crop_bottom;

    if (layout->CropLeft == 0 && layout->CropTop == 0 &&
        layout->CropWidth == 0 && layout->CropHeight == 0)
        return 0;

    if (layout->CropWidth == 0 || layout->CropHeight == 0)
        return -1;

    crop_right = (uint64_t)layout->CropLeft + layout->CropWidth;
    crop_bottom = (uint64_t)layout->CropTop + layout->CropHeight;

    return crop_right <= layout->Width && crop_bottom <= layout->Height ? 0 : -1;
}

static int get_output_info(const MTK_VDEC_LAYOUT *layout, MtkVdecOutput *output)
{
    size_t luma_plane_bytes;
    size_t chroma_plane_bytes;
    size_t compact_output_bytes;
    unsigned bytes_per_sample;
    unsigned source_stride;

    if (layout == NULL || output == NULL)
        return -1;

    if (layout->Width == 0 || layout->Height == 0 ||
        layout->BufferWidth == 0 || layout->BufferHeight == 0)
        return -1;

    if (layout->Width > layout->BufferWidth ||
        layout->Height > layout->BufferHeight)
        return -1;

    if (((layout->Width | layout->Height | layout->BufferWidth |
          layout->BufferHeight) & 1) != 0)
        return -1;

    if (valid_crop(layout) != 0)
        return -1;

    if (layout->Fourcc == FOURCC_NV12 || layout->Fourcc == FOURCC_NV12M) {
        if (layout->BitDepth != 8)
            return -1;
        bytes_per_sample = 1;
    } else if (layout->Fourcc == FOURCC_P010) {
        if (layout->BitDepth != 10)
            return -1;
        bytes_per_sample = 2;
    } else if (layout->Fourcc == FOURCC_MM21) {
        if (layout->BitDepth != 8 ||
            (layout->BufferWidth & 15) != 0 ||
            (layout->BufferHeight & 31) != 0)
            return -1;
        bytes_per_sample = 1;
    } else {
        return -1;
    }

    if (layout->BufferWidth > UINT32_MAX / bytes_per_sample)
        return -1;

    source_stride = layout->BufferWidth * bytes_per_sample;

    if (layout->Fourcc == FOURCC_MM21) {
        /*
         * MM21 stores 16-byte-wide tiles. Both planes have BufferWidth / 16
         * tiles per row; Y tiles are 32 rows high and UV tiles are 16 rows.
         */
        if (checked_multiply(layout->BufferWidth, layout->BufferHeight,
                             &luma_plane_bytes) != 0)
            return -1;
        chroma_plane_bytes = luma_plane_bytes / 2;
    } else {
        if (checked_multiply(source_stride, layout->BufferHeight,
                             &luma_plane_bytes) != 0 ||
            checked_multiply(source_stride, layout->BufferHeight / 2,
                             &chroma_plane_bytes) != 0)
            return -1;
    }

    if (layout->PlaneBytes[0] < luma_plane_bytes ||
        layout->PlaneBytes[1] < chroma_plane_bytes)
        return -1;

    output->width = layout->Width;
    output->height = layout->Height;
    output->stride = layout->Width * bytes_per_sample;
    output->luma_rows = layout->Height;

    if (checked_multiply(output->stride,
                         (size_t)layout->Height + layout->Height / 2,
                         &compact_output_bytes) != 0)
        return -1;

    output->bytes = compact_output_bytes;
    return 0;
}

int mtk_vdec_output_info(const MTK_VDEC_LAYOUT *layout, MtkVdecOutput *output)
{
    MtkVdecOutput checked_output;

    if (output == NULL || get_output_info(layout, &checked_output) != 0)
        return -1;

    *output = checked_output;
    return 0;
}

/*
 * Copy a byte-strided tiled plane to linear rows. MM21 uses 16-byte tile
 * widths; its luma and interleaved chroma tile heights are 32 and 16.
 */
static void detile_plane(const uint8_t *source,
                         uint8_t *destination,
                         unsigned width_bytes,
                         unsigned height_rows,
                         unsigned source_stride,
                         unsigned tile_height)
{
    size_t tile_row_bytes = (size_t)source_stride * tile_height;
    unsigned row;
    unsigned column;

    for (row = 0; row < height_rows; ++row) {
        for (column = 0; column < width_bytes; column += 16) {
            unsigned copy_bytes = width_bytes - column;
            unsigned tile_x = column / 16;
            unsigned tile_y = row / tile_height;
            unsigned row_in_tile = row % tile_height;
            size_t source_offset =
                (size_t)tile_y * tile_row_bytes +
                (size_t)tile_x * tile_height * 16 +
                (size_t)row_in_tile * 16;
            size_t destination_offset =
                (size_t)row * width_bytes + column;

            if (copy_bytes > 16)
                copy_bytes = 16;

            memcpy(destination + destination_offset,
                   source + source_offset,
                   copy_bytes);
        }
    }
}

int mtk_vdec_output_copy(const MTK_VDEC_LAYOUT *layout,
                         const uint8_t *const planes[2],
                         const size_t capacity[2],
                         uint8_t *destination,
                         size_t destination_capacity)
{
    MtkVdecOutput output;
    size_t compact_luma_bytes;
    size_t row_bytes;
    unsigned source_stride;
    unsigned row;

    if (planes == NULL || capacity == NULL || destination == NULL)
        return -1;

    if (get_output_info(layout, &output) != 0)
        return -1;

    if (planes[0] == NULL || planes[1] == NULL)
        return -1;

    if (capacity[0] < layout->PlaneBytes[0] ||
        capacity[1] < layout->PlaneBytes[1] ||
        destination_capacity < output.bytes)
        return -1;

    row_bytes = output.stride;
    compact_luma_bytes = row_bytes * output.height;

    if (layout->Fourcc == FOURCC_MM21) {
        detile_plane(planes[0], destination,
                     output.width, output.height,
                     layout->BufferWidth, 32);
        detile_plane(planes[1], destination + compact_luma_bytes,
                     output.width, output.height / 2,
                     layout->BufferWidth, 16);
        return 0;
    }

    source_stride = layout->BufferWidth *
                    (layout->Fourcc == FOURCC_P010 ? 2u : 1u);

    for (row = 0; row < output.height; ++row) {
        memcpy(destination + (size_t)row * row_bytes,
               planes[0] + (size_t)row * source_stride,
               row_bytes);
    }

    for (row = 0; row < output.height / 2; ++row) {
        memcpy(destination + compact_luma_bytes + (size_t)row * row_bytes,
               planes[1] + (size_t)row * source_stride,
               row_bytes);
    }

    return 0;
}
