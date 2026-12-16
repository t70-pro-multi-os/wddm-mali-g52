/* SPDX-License-Identifier: GPL-2.0 */
#include "../../video/mtk/mtk_vdec_output.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_FOURCC(a, b, c, d) \
    ((unsigned)(a) | ((unsigned)(b) << 8) | ((unsigned)(c) << 16) | \
     ((unsigned)(d) << 24))

static MTK_VDEC_LAYOUT make_layout(unsigned fourcc,
                                   unsigned bit_depth,
                                   unsigned width,
                                   unsigned height,
                                   unsigned buffer_width,
                                   unsigned buffer_height)
{
    MTK_VDEC_LAYOUT layout;
    size_t bytes_per_sample = fourcc == TEST_FOURCC('P', '0', '1', '0') ? 2 : 1;

    memset(&layout, 0, sizeof(layout));
    layout.Width = width;
    layout.Height = height;
    layout.BufferWidth = buffer_width;
    layout.BufferHeight = buffer_height;
    layout.PlaneBytes[0] = buffer_width * buffer_height * bytes_per_sample;
    layout.PlaneBytes[1] = fourcc == TEST_FOURCC('M', 'M', '2', '1')
                               ? buffer_width * buffer_height / 2
                               : buffer_width * (buffer_height / 2) * bytes_per_sample;
    layout.CropWidth = width;
    layout.CropHeight = height;
    layout.Fourcc = fourcc;
    layout.BitDepth = bit_depth;

    return layout;
}

static void test_linear_format(unsigned fourcc, unsigned bit_depth,
                               unsigned bytes_per_sample)
{
    MTK_VDEC_LAYOUT layout =
        make_layout(fourcc, bit_depth, 6, 4, 8, 6);
    MtkVdecOutput output;
    size_t output_bytes = 6 * 4 * 3 / 2 * bytes_per_sample;
    uint8_t *luma = calloc(1, layout.PlaneBytes[0]);
    uint8_t *chroma = calloc(1, layout.PlaneBytes[1]);
    uint8_t *destination = calloc(1, output_bytes);
    const uint8_t *planes[2] = { luma, chroma };
    size_t capacities[2] = { layout.PlaneBytes[0], layout.PlaneBytes[1] };
    unsigned row;
    unsigned column;

    assert(luma != NULL && chroma != NULL && destination != NULL);
    assert(mtk_vdec_output_info(&layout, &output) == 0);
    assert(output.stride == 6 * bytes_per_sample);
    assert(output.luma_rows == 4 && output.bytes == output_bytes);

    for (row = 0; row < layout.BufferHeight; ++row) {
        for (column = 0; column < layout.BufferWidth * bytes_per_sample; ++column)
            luma[row * layout.BufferWidth * bytes_per_sample + column] =
                (uint8_t)(row * 17 + column);
    }
    for (row = 0; row < layout.BufferHeight / 2; ++row) {
        for (column = 0; column < layout.BufferWidth * bytes_per_sample; ++column)
            chroma[row * layout.BufferWidth * bytes_per_sample + column] =
                (uint8_t)(90 + row * 13 + column);
    }

    assert(mtk_vdec_output_copy(&layout, planes, capacities,
                                destination, output_bytes) == 0);

    for (row = 0; row < layout.Height; ++row) {
        assert(memcmp(destination + row * output.stride,
                      luma + row * layout.BufferWidth * bytes_per_sample,
                      output.stride) == 0);
    }
    for (row = 0; row < layout.Height / 2; ++row) {
        assert(memcmp(destination + output.stride * layout.Height +
                          row * output.stride,
                      chroma + row * layout.BufferWidth * bytes_per_sample,
                      output.stride) == 0);
    }

    assert(mtk_vdec_output_copy(&layout, planes, capacities,
                                destination, output_bytes - 1) == -1);

    free(luma);
    free(chroma);
    free(destination);
}

/* The oracle places each byte using the documented 16-byte tile row order. */
static void fill_tiled_plane(uint8_t *plane, unsigned stride,
                             unsigned height, unsigned tile_height,
                             unsigned value_base)
{
    unsigned row;
    unsigned column;

    for (row = 0; row < height; ++row) {
        for (column = 0; column < stride; ++column) {
            unsigned tile_row = row / tile_height;
            unsigned tile_column = column / 16;
            unsigned row_in_tile = row % tile_height;
            size_t offset = (size_t)tile_row * stride * tile_height +
                            (size_t)tile_column * 16 * tile_height +
                            (size_t)row_in_tile * 16 + column % 16;

            plane[offset] = (uint8_t)(value_base + row * 3 + column);
        }
    }
}

static void test_mm21_tiles(void)
{
    MTK_VDEC_LAYOUT layout =
        make_layout(TEST_FOURCC('M', 'M', '2', '1'), 8, 30, 62, 32, 64);
    MtkVdecOutput output;
    uint8_t *luma = calloc(1, layout.PlaneBytes[0]);
    uint8_t *chroma = calloc(1, layout.PlaneBytes[1]);
    size_t destination_bytes = 30 * 62 * 3 / 2;
    uint8_t *destination = calloc(1, destination_bytes);
    const uint8_t *planes[2] = { luma, chroma };
    size_t capacities[2] = { layout.PlaneBytes[0], layout.PlaneBytes[1] };
    unsigned row;

    assert(luma != NULL && chroma != NULL && destination != NULL);
    assert(layout.PlaneBytes[0] == 32 * 64);
    assert(layout.PlaneBytes[1] == 32 * 64 / 2);

    fill_tiled_plane(luma, layout.BufferWidth, layout.BufferHeight, 32, 0);
    fill_tiled_plane(chroma, layout.BufferWidth, layout.BufferHeight / 2, 16, 101);

    assert(mtk_vdec_output_info(&layout, &output) == 0);
    assert(output.stride == 30 && output.width == 30 && output.height == 62);
    assert(mtk_vdec_output_copy(&layout, planes, capacities,
                                destination, destination_bytes) == 0);

    for (row = 0; row < layout.Height; ++row) {
        unsigned column;
        for (column = 0; column < layout.Width; ++column)
            assert(destination[row * layout.Width + column] ==
                   (uint8_t)(row * 3 + column));
    }
    for (row = 0; row < layout.Height / 2; ++row) {
        unsigned byte_column;
        for (byte_column = 0; byte_column < layout.Width; ++byte_column)
            assert(destination[layout.Width * layout.Height +
                              row * layout.Width + byte_column] ==
                   (uint8_t)(101 + row * 3 + byte_column));
    }

    layout.CropLeft = 1;
    layout.CropTop = 3;
    layout.CropWidth = 27;
    layout.CropHeight = 57;
    assert(mtk_vdec_output_info(&layout, &output) == 0);
    assert(mtk_vdec_output_copy(&layout, planes, capacities,
                                destination, destination_bytes) == 0);
    assert(destination[0] == 0);
    assert(destination[layout.Width * layout.Height] == 101);

    layout.CropLeft = 0;
    layout.CropTop = 0;
    layout.CropWidth = 0;
    layout.CropHeight = 0;
    assert(mtk_vdec_output_info(&layout, &output) == 0);

    layout.CropWidth = 0;
    layout.CropHeight = 1;
    assert(mtk_vdec_output_info(&layout, &output) == -1);

    layout.CropLeft = 29;
    layout.CropTop = 0;
    layout.CropWidth = 2;
    layout.CropHeight = 1;
    assert(mtk_vdec_output_info(&layout, &output) == -1);

    layout.CropLeft = 0;
    layout.CropTop = 0;
    layout.CropWidth = layout.Width;
    layout.CropHeight = layout.Height;
    layout.PlaneBytes[1]--;
    assert(mtk_vdec_output_info(&layout, &output) == -1);

    free(luma);
    free(chroma);
    free(destination);
}

static void test_reject_unsupported_formats(void)
{
    MTK_VDEC_LAYOUT layout =
        make_layout(TEST_FOURCC('M', 'T', '2', '1'), 8, 16, 32, 16, 32);
    MtkVdecOutput output;

    assert(mtk_vdec_output_info(&layout, &output) == -1);
    layout.Fourcc = TEST_FOURCC('M', 'T', '2', 'T');
    layout.BitDepth = 10;
    assert(mtk_vdec_output_info(&layout, &output) == -1);
}

int main(void)
{
    test_linear_format(TEST_FOURCC('N', 'V', '1', '2'), 8, 1);
    test_linear_format(TEST_FOURCC('N', 'M', '1', '2'), 8, 1);
    test_linear_format(TEST_FOURCC('P', '0', '1', '0'), 10, 2);
    test_mm21_tiles();
    test_reject_unsupported_formats();

    puts("portable output conversion: PASS");
    return 0;
}
