#include <criterion/criterion.h>
#include <string.h>

#include "platform/platform.h"
#include "query/regex.h"

static int search(const char *pattern, const char *options, const char *subject)
{
    Regex *re = NULL;
    char err[128];
    cr_assert_eq(regex_compile(pattern, strlen(pattern), options, &re, err, sizeof(err)), 0, "%s: %s", pattern,
                 err);
    int r = regex_search(re, subject, strlen(subject));
    regex_free(re);
    return r;
}

static void yes(const char *pattern, const char *options, const char *subject)
{
    cr_assert_eq(search(pattern, options, subject), REGEX_MATCH, "/%s/%s should match \"%s\"", pattern, options,
                 subject);
}

static void no(const char *pattern, const char *options, const char *subject)
{
    cr_assert_eq(search(pattern, options, subject), REGEX_NO_MATCH, "/%s/%s should not match \"%s\"", pattern,
                 options, subject);
}

static void bad(const char *pattern, const char *options, const char *fragment)
{
    Regex *re = NULL;
    char err[128] = {0};
    cr_assert_neq(regex_compile(pattern, strlen(pattern), options, &re, err, sizeof(err)), 0, "accepted /%s/",
                  pattern);
    cr_assert_null(re);
    cr_assert_not_null(strstr(err, fragment), "/%s/: %s", pattern, err);
}

Test(regex, literals_and_anchors)
{
    yes("abc", "", "xxabcxx");
    no("abd", "", "xxabcxx");
    yes("", "", "anything");
    yes("", "", "");
    yes("^an", "", "ana");
    no("^an", "", "banana");
    yes("na$", "", "banana");
    yes("na$", "", "banana\n");
    no("^b", "", "a\nb");
    yes("^b", "m", "a\nb");
    yes("a$", "m", "a\nb");
    yes("\\Aan", "", "ana");
    no("a\\z", "", "a\n");
    yes("a\\Z", "", "a\n");
}

Test(regex, dot_classes_and_escapes)
{
    yes("a.c", "", "abc");
    no("a.c", "", "a\nc");
    yes("a.c", "s", "a\nc");
    yes("^.$", "", "\xC3\xA7"); /* one UTF-8 character */
    yes("^[^a]$", "", "\xC3\xA7");
    yes("^[\xC3\xA7\xC3\xA3]+$", "", "\xC3\xA3\xC3\xA7");
    yes("^[a-c]+$", "", "abcabc");
    no("^[a-c]+$", "", "abcd");
    yes("^[^0-9]+$", "", "abc");
    no("^[^0-9]+$", "", "ab1");
    yes("^\\d{3}-\\d{4}$", "", "555-1234");
    no("^\\d{3}-\\d{4}$", "", "55-1234");
    yes("^[\\w.]+@[\\w.]+$", "", "ana.b@mail.com");
    yes("^\\s*x\\S$", "", " \t xy");
    yes("^[]a]+$", "", "]a]");
    yes("^[a\\-z]+$", "", "a-z");
    yes("\\.", "", "a.b");
    no("\\.", "", "ab");
    yes("\\\\", "", "a\\b");
    yes("\\x41", "", "A");
    yes("a\\tb", "", "a\tb");
}

Test(regex, case_insensitive)
{
    yes("AnA", "i", "ana");
    yes("^[A-Z]+$", "i", "xyz");
    yes("^[a-z]+$", "i", "XYZ");
    no("AnA", "", "ana");
    yes("^an", "i", "ANA MARIA");
}

Test(regex, quantifiers_groups_and_alternation)
{
    no("^a{2,3}$", "", "a");
    yes("^a{2,3}$", "", "aa");
    yes("^a{2,3}$", "", "aaa");
    no("^a{2,3}$", "", "aaaa");
    yes("^a{2,}$", "", "aaaaaa");
    yes("^a{2}$", "", "aa");
    yes("x{", "", "x{");            /* not a quantifier: literal brace */
    yes("^colou?r$", "", "color");
    yes("^colou?r$", "", "colour");
    yes("^a+?b$", "", "aaab");
    yes("^(cat|dog)s?$", "", "dogs");
    no("^(cat|dog)s?$", "", "cow");
    yes("^(?:ab)+$", "", "ababab");
    no("^(?:ab)+$", "", "ababa");
    yes("^(a|b?)*c$", "", "ababc"); /* nullable alternative inside a loop */
    yes("^(a*)*$", "", "aaaa");
    yes("\\bana\\b", "", "a ana b");
    no("\\bana\\b", "", "banana");
    yes("\\Bnan", "", "banana");
}

Test(regex, extended_mode)
{
    yes("^ a b  c # comment\n $", "x", "abc");
    no("^a b$", "", "ab");
}

Test(regex, invalid_patterns)
{
    bad("(", "", "missing )");
    bad("a)", "", "unmatched )");
    bad("[a", "", "missing terminating ]");
    bad("*a", "", "nothing to repeat");
    bad("a**", "", "nothing to repeat");
    bad("(a)\\1", "", "backreferences");
    bad("(?=x)", "", "unsupported group");
    bad("a{3,1}", "", "out of order");
    bad("a{2000}", "", "too large");
    bad("[z-a]", "", "out of order");
    bad("\\q", "", "unrecognized escape");
    bad("a", "z", "invalid flag");
}

Test(regex, pathological_patterns_hit_the_step_limit)
{
    const char *subject = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    int64_t start = plat_monotonic_ms();
    cr_assert_eq(search("(a*)*b", "", subject), REGEX_TOO_COMPLEX);
    cr_assert_eq(search("(a|a)*b", "", subject), REGEX_TOO_COMPLEX);
    cr_assert_eq(search("^(x+x+)+y$", "", "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"), REGEX_TOO_COMPLEX);
    cr_assert_lt(plat_monotonic_ms() - start, 10000, "the step limit must stop the search quickly");

    /* A long but simple search is fine. */
    static char big[200001];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 2] = 'y';
    yes("y$", "", big);
    no("z", "", big);
}
