/* dlsym cannot see who called it, so this names the caller's file: the linker
 * defines __dso_handle in each. The declaration has a name of its own because
 * programs declare that one with various types. */
extern __attribute__((__visibility__("hidden"))) const char
	__rtld_next[] __asm__("__dso_handle");
#define RTLD_NEXT    ((void *)__rtld_next)
