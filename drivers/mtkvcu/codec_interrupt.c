// SPDX-License-Identifier: GPL-2.0
/* Passive, exclusive line IRQs. The kernel masks a level interrupt
 * while its passive ISR runs. We leave the line inactive between jobs
 * and disconnect before giving back the device resources. */
#include "codec_interrupt.h"

#define CODEC_IRQ_SPURIOUS_LIMIT 8u

static uint32_t IrqRead(void *ctx, enum codec_irq_page page, uint32_t offset)
{
	VCU_CODEC_IRQ *irq = ctx;

	return READ_REGISTER_ULONG((volatile ULONG *)(irq->Regs[page] + offset));
}

static void IrqWrite(void *ctx, enum codec_irq_page page, uint32_t offset, uint32_t value)
{
	VCU_CODEC_IRQ *irq = ctx;

	WRITE_REGISTER_ULONG((volatile ULONG *)(irq->Regs[page] + offset), value);
}

static int Ack(VCU_CODEC_IRQ *irq, uint32_t *status)
{
	const struct codec_irq_io io = { irq, IrqRead, IrqWrite };

	return codec_irq_ack(&io, irq->Engine, 1, status);
}

void VcuIrqResource(VCU_CODEC_IRQ *irq, const CM_PARTIAL_RESOURCE_DESCRIPTOR *translated)
{
	irq->Assigned = !irq->Seen && translated && translated->Type == CmResourceTypeInterrupt &&
		!(translated->Flags & (CM_RESOURCE_INTERRUPT_LATCHED | CM_RESOURCE_INTERRUPT_MESSAGE)) &&
		translated->ShareDisposition != CmResourceShareShared && translated->u.Interrupt.Affinity != 0;
	irq->Seen = TRUE;
	if (irq->Assigned) {
		irq->Vector = translated->u.Interrupt.Vector;
		irq->Affinity = translated->u.Interrupt.Affinity;
#if defined(NT_PROCESSOR_GROUPS)
		irq->Group = translated->u.Interrupt.Group;
#else
		irq->Group = 0;
#endif
	}
}

BOOLEAN VcuIrqAvailable(VCU_CODEC_IRQ *irq)
{
	BOOLEAN mapped, healthy;

	mapped = irq->Engine == CODEC_VDEC ? irq->Regs[CODEC_IRQ_DEC_BASE] && irq->Regs[CODEC_IRQ_DEC_MISC] :
					     irq->Regs[CODEC_IRQ_ENC_CORE] != NULL;
	if (!irq->Assigned || !mapped || !irq->FaultWork || *irq->Removed)
		return FALSE;
	ExAcquireFastMutex(&irq->Lock);
	healthy = !irq->Queue.fault;
	ExReleaseFastMutex(&irq->Lock);
	return healthy;
}

void VcuIrqReset(VCU_CODEC_IRQ *irq)
{
	ExAcquireFastMutex(&irq->Lock);
	irq->Queue.fault = 0;
	irq->Spurious = 0;
	irq->LastStatus = 0;
	ExReleaseFastMutex(&irq->Lock);
}

static void Report(VCU_CODEC_IRQ *irq, BOOLEAN active)
{
	IO_REPORT_INTERRUPT_ACTIVE_STATE_PARAMETERS p;

	if (!irq->Connection)
		return;
	p.Version = irq->ConnectionVersion;
	p.ConnectionContext.InterruptObject = irq->Connection;
	if (active)
		IoReportInterruptActive(&p);
	else
		IoReportInterruptInactive(&p);
}

static BOOLEAN NTAPI CodecIsr(PKINTERRUPT interrupt, PVOID ctx)
{
	VCU_CODEC_IRQ *irq = ctx;
	uint32_t status;
	BOOLEAN fault = FALSE, wake = FALSE;
	int r;

	UNREFERENCED_PARAMETER(interrupt);
	ExAcquireFastMutex(&irq->Lock);
	if (!irq->Queue.owner || irq->Queue.fault || *irq->Removed) {
		ExReleaseFastMutex(&irq->Lock);
		return TRUE;
	}
	r = Ack(irq, &status);
	irq->LastStatus = status;
	if (r == CODEC_IRQ_COMPLETE) {
		irq->Spurious = 0;
		r = codec_irq_push(&irq->Queue, status);
		fault = r != CODEC_IRQ_COMPLETE;
		wake = TRUE;
	} else if (r < 0 || ++irq->Spurious >= CODEC_IRQ_SPURIOUS_LIMIT) {
		irq->Queue.fault = r < 0 ? r : CODEC_IRQ_FAULT;
		fault = wake = TRUE;
	}
	if (wake && irq->Waiter)
		KeSetEvent(irq->Waiter, IO_NO_INCREMENT, FALSE);
	ExReleaseFastMutex(&irq->Lock);
	if (fault)
		WdfWorkItemEnqueue(irq->FaultWork);
	return TRUE;
}

static NTSTATUS Connect(VCU_CODEC_IRQ *irq, PDEVICE_OBJECT pdo)
{
	IO_CONNECT_INTERRUPT_PARAMETERS p = {0};
	PKINTERRUPT interrupt = NULL;
	NTSTATUS s;

	p.Version = CONNECT_FULLY_SPECIFIED_GROUP;
	p.FullySpecified.PhysicalDeviceObject = pdo;
	p.FullySpecified.InterruptObject = &interrupt;
	p.FullySpecified.ServiceRoutine = CodecIsr;
	p.FullySpecified.ServiceContext = irq;
	p.FullySpecified.Vector = irq->Vector;
	p.FullySpecified.Irql = PASSIVE_LEVEL;
	p.FullySpecified.SynchronizeIrql = PASSIVE_LEVEL;
	p.FullySpecified.InterruptMode = LevelSensitive;
	p.FullySpecified.ProcessorEnableMask = irq->Affinity;
	p.FullySpecified.Group = irq->Group;
	s = IoConnectInterruptEx(&p);
	if (NT_SUCCESS(s)) {
		irq->Connection = interrupt;
		irq->ConnectionVersion = p.Version;
	}
	return s;
}

int VcuIrqArm(VCU_CODEC_IRQ *irq, PDEVICE_OBJECT pdo, uint32_t owner)
{
	uint32_t stale;
	int r;

	if (!VcuIrqAvailable(irq))
		return CODEC_POWER_OFFLINE;
	/* The line is still inactive, and the owning island is already
	 * powered. Retire an old completion before publishing this owner. */
	ExAcquireFastMutex(&irq->Lock);
	r = irq->Queue.owner ? CODEC_IRQ_BUSY : Ack(irq, &stale);
	if (r == CODEC_IRQ_COMPLETE)
		r = Ack(irq, &stale);
	if (r == CODEC_IRQ_NONE) {
		r = codec_irq_arm(&irq->Queue, owner);
		irq->Spurious = 0;
	} else if (r < 0) {
		irq->Queue.fault = r;
	}
	ExReleaseFastMutex(&irq->Lock);
	if (r != CODEC_IRQ_NONE)
		return r < 0 ? CODEC_POWER_IO : CODEC_POWER_BUSY;
	if (irq->Connection)
		Report(irq, TRUE);
	else if (!NT_SUCCESS(Connect(irq, pdo)))
		return CODEC_POWER_OFFLINE;

	ExAcquireFastMutex(&irq->Lock);
	r = irq->Queue.fault;
	ExReleaseFastMutex(&irq->Lock);
	return r ? CODEC_POWER_IO : CODEC_POWER_OK;
}

void VcuIrqPark(VCU_CODEC_IRQ *irq, BOOLEAN disconnect)
{
	/* Acknowledge and power-down share this lock's admission boundary.
	 * A late ISR sees no owner before the caller removes DMA and power. */
	ExAcquireFastMutex(&irq->Lock);
	codec_irq_disarm(&irq->Queue);
	if (irq->Waiter) {
		KeSetEvent(irq->Waiter, IO_NO_INCREMENT, FALSE);
		irq->Waiter = NULL;
	}
	ExReleaseFastMutex(&irq->Lock);
	if (disconnect && irq->Connection) {
		IO_DISCONNECT_INTERRUPT_PARAMETERS p;

		p.Version = irq->ConnectionVersion;
		p.ConnectionContext.InterruptObject = irq->Connection;
		IoDisconnectInterruptEx(&p);
		irq->Connection = NULL;
	} else {
		Report(irq, FALSE);
	}
}

int VcuIrqMaskFault(VCU_CODEC_IRQ *irq, ULONG *status)
{
	int fault;

	ExAcquireFastMutex(&irq->Lock);
	fault = irq->Queue.fault;
	*status = irq->LastStatus;
	ExReleaseFastMutex(&irq->Lock);
	if (fault)
		Report(irq, FALSE);
	return fault;
}

int VcuIrqWait(VCU_CODEC_IRQ *irq, uint32_t owner, unsigned timeout_ms, uint32_t *status)
{
	KEVENT waiter;
	const ULONGLONG deadline = KeQueryInterruptTime() + (ULONGLONG)timeout_ms * 10000u;
	uint64_t epoch;
	int r;
	BOOLEAN timeout = FALSE;

	*status = 0;
	if (KeGetCurrentIrql() != PASSIVE_LEVEL || !owner)
		return -1;
	KeInitializeEvent(&waiter, SynchronizationEvent, FALSE);
	ExAcquireFastMutex(&irq->Lock);
	if (irq->Waiter || irq->Queue.owner != owner) {
		ExReleaseFastMutex(&irq->Lock);
		return -1;
	}
	epoch = irq->Queue.epoch;
	irq->Waiter = &waiter;
	for (;;) {
		LARGE_INTEGER interval;
		ULONGLONG now;

		r = codec_irq_take(&irq->Queue, owner, epoch, status);
		if (r != CODEC_IRQ_NONE)
			break;
		now = KeQueryInterruptTime();
		if (now >= deadline) {
			irq->Queue.fault = CODEC_IRQ_TIMEOUT;
			timeout = TRUE;
			break;
		}
		interval.QuadPart = -(LONGLONG)(deadline - now);
		ExReleaseFastMutex(&irq->Lock);
		(void)KeWaitForSingleObject(&waiter, Executive, KernelMode, FALSE, &interval);
		ExAcquireFastMutex(&irq->Lock);
	}
	if (irq->Waiter == &waiter)
		irq->Waiter = NULL;
	ExReleaseFastMutex(&irq->Lock);
	if (timeout)
		WdfWorkItemEnqueue(irq->FaultWork);
	return r == CODEC_IRQ_COMPLETE ? 0 : -1;
}
