// SPDX-License-Identifier: GPL-2.0
/* Run the Windows service callbacks concurrently with a model of DeviceIoControl. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "vcu_driver.h"
#include "vcu_uapi.h"
#include "mtkvcu_ioctl.h"

static unsigned count;
static struct vfs_dev devices[2];
static uint8_t memory[VCU_SHMEM_SIZE];
static pthread_barrier_t waiting;
static int short_result;

void vfs_add_dev(const struct vfs_dev *d)
{
	assert(count < 2);
	devices[count++] = *d;
}

void *plat_map(size_t size, int prot)
{
	assert(size == sizeof(memory) && prot == (PLAT_R | PLAT_W));
	return memory;
}

int plat_vcu_ioctl(intptr_t h, uint32_t code, const void *in, uint32_t len, void *out, uint32_t size, uint32_t *got)
{
	assert(h == 77);
	if (code == IOCTL_MTKVCU_SHMEM) {
		const struct mtkvcu_shmem *sh = in;
		assert(len == sizeof(*sh) && sh->va == (uintptr_t)memory && sh->len == 0x34000);
		assert(!out && !size);
		*got = 0;
		return 0;
	}
	if (code == IOCTL_MTKVCU_MAP)
		return -E_AGAIN;
	struct mtkvcu_call *c = out;
	assert(code == IOCTL_MTKVCU_CALL && in == out && len == sizeof(*c) && size == len);
	*got = size - short_result;
	if (short_result)
		return 0;
	struct share_obj msg;
	memcpy(&msg, c->arg, sizeof(msg));
	assert(c->cmd == VCU_GET_OBJECT && (msg.id == 1 || msg.id == 2));
	pthread_barrier_wait(&waiting);
	msg.len = 1;
	msg.share_buf[0] = (uint8_t)(msg.id + 40);
	memcpy(c->arg, &msg, sizeof(msg));
	return 0;
}

static void *receiver(void *ctx)
{
	int id = (int)(intptr_t)ctx;
	struct share_obj msg = { .id = id };
	assert(!devices[id-1].ioctl(NULL, VCU_GET_OBJECT, &msg));
	assert(msg.len == 1 && msg.id == id && msg.share_buf[0] == id + 40);
	return NULL;
}

int main(void)
{
	pthread_t t[2];
	assert(vcu_service_start(-1) < 0 && !count);
	assert(!vcu_service_start(77) && count == 2);
	assert(!strcmp(devices[0].path, "/dev/vcu") && !strcmp(devices[1].path, "/dev/vpu"));
	assert(vcu_service_start(77) < 0);
	struct vfs_dev *d = &devices[0];
	assert(d->mmap(NULL, NULL, sizeof(memory), 3, MAP_SHMEM_ALLOC_BASE) == memory);
	assert(d->mmap(NULL, memory, 0x34000, 3, MAP_SHMEM_COMMIT_BASE) == memory);
	assert((intptr_t)d->mmap(NULL, NULL, 4096, 3, 0x16000000) == -E_AGAIN);
	assert((intptr_t)d->mmap(NULL, NULL, 4096, PLAT_X, 0x16000000) == -E_INVAL);
	assert((intptr_t)d->mmap(NULL, NULL, 4096, 3, UINT64_MAX - 4) == -E_INVAL);
	assert(d->ioctl(NULL, VCU_GET_OBJECT, NULL) == -E_INVAL);
	assert(d->ioctl(NULL, 0, NULL) == -E_NOTTY);
	struct share_obj obj = {0};
	short_result = 1;
	assert(d->ioctl(NULL, VCU_GET_OBJECT, &obj) == -E_IO);
	short_result = 0;
	assert(!pthread_barrier_init(&waiting, NULL, 2));
	for (unsigned i = 0; i < 2; ++i)
		assert(!pthread_create(&t[i], NULL, receiver, (void *)(intptr_t)(i+1)));
	for (unsigned i = 0; i < 2; ++i)
		assert(!pthread_join(t[i], NULL));
	assert(!pthread_barrier_destroy(&waiting));
	puts("VCU driver transport: shared memory, refused mappings and simultaneous IPI receivers passed");
	return 0;
}
