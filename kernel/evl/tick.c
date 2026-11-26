/*
 * SPDX-License-Identifier: GPL-2.0
 *
 * Copyright (C) 2016, 2018 Philippe Gerum  <rpm@xenomai.org>
 */

#include <linux/percpu.h>
#include <linux/cpumask.h>
#include <linux/clockchips.h>
#include <linux/tick.h>
#include <linux/ktime.h>
#include <linux/kernel.h>
#include <linux/timekeeping.h>
#include <linux/irq_pipeline.h>
#include <evl/tick.h>
#include <trace/events/evl.h>

static DEFINE_PER_CPU(struct clock_proxy_device *, proxy_device);

/* The clockevent callbacks run on the owner CPU with in-band IRQs off. */
static int inband_timer_gate(ktime_t expires)
{
	struct evl_rq *rq = this_evl_rq();
	struct evl_timer *timer = &rq->inband_timer;
	unsigned long flags;

	if (unlikely(expires < 0))
		return -ETIME;

	/*
	 * Publish the deadline and claim the first check in one operation.
	 * An OOB interrupt may complete a check at any point in this path.
	 * Only the caller replacing DISARMED needs to touch the timer queue.
	 */
	if (atomic64_xchg(&rq->inband_expires, expires) != EVL_INBAND_TIMER_DISARMED)
		return 0;

	raw_spin_lock_irqsave(&timer->base->lock, flags);
	evl_queue_inband_check(timer, evl_read_clock(timer->clock));
	trace_evl_timer_start(timer, evl_tdate(timer), EVL_INFINITE);
	evl_program_local_tick(timer->clock);
	raw_spin_unlock_irqrestore(&timer->base->lock, flags);
	return 0;
}

static int proxy_set_next_ktime(ktime_t expires,
				struct clock_event_device *proxy_dev)
{
	return inband_timer_gate(expires);
}

static int proxy_set_next_event(unsigned long delay,
				struct clock_event_device *proxy_dev)
{
	ktime_t expires;

	expires = ktime_add_ns(ktime_get(),
			clockevent_delta2ns(delay, proxy_dev)); //这里调用了linux的函数，但是不需要修改，因为这个函数是不可信域的函数，inband_timer_gate才是进入可信域的函数

	return inband_timer_gate(expires);
}

static int proxy_set_oneshot_stopped(struct clock_event_device *proxy_dev)
{
	return inband_timer_gate(KTIME_MAX);
}

static int proxy_set_oneshot(struct clock_event_device *proxy_dev)
{
	return 0;
}

static int proxy_set_periodic(struct clock_event_device *proxy_dev)
{
	return 0;
}

static int proxy_set_shutdown(struct clock_event_device *proxy_dev)
{
	return 0;
}

static void proxy_suspend(struct clock_event_device *proxy_dev)
{
}

static void proxy_resume(struct clock_event_device *proxy_dev)
{
}

static int proxy_tick_resume(struct clock_event_device *proxy_dev)
{
	return 0;
}

static void proxy_unexpected_broadcast(const struct cpumask *mask)
{
	pr_warn_once("EVL: unexpected tick broadcast on a proxy device\n"); //这个也不重要，反正是在可信域外的函数
}

#ifdef CONFIG_SMP
static irqreturn_t clock_ipi_handler(int irq, void *dev_id)
{
	evl_core_tick(NULL);

	return IRQ_HANDLED;
}
#else
#define clock_ipi_handler  NULL
#endif

static void setup_proxy(struct clock_proxy_device *dev)
{
	struct clock_event_device *proxy_dev = &dev->proxy_device;

	dev->handle_oob_event = evl_core_tick;
	proxy_dev->features |= CLOCK_EVT_FEAT_KTIME;
	proxy_dev->features &= ~CLOCK_EVT_FEAT_PERIODIC;
	proxy_dev->set_state_periodic = proxy_set_periodic;
	proxy_dev->set_next_ktime = proxy_set_next_ktime;
	if (proxy_dev->set_next_event)
		proxy_dev->set_next_event = proxy_set_next_event;
	if (proxy_dev->set_state_oneshot)
		proxy_dev->set_state_oneshot = proxy_set_oneshot;
	/*
	 * Keep Linux's oneshot state transitions on the proxy device:
	 * proxy_set_oneshot() reports success without changing the shared
	 * hardware device. Linux's stopped intent is tracked by inband_expires.
	 */
	if (proxy_dev->set_state_oneshot_stopped)
		proxy_dev->set_state_oneshot_stopped = proxy_set_oneshot_stopped;
	if (proxy_dev->set_state_shutdown)
		proxy_dev->set_state_shutdown = proxy_set_shutdown;
	if (proxy_dev->suspend)
		proxy_dev->suspend = proxy_suspend;
	if (proxy_dev->resume)
		proxy_dev->resume = proxy_resume;
	if (proxy_dev->tick_resume)
		proxy_dev->tick_resume = proxy_tick_resume;
	if (proxy_dev->broadcast)
		proxy_dev->broadcast = proxy_unexpected_broadcast;

	atomic64_set(&this_evl_rq()->inband_expires, EVL_INBAND_TIMER_DISARMED);
	__this_cpu_write(proxy_device, dev);
}

#ifdef CONFIG_SMP
static int request_timer_ipi(void)
{
	int ret = 0;

	/*
	 * We may be running a SMP kernel on a uniprocessor machine
	 * whose interrupt controller provides no IPI: attempt to hook
	 * the timer IPI only if the hardware can support multiple
	 * CPUs.
	 */
	if (num_possible_cpus() > 1)
		ret = __request_percpu_irq(TIMER_OOB_IPI,
					clock_ipi_handler,
					IRQF_OOB, "EVL timer IPI",
					&evl_machine_cpudata);
	return ret;
}

static void __free_timer_ipi(void *arg)
{
	disable_percpu_irq(TIMER_OOB_IPI);
}

static void free_timer_ipi(void)
{
	if (num_possible_cpus() > 1) {
		on_each_cpu_mask(&evl_oob_cpus,
				__free_timer_ipi, NULL, true);
		free_percpu_irq(TIMER_OOB_IPI, &evl_machine_cpudata);
	}
}
#else
static inline int request_timer_ipi(void)
{
	return 0;
}

static inline void free_timer_ipi(void)
{
}
#endif	/* !CONFIG_SMP */

/*
 * 每次 EVL 接管后，在时钟设备所属 CPU 上恢复硬件的 oneshot 模式。
 * Linux 将真实设备标记为 RESERVED 时可能已屏蔽其中断，而代理的
 * oneshot 回调只更新 Linux 侧的逻辑状态。这里直接调用真实驱动，
 * 保留 RESERVED 标记，再按 EVL 队列重新编程接管期间排入的定时事件。
 */
static void activate_oneshot_tick(void *arg)
{
	struct evl_timerbase *base = evl_this_cpu_timers(&evl_mono_clock);
	struct clock_event_device *real_dev = __this_cpu_read(proxy_device)->real_device;
	atomic_t *error = arg;
	unsigned long flags;
	int ret = 0;

	raw_spin_lock_irqsave(&base->lock, flags);
	if (real_dev->set_state_oneshot)
		ret = real_dev->set_state_oneshot(real_dev);
	if (!ret)
		evl_program_local_tick(&evl_mono_clock);
	raw_spin_unlock_irqrestore(&base->lock, flags);

	if (ret)
		atomic_cmpxchg(error, 0, ret);
}

int evl_enable_tick(void)
{
	atomic_t error = ATOMIC_INIT(0);
	int ret;

	ret = request_timer_ipi();
	if (ret)
		return ret;

	/*
	 * CAUTION:
	 *
	 * - EVL timers may be started only _after_ the proxy clock
	 * device has been set up for the target CPU.
	 *
	 * - do not hold any lock across calls to evl_enable_tick().
	 *
	 * - tick_install_proxy() guarantees that the real clock
	 * device supports oneshot mode, or fails.
	 */
	ret = tick_install_proxy(setup_proxy, &evl_oob_cpus);
	if (ret)
		goto fail_proxy;

	on_each_cpu_mask(&evl_oob_cpus, activate_oneshot_tick, &error, true); // #TODO: 这里还存在问题，因为其调用的Linux的on_each_cpu_cond_mask，而当前LKL是单CPU模型，无法承接该函数，需要等将来将LKL换成多CPU模型后再修改
	ret = atomic_read(&error);
	if (ret) {
		evl_disable_tick();
		return ret;
	}

	return 0;

fail_proxy:

	free_timer_ipi();

	return ret;
}

void evl_disable_tick(void)
{
	tick_uninstall_proxy(&evl_oob_cpus);
	free_timer_ipi();

	/*
	 * When the kernel is swapping clock event devices on behalf
	 * of enable_clock_devices(), it may end up calling
	 * program_timer() via the synthetic device's
	 * ->set_next_event() handler for resuming the in-band timer.
	 * Therefore, no timer should remain queued before
	 * enable_clock_devices() is called, or unpleasant hangs may
	 * happen if the in-band timer is not at front of the
	 * queue. You have been warned.
	 */
	evl_stop_timers(&evl_mono_clock);
}

/* per-cpu timer queue locked. */
void evl_program_proxy_tick(struct evl_clock *clock)
{
	struct clock_proxy_device *dev = __this_cpu_read(proxy_device);
	struct clock_event_device *real_dev = dev->real_device;
	struct evl_rq *this_rq = this_evl_rq();
	struct evl_timerbase *base;
	struct evl_timer *timer;
	struct evl_tnode *tn;
	int64_t delta;
	u64 cycles;
	ktime_t t;
	int ret;

	/*
	 * Do not reprogram locally when inside the tick handler -
	 * will be done on exit anyway. Also exit if there is no
	 * pending timer.
	 */
	if (this_rq->local_flags & RQ_TIMER)
		return;

	base = evl_this_cpu_timers(clock);
	tn = evl_get_tqueue_head(&base->q);
	if (tn == NULL) {
		base->heading_tnode = NULL;
		this_rq->local_flags |= RQ_IDLE;
		return;
	}

	/*
	 * Try to defer the next in-band tick, so that it does not
	 * preempt an out-of-band thread uselessly in the following
	 * cases:
	 *
	 * 1) a rescheduling is pending for the current CPU. We may
	 * assume that an EVL thread is about to resume, so we want to
	 * move the in-band tick out of the way until in-band activity
	 * resumes, unless there is no other outstanding timers.
	 *
	 * 2) the current EVL thread is running out-of-band, in which
	 * case we may defer the in-band tick until the in-band
	 * context resumes on the same CPU.
	 *
	 * The in-band tick deferral is cleared whenever EVL is about
	 * to yield control to the in-band code (see
	 * __evl_schedule()), or a timer with an earlier timeout date
	 * is scheduled, whichever comes first.
	 */
	this_rq->local_flags &= ~(RQ_TDEFER|RQ_IDLE);
	timer = container_of(tn, struct evl_timer, node);
	if (timer == &this_rq->inband_timer) {
		if (evl_need_resched(this_rq) ||
			!(this_rq->curr->state & EVL_T_ROOT)) {
			tn = evl_get_tqueue_next(&base->q, tn);
			if (tn) {
				this_rq->local_flags |= RQ_TDEFER;
				timer = container_of(tn, struct evl_timer, node);
			}
		}
	}

	base->heading_tnode = &timer->node;
	t = evl_tdate(timer);
	delta = ktime_to_ns(ktime_sub(t, evl_read_clock(clock)));

	if (real_dev->features & CLOCK_EVT_FEAT_KTIME) {
		real_dev->set_next_ktime(t, real_dev);
		trace_evl_timer_shot(timer, delta, t);
	} else {
		if (delta <= 0)
			delta = real_dev->min_delta_ns;
		else {
			delta = min(delta, (int64_t)real_dev->max_delta_ns);
			delta = max(delta, (int64_t)real_dev->min_delta_ns);
		}
		cycles = ((u64)delta * real_dev->mult) >> real_dev->shift;
		ret = real_dev->set_next_event(cycles, real_dev);
		trace_evl_timer_shot(timer, delta, cycles);
		if (ret) {
			real_dev->set_next_event(real_dev->min_delta_ticks,
						real_dev);
			trace_evl_timer_shot(timer, real_dev->min_delta_ns,
					real_dev->min_delta_ticks);
		}
	}
}

#ifdef CONFIG_SMP
void evl_send_timer_ipi(struct evl_clock *clock, struct evl_rq *rq)
{
	irq_send_oob_ipi(TIMER_OOB_IPI,	cpumask_of(evl_rq_cpu(rq)));
}
#endif
