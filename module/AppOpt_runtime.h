#include "AppOpt_settings.h"

/* Caller holds config_edit_mutex across the file operation and publication. */
static bool reload_config_locked(const AppConfig* previous, bool force) {
    AppConfig* replacement = load_config(previous->config_file, &previous->topo,
                                         force ? NULL : &previous->file_stat);
    if (!replacement) return false;
    if (!copy_instance_locks(replacement, previous)) {
        config_release(replacement);
        return false;
    }
    config_release(replace_config(replacement));
    return true;
}

/* Watch the parent directory so atomic replacements never lose the watch. */
static void* config_loader_thread(void* unused) {
    (void)unused;
    pthread_setname_np(pthread_self(), "ConfigLoader");
    int notify_fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    int watch = -1;
    char watched_path[4096] = "";
    bool force_reload = false;
    for (;;) {
        pthread_mutex_lock(&config_edit_mutex);
        AppConfig* cfg = get_config();
        if (cfg) {
            if (notify_fd != -1 && strcmp(watched_path, cfg->config_file)) {
                if (watch != -1) inotify_rm_watch(notify_fd, watch);
                char parent[4096];
                strcpy(parent, cfg->config_file);
                char* slash = strrchr(parent, '/');
                if (slash) { if (slash == parent) slash[1] = '\0'; else *slash = '\0'; }
                else strcpy(parent, ".");
                watch = inotify_add_watch(notify_fd, parent,
                    IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE | IN_MOVE_SELF | IN_DELETE_SELF);
                if (watch != -1) strcpy(watched_path, cfg->config_file);
            }
            reload_config_locked(cfg, force_reload);
            force_reload = false;
            config_release(cfg);
        }
        pthread_mutex_unlock(&config_edit_mutex);
        if (notify_fd != -1) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(notify_fd, &fds);
            struct timeval timeout = { .tv_sec = 1 };
            int ready = select(notify_fd + 1, &fds, NULL, NULL, &timeout);
            if (ready > 0) {
                char events[4096] __attribute__((aligned(8)));
                bool invalidated = false;
                ssize_t length;
                while ((length = read(notify_fd, events, sizeof(events))) > 0) {
                    for (size_t offset = 0; offset + sizeof(struct inotify_event) <= (size_t)length;) {
                        const struct inotify_event* event = (const struct inotify_event*)(events + offset);
                        if ((event->wd == watch && (event->mask & (IN_IGNORED | IN_MOVE_SELF | IN_DELETE_SELF))) ||
                            (event->mask & IN_Q_OVERFLOW)) invalidated = true;
                        const char* basename = strrchr(watched_path, '/');
                        basename = basename ? basename + 1 : watched_path;
                        if (event->wd == watch && event->len &&
                            (event->mask & IN_CLOSE_WRITE) &&
                            !strcmp(event->name, basename)) force_reload = true;
                        offset += sizeof(*event) + event->len;
                    }
                }
                if (invalidated) {
                    if (watch != -1) inotify_rm_watch(notify_fd, watch);
                    watch = -1;
                    watched_path[0] = '\0';
                    force_reload = true;
                }
            } else if (ready < 0 && errno != EINTR) {
                close(notify_fd);
                notify_fd = -1;
            }
        } else sleep(1);
    }
    return NULL;
}

static void process_clear(ProcessInfo* proc) {
    free(proc->threads);
    free(proc->thread_rules);
    memset(proc, 0, sizeof(*proc));
}

static void runtime_stats(const ProcCache* cache) {
    size_t threads = 0, packages = 0;
    for (size_t i = 0; i < cache->num_procs; i++) {
        threads += cache->procs[i].num_threads;
        bool first = true;
        for (size_t j = 0; j < i; j++) {
            if (!strcmp(cache->procs[i].pkg, cache->procs[j].pkg)) { first = false; break; }
        }
        if (first) packages++;
    }
    atomic_store(&stats_threads, threads);
    atomic_store(&stats_hit_pkgs, packages);
}

#include "AppOpt_web.h"
