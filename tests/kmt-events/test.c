// SPDX-License-Identifier: MIT
/*
 * The shim's D3DKMT path (an OpenGL or Vulkan process) on a mock KMD, with
 * and without completion events (D3DKMTSignalSynchronizationObject2 with a
 * CPU event after each Render).
 *
 * Built with win32-compat/malikm_drm.c and MALIKM_KMT_TEST, which makes the
 * shim take its D3DKMT functions from malikm_kmt_test_resolve() below. The
 * mock runs one in-order queue: each Render completes JOB_MS after the one
 * before it, on a thread of its own, and an enqueued CPU event is set when
 * the queue gets to it.
 *
 * The scenario is what Panfrost does each frame: submit a job, then ask
 * whether another buffer, one the job does not use, is busy (the BO cache
 * and WRITE_DISCARD maps ask with a timeout of 0), and wait for a syncobj.
 * Then the same waits on syncobjs with a state of their own, as the Vulkan
 * driver has them, and on the fences Gallium Panfrost makes from a sync
 * file without them. Last, a D3D shared resource opened as a BO
 * (malikm_import_shared), as the Vulkan driver's swap chain opens its D3D11
 * textures: its GPU address, how submissions list it, and its close.
 * Built with MALIKM_CLIENT_MINOR=6, as the Vulkan driver's kmod builds the
 * shim: the version it reports with and without the KMD's sync escape, a
 * cached BO, its flags, its syncs and its label. Built without it, as the
 * Direct3D UMD and the OpenGL ICD build it: 1.1, or 1.3 with the GPU's
 * timestamps. Either way, the timestamps: the frequency and the timestamp
 * through MW_ESCAPE_GPU_TIMESTAMP (carried forward while the KMD cannot
 * read it), and MW_CMD_CYCLE_COUNT on the chains that ask, a vertex/tiler
 * chain kept to be merged with its fragment chain too. Then more buffers than
 * the lists of a context hold, which grow with a render or do not, and the
 * buffers a failed render hands back; last, the Direct3D runtime's devices,
 * which reach the KMD through the runtime's callbacks: those the driver may
 * not bind, and more of them than any table with an end would take.
 *
 *   test.exe            with completion events and the GPU's timestamps;
 *                       the checks must hold
 *   test.exe noevents   a KMD from before both: no signal call, so every
 *                       answer waits for the whole queue, and no
 *                       timestamps, so no MW_CMD_CYCLE_COUNT is sent
 *
 * It prints a line of counts per part: WaitForIdle calls, fence polls (the
 * KMD's STATS escape), and the time the "is it busy" questions and the
 * waits took.
 */
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <d3d9types.h>   /* d3dumddi.h uses the D3D9 types */
#include <d3dumddi.h>
#include <errno.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/os_time.h"
#include "drm-uapi/drm.h"
#include "drm-uapi/panfrost_drm.h"
#include "maliwddm_abi.h"
#include "xf86drm.h"

typedef NTSTATUS (APIENTRY *KMT_FN)(void *);

#define M_INVALID ((NTSTATUS)0xC000000DL)       /* STATUS_INVALID_PARAMETER */
#define M_NO_MEMORY ((NTSTATUS)0xC0000017L)     /* STATUS_NO_MEMORY */
#define M_NOT_SUPPORTED ((NTSTATUS)0xC00000BBL) /* STATUS_NOT_SUPPORTED */
#define M_NOT_READY ((NTSTATUS)0xC00000A3L)     /* STATUS_DEVICE_NOT_READY */

int malikm_open(void);
int malikm_bind_d3dddi(HANDLE hRTAdapter, HANDLE hRTDevice, const void *pKTCallbacks,
                       const void *pDXGIBaseCallbacks);
void malikm_bind_done(void);
void malikm_unbind_d3dddi(void *hRTDevice);

/* The shim's log and its slow-call log (src/util/mali_slow.h), which
 * d3d10umd, the OpenGL ICD and panvk otherwise provide. */
void
DebugPrintf(const char *format, ...)
{
   (void)format;
}

uint64_t
mali_slow_now(void)
{
   return 0;
}

uint64_t
mali_slow_over(uint64_t t0)
{
   (void)t0;
   return 0;
}

void
mali_slow_log(uint64_t ticks, const char *op, const char *fmt, ...)
{
   (void)ticks;
   (void)op;
   (void)fmt;
}

/* ---- the mock KMD ---- */

#define JOB_MS 50
#define ADAPTER 0x100
#define DEVICE 0x200
#define CONTEXT 0x300
#define MAX_ALLOCS 1200
#define MAX_EVENTS 256
#define LIST_FIRST 256       /* the KMD's, DXGK_CONTEXTINFO */
#define LIST_MAX 4096

/* A context's buffers: a Render reads one set and hands back the other, its
 * lists as long as asked for, or with mock_grow 0 as they were at first. */
static struct {
   uint8_t cmd[4096];
   D3DDDI_ALLOCATIONLIST list[LIST_MAX];
   D3DDDI_PATCHLOCATIONLIST patch[LIST_MAX];
} bufs[2];
static int cur;
static UINT list_n = LIST_FIRST;
static int mock_grow = 1;
/* The next Render fails: 1 and hands back other buffers, 2 and none. */
static int mock_fail;
static LONG n_empty;         /* Renders without commands */

static struct {
   D3DKMT_HANDLE h;
   void *cpu;
   uint64_t va, size;
   uint32_t flags;      /* MW_ALLOC_* */
} allocs[MAX_ALLOCS];
static D3DKMT_HANDLE last_alloc;

/* MW_ESCAPE_SYNC_BO: answered unless a KMD without it is played; the ops
 * of every escape, in order. */
static int mock_sync_escape = 1;
static MW_SYNC_BO_OP sync_ops[256];
static uint32_t n_sync_ops, n_sync_escapes;
static uint64_t next_va = 0x10000000;

static SRWLOCK q_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE q_cv = CONDITION_VARIABLE_INIT;
static uint32_t submitted, completed;
static struct {
   uint32_t seq;
   HANDLE ev;
} events[MAX_EVENTS];
static uint32_t nevents;

static volatile LONG n_renders, n_wait_for_idle, n_fence_polls, n_signals;

/* The GPU's timestamps: given (frequency 42 in GPU_INFO, the timestamp
 * escape, MW_CMD_CYCLE_COUNT taken) unless a KMD from before them is
 * played; the escape refused while the GPU is "down". */
#define MOCK_TS_HZ 13000000ull
static int mock_timestamps = 1, mock_gpu_up = 1;
static LONG n_ts_reads;

/* The performance counter in MOCK_TS_HZ ticks: the system counter. */
static uint64_t
mock_ts(void)
{
   LARGE_INTEGER c, f;
   QueryPerformanceCounter(&c);
   QueryPerformanceFrequency(&f);
   uint64_t q = (uint64_t)c.QuadPart, hz = (uint64_t)f.QuadPart;
   return q / hz * MOCK_TS_HZ + q % hz * MOCK_TS_HZ / hz;
}

/* The commands of the last Render. */
static MW_COMMAND last_cmds[8];
static UINT last_cmd_n;

/* The allocation list of the last Render. */
static D3DDDI_ALLOCATIONLIST last_list[LIST_MAX];
static UINT last_list_n;

/* One D3D shared resource, opened as the resource RESOURCE with one
 * allocation of SHARED_SIZE bytes. */
#define SHARE 0x40000002
#define RESOURCE 0x500
#define SHARED_SIZE (1u << 20)
static int shared_opened, shared_closed_idle = -1;

/* The queue: one job at a time, JOB_MS each, in order. */
static DWORD WINAPI
gpu_thread(void *arg)
{
   (void)arg;
   AcquireSRWLockExclusive(&q_lock);
   for (;;) {
      while (completed == submitted)
         SleepConditionVariableSRW(&q_cv, &q_lock, INFINITE, 0);
      ReleaseSRWLockExclusive(&q_lock);
      Sleep(JOB_MS);
      AcquireSRWLockExclusive(&q_lock);
      completed++;
      for (uint32_t i = 0; i < nevents;) {
         if (events[i].seq <= completed) {
            SetEvent(events[i].ev);
            CloseHandle(events[i].ev);
            events[i] = events[--nevents];
         } else {
            i++;
         }
      }
      WakeAllConditionVariable(&q_cv);
   }
   return 0;
}

static NTSTATUS APIENTRY
m_enum_adapters2(void *p)
{
   D3DKMT_ENUMADAPTERS2 *e = p;
   if (!e->pAdapters || e->NumAdapters < 1)
      return M_INVALID;
   memset(&e->pAdapters[0], 0, sizeof(e->pAdapters[0]));
   e->pAdapters[0].hAdapter = ADAPTER;
   e->pAdapters[0].AdapterLuid.LowPart = 1;
   e->NumAdapters = 1;
   return 0;
}

static NTSTATUS APIENTRY
m_escape(void *p)
{
   D3DKMT_ESCAPE *e = p;
   uint32_t code;
   if (!e->pPrivateDriverData || e->PrivateDriverDataSize < sizeof(code))
      return M_INVALID;
   memcpy(&code, e->pPrivateDriverData, sizeof(code));
   switch (code) {
   case MW_ESCAPE_GPU_INFO: {
      MW_ESCAPE_GPU_INFO_DATA *g = e->pPrivateDriverData;
      if (e->PrivateDriverDataSize < sizeof(*g))
         return M_INVALID;
      g->Value[DRM_PANFROST_PARAM_GPU_PROD_ID] = 0x9093;
      g->Count = 1;
      g->Valid = 1ull << DRM_PANFROST_PARAM_GPU_PROD_ID;
      if (mock_timestamps) {
         g->Count = MW_GPU_PARAMS;
         g->Value[DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP_FREQUENCY] = MOCK_TS_HZ;
         g->Valid |= 1ull << DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP_FREQUENCY;
      }
      return 0;
   }
   case MW_ESCAPE_GPU_TIMESTAMP: {
      MW_ESCAPE_GPU_TIMESTAMP_DATA *d = e->pPrivateDriverData;
      LARGE_INTEGER c, f;
      if (!mock_timestamps)
         return M_NOT_SUPPORTED;
      if (e->PrivateDriverDataSize < sizeof(*d))
         return M_INVALID;
      if (!mock_gpu_up)
         return M_NOT_READY;
      QueryPerformanceFrequency(&f);
      QueryPerformanceCounter(&c);
      d->CpuBefore = (uint64_t)c.QuadPart;
      d->Timestamp = mock_ts();
      QueryPerformanceCounter(&c);
      d->CpuAfter = (uint64_t)c.QuadPart;
      d->CpuFrequency = (uint64_t)f.QuadPart;
      d->Flags = MW_GPU_TS_RUNNING;
      InterlockedIncrement(&n_ts_reads);
      return 0;
   }
   case MW_ESCAPE_UMD: {
      /* The switches: a batch's two chains as one render. */
      MW_ESCAPE_UMD_DATA *d = e->pPrivateDriverData;
      if (e->PrivateDriverDataSize < sizeof(*d))
         return M_INVALID;
      d->Flags = MW_UMD_FLAG_VALID | MW_UMD_FLAG_MERGE_SUBMIT;
      return 0;
   }
   case MW_ESCAPE_ALLOC_INFO: {
      MW_ESCAPE_ALLOC_INFO_DATA *a = e->pPrivateDriverData;
      for (int i = 0; i < MAX_ALLOCS; i++) {
         if (allocs[i].h && allocs[i].h == a->hAllocation) {
            a->GpuVa = allocs[i].va;
            a->Size = allocs[i].size;
            return 0;
         }
      }
      return M_INVALID;
   }
   case MW_ESCAPE_STATS: {
      MW_ESCAPE_STATS_DATA *s = e->pPrivateDriverData;
      if (e->PrivateDriverDataSize < offsetof(MW_ESCAPE_STATS_DATA, Running) + sizeof(s->Running))
         return M_INVALID;
      InterlockedIncrement(&n_fence_polls);
      AcquireSRWLockShared(&q_lock);
      s->LastSubmittedFence = submitted;
      s->LastCompletedFence = completed;
      s->Queued = submitted - completed;
      s->Running = 0;
      ReleaseSRWLockShared(&q_lock);
      return 0;
   }
   case MW_ESCAPE_SYNC_BO: {
      MW_ESCAPE_SYNC_BO_DATA *d = e->pPrivateDriverData;
      const UINT head = (UINT)offsetof(MW_ESCAPE_SYNC_BO_DATA, Ops);
      if (!mock_sync_escape)
         return M_NOT_SUPPORTED;
      if (e->PrivateDriverDataSize < head || d->Count > MW_SYNC_BO_MAX ||
          e->PrivateDriverDataSize < head + d->Count * (UINT)sizeof(d->Ops[0]))
         return M_INVALID;
      for (uint32_t k = 0; k < d->Count; k++) {
         int known = 0;
         for (int i = 0; i < MAX_ALLOCS; i++)
            known |= allocs[i].h && allocs[i].h == d->Ops[k].hAllocation;
         if (!known)
            return M_INVALID;
         if (n_sync_ops < sizeof(sync_ops) / sizeof(sync_ops[0]))
            sync_ops[n_sync_ops] = d->Ops[k];
         n_sync_ops++;
      }
      if (d->Count)
         n_sync_escapes++;
      return 0;
   }
   default:
      /* MW_ESCAPE_WDDM refused: a WDDM 1.3 KMD, no residency calls. */
      return M_NOT_SUPPORTED;
   }
}

static NTSTATUS APIENTRY
m_create_device(void *p)
{
   ((D3DKMT_CREATEDEVICE *)p)->hDevice = DEVICE;
   return 0;
}

static NTSTATUS APIENTRY
m_destroy_device(void *p)
{
   (void)p;
   return 0;
}

static NTSTATUS APIENTRY
m_create_context(void *p)
{
   D3DKMT_CREATECONTEXT *c = p;
   c->hContext = CONTEXT;
   c->pCommandBuffer = bufs[cur].cmd;
   c->CommandBufferSize = sizeof(bufs[cur].cmd);
   c->pAllocationList = bufs[cur].list;
   c->AllocationListSize = list_n;
   c->pPatchLocationList = bufs[cur].patch;
   c->PatchLocationListSize = list_n;
   return 0;
}

static NTSTATUS APIENTRY
m_create_allocation(void *p)
{
   D3DKMT_CREATEALLOCATION *ca = p;
   for (UINT k = 0; k < ca->NumAllocations; k++) {
      D3DDDI_ALLOCATIONINFO *ai = &ca->pAllocationInfo[k];
      MW_ALLOCATION_INFO pi;
      int i;
      if (!ai->pPrivateDriverData || ai->PrivateDriverDataSize < sizeof(pi))
         return M_INVALID;
      memcpy(&pi, ai->pPrivateDriverData, sizeof(pi));
      for (i = 0; i < MAX_ALLOCS && allocs[i].h; i++)
         ;
      if (i == MAX_ALLOCS)
         return M_NO_MEMORY;
      allocs[i].cpu = VirtualAlloc(NULL, (SIZE_T)pi.Size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      if (!allocs[i].cpu)
         return M_NO_MEMORY;
      allocs[i].h = 0x1000 + i;
      allocs[i].size = pi.Size;
      allocs[i].flags = pi.Flags;
      last_alloc = allocs[i].h;
      allocs[i].va = next_va;
      next_va += (pi.Size + 0xffff) & ~0xffffull;
      ai->hAllocation = allocs[i].h;
   }
   return 0;
}

static void
free_alloc(D3DKMT_HANDLE h)
{
   for (int i = 0; i < MAX_ALLOCS; i++) {
      if (allocs[i].h && allocs[i].h == h) {
         VirtualFree(allocs[i].cpu, 0, MEM_RELEASE);
         memset(&allocs[i], 0, sizeof(allocs[i]));
      }
   }
}

static D3DKMT_HANDLE shared_alloc;

static NTSTATUS APIENTRY
m_destroy_allocation(void *p)
{
   D3DKMT_DESTROYALLOCATION *d = p;
   if (d->hResource) {
      /* Closing the opened resource: its allocation goes with it. */
      if (d->hResource != RESOURCE || !shared_opened)
         return M_INVALID;
      AcquireSRWLockShared(&q_lock);
      shared_closed_idle = completed == submitted;
      ReleaseSRWLockShared(&q_lock);
      free_alloc(shared_alloc);
      shared_opened = 0;
      return 0;
   }
   for (UINT k = 0; k < d->AllocationCount; k++) {
      for (int i = 0; i < MAX_ALLOCS; i++) {
         if (allocs[i].h && allocs[i].h == d->phAllocationList[k]) {
            VirtualFree(allocs[i].cpu, 0, MEM_RELEASE);
            memset(&allocs[i], 0, sizeof(allocs[i]));
         }
      }
   }
   return 0;
}

static NTSTATUS APIENTRY
m_lock(void *p)
{
   D3DKMT_LOCK *l = p;
   for (int i = 0; i < MAX_ALLOCS; i++) {
      if (allocs[i].h && allocs[i].h == l->hAllocation) {
         l->pData = allocs[i].cpu;
         return 0;
      }
   }
   return M_INVALID;
}

static NTSTATUS APIENTRY
m_unlock(void *p)
{
   (void)p;
   return 0;
}

static NTSTATUS APIENTRY
m_render(void *p)
{
   D3DKMT_RENDER *r = p;
   const int fail = mock_fail;
   if (r->hContext != CONTEXT || r->AllocationCount > list_n)
      return M_INVALID;
   mock_fail = 0;
   if (fail == 2)
      return M_NO_MEMORY;
   if (!fail && r->CommandLength == 0) {
      InterlockedIncrement(&n_empty);      /* dxgkrnl completes it, not the KMD */
   } else if (!fail) {
      InterlockedIncrement(&n_renders);
      last_cmd_n = r->CommandLength / sizeof(MW_COMMAND);
      memcpy(last_cmds, bufs[cur].cmd,
             (last_cmd_n < 8 ? last_cmd_n : 8) * sizeof(MW_COMMAND));
      for (UINT i = 0; i < last_cmd_n && i < 8; i++)
         if ((last_cmds[i].Type & ~MW_CMD_CYCLE_COUNT) != MW_CMD_JOB || !last_cmds[i].Jc ||
             ((last_cmds[i].Type & MW_CMD_CYCLE_COUNT) && !mock_timestamps))
            return M_INVALID;   /* a KMD from before the counter refuses it */
      last_list_n = r->AllocationCount;
      memcpy(last_list, bufs[cur].list, r->AllocationCount * sizeof(last_list[0]));
      AcquireSRWLockExclusive(&q_lock);
      submitted++;
      WakeAllConditionVariable(&q_cv);
      ReleaseSRWLockExclusive(&q_lock);
   }
   if (!mock_grow)
      list_n = LIST_FIRST;
   else if (r->Flags.ResizeAllocationList && r->Flags.ResizePatchLocationList &&
            r->NewAllocationListSize <= LIST_MAX)
      list_n = r->NewAllocationListSize;
   memset(&bufs[cur], 0, sizeof(bufs[cur]));      /* a later write here is lost */
   cur ^= 1;
   r->pNewCommandBuffer = bufs[cur].cmd;
   r->NewCommandBufferSize = sizeof(bufs[cur].cmd);
   r->pNewAllocationList = bufs[cur].list;
   r->NewAllocationListSize = list_n;
   r->pNewPatchLocationList = bufs[cur].patch;
   r->NewPatchLocationListSize = list_n;
   return fail ? M_NO_MEMORY : 0;
}

static NTSTATUS APIENTRY
m_wait_for_idle(void *p)
{
   (void)p;
   InterlockedIncrement(&n_wait_for_idle);
   AcquireSRWLockExclusive(&q_lock);
   while (completed != submitted)
      SleepConditionVariableSRW(&q_cv, &q_lock, INFINITE, 0);
   ReleaseSRWLockExclusive(&q_lock);
   return 0;
}

/* The scheduler sets the event when the context gets here: after every
 * Render made so far. It holds its own reference to the event. */
static NTSTATUS APIENTRY
m_signal2(void *p)
{
   D3DKMT_SIGNALSYNCHRONIZATIONOBJECT2 *s = p;
   HANDLE dup;
   if (s->hContext != CONTEXT || !s->Flags.EnqueueCpuEvent || !s->CpuEventHandle)
      return M_INVALID;
   if (!DuplicateHandle(GetCurrentProcess(), s->CpuEventHandle, GetCurrentProcess(), &dup, 0,
                        FALSE, DUPLICATE_SAME_ACCESS))
      return M_INVALID;
   InterlockedIncrement(&n_signals);
   AcquireSRWLockExclusive(&q_lock);
   if (completed == submitted) {
      SetEvent(dup);
      CloseHandle(dup);
   } else if (nevents < MAX_EVENTS) {
      events[nevents].seq = submitted;
      events[nevents].ev = dup;
      nevents++;
   } else {
      ReleaseSRWLockExclusive(&q_lock);
      CloseHandle(dup);
      return M_NO_MEMORY;
   }
   ReleaseSRWLockExclusive(&q_lock);
   return 0;
}

static NTSTATUS APIENTRY
m_query_resource_info(void *p)
{
   D3DKMT_QUERYRESOURCEINFO *q = p;
   if (q->hDevice != DEVICE || q->hGlobalShare != SHARE)
      return M_INVALID;
   q->PrivateRuntimeDataSize = 16;
   q->ResourcePrivateDriverDataSize = 0;
   q->TotalPrivateDriverDataSize = sizeof(MW_ALLOCATION_INFO);
   q->NumAllocations = 1;
   return 0;
}

static NTSTATUS APIENTRY
m_open_resource(void *p)
{
   D3DKMT_OPENRESOURCE *o = p;
   int i;
   if (o->hDevice != DEVICE || o->hGlobalShare != SHARE || o->NumAllocations != 1 ||
       !o->pOpenAllocationInfo || o->TotalPrivateDriverDataBufferSize < sizeof(MW_ALLOCATION_INFO) ||
       shared_opened)
      return M_INVALID;
   for (i = 0; i < MAX_ALLOCS && allocs[i].h; i++)
      ;
   if (i == MAX_ALLOCS)
      return M_NO_MEMORY;
   allocs[i].cpu = VirtualAlloc(NULL, SHARED_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
   if (!allocs[i].cpu)
      return M_NO_MEMORY;
   allocs[i].h = 0x1000 + i;
   allocs[i].size = SHARED_SIZE;
   allocs[i].va = next_va;
   next_va += SHARED_SIZE;
   shared_alloc = allocs[i].h;
   o->pOpenAllocationInfo[0].hAllocation = allocs[i].h;
   o->pOpenAllocationInfo[0].pPrivateDriverData = o->pTotalPrivateDriverDataBuffer;
   o->pOpenAllocationInfo[0].PrivateDriverDataSize = sizeof(MW_ALLOCATION_INFO);
   o->hResource = RESOURCE;
   shared_opened = 1;
   return 0;
}

static int with_events = 1;

KMT_FN
malikm_kmt_test_resolve(const char *name)
{
   static const struct {
      const char *name;
      KMT_FN fn;
   } fns[] = {
      {"EnumAdapters2", m_enum_adapters2},
      {"Escape", m_escape},
      {"CreateDevice", m_create_device},
      {"DestroyDevice", m_destroy_device},
      {"CreateContext", m_create_context},
      {"CreateAllocation", m_create_allocation},
      {"DestroyAllocation", m_destroy_allocation},
      {"Lock", m_lock},
      {"Unlock", m_unlock},
      {"Render", m_render},
      {"WaitForIdle", m_wait_for_idle},
      {"SignalSynchronizationObject2", m_signal2},
      {"QueryResourceInfo", m_query_resource_info},
      {"OpenResource", m_open_resource},
   };
   if (!with_events && !strcmp(name, "SignalSynchronizationObject2"))
      return NULL;
   for (size_t i = 0; i < sizeof(fns) / sizeof(fns[0]); i++)
      if (!strcmp(fns[i].name, name))
         return fns[i].fn;
   return NULL;
}

/* ---- the scenario ---- */

static int fd;
static int failures;

#define CHECK(cond, ...)                                                       \
   do {                                                                        \
      if (!(cond)) {                                                           \
         printf("FAIL %s:%d: ", __FILE__, __LINE__);                           \
         printf(__VA_ARGS__);                                                  \
         printf("\n");                                                         \
         failures++;                                                           \
      }                                                                        \
   } while (0)

static uint32_t
create_bo(void)
{
   struct drm_panfrost_create_bo c = {.size = 65536};
   if (drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &c)) {
      printf("FAIL create_bo: errno %d\n", errno);
      exit(1);
   }
   return c.handle;
}

static void
submit(uint32_t bo, uint32_t out_sync)
{
   struct drm_panfrost_submit s = {
      .jc = 0x1000,
      .bo_handles = (uintptr_t)&bo,
      .bo_handle_count = 1,
      .out_sync = out_sync,
      .requirements = PANFROST_JD_REQ_FS,
   };
   if (drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &s)) {
      printf("FAIL submit: errno %d\n", errno);
      exit(1);
   }
}

static void
submit_req(uint32_t bo, uint32_t out_sync, uint32_t req)
{
   struct drm_panfrost_submit s = {
      .jc = 0x1000,
      .bo_handles = (uintptr_t)&bo,
      .bo_handle_count = 1,
      .out_sync = out_sync,
      .requirements = req,
   };
   if (drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &s)) {
      printf("FAIL submit: errno %d\n", errno);
      exit(1);
   }
}

/* 1 ready, 0 busy. Timeout relative, in ns; the ioctl takes it absolute. */
static int
bo_ready(uint32_t bo, int64_t rel_ns, double *blocked_ms)
{
   struct drm_panfrost_wait_bo w = {.handle = bo, .timeout_ns = os_time_get_nano() + rel_ns};
   int64_t t0 = os_time_get_nano();
   int r = drmIoctl(fd, DRM_IOCTL_PANFROST_WAIT_BO, &w);
   if (blocked_ms)
      *blocked_ms += (os_time_get_nano() - t0) / 1e6;
   return r == 0;
}

static int
sync_wait(uint32_t s, int64_t rel_ns)
{
   return drmSyncobjWait(fd, &s, 1, os_time_get_nano() + rel_ns, 0, NULL);
}

struct waiter {
   uint32_t s;
   int r;
};

static DWORD WINAPI
waiter_thread(void *p)
{
   struct waiter *wt = p;
   wt->r = sync_wait(wt->s, 1000000000ll);
   return 0;
}

/* The Vulkan driver's syncobjs (malikm_syncobj_state(1)): a wait for one
 * comes back when the submission that signals it is done, and a short
 * timeout runs out while it runs, at its time rather than at the next tick
 * of the system timer. A thread that waits does not hold up another
 * thread's submission (a swap chain's present thread and the application
 * that renders the next frame). */
static void
syncobj_state_phase(uint32_t a)
{
   LONG wfi0 = n_wait_for_idle, polls0 = n_fence_polls;
   uint32_t s = 0;
   int64_t t0;
   double short_ms, long_ms;

   malikm_syncobj_state(1);
   CHECK(drmSyncobjCreate(fd, 0, &s) == 0 && s, "no syncobj with state");

   submit(a, s);
   t0 = os_time_get_nano();
   int r = sync_wait(s, 1000000ll);
   short_ms = (os_time_get_nano() - t0) / 1e6;
   CHECK(r == -ETIME || !with_events, "a 1 ms wait for a %d ms job returned %d", JOB_MS, r);
   t0 = os_time_get_nano();
   CHECK(sync_wait(s, 1000000000ll) == 0, "the syncobj did not signal within 1 s");
   long_ms = (os_time_get_nano() - t0) / 1e6;

   for (int i = 0; i < 10; i++)
      submit(a, s);
   CHECK(sync_wait(s, 5000000000ll) == 0, "the syncobj of the last of ten jobs did not signal");

   /* Another thread waits for a job; this one submits the next. */
   uint32_t s2 = 0;
   double submit_ms;
   struct waiter wt = {.s = s, .r = 1};
   CHECK(drmSyncobjCreate(fd, 0, &s2) == 0 && s2, "no second syncobj");
   submit(a, s);
   HANDLE th = CreateThread(NULL, 0, waiter_thread, &wt, 0, NULL);
   CHECK(th != NULL, "no waiter thread");
   Sleep(10);
   t0 = os_time_get_nano();
   submit(a, s2);
   submit_ms = (os_time_get_nano() - t0) / 1e6;
   if (th) {
      WaitForSingleObject(th, INFINITE);
      CloseHandle(th);
   }
   CHECK(wt.r == 0, "the other thread's wait returned %d", wt.r);
   CHECK(sync_wait(s2, 5000000000ll) == 0, "the second job's syncobj did not signal");
   drmSyncobjDestroy(fd, s2);

   printf("%s, syncobjs with state: %ld WaitForIdle, %ld fence polls; a 1 ms wait took"
          " %.1f ms, the wait for the job %.1f ms; a submission while another thread"
          " waited took %.1f ms\n",
          with_events ? "completion events" : "no events", n_wait_for_idle - wfi0,
          n_fence_polls - polls0, short_ms, long_ms, submit_ms);
   if (with_events) {
      CHECK(n_wait_for_idle == wfi0, "%ld WaitForIdle calls with events", n_wait_for_idle - wfi0);
      CHECK(n_fence_polls == polls0, "%ld fence polls with events", n_fence_polls - polls0);
      /* A system tick is 15.6 ms; a high-resolution timer ends the wait
       * near 1 ms. */
      CHECK(short_ms < 8.0, "a 1 ms wait took %.1f ms", short_ms);
      /* The wait holding the shim's lock made the submission wait for the
       * other thread's job, up to JOB_MS. */
      CHECK(submit_ms < JOB_MS / 5.0, "a submission waited %.1f ms for another thread's wait",
            submit_ms);
   } else {
      CHECK(n_wait_for_idle > wfi0, "no WaitForIdle without events");
   }
   malikm_syncobj_state(0);
}

/* A wait for a BO with no time limit, as a map that reads it back asks. */
static double
bo_wait_forever_ms(uint32_t bo)
{
   struct drm_panfrost_wait_bo w = {.handle = bo, .timeout_ns = INT64_MAX};
   int64_t t0 = os_time_get_nano();
   CHECK(drmIoctl(fd, DRM_IOCTL_PANFROST_WAIT_BO, &w) == 0, "a wait with no limit for a BO failed");
   return (os_time_get_nano() - t0) / 1e6;
}

/* The Direct3D and OpenGL drivers' fences, on syncobjs without a state of
 * their own: Panfrost snapshots its context's syncobj through a sync file
 * into a new syncobj (panfrost_fence_create). A wait on that fence comes
 * back when the job it was taken after is done, not when the jobs
 * submitted after it are too (a Direct3D event query); so does a wait with
 * no limit for a BO whose last job is followed by others. */
static void
fence_phase(uint32_t a, uint32_t b)
{
   const int after = 4;
   uint32_t ctx_sync = 0, fence = 0;
   int sfd = -1;
   double fence_ms, bo_ms;

   CHECK(drmSyncobjCreate(fd, DRM_SYNCOBJ_CREATE_SIGNALED, &ctx_sync) == 0 && ctx_sync,
         "no context syncobj");
   /* The context's syncobj is no fence: a wait on it is for the queue. */
   CHECK(sync_wait(ctx_sync, 5000000000ll) == 0, "the queue did not go idle");

   submit(a, ctx_sync);
   CHECK(drmSyncobjExportSyncFile(fd, ctx_sync, &sfd) == 0 && sfd >= 0, "no sync file");
   CHECK(drmSyncobjCreate(fd, 0, &fence) == 0 && fence, "no fence syncobj");
   CHECK(drmSyncobjImportSyncFile(fd, fence, sfd) == 0, "the sync file did not import");
   if (sfd >= 0)
      _close(sfd);
   for (int i = 0; i < after; i++)
      submit(b, ctx_sync);
   int64_t t0 = os_time_get_nano();
   CHECK(sync_wait(fence, 5000000000ll) == 0, "the fence did not signal");
   fence_ms = (os_time_get_nano() - t0) / 1e6;
   CHECK(sync_wait(ctx_sync, 5000000000ll) == 0, "the queue did not go idle");
   drmSyncobjDestroy(fd, fence);

   submit(a, 0);
   for (int i = 0; i < after; i++)
      submit(b, 0);
   bo_ms = bo_wait_forever_ms(a);
   CHECK(sync_wait(ctx_sync, 5000000000ll) == 0, "the queue did not go idle");
   drmSyncobjDestroy(fd, ctx_sync);

   printf("%s, fences without state: the fence of a job with %d after it signalled in %.1f ms;"
          " a wait with no limit for that job's BO took %.1f ms (%d ms a job)\n",
          with_events ? "completion events" : "no events", after, fence_ms, bo_ms, JOB_MS);
   if (with_events) {
      CHECK(fence_ms < 2.5 * JOB_MS, "the fence's wait took %.1f ms: it waited for the %d jobs"
            " after its own", fence_ms, after);
      CHECK(bo_ms < 2.5 * JOB_MS, "the BO's wait took %.1f ms: it waited for the %d jobs"
            " after its own", bo_ms, after);
   }
}

/* The GPU's timestamps, uAPI 1.3: the version each client is told, the
 * frequency, the timestamp now (and carried forward while the KMD cannot
 * read it), and the cycle counter on the chains that ask for it, merged or
 * not. Without them, none of it, and no chain carries the flag. */
static int
get_param(uint32_t param, uint64_t *value)
{
   struct drm_panfrost_get_param g = {.param = param};
   int r = drmIoctl(fd, DRM_IOCTL_PANFROST_GET_PARAM, &g);
   *value = g.value;
   return r;
}

static void
timestamp_phase(uint32_t a, uint32_t b)
{
#ifdef MALIKM_CLIENT_MINOR
   const int client = MALIKM_CLIENT_MINOR;
#else
   const int client = 1;
#endif
   const int want_minor = client >= 3 ? client : mock_timestamps ? 3 : 1;
   const uint32_t cyc = mock_timestamps ? MW_CMD_CYCLE_COUNT : 0;
   drmVersionPtr v;
   int minor = -1;
   uint64_t hz = 0, t1 = 0, t2 = 0, t3 = 0;
   uint32_t s = 0;

   if ((v = drmGetVersion(fd))) {
      minor = v->version_minor;
      drmFreeVersion(v);
   }
   CHECK(minor == want_minor, "a client built for 1.%d is told 1.%d, not 1.%d", client, minor,
         want_minor);

   int rf = get_param(DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP_FREQUENCY, &hz);
   LONG reads0 = n_ts_reads;
   int r1 = get_param(DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP, &t1);
   Sleep(30);
   int r2 = get_param(DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP, &t2);
   mock_gpu_up = 0;
   Sleep(30);
   int r3 = get_param(DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP, &t3);
   mock_gpu_up = 1;
   double ms12 = r1 || r2 ? 0 : (double)(t2 - t1) * 1000.0 / MOCK_TS_HZ;
   double ms23 = r2 || r3 ? 0 : (double)(t3 - t2) * 1000.0 / MOCK_TS_HZ;
   if (mock_timestamps) {
      CHECK(rf == 0 && hz == MOCK_TS_HZ, "the timestamp frequency: %d, %llu", rf,
            (unsigned long long)hz);
      CHECK(r1 == 0 && r2 == 0 && n_ts_reads - reads0 == 2,
            "the timestamp was not read through the KMD (%d, %d, %ld reads)", r1, r2,
            n_ts_reads - reads0);
      CHECK(ms12 > 20 && ms12 < 1000, "30 ms apart, the timestamps are %.1f ms apart", ms12);
      CHECK(r3 == 0 && ms23 > 20 && ms23 < 1000,
            "with the GPU down the timestamp was not carried forward: %d, %.1f ms", r3, ms23);
   } else {
      CHECK(rf != 0 && r1 != 0, "a KMD without the counter gave a timestamp frequency (%d) or a"
            " timestamp (%d)", rf, r1);
   }

   /* One chain that asks, alone. */
   drmSyncobjCreate(fd, 0, &s);
   submit_req(a, s, PANFROST_JD_REQ_FS | PANFROST_JD_REQ_CYCLE_COUNT);
   CHECK(last_cmd_n == 1 && last_cmds[0].Type == (MW_CMD_JOB | cyc),
         "a fragment chain that asks for the counter went as %u command(s), type 0x%x",
         last_cmd_n, last_cmds[0].Type);
   /* A batch whose vertex/tiler chain asks: kept, then merged with its
    * fragment chain, and still asking. Then the other way round. */
   LONG renders0 = n_renders;
   submit_req(b, 0, PANFROST_JD_REQ_CYCLE_COUNT);
   submit_req(a, s, PANFROST_JD_REQ_FS);
   CHECK(n_renders - renders0 == 1 && last_cmd_n == 2 &&
            last_cmds[0].Type == (MW_CMD_JOB | cyc) && last_cmds[0].Slot == 1 &&
            last_cmds[1].Type == MW_CMD_JOB && last_cmds[1].Slot == 0,
         "a merged batch whose vertex/tiler chain asks: %ld render(s), %u command(s), types 0x%x"
         " 0x%x", n_renders - renders0, last_cmd_n, last_cmds[0].Type, last_cmds[1].Type);
   renders0 = n_renders;
   submit_req(b, 0, 0);
   submit_req(a, s, PANFROST_JD_REQ_FS | PANFROST_JD_REQ_CYCLE_COUNT);
   CHECK(n_renders - renders0 == 1 && last_cmd_n == 2 && last_cmds[0].Type == MW_CMD_JOB &&
            last_cmds[1].Type == (MW_CMD_JOB | cyc),
         "a merged batch whose fragment chain asks: %ld render(s), %u command(s), types 0x%x"
         " 0x%x", n_renders - renders0, last_cmd_n, last_cmds[0].Type, last_cmds[1].Type);
   CHECK(sync_wait(s, 5000000000ll) == 0, "the counter's chains did not finish");
   drmSyncobjDestroy(fd, s);

   printf("%s, timestamps: client 1.%d told 1.%d; frequency %llu; 30 ms apart %.1f ms, carried"
          " forward %.1f ms; chains that ask sent with 0x%x\n",
          mock_timestamps ? "a KMD with the counter" : "a KMD without it", client, minor,
          (unsigned long long)hz, ms12, ms23, cyc);
}

/* The write flag the last Render gave an allocation; -1 if not listed. */
static int
listed_write(D3DKMT_HANDLE h)
{
   for (UINT i = 0; i < last_list_n; i++)
      if (last_list[i].hAllocation == h)
         return last_list[i].WriteOperation;
   return -1;
}

/* A D3D shared resource opened as a BO: its GPU address is its allocation's,
 * a job that names it lists it as written, other jobs list it as read, and
 * GEM_CLOSE closes the resource once the queue is idle. */
static void
import_phase(uint32_t a)
{
   uint32_t h = 0;
   uint64_t size = 0;

   CHECK(malikm_import_shared(fd, (void *)(uintptr_t)0x1234, &h, &size) == -1,
         "a handle that is no shared resource was opened");
   CHECK(malikm_import_shared(fd, (void *)(uintptr_t)SHARE, &h, &size) == 0 && h,
         "the shared resource was not opened: errno %d", errno);
   if (!h)
      return;
   CHECK(size == SHARED_SIZE, "the opened BO has %llu bytes, not %u", (unsigned long long)size,
         SHARED_SIZE);

   struct drm_panfrost_get_bo_offset off = {.handle = h};
   CHECK(drmIoctl(fd, DRM_IOCTL_PANFROST_GET_BO_OFFSET, &off) == 0, "no GPU address for the BO");
   uint64_t va = 0;
   for (int i = 0; i < MAX_ALLOCS; i++)
      if (allocs[i].h && allocs[i].h == shared_alloc)
         va = allocs[i].va;
   CHECK(off.offset == va && va, "the BO's GPU address 0x%llx is not its allocation's 0x%llx",
         (unsigned long long)off.offset, (unsigned long long)va);

   submit(h, 0);
   CHECK(listed_write(shared_alloc) == 1, "a job naming the opened BO listed it with write %d",
         listed_write(shared_alloc));
   submit(a, 0);
   CHECK(listed_write(shared_alloc) == 0, "a job not naming the opened BO listed it with write %d",
         listed_write(shared_alloc));

   struct drm_gem_close c = {.handle = h};
   CHECK(drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &c) == 0, "GEM_CLOSE of the opened BO failed");
   CHECK(!shared_opened, "GEM_CLOSE did not close the opened resource");
   CHECK(shared_closed_idle == 1, "the opened resource was closed while a job could still use it");
   printf("shared resource opened as a BO: %llu bytes at 0x%llx, listed as written when named"
          " and as read when not, closed %s\n",
          (unsigned long long)size, (unsigned long long)off.offset,
          shared_closed_idle == 1 ? "after the queue went idle" : "too early");
}

static uint32_t
alloc_flags(D3DKMT_HANDLE h)
{
   for (int i = 0; i < MAX_ALLOCS; i++)
      if (allocs[i].h && allocs[i].h == h)
         return allocs[i].flags;
   return 0;
}

static int
sync_bo(const struct drm_panfrost_bo_sync_op *ops, uint32_t n)
{
   struct drm_panfrost_sync_bo s = {.ops = (uint64_t)(uintptr_t)ops, .op_count = n};
   return drmIoctl(fd, DRM_IOCTL_PANFROST_SYNC_BO, &s) ? -errno : 0;
}

/* uAPI 1.6, as the Vulkan driver's kmod has the shim: 1.5 from a KMD
 * without MW_ESCAPE_SYNC_BO, and no cached BO then; 1.6 with it. A cached
 * BO is an MW_ALLOC_CACHED allocation, QUERY_BO_INFO gives its flags back,
 * SYNC_BO sends the ops on cached BOs to the KMD (64 to an escape) and
 * leaves out the others, checks every op before it sends one, and labels
 * are taken. */
static void
cached_phase(uint32_t plain)
{
#if defined(MALIKM_CLIENT_MINOR) && MALIKM_CLIENT_MINOR >= 6
   drmVersionPtr v;
   int old_minor = -1, minor = -1;
   const uint32_t cflags = PANFROST_BO_NOEXEC | PANFROST_BO_WB_MMAP;
   struct drm_panfrost_create_bo cb = {.size = 65536, .flags = cflags};

   mock_sync_escape = 0;
   if ((v = drmGetVersion(fd))) {
      old_minor = v->version_minor;
      drmFreeVersion(v);
   }
   CHECK(old_minor == 5, "without the KMD's sync escape the version is 1.%d, not 1.5", old_minor);
   CHECK(drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &cb) == -1 && errno == EINVAL,
         "a cached BO was made without the KMD's sync escape");

   mock_sync_escape = 1;
   if ((v = drmGetVersion(fd))) {
      minor = v->version_minor;
      drmFreeVersion(v);
   }
   CHECK(minor == 6, "with the KMD's sync escape the version is 1.%d, not 1.6", minor);

   memset(&cb, 0, sizeof(cb));
   cb.size = 65536;
   cb.flags = cflags | PANFROST_BO_HEAP;
   CHECK(drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &cb) == -1 && errno == EINVAL,
         "a cached tiler heap was made");
   memset(&cb, 0, sizeof(cb));
   cb.size = 65536;
   cb.flags = cflags;
   CHECK(drmIoctl(fd, DRM_IOCTL_PANFROST_CREATE_BO, &cb) == 0 && cb.handle,
         "no cached BO: errno %d", errno);
   if (!cb.handle)
      return;
   const uint32_t c = cb.handle;
   const D3DKMT_HANDLE ch = last_alloc;
   CHECK(alloc_flags(ch) & MW_ALLOC_CACHED, "the cached BO's allocation is not MW_ALLOC_CACHED");

   struct drm_panfrost_query_bo_info qi = {.handle = c};
   CHECK(drmIoctl(fd, DRM_IOCTL_PANFROST_QUERY_BO_INFO, &qi) == 0 && qi.create_flags == cflags &&
            qi.extra_flags == 0,
         "QUERY_BO_INFO of the cached BO: flags 0x%x, extra 0x%x", qi.create_flags,
         qi.extra_flags);
   qi = (struct drm_panfrost_query_bo_info){.handle = plain};
   CHECK(drmIoctl(fd, DRM_IOCTL_PANFROST_QUERY_BO_INFO, &qi) == 0 &&
            !(qi.create_flags & PANFROST_BO_WB_MMAP),
         "QUERY_BO_INFO of a plain BO: flags 0x%x", qi.create_flags);

   const uint32_t ops0 = n_sync_ops, esc0 = n_sync_escapes;
   struct drm_panfrost_bo_sync_op ops[70] = {
      {c, PANFROST_BO_SYNC_CPU_CACHE_FLUSH, 0, 4096},
      {plain, PANFROST_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE, 0, 4096},
      {c, PANFROST_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE, 8192, 100},
   };
   CHECK(sync_bo(ops, 3) == 0, "SYNC_BO of three ops failed");
   CHECK(n_sync_escapes == esc0 + 1 && n_sync_ops == ops0 + 2,
         "three ops, one on a plain BO, made %u escape(s) with %u op(s), not 1 with 2",
         n_sync_escapes - esc0, n_sync_ops - ops0);
   if (n_sync_ops == ops0 + 2) {
      const MW_SYNC_BO_OP *o = &sync_ops[ops0];
      CHECK(o[0].hAllocation == ch && o[0].Type == MW_SYNC_BO_CLEAN && o[0].Offset == 0 &&
               o[0].Size == 4096,
            "the first op reached the KMD as 0x%x type %u +%llu %llu bytes", o[0].hAllocation,
            o[0].Type, (unsigned long long)o[0].Offset, (unsigned long long)o[0].Size);
      CHECK(o[1].hAllocation == ch && o[1].Type == MW_SYNC_BO_CLEAN_INVAL &&
               o[1].Offset == 8192 && o[1].Size == 100,
            "the third op reached the KMD as 0x%x type %u +%llu %llu bytes", o[1].hAllocation,
            o[1].Type, (unsigned long long)o[1].Offset, (unsigned long long)o[1].Size);
   }

   struct drm_panfrost_bo_sync_op bad[2] = {
      {c, PANFROST_BO_SYNC_CPU_CACHE_FLUSH, 0, 64},
      {0x7777, PANFROST_BO_SYNC_CPU_CACHE_FLUSH, 0, 64},
   };
   const uint32_t esc1 = n_sync_escapes;
   CHECK(sync_bo(bad, 2) == -ENOENT, "SYNC_BO with an unknown handle did not fail with ENOENT");
   bad[1] = (struct drm_panfrost_bo_sync_op){c, PANFROST_BO_SYNC_CPU_CACHE_FLUSH, 65536 - 10, 100};
   CHECK(sync_bo(bad, 2) == -EINVAL, "SYNC_BO past the BO's end did not fail with EINVAL");
   CHECK(n_sync_escapes == esc1, "a refused SYNC_BO still sent %u escape(s)", n_sync_escapes - esc1);

   for (int i = 0; i < 70; i++)
      ops[i] = (struct drm_panfrost_bo_sync_op){c, PANFROST_BO_SYNC_CPU_CACHE_FLUSH, i * 64, 64};
   const uint32_t esc2 = n_sync_escapes;
   CHECK(sync_bo(ops, 70) == 0 && n_sync_escapes == esc2 + 2,
         "70 ops made %u escape(s), not 2", n_sync_escapes - esc2);

   struct drm_panfrost_set_label_bo l = {.handle = c,
                                         .label = (uint64_t)(uintptr_t)"a label longer than the"
                                                                       " shim keeps, cut to fit"};
   CHECK(drmIoctl(fd, DRM_IOCTL_PANFROST_SET_LABEL_BO, &l) == 0, "SET_LABEL_BO failed");
   l.label = 0;
   CHECK(drmIoctl(fd, DRM_IOCTL_PANFROST_SET_LABEL_BO, &l) == 0, "clearing a label failed");
   l.handle = 0x7777;
   CHECK(drmIoctl(fd, DRM_IOCTL_PANFROST_SET_LABEL_BO, &l) == -1 && errno == ENOENT,
         "a label on an unknown handle was taken");

   struct drm_gem_close gc = {.handle = c};
   CHECK(drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gc) == 0, "GEM_CLOSE of the cached BO failed");
   printf("uAPI 1.%d without the KMD's sync escape, 1.%d with it; a cached BO is an"
          " MW_ALLOC_CACHED allocation, %u sync escape(s) for %u op(s) on it\n",
          old_minor, minor, n_sync_escapes - esc0, n_sync_ops - ops0);
#else
   (void)plain;
   printf("uAPI 1.6 not checked: built without MALIKM_CLIENT_MINOR=6\n");
#endif
}

/* count buffers more than there are, their allocations in h. */
static void
more_bos(uint32_t *bo, D3DKMT_HANDLE *h, uint32_t from, uint32_t to)
{
   for (uint32_t i = from; i < to; i++) {
      bo[i] = create_bo();
      h[i] = last_alloc;
   }
}

static uint32_t
unlisted(const D3DKMT_HANDLE *h, uint32_t n)
{
   uint32_t missing = 0;
   for (uint32_t i = 0; i < n; i++)
      missing += listed_write(h[i]) < 0;
   return missing;
}

static int
try_submit(uint32_t bo)
{
   struct drm_panfrost_submit s = {
      .jc = 0x1000,
      .bo_handles = (uintptr_t)&bo,
      .bo_handle_count = 1,
      .requirements = PANFROST_JD_REQ_FS,
   };
   return drmIoctl(fd, DRM_IOCTL_PANFROST_SUBMIT, &s) ? errno : 0;
}

/* At WDDM 1.3 VidMm maps for a job what its list names, so every live buffer
 * must be in it, also past the 256 entries a context starts with: longer
 * lists are asked for with a render, half full, or with one without commands
 * when they would not hold the coming one. Where they are not given, the
 * buffers the job names come first and the question is not repeated. And the
 * next render uses what the last one handed back, a failed one too. */
static void
lists_phase(uint32_t a)
{
   enum { SOME = 130, MANY = 300, ALL = 1100 };
   static uint32_t bo[ALL];
   static D3DKMT_HANDLE h[ALL];
   uint32_t sent[4];
   LONG empty[4], empty0 = n_empty;

   more_bos(bo, h, 0, SOME);
   submit(bo[SOME - 1], 0);
   sent[0] = last_list_n;
   empty[0] = n_empty - empty0;
   CHECK(!unlisted(h, SOME) && empty[0] == 0 && list_n == 512,
         "%d buffers: %u not listed, %ld empty render(s), lists of %u", SOME, unlisted(h, SOME),
         empty[0], list_n);
   more_bos(bo, h, SOME, MANY);
   submit(bo[MANY - 1], 0);
   sent[1] = last_list_n;
   empty[1] = n_empty - empty0;
   CHECK(!unlisted(h, MANY) && empty[1] == 0 && list_n == 1024,
         "%d buffers: %u not listed, %ld empty render(s), lists of %u", MANY, unlisted(h, MANY),
         empty[1], list_n);
   more_bos(bo, h, MANY, ALL);
   submit(bo[ALL - 1], 0);
   sent[2] = last_list_n;
   empty[2] = n_empty - empty0;
   CHECK(!unlisted(h, ALL) && empty[2] == 1 && list_n == 4096,
         "%d buffers: %u not listed, %ld empty render(s), lists of %u", ALL, unlisted(h, ALL),
         empty[2], list_n);
   CHECK(last_list[0].hAllocation == h[ALL - 1], "the buffer the job names is not listed first");

   /* The first of these shrinks the lists again, and VidMm gives no longer
    * ones. */
   mock_grow = 0;
   for (int i = 0; i < 3; i++) {
      submit(bo[ALL - 1], 0);
      if (i == 0)
         continue;
      sent[3] = last_list_n;
      empty[3] = n_empty - empty0;
      CHECK(last_list_n == LIST_FIRST && last_list[0].hAllocation == h[ALL - 1] && empty[3] == 2,
            "no longer lists: %u listed, the named one %s, %ld empty render(s)", last_list_n,
            last_list[0].hAllocation == h[ALL - 1] ? "first" : "not first", empty[3]);
   }
   mock_grow = 1;

   for (uint32_t i = 0; i < ALL; i++) {
      struct drm_gem_close c = {.handle = bo[i]};
      CHECK(drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &c) == 0, "GEM_CLOSE failed");
   }

   /* Renders that fail. */
   int e1, e2, r1, r2;
   mock_fail = 1;
   e1 = try_submit(a);
   r1 = try_submit(a);
   mock_fail = 2;
   e2 = try_submit(a);
   r2 = try_submit(a);
   CHECK(e1 == EIO && e2 == EIO, "a failed render answered %d and %d", e1, e2);
   CHECK(!r1 && !r2, "the render after a failed one answered %d with other buffers, %d without",
         r1, r2);

   printf("lists: %u, %u and %u buffers listed of %d, %d and %d (and two), %ld empty render(s);"
          " %u where no longer lists are given; renders after a failed one: %d, %d\n",
          sent[0], sent[1], sent[2], SOME, MANY, ALL, empty[2], sent[3], r1, r2);
}

/* ---- the Direct3D runtime's devices ---- */

#define RT_DEVICES 200
#define RT_ADAPTER ((HANDLE)(uintptr_t)0xa0000)
#define RT_DEVICE(i) ((HANDLE)(uintptr_t)(0xd0000 + 16 * (i)))
#define RT_CONTEXT(i) ((HANDLE)(uintptr_t)(0xc0000 + 16 * (i)))

static enum { RT_MALI, RT_SOFTWARE, RT_NO_GPU, RT_NO_CONTEXT } rt_adapter;
static struct {
   uint8_t cmd[256];
   D3DDDI_ALLOCATIONLIST list[16];
   D3DDDI_PATCHLOCATIONLIST patch[16];
   uint32_t renders, wrong;
   D3DKMT_HANDLE listed;
} rt[RT_DEVICES];
static int rt_allocated = -1;        /* the device of the last pfnAllocateCb */

static int
rt_index(HANDLE dev)
{
   const uintptr_t i = ((uintptr_t)dev - 0xd0000) / 16;
   return i < RT_DEVICES && dev == RT_DEVICE(i) ? (int)i : -1;
}

static HRESULT APIENTRY
rt_escape(HANDLE adapter, const D3DDDICB_ESCAPE *e)
{
   D3DKMT_ESCAPE k = {0};
   if (adapter != RT_ADAPTER || rt_index(e->hDevice) < 0)
      return E_INVALIDARG;
   if (rt_adapter == RT_SOFTWARE)
      return E_NOTIMPL;                 /* d3d10umd's own D3DKMT stubs */
   k.pPrivateDriverData = e->pPrivateDriverData;
   k.PrivateDriverDataSize = e->PrivateDriverDataSize;
   if (m_escape(&k) < 0)
      return E_FAIL;
   if (rt_adapter == RT_NO_GPU && *(uint32_t *)e->pPrivateDriverData == MW_ESCAPE_GPU_INFO)
      ((MW_ESCAPE_GPU_INFO_DATA *)e->pPrivateDriverData)->Valid = 0;
   return S_OK;
}

static HRESULT APIENTRY
rt_create_context(HANDLE dev, D3DDDICB_CREATECONTEXT *c)
{
   const int i = rt_index(dev);
   if (i < 0 || rt_adapter == RT_NO_CONTEXT)
      return E_FAIL;
   memset(&rt[i], 0, sizeof(rt[i]));
   c->hContext = RT_CONTEXT(i);
   c->pCommandBuffer = rt[i].cmd;
   c->CommandBufferSize = sizeof(rt[i].cmd);
   c->pAllocationList = rt[i].list;
   c->AllocationListSize = ARRAYSIZE(rt[i].list);
   c->pPatchLocationList = rt[i].patch;
   c->PatchLocationListSize = ARRAYSIZE(rt[i].patch);
   return S_OK;
}

static HRESULT APIENTRY
rt_allocate(HANDLE dev, D3DDDICB_ALLOCATE *a)
{
   D3DKMT_CREATEALLOCATION ca = {0};
   rt_allocated = rt_index(dev);
   ca.NumAllocations = a->NumAllocations;
   ca.pAllocationInfo = a->pAllocationInfo;
   return rt_allocated < 0 || m_create_allocation(&ca) < 0 ? E_FAIL : S_OK;
}

static HRESULT APIENTRY
rt_deallocate(HANDLE dev, const D3DDDICB_DEALLOCATE *d)
{
   for (UINT k = 0; k < d->NumAllocations; k++)
      free_alloc(d->HandleList[k]);
   return rt_index(dev) < 0 ? E_FAIL : S_OK;
}

static HRESULT APIENTRY
rt_lock(HANDLE dev, D3DDDICB_LOCK *l)
{
   D3DKMT_LOCK k = {0};
   k.hAllocation = l->hAllocation;
   if (rt_index(dev) < 0 || m_lock(&k) < 0)
      return E_FAIL;
   l->pData = k.pData;
   return S_OK;
}

static HRESULT APIENTRY
rt_unlock(HANDLE dev, const D3DDDICB_UNLOCK *u)
{
   (void)u;
   return rt_index(dev) < 0 ? E_FAIL : S_OK;
}

static HRESULT APIENTRY
rt_render(HANDLE dev, D3DDDICB_RENDER *r)
{
   const int i = rt_index(dev);
   if (i < 0)
      return E_FAIL;
   rt[i].renders++;
   rt[i].wrong += r->hContext != RT_CONTEXT(i) || r->NumAllocations != 1 ||
                  ((MW_COMMAND *)rt[i].cmd)->Type != MW_CMD_JOB;
   rt[i].listed = rt[i].list[0].hAllocation;
   r->pNewCommandBuffer = rt[i].cmd;
   r->NewCommandBufferSize = sizeof(rt[i].cmd);
   r->pNewAllocationList = rt[i].list;
   r->NewAllocationListSize = ARRAYSIZE(rt[i].list);
   r->pNewPatchLocationList = rt[i].patch;
   r->NewPatchLocationListSize = ARRAYSIZE(rt[i].patch);
   return S_OK;
}

static HRESULT APIENTRY
rt_signal2(HANDLE dev, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECT2 *s)
{
   if (!with_events || rt_index(dev) < 0)
      return E_FAIL;
   SetEvent(s->CpuEventHandle);          /* its job is done at once */
   return S_OK;
}

static const D3DDDI_DEVICECALLBACKS rt_callbacks = {
   .pfnEscapeCb = rt_escape,
   .pfnCreateContextCb = rt_create_context,
   .pfnAllocateCb = rt_allocate,
   .pfnDeallocateCb = rt_deallocate,
   .pfnLockCb = rt_lock,
   .pfnUnlockCb = rt_unlock,
   .pfnRenderCb = rt_render,
   .pfnSignalSynchronizationObject2Cb = rt_signal2,
};

/* A device of the runtime as d3d10umd's CreateDevice makes it: bound, its
 * screen's file opened and used on this thread. The file, or -1. */
static int
rt_bind(int i, const D3DDDI_DEVICECALLBACKS *cb)
{
   uint64_t id;
   int f;

   if (malikm_bind_d3dddi(RT_ADAPTER, RT_DEVICE(i), cb, NULL))
      return -1;
   f = malikm_open();
   struct drm_panfrost_get_param g = {.param = DRM_PANFROST_PARAM_GPU_PROD_ID};
   if (f >= 0 && drmIoctl(f, DRM_IOCTL_PANFROST_GET_PARAM, &g)) {
      _close(f);
      f = -1;
   }
   id = g.value;
   malikm_bind_done();
   return f >= 0 && id == 0x9093 ? f : -1;
}

/* One buffer and one job on a device's file: 1 if both reached the KMD
 * through that device's callbacks. */
static int
rt_draw(int i, int f)
{
   struct drm_panfrost_create_bo c = {.size = 4096};
   const uint32_t renders = rt[i].renders;
   uint32_t h;

   rt_allocated = -1;
   if (drmIoctl(f, DRM_IOCTL_PANFROST_CREATE_BO, &c) || rt_allocated != i)
      return 0;
   h = last_alloc;
   struct drm_panfrost_submit s = {
      .jc = 0x1000,
      .bo_handles = (uintptr_t)&c.handle,
      .bo_handle_count = 1,
      .requirements = PANFROST_JD_REQ_FS,
   };
   if (drmIoctl(f, DRM_IOCTL_PANFROST_SUBMIT, &s))
      return 0;
   const int ok = rt[i].renders == renders + 1 && !rt[i].wrong && rt[i].listed == h;
   free_alloc(h);                        /* it goes with the runtime's device */
   return ok;
}

/* A device binds where maliwddm runs a GPU and gives a context, and nowhere
 * else: d3d10umd's CreateDevice then fails (0927). There is no most devices a
 * process may have, each has its own state, and one that was destroyed, or
 * that a new one with its handle replaces, leaves its place. */
static void
bind_phase(uint32_t a)
{
   static int f[RT_DEVICES];
   D3DDDI_DEVICECALLBACKS cb = rt_callbacks;
   int refused[4], bound = 0, drew = 0, again = 0;

   cb.pfnRenderCb = NULL;
   refused[0] = rt_bind(0, &cb);
   cb.pfnRenderCb = rt_render;
   rt_adapter = RT_SOFTWARE;
   refused[1] = rt_bind(0, &cb);
   rt_adapter = RT_NO_GPU;
   refused[2] = rt_bind(0, &cb);
   rt_adapter = RT_NO_CONTEXT;
   refused[3] = rt_bind(0, &cb);
   rt_adapter = RT_MALI;
   for (int i = 0; i < 4; i++)
      CHECK(refused[i] == -1, "case %d: a device was bound that has no Mali", i);
   CHECK(try_submit(a) == 0, "the process's own device draws no more after the refused ones");

   for (int i = 0; i < RT_DEVICES; i++)
      bound += (f[i] = rt_bind(i, &cb)) >= 0;
   for (int i = RT_DEVICES; i-- > 0;)
      drew += f[i] >= 0 && rt_draw(i, f[i]);
   CHECK(bound == RT_DEVICES && drew == RT_DEVICES, "%d of %d devices bound, %d drew", bound,
         RT_DEVICES, drew);
   for (int round = 0; round < 2; round++) {
      for (int i = 0; i < RT_DEVICES; i++) {
         if (!round)                     /* the second time its handle comes back */
            malikm_unbind_d3dddi(RT_DEVICE(i));
         if (f[i] >= 0)
            _close(f[i]);
         f[i] = rt_bind(i, &cb);
         again += f[i] >= 0 && rt_draw(i, f[i]);
      }
   }
   CHECK(again == 2 * RT_DEVICES, "%d of %d devices made again drew", again, 2 * RT_DEVICES);
   for (int i = 0; i < RT_DEVICES; i++) {
      malikm_unbind_d3dddi(RT_DEVICE(i));
      if (f[i] >= 0)
         _close(f[i]);
   }
   CHECK(try_submit(a) == 0, "the process's own device draws no more");
   printf("the runtime's devices: refused without a callback, on a software runtime, without a"
          " GPU, without a context; %d of %d bound at once, %d drew, %d of %d made again\n",
          bound, RT_DEVICES, drew, again, 2 * RT_DEVICES);
}

int
main(int argc, char **argv)
{
   const int frames = 40;
   double busy_ms = 0, first_ms = 0;

   with_events = !(argc > 1 && !strcmp(argv[1], "noevents"));
   mock_timestamps = with_events;
   CreateThread(NULL, 0, gpu_thread, NULL, 0, NULL);

   /* A device the runtime made first does not stand in for the process's
    * own, which has the D3DKMT functions to find. */
   const int first = rt_bind(0, &rt_callbacks);
   fd = malikm_open();
   if (fd < 0) {
      printf("FAIL malikm_open: %d (the mock adapter was not taken)\n", fd);
      return 1;
   }
   CHECK(first >= 0 && rt_draw(0, first), "the runtime's device does not draw beside the"
         " process's own");
   malikm_unbind_d3dddi(RT_DEVICE(0));
   if (first >= 0)
      _close(first);
   uint32_t a = create_bo(), b = create_bo(), s1 = 0, s2 = 0;
   drmSyncobjCreate(fd, 0, &s1);
   drmSyncobjCreate(fd, 0, &s2);

   int64_t t0 = os_time_get_nano();

   /* Answers: a busy BO is busy, an unused one is not, and a syncobj
    * wait comes back with its job done. */
   submit(a, s1);
   /* Without events a timeout of 0 waited for the whole queue, and so
    * answered "ready" a job's time later. */
   CHECK(!bo_ready(a, 0, NULL) || !with_events, "a BO its job is still using was reported ready");
   CHECK(bo_ready(b, 0, &first_ms), "a BO no job uses was reported busy");
   CHECK(sync_wait(s1, 1000000000ll) == 0, "the syncobj of a finished job did not signal");
   CHECK(bo_ready(a, 0, NULL), "a BO whose job is done was reported busy");

   /* A short timeout runs out while the job runs. */
   submit(a, s1);
   CHECK(sync_wait(s1, 1000000ll) != 0 || !with_events,
         "a 1 ms wait for a %d ms job did not time out", JOB_MS);
   CHECK(sync_wait(s1, 1000000000ll) == 0, "the syncobj did not signal within 1 s");

   /* The frames: a job on A, then "is B free" as the BO cache asks. */
   for (int i = 0; i < frames; i++) {
      submit(a, i == frames - 1 ? s2 : 0);
      CHECK(bo_ready(b, 0, &busy_ms), "frame %d: B, which no job uses, was reported busy", i);
   }
   CHECK(sync_wait(s2, 5000000000ll) == 0, "the last frame's syncobj did not signal");
   CHECK(bo_ready(a, 0, NULL), "A was busy after its last job was done");

   double total_ms = (os_time_get_nano() - t0) / 1e6;
   printf("%s: %ld renders, %ld WaitForIdle, %ld fence polls, %ld events enqueued;"
          " \"is it busy\" on an unused BO blocked %.1f ms over %d frames (first %.1f ms);"
          " %.0f ms in all, %d ms a job\n",
          with_events ? "completion events" : "no events", n_renders, n_wait_for_idle,
          n_fence_polls, n_signals, busy_ms, frames, first_ms, total_ms, JOB_MS);

   if (with_events) {
      CHECK(n_signals == n_renders, "%ld events for %ld renders", n_signals, n_renders);
      CHECK(n_wait_for_idle == 0, "%ld WaitForIdle calls with events", n_wait_for_idle);
      CHECK(n_fence_polls == 0, "%ld fence polls with events", n_fence_polls);
      CHECK(busy_ms < frames * JOB_MS / 10.0,
            "busy checks on an unused BO blocked %.1f ms, as long as the jobs", busy_ms);
   } else {
      /* What the events remove: each of those questions waited for the
       * whole queue. */
      CHECK(n_wait_for_idle >= frames, "only %ld WaitForIdle calls without events",
            n_wait_for_idle);
   }

   syncobj_state_phase(a);
   fence_phase(a, b);
   timestamp_phase(a, b);
   import_phase(a);
   cached_phase(b);
   lists_phase(a);
   bind_phase(a);

   if (failures)
      printf("%d check(s) failed\n", failures);
   return failures ? 1 : 0;
}
