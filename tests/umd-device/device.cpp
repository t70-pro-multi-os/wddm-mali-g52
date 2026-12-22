// SPDX-License-Identifier: MIT
//
// The user-mode driver on maliwddm's adapter, with no GPU and no Direct3D
// runtime: this program is the runtime. It opens libgallium_d3d10.dll the way
// D3D10 and D3D11 do (OpenAdapter10_2, CreateDevice), answers the adapter
// query as maliwddm does and plays its escapes for a Mali-G57, and checks:
//
// - a device is made where maliwddm runs the GPU (Panfrost on it, one
//   context), and it is not where the GPU did not come up or gives no
//   context: CreateDevice then fails (mesa-patches/0927), and leaves nothing
//   behind that keeps the next device from being made;
// - on an adapter that is not maliwddm's (a software runtime) softpipe still
//   stands in for a Mali that is not there;
// - which processes get what Chromium's GPU process needs (0928): the D3D11.1
//   interface with UmdReportFL11 1, 4x multisampling with UmdMsaa 1, a
//   redirected present with UmdRedirect 2. It is told by --type=gpu-process,
//   whatever the program is called.
//
//   device.exe <path to libgallium_d3d10.dll> [--type=gpu-process]
//
// It needs GALLIUM_DRIVER=panfrost. One line per case; exit code 0 = pass.
//
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <d3d9types.h>
#include <d3dumddi.h>
#define D3D10DDI_MINOR_HEADER_VERSION 2
#include <d3d10_1.h>
#include <d3d10umddi.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "maliwddm_abi.h"

#define RT_ADAPTER ((HANDLE)(ULONG_PTR)0xa0000)
#define RT_DEVICE ((HANDLE)(ULONG_PTR)0xd0000)
#define RT_CONTEXT ((HANDLE)(ULONG_PTR)0xc0000)
#define KMD_ALLOCATIONS 4096
#define LISTS 256

// ---- maliwddm behind the runtime's callbacks ----

static bool kmd_there = true;   // the adapter is maliwddm's
static bool gpu_up = true;      // its GPU came up: MW_ESCAPE_GPU_INFO has values
static bool gives_context = true;

static struct {
   void *cpu;
   UINT64 va, size;
} allocs[KMD_ALLOCATIONS];
static UINT64 next_va = 0x10000000;
static UINT contexts, renders, errors;
static BYTE cmdbuf[4096];
static D3DDDI_ALLOCATIONLIST alist[LISTS];
static D3DDDI_PATCHLOCATIONLIST plist[LISTS];

// MW_ESCAPE_GPU_INFO of the MT6789's Mali-G57 MC2, by DRM_PANFROST_PARAM_*:
// the values of the shim's emulated one (win32-compat/malikm_drm.c, fake_drm),
// and 0 for the others up to the last of them.
static const struct { UINT param; UINT64 value; } g57[] = {
   {0, 0x9093},     // GPU_PROD_ID
   {1, 0x10},       // GPU_REVISION
   {2, 0x3},        // SHADER_PRESENT
   {3, 0x1},        // TILER_PRESENT
   {4, 0x1},        // L2_PRESENT
   {6, 0xff},       // AS_PRESENT
   {7, 0x7},        // JS_PRESENT
   {8, 0x07120206}, // L2_FEATURES
   {10, 0x809},     // TILER_FEATURES
   {11, 0x1},       // MEM_FEATURES
   {12, 0x2830},    // MMU_FEATURES
   {18, 0xfe001e},  // TEXTURE_FEATURES0
   {38, 1},         // NR_CORE_GROUPS
   {40, 0},         // AFBC_FEATURES
};

static HRESULT APIENTRY
cb_query_adapter_info(HANDLE adapter, const D3DDDICB_QUERYADAPTERINFO *q)
{
   MW_UMD_ADAPTER_INFO i = {};

   if (!kmd_there)
      return E_NOTIMPL;
   if (adapter != RT_ADAPTER || q->PrivateDriverDataSize < sizeof i)
      return E_INVALIDARG;
   i.Magic = MW_UMD_INFO_MAGIC;
   i.Size = sizeof i;
   i.Ddi = 101;
   i.FeatureLevel = 0xa100;
   i.DecodeNode = MW_UMD_NO_NODE;
   i.Msaa = 1;
   i.ReportFl11 = 1;
   i.Redirect = MW_UMD_REDIRECT_BROWSERS;
   memcpy(q->pPrivateDriverData, &i, sizeof i);
   return S_OK;
}

static HRESULT APIENTRY
cb_escape(HANDLE adapter, const D3DDDICB_ESCAPE *e)
{
   void *d = e->pPrivateDriverData;

   if (!kmd_there || adapter != RT_ADAPTER || !d || e->PrivateDriverDataSize < sizeof(UINT))
      return E_NOTIMPL;
   switch (*(const UINT *)d) {
   case MW_ESCAPE_GPU_INFO: {
      MW_ESCAPE_GPU_INFO_DATA *g = (MW_ESCAPE_GPU_INFO_DATA *)d;
      if (e->PrivateDriverDataSize < sizeof *g)
         return E_INVALIDARG;
      g->Count = MW_GPU_PARAMS;
      g->Valid = 0;
      if (!gpu_up)
         return S_OK;
      for (UINT i = 0; i < ARRAYSIZE(g57); i++)
         g->Value[g57[i].param] = g57[i].value;
      g->Valid = (2ull << g57[ARRAYSIZE(g57) - 1].param) - 1;
      return S_OK;
   }
   case MW_ESCAPE_ALLOC_INFO: {
      MW_ESCAPE_ALLOC_INFO_DATA *a = (MW_ESCAPE_ALLOC_INFO_DATA *)d;
      const UINT i = (UINT)a->hAllocation - 1;
      if (i >= KMD_ALLOCATIONS || !allocs[i].cpu)
         return E_INVALIDARG;
      a->GpuVa = allocs[i].va;
      a->Size = allocs[i].size;
      return S_OK;
   }
   case MW_ESCAPE_STATS: {
      // Every job is done as it is submitted.
      MW_ESCAPE_STATS_DATA *s = (MW_ESCAPE_STATS_DATA *)d;
      s->LastSubmittedFence = s->LastCompletedFence = renders;
      s->Queued = s->Running = 0;
      return S_OK;
   }
   default:
      return E_NOTIMPL;         // a WDDM 1.3 KMD: no MW_ESCAPE_WDDM
   }
}

static HRESULT APIENTRY
cb_create_context(HANDLE device, D3DDDICB_CREATECONTEXT *c)
{
   if (!kmd_there || !gives_context || device != RT_DEVICE)
      return E_FAIL;
   contexts++;
   c->hContext = RT_CONTEXT;
   c->pCommandBuffer = cmdbuf;
   c->CommandBufferSize = sizeof cmdbuf;
   c->pAllocationList = alist;
   c->AllocationListSize = LISTS;
   c->pPatchLocationList = plist;
   c->PatchLocationListSize = LISTS;
   return S_OK;
}

static HRESULT APIENTRY
cb_allocate(HANDLE device, D3DDDICB_ALLOCATE *a)
{
   if (!kmd_there || device != RT_DEVICE)
      return E_FAIL;
   for (UINT k = 0; k < a->NumAllocations; k++) {
      const MW_ALLOCATION_INFO *info = (const MW_ALLOCATION_INFO *)a->pAllocationInfo[k].pPrivateDriverData;
      UINT i = 0;
      while (i < KMD_ALLOCATIONS && allocs[i].cpu)
         i++;
      if (i == KMD_ALLOCATIONS)
         return E_OUTOFMEMORY;
      allocs[i].cpu = VirtualAlloc(NULL, (SIZE_T)info->Size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      if (!allocs[i].cpu)
         return E_OUTOFMEMORY;
      allocs[i].size = info->Size;
      // An executable buffer stays inside one 16 MB window, as in the driver.
      if ((next_va >> 24) != ((next_va + info->Size - 1) >> 24))
         next_va = (next_va + 0xffffff) & ~0xffffffull;
      allocs[i].va = next_va;
      next_va += (info->Size + 0xffff) & ~0xffffull;
      a->pAllocationInfo[k].hAllocation = i + 1;
   }
   return S_OK;
}

static void
free_alloc(D3DKMT_HANDLE h)
{
   if (h && h <= KMD_ALLOCATIONS && allocs[h - 1].cpu) {
      VirtualFree(allocs[h - 1].cpu, 0, MEM_RELEASE);
      memset(&allocs[h - 1], 0, sizeof allocs[0]);
   }
}

static HRESULT APIENTRY
cb_deallocate(HANDLE, const D3DDDICB_DEALLOCATE *d)
{
   for (UINT k = 0; k < d->NumAllocations; k++)
      free_alloc(d->HandleList[k]);
   return S_OK;
}

static HRESULT APIENTRY
cb_lock(HANDLE, D3DDDICB_LOCK *l)
{
   const UINT i = (UINT)l->hAllocation - 1;
   if (i >= KMD_ALLOCATIONS || !allocs[i].cpu)
      return E_INVALIDARG;
   l->pData = allocs[i].cpu;
   return S_OK;
}

static HRESULT APIENTRY
cb_unlock(HANDLE, const D3DDDICB_UNLOCK *)
{
   return S_OK;
}

static HRESULT APIENTRY
cb_render(HANDLE device, D3DDDICB_RENDER *r)
{
   if (device != RT_DEVICE || r->hContext != RT_CONTEXT || r->NumAllocations > LISTS)
      return E_INVALIDARG;
   renders++;
   r->pNewCommandBuffer = cmdbuf;
   r->NewCommandBufferSize = sizeof cmdbuf;
   r->pNewAllocationList = alist;
   r->NewAllocationListSize = LISTS;
   r->pNewPatchLocationList = plist;
   r->NewPatchLocationListSize = LISTS;
   return S_OK;
}

static HRESULT APIENTRY
cb_signal2(HANDLE, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECT2 *s)
{
   SetEvent(s->CpuEventHandle);
   return S_OK;
}

static void APIENTRY
cb_set_error(D3D10DDI_HRTCORELAYER, HRESULT hr)
{
   printf("  SetErrorCb 0x%08lx\n", (unsigned long)hr);
   errors++;
}

// ---- the runtime ----

struct answer {
   HRESULT adapter, device;
   bool d3d11_1;                // the interface GetSupportedVersions lists
   UINT msaa4;                  // quality levels at 4 samples, B8G8R8A8
};

// One device as the runtime makes it, a flush, and its end.
static answer
run(PFND3D10DDI_OPENADAPTER open)
{
   static D3DDDI_DEVICECALLBACKS kt;
   static D3D10DDI_CORELAYER_DEVICECALLBACKS um;
   static DXGI_DDI_BASE_CALLBACKS dxgi;
   D3DDDI_ADAPTERCALLBACKS acb = {};
   D3D10_2DDI_ADAPTERFUNCS af = {};
   D3D10DDI_DEVICEFUNCS df = {};
   DXGI_DDI_BASE_FUNCTIONS dxf = {};
   D3D10DDIARG_OPENADAPTER oa = {};
   D3D10DDIARG_CREATEDEVICE cd = {};
   D3D10DDIARG_CALCPRIVATEDEVICESIZE cs = {};
   answer a = {E_FAIL, E_FAIL, false, 0};
   UINT64 versions[32];
   UINT32 n = ARRAYSIZE(versions);

   kt.pfnEscapeCb = cb_escape;
   kt.pfnCreateContextCb = cb_create_context;
   kt.pfnAllocateCb = cb_allocate;
   kt.pfnDeallocateCb = cb_deallocate;
   kt.pfnLockCb = cb_lock;
   kt.pfnUnlockCb = cb_unlock;
   kt.pfnRenderCb = cb_render;
   kt.pfnSignalSynchronizationObject2Cb = cb_signal2;
   um.pfnSetErrorCb = cb_set_error;
   acb.pfnQueryAdapterInfoCb = cb_query_adapter_info;

   oa.hRTAdapter.handle = RT_ADAPTER;
   oa.Interface = D3D10_0_DDI_INTERFACE_VERSION;
   oa.Version = D3D10_0_DDI_BUILD_VERSION << 16;
   oa.pAdapterCallbacks = &acb;
   oa.pAdapterFuncs_2 = &af;
   a.adapter = open(&oa);
   if (FAILED(a.adapter))
      return a;
   if (SUCCEEDED(af.pfnGetSupportedVersions(oa.hAdapter, &n, versions)))
      for (UINT32 i = 0; i < n; i++)
         a.d3d11_1 = a.d3d11_1 || (versions[i] >> 32) >= 0xb0001;

   cs.Interface = oa.Interface;
   cs.Version = oa.Version;
   cd.hRTDevice.handle = RT_DEVICE;
   cd.Interface = oa.Interface;
   cd.Version = oa.Version;
   cd.pKTCallbacks = &kt;
   cd.pDeviceFuncs = &df;
   cd.hDrvDevice.pDrvPrivate = calloc(1, af.pfnCalcPrivateDeviceSize(oa.hAdapter, &cs));
   cd.DXGIBaseDDI.pDXGIBaseCallbacks = &dxgi;
   cd.DXGIBaseDDI.pDXGIDDIBaseFunctions = &dxf;
   cd.pUMCallbacks = &um;
   a.device = af.pfnCreateDevice(oa.hAdapter, &cd);
   if (SUCCEEDED(a.device)) {
      df.pfnCheckMultisampleQualityLevels(cd.hDrvDevice, DXGI_FORMAT_B8G8R8A8_UNORM, 4, &a.msaa4);
      df.pfnFlush(cd.hDrvDevice);
      df.pfnDestroyDevice(cd.hDrvDevice);
   }
   af.pfnCloseAdapter(oa.hAdapter);
   free(cd.hDrvDevice.pDrvPrivate);
   for (UINT h = 1; h <= KMD_ALLOCATIONS; h++)   // they go with the runtime's device
      free_alloc(h);
   return a;
}

int
main(int argc, char **argv)
{
   const bool gpu_process = argc > 2 && !strcmp(argv[2], "--type=gpu-process");
   HMODULE dll = argc > 1 ? LoadLibraryA(argv[1]) : NULL;
   PFND3D10DDI_OPENADAPTER open =
      dll ? (PFND3D10DDI_OPENADAPTER)(void (*)(void))GetProcAddress(dll, "OpenAdapter10_2") : NULL;
   static const struct {
      const char *what;
      bool kmd, up, context;
      bool device;              // CreateDevice gives one
      UINT contexts;            // pfnCreateContextCb calls that succeed
   } cases[] = {
      {"maliwddm, its GPU up", true, true, true, true, 1},
      {"maliwddm, the GPU did not come up", true, false, true, false, 0},
      {"maliwddm, no context for the device", true, true, false, false, 0},
      {"maliwddm, its GPU up, after the refusals", true, true, true, true, 1},
      {"another adapter (a software runtime)", false, false, false, true, 0},
   };
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   if (!open) {
      printf("FAIL no OpenAdapter10_2 in %s (error %lu)\n", argc > 1 ? argv[1] : "(no file given)",
             (unsigned long)GetLastError());
      return 1;
   }
   for (UINT i = 0; i < ARRAYSIZE(cases); i++) {
      kmd_there = cases[i].kmd;
      gpu_up = cases[i].up;
      gives_context = cases[i].context;
      contexts = errors = 0;
      const answer a = run(open);
      const bool browser = gpu_process && cases[i].kmd;
      const HRESULT made = gpu_process ? S_OK : DXGI_STATUS_NO_REDIRECTION;
      const bool ok = a.adapter == S_OK && contexts == cases[i].contexts && !errors &&
                      a.device == (cases[i].device ? made : E_OUTOFMEMORY) &&
                      a.d3d11_1 == browser &&
                      (!cases[i].kmd || !cases[i].device || (a.msaa4 != 0) == browser);
      printf("%s %s: OpenAdapter 0x%08lx, CreateDevice 0x%08lx, %u context(s), D3D11.1 %s,"
             " %u quality level(s) at 4x\n", ok ? "ok  " : "FAIL", cases[i].what,
             (unsigned long)a.adapter, (unsigned long)a.device, contexts,
             a.d3d11_1 ? "offered" : "not offered", a.msaa4);
      failures += !ok;
   }
   printf("%s\n", failures ? "FAIL" : "PASS");
   return failures ? 1 : 0;
}
