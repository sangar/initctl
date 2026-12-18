// These tests install a real user service, drive it through ictl and remove it.

#include <stdio.h>

#include "manager.h"
#include "mc/platform/platform.h"
#include "systemd.h"
#include "test.h"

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
    test_check(test, run_command(test->arena, manager, argv, &output, &err) == ERR_OK, "systemctl daemon-reload");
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
        Error enabled = run_command(test->arena, &service->manager, argv, &output, nullptr);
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

// A job an app registered itself has no property list in a LaunchAgents
// directory. Stopping or disabling it must work when it is idle as well.
static void test_launchd_registered_job(Test *test)
{
    TestService service = { .name = S("dev.ictl.test"), .definition_path = path_absolute(test->arena, S("out/job.plist")),
                            .log_path = path_absolute(test->arena, S("out/test-service.log")) };
    if (manager_detect(DOMAIN_USER, &service.manager, nullptr) != ERR_OK || service.manager.kind != MANAGER_LAUNCHD) {
        printf("  skip %s: no launchd\n", test->name);
        return;
    }
    const char *domain = str_cstr(test->arena, launchd_domain(test->arena, &service.manager));
    const char *target = str_cstr(test->arena, launchd_target(test->arena, &service.manager, service.name));
    const char *path = str_cstr(test->arena, service.definition_path);
    String output;
    Err err = { 0 };
    test_check(test, file_write_all(service.definition_path, launchd_definition_text(test->arena, service.log_path), 0644,
                                    &err) == ERR_OK, "write the definition");
    test_check(test, launchctl(test->arena, &service.manager, &output, &err, 3,
                               (const char *const[]){ "bootstrap", domain, path }) == ERR_OK, "register the job");
    Unit running = wait_for(test, &service, is_running, 0);
    test_check(test, is_running(&running, 0) && running.path.len == 0, "it runs without a known property list");
    service_act(test, &service, ACTION_STOP);
    Unit idle = wait_for(test, &service, is_not_running, 0);
    test_check(test, is_not_running(&idle, 0) && idle.state != STATE_NOT_LOADED, "stop leaves it registered and idle");
    service_act(test, &service, ACTION_STOP);
    service_act(test, &service, ACTION_DISABLE);

    Error enabled = launchctl(test->arena, &service.manager, &output, nullptr, 2, (const char *const[]){ "enable", target });
    unused(enabled);
    test_check(test, launchctl(test->arena, &service.manager, &output, &err, 2,
                               (const char *const[]){ "bootout", target }) == ERR_OK, "unregister the job");
    remove_service(test, &service);
}

// Shown is the terminal UI drawn on a screen instead of a terminal.
typedef struct Shown {
    Arena *arena;
    View *view;
    Screen *screen;
} Shown;

static void draw(Shown *shown, int width, int height)
{
    if (width != screen_width(shown->screen) || height != screen_height(shown->screen)) {
        screen_resize(shown->screen, width, height);
    }
    view_draw(shown->screen, shown->view);
}

static Shown show_view(Arena *arena, Manager manager, ColorDepth depth)
{
    Shown shown = { arena, view_create(arena, manager, depth), screen_create(depth) };
    tui_set_time(shown.view->ui, clock_monotonic_ns() / NS_PER_MILLISECOND);
    draw(&shown, 140, 30);
    return shown;
}

static void close_view(Shown *shown)
{
    Err err = { 0 };
    view_finish(shown->view, &err);
    view_destroy(shown->view);
    screen_destroy(shown->screen);
}

// picture is the characters on the screen, each row ended by a newline
// without the spaces before it.
static String picture(Shown *shown)
{
    StringBuilder out = str_builder_create(shown->arena, 4096);
    for (int y = 0; y < screen_height(shown->screen); y++) {
        StringBuilder row = str_builder_create(shown->arena, 256);
        for (int x = 0; x < screen_width(shown->screen); x++) {
            char bytes[UTF8_MAX_BYTES];
            str_builder_append(&row, screen_cell_text(shown->screen, screen_cell(shown->screen, x, y), bytes));
        }
        String line = str_builder_finish(&row);
        while (line.len > 0 && line.data[line.len - 1] == ' ') {
            line.len--;
        }
        str_builder_append(&out, line);
        str_builder_append_char(&out, '\n');
    }
    return str_builder_finish(&out);
}

static bool shows(Shown *shown, const char *text)
{
    return str_contains(picture(shown), S(text));
}

// shows_soon runs the view's jobs until the screen holds text or WAIT_MS passed.
static bool shows_soon(Shown *shown, const char *text)
{
    int64_t deadline = clock_monotonic_ns() + WAIT_MS * NS_PER_MILLISECOND;
    while (!shows(shown, text) && clock_monotonic_ns() < deadline) {
        clock_sleep_ms(POLL_MS);
        tui_set_time(shown->view->ui, clock_monotonic_ns() / NS_PER_MILLISECOND);
        view_advance(shown->view);
        view_draw(shown->screen, shown->view);
    }
    return shows(shown, text);
}

// press gives the view what a terminal sends for keys, and draws.
static void press(Shown *shown, const char *keys)
{
    String bytes = S(keys);
    while (bytes.len > 0) {
        Event event;
        size_t used;
        input_decode(bytes, true, &event, &used);
        bytes = str_slice(bytes, used, bytes.len);
        view_handle(shown->view, &event);
    }
    view_draw(shown->screen, shown->view);
}

static bool in_pane(const Shown *shown, Pane pane)
{
    return focused_pane(shown->view) == pane;
}

static void test_tui(Test *test)
{
    TestService service = { 0 };
    if (!install_service(test, &service)) {
        return;
    }
    const char *name = str_cstr(test->arena, service.name);
    Shown shown = show_view(test->arena, service.manager, COLOR_DEPTH_16);
    test_check(test, shows(&shown, "Loading user services…"), "it says what it is loading");
    test_check(test, shows_soon(&shown, "1/"), "the services load");

    press(&shown, "/");
    press(&shown, name);
    press(&shown, "\r");
    test_check(test, shows_soon(&shown, str_cstr(test->arena, str_format(test->arena, "┤ %s ├", name))),
               "the filter finds the test service and shows its details");
    test_check(test, shows(&shown, "” 1/1"), "and only it");

    press(&shown, "s");
    test_check(test, shows(&shown, "Starting"), "the status bar says what is running");
    test_check(test, shows_soon(&shown, "Started"), "s starts it");
    test_check(test, shows_soon(&shown, "running"), "the list shows it running");
    test_check(test, shows_soon(&shown, LOG_LINE), "the log follows what it writes");

    press(&shown, "x");
    test_check(test, shows(&shown, "? [y/N]") && shows(&shown, "Stop "), "x asks before stopping");
    press(&shown, "\r");
    Unit kept = service_find(test, &service);
    test_check(test, !shows(&shown, "? [y/N]") && is_running(&kept, 0), "enter answers no and leaves it running");
    press(&shown, "xy");
    test_check(test, shows_soon(&shown, "Stopped"), "y stops it");
    Unit stopped = wait_for(test, &service, is_not_running, 0);
    test_check(test, is_not_running(&stopped, 0), "and it is not running");

    press(&shown, "dy");
    test_check(test, shows_soon(&shown, "Disabled"), "d, then y, disables it");
    Unit disabled = service_find(test, &service);
    test_check(test, !disabled.enabled, "and it is not enabled");
    press(&shown, "e");
    test_check(test, shows_soon(&shown, "Enabled"), "e enables it");
    Unit enabled = wait_for(test, &service, is_running, 0);
    test_check(test, enabled.enabled && is_running(&enabled, 0), "and starts it");

    test_check(test, shows_soon(&shown, str_cstr(test->arena, str_format(test->arena, "┤ %s ├", name))),
               "its details are back");
    press(&shown, "c");
    test_check(test, shown.view->page.count > 0, "c asks for a pager on the definition");

    press(&shown, "/zzzz");
    test_check(test, shows(&shown, "Esc clears the filter."), "a filter without matches says so");
    press(&shown, "\x1b");
    test_check(test, !shows(&shown, "Esc clears the filter.") && in_pane(&shown, PANE_SERVICES),
               "escape clears the filter");
    close_view(&shown);
    remove_service(test, &service);
}

// A view of made-up services, which its jobs never replace.
static Shown show_fixture(Arena *arena, ColorDepth depth)
{
    Shown shown = show_view(arena, (Manager){ .kind = MANAGER_LAUNCHD }, depth);
    View *view = shown.view;
    Job services = { .kind = JOB_KINDS, .finished = view->finished };
    Job *job;
    void *item;
    Error started = job_start(&services, &job, nullptr);
    assert(started == ERR_OK);
    queue_pop_timeout(view->finished, WAIT_MS, &item);
    static const struct {
        const char *name;
        UnitState state;
        int pid;
        bool enabled;
    } UNITS[] = {
        { "no.ærlig.blåbær", STATE_RUNNING, 4711, true },
        { "no.ærlig.failed", STATE_FAILED, 0, true },
        { "no.ærlig.not-loaded-and-with-a-name-that-is-far-too-long-to-show", STATE_NOT_LOADED, 0, false },
        { "no.ærlig.\x1b[31mstopped", STATE_STOPPED, 0, false },
    };
    for (size_t i = 0; i < countof(UNITS); i++) {
        unit_push(job->arena, &job->units, (Unit){ .name = S(UNITS[i].name), .state = UNITS[i].state,
                                                   .pid = UNITS[i].pid, .enabled = UNITS[i].enabled });
    }
    show_services(view, job);

    Job details = { .kind = JOB_KINDS, .finished = view->finished, .unit = job->units.items[0] };
    started = job_start(&details, &job, nullptr);
    assert(started == ERR_OK);
    queue_pop_timeout(view->finished, WAIT_MS, &item);
    field_push(job->arena, &job->fields, S("path"), S("/Library/LaunchAgents/no.ærlig.blåbær.plist"));
    field_push(job->arena, &job->fields, S("last exit code"), S("0"));
    StringBuilder log = str_builder_create(job->arena, 4096);
    for (int i = 1; i <= 40; i++) {
        str_builder_append_format(&log, "line %d\n", i);
    }
    job->log = str_builder_finish(&log);
    show_details(view, job);
    view->details_wanted = false;
    draw(&shown, 80, 24);
    return shown;
}

static const char PICTURE_80X24[] =
    "┏┫ launchd user services ┣━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━┫ 1/4 ┣━┓\n"
    "┃> ● no.ærlig.blåbær                                        running       4711 ┃\n"
    "┃  ● no.ærlig.failed                                        failed             ┃\n"
    "┃  ○ no.ærlig.not-loaded-and-with-a-name-that-is-far-too-l… not-loaded         ┃\n"
    "┃  ○ no.ærlig. [31mstopped                                  stopped            ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┗━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━┛\n"
    "┌┤ no.ærlig.blåbær ├───────────┤ 1/2 ├─┐┌┤ Log ├─────────────────────┤ 40/40 ├─┐\n"
    "│> path            /Library/LaunchAgen…││ line 32                              │\n"
    "│  last exit code  0                   ││ line 33                              │\n"
    "│                                      ││ line 34                              │\n"
    "│                                      ││ line 35                              │\n"
    "│                                      ││ line 36                              │\n"
    "│                                      ││ line 37                              │\n"
    "│                                      ││ line 38                              │\n"
    "│                                      ││ line 39                              ┃\n"
    "│                                      ││ line 40                              ┃\n"
    "└──────────────────────────────────────┘└──────────────────────────────────────┘\n"
    " s start  x stop  r restart  e enable  d disable  ? help  / filter  q quit\n";

static const char PICTURE_60X15[] =
    "┏┫ launchd user services ┣━━━━━━━━━━━━━━━━━━━━━━━━━┫ 1/4 ┣━┓\n"
    "┃> ● no.ærlig.blåbær                    running       4711 ┃\n"
    "┃  ● no.ærlig.failed                    failed             ┃\n"
    "┃  ○ no.ærlig.not-loaded-and-with-a-na… not-loaded         ┃\n"
    "┃  ○ no.ærlig. [31mstopped              stopped            ┃\n"
    "┃                                                          ┃\n"
    "┗━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━┛\n"
    "┌┤ no.ærlig.blåb… ├──┤ 1/2 ├─┐┌┤ Log ├───────────┤ 40/40 ├─┐\n"
    "│> path         /Library/Lau…││ line 36                    │\n"
    "│  last exit …  0            ││ line 37                    │\n"
    "│                            ││ line 38                    │\n"
    "│                            ││ line 39                    │\n"
    "│                            ││ line 40                    ┃\n"
    "└────────────────────────────┘└────────────────────────────┘\n"
    " s start  x stop  r restart  e enable  d disable  ? help\n";

static void test_tui_layout(Test *test)
{
    Shown shown = show_fixture(test->arena, COLOR_DEPTH_NONE);
    test_check_str(test, picture(&shown), S(PICTURE_80X24), "the view at 80×24");
    draw(&shown, 60, 15);
    test_check_str(test, picture(&shown), S(PICTURE_60X15), "the view at its smallest size");
    press(&shown, "?");
    test_check(test, shows(&shown, "Filter by name; Esc clears it") && shows(&shown, "Quit; Ctrl-C first cancels"),
               "the whole help fits at the smallest size");
    press(&shown, "q");
    test_check(test, !shows(&shown, "Filter by name") && shown.view->ending == END_NONE, "q only closes the help");
    draw(&shown, 59, 15);
    test_check(test, shows(&shown, "Terminal too small: need 60×15, have 59×15"), "a smaller terminal says so");
    draw(&shown, 60, 15);
    test_check_str(test, picture(&shown), S(PICTURE_60X15), "the view comes back when there is room");
    close_view(&shown);
}

static void test_tui_keys(Test *test)
{
    Shown shown = show_fixture(test->arena, COLOR_DEPTH_16);
    View *view = shown.view;
    press(&shown, "\t");
    test_check(test, in_pane(&shown, PANE_DETAILS), "tab moves to the details");
    press(&shown, "\t");
    test_check(test, in_pane(&shown, PANE_LOG) && shows(&shown, "line 40"), "and to the log, which follows its end");
    press(&shown, "g");
    test_check(test, shows(&shown, "line 1\n") || shows(&shown, "line 1 "), "g goes to the oldest line");
    press(&shown, "G/LINE 2\r");
    test_check(test, shows(&shown, "line 29"), "a search finds the newest match before the end");
    press(&shown, "n");
    test_check(test, view->position.held && view->position.anchor == logbuf_first(view->log) + 27,
               "n goes to the next older match");
    press(&shown, "\x1b\x1b");
    test_check(test, in_pane(&shown, PANE_SERVICES), "escape clears the search, then goes back to the services");

    press(&shown, "/BLÅ");
    test_check(test, view->row_count == 1, "the filter ignores case, also of å");
    press(&shown, "\x17");
    test_check(test, view->row_count == 4, "ctrl-w deletes the word");
    press(&shown, "\x1b");
    press(&shown, "j");
    test_check(test, tui_list_selected(view->panes[PANE_SERVICES]) == 1, "j moves down");
    press(&shown, "d");
    test_check(test, shows(&shown, "Disable no.ærlig.failed? [y/N]"), "d asks first, naming the service");
    press(&shown, "n\x03");
    test_check(test, view->ending == END_INTERRUPTED, "ctrl-c quits when nothing runs");
    view->ending = END_NONE;
    press(&shown, "q");
    test_check(test, view->ending == END_QUIT, "q quits");
    close_view(&shown);
}

static void test_log_tail(Test *test)
{
    StringBuilder log = str_builder_create(test->arena, 400000);
    for (int i = 1; i <= 20000; i++) {
        str_builder_append_format(&log, "line %d\n", i);
    }
    String path = S("out/test-tail.log");
    String tail;
    Err err = { 0 };
    test_check(test, file_write_all(path, str_builder_finish(&log), 0644, &err) == ERR_OK, "write a long log");
    test_check(test, read_last_lines(test->arena, path, 3, &tail, &err) == ERR_OK, "read its end");
    test_check_str(test, tail, S("line 19998\nline 19999\nline 20000"), "the last lines");
    test_check(test, read_last_lines(test->arena, path, 15000, &tail, &err) == ERR_OK &&
                         str_starts_with(tail, S("line 5001\n")),
               "more lines than one window holds");
    test_check(test, read_last_lines(test->arena, path, 30000, &tail, &err) == ERR_OK &&
                         str_starts_with(tail, S("line 1\n")),
               "more lines than the log has");
    test_check(test, read_last_lines(test->arena, S("out"), 3, &tail, &err) != ERR_OK, "a directory is no log");
    Error removed = file_remove(path, nullptr);
    unused(removed);
}

static const TestCase SERVICE_TESTS[] = {
    { "log tail", test_log_tail },
    { "service lifecycle", test_lifecycle },
    { "launchd registered job", test_launchd_registered_job },
    { "terminal UI", test_tui },
    { "terminal UI layout", test_tui_layout },
    { "terminal UI keys", test_tui_keys },
    { nullptr, nullptr },
};
