/*
 * SPDX-License-Identifier: GPL-2.0
 *
 * Copyright (C) 2018 Philippe Gerum  <rpm@xenomai.org>
 */

#ifndef _EVL_FILE_H
#define _EVL_FILE_H

#include <linux/list.h>
#include <evl/crossing.h>
#include <uapi/evl/syscall-abi.h>

struct file;
struct file_operations;
struct files_struct;
struct evl_element;
struct evl_poll_node;
struct oob_mm_state;

struct evl_file {
	struct file *filp;
	struct evl_crossing crossing;
	struct list_head watchpoints; /* watchpoint->node.next */
	hard_spinlock_t lock;	      /* guards ->watchpoints */
};

struct evl_file_binding {
	struct evl_file efile;
	u32 bind_id;
	u32 bind_gen;
	bool has_efile;
	bool from_lkl_heap;
};

int evl_open_file(struct evl_file *efilp,
		struct file *filp);

void evl_release_file(struct evl_file *efilp);

static inline
void evl_get_fileref(struct evl_file *efilp)
{
	evl_down_crossing(&efilp->crossing);
}

struct evl_file *evl_get_file(unsigned int fd);

static inline
void evl_put_file(struct evl_file *efilp) /* oob */
{
	evl_up_crossing(&efilp->crossing);
}

#define EVL_LKL_PROC_MAX_FDS	4096

static inline bool evl_is_lkl_fd(int fd)
{
	unsigned int u = (unsigned int)fd;

	return (u & ~EVL_LKL_FD_MASK) == EVL_LKL_FD_TAG &&
	       (u & EVL_LKL_FD_MASK) < EVL_LKL_PROC_MAX_FDS;
}

/* Trusted LKL fd lookup and process-table lifecycle (factory_lkl.c). */
struct evl_file *evl_lkl_get_file(unsigned int raw_fd);
int evl_lkl_install_anon_file(const char *name,
			      const struct file_operations *fops,
			      void *priv, int flags,
			      struct evl_file *efilp);
void evl_lkl_cleanup_proc_files(struct oob_mm_state *p);

/* Trusted LKL file syscall entry points (factory_lkl.c). */
long evl_lkl_sys_open(const char __user *u_path, int flags, int mode);
long evl_lkl_sys_close(int efd);
long evl_lkl_sys_ioctl(int efd, unsigned int cmd, unsigned long arg);
long evl_lkl_sys_read(int efd, char __user *u_buf, size_t size);
long evl_lkl_sys_write(int efd, const char __user *u_buf, size_t size);
long evl_lkl_sys_fcntl(int efd, unsigned int cmd, unsigned long arg);
long evl_lkl_sys_dup(int oldfd, int newfd, int flags);
long evl_lkl_sys_mmap_shm(int ctlfd, size_t len, __u64 __user *u_addr_out);

int evl_init_files(void);

void evl_cleanup_files(void);

#endif /* !_EVL_FILE_H */
