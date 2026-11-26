// Bootstrap: clang -std=c23 build.c -o nob
// glibc hides lstat, mkdtemp and setenv under strict -std=c23.
#define _DEFAULT_SOURCE
#include "tools/build_os.c"
#include "tools/build_hash.c"

static const char *const warnings[] = {
    // Zig disables assertions by default in optimized builds; ictl keeps them.
    "-std=c23", "-UNDEBUG", "-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wshadow", "-Wvla",
    "-Wstrict-prototypes", "-Wimplicit-fallthrough", "-Wno-unused-parameter", nullptr,
};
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

static void fetch_libmc(const LockedSource *dep)
{
    char hash[LOCK_HASH_SIZE];
    if (hash_tree("deps/libmc", true, hash) && !strcmp(hash, dep->hash)) {
        return;
    }
    char stage[] = "out/fetch-XXXXXX";
    if (!mkdtemp(stage)) {
        build_fail("cannot create staging directory in out/");
    }
    char archive[PATH_LEN], source[PATH_LEN];
    path_format(archive, "%s/source.tar.gz", stage);
    path_format(source, "%s/tree", stage);
    build_mkdir(source);
    printf("build: fetching libmc %s\n", dep->version);
    build_run((BuildCommand){ { "curl", "-q", "-fsSL", "--proto", "=https", "--output", archive, dep->url }, 8 }, nullptr, nullptr);
    build_run((BuildCommand){ { "tar", "-xzf", archive, "-C", source, "--strip-components=1" }, 6 }, nullptr, nullptr);
    if (!hash_tree(source, false, hash) || strcmp(hash, dep->hash) != 0) {
        build_remove(stage);
        build_fail("libmc is %s, deps.lock expects %s", hash, dep->hash);
    }
    build_mkdir("deps");
    build_remove("deps/libmc");
    if (rename(source, "deps/libmc") != 0) {
        build_fail("cannot place verified sources at deps/libmc");
    }
    build_remove(stage);
}

static LockedSource load_lock(void)
{
    FILE *lock = fopen("deps.lock", "r");
    if (!lock) {
        build_fail("cannot read deps.lock; run nob from the repository root");
    }
    LockedSource libmc = {0};
    char line[2048];
    while (fgets(line, sizeof line, lock)) {
        const char *start = line + strspn(line, " \t\r\n");
        if (!*start || *start == '#') {
            continue;
        }
        char name[32], extra[2];
        LockedSource dep = {0};
        if (sscanf(start, "%31s %127s %1023s %71s %1s", name, dep.version, dep.url, dep.hash, extra) != 4 ||
            strncmp(dep.url, "https://", 8) || strncmp(dep.hash, "sha256:", 7) ||
            strspn(dep.hash + 7, "0123456789abcdef") != HASH_HEX) {
            build_fail("invalid source pin in deps.lock");
        }
        if (strcmp(name, "libmc") != 0 || libmc.hash[0]) {
            build_fail("unexpected or duplicate source pin: %s", name);
        }
        libmc = dep;
    }
    fclose(lock);
    if (!libmc.hash[0]) {
        build_fail("deps.lock must pin libmc");
    }
    return libmc;
}

static BuildCommand compiler(const char *cc, const CrossTarget *target)
{
    return target ? (BuildCommand){ { "zig", "cc", "-target", target->triple }, 4 } : (BuildCommand){ { cc }, 1 };
}

static void require_versions(const char *cc, bool zig)
{
    char data[2048];
    build_run((BuildCommand){ { cc, "--version" }, 2 }, nullptr, "out/compiler-version");
    if (!build_read("out/compiler-version", data, sizeof data - 1)) {
        build_fail("cannot read the version of %s", cc);
    }
    const char *version = strstr(data, "clang version ");
    if (!version || atoi(version + strlen("clang version ")) < 18) {
        build_fail("CC must name a Clang executable, version 18 or newer");
    }
    if (!zig) {
        return;
    }
    build_run((BuildCommand){ { "zig", "version" }, 2 }, nullptr, "out/zig-version");
    size_t len = build_read("out/zig-version", data, sizeof data - 1);
    if (len && data[len - 1] == '\n') {
        data[--len] = '\0';
    }
    if (strcmp(data, required_zig_version) != 0) {
        build_fail("Zig %s is required for cross builds; found %s. See mise.toml.", required_zig_version, data);
    }
}

static void build_libmc(const char *cc, const char *mode)
{
    // The generated driver is outside the source hash. Replace it before executing it.
    build_run((BuildCommand){ { "rm", "-f", "--", "deps/libmc/nob" }, 4 }, nullptr, nullptr);
    build_run((BuildCommand){ { cc, "tools/build.c", "-o", "nob" }, 4 }, "deps/libmc", "out/libmc-bootstrap.log");
    char log[PATH_LEN];
    path_format(log, "out/libmc-%s.log", mode);
    printf("build: libmc %s (log: %s)\n", mode, log);
    build_run((BuildCommand){ { "./nob", mode }, 2 }, "deps/libmc", log);
}

typedef enum { PROGRAM_DEBUG, PROGRAM_RELEASE, PROGRAM_ANALYZE } ProgramMode;

static void build_program(const char *cc, const CrossTarget *target, const char *library, const char *source,
                          const char *binary, ProgramMode mode)
{
    BuildCommand cmd = compiler(cc, target);
    const char *const includes[] = { "-Isrc", "-Ideps/libmc/include", nullptr };
    command_args(&cmd, warnings);
    command_args(&cmd, includes);
    command_add(&cmd, source);
    if (mode == PROGRAM_ANALYZE) {
        const char *const analysis[] = { "--analyze", "-Xanalyzer", "-analyzer-werror", "-Xanalyzer",
                                         "-analyzer-output=text", "-o", "/dev/null", nullptr };
        command_args(&cmd, analysis);
        build_run(cmd, nullptr, nullptr);
        return;
    }
    if (mode == PROGRAM_DEBUG) {
        command_args(&cmd, debug);
    } else {
        command_add(&cmd, "-O2");
    }
    const char *const libs[] = { library, "-lpthread", "-lm", "-o", binary, nullptr };
    command_args(&cmd, libs);
    build_run(cmd, nullptr, nullptr);
}

static void build_native(const char *cc, bool release, bool test)
{
    build_libmc(cc, release ? "release" : "build");
    const char *out = release ? "out/release" : "out/debug";
    const char *library = release ? "deps/libmc/out/release/libmc.a" : "deps/libmc/out/debug/libmc.a";
    ProgramMode mode = release ? PROGRAM_RELEASE : PROGRAM_DEBUG;
    char binary[PATH_LEN];
    path_format(binary, "%s/ictl", out);
    build_mkdir(out);
    build_program(cc, nullptr, library, "src/main.c", binary, mode);
    if (test) {
        build_program(cc, nullptr, library, "tests/main.c", "out/debug/tests", PROGRAM_DEBUG);
        build_run((BuildCommand){ { "out/debug/tests" }, 1 }, nullptr, nullptr);
    }
}

static void build_cross(const char *cc)
{
    build_libmc(cc, "cross");
    for (size_t i = 0; i < sizeof targets / sizeof *targets; i++) {
        char out[PATH_LEN], library[PATH_LEN], binary[PATH_LEN];
        path_format(out, "out/%s", targets[i].name);
        path_format(library, "deps/libmc/out/%s/release/libmc.a", targets[i].name);
        path_format(binary, "%s/ictl", out);
        build_mkdir(out);
        build_program(cc, &targets[i], library, "src/main.c", binary, PROGRAM_RELEASE);
        printf("built %s\n", binary);
    }
}

static void install(bool uninstall)
{
    const char *destdir = getenv("DESTDIR");
    const char *prefix = getenv("PREFIX");
    char default_prefix[PATH_LEN];
    if (!prefix || !*prefix) {
        const char *home = getenv("HOME");
        if (!home || !*home) {
            build_fail("set HOME or PREFIX");
        }
        path_format(default_prefix, "%s/.local", home);
        prefix = default_prefix;
    }
    if (*prefix != '/') {
        build_fail("PREFIX must be an absolute path");
    }
    char dir[PATH_LEN], binary[PATH_LEN];
    path_format(dir, "%s%s/bin", destdir ? destdir : "", prefix);
    path_format(binary, "%s/ictl", dir);
    if (uninstall) {
        build_run((BuildCommand){ { "rm", "-f", "--", binary }, 4 }, nullptr, nullptr);
        return;
    }
    build_mkdir(dir);
    build_run((BuildCommand){ { "install", "-m", "0755", "out/release/ictl", binary }, 5 }, nullptr, nullptr);
}

// The checker is not part of the repository; see the modern-c skill.
static void run_modern_c_checker(void)
{
    const char *home = getenv("HOME");
    char checker[PATH_LEN];
    path_format(checker, "%s/.agents/tools/modern-c/modern-c", home ? home : "");
    if (!build_exists(checker)) {
        build_fail("the modern-c checker is missing at %s", checker);
    }
    build_run((BuildCommand){ { "ruby", checker, "check" }, 3 }, nullptr, nullptr);
}

static void usage(FILE *stream)
{
    fputs("Usage: ./nob [build|release|test|check|cross|ci|install|uninstall|clean|hash DIR]\n", stream);
}

int main(int argc, char **argv)
{
    const char *mode = argc == 1 ? "build" : argv[1];
    if (argc == 3 && !strcmp(mode, "hash")) {
        char hash[LOCK_HASH_SIZE];
        if (!hash_tree(argv[2], true, hash)) {
            build_fail("cannot hash %s", argv[2]);
        }
        puts(hash);
        return 0;
    }
    if (argc > 2) {
        usage(stderr);
        return 2;
    }
    if (!strcmp(mode, "--help")) {
        usage(stdout);
        return 0;
    }
    if (!strcmp(mode, "clean")) {
        build_remove("out");
        build_remove("deps/libmc/out");
        return 0;
    }
    if (!strcmp(mode, "uninstall")) {
        install(true);
        return 0;
    }
    bool ci = !strcmp(mode, "ci");
    bool do_install = !strcmp(mode, "install");
    bool release = ci || do_install || !strcmp(mode, "release");
    bool cross = ci || !strcmp(mode, "cross");
    bool check = ci || !strcmp(mode, "check");
    bool test = ci || check || !strcmp(mode, "test");
    bool debug_build = test || !strcmp(mode, "build");
    if (!release && !cross && !debug_build) {
        usage(stderr);
        return 2;
    }
    const char *cc = getenv("CC");
    if (!cc || !*cc) {
        cc = "clang";
        if (setenv("CC", cc, 1) != 0) {
            build_fail("cannot set CC");
        }
    }
    build_mkdir("out");
    require_versions(cc, cross);
    LockedSource libmc = load_lock();
    fetch_libmc(&libmc);

    if (check) {
        build_program(cc, nullptr, nullptr, "build.c", nullptr, PROGRAM_ANALYZE);
        build_program(cc, nullptr, nullptr, "src/main.c", nullptr, PROGRAM_ANALYZE);
        build_program(cc, nullptr, nullptr, "tests/main.c", nullptr, PROGRAM_ANALYZE);
        run_modern_c_checker();
    }
    if (debug_build) {
        build_native(cc, false, test);
    }
    if (release) {
        build_native(cc, true, false);
    }
    if (ci) {
        build_run((BuildCommand){ { "out/release/ictl", "--version" }, 2 }, nullptr, nullptr);
    }
    if (cross) {
        build_cross(cc);
    }
    if (do_install) {
        install(false);
    }
    return 0;
}
