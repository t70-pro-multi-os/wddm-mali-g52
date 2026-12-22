#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run vcuhost.exe against the stock codec files in a Windows ARM64 VM.

The VM boots the WinPE image from the official Windows 11 ARM64 ISO in
QEMU's "virt" machine. A FAT32 disk carries the boot files, vcuhost.exe,
the files tools/stock-vcodec laid out, and a script that WinPE starts
instead of Setup. The script runs the host's checks, writes their logs to
the same disk and powers the VM off.

  winpe-check.py build   --iso WIN.iso --exe vcuhost.exe --stock DIR --work W
                         [--scm-controller scm-check.exe]
  winpe-check.py run     --work W [--accel hvf|kvm|tcg] [--timeout S]
  winpe-check.py results --work W

"build" and "results" need Linux with 7z, wimlib-imagex, sfdisk, mkfs.fat
and mtools; "run" needs only qemu-system-aarch64 and a UEFI build for it,
so it can run where hardware acceleration is (HVF on a Mac, KVM on an
AArch64 Linux machine), also on a share without file locks. The disk holds the stock files: it stays in the
work directory and is not to be shared. The build verifies the stock
files against the checked-in pins and records input hashes in inputs.json.

"results" exits 0 only if every check passed. To test the MtkVcodec service
against an absent driver, build scm-check.exe with the Makefile here and
pass it as --scm-controller. Use a disposable --work directory.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

TAG = 'VCUTEST.TAG'
OFFSET = 1 << 20
PINNED = Path(__file__).resolve().parents[3] / 'tools/stock-vcodec/pinned.json'

RUN_CMD = r'''@echo off
setlocal EnableExtensions EnableDelayedExpansion
wpeinit.exe
set "svc="
for /l %%R in (1,1,60) do if not defined svc (
    for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do if exist "%%D:\VCUTEST.TAG" set "svc=%%D:"
    if not defined svc ping.exe -n 2 127.0.0.1 >nul
)
if not defined svc goto :End
set "T=%svc%\VCUTEST"
set "OUT=%T%\Result"
mkdir "%OUT%" 2>nul
ver > "%OUT%\ver.txt"
"%T%\vcuhost.exe" --tpidr-test --log "%OUT%\tpidr.log"
echo tpidr !errorlevel! > "%OUT%\rc.txt"
"%T%\vcuhost.exe" --root "%T%\stock" --fake --load-only --strict --log "%OUT%\load.log"
echo load !errorlevel! >> "%OUT%\rc.txt"
"%T%\vcuhost.exe" --root "%T%\stock" --fake --query-cap --timeout-ms 20000 --log-level 3 --log "%OUT%\query-cap.log"
echo query-cap !errorlevel! >> "%OUT%\rc.txt"
echo end >> "%OUT%\rc.txt"
:End
wpeutil.exe shutdown
'''

WINPESHL = '[LaunchApps]\n%SYSTEMROOT%\\System32\\cmd.exe, /c %SYSTEMROOT%\\System32\\VcuTest.cmd\n'
CHECKS = ('tpidr', 'load', 'query-cap')
SCM_EXE = 'scm-check.exe'
# The probe's own service, then the app registered as Setup does it.
SCM_PASS = {'scm': 'RESULT SCM lifecycle passed', 'register': None, 'restart': 'RESULT SCM restart passed'}
SCM_CMD = r'''"%T%\scm-check.exe" > "%OUT%\scm.log" 2>&1
echo scm !errorlevel! >> "%OUT%\rc.txt"
set "APP=%ProgramFiles%\MtkVcodec"
xcopy.exe "%T%\stock" "%APP%\stock\" /e /q >nul
copy "%T%\vcuhost.exe" "%APP%\MtkVcodec.exe" >nul
"%APP%\MtkVcodec.exe" /register /quiet > "%OUT%\register.log" 2>&1
echo register !errorlevel! >> "%OUT%\rc.txt"
"%T%\scm-check.exe" > "%OUT%\restart.log" 2>&1
echo restart !errorlevel! >> "%OUT%\rc.txt"
copy "%APP%\vcuhost.log*" "%OUT%" >nul
'''
SESSIONS = {"h264": 1, "hevc": 2, "vp9": 5}


def session_commands():
    lines = []
    for name, codec in SESSIONS.items():
        lines.append(fr'"%T%\vcuhost.exe" --root "%T%\stock" --strict --fake --codec {codec} '
                     fr'--check-session --timeout-ms 20000 --log "%OUT%\{name}.log"')
        lines.append(fr'echo {name} !errorlevel! >> "%OUT%\rc.txt"')
    return "\n".join(lines) + "\n"


def crlf(text):
    return text.replace('\r\n', '\n').replace('\n', '\r\n').encode('ascii')


def run(*cmd, **kw):
    r = subprocess.run([str(c) for c in cmd], **kw)
    if r.returncode:
        sys.exit(f'{cmd[0]} failed ({r.returncode})')
    return r


def mtools_env():
    return dict(os.environ, MTOOLS_SKIP_CHECK='1')


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def verify_inputs(stock, exe, scm_controller=None):
    files = {}
    try:
        pinned = json.loads(PINNED.read_text(encoding='utf-8'))
        for entry in pinned['files']:
            name = entry['as']
            path = stock / name
            expected = entry['sha256']
            actual = sha256_file(path)
            if actual != expected:
                sys.exit(f'{path}: SHA-256 mismatch (expected {expected}, got {actual})')
            files[name] = actual
        inputs = {'stock': files, 'vcuhost_sha256': sha256_file(exe)}
        if scm_controller is not None:
            inputs['scm_controller_sha256'] = sha256_file(scm_controller)
        return inputs
    except (OSError, json.JSONDecodeError) as e:
        sys.exit(f'input preflight failed: {e}')


def build(a):
    stock = Path(a.stock)
    exe = Path(a.exe)
    scm = getattr(a, 'scm_controller', None)
    scm = Path(scm) if scm is not None else None
    inputs = verify_inputs(stock, exe, scm)

    work = Path(a.work)
    if work.exists():
        shutil.rmtree(work)
    iso_dir = work / 'iso'
    iso_dir.mkdir(parents=True)
    (work / 'inputs.json').write_text(json.dumps(inputs, indent=2) + '\n', encoding='utf-8')
    run('7z', 'x', '-y', f'-o{iso_dir}', a.iso, 'efi', 'boot', 'bootmgr.efi', 'sources/boot.wim',
        stdout=subprocess.DEVNULL)
    for rel in ('efi/boot/bootaa64.efi', 'efi/microsoft/boot/bcd', 'boot/boot.sdi', 'bootmgr.efi',
                'sources/boot.wim'):
        if not (iso_dir / rel).is_file():
            sys.exit(f'the ISO has no {rel}')

    # Index 2 is Setup's WinPE; winpeshl.ini replaces Setup with the script.
    wim = work / 'boot.wim'
    run('wimlib-imagex', 'export', iso_dir / 'sources/boot.wim', '2', wim, '--boot',
        stdout=subprocess.DEVNULL)
    (iso_dir / 'sources/boot.wim').unlink()
    (work / 'winpeshl.ini').write_bytes(crlf(WINPESHL))
    cmd = RUN_CMD
    if a.sessions:
        cmd = cmd.replace("echo end >>", session_commands() + "echo end >>")
    if scm is not None:
        cmd = cmd.replace("echo end >>", SCM_CMD + "echo end >>")
    (work / 'VcuTest.cmd').write_bytes(crlf(cmd))
    cmds = (f'add "{work / "winpeshl.ini"}" /Windows/System32/winpeshl.ini\n'
            f'add "{work / "VcuTest.cmd"}" /Windows/System32/VcuTest.cmd\n')
    run('wimlib-imagex', 'update', wim, '1', input=cmds.encode(), stdout=subprocess.DEVNULL)

    total = sum(f.stat().st_size for f in iso_dir.rglob('*') if f.is_file())
    total += wim.stat().st_size + exe.stat().st_size
    if scm is not None:
        total += scm.stat().st_size
    total += sum(f.stat().st_size for f in stock.rglob('*') if f.is_file())
    size_mib = max(512, (total >> 20) + 256)

    img = work / 'disk.img'
    with open(img, 'wb') as f:
        f.truncate(size_mib << 20)
    run('sfdisk', '-q', img, input=f'label: dos\nstart={OFFSET // 512}, type=c, bootable\n'.encode())
    run('mkfs.fat', '-F', '32', '-n', 'VCUTEST', f'--offset={OFFSET // 512}', img,
        str(((size_mib << 20) - OFFSET) // 1024), stdout=subprocess.DEVNULL)
    dst = f'{img}@@{OFFSET}'
    env = mtools_env()
    for rel in ('efi', 'boot'):
        run('mcopy', '-s', '-Q', '-i', dst, iso_dir / rel, '::/', env=env)
    run('mcopy', '-Q', '-i', dst, iso_dir / 'bootmgr.efi', '::/', env=env)
    run('mmd', '-i', dst, '::/sources', '::/VCUTEST', '::/VCUTEST/stock', env=env)
    run('mcopy', '-Q', '-i', dst, wim, '::/sources/boot.wim', env=env)
    (work / TAG).write_bytes(b'vcuhost check\r\n')
    run('mcopy', '-Q', '-i', dst, work / TAG, '::/', env=env)
    run('mcopy', '-Q', '-i', dst, exe, '::/VCUTEST/vcuhost.exe', env=env)
    if scm is not None:
        run('mcopy', '-Q', '-i', dst, scm, f'::/VCUTEST/{SCM_EXE}', env=env)
    run('mcopy', '-s', '-Q', '-i', dst, stock / 'vendor', '::/VCUTEST/stock/', env=env)
    shutil.rmtree(iso_dir)
    wim.unlink()
    print(f'built {img} ({size_mib} MiB)')


def firmware():
    qemu = shutil.which('qemu-system-aarch64')
    shares = [Path(qemu).resolve().parent.parent / 'share/qemu'] if qemu else []
    shares += [Path('/opt/homebrew/share/qemu'), Path('/usr/share/qemu')]
    pairs = [(Path('/usr/share/AAVMF/AAVMF_CODE.no-secboot.fd'), Path('/usr/share/AAVMF/AAVMF_VARS.fd')),
             (Path('/usr/share/AAVMF/AAVMF_CODE.fd'), Path('/usr/share/AAVMF/AAVMF_VARS.fd'))]
    pairs += [(s / 'edk2-aarch64-code.fd', None) for s in shares]
    for code, tmpl in pairs:
        if code.is_file():
            return code, tmpl if tmpl and tmpl.is_file() else None
    sys.exit('no UEFI build for qemu-system-aarch64')


def vm(a):
    work = Path(a.work)
    img = work / 'disk.img'
    if not img.is_file():
        sys.exit('run "build" first')
    accel = a.accel or ('hvf' if sys.platform == 'darwin' else 'kvm' if os.path.exists('/dev/kvm') else 'tcg')
    code, tmpl = firmware()
    vars_fd = work / 'vars.fd'
    if tmpl:
        shutil.copyfile(tmpl, vars_fd)
    else:
        with open(vars_fd, 'wb') as f:
            f.truncate(code.stat().st_size)
    cpu = 'host' if accel in ('hvf', 'kvm') else 'max,pauth-impdef=on'
    cmd = ['qemu-system-aarch64', '-M', 'virt,gic-version=3,acpi=on', '-accel', accel, '-cpu', cpu,
           '-m', '4096', '-smp', '4', '-nodefaults', '-nic', 'none', '-display', 'none',
           '-device', 'ramfb', '-device', 'qemu-xhci', '-device', 'usb-kbd',
           '-drive', f'if=pflash,unit=0,format=raw,readonly=on,file={code}',
           '-drive', f'if=pflash,unit=1,format=raw,file.locking=off,file={vars_fd}',
           '-drive', f'if=none,format=raw,id=d,file.locking=off,file={img}',
           '-device', 'nvme,drive=d,serial=VCUTEST,bootindex=1',
           '-serial', f'file:{work / "serial.log"}', '-monitor', 'none', '-no-reboot']
    t0 = time.monotonic()
    with open(work / 'qemu.log', 'w') as log:
        p = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)
        try:
            p.wait(timeout=a.timeout)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
            sys.exit(f'the VM did not power off in {a.timeout} s')
    print(f'VM ({accel}) powered off after {time.monotonic() - t0:.0f} s, qemu status {p.returncode}')


def results(a):
    work = Path(a.work)
    out = work / 'result'
    if out.exists():
        shutil.rmtree(out)
    r = subprocess.run(['mcopy', '-s', '-n', '-i', f'{work / "disk.img"}@@{OFFSET}', '::/VCUTEST/Result',
                        str(out)], env=mtools_env())
    if r.returncode or not (out / 'rc.txt').is_file():
        sys.exit('the VM wrote no results')
    rc = {}
    rc_lines = (out / 'rc.txt').read_text(errors='replace').splitlines()
    for line in rc_lines:
        parts = line.split()
        if len(parts) == 2:
            rc[parts[0]] = parts[1]
    ver = (out / 'ver.txt').read_text(errors='replace').strip() if (out / 'ver.txt').is_file() else '?'
    print(f'Windows: {ver}')
    ok = True
    script = (work / 'VcuTest.cmd').read_text()
    sessions = '--check-session' in script
    scm = SCM_EXE in script
    for c in (*CHECKS, *(SESSIONS if sessions else ()), *(SCM_PASS if scm else ())):
        log = out / f'{c}.log'
        lines = log.read_text(errors='replace').splitlines() if log.is_file() else []
        print(f'--- {c}: exit {rc.get(c, "missing")}')
        for line in lines:
            if 'RESULT' in line or ' F ' in line or 'crash' in line or c == 'register':
                print('   ', line)
        ok &= rc.get(c) == '0'
        if c in SESSIONS:
            marker = f"RESULT codec {SESSIONS[c]} INIT acknowledged, DEINIT 0, locks 0, IRQ waits 0"
            ok &= any(marker in line for line in lines)
        if SCM_PASS.get(c):
            ok &= SCM_PASS[c] in lines and any(line.strip() == 'end' for line in rc_lines)
        if c == 'restart':
            # What the ended run logged, kept over the start after it.
            old = out / 'vcuhost.log.old'
            ok &= old.is_file() and 'waiting for mtkvcu' in old.read_text(errors='replace')
    print('PASS' if ok else 'FAIL')
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    b = sub.add_parser('build')
    b.add_argument('--iso', required=True)
    b.add_argument('--exe', required=True)
    b.add_argument('--sessions', action='store_true', help='also require H.264, HEVC and VP9 session handshakes')
    b.add_argument('--scm-controller', metavar='EXE',
                   help='stage the ARM64 SCM lifecycle probe (make -C vcodec/tests/winpe)')
    b.add_argument('--stock', required=True)
    b.add_argument('--work', required=True)
    r = sub.add_parser('run')
    r.add_argument('--work', required=True)
    r.add_argument('--accel', choices=('hvf', 'kvm', 'tcg'))
    r.add_argument('--timeout', type=int, default=1800)
    s = sub.add_parser('results')
    s.add_argument('--work', required=True)
    a = ap.parse_args()
    if a.cmd == 'build':
        build(a)
    elif a.cmd == 'run':
        vm(a)
    else:
        sys.exit(results(a))


if __name__ == '__main__':
    main()
