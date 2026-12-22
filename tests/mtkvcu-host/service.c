// SPDX-License-Identifier: GPL-2.0
/* Run the Windows service callbacks concurrently with a model of DeviceIoControl. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "vcu_driver.h"
#include "vcu_uapi.h"
#include "mtkvcu_ioctl.h"
#include "mmu_core.h"

static unsigned count;
static struct vfs_dev devices[2];
static uint8_t memory[VCU_SHMEM_SIZE];
static pthread_barrier_t waiting;
static int short_result;
static uint8_t dma[8192];
_Alignas(PLAT_PAGE) static uint8_t pa_page[PLAT_PAGE];
static unsigned releases;
static unsigned pa_releases;
/* A picture's buffer, which the driver made and maps on request. */
#define NATIVE_IOVA (MMU_VDEC_BASE + 0x40000)
_Alignas(PLAT_PAGE) static uint8_t native[3 * PLAT_PAGE];
static unsigned map_calls, flush_alls;
static int map_result, map_short_reply, map_no_va;
static unsigned gce_calls;
static uint32_t gce_expected_count = 2;
static int gce_ioctl_result;
static int gce_short_reply;
static int32_t gce_reply_result;
static unsigned reg_queries, reg_maps, reg_unmaps;
static uint32_t reg_abi = MTKVCU_VDEC_REG_ABI;
static int reg_query_result, reg_short_reply;
_Alignas(PLAT_PAGE) static uint8_t reg_marker[PLAT_PAGE];

void *plat_vcu_reg_map(intptr_t file, uint32_t offset, size_t len, int prot)
{
	assert(file == 77 && offset == 0x20000 && len == PLAT_PAGE && prot == (PLAT_R | PLAT_W));
	++reg_maps;
	return reg_marker;
}

int plat_vcu_reg_unmap(void *addr, size_t len)
{
	if (addr != reg_marker)
		return 0;
	if (len != sizeof(reg_marker))
		return -E_INVAL;
	++reg_unmaps;
	return 1;
}

void *rt_malloc(size_t size) { return malloc(size); }
void rt_free(void *ptr) { free(ptr); }
void rt_lock_take(rt_lock *l) { assert(!l->v); l->v = 1; }
void rt_lock_give(rt_lock *l) { assert(l->v); l->v = 0; }
void plat_release(void *va, size_t bytes)
{
	if (va == pa_page) {
		assert(bytes == sizeof(pa_page));
		++pa_releases;
		return;
	}
	assert(va == dma && bytes == sizeof(dma));
	++releases;
}

void vfs_add_dev(const struct vfs_dev *d)
{
	assert(count < 2);
	devices[count++] = *d;
}

/* What the codecs or GCE read is write-combined; the messages' memory is not. */
void *plat_map(size_t size, int prot)
{
	if (size == sizeof(memory)) {
		assert(prot == (PLAT_R | PLAT_W));
		return memory;
	}
	assert(prot == (PLAT_R | PLAT_W | PLAT_WC));
	if (size == sizeof(dma))
		return dma;
	assert(size == sizeof(pa_page));
	return pa_page;
}

int plat_vcu_ioctl(intptr_t h, uint32_t code, const void *in, uint32_t len, void *out, uint32_t size, uint32_t *got)
{
	assert(h == 77);
	if (code == IOCTL_MTKVCU_GCE_SUBMIT) {
		struct mtkvcu_gce_submit header;
		struct mtkvcu_gce_op ops[2];
		struct mtkvcu_gce_reply reply = { .result = gce_reply_result };

		assert(in && out && in != out && got);
		assert(size == sizeof(reply));
		memcpy(&header, in, sizeof(header));
		assert(len == sizeof(header) + header.count * sizeof(struct mtkvcu_gce_op));
		assert(header.handle == 0x1122334455667788ull);
		assert(header.order == 17 && header.codec == 2 && header.core == 3);
		assert(header.count == gce_expected_count);
		if (gce_expected_count) {
			assert(gce_expected_count == 2);
			memcpy(ops, (const uint8_t *)in + sizeof(header), sizeof(ops));
			assert(ops[0].addr == 0x100000001ull && ops[0].data == 0xaabbccdd11223344ull);
			assert(ops[0].mask == 0xf0f00f0fu && ops[0].dma_offset == 17 && ops[0].dma_size == 256);
			assert(ops[0].opcode == CMD_WRITE && !ops[0].reserved[0] &&
			       !ops[0].reserved[1] && !ops[0].reserved[2]);
			assert(ops[1].addr == 0x200000000ull && ops[1].data == 0xdeadbeefcafeull);
			assert(ops[1].mask == 0xaaaaaaaau && ops[1].dma_offset == 4096 && ops[1].dma_size == 1024);
			assert(ops[1].opcode == CMD_MEM_MV && !ops[1].reserved[0] &&
			       !ops[1].reserved[1] && !ops[1].reserved[2]);
		}
		++gce_calls;
		if (gce_ioctl_result)
			return gce_ioctl_result;
		memcpy(out, &reply, sizeof(reply));
		*got = size - gce_short_reply;
		return 0;
	}
	if (code == IOCTL_MTKVCU_SHMEM) {
		const struct mtkvcu_shmem *sh = in;
		assert(len == sizeof(*sh) && sh->va == (uintptr_t)memory && sh->len == 0x34000);
		assert(!out && !size);
		*got = 0;
		return 0;
	}
	if (code == IOCTL_MTKVCU_VDEC_REG32) {
		struct mtkvcu_vdec_reg32 reply;

		assert(in && out && got && len == sizeof(reply) && size == len);
		memcpy(&reply, in, sizeof(reply));
		assert(reply.op == MTKVCU_VDEC_REG_QUERY && !reply.offset && !reply.value && !reply.reserved);
		++reg_queries;
		if (reg_query_result)
			return reg_query_result;
		reply.value = reg_abi;
		memcpy(out, &reply, sizeof(reply));
		*got = size - reg_short_reply;
		return 0;
	}
	if (code == IOCTL_MTKVCU_MAP) {
		struct mtkvcu_map m;

		assert(in && in == out && got && len == sizeof(m) && size == len);
		memcpy(&m, in, sizeof(m));
		assert(m.len && !m.va);
		++map_calls;
		if (map_result)
			return map_result;
		m.offset = mmu_codec_address(m.offset);
		if (!mmu_codec_inside(NATIVE_IOVA, sizeof(native), m.offset, m.len))
			return -E_INVAL;
		if (!map_no_va)
			m.va = (uintptr_t)native + (m.offset - NATIVE_IOVA);
		memcpy(out, &m, sizeof(m));
		*got = size - map_short_reply;
		return 0;
	}
	struct mtkvcu_call *c = out;
	assert(code == IOCTL_MTKVCU_CALL && in == out && len == sizeof(*c) && size == len);
	*got = size - short_result;
	if (short_result)
		return 0;
	if (c->cmd == VCU_CACHE_FLUSH_ALL) {
		++flush_alls;
		return 0;
	}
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
	if (c->cmd == VCU_PA_ALLOCATION || c->cmd == VCU_PA_FREE) {
		struct mem_obj m;
		memcpy(&m, c->arg, sizeof(m));
		if (c->cmd == VCU_PA_ALLOCATION) {
			assert(m.va == (uintptr_t)pa_page && m.len == 0x800);
			assert(!m.iova && !m.pa);
			m.pa = 0x12345000;
		} else {
			assert(m.va == (uintptr_t)pa_page && m.len == 0x800);
			assert(!m.iova && m.pa == 0x12345000);
			memset(&m, 0, sizeof(m));
		}
		memcpy(c->arg, &m, sizeof(m));
		return 0;
	}
	if (c->cmd == VCU_GCE_WAIT_CALLBACK) {
		struct gce_obj wait;
		memcpy(&wait, c->arg, sizeof(wait));
		assert(wait.gce_handle == 0x1020304050607080ull);
		assert(wait.flush_order == 19 && wait.codec_type == 1);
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
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, 3, 0x17020000) == -E_INVAL);
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, 3, MTKVCU_VDEC_REG_BASE + 4) == -E_INVAL);
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, PLAT_X, MTKVCU_VDEC_REG_BASE) == -E_INVAL);
	assert(!reg_queries && !reg_maps);
	const uint64_t vld = MTKVCU_VDEC_REG_BASE + 0x20000;
	reg_query_result = -E_AGAIN;
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, 3, vld) == -E_AGAIN);
	reg_query_result = 0;
	reg_short_reply = 1;
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, 3, vld) == -E_IO);
	reg_short_reply = 0;
	reg_abi = 0;
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, 3, vld) == -E_IO);
	assert(reg_queries == 3 && !reg_maps);
	reg_abi = MTKVCU_VDEC_REG_ABI;
	assert(d->mmap(NULL, NULL, PLAT_PAGE, 3, vld) == reg_marker);
	assert(reg_queries == 4 && reg_maps == 1);
	assert(d->munmap(NULL, reg_marker, PLAT_PAGE / 2) == -E_INVAL && !reg_unmaps);
	assert(d->munmap(NULL, reg_marker, PLAT_PAGE) == 0 && reg_unmaps == 1);
	assert((intptr_t)d->mmap(NULL, NULL, 4096, 3, UINT64_MAX - 4) == -E_INVAL);
	assert(d->ioctl(NULL, VCU_GET_OBJECT, NULL) == -E_INVAL);
	assert(d->ioctl(NULL, 0, NULL) == -E_NOTTY);

	struct gce_cmds commands = {0};
	commands.cmd[0] = CMD_WRITE;
	commands.addr[0] = 0x100000001ull;
	commands.data[0] = 0xaabbccdd11223344ull;
	commands.mask[0] = 0xf0f00f0fu;
	commands.dma_offset[0] = 17;
	commands.dma_size[0] = 256;
	commands.cmd[1] = CMD_MEM_MV;
	commands.addr[1] = 0x200000000ull;
	commands.data[1] = 0xdeadbeefcafeull;
	commands.mask[1] = 0xaaaaaaaau;
	commands.dma_offset[1] = 4096;
	commands.dma_size[1] = 1024;
	commands.cmd_cnt = 2;
	struct gce_cmdq_obj submit = {
		.cmds_user_ptr = (uintptr_t)&commands,
		.gce_handle = 0x1122334455667788ull,
		.flush_order = 17,
		.codec_type = 2,
		.core_id = 3,
	};
	assert(!d->ioctl(NULL, VCU_GCE_SET_CMD_FLUSH, &submit) && gce_calls == 1);
	commands.cmd_cnt = 0;
	gce_expected_count = 0;
	assert(!d->ioctl(NULL, VCU_GCE_SET_CMD_FLUSH, &submit) && gce_calls == 2);
	commands.cmd_cnt = 2;
	gce_expected_count = 2;

	unsigned gce_before = gce_calls;
	struct gce_cmdq_obj invalid = submit;
	invalid.secure = 1;
	invalid.cmds_user_ptr = 0;
	assert(d->ioctl(NULL, VCU_GCE_SET_CMD_FLUSH, &invalid) == -E_ACCES);
	invalid = submit;
	invalid.cmds_user_ptr = 0;
	assert(d->ioctl(NULL, VCU_GCE_SET_CMD_FLUSH, &invalid) == -E_INVAL);
	invalid = submit;
	invalid.cmds_user_ptr = UINT64_MAX - 7;
	assert(d->ioctl(NULL, VCU_GCE_SET_CMD_FLUSH, &invalid) == -E_INVAL);
	invalid = submit;
	commands.cmd_cnt = VCODEC_CMDQ_CMD_MAX + 1;
	assert(d->ioctl(NULL, VCU_GCE_SET_CMD_FLUSH, &invalid) == -E_INVAL);
	commands.cmd_cnt = 2;
	commands.cmd[0] = CMD_SEC_WRITE;
	assert(d->ioctl(NULL, VCU_GCE_SET_CMD_FLUSH, &submit) == -E_ACCES);
	commands.cmd[0] = CMD_WRITE;
	assert(d->ioctl(NULL, VCU_IOC(VCU_IOC_W, 8, sizeof(struct gce_cmdq_obj) - 1),
			&submit) == -E_INVAL);
	assert(d->ioctl(NULL, VCU_GCE_SET_CMD_FLUSH, NULL) == -E_INVAL);
	assert(gce_calls == gce_before);

	gce_reply_result = -E_AGAIN;
	assert(d->ioctl(NULL, VCU_GCE_SET_CMD_FLUSH, &submit) == -E_AGAIN);
	gce_reply_result = 0;
	gce_short_reply = 1;
	assert(d->ioctl(NULL, VCU_GCE_SET_CMD_FLUSH, &submit) == -E_IO);
	gce_short_reply = 0;
	gce_ioctl_result = -E_AGAIN;
	assert(d->ioctl(NULL, VCU_GCE_SET_CMD_FLUSH, &submit) == -E_AGAIN);
	gce_ioctl_result = 0;

	struct gce_obj wait = {
		.gce_handle = 0x1020304050607080ull,
		.flush_order = 19,
		.codec_type = 1,
	};
	assert(!d->ioctl(NULL, VCU_GCE_WAIT_CALLBACK, &wait));

	struct mem_obj m = { .len = 0x1600 };
	struct map_obj select = { .map_type = MAP_TYPE_SHMEM_MM };
	assert(d->ioctl(NULL, VCU_MVA_ALLOCATION, &m) == 0 && m.iova == 0x120000000ull);
	struct mem_obj bad_pa = { .len = PLAT_PAGE + 1 };
	assert(d->ioctl(NULL, VCU_PA_ALLOCATION, &bad_pa) == -E_INVAL);
	struct mem_obj pa = { .len = 0x800 };
	assert(d->ioctl(NULL, VCU_PA_ALLOCATION, &pa) == 0);
	assert(pa.va == (uintptr_t)pa_page && pa.pa == 0x12345000 && !pa.iova && pa.len == 0x800);
	/* The library maps the page by its plain address and sets no type for it. */
	assert(d->mmap(NULL, NULL, PLAT_PAGE, 3, pa.pa) == pa_page && !map_calls);
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE + 1, 3, pa.pa) == -E_INVAL);
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, 3, pa.pa + PLAT_PAGE) == -E_INVAL);
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, 3, m.iova) == -E_INVAL);
	assert((intptr_t)d->mmap(NULL, pa_page, PLAT_PAGE, 3, pa.pa) == -E_INVAL);
	assert(d->ioctl(NULL, VCU_SET_MMAP_TYPE, &select) == 0);
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, 3, pa.pa) == -E_INVAL);
	/* Its free carries the address in iova too, and the page's length. */
	struct mem_obj gone = { .iova = pa.pa, .len = PLAT_PAGE, .pa = pa.pa, .va = pa.va };
	short_result = 1;
	assert(d->ioctl(NULL, VCU_PA_FREE, &gone) == -E_IO && pa_releases == 0);
	short_result = 0;
	assert(!d->ioctl(NULL, VCU_PA_FREE, &gone) && !gone.pa && !gone.iova && pa_releases == 1);
	assert(d->ioctl(NULL, VCU_PA_FREE, &gone) == -E_INVAL);
	assert(d->ioctl(NULL, VCU_PA_FREE, &pa) == -E_INVAL && pa_releases == 1);
	map_calls = 0;
	assert(d->mmap(NULL, NULL, 4096, 3, 0x20000000) == dma);
	assert(d->mmap(NULL, NULL, 4096, 3, m.iova + 4096) == dma + 4096 && !map_calls);
	assert((intptr_t)d->mmap(NULL, NULL, 4097, 3, m.iova + 4096) == -E_INVAL);
	assert((intptr_t)d->mmap(NULL, NULL, 1, 3, 0x16000000) == -E_INVAL && map_calls == 2);
	/* A picture's buffer, by its whole address and without the bank. */
	assert(d->mmap(NULL, NULL, sizeof(native), 3, NATIVE_IOVA) == native);
	assert(d->mmap(NULL, NULL, PLAT_PAGE, 3, (uint32_t)NATIVE_IOVA + 2 * PLAT_PAGE) == native + 2 * PLAT_PAGE);
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, 3, NATIVE_IOVA + sizeof(native)) == -E_INVAL);
	assert((intptr_t)d->mmap(NULL, NULL, sizeof(native), 3, NATIVE_IOVA + PLAT_PAGE) == -E_INVAL);
	assert((intptr_t)d->mmap(NULL, native, PLAT_PAGE, 3, NATIVE_IOVA) == -E_INVAL && map_calls == 6);
	map_short_reply = 1;
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, 3, NATIVE_IOVA) == -E_IO);
	map_short_reply = 0;
	map_no_va = 1;
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, 3, NATIVE_IOVA) == -E_IO);
	map_no_va = 0;
	map_result = -E_ACCES;
	assert((intptr_t)d->mmap(NULL, NULL, PLAT_PAGE, 3, NATIVE_IOVA) == -E_ACCES);
	map_result = 0;
	select.map_type = MAP_TYPE_NONE;
	assert(!d->ioctl(NULL, VCU_SET_MMAP_TYPE, &select));
	assert(d->mmap(NULL, NULL, PLAT_PAGE, 3, MAP_SHMEM_MM_CACHEABLE_BASE + NATIVE_IOVA) == native);
	assert(!d->munmap(NULL, native, PLAT_PAGE));
	map_calls = 0;
	assert(d->mmap(NULL, NULL, 4096, 3, MAP_SHMEM_MM_BASE + m.iova) == dma && !map_calls);
	assert(!d->ioctl(NULL, VCU_CACHE_FLUSH_ALL, NULL) && flush_alls == 1);
	assert(d->ioctl(NULL, VCU_CACHE_FLUSH_BUFF, NULL) == -E_INVAL);
	/* The driver is given the whole address, the bank or not in the request. */
	m.iova = m.pa = 0x20000000;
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
	puts("VCU driver transport: shared memory, the stock library's buffer and page requests, GCE snapshots, VDEC register negotiation and simultaneous IPI receivers passed");
	return 0;
}
