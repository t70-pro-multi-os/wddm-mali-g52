// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789's Windows side (drivers/common/mt6789_host.c) on a kernel of
 * this file's: the record and the guard on a registry whose disk holds what
 * ZwFlushKey wrote, the power sequences through a lease like SPM0's
 * (Mu-Silicium MtkSpm, Spm.c) on the model of the SoC. One thread runs at a
 * time and the clock moves when something waits. A sequence can be cut short
 * at any access of the lease or of MFG_TOP, as a hang of the SoC does, and
 * the next start opened from the disk.
 */
#include <setjmp.h>
#include <stdlib.h>
#include "mt6789.h"             /* with its Windows side, which model.h leaves out */
#include "model.h"
#include "check.h"

/* ---- the kernel ---- */

#define TICK            156250ull       /* the clock's, 100 ns */
#define FLUSH           830000ull       /* a ZwFlushKey: 83 ms, the tablet's median */

typedef struct { WCHAR Name[32]; ULONG Type, Len; UCHAR Data[MT_REC_BYTES]; } VALUE;
struct _IO_WORKITEM { int Queued; IO_WORKITEM_ROUTINE_EX *Routine; PVOID Context; };
struct _EX_TIMER { int Set; };
struct _DEVICE_OBJECT { int Refs; };
struct _FILE_OBJECT { int Refs; };

static struct _KTHREAD Caller = {"the caller"}, Other = {"another thread"}, Pool = {"the work item's"};

static struct {
    PKTHREAD Me;
    KIRQL Irql;
    ULONG64 Now;                                /* 100 ns */
    VALUE Live[6], Disk[6];                     /* SYSTEM, the device's key and Parameters alike */
    BOOLEAN NoKey;                              /* the service has no Parameters key */
    int Keys, Blocks, Maps, Timers;             /* open handles, pool, mappings, timers */
    int PoolFailAt;
    PIO_WORKITEM Queue;
    unsigned Sets, Flushes, Mine, Inside;       /* writes, flushes; of both, the caller's, inside the lease */
    ULONG StallMax;
    unsigned Waits;
    unsigned Accesses, HangAt, MeanwhileAt;     /* of the lease and MFG_TOP */
    void (*Meanwhile)(void), (*InFlush)(void);
    jmp_buf Hang;
} Nt;

static ULONG TopPage[MT_MFGTOP_SIZE / 4];

/* SPM0. */
static struct {
    unsigned Paths;                             /* devices with its interface */
    USHORT Offers;                              /* the interface version it has */
    BOOLEAN Short, Pends;                       /* a function missing; the query completes later */
    NTSTATUS AcquireStatus, EnterStatus;        /* the next one's */
    int Refs;
    struct _DEVICE_OBJECT Device;
    struct _FILE_OBJECT File;
    ULONGLONG Token;
    PKTHREAD Entered;
    BOOLEAN Poisoned;
    MT_IO Soc;
} Spm;

static MT_REC R;
static MT_HOST H;

KIRQL KeGetCurrentIrql(void) { return Nt.Irql; }
PKTHREAD KeGetCurrentThread(void) { return Nt.Me; }
LONG KeSetPriorityThread(PKTHREAD T, LONG Priority) { (void)T; return Priority; }
ULONGLONG KeQueryInterruptTime(void) { return Nt.Now / TICK * TICK; }
ULONGLONG KeQueryInterruptTimePrecise(PULONG64 Qpc) { return *Qpc = Nt.Now; }

LARGE_INTEGER KeQueryPerformanceCounter(PLARGE_INTEGER Hz)
{
    LARGE_INTEGER t = {(LONGLONG)Nt.Now};

    if (Hz != NULL)
        Hz->QuadPart = 10000000;
    return t;
}

static void Pass(ULONG64 Time)
{
    Nt.Now += Time;
    Soc.Us += Time / 10;
}

VOID KeStallExecutionProcessor(ULONG Us)
{
    if (Us > Nt.StallMax)
        Nt.StallMax = Us;
    Pass(Us * 10ull);
}

/* Over at a tick, and counted from the last one: so up to a tick longer or
 * shorter than asked. */
NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval)
{
    ULONG64 due = KeQueryInterruptTime() + (ULONG64)-Interval->QuadPart;

    (void)Mode;
    CHECK(Nt.Irql == PASSIVE_LEVEL && !Alertable && Interval->QuadPart < 0, "a wait at IRQL %u", Nt.Irql);
    Nt.Waits++;
    due = (due + TICK - 1) / TICK * TICK;
    if (due > Nt.Now)
        Pass(due - Nt.Now);
    return STATUS_SUCCESS;
}

VOID KeInitializeMutex(PKMUTEX M, ULONG Level) { (void)Level; M->Type = MutexObject; M->Signal = 0; M->Owner = NULL; }
VOID KeInitializeEvent(PKEVENT E, int Type, BOOLEAN State) { E->Type = Type; E->Signal = State; }
LONG KeSetEvent(PKEVENT E, LONG Increment, BOOLEAN Wait) { (void)Increment; (void)Wait; return E->Signal++; }

LONG KeReleaseMutex(PKMUTEX M, BOOLEAN Wait)
{
    (void)Wait;
    CHECK(M->Owner == Nt.Me && M->Signal > 0, "a mutex let go by %s", Nt.Me->Name);
    if (--M->Signal == 0)
        M->Owner = NULL;
    return 0;
}

NTSTATUS KeWaitForSingleObject(PVOID Object, int Reason, int Mode, BOOLEAN Alertable, PLARGE_INTEGER Timeout)
{
    PKMUTEX m = (PKMUTEX)Object;

    (void)Reason; (void)Mode; (void)Alertable; (void)Timeout;
    CHECK(Nt.Irql == PASSIVE_LEVEL, "a wait at IRQL %u", Nt.Irql);
    if (m->Type == MutexObject ? m->Owner != NULL && m->Owner != Nt.Me : m->Signal == 0) {
        CHECK(0, "%s waits for ever", Nt.Me->Name);
        exit(1);
    }
    if (m->Type == MutexObject) {
        m->Owner = Nt.Me;
        m->Signal++;
    } else if (m->Type == SynchronizationEvent) {
        m->Signal = 0;
    }
    return STATUS_SUCCESS;
}

/* The work queue's threads: what is queued now, and what that queues. */
static void RunWork(void)
{
    PKTHREAD me = Nt.Me;
    KIRQL irql = Nt.Irql;
    int n = 0;

    while (Nt.Queue != NULL && ++n < 10) {
        PIO_WORKITEM w = Nt.Queue;
        Nt.Queue = NULL;
        w->Queued = 0;
        Nt.Me = &Pool;
        Nt.Irql = PASSIVE_LEVEL;
        w->Routine(NULL, w->Context, w);
    }
    Nt.Me = me;
    Nt.Irql = irql;
    CHECK(n < 10, "a work item that queues itself for ever");
}

ULONG IoSizeofWorkItem(void) { return sizeof(struct _IO_WORKITEM); }
VOID IoInitializeWorkItem(PVOID IoObject, PIO_WORKITEM Item) { (void)IoObject; memset(Item, 0, sizeof(*Item)); }
VOID IoUninitializeWorkItem(PIO_WORKITEM Item) { CHECK(!Item->Queued, "a queued work item done away with"); }

VOID IoQueueWorkItemEx(PIO_WORKITEM Item, IO_WORKITEM_ROUTINE_EX *Routine, int Queue, PVOID Context)
{
    (void)Queue;
    CHECK(Nt.Irql <= DISPATCH_LEVEL && !Item->Queued && Nt.Queue == NULL, "a work item queued twice");
    Item->Queued = 1;
    Item->Routine = Routine;
    Item->Context = Context;
    Nt.Queue = Item;
}

VOID ExInitializeRundownProtection(EX_RUNDOWN_REF *X) { X->Count = X->Down = 0; }
VOID ExReleaseRundownProtection(EX_RUNDOWN_REF *X) { CHECK(X->Count > 0, "run-down let go twice"); X->Count--; }

BOOLEAN ExAcquireRundownProtection(EX_RUNDOWN_REF *X)
{
    if (X->Down)
        return FALSE;
    X->Count++;
    return TRUE;
}

VOID ExWaitForRundownProtectionRelease(EX_RUNDOWN_REF *X)
{
    X->Down = 1;
    if (X->Count > 0)
        RunWork();
    CHECK(X->Count == 0, "run-down waits for ever");
}

PVOID ExAllocatePool2(ULONG Flags, SIZE_T Bytes, ULONG Tag)
{
    (void)Flags; (void)Tag;
    if (Nt.PoolFailAt != 0 && --Nt.PoolFailAt == 0)
        return NULL;
    Nt.Blocks++;
    return calloc(1, Bytes);
}

VOID ExFreePool(PVOID P) { Nt.Blocks--; free(P); }
VOID ExFreePoolWithTag(PVOID P, ULONG Tag) { (void)Tag; ExFreePool(P); }

/* An access that can hang the SoC. */
static void Access(void)
{
    CHECK(Nt.Irql == PASSIVE_LEVEL, "the lease at IRQL %u", Nt.Irql);
    Nt.Accesses++;
    if (Nt.Accesses == Nt.HangAt)
        longjmp(Nt.Hang, 1);
    if (Nt.Accesses == Nt.MeanwhileAt)
        Nt.Meanwhile();
}

PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Pa, SIZE_T Bytes, ULONG Protect)
{
    CHECK(Pa.QuadPart == MT_MFGTOP_PA && Bytes == MT_MFGTOP_SIZE && Protect == (PAGE_READWRITE | PAGE_NOCACHE),
          "mapped 0x%llx", (unsigned long long)Pa.QuadPart);
    Nt.Maps++;
    return TopPage;
}

VOID MmUnmapIoSpace(PVOID Va, SIZE_T Bytes) { (void)Bytes; CHECK(Va == TopPage, "unmapped"); Nt.Maps--; }

ULONG READ_REGISTER_ULONG(volatile ULONG *P)
{
    ULONG v = 0;

    Access();
    (void)Spm.Soc.Rd(Spm.Soc.Ctx, MT_R_MFGTOP, (ULONG)(P - TopPage) * 4, &v);
    return v;
}

VOID WRITE_REGISTER_ULONG(volatile ULONG *P, ULONG V)
{
    Access();
    (void)Spm.Soc.Wr(Spm.Soc.Ctx, MT_R_MFGTOP, (ULONG)(P - TopPage) * 4, V);
}

/* DVFS's worker is dvfs.c's to stand in for: here there is no thread. */
static struct _EX_TIMER Timer;
static PVOID ThreadType;
PVOID *PsThreadType = &ThreadType;
PEX_TIMER ExAllocateTimer(EXT_CALLBACK *Callback, PVOID Context, ULONG Attributes)
{
    (void)Callback; (void)Context; (void)Attributes;
    Nt.Timers++;
    return &Timer;
}
VOID ExInitializeSetTimerParameters(EXT_SET_PARAMETERS *P) { (void)P; }
BOOLEAN ExSetTimer(PEX_TIMER T, LONGLONG Due, LONGLONG Period, EXT_SET_PARAMETERS *P)
{
    (void)Due; (void)Period; (void)P;
    T->Set = 1;
    return FALSE;
}
BOOLEAN ExCancelTimer(PEX_TIMER T, PVOID P) { (void)P; T->Set = 0; return TRUE; }
BOOLEAN ExDeleteTimer(PEX_TIMER T, BOOLEAN Cancel, BOOLEAN Wait, PVOID P)
{
    (void)T; (void)Cancel; (void)Wait; (void)P;
    Nt.Timers--;
    return TRUE;
}
NTSTATUS PsCreateSystemThread(HANDLE *T, ULONG Access, OBJECT_ATTRIBUTES *Oa, HANDLE Process, PVOID ClientId,
                              KSTART_ROUTINE *Start, PVOID Context)
{
    (void)T; (void)Access; (void)Oa; (void)Process; (void)ClientId; (void)Start; (void)Context;
    return STATUS_INSUFFICIENT_RESOURCES;
}
NTSTATUS PsTerminateSystemThread(NTSTATUS Status) { return Status; }
NTSTATUS ObReferenceObjectByHandle(HANDLE T, ULONG Access, PVOID Type, int Mode, PVOID *Object, PVOID Info)
{
    (void)T; (void)Access; (void)Type; (void)Mode; (void)Object; (void)Info;
    return STATUS_UNSUCCESSFUL;
}

/* ---- its registry ---- */

static HANDLE const DeviceKey = &Nt.Live, ParamsKey = &Nt.Disk;

VOID RtlInitUnicodeString(PUNICODE_STRING S, PCWSTR Text)
{
    S->Buffer = (PWSTR)Text;
    S->Length = (USHORT)(wcslen(Text) * sizeof(WCHAR));
    S->MaximumLength = (USHORT)(S->Length + sizeof(WCHAR));
}

static VALUE *Value(VALUE *Hive, PCWSTR Name, BOOLEAN Make)
{
    VALUE *none = NULL;

    for (int i = 0; i < (int)ARRAYSIZE(Nt.Live); i++) {
        if (Hive[i].Len != 0 && !wcscmp(Hive[i].Name, Name))
            return &Hive[i];
        if (Hive[i].Len == 0 && none == NULL)
            none = &Hive[i];
    }
    if (!Make)
        return NULL;
    wcscpy(none->Name, Name);
    return none;
}

static void ToDisk(void)
{
    for (int i = 0; i < (int)ARRAYSIZE(Nt.Live); i++)
        memcpy(&Nt.Disk[i], &Nt.Live[i], offsetof(VALUE, Data) + Nt.Live[i].Len);
}

/* A write or a flush: nobody's inside the lease but a trial's. */
static void Wrote(unsigned *Count)
{
    CHECK(Nt.Irql == PASSIVE_LEVEL && Nt.Keys > 0, "the registry at IRQL %u", Nt.Irql);
    ++*Count;
    Nt.Mine += Nt.Me == &Caller;
    Nt.Inside += Spm.Entered != NULL;
}

static NTSTATUS Opened(HANDLE *Key, HANDLE K)
{
    CHECK(Nt.Irql == PASSIVE_LEVEL, "a key opened at IRQL %u", Nt.Irql);
    *Key = K;
    Nt.Keys++;
    return STATUS_SUCCESS;
}

NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT Pdo, ULONG Type, ULONG Access, HANDLE *Key)
{
    (void)Pdo; (void)Access;
    CHECK(Type == PLUGPLAY_REGKEY_DEVICE, "key type %u", Type);
    return Opened(Key, DeviceKey);
}

NTSTATUS ZwOpenKey(HANDLE *Key, ULONG Access, OBJECT_ATTRIBUTES *Oa)
{
    (void)Access; (void)Oa;
    return Nt.NoKey ? STATUS_OBJECT_NAME_NOT_FOUND : Opened(Key, ParamsKey);
}

NTSTATUS ZwClose(HANDLE K) { CHECK(K == DeviceKey || K == ParamsKey, "closed"); Nt.Keys--; return STATUS_SUCCESS; }

NTSTATUS ZwQueryValueKey(HANDLE Key, PUNICODE_STRING Name, int Class, PVOID Info, ULONG Len, PULONG Got)
{
    PKEY_VALUE_PARTIAL_INFORMATION i = (PKEY_VALUE_PARTIAL_INFORMATION)Info;
    const VALUE *v = Value(Nt.Live, Name->Buffer, FALSE);

    CHECK((Key == DeviceKey) == !wcscmp(Name->Buffer, MT_REC_VALUE) && Class == KeyValuePartialInformation,
          "%ls read from the other key", Name->Buffer);
    if (v == NULL)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    *Got = (ULONG)FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + v->Len;
    if (Len < *Got)
        return (NTSTATUS)0x80000005;            /* STATUS_BUFFER_OVERFLOW */
    i->Type = v->Type;
    i->DataLength = v->Len;
    memcpy(i->Data, v->Data, v->Len);
    return STATUS_SUCCESS;
}

NTSTATUS ZwSetValueKey(HANDLE Key, PUNICODE_STRING Name, ULONG Title, ULONG Type, PVOID Data, ULONG Len)
{
    VALUE *v = Value(Nt.Live, Name->Buffer, TRUE);

    (void)Title;
    CHECK((Key == DeviceKey) == !wcscmp(Name->Buffer, MT_REC_VALUE), "%ls written to the other key", Name->Buffer);
    Wrote(&Nt.Sets);
    v->Type = Type;
    v->Len = Len;
    memcpy(v->Data, Data, Len);
    return STATUS_SUCCESS;
}

NTSTATUS ZwDeleteValueKey(HANDLE Key, PUNICODE_STRING Name)
{
    VALUE *v = Value(Nt.Live, Name->Buffer, FALSE);

    CHECK(Key == ParamsKey, "%ls deleted", Name->Buffer);
    if (v == NULL)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    v->Len = 0;
    return STATUS_SUCCESS;
}

NTSTATUS ZwFlushKey(HANDLE Key)
{
    void (*f)(void) = Nt.InFlush;

    (void)Key;
    Wrote(&Nt.Flushes);
    Pass(FLUSH);
    ToDisk();
    Nt.InFlush = NULL;
    if (f != NULL)
        f();
    return STATUS_SUCCESS;
}

static void SetDword(PCWSTR Name, ULONG V)
{
    VALUE *v = Value(Nt.Live, Name, TRUE);

    v->Type = REG_DWORD;
    v->Len = sizeof(V);
    memcpy(v->Data, &V, sizeof(V));
    ToDisk();
}

/* On the disk; -1 not there. */
static long long Dword(PCWSTR Name)
{
    const VALUE *v = Value(Nt.Disk, Name, FALSE);
    ULONG d;

    if (v == NULL || v->Type != REG_DWORD || v->Len != sizeof(d))
        return -1;
    memcpy(&d, v->Data, sizeof(d));
    return d;
}

/* ---- SPM0's MFG lease ---- */

static VOID SRef(PVOID Ctx) { (void)Ctx; Spm.Refs++; }
static VOID SDeref(PVOID Ctx) { (void)Ctx; Spm.Refs--; }

static NTSTATUS SAcquire(PVOID Ctx, PULONGLONG Token)
{
    (void)Ctx;
    if (!NT_SUCCESS(Spm.AcquireStatus))
        return Spm.AcquireStatus;
    CHECK(Spm.Token == 0, "acquired twice");
    *Token = Spm.Token = 7;
    return STATUS_SUCCESS;
}

static NTSTATUS SEnter(PVOID Ctx, ULONGLONG Token)
{
    NTSTATUS st = Spm.EnterStatus;

    (void)Ctx;
    Access();
    Spm.EnterStatus = STATUS_SUCCESS;
    if (!NT_SUCCESS(st))
        return st;
    CHECK(Token == Spm.Token && Spm.Entered == NULL && !Spm.Poisoned, "entered by %s", Nt.Me->Name);
    Spm.Entered = Nt.Me;
    return STATUS_SUCCESS;
}

static void SInside(ULONGLONG Token)
{
    Access();
    CHECK(Token == Spm.Token && Spm.Entered == Nt.Me, "an access by %s outside Enter and Leave", Nt.Me->Name);
}

static NTSTATUS SRead(PVOID Ctx, ULONGLONG Token, MTK_MFG_POWER_REGION Region, ULONG Offset, PULONG V)
{
    (void)Ctx;
    SInside(Token);
    return Spm.Soc.Rd(Spm.Soc.Ctx, Region, Offset, V);
}

static NTSTATUS SWrite(PVOID Ctx, ULONGLONG Token, MTK_MFG_POWER_REGION Region, ULONG Offset, ULONG V)
{
    (void)Ctx;
    SInside(Token);
    return Spm.Soc.Wr(Spm.Soc.Ctx, Region, Offset, V);
}

static NTSTATUS SPmicRead(PVOID Ctx, ULONGLONG Token, ULONG Address, PUSHORT V)
{
    (void)Ctx;
    SInside(Token);
    return Spm.Soc.PmicRd(Spm.Soc.Ctx, Address, V);
}

static NTSTATUS SPmicWrite(PVOID Ctx, ULONGLONG Token, ULONG Address, USHORT V)
{
    (void)Ctx;
    SInside(Token);
    return Spm.Soc.PmicWr(Spm.Soc.Ctx, Address, V);
}

static VOID SLeave(PVOID Ctx, ULONGLONG Token, BOOLEAN Quarantine)
{
    (void)Ctx;
    SInside(Token);
    Spm.Entered = NULL;
    Spm.Poisoned |= Quarantine;
}

static NTSTATUS SRelease(PVOID Ctx, ULONGLONG Token)
{
    (void)Ctx;
    CHECK(Token == Spm.Token && Spm.Entered == NULL && !Spm.Poisoned, "released");
    Spm.Token = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS SHop(PVOID Ctx, ULONGLONG Token, ULONG Pcw)
{
    (void)Ctx;
    SInside(Token);
    return Spm.Soc.Hop(Spm.Soc.Ctx, Pcw);
}

static struct { IRP Irp; IO_STACK_LOCATION Next; PKEVENT Done; IO_STATUS_BLOCK *Iosb; } Query;

NTSTATUS IoGetDeviceInterfaces(const GUID *Class, PDEVICE_OBJECT Pdo, ULONG Flags, PWSTR *List)
{
    (void)Pdo; (void)Flags;
    CHECK(!memcmp(Class, &GUID_DEVINTERFACE_MTK_MFG_POWER, sizeof(*Class)), "another class");
    *List = (PWSTR)ExAllocatePool2(POOL_FLAG_PAGED, (Spm.Paths * 8 + 1) * sizeof(WCHAR), 0);
    for (unsigned i = 0; i < Spm.Paths; i++)
        wcscpy(*List + i * 8, L"\\??\\sp0");
    return STATUS_SUCCESS;
}

NTSTATUS IoGetDeviceObjectPointer(PUNICODE_STRING Name, ULONG Access, PFILE_OBJECT *File, PDEVICE_OBJECT *Device)
{
    (void)Access;
    CHECK(!wcscmp(Name->Buffer, L"\\??\\sp0"), "%ls opened", Name->Buffer);
    Spm.File.Refs++;
    *File = &Spm.File;
    *Device = &Spm.Device;
    return STATUS_SUCCESS;
}

PDEVICE_OBJECT IoGetAttachedDeviceReference(PDEVICE_OBJECT Device) { Device->Refs++; return Device; }

VOID ObDereferenceObject(PVOID Object)
{
    int *refs = Object == &Spm.File ? &Spm.File.Refs : &Spm.Device.Refs;

    CHECK(*refs > 0, "an object let go twice");
    --*refs;
}

PIRP IoBuildSynchronousFsdRequest(ULONG Major, PDEVICE_OBJECT Device, PVOID Buf, ULONG Len, PLARGE_INTEGER Off,
                                  PKEVENT Done, IO_STATUS_BLOCK *Iosb)
{
    (void)Device; (void)Buf; (void)Len; (void)Off;
    CHECK(Major == IRP_MJ_PNP, "IRP 0x%x", Major);
    memset(&Query, 0, sizeof(Query));
    Query.Done = Done;
    Query.Iosb = Iosb;
    return &Query.Irp;
}

PIO_STACK_LOCATION IoGetNextIrpStackLocation(PIRP Irp) { (void)Irp; return &Query.Next; }

NTSTATUS IoCallDriver(PDEVICE_OBJECT Device, PIRP Irp)
{
    static const MTK_MFG_POWER_INTERFACE v1 = {{0, 0, &Spm, SRef, SDeref}, SAcquire, SEnter, SRead, SWrite,
                                               SPmicRead, SPmicWrite, SLeave, SRelease};
    const BOOLEAN two = !memcmp(Query.Next.Parameters.QueryInterface.InterfaceType, &GUID_MTK_MFG_POWER_INTERFACE_V2,
                                sizeof(GUID));
    MTK_MFG_POWER_INTERFACE_V2 *to = (MTK_MFG_POWER_INTERFACE_V2 *)Query.Next.Parameters.QueryInterface.Interface;
    const USHORT size = two ? sizeof(*to) : sizeof(to->V1);
    NTSTATUS st = Irp->IoStatus.Status;

    CHECK(Device == &Spm.Device && st == STATUS_NOT_SUPPORTED && Query.Next.MinorFunction == IRP_MN_QUERY_INTERFACE &&
          Query.Next.Parameters.QueryInterface.Size == size &&
          Query.Next.Parameters.QueryInterface.Version == (two ? 2 : 1), "the query");
    if (Spm.Offers >= (two ? 2 : 1)) {
        to->V1 = v1;
        to->V1.Header.Size = size;
        to->V1.Header.Version = two ? 2 : 1;
        if (Spm.Short)
            to->V1.Release = NULL;
        if (two)
            to->MfgPllHop = SHop;
        SRef(&Spm);
        st = STATUS_SUCCESS;
    }
    Query.Iosb->Status = st;
    KeSetEvent(Query.Done, IO_NO_INCREMENT, FALSE);
    return Spm.Pends ? STATUS_PENDING : st;
}

/* ---- the tests ---- */

#define BUILD   94u

static const PHYSICAL_ADDRESS TopPa = {MT_MFGTOP_PA};

/* A cold boot with an empty registry; Boot leaves both hives alone. */
static void Fresh(int State)
{
    memset(&Nt, 0, sizeof(Nt));
    Nt.Me = &Caller;
    Nt.Now = 700 * TICK;
    memset(&Spm, 0, sizeof(Spm));
    Spm.Paths = 1;
    Spm.Offers = 1;
    SocIo(&Spm.Soc);
    SocReset(State);
}

/* The machine off and on again: what the disk has is all there is. */
static void Boot(void)
{
    Nt.Me = &Caller;
    Nt.Irql = PASSIVE_LEVEL;
    Nt.Queue = NULL;
    Nt.Keys = 0;
    memcpy(Nt.Live, Nt.Disk, sizeof(Nt.Live));
    Spm.Entered = NULL;
    Spm.Token = 0;
}

/* The watchdog's reset: what only the memory had is gone. */
static void Reset(void)
{
    ExFreePool(R.Buf);
    ExFreePool(R.Copy);
    ExFreePool(R.Item);
    Boot();
}

/* As maliwddm's start: the record, START with the build, the guard. */
static NTSTATUS Open(ULONG Build)
{
    static WCHAR path[] = L"\\Registry\\Machine\\...\\Parameters";
    UNICODE_STRING params = RTL_CONSTANT_STRING(path);

    MtRecOpen(&R, NULL, NULL, 'W');
    R.Build = Build;
    MtRecPut(&R, MT_STEP_START, STATUS_SUCCESS, Build, 0, 0, 0);
    return MtGuardStart(&R, &params);
}

static const MT_REC_ENTRY *Entry(const UCHAR *Ring, ULONG Seq)
{
    return (const MT_REC_ENTRY *)(Ring + sizeof(MT_REC_HEADER)) + (Seq - 1) % MT_REC_CAPACITY;
}

static ULONG Newest(const UCHAR *Ring) { return (ULONG)((const MT_REC_HEADER *)Ring)->Next; }

/* The newest entry of Step in the ring in memory. */
static const MT_REC_ENTRY *Last(ULONG Step)
{
    for (ULONG s = Newest(R.Buf); s > 0; s--)
        if (Entry(R.Buf, s)->Step == Step)
            return Entry(R.Buf, s);
    return NULL;
}

/* The ring in the registry, or on its disk, is the one in memory. */
static int Same(VALUE *Hive)
{
    const VALUE *v = Value(Hive, MT_REC_VALUE, FALSE);

    return v != NULL && v->Len == MT_REC_BYTES && !memcmp(v->Data, R.Buf, MT_REC_BYTES);
}

static void Close(const char *What)
{
    MtHostDetach(&H);
    MtRecClose(&R);
    CHECK(Nt.Blocks == 0 && Nt.Keys == 0 && Nt.Maps == 0 && Nt.Timers == 0 && Nt.Queue == NULL,
          "%s: left %d blocks, %d keys, %d mappings, %d timers", What, Nt.Blocks, Nt.Keys, Nt.Maps, Nt.Timers);
    CHECK(Spm.Refs == 0 && Spm.File.Refs == 0 && Spm.Device.Refs == 0 && Spm.Entered == NULL,
          "%s: SPM0 held: interface %d, file %d, device %d", What, Spm.Refs, Spm.File.Refs, Spm.Device.Refs);
    CHECK(Soc.Violations == 0, "%s: %s", What, Soc.FirstViolation);
}

/* SPM0 found, queried and leased, or the start's failure and nothing held. */
static void TestFind(void)
{
    static const struct {
        const char *What;
        unsigned Paths;
        USHORT Offers;
        BOOLEAN Short, Pends;
        NTSTATUS Acquire, Want;
    } t[] = {
        {"no SPM0", 0, 1, FALSE, FALSE, 0, STATUS_DEVICE_NOT_CONNECTED},
        {"two of them", 2, 1, FALSE, FALSE, 0, STATUS_DEVICE_CONFIGURATION_ERROR},
        {"no MFG interface", 1, 0, FALSE, FALSE, 0, STATUS_NOT_SUPPORTED},
        {"a function missing", 1, 2, TRUE, FALSE, 0, STATUS_NOINTERFACE},
        {"leased to another", 1, 1, FALSE, FALSE, STATUS_DEVICE_BUSY, STATUS_DEVICE_BUSY},
        {"version 1", 1, 1, FALSE, FALSE, 0, STATUS_SUCCESS},
        {"version 1, later", 1, 1, FALSE, TRUE, 0, STATUS_SUCCESS},
        {"version 2", 1, 2, FALSE, FALSE, 0, STATUS_SUCCESS},
    };

    for (int i = 0; i < (int)ARRAYSIZE(t); i++) {
        NTSTATUS st;

        Fresh(SOC_COLD);
        Spm.Paths = t[i].Paths;
        Spm.Offers = t[i].Offers;
        Spm.Short = t[i].Short;
        Spm.Pends = t[i].Pends;
        Spm.AcquireStatus = t[i].Acquire;
        CHECK(Open(BUILD) == STATUS_SUCCESS, "%s: the guard", t[i].What);
        st = MtHostAttach(&H, &R, TopPa);
        CHECK(st == t[i].Want && H.Leased == NT_SUCCESS(st), "%s: 0x%08X", t[i].What, (ULONG)st);
        CHECK((H.Power.Io.Hop != NULL) == (NT_SUCCESS(st) && t[i].Offers == 2), "%s: the hop", t[i].What);
        CHECK(Last(MT_STEP_SPM_FIND)->V[0] == t[i].Paths, "%s: %u found", t[i].What, Last(MT_STEP_SPM_FIND)->V[0]);
        Close(t[i].What);
        CHECK(Nt.Accesses == 0, "%s: %u accesses", t[i].What, Nt.Accesses);
    }
}

/* How a sequence is recorded: a start or stop, one on trial, dxgkrnl's F1
 * and F0 on the worker, SetPowerState (fstate_mt6789.c's MwFsRec). */
enum { START, TRIAL, WORKER, CALLER, WAYS };
enum { NONE, ON, OFF, IDLE };
static const char *const WayName[WAYS] = {"a start", "a trial", "F1/F0", "D3/D0"};

static NTSTATUS Go(int Way, int Op)
{
    const ULONG step = Op == ON ? MT_STEP_RPM_ON : MT_STEP_RPM_OFF;
    BOOLEAN own = Way >= WORKER && MtRecBegin(&R, step, Way == WORKER, 0, 0);
    NTSTATUS st = Op == ON ? MtHostPowerOn(&H) : Op == OFF ? MtHostPowerOff(&H) : MtHostPowerIdle(&H);

    if (Way >= WORKER)
        MtRecPut(&R, step, st, 0, 0, 0, 0);
    if (own)
        MtRecEnd(&R);
    return st;
}

/* What was done before, the sequence looked at, and whether the rails go
 * on in it. */
static const struct { const char *What; int State, Before[2], Op; BOOLEAN Rails; } Leg[] = {
    {"on from cold", SOC_COLD, {NONE, NONE}, ON, TRUE},
    {"on from the firmware's clocks", SOC_BOOT, {NONE, NONE}, ON, TRUE},
    {"on after a clear", SOC_PARTIAL, {NONE, NONE}, ON, TRUE},
    {"taken over", SOC_ON, {NONE, NONE}, ON, FALSE},
    {"off", SOC_COLD, {ON, NONE}, OFF, FALSE},
    {"off, the rails kept", SOC_COLD, {ON, NONE}, IDLE, FALSE},
    {"on, the rails kept", SOC_COLD, {ON, IDLE}, ON, FALSE},
    {"off with the rails kept before", SOC_COLD, {ON, IDLE}, OFF, FALSE},
};

/* A start up to leg L; TRUE if it got there. */
static BOOLEAN To(int L, int Way)
{
    Fresh(Leg[L].State);
    if (Open(BUILD) != STATUS_SUCCESS || MtHostAttach(&H, &R, TopPa) != STATUS_SUCCESS)
        return FALSE;
    for (int i = 0; i < 2; i++)
        if (Leg[L].Before[i] != NONE && Go(START, Leg[L].Before[i]) != STATUS_SUCCESS)
            return FALSE;
    R.Trial = Way == TRIAL;
    R.Lazy = Way >= WORKER;
    Nt.Sets = Nt.Flushes = Nt.Mine = Nt.Inside = Nt.Accesses = Nt.StallMax = Nt.Waits = 0;
    return TRUE;
}

/* When the entries go to the registry and to the disk, and what the caller
 * waits for. */
static void TestDisk(void)
{
    for (int l = 0; l < (int)ARRAYSIZE(Leg); l++)
        for (int way = 0; way < WAYS; way++) {
            const char *what = Leg[l].What, *how = WayName[way];
            const MT_REC_ENTRY *e;

            CHECK(To(l, way), "%s: not there", what);
            CHECK(Same(Nt.Live), "%s, %s: the start's entries", how, what);
            CHECK(Go(way, Leg[l].Op) == STATUS_SUCCESS, "%s, %s", how, what);
            CHECK(Nt.Inside == 0 || way == TRIAL, "%s, %s: %u writes inside the lease", how, what, Nt.Inside);
            /* A write and a flush before it, and the same after it. */
            CHECK(way != START || (Nt.Sets == 2 && Nt.Flushes == 2), "%s: %u writes, %u flushes", what, Nt.Sets,
                  Nt.Flushes);
            CHECK(way != TRIAL || Nt.Inside >= 2, "%s: %u writes on trial", what, Nt.Inside);
            CHECK(way < WORKER || Nt.Mine == (way == WORKER ? 2 : 0), "%s, %s: the caller wrote %u times", how, what,
                  Nt.Mine);
            CHECK(way < WORKER || Nt.Queue != NULL, "%s, %s: nobody writes the rest", how, what);
            RunWork();
            CHECK(Same(Nt.Live) && (way == TRIAL || Same(Nt.Disk)) && R.Due == 0 && R.Holder == NULL && !(R.Held & 1),
                  "%s, %s: not all on the disk", how, what);
            /* The rails' enable times are waited for, the rest is short. */
            CHECK(Nt.StallMax <= 100, "%s, %s: a stall of %u us", how, what, Nt.StallMax);
            CHECK((Nt.Waits != 0) == Leg[l].Rails, "%s, %s: %u waits", how, what, Nt.Waits);
            /* The survey's PWR_CONs, the low half of each and nothing else. */
            e = Last(MT_STEP_SURVEY_SPM);
            CHECK(Leg[l].State != SOC_ON || (e->V[2] == 0x000D000D && e->V[3] == 0x000D000D),
                  "%s, %s: MFG0 and MFG1 0x%08X", how, what, e->V[2]);
            Close(what);
            CHECK(SocAllOff() && Spm.Token == 0, "%s, %s: 0x%x left on", how, what, SocOnSet());
        }
}

/* The SoC hangs at access N of leg L, and the next boot reads the ring from
 * the disk, where the hive's own lazy flush may have come by. FALSE when the
 * leg ends before that access. */
static BOOLEAN Hang(int L, int Way, unsigned N, BOOLEAN Lazy, unsigned *Silent)
{
    const char *what = Leg[L].What, *how = WayName[Way];
    static MT_GUARD before, mem;
    NTSTATUS st;

    CHECK(To(L, Way), "%s: not there", what);
    MtGuardScan(R.Buf, &before);
    Nt.HangAt = N;
    if (setjmp(Nt.Hang) == 0) {
        (void)Go(Way, Leg[L].Op);
        Nt.HangAt = 0;
        Close(what);
        return FALSE;
    }
    MtGuardScan(R.Buf, &mem);
    if (Lazy)
        ToDisk();
    Reset();
    st = Open(BUILD);
    if (Way == START)           /* the lease's BEGIN stands for all of it */
        CHECK(R.Guard.Hung && R.Guard.Step == MT_STEP_SPM_ENTER, "%s, access %u: 0x%x", what, N, R.Guard.Step);
    else if (Way == TRIAL)      /* the step that was running */
        CHECK(!mem.Hung || (R.Guard.Hung && R.Guard.Seq == mem.Seq && R.Guard.Step == mem.Step),
              "on trial, %s, access %u: 0x%x for 0x%x", what, N, R.Guard.Step, mem.Step);
    else if (Way == WORKER)
        CHECK(R.Guard.Hung && R.Guard.Step == (Leg[L].Op == ON ? MT_STEP_RPM_ON : MT_STEP_RPM_OFF),
              "F1/F0, %s, access %u: 0x%x", what, N, R.Guard.Step);
    else                        /* no BEGIN then, and no half of the sequence */
        CHECK(!R.Guard.Hung && R.Guard.Seq == before.Seq, "D3/D0, %s, access %u: seq %u for %u", what, N,
              R.Guard.Seq, before.Seq);
    *Silent += !R.Guard.Hung;
    CHECK((st == MT_GUARD_STATUS) == R.Guard.Hung, "%s, %s, access %u: 0x%08X", how, what, N, (ULONG)st);
    MtRecClose(&R);
    if (R.Guard.Hung) {         /* met by the next build */
        Boot();
        CHECK(Open(BUILD + 1) == STATUS_SUCCESS && R.Trial, "%s, %s: the next build refused", how, what);
        MtRecClose(&R);
    }
    return TRUE;
}

static void TestHangs(void)
{
    unsigned runs = 0, silent = 0;

    for (int l = 0; l < (int)ARRAYSIZE(Leg); l++)
        for (int way = 0; way < WAYS; way++)
            for (unsigned n = 1; Hang(l, way, n, FALSE, &silent); n++) {
                (void)Hang(l, way, n, TRUE, &silent);
                runs += 2;
            }
    printf("host: %u hangs, %u of them not on the disk\n", runs, silent);
}

/* A job's result from a DPC, on top of whatever runs. */
static void Dpc(void)
{
    Nt.Irql = DISPATCH_LEVEL;
    MtRecPut(&R, MT_STEP_GPU_TIME, STATUS_SUCCESS, Nt.Accesses, 0, 0, 0);
    Nt.Irql = PASSIVE_LEVEL;
}

/* What others record while a sequence is held stays in memory with it: a
 * thread's failure, and a DPC's with the work item it queues, at each
 * access in turn. */
static void Others(void)
{
    const unsigned sets = Nt.Sets;

    Nt.Me = &Other;
    MtRecPut(&R, MT_STEP_DSTATE, STATUS_UNSUCCESSFUL, Nt.Accesses, 0, 0, 0);
    Dpc();
    RunWork();
    Nt.Me = &Caller;
    CHECK(Nt.Sets == sets, "written in the middle of a sequence");
}

static void TestMeanwhile(void)
{
    for (int way = 0; way < WAYS; way++)
        for (unsigned n = 1; way != TRIAL; n++) {
            CHECK(To(0, way), "not there");
            Nt.MeanwhileAt = n;
            Nt.Meanwhile = Others;
            CHECK(Go(way, ON) == STATUS_SUCCESS, "%s", WayName[way]);
            if (Nt.Accesses < n) {
                Close(WayName[way]);
                break;
            }
            RunWork();
            CHECK(Same(Nt.Disk) && Last(MT_STEP_DSTATE)->V[0] == n && Last(MT_STEP_GPU_TIME)->V[0] == n,
                  "%s, access %u: not all on the disk", WayName[way], n);
            Close(WayName[way]);
        }

    /* And what comes while the work item writes. */
    CHECK(To(0, CALLER), "not there");
    Dpc();
    Nt.InFlush = Dpc;
    RunWork();
    CHECK(Same(Nt.Disk) && Newest(R.Buf) == (ULONG)R.Flushed && Nt.Flushes == 2, "%u flushes", Nt.Flushes);
    Close("a write");
}

/* The record closed: with a write queued, from a DPC, above it, without
 * memory. */
static void TestClose(void)
{
    Fresh(SOC_COLD);
    (void)Open(BUILD);
    R.Lazy = TRUE;
    MtRecPut(&R, MT_STEP_START_DONE, STATUS_SUCCESS, 1, 1, 1, 1);
    CHECK(Nt.Queue != NULL && Nt.Mine != 0 && !Same(Nt.Disk), "written by the caller");
    Nt.Sets = Nt.Mine = 0;
    MtRecClose(&R);
    CHECK(Nt.Sets == 2 && Nt.Mine != 0 && Nt.Blocks == 0 && Nt.Queue == NULL, "%u writes, %d blocks", Nt.Sets,
          Nt.Blocks);
    MtRecPut(&R, MT_STEP_STOP, STATUS_SUCCESS, 0, 0, 0, 0);     /* and nothing more */
    MtRecKick(&R);
    MtRecClose(&R);
    CHECK(Nt.Sets == 2 && Nt.Queue == NULL, "written after the end");
    Boot();
    (void)Open(BUILD);
    CHECK(Entry(R.Buf, Newest(R.Buf) - 2)->Step == MT_STEP_START_DONE, "the last entry is lost");

    /* What asked for no flush is on the disk at the end too. */
    MtRecPut(&R, MT_STEP_SPM_RELEASE, STATUS_SUCCESS, 0, 0, 0, 0);
    CHECK(Same(Nt.Live) && !Same(Nt.Disk), "flushed");
    MtRecClose(&R);
    Boot();
    (void)Open(BUILD);
    CHECK(Entry(R.Buf, Newest(R.Buf) - 2)->Step == MT_STEP_SPM_RELEASE, "the last entry is lost");

    /* From an interrupt: in memory until MtRecKick. */
    Nt.Irql = HIGH_LEVEL;
    MtRecPut(&R, MT_STEP_GPU_TIME, STATUS_SUCCESS, 5, 0, 0, 0);
    CHECK(Nt.Queue == NULL, "queued from an interrupt");
    Nt.Irql = DISPATCH_LEVEL;
    MtRecKick(&R);
    CHECK(Nt.Queue != NULL, "not queued");
    RunWork();
    Nt.Irql = PASSIVE_LEVEL;
    CHECK(Same(Nt.Disk), "not on the disk");

    /* The quiet thread's: what succeeded, and with Mute the rest; not what
     * a DPC on top of it records. */
    R.Quiet = &Caller;
    Dpc();
    CHECK(Entry(R.Buf, Newest(R.Buf))->Step == MT_STEP_GPU_TIME && R.Quieted == 0, "a DPC's entry left out");
    RunWork();
    for (int mute = 0; mute < 2; mute++) {
        ULONG next = Newest(R.Buf);
        R.Mute = mute != 0;
        MtRecPut(&R, MT_STEP_OFF_DONE, STATUS_SUCCESS, 0, 0, 0, 0);
        MtRecPut(&R, MT_STEP_OFF_DONE, STATUS_IO_TIMEOUT, 0, 0, 0, 0);
        CHECK(Newest(R.Buf) == next + (mute ? 0u : 1u), "quiet, mute %d: %u entries", mute, Newest(R.Buf) - next);
    }
    CHECK(R.Quieted == 3, "%d left out", R.Quieted);
    R.Quiet = NULL;
    MtRecClose(&R);

    /* No memory: nothing recorded, nothing fails. */
    for (int at = 1; at <= 4; at++) {
        Fresh(SOC_COLD);
        SetDword(MT_PROBATION_VALUE, 2);
        Nt.PoolFailAt = at;
        CHECK(Open(BUILD) == STATUS_SUCCESS && R.Buf == NULL && Nt.Blocks == 0, "allocation %d: %d blocks", at,
              Nt.Blocks);
        CHECK(MtHostAttach(&H, &R, TopPa) == STATUS_SUCCESS && MtHostPowerOn(&H) == STATUS_SUCCESS, "allocation %d",
              at);
        Close("no memory");
        CHECK(Dword(MT_PROBATION_BOOTS) == 1 && SocAllOff(), "the probation's count, 0x%x left on", SocOnSet());
        Nt.PoolFailAt = at;
        CHECK(Open(BUILD) == MT_GUARD_STATUS && R.Buf == NULL, "the probation is over");
        MtRecClose(&R);
    }
}

/* The guard's and the probation's values, as the scripts set them and as
 * the disk has them after each start (tools/device-round/guard.ps1). */
static void TestGuardKey(void)
{
    Fresh(SOC_COLD);
    SetDword(MT_PROBATION_VALUE, 3);
    for (int start = 1; start <= 4; start++) {
        const ULONG build = start == 4 ? BUILD + 1 : BUILD, boots = start == 4 ? 1u : (ULONG)start;

        CHECK((Open(build) == MT_GUARD_STATUS) == (start == 3), "start %d", start);
        CHECK(R.Trial, "start %d: no trial", start);
        CHECK(Dword(MT_PROBATION_BOOTS) == boots && Dword(MT_PROBATION_BUILD) == build, "start %d: %lld, build %lld",
              start, Dword(MT_PROBATION_BOOTS), Dword(MT_PROBATION_BUILD));
        MtRecClose(&R);
        Boot();
    }

    /* A hang; refused, tried once, refused again. */
    Fresh(SOC_COLD);
    (void)Open(BUILD);
    CHECK(!R.Trial && MtRecBegin(&R, MT_STEP_SPM_ENTER, FALSE, 1, 0), "a sequence");
    MtRecClose(&R);
    Boot();
    CHECK(Open(BUILD) == MT_GUARD_STATUS && R.Guard.Build == BUILD, "went on after a hang");
    MtRecClose(&R);
    Boot();
    SetDword(MT_GUARD_VALUE, 1);
    CHECK(Open(BUILD) == STATUS_SUCCESS && R.Trial && Dword(MT_GUARD_VALUE) == -1, "the override");
    MtRecClose(&R);
    Boot();
    CHECK(Open(BUILD) == MT_GUARD_STATUS, "went on without the override");
    MtRecClose(&R);
    /* Without the key there is no override and no probation. */
    Boot();
    Nt.NoKey = TRUE;
    SetDword(MT_GUARD_VALUE, 1);
    CHECK(Open(BUILD) == MT_GUARD_STATUS && Dword(MT_GUARD_VALUE) == 1, "a key that is not there");
    MtRecClose(&R);
    CHECK(Nt.Keys == 0 && Nt.Blocks == 0, "%d keys, %d blocks", Nt.Keys, Nt.Blocks);
}

/* The display's first reads in a start (scanout_mt6789.c, panel_mt6789.c):
 * a BEGIN is on the disk before its read, the result with what comes next.
 * So a reset anywhere from the first BEGIN to START_DONE refuses the next
 * start, and one after START_DONE does not. */
static void TestDisplay(void)
{
    static const ULONG step[] = { MT_STEP_SCAN_MODE, MT_STEP_PANEL_PWM, MT_STEP_PANEL_DSI };
    const ULONG all = 2 * ARRAYSIZE(step);

    for (ULONG n = 1; n <= all + 1; n++) {
        Fresh(SOC_COLD);
        CHECK(Open(BUILD) == STATUS_SUCCESS, "display: refused at first");
        for (ULONG i = 0; i < n && i < all; i++) {
            unsigned was = Nt.Flushes;

            if (i & 1)
                MtRecPut(&R, step[i / 2], STATUS_SUCCESS, 1, 0, 0, 0);
            else
                MtRecPut(&R, step[i / 2] | MT_STEP_BEGIN, STATUS_PENDING, 0, 0, 0, 0);
            CHECK(Nt.Flushes - was == !(i & 1) && Same(i & 1 ? Nt.Live : Nt.Disk), "display: entry %u of 0x%x",
                  i, step[i / 2]);
        }
        if (n > all)
            MtRecPut(&R, MT_STEP_START_DONE, STATUS_SUCCESS, 1, 1, 1, 1);
        Reset();
        CHECK(Open(BUILD) == (n > all ? STATUS_SUCCESS : MT_GUARD_STATUS) && R.Guard.Hung == (n <= all) &&
                  R.Guard.Step == step[(n > all ? all - 1 : n - 1) / 2],
              "display: a reset after %u entries, step 0x%x", n, R.Guard.Step);
        MtRecClose(&R);
    }
}

/* SPM0 refuses to be entered; the GPU cannot be taken down; both rails are
 * kept when the driver goes. */
static void TestLease(void)
{
    const MT_REC_ENTRY *e;

    for (int way = 0; way < WAYS; way++) {
        CHECK(To(0, way), "not there");
        Spm.EnterStatus = STATUS_DEVICE_BUSY;
        CHECK(Go(way, ON) == STATUS_DEVICE_BUSY && !H.Power.On && Soc.Calls == 0, "%s: entered", WayName[way]);
        e = Last(MT_STEP_SPM_ENTER);
        CHECK((NTSTATUS)e->Status == STATUS_DEVICE_BUSY && e->V[0] == 1 && e->V[2] == 1 && e->V[3] == 0,
              "%s: V %u %u %u", WayName[way], e->V[0], e->V[2], e->V[3]);
        RunWork();
        CHECK(Same(Nt.Disk) && R.Holder == NULL && !(R.Held & 1), "%s: held", WayName[way]);
        CHECK(Go(way, ON) == STATUS_SUCCESS && SocAllOn(), "%s: the next time", WayName[way]);
        Close("refused once");
        CHECK(SocAllOff(), "0x%x left on", SocOnSet());
    }

    for (int op = OFF; op <= IDLE; op++) {
        CHECK(To(4, START), "not there");
        Soc.Stuck = STUCK_POWER_OFF;
        Soc.StuckArg = 2;
        CHECK(Go(START, op) == STATUS_IO_TIMEOUT && Spm.Poisoned && H.Poisoned, "a domain stayed on");
        CHECK(Go(START, ON) == STATUS_DEVICE_NOT_READY, "entered after that");
        e = Last(MT_STEP_SPM_ENTER);
        CHECK((NTSTATUS)e->Status == STATUS_DEVICE_NOT_READY && e->V[0] == 1 && e->V[2] == 1 && e->V[3] == 1,
              "V %u %u %u", e->V[0], e->V[2], e->V[3]);
        MtHostDetach(&H);
        e = Last(MT_STEP_SPM_RELEASE);
        CHECK((NTSTATUS)e->Status == STATUS_DEVICE_BUSY && e->V[0] == 1 && Spm.Token != 0, "given back");
        Close("poisoned");
    }

    CHECK(To(6, START) && SocOnSet() == SOC_RAILS, "0x%x on", SocOnSet());
    Close("the rails kept");
    CHECK(SocAllOff() && Spm.Token == 0, "0x%x left on", SocOnSet());
}

/* The rails' enable times: at least as long as asked, whatever the clock. */
static void TestDelay(void)
{
    for (ULONG at = 0; at < TICK; at += 1009) {
        Fresh(SOC_COLD);
        CHECK(Open(BUILD) == STATUS_SUCCESS && MtHostAttach(&H, &R, TopPa) == STATUS_SUCCESS, "not there");
        for (ULONG us = 200; us <= 240; us += 40) {
            const ULONG64 from = Nt.Now = Nt.Now / TICK * TICK + TICK + at;

            H.Power.Io.DelayUs(&H, us);
            CHECK(Nt.Now - from >= us * 10 && Nt.Now - from <= us * 10 + 2 * TICK && Nt.StallMax == 0,
                  "%u us at %u: %llu", us, at, (unsigned long long)(Nt.Now - from));
        }
        Close("a wait");
    }
}

/* DVFS asked for and no thread to be had: the fixed point, recorded. */
static void TestNoWorker(void)
{
    Fresh(SOC_COLD);
    CHECK(Open(BUILD) == STATUS_SUCCESS && MtHostAttach(&H, &R, TopPa) == STATUS_SUCCESS, "not there");
    MtHostDvfsStart(&H, MT_DVFS_SHADOW, MT_OPP_COUNT, STATUS_NOT_FOUND, NULL, 0);
    CHECK(H.Dvfs.Mode == MT_DVFS_OFF &&
          (NTSTATUS)Last(MT_STEP_DVFS_STOP)->Status == STATUS_INSUFFICIENT_RESOURCES, "mode %u", H.Dvfs.Mode);
    CHECK(MtHostPowerOn(&H) == STATUS_SUCCESS && SocAllOn() && MtHostCurrentOpp(&H) == MT_OPP_FIXED, "row %u",
          MtHostCurrentOpp(&H));
    CHECK(!NT_SUCCESS(MtHostSetOpp(&H, 32)) && MtHostCurrentOpp(&H) == MT_OPP_FIXED, "a change with DVFS off");
    Close("no worker");
}

void TestHost(void)
{
    TestFind();
    TestDisk();
    TestHangs();
    TestMeanwhile();
    TestClose();
    TestGuardKey();
    TestDisplay();
    TestLease();
    TestDelay();
    TestNoWorker();
}
