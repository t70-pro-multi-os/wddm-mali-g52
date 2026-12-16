/* SPDX-License-Identifier: GPL-2.0 */
/* Narrow host fixture for the passive WDM connection and event calls. */
#ifndef MTK_TEST_IRQ_NTDDK_H
#define MTK_TEST_IRQ_NTDDK_H
#include <stdint.h>
#include <stddef.h>

typedef unsigned char BOOLEAN;
typedef uint32_t ULONG;
typedef uint16_t USHORT;
typedef uint64_t ULONGLONG;
typedef int64_t LONGLONG;
typedef int32_t LONG;
typedef int32_t NTSTATUS;
typedef uint64_t KAFFINITY;
typedef void *PVOID;
typedef void *PDEVICE_OBJECT;
typedef unsigned char *PUCHAR;
typedef struct { int held; } FAST_MUTEX;
typedef struct { int signalled; } KEVENT, *PKEVENT;
typedef struct { int64_t QuadPart; } LARGE_INTEGER;
typedef struct mock_interrupt *PKINTERRUPT;

#define TRUE 1
#define FALSE 0
#define NTAPI
#define NT_SUCCESS(s) ((s) >= 0)
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#define NT_PROCESSOR_GROUPS 1
enum { PASSIVE_LEVEL, Executive, KernelMode, SynchronizationEvent, IO_NO_INCREMENT, LevelSensitive };
enum { CmResourceTypeInterrupt = 2, CmResourceShareDeviceExclusive = 1, CmResourceShareShared = 3 };
enum { CM_RESOURCE_INTERRUPT_LATCHED = 1, CM_RESOURCE_INTERRUPT_MESSAGE = 2 };
enum { CONNECT_FULLY_SPECIFIED_GROUP = 4 };

typedef struct {
	int Type, Flags, ShareDisposition;
	union {
		struct { USHORT Level, Group; ULONG Vector; KAFFINITY Affinity; } Interrupt;
	} u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR;

typedef struct {
	ULONG Version;
	struct {
		PDEVICE_OBJECT PhysicalDeviceObject;
		PKINTERRUPT *InterruptObject;
		BOOLEAN (*ServiceRoutine)(PKINTERRUPT, PVOID);
		PVOID ServiceContext;
		ULONG Vector, Irql, SynchronizeIrql, InterruptMode;
		KAFFINITY ProcessorEnableMask;
		USHORT Group;
	} FullySpecified;
} IO_CONNECT_INTERRUPT_PARAMETERS;

typedef struct {
	ULONG Version;
	union { PKINTERRUPT InterruptObject; } ConnectionContext;
} IO_REPORT_INTERRUPT_ACTIVE_STATE_PARAMETERS, IO_DISCONNECT_INTERRUPT_PARAMETERS;

void ExAcquireFastMutex(FAST_MUTEX *);
void ExReleaseFastMutex(FAST_MUTEX *);
unsigned KeGetCurrentIrql(void);
ULONGLONG KeQueryInterruptTime(void);
void KeInitializeEvent(PKEVENT, int kind, BOOLEAN signalled);
void KeSetEvent(PKEVENT, int increment, BOOLEAN wait);
NTSTATUS KeWaitForSingleObject(PVOID, int reason, int mode, BOOLEAN alertable, const LARGE_INTEGER *);
ULONG READ_REGISTER_ULONG(volatile ULONG *);
void WRITE_REGISTER_ULONG(volatile ULONG *, ULONG);
NTSTATUS IoConnectInterruptEx(IO_CONNECT_INTERRUPT_PARAMETERS *);
void IoDisconnectInterruptEx(IO_DISCONNECT_INTERRUPT_PARAMETERS *);
void IoReportInterruptActive(IO_REPORT_INTERRUPT_ACTIVE_STATE_PARAMETERS *);
void IoReportInterruptInactive(IO_REPORT_INTERRUPT_ACTIVE_STATE_PARAMETERS *);
#endif
