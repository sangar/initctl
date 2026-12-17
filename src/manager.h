#pragma once

#include "mc/concurrency/cancel.h"
#include "mc/core/error.h"
#include "unit.h"

// Manager is the service manager of this machine for one domain: launchd on
// macOS, systemd on Linux.
typedef enum ManagerKind { MANAGER_LAUNCHD, MANAGER_SYSTEMD } ManagerKind;

typedef struct Manager {
    ManagerKind kind;
    Domain domain;
    int uid;        // launchd's gui/<uid> domain
    Cancel *cancel; // stops a running command, which then fails with ERR_CANCELLED; may be nullptr
} Manager;

// manager_detect picks launchd when launchctl is on PATH, else systemd when
// systemctl is; ERR_UNSUPPORTED when neither is.
[[nodiscard]] Error manager_detect(Domain domain, Manager *manager, Err *err);
const char *manager_name(const Manager *manager);
const char *domain_name(Domain domain);

// manager_list fills units, sorted by name, in arena.
[[nodiscard]] Error manager_list(Arena *arena, const Manager *manager, UnitList *units, Err *err);
// manager_find stores the unit called name; ERR_NOT_FOUND when there is none.
[[nodiscard]] Error manager_find(Arena *arena, const Manager *manager, String name, Unit *unit, Err *err);
// manager_details adds what the manager keeps about unit, in its own words.
[[nodiscard]] Error manager_details(Arena *arena, const Manager *manager, const Unit *unit, FieldList *fields,
                                    Err *err);
// manager_act starts, stops, restarts, enables or disables unit.
[[nodiscard]] Error manager_act(Arena *scratch, const Manager *manager, const Unit *unit, Action action, Err *err);
// manager_logs is the last lines of the unit's log, given its details;
// ERR_NOT_FOUND when it keeps none.
[[nodiscard]] Error manager_logs(Arena *arena, const Manager *manager, const Unit *unit, const FieldList *fields,
                                 size_t lines, String *text, Err *err);
// manager_definition is the unit file or property list, as text.
[[nodiscard]] Error manager_definition(Arena *arena, const Manager *manager, const Unit *unit, String *text, Err *err);

typedef enum TerminalView { VIEW_FOLLOW_LOGS, VIEW_PAGE_LOGS, VIEW_PAGE_DEFINITION } TerminalView;
// manager_view_command is the command that shows the unit's log or
// definition on the terminal: following the log, or in a pager.
[[nodiscard]] Error manager_view_command(Arena *arena, const Manager *manager, const Unit *unit,
                                         const FieldList *fields, TerminalView view, StringList *argv, Err *err);

// run_command runs argv and stores its output. It fails with the command and
// what it wrote to stderr when the command exits non-zero.
[[nodiscard]] Error run_command(Arena *arena, const Manager *manager, StringList argv, String *output,
                                Err *err);
// last_lines is the last count lines of text.
String last_lines(String text, size_t count);
