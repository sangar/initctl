#pragma once

#include "manager.h"

// launchd_parse_services adds a unit for each job in the services block of
// `launchctl print <domain>`.
void launchd_parse_services(Arena *arena, String text, UnitList *units);
// launchd_parse_disabled adds the labels that `launchctl print-disabled` marks disabled.
void launchd_parse_disabled(Arena *arena, String text, StringList *disabled);
// launchd_parse_print adds the top-level keys of `launchctl print <service>`
// that describe the job rather than launchd's bookkeeping, with a block
// such as arguments joined into one line.
void launchd_parse_print(Arena *arena, String text, FieldList *fields);
// launchd_parse_plist adds the top-level keys of a property list converted
// with `plutil -convert json`; ERR_PARSE when it is not a JSON object.
[[nodiscard]] Error launchd_parse_plist(Arena *arena, String json, FieldList *fields, Err *err);
// launchd_state is a job's state from its pid and last exit status.
UnitState launchd_state(int pid, int last_exit);

[[nodiscard]] Error launchd_list(Arena *arena, const Manager *manager, UnitList *units, Err *err);
[[nodiscard]] Error launchd_show(Arena *arena, const Manager *manager, const Unit *unit, FieldList *fields, Err *err);
[[nodiscard]] Error launchd_act(Arena *scratch, const Manager *manager, const Unit *unit, Action action, Err *err);
// launchd_log_paths is where the job writes stdout and stderr, without duplicates.
StringList launchd_log_paths(Arena *arena, const FieldList *fields);
[[nodiscard]] Error launchd_definition(Arena *arena, const Manager *manager, const Unit *unit, String *text,
                                       Err *err);
