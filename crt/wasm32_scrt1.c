/*
 * A dynamically linked program's entry point, which the interpreter calls.
 * Clang names main() for its parameters, so go through each of the names.
 */
#include <features.h>

void __wasm_call_ctors(void);
weak int __main_argc_argv_envp(int, char **, char **);

static int argc;
static char **argv, **envp;

weak int __main_argc_argv(int c, char **v)
{
	return __main_argc_argv_envp(c, v, envp);
}

weak int __main_void(void)
{
	return __main_argc_argv(argc, argv);
}

int _start(int c, char **v, char **e)
{
	argc = c;
	argv = v;
	envp = e;
	__wasm_call_ctors();
	return __main_void();
}
