/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _EVL_LKL_H
#define _EVL_LKL_H

#include <linux/types.h>
#include <linux/time64.h>

struct rb_node;
struct rb_root;

/* L0 stateless helpers exported by lkl_blob.o */
int lkl_evl_strcmp(const char *a, const char *b);
void lkl_evl_rb_insert_color(struct rb_node *node, struct rb_root *root);
unsigned long lkl_evl_find_first_bit(const unsigned long *addr,
				     unsigned long size);
struct timespec64 lkl_evl_ns_to_timespec64(s64 nsec);
int lkl_evl_strncmp(const char *a, const char *b, size_t count);
char *lkl_evl_strncpy(char *dest, const char *src, size_t count);
char *lkl_evl_strsep(char **s, const char *ct);
long lkl_evl_simple_strtol(const char *cp, char **endp, unsigned int base);
u64 lkl_evl_hashlen_string(const void *salt, const char *name);
void lkl_evl_rb_erase(struct rb_node *node, struct rb_root *root);
struct rb_node *lkl_evl_rb_next(const struct rb_node *node);
void lkl_evl_rb_replace_node(struct rb_node *victim, struct rb_node *new,
			     struct rb_root *root);
unsigned long lkl_evl_find_first_zero_bit(const unsigned long *addr,
					  unsigned long size);
unsigned long lkl_evl_int_sqrt(unsigned long x);

#define evl_ktime_to_timespec64(kt)	lkl_evl_ns_to_timespec64(kt)

/*
 * ABI-compatible declarations matching lkl/arch/lkl/include/uapi/asm/host_ops.h
 * (all 42 fields in exact order).
 */
struct lkl_mutex;
struct lkl_sem;
struct lkl_tls_key;
struct lkl_dev_pci_ops;

typedef unsigned long lkl_thread_t;

struct lkl_jmp_buf {
	unsigned long buf[128];
};

enum lkl_prot {
	LKL_PROT_NONE = 0,
	LKL_PROT_READ = 1,
	LKL_PROT_WRITE = 2,
	LKL_PROT_EXEC = 4,
};

struct lkl_host_operations {
	const char *virtio_devices;

	void (*print)(const char *str, int len);
	void (*panic)(void);

	struct lkl_sem *(*sem_alloc)(int count);
	void (*sem_free)(struct lkl_sem *sem);
	void (*sem_up)(struct lkl_sem *sem);
	void (*sem_down)(struct lkl_sem *sem);

	struct lkl_mutex *(*mutex_alloc)(int recursive);
	void (*mutex_free)(struct lkl_mutex *mutex);
	void (*mutex_lock)(struct lkl_mutex *mutex);
	void (*mutex_unlock)(struct lkl_mutex *mutex);

	lkl_thread_t (*thread_create)(void (*f)(void *), void *arg);
	void (*thread_detach)(void);
	void (*thread_exit)(void);
	int (*thread_join)(lkl_thread_t tid);
	lkl_thread_t (*thread_self)(void);
	int (*thread_equal)(lkl_thread_t a, lkl_thread_t b);
	void *(*thread_stack)(unsigned long *size);

	struct lkl_tls_key *(*tls_alloc)(void (*destructor)(void *));
	void (*tls_free)(struct lkl_tls_key *key);
	int (*tls_set)(struct lkl_tls_key *key, void *data);
	void *(*tls_get)(struct lkl_tls_key *key);

	void *(*mem_alloc)(unsigned long);
	void (*mem_free)(void *);
	void *(*page_alloc)(unsigned long size);
	void (*page_free)(void *addr, unsigned long size);

	unsigned long long (*time)(void);

	void *(*timer_alloc)(void (*fn)(void));
	int (*timer_set_oneshot)(void *timer, unsigned long delta);
	void (*timer_free)(void *timer);

	void *(*ioremap)(long addr, int size);
	int (*iomem_access)(const volatile void *addr, void *val, int size,
			    int write);

	void (*jmp_buf_set)(struct lkl_jmp_buf *jmpb, void (*f)(void));
	void (*jmp_buf_longjmp)(struct lkl_jmp_buf *jmpb, int val);

	void *(*memcpy)(void *dest, const void *src, unsigned long count);
	void *(*memset)(void *s, int c, unsigned long count);
	void *(*memmove)(void *dest, const void *src, unsigned long count);

	void *(*mmap)(void *addr, unsigned long size, enum lkl_prot prot);
	int (*munmap)(void *addr, unsigned long size);

	void (*shmem_init)(unsigned long size);
	void *(*shmem_mmap)(void *addr, unsigned long pg_off, unsigned long size,
			    enum lkl_prot prot);

	struct lkl_dev_pci_ops *pci_ops;
};

/* LKL entry points exported by lkl_blob.o */
int lkl_init(struct lkl_host_operations *lkl_ops);
int lkl_start_kernel(const char *cmd_line, ...);
long lkl_sys_halt(void);
void lkl_cleanup(void);
int lkl_is_running(void);
long lkl_syscall(long no, long *params);
int lkl_evl_selftest(unsigned long ram_start, unsigned long ram_end);

/* LKL VFS & per-process fd table entry points (lkl/arch/lkl/kernel/evl_vfs.c) */
typedef void (*lkl_evl_release_cb_t)(u64 domain_cookie);
int lkl_evl_vfs_init(lkl_evl_release_cb_t release_cb);
int lkl_evl_node_register(const char *relpath, unsigned int mode,
			  u64 node_token, int *minor_out);
int lkl_evl_node_unregister(const char *relpath, int minor);
int lkl_evl_node_exists(const char *relpath);
void *lkl_evl_files_alloc(void);
void lkl_evl_files_put(void *lkl_files);
int lkl_evl_fd_open(void *lkl_files, const char *path, int flags, int mode,
		    u64 *node_token_out, unsigned int *fl_out);
int lkl_evl_fd_bind_cookie(void *lkl_files, unsigned int fd, u64 cookie);
int lkl_evl_fd_anon(void *lkl_files, const char *name, int flags, u64 cookie,
		    unsigned int *fl_out);
int lkl_evl_fd_close(void *lkl_files, unsigned int fd);
int lkl_evl_fd_dup(void *lkl_files, unsigned int oldfd, int newfd, int flags,
		   u64 *cookie_out, unsigned int *fl_out);
long lkl_evl_fd_fcntl(void *lkl_files, unsigned int fd, unsigned int cmd,
		      unsigned long arg, u64 *dup_cookie_out,
		      unsigned int *fl_out);

/* Callback invoked by LKL __fput() on last file reference drop (factory_lkl.c) */
void evl_lkl_on_file_release(u64 domain_cookie);

/* x86_64 non-local jump & 64KB stack-switch helpers (kernel/evl/lkl_jmpbuf.S) */
void evl_lkl_jmp_buf_set(struct lkl_jmp_buf *jmpb, void (*f)(void));
int evl_lkl_setjmp(struct lkl_jmp_buf *jmpb) __attribute__((returns_twice));
void evl_lkl_longjmp(struct lkl_jmp_buf *jmpb, int val);
void evl_lkl_call_on_stack(void *stack_top, struct lkl_jmp_buf *exit_jb,
			   void (*fn)(void *), void *arg);

/* Host services lkl.o depends on, implemented in kernel/evl/lkl_host.c. */
int lkl_printf(const char *fmt, ...);
void lkl_bug(const char *fmt, ...);

/* EVL LKL bootstrap, runtime RPC gate, and private heap (kernel/evl/lkl_host.c). */
int evl_lkl_init(void);
int evl_lkl_cleanup(void);
bool evl_lkl_is_parked(void);
bool evl_lkl_is_ready(void);
long evl_lkl_exec_in_host0(long (*fn)(void *), void *arg);
long evl_lkl_exec_in_host0_collect(long (*fn)(void *), void *arg,
				   void (*collect_locked)(void *),
				   void *collect_ctx);
void *evl_lkl_zalloc(size_t size);
void evl_lkl_free(void *ptr);

#endif /* !_EVL_LKL_H */
