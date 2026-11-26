# ictl roadmap

Someone on Linux or macOS runs `ictl` and sees every service in their session
or on the system: running, stopped or failed, enabled or not, with its pid,
last exit code and recent logs. They start, stop, restart, enable or disable
one with a key, without remembering whether this machine wants `systemctl` or
`launchctl`, or which launchctl subcommand. The same actions work as plain
commands with `--json` for scripts.

It is not a service editor or a replacement for systemd or launchd, and it
does not support SysV init, OpenRC, runit or Windows services. This file
covers the `initctl` repository; design is in [PLAN.md](PLAN.md).

Checked on 2026-11-26

## Focus

The proof of concept is built: one model lists and controls both launchd and
systemd services, from the command line and the terminal UI, and its tests
pass against both managers. Next is using it day to day to find what is
missing:

1. **Put it in a repository and use it.** See [Next](#next).
2. **Timers and calendar jobs** with their next run. See [Feature ideas](#feature-ideas).

## Principles

- **One model, two backends.** Anything shown or done goes through `Unit` and
  the shared operations; backend-specific detail goes in the detail pane, not
  in new verbs.
- **Call the system tools, link nothing.** `systemctl`, `journalctl`,
  `launchctl` and `plutil` are stable enough and present everywhere.
- **User domain first.** System services are read and, under `sudo`, changed;
  `ictl` never elevates itself.
- **Real services in tests.** No stubbed backends.

## Where we are

Built on 26 November 2026, not yet committed or installed. `./nob ci` passes on
macOS 26 (launchd); `./nob test` passes in an OrbStack Ubuntu 24.04 machine
(systemd 255).

| Repository | State | Tests |
|---|---|---|
| initctl | POC built, uncommitted | 9 cases against real launchd and systemd |

What changed on the way:

- No libmc pull requests were needed: libmc's `term/` has the screen buffer,
  and `plutil -convert json` replaces a property list parser.
- The backends are picked at run time, so they live in `src/`, not
  `src/platform/`.
- Actions run on the UI thread instead of a worker: both managers answer in
  milliseconds.
- launchd logs come only from `StandardOutPath` and `StandardErrorPath`;
  `log show` takes seconds, so it is left out.

## Done

Done. Skeleton, launchd backend, systemd backend and TUI, all on 26 November
2026.

## Next

Now.

- [ ] **A repository with history.** `git init`, first commit, push where the
      user wants it.
- [ ] **Install it and use it for a week.** `./nob install`; note what is
      slow, confusing or missing.
- [ ] **Confirm before stopping or disabling a system service in the TUI.**
      One key under `sudo` can stop sshd today.

## Feature ideas

**Worth doing soon**

- Show timers and `StartCalendarInterval` jobs with their next run.
- Open the definition in `$EDITOR`, then reload (`daemon-reload` or
  `bootout` + `bootstrap`).

**Later**

- Create a user service from a command line (libmc `service_enable` already
  writes one).
- `log show` for launchd jobs without a log file, run off the UI thread.
- Remote machines over ssh.

**Not now**

- Editing definitions inside the TUI. Revisit when `$EDITOR` proves clumsy.

**Not doing**

- SysV init, OpenRC, runit, Windows services: outside the two managers this
  tool unifies.

## Open questions

- **Should the TUI ask before stopping or disabling?** Leaning yes for system
  services only. Decided after a week of use.
- **Does `enabled` mean enough for launchd jobs?** It means "has a property
  list and is not disabled", which says nothing about `RunAtLoad`. Decided
  after a week of use.
