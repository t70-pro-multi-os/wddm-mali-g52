/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_VDEC_WIN_H
#define MTK_VDEC_WIN_H

#include "mtk_vdec_client.h"
#include "mtk_vdec_kmd.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MtkVdecWin MtkVdecWin;

int mtk_vdec_win_caps(MTK_VDEC_QUERY_OUT *caps);
MtkVdecWin *mtk_vdec_win_create(vdec_codec codec, unsigned width, unsigned height,
                                char *err, size_t errlen);
MtkVdecClient *mtk_vdec_win_client(MtkVdecWin *d);
void mtk_vdec_win_destroy(MtkVdecWin *d);

#ifdef __cplusplus
}
#endif

#endif
