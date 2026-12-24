#ifndef WASM_CALLBACK_H
#define WASM_CALLBACK_H

#include <features.h>
#include <stdint.h>

#ifdef __wasm__
/* Calls f(arg), also if f lacks the parameter or the result. */
hidden uintptr_t __call_callback(void *f, void *arg);
#define CALL_CALLBACK(f, arg) __call_callback((void *)(f), arg)
#define CALL_CALLBACK_VOID(f) __call_callback((void *)(f), 0)
#else
#define CALL_CALLBACK(f, arg) ((f)(arg))
#define CALL_CALLBACK_VOID(f) ((f)())
#endif

#endif
