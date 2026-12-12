// SPDX-License-Identifier: GPL-2.0
/*
 * Threads and the pthread and semaphore objects as bionic lays them out on
 * LP64 (the stock code allocates them and uses bionic's static
 * initialisers): pthread_mutex_t 40 bytes, pthread_cond_t 48,
 * pthread_rwlock_t 56, pthread_attr_t 56, sem_t 32, pthread_once_t 4.
 * Only the host touches their insides, so the layout inside is the host's,
 * except where bionic's initialisers put a value (the mutex type).
 */
#include "rt.h"

uint64_t rt_stack_guard;

static rt_lock thread_lock;
static struct vthread *threads;

static void tp_init(struct vthread *t)
{
	memset(t->tls, 0, sizeof(t->tls));
	t->tls[5] = rt_stack_guard;
}

static struct vthread *adopt(void)
{
	struct vthread *t = rt_calloc(1, sizeof(*t));

	if (!t)
		rt_abort("out of memory for a thread");
	tp_init(t);
	t->tid = plat_gettid();
	plat_set_tp(t->tls);
	plat_set_self(t);
	rt_lock_take(&thread_lock);
	t->next = threads;
	threads = t;
	rt_lock_give(&thread_lock);
	return t;
}

struct vthread *rt_self(void)
{
	struct vthread *t = plat_get_self();

	return t ? t : adopt();
}

void rt_thread_init_main(void)
{
	if (!rt_stack_guard) {
		plat_random(&rt_stack_guard, sizeof(rt_stack_guard));
		rt_stack_guard &= ~0xffull; /* a zero byte stops string overruns */
	}
	if (!plat_get_tp() || !plat_get_self())
		adopt();
}

static void thread_main(void *p)
{
	struct vthread *t = p;

	plat_set_self(t);
	if (t->name[0])
		plat_set_thread_name(t->name);
	t->ret = t->start(t->arg);
	__atomic_store_n(&t->exited, 1, __ATOMIC_RELEASE);
	plat_wake32(&t->exited, 1);
}

int rt_thread_create(struct vthread **out, size_t stack, int detached,
		     void *(*fn)(void *), void *arg, const char *name)
{
	struct vthread *t = rt_calloc(1, sizeof(*t));

	if (!t)
		return E_AGAIN;
	tp_init(t);
	t->start = fn;
	t->arg = arg;
	t->detached = detached;
	if (name)
		rt_strlcpy(t->name, name, sizeof(t->name));
	rt_lock_take(&thread_lock);
	t->next = threads;
	threads = t;
	rt_lock_give(&thread_lock);
	if (stack < 1024 * 1024)
		stack = 1024 * 1024;
	/* Twice bionic's default: the stock code's frames are sized for its
	 * 1 MiB stacks, and the host's calls add a little. */
	stack *= 2;
	t->pt = plat_thread_start(stack, t->tls, thread_main, t, &t->tid);
	if (!t->pt) {
		t->exited = 1;
		return E_AGAIN;
	}
	if (detached) {
		plat_thread_detach(t->pt);
		t->pt = 0;
	}
	*out = t;
	return 0;
}

int rt_thread_join(struct vthread *t, void **ret)
{
	uint32_t v;

	if (t->detached)
		return E_INVAL;
	if (t == rt_self())
		return E_DEADLK;
	while ((v = __atomic_load_n(&t->exited, __ATOMIC_ACQUIRE)) == 0)
		plat_wait32(&t->exited, 0, -1);
	if (t->pt)
		plat_thread_join(t->pt);
	t->pt = 0;
	if (ret)
		*ret = t->ret;
	/* The struct stays: pthread_t values may still be compared or
	 * passed to pthread_kill. */
	return 0;
}

/* pthread_attr_t, bionic LP64. */
struct battr {
	uint32_t flags;
	void *stack_base;
	size_t stack_size;
	size_t guard_size;
	int32_t sched_policy;
	int32_t sched_priority;
	char reserved[16];
};
_Static_assert(sizeof(struct battr) == 56, "pthread_attr_t");

int sh_pthread_attr_init(struct battr *a)
{
	memset(a, 0, sizeof(*a));
	a->stack_size = 1024 * 1024 - 4096;
	a->guard_size = 4096;
	return 0;
}

int sh_pthread_attr_destroy(struct battr *a)
{
	(void)a;
	return 0;
}

int sh_pthread_attr_setdetachstate(struct battr *a, int s)
{
	if (s == 1)
		a->flags |= 1;
	else if (s == 0)
		a->flags &= ~1u;
	else
		return E_INVAL;
	return 0;
}

int sh_pthread_attr_getdetachstate(const struct battr *a, int *s)
{
	*s = (a->flags & 1) ? 1 : 0;
	return 0;
}

int sh_pthread_attr_getschedparam(const struct battr *a, int *param)
{
	*param = a->sched_priority;
	return 0;
}

int sh_pthread_create(struct vthread **out, const struct battr *a,
		      void *(*fn)(void *), void *arg)
{
	return rt_thread_create(out, a ? a->stack_size : 0, a ? (a->flags & 1) : 0, fn, arg, 0);
}

int sh_pthread_join(struct vthread *t, void **ret)
{
	return rt_thread_join(t, ret);
}

__attribute__((noreturn)) void sh_pthread_exit(void *ret)
{
	struct vthread *t = rt_self();

	t->ret = ret;
	__atomic_store_n(&t->exited, 1, __ATOMIC_RELEASE);
	plat_wake32(&t->exited, 1);
	plat_thread_exit();
}

struct vthread *sh_pthread_self(void)
{
	return rt_self();
}

int sh_pthread_equal(struct vthread *a, struct vthread *b)
{
	return a == b;
}

int sh_pthread_gettid_np(struct vthread *t)
{
	return t->tid;
}

int sh_pthread_kill(struct vthread *t, int sig)
{
	if (__atomic_load_n(&t->exited, __ATOMIC_ACQUIRE))
		return E_SRCH;
	if (sig)
		rt_logf("pthread_kill(tid %d, signal %d): signals are not delivered", t->tid, sig);
	return 0;
}

/* pthread_mutex_t: word 0 has bionic's type bits (14-15, set by
 * PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP and _ERRORCHECK_), word 1 is the
 * lock (0 free, 1 held, 2 held with waiters), word 2 the owner, word 3 the
 * recursion count. */
struct bmutex {
	uint32_t type;
	volatile uint32_t state;
	volatile int32_t owner;
	uint32_t count;
	uint32_t reserved[6];
};
_Static_assert(sizeof(struct bmutex) == 40, "pthread_mutex_t");

#define MTYPE(m) (((m)->type >> 14) & 3)

int sh_pthread_mutexattr_init(int64_t *a)
{
	*a = 0;
	return 0;
}

int sh_pthread_mutexattr_destroy(int64_t *a)
{
	(void)a;
	return 0;
}

int sh_pthread_mutex_init(struct bmutex *m, const int64_t *a)
{
	memset(m, 0, sizeof(*m));
	if (a)
		m->type = (uint32_t)((*a & 3) << 14);
	return 0;
}

int sh_pthread_mutex_destroy(struct bmutex *m)
{
	return m->state ? E_BUSY : 0;
}

static int mutex_lock(struct bmutex *m, int try, int64_t abs_realtime_ns)
{
	int me = rt_self()->tid;
	uint32_t c = 0;

	if (MTYPE(m) && m->owner == me) {
		if (MTYPE(m) == 1) {
			m->count++;
			return 0;
		}
		return E_DEADLK;
	}
	if (!__atomic_compare_exchange_n(&m->state, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
		if (try)
			return E_BUSY;
		if (c != 2)
			c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
		while (c != 0) {
			int64_t left = -1;

			if (abs_realtime_ns >= 0) {
				left = abs_realtime_ns - plat_clock_ns(PLAT_CLOCK_REALTIME);
				if (left <= 0)
					return E_TIMEDOUT;
			}
			plat_wait32(&m->state, 2, left);
			c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
		}
	}
	m->owner = me;
	m->count = 1;
	return 0;
}

int sh_pthread_mutex_lock(struct bmutex *m)
{
	return mutex_lock(m, 0, -1);
}

int sh_pthread_mutex_trylock(struct bmutex *m)
{
	return mutex_lock(m, 1, -1);
}

struct bts {
	int64_t s;
	int64_t ns;
};

int sh_pthread_mutex_timedlock(struct bmutex *m, const struct bts *t)
{
	return mutex_lock(m, 0, t->s * 1000000000 + t->ns);
}

int sh_pthread_mutex_unlock(struct bmutex *m)
{
	if (MTYPE(m)) {
		if (m->owner != rt_self()->tid)
			return E_PERM;
		if (MTYPE(m) == 1 && --m->count > 0)
			return 0;
	}
	m->owner = 0;
	m->count = 0;
	if (__atomic_exchange_n(&m->state, 0, __ATOMIC_RELEASE) == 2)
		plat_wake32(&m->state, 0);
	return 0;
}

/* pthread_cond_t: a sequence word. */
struct bcond {
	volatile uint32_t seq;
	uint32_t reserved[11];
};
_Static_assert(sizeof(struct bcond) == 48, "pthread_cond_t");

int sh_pthread_condattr_init(int64_t *a)
{
	*a = 0;
	return 0;
}

int sh_pthread_condattr_destroy(int64_t *a)
{
	(void)a;
	return 0;
}

int sh_pthread_cond_init(struct bcond *c, const int64_t *a)
{
	(void)a;
	memset(c, 0, sizeof(*c));
	return 0;
}

int sh_pthread_cond_destroy(struct bcond *c)
{
	(void)c;
	return 0;
}

int sh_pthread_cond_wait(struct bcond *c, struct bmutex *m)
{
	uint32_t s = __atomic_load_n(&c->seq, __ATOMIC_ACQUIRE);
	uint32_t count = m->count;

	m->count = 1;
	sh_pthread_mutex_unlock(m);
	plat_wait32(&c->seq, s, -1);
	mutex_lock(m, 0, -1);
	m->count = count ? count : 1;
	return 0;
}

int sh_pthread_cond_signal(struct bcond *c)
{
	__atomic_add_fetch(&c->seq, 1, __ATOMIC_RELEASE);
	plat_wake32(&c->seq, 0);
	return 0;
}

int sh_pthread_cond_broadcast(struct bcond *c)
{
	__atomic_add_fetch(&c->seq, 1, __ATOMIC_RELEASE);
	plat_wake32(&c->seq, 1);
	return 0;
}

/* pthread_rwlock_t: 0 free, n readers, ~0 a writer. */
struct brw {
	volatile uint32_t state;
	uint32_t reserved[13];
};
_Static_assert(sizeof(struct brw) == 56, "pthread_rwlock_t");
#define RW_WRITER 0xffffffffu

int sh_pthread_rwlock_init(struct brw *l, const void *a)
{
	(void)a;
	memset(l, 0, sizeof(*l));
	return 0;
}

int sh_pthread_rwlock_destroy(struct brw *l)
{
	return l->state ? E_BUSY : 0;
}

int sh_pthread_rwlock_rdlock(struct brw *l)
{
	for (;;) {
		uint32_t s = __atomic_load_n(&l->state, __ATOMIC_ACQUIRE);

		if (s < RW_WRITER - 1) {
			if (__atomic_compare_exchange_n(&l->state, &s, s + 1, 0,
							__ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
				return 0;
			continue;
		}
		plat_wait32(&l->state, s, -1);
	}
}

int sh_pthread_rwlock_wrlock(struct brw *l)
{
	for (;;) {
		uint32_t s = 0;

		if (__atomic_compare_exchange_n(&l->state, &s, RW_WRITER, 0,
						__ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
			return 0;
		plat_wait32(&l->state, s, -1);
	}
}

int sh_pthread_rwlock_unlock(struct brw *l)
{
	uint32_t s = __atomic_load_n(&l->state, __ATOMIC_ACQUIRE);

	if (s == RW_WRITER) {
		__atomic_store_n(&l->state, 0, __ATOMIC_RELEASE);
		plat_wake32(&l->state, 1);
	} else if (s == 0) {
		return E_PERM;
	} else if (__atomic_sub_fetch(&l->state, 1, __ATOMIC_RELEASE) == 0) {
		plat_wake32(&l->state, 1);
	}
	return 0;
}

/* pthread_once_t: 0, 1 running, 2 done. */
int sh_pthread_once(volatile uint32_t *o, void (*fn)(void))
{
	uint32_t s = 0;

	if (__atomic_load_n(o, __ATOMIC_ACQUIRE) == 2)
		return 0;
	if (__atomic_compare_exchange_n(o, &s, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
		fn();
		__atomic_store_n(o, 2, __ATOMIC_RELEASE);
		plat_wake32(o, 1);
		return 0;
	}
	while ((s = __atomic_load_n(o, __ATOMIC_ACQUIRE)) != 2)
		plat_wait32(o, s, -1);
	return 0;
}

/* sem_t: the count. */
struct bsem {
	volatile uint32_t count;
	uint32_t reserved[7];
};
_Static_assert(sizeof(struct bsem) == 32, "sem_t");

static int set_errno(int e)
{
	rt_self()->err = e;
	return -1;
}

int sh_sem_init(struct bsem *s, int pshared, unsigned value)
{
	(void)pshared;
	memset(s, 0, sizeof(*s));
	s->count = value;
	return 0;
}

int sh_sem_destroy(struct bsem *s)
{
	(void)s;
	return 0;
}

int sh_sem_wait(struct bsem *s)
{
	for (;;) {
		uint32_t c = __atomic_load_n(&s->count, __ATOMIC_ACQUIRE);

		if (c > 0) {
			if (__atomic_compare_exchange_n(&s->count, &c, c - 1, 0,
							__ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
				return 0;
			continue;
		}
		plat_wait32(&s->count, 0, -1);
	}
}

int sh_sem_post(struct bsem *s)
{
	if (__atomic_add_fetch(&s->count, 1, __ATOMIC_RELEASE) == 0)
		return set_errno(E_RANGE);
	plat_wake32(&s->count, 0);
	return 0;
}

int sh_sem_getvalue(struct bsem *s, int *v)
{
	*v = (int)__atomic_load_n(&s->count, __ATOMIC_ACQUIRE);
	return 0;
}
