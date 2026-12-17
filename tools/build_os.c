// Host-only bootstrap helpers: the build's report on stderr, processes and
// files. The build driver runs before libmc exists.
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if !defined(__clang__) || __clang_major__ < 18
#error Bootstrap with Clang 18 or newer.
#endif

enum { PATH_LEN = 4096, COMMAND_LIMIT = 64, LABEL_LEN = 160, LABEL_COLUMNS = 32, LOG_TAIL_BYTES = 64 * 1024 };
static const int64_t POLL_NS = 5 * 1000000LL;
static const int64_t REDRAW_NS = 100 * 1000000LL;      // Redraw at most ten times a second.
static const int64_t PLAIN_SAY_NS = 30 * 1000000000LL; // A silent CI job is killed; say a long step still runs.

typedef struct {
    const char *args[COMMAND_LIMIT];
    size_t len;
} BuildCommand;

typedef enum { STEP_DONE, STEP_FAILED, STEP_SKIPPED } StepEnd;

typedef struct {
    bool active;
    bool drawn; // Its live row is on screen.
    char label[LABEL_LEN];
    char log[PATH_LEN]; // Where its commands write their output.
    const char *counted; // A line prefix counted in the log as progress, such as "ok - ".
    size_t count;
    size_t total; // Of what is counted, or 0 when it is not known.
    long counted_to; // The log bytes already counted, and the match so far.
    size_t matched;
    int64_t start_ns;
    int64_t said_ns;
    int64_t drawn_ns;
    unsigned frame;
} BuildStep;

// The build's state, created in main and passed down: how to report, and the
// step running now. Each step is one row on stderr; its commands' output goes
// to out/logs/ and is shown when one fails.
typedef struct {
    bool live;    // Redraw the running step in place: stderr is a terminal.
    bool color;
    bool unicode;
    bool verbose; // Print each command and let its output through.
    int width;
    const char *command; // The nob command, for hints.
    int64_t start_ns;
    sigset_t interrupts; // SIGINT and SIGTERM, blocked so a running step notices them.
    size_t done;
    BuildStep step;
} Build;

static int64_t build_now(void)
{
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
}

static bool env_set(const char *name)
{
    const char *value = getenv(name);
    return value && *value;
}

static bool locale_utf8(void)
{
    const char *const names[] = { "LC_ALL", "LC_CTYPE", "LANG" };
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        const char *value = getenv(names[i]);
        if (value && *value) {
            return strstr(value, "UTF-8") || strstr(value, "utf-8") || strstr(value, "UTF8") || strstr(value, "utf8");
        }
    }
    return false;
}

static int terminal_width(void)
{
    struct winsize size = {0};
    if (ioctl(STDERR_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0) {
        return size.ws_col;
    }
    const char *columns = getenv("COLUMNS");
    int value = columns ? atoi(columns) : 0;
    return value > 0 ? value : 80;
}

static Build build_start(const char *command, bool verbose, bool no_color)
{
    const char *term = getenv("TERM");
    bool plain = !isatty(STDERR_FILENO) || !term || !strcmp(term, "dumb") || env_set("CI");
    Build build = {
        .live = !plain && !verbose,
        .color = !no_color && !env_set("NO_COLOR") && (env_set("FORCE_COLOR") || !plain),
        .unicode = locale_utf8(),
        .verbose = verbose,
        .width = terminal_width(),
        .command = command,
        .start_ns = build_now(),
    };
    sigemptyset(&build.interrupts);
    sigaddset(&build.interrupts, SIGINT);
    sigaddset(&build.interrupts, SIGTERM);
    sigprocmask(SIG_BLOCK, &build.interrupts, nullptr);
    return build;
}

static void report_paint(const Build *build, const char *style, const char *text)
{
    if (build->color) {
        fprintf(stderr, "\x1b[%sm%s\x1b[0m", style, text);
    } else {
        fputs(text, stderr);
    }
}

static void format_duration(int64_t ns, char out[24])
{
    int64_t tenths = ns / 100000000LL;
    if (tenths < 600) {
        snprintf(out, 24, "%" PRId64 ".%" PRId64 "s", tenths / 10, tenths % 10);
    } else {
        int64_t seconds = ns / 1000000000LL;
        snprintf(out, 24, "%" PRId64 "m%02" PRId64 "s", seconds / 60, seconds % 60);
    }
}

// The bytes of text that fit in columns, cut between UTF-8 sequences, and the
// columns they take.
static int text_fit(const char *text, int columns, int *used)
{
    int bytes = 0;
    *used = 0;
    for (; text[bytes]; bytes++) {
        if (((unsigned char)text[bytes] & 0xc0) != 0x80) {
            if (*used == columns) {
                break;
            }
            *used += 1;
        }
    }
    return bytes;
}

// One step row: its symbol, its text in a column, and its time right-aligned
// after it, cut to the terminal's width so it never wraps. In plain mode the
// time just follows the text.
static void report_row(const Build *build, const char *symbol, const char *style, int symbol_columns, const char *text,
                       int64_t ns)
{
    char time[24];
    format_duration(ns, time);
    if (!build->live) {
        report_paint(build, style, symbol);
        fprintf(stderr, " %s (%s)", text, time);
        return;
    }
    int used = 0;
    text_fit(text, INT_MAX, &used);
    int columns = used > LABEL_COLUMNS ? used : LABEL_COLUMNS;
    int room = build->width - symbol_columns - 10;
    if (room < columns) {
        columns = room > 0 ? room : 0;
    }
    int bytes = text_fit(text, columns, &used);
    report_paint(build, style, symbol);
    fprintf(stderr, " %.*s%*s ", bytes, text, columns - used, "");
    char right[24];
    snprintf(right, sizeof right, "%7s", time);
    report_paint(build, "2", right);
}

static void step_text(const Build *build, char text[LABEL_LEN + 24])
{
    if (build->step.total) {
        snprintf(text, LABEL_LEN + 24, "%s %zu/%zu", build->step.label, build->step.count, build->step.total);
    } else if (build->step.counted) {
        snprintf(text, LABEL_LEN + 24, "%s %zu", build->step.label, build->step.count);
    } else {
        snprintf(text, LABEL_LEN + 24, "%s", build->step.label);
    }
}

// Counts the lines of the log that start with the step's prefix, reading only
// what was added since the last count.
static void step_count(Build *build)
{
    BuildStep *step = &build->step;
    FILE *log = step->counted && !build->verbose ? fopen(step->log, "rb") : nullptr;
    if (!log) {
        return;
    }
    size_t prefix = strlen(step->counted);
    if (fseek(log, step->counted_to, SEEK_SET) == 0) {
        for (int c; (c = getc(log)) != EOF; step->counted_to++) {
            if (c == '\n') {
                step->matched = 0;
            } else if (step->matched < prefix) {
                step->matched = c == step->counted[step->matched] ? step->matched + 1 : prefix + 1;
                step->count += step->matched == prefix;
            }
        }
    }
    fclose(log);
}

static void report_live(Build *build)
{
    static const char *const spinner[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };
    char text[LABEL_LEN + 24];
    step_text(build, text);
    const char *symbol = build->unicode ? spinner[build->step.frame % (sizeof spinner / sizeof *spinner)] : "[ .. ]";
    fputs("\r\x1b[2K", stderr);
    report_row(build, symbol, "36", build->unicode ? 1 : 6, text, build_now() - build->step.start_ns);
    fflush(stderr);
    build->step.drawn = true;
}

// Keeps a running step's row moving in a terminal, and in plain mode says it is
// still running every 30 seconds.
static void report_tick(Build *build)
{
    if (!build->step.active) {
        return;
    }
    int64_t now = build_now();
    if (now - build->step.drawn_ns < REDRAW_NS) {
        return;
    }
    build->step.drawn_ns = now;
    step_count(build);
    if (build->live) {
        build->step.frame++;
        report_live(build);
    } else if (!build->verbose && now - build->step.said_ns >= PLAIN_SAY_NS) {
        char text[LABEL_LEN + 24], time[24];
        step_text(build, text);
        format_duration(now - build->step.start_ns, time);
        fprintf(stderr, "  %s (%s)\n", text, time);
        build->step.said_ns = now;
    }
}

static void step_end(Build *build, StepEnd end)
{
    static const char *const unicode[] = { "✓", "✗", "-" };
    static const char *const ascii[] = { "[ ok ]", "[fail]", "[skip]" };
    static const char *const styles[] = { "32", "31", "2" };
    if (!build->step.active) {
        return;
    }
    step_count(build);
    char text[LABEL_LEN + 24];
    step_text(build, text);
    if (build->step.drawn) {
        fputs("\r\x1b[2K", stderr);
    }
    report_row(build, build->unicode ? unicode[end] : ascii[end], styles[end], build->unicode ? 1 : 6, text,
               build_now() - build->step.start_ns);
    fputc('\n', stderr);
    fflush(stderr);
    build->done += end == STEP_DONE;
    build->step.active = false;
}

// The build's last line: how it ended, the steps done, and the time it took.
static void report_summary(const Build *build, const char *outcome, const char *style)
{
    char time[24];
    format_duration(build_now() - build->start_ns, time);
    fprintf(stderr, "nob %s ", build->command);
    report_paint(build, style, outcome);
    fprintf(stderr, " after %zu step%s in %s\n", build->done, build->done == 1 ? "" : "s", time);
}

// Ends the build after a Ctrl-C or SIGTERM: the running step is skipped.
[[noreturn]] static void report_cancel(Build *build)
{
    step_end(build, STEP_SKIPPED);
    report_summary(build, "cancelled", "33");
    exit(130);
}

[[noreturn]] [[gnu::format(printf, 2, 3)]] static void build_fail(Build *build, const char *format, ...)
{
    step_end(build, STEP_FAILED);
    report_paint(build, "31", "error:");
    fputc(' ', stderr);
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    report_summary(build, "failed", "31");
    exit(1);
}

static void report_done(const Build *build)
{
    report_summary(build, "done", "32");
}

// True once, for each Ctrl-C or SIGTERM that arrived since the last call.
static bool build_take_interrupt(Build *build)
{
    sigset_t pending;
    if (sigpending(&pending) != 0 || (sigismember(&pending, SIGINT) != 1 && sigismember(&pending, SIGTERM) != 1)) {
        return false;
    }
    int number = 0;
    sigwait(&build->interrupts, &number);
    return true;
}

[[gnu::format(printf, 3, 4)]] static void path_format(Build *build, char path[PATH_LEN], const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int size = vsnprintf(path, PATH_LEN, format, args);
    va_end(args);
    if (size < 0 || size >= PATH_LEN) {
        build_fail(build, "path or argument too long");
    }
}

// Starts a step: its row shows until step_end, and its commands write to
// out/logs/<label>.log.
[[gnu::format(printf, 2, 3)]] static void step_begin(Build *build, const char *format, ...)
{
    assert(!build->step.active);
    if (build_take_interrupt(build)) {
        report_cancel(build);
    }
    build->step = (BuildStep){ .start_ns = build_now() };
    build->step.said_ns = build->step.start_ns;
    va_list args;
    va_start(args, format);
    vsnprintf(build->step.label, sizeof build->step.label, format, args);
    va_end(args);
    char slug[LABEL_LEN] = {0};
    size_t len = 0;
    for (const char *c = build->step.label; *c && len + 1 < sizeof slug; c++) {
        char lower = *c >= 'A' && *c <= 'Z' ? (char)(*c - 'A' + 'a') : *c;
        bool keep = (lower >= 'a' && lower <= 'z') || (lower >= '0' && lower <= '9');
        if (keep || (len && slug[len - 1] != '-')) {
            slug[len++] = keep ? lower : '-';
        }
    }
    while (len && slug[len - 1] == '-') {
        slug[--len] = '\0';
    }
    if ((mkdir("out", 0755) != 0 && errno != EEXIST) || (mkdir("out/logs", 0755) != 0 && errno != EEXIST)) {
        build_fail(build, "cannot create out/logs: %s", strerror(errno));
    }
    path_format(build, build->step.log, "out/logs/%s.log", slug);
    int fd = open(build->step.log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        build_fail(build, "cannot write %s: %s", build->step.log, strerror(errno));
    }
    close(fd);
    build->step.active = true;
    if (build->verbose) {
        fprintf(stderr, "%s\n", build->step.label);
    } else if (build->live) {
        report_live(build);
    }
}

// Counts the lines of the running step's output that start with prefix, and
// shows the count as its progress.
static void step_progress(Build *build, const char *prefix)
{
    build->step.counted = prefix;
}

// Shows that count of total parts of the running step are done.
static void step_show_count(Build *build, size_t count, size_t total)
{
    build->step.count = count;
    build->step.total = total;
    if (build->live) {
        report_live(build);
    }
}

// Copies the rest of from to to, stopping at the end or an error.
static void build_copy(FILE *from, FILE *to)
{
    char chunk[4096];
    size_t n = 0;
    do {
        n = fread(chunk, 1, sizeof chunk, from);
        fwrite(chunk, 1, n, to);
    } while (n == sizeof chunk);
}

// Prints the end of a log, from the start of a line, so a failure shows its
// diagnostics whole.
static void report_log_tail(const char *path)
{
    FILE *log = fopen(path, "rb");
    if (!log) {
        return;
    }
    bool cut = fseek(log, -LOG_TAIL_BYTES, SEEK_END) == 0;
    if (!cut) {
        rewind(log);
    }
    int c = 0;
    while (cut && (c = getc(log)) != EOF && c != '\n') {
    }
    if (c != EOF) {
        build_copy(log, stderr);
    }
    fclose(log);
}

// Ends the build on a failed command: the step's output, the command, and what
// to run next.
[[noreturn]] static void build_run_failed(Build *build, BuildCommand command, int status, const char *log)
{
    char label[LABEL_LEN];
    snprintf(label, sizeof label, "%s", build->step.active ? build->step.label : command.args[0]);
    step_end(build, STEP_FAILED);
    if (log) {
        report_log_tail(log);
    }
    report_paint(build, "2", "command:");
    for (size_t i = 0; i < command.len; i++) {
        fprintf(stderr, " %s", command.args[i]);
    }
    fputc('\n', stderr);
    report_paint(build, "31", "error:");
    if (WIFEXITED(status)) {
        fprintf(stderr, " %s failed with exit status %d.", label, WEXITSTATUS(status));
    } else {
        fprintf(stderr, " %s stopped by signal %d.", label, WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    }
    if (log) {
        fprintf(stderr, " Full log: %s.", log);
    }
    fprintf(stderr, " Run ./nob %s --verbose to see every command.\n", build->command);
    report_summary(build, "failed", "31");
    exit(1);
}

// Starts command in cwd with its output appended to output, or on stderr.
static pid_t build_spawn(Build *build, BuildCommand command, const char *cwd, const char *output)
{
    assert(command.len > 0 && command.len < COMMAND_LIMIT && command.args[0]);
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        build_fail(build, "cannot start %s: %s", command.args[0], strerror(errno));
    }
    if (pid == 0) {
        sigprocmask(SIG_UNBLOCK, &build->interrupts, nullptr);
        char *argv[COMMAND_LIMIT] = {0};
        for (size_t i = 0; i < command.len; i++) {
            argv[i] = (char *)command.args[i];
        }
        int fd = output ? open(output, O_WRONLY | O_CREAT | O_APPEND, 0644) : STDERR_FILENO;
        if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) {
            perror(output);
            _Exit(127);
        }
        if (fd > STDERR_FILENO) {
            close(fd);
        }
        if (cwd && chdir(cwd) != 0) {
            perror(cwd);
            _Exit(127);
        }
        execvp(argv[0], argv);
        perror(argv[0]);
        _Exit(127);
    }
    return pid;
}

// Waits for pid while the step's row moves. Ctrl-C or SIGTERM stops the
// command and cancels the build; a second one exits at once.
static int build_wait(Build *build, pid_t pid)
{
    bool cancelling = false;
    for (;;) {
        int status = 0;
        pid_t result = waitpid(pid, &status, WNOHANG);
        if (result == pid) {
            if (cancelling || build_take_interrupt(build) || (WIFSIGNALED(status) && WTERMSIG(status) == SIGINT)) {
                report_cancel(build);
            }
            return status;
        }
        if (result < 0 && errno != EINTR) {
            build_fail(build, "cannot wait for a command: %s", strerror(errno));
        }
        if (build_take_interrupt(build)) {
            if (cancelling) {
                kill(pid, SIGKILL);
                report_cancel(build);
            }
            cancelling = true;
            kill(pid, SIGTERM);
        }
        report_tick(build);
        nanosleep(&(struct timespec){ .tv_nsec = POLL_NS }, nullptr);
    }
}

// Runs command as part of the running step, whose log takes its output.
static void build_run(Build *build, BuildCommand command, const char *cwd)
{
    if (build->verbose) {
        fputc('+', stderr);
        for (size_t i = 0; i < command.len; i++) {
            fprintf(stderr, " %s", command.args[i]);
        }
        if (cwd) {
            fprintf(stderr, " (in %s)", cwd);
        }
        fputc('\n', stderr);
    }
    const char *log = build->step.active && !build->verbose ? build->step.log : nullptr;
    int status = build_wait(build, build_spawn(build, command, cwd, log));
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        build_run_failed(build, command, status, log);
    }
}

// Runs command for its output, which it writes to path.
static void build_capture(Build *build, BuildCommand command, const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        build_fail(build, "cannot write %s: %s", path, strerror(errno));
    }
    close(fd);
    int status = build_wait(build, build_spawn(build, command, nullptr, path));
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        build_run_failed(build, command, status, path);
    }
}

static void command_add(BuildCommand *command, const char *arg)
{
    assert(command->len + 1 < COMMAND_LIMIT);
    command->args[command->len++] = arg;
}

static void command_args(BuildCommand *command, const char *const *args)
{
    for (size_t i = 0; args[i]; i++) {
        command_add(command, args[i]);
    }
}

static void build_mkdir(Build *build, const char *path)
{
    build_run(build, (BuildCommand){ { "mkdir", "-p", "--", path }, 4 }, nullptr);
}

static void build_remove(Build *build, const char *path)
{
    build_run(build, (BuildCommand){ { "rm", "-rf", "--", path }, 4 }, nullptr);
}

static bool build_exists(const char *path)
{
    return access(path, F_OK) == 0;
}

static size_t build_read(const char *path, char *data, size_t cap)
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        return 0;
    }
    size_t len = fread(data, 1, cap, file);
    bool valid = !ferror(file) && feof(file);
    fclose(file);
    if (!valid) {
        return 0;
    }
    data[len] = '\0';
    return len;
}

static void build_write(Build *build, const char *path, const char *data)
{
    FILE *file = fopen(path, "wb");
    if (!file || fputs(data, file) == EOF || fclose(file) != 0) {
        build_fail(build, "cannot write %s", path);
    }
}
