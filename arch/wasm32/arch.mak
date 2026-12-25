CC = clang
CFLAGS += --target=wasm32 -matomics -mbulk-memory
LDFLAGS =
CROSS_COMPILE = llvm-
LIBCC =

# longjmp is implemented with LLVM's Wasm SjLj lowering. __wasm_longjmp uses
# __builtin_wasm_throw, and any musl translation unit that itself calls longjmp
# (siglongjmp) must be compiled with the pass enabled so the call is rewritten.
# Scoped to these objects so the rest of libc stays free of the Wasm
# exception-handling feature; a guest only requires it if it uses setjmp.
#
# Only wasm_longjmp.c (the __builtin_wasm_throw helper) and siglongjmp.c (which
# calls longjmp) go through the pass. setjmp.c and longjmp.c are excluded: the
# setjmp/longjmp helpers are plain memory writes, and running the pass over the
# real setjmp/longjmp definitions rejects the _setjmp/_longjmp weak aliases as
# "indirect use of setjmp" or collides with the __wasm_longjmp symbol.
WASM_SJLJ_OBJS = \
	obj/src/setjmp/wasm32/wasm_longjmp.o obj/src/setjmp/wasm32/wasm_longjmp.lo \
	obj/src/signal/wasm32/siglongjmp.o obj/src/signal/wasm32/siglongjmp.lo
$(WASM_SJLJ_OBJS): CFLAGS_ALL += -mllvm -wasm-enable-sjlj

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
