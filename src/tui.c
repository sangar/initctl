#include "tui.h"

#include <assert.h>
#include <stdio.h>

#include "job.h"
#include "mc/platform/platform.h"
#include "mc/term/ansi.h"
#include "mc/term/logbuf.h"
#include "mc/term/spinner.h"
#include "mc/text/unicode.h"
#include "mc/text/utf8.h"
#include "tui/canvas.h"
#include "tui/element.h"
#include "tui/hints.h"
#include "tui/input.h"
#include "tui/list.h"
#include "tui/log.h"
#include "tui/session.h"
#include "tui/text.h"

enum {
    MIN_WIDTH = 60,
    MIN_HEIGHT = 15,
    SIDE_BY_SIDE_WIDTH = 120,
    LIST_WIDTH_MAX = 76,
    LIST_MARGIN = 2,
    NAME_COLUMN = 4, // after the selection's marker and the enabled mark
    STATE_COLUMNS = 11,
    PID_COLUMNS = 8,
    SEARCH_BYTES = 256,
    NAME_BYTES = 512,
    LOG_BYTES = 1 << 24,
    REFRESH_MS = 2000,
    NOTICE_MS = 3000,
    STALE_MS = 150, // how long another service's details stay while the selected one's load
    POLL_MS = 20,   // how often running jobs are looked at
    HINTS_MAX = 12, // in the status bar
    GLYPH_CURSOR = 0x2588,
};

// These are exactly the terminal's own colours at COLOR_DEPTH_16, the depth
// the view is drawn at, so the user's theme picks their shades.
static const Rgb BLACK = { 0, 0, 0 };
static const Rgb RED = { 205, 0, 0 };
static const Rgb GREEN = { 0, 205, 0 };
static const Rgb CYAN = { 0, 205, 205 };
static const Rgb WHITE = { 229, 229, 229 };

// ---- state ----

typedef struct View View;

// SearchBox is the line at the bottom that filters the services or searches the log.
typedef struct SearchBox {
    View *view;
    Element element;
    TuiText text;
    const char *prompt;
    char bytes[SEARCH_BYTES];
} SearchBox;

// Label is text a border borrows, kept here until it is replaced.
typedef struct Label {
    char text[NAME_BYTES];
} Label;

// Reason is why a pane is empty, with a spinner while it is loading.
typedef struct Reason {
    String text;
    bool loading;
} Reason;

typedef struct EmptyPane {
    const View *view;
    Reason (*reason)(const View *view);
} EmptyPane;

typedef enum Ending { END_NONE, END_QUIT, END_INTERRUPTED } Ending;

typedef enum Pane { PANE_SERVICES, PANE_DETAILS, PANE_LOG, PANES } Pane;

// View is the full-screen view: the services, the selected one's details and
// log, and a line of hints, notices or a search at the bottom. services and
// details are the jobs that loaded what shows, or nullptr until one has; rows
// are the services the filter keeps.
struct View {
    Arena *scratch;
    Tui *ui;
    Manager manager;
    Queue *finished;
    Job *running[JOB_KINDS];
    Ending ending;
    bool light; // the terminal's background is

    Job *services;
    size_t *rows;
    size_t row_count;
    bool list_failed;
    int64_t list_due_ms;

    Job *details;
    bool details_wanted;
    int64_t selected_at_ms;
    LogBuffer *log;
    TuiLogPosition position;

    Arena *page_arena;
    StringList page; // the command to lend the terminal to, if any

    Element panes[PANES];
    EmptyPane empty_panes[PANES];
    SearchBox filter;
    SearchBox log_search;
    Element hints;
    TuiHint hint_rows[HINTS_MAX];
    Pane hinted;
    Element status;
    Element help;
    Pane helped;
    Element confirm;
    Action confirm_action;
    char confirm_name[NAME_BYTES];

    Label titles[PANES];
    Label infos[PANES];
    char notice[NAME_BYTES];
    bool notice_is_error;
    int64_t notice_until_ms;
};

// ---- text ----

// one_line is text as a row can show it: each control character, which could
// move the cursor or recolour the screen, as a space.
static String one_line(Arena *arena, String text)
{
    StringBuilder line = str_builder_create(arena, text.len + 1);
    uint32_t codepoint = 0;
    for (size_t at = 0; at < text.len;) {
        utf8_decode(text, &at, &codepoint);
        bool control = codepoint < 0x20 || (codepoint >= 0x7f && codepoint < 0xa0);
        char bytes[UTF8_MAX_BYTES];
        str_builder_append(&line, (String){ bytes, utf8_encode(control ? ' ' : codepoint, bytes) });
    }
    return str_builder_finish(&line);
}

// fit is text on one line of at most columns, ending in … when it is cut.
static String fit(Arena *arena, String text, int columns)
{
    String line = one_line(arena, text);
    if (columns < 1) {
        return (String){ 0 };
    }
    if (unicode_width(line) <= (size_t)columns) {
        return line;
    }
    return str_concat(arena, ansi_truncate(line, (size_t)columns - 1), S("…"));
}

// set_label puts text on a border with set, element_set_title or
// element_set_info, which would otherwise compare the new text with the old
// one they borrowed from the same place.
static void set_label(Label *label, Element element, void (*set)(Element element, String text, TuiColor color),
                      String text)
{
    if (str_equal(S(label->text), text)) {
        return;
    }
    set(element, (String){ 0 }, (TuiColor){ 0 });
    snprintf(label->text, sizeof label->text, "%.*s", (int)text.len, text.data);
    set(element, S(label->text), (TuiColor){ 0 });
}

[[gnu::format(printf, 3, 4)]] static void show_notice(View *view, bool is_error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(view->notice, sizeof view->notice, format, args);
    va_end(args);
    view->notice_is_error = is_error;
    view->notice_until_ms = is_error ? INT64_MAX : tui_now_ms(view->ui) + NOTICE_MS;
    element_invalidate(view->status, WORK_PAINT);
}

static void clear_notice(View *view)
{
    view->notice[0] = '\0';
    view->notice_until_ms = INT64_MAX;
}

static const char *action_doing(Action action)
{
    switch (action) {
    case ACTION_START: return "Starting";
    case ACTION_STOP: return "Stopping";
    case ACTION_RESTART: return "Restarting";
    case ACTION_ENABLE: return "Enabling";
    case ACTION_DISABLE: return "Disabling";
    }
    return "";
}

static const char *action_done(Action action)
{
    switch (action) {
    case ACTION_START: return "Started";
    case ACTION_STOP: return "Stopped";
    case ACTION_RESTART: return "Restarted";
    case ACTION_ENABLE: return "Enabled";
    case ACTION_DISABLE: return "Disabled";
    }
    return "";
}

static const char *action_question(Action action)
{
    switch (action) {
    case ACTION_STOP: return "Stop";
    case ACTION_RESTART: return "Restart";
    case ACTION_DISABLE: return "Disable";
    case ACTION_START:
    case ACTION_ENABLE: break;
    }
    return nullptr;
}

// ---- panes ----

static void focus(Element element)
{
    Error focused = element_focus(element, nullptr);
    assert(focused == ERR_OK);
}

static void present(Element element)
{
    Error presented = tui_present(element, nullptr);
    assert(presented == ERR_OK);
}

// focused_pane is PANES while a search box or a dialog has the focus.
static Pane focused_pane(const View *view)
{
    Element focused = tui_focused(view->ui);
    for (Pane pane = 0; pane < PANES; pane++) {
        if (element_equal(focused, view->panes[pane])) {
            return pane;
        }
    }
    return PANES;
}

static const Unit *selected_unit(const View *view)
{
    if (view->row_count == 0) {
        return nullptr;
    }
    return &view->services->units.items[view->rows[tui_list_selected(view->panes[PANE_SERVICES])]];
}

// ---- details ----

static bool details_are_selected(const View *view)
{
    const Unit *unit = selected_unit(view);
    return unit != nullptr && view->details != nullptr && str_equal(view->details->unit.name, unit->name);
}

// show_details replaces the details and log with what job loaded, or with
// nothing for nullptr. A log scrolled up stays as it is while its service is
// loaded again.
static void show_details(View *view, Job *job)
{
    bool same = job != nullptr && view->details != nullptr && str_equal(job->unit.name, view->details->unit.name);
    if (view->details != nullptr) {
        job_destroy(view->details);
    }
    view->details = job;
    if (!same || !view->position.held) {
        view->position = (TuiLogPosition){ 0 };
        logbuf_clear(view->log);
        if (job != nullptr && job->log.len > 0) {
            logbuf_write(view->log, str_trim_suffix(job->log, S("\n")));
            logbuf_write(view->log, S("\n"));
        }
        element_invalidate(view->panes[PANE_LOG], WORK_PAINT);
    }
    if (!same) {
        tui_list_select(view->panes[PANE_DETAILS], 0);
    }
    tui_list_set_count(view->panes[PANE_DETAILS], job != nullptr ? job->fields.count : 0);
    element_invalidate(view->panes[PANE_DETAILS], WORK_PAINT);
}

static void cancel_job(View *view, JobKind kind)
{
    if (view->running[kind] != nullptr) {
        cancel_request(&view->running[kind]->cancel);
    }
}

// want_details loads the selected service's details, instead of another's.
static void want_details(View *view)
{
    const Unit *unit = selected_unit(view);
    const Job *running = view->running[JOB_DETAILS];
    bool loading = unit != nullptr && running != nullptr && str_equal(running->unit.name, unit->name);
    if (loading || details_are_selected(view)) {
        return;
    }
    cancel_job(view, JOB_DETAILS);
    view->details_wanted = true;
    view->selected_at_ms = tui_now_ms(view->ui);
}

// ---- services ----

static void service_moved(Element list, size_t row, void *state)
{
    want_details(state);
}

// keep_rows makes rows the services that match the filter, and selects the
// one called name when it is among them.
static void keep_rows(View *view, String name)
{
    String wanted = tui_text_string(&view->filter.text);
    size_t selected = SIZE_MAX;
    view->row_count = 0;
    for (size_t i = 0; i < view->services->units.count; i++) {
        const Unit *unit = &view->services->units.items[i];
        if (unit_matches(view->scratch, unit, wanted)) {
            selected = str_equal(unit->name, name) ? view->row_count : selected;
            view->rows[view->row_count++] = i;
        }
    }
    Element list = view->panes[PANE_SERVICES];
    tui_list_set_count(list, view->row_count);
    if (selected != SIZE_MAX) {
        tui_list_select(list, selected);
    }
    element_invalidate(list, WORK_PAINT);
    want_details(view);
}

static void filter_services(View *view)
{
    if (view->services != nullptr) {
        const Unit *unit = selected_unit(view);
        keep_rows(view, unit != nullptr ? unit->name : S(""));
    }
}

static void show_services(View *view, Job *job)
{
    const Unit *unit = selected_unit(view);
    String name = unit != nullptr ? str_copy(job->arena, unit->name) : S("");
    if (view->services != nullptr) {
        job_destroy(view->services);
    }
    view->services = job;
    view->rows = arena_push(job->arena, (job->units.count + 1) * sizeof *view->rows);
    keep_rows(view, name);
    view->details_wanted = true;
}

// reload_services lists the services now, not from a list under way, which may
// hold what was true before an action.
static void reload_services(View *view)
{
    cancel_job(view, JOB_LIST);
    view->list_due_ms = tui_now_ms(view->ui);
}

static void switch_domain(View *view)
{
    view->manager.domain = view->manager.domain == DOMAIN_USER ? DOMAIN_SYSTEM : DOMAIN_USER;
    view->row_count = 0;
    view->list_failed = false;
    tui_list_set_count(view->panes[PANE_SERVICES], 0);
    if (view->services != nullptr) {
        job_destroy(view->services);
        view->services = nullptr;
    }
    cancel_job(view, JOB_DETAILS);
    show_details(view, nullptr);
    reload_services(view);
}

// ---- jobs ----

static bool start_job(View *view, Job request)
{
    request.manager = view->manager;
    request.finished = view->finished;
    Err err = { 0 };
    if (job_start(&request, &view->running[request.kind], &err) != ERR_OK) {
        show_notice(view, true, "%s", err.msg);
        return false;
    }
    return true;
}

static void start_action(View *view, Action action, String name)
{
    const Job *running = view->running[JOB_ACTION];
    if (running != nullptr) {
        show_notice(view, true, "%s %.*s is not done yet; try again after it", action_doing(running->action),
                    (int)running->unit.name.len, running->unit.name.data);
        return;
    }
    start_job(view, (Job){ .kind = JOB_ACTION, .action = action, .unit = { .name = name } });
}

static void finish_list(View *view, Job *job)
{
    bool wanted = job->manager.domain == view->manager.domain && job->result != ERR_CANCELLED;
    view->list_due_ms = wanted ? tui_now_ms(view->ui) + REFRESH_MS : tui_now_ms(view->ui);
    if (wanted && job->result == ERR_OK) {
        view->list_failed = false;
        show_services(view, job);
        return;
    }
    if (wanted) {
        view->list_failed = true;
        show_notice(view, true, "%s", job->err.msg);
    }
    job_destroy(job);
}

static void finish_details(View *view, Job *job)
{
    const Unit *unit = selected_unit(view);
    bool wanted = unit != nullptr && str_equal(unit->name, job->unit.name) &&
                  job->manager.domain == view->manager.domain && job->result != ERR_CANCELLED;
    if (wanted) {
        show_details(view, job);
    } else {
        view->details_wanted = true;
        job_destroy(job);
    }
}

static void finish_action(View *view, Job *job)
{
    String name = job->unit.name;
    bool needs_root = job->manager.domain == DOMAIN_SYSTEM && job->manager.uid != 0;
    if (job->result == ERR_OK) {
        show_notice(view, false, "%s %.*s", action_done(job->action), (int)name.len, name.data);
    } else if (job->result == ERR_CANCELLED) {
        show_notice(view, false, "Cancelled %s %.*s", action_name(job->action), (int)name.len, name.data);
    } else {
        show_notice(view, true, "%s%s", job->err.msg, needs_root ? " (system services need sudo ictl)" : "");
    }
    job_destroy(job);
    reload_services(view);
}

static void take_finished(View *view)
{
    void *item;
    while (queue_pop_timeout(view->finished, 0, &item)) {
        Job *job = item;
        view->running[job->kind] = nullptr;
        switch (job->kind) {
        case JOB_LIST: finish_list(view, job); break;
        case JOB_DETAILS: finish_details(view, job); break;
        case JOB_ACTION: finish_action(view, job); break;
        case JOB_KINDS: break;
        }
    }
}

static void start_due(View *view)
{
    int64_t now_ms = tui_now_ms(view->ui);
    if (view->running[JOB_LIST] == nullptr && now_ms >= view->list_due_ms) {
        start_job(view, (Job){ .kind = JOB_LIST });
        view->list_due_ms = now_ms + REFRESH_MS;
    }
    const Unit *unit = selected_unit(view);
    if (view->details_wanted && view->running[JOB_DETAILS] == nullptr && unit != nullptr) {
        view->details_wanted = false;
        start_job(view, (Job){ .kind = JOB_DETAILS, .unit = *unit });
    }
}

// view_advance takes what jobs have finished, starts those due and drops what
// showed for long enough.
static void view_advance(View *view)
{
    take_finished(view);
    start_due(view);
    int64_t now_ms = tui_now_ms(view->ui);
    if (view->details != nullptr && !details_are_selected(view) && now_ms >= view->selected_at_ms + STALE_MS) {
        show_details(view, nullptr);
    }
    if (now_ms >= view->notice_until_ms) {
        clear_notice(view);
    }
}

// next_advance_ms is when view_advance has something to do without a key.
static int64_t next_advance_ms(const View *view)
{
    bool busy = false;
    for (size_t kind = 0; kind < JOB_KINDS; kind++) {
        busy = busy || view->running[kind] != nullptr;
    }
    int64_t next = busy ? tui_now_ms(view->ui) + POLL_MS : view->list_due_ms;
    return view->notice_until_ms < next ? view->notice_until_ms : next;
}

// ---- keys ----

static bool is_char(const Event *event, uint32_t codepoint)
{
    return event->key == KEY_CHAR && !event->ctrl && !event->alt && event->codepoint == codepoint;
}

static bool is_ctrl(const Event *event, uint32_t codepoint)
{
    return event->key == KEY_CHAR && event->ctrl && event->codepoint == codepoint;
}

static void request_action(View *view, Action action)
{
    const Unit *unit = selected_unit(view);
    if (unit == nullptr) {
        return;
    }
    if (action_question(action) == nullptr) {
        start_action(view, action, unit->name);
        return;
    }
    view->confirm_action = action;
    snprintf(view->confirm_name, sizeof view->confirm_name, "%.*s", (int)unit->name.len, unit->name.data);
    element_invalidate(view->confirm, WORK_LAYOUT);
    present(view->confirm);
}

static void open_page(View *view, TerminalView page)
{
    const Unit *unit = selected_unit(view);
    if (unit == nullptr) {
        return;
    }
    if (!details_are_selected(view)) {
        show_notice(view, true, "%.*s is still loading; try again", (int)unit->name.len, unit->name.data);
        return;
    }
    arena_reset(view->page_arena);
    view->page = (StringList){ 0 };
    Err err = { 0 };
    if (manager_view_command(view->page_arena, &view->manager, unit, &view->details->fields, page, &view->page,
                             &err) != ERR_OK) {
        view->page = (StringList){ 0 };
        show_notice(view, true, "%s", err.msg);
    }
}

static void open_search(SearchBox *box)
{
    element_set_hidden(box->element, false);
    focus(box->element);
}

static void search_log(View *view)
{
    tui_log_search(view->panes[PANE_LOG], tui_text_string(&view->log_search.text), false);
}

static void find_in_log(View *view, bool older)
{
    if (view->log_search.text.len > 0 && !tui_log_find(view->panes[PANE_LOG], view->scratch, older)) {
        show_notice(view, false, older ? "No older match" : "No newer match");
    }
}

static void search_changed(SearchBox *box)
{
    View *view = box->view;
    if (box == &view->filter) {
        filter_services(view);
    } else {
        search_log(view);
    }
}

static void clear_search(SearchBox *box)
{
    tui_text_clear(&box->text);
    search_changed(box);
}

static bool edit_text(TuiText *text, const Event *event)
{
    if (event->key == KEY_PASTE) {
        return tui_text_paste(text, input_paste_text(event->raw), false);
    }
    if (is_ctrl(event, 'u')) {
        tui_text_delete(text, 0, text->cursor);
        return true;
    }
    return tui_text_key(text, event) != TUI_TEXT_IGNORED;
}

// search_event edits the search. Enter and Tab keep what it found, Escape clears it.
static bool search_event(Element self, const Event *event, void *state)
{
    SearchBox *box = state;
    View *view = box->view;
    bool filters = box == &view->filter;
    bool keeps = event->key == KEY_ENTER || event->key == KEY_TAB || event->key == KEY_BACKTAB;
    if (event->key == KEY_ESCAPE) {
        clear_search(box);
    }
    if (event->key == KEY_ESCAPE || keeps) {
        focus(view->panes[filters ? PANE_SERVICES : PANE_LOG]);
        element_set_hidden(self, true);
        if (!filters) {
            find_in_log(view, true);
        }
        return true;
    }
    if (filters && (event->key == KEY_UP || event->key == KEY_DOWN)) {
        return tui_list_move(view->panes[PANE_SERVICES], event->key == KEY_UP ? TUI_LIST_UP : TUI_LIST_DOWN);
    }
    bool taken = edit_text(&box->text, event);
    element_invalidate(self, WORK_PAINT);
    if (taken) {
        search_changed(box);
    }
    return taken;
}

static void half_page(View *view, Pane pane, bool up)
{
    int half = element_bounds(view->panes[pane]).height / 2;
    if (pane == PANE_LOG) {
        tui_log_scroll(view->panes[pane], up ? -half : half);
        return;
    }
    for (int i = 0; i < half; i++) {
        tui_list_move(view->panes[pane], up ? TUI_LIST_UP : TUI_LIST_DOWN);
    }
}

static void escape(View *view, Pane pane)
{
    if (pane == PANE_SERVICES) {
        clear_search(&view->filter);
    } else if (pane == PANE_LOG && view->log_search.text.len > 0) {
        clear_search(&view->log_search);
    } else {
        focus(view->panes[PANE_SERVICES]);
    }
}

static void open_help(View *view, Pane pane)
{
    view->helped = pane;
    element_invalidate(view->help, WORK_LAYOUT);
    present(view->help);
}

// workspace_event takes the keys the focused pane left.
static bool workspace_event(Element self, const Event *event, void *state)
{
    View *view = state;
    Pane pane = focused_pane(view);
    if (pane == PANES) {
        return false;
    }
    if (event->key == KEY_ESCAPE) {
        escape(view, pane);
        return true;
    }
    if (is_ctrl(event, 'u') || is_ctrl(event, 'd')) {
        half_page(view, pane, is_ctrl(event, 'u'));
        return true;
    }
    if (event->key != KEY_CHAR || event->ctrl || event->alt) {
        return false;
    }
    switch (event->codepoint) {
    case 's': request_action(view, ACTION_START); return true;
    case 'x': request_action(view, ACTION_STOP); return true;
    case 'r': request_action(view, ACTION_RESTART); return true;
    case 'e': request_action(view, ACTION_ENABLE); return true;
    case 'd': request_action(view, ACTION_DISABLE); return true;
    case 'l': open_page(view, VIEW_PAGE_LOGS); return true;
    case 'c': open_page(view, VIEW_PAGE_DEFINITION); return true;
    case 'u': switch_domain(view); return true;
    case '/': open_search(pane == PANE_LOG ? &view->log_search : &view->filter); return true;
    case 'n':
    case 'N': find_in_log(view, event->codepoint == 'n'); return true;
    case '?': open_help(view, pane); return true;
    case 'q': view->ending = END_QUIT; return true;
    default: return false;
    }
}

static void service_opened(Element list, size_t row, void *state)
{
    const View *view = state;
    focus(view->panes[PANE_DETAILS]);
}

static bool help_event(Element self, const Event *event, void *state)
{
    bool closes = event->key == KEY_ESCAPE || event->key == KEY_ENTER || is_char(event, 'q') || is_char(event, '?');
    if (closes) {
        tui_dismiss(self.owner);
    }
    return closes;
}

static bool confirm_event(Element self, const Event *event, void *state)
{
    View *view = state;
    bool yes = is_char(event, 'y') || is_char(event, 'Y');
    bool no = event->key == KEY_ESCAPE || event->key == KEY_ENTER || is_char(event, 'n') || is_char(event, 'N') ||
              is_char(event, 'q');
    if (yes || no) {
        tui_dismiss(self.owner);
    }
    if (yes) {
        start_action(view, view->confirm_action, S(view->confirm_name));
    }
    return yes || no;
}

// view_handle applies one event and returns whether it was taken. An error
// stays until a key is pressed.
static bool view_handle(View *view, const Event *event)
{
    if (view->notice_is_error && event->key != KEY_UNKNOWN) {
        clear_notice(view);
    }
    if (is_ctrl(event, 'c')) {
        if (view->running[JOB_ACTION] != nullptr) {
            cancel_job(view, JOB_ACTION);
        } else {
            view->ending = END_INTERRUPTED;
        }
        return true;
    }
    return tui_dispatch(view->ui, view->scratch, event);
}

// ---- drawing ----

static Rgb state_color(UnitState state, uint8_t *attrs)
{
    switch (state) {
    case STATE_RUNNING: return GREEN;
    case STATE_FAILED: return RED;
    case STATE_NOT_LOADED: *attrs = ATTR_DEFAULT_FG | ATTR_DIM; return BLACK;
    case STATE_STOPPED: break;
    }
    *attrs = ATTR_DEFAULT_FG;
    return BLACK;
}

// RowStyle is how a list row's text looks: in reverse video where the
// selection has focus, else in the terminal's own colours.
typedef struct RowStyle {
    Rgb ink;
    uint8_t attrs;
    bool barred;
} RowStyle;

static RowStyle start_row(Canvas *canvas, const View *view, Pane pane, bool selected)
{
    uint8_t bold = selected ? ATTR_BOLD : 0;
    RowStyle style = { BLACK, (uint8_t)(ATTR_DEFAULT_FG | bold), false };
    if (selected && focused_pane(view) == pane) {
        Rect row = { 0, 0, canvas_size(canvas).width, 1 };
        screen_paint(canvas_screen(canvas), row, view->light ? BLACK : WHITE);
        style = (RowStyle){ view->light ? WHITE : BLACK, bold, true };
    }
    if (selected) {
        canvas_text(canvas, 0, 0, S(">"), style.ink, style.attrs);
    }
    return style;
}

static void paint_service(Canvas *canvas, size_t row, bool selected, const void *state)
{
    const View *view = state;
    const Unit *unit = &view->services->units.items[view->rows[row]];
    RowStyle style = start_row(canvas, view, PANE_SERVICES, selected);
    uint8_t state_attrs = 0;
    Rgb state_ink = state_color(unit->state, &state_attrs);
    if (style.barred) {
        state_ink = style.ink;
        state_attrs = style.attrs;
    }
    int width = canvas_size(canvas).width;
    int state_column = width - PID_COLUMNS - STATE_COLUMNS;
    ArenaMark mark = arena_mark(view->scratch);
    canvas_text(canvas, 2, 0, unit->enabled ? S("●") : S("○"), state_ink, state_attrs);
    canvas_text(canvas, NAME_COLUMN, 0, fit(view->scratch, unit->name, state_column - NAME_COLUMN - 1), style.ink,
                style.attrs);
    canvas_text(canvas, state_column, 0, S(unit_state_name(unit->state)), state_ink, state_attrs);
    if (unit->pid > 0) {
        canvas_text(canvas, width - PID_COLUMNS, 0, str_format(view->scratch, "%*d", PID_COLUMNS - 1, unit->pid),
                    style.ink, style.attrs);
    }
    arena_release(mark);
}

static int key_columns(const FieldList *fields, int most)
{
    int columns = 0;
    for (size_t i = 0; i < fields->count; i++) {
        int width = (int)unicode_width(fields->items[i].key);
        columns = width > columns ? width : columns;
    }
    return columns < most ? columns : most;
}

static void paint_field(Canvas *canvas, size_t row, bool selected, const void *state)
{
    const View *view = state;
    const Field *field = &view->details->fields.items[row];
    RowStyle style = start_row(canvas, view, PANE_DETAILS, selected);
    int width = canvas_size(canvas).width;
    int keys = key_columns(&view->details->fields, width * 2 / 5);
    uint8_t dim = style.barred ? 0 : ATTR_DIM;
    ArenaMark mark = arena_mark(view->scratch);
    canvas_text(canvas, 2, 0, fit(view->scratch, field->key, keys), style.ink, style.attrs | dim);
    canvas_text(canvas, keys + 4, 0, fit(view->scratch, field->value, width - keys - 4), style.ink, style.attrs);
    arena_release(mark);
}

static Reason no_services(const View *view)
{
    const char *domain = domain_name(view->manager.domain);
    if (view->row_count > 0) {
        return (Reason){ 0 };
    }
    if (view->services == nullptr && view->list_failed) {
        return (Reason){ str_format(view->scratch, "Could not list the %s services. Trying again.", domain), false };
    }
    if (view->services == nullptr) {
        return (Reason){ str_format(view->scratch, "Loading %s services…", domain), true };
    }
    if (view->services->units.count == 0) {
        return (Reason){ str_format(view->scratch, "No %s services.", domain), false };
    }
    String filter = tui_text_string(&view->filter.text);
    return (Reason){ str_format(view->scratch, "No services match “%.*s”. Esc clears the filter.", (int)filter.len,
                                filter.data),
                     false };
}

static Reason loading_details(const View *view)
{
    const Unit *unit = selected_unit(view);
    if (unit == nullptr) {
        return (Reason){ 0 };
    }
    return (Reason){ str_format(view->scratch, "Loading %.*s…", (int)unit->name.len, unit->name.data), true };
}

static Reason no_details(const View *view)
{
    if (view->details == nullptr) {
        return loading_details(view);
    }
    return (Reason){ view->details->result == ERR_OK ? (String){ 0 } : S(view->details->err.msg), false };
}

static Reason no_log(const View *view)
{
    if (view->details == nullptr) {
        return loading_details(view);
    }
    if (view->details->result != ERR_OK || logbuf_end(view->log) > logbuf_first(view->log)) {
        return (Reason){ 0 };
    }
    return (Reason){ view->details->log_result == ERR_OK ? S("The log is empty.") : S(view->details->log_err.msg),
                     false };
}

// paint_spinner draws the frame of now and asks for the next one.
static int paint_spinner(Canvas *canvas, const View *view, int x)
{
    int64_t now_ms = tui_now_ms(view->ui);
    canvas_animate_at(canvas, now_ms + SPINNER_DOTS.interval_ms);
    return x + canvas_text(canvas, x, 0, spinner_frame(SPINNER_DOTS, now_ms), CYAN, 0) + 1;
}

// paint_words wraps text between its words, from column x on.
static void paint_words(Canvas *canvas, Arena *scratch, int x, String text)
{
    int width = canvas_size(canvas).width - x - 1;
    StringList words = str_split(scratch, text, ' ');
    int column = 0;
    int row = 0;
    for (size_t i = 0; i < words.count; i++) {
        int columns = (int)unicode_width(words.items[i]);
        if (column > 0 && column + columns > width) {
            column = 0;
            row++;
        }
        canvas_text(canvas, x + column, row, fit(scratch, words.items[i], width), BLACK, ATTR_DEFAULT_FG);
        column += columns + 1;
    }
}

static void paint_empty_pane(Canvas *canvas, const void *state)
{
    const EmptyPane *pane = state;
    ArenaMark mark = arena_mark(pane->view->scratch);
    Reason reason = pane->reason(pane->view);
    if (reason.text.len > 0) {
        int x = reason.loading ? paint_spinner(canvas, pane->view, 1) : 1;
        paint_words(canvas, pane->view->scratch, x, one_line(pane->view->scratch, reason.text));
    }
    arena_release(mark);
}

// paint_search draws the row of the search that holds the cursor, which is a
// block after the text or an underline on a character, so that it shows
// without colour.
static void paint_search(Canvas *canvas, const void *state)
{
    const SearchBox *box = state;
    Arena *scratch = box->view->scratch;
    ArenaMark mark = arena_mark(scratch);
    int x = canvas_text(canvas, 0, 0, S(box->prompt), BLACK, ATTR_DEFAULT_FG | ATTR_BOLD);
    String text = tui_text_string(&box->text);
    TuiTextLayout layout = tui_text_layout(scratch, text, box->text.cursor, canvas_size(canvas).width - x - 1);
    TuiTextRow row = layout.rows[layout.cursor_row];
    canvas_text(canvas, x, 0, str_slice(text, row.start, row.end), BLACK, ATTR_DEFAULT_FG);
    Cell *cursor = screen_cell(canvas_screen(canvas), x + layout.cursor_column, 0);
    if (cursor != nullptr && cursor->glyph == ' ') {
        canvas_glyph(canvas, x + layout.cursor_column, 0, GLYPH_CURSOR, BLACK, ATTR_DEFAULT_FG);
    } else if (cursor != nullptr) {
        cursor->attrs |= ATTR_UNDERLINE;
    }
    arena_release(mark);
}

// paint_status draws the error, the action running or the notice.
static void paint_status(Canvas *canvas, const void *state)
{
    const View *view = state;
    const Job *action = view->running[JOB_ACTION];
    bool error = view->notice_is_error && view->notice[0] != '\0';
    ArenaMark mark = arena_mark(view->scratch);
    String text = S(view->notice);
    int x = 0;
    if (error) {
        x = canvas_text(canvas, 0, 0, S("error: "), RED, ATTR_BOLD);
    } else if (action != nullptr) {
        x = paint_spinner(canvas, view, 0);
        text = str_format(view->scratch, "%s %.*s…  ctrl-c cancels", action_doing(action->action),
                          (int)action->unit.name.len, action->unit.name.data);
    }
    canvas_text(canvas, x, 0, fit(view->scratch, text, canvas_size(canvas).width - x), BLACK, ATTR_DEFAULT_FG);
    arena_release(mark);
}

typedef struct KeyHelp {
    const char *keys;
    const char *action;
} KeyHelp;

enum { PANE_KEYS = 6, HELP_KEYS_WIDTH = 16, HELP_WIDTH = 56 };

static const KeyHelp PANE_HELP[PANES][PANE_KEYS] = {
    [PANE_SERVICES] = {
        { "↑ ↓  j k", "Move" },
        { "g G  Home End", "First, last" },
        { "PgUp PgDn", "Page; Ctrl-U Ctrl-D half a page" },
        { "Enter", "Go to the details" },
        { "/", "Filter by name; Esc clears it" },
        { "● ○", "Enabled, disabled" },
    },
    [PANE_DETAILS] = {
        { "↑ ↓  j k", "Move" },
        { "g G  Home End", "First, last" },
        { "PgUp PgDn", "Page; Ctrl-U Ctrl-D half a page" },
        { "/", "Filter the services by name" },
        { "Esc", "Back to the services" },
    },
    [PANE_LOG] = {
        { "↑ ↓  j k", "Scroll" },
        { "g G  Home End", "Oldest, newest; newest follows the log" },
        { "PgUp PgDn", "Page; Ctrl-U Ctrl-D half a page" },
        { "/", "Search" },
        { "n N", "Next older, newer match" },
        { "Esc", "Clear the search, or back to the services" },
    },
};

static const KeyHelp COMMON_HELP[] = {
    { "s e", "Start, enable" },
    { "x r d", "Stop, restart, disable, after asking" },
    { "l c", "Open the log, the definition in a pager" },
    { "u", "Switch between user and system services" },
    { "Tab Shift-Tab", "Next, previous pane" },
    { "Ctrl-Z", "Suspend" },
    { "q  Ctrl-C", "Quit; Ctrl-C first cancels an action" },
};

static int help_rows(Pane pane)
{
    int rows = 0;
    while (rows < PANE_KEYS && PANE_HELP[pane][rows].keys != nullptr) {
        rows++;
    }
    return rows;
}

static TuiSize measure_help(const void *state)
{
    const View *view = state;
    return (TuiSize){ HELP_WIDTH, help_rows(view->helped) + (int)countof(COMMON_HELP) };
}

static void paint_help(Canvas *canvas, const void *state)
{
    const View *view = state;
    int own = help_rows(view->helped);
    for (int y = 0; y < own + (int)countof(COMMON_HELP); y++) {
        KeyHelp help = y < own ? PANE_HELP[view->helped][y] : COMMON_HELP[y - own];
        canvas_text(canvas, 1, y, S(help.keys), BLACK, ATTR_DEFAULT_FG | ATTR_BOLD);
        canvas_text(canvas, HELP_KEYS_WIDTH, y, S(help.action), BLACK, ATTR_DEFAULT_FG);
    }
}

// confirm_text is the question, its name cut so that the answer always shows.
static String confirm_text(const View *view)
{
    const char *verb = action_question(view->confirm_action);
    String name = fit(view->scratch, S(view->confirm_name), MIN_WIDTH - 24);
    return str_format(view->scratch, "%s %.*s? [y/N]", verb, (int)name.len, name.data);
}

static TuiSize measure_confirm(const void *state)
{
    const View *view = state;
    ArenaMark mark = arena_mark(view->scratch);
    int width = (int)unicode_width(confirm_text(view)) + 2;
    arena_release(mark);
    return (TuiSize){ width, 1 };
}

static void paint_confirm(Canvas *canvas, const void *state)
{
    const View *view = state;
    ArenaMark mark = arena_mark(view->scratch);
    canvas_text(canvas, 1, 0, confirm_text(view), BLACK, ATTR_DEFAULT_FG);
    arena_release(mark);
}

static void place_panes(View *view, int width, int height)
{
    int body = height - 1;
    if (width >= SIDE_BY_SIDE_WIDTH) {
        int left = width / 2 < LIST_WIDTH_MAX ? width / 2 : LIST_WIDTH_MAX;
        int details = body / 2;
        element_set_frame(view->panes[PANE_SERVICES], (Rect){ 0, 0, left, body });
        element_set_frame(view->panes[PANE_DETAILS], (Rect){ left, 0, width - left, details });
        element_set_frame(view->panes[PANE_LOG], (Rect){ left, details, width - left, body - details });
    } else {
        int top = (body + 1) / 2;
        int left = width / 2;
        element_set_frame(view->panes[PANE_SERVICES], (Rect){ 0, 0, width, top });
        element_set_frame(view->panes[PANE_DETAILS], (Rect){ 0, top, left, body - top });
        element_set_frame(view->panes[PANE_LOG], (Rect){ left, top, width - left, body - top });
    }
    Element footer[] = { view->hints, view->status, view->filter.element, view->log_search.element };
    for (size_t i = 0; i < countof(footer); i++) {
        element_set_frame(footer[i], (Rect){ 1, body, width - 2, 1 });
    }
}

// position_info is "position/total", after what is searched for.
static String position_info(Arena *arena, const SearchBox *box, size_t position, size_t total)
{
    String where = total > 0 ? str_format(arena, "%zu/%zu", position, total) : S("");
    if (box == nullptr || box->text.len == 0) {
        return where;
    }
    String text = fit(arena, tui_text_string(&box->text), 16);
    return str_format(arena, "“%.*s” %.*s", (int)text.len, text.data, (int)where.len, where.data);
}

static void label_panes(View *view)
{
    ArenaMark mark = arena_mark(view->scratch);
    Arena *scratch = view->scratch;
    size_t lines = (size_t)(logbuf_end(view->log) - logbuf_first(view->log));
    size_t line = view->position.held ? (size_t)(view->position.anchor - logbuf_first(view->log)) + 1 : lines;
    size_t fields = view->details != nullptr ? view->details->fields.count : 0;
    String details = view->details != nullptr ? view->details->unit.name : S("Details");
    String titles[PANES] = {
        [PANE_SERVICES] = str_format(scratch, "%s %s services", manager_name(&view->manager),
                                     domain_name(view->manager.domain)),
        [PANE_DETAILS] = fit(scratch, details, element_frame(view->panes[PANE_DETAILS]).width - 16),
        [PANE_LOG] = S("Log"),
    };
    String infos[PANES] = {
        [PANE_SERVICES] = position_info(scratch, &view->filter, tui_list_selected(view->panes[PANE_SERVICES]) + 1,
                                        view->row_count),
        [PANE_DETAILS] = position_info(scratch, nullptr, tui_list_selected(view->panes[PANE_DETAILS]) + 1, fields),
        [PANE_LOG] = position_info(scratch, &view->log_search, line, lines),
    };
    for (Pane pane = 0; pane < PANES; pane++) {
        set_label(&view->titles[pane], view->panes[pane], element_set_title, titles[pane]);
        set_label(&view->infos[pane], view->panes[pane], element_set_info, infos[pane]);
    }
    arena_release(mark);
}

// The most important come first, since those that do not fit are left out from the end.
static const char *const PANE_HINTS[PANES][HINTS_MAX][2] = {
    [PANE_SERVICES] = {
        { "s", "start" }, { "x", "stop" }, { "r", "restart" }, { "e", "enable" }, { "d", "disable" }, { "?", "help" },
        { "/", "filter" }, { "q", "quit" }, { "tab", "pane" }, { "l", "log" }, { "c", "definition" },
        { "u", "user/system" },
    },
    [PANE_DETAILS] = {
        { "↑↓", "move" }, { "esc", "services" }, { "/", "filter" }, { "tab", "pane" }, { "q", "quit" }, { "?", "help" },
    },
    [PANE_LOG] = {
        { "↑↓", "scroll" }, { "/", "search" }, { "l", "pager" }, { "tab", "pane" }, { "q", "quit" }, { "?", "help" },
    },
};

static void show_hints(View *view, Pane pane)
{
    view->hinted = pane;
    size_t count = 0;
    for (; count < HINTS_MAX && PANE_HINTS[pane][count][0] != nullptr; count++) {
        view->hint_rows[count] = (TuiHint){ S(PANE_HINTS[pane][count][0]), S(PANE_HINTS[pane][count][1]) };
    }
    tui_hints_set(view->hints, view->hint_rows, count);
}

static void arrange_footer(View *view)
{
    Pane pane = focused_pane(view);
    if (pane != PANES && pane != view->hinted) {
        show_hints(view, pane);
    }
    bool searching = !element_hidden(view->filter.element) || !element_hidden(view->log_search.element);
    bool noticing = view->notice[0] != '\0' || view->running[JOB_ACTION] != nullptr;
    element_set_hidden(view->status, searching || !noticing);
    element_set_hidden(view->hints, searching || noticing);
}

static void draw_too_small(Screen *screen, int width, int height)
{
    char text[64];
    snprintf(text, sizeof text, "Terminal too small: need %d×%d, have %d×%d", MIN_WIDTH, MIN_HEIGHT, width, height);
    screen_paint_default(screen, (Rect){ 0, 0, width, height }, BLACK);
    screen_wrapped(screen, (Rect){ 0, 0, width, height }, 0, S(text), (TextStyle){ .attrs = ATTR_DEFAULT_FG });
}

// view_draw brings screen up to date. The log moves a place held too near
// its oldest line only as it paints, so the labels come again after.
static void view_draw(Screen *screen, void *context)
{
    View *view = context;
    int width = screen_width(screen);
    int height = screen_height(screen);
    if (width < MIN_WIDTH || height < MIN_HEIGHT) {
        draw_too_small(screen, width, height);
        element_invalidate(tui_root(view->ui), WORK_PAINT);
        return;
    }
    place_panes(view, width, height);
    arrange_footer(view);
    label_panes(view);
    tui_frame(view->ui, view->scratch, screen);
    label_panes(view);
    tui_frame(view->ui, view->scratch, screen);
}

// ---- the tree ----

static void add(Element parent, Element child)
{
    Error added = element_add(parent, child, nullptr);
    assert(added == ERR_OK);
}

static Element attach(Element parent, ElementSpec spec)
{
    Element element = element_create(parent.owner, spec);
    add(parent, element);
    return element;
}

static Element create_list(View *view, void (*paint_row)(Canvas *canvas, size_t row, bool selected, const void *state),
                           void (*changed)(Element list, size_t row, void *state),
                           void (*activate)(Element list, size_t row, void *state))
{
    return tui_list_create(view->ui, (ElementSpec){ .border = BORDER_NORMAL },
                           (TuiListSpec){ .paint_row = paint_row, .changed = changed, .activate = activate,
                                          .state = view, .margin = LIST_MARGIN, .plain = true });
}

static void add_pane(View *view, Element workspace, Pane pane, Element element, Reason (*reason)(const View *view))
{
    view->panes[pane] = element;
    view->empty_panes[pane] = (EmptyPane){ view, reason };
    add(workspace, element);
    attach(element, (ElementSpec){ .position = TUI_ABSOLUTE, .pass_through = true,
                                   .ops = { .paint = paint_empty_pane }, .state = &view->empty_panes[pane] });
}

static void add_search(View *view, Element workspace, SearchBox *box, const char *prompt)
{
    box->view = view;
    box->prompt = prompt;
    box->text = (TuiText){ .bytes = box->bytes, .capacity = sizeof box->bytes };
    box->element = attach(workspace, (ElementSpec){ .hidden = true, .focusable = true, .state = box,
                                                    .ops = { .paint = paint_search, .event = search_event } });
}

static Element add_dialog(View *view, const char *title, ElementOps ops)
{
    return attach(tui_root(view->ui),
                  (ElementSpec){ .position = TUI_ABSOLUTE, .align_x = ALIGN_CENTER, .align_y = ALIGN_CENTER,
                                 .width = tui_fit(), .height = tui_fit(), .border = BORDER_NORMAL, .title = S(title),
                                 .opaque = true, .focusable = true, .hidden = true, .ops = ops, .state = view });
}

// view_create makes the view of manager's services in arena, and loads
// nothing before view_advance. It is drawn in the terminal's own colours, or
// in none at COLOR_DEPTH_NONE.
static View *view_create(Arena *arena, Manager manager, ColorDepth depth)
{
    View *view = arena_push(arena, sizeof *view);
    *view = (View){
        .scratch = arena_create(0),
        .ui = tui_create(arena, depth == COLOR_DEPTH_NONE ? COLOR_DEPTH_NONE : COLOR_DEPTH_16),
        .manager = manager,
        .finished = queue_create(),
        .log = logbuf_create(JOB_LOG_LINES, LOG_BYTES),
        .page_arena = arena_create(0),
        .hinted = PANES,
        .notice_until_ms = INT64_MAX,
    };
    Element workspace = attach(tui_root(view->ui), (ElementSpec){ .ops = { .event = workspace_event }, .state = view });
    add_pane(view, workspace, PANE_SERVICES, create_list(view, paint_service, service_moved, service_opened),
             no_services);
    add_pane(view, workspace, PANE_DETAILS, create_list(view, paint_field, nullptr, nullptr), no_details);
    add_pane(view, workspace, PANE_LOG, tui_log_create(view->ui, (ElementSpec){ .border = BORDER_NORMAL }), no_log);
    tui_log_show(view->panes[PANE_LOG], view->log, &view->position);
    add_search(view, workspace, &view->filter, "Filter services: ");
    add_search(view, workspace, &view->log_search, "Search log: ");
    view->hints = tui_hints_create(view->ui, (ElementSpec){ 0 }, nullptr, 0);
    add(workspace, view->hints);
    view->status = attach(workspace, (ElementSpec){ .hidden = true, .ops = { .paint = paint_status }, .state = view });
    view->help = add_dialog(view, "Help", (ElementOps){ measure_help, paint_help, help_event });
    view->confirm = add_dialog(view, "Confirm", (ElementOps){ measure_confirm, paint_confirm, confirm_event });
    return view;
}

// view_finish cancels what is loading and waits for an action still running,
// since stopping that halfway could leave its service in between. It returns
// false, with why in err, when that action failed.
static bool view_finish(View *view, Err *err)
{
    JobKind reads[] = { JOB_LIST, JOB_DETAILS };
    for (size_t i = 0; i < countof(reads); i++) {
        cancel_job(view, reads[i]);
        if (view->running[reads[i]] != nullptr) {
            job_destroy(view->running[reads[i]]);
        }
    }
    Job *action = view->running[JOB_ACTION];
    if (action == nullptr) {
        return true;
    }
    fprintf(stderr, "ictl: %s %.*s before leaving\n", action_doing(action->action), (int)action->unit.name.len,
            action->unit.name.data);
    while (queue_pop(view->finished) != action) {
    }
    bool ok = action->result == ERR_OK;
    if (!ok) {
        *err = action->err;
    }
    job_destroy(action);
    return ok;
}

static void view_destroy(View *view)
{
    if (view->services != nullptr) {
        job_destroy(view->services);
    }
    if (view->details != nullptr) {
        job_destroy(view->details);
    }
    queue_destroy(view->finished);
    logbuf_destroy(view->log);
    arena_destroy(view->page_arena);
    arena_destroy(view->scratch);
}

// ---- the terminal ----

static bool take_event(TuiSession *session, const Event *event, void *context)
{
    View *view = context;
    bool taken = view_handle(view, event);
    if (view->ending != END_NONE) {
        tui_session_quit(session);
    }
    return taken;
}

// run_page runs the page command on the terminal lent to it, such as a pager.
static void run_page(void *context)
{
    View *view = context;
    String program = view->page.items[0];
    int exit_code = 0;
    Err err = { 0 };
    if (process_run_interactive(view->scratch, view->page, &exit_code, &err) != ERR_OK) {
        show_notice(view, true, "%s", err.msg);
    } else if (exit_code != 0) {
        show_notice(view, true, "%.*s ended with status %d", (int)program.len, program.data, exit_code);
    }
    view->page = (StringList){ 0 };
}

[[nodiscard]] static Error tick(TuiSession *session, void *context, Err *err)
{
    View *view = context;
    if (view->page.count > 0) {
        Error lent = tui_session_lend(session, run_page, view, err);
        if (lent != ERR_OK) {
            return lent;
        }
    }
    view_advance(view);
    tui_session_wake_at(session, next_advance_ms(view));
    return ERR_OK;
}

static void take_background(TuiSession *session, Rgb background, void *context)
{
    View *view = context;
    view->light = background.r * 299 + background.g * 587 + background.b * 114 > 127 * 1000;
    element_invalidate(tui_root(view->ui), WORK_PAINT);
}

int tui_main(Manager manager)
{
    Arena *arena = arena_create(0);
    TuiSession *session;
    Err err = { 0 };
    if (tui_session_open(arena, (TuiSessionModes){ .paste = true }, &session, &err) != ERR_OK) {
        fprintf(stderr, "ictl: %s\n", err.msg);
        arena_destroy(arena);
        return 1;
    }
    View *view = view_create(arena, manager, tui_session_depth(session));
    tui_session_wake_at(session, 0);
    TuiSessionLoop loop = { .event = take_event, .tick = tick, .draw = view_draw, .background = take_background,
                            .context = view };
    bool ok = tui_session_run(session, view->ui, loop, &err) == ERR_OK;
    tui_session_close(session);
    ok = view_finish(view, &err) && ok;
    int status = !ok ? 1 : view->ending == END_QUIT ? 0 : 130;
    if (!ok) {
        fprintf(stderr, "ictl: %s\n", err.msg);
    }
    view_destroy(view);
    arena_destroy(arena);
    return status;
}
