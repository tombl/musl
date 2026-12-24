#include <stdint.h>
#include "wasm_callback.h"

/* C programs hand over a callback whose type isn't quite the declared one:
 * pthread_mutex_unlock, which returns an int, as a cleanup handler, or a
 * thread's start function without its parameter. Native calls allow that. A
 * wasm call traps unless the types match exactly, so find the function's type
 * and call it as that. */
uintptr_t __call_callback(void *f, void *arg)
{
	uintptr_t (*full)(void *) = (uintptr_t (*)(void *))f;
	uintptr_t (*no_arg)(void) = (uintptr_t (*)(void))f;
	void (*no_result)(void *) = (void (*)(void *))f;
	void (*neither)(void) = (void (*)(void))f;

	if (__builtin_wasm_test_function_pointer_signature(no_arg))
		return no_arg();
	if (__builtin_wasm_test_function_pointer_signature(no_result))
		return no_result(arg), 0;
	if (__builtin_wasm_test_function_pointer_signature(neither))
		return neither(), 0;
	return full(arg);
}
