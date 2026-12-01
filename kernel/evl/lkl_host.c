// SPDX-License-Identifier: GPL-2.0
/*
 * EVL-hosted LKL runtime: pure-OOB host_ops, independent EVL memory
 * registration, boot-time pre-registered EVL thread pool, out-of-pool
 * bootstrap & timer workers, pre-boot resource sealing, timeout-safe
 * rollback, and boundary-condition selftests.
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/bug.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/err.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <evl/assert.h>
#include <evl/clock.h>
#include <evl/inband_notify.h>
#include <evl/init.h>
#include <evl/lock.h>
#include <evl/memory.h>
#include <evl/mutex.h>
#include <evl/sem.h>
#include <evl/thread.h>
#include <evl/timer.h>
#include <evl/lkl.h>
#include <evl/lkl_pool.h>

#define EVL_LKL_TIMER_PRIO	2
#define EVL_LKL_MAX_TIMERS	4
#define EVL_LKL_BOOT_TIMEOUT_MS	30000U
/* LKL uses asm-generic syscall numbers (include/uapi/asm-generic/unistd.h). */
#define EVL_LKL_NR_getpid	172L

static unsigned long lkl_mem_mb_arg = CONFIG_EVL_LKL_RAM_SIZE_MB;
module_param_named(lkl_mem_mb, lkl_mem_mb_arg, ulong, 0444);

static unsigned int lkl_pool_size_arg = CONFIG_EVL_LKL_THREAD_POOL_SIZE;
module_param_named(lkl_pool_size, lkl_pool_size_arg, uint, 0444);

static bool lkl_selftest_arg;
module_param_named(lkl_selftest, lkl_selftest_arg, bool, 0444);

static bool lkl_runtime_print_arg;
module_param_named(lkl_runtime_print, lkl_runtime_print_arg, bool, 0644);

/* ------------------------------------------------ LKL host console/bug */

int lkl_printf(const char *fmt, ...)
{
	va_list ap;
	int ret;

	va_start(ap, fmt);
	ret = vprintk(fmt, ap);
	va_end(ap);

	return ret;
}

void lkl_bug(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintk(fmt, ap);
	va_end(ap);
	BUG();
}

/* ------------------------------------------------ State & Memory Regions */

static struct evl_mem_region *lkl_ram_region;
static struct evl_mem_region *lkl_heap_region;
static struct evl_mem_region *lkl_stacks_region;
static struct evl_heap evl_lkl_heap;
static bool lkl_heap_initialized;

static DEFINE_HARD_SPINLOCK(lkl_ram_lock);
static struct evl_lkl_pool lkl_pool;

static bool lkl_booting;
static bool lkl_parked;
static bool lkl_ready;

bool evl_lkl_is_parked(void)
{
	return READ_ONCE(lkl_parked);
}

bool evl_lkl_is_ready(void)
{
	return READ_ONCE(lkl_ready) && !READ_ONCE(lkl_parked) &&
	       lkl_is_running();
}

void *evl_lkl_zalloc(size_t size)
{
	void *p;

	if (!lkl_heap_initialized || !size)
		return NULL;

	p = evl_alloc_chunk(&evl_lkl_heap, size);
	if (p)
		memset(p, 0, size);

	return p;
}

void evl_lkl_free(void *ptr)
{
	if (!ptr || !lkl_heap_initialized)
		return;

	evl_free_chunk(&evl_lkl_heap, ptr);
}

/* ------------------------------------------------ OOB Print & Panic */

static void evl_lkl_print(const char *str, int len)
{
	if (!str || len <= 0)
		return;

	if (!READ_ONCE(lkl_booting) && !READ_ONCE(lkl_runtime_print_arg))
		return;

	printk(KERN_INFO "[LKL] %.*s", len, str);
}

static void evl_lkl_panic(void)
{
	panic("EVL/LKL kernel panic\n");
}

/* ------------------------------------------------ Semaphores */

struct lkl_sem {
	struct evl_ksem ksem;
};

static struct lkl_sem *evl_lkl_sem_alloc(int count)
{
	struct lkl_sem *sem;

	sem = evl_alloc_chunk(&evl_lkl_heap, sizeof(*sem));
	if (!sem)
		return NULL;

	evl_init_ksem(&sem->ksem, count > 0 ? (unsigned int)count : 0U);
	return sem;
}

static void evl_lkl_sem_free(struct lkl_sem *sem)
{
	if (!sem)
		return;

	evl_destroy_ksem(&sem->ksem);
	evl_free_chunk(&evl_lkl_heap, sem);
}

static void evl_lkl_sem_up(struct lkl_sem *sem)
{
	evl_up(&sem->ksem);
}

static void evl_lkl_sem_down(struct lkl_sem *sem)
{
	int ret;

	EVL_WARN_ON_ONCE(CORE, !running_oob());

	/*
	 * Retry on -EINTR like posix-host.c. Never longjmp out of sem_down()
	 * because lkl_cpu_get() holds cpu.shutdown_gate across sem_down().
	 */
	do {
		ret = evl_down(&sem->ksem);
	} while (ret == -EINTR);
}

/* ------------------------------------------------ Mutexes */

struct lkl_mutex {
	struct evl_kmutex kmutex;
	struct evl_thread *owner;
	unsigned int depth;
	bool recursive;
};

static struct lkl_mutex *evl_lkl_mutex_alloc(int recursive)
{
	struct lkl_mutex *m;

	m = evl_alloc_chunk(&evl_lkl_heap, sizeof(*m));
	if (!m)
		return NULL;

	evl_init_kmutex(&m->kmutex);
	m->owner = NULL;
	m->depth = 0;
	m->recursive = !!recursive;

	return m;
}

static void evl_lkl_mutex_free(struct lkl_mutex *m)
{
	if (!m)
		return;

	evl_destroy_kmutex(&m->kmutex);
	evl_free_chunk(&evl_lkl_heap, m);
}

static void evl_lkl_mutex_lock(struct lkl_mutex *m)
{
	struct evl_thread *curr = evl_current();
	int ret;

	EVL_WARN_ON_ONCE(CORE, !running_oob());

	if (m->recursive && READ_ONCE(m->owner) == curr) {
		m->depth++;
		return;
	}

	do {
		ret = evl_lock_kmutex(&m->kmutex);
	} while (ret == -EINTR);

	WRITE_ONCE(m->owner, curr);
	m->depth = 1;
}

static void evl_lkl_mutex_unlock(struct lkl_mutex *m)
{
	if (m->recursive && m->depth > 1) {
		m->depth--;
		return;
	}

	m->depth = 0;
	WRITE_ONCE(m->owner, NULL);
	evl_unlock_kmutex(&m->kmutex);
}

/* ------------------------------------------------ Thread Ops (Pool) */

static lkl_thread_t evl_lkl_thread_create(void (*f)(void *), void *arg)
{
	return evl_lkl_pool_spawn(&lkl_pool, f, arg);
}

static void evl_lkl_thread_exit(void)
{
	evl_lkl_pool_exit();
}

static int evl_lkl_thread_join(lkl_thread_t tid)
{
	return evl_lkl_pool_join(&lkl_pool, tid);
}

static lkl_thread_t evl_lkl_thread_self(void)
{
	return evl_lkl_pool_self();
}

static int evl_lkl_thread_equal(lkl_thread_t a, lkl_thread_t b)
{
	return a == b;
}

/* ------------------------------------------------ TLS */

struct lkl_tls_key {
	unsigned int idx;
	bool used;
	void (*destructor)(void *);
};

static struct lkl_tls_key lkl_tls_keys[EVL_LKL_MAX_TLS_KEYS];
static DEFINE_HARD_SPINLOCK(lkl_tls_lock);

static struct lkl_tls_key *evl_lkl_tls_alloc(void (*destructor)(void *))
{
	unsigned long flags;
	unsigned int i;

	raw_spin_lock_irqsave(&lkl_tls_lock, flags);
	for (i = 0; i < EVL_LKL_MAX_TLS_KEYS; i++) {
		if (!lkl_tls_keys[i].used) {
			lkl_tls_keys[i].idx = i;
			lkl_tls_keys[i].used = true;
			lkl_tls_keys[i].destructor = destructor;
			raw_spin_unlock_irqrestore(&lkl_tls_lock, flags);
			return &lkl_tls_keys[i];
		}
	}
	raw_spin_unlock_irqrestore(&lkl_tls_lock, flags);

	return NULL;
}

static void evl_lkl_tls_free(struct lkl_tls_key *key)
{
	unsigned long flags;

	if (!key || key->idx >= EVL_LKL_MAX_TLS_KEYS)
		return;

	raw_spin_lock_irqsave(&lkl_tls_lock, flags);
	key->used = false;
	key->destructor = NULL;
	raw_spin_unlock_irqrestore(&lkl_tls_lock, flags);
}

static int evl_lkl_tls_set(struct lkl_tls_key *key, void *data)
{
	struct evl_thread *curr = evl_current();

	if (!curr || !key || key->idx >= EVL_LKL_MAX_TLS_KEYS || !key->used)
		return -1;

	curr->lkl_tls[key->idx] = data;
	return 0;
}

static void *evl_lkl_tls_get(struct lkl_tls_key *key)
{
	struct evl_thread *curr = evl_current();

	if (!curr || !key || key->idx >= EVL_LKL_MAX_TLS_KEYS || !key->used)
		return NULL;

	return curr->lkl_tls[key->idx];
}

/* ------------------------------------------------ Memory Ops */

static void *evl_lkl_mem_alloc(unsigned long size)
{
	return evl_alloc_chunk(&evl_lkl_heap, size);
}

static void evl_lkl_mem_free(void *ptr)
{
	if (ptr)
		evl_free_chunk(&evl_lkl_heap, ptr);
}

static void *evl_lkl_page_alloc(unsigned long size)
{
	unsigned long flags;
	void *addr = NULL;

	if (!lkl_ram_region || !lkl_ram_region->active)
		return NULL;

	raw_spin_lock_irqsave(&lkl_ram_lock, flags);
	if (!(lkl_ram_region->flags & EVL_MEM_F_IN_USE) &&
	    size <= lkl_ram_region->size) {
		lkl_ram_region->flags |= EVL_MEM_F_IN_USE;
		addr = lkl_ram_region->vaddr;
	}
	raw_spin_unlock_irqrestore(&lkl_ram_lock, flags);

	return addr;
}

static void evl_lkl_page_free(void *addr, unsigned long size)
{
	unsigned long flags;

	if (!lkl_ram_region || !lkl_ram_region->active)
		return;

	raw_spin_lock_irqsave(&lkl_ram_lock, flags);
	if (addr == lkl_ram_region->vaddr)
		lkl_ram_region->flags &= ~EVL_MEM_F_IN_USE;
	raw_spin_unlock_irqrestore(&lkl_ram_lock, flags);
}

/* ------------------------------------------------ Time & Non-Blocking Timers */

struct evl_lkl_timer {
	struct evl_timer evl_timer;
	void (*fn)(void);
	bool in_use;
	bool dead;
	bool pending;
};

static struct evl_lkl_timer lkl_timers[EVL_LKL_MAX_TIMERS];
static DEFINE_HARD_SPINLOCK(lkl_timer_lock);
static struct evl_ksem lkl_timer_fire_sem;
static struct evl_kthread lkl_timer_kthread;
static bool lkl_timer_kthread_started;
static atomic_t lkl_timer_busy = ATOMIC_INIT(0);
static void *lkl_timer_stack_base;
static void *lkl_timer_stack_top;
static struct lkl_jmp_buf lkl_timer_exit_jb;

static unsigned long long evl_lkl_time(void)
{
	return (unsigned long long)evl_ktime_monotonic();
}

static void evl_lkl_timer_handler(struct evl_timer *et)
{
	struct evl_lkl_timer *t = container_of(et, struct evl_lkl_timer, evl_timer);
	unsigned long flags;
	bool wake = false;

	raw_spin_lock_irqsave(&lkl_timer_lock, flags);
	if (!t->dead && t->fn) {
		t->pending = true;
		wake = true;
	}
	raw_spin_unlock_irqrestore(&lkl_timer_lock, flags);

	if (wake)
		evl_up(&lkl_timer_fire_sem);
}

static void evl_lkl_invoke_timer_fn(void *arg)
{
	void (*fn)(void) = arg;

	fn();
}

static void evl_lkl_timer_worker_main(void *arg)
{
	for (;;) {
		unsigned long flags;
		unsigned int i;

		if (evl_down(&lkl_timer_fire_sem)) {
			if (evl_kthread_should_stop())
				break;
			continue;
		}

		for (;;) {
			void (*fn)(void) = NULL;

			raw_spin_lock_irqsave(&lkl_timer_lock, flags);
			for (i = 0; i < EVL_LKL_MAX_TIMERS; i++) {
				struct evl_lkl_timer *t = &lkl_timers[i];

				if (!t->dead && t->pending) {
					t->pending = false;
					fn = t->fn;
					break;
				}
			}
			raw_spin_unlock_irqrestore(&lkl_timer_lock, flags);

			if (!fn)
				break;

			atomic_inc(&lkl_timer_busy);
			evl_lkl_call_on_stack(lkl_timer_stack_top,
					      &lkl_timer_exit_jb,
					      evl_lkl_invoke_timer_fn,
					      (void *)fn);
			if (unlikely(READ_ONCE(*(u64 *)lkl_timer_stack_base) !=
				     EVL_LKL_STACK_CANARY)) {
				printk(EVL_ERR "LKL timer stack canary corrupted\n");
				BUG();
			}
			atomic_dec(&lkl_timer_busy);
		}
	}
}

static void *evl_lkl_timer_alloc(void (*fn)(void))
{
	struct evl_lkl_timer *t = NULL;
	unsigned long flags;
	unsigned int i;

	if (!fn)
		return NULL;

	raw_spin_lock_irqsave(&lkl_timer_lock, flags);
	for (i = 0; i < EVL_LKL_MAX_TIMERS; i++) {
		if (!lkl_timers[i].in_use) {
			t = &lkl_timers[i];
			t->in_use = true;
			t->dead = false;
			t->pending = false;
			t->fn = fn;
			break;
		}
	}
	raw_spin_unlock_irqrestore(&lkl_timer_lock, flags);

	if (!t)
		return NULL;

	evl_init_timer(&t->evl_timer, &evl_mono_clock, evl_lkl_timer_handler);
	return t;
}

static int evl_lkl_timer_set_oneshot(void *timer, unsigned long delta)
{
	struct evl_lkl_timer *t = timer;
	ktime_t now;
	u64 max_delta, clamped;

	if (!t || READ_ONCE(t->dead) || !READ_ONCE(t->in_use))
		return -EINVAL;

	/*
	 * LKL enables CONFIG_NO_HZ_IDLE and may pass delta up to ULONG_MAX.
	 * Clamp strictly below KTIME_MAX - now to avoid signed overflow into
	 * negative ktime_t and an immediate timer storm.
	 *
	 * Never hold lkl_timer_lock across evl_start_timer(): evl_core_tick()
	 * holds timer->base->lock when invoking evl_lkl_timer_handler(), which
	 * acquires lkl_timer_lock (holding lkl_timer_lock -> base->lock would
	 * ABBA-deadlock on SMP).
	 */
	now = evl_read_clock(&evl_mono_clock);
	max_delta = (u64)(KTIME_MAX - now) >> 1;
	clamped = min_t(u64, delta, max_delta);
	if (clamped == 0)
		clamped = 1;

	evl_start_timer(&t->evl_timer, ktime_add_ns(now, clamped), EVL_INFINITE);

	return 0;
}

/*
 * Never wait for evl-lkl-timer inside timer_free(): lkl_sys_halt() calls
 * tick_suspend_local() -> clockevent_set_state_shutdown() while still holding
 * the LKL CPU, so waiting for evl-lkl-timer (which may be calling
 * lkl_trigger_irq() -> lkl_cpu_get()) would ABBA-deadlock.
 * Static slots + dead flag guarantee both zero deadlock and zero UAF.
 */
static void evl_lkl_timer_free(void *timer)
{
	struct evl_lkl_timer *t = timer;
	unsigned long flags;

	if (!t)
		return;

	raw_spin_lock_irqsave(&lkl_timer_lock, flags);
	if (!t->in_use) {
		raw_spin_unlock_irqrestore(&lkl_timer_lock, flags);
		return;
	}
	t->dead = true;
	t->pending = false;
	t->fn = NULL;
	raw_spin_unlock_irqrestore(&lkl_timer_lock, flags);

	/* Stop & destroy outside lkl_timer_lock to respect base->lock order */
	evl_stop_timer(&t->evl_timer);
	evl_destroy_timer(&t->evl_timer);

	raw_spin_lock_irqsave(&lkl_timer_lock, flags);
	t->in_use = false;
	raw_spin_unlock_irqrestore(&lkl_timer_lock, flags);
}

/* ------------------------------------------------ jmp_buf & local mem* */

static void evl_lkl_jmp_buf_longjmp(struct lkl_jmp_buf *jmpb, int val)
{
	evl_lkl_longjmp(jmpb, val);
}

static void *evl_lkl_memcpy(void *dest, const void *src, unsigned long count)
{
	u8 *d = dest;
	const u8 *s = src;

	while (count--)
		*d++ = *s++;
	return dest;
}

static void *evl_lkl_memset(void *s, int c, unsigned long count)
{
	u8 *p = s;

	while (count--)
		*p++ = (u8)c;
	return s;
}

static void *evl_lkl_memmove(void *dest, const void *src, unsigned long count)
{
	u8 *d = dest;
	const u8 *s = src;

	if (d < s) {
		while (count--)
			*d++ = *s++;
	} else if (d > s) {
		d += count;
		s += count;
		while (count--)
			*--d = *--s;
	}
	return dest;
}

/* ------------------------------------------------ Host Ops Table (42 fields) */

static struct lkl_host_operations evl_lkl_host_ops = {
	.virtio_devices		= NULL,
	.print			= evl_lkl_print,
	.panic			= evl_lkl_panic,
	.sem_alloc		= evl_lkl_sem_alloc,
	.sem_free		= evl_lkl_sem_free,
	.sem_up			= evl_lkl_sem_up,
	.sem_down		= evl_lkl_sem_down,
	.mutex_alloc		= evl_lkl_mutex_alloc,
	.mutex_free		= evl_lkl_mutex_free,
	.mutex_lock		= evl_lkl_mutex_lock,
	.mutex_unlock		= evl_lkl_mutex_unlock,
	.thread_create		= evl_lkl_thread_create,
	.thread_detach		= NULL,
	.thread_exit		= evl_lkl_thread_exit,
	.thread_join		= evl_lkl_thread_join,
	.thread_self		= evl_lkl_thread_self,
	.thread_equal		= evl_lkl_thread_equal,
	.thread_stack		= NULL,
	.tls_alloc		= evl_lkl_tls_alloc,
	.tls_free		= evl_lkl_tls_free,
	.tls_set		= evl_lkl_tls_set,
	.tls_get		= evl_lkl_tls_get,
	.mem_alloc		= evl_lkl_mem_alloc,
	.mem_free		= evl_lkl_mem_free,
	.page_alloc		= evl_lkl_page_alloc,
	.page_free		= evl_lkl_page_free,
	.time			= evl_lkl_time,
	.timer_alloc		= evl_lkl_timer_alloc,
	.timer_set_oneshot	= evl_lkl_timer_set_oneshot,
	.timer_free		= evl_lkl_timer_free,
	.ioremap		= NULL,
	.iomem_access		= NULL,
	.jmp_buf_set		= evl_lkl_jmp_buf_set,
	.jmp_buf_longjmp	= evl_lkl_jmp_buf_longjmp,
	.memcpy			= evl_lkl_memcpy,
	.memset			= evl_lkl_memset,
	.memmove		= evl_lkl_memmove,
	.mmap			= NULL,
	.munmap			= NULL,
	.shmem_init		= NULL,
	.shmem_mmap		= NULL,
	.pci_ops		= NULL,
};

/* ------------------------------------------------ Selftest Helpers (Pre-Seal) */

struct evl_lkl_join_helper {
	struct evl_kthread kthread;
	struct evl_ksem go_sem;
	struct evl_ksem done_sem;
	lkl_thread_t target_tid;
	int result;
	bool started;
};

static struct evl_lkl_join_helper lkl_test_helpers[2];

static void evl_lkl_join_helper_main(void *arg)
{
	struct evl_lkl_join_helper *h = arg;

	for (;;) {
		if (evl_down(&h->go_sem)) {
			if (evl_kthread_should_stop())
				break;
			continue;
		}
		h->result = evl_lkl_pool_join(&lkl_pool, READ_ONCE(h->target_tid));
		evl_up(&h->done_sem);
	}
}

static int evl_lkl_start_test_helpers(void)
{
	int i, ret;

	for (i = 0; i < 2; i++) {
		struct evl_lkl_join_helper *h = &lkl_test_helpers[i];

		evl_init_ksem(&h->go_sem, 0);
		evl_init_ksem(&h->done_sem, 0);
		h->target_tid = 0;
		h->result = -1;
		ret = evl_run_kthread(&h->kthread, evl_lkl_join_helper_main, h,
				      EVL_LKL_WORKER_PRIO, 0,
				      "evl-lkl-test-%d", i);
		if (ret) {
			evl_destroy_ksem(&h->done_sem);
			evl_destroy_ksem(&h->go_sem);
			return ret;
		}
		h->started = true;
	}

	return 0;
}

static void evl_lkl_stop_test_helpers(void)
{
	int i;

	for (i = 0; i < 2; i++) {
		struct evl_lkl_join_helper *h = &lkl_test_helpers[i];

		if (h->started) {
			evl_stop_kthread(&h->kthread);
			h->started = false;
			evl_destroy_ksem(&h->done_sem);
			evl_destroy_ksem(&h->go_sem);
		}
	}
}

/* ------------------------------------------------ Boundary-Condition Selftests */

static atomic_t selftest_timer_hits;

static void selftest_timer_cb(void)
{
	atomic_inc(&selftest_timer_hits);
}

struct selftest_sem_arg {
	struct evl_ksem *gate;
	struct evl_ksem *done;
};

static void selftest_unjoined_fn(void *arg)
{
	struct evl_ksem *done = arg;

	evl_up(done);
	evl_lkl_pool_exit();
}

static void selftest_trivial_fn(void *arg)
{
	(void)arg;
	evl_lkl_pool_exit();
}

static void selftest_gated_fn(void *arg)
{
	struct selftest_sem_arg *sa = arg;

	if (sa->done)
		evl_up(sa->done);
	while (evl_down(sa->gate) == -EINTR)
		;
	evl_lkl_pool_exit();
}

static int evl_lkl_run_selftests(void)
{
	unsigned long ram_start = (unsigned long)lkl_ram_region->vaddr;
	unsigned long ram_end = ram_start + lkl_ram_region->size;
	struct evl_mem_region *bad_r;
	void *t;
	ktime_t t0, t1;
	s64 elapsed_ms;
	long params[6] = { 0 };
	long pid;
	lkl_thread_t self_before, tid, tid_old;
	unsigned int baseline_active, i, spawned = 0;
	lkl_thread_t *fill_tids;
	struct evl_ksem gate_sem, done_sem;
	struct selftest_sem_arg sa;
	u64 exh_before;
	int ret;

	/* 1. LKL internal selftest: kmalloc, alloc_pages+PFN, 16KB stack, msleep(20), kthread */
	printk(EVL_INFO "LKL selftest: [1] internal selftest...\n");
	t0 = evl_ktime_monotonic();
	ret = lkl_evl_selftest(ram_start, ram_end);
	t1 = evl_ktime_monotonic();
	if (ret) {
		printk(EVL_ERR "LKL selftest[1/internal] FAILED (%d)\n", ret);
		return ret;
	}
	elapsed_ms = ktime_to_ms(ktime_sub(t1, t0));
	printk(EVL_INFO "LKL selftest: [1] done (%lld ms)\n", elapsed_ms);
	if (elapsed_ms < 15 || elapsed_ms > 2000) {
		printk(EVL_ERR "LKL selftest[1/timer-msleep] elapsed=%lld ms out of range\n",
		       elapsed_ms);
		return -ETIMEDOUT;
	}

	/* 2. Boot memory allocation seal must reject post-seal requests with -EPERM */
	printk(EVL_INFO "LKL selftest: [2] seal...\n");
	bad_r = evl_mem_alloc_region("post-seal-test", EVL_MEM_LKL_RAM,
				     PAGE_SIZE, EVL_MEM_F_PRIVATE);
	if (!IS_ERR(bad_r) || PTR_ERR(bad_r) != -EPERM) {
		printk(EVL_ERR "LKL selftest[2/seal] FAILED (ret=%ld)\n",
		       IS_ERR(bad_r) ? PTR_ERR(bad_r) : 0L);
		return -EINVAL;
	}

	/* 3. Huge delta (ULONG_MAX) clamp & non-blocking armed timer_free */
	printk(EVL_INFO "LKL selftest: [3] timer clamp & free...\n");
	atomic_set(&selftest_timer_hits, 0);
	t = evl_lkl_timer_alloc(selftest_timer_cb);
	if (!t) {
		printk(EVL_ERR "LKL selftest[3/timer] timer_alloc FAILED\n");
		return -ENOMEM;
	}
	ret = evl_lkl_timer_set_oneshot(t, ULONG_MAX);
	if (ret) {
		evl_lkl_timer_free(t);
		printk(EVL_ERR "LKL selftest[3/timer] set_oneshot FAILED (%d)\n", ret);
		return ret;
	}
	evl_sleep(5 * NSEC_PER_MSEC);
	if (atomic_read(&selftest_timer_hits) != 0) {
		evl_lkl_timer_free(t);
		printk(EVL_ERR "LKL selftest[3/timer] ULONG_MAX fired prematurely (%d)\n",
		       atomic_read(&selftest_timer_hits));
		return -EIO;
	}
	evl_lkl_timer_free(t);

	/* 4. Thread pool boundary tests */
	printk(EVL_INFO "LKL selftest: [4a] unjoined exit...\n");
	baseline_active = READ_ONCE(lkl_pool.active_cnt);
	evl_init_ksem(&gate_sem, 0);
	evl_init_ksem(&done_sem, 0);

	/* 4a. Unjoined exit must immediately return slot to free_list */
	tid = evl_lkl_pool_spawn(&lkl_pool, selftest_unjoined_fn, &done_sem);
	if (!tid) {
		ret = -ENOMEM;
		goto out_sems;
	}
	while (evl_down(&done_sem) == -EINTR)
		;
	for (i = 0; i < 50 && READ_ONCE(lkl_pool.active_cnt) != baseline_active; i++)
		evl_sleep(NSEC_PER_MSEC);
	if (READ_ONCE(lkl_pool.active_cnt) != baseline_active) {
		printk(EVL_ERR "LKL selftest[4a/unjoined] active=%u expected=%u\n",
		       lkl_pool.active_cnt, baseline_active);
		ret = -EBUSY;
		goto out_sems;
	}

	/* 4b. Late join after exit and slot reuse */
	printk(EVL_INFO "LKL selftest: [4b] reuse & late join...\n");
	tid_old = evl_lkl_pool_spawn(&lkl_pool, selftest_unjoined_fn, &done_sem);
	if (!tid_old) {
		ret = -ENOMEM;
		goto out_sems;
	}
	while (evl_down(&done_sem) == -EINTR)
		;
	for (i = 0; i < 50 && READ_ONCE(lkl_pool.active_cnt) != baseline_active; i++)
		evl_sleep(NSEC_PER_MSEC);
	/* Run a cycle across the pool to exercise reuse before late join */
	for (i = 0; i < lkl_pool.nr_workers + 8; i++) {
		tid = evl_lkl_pool_spawn(&lkl_pool, selftest_trivial_fn, NULL);
		if (!tid || evl_lkl_pool_join(&lkl_pool, tid) != 0) {
			printk(EVL_ERR "LKL selftest[4b/reuse] FAILED at iter %u\n", i);
			ret = -EIO;
			goto out_sems;
		}
	}
	if (evl_lkl_pool_join(&lkl_pool, tid_old) != 0) {
		printk(EVL_ERR "LKL selftest[4b/late-join] FAILED\n");
		ret = -EIO;
		goto out_sems;
	}

	/* 4c. Concurrent join by two pre-created OOB helper threads */
	printk(EVL_INFO "LKL selftest: [4c] concurrent join...\n");
	sa.gate = &gate_sem;
	sa.done = &done_sem;
	tid = evl_lkl_pool_spawn(&lkl_pool, selftest_gated_fn, &sa);
	if (!tid) {
		ret = -ENOMEM;
		goto out_sems;
	}
	while (evl_down(&done_sem) == -EINTR)
		;
	WRITE_ONCE(lkl_test_helpers[0].target_tid, tid);
	WRITE_ONCE(lkl_test_helpers[1].target_tid, tid);
	evl_up(&lkl_test_helpers[0].go_sem);
	evl_up(&lkl_test_helpers[1].go_sem);
	evl_sleep(5 * NSEC_PER_MSEC);
	evl_up(&gate_sem);
	while (evl_down(&lkl_test_helpers[0].done_sem) == -EINTR)
		;
	while (evl_down(&lkl_test_helpers[1].done_sem) == -EINTR)
		;
	if (lkl_test_helpers[0].result != 0 || lkl_test_helpers[1].result != 0 ||
	    READ_ONCE(lkl_pool.active_cnt) != baseline_active) {
		printk(EVL_ERR "LKL selftest[4c/concurrent-join] FAILED (%d,%d,active=%u)\n",
		       lkl_test_helpers[0].result, lkl_test_helpers[1].result,
		       lkl_pool.active_cnt);
		ret = -EIO;
		goto out_sems;
	}

	/* 4d. Pool exhaustion must immediately return 0 without blocking */
	printk(EVL_INFO "LKL selftest: [4d] pool exhaustion...\n");
	fill_tids = evl_alloc_chunk(&evl_lkl_heap,
				    lkl_pool.nr_workers * sizeof(lkl_thread_t));
	if (!fill_tids) {
		ret = -ENOMEM;
		goto out_sems;
	}
	sa.gate = &gate_sem;
	sa.done = NULL;
	exh_before = READ_ONCE(lkl_pool.exhausted_cnt);
	while (spawned < lkl_pool.nr_workers) {
		tid = evl_lkl_pool_spawn(&lkl_pool, selftest_gated_fn, &sa);
		if (!tid)
			break;
		fill_tids[spawned++] = tid;
	}
	/* One more spawn while completely full must return 0 immediately */
	tid = evl_lkl_pool_spawn(&lkl_pool, selftest_trivial_fn, NULL);
	for (i = 0; i < spawned; i++)
		evl_up(&gate_sem);
	for (i = 0; i < spawned; i++)
		evl_lkl_pool_join(&lkl_pool, fill_tids[i]);
	evl_free_chunk(&evl_lkl_heap, fill_tids);

	if (tid != 0 || READ_ONCE(lkl_pool.exhausted_cnt) <= exh_before ||
	    READ_ONCE(lkl_pool.active_cnt) != baseline_active) {
		printk(EVL_ERR "LKL selftest[4d/exhaust] FAILED (tid=%lu, active=%u)\n",
		       tid, lkl_pool.active_cnt);
		ret = -EIO;
		goto out_sems;
	}

	/* 5. LKL syscall (__NR_getpid) & host0 tid persistence on evl-lkl-boot */
	printk(EVL_INFO "LKL selftest: [5] syscall getpid...\n");
	self_before = evl_lkl_pool_self();
	pid = lkl_syscall(EVL_LKL_NR_getpid, params);
	if (pid <= 0 || evl_lkl_pool_self() != self_before) {
		printk(EVL_ERR "LKL selftest[5/syscall] FAILED (pid=%ld)\n", pid);
		ret = -EIO;
		goto out_sems;
	}

	/* 6. Check all 34 guarded 64KB stack canaries */
	printk(EVL_INFO "LKL selftest: [6] canaries...\n");
	ret = evl_lkl_pool_check_canaries(&lkl_pool);
	if (ret ||
	    READ_ONCE(*(u64 *)lkl_timer_stack_base) != EVL_LKL_STACK_CANARY) {
		printk(EVL_ERR "LKL selftest[6/canaries] FAILED\n");
		ret = -EFAULT;
		goto out_sems;
	}

	printk(EVL_INFO "LKL selftest PASSED (ram/pfn/seal ok, msleep=%lldms, clamp/timer_free ok, pool peak=%u/%u created=%llu exited=%llu joined=%llu exhausted=%llu, getpid=%ld, canaries ok)\n",
	       elapsed_ms, lkl_pool.peak_active, lkl_pool.nr_workers,
	       lkl_pool.total_created, lkl_pool.total_exited,
	       lkl_pool.total_joined, lkl_pool.exhausted_cnt, pid);
	ret = 0;

out_sems:
	evl_destroy_ksem(&done_sem);
	evl_destroy_ksem(&gate_sem);
	return ret;
}

/* ------------------------------------------------ Out-of-Pool Bootstrap Thread */

enum evl_lkl_boot_cmd {
	EVL_LKL_BOOT_CMD_NONE = 0,
	EVL_LKL_BOOT_CMD_START,
	EVL_LKL_BOOT_CMD_EXEC,
	EVL_LKL_BOOT_CMD_HALT,
};

static struct evl_kthread lkl_boot_kthread;
static bool lkl_boot_kthread_started;
static void *lkl_boot_stack_base;
static void *lkl_boot_stack_top;
static struct lkl_jmp_buf lkl_boot_exit_jb;
static struct evl_ksem lkl_boot_cmd_sem;
static enum evl_lkl_boot_cmd lkl_boot_cmd;
static int lkl_boot_result;
static struct completion lkl_boot_done;
static struct evl_inband_notify lkl_boot_done_notify;

static DEFINE_MUTEX(lkl_exec_mutex);
static long (*lkl_exec_fn)(void *);
static void *lkl_exec_arg;
static long lkl_exec_result;

static void evl_lkl_do_start_on_stack(void *unused)
{
	int ret;

	ret = lkl_init(&evl_lkl_host_ops);
	if (ret) {
		printk(EVL_ERR "lkl_init() failed (%d)\n", ret);
		lkl_boot_result = ret;
		return;
	}

	ret = lkl_start_kernel("mem=%luM loglevel=6", lkl_mem_mb_arg);
	if (ret) {
		printk(EVL_ERR "lkl_start_kernel() failed (%d)\n", ret);
		lkl_cleanup();
		lkl_boot_result = ret;
		return;
	}

	ret = lkl_evl_vfs_init(evl_lkl_on_file_release);
	if (ret) {
		printk(EVL_ERR "lkl_evl_vfs_init() failed (%d)\n", ret);
		lkl_boot_result = ret;
		return;
	}

	if (lkl_selftest_arg) {
		ret = evl_lkl_run_selftests();
		if (ret) {
			lkl_boot_result = ret;
			return;
		}
	}

	lkl_boot_result = 0;
}

static void evl_lkl_do_exec_on_stack(void *unused)
{
	long (*fn)(void *) = READ_ONCE(lkl_exec_fn);
	void *arg = READ_ONCE(lkl_exec_arg);

	WRITE_ONCE(lkl_exec_result, fn ? fn(arg) : -EINVAL);
}

static void evl_lkl_do_halt_on_stack(void *unused)
{
	if (lkl_is_running())
		lkl_sys_halt();
	lkl_cleanup();
	lkl_boot_result = 0;
}

static void evl_lkl_boot_worker_main(void *unused)
{
	for (;;) {
		enum evl_lkl_boot_cmd cmd;

		if (evl_down(&lkl_boot_cmd_sem)) {
			if (evl_kthread_should_stop())
				break;
			continue;
		}

		cmd = READ_ONCE(lkl_boot_cmd);
		WRITE_ONCE(lkl_boot_cmd, EVL_LKL_BOOT_CMD_NONE);

		if (cmd == EVL_LKL_BOOT_CMD_START) {
			evl_lkl_call_on_stack(lkl_boot_stack_top,
					      &lkl_boot_exit_jb,
					      evl_lkl_do_start_on_stack,
					      NULL);
			if (unlikely(READ_ONCE(*(u64 *)lkl_boot_stack_base) !=
				     EVL_LKL_STACK_CANARY)) {
				printk(EVL_ERR "LKL boot stack canary corrupted\n");
				BUG();
			}
			evl_inband_notify_post(&lkl_boot_done_notify);
		} else if (cmd == EVL_LKL_BOOT_CMD_EXEC) {
			evl_lkl_call_on_stack(lkl_boot_stack_top,
					      &lkl_boot_exit_jb,
					      evl_lkl_do_exec_on_stack,
					      NULL);
			if (unlikely(READ_ONCE(*(u64 *)lkl_boot_stack_base) !=
				     EVL_LKL_STACK_CANARY)) {
				printk(EVL_ERR "LKL boot stack canary corrupted\n");
				BUG();
			}
			evl_inband_notify_post(&lkl_boot_done_notify);
		} else if (cmd == EVL_LKL_BOOT_CMD_HALT) {
			evl_lkl_call_on_stack(lkl_boot_stack_top,
					      &lkl_boot_exit_jb,
					      evl_lkl_do_halt_on_stack,
					      NULL);
			evl_inband_notify_post(&lkl_boot_done_notify);
			break;
		}
	}
}

long evl_lkl_exec_in_host0_collect(long (*fn)(void *), void *arg,
				   void (*collect_locked)(void *),
				   void *collect_ctx)
{
	long ret;

	inband_context_only();

	if (!fn)
		return -EINVAL;

	mutex_lock(&lkl_exec_mutex);
	if (!evl_lkl_is_ready()) {
		mutex_unlock(&lkl_exec_mutex);
		return -ENODEV;
	}

	WRITE_ONCE(lkl_exec_fn, fn);
	WRITE_ONCE(lkl_exec_arg, arg);
	WRITE_ONCE(lkl_exec_result, -EIO);
	reinit_completion(&lkl_boot_done);
	WRITE_ONCE(lkl_boot_cmd, EVL_LKL_BOOT_CMD_EXEC);
	evl_up(&lkl_boot_cmd_sem);

	wait_for_completion(&lkl_boot_done);
	evl_inband_notify_drain(&lkl_boot_done_notify);
	ret = READ_ONCE(lkl_exec_result);
	WRITE_ONCE(lkl_exec_fn, NULL);
	WRITE_ONCE(lkl_exec_arg, NULL);
	if (collect_locked)
		collect_locked(collect_ctx);
	mutex_unlock(&lkl_exec_mutex);

	return ret;
}

long evl_lkl_exec_in_host0(long (*fn)(void *), void *arg)
{
	return evl_lkl_exec_in_host0_collect(fn, arg, NULL, NULL);
}

/* ------------------------------------------------ Public Init & Rollback */

static void evl_lkl_reset_timers(void)
{
	unsigned int i;

	for (i = 0; i < EVL_LKL_MAX_TIMERS; i++)
		evl_lkl_timer_free(&lkl_timers[i]);
}

static struct evl_kthread seal_probe_kthread;

static int __init evl_lkl_verify_boot_seals(void)
{
	struct evl_mem_region *bad_r;
	int ret;

	if (!evl_lkl_pool_is_sealed(&lkl_pool) ||
	    !evl_kthread_boot_is_sealed()) {
		printk(EVL_ERR "LKL selftest[seal] FAILED: seal flags not set\n");
		return -EIO;
	}

	ret = evl_lkl_pool_init(&lkl_pool, &evl_lkl_heap,
				lkl_stacks_region, lkl_pool.nr_workers);
	if (ret != -EPERM) {
		printk(EVL_ERR "LKL selftest[seal] FAILED: pool_init returned %d\n",
		       ret);
		return -EIO;
	}

	ret = evl_run_kthread(&seal_probe_kthread, selftest_trivial_fn, NULL,
			      EVL_LKL_WORKER_PRIO, 0, "evl-lkl-sealed-probe");
	if (ret != -EPERM) {
		printk(EVL_ERR "LKL selftest[seal] FAILED: evl_run_kthread returned %d\n",
		       ret);
		return -EIO;
	}

	bad_r = evl_mem_alloc_region("evl-lkl-sealed-probe", EVL_MEM_LKL_RAM,
				     PAGE_SIZE, EVL_MEM_F_PRIVATE);
	if (!IS_ERR(bad_r) || PTR_ERR(bad_r) != -EPERM) {
		printk(EVL_ERR "LKL selftest[seal] FAILED: mem_alloc returned %ld\n",
		       IS_ERR(bad_r) ? PTR_ERR(bad_r) : 0L);
		return -EIO;
	}

	printk(EVL_INFO "LKL boot seal check passed (mem=-EPERM, pool=-EPERM, kthread=-EPERM)\n");
	return 0;
}

int evl_lkl_cleanup(void)
{
	unsigned long timeout;
	unsigned int active;
	int wait_ms;

	inband_context_only();

	if (READ_ONCE(lkl_parked)) {
		printk(EVL_WARNING "LKL already parked; skipping teardown to avoid UAF\n");
		return -EBUSY;
	}

	/* R1: Ask evl-lkl-boot to run lkl_sys_halt() + lkl_cleanup() if running */
	mutex_lock(&lkl_exec_mutex);
	WRITE_ONCE(lkl_ready, false);
	if (lkl_boot_kthread_started && lkl_is_running()) {
		reinit_completion(&lkl_boot_done);
		WRITE_ONCE(lkl_boot_cmd, EVL_LKL_BOOT_CMD_HALT);
		evl_up(&lkl_boot_cmd_sem);
		timeout = wait_for_completion_timeout(&lkl_boot_done,
					msecs_to_jiffies(EVL_LKL_BOOT_TIMEOUT_MS));
		if (timeout == 0) {
			WRITE_ONCE(lkl_parked, true);
			mutex_unlock(&lkl_exec_mutex);
			printk(EVL_ERR "LKL halt timed out after %u ms; leaving LKL and EVL core parked to prevent UAF\n",
			       EVL_LKL_BOOT_TIMEOUT_MS);
			return -ETIMEDOUT;
		}
		evl_inband_notify_drain(&lkl_boot_done_notify);
	}
	mutex_unlock(&lkl_exec_mutex);

	/*
	 * Disarm all timers (non-blocking) and confirm every pool worker and
	 * the timer thread have unwound off their 64KB stacks before stopping
	 * kthreads or releasing memory. A worker stuck in evl_lkl_sem_down()
	 * ignores -EINTR, so calling evl_stop_kthread() on it would hang or
	 * risk tearing down in-use stacks; park safely instead.
	 */
	evl_lkl_reset_timers();

	for (wait_ms = 0; wait_ms < 200; wait_ms++) {
		if (evl_lkl_pool_active_count(&lkl_pool) == 0 &&
		    atomic_read(&lkl_timer_busy) == 0)
			break;
		msleep(1);
	}

	active = evl_lkl_pool_active_count(&lkl_pool);
	if (active != 0 || atomic_read(&lkl_timer_busy) != 0) {
		WRITE_ONCE(lkl_parked, true);
		printk(EVL_ERR "LKL still busy during teardown (active_workers=%u, timer_busy=%d); leaving LKL and EVL core parked to prevent UAF\n",
		       active, atomic_read(&lkl_timer_busy));
		return -EBUSY;
	}

	/* R2: Stop all EVL oob threads (helpers, timer, boot, pool) */
	evl_lkl_stop_test_helpers();

	if (lkl_timer_kthread_started) {
		evl_stop_kthread(&lkl_timer_kthread);
		lkl_timer_kthread_started = false;
		evl_destroy_ksem(&lkl_timer_fire_sem);
	}

	if (lkl_boot_kthread_started) {
		evl_stop_kthread(&lkl_boot_kthread);
		lkl_boot_kthread_started = false;
		evl_destroy_ksem(&lkl_boot_cmd_sem);
	}

	evl_lkl_pool_cleanup(&lkl_pool, &evl_lkl_heap);

	/* R3: Destroy EVL LKL metadata heap */
	if (lkl_heap_initialized) {
		evl_destroy_heap(&evl_lkl_heap);
		lkl_heap_initialized = false;
	}

	/* R4: Free independent EVL memory regions in reverse order */
	if (lkl_stacks_region) {
		evl_mem_free_region(lkl_stacks_region);
		lkl_stacks_region = NULL;
	}
	if (lkl_heap_region) {
		evl_mem_free_region(lkl_heap_region);
		lkl_heap_region = NULL;
	}
	if (lkl_ram_region) {
		evl_mem_free_region(lkl_ram_region);
		lkl_ram_region = NULL;
	}

	return 0;
}

int __init evl_lkl_init(void)
{
	size_t ram_bytes, heap_usable, heap_pagemap, heap_total;
	unsigned int nr_workers, nr_stacks;
	unsigned long timeout;
	int ret;

	inband_context_only();

	if (lkl_mem_mb_arg < 8)
		lkl_mem_mb_arg = 8;
	if (lkl_pool_size_arg < 16)
		lkl_pool_size_arg = 16;

	nr_workers = lkl_pool_size_arg;
	nr_stacks = nr_workers + 2; /* pool workers + boot + timer */

	/* 1. Allocate & register EVL_MEM_LKL_RAM */
	ram_bytes = lkl_mem_mb_arg << 20;
	lkl_ram_region = evl_mem_alloc_region("evl-lkl-ram",
					      EVL_MEM_LKL_RAM,
					      ram_bytes,
					      EVL_MEM_F_PRIVATE);
	if (IS_ERR(lkl_ram_region)) {
		ret = PTR_ERR(lkl_ram_region);
		lkl_ram_region = NULL;
		return ret;
	}

	/* 2. Allocate & register EVL_MEM_LKL_HOST_HEAP (embedded pagemap) */
	heap_usable = PAGE_ALIGN((size_t)CONFIG_EVL_LKL_HOST_HEAP_KB << 10);
	heap_pagemap = PAGE_ALIGN((heap_usable >> EVL_HEAP_PAGE_SHIFT) *
				  sizeof(struct evl_heap_pgentry));
	heap_total = PAGE_ALIGN(heap_usable + heap_pagemap + PAGE_SIZE);
	lkl_heap_region = evl_mem_alloc_region("evl-lkl-heap",
					       EVL_MEM_LKL_HOST_HEAP,
					       heap_total,
					       EVL_MEM_F_PRIVATE);
	if (IS_ERR(lkl_heap_region)) {
		ret = PTR_ERR(lkl_heap_region);
		lkl_heap_region = NULL;
		goto fail;
	}

	ret = evl_init_heap_in_region(&evl_lkl_heap, lkl_heap_region);
	if (ret)
		goto fail;
	lkl_heap_initialized = true;

	/* 3. Allocate & register guarded 64KB stack slots (4KB guard/slot) */
	lkl_stacks_region = evl_mem_alloc_guarded_slots("evl-lkl-stacks",
							EVL_MEM_THREAD_STACKS,
							nr_stacks,
							EVL_LKL_STACK_SIZE,
							EVL_MEM_F_PRIVATE);
	if (IS_ERR(lkl_stacks_region)) {
		ret = PTR_ERR(lkl_stacks_region);
		lkl_stacks_region = NULL;
		goto fail;
	}

	/* 4. Pre-create EVL OOB worker pool */
	ret = evl_lkl_pool_init(&lkl_pool, &evl_lkl_heap,
				lkl_stacks_region, nr_workers);
	if (ret)
		goto fail;

	/* 5. Pre-create out-of-pool timer worker (prio=2, 64KB guarded stack) */
	lkl_timer_stack_base = lkl_stacks_region->slot_vaddrs[nr_workers + 1];
	lkl_timer_stack_top = (u8 *)lkl_timer_stack_base + EVL_LKL_STACK_SIZE;
	*(u64 *)lkl_timer_stack_base = EVL_LKL_STACK_CANARY;
	evl_init_ksem(&lkl_timer_fire_sem, 0);
	ret = evl_run_kthread(&lkl_timer_kthread, evl_lkl_timer_worker_main,
			      NULL, EVL_LKL_TIMER_PRIO, 0, "evl-lkl-timer");
	if (ret) {
		evl_destroy_ksem(&lkl_timer_fire_sem);
		goto fail;
	}
	lkl_timer_kthread_started = true;

	/* 6. Pre-create selftest concurrent-join helpers BEFORE sealing */
	if (lkl_selftest_arg) {
		ret = evl_lkl_start_test_helpers();
		if (ret)
			goto fail;
	}

	/* 7. Pre-create out-of-pool bootstrap thread (prio=1, 64KB guarded stack) */
	lkl_boot_stack_base = lkl_stacks_region->slot_vaddrs[nr_workers];
	lkl_boot_stack_top = (u8 *)lkl_boot_stack_base + EVL_LKL_STACK_SIZE;
	*(u64 *)lkl_boot_stack_base = EVL_LKL_STACK_CANARY;
	evl_init_ksem(&lkl_boot_cmd_sem, 0);
	init_completion(&lkl_boot_done);
	evl_init_inband_notify(&lkl_boot_done_notify, EVL_NOTIFY_COMPLETE,
			       0, &lkl_boot_done);
	ret = evl_run_kthread(&lkl_boot_kthread, evl_lkl_boot_worker_main,
			      NULL, EVL_LKL_WORKER_PRIO, 0, "evl-lkl-boot");
	if (ret) {
		evl_destroy_ksem(&lkl_boot_cmd_sem);
		goto fail;
	}
	lkl_boot_kthread_started = true;

	/*
	 * 8. Seal boot-time memory allocation, thread pool, and EVL kthread
	 * creation STRICTLY BEFORE calling lkl_start_kernel(), proving LKL
	 * boots with zero Linux dynamic allocations or kthread creations.
	 */
	evl_lkl_pool_seal(&lkl_pool);
	evl_kthread_seal_boot_alloc();
	evl_mem_seal_boot_alloc();

	if (lkl_selftest_arg) {
		ret = evl_lkl_verify_boot_seals();
		if (ret)
			goto fail;
	}

	/* 9. Trigger LKL boot inside evl-lkl-boot (pure OOB on 64KB stack) */
	WRITE_ONCE(lkl_booting, true);
	WRITE_ONCE(lkl_boot_result, -EIO);
	WRITE_ONCE(lkl_boot_cmd, EVL_LKL_BOOT_CMD_START);
	evl_up(&lkl_boot_cmd_sem);

	timeout = wait_for_completion_timeout(&lkl_boot_done,
					      msecs_to_jiffies(EVL_LKL_BOOT_TIMEOUT_MS));
	if (timeout == 0) {
		WRITE_ONCE(lkl_booting, false);
		WRITE_ONCE(lkl_parked, true);
		printk(EVL_ERR "LKL boot timed out after %u ms; leaving LKL and EVL core parked to prevent UAF\n",
		       EVL_LKL_BOOT_TIMEOUT_MS);
		return -ETIMEDOUT;
	}

	evl_inband_notify_drain(&lkl_boot_done_notify);
	WRITE_ONCE(lkl_booting, false);

	if (lkl_boot_result) {
		ret = lkl_boot_result;
		goto fail;
	}

	WRITE_ONCE(lkl_ready, true);

	/* Selftest helpers are no longer needed once boot selftest finishes */
	evl_lkl_stop_test_helpers();

	printk(EVL_INFO "LKL started under EVL (mem=%luMB, pool=%u workers, active=%u, peak=%u)\n",
	       lkl_mem_mb_arg, lkl_pool.nr_workers,
	       lkl_pool.active_cnt, lkl_pool.peak_active);

	return 0;

fail:
	evl_lkl_cleanup();
	return ret;
}
