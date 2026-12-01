/*
 * SPDX-License-Identifier: GPL-2.0
 *
 * Copyright (C) 2018 Philippe Gerum  <rpm@xenomai.org>
 */

#ifndef _EVL_FACTORY_H
#define _EVL_FACTORY_H

#include <linux/device.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/bits.h>
#include <linux/list.h>
#include <linux/rcupdate.h>
#include <evl/inband_notify.h>
#include <linux/mutex.h>
#include <linux/hashtable.h>
#include <linux/refcount.h>
#include <evl/assert.h>
#include <evl/file.h>
#include <evl/namespace.h>
#include <uapi/evl/factory-abi.h>

#define fundle_of(__obj)	((__obj)->element.ns_node.fundle)

struct evl_element;

#define EVL_FACTORY_CLONE	BIT(0)
#define EVL_FACTORY_SINGLE	BIT(1)

#define EVL_DEVHASH_BITS	8

struct evl_factory_z;

/* Per-export snapshot slots. Meaning depends on the factory. */
#define EVL_XF_STATE		0
#define EVL_XF_ABI		1
#define EVL_XF_CPUS		2
#define EVL_XF_QUOTA		3
#define EVL_XF_TP		4
#define EVL_XF_GRAVITY		0
#define EVL_XF_SCHED		1
#define EVL_XF_TIMEOUT		2
#define EVL_XF_STATS		3
#define EVL_XF_OBSERVABLE	4
#define EVL_XF_RINGS		0
#define EVL_XF_VLANS		0
#define EVL_XF_SOLICIT		1

#define EVL_ELEMENT_NAME_MAX	64
#define EVL_EXPORT_TEXT		256

struct evl_factory {
	const char *name;
	const struct file_operations *fops;
	unsigned int nrdev;
	struct evl_element *(*build)(struct evl_factory *fac,
				const char __user *u_name,
				void __user *u_attrs,
				int clone_flags,
				u32 *state_offp);
	void (*dispose)(struct evl_element *e);
	void (*sample)(struct evl_element *e);
	const struct attribute_group **attrs;
	int flags;
	struct evl_factory_z *z;
};

enum evl_elem_state {
	EVL_ELEM_PREP = 0,
	EVL_ELEM_LIVE,
	EVL_ELEM_RETIRED,
};

struct evl_element {
	struct evl_factory *factory;
	u32 slot;
	u32 gen;
	int clone_flags;
	char name[EVL_ELEMENT_NAME_MAX];
	int efd;
	int lkl_minor;
	u32 lkl_node_id;
	u32 rofs_id;
	struct evl_scope *scope;
	struct evl_map_node ns_node;
	struct list_head owned;	/* process-exit list, Z linkage */
	struct list_head reclaim;
	u32 export_id;
	int state;
	int disposed;
	bool boot_owner;
	bool slot_held;
};

static inline const char *
evl_element_name(struct evl_element *e)
{
	if (e->name[0])
		return e->name;

	return NULL;
}

static inline struct evl_scope *
evl_element_scope(struct evl_element *e)
{
	return e->scope;
}

static inline fundle_t evl_element_fundle(struct evl_element *e)
{
	return e->ns_node.fundle;
}

int evl_init_element(struct evl_element *e,
		struct evl_factory *fac,
		int clone_flags);

int evl_init_user_element(struct evl_element *e,
			struct evl_factory *fac,
			const char __user *u_name,
			int clone_flags);

void evl_destroy_element(struct evl_element *e);

static inline bool __evl_get_element(struct evl_element *e)
{
	return evl_ref_map_node(&e->ns_node);
}

static inline void evl_get_element(struct evl_element *e)
{
	int ret = !__evl_get_element(e);
	EVL_WARN_ON(CORE, ret);
}

struct evl_element *evl_resolve_binding(struct evl_file_binding *b);

#define element_of(__filp, __type)					\
	({								\
		struct evl_file_binding *__fbind = (__filp)->private_data; \
		struct evl_element *__e = evl_resolve_binding(__fbind); \
		container_of(__e, __type, element);			\
	})

/* Mark the export hidden. Does not drop a reference. */
void evl_hide_element(struct evl_element *e);

int evl_factory_clone_status(struct evl_factory *fac, bool from_lkl);

ssize_t evl_host_show(struct device *dev, unsigned int field, char *buf);

int evl_export_publish(struct evl_element *e, unsigned int field,
		const char *text);

int evl_factory_publish(struct evl_factory *fac, unsigned int field,
		const char *text);

static inline bool evl_element_is_public(struct evl_element *e)
{
	return !!(e->clone_flags & EVL_CLONE_PUBLIC);
}

static inline bool evl_element_is_core(struct evl_element *e)
{
	return !!(e->clone_flags & __EVL_CLONE_CORE);
}

static inline bool evl_element_is_owned(struct evl_element *e)
{
	return e->clone_flags & __EVL_CLONE_OWNED;
}

static inline bool evl_element_is_observable(struct evl_element *e)
{
	return !!(e->clone_flags & EVL_CLONE_OBSERVABLE);
}

void __evl_put_element(struct evl_element *e);

static inline void evl_put_element(struct evl_element *e) /* in-band or OOB */
{
	if (evl_put_map_node(&e->ns_node))
		__evl_put_element(e);
}

int evl_open_element(struct inode *inode,
		struct file *filp);

int evl_release_element(struct inode *inode,
			struct file *filp);

int evl_create_core_device(struct evl_element *e,
			struct evl_factory *fac,
			const char *name);

void evl_remove_element_device(struct evl_element *e);

int evl_create_factory(struct evl_factory *fac);

void evl_delete_factory(struct evl_factory *fac);

bool evl_may_access_factory(struct evl_factory *fac);

int evl_early_init_factories(void);

void evl_early_cleanup_factories(void);

int evl_late_init_factories(void);

void evl_late_cleanup_factories(void);

int evl_factory_complete_lkl_boot(void);

extern struct evl_factory evl_clock_factory;
extern struct evl_factory evl_control_factory;
extern struct evl_factory evl_monitor_factory;
extern struct evl_factory evl_poll_factory;
extern struct evl_factory evl_thread_factory;
extern struct evl_factory evl_trace_factory;
extern struct evl_factory evl_xbuf_factory;
extern struct evl_factory evl_proxy_factory;
extern struct evl_factory evl_observable_factory;
extern struct evl_factory evl_rng_factory;
extern struct evl_factory evl_net_factory;

#endif /* !_EVL_FACTORY_H */
