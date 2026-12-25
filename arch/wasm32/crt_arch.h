#include "process_args.h"
#include "syscall.h"

#if defined(START_is_start) && defined(__PIC__)

/* The loader passes the arguments as on the stack of an ELF program. */
int __libc_start_main(int (*)(int, char **, char **), int, char **,
	void (*)(), void (*)(), void (*)());
int __main_void(void);
int __main_argc_argv(int, char **);
weak int __main_argc_argv_envp(int, char **, char **);

static struct { int argc; char **argv, **envp; } main_args;

weak int __main_argc_argv(int argc, char **argv)
{
	return __main_argc_argv_envp(argc, argv, main_args.envp);
}

weak int __main_void(void)
{
	return __main_argc_argv(main_args.argc, main_args.argv);
}

static int start_main(int argc, char **argv, char **envp)
{
	main_args.argc = argc;
	main_args.argv = argv;
	main_args.envp = envp;
	return __main_void();
}

void _start(long *p)
{
	__libc_start_main(start_main, p[0], (void *)(p+1), 0, 0, 0);
}

#else

// The wasm process ABI caps the complete argument blob at four 64 KiB pages.
static char args_buf[65536 * 4];
hidden struct wasm_process_args *__wasm_process_args = (void*)args_buf;

#ifdef START_is_dlstart
/* The linker placed this file at a fixed address, so there is no stage 1. */
hidden void __dls2(unsigned char *base, size_t *sp);
hidden void _dlstart(void) {
	if (__syscall(SYS_wasm_get_args, __wasm_process_args,
	    sizeof(args_buf)) < 0) __builtin_trap();

	/* Stage 2 wants argc right before argv, as on the stack of an ELF
	 * program. The kernel may have put it there, so read it first. */
	int argc = __wasm_process_args->argc;
	size_t *sp = (size_t *)__wasm_process_args->argv - 1;
	*sp = argc;
	__dls2(0, sp);
}
#endif

#ifdef START_is_start
#define CRT_ARCH_NO_START_C
void __wasm_call_ctors(void);
int __main_void(void);
hidden void _start(void) {
	if (__syscall(SYS_wasm_get_args, __wasm_process_args,
	    sizeof(args_buf)) < 0) __builtin_trap();

	__init_libc(__wasm_process_args->envp, __wasm_process_args->argv[0]);
	__libc_start_init();
	__wasm_call_ctors();

	exit(__main_void());
}
#endif

#endif
