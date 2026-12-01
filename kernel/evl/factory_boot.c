// SPDX-License-Identifier: GPL-2.0
/*
 * PREPARING -> SEALED -> STOPPING.
 *
 * Boot order:
 * 1. evl_early_init_factories(): start reclaim + host sysfs/rofs + clock ledger.
 * 2. evl_late_init_factories(): set up remaining factory ledgers & snapshots
 *    (before evl_lkl_init() so evl_thread_factory is ready for the OOB pool).
 * 3. evl_lkl_init(): boot embedded LKL and initialize LKL /dev/evl VFS.
 * 4. evl_factory_complete_lkl_boot(): materialize all registered factories and
 *    pre-created public core elements (clocks) in LKL /dev/evl + host evl_rofs,
 *    run end-to-end LKL fd selftest, and transition to EVL_STAGE_SEALED.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/fcntl.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <evl/assert.h>
#include <evl/clock.h>
#include <evl/control.h>
#include <evl/lkl.h>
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

static int create_one(struct evl_factory *fac)
{
	int ret;

	ret = evl_factory_z_setup(fac);
	if (ret)
		return ret;

	ret = evl_host_attach_factory(fac);
	if (ret)
		goto fail_z;

	ret = evl_lkl_attach_factory(fac);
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
	if (!fac->z)
		return;

	evl_lkl_detach_factory(fac);
	evl_host_detach_factory(fac);
	evl_factory_z_free(fac);
}

static int create_list(struct evl_factory **facs, int nr)
{
	int n, ret;

	for (n = 0; n < nr; n++) {
		ret = create_one(facs[n]);
		if (ret)
			goto fail;
	}

	return 0;
fail:
	while (n-- > 0)
		delete_one(facs[n]);

	return ret;
}

static int materialize_factory_and_elements(struct evl_factory *fac)
{
	struct evl_factory_z *z = fac->z;
	unsigned int i;
	int ret;

	if (!z)
		return -EINVAL;

	ret = evl_lkl_materialize_factory(fac);
	if (ret)
		return ret;

	if (!z->slot)
		return 0;

	for (i = 0; i < fac->nrdev; i++) {
		struct evl_element *e = z->slot[i];

		if (!e || e->state != EVL_ELEM_LIVE)
			continue;
		if (!evl_element_is_public(e) || e->lkl_minor >= 0)
			continue;

		ret = evl_lkl_publish_element(e);
		if (ret)
			return ret;
	}

	return 0;
}

int evl_create_factory(struct evl_factory *fac)
{
	if (evl_factory_stage != EVL_STAGE_PREPARING)
		return -EPERM;

	return create_one(fac);
}
EXPORT_SYMBOL_GPL(evl_create_factory);

void evl_delete_factory(struct evl_factory *fac)
{
	delete_one(fac);
}
EXPORT_SYMBOL_GPL(evl_delete_factory);

/* ------------------------------------------------ Factory & LKL VFS Selftest */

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
	.open = evl_open_element,
	.release = evl_release_element,
};

static struct evl_factory zz_factory = {
	.name	= "zztest",
	.fops	= &zz_fops,
	.nrdev	= 4,
	.dispose = zz_dispose,
	.flags	= EVL_FACTORY_CLONE,
};

static struct evl_factory zz_post_seal_factory = {
	.name	= "zzsealed",
	.fops	= &zz_fops,
	.nrdev	= 2,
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

static long rpc_lkl_node_exists(void *arg)
{
	return lkl_evl_node_exists((const char *)arg);
}

static bool lkl_node_present(const char *relpath)
{
	return evl_lkl_exec_in_host0(rpc_lkl_node_exists, (void *)relpath) == 1;
}

int evl_factory_self_check(void)
{
	struct evl_lkl_proc_files *pf = NULL;
	struct zz_obj *o = NULL;
	int cfd = -1, efd = -1, dfd = -1, pfd = -1;
	long fl;
	int ret;

	ret = evl_create_factory(&zz_factory);
	if (ret)
		return ret;

	/* 1. Abort twice: destructor runs once. */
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

	/* 2. Last put, then a second dispose, still once. */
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

	/* 3. Reclaim thread runs dispose without waiting on host worker. */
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

	/* 4. Snapshot seqlock torn-read check. */
	ret = evl_factory_snap_selftest();
	if (ret)
		goto out;

	/* 5. Public export + LKL /dev/evl node + evl_rofs mirror + retire. */
	zz_disposes = 0;
	evl_host_retire_posts = 0;
	evl_host_retire_waited = 0;
	ret = zz_new(&o, "zz-pub", EVL_CLONE_PUBLIC);
	if (ret)
		goto out;
	ret = evl_lkl_finish(&o->element, &efd);
	if (ret)
		goto out;
	if (!lkl_node_present("zztest/zz-pub") ||
	    !evl_rofs_node_exists("zztest/zz-pub")) {
		ret = -ENOENT;
		goto out;
	}

	/* 6. LKL VFS open, dup, fcntl, close & refcount semantics. */
	pf = evl_lkl_selftest_alloc_pfiles();
	if (IS_ERR(pf)) {
		ret = PTR_ERR(pf);
		pf = NULL;
		goto out;
	}

	/* 6a. Open clone node and public element node directly from LKL /dev/evl. */
	cfd = evl_lkl_selftest_open(pf, "/dev/evl/zztest/clone", O_RDWR);
	if (cfd < 0 || !(cfd & EVL_LKL_FD_TAG)) {
		ret = cfd < 0 ? cfd : -EIO;
		goto out;
	}
	pfd = evl_lkl_selftest_open(pf, "/dev/evl/zztest/zz-pub", O_RDWR);
	if (pfd < 0 || !(pfd & EVL_LKL_FD_TAG)) {
		ret = pfd < 0 ? pfd : -EIO;
		goto out;
	}
	/* Drop initial ref while LKL open fd still pins zz-pub -> must NOT dispose yet. */
	evl_put_element(&o->element);
	if (zz_disposes != 0) {
		ret = -EIO;
		goto out;
	}
	/* Close LKL open fd -> last ref drops synchronously -> zz_dispose runs & node unlinks. */
	ret = evl_lkl_selftest_close(pf, pfd);
	pfd = -1;
	evl_host_flush_shells();
	if (ret || zz_disposes != 1 || !evl_host_retire_posts ||
	    evl_host_retire_waited || lkl_node_present("zztest/zz-pub") ||
	    evl_rofs_node_exists("zztest/zz-pub")) {
		ret = -EIO;
		goto out;
	}
	kfree(o);
	o = NULL;

	ret = evl_lkl_selftest_close(pf, cfd);
	cfd = -1;
	if (ret)
		goto out;

	/* 6b. Private anonymous LKL fd: dup + close original keeps object alive. */
	zz_disposes = 0;
	ret = zz_new(&o, "zz-priv", 0);
	if (ret)
		goto out;
	ret = evl_commit_element(&o->element);
	if (ret)
		goto out;
	/* Private object must NEVER appear in LKL /dev/evl or host evl_rofs. */
	if (lkl_node_present("zztest/zz-priv") ||
	    evl_rofs_node_exists("zztest/zz-priv")) {
		ret = -EEXIST;
		goto out;
	}
	efd = evl_lkl_selftest_anon_element(pf, &o->element);
	if (efd < 0 || !(efd & EVL_LKL_FD_TAG)) {
		ret = efd < 0 ? efd : -EIO;
		goto out;
	}
	/* Drop creation ref; LKL anon file holds 1 ref. */
	evl_put_element(&o->element);
	if (zz_disposes != 0) {
		ret = -EIO;
		goto out;
	}
	dfd = evl_lkl_selftest_dup(pf, efd, -1);
	if (dfd < 0 || !(dfd & EVL_LKL_FD_TAG) || dfd == efd) {
		ret = dfd < 0 ? dfd : -EIO;
		goto out;
	}
	/* Close original efd: dfd still shares the LKL struct file -> no dispose yet. */
	ret = evl_lkl_selftest_close(pf, efd);
	efd = -1;
	if (ret || zz_disposes != 0) {
		ret = -EIO;
		goto out;
	}
	/* fcntl F_SETFL / F_GETFL on dup'd LKL fd must work. */
	fl = evl_lkl_selftest_fcntl(pf, dfd, F_GETFL, 0);
	if (fl < 0 ||
	    evl_lkl_selftest_fcntl(pf, dfd, F_SETFL, fl | O_NONBLOCK) < 0) {
		ret = -EIO;
		goto out;
	}
	fl = evl_lkl_selftest_fcntl(pf, dfd, F_GETFL, 0);
	if (fl < 0 || !(fl & O_NONBLOCK)) {
		ret = -EIO;
		goto out;
	}
	/* Close last dup fd -> synchronous release -> zz_dispose runs once. */
	ret = evl_lkl_selftest_close(pf, dfd);
	dfd = -1;
	if (ret || zz_disposes != 1) {
		ret = -EIO;
		goto out;
	}
	kfree(o);
	o = NULL;

	evl_lkl_selftest_free_pfiles(pf);
	pf = NULL;

	/* 7. Seal policy: host clone denied (-EROFS), LKL clone allowed, new factory denied (-EPERM). */
	if (evl_factory_clone_status(&evl_xbuf_factory, true) != 0 ||
	    evl_factory_clone_status(&evl_xbuf_factory, false) != -EROFS) {
		ret = -EINVAL;
		goto out;
	}

	evl_delete_factory(&zz_factory);
	evl_factory_stage = EVL_STAGE_SEALED;

	if (evl_factory_clone_status(&evl_xbuf_factory, true) != 0 ||
	    evl_factory_clone_status(&evl_xbuf_factory, false) != -EROFS ||
	    evl_create_factory(&zz_post_seal_factory) != -EPERM) {
		evl_factory_stage = EVL_STAGE_PREPARING;
		return -EIO;
	}

	printk(EVL_INFO
	       "factory self-check passed (abort put reclaim snap lkl-vfs dup rofs seal)\n");

	return 0;

out:
	evl_reclaim_force = false;
	if (pf) {
		if (pfd >= 0)
			evl_lkl_selftest_close(pf, pfd);
		if (dfd >= 0)
			evl_lkl_selftest_close(pf, dfd);
		if (efd >= 0)
			evl_lkl_selftest_close(pf, efd);
		if (cfd >= 0)
			evl_lkl_selftest_close(pf, cfd);
		evl_lkl_selftest_free_pfiles(pf);
	}
	if (o) {
		if (!o->element.disposed)
			evl_destroy_element(&o->element);
		kfree(o);
	}
	evl_delete_factory(&zz_factory);

	return ret;
}

/* ------------------------------------------------ Boot & Cleanup Hooks */

int __init evl_early_init_factories(void)
{
	int ret;

	evl_factory_stage = EVL_STAGE_PREPARING;

	ret = evl_reclaim_start();
	if (ret)
		return ret;

	ret = evl_host_boot_start();
	if (ret)
		goto fail_reclaim;

	ret = create_list(early_factories, ARRAY_SIZE(early_factories));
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
	evl_host_flush_shells();
	for (n = 0; n < ARRAY_SIZE(early_factories); n++)
		delete_one(early_factories[n]);
	evl_reclaim_stop();
	evl_host_boot_stop();
}

int __init evl_late_init_factories(void)
{
	int ret;

	ret = create_list(late_factories, ARRAY_SIZE(late_factories));
	if (ret)
		return ret;

	evl_control_publish_factory();
	evl_net_publish_factory();

	return 0;
}

int __init evl_factory_complete_lkl_boot(void)
{
	int n, ret;

	if (!evl_lkl_is_ready()) {
		printk(EVL_WARNING
		       "LKL VFS not active; domain /dev/evl nodes unavailable, no host fallback\n");
		evl_factory_stage = EVL_STAGE_SEALED;
		return 0;
	}

	for (n = 0; n < ARRAY_SIZE(early_factories); n++) {
		ret = materialize_factory_and_elements(early_factories[n]);
		if (ret)
			return ret;
	}

	for (n = 0; n < ARRAY_SIZE(late_factories); n++) {
		ret = materialize_factory_and_elements(late_factories[n]);
		if (ret)
			return ret;
	}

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
	evl_host_flush_shells();
	for (n = 0; n < ARRAY_SIZE(late_factories); n++)
		delete_one(late_factories[n]);
}
