// SPDX-License-Identifier: GPL-2.0
/* Run the actual resource-hub open path with a changing GPIO provider. */
#include <assert.h>
#include <stdio.h>
#define MT6789_NO_HOST
#include "panel_calc.h"

typedef struct { ULONG a; USHORT b, c; UCHAR d[8]; } GUID;
typedef USHORT WCHAR, *PZZWSTR;
typedef struct { USHORT Length; } UNICODE_STRING;
typedef struct { void *Handle; } MW_CONN;
typedef struct { PNL Pnl; MW_CONN Gpio[PNL_ROLES]; ULONG GpioId[PNL_ROLES]; } MW_PANEL;
typedef MW_PANEL MW_ADAPTER;
#define PASSIVE_LEVEL 0
#define GENERIC_WRITE 0x40000000u

static WCHAR empty[] = { 0 }, one[] = { 65, 0, 0 }, two[] = { 65, 0, 66, 0, 0 };
static WCHAR *links;
static NTSTATUS status;
static unsigned irql, system_thread, calls, releases, opens;
static MW_PANEL *Pn(MW_ADAPTER *a) { return a; }
static unsigned KeGetCurrentIrql(void) { return irql; }
static unsigned PsGetCurrentThread(void) { return 1; }
static unsigned PsIsSystemThread(unsigned t) { assert(t == 1); return system_thread; }
static void RtlInitUnicodeString(UNICODE_STRING *s, WCHAR *p)
{
    s->Length = 0;
    while (*p++)
        s->Length += sizeof(WCHAR);
}
static NTSTATUS IoGetDeviceInterfaces(const GUID *g, void *pdo, ULONG flags, PZZWSTR *out)
{
    static const GUID expected = { 0x0cb3bc82, 0xca82, 0x4684, { 0xab, 0x31, 0xdd, 0xca, 0x49, 0x82, 0x4e, 0x63 } };
    assert(!memcmp(g, &expected, sizeof(expected)) && !pdo && !flags);
    calls++;
    *out = links;
    return status;
}
static void ExFreePool(void *p) { assert(p && p == links); releases++; }
static NTSTATUS ConnOpen(MW_CONN *c, ULONG id, ULONG access)
{
    assert(!c->Handle && id == 37 && access == GENERIC_WRITE);
    opens++;
    c->Handle = c;
    links = empty;
    return STATUS_SUCCESS;
}
#include "panel_gpio.h"

int main(void)
{
    MW_PANEL p = {0};
    ULONG opened = 99;
    p.Pnl.Have = 3;
    p.GpioId[0] = 37;
    p.GpioId[1] = 43;
    links = one;
    assert(IoGpioOpen(&p, 1, &opened) == STATUS_DEVICE_NOT_READY && !opened);
    system_thread = 1;
    irql = 1;
    assert(IoGpioOpen(&p, 1, &opened) == STATUS_DEVICE_NOT_READY && !calls);
    irql = 0;
    assert(IoGpioOpen(&p, 4, &opened) == STATUS_NOT_FOUND && !calls);
    status = STATUS_UNSUCCESSFUL;
    links = NULL;
    assert(IoGpioOpen(&p, 1, &opened) == STATUS_DEVICE_NOT_READY);
    status = STATUS_SUCCESS;
    assert(IoGpioOpen(&p, 1, &opened) == STATUS_DEVICE_NOT_READY);
    links = empty;
    assert(IoGpioOpen(&p, 1, &opened) == STATUS_DEVICE_NOT_READY);
    links = two;
    assert(IoGpioOpen(&p, 1, &opened) == STATUS_DEVICE_NOT_READY);
    assert(!opens && !opened && calls == 4 && releases == 2);
    links = one;
    assert(IoGpioOpen(&p, 3, &opened) == STATUS_DEVICE_NOT_READY);
    assert(opens == 1 && opened == 1 && calls == 6 && releases == 4);
    assert(IoGpioOpen(&p, 1, &opened) == STATUS_SUCCESS);
    assert(opened == 1 && opens == 1 && calls == 6);
    puts("Panel GPIO readiness and handle reuse passed");
    return 0;
}
