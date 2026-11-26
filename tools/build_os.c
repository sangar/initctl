// Host-only bootstrap helpers. The build driver runs before libmc exists.
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#if !defined(__clang__) || __clang_major__ < 18
#error Bootstrap with Clang 18 or newer.
#endif

enum { PATH_LEN = 4096, COMMAND_LIMIT = 64 };

typedef struct {
    const char *args[COMMAND_LIMIT];
    size_t len;
} BuildCommand;

[[noreturn]] [[gnu::format(printf, 1, 2)]] static void build_fail(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fputs("build: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    exit(1);
}

[[gnu::format(printf, 2, 3)]] static void path_format(char path[PATH_LEN], const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int size = vsnprintf(path, PATH_LEN, format, args);
    va_end(args);
    if (size < 0 || size >= PATH_LEN) {
        build_fail("path or argument too long");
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

static void build_run(BuildCommand command, const char *cwd, const char *log)
{
    assert(command.len > 0 && command.len < COMMAND_LIMIT && command.args[0]);
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        build_fail("cannot start %s: %s", command.args[0], strerror(errno));
    }
    if (pid == 0) {
        char *argv[COMMAND_LIMIT] = {0};
        for (size_t i = 0; i < command.len; i++) {
            argv[i] = (char *)command.args[i];
        }
        if (log) {
            int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) {
                perror(log);
                _Exit(1);
            }
            if (fd != STDOUT_FILENO && fd != STDERR_FILENO) {
                close(fd);
            }
        }
        if (cwd && chdir(cwd) != 0) {
            perror(cwd);
            _Exit(1);
        }
        execvp(argv[0], argv);
        perror(argv[0]);
        _Exit(1);
    }
    int status = 0;
    pid_t result;
    do {
        result = waitpid(pid, &status, 0);
    } while (result < 0 && errno == EINTR);
    if (result != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        for (size_t i = 0; i < command.len; i++) {
            fprintf(stderr, "%s%s", i ? " " : "build: failed: ", command.args[i]);
        }
        fputc('\n', stderr);
        if (log) {
            build_fail("see %s for details", log);
        }
        exit(1);
    }
}

static void build_mkdir(const char *path)
{
    build_run((BuildCommand){ { "mkdir", "-p", "--", path }, 4 }, nullptr, nullptr);
}

static void build_remove(const char *path)
{
    build_run((BuildCommand){ { "rm", "-rf", "--", path }, 4 }, nullptr, nullptr);
}

static bool build_host_is_macos(void)
{
    struct utsname host = {0};
    if (uname(&host) != 0) {
        build_fail("cannot identify the build host");
    }
    return strcmp(host.sysname, "Darwin") == 0;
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

static void build_write(const char *path, const char *data)
{
    FILE *file = fopen(path, "wb");
    if (!file || fputs(data, file) == EOF || fclose(file) != 0) {
        build_fail("cannot write %s", path);
    }
}
