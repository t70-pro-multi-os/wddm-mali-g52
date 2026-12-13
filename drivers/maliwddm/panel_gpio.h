/* SPDX-License-Identifier: GPL-2.0 */
#pragma once

/* The T70 has one GPIO controller. Opening an output may itself cause a
 * write before ConnectIoPins. MtkGpio advertises that ordering through
 * its enabled GUID_DEVINTERFACE_MTK_GPIO_OUTPUT_READY interface. */
static BOOLEAN PnGpioOutputReady(void)
{
    static const GUID ready = { 0x0cb3bc82, 0xca82, 0x4684, { 0xab, 0x31, 0xdd, 0xca, 0x49, 0x82, 0x4e, 0x63 } };
    PZZWSTR paths = NULL;
    BOOLEAN ok = FALSE;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !PsIsSystemThread(PsGetCurrentThread()))
        return FALSE;
    if (IoGetDeviceInterfaces(&ready, NULL, 0, &paths) != STATUS_SUCCESS || paths == NULL)
        return FALSE;
    if (*paths) {
        UNICODE_STRING first;
        RtlInitUnicodeString(&first, paths);
        ULONG end = first.Length / sizeof(WCHAR);
        ok = (BOOLEAN)(paths[end] == 0 && paths[end + 1] == 0);
    }
    ExFreePool(paths);
    return ok;
}

/* PNL_IO GpioOpen: each role of Roles not open yet, for output. A role
 * GPU0 has no connection for fails it; what opened stays open. */
static NTSTATUS IoGpioOpen(void *Ctx, ULONG Roles, ULONG *Opened)
{
    MW_PANEL *p = Pn((MW_ADAPTER *)Ctx);
    NTSTATUS st = STATUS_SUCCESS;

    for (ULONG r = 0; r < PNL_ROLES && NT_SUCCESS(st); r++) {
        if ((Roles & PNL_ROLE(r)) == 0 || p->Gpio[r].Handle != NULL)
            continue;
        if ((p->Pnl.Have & PNL_ROLE(r)) == 0)
            st = STATUS_NOT_FOUND;
        else if (!PnGpioOutputReady())
            st = STATUS_DEVICE_NOT_READY;
        else
            st = ConnOpen(&p->Gpio[r], p->GpioId[r], GENERIC_WRITE);
    }
    *Opened = 0;
    for (ULONG r = 0; r < PNL_ROLES; r++)
        if (p->Gpio[r].Handle != NULL)
            *Opened |= PNL_ROLE(r);
    return st;
}
