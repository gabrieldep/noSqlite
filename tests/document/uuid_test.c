#include <criterion/criterion.h>
#include <string.h>

#include "core/document/uuid.h"
#include "errors/storage_error.h"

Test(uuid, generate_sets_version_4_and_rfc_variant)
{
    for (int i = 0; i < 100; i++) {
        Uuid u;
        cr_assert_eq(uuid_generate(&u), NOSQLITE_OK);
        cr_assert_eq(u.bytes[6] >> 4, 4);
        cr_assert_eq(u.bytes[8] >> 6, 2);
        cr_assert_not(uuid_is_nil(&u));
    }
}

Test(uuid, generated_uuids_do_not_collide)
{
    enum { N = 1000 };
    static Uuid ids[N];
    for (int i = 0; i < N; i++) {
        cr_assert_eq(uuid_generate(&ids[i]), NOSQLITE_OK);
        for (int j = 0; j < i; j++) {
            cr_assert_not(uuid_equals(&ids[i], &ids[j]));
        }
    }
}

Test(uuid, string_round_trip)
{
    Uuid u, back;
    char text[UUID_STRING_SIZE];
    uuid_generate(&u);
    uuid_to_string(&u, text);
    cr_assert_eq(strlen(text), 36);
    cr_assert_eq(text[8], '-');
    cr_assert_eq(text[13], '-');
    cr_assert_eq(text[18], '-');
    cr_assert_eq(text[23], '-');
    cr_assert(uuid_parse(text, &back));
    cr_assert(uuid_equals(&u, &back));
}

Test(uuid, parse_known_value_and_uppercase)
{
    Uuid u;
    cr_assert(uuid_parse("123E4567-e89b-42d3-A456-426614174000", &u));
    char text[UUID_STRING_SIZE];
    uuid_to_string(&u, text);
    cr_assert_str_eq(text, "123e4567-e89b-42d3-a456-426614174000");
    cr_assert_eq(u.bytes[0], 0x12);
    cr_assert_eq(u.bytes[15], 0x00);
}

Test(uuid, parse_rejects_bad_input)
{
    Uuid u;
    cr_assert_not(uuid_parse(NULL, &u));
    cr_assert_not(uuid_parse("", &u));
    cr_assert_not(uuid_parse("123e4567e89b42d3a456426614174000", &u));
    cr_assert_not(uuid_parse("123e4567-e89b-42d3-a456-42661417400", &u));
    cr_assert_not(uuid_parse("123e4567-e89b-42d3-a456-4266141740000", &u));
    cr_assert_not(uuid_parse("123e4567-e89b-42d3-a456-42661417400g", &u));
    cr_assert_not(uuid_parse("123e4567_e89b-42d3-a456-426614174000", &u));
}

Test(uuid, nil_detection)
{
    Uuid u;
    memset(&u, 0, sizeof(u));
    cr_assert(uuid_is_nil(&u));
    u.bytes[15] = 1;
    cr_assert_not(uuid_is_nil(&u));
}
