// SPDX-License-Identifier: GPL-2.0
/*
 * Trusted domain frontend backed by the embedded LKL VFS instance.
 *
 * - All authoritative /dev/evl nodes (singletons, clone entries, and
 *   EVL_CLONE_PUBLIC elements) are registered and unlinked inside LKL VFS
 *   and mirrored read-only to host Linux via evl_rofs.
 * - Every trusted fd originates from a per-process LKL struct files_struct
 *   inside EVL_MEM_LKL_RAM and is tagged with EVL_LKL_FD_TAG.
 * - OOB fast-path evl_get_file() resolves tagged LKL fds in O(1) via the
 *   per-process trusted mirror table (oob_mm->lkl_pfiles) without touching
 *   host Linux files_struct or acquiring LKL's global CPU lock.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/bitmap.h>
#include <linux/refcount.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/fcntl.h>
#include <linux/mman.h>
#include <linux/mm.h>
#include <linux/anon_inodes.h>
#include <linux/mutex.h>
#include <linux/cred.h>
#include <linux/capability.h>
#include <linux/uaccess.h>
#include <linux/dovetail.h>
#include <evl/assert.h>
#include <evl/control.h>
#include <evl/file.h>
#include <evl/lkl.h>
#include <evl/memory.h>
#include <evl/thread.h>
#include <evl/uaccess.h>
#include <uapi/evl/syscall-abi.h>
#include "factory_internal.h"

#define EVL_LKL_NODE_MAX	1024
#define EVL_LKL_DF_MAX		4096
#define EVL_LKL_PROC_INIT_FDS	64
#define EVL_LKL_PATH_MAX	160

/* ------------------------------------------------ LKL Node Descriptor Table */

struct evl_lkl_node_desc {
	u32 gen;
	bool live;
	enum evl_lkl_node_kind kind;
	struct evl_factory *fac;
	u32 elem_slot;
	u32 elem_gen;
};

static struct evl_lkl_node_desc lkl_nodes[EVL_LKL_NODE_MAX];
static DECLARE_BITMAP(lkl_nodes_map, EVL_LKL_NODE_MAX);
static DEFINE_HARD_SPINLOCK(lkl_nodes_lock);

static u64 lkl_node_token_make(u32 idx_1based, u32 gen)
{
	return ((u64)gen << 32) | (u64)idx_1based;
}

static u32 lkl_node_alloc(enum evl_lkl_node_kind kind, struct evl_factory *fac,
			  u32 elem_slot, u32 elem_gen, u64 *token_out)
{
	unsigned long flags;
	u32 i, g;

	raw_spin_lock_irqsave(&lkl_nodes_lock, flags);
	i = find_first_zero_bit(lkl_nodes_map, EVL_LKL_NODE_MAX);
	if (i >= EVL_LKL_NODE_MAX) {
		raw_spin_unlock_irqrestore(&lkl_nodes_lock, flags);
		return 0;
	}
	__set_bit(i, lkl_nodes_map);
	g = lkl_nodes[i].gen + 1;
	if (!g)
		g = 1;
	lkl_nodes[i].gen = g;
	lkl_nodes[i].live = true;
	lkl_nodes[i].kind = kind;
	lkl_nodes[i].fac = fac;
	lkl_nodes[i].elem_slot = elem_slot;
	lkl_nodes[i].elem_gen = elem_gen;
	*token_out = lkl_node_token_make(i + 1, g);
	raw_spin_unlock_irqrestore(&lkl_nodes_lock, flags);

	return i + 1;
}

static void lkl_node_free(u32 id)
{
	unsigned long flags;

	if (!id || id > EVL_LKL_NODE_MAX)
		return;

	raw_spin_lock_irqsave(&lkl_nodes_lock, flags);
	lkl_nodes[id - 1].live = false;
	lkl_nodes[id - 1].fac = NULL;
	__clear_bit(id - 1, lkl_nodes_map);
	raw_spin_unlock_irqrestore(&lkl_nodes_lock, flags);
}

static bool lkl_node_lookup(u64 token, struct evl_lkl_node_desc *out)
{
	u32 id = (u32)(token & 0xffffffffU);
	u32 gen = (u32)(token >> 32);
	unsigned long flags;
	bool ok = false;

	if (!id || id > EVL_LKL_NODE_MAX)
		return false;

	raw_spin_lock_irqsave(&lkl_nodes_lock, flags);
	if (lkl_nodes[id - 1].live && lkl_nodes[id - 1].gen == gen) {
		*out = lkl_nodes[id - 1];
		ok = true;
	}
	raw_spin_unlock_irqrestore(&lkl_nodes_lock, flags);

	return ok;
}

/* ------------------------------------------------ Trusted Domain File Table */

struct evl_domain_file {
	u64 cookie;
	struct file stub_filp;
	struct evl_file default_efile;
	struct evl_file *ext_efile;
	const struct file_operations *fops;
	struct evl_factory *fac;
	struct evl_element *open_element;
	refcount_t refs;
	struct list_head release_node;
	bool is_clone;
	bool is_control;
	bool open_done;
	bool has_default_efile;
	bool has_elem_binding;
};

struct evl_df_slot {
	u32 gen;
	bool live;
	struct evl_domain_file *df;
};

static struct evl_df_slot df_table[EVL_LKL_DF_MAX];
static DECLARE_BITMAP(df_table_map, EVL_LKL_DF_MAX);
static DEFINE_HARD_SPINLOCK(df_table_lock);
static LIST_HEAD(pending_release_list);

static u64 df_register(struct evl_domain_file *df)
{
	unsigned long flags;
	u32 i, g;

	raw_spin_lock_irqsave(&df_table_lock, flags);
	i = find_first_zero_bit(df_table_map, EVL_LKL_DF_MAX);
	if (i >= EVL_LKL_DF_MAX) {
		raw_spin_unlock_irqrestore(&df_table_lock, flags);
		return 0;
	}
	__set_bit(i, df_table_map);
	g = df_table[i].gen + 1;
	if (!g)
		g = 1;
	df_table[i].gen = g;
	df_table[i].live = true;
	df_table[i].df = df;
	df->cookie = ((u64)g << 32) | (u64)(i + 1);
	raw_spin_unlock_irqrestore(&df_table_lock, flags);

	return df->cookie;
}

static struct evl_domain_file *df_lookup(u64 cookie)
{
	u32 id = (u32)(cookie & 0xffffffffU);
	u32 gen = (u32)(cookie >> 32);
	struct evl_domain_file *df = NULL;
	unsigned long flags;

	if (!id || id > EVL_LKL_DF_MAX)
		return NULL;

	raw_spin_lock_irqsave(&df_table_lock, flags);
	if (df_table[id - 1].live && df_table[id - 1].gen == gen)
		df = df_table[id - 1].df;
	raw_spin_unlock_irqrestore(&df_table_lock, flags);

	return df;
}

static bool df_is_live(struct evl_domain_file *df)
{
	return df && df_lookup(df->cookie) == df;
}

static void df_unregister_direct(struct evl_domain_file *df)
{
	u32 id = (u32)(df->cookie & 0xffffffffU);
	u32 gen = (u32)(df->cookie >> 32);
	unsigned long flags;

	if (!id || id > EVL_LKL_DF_MAX)
		return;

	raw_spin_lock_irqsave(&df_table_lock, flags);
	if (df_table[id - 1].live && df_table[id - 1].gen == gen &&
	    df_table[id - 1].df == df) {
		df_table[id - 1].live = false;
		df_table[id - 1].df = NULL;
		__clear_bit(id - 1, df_table_map);
	}
	raw_spin_unlock_irqrestore(&df_table_lock, flags);
	df->cookie = 0;
}

/*
 * Invoked by LKL __fput() on evl-lkl-boot's OOB stack when the final
 * reference on an LKL struct file drops to 0. Must be non-blocking
 * and OOB-safe: queue df for collection by the active host0 RPC caller
 * before lkl_exec_mutex is released.
 */
void evl_lkl_on_file_release(u64 domain_cookie)
{
	u32 id = (u32)(domain_cookie & 0xffffffffU);
	u32 gen = (u32)(domain_cookie >> 32);
	struct evl_domain_file *df = NULL;
	unsigned long flags;

	if (!id || id > EVL_LKL_DF_MAX)
		return;

	raw_spin_lock_irqsave(&df_table_lock, flags);
	if (df_table[id - 1].live && df_table[id - 1].gen == gen) {
		df = df_table[id - 1].df;
		df_table[id - 1].live = false;
		df_table[id - 1].df = NULL;
		__clear_bit(id - 1, df_table_map);
		if (df)
			list_add_tail(&df->release_node, &pending_release_list);
	}
	raw_spin_unlock_irqrestore(&df_table_lock, flags);
}

static void df_finish_release(struct evl_domain_file *df)
{
	if (df->open_done && df->fops && df->fops->release) {
		df->fops->release(NULL, &df->stub_filp);
	} else {
		if (df->has_elem_binding)
			evl_unbind_file(&df->stub_filp);
		else if (df->ext_efile)
			evl_release_file(df->ext_efile);
	}
	if (df->has_default_efile)
		evl_release_file(&df->default_efile);

	evl_lkl_free(df);
}

static void pfiles_put_df(struct evl_domain_file *df)
{
	if (refcount_dec_and_test(&df->refs))
		df_finish_release(df);
}

/* Called inside lkl_exec_mutex so each RPC caller owns its own releases. */
static void collect_pending_releases(void *arg)
{
	struct list_head *dst = arg;
	unsigned long flags;

	raw_spin_lock_irqsave(&df_table_lock, flags);
	list_splice_tail_init(&pending_release_list, dst);
	raw_spin_unlock_irqrestore(&df_table_lock, flags);
}

static void evl_lkl_release_list(struct list_head *list)
{
	struct evl_domain_file *df, *n;

	list_for_each_entry_safe(df, n, list, release_node) {
		list_del_init(&df->release_node);
		pfiles_put_df(df);
	}
}

/* ------------------------------------------------ Per-Process LKL FD Mirror */

struct evl_lkl_proc_files {
	void *lkl_files;
	hard_spinlock_t lock;
	struct mutex op_lock;
	unsigned int cap;
	struct evl_domain_file **slots;
};

static DEFINE_MUTEX(pfiles_init_mutex);

static long rpc_files_alloc(void *arg)
{
	void **out = arg;
	void *fs = lkl_evl_files_alloc();

	if (IS_ERR(fs))
		return PTR_ERR(fs);

	*out = fs;
	return 0;
}

static long rpc_files_put(void *arg)
{
	lkl_evl_files_put(arg);
	return 0;
}

static struct evl_lkl_proc_files *pfiles_alloc(void)
{
	struct evl_lkl_proc_files *pf;
	void *lkl_files = NULL;
	long ret;

	if (!evl_lkl_is_ready())
		return ERR_PTR(-ENODEV);

	pf = evl_lkl_zalloc(sizeof(*pf));
	if (!pf)
		return ERR_PTR(-ENOMEM);

	pf->slots = evl_lkl_zalloc(EVL_LKL_PROC_INIT_FDS * sizeof(*pf->slots));
	if (!pf->slots) {
		evl_lkl_free(pf);
		return ERR_PTR(-ENOMEM);
	}

	ret = evl_lkl_exec_in_host0(rpc_files_alloc, &lkl_files);
	if (ret) {
		evl_lkl_free(pf->slots);
		evl_lkl_free(pf);
		return ERR_PTR(ret);
	}

	pf->lkl_files = lkl_files;
	pf->cap = EVL_LKL_PROC_INIT_FDS;
	raw_spin_lock_init(&pf->lock);
	mutex_init(&pf->op_lock);

	return pf;
}

static void pfiles_destroy(struct evl_lkl_proc_files *pf)
{
	LIST_HEAD(releases);
	unsigned long flags;
	unsigned int i;

	if (!pf)
		return;

	raw_spin_lock_irqsave(&pf->lock, flags);
	for (i = 0; i < pf->cap; i++)
		pf->slots[i] = NULL;
	raw_spin_unlock_irqrestore(&pf->lock, flags);

	if (pf->lkl_files && evl_lkl_is_ready()) {
		evl_lkl_exec_in_host0_collect(rpc_files_put, pf->lkl_files,
					      collect_pending_releases,
					      &releases);
		evl_lkl_release_list(&releases);
	}

	evl_lkl_free(pf->slots);
	evl_lkl_free(pf);
}

static int pfiles_ensure_slot(struct evl_lkl_proc_files *pf, unsigned int fd)
{
	struct evl_domain_file **new_slots, **old_slots;
	unsigned int new_cap;
	unsigned long flags;

	if (fd >= EVL_LKL_PROC_MAX_FDS)
		return -EMFILE;

	if (fd < READ_ONCE(pf->cap))
		return 0;

	new_cap = READ_ONCE(pf->cap);
	while (new_cap <= fd) {
		new_cap <<= 1;
		if (new_cap > EVL_LKL_PROC_MAX_FDS)
			new_cap = EVL_LKL_PROC_MAX_FDS;
	}

	new_slots = evl_lkl_zalloc(new_cap * sizeof(*new_slots));
	if (!new_slots)
		return -ENOMEM;

	raw_spin_lock_irqsave(&pf->lock, flags);
	if (new_cap <= pf->cap) {
		raw_spin_unlock_irqrestore(&pf->lock, flags);
		evl_lkl_free(new_slots);
		return 0;
	}
	memcpy(new_slots, pf->slots, pf->cap * sizeof(*new_slots));
	old_slots = pf->slots;
	pf->slots = new_slots;
	pf->cap = new_cap;
	raw_spin_unlock_irqrestore(&pf->lock, flags);

	evl_lkl_free(old_slots);
	return 0;
}

static void pfiles_set_slot(struct evl_lkl_proc_files *pf, unsigned int fd,
			    struct evl_domain_file *df)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&pf->lock, flags);
	if (fd < pf->cap)
		pf->slots[fd] = df;
	raw_spin_unlock_irqrestore(&pf->lock, flags);
}

static struct evl_domain_file *pfiles_peek_slot(struct evl_lkl_proc_files *pf,
						unsigned int raw_fd)
{
	struct evl_domain_file *df = NULL;
	unsigned long flags;

	raw_spin_lock_irqsave(&pf->lock, flags);
	if (raw_fd < pf->cap)
		df = pf->slots[raw_fd];
	raw_spin_unlock_irqrestore(&pf->lock, flags);

	return df;
}

static struct evl_domain_file *pfiles_get_df(struct evl_lkl_proc_files *pf,
					     unsigned int raw_fd)
{
	struct evl_domain_file *df = NULL;
	unsigned long flags;

	if (!pf)
		return NULL;

	raw_spin_lock_irqsave(&pf->lock, flags);
	if (raw_fd < pf->cap) {
		struct evl_domain_file *cand = pf->slots[raw_fd];

		if (cand && refcount_inc_not_zero(&cand->refs))
			df = cand;
	}
	raw_spin_unlock_irqrestore(&pf->lock, flags);

	return df;
}

static struct evl_lkl_proc_files *current_pfiles(bool create)
{
	struct oob_mm_state *p;
	struct evl_lkl_proc_files *pf;
	int ret;

	if (!current->mm)
		return NULL;

	p = dovetail_mm_state();
	pf = READ_ONCE(p->lkl_pfiles);
	if (pf || !create)
		return pf;

	ret = evl_activate_oob_mm();
	if (ret)
		return ERR_PTR(ret);

	mutex_lock(&pfiles_init_mutex);
	pf = READ_ONCE(p->lkl_pfiles);
	if (!pf) {
		pf = pfiles_alloc();
		if (!IS_ERR(pf))
			smp_store_release(&p->lkl_pfiles, pf);
	}
	mutex_unlock(&pfiles_init_mutex);

	return pf;
}

void evl_lkl_cleanup_proc_files(struct oob_mm_state *p)
{
	struct evl_lkl_proc_files *pf;

	if (!p)
		return;

	pf = xchg(&p->lkl_pfiles, NULL);
	if (pf)
		pfiles_destroy(pf);
}

/*
 * OOB & in-band O(1) lookup for evl_get_file().
 * Never touches host Linux files_struct and never acquires lkl_cpu_get().
 */
struct evl_file *evl_lkl_get_file(unsigned int raw_fd)
{
	struct evl_thread *curr = evl_current();
	struct oob_mm_state *p;
	struct evl_lkl_proc_files *pf;
	struct evl_domain_file *df;
	struct evl_file *efilp = NULL;
	unsigned long flags;

	if (curr)
		p = curr->oob_mm;
	else if (current->mm)
		p = dovetail_mm_state();
	else
		return NULL;

	if (unlikely(!p))
		return NULL;

	pf = smp_load_acquire(&p->lkl_pfiles);
	if (unlikely(!pf))
		return NULL;

	raw_spin_lock_irqsave(&pf->lock, flags);
	if (likely(raw_fd < pf->cap)) {
		df = pf->slots[raw_fd];
		if (likely(df)) {
			efilp = df->stub_filp.f_oob_state.data;
			if (likely(efilp))
				evl_get_fileref(efilp);
		}
	}
	raw_spin_unlock_irqrestore(&pf->lock, flags);

	return efilp;
}

/* ------------------------------------------------ LKL VFS RPC Wrappers */

struct rpc_node_reg {
	const char *relpath;
	unsigned int mode;
	u64 token;
	int minor;
};

static long rpc_node_register(void *arg)
{
	struct rpc_node_reg *r = arg;

	return lkl_evl_node_register(r->relpath, r->mode, r->token, &r->minor);
}

struct rpc_node_unreg {
	const char *relpath;
	int minor;
};

static long rpc_node_unregister(void *arg)
{
	struct rpc_node_unreg *r = arg;

	return lkl_evl_node_unregister(r->relpath, r->minor);
}

struct rpc_fd_open {
	void *lkl_files;
	const char *path;
	int flags;
	int mode;
	u64 token;
	unsigned int fl;
};

static long rpc_fd_open(void *arg)
{
	struct rpc_fd_open *r = arg;

	return lkl_evl_fd_open(r->lkl_files, r->path, r->flags, r->mode,
			       &r->token, &r->fl);
}

struct rpc_fd_bind {
	void *lkl_files;
	unsigned int fd;
	u64 cookie;
};

static long rpc_fd_bind_cookie(void *arg)
{
	struct rpc_fd_bind *r = arg;

	return lkl_evl_fd_bind_cookie(r->lkl_files, r->fd, r->cookie);
}

struct rpc_fd_anon {
	void *lkl_files;
	const char *name;
	int flags;
	u64 cookie;
	unsigned int fl;
};

static long rpc_fd_anon(void *arg)
{
	struct rpc_fd_anon *r = arg;

	return lkl_evl_fd_anon(r->lkl_files, r->name, r->flags, r->cookie,
			       &r->fl);
}

struct rpc_fd_close {
	void *lkl_files;
	unsigned int fd;
};

static long rpc_fd_close(void *arg)
{
	struct rpc_fd_close *r = arg;

	return lkl_evl_fd_close(r->lkl_files, r->fd);
}

struct rpc_fd_dup {
	void *lkl_files;
	unsigned int oldfd;
	int newfd;
	int flags;
	u64 cookie;
	unsigned int fl;
};

static long rpc_fd_dup(void *arg)
{
	struct rpc_fd_dup *r = arg;

	return lkl_evl_fd_dup(r->lkl_files, r->oldfd, r->newfd, r->flags,
			      &r->cookie, &r->fl);
}

struct rpc_fd_fcntl {
	void *lkl_files;
	unsigned int fd;
	unsigned int cmd;
	unsigned long arg;
	u64 dup_cookie;
	unsigned int fl;
};

static long rpc_fd_fcntl(void *arg)
{
	struct rpc_fd_fcntl *r = arg;

	return lkl_evl_fd_fcntl(r->lkl_files, r->fd, r->cmd, r->arg,
				&r->dup_cookie, &r->fl);
}

static fmode_t flags_to_fmode(int flags)
{
	fmode_t mode = 0;

	switch (flags & O_ACCMODE) {
	case O_RDONLY:
		mode = FMODE_READ;
		break;
	case O_WRONLY:
		mode = FMODE_WRITE;
		break;
	case O_RDWR:
		mode = FMODE_READ | FMODE_WRITE;
		break;
	}

	return mode;
}

static bool fops_has_oob(const struct file_operations *fops)
{
	return fops && (fops->oob_read || fops->oob_write ||
			fops->oob_ioctl || fops->oob_poll);
}

/* ------------------------------------------------ Clone & Element fops */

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
	struct evl_domain_file *df;
	struct evl_element *e;
	int ret;

	/* Trusted LKL domain path passes inode == NULL and df->open_element pinned. */
	if (inode != NULL)
		return -EROFS;

	df = container_of(filp, struct evl_domain_file, stub_filp);
	e = xchg(&df->open_element, NULL);
	if (!e)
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
	struct evl_domain_file *df;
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

	df = container_of(filp, struct evl_domain_file, stub_filp);
	if (!df->is_clone || !df->fac)
		return -ENODEV;
	fac = df->fac;

	ret = evl_factory_clone_status(fac, true);
	if (ret)
		return ret;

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

/* ------------------------------------------------ Anonymous LKL FD Install */

static int evl_lkl_install_anon_in(struct evl_lkl_proc_files *pf,
				   const char *name,
				   const struct file_operations *fops,
				   struct evl_element *bind_elem,
				   void *priv, int flags,
				   struct evl_file *efilp)
{
	struct evl_domain_file *df;
	struct rpc_fd_anon rpc;
	LIST_HEAD(releases);
	long raw_fd;
	int ret;

	if (!pf || IS_ERR(pf))
		return pf ? PTR_ERR(pf) : -ENODEV;

	df = evl_lkl_zalloc(sizeof(*df));
	if (!df)
		return -ENOMEM;

	INIT_LIST_HEAD(&df->release_node);
	refcount_set(&df->refs, 1);
	df->fops = fops;
	df->ext_efile = efilp;
	df->has_elem_binding = (bind_elem != NULL);
	df->stub_filp.f_op = fops;
	df->stub_filp.f_flags = flags;
	df->stub_filp.f_mode = flags_to_fmode(flags);
	df->stub_filp.private_data = priv;
	stream_open(NULL, &df->stub_filp);

	if (bind_elem) {
		ret = evl_bind_file(&df->stub_filp, bind_elem, true, true);
		if (ret) {
			evl_lkl_free(df);
			return ret;
		}
		df->open_done = true;
	} else {
		if (efilp) {
			ret = evl_open_file(efilp, &df->stub_filp);
			if (ret) {
				evl_lkl_free(df);
				return ret;
			}
		} else if (fops_has_oob(fops)) {
			ret = evl_open_file(&df->default_efile, &df->stub_filp);
			if (ret) {
				evl_lkl_free(df);
				return ret;
			}
			df->has_default_efile = true;
		}
		df->open_done = true;
	}

	if (!df_register(df)) {
		df->open_done = false;
		df_finish_release(df);
		return -ENOSPC;
	}

	mutex_lock(&pf->op_lock);
	rpc.lkl_files = pf->lkl_files;
	rpc.name = name;
	rpc.flags = flags;
	rpc.cookie = df->cookie;
	rpc.fl = 0;
	raw_fd = evl_lkl_exec_in_host0(rpc_fd_anon, &rpc);
	if (raw_fd < 0) {
		mutex_unlock(&pf->op_lock);
		df_unregister_direct(df);
		df->open_done = false;
		df_finish_release(df);
		return (int)raw_fd;
	}

	ret = pfiles_ensure_slot(pf, (unsigned int)raw_fd);
	if (ret) {
		struct rpc_fd_close crpc = {
			.lkl_files = pf->lkl_files,
			.fd = (unsigned int)raw_fd,
		};
		/*
		 * Never invoke fops->release() on install failure: caller owns
		 * rollback of @priv / @bind_elem. df_finish_release() will only
		 * undo evl_bind_file / evl_open_file and free df.
		 */
		df->open_done = false;
		evl_lkl_exec_in_host0_collect(rpc_fd_close, &crpc,
					      collect_pending_releases,
					      &releases);
		mutex_unlock(&pf->op_lock);
		evl_lkl_release_list(&releases);
		return ret;
	}

	df->stub_filp.f_flags = rpc.fl;
	pfiles_set_slot(pf, (unsigned int)raw_fd, df);
	mutex_unlock(&pf->op_lock);

	evl_lkl_installs++;

	return (int)(EVL_LKL_FD_TAG | (unsigned int)raw_fd);
}

int evl_lkl_install_anon_file(const char *name,
			      const struct file_operations *fops,
			      void *priv, int flags,
			      struct evl_file *efilp)
{
	struct evl_lkl_proc_files *pf = current_pfiles(true);

	return evl_lkl_install_anon_in(pf, name, fops, NULL, priv, flags, efilp);
}
EXPORT_SYMBOL_GPL(evl_lkl_install_anon_file);

static int evl_lkl_private_fd(struct evl_element *e, int *efd)
{
	struct evl_lkl_proc_files *pf = current_pfiles(true);
	const char *name = evl_element_name(e);
	int fd;

	*efd = -1;
	fd = evl_lkl_install_anon_in(pf, name ? name : e->factory->name,
				     e->factory->fops, e, NULL,
				     O_RDWR | O_CLOEXEC, NULL);
	if (fd < 0)
		return fd;

	*efd = fd;
	e->efd = fd;

	return 0;
}

/* ------------------------------------------------ LKL /dev/evl Nodes */

int evl_lkl_materialize_factory(struct evl_factory *fac)
{
	struct evl_factory_z *z = fac->z;
	enum evl_lkl_node_kind kind;
	struct rpc_node_reg rpc;
	u64 token = 0;
	u32 node_id;
	int ret;

	if (!z)
		return -EINVAL;
	if (!evl_lkl_is_ready())
		return -ENODEV;

	if (fac->flags & EVL_FACTORY_SINGLE) {
		kind = EVL_NODE_SINGLE;
		scnprintf(z->lkl_relpath, sizeof(z->lkl_relpath),
			  "%s", fac->name);
	} else if (fac->flags & EVL_FACTORY_CLONE) {
		kind = EVL_NODE_CLONE;
		scnprintf(z->lkl_relpath, sizeof(z->lkl_relpath),
			  "%s/clone", fac->name);
	} else {
		/* Clock factory has no clone node; individual clocks publish themselves. */
		z->domain_ok = true;
		return 0;
	}

	if (z->lkl_minor >= 0)
		return 0;

	node_id = lkl_node_alloc(kind, fac, 0, 0, &token);
	if (!node_id) {
		z->domain_ok = false;
		return -ENOSPC;
	}

	rpc.relpath = z->lkl_relpath;
	rpc.mode = 0666;
	rpc.token = token;
	rpc.minor = -1;
	ret = (int)evl_lkl_exec_in_host0(rpc_node_register, &rpc);
	if (ret) {
		lkl_node_free(node_id);
		z->domain_ok = false;
		printk(EVL_WARNING
		       "%s: LKL /dev/evl/%s registration failed (%d); no host fallback\n",
		       fac->name, z->lkl_relpath, ret);
		return ret;
	}

	z->lkl_minor = rpc.minor;
	z->lkl_node_id = node_id;
	z->domain_ok = true;

	/* Mirror into host read-only /dev/evl (evl_rofs). */
	z->rofs_id = evl_rofs_publish_node(z->lkl_relpath, kind, fac,
					   z->export_id, 1);

	return 0;
}

int evl_lkl_attach_factory(struct evl_factory *fac)
{
	int ret;

	if (fac->flags & EVL_FACTORY_SINGLE) {
		ret = evl_host_add_single_shell(fac, fac->attrs);
		if (ret)
			return ret;
	}

	/*
	 * During early/late factory registration before evl_lkl_init(),
	 * LKL VFS is not booted yet; evl_factory_complete_lkl_boot() will
	 * materialize all registered factories once LKL starts.
	 */
	if (evl_lkl_is_ready()) {
		ret = evl_lkl_materialize_factory(fac);
		if (ret)
			return 0; /* No host fallback; domain_ok stays false. */
	}

	return 0;
}

void evl_lkl_detach_factory(struct evl_factory *fac)
{
	struct evl_factory_z *z = fac->z;

	if (!z)
		return;

	if (z->rofs_id) {
		evl_rofs_unpublish_node(z->rofs_id);
		z->rofs_id = 0;
	}
	if (z->lkl_minor >= 0 && evl_lkl_is_ready()) {
		struct rpc_node_unreg rpc = {
			.relpath = z->lkl_relpath,
			.minor = z->lkl_minor,
		};
		evl_lkl_exec_in_host0(rpc_node_unregister, &rpc);
	}
	if (z->lkl_node_id) {
		lkl_node_free(z->lkl_node_id);
		z->lkl_node_id = 0;
	}
	z->lkl_minor = -1;
	z->domain_ok = false;
}

int evl_lkl_publish_element(struct evl_element *e)
{
	char relpath[EVL_ELEMENT_NAME_MAX + 32];
	struct rpc_node_reg rpc;
	u64 token = 0;
	u32 node_id;
	int ret;

	if (!e || !evl_element_is_public(e) || !e->name[0])
		return 0;
	if (!evl_lkl_is_ready() || e->lkl_minor >= 0)
		return 0;

	scnprintf(relpath, sizeof(relpath), "%s/%s",
		  e->factory->name, e->name);

	node_id = lkl_node_alloc(EVL_NODE_ELEMENT, e->factory,
				 e->slot, e->gen, &token);
	if (!node_id)
		return -ENOSPC;

	rpc.relpath = relpath;
	rpc.mode = 0666;
	rpc.token = token;
	rpc.minor = -1;
	ret = (int)evl_lkl_exec_in_host0(rpc_node_register, &rpc);
	if (ret) {
		lkl_node_free(node_id);
		return ret;
	}

	e->lkl_minor = rpc.minor;
	e->lkl_node_id = node_id;
	if (e->export_id)
		e->rofs_id = evl_rofs_publish_node(relpath, EVL_NODE_ELEMENT,
						   e->factory, e->export_id, 1);

	return 0;
}

void evl_lkl_retire_element(struct evl_element *e)
{
	char relpath[EVL_ELEMENT_NAME_MAX + 32];
	u32 node_id;
	int minor;

	if (!e)
		return;

	if (e->rofs_id) {
		evl_rofs_unpublish_node(e->rofs_id);
		e->rofs_id = 0;
	}

	minor = xchg(&e->lkl_minor, -1);
	if (minor >= 0 && evl_lkl_is_ready() && e->factory && e->name[0]) {
		struct rpc_node_unreg rpc;

		scnprintf(relpath, sizeof(relpath), "%s/%s",
			  e->factory->name, e->name);
		rpc.relpath = relpath;
		rpc.minor = minor;
		evl_lkl_exec_in_host0(rpc_node_unregister, &rpc);
	}

	node_id = xchg(&e->lkl_node_id, 0);
	if (node_id)
		lkl_node_free(node_id);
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
			       "sysfs export of %s/%s failed (%d); domain object kept\n",
			       e->factory->name,
			       evl_element_name(e) ? evl_element_name(e) : "-",
			       ret);
		}
	}

	if (pub && evl_lkl_is_ready()) {
		ret = evl_lkl_publish_element(e);
		if (ret) {
			evl_dispose_element(e);
			return ret;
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
	evl_lkl_retire_element(e);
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

/* ------------------------------------------------ Trusted Syscall Backends */

static int evl_lkl_open_in(struct evl_lkl_proc_files *pf, const char *kpath,
			   int flags, int mode)
{
	struct evl_lkl_node_desc nd;
	struct evl_domain_file *df = NULL;
	struct evl_element *elem = NULL;
	const struct file_operations *fops;
	struct rpc_fd_open orpc;
	struct rpc_fd_bind brpc;
	struct rpc_fd_close crpc;
	LIST_HEAD(releases);
	long raw_fd;
	int ret;

	if (!pf || IS_ERR(pf))
		return pf ? PTR_ERR(pf) : -ENODEV;

	mutex_lock(&pf->op_lock);

	orpc.lkl_files = pf->lkl_files;
	orpc.path = kpath;
	orpc.flags = flags;
	orpc.mode = mode;
	orpc.token = 0;
	orpc.fl = 0;
	raw_fd = evl_lkl_exec_in_host0(rpc_fd_open, &orpc);
	if (raw_fd < 0) {
		mutex_unlock(&pf->op_lock);
		return (int)raw_fd;
	}

	if (!lkl_node_lookup(orpc.token, &nd) || !nd.fac) {
		ret = -ENODEV;
		goto fail_close_lkl;
	}

	if (nd.kind == EVL_NODE_CLONE) {
		fops = &clone_fops;
	} else if (nd.kind == EVL_NODE_SINGLE) {
		fops = nd.fac->fops;
	} else {
		elem = evl_lookup_element_slot(nd.fac, nd.elem_slot, nd.elem_gen);
		if (!elem) {
			ret = -ESTALE;
			goto fail_close_lkl;
		}
		fops = nd.fac->fops;
	}

	if (!fops) {
		ret = -ENODEV;
		goto fail_put_elem;
	}

	df = evl_lkl_zalloc(sizeof(*df));
	if (!df) {
		ret = -ENOMEM;
		goto fail_put_elem;
	}

	INIT_LIST_HEAD(&df->release_node);
	refcount_set(&df->refs, 1);
	df->fops = fops;
	df->fac = nd.fac;
	df->open_element = elem;
	df->is_clone = (nd.kind == EVL_NODE_CLONE);
	df->is_control = (nd.kind == EVL_NODE_SINGLE &&
			  nd.fac == &evl_control_factory);
	df->stub_filp.f_op = fops;
	df->stub_filp.f_flags = orpc.fl;
	df->stub_filp.f_mode = flags_to_fmode(flags);

	if (fops->open) {
		ret = fops->open(NULL, &df->stub_filp);
		if (ret) {
			/* If evl_open_element did not consume elem, drop pin. */
			elem = xchg(&df->open_element, NULL);
			evl_lkl_free(df);
			goto fail_put_elem;
		}
		elem = NULL; /* Consumed by evl_open_element(). */
	} else {
		stream_open(NULL, &df->stub_filp);
	}

	/* Auto-bind default evl_file for OOB-capable singletons without .open (e.g. random). */
	if (fops_has_oob(fops) && !df->stub_filp.f_oob_state.data) {
		ret = evl_open_file(&df->default_efile, &df->stub_filp);
		if (ret) {
			if (fops->release)
				fops->release(NULL, &df->stub_filp);
			evl_lkl_free(df);
			goto fail_close_lkl;
		}
		df->has_default_efile = true;
	}
	df->open_done = true;

	if (!df_register(df)) {
		ret = -ENOSPC;
		goto fail_release_df;
	}

	brpc.lkl_files = pf->lkl_files;
	brpc.fd = (unsigned int)raw_fd;
	brpc.cookie = df->cookie;
	ret = (int)evl_lkl_exec_in_host0(rpc_fd_bind_cookie, &brpc);
	if (ret) {
		df_unregister_direct(df);
		goto fail_release_df;
	}

	ret = pfiles_ensure_slot(pf, (unsigned int)raw_fd);
	if (ret) {
		/* LKL file owns cookie now; close_fd will queue df for release. */
		crpc.lkl_files = pf->lkl_files;
		crpc.fd = (unsigned int)raw_fd;
		evl_lkl_exec_in_host0_collect(rpc_fd_close, &crpc,
					      collect_pending_releases,
					      &releases);
		mutex_unlock(&pf->op_lock);
		evl_lkl_release_list(&releases);
		return ret;
	}

	pfiles_set_slot(pf, (unsigned int)raw_fd, df);
	mutex_unlock(&pf->op_lock);

	evl_lkl_installs++;

	return (int)(EVL_LKL_FD_TAG | (unsigned int)raw_fd);

fail_release_df:
	if (df->fops && df->fops->release)
		df->fops->release(NULL, &df->stub_filp);
	if (df->has_default_efile)
		evl_release_file(&df->default_efile);
	evl_lkl_free(df);
	goto fail_close_lkl;

fail_put_elem:
	if (elem)
		evl_put_element(elem);

fail_close_lkl:
	crpc.lkl_files = pf->lkl_files;
	crpc.fd = (unsigned int)raw_fd;
	evl_lkl_exec_in_host0_collect(rpc_fd_close, &crpc,
				      collect_pending_releases,
				      &releases);
	mutex_unlock(&pf->op_lock);
	evl_lkl_release_list(&releases);
	return ret;
}

static int evl_lkl_close_in(struct evl_lkl_proc_files *pf, int efd)
{
	struct rpc_fd_close crpc;
	LIST_HEAD(releases);
	unsigned int raw_fd;
	int ret;

	if (!pf || IS_ERR(pf) || !evl_is_lkl_fd(efd))
		return -EBADF;

	raw_fd = (unsigned int)(efd & EVL_LKL_FD_MASK);

	mutex_lock(&pf->op_lock);
	pfiles_set_slot(pf, raw_fd, NULL);
	crpc.lkl_files = pf->lkl_files;
	crpc.fd = raw_fd;
	ret = (int)evl_lkl_exec_in_host0_collect(rpc_fd_close, &crpc,
						 collect_pending_releases,
						 &releases);
	mutex_unlock(&pf->op_lock);

	evl_lkl_release_list(&releases);

	return ret;
}

static int evl_lkl_dup_in(struct evl_lkl_proc_files *pf, int oldfd,
			  int newfd, int flags)
{
	struct evl_domain_file *df, *old_target = NULL;
	struct rpc_fd_dup drpc;
	LIST_HEAD(releases);
	unsigned int old_raw;
	int new_raw = -1;
	long ret;

	if (!pf || IS_ERR(pf) || !evl_is_lkl_fd(oldfd))
		return -EBADF;

	if (flags & ~O_CLOEXEC)
		return -EINVAL;

	old_raw = (unsigned int)(oldfd & EVL_LKL_FD_MASK);
	if (newfd >= 0) {
		if (!evl_is_lkl_fd(newfd))
			return -EBADF;
		new_raw = (int)(newfd & EVL_LKL_FD_MASK);
	}

	mutex_lock(&pf->op_lock);

	if (!pfiles_peek_slot(pf, old_raw)) {
		mutex_unlock(&pf->op_lock);
		return -EBADF;
	}

	if (new_raw >= 0) {
		ret = pfiles_ensure_slot(pf, (unsigned int)new_raw);
		if (ret) {
			mutex_unlock(&pf->op_lock);
			return (int)ret;
		}
		if ((unsigned int)new_raw != old_raw) {
			old_target = pfiles_peek_slot(pf, (unsigned int)new_raw);
			pfiles_set_slot(pf, (unsigned int)new_raw, NULL);
		}
	}

	drpc.lkl_files = pf->lkl_files;
	drpc.oldfd = old_raw;
	drpc.newfd = new_raw;
	drpc.flags = flags;
	drpc.cookie = 0;
	drpc.fl = 0;
	ret = evl_lkl_exec_in_host0_collect(rpc_fd_dup, &drpc,
					    collect_pending_releases,
					    &releases);
	if (ret < 0) {
		if (old_target && df_is_live(old_target))
			pfiles_set_slot(pf, (unsigned int)new_raw, old_target);
		mutex_unlock(&pf->op_lock);
		evl_lkl_release_list(&releases);
		return (int)ret;
	}

	df = df_lookup(drpc.cookie);
	if (!df) {
		struct rpc_fd_close crpc = {
			.lkl_files = pf->lkl_files,
			.fd = (unsigned int)ret,
		};
		evl_lkl_exec_in_host0_collect(rpc_fd_close, &crpc,
					      collect_pending_releases,
					      &releases);
		mutex_unlock(&pf->op_lock);
		evl_lkl_release_list(&releases);
		return -EBADF;
	}

	if (pfiles_ensure_slot(pf, (unsigned int)ret)) {
		struct rpc_fd_close crpc = {
			.lkl_files = pf->lkl_files,
			.fd = (unsigned int)ret,
		};
		evl_lkl_exec_in_host0_collect(rpc_fd_close, &crpc,
					      collect_pending_releases,
					      &releases);
		mutex_unlock(&pf->op_lock);
		evl_lkl_release_list(&releases);
		return -ENOMEM;
	}

	pfiles_set_slot(pf, (unsigned int)ret, df);
	mutex_unlock(&pf->op_lock);

	evl_lkl_release_list(&releases);

	return (int)(EVL_LKL_FD_TAG | (unsigned int)ret);
}

static long evl_lkl_fcntl_in(struct evl_lkl_proc_files *pf, int efd,
			     unsigned int cmd, unsigned long arg)
{
	struct evl_domain_file *df;
	struct rpc_fd_fcntl frpc;
	LIST_HEAD(releases);
	unsigned int raw_fd;
	long ret;

	if (!pf || IS_ERR(pf) || !evl_is_lkl_fd(efd))
		return -EBADF;

	raw_fd = (unsigned int)(efd & EVL_LKL_FD_MASK);
	if ((cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) &&
	    (arg & EVL_LKL_FD_TAG))
		arg &= EVL_LKL_FD_MASK;

	mutex_lock(&pf->op_lock);
	frpc.lkl_files = pf->lkl_files;
	frpc.fd = raw_fd;
	frpc.cmd = cmd;
	frpc.arg = arg;
	frpc.dup_cookie = 0;
	frpc.fl = 0;
	ret = evl_lkl_exec_in_host0(rpc_fd_fcntl, &frpc);
	if (ret >= 0) {
		if (cmd == F_SETFL) {
			unsigned long flags;

			raw_spin_lock_irqsave(&pf->lock, flags);
			if (raw_fd < pf->cap && pf->slots[raw_fd])
				WRITE_ONCE(pf->slots[raw_fd]->stub_filp.f_flags,
					   frpc.fl);
			raw_spin_unlock_irqrestore(&pf->lock, flags);
		} else if (cmd == F_DUPFD || cmd == F_DUPFD_CLOEXEC) {
			df = df_lookup(frpc.dup_cookie);
			if (!df || pfiles_ensure_slot(pf, (unsigned int)ret)) {
				struct rpc_fd_close crpc = {
					.lkl_files = pf->lkl_files,
					.fd = (unsigned int)ret,
				};
				evl_lkl_exec_in_host0_collect(rpc_fd_close,
							      &crpc,
							      collect_pending_releases,
							      &releases);
				mutex_unlock(&pf->op_lock);
				evl_lkl_release_list(&releases);
				return df ? -ENOMEM : -EBADF;
			}
			pfiles_set_slot(pf, (unsigned int)ret, df);
			ret = (long)(EVL_LKL_FD_TAG | (unsigned int)ret);
		}
	}
	mutex_unlock(&pf->op_lock);

	return ret;
}

long evl_lkl_sys_open(const char __user *u_path, int flags, int mode)
{
	struct evl_lkl_proc_files *pf;
	char kpath[EVL_LKL_PATH_MAX];
	long n;

	if (!u_path)
		return -EFAULT;

	n = strncpy_from_user(kpath, u_path, sizeof(kpath));
	if (n < 0)
		return n;
	if (n >= (long)sizeof(kpath))
		return -ENAMETOOLONG;

	pf = current_pfiles(true);
	return evl_lkl_open_in(pf, kpath, flags, mode);
}

long evl_lkl_sys_close(int efd)
{
	struct evl_lkl_proc_files *pf = current_pfiles(false);

	return evl_lkl_close_in(pf, efd);
}

long evl_lkl_sys_ioctl(int efd, unsigned int cmd, unsigned long arg)
{
	struct evl_lkl_proc_files *pf = current_pfiles(false);
	struct evl_domain_file *df;
	long ret = -ENOTTY;

	if (!pf || !evl_is_lkl_fd(efd))
		return -EBADF;

	df = pfiles_get_df(pf, (unsigned int)(efd & EVL_LKL_FD_MASK));
	if (!df)
		return -EBADF;

	if (df->fops && df->fops->unlocked_ioctl)
		ret = df->fops->unlocked_ioctl(&df->stub_filp, cmd, arg);

	if (ret == -ENOIOCTLCMD)
		ret = -ENOTTY;

	pfiles_put_df(df);
	return ret;
}

long evl_lkl_sys_read(int efd, char __user *u_buf, size_t size)
{
	struct evl_lkl_proc_files *pf = current_pfiles(false);
	struct evl_domain_file *df;
	loff_t pos = 0;
	long ret;

	if (!pf || !evl_is_lkl_fd(efd))
		return -EBADF;

	df = pfiles_get_df(pf, (unsigned int)(efd & EVL_LKL_FD_MASK));
	if (!df)
		return -EBADF;

	if (!(df->stub_filp.f_mode & FMODE_READ))
		ret = -EBADF;
	else if (!df->fops || !df->fops->read)
		ret = -EINVAL;
	else
		ret = df->fops->read(&df->stub_filp, u_buf, size, &pos);

	pfiles_put_df(df);
	return ret;
}

long evl_lkl_sys_write(int efd, const char __user *u_buf, size_t size)
{
	struct evl_lkl_proc_files *pf = current_pfiles(false);
	struct evl_domain_file *df;
	loff_t pos = 0;
	long ret;

	if (!pf || !evl_is_lkl_fd(efd))
		return -EBADF;

	df = pfiles_get_df(pf, (unsigned int)(efd & EVL_LKL_FD_MASK));
	if (!df)
		return -EBADF;

	if (!(df->stub_filp.f_mode & FMODE_WRITE))
		ret = -EBADF;
	else if (!df->fops || !df->fops->write)
		ret = -EINVAL;
	else
		ret = df->fops->write(&df->stub_filp, u_buf, size, &pos);

	pfiles_put_df(df);
	return ret;
}

long evl_lkl_sys_fcntl(int efd, unsigned int cmd, unsigned long arg)
{
	struct evl_lkl_proc_files *pf = current_pfiles(false);

	return evl_lkl_fcntl_in(pf, efd, cmd, arg);
}

long evl_lkl_sys_dup(int oldfd, int newfd, int flags)
{
	struct evl_lkl_proc_files *pf = current_pfiles(false);

	return evl_lkl_dup_in(pf, oldfd, newfd, flags);
}

static int shm_mmap_proxy(struct file *filp, struct vm_area_struct *vma)
{
	if (!evl_control_factory.fops || !evl_control_factory.fops->mmap)
		return -ENODEV;

	return evl_control_factory.fops->mmap(filp, vma);
}

static const struct file_operations shm_mmap_fops = {
	.mmap = shm_mmap_proxy,
};

/*
 * Map evl_shared_heap into current->mm after authenticating that @ctlfd
 * is an open trusted LKL fd referring to /dev/evl/control in this process.
 * Uses a transient unlinked file with vm_mmap() and never installs any host fd.
 */
long evl_lkl_sys_mmap_shm(int ctlfd, size_t len, __u64 __user *u_addr_out)
{
	struct evl_lkl_proc_files *pf = current_pfiles(false);
	struct evl_domain_file *df;
	struct file *tmp_filp;
	unsigned long addr;
	__u64 addr64;

	if (!u_addr_out)
		return -EFAULT;
	if (!pf || !evl_is_lkl_fd(ctlfd))
		return -EBADF;

	df = pfiles_get_df(pf, (unsigned int)(ctlfd & EVL_LKL_FD_MASK));
	if (!df)
		return -EBADF;

	if (!df->is_control) {
		pfiles_put_df(df);
		return -ENODEV;
	}
	if ((df->stub_filp.f_mode & (FMODE_READ | FMODE_WRITE)) !=
	    (FMODE_READ | FMODE_WRITE)) {
		pfiles_put_df(df);
		return -EACCES;
	}

	tmp_filp = anon_inode_getfile("[evl-shm-map]", &shm_mmap_fops,
				      NULL, O_RDWR);
	if (IS_ERR(tmp_filp)) {
		pfiles_put_df(df);
		return PTR_ERR(tmp_filp);
	}

	addr = vm_mmap(tmp_filp, 0, len, PROT_READ | PROT_WRITE,
		       MAP_SHARED, 0);
	fput(tmp_filp);
	pfiles_put_df(df);

	if (IS_ERR_VALUE(addr))
		return (long)addr;

	addr64 = (__u64)addr;
	if (put_user(addr64, u_addr_out)) {
		vm_munmap(addr, len);
		return -EFAULT;
	}

	return 0;
}

/* ------------------------------------------------ Boot Selftest Wrappers */

struct evl_lkl_proc_files *evl_lkl_selftest_alloc_pfiles(void)
{
	return pfiles_alloc();
}

void evl_lkl_selftest_free_pfiles(struct evl_lkl_proc_files *pf)
{
	pfiles_destroy(pf);
}

int evl_lkl_selftest_open(struct evl_lkl_proc_files *pf,
			  const char *path, int flags)
{
	return evl_lkl_open_in(pf, path, flags, 0);
}

int evl_lkl_selftest_anon_element(struct evl_lkl_proc_files *pf,
				  struct evl_element *e)
{
	const char *name = evl_element_name(e);

	return evl_lkl_install_anon_in(pf, name ? name : e->factory->name,
				       e->factory->fops, e, NULL,
				       O_RDWR | O_CLOEXEC, NULL);
}

int evl_lkl_selftest_dup(struct evl_lkl_proc_files *pf, int efd, int newfd)
{
	return evl_lkl_dup_in(pf, efd, newfd, 0);
}

long evl_lkl_selftest_fcntl(struct evl_lkl_proc_files *pf, int efd,
			    unsigned int cmd, unsigned long arg)
{
	return evl_lkl_fcntl_in(pf, efd, cmd, arg);
}

int evl_lkl_selftest_close(struct evl_lkl_proc_files *pf, int efd)
{
	return evl_lkl_close_in(pf, efd);
}
