# ictl plan

`ictl` is one command-line tool and terminal UI for the service managers on
Linux (systemd) and macOS (launchd). It shows what runs, its state and logs,
and starts, stops, enables and disables services the same way on both.

Written in C23 under the modern-c profile, Level 2, on
[libmc](https://github.com/sangar/libmc) and
[libtui](https://github.com/sangar/libtui).

## Shared model

```c
typedef enum { DOMAIN_USER, DOMAIN_SYSTEM } Domain;
typedef enum { STATE_RUNNING, STATE_STOPPED, STATE_FAILED, STATE_NOT_LOADED } UnitState;

typedef struct Unit {
    String name;         // systemd unit / launchd label
    String description;
    Domain domain;
    UnitState state;
    int pid;             // 0 if none
    int last_exit;
    bool enabled;        // starts at boot or login
    String path;         // unit file / plist
    String schedule;     // timer / StartCalendarInterval, empty if none
} Unit;
```

Operations: `list`, `show`, `start`, `stop`, `restart`, `enable`, `disable`,
`logs`, `definition`.

## Backends

| Operation | systemd | launchd |
|---|---|---|
| list | names from `list-units` and `list-unit-files` (`--plain --no-legend`), then one `systemctl show` for all | `launchctl print <domain>` + `print-disabled` + scan `~/Library/LaunchAgents`, `/Library/Launch{Agents,Daemons}`, `/System/Library/Launch{Agents,Daemons}` |
| show | `systemctl show NAME` (key=value) | `launchctl print gui/$UID/LABEL` or `system/LABEL` + plist via `plutil -convert xml1 -o -` |
| start / stop | `start` / `stop` | `bootstrap` if not loaded + `kickstart` / `bootout`, or `kill SIGTERM` without a plist |
| restart | `restart` | `kickstart -k` |
| enable / disable | `enable --now` / `disable --now` | `enable` + `bootstrap` + `kickstart` / `disable` + stop |
| logs | `journalctl -u NAME [-f]` | tail `StandardOutPath` / `StandardErrorPath` |

The tools run as subprocesses through libmc's `process_run_stream`: no D-Bus, no
libsystemd. The user domain is the default; `--system` switches. Actions that
need root fail with a hint to rerun under `sudo`.

## CLI

```
ictl                         # TUI
ictl list [--system] [--failed] [--json]
ictl show NAME [--json]
ictl start|stop|restart|enable|disable NAME
ictl logs NAME [-f]
ictl cat NAME                # print the definition
```

## TUI

- Three panes: services (name, state, enabled, pid), details, log tail. From
  120 columns the list is on the left; below that it is on top. Smallest size
  60×15.
- Keys are listed in the [README](README.md#usage).
- Refreshes every 2 s. Listing, details and actions run in background jobs
  (`src/job.c`) that hand their result back through a queue, so keys always
  work. Each command can be cancelled and times out after 30 s.
- libtui's element tree and session, in the terminal's own 16 colours. No
  ncurses.

## Layout

```
src/main.c            one translation unit: includes every other file
src/unit.c            Unit, filter, sort
src/manager.c         picks the backend, runs commands
src/launchd.c, src/systemd.c   backends
src/cli.c             commands, text and JSON output
src/job.c             list, details and actions on a thread, for the TUI
src/tui.c             TUI
tests/fixtures/       captured launchctl and systemctl output
build.c               build, test, check, cross, ci, install, uninstall
deps.lock             libtui pinned by commit; it pins libmc
```

The backend is picked at run time, launchd when `launchctl` is on PATH, so
both compile everywhere and nothing needs `#ifdef`.

## libmc and libtui

No changes needed. libtui has the lists, log view, text editing and terminal
session, `plutil -convert json` turns a property list into JSON for
`json.h`, and reading launchctl and systemctl output is ictl's own domain.

## Testing

No stubs. Parsers run against real captured output in `tests/fixtures/`.
Backend tests install a real service, `dev.ictl.test`, drive it through every
action, assert its state, and remove it. macOS runs them locally; Linux runs
them in a VM with a systemd user session (an OrbStack Ubuntu 24.04 machine).
The TUI is tested by feeding it key events and reading the cells it draws.

See [ROADMAP.md](ROADMAP.md) for the order of work.
