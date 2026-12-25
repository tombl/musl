#include "pthread_impl.h"

int __set_thread_area(void *p)
{
#ifdef __PIC__
	/* Dynamic code finds its thread-local storage from here. In a static
	 * program, this is the address of the storage itself. */
	__asm__ volatile(".globaltype __tls_base, i32\n"
			 "local.get %0\n"
			 "global.set __tls_base" :: "r"(p));
#endif
	return __syscall(SYS_set_thread_area, p);
}
