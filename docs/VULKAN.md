# Vulkan on the Mali-G52 under Windows: panvk on maliwddm

Study and plan, 2026-11-25; merged to `main` 2026-11-26 after a board run
(section 10). Sources are Mesa 26.2.0 (the tag the rest of the UMD is built
from), read in `src/panfrost/vulkan`, `src/vulkan/runtime` and
`src/vulkan/wsi`, the Vulkan-Loader's `docs/LoaderDriverInterface.md`, and
this repository.

## 1. The verdict

A minimal Vulkan driver is feasible and cheap, because almost everything it
needs below Mesa already exists: panvk talks to the kernel through the same
`pan_kmod` panfrost backend as the Gallium driver, and our shim
(`win32-compat/malikm_drm.c`) already turns that backend's DRM calls into
maliwddm calls through D3DKMT, the way the OpenGL ICD uses it. No new kernel
interface and no KMD change is needed for a first triangle.

What it will be, and what it will not:

- **Vulkan 1.0, non-conformant, behind an opt-in.** That is what Mesa's
  panvk offers the G52 (Bifrost v7) on Linux too: `get_api_version()`
  returns 1.4 only for `PAN_ARCH >= 10` and 1.0 otherwise
  (`panvk_vX_physical_device.c:767`), the conformance version is 0.0.0.0
  for everything but v10, and `panvk_physical_device_init` refuses v6, v7
  and v14 unless `PAN_I_WANT_A_BROKEN_VULKAN_DRIVER` is set
  (`panvk_physical_device.c:399`). Mesa's `docs/drivers/panfrost.rst` lists
  "G31, G52, G76, Bifrost (v7), Vulkan 1.0". Mesa's `docs/features.txt` has panvk
  under Vulkan 1.0 and only `panvk/v10+` under 1.1.
- **Enough for vulkaninfo, vkcube-class programs and simple compute.** A
  window first got its frames by the WSI's CPU path: a GPU copy into a
  host-visible buffer, then GDI, the same cost the OpenGL ICD pays. On
  maliwddm it now gets them through a D3D11 swap chain, one GPU copy and no
  CPU one (section 4).
- **Not enough for DXVK, VKD3D-Proton or modern Vulkan games** (section 7).
  Minecraft's Vulkan renderer and the like want 1.2 or newer.

What it took, once built (section 8): about 280 added lines of Mesa
patches, about 400 in the shim, a CI job, an INF entry and an 850-line test
tool; four CI rounds from the first build to green. The estimate before
starting was: Mesa patches of about 300 to 500 lines
(Windows enumeration, build-id, a few POSIX calls, the build files), about
250 lines in the shim (the libdrm calls panvk adds, and syncobjs that keep
their own state), a CI job, an INF change and a test tool. The unknown is
how many POSIX-isms the Windows compiler finds in panvk's 60-odd files; CI
lists them all in one run (`ninja -k 0`). The work is days, not weeks;
the board test is where the real risk is (section 9).

## 2. panvk on Bifrost v7 in Mesa 26.2

What v7 gets, read from `panvk_vX_physical_device.c` (features with
`PAN_ARCH >= 10` or `>= 9` are off on the G52):

| | v7 (G52) | v10 (G610) |
|---|---|---|
| API version | 1.0 | 1.4 |
| Conformance | none | 1.4.1.2 |
| Gate | `PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1` | none |
| Queue | one GPU queue (JM, `jm/panvk_vX_gpu_queue.c`) | two (CSF) |
| `geometryShader`, `tessellationShader` | no | no |
| transform feedback | no | no |
| `shaderFloat16`, `multiDrawIndirect`, `drawIndirectCount` | no | yes |
| `robustness2`, `nullDescriptor` | no | yes |
| descriptor indexing | no | from v9 |
| `samplerFilterMinmax`, `conditionalRendering` | no | yes |
| timeline semaphores | yes, emulated on binary syncobjs (`vk_sync_timeline`) | native |
| dynamic rendering, synchronization2 | yes (extensions) | yes |
| BC textures | if the GPU has them (`has_texture_compression_bc`) | same |

So the extensions that make up Vulkan 1.1 and 1.2 are mostly there as
extensions on v7, but the version stays 1.0 because some 1.1/1.2 core
features are missing (`has_vk1_1 = PAN_ARCH >= 10`). Programs that only check
`apiVersion` will refuse it; `MESA_VK_VERSION_OVERRIDE` can lie about it for
experiments, as on Linux.

The memory model panvk uses on v7: one VM per device with kernel-assigned
addresses (`PAN_KMOD_VM_FLAG_AUTO_VA` for `PAN_ARCH < 10`,
`panvk_vX_device.c:416`). That is exactly what maliwddm gives: a fixed GPU
VA per allocation, assigned at creation. No VM_BIND is needed.

## 3. How a Vulkan ICD is found for a WDDM adapter

From the loader's `LoaderDriverInterface.md`, "Driver Discovery on Windows":

- The loader enumerates DXGI adapters and, for each, reads values from the
  adapter's registry key (the one an INF writes with `HKR`):
  `VulkanDriverName` for 64-bit processes and `VulkanDriverNameWow` for
  32-bit ones on 64-bit Windows. `REG_SZ` or `REG_MULTI_SZ`.
- Each value is "a full absolute path to a JSON manifest file". In an INF:
  `HKR,,VulkanDriverName,%REG_MULTI_SZ%,%13%\malivk.json`; `%13%` is the
  driver store directory the package lands in, so the manifest and the DLL
  never have to be copied to System32.
- In the manifest, a relative `library_path` "is relative to the path of the
  JSON manifest file". `library_arch` ("32" or "64") lets a loader skip a
  driver of the wrong width without loading it.
- `vk_icdEnumerateAdapterPhysicalDevices(instance, LUID, ...)` (required
  from loader interface version 7, Windows only) is how the loader matches
  physical devices to adapters for ordering. Mesa's runtime implements it
  (`vk_instance.c:504`) by comparing `deviceLUID`, so panvk has to report the
  maliwddm adapter's LUID with `deviceLUIDValid`. The shim has the adapter
  handle; `D3DKMTEnumAdapters2` gives its LUID.

The document names no ARM64-specific value. An x64 program on ARM64 runs an
x64 loader, which reads `VulkanDriverName` too and would find an ARM64 DLL it
cannot load. The answer is the one the D3D UMD and the OpenGL ICD already use:
an ARM64X forwarder (`maliumd.dll`, `maligl.dll`), with an x64 build of
panvk behind it. That is not in the minimal path; the first package ships
ARM64 only, with `library_arch` "64" and a note that x64 and x86 programs see
no Vulkan device yet.

For CI and for trying a build by hand, `VK_DRIVER_FILES` (or
`VK_ICD_FILENAMES`) pointing at the manifest bypasses the registry. The test
tool in this branch goes further and loads the ICD itself through
`vk_icdGetInstanceProcAddr`, so it needs no `vulkan-1.dll` (GitHub's
windows-11-arm image has no Vulkan runtime).

## 4. WSI: getting a frame into a window

Mesa's Windows WSI (`wsi_common_win32.cpp`) has, with
`mesa-patches-panvk/vulkan/0006`, three swap chains:

- **DXGI with D3D12**: images are D3D12 resources of a DXGI composition
  swap chain. Only for a driver that supplies
  `win32.get_d3d12_command_queue`, which only dozen does. There is no
  D3D12 on this adapter.
- **D3D11** (`0006`, ours): for a driver with no D3D12 queue whose adapter
  has a D3D11 driver, which is maliwddm's own UMD. Section 4.1.
- **CPU ("sw")**: each image is rendered as usual, then the WSI records a
  copy into a host-visible linear buffer (`WSI_SWAPCHAIN_BUFFER_BLIT`,
  `wsi_configure_cpu_image`), waits for it, copies the rows into a DIB
  section and `StretchBlt`s them into the window's DC. One GPU copy, one
  CPU read of the frame from uncached memory, one GDI blit: about 6 frames
  a second on the boards (section 10). It is the fallback now.

panvk passes `sw_device = true` on Windows: the CPU swap chain must wait for
its copy's fence before the CPU reads the buffer (`wsi_common.c`, in
`wsi_common_queue_present`), and the WSI must not ask for
`vkGetMemoryFdKHR`. The D3D11 swap chain waits on its own thread instead
(`present_waits_itself`).

### 4.1 The D3D11 swap chain

What it uses is already there and already proven by other programs:
shared D3D11 textures of our UMD, which DWM and Edge open
(`mesa-patches/0034-d3d10umd-shared-resources-on-runtime-allocations.patch`
and `0035`), and DXGI composition swap chains on our UMD
([EDGE-PRESENT.md](EDGE-PRESENT.md)). The KMD needs no change.

- **Images.** For each swap chain image the WSI makes a D3D11 texture
  with `D3D11_RESOURCE_MISC_SHARED` on a D3D11 device of the Vulkan
  device's adapter (`EnumAdapterByLuid` with the LUID the shim gives).
  Our UMD makes shared textures linear. The texture's
  `GetSharedHandle` goes to panvk as a
  `VkImportMemoryWin32HandleInfoKHR` with
  `VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT_BIT` (`0005`). panvk
  does not advertise `VK_KHR_external_memory_win32`; only the WSI asks.
  The VkImage is linear with an explicit row pitch: the width in bytes
  rounded up to 64, the rule Gallium Panfrost uses for a linear texture it
  lays out itself (`pan_mod_linear_init_slice_layout`, the same in 26.2.8
  and in panvk's tree). panvk passes that alignment with the LUID
  (`wsi_device_options::d3d11_row_align`).
- **Import.** `pan_kmod_bo_import_d3d` calls the shim's
  `malikm_import_shared`, which opens the resource on its own D3DKMT
  device (`D3DKMTQueryResourceInfo`, `D3DKMTOpenResource`), takes the
  allocation's fixed GPU address from `MW_ESCAPE_ALLOC_INFO` and, at WDDM
  2.x, makes it resident there. The rest is a dma-buf import. Freeing the
  memory closes the resource once the GPU is idle. A submission that does
  not name the texture lists it as read, so the D3D11 device's copy and the
  next frame's rendering do not wait for each other. `tests/kmt-events`
  checks all of it on a mock KMD.
- **Present.** `vkQueuePresentKHR` queues the image for the swap chain's
  thread and returns. The thread waits for the image's fence, copies the
  texture into the back buffer of a DXGI composition swap chain
  (`CopyResource`, on the GPU), presents it with a sync interval of 1 for
  FIFO and 0 for MAILBOX and IMMEDIATE, and hands the image back to
  `vkAcquireNextImageKHR` when the copy is done
  (`IDXGIDevice2::EnqueueSetEvent`, or an event query if that fails). The
  swap chain is shown through a DirectComposition visual from its first
  frame on, so a new swap chain on the same window does not flash white.
  A window that changed size gets `VK_SUBOPTIMAL_KHR`.
- **Cost.** One GPU copy of the frame (at 2240x1400 about 12.5 MB read and
  12.5 MB written), then DWM's composition, as for any flip-model window.
  No CPU copy and no GDI. DWM's own frames reach the panel without a copy
  once the display side has its zero-copy scan-out (MT6789-DISPLAY.md on
  the `mt6789-display` branch).
- **Fallback.** On a device without a LUID (the emulated GPU in CI), with
  `MESA_VK_WSI_DEBUG=nod3d11`, or if anything of the above fails, swap
  chains are the CPU ones. Each swap chain says on stderr which one it got
  and, for the CPU one after a failed D3D11 attempt, why:
  `wsi-win32: 2240x1400 swap chain through a D3D11 device of the adapter`
  or `wsi-win32: the D3D11 swap chain failed (...); CPU swap chain`.
- **Device round.** `b-check.ps1` runs vkprobe in a small window, then
  maximized with the D3D11 swap chain and maximized with the CPU one
  (`MESA_VK_WSI_DEBUG=nod3d11`). The frame rates of the last two, and the
  `wsi-win32` line in `vkprobe-max.err`, are the measure.

The present thread and the application share the shim. A syncobj wait
(the present thread's fence wait, any `vkWaitForFences`) waits on the
submission's completion event without the shim's lock, so the
application's next submission goes ahead meanwhile, and a timeout ends at
its time on a high-resolution waitable timer, not at the next 15.6 ms tick
of the system timer. `tests/kmt-events` checks both.

### 4.2 No copy at all: what it would need

Two copies remain between the application's frame and the panel in a
window (ours, and DWM's composition), and one in a full-screen window.
Taking ours out means presenting the Vulkan image itself:

- **Windowed, through the composition swap chain API**
  (`IPresentationManager`): it presents an application's own textures, but
  only textures made with `D3D11_RESOURCE_MISC_SHARED_DISPLAYABLE`. Our UMD
  would have to report displayable support and make such textures, and the
  KMD accept them. Not tried.
- **Rendering into the DXGI swap chain's buffers**: a D3D11 flip-model
  swap chain gives out only its current back buffer, and its buffers are
  not shared resources the shim can open. Not possible as it is.
- **Full screen, direct and independent flip**: DWM flips an
  application's swap chain buffer to the screen instead of composing it,
  if the driver says it can. That removes DWM's composition, not our copy.
  The KMD side is done (`mt6789-display`,
  [MT6789-DISPLAY.md](MT6789-DISPLAY.md), "Direct and independent flip"):
  `maliwddm` reports `SupportDirectFlip` and `FlipIndependent` (setting
  `DirectFlip`) and takes a flip to any allocation. One that has the
  panel's shape and format and is not CPU-cached is read in place through
  a slot of the display IOMMU's lease, filled when it is mapped, if it is
  a primary or marked `MW_ALLOC_SCANOUT`. One of that format but another
  shape is copied, and any other is not shown at all (`SCAN_FLIP` 1 in
  the record). What the UMD has to do:
  - Give dwm.exe the D3D11.1 DDI. DWM asks through
    `pfnCheckDirectFlipSupport`, a function of the D3D11.1 device table
    (WDDM 1.3); on the D3D10.1 DDI it gets today
    ([D3D11-UMD.md](D3D11-UMD.md)) it never asks. Our
    `CheckDirectFlipSupport11` (mesa-patches/0078's `D3D11.cpp`) answers
    FALSE.
  - Create a flip model buffer, a shared resource of ours, with
    `MW_ALLOC_SCANOUT`, not `MW_ALLOC_CACHED`, and the real format and
    pitch in `MW_ALLOCATION_INFO`: linear, `align(width * 4, 64)` (8960 at
    2240). The shim writes `D3DDDIFMT_A8R8G8B8` and `width * 4` for every
    shared and primary allocation today; with the real format (A8B8G8R8 is
    32, A2B10G10R10 31, A16B16G16R16F 113) an RGBA buffer is refused by
    the KMD instead of shown with red and blue swapped.
  - In `CheckDirectFlipSupport` (`hResource1` the application's resource,
    `hResource2` DWM's), set `*pSupported` TRUE only if:
    - the application's resource is a shared one with `MW_ALLOC_SCANOUT`
      (or a primary), and DWM's a primary on the same `VidPnSourceId`;
    - both have the same width and height, the mode's (2240x1400 on the
      panel);
    - the format is `DXGI_FORMAT_B8G8R8A8_UNORM` or `B8G8R8X8_UNORM`, or
      their `_SRGB` forms: OVL reads linear 32-bit pixels in that byte
      order only;
    - one sample, not stereo, one array slice, one mip level;
    - linear, with DWM's primary's pitch;
    - not CPU-cached.

    `D3D11_1DDI_CHECK_DIRECT_FLIP_IMMEDIATE` may be accepted with the
    rest: the flip is a change of the layer's address, latched at the next
    blank. Allocations the UMD approves this way are never refused by the
    KMD; if the two disagree, the KMD's check wins.
- **AFBC instead of linear**: shared textures are linear, so the GPU
  writes and reads them uncompressed. An AFBC layout would need its
  modifier in the shared resource's description (`SharedResourceDesc`)
  and the other side to read it. OVL on the MT6789 decodes AFBC 1.2 with
  MTK's 32x8 superblocks (stock `AFBC_V1_2_MTK_1`); the KMD does not
  program that decoder yet ([MT6789-DISPLAY.md](MT6789-DISPLAY.md), "AFBC
  primaries").

None of these is needed for the first measure. Apart from direct flip's
KMD side, each touches the KMD, so they wait for the device round's
numbers.

## 5. Memory types

maliwddm has one aperture segment (1 GB, `MW_SEGMENT_SIZE`), every
allocation `CpuVisible`, `CacheCoherent` FALSE (`memory.c`). VidMm maps a
`Lock` write-combined unless the allocation is `MW_ALLOC_CACHED`, which
sets `Cached`; the shim keeps that lock for the BO's life
(`IOCTL_MALIKM_MAP`). Neither the RK3576's Mali nor the MT6789's is
IO-coherent.

panvk derives its memory types from the kmod properties
(`get_device_heaps`): `is_io_coherent` and `PAN_KMOD_BO_FLAG_WB_MMAP` need
panfrost uAPI 1.6. The shim answers the driver version for its client:
1.1 for the Direct3D UMD and the OpenGL ICD, and 1.6 for panvk's kmod,
which
`mesa-patches-panvk/vulkan/0008-pan-kmod-driver-interface-1.6-on-windows.patch`
builds it for (`MALIKM_CLIENT_MINOR=6`). On the WDDM path 1.6 needs a KMD that keeps
cached mappings coherent; the shim asks maliwddm for `MW_ESCAPE_SYNC_BO`
with no ops when the version is asked, and reports 1.5 if the KMD refuses
it. With 1.6 panvk exposes:

| Type | Flags | Backing |
|---|---|---|
| 0 | DEVICE_LOCAL | an allocation never mapped (imported buffers are meant to land here) |
| 1 | DEVICE_LOCAL, HOST_VISIBLE, HOST_COHERENT | an allocation, write-combined CPU mapping |
| 2 | DEVICE_LOCAL, HOST_VISIBLE, HOST_CACHED | an `MW_ALLOC_CACHED` allocation, cached CPU mapping |

With 1.5 (or `PANVK_DEBUG=no_wb_mmap`) type 2 is not there. The order is
panvk's: the first HOST_VISIBLE type needs no cache maintenance, so a
program that takes the first one it finds gets what it got before. One
heap, `DEVICE_LOCAL`. On Linux it is sized by `os_get_gpu_heap_size` from
system memory (12280 MiB on the CI runner); the Windows patch caps it at
1 GB, the size of maliwddm's one aperture segment, which DWM shares.

How type 2 stays coherent:

- `vkFlushMappedMemoryRanges` and `vkInvalidateMappedMemoryRanges` queue
  their ranges in the kmod, which sends them as `DRM_IOCTL_PANFROST_SYNC_BO`
  before the next submission, and at once for an invalidate. Mesa cleans
  caches from user mode on Linux, but `util_has_cache_ops()` is false in a
  clang-cl or MSVC build, so on Windows every range goes to the kernel
  driver.
- The shim checks every op (handle, type, range) before it sends any, as
  the Linux driver does, leaves out the ops on BOs that are not cached
  (nothing to do on a write-combined mapping) and sends the rest to
  maliwddm as `MW_ESCAPE_SYNC_BO` (`maliwddm_abi.h`), 64 ops to an escape.
- maliwddm cleans (`dc cvac`) or cleans and invalidates (`dc civac`) each
  range on the allocation's system mapping: the same mapping and the same
  instructions `MAP_APERTURE_SEGMENT` uses for a cached allocation when
  VidMm pages it in. The CPU's lines are by physical address, so cleaning
  through that mapping covers the program's view of the same pages. The
  allocation is pinned meanwhile, as a present pins what it copies, so
  neither a destroy from another thread of the program nor an unmap takes
  the pages away under it; both wait for the pin, and a long range stops
  at the next megabyte once they do. `MmuLock` is held only to read where
  the pages are.
- An allocation that is not mapped has no pages for the escape, but the
  program's mapping still reads them, so `UNMAP_APERTURE_SEGMENT` cleans
  and invalidates a cached allocation as VidMm evicts it: a read after an
  eviction does not find lines from before the GPU wrote.
- Exported memory and the tiler heap are never cached: panvk does not ask
  for `WB_MMAP` on memory that can be exported, and the shim refuses it on
  a shared allocation or a heap.

What it buys: a GPU result read on the CPU (a readback, a query copy, a
compute result) is read from cached memory, not a word at a time through
a write-combined mapping. `vkprobe` writes 4 MiB with a compute shader into
host-cached memory, reads it back after `vkInvalidateMappedMemoryRanges`,
checks it, and prints the CPU's read rate there and on the same data in
uncached memory. The device round judges both; CI, on the emulated kernel
driver, checks that the memory type exists and that its syncs reach the
kernel driver. The WSI's own CPU path keeps HOST_COHERENT memory: Mesa's
WSI asks for it.

The shim also takes the other calls of the later uAPI: `SET_LABEL_BO`
keeps the first 31 characters of the label in the shim's BO table, and
the report of a failed job names the BO and label its fault address fell
in; `QUERY_BO_INFO` gives a BO's creation flags, and "imported" for a D3D
shared resource opened as a BO.

Timestamps are on with a maliwddm that runs the GPU's cycle counter. The
kmod (1.3 and later) would take the GPU's timestamps as working and
advertise them; `vulkan/0008` makes it ask for
`DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP_FREQUENCY` instead and turn them on
only with a frequency, which the shim gives when maliwddm does (section
11). With an older maliwddm `timestampValidBits` is 0, as before.

Two limits panvk does not know about:

- **1 GB resident for the whole machine** (the segment's commit limit), and
  every BO of the device is listed in every submission (the shim's residency
  rule, `wsubmit`). A Vulkan program that allocates more than what is left
  next to DWM gets allocation failures, not paging.
- **256 allocations per submission** (`walloc_size`): the shim lists the
  BOs a job names first, then as many other live BOs as fit. panvk uses
  fewer, larger BOs than a D3D program (pools), so this matters less.

panvk's tiler heap on v7 is 128 MB grow-on-fault on Linux
(`panvk_vX_device.c:493`). maliwddm has no grow-on-fault, so the shim
creates it whole; the Windows patch makes it 32 MB, the size the D3D and GL
paths settled on (`0053`).

## 6. Synchronisation

On Linux panvk's JM queue uses DRM syncobjs: one `queue->sync` that every
submission signals, semaphores and fences as `vk_drm_syncobj`, VkEvent as a
syncobj, and the binary-to-binary transfer by export/import of a sync file
(`panvk_queue_transfer_sync`). Timeline semaphores are emulated on top
(`vk_sync_timeline`), because panfrost syncobjs have no timeline.

What the shim does today on the WDDM path (`wddm_drm`): syncobjs are
numbers with no state. Create returns a handle, signal and reset do nothing,
and a wait waits for the device's whole queue to go idle
(`D3DKMTWaitForIdle` in a process with no runtime device). That is right for
Gallium Panfrost, which only ever waits on fences it has submitted, and the
KMD runs one in-order queue, so GPU-side waits on earlier work always hold.

For Vulkan it is wrong in ways a program sees: `vkGetFenceStatus` and
`vkGetEventStatus` on something never submitted or reset say "signalled",
and a host-signalled event or a reset fence reads the same as a done one.
So the shim gets per-syncobj state, used only when the Vulkan driver asks
for it (`malikm_syncobj_state(1)`), so that the D3D UMD and the GL ICD keep
today's behaviour bit for bit:

- each syncobj is unsignalled, signalled, or pending on a submission number
  (the shim's `wseq`);
- `SUBMIT` with an `out_sync` makes it pending on that submission; signal
  and reset set the state; the sync-file export/import carries the
  submission number across (as it does today for Gallium);
- a wait is done when every handle (or any, without `WAIT_ALL`) is
  signalled or pending on a submission known complete. A submission is
  known complete after a `WaitForIdle`, or when the KMD's statistics escape
  says nothing is queued or running. A zero timeout never blocks; a nonzero
  one waits for idle, as today. An unsignalled syncobj with no submission
  behind it returns `ETIME` at once, and with `WAIT_FOR_SUBMIT` and a
  timeout it is polled until something submits it or the time runs out.

How a wait is made now: each submission on the D3DKMT path gets a CPU
event that the KMD sets when the submission is done
(`D3DKMTSignalSynchronizationObject2`), and a wait for a pending syncobj
waits on its submission's event rather than for the whole queue. The
event is waited on without the shim's lock: other threads of the process
(a swap chain's present thread, another queue's submitter) go on meanwhile.
A timeout runs on the clock Mesa's timeouts come from
(`os_time_get_nano`) and ends on a high-resolution waitable timer, so a
1 ms timeout lasts about 1 ms, not a 15.6 ms tick of the system timer.
Without events (the signal call failed), a wait still waits for idle.

At WDDM 2.0 the KMD could give each submission a monitored fence that a
process waits on with `D3DKMTWaitForSynchronizationObjectFromCpu`, which
would make waits per submission instead of per device. Not needed for the
minimal path, and it is the same work the D3D UMD's waits want
(WDDM2.md 5.3), so it should be done once for both.

## 7. DXVK and the rest

DXVK 2.x requires a Vulkan 1.3 device and, for any D3D11 feature level of
10_0 and up, `geometryShader` and transform feedback (stream output); 11_0
adds tessellation. panvk sets `geometryShader = false` and
`tessellationShader = false` on every architecture, has no
`EXT_transform_feedback`, and on v7 is a 1.0 device without `robustness2` or
`nullDescriptor`, which DXVK also requires. So DXVK will not create a device
on the G52, at any feature level, and nothing short of geometry and
tessellation shaders in panvk (Mali has no hardware stages for either; they
would be emulated in compute, as Asahi's Honeykrisp does, months of work)
changes that. VKD3D-Proton needs far more. Zink (OpenGL on Vulkan) would
work in principle but gives nothing over the GL ICD we already run on
Panfrost directly.

Said plainly: Vulkan on this GPU is for Vulkan programs that ask for little
(samples, simple engines, compute, `vulkaninfo`), not a way to D3D11 FL 11_0
or to D3D12 games.

## 8. What was built on `vulkan-panvk`

- the Vulkan patches, applied only by the Vulkan job in `mesa.yml` after the
  shared series (see section 10 for why not in `mesa-patches/`); since
  section 11 they are `mesa-patches-panvk/vulkan/`:
  - building panvk for Windows: the exports from `vulkan_api.def`,
    `vk_drm_syncobj.c` and the libdrm sync provider compiled into it, the
    POSIX calls the compiler found;
  - Windows enumeration: one physical device on the fd `malikm_open()`
    returns (maliwddm through D3DKMT; `MALIKM_FAKE` in CI), no
    `drmGetDevices2`, the adapter's LUID reported;
  - a build ID from the Mesa version where there is no ELF note;
  - a 32 MB tiler heap and a heap of at most 1 GB on Windows;
  - the device's libdrm sync provider (`vk_device_set_drm_fd` is an inline
    that finds no libdrm in files built without `HAVE_LIBDRM`);
  - `VK_KHR_surface`, `VK_KHR_win32_surface` and `VK_KHR_swapchain`, and the
    WSI's CPU swap chain as a "sw" device.
- `win32-compat/`: `drmGetCap`, `drmGetDevice2`, `drmFreeDevice`,
  `drmSyncobjQuery2`, `drmSyncobjTimelineSignal`, a minimal `drmDevice`,
  `sched.h`; per-syncobj state behind `malikm_syncobj_state()`; the
  adapter's LUID (`malikm_adapter_luid()`). Default behaviour unchanged.
- `mesa.yml`, job "Vulkan ICD, panvk (ARM64)": the ARM64 build (the GL ICD's
  configuration plus `-Dvulkan-drivers=panfrost`), the manifest, and the
  test tool against the emulated driver.
- `tools/windows/vkprobe.cpp`: loads the ICD directly, prints what
  `vulkaninfo` would (version, limits, memory types, queues, formats,
  extensions), then creates a device, a buffer, a fill and a copy, a render
  pass clearing an image, and with `--window` a Win32 surface and swap chain
  that presents a few cleared frames.
- `drivers/maliwddm/maliwddm.inf`: `VulkanDriverName` pointing at
  `%13%\malivk.json` next to `malivk_arm64.dll`. Only on this branch.

### What CI shows (emulated kernel driver, 2026-11-25)

`mesa.yml`, job "Vulkan ICD, panvk (ARM64)", run 45549976958 on `8a4c5fa`,
green. `malivk_arm64.dll` is an ARM64 DLL that imports only KERNEL32,
USER32, GDI32 and an api-ms-win-core set, and exports the three
`vk_icd*` entry points. vkprobe against it:

- No Mali and no emulation: the instance is created and reports 0 physical
  devices (exit 2), with the shim's "cannot open \\.\MaliG52, and no
  maliwddm adapter".
- With `MALIKM_FAKE=1`: one device, "Mali-G52 r1 MC3", apiVersion 1.0.354,
  driver "panvk, Mesa 26.2.0", conformance 0.0.0.0; 130 device extensions;
  `geometryShader` 0, `tessellationShader` 0, BC/ETC2/ASTC 0 (the emulated
  GPU reports none; the board's answer may differ); the first two memory
  types of section 5; one queue family (graphics, compute, transfer), no
  timestamps.
- Every fence and event answer right: a new fence is not ready and a wait
  of 0 or 20 ms times out, a signalled one is ready and not after a reset,
  an event reads reset, set, reset; a submitted fence signals.
- 61 job chains submitted through the shim for the fill, copy, clear and
  the presents. Their results are not judged: nothing executes them.
- The window: a Win32 surface (3 formats), a 640x480 swap chain of two
  B8G8R8A8 images, 8791 frames presented in 3 s through the CPU path.
  That rate means nothing for the board (no GPU work, no wait); it shows
  the acquire, submit, fence and blit loop does not stall or leak.

What CI cannot show: that the jobs panvk builds run correctly on the G52,
that the shim's waits on maliwddm (D3DKMTWaitForIdle, the statistics
escape) answer as the emulated ones do, and the speed of the readback.

## 9. Board test plan

JLCLab (LCKFB) TaishanPi 3M on HDMI, Windows 11 23H2. Use the `wddm-mali-g52-driver-arm64`
artifact of this branch's CI run (the `vulkan-panvk` PR lists it). It is the
normal maliwddm package plus `malivk_arm64.dll`, `malivk.json` and
`vkprobe.exe`.

1. Install the package the usual way (INSTALL.txt in the artifact), then
   reboot. Check the registry entry and the file it names:

   ```
   reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}" /s /v VulkanDriverName
   dir C:\Windows\System32\DriverStore\FileRepository\maliwddm.inf_arm64_*\malivk*
   ```

2. Run `vkprobe.exe` from the artifact folder. With no argument it loads
   `malivk_arm64.dll` from beside itself and sets
   `PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1` for itself. Expect "Mali-G52",
   apiVersion 1.0, two memory types and one queue family. The fill, copy
   and 256x256 clear must read back as written. This is the first GPU
   work through panvk. A wrong value or a TDR here is a kernel-interface
   problem, not a WSI one.
3. `vkprobe.exe --window 10`: a window cycling colours for ten seconds,
   then the frame rate.
4. Through the real loader. Windows does not ship `vulkan-1.dll`, so
   install the LunarG Vulkan SDK for ARM64 first
   (`vulkansdk-windows-ARM64-<version>.exe`, about 537 MB; LunarG has no
   runtime-only installer for ARM64). Then set
   the variable for every program and sign out and back in:

   ```
   setx /M PAN_I_WANT_A_BROKEN_VULKAN_DRIVER 1
   vkprobe.exe loader
   vulkaninfo --summary
   vkcube
   ```

   `vkprobe.exe loader` must find the same device as step 2. If it finds
   none, the loader did not take `VulkanDriverName`. In that case, set
   `VK_DRIVER_FILES` to the `malivk.json` path from step 1 and run it again
   to tell the registry apart from the ICD.
5. On failure, collect the vkprobe output, a run with `MALIKM_TRACE=1`,
   `C:\mali\` logs and System events 4101 (TDR).
6. Regression: the desktop, FurMark (OpenGL) and a D3D11 program behave as
   on `main`.

Back out: install a package from `main`, which has no `VulkanDriverName`,
and `reg delete "HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\Environment" /v PAN_I_WANT_A_BROKEN_VULKAN_DRIVER /f`.

## 10. Board results, 2026-11-26

Windows 11 23H2, package from CI run 45785802923 (maliwddm 8.45.21.568).

| Check | TaishanPi 3M | ROCK 4D (12 GB) |
|---|---|---|
| `vkprobe.exe`: device, sync, fill+copy, 256x256 clear | all correct | not run |
| `vkprobe.exe --window 10` | 63 frames in 10.09 s (6.2/s) | not run |
| LunarG SDK 1.4.363.1 loader, `vulkaninfo --summary` | not run (no disk space) | GPU0 panvk, apiVersion 1.0.354 |
| `vkcube --c 300` | not run | 300 frames in 50.1 s (about 6/s), exit 0 |
| TDR (event 4101), dwm crashes, D3D (`d3dprobe`) | none, D3D unaffected | none |

The loader finds the ICD through `VulkanDriverName` with no
`VK_DRIVER_FILES`. Programs still need `PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1`
(`setx /M`, then sign out and in). The frame rate is the WSI's CPU path
(section 4), not the GPU.

## 11. panvk for the Mali-G57: the 27.0 tree

26.2's panvk has no job-manager Valhall backend, so it turns down the
MT6789's Mali-G57 (v9). The Vulkan job therefore builds panvk from the
t70-pro-multi-os Mesa fork, at the commit `PANVK_MESA_COMMIT` in `mesa.yml`
(on its `feat/integration-3`): upstream's 27.0-devel line plus that fork's
panvk v9 job-manager work for the same GPU on Linux. The Direct3D UMD and
the OpenGL ICD stay on `MESA_TAG` (26.2.8): upstream removed the d3d10umd
frontend after 26.2, and on the 27.0 tree 35 of the patches in
`mesa-patches/` do not apply (MSVC portability, the shim hook, the GPU copy
paths and most of the d3d10umd series).

`mesa-patches-panvk/` holds what panvk needs of `mesa-patches/`, and the
Vulkan patches of section 8, under the same names, for that tree:

- as they were: 0006, 0010, 0011, 0016, 0025, 0055, 0096, 0909 and 0910;
  the `src/util` parts of 0038, 0050, 0062 and 0075 (the shim's log and
  counters); the `thrd_create` part of 0900;
- redone: 0003 (the tree packs texture operations with
  `bifrost_texture_operation_pack()` already, and `PAN_AS_U32` moved to
  `pan_nir.h`), 0004 (the texture flag structs changed; their enum
  bitfields are unsigned now too), 0007 (`PATH_MAX`, `mkdir()` and
  `S_ISDIR` are in `bifrost_nir.c`, and `poly/geometry.h` shares helpers
  taking `uint` with the host), 0008 and 0015 (meson), and `vulkan/0001` to
  `0003`: in this tree each kmod
  device carries a sync provider, so libpankmod builds Mesa's libdrm sync
  provider over the shim and panvk needs none of its own, and the display
  WSI's `xf86drmMode.h` is included only with `VK_USE_PLATFORM_DISPLAY_KHR`;
- left out: 0005 (the tree sends clang-cl to the GCC atomics already),
  0002 (d3d10umd only), and the Gallium, d3d10umd and wgl patches.

The fixes of
`mesa-patches/0902-pan-compiler-fix-missing-discard-after-atest-on-v9-first-gen.patch`
to 0908 are in the tree already; of those, panvk uses the two compiler
ones, 0902 and 0903, and the rest are Gallium's. Its panfrost UAPI header
is 26.2's. The shim reports 1.6 to this tree's kmod (section 5), so it
labels its BOs (1.4), maps host-cached memory cached and syncs it (1.6),
and asks `QUERY_BO_INFO` of what it imports. Whatever the version, it asks
which JM context priorities it may use; the shim does not know that
parameter, so it takes medium only. The GPU's timestamps, which the kmod
takes from 1.3 on, come with a maliwddm that runs the counter (below).

CI: the job "libpan SPIR-V for panvk's tree" makes that tree's libpan
kernels (v6 to v14) and libpoly (the geometry and tessellation kernels,
built for no architecture), and runs the Bifrost packing check on it; the
Valhall encoding jobs check both trees; the Vulkan job runs `vkprobe` on
the emulated kernel driver as the G52 and, with `MALIKM_FAKE_GPU=g57`, as
the G57.

### The G57 without `PAN_I_WANT_A_BROKEN_VULKAN_DRIVER`

Upstream panvk asks for the variable on v6, v7, v9, v11 and v14. On
Windows, `vulkan/0004` takes v9 out of that list: this ICD is built for the
one Valhall job-manager GPU of the MT6789, and the device round judges it
there, so programs see the G57 the way they see any installed GPU. The
Bifrost G52 (v7) and the other architectures keep the gate; Linux builds
are unchanged.

`vkprobe --as-app` leaves the variable as the caller set it, which is how a
program runs. CI runs it so on the emulated kernel driver: as the G57 it
must find the device and pass every check; as the G52 it must find no
device and exit 2. The device round's `b-check.ps1` runs `vkprobe
--as-app --window 5` on the tablet.

What CI can check of the API on the emulated GPU, which runs no job: the
device, its properties, features, formats and memory types (vkprobe
prints them, 174 extensions on the G57); object creation and destruction;
fences, semaphores and events whose waits end on the shim's completion
events. Work that has to run on the GPU (a fill, a copy, a clear read back)
is checked only on the tablet. Further steps that fit the emulated GPU:
vkprobe under the Khronos validation layer, if the runner can install the
ARM64 Vulkan SDK; dEQP-VK's `api.info.*`, `api.device_init.*`,
`api.object_management.*` and `api.version_check.*` groups, which need a
Windows ARM64 build of the Vulkan CTS (large, so a separate, cached job).

Not on the G57 yet: tessellation and geometry shaders. They come with the
fork's `integration-4` line, which is not published yet; until it is, the
PanVK pin stays on `integration-3`.

### Shader compiles on a 16 MiB stack

A program creates pipelines on whatever thread it likes, with the stack it
gave that thread: 1 MiB in most executables, less in some, and job-system
threads often less again. SPIR-V to NIR, the NIR passes and the Bifrost
and Valhall compilers recurse and keep large frames; the Gallium driver
overran dwm.exe's 512 KiB stacks, which
`mesa-patches/0900-mesa-shader-compiles-on-a-16MB-stack-on-windows.patch`
fixed by compiling on a thread with 16 MiB. `vulkan/0007` does the same
for panvk:
`vkCreateGraphicsPipelines`, `vkCreateComputePipelines` and
`vkCreatePipelineBinariesKHR` run the runtime's own entry points on such a
thread and wait for it, and so do the shaders panvk compiles while a
command buffer is recorded (blend and frame shaders, the transform
feedback geometry shader and the clip-distance fragment shader of the v9
job manager). A thread with 8 MiB of stack left keeps the work, so a
compile inside another makes no second thread. Linux builds are
unchanged.

`vkprobe` creates its compute pipeline on a thread with a 64 KiB stack, in
CI and on the tablet; there it also checks what the shader wrote.

### What the kernel driver gives panvk, and what it still needs

Given, on this branch: `MW_ESCAPE_SYNC_BO` (escape code 11,
`maliwddm_abi.h`), the kernel side of panvk's host-cached memory
(section 5). It is `MwEscapeSyncBo` in `memory.c` and one case in
`MwEscape` (`adapter.c`); it uses the allocation's MDL and
`MwDcClean`/`MwDcCleanInvalidate` as the paging path does, and the pins
presents take (`MwAllocPinHandle`, `MwAllocUnpin`). A maliwddm without it
refuses the code, and panvk then gets 1.5 and no cached type.

Given too, for the GPU's timestamps (`vkCmdWriteTimestamp`, timestamp
queries, `VK_KHR_calibrated_timestamps`, `VK_KHR_shader_clock`; the
kernel side is in [M5.2-PLAN.md](M5.2-PLAN.md), "The GPU's timestamps"),
and what the shim makes of it (`win32-compat/malikm_drm.c`):

- `DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP_FREQUENCY` (42): `CNTFRQ_EL0`, in
  `MW_ESCAPE_GPU_INFO` with its `Valid` bit. That bit is the one sign of a
  maliwddm that runs the counter (`wtimestamps`).
- `PANFROST_JD_REQ_CYCLE_COUNT` on a chain: `MW_CMD_CYCLE_COUNT` (0x100)
  ORed into its `MW_COMMAND`, a vertex/tiler chain kept to be merged with
  its fragment chain too, and only with bit 42: an older maliwddm refuses
  the render, so the flag is dropped there as before.
- `DRM_PANFROST_PARAM_SYSTEM_TIMESTAMP` (41): `MW_ESCAPE_GPU_TIMESTAMP`
  (12). While the GPU is not up maliwddm refuses the read; the timestamp
  is the system counter, so the shim answers with the last read carried
  forward by the performance counter's time since, and never goes back.
- The version: panvk's kmod is told 1.6 (or 1.5) as before. The Direct3D
  UMD and the OpenGL ICD, built for 1.1, are told 1.3 with bit 42, under a
  D3D runtime device too, so Gallium Panfrost turns on timestamp queries,
  `GL_TIMESTAMP` and the shader clock; 1.1 without it. Not 1.4: that
  would have Gallium label every BO, one more call into the shim each.

With the frequency given, `vulkan/0008` turns timestamps on by itself.

CI: `tests/kmt-events`, as both builds of the shim on the mock KMD, with
the counter and without; the emulated kernel driver gives a 13 MHz
timestamp (`MALIKM_FAKE_TIMESTAMPS=0` plays a maliwddm without it), and
`tests/d3d11-path`, `gltri --timers` and `vkprobe` check that each client
has timestamps there and that its timestamp jobs ask for the counter.

Wanted, not needed: an escape that hands maliwddm a BO's label, so that
its own fault report names the BO as the shim's does.

