/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTK_TEST_IRQ_WDF_H
#define MTK_TEST_IRQ_WDF_H
typedef struct { unsigned queued; } mock_work, *WDFWORKITEM;
void WdfWorkItemEnqueue(WDFWORKITEM);
#endif
