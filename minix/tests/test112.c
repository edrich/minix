/* test112: the libc unwinder (sys/lib/libunwind).
 *
 * Subtest 1: a stack walk through a frame whose call site pushed outgoing
 * arguments and says so with DW_CFA_GNU_args_size, as LLVM's i386 code does
 * at every call in a function with landing pads (all Rust code, for one).
 * The CFA rule at such a call already counts the pushed bytes; the unwinder
 * used to add them to the stack pointer once more in every step, so the
 * caller's frame was looked for at the wrong place and the walk stopped
 * there (Rust backtraces and panics on i386 failed with END_OF_STACK).
 */

#include <sys/types.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unwind.h>

#include "common.h"

int max_error = 4;

#define ARG1	0x1234
#define ARG2	0x5678

int t112_callee(int a, int b);
int t112_pushed_call(void);
int main(void);

/* t112_pushed_call(): calls t112_callee() with pushed arguments (on amd64
 * padding pushed below the return address, which is all the same to the
 * unwinder), described by DW_CFA_GNU_args_size, and returns its value.
 */
#if defined(__i386__)
__asm__(
	"	.text\n"
	"	.globl	t112_pushed_call\n"
	"	.type	t112_pushed_call,@function\n"
	"t112_pushed_call:\n"
	"	.cfi_startproc\n"
	"	pushl	$0x5678\n"
	"	.cfi_adjust_cfa_offset 4\n"
	"	pushl	$0x1234\n"
	"	.cfi_adjust_cfa_offset 4\n"
	"	.cfi_escape 0x2e, 0x08\n"	/* DW_CFA_GNU_args_size 8 */
	"	call	t112_callee\n"
	"	addl	$8, %esp\n"
	"	.cfi_adjust_cfa_offset -8\n"
	"	.cfi_escape 0x2e, 0x00\n"
	"	ret\n"
	"	.cfi_endproc\n"
	"	.size	t112_pushed_call, .-t112_pushed_call\n"
);
#define HAVE_PUSHED_CALL 1
#elif defined(__x86_64__)
__asm__(
	"	.text\n"
	"	.globl	t112_pushed_call\n"
	"	.type	t112_pushed_call,@function\n"
	"t112_pushed_call:\n"
	"	.cfi_startproc\n"
	"	subq	$8, %rsp\n"		/* keeps the call 16-aligned */
	"	.cfi_adjust_cfa_offset 8\n"
	"	pushq	$0\n"
	"	.cfi_adjust_cfa_offset 8\n"
	"	pushq	$0\n"
	"	.cfi_adjust_cfa_offset 8\n"
	"	.cfi_escape 0x2e, 0x10\n"	/* DW_CFA_GNU_args_size 16 */
	"	movl	$0x1234, %edi\n"
	"	movl	$0x5678, %esi\n"
	"	call	t112_callee\n"
	"	addq	$24, %rsp\n"
	"	.cfi_adjust_cfa_offset -24\n"
	"	.cfi_escape 0x2e, 0x00\n"
	"	ret\n"
	"	.cfi_endproc\n"
	"	.size	t112_pushed_call, .-t112_pushed_call\n"
);
#define HAVE_PUSHED_CALL 1
#endif

struct walk {
	int frames;
	int saw_pushed_call;
	int saw_main;
};

static _Unwind_Reason_Code
walk_frame(struct _Unwind_Context *ctx, void *arg)
{
	struct walk *w = arg;
	uintptr_t start;

	w->frames++;
	start = _Unwind_GetRegionStart(ctx);
#ifdef HAVE_PUSHED_CALL
	if (start == (uintptr_t)t112_pushed_call)
		w->saw_pushed_call = 1;
#endif
	if (start == (uintptr_t)main)
		w->saw_main = 1;
	return w->frames < 100 ? _URC_NO_REASON : _URC_END_OF_STACK;
}

__attribute__((noinline, used)) int
t112_callee(int a, int b)
{
	struct walk w = { 0, 0, 0 };

#if defined(__i386__)
	if (a != ARG1 || b != ARG2) e(1);
#endif
	(void)a; (void)b;
	_Unwind_Backtrace(walk_frame, &w);
	if (!w.saw_pushed_call) e(2);
	if (!w.saw_main) e(3);		/* the walk stopped early */
	return ARG1;
}

static void
test_args_size_walk(void)
{
	subtest = 1;
#ifdef HAVE_PUSHED_CALL
	if (t112_pushed_call() != ARG1) e(4);
#endif
}

int
main(void)
{
	start(112);
	test_args_size_walk();
	quit();
	return 0;
}
