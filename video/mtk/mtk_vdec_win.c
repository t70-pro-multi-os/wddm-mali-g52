/* SPDX-License-Identifier: GPL-2.0 */
#include <windows.h>
#include <winioctl.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mtk_vdec_win.h"
#include "../vdpu383/vdpu383_ioctl.h"
#include "../vdec_kmd.h"

typedef LONG (APIENTRY *KmtFn)(void *);

struct MtkVdecWin {
    D3DKMT_HANDLE adapter, device;
    KmtFn create, destroy, close, escape;
    MtkVdecClient *client;
};

static int codec_call(void *ctx, unsigned code, const void *in, unsigned in_size,
                      void *out, unsigned out_size)
{
    MtkVdecWin *d = (MtkVdecWin *)ctx;
    VDEC_KMD_CALL c = {0};
    D3DKMT_ESCAPE e = {0};
    LONG status;

    if (in_size > sizeof(c.Data) || out_size > sizeof(c.Data))
        return -1;
    c.Code = MW_ESCAPE_VDEC_CALL;
    c.Version = VDEC_KMD_VERSION;
    c.Ioctl = code;
    c.InSize = in_size;
    c.OutSize = out_size;
    if (in_size)
        memcpy(c.Data, in, in_size);
    e.hAdapter = d->adapter;
    e.hDevice = d->device;
    e.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    e.pPrivateDriverData = &c;
    e.PrivateDriverDataSize = sizeof(c);
    status = d->escape(&e);
    if (status < 0)
        return (int)status;
    if (c.Status < 0)
        return c.Status;
    if (c.Magic != VDEC_KMD_MAGIC || c.Returned != out_size)
        return -1;
    if (out_size)
        memcpy(out, c.Data, out_size);
    return 0;
}

static void close_device(MtkVdecWin *d)
{
    if (d->device) {
        D3DKMT_DESTROYDEVICE request = {0};
        request.hDevice = d->device;
        (void)d->destroy(&request);
        d->device = 0;
    }
}

static void close_adapter(MtkVdecWin *d, D3DKMT_HANDLE adapter)
{
    D3DKMT_CLOSEADAPTER request = {0};

    request.hAdapter = adapter;
    (void)d->close(&request);
}

/* Query the codec interface on adapters returned by dxgkrnl. Each media
 * decoder gets its own KMT device, so a D3D device can host several
 * decoders and destroying one closes just that decoder's codec file. */
static int find_device(MtkVdecWin *d, MTK_VDEC_QUERY_OUT *caps)
{
    D3DKMT_ADAPTERINFO adapters[16];
    D3DKMT_ENUMADAPTERS2 list = {0};
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    KmtFn enumerate;
    unsigned i;

    if (!gdi)
        return -1;
    enumerate = (KmtFn)(void *)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
    d->create = (KmtFn)(void *)GetProcAddress(gdi, "D3DKMTCreateDevice");
    d->destroy = (KmtFn)(void *)GetProcAddress(gdi, "D3DKMTDestroyDevice");
    d->close = (KmtFn)(void *)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    d->escape = (KmtFn)(void *)GetProcAddress(gdi, "D3DKMTEscape");
    if (!enumerate || !d->create || !d->destroy || !d->close || !d->escape)
        return -1;
    list.NumAdapters = sizeof(adapters) / sizeof(adapters[0]);
    list.pAdapters = adapters;
    if (enumerate(&list) < 0)
        return -1;

    for (i = 0; i < list.NumAdapters && i < sizeof(adapters) / sizeof(adapters[0]); ++i) {
        D3DKMT_CREATEDEVICE request = {0};
        VDEC_KMD_COUNTERS probe;

        request.hAdapter = adapters[i].hAdapter;
        if (d->device) {
            close_adapter(d, request.hAdapter);
            continue;
        }
        d->adapter = request.hAdapter;
        if (!codec_call(d, VDEC_KMD_PROBE, NULL, 0, &probe, sizeof(probe)) && probe.On &&
            d->create(&request) >= 0 && request.hDevice) {
            d->device = request.hDevice;
            if (!codec_call(d, IOCTL_MTK_VDEC_QUERY, NULL, 0, caps, sizeof(*caps)) &&
                caps->Version == MTK_VDEC_ABI_VERSION && caps->Codecs)
                continue;
            close_device(d);
        }
        close_adapter(d, request.hAdapter);
        d->adapter = 0;
    }
    return d->device ? 0 : -1;
}

int mtk_vdec_win_caps(MTK_VDEC_QUERY_OUT *caps)
{
    MtkVdecWin d = {0};

    if (!caps)
        return -1;
    memset(caps, 0, sizeof(*caps));
    if (find_device(&d, caps))
        return -1;
    close_device(&d);
    close_adapter(&d, d.adapter);
    return 0;
}

MtkVdecWin *mtk_vdec_win_create(vdec_codec codec, unsigned width, unsigned height,
                                char *err, size_t errlen)
{
    MTK_VDEC_QUERY_OUT caps;
    MtkVdecWin *d = (MtkVdecWin *)calloc(1, sizeof(*d));
    unsigned index = (unsigned)codec;

    if (!d || find_device(d, &caps) || index >= 2 || !(caps.Codecs & (1u << index)) ||
        width > caps.MaxWidth[index] || height > caps.MaxHeight[index]) {
        if (err && errlen)
            snprintf(err, errlen, "MediaTek decoder unavailable for %ux%u", width, height);
        mtk_vdec_win_destroy(d);
        return NULL;
    }
    d->client = mtk_vdec_client_create(codec, width, height, codec_call, d, err, errlen);
    if (!d->client) {
        mtk_vdec_win_destroy(d);
        return NULL;
    }
    return d;
}

MtkVdecClient *mtk_vdec_win_client(MtkVdecWin *d)
{
    return d->client;
}

void mtk_vdec_win_destroy(MtkVdecWin *d)
{
    if (!d)
        return;
    mtk_vdec_client_destroy(d->client);
    close_device(d);
    if (d->adapter)
        close_adapter(d, d->adapter);
    free(d);
}
