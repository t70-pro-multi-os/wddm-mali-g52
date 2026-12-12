// SPDX-License-Identifier: GPL-2.0
/*
 * The host functions the stock code imports, by name.
 *
 * Fixed arguments pass the same way under AAPCS64 and the Windows ARM64
 * convention, so most entries are plain C functions. Variadic calls differ
 * (AAPCS64 passes floating-point varargs in v0-v7, Windows in x registers),
 * so the variadic imports go through trampolines that keep the stock
 * caller's registers and stack as they are and hand the C function an
 * AAPCS64 va_list over them, as a Linux callee's va_start would build.
 */
#include "rt.h"

/* VA_TRAMP(name, impl, n): n fixed integer arguments. The frame holds
 * x0-x7 (64 bytes), q0-q7 (128), the va_list (32) and fp/lr (16). */
#define STR_(x) #x
#define STR(x) STR_(x)
#define VA_TRAMP(name, impl, n, groffs)                                        \
	__asm__(".text\n"                                                      \
		".p2align 2\n"                                                 \
		".globl " #name "\n" #name ":\n"                               \
		"sub sp, sp, #240\n"                                           \
		"stp x29, x30, [sp, #224]\n"                                   \
		"add x29, sp, #224\n"                                          \
		"stp x0, x1, [sp, #0]\n"                                       \
		"stp x2, x3, [sp, #16]\n"                                      \
		"stp x4, x5, [sp, #32]\n"                                      \
		"stp x6, x7, [sp, #48]\n"                                      \
		"stp q0, q1, [sp, #64]\n"                                      \
		"stp q2, q3, [sp, #96]\n"                                      \
		"stp q4, q5, [sp, #128]\n"                                     \
		"stp q6, q7, [sp, #160]\n"                                     \
		"add x9, sp, #240\n"   /* __stack: the caller's stack args */  \
		"str x9, [sp, #192]\n"                                         \
		"add x9, sp, #64\n"    /* __gr_top */                          \
		"str x9, [sp, #200]\n"                                         \
		"add x9, sp, #192\n"   /* __vr_top */                          \
		"str x9, [sp, #208]\n"                                         \
		"mov w9, #" #groffs "\n" /* __gr_offs: -(8 - n) * 8 */          \
		"str w9, [sp, #216]\n"                                         \
		"mov w9, #-128\n"      /* __vr_offs */                         \
		"str w9, [sp, #220]\n"                                         \
		"add x" #n ", sp, #192\n"                                      \
		"bl " #impl "\n"                                               \
		"ldp x29, x30, [sp, #224]\n"                                   \
		"add sp, sp, #240\n"                                           \
		"ret\n")

struct vfile;
extern struct vfile *sh_stdout, *sh_stderr;
int sh_vfprintf(struct vfile *f, const char *fmt, struct aapcs_va *ap);
int sh_vfscanf(struct vfile *f, const char *fmt, struct aapcs_va *ap);
int sh_vsscanf(const char *str, const char *fmt, struct aapcs_va *ap);
int sh___android_log_vprint(int prio, const char *tag, const char *fmt, struct aapcs_va *ap);

int va_printf(const char *fmt, struct aapcs_va *ap)
{
	return sh_vfprintf(sh_stdout, fmt, ap);
}

int va_fprintf(struct vfile *f, const char *fmt, struct aapcs_va *ap)
{
	return sh_vfprintf(f, fmt, ap);
}

int va_sscanf(const char *s, const char *fmt, struct aapcs_va *ap)
{
	return sh_vsscanf(s, fmt, ap);
}

int va_fscanf(struct vfile *f, const char *fmt, struct aapcs_va *ap)
{
	return sh_vfscanf(f, fmt, ap);
}

int va_android_log_print(int prio, const char *tag, const char *fmt, struct aapcs_va *ap)
{
	return sh___android_log_vprint(prio, tag, fmt, ap);
}

int va_snprintf(char *buf, size_t n, const char *fmt, struct aapcs_va *ap)
{
	return fmt_snprintf_va(buf, n, fmt, ap);
}

int va_sprintf(char *buf, const char *fmt, struct aapcs_va *ap)
{
	return fmt_snprintf_va(buf, (size_t)1 << 30, fmt, ap);
}

VA_TRAMP(tr_printf, va_printf, 1, -56);
VA_TRAMP(tr_fprintf, va_fprintf, 2, -48);
VA_TRAMP(tr_sscanf, va_sscanf, 2, -48);
VA_TRAMP(tr_fscanf, va_fscanf, 2, -48);
VA_TRAMP(tr_android_log_print, va_android_log_print, 3, -40);
VA_TRAMP(tr_snprintf, va_snprintf, 3, -40);
VA_TRAMP(tr_sprintf, va_sprintf, 2, -48);
extern char tr_printf[], tr_fprintf[], tr_sscanf[], tr_fscanf[], tr_android_log_print[],
	tr_snprintf[], tr_sprintf[];

/* va_list functions: the stock caller passes its va_list by reference. */
int sh_vsnprintf(char *buf, size_t n, const char *fmt, struct aapcs_va *ap)
{
	struct aapcs_va copy = *ap;

	return fmt_snprintf_va(buf, n, fmt, &copy);
}

int sh_vsprintf(char *buf, const char *fmt, struct aapcs_va *ap)
{
	struct aapcs_va copy = *ap;

	return fmt_snprintf_va(buf, (size_t)1 << 30, fmt, &copy);
}

int sh___vsnprintf_chk(char *buf, size_t n, int flags, size_t slen, const char *fmt,
		       struct aapcs_va *ap)
{
	(void)flags;
	if (n > slen)
		rt_abort("vsnprintf: prevented write past the end of a buffer");
	return sh_vsnprintf(buf, n, fmt, ap);
}

int sh___vsprintf_chk(char *buf, int flags, size_t slen, const char *fmt, struct aapcs_va *ap)
{
	struct aapcs_va copy = *ap;
	int r;

	(void)flags;
	r = fmt_snprintf_va(buf, slen, fmt, &copy);
	if (r >= 0 && (size_t)r >= slen)
		rt_abort("vsprintf: prevented write past the end of a buffer");
	return r;
}

/* dlopen and friends, over elf.c. */
static char dl_error[256];

void *sh_dlopen(const char *name, int flags)
{
	struct elfobj *o;

	(void)flags;
	if (!name)
		return elf_load("/vendor/bin/v3avpud-64b", 1);
	{
		const char *b = strrchr(name, '/');

		if (shim_is_host_lib(b ? b + 1 : name))
			return elf_load("/vendor/bin/v3avpud-64b", 1);
	}
	o = elf_load(name, 0);
	if (!o) {
		rt_snprintf(dl_error, sizeof(dl_error), "dlopen failed: %s", elf_error());
		return 0;
	}
	elf_run_init(o);
	return o;
}

void *sh_dlsym(void *h, const char *name)
{
	void *p;

	if (!h || h == (void *)-1)
		p = elf_sym_global(name);
	else
		p = elf_sym(h, name);
	if (!p)
		rt_snprintf(dl_error, sizeof(dl_error), "undefined symbol: %s", name);
	return p;
}

int sh_dlclose(void *h)
{
	(void)h;
	return 0;
}

char *sh_dlerror(void)
{
	static char out[256];

	if (!dl_error[0])
		return 0;
	memcpy(out, dl_error, sizeof(out));
	dl_error[0] = 0;
	return out;
}

/* Everything else the shims define in the rt_*.c files. */
#define D(n) extern char sh_##n[];
D(__errno) D(strerror) D(strsignal) D(perror) D(__cxa_atexit) D(__cxa_finalize)
D(__register_atfork) D(exit) D(abort) D(__stack_chk_fail) D(__libc_init)
D(clock_gettime) D(gettimeofday) D(usleep) D(sched_yield) D(sched_getaffinity)
D(sched_setaffinity) D(getpagesize) D(gettid) D(prctl) D(sigemptyset) D(sigaction)
D(signal) D(open) D(__open_2) D(read) D(write) D(close) D(ioctl) D(mmap) D(munmap)
D(malloc) D(calloc) D(realloc) D(free) D(memalign) D(__memcpy_chk) D(__memset_chk)
D(__strlen_chk) D(__strncpy_chk) D(__strncpy_chk2) D(__strcat_chk) D(strtok)
D(atoll) D(atoi) D(qsort) D(sqrt) D(log) D(log10) D(exp2) D(pow) D(property_get)
D(atrace_get_enabled_tags) D(atrace_begin_body)
D(atrace_end_body) D(atrace_int_body) D(mt_ion_open) D(mt_ion_close) D(ion_alloc)
D(ion_free) D(ion_share) D(ion_share_close) D(ion_custom_ioctl) D(perf_lock_acq)
D(perf_lock_rel) D(sec_drv_base_check) D(sec_drv_info_update)
D(fopen) D(fclose) D(fread) D(__fread_chk) D(fwrite) D(fgets) D(feof) D(fflush)
D(fsync) D(fileno) D(fseek) D(puts)
D(pthread_attr_init) D(pthread_attr_destroy) D(pthread_attr_setdetachstate)
D(pthread_attr_getdetachstate) D(pthread_attr_getschedparam) D(pthread_create)
D(pthread_join) D(pthread_exit) D(pthread_self) D(pthread_equal) D(pthread_gettid_np)
D(pthread_kill) D(pthread_mutexattr_init) D(pthread_mutexattr_destroy)
D(pthread_mutex_init) D(pthread_mutex_destroy) D(pthread_mutex_lock)
D(pthread_mutex_trylock) D(pthread_mutex_timedlock) D(pthread_mutex_unlock)
D(pthread_condattr_init) D(pthread_condattr_destroy) D(pthread_cond_init)
D(pthread_cond_destroy) D(pthread_cond_wait) D(pthread_cond_signal)
D(pthread_cond_broadcast) D(pthread_rwlock_init) D(pthread_rwlock_destroy)
D(pthread_rwlock_rdlock) D(pthread_rwlock_wrlock) D(pthread_rwlock_unlock)
D(pthread_once) D(sem_init) D(sem_destroy) D(sem_wait) D(sem_post) D(sem_getvalue)
#undef D

#define S(n) { #n, (void *)sh_##n },
#define H(n) { #n, (void *)n },
static const struct shim table[] = {
	/* string and memory: the host's own */
	H(memcmp) H(memcpy) H(memmove) H(memset) H(strcmp) H(strcpy) H(strlen) H(strncpy)
	H(strnlen) H(strstr) H(strchr) H(strrchr) H(strncmp)
	S(__errno) S(strerror) S(strsignal) S(perror) S(__cxa_atexit) S(__cxa_finalize)
	S(__register_atfork) S(exit) S(abort) S(__stack_chk_fail) S(__libc_init)
	S(clock_gettime) S(gettimeofday) S(usleep) S(sched_yield) S(sched_getaffinity)
	S(sched_setaffinity) S(getpagesize) S(gettid) S(prctl) S(sigemptyset) S(sigaction)
	S(signal) S(open) S(__open_2) S(read) S(write) S(close) S(ioctl) S(mmap)
	{ "mmap64", (void *)sh_mmap }, S(munmap)
	S(malloc) S(calloc) S(realloc) S(free) S(memalign) S(__memcpy_chk) S(__memset_chk)
	S(__strlen_chk) S(__strncpy_chk) S(__strncpy_chk2) S(__strcat_chk) S(strtok)
	S(atoll) S(atoi) S(qsort) S(sqrt) S(log) S(log10) S(exp2) S(pow) S(property_get)
	S(__android_log_vprint) S(atrace_get_enabled_tags) S(atrace_begin_body)
	S(atrace_end_body) S(atrace_int_body) S(mt_ion_open) S(mt_ion_close) S(ion_alloc)
	S(ion_free) S(ion_share) S(ion_share_close) S(ion_custom_ioctl) S(perf_lock_acq)
	S(perf_lock_rel) S(sec_drv_base_check) S(sec_drv_info_update)
	S(fopen) S(fclose) S(fread) S(__fread_chk) S(fwrite) S(fgets) S(feof) S(fflush)
	S(fsync) S(fileno) S(fseek) S(puts)
	S(pthread_attr_init) S(pthread_attr_destroy) S(pthread_attr_setdetachstate)
	S(pthread_attr_getdetachstate) S(pthread_attr_getschedparam) S(pthread_create)
	S(pthread_join) S(pthread_exit) S(pthread_self) S(pthread_equal) S(pthread_gettid_np)
	S(pthread_kill) S(pthread_mutexattr_init) S(pthread_mutexattr_destroy)
	S(pthread_mutex_init) S(pthread_mutex_destroy) S(pthread_mutex_lock)
	S(pthread_mutex_trylock) S(pthread_mutex_timedlock) S(pthread_mutex_unlock)
	S(pthread_condattr_init) S(pthread_condattr_destroy) S(pthread_cond_init)
	S(pthread_cond_destroy) S(pthread_cond_wait) S(pthread_cond_signal)
	S(pthread_cond_broadcast) S(pthread_rwlock_init) S(pthread_rwlock_destroy)
	S(pthread_rwlock_rdlock) S(pthread_rwlock_wrlock) S(pthread_rwlock_unlock)
	S(pthread_once) S(sem_init) S(sem_destroy) S(sem_wait) S(sem_post) S(sem_getvalue)
	S(vsnprintf) S(vsprintf) S(__vsnprintf_chk) S(__vsprintf_chk)
	S(dlopen) S(dlsym) S(dlclose) S(dlerror)
	/* variadic, through the trampolines */
	{ "printf", tr_printf }, { "fprintf", tr_fprintf }, { "sscanf", tr_sscanf },
	{ "fscanf", tr_fscanf }, { "__android_log_print", tr_android_log_print },
	{ "snprintf", tr_snprintf }, { "sprintf", tr_sprintf },
	/* data */
	{ "stdout", &sh_stdout }, { "stderr", &sh_stderr },
	{ "__stack_chk_guard", &rt_stack_guard },
};
#undef S
#undef H

const struct shim *shim_find(const char *name)
{
	size_t i;

	for (i = 0; i < sizeof(table) / sizeof(table[0]); i++)
		if (!strcmp(table[i].name, name))
			return &table[i];
	return 0;
}

/* Sonames the host answers for. */
static const char *const host_libs[] = {
	"libc.so", "libm.so", "libdl.so", "liblog.so", "libcutils.so", "libutils.so",
	"libc++.so", "libion.so", "libion_mtk.so", "libaedv.so", "libmtk_drvb.so",
	"libmtkperf_client_vendor.so", "libbwc.so", "libmtcloader.so",
};

int shim_is_host_lib(const char *soname)
{
	size_t i;

	for (i = 0; i < sizeof(host_libs) / sizeof(host_libs[0]); i++)
		if (!strcmp(host_libs[i], soname))
			return 1;
	return 0;
}
