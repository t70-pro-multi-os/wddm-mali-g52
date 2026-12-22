# SPDX-License-Identifier: GPL-2.0
"""What verify-post.py and verify-start.py share: their arguments and report, the linked
driver, the WDK's own structure layouts and the firmware's compiled ACPI tables."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess

import pefile

ROOT = Path(__file__).resolve().parents[2]
FIXTURES = "Platforms/Teclast/t70proPkg"
DSDT = "Silicium-ACPI/Platforms/Teclast/t70pro/DSDT.asl"


def arguments(about, *more):
    """The command line: the build's output, the Mu-Silicium checkout, the image, the report and maybe a compiled DSDT;
    `more`, (name, options) of the test's own."""
    parser = argparse.ArgumentParser(description=about, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name in ("wdk", "mu", "image", "report", "dsdt"):
        parser.add_argument("--" + name, type=lambda p: Path(p).resolve(), required=name != "dsdt")
    for name, options in more:
        parser.add_argument(name, **options)
    args = parser.parse_args()
    assert args.image.read_bytes() == (args.wdk / "maliwddm/maliwddm.sys").read_bytes(), "not the image of this build"
    return args


def report(args, dsdt, about, status, cases):
    digest = {name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in (("sha256", args.image), ("dsdt_sha256", dsdt))}
    args.report.write_text(json.dumps(dict(status=status, cases=cases, scope=about, **digest), indent=2) + "\n")


def load(wdk):
    """The driver as linked by tools/build-mt6789-arm64.py and the addresses in its map."""
    pe = pefile.PE(str(wdk / "maliwddm/maliwddm.sys"))
    assert pe.FILE_HEADER.Machine == 0xAA64
    return pe, {name: int(va, 16) for name, va in re.findall(
        r"(?m)^ [a-fA-F0-9]{4}:\w+\s+(\w+)\s+([a-fA-F0-9]{16})\s",
        (wdk / "maliwddm/maliwddm.map").read_text())}


def header(wdk, name):
    """A header of the WDK the build used."""
    entries = json.loads((wdk / "wdk.json").read_bytes())["roots"]
    while entries:
        entry = entries.pop()
        if entry["name"].lower() == name and "external-contents" in entry:
            return Path(entry["external-contents"])
        entries += entry.get("contents", [])


def constants(wdk, tmp, values, headers=("maliwddm.h",), include=("include", "drivers/common", "drivers/maliwddm")):
    """Evaluate constant C expressions with the WDK of the build, through COFF data."""
    overlay = wdk / "wdk.json"
    inc = [entry["name"] for entry in json.loads(overlay.read_bytes())["roots"]]
    src, obj = tmp / "layout.c", tmp / "layout.obj"
    src.write_text("".join(f'#include "{h}"\n' for h in headers) + '#pragma section(".layout", read)\n'
                   '__declspec(allocate(".layout")) const unsigned __int64 values[] = {\n'
                   + ",\n".join(f"(unsigned __int64)({v})" for v in values.values()) + "};\n")
    subprocess.run(["clang-cl", "--target=arm64-pc-windows-msvc", "/nologo", "/kernel", "/c", "/Zl",
                    "/D_ARM64_", "/DWIN64", "/DWINVER=0x0A00", "/D_WIN32_WINNT=0x0A00",
                    "/DMALI_SOC_MT6789=1", "/clang:-Wno-invalid-token-paste",
                    "/clang:-Wno-nonportable-include-path", "/clang:-Wno-ignored-attributes",
                    "/clang:-ivfsoverlay", "/clang:" + str(overlay), *["/imsvc" + d for d in inc],
                    *["/I" + str(d) for d in include], str(src), "/Fo" + str(obj)],
                   cwd=ROOT, check=True)
    data = obj.read_bytes()
    count = struct.unpack_from("<H", data, 2)[0]
    sect, = [i for i in range(20, 20 + 40 * count, 40) if data[i:i+8] == b".layout\0"]
    size, start = struct.unpack_from("<II", data, sect + 16)
    assert size == 8 * len(values)
    return dict(zip(values, struct.unpack_from("<%dQ" % len(values), data, start)))


def aml(source, tmp):
    """Compile ASL as the firmware build does (tools_def.template: no flags but -p), to the same bytes."""
    prefix = tmp / source.stem
    subprocess.run(["iasl", "-p", str(prefix), source.name], cwd=source.parent,
                   capture_output=True, check=True)
    return prefix.with_suffix(".aml")


def evaluate(methods, *tables):
    """Run `methods` below \\_SB in order in one ACPICA session; None is a method without a result."""
    command = ";".join(r"evaluate \_SB." + name for name in methods)
    text = subprocess.check_output(["acpiexec", "-b", command, *map(str, tables)],
                                   stderr=subprocess.STDOUT, text=True)
    assert not re.search(r"\bAE_[A-Z_]+\b", text), text

    def value(group):
        kind = re.search(r"\[(Integer|Buffer)\]", group)
        if not kind:
            return None
        if kind[1] == "Integer":
            return int(re.search(r"\[Integer\] = ([0-9A-F]+)", group)[1], 16)
        data = bytes.fromhex("".join(re.findall(r"(?m)^.*?\b[0-9A-F]{4}: ((?:[0-9A-F]{2} )+)", group)))
        assert len(data) == int(re.search(r"\[Buffer\] Length ([0-9A-F]+)", group)[1], 16)
        return data
    groups = re.split(r"(?m)^Evaluating \\_SB\.", text)[1:]
    assert [g.split()[0] for g in groups] == [m.split()[0] for m in methods], text
    return [value(g) for g in groups]


def namespace(table, device):
    """Of \\_SB.<device>: its _HID, what can be evaluated without arguments (its methods, _CRS), and its operation
    regions in memory, {address: length}."""
    text = subprocess.check_output(["acpiexec", "-b", r"namespace \_SB." + device, str(table)], stderr=subprocess.STDOUT, text=True)
    return (re.search(r'(?m)^ 0  _HID String .* "(\w+)"', text)[1], re.findall(r"(?m)^ 0  (\w{4}) (?:Method +\S+ \w+ Args 0|Buffer) ", text),
            {int(at, 16): int(n, 16) for at, n in re.findall(r"\[SystemMemory\] Addr (\w+) Len (\w+)", text)})


def boot_frames(mu, dsdt, tmp):
    """The two orientations LK can hand over, as GPU0 reports them."""
    pkg = mu / FIXTURES
    fixture = aml(pkg / "Tests/DisplayAcpiTest.asl", tmp)
    edid = bytes.fromhex(subprocess.check_output(
        ["python3", "-I", "-B", str(pkg / "Tools/panel-edid.py")], text=True))
    for width, height in [(1400, 2240), (2240, 1400)]:
        *_, gpu, panel = evaluate(["DINI", f"DSET 6 {width}", f"DSET 7 {height}", f"DSET 8 {width * 4}",
                                   "GPU0.DFBI", "GPU0.EDID"], dsdt, fixture)
        assert panel == edid and len(panel) == 128
        assert struct.unpack_from("<III", gpu, 24) == (width, height, width * 4)
        yield gpu, panel
