/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _EVL_FACTORY_INTERNAL_H
#define _EVL_FACTORY_INTERNAL_H

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/workqueue.h>
#include <linux/rcupdate.h>
#include <evl/factory.h>
#include <evl/inband_notify.h>

#define EVL_EXPORT_FIELDS	8
#define EVL_EXPORTS		256
#define EVL_BIND_MAX		4096

enum evl_factory_stage {
	EVL_STAGE_PREPARING = 0,
	EVL_STAGE_SEALED,
	EVL_STAGE_STOPPING,
};

struct evl_export_snap {
	u32 seq;
	u32 valid;
	char text[EVL_EXPORT_FIELDS][EVL_EXPORT_TEXT];
};

struct evl_host_shell {
	struct device dev;
	struct cdev cdev;
	struct evl_factory *fac;
	struct work_struct drop_work;
	struct rcu_head rcu;
	u32 export_id;
	u32 gen;
	bool has_cdev;
	bool registered;
	bool dead;
	bool is_clone;
	char name[EVL_ELEMENT_NAME_MAX];
};

struct evl_export {
	u32 gen;
	u32 valid_bits;
	bool live;
	bool hidden;
	struct evl_export_snap snap;
	struct evl_element *element;
	struct evl_host_shell *shell;
	struct evl_inband_notify retire_call;
};

struct evl_factory_z {
	unsigned long *slot_map;
	unsigned long *host_minor;
	u32 *gen;
	struct evl_element **slot;
	raw_spinlock_t lock;
	struct device_type type;
	struct class *class;
	dev_t sub_rdev;
	kuid_t kuid;
	kgid_t kgid;
	bool domain_ok;
	bool prebuilt;
	bool has_dyn;
	dev_t dyn_rdev;
	u32 export_id;
	struct evl_host_shell *clone_shell;
	struct evl_host_shell *single_shell;
};

extern enum evl_factory_stage evl_factory_stage;
extern unsigned int evl_lkl_installs;
extern unsigned int evl_host_retire_posts;
extern unsigned int evl_host_retire_waited;
extern bool evl_reclaim_force;

int evl_factory_z_setup(struct evl_factory *fac);
void evl_factory_z_free(struct evl_factory *fac);

int evl_commit_element(struct evl_element *e);
void evl_dispose_element(struct evl_element *e);
u32 evl_export_alloc(struct evl_element *e);
int evl_export_copy(u32 id, u32 gen, unsigned int field,
		char *dst, size_t dstlen);
struct evl_export *evl_export_slot(u32 id);
void evl_export_attach_shell(u32 id, struct evl_host_shell *shell);
int evl_factory_snap_selftest(void);
dev_t evl_host_factory_rdev(void);
int evl_host_add_frontend(struct evl_factory *fac, dev_t rdev,
		const char *name, bool is_clone,
		const struct file_operations *fops,
		const struct attribute_group **attrs);

int evl_host_boot_start(void);
void evl_host_boot_stop(void);
void evl_host_flush_shells(void);
void evl_net_publish_factory(void);
int evl_host_attach_factory(struct evl_factory *fac);
void evl_host_detach_factory(struct evl_factory *fac);
int evl_host_publish(struct evl_element *e);
void evl_host_retire(struct evl_element *e);
void evl_export_revoke(struct evl_element *e);
void evl_export_hide(struct evl_element *e);

int evl_lkl_attach_factory(struct evl_factory *fac, dev_t rdev);
void evl_lkl_detach_factory(struct evl_factory *fac);
int evl_lkl_finish(struct evl_element *e, int *efd);
int evl_bind_file(struct file *filp, struct evl_element *e,
		bool get_ref, bool with_efile);
void evl_unbind_file(struct file *filp);
struct evl_element *evl_export_element(u32 export_id, u32 gen);

int evl_reclaim_start(void);
void evl_reclaim_stop(void);

int evl_lkl_try_start(void);
int evl_factory_self_check(void);

#endif
