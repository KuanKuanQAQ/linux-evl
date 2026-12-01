// SPDX-License-Identifier: GPL-2.0
/*
 * Boot-time pre-registered EVL OOB thread pool for LKL.
 *
 * All worker threads enter the EVL out-of-band stage during trusted boot
 * and remain in EVL indefinitely without returning to Linux in-band.
 * Each worker runs LKL tasks on its own 64KB stack in EVL_MEM_THREAD_STACKS
 * separated by unmapped 4KB guard pages.
 */

#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/bug.h>
#include <evl/assert.h>
#include <evl/clock.h>
#include <evl/lkl_pool.h>

static void evl_lkl_check_worker_canary(struct evl_lkl_worker *w)
{
	u64 val = READ_ONCE(*(u64 *)w->stack_base);

	if (unlikely(val != EVL_LKL_STACK_CANARY)) {
		printk(EVL_ERR "LKL worker %u stack canary corrupted (%#llx)\n",
		       w->idx, val);
		BUG();
	}
}

/*
 * Pool workers are LKL internal kernel threads and do not use LKL TLS in
 * this phase. Never re-enter LKL (e.g. del_host_task) after unwinding back
 * to the 16KB kthread stack.
 */
static void evl_lkl_assert_no_worker_tls(void)
{
	struct evl_thread *curr = evl_current();
	int k;

	for (k = 0; k < EVL_LKL_MAX_TLS_KEYS; k++) {
		if (unlikely(curr->lkl_tls[k] != NULL)) {
			EVL_WARN_ON_ONCE(CORE, 1);
			curr->lkl_tls[k] = NULL;
		}
	}
}

static void evl_lkl_worker_finish(struct evl_lkl_worker *w)
{
	struct evl_lkl_pool *pool = w->pool;
	unsigned long flags;
	bool has_joiners;

	raw_spin_lock_irqsave(&pool->lock, flags);
	/*
	 * Monotonic done_gen is never reset on slot reuse. Publish it with
	 * release semantics strictly AFTER unwinding off the 64KB LKL stack
	 * so any joiner observing done_gen >= target_gen has a happens-before
	 * guarantee before freeing thread_info / sched_sem.
	 */
	smp_store_release(&w->done_gen, w->gen);
	pool->active_cnt--;
	pool->total_exited++;

	has_joiners = (w->join_waiters > 0);
	if (has_joiners) {
		w->state = EVL_LKL_SLOT_JOINING;
	} else {
		w->state = EVL_LKL_SLOT_FREE;
		list_add_tail(&w->free_node, &pool->free_list);
	}
	raw_spin_unlock_irqrestore(&pool->lock, flags);

	if (has_joiners)
		evl_flush_wait(&w->join_wq, 0);
}

static void evl_lkl_worker_main(void *arg)
{
	struct evl_lkl_worker *w = arg;

	evl_current()->lkl_worker = w;

	for (;;) {
		void (*fn)(void *);
		void *fn_arg;

		if (evl_down(&w->work_sem)) {
			if (evl_kthread_should_stop())
				break;
			continue;
		}

		/*
		 * Sample fn/arg strictly AFTER evl_down() returns so an
		 * early thread_create() wakeup overlapping with slot return
		 * never reads stale or NULL pointers.
		 */
		fn = READ_ONCE(w->fn);
		fn_arg = READ_ONCE(w->arg);
		WRITE_ONCE(w->fn, NULL);
		WRITE_ONCE(w->arg, NULL);

		if (unlikely(!fn))
			continue;

		evl_lkl_call_on_stack(w->stack_top, &w->exit_jb, fn, fn_arg);

		evl_lkl_check_worker_canary(w);
		evl_lkl_assert_no_worker_tls();
		evl_lkl_worker_finish(w);
	}

	evl_current()->lkl_worker = NULL;
}

int evl_lkl_pool_init(struct evl_lkl_pool *pool,
		      struct evl_heap *host_heap,
		      struct evl_mem_region *stacks_region,
		      unsigned int nr_workers)
{
	unsigned int i;
	int ret;

	inband_context_only();

	if (!pool || !host_heap || !stacks_region || !nr_workers ||
	    stacks_region->nr_slots < nr_workers ||
	    stacks_region->slot_size != EVL_LKL_STACK_SIZE)
		return -EINVAL;

	if (evl_lkl_pool_is_sealed(pool))
		return -EPERM;

	memset(pool, 0, sizeof(*pool));
	raw_spin_lock_init(&pool->lock);
	INIT_LIST_HEAD(&pool->free_list);

	pool->workers = evl_zalloc_chunk(host_heap,
					 nr_workers * sizeof(struct evl_lkl_worker));
	if (!pool->workers)
		return -ENOMEM;

	pool->nr_workers = nr_workers;

	for (i = 0; i < nr_workers; i++) {
		struct evl_lkl_worker *w = &pool->workers[i];

		w->pool = pool;
		w->idx = i;
		INIT_LIST_HEAD(&w->free_node);
		w->stack_base = stacks_region->slot_vaddrs[i];
		w->stack_top = (u8 *)w->stack_base + EVL_LKL_STACK_SIZE;
		*(u64 *)w->stack_base = EVL_LKL_STACK_CANARY;

		evl_init_ksem(&w->work_sem, 0);
		evl_init_wait(&w->join_wq, &evl_mono_clock, EVL_WAIT_PRIO);
		w->state = EVL_LKL_SLOT_FREE;
		w->gen = 0;
		w->done_gen = 0;
		w->join_waiters = 0;

		ret = evl_run_kthread(&w->kthread, evl_lkl_worker_main, w,
				      EVL_LKL_WORKER_PRIO, 0,
				      "evl-lkl-%u", i);
		if (ret) {
			evl_destroy_wait(&w->join_wq);
			evl_destroy_ksem(&w->work_sem);
			goto fail;
		}
		w->kthread_started = true;
		list_add_tail(&w->free_node, &pool->free_list);
	}

	printk(EVL_INFO "LKL thread pool initialized (%u oob workers, prio=%d, %luKB guarded stacks)\n",
	       nr_workers, EVL_LKL_WORKER_PRIO, EVL_LKL_STACK_SIZE >> 10);

	return 0;

fail:
	evl_lkl_pool_cleanup(pool, host_heap);
	return ret;
}

void evl_lkl_pool_seal(struct evl_lkl_pool *pool)
{
	WRITE_ONCE(pool->sealed, true);
	smp_mb();
}

bool evl_lkl_pool_is_sealed(const struct evl_lkl_pool *pool)
{
	return pool && READ_ONCE(pool->sealed);
}

unsigned int evl_lkl_pool_active_count(struct evl_lkl_pool *pool)
{
	unsigned long flags;
	unsigned int active;

	if (!pool || !pool->workers)
		return 0;

	raw_spin_lock_irqsave(&pool->lock, flags);
	active = pool->active_cnt;
	raw_spin_unlock_irqrestore(&pool->lock, flags);

	return active;
}

void evl_lkl_pool_cleanup(struct evl_lkl_pool *pool,
			  struct evl_heap *host_heap)
{
	unsigned int i;

	inband_context_only();

	if (!pool || !pool->workers)
		return;

	for (i = 0; i < pool->nr_workers; i++) {
		struct evl_lkl_worker *w = &pool->workers[i];

		if (w->kthread_started) {
			evl_stop_kthread(&w->kthread);
			w->kthread_started = false;
			evl_destroy_wait(&w->join_wq);
			evl_destroy_ksem(&w->work_sem);
		}
	}

	evl_free_chunk(host_heap, pool->workers);
	pool->workers = NULL;
	pool->nr_workers = 0;
}

lkl_thread_t evl_lkl_pool_spawn(struct evl_lkl_pool *pool,
				void (*fn)(void *), void *arg)
{
	struct evl_lkl_worker *w;
	unsigned long flags;
	lkl_thread_t tid;

	if (unlikely(!fn || !pool || !pool->workers))
		return 0;

	/*
	 * Never sleep if the pool is empty: copy_thread() holds the LKL CPU
	 * lock, so blocking here would deadlock against exiting LKL threads.
	 * Returning 0 causes LKL to return -ENOMEM cleanly.
	 */
	raw_spin_lock_irqsave(&pool->lock, flags);
	if (list_empty(&pool->free_list)) {
		pool->exhausted_cnt++;
		raw_spin_unlock_irqrestore(&pool->lock, flags);
		return 0;
	}

	w = list_first_entry(&pool->free_list, struct evl_lkl_worker, free_node);
	list_del_init(&w->free_node);

	w->gen++;
	w->state = EVL_LKL_SLOT_RUNNING;
	WRITE_ONCE(w->fn, fn);
	WRITE_ONCE(w->arg, arg);

	pool->active_cnt++;
	if (pool->active_cnt > pool->peak_active)
		pool->peak_active = pool->active_cnt;
	pool->total_created++;

	tid = evl_lkl_make_tid(w->idx, w->gen);
	raw_spin_unlock_irqrestore(&pool->lock, flags);

	evl_up(&w->work_sem);

	return tid;
}

void evl_lkl_pool_exit(void)
{
	struct evl_thread *curr = evl_current();
	struct evl_lkl_worker *w;

	BUG_ON(!curr || !curr->lkl_worker);
	w = curr->lkl_worker;
	evl_lkl_longjmp(&w->exit_jb, 1);
}

int evl_lkl_pool_join(struct evl_lkl_pool *pool, lkl_thread_t tid)
{
	struct evl_lkl_worker *w;
	unsigned long flags;
	unsigned int idx;
	u64 target_gen;

	EVL_WARN_ON_ONCE(CORE, !running_oob());

	if (!pool || !pool->workers || !evl_lkl_tid_is_pool(tid))
		return -1;

	idx = evl_lkl_tid_idx(tid);
	target_gen = evl_lkl_tid_gen(tid);
	if (idx >= pool->nr_workers || target_gen == 0)
		return -1;

	w = &pool->workers[idx];

	raw_spin_lock_irqsave(&pool->lock, flags);
	if (w->done_gen >= target_gen) {
		pool->total_joined++;
		raw_spin_unlock_irqrestore(&pool->lock, flags);
		return 0;
	}

	if (w->state != EVL_LKL_SLOT_RUNNING || w->gen != target_gen) {
		raw_spin_unlock_irqrestore(&pool->lock, flags);
		return -1;
	}

	w->join_waiters++;
	raw_spin_unlock_irqrestore(&pool->lock, flags);

	while (smp_load_acquire(&w->done_gen) < target_gen)
		evl_wait_event(&w->join_wq,
			       smp_load_acquire(&w->done_gen) >= target_gen);

	raw_spin_lock_irqsave(&pool->lock, flags);
	pool->total_joined++;
	if (--w->join_waiters == 0 && w->state == EVL_LKL_SLOT_JOINING) {
		w->state = EVL_LKL_SLOT_FREE;
		list_add_tail(&w->free_node, &pool->free_list);
	}
	raw_spin_unlock_irqrestore(&pool->lock, flags);

	return 0;
}

lkl_thread_t evl_lkl_pool_self(void)
{
	struct evl_thread *curr = evl_current();
	struct evl_lkl_worker *w;

	if (unlikely(!curr))
		return 0;

	w = curr->lkl_worker;
	if (w)
		return evl_lkl_make_tid(w->idx, w->gen);

	/* Out-of-pool EVL thread (e.g. evl-lkl-boot, evl-lkl-timer): bit 0 == 0 */
	return (lkl_thread_t)curr;
}

int evl_lkl_pool_check_canaries(struct evl_lkl_pool *pool)
{
	unsigned int i;

	if (!pool || !pool->workers)
		return -EINVAL;

	for (i = 0; i < pool->nr_workers; i++) {
		u64 val = READ_ONCE(*(u64 *)pool->workers[i].stack_base);

		if (val != EVL_LKL_STACK_CANARY) {
			printk(EVL_ERR "LKL pool worker %u stack canary bad (%#llx)\n",
			       i, val);
			return -EFAULT;
		}
	}

	return 0;
}
