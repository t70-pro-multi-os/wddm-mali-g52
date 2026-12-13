/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vcuhost's side of mtkvcu.sys's service interface
 * (vcodec/include/mtkvcu_ioctl.h), apart from the platform's open and
 * DeviceIoControl (plat_vcu_open, plat_vcu_ioctl), so that
 * tests/mtkvcu-host runs it against mtkvcu's own answers.
 */
#ifndef VCH_VCU_DRIVER_H
#define VCH_VCU_DRIVER_H

#include <stdint.h>

/* One DeviceIoControl on handle h: 0 and *got the bytes returned, or
 * -errno (plat_vcu_ioctl). */
typedef int (*vcu_driver_ioctl_fn)(intptr_t h, uint32_t code, const void *in, uint32_t in_len, void *out,
				   uint32_t out_len, uint32_t *got);

/* IOCTL_MTKVCU_DEVINFO: what mtkvcu kept of VCU0's DVIN, into buf
 * (MTKVCU_DEVINFO_MAX bytes). Returns its length, 0 when there is none,
 * or -errno. */
int32_t vcu_driver_devinfo(vcu_driver_ioctl_fn ioctl, intptr_t h, uint8_t *buf);

/* Keep the exclusive handle open for the lifetime of the daemon. */
int vcu_service_start(intptr_t file);

#endif
