#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Cross-link the MT6789 WDM and KMDF projects with LLVM and the ARM64 WDK.
The new kernel binaries are unsigned. --toolchain is the directory with the
packages from Mu-Silicium/Windows/prepare-toolchain.py. --build goes into the
DriverVer (the commit's date, 1.0.<build>.0) and into the driver's records: a
number higher than any installed one, and never one used before. The .pdb and
.map of each driver stay in --out.
The optional packaging step preserves existing user-mode DLLs byte for byte:
--mesa-bundle is the maliwddm-arm64 artifact of a CI run whose user-mode inputs
are this tree's. It produces no catalog.
"""
import argparse
import concurrent.futures
import datetime
import hashlib
import json
from pathlib import Path
import re
import shlex
import subprocess
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
VERSION = "10.0.26100.0"


def counters(src, dest):
    """Lower the one kernel-mode, custom-callback counter set in maliwddm.man."""
    xml = ET.parse(src / "maliwddm.man")
    provider, = xml.findall(".//{*}provider")
    assert provider.get("providerType") == "kernelMode" and provider.get("callback") == "custom"
    group, = provider.findall("{*}counterSet")
    assert group.get("symbol") == "Rk3576Gpu" and group.get("instances") == "multiple"
    fields = group.findall("{*}counter")
    assert [int(f.attrib["id"]) for f in fields] == list(range(1, 8))
    assert all(f.get("struct") == "GpuValues" for f in fields)
    assert [f.attrib["field"] for f in fields] == [
        "TemperatureC", "ClockMhz", "Busy100ns", "Throttled", "ThrottledReason",
        "WddmVersion", "WddmFallbackReason"]
    lines = ["LANGUAGE 9, 1", "STRINGTABLE", "BEGIN"]
    for i, item in enumerate([group, *fields]):
        for j, key in enumerate(("name", "name", "description"), 1):
            text = item.attrib[key].replace('"', '""')
            lines.append(f'    {4*i+j} L"{text}"')
    (dest / "maliwddmCounters.rc").write_text("\n".join(lines + ["END", ""]), encoding="ascii")
    desc = []
    for f in fields:
        field = f.attrib["field"]
        assert re.fullmatch(r"\w+", field)
        desc.append("    { %s, 0, FIELD_OFFSET(MW_PCW_GPU_VALUES, %s), "
                    "sizeof(((MW_PCW_GPU_VALUES *)0)->%s) }," % (f.attrib["id"], field, field))
    (dest / "maliwddmCounters.h").write_text("""static PPCW_REGISTRATION MwRegistration;
static PCW_COUNTER_DESCRIPTOR MwDescriptors[] = {
%s
};
static NTSTATUS MwRegisterRk3576Gpu(PPCW_CALLBACK callback, PVOID context)
{
    static const UNICODE_STRING name = RTL_CONSTANT_STRING(L"%s");
    PCW_REGISTRATION_INFORMATION info = {0};
    info.Version = PCW_CURRENT_VERSION;
    info.Name = &name;
    info.CounterCount = ARRAYSIZE(MwDescriptors);
    info.Counters = MwDescriptors;
    info.Callback = callback;
    info.CallbackContext = context;
    return PcwRegister(&MwRegistration, &info);
}
static VOID MwUnregisterRk3576Gpu(void)
{
    PcwUnregister(MwRegistration);
    MwRegistration = NULL;
}
static NTSTATUS MwAddRk3576Gpu(PPCW_BUFFER buffer, PCUNICODE_STRING name, ULONG id,
                               const MW_PCW_GPU_VALUES *values)
{
    PCW_DATA data = { values, values ? sizeof(MW_PCW_GPU_VALUES) : 0 };
    return PcwAddInstance(buffer, name, id, 1, &data);
}
""" % ("\n".join(desc), group.attrib["name"]), encoding="ascii")
    subprocess.run(["llvm-rc", "/I", str(dest), "/FO", str(dest / "pcw.res"),
                    str(src / "maliwddm.rc")], check=True)


def cache(src, dest):
    """Only change the ARMASM directives and label syntax, using the project's instructions."""
    asm = (src / "cache.asm").read_text()
    asm = re.sub(r"(?m)^\tEXPORT ", ".globl ", asm)
    asm = re.sub(r"(?m)^\tAREA\s+s_MwCache, CODE, READONLY$", ".text", asm)
    asm = re.sub(r"(?m)^(Mw\w+)$", r"\1:", asm)
    asm = re.sub(r"(?m)^\tEND$", "", asm)
    subprocess.run(["llvm-mc", "-triple=aarch64-pc-windows-msvc", "-filetype=obj",
                    "-o", str(dest / "cache.obj")], input=asm, text=True, check=True)


def run(cmd):
    result = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.stdout:
        print(result.stdout.decode(errors="replace"), flush=True)
    result.check_returncode()


def git(*argv):
    return subprocess.check_output(["git", *argv], cwd=ROOT, text=True).strip()


def user_mode_source(bundle):
    """The Mesa run the CI package's DLLs come from; their inputs must be this tree's."""
    source = json.loads((bundle / "source.json").read_text())
    commit = source["mesa_commit"]
    ci = (ROOT / ".github/workflows/ci.yml").read_text()
    inputs = shlex.split(re.search(r"inputs=\((\.github/workflows/mesa\.yml .*)\)", ci)[1])
    if git("diff", "--name-only", commit, "--", *inputs) or git("ls-files", "-o", "--exclude-standard", "--", *inputs):
        raise ValueError(f"the user-mode files are of {commit}, whose inputs are not this tree's: they need a new Mesa run")
    return f"of Mesa run {source['mesa_run']} ({commit[:12]})"


def package(args):
    """Stage just the two unsigned driver folders with an explicit, hashed Mesa input."""
    bundle = args.mesa_bundle.resolve()
    source = {"commit": git("rev-parse", "HEAD"), "dirty": bool(git("status", "--porcelain")),
              "build": args.build, "user_mode": user_mode_source(bundle)}
    sums = {}
    for row in (bundle / "SHA256SUMS").read_text().splitlines():
        digest, name = row.split(None, 1)
        if name in sums:
            raise ValueError(f"duplicate hash entry for {name}")
        sums[name] = digest
    mesa = {f"mali{group}_{arch}.dll" for group in ("gl", "umd")
            for arch in ("arm64", "x86", "x64", "fwd")} | {"malivk_arm64.dll", "malivk.json"}
    project = ROOT / "drivers"
    timestamp = int(git("log", "-1", "--format=%ct"))
    stamp = datetime.datetime.fromtimestamp(timestamp, datetime.timezone.utc).strftime("%m/%d/%Y")
    version = f"{stamp},1.0.{args.build}.0"
    payload = {}
    for name in sorted(mesa):
        key = "maliwddm/" + name
        data = (bundle / key).read_bytes()
        if hashlib.sha256(data).hexdigest() != sums.get(key):
            raise ValueError(f"Mesa input hash mismatch for {key}")
        payload[name] = data
    icd = json.loads(payload["malivk.json"])["ICD"]
    if icd["library_path"] != r".\malivk_arm64.dll" or icd["library_arch"] != "64":
        raise ValueError("unexpected Vulkan ICD")
    payload["maliwddm.man"] = (project / "maliwddm/maliwddm.man").read_text().replace("\n", "\r\n").encode("utf-8")
    packages = {}
    for driver, hid, cls in [("maliwddm", "HANA678E", "Display"), ("mtkvcu", "HANA67C8", "System")]:
        contents = payload if driver == "maliwddm" else {}
        contents[driver + ".sys"] = (args.out / driver / (driver + ".sys")).read_bytes()
        lines = (project / driver / (driver + ".inf")).read_text().splitlines()
        # As in the package job when no matching OpenCL ICD was built.
        inf = "\n".join(line for line in lines if "; [opencl]" not in line) + "\n"
        inf, count = re.subn(r"(?im)^DriverVer[ \t]*=.*$", "DriverVer   = " + version, inf)
        active = re.sub(r";.*", "", inf)
        if (count != 1 or set(re.findall(r"(?i)ACPI\\(\w+)", active)) != {hid}
                or not re.search(r"(?im)^Class\s*=\s*" + cls + r"\s*$", active)
                or re.search(r"(?i)opencl|malicl", active)):
            raise ValueError(f"unexpected binding in {driver}.inf")
        sources = active.split("[SourceDisksFiles]\n", 1)[1].split("\n[", 1)[0]
        files = [line.partition("=")[0].strip() for line in sources.splitlines() if "=" in line]
        if sorted(files) != sorted(contents):
            raise ValueError(f"incomplete payload for {driver}")
        contents[driver + ".inf"] = inf.replace("\n", "\r\n").encode("ascii")
        packages[driver] = contents
    args.package_dir.mkdir(parents=True)
    for driver, contents in packages.items():
        folder = args.package_dir / driver
        folder.mkdir()
        for name, data in contents.items():
            (folder / name).write_bytes(data)
    (args.package_dir / "source.json").write_text(json.dumps(source, indent=2) + "\n")
    print("Staged", version, "with user-mode files", source["user_mode"])


def build(args):
    dest = args.out.resolve()
    dest.mkdir(parents=True, exist_ok=True)
    tools = args.toolchain.resolve()
    wdk = tools / "microsoft.windows.wdk.arm64/c"
    sdk = tools / "microsoft.windows.sdk.cpp/c/Include" / VERSION
    km = wdk / "Include" / VERSION / "km"
    crt = next((tools / "msvc-crt-headers").rglob("excpt.h")).parent
    includes = [km, km / "crt", km.parent / "shared", sdk / "shared", sdk / "ucrt", sdk / "um", crt,
                wdk / "Include/wdf/kmdf/1.33", km / "spb/1.1"]
    roots = [{"type": "directory", "name": str(d), "contents": [
        {"type": "file", "name": str(f.relative_to(d)), "external-contents": str(f)}
        for f in d.rglob("*") if f.is_file()]} for d in includes]
    overlay = dest / "wdk.json"
    overlay.write_text(json.dumps({"version": 0, "case-sensitive": False, "roots": roots}))
    lib = wdk / "Lib" / VERSION / "km/ARM64"
    wdf = wdk / "Lib/wdf/kmdf/ARM64/1.33"
    flags = ["clang-cl", "--target=arm64-pc-windows-msvc", "/nologo", "/c", "/kernel", "/O2", "/Z7",
             "/GS", "/guard:cf", "/Gy", "/Zl", "/W4", "/WX", "/D_ARM64_", "/DWIN64", "/DWINVER=0x0A00",
             "/D_WIN32_WINNT=0x0A00", "/DMALI_SOC_MT6789=1", "/DMW_BUILD=" + str(args.build),
             "/clang:-Wno-invalid-token-paste", "/clang:-Wno-nonportable-include-path",
             "/clang:-Wno-ignored-attributes", "/clang:-Werror=incompatible-pointer-types",
             # WDK RTL_CONSTANT_STRING and C_ASSERT trigger these Clang diagnostics.
             "/clang:-Wno-sizeof-array-div", "/clang:-Wno-unused-local-typedef",
             "/clang:-ivfsoverlay", "/clang:" + str(overlay), "/Idrivers/common",
             *("/imsvc" + str(d) for d in includes)]
    for driver in ["maliwddm", "mtkvcu"]:
        src = ROOT / "drivers" / driver
        target = dest / driver
        target.mkdir(exist_ok=True)
        project = ET.parse(src / (driver + ".vcxproj"))
        sources = [(src / el.attrib["Include"].replace("\\", "/")).resolve()
                   for group in project.findall("{*}ItemGroup")
                   if group.get("Label") != "RockchipSources"
                   for el in group.findall("{*}ClCompile[@Include]")]
        assert sources and len(set(f.stem for f in sources)) == len(sources)
        objects = [target / (f.stem + ".obj") for f in sources]
        if driver == "maliwddm":
            counters(src, target)
            cache(src, target)
            opts = ["/Iinclude", "/I" + str(target)]
            extra = [target / "cache.obj", target / "pcw.res", lib / "displib.lib"]
            entry = "GsDriverEntry"
        else:
            opts = ["/Ivcodec/include", "/DKMDF_VERSION_MAJOR=1", "/DKMDF_VERSION_MINOR=33"]
            extra = [wdf / "wdfdriverentry.lib", wdf / "wdfldr.lib"]
            entry = "FxDriverEntry"
        with concurrent.futures.ThreadPoolExecutor(max_workers=5) as pool:
            list(pool.map(run, [flags + opts + [str(source), "/Fo" + str(obj)]
                                for source, obj in zip(sources, objects)]))
        image = target / (driver + ".sys")
        run(["lld-link", "/nologo", "/driver:wdm" if driver == "maliwddm" else "/driver",
             "/machine:arm64", "/subsystem:native,10.00", "/osversion:10.0", "/nodefaultlib",
             "/entry:" + entry, "/dynamicbase", "/nxcompat", "/guard:cf", "/tsaware:no", "/release", "/Brepro",
             "/opt:ref", "/opt:icf", "/map:" + str(image.with_suffix(".map")), "/out:" + str(image),
             "/debug", "/pdb:" + str(image.with_suffix(".pdb")), "/pdbaltpath:%_PDB%",
             *map(str, [*objects, *extra, lib / "ntoskrnl.lib", lib / "hal.lib",
                        lib / "libcntpr.lib", lib / "bufferoverflowfastfailk.lib"])])
        print(driver, len(sources), hashlib.sha256(image.read_bytes()).hexdigest(), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--toolchain", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--build", type=int, required=True, help="driver build number, higher than any installed one")
    parser.add_argument("--package-dir", type=Path, help="new destination for both driver folders and source.json")
    parser.add_argument("--mesa-bundle", type=Path, help="CI package with source.json, SHA256SUMS and maliwddm/")
    options = parser.parse_args()
    if bool(options.mesa_bundle) != bool(options.package_dir):
        parser.error("--package-dir and --mesa-bundle must be used together")
    if options.package_dir and options.package_dir.exists():
        parser.error("choose a new package directory")
    if not 0 < options.build < 65535:
        parser.error("invalid local driver build")
    build(options)
    if options.package_dir:
        package(options)
