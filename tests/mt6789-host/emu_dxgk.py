# SPDX-License-Identifier: GPL-2.0
"""dxgkrnl around the driver, for verify-start.py: the callbacks, a VidPN of one path, VidMm's
aperture and the scheduler's submissions, in the layouts, order and IRQLs of dispmprt.h and
d3dkmddi.h. What the driver may not do there raises Fault."""
import collections
import contextlib
import ctypes
import functools
import re
import struct

import emu_image
import emu_nt
import emu_t70
from emu_nt import APC, DEVICE, DEVICE_KEY, DISPATCH, MS, PAGE, PASSIVE, SERVICE, STATUS, Fault, Registry

PARAMS = SERVICE + r"\parameters"

LAYOUTS = """
DXGK_START_INFO
DXGKRNL_INTERFACE Size Version DeviceHandle DxgkCbGetDeviceInformation DxgkCbAcquirePostDisplayOwnership DxgkCbEvalAcpiMethod DxgkCbQueueDpc DxgkCbSynchronizeExecution DxgkCbNotifyInterrupt DxgkCbNotifyDpc DxgkCbIndicateChildStatus DxgkCbGetHandleData DxgkCbAcquireHandleData DxgkCbReleaseHandleData DxgkCbQueryVidPnInterface DxgkCbCompleteFStateTransition
DXGK_DEVICE_INFO MiniportDeviceContext PhysicalDeviceObject TranslatedResourceList SystemMemorySize HighestPhysicalAddress
DXGK_DISPLAY_INFORMATION Width Height Pitch ColorFormat PhysicAddress TargetId AcpiId
CM_RESOURCE_LIST Count List[0].PartialResourceList.Count List[0].PartialResourceList.PartialDescriptors
CM_PARTIAL_RESOURCE_DESCRIPTOR Type Flags u.Memory.Start u.Memory.Length u.Interrupt.Level u.Interrupt.Vector u.Interrupt.Affinity u.Connection.Class u.Connection.Type u.Connection.IdLowPart
DRIVER_INITIALIZATION_DATA Version DxgkDdiAddDevice DxgkDdiStartDevice DxgkDdiStopDevice DxgkDdiRemoveDevice DxgkDdiInterruptRoutine DxgkDdiDpcRoutine DxgkDdiSetPowerState DxgkDdiUnload DxgkDdiStopDeviceAndReleasePostDisplayOwnership DxgkDdiQueryChildRelations DxgkDdiQueryChildStatus DxgkDdiQueryDeviceDescriptor DxgkDdiQueryAdapterInfo DxgkDdiGetStandardAllocationDriverData DxgkDdiCreateAllocation DxgkDdiDestroyAllocation DxgkDdiOpenAllocation DxgkDdiCloseAllocation DxgkDdiBuildPagingBuffer DxgkDdiCreateDevice DxgkDdiDestroyDevice DxgkDdiCreateContext DxgkDdiDestroyContext DxgkDdiEscape DxgkDdiRender DxgkDdiPresent DxgkDdiPatch DxgkDdiSubmitCommand DxgkDdiPreemptCommand DxgkDdiQueryCurrentFence DxgkDdiResetEngine DxgkDdiResetFromTimeout DxgkDdiRestartFromTimeout DxgkDdiIsSupportedVidPn DxgkDdiEnumVidPnCofuncModality DxgkDdiCommitVidPn DxgkDdiSetVidPnSourceAddress DxgkDdiSetVidPnSourceVisibility DxgkDdiControlInterrupt DxgkDdiSetPowerComponentFState DxgkDdiQueryInterface DxgkDdiGetScanLine
ACPI_EVAL_OUTPUT_BUFFER Signature Length Count Argument
DXGKARGCB_NOTIFY_INTERRUPT_DATA InterruptType DmaCompleted.SubmissionFenceId DmaCompleted.NodeOrdinal DmaPreempted.PreemptionFenceId DmaPreempted.LastCompletedFenceId DmaPreempted.NodeOrdinal CrtcVsync.VidPnTargetId CrtcVsync.PhysicalAddress
DXGKARG_QUERYADAPTERINFO Type pInputData InputDataSize pOutputData OutputDataSize
DXGK_POWER_RUNTIME_COMPONENT StateCount States[0].NominalPower ComponentMapping.ComponentType ComponentMapping.EngineDesc.NodeIndex ComponentMapping.MonitorDesc.VidPnTargetID Flags.Value ComponentGuid ProviderCount
DXGK_DRIVERCAPS WDDMVersion GpuEngineTopology.NbAsymetricProcessingNodes MemoryManagementCaps.PagingNode FlipCaps
DXGK_PHYSICALADAPTERCAPS NumExecutionNodes PagingNodeIndex
DXGK_QUERYSEGMENTOUT4 NbSegment pSegmentDescriptor PagingBufferSize SegmentDescriptorStride
DXGK_SEGMENTDESCRIPTOR4 Flags BaseAddress Size
DXGK_CHILD_DESCRIPTOR ChildDeviceType ChildUid
DXGK_CHILD_STATUS Type ChildUid HotPlug.Connected
DXGK_DEVICE_DESCRIPTOR DescriptorLength DescriptorBuffer
D3DKMDT_SHAREDPRIMARYSURFACEDATA Width Height Format RefreshRate.Numerator RefreshRate.Denominator
DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA StandardAllocationType pCreateSharedPrimarySurfaceData pAllocationPrivateDriverData AllocationPrivateDriverDataSize
MW_ALLOCATION_INFO Version Flags Size Width Height Pitch Format
DXGK_ALLOCATIONINFO pPrivateDriverData PrivateDriverDataSize Size SupportedReadSegmentSet hAllocation Flags
DXGKARG_CREATEALLOCATION NumAllocations pAllocationInfo Flags
DXGKARG_DESTROYALLOCATION NumAllocations pAllocationList
DXGK_OPENALLOCATIONINFO hAllocation pPrivateDriverData PrivateDriverDataSize hDeviceSpecificAllocation
DXGKARG_OPENALLOCATION NumAllocations pOpenAllocation
DXGKARG_CLOSEALLOCATION NumAllocations pOpenHandleList
DXGKARGCB_GETHANDLEDATA hObject Type Flags
DXGKARG_CREATEDEVICE hDevice Flags
DXGKARG_CREATECONTEXT NodeOrdinal EngineAffinity Flags hContext ContextInfo.DmaBufferSize ContextInfo.DmaBufferPrivateDataSize ContextInfo.AllocationListSize ContextInfo.PatchLocationListSize
DXGKARG_BUILDPAGINGBUFFER pDmaBuffer DmaSize Operation MapApertureSegment.hAllocation MapApertureSegment.SegmentId MapApertureSegment.OffsetInPages MapApertureSegment.NumberOfPages MapApertureSegment.pMdl UnmapApertureSegment.hAllocation UnmapApertureSegment.SegmentId UnmapApertureSegment.OffsetInPages UnmapApertureSegment.NumberOfPages
DXGKARG_ESCAPE hDevice pPrivateDriverData PrivateDriverDataSize
MW_ESCAPE_ALLOC_INFO_DATA Code hAllocation GpuVa Size
MW_COMMAND Type Slot Jc
DXGK_ALLOCATIONLIST hDeviceSpecificAllocation PhysicalAddress
D3DDDI_PATCHLOCATIONLIST AllocationIndex
DXGKARG_RENDER pCommand CommandLength pDmaBuffer DmaSize pDmaBufferPrivateData DmaBufferPrivateDataSize pAllocationList AllocationListSize pPatchLocationListOut PatchLocationListOutSize MultipassOffset
DXGKARG_PATCH hContext pDmaBuffer DmaBufferSize pDmaBufferPrivateData DmaBufferPrivateDataSize pAllocationList AllocationListSize pPatchLocationList PatchLocationListSize PatchLocationListSubmissionLength SubmissionFenceId
DXGKARG_SUBMITCOMMAND hContext DmaBufferSize DmaBufferSubmissionEndOffset pDmaBufferPrivateData DmaBufferPrivateDataSize SubmissionFenceId Flags NodeOrdinal
DXGKARG_PRESENT pDmaBuffer DmaSize pDmaBufferPrivateData DmaBufferPrivateDataSize pAllocationList pPatchLocationListOut PatchLocationListOutSize MultipassOffset Color DstRect SrcRect SubRectCnt pDstSubRects Flags
DXGKARG_PREEMPTCOMMAND PreemptionFenceId NodeOrdinal
DXGKARG_QUERYCURRENTFENCE CurrentFence NodeOrdinal
DXGKARG_RESETENGINE NodeOrdinal LastAbortedFenceId
DXGKARG_COMMITVIDPN hFunctionalVidPn
DXGKARG_ISSUPPORTEDVIDPN hDesiredVidPn IsVidPnSupported
DXGKARG_ENUMVIDPNCOFUNCMODALITY hConstrainingVidPn EnumPivotType
DXGKARG_SETVIDPNSOURCEADDRESS PrimarySegment PrimaryAddress hAllocation Context Flags
DXGKARG_SETVIDPNSOURCEVISIBILITY Visible
DXGK_VIDPN_INTERFACE Version pfnGetTopology pfnAcquireSourceModeSet pfnReleaseSourceModeSet pfnCreateNewSourceModeSet pfnAssignSourceModeSet pfnAcquireTargetModeSet pfnReleaseTargetModeSet pfnCreateNewTargetModeSet pfnAssignTargetModeSet
DXGK_VIDPNTOPOLOGY_INTERFACE pfnAcquireFirstPathInfo pfnAcquireNextPathInfo pfnUpdatePathSupportInfo pfnReleasePathInfo
DXGK_VIDPNSOURCEMODESET_INTERFACE pfnAcquirePinnedModeInfo pfnReleaseModeInfo pfnCreateNewModeInfo pfnAddMode
DXGK_VIDPNTARGETMODESET_INTERFACE pfnAcquirePinnedModeInfo pfnReleaseModeInfo pfnCreateNewModeInfo pfnAddMode
D3DKMDT_VIDPN_SOURCE_MODE Type Format.Graphics.PrimSurfSize.cx Format.Graphics.PrimSurfSize.cy Format.Graphics.Stride
D3DKMDT_VIDPN_TARGET_MODE VideoSignalInfo.ActiveSize.cx VideoSignalInfo.ActiveSize.cy VideoSignalInfo.VSyncFreq.Numerator VideoSignalInfo.VSyncFreq.Denominator
QUERY_INTERFACE InterfaceType Size Version Interface DeviceUid
DXGK_BRIGHTNESS_INTERFACE_2 Size Version Context SetBrightness
DXGKARG_GETSCANLINE InVerticalBlank ScanLine
D3DKMDT_VIDPN_PRESENT_PATH VidPnTargetId ContentTransformation.Scaling ContentTransformation.ScalingSupport ContentTransformation.Rotation ContentTransformation.RotationSupport
"""
CONSTANTS = """
ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ACPI_METHOD_ARGUMENT_BUFFER ACPI_METHOD_ARGUMENT_INTEGER DISPLAY_ADAPTER_HW_ID
D3DDDIFMT_X8R8G8B8 D3DDDIFMT_A8R8G8B8 CmResourceTypeMemory CmResourceTypeInterrupt CmResourceTypeConnection
CM_RESOURCE_CONNECTION_CLASS_GPIO CM_RESOURCE_CONNECTION_TYPE_GPIO_IO IOCTL_GPIO_WRITE_PINS
DXGK_INTERRUPT_DMA_COMPLETED DXGK_INTERRUPT_DMA_PREEMPTED DXGK_INTERRUPT_CRTC_VSYNC DXGK_HANDLE_ALLOCATION
DXGKQAITYPE_NUMPOWERCOMPONENTS DXGKQAITYPE_POWERCOMPONENTINFO DXGK_POWER_COMPONENT_ENGINE DXGK_POWER_COMPONENT_MONITOR
DXGKQAITYPE_DRIVERCAPS DXGKQAITYPE_PHYSICALADAPTERCAPS DXGKQAITYPE_QUERYSEGMENT4 D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE
DXGK_OPERATION_MAP_APERTURE_SEGMENT DXGK_OPERATION_UNMAP_APERTURE_SEGMENT D3DKMDT_EPT_NOPIVOT
D3DKMDT_VPPS_UNPINNED D3DKMDT_VPPS_IDENTITY D3DKMDT_VPPR_UNPINNED D3DKMDT_VPPR_IDENTITY
PowerDeviceD0 PowerDeviceD3 PowerActionNone PowerActionSleep StatusConnection
MW_ABI_VERSION MW_CMD_JOB MW_ESCAPE_ALLOC_INFO MW_ALLOC_NOEXEC
DXGKDDI_INTERFACE_VERSION_WDDM1_3 DXGKDDI_INTERFACE_VERSION_WDDM2_0 DXGK_BRIGHTNESS_INTERFACE_VERSION_2
STATUS_GRAPHICS_MODE_NOT_PINNED STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER
MT_HAVE_DISPLAY_ALL MT_GUARD_STATUS MT_STEP_RESOURCES MT_STEP_START_DONE
MT_STEP_DVFS_START MT_STEP_OPP MT_STEP_SCAN_LOCK MK_STEP_FIRST_JOB
MT_DEVINFO_SEGMENT MT_TOP_SEGMENT MT_TOP_NO_DEVINFO MT_OPP_TOP
""".split()


def layouts(wdk, tmp, lines, constants=(), **where):
    """{type: size, "type.field": (offset, size), constant: value} of the build's own headers."""
    want = {name: f"(unsigned int)({name})" for name in constants}
    for kind, *fields in (line.split() for line in lines.split("\n") if line):
        want[kind] = f"sizeof({kind})"
        for f in fields:
            want[f"{kind}.{f}@"] = f"FIELD_OFFSET({kind}, {f})"
            want[f"{kind}.{f}#"] = f"sizeof((({kind} *)0)->{f})"
    got = emu_image.constants(wdk, tmp, want, **where)
    return {k.rstrip("@"): (v, got[k[:-1] + "#"]) if k.endswith("@") else v for k, v in got.items() if not k.endswith("#")}


# Writes GpuPowerDxe's record where GPU0's own region reads it.
RECORD_ASL = """DefinitionBlock ("", "SSDT", 2, "HOST", "GPUREC", 1)
{{
    Scope (\\_SB)
    {{
        OperationRegion (GRCR, SystemMemory, {:#x}, {:#x})
        Field (GRCR, DWordAcc, NoLock, Preserve) {{ GRCF, {} }}
        Method (GRCS, 1) {{ GRCF = Arg0 }}
    }}
}}
"""


class Env:
    """What every boot shares: the image, the layouts, the models and the compiled tables."""
    def __init__(self, wdk, mu, dsdt, tmp):
        self.pe, self.symbols = emu_image.load(wdk)
        self.hid, self.methods, regions = emu_image.namespace(dsdt, "GPU0")
        (at, size), = [r for r in regions.items() if r[0] & -PAGE == emu_t70.HANDOFF]
        (tmp / "gpurec.asl").write_text(RECORD_ASL.format(at, size, 8 * size))
        self.record = slice(at - emu_t70.HANDOFF, at - emu_t70.HANDOFF + size)
        # DevinfoAcpiDxe's SSDT, its fill taken by 220 words, each its own number, and their count.
        fill = iter(struct.pack("<221I", 220, *range(220)))
        (tmp / "devinfo.asl").write_text(re.sub(r"0xA5(?=[,\n])", lambda _: str(next(fill)), (mu / emu_t70.DEVINFO).read_text()))
        assert next(fill, None) is None
        self.tables = (dsdt, emu_image.aml(mu / emu_image.FIXTURES / "Tests/DisplayAcpiTest.asl", tmp), emu_image.aml(tmp / "gpurec.asl", tmp),
                       emu_image.aml(tmp / "devinfo.asl", tmp))
        common = emu_image.ROOT / "drivers/common"
        self.headers = {"spm": mu / emu_t70.SPM_HEADER, "gpio": mu / emu_t70.GPIO_HEADER, "vcu": common / "MtkMmIommuInterface.h"}
        self.K = layouts(wdk, tmp, emu_nt.LAYOUTS + LAYOUTS, CONSTANTS, headers=("maliwddm.h", "gpio.h"))
        for provider, header in ((emu_t70.Spm0, "spm"), (emu_t70.Vcu0, "vcu")):
            self.K.update(layouts(wdk, tmp, f"{provider.KIND} Header.Size Header.Version Header.Context Header.InterfaceReference "
                                  f"Header.InterfaceDereference {' '.join(provider.METHODS[2:])}\n",
                                  headers=("wdm.h", self.headers[header].name), include=(self.headers[header].parent,)))
        self.K.update(layouts(wdk, tmp, "MTK_MFG_POWER_INTERFACE_V2 MfgPllHop",
                              headers=("wdm.h", self.headers["spm"].name), include=(self.headers["spm"].parent,)))
        self.power, self.gpu = emu_t70.models(emu_image.ROOT, tmp, mu)
        self.guids = emu_t70.guids(emu_image.header(wdk, "dispmprt.h"))
        self.levels = emu_nt.levels(emu_image.header(wdk, "wdm.h").read_text(errors="replace"))
        self.levels.update(DxgkCbGetHandleData=PASSIVE, DxgkCbAcquireHandleData=APC, DxgkCbReleaseHandleData=APC,
                           DxgkCbQueryVidPnInterface=APC)           # d3dkmddi.h

    @functools.lru_cache(None)
    def acpi(self, size, page, clocks=emu_t70.PWM_ON, devinfo=True):
        """GPU0's methods and what they return: LK's frame of this size, the firmware's handoff page, the PWM clock's
        registers as given, and LK's eFuse words or none."""
        width, height = size
        answers = emu_image.evaluate(["DINI", f"DSET 6 {width}", f"DSET 7 {height}", f"DSET 8 {width * 4}",
                                      f"GRCS ({page[self.record].hex(' ')})", "DBLK {:#x} {:#x} {:#x}".format(*clocks[:3]),
                                      "DBLP {:#x} {:#x} {:#x}".format(*clocks[3:]), *("GPU0." + m for m in self.methods)],
                                     *self.tables[:4 if devinfo else 3])
        return dict(zip(self.methods, answers[7:]))


class VidPn:
    """A VidPN of one path, source 0 to target 0. Every mode set, mode and path that a driver
    acquires or creates it also releases, adds or assigns: settled()."""
    HANDLE, TOPOLOGY = 0xFFFFC00000006000, 0xFFFFC00000006100

    def __init__(self, nt):
        self.nt, self.K, self.held, self.sets, self.next = nt, nt.K, collections.Counter(), {}, 0xFFFFC00000007000
        self.path = nt.new("D3DKMDT_VIDPN_PRESENT_PATH", ContentTransformation__Scaling=self.K["D3DKMDT_VPPS_UNPINNED"],
                           ContentTransformation__Rotation=self.K["D3DKMDT_VPPR_UNPINNED"])
        self.topology = self.table("DXGK_VIDPNTOPOLOGY_INTERFACE", AcquireFirstPathInfo=self.first, AcquireNextPathInfo=self.following,
                                   UpdatePathSupportInfo=self.support, ReleasePathInfo=self.release_path)
        kinds, self.modes = ("Source", "Target"), {}
        for kind in kinds:
            self.modes[kind] = self.table(f"DXGK_VIDPN{kind.upper()}MODESET_INTERFACE", AcquirePinnedModeInfo=self.pinned,
                                          ReleaseModeInfo=self.release_mode, CreateNewModeInfo=functools.partial(self.new_mode, kind),
                                          AddMode=self.add)
        self.current = {kind: self.new_set(kind) for kind in kinds}
        calls = dict(GetTopology=self.get_topology)
        for kind in kinds:
            calls.update({f"Acquire{kind}ModeSet": functools.partial(self.acquire, kind), f"Release{kind}ModeSet": self.release,
                          f"CreateNew{kind}ModeSet": functools.partial(self.create, kind),
                          f"Assign{kind}ModeSet": functools.partial(self.assign, kind)})
        self.interface = self.table("DXGK_VIDPN_INTERFACE", **calls)
        nt.put(self.interface, "DXGK_VIDPN_INTERFACE", Version=1)

    def table(self, kind, **calls):
        return self.nt.new(kind, **{"pfn" + name: self.nt.trap(name, fn) for name, fn in calls.items()})

    def new_set(self, kind):
        self.next += 0x10
        self.sets[self.next] = dict(kind=kind, modes=[], pinned=0)
        return self.next

    def give(self, what, out, value):
        self.held[what] += 1
        self.nt.w64(out, value)

    def take(self, what):
        if not self.held[what]:
            raise Fault(f"a VidPN's {what} given back that was not taken; {self.nt.trace()}")
        self.held[what] -= 1

    def get_topology(self, h, topology, interface):
        self.nt.w64(topology, self.TOPOLOGY)
        self.nt.w64(interface, self.topology)

    def first(self, h, out):
        self.give("path", out, self.path)

    def following(self, h, path, out):
        self.nt.w64(out, 0)
        return self.K["STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET"]

    def release_path(self, h, path):
        self.take("path")

    def support(self, h, path):
        for field in ("ScalingSupport", "RotationSupport"):
            self.nt.put(self.path, "D3DKMDT_VIDPN_PRESENT_PATH", **{"ContentTransformation__" + field: self.nt.get(
                path, "D3DKMDT_VIDPN_PRESENT_PATH.ContentTransformation." + field)})

    def acquire(self, kind, h, ident, out, interface):
        if ident & 0xFFFFFFFF:
            return self.K["STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE"]
        self.give("set", out, self.current[kind])
        self.nt.w64(interface, self.modes[kind])

    def release(self, h, handle):
        self.take("set")

    def create(self, kind, h, ident, out, interface):
        self.give("set", out, self.new_set(kind))
        self.nt.w64(interface, self.modes[kind])

    def assign(self, kind, h, ident, handle):
        self.take("set")
        self.current[kind] = handle

    def new_mode(self, kind, h, out):
        self.give("mode", out, self.nt.new(f"D3DKMDT_VIDPN_{kind.upper()}_MODE"))

    def add(self, h, mode):
        self.take("mode")
        self.sets[h]["modes"].append(mode)

    def pinned(self, h, out):
        mode = self.sets[h]["pinned"]
        if not mode:
            self.nt.w64(out, 0)
            return self.K["STATUS_GRAPHICS_MODE_NOT_PINNED"]
        self.give("mode", out, mode)

    def release_mode(self, h, mode):
        self.take("mode")

    def offered(self, kind, *fields):
        """The modes the driver put into its set, as tuples of the named fields."""
        return [tuple(self.nt.get(m, f"D3DKMDT_VIDPN_{kind.upper()}_MODE.{f}") for f in fields)
                for m in self.sets[self.current[kind]]["modes"]]

    def pin(self, source):
        """dxgkrnl's choice: a source mode, the one target mode, no scaling and no rotation."""
        for kind, index in (("Source", source), ("Target", 0)):
            s = self.sets[self.current[kind]]
            s["pinned"] = s["modes"][index]
        self.nt.put(self.path, "D3DKMDT_VIDPN_PRESENT_PATH", ContentTransformation__Scaling=self.K["D3DKMDT_VPPS_IDENTITY"],
                    ContentTransformation__Rotation=self.K["D3DKMDT_VPPR_IDENTITY"])

    def settled(self):
        return not any(self.held.values())


class Allocation:
    """VidMm's side of an allocation: `driver` and `device` are the KMD's handles, `pages` the
    scattered physical pages, `offset` its place in the aperture, in pages."""
    def __init__(self, handle, driver, size, offset):
        self.handle, self.driver, self.size, self.offset = handle, driver, size, offset
        self.device, self.pages, self.mdl, self.va = 0, [], 0, 0


class Boot:
    """One boot of Windows; `last` is the process's latest."""
    HANDLE, last = 0xFFFFC00000005000, None

    def __init__(self, env, registry=None, seed=0, found=None, size=(2240, 1400), devinfo=True, **soc):
        self.env, self.K, Boot.last = env, env.K, self
        self.registry = registry or Registry({PARAMS: {}})
        self.nt = nt = emu_nt.Nt(env.pe, env.symbols, env.K, env.levels, self.registry, seed)
        self.methods = functools.partial(env.acpi, size, emu_t70.firmware(env.power, found), devinfo=devinfo)
        tables = self.methods()
        assert tables["_STA"] == 0x0F, "Windows does not enumerate GPU0"
        ready, _, pa, region, width, height, pitch, *_ = struct.unpack("<IIQQIIIIQ", tables["DFBI"])
        assert ready == 1
        self.frame = pa, region, width, height, pitch
        self.soc = emu_t70.T70(nt, env.power, env.gpu, tables["_CRS"], self.frame, env.headers, **soc)
        nt.pdo = nt.device("GPU0", None)
        self.owned, self.acpi_calls, self.refuse_post = [], [], 0
        self.vsyncs, self.done, self.preempted, self.children, self.fstates = [], [], [], [], []
        # Of each node: the last fence submitted, those not yet notified, and the last completed as the driver has it; the
        # last preemption request, and those not yet answered.
        self.fences, self.submitted, self.last = collections.Counter(), collections.defaultdict(list), collections.Counter()
        self.requests, self.asked = collections.Counter(), collections.defaultdict(list)
        self.handles, self.offset, self.device, self.child = {}, 0, 0, 0
        self.told, self.lent, self.vidpn, self.resetting = 0, 0, None, False
        nt.override("DxgkInitialize", self.DxgkInitialize)
        self.table = {}

    # ---- the callbacks ----

    def DxgkInitialize(self, driver, path, data):
        self.version = self.nt.get(data, "DRIVER_INITIALIZATION_DATA.Version")
        for field in self.K:
            if field.startswith("DRIVER_INITIALIZATION_DATA.DxgkDdi"):
                self.table[field.partition(".")[2][7:]] = self.nt.get(data, field)

    def called(self, handle, irql=None, top=None):
        if handle != self.HANDLE:
            raise Fault("not dxgkrnl's device handle; " + self.nt.trace())
        if irql is not None and self.nt.irql != irql or top is not None and self.nt.irql > top:
            raise Fault(f"a dxgkrnl callback at IRQL {self.nt.irql}; {self.nt.trace()}")

    def DxgkCbGetDeviceInformation(self, handle, info):
        self.called(handle, 0)
        self.nt.put(info, "DXGK_DEVICE_INFO", MiniportDeviceContext=self.context, PhysicalDeviceObject=self.nt.pdo,
                    TranslatedResourceList=self.resources, SystemMemorySize=8 << 30, HighestPhysicalAddress=(9 << 30) - 1)

    def DxgkCbAcquirePostDisplayOwnership(self, handle, info):
        self.called(handle, 0)
        if self.refuse_post:
            return self.refuse_post
        self.owned.append(self.soc.mfg())
        pa, _, width, height, pitch = self.frame
        self.nt.put(info, "DXGK_DISPLAY_INFORMATION", Width=width, Height=height, Pitch=pitch,
                    ColorFormat=self.K["D3DDDIFMT_X8R8G8B8"], PhysicAddress=pa, TargetId=0, AcpiId=0)

    def DxgkCbEvalAcpiMethod(self, handle, uid, inbuf, insize, outbuf, outsize):
        self.called(handle, 0)
        nt, K = self.nt, self.K
        if uid & 0xFFFFFFFF != K["DISPLAY_ADAPTER_HW_ID"]:
            raise Fault(f"an ACPI method of child {uid:#x}")
        method = nt.rd(inbuf + 4, 4).decode()
        self.acpi_calls.append(method)
        value = self.methods(emu_t70.PWM_ON if self.soc.pwm_clock else emu_t70.PWM_OFF).get(method)
        if value is None:
            return STATUS["OBJECT_NAME_NOT_FOUND"]
        kind, data = (K["ACPI_METHOD_ARGUMENT_INTEGER"], struct.pack("<I", value)) if isinstance(value, int) else (
            K["ACPI_METHOD_ARGUMENT_BUFFER"], value)
        blob = struct.pack("<III", K["ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE"], 16 + max(4, len(data)), 1)
        blob += struct.pack("<HH", kind, len(data)) + data.ljust(4, b"\0")
        if len(blob) > outsize & 0xFFFFFFFF:
            return STATUS["BUFFER_OVERFLOW"]
        nt.wr(outbuf, blob)

    def DxgkCbQueueDpc(self, handle):
        self.called(handle)
        entry = (self.table["DpcRoutine"], (self.context,))
        if entry in self.nt.dpcs:
            return 0
        self.nt.dpcs.append(entry)
        return 1

    def DxgkCbSynchronizeExecution(self, handle, routine, context, message, result):
        self.called(handle, top=DISPATCH)
        self.nt.wr(result, bytes([self.nt.inline(routine, context, irql=DEVICE) & 0xFF]))

    def DxgkCbNotifyInterrupt(self, handle, data):
        self.called(handle, DEVICE)
        K, get = self.K, lambda f: self.nt.get(data, "DXGKARGCB_NOTIFY_INTERRUPT_DATA." + f)
        kind = get("InterruptType")
        if kind == K["DXGK_INTERRUPT_CRTC_VSYNC"]:
            self.vsyncs.append((self.nt.now, get("CrtcVsync.VidPnTargetId"), get("CrtcVsync.PhysicalAddress")))
        elif self.resetting:
            pass                                            # a node being reset is not listened to
        elif kind == K["DXGK_INTERRUPT_DMA_COMPLETED"]:
            self.complete(get("DmaCompleted.NodeOrdinal"), get("DmaCompleted.SubmissionFenceId"))
        elif kind == K["DXGK_INTERRUPT_DMA_PREEMPTED"]:
            node, fence, last = (get("DmaPreempted." + f) for f in ("NodeOrdinal", "PreemptionFenceId", "LastCompletedFenceId"))
            if fence not in self.asked[node]:
                raise Fault(f"node {node} preempted with fence {fence}, and {self.asked[node]} are asked for; {self.nt.trace()}")
            del self.asked[node][:self.asked[node].index(fence) + 1]
            self.complete(node, last)
            self.submitted[node] = []                       # the scheduler takes them back
            self.preempted.append((node, fence, last))
        else:
            raise Fault(f"interrupt type {kind} is not modelled")
        self.told += 1

    def complete(self, node, fence):
        """A fence the driver says is done, with those before it. The last one again is nothing new; one that is not in the
        hardware's queue, such as one the scheduler took back, is bugcheck 0x119 (dxgmms2 26300, arm64:
        VidSchiVerifyDriverReportedFenceId, VidSchiProcessIsrCompletedPacket)."""
        if fence == self.last[node]:
            return
        if fence not in self.submitted[node]:
            raise Fault(f"fence {fence} of node {node} completed, which is not pending: {self.submitted[node]}; {self.nt.trace()}")
        del self.submitted[node][:self.submitted[node].index(fence) + 1]
        self.last[node] = fence
        self.done.append((self.nt.now, node, fence))

    def DxgkCbNotifyDpc(self, handle):
        self.called(handle, DISPATCH)
        self.told = 0

    def DxgkCbIndicateChildStatus(self, handle, status):
        self.called(handle, top=DISPATCH)
        self.children.append(self.nt.rd(status, 16))

    def DxgkCbCompleteFStateTransition(self, handle, component):
        self.called(handle, top=DISPATCH)
        self.fstates.append(component & 0xFFFFFFFF)

    def DxgkCbGetHandleData(self, data):
        if self.version >= 0x5000:
            raise Fault("DxgkCbGetHandleData from a WDDM 2 driver")
        return self.handle_data(data)

    def DxgkCbAcquireHandleData(self, data, release):
        self.nt.w64(release, 0xFFFFC00000008000)
        self.lent += 1
        return self.handle_data(data)

    def DxgkCbReleaseHandleData(self, data):
        self.lent -= 1

    def handle_data(self, data):
        if self.nt.get(data, "DXGKARGCB_GETHANDLEDATA.Type") != self.K["DXGK_HANDLE_ALLOCATION"]:
            raise Fault("handle data of another type")
        a = self.handles.get(self.nt.get(data, "DXGKARGCB_GETHANDLEDATA.hObject"))
        return a.driver if a else 0

    def DxgkCbQueryVidPnInterface(self, vidpn, version, out):
        if vidpn != VidPn.HANDLE or version & 0xFFFFFFFF != 1:
            raise Fault("no such VidPN interface")
        self.nt.w64(out, self.vidpn.interface)

    # ---- calling the driver ----

    def ddi(self, name, *args, **more):
        self.nt.label = name
        try:
            return self.nt.call(self.table[name], *args, name="ddi", **more) & 0xFFFFFFFF
        finally:
            self.nt.label = "after " + name

    def good(self, name, *args):
        status = self.ddi(name, *args)
        assert status == 0, f"{name}: {status:#x}"

    def raised(self, name, irql, *args):
        """A DDI dxgkrnl calls above PASSIVE_LEVEL."""
        self.nt.label = name
        status = self.nt.inline(self.table[name], *args, irql=irql) & 0xFFFFFFFF
        self.nt.interrupts()
        self.nt.label = "after " + name
        assert status == 0, f"{name}: {status:#x}"

    @contextlib.contextmanager
    def arg(self, kind, **fields):
        va = self.nt.new(kind, **fields)
        yield va
        self.nt.drop(va)

    # ---- starting ----

    def load(self, spm=True):
        """GPU0's _DEP: SPM0's driver starts first. Then DriverEntry and AddDevice."""
        nt = self.nt
        if spm:
            self.soc.spm.publish()
        self.driver = nt.new("DRIVER_OBJECT", Type=4, Size=self.K["DRIVER_OBJECT"])
        path = nt.alloc(256, "registry path", fill=0)
        text = SERVICE.encode("utf-16le")
        nt.wr(path, struct.pack("<HHIQ", len(text), len(text) + 2, 0, path + 16) + text)
        nt.label = "DriverEntry"
        status = nt.call("GsDriverEntry", self.driver, path, name="ddi") & 0xFFFFFFFF
        nt.drop(path)
        assert status == 0, f"DriverEntry: {status:#x}"
        cell = nt.alloc(8, "context", fill=0)
        self.good("AddDevice", nt.pdo, cell)
        self.context = nt.r64(cell)
        nt.drop(cell)
        return self

    def start(self):
        """StartDevice with GPU0's translated resources. Returns its status."""
        nt, K = self.nt, self.K
        self.resources = self.resource_list()
        interface = nt.new("DXGKRNL_INTERFACE", Size=K["DXGKRNL_INTERFACE"], Version=self.version, DeviceHandle=self.HANDLE)
        for field in K:
            if field.startswith("DXGKRNL_INTERFACE.DxgkCb"):
                name = field.partition(".")[2]
                nt.put(interface, "DXGKRNL_INTERFACE", **{name: nt.trap(name, getattr(self, name))})
        info = nt.new("DXGK_START_INFO")
        counts = nt.alloc(8, "counts", fill=0)
        nt.isr = (self.table["InterruptRoutine"], self.context, 0)      # MessageNumber 0: a line interrupt
        status = self.ddi("StartDevice", self.context, info, interface, counts, counts + 4)
        self.sources, self.targets = struct.unpack("<II", nt.rd(counts, 8))
        for va in (interface, info, counts, self.resources):            # none of them outlives the call
            nt.drop(va)
        if status >> 31:
            nt.isr = None
        return status

    def resource_list(self):
        nt, K = self.nt, self.K
        size = K["CM_PARTIAL_RESOURCE_DESCRIPTOR"]
        at = K["CM_RESOURCE_LIST.List[0].PartialResourceList.PartialDescriptors"][0]
        va = nt.alloc(at + size * len(self.soc.resources), "CM_RESOURCE_LIST", fill=0)
        put = functools.partial(nt.put, kind="CM_PARTIAL_RESOURCE_DESCRIPTOR")
        nt.w32(va, 1)
        nt.w32(va + K["CM_RESOURCE_LIST.List[0].PartialResourceList.Count"][0], len(self.soc.resources))
        for i, (kind, *v) in enumerate(self.soc.resources):
            d = va + at + i * size
            if kind == "memory":
                put(d, Type=K["CmResourceTypeMemory"], u__Memory__Start=v[0], u__Memory__Length=v[1])
            elif kind == "interrupt":                       # Windows' own IRQL and vector
                put(d, Type=K["CmResourceTypeInterrupt"], u__Interrupt__Level=DEVICE, u__Interrupt__Vector=v[0], u__Interrupt__Affinity=1)
            else:
                self.soc.pins[0x100 + i] = v[0]
                put(d, Type=K["CmResourceTypeConnection"], u__Connection__Class=K["CM_RESOURCE_CONNECTION_CLASS_GPIO"],
                    u__Connection__Type=K["CM_RESOURCE_CONNECTION_TYPE_GPIO_IO"], u__Connection__IdLowPart=0x100 + i)
        return va

    def query(self, kind, size, data=b""):
        """DxgkDdiQueryAdapterInfo: its status and the answer."""
        nt = self.nt
        out, given = nt.alloc(size, "QueryAdapterInfo", fill=0), nt.alloc(max(8, len(data)), "query", fill=0)
        nt.wr(given, data)
        with self.arg("DXGKARG_QUERYADAPTERINFO", Type=kind, pInputData=given, InputDataSize=len(data),
                      pOutputData=out, OutputDataSize=size) as arg:
            status = self.ddi("QueryAdapterInfo", self.context, arg)
        answer = nt.rd(out, size)
        nt.drop(out)
        nt.drop(given)
        return status, answer

    def caps(self):
        """What the driver says of itself: its WDDM version, its nodes and which of them pages."""
        def answer(kind, *fields, data=b""):
            status, out = self.query(self.K["DXGKQAITYPE_" + kind], self.K["DXGK_" + kind], data)
            assert status == 0, f"{kind}: {status:#x}"
            return [int.from_bytes(out[at:at + n], "little") for at, n in (self.K[f"DXGK_{kind}.{f}"] for f in fields)]
        self.wddm, self.nodes, self.pager, flips = answer("DRIVERCAPS", "WDDMVersion", "GpuEngineTopology.NbAsymetricProcessingNodes",
                                                          "MemoryManagementCaps.PagingNode", "FlipCaps")
        assert flips & 2, "FlipOnVSyncMmIo is not set: a flip would be a DMA buffer's"
        if self.version >= self.K["DXGKDDI_INTERFACE_VERSION_WDDM2_0"]:
            nodes, self.pager = answer("PHYSICALADAPTERCAPS", "NumExecutionNodes", "PagingNodeIndex", data=bytes(4))
            assert nodes == self.nodes
        assert self.pager < self.nodes
        return self.wddm, self.nodes, self.pager

    def segments(self):
        """The aperture, asked for twice as dxgkrnl does: the count, then the descriptors."""
        nt, K = self.nt, self.K
        size, stride = K["DXGK_QUERYSEGMENTOUT4"], K["DXGK_SEGMENTDESCRIPTOR4"]
        out, table = nt.new("DXGK_QUERYSEGMENTOUT4", SegmentDescriptorStride=stride), 0
        for _ in range(2):
            with self.arg("DXGKARG_QUERYADAPTERINFO", Type=K["DXGKQAITYPE_QUERYSEGMENT4"], pOutputData=out, OutputDataSize=size) as arg:
                self.good("QueryAdapterInfo", self.context, arg)
            count = nt.get(out, "DXGK_QUERYSEGMENTOUT4.NbSegment")
            if not table:
                table = nt.alloc(stride * count, "segment descriptors")
                nt.put(out, "DXGK_QUERYSEGMENTOUT4", pSegmentDescriptor=table)
        self.base = nt.get(table, "DXGK_SEGMENTDESCRIPTOR4.BaseAddress")
        self.paging = nt.get(out, "DXGK_QUERYSEGMENTOUT4.PagingBufferSize")
        flags = nt.get(table, "DXGK_SEGMENTDESCRIPTOR4.Flags")
        nt.drop(table)
        nt.drop(out)
        return count, flags & 1

    def monitor(self):
        """The children, the one child's status and its EDID."""
        nt, K = self.nt, self.K
        size = K["DXGK_CHILD_DESCRIPTOR"]
        table = nt.alloc(size * (self.targets + 1), "child descriptors", fill=0)
        self.good("QueryChildRelations", self.context, table, size * (self.targets + 1))
        kind, self.child = (nt.get(table, "DXGK_CHILD_DESCRIPTOR." + f) for f in ("ChildDeviceType", "ChildUid"))
        nt.drop(table)
        with self.arg("DXGK_CHILD_STATUS", Type=K["StatusConnection"], ChildUid=self.child) as arg:
            self.good("QueryChildStatus", self.context, arg, 1)
            connected = nt.get(arg, "DXGK_CHILD_STATUS.HotPlug.Connected")
        edid = nt.alloc(128, "EDID", fill=0)
        with self.arg("DXGK_DEVICE_DESCRIPTOR", DescriptorLength=128, DescriptorBuffer=edid) as arg:
            self.good("QueryDeviceDescriptor", self.context, self.child, arg)
        data = nt.rd(edid, 128)
        nt.drop(edid)
        return kind, connected, data

    # ---- modes and the screen ----

    def mode(self):
        """Ask for the modes, pin the panel's own and commit it. Returns the source sizes offered."""
        K = self.K
        self.vidpn = v = VidPn(self.nt)
        with self.arg("DXGKARG_ENUMVIDPNCOFUNCMODALITY", hConstrainingVidPn=v.HANDLE, EnumPivotType=K["D3DKMDT_EPT_NOPIVOT"]) as arg:
            self.good("EnumVidPnCofuncModality", self.context, arg)
        size = "Format.Graphics.PrimSurfSize."
        offered = v.offered("Source", size + "cx", size + "cy")
        v.pin(offered.index(self.frame[2:4]))
        with self.arg("DXGKARG_ISSUPPORTEDVIDPN", hDesiredVidPn=v.HANDLE) as arg:
            self.good("IsSupportedVidPn", self.context, arg)
            assert self.nt.get(arg, "DXGKARG_ISSUPPORTEDVIDPN.IsVidPnSupported") == 1
        with self.arg("DXGKARG_COMMITVIDPN", hFunctionalVidPn=v.HANDLE) as arg:
            self.good("CommitVidPn", self.context, arg)
        assert v.settled(), v.held
        return offered

    def flip(self, a):
        """SetVidPnSourceAddress at device IRQL, as for a memory-mapped flip."""
        with self.arg("DXGKARG_SETVIDPNSOURCEADDRESS", PrimarySegment=1, PrimaryAddress=self.address(a), hAllocation=a.driver) as arg:
            self.raised("SetVidPnSourceAddress", DEVICE, self.context, arg)

    def address(self, a):
        return self.base + a.offset * PAGE

    def visible(self, on):
        with self.arg("DXGKARG_SETVIDPNSOURCEVISIBILITY", Visible=on) as arg:
            self.good("SetVidPnSourceVisibility", self.context, arg)

    def vsync(self, on):
        self.good("ControlInterrupt", self.context, self.K["DXGK_INTERRUPT_CRTC_VSYNC"], on)

    def line(self):
        """GetScanLine: the line, None in the vertical blank."""
        with self.arg("DXGKARG_GETSCANLINE") as arg:
            self.good("GetScanLine", self.context, arg)
            blank, line = (self.nt.get(arg, "DXGKARG_GETSCANLINE." + f) for f in ("InVerticalBlank", "ScanLine"))
        return None if blank else line

    # ---- memory ----

    def primary(self):
        """dxgkrnl's shared primary of the panel's size."""
        nt, K = self.nt, self.K
        with self.arg("D3DKMDT_SHAREDPRIMARYSURFACEDATA", Width=self.frame[2], Height=self.frame[3], Format=K["D3DDDIFMT_A8R8G8B8"],
                      RefreshRate__Numerator=60, RefreshRate__Denominator=1) as data, \
             self.arg("DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA", pCreateSharedPrimarySurfaceData=data,
                      StandardAllocationType=K["D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE"]) as arg:
            self.good("GetStandardAllocationDriverData", self.context, arg)
            size = nt.get(arg, "DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA.AllocationPrivateDriverDataSize")
            blob = nt.alloc(size, "private data")
            nt.put(arg, "DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA", pAllocationPrivateDriverData=blob)
            self.good("GetStandardAllocationDriverData", self.context, arg)
            private = nt.rd(blob, size)
            nt.drop(blob)
        return self.allocate(private)

    def buffer(self, size, **shape):
        """A buffer or, with its Width, Height and Pitch, a surface, as the UMD asks for one."""
        info = bytearray(self.K["MW_ALLOCATION_INFO"])
        for field, value in dict(Version=self.K["MW_ABI_VERSION"], Flags=self.K["MW_ALLOC_NOEXEC"], Size=size, **shape).items():
            off, n = self.K["MW_ALLOCATION_INFO." + field]
            info[off:off + n] = value.to_bytes(n, "little")
        return self.allocate(bytes(info))

    def allocate(self, private):
        """CreateAllocation, OpenAllocation, pages for it, and MAP_APERTURE_SEGMENT."""
        nt = self.nt
        blob = nt.alloc(len(private), "private data")
        nt.wr(blob, private)
        with self.arg("DXGK_ALLOCATIONINFO", pPrivateDriverData=blob, PrivateDriverDataSize=len(private)) as info, \
             self.arg("DXGKARG_CREATEALLOCATION", NumAllocations=1, pAllocationInfo=info) as arg:
            self.good("CreateAllocation", self.context, arg)
            a = Allocation(0x40000000 + 0x40 * len(self.handles), nt.get(info, "DXGK_ALLOCATIONINFO.hAllocation"),
                           nt.get(info, "DXGK_ALLOCATIONINFO.Size"), self.offset)
            assert nt.get(info, "DXGK_ALLOCATIONINFO.SupportedReadSegmentSet") == 1
        self.offset += a.size // PAGE
        self.handles[a.handle] = a
        with self.arg("DXGK_OPENALLOCATIONINFO", hAllocation=a.handle, pPrivateDriverData=blob, PrivateDriverDataSize=len(private)) as info, \
             self.arg("DXGKARG_OPENALLOCATION", NumAllocations=1, pOpenAllocation=info) as arg:
            self.good("OpenAllocation", self.device, arg)
            a.device = nt.get(info, "DXGK_OPENALLOCATIONINFO.hDeviceSpecificAllocation")
        nt.drop(blob)
        assert a.device == a.driver
        self.page_in(a)
        return a

    def scatter(self, count):
        """Physical pages in runs of up to 64, as a busy system gives them."""
        pages = []
        while len(pages) < count:
            run = min(count - len(pages), 1 + len(self.handles) * 7 % 13 if not pages else 64)
            pa = self.nt.phys((run + 1) * PAGE)
            ctypes.memset(pa, 0, run * PAGE)
            pages += range(pa, pa + run * PAGE, PAGE)
        return pages

    def page(self, a, operation, **fields):
        """BuildPagingBuffer, and what it built submitted to the paging node."""
        nt, buf = self.nt, self.nt.alloc(self.paging, "paging buffer")
        with self.arg("DXGKARG_BUILDPAGINGBUFFER", pDmaBuffer=buf, DmaSize=self.paging, Operation=self.K[f"DXGK_OPERATION_{operation}_APERTURE_SEGMENT"],
                      **{f"{operation.title()}ApertureSegment__{k}": v for k, v in dict(
                          hAllocation=a.driver, SegmentId=1, OffsetInPages=a.offset, NumberOfPages=a.size // PAGE, **fields).items()}) as arg:
            self.good("BuildPagingBuffer", self.context, arg)
            used = nt.get(arg, "DXGKARG_BUILDPAGINGBUFFER.pDmaBuffer") - buf
        assert 0 <= used <= self.paging
        if used:
            fence = self.submit(0, b"", self.pager, flags=1)
            nt.run(lambda: not self.pending(self.pager, fence), 1000 * MS)
        nt.drop(buf)

    def page_in(self, a):
        a.pages = a.pages or self.scatter(a.size // PAGE)
        a.mdl = self.nt.mdl(a.pages)
        self.page(a, "MAP", pMdl=a.mdl)

    def page_out(self, a):
        """Afterwards the pages are VidMm's: whoever still uses them shows up by the poison."""
        self.page(a, "UNMAP")
        self.nt.drop(a.mdl)
        for pa in a.pages:
            ctypes.memset(pa, 0xEE, PAGE)
        a.mdl, a.pages = 0, []

    def free(self, a):
        nt = self.nt
        if a.mdl:
            self.page_out(a)
        cell = nt.alloc(8, "handles")
        nt.w64(cell, a.device)
        with self.arg("DXGKARG_CLOSEALLOCATION", NumAllocations=1, pOpenHandleList=cell) as arg:
            self.good("CloseAllocation", self.device, arg)
        nt.w64(cell, a.driver)
        with self.arg("DXGKARG_DESTROYALLOCATION", NumAllocations=1, pAllocationList=cell) as arg:
            self.good("DestroyAllocation", self.context, arg)
        nt.drop(cell)
        self.handles[a.handle] = None

    def gpu_va(self, a):
        """The UMD's question for the allocation's address."""
        nt = self.nt
        with self.arg("MW_ESCAPE_ALLOC_INFO_DATA", Code=self.K["MW_ESCAPE_ALLOC_INFO"], hAllocation=a.handle) as data, \
             self.arg("DXGKARG_ESCAPE", hDevice=self.device, pPrivateDriverData=data,
                      PrivateDriverDataSize=self.K["MW_ESCAPE_ALLOC_INFO_DATA"]) as arg:
            self.good("Escape", self.context, arg)
            assert nt.get(data, "MW_ESCAPE_ALLOC_INFO_DATA.Size") == a.size
            a.va = nt.get(data, "MW_ESCAPE_ALLOC_INFO_DATA.GpuVa")
        return a.va

    # ---- work ----

    def open(self):
        """DWM's device and context."""
        nt = self.nt
        with self.arg("DXGKARG_CREATEDEVICE") as arg:
            self.good("CreateDevice", self.context, arg)
            self.device = nt.get(arg, "DXGKARG_CREATEDEVICE.hDevice")
        with self.arg("DXGKARG_CREATECONTEXT", EngineAffinity=1) as arg:
            self.good("CreateContext", self.device, arg)
            self.work = nt.get(arg, "DXGKARG_CREATECONTEXT.hContext")
            self.dma, self.private, self.list, self.patches = (nt.get(arg, "DXGKARG_CREATECONTEXT.ContextInfo." + f) for f in (
                "DmaBufferSize", "DmaBufferPrivateDataSize", "AllocationListSize", "PatchLocationListSize"))

    def close(self):
        for a in [a for a in self.handles.values() if a]:
            self.free(a)
        self.good("DestroyContext", self.work)
        self.good("DestroyDevice", self.device)
        self.device = 0

    def pending(self, node, fence):
        return fence in self.submitted[node]

    def submit(self, context, private, node=0, flags=0, size=4):
        """SubmitCommand at DISPATCH_LEVEL with the node's next fence."""
        nt = self.nt
        self.fences[node] += 1
        fence = self.fences[node]
        self.submitted[node].append(fence)
        blob = nt.alloc(len(private), "private data") if private else 0
        if blob:
            nt.wr(blob, private)
        with self.arg("DXGKARG_SUBMITCOMMAND", hContext=context, DmaBufferSize=self.dma, DmaBufferSubmissionEndOffset=size, Flags=flags,
                      pDmaBufferPrivateData=blob, DmaBufferPrivateDataSize=len(private), SubmissionFenceId=fence, NodeOrdinal=node) as arg:
            self.raised("SubmitCommand", DISPATCH, self.context, arg)
        if blob:
            nt.drop(blob)
        return fence

    def allocations(self, given):
        """An allocation list; None where the operation has none."""
        size = self.K["DXGK_ALLOCATIONLIST"]
        table = self.nt.alloc(size * len(given), "allocation list", fill=0)
        for i, a in enumerate(given):
            if a:
                self.nt.put(table + i * size, "DXGK_ALLOCATIONLIST", hDeviceSpecificAllocation=a.device, PhysicalAddress=self.address(a))
        return table

    def build(self, name, allocations, **fields):
        """Render or Present, and Patch. Returns what SubmitCommand gets of it, the private data and the DMA buffer's length, and
        the MultipassOffset to go on from in another DMA buffer, None if there is nothing left."""
        nt, K, kind = self.nt, self.K, "DXGKARG_" + name.upper()
        table, dma, private = self.allocations(allocations), nt.alloc(self.dma, "DMA buffer"), nt.alloc(self.private, "private data")
        patches = nt.alloc(K["D3DDDI_PATCHLOCATIONLIST"] * self.patches, "patch list")
        with self.arg(kind, pDmaBuffer=dma, DmaSize=self.dma, pDmaBufferPrivateData=private, DmaBufferPrivateDataSize=self.private,
                      pAllocationList=table, pPatchLocationListOut=patches, PatchLocationListOutSize=self.patches, **fields) as arg:
            status = self.ddi(name, self.work, arg)
            assert status in (0, K["STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER"]), f"{name}: {status:#x}"
            left = nt.get(arg, kind + ".MultipassOffset") if status else None
            size = nt.get(arg, kind + ".pDmaBuffer") - dma
            count = (nt.get(arg, kind + ".pPatchLocationListOut") - patches) // K["D3DDDI_PATCHLOCATIONLIST"]
        # VidMm makes resident what the patch list names, and nothing else.
        named = {nt.get(patches + i * K["D3DDDI_PATCHLOCATIONLIST"], "D3DDDI_PATCHLOCATIONLIST.AllocationIndex") for i in range(count)}
        assert size > 0 and named == {i for i, a in enumerate(allocations) if a}, (size, named)
        with self.arg("DXGKARG_PATCH", hContext=self.work, pDmaBuffer=dma, DmaBufferSize=self.dma, pDmaBufferPrivateData=private,
                      DmaBufferPrivateDataSize=self.private, pAllocationList=table, AllocationListSize=len(allocations),
                      pPatchLocationList=patches, PatchLocationListSize=count, PatchLocationListSubmissionLength=count) as arg:
            self.good("Patch", self.context, arg)
        blob = nt.rd(private, self.private)
        for va in (table, dma, private, patches):
            nt.drop(va)
        return blob, size, left

    def render(self, chains, allocations):
        """Job chains [(slot, address)]. Returns their fence."""
        nt, K = self.nt, self.K
        command = nt.alloc(K["MW_COMMAND"] * len(chains), "command buffer")
        for i, (slot, jc) in enumerate(chains):
            nt.put(command + i * K["MW_COMMAND"], "MW_COMMAND", Type=K["MW_CMD_JOB"], Slot=slot, Jc=jc)
        blob, size, left = self.build("Render", allocations, pCommand=command, CommandLength=K["MW_COMMAND"] * len(chains),
                                      AllocationListSize=len(allocations))
        assert left is None
        nt.drop(command)
        return self.submit(self.work, blob, size=size)

    def blt(self, source, target, at, corner, rects=(), color=0, before=lambda: None):
        """Present: the source's rectangle `at` to the corner of the target's, or a fill of as much without a source; of it
        only `rects` if there are any, in as many DMA buffers as the driver asks for. `before` comes between it and its
        submission. Returns the last fence."""
        nt, (left, top, right, bottom), (x, y), offset = self.nt, at, corner, 0
        part = nt.alloc(16 * len(rects), "sub-rectangles") if rects else 0
        for i, r in enumerate(rects):
            nt.wr(part + 16 * i, struct.pack("<4i", *r))
        while True:
            previous = offset
            blob, size, offset = self.build("Present", [None, source, target], Flags=1 if source else 2, Color=color, MultipassOffset=previous,
                                            SrcRect=struct.pack("<4i", *at), DstRect=struct.pack("<4i", x, y, x + right - left, y + bottom - top),
                                            SubRectCnt=len(rects), pDstSubRects=part)
            if offset is not None:
                assert previous < offset < len(rects), f"Present MultipassOffset did not advance within {len(rects)} rectangles: {previous} -> {offset}"
            before()
            fence = self.submit(self.work, blob, flags=2, size=size)
            if offset is None:
                break
        if part:
            nt.drop(part)
        return fence

    def finish(self, fence, node=0, limit=5000 * MS):
        """Run until the fence is notified and dxgkrnl's DPC has seen it."""
        self.nt.run(lambda: not self.pending(node, fence) and not self.told, limit)

    def preempt(self, node=0):
        """PreemptCommand at DISPATCH_LEVEL. Its fence is not one of the submissions': dxgmms2 (26300, arm64) counts them
        apart, VidSchiGetNewPreemptionFenceId at node+0x68 and VidSchGetNewSubmissionFenceId at node+0x30."""
        self.requests[node] += 1
        self.asked[node].append(self.requests[node])
        with self.arg("DXGKARG_PREEMPTCOMMAND", PreemptionFenceId=self.requests[node], NodeOrdinal=node) as arg:
            self.raised("PreemptCommand", DISPATCH, self.context, arg)

    def completed(self, node=0):
        """QueryCurrentFence."""
        with self.arg("DXGKARG_QUERYCURRENTFENCE", NodeOrdinal=node) as arg:
            self.good("QueryCurrentFence", self.context, arg)
            return self.nt.get(arg, "DXGKARG_QUERYCURRENTFENCE.CurrentFence")

    def desktop(self):
        """From the start to DWM's first frame, in dxgkrnl's order: the caps, the memory, the monitor, a device, the
        mode, a primary flipped to while the source is still invisible, then the source visible. The vertical blank's
        interrupt is off, as on the tablet's own starts."""
        self.caps()
        self.segments()
        self.monitor()
        self.open()
        self.mode()
        self.front, self.back, self.target = self.primary(), self.primary(), self.buffer(3 * PAGE)
        self.paint(self.front, 1)
        self.paint(self.back, 2)
        self.lit(self.front)
        return self

    def lit(self, a):
        """A flip while the source is invisible, black until SetVidPnSourceVisibility, and shown within two frames."""
        self.flip(a)
        self.nt.sleep(20 * MS)
        assert self.shown(), "not black while the source is invisible"
        self.visible(1)
        self.until(lambda: self.shown(a), 34, "the primary flipped to before the source became visible is not shown")

    def until(self, what, ms, why):
        """What has to hold within `ms`."""
        end = self.nt.now + ms * MS
        self.nt.at(end, lambda: None)
        self.nt.run(lambda: self.nt.now >= end or what(), ms * MS + 1000 * MS)
        assert what(), why

    def draw(self, value):
        """One chain of four tiles on the GPU, waited for. Whether it left its results; the ms it took are in `took`."""
        start = self.nt.now
        self.finish(self.render([(0, self.chain(self.target, value))], [self.target]))
        self.took = (self.done[-1][0] - start) / MS
        return self.results(self.target) == ([1] * 4, value)

    def swap(self):
        """Present the other primary, which is then `front`, and wait for the vertical blank that reports it: two frames, and
        longer while the driver learns the panel's phase (its ticks then come an eighth of a frame late). A memory-mapped
        flip's Present has a source and no DMA buffer (DXGKDDI_PRESENT)."""
        self.front, self.back, seen = self.back, self.front, len(self.vsyncs)
        table = self.allocations([None, self.front, None])
        with self.arg("DXGKARG_PRESENT", pAllocationList=table, Flags=4) as arg:
            self.good("Present", self.work, arg)
        self.nt.drop(table)
        self.flip(self.front)
        self.until(lambda: any(v[2] == self.address(self.front) for v in self.vsyncs[seen:]), 50, "no vertical blank reports the flip")

    def reset_engine(self, node=0):
        """ResetEngine, and the scheduler's check of its answer ("TDR in Windows 8 and later"): a fence still in the
        queue, or the last completed one if none is. It is the last completed one from then on."""
        self.resetting = True
        with self.arg("DXGKARG_RESETENGINE", NodeOrdinal=node) as arg:
            self.good("ResetEngine", self.context, arg)
            aborted = self.nt.get(arg, "DXGKARG_RESETENGINE.LastAbortedFenceId")
        self.resetting = False
        if aborted not in (self.last[node], *self.submitted[node]):
            raise Fault(f"bugcheck 0x119: aborted {aborted}, completed {self.last[node]}, pending {self.submitted[node]}")
        self.submitted[node], self.last[node], self.asked[node] = [], aborted, []
        return aborted

    def reset_adapter(self):
        """ResetFromTimeout and RestartFromTimeout: every node has then completed the last fence it was given."""
        self.resetting = True
        self.good("ResetFromTimeout", self.context)
        self.good("RestartFromTimeout", self.context)
        self.resetting = False
        for node in range(self.nodes):
            self.submitted[node], self.last[node], self.asked[node] = [], self.fences[node], []

    def chain(self, buf, value, tiles=4, into=None):
        """At buf's start a fragment job of `tiles` tiles, then a value (sim.c's job headers); their results in the second
        and third page of `into`, buf itself if not given. Returns the chain's address."""
        def job(kind, target, after=0, tiles=6, value=0):
            return struct.pack("<6I2Q6I", 0, 0, 0, 0, kind << 1, 0, after, target, tiles, 0, value, 0, 0, 0)
        va = buf.va or self.gpu_va(buf)
        to = into.va or self.gpu_va(into) if into else va
        for page in buf.pages:
            ctypes.memset(page, 0, PAGE)
        ctypes.memmove(buf.pages[0], job(9, to + PAGE, va + 64, tiles) + job(2, to + 2 * PAGE, value=value), 128)
        return va

    def results(self, buf, tiles=4):
        """What the chain left: each tile's count, and the value."""
        return (list(struct.unpack("<%dI" % tiles, ctypes.string_at(buf.pages[1], 4 * tiles))),
                struct.unpack("<I", ctypes.string_at(buf.pages[2], 4))[0])

    # ---- the picture ----

    def paint(self, a, seed):
        """Something else in every page of a primary, and other than with any other seed."""
        for i, pa in enumerate(a.pages):
            ctypes.memset(pa, 1 + (i * 7 + seed * 83) % 251, PAGE)

    def samples(self):
        """The first and last pixel of every 50th line, as offsets."""
        _, _, width, height, pitch = self.frame
        return [y * pitch + x * 4 for y in (*range(0, height, 50), height - 1) for x in (0, width - 1)]

    def shown(self, a=None):
        """Whether OVL0 reads this primary's picture now; without one, black."""
        base = self.soc.disp[emu_t70.LAYER]
        return all(self.soc.fetch(base + at) == (ctypes.string_at(a.pages[at // PAGE] + at % PAGE, 4) if a else bytes(4))
                   for at in self.samples())

    def pixels(self, x, y, count):
        """What OVL0 reads of a row now, from x on."""
        at = self.soc.disp[emu_t70.LAYER] + y * self.frame[4] + x * 4
        return struct.unpack(f"<{count}I", b"".join(self.soc.fetch(at + 4 * i) for i in range(count)))

    def direct(self, a):
        """Whether OVL0 reads this primary's own pages."""
        return self.soc.where(self.soc.disp[emu_t70.LAYER]) == a.pages[0]

    # ---- power ----

    def mfg(self):
        """Whether the GPU has any of its power domains or clocks."""
        return bool(self.soc.power.SocOnSet() & emu_t70.MFG_ON)

    def power(self, on):
        """Sleep and wake: the child leaves D0 first and comes back last."""
        K = self.K
        order = [self.child, K["DISPLAY_ADAPTER_HW_ID"]]
        for uid in reversed(order) if on else order:
            self.good("SetPowerState", self.context, uid, K["PowerDeviceD0" if on else "PowerDeviceD3"],
                      K["PowerActionNone" if on else "PowerActionSleep"])

    def component(self, state):
        """The GPU's F-state, completed by the driver."""
        seen = len(self.fstates)
        self.raised("SetPowerComponentFState", DISPATCH, self.context, 0, state)
        self.nt.run(lambda: len(self.fstates) > seen, 5000 * MS)
        assert self.fstates[seen:] == [0], self.fstates

    def interface(self, name, kind, version, uid):
        """QueryInterface: the driver's structure, None if it has none."""
        guid, out = self.nt.alloc(16, "GUID"), self.nt.new(kind)
        self.nt.wr(guid, self.env.guids[name])
        with self.arg("QUERY_INTERFACE", InterfaceType=guid, Size=self.K[kind], Version=version, Interface=out, DeviceUid=uid) as arg:
            status = self.ddi("QueryInterface", self.context, arg)
        self.nt.drop(guid)
        return out if status == 0 else None

    # ---- the end ----

    def stop(self):
        self.good("StopDevice", self.context)
        self.nt.isr = None

    def end(self):
        """Everything closed, stopped and unloaded: nothing may be left."""
        if self.device:
            self.close()
        self.stop()
        left = self.unload()
        assert not left, left

    def unload(self):
        """RemoveDevice and the driver's unload. Returns what is left behind."""
        self.good("RemoveDevice", self.context)
        self.nt.label = "Unload"
        self.nt.call(self.table["Unload"], name="ddi")
        self.soc.sound()
        assert self.lent == 0, "handle data not released"
        return self.nt.leftovers()

    # ---- what the driver recorded ----

    def record(self, disk=False):
        """The entries of Mt6789Record in order: (step, status, [values], ms)."""
        blob = self.registry.get(DEVICE_KEY, "Mt6789Record", disk) or b""
        out = []
        for at in range(32, len(blob) - 31, 32):
            seq, writer, session, step, status, ms, *v = struct.unpack_from("<IBBHIIIIII", blob, at)
            if seq:
                out.append((seq, step, status, v, ms))
        return [e[1:] for e in sorted(out)]

    def step(self, name):
        """What the record has of a step: [(status, values)]."""
        step = self.K.get("MT_STEP_" + name) or self.K["MK_STEP_" + name]
        return [(status, v) for s, status, v, _ in self.record() if s == step]

    def failures(self):
        """What the driver's trace calls a failure."""
        trace = self.registry.live.get(DEVICE_KEY + r"\maliwddm", {})
        return {name: self.registry.get(DEVICE_KEY + r"\maliwddm", name) for name in trace if name.startswith("fail")}
