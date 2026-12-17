#pragma once

#include "manager.h"

// tui_main shows manager's services full screen until the user quits, and
// returns the exit status: 0 after q, 130 after a Ctrl-C or a signal, 1 when
// the terminal failed or an action still running at the end did.
int tui_main(Manager manager);
