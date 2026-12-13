/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Just enough of the WDK for drivers/common/mt6789_power.c and
 * mt6789_calc.c, and for malimmu_calc.h, to build as a Linux program.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef void VOID, *PVOID;
typedef uint8_t UCHAR, *PUCHAR, BOOLEAN;
typedef uint16_t USHORT, *PUSHORT;
typedef uint32_t ULONG, *PULONG;
typedef int32_t LONG, NTSTATUS;
typedef uint64_t ULONG64, ULONGLONG;
typedef int64_t LONG64;

enum { PowerActionNone = 0 };

#define TRUE 1
#define FALSE 0
#define STATUS_SUCCESS                  ((NTSTATUS)0)
#define STATUS_PENDING                  ((NTSTATUS)0x103)
#define STATUS_UNSUCCESSFUL             ((NTSTATUS)0xC0000001)
#define STATUS_INVALID_PARAMETER        ((NTSTATUS)0xC000000D)
#define STATUS_ACCESS_DENIED            ((NTSTATUS)0xC0000022)
#define STATUS_DEVICE_NOT_READY         ((NTSTATUS)0xC00000A3)
#define STATUS_IO_TIMEOUT               ((NTSTATUS)0xC00000B5)
#define STATUS_NOT_SUPPORTED            ((NTSTATUS)0xC00000BB)
#define STATUS_DEVICE_BUSY              ((NTSTATUS)0x80000011)
#define STATUS_DEVICE_CONFIGURATION_ERROR ((NTSTATUS)0xC0000182)
#define STATUS_INVALID_DEVICE_STATE     ((NTSTATUS)0xC0000184)
#define STATUS_DEVICE_HARDWARE_ERROR    ((NTSTATUS)0xC0000483)
#define STATUS_DEVICE_NOT_CONNECTED     ((NTSTATUS)0xC000009D)
#define STATUS_INTERNAL_ERROR           ((NTSTATUS)0xC00000E5)
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)

#define C_ASSERT(e) _Static_assert(e, #e)
#define ARRAYSIZE(a) (sizeof(a) / sizeof((a)[0]))
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define RtlZeroMemory(d, n) memset((d), 0, (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#define KeMemoryBarrier() __sync_synchronize()
#define InterlockedIncrement(p) __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedCompareExchange(p, x, c) __sync_val_compare_and_swap((p), (c), (x))
#define InterlockedExchange(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedExchangeAdd(p, v) __atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
#define YieldProcessor() ((void)0)
#define STATUS_NOT_SUPPORTED            ((NTSTATUS)0xC00000BB)
#define STATUS_OBJECT_NAME_NOT_FOUND    ((NTSTATUS)0xC0000034)
#define STATUS_NOT_FOUND                ((NTSTATUS)0xC0000225)
