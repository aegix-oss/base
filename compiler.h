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

#endif  // BASE_COMPILER_H_
