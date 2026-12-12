/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What test.c (H.264), hevc.c (HEVC) and vp9.c (VP9) share.
 */
#ifndef MTKVDEC_HOST_COMMON_H
#define MTKVDEC_HOST_COMMON_H

#include <stddef.h>
#include <stdint.h>

#include "../../video/mtk/mtk_vdec.h"

typedef struct Buf {
    uint8_t *d;
    size_t len, cap;
} Buf;

void buf_add(Buf *b, const void *d, size_t n);

/* A picture's record in a plan for vcuhost --decode (test.c's comment). */
void plan_picture(Buf *plan, const MtkVdecAu *au, const uint8_t *bytes);
int write_plan(const char *path, size_t pictures, const Buf *plan);

int write_file(const char *path, const void *d, size_t n);

/* A start code (00 00 00, 00 00 01, 00 00 02 or 00 00 03) inside a NAL
 * unit behind a 4-byte start code. */
int emulates(const uint8_t *nal, size_t len);

/* hevc.c */
int hevc_checks(void);
int hevc_stream(const char *path, const uint8_t *d, size_t len, const char *out, const char *plan, int perturb);

/* vp9.c */
int vp9_checks(void);
int vp9_stream(const char *path, const uint8_t *d, size_t len, const char *out, const char *plan, int perturb);

#endif
