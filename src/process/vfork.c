#define _GNU_SOURCE
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include "syscall.h"

pid_t vfork(void)
{
	/* vfork syscall cannot be made from C code */
#ifdef __wasm__
	return __syscall_ret(-ENOSYS);
#elif defined(SYS_fork)
	return syscall(SYS_fork);
#else
	return syscall(SYS_clone, SIGCHLD, 0);
#endif
}
