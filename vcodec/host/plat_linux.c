// SPDX-License-Identifier: GPL-2.0
/*
 * Linux AArch64 platform layer: raw system calls, no C library.
 *
 * The codec host owns the thread register (TPIDR_EL0) on every thread it
 * runs: the stock code reads its stack guard through it, as bionic lays it
 * out. A C library would want the same register for its own TLS, so this
 * build has none; this file is the only place that talks to the kernel.
 */
#include "plat.h"

#define SYS_renameat 38
#define SYS_openat 56
#define SYS_close 57
#define SYS_lseek 62
#define SYS_read 63
#define SYS_write 64
#define SYS_exit 93
#define SYS_exit_group 94
#define SYS_futex 98
#define SYS_nanosleep 101
#define SYS_clock_gettime 113
#define SYS_sched_getaffinity 123
#define SYS_sched_yield 124
#define SYS_rt_sigaction 134
#define SYS_prctl 167
#define SYS_gettid 178
#define SYS_munmap 215
#define SYS_clone 220
#define SYS_mmap 222
#define SYS_mprotect 226
#define SYS_getrandom 278

static long sys6(long n, long a, long b, long c, long d, long e, long f)
{
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	register long x4 __asm__("x4") = e;
	register long x5 __asm__("x5") = f;
	__asm__ volatile("svc #0"
			 : "+r"(x0)
			 : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
			 : "memory", "cc");
	return x0;
}
#define sys0(n) sys6(n, 0, 0, 0, 0, 0, 0)
#define sys1(n, a) sys6(n, (long)(a), 0, 0, 0, 0, 0)
#define sys2(n, a, b) sys6(n, (long)(a), (long)(b), 0, 0, 0, 0)
#define sys3(n, a, b, c) sys6(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define sys4(n, a, b, c, d) sys6(n, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)

static int prot_of(int p)
{
	return ((p & PLAT_R) ? 1 : 0) | ((p & PLAT_W) ? 2 : 0) | ((p & PLAT_X) ? 4 : 0);
}

void *plat_reserve(size_t len)
{
	long r = sys6(SYS_mmap, 0, (long)len, 0 /* PROT_NONE */,
		      0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */ | 0x4000 /* NORESERVE */, -1, 0);
	return (r < 0 && r > -4096) ? NULL : (void *)r;
}

int plat_commit(void *p, size_t len, int prot)
{
	return (int)sys3(SYS_mprotect, p, len, prot_of(prot));
}

int plat_protect(void *p, size_t len, int prot)
{
	return (int)sys3(SYS_mprotect, p, len, prot_of(prot));
}

void plat_release(void *p, size_t len)
{
	sys2(SYS_munmap, p, len);
}

void *plat_map(size_t len, int prot)
{
	long r = sys6(SYS_mmap, 0, (long)len, prot_of(prot), 0x22, -1, 0);
	return (r < 0 && r > -4096) ? NULL : (void *)r;
}

void plat_flush_icache(void *p, size_t len)
{
	uintptr_t a, start = (uintptr_t)p, end = start + len;
	uint64_t ctr;
	size_t dline, iline;

	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	dline = (size_t)4 << ((ctr >> 16) & 15);
	iline = (size_t)4 << (ctr & 15);
	for (a = start & ~(uintptr_t)(dline - 1); a < end; a += dline)
		__asm__ volatile("dc cvau, %0" ::"r"(a) : "memory");
	__asm__ volatile("dsb ish" ::: "memory");
	for (a = start & ~(uintptr_t)(iline - 1); a < end; a += iline)
		__asm__ volatile("ic ivau, %0" ::"r"(a) : "memory");
	__asm__ volatile("dsb ish\nisb" ::: "memory");
}

int plat_wait32(volatile uint32_t *addr, uint32_t val, int64_t timeout_ns)
{
	struct { long s, ns; } ts, *tsp = 0;
	long r;

	if (timeout_ns >= 0) {
		ts.s = timeout_ns / 1000000000;
		ts.ns = timeout_ns % 1000000000;
		tsp = &ts;
	}
	r = sys4(SYS_futex, addr, 128 /* FUTEX_WAIT_PRIVATE */, val, tsp);
	return r == -110 ? -110 : 0;
}

void plat_wake32(volatile uint32_t *addr, int all)
{
	sys3(SYS_futex, addr, 129 /* FUTEX_WAKE_PRIVATE */, all ? 0x7fffffff : 1);
}

int64_t plat_clock_ns(int clock)
{
	struct { long s, ns; } ts;

	sys2(SYS_clock_gettime, clock == PLAT_CLOCK_REALTIME ? 0 : 1, &ts);
	return (int64_t)ts.s * 1000000000 + ts.ns;
}

void plat_sleep_ns(int64_t ns)
{
	struct { long s, ns; } ts = { ns / 1000000000, ns % 1000000000 };

	while (sys2(SYS_nanosleep, &ts, &ts) == -4)
		;
}

void plat_yield(void)
{
	sys0(SYS_sched_yield);
}

/* Threads: clone with the thread register set by the kernel. The child
 * starts on its own stack with fn and arg in the top two words. */
__attribute__((naked)) static long raw_clone(unsigned long flags, void *stack,
					     int *ptid, void *tls, int *ctid,
					     void (*fn)(void *), void *arg)
{
	__asm__ volatile(
		"stp x5, x6, [x1, #-16]!\n"
		"mov x8, #220\n"
		"svc #0\n"
		"cbz x0, 1f\n"
		"ret\n"
		"1:\n"
		"ldp x1, x0, [sp], #16\n"
		"mov x29, #0\n"
		"mov x30, #0\n"
		"blr x1\n"
		"mov x0, #0\n"
		"mov x8, #93\n"
		"svc #0\n"
		"brk #1\n");
}

struct plat_thread {
	void *stack;
	size_t len;
	volatile uint32_t ctid;		/* cleared by the kernel at exit */
	struct plat_thread *next;	/* detached, waiting to be freed */
};

static volatile uint32_t reap_lock;
static struct plat_thread *reap_list;

static void lock32(volatile uint32_t *l)
{
	while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))
		plat_wait32(l, 1, -1);
}

static void unlock32(volatile uint32_t *l)
{
	__atomic_store_n(l, 0, __ATOMIC_RELEASE);
	plat_wake32(l, 0);
}

static void reap(void)
{
	struct plat_thread **pp, *t;

	lock32(&reap_lock);
	for (pp = &reap_list; (t = *pp);) {
		if (__atomic_load_n(&t->ctid, __ATOMIC_ACQUIRE) == 0) {
			*pp = t->next;
			sys2(SYS_munmap, t->stack, t->len);
		} else {
			pp = &t->next;
		}
	}
	unlock32(&reap_lock);
}

struct plat_thread *plat_thread_start(size_t stack_size, void *tp,
				      void (*fn)(void *), void *arg, int *tid)
{
	size_t guard = 65536, len;
	char *mem;
	struct plat_thread *t;
	long r;

	reap();
	stack_size = (stack_size + PLAT_PAGE - 1) & ~(size_t)(PLAT_PAGE - 1);
	len = guard + stack_size + PLAT_PAGE;
	mem = plat_reserve(len);
	if (!mem)
		return 0;
	if (plat_commit(mem + guard, stack_size + PLAT_PAGE, PLAT_R | PLAT_W)) {
		plat_release(mem, len);
		return 0;
	}
	/* The bookkeeping lives in the page above the stack. */
	t = (struct plat_thread *)(mem + guard + stack_size);
	t->stack = mem;
	t->len = len;
	t->ctid = 1;
	t->next = 0;
	r = raw_clone(0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000 |
			      0x80000 | 0x100000 | 0x200000,
		      mem + guard + stack_size, (int *)&t->ctid, tp,
		      (int *)&t->ctid, fn, arg);
	if (r < 0) {
		plat_release(mem, len);
		return 0;
	}
	if (tid)
		*tid = (int)r;
	return t;
}

void plat_thread_join(struct plat_thread *t)
{
	uint32_t v;

	/* The kernel clears ctid as the thread exits and wakes it as a shared
	 * futex (CLONE_CHILD_CLEARTID), which does not wake a private wait:
	 * a joiner asleep before the exit would sleep for good. */
	while ((v = __atomic_load_n(&t->ctid, __ATOMIC_ACQUIRE)) != 0)
		sys4(SYS_futex, &t->ctid, 0 /* FUTEX_WAIT */, v, 0);
	sys2(SYS_munmap, t->stack, t->len);
}

void plat_thread_detach(struct plat_thread *t)
{
	lock32(&reap_lock);
	t->next = reap_list;
	reap_list = t;
	unlock32(&reap_lock);
}

void plat_thread_exit(void)
{
	for (;;)
		sys1(SYS_exit, 0);
}

int plat_gettid(void)
{
	return (int)sys0(SYS_gettid);
}

void plat_set_thread_name(const char *name)
{
	sys2(SYS_prctl, 15 /* PR_SET_NAME */, name);
}

/* The word 16 bytes below the thread register's target: below bionic's
 * lowest slot (-1), so the stock code never touches it. */
void plat_set_self(void *self)
{
	((void **)plat_get_tp())[-2] = self;
}

void *plat_get_self(void)
{
	void **tp = plat_get_tp();

	return tp ? tp[-2] : 0;
}

void plat_exit(int code)
{
	for (;;)
		sys1(SYS_exit_group, code);
}

void plat_log(const char *s, size_t n)
{
	while (n) {
		long r = sys3(SYS_write, 2, s, n);

		if (r == -4)
			continue;
		if (r <= 0)
			return;
		s += r;
		n -= (size_t)r;
	}
}

void plat_random(void *buf, size_t n)
{
	sys3(SYS_getrandom, buf, n, 0);
}

int plat_cpu_count(void)
{
	unsigned long mask[16] = { 0 };
	long r = sys3(SYS_sched_getaffinity, 0, sizeof(mask), mask);
	int n = 0;

	if (r <= 0)
		return 1;
	for (long i = 0; i < r / 8; i++)
		n += __builtin_popcountl(mask[i]);
	return n ? n : 1;
}

intptr_t plat_open(const char *path, int flags)
{
	return sys4(SYS_openat, -100 /* AT_FDCWD */, path, flags | 0x80000 /* CLOEXEC */, 0644);
}

int64_t plat_read(intptr_t h, void *buf, size_t n)
{
	long r;

	while ((r = sys3(SYS_read, h, buf, n)) == -4)
		;
	return r;
}

int64_t plat_write(intptr_t h, const void *buf, size_t n)
{
	long r;

	while ((r = sys3(SYS_write, h, buf, n)) == -4)
		;
	return r;
}

int64_t plat_seek(intptr_t h, int64_t off, int whence)
{
	return sys3(SYS_lseek, h, off, whence);
}

int plat_close(intptr_t h)
{
	return (int)sys1(SYS_close, h);
}

int plat_rename(const char *from, const char *to)
{
	return (int)sys4(SYS_renameat, -100 /* AT_FDCWD */, from, -100, to);
}

/* mtkvcu.sys is Windows's. */
intptr_t plat_vcu_open(void)
{
	return -19;	/* ENODEV */
}

int plat_vcu_ioctl(intptr_t h, uint32_t code, const void *in, uint32_t in_len, void *out, uint32_t out_len,
		   uint32_t *got)
{
	*got = 0;
	return -38;	/* ENOSYS */
}

void *plat_vcu_reg_map(intptr_t file, uint32_t offset, size_t len, int prot)
{
	(void)file;
	(void)offset;
	(void)len;
	(void)prot;
	return (void *)(intptr_t)-38;	/* ENOSYS */
}

int plat_vcu_reg_unmap(void *addr, size_t len)
{
	(void)addr;
	(void)len;
	return 0;
}

int64_t plat_file_size(intptr_t h)
{
	int64_t cur = plat_seek(h, 0, 1), end;

	if (cur < 0)
		return cur;
	end = plat_seek(h, 0, 2);
	plat_seek(h, cur, 0);
	return end;
}

/* Crash reports. */
static plat_crash_fn crash_fn;

static void on_signal(int sig, void *info, void *uctx)
{
	const unsigned char *uc = uctx;
	const uint64_t *x = (const uint64_t *)(uc + 176 + 8);
	uint64_t addr = *(const uint64_t *)((const char *)info + 16);
	static const char *names[32] = {
		[4] = "illegal instruction", [5] = "breakpoint",
		[6] = "abort", [7] = "bus error", [8] = "arithmetic fault",
		[11] = "segmentation fault",
	};

	if (crash_fn)
		crash_fn(x[32], x[30], x[31], addr,
			 (sig < 32 && names[sig]) ? names[sig] : "signal", x);
	plat_exit(128 + sig);
}

void plat_set_crash_handler(plat_crash_fn fn)
{
	static const int sigs[] = { 4, 5, 7, 8, 11 };
	struct {
		void *handler;
		unsigned long flags;
		void *restorer;
		unsigned long mask;
	} sa = { (void *)on_signal, 4 /* SA_SIGINFO */ | 0x80000000 /* RESETHAND */, 0, 0 };

	crash_fn = fn;
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		sys4(SYS_rt_sigaction, sigs[i], &sa, 0, 8);
}

/* Process entry: the kernel's initial stack is argc, argv, envp, auxv. */
int host_main(int argc, char **argv, char **envp);

__attribute__((used)) static void start_c(long *sp)
{
	int argc = (int)sp[0];
	char **argv = (char **)(sp + 1);

	plat_exit(host_main(argc, argv, argv + argc + 1));
}

__attribute__((naked)) void _start(void)
{
	__asm__ volatile("mov x29, #0\n"
			 "mov x30, #0\n"
			 "mov x0, sp\n"
			 "and sp, x0, #~15\n"
			 "bl start_c\n"
			 "brk #1\n");
}
