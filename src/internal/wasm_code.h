#ifndef WASM_CODE_H
#define WASM_CODE_H

#include <stdint.h>

/* See the kernel's uapi/asm/code.h. */
struct wasm_code_link {
	int32_t from;
	uint32_t value;
};

#define WASM_CODE_VALUE   (-1)
#define WASM_CODE_CELL    (-2)
#define WASM_CODE_SELF    (-3)
#define WASM_CODE_PROCESS (-4)
#define WASM_CODE_ENTRY   (-5)

struct wasm_code_load {
	uint64_t code, size;
	int32_t fd;
	uint32_t flags;
	uint64_t links;
	uint32_t nr_imports, nr_slots, first_slot, table_base, table_size, pad;
};

#endif
