// SPDX-License-Identifier: GPL-2.0
/*
 * vcuhost's side of mtkvcu.sys's service interface; see vcu_driver.h.
 */
#include "vcu_driver.h"
#include "mtkvcu_ioctl.h"
#include "vcu_devinfo.h"

/* What the service asks for holds the most mtkvcu keeps. */
_Static_assert(MTKVCU_DEVINFO_MAX == VCU_DEVINFO_MAX_BYTES, "IOCTL_MTKVCU_DEVINFO's buffer");

int32_t vcu_driver_devinfo(vcu_driver_ioctl_fn ioctl, intptr_t h, uint8_t *buf)
{
	uint32_t got = 0;
	int r = ioctl(h, IOCTL_MTKVCU_DEVINFO, 0, 0, buf, MTKVCU_DEVINFO_MAX, &got);

	if (r < 0)
		return r;
	if (got > MTKVCU_DEVINFO_MAX)
		return -5;	/* EIO: more than the buffer */
	return (int32_t)got;
}
