#include "launchd.h"
#include "systemd.h"
#include "test.h"

static void test_launchd_services(Test *test)
{
    UnitList units = { 0 };
    launchd_parse_services(test->arena, test_fixture(test, "launchctl-print-domain.txt"), &units);
    test_check(test, units.count == 6, "six jobs, none from the unmanaged processes");
    Unit *sync = unit_find(&units, S("dev.example.sync"));
    test_check(test, sync != nullptr && sync->state == STATE_RUNNING && sync->pid == 814, "a job with a pid runs");
    Unit *bridge = unit_find(&units, S("Example Mail Bridge"));
    test_check(test, bridge != nullptr && bridge->state == STATE_FAILED && bridge->last_exit == 78,
               "a label with spaces, failed with its exit status");
    Unit *photos = unit_find(&units, S("com.apple.cloudphotod"));
    test_check(test, photos != nullptr && photos->state == STATE_STOPPED, "a job launchd killed when idle is stopped");
    Unit *progress = unit_find(&units, S("com.apple.progressd"));
    test_check(test, progress != nullptr && progress->state == STATE_STOPPED, "a job that never exited is stopped");
}

static void test_launchd_disabled(Test *test)
{
    StringList disabled = { 0 };
    launchd_parse_disabled(test->arena, test_fixture(test, "launchctl-print-disabled.txt"), &disabled);
    test_check(test, disabled.count == 2, "two disabled jobs");
    test_check(test, strlist_contains(disabled, S("Example Mail Bridge")), "a disabled label with spaces");
    test_check(test, !strlist_contains(disabled, S("dev.example.updater")), "an enabled job is left out");
}

static void test_launchd_print(Test *test)
{
    FieldList fields = { 0 };
    launchd_parse_print(test->arena, test_fixture(test, "launchctl-print-service.txt"), &fields);
    test_check_str(test, field_get(&fields, S("arguments")),
                   S("/Users/someone/.local/bin/dev.example.sync run"), "arguments on one line");
    test_check_str(test, field_get(&fields, S("state")), S("running"), "a plain key");
    test_check(test, field_get(&fields, S("asid")).len == 0, "launchd's bookkeeping is left out");
    StringList paths = launchd_log_paths(test->arena, &fields);
    test_check(test, paths.count == 1, "stdout and stderr in one file count once");
}

static void test_launchd_plist(Test *test)
{
    String json = S("{\"Label\":\"dev.example.blåbær\",\"ProgramArguments\":[\"/bin/echo\",\"Æ Ø Å\"],"
                    "\"RunAtLoad\":true,\"StandardErrorPath\":\"/tmp/blåbær.log\"}");
    FieldList fields = { 0 };
    test_check(test, launchd_parse_plist(test->arena, json, &fields, nullptr) == ERR_OK, "parses");
    test_check_str(test, field_get(&fields, S("ProgramArguments")), S("/bin/echo Æ Ø Å"), "arguments on one line");
    test_check_str(test, field_get(&fields, S("RunAtLoad")), S("true"), "a boolean");
    StringList paths = launchd_log_paths(test->arena, &fields);
    test_check(test, paths.count == 1 && str_equal(paths.items[0], S("/tmp/blåbær.log")), "the log path");
    test_check(test, launchd_parse_plist(test->arena, S("[1]"), &fields, nullptr) == ERR_PARSE, "not a dictionary");
}

static void test_systemd_names(Test *test)
{
    StringList names = { 0 };
    systemd_parse_names(test->arena, test_fixture(test, "systemctl-list-units.txt"), &names);
    systemd_parse_names(test->arena, test_fixture(test, "systemctl-list-unit-files.txt"), &names);
    test_check(test, strlist_contains(names, S("cron.service")), "a loaded unit");
    test_check(test, strlist_contains(names, S("apt-news.service")), "a unit file that is not loaded");
    test_check(test, !strlist_contains(names, S("autovt@.service")), "templates are left out");
    size_t apt_daily = 0;
    for (size_t i = 0; i < names.count; i++) {
        apt_daily += str_equal(names.items[i], S("apt-daily.service"));
    }
    test_check(test, apt_daily == 1, "a unit in both lists counts once");
}

static void test_systemd_show(Test *test)
{
    UnitList units = { 0 };
    systemd_parse_show(test->arena, test_fixture(test, "systemctl-show-units.txt"), &units);
    test_check(test, units.count == 4, "one unit per block");
    Unit *cron = unit_find(&units, S("cron.service"));
    test_check(test, cron != nullptr && cron->state == STATE_RUNNING && cron->enabled && cron->pid > 0,
               "a running, enabled service with its pid");
    test_check_str(test, cron != nullptr ? cron->path : S(""), S("/usr/lib/systemd/system/cron.service"), "its unit file");
    Unit *ssh = unit_find(&units, S("ssh.service"));
    test_check(test, ssh != nullptr && ssh->state == STATE_NOT_LOADED, "a unit without a file is not loaded");
    Unit *timer = unit_find(&units, S("apt-daily.timer"));
    test_check(test, timer != nullptr && timer->state == STATE_RUNNING, "a waiting timer is active");
    Unit *audit = unit_find(&units, S("auditd.service"));
    test_check(test, audit != nullptr && audit->state == STATE_STOPPED && !audit->enabled, "a masked unit");

    FieldList fields = { 0 };
    systemd_parse_fields(test->arena, test_fixture(test, "systemctl-show-cron.txt"), &fields);
    test_check(test, str_starts_with(field_get(&fields, S("ExecStart")), S("{ path=/usr/sbin/cron")),
               "a value that holds '='");
}

static void test_units(Test *test)
{
    Unit unit = { .name = S("dev.example.sync"), .description = S("Synkroniserer Blåbærsyltetøy") };
    test_check(test, unit_matches(test->arena, &unit, S("BLÅBÆR")), "the filter ignores the case of æ, ø and å");
    test_check(test, unit_matches(test->arena, &unit, S("example")), "the filter looks at the name");
    test_check(test, !unit_matches(test->arena, &unit, S("multebær")), "a filter that is nowhere");
    test_check_str(test, last_lines(S("a\nb\nc\n"), 2), S("b\nc"), "the last two lines");
    test_check_str(test, last_lines(S("one"), 5), S("one"), "fewer lines than asked for");
    Action action;
    test_check(test, action_parse(S("restart"), &action) && action == ACTION_RESTART, "an action by name");
    test_check(test, !action_parse(S("reload"), &action), "not an action");
}

static const TestCase PARSE_TESTS[] = {
    { "launchd services", test_launchd_services },
    { "launchd disabled", test_launchd_disabled },
    { "launchd print", test_launchd_print },
    { "launchd plist", test_launchd_plist },
    { "systemd names", test_systemd_names },
    { "systemd show", test_systemd_show },
    { "units", test_units },
    { nullptr, nullptr },
};
