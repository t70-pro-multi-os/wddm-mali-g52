/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_CODEC_INTERRUPT_H
#define MTK_CODEC_INTERRUPT_H

#include <ntddk.h>
#include <wdf.h>
#include "codec_irq_core.h"

typedef struct {
	enum codec_engine Engine;
	PUCHAR Regs[CODEC_IRQ_PAGES];
	volatile LONG *Removed;
	WDFWORKITEM FaultWork;

	/* Power transitions and the fault work item serialize connection
	 * changes with the device's CodecLock. ISR and wait state use Lock. */
	PKINTERRUPT Connection;
	ULONG ConnectionVersion, Vector;
	KAFFINITY Affinity;
	USHORT Group;
	BOOLEAN Seen, Assigned;

	FAST_MUTEX Lock;
	struct codec_irq_queue Queue;
	PKEVENT Waiter;
	ULONG Spurious, LastStatus;
} VCU_CODEC_IRQ;

void VcuIrqResource(VCU_CODEC_IRQ *irq, const CM_PARTIAL_RESOURCE_DESCRIPTOR *translated);
BOOLEAN VcuIrqAvailable(VCU_CODEC_IRQ *irq);
void VcuIrqReset(VCU_CODEC_IRQ *irq);
int VcuIrqArm(VCU_CODEC_IRQ *irq, PDEVICE_OBJECT pdo, uint32_t owner);
void VcuIrqPark(VCU_CODEC_IRQ *irq, BOOLEAN disconnect);
int VcuIrqMaskFault(VCU_CODEC_IRQ *irq, ULONG *status);
int VcuIrqWait(VCU_CODEC_IRQ *irq, uint32_t owner, unsigned timeout_ms, uint32_t *status);

#endif
