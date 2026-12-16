// SPDX-License-Identifier: GPL-2.0
/*
 * Link-time stand-ins for bionic's libc.so and liblog.so: they only give
 * the linker the names, so the made-up daemon gets the imports and NEEDED
 * entries a real Android binary has. They are never loaded; vcuhost maps
 * these sonames to its own functions.
 */
#define S(name) void name(void) {}

#ifdef STUB_LIBLOG
S(__android_log_print)
#else
S(open) S(close) S(ioctl) S(mmap) S(munmap) S(fopen) S(fgets) S(fread) S(fclose)
S(snprintf) S(vsnprintf) S(sscanf) S(strstr) S(strcmp) S(strlen) S(memcpy) S(memcmp) S(memset)
S(malloc) S(calloc) S(realloc) S(free) S(abort) S(usleep)
S(pthread_create) S(pthread_join) S(pthread_mutex_init) S(pthread_mutex_lock)
S(pthread_mutex_unlock) S(pthread_cond_init) S(pthread_cond_wait) S(pthread_cond_broadcast)
S(pthread_once) S(sem_init) S(sem_wait) S(sem_post) S(__libc_init) S(__stack_chk_fail)
S(property_get) S(vfprintf)
_Alignas(void *) unsigned char __sF[3 * 152];
#endif
