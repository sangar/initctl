// The tests are one translation unit with the code they test.
#include <stdio.h>

#include "../src/cli.c"
#include "../src/job.c"
#include "../src/launchd.c"
#include "../src/manager.c"
#include "../src/systemd.c"
#include "../src/tui.c"
#include "../src/unit.c"
#include "test.h"
#include "test_parse.c"
#include "test_service.c"

void test_check(Test *test, bool ok, const char *what)
{
    test->checks++;
    if (!ok) {
        test->failures++;
        printf("  FAIL %s: %s\n", test->name, what);
    }
}

void test_check_str(Test *test, String actual, String expected, const char *what)
{
    test->checks++;
    if (!str_equal(actual, expected)) {
        test->failures++;
        printf("  FAIL %s: %s\n       expected \"%.*s\"\n       actual   \"%.*s\"\n", test->name, what,
               (int)expected.len, expected.data, (int)actual.len, actual.data);
    }
}

String test_fixture(Test *test, const char *name)
{
    String contents = { 0 };
    Err err = { 0 };
    if (file_read_all(test->arena, str_format(test->arena, "tests/fixtures/%s", name), &contents, &err) != ERR_OK) {
        test_check(test, false, err.msg);
    }
    return contents;
}

int main(void)
{
    const TestCase *tables[] = { PARSE_TESTS, SERVICE_TESTS };
    unsigned checks = 0;
    unsigned failed = 0;
    unsigned cases = 0;
    for (size_t t = 0; t < countof(tables); t++) {
        for (const TestCase *c = tables[t]; c->name != nullptr; c++) {
            Test test = { .name = c->name, .arena = arena_create(0) };
            c->run(&test);
            arena_destroy(test.arena);
            checks += test.checks;
            failed += test.failures > 0;
            if (test.failures == 0) {
                printf("ok - %s\n", c->name);
                fflush(stdout); // ./nob counts these as they come.
            }
            cases++;
        }
    }
    printf("%u cases, %u checks, %u failed\n", cases, checks, failed);
    return failed == 0 ? 0 : 1;
}
