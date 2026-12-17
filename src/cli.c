#include "cli.h"

#include <stdio.h>

#include "manager.h"
#include "mc/encoding/json.h"
#include "mc/platform/platform.h"
#include "mc/platform/terminal.h"
#include "mc/text/table.h"
#include "tui.h"

static const char VERSION[] = "ictl 0.1.0";
static const size_t LOG_LINES = 200;

static const char USAGE[] =
    "Usage: ictl [--system] [COMMAND] [NAME]\n"
    "\n"
    "One interface to launchd on macOS and systemd on Linux. Without a command\n"
    "on a terminal, ictl opens the terminal UI.\n"
    "\n"
    "Commands:\n"
    "  list [--failed] [--json]   every service with its state\n"
    "  show NAME [--json]         a service's details\n"
    "  start NAME                 start it now\n"
    "  stop NAME                  stop it\n"
    "  restart NAME               stop it and start it again\n"
    "  enable NAME                start it now and at every boot or login\n"
    "  disable NAME               stop it and keep it from starting\n"
    "  logs NAME [-f]             its recent log lines; -f keeps following\n"
    "  cat NAME                   its unit file or property list\n"
    "\n"
    "Options:\n"
    "  --system    system services instead of the user's; changing them needs sudo\n"
    "  --version   print the version\n"
    "  --help      print this help\n";

typedef struct Options {
    Domain domain;
    String command;
    String name;
    bool json;
    bool failed;
    bool follow;
} Options;

static void print(String text)
{
    fwrite(text.data, 1, text.len, stdout);
}

static int usage_error(const char *message)
{
    fprintf(stderr, "ictl: %s\n\n%s", message, USAGE);
    return 2;
}

static int fail(const Manager *manager, const Err *err)
{
    fprintf(stderr, "ictl: %s\n", err->msg);
    if (manager != nullptr && manager->domain == DOMAIN_SYSTEM && manager->uid != 0) {
        fputs("ictl: changing system services needs root; try again with sudo\n", stderr);
    }
    return 1;
}

static bool parse_options(int argc, char **argv, Options *options, const char **problem)
{
    for (int i = 1; i < argc; i++) {
        String arg = S(argv[i]);
        if (str_equal(arg, S("--system"))) {
            options->domain = DOMAIN_SYSTEM;
        } else if (str_equal(arg, S("--json"))) {
            options->json = true;
        } else if (str_equal(arg, S("--failed"))) {
            options->failed = true;
        } else if (str_equal(arg, S("-f")) || str_equal(arg, S("--follow"))) {
            options->follow = true;
        } else if (str_starts_with(arg, S("-"))) {
            *problem = "unknown option";
            return false;
        } else if (options->command.len == 0) {
            options->command = arg;
        } else if (options->name.len == 0) {
            options->name = arg;
        } else {
            *problem = "too many arguments";
            return false;
        }
    }
    return true;
}

static void append_unit_json(StringBuilder *out, const Unit *unit)
{
    str_builder_append(out, S("{\"name\":"));
    json_append_quoted(out, unit->name);
    str_builder_append(out, S(",\"description\":"));
    json_append_quoted(out, unit->description);
    str_builder_append_format(out, ",\"state\":\"%s\",\"enabled\":%s,\"pid\":%d,\"last_exit\":%d,\"path\":",
                              unit_state_name(unit->state), unit->enabled ? "true" : "false", unit->pid,
                              unit->last_exit);
    json_append_quoted(out, unit->path);
    str_builder_append_char(out, '}');
}

static String pid_text(Arena *arena, int pid)
{
    return pid > 0 ? str_format(arena, "%d", pid) : S("-");
}

static int list(Arena *arena, const Manager *manager, const Options *options)
{
    UnitList units = { 0 };
    Err err = { 0 };
    if (manager_list(arena, manager, &units, &err) != ERR_OK) {
        return fail(manager, &err);
    }
    StringBuilder out = str_builder_create(arena, 65536);
    Table table = table_create(arena);
    if (options->json) {
        str_builder_append_char(&out, '[');
    }
    bool first = true;
    bool described = false;
    for (size_t i = 0; i < units.count; i++) {
        described = described || units.items[i].description.len > 0;
    }
    if (!options->json) {
        table_row(&table, described ? 5 : 4, (String[]){ S("NAME"), S("STATE"), S("ENABLED"), S("PID"), S("DESCRIPTION") });
    }
    for (size_t i = 0; i < units.count; i++) {
        const Unit *unit = &units.items[i];
        if (options->failed && unit->state != STATE_FAILED) {
            continue;
        }
        if (options->json) {
            str_builder_append(&out, first ? S("") : S(","));
            append_unit_json(&out, unit);
            first = false;
            continue;
        }
        String cells[] = { unit->name, S(unit_state_name(unit->state)), unit->enabled ? S("yes") : S("no"),
                           pid_text(arena, unit->pid), unit->description };
        table_row(&table, unit->description.len > 0 ? 5 : 4, cells);
    }
    if (options->json) {
        str_builder_append(&out, S("]\n"));
        print(str_builder_finish(&out));
    } else {
        print(table_format(&table));
    }
    return 0;
}

// find_with_details stores the unit called name and its details.
static bool find_with_details(Arena *arena, const Manager *manager, String name, Unit *unit, FieldList *fields,
                              Err *err)
{
    return manager_find(arena, manager, name, unit, err) == ERR_OK &&
           manager_details(arena, manager, unit, fields, err) == ERR_OK;
}

static int show(Arena *arena, const Manager *manager, const Options *options)
{
    Unit unit;
    FieldList fields = { 0 };
    Err err = { 0 };
    if (!find_with_details(arena, manager, options->name, &unit, &fields, &err)) {
        return fail(nullptr, &err);
    }
    StringBuilder out = str_builder_create(arena, 4096);
    if (options->json) {
        str_builder_append(&out, S("{\"unit\":"));
        append_unit_json(&out, &unit);
        str_builder_append(&out, S(",\"details\":{"));
        for (size_t i = 0; i < fields.count; i++) {
            str_builder_append(&out, i == 0 ? S("") : S(","));
            json_append_quoted(&out, fields.items[i].key);
            str_builder_append_char(&out, ':');
            json_append_quoted(&out, fields.items[i].value);
        }
        str_builder_append(&out, S("}}\n"));
        print(str_builder_finish(&out));
        return 0;
    }
    Table table = table_create(arena);
    table_row(&table, 2, (String[]){ S("name"), unit.name });
    table_row(&table, 2, (String[]){ S("state"), S(unit_state_name(unit.state)) });
    table_row(&table, 2, (String[]){ S("enabled"), unit.enabled ? S("yes") : S("no") });
    table_row(&table, 2, (String[]){ S("pid"), pid_text(arena, unit.pid) });
    table_row(&table, 2, (String[]){ S("last exit"), str_format(arena, "%d", unit.last_exit) });
    if (unit.path.len > 0) {
        table_row(&table, 2, (String[]){ S("path"), unit.path });
    }
    print(table_format(&table));
    print(str_format(arena, "\n%s details:\n", manager_name(manager)));
    Table details = table_create(arena);
    for (size_t i = 0; i < fields.count; i++) {
        table_row(&details, 2, (String[]){ fields.items[i].key, fields.items[i].value });
    }
    print(table_format(&details));
    return 0;
}

static int act(Arena *arena, const Manager *manager, const Options *options, Action action)
{
    Unit unit;
    Err err = { 0 };
    if (manager_find(arena, manager, options->name, &unit, &err) != ERR_OK) {
        return fail(nullptr, &err);
    }
    if (manager_act(arena, manager, &unit, action, &err) != ERR_OK) {
        return fail(manager, &err);
    }
    return 0;
}

static int logs(Arena *arena, const Manager *manager, const Options *options)
{
    Unit unit;
    FieldList fields = { 0 };
    Err err = { 0 };
    if (!find_with_details(arena, manager, options->name, &unit, &fields, &err)) {
        return fail(nullptr, &err);
    }
    if (options->follow) {
        StringList argv = { 0 };
        int exit_code = 0;
        if (manager_view_command(arena, manager, &unit, &fields, VIEW_FOLLOW_LOGS, &argv, &err) != ERR_OK ||
            process_run_interactive(arena, argv, &exit_code, &err) != ERR_OK) {
            return fail(nullptr, &err);
        }
        return exit_code == 0 ? 0 : 1;
    }
    String text;
    if (manager_logs(arena, manager, &unit, &fields, LOG_LINES, &text, &err) != ERR_OK) {
        return fail(nullptr, &err);
    }
    print(text);
    return 0;
}

static int definition(Arena *arena, const Manager *manager, const Options *options)
{
    Unit unit;
    String text;
    Err err = { 0 };
    if (manager_find(arena, manager, options->name, &unit, &err) != ERR_OK ||
        manager_definition(arena, manager, &unit, &text, &err) != ERR_OK) {
        return fail(nullptr, &err);
    }
    print(text);
    return 0;
}

static int run(Arena *arena, const Manager *manager, const Options *options)
{
    String command = options->command;
    if (command.len == 0) {
        bool interactive = terminal_is_terminal(0) && terminal_is_terminal(1);
        return interactive ? tui_main(*manager) : list(arena, manager, options);
    }
    if (str_equal(command, S("list"))) {
        return options->name.len > 0 ? usage_error("list takes no name") : list(arena, manager, options);
    }
    if (options->name.len == 0) {
        return usage_error("this command needs the name of a service");
    }
    Action action;
    if (action_parse(command, &action)) {
        return act(arena, manager, options, action);
    }
    if (str_equal(command, S("show"))) {
        return show(arena, manager, options);
    }
    if (str_equal(command, S("logs"))) {
        return logs(arena, manager, options);
    }
    if (str_equal(command, S("cat"))) {
        return definition(arena, manager, options);
    }
    return usage_error("unknown command");
}

int cli_main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (str_equal(S(argv[i]), S("--version"))) {
            puts(VERSION);
            return 0;
        }
        if (str_equal(S(argv[i]), S("--help")) || str_equal(S(argv[i]), S("-h"))) {
            fputs(USAGE, stdout);
            return 0;
        }
    }
    Options options = { 0 };
    const char *problem = nullptr;
    if (!parse_options(argc, argv, &options, &problem)) {
        return usage_error(problem);
    }
    Manager manager = { 0 };
    Err err = { 0 };
    if (manager_detect(options.domain, &manager, &err) != ERR_OK) {
        return fail(nullptr, &err);
    }
    Arena *arena = arena_create(0);
    int status = run(arena, &manager, &options);
    arena_destroy(arena);
    return status;
}
