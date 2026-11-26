#include "unit.h"

#include "mc/container/sort.h"
#include "mc/text/unicode.h"

static const char *const state_names[] = {
    [STATE_RUNNING] = "running",
    [STATE_STOPPED] = "stopped",
    [STATE_FAILED] = "failed",
    [STATE_NOT_LOADED] = "not-loaded",
};

static const char *const action_names[] = {
    [ACTION_START] = "start",
    [ACTION_STOP] = "stop",
    [ACTION_RESTART] = "restart",
    [ACTION_ENABLE] = "enable",
    [ACTION_DISABLE] = "disable",
};

const char *unit_state_name(UnitState state)
{
    return state_names[state];
}

const char *action_name(Action action)
{
    return action_names[action];
}

bool action_parse(String name, Action *action)
{
    for (size_t i = 0; i < countof(action_names); i++) {
        if (str_equal(name, S(action_names[i]))) {
            *action = (Action)i;
            return true;
        }
    }
    return false;
}

void unit_push(Arena *arena, UnitList *list, Unit unit)
{
    list->items = arena_grow(arena, list->items, &list->capacity, list->count, sizeof *list->items);
    list->items[list->count++] = unit;
}

Unit *unit_find(UnitList *list, String name)
{
    for (size_t i = 0; i < list->count; i++) {
        if (str_equal(list->items[i].name, name)) {
            return &list->items[i];
        }
    }
    return nullptr;
}

static int compare_names(const void *context, const void *a, const void *b)
{
    return str_compare_ignore_case(((const Unit *)a)->name, ((const Unit *)b)->name);
}

void unit_sort(Arena *scratch, UnitList *list)
{
    sort_stable(scratch, list->items, list->count, sizeof *list->items, compare_names, nullptr);
}

bool unit_matches(Arena *scratch, const Unit *unit, String filter)
{
    if (filter.len == 0) {
        return true;
    }
    ArenaMark mark = arena_mark(scratch);
    String needle = unicode_lower(scratch, filter);
    bool found = str_contains(unicode_lower(scratch, unit->name), needle) ||
                 str_contains(unicode_lower(scratch, unit->description), needle);
    arena_release(mark);
    return found;
}

void field_push(Arena *arena, FieldList *list, String key, String value)
{
    list->items = arena_grow(arena, list->items, &list->capacity, list->count, sizeof *list->items);
    list->items[list->count++] = (Field){ key, value };
}

String field_get(const FieldList *list, String key)
{
    for (size_t i = 0; i < list->count; i++) {
        if (str_equal(list->items[i].key, key)) {
            return list->items[i].value;
        }
    }
    return (String){ 0 };
}
