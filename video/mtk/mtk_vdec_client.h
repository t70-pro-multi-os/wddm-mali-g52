/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_VDEC_CLIENT_H
#define MTK_VDEC_CLIENT_H

#include "../vdec.h"
#include "mtk_vdec.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The transport owns one codec file per client. It closes the file after
 * destroying the client, including when OPEN fails partway. */
typedef int (*MtkVdecCall)(void *ctx, unsigned code, const void *in, unsigned in_size,
                          void *out, unsigned out_size);

typedef struct MtkVdecClient MtkVdecClient;

MtkVdecClient *mtk_vdec_client_create(vdec_codec codec, unsigned width, unsigned height,
                                      MtkVdecCall call, void *ctx, char *err, size_t errlen);
void mtk_vdec_client_destroy(MtkVdecClient *d);

/* Submit an already assembled access unit. This is also used by the host
 * fixture to exercise the real OPEN/SUBMIT/RESET/COPY sequence. */
int mtk_vdec_client_submit(MtkVdecClient *d, const MtkVdecAu *au, const uint8_t *bytes,
                           vdec_picture *out, char *err, size_t errlen);

int mtk_vdec_client_h264(MtkVdecClient *d, const V383_DXVA_PicParams_H264 *pp,
                         const V383_DXVA_Qmatrix_H264 *qm, const uint8_t *slices, unsigned size,
                         vdec_picture *out, char *err, size_t errlen);
int mtk_vdec_client_hevc(MtkVdecClient *d, const V383_DXVA_PicParams_HEVC *pp,
                         const V383_DXVA_Qmatrix_HEVC *qm, const uint8_t *slices, unsigned size,
                         vdec_picture *out, char *err, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif
