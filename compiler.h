#ifndef BASE_COMPILER_H_
#define BASE_COMPILER_H_

// Request forced inlining on supported compilers, rather than only the language
// semantics of inline. Use selectively on measured hot paths; whether a call
// can be inlined still depends on the compiler. Other compilers use ordinary
// inline.
#if defined(_MSC_VER)
#define BASE_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define BASE_INLINE inline __attribute__((always_inline))
#else
#define BASE_INLINE inline
#endif

// A lambda's parameter list accepts an attribute, but not the inline keyword.
#if defined(__GNUC__) || defined(__clang__)
#define BASE_LAMBDA_INLINE __attribute__((always_inline))
#else
#define BASE_LAMBDA_INLINE
#endif

// Task and socket dispatch optimizations measured on 32-bit ARM Linux with GCC.
// Clang also defines __GNUC__. AArch64 uses __aarch64__ instead of __arm__.
#if defined(__linux__) && defined(__arm__) && defined(__GNUC__) && \
    !defined(__clang__)
#define BASE_LINUX_ARM32_GCC 1
#else
#define BASE_LINUX_ARM32_GCC 0
#endif

// Let ARM GCC decide whether to inline SubmitTask. Forcing this outer
// call regressed coroutine posts even when inlining the inner emplacement
// improved ordinary posts.
#if defined(_MSC_VER) || defined(__clang__)
#define BASE_TASK_INLINE BASE_INLINE
#else
#define BASE_TASK_INLINE inline
#endif

#endif  // BASE_COMPILER_H_
