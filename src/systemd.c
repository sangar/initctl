#include "systemd.h"

static const char UNIT_TYPES[] = "--type=service,timer";
static const char UNIT_PROPERTIES[] =
    "--property=Id,Description,LoadState,ActiveState,MainPID,ExecMainStatus,UnitFileState,FragmentPath";

// The keys systemd_show keeps, in the order they are shown; `systemctl show`
// prints a hundred more.
static const char *const SYSTEMD_KEYS[] = {
    "Id", "Description", "LoadState", "ActiveState", "SubState", "UnitFileState", "FragmentPath",
    "MainPID", "ExecMainStartTimestamp", "ExecMainStatus", "ExecStart", "Restart", "User",
    "MemoryCurrent", "TasksCurrent", "Triggers", "TriggeredBy", "NextElapseUSecRealtime", "LastTriggerUSec",
};

StringList systemd_command(Arena *arena, const Manager *manager, const char *program)
{
    StringList argv = { 0 };
    strlist_push(arena, &argv, S(program));
    if (manager->domain == DOMAIN_USER) {
        strlist_push(arena, &argv, S("--user"));
    }
    return argv;
}

void systemd_parse_names(Arena *arena, String text, StringList *names)
{
    StringList lines = strlist_from_lines(arena, text);
    for (size_t i = 0; i < lines.count; i++) {
        String rest = str_trim(lines.items[i]);
        size_t space = 0;
        String name = str_find_char(rest, ' ', &space) ? str_slice(rest, 0, space) : rest;
        if (name.len > 0 && !str_contains(name, S("@.")) && !strlist_contains(*names, name)) {
            strlist_push(arena, names, str_copy(arena, name));
        }
    }
}

static UnitState systemd_state(String load_state, String active_state)
{
    if (str_equal(active_state, S("failed"))) {
        return STATE_FAILED;
    }
    if (str_equal(active_state, S("active")) || str_equal(active_state, S("activating")) ||
        str_equal(active_state, S("reloading"))) {
        return STATE_RUNNING;
    }
    if (str_equal(load_state, S("not-found"))) {
        return STATE_NOT_LOADED;
    }
    return STATE_STOPPED;
}

static bool systemd_enabled(String unit_file_state)
{
    return str_equal(unit_file_state, S("enabled")) || str_equal(unit_file_state, S("enabled-runtime"));
}

static Unit systemd_unit(const FieldList *fields)
{
    int64_t pid = 0;
    int64_t status = 0;
    bool has_pid = str_parse_i64(field_get(fields, S("MainPID")), &pid);
    bool has_status = str_parse_i64(field_get(fields, S("ExecMainStatus")), &status);
    return (Unit){
        .name = field_get(fields, S("Id")),
        .description = field_get(fields, S("Description")),
        .state = systemd_state(field_get(fields, S("LoadState")), field_get(fields, S("ActiveState"))),
        .pid = has_pid ? (int)pid : 0,
        .last_exit = has_status ? (int)status : 0,
        .enabled = systemd_enabled(field_get(fields, S("UnitFileState"))),
        .path = field_get(fields, S("FragmentPath")),
    };
}

void systemd_parse_fields(Arena *arena, String text, FieldList *fields)
{
    StringList lines = strlist_from_lines(arena, text);
    for (size_t i = 0; i < lines.count; i++) {
        String key, value;
        if (str_cut(lines.items[i], '=', &key, &value)) {
            field_push(arena, fields, str_copy(arena, key), str_copy(arena, value));
        }
    }
}

void systemd_parse_show(Arena *arena, String text, UnitList *units)
{
    StringList lines = strlist_from_lines(arena, text);
    FieldList block = { 0 };
    for (size_t i = 0; i <= lines.count; i++) {
        if (i == lines.count || lines.items[i].len == 0) {
            if (field_get(&block, S("Id")).len > 0) {
                unit_push(arena, units, systemd_unit(&block));
            }
            block = (FieldList){ 0 };
            continue;
        }
        String key, value;
        if (str_cut(lines.items[i], '=', &key, &value)) {
            field_push(arena, &block, str_copy(arena, key), str_copy(arena, value));
        }
    }
}

[[nodiscard]] static Error systemctl_names(Arena *arena, const Manager *manager, const char *verb, StringList *names, Err *err)
{
    StringList argv = systemd_command(arena, manager, "systemctl");
    strlist_push_all(arena, &argv,
                     strlist_of(arena, 5, (const char *const[]){ verb, "--all", "--plain", "--no-legend", "--no-pager" }));
    strlist_push(arena, &argv, S(UNIT_TYPES));
    String text;
    if (run_command(arena, manager, argv, &text, err) != ERR_OK) {
        return ERR_PLATFORM;
    }
    systemd_parse_names(arena, text, names);
    return ERR_OK;
}

Error systemd_list(Arena *arena, const Manager *manager, UnitList *units, Err *err)
{
    StringList names = { 0 };
    if (systemctl_names(arena, manager, "list-units", &names, err) != ERR_OK ||
        systemctl_names(arena, manager, "list-unit-files", &names, err) != ERR_OK) {
        return ERR_PLATFORM;
    }
    if (names.count == 0) {
        return ERR_OK;
    }
    StringList argv = systemd_command(arena, manager, "systemctl");
    strlist_push(arena, &argv, S("show"));
    strlist_push(arena, &argv, S(UNIT_PROPERTIES));
    strlist_push(arena, &argv, S("--"));
    strlist_push_all(arena, &argv, names);
    String text;
    if (run_command(arena, manager, argv, &text, err) != ERR_OK) {
        return ERR_PLATFORM;
    }
    systemd_parse_show(arena, text, units);
    return ERR_OK;
}

Error systemd_show(Arena *arena, const Manager *manager, String name, FieldList *fields, Err *err)
{
    StringList argv = systemd_command(arena, manager, "systemctl");
    strlist_push(arena, &argv, S("show"));
    strlist_push(arena, &argv, S("--"));
    strlist_push(arena, &argv, name);
    String text;
    if (run_command(arena, manager, argv, &text, err) != ERR_OK) {
        return ERR_PLATFORM;
    }
    FieldList all = { 0 };
    systemd_parse_fields(arena, text, &all);
    for (size_t i = 0; i < countof(SYSTEMD_KEYS); i++) {
        String value = field_get(&all, S(SYSTEMD_KEYS[i]));
        if (value.len > 0) {
            field_push(arena, fields, S(SYSTEMD_KEYS[i]), value);
        }
    }
    return ERR_OK;
}

Error systemd_act(Arena *scratch, const Manager *manager, String name, Action action, Err *err)
{
    StringList argv = systemd_command(scratch, manager, "systemctl");
    strlist_push(scratch, &argv, S("--no-ask-password"));
    strlist_push(scratch, &argv, S(action_name(action)));
    if (action == ACTION_ENABLE || action == ACTION_DISABLE) {
        strlist_push(scratch, &argv, S("--now"));
    }
    strlist_push(scratch, &argv, S("--"));
    strlist_push(scratch, &argv, name);
    String output;
    return run_command(scratch, manager, argv, &output, err);
}
