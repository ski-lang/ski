#ifndef SKI_RUNTIME_TLS_H
#define SKI_RUNTIME_TLS_H

/*
 * dlopen()'d shared libraries (e.g. the embed bytecode runtime) must not use
 * initial-exec TLS.  Use global-dynamic on ELF targets so the loader can
 * allocate TLS at dlopen time.
 */
#if defined(__ELF__) && (defined(__GNUC__) || defined(__clang__))
#define SKI_THREAD_LOCAL thread_local __attribute__((tls_model("global-dynamic")))
#else
#define SKI_THREAD_LOCAL thread_local
#endif

#endif
