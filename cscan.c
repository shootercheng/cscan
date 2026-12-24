#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef SYS_getdents64
#error "This program requires Linux getdents64"
#endif

#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_EMPTY_PATH 0x1000
#define AT_STATX_DONT_SYNC 0x4000

#define RESOLVE_NO_XDEV 0x01U
#define O_DIRECTORY_LINUX 00200000
#define O_CLOEXEC_LINUX 02000000
#define O_NOFOLLOW_LINUX 0400000

struct linux_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[];
};

struct open_how {
    uint64_t flags;
    uint64_t mode;
    uint64_t resolve;
};

typedef struct dir_state DirState;

typedef enum result_kind {
    RESULT_FILE,
    RESULT_DIRECTORY,
} ResultKind;

typedef struct result_item {
    ResultKind kind;
    char *path;
    uint64_t size;
    DirState *directory;
    struct result_item *next;
} ResultItem;

typedef struct dir_state {
    char *path;
    struct dir_state *parent;
    _Atomic uint64_t size;
    _Atomic uint32_t remaining;
    struct result_item *items;
    struct result_item *items_tail;
} DirState;

typedef struct task {
    int fd;
    DirState *state;
} Task;

typedef struct task_node {
    Task task;
    struct task_node *next;
} TaskNode;

typedef struct scan_options {
    uint64_t threshold;
    char *root;
    char *output;
    unsigned threads;
    bool cross_device;
    bool quiet;
    bool all;
} ScanOptions;

static pthread_mutex_t queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t queue_cond = PTHREAD_COND_INITIALIZER;
static TaskNode *queue_head;
static TaskNode *queue_tail;
static _Atomic uint64_t pending_tasks;
static bool queue_stopped;

static pthread_mutex_t output_mutex = PTHREAD_MUTEX_INITIALIZER;
static FILE *output_file;
static bool print_stdout;
static uint64_t threshold_bytes;
static uint64_t root_device;
static bool cross_device;
static char **exclude_paths;
static size_t exclude_count;
static _Atomic bool output_error;

static void die(const char *message)
{
    fprintf(stderr, "cscan: %s\n", message);
    exit(EXIT_FAILURE);
}

static char *xstrdup(const char *text)
{
    char *copy = strdup(text);
    if (!copy)
        die("out of memory");
    return copy;
}

static char *join_path(const char *left, const char *name)
{
    size_t left_len = strlen(left);
    size_t name_len = strlen(name);
    bool slash = left_len > 0 && left[left_len - 1] != '/';
    char *path = malloc(left_len + (slash ? 1 : 0) + name_len + 1);
    if (!path)
        die("out of memory");

    memcpy(path, left, left_len);
    size_t pos = left_len;
    if (slash)
        path[pos++] = '/';
    memcpy(path + pos, name, name_len + 1);
    return path;
}

static uint64_t parse_size(const char *text)
{
    char *end;
    errno = 0;
    double value = strtod(text, &end);
    if (errno != 0 || end == text || value < 0 || !isfinite(value))
        die("invalid threshold");

    uint64_t multiplier = 1;
    if (*end) {
        if (!strcmp(end, "B") || !strcmp(end, "b"))
            multiplier = 1;
        else if (!strcmp(end, "K") || !strcmp(end, "KB") || !strcmp(end, "k") || !strcmp(end, "kb"))
            multiplier = UINT64_C(1024);
        else if (!strcmp(end, "M") || !strcmp(end, "MB") || !strcmp(end, "m") || !strcmp(end, "mb"))
            multiplier = UINT64_C(1024) * UINT64_C(1024);
        else if (!strcmp(end, "G") || !strcmp(end, "GB") || !strcmp(end, "g") || !strcmp(end, "gb"))
            multiplier = UINT64_C(1024) * UINT64_C(1024) * UINT64_C(1024);
        else if (!strcmp(end, "T") || !strcmp(end, "TB") || !strcmp(end, "t") || !strcmp(end, "tb"))
            multiplier = UINT64_C(1024) * UINT64_C(1024) * UINT64_C(1024) * UINT64_C(1024);
        else
            die("invalid threshold unit");
    }
    if (value > (double)UINT64_MAX / (double)multiplier)
        die("threshold too large");
    return (uint64_t)(value * (double)multiplier);
}

static void format_human(uint64_t bytes, char *buffer, size_t buffer_size)
{
    const char *unit;
    uint64_t divisor;

    if (bytes < 1024) {
        snprintf(buffer, buffer_size, "%" PRIu64 "B", bytes);
        return;
    }
    if (bytes < 1024 * 1024) {
        unit = "KB";
        divisor = 1024;
    } else if (bytes < 1024ULL * 1024 * 1024) {
        unit = "MB";
        divisor = 1024ULL * 1024;
    } else if (bytes < 1024ULL * 1024 * 1024 * 1024) {
        unit = "GB";
        divisor = 1024ULL * 1024 * 1024;
    } else {
        unit = "TB";
        divisor = 1024ULL * 1024 * 1024 * 1024;
    }

    double value = (double)bytes / (double)divisor;
    char decimal[64];
    snprintf(decimal, sizeof(decimal), "%.2f", value);
    size_t len = strlen(decimal);
    while (len > 0 && decimal[len - 1] == '0')
        decimal[--len] = '\0';
    if (len > 0 && decimal[len - 1] == '.')
        decimal[--len] = '\0';
    snprintf(buffer, buffer_size, "%s%s", decimal, unit);
}

static void emit_entry(const char *type, const char *path, uint64_t size)
{
    char human[64];
    format_human(size, human, sizeof(human));
    char *line = NULL;
    if (asprintf(&line, "[%s]:%s,%s\n", type, path, human) < 0)
        die("out of memory");

    pthread_mutex_lock(&output_mutex);
    if (output_file && fputs(line, output_file) == EOF)
        atomic_store(&output_error, true);
    if (print_stdout && fputs(line, stdout) == EOF)
        atomic_store(&output_error, true);
    pthread_mutex_unlock(&output_mutex);
    free(line);
}

static bool excluded_path(const char *path)
{
    for (size_t i = 0; i < exclude_count; ++i) {
        if (!strcmp(path, exclude_paths[i]))
            return true;
        size_t len = strlen(exclude_paths[i]);
        if (len == 1 && exclude_paths[i][0] == '/' && path[0] == '/')
            return true;
        if (!strncmp(path, exclude_paths[i], len) &&
            (path[len] == '\0' || path[len] == '/'))
            return true;
    }
    return false;
}

static uint64_t makedev(uint32_t major, uint32_t minor)
{
    return (((uint64_t)(major & 0xfff) << 8) |
            ((uint64_t)(major & ~0xfffU) << 32) |
            (uint64_t)(minor & 0xff) |
            ((uint64_t)(minor & ~0xffU) << 12));
}

static int sys_statx(int dirfd, const char *name, int flags, uint32_t mask,
                     struct statx *stx)
{
    memset(stx, 0, sizeof(*stx));
    return statx(dirfd, name, flags, mask, stx);
}

static int open_directory_at2(int dirfd, const char *name, bool no_xdev)
{
    struct open_how how = {
        .flags = O_RDONLY | O_DIRECTORY_LINUX | O_CLOEXEC_LINUX | O_NOFOLLOW_LINUX,
        .mode = 0,
        .resolve = no_xdev ? RESOLVE_NO_XDEV : 0,
    };
    int fd = (int)syscall(SYS_openat2, dirfd, name, &how, sizeof(how));
    if (fd >= 0)
        return fd;

    if (errno == ENOSYS) {
        fd = (int)syscall(SYS_openat, dirfd, name,
                          O_RDONLY | O_DIRECTORY_LINUX | O_CLOEXEC_LINUX |
                              O_NOFOLLOW_LINUX);
        if (fd >= 0 && no_xdev) {
            struct statx stx;
            if (sys_statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &stx) == 0 &&
                (stx.stx_mask & STATX_BASIC_STATS) == STATX_BASIC_STATS) {
                uint64_t dev = makedev(stx.stx_dev_major, stx.stx_dev_minor);
                if (dev != root_device) {
                    close(fd);
                    return -EXDEV;
                }
            } else {
                close(fd);
                return -EXDEV;
            }
        }
    }
    return fd;
}

static void queue_push(Task task)
{
    TaskNode *node = malloc(sizeof(*node));
    if (!node)
        die("out of memory");
    node->task = task;
    node->next = NULL;

    pthread_mutex_lock(&queue_mutex);
    if (queue_tail)
        queue_tail->next = node;
    else
        queue_head = node;
    queue_tail = node;
    atomic_fetch_add(&pending_tasks, 1);
    pthread_cond_signal(&queue_cond);
    pthread_mutex_unlock(&queue_mutex);
}

static bool queue_pop(Task *task)
{
    pthread_mutex_lock(&queue_mutex);
    while (!queue_head && !queue_stopped)
        pthread_cond_wait(&queue_cond, &queue_mutex);

    if (!queue_head) {
        pthread_mutex_unlock(&queue_mutex);
        return false;
    }
    TaskNode *node = queue_head;
    queue_head = node->next;
    if (!queue_head)
        queue_tail = NULL;
    pthread_mutex_unlock(&queue_mutex);

    *task = node->task;
    free(node);
    return true;
}

static void finish_task(void)
{
    uint64_t previous = atomic_fetch_sub(&pending_tasks, 1);
    if (previous == 1) {
        pthread_mutex_lock(&queue_mutex);
        queue_stopped = true;
        pthread_cond_broadcast(&queue_cond);
        pthread_mutex_unlock(&queue_mutex);
    }
}

static void dir_ready(DirState *state)
{
    if (state->parent) {
        if (atomic_load(&state->size) >= threshold_bytes)
            emit_entry("Folder", state->path, atomic_load(&state->size));

        atomic_fetch_add(&state->parent->size, atomic_load(&state->size));
        uint32_t remaining =
            atomic_fetch_sub(&state->parent->remaining, 1) - 1;
        if (remaining == 0)
            dir_ready(state->parent);
        free(state->path);
        free(state);
    } else {
        if (atomic_load(&state->size) >= threshold_bytes)
            emit_entry("Folder", state->path, atomic_load(&state->size));
    }
}

static void finish_directory(DirState *state)
{
    uint32_t remaining = atomic_fetch_sub(&state->remaining, 1) - 1;
    if (remaining == 0)
        dir_ready(state);
}

static DirState *new_dir_state(const char *path, DirState *parent)
{
    DirState *state = calloc(1, sizeof(*state));
    if (!state)
        die("out of memory");
    state->path = xstrdup(path);
    state->parent = parent;
    atomic_init(&state->size, 0);
    atomic_init(&state->remaining, 1);
    return state;
}

static void scan_task(Task task)
{
    DirState *state = task.state;
    char buffer[65536] __attribute__((aligned(8)));
    uint64_t direct_size = 0;

    while (1) {
        ssize_t count = syscall(SYS_getdents64, task.fd, buffer, sizeof(buffer));
        if (count < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (count == 0)
            break;

        for (size_t offset = 0; offset < (size_t)count;) {
            struct linux_dirent64 *entry =
                (struct linux_dirent64 *)(buffer + offset);
            if (entry->d_reclen < offsetof(struct linux_dirent64, d_name) + 1)
                break;
            offset += entry->d_reclen;

            const char *name = entry->d_name;
            if (!strcmp(name, ".") || !strcmp(name, ".."))
                continue;

            char *child_path = join_path(state->path, name);
            if (excluded_path(child_path)) {
                free(child_path);
                continue;
            }

            bool is_regular = entry->d_type == DT_REG;
            bool is_directory = entry->d_type == DT_DIR;

            if (entry->d_type == DT_UNKNOWN || entry->d_type == DT_LNK) {
                struct statx stx;
                int result = sys_statx(task.fd, name,
                                       AT_SYMLINK_NOFOLLOW | AT_STATX_DONT_SYNC,
                                       STATX_TYPE | STATX_BLOCKS, &stx);
                if (result == 0) {
                    is_regular = (stx.stx_mode & S_IFMT) == S_IFREG;
                    is_directory = (stx.stx_mode & S_IFMT) == S_IFDIR;
                }
            }

            if (is_directory) {
                int child_fd = open_directory_at2(task.fd, name, !cross_device);
                if (child_fd >= 0) {
                    DirState *child = new_dir_state(child_path, state);
                    atomic_fetch_add(&state->remaining, 1);
                    queue_push((Task){
                        .fd = child_fd,
                        .state = child,
                    });
                }
            } else if (is_regular) {
                struct statx stx;
                int result = sys_statx(task.fd, name,
                                       AT_SYMLINK_NOFOLLOW | AT_STATX_DONT_SYNC,
                                       STATX_BLOCKS, &stx);
                if (result == 0) {
                    uint64_t size = stx.stx_blocks * 512;
                    if (size >= threshold_bytes)
                        emit_entry("File", child_path, size);
                    direct_size += size;
                }
            }
            free(child_path);
        }
    }

    close(task.fd);
    atomic_fetch_add(&state->size, direct_size);
    finish_directory(state);
}

static void *worker_main(void *unused)
{
    (void)unused;
    while (1) {
        Task task;
        if (!queue_pop(&task))
            break;
        scan_task(task);
        finish_task();
    }
    return NULL;
}

static char *realpath_checked(const char *path)
{
    char resolved[PATH_MAX];
    if (!realpath(path, resolved))
        die("cannot resolve root path");
    return xstrdup(resolved);
}

static void add_default_excludes(bool all)
{
    if (all)
        return;
    static const char *defaults[] = {"/proc", "/sys", "/dev"};
    exclude_count = 3;
    exclude_paths = calloc(exclude_count, sizeof(*exclude_paths));
    if (!exclude_paths)
        die("out of memory");
    for (size_t i = 0; i < exclude_count; ++i)
        exclude_paths[i] = xstrdup(defaults[i]);
}

static char *normalize_exclude(const char *path)
{
    char *copy = xstrdup(path);
    size_t len = strlen(copy);
    while (len > 1 && copy[len - 1] == '/') {
        copy[--len] = '\0';
    }
    return copy;
}

static void add_excludes(char **list, size_t count)
{
    char **new_list =
        realloc(exclude_paths, (exclude_count + count) * sizeof(*exclude_paths));
    if (!new_list)
        die("out of memory");
    exclude_paths = new_list;
    for (size_t i = 0; i < count; ++i) {
        exclude_paths[exclude_count] = normalize_exclude(list[i]);
        ++exclude_count;
    }
}

static void usage(const char *program)
{
    fprintf(stderr,
            "Usage: %s [OPTIONS] [ROOT]\n"
            "  -r, --root PATH       Root directory (default: .)\n"
            "  -t, --threshold SIZE  Minimum size (default: 1GB)\n"
            "  -o, --output FILE     Output file (default: scan.txt)\n"
            "  -j, --threads NUMBER  Worker threads (default: CPU count)\n"
            "  -x, --cross-device    Allow crossing filesystem mounts\n"
            "  -a, --all             Disable proc/sys/dev and --exclude defaults\n"
            "      --exclude PATH    Exclude exact path or subtree; repeatable\n"
            "      --quiet           Do not also print entries to stdout\n"
            "  -h, --help            Show this help\n",
            program);
}

int main(int argc, char **argv)
{
    atomic_init(&output_error, false);
    const char *threshold_text = "1GB";
    char *root = NULL;
    char *output = xstrdup("scan.txt");
    unsigned threads = (unsigned)sysconf(_SC_NPROCESSORS_ONLN);
    if (threads == 0)
        threads = 1;
    bool cross = false;
    bool quiet = false;
    bool all = false;
    char **user_excludes = NULL;
    size_t user_exclude_count = 0;

    static struct option long_options[] = {
        {"root", required_argument, NULL, 'r'},
        {"threshold", required_argument, NULL, 't'},
        {"output", required_argument, NULL, 'o'},
        {"threads", required_argument, NULL, 'j'},
        {"cross-device", no_argument, NULL, 'x'},
        {"all", no_argument, NULL, 'a'},
        {"exclude", required_argument, NULL, 1000},
        {"quiet", no_argument, NULL, 1001},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };

    int option;
    while ((option = getopt_long(argc, argv, "r:t:o:j:xah", long_options, NULL)) != -1) {
        switch (option) {
        case 'r':
            root = optarg;
            break;
        case 't':
            threshold_text = optarg;
            break;
        case 'o':
            free(output);
            output = xstrdup(optarg);
            break;
        case 'j':
            {
                char *thread_end;
                errno = 0;
                unsigned long thread_count = strtoul(optarg, &thread_end, 10);
                if (errno != 0 || thread_end == optarg || *thread_end != '\0' ||
                    thread_count == 0 || thread_count > UINT_MAX)
                    die("invalid thread count");
                threads = (unsigned)thread_count;
            }
            break;
        case 'x':
            cross = true;
            break;
        case 'a':
            all = true;
            break;
        case 1000:
            user_excludes =
                realloc(user_excludes, (user_exclude_count + 1) * sizeof(*user_excludes));
            if (!user_excludes)
                die("out of memory");
            user_excludes[user_exclude_count++] = optarg;
            break;
        case 1001:
            quiet = true;
            break;
        case 'h':
            usage(argv[0]);
            return EXIT_SUCCESS;
        default:
            usage(argv[0]);
            return EXIT_FAILURE;
        }
    }
    if (optind < argc) {
        if (root)
            die("unexpected extra positional argument");
        root = argv[optind];
        if (optind + 1 < argc)
            die("unexpected extra positional argument");
    }
    if (!root)
        root = ".";

    threshold_bytes = parse_size(threshold_text);
    cross_device = cross;
    print_stdout = !quiet;
    add_default_excludes(all);
    if (user_exclude_count)
        add_excludes(user_excludes, user_exclude_count);
    free(user_excludes);

    char *resolved_root = realpath_checked(root);
    root = resolved_root;
    if (excluded_path(root)) {
        fprintf(stderr, "cscan: excluded root path '%s'\n", root);
        free(root);
        free(output);
        return EXIT_FAILURE;
    }

    struct stat output_stat;
    if (!stat(output, &output_stat) && S_ISDIR(output_stat.st_mode)) {
        char *combined;
        if (asprintf(&combined, "%s/scan.txt", output) < 0)
            die("out of memory");
        free(output);
        output = combined;
    }

    output_file = fopen(output, "w");
    if (!output_file) {
        fprintf(stderr, "cscan: cannot open output file '%s': %s\n",
                output, strerror(errno));
        return EXIT_FAILURE;
    }

    int root_fd = (int)syscall(SYS_openat, AT_FDCWD, root,
                               O_RDONLY | O_DIRECTORY_LINUX | O_CLOEXEC_LINUX);
    if (root_fd < 0) {
        fprintf(stderr, "cscan: cannot open root '%s': %s\n",
                root, strerror(errno));
        fclose(output_file);
        return EXIT_FAILURE;
    }

    struct statx root_stat;
    if (sys_statx(root_fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &root_stat) == 0 &&
        (root_stat.stx_mask & STATX_BASIC_STATS) == STATX_BASIC_STATS)
        root_device = makedev(root_stat.stx_dev_major, root_stat.stx_dev_minor);

    DirState *root_state = new_dir_state(root, NULL);
    queue_push((Task){
        .fd = root_fd,
        .state = root_state,
    });

    pthread_t *workers = calloc(threads, sizeof(*workers));
    if (!workers)
        die("out of memory");
    for (unsigned i = 0; i < threads; ++i) {
        if (pthread_create(&workers[i], NULL, worker_main, NULL) != 0)
            die("cannot create worker thread");
    }
    for (unsigned i = 0; i < threads; ++i)
        pthread_join(workers[i], NULL);
    free(workers);

    if (fflush(output_file) != 0)
        atomic_store(&output_error, true);
    if (fsync(fileno(output_file)) != 0) {
        fprintf(stderr, "cscan: warning: fsync failed: %s\n", strerror(errno));
        atomic_store(&output_error, true);
    }
    if (fclose(output_file) != 0)
        atomic_store(&output_error, true);
    output_file = NULL;

    fprintf(stderr, "cscan: scanned %s, threshold %" PRIu64 " bytes, output %s\n",
            root, threshold_bytes, output);
    bool failed = atomic_load(&output_error);
    free(root);
    free(output);
    free(root_state->path);
    free(root_state);
    for (size_t i = 0; i < exclude_count; ++i)
        free(exclude_paths[i]);
    free(exclude_paths);
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
