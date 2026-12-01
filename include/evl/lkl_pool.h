/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _EVL_LKL_POOL_H
#define _EVL_LKL_POOL_H

#include <linux/types.h>
#include <linux/list.h>
#include <evl/lock.h>
#include <evl/sem.h>
#include <evl/wait.h>
#include <evl/thread.h>
#include <evl/memory.h>
#include <evl/lkl.h>

#define EVL_LKL_STACK_SIZE	(64UL * 1024)
#define EVL_LKL_STACK_CANARY	0x45564c5f4c4b4c53ULL /* "EVL_LKLS" */
#define EVL_LKL_WORKER_PRIO	1

enum evl_lkl_slot_state {
	EVL_LKL_SLOT_FREE = 0,
	EVL_LKL_SLOT_RUNNING,
	EVL_LKL_SLOT_JOINING,
};

struct evl_lkl_pool;

struct evl_lkl_worker {
	struct evl_kthread kthread;
	struct evl_lkl_pool *pool;
	struct list_head free_node;
	unsigned int idx;

	void *stack_base;
	void *stack_top;

	struct evl_ksem work_sem;
	struct evl_wait_queue join_wq;
	struct lkl_jmp_buf exit_jb;

	void (*fn)(void *);
	void *arg;

	enum evl_lkl_slot_state state;
	u64 gen;
	u64 done_gen;
	unsigned int join_waiters;
	bool kthread_started;
};

struct evl_lkl_pool {
	hard_spinlock_t lock;
	struct list_head free_list;
	struct evl_lkl_worker *workers;
	unsigned int nr_workers;
	unsigned int active_cnt;
	unsigned int peak_active;
	u64 total_created;
	u64 total_exited;
	u64 total_joined;
	u64 exhausted_cnt;
	bool sealed;
};

static inline lkl_thread_t evl_lkl_make_tid(unsigned int idx, u64 gen)
{
	return ((u64)(idx & 0xFFFFU) << 48) |
	       ((gen & 0x7FFFFFFFFFFFULL) << 1) | 1ULL;
}

static inline bool evl_lkl_tid_is_pool(lkl_thread_t tid)
{
	return (tid & 1ULL) != 0;
}

static inline unsigned int evl_lkl_tid_idx(lkl_thread_t tid)
{
	return (unsigned int)((tid >> 48) & 0xFFFFU);
}

static inline u64 evl_lkl_tid_gen(lkl_thread_t tid)
{
	return (tid >> 1) & 0x7FFFFFFFFFFFULL;
}

int evl_lkl_pool_init(struct evl_lkl_pool *pool,
		      struct evl_heap *host_heap,
		      struct evl_mem_region *stacks_region,
		      unsigned int nr_workers);

void evl_lkl_pool_seal(struct evl_lkl_pool *pool);

bool evl_lkl_pool_is_sealed(const struct evl_lkl_pool *pool);

unsigned int evl_lkl_pool_active_count(struct evl_lkl_pool *pool);

void evl_lkl_pool_cleanup(struct evl_lkl_pool *pool,
			  struct evl_heap *host_heap);

lkl_thread_t evl_lkl_pool_spawn(struct evl_lkl_pool *pool,
				void (*fn)(void *), void *arg);

void evl_lkl_pool_exit(void);

int evl_lkl_pool_join(struct evl_lkl_pool *pool, lkl_thread_t tid);

lkl_thread_t evl_lkl_pool_self(void);

int evl_lkl_pool_check_canaries(struct evl_lkl_pool *pool);

#endif /* !_EVL_LKL_POOL_H */
