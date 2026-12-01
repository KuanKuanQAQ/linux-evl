// SPDX-License-Identifier: GPL-2.0
/*
 * Domain frontend. Clone, open, dup and close identify an element by
 * a binding id stored in the LKL-side file context. The host fd table
 * is not consulted on this path: fd_install goes through
 * evl_lkl_fd_install(). If this frontend cannot be registered, the
 * factory is left without a clone device instead of aliasing a host
 * node of the same name.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/anon_inodes.h>
#include <linux/slab.h>
#include <linux/cred.h>
#include <linux/capability.h>
#include <linux/uaccess.h>
#include <linux/dovetail.h>
#include <evl/assert.h>
#include <evl/control.h>
#include <evl/uaccess.h>
#include <uapi/evl/syscall-abi.h>
#include "factory_internal.h"

static const struct file_operations dummy_fops = {
	.owner = THIS_MODULE,
};

static void evl_lkl_fd_install(unsigned int fd, struct file *filp)
{
	evl_lkl_installs++;
	fd_install(fd, filp);
}

static int evl_lkl_private_fd(struct evl_element *e, int *efd)
{
	const char *name = evl_element_name(e);
	struct file *filp;
	int fd, ret;

	*efd = -1;
	filp = anon_inode_getfile(name ? name : e->factory->name,
				e->factory->fops, NULL, O_RDWR);
	if (IS_ERR(filp))
		return PTR_ERR(filp);

	replace_fops(filp, &dummy_fops);
	ret = evl_bind_file(filp, e, true, true);
	if (ret) {
		filp_close(filp, current->files);
		return ret;
	}

	replace_fops(filp, e->factory->fops);
	fd = get_unused_fd_flags(O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		filp_close(filp, current->files);
		return fd;
	}

	evl_lkl_fd_install(fd, filp);
	*efd = fd;
	e->efd = fd;

	return 0;
}

int evl_lkl_finish(struct evl_element *e, int *efd)
{
	bool pub = evl_element_is_public(e);
	bool core = evl_element_is_core(e);
	int ret;

	*efd = -1;
	ret = evl_commit_element(e);
	if (ret) {
		if (!pub && !core)
			evl_dispose_element(e);
		return ret;
	}

	if (pub || core) {
		ret = evl_host_publish(e);
		if (ret) {
			printk(EVL_WARNING
				"export of %s/%s failed (%d); domain object kept\n",
				e->factory->name,
				evl_element_name(e) ? evl_element_name(e) : "-",
				ret);
		}
	}

	if (!pub && !core && !evl_element_is_owned(e)) {
		ret = evl_lkl_private_fd(e, efd);
		if (ret) {
			evl_dispose_element(e);
			return ret;
		}
	}

	if (e->factory->sample)
		e->factory->sample(e);

	return 0;
}

static void register_owned_element(struct evl_element *e)
{
	struct oob_mm_state *p = dovetail_mm_state();
	unsigned long flags;

	if (EVL_WARN_ON(CORE, !test_bit(EVL_MM_INIT_BIT, &p->flags)))
		return;

	raw_spin_lock_irqsave(&p->lock, flags);
	list_add(&e->owned, &p->elements);
	raw_spin_unlock_irqrestore(&p->lock, flags);
}

int evl_open_element(struct inode *inode, struct file *filp)
{
	struct evl_host_shell *s =
		container_of(inode->i_cdev, struct evl_host_shell, cdev);
	struct evl_element *e;
	int ret;

	if (!s || s->dead || s->is_clone)
		return -ENODEV;

	e = evl_export_element(s->export_id, s->gen);
	if (!e)
		return -ESTALE;
	if (!__evl_get_element(e))
		return -ESTALE;

	ret = evl_bind_file(filp, e, false, true);
	if (ret) {
		evl_put_element(e);
		return ret;
	}

	stream_open(inode, filp);

	return 0;
}
EXPORT_SYMBOL_GPL(evl_open_element);

int evl_release_element(struct inode *inode, struct file *filp)
{
	evl_unbind_file(filp);

	return 0;
}
EXPORT_SYMBOL_GPL(evl_release_element);

static int open_clone_device(struct inode *inode, struct file *filp)
{
	struct evl_host_shell *s =
		container_of(inode->i_cdev, struct evl_host_shell, cdev);

	if (s->fac && s->fac->z) {
		s->fac->z->kuid = inode->i_uid;
		s->fac->z->kgid = inode->i_gid;
	}
	stream_open(inode, filp);

	return 0;
}

static int release_clone_device(struct inode *inode, struct file *filp)
{
	evl_unbind_file(filp);

	return 0;
}

static long ioctl_clone_device(struct file *filp, unsigned int cmd,
			unsigned long arg)
{
	struct evl_host_shell *shell;
	struct evl_element *e;
	struct evl_clone_req req, __user *u_req;
	__u32 val, sstate_offset = -1U;
	const char __user *u_name;
	struct evl_factory *fac;
	void __user *u_attrs;
	int efd = -1;
	int ret;

	if (cmd != EVL_IOC_CLONE)
		return -ENOTTY;

	if (!evl_is_running())
		return -ENXIO;

	if (filp->private_data)
		return -EBUSY;

	shell = container_of(file_inode(filp)->i_cdev,
			struct evl_host_shell, cdev);
	fac = shell->fac;
	if (!fac)
		return -ENODEV;

	ret = evl_factory_clone_status(fac);
	if (ret)
		return ret;
	if (fac->z && !fac->z->domain_ok)
		return -ENODEV;

	u_req = (typeof(u_req))arg;
	if (copy_from_user(&req, u_req, sizeof(req)))
		return -EFAULT;

	u_name = evl_valptr64(req.name_ptr, const char);
	if (req.clone_flags & EVL_CLONE_PUBLIC &&
			(u_name == NULL || req.clone_flags & __EVL_CLONE_OWNED))
		return -EINVAL;

	ret = evl_activate_oob_mm();
	if (ret)
		return ret;

	u_attrs = evl_valptr64(req.attrs_ptr, void);
	e = fac->build(fac, u_name, u_attrs, req.clone_flags, &sstate_offset);
	if (IS_ERR(e))
		return PTR_ERR(e);

	ret = evl_lkl_finish(e, &efd);
	if (ret) {
		if (req.clone_flags & EVL_CLONE_PUBLIC)
			evl_dispose_element(e);
		return ret;
	}

	ret = evl_bind_file(filp, e, false, false);
	if (ret) {
		evl_put_element(e);
		return ret;
	}

	if (evl_element_is_owned(e))
		register_owned_element(e);

	val = e->slot;
	ret = put_user(val, &u_req->eids.minor);
	val = evl_element_fundle(e);
	ret |= put_user(val, &u_req->eids.fundle);
	ret |= put_user(sstate_offset, &u_req->eids.sstate_offset);
	val = efd;
	ret |= put_user(val, &u_req->efd);

	return ret ? -EFAULT : 0;
}

static const struct file_operations clone_fops = {
	.open		= open_clone_device,
	.release	= release_clone_device,
	.unlocked_ioctl	= ioctl_clone_device,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= compat_ptr_ioctl,
#endif
};

int evl_lkl_attach_factory(struct evl_factory *fac, dev_t rdev)
{
	const struct file_operations *fops;
	const char *name;
	bool is_clone;
	int ret;

	if (fac->flags & EVL_FACTORY_SINGLE) {
		name = fac->name;
		fops = fac->fops;
		is_clone = false;
	} else if (fac->flags & EVL_FACTORY_CLONE) {
		name = "clone";
		fops = &clone_fops;
		is_clone = true;
	} else {
		return 0;
	}

	ret = evl_host_add_frontend(fac, rdev, name, is_clone, fops,
				is_clone ? NULL : fac->attrs);
	if (ret) {
		/*
		 * Domain node is absent. Do not create a second host
		 * device under the same name to stand in for it.
		 */
		if (fac->z)
			fac->z->domain_ok = false;
		return 0;
	}

	return 0;
}

void evl_lkl_detach_factory(struct evl_factory *fac)
{
}

int evl_create_core_device(struct evl_element *e, struct evl_factory *fac,
			const char *name)
{
	int efd, ret;

	if (EVL_WARN_ON(CORE, evl_element_is_owned(e)))
		e->clone_flags &= ~__EVL_CLONE_OWNED;

	e->clone_flags |= __EVL_CLONE_CORE;
	if (name) {
		if (strscpy(e->name, name, sizeof(e->name)) < 0)
			return -ENAMETOOLONG;
	}

	ret = evl_lkl_finish(e, &efd);
	if (!ret)
		e->boot_owner = true;

	return ret;
}
EXPORT_SYMBOL_GPL(evl_create_core_device);

void evl_remove_element_device(struct evl_element *e)
{
	evl_export_revoke(e);
	evl_host_retire(e);
}
EXPORT_SYMBOL_GPL(evl_remove_element_device);

bool evl_may_access_factory(struct evl_factory *fac)
{
	const struct cred *cred = current_cred();

	if (!fac->z)
		return capable(CAP_SYS_ADMIN);

	return capable(CAP_SYS_ADMIN) || uid_eq(cred->euid, fac->z->kuid);
}
EXPORT_SYMBOL_GPL(evl_may_access_factory);
