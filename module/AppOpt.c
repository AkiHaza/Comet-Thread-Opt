#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "vendor/cJSON.h"
#include "vendor/cJSON.c"

#define VERSION            "aki-1.3.0"
#define CPUSET_ROOT        "/dev/cpuset"
#define DEFAULT_CPUSET     "AkiAppOpt"
#define BASE_CPUSET_MAX    256
#define MAX_PKG_LEN        128
#define MAX_THREAD_LEN     32
#define INITIAL_RULE_CAPACITY 64
#define DELAY_UNIT_MS      100ULL
#define RETRY_WAIT_MS      100
#define INSTANCE_RUNNING_EXIT 73

typedef struct AffinityRule {
    char pkg[MAX_PKG_LEN];
    char thread[MAX_THREAD_LEN];
    char cpuset_dir[256];
    cpu_set_t cpus;
    uint64_t delay_ms;
    uint32_t package_priority;
    uint32_t thread_priority;
    bool package_is_pattern;
    bool thread_is_pattern;
    bool first_for_package;
    size_t config_order;
    struct AffinityRule* next_package_rule;
} AffinityRule;

typedef struct {
    AffinityRule* first_rule;
    AffinityRule* last_rule;
} ExactPackageRules;

typedef struct {
    pid_t tid;
    const AffinityRule* rule; /* Owned by the main loop's applied_config. */
    uint64_t bind_after_ms;
} ThreadInfo;

typedef struct {
    pid_t pid;
    char pkg[MAX_PKG_LEN];
    uint64_t detected_at_ms;
    uint64_t start_ticks;
    ThreadInfo* threads;
    size_t num_threads;
    size_t threads_cap;
    AffinityRule** thread_rules;
    size_t num_thread_rules;
    size_t thread_rules_cap;
} ProcessInfo;

typedef struct {
    pid_t pid;
    char pkg[MAX_PKG_LEN];
    uint64_t detected_at_ms;
    uint64_t start_ticks;
} DetectedProcess;

typedef struct {
    cpu_set_t present_cpus;
    cpu_set_t e_core;
    cpu_set_t p_core;
    cpu_set_t hp_core;
    char present_str[128];
    char mems_str[32];
    bool cpuset_enabled;
    int base_cpuset_fd;
    char base_path[BASE_CPUSET_MAX];
} CpuTopology;

typedef struct {
    atomic_int ref_count;
    AffinityRule* rules;
    size_t num_rules;
    size_t num_packages;
    size_t parse_failures;
    struct stat file_stat;
    CpuTopology topo;
    ExactPackageRules* exact_pkg_entries;
    size_t exact_pkg_capacity;
    ExactPackageRules* wildcard_pkg_entries;
    size_t num_wildcard_pkgs;
    char config_file[4096];
    int instance_lock_fd;
    int legacy_lock_fd;
    int old_lock_fd;
} AppConfig;

typedef struct {
    ProcessInfo* procs;
    size_t num_procs;
    size_t procs_cap;
    bool scan_all_proc;
    DetectedProcess* previous;
    size_t previous_cap;
    int last_proc_total;
} ProcCache;

static pthread_mutex_t config_mutex = PTHREAD_MUTEX_INITIALIZER;
static AppConfig* current_config = NULL;
static char base_cpuset[BASE_CPUSET_MAX] = CPUSET_ROOT "/" DEFAULT_CPUSET;
static pthread_mutex_t config_edit_mutex = PTHREAD_MUTEX_INITIALIZER;
static atomic_int check_interval = 2;
static atomic_size_t stats_threads = 0;
static atomic_size_t stats_hit_pkgs = 0;
static uint64_t program_started_ms;
static volatile sig_atomic_t stop_requested;
static volatile sig_atomic_t wake_fd = -1;

static char* strtrim(char* s) {
    char* end;
    while (isspace((unsigned char)*s)) s++;
    if (*s == 0) return s;
    end = s + strlen(s) - 1;
    while (end > s && isspace((unsigned char)*end)) end--;
    *(end + 1) = 0;
    return s;
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
    }
    return (uint64_t)time(NULL) * 1000ULL;
}

/* A pending notification survives the gap between checking the config and polling.
 * Only use async-signal-safe operations here: the stop handler shares this path. */
static void wake_main(void) {
    if (wake_fd == -1) return;
    int saved_errno = errno;
    uint64_t one = 1;
    while (write(wake_fd, &one, sizeof(one)) == -1 && errno == EINTR) {}
    errno = saved_errno;
}

static void wait_until(uint64_t deadline_ms) {
    uint64_t now = monotonic_ms();
    if (stop_requested || now >= deadline_ms) return;
    uint64_t remaining = deadline_ms - now;
    int timeout = remaining > INT_MAX ? INT_MAX : (int)remaining;
    if (wake_fd == -1) {
        poll(NULL, 0, timeout < RETRY_WAIT_MS ? timeout : RETRY_WAIT_MS);
        return;
    }
    struct pollfd fd = { .fd = wake_fd, .events = POLLIN };
    if (poll(&fd, 1, deadline_ms == UINT64_MAX ? -1 : timeout) > 0 && (fd.revents & POLLIN)) {
        uint64_t pending;
        while (read(fd.fd, &pending, sizeof(pending)) == -1 && errno == EINTR) {}
    }
}

static uint64_t delay_deadline(uint64_t detected_at_ms, uint64_t delay_ms) {
    if (delay_ms > UINT64_MAX - detected_at_ms) return UINT64_MAX;
    return detected_at_ms + delay_ms;
}

static bool read_file(int dir_fd, const char* filename, char* buf, size_t buf_size) {
    int fd = openat(dir_fd, filename, O_RDONLY | O_CLOEXEC);
    if (fd == -1) return false;
    ssize_t n = read(fd, buf, buf_size - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    return true;
}

static bool write_file(int dir_fd, const char* filename, const char* content, int flags) {
    int fd = openat(dir_fd, filename, flags | O_CLOEXEC, 0644);
    if (fd == -1) return false;
    ssize_t n = write(fd, content, strlen(content));
    close(fd);
    return (n == (ssize_t)strlen(content));
}

static int build_str(char *dest, size_t dest_size, ...) {
    va_list args;
    const char *segment;
    char *p = dest;
    size_t remaining = dest_size - 1;
    va_start(args, dest_size);
    while ((segment = va_arg(args, const char *)) != NULL) {
        size_t len = strlen(segment);
        if (len > remaining) {
            *p = '\0';
            va_end(args);
            return 0;
        }
        memcpy(p, segment, len);
        p += len;
        remaining -= len;
    }
    *p = '\0';
    va_end(args);
    return 1;
}

static bool set_base_cpuset(const char* name) {
    if (!name || !*name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return false;
    for (const unsigned char* p = (const unsigned char*)name; *p; p++) {
        if (!isalnum(*p) && *p != '_' && *p != '-' && *p != '.') return false;
    }
    int len = snprintf(base_cpuset, sizeof(base_cpuset), "%s/%s", CPUSET_ROOT, name);
    return len > 0 && (size_t)len < sizeof(base_cpuset);
}

/* The separate lock survives atomic replacement of the configuration file. */
static int acquire_instance_lock(const char* config_file, int* legacy_lock, int* old_lock) {
    *legacy_lock = -1;
    *old_lock = -1;
    char canonical[PATH_MAX];
    if (!realpath(config_file, canonical)) {
        if (errno != ENOENT) return -1;
        char parent[PATH_MAX];
        const char* slash = strrchr(config_file, '/');
        const char* name = slash ? slash + 1 : config_file;
        size_t parent_len = slash ? (size_t)(slash - config_file) : 0;
        if (!*name || parent_len >= sizeof(parent)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        if (slash && parent_len > 0) {
            memcpy(parent, config_file, parent_len);
            parent[parent_len] = '\0';
        } else {
            strcpy(parent, slash ? "/" : ".");
        }
        char resolved_parent[PATH_MAX];
        if (!realpath(parent, resolved_parent)) return -1;
        if (!build_str(canonical, sizeof(canonical), resolved_parent, "/", name, NULL)) {
            errno = ENAMETOOLONG;
            return -1;
        }
    }
    char* slash = strrchr(canonical, '/');
    const char* name = slash + 1;
    char parent[PATH_MAX], lock_name[PATH_MAX], legacy_name[PATH_MAX];
    size_t parent_len = (size_t)(slash - canonical);
    memcpy(parent, canonical, parent_len);
    parent[parent_len] = '\0';
    if (!parent_len) strcpy(parent, "/");
    if (!build_str(lock_name, sizeof(lock_name), "config.", name, ".lock", NULL) ||
        !build_str(legacy_name, sizeof(legacy_name), "legacy.config.", name, ".lock", NULL)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int parent_fd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (parent_fd == -1) return -1;
    int run_fd = -1, fd = -1, legacy_fd = -1, old_fd = -1;
    bool created_run = mkdirat(parent_fd, "run", 0700) == 0;
    if (!created_run && errno != EEXIST) goto fail;
    run_fd = openat(parent_fd, "run", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (run_fd == -1) goto fail;
    struct stat run_st;
    if (fstat(run_fd, &run_st) == -1) goto fail;
    if (run_st.st_uid != geteuid() || (run_st.st_mode & 0077) != 0) {
        errno = EACCES;
        goto fail;
    }
    if (created_run && fchmod(run_fd, 0700) == -1) goto fail;
    fd = openat(run_fd, lock_name, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd == -1 || flock(fd, LOCK_EX | LOCK_NB) == -1) goto fail;

    /* Preserve and lock existing inodes while moving old layouts into run/. */
    legacy_fd = openat(run_fd, legacy_name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (legacy_fd == -1 && errno != ENOENT) goto fail;
    if (legacy_fd != -1 && flock(legacy_fd, LOCK_EX | LOCK_NB) == -1) goto fail;
    char old_name[PATH_MAX];
    if (!build_str(old_name, sizeof(old_name), name, ".lock", NULL)) {
        errno = ENAMETOOLONG;
        goto fail;
    }
    old_fd = openat(parent_fd, old_name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (old_fd == -1 && errno != ENOENT) goto fail;
    if (old_fd != -1) {
        struct stat old_st, legacy_st;
        if (fstat(old_fd, &old_st) == -1) goto fail;
        bool same_inode = legacy_fd != -1 && fstat(legacy_fd, &legacy_st) == 0 &&
                          old_st.st_dev == legacy_st.st_dev && old_st.st_ino == legacy_st.st_ino;
        if (!same_inode && flock(old_fd, LOCK_EX | LOCK_NB) == -1) goto fail;
        if (renameat(parent_fd, old_name, run_fd, legacy_name) == -1) goto fail;
    }
    close(run_fd);
    close(parent_fd);
    *legacy_lock = legacy_fd;
    *old_lock = old_fd;
    return fd;
fail:
    {
        int saved_errno = errno;
        if (old_fd != -1) close(old_fd);
        if (legacy_fd != -1) close(legacy_fd);
        if (fd != -1) close(fd);
        if (run_fd != -1) close(run_fd);
        close(parent_fd);
        errno = saved_errno;
        return -1;
    }
}

static bool parse_cpu_ranges(const char* spec, cpu_set_t* set, const cpu_set_t* present) {
    if (!spec) return false;
    const char* s = spec;
    bool parsed = false;

    while (true) {
        while (isspace((unsigned char)*s)) s++;
        if (!isdigit((unsigned char)*s)) return false;

        errno = 0;
        char* end;
        unsigned long a = strtoul(s, &end, 10);
        if (errno == ERANGE || end == s) return false;
        s = end;
        while (isspace((unsigned char)*s)) s++;

        unsigned long b = a;
        if (*s == '-') {
            s++;
            while (isspace((unsigned char)*s)) s++;
            if (!isdigit((unsigned char)*s)) return false;

            errno = 0;
            b = strtoul(s, &end, 10);
            if (errno == ERANGE || end == s) return false;
            s = end;
            while (isspace((unsigned char)*s)) s++;
        }

        if (a > b) { unsigned long t = a; a = b; b = t; }
        for (unsigned long i = a; i <= b && i < CPU_SETSIZE; i++) {
            if (present && !CPU_ISSET(i, present)) continue;
            CPU_SET(i, set);
        }
        parsed = true;

        if (!*s) break;
        if (*s != ',') return false;
        s++;
    }

    return parsed;
}

static bool parse_cpu_list(const char* spec, cpu_set_t* set, const cpu_set_t* present) {
    const char* s = spec;
    bool parsed = false;

    while (s && *s) {
        while (isspace((unsigned char)*s) || *s == ',') s++;
        if (!*s) break;
        if (!isdigit((unsigned char)*s)) return false;

        errno = 0;
        char* end = NULL;
        unsigned long first = strtoul(s, &end, 10);
        if (errno == ERANGE || end == s) return false;
        unsigned long last = first;
        s = end;

        if (*s == '-') {
            s++;
            if (!isdigit((unsigned char)*s)) return false;
            errno = 0;
            last = strtoul(s, &end, 10);
            if (errno == ERANGE || end == s) return false;
            s = end;
        }
        if (*s && !isspace((unsigned char)*s) && *s != ',') return false;
        if (first > last) {
            unsigned long tmp = first;
            first = last;
            last = tmp;
        }
        for (unsigned long cpu = first; cpu <= last && cpu < CPU_SETSIZE; cpu++) {
            if (!present || CPU_ISSET(cpu, present)) CPU_SET(cpu, set);
        }
        parsed = true;
    }
    return parsed;
}

static bool parse_cpu_spec(const char* spec, cpu_set_t* set, const CpuTopology* topo) {
    if (!spec || !*spec) return false;
    char* copy = strdup(spec);
    if (!copy) return false;

    bool parsed = false;
    char* cursor = copy;
    char* part;
    while ((part = strsep(&cursor, ",")) != NULL) {
        part = strtrim(part);
        if (!*part) {
            free(copy);
            return false;
        }

        const cpu_set_t* semantic = NULL;
        if (strcmp(part, "e-core") == 0) semantic = &topo->e_core;
        else if (strcmp(part, "p-core") == 0) semantic = &topo->p_core;
        else if (strcmp(part, "hp-core") == 0) semantic = &topo->hp_core;
        else if (strcmp(part, "all-core") == 0) semantic = &topo->present_cpus;

        if (semantic) {
            CPU_OR(set, set, semantic);
        } else {
            cpu_set_t numeric;
            CPU_ZERO(&numeric);
            if (!parse_cpu_ranges(part, &numeric, &topo->present_cpus)) {
                free(copy);
                return false;
            }
            CPU_OR(set, set, &numeric);
        }
        parsed = true;
    }
    free(copy);
    return parsed;
}

static char* cpu_set_to_str(const cpu_set_t *set) {
    size_t buf_size = 8 * CPU_SETSIZE;
    char *buf = malloc(buf_size);
    if (!buf) return NULL;
    int start = -1, end = -1;
    char *p = buf;
    size_t remain = buf_size - 1;
    bool first = true;

    for (int i = 0; i < CPU_SETSIZE; i++) {
        if (CPU_ISSET(i, set)) {
            if (start == -1) {
                start = end = i;
            } else if (i == end + 1) {
                end = i;
            } else {
                int needed;
                if (start == end) {
                    needed = snprintf(p, remain + 1, "%s%d", first ? "" : ",", start);
                } else {
                    needed = snprintf(p, remain + 1, "%s%d-%d", first ? "" : ",", start, end);
                }
                if (needed < 0 || (size_t)needed > remain) {
                    free(buf);
                    return NULL;
                }
                p += needed;
                remain -= needed;
                start = end = i;
                first = false;
            }
        }
    }
    if (start != -1) {
        int needed;
        if (start == end) {
            needed = snprintf(p, remain + 1, "%s%d", first ? "" : ",", start);
        } else {
            needed = snprintf(p, remain + 1, "%s%d-%d", first ? "" : ",", start, end);
        }
        if (needed < 0 || (size_t)needed > remain) {
            free(buf);
            return NULL;
        }
        p += needed;
    }
    *p = '\0';
    return buf;
}

static bool create_cpuset_dir(const char *path, const char *cpus, const char *mems) {
    if (mkdir(path, 0755) != 0 && errno != EEXIST) return false;
    if (chmod(path, 0755) != 0) return false;
    if (chown(path, 0, 0) != 0) return false;

    char cpus_path[256];
    build_str(cpus_path, sizeof(cpus_path), path, "/cpus", NULL);
    if (!write_file(AT_FDCWD, cpus_path, cpus, O_WRONLY | O_CREAT | O_TRUNC)) return false;

    char mems_path[256];
    build_str(mems_path, sizeof(mems_path), path, "/mems", NULL);
    return write_file(AT_FDCWD, mems_path, mems, O_WRONLY | O_CREAT | O_TRUNC);
}

static bool ensure_cpuset_dir(const cpu_set_t* cpus, const CpuTopology* topo,
                              char* dir_name, size_t dir_name_size) {
    if (!topo->cpuset_enabled) {
        dir_name[0] = '\0';
        return true;
    }

    char* name = cpu_set_to_str(cpus);
    if (!name) return false;
    char path[BASE_CPUSET_MAX + 32];
    bool ok = build_str(path, sizeof(path), topo->base_path, "/", name, NULL) &&
              build_str(dir_name, dir_name_size, name, NULL) &&
              create_cpuset_dir(path, name, topo->mems_str);
    if (!ok) dir_name[0] = '\0';
    free(name);
    return ok;
}

typedef struct {
    unsigned long long max_freq;
    cpu_set_t cpus;
} CpuFreqGroup;

static int cpu_freq_group_cmp(const void* lhs, const void* rhs) {
    const CpuFreqGroup* a = lhs;
    const CpuFreqGroup* b = rhs;
    return (a->max_freq > b->max_freq) - (a->max_freq < b->max_freq);
}

static void detect_core_types(CpuTopology* topo) {
    DIR* dir = opendir("/sys/devices/system/cpu/cpufreq");
    if (!dir) return;

    CpuFreqGroup* groups = NULL;
    size_t groups_cnt = 0;
    int root_fd = dirfd(dir);
    struct dirent* entry;
    while ((entry = readdir(dir))) {
        if (strncmp(entry->d_name, "policy", 6) != 0) continue;
        int policy_fd = openat(root_fd, entry->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (policy_fd == -1) continue;

        char freq_buf[32] = {0};
        char cpus_buf[256] = {0};
        bool ok = read_file(policy_fd, "cpuinfo_max_freq", freq_buf, sizeof(freq_buf)) &&
                  read_file(policy_fd, "related_cpus", cpus_buf, sizeof(cpus_buf));
        close(policy_fd);
        if (!ok) continue;

        char* freq_end = NULL;
        errno = 0;
        unsigned long long freq = strtoull(strtrim(freq_buf), &freq_end, 10);
        if (errno == ERANGE || freq == 0 || !freq_end || *strtrim(freq_end)) continue;

        cpu_set_t policy_cpus;
        CPU_ZERO(&policy_cpus);
        if (!parse_cpu_list(cpus_buf, &policy_cpus, &topo->present_cpus) ||
            CPU_COUNT(&policy_cpus) == 0) continue;

        size_t group_idx = groups_cnt;
        for (size_t i = 0; i < groups_cnt; i++) {
            if (groups[i].max_freq == freq) {
                group_idx = i;
                break;
            }
        }
        if (group_idx == groups_cnt) {
            CpuFreqGroup* resized = realloc(groups, (groups_cnt + 1) * sizeof(*groups));
            if (!resized) break;
            groups = resized;
            groups[group_idx].max_freq = freq;
            CPU_ZERO(&groups[group_idx].cpus);
            groups_cnt++;
        }
        CPU_OR(&groups[group_idx].cpus, &groups[group_idx].cpus, &policy_cpus);
    }
    closedir(dir);

    if (groups_cnt > 1) qsort(groups, groups_cnt, sizeof(*groups), cpu_freq_group_cmp);
    for (size_t i = 0; i < groups_cnt; i++) {
        cpu_set_t* target = i == 0 ? &topo->e_core :
                            i == groups_cnt - 1 ? &topo->hp_core : &topo->p_core;
        CPU_OR(target, target, &groups[i].cpus);
    }
    free(groups);
}

static CpuTopology init_cpu_topo(void) {
    CpuTopology topo = { .cpuset_enabled = false, .base_cpuset_fd = -1 };
    build_str(topo.base_path, sizeof(topo.base_path), base_cpuset, NULL);
    CPU_ZERO(&topo.present_cpus);
    CPU_ZERO(&topo.e_core);
    CPU_ZERO(&topo.p_core);
    CPU_ZERO(&topo.hp_core);

    if (read_file(AT_FDCWD, "/sys/devices/system/cpu/present", topo.present_str, sizeof(topo.present_str))) {
        strtrim(topo.present_str);
    }
    parse_cpu_ranges(topo.present_str, &topo.present_cpus, NULL);
    detect_core_types(&topo);

    if (access("/dev/cpuset", F_OK) != 0) return topo;

    if (!read_file(AT_FDCWD, "/dev/cpuset/mems", topo.mems_str, sizeof(topo.mems_str))) {
        build_str(topo.mems_str, sizeof(topo.mems_str), "0", NULL);
    } else {
        strtrim(topo.mems_str);
        if (!topo.mems_str[0]) {
            build_str(topo.mems_str, sizeof(topo.mems_str), "0", NULL);
        }
    }

    if (create_cpuset_dir(base_cpuset, topo.present_str, topo.mems_str)) {
        topo.base_cpuset_fd = open(base_cpuset, O_RDONLY | O_DIRECTORY);
        if (topo.base_cpuset_fd != -1) topo.cpuset_enabled = true;
    }

    return topo;
}

typedef enum {
    RULE_ADD_ADDED,
    RULE_ADD_INVALID,
    RULE_ADD_NO_MEMORY
} RuleAddResult;

static uint32_t calculate_pattern_priority(const char* pattern) {
    if (!pattern || !*pattern) return 0;

    uint32_t literal_count = 0;
    bool has_range = false;
    bool has_question = false;
    bool has_star = false;
    for (const unsigned char* cursor = (const unsigned char*)pattern; *cursor; cursor++) {
        if (*cursor == '[') has_range = true;
        else if (*cursor == '?') has_question = true;
        else if (*cursor == '*') has_star = true;
        else literal_count++;
    }

    uint32_t pattern_class = !has_range && !has_question && !has_star ? 4U :
                             has_range ? 3U : has_question ? 2U : 1U;
    return (pattern_class << 16) | literal_count;
}

static bool pattern_has_wildcards(const char* pattern) {
    return pattern && strpbrk(pattern, "*?[") != NULL;
}

static bool rule_is_more_specific(const AffinityRule* candidate,
                                  const AffinityRule* selected,
                                  bool compare_thread) {
    if (!selected) return true;
    if (compare_thread && candidate->thread_priority != selected->thread_priority) {
        return candidate->thread_priority > selected->thread_priority;
    }
    if (candidate->package_priority != selected->package_priority) {
        return candidate->package_priority > selected->package_priority;
    }
    return candidate->config_order < selected->config_order;
}

static int thread_rule_priority_cmp(const void* lhs, const void* rhs) {
    const AffinityRule* a = *(const AffinityRule* const*)lhs;
    const AffinityRule* b = *(const AffinityRule* const*)rhs;
    if (rule_is_more_specific(a, b, true)) return -1;
    if (rule_is_more_specific(b, a, true)) return 1;
    return 0;
}

static const AffinityRule* match_thread_rule(const ProcessInfo* proc,
                                            const char* thread_name) {
    for (size_t i = 0; i < proc->num_thread_rules; i++) {
        const AffinityRule* rule = proc->thread_rules[i];
        bool matches = rule->thread_is_pattern ?
            fnmatch(rule->thread, thread_name, FNM_NOESCAPE) == 0 :
            strcmp(rule->thread, thread_name) == 0;
        if (matches) return rule;
    }
    return NULL;
}

static RuleAddResult add_rule(AffinityRule** rules, size_t* rules_cnt,
                              size_t* rules_capacity,
                              const CpuTopology* topo, const char* pkg,
                              const char* thread, const char* cpus_spec,
                              uint64_t delay_ms) {
    if (!*pkg || strlen(pkg) >= MAX_PKG_LEN || strlen(thread) >= MAX_THREAD_LEN) {
        return RULE_ADD_INVALID;
    }

    cpu_set_t set;
    CPU_ZERO(&set);
    if (!parse_cpu_spec(cpus_spec, &set, topo) || CPU_COUNT(&set) == 0) {
        return RULE_ADD_INVALID;
    }

    AffinityRule rule = {0};
    if (!build_str(rule.pkg, sizeof(rule.pkg), pkg, NULL) ||
        !build_str(rule.thread, sizeof(rule.thread), thread, NULL)) {
        return RULE_ADD_INVALID;
    }

    if (topo->cpuset_enabled) {
        for (size_t i = 0; i < *rules_cnt; i++) {
            if ((*rules)[i].cpuset_dir[0] && CPU_EQUAL(&(*rules)[i].cpus, &set)) {
                build_str(rule.cpuset_dir, sizeof(rule.cpuset_dir), (*rules)[i].cpuset_dir, NULL);
                break;
            }
        }
        if (!rule.cpuset_dir[0]) ensure_cpuset_dir(&set, topo, rule.cpuset_dir, sizeof(rule.cpuset_dir));
    }

    rule.cpus = set;
    rule.delay_ms = delay_ms;
    rule.package_priority = calculate_pattern_priority(rule.pkg);
    rule.thread_priority = calculate_pattern_priority(rule.thread);
    rule.package_is_pattern = pattern_has_wildcards(rule.pkg);
    rule.thread_is_pattern = pattern_has_wildcards(rule.thread);
    rule.config_order = *rules_cnt;

    if (*rules_cnt >= *rules_capacity) {
        size_t new_capacity = *rules_capacity ? *rules_capacity : INITIAL_RULE_CAPACITY;
        if (*rules_capacity) {
            if (*rules_capacity > SIZE_MAX / 2) return RULE_ADD_NO_MEMORY;
            new_capacity = *rules_capacity * 2;
        }
        if (new_capacity > SIZE_MAX / sizeof(**rules)) return RULE_ADD_NO_MEMORY;
        AffinityRule* resized = realloc(*rules, new_capacity * sizeof(**rules));
        if (!resized) return RULE_ADD_NO_MEMORY;
        *rules = resized;
        *rules_capacity = new_capacity;
    }
    memcpy(&(*rules)[*rules_cnt], &rule, sizeof(AffinityRule));
    (*rules_cnt)++;
    return RULE_ADD_ADDED;
}

static uint64_t hash_package_name(const char* package_name) {
    uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char* cursor = (const unsigned char*)package_name;
         *cursor; cursor++) {
        hash ^= *cursor;
        hash *= 1099511628211ULL;
    }
    return hash;
}

static bool build_package_index(AffinityRule* rules, size_t rules_cnt,
                                ExactPackageRules** out_exact_entries, size_t* out_exact_capacity,
                                ExactPackageRules** out_wildcard_entries,
                                size_t* out_wildcard_count, size_t* out_package_count) {
    size_t exact_rule_count = 0;
    size_t wildcard_rule_count = 0;
    for (size_t i = 0; i < rules_cnt; i++) {
        if (rules[i].package_is_pattern) wildcard_rule_count++;
        else exact_rule_count++;
    }

    size_t exact_capacity = 0;
    ExactPackageRules* exact_entries = NULL;
    if (exact_rule_count > 0) {
        if (exact_rule_count > SIZE_MAX / 2) return false;
        size_t required_capacity = exact_rule_count * 2;
        exact_capacity = 16;
        while (exact_capacity < required_capacity) {
            if (exact_capacity > SIZE_MAX / 2) return false;
            exact_capacity *= 2;
        }
        if (exact_capacity > SIZE_MAX / sizeof(*exact_entries)) return false;
        exact_entries = calloc(exact_capacity, sizeof(*exact_entries));
        if (!exact_entries) return false;
    }

    ExactPackageRules* wildcard_entries = NULL;
    if (wildcard_rule_count > 0) {
        if (wildcard_rule_count > SIZE_MAX / sizeof(*wildcard_entries)) {
            free(exact_entries);
            return false;
        }
        wildcard_entries = calloc(wildcard_rule_count, sizeof(*wildcard_entries));
        if (!wildcard_entries) {
            free(exact_entries);
            return false;
        }
    }

    size_t wildcard_count = 0, package_count = 0;
    for (size_t i = 0; i < rules_cnt; i++) {
        AffinityRule* rule = &rules[i];
        rule->next_package_rule = NULL;
        ExactPackageRules* entry;
        if (rule->package_is_pattern) {
            size_t j = 0;
            while (j < wildcard_count &&
                   strcmp(wildcard_entries[j].first_rule->pkg, rule->pkg) != 0) {
                j++;
            }
            entry = &wildcard_entries[j];
            if (j == wildcard_count) wildcard_count++;
        } else {
            size_t slot = (size_t)hash_package_name(rule->pkg) & (exact_capacity - 1);
            while (exact_entries[slot].first_rule &&
                   strcmp(exact_entries[slot].first_rule->pkg, rule->pkg) != 0) {
                slot = (slot + 1) & (exact_capacity - 1);
            }
            entry = &exact_entries[slot];
        }
        rule->first_for_package = entry->first_rule == NULL;
        if (rule->first_for_package) {
            entry->first_rule = rule;
            package_count++;
        } else entry->last_rule->next_package_rule = rule;
        entry->last_rule = rule;
    }

    *out_exact_entries = exact_entries;
    *out_exact_capacity = exact_capacity;
    *out_wildcard_entries = wildcard_entries;
    *out_wildcard_count = wildcard_count;
    *out_package_count = package_count;
    return true;
}

static const ExactPackageRules* find_exact_package_rules(const AppConfig* cfg,
                                                       const char* package_name) {
    if (cfg->exact_pkg_capacity > 0) {
        size_t slot = (size_t)hash_package_name(package_name) &
                      (cfg->exact_pkg_capacity - 1);
        while (cfg->exact_pkg_entries[slot].first_rule) {
            if (strcmp(cfg->exact_pkg_entries[slot].first_rule->pkg, package_name) == 0) {
                return &cfg->exact_pkg_entries[slot];
            }
            slot = (slot + 1) & (cfg->exact_pkg_capacity - 1);
        }
    }
    return NULL;
}

static bool collect_package_rule_chain(ProcessInfo* proc,
                                       const ExactPackageRules* entry,
                                       const AffinityRule** base_rule,
                                       const CpuTopology* topo) {
    for (AffinityRule* rule = entry->first_rule; rule; rule = rule->next_package_rule) {
        if (topo->cpuset_enabled && !rule->cpuset_dir[0]) {
            ensure_cpuset_dir(&rule->cpus, topo, rule->cpuset_dir, sizeof(rule->cpuset_dir));
        }
        if (!rule->thread[0]) {
            if (rule_is_more_specific(rule, *base_rule, false)) *base_rule = rule;
            continue;
        }
        if (proc->num_thread_rules >= proc->thread_rules_cap) {
            size_t new_cap = proc->thread_rules_cap ? proc->thread_rules_cap * 2 : 8;
            if (new_cap < proc->thread_rules_cap ||
                new_cap > SIZE_MAX / sizeof(*proc->thread_rules)) return false;
            AffinityRule** resized = realloc(proc->thread_rules,
                                             new_cap * sizeof(*resized));
            if (!resized) return false;
            proc->thread_rules = resized;
            proc->thread_rules_cap = new_cap;
        }
        proc->thread_rules[proc->num_thread_rules++] = rule;
    }
    return true;
}

static bool collect_package_rules(const AppConfig* cfg, ProcessInfo* proc, const char* name,
                                  const AffinityRule** base_rule) {
    proc->num_thread_rules = 0;
    *base_rule = NULL;
    const ExactPackageRules* exact = find_exact_package_rules(cfg, name);
    if (exact && !collect_package_rule_chain(proc, exact, base_rule, &cfg->topo)) return false;
    for (size_t i = 0; i < cfg->num_wildcard_pkgs; i++) {
        const ExactPackageRules* entry = &cfg->wildcard_pkg_entries[i];
        if (fnmatch(entry->first_rule->pkg, name, FNM_NOESCAPE) == 0 &&
            !collect_package_rule_chain(proc, entry, base_rule, &cfg->topo)) return false;
    }
    if (proc->num_thread_rules > 1) {
        qsort(proc->thread_rules, proc->num_thread_rules,
              sizeof(*proc->thread_rules), thread_rule_priority_cmp);
    }
    return true;
}

static bool comment_or_empty(char* text) {
    text = strtrim(text);
    return !*text || *text == '#' || (text[0] == '/' && text[1] == '/');
}

static void strip_cpu_comment(char* cpus) {
    char* comment = strchr(cpus, '#');
    char* slash_comment = strstr(cpus, "//");
    if (!comment || (slash_comment && slash_comment < comment)) comment = slash_comment;
    if (comment) *comment = '\0';
}

static bool parse_delay_suffix(char* suffix, uint64_t* delay_ms) {
    suffix = strtrim(suffix);
    *delay_ms = 0;
    if (!*suffix) return true;
    if (*suffix != ':') return false;
    char* delay = strtrim(suffix + 1);
    if (!isdigit((unsigned char)*delay)) return false;
    errno = 0;
    char* end = NULL;
    unsigned long long units = strtoull(delay, &end, 10);
    end = strtrim(end);
    if (errno == ERANGE || *end || units > UINT64_MAX / DELAY_UNIT_MS) return false;
    *delay_ms = (uint64_t)units * DELAY_UNIT_MS;
    return true;
}

static void config_warning(const char* config_file, size_t line_number,
                            size_t* fail_cnt, const char* reason) {
    (*fail_cnt)++;
    /* Bound diagnostics for a malformed file; the final summary includes all errors. */
    if (*fail_cnt <= 20) {
        fprintf(stderr, "%s:%zu: %s\n", config_file, line_number, reason);
    }
}

static bool append_rule(AffinityRule** rules, size_t* rules_cnt, size_t* rules_capacity,
                        const CpuTopology* topo,
                        char* pkg, char* thread, char* cpus, char* delay_suffix,
                        size_t* fail_cnt, const char* config_file, size_t line_number) {
    strip_cpu_comment(cpus);
    uint64_t delay_ms = 0;
    if (!parse_delay_suffix(delay_suffix, &delay_ms)) {
        config_warning(config_file, line_number, fail_cnt, "延迟必须是非负整数，单位为 100 ms");
        return true;
    }
    RuleAddResult result = add_rule(rules, rules_cnt, rules_capacity, topo, strtrim(pkg),
                                    strtrim(thread), strtrim(cpus), delay_ms);
    if (result == RULE_ADD_NO_MEMORY) return false;
    if (result == RULE_ADD_INVALID) {
        config_warning(config_file, line_number, fail_cnt, "包名、线程名或 CPU 范围无效，或规则过长");
    }
    return true;
}

static AppConfig* load_config(const char* config_file, const CpuTopology* topo,
                              const struct stat* previous) {
    struct stat st;
    if (stat(config_file, &st) || !S_ISREG(st.st_mode)) return NULL;
    /* Atomic replacements can preserve the timestamp but change the inode. */
    if (previous && previous->st_dev == st.st_dev && previous->st_ino == st.st_ino &&
        previous->st_size == st.st_size &&
        previous->st_mtim.tv_sec == st.st_mtim.tv_sec && previous->st_mtim.tv_nsec == st.st_mtim.tv_nsec &&
        previous->st_ctim.tv_sec == st.st_ctim.tv_sec && previous->st_ctim.tv_nsec == st.st_ctim.tv_nsec)
        return NULL;
    AppConfig* cfg = calloc(1, sizeof(AppConfig));
    if (!cfg) return NULL;
    cfg->ref_count = 1;
    cfg->topo = *topo;
    cfg->instance_lock_fd = -1;
    cfg->legacy_lock_fd = -1;
    cfg->old_lock_fd = -1;
    build_str(cfg->config_file, sizeof(cfg->config_file), config_file, NULL);

    int fd = open(config_file, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    FILE* fp = NULL;
    if (fd != -1 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) fp = fdopen(fd, "r");
    if (!fp) {
        if (fd != -1) close(fd);
        free(cfg);
        return NULL;
    }

    size_t rules_capacity = INITIAL_RULE_CAPACITY;
    AffinityRule* new_rules = malloc(rules_capacity * sizeof(*new_rules));
    if (!new_rules) {
        fclose(fp);
        free(cfg);
        return NULL;
    }
    ExactPackageRules* exact_pkg_entries = NULL;
    size_t exact_pkg_capacity = 0;
    ExactPackageRules* wildcard_pkg_entries = NULL;
    size_t wildcard_pkg_count = 0;
    size_t rules_cnt = 0, fail_cnt = 0;
    size_t line_number = 0, block_line = 0;
    char line[256];
    char block_pkg[MAX_PKG_LEN] = {0};
    char pending_pkg[MAX_PKG_LEN] = {0};
    size_t pending_line = 0;
    bool in_block = false;

    while (fgets(line, sizeof(line), fp)) {
        line_number++;
        if (!strchr(line, '\n') && !feof(fp)) {
            int ch = fgetc(fp);
            if (ch != EOF && ch != '\n') {
                while ((ch = fgetc(fp)) != EOF && ch != '\n') {}
                config_warning(config_file, line_number, &fail_cnt, "行过长，已跳过整行");
                continue;
            }
        }
        char* p = strtrim(line);
        if (!*p || *p == '#' || (p[0] == '/' && p[1] == '/')) continue;
        strip_cpu_comment(p);
        p = strtrim(p);
        if (!*p) continue;

        if (in_block) {
            char* close = strchr(p, '}');
            if (close) {
                *close = '\0';
                if (!comment_or_empty(close + 1)) {
                    config_warning(config_file, line_number, &fail_cnt, "块结束符后仅允许注释");
                }
            }

            char* content = strtrim(p);
            if (*content) {
                char* eq = strrchr(content, '=');
                if (!eq) {
                    config_warning(config_file, line_number, &fail_cnt, "线程规则缺少 =");
                } else {
                    *eq++ = '\0';
                    char* thread = strtrim(content);
                    char* delay_suffix = thread + strlen(thread);
                    char delay_text[32] = {0};
                    char* colon = strrchr(thread, ':');
                    if (colon && isdigit((unsigned char)colon[1])) {
                        if (!build_str(delay_text, sizeof(delay_text), ":", colon + 1, NULL)) {
                            config_warning(config_file, line_number, &fail_cnt, "延迟数值过长");
                            if (close) in_block = false;
                            continue;
                        }
                        *colon = '\0';
                        delay_suffix = delay_text;
                    }
                    if (!append_rule(&new_rules, &rules_cnt, &rules_capacity, &cfg->topo,
                                     block_pkg,
                                     thread, eq, delay_suffix, &fail_cnt, config_file, line_number)) goto error;
                }
            }
            if (close) {
                in_block = false;
                block_pkg[0] = '\0';
            }
            continue;
        }

        char* tail = p + strlen(p) - 1;
        bool opens_block = *tail == '{';
        if (opens_block) { *tail = '\0'; p = strtrim(p); }
        char* br = strchr(p, '{');
        char* eb = br ? strchr(br + 1, '}') : NULL;
        if (opens_block && !br) {
            char* prefix = strtrim(p);
            char* eq = strrchr(prefix, '=');
            if (eq) {
                *eq++ = '\0';
                if (!build_str(block_pkg, sizeof(block_pkg), strtrim(prefix), NULL)) {
                    config_warning(config_file, line_number, &fail_cnt, "包名过长");
                    continue;
                }
                if (*strtrim(eq) && !append_rule(&new_rules, &rules_cnt, &rules_capacity, &cfg->topo,
                                 block_pkg,
                                 "", eq, "", &fail_cnt, config_file, line_number)) goto error;
            } else if (!build_str(block_pkg, sizeof(block_pkg), prefix, NULL)) {
                config_warning(config_file, line_number, &fail_cnt, "包名过长");
                continue;
            }
            if (!*block_pkg && *pending_pkg) {
                strcpy(block_pkg, pending_pkg);
            } else if (*pending_pkg) {
                config_warning(config_file, pending_line, &fail_cnt, "包名后缺少块开始符 {");
            }
            pending_pkg[0] = '\0';
            if (!*block_pkg) {
                config_warning(config_file, line_number, &fail_cnt, "块规则缺少包名");
                continue;
            }
            in_block = true;
            block_line = line_number;
            continue;
        }

        char* eq = strrchr(p, '=');
        if (!br && !opens_block && strcmp(p, "}") && (!eq || !*strtrim(eq + 1))) {
            if (*pending_pkg) config_warning(config_file, pending_line, &fail_cnt, "包名后缺少块开始符 {");
            if (eq) *eq = '\0';
            if (!build_str(pending_pkg, sizeof(pending_pkg), strtrim(p), NULL) || !*pending_pkg) {
                pending_pkg[0] = '\0';
                config_warning(config_file, line_number, &fail_cnt, "块规则包名无效或过长");
            }
            pending_line = line_number;
            continue;
        }
        if (*pending_pkg) {
            config_warning(config_file, pending_line, &fail_cnt, "包名后缺少块开始符 {");
            pending_pkg[0] = '\0';
        }
        if (!eq) {
            config_warning(config_file, line_number, &fail_cnt, "规则缺少 =");
            continue;
        }
        *eq++ = '\0';
        char* pkg = strtrim(p);
        char* thread = "";
        char* delay_suffix = "";

        if (br && eb) {
            *br++ = '\0';
            *eb = '\0';
            pkg = strtrim(p);
            thread = strtrim(br);
            delay_suffix = strtrim(eb + 1);
            if (*delay_suffix && *delay_suffix != ':') {
                config_warning(config_file, line_number, &fail_cnt, "线程结束符后仅允许 :延迟");
                continue;
            }
        } else if (br || eb) {
            config_warning(config_file, line_number, &fail_cnt, "线程规则花括号不完整");
            continue;
        }

        if (!append_rule(&new_rules, &rules_cnt, &rules_capacity, &cfg->topo,
                         pkg, thread, eq,
                         delay_suffix, &fail_cnt, config_file, line_number)) goto error;
        if (opens_block && *pkg && strlen(pkg) < sizeof(block_pkg)) {
            strcpy(block_pkg, pkg);
            in_block = true;
            block_line = line_number;
        }
    }
    if (ferror(fp)) goto error;
    if (in_block) config_warning(config_file, block_line, &fail_cnt, "块规则缺少结束符 }");
    if (*pending_pkg) config_warning(config_file, pending_line, &fail_cnt, "包名后缺少块开始符 {");

    if (!build_package_index(new_rules, rules_cnt, &exact_pkg_entries,
                             &exact_pkg_capacity, &wildcard_pkg_entries,
                             &wildcard_pkg_count, &cfg->num_packages)) goto error;

    cfg->rules = new_rules;
    cfg->num_rules = rules_cnt;
    cfg->exact_pkg_entries = exact_pkg_entries;
    cfg->exact_pkg_capacity = exact_pkg_capacity;
    cfg->wildcard_pkg_entries = wildcard_pkg_entries;
    cfg->num_wildcard_pkgs = wildcard_pkg_count;
    cfg->file_stat = st;
    cfg->parse_failures = fail_cnt;
    if (topo->base_cpuset_fd != -1) {
        cfg->topo.base_cpuset_fd = fcntl(topo->base_cpuset_fd, F_DUPFD_CLOEXEC, 0);
        if (cfg->topo.base_cpuset_fd == -1) goto error;
    }

    fclose(fp);
    printf("配置文件解析完成，共加载 %zu 条规则\n", rules_cnt);
    if (fail_cnt > 0) {
        fprintf(stderr, "警告: %zu 条规则因格式、CPU 范围或长度无效被跳过\n", fail_cnt);
    }
    return cfg;

error:
    if (new_rules) free(new_rules);
    free(exact_pkg_entries);
    free(wildcard_pkg_entries);
    fclose(fp);
    free(cfg);
    return NULL;
}

static int pid_cmp(const void *a, const void *b) {
    const DetectedProcess *lhs = a, *rhs = b;
    return (lhs->pid > rhs->pid) - (lhs->pid < rhs->pid);
}

static uint64_t process_start_ticks(int pid_fd) {
    char buffer[4096];
    if (!read_file(pid_fd, "stat", buffer, sizeof(buffer))) return 0;
    char* field = strrchr(buffer, ')');
    if (!field || field[1] != ' ') return 0;
    field += 2;
    for (int number = 3; number < 22; number++) {
        field = strchr(field, ' ');
        if (!field) return 0;
        while (*field == ' ') field++;
    }
    return strtoull(field, NULL, 10);
}

static bool proc_collect(const AppConfig* cfg, ProcCache* cache, size_t* count) {
    DIR* proc_dir = opendir("/proc");
    if (!proc_dir) return false;
    int proc_fd = dirfd(proc_dir);
    *count = 0;

    /* Keep a single reusable PID index for both incremental scans and delay timers. */
    if (cache->num_procs > cache->previous_cap) {
        DetectedProcess* resized = realloc(cache->previous, cache->procs_cap * sizeof(*resized));
        if (!resized) {
            closedir(proc_dir);
            return false;
        }
        cache->previous = resized;
        cache->previous_cap = cache->procs_cap;
    }
    bool sorted = true;
    for (size_t i = 0; i < cache->num_procs; i++) {
        const ProcessInfo* proc = &cache->procs[i];
        DetectedProcess* prev = &cache->previous[i];
        prev->pid = proc->pid;
        strcpy(prev->pkg, proc->pkg);
        prev->detected_at_ms = proc->detected_at_ms;
        prev->start_ticks = proc->start_ticks;
        if (i && cache->previous[i - 1].pid > prev->pid) sorted = false;
    }
    if (!sorted) qsort(cache->previous, cache->num_procs, sizeof(*cache->previous), pid_cmp);

    DetectedProcess key = {0};
    struct dirent* ent;
    time_t current_time = time(NULL);
    uint64_t current_monotonic_ms = monotonic_ms();
    int current_proc_total = 0;
    while ((ent = readdir(proc_dir))) {
        char *end;
        long parsed_pid = strtol(ent->d_name, &end, 10);
        if (*end != '\0' || parsed_pid <= 0 || parsed_pid > INT_MAX) continue;
        pid_t pid = (pid_t)parsed_pid;
        current_proc_total++;

        key.pid = pid;
        const DetectedProcess* prev = cache->num_procs ?
            bsearch(&key, cache->previous, cache->num_procs, sizeof(*cache->previous), pid_cmp) : NULL;
        if (!cache->scan_all_proc && !prev) {
            struct stat statbuf;
            if (fstatat(proc_fd, ent->d_name, &statbuf, AT_SYMLINK_NOFOLLOW) != 0) continue;
            if (current_time - statbuf.st_mtime > 60) continue;
        }

        int pid_fd = openat(proc_fd, ent->d_name, O_RDONLY | O_DIRECTORY);
        if (pid_fd == -1) continue;

        char cmd[MAX_PKG_LEN] = {0};
        bool from_cmdline = read_file(pid_fd, "cmdline", cmd, sizeof(cmd));
        char* name = NULL;
        if (from_cmdline) {
            name = strrchr(cmd, '/');
            name = strtrim(name ? name + 1 : cmd);
        }
        if (!name || !*name) {
            if (!read_file(pid_fd, "comm", cmd, sizeof(cmd))) {
                close(pid_fd);
                continue;
            }
            name = strtrim(cmd);
        }
        if (!*name) {
            close(pid_fd);
            continue;
        }

        if (*count >= cache->procs_cap) {
            if (cache->procs_cap > SIZE_MAX / 2 / sizeof(ProcessInfo)) {
                close(pid_fd);
                continue;
            }
            size_t new_cap = cache->procs_cap ? cache->procs_cap * 2 : 16;
            ProcessInfo* new_procs = realloc(cache->procs, new_cap * sizeof(ProcessInfo));
            if (!new_procs) {
                close(pid_fd);
                continue;
            }
            memset(new_procs + cache->procs_cap, 0, (new_cap - cache->procs_cap) * sizeof(ProcessInfo));
            cache->procs = new_procs;
            cache->procs_cap = new_cap;
        }

        ProcessInfo* proc = &cache->procs[*count];

        const AffinityRule* base_rule = NULL;
        if (!collect_package_rules(cfg, proc, name, &base_rule) ||
            (!base_rule && proc->num_thread_rules == 0)) {
            close(pid_fd);
            continue;
        }

        proc->pid = pid;
        proc->start_ticks = process_start_ticks(pid_fd);
        build_str(proc->pkg, sizeof(proc->pkg), name, NULL);
        bool same_process = prev && prev->start_ticks == proc->start_ticks && !strcmp(prev->pkg, name);
        proc->detected_at_ms = same_process ? prev->detected_at_ms : current_monotonic_ms;
        proc->num_threads = 0;

        int task_fd = openat(pid_fd, "task", O_RDONLY | O_DIRECTORY);
        close(pid_fd);
        if (task_fd == -1) {
            continue;
        }

        DIR* task_dir = fdopendir(task_fd);
        if (!task_dir) {
            close(task_fd);
            continue;
        }

        if (!proc->threads) {
            size_t new_cap = 64;
            ThreadInfo* tmp = realloc(proc->threads, new_cap * sizeof(ThreadInfo));
            if (!tmp) {
                closedir(task_dir);
                continue;
            }
            proc->threads = tmp;
            proc->threads_cap = new_cap;
        }

        struct dirent* tent;
        while ((tent = readdir(task_dir))) {
            char *end2;
            long tid = strtol(tent->d_name, &end2, 10);
            if (*end2 != '\0')  continue;
            const AffinityRule* matched_rule = NULL;
            if (proc->num_thread_rules > 0) {
                char comm_path[64], tname[MAX_THREAD_LEN];
                if (!build_str(comm_path, sizeof(comm_path), tent->d_name, "/comm", NULL)) continue;
                if (!read_file(task_fd, comm_path, tname, sizeof(tname))) continue;
                matched_rule = match_thread_rule(proc, strtrim(tname));
            }

            if (proc->num_threads >= proc->threads_cap) {
                size_t new_cap = proc->threads_cap * 2;
                ThreadInfo* tmp = realloc(proc->threads, new_cap * sizeof(ThreadInfo));
                if (!tmp) continue;
                proc->threads = tmp;
                proc->threads_cap = new_cap;
            }

            ThreadInfo* ti = &proc->threads[proc->num_threads];
            ti->tid = tid;
            ti->rule = matched_rule ? matched_rule : base_rule;
            ti->bind_after_ms = delay_deadline(proc->detected_at_ms, ti->rule ? ti->rule->delay_ms : 0);
            proc->num_threads++;
        }

        closedir(task_dir);

        if (proc->num_threads > 0 && proc->threads_cap > 64 &&
            proc->threads_cap > proc->num_threads * 2) {
            size_t new_cap = proc->num_threads + proc->num_threads / 2;
            if (new_cap < 64) new_cap = 64;
            ThreadInfo* tmp = realloc(proc->threads, new_cap * sizeof(ThreadInfo));
            if (tmp) {
                proc->threads = tmp;
                proc->threads_cap = new_cap;
            }
        }

        (*count)++;
    }
    closedir(proc_dir);
    cache->scan_all_proc = current_proc_total > cache->last_proc_total;
    cache->last_proc_total = current_proc_total;
    return true;
}

static void update_cache(ProcCache* cache, const AppConfig* cfg, bool force_reload) {
    if (cfg->num_rules == 0) {
        cache->num_procs = 0;
        return;
    }
    /* A stable global thread count does not mean app threads are unchanged. */
    if (force_reload) cache->scan_all_proc = true;
    size_t new_count = 0;
    if (!proc_collect(cfg, cache, &new_count)) {
        /* A previous configuration's rule pointers cannot be reused after a reload. */
        if (force_reload) cache->num_procs = 0;
        return;
    }

    cache->num_procs = new_count;
}

static bool restore_thread_affinity(pid_t tid, const CpuTopology* topo) {
    bool cpuset_restored = true;
    if (topo->cpuset_enabled && topo->base_cpuset_fd != -1) {
        char tid_str[32];
        snprintf(tid_str, sizeof(tid_str), "%d\n", tid);
        cpuset_restored = write_file(topo->base_cpuset_fd, "tasks", tid_str,
                                     O_WRONLY | O_APPEND);
    }

    if (sched_setaffinity(tid, sizeof(topo->present_cpus), &topo->present_cpus) == 0) {
        return cpuset_restored;
    }
    return errno == ESRCH;
}

static bool restore_cached_affinity(const ProcCache* cache, const CpuTopology* topo) {
    bool restored = true;
    for (size_t i = 0; i < cache->num_procs; i++) {
        const ProcessInfo* proc = &cache->procs[i];
        char task_path[64];
        int path_len = snprintf(task_path, sizeof(task_path), "/proc/%d/task", proc->pid);
        if (path_len < 0 || (size_t)path_len >= sizeof(task_path)) {
            restored = false;
            continue;
        }

        DIR* task_dir = opendir(task_path);
        if (!task_dir) {
            if (errno != ENOENT && errno != ESRCH) restored = false;
            continue;
        }

        char process_path[64];
        snprintf(process_path, sizeof(process_path), "/proc/%d", proc->pid);
        int process_fd = open(process_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        uint64_t start_ticks = process_fd == -1 ? 0 : process_start_ticks(process_fd);
        if (process_fd != -1) close(process_fd);
        if (proc->start_ticks && start_ticks != proc->start_ticks) {
            closedir(task_dir);
            continue;
        }

        while (true) {
            errno = 0;
            struct dirent* entry = readdir(task_dir);
            if (!entry) {
                if (errno != 0) restored = false;
                break;
            }
            char* end;
            long tid = strtol(entry->d_name, &end, 10);
            if (*end != '\0') continue;
            if (!restore_thread_affinity((pid_t)tid, topo)) restored = false;
        }
        closedir(task_dir);
    }
    return restored;
}

static int open_rule_cpuset(const AffinityRule* rule, const CpuTopology* topo) {
    if (rule->cpuset_dir[0]) {
        int fd = openat(topo->base_cpuset_fd, rule->cpuset_dir,
                        O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd != -1) return fd;
    }
    char dir[sizeof(rule->cpuset_dir)];
    if (!ensure_cpuset_dir(&rule->cpus, topo, dir, sizeof(dir))) return -1;
    return openat(topo->base_cpuset_fd, dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

static uint64_t apply_affinity(ProcCache* cache, const CpuTopology* topo, uint64_t now_ms) {
    uint64_t next_delayed_bind_ms = UINT64_MAX;
    for (size_t i = 0; i < cache->num_procs; i++) {
        ProcessInfo* proc = &cache->procs[i];
        for (size_t j = 0; j < proc->num_threads; j++) {
            ThreadInfo* ti = &proc->threads[j];
            if (ti->bind_after_ms > now_ms) {
                if (ti->bind_after_ms < next_delayed_bind_ms) {
                    next_delayed_bind_ms = ti->bind_after_ms;
                }
                continue;
            }
            const cpu_set_t* target_cpus = ti->rule ? &ti->rule->cpus : &topo->present_cpus;
            cpu_set_t current_cpus;
            bool affinity_matches = false;
            if (sched_getaffinity(ti->tid, sizeof(current_cpus), &current_cpus) == 0) {
                affinity_matches = CPU_EQUAL(target_cpus, &current_cpus);
            } else if (errno == ESRCH) {
                continue;
            }

            if (affinity_matches) continue;

            if (topo->cpuset_enabled && topo->base_cpuset_fd != -1) {
                char tid_str[32];
                snprintf(tid_str, sizeof(tid_str), "%d\n", ti->tid);
                if (!ti->rule) {
                    write_file(topo->base_cpuset_fd, "tasks", tid_str, O_WRONLY | O_APPEND);
                } else {
                    int fd = open_rule_cpuset(ti->rule, topo);
                    if (fd != -1) {
                        write_file(fd, "tasks", tid_str, O_WRONLY | O_APPEND);
                        close(fd);
                    }
                }
            }
            (void)sched_setaffinity(ti->tid, sizeof(*target_cpus), target_cpus);
        }
    }
    return next_delayed_bind_ms;
}

static void config_release(AppConfig* cfg) {
    if (!cfg) return;
    if (atomic_fetch_sub(&cfg->ref_count, 1) == 1) {
        if (cfg->rules) free(cfg->rules);
        free(cfg->exact_pkg_entries);
        free(cfg->wildcard_pkg_entries);
        if (cfg->topo.base_cpuset_fd != -1) close(cfg->topo.base_cpuset_fd);
        if (cfg->instance_lock_fd != -1) close(cfg->instance_lock_fd);
        if (cfg->legacy_lock_fd != -1) close(cfg->legacy_lock_fd);
        if (cfg->old_lock_fd != -1) close(cfg->old_lock_fd);
        free(cfg);
    }
}

static AppConfig* get_config() {
    pthread_mutex_lock(&config_mutex);
    AppConfig* cfg = current_config;
    if (cfg) atomic_fetch_add_explicit(&cfg->ref_count, 1, memory_order_relaxed);
    pthread_mutex_unlock(&config_mutex);
    return cfg;
}

static AppConfig* replace_config(AppConfig* new_config) {
    pthread_mutex_lock(&config_mutex);
    AppConfig* old_config = current_config;
    current_config = new_config;
    pthread_mutex_unlock(&config_mutex);
    wake_main();
    return old_config;
}

static bool copy_instance_locks(AppConfig* cfg, const AppConfig* source) {
    cfg->instance_lock_fd = fcntl(source->instance_lock_fd, F_DUPFD_CLOEXEC, 0);
    if (source->legacy_lock_fd != -1)
        cfg->legacy_lock_fd = fcntl(source->legacy_lock_fd, F_DUPFD_CLOEXEC, 0);
    if (source->old_lock_fd != -1)
        cfg->old_lock_fd = fcntl(source->old_lock_fd, F_DUPFD_CLOEXEC, 0);
    return cfg->instance_lock_fd != -1 &&
        (source->legacy_lock_fd == -1 || cfg->legacy_lock_fd != -1) &&
        (source->old_lock_fd == -1 || cfg->old_lock_fd != -1);
}

#include "AppOpt_runtime.h"

static void print_help(const char* prog_name) {
    printf("Usage: %s [OPTIONS]\n", prog_name);
    printf("Options:\n");
    printf("  -c <config_file>   指定配置文件 (默认: ./applist.conf)\n");
    printf("  -s <interval>      设置检查间隔(秒) (必须>=1, 默认: 2)\n");
    printf("  -b <cpuset_name>   指定 cpuset 目录名 (默认: AkiAppOpt)\n");
    printf("  -w                 启用本机 Web 面板 (127.0.0.1:8889)\n");
    printf("  -v                 显示程序版本\n");
    printf("  -h                 显示帮助信息\n");
    printf("\n示例:\n");
    printf("  %s -c /data/applist.conf -s 3\n", prog_name);
    printf("  %s -b MyAppOpt\n", prog_name);
    printf("\n设置保存于 ./AppOpt.json；命令行参数优先。\n");
    printf("\nCPU 规格支持数字范围及 e-core、p-core、hp-core、all-core。\n");
    printf("块规则示例:\n");
    printf("  com.example {\n");
    printf("    RenderThread=hp-core\n");
    printf("  }\n");
}

static void request_stop(int signal_number) {
    (void)signal_number;
    stop_requested = 1;
    wake_main();
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 2 && strcmp(argv[1], "--acquire-service-lock") == 0) {
        if (flock(9, LOCK_EX | LOCK_NB) == 0) return EXIT_SUCCESS;
        return errno == EWOULDBLOCK || errno == EAGAIN ?
               INSTANCE_RUNNING_EXIT : EXIT_FAILURE;
    }
    AppSettings cli = app_settings;
    bool cli_config = false, cli_interval = false, cli_cpuset = false, cli_web = false;
    int opt;
    while ((opt = getopt(argc, argv, "c:s:b:whv")) != -1) {
        switch (opt) {
            case 'c':
                if (!settings_path_valid(optarg)) {
                    fprintf(stderr, "配置文件路径无效或过长\n");
                    return EXIT_FAILURE;
                }
                strcpy(cli.config_file, optarg);
                cli_config = true;
                break;
            case 's': {
                char* end;
                errno = 0;
                long value = strtol(optarg, &end, 10);
                if (errno == ERANGE || end == optarg || *end || value < 1 || value > INT_MAX) {
                    fprintf(stderr, "间隔必须是 >=1 的整数\n");
                    return EXIT_FAILURE;
                }
                cli.check_interval = (int)value;
                cli_interval = true;
                break;
            }
            case 'b':
                if (!settings_name_valid(optarg)) {
                    fprintf(stderr, "无效的 cpuset 目录名: %s\n", optarg);
                    return EXIT_FAILURE;
                }
                strcpy(cli.cpuset_name, optarg);
                cli_cpuset = true;
                break;
            case 'w':
                cli_web = true;
                break;
            case 'v':
                printf("AppOpt 版本 %s\n", VERSION);
                return EXIT_SUCCESS;
            case 'h':
                print_help(argv[0]);
                return EXIT_SUCCESS;
            default:
                print_help(argv[0]);
                return EXIT_FAILURE;
        }
    }
    if (optind != argc) {
        fprintf(stderr, "未知参数: %s\n", argv[optind]);
        return EXIT_FAILURE;
    }

    settings_load();
    if (cli_config) strcpy(app_settings.config_file, cli.config_file);
    if (cli_interval) app_settings.check_interval = cli.check_interval;
    if (cli_cpuset) strcpy(app_settings.cpuset_name, cli.cpuset_name);
    if (cli_web) app_settings.web_enable = true;
    if (settings_config_conflicts(app_settings.config_file)) {
        fprintf(stderr, "规则文件不能与 AppOpt.json 设置文件相同\n");
        return EXIT_FAILURE;
    }
    atomic_store(&check_interval, app_settings.check_interval);
    set_base_cpuset(app_settings.cpuset_name);

    int legacy_lock_fd, old_lock_fd;
    int instance_lock_fd = acquire_instance_lock(app_settings.config_file, &legacy_lock_fd, &old_lock_fd);
    if (instance_lock_fd == -1) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            fprintf(stderr, "该配置已有 AppOpt 实例运行\n");
            return INSTANCE_RUNNING_EXIT;
        }
        perror("无法锁定配置实例");
        return EXIT_FAILURE;
    }
    CpuTopology topo = init_cpu_topo();
    int config_fd = open(app_settings.config_file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (config_fd != -1) {
        close(config_fd);
        printf("已创建空配置文件: %s\n", app_settings.config_file);
    }
    AppConfig* initial_config = load_config(app_settings.config_file, &topo, NULL);
    if (topo.base_cpuset_fd != -1) close(topo.base_cpuset_fd);
    if (!initial_config) {
        close(instance_lock_fd);
        if (legacy_lock_fd != -1) close(legacy_lock_fd);
        if (old_lock_fd != -1) close(old_lock_fd);
        fprintf(stderr, "初始配置加载失败\n");
        return EXIT_FAILURE;
    }
    initial_config->instance_lock_fd = instance_lock_fd;
    initial_config->legacy_lock_fd = legacy_lock_fd;
    initial_config->old_lock_fd = old_lock_fd;
    replace_config(initial_config);
    program_started_ms = monotonic_ms();

    wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    struct sigaction action = {0};
    action.sa_handler = request_stop;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    pthread_t loader;
    int thread_error = pthread_create(&loader, NULL, config_loader_thread, NULL);
    if (thread_error) {
        fprintf(stderr, "无法启动配置加载器: %s\n", strerror(thread_error));
        config_release(replace_config(NULL));
        return EXIT_FAILURE;
    }
    pthread_detach(loader);
    bool web_running = app_settings.web_enable && web_start();
    if (!web_running) app_settings.web_enable = false;
    (void)settings_save();

    ProcCache cache = { .scan_all_proc = true };
    AppConfig* applied_config = NULL;
    uint64_t next_scan_ms = 0, next_delayed_bind_ms = UINT64_MAX;
    int previous_interval = 0;
    bool restore_warning = false;
    printf("启动AppOpt服务 v%s\n", VERSION);

    while (!stop_requested) {
        AppConfig* cfg = get_config();
        if (!cfg) { wait_until(monotonic_ms() + RETRY_WAIT_MS); continue; }
        bool changed = cfg != applied_config;
        if (changed) {
            if (applied_config && !restore_cached_affinity(&cache, &applied_config->topo)) {
                if (!restore_warning) fprintf(stderr, "警告: 旧线程亲和性恢复失败，将继续重试\n");
                restore_warning = true;
                config_release(cfg);
                wait_until(monotonic_ms() + RETRY_WAIT_MS);
                continue;
            }
            restore_warning = false;
            config_release(applied_config);
            applied_config = cfg;
        } else config_release(cfg);

        int interval = atomic_load(&check_interval);
        uint64_t now = monotonic_ms();
        bool scan = changed || interval != previous_interval || now >= next_scan_ms;
        if (scan) {
            update_cache(&cache, applied_config, changed);
            now = monotonic_ms();
            next_scan_ms = applied_config->num_rules ? now + (uint64_t)interval * 1000ULL : UINT64_MAX;
            previous_interval = interval;
        }
        if (scan || now >= next_delayed_bind_ms) {
            next_delayed_bind_ms = apply_affinity(&cache, &applied_config->topo, now);
        }
        if (scan && web_running) runtime_stats(&cache);
        wait_until(next_scan_ms < next_delayed_bind_ms ? next_scan_ms : next_delayed_bind_ms);
    }

    if (applied_config) (void)restore_cached_affinity(&cache, &applied_config->topo);
    for (size_t i = 0; i < cache.procs_cap; i++) process_clear(&cache.procs[i]);
    free(cache.procs);
    free(cache.previous);
    config_release(applied_config);
    return EXIT_SUCCESS;
}
