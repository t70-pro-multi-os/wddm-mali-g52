// SPDX-License-Identifier: GPL-2.0
/* Exercise the driver adapter with a passive interrupt controller and
 * scripted scheduling points. No Windows kernel runs in this fixture. */
#include <assert.h>
#include <stdio.h>
#include "codec_interrupt.h"

#define VENC_STATUS (0x5cu / 4u)
#define VENC_ACK (0x60u / 4u)
#define VENC_FRAME 4u
#define VENC_SPS 1u

struct mock_interrupt {
	BOOLEAN (*service)(PKINTERRUPT, PVOID);
	PVOID ctx;
	int connected, active;
};

static struct {
	VCU_CODEC_IRQ irq;
	mock_work work;
	struct mock_interrupt line;
	ULONG registers[0x1000u / 4u];
	ULONGLONG now;
	volatile LONG removed;
	unsigned powered, connects, disconnects, reports, reads, acks;
	unsigned first_irq, fail_connect, in_isr;
	void (*wait_hook)(void);
} model;

void ExAcquireFastMutex(FAST_MUTEX *lock)
{
	assert(!lock->held);
	lock->held = 1;
}

void ExReleaseFastMutex(FAST_MUTEX *lock)
{
	assert(lock->held);
	lock->held = 0;
}

unsigned KeGetCurrentIrql(void)
{
	return PASSIVE_LEVEL;
}

ULONGLONG KeQueryInterruptTime(void)
{
	return model.now;
}

void KeInitializeEvent(PKEVENT event, int kind, BOOLEAN signalled)
{
	assert(kind == SynchronizationEvent);
	event->signalled = signalled;
}

void KeSetEvent(PKEVENT event, int increment, BOOLEAN wait)
{
	assert(increment == IO_NO_INCREMENT && !wait);
	event->signalled = 1;
}

NTSTATUS KeWaitForSingleObject(PVOID event, int reason, int mode, BOOLEAN alertable, const LARGE_INTEGER *interval)
{
	PKEVENT waiter = event;

	assert(reason == Executive && mode == KernelMode && !alertable);
	assert(!model.irq.Lock.held && interval->QuadPart < 0);
	if (model.wait_hook) {
		void (*hook)(void) = model.wait_hook;

		model.wait_hook = NULL;
		hook();
	}
	if (waiter->signalled) {
		waiter->signalled = 0;
		return 0;
	}
	model.now += (ULONGLONG)-interval->QuadPart;
	return 0x102;
}

ULONG READ_REGISTER_ULONG(volatile ULONG *reg)
{
	assert(model.powered && !model.removed && model.irq.Lock.held);
	assert(reg == &model.registers[VENC_STATUS]);
	model.reads++;
	return *reg;
}

void WRITE_REGISTER_ULONG(volatile ULONG *reg, ULONG value)
{
	assert(model.powered && !model.removed && model.irq.Lock.held);
	assert(reg == &model.registers[VENC_ACK] && value && !(value & (value - 1u)));
	model.acks++;
	model.registers[VENC_STATUS] &= ~value;
}

void WdfWorkItemEnqueue(WDFWORKITEM item)
{
	assert(item == &model.work && !model.irq.Lock.held);
	item->queued++;
}

static void fire(ULONG status)
{
	assert(model.line.connected && model.line.active && !model.in_isr);
	model.registers[VENC_STATUS] = status;
	model.in_isr = 1;
	assert(model.line.service(&model.line, model.line.ctx));
	model.in_isr = 0;
}

NTSTATUS IoConnectInterruptEx(IO_CONNECT_INTERRUPT_PARAMETERS *p)
{
	assert(!model.irq.Lock.held && !model.line.connected && model.powered);
	assert(p->Version == CONNECT_FULLY_SPECIFIED_GROUP);
	assert(p->FullySpecified.PhysicalDeviceObject == &model);
	assert(p->FullySpecified.Group == 2 && p->FullySpecified.Vector == 97);
	assert(p->FullySpecified.ProcessorEnableMask == 0x55);
	assert(p->FullySpecified.Irql == PASSIVE_LEVEL && p->FullySpecified.SynchronizeIrql == PASSIVE_LEVEL);
	assert(p->FullySpecified.InterruptMode == LevelSensitive);
	if (model.fail_connect)
		return -1;
	model.line = (struct mock_interrupt){
		.service = p->FullySpecified.ServiceRoutine, .ctx = p->FullySpecified.ServiceContext,
		.connected = 1, .active = 1
	};
	*p->FullySpecified.InterruptObject = &model.line;
	model.connects++;
	if (model.first_irq)
		fire(model.first_irq);
	return 0;
}

void IoDisconnectInterruptEx(IO_DISCONNECT_INTERRUPT_PARAMETERS *p)
{
	assert(p->Version == CONNECT_FULLY_SPECIFIED_GROUP && p->ConnectionContext.InterruptObject == &model.line);
	assert(model.line.connected && !model.in_isr && !model.irq.Lock.held);
	model.line.active = model.line.connected = 0;
	model.disconnects++;
}

void IoReportInterruptActive(IO_REPORT_INTERRUPT_ACTIVE_STATE_PARAMETERS *p)
{
	assert(p->Version == CONNECT_FULLY_SPECIFIED_GROUP && p->ConnectionContext.InterruptObject == &model.line);
	assert(model.line.connected && !model.irq.Lock.held);
	model.line.active = 1;
	model.reports++;
}

void IoReportInterruptInactive(IO_REPORT_INTERRUPT_ACTIVE_STATE_PARAMETERS *p)
{
	assert(p->Version == CONNECT_FULLY_SPECIFIED_GROUP && p->ConnectionContext.InterruptObject == &model.line);
	assert(model.line.connected && !model.irq.Lock.held);
	model.line.active = 0;
	model.reports++;
}

static const CM_PARTIAL_RESOURCE_DESCRIPTOR resource = {
	.Type = CmResourceTypeInterrupt,
	.ShareDisposition = CmResourceShareDeviceExclusive,
	.u.Interrupt = { .Group = 2, .Vector = 97, .Affinity = 0x55 }
};

static void init(void)
{
	assert(!model.line.connected);
	model.powered = 1;
	model.irq.Engine = CODEC_VENC;
	model.irq.Regs[CODEC_IRQ_ENC_CORE] = (PUCHAR)&model.registers[0];
	model.irq.Removed = &model.removed;
	model.irq.FaultWork = &model.work;
	VcuIrqResource(&model.irq, &resource);
}

static void relock_during_wait(void)
{
	const uint64_t epoch = model.irq.Queue.epoch;

	VcuIrqPark(&model.irq, FALSE);
	assert(model.line.connected && !model.line.active);
	assert(VcuIrqArm(&model.irq, &model, 7) == CODEC_POWER_OK);
	assert(model.irq.Queue.epoch != epoch && model.connects == 1);
	fire(VENC_FRAME);
}

static void disconnect_during_wait(void)
{
	VcuIrqPark(&model.irq, TRUE);
	model.powered = 0;
	model.irq.Regs[CODEC_IRQ_ENC_CORE] = NULL;
}

int main(void)
{
	uint32_t status;
	ULONG latest;
	unsigned reads;

	init();
	model.fail_connect = 1;
	assert(VcuIrqArm(&model.irq, &model, 7) == CODEC_POWER_OFFLINE);
	assert(!model.line.connected);
	VcuIrqPark(&model.irq, FALSE);
	model.fail_connect = 0;

	/* Windows can call the ISR before a successful connect returns. */
	model.first_irq = VENC_SPS;
	assert(VcuIrqArm(&model.irq, &model, 7) == CODEC_POWER_OK);
	assert(model.line.active && model.acks == 1);
	assert(VcuIrqWait(&model.irq, 22, 20, &status) != 0 && !status);
	assert(VcuIrqWait(&model.irq, 7, 20, &status) == 0 && status == VENC_SPS);

	/* The old waiter must not consume a completion for the next lock. */
	model.wait_hook = relock_during_wait;
	assert(VcuIrqWait(&model.irq, 7, 20, &status) != 0 && !status);
	assert(VcuIrqWait(&model.irq, 7, 20, &status) == 0 && status == VENC_FRAME);

	/* Timeout quarantines the interrupt and the passive worker masks it. */
	assert(VcuIrqWait(&model.irq, 7, 20, &status) != 0 && !status);
	assert(model.work.queued == 1 && VcuIrqMaskFault(&model.irq, &latest) == CODEC_IRQ_TIMEOUT);
	assert(model.line.connected && !model.line.active);
	VcuIrqPark(&model.irq, TRUE);
	assert(model.disconnects == 1 && !model.irq.Queue.owner);
	VcuIrqReset(&model.irq);

	model.first_irq = 0;
	assert(VcuIrqArm(&model.irq, &model, 8) == CODEC_POWER_OK);
	for (unsigned i = 0; i < 8; i++)
		fire(0);
	assert(model.work.queued == 2 && VcuIrqMaskFault(&model.irq, &latest) == CODEC_IRQ_FAULT && !latest);
	assert(!model.line.active);
	VcuIrqPark(&model.irq, TRUE);
	VcuIrqReset(&model.irq);
	assert(VcuIrqArm(&model.irq, &model, 9) == CODEC_POWER_OK);
	reads = model.reads;
	model.removed = 1;
	fire(VENC_FRAME);
	assert(model.reads == reads);
	model.wait_hook = disconnect_during_wait;
	assert(VcuIrqWait(&model.irq, 9, 20, &status) != 0 && model.reads == reads);
	assert(!model.line.connected && model.disconnects == 3);
	VcuIrqResource(&model.irq, &resource);
	assert(!model.irq.Assigned && model.connects == 3);

	puts("codec IRQ WDM model: first IRQ, lease turnover, timeout, spurious IRQ and removal passed");
	return 0;
}
