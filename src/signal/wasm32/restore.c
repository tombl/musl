#define _GNU_SOURCE
#include <features.h>
#include <signal.h>
#include <stdint.h>

__attribute__((import_module("linux"), import_name("copy_siginfo")))
int __wasm_copy_siginfo(siginfo_t *);

hidden void __restore(void)
{
}

/* Signal delivery is a synchronous host callback, so there is no native
 * signal frame to restore. Instead, the kernel calls this restorer as the
 * userspace trampoline. It materializes the public objects before invoking
 * the application's handler.
 *
 * C programs also use SA_SIGINFO with a handler that takes only the signal, or
 * nothing. A wasm call traps unless the types match exactly, so call the
 * handler as the type that it was defined with. */
hidden void __restore_rt(uintptr_t fn, int sig)
{
	void (*handler)(int, siginfo_t *, void *) = (void *)fn;
	void (*signal_only)(int) = (void *)fn;
	void (*no_args)(void) = (void *)fn;
	siginfo_t info;

	/* Register state is not representable for a callback made at the wasm
	 * syscall boundary. Keep the context valid and intentionally minimal;
	 * siginfo carries the source information applications depend on. */
	ucontext_t context = {0};

	if (__wasm_copy_siginfo(&info)) return;

	if (__builtin_wasm_test_function_pointer_signature(signal_only))
		signal_only(sig);
	else if (__builtin_wasm_test_function_pointer_signature(no_args))
		no_args();
	else
		handler(sig, &info, &context);
}
