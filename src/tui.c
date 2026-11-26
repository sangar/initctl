#include "tui.h"

#include <stdio.h>

#include "mc/platform/platform.h"
#include "mc/platform/terminal.h"
#include "mc/term/draw.h"
#include "mc/text/utf8.h"

static const int64_t REFRESH_MS = 2000;
static const int64_t STATUS_MS = 4000;
static const size_t LOG_TAIL_LINES = 50;
static const int MIN_SPLIT_WIDTH = 90;

typedef struct Palette {
    Rgb background;
    Rgb text;
    Rgb muted;
    Rgb border;
    Rgb glow;
    Rgb selection;
    Rgb running;
    Rgb stopped;
    Rgb failed;
    Rgb key;
} Palette;

// Tokyo Night, as bprocs draws it.
static const Palette PALETTE = {
    .background = { 0x1a, 0x1b, 0x26 },
    .text = { 0xc0, 0xca, 0xf5 },
    .muted = { 0x56, 0x5f, 0x89 },
    .border = { 0x3b, 0x42, 0x61 },
    .glow = { 0x7a, 0xa2, 0xf7 },
    .selection = { 0x28, 0x34, 0x57 },
    .running = { 0x9e, 0xce, 0x6a },
    .stopped = { 0x73, 0x7a, 0xa2 },
    .failed = { 0xf7, 0x76, 0x8e },
    .key = { 0xff, 0x9e, 0x64 },
};

struct Tui {
    Arena *arena; // the Tui itself
    Manager manager;
    Arena *units_arena; // the units and the visible indexes, reset on refresh
    UnitList units;
    size_t *visible; // indexes into units of those the filter matches
    size_t visible_count;
    size_t cursor; // index into visible
    size_t offset; // first visible row in view
    size_t list_height;
    Arena *details_arena; // the selected unit's details, reset when it changes
    char details_name[512];
    FieldList fields;
    String log_tail;
    String details_error;
    Arena *scratch; // a page command, reset on each key
    char filter[256];
    size_t filter_len;
    bool filtering;
    bool help;
    bool confirming;
    Action confirm_action;
    char confirm_name[512]; // copied so that a refresh while the question is open cannot change it
    char status[512];
    bool status_error;
    int64_t status_until;
};

static String filter_text(const Tui *tui)
{
    return (String){ tui->filter, tui->filter_len };
}

static const Unit *selected(const Tui *tui)
{
    return tui->visible_count > 0 ? &tui->units.items[tui->visible[tui->cursor]] : nullptr;
}

[[gnu::format(printf, 3, 4)]] static void set_status(Tui *tui, bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(tui->status, sizeof tui->status, format, args);
    va_end(args);
    tui->status_error = error;
    tui->status_until = clock_monotonic_ns() + STATUS_MS * NS_PER_MILLISECOND;
}

static void copy_name(char *out, size_t size, String name)
{
    snprintf(out, size, "%.*s", (int)name.len, name.data);
}

// apply_filter recomputes the visible units, keeping the cursor on keep.
static void apply_filter(Tui *tui, String keep)
{
    tui->visible = arena_push(tui->units_arena, (tui->units.count + 1) * sizeof *tui->visible);
    tui->visible_count = 0;
    tui->cursor = 0;
    for (size_t i = 0; i < tui->units.count; i++) {
        if (!unit_matches(tui->scratch, &tui->units.items[i], filter_text(tui))) {
            continue;
        }
        if (str_equal(tui->units.items[i].name, keep)) {
            tui->cursor = tui->visible_count;
        }
        tui->visible[tui->visible_count++] = i;
    }
}

void tui_refresh(Tui *tui)
{
    char keep[512] = "";
    if (selected(tui) != nullptr) {
        copy_name(keep, sizeof keep, selected(tui)->name);
    }
    arena_reset(tui->units_arena);
    tui->units = (UnitList){ 0 };
    Err err = { 0 };
    if (manager_list(tui->units_arena, &tui->manager, &tui->units, &err) != ERR_OK) {
        set_status(tui, true, "%s", err.msg);
    }
    apply_filter(tui, S(keep));
}

Tui *tui_create(Manager manager)
{
    Arena *arena = arena_create(0);
    Tui *tui = arena_push(arena, sizeof *tui);
    *tui = (Tui){
        .arena = arena,
        .manager = manager,
        .units_arena = arena_create(0),
        .details_arena = arena_create(0),
        .scratch = arena_create(0),
    };
    tui_refresh(tui);
    return tui;
}

void tui_destroy(Tui *tui)
{
    arena_destroy(tui->units_arena);
    arena_destroy(tui->details_arena);
    arena_destroy(tui->scratch);
    arena_destroy(tui->arena);
}

void tui_load_details(Tui *tui)
{
    const Unit *unit = selected(tui);
    String name = unit != nullptr ? unit->name : S("");
    if (str_equal(S(tui->details_name), name)) {
        return;
    }
    copy_name(tui->details_name, sizeof tui->details_name, name);
    arena_reset(tui->details_arena);
    tui->fields = (FieldList){ 0 };
    tui->log_tail = (String){ 0 };
    tui->details_error = (String){ 0 };
    if (unit == nullptr) {
        return;
    }
    Err err = { 0 };
    if (manager_details(tui->details_arena, &tui->manager, unit, &tui->fields, &err) != ERR_OK) {
        tui->details_error = str_copy(tui->details_arena, S(err.msg));
        return;
    }
    if (manager_logs(tui->details_arena, &tui->manager, unit, &tui->fields, LOG_TAIL_LINES, &tui->log_tail, &err) !=
        ERR_OK) {
        tui->log_tail = str_copy(tui->details_arena, S(err.msg));
    }
}

static void move_cursor(Tui *tui, int64_t delta)
{
    if (tui->visible_count == 0) {
        return;
    }
    int64_t last = (int64_t)tui->visible_count - 1;
    int64_t cursor = (int64_t)tui->cursor + delta;
    tui->cursor = (size_t)(cursor < 0 ? 0 : cursor > last ? last : cursor);
}

static void act_on(Tui *tui, String name, Action action)
{
    const Unit *unit = unit_find(&tui->units, name);
    if (unit == nullptr) {
        set_status(tui, true, "%.*s is gone; nothing done", (int)name.len, name.data);
        return;
    }
    Err err = { 0 };
    if (manager_act(tui->scratch, &tui->manager, unit, action, &err) != ERR_OK) {
        bool needs_root = tui->manager.domain == DOMAIN_SYSTEM && tui->manager.uid != 0;
        set_status(tui, true, "%s%s", err.msg, needs_root ? " (system services need sudo ictl)" : "");
    } else {
        set_status(tui, false, "%s %.*s", action_name(action), (int)unit->name.len, unit->name.data);
    }
    tui->details_name[0] = '\0';
    tui_refresh(tui);
}

// asks_first is true for the actions that interrupt a running service or
// keep it from starting at boot.
static bool asks_first(Action action)
{
    return action == ACTION_STOP || action == ACTION_RESTART || action == ACTION_DISABLE;
}

static void request(Tui *tui, Action action)
{
    const Unit *unit = selected(tui);
    if (unit == nullptr) {
        return;
    }
    if (!asks_first(action)) {
        act_on(tui, unit->name, action);
        return;
    }
    tui->confirming = true;
    tui->confirm_action = action;
    copy_name(tui->confirm_name, sizeof tui->confirm_name, unit->name);
}

static void answer(Tui *tui, Event event)
{
    tui->confirming = false;
    if (event.key == KEY_ENTER || (event.key == KEY_CHAR && (event.codepoint == 'y' || event.codepoint == 'Y'))) {
        tui_refresh(tui);
        act_on(tui, S(tui->confirm_name), tui->confirm_action);
    }
}

static void open_view(Tui *tui, TerminalView terminal_view, StringList *page_command)
{
    const Unit *unit = selected(tui);
    if (unit == nullptr) {
        return;
    }
    tui_load_details(tui);
    Err err = { 0 };
    if (manager_view_command(tui->scratch, &tui->manager, unit, &tui->fields, terminal_view, page_command, &err) !=
        ERR_OK) {
        set_status(tui, true, "%s", err.msg);
    }
}

static void switch_domain(Tui *tui)
{
    tui->manager.domain = tui->manager.domain == DOMAIN_USER ? DOMAIN_SYSTEM : DOMAIN_USER;
    tui->cursor = 0;
    tui->offset = 0;
    tui->visible_count = 0;
    set_status(tui, false, "%s services", domain_name(tui->manager.domain));
    tui_refresh(tui);
}

static bool is_continuation_byte(char byte)
{
    return ((unsigned char)byte & 0xc0) == 0x80;
}

static void remove_last_character(Tui *tui)
{
    while (tui->filter_len > 0 && is_continuation_byte(tui->filter[tui->filter_len - 1])) {
        tui->filter_len--;
    }
    if (tui->filter_len > 0) {
        tui->filter_len--;
    }
}

static void handle_filter_key(Tui *tui, Event event)
{
    String keep = selected(tui) != nullptr ? selected(tui)->name : S("");
    char name[512];
    copy_name(name, sizeof name, keep);
    if (event.key == KEY_ESCAPE) {
        tui->filter_len = 0;
        tui->filtering = false;
    } else if (event.key == KEY_ENTER) {
        tui->filtering = false;
    } else if (event.key == KEY_BACKSPACE) {
        remove_last_character(tui);
    } else if (event.key == KEY_CHAR && !event.ctrl && tui->filter_len + UTF8_MAX_BYTES < sizeof tui->filter) {
        tui->filter_len += utf8_encode(event.codepoint, tui->filter + tui->filter_len);
    } else {
        return;
    }
    apply_filter(tui, S(name));
}

bool tui_handle(Tui *tui, Event event, StringList *page_command)
{
    arena_reset(tui->scratch);
    *page_command = (StringList){ 0 };
    if (event.key == KEY_CHAR && event.ctrl && event.codepoint == 'c') {
        return false;
    }
    if (tui->confirming) {
        answer(tui, event);
        return true;
    }
    if (tui->help) {
        tui->help = false;
        return true;
    }
    if (tui->filtering) {
        handle_filter_key(tui, event);
        return true;
    }
    int64_t page = tui->list_height > 1 ? (int64_t)tui->list_height - 1 : 1;
    switch (event.key) {
    case KEY_UP: move_cursor(tui, -1); return true;
    case KEY_DOWN: move_cursor(tui, 1); return true;
    case KEY_PAGE_UP: move_cursor(tui, -page); return true;
    case KEY_PAGE_DOWN: move_cursor(tui, page); return true;
    case KEY_HOME: move_cursor(tui, INT32_MIN); return true;
    case KEY_END: move_cursor(tui, INT32_MAX); return true;
    case KEY_TAB: switch_domain(tui); return true;
    case KEY_ESCAPE:
        tui->filter_len = 0;
        apply_filter(tui, selected(tui) != nullptr ? selected(tui)->name : S(""));
        return true;
    case KEY_CHAR: break;
    default: return true;
    }
    switch (event.codepoint) {
    case 'q': return false;
    case 'k': move_cursor(tui, -1); break;
    case 'j': move_cursor(tui, 1); break;
    case 'g': move_cursor(tui, INT32_MIN); break;
    case 'G': move_cursor(tui, INT32_MAX); break;
    case '/': tui->filtering = true; break;
    case '?': tui->help = true; break;
    case 's': request(tui, ACTION_START); break;
    case 'x': request(tui, ACTION_STOP); break;
    case 'r': request(tui, ACTION_RESTART); break;
    case 'e': request(tui, ACTION_ENABLE); break;
    case 'd': request(tui, ACTION_DISABLE); break;
    case 'l': open_view(tui, VIEW_PAGE_LOGS, page_command); break;
    case 'c': open_view(tui, VIEW_PAGE_DEFINITION, page_command); break;
    default: break;
    }
    return true;
}

static Rgb state_color(UnitState state)
{
    switch (state) {
    case STATE_RUNNING: return PALETTE.running;
    case STATE_FAILED: return PALETTE.failed;
    case STATE_STOPPED: return PALETTE.stopped;
    case STATE_NOT_LOADED: return PALETTE.muted;
    }
    return PALETTE.text;
}

static Panel panel(String title, String info)
{
    return (Panel){ .title = title, .title_color = PALETTE.text, .info = info, .info_color = PALETTE.muted,
                    .border = PALETTE.border, .glow = PALETTE.glow };
}

static void draw_empty(Tui *tui, Screen *screen, Rect rect)
{
    String text = tui->filter_len > 0
                      ? str_format(tui->scratch, "nothing matches “%.*s”", (int)tui->filter_len, tui->filter)
                      : str_format(tui->scratch, "no %s services", domain_name(tui->manager.domain));
    int width = (int)utf8_width(text);
    int x = rect.x + (rect.width > width ? (rect.width - width) / 2 : 0);
    screen_text(screen, x, rect.y + rect.height / 2, rect.width, text, PALETTE.muted, 0);
}

static void draw_list(Tui *tui, Screen *screen, Rect rect)
{
    String info = tui->filtering || tui->filter_len > 0
                      ? str_format(tui->scratch, "filter: %.*s%s  %zu/%zu", (int)tui->filter_len, tui->filter,
                                   tui->filtering ? "▏" : "", tui->visible_count, tui->units.count)
                      : str_format(tui->scratch, "%zu/%zu", tui->visible_count, tui->units.count);
    String title = str_format(tui->scratch, "%s %s", manager_name(&tui->manager), domain_name(tui->manager.domain));
    draw_panel(screen, rect, panel(title, info));
    Rect inner = rect_inner(rect);
    tui->list_height = inner.height > 0 ? (size_t)inner.height : 1;
    if (tui->cursor < tui->offset) {
        tui->offset = tui->cursor;
    } else if (tui->cursor >= tui->offset + tui->list_height) {
        tui->offset = tui->cursor - tui->list_height + 1;
    }
    if (tui->visible_count == 0) {
        draw_empty(tui, screen, inner);
    }
    int pid_x = inner.x + inner.width - 7;
    int state_x = pid_x - 11;
    for (int row = 0; row < inner.height && tui->offset + (size_t)row < tui->visible_count; row++) {
        size_t index = tui->offset + (size_t)row;
        const Unit *unit = &tui->units.items[tui->visible[index]];
        int y = inner.y + row;
        if (index == tui->cursor) {
            screen_paint(screen, (Rect){ inner.x, y, inner.width, 1 }, PALETTE.selection);
        }
        screen_glyph(screen, inner.x + 1, y, unit->enabled ? 0x25cf : 0x25cb, state_color(unit->state), 0);
        screen_text(screen, inner.x + 3, y, state_x - inner.x - 4, unit->name, PALETTE.text,
                    index == tui->cursor ? ATTR_BOLD : 0);
        screen_text(screen, state_x, y, 10, S(unit_state_name(unit->state)), state_color(unit->state), 0);
        if (unit->pid > 0) {
            draw_text_right(screen, inner.x + inner.width - 1, y, str_format(tui->scratch, "%d", unit->pid),
                            PALETTE.muted, 0);
        }
    }
}

// draw_lines puts the last rows of text that fit, one line per row, cut at the width.
static void draw_lines(Tui *tui, Screen *screen, Rect rect, String text, Rgb color)
{
    StringList lines = strlist_from_lines(tui->scratch, str_trim_suffix(text, S("\n")));
    size_t first = lines.count > (size_t)rect.height ? lines.count - (size_t)rect.height : 0;
    for (size_t i = first; i < lines.count; i++) {
        screen_styled(screen, rect.x, rect.y + (int)(i - first), rect.width, lines.items[i], color, 0);
    }
}

static void draw_details(Tui *tui, Screen *screen, Rect rect)
{
    const Unit *unit = selected(tui);
    int fields_height = rect.height / 2;
    Rect top = { rect.x, rect.y, rect.width, fields_height };
    Rect bottom = { rect.x, rect.y + fields_height, rect.width, rect.height - fields_height };
    draw_panel(screen, top, panel(unit != nullptr ? unit->name : S("details"), S("")));
    draw_panel(screen, bottom, panel(S("log"), S("l opens it in a pager")));
    Rect inner = rect_inner(top);
    if (tui->details_error.len > 0) {
        draw_lines(tui, screen, inner, tui->details_error, PALETTE.failed);
    }
    int key_width = 0;
    for (size_t i = 0; i < tui->fields.count; i++) {
        int width = (int)utf8_width(tui->fields.items[i].key);
        key_width = width > key_width ? width : key_width;
    }
    key_width = key_width < inner.width / 3 ? key_width : inner.width / 3;
    for (int row = 0; row < inner.height && (size_t)row < tui->fields.count; row++) {
        const Field *field = &tui->fields.items[row];
        screen_text(screen, inner.x + 1, inner.y + row, key_width, field->key, PALETTE.muted, 0);
        screen_text(screen, inner.x + key_width + 3, inner.y + row, inner.width - key_width - 4, field->value,
                    PALETTE.text, 0);
    }
    Rect log = rect_inner(bottom);
    log.x += 1;
    log.width -= 2;
    draw_lines(tui, screen, log, tui->log_tail, PALETTE.text);
}

// draw_hints puts "key label" pairs on the bottom edge of the panels, btop
// style, or the status while it is fresh.
static void draw_hints(Tui *tui, Screen *screen, int y)
{
    static const char *const HINTS[][2] = {
        { "s", "start" }, { "x", "stop" },       { "r", "restart" }, { "e", "enable" },
        { "d", "disable" }, { "l", "log" },      { "c", "definition" }, { "/", "filter" },
        { "tab", "user/system" }, { "?", "help" }, { "q", "quit" },
    };
    int x = 2;
    int end = screen_width(screen) - 2;
    if (tui->status[0] != '\0' && clock_monotonic_ns() < tui->status_until) {
        screen_text(screen, x, y, end - x, str_format(tui->scratch, " %s ", tui->status),
                    tui->status_error ? PALETTE.failed : PALETTE.running, ATTR_BOLD);
        return;
    }
    for (size_t i = 0; i < countof(HINTS); i++) {
        String key = S(HINTS[i][0]);
        String label = S(HINTS[i][1]);
        if (x + (int)(utf8_width(key) + utf8_width(label)) + 3 > end) {
            break;
        }
        x += screen_text(screen, x, y, end - x, S(" "), PALETTE.muted, 0);
        x += screen_text(screen, x, y, end - x, key, PALETTE.key, ATTR_BOLD);
        x += screen_text(screen, x, y, end - x, S(" "), PALETTE.muted, 0);
        x += screen_text(screen, x, y, end - x, label, PALETTE.muted, 0);
        x += screen_text(screen, x, y, end - x, S(" "), PALETTE.muted, 0);
    }
}

static Rect centered(Screen *screen, int width, int height)
{
    int screen_w = screen_width(screen);
    int screen_h = screen_height(screen);
    width = width < screen_w - 2 ? width : screen_w - 2;
    height = height < screen_h - 2 ? height : screen_h - 2;
    return (Rect){ (screen_w - width) / 2, (screen_h - height) / 2, width, height };
}

static void draw_dialog(Screen *screen, Rect rect, String title, String info)
{
    screen_shade(screen, (Rect){ 0, 0, screen_width(screen), screen_height(screen) }, 0.5);
    screen_paint(screen, rect, PALETTE.background);
    draw_panel(screen, rect, panel(title, info));
}

static const char *confirm_verb(Action action)
{
    switch (action) {
    case ACTION_STOP: return "Stop";
    case ACTION_RESTART: return "Restart";
    case ACTION_DISABLE: return "Disable";
    case ACTION_START:
    case ACTION_ENABLE: break;
    }
    return action_name(action);
}

static void draw_confirm(Tui *tui, Screen *screen)
{
    String question = str_format(tui->scratch, "%s %s?", confirm_verb(tui->confirm_action), tui->confirm_name);
    Rect rect = centered(screen, (int)utf8_width(question) + 6, 5);
    draw_dialog(screen, rect, S(action_name(tui->confirm_action)), S(""));
    Rect inner = rect_inner(rect);
    screen_text(screen, inner.x + 2, inner.y, inner.width - 2, question, PALETTE.text, ATTR_BOLD);
    int x = inner.x + 2;
    x += screen_text(screen, x, inner.y + 2, inner.width, S("y"), PALETTE.key, ATTR_BOLD);
    x += screen_text(screen, x, inner.y + 2, inner.width, S(" yes   "), PALETTE.muted, 0);
    x += screen_text(screen, x, inner.y + 2, inner.width, S("n"), PALETTE.key, ATTR_BOLD);
    screen_text(screen, x, inner.y + 2, inner.width, S(" no"), PALETTE.muted, 0);
}

static void draw_help(Screen *screen)
{
    static const char *const KEYS[][2] = {
        { "↑ ↓  j k  pgup pgdn", "move" },
        { "home end  g G", "first, last" },
        { "/", "filter" },
        { "esc", "clear the filter" },
        { "tab", "switch between user and system services" },
        { "s", "start" },
        { "x", "stop, after asking" },
        { "r", "restart, after asking" },
        { "e", "enable" },
        { "d", "disable, after asking" },
        { "l", "open the log in a pager" },
        { "c", "open the definition in a pager" },
        { "q  ctrl-c", "quit" },
    };
    Rect rect = centered(screen, 68, (int)countof(KEYS) + 4);
    draw_dialog(screen, rect, S("help"), S("any key closes"));
    Rect inner = rect_inner(rect);
    for (size_t i = 0; i < countof(KEYS) && (int)i < inner.height - 1; i++) {
        int y = inner.y + 1 + (int)i;
        screen_text(screen, inner.x + 2, y, 22, S(KEYS[i][0]), PALETTE.key, ATTR_BOLD);
        screen_text(screen, inner.x + 24, y, inner.width - 24, S(KEYS[i][1]), PALETTE.text, 0);
    }
}

void tui_draw(Tui *tui, Screen *screen)
{
    arena_reset(tui->scratch);
    int width = screen_width(screen);
    int height = screen_height(screen);
    screen_paint(screen, (Rect){ 0, 0, width, height }, PALETTE.background);
    Rect body = { 0, 0, width, height };
    if (width >= MIN_SPLIT_WIDTH) {
        int list_width = width * 2 / 5;
        draw_list(tui, screen, (Rect){ body.x, body.y, list_width, body.height });
        draw_details(tui, screen, (Rect){ list_width, body.y, width - list_width, body.height });
    } else {
        draw_list(tui, screen, body);
    }
    draw_hints(tui, screen, height - 1);
    if (tui->confirming) {
        draw_confirm(tui, screen);
    } else if (tui->help) {
        draw_help(screen);
    }
}

// ---- the terminal ----

static const char ENTER_SCREEN[] = "\x1b[?1049h\x1b[?25l";
static const char LEAVE_SCREEN[] = "\x1b[0m\x1b[?25h\x1b[?1049l";

typedef struct Session {
    Terminal *terminal;
    Screen *screen;
    Arena *frame;
} Session;

[[nodiscard]] static Error session_open(Session *session, Err *err)
{
    if (terminal_open(&session->terminal, err) != ERR_OK) {
        return ERR_PLATFORM;
    }
    TerminalSize size = terminal_size(session->terminal);
    screen_resize(session->screen, size.columns, size.rows);
    return terminal_write(session->terminal, S(ENTER_SCREEN), err);
}

static void session_close(Session *session)
{
    Error restored = terminal_write(session->terminal, S(LEAVE_SCREEN), nullptr);
    unused(restored);
    terminal_close(session->terminal);
    session->terminal = nullptr;
}

[[nodiscard]] static Error render(Session *session, Tui *tui, Err *err)
{
    arena_reset(session->frame);
    tui_load_details(tui);
    tui_draw(tui, session->screen);
    StringBuilder out = str_builder_create(session->frame, 65536);
    screen_render(session->screen, &out);
    return terminal_write(session->terminal, str_builder_finish(&out), err);
}

// read_events decodes the input waiting on the terminal and handles each
// event; false once the user quits.
static bool read_events(Session *session, Tui *tui, StringList *page_command)
{
    unsigned char bytes[256];
    size_t len = 0;
    while (len < sizeof bytes && terminal_read_byte(session->terminal, len == 0 ? 0 : 5, &bytes[len])) {
        len++;
    }
    size_t at = 0;
    while (at < len) {
        Event event;
        size_t used = 0;
        String rest = { (const char *)bytes + at, len - at };
        if (!input_decode(rest, true, &event, &used) || used == 0) {
            break;
        }
        at += used;
        if (!tui_handle(tui, event, page_command)) {
            return false;
        }
        if (page_command->count > 0) {
            return true;
        }
    }
    return true;
}

// run_page hands the terminal to command, such as a pager, until it exits.
[[nodiscard]] static Error run_page(Session *session, Arena *arena, StringList command, Err *err)
{
    session_close(session);
    int exit_code = 0;
    Error status = process_run_interactive(arena, command, &exit_code, err);
    Error reopened = session_open(session, status == ERR_OK ? err : nullptr);
    screen_invalidate(session->screen);
    return status != ERR_OK ? status : reopened;
}

int tui_main(Manager manager)
{
    Session session = { .frame = arena_create(0) };
    session.screen = screen_create(color_depth_detect(session.frame, true));
    Err err = { 0 };
    Error status = session_open(&session, &err);
    Tui *tui = status == ERR_OK ? tui_create(manager) : nullptr;
    int64_t refreshed_ns = clock_monotonic_ns();
    bool running = status == ERR_OK;
    while (running && (status = render(&session, tui, &err)) == ERR_OK) {
        int64_t waited_ms = (clock_monotonic_ns() - refreshed_ns) / 1000000;
        TerminalReady ready = terminal_wait(session.terminal, waited_ms >= REFRESH_MS ? 0 : (int)(REFRESH_MS - waited_ms));
        if (ready.resized) {
            TerminalSize size = terminal_size(session.terminal);
            screen_resize(session.screen, size.columns, size.rows);
        }
        if (ready.input) {
            StringList page_command = { 0 };
            running = read_events(&session, tui, &page_command);
            if (page_command.count > 0) {
                status = run_page(&session, session.frame, page_command, &err);
                running = status == ERR_OK;
            }
        }
        if (clock_monotonic_ns() - refreshed_ns >= REFRESH_MS * 1000000) {
            tui_refresh(tui);
            refreshed_ns = clock_monotonic_ns();
        }
    }
    if (session.terminal != nullptr) {
        session_close(&session);
    }
    if (tui != nullptr) {
        tui_destroy(tui);
    }
    screen_destroy(session.screen);
    arena_destroy(session.frame);
    if (status != ERR_OK) {
        fprintf(stderr, "ictl: %s\n", err.msg);
        return 1;
    }
    return 0;
}
