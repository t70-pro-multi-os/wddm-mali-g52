# maliwddm's WDDM 2.x answers and one-shot fallback (drivers/maliwddm/wddm2plan.h)
# on the host, plus source checks that the driver takes them from there. `make run`.
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -std=gnu11 -Wall -Wextra -Werror
SRC = ../../drivers/maliwddm

wddm2-host: test.c $(SRC)/wddm2plan.h
	$(CC) $(CFLAGS) -o $@ test.c

# What the first 2.0 probe got wrong must not come back: our own context as
# dxgkrnl's physical adapter handle, a constant paging node, and the
# segment's count pass decided by the pointer.
lint:
	@! grep -n 'DxgkPhysicalAdapterHandle *= *(HANDLE)' $(SRC)/*.c || { echo "FAIL: PHYSICALADAPTERCAPS hands back our own context"; exit 1; }
	@grep -q 'DxgkPhysicalAdapterHandle = A->Dxgk.DeviceHandle' $(SRC)/wddm2x.c || { echo "FAIL: PHYSICALADAPTERCAPS does not hand back dxgkrnl's DeviceHandle"; exit 1; }
	@grep -q 'PagingNodeIndex = (WORD)p->PagingNode' $(SRC)/wddm2x.c || { echo "FAIL: PagingNodeIndex not from MwPlan"; exit 1; }
	@grep -q 'Mw2SegmentPass(out->NbSegment' $(SRC)/memory.c || { echo "FAIL: QUERYSEGMENT4 pass not from Mw2SegmentPass"; exit 1; }
	@grep -q 'Mw2BootDecide(&in, &out)' $(SRC)/version.c || { echo "FAIL: the fallback is not wddm2plan.h's"; exit 1; }
	@grep -q 'MwVersionConfirmCheck(A, stuck);' $(SRC)/probe.c || { echo "FAIL: the confirm is not the watchdog's"; exit 1; }
	@# A StartDevice that fails is no miss, and one that hangs is.
	@sed -n '/^static NTSTATUS APIENTRY MwStartDevice(/,/^}/p' $(SRC)/adapter.c | awk '/MwVersionStarting\(\);/{a=NR} /st = StartAdapter\(/{s=NR} /MwVersionStarted\(a, st\);/{e=NR} END{exit !(a && a < s && s < e)}' || { echo "FAIL: StartDevice is not armed before and judged after"; exit 1; }
	@# No DDI waits for the registry: MwLog and the journal leave their
	@# values to the watchdog's thread (probe.c, "what waits for the disk").
	@! sed -n '/^void MwLog(/,/^}/p' $(SRC)/adapter.c | grep -n 'Zw' || { echo "FAIL: MwLog writes the registry itself"; exit 1; }
	@! sed -n '/^static void BcPut(/,/^}/p;/^void MwBc(/,/^}/p;/^void MwDdiEnter(/,/^}/p;/^NTSTATUS MwDdiExit(/,/^}/p;/^void MwLogPut(/,/^}/p' $(SRC)/probe.c | grep -n 'Zw\|PutDword\|PutString\|WriteOut' || { echo "FAIL: a DDI writes the journal itself"; exit 1; }
	@grep -q 'Mw2PerNodeEntries(Info->OutputDataSize' $(SRC)/adapter.c || { echo "FAIL: QAI 10 not answered per node"; exit 1; }
	@grep -q 'if (MwPlan.PowerDdis) {' $(SRC)/adapter.c || { echo "FAIL: CalibrateGpuClock/SetStablePowerState not registered from MwPlan"; exit 1; }
	@grep -q 'init.DxgkDdiCalibrateGpuClock = T_CalibrateGpuClock' $(SRC)/adapter.c || { echo "FAIL: CalibrateGpuClock not registered"; exit 1; }
	@grep -q 'init.DxgkDdiSetStablePowerState = T_SetStablePowerState' $(SRC)/adapter.c || { echo "FAIL: SetStablePowerState not registered"; exit 1; }
	@grep -q 'MwAdapterStop(dev)' $(SRC)/display.c || { echo "FAIL: StopDeviceAndReleasePostDisplayOwnership does not stop the adapter"; exit 1; }
	@grep -q 'MwCommandStop(a);' $(SRC)/adapter.c || { echo "FAIL: RemoveDevice does not stop the copy thread"; exit 1; }
	@grep -q 'Mw2xRotationSupport(&upd.ContentTransformation.RotationSupport)' $(SRC)/display.c || { echo "FAIL: display.c paths without Offset0 at 2.x"; exit 1; }
	@grep -q 'Mw2xRotationSupport(&upd.ContentTransformation.RotationSupport)' $(SRC)/hpd.c || { echo "FAIL: hpd.c paths without Offset0 at 2.x"; exit 1; }
	@! grep -n 'DxgkCbGetHandleData(' $(SRC)/*.c | grep -v 'MwAllocFromHandle\|return (MW_ALLOCATION \*)A->Dxgk.DxgkCbGetHandleData' || { echo "FAIL: DxgkCbGetHandleData called outside MwAllocFromHandle"; exit 1; }
	@grep -q 'Mw2BudgetMode(MwWddm2Budget, MwWddm2LocalBudget)' $(SRC)/version.c || { echo "FAIL: the budget group is not Mw2BudgetMode's"; exit 1; }
	@# The cycle counter: a chain takes it in Kick and every end of a chain
	@# goes through ChainOff, which drops it.
	@sed -n '/^static void ChainOff(/,/^}/p' $(SRC)/command.c | awk '/MkCyclePut/{n++} END{exit n != 1}' || { echo "FAIL: ChainOff does not drop the cycle counter"; exit 1; }
	@awk '/Running = FALSE;/{n++} END{exit n != 1}' $(SRC)/command.c || { echo "FAIL: a chain ends without ChainOff"; exit 1; }
	@sed -n '/^static void Kick(/,/^}/p' $(SRC)/command.c | awk '/MW_CMD_CYCLE_COUNT/{f++} /MkCycleGet/{g++} END{exit !(f && g)}' || { echo "FAIL: Kick does not take the cycle counter"; exit 1; }
	@grep -q 'MW_CMD_CYCLE_COUNT) != MW_CMD_JOB' $(SRC)/command.c || { echo "FAIL: Render refuses MW_CMD_CYCLE_COUNT"; exit 1; }
	@grep -q 'd->Flags.LocalBudgetGroup = p->SegLocalBudget;' $(SRC)/memory.c || { echo "FAIL: QUERYSEGMENT4 local budget group not from MwPlan"; exit 1; }
	@! sed -n '/^NTSTATUS MwQuerySegment(/,/^}/p' $(SRC)/memory.c | grep -n 'BudgetGroup\|ApplicationTarget' || { echo "FAIL: the 1.3 segment (QUERYSEGMENT3) gained a budget flag"; exit 1; }
	@grep -q 'in.Default = Mw2DefaultFor(MwWddmRk3588);' $(SRC)/version.c || { echo "FAIL: version.c does not use the default version"; exit 1; }
	@grep -q 'level = FindLevel(Mw2Wanted(in.Want, in.Default));' $(SRC)/version.c || { echo "FAIL: the level is not the wanted version's"; exit 1; }
	@grep -q 'ParamWrite(L"WddmProbeFellBackBuild", (ULONG)MW_BUILD);' $(SRC)/version.c || { echo "FAIL: a fallback does not record its build (no sticky fallback)"; exit 1; }
	@grep -q 'in.FellBackBuild = ParamRead(L"WddmProbeFellBackBuild"' $(SRC)/version.c || { echo "FAIL: the sticky fallback is not read"; exit 1; }
	@grep -q 'Mw2JournalMax(in.Want' $(SRC)/version.c || { echo "FAIL: the journal is not capped by Mw2JournalMax"; exit 1; }
	@grep -q 'define MW_BC_SLOTS         MW2_JOURNAL_BOOTS' $(SRC)/probe.c || { echo "FAIL: journal boots not MW2_JOURNAL_BOOTS"; exit 1; }
	@# MW_ESCAPE_SYNC_BO: its allocations pinned, never a bare handle lookup,
	@# and no cache maintenance while MmuLock is held; an unmap drops a cached
	@# allocation's lines.
	@! sed -n '/^static void SyncBoOp(/,/^}/p;/^NTSTATUS MwEscapeSyncBo(/,/^}/p' $(SRC)/memory.c | grep -n 'MwAllocFromHandle' || { echo "FAIL: SYNC_BO uses an allocation it has not pinned"; exit 1; }
	@sed -n '/^static void SyncBoOp(/,/^}/p' $(SRC)/memory.c | awk '/ExAcquireFastMutex/{l=1} /ExReleaseFastMutex/{l=0} l && /MwDc/{bad=1} /MwAllocPinHandle/{pin=1} END{exit bad || !pin}' || { echo "FAIL: SYNC_BO cleans under MmuLock, or without a pin"; exit 1; }
	@sed -n '/case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT/,/^    default:/p' $(SRC)/memory.c | awk '/MwDcCleanInvalidate/{n++} END{exit n != 1}' || { echo "FAIL: UNMAP_APERTURE_SEGMENT leaves a cached allocation's lines"; exit 1; }
	@# Blt presents in queue order (present_calc.h): Kick decides the head with
	@# MwHeadNext, a present being carried out holds the preemption answer,
	@# and SubmitCommand carries one out itself only without the copy thread.
	@sed -n '/^static void Kick(/,/^}/p' $(SRC)/command.c | awk '/MwHeadNext\(/{n++} END{exit n != 1}' || { echo "FAIL: Kick does not decide the head with MwHeadNext"; exit 1; }
	@grep -q 'if (!A->Running && !held && A->PreemptPending)' $(SRC)/command.c || { echo "FAIL: a present being carried out does not hold the preemption answer"; exit 1; }
	@sed -n '/^NTSTATUS APIENTRY MwSubmitCommand(/,/^}/p' $(SRC)/command.c | awk '/MwPresentInOrder\(a\)/{p++} /DoPresent\(/{d++} END{exit !(p == 1 && d == 1)}' || { echo "FAIL: SubmitCommand carries out presents out of order"; exit 1; }
	@sed -n '/^static BOOLEAN SyncPresentEnd(/,/^}/p' $(SRC)/command.c | awk '/MwPresentEnd\(/{n++} END{exit n != 1}' || { echo "FAIL: the copy thread's end does not check the head (MwPresentEnd)"; exit 1; }
	@echo "lint: ok"

run: wddm2-host lint
	./wddm2-host

clean:
	rm -f wddm2-host
