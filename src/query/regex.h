#ifndef NOSQLITE_REGEX_H
#define NOSQLITE_REGEX_H

/*
 * Small backtracking regular expression engine for $regex (regex.h does not
 * exist on Windows, and PCRE would be a dependency).
 *
 * Supported: literals and escapes, ".", classes [a-z] [^...] with \d \w \s,
 * anchors ^ $ \A \z \Z, word boundaries \b \B, groups ( ) and (?: ),
 * alternation |, quantifiers * + ? {n} {n,} {n,m} and their lazy forms.
 * Options: i (ASCII case-insensitive), m (multi-line anchors), s (dot matches
 * newline), x (ignore spaces and # comments in the pattern), u (accepted).
 * "." and negated classes consume whole UTF-8 characters.
 * Not supported (compile error): backreferences, lookaround, named groups.
 *
 * Matching is bounded by a step limit, so a pathological pattern such as
 * (a*)*b cannot hang the server: the search reports REGEX_TOO_COMPLEX.
 */

#include <stdbool.h>
#include <stddef.h>

typedef struct Regex Regex;

#define REGEX_STEP_LIMIT 2000000L

#define REGEX_MATCH 1
#define REGEX_NO_MATCH 0
#define REGEX_TOO_COMPLEX (-1)

/* Returns 0 on success; otherwise fills errbuf with a message. */
int regex_compile(const char *pattern, size_t len, const char *options, Regex **out, char *errbuf,
                  size_t errlen);

/* Unanchored search (like PCRE): REGEX_MATCH, REGEX_NO_MATCH or
 * REGEX_TOO_COMPLEX when the step limit was reached. */
int regex_search(const Regex *re, const char *subject, size_t len);

void regex_free(Regex *re);

#endif /* NOSQLITE_REGEX_H */
