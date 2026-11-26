// These tests install a real user service, drive it through ictl and remove it.

#include <stdio.h>

#include "manager.h"
#include "mc/platform/platform.h"
#include "mc/text/utf8.h"
#include "systemd.h"
#include "test.h"
#include "tui.h"

static const char LOG_LINE[] = "ictl test line æøå";
static const int64_t WAIT_MS = 10000;

typedef struct TestService {
    Manager manager;
    String name;
    String definition_path;
    String log_path;
} TestService;

static String launchd_definition_text(Arena *arena, String log_path)
{
    return str_format(arena,
                      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                      "<plist version=\"1.0\"><dict>\n"
                      "<key>Label</key><string>dev.ictl.test</string>\n"
                      "<key>ProgramArguments</key><array><string>/bin/sh</string><string>-c</string>"
                      "<string>echo '%s'; exec sleep 600</string></array>\n"
                      "<key>RunAtLoad</key><true/>\n"
                      "<key>StandardOutPath</key><string>%.*s</string>\n"
                      "</dict></plist>\n",
                      LOG_LINE, (int)log_path.len, log_path.data);
}

static String systemd_definition_text(Arena *arena)
{
    return str_format(arena,
                      "[Unit]\nDescription=ictl test service\n\n"
                      "[Service]\nExecStart=/bin/sh -c \"echo '%s'; exec sleep 600\"\n\n"
                      "[Install]\nWantedBy=default.target\n",
                      LOG_LINE);
}

static void daemon_reload(Test *test, const Manager *manager)
{
    if (manager->kind != MANAGER_SYSTEMD) {
        return;
    }
    StringList argv = systemd_command(test->arena, manager, "systemctl");
    strlist_push(test->arena, &argv, S("daemon-reload"));
    String output;
    Err err = { 0 };
    test_check(test, run_command(test->arena, argv, &output, &err) == ERR_OK, "systemctl daemon-reload");
}

static Unit service_find(Test *test, const TestService *service)
{
    Unit unit = { 0 };
    Error found = manager_find(test->arena, &service->manager, service->name, &unit, nullptr);
    unused(found);
    return unit;
}

static void service_act(Test *test, const TestService *service, Action action)
{
    Unit unit = service_find(test, service);
    Err err = { 0 };
    Error status = manager_act(test->arena, &service->manager, &unit, action, &err);
    if (status != ERR_OK) {
        printf("  %s: %s\n", action_name(action), err.msg);
    }
    test_check(test, status == ERR_OK, action_name(action));
}

static void remove_service(Test *test, const TestService *service)
{
    Unit unit = service_find(test, service);
    if (unit.name.len > 0 && unit.state != STATE_NOT_LOADED) {
        Error stopped = manager_act(test->arena, &service->manager, &unit, ACTION_DISABLE, nullptr);
        unused(stopped);
    }
    if (service->manager.kind == MANAGER_LAUNCHD && unit.name.len > 0) {
        // Leave launchd's override as it is for a job nobody disabled.
        String output;
        StringList argv = strlist_of(test->arena, 2, (const char *const[]){ "launchctl", "enable" });
        strlist_push(test->arena, &argv, str_format(test->arena, "gui/%d/dev.ictl.test", service->manager.uid));
        Error enabled = run_command(test->arena, argv, &output, nullptr);
        unused(enabled);
    }
    Error removed_definition = file_remove(service->definition_path, nullptr);
    Error removed_log = file_remove(service->log_path, nullptr);
    unused(removed_definition);
    unused(removed_log);
    daemon_reload(test, &service->manager);
}

// install_service writes the test service's definition; false when this
// machine has no user service manager to test against.
static bool install_service(Test *test, TestService *service)
{
    if (manager_detect(DOMAIN_USER, &service->manager, nullptr) != ERR_OK) {
        printf("  skip %s: no service manager\n", test->name);
        return false;
    }
    String home = env_home(test->arena);
    bool launchd = service->manager.kind == MANAGER_LAUNCHD;
    service->name = launchd ? S("dev.ictl.test") : S("ictl-test.service");
    service->definition_path = launchd ? str_format(test->arena, "%.*s/Library/LaunchAgents/dev.ictl.test.plist",
                                                    (int)home.len, home.data)
                                       : str_format(test->arena, "%.*s/.config/systemd/user/ictl-test.service",
                                                    (int)home.len, home.data);
    service->log_path = path_absolute(test->arena, S("out/test-service.log"));
    remove_service(test, service);
    String text = launchd ? launchd_definition_text(test->arena, service->log_path) : systemd_definition_text(test->arena);
    Err err = { 0 };
    test_check(test, file_write_atomic(service->definition_path, text, 0644, &err) == ERR_OK, "write the definition");
    daemon_reload(test, &service->manager);
    return true;
}

typedef bool (*UnitCheck)(const Unit *unit, int other_pid);

static bool is_running(const Unit *unit, int other_pid)
{
    return unit->state == STATE_RUNNING && unit->pid > 0 && unit->pid != other_pid;
}

static bool is_not_running(const Unit *unit, int other_pid)
{
    return unit->state != STATE_RUNNING && unit->pid == 0;
}

// wait_for polls the service until check holds or WAIT_MS passed.
static Unit wait_for(Test *test, const TestService *service, UnitCheck check, int other_pid)
{
    int64_t deadline = clock_monotonic_ns() + WAIT_MS * 1000000;
    Unit unit = service_find(test, service);
    while (!check(&unit, other_pid) && clock_monotonic_ns() < deadline) {
        clock_sleep_ms(100);
        unit = service_find(test, service);
    }
    return unit;
}

static bool log_has_line(Test *test, const TestService *service)
{
    int64_t deadline = clock_monotonic_ns() + WAIT_MS * 1000000;
    for (;;) {
        Unit unit = service_find(test, service);
        FieldList fields = { 0 };
        String text = { 0 };
        if (manager_details(test->arena, &service->manager, &unit, &fields, nullptr) == ERR_OK &&
            manager_logs(test->arena, &service->manager, &unit, &fields, 20, &text, nullptr) == ERR_OK &&
            str_contains(text, S(LOG_LINE))) {
            return true;
        }
        if (clock_monotonic_ns() >= deadline) {
            return false;
        }
        clock_sleep_ms(100);
    }
}

static void test_lifecycle(Test *test)
{
    TestService service = { 0 };
    if (!install_service(test, &service)) {
        return;
    }
    test_check(test, service_find(test, &service).name.len > 0, "the new service is listed");

    service_act(test, &service, ACTION_START);
    Unit started = wait_for(test, &service, is_running, 0);
    test_check(test, is_running(&started, 0), "start runs it");
    test_check(test, log_has_line(test, &service), "its log holds what it wrote");

    service_act(test, &service, ACTION_RESTART);
    Unit restarted = wait_for(test, &service, is_running, started.pid);
    test_check(test, is_running(&restarted, started.pid), "restart runs it again under a new pid");

    service_act(test, &service, ACTION_STOP);
    Unit stopped = wait_for(test, &service, is_not_running, 0);
    test_check(test, is_not_running(&stopped, 0), "stop stops it");

    service_act(test, &service, ACTION_ENABLE);
    Unit enabled = wait_for(test, &service, is_running, 0);
    test_check(test, enabled.enabled && is_running(&enabled, 0), "enable starts it and marks it enabled");

    service_act(test, &service, ACTION_DISABLE);
    Unit disabled = wait_for(test, &service, is_not_running, 0);
    test_check(test, !disabled.enabled && is_not_running(&disabled, 0), "disable stops it and marks it disabled");

    String definition;
    Unit unit = service_find(test, &service);
    test_check(test, manager_definition(test->arena, &service.manager, &unit, &definition, nullptr) == ERR_OK &&
                         str_contains(definition, S("exec sleep 600")),
               "the definition");
    remove_service(test, &service);
}

// screen_holds reports whether any row of screen holds text.
static bool screen_holds(Arena *arena, Screen *screen, String text)
{
    for (int y = 0; y < screen_height(screen); y++) {
        StringBuilder row = str_builder_create(arena, 256);
        for (int x = 0; x < screen_width(screen); x++) {
            char bytes[UTF8_MAX_BYTES];
            uint32_t glyph = screen_cell(screen, x, y)->glyph;
            if (glyph != 0) {
                str_builder_append(&row, (String){ bytes, utf8_encode(glyph, bytes) });
            }
        }
        if (str_contains(str_builder_finish(&row), text)) {
            return true;
        }
    }
    return false;
}

static void press_key(Tui *tui, Event event)
{
    StringList page_command = { 0 };
    bool running = tui_handle(tui, event, &page_command);
    unused(running);
}

static void type_text(Tui *tui, String text)
{
    size_t at = 0;
    uint32_t codepoint = 0;
    while (at < text.len && utf8_decode(text, &at, &codepoint)) {
        press_key(tui, (Event){ .key = KEY_CHAR, .codepoint = codepoint });
    }
}

static void test_tui(Test *test)
{
    TestService service = { 0 };
    if (!install_service(test, &service)) {
        return;
    }
    Tui *tui = tui_create(service.manager);
    Screen *screen = screen_create(COLOR_DEPTH_NONE);
    screen_resize(screen, 140, 30);

    type_text(tui, S("/"));
    type_text(tui, service.name);
    press_key(tui, (Event){ .key = KEY_ENTER });
    tui_draw(tui, screen);
    test_check(test, screen_holds(test->arena, screen, service.name), "the filter finds the test service");
    test_check(test, screen_holds(test->arena, screen, S("1/")), "and only it");

    type_text(tui, S("s"));
    wait_for(test, &service, is_running, 0);
    test_check(test, log_has_line(test, &service), "s starts it");
    tui_refresh(tui);
    tui_load_details(tui);
    tui_draw(tui, screen);
    test_check(test, screen_holds(test->arena, screen, S("running")), "the list shows it running");
    test_check(test, screen_holds(test->arena, screen, S(LOG_LINE)), "the log pane shows its output");

    type_text(tui, S("x"));
    tui_draw(tui, screen);
    test_check(test, screen_holds(test->arena, screen, S("Stop ")), "x asks before stopping");
    type_text(tui, S("n"));
    Unit kept = service_find(test, &service);
    test_check(test, is_running(&kept, 0), "n leaves it running");
    type_text(tui, S("x"));
    type_text(tui, S("y"));
    Unit stopped = wait_for(test, &service, is_not_running, 0);
    test_check(test, is_not_running(&stopped, 0), "y stops it");

    type_text(tui, S("?"));
    tui_draw(tui, screen);
    test_check(test, screen_holds(test->arena, screen, S("any key closes")), "? opens the help");
    type_text(tui, S("?"));

    StringList page_command = { 0 };
    tui_handle(tui, (Event){ .key = KEY_CHAR, .codepoint = 'l' }, &page_command);
    test_check(test, page_command.count > 0, "l asks for a pager on the log");
    test_check(test, !tui_handle(tui, (Event){ .key = KEY_CHAR, .codepoint = 'q' }, &page_command), "q quits");

    screen_destroy(screen);
    tui_destroy(tui);
    remove_service(test, &service);
}

static const TestCase SERVICE_TESTS[] = {
    { "service lifecycle", test_lifecycle },
    { "terminal UI", test_tui },
    { nullptr, nullptr },
};
