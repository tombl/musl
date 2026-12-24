#define _BSD_SOURCE
#include <unistd.h>
#include <errno.h>
#include "syscall.h"

#ifdef __wasm__
#include "pthread_impl.h"

extern void __heap_end; // synthesised by linker

/* The kernel's break: the end of the memory, which starts beyond __heap_end. */
static uintptr_t limit;

static void *current = &__heap_end;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * The kernel grows the memory, so that it counts the pages before the program
 * has them and can refuse. As elsewhere, it returns the old break if it does.
 */
static int _brk(void *end) {
	if (end < current) goto fail;

	if ((uintptr_t)end > limit) {
		uintptr_t new = __syscall(SYS_brk, end);
		if (new > -4096UL || (uintptr_t)end > new) goto fail;
		limit = new;
	}
	current = end;

	return 0;
fail:
	errno = ENOMEM;
	return -1;
}

int brk(void *end) {
	if (pthread_mutex_lock(&mutex) != 0) a_crash();
	int ret = _brk(end);
	pthread_mutex_unlock(&mutex);
	return ret;
}

void *sbrk(intptr_t inc) {
	if (pthread_mutex_lock(&mutex) != 0) a_crash();
	void *old = current;
	int ret = _brk(current + inc);
	pthread_mutex_unlock(&mutex);
	return ret == 0 ? old : (void *)-1;
}

#else
int brk(void *end)
{
	return __syscall_ret(-ENOMEM);
}
#endif
