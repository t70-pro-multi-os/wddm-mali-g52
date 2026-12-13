// SPDX-License-Identifier: GPL-2.0
/* T70 Pro native D3D11 video path. Select the Mali explicitly, run a
 * two-plane NV12 conversion on it and verify the render target. With a
 * movie, require the H.264 decoder to produce a decoder-bound NV12 surface
 * on that same device. No software renderer satisfies either check. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <shellapi.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

static ID3D11Device *device;
static ID3D11DeviceContext *context;
static IDXGIAdapter1 *adapter;

static void say(const char *s)
{
    DWORD n;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, lstrlenA(s), &n, NULL);
}

static HRESULT fail(const char *where, HRESULT hr)
{
    static const char hex[] = "0123456789ABCDEF";
    char code[] = " 0x00000000\r\n";
    for (unsigned i = 0; i < 8; ++i)
        code[3 + i] = hex[((unsigned)hr >> (28 - 4 * i)) & 15];
    say(where);
    say(code);
    return hr;
}

#define TRY(expr) do { HRESULT result_ = (expr); if (FAILED(result_)) return fail(#expr, result_); } while (0)

static int contains(const WCHAR *text, const WCHAR *match)
{
    int n = lstrlenW(match);
    for (int i = 0, end = lstrlenW(text) - n; i <= end; ++i)
        if (CompareStringOrdinal(text + i, n, match, n, TRUE) == CSTR_EQUAL)
            return 1;
    return 0;
}

static HRESULT start(void)
{
    IDXGIFactory1 *factory = NULL;
    D3D_FEATURE_LEVEL actual;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    TRY(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory));
    for (unsigned i = 0; i < 64; ++i) {
        DXGI_ADAPTER_DESC1 desc;
        HRESULT hr = IDXGIFactory1_EnumAdapters1(factory, i, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND)
            break;
        TRY(hr);
        TRY(IDXGIAdapter1_GetDesc1(adapter, &desc));
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            (contains(desc.Description, L"Mali-G57") || contains(desc.Description, L"MT6789"))) {
            char label[512];
            if (WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, label, sizeof(label), NULL, NULL)) {
                say(label);
                say("\r\n");
            }
            IDXGIFactory1_Release(factory);
            TRY(D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL,
                                  D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, ARRAYSIZE(levels),
                                  D3D11_SDK_VERSION, &device, &actual, &context));
            if (!GetModuleHandleW(L"maliumd_arm64.dll"))
                return fail("Mali ARM64 UMD not loaded", E_FAIL);
            return S_OK;
        }
        IDXGIAdapter1_Release(adapter);
        adapter = NULL;
    }
    IDXGIFactory1_Release(factory);
    return fail("No hardware MT6789 adapter", DXGI_ERROR_NOT_FOUND);
}

static HRESULT compile(const char *source, const char *profile, ID3DBlob **shader)
{
    ID3DBlob *error = NULL;
    HRESULT hr = D3DCompile(source, lstrlenA(source), NULL, NULL, NULL, "main", profile,
                            D3DCOMPILE_ENABLE_STRICTNESS, 0, shader, &error);
    if (error) {
        say((const char *)ID3D10Blob_GetBufferPointer(error));
        ID3D10Blob_Release(error);
    }
    return hr;
}

/* BT.709 studio swing. The Y and UV planes have independent row strides.
 * The shader runs with integer texel loads, including at chroma edges. */
static HRESULT nv12(void)
{
    static const char vsText[] =
        "float4 main(uint id:SV_VertexID):SV_Position {"
        "return float4(id==2?3.0:-1.0,id==1?3.0:-1.0,0,1);}";
    static const char psText[] =
        "Texture2D<float> yPlane:register(t0); Texture2D<float2> uvPlane:register(t1);"
        "float4 main(float4 pos:SV_Position):SV_Target { int2 p=int2(pos.xy);"
        "float y=(yPlane.Load(int3(p,0))*255.0-16.0)/219.0;"
        "float2 c=(uvPlane.Load(int3(p/2,0))*255.0-128.0)/224.0;"
        "return float4(saturate(y+float3(1.5748*c.y,-0.187324*c.x-0.468124*c.y,1.8556*c.x)),1);}";
    static const BYTE y[16] = {16,16,235,235,63,63,32,32, 16,16,235,235,63,63,32,32};
    static const BYTE uv[8] = {128,128,128,128,102,240,240,118};
    static const BYTE expected[4][3] = {{0,0,0},{255,255,255},{255,0,0},{0,0,255}};
    ID3DBlob *v = NULL, *p = NULL;
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    ID3D11Texture2D *planes[2] = {0}, *target = NULL, *copy = NULL;
    ID3D11ShaderResourceView *views[2] = {0};
    ID3D11RenderTargetView *rt = NULL;
    D3D11_TEXTURE2D_DESC desc = {0};
    D3D11_MAPPED_SUBRESOURCE pixels;
    D3D11_VIEWPORT viewport = {0, 0, 8, 2, 0, 1};
    TRY(compile(vsText, "vs_4_0", &v));
    TRY(compile(psText, "ps_4_0", &p));
    TRY(ID3D11Device_CreateVertexShader(device, ID3D10Blob_GetBufferPointer(v), ID3D10Blob_GetBufferSize(v),
                                        NULL, &vs));
    TRY(ID3D11Device_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(p), ID3D10Blob_GetBufferSize(p),
                                       NULL, &ps));
    ID3D10Blob_Release(v);
    ID3D10Blob_Release(p);
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    for (unsigned i = 0; i < 2; ++i) {
        D3D11_SUBRESOURCE_DATA data = {i ? uv : y, 8, 0};
        desc.Width = 8 >> i;
        desc.Height = 2 >> i;
        desc.Format = i ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8_UNORM;
        TRY(ID3D11Device_CreateTexture2D(device, &desc, &data, &planes[i]));
        TRY(ID3D11Device_CreateShaderResourceView(device, (ID3D11Resource *)planes[i], NULL, &views[i]));
    }
    desc.Width = 8;
    desc.Height = 2;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    TRY(ID3D11Device_CreateTexture2D(device, &desc, NULL, &target));
    TRY(ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)target, NULL, &rt));
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.BindFlags = 0;
    TRY(ID3D11Device_CreateTexture2D(device, &desc, NULL, &copy));
    ID3D11DeviceContext_RSSetViewports(context, 1, &viewport);
    ID3D11DeviceContext_IASetPrimitiveTopology(context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(context, vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(context, ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(context, 0, 2, views);
    ID3D11DeviceContext_OMSetRenderTargets(context, 1, &rt, NULL);
    ID3D11DeviceContext_Draw(context, 3, 0);
    ID3D11DeviceContext_ClearState(context);
    ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)copy, (ID3D11Resource *)target);
    TRY(ID3D11DeviceContext_Map(context, (ID3D11Resource *)copy, 0, D3D11_MAP_READ, 0, &pixels));
    unsigned errors = 0;
    for (unsigned row = 0; row < 2; ++row) {
        const BYTE *r = (const BYTE *)pixels.pData + row * pixels.RowPitch;
        for (unsigned x = 0; x < 8; ++x) {
            for (unsigned i = 0; i < 3; ++i) {
                int d = (int)r[x * 4 + i] - expected[x / 2][i];
                errors += d < -3 || d > 3;
            }
            errors += r[4 * x + 3] != 255;
        }
    }
    ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)copy, 0);
    ID3D11Texture2D_Release(copy);
    ID3D11RenderTargetView_Release(rt);
    ID3D11Texture2D_Release(target);
    for (unsigned i = 0; i < 2; ++i) {
        ID3D11ShaderResourceView_Release(views[i]);
        ID3D11Texture2D_Release(planes[i]);
    }
    ID3D11PixelShader_Release(ps);
    ID3D11VertexShader_Release(vs);
    return errors ? fail("D3D11 NV12 pixel mismatch", E_FAIL) : ID3D11Device_GetDeviceRemovedReason(device);
}

/* Decoder profile enumeration alone cannot prove that a picture reached
 * a hardware surface. Check the input codec and returned D3D11 textures. */
static HRESULT decode(const WCHAR *path)
{
    ID3D11VideoDevice *video = NULL;
    IMFDXGIDeviceManager *manager = NULL;
    IMFAttributes *attributes = NULL;
    IMFSourceReader *reader = NULL;
    IMFMediaType *input = NULL, *output = NULL;
    GUID subtype;
    UINT key;
    BOOL supported = FALSE;
    const DWORD stream = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    TRY(ID3D11Device_QueryInterface(device, &IID_ID3D11VideoDevice, (void **)&video));
    TRY(ID3D11VideoDevice_CheckVideoDecoderFormat(video, &D3D11_DECODER_PROFILE_H264_VLD_NOFGT,
                                                  DXGI_FORMAT_NV12, &supported));
    ID3D11VideoDevice_Release(video);
    if (!supported)
        return fail("H.264 VLD with NV12 output unavailable", DXGI_ERROR_UNSUPPORTED);
    ID3D11Multithread *threads = NULL;
    TRY(ID3D11DeviceContext_QueryInterface(context, &IID_ID3D11Multithread, (void **)&threads));
    ID3D11Multithread_SetMultithreadProtected(threads, TRUE);
    ID3D11Multithread_Release(threads);
    TRY(MFCreateDXGIDeviceManager(&key, &manager));
    TRY(IMFDXGIDeviceManager_ResetDevice(manager, (IUnknown *)device, key));
    TRY(MFCreateAttributes(&attributes, 4));
    TRY(IMFAttributes_SetUnknown(attributes, &MF_SOURCE_READER_D3D_MANAGER, (IUnknown *)manager));
    TRY(IMFAttributes_SetUINT32(attributes, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE));
    TRY(IMFAttributes_SetUINT32(attributes, &MF_SOURCE_READER_DISABLE_DXVA, FALSE));
    TRY(MFCreateSourceReaderFromURL(path, attributes, &reader));
    TRY(IMFSourceReader_SetStreamSelection(reader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE));
    TRY(IMFSourceReader_SetStreamSelection(reader, stream, TRUE));
    TRY(IMFSourceReader_GetNativeMediaType(reader, stream, 0, &input));
    TRY(IMFMediaType_GetGUID(input, &MF_MT_SUBTYPE, &subtype));
    if (!IsEqualGUID(&subtype, &MFVideoFormat_H264))
        return fail("Expected H.264 input", E_INVALIDARG);
    TRY(MFCreateMediaType(&output));
    TRY(IMFMediaType_SetGUID(output, &MF_MT_MAJOR_TYPE, &MFMediaType_Video));
    TRY(IMFMediaType_SetGUID(output, &MF_MT_SUBTYPE, &MFVideoFormat_NV12));
    TRY(IMFSourceReader_SetCurrentMediaType(reader, stream, NULL, output));
    unsigned frames = 0;
    LONGLONG last = 0;
    for (unsigned i = 0; i < 128 && frames < 8; ++i) {
        IMFSample *sample = NULL;
        IMFMediaBuffer *buffer = NULL;
        IMFDXGIBuffer *dxgi = NULL;
        ID3D11Texture2D *tex = NULL;
        ID3D11Device *producer = NULL;
        D3D11_TEXTURE2D_DESC desc;
        DWORD flags;
        LONGLONG timestamp;
        TRY(IMFSourceReader_ReadSample(reader, stream, 0, NULL, &flags, &timestamp, &sample));
        if (flags & MF_SOURCE_READERF_ERROR)
            return fail("Reader error", E_FAIL);
        if (!sample) {
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
                break;
            continue;
        }
        TRY(IMFSample_GetBufferByIndex(sample, 0, &buffer));
        TRY(IMFMediaBuffer_QueryInterface(buffer, &IID_IMFDXGIBuffer, (void **)&dxgi));
        TRY(IMFDXGIBuffer_GetResource(dxgi, &IID_ID3D11Texture2D, (void **)&tex));
        ID3D11Texture2D_GetDesc(tex, &desc);
        ID3D11Texture2D_GetDevice(tex, &producer);
        BOOL valid = producer == device && desc.Format == DXGI_FORMAT_NV12 &&
                     (desc.BindFlags & D3D11_BIND_DECODER) && desc.Usage == D3D11_USAGE_DEFAULT &&
                     !desc.CPUAccessFlags && (!frames || timestamp > last);
        ID3D11Device_Release(producer);
        ID3D11Texture2D_Release(tex);
        IMFDXGIBuffer_Release(dxgi);
        IMFMediaBuffer_Release(buffer);
        IMFSample_Release(sample);
        if (!valid)
            return fail("Unexpected decoder surface or timestamp", E_FAIL);
        last = timestamp;
        frames++;
    }
    IMFMediaType_Release(output);
    IMFMediaType_Release(input);
    IMFSourceReader_Release(reader);
    IMFAttributes_Release(attributes);
    IMFDXGIDeviceManager_Release(manager);
    return frames == 8 ? ID3D11Device_GetDeviceRemovedReason(device) : fail("Fewer than eight frames", E_FAIL);
}

void mainCRTStartup(void)
{
    int argc = 0;
    WCHAR **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (FAILED(start()))
        ExitProcess(2);
    if (FAILED(nv12()))
        ExitProcess(3);
    say("PASS Mali Direct3D11 draw and NV12 BT.709 pixel readback\r\n");
    if (!argv || argc != 2 || GetFileAttributesW(argv[1]) == INVALID_FILE_ATTRIBUTES) {
        say("Supply a local H.264 MP4 file to check decoder surfaces\r\n");
        ExitProcess(4);
    }
    if (FAILED(CoInitializeEx(NULL, COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION, MFSTARTUP_FULL)))
        ExitProcess(5);
    HRESULT hr = decode(argv[1]);
    LocalFree(argv);
    ID3D11DeviceContext_Release(context);
    ID3D11Device_Release(device);
    IDXGIAdapter1_Release(adapter);
    if (SUCCEEDED(hr)) {
        MFShutdown();
        CoUninitialize();
        say("PASS Eight H.264 NV12 decoder surfaces on the selected Mali adapter\r\n");
    }
    ExitProcess(SUCCEEDED(hr) ? 0 : 6);
}
