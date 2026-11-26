#pragma once

#include "manager.h"
#include "mc/term/input.h"
#include "mc/term/screen.h"

// Tui is the state of the terminal UI: the services, the one under the
// cursor with its details and log, the filter and the last message.
typedef struct Tui Tui;

// tui_create loads the services of manager; it owns its memory until tui_destroy.
Tui *tui_create(Manager manager);
void tui_destroy(Tui *tui);
// tui_refresh reloads the services, keeping the cursor on the same one.
void tui_refresh(Tui *tui);
// tui_load_details loads the details and log of the unit under the cursor
// when the cursor moved to another one since the last call.
void tui_load_details(Tui *tui);
// tui_handle applies one key; false once the user asked to quit. A key that
// needs the whole terminal, such as l for the log in a pager, sets
// *page_command to that command instead of running it.
bool tui_handle(Tui *tui, Event event, StringList *page_command);
// tui_draw paints the whole picture onto screen.
void tui_draw(Tui *tui, Screen *screen);

// tui_main runs the terminal UI until the user quits and returns the exit status.
int tui_main(Manager manager);
