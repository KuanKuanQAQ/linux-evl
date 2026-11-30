/*
 * SPDX-License-Identifier: GPL-2.0
 *
 * Derived from Xenomai Cobalt, https://xenomai.org/
 * Copyright (C) 2006, 2016 Gilles Chanteperdrix <gilles.chanteperdrix@xenomai.org>
 * Copyright (C) 2001, 2018 Philippe Gerum  <rpm@xenomai.org>
 */

#include <linux/stdarg.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/wait.h>
#include <linux/slab.h>
#include <linux/signal.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/types.h>
#include <linux/sched/task.h>
#include <linux/jiffies.h>
#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/ptrace.h>
#include <linux/math64.h>
#include <linux/cn_proc.h>
#include <linux/compat.h>
#include <evl/assert.h>
#include <evl/thread.h>
#include <evl/memory.h>
#include <evl/monitor.h>
#include <evl/mutex.h>
#include <evl/poll.h>
#include <evl/flag.h>
#include <evl/factory.h>
#include <evl/observable.h>
#include <evl/control.h>
#include <evl/uaccess.h>
#include <evl/lock.h>
#include <evl/lkl.h>
#include <uapi/linux/sched/types.h>
#include <trace/events/evl.h>

/* Valid clone flags for a thread element. */
#define EVL_THREAD_CLONE_FLAGS	(EVL_CLONE_PUBLIC|EVL_CLONE_SHAREABLE|	\
				 EVL_CLONE_OBSERVABLE|EVL_CLONE_UNICAST)

int evl_nrthreads;

LIST_HEAD(evl_thread_list);

static DEFINE_HARD_SPINLOCK(thread_list_lock);

static DECLARE_WAIT_QUEUE_HEAD(join_all);

static const struct file_operations thread_fops;


static void timeout_handler(struct evl_timer *timer) /* oob stage stalled */
{
	struct evl_thread *thread = container_of(timer, struct evl_thread, rtimer);

	evl_wakeup_thread(thread, EVL_T_DELAY|EVL_T_PEND, EVL_T_TIMEO);
}

static void periodic_handler(struct evl_timer *timer) /* oob stage stalled */
{
	struct evl_thread *thread =
		container_of(timer, struct evl_thread, ptimer);

	evl_wakeup_thread(thread, EVL_T_WAIT, EVL_T_TIMEO);
}

static void enqueue_new_thread(struct evl_thread *thread)
{
	struct oob_mm_state *p = thread->oob_mm;
	unsigned long flags;

	raw_spin_lock_irqsave(&thread_list_lock, flags);
	list_add_tail(&thread->next, &evl_thread_list);
	evl_nrthreads++;
	raw_spin_unlock_irqrestore(&thread_list_lock, flags);

	if (p) {
		raw_spin_lock_irqsave(&p->lock, flags);
		list_add(&thread->mm_next, &p->threads);
		raw_spin_unlock_irqrestore(&p->lock, flags);
	}
}

static void dequeue_old_thread(struct evl_thread *thread)
{
	struct oob_mm_state *p = thread->oob_mm;
	unsigned long flags;

	raw_spin_lock_irqsave(&thread_list_lock, flags);
	if (!list_empty(&thread->next)) {
		list_del(&thread->next);
		evl_nrthreads--;
	}
	raw_spin_unlock_irqrestore(&thread_list_lock, flags);

	if (p) {
		raw_spin_lock_irqsave(&p->lock, flags);
		list_del(&thread->mm_next);
		raw_spin_unlock_irqrestore(&p->lock, flags);
	}
}

static inline void set_oob_threadinfo(struct evl_thread *thread)
{
	struct oob_thread_state *p;

	p = dovetail_current_state();
	p->thread = thread;
}

static inline void set_oob_mminfo(struct evl_thread *thread)
{
	thread->oob_mm = dovetail_mm_state();
}

static inline void add_u_cap(struct evl_thread *thread,
			struct cred *newcap,
			int cap)
{
	if (!capable(cap)) {
		cap_raise(newcap->cap_effective, cap);
		cap_raise(thread->raised_cap, cap);
	}
}

static inline void drop_u_cap(struct evl_thread *thread,
			struct cred *newcap,
			int cap)
{
	if (cap_raised(thread->raised_cap, cap)) {
		cap_lower(newcap->cap_effective, cap);
		cap_lower(thread->raised_cap, cap);
	}
}

static void pin_to_initial_cpu(struct evl_thread *thread)
{
	struct task_struct *p = current;
	unsigned long flags;
	struct evl_rq *rq;
	int cpu;

	/*
	 * @thread is the EVL extension of the current in-band
	 * task. If the current CPU is part of the affinity mask of
	 * this thread, pin the latter on this CPU. Otherwise pin it
	 * to the first CPU of that mask.
	 *
	 * z -> Z (doc 28): task_cpu() is read from the in-band task,
	 * it is input. It is only a hint for picking a CPU, and it is
	 * used as an index into trusted per-CPU data below, so bound
	 * it before testing it against the trusted affinity mask.
	 */
	cpu = task_cpu(p);
	if (cpu >= nr_cpu_ids || !cpumask_test_cpu(cpu, &thread->affinity))
		cpu = cpumask_first(&thread->affinity);

	set_cpus_allowed_ptr(p, cpumask_of(cpu));
	/*
	 * @thread is still unstarted EVL-wise, we are in the process
	 * of mapping the current in-band task to it. Therefore
	 * evl_migrate_thread() can be called for pinning it on an
	 * out-of-band CPU.
	 *
	 * NOTE: we do not need to check for EVL_T_WCHAN on return from
	 * evl_migrate_thread(), there is no way the emerging thread
	 * could be sleeping on a wait channel.
	 */
	rq = evl_cpu_rq(cpu);
	raw_spin_lock_irqsave(&thread->lock, flags);
	evl_migrate_thread(thread, rq);
	raw_spin_unlock_irqrestore(&thread->lock, flags);
}

static void deliver_inband_signals(const struct evl_notify_event *ev);

/* In-band, before dovetailing is enabled for @thread. */
static void set_inband_notify_target(struct evl_thread *thread)
{
	thread->inband_wakeup.cookie = thread->altsched.task;
	thread->inband_signals.cookie = thread->altsched.task;
}

int evl_init_thread(struct evl_thread *thread,
		const struct evl_init_thread_attr *iattr,
		struct evl_rq *rq,
		const char *fmt, ...)
{
	int state = iattr->flags & ~EVL_T_SUSP, ret, gravity;
	cpumask_var_t affinity;
	va_list args;

	inband_context_only();

	if (!(state & EVL_T_ROOT))
		state |= EVL_T_DORMANT | EVL_T_INBAND;

	if ((state & EVL_T_USER) && IS_ENABLED(CONFIG_EVL_DEBUG_WOLI))
		state |= EVL_T_WOLI;

	if (iattr->observable)
		state |= EVL_T_OBSERV;

	/*
	 * If no rq was given, pick an initial CPU for the new thread
	 * which is part of its affinity mask, and therefore also part
	 * of the supported CPUs. This CPU may change in
	 * pin_to_initial_cpu().
	 */
	if (!rq) {
		if (!alloc_cpumask_var(&affinity, GFP_KERNEL))
			return -ENOMEM;
		cpumask_and(affinity, iattr->affinity, &evl_cpu_affinity);
		if (!cpumask_empty(affinity))
			rq = evl_cpu_rq(cpumask_first(affinity));
		free_cpumask_var(affinity);
		if (!rq)
			return -EINVAL;
	}

	va_start(args, fmt);
	thread->name = kvasprintf(GFP_KERNEL, fmt, args);
	va_end(args);
	if (thread->name == NULL)
		return -ENOMEM;

	cpumask_and(&thread->affinity, iattr->affinity, &evl_cpu_affinity);
	thread->rq = rq;
	thread->state = state;
	thread->info = 0;
	thread->local_info = 0;
	thread->wprio = EVL_IDLE_PRIO;
	thread->cprio = EVL_IDLE_PRIO;
	thread->bprio = EVL_IDLE_PRIO;
	thread->rrperiod = EVL_INFINITE;
	thread->wchan = NULL;
	thread->wait_data = NULL;
	thread->lkl_worker = NULL;
	memset(thread->lkl_tls, 0, sizeof(thread->lkl_tls));
	thread->sstate = NULL;
	thread->observable = iattr->observable;
	atomic_set(&thread->held_mutex_count, 0);
	memset(&thread->poll_context, 0, sizeof(thread->poll_context));
	memset(&thread->stat, 0, sizeof(thread->stat));
	memset(&thread->altsched, 0, sizeof(thread->altsched));
	/* Cookies are set by set_inband_notify_target() when mapping. */
	evl_init_inband_notify(&thread->inband_wakeup, EVL_NOTIFY_WAKE_TASK,
			0, NULL);
	evl_init_inband_call(&thread->inband_signals, deliver_inband_signals,
			NULL, 0);

	INIT_LIST_HEAD(&thread->next);
	INIT_LIST_HEAD(&thread->boosters);
	INIT_LIST_HEAD(&thread->owned_mutexes);
	INIT_LIST_HEAD(&thread->ptrace_next);
	thread->ptrace_seq = 0;
	raw_spin_lock_init(&thread->lock);
	init_completion(&thread->exited);
	thread->oob_mm = NULL;

	gravity = state & EVL_T_USER ? EVL_TIMER_UGRAVITY : EVL_TIMER_KGRAVITY;
	evl_init_timer_on_rq(&thread->rtimer, &evl_mono_clock, timeout_handler,
			rq, gravity);
	evl_set_timer_name(&thread->rtimer, thread->name);
	evl_init_timer_on_rq(&thread->ptimer, &evl_mono_clock, periodic_handler,
			rq, gravity);
	evl_set_timer_name(&thread->ptimer, thread->name);

	thread->base_class = NULL; /* evl_set_thread_policy() sets it. */
	ret = evl_init_rq_thread(thread);
	if (ret)
		goto err_out;

	ret = evl_set_thread_policy(thread, iattr->sched_class,
				&iattr->sched_param);
	if (ret)
		goto err_out;

#ifdef CONFIG_LOCKDEP
	if (state & EVL_T_ROOT) {
		lockdep_set_class_and_name(&thread->lock, &rq->root_lock_key,
					thread->name);
	} else {
		lockdep_register_key(&thread->lock_key);
		lockdep_set_class_and_name(&thread->lock, &thread->lock_key,
					thread->name);
	}
	might_hard_lock(&thread->lock);
#endif

	trace_evl_init_thread(thread, iattr, ret);

	return 0;

err_out:
	evl_destroy_timer(&thread->rtimer);
	evl_destroy_timer(&thread->ptimer);
	trace_evl_init_thread(thread, iattr, ret);
	kfree(thread->name);

	return ret;
}
EXPORT_SYMBOL_GPL(evl_init_thread);

/* Undoes evl_init_thread(), and only that. */
static void uninit_thread(struct evl_thread *thread)
{
	unsigned long flags;
	struct evl_rq *rq;

	/*
	 * Threads are special elements in that they may exit
	 * independently from the existence of their respective
	 * backing cdev. Make sure to hide exiting threads from sysfs
	 * handlers before we dismantle things.
	 */
	evl_hide_element(&thread->element);

	evl_destroy_timer(&thread->rtimer);
	evl_destroy_timer(&thread->ptimer);

	rq = evl_get_thread_rq(thread, flags);
	evl_forget_thread(thread);
	evl_put_thread_rq(thread, rq, flags);

	if (!(thread->state & EVL_T_ROOT))
		lockdep_unregister_key(&thread->lock_key);

	kfree(thread->name);
}

static void do_cleanup_current(struct evl_thread *curr)
{
	struct cred *newcap;
	unsigned long flags;
	struct evl_rq *rq;

	/* Kick out all subscribers. */
	if (curr->observable)
		evl_flush_observable(curr->observable);

	/*
	 * Drop all mutexes first since this may alter the rq state
	 * for current.
	 */
	evl_drop_current_ownership();

	if (curr->state & EVL_T_USER) {
		evl_free_chunk(&evl_shared_heap, curr->sstate);
		curr->sstate = NULL;
		evl_drop_poll_table(curr);
		newcap = prepare_creds();
		if (newcap) {
			drop_u_cap(curr, newcap, CAP_SYS_NICE);
			drop_u_cap(curr, newcap, CAP_IPC_LOCK);
			drop_u_cap(curr, newcap, CAP_SYS_RAWIO);
			commit_creds(newcap);
		}
	}

	dequeue_old_thread(curr);

	evl_remove_ns(&evl_core_ns, &curr->element, thread);

	rq = evl_get_thread_rq(curr, flags);

	if (curr->state & EVL_T_READY) {
		EVL_WARN_ON(CORE, (curr->state & EVL_THREAD_BLOCK_MASK));
		evl_dequeue_thread(curr);
		curr->state &= ~EVL_T_READY;
	}

	curr->state |= EVL_T_ZOMBIE;

	evl_put_thread_rq(curr, rq, flags);
	uninit_thread(curr);
}

static void drop_owned_elements(struct evl_thread *curr)
{
	struct oob_mm_state *p = curr->oob_mm;
	struct evl_element *e, *n;

	if (!p)
		return;

	/*
	 * Drop the initial reference we hold on __EVL_CLONE_OWNED
	 * elements, this is the counterpart of the reference drop
	 * which happens in evl_release_element() for file-bound
	 * elements. If any fundle-based operation from another
	 * process is currently in-flight, the disposal will be
	 * postponed only after such operation ends when the last
	 * reference is dropped.
	 *
	 * NOTE: Live-locking an element during a string of
	 * fundle-based requests until the disposal handler can run
	 * eventually is acceptable, the current mechanism just makes
	 * sure that we won't keep stale and unused elements around
	 * indefinitely.
	 */
	list_for_each_entry_safe(e, n, &p->elements, owned) {
		list_del_init(&e->owned);
		evl_put_element(e); /* Matches evl_init_element(). */
	}
}

static void cleanup_current_thread(void)
{
	struct oob_thread_state *p = dovetail_current_state();
	struct evl_thread *curr = evl_current();

	/*
	 * We are called for exiting kernel and user threads over the
	 * in-band context.
	 */
	trace_evl_thread_unmap(curr);
	dovetail_stop_altsched();
	drop_owned_elements(curr);
	do_cleanup_current(curr);

	p->thread = NULL;	/* evl_current() <- NULL */
}

static void put_current_thread(void)
{
	struct evl_thread *curr = evl_current();

	cleanup_current_thread();
	evl_put_element(&curr->element);
}

static int map_kthread_self(struct evl_kthread *kthread)
{
	struct evl_thread *curr = &kthread->thread;

	pin_to_initial_cpu(curr);

	dovetail_init_altsched(&curr->altsched);
	set_inband_notify_target(curr);
	set_oob_threadinfo(curr);
	dovetail_start_altsched();
	evl_release_thread(curr, EVL_T_DORMANT);

	trace_evl_thread_map(curr);

	/*
	 * Upon -weird- error from evl_switch_oob() for an emerging
	 * kernel thread, we still finalize the registration but the
	 * caller should self-cancel eventually.
	 */
	kthread->status = evl_switch_oob();

	/*
	 * We are now running out-of-band, therefore
	 * __evl_run_kthread() can't start us before we enter the
	 * dormant state because the notification relay delivers the
	 * in-band completion on the current CPU. If we fail
	 * switching to the out-of-band stage, kthread->status tells
	 * __evl_run_kthread() not to start but cancel us instead.
	 */
	evl_init_inband_notify(&kthread->done_notify, EVL_NOTIFY_COMPLETE,
			0, &kthread->done);
	evl_inband_notify_post(&kthread->done_notify);

	enqueue_new_thread(curr);
	evl_hold_thread(curr, EVL_T_DORMANT);

	return kthread->status;
}

static int kthread_trampoline(void *arg)
{
	struct evl_kthread *kthread = arg;
	struct evl_thread *curr = &kthread->thread;
	struct sched_param param;
	int policy, prio, ret;

	/*
	 * It makes sense to schedule EVL kthreads either in the
	 * SCHED_FIFO or SCHED_NORMAL policy only. So anything that is
	 * not based on EVL's FIFO class is assumed to belong to the
	 * in-band SCHED_NORMAL class.
	 */
	if (curr->sched_class != &evl_sched_fifo) {
		policy = SCHED_NORMAL;
		prio = 0;
	} else {
		policy = SCHED_FIFO;
		prio = curr->cprio;
		/* Normalize priority linux-wise. */
		if (prio >= MAX_RT_PRIO)
			prio = MAX_RT_PRIO - 1;
	}

	param.sched_priority = prio;
	sched_setscheduler(current, policy, &param);

	ret = map_kthread_self(kthread);
	if (!ret) {
		evl_test_cancel();
		trace_evl_kthread_entry(curr);
		kthread->threadfn(kthread->arg);
	}

	/* Handles nitty-gritty details like in-band switch. */
	evl_cancel_thread(curr);

	return 0;
}

int __evl_run_kthread(struct evl_kthread *kthread, int clone_flags)
{
	struct evl_thread *thread = &kthread->thread;
	struct task_struct *p;
	int ret;

	ret = evl_init_element(&thread->element,
			&evl_thread_factory, clone_flags);
	if (ret)
		goto fail_element;

	ret = evl_create_core_device(&thread->element,
				&evl_thread_factory,
				thread->name);
	if (ret)
		goto fail_device;

	p = kthread_run(kthread_trampoline, kthread, "%s", thread->name);
	if (IS_ERR(p)) {
		ret = PTR_ERR(p);
		goto fail_spawn;
	}

	evl_add_ns(&evl_core_ns, &thread->element, thread);
	wait_for_completion(&kthread->done);
	evl_inband_notify_drain(&kthread->done_notify);
	if (kthread->status)
		return kthread->status;

	evl_release_thread(thread, EVL_T_DORMANT);
	evl_schedule();

	return 0;

fail_spawn:
	evl_remove_element_device(&thread->element);
fail_device:
	evl_destroy_element(&thread->element);
fail_element:
	uninit_thread(thread);

	return ret;
}
EXPORT_SYMBOL_GPL(__evl_run_kthread);

/* evl_current()->lock + evl_current()->rq->lock held, hard irqs off. */
void evl_sleep_on_locked(ktime_t timeout, enum evl_tmode timeout_mode,
		struct evl_clock *clock,
		struct evl_wait_channel *wchan)
{
	struct evl_thread *curr = evl_current();
	struct evl_rq *rq = curr->rq;
	u32 oldstate, oldinfo;

	/* Sleeping while preemption is disabled is a bug. */
	EVL_WARN_ON(CORE, evl_preempt_count() != 0);

	assert_thread_pinned(curr);

	trace_evl_sleep_on(timeout, timeout_mode, clock, wchan);

	oldstate = curr->state;
	oldinfo = curr->info;
	curr->info &= ~EVL_THREAD_INFO_MASK;

	/*
	 * If a request to switch in-band is pending (EVL_T_KICKED)
	 * for the caller, raise EVL_T_BREAK then return immediately,
	 * expecting evl_exit_to_user() to switch us in-band on the
	 * syscall return path.
	 */
	if (oldinfo & EVL_T_KICKED) {
		curr->info |= EVL_T_BREAK;
		goto dequeue;
	}

	/*
	 *  wchan + timeout: timed wait for a resource (EVL_T_PEND|EVL_T_DELAY)
	 *  wchan + !timeout: unbounded sleep on resource (EVL_T_PEND)
	 * !wchan + timeout: timed sleep (EVL_T_DELAY)
	 * !wchan + !timeout: periodic wait (EVL_T_WAIT)
	 */
	if (timeout_mode != EVL_REL || !timeout_infinite(timeout)) {
		evl_prepare_timed_wait(&curr->rtimer, clock,
				evl_thread_rq(curr));
		if (timeout_mode == EVL_REL)
			timeout = evl_abs_timeout(&curr->rtimer, timeout);
		else if (timeout <= evl_read_clock(clock)) {
			curr->info |= EVL_T_TIMEO;
			return;
		}
		evl_start_timer(&curr->rtimer, timeout, EVL_INFINITE);
		curr->state |= EVL_T_DELAY;
	} else if (!wchan) {
		evl_prepare_timed_wait(&curr->ptimer, clock,
				evl_thread_rq(curr));
		curr->state |= EVL_T_WAIT;
	}

	if (wchan) {
		curr->wchan = wchan;
		curr->state |= EVL_T_PEND;
	}

	evl_set_resched(rq);
dequeue:
	if (oldstate & EVL_T_READY) {
		evl_dequeue_thread(curr);
		curr->state &= ~EVL_T_READY;
	}
}

void evl_sleep_on(ktime_t timeout, enum evl_tmode timeout_mode,
		struct evl_clock *clock,
		struct evl_wait_channel *wchan)
{
	struct evl_thread *curr = evl_current();
	unsigned long flags;
	struct evl_rq *rq;

	oob_context_only();

	rq = evl_get_thread_rq(curr, flags);
	evl_sleep_on_locked(timeout, timeout_mode, clock, wchan);
	evl_put_thread_rq(curr, rq, flags);
}

/* thread->lock + thread->rq->lock held, irqs off */
static void evl_wakeup_thread_locked(struct evl_thread *thread,
				int mask, int info)
{
	struct evl_rq *rq = thread->rq;
	u32 oldstate;

	assert_thread_pinned(thread);

	if (EVL_WARN_ON(CORE, mask & ~(EVL_T_DELAY|EVL_T_PEND|EVL_T_WAIT)))
		return;

	trace_evl_wakeup_thread(thread, mask, info);

	oldstate = thread->state;
	if (likely(oldstate & mask)) {
		/* Clear EVL_T_DELAY along w/ EVL_T_PEND in state. */
		if (mask & EVL_T_PEND)
			mask |= EVL_T_DELAY;

		thread->state &= ~mask;

		if (mask & (EVL_T_DELAY|EVL_T_PEND))
			evl_stop_timer(&thread->rtimer);

		if (mask & EVL_T_PEND & oldstate)
			thread->wchan = NULL;

		/*
		 * The information bits are set only if we are
		 * actually lifting a blocking condition. See
		 * rationale in evl_unblock_thread().
		 */
		thread->info |= info;

		/*
		 * A kicked thread which is being unblocked is already
		 * linked to the runqueue.
		 */
		if (!(thread->state & (EVL_THREAD_BLOCK_MASK|EVL_T_READY))) {
			evl_enqueue_thread(thread);
			thread->state |= EVL_T_READY;
			evl_set_resched(rq);
			if (rq != this_evl_rq())
				evl_opt_counter_inc(&thread->stat.rwa);
		}
	}
}

void evl_wakeup_thread(struct evl_thread *thread, int mask, int info)
{
	unsigned long flags;
	struct evl_rq *rq;

	rq = evl_get_thread_rq(thread, flags);
	evl_wakeup_thread_locked(thread, mask, info);
	evl_put_thread_rq(thread, rq, flags);
}

void evl_hold_thread(struct evl_thread *thread, int mask)
{
	u32 oldstate, oldinfo;
	unsigned long flags;
	struct evl_rq *rq;

	if (EVL_WARN_ON(CORE, mask & ~EVL_THREAD_HOLD_MASK))
		return;

	trace_evl_hold_thread(thread, mask);

	rq = evl_get_thread_rq(thread, flags);

	oldstate = thread->state;
	oldinfo = thread->info;
	if (thread == rq->curr)
		thread->info &= ~EVL_THREAD_INFO_MASK;

	if ((oldstate & mask) == mask) /* Nothing to do. */
		goto out;

	thread->state |= mask;

	/*
	 * If we are adding a lazily enforced suspend condition and a
	 * request to switch in-band is pending for the target thread
	 * (EVL_T_KICKED), make sure to link it to the runqueue until
	 * that switch happens. Note: the rescheduling bit was already
	 * set for the target runqueue along with EVL_T_KICKED.
	 */
	if (oldinfo & EVL_T_KICKED) {
		if (mask & EVL_THREAD_LAZY_MASK &&
		    !(oldstate & EVL_T_READY)) {
			evl_enqueue_thread(thread);
			thread->state |= EVL_T_READY;
		}
		goto out;
	}

	if (oldstate & EVL_T_READY) {
		evl_dequeue_thread(thread);
		thread->state &= ~EVL_T_READY;
	}

	/*
	 * If the target thread is busy running out-of-band on its
	 * CPU, we only need to raise RQ_SCHED on the target runqueue,
	 * expecting the caller to reschedule. Otherwise, if it is
	 * running in-band in userland, request it to call back the
	 * core next time it transitions from kernel to user mode.
	 */
	if (likely(thread == rq->curr))
		evl_set_resched(rq);
	else if (((oldstate & (EVL_THREAD_BLOCK_MASK|EVL_T_USER)) ==
			(EVL_T_INBAND|EVL_T_USER)))
		dovetail_request_ucall(thread->altsched.task);
out:
	evl_put_thread_rq(thread, rq, flags);
}

/* thread->lock + thread->rq->lock held, irqs off */
static void evl_release_thread_locked(struct evl_thread *thread, int mask)
{
	struct evl_rq *rq = thread->rq;
	u32 oldstate;

	assert_thread_pinned(thread);

	if (EVL_WARN_ON(CORE,
		mask & ~(EVL_THREAD_HOLD_MASK|EVL_T_INBAND)))
		return;

	trace_evl_release_thread(thread, mask);

	oldstate = thread->state;
	if (oldstate & mask) {
		thread->state &= ~mask;

		if (thread->state & EVL_THREAD_BLOCK_MASK)
			return;

		/*
		 * A kicked thread which is being released may be
		 * linked to the runqueue. Fix it up before requeuing.
		 */
		if (thread->info & EVL_T_READY) {
			EVL_WARN_ON(CORE, !(thread->info & EVL_T_KICKED));
			evl_dequeue_thread(thread);
		}

		if (unlikely((oldstate & mask) & EVL_T_FREEZE)) {
			/* Requeue at head of priority group. */
			evl_requeue_thread(thread);
			goto ready;
		}
	} else if (oldstate & EVL_THREAD_BLOCK_MASK) {
		return;
	} else if (oldstate & EVL_T_READY) {
		/* Ends up in round-robin (group rotation). */
		evl_dequeue_thread(thread);
	}

	/* Enqueue at the tail of priority group. */
	evl_enqueue_thread(thread);
ready:
	thread->state |= EVL_T_READY;
	evl_set_resched(rq);
	if (rq != this_evl_rq())
		evl_opt_counter_inc(&thread->stat.rwa);
}

void evl_release_thread(struct evl_thread *thread, int mask)
{
	unsigned long flags;
	struct evl_rq *rq;

	rq = evl_get_thread_rq(thread, flags);
	evl_release_thread_locked(thread, mask);
	evl_put_thread_rq(thread, rq, flags);
}

void evl_set_kthread_priority(struct evl_kthread *kthread, int priority)
{
	union evl_sched_param param = { .fifo = { .prio = priority } };

	evl_set_thread_schedparam(&kthread->thread, &evl_sched_fifo, &param);
	evl_schedule();
}
EXPORT_SYMBOL_GPL(evl_set_kthread_priority);

void evl_unblock_kthread(struct evl_kthread *kthread,
			int reason)
{
	evl_unblock_thread(&kthread->thread, reason);
	evl_schedule();
}
EXPORT_SYMBOL_GPL(evl_unblock_kthread);

ktime_t evl_get_thread_timeout(struct evl_thread *thread)
{
	struct evl_timer *timer;
	ktime_t timeout, now;

	if (!(thread->state & EVL_T_DELAY))
		return 0LL;

	if (evl_timer_is_running(&thread->rtimer))
		timer = &thread->rtimer;
	else if (evl_timer_is_running(&thread->ptimer))
		timer = &thread->ptimer;
	else
		return 0;

	now = evl_ktime_monotonic();
	timeout = evl_get_timer_date(timer);
	if (timeout <= now)
		return ktime_set(0, 1);

	return ktime_sub(timeout, now);
}
EXPORT_SYMBOL_GPL(evl_get_thread_timeout);

ktime_t evl_get_thread_period(struct evl_thread *thread)
{
	ktime_t period = 0;
	/*
	 * The current thread period might be:
	 * - the value of the timer interval for periodic threads (ns/ticks)
	 * - or, the value of the alloted round-robin quantum (ticks)
	 * - or zero, meaning "no periodic activity".
	 */
	if (evl_timer_is_running(&thread->ptimer))
		period = thread->ptimer.interval;
	else if (thread->state & EVL_T_RRB)
		period = thread->rrperiod;

	return period;
}
EXPORT_SYMBOL_GPL(evl_get_thread_period);

ktime_t evl_delay(ktime_t timeout, enum evl_tmode timeout_mode,
		struct evl_clock *clock)
{
	struct evl_thread *curr = evl_current();
	ktime_t rem = 0;

	evl_sleep_on(timeout, timeout_mode, clock, NULL);
	evl_schedule();

	if (curr->info & EVL_T_BREAK)
		rem = __evl_get_stopped_timer_delta(&curr->rtimer);

	return rem;
}
EXPORT_SYMBOL_GPL(evl_delay);

int evl_sleep_until(ktime_t timeout)
{
	ktime_t rem;

	if (!EVL_ASSERT(CORE, !evl_cannot_block()))
		return -EPERM;

	rem = evl_delay(timeout, EVL_ABS, &evl_mono_clock);

	return rem ? -EINTR : 0;
}
EXPORT_SYMBOL_GPL(evl_sleep_until);

int evl_sleep(ktime_t delay)
{
	ktime_t end = ktime_add(evl_ktime_monotonic(), delay);
	return evl_sleep_until(end);
}
EXPORT_SYMBOL_GPL(evl_sleep);

int evl_set_period(struct evl_clock *clock,
		ktime_t idate, ktime_t period)
{
	struct evl_thread *curr = evl_current();
	unsigned long flags;

	if (curr == NULL)
		return -EPERM;

	if (clock == NULL || period == EVL_INFINITE) {
		evl_stop_timer(&curr->ptimer);
		return 0;
	}

	/*
	 * LART: detect periods which are shorter than the target
	 * clock gravity for kernel thread timers. This can't work,
	 * caller must have messed up arguments.
	 */
	if (period < evl_get_clock_gravity(clock, kernel))
		return -EINVAL;

	raw_spin_lock_irqsave(&curr->lock, flags);

	evl_prepare_timed_wait(&curr->ptimer, clock, evl_thread_rq(curr));

	if (timeout_infinite(idate))
		idate = evl_abs_timeout(&curr->ptimer, period);

	evl_start_timer(&curr->ptimer, idate, period);

	raw_spin_unlock_irqrestore(&curr->lock, flags);

	return 0;
}
EXPORT_SYMBOL_GPL(evl_set_period);

int evl_wait_period(unsigned long *overruns_r)
{
	struct evl_thread *curr;
	struct evl_clock *clock;
	unsigned long overruns;
	ktime_t now;
	int ret;

	curr = evl_current();
	if (unlikely(!evl_timer_is_running(&curr->ptimer)))
		return -EAGAIN;

	trace_evl_thread_wait_period(curr);

	clock = curr->ptimer.clock;
	now = evl_read_base_clock(clock);
	if (likely(now < evl_get_timer_next_date(&curr->ptimer))) {
		evl_sleep_on(EVL_INFINITE, EVL_REL, clock, NULL); /* EVL_T_WAIT */
		ret = evl_sleep_schedule();
		if (ret == -ERESTARTSYS || ret == -EINTR)
			return ret;
	}

	overruns = evl_get_timer_overruns(&curr->ptimer);
	if (overruns) {
		if (likely(overruns_r != NULL))
			*overruns_r = overruns;
		trace_evl_thread_missed_period(curr);
		return -ETIMEDOUT;
	}

	return 0;
}
EXPORT_SYMBOL_GPL(evl_wait_period);

void evl_cancel_thread(struct evl_thread *thread)
{
	unsigned long flags;
	struct evl_rq *rq;

	if (EVL_WARN_ON(CORE, thread->state & EVL_T_ROOT))
		return;

	rq = evl_get_thread_rq(thread, flags);

	if (thread->state & EVL_T_ZOMBIE) {
		evl_put_thread_rq(thread, rq, flags);
		return;
	}

	if (thread->info & EVL_T_CANCELD)
		goto check_self_cancel;

	trace_evl_thread_cancel(thread);

	thread->info |= EVL_T_CANCELD;

	/*
	 * If @thread is not started yet, fake a start request.
	 *
	 * Note: if EVL_T_DORMANT and !EVL_T_INBAND, then some
	 * not-yet-mapped emerging thread is self-cancelling due to an
	 * early error in the prep work.
	 */
	if ((thread->state & (EVL_T_DORMANT|EVL_T_INBAND)) ==
	    (EVL_T_DORMANT|EVL_T_INBAND)) {
		evl_release_thread_locked(thread, EVL_T_DORMANT);
		evl_put_thread_rq(thread, rq, flags);
		goto out;
	}

check_self_cancel:
	evl_put_thread_rq(thread, rq, flags);

	if (evl_current() == thread) {
		evl_test_cancel();
		/*
		 * May return if on behalf of some IRQ handler which
		 * interrupted @thread.
		 */
		return;
	}

	/*
	 * Force the non-current thread to exit:
	 *
	 * - unblock a user thread, switch it to weak scheduling,
	 * then send it SIGTERM.
	 *
	 * - just unblock a kernel thread, it is expected to reach a
	 * cancellation point soon after (i.e. evl_test_cancel()).
	 */
	if (thread->state & EVL_T_USER) {
		evl_demote_thread(thread);
		evl_signal_thread(thread, SIGTERM, 0);
	} else {
		evl_kick_thread(thread);
	}
out:
	evl_schedule();
}
EXPORT_SYMBOL_GPL(evl_cancel_thread);

int evl_detach_self(void)
{
	if (evl_current() == NULL)
		return -EPERM;

	put_current_thread();

	return 0;
}

int evl_join_thread(struct evl_thread *thread, bool uninterruptible)
{
	struct evl_thread *curr = evl_current();
	bool switched = false;
	unsigned long flags;
	struct evl_rq *rq;
	int ret = 0;

	if (EVL_WARN_ON(CORE, thread->state & EVL_T_ROOT))
		return -EINVAL;

	if (thread == curr)
		return -EDEADLK;

	rq = evl_get_thread_rq(thread, flags);

	/*
	 * We allow multiple callers to join @thread, this is purely a
	 * synchronization mechanism with no resource collection.
	 */
	if (thread->info & EVL_T_DORMANT) {
		evl_put_thread_rq(thread, rq, flags);
		return 0;
	}

	trace_evl_thread_join(thread);

	if (curr && !(curr->state & EVL_T_INBAND)) {
		evl_put_thread_rq(thread, rq, flags);
		evl_switch_inband(EVL_HMDIAG_NONE);
		switched = true;
	} else {
		evl_put_thread_rq(thread, rq, flags);
	}

	/*
	 * Wait until the joinee is fully dismantled in
	 * thread_factory_dispose(), which guarantees safe module
	 * removal afterwards if applicable. After this point, @thread
	 * is invalid.
	 */
	if (uninterruptible)
		wait_for_completion(&thread->exited);
	else {
		ret = wait_for_completion_interruptible(&thread->exited);
		if (ret < 0)
			return -EINTR; /* No restart. */
	}

	if (switched)
		ret = evl_switch_oob();

	return ret;
}
EXPORT_SYMBOL_GPL(evl_join_thread);

int evl_set_thread_schedparam(struct evl_thread *thread,
			struct evl_sched_class *sched_class,
			const union evl_sched_param *sched_param)
{
	unsigned long flags;
	struct evl_rq *rq;
	int ret;

	rq = evl_get_thread_rq(thread, flags);
	ret = evl_set_thread_schedparam_locked(thread, sched_class, sched_param);
	evl_put_thread_rq_check(thread, rq, flags);

	return ret;
}
EXPORT_SYMBOL_GPL(evl_set_thread_schedparam);

/*
 * Update the priority and/or scheduling policy of @thread. This
 * routine is NOT involved in PI/PP management for mutexes in any way,
 * a specific calls exists for this instead, see
 * evl_adjust_thread_boost().
 *
 * On entry: thread->lock + thread->rq->lock held, irqs off.
 */
int evl_set_thread_schedparam_locked(struct evl_thread *thread,
				struct evl_sched_class *sched_class,
				const union evl_sched_param *sched_param)
{
	int old_wprio, new_wprio, ret;

	assert_thread_pinned(thread);

	old_wprio = thread->wprio;

	ret = evl_set_thread_policy_locked(thread, sched_class, sched_param);
	if (ret)
		return ret;

	new_wprio = thread->wprio;

	/*
	 * Only if the (weighted) priority actually changed - so that
	 * we do not cause any spurious RR side effect - and the
	 * thread is sleeping on a wait channel, tell the caller to
	 * reorder the wait list at the first opportunity. We cannot
	 * do that here since this would trigger ABBA locking issues
	 * with wchan->lock and/or thread->lock.
	 *
	 * CAVEAT: This must be done prior to rescheduling or
	 * re-enabling irqs in order to prevent priority inversion.
	 */
	if (old_wprio != new_wprio && thread->wchan)
		thread->info |= EVL_T_WCHAN;

	thread->info |= EVL_T_SCHEDP;
	/* Tell the target thread to call back if in-band. */
	if ((thread->state & (EVL_T_INBAND|EVL_T_USER)) ==
		(EVL_T_INBAND|EVL_T_USER))
		dovetail_request_ucall(thread->altsched.task);

	return ret;
}

void __evl_test_cancel(struct evl_thread *curr)
{
	/*
	 * Just in case evl_test_cancel() is called from an IRQ
	 * handler, in which case we may not take the exit path.
	 *
	 * NOTE: curr->rq is stable from our POV and can't change
	 * under our feet.
	 */
	if (curr->rq->local_flags & RQ_IRQ)
		return;

	if (!(curr->state & EVL_T_INBAND))
		evl_switch_inband(EVL_HMDIAG_NONE);

	do_exit(0);
	/* ... won't return ... */
	EVL_WARN_ON(CORE, 1);
}
EXPORT_SYMBOL_GPL(__evl_test_cancel);

void __evl_propagate_schedparam_change(struct evl_thread *curr)
{
	int kpolicy = SCHED_FIFO, kprio, ret;
	struct task_struct *p = current;
	struct sched_param param;
	unsigned long flags;
	struct evl_rq *rq;

	/*
	 * Test-set race for EVL_T_SCHEDP is ok, the propagation is meant
	 * to be done asap but not guaranteed to be carried out
	 * immediately, and the request will remain pending until it
	 * is eventually handled. We just have to protect against a
	 * set-clear race.
	 */
	rq = evl_get_thread_rq(curr, flags);
	kprio = curr->bprio;
	curr->info &= ~EVL_T_SCHEDP;

	/*
	 * Map our policies/priorities to the regular kernel's
	 * (approximated).
	 */
	if ((curr->state & EVL_T_WEAK) && kprio == 0)
		kpolicy = SCHED_NORMAL;
	else if (kprio > EVL_FIFO_MAX_PRIO)
		kprio = EVL_FIFO_MAX_PRIO;

	evl_put_thread_rq(curr, rq, flags);

	if (p->policy != kpolicy || (kprio > 0 && p->rt_priority != kprio)) {
		param.sched_priority = kprio;
		ret = sched_setscheduler_nocheck(p, kpolicy, &param);
		EVL_WARN_ON(CORE, ret != 0);
	}
}

/**
 *	evl_unblock_thread - unblock a thread from all wait conditions
 *	@thread:	thread to unblock
 *
 *	Removes all wait condition flags (EVL_THREAD_WAIT_MASK) from
 *	the @thread state, merging the @reason flags into its
 *	information word. If no other reason to prevent @thread from
 *	running exists - such as a condition from the
 *	EVL_THREAD_HOLD_MASK set - the thread is moved to the runqueue
 *	of the CPU it is affine to, deemed ready to run.
 *
 * 	The caller must call evl_schedule() to complete the operation.
 */
void evl_unblock_thread(struct evl_thread *thread, int reason)
{
	trace_evl_unblock_thread(thread);

	/*
	 * We must not raise the EVL_T_BREAK bit if the target thread was
	 * already runnable at the time of this call, so that
	 * downstream code does not get confused by some "successful
	 * but interrupted syscall" condition. IOW, a break state
	 * raised here must always trigger an error code downstream,
	 * and a wait which went to completion should not be marked as
	 * interrupted.
	 *
	 * evl_wakeup_thread() guarantees this by updating the info
	 * bits only if any of the mask bits is set.
	 */
	evl_wakeup_thread(thread, EVL_THREAD_WAIT_MASK, reason|EVL_T_BREAK);
}
EXPORT_SYMBOL_GPL(evl_unblock_thread);

/**
 *	evl_kick_thread - mark a thread for temporary stage demotion
 *	@thread:	thread to demote to the in-band stage
 *
 *	Schedules a call to evl_switch_inband() for @thread at the
 *	first opportunity. This demotion is temporary, in that @thread
 *	may switch back to the out-of-band stage anytime after
 *	demotion. A typical use of this call is to allow for an
 *	in-band signal pending for @thread to be handled (see
 *	handle_sigwake_event()).
 *
 *	A kicked thread stays runnable until it crosses the stage
 * 	migration point. Until then, it cannot pend on any resource
 * 	(EVL_T_BREAK), but forcible suspend flags can accumulate and
 * 	linger into its state mask. Suspension will apply once the
 * 	thread migrates back to the out-of-band stage.
 */
void evl_kick_thread(struct evl_thread *thread)
{
	struct task_struct *p = thread->altsched.task;
	unsigned long flags;
	struct evl_rq *rq;

	rq = evl_get_thread_rq(thread, flags);

	if (thread->info & EVL_T_KICKED)
		goto out;

	if (thread->state & EVL_T_INBAND)
		goto out;

	/* See comment in evl_unblock_thread(). */
	evl_wakeup_thread_locked(thread, EVL_THREAD_WAIT_MASK, EVL_T_BREAK);

	/*
	 * Userland threads kicked out of the out-of-band stage need
	 * specific notifications.
	 *
	 * First, we send then a mayday notice to force the target
	 * thread running out-of-band to call us back, unless the kick
	 * is self-targeted, in which case that thread would migrate
	 * on its way back to userland when crossing
	 * evl_exit_to_user().
	 *
	 * Conversely, if a lazy blocking condition is pending, tell
	 * the thread to call us via RETUSER in order to apply it by
	 * bouncing back on the out-of-band stage, once the initial
	 * stage demotion took place.
	 */
	if (thread->state & EVL_T_USER) {
		if (rq->curr != thread)
			dovetail_send_mayday(p);

		if (thread->state & EVL_THREAD_LAZY_MASK)
			dovetail_request_ucall(p);
	}

	/*
	 * A thread which was ready on entry to this routine may be
	 * currently prevented from running by the scheduling policy
	 * it undergoes. For instance, a policy enforcing a runtime
	 * budget may keep a thread with no budget out of its
	 * runqueue. evl_force_thread() tells the policy handler to
	 * override the policy rules in order to keep the thread
	 * runnable.
	 *
	 * At any point in time, a kicked thread should be either
	 * running or linked to a runqueue if a forcible suspend
	 * condition from the lazy set is pending.
	 */
	if (thread->state & EVL_T_READY) {
		evl_force_thread(thread);
	} else if (thread->state & EVL_THREAD_LAZY_MASK) {
		evl_enqueue_thread(thread);
		thread->state |= EVL_T_READY;
	}

	thread->info |= EVL_T_KICKED;

	evl_set_resched(thread->rq);
out:
	evl_put_thread_rq(thread, rq, flags);
}
EXPORT_SYMBOL_GPL(evl_kick_thread);

/**
 *	evl_demote_thread - permanently force a thread to the in-band stage
 *	@thread:	thread to demote to the in-band stage
 *
 *	Full demotion causes the thread to downgrade to the SCHED_WEAK
 * 	class, kicking it out of the out-of-band stage in the same
 * 	move.
 *
 * 	The caller must call evl_schedule() to complete the operation.
 */
void evl_demote_thread(struct evl_thread *thread)
{
	struct evl_sched_class *sched_class;
	union evl_sched_param param;
	unsigned long flags;
	struct evl_rq *rq;

	rq = evl_get_thread_rq(thread, flags);

	/*
	 * First demote @thread to the weak class, which still has
	 * access to EVL resources, but won't compete for real-time
	 * scheduling anymore. This will prevent @thread from keeping
	 * the CPU busy in out-of-band context once kicked out from
	 * wait.
	 */
	param.weak.prio = 0;
	sched_class = &evl_sched_weak;
	evl_set_thread_schedparam_locked(thread, sched_class, &param);

	evl_put_thread_rq_check(thread, rq, flags);

	/*
	 * Then switch it to runnable state until it reaches the
	 * migration point. Since evl_demote_thread() is expected to
	 * remove any condition which may keep the target thread on
	 * the out-of-band stage, we release the latter from any
	 * lingering forcible suspend condition.
	 */
	evl_release_thread(thread, EVL_THREAD_LAZY_MASK);
	evl_kick_thread(thread);
}
EXPORT_SYMBOL_GPL(evl_demote_thread);

static void send_inband_signal(struct task_struct *p, int signo, int sigval)
{
	struct kernel_siginfo si;

	if (signo == SIGDEBUG) {
		memset(&si, '\0', sizeof(si));
		si.si_signo = signo;
		si.si_code = SI_QUEUE;
		si.si_int = sigval | sigdebug_marker;
		send_sig_info(signo, &si, p);
	} else {
		send_sig(signo, p, 1);
	}
}

/*
 * Called by the in-band handler of the notification relay: send every
 * signal posted since the last delivery. The cookie is the in-band
 * task, the trusted thread is never dereferenced here.
 */
static void deliver_inband_signals(const struct evl_notify_event *ev)
{
	unsigned long pending = ev->bits;
	int signo;

	if (ev->cookie == NULL)	/* not mapped yet */
		return;

	for_each_set_bit(signo, &pending, BITS_PER_LONG)
		send_inband_signal(ev->cookie, signo,
				signo == SIGDEBUG ? ev->value : 0);
}

/*
 * Z -> z: record only (doc 24). Pending signals accumulate in a
 * fixed record of the thread instead of one trusted allocation per
 * signal, so an in-band side which never delivers cannot exhaust the
 * trusted heap. Signals posted before a delivery coalesce, like
 * standard signals do; the last SIGDEBUG reason wins.
 */
void evl_signal_thread(struct evl_thread *thread, int sig, int arg)
{
	if (EVL_WARN_ON(CORE, !(thread->state & EVL_T_USER)))
		return;

	if (EVL_WARN_ON(CORE, sig <= 0 || sig >= BITS_PER_LONG))
		return;

	trace_evl_inband_signal(thread, sig, arg);

	if (sig == SIGDEBUG)
		evl_inband_notify_set_value(&thread->inband_signals, arg);

	evl_inband_notify_post_bits(&thread->inband_signals, BIT(sig));
}
EXPORT_SYMBOL_GPL(evl_signal_thread);

void evl_notify_thread(struct evl_thread *thread,
		int tag, union evl_value details)
{
	if (thread->state & EVL_T_HMSIG)
		evl_signal_thread(thread, SIGDEBUG, tag);

	if (thread->state & EVL_T_HMOBS) {
		if (!evl_send_observable(thread->observable, tag, details))
			printk_ratelimited(EVL_WARNING
				"%s[%d] could not receive HM event #%d",
				evl_element_name(&thread->element),
					evl_get_inband_pid(thread),
					tag);
	}
}
EXPORT_SYMBOL_GPL(evl_notify_thread);

/*
 * evl_count_threads - count the live EVL threads matching @mask
 * (EVL_T_USER for user threads), the root threads excluded.
 */
int evl_count_threads(int mask)
{
	struct evl_thread *t;
	unsigned long flags;
	int count = 0;

	raw_spin_lock_irqsave(&thread_list_lock, flags);

	for_each_evl_thread(t) {
		if ((t->state & EVL_T_ROOT) || (t->state & mask) != mask)
			continue;
		count++;
	}

	raw_spin_unlock_irqrestore(&thread_list_lock, flags);

	return count;
}

int evl_killall(int mask)
{
	int nrkilled = 0, nrthreads, count;
	struct evl_thread *t, *n;
	LIST_HEAD(kill_list);
	unsigned long flags;
	long ret;

	inband_context_only();

	if (evl_current())
		return -EPERM;

	raw_spin_lock_irqsave(&thread_list_lock, flags);

	nrthreads = evl_nrthreads;

	for_each_evl_thread(t) {
		if ((t->state & EVL_T_ROOT) || (t->state & mask) != mask)
			continue;

		evl_get_element(&t->element);
		list_add(&t->kill_next, &kill_list);
	}

	raw_spin_unlock_irqrestore(&thread_list_lock, flags);

	/*
	 * doc 28: thread_list_lock is also taken from the oob stage
	 * (map_kthread_self() -> enqueue_new_thread()), so in-band
	 * code such as printk() does not run under it. We hold a
	 * reference on each thread in kill_list.
	 */
	list_for_each_entry_safe(t, n, &kill_list, kill_next) {
		if (EVL_DEBUG(CORE))
			printk(EVL_INFO "terminating %s[%d]\n",
				t->name, evl_get_inband_pid(t));
		list_del(&t->kill_next);
		nrkilled++;
		evl_cancel_thread(t);
		evl_put_element(&t->element);
	}

	count = nrthreads - nrkilled;
	if (EVL_DEBUG(CORE))
		printk(EVL_INFO "waiting for %d %s threads to exit\n",
			nrkilled, mask & EVL_T_USER ? "user" : "kernel");

	ret = wait_event_interruptible(join_all,
				evl_nrthreads == count);

	if (EVL_DEBUG(CORE))
		printk(EVL_INFO "joined %d %s threads\n",
			count + nrkilled - evl_nrthreads,
			mask & EVL_T_USER ? "user" : "kernel");

	return ret < 0 ? -EINTR : 0; /* Don't restart on signal. */
}
EXPORT_SYMBOL_GPL(evl_killall);

/* thread->lock held (temporarily dropped), irqs off. */
struct evl_wait_channel *evl_get_thread_wchan(struct evl_thread *thread)
{
	struct evl_wait_channel *wchan = NULL;

	assert_hard_lock(&thread->lock);

	/*
	 * Chicken-and-egg: the safe locking order imposed on us by PI
	 * management is,
	 *
	 * lock(wchan->lock)
	 *      lock(thread->lock)
	 *
	 * But to safely retrieve the wait channel a thread pends on,
	 * we need to hold thread->lock.
	 *
	 * Escape this ABBA issue between these locks by resorting to
	 * a trylock pattern until it eventually succeeds.
	 */
	for (;;) {
		wchan = thread->wchan;
		if (!wchan || raw_spin_trylock(&wchan->lock))
			break;

		/*
		 * We need to drop thread->lock temporarily in order
		 * to allow progress for a concurrent thread
		 * attempting the opposite locking sequence. Hold a
		 * reference to prevent @thread from going stale in
		 * the meantime.
		 */
		evl_get_element(&thread->element);
		raw_spin_unlock(&thread->lock);
		cpu_relax();
		raw_spin_lock(&thread->lock);
		evl_put_element(&thread->element);
	}

	return wchan;
}

notrace pid_t evl_get_inband_pid(struct evl_thread *thread)
{
	if (thread->state & (EVL_T_ROOT|EVL_T_DORMANT|EVL_T_ZOMBIE))
		return 0;

	if (thread->altsched.task == NULL)
		return -1;	/* weird */

	return task_pid_nr(thread->altsched.task);
}

void arch_inband_task_init(struct task_struct *tsk)
{
	struct oob_thread_state *p = dovetail_task_state(tsk);

	evl_init_thread_state(p);
}

static void freeze_siblings(struct evl_thread *curr)
{
	struct oob_mm_state *p = curr->oob_mm;
	struct evl_thread *sibling;
	unsigned long flags;
	u32 seq;

	/*
	 * The current thread which just hit a breakpoint freezes all
	 * of its siblings in the same process so that they can't move
	 * (too) far away from the location they were executing when
	 * the breakpoint was taken. Siblings resume out-of-band
	 * execution only after all of them have received a PTCONT
	 * event from the ptrace(2) machinery in order to preserve the
	 * EVL priority scheme.
	 */

	raw_spin_lock_irqsave(&p->lock, flags);

	seq = ++p->ptrace_seq ?: 1;
	curr->ptrace_seq = seq;

	for_each_evl_sibling_thread(sibling, p) {
		if (sibling != curr && list_empty(&sibling->ptrace_next)) {
			sibling->ptrace_seq = seq;
			evl_hold_thread(sibling, EVL_T_FREEZE);
		}
	}

	raw_spin_unlock_irqrestore(&p->lock, flags);

	evl_schedule();
}

static void thaw_siblings(struct evl_thread *curr)
{
	struct oob_mm_state *p = curr->oob_mm;
	struct evl_thread *sibling;
	unsigned long flags;

	raw_spin_lock_irqsave(&p->lock, flags);

	for_each_evl_sibling_thread(sibling, p) {
		if (sibling != curr)
			evl_release_thread(sibling, EVL_T_FREEZE);
	}

	raw_spin_unlock_irqrestore(&p->lock, flags);

	evl_schedule();
}

static inline void note_trap(struct evl_thread *curr,
		unsigned int trapnr, struct pt_regs *regs,
		const char *msg)
{
	if (user_mode(regs))
		printk(EVL_WARNING
			"%s %s [pid=%d, excpt=%d, user_pc=%#lx]\n",
			curr->name, msg,
			evl_get_inband_pid(curr),
			trapnr,
			instruction_pointer(regs));
	else
		printk(EVL_WARNING
			"%s %s [pid=%d, excpt=%d, %pS]\n",
			curr->name, msg,
			evl_get_inband_pid(curr),
			trapnr,
			(void *)instruction_pointer(regs));
}

/* hard irqs off. */
void handle_oob_trap_entry(unsigned int trapnr, struct pt_regs *regs)
{
	int diag = EVL_HMDIAG_EXDEMOTE;
	struct evl_thread *curr;

	trace_evl_thread_fault(trapnr, regs);

	/*
	 *  We may not demote the current task if running in NMI
	 *  context. Just bail out if so.
	 */
	if (in_nmi())
		return;

	/*
	 * We might be running oob over a non-dovetailed task context
	 * (e.g. taking a trap on top of evl_schedule() ->
	 * run_oob_call()). In this case, there is nothing we
	 * can/should do, just bail out.
	 */
	curr = evl_current();
	if (curr == NULL)
		return;

	if (curr->local_info & EVL_T_INFAULT) {
		note_trap(curr, trapnr, regs, "recursive fault");
		return;
	}

	oob_context_only();

	curr->local_info |= EVL_T_INFAULT;

	if (current->ptrace & PT_PTRACED && evl_is_breakpoint(trapnr)) {
		freeze_siblings(curr);
		diag = EVL_HMDIAG_TRAP;
	} else {
		if (EVL_DEBUG(CORE) || curr->state & EVL_T_WOSS)
			note_trap(curr, trapnr, regs, "switching in-band");
	}

	/*
	 * We received an exception on the oob stage, switch to
	 * in-band before handling it.
	 */
	if (user_mode(regs))
		evl_switch_inband_details(diag, evl_intval(instruction_pointer(regs)));
	else
		evl_switch_inband(diag);
}

/* hard irqs off */
void handle_oob_trap_exit(unsigned int trapnr, struct pt_regs *regs)
{
	struct evl_thread *curr = evl_current();
	int ret;

	if (in_nmi())
		return;

	hard_local_irq_enable();

	if (curr == NULL)
		return;

	curr->local_info &= ~EVL_T_INFAULT;

	/*
	 * Switch back to the oob stage only after recovering from a
	 * trap in kernel space, which ensures a consistent execution
	 * state, e.g. if the current task is holding an EVL mutex or
	 * stax. If the trap occurred in user space, we can leave it
	 * to the common lazy stage switching strategy since the
	 * syscall barrier is there to reinstate the proper stage if
	 * need be.
	 */
	if (!user_mode(regs)) {
		bool is_bp = current->ptrace & PT_PTRACED &&
			evl_is_breakpoint(trapnr);
		ret = evl_switch_oob();
		if ((EVL_DEBUG(CORE) || (curr->state & EVL_T_WOSS)) && !is_bp)
			note_trap(curr, trapnr, regs,
				ret ? "failed to resume out-of-band" :
				"resuming out-of-band");
	}

	hard_local_irq_disable();
}

void handle_oob_mayday(struct pt_regs *regs)
{
	struct evl_thread *curr = evl_current();

	if (EVL_WARN_ON(CORE, !(curr->state & EVL_T_USER)))
		return;

	/*
	 * It might happen that a thread gets a mayday trap right
	 * after it switched to in-band mode while returning from a
	 * syscall. Filter this case out.
	 */
	if (!(curr->state & EVL_T_INBAND))
		evl_switch_inband(EVL_HMDIAG_NONE);
}

static void handle_migration_event(struct dovetail_migration_data *d)
{
#ifdef CONFIG_SMP
	struct task_struct *p = d->task;
	struct evl_thread *thread;

	thread = evl_thread_from_task(p);
	if (thread == NULL)
		return;

	/*
	 * Detect an EVL thread sleeping in out-of-band context - or
	 * which would be held at the next transition to the
	 * out-of-band stage - which is required to migrate to another
	 * CPU by the in-band kernel.
	 *
	 * We may NOT fix up thread->sched immediately using the
	 * migration call, because the latter always has to take place
	 * on behalf of the target thread itself while running
	 * in-band. Therefore, the latter needs to switch to in-band
	 * context first, so that check_cpu_affinity() may do the
	 * fixup at the next transition to the out-of-band stage. We
	 * expedite such transition for user threads by requesting
	 * them to call back asap via the RETUSER event.
	 */
	if (thread->state & (EVL_THREAD_BLOCK_MASK & ~EVL_T_INBAND)) {
		if (thread->state & EVL_T_USER)
			dovetail_request_ucall(thread->altsched.task);
		evl_kick_thread(thread);
		evl_schedule();
	}
#endif
}

static void handle_sigwake_event(struct task_struct *p)
{
	struct evl_thread *thread;

	thread = evl_thread_from_task(p);
	if (thread == NULL)
		return;

	/*
	 * A thread running on the out-of-band stage may not be picked
	 * by the in-band scheduler as it bears the _TLF_OFFSTAGE
	 * flag. We need to force that thread to switch to in-band
	 * context, which will clear that flag.
	 *
	 * Our ptrace handling logic expects the EVL_T_FREEZE
	 * condition to be lifted as a result of receiving
	 * SIGSTOP/SIGTRAP, so we do this manually here.
	 */
	evl_release_thread(thread, EVL_T_FREEZE);
	evl_kick_thread(thread);
	evl_schedule();
}

static void handle_ptstop_event(void)
{
	struct evl_thread *curr = evl_current();
	struct oob_mm_state *p = curr->oob_mm;
	unsigned long flags;
	struct evl_rq *rq;

	/*
	 * We may receive multiple PTSTOP->PTCONT sequences before
	 * entering RETUSER, in which case we just ignore the
	 * subsequent ones.
	 */
	if (curr->state & EVL_T_PTRACE)
		return;

	/*
	 * Next, add the thread to the ptrace queue.
	 */
	raw_spin_lock_irqsave(&p->lock, flags);
	list_add(&curr->ptrace_next, &p->ptrace_queue);
	raw_spin_unlock_irqrestore(&p->lock, flags);

	/*
	 * Mark the current thread as entering a stopped state
	 * controlled by the in-band kernel for ptracing. The only
	 * reason to maintain this flag into the shared state instead
	 * of the local info bits is to make it visible from evl-ps,
	 * this is definitely a thread-local flag though.
	 */
	rq = evl_get_thread_rq(curr, flags);
	curr->state |= EVL_T_PTRACE;
	evl_put_thread_rq(curr, rq, flags);
}

static void handle_ptcont_event(void)
{
	/*
	 * Request to receive INBAND_TASK_RETUSER on the return path
	 * to user mode so that we can switch back to out-of-band mode
	 * for synchronizing on our (ptrace) wait channel.
	 */
	dovetail_request_ucall(current);
}

static bool ptrace_release(struct oob_mm_state *p, u32 seq)
{
	unsigned long flags;
	bool release;

	raw_spin_lock_irqsave(&p->lock, flags);
	/* NOTE: seq == 0 is never matched, always causes a release. */
	release = list_empty(&p->ptrace_queue) || seq != p->ptrace_seq;
	raw_spin_unlock_irqrestore(&p->lock, flags);

	return release;
}

static void handle_retuser_event(void) /* in-band */
{
	struct evl_thread *curr = evl_current();
	struct oob_mm_state *p = curr->oob_mm;
	unsigned long flags;
	struct evl_rq *rq;
	bool release;
	u32 seq;
	int ret;

	/*
	 * This handler runs when we are requested to switch back to
	 * the out-of-band stage. If evl_switch_oob() fails (with
	 * -ERESTARTSYS), the in-band exit loop to user is going to
	 * have to handle the pending signal asap, in which case there
	 * is no point for us in switching out-of-band anyway.
	 */
	if (likely(!(curr->state & EVL_T_PTRACE))) {
		ret = evl_switch_oob();
		if (ret) {
			/*
			 * If we were denied the out-of-band switch
			 * due to a pending signal, ask for another
			 * call once the signal is handled.
			 */
			if (ret == -ERESTARTSYS)
				dovetail_request_ucall(current);
			return;
		}
		goto out;
	}

	/* Handle ptracing funkiness. */

	rq = evl_get_thread_rq(curr, flags);
	curr->state &= ~EVL_T_PTRACE;
	evl_put_thread_rq(curr, rq, flags);
	ret = evl_switch_oob();
	raw_spin_lock_irqsave(&p->lock, flags);
	list_del_init(&curr->ptrace_next);
	release = list_empty(&p->ptrace_queue);
	seq = curr->ptrace_seq;
	raw_spin_unlock_irqrestore(&p->lock, flags);

	/*
	 * Since we stopped executing due to ptracing, any ongoing
	 * periodic timeline is now lost: disable overrun detection
	 * for the next round.
	 */
	curr->local_info |= EVL_T_IGNOVR;

	if (release) {
		thaw_siblings(curr);
		evl_flush_wait(&p->ptrace_wait, 0);
		evl_schedule();
	} else {
		/*
		 * We can't wait in case we failed switching
		 * out-of-band with -ERESTARTSYS (signal is pending,
		 * typically SIGSTOP/SIGTRAP), and we should not run
		 * the epilogue either.
		 */
		if (ret)
			return;
		do
			ret = evl_wait_event(&p->ptrace_wait, ptrace_release(p, seq));
		while (ret && ret != -ERESTARTSYS);
	}
out:
	evl_exit_to_user();
}

static void handle_cleanup_event(struct mm_struct *mm)
{
	struct evl_thread *curr = evl_current();

	/*
	 * This event is fired whenever a user task is dropping its
	 * mm.
	 *
	 * Detect an EVL thread running exec(), i.e. still attached to
	 * the current in-band task but not bearing PF_EXITING, which
	 * indicates that it did not call do_exit(). In this case, we
	 * emulate a task exit, since the EVL binding shall not
	 * survive the exec() syscall.  We may get there after
	 * cleanup_current_thread() already ran, so check @curr for
	 * NULL.
	 *
	 * Alwausrelease the oob state for the dropped mm if any,
	 * EVL_MM_ACTIVE_BIT tells us if we have one.
	 */
	if (curr && !(current->flags & PF_EXITING))
		put_current_thread();

	evl_flush_oob_mm(&mm->oob_state);
}

void handle_inband_event(enum inband_event_type event, void *data)
{
	switch (event) {
	case INBAND_TASK_SIGNAL:
		handle_sigwake_event(data);
		break;
	case INBAND_TASK_EXIT:
		evl_drop_subscriptions(evl_get_subscriber());
		if (evl_current())
			put_current_thread();
		break;
	case INBAND_TASK_MIGRATION:
		handle_migration_event(data);
		break;
	case INBAND_TASK_RETUSER:
		handle_retuser_event();
		break;
	case INBAND_TASK_PTSTOP:
		handle_ptstop_event();
		break;
	case INBAND_TASK_PTCONT:
		handle_ptcont_event();
		break;
	case INBAND_PROCESS_CLEANUP:
		handle_cleanup_event(data);
		break;
	default:
		break;		/* Ignore other events. */
	}
}

/* thread->lock + thread->rq->lock held, irqs off */
static int set_time_slice(struct evl_thread *thread, ktime_t quantum)
{
	struct evl_rq *rq = thread->rq;

	assert_thread_pinned(thread);

	thread->rrperiod = quantum;

	if (!timeout_infinite(quantum)) {
		if (quantum <= evl_get_clock_gravity(&evl_mono_clock, user))
			return -EINVAL;

		if (thread->base_class->sched_yield == NULL)
			return -EINVAL;

		thread->state |= EVL_T_RRB;
		if (rq->curr == thread)
			evl_start_timer(&rq->rrbtimer,
					evl_abs_timeout(&rq->rrbtimer, quantum),
					EVL_INFINITE);
	} else {
		thread->state &= ~EVL_T_RRB;
		if (rq->curr == thread)
			evl_stop_timer(&rq->rrbtimer);
	}

	return 0;
}

static int set_sched_attrs(struct evl_thread *thread,
			const struct evl_sched_attrs *attrs)
{
	struct evl_sched_class *sched_class;
	union evl_sched_param param;
	unsigned long flags;
	struct evl_rq *rq;
	ktime_t tslice;
	int ret;

	trace_evl_thread_setsched(thread, attrs);

	rq = evl_get_thread_rq(thread, flags);

	tslice = thread->rrperiod;
	sched_class = evl_find_sched_class(&param, attrs, &tslice);
	if (IS_ERR(sched_class)) {
		evl_put_thread_rq(thread, rq, flags);
		return PTR_ERR(sched_class);
	}

	ret = set_time_slice(thread, tslice);
	if (ret) {
		evl_put_thread_rq(thread, rq, flags);
		return ret;
	}

	ret = evl_set_thread_schedparam_locked(thread, sched_class, &param);

	evl_put_thread_rq_check(thread, rq, flags);

	return ret;
}

static void __get_sched_attrs(struct evl_sched_class *sched_class,
			struct evl_thread *thread,
			struct evl_sched_attrs *attrs)
{
	union evl_sched_param param;

	assert_thread_pinned(thread);

	attrs->sched_policy = sched_class->policy;

	sched_class->sched_getparam(thread, &param);

	if (sched_class == &evl_sched_fifo) {
		if (thread->state & EVL_T_RRB) {
			attrs->sched_rr_quantum =
				ktime_to_u_timespec(thread->rrperiod);
			attrs->sched_policy = SCHED_RR;
		}
		goto out;
	}

#ifdef CONFIG_EVL_SCHED_QUOTA
	if (sched_class == &evl_sched_quota) {
		attrs->sched_quota_group = param.quota.tgid;
		goto out;
	}
#endif

#ifdef CONFIG_EVL_SCHED_TP
	if (sched_class == &evl_sched_tp) {
		attrs->sched_tp_partition = param.tp.ptid;
		goto out;
	}
#endif

out:
	trace_evl_thread_getsched(thread, attrs);
}

static void get_sched_attrs(struct evl_thread *thread,
			struct evl_sched_attrs *attrs)
{
	unsigned long flags;
	struct evl_rq *rq;

	rq = evl_get_thread_rq(thread, flags);
	/* Get the base scheduling attributes. */
	attrs->sched_priority = thread->bprio;
	__get_sched_attrs(thread->base_class, thread, attrs);
	evl_put_thread_rq(thread, rq, flags);
}

void evl_get_thread_state(struct evl_thread *thread,
			struct evl_thread_state *statebuf)
{
	unsigned long flags;
	struct evl_rq *rq;

	rq = evl_get_thread_rq(thread, flags);
	/* Get the effective scheduling attributes. */
	statebuf->eattrs.sched_priority = thread->cprio;
	__get_sched_attrs(thread->sched_class, thread, &statebuf->eattrs);
	statebuf->cpu = evl_rq_cpu(thread->rq);
	statebuf->state = evl_rq_cpu(thread->rq);
	statebuf->isw = evl_opt_counter_read(&thread->stat.isw);
	statebuf->csw = evl_opt_counter_read(&thread->stat.csw);
	statebuf->sc = evl_opt_counter_read(&thread->stat.sc);
	statebuf->rwa = evl_opt_counter_read(&thread->stat.rwa);
	statebuf->xtime = ktime_to_ns(evl_get_account_total(
					&thread->stat.account));
	evl_put_thread_rq(thread, rq, flags);
}
EXPORT_SYMBOL_GPL(evl_get_thread_state);

static int update_mode(struct evl_thread *thread, __u32 mask,
		__u32 *oldmask, bool set)
{
	unsigned long flags;
	struct evl_rq *rq;

	trace_evl_thread_update_mode(thread, mask, set);

	if (mask & ~EVL_THREAD_MODE_MASK)
		return -EINVAL;

	if (set) {
		/* EVL_T_HMOBS requires observability of @thread. */
		if (mask & EVL_T_HMOBS && thread->observable == NULL)
			return -EINVAL;
		/* Default to EVL_T_HMSIG if not specified. */
		if (!(mask & (EVL_T_HMSIG|EVL_T_HMOBS)))
			mask |= EVL_T_HMSIG;
	}

	rq = evl_get_thread_rq(thread, flags);

	*oldmask = thread->state & EVL_THREAD_MODE_MASK;

	if (likely(mask)) {
		if (set) {
			thread->state |= mask;
		} else {
			thread->state &= ~mask;
			if (!(thread->state & (EVL_T_WOSS|EVL_T_WOLI|EVL_T_WOSX|EVL_T_WOSO)))
				thread->state &= ~(EVL_T_HMSIG|EVL_T_HMOBS);
			else if (!(thread->state & (EVL_T_HMSIG|EVL_T_HMOBS)))
				thread->state &= ~(EVL_T_WOSS|EVL_T_WOLI|EVL_T_WOSX|EVL_T_WOSO);
		}
	}

	evl_put_thread_rq(thread, rq, flags);

	return 0;
}

static long thread_common_ioctl(struct evl_thread *thread,
				unsigned int cmd, unsigned long arg)
{
	struct evl_thread_state statebuf;
	struct evl_sched_attrs attrs;
	__u32 mask, oldmask;
	long ret = 0;

	switch (cmd) {
	case EVL_THRIOC_SET_SCHEDPARAM:
		ret = raw_copy_from_user(&attrs,
				(struct evl_sched_attrs *)arg, sizeof(attrs));
		if (ret)
			return -EFAULT;
		ret = set_sched_attrs(thread, &attrs);
		break;
	case EVL_THRIOC_GET_SCHEDPARAM:
		get_sched_attrs(thread, &attrs);
		ret = raw_copy_to_user((struct evl_sched_attrs *)arg,
				&attrs, sizeof(attrs));
		if (ret)
			return -EFAULT;
		break;
	case EVL_THRIOC_GET_STATE:
		evl_get_thread_state(thread, &statebuf);
		ret = raw_copy_to_user((struct evl_thread_state *)arg,
				&statebuf, sizeof(statebuf));
		if (ret)
			return -EFAULT;
		break;
	case EVL_THRIOC_SET_MODE:
	case EVL_THRIOC_CLEAR_MODE:
		ret = raw_get_user(mask, (__u32 *)arg);
		if (ret)
			return -EFAULT;
		ret = update_mode(thread, mask, &oldmask,
				cmd == EVL_THRIOC_SET_MODE);
		if (ret)
			return ret;
		ret = raw_put_user(oldmask, (__u32 *)arg);
		if (ret)
			return -EFAULT;
		break;
	case EVL_THRIOC_UNBLOCK:
		evl_unblock_thread(thread, 0);
		break;
	case EVL_THRIOC_DEMOTE:
		evl_demote_thread(thread);
		break;
	case EVL_THRIOC_SUSPEND:
		evl_hold_thread(thread, EVL_T_SUSP);
		break;
	case EVL_THRIOC_RESUME:
		evl_release_thread(thread, EVL_T_SUSP);
		break;
	default:
		ret = -ENOTTY;
	}

	evl_schedule();

	return ret;
}

static long __thread_oob_ioctl(struct evl_thread *thread, unsigned int cmd,
			unsigned long arg)
{
	struct evl_thread *curr = evl_current();
	long ret = -EPERM;
	__u32 eventfun;

	if (thread->state & EVL_T_ZOMBIE)
		return -ESTALE;

	switch (cmd) {
	case EVL_THRIOC_SWITCH_OOB:
		if (thread == curr)
			ret = 0;	/* Already there. */
		break;
	case EVL_THRIOC_SWITCH_INBAND:
		if (thread == curr) {
			evl_switch_inband(EVL_HMDIAG_NONE);
			ret = 0;
		}
		break;
	case EVL_THRIOC_SIGNAL:
		ret = raw_get_user(eventfun, (__u32 *)arg);
		if (ret)
			return -EFAULT;
		ret = evl_signal_monitor_targeted(thread, eventfun);
		break;
	case EVL_THRIOC_YIELD:
		evl_release_thread(curr, 0);
		evl_schedule();
		ret = 0;
		break;
	default:
		ret = thread_common_ioctl(thread, cmd, arg);
	}

	return ret;
}

static long thread_oob_ioctl(struct file *filp, unsigned int cmd,
			unsigned long arg)
{
	struct evl_thread *thread = element_of(filp, struct evl_thread);

	return __thread_oob_ioctl(thread, cmd, arg);
}

static long __thread_ioctl(struct evl_thread *thread, unsigned int cmd,
			unsigned long arg)
{
	long ret = -EPERM;

	if (thread->state & EVL_T_ZOMBIE)
		return -ESTALE;

	switch (cmd) {
	case EVL_THRIOC_SWITCH_INBAND:
 		if (thread == evl_current())
			ret = 0;
		break;
	case EVL_THRIOC_DETACH_SELF:
		ret = evl_detach_self();
		break;
	case EVL_THRIOC_JOIN:
		ret = evl_join_thread(thread, false);
		break;
	case EVL_OBSIOC_SUBSCRIBE:
	case EVL_OBSIOC_UNSUBSCRIBE:
		if (thread->observable)
			ret = evl_ioctl_observable(thread->observable,
						cmd, arg);
		break;
	case EVL_THRIOC_SET_SCHEDPARAM:
	case EVL_THRIOC_SET_MODE:
	case EVL_THRIOC_CLEAR_MODE:
	case EVL_THRIOC_UNBLOCK:
	case EVL_THRIOC_DEMOTE:
	case EVL_THRIOC_SUSPEND:
	case EVL_THRIOC_RESUME:
		/*
		 * doc 30: only EVL threads may control EVL threads. The
		 * oob_ioctl() path needs no check, only EVL threads get
		 * there.
		 */
		if (!evl_may_control())
			break;
		fallthrough;
	default:
		ret = thread_common_ioctl(thread, cmd, arg);
	}

	return ret;
}

static long thread_ioctl(struct file *filp, unsigned int cmd,
			unsigned long arg)
{
	struct evl_thread *thread = element_of(filp, struct evl_thread);

	return __thread_ioctl(thread, cmd, arg);
}

static ssize_t thread_oob_read(struct file *filp,
			char __user *u_buf, size_t count)
{
	struct evl_thread *thread = element_of(filp, struct evl_thread);

	if (thread->observable == NULL)
		return -EPERM;

	return evl_read_observable(thread->observable, u_buf, count,
				!(filp->f_flags & O_NONBLOCK));
}

static ssize_t thread_oob_write(struct file *filp,
			const char __user *u_buf, size_t count)
{
	struct evl_thread *thread = element_of(filp, struct evl_thread);

	if (thread->observable == NULL)
		return -EPERM;

	return evl_write_observable(thread->observable, u_buf, count);
}

static __poll_t thread_oob_poll(struct file *filp,
				struct oob_poll_wait *wait)
{
	struct evl_thread *thread = element_of(filp, struct evl_thread);

	if (thread->observable == NULL)
		return POLLERR;

	return evl_oob_poll_observable(thread->observable, wait);
}

static ssize_t thread_write(struct file *filp, const char __user *u_buf,
			size_t count, loff_t *ppos)
{
	struct evl_thread *thread = element_of(filp, struct evl_thread);

	if (thread->observable == NULL)
		return -EPERM;

	return evl_write_observable(thread->observable, u_buf, count);
}

static ssize_t thread_read(struct file *filp, char __user *u_buf,
			size_t count, loff_t *ppos)
{
	struct evl_thread *thread = element_of(filp, struct evl_thread);

	if (thread->observable == NULL)
		return -EPERM;

	return evl_read_observable(thread->observable, u_buf, count,
				!(filp->f_flags & O_NONBLOCK));
}

static __poll_t thread_poll(struct file *filp, poll_table *pt)
{
	struct evl_thread *thread = element_of(filp, struct evl_thread);

	if (thread->observable == NULL)
		return POLLERR;

	return evl_poll_observable(thread->observable, filp, pt);
}

bool evl_is_thread_file(struct file *filp)
{
	return filp->f_op == &thread_fops;
}

static const struct file_operations thread_fops = {
	.open		= evl_open_element,
	.release	= evl_release_element,
	.unlocked_ioctl	= thread_ioctl,
	.oob_ioctl	= thread_oob_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl   = compat_ptr_ioctl,
	.compat_oob_ioctl  = compat_ptr_oob_ioctl,
#endif
	/* For observability. */
	.oob_read	= thread_oob_read,
	.oob_write	= thread_oob_write,
	.oob_poll	= thread_oob_poll,
	.read		= thread_read,
	.write		= thread_write,
	.poll		= thread_poll,
};

long evl_functl_thread(struct evl_thread *thread,
		unsigned int cmd, unsigned long arg)
{
	if (running_inband())
		return __thread_ioctl(thread, cmd,
				(unsigned long)compat_ptr(arg));

	return __thread_oob_ioctl(thread, cmd,
				(unsigned long)compat_ptr(arg));
}

static int map_uthread_self(struct evl_thread *thread)
{
	struct mm_struct *mm = current->mm;
	struct __evl_thread_sstate *sstate;
	struct cred *newcap;

	/* mlockall(MCL_FUTURE) required. */
	if (!(mm->def_flags & VM_LOCKED))
		return -EINVAL;

	sstate = evl_zalloc_chunk(&evl_shared_heap, sizeof(*sstate));
	if (sstate == NULL)
		return -ENOMEM;

	/*
	 * Raise capababilities of user threads when attached to the
	 * core. Filtering access to /dev/evl/control can be used to
	 * restrict attachment.
	 */
	thread->raised_cap = CAP_EMPTY_SET;
	newcap = prepare_creds();
	if (newcap == NULL)
		return -ENOMEM;

	add_u_cap(thread, newcap, CAP_SYS_NICE);
	add_u_cap(thread, newcap, CAP_IPC_LOCK);
	add_u_cap(thread, newcap, CAP_SYS_RAWIO);
	commit_creds(newcap);

	/*
	 * CAUTION: From that point, we assume the mapping won't fail,
	 * therefore there is no added capability to drop in
	 * discard_unmapped_uthread().
	 */
	thread->sstate = sstate;
	pin_to_initial_cpu(thread);
	trace_evl_thread_map(thread);

	dovetail_init_altsched(&thread->altsched);
	set_inband_notify_target(thread);
	set_oob_threadinfo(thread);
	set_oob_mminfo(thread);

	/*
	 * CAUTION: we enable dovetailing only when *thread is
	 * consistent, so that we won't trigger false positive in
	 * debug code from handle_schedule_event() and friends.
	 */
	dovetail_start_altsched();

	/*
	 * A user-space thread is already started EVL-wise since we
	 * have an underlying in-band context for it, so we can
	 * enqueue it now.
	 */
	enqueue_new_thread(thread);
	evl_release_thread(thread, EVL_T_DORMANT);
	evl_sync_sstate(thread);

	return 0;
}

/*
 * Deconstruct a thread we just failed to map over a userland task.
 * Since the former must be dormant, it can't be part of any runqueue.
 * The caller is in charge of freeing @thread.
 */
static void discard_unmapped_uthread(struct evl_thread *thread)
{
	struct __evl_thread_sstate *sstate = thread->sstate;

	evl_destroy_timer(&thread->rtimer);
	evl_destroy_timer(&thread->ptimer);
	dequeue_old_thread(thread);

	if (sstate)
		evl_free_chunk(&evl_shared_heap, sstate);
}

static struct evl_element *
thread_factory_build(struct evl_factory *fac, const char __user *u_name,
		void __user *u_attrs, int clone_flags, u32 *sstate_offp)
{
	struct evl_observable *observable = NULL;
	struct task_struct *tsk = current;
	struct evl_init_thread_attr iattr;
	unsigned char comm[sizeof(tsk->comm)];
	struct __evl_thread_sstate *sstate;
	struct evl_thread *curr;
	int ret;

	if (evl_current())
		return ERR_PTR(-EBUSY);

	if (clone_flags & ~EVL_THREAD_CLONE_FLAGS)
		return ERR_PTR(-EINVAL);

	/* @current must open the control device first. */
	if (!test_bit(EVL_MM_ACTIVE_BIT, &dovetail_mm_state()->flags))
		return ERR_PTR(-EPERM);

	curr = kzalloc(sizeof(*curr), GFP_KERNEL);
	if (curr == NULL)
		return ERR_PTR(-ENOMEM);

	ret = evl_init_user_element(&curr->element, &evl_thread_factory,
				u_name, clone_flags);
	if (ret)
		goto fail_element;

	iattr.flags = EVL_T_USER;

	if (clone_flags & EVL_CLONE_OBSERVABLE) {
		/*
		 * Accessing the observable is done via the thread
		 * element (if public), so clear the public flag for
		 * the observable itself. However, we still want the
		 * observable and the owning thread to belong to the
		 * same namespace, so make sure to raise
		 * EVL_CLONE_SHAREABLE if EVL_CLONE_PUBLIC was set.
		 */
		int obs_flags = clone_flags & ~EVL_CLONE_PUBLIC;
		if (obs_flags != clone_flags)
			obs_flags |= EVL_CLONE_SHAREABLE;
		observable = evl_alloc_observable(u_name, obs_flags);
		if (IS_ERR(observable)) {
			ret = PTR_ERR(observable);
			goto fail_observable;
		}
		/*
		 * Element name was already set from user input by
		 * evl_alloc_observable(). evl_create_core_device() is
		 * told to skip name assignment (NULL name).
		 */
		ret = evl_create_core_device(
			&observable->element,
			&evl_observable_factory, NULL);
		if (ret)
			goto fail_observable_dev;
		observable = observable;
	} else if (clone_flags & EVL_CLONE_UNICAST) {
		ret = -EINVAL;
		goto fail_observable;
	}

	iattr.affinity = cpu_possible_mask;
	iattr.observable = observable;
	iattr.sched_class = &evl_sched_weak;
	iattr.sched_param.weak.prio = 0;
	ret = evl_init_thread(curr, &iattr, NULL, "%s",
			evl_element_name(&curr->element));
	if (ret)
		goto fail_thread;

	ret = map_uthread_self(curr);
	if (ret)
		goto fail_map;

	sstate = curr->sstate;
	*sstate_offp = evl_shared_offset(sstate);
	sstate->shdr.fundle = evl_add_ns(&evl_core_ns, &curr->element, thread);

	/*
	 * Unlike most elements, a thread may exist in absence of any
	 * file reference, so we get a reference on the emerging
	 * thread here to block automatic disposal on last file
	 * release. put_current_thread() drops this reference when the
	 * thread exits, or voluntarily detaches by sending the
	 * EVL_THRIOC_DETACH_SELF control request.
	 */
	evl_get_element(&curr->element);

	lkl_evl_strncpy(comm, evl_element_name(&curr->element), sizeof(comm));
	comm[sizeof(comm) - 1] = '\0';
	set_task_comm(tsk, comm);
	proc_comm_connector(tsk);

	return &curr->element;

fail_map:
	discard_unmapped_uthread(curr);
fail_thread:
	if (observable)
fail_observable_dev:
		evl_put_element(&observable->element); /* ->dispose() */
fail_observable:
	evl_destroy_element(&curr->element);
fail_element:
	kfree(curr);

	return ERR_PTR(ret);
}

static void thread_factory_dispose(struct evl_element *e)
{
	struct evl_thread *thread;
	int state;

	thread = container_of(e, struct evl_thread, element);
	state = thread->state;

	/*
	 * Two ways to get into the disposal handler: either
	 * open_factory_node() failed creating a device for @thread
	 * which is current, or after the last file reference to
	 * @thread was dropped after exit. EVL_T_ZOMBIE cleared denotes
	 * the first case, otherwise @thread has existed, is now dead
	 * and no more reachable, so we can wakeup joiners if any.
	 */
	if (likely(state & EVL_T_ZOMBIE)) {
		if (thread->observable)
			evl_put_element(&thread->observable->element);
		evl_destroy_element(&thread->element);
		complete_all(&thread->exited);	 /* evl_join_thread() */
		if (waitqueue_active(&join_all)) /* evl_killall() */
			wake_up(&join_all);
	} else {
		if (EVL_WARN_ON(CORE, evl_current() != thread))
			return;
		if (thread->observable)
			evl_put_element(&thread->observable->element);
		cleanup_current_thread();
		evl_destroy_element(&thread->element);
	}

	/* No reference left, no further post. */
	evl_inband_notify_drain(&thread->inband_wakeup);
	evl_inband_notify_drain(&thread->inband_signals);

	if (state & EVL_T_USER)
		kfree_rcu(thread, element.rcu);
}

/*
 * --------------------------------------------------------------
 * sysfs: z -> Z gates (doc 28 §4.1)
 *
 * The *_show() handlers run in-band on behalf of any reader of
 * /sys/devices/virtual/thread/<name>/, they are untrusted (z)
 * code. They may read values the trusted side publishes, but they
 * may not hold trusted locks, run trusted callbacks, or have
 * trusted code write into their buffers. Each gate below takes the
 * trusted lock, collects the values into trusted local storage,
 * drops the lock, and only then copies the values out. The
 * handlers format them.
 */

#define EVL_THREAD_SNAP_NAMELEN		256

struct evl_thread_sched_snap {
	int cpu, bprio, cprio;
	char class_name[16];
	char class_info[64];	/* empty if the class has nothing to show */
};

static void evl_thread_gate_sched(struct evl_thread *thread,
				struct evl_thread_sched_snap *out)
{
	struct evl_thread_sched_snap s;
	struct evl_sched_class *sched_class;
	unsigned long flags;
	ssize_t n;

	s.class_info[0] = '\0';

	raw_spin_lock_irqsave(&thread->lock, flags);

	sched_class = thread->sched_class;
	s.bprio = thread->bprio;
	s.cprio = thread->cprio;
	s.cpu = evl_rq_cpu(thread->rq);
	lkl_evl_strncpy(s.class_name, sched_class->sched_name(thread),
			sizeof(s.class_name));
	/* The class writes into trusted storage, not into the reader's. */
	if (sched_class->sched_show) {
		n = sched_class->sched_show(thread, s.class_info,
					sizeof(s.class_info));
		if (n <= 0)
			s.class_info[0] = '\0';
	}

	raw_spin_unlock_irqrestore(&thread->lock, flags);

	s.class_name[sizeof(s.class_name) - 1] = '\0';
	*out = s;
}

static void evl_thread_gate_wchan(struct evl_thread *thread,
				char *out, size_t len)
{
	char name[EVL_THREAD_SNAP_NAMELEN];
	struct evl_wait_channel *wchan;
	unsigned long flags;

	raw_spin_lock_irqsave(&thread->lock, flags);
	wchan = thread->wchan;
	lkl_evl_strncpy(name, wchan ? wchan->name : "-", sizeof(name));
	raw_spin_unlock_irqrestore(&thread->lock, flags);

	name[sizeof(name) - 1] = '\0';
	lkl_evl_strncpy(out, name, len);
	out[len - 1] = '\0';
}

#ifdef CONFIG_EVL_RUNSTATS

struct evl_thread_stats_snap {
	u64 isw, csw, sc, rwa;
	ktime_t total, exectime, account;
};

/*
 * thread->stat.lastperiod only serves this gate: it remembers where
 * the previous reading stopped, so that the next one reports the
 * CPU usage since then. It is z-facing state kept in trusted memory,
 * written by trusted code only, and no trusted decision depends on
 * it.
 */
static void evl_thread_gate_stats(struct evl_thread *thread,
				struct evl_thread_stats_snap *out)
{
	struct evl_thread_stats_snap s;
	ktime_t period;
	unsigned long flags;
	struct evl_rq *rq;

	raw_spin_lock_irqsave(&thread->lock, flags);

	rq = evl_thread_rq(thread);

	period = rq->last_account_switch - thread->stat.lastperiod.start;
	if (period == 0 && thread == rq->curr) {
		s.exectime = ktime_set(0, 1);
		s.account = ktime_set(0, 1);
	} else {
		s.exectime = thread->stat.account.total -
			thread->stat.lastperiod.total;
		s.account = period;
	}

	s.total = thread->stat.account.total;
	thread->stat.lastperiod.total = s.total;
	thread->stat.lastperiod.start = rq->last_account_switch;

	s.isw = evl_opt_counter_read(&thread->stat.isw);
	s.csw = evl_opt_counter_read(&thread->stat.csw);
	s.sc = evl_opt_counter_read(&thread->stat.sc);
	s.rwa = evl_opt_counter_read(&thread->stat.rwa);

	raw_spin_unlock_irqrestore(&thread->lock, flags);

	*out = s;
}

#endif	/* CONFIG_EVL_RUNSTATS */

/* -------------------------------------------- sysfs: z side */

static ssize_t state_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	struct evl_thread *thread;
	ssize_t ret;

	thread = evl_get_element_by_dev(dev, struct evl_thread);
	if (thread == NULL)
		return -EIO;

	/* A value the trusted side publishes, read as is. */
	ret = snprintf(buf, PAGE_SIZE, "%#x\n", READ_ONCE(thread->state));

	evl_put_element(&thread->element);

	return ret;
}
static DEVICE_ATTR_RO(state);

static ssize_t sched_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	struct evl_thread_sched_snap s;
	struct evl_thread *thread;
	ssize_t ret;

	thread = evl_get_element_by_dev(dev, struct evl_thread);
	if (thread == NULL)
		return -EIO;

	evl_thread_gate_sched(thread, &s);
	evl_put_element(&thread->element);

	ret = snprintf(buf, PAGE_SIZE, "%d %d %d %s ",
		s.cpu, s.bprio, s.cprio, s.class_name);

	if (s.class_info[0])
		ret += snprintf(buf + ret, PAGE_SIZE - ret, "%s", s.class_info);
	else
		buf[ret - 1] = '\n'; /* overwrites trailing whitespace */

	return ret;
}
static DEVICE_ATTR_RO(sched);

#ifdef CONFIG_EVL_RUNSTATS

static ssize_t stats_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	struct evl_thread_stats_snap s;
	ktime_t exectime, account;
	struct evl_thread *thread;
	int usage;

	thread = evl_get_element_by_dev(dev, struct evl_thread);
	if (thread == NULL)
		return -EIO;

	evl_thread_gate_stats(thread, &s);
	evl_put_element(&thread->element);

	exectime = s.exectime;
	account = s.account;

	if (account) {
		while (account > 0xffffffffUL) {
			exectime >>= 16;
			account >>= 16;
		}

		exectime = ns_to_ktime(ktime_to_ns(exectime) * 1000LL +
				ktime_to_ns(account) / 2);
		usage = ktime_divns(exectime, ktime_to_ns(account));
	} else {
		usage = 0;
	}

	return snprintf(buf, PAGE_SIZE, "%Lu %Lu %Lu %Lu %Lu %d\n",
		s.isw, s.csw, s.sc, s.rwa, s.total, usage);
}

#else

static ssize_t stats_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	return snprintf(buf, PAGE_SIZE, "0 0 0 0 0 0\n");
}

#endif	/* !CONFIG_EVL_RUNSTATS */

static DEVICE_ATTR_RO(stats);

static ssize_t timeout_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	struct evl_thread *thread;
	ktime_t timeout;

	thread = evl_get_element_by_dev(dev, struct evl_thread);
	if (thread == NULL)
		return -EIO;

	timeout = evl_get_thread_timeout(thread); /* returns a value */
	evl_put_element(&thread->element);

	return snprintf(buf, PAGE_SIZE, "%Lu\n", ktime_to_ns(timeout));
}
static DEVICE_ATTR_RO(timeout);

static ssize_t pid_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	struct evl_thread *thread;
	pid_t pid;

	thread = evl_get_element_by_dev(dev, struct evl_thread);
	if (thread == NULL)
		return -EIO;

	pid = evl_get_inband_pid(thread);
	evl_put_element(&thread->element);

	return snprintf(buf, PAGE_SIZE, "%d\n", pid);
}
static DEVICE_ATTR_RO(pid);

static ssize_t observable_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	struct evl_thread *thread;
	bool observable;

	thread = evl_get_element_by_dev(dev, struct evl_thread);
	if (thread == NULL)
		return -EIO;

	observable = evl_element_is_observable(&thread->element);
	evl_put_element(&thread->element);

	return snprintf(buf, PAGE_SIZE, "%d\n", observable);
}
static DEVICE_ATTR_RO(observable);

static ssize_t wchan_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	char name[EVL_THREAD_SNAP_NAMELEN];
	struct evl_thread *thread;

	/*
	 * Reading the wait channel is a sensitive operation:
	 * safety-wise, and performance-wise since this locks the
	 * thread scheduling state and disables interrupts in the
	 * process. Reserve this to authorized users.
	 */
	if (!evl_may_access_factory(&evl_thread_factory))
		return -EPERM;

	thread = evl_get_element_by_dev(dev, struct evl_thread);
	if (thread == NULL)
		return -EIO;

	evl_thread_gate_wchan(thread, name, sizeof(name));
	evl_put_element(&thread->element);

	return snprintf(buf, PAGE_SIZE, "%s\n", name);
}
static DEVICE_ATTR_RO(wchan);

static struct attribute *thread_attrs[] = {
	&dev_attr_state.attr,
	&dev_attr_sched.attr,
	&dev_attr_timeout.attr,
	&dev_attr_stats.attr,
	&dev_attr_pid.attr,
	&dev_attr_observable.attr,
	&dev_attr_wchan.attr,
	NULL,
};
ATTRIBUTE_GROUPS(thread);

struct evl_factory evl_thread_factory = {
	.name	=	EVL_THREAD_DEV,
	.fops	=	&thread_fops,
	.build	=	thread_factory_build,
	.dispose =	thread_factory_dispose,
	.nrdev	=	CONFIG_EVL_NR_THREADS,
	.attrs	=	thread_groups,
	.flags	=	EVL_FACTORY_CLONE,
};
