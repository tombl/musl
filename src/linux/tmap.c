#define _GNU_SOURCE
#include <sys/tmap.h>
#include <stdint.h>
#include "syscall.h"

#ifdef SYS_tmap
/* struct tmap_args in the kernel's asm/tmap.h */
struct tmap_args {
	int32_t fd;
	uint32_t flags;
	uint64_t offset, length, slot, slots, data;
};

tmap_slot tmap(tmap_slot slot, size_t slots, int flags, int fd, off_t offset, size_t length, void *data)
{
	struct tmap_args args = {
		.fd = fd, .flags = flags,
		.offset = offset, .length = length,
		.slot = (uintptr_t)slot, .slots = slots,
		.data = (uintptr_t)data,
	};
	return (tmap_slot)syscall(SYS_tmap, &args, sizeof args);
}

int tunmap(tmap_slot slot, size_t slots, int flags)
{
	return syscall(SYS_tunmap, slot, slots, flags);
}
#endif
