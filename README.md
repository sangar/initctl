# ictl

![ictl showing launchd system services filtered to com.apple., with the details of com.apple.adid](docs/screenshot.png)

One command-line tool and terminal UI for the service managers on macOS (launchd) and Linux (systemd). It lists every service with its state, shows its details and log, and starts, stops, restarts, enables or disables it the same way on both.

## Usage

```
ictl                         # terminal UI
ictl list [--failed] [--json]
ictl show NAME [--json]
ictl start|stop|restart|enable|disable NAME
ictl logs NAME [-f]
ictl cat NAME                # unit file or property list
```

`--system` works on system services instead of the user's: launchd's `system` domain instead of `gui/<uid>`, systemd's system manager instead of `--user`. Changing them needs `sudo`.

The terminal UI opens when both input and output are a terminal; otherwise `ictl` prints the list. It shows the services, the selected one's details and its log, in the terminal's own colours, and refreshes every two seconds. It needs 60×15.

| Key | Action |
|---|---|
| `↑` `↓`, `j` `k` | move, or scroll the log |
| `g` `G`, `PgUp` `PgDn`, `ctrl-u` `ctrl-d` | first and last, a page, half a page |
| `tab` `shift-tab` | next, previous pane |
| `/` | filter the services, or search the log; `n` `N` go to the next older and newer match |
| `s` `e` | start, enable |
| `x` `r` `d` | stop, restart, disable, after asking; Enter answers no |
| `l` `c` | open the log, the definition in a pager |
| `u` | switch between user and system services |
| `esc` | clear the search, or go back to the services |
| `?` | every key for the pane |
| `q`, `ctrl-c` | quit; `ctrl-c` first cancels a running action |

### What the actions do

| Action | systemd | launchd |
|---|---|---|
| start | `systemctl start` | `launchctl bootstrap` when not loaded, then `kickstart` |
| stop | `systemctl stop` | `launchctl bootout`; `kill SIGTERM` for a job without a property list |
| restart | `systemctl restart` | `launchctl kickstart -k` |
| enable | `systemctl enable --now` | `launchctl enable`, `bootstrap`, `kickstart` |
| disable | `systemctl disable --now` | `launchctl disable`, then stop |

A launchd job counts as enabled when its property list is in a LaunchAgents or LaunchDaemons directory and `launchctl print-disabled` does not disable it. Logs come from `journalctl` on systemd, and on launchd from the files in the job's `StandardOutPath` and `StandardErrorPath`.

## Building

| | |
|---|---|
| Language | C23 |
| Compilers | clang 18 or later |
| Platforms | macOS aarch64, Linux x86_64, Linux aarch64 |
| Cross builds | zig 0.15.2, pinned in `mise.toml` |
| Profile | Modern C Level 2 |

Windows is excluded: it has neither launchd nor systemd, and libmc does not support it.

```sh
clang -std=c23 build.c -o nob   # once
./nob test
```

| Command | Result |
|---|---|
| `./nob` | debug binary with AddressSanitizer and UBSan: `out/debug/ictl` |
| `./nob release` | optimised binary: `out/release/ictl` |
| `./nob test` | builds and runs the tests under the sanitizers |
| `./nob check` | Clang static analysis, the `modern-c` checker, then the tests |
| `./nob cross` | release binaries for every platform: `out/<platform>/ictl` |
| `./nob ci` | check, test, release and cross; run it before every push |
| `./nob install` / `uninstall` | `$PREFIX/bin/ictl`, `PREFIX` defaulting to `~/.local`, `DESTDIR` honoured |
| `./nob clean` | removes `out/` |

Each step prints to stderr as it ends, and its full output goes to `out/logs/`. `--verbose` prints every command as it runs, and `--no-color` or `NO_COLOR` turns colour off. Exit codes: 0 success, 1 a failed step, 2 a usage error, 130 after Ctrl-C.

The first build fetches [libtui](https://github.com/sangar/libtui), pinned by content hash in `deps.lock`, and the [libmc](https://github.com/sangar/libmc) that libtui pins, and needs the network.

The tests install a real user service, `dev.ictl.test` on launchd or `ictl-test.service` on systemd, drive it through every action and remove it. launchd keeps an `enabled` override for `dev.ictl.test` afterwards, which nothing can remove. To run them on Linux from a Mac, copy the tree into a VM with a systemd user session, such as an OrbStack Ubuntu machine, and run `./nob test` there.

The parsers are tested against output captured from launchctl on macOS 26 and systemd 255 in `tests/fixtures/`.
