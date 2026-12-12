// SPDX-License-Identifier: GPL-2.0
/*
 * The rest of what the stock code imports from bionic and the Android
 * vendor libraries: errno, exit, time, signals, properties, logging, the
 * fortified string functions, maths, and the vendor helpers it links to
 * but does not need here (ION, perf locks, the secure-path loader), which
 * answer the way they do on a device without those features.
 */
#include "rt.h"

/* errno. */
int *sh___errno(void)
{
	return &rt_self()->err;
}

static int64_t err_ret(int64_t r)
{
	if (r < 0 && r > -4096) {
		rt_self()->err = (int)-r;
		return -1;
	}
	return r;
}

static const char *const err_names[] = {
	[0] = "Success", [E_PERM] = "Operation not permitted",
	[E_NOENT] = "No such file or directory", [E_SRCH] = "No such process",
	[E_INTR] = "Interrupted system call", [E_IO] = "I/O error",
	[E_BADF] = "Bad file descriptor", [E_AGAIN] = "Try again",
	[E_NOMEM] = "Out of memory", [E_ACCES] = "Permission denied",
	[E_FAULT] = "Bad address", [E_BUSY] = "Device or resource busy",
	[E_EXIST] = "File exists", [E_NODEV] = "No such device",
	[E_INVAL] = "Invalid argument", [E_MFILE] = "Too many open files",
	[E_NOTTY] = "Inappropriate ioctl for device", [E_RANGE] = "Result too large",
	[E_DEADLK] = "Resource deadlock would occur", [E_NOSYS] = "Function not implemented",
};

char *sh_strerror(int e)
{
	if (e >= 0 && e < (int)(sizeof(err_names) / sizeof(err_names[0])) && err_names[e])
		return (char *)err_names[e];
	if (e == E_TIMEDOUT)
		return (char *)"Connection timed out";
	return (char *)"Unknown error";
}

char *sh_strsignal(int s)
{
	static const char *const names[] = {
		"Unknown signal", "Hangup", "Interrupt", "Quit", "Illegal instruction",
		"Trace/breakpoint trap", "Aborted", "Bus error", "Floating point exception",
		"Killed", "User signal 1", "Segmentation fault", "User signal 2",
		"Broken pipe", "Alarm clock", "Terminated",
	};

	return (char *)(s > 0 && s < 16 ? names[s] : names[0]);
}

void sh_perror(const char *s)
{
	char line[512];

	rt_snprintf(line, sizeof(line), "%s%s%s", s ? s : "", s && *s ? ": " : "",
		    sh_strerror(rt_self()->err));
	rt_log_write(6, "stderr", line);
}

/* Exit. */
struct atexit_entry {
	void (*fn)(void *);
	void *arg;
	void *dso;
};
static struct atexit_entry atexits[256];
static int natexit;
static rt_lock atexit_lock;

void rt_atexit(void (*fn)(void *), void *arg, void *dso)
{
	rt_lock_take(&atexit_lock);
	if (natexit < 256)
		atexits[natexit++] = (struct atexit_entry){ fn, arg, dso };
	rt_lock_give(&atexit_lock);
}

int sh___cxa_atexit(void (*fn)(void *), void *arg, void *dso)
{
	rt_atexit(fn, arg, dso);
	return 0;
}

void sh___cxa_finalize(void *dso)
{
	int i;

	for (i = natexit - 1; i >= 0; i--) {
		if (atexits[i].fn && (!dso || atexits[i].dso == dso)) {
			void (*fn)(void *) = atexits[i].fn;

			atexits[i].fn = 0;
			fn(atexits[i].arg);
		}
	}
}

int sh___register_atfork(void (*a)(void), void (*b)(void), void (*c)(void), void *dso)
{
	(void)a, (void)b, (void)c, (void)dso;
	return 0;
}

void rt_exit(int code)
{
	sh___cxa_finalize(0);
	plat_exit(code);
}

void rt_abort(const char *why)
{
	rt_log_write(7, "vcuhost", why);
	plat_exit(134);
}

__attribute__((noreturn)) void sh_exit(int code)
{
	char m[64];

	rt_snprintf(m, sizeof(m), "exit(%d) from the stock code", code);
	rt_log_write(code ? 6 : 4, "vcuhost", m);
	rt_exit(code);
}

__attribute__((noreturn)) void sh_abort(void)
{
	char m[128];
	uintptr_t lr = (uintptr_t)__builtin_return_address(0);

	elf_describe(lr, m, sizeof(m));
	rt_log_write(7, "vcuhost", "abort() from the stock code, called from:");
	rt_abort(m);
}

__attribute__((noreturn)) void sh___stack_chk_fail(void)
{
	char m[128];

	elf_describe((uintptr_t)__builtin_return_address(0), m, sizeof(m));
	rt_log_write(7, "vcuhost", "stack corruption detected in:");
	rt_abort(m);
}

/* bionic's entry for executables: _start passes the kernel-style initial
 * stack (argc, argv, NULL, envp, NULL, auxv) and the executable's main. */
__attribute__((noreturn)) void sh___libc_init(void *raw, void (*onexit)(void),
					      int (*slingshot)(int, char **, char **),
					      const void *structors)
{
	int64_t *sp = raw;
	int argc = (int)sp[0];
	char **argv = (char **)(sp + 1);

	(void)onexit;
	(void)structors;
	sh_exit(slingshot(argc, argv, argv + argc + 1));
}

/* Time. */
struct bts {
	int64_t s, ns;
};

int sh_clock_gettime(int clk, struct bts *ts)
{
	int64_t ns = plat_clock_ns(clk == 0 || clk == 5 ? PLAT_CLOCK_REALTIME : PLAT_CLOCK_MONOTONIC);

	ts->s = ns / 1000000000;
	ts->ns = ns % 1000000000;
	return 0;
}

int sh_gettimeofday(struct bts *tv, void *tz)
{
	int64_t ns = plat_clock_ns(PLAT_CLOCK_REALTIME);

	(void)tz;
	if (tv) {
		tv->s = ns / 1000000000;
		tv->ns = ns / 1000 % 1000000;
	}
	return 0;
}

int sh_usleep(unsigned us)
{
	plat_sleep_ns((int64_t)us * 1000);
	return 0;
}

int sh_sched_yield(void)
{
	plat_yield();
	return 0;
}

int sh_sched_getaffinity(int pid, size_t n, unsigned char *set)
{
	int cpus = plat_cpu_count(), i;

	(void)pid;
	memset(set, 0, n);
	for (i = 0; i < cpus && i / 8 < (int)n; i++)
		set[i / 8] |= (unsigned char)(1u << (i % 8));
	return 0;
}

int sh_sched_setaffinity(int pid, size_t n, const void *set)
{
	(void)pid, (void)n, (void)set;
	return 0;
}

int sh_getpagesize(void)
{
	return PLAT_PAGE;
}

int sh_gettid(void)
{
	return rt_self()->tid;
}

int sh_prctl(int opt, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
	(void)a3, (void)a4, (void)a5;
	if (opt == 15 /* PR_SET_NAME */) {
		struct vthread *t = rt_self();

		rt_strlcpy(t->name, (const char *)a2, sizeof(t->name));
		plat_set_thread_name(t->name);
	}
	return 0;
}

/* Signals: handlers are accepted and never called (the host reports
 * crashes itself). */
int sh_sigemptyset(uint64_t *set)
{
	*set = 0;
	return 0;
}

int sh_sigaction(int sig, const void *act, void *old)
{
	(void)sig, (void)act;
	if (old)
		memset(old, 0, 32);
	return 0;
}

void *sh_signal(int sig, void *handler)
{
	(void)sig, (void)handler;
	return 0;
}

/* Files. open's third argument is there only with O_CREAT; reading it
 * as a plain argument is the same for an integer on both conventions. */
int sh_open(const char *path, int flags, unsigned mode)
{
	(void)mode;
	return (int)err_ret(vfs_open(path, flags));
}

int sh___open_2(const char *path, int flags)
{
	return sh_open(path, flags, 0);
}

int64_t sh_read(int fd, void *buf, size_t n)
{
	return err_ret(vfs_read(fd, buf, n));
}

int64_t sh_write(int fd, const void *buf, size_t n)
{
	return err_ret(vfs_write(fd, buf, n));
}

int sh_close(int fd)
{
	return (int)err_ret(vfs_close(fd));
}

int sh_ioctl(int fd, uint64_t req, void *arg)
{
	return (int)err_ret(vfs_ioctl(fd, req, arg));
}

void *sh_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off)
{
	void *p = vfs_mmap(addr, len, prot, flags, fd, (uint64_t)off);

	if ((intptr_t)p < 0 && (intptr_t)p > -4096) {
		rt_self()->err = (int)-(intptr_t)p;
		return (void *)-1;
	}
	return p;
}

int sh_munmap(void *p, size_t len)
{
	return (int)err_ret(vfs_munmap(p, len));
}

/* Memory. */
void *sh_malloc(size_t n) { return rt_malloc(n ? n : 1); }
void *sh_calloc(size_t a, size_t b) { return rt_calloc(a ? a : 1, b ? b : 1); }
void sh_free(void *p) { rt_free(p); }
void *sh_realloc(void *p, size_t n) { return rt_realloc(p, n ? n : 1); }
void *sh_memalign(size_t a, size_t n) { return rt_memalign(a, n ? n : 1); }

/* Fortified string functions: bionic aborts when the destination is too
 * small; so does the host. */
static void chk(int ok, const char *what)
{
	if (!ok)
		rt_abort(what);
}

void *sh___memcpy_chk(void *d, const void *s, size_t n, size_t dlen)
{
	chk(n <= dlen, "memcpy: prevented write past the end of a buffer");
	return memcpy(d, s, n);
}

void *sh___memset_chk(void *d, int c, size_t n, size_t dlen)
{
	chk(n <= dlen, "memset: prevented write past the end of a buffer");
	return memset(d, c, n);
}

size_t sh___strlen_chk(const char *s, size_t slen)
{
	size_t n = strlen(s);

	chk(slen == (size_t)-1 || n < slen, "strlen: read past the end of a buffer");
	return n;
}

char *sh___strncpy_chk(char *d, const char *s, size_t n, size_t dlen)
{
	chk(n <= dlen, "strncpy: prevented write past the end of a buffer");
	return strncpy(d, s, n);
}

char *sh___strncpy_chk2(char *d, const char *s, size_t n, size_t dlen, size_t slen)
{
	chk(n <= dlen, "strncpy: prevented write past the end of a buffer");
	if (n > slen) {
		size_t l = strnlen(s, slen);

		chk(l < slen, "strncpy: read past the end of a buffer");
	}
	return strncpy(d, s, n);
}

char *sh___strcat_chk(char *d, const char *s, size_t dlen)
{
	size_t a = strlen(d), b = strlen(s);

	chk(a + b < dlen, "strcat: prevented write past the end of a buffer");
	memcpy(d + a, s, b + 1);
	return d;
}

char *sh_strtok(char *s, const char *delim)
{
	struct vthread *t = rt_self();
	char *p, *start;

	p = s ? s : t->strtok_save;
	if (!p)
		return 0;
	while (*p && strchr(delim, *p))
		p++;
	if (!*p) {
		t->strtok_save = 0;
		return 0;
	}
	start = p;
	while (*p && !strchr(delim, *p))
		p++;
	if (*p)
		*p++ = 0;
	t->strtok_save = p;
	return start;
}

long long sh_atoll(const char *s)
{
	long long v = 0;
	int neg = 0;

	while (*s == ' ' || (*s >= '\t' && *s <= '\r'))
		s++;
	if (*s == '-' || *s == '+')
		neg = *s++ == '-';
	while (*s >= '0' && *s <= '9')
		v = v * 10 + (*s++ - '0');
	return neg ? -v : v;
}

int sh_atoi(const char *s)
{
	return (int)sh_atoll(s);
}

/* qsort: heapsort, in place, no allocation. */
static void swap_bytes(char *a, char *b, size_t n)
{
	while (n--) {
		char t = *a;

		*a++ = *b;
		*b++ = t;
	}
}

static void sift(char *base, size_t size, size_t start, size_t end,
		 int (*cmp)(const void *, const void *))
{
	size_t root = start;

	while (2 * root + 1 < end) {
		size_t child = 2 * root + 1, best = root;

		if (cmp(base + best * size, base + child * size) < 0)
			best = child;
		if (child + 1 < end && cmp(base + best * size, base + (child + 1) * size) < 0)
			best = child + 1;
		if (best == root)
			return;
		swap_bytes(base + root * size, base + best * size, size);
		root = best;
	}
}

void sh_qsort(void *b, size_t n, size_t size, int (*cmp)(const void *, const void *))
{
	char *base = b;
	size_t i;

	if (n < 2)
		return;
	for (i = n / 2; i-- > 0;)
		sift(base, size, i, n, cmp);
	for (i = n - 1; i > 0; i--) {
		swap_bytes(base, base + i * size, size);
		sift(base, size, 0, i, cmp);
	}
}

/* Maths: what the stock code imports, to double precision. */
double sh_sqrt(double x)
{
	return __builtin_sqrt(x);
}

static double frexp_(double x, int *e)
{
	union { double d; uint64_t u; } v = { x };
	int ex = (int)((v.u >> 52) & 0x7ff);

	if (!ex) {
		if (x == 0) {
			*e = 0;
			return x;
		}
		v.d = x * 18014398509481984.0; /* 2^54 */
		ex = (int)((v.u >> 52) & 0x7ff) - 54;
	}
	*e = ex - 1022;
	v.u = (v.u & ~(0x7ffull << 52)) | (1022ull << 52);
	return v.d;
}

static double ldexp_(double x, int e)
{
	union { double d; uint64_t u; } v;

	while (e > 1023) { x *= 8.98846567431158e307; e -= 1023; }
	while (e < -1022) { x *= 2.2250738585072014e-308; e += 1022; }
	v.u = (uint64_t)(e + 1023) << 52;
	return x * v.d;
}

double sh_log(double x)
{
	int e, k;
	double m, s, s2, t, sum;

	if (x != x || x < 0)
		return __builtin_nan("");
	if (x == 0)
		return -__builtin_inf();
	if (x > 1.7976931348623157e308)
		return x;
	m = frexp_(x, &e); /* x = m 2^e, 0.5 <= m < 1 */
	if (m < 0.70710678118654752) {
		m *= 2;
		e--;
	}
	/* log(m) = 2 atanh(s), s = (m-1)/(m+1), |s| < 0.172 */
	s = (m - 1) / (m + 1);
	s2 = s * s;
	t = s;
	sum = 0;
	for (k = 1; k < 40; k += 2) {
		sum += t / k;
		t *= s2;
	}
	return 2 * sum + e * 0.69314718055994530942;
}

double sh_log10(double x)
{
	return sh_log(x) * 0.43429448190325182765;
}

double sh_exp2(double x)
{
	double n, f, term, sum;
	int k;

	if (x != x)
		return x;
	if (x > 1024)
		return __builtin_inf();
	if (x < -1080)
		return 0;
	n = __builtin_floor(x + 0.5);
	f = (x - n) * 0.69314718055994530942; /* |f| <= ln2/2 */
	term = 1;
	sum = 1;
	for (k = 1; k < 25; k++) {
		term *= f / k;
		sum += term;
	}
	return ldexp_(sum, (int)n);
}

double sh_pow(double x, double y)
{
	double r;
	int neg = 0;

	if (y == 0)
		return 1;
	if (x == 0)
		return y > 0 ? 0 : __builtin_inf();
	if (x < 0) {
		double yi = __builtin_floor(y);

		if (yi != y)
			return __builtin_nan("");
		neg = ((int64_t)yi) & 1;
		x = -x;
	}
	/* Small integer powers exactly. */
	if (y == __builtin_floor(y) && y > -64 && y < 64) {
		int64_t n = (int64_t)(y < 0 ? -y : y);
		double b = x;

		r = 1;
		while (n) {
			if (n & 1)
				r *= b;
			b *= b;
			n >>= 1;
		}
		if (y < 0)
			r = 1 / r;
	} else {
		r = sh_exp2(y * sh_log(x) * 1.44269504088896340736);
	}
	return neg ? -r : r;
}

/* Properties. */
#define MAX_PROPS 64
static struct {
	char key[96];
	char value[92];
} props[MAX_PROPS];
static int nprops;

void prop_set(const char *key, const char *value)
{
	int i;

	for (i = 0; i < nprops; i++)
		if (!strcmp(props[i].key, key))
			break;
	if (i == MAX_PROPS)
		return;
	if (i == nprops)
		nprops++;
	rt_strlcpy(props[i].key, key, sizeof(props[i].key));
	rt_strlcpy(props[i].value, value, sizeof(props[i].value));
}

const char *prop_get(const char *key)
{
	for (int i = 0; i < nprops; i++)
		if (!strcmp(props[i].key, key))
			return props[i].value;
	return 0;
}

int sh_property_get(const char *key, char *value, const char *def)
{
	const char *v = prop_get(key);

	if (!v)
		v = def ? def : "";
	rt_strlcpy(value, v, 92);
	return (int)strlen(value);
}

/* Android log. */
int sh___android_log_vprint(int prio, const char *tag, const char *fmt, struct aapcs_va *ap)
{
	char msg[1024];

	if (prio < rt_log_level)
		return 0;
	fmt_snprintf_va(msg, sizeof(msg), fmt, ap);
	rt_log_write(prio, tag, msg);
	return 1;
}

/* Tracing: off. */
uint64_t sh_atrace_get_enabled_tags(void) { return 0; }
void sh_atrace_begin_body(const char *n) { (void)n; }
void sh_atrace_end_body(void) { }
void sh_atrace_int_body(const char *n, int32_t v) { (void)n, (void)v; }

/* ION does not exist on this kernel generation; the stock code allocates
 * through /dev/vcu. */
int sh_mt_ion_open(const char *name) { (void)name; rt_self()->err = E_NODEV; return -1; }
int sh_mt_ion_close(int fd) { (void)fd; return 0; }
int sh_ion_alloc(int fd, size_t len, size_t align, unsigned heap, unsigned flags, int *h)
{
	(void)fd, (void)len, (void)align, (void)heap, (void)flags, (void)h;
	return -E_NODEV;
}
int sh_ion_free(int fd, int h) { (void)fd, (void)h; return -E_NODEV; }
int sh_ion_share(int fd, int h, int *share) { (void)fd, (void)h, (void)share; return -E_NODEV; }
int sh_ion_share_close(int fd, int share) { (void)fd, (void)share; return 0; }
int sh_ion_custom_ioctl(int fd, unsigned cmd, void *arg) { (void)fd, (void)cmd, (void)arg; return -E_NODEV; }

/* MediaTek's perf service: no boost here. */
int sh_perf_lock_acq(int h, int dur, int *list, int n) { (void)dur, (void)list, (void)n; return h ? h : 1; }
int sh_perf_lock_rel(int h) { (void)h; return 0; }

/* The secure-path loader: there is no secure video path. */
int sh_sec_drv_base_check(void) { return -1; }
int sh_sec_drv_info_update(void) { return -1; }
