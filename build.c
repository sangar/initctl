// Bootstrap: clang -std=c23 build.c -o nob
//
// stderr gets the steps and a summary, stdout only what hash and --help print.
// Exit codes: 0 success, 1 a failed step, 2 a usage error, 130 after Ctrl-C.

// glibc hides lstat, mkdtemp and setenv under strict -std=c23.
#define _DEFAULT_SOURCE
#include "tools/build_os.c"
#include "tools/build_hash.c"

// libtui pins the libmc it is built for, and ictl links that one.
#define LIBTUI_DIR "deps/libtui"
#define LIBMC_DIR LIBTUI_DIR "/deps/libmc"

static const char *const warnings[] = {
    // Zig disables assertions by default in optimized builds; ictl keeps them.
    "-std=c23", "-UNDEBUG", "-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wshadow", "-Wvla",
    "-Wstrict-prototypes", "-Wimplicit-fallthrough", "-Wno-unused-parameter", nullptr,
};
static const char *const includes[] = { "-I" LIBTUI_DIR "/include", "-I" LIBMC_DIR "/include", nullptr };
static const char *const debug[] = {
    "-g", "-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer", nullptr,
};

typedef struct {
    const char *name;
    const char *triple;
} CrossTarget;

static const char required_zig_version[] = "0.15.2";

static const CrossTarget targets[] = {
    { "linux-x86_64", "x86_64-linux-gnu.2.39" },
    { "linux-aarch64", "aarch64-linux-gnu.2.39" },
    { "macos-aarch64", "aarch64-macos" },
};

typedef struct {
    char version[128];
    char url[1024];
    char hash[LOCK_HASH_SIZE];
} LockedSource;

static void fetch_source(Build *build, const char *parent, const char *name, const LockedSource *dep)
{
    char dest[PATH_LEN], hash[LOCK_HASH_SIZE];
    path_format(build, dest, "%s/%s", parent, name);
    if (hash_tree(build, dest, true, hash) && !strcmp(hash, dep->hash)) {
        return;
    }
    step_begin(build, "Fetch %s %s", name, dep->version);
    char stage[] = "out/fetch-XXXXXX";
    if (!mkdtemp(stage)) {
        build_fail(build, "cannot create staging directory in out/");
    }
    char archive[PATH_LEN], source[PATH_LEN];
    path_format(build, archive, "%s/source.tar.gz", stage);
    path_format(build, source, "%s/tree", stage);
    build_mkdir(build, source);
    build_run(build, (BuildCommand){ { "curl", "-q", "-fsSL", "--proto", "=https", "--output", archive, dep->url }, 8 }, nullptr);
    build_run(build, (BuildCommand){ { "tar", "-xzf", archive, "-C", source, "--strip-components=1" }, 6 }, nullptr);
    if (!hash_tree(build, source, false, hash) || strcmp(hash, dep->hash) != 0) {
        build_remove(build, stage);
        build_fail(build, "%s is %s, deps.lock expects %s", name, hash, dep->hash);
    }
    build_mkdir(build, parent);
    build_remove(build, dest);
    if (rename(source, dest) != 0) {
        build_fail(build, "cannot place verified sources at %s", dest);
    }
    build_remove(build, stage);
    step_end(build, STEP_DONE);
}

// load_lock reads the deps.lock at path, which must pin name and nothing else.
static LockedSource load_lock(Build *build, const char *path, const char *name)
{
    FILE *lock = fopen(path, "r");
    if (!lock) {
        build_fail(build, "cannot read %s; run nob from the repository root", path);
    }
    LockedSource found = {0};
    char line[2048];
    while (fgets(line, sizeof line, lock)) {
        const char *start = line + strspn(line, " \t\r\n");
        if (!*start || *start == '#') {
            continue;
        }
        char pinned[32], extra[2];
        LockedSource dep = {0};
        if (sscanf(start, "%31s %127s %1023s %71s %1s", pinned, dep.version, dep.url, dep.hash, extra) != 4 ||
            strncmp(dep.url, "https://", 8) || strncmp(dep.hash, "sha256:", 7) ||
            strspn(dep.hash + 7, "0123456789abcdef") != HASH_HEX) {
            build_fail(build, "invalid source pin in %s", path);
        }
        if (strcmp(pinned, name) != 0 || found.hash[0]) {
            build_fail(build, "unexpected or duplicate source pin in %s: %s", path, pinned);
        }
        found = dep;
    }
    fclose(lock);
    if (!found.hash[0]) {
        build_fail(build, "%s must pin %s", path, name);
    }
    return found;
}

static BuildCommand compiler(const Build *build, const char *cc, const CrossTarget *target)
{
    BuildCommand command = target ? (BuildCommand){ { "zig", "cc", "-target", target->triple }, 4 }
                                  : (BuildCommand){ { cc }, 1 };
    command_args(&command, warnings);
    if (build->color) {
        // The build captures the compiler's output, so it no longer sees a terminal.
        command_add(&command, "-fdiagnostics-color=always");
    }
    return command;
}

static void require_clang(Build *build, const char *cc, char *version, size_t cap)
{
    build_capture(build, (BuildCommand){ { cc, "--version" }, 2 }, "out/compiler-version");
    size_t len = build_read("out/compiler-version", version, cap - 1);
    const char *number = len ? strstr(version, "clang version ") : nullptr;
    if (!number || atoi(number + strlen("clang version ")) < 18) {
        build_fail(build, "CC must name a Clang executable, version 18 or newer");
    }
}

static void require_zig(Build *build, char *version, size_t cap)
{
    build_capture(build, (BuildCommand){ { "zig", "version" }, 2 }, "out/zig-version");
    size_t len = build_read("out/zig-version", version, cap - 1);
    if (len && version[len - 1] == '\n') {
        version[--len] = '\0';
    }
    if (!len || strcmp(version, required_zig_version) != 0) {
        build_fail(build, "Zig %s is required for cross builds; found %s. See mise.toml.", required_zig_version,
                   len ? version : "none");
    }
}

static void bootstrap_libmc(Build *build, const char *cc)
{
    step_begin(build, "Bootstrap libmc");
    // The generated driver is outside the source hash. Replace it before executing it.
    build_run(build, (BuildCommand){ { "rm", "-f", "--", LIBMC_DIR "/nob" }, 4 }, nullptr);
    build_run(build, (BuildCommand){ { cc, "tools/build.c", "-o", "nob" }, 4 }, LIBMC_DIR);
    step_end(build, STEP_DONE);
}

static void build_libmc(Build *build, const char *mode, const char *variant)
{
    step_begin(build, "Build libmc (%s)", variant);
    build_run(build, (BuildCommand){ { "./nob", mode }, 2 }, LIBMC_DIR);
    step_end(build, STEP_DONE);
}

enum { MAX_UNITS = 48, UNIT_NAME_LEN = 64 };

// The names of libtui's source files without their .c, sorted.
typedef struct {
    char names[MAX_UNITS][UNIT_NAME_LEN];
    size_t count;
} Units;

static int compare_units(const void *a, const void *b)
{
    return strcmp(a, b);
}

static Units libtui_units(Build *build)
{
    Units units = {0};
    DIR *dir = opendir(LIBTUI_DIR "/src");
    if (!dir) {
        build_fail(build, "cannot list " LIBTUI_DIR "/src");
    }
    for (struct dirent *entry; (entry = readdir(dir));) {
        size_t len = strlen(entry->d_name);
        if (len <= 2 || strcmp(entry->d_name + len - 2, ".c") != 0) {
            continue;
        }
        if (units.count == MAX_UNITS || len - 2 >= UNIT_NAME_LEN) {
            build_fail(build, "libtui has more sources than build.c allows for");
        }
        memcpy(units.names[units.count++], entry->d_name, len - 2);
    }
    closedir(dir);
    qsort(units.names, units.count, UNIT_NAME_LEN, compare_units);
    return units;
}

// build_libtui compiles libtui into <out>/libtui.a, unless the archive there
// was built by the same compiler, flags and sources.
static void build_libtui(Build *build, const char *cc, const CrossTarget *target, const char *version, const char *pin,
                         const char *out, const char *variant, bool sanitize)
{
    BuildCommand command = compiler(build, cc, target);
    command_args(&command, includes);
    if (sanitize) {
        command_args(&command, debug);
    } else {
        command_add(&command, "-O2");
    }
    command_add(&command, "-c");
    BuildHash key = hash_begin();
    hash_update(&key, version, strlen(version) + 1);
    hash_update(&key, pin, strlen(pin) + 1);
    for (size_t i = 0; i < command.len; i++) {
        if (strcmp(command.args[i], "-fdiagnostics-color=always") != 0) {
            hash_update(&key, command.args[i], strlen(command.args[i]) + 1);
        }
    }
    char expected[HASH_HEX + 1], current[HASH_HEX + 2], stamp[PATH_LEN], archive[PATH_LEN], dir[PATH_LEN];
    hash_end(&key, expected);
    path_format(build, stamp, "%s/libtui.flags", out);
    path_format(build, archive, "%s/libtui.a", out);
    path_format(build, dir, "%s/libtui", out);
    if (build_exists(archive) && build_read(stamp, current, sizeof current - 1) && !strcmp(current, expected)) {
        return;
    }
    step_begin(build, "Compile libtui (%s)", variant);
    remove(stamp);
    build_remove(build, archive);
    build_remove(build, dir);
    build_mkdir(build, dir);
    Units units = libtui_units(build);
    char objects[MAX_UNITS][PATH_LEN];
    BuildCommand pack = target ? (BuildCommand){ { "zig", "ar", "rcs", archive }, 4 } : (BuildCommand){ { "ar", "rcs", archive }, 3 };
    for (size_t i = 0; i < units.count; i++) {
        char source[PATH_LEN];
        path_format(build, source, LIBTUI_DIR "/src/%s.c", units.names[i]);
        path_format(build, objects[i], "%s/%s.o", dir, units.names[i]);
        BuildCommand compile = command;
        const char *const files[] = { source, "-o", objects[i], nullptr };
        command_args(&compile, files);
        step_show_count(build, i, units.count);
        build_run(build, compile, nullptr);
        command_add(&pack, objects[i]);
    }
    build_run(build, pack, nullptr);
    build_write(build, stamp, expected);
    step_show_count(build, units.count, units.count);
    step_end(build, STEP_DONE);
}

static void analyze_program(Build *build, const char *cc, const char *source)
{
    static const char *const analysis[] = { "-Isrc", "--analyze", "-Xanalyzer", "-analyzer-werror", "-Xanalyzer",
                                            "-analyzer-output=text", "-o", "/dev/null", nullptr };
    step_begin(build, "Analyze %s", source);
    BuildCommand command = compiler(build, cc, nullptr);
    command_args(&command, includes);
    command_args(&command, analysis);
    command_add(&command, source);
    build_run(build, command, nullptr);
    step_end(build, STEP_DONE);
}

static void build_program(Build *build, const char *cc, const CrossTarget *target, const char *libmc,
                          const char *source, const char *out, const char *name, const char *variant, bool sanitize)
{
    step_begin(build, "Build %s (%s)", name, variant);
    BuildCommand command = compiler(build, cc, target);
    command_args(&command, includes);
    if (sanitize) {
        command_args(&command, debug);
    } else {
        command_add(&command, "-O2");
    }
    char binary[PATH_LEN], libtui[PATH_LEN];
    path_format(build, binary, "%s/%s", out, name);
    path_format(build, libtui, "%s/libtui.a", out);
    const char *const inputs[] = { "-Isrc", source, libtui, libmc, "-lpthread", "-lm", "-o", binary, nullptr };
    command_args(&command, inputs);
    build_run(build, command, nullptr);
    step_end(build, STEP_DONE);
}

static void build_native(Build *build, const char *cc, const char *version, const char *pin, bool release, bool test)
{
    const char *variant = release ? "release" : "debug";
    const char *out = release ? "out/release" : "out/debug";
    const char *libmc = release ? LIBMC_DIR "/out/release/libmc.a" : LIBMC_DIR "/out/debug/libmc.a";
    build_libmc(build, release ? "release" : "build", variant);
    build_mkdir(build, out);
    build_libtui(build, cc, nullptr, version, pin, out, variant, !release);
    build_program(build, cc, nullptr, libmc, "src/main.c", out, "ictl", variant, !release);
    if (test) {
        build_program(build, cc, nullptr, libmc, "tests/main.c", out, "tests", variant, !release);
        step_begin(build, "Run tests");
        step_progress(build, "ok - ");
        build_run(build, (BuildCommand){ { "out/debug/tests" }, 1 }, nullptr);
        step_end(build, STEP_DONE);
    }
}

static void build_cross(Build *build, const char *cc, const char *zig_version, const char *pin)
{
    build_libmc(build, "cross", "cross");
    for (size_t i = 0; i < sizeof targets / sizeof *targets; i++) {
        const CrossTarget *target = &targets[i];
        char out[PATH_LEN], libmc[PATH_LEN];
        path_format(build, out, "out/%s", target->name);
        path_format(build, libmc, LIBMC_DIR "/out/%s/release/libmc.a", target->name);
        build_mkdir(build, out);
        build_libtui(build, cc, target, zig_version, pin, out, target->name, false);
        build_program(build, cc, target, libmc, "src/main.c", out, "ictl", target->name, false);
    }
}

static void install(Build *build, bool uninstall)
{
    const char *destdir = getenv("DESTDIR");
    const char *prefix = getenv("PREFIX");
    char default_prefix[PATH_LEN];
    if (!prefix || !*prefix) {
        const char *home = getenv("HOME");
        if (!home || !*home) {
            build_fail(build, "set HOME or PREFIX");
        }
        path_format(build, default_prefix, "%s/.local", home);
        prefix = default_prefix;
    }
    if (*prefix != '/') {
        build_fail(build, "PREFIX must be an absolute path");
    }
    char dir[PATH_LEN], binary[PATH_LEN];
    path_format(build, dir, "%s%s/bin", destdir ? destdir : "", prefix);
    path_format(build, binary, "%s/ictl", dir);
    step_begin(build, uninstall ? "Uninstall %s" : "Install %s", binary);
    if (uninstall) {
        build_run(build, (BuildCommand){ { "rm", "-f", "--", binary }, 4 }, nullptr);
    } else {
        build_mkdir(build, dir);
        build_run(build, (BuildCommand){ { "install", "-m", "0755", "out/release/ictl", binary }, 5 }, nullptr);
    }
    step_end(build, STEP_DONE);
}

static void clean(Build *build)
{
    step_begin(build, "Remove build outputs");
    build_remove(build, LIBMC_DIR "/out");
    build_remove(build, "out"); // Last: it holds the step's log.
    step_end(build, STEP_DONE);
}

// The checker is not part of the repository; see the modern-c skill.
static void run_modern_c_checker(Build *build)
{
    const char *home = getenv("HOME");
    char checker[PATH_LEN];
    path_format(build, checker, "%s/.agents/tools/modern-c/modern-c", home ? home : "");
    step_begin(build, "Check the modern-c contract");
    if (!build_exists(checker)) {
        build_fail(build, "the modern-c checker is missing at %s", checker);
    }
    build_run(build, (BuildCommand){ { "ruby", checker, "check" }, 3 }, nullptr);
    step_end(build, STEP_DONE);
}

static const char usage[] = "Usage: ./nob [COMMAND] [--verbose] [--no-color]\n";

static const char help[] =
    "\n"
    "Build, test and install ictl.\n"
    "\n"
    "Commands:\n"
    "  build      debug binary with sanitizers: out/debug/ictl (the default)\n"
    "  release    optimised binary: out/release/ictl\n"
    "  test       build and run the tests under the sanitizers\n"
    "  check      static analysis, the modern-c checker, then the tests\n"
    "  cross      release binaries for every platform: out/<platform>/ictl\n"
    "  ci         check, test, release and cross; run it before every push\n"
    "  install    the release binary, as $DESTDIR$PREFIX/bin/ictl\n"
    "  uninstall  remove what install placed\n"
    "  clean      remove the build outputs, keeping downloaded sources\n"
    "  hash DIR   print the deps.lock hash of DIR\n"
    "\n"
    "Flags:\n"
    "  --verbose   print each command and its output as it runs\n"
    "  --no-color  no colour, as with NO_COLOR; FORCE_COLOR turns it on\n"
    "  -h, --help  print this help\n"
    "\n"
    "PREFIX defaults to ~/.local, and CC to clang.\n"
    "\n"
    "Examples:\n"
    "  ./nob test\n"
    "  ./nob ci --verbose\n"
    "  PREFIX=/usr/local ./nob install\n";

[[gnu::format(printf, 1, 2)]] static int usage_error(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fputs("error: ", stderr);
    vfprintf(stderr, format, args);
    va_end(args);
    fprintf(stderr, "\n%sRun ./nob --help for the commands.\n", usage);
    return 2;
}

typedef struct {
    const char *mode;
    const char *directory; // For hash.
    bool verbose;
    bool no_color;
    bool help;
} Options;

static bool is_command(const char *name)
{
    static const char *const commands[] = { "build", "release", "test", "check", "cross", "ci",
                                            "install", "uninstall", "clean", "hash" };
    for (size_t i = 0; i < sizeof commands / sizeof *commands; i++) {
        if (!strcmp(name, commands[i])) {
            return true;
        }
    }
    return false;
}

// parse_options returns 0, or the exit status of a usage error it reported.
static int parse_options(int argc, char **argv, Options *options)
{
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            options->help = true;
        } else if (!strcmp(arg, "--verbose")) {
            options->verbose = true;
        } else if (!strcmp(arg, "--no-color")) {
            options->no_color = true;
        } else if (*arg == '-') {
            return usage_error("unknown flag %s", arg);
        } else if (!options->mode) {
            options->mode = arg;
        } else if (!strcmp(options->mode, "hash") && !options->directory) {
            options->directory = arg;
        } else {
            return usage_error("unexpected argument %s", arg);
        }
    }
    options->mode = options->mode ? options->mode : "build";
    if (!is_command(options->mode)) {
        return usage_error("unknown command %s", options->mode);
    }
    if (!strcmp(options->mode, "hash") && !options->directory && !options->help) {
        return usage_error("hash needs a directory");
    }
    return 0;
}

static void build_mode(Build *build, const char *mode)
{
    bool ci = !strcmp(mode, "ci");
    bool do_install = !strcmp(mode, "install");
    bool release = ci || do_install || !strcmp(mode, "release");
    bool cross = ci || !strcmp(mode, "cross");
    bool check = ci || !strcmp(mode, "check");
    bool test = check || !strcmp(mode, "test");
    bool debug_build = test || !strcmp(mode, "build");
    const char *cc = getenv("CC");
    if (!cc || !*cc) {
        cc = "clang";
        if (setenv("CC", cc, 1) != 0) {
            build_fail(build, "cannot set CC");
        }
    }
    char version[2048], zig_version[2048];
    build_mkdir(build, "out");
    require_clang(build, cc, version, sizeof version);
    if (cross) {
        require_zig(build, zig_version, sizeof zig_version);
    }
    LockedSource libtui = load_lock(build, "deps.lock", "libtui");
    fetch_source(build, "deps", "libtui", &libtui);
    LockedSource libmc = load_lock(build, LIBTUI_DIR "/deps.lock", "libmc");
    fetch_source(build, LIBTUI_DIR "/deps", "libmc", &libmc);
    if (check) {
        analyze_program(build, cc, "build.c");
        analyze_program(build, cc, "src/main.c");
        analyze_program(build, cc, "tests/main.c");
        run_modern_c_checker(build);
    }
    bootstrap_libmc(build, cc);
    if (debug_build) {
        build_native(build, cc, version, libtui.hash, false, test);
    }
    if (release) {
        build_native(build, cc, version, libtui.hash, true, false);
    }
    if (ci) {
        step_begin(build, "Run ictl --version");
        build_run(build, (BuildCommand){ { "out/release/ictl", "--version" }, 2 }, nullptr);
        step_end(build, STEP_DONE);
    }
    if (cross) {
        build_cross(build, cc, zig_version, libtui.hash);
    }
    if (do_install) {
        install(build, false);
    }
}

int main(int argc, char **argv)
{
    Options options = {0};
    int status = parse_options(argc, argv, &options);
    if (status != 0) {
        return status;
    }
    if (options.help) {
        printf("%s%s", usage, help);
        return 0;
    }
    Build build = build_start(options.mode, options.verbose, options.no_color);
    if (!strcmp(options.mode, "hash")) {
        char hash[LOCK_HASH_SIZE];
        if (!hash_tree(&build, options.directory, true, hash)) {
            build_fail(&build, "cannot hash %s", options.directory);
        }
        puts(hash);
        return 0;
    }
    if (!strcmp(options.mode, "clean")) {
        clean(&build);
    } else if (!strcmp(options.mode, "uninstall")) {
        install(&build, true);
    } else {
        build_mode(&build, options.mode);
    }
    report_done(&build);
    return 0;
}
