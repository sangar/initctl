#include "launchd.h"

#include "mc/encoding/json.h"
#include "mc/platform/platform.h"
#include "mc/text/path.h"

// A plist directory adds jobs that are not loaded only when it is not part
// of macOS: /System holds hundreds that never load in this session.
typedef struct PlistDirectory {
    const char *path; // relative to $HOME when it does not start with '/'
    bool adds_unloaded;
} PlistDirectory;

static const PlistDirectory user_directories[] = {
    { "Library/LaunchAgents", true },
    { "/Library/LaunchAgents", true },
    { "/System/Library/LaunchAgents", false },
};

static const PlistDirectory system_directories[] = {
    { "/Library/LaunchDaemons", true },
    { "/System/Library/LaunchDaemons", false },
};

// launchd stops jobs with SIGTERM and reclaims idle ones with SIGKILL, so
// those endings are not failures.
static const int EXIT_BY_SIGKILL = -9;
static const int EXIT_BY_SIGTERM = -15;

static String launchd_domain(Arena *arena, const Manager *manager)
{
    return manager->domain == DOMAIN_SYSTEM ? S("system") : str_format(arena, "gui/%d", manager->uid);
}

static String launchd_target(Arena *arena, const Manager *manager, String label)
{
    String domain = launchd_domain(arena, manager);
    return str_format(arena, "%.*s/%.*s", (int)domain.len, domain.data, (int)label.len, label.data);
}

// take_field cuts the first whitespace-separated field off *rest.
static String take_field(String *rest)
{
    String s = str_trim(*rest);
    size_t end = 0;
    while (end < s.len && s.data[end] != ' ' && s.data[end] != '\t') {
        end++;
    }
    *rest = str_trim(str_slice(s, end, s.len));
    return str_slice(s, 0, end);
}

static int parse_int(String text)
{
    int64_t value = 0;
    return str_parse_i64(text, &value) ? (int)value : 0;
}

UnitState launchd_state(int pid, int last_exit)
{
    if (pid > 0) {
        return STATE_RUNNING;
    }
    if (last_exit == 0 || last_exit == EXIT_BY_SIGKILL || last_exit == EXIT_BY_SIGTERM) {
        return STATE_STOPPED;
    }
    return STATE_FAILED;
}

void launchd_parse_services(Arena *arena, String text, UnitList *units)
{
    StringList lines = strlist_from_lines(arena, text);
    bool inside = false;
    for (size_t i = 0; i < lines.count; i++) {
        String line = lines.items[i];
        if (!inside) {
            inside = str_equal(line, S("\tservices = {"));
            continue;
        }
        if (str_equal(line, S("\t}"))) {
            return;
        }
        String rest = line;
        int pid = parse_int(take_field(&rest));
        int last_exit = parse_int(take_field(&rest));
        if (rest.len == 0) {
            continue;
        }
        unit_push(arena, units,
                  (Unit){ .name = str_copy(arena, rest), .pid = pid, .last_exit = last_exit,
                          .state = launchd_state(pid, last_exit) });
    }
}

void launchd_parse_disabled(Arena *arena, String text, StringList *disabled)
{
    StringList lines = strlist_from_lines(arena, text);
    for (size_t i = 0; i < lines.count; i++) {
        String line = str_trim(lines.items[i]);
        size_t arrow = 0;
        if (!str_starts_with(line, S("\"")) || !str_find(line, S("\" => "), &arrow)) {
            continue;
        }
        if (str_equal(str_slice(line, arrow + 5, line.len), S("disabled"))) {
            strlist_push(arena, disabled, str_copy(arena, str_slice(line, 1, arrow)));
        }
    }
}

// The keys of `launchctl print` worth showing; the rest, such as the
// coalitions and jetsam limits, are launchd's own bookkeeping.
static const char *const LAUNCHD_KEYS[] = {
    "path", "type", "state", "program", "arguments", "working directory", "stdout path", "stderr path",
    "environment", "pid", "last exit code", "runs", "properties",
};

static bool key_is_shown(String key)
{
    for (size_t i = 0; i < countof(LAUNCHD_KEYS); i++) {
        if (str_equal(key, S(LAUNCHD_KEYS[i]))) {
            return true;
        }
    }
    return false;
}

void launchd_parse_print(Arena *arena, String text, FieldList *fields)
{
    StringList lines = strlist_from_lines(arena, text);
    for (size_t i = 0; i < lines.count; i++) {
        String line = lines.items[i];
        if (line.len < 2 || line.data[0] != '\t' || line.data[1] == '\t') {
            continue;
        }
        String key, value;
        if (!str_cut(str_trim(line), '=', &key, &value)) {
            continue;
        }
        key = str_trim(key);
        value = str_trim(value);
        if (str_equal(value, S("{"))) {
            StringList items = { 0 };
            for (i++; i < lines.count && !str_equal(lines.items[i], S("\t}")); i++) {
                strlist_push(arena, &items, str_trim(lines.items[i]));
            }
            value = str_join(arena, items, S(" "));
        }
        if (key_is_shown(key)) {
            field_push(arena, fields, str_copy(arena, key), str_copy(arena, value));
        }
    }
}

static String node_text(Arena *arena, const Node *node)
{
    if (node->kind == NODE_SEQUENCE) {
        StringList items = { 0 };
        for (size_t i = 0; i < node->count; i++) {
            strlist_push(arena, &items, node_text(arena, node->items[i]));
        }
        return str_join(arena, items, S(" "));
    }
    if (node->kind == NODE_MAPPING) {
        return json_encode(arena, node);
    }
    return node->text;
}

Error launchd_parse_plist(Arena *arena, String json, FieldList *fields, Err *err)
{
    Node *root = nullptr;
    if (json_parse(arena, json, &root, err) != ERR_OK) {
        return ERR_PARSE;
    }
    if (root->kind != NODE_MAPPING) {
        return err_set(err, ERR_PARSE, "property list is not a dictionary");
    }
    for (size_t i = 0; i < root->entry_count; i++) {
        field_push(arena, fields, root->entries[i].key, node_text(arena, root->entries[i].value));
    }
    return ERR_OK;
}

[[nodiscard]] static Error launchctl(Arena *arena, const Manager *manager, String *output, Err *err, size_t count,
                                     const char *const *args)
{
    StringList argv = { 0 };
    strlist_push(arena, &argv, S("launchctl"));
    for (size_t i = 0; i < count; i++) {
        strlist_push(arena, &argv, S(args[i]));
    }
    return run_command(arena, manager, argv, output, err);
}

static void add_plist_directory(Arena *arena, UnitList *units, String directory, bool adds_unloaded)
{
    StringList names = { 0 };
    if (dir_list(arena, directory, &names, nullptr) != ERR_OK) {
        return;
    }
    for (size_t i = 0; i < names.count; i++) {
        if (!str_ends_with(names.items[i], S(".plist"))) {
            continue;
        }
        String label = str_trim_suffix(names.items[i], S(".plist"));
        Unit *unit = unit_find(units, label);
        if (unit == nullptr && !adds_unloaded) {
            continue;
        }
        if (unit == nullptr) {
            unit_push(arena, units, (Unit){ .name = label, .state = STATE_NOT_LOADED });
            unit = &units->items[units->count - 1];
        }
        if (unit->path.len == 0) {
            unit->path = path_join(arena, directory, names.items[i]);
        }
    }
}

Error launchd_list(Arena *arena, const Manager *manager, UnitList *units, Err *err)
{
    const char *domain = str_cstr(arena, launchd_domain(arena, manager));
    String services, disabled_text;
    if (launchctl(arena, manager, &services, err, 2, (const char *const[]){ "print", domain }) != ERR_OK ||
        launchctl(arena, manager, &disabled_text, err, 2, (const char *const[]){ "print-disabled", domain }) != ERR_OK) {
        return ERR_PLATFORM;
    }
    launchd_parse_services(arena, services, units);
    StringList disabled = { 0 };
    launchd_parse_disabled(arena, disabled_text, &disabled);

    bool user = manager->domain == DOMAIN_USER;
    const PlistDirectory *directories = user ? user_directories : system_directories;
    size_t count = user ? countof(user_directories) : countof(system_directories);
    String home = env_home(arena);
    for (size_t i = 0; i < count; i++) {
        String path = S(directories[i].path);
        if (!str_starts_with(path, S("/"))) {
            path = path_join(arena, home, path);
        }
        add_plist_directory(arena, units, path, directories[i].adds_unloaded);
    }
    for (size_t i = 0; i < units->count; i++) {
        Unit *unit = &units->items[i];
        unit->enabled = unit->path.len > 0 && !strlist_contains(disabled, unit->name);
    }
    return ERR_OK;
}

Error launchd_show(Arena *arena, const Manager *manager, const Unit *unit, FieldList *fields, Err *err)
{
    if (unit->state != STATE_NOT_LOADED) {
        const char *target = str_cstr(arena, launchd_target(arena, manager, unit->name));
        String text;
        if (launchctl(arena, manager, &text, err, 2, (const char *const[]){ "print", target }) != ERR_OK) {
            return ERR_PLATFORM;
        }
        launchd_parse_print(arena, text, fields);
        return ERR_OK;
    }
    StringList argv = strlist_of(arena, 5, (const char *const[]){ "plutil", "-convert", "json", "-o", "-" });
    strlist_push(arena, &argv, unit->path);
    String json;
    if (run_command(arena, manager, argv, &json, err) != ERR_OK) {
        return ERR_PLATFORM;
    }
    return launchd_parse_plist(arena, json, fields, err);
}

StringList launchd_log_paths(Arena *arena, const FieldList *fields)
{
    static const char *const keys[] = { "stdout path", "stderr path", "StandardOutPath", "StandardErrorPath" };
    StringList paths = { 0 };
    for (size_t i = 0; i < countof(keys); i++) {
        String path = field_get(fields, S(keys[i]));
        if (path.len > 0 && !str_equal(path, S("/dev/null")) && !strlist_contains(paths, path)) {
            strlist_push(arena, &paths, path);
        }
    }
    return paths;
}

Error launchd_definition(Arena *arena, const Manager *manager, const Unit *unit, String *text, Err *err)
{
    if (unit->path.len == 0) {
        return err_set(err, ERR_NOT_FOUND, "%.*s has no property list in a LaunchAgents or LaunchDaemons directory",
                       (int)unit->name.len, unit->name.data);
    }
    StringList argv = strlist_of(arena, 5, (const char *const[]){ "plutil", "-convert", "xml1", "-o", "-" });
    strlist_push(arena, &argv, unit->path);
    return run_command(arena, manager, argv, text, err);
}

[[nodiscard]] static Error launchd_load(Arena *scratch, const Manager *manager, const Unit *unit, Err *err)
{
    if (unit->path.len == 0) {
        return err_set(err, ERR_NOT_FOUND, "%.*s is not loaded and has no property list to load",
                       (int)unit->name.len, unit->name.data);
    }
    String output;
    const char *domain = str_cstr(scratch, launchd_domain(scratch, manager));
    return launchctl(scratch, manager, &output, err, 3,
                     (const char *const[]){ "bootstrap", domain, str_cstr(scratch, unit->path) });
}

// launchd_unload stops the job until it is loaded again. A job without a
// property list, such as one an app registered, cannot be loaded again by
// path, so it is only sent SIGTERM, when it runs.
[[nodiscard]] static Error launchd_unload(Arena *scratch, const Manager *manager, const Unit *unit, Err *err)
{
    const char *target = str_cstr(scratch, launchd_target(scratch, manager, unit->name));
    String output;
    if (unit->path.len == 0 && unit->pid == 0) {
        return ERR_OK;
    }
    if (unit->path.len == 0) {
        return launchctl(scratch, manager, &output, err, 3, (const char *const[]){ "kill", "SIGTERM", target });
    }
    return launchctl(scratch, manager, &output, err, 2, (const char *const[]){ "bootout", target });
}

Error launchd_act(Arena *scratch, const Manager *manager, const Unit *unit, Action action, Err *err)
{
    const char *target = str_cstr(scratch, launchd_target(scratch, manager, unit->name));
    bool loaded = unit->state != STATE_NOT_LOADED;
    String output;
    switch (action) {
    case ACTION_START:
        if (!loaded && launchd_load(scratch, manager, unit, err) != ERR_OK) {
            return ERR_PLATFORM;
        }
        return launchctl(scratch, manager, &output, err, 2, (const char *const[]){ "kickstart", target });
    case ACTION_STOP:
        return loaded ? launchd_unload(scratch, manager, unit, err) : ERR_OK;
    case ACTION_RESTART:
        if (!loaded) {
            return launchd_act(scratch, manager, unit, ACTION_START, err);
        }
        return launchctl(scratch, manager, &output, err, 3, (const char *const[]){ "kickstart", "-k", target });
    case ACTION_ENABLE:
        if (launchctl(scratch, manager, &output, err, 2, (const char *const[]){ "enable", target }) != ERR_OK ||
            (!loaded && launchd_load(scratch, manager, unit, err) != ERR_OK)) {
            return ERR_PLATFORM;
        }
        return launchctl(scratch, manager, &output, err, 2, (const char *const[]){ "kickstart", target });
    case ACTION_DISABLE:
        if (launchctl(scratch, manager, &output, err, 2, (const char *const[]){ "disable", target }) != ERR_OK) {
            return ERR_PLATFORM;
        }
        return loaded ? launchd_unload(scratch, manager, unit, err) : ERR_OK;
    }
    return ERR_INVALID_ARGUMENT;
}
