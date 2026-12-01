// SPDX-License-Identifier: GPL-2.0
/*
 * Host view of factories: sysfs-only device shells and seqlock text snapshots.
 *
 * Host shells carry NO devt and NO cdev so devtmpfs never creates writable
 * /dev/evl nodes; host /dev/evl is served exclusively by the read-only
 * evl_rofs mirror filesystem (factory_rofs.c).
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <evl/assert.h>
#include <evl/lkl.h>
#include "factory_internal.h"

static struct class *evl_class;
static struct workqueue_struct *evl_shell_wq;
static bool host_booted;

static void shell_release(struct device *dev)
{
}

static void shell_drop_work(struct work_struct *work)
{
	struct evl_host_shell *s =
		container_of(work, struct evl_host_shell, drop_work);

	if (s->registered) {
		s->registered = false;
		device_unregister(&s->dev);
	}
	kfree_rcu(s, rcu);
}

static void shell_retire_call(const struct evl_notify_event *ev)
{
	struct evl_host_shell *s = ev->cookie;

	if (!s)
		return;

	s->dead = true;
	evl_host_retire_posts++;
	queue_work(evl_shell_wq, &s->drop_work);
}

int evl_host_boot_start(void)
{
	int ret;

	evl_shell_wq = alloc_workqueue("evl_shell", WQ_UNBOUND, 1);
	if (!evl_shell_wq)
		return -ENOMEM;

	evl_class = class_create("evl");
	if (IS_ERR(evl_class)) {
		destroy_workqueue(evl_shell_wq);
		evl_shell_wq = NULL;
		return PTR_ERR(evl_class);
	}

	ret = evl_rofs_init();
	if (ret) {
		class_destroy(evl_class);
		evl_class = NULL;
		destroy_workqueue(evl_shell_wq);
		evl_shell_wq = NULL;
		return ret;
	}

	host_booted = true;

	return 0;
}

void evl_host_flush_shells(void)
{
	if (evl_shell_wq)
		flush_workqueue(evl_shell_wq);
}

void evl_host_boot_stop(void)
{
	if (!host_booted)
		return;

	evl_host_flush_shells();
	evl_rofs_cleanup();
	class_destroy(evl_class);
	evl_class = NULL;
	destroy_workqueue(evl_shell_wq);
	evl_shell_wq = NULL;
	host_booted = false;
}

static struct evl_host_shell *shell_alloc(struct evl_factory *fac,
					  const char *name)
{
	struct evl_host_shell *s;

	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return NULL;

	s->fac = fac;
	strscpy(s->name, name, sizeof(s->name));
	INIT_WORK(&s->drop_work, shell_drop_work);
	s->dev.release = shell_release;

	return s;
}

static int shell_register(struct evl_host_shell *s,
			  const struct attribute_group **attrs)
{
	struct evl_factory_z *z = s->fac->z;
	int ret;

	/* Zero devt: sysfs-only snapshot shell, never creates a devtmpfs cdev. */
	s->dev.devt = 0;
	s->dev.class = z->class;
	s->dev.type = &z->type;
	s->dev.groups = attrs;
	dev_set_drvdata(&s->dev, s);
	ret = dev_set_name(&s->dev, "%s", s->name);
	if (ret)
		return ret;

	ret = device_register(&s->dev);
	if (ret)
		return ret;

	s->registered = true;

	return 0;
}

int evl_host_attach_factory(struct evl_factory *fac)
{
	struct evl_factory_z *z = fac->z;

	if (!z)
		return -EINVAL;

	z->type.name = fac->name;
	z->type.devnode = NULL;
	if (fac->flags & EVL_FACTORY_SINGLE) {
		z->class = evl_class;
	} else {
		z->class = class_create(fac->name);
		if (IS_ERR(z->class))
			return PTR_ERR(z->class);
	}

	return 0;
}

void evl_host_detach_factory(struct evl_factory *fac)
{
	struct evl_factory_z *z = fac->z;

	if (!z)
		return;

	if (z->single_shell) {
		queue_work(evl_shell_wq, &z->single_shell->drop_work);
		flush_work(&z->single_shell->drop_work);
		z->single_shell = NULL;
	}
	if (!(fac->flags & EVL_FACTORY_SINGLE) && z->class) {
		class_destroy(z->class);
		z->class = NULL;
	}
}

int evl_host_add_single_shell(struct evl_factory *fac,
			      const struct attribute_group **attrs)
{
	struct evl_factory_z *z = fac->z;
	struct evl_host_shell *s;
	u32 id;
	int ret;

	if (!z || !(fac->flags & EVL_FACTORY_SINGLE))
		return 0;

	id = evl_export_alloc(NULL);
	if (!id)
		return -ENOSPC;
	z->export_id = id;

	s = shell_alloc(fac, fac->name);
	if (!s)
		return -ENOMEM;

	s->export_id = id;
	s->gen = 1;
	evl_export_attach_shell(id, s);

	ret = shell_register(s, attrs);
	if (ret) {
		evl_export_attach_shell(id, NULL);
		kfree(s);
		return ret;
	}

	z->single_shell = s;
	return 0;
}

int evl_host_publish(struct evl_element *e)
{
	struct evl_factory *fac = e->factory;
	struct evl_factory_z *z = fac->z;
	struct evl_host_shell *s;
	u32 id;
	int ret;

	if (!z)
		return -EINVAL;

	/* Private, not core: no host sysfs directory, class link, or uevent. */
	if (!evl_element_is_public(e) && !evl_element_is_core(e))
		return 0;

	id = evl_export_alloc(e);
	if (!id)
		return -ENOSPC;

	s = shell_alloc(fac, e->name[0] ? e->name : fac->name);
	if (!s)
		return -ENOMEM;

	s->export_id = id;
	s->gen = 1;

	ret = shell_register(s, fac->attrs);
	if (ret) {
		kfree(s);
		return ret;
	}

	evl_export_attach_shell(id, s);

	return 0;
}

void evl_host_retire(struct evl_element *e)
{
	struct evl_export *x;
	struct evl_host_shell *s;

	if (!e || !e->export_id)
		return;

	x = evl_export_slot(e->export_id);
	if (!x)
		return;

	s = xchg(&x->shell, NULL);
	if (!s)
		return;

	evl_init_inband_call(&x->retire_call, shell_retire_call, s, 0);
	evl_set_inband_notify_oneshot(&x->retire_call);
	evl_inband_notify_post(&x->retire_call);
}

ssize_t evl_host_show(struct device *dev, unsigned int field, char *buf)
{
	struct evl_host_shell *s = dev_get_drvdata(dev);
	char tmp[EVL_EXPORT_TEXT];
	int ret;

	if (!s || s->dead)
		return -ENODEV;

	ret = evl_export_copy(s->export_id, s->gen, field, tmp, sizeof(tmp));
	if (ret)
		return ret;

	return sysfs_emit(buf, "%s", tmp);
}
EXPORT_SYMBOL_GPL(evl_host_show);
