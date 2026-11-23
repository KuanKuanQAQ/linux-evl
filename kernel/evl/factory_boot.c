// SPDX-License-Identifier: GPL-2.0
/*
 * PREPARING -> SEALED -> STOPPING.
 * Tables and the reclaim thread come up before factories. A missing
 * nested LKL does not redirect domain fds at a host device.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <evl/assert.h>
#include <evl/clock.h>
#include <evl/control.h>
#include "factory_internal.h"

static struct evl_factory *early_factories[] = {
	&evl_clock_factory,
};

static struct evl_factory *late_factories[] = {
	&evl_control_factory,
	&evl_thread_factory,
	&evl_monitor_factory,
	&evl_poll_factory,
	&evl_xbuf_factory,
	&evl_proxy_factory,
	&evl_observable_factory,
	&evl_rng_factory,
#ifdef CONFIG_EVL_NET
	&evl_net_factory,
#endif
#ifdef CONFIG_FTRACE
	&evl_trace_factory,
#endif
};

void __weak evl_control_publish_factory(void)
{
}

void __weak evl_net_publish_factory(void)
{
}

int evl_lkl_try_start(void)
{
	/*
	 * The nested lkl_start_kernel("mem=64M") entry is not linked
	 * into this image. Domain fds are served by the in-process
	 * frontend. Nothing here opens a host /dev/evl node instead.
	 */
	printk(EVL_WARNING
		"nested LKL not started; domain frontend is in-process, no host-device fallback\n");

	return -ENOSYS;
}

static int create_one(struct evl_factory *fac, dev_t rdev, bool dyn)
{
	int ret;

	ret = evl_factory_z_setup(fac);
	if (ret)
		return ret;

	if (dyn) {
		fac->z->dyn_rdev = rdev;
		fac->z->has_dyn = true;
	}

	ret = evl_host_attach_factory(fac);
	if (ret)
		goto fail_z;

	ret = evl_lkl_attach_factory(fac, rdev);
	if (ret)
		goto fail_host;

	return 0;

fail_host:
	evl_host_detach_factory(fac);
fail_z:
	evl_factory_z_free(fac);

	return ret;
}

static void delete_one(struct evl_factory *fac)
{
	dev_t dyn;

	if (!fac->z)
		return;

	dyn = fac->z->has_dyn ? fac->z->dyn_rdev : 0;
	evl_lkl_detach_factory(fac);
	evl_host_detach_factory(fac);
	if (dyn)
		unregister_chrdev_region(dyn, 1);
	evl_factory_z_free(fac);
}

static int create_list(struct evl_factory **facs, int nr, int minor_base)
{
	dev_t base = evl_host_factory_rdev();
	int n, ret;

	for (n = 0; n < nr; n++) {
		ret = create_one(facs[n], MKDEV(MAJOR(base), minor_base + n),
				false);
		if (ret)
			goto fail;
	}

	return 0;
fail:
	while (n-- > 0)
		delete_one(facs[n]);

	return ret;
}

int evl_create_factory(struct evl_factory *fac)
{
	dev_t rdev;
	int ret;

	ret = alloc_chrdev_region(&rdev, 0, 1, fac->name);
	if (ret)
		return ret;

	ret = create_one(fac, rdev, true);
	if (ret)
		unregister_chrdev_region(rdev, 1);

	return ret;
}
EXPORT_SYMBOL_GPL(evl_create_factory);

void evl_delete_factory(struct evl_factory *fac)
{
	delete_one(fac);
}
EXPORT_SYMBOL_GPL(evl_delete_factory);

static int zz_disposes;
static DECLARE_WAIT_QUEUE_HEAD(zz_wait);

struct zz_obj {
	struct evl_element element;
};

static void zz_dispose(struct evl_element *e)
{
	zz_disposes++;
	evl_destroy_element(e);
	wake_up(&zz_wait);
}

static const struct file_operations zz_fops = {
	.owner = THIS_MODULE,
};

static struct evl_factory zz_factory = {
	.name	= "zztest",
	.fops	= &zz_fops,
	.nrdev	= 4,
	.dispose = zz_dispose,
	.flags	= EVL_FACTORY_CLONE,
};

static int zz_new(struct zz_obj **op, const char *name, int flags)
{
	struct zz_obj *o;
	int ret;

	o = kzalloc(sizeof(*o), GFP_KERNEL);
	if (!o)
		return -ENOMEM;

	ret = evl_init_element(&o->element, &zz_factory, flags);
	if (ret) {
		kfree(o);
		return ret;
	}
	strscpy(o->element.name, name, sizeof(o->element.name));
	*op = o;

	return 0;
}

int evl_factory_self_check(void)
{
	struct zz_obj *o = NULL;
	int efd = -1;
	int ret;

	ret = evl_create_factory(&zz_factory);
	if (ret)
		return ret;

	/* Abort twice: destructor runs once. */
	zz_disposes = 0;
	ret = zz_new(&o, "zz-abort", 0);
	if (ret)
		goto out;
	evl_dispose_element(&o->element);
	evl_dispose_element(&o->element);
	if (zz_disposes != 1) {
		ret = -EIO;
		goto out;
	}
	kfree(o);
	o = NULL;

	/* Last put, then a second dispose, still once. */
	zz_disposes = 0;
	ret = zz_new(&o, "zz-put", 0);
	if (ret)
		goto out;
	ret = evl_commit_element(&o->element);
	if (ret)
		goto out;
	evl_put_element(&o->element);
	evl_dispose_element(&o->element);
	if (zz_disposes != 1) {
		ret = -EIO;
		goto out;
	}
	kfree(o);
	o = NULL;

	/* Reclaim thread runs dispose while the host worker is not required. */
	zz_disposes = 0;
	evl_host_retire_waited = 0;
	evl_reclaim_force = true;
	ret = zz_new(&o, "zz-reclaim", 0);
	if (ret)
		goto out;
	ret = evl_commit_element(&o->element);
	if (ret)
		goto out;
	evl_put_element(&o->element);
	ret = wait_event_timeout(zz_wait, zz_disposes == 1, HZ);
	evl_reclaim_force = false;
	if (!ret || zz_disposes != 1 || evl_host_retire_waited) {
		o = NULL;
		ret = -ETIMEDOUT;
		goto out;
	}
	kfree(o);
	o = NULL;
	ret = 0;

	ret = evl_factory_snap_selftest();
	if (ret)
		goto out;

	/* Public export: retire posts, Z does not wait on the host. */
	zz_disposes = 0;
	evl_host_retire_posts = 0;
	evl_host_retire_waited = 0;
	ret = zz_new(&o, "zz-pub", EVL_CLONE_PUBLIC);
	if (ret)
		goto out;
	ret = evl_lkl_finish(&o->element, &efd);
	if (ret)
		goto out;
	evl_put_element(&o->element);
	flush_workqueue(system_wq);
	if (zz_disposes != 1 || !evl_host_retire_posts ||
			evl_host_retire_waited) {
		ret = -EIO;
		goto out;
	}
	kfree(o);
	o = NULL;

	if (evl_factory_clone_status(&evl_xbuf_factory)) {
		ret = -EINVAL;
		goto out;
	}

	evl_delete_factory(&zz_factory);
	evl_factory_stage = EVL_STAGE_SEALED;

	if (evl_factory_clone_status(&evl_xbuf_factory) != -EPERM) {
		evl_factory_stage = EVL_STAGE_PREPARING;
		return -EIO;
	}

	printk(EVL_INFO
		"factory self-check passed (abort put reclaim snap seal)\n");

	return 0;

out:
	evl_reclaim_force = false;
	if (o) {
		if (!o->element.disposed)
			evl_destroy_element(&o->element);
		kfree(o);
	}
	evl_delete_factory(&zz_factory);

	return ret;
}

int __init evl_early_init_factories(void)
{
	int ret;

	evl_factory_stage = EVL_STAGE_PREPARING;
	evl_lkl_try_start();

	ret = evl_reclaim_start();
	if (ret)
		return ret;

	ret = evl_host_boot_start();
	if (ret)
		goto fail_reclaim;

	ret = create_list(early_factories, ARRAY_SIZE(early_factories), 0);
	if (ret)
		goto fail_host;

	return 0;

fail_host:
	evl_host_boot_stop();
fail_reclaim:
	evl_reclaim_stop();

	return ret;
}

void __init evl_early_cleanup_factories(void)
{
	int n;

	evl_factory_stage = EVL_STAGE_STOPPING;
	/* Shell drops are queued by element put and must finish first. */
	flush_workqueue(system_wq);
	for (n = 0; n < ARRAY_SIZE(early_factories); n++)
		delete_one(early_factories[n]);
	evl_reclaim_stop();
	evl_host_boot_stop();
}

int __init evl_late_init_factories(void)
{
	int ret;

	ret = create_list(late_factories, ARRAY_SIZE(late_factories), 0);
	if (ret)
		return ret;

	evl_control_publish_factory();
	evl_net_publish_factory();

	ret = evl_factory_self_check();
	if (ret) {
		printk(EVL_ERR "factory self-check failed (%d)\n", ret);
		return ret;
	}

	return 0;
}

void __init evl_late_cleanup_factories(void)
{
	int n;

	evl_factory_stage = EVL_STAGE_STOPPING;
	flush_workqueue(system_wq);
	for (n = 0; n < ARRAY_SIZE(late_factories); n++)
		delete_one(late_factories[n]);
}
