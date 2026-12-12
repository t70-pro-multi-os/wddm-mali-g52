// SPDX-License-Identifier: GPL-2.0
/*
 * Memory and strings for the codec host: a small size-class allocator and
 * the string functions, used by the host and handed to the stock code.
 */
#include "rt.h"

void rt_lock_take(rt_lock *l)
{
	uint32_t c = 0;

	if (__atomic_compare_exchange_n(&l->v, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
		return;
	if (c != 2)
		c = __atomic_exchange_n(&l->v, 2, __ATOMIC_ACQUIRE);
	while (c != 0) {
		plat_wait32(&l->v, 2, -1);
		c = __atomic_exchange_n(&l->v, 2, __ATOMIC_ACQUIRE);
	}
}

void rt_lock_give(rt_lock *l)
{
	if (__atomic_exchange_n(&l->v, 0, __ATOMIC_RELEASE) == 2)
		plat_wake32(&l->v, 0);
}

/*
 * Every block has a 16-byte header before it. Small blocks come from
 * 64 KiB chunks, one free list per class; big ones are their own mapping.
 * memalign with more than 16 bytes of alignment allocates more and keeps
 * the start of the real block in the header.
 */
#define HDR 16u
#define MAGIC 0x56434831u /* "VCH1" */
#define KIND_SMALL 1u
#define KIND_BIG 2u
#define KIND_ALIGNED 3u
#define CHUNK (64u * 1024u)

struct hdr {
	uint32_t magic;
	uint32_t kind;	/* low 8 bits: kind; next 8: class */
	uint64_t size;	/* big: mapping length; aligned: start of the block */
};

static const uint32_t class_size[] = {
	16, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048,
	3072, 4096, 6144, 8192, 12288, 16384,
};
#define NCLASS (sizeof(class_size) / sizeof(class_size[0]))

static rt_lock heap_lock;
static void *free_list[NCLASS];
static char *chunk_cur, *chunk_end;

static void *big_alloc(size_t n)
{
	size_t len = (n + HDR + PLAT_PAGE - 1) & ~(size_t)(PLAT_PAGE - 1);
	struct hdr *h = plat_map(len, PLAT_R | PLAT_W);

	if (!h)
		return 0;
	h->magic = MAGIC;
	h->kind = KIND_BIG;
	h->size = len;
	return (char *)h + HDR;
}

void *rt_malloc(size_t n)
{
	unsigned c;
	struct hdr *h;
	size_t need;

	if (n > class_size[NCLASS - 1] - HDR)
		return big_alloc(n);
	for (c = 0; class_size[c] < n + HDR; c++)
		;
	rt_lock_take(&heap_lock);
	if (free_list[c]) {
		h = free_list[c];
		free_list[c] = *(void **)((char *)h + HDR);
	} else {
		need = class_size[c];
		if (chunk_cur + need > chunk_end) {
			chunk_cur = plat_map(CHUNK, PLAT_R | PLAT_W);
			if (!chunk_cur) {
				chunk_end = 0;
				rt_lock_give(&heap_lock);
				return 0;
			}
			chunk_end = chunk_cur + CHUNK;
		}
		h = (struct hdr *)chunk_cur;
		chunk_cur += need;
	}
	rt_lock_give(&heap_lock);
	h->magic = MAGIC;
	h->kind = KIND_SMALL | (c << 8);
	h->size = n;
	return (char *)h + HDR;
}

void rt_free(void *p)
{
	struct hdr *h;
	unsigned c;

	if (!p)
		return;
	h = (struct hdr *)((char *)p - HDR);
	if (h->magic != MAGIC)
		rt_abort("free() of a pointer the host did not allocate");
	switch (h->kind & 0xff) {
	case KIND_BIG:
		h->magic = 0;
		plat_release(h, h->size);
		return;
	case KIND_ALIGNED:
		h->magic = 0;
		rt_free((void *)(uintptr_t)h->size);
		return;
	case KIND_SMALL:
		c = (h->kind >> 8) & 0xff;
		h->magic = 0xdeadu;
		rt_lock_take(&heap_lock);
		*(void **)p = free_list[c];
		free_list[c] = h;
		rt_lock_give(&heap_lock);
		return;
	}
	rt_abort("free() of a damaged block");
}

void *rt_calloc(size_t a, size_t b)
{
	size_t n;
	void *p;

	if (__builtin_mul_overflow(a, b, &n))
		return 0;
	p = rt_malloc(n);
	if (p)
		memset(p, 0, n);
	return p;
}

void *rt_memalign(size_t align, size_t n)
{
	char *raw, *p;
	struct hdr *h;

	if (align <= 16)
		return rt_malloc(n);
	if (align & (align - 1))
		return 0;
	raw = rt_malloc(n + align + HDR);
	if (!raw)
		return 0;
	p = (char *)(((uintptr_t)raw + HDR + align - 1) & ~(uintptr_t)(align - 1));
	h = (struct hdr *)(p - HDR);
	h->magic = MAGIC;
	h->kind = KIND_ALIGNED;
	h->size = (uint64_t)(uintptr_t)raw;
	return p;
}

/* Bytes the caller may use at p. */
static size_t usable(void *p)
{
	struct hdr *h = (struct hdr *)((char *)p - HDR);

	if (h->magic != MAGIC)
		rt_abort("realloc() of a pointer the host did not allocate");
	switch (h->kind & 0xff) {
	case KIND_SMALL:
		return class_size[(h->kind >> 8) & 0xff] - HDR;
	case KIND_BIG:
		return h->size - HDR;
	case KIND_ALIGNED:
		return (size_t)((char *)(uintptr_t)h->size + usable((void *)(uintptr_t)h->size) - (char *)p);
	}
	rt_abort("realloc() of a damaged block");
}

void *rt_realloc(void *p, size_t n)
{
	size_t have;
	void *q;

	if (!p)
		return rt_malloc(n);
	have = usable(p);
	if (n <= have)
		return p;
	q = rt_malloc(n);
	if (!q)
		return 0;
	memcpy(q, p, have);
	rt_free(p);
	return q;
}

char *rt_strdup(const char *s)
{
	size_t n = strlen(s) + 1;
	char *d = rt_malloc(n);

	if (d)
		memcpy(d, s, n);
	return d;
}

size_t rt_strlcpy(char *d, const char *s, size_t n)
{
	size_t l = strlen(s);

	if (n) {
		size_t c = l < n - 1 ? l : n - 1;

		memcpy(d, s, c);
		d[c] = 0;
	}
	return l;
}

/* The compiler may turn loops below into calls to these very functions;
 * the attribute keeps it from doing so inside them. */
#define NOBUILTIN __attribute__((no_builtin))

NOBUILTIN void *memcpy(void *d, const void *s, size_t n)
{
	unsigned char *dp = d;
	const unsigned char *sp = s;

	if (n >= 16 && !(((uintptr_t)dp | (uintptr_t)sp) & 7)) {
		uint64_t *d8 = (uint64_t *)dp;
		const uint64_t *s8 = (const uint64_t *)sp;

		for (; n >= 32; n -= 32, d8 += 4, s8 += 4) {
			uint64_t a = s8[0], b = s8[1], c = s8[2], e = s8[3];

			d8[0] = a;
			d8[1] = b;
			d8[2] = c;
			d8[3] = e;
		}
		for (; n >= 8; n -= 8)
			*d8++ = *s8++;
		dp = (unsigned char *)d8;
		sp = (const unsigned char *)s8;
	}
	while (n--)
		*dp++ = *sp++;
	return d;
}

NOBUILTIN void *memmove(void *d, const void *s, size_t n)
{
	unsigned char *dp = d;
	const unsigned char *sp = s;

	if (dp == sp || !n)
		return d;
	if (dp < sp || dp >= sp + n)
		return memcpy(d, s, n);
	while (n--)
		dp[n] = sp[n];
	return d;
}

NOBUILTIN void *memset(void *d, int c, size_t n)
{
	unsigned char *dp = d;

	if (n >= 16 && !((uintptr_t)dp & 7)) {
		uint64_t v = (unsigned char)c * 0x0101010101010101ull;
		uint64_t *d8 = (uint64_t *)dp;

		for (; n >= 8; n -= 8)
			*d8++ = v;
		dp = (unsigned char *)d8;
	}
	while (n--)
		*dp++ = (unsigned char)c;
	return d;
}

NOBUILTIN int memcmp(const void *a, const void *b, size_t n)
{
	const unsigned char *x = a, *y = b;

	for (; n; n--, x++, y++)
		if (*x != *y)
			return *x - *y;
	return 0;
}

NOBUILTIN size_t strlen(const char *s)
{
	const char *p = s;

	while (*p)
		p++;
	return (size_t)(p - s);
}

NOBUILTIN size_t strnlen(const char *s, size_t n)
{
	size_t i = 0;

	while (i < n && s[i])
		i++;
	return i;
}

NOBUILTIN int strcmp(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return (unsigned char)*a - (unsigned char)*b;
}

NOBUILTIN int strncmp(const char *a, const char *b, size_t n)
{
	for (; n; n--, a++, b++) {
		if (*a != *b)
			return (unsigned char)*a - (unsigned char)*b;
		if (!*a)
			return 0;
	}
	return 0;
}

NOBUILTIN char *strcpy(char *d, const char *s)
{
	char *r = d;

	while ((*d++ = *s++))
		;
	return r;
}

NOBUILTIN char *strncpy(char *d, const char *s, size_t n)
{
	size_t i = 0;

	for (; i < n && s[i]; i++)
		d[i] = s[i];
	for (; i < n; i++)
		d[i] = 0;
	return d;
}

NOBUILTIN char *strchr(const char *s, int c)
{
	for (;; s++) {
		if (*s == (char)c)
			return (char *)s;
		if (!*s)
			return 0;
	}
}

NOBUILTIN char *strrchr(const char *s, int c)
{
	const char *r = 0;

	for (;; s++) {
		if (*s == (char)c)
			r = s;
		if (!*s)
			return (char *)r;
	}
}

NOBUILTIN char *strstr(const char *h, const char *n)
{
	size_t l = strlen(n);

	if (!l)
		return (char *)h;
	for (; *h; h++)
		if (*h == *n && !strncmp(h, n, l))
			return (char *)h;
	return 0;
}
