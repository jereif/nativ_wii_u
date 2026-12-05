/* The runtime's thread-local variables, on a host with or without thread-local storage.
 *
 *   RT_THREAD_LOCAL(type, name, initial)    declares it (at file or block scope, static)
 *   #define name RT_TL(name)                 then every use of name is the calling thread's own
 *
 * With __thread (PC) that is a plain static __thread variable, as before. Without it (the Wii U: an RPX can't carry
 * thread-local storage, elf2rpl refuses its TPREL relocations; rt.h's RECOMP_NO_TLS) each variable gets a key on its
 * first use and each thread a zeroed table of slots (the platform's rt_tls_get: a coreinit thread-specific slot), each
 * slot set to the initial value on the thread's first read of it. */
#ifndef RT_TLS_H
#define RT_TLS_H
#include "rt.h"
#if defined(RECOMP_NO_TLS)
void *rt_tls_get(int *key, unsigned size, const void *init);
#define RT_THREAD_LOCAL(T, name, init) typedef T name##_tl_t_; static int name##_tl_key_ = -1; static const name##_tl_t_ name##_tl_init_ = init;
#define RT_TL(name) (*(name##_tl_t_ *)rt_tls_get(&name##_tl_key_, sizeof(name##_tl_t_), &name##_tl_init_))
#else
#define RT_THREAD_LOCAL(T, name, init) static __thread T name##_tl_ = init;
#define RT_TL(name) name##_tl_
#endif
#endif
