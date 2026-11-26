#pragma once

#include "mc/text/str.h"

// Domain is whose services: the logged-in user's or the whole system's.
typedef enum Domain { DOMAIN_USER, DOMAIN_SYSTEM } Domain;

typedef enum UnitState { STATE_RUNNING, STATE_STOPPED, STATE_FAILED, STATE_NOT_LOADED } UnitState;

// Unit is one service, timer or launchd job, the same on both managers.
// Its strings live in the arena of the list that holds it.
typedef struct Unit {
    String name; // systemd unit name, launchd label
    String description;
    UnitState state;
    int pid;       // 0 when not running
    int last_exit; // last exit status; for launchd a negative value is a signal
    bool enabled;  // starts at boot or login
    String path;   // unit file or property list; empty when unknown
} Unit;

typedef struct UnitList {
    Unit *items;
    size_t count;
    size_t capacity;
} UnitList;

// Field is one line of a unit's details, as its manager names it.
typedef struct Field {
    String key;
    String value;
} Field;

typedef struct FieldList {
    Field *items;
    size_t count;
    size_t capacity;
} FieldList;

typedef enum Action { ACTION_START, ACTION_STOP, ACTION_RESTART, ACTION_ENABLE, ACTION_DISABLE } Action;

const char *unit_state_name(UnitState state);
const char *action_name(Action action);
// action_parse is false when name is not an action.
bool action_parse(String name, Action *action);

void unit_push(Arena *arena, UnitList *list, Unit unit);
// unit_find is nullptr when list has no unit called name.
Unit *unit_find(UnitList *list, String name);
// unit_sort orders list by name, ignoring ASCII case: names are identifiers.
void unit_sort(Arena *scratch, UnitList *list);
// unit_matches reports whether filter, ignoring case, is part of the unit's
// name or description; an empty filter matches every unit.
bool unit_matches(Arena *scratch, const Unit *unit, String filter);

void field_push(Arena *arena, FieldList *list, String key, String value);
// field_get is the value of key, or empty when list lacks it.
String field_get(const FieldList *list, String key);
