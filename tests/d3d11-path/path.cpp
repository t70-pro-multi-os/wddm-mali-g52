// SPDX-License-Identifier: GPL-2.0
//
// d3d11-path: the waits and layouts of the D3D11 path as DWM and an
// application use it, timed on a driver whose jobs take a known time.
//
//   path.exe <path to libgallium_d3d10.dll> [latency in ms]
//
// With a latency, the driver is Panfrost on the shim's emulated kernel
// driver with MALIKM_FAKE_LATENCY_MS set to the same number: each job
// completes that long after the one before it. Then:
//
// - an event query is not done before the GPU is: GetData with
//   DO_NOT_FLUSH on an event that was never flushed answers S_FALSE, the
//   first GetData that flushes answers S_FALSE at once, and the event
//   reports TRUE about one job later (mesa-patches/0920);
// - events finish in order and one at a time: the first of five frames is
//   done while the last is still running (the shim's fences, malikm_drm.c);
// - GetData on an occlusion query never blocks (0920, 0921);
// - TIMESTAMP_DISJOINT gives 1 GHz, the unit of the timestamps (0921),
//   and is not disjoint: the emulated kernel driver gives the counter's
//   frequency, so the UMD is told uAPI 1.3 (the shim's wddm_minor); two
//   timestamp queries around a frame finish (their values are not
//   checked: no job runs);
// - a WRITE_DISCARD map of a dynamic vertex buffer that a pending job reads
//   does not wait;
// - a read map of a staging texture waits for the copy into it, not for
//   the jobs submitted after the copy (0923: linear, so no blit at map;
//   the shim's emulated driver waits for the BO's own job);
// - the blt model back buffer of a window swap chain is created (its
//   modifier goes to the UMD log: 0922).
//
// Without a latency (softpipe) only the answers are checked, not the
// times. It prints one line per part with the times; exit code 0 = pass.
//
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")

static const char kHlsl[] =
    "float4 vs(float2 p : POSITION) : SV_Position { return float4(p, 0.0, 1.0); }\n"
    "float4 ps() : SV_Target { return float4(1.0, 0.0, 0.0, 1.0); }\n";

static int failures;

#define CHECK(hr, what)                                                       \
    do {                                                                      \
        if (FAILED(hr)) {                                                     \
            printf("FAIL %s: hr=0x%08lx\n", what, (unsigned long)(hr));       \
            return 1;                                                         \
        }                                                                     \
    } while (0)

#define EXPECT(cond, ...)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            printf("FAIL line %d: ", __LINE__);                               \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
            failures++;                                                       \
        }                                                                     \
    } while (0)

static double
now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static ID3D11RenderTargetView *rtv[2];
static ID3D11Buffer *vb;

/* One frame into target i: a clear and a triangle. */
static void
frame(int i)
{
    const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    UINT stride = 8, offset = 0;
    ctx->OMSetRenderTargets(1, &rtv[i], NULL);
    ctx->ClearRenderTargetView(rtv[i], blue);
    ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    ctx->Draw(3, 0);
}

/* GetData until S_OK, at most limit_ms; its time from start, or -1. */
static double
poll_until_done(ID3D11Asynchronous *q, void *data, UINT size, UINT flags, double start,
                double limit_ms, unsigned *polls)
{
    for (;;) {
        HRESULT hr = ctx->GetData(q, data, size, flags);
        if (polls)
            (*polls)++;
        if (hr == S_OK)
            return now_ms() - start;
        if (hr != S_FALSE) {
            printf("FAIL GetData: hr=0x%08lx\n", (unsigned long)hr);
            failures++;
            return -1;
        }
        if (now_ms() - start > limit_ms)
            return -1;
        Sleep(1);
    }
}

int main(int argc, char **argv)
{
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

    const char *dll = argc > 1 ? argv[1] : "libgallium_d3d10.dll";
    const double L = argc > 2 ? atof(argv[2]) : 0.0;
    const bool timed = L > 0.0;
    /* "At once": well under one job, with room for a busy runner. */
    const double fast = timed ? L * 0.4 : 1e9;

    HMODULE sw = LoadLibraryA(dll);
    if (!sw) {
        printf("FAIL LoadLibrary(%s): %lu\n", dll, GetLastError());
        return 1;
    }

    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "mali-path";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowA("mali-path", "mali-path", WS_OVERLAPPEDWINDOW, 0, 0, 200, 200,
                              NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) {
        printf("FAIL CreateWindow: %lu\n", GetLastError());
        return 1;
    }
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);

    /* A blt model swap chain: its back buffer is BIND_PRESENT and neither a
     * primary nor shared. */
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 128;
    sd.BufferDesc.Height = 128;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_10_0, got;
    IDXGISwapChain *swap = NULL;
    CHECK(D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_SOFTWARE, sw, 0, &want, 1,
                                        D3D11_SDK_VERSION, &sd, &swap, &dev, &got, &ctx),
          "D3D11CreateDeviceAndSwapChain");
    printf("device and blt model swap chain created, feature level 0x%x, %s\n", got,
           timed ? "jobs timed" : "answers only");

    ID3D11Texture2D *back = NULL;
    CHECK(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back), "GetBuffer");
    ID3D11RenderTargetView *back_rtv = NULL;
    CHECK(dev->CreateRenderTargetView(back, NULL, &back_rtv), "CreateRenderTargetView(back)");

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 128;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *rt[2] = {};
    for (int i = 0; i < 2; i++) {
        CHECK(dev->CreateTexture2D(&td, NULL, &rt[i]), "CreateTexture2D(rt)");
        CHECK(dev->CreateRenderTargetView(rt[i], NULL, &rtv[i]), "CreateRenderTargetView");
    }
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = NULL;
    CHECK(dev->CreateTexture2D(&td, NULL, &staging), "CreateTexture2D(staging)");

    ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
    HRESULT hr = D3DCompile(kHlsl, sizeof(kHlsl) - 1, "path", NULL, NULL, "vs", "vs_4_0", 0, 0, &vsb, &err);
    if (FAILED(hr)) { printf("FAIL vs compile: %s\n", err ? (char *)err->GetBufferPointer() : "?"); return 1; }
    hr = D3DCompile(kHlsl, sizeof(kHlsl) - 1, "path", NULL, NULL, "ps", "ps_4_0", 0, 0, &psb, &err);
    if (FAILED(hr)) { printf("FAIL ps compile: %s\n", err ? (char *)err->GetBufferPointer() : "?"); return 1; }
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    CHECK(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), NULL, &vs), "CreateVertexShader");
    CHECK(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), NULL, &ps), "CreatePixelShader");

    const float verts[] = {0.0f, 0.8f, 0.8f, -0.8f, -0.8f, -0.8f};
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(verts);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D3D11_SUBRESOURCE_DATA init = {verts, 0, 0};
    CHECK(dev->CreateBuffer(&bd, &init, &vb), "CreateBuffer(dynamic)");
    D3D11_INPUT_ELEMENT_DESC ied = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    ID3D11InputLayout *il = NULL;
    CHECK(dev->CreateInputLayout(&ied, 1, vsb->GetBufferPointer(), vsb->GetBufferSize(), &il), "CreateInputLayout");
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    ID3D11RasterizerState *rs = NULL;
    CHECK(dev->CreateRasterizerState(&rd, &rs), "CreateRasterizerState");
    D3D11_VIEWPORT vp = {0.0f, 0.0f, 128.0f, 128.0f, 0.0f, 1.0f};
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(rs);
    ctx->IASetInputLayout(il);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs, NULL, 0);
    ctx->PSSetShader(ps, NULL, 0);

    /* Warm up: shaders compiled, buffers made, the queue idle. */
    frame(0);
    ctx->Flush();
    D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
    ID3D11Query *ev[5] = {};
    for (int i = 0; i < 5; i++)
        CHECK(dev->CreateQuery(&qd, &ev[i]), "CreateQuery(event)");
    BOOL b = FALSE;
    ctx->End(ev[0]);
    if (poll_until_done(ev[0], &b, sizeof b, 0, now_ms(), 10000, NULL) < 0)
        EXPECT(0, "the warm-up event never finished");

    /* Event: no flush, then the flush, then done about a job later. */
    frame(0);
    double t0 = now_ms();
    ctx->End(ev[0]);
    b = TRUE;
    hr = ctx->GetData(ev[0], &b, sizeof b, D3D11_ASYNC_GETDATA_DONOTFLUSH);
    double nf_ms = now_ms() - t0;
    EXPECT(hr == S_FALSE, "an event never flushed answered 0x%08lx with DONOTFLUSH (data %d)",
           (unsigned long)hr, b);
    double t1 = now_ms();
    hr = ctx->GetData(ev[0], &b, sizeof b, 0);
    double first_ms = now_ms() - t1;
    if (timed)
        EXPECT(hr == S_FALSE, "the first GetData that flushed found the event done (0x%08lx)",
               (unsigned long)hr);
    EXPECT(first_ms < fast, "the first GetData that flushed took %.1f ms", first_ms);
    unsigned polls = 0;
    b = FALSE;
    double done_ms = poll_until_done(ev[0], &b, sizeof b, 0, t0, 10000, &polls);
    EXPECT(done_ms >= 0, "the event did not finish within 10 s");
    EXPECT(b == TRUE, "the finished event's data is %d, not TRUE", b);
    if (timed)
        EXPECT(done_ms >= 0.5 * L, "the event was done %.1f ms after End, before its job", done_ms);
    printf("event: DONOTFLUSH answered in %.2f ms, the first flushing GetData in %.2f ms,"
           " done %.1f ms after End in %u polls\n", nf_ms, first_ms, done_ms, polls);

    /* DONOTFLUSH only: still finishes (the flush after some polls). */
    frame(0);
    t0 = now_ms();
    ctx->End(ev[0]);
    polls = 0;
    done_ms = poll_until_done(ev[0], &b, sizeof b, D3D11_ASYNC_GETDATA_DONOTFLUSH, t0, 10000, &polls);
    EXPECT(done_ms >= 0 && b == TRUE, "an event polled only with DONOTFLUSH never finished");
    printf("event polled with DONOTFLUSH only: done %.1f ms after End in %u polls\n", done_ms, polls);

    /* Five frames, an event after each: the first is done while the last
     * still runs. */
    t0 = now_ms();
    for (int i = 0; i < 5; i++) {
        frame(i & 1);
        ctx->End(ev[i]);
        ctx->Flush();
    }
    double submit_ms = now_ms() - t0;
    done_ms = poll_until_done(ev[0], &b, sizeof b, 0, t0, 10000, NULL);
    BOOL last = FALSE;
    HRESULT last_hr = ctx->GetData(ev[4], &last, sizeof last, D3D11_ASYNC_GETDATA_DONOTFLUSH);
    double last_ms = poll_until_done(ev[4], &last, sizeof last, 0, t0, 10000, NULL);
    EXPECT(done_ms >= 0 && last_ms >= 0, "the five events did not all finish");
    if (timed) {
        EXPECT(last_hr == S_FALSE, "the fifth event was done when the first was: a wait for the"
               " first waited for all");
        EXPECT(last_ms > done_ms + L, "the fifth event finished %.1f ms after the first",
               last_ms - done_ms);
    }
    printf("five frames: submitted in %.1f ms, the first event done after %.1f ms, the fifth"
           " after %.1f ms\n", submit_ms, done_ms, last_ms);

    /* Occlusion: GetData does not block. */
    D3D11_QUERY_DESC od = {D3D11_QUERY_OCCLUSION, 0};
    ID3D11Query *occ = NULL;
    CHECK(dev->CreateQuery(&od, &occ), "CreateQuery(occlusion)");
    ctx->Begin(occ);
    frame(0);
    ctx->End(occ);
    UINT64 samples = 0;
    double worst = 0;
    t0 = now_ms();
    polls = 0;
    for (;;) {
        double t = now_ms();
        hr = ctx->GetData(occ, &samples, sizeof samples, 0);
        double d = now_ms() - t;
        worst = d > worst ? d : worst;
        polls++;
        if (hr != S_FALSE || now_ms() - t0 > 10000)
            break;
        Sleep(1);
    }
    EXPECT(hr == S_OK, "the occlusion query did not finish: 0x%08lx", (unsigned long)hr);
    EXPECT(worst < fast, "a GetData on the occlusion query blocked for %.1f ms", worst);
    if (timed)
        EXPECT(polls > 1, "the occlusion query was ready at the first GetData");
    printf("occlusion: %u GetData calls, the longest %.2f ms, done after %.1f ms\n", polls, worst,
           now_ms() - t0);

    /* Timestamps: their frequency, and two around a frame. */
    D3D11_QUERY_DESC dd = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    D3D11_QUERY_DESC td2 = {D3D11_QUERY_TIMESTAMP, 0};
    ID3D11Query *dj = NULL, *ts[2] = {NULL, NULL};
    CHECK(dev->CreateQuery(&dd, &dj), "CreateQuery(disjoint)");
    CHECK(dev->CreateQuery(&td2, &ts[0]), "CreateQuery(timestamp)");
    CHECK(dev->CreateQuery(&td2, &ts[1]), "CreateQuery(timestamp)");
    ctx->Begin(dj);
    ctx->End(ts[0]);
    frame(0);
    ctx->End(ts[1]);
    ctx->End(dj);
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT djd = {};
    UINT64 tv[2] = {0, 0};
    EXPECT(poll_until_done(dj, &djd, sizeof djd, 0, now_ms(), 10000, NULL) >= 0,
           "TIMESTAMP_DISJOINT did not finish");
    for (int i = 0; i < 2; i++)
        EXPECT(poll_until_done(ts[i], &tv[i], sizeof tv[i], 0, now_ms(), 10000, NULL) >= 0,
               "timestamp query %d did not finish", i);
    if (timed) {
        EXPECT(djd.Frequency == 1000000000ull, "TIMESTAMP_DISJOINT frequency %llu, not 1 GHz",
               (unsigned long long)djd.Frequency);
        EXPECT(!djd.Disjoint, "TIMESTAMP_DISJOINT is disjoint: no timestamp frequency");
    }
    printf("timestamps: frequency %llu, disjoint %d; two around a frame: %llu, %llu\n",
           (unsigned long long)djd.Frequency, djd.Disjoint, (unsigned long long)tv[0],
           (unsigned long long)tv[1]);
    ts[0]->Release();
    ts[1]->Release();

    /* A dynamic buffer that pending jobs read: WRITE_DISCARD does not wait. */
    D3D11_MAPPED_SUBRESOURCE m;
    worst = 0;
    for (int i = 0; i < 8; i++) {
        frame(i & 1);
        ctx->Flush();
        double t = now_ms();
        hr = ctx->Map(vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
        double d = now_ms() - t;
        worst = d > worst ? d : worst;
        if (FAILED(hr)) {
            EXPECT(0, "Map(WRITE_DISCARD) of the vertex buffer: 0x%08lx", (unsigned long)hr);
            break;
        }
        memcpy(m.pData, verts, sizeof verts);
        ctx->Unmap(vb, 0);
    }
    EXPECT(worst < fast, "a WRITE_DISCARD map of a buffer in use took %.1f ms", worst);
    printf("dynamic buffer: the longest of 8 WRITE_DISCARD maps took %.2f ms\n", worst);

    /* Wait for the queue, then: a frame copied into the staging texture,
     * four more frames into the other target, and the staging map. */
    ctx->End(ev[0]);
    poll_until_done(ev[0], &b, sizeof b, 0, now_ms(), 10000, NULL);
    frame(0);
    ctx->CopyResource(staging, rt[0]);
    ctx->Flush();
    t0 = now_ms();
    for (int i = 0; i < 4; i++) {
        frame(1);
        ctx->Flush();
    }
    double t2 = now_ms();
    hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m);
    double map_ms = now_ms() - t2;
    EXPECT(SUCCEEDED(hr), "Map(READ) of the staging texture: 0x%08lx", (unsigned long)hr);
    if (SUCCEEDED(hr))
        ctx->Unmap(staging, 0);
    /* Up to the copy: the frame's two jobs and the copy's two, about 4 L
     * from the first. Waiting for the four frames after it as well is
     * 12 L, and with an AFBC staging texture a blit at map time comes
     * after those. */
    if (timed)
        EXPECT(map_ms < 8.0 * L, "the staging map waited %.1f ms: for the jobs after the copy",
               map_ms);
    printf("staging: the read map waited %.1f ms, with four frames submitted after the copy"
           " (%.1f ms to submit)\n", map_ms, t2 - t0);

    /* A present, so the back buffer is drawn into and read. */
    const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    ctx->OMSetRenderTargets(1, &back_rtv, NULL);
    ctx->ClearRenderTargetView(back_rtv, green);
    hr = swap->Present(0, 0);
    EXPECT(SUCCEEDED(hr), "Present: 0x%08lx", (unsigned long)hr);

    for (int i = 0; i < 5; i++)
        ev[i]->Release();
    occ->Release();
    dj->Release();
    staging->Release();
    for (int i = 0; i < 2; i++) {
        rtv[i]->Release();
        rt[i]->Release();
    }
    back_rtv->Release();
    back->Release();
    vb->Release();
    il->Release();
    rs->Release();
    vs->Release();
    ps->Release();
    swap->Release();
    ctx->Release();
    dev->Release();
    DestroyWindow(hwnd);
    if (failures)
        printf("%d check(s) failed\n", failures);
    else
        printf("PASS\n");
    return failures ? 1 : 0;
}
