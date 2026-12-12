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
 * driver has them. Last, a D3D shared resource opened as a BO
 * (malikm_import_shared), as the Vulkan driver's swap chain opens its D3D11
 * textures: its GPU address, how submissions list it, and its close.
 *
 *   test.exe            with completion events; the checks must hold
 *   test.exe noevents   the D3DKMT functions without the signal call, as
 *                       before: every answer waits for the whole queue
 *
 * It prints a line of counts per part: WaitForIdle calls, fence polls (the
 * KMD's STATS escape), and the time the "is it busy" questions and the
 * waits took.
 */
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <errno.h>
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

int malikm_open(void);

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
#define MAX_ALLOCS 64
#define MAX_EVENTS 256

static uint8_t cmdbuf[4096];
static D3DDDI_ALLOCATIONLIST alist[256];
static D3DDDI_PATCHLOCATIONLIST plist[256];

static struct {
   D3DKMT_HANDLE h;
   void *cpu;
   uint64_t va, size;
} allocs[MAX_ALLOCS];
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

/* The allocation list of the last Render. */
static D3DDDI_ALLOCATIONLIST last_list[256];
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
   c->pCommandBuffer = cmdbuf;
   c->CommandBufferSize = sizeof(cmdbuf);
   c->pAllocationList = alist;
   c->AllocationListSize = sizeof(alist) / sizeof(alist[0]);
   c->pPatchLocationList = plist;
   c->PatchLocationListSize = sizeof(plist) / sizeof(plist[0]);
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
   if (r->hContext != CONTEXT || r->CommandLength == 0)
      return M_INVALID;
   InterlockedIncrement(&n_renders);
   last_list_n = r->AllocationCount;
   memcpy(last_list, alist, r->AllocationCount * sizeof(alist[0]));
   AcquireSRWLockExclusive(&q_lock);
   submitted++;
   WakeAllConditionVariable(&q_cv);
   ReleaseSRWLockExclusive(&q_lock);
   r->pNewCommandBuffer = cmdbuf;
   r->NewCommandBufferSize = sizeof(cmdbuf);
   r->pNewAllocationList = alist;
   r->NewAllocationListSize = sizeof(alist) / sizeof(alist[0]);
   r->pNewPatchLocationList = plist;
   r->NewPatchLocationListSize = sizeof(plist) / sizeof(plist[0]);
   return 0;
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

int
main(int argc, char **argv)
{
   const int frames = 40;
   double busy_ms = 0, first_ms = 0;

   with_events = !(argc > 1 && !strcmp(argv[1], "noevents"));
   CreateThread(NULL, 0, gpu_thread, NULL, 0, NULL);

   fd = malikm_open();
   if (fd < 0) {
      printf("FAIL malikm_open: %d (the mock adapter was not taken)\n", fd);
      return 1;
   }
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
   import_phase(a);

   if (failures)
      printf("%d check(s) failed\n", failures);
   return failures ? 1 : 0;
}
