// SPDX-License-Identifier: GPL-2.0
/*
 * Host view of factories: class, device shell, sysfs snapshot.
 * drvdata points at the shell. show() never pins an element.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/bitops.h>
#include <linux/slab.h>
#include <linux/bitmap.h>
#include <linux/sysfs.h>
#include <linux/kdev_t.h>
#include <evl/assert.h>
#include <evl/lkl.h>
#include "factory_internal.h"

static struct class *evl_class;
static struct workqueue_struct *evl_shell_wq;
static dev_t factory_rdev;
static bool host_booted;

static void shell_release(struct device *dev)
{
}

static void shell_drop_work(struct work_struct *work)
{
	struct evl_host_shell *s =
		container_of(work, struct evl_host_shell, drop_work);

	if (s->has_cdev) {
		cdev_del(&s->cdev);
		s->has_cdev = false;
	}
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

static char *element_devnode(const struct device *dev, umode_t *mode,
			kuid_t *uid, kgid_t *gid)
{
	struct evl_host_shell *s = dev_get_drvdata(dev);

	if (s && s->fac && s->fac->z) {
		if (uid)
			*uid = s->fac->z->kuid;
		if (gid)
			*gid = s->fac->z->kgid;
	}

	return kasprintf(GFP_KERNEL, "evl/%s/%s",
			dev->type ? dev->type->name : "evl",
			dev_name(dev));
}

static char *evl_devnode(const struct device *dev, umode_t *mode)
{
	return kasprintf(GFP_KERNEL, "evl/%s", dev_name(dev));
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

	evl_class->devnode = evl_devnode;
	ret = alloc_chrdev_region(&factory_rdev, 0, 16, "evl_factory");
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
	unregister_chrdev_region(factory_rdev, 16);
	class_destroy(evl_class);
	evl_class = NULL;
	destroy_workqueue(evl_shell_wq);
	evl_shell_wq = NULL;
	host_booted = false;
}

dev_t evl_host_factory_rdev(void)
{
	return factory_rdev;
}

static struct evl_host_shell *shell_alloc(struct evl_factory *fac,
					const char *name, bool is_clone)
{
	struct evl_host_shell *s;

	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return NULL;

	s->fac = fac;
	s->is_clone = is_clone;
	strscpy(s->name, name, sizeof(s->name));
	INIT_WORK(&s->drop_work, shell_drop_work);
	s->dev.release = shell_release;

	return s;
}

static int shell_register(struct evl_host_shell *s, dev_t rdev,
			const struct attribute_group **attrs, bool with_cdev,
			const struct file_operations *fops)
{
	struct evl_factory_z *z = s->fac->z;
	int ret;

	s->dev.devt = rdev;
	s->dev.class = z->class;
	s->dev.type = &z->type;
	s->dev.groups = attrs;
	dev_set_drvdata(&s->dev, s);
	ret = dev_set_name(&s->dev, "%s", s->name);
	if (ret)
		return ret;

	if (with_cdev && MAJOR(rdev)) {
		cdev_init(&s->cdev, fops);
		ret = cdev_add(&s->cdev, rdev, 1);
		if (ret)
			return ret;
		s->has_cdev = true;
	}

	ret = device_register(&s->dev);
	if (ret) {
		if (s->has_cdev) {
			cdev_del(&s->cdev);
			s->has_cdev = false;
		}
		return ret;
	}

	s->registered = true;

	return 0;
}

int evl_host_attach_factory(struct evl_factory *fac)
{
	struct evl_factory_z *z = fac->z;
	int ret;

	if (!z)
		return -EINVAL;

	z->type.name = fac->name;
	if (fac->flags & EVL_FACTORY_SINGLE) {
		z->class = evl_class;
		z->type.devnode = NULL;
	} else {
		z->type.devnode = element_devnode;
		z->class = class_create(fac->name);
		if (IS_ERR(z->class))
			return PTR_ERR(z->class);
		if (fac->nrdev) {
			ret = alloc_chrdev_region(&z->sub_rdev, 0, fac->nrdev,
						fac->name);
			if (ret) {
				class_destroy(z->class);
				z->class = NULL;
				return ret;
			}
		}
	}

	return 0;
}

void evl_host_detach_factory(struct evl_factory *fac)
{
	struct evl_factory_z *z = fac->z;

	if (!z)
		return;

	if (z->single_shell) {
		schedule_work(&z->single_shell->drop_work);
		flush_work(&z->single_shell->drop_work);
		z->single_shell = NULL;
	}
	if (z->clone_shell) {
		schedule_work(&z->clone_shell->drop_work);
		flush_work(&z->clone_shell->drop_work);
		z->clone_shell = NULL;
	}
	if (!(fac->flags & EVL_FACTORY_SINGLE) && z->class) {
		if (fac->nrdev && MAJOR(z->sub_rdev))
			unregister_chrdev_region(z->sub_rdev, fac->nrdev);
		class_destroy(z->class);
		z->class = NULL;
	}
}

static int alloc_host_minor(struct evl_factory *fac)
{
	struct evl_factory_z *z = fac->z;
	unsigned int minor;

	if (!z->host_minor)
		return -EINVAL;

	do {
		minor = find_first_zero_bit(z->host_minor, fac->nrdev);
		if (minor >= fac->nrdev)
			return -EAGAIN;
	} while (test_and_set_bit(minor, z->host_minor));

	return minor;
}

int evl_host_publish(struct evl_element *e)
{
	struct evl_factory *fac = e->factory;
	struct evl_factory_z *z = fac->z;
	struct evl_host_shell *s;
	const struct attribute_group **attrs;
	bool openable;
	dev_t rdev = 0;
	u32 id;
	int minor, ret;

	if (!z)
		return -EINVAL;

	/* Private, not core: no host directory, class link, or uevent. */
	if (!evl_element_is_public(e) && !evl_element_is_core(e))
		return 0;

	id = evl_export_alloc(e);
	if (!id)
		return -ENOSPC;

	s = shell_alloc(fac, e->name[0] ? e->name : fac->name, false);
	if (!s)
		return -ENOMEM;

	s->export_id = id;
	s->gen = 1;
	openable = evl_element_is_public(e);
	attrs = fac->attrs;

	if (openable) {
		minor = alloc_host_minor(fac);
		if (minor < 0) {
			kfree(s);
			return minor;
		}
		rdev = MKDEV(MAJOR(z->sub_rdev), minor);
	}

	ret = shell_register(s, rdev, attrs, openable, fac->fops);
	if (ret) {
		kfree(s);
		return ret;
	}

	evl_export_attach_shell(id, s);

	return 0;
}

int evl_host_add_frontend(struct evl_factory *fac, dev_t rdev,
		const char *name, bool is_clone,
		const struct file_operations *fops,
		const struct attribute_group **attrs)
{
	struct evl_factory_z *z = fac->z;
	struct evl_host_shell *s;
	u32 id = 0;
	int ret;

	if (fac->flags & EVL_FACTORY_SINGLE) {
		id = evl_export_alloc(NULL);
		if (!id)
			return -ENOSPC;
		z->export_id = id;
	}

	s = shell_alloc(fac, name, is_clone);
	if (!s)
		return -ENOMEM;

	if (id) {
		s->export_id = id;
		s->gen = 1;
		evl_export_attach_shell(id, s);
	}

	/* Clone nodes carry no instance attribute group. */
	ret = shell_register(s, rdev, is_clone ? NULL : attrs, true, fops);
	if (ret) {
		z->domain_ok = false;
		if (id)
			evl_export_attach_shell(id, NULL);
		kfree(s);
		printk(EVL_WARNING
			"%s: domain frontend failed (%d); no host clone fallback\n",
			fac->name, ret);
		return ret;
	}

	if (is_clone)
		z->clone_shell = s;
	else
		z->single_shell = s;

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
