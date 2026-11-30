/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>

/*
 * struct lkl_jmp_buf.buf[0..7] layout (x86_64 SysV ABI):
 *   0:  %rbx
 *   8:  %rbp
 *   16: %r12
 *   24: %r13
 *   32: %r14
 *   40: %r15
 *   48: caller %rsp (post-ret)
 *   56: return %rip
 */

	.text

/* void evl_lkl_jmp_buf_set(struct lkl_jmp_buf *jmpb, void (*f)(void)) */
SYM_FUNC_START(evl_lkl_jmp_buf_set)
	movq %rbx,  0(%rdi)
	movq %rbp,  8(%rdi)
	movq %r12, 16(%rdi)
	movq %r13, 24(%rdi)
	movq %r14, 32(%rdi)
	movq %r15, 40(%rdi)
	leaq 8(%rsp), %rax
	movq %rax, 48(%rdi)
	movq (%rsp), %rax
	movq %rax, 56(%rdi)
	subq $8, %rsp
	call *%rsi
	addq $8, %rsp
	ret
SYM_FUNC_END(evl_lkl_jmp_buf_set)

/* int evl_lkl_setjmp(struct lkl_jmp_buf *jmpb) */
SYM_FUNC_START(evl_lkl_setjmp)
	movq %rbx,  0(%rdi)
	movq %rbp,  8(%rdi)
	movq %r12, 16(%rdi)
	movq %r13, 24(%rdi)
	movq %r14, 32(%rdi)
	movq %r15, 40(%rdi)
	leaq 8(%rsp), %rdx
	movq %rdx, 48(%rdi)
	movq (%rsp), %rdx
	movq %rdx, 56(%rdi)
	xorl %eax, %eax
	ret
SYM_FUNC_END(evl_lkl_setjmp)

/* void evl_lkl_longjmp(struct lkl_jmp_buf *jmpb, int val) */
SYM_FUNC_START(evl_lkl_longjmp)
	movq  0(%rdi), %rbx
	movq  8(%rdi), %rbp
	movq 16(%rdi), %r12
	movq 24(%rdi), %r13
	movq 32(%rdi), %r14
	movq 40(%rdi), %r15
	movq 48(%rdi), %rsp
	movl %esi, %eax
	testl %eax, %eax
	jnz 1f
	movl $1, %eax
1:	jmp *56(%rdi)
SYM_FUNC_END(evl_lkl_longjmp)

/*
 * void evl_lkl_call_on_stack(void *stack_top, struct lkl_jmp_buf *exit_jb,
 *                            void (*fn)(void *), void *arg)
 *
 * Saves the caller's original (16KB kthread) stack & callee-saved registers
 * into @exit_jb, switches %rsp to @stack_top (64KB EVL stack), and calls
 * fn(arg). Both a normal return from fn(arg) and an evl_lkl_longjmp(exit_jb, 1)
 * from thread_exit() unwind cleanly back to the caller on the original stack.
 */
SYM_FUNC_START(evl_lkl_call_on_stack)
	movq %rbx,  0(%rsi)
	movq %rbp,  8(%rsi)
	movq %r12, 16(%rsi)
	movq %r13, 24(%rsi)
	movq %r14, 32(%rsi)
	movq %r15, 40(%rsi)
	leaq 8(%rsp), %rax
	movq %rax, 48(%rsi)
	movq (%rsp), %rax
	movq %rax, 56(%rsi)

	/* Keep exit_jb across fn(arg) in callee-saved %rbx */
	movq %rsi, %rbx

	/* Switch to the 64KB EVL stack (16-byte aligned before call) */
	andq $-16, %rdi
	movq %rdi, %rsp
	xorl %ebp, %ebp

	/* Invoke fn(arg) */
	movq %rcx, %rdi
	call *%rdx

	/* Normal return path: restore caller context from exit_jb (%rbx) */
	movq  8(%rbx), %rbp
	movq 16(%rbx), %r12
	movq 24(%rbx), %r13
	movq 32(%rbx), %r14
	movq 40(%rbx), %r15
	movq 48(%rbx), %rsp
	movq 56(%rbx), %rcx
	movq  0(%rbx), %rbx
	jmp *%rcx
SYM_FUNC_END(evl_lkl_call_on_stack)
