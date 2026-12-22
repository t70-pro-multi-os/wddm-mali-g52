#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise display handoff directly in a linked ARM64 maliwddm.sys.

Use the output of tools/build-mt6789-arm64.py and a T70 Pro firmware DSDT.
Requires pefile, unicorn, ACPICA and the LLVM toolchain used by the build.
Dxgk, kernel services and the hardware-facing subsystems are modelled here.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile

import pefile
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_PC, UC_ARM64_REG_LR, UC_ARM64_REG_SP

ROOT = Path(__file__).resolve().parents[2]
FIXTURES = "Platforms/Teclast/t70proPkg"


def offsets(wdk, tmp):
    """Read offsets from COFF data so the mock sees the WDK's exact adapter layout."""
    overlay = wdk / "wdk.json"
    inc = [entry["name"] for entry in json.loads(overlay.read_bytes())["roots"]]
    fields = ("Dxgk.DxgkCbAcquirePostDisplayOwnership", "Dxgk.DxgkCbEvalAcpiMethod", "Dxgk.DeviceHandle",
              "Fb", "Fb.Width", "Fb.Height", "Fb.Pitch", "Fb.ColorFormat", "Fb.PhysicAddress",
              "Fb.TargetId", "FbVa", "FbSize", "Edid", "EdidSize", "Stopped", "SourceVisible", "ModeCount")
    values = {k: "FIELD_OFFSET(MW_ADAPTER, " + k + ")" for k in fields}
    values.update(size="sizeof(MW_ADAPTER)", info="sizeof(DXGK_DISPLAY_INFORMATION)",
                  signature="ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE", buffer="ACPI_METHOD_ARGUMENT_BUFFER",
                  base="FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument)",
                  fmtx="D3DDDIFMT_X8R8G8B8", fmta="D3DDDIFMT_A8R8G8B8", fmt3="D3DDDIFMT_R8G8B8")
    src = tmp / "layout.c"
    obj = tmp / "layout.obj"
    src.write_text('#include "maliwddm.h"\n#pragma section(".layout", read)\n'
                   '__declspec(allocate(".layout")) const unsigned int offsets[] = {'
                   + ", ".join(values.values()) + "};\n")
    subprocess.run(["clang-cl", "--target=arm64-pc-windows-msvc", "/nologo", "/kernel", "/c", "/Zl",
                    "/D_ARM64_", "/DWIN64", "/DWINVER=0x0A00", "/D_WIN32_WINNT=0x0A00",
                    "/DMALI_SOC_MT6789=1", "/clang:-Wno-invalid-token-paste",
                    "/clang:-Wno-nonportable-include-path", "/clang:-Wno-ignored-attributes",
                    "/clang:-ivfsoverlay", "/clang:" + str(overlay), *["/imsvc" + d for d in inc],
                    "/Iinclude", "/Idrivers/common", "/Idrivers/maliwddm", str(src), "/Fo" + str(obj)],
                   cwd=ROOT, check=True)
    data = obj.read_bytes()
    count = struct.unpack_from("<H", data, 2)[0]
    sect, = [i for i in range(20, 20 + 40 * count, 40) if data[i:i+8] == b".layout\0"]
    size, start = struct.unpack_from("<II", data, sect + 16)
    result = dict(zip(values, struct.unpack("<" + "I" * len(values), data[start:start+size])))
    assert [result["Fb." + k] - result["Fb"] for k in (
        "Width", "Height", "Pitch", "ColorFormat", "PhysicAddress", "TargetId")] == [0, 4, 8, 12, 16, 24]
    assert result["info"] == 32 and result["base"] == 12 and result["size"] <= 0x20000
    return result


def frames(mu, dsdt, tmp):
    pkg = mu / FIXTURES
    prefix = tmp / "display"
    subprocess.run(["iasl", "-p", str(prefix), str(pkg / "Tests/DisplayAcpiTest.asl")],
                   capture_output=True, check=True)
    edid = bytes.fromhex(subprocess.check_output(
        ["python3", "-I", "-B", str(pkg / "Tools/panel-edid.py")], text=True))
    for width, height in [(1400, 2240), (2240, 1400)]:
        methods = ["DINI", f"DSET 6 {width}", f"DSET 7 {height}", f"DSET 8 {width * 4}",
                   "DISP.DFBI", "GPU0.DFBI", "GPU0.EDID"]
        command = ";".join(r"evaluate \_SB." + name for name in methods)
        text = subprocess.check_output(["acpiexec", "-b", command, str(dsdt), str(prefix.with_suffix(".aml"))],
                                       stderr=subprocess.STDOUT, text=True)
        assert not re.search(r"\bAE_[A-Z_]+\b", text), text
        display, gpu, panel = [bytes.fromhex("".join(re.findall(
            r"(?m)^\s*[0-9A-F]{4}: ((?:[0-9A-F]{2} )+)", group)))
            for group in re.split(r"\[Buffer\] Length [0-9A-F]+ =", text)[1:]]
        assert display == gpu and panel == edid and len(panel) == 128
        assert struct.unpack_from("<III", gpu, 24) == (width, height, width * 4)
        yield gpu, panel


def exercise(pe, symbols, layout, frame, fmt, case):
    dfbi, edid = frame
    ready, rev, pa, region, width, height, pitch, pixel, reserved = struct.unpack("<IIQQIIIIQ", dfbi)
    assert (ready, rev, pixel, reserved) == (1, 1, 1, 0) and height * pitch <= region
    if case == "different-post":
        pa += 0x2000000
    info = struct.pack("<IIIIQII", width, height, pitch, fmt, pa, 7, 0)
    u = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    base = pe.OPTIONAL_HEADER.ImageBase
    u.mem_map(base, (pe.OPTIONAL_HEADER.SizeOfImage + 4095) & ~4095)
    u.mem_write(base, pe.get_memory_mapped_image())
    adapter, mem, stack, end = 0x41000000, 0x42000000, 0x43000000, 0x44000000
    result = mem + 0x8000
    for loc in (adapter, mem, stack, end):
        u.mem_map(loc, 0x20000)
    u.mem_map(0xFFFFF78000000000, 0x1000)   # KUSER_SHARED_DATA, where KeQueryInterruptTime reads
    mock, seen, acpi, records, live = {}, [], [], {}, set()

    def put(key, number):
        u.mem_write(adapter + layout[key], struct.pack("<Q", number))

    def val(key, size=4):
        return int.from_bytes(u.mem_read(adapter + layout[key], size), "little")

    def stub(name):
        address = end + 16 * (len(mock) + 1)
        mock[address] = name
        return address

    put("Dxgk.DeviceHandle", 0x1234)
    for desc in pe.DIRECTORY_ENTRY_IMPORT:
        for item in desc.imports:
            u.mem_write(item.address, struct.pack("<Q", stub(item.name.decode())))
    for name in ("DxgkCbAcquirePostDisplayOwnership", "DxgkCbEvalAcpiMethod"):
        put("Dxgk." + name, stub(name))
    # The display path owns Fb. No GPU, IOMMU, HDMI or worker is active.
    subsystems = ("MwLog MwBc MtRecPut MwSetting MwHpdSettings MwScanStart MwScanStop MwVdecStop "
                  "MwPcwDetach MwFsStop MwCommandStop MwCommandGpuStop MwMt6789GpuOff MkMmuFree "
                  "MwHpdStop MwBacklightStop MwPanelStop MwMt6789Close").split()
    for name in subsystems:
        mock[symbols[name]] = name

    def hook(uc, pc, size, context):
        if pc not in mock:
            return
        name = mock[pc]
        x = [uc.reg_read(UC_ARM64_REG_X0 + i) for i in range(6)]
        seen.append(name)
        ret = 0
        if name == "DxgkCbAcquirePostDisplayOwnership":
            assert x[0] == 0x1234 and x[1] == adapter + layout["Fb"]
            if case == "post-failed":
                ret = 0xC0000001
            else:
                u.mem_write(x[1], info)
        elif name == "DxgkCbEvalAcpiMethod":
            assert x[0] == 0x1234 and x[3] >= 8
            method = bytes(u.mem_read(x[2] + 4, 4)).decode()
            acpi.append(method)
            data = {"DFBI": dfbi, "EDID": edid}[method]
            if case == "no-dfbi" and method == "DFBI":
                ret = 0xC0000034
            else:
                blob = struct.pack("<IIIHH", layout["signature"], len(data) + 16, 1,
                                   layout["buffer"], len(data)) + data
                assert len(blob) <= x[5] and x[4] in live
                u.mem_write(x[4], blob)
        elif name == "ExAllocatePool2":
            assert x[1] < 0x3000 and not live
            live.add(mem)
            ret = mem
        elif name == "ExFreePoolWithTag":
            live.remove(x[0])
        elif name == "MmMapIoSpaceEx":
            assert x[0] == pa and x[1] == height * pitch
            ret = 0 if case == "map-failed" else 0x50000000
        elif name == "MmUnmapIoSpace":
            assert x[0] == 0x50000000 and x[1] == height * pitch
        elif name == "RtlCompareMemory":
            left, right = (bytes(u.mem_read(p, x[2])) for p in x[:2])
            ret = next((i for i, (a, b) in enumerate(zip(left, right)) if a != b), len(left))
        elif name == "MwSetting":
            ret = x[2]
        elif name == "MwLog":
            label = bytes(u.mem_read(x[1], 192)).decode("utf-16le", errors="replace").partition("\0")[0]
            records[label] = x[2] & 0xFFFFFFFF
        elif name not in subsystems:
            raise AssertionError("unexpected kernel import " + name)
        uc.reg_write(UC_ARM64_REG_X0, ret)
        uc.reg_write(UC_ARM64_REG_PC, uc.reg_read(UC_ARM64_REG_LR))

    u.hook_add(UC_HOOK_CODE, hook)

    def call(name, *args):
        u.reg_write(UC_ARM64_REG_SP, stack + 0x1FF00)
        u.reg_write(UC_ARM64_REG_LR, end)
        for i, x in enumerate(args):
            u.reg_write(UC_ARM64_REG_X0 + i, x)
        u.emu_start(symbols[name], end, count=250000)
        assert u.reg_read(UC_ARM64_REG_PC) == end
        return u.reg_read(UC_ARM64_REG_X0) & 0xFFFFFFFF

    start = call("MwDisplayStart", adapter)
    assert not live and seen.count("DxgkCbAcquirePostDisplayOwnership") == 1
    if case in ("post-failed", "map-failed"):
        assert start == (0xC0000001 if case == "post-failed" else 0xC000009A)
        assert val("FbVa", 8) == 0 and "MwScanStart" not in seen
        assert seen.count("MmMapIoSpaceEx") == (1 if case == "map-failed" else 0)
    else:
        assert start == 0 and seen.count("MwScanStart") == 1 and val("FbVa", 8) == 0x50000000
        assert val("Fb.ColorFormat") == (layout["fmtx"] if fmt == layout["fmt3"] else fmt)
        assert val("FbSize", 8) == height * pitch and val("SourceVisible", 1) and val("ModeCount") >= 1
        assert val("EdidSize") == len(edid) and bytes(u.mem_read(adapter + layout["Edid"], len(edid))) == edid
        assert acpi == ["DFBI", "EDID"]
        if case == "no-dfbi":
            assert records["Dfbi"] != 0 and "DfbiDiff" not in records
        else:
            assert records["Dfbi"] == 0 and bool(records["DfbiDiff"]) == (case == "different-post")
        for _ in range(2):
            assert call("MwStopDeviceAndReleasePostDisplayOwnership", adapter, 7, result) == 0
            assert bytes(u.mem_read(result, len(info))) == info
            assert val("Stopped", 1) and val("FbVa", 8) == 0 and seen.count("MmUnmapIoSpace") == 1
            assert seen.count("MwScanStop") == 1 and seen.index("MwScanStop") < seen.index("MmUnmapIoSpace")
    return dict(size=[width, height], format=fmt, case=case, start=hex(start), acpi=acpi,
                edid_timing=records.get("EdidTiming"), difference=records.get("DfbiDiff"),
                map_calls=seen.count("MmMapIoSpaceEx"), unmap_calls=seen.count("MmUnmapIoSpace"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("wdk", "mu", "image", "dsdt", "report"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    wdk = args.wdk.resolve()
    assert args.image.read_bytes() == (wdk / "maliwddm/maliwddm.sys").read_bytes()
    pe = pefile.PE(str(args.image))
    assert pe.FILE_HEADER.Machine == 0xAA64
    symbols = {name: int(va, 16) for name, va in re.findall(
        r"(?m)^ [a-fA-F0-9]{4}:\w+\s+(\w+)\s+([a-fA-F0-9]{16})\s",
        (wdk / "maliwddm/maliwddm.map").read_text())}
    cases = []
    with tempfile.TemporaryDirectory() as temp:
        layout = offsets(wdk, Path(temp))
        for frame in frames(args.mu, args.dsdt, Path(temp)):
            for fmt, case in [("fmt3", "normal"), ("fmta", "normal"), ("fmtx", "normal"),
                              ("fmt3", "post-failed"), ("fmtx", "map-failed"),
                              ("fmt3", "different-post"), ("fmtx", "no-dfbi")]:
                cases.append(exercise(pe, symbols, layout, frame, layout[fmt], case))
    assert len(cases) == 14
    report = dict(status="pass", cases=cases, scope=__doc__,
                  sha256=hashlib.sha256(args.image.read_bytes()).hexdigest(),
                  dsdt_sha256=hashlib.sha256(args.dsdt.read_bytes()).hexdigest())
    args.report.write_text(json.dumps(report, indent=2) + "\n")
    print(f"{len(cases)} ARM64 display handoff cases passed")


if __name__ == "__main__":
    main()
