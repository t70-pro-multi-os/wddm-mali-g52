/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What the codec host needs from the operating system under it.
 *
 * Two implementations: plat_linux.c (raw system calls, no C library, so the
 * thread register is the host's alone) and plat_win.c (kernel32 only). The
 * rest of the host is the same code on both.
 */
#ifndef VCH_PLAT_H
#define VCH_PLAT_H

#include <stddef.h>
#include <stdint.h>

#define PLAT_R 1
#define PLAT_W 2
#define PLAT_X 4
#define PLAT_WC 8	/* plat_map only: past the caches, for memory a device shares */

#define PLAT_PAGE 4096u

/* Address space. */
void *plat_reserve(size_t len);			/* no access; NULL on failure */
int plat_commit(void *p, size_t len, int prot);	/* 0 or -errno */
int plat_protect(void *p, size_t len, int prot);
void plat_release(void *p, size_t len);		/* whole reservation */
void *plat_map(size_t len, int prot);		/* reserve + commit */
void plat_flush_icache(void *p, size_t len);

/* Waiting on a 32-bit word. timeout_ns < 0: forever. 0 or -ETIMEDOUT. */
int plat_wait32(volatile uint32_t *addr, uint32_t val, int64_t timeout_ns);
void plat_wake32(volatile uint32_t *addr, int all);

/* Time. */
#define PLAT_CLOCK_MONOTONIC 0
#define PLAT_CLOCK_REALTIME 1
int64_t plat_clock_ns(int clock);
void plat_sleep_ns(int64_t ns);
void plat_yield(void);

/* Threads. The new thread runs fn(arg) with TPIDR_EL0 = tp and a stack of
 * stack_size bytes that is wholly committed (code built for Linux does not
 * probe its stack); when fn returns the thread ends. *tid gets the thread's
 * id. Every started thread is either joined or detached once. */
struct plat_thread;
struct plat_thread *plat_thread_start(size_t stack_size, void *tp,
				      void (*fn)(void *), void *arg, int *tid);
void plat_thread_join(struct plat_thread *t);
void plat_thread_detach(struct plat_thread *t);
__attribute__((noreturn)) void plat_thread_exit(void);
int plat_gettid(void);
void plat_set_thread_name(const char *name);
/* The runtime's per-thread pointer (not the thread register). */
void plat_set_self(void *self);
void *plat_get_self(void);

/* Process. */
__attribute__((noreturn)) void plat_exit(int code);
void plat_log(const char *s, size_t n);		/* standard error */
void plat_random(void *buf, size_t n);
int plat_cpu_count(void);

/* SCM is optional. A service wait returns 1 on stop, 0 on timeout or -1
 * on failure. UINT32_MAX waits indefinitely. */
#ifdef _WIN32
int plat_windows_main(int argc, char **argv, char **envp);
int plat_service_active(void);
int plat_service_ready(void);
int plat_service_wait(uint32_t ms);
#else
static inline int plat_service_active(void) { return 0; }
static inline int plat_service_ready(void) { return -1; }
static inline int plat_service_wait(uint32_t ms) { (void)ms; return -1; }
#endif

/* Host files, by host path (UTF-8). Results are -errno on failure. */
#define PLAT_O_RDONLY 0
#define PLAT_O_WRONLY 1
#define PLAT_O_RDWR 2
#define PLAT_O_CREAT 0x40
#define PLAT_O_TRUNC 0x200
#define PLAT_O_APPEND 0x400
intptr_t plat_open(const char *path, int flags);
int64_t plat_read(intptr_t h, void *buf, size_t n);
int64_t plat_write(intptr_t h, const void *buf, size_t n);
int64_t plat_seek(intptr_t h, int64_t off, int whence);
int plat_close(intptr_t h);
int64_t plat_file_size(intptr_t h);
int plat_rename(const char *from, const char *to);	/* over what is there */

/* mtkvcu.sys's service interface (vcodec/include/mtkvcu_ioctl.h): the
 * first device that has it, opened as the codec service; plat_close closes
 * it. -ENODEV without one; -EBUSY while another service holds it; -EACCES
 * when not run as SYSTEM. */
intptr_t plat_vcu_open(void);
/* One DeviceIoControl: 0 and *got the bytes returned, or -errno. */
int plat_vcu_ioctl(intptr_t h, uint32_t code, const void *in, uint32_t in_len, void *out, uint32_t out_len,
		   uint32_t *got);


/* Private marker for a page-aligned VDEC aperture window after ABI negotiation.
 * Keep the service handle open until its markers have been unmapped.
 * Map returns a pointer or -errno as a pointer. Unmap returns 1 for an
 * exact removal, 0 for an unrelated range, or -errno. */
void *plat_vcu_reg_map(intptr_t file, uint32_t offset, size_t len, int prot);
int plat_vcu_reg_unmap(void *addr, size_t len);

/* Crash reports: the handler gets the faulting pc, lr, sp, address and a
 * short description, and decides what to print; then the process ends. */
typedef void (*plat_crash_fn)(uint64_t pc, uint64_t lr, uint64_t sp,
			      uint64_t addr, const char *what,
			      const uint64_t *x /* x0..x30, or NULL */);
void plat_set_crash_handler(plat_crash_fn fn);

/* The thread register. */
static inline void plat_set_tp(void *tp)
{
	__asm__ volatile("msr tpidr_el0, %0" ::"r"(tp) : "memory");
}
static inline void *plat_get_tp(void)
{
	void *tp;
	__asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
	return tp;
}

#endif
