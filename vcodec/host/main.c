// SPDX-License-Identifier: GPL-2.0
/*
 * vcuhost: runs MediaTek's stock codec daemon (v3avpud-64b) and its
 * libraries, taken from the official firmware by tools/stock-vcodec, on a
 * host that is not Android.
 *
 *   vcuhost --root DIR [options]
 *
 *   --service        start under Windows SCM (first argument, with --driver)
 *   --root DIR        where tools/stock-vcodec put vendor/bin and vendor/lib64
 *   --driver          use the Windows VCU device and its own boot devinfo
 *   --fake            serve /dev/vcu from this process (no hardware)
 *   --check-session   with --fake: run INIT and DEINIT against the real
 *                     daemon without requesting a picture or a hardware lock
 *   --query-cap       with --fake: after the daemon's hello, ask it for the
 *                     decoder's and the encoder's formats and frame sizes
 *                     as the kernel does
 *   --decode PLAN     with --fake: after the hello, decode the access units
 *                     of PLAN through the decoder's AP side (vdec_drive.c)
 *   --codec N         the codec --decode opens (enum mtk_codec_type), H.264
 *                     when not given
 *   --encode SPEC     with --fake: after the hello, encode made-up frames as
 *                     SPEC says through the encoder's AP side (venc_drive.c)
 *   --load-only       load, relocate and run constructors, then stop
 *   --strict          an import nobody provides is an error at load
 *   --tpidr-test      check that TPIDR_EL0 keeps each thread's value
 *   --prop KEY=VALUE  answer property_get(KEY) with VALUE
 *   --devinfo FILE    serve FILE, LK's devinfo bytes, as the device tree's
 *                     /chosen atag,devinfo, as the service serves what
 *                     mtkvcu read from VCU0's DVIN
 *   --devinfo-driver  serve what mtkvcu read from VCU0's DVIN
 *                     (IOCTL_MTKVCU_DEVINFO), as the service will: run as
 *                     SYSTEM while no other service holds mtkvcu
 *   --log FILE        log to FILE instead of standard error
 *   --log-level N     2 verbose .. 7 fatal (default 4)
 *   --timeout-ms N    how long to wait for the daemon (default 10000)
 *
 * Exit status 0 when everything asked for happened.
 */
#include "rt.h"
#include "vcu_driver.h"
#include "vcu_fake.h"
#include "vcu_devinfo.h"
#include "mtkvcu_ioctl.h"

int elf_unresolved_count(void);
int vdec_drive(const char *plan, uint32_t codec, int64_t timeout_ms);
int venc_drive(const char *spec, int64_t timeout_ms);

/* LK's devinfo for the stock files (drivers/mtkvcu/vcu_devinfo.h): the
 * bytes of VCU0's DVIN, served as the device tree property the decoder,
 * the encoder and libvcodec_oal read. None, or bytes that are not LK's
 * devinfo: no file, as on a device without the property. */
static uint8_t devinfo[VCU_DEVINFO_MAX_BYTES];

static void serve_devinfo(const uint8_t *b, uint32_t n, const char *from)
{
	int32_t size = n <= VCU_DEVINFO_MAX_BYTES ? vcu_devinfo_size(b, n) : -1;

	if (size > 0) {
		memcpy(devinfo, b, (size_t)size);
		vfs_add_file("/proc/device-tree/chosen/atag,devinfo", (const char *)devinfo, (size_t)size);
		rt_logf("RESULT devinfo: %d bytes from %s, count %u, word 3 0x%08x", (int)size, from,
			vcu_devinfo_le32(devinfo),
			size >= (int32_t)(4 + 4 * (VCU_DEVINFO_CODEC_WORD + 1))
				? vcu_devinfo_le32(devinfo + 4 + 4 * VCU_DEVINFO_CODEC_WORD) : 0u);
	} else if (size == 0) {
		rt_logf("RESULT devinfo: none from %s, no file", from);
	} else {
		rt_logf("RESULT devinfo: %u bytes from %s are not LK's devinfo, no file", n, from);
	}
}

/* --devinfo: a host file of the bytes, read up to one byte past the most
 * DVIN can give. */
static int devinfo_file(const char *path)
{
	static uint8_t buf[VCU_DEVINFO_MAX_BYTES + 1];
	intptr_t h = plat_open(path, PLAT_O_RDONLY);
	int64_t n = 0, got = 0;

	if (h < 0) {
		rt_logf("cannot read %s", path);
		return -1;
	}
	while (got < (int64_t)sizeof(buf) && (n = plat_read(h, buf + got, sizeof(buf) - (size_t)got)) > 0)
		got += n;
	plat_close(h);
	if (n < 0) {
		rt_logf("cannot read %s", path);
		return -1;
	}
	serve_devinfo(buf, (uint32_t)got, path);
	return 0;
}

/* --devinfo-driver: the bytes mtkvcu kept, from the service's handle,
 * which is closed again so that the service can have it. */
static int devinfo_driver(void)
{
	static uint8_t buf[MTKVCU_DEVINFO_MAX];
	intptr_t h = plat_vcu_open();
	int32_t n;

	if (h < 0) {
		rt_logf("RESULT devinfo: cannot open mtkvcu (%d)", (int)h);
		return -1;
	}
	n = vcu_driver_devinfo(plat_vcu_ioctl, h, buf);
	plat_close(h);
	if (n < 0) {
		rt_logf("RESULT devinfo: IOCTL_MTKVCU_DEVINFO failed (%d)", (int)n);
		return -1;
	}
	serve_devinfo(buf, (uint32_t)n, "mtkvcu");
	return 0;
}

static void crash_report(uint64_t pc, uint64_t lr, uint64_t sp, uint64_t addr,
			 const char *what, const uint64_t *x)
{
	char a[160], b[160], line[512];
	int i;

	rt_snprintf(line, sizeof(line), "%s at %s, address 0x%llx, sp 0x%llx", what,
		    elf_describe((uintptr_t)pc, a, sizeof(a)), (unsigned long long)addr,
		    (unsigned long long)sp);
	rt_log_write(7, "crash", line);
	rt_snprintf(line, sizeof(line), "called from %s", elf_describe((uintptr_t)lr, b, sizeof(b)));
	rt_log_write(7, "crash", line);
	if (x) {
		for (i = 0; i < 30; i += 3) {
			rt_snprintf(line, sizeof(line), "x%-2d %016llx  x%-2d %016llx  x%-2d %016llx", i,
				    (unsigned long long)x[i], i + 1, (unsigned long long)x[i + 1], i + 2,
				    (unsigned long long)x[i + 2]);
			rt_log_write(7, "crash", line);
		}
	}
}

/* The daemon's process entry: bionic's _start reads argc, argv, envp and
 * auxv from sp, so the thread enters it with sp at a block laid out that
 * way, on its own stack. */
__attribute__((naked, noreturn)) static void enter_entry(uintptr_t entry, void *sp)
{
	__asm__ volatile("mov sp, x1\n"
			 "mov x29, #0\n"
			 "mov x30, #0\n"
			 "br x0\n");
}

static uintptr_t daemon_entry;
static char arg0[] = "/vendor/bin/v3avpud-64b";
static char arg1[] = "-f";

static void *daemon_thread(void *p)
{
	uint64_t block[16] __attribute__((aligned(16)));

	(void)p;
	memset(block, 0, sizeof(block));
	block[0] = 2;					/* argc */
	block[1] = (uint64_t)(uintptr_t)arg0;
	block[2] = (uint64_t)(uintptr_t)arg1;
	block[3] = 0;					/* argv end */
	block[4] = 0;					/* envp end */
	block[5] = 0;					/* AT_NULL */
	block[6] = 0;
	enter_entry(daemon_entry, block);
}

/* What the kernel's decoder and encoder drivers ask the daemon at probe. */
struct cap_query {
	uint32_t id;
	volatile uint32_t done;
	int status;
	unsigned char data[MTK_MAX_DEC_CODECS_SUPPORT * sizeof(struct mtk_codec_framesizes)];
	size_t len;
};

static struct cap_query *cur_query;

static int vdec_handler(void *data, unsigned len, void *priv)
{
	struct vdec_msg_head *h = data;

	(void)len, (void)priv;
	if (h->msg_id == VCU_IPIMSG_DEC_QUERY_CAP_DONE && cur_query) {
		struct vdec_vcu_ipi_query_cap_ack *a = data;
		size_t n = a->id == GET_PARAM_VDEC_CAP_SUPPORTED_FORMATS
				   ? MTK_MAX_DEC_CODECS_SUPPORT * sizeof(struct mtk_video_fmt)
			   : a->id == GET_PARAM_VDEC_CAP_FRAME_SIZES
				   ? MTK_MAX_DEC_CODECS_SUPPORT * sizeof(struct mtk_codec_framesizes)
				   : 0;
		void *src = vcu_fake_dm_addr(a->vcu_data_addr, n);

		cur_query->status = h->status;
		if (src && n && h->status == 0) {
			memcpy(cur_query->data, src, n);
			cur_query->len = n;
		} else if (!src) {
			rt_logf("query-cap: the answer's address 0x%llx is not in the shared memory",
				(unsigned long long)a->vcu_data_addr);
		}
		__atomic_store_n(&cur_query->done, 1, __ATOMIC_RELEASE);
		return 0;
	}
	rt_logf("vdec: message 0x%x from the daemon (status %d)", h->msg_id, h->status);
	return 0;
}

/* The encoder's answer: venc_vcu_if.c's handle_query_cap_ack_msg. */
static int venc_handler(void *data, unsigned len, void *priv)
{
	struct venc_msg_head *h = data;

	(void)len, (void)priv;
	if (h->msg_id == VCU_IPIMSG_ENC_QUERY_CAP_DONE && cur_query) {
		struct venc_vcu_ipi_query_cap_ack *a = data;
		size_t n = a->id == GET_PARAM_VENC_CAP_SUPPORTED_FORMATS
				   ? MTK_MAX_ENC_CODECS_SUPPORT * sizeof(struct mtk_video_fmt)
			   : a->id == GET_PARAM_VENC_CAP_FRAME_SIZES
				   ? MTK_MAX_ENC_CODECS_SUPPORT * sizeof(struct mtk_codec_framesizes)
				   : 0;
		void *src = a->id == cur_query->id ? vcu_fake_dm_addr(a->vcu_data_addr, n) : 0;

		cur_query->status = h->status;
		if (src && n && h->status == 0) {
			memcpy(cur_query->data, src, n);
			cur_query->len = n;
		} else if (h->status == 0) {
			cur_query->status = -E_IO;
			rt_logf("query-cap: the encoder's answer 0x%llx (id %u) is not in the shared memory",
				(unsigned long long)a->vcu_data_addr, a->id);
		}
		__atomic_store_n(&cur_query->done, 1, __ATOMIC_RELEASE);
		return 0;
	}
	rt_logf("venc: message 0x%x from the daemon (status %d)", h->msg_id, h->status);
	return 0;
}

static void fourcc(uint32_t f, char out[5])
{
	for (int i = 0; i < 4; i++) {
		char c = (char)(f >> (8 * i));

		out[i] = c >= 32 && c < 127 ? c : '?';
	}
	out[4] = 0;
}

static int query(int enc, uint32_t id, struct cap_query *q, int64_t timeout_ms)
{
	struct vdec_ap_ipi_query_cap msg;
	struct venc_ap_ipi_query_cap emsg;
	int r;

	memset(&msg, 0, sizeof(msg));
	memset(&emsg, 0, sizeof(emsg));
	memset(q, 0, sizeof(*q));
	msg.h.msg_id = AP_IPIMSG_DEC_QUERY_CAP;
	msg.h.ctx_id = 1;
	msg.h.ap_inst_addr = 1;
	msg.id = id;
	emsg.h.msg_id = AP_IPIMSG_ENC_QUERY_CAP;
	emsg.h.ctx_id = 1;
	emsg.h.ap_inst_addr = 1;
	emsg.id = id;
	q->id = id;
	cur_query = q;
	r = enc ? vcu_fake_send(IPI_VENC_COMMON, &emsg, sizeof(emsg), timeout_ms)
		: vcu_fake_send(IPI_VDEC_COMMON, &msg, sizeof(msg), timeout_ms);
	cur_query = 0;
	if (r)
		return r;
	return q->done ? q->status : -E_IO;
}

/* One side's formats and frame sizes, as RESULT lines with the prefix. */
static int list_caps(int enc, const char *prefix, struct cap_query *q, int64_t timeout_ms)
{
	unsigned max = enc ? MTK_MAX_ENC_CODECS_SUPPORT : MTK_MAX_DEC_CODECS_SUPPORT;
	char fc[5], line[256];
	unsigned i, n;
	int r;

	r = query(enc, enc ? GET_PARAM_VENC_CAP_SUPPORTED_FORMATS : GET_PARAM_VDEC_CAP_SUPPORTED_FORMATS, q,
		  timeout_ms);
	if (r) {
		rt_logf("RESULT %sQUERY_CAP formats failed: %d", prefix, r);
		return 1;
	}
	for (i = n = 0; i < max; i++) {
		const struct mtk_video_fmt *f = (const struct mtk_video_fmt *)q->data + i;

		if (!f->fourcc)
			continue;
		fourcc(f->fourcc, fc);
		rt_snprintf(line, sizeof(line), "RESULT %sformat %s type %u planes %u", prefix, fc, f->type,
			    f->num_planes);
		rt_log_write(4, "vcuhost", line);
		n++;
	}
	if (!n) {
		rt_logf("RESULT %sQUERY_CAP formats: none", prefix);
		return 1;
	}
	r = query(enc, enc ? GET_PARAM_VENC_CAP_FRAME_SIZES : GET_PARAM_VDEC_CAP_FRAME_SIZES, q, timeout_ms);
	if (r) {
		rt_logf("RESULT %sQUERY_CAP frame sizes failed: %d", prefix, r);
		return 1;
	}
	for (i = 0; i < max; i++) {
		const struct mtk_codec_framesizes *s = (const struct mtk_codec_framesizes *)q->data + i;

		if (!s->fourcc)
			continue;
		fourcc(s->fourcc, fc);
		rt_snprintf(line, sizeof(line),
			    "RESULT %ssize %s profile %u level %u: %ux%u to %ux%u, step %u/%u", prefix, fc,
			    s->profile, s->level, s->stepwise.min_width, s->stepwise.min_height,
			    s->stepwise.max_width, s->stepwise.max_height, s->stepwise.step_width,
			    s->stepwise.step_height);
		rt_log_write(4, "vcuhost", line);
	}
	return 0;
}

static int run_query_cap(int64_t timeout_ms)
{
	static struct cap_query q;
	struct vcu_run_msg run;
	int r;

	r = vcu_fake_wait_run(timeout_ms, &run);
	if (r) {
		rt_logf("RESULT the daemon did not say hello (IPI_VCU_INIT) in %lld ms", (long long)timeout_ms);
		return 1;
	}
	rt_logf("RESULT hello: firmware \"%s\", decoder capability 0x%x, encoder capability 0x%x",
		run.fw_ver, run.dec_capability, run.enc_capability);
	vcu_fake_register(IPI_VDEC_COMMON, vdec_handler, 0);
	vcu_fake_register(IPI_VDEC_RESOURCE, vdec_handler, 0);
	if (list_caps(0, "", &q, timeout_ms))
		return 1;
	vcu_fake_register(IPI_VENC_COMMON, venc_handler, 0);
	return list_caps(1, "encoder ", &q, timeout_ms);
}

/* TPIDR_EL0 across switches: each thread keeps its own value through
 * yields, sleeps, waits and system calls. */
static volatile uint32_t tp_bad, tp_go;

static void *tp_thread(void *p)
{
	uintptr_t mine = (uintptr_t)plat_get_tp();
	int i;

	(void)p;
	while (!__atomic_load_n(&tp_go, __ATOMIC_ACQUIRE))
		plat_wait32(&tp_go, 0, -1);
	for (i = 0; i < 20000; i++) {
		if (i % 7 == 0)
			plat_yield();
		if (i % 1000 == 0)
			plat_sleep_ns(100000);
		if (i % 13 == 0)
			plat_clock_ns(PLAT_CLOCK_MONOTONIC);
		if ((uintptr_t)plat_get_tp() != mine) {
			__atomic_add_fetch(&tp_bad, 1, __ATOMIC_RELAXED);
			break;
		}
	}
	return 0;
}

static int tpidr_test(void)
{
	struct vthread *t[16];
	int i, n = plat_cpu_count() * 2;
	uintptr_t main_tp = (uintptr_t)plat_get_tp();

	if (n > 16)
		n = 16;
	for (i = 0; i < n; i++)
		if (rt_thread_create(&t[i], 0, 0, tp_thread, 0, "tptest"))
			return 1;
	__atomic_store_n(&tp_go, 1, __ATOMIC_RELEASE);
	plat_wake32(&tp_go, 1);
	for (i = 0; i < n; i++)
		rt_thread_join(t[i], 0);
	if ((uintptr_t)plat_get_tp() != main_tp)
		tp_bad++;
	rt_logf("RESULT tpidr: %d threads, %u lost their TPIDR_EL0 value", n, tp_bad);
	return tp_bad ? 1 : 0;
}

static int parse_int(const char *s)
{
	int v = 0;

	while (*s >= '0' && *s <= '9')
		v = v * 10 + (*s++ - '0');
	return v;
}

static int driver_transport_start(int managed)
{
	static uint8_t buf[MTKVCU_DEVINFO_MAX];
	int waiting = 0;

	for (;;) {
		intptr_t file = plat_vcu_open();
		int32_t n = file < 0 ? (int32_t)file : vcu_driver_devinfo(plat_vcu_ioctl, file, buf);

		if (file >= 0) {
			if (n >= 0) {
				if (vcu_service_start(file) < 0) {
					plat_close(file);
					rt_logf("cannot initialize mtkvcu transport");
					return -E_IO;
				}
				if (managed)
					rt_logf("mtkvcu transport attached");
				serve_devinfo(buf, (uint32_t)n, "mtkvcu");
				return 0;
			}
			plat_close(file);
		}
		if (!managed || (n != -E_NODEV && n != -E_BUSY && n != -E_AGAIN)) {
			rt_logf(file < 0 ? "cannot open mtkvcu (%d)" : "cannot read mtkvcu boot data (%d)", (int)n);
			return n;
		}
		if (!waiting) {
			rt_logf("waiting for mtkvcu (%d)", (int)n);
			waiting = 1;
		}
		n = plat_service_wait(1000);
		if (n)
			return n > 0 ? -E_INTR : -E_IO;
	}
}

int host_main(int argc, char **argv, char **envp)
{
	const char *root = 0, *log = 0, *devinfo_path = 0, *plan = 0, *enc = 0;
	int driver = 0, fake = 0, session = 0, query_cap = 0, load_only = 0, tp_test = 0, from_driver = 0, i;
	int64_t timeout_ms = 10000;
	uint32_t codec = VDEC_H264;
	struct elfobj *exe;
	struct vthread *d;
	int managed = plat_service_active();

	(void)envp;
	rt_thread_init_main();
	plat_set_crash_handler(crash_report);
	for (i = 1; i < argc; i++) {
		const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : 0;

		if (!strcmp(a, "--root") && v) root = v, i++;
		else if (!strcmp(a, "--log") && v) log = v, i++;
		else if (!strcmp(a, "--devinfo") && v) devinfo_path = v, i++;
		else if (!strcmp(a, "--decode") && v) plan = v, i++;
		else if (!strcmp(a, "--encode") && v) enc = v, i++;
		else if (!strcmp(a, "--codec") && v) codec = (uint32_t)parse_int(v), i++;
		else if (!strcmp(a, "--log-level") && v) rt_log_level = parse_int(v), i++;
		else if (!strcmp(a, "--timeout-ms") && v) timeout_ms = parse_int(v), i++;
		else if (!strcmp(a, "--prop") && v) {
			char *eq = strchr(v, '=');

			if (eq) {
				*eq = 0;
				prop_set(v, eq + 1);
			}
			i++;
		} else if (!strcmp(a, "--fake")) fake = 1;
		else if (!strcmp(a, "--driver")) driver = 1;
		else if (!strcmp(a, "--devinfo-driver")) from_driver = 1;
		else if (!strcmp(a, "--query-cap")) query_cap = 1;
		else if (!strcmp(a, "--check-session")) session = 1;
		else if (!strcmp(a, "--load-only")) load_only = 1;
		else if (!strcmp(a, "--strict")) elf_strict = 1;
		else if (!strcmp(a, "--tpidr-test")) tp_test = 1;
		else {
			rt_logf("unknown argument %s", a);
			return 2;
		}
	}
	if (log) {
		if (managed) {
			/* Windows starts a daemon that ended again: keep what
			 * that one said. */
			char old[1024];

			rt_snprintf(old, sizeof(old), "%s.old", log);
			(void)plat_rename(log, old);
		}
		rt_log_file = plat_open(log, PLAT_O_WRONLY | PLAT_O_CREAT | PLAT_O_TRUNC);
		if (rt_log_file < 0) {
			rt_log_file = -1;
			rt_logf("cannot write %s", log);
			return 2;
		}
	}
	if (managed && (!driver || tp_test)) {
		rt_logf("MtkVcodec requires --driver");
		return 2;
	}
	if (tp_test)
		return tpidr_test();
	if (!root) {
		rt_logf("--root is needed");
		return 2;
	}
	vfs_set_root(root);
	vfs_add_gen_file("/proc/self/maps", elf_maps_text);
	/* The stock device tree's root model (drv_getchipname reads it). */
	vfs_add_file("/proc/device-tree/model", "MT6789", 7);
	if (driver == fake || (driver && (from_driver || devinfo_path || query_cap || plan || enc || load_only)) ||
	    (session && (!fake || plan || enc || load_only || query_cap))) {
		rt_logf("select exactly one transport. --driver takes its devinfo from mtkvcu and accepts no model commands");
		return 2;
	}
	if (devinfo_path && from_driver) {
		rt_logf("--devinfo and --devinfo-driver: one or the other");
		return 2;
	}
	if ((devinfo_path && devinfo_file(devinfo_path)) || (from_driver && devinfo_driver()))
		return 2;
	if (managed) {
		elf_strict = 1;
		if (plat_service_ready())
			return 1;
	}
	if (fake) {
		vcu_fake_init();
		vcu_fake_add_devices();
	} else {
		int r = driver_transport_start(managed);

		if (r)
			return r == -E_INTR ? 0 : 1;
	}
	if (managed) {
		int stopped = plat_service_wait(0);

		if (stopped)
			return stopped < 0 ? 1 : 0;
	}

	exe = elf_load("/vendor/bin/v3avpud-64b", 1);
	if (!exe) {
		rt_logf("RESULT load failed: %s", elf_error());
		return 1;
	}
	rt_logf("RESULT loaded and relocated, %d imports not provided", elf_unresolved_count());
	if (elf_strict && elf_unresolved_count())
		return 1;
	elf_run_init(exe);
	rt_logf("RESULT constructors ran");
	if (load_only)
		return 0;

	daemon_entry = elf_entry(exe);
	if (rt_thread_create(&d, 8 * 1024 * 1024, 1, daemon_thread, 0, "v3avpud-64b")) {
		rt_logf("cannot start the daemon's thread");
		return 1;
	}
	if (query_cap) {
		int r = run_query_cap(timeout_ms);

		rt_logf("ioctls: set %llu get %llu alloc %llu free %llu gce %llu",
			(unsigned long long)vcu_fake_count(0), (unsigned long long)vcu_fake_count(10),
			(unsigned long long)vcu_fake_count(1), (unsigned long long)vcu_fake_count(2),
			(unsigned long long)vcu_fake_count(8));
		plat_exit(r);
	}
	if (plan || session)
		plat_exit(vdec_drive(plan, codec, timeout_ms));
	if (enc)
		plat_exit(venc_drive(enc, timeout_ms));
	if (managed)
		return plat_service_wait(UINT32_MAX) > 0 ? 0 : 1;
	for (;;)
		plat_sleep_ns(1000000000);
}
