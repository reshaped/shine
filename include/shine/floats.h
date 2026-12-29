#ifndef SHINE_FLOATS_H
#define SHINE_FLOATS_H

#if defined(__sh__) && (!defined(__LITTLE_ENDIAN__) || \
                        (!defined(__SH4_SINGLE__) && !defined(__SH4_SINGLE_ONLY__)))
#error "Build Shine and its callers with -ml and -m4-single or -m4-single-only"
#endif

// -m4-single and -m4-single-only pass floats in different registers, and the
// linker doesn't check. So a function that takes floats gets a different
// symbol under -m4-single. A caller built with the wrong option then fails to
// link.
#ifdef __SH4_SINGLE__
#define SHINE_TAKES_FLOATS(name) __asm__("_" #name "_m4_single")
#else
#define SHINE_TAKES_FLOATS(name)
#endif

#endif
