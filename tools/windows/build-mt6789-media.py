#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
import json
from pathlib import Path
import subprocess, sys
tool=Path(sys.argv[1]).resolve()
dst=Path(sys.argv[2]).resolve()
dst.mkdir(exist_ok=True,parents=True)
sdk=tool/"microsoft.windows.sdk.cpp/c/Include/10.0.26100.0"
lib=tool/"microsoft.windows.sdk.cpp.arm64/c/um/arm64"
ucrt=tool/"microsoft.windows.sdk.cpp.arm64/c/ucrt/arm64"
includes=[sdk/"shared", sdk/"um",sdk/"ucrt",sdk/"winrt",next((tool/"msvc-crt-headers").rglob("excpt.h")).parent]
overlay=dst/"sdk.json"
overlay.write_text(json.dumps({"version":0,"case-sensitive":False,"roots":[{"name":str(d),"type":"directory","contents":[{"name":str(p.relative_to(d)),"type":"file","external-contents":str(p)} for p in d.rglob("*") if p.is_file()]} for d in includes]}))
libs={p.stem.lower():p for p in lib.glob("*") if p.suffix.lower()==".lib"}
src=Path(__file__).resolve().parent/"mt6789-media.c"
obj=dst/"mt6789-media.obj"
exe=dst/"mt6789-media.exe"
subprocess.run(["clang-cl","--target=arm64-pc-windows-msvc","/nologo","/c","/O2","/GS","/Zl","/Gy","/W4","/WX",
                "/D_ARM64_","/D_WIN32_WINNT=0x0A00","/DWINVER=0x0A00","/clang:-Wno-nonportable-include-path",
                "/clang:-Wno-ignored-attributes","/clang:-ivfsoverlay","/clang:"+str(overlay),
                *["/imsvc"+str(d) for d in includes],str(src),"/Fo"+str(obj)],check=True)
subprocess.run(["lld-link","/nodefaultlib","/entry:mainCRTStartup","/machine:arm64","/subsystem:console,10.0",
                "/dynamicbase","/nxcompat","/opt:ref","/release","/Brepro","/out:"+str(exe),str(obj),
                *[str(libs[n]) for n in ("kernel32","shell32","ole32","uuid","dxguid","dxgi","d3d11","d3dcompiler","mfplat","mfreadwrite","mfuuid","bufferoverflowu")],
                str(ucrt/"ucrt.lib")],check=True)
print(exe)
