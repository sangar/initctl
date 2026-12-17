#include "manager.h"

#include "launchd.h"
#include "mc/platform/platform.h"
#include "systemd.h"

// A service manager answers in well under a second; one that takes this
// long is stuck, such as systemctl waiting on a unit that never starts.
static const int64_t COMMAND_TIMEOUT_MS = 30000;
static const size_t LOG_WINDOW_BYTES = 65536;

typedef struct CommandOutput {
    StringBuilder out;
    StringBuilder errors;
} CommandOutput;

static void append_output(void *context, String bytes)
{
    str_builder_append(&((CommandOutput *)context)->out, bytes);
}

static void append_errors(void *context, String bytes)
{
    str_builder_append(&((CommandOutput *)context)->errors, bytes);
}

Error run_command(Arena *arena, const Manager *manager, StringList argv, String *output, Err *err)
{
    CommandOutput captured = { str_builder_create(arena, 4096), str_builder_create(arena, 256) };
    ProcessStreamOptions options = {
        .timeout_ms = COMMAND_TIMEOUT_MS,
        .cancel = manager->cancel,
        .sink = append_output,
        .stderr_sink = append_errors,
        .context = &captured,
    };
    ProcessResult result = { 0 };
    Arena *scratch = arena_create(0);
    Error status = process_run_stream(scratch, argv, options, &result, err);
    arena_destroy(scratch);
    if (status != ERR_OK) {
        return status;
    }
    String out = str_builder_finish(&captured.out);
    if (result.exit_code != 0) {
        String errors = str_builder_finish(&captured.errors);
        String command = str_join(arena, argv, S(" "));
        String detail = str_trim(errors.len > 0 ? errors : out);
        return err_set(err, ERR_PLATFORM, "%.*s: %.*s", (int)command.len, command.data, (int)detail.len, detail.data);
    }
    *output = out;
    return ERR_OK;
}

String last_lines(String text, size_t count)
{
    size_t end = text.len;
    if (end > 0 && text.data[end - 1] == '\n') {
        end--;
    }
    size_t start = end;
    while (start > 0) {
        if (text.data[start - 1] == '\n' && count-- <= 1) {
            break;
        }
        start--;
    }
    return str_slice(text, start, end);
}

Error manager_detect(Domain domain, Manager *manager, Err *err)
{
    Arena *scratch = arena_create(0);
    String path;
    bool launchd = process_look_path(scratch, S("launchctl"), &path);
    bool systemd = !launchd && process_look_path(scratch, S("systemctl"), &path);
    arena_destroy(scratch);
    if (!launchd && !systemd) {
        return err_set(err, ERR_UNSUPPORTED, "found neither launchctl nor systemctl on PATH");
    }
    *manager = (Manager){
        .kind = launchd ? MANAGER_LAUNCHD : MANAGER_SYSTEMD,
        .domain = domain,
        .uid = process_user_id(),
    };
    return ERR_OK;
}

const char *manager_name(const Manager *manager)
{
    return manager->kind == MANAGER_LAUNCHD ? "launchd" : "systemd";
}

const char *domain_name(Domain domain)
{
    return domain == DOMAIN_USER ? "user" : "system";
}

Error manager_list(Arena *arena, const Manager *manager, UnitList *units, Err *err)
{
    Error status = manager->kind == MANAGER_LAUNCHD ? launchd_list(arena, manager, units, err)
                                                    : systemd_list(arena, manager, units, err);
    if (status == ERR_OK) {
        unit_sort(arena, units);
    }
    return status;
}

Error manager_find(Arena *arena, const Manager *manager, String name, Unit *unit, Err *err)
{
    UnitList units = { 0 };
    if (manager_list(arena, manager, &units, err) != ERR_OK) {
        return ERR_PLATFORM;
    }
    Unit *found = unit_find(&units, name);
    if (found == nullptr) {
        return err_set(err, ERR_NOT_FOUND, "no %s %s service called %.*s", domain_name(manager->domain),
                       manager_name(manager), (int)name.len, name.data);
    }
    *unit = *found;
    return ERR_OK;
}

Error manager_details(Arena *arena, const Manager *manager, const Unit *unit, FieldList *fields, Err *err)
{
    return manager->kind == MANAGER_LAUNCHD ? launchd_show(arena, manager, unit, fields, err)
                                            : systemd_show(arena, manager, unit->name, fields, err);
}

Error manager_act(Arena *scratch, const Manager *manager, const Unit *unit, Action action, Err *err)
{
    return manager->kind == MANAGER_LAUNCHD ? launchd_act(scratch, manager, unit, action, err)
                                            : systemd_act(scratch, manager, unit->name, action, err);
}

[[nodiscard]] static Error log_paths(Arena *arena, const Unit *unit, const FieldList *fields, StringList *paths, Err *err)
{
    *paths = launchd_log_paths(arena, fields);
    if (paths->count == 0) {
        return err_set(err, ERR_NOT_FOUND, "%.*s writes no log file: it sets neither StandardOutPath nor StandardErrorPath",
                       (int)unit->name.len, unit->name.data);
    }
    return ERR_OK;
}

[[nodiscard]] static Error read_range(int fd, char *buffer, size_t size, int64_t offset, size_t *len, Err *err)
{
    *len = 0;
    size_t got = 1;
    while (*len < size && got > 0) {
        if (file_pread(fd, buffer + *len, size - *len, offset + (int64_t)*len, &got, err) != ERR_OK) {
            return ERR_IO;
        }
        *len += got;
    }
    return ERR_OK;
}

// read_last_lines reads back from the end of the log at path until it has
// count lines, since a log can be far larger than what is shown of it.
[[nodiscard]] static Error read_last_lines(Arena *arena, String path, size_t count, String *text, Err *err)
{
    FileInfo info;
    if (file_info_follow(path, &info, err) != ERR_OK) {
        return ERR_IO;
    }
    if (!info.is_regular) {
        return err_set(err, ERR_IO, "%.*s %s", (int)path.len, path.data,
                       info.exists ? "is not a file" : "does not exist");
    }
    int fd;
    if (file_open_read(path, &fd, err) != ERR_OK) {
        return ERR_IO;
    }
    Error status = ERR_OK;
    bool complete = false;
    for (size_t window = LOG_WINDOW_BYTES; status == ERR_OK && !complete; window *= 2) {
        int64_t offset = info.size > (int64_t)window ? info.size - (int64_t)window : 0;
        char *buffer = arena_push(arena, window);
        size_t len = 0;
        status = read_range(fd, buffer, (size_t)(info.size - offset), offset, &len, err);
        *text = last_lines((String){ buffer, len }, count);
        complete = offset == 0 || text->data > buffer;
    }
    file_close(fd);
    return status;
}

static StringList journalctl(Arena *arena, const Manager *manager, String name)
{
    StringList argv = systemd_command(arena, manager, "journalctl");
    strlist_push(arena, &argv, S("--unit"));
    strlist_push(arena, &argv, name);
    return argv;
}

Error manager_logs(Arena *arena, const Manager *manager, const Unit *unit, const FieldList *fields, size_t lines,
                   String *text, Err *err)
{
    if (manager->kind == MANAGER_SYSTEMD) {
        StringList argv = journalctl(arena, manager, unit->name);
        strlist_push(arena, &argv, str_format(arena, "--lines=%zu", lines));
        strlist_push(arena, &argv, S("--no-pager"));
        strlist_push(arena, &argv, S("--output=short-iso"));
        return run_command(arena, manager, argv, text, err);
    }
    StringList paths = { 0 };
    if (log_paths(arena, unit, fields, &paths, err) != ERR_OK) {
        return ERR_NOT_FOUND;
    }
    StringBuilder out = str_builder_create(arena, 4096);
    for (size_t i = 0; i < paths.count; i++) {
        String last;
        if (read_last_lines(arena, paths.items[i], lines, &last, err) != ERR_OK) {
            return ERR_IO;
        }
        if (paths.count > 1) {
            str_builder_append_format(&out, "==> %.*s <==\n", (int)paths.items[i].len, paths.items[i].data);
        }
        str_builder_append(&out, last);
        str_builder_append_char(&out, '\n');
    }
    *text = str_builder_finish(&out);
    return ERR_OK;
}

Error manager_definition(Arena *arena, const Manager *manager, const Unit *unit, String *text, Err *err)
{
    if (manager->kind == MANAGER_LAUNCHD) {
        return launchd_definition(arena, manager, unit, text, err);
    }
    StringList argv = systemd_command(arena, manager, "systemctl");
    strlist_push(arena, &argv, S("cat"));
    strlist_push(arena, &argv, S("--"));
    strlist_push(arena, &argv, unit->name);
    return run_command(arena, manager, argv, text, err);
}

static StringList systemd_view_command(Arena *arena, const Manager *manager, const Unit *unit, TerminalView view)
{
    if (view == VIEW_PAGE_DEFINITION) {
        StringList argv = systemd_command(arena, manager, "systemctl");
        strlist_push(arena, &argv, S("cat"));
        strlist_push(arena, &argv, S("--"));
        strlist_push(arena, &argv, unit->name);
        return argv;
    }
    StringList argv = journalctl(arena, manager, unit->name);
    strlist_push(arena, &argv, view == VIEW_FOLLOW_LOGS ? S("--follow") : S("--pager-end"));
    return argv;
}

Error manager_view_command(Arena *arena, const Manager *manager, const Unit *unit, const FieldList *fields,
                           TerminalView view, StringList *argv, Err *err)
{
    if (manager->kind == MANAGER_SYSTEMD) {
        *argv = systemd_view_command(arena, manager, unit, view);
        return ERR_OK;
    }
    if (view == VIEW_PAGE_DEFINITION) {
        if (unit->path.len == 0) {
            return err_set(err, ERR_NOT_FOUND, "%.*s has no property list", (int)unit->name.len, unit->name.data);
        }
        *argv = strlist_of(arena, 2, (const char *const[]){ "less", "--" });
        strlist_push(arena, argv, unit->path);
        return ERR_OK;
    }
    StringList paths = { 0 };
    if (log_paths(arena, unit, fields, &paths, err) != ERR_OK) {
        return ERR_NOT_FOUND;
    }
    *argv = view == VIEW_FOLLOW_LOGS ? strlist_of(arena, 3, (const char *const[]){ "tail", "-F", "--" })
                                     : strlist_of(arena, 3, (const char *const[]){ "less", "+G", "--" });
    strlist_push_all(arena, argv, paths);
    return ERR_OK;
}
