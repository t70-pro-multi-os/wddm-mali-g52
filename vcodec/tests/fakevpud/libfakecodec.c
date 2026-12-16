// SPDX-License-Identifier: GPL-2.0
/*
 * libfakecodec.so: the made-up daemon's codec library. Like the stock
 * libvpudv3a_vcodec.so it holds the tables the kernel side reads in its
 * writable data, which the daemon maps over with the shared memory; and
 * it checks, from inside an Android binary, the parts of vcuhost the
 * stock libraries lean on: constructors, packed relocations, the stack
 * guard in TPIDR_EL0, variadic calls with floating point arguments, a
 * va_list made here and read by the host, scanf, threads, mutexes,
 * condition variables, once and semaphores, and the allocator.
 */
#include "bionic.h"
#include "vcu_uapi.h"

#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

/* Writable, initialised: the daemon finds this segment in /proc/self/maps. */
struct mtk_video_fmt fake_formats[MTK_MAX_DEC_CODECS_SUPPORT] = {
	{ FOURCC('H', '2', '6', '4'), 0, 1, 0 },
	{ FOURCC('V', 'P', '9', '0'), 0, 1, 0 },
	{ FOURCC('N', 'V', '1', '2'), 2, 2, 0 },
};

struct mtk_codec_framesizes fake_sizes[MTK_MAX_DEC_CODECS_SUPPORT] = {
	{ FOURCC('H', '2', '6', '4'), 100, 41, 0, { 16, 1920, 16, 16, 1088, 16 } },
	{ FOURCC('V', 'P', '9', '0'), 0, 0, 0, { 64, 4096, 64, 64, 2304, 64 } },
};

static volatile int ctor_ran;

__attribute__((constructor)) static void fakecodec_init(void)
{
	ctor_ran = 6789;
}

static int twice(int v) { return v * 2; }
static int square(int v) { return v * v; }
static int negate(int v) { return -v; }

/* Pointers to code in read-only-after-relocation data: RELATIVE relocations. */
static int (*const ops[])(int) = { twice, square, negate };
static const char *const names[] = { "twice", "square", "negate" };

struct failure {
	char *buf;
	size_t n;
	int count;
};

static void fail(struct failure *f, const char *what, const char *got)
{
	if (!f->count++)
		snprintf(f->buf, f->n, "%s (got \"%s\")", what, got);
}

static int format_v(char *buf, size_t n, const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = vsnprintf(buf, n, fmt, ap);
	va_end(ap);
	return r;
}

static int print_v(FILE *stream, const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = vfprintf(stream, fmt, ap);
	va_end(ap);
	return r;
}

static pthread_mutex_t lock;
static pthread_cond_t cond;
static int counter, started;
static sem_t sem;
static pthread_once_t once;
static int once_runs;

static void once_fn(void)
{
	once_runs++;
}

static void *worker(void *arg)
{
	char guard[64];
	int i;

	snprintf(guard, sizeof(guard), "worker %d", (int)(intptr_t)arg);
	pthread_once(&once, once_fn);
	pthread_mutex_lock(&lock);
	started++;
	pthread_cond_broadcast(&cond);
	pthread_mutex_unlock(&lock);
	for (i = 0; i < 1000; i++) {
		pthread_mutex_lock(&lock);
		counter++;
		pthread_mutex_unlock(&lock);
	}
	sem_post(&sem);
	return (void *)(intptr_t)(strlen(guard) + 1000);
}

int fakecodec_selftest(char *why, size_t n)
{
	struct failure f = { why, n, 0 };
	char buf[160], word[16];
	pthread_t t[4];
	int i, d = 0, x = 0, len;
	float fl = 0;
	double db = 0;
	void *ret;
	char *p, *q;

	why[0] = 0;
	if (ctor_ran != 6789)
		fail(&f, "constructor did not run", "");

	for (i = 0; i < 3; i++)
		if (ops[i](7) != (i == 0 ? 14 : i == 1 ? 49 : -7) || strlen(names[i]) < 5)
			fail(&f, "function table", names[i]);

	snprintf(buf, sizeof(buf), "%d %.3f %s %c %lld %x %5.1f|%-4d|%08.2f %u", 42, 3.14159, "str", 'z',
		 -5LL, 0xbeef, 2.25, 7, -1.5, 4000000000u);
	if (strcmp(buf, "42 3.142 str z -5 beef   2.2|7   |-0001.50 4000000000") &&
	    strcmp(buf, "42 3.142 str z -5 beef   2.3|7   |-0001.50 4000000000"))
		fail(&f, "snprintf with doubles", buf);

	format_v(buf, sizeof(buf), "%s=%g,%d,%.1f,%ld,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f", "v", 0.5, 9, 1.25,
		 123456789012L, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0);
	if (strcmp(buf, "v=0.5,9,1.2,123456789012,1.00,2.00,3.00,4.00,5.00,6.00,7.00") &&
	    strcmp(buf, "v=0.5,9,1.3,123456789012,1.00,2.00,3.00,4.00,5.00,6.00,7.00"))
		fail(&f, "va_list made in the library", buf);

	if (print_v(&__sF[1], "fake stdio %d %.2f\n", 23, 1.25) !=
	    (int)sizeof("fake stdio 23 1.25\n") - 1)
		fail(&f, "vfprintf stdout byte count", "");
	if (print_v(&__sF[2], "fake stdio %d\n", 47) != (int)sizeof("fake stdio 47\n") - 1)
		fail(&f, "vfprintf stderr byte count", "");

	if (sscanf("17 0x1f 2.5 word 6.25", "%d %x %f %15s %lf", &d, &x, &fl, word, &db) != 5 || d != 17 ||
	    x != 31 || fl != 2.5f || strcmp(word, "word") || db != 6.25)
		fail(&f, "sscanf", word);

	p = malloc(100);
	q = calloc(10, 10);
	if (!p || !q || q[99])
		fail(&f, "malloc/calloc", "");
	memset(p, 'a', 100);
	p = realloc(p, 100000);
	if (!p || p[0] != 'a' || p[99] != 'a')
		fail(&f, "realloc keeps the contents", "");
	free(p);
	free(q);

	pthread_mutex_init(&lock, 0);
	pthread_cond_init(&cond, 0);
	sem_init(&sem, 0, 0);
	for (i = 0; i < 4; i++)
		if (pthread_create(&t[i], 0, worker, (void *)(intptr_t)i))
			fail(&f, "pthread_create", "");
	pthread_mutex_lock(&lock);
	while (started < 4)
		pthread_cond_wait(&cond, &lock);
	pthread_mutex_unlock(&lock);
	for (i = 0; i < 4; i++)
		sem_wait(&sem);
	for (i = 0; i < 4; i++) {
		pthread_join(t[i], &ret);
		if ((intptr_t)ret != 1008)
			fail(&f, "thread return value", "");
	}
	len = snprintf(buf, sizeof(buf), "%d", counter);
	if (counter != 4000 || len != 4)
		fail(&f, "mutex-protected counter", buf);
	if (once_runs != 1)
		fail(&f, "pthread_once", "");
	return f.count;
}
