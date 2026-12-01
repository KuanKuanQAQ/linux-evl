// SPDX-License-Identifier: GPL-2.0
/*
 * Trusted factory ledger: slots, names, pins, exports, reclaim.
 * Host devices and domain fds live in factory_linux.c / factory_lkl.c.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/bitmap.h>
#include <linux/uaccess.h>
#include <linux/kthread.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/dovetail.h>
#include <evl/assert.h>
#include <evl/lkl.h>
#include <evl/inband_notify.h>
#include "factory_internal.h"

enum evl_factory_stage evl_factory_stage = EVL_STAGE_PREPARING;
unsigned int evl_lkl_installs;
unsigned int evl_host_retire_posts;
unsigned int evl_host_retire_waited;
bool evl_reclaim_force;

static struct evl_export exports[EVL_EXPORTS];
static DEFINE_RAW_SPINLOCK(export_lock);

struct evl_binding {
	u32 gen;
	u32 obj_gen;
	struct evl_element *element;
	bool live;
};

static struct evl_binding bindings[EVL_BIND_MAX];
static DEFINE_RAW_SPINLOCK(bind_lock);

static DEFINE_RAW_SPINLOCK(reclaim_lock);
static LIST_HEAD(reclaim_list);
static DECLARE_WAIT_QUEUE_HEAD(reclaim_wait);
static struct evl_inband_notify reclaim_wake;
static struct task_struct *reclaim_thread;

static bool name_taken(struct evl_factory_z *z, struct evl_element *self,
			const char *name)
{
	unsigned int i;

	if (!name[0] || !z->slot)
		return false;

	for (i = 0; i < self->factory->nrdev; i++) {
		struct evl_element *n = z->slot[i];

		if (!n || n == self)
			continue;
		if (n->state == EVL_ELEM_PREP)
			continue;
		if (!lkl_evl_strcmp(n->name, name))
			return true;
	}

	return false;
}

int evl_factory_z_setup(struct evl_factory *fac)
{
	struct evl_factory_z *z;
	unsigned int i;

	z = kzalloc(sizeof(*z), GFP_KERNEL);
	if (!z)
		return -ENOMEM;

	raw_spin_lock_init(&z->lock);
	z->kuid = GLOBAL_ROOT_UID;
	z->kgid = GLOBAL_ROOT_GID;
	z->domain_ok = false;
	z->prebuilt = evl_factory_stage == EVL_STAGE_PREPARING;
	z->lkl_minor = -1;
	z->lkl_node_id = 0;
	z->rofs_id = 0;

	if (fac->nrdev) {
		z->slot_map = bitmap_zalloc(fac->nrdev, GFP_KERNEL);
		z->slot = kcalloc(fac->nrdev, sizeof(*z->slot), GFP_KERNEL);
		z->gen = kcalloc(fac->nrdev, sizeof(*z->gen), GFP_KERNEL);
		if (!z->slot_map || !z->slot || !z->gen) {
			bitmap_free(z->slot_map);
			kfree(z->slot);
			kfree(z->gen);
			kfree(z);
			return -ENOMEM;
		}
		for (i = 0; i < fac->nrdev; i++)
			z->gen[i] = 1;
	}

	fac->z = z;

	return 0;
}

void evl_factory_z_free(struct evl_factory *fac)
{
	struct evl_factory_z *z = fac->z;

	if (!z)
		return;

	bitmap_free(z->slot_map);
	kfree(z->slot);
	kfree(z->gen);
	kfree(z);
	fac->z = NULL;
}

static int alloc_slot(struct evl_factory *fac)
{
	struct evl_factory_z *z = fac->z;
	unsigned int slot;

	if (!z || !fac->nrdev)
		return -EINVAL;

	do {
		slot = lkl_evl_find_first_zero_bit(z->slot_map, fac->nrdev);
		if (slot >= fac->nrdev)
			return -EAGAIN;
	} while (test_and_set_bit(slot, z->slot_map));

	return slot;
}

int evl_init_element(struct evl_element *e, struct evl_factory *fac,
		int clone_flags)
{
	int slot;

	if (!fac->z)
		return -ENXIO;

	slot = alloc_slot(fac);
	if (slot < 0) {
		printk_ratelimited(EVL_WARNING "out of %ss\n", fac->name);
		return slot;
	}

	if (clone_flags & EVL_CLONE_PUBLIC)
		clone_flags |= EVL_CLONE_SHAREABLE;

	memset(e, 0, sizeof(*e));
	e->factory = fac;
	e->slot = slot;
	e->gen = fac->z->gen[slot];
	e->clone_flags = clone_flags;
	e->efd = -1;
	e->lkl_minor = -1;
	e->lkl_node_id = 0;
	e->rofs_id = 0;
	e->state = EVL_ELEM_PREP;
	e->slot_held = true;
	evl_init_map_node(&e->ns_node);
	INIT_LIST_HEAD(&e->owned);
	INIT_LIST_HEAD(&e->reclaim);
	fac->z->slot[slot] = e;

	return 0;
}
EXPORT_SYMBOL_GPL(evl_init_element);

int evl_init_user_element(struct evl_element *e, struct evl_factory *fac,
			const char __user *u_name, int clone_flags)
{
	int ret;

	ret = evl_init_element(e, fac, clone_flags);
	if (ret)
		return ret;

	if (u_name) {
		ret = strncpy_from_user(e->name, u_name, sizeof(e->name));
		if (ret < 0) {
			evl_destroy_element(e);
			return ret;
		}
		if (ret >= (int)sizeof(e->name)) {
			evl_destroy_element(e);
			return -ENAMETOOLONG;
		}
	} else {
		scnprintf(e->name, sizeof(e->name), "%s%%%u",
			fac->name, e->slot);
	}

	return 0;
}
EXPORT_SYMBOL_GPL(evl_init_user_element);

void evl_destroy_element(struct evl_element *e)
{
	struct evl_factory_z *z;
	unsigned long flags;

	if (!e || !e->factory || !e->slot_held)
		return;

	z = e->factory->z;
	if (!z)
		return;

	raw_spin_lock_irqsave(&z->lock, flags);
	if (z->slot && z->slot[e->slot] == e)
		z->slot[e->slot] = NULL;
	if (z->gen) {
		z->gen[e->slot]++;
		if (z->gen[e->slot] == 0)
			z->gen[e->slot] = 1;
	}
	clear_bit(e->slot, z->slot_map);
	e->slot_held = false;
	raw_spin_unlock_irqrestore(&z->lock, flags);
}
EXPORT_SYMBOL_GPL(evl_destroy_element);

int evl_commit_element(struct evl_element *e)
{
	struct evl_factory_z *z = e->factory->z;
	unsigned long flags;
	int ret = 0;

	if (!z)
		return -ENXIO;
	if (e->state != EVL_ELEM_PREP)
		return -EINVAL;

	raw_spin_lock_irqsave(&z->lock, flags);
	if (name_taken(z, e, e->name)) {
		ret = -EEXIST;
	} else {
		e->state = EVL_ELEM_LIVE;
		z->slot[e->slot] = e;
	}
	raw_spin_unlock_irqrestore(&z->lock, flags);

	return ret;
}

struct evl_element *evl_lookup_element_slot(struct evl_factory *fac,
					    u32 slot, u32 gen)
{
	struct evl_factory_z *z;
	struct evl_element *e = NULL;
	unsigned long flags;

	if (!fac || !fac->z || slot >= fac->nrdev)
		return NULL;

	z = fac->z;
	raw_spin_lock_irqsave(&z->lock, flags);
	if (z->slot && z->slot[slot]) {
		struct evl_element *cand = z->slot[slot];

		if (cand->gen == gen && cand->state == EVL_ELEM_LIVE &&
		    __evl_get_element(cand))
			e = cand;
	}
	raw_spin_unlock_irqrestore(&z->lock, flags);

	return e;
}

static struct evl_export *export_of(u32 id)
{
	if (!id || id >= EVL_EXPORTS)
		return NULL;

	return &exports[id];
}

static u32 export_alloc(struct evl_element *e)
{
	u32 id;
	unsigned long flags;

	raw_spin_lock_irqsave(&export_lock, flags);
	for (id = 1; id < EVL_EXPORTS; id++) {
		if (!exports[id].live) {
			memset(&exports[id], 0, sizeof(exports[id]));
			exports[id].live = true;
			exports[id].gen = 1;
			exports[id].element = e;
			break;
		}
	}
	raw_spin_unlock_irqrestore(&export_lock, flags);

	return id < EVL_EXPORTS ? id : 0;
}

u32 evl_export_alloc(struct evl_element *e)
{
	u32 id = export_alloc(e);

	if (e && id)
		e->export_id = id;

	return id;
}

struct evl_export *evl_export_slot(u32 id)
{
	return export_of(id);
}

void evl_export_attach_shell(u32 id, struct evl_host_shell *shell)
{
	struct evl_export *x = export_of(id);

	if (x && x->live)
		x->shell = shell;
}

static void snap_publish(struct evl_export_snap *snap, unsigned int field,
			const char *text)
{
	u32 seq;

	if (field >= EVL_EXPORT_FIELDS)
		return;

	seq = READ_ONCE(snap->seq);
	if (seq & 1)
		seq++;
	WRITE_ONCE(snap->seq, seq + 1); /* odd: write in progress */
	smp_wmb();
	strscpy(snap->text[field], text, EVL_EXPORT_TEXT);
	snap->valid |= BIT(field);
	smp_wmb();
	WRITE_ONCE(snap->seq, seq + 2); /* even: stable */
}

static int snap_copy(struct evl_export_snap *snap, unsigned int field,
		char *dst, size_t dstlen)
{
	char tmp[EVL_EXPORT_TEXT];
	u32 valid;
	int tries;

	if (field >= EVL_EXPORT_FIELDS)
		return -EINVAL;

	for (tries = 0; tries < 8; tries++) {
		u32 a, b;

		a = READ_ONCE(snap->seq);
		if (a & 1)
			continue;
		smp_rmb();
		strscpy(tmp, snap->text[field], sizeof(tmp));
		valid = snap->valid;
		smp_rmb();
		b = READ_ONCE(snap->seq);
		if (a == b && !(b & 1)) {
			if (!(valid & BIT(field)) || !tmp[0])
				return -EAGAIN;
			strscpy(dst, tmp, dstlen);
			return 0;
		}
	}

	return -EAGAIN;
}

static int evl_export_publish_id(u32 id, unsigned int field, const char *text)
{
	struct evl_export *x = export_of(id);
	unsigned long flags;

	if (!x || !x->live || !text)
		return -EINVAL;

	raw_spin_lock_irqsave(&export_lock, flags);
	snap_publish(&x->snap, field, text);
	raw_spin_unlock_irqrestore(&export_lock, flags);

	return 0;
}

int evl_export_publish(struct evl_element *e, unsigned int field,
		const char *text)
{
	if (!e || !e->export_id)
		return -ENOENT;

	return evl_export_publish_id(e->export_id, field, text);
}
EXPORT_SYMBOL_GPL(evl_export_publish);

int evl_factory_publish(struct evl_factory *fac, unsigned int field,
		const char *text)
{
	if (!fac || !fac->z || !fac->z->export_id)
		return -ENOENT;

	return evl_export_publish_id(fac->z->export_id, field, text);
}
EXPORT_SYMBOL_GPL(evl_factory_publish);

int evl_export_copy(u32 id, u32 gen, unsigned int field,
		char *dst, size_t dstlen)
{
	struct evl_export *x = export_of(id);

	if (!x || !x->live)
		return -ENODEV;
	if (READ_ONCE(x->hidden))
		return -EIO;
	if (READ_ONCE(x->gen) != gen)
		return -ENODEV;

	return snap_copy(&x->snap, field, dst, dstlen);
}

void evl_export_revoke(struct evl_element *e)
{
	struct evl_export *x;

	if (!e || !e->export_id)
		return;

	x = export_of(e->export_id);
	if (!x || !x->live)
		return;

	{
		u32 g = READ_ONCE(x->gen) + 1;

		if (!g)
			g = 1;
		WRITE_ONCE(x->gen, g);
	}
	WRITE_ONCE(x->hidden, true);
}

void evl_export_hide(struct evl_element *e)
{
	struct evl_export *x;

	if (!e || !e->export_id)
		return;

	x = export_of(e->export_id);
	if (x && x->live)
		x->hidden = true;
}

void evl_hide_element(struct evl_element *e)
{
	evl_export_hide(e);
}
EXPORT_SYMBOL_GPL(evl_hide_element);

struct evl_element *evl_export_element(u32 export_id, u32 gen)
{
	struct evl_export *x = export_of(export_id);
	struct evl_element *e = NULL;
	unsigned long flags;

	if (!x)
		return NULL;

	raw_spin_lock_irqsave(&export_lock, flags);
	if (x->live && !x->hidden && x->gen == gen &&
	    x->element && x->element->state == EVL_ELEM_LIVE &&
	    __evl_get_element(x->element))
		e = x->element;
	raw_spin_unlock_irqrestore(&export_lock, flags);

	return e;
}

static void reclaim_enqueue(struct evl_element *e)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&reclaim_lock, flags);
	if (list_empty(&e->reclaim))
		list_add_tail(&e->reclaim, &reclaim_list);
	raw_spin_unlock_irqrestore(&reclaim_lock, flags);
	evl_inband_notify_post(&reclaim_wake);
}

static void reclaim_body(struct evl_element *e)
{
	/*
	 * Retire LKL /dev/evl node and read-only host mirror synchronously,
	 * post async sysfs shell teardown, then run trusted dispose().
	 */
	evl_lkl_retire_element(e);
	evl_host_retire(e);
	if (e->factory && e->factory->dispose)
		e->factory->dispose(e);
	else
		evl_destroy_element(e);
}

static bool reclaim_async(void)
{
	return evl_reclaim_force || running_oob() || hard_irqs_disabled() ||
		current_work();
}

void evl_dispose_element(struct evl_element *e)
{
	if (!e || cmpxchg(&e->disposed, 0, 1))
		return;

	e->state = EVL_ELEM_RETIRED;
	evl_export_revoke(e);

	if (reclaim_async()) {
		reclaim_enqueue(e);
		return;
	}

	reclaim_body(e);
}

void __evl_put_element(struct evl_element *e)
{
	evl_dispose_element(e);
}
EXPORT_SYMBOL_GPL(__evl_put_element);

static int reclaimer(void *arg)
{
	LIST_HEAD(list);

	for (;;) {
		struct evl_element *e, *n;
		unsigned long flags;

		raw_spin_lock_irqsave(&reclaim_lock, flags);
		if (list_empty(&reclaim_list)) {
			raw_spin_unlock_irqrestore(&reclaim_lock, flags);
			if (kthread_should_stop())
				break;
			wait_event_freezable(reclaim_wait,
				kthread_should_stop() ||
				!list_empty(&reclaim_list));
			continue;
		}
		list_splice_init(&reclaim_list, &list);
		raw_spin_unlock_irqrestore(&reclaim_lock, flags);

		list_for_each_entry_safe(e, n, &list, reclaim) {
			list_del_init(&e->reclaim);
			reclaim_body(e);
		}
	}

	return 0;
}

int evl_reclaim_start(void)
{
	struct task_struct *p;

	evl_init_inband_notify(&reclaim_wake, EVL_NOTIFY_WAKE_UP, 0,
			&reclaim_wait);
	p = kthread_run(reclaimer, NULL, "evl_reclaim");
	if (IS_ERR(p))
		return PTR_ERR(p);

	reclaim_thread = p;

	return 0;
}

void evl_reclaim_stop(void)
{
	if (reclaim_thread) {
		kthread_stop(reclaim_thread);
		reclaim_thread = NULL;
	}
}

int evl_factory_clone_status(struct evl_factory *fac, bool from_lkl)
{
	if (evl_factory_stage == EVL_STAGE_STOPPING)
		return -ESHUTDOWN;
	if (!from_lkl)
		return -EROFS;
	if (!fac || !fac->z || !fac->z->domain_ok)
		return -ENODEV;

	return 0;
}

struct evl_element *evl_resolve_binding(struct evl_file_binding *b)
{
	struct evl_binding *bn;
	unsigned long flags;
	struct evl_element *e = NULL;

	if (!b || !b->bind_id || b->bind_id > EVL_BIND_MAX)
		return NULL;

	raw_spin_lock_irqsave(&bind_lock, flags);
	bn = &bindings[b->bind_id - 1];
	if (bn->live && bn->gen == b->bind_gen && bn->element &&
			bn->element->gen == bn->obj_gen &&
			bn->element->state == EVL_ELEM_LIVE)
		e = bn->element;
	raw_spin_unlock_irqrestore(&bind_lock, flags);

	return e;
}

int evl_bind_file(struct file *filp, struct evl_element *e,
		bool get_ref, bool with_efile)
{
	struct evl_file_binding *fb;
	unsigned long flags;
	unsigned int i;
	int slot = -1;
	int ret;

	if (get_ref && !__evl_get_element(e))
		return -ESTALE;
	if (e->state != EVL_ELEM_LIVE && e->state != EVL_ELEM_PREP) {
		if (get_ref)
			evl_put_element(e);
		return -ENODEV;
	}

	fb = evl_lkl_zalloc(sizeof(*fb));
	if (fb) {
		fb->from_lkl_heap = true;
	} else {
		/* Never spill trusted bindings into host slab once sealed. */
		if (evl_factory_stage != EVL_STAGE_PREPARING) {
			if (get_ref)
				evl_put_element(e);
			return -ENOMEM;
		}
		fb = kzalloc(sizeof(*fb), GFP_KERNEL);
		if (!fb) {
			if (get_ref)
				evl_put_element(e);
			return -ENOMEM;
		}
	}

	if (with_efile) {
		ret = evl_open_file(&fb->efile, filp);
		if (ret) {
			if (fb->from_lkl_heap)
				evl_lkl_free(fb);
			else
				kfree(fb);
			if (get_ref)
				evl_put_element(e);
			return ret;
		}
		fb->has_efile = true;
	}

	raw_spin_lock_irqsave(&bind_lock, flags);
	for (i = 0; i < EVL_BIND_MAX; i++) {
		if (!bindings[i].live) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		raw_spin_unlock_irqrestore(&bind_lock, flags);
		if (with_efile)
			evl_release_file(&fb->efile);
		if (fb->from_lkl_heap)
			evl_lkl_free(fb);
		else
			kfree(fb);
		if (get_ref)
			evl_put_element(e);
		return -ENOSPC;
	}

	bindings[slot].gen++;
	if (bindings[slot].gen == 0)
		bindings[slot].gen = 1;
	bindings[slot].obj_gen = e->gen;
	bindings[slot].element = e;
	bindings[slot].live = true;
	fb->bind_id = slot + 1;
	fb->bind_gen = bindings[slot].gen;
	raw_spin_unlock_irqrestore(&bind_lock, flags);

	filp->private_data = fb;

	return 0;
}

void evl_unbind_file(struct file *filp)
{
	struct evl_file_binding *fb = filp->private_data;
	struct evl_element *e = NULL;
	unsigned long flags;

	if (!fb)
		return;

	if (fb->has_efile)
		evl_release_file(&fb->efile);

	if (fb->bind_id && fb->bind_id <= EVL_BIND_MAX) {
		raw_spin_lock_irqsave(&bind_lock, flags);
		if (bindings[fb->bind_id - 1].gen == fb->bind_gen) {
			e = bindings[fb->bind_id - 1].element;
			bindings[fb->bind_id - 1].element = NULL;
			bindings[fb->bind_id - 1].live = false;
		}
		raw_spin_unlock_irqrestore(&bind_lock, flags);
	}

	filp->private_data = NULL;
	if (fb->from_lkl_heap)
		evl_lkl_free(fb);
	else
		kfree(fb);
	if (e)
		evl_put_element(e);
}

int evl_bind_embedded(struct evl_file_binding *fb, struct evl_element *e,
		      bool get_ref)
{
	unsigned long flags;
	unsigned int i;
	int slot = -1;

	memset(fb, 0, sizeof(*fb));

	if (get_ref && !__evl_get_element(e))
		return -ESTALE;
	if (e->state != EVL_ELEM_LIVE) {
		if (get_ref)
			evl_put_element(e);
		return -ENODEV;
	}

	raw_spin_lock_irqsave(&bind_lock, flags);
	for (i = 0; i < EVL_BIND_MAX; i++) {
		if (!bindings[i].live) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		raw_spin_unlock_irqrestore(&bind_lock, flags);
		if (get_ref)
			evl_put_element(e);
		return -ENOSPC;
	}

	bindings[slot].gen++;
	if (bindings[slot].gen == 0)
		bindings[slot].gen = 1;
	bindings[slot].obj_gen = e->gen;
	bindings[slot].element = e;
	bindings[slot].live = true;
	fb->bind_id = slot + 1;
	fb->bind_gen = bindings[slot].gen;
	raw_spin_unlock_irqrestore(&bind_lock, flags);

	return 0;
}

void evl_unbind_embedded(struct evl_file_binding *fb)
{
	struct evl_element *e = NULL;
	unsigned long flags;

	if (!fb || !fb->bind_id || fb->bind_id > EVL_BIND_MAX)
		return;

	raw_spin_lock_irqsave(&bind_lock, flags);
	if (bindings[fb->bind_id - 1].gen == fb->bind_gen) {
		e = bindings[fb->bind_id - 1].element;
		bindings[fb->bind_id - 1].element = NULL;
		bindings[fb->bind_id - 1].live = false;
	}
	raw_spin_unlock_irqrestore(&bind_lock, flags);

	fb->bind_id = 0;
	fb->bind_gen = 0;
	if (e)
		evl_put_element(e);
}

int evl_factory_snap_selftest(void)
{
	struct evl_export_snap *snap;
	char dst[EVL_EXPORT_TEXT];
	int ret;

	snap = kzalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;

	strscpy(dst, "old\n", sizeof(dst));
	WRITE_ONCE(snap->seq, 1); /* torn: odd, no stable sample */
	ret = snap_copy(snap, 0, dst, sizeof(dst));
	if (ret != -EAGAIN || strcmp(dst, "old\n")) {
		ret = -EINVAL;
		goto out;
	}

	snap_publish(snap, 0, "abi\n");
	ret = snap_copy(snap, 0, dst, sizeof(dst));
	if (ret || strcmp(dst, "abi\n")) {
		ret = -EINVAL;
		goto out;
	}

	ret = 0;
out:
	kfree(snap);
	return ret;
}
