#pragma once

#include "manager.h"

// systemd_parse_names adds the first column of `systemctl list-units` or
// `list-unit-files` with --plain --no-legend, leaving out templates such as
// getty@.service and names already in names.
void systemd_parse_names(Arena *arena, String text, StringList *names);
// systemd_parse_show adds a unit for each block of `systemctl show`, blocks
// separated by an empty line.
void systemd_parse_show(Arena *arena, String text, UnitList *units);
// systemd_parse_fields adds every key=value line of `systemctl show`.
void systemd_parse_fields(Arena *arena, String text, FieldList *fields);

[[nodiscard]] Error systemd_list(Arena *arena, const Manager *manager, UnitList *units, Err *err);
[[nodiscard]] Error systemd_show(Arena *arena, const Manager *manager, String name, FieldList *fields, Err *err);
[[nodiscard]] Error systemd_act(Arena *scratch, const Manager *manager, String name, Action action, Err *err);
StringList systemd_command(Arena *arena, const Manager *manager, const char *program);
