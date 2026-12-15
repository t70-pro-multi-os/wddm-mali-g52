#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Guard the DIRQL/PASSIVE recovery boundary in the compiled source tree.

The hardware state machine is exercised by malikm-host and fstate-host; this
check ensures a later edit cannot silently put the slow reset back in an ISR
or a synchronized TDR callback.
"""
from pathlib import Path
from threading import Event, Lock, Thread

root = Path(__file__).resolve().parents[2]
command = (root / 'drivers/maliwddm/command.c').read_text()
adapter = (root / 'drivers/maliwddm/adapter.c').read_text()
fstate = (root / 'drivers/maliwddm/fstate_mt6789.c').read_text()
gpu = (root / 'drivers/common/maligpu.c').read_text()

reap = command.split('static BOOLEAN Reap(', 1)[1].split('BOOLEAN MwJobInterrupt(', 1)[0]
fault = reap.split('gpu->Resets++;', 1)[1].split('return TRUE;', 1)[0]
assert fault.index('MkGpuStop(gpu)') < fault.index('InterlockedExchange(&A->GpuRecover, 1)')
assert fault.index('#else') < fault.index('MkGpuBringup(gpu)'), 'MT6789 reset returned to the ISR'

reset = command.split('static BOOLEAN SyncReset(', 1)[1].split('NTSTATUS APIENTRY MwResetFromTimeout', 1)[0]
assert reset.index('MkGpuStop(&a->Gpu)') < reset.index('#else') < reset.index('MkGpuBringup(&a->Gpu)')
for entry in ('MwResetFromTimeout', 'MwResetEngine'):
    body = command.split(f'NTSTATUS APIENTRY {entry}(', 1)[1]
    if entry == 'MwResetEngine':
        body = body.split('NTSTATUS APIENTRY MwQueryEngineStatus', 1)[0]
        body = body.rsplit('a->TdrNode = Arg->NodeOrdinal;', 1)[1]
    else:
        body = body.split('NTSTATUS APIENTRY MwRestartFromTimeout', 1)[0]
    assert body.index('MwFsRecoveryBegin(a)') < body.index('Synchronize(a, SyncReset, a)')
    assert body.index('Synchronize(a, SyncReset, a)') < body.index('MwCommandGpuRecover(a)')
    assert body.index('MwCommandGpuRecover(a)') < body.index('MwFsRecoveryEnd(a)')
assert 'MwCommandGpuRecover(a);' in fstate.split('static VOID Worker(', 1)[1].split('void MwFsInit(', 1)[0]
assert fstate.index('f->Recovering = TRUE;') < fstate.index('KeClearEvent(&f->RecoverIdle)')
assert fstate.index('f->Recovering = FALSE;') < fstate.index('KeSetEvent(&f->RecoverIdle')
assert fstate.count('LockReady(f);') >= 3  # worker, D3 and Stop
start = fstate.split('void MwFsStart(', 1)[1].split('void MwFsStop(', 1)[0]
assert 'PsCreateSystemThread' in start and 'if (f->Wanted)' not in start
assert 'MwFsRecoverWake(a);' in adapter.split('static VOID APIENTRY MwDpcRoutine(', 1)[1].split('/* ---- adapter information', 1)[0]
assert 'Gpu->Ready = ok;' in gpu.split('BOOLEAN MkGpuBringup(', 1)[1].split('NTSTATUS MkGpuInit(', 1)[0]
recover = command.split('void MwCommandGpuRecover(', 1)[1].split('void MwCommandStop(', 1)[0]
assert recover.index('if (MwFsStopping(A))') < recover.index('MkGpuBringup(&A->Gpu)')


class Gate:
    """Thread model of LockReady/Begin/End/Stop with the same event rules."""
    def __init__(self):
        self.lock = Lock()
        self.idle = Event()
        self.idle.set()
        self.active = False
        self.stop = False
        self.max_active = 0
        self.inflight = 0

    def lock_ready(self):
        while True:
            self.lock.acquire()
            if not self.active:
                return
            self.lock.release()
            self.idle.wait()

    def begin(self):
        self.lock_ready()
        if self.stop:
            self.lock.release()
            return False
        self.active = True
        self.idle.clear()
        self.inflight += 1
        self.max_active = max(self.max_active, self.inflight)
        self.lock.release()
        return True

    def end(self):
        with self.lock:
            self.inflight -= 1
            self.active = False
            self.idle.set()

    def stop_gpu(self):
        self.stop = True
        self.lock_ready()
        assert not self.active and self.inflight == 0
        self.lock.release()


gate = Gate()
entered = Event()
release = Event()
second = Event()


def first_reset():
    assert gate.begin()
    entered.set()
    assert release.wait(2)
    gate.end()


def next_reset():
    assert entered.wait(2)
    if gate.begin():
        second.set()
        gate.end()


a = Thread(target=first_reset)
b = Thread(target=next_reset)
a.start()
b.start()
assert entered.wait(2) and not second.wait(0.02), 'a second reset ran under the first'
release.set()
a.join(2)
b.join(2)
assert not a.is_alive() and not b.is_alive() and gate.max_active == 1 and second.is_set()

gate = Gate()
assert gate.begin()
stopped = Event()
t = Thread(target=lambda: (gate.stop_gpu(), stopped.set()))
t.start()
assert not stopped.wait(0.02), 'Stop passed a running reset'
gate.end()
t.join(2)
assert stopped.is_set() and not gate.begin(), 'a reset started after Stop'

gate = Gate()
assert gate.begin()
d3 = Event()
t = Thread(target=lambda: (gate.lock_ready(), d3.set(), gate.lock.release()))
t.start()
assert not d3.wait(0.02), 'D3 changed power while reset was in progress'
gate.end()
t.join(2)
assert d3.is_set(), 'D3 did not resume after recovery finished'
print('ISR recovery boundary: fault and TDR reset at PASSIVE_LEVEL only')
