/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The bionic functions the made-up daemon and library call, declared by
 * hand: the test is built with clang's Android target and no NDK. Only
 * the stub libraries in stubs.c are linked against; vcuhost provides the
 * real functions at run time.
 */
#ifndef FAKEVPUD_BIONIC_H
#define FAKEVPUD_BIONIC_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

/* The legacy bionic stdio array has 152-byte, pointer-aligned LP64 entries. */
typedef struct FILE {
	_Alignas(void *) unsigned char opaque[152];
} FILE;
_Static_assert(sizeof(FILE) == 152 && _Alignof(FILE) == 8, "AArch64 bionic FILE");
extern FILE __sF[3];

typedef long pthread_t;
typedef struct { int32_t w[10]; } pthread_mutex_t;	/* 40 bytes on arm64 */
typedef struct { int32_t w[12]; } pthread_cond_t;	/* 48 bytes */
typedef int pthread_once_t;
typedef struct { uint32_t w[8]; } sem_t;		/* 32 bytes */

int open(const char *path, int flags, ...);
int close(int fd);
int ioctl(int fd, int req, ...);
void *mmap(void *addr, size_t len, int prot, int flags, int fd, long off);
int munmap(void *addr, size_t len);
FILE *fopen(const char *path, const char *mode);
char *fgets(char *s, int n, FILE *f);
size_t fread(void *buf, size_t size, size_t count, FILE *f);
int fclose(FILE *f);
int snprintf(char *s, size_t n, const char *fmt, ...);
int vsnprintf(char *s, size_t n, const char *fmt, va_list ap);
int vfprintf(FILE *f, const char *fmt, va_list ap);
int sscanf(const char *s, const char *fmt, ...);
char *strstr(const char *h, const char *n);
int strcmp(const char *a, const char *b);
size_t strlen(const char *s);
void *memcpy(void *d, const void *s, size_t n);
int memcmp(const void *a, const void *b, size_t n);
void *memset(void *d, int c, size_t n);
void *malloc(size_t n);
void *calloc(size_t n, size_t m);
void *realloc(void *p, size_t n);
void free(void *p);
void abort(void);
int usleep(unsigned us);
int pthread_create(pthread_t *t, const void *attr, void *(*fn)(void *), void *arg);
int pthread_join(pthread_t t, void **ret);
int pthread_mutex_init(pthread_mutex_t *m, const void *attr);
int pthread_mutex_lock(pthread_mutex_t *m);
int pthread_mutex_unlock(pthread_mutex_t *m);
int pthread_cond_init(pthread_cond_t *c, const void *attr);
int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m);
int pthread_cond_broadcast(pthread_cond_t *c);
int pthread_once(pthread_once_t *o, void (*fn)(void));
int sem_init(sem_t *s, int shared, unsigned value);
int sem_wait(sem_t *s);
int sem_post(sem_t *s);
int __android_log_print(int prio, const char *tag, const char *fmt, ...);
int property_get(const char *key, char *value, const char *def);
int __libc_init(void *raw, void (*onexit)(void), int (*main)(int, char **, char **), const void *structors);

#define O_RDWR 2
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_FIXED 0x10
#define MAP_FAILED ((void *)-1)

#endif
