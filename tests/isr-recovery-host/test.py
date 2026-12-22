#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Guard the DIRQL/PASSIVE recovery boundary in the compiled source tree.

The hardware state machine is exercised by malikm-host and fstate-host; this
check ensures a later edit cannot silently put the slow reset back in an ISR
or a synchronized TDR callback, or report a failed chain's fence before its
GPU is reset.
"""
from pathlib import Path
from threading import Event, Lock, Thread

root = Path(__file__).resolve().parents[2]
command = (root / 'drivers/maliwddm/command.c').read_text()
adapter = (root / 'drivers/maliwddm/adapter.c').read_text()
fstate = (root / 'drivers/maliwddm/fstate_mt6789.c').read_text()
gpu = (root / 'drivers/common/maligpu.c').read_text()


def body(source, head):
    """The function that starts with head, up to its closing brace."""
    assert source.count('\n' + head) == 1, head
    return source.split('\n' + head, 1)[1].split('\n}', 1)[0]


# The MT6789's GPU is only stopped at the interrupt's level, with work held
# first, and its reset asked for.
over = body(command, 'static void StartOver(')
assert (over.index('A->GpuHeld = TRUE;') < over.index('MkGpuStop(&A->Gpu)') < over.index('InterlockedExchange(&A->GpuRecover, 1)')
        < over.index('#else') < over.index('MkGpuBringup(&A->Gpu)')), 'MT6789 reset returned to the ISR'
for name in ('static BOOLEAN Reap(', 'static void FailHead(', 'static BOOLEAN SyncReset(', 'static BOOLEAN SyncStuck(', 'static void Kick('):
    assert 'MkGpuBringup' not in body(command, name) and 'MkGpuStop' not in body(command, name), name

# A failed chain's fence waits for that reset: the head stays, held, no
# preemption is answered over it, and only the release lets it go.
fail = body(command, 'static void FailHead(')
assert fail.index('s->Next = s->Count;') < fail.index('s->AfterReset = TRUE;') < fail.index('StartOver(A);')
reap = body(command, 'static BOOLEAN Reap(')
assert 'FailHead(A);' in reap and 'NotifyCompleted' not in reap + fail
assert '.AfterReset = A->GpuHeld;' in reap.split('if (!gpu->Ready) {', 1)[1].split('return TRUE;', 1)[0]
kick = body(command, 'static void Kick(')
hold = kick.split('if (A->GpuHeld && A->GpuUp && (s->Next < s->Count || s->AfterReset)) {', 1)[1].split('}', 1)[0]
assert 'held = s->AfterReset;' in hold and 'break;' in hold and kick.index(hold) < kick.index('NotifyCompleted(')
release = body(command, 'static BOOLEAN SyncRelease(')
assert release.index('a->GpuHeld = FALSE;') < release.index('.AfterReset = FALSE;') < release.index('Kick(a);')

# dxgkrnl's fences after a reset are set while the queue still says which.
reset = body(command, 'static BOOLEAN SyncReset(')
assert (reset.index('a->LastCompletedFence = a->LastSubmittedFence;') < reset.index('a->LastCompletedFence = a->Queue[a->QHead].FenceId;')
        < reset.index('a->QHead = a->QCount = 0;') < reset.index('StartOver(a);'))
for entry in ('MwResetFromTimeout', 'MwResetEngine'):
    text = body(command, f'NTSTATUS APIENTRY {entry}(')
    if entry == 'MwResetEngine':
        text = text.rsplit('a->TdrNode = Arg->NodeOrdinal;', 1)[1]
    assert (text.index('MwFsRecoveryBegin(a)') < text.index('MwSynchronize(a, SyncReset, a)') < text.index('MwCommandGpuRecover(a)')
            < text.index('MwFsRecoveryEnd(a)'))
assert 'MwCommandGpuRecover(a);' in fstate.split('static VOID Worker(', 1)[1].split('void MwFsInit(', 1)[0]
assert fstate.index('f->Recovering = TRUE;') < fstate.index('KeClearEvent(&f->RecoverIdle)')
assert fstate.index('f->Recovering = FALSE;') < fstate.index('KeSetEvent(&f->RecoverIdle')
assert fstate.count('LockReady(f);') >= 3  # worker, D3 and Stop
start = fstate.split('void MwFsStart(', 1)[1].split('void MwFsStop(', 1)[0]
assert 'PsCreateSystemThread' in start and 'if (f->Wanted)' not in start
assert 'MwFsRecoverWake(a);' in adapter.split('static VOID APIENTRY MwDpcRoutine(', 1)[1].split('/* ---- adapter information', 1)[0]
# A level the ISR would not claim is never unmasked (MkIsr wants Ready), and
# only a GPU that came up is.
irqs = body(gpu, 'static void IrqsOn(')
assert irqs.index('Gpu->Ready = TRUE;') < irqs.index('_INT_MASK')
bringup = body(gpu, 'BOOLEAN MkGpuBringup(')
assert 'IrqsOn(Gpu);' in bringup.split('if (ok) {', 1)[1].split('}', 1)[0] and bringup.count('IrqsOn') == 1
# The page-table flush under way ends before the reset; only a GPU that is up
# again is let go here (the rest is MwFsRecoveryEnd's).
recover = body(command, 'void MwCommandGpuRecover(')
assert (recover.index('if (MwFsStopping(A))') < recover.index('ExAcquireFastMutex(&A->MmuLock);') < recover.index('MkGpuBringup(&A->Gpu)')
        < recover.index('if (up)\n        MwCommandGpuRelease(A);'))
assert recover.count('MwCommandGpuRelease') == 1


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
