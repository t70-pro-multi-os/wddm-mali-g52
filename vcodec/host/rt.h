/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The codec host's runtime: what the stock Android code expects of bionic,
 * built on plat.h. Everything the stock code calls is a host function with
 * the AAPCS64 calling convention, which Windows ARM64 shares for fixed
 * arguments; the variadic ones go through trampolines (shims.c) that hand
 * the C code a Linux-style va_list (struct aapcs_va).
 */
#ifndef VCH_RT_H
#define VCH_RT_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include "plat.h"

/* Linux errno values: the stock code compares against these. */
#define E_PERM 1
#define E_NOENT 2
#define E_SRCH 3
#define E_INTR 4
#define E_IO 5
#define E_BADF 9
#define E_AGAIN 11
#define E_NOMEM 12
#define E_ACCES 13
#define E_FAULT 14
#define E_BUSY 16
#define E_EXIST 17
#define E_NODEV 19
#define E_INVAL 22
#define E_NFILE 23
#define E_MFILE 24
#define E_NOTTY 25
#define E_SPIPE 29
#define E_RANGE 34
#define E_DEADLK 35
#define E_NOSYS 38
#define E_TIMEDOUT 110

/* An AAPCS64 va_list, as the stock code builds and passes it. */
struct aapcs_va {
	void *stack;
	void *gr_top;
	void *vr_top;
	int32_t gr_offs;
	int32_t vr_offs;
};
uint64_t va_int(struct aapcs_va *ap);
double va_dbl(struct aapcs_va *ap);

/* Threads. TPIDR_EL0 points at tls[0]; the stock code reads tls[5], the
 * stack guard (bionic's TLS_SLOT_STACK_GUARD). */
struct vthread {
	uint64_t below[8];	/* bionic slot -1, and plat_linux's self word */
	uint64_t tls[16];
	struct plat_thread *pt;
	int tid;
	int err;
	void *(*start)(void *);
	void *arg;
	void *ret;
	volatile uint32_t exited;
	int detached;
	char name[16];
	char *strtok_save;
	struct vthread *next;
};
struct vthread *rt_self(void);
void rt_thread_init_main(void);
int rt_thread_create(struct vthread **out, size_t stack, int detached,
		     void *(*fn)(void *), void *arg, const char *name);
int rt_thread_join(struct vthread *t, void **ret);

extern uint64_t rt_stack_guard;

/* Locks for the host's own use (not the stock code's pthread objects). */
typedef struct { volatile uint32_t v; } rt_lock;
void rt_lock_take(rt_lock *l);
void rt_lock_give(rt_lock *l);

/* Memory. */
void *rt_malloc(size_t n);
void *rt_calloc(size_t a, size_t b);
void *rt_memalign(size_t align, size_t n);
void *rt_realloc(void *p, size_t n);
void rt_free(void *p);
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
size_t strnlen(const char *s, size_t n);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strcpy(char *d, const char *s);
char *strncpy(char *d, const char *s, size_t n);
char *strchr(const char *s, int c);
char *strrchr(const char *s, int c);
char *strstr(const char *h, const char *n);
char *rt_strdup(const char *s);
size_t rt_strlcpy(char *d, const char *s, size_t n);

/* The legacy Bionic FILE array on LP64. Its entries are opaque handles. */
extern unsigned char sh___sF[3][152];

/* Formatting. out(ctx, buf, n) receives the text in pieces. */
typedef void (*fmt_out)(void *ctx, const char *s, size_t n);
int fmt_format(fmt_out out, void *ctx, const char *f, struct aapcs_va *ap);
int fmt_snprintf_va(char *buf, size_t n, const char *f, struct aapcs_va *ap);
/* For the host's own messages (host C varargs). */
int rt_snprintf(char *buf, size_t n, const char *f, ...);
void rt_logf(const char *f, ...);
/* scanf over a string; getc/ungetc style source for files. */
struct scan_src {
	int (*get)(void *ctx);
	void (*unget)(void *ctx, int c);
	void *ctx;
};
int fmt_scan(struct scan_src *src, const char *f, struct aapcs_va *ap);

/* Logging: priority 2 (verbose) .. 7 (fatal), as Android's. */
extern int rt_log_level;
extern intptr_t rt_log_file;
void rt_log_write(int prio, const char *tag, const char *msg);

/* Files and devices the stock code opens (vfs.c). */
struct vfs_dev {
	const char *path;
	int (*open)(void *priv);
	int64_t (*ioctl)(void *priv, uint64_t req, void *arg);
	/* addr is the address the caller asked for with MAP_FIXED, or NULL */
	void *(*mmap)(void *priv, void *addr, size_t len, int prot, uint64_t off);
	int (*munmap)(void *priv, void *p, size_t len);
	void (*close)(void *priv);
	void *priv;
};
void vfs_add_dev(const struct vfs_dev *d);
void vfs_add_file(const char *path, const char *contents, size_t len);
/* A file whose contents are made when it is opened. */
void vfs_add_gen_file(const char *path, size_t (*gen)(char *buf, size_t cap));
void vfs_set_root(const char *root);
const char *vfs_root(void);
int vfs_open(const char *path, int flags);	/* fd or -errno */
int64_t vfs_read(int fd, void *buf, size_t n);
int64_t vfs_write(int fd, const void *buf, size_t n);
int64_t vfs_seek(int fd, int64_t off, int whence);
int vfs_close(int fd);
int64_t vfs_ioctl(int fd, uint64_t req, void *arg);
void *vfs_mmap(void *addr, size_t len, int prot, int flags, int fd, uint64_t off);
int vfs_munmap(void *p, size_t len);
/* The host's own reads of the stock files, under the root. */
void *vfs_load_host_file(const char *path, size_t *len);

/* Properties (property_get). */
void prop_set(const char *key, const char *value);
const char *prop_get(const char *key);

/* Exit. */
__attribute__((noreturn)) void rt_exit(int code);
__attribute__((noreturn)) void rt_abort(const char *why);
void rt_atexit(void (*fn)(void *), void *arg, void *dso);

/* The ELF loader (elf.c). */
struct elfobj;
struct elfobj *elf_load(const char *name, int global);	/* by soname */
int elf_run_init(struct elfobj *o);
void *elf_sym(struct elfobj *o, const char *name);	/* o and its deps */
void *elf_sym_global(const char *name);
uintptr_t elf_entry(struct elfobj *o);
int elf_rx_instruction(uintptr_t pc, uint32_t *word);
const char *elf_describe(uintptr_t addr, char *buf, size_t n);
/* /proc/self/maps lines for the loaded objects, as bionic maps them. */
size_t elf_maps_text(char *buf, size_t cap);
const char *elf_error(void);
extern int elf_strict;

/* The host functions the stock code may import (shims.c). */
struct shim {
	const char *name;
	void *addr;
};
const struct shim *shim_find(const char *name);
/* Sonames that are the host's, not files. */
int shim_is_host_lib(const char *soname);

#endif
