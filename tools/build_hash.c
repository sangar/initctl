// SHA-256 adapted from libmc's tools/build.c, before libmc can be trusted
// and linked. See tools/libmc-LICENSE for the upstream MIT license.

#include <stdint.h>

static_assert(CHAR_BIT == 8);
enum { HASH_HEX = 64, LOCK_HASH_SIZE = 72 };

typedef struct {
    uint32_t state[8];
    uint64_t length;
    unsigned char block[64];
    size_t used;
} BuildHash;

static BuildHash hash_begin(void)
{
    return (BuildHash){ .state = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    } };
}

static uint32_t hash_rotate(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

static void hash_transform(BuildHash *hash, const unsigned char block[64])
{
    static const uint32_t constants[] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    };
    uint32_t w[64];
    for (size_t i = 0; i < 16; i++) {
        w[i] = (uint32_t)block[i * 4] << 24 | (uint32_t)block[i * 4 + 1] << 16 |
               (uint32_t)block[i * 4 + 2] << 8 | block[i * 4 + 3];
    }
    for (size_t i = 16; i < 64; i++) {
        uint32_t s0 = hash_rotate(w[i - 15], 7) ^ hash_rotate(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = hash_rotate(w[i - 2], 17) ^ hash_rotate(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = hash->state[0], b = hash->state[1], c = hash->state[2], d = hash->state[3];
    uint32_t e = hash->state[4], f = hash->state[5], g = hash->state[6], h = hash->state[7];
    for (size_t i = 0; i < 64; i++) {
        uint32_t s1 = hash_rotate(e, 6) ^ hash_rotate(e, 11) ^ hash_rotate(e, 25);
        uint32_t t1 = h + s1 + ((e & f) ^ (~e & g)) + constants[i] + w[i];
        uint32_t s0 = hash_rotate(a, 2) ^ hash_rotate(a, 13) ^ hash_rotate(a, 22);
        uint32_t t2 = s0 + ((a & b) ^ (a & c) ^ (b & c));
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    hash->state[0] += a;
    hash->state[1] += b;
    hash->state[2] += c;
    hash->state[3] += d;
    hash->state[4] += e;
    hash->state[5] += f;
    hash->state[6] += g;
    hash->state[7] += h;
}

static void hash_update(BuildHash *hash, const void *data, size_t len)
{
    const unsigned char *bytes = data;
    hash->length += len;
    while (len > 0) {
        size_t take = sizeof hash->block - hash->used;
        take = take < len ? take : len;
        memcpy(hash->block + hash->used, bytes, take);
        hash->used += take;
        bytes += take;
        len -= take;
        if (hash->used == sizeof hash->block) {
            hash_transform(hash, hash->block);
            hash->used = 0;
        }
    }
}

static void hash_end(BuildHash *hash, char hex[HASH_HEX + 1])
{
    uint64_t bits = hash->length * 8;
    unsigned char padding[72] = { 0x80 };
    size_t pad_len = hash->used < 56 ? 56 - hash->used : 120 - hash->used;
    for (size_t i = 0; i < 8; i++) {
        padding[pad_len + i] = (unsigned char)(bits >> (56 - i * 8));
    }
    hash_update(hash, padding, pad_len + 8);
    for (size_t i = 0; i < 8; i++) {
        snprintf(hex + 8 * i, 9, "%08" PRIx32, hash->state[i]);
    }
}

static void hash_file(Build *build, const char *path, char hex[HASH_HEX + 1])
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        build_fail(build, "cannot read %s", path);
    }
    BuildHash hash = hash_begin();
    unsigned char chunk[16384];
    for (;;) {
        size_t n = fread(chunk, 1, sizeof chunk, file);
        hash_update(&hash, chunk, n);
        if (n < sizeof chunk) {
            break;
        }
    }
    if (ferror(file) || fclose(file) != 0) {
        build_fail(build, "cannot read %s", path);
    }
    hash_end(&hash, hex);
}

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} BuildPaths;

static bool hash_list(Build *build, BuildPaths *paths, const char *root, const char *relative, unsigned depth, bool cached)
{
    if (depth > 64) {
        return false;
    }
    char directory[PATH_LEN];
    path_format(build, directory, "%s%s%s", root, *relative ? "/" : "", relative);
    DIR *dir = opendir(directory);
    if (!dir) {
        build_fail(build, "cannot list %s", directory);
    }
    bool valid = true;
    errno = 0;
    for (struct dirent *entry; (entry = readdir(dir)); errno = 0) {
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, ".DS_Store")) {
            continue;
        }
        if (!depth && (!strcmp(name, ".git") || !strcmp(name, "deps") || !strcmp(name, "out") || !strcmp(name, "nob"))) {
            // Generated files are ignored in existing trees, never accepted from a download.
            if (!cached) {
                valid = false;
                break;
            }
            continue;
        }
        char child[PATH_LEN];
        char path[PATH_LEN];
        path_format(build, child, "%s%s%s", relative, *relative ? "/" : "", name);
        path_format(build, path, "%s/%s", root, child);
        struct stat info;
        if (lstat(path, &info) != 0) {
            build_fail(build, "cannot stat %s", path);
        }
        if (S_ISDIR(info.st_mode)) {
            valid = hash_list(build, paths, root, child, depth + 1, cached);
        } else if (S_ISREG(info.st_mode)) {
            if (paths->len == paths->cap) {
                paths->cap = paths->cap ? paths->cap * 2 : 128;
                char **items = realloc(paths->items, paths->cap * sizeof *items); // modern-c: allow malloc
                if (!items) {
                    build_fail(build, "out of memory");
                }
                paths->items = items;
            }
            paths->items[paths->len] = strdup(child); // modern-c: allow malloc
            if (!paths->items[paths->len++]) {
                build_fail(build, "out of memory");
            }
        } else {
            valid = false;
        }
        if (!valid) {
            break;
        }
    }
    if ((valid && errno != 0) || closedir(dir) != 0) {
        build_fail(build, "cannot list %s", directory);
    }
    return valid;
}

static int hash_compare_paths(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

// Same representation as `modern-c hash`: sorted path + NUL + file hex + LF.
// The bootstrap accepts only regular files and directories in the source tree.
static bool hash_tree(Build *build, const char *root, bool cached, char out[LOCK_HASH_SIZE])
{
    struct stat info;
    if (lstat(root, &info) != 0 || !S_ISDIR(info.st_mode)) {
        return false;
    }
    BuildPaths paths = {0};
    bool valid = hash_list(build, &paths, root, "", 0, cached);
    if (paths.len > 1) {
        qsort(paths.items, paths.len, sizeof *paths.items, hash_compare_paths);
    }
    BuildHash hash = hash_begin();
    for (size_t i = 0; i < paths.len; i++) {
        if (valid) {
            char path[PATH_LEN];
            char hex[HASH_HEX + 1];
            path_format(build, path, "%s/%s", root, paths.items[i]);
            hash_file(build, path, hex);
            hash_update(&hash, paths.items[i], strlen(paths.items[i]) + 1);
            hash_update(&hash, hex, HASH_HEX);
            hash_update(&hash, "\n", 1);
        }
        free(paths.items[i]); // modern-c: allow malloc
    }
    free(paths.items); // modern-c: allow malloc
    memcpy(out, "sha256:", 7);
    hash_end(&hash, out + 7);
    return valid;
}
