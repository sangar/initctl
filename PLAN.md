# ictl plan

`ictl` is one command-line tool and terminal UI for the service managers on
Linux (systemd) and macOS (launchd). It shows what runs, its state and logs,
and starts, stops, enables and disables services the same way on both.

Written in C23 under the modern-c profile, Level 2, on
[libmc](https://github.com/sangar/libmc).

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

The tools run as subprocesses through libmc's `process_run`: no D-Bus, no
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

- Filterable list (name, state, enabled, pid) on the left, details on the
  right, log tail at the bottom; the details hide below 90 columns.
- Keys: `/` filter, `tab` user/system, `s` start, `x` stop, `r` restart,
  `e` enable, `d` disable, `l` logs, `c` definition, `q` quit.
- Refreshes every 2 s. Actions run on the UI thread: launchctl and systemctl
  answer in milliseconds, and each command times out after 30 s.
- libmc `terminal.h` raw mode and `term/screen.h`. No ncurses.

## Layout

```
src/main.c            one translation unit: includes every other file
src/unit.c            Unit, filter, sort
src/manager.c         picks the backend, runs commands
src/launchd.c, src/systemd.c   backends
src/cli.c             commands, text and JSON output
src/tui.c             TUI
tests/fixtures/       captured launchctl and systemctl output
build.c               build, test, check, cross, ci, install, uninstall
deps.lock             libmc pinned by commit
```

The backend is picked at run time, launchd when `launchctl` is on PATH, so
both compile everywhere and nothing needs `#ifdef`.

## libmc

None needed. libmc already has the screen buffer, input decoding and
panels in `term/`, `plutil -convert json` turns a property list into JSON for
`json.h`, and reading launchctl and systemctl output is ictl's own domain.

## Testing

No stubs. Parsers run against real captured output in `tests/fixtures/`.
Backend tests install a real service, `dev.ictl.test`, drive it through every
action, assert its state, and remove it. macOS runs them locally; Linux runs
them in a VM with a systemd user session (an OrbStack Ubuntu 24.04 machine).
The TUI is tested by feeding it key events and reading the cells it draws.

See [ROADMAP.md](ROADMAP.md) for the order of work.
