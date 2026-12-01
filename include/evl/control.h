/*
 * SPDX-License-Identifier: GPL-2.0
 *
 * Copyright (C) 2018 Philippe Gerum  <rpm@xenomai.org>
 */

#ifndef _EVL_CONTROL_H
#define _EVL_CONTROL_H

#include <linux/atomic.h>
#include <linux/dovetail.h>
#include <linux/notifier.h>
#include <evl/factory.h>
#include <uapi/evl/sched-abi.h>
#include <uapi/evl/control-abi.h>

enum evl_run_states {
	EVL_STATE_DISABLED,
	EVL_STATE_RUNNING,
	EVL_STATE_STOPPED,
	EVL_STATE_TEARDOWN,
	EVL_STATE_WARMUP,
};

extern atomic_t evl_runstate;

static inline enum evl_run_states get_evl_state(void)
{
	return atomic_read(&evl_runstate);
}

static inline int evl_is_warming(void)
{
	return get_evl_state() == EVL_STATE_WARMUP;
}

static inline int evl_is_running(void)
{
	return get_evl_state() == EVL_STATE_RUNNING;
}

static inline int evl_is_enabled(void)
{
	return get_evl_state() != EVL_STATE_DISABLED;
}

static inline int evl_is_stopped(void)
{
	return get_evl_state() == EVL_STATE_STOPPED;
}

void evl_publish_runstate(void);
void evl_control_publish_factory(void);
int evl_control_start(void);
int evl_control_stop(void);
long evl_control_schedctl_ro(unsigned long arg);

static inline void set_evl_state(enum evl_run_states state)
{
	atomic_set(&evl_runstate, state);
	evl_publish_runstate();
}

void evl_add_state_chain(struct notifier_block *nb);

void evl_remove_state_chain(struct notifier_block *nb);

int __evl_activate_oob_mm(struct oob_mm_state *p);

static inline int evl_activate_oob_mm(void)
{
	struct oob_mm_state *p = dovetail_mm_state();
	int ret = 0;

	if (unlikely(!test_bit(EVL_MM_INIT_BIT, &p->flags)))
		ret = __evl_activate_oob_mm(p);

	return ret;
}

void evl_flush_oob_mm(struct oob_mm_state *p);

#endif /* !_EVL_CONTROL_H */
