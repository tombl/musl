/* The interpreter of dynamically linked programs, which is also their libc. */
#include <elf.h>
#include <stdio.h>
#include <sys/auxv.h>
#include "libc.h"
#include "dynlink.h"

hidden extern const char *__dl_image_path;
hidden int __dl_run(const char *, int, int, char **);

int main(int argc, char **argv)
{
	__dl_image_path = LDSO_PATH;
	if (!getauxval(AT_EXECFD)) {
		dprintf(2, "musl libc (" LDSO_ARCH ")\nRun a dynamically linked program instead.\n");
		return 1;
	}
	return __dl_run((char *)getauxval(AT_EXECFN), getauxval(AT_EXECFD), argc, argv);
}
