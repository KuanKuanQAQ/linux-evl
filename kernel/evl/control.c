/*
 * SPDX-License-Identifier: GPL-2.0
 *
 * Copyright (C) 2018 Philippe Gerum  <rpm@xenomai.org>
 */

#include <linux/types.h>
#include <linux/mm.h>
#include <linux/sched/isolation.h>
#include <linux/bitmap.h>
#include <linux/cpumask.h>
#include <evl/memory.h>
#include <evl/factory.h>
#include <evl/tick.h>
#include <evl/control.h>
#include <evl/thread.h>
#include <evl/uaccess.h>
#include <evl/lkl.h>
#include <asm/evl/fptest.h>

static BLOCKING_NOTIFIER_HEAD(state_notifier_list);

atomic_t evl_runstate = ATOMIC_INIT(EVL_STATE_WARMUP);
EXPORT_SYMBOL_GPL(evl_runstate);

void evl_add_state_chain(struct notifier_block *nb)
{
	blocking_notifier_chain_register(&state_notifier_list, nb);
}
EXPORT_SYMBOL_GPL(evl_add_state_chain);

void evl_remove_state_chain(struct notifier_block *nb)
{
	blocking_notifier_chain_unregister(&state_notifier_list, nb);
}
EXPORT_SYMBOL_GPL(evl_remove_state_chain);

static inline void call_state_chain(enum evl_run_states newstate)
{
	blocking_notifier_call_chain(&state_notifier_list, newstate, NULL);
}

static int start_services(void)
{
	enum evl_run_states state;
	int ret = 0;

	state = atomic_cmpxchg(&evl_runstate,
			EVL_STATE_STOPPED,
			EVL_STATE_WARMUP);
	switch (state) {
	case EVL_STATE_RUNNING:
		break;
	case EVL_STATE_STOPPED:
		ret = evl_enable_tick();
		if (ret) {
			atomic_set(&evl_runstate, EVL_STATE_STOPPED);
			return ret;
		}
		call_state_chain(EVL_STATE_WARMUP);
		set_evl_state(EVL_STATE_RUNNING);
		printk(EVL_INFO "core started\n");
		break;
	default:
		ret = -EINPROGRESS;
	}

	return ret;
}

static int stop_services(void)
{
	enum evl_run_states state;
	int ret = 0;

	state = atomic_cmpxchg(&evl_runstate,
			EVL_STATE_RUNNING,
			EVL_STATE_TEARDOWN);
	switch (state) {
	case EVL_STATE_STOPPED:
		break;
	case EVL_STATE_RUNNING:
		/*
		 * doc 30: stopping the core must not cancel running
		 * EVL user threads on behalf of an in-band request.
		 * New user threads cannot be created anymore in the
		 * TEARDOWN state (ioctl_clone_device()), so this check
		 * is final except for a clone request which passed
		 * evl_is_running() just before: evl_killall() below
		 * still reaps it.
		 */
		if (evl_count_threads(EVL_T_USER) > 0) {
			set_evl_state(state);
			return -EBUSY;
		}
		ret = evl_killall(EVL_T_USER);
		if (ret) {
			set_evl_state(state);
			return ret;
		}
		call_state_chain(EVL_STATE_TEARDOWN);
		ret = evl_killall(0);
		evl_disable_tick();
		set_evl_state(EVL_STATE_STOPPED);
		printk(EVL_INFO "core stopped\n");
		break;
	default:
		ret = -EINPROGRESS;
	}

	return ret;
}

/*
 * __evl_activate_oob_mm - enables the oob context for the current mm
 *
 * The in-band kernel has no way to figure out whether initializing
 * the oob context into a new mm might be relevant, so this has to be
 * done on demand when the core is most likely going to need this
 * state instead of performing this setup in init_oob_mm_state().
 *
 * This routine might be called multiple times, even concurrently -
 * evl_activate_oob_mm() already did a quick check to filter out
 * obviously useless calls, but we still have to check again
 * atomically this time.
 */
int __evl_activate_oob_mm(struct oob_mm_state *p)
{
	/*
	 * We have separate init and active bits, so that the active
	 * bit is set only when the mm context is fully initialized,
	 * while the init bit prevents concurrent inits to happen.
	 */
	if (test_and_set_bit(EVL_MM_INIT_BIT, &p->flags))
		return 0;

	evl_init_wait(&p->ptrace_wait, &evl_mono_clock, EVL_WAIT_PRIO);
	INIT_LIST_HEAD(&p->ptrace_queue);
	p->ptrace_seq = 0;
	INIT_LIST_HEAD(&p->threads);
	INIT_LIST_HEAD(&p->elements);
	raw_spin_lock_init(&p->lock);

	smp_mb__before_atomic();
	set_bit(EVL_MM_ACTIVE_BIT, &p->flags);

	return 0;
}

void evl_flush_oob_mm(struct oob_mm_state *p)
{
	/*
	 * We are called for every mm dropped. Since every oob state
	 * is zeroed before use by the in-band kernel, processes with
	 * no active out-of-band state will escape this cleanup work
	 * on test_and_clear_bit().
	 */
	if (test_and_clear_bit(EVL_MM_ACTIVE_BIT, &p->flags)) {
		evl_lkl_cleanup_proc_files(p);
		evl_destroy_wait(&p->ptrace_wait);
	}
}

#ifdef CONFIG_EVL_SCHED_QUOTA

static int do_quota_control(const struct evl_sched_ctlreq *ctl, bool readonly)
{
	union evl_sched_ctlparam param, __user *u_ctlp;
	union evl_sched_ctlinfo info, __user *u_infp;
	int ret;

	u_ctlp = evl_valptr64(ctl->param_ptr, union evl_sched_ctlparam);
	ret = raw_copy_from_user(&param.quota, &u_ctlp->quota,
				sizeof(param.quota));
	if (ret)
		return -EFAULT;

	if (readonly && param.quota.op != evl_quota_get)
		return -EROFS;

	/* doc 30: only EVL threads may change the quota groups. */
	if (param.quota.op != evl_quota_get && !evl_may_control())
		return -EPERM;

	ret = evl_sched_quota.sched_control(ctl->cpu, &param, &info);
	if (ret < 0)
		return ret;

	if (!ctl->info_ptr)
		return 0;

	u_infp = evl_valptr64(ctl->info_ptr, union evl_sched_ctlinfo);
	ret = raw_copy_to_user(&u_infp->quota, &info.quota,
			sizeof(info.quota));
	if (ret)
		return -EFAULT;

	return 0;
}

#else

static int do_quota_control(const struct evl_sched_ctlreq *ctl, bool readonly)
{
	return -EOPNOTSUPP;
}

#endif

#ifdef CONFIG_EVL_SCHED_TP

static int do_tp_control(const struct evl_sched_ctlreq *ctl, bool readonly)
{
	union evl_sched_ctlparam _param, *param = &_param, __user *u_ctlp;
	union evl_sched_ctlinfo *info = NULL, __user *u_infp;
	ssize_t ret;
	ssize_t len;

	u_ctlp = evl_valptr64(ctl->param_ptr, union evl_sched_ctlparam);
	ret = raw_copy_from_user(&_param.tp, &u_ctlp->tp, sizeof(_param.tp));
	if (ret)
		return -EFAULT;

	if (readonly && _param.tp.op != evl_tp_get)
		return -EROFS;

	/* doc 30: only EVL threads may change the TP schedule. */
	if (_param.tp.op != evl_tp_get && !evl_may_control())
		return -EPERM;

	/* Check now to prevent creepy memalloc down the road. */
	if ((_param.tp.op == evl_tp_install || _param.tp.op == evl_tp_get) &&
		(_param.tp.nr_windows <= 0 ||
		_param.tp.nr_windows > CONFIG_EVL_SCHED_TP_NR_PART))
		return -EINVAL;

	if (_param.tp.op == evl_tp_install) {
		len = evl_tp_paramlen(_param.tp.nr_windows);
		param = evl_alloc(len);
		if (param == NULL)
			return -ENOMEM;
		ret = raw_copy_from_user(&param->tp, &u_ctlp->tp, len);
		if (ret)
			goto out;
	}

	if (ctl->info_ptr) {
		len = evl_tp_infolen(param->tp.nr_windows);
		/*
		 * No need to zalloc, only the updated portion of the
		 * info buffer is going to be returned.
		 */
		info = evl_alloc(len);
		if (info == NULL) {
			ret = -ENOMEM;
			goto out;
		}
	}

	len = evl_sched_tp.sched_control(ctl->cpu, param, info);
	if (len < 0) {
		ret = len;
		goto out;
	}

	if (info && len > 0) {
		u_infp = evl_valptr64(ctl->info_ptr,
				union evl_sched_ctlinfo);
		ret = raw_copy_to_user(&u_infp->tp, &info->tp, len);
		if (ret)
			ret = -EFAULT;
	}
out:
	if (info)
		evl_free(info);

	if (param != &_param)
		evl_free(param);

	return ret;
}

#else

static int do_tp_control(const struct evl_sched_ctlreq *ctl, bool readonly)
{
	return -EOPNOTSUPP;
}

#endif

static int do_sched_control(const struct evl_sched_ctlreq *ctl, bool readonly)
{
	int ret;

	switch (ctl->policy) {
	case SCHED_QUOTA:
		ret = do_quota_control(ctl, readonly);
		break;
	case SCHED_TP:
		ret = do_tp_control(ctl, readonly);
		break;
	default:
		return readonly ? -EROFS : -EINVAL;
	}

	return ret;
}

/* Single-fetch read-only SCHEDCTL entry point for host evl_rofs. */
long evl_control_schedctl_ro(unsigned long arg)
{
	struct evl_sched_ctlreq ctl, __user *u_ctl = (typeof(u_ctl))arg;

	if (raw_copy_from_user(&ctl, u_ctl, sizeof(ctl)))
		return -EFAULT;

	return do_sched_control(&ctl, true);
}

static int do_cpu_state(struct evl_cpu_state *cpst)
{
	int cpu = cpst->cpu;
	__u32 state = 0;

	if (cpst->cpu >= num_possible_cpus() || !cpu_present(cpu))
		return -EINVAL;

	if (!cpu_online(cpu))
		state |= EVL_CPU_OFFLINE;

	if (is_evl_cpu(cpu))
		state |= EVL_CPU_OOB;

	if (!housekeeping_cpu(cpu, HK_TYPE_DOMAIN))
		state |= EVL_CPU_ISOL;

	return raw_copy_to_user_ptr64(cpst->state_ptr, &state,
				      sizeof(state)) ? -EFAULT : 0;
}

static long control_common_ioctl(struct file *filp, unsigned int cmd,
			unsigned long arg)
{
	struct evl_cpu_state cpst = { .state_ptr = 0 }, __user *u_cpst;
	struct evl_sched_ctlreq ctl, __user *u_ctl;
	long ret;

	switch (cmd) {
	case EVL_CTLIOC_SCHEDCTL:
		u_ctl = (typeof(u_ctl))arg;
		ret = raw_copy_from_user(&ctl, u_ctl, sizeof(ctl));
		if (ret)
			return -EFAULT;
		ret = do_sched_control(&ctl, false);
		break;
	case EVL_CTLIOC_GET_CPUSTATE:
		u_cpst = (typeof(u_cpst))arg;
		ret = raw_copy_from_user(&cpst, u_cpst, sizeof(cpst));
		if (ret)
			return -EFAULT;
		ret = do_cpu_state(&cpst);
		break;
	default:
		ret = -ENOTTY;
	}

	return ret;
}

static int control_open(struct inode *inode, struct file *filp)
{
	struct evl_file *efile;
	int ret;

	/*
	 * Opening the control device is a clear hint that we are
	 * going to need the oob context in the current mm. However,
	 * applications might create elements via the clone interface
	 * before this happens, so the oob context might be activated
	 * from ioctl_clone_device() too.
	 */
	ret = evl_activate_oob_mm();
	if (ret)
		return ret;

	/*
	 * Bind an EVL file to this instance, only to allow for
	 * oob_ioctl() requests to be handled. This is ok to leave the
	 * mm context enabled on error, it will be flushed on process
	 * exit.
	 */
	efile = kzalloc(sizeof(*efile), GFP_KERNEL);
	if (!efile)
		return -ENOMEM;

	ret = evl_open_file(efile, filp);
	if (ret)
		return ret;

	filp->private_data = efile;

	stream_open(inode, filp);

	return 0;
}

static int control_release(struct inode *inode, struct file *filp)
{
	struct evl_file *efile = filp->private_data;

	evl_release_file(efile);
	kfree(efile);

	return 0;
}

static long control_oob_ioctl(struct file *filp, unsigned int cmd,
			unsigned long arg)
{
	return control_common_ioctl(filp, cmd, arg);
}

static long control_ioctl(struct file *filp, unsigned int cmd,
			unsigned long arg)
{
	struct evl_core_info info;
	long ret;

	switch (cmd) {
	case EVL_CTLIOC_GET_COREINFO:
		info.abi_base = EVL_ABI_BASE;
		info.abi_current = EVL_ABI_LEVEL;
		info.fpu_features = evl_detect_fpu();
		info.shm_size = evl_shm_size;
		ret = copy_to_user((struct evl_core_info __user *)arg,
				   &info, sizeof(info)) ? -EFAULT : 0;
		break;
	default:
		ret = control_common_ioctl(filp, cmd, arg);
	}

	return ret;
}

static int control_mmap(struct file *filp, struct vm_area_struct *vma)
{
	void *p = evl_get_heap_base(&evl_shared_heap);
	size_t len = vma->vm_end - vma->vm_start;
	unsigned long addr = vma->vm_start;
	int err;
	struct page *page;

	if (len != evl_shm_size)
		return -EINVAL;

	while (addr < vma->vm_end) {
		page = vmalloc_to_page(p);
		err = vm_insert_page(vma, addr, page);
		if (err < 0)
			return err;
		addr += PAGE_SIZE;
		p += PAGE_SIZE;
	}

	return 0;
}

static const struct file_operations control_fops = {
	.open			= control_open,
	.release		= control_release,
	.oob_ioctl		= control_oob_ioctl,
	.unlocked_ioctl		= control_ioctl,
	.mmap			= control_mmap,
#ifdef CONFIG_COMPAT
	.compat_ioctl		= compat_ptr_ioctl,
	.compat_oob_ioctl	= compat_ptr_oob_ioctl,
#endif
};

static const char *state_labels[] = {
	[EVL_STATE_DISABLED] = "disabled",
	[EVL_STATE_RUNNING] = "running",
	[EVL_STATE_STOPPED] = "stopped",
	[EVL_STATE_TEARDOWN] = "teardown",
	[EVL_STATE_WARMUP] = "warmup",
};

void evl_publish_runstate(void)
{
	int st = atomic_read(&evl_runstate);
	char buf[32];

	if (st < 0 || st >= ARRAY_SIZE(state_labels) || !state_labels[st])
		return;

	scnprintf(buf, sizeof(buf), "%s\n", state_labels[st]);
	evl_factory_publish(&evl_control_factory, EVL_XF_STATE, buf);
}

static ssize_t state_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	return evl_host_show(dev, EVL_XF_STATE, buf);
}

static ssize_t state_store(struct device *dev,
			struct device_attribute *attr,
			const char *buf, size_t count)
{
	/*
	 * Host writes do not enter Z. Start and stop stay on the
	 * trusted lifecycle entry, separate from PREPARING/SEALED.
	 */
	return -EROFS;
}
static DEVICE_ATTR_RW(state);

static ssize_t abi_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	return evl_host_show(dev, EVL_XF_ABI, buf);
}
static DEVICE_ATTR_RO(abi);

static ssize_t cpus_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	return evl_host_show(dev, EVL_XF_CPUS, buf);
}
static DEVICE_ATTR_RO(cpus);

#ifdef CONFIG_EVL_SCHED_QUOTA

static ssize_t quota_period_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	return evl_host_show(dev, EVL_XF_QUOTA, buf);
}

static ssize_t quota_period_store(struct device *dev,
			struct device_attribute *attr,
			const char *buf, size_t count)
{
	return -EROFS;
}
static DEVICE_ATTR_RW(quota_period);

#endif

#ifdef CONFIG_EVL_SCHED_TP

static ssize_t tp_show(struct device *dev,
			struct device_attribute *attr,
			char *buf)
{
	return evl_host_show(dev, EVL_XF_TP, buf);
}
static DEVICE_ATTR_RO(tp);

#endif

static struct attribute *control_attrs[] = {
	&dev_attr_state.attr,
	&dev_attr_abi.attr,
	&dev_attr_cpus.attr,
#ifdef CONFIG_EVL_SCHED_QUOTA
	&dev_attr_quota_period.attr,
#endif
#ifdef CONFIG_EVL_SCHED_TP
	&dev_attr_tp.attr,
#endif
	NULL,
};
ATTRIBUTE_GROUPS(control);

int evl_control_start(void)
{
	return start_services();
}
EXPORT_SYMBOL_GPL(evl_control_start);

int evl_control_stop(void)
{
	return stop_services();
}
EXPORT_SYMBOL_GPL(evl_control_stop);

#ifdef CONFIG_EVL_SCHED_QUOTA
extern ktime_t evl_get_quota_period(void);
#endif

void evl_control_publish_factory(void)
{
	char buf[EVL_EXPORT_TEXT];

	scnprintf(buf, sizeof(buf), "%d\n", EVL_ABI_LEVEL);
	evl_factory_publish(&evl_control_factory, EVL_XF_ABI, buf);

	scnprintf(buf, sizeof(buf), "%*pbl\n", cpumask_pr_args(&evl_oob_cpus));
	evl_factory_publish(&evl_control_factory, EVL_XF_CPUS, buf);

#ifdef CONFIG_EVL_SCHED_TP
	scnprintf(buf, sizeof(buf), "%d\n", CONFIG_EVL_SCHED_TP_NR_PART);
	evl_factory_publish(&evl_control_factory, EVL_XF_TP, buf);
#endif
#ifdef CONFIG_EVL_SCHED_QUOTA
	scnprintf(buf, sizeof(buf), "%Lu\n",
		ktime_to_ns(evl_get_quota_period()));
	evl_factory_publish(&evl_control_factory, EVL_XF_QUOTA, buf);
#endif
	evl_publish_runstate();
}

struct evl_factory evl_control_factory = {
	.name	=	"control",
	.fops	=	&control_fops,
	.attrs	=	control_groups,
	.flags	=	EVL_FACTORY_SINGLE,
};
