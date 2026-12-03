#ifndef NOSQLITE_COMPAT_H
#define NOSQLITE_COMPAT_H

/* printf-style format checking. On mingw "printf" means the Microsoft
 * format (no %zu); the builds use mingw's C99 stdio, so check against that. */
#if defined(__MINGW32__)
#define NS_FORMAT_PRINTF(fmt, args) __attribute__((format(gnu_printf, fmt, args)))
#elif defined(__GNUC__)
#define NS_FORMAT_PRINTF(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define NS_FORMAT_PRINTF(fmt, args)
#endif

#endif /* NOSQLITE_COMPAT_H */
