/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What drivers/common/mt6789_host.c takes from the WDK beyond ntddk.h, for
 * host.c, which has the functions.
 */
#pragma once
#include <wchar.h>
#include <ntddk.h>

#define NTAPI
#define UNALIGNED
typedef wchar_t WCHAR, *PWSTR;
typedef const wchar_t *PCWSTR;
typedef int64_t LONGLONG;
typedef size_t SIZE_T;
typedef uint8_t KIRQL;
typedef void *HANDLE;
typedef ULONGLONG *PULONGLONG, *PULONG64;
typedef union { LONGLONG QuadPart; } LARGE_INTEGER, PHYSICAL_ADDRESS, *PLARGE_INTEGER;
typedef struct { USHORT Length, MaximumLength; PWSTR Buffer; } UNICODE_STRING, *PUNICODE_STRING;
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } GUID;
#define RTL_CONSTANT_STRING(s) { sizeof(s) - sizeof((s)[0]), sizeof(s), (PWSTR)(s) }
#define FIELD_OFFSET(t, f) offsetof(t, f)

#define STATUS_INSUFFICIENT_RESOURCES   ((NTSTATUS)0xC000009A)
#define STATUS_NOINTERFACE              ((NTSTATUS)0xC00002B9)

/* ---- IRQL, threads, time ---- */
#define PASSIVE_LEVEL           0
#define DISPATCH_LEVEL          2
#define HIGH_LEVEL              15
#define LOW_REALTIME_PRIORITY   16
#define THREAD_ALL_ACCESS       0x1FFFFF
typedef struct _KTHREAD { const char *Name; } *PKTHREAD;
typedef VOID KSTART_ROUTINE(PVOID Context);
extern PVOID *PsThreadType;
KIRQL KeGetCurrentIrql(void);
PKTHREAD KeGetCurrentThread(void);
LONG KeSetPriorityThread(PKTHREAD T, LONG Priority);
ULONGLONG KeQueryInterruptTime(void);
ULONGLONG KeQueryInterruptTimePrecise(PULONG64 Qpc);
LARGE_INTEGER KeQueryPerformanceCounter(PLARGE_INTEGER Hz);
VOID KeStallExecutionProcessor(ULONG Us);
NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval);

/* ---- what a thread waits for ---- */
enum { Executive };
enum { KernelMode };
enum { NotificationEvent, SynchronizationEvent, MutexObject };
#define IO_NO_INCREMENT 0
typedef struct { int Type, Signal; PKTHREAD Owner; } KEVENT, KMUTEX, *PKEVENT, *PKMUTEX;
VOID KeInitializeMutex(PKMUTEX M, ULONG Level);
LONG KeReleaseMutex(PKMUTEX M, BOOLEAN Wait);
VOID KeInitializeEvent(PKEVENT E, int Type, BOOLEAN State);
LONG KeSetEvent(PKEVENT E, LONG Increment, BOOLEAN Wait);
NTSTATUS KeWaitForSingleObject(PVOID Object, int Reason, int Mode, BOOLEAN Alertable, PLARGE_INTEGER Timeout);
typedef struct { int Count, Down; } EX_RUNDOWN_REF;
VOID ExInitializeRundownProtection(EX_RUNDOWN_REF *R);
BOOLEAN ExAcquireRundownProtection(EX_RUNDOWN_REF *R);
VOID ExReleaseRundownProtection(EX_RUNDOWN_REF *R);
VOID ExWaitForRundownProtectionRelease(EX_RUNDOWN_REF *R);

/* ---- memory, objects, threads made ---- */
#define POOL_FLAG_NON_PAGED     0x40
#define POOL_FLAG_PAGED         0x100
#define PAGE_READWRITE          4
#define PAGE_NOCACHE            0x200
#define OBJ_KERNEL_HANDLE       0x200
#define OBJ_CASE_INSENSITIVE    0x40
typedef struct { PUNICODE_STRING ObjectName; } OBJECT_ATTRIBUTES;
#define InitializeObjectAttributes(p, n, a, r, s) ((p)->ObjectName = (n))
PVOID ExAllocatePool2(ULONG Flags, SIZE_T Bytes, ULONG Tag);
VOID ExFreePoolWithTag(PVOID P, ULONG Tag);
VOID ExFreePool(PVOID P);
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS Pa, SIZE_T Bytes, ULONG Protect);
VOID MmUnmapIoSpace(PVOID Va, SIZE_T Bytes);
ULONG READ_REGISTER_ULONG(volatile ULONG *P);
VOID WRITE_REGISTER_ULONG(volatile ULONG *P, ULONG V);
NTSTATUS ObReferenceObjectByHandle(HANDLE H, ULONG Access, PVOID Type, int Mode, PVOID *Object, PVOID Info);
VOID ObDereferenceObject(PVOID Object);
NTSTATUS PsCreateSystemThread(HANDLE *T, ULONG Access, OBJECT_ATTRIBUTES *Oa, HANDLE Process, PVOID ClientId,
                              KSTART_ROUTINE *Start, PVOID Context);
NTSTATUS PsTerminateSystemThread(NTSTATUS Status);

/* ---- the registry ---- */
#define PLUGPLAY_REGKEY_DEVICE  1
#define KEY_READ                0x20019
#define KEY_WRITE               0x20006
#define REG_BINARY              3
#define REG_DWORD               4
enum { KeyValuePartialInformation = 2 };
typedef struct { ULONG TitleIndex, Type, DataLength; UCHAR Data[1]; } KEY_VALUE_PARTIAL_INFORMATION,
    *PKEY_VALUE_PARTIAL_INFORMATION;
typedef struct _DEVICE_OBJECT *PDEVICE_OBJECT;
VOID RtlInitUnicodeString(PUNICODE_STRING S, PCWSTR Text);
NTSTATUS IoOpenDeviceRegistryKey(PDEVICE_OBJECT Pdo, ULONG Type, ULONG Access, HANDLE *Key);
NTSTATUS ZwOpenKey(HANDLE *Key, ULONG Access, OBJECT_ATTRIBUTES *Oa);
NTSTATUS ZwQueryValueKey(HANDLE Key, PUNICODE_STRING Name, int Class, PVOID Info, ULONG Len, PULONG Got);
NTSTATUS ZwSetValueKey(HANDLE Key, PUNICODE_STRING Name, ULONG Title, ULONG Type, PVOID Data, ULONG Len);
NTSTATUS ZwDeleteValueKey(HANDLE Key, PUNICODE_STRING Name);
NTSTATUS ZwFlushKey(HANDLE Key);
NTSTATUS ZwClose(HANDLE H);

/* ---- work items and timers ---- */
typedef struct _IO_WORKITEM *PIO_WORKITEM;
typedef VOID IO_WORKITEM_ROUTINE_EX(PVOID IoObject, PVOID Context, PIO_WORKITEM Item);
enum { DelayedWorkQueue = 1 };
ULONG IoSizeofWorkItem(void);
VOID IoInitializeWorkItem(PVOID IoObject, PIO_WORKITEM Item);
VOID IoUninitializeWorkItem(PIO_WORKITEM Item);
VOID IoQueueWorkItemEx(PIO_WORKITEM Item, IO_WORKITEM_ROUTINE_EX *Routine, int Queue, PVOID Context);
#define EX_TIMER_HIGH_RESOLUTION 4
typedef struct _EX_TIMER *PEX_TIMER;
typedef struct { int Unused; } EXT_SET_PARAMETERS;
typedef VOID EXT_CALLBACK(PEX_TIMER Timer, PVOID Context);
PEX_TIMER ExAllocateTimer(EXT_CALLBACK *Callback, PVOID Context, ULONG Attributes);
VOID ExInitializeSetTimerParameters(EXT_SET_PARAMETERS *P);
BOOLEAN ExSetTimer(PEX_TIMER T, LONGLONG Due, LONGLONG Period, EXT_SET_PARAMETERS *P);
BOOLEAN ExCancelTimer(PEX_TIMER T, PVOID P);
BOOLEAN ExDeleteTimer(PEX_TIMER T, BOOLEAN Cancel, BOOLEAN Wait, PVOID P);

/* ---- another driver's interface ---- */
#define FILE_READ_ATTRIBUTES    0x80
#define IRP_MJ_PNP              0x1B
#define IRP_MN_QUERY_INTERFACE  8
typedef struct _FILE_OBJECT *PFILE_OBJECT;
typedef struct {
    USHORT Size, Version;
    PVOID Context;
    VOID (*InterfaceReference)(PVOID Context);
    VOID (*InterfaceDereference)(PVOID Context);
} INTERFACE, *PINTERFACE;
typedef struct { NTSTATUS Status; } IO_STATUS_BLOCK;
typedef struct {
    UCHAR MinorFunction;
    union {
        struct {
            const GUID *InterfaceType;
            USHORT Size, Version;
            PINTERFACE Interface;
            PVOID InterfaceSpecificData;
        } QueryInterface;
    } Parameters;
} IO_STACK_LOCATION, *PIO_STACK_LOCATION;
typedef struct { IO_STATUS_BLOCK IoStatus; } IRP, *PIRP;
NTSTATUS IoGetDeviceInterfaces(const GUID *Class, PDEVICE_OBJECT Pdo, ULONG Flags, PWSTR *List);
NTSTATUS IoGetDeviceObjectPointer(PUNICODE_STRING Name, ULONG Access, PFILE_OBJECT *File, PDEVICE_OBJECT *Device);
PDEVICE_OBJECT IoGetAttachedDeviceReference(PDEVICE_OBJECT Device);
PIRP IoBuildSynchronousFsdRequest(ULONG Major, PDEVICE_OBJECT Device, PVOID Buf, ULONG Len, PLARGE_INTEGER Off,
                                  PKEVENT Done, IO_STATUS_BLOCK *Iosb);
PIO_STACK_LOCATION IoGetNextIrpStackLocation(PIRP Irp);
NTSTATUS IoCallDriver(PDEVICE_OBJECT Device, PIRP Irp);
