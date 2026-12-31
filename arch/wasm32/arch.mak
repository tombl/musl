CC = clang
CFLAGS += --target=wasm32-unknown-linux-musl -matomics -mbulk-memory
LDFLAGS =
CROSS_COMPILE = llvm-

# The kernel starts the loader in an empty address space, so it's linked at a
# fixed address like a static program. It must accept as much memory as any
# program may ask for; the kernel applies the program's own limit. Its ELF tables
# hold file offsets, which wasm-opt would leave wrong.
LDSO_LINK = -static --no-wasm-opt -Wl,--export-dynamic -Wl,-soname,libc.so \
	-Wl,--max-memory=$(shell echo $$((65536*65536)))

# On Linux, LLVM lowers calls of setjmp and longjmp to calls of the helpers here
# and a wasm exception. It rejects the functions of that name themselves, which
# are plain memory writes, as an "indirect use".
WASM_NO_SJLJ_OBJS = $(foreach o,setjmp longjmp,obj/src/setjmp/wasm32/$(o).o obj/src/setjmp/wasm32/$(o).lo)
$(WASM_NO_SJLJ_OBJS): CFLAGS_ALL += -mllvm -wasm-enable-sjlj=false

# mallocng's stand-ins for mmap, munmap and mremap are macros in its own glue.h.
# A program that calls the real functions must still fail to link.
all: obj/no-mmap
obj/no-mmap: lib/libc.a
	for f in mmap munmap mremap; do \
		echo "void $$f(void); void _start(void) { $$f(); }" | \
		$(CC) $(CFLAGS) -nostdlib -x c - -x none lib/libc.a -o $@.wasm 2>$@.log; \
		grep -q "undefined symbol: $$f$$" $@.log || { \
			echo "a program that calls $$f() links" >&2; cat $@.log >&2; exit 1; }; \
	done
	touch $@
