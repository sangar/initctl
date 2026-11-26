#pragma once

#include "mc/core/arena.h"
#include "mc/text/str.h"

// Test is one case's state: a fresh arena and its tally of checks.
typedef struct Test {
    const char *name;
    Arena *arena;
    unsigned checks;
    unsigned failures;
} Test;

// test_check records one assertion; what is printed on failure.
void test_check(Test *test, bool ok, const char *what);
void test_check_str(Test *test, String actual, String expected, const char *what);
// test_fixture is the contents of tests/fixtures/name.
String test_fixture(Test *test, const char *name);

typedef void (*TestFunction)(Test *test);

typedef struct TestCase {
    const char *name;
    TestFunction run;
} TestCase;
