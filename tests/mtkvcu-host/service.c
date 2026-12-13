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
static uint8_t dma[8192];
static unsigned releases;
void rt_lock_take(rt_lock *l) { assert(!l->v); l->v = 1; }
void rt_lock_give(rt_lock *l) { assert(l->v); l->v = 0; }
void plat_release(void *va, size_t bytes)
{
	assert(va == dma && bytes == sizeof(dma));
	++releases;
}

void vfs_add_dev(const struct vfs_dev *d)
{
	assert(count < 2);
	devices[count++] = *d;
}

void *plat_map(size_t size, int prot)
{
	if (size == sizeof(dma) && prot == (PLAT_R | PLAT_W))
		return dma;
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
	if (c->cmd == VCU_MVA_ALLOCATION || c->cmd == VCU_MVA_FREE) {
		struct mem_obj m;
		memcpy(&m, c->arg, sizeof(m));
		assert(m.va == (uintptr_t)dma && m.len == 0x1600);
		if (c->cmd == VCU_MVA_ALLOCATION) {
			assert(!m.iova && !m.pa);
			m.iova = 0x120000000ull;
		} else {
			assert(m.iova == 0x120000000ull);
			memset(&m, 0, sizeof(m));
		}
		memcpy(c->arg, &m, sizeof(m));
		return 0;
	}
	if (c->cmd == VCU_SET_OBJECT) {
		struct share_obj answer;
		memcpy(&answer, c->arg, sizeof(answer));
		answer.share_buf[0] = 42;
		memcpy(c->arg, &answer, sizeof(answer));
		return 0;
	}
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
	struct mem_obj m = { .len = 0x1600 };
	struct map_obj select = { .map_type = MAP_TYPE_SHMEM_MM };
	assert(d->ioctl(NULL, VCU_MVA_ALLOCATION, &m) == 0 && m.iova == 0x120000000ull);
	assert(d->ioctl(NULL, VCU_SET_MMAP_TYPE, &select) == 0);
	assert(d->mmap(NULL, NULL, 4096, 3, 0x20000000) == dma);
	assert(d->mmap(NULL, NULL, 4096, 3, m.iova + 4096) == dma + 4096);
	assert((intptr_t)d->mmap(NULL, NULL, 4097, 3, m.iova + 4096) == -E_INVAL);
	assert((intptr_t)d->mmap(NULL, NULL, 1, 3, 0x16000000) == -E_INVAL);
	select.map_type = MAP_TYPE_NONE;
	assert(!d->ioctl(NULL, VCU_SET_MMAP_TYPE, &select));
	assert(d->mmap(NULL, NULL, 4096, 3, MAP_SHMEM_MM_BASE + m.iova) == dma);
	assert(!d->ioctl(NULL, VCU_MVA_FREE, &m) && !m.iova && releases == 1);
	assert((intptr_t)d->mmap(NULL, NULL, 4096, 3, MAP_SHMEM_MM_BASE + 0x120000000ull) == -E_INVAL);
	struct share_obj obj = {0};
	assert(!d->ioctl(NULL, VCU_SET_OBJECT, &obj) && obj.share_buf[0] == 42);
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
