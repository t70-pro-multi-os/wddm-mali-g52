// SPDX-License-Identifier: GPL-2.0
/*
 * fakevpud: a made-up stand-in for the stock codec daemon, so CI can run
 * vcuhost without proprietary files. It is an Android PIE built with no
 * C library, entered through bionic's __libc_init like the real one. It
 * reads LK's devinfo from the device tree as the stock codec library does
 * (and reports what it found), and it speaks /dev/vcu the way the stock
 * daemon does at start:
 *
 *   1. find its codec library's writable data in /proc/self/maps, copy it
 *      into the shared memory and map the shared memory over it;
 *   2. say hello on IPI_VCU_INIT with a firmware version and capabilities;
 *   3. serve the decoder's QUERY_CAP from a thread, answering with the
 *      address of a table in that data, and the decoder instances'
 *      messages (AP_IPIMSG_DEC_*) with the library's made-up decoder
 *      (fakedec.c);
 *   4. serve the encoder's QUERY_CAP and its instances' messages
 *      (AP_IPIMSG_ENC_*) from another, with the library's made-up encoder
 *      (fakeenc.c).
 *
 * The library's self-test result goes in the hello: the encoder
 * capability is its failure count, and the firmware version names the
 * first failure.
 */
#include "bionic.h"
#include "vcu_uapi.h"

extern struct mtk_video_fmt fake_formats[];
extern struct mtk_codec_framesizes fake_sizes[];
int fakecodec_selftest(char *why, size_t n);
int fakedec_message(int fd, const struct share_obj *msg, struct share_obj *out);
int fakeenc_message(int fd, const struct share_obj *msg, struct share_obj *out);

#define LOG(...) __android_log_print(4, "fakevpud", __VA_ARGS__)

static int vcu_fd = -1;

static int remap_shmem(void)
{
	char line[256];
	unsigned long start = 0, end = 0;
	FILE *f = fopen("/proc/self/maps", "r");
	void *tmp, *at;
	int found = 0;

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (strstr(line, "rw-p") && strstr(line, "libfakecodec.so")) {
			found = sscanf(line, "%lx-%lx", &start, &end) == 2;
			break;
		}
	fclose(f);
	if (!found || end <= start)
		return -1;
	tmp = mmap(0, end - start, PROT_READ | PROT_WRITE, MAP_SHARED, vcu_fd, (long)MAP_SHMEM_ALLOC_BASE);
	if (tmp == MAP_FAILED)
		return -1;
	memcpy(tmp, (void *)start, end - start);
	munmap(tmp, end - start);
	at = mmap((void *)start, end - start, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, vcu_fd,
		  (long)MAP_SHMEM_COMMIT_BASE);
	LOG("shared memory 0x%lx-0x%lx", start, end);
	return at == (void *)start ? 0 : -1;
}

/* As the stock decoder and encoder do: the first 404 bytes of LK's devinfo
 * from the device tree, whose word 3 holds their limits; no file means
 * their defaults. */
static void read_devinfo(void)
{
	unsigned char b[404];
	FILE *f = fopen("/proc/device-tree/chosen/atag,devinfo", "rb");
	size_t n;

	if (!f) {
		LOG("RESULT devinfo: no file");
		return;
	}
	n = fread(b, 1, sizeof(b), f);
	fclose(f);
	LOG("RESULT devinfo: %u bytes read, count %u, word 3 0x%08x", (unsigned)n,
	    n >= 4 ? (unsigned)(b[0] | b[1] << 8 | b[2] << 16 | (unsigned)b[3] << 24) : 0u,
	    n >= 20 ? (unsigned)(b[16] | b[17] << 8 | b[18] << 16 | (unsigned)b[19] << 24) : 0u);
}

static void *vdec_service(void *arg)
{
	(void)arg;
	for (;;) {
		struct share_obj in, out;
		struct vdec_ap_ipi_query_cap q;
		struct vdec_vcu_ipi_query_cap_ack ack;

		memset(&in, 0, sizeof(in));
		in.id = IPI_VDEC_COMMON;
		if (ioctl(vcu_fd, VCU_GET_OBJECT, &in) < 0) {
			LOG("VCU_GET_OBJECT failed");
			return 0;
		}
		memcpy(&q, in.share_buf, sizeof(q));
		if (q.h.msg_id != AP_IPIMSG_DEC_QUERY_CAP) {
			if (fakedec_message(vcu_fd, &in, &out))
				ioctl(vcu_fd, VCU_SET_OBJECT, &out);
			else
				LOG("message 0x%x not handled", q.h.msg_id);
			continue;
		}
		memset(&ack, 0, sizeof(ack));
		ack.h = q.h;
		ack.h.msg_id = VCU_IPIMSG_DEC_QUERY_CAP_DONE;
		ack.h.status = 0;
		ack.ap_data_addr = q.ap_data_addr;
		ack.id = q.id;
		if (q.id == GET_PARAM_VDEC_CAP_SUPPORTED_FORMATS)
			ack.vcu_data_addr = (uint64_t)(uintptr_t)fake_formats;
		else if (q.id == GET_PARAM_VDEC_CAP_FRAME_SIZES)
			ack.vcu_data_addr = (uint64_t)(uintptr_t)fake_sizes;
		else
			ack.h.status = -1;
		LOG("QUERY_CAP %u answered", q.id);
		memset(&out, 0, sizeof(out));
		out.id = IPI_VDEC_COMMON;
		out.len = sizeof(ack);
		memcpy(out.share_buf, &ack, sizeof(ack));
		ioctl(vcu_fd, VCU_SET_OBJECT, &out);
	}
}

/* The encoder instances' messages (AP_IPIMSG_ENC_*), with the library's
 * made-up encoder (fakeenc.c). */
static void *venc_service(void *arg)
{
	(void)arg;
	for (;;) {
		struct share_obj in, out;

		memset(&in, 0, sizeof(in));
		in.id = IPI_VENC_COMMON;
		if (ioctl(vcu_fd, VCU_GET_OBJECT, &in) < 0) {
			LOG("VCU_GET_OBJECT failed");
			return 0;
		}
		if (fakeenc_message(vcu_fd, &in, &out))
			ioctl(vcu_fd, VCU_SET_OBJECT, &out);
		else
			LOG("message 0x%x not handled", *(const uint32_t *)in.share_buf);
	}
}

int main(int argc, char **argv, char **envp)
{
	struct vcu_run_msg run;
	struct share_obj obj;
	char why[96];
	pthread_t t, te;
	int fails;

	(void)envp;
	if (argc != 2 || strcmp(argv[1], "-f")) {
		LOG("expected the arguments \"-f\", got %d", argc);
		return 2;
	}
	vcu_fd = open("/dev/vcu", O_RDWR);
	if (vcu_fd < 0) {
		LOG("cannot open /dev/vcu");
		return 1;
	}
	if (remap_shmem()) {
		LOG("shared memory remap failed");
		return 1;
	}
	read_devinfo();
	fails = fakecodec_selftest(why, sizeof(why));
	if (fails)
		LOG("self-test: %d failed, first: %s", fails, why);

	memset(&run, 0, sizeof(run));
	run.signaled = 1;
	if (fails)
		snprintf(run.fw_ver, sizeof(run.fw_ver), "%.15s", why);
	else
		snprintf(run.fw_ver, sizeof(run.fw_ver), "fake-%d.%d.%d", 1, 2, 3);
	run.dec_capability = 0x5a;
	run.enc_capability = (uint32_t)fails;
	if (pthread_create(&t, 0, vdec_service, 0) || pthread_create(&te, 0, venc_service, 0))
		return 1;
	memset(&obj, 0, sizeof(obj));
	obj.id = IPI_VCU_INIT;
	obj.len = sizeof(run);
	memcpy(obj.share_buf, &run, sizeof(run));
	ioctl(vcu_fd, VCU_SET_OBJECT, &obj);
	pthread_join(t, 0);
	pthread_join(te, 0);
	return 0;
}

static const struct {
	void *preinit, *init, *fini;
} structors;

__attribute__((used)) static void start_main(void *raw)
{
	__libc_init(raw, 0, main, &structors);
}

__asm__(".globl _start\n"
	"_start:\n"
	"	mov x0, sp\n"
	"	b start_main\n");
