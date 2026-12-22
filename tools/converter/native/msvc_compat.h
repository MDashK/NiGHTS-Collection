/* For the port's sources built with Visual Studio (build.cmd includes this first): GCC's atomic
 * builtins, which src/audio/scsp.cpp uses between the Vita's threads. Here one thread runs it. */
#pragma once
#ifdef __cplusplus
#define __ATOMIC_RELAXED 0
#define __ATOMIC_ACQUIRE 2
#define __ATOMIC_RELEASE 3
#define __ATOMIC_SEQ_CST 5
#define __atomic_load_n(p, order) (*(p))
#define __atomic_store_n(p, v, order) (void)(*(p) = (v))
#define __atomic_thread_fence(order) ((void)0)
#endif
