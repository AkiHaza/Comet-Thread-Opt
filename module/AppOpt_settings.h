/* AppOptR 2.2.6 settings, implemented in C. Included by AppOpt.c. */
typedef struct {
    char config_file[4096];
    char cpuset_name[256];
    int check_interval;
    bool web_enable;
} AppSettings;

static AppSettings app_settings = {
    .config_file = "./applist.conf", .cpuset_name = DEFAULT_CPUSET,
    .check_interval = 2, .web_enable = false
};
static pthread_mutex_t settings_mutex = PTHREAD_MUTEX_INITIALIZER;

static bool settings_name_valid(const char* name) {
    if (!name || !*name || strlen(name) >= 64 || !strcmp(name, ".") || !strcmp(name, "..")) return false;
    for (const unsigned char* p = (const unsigned char*)name; *p; p++) {
        if (!isalnum(*p) && *p != '_' && *p != '-' && *p != '.') return false;
    }
    return true;
}

static bool settings_path_valid(const char* path) {
    if (!path || !*path || strlen(path) >= sizeof(app_settings.config_file)) return false;
    for (const unsigned char* p = (const unsigned char*)path; *p; p++) {
        if (*p < 32 || *p == 127) return false;
    }
    return true;
}

static bool json_integer(const cJSON* value, int min, int max, int* out) {
    if (!cJSON_IsNumber(value) || value->valuedouble < min || value->valuedouble > max ||
        value->valuedouble != (double)value->valueint) return false;
    *out = value->valueint;
    return true;
}

static bool settings_config_conflicts(const char* path) {
    char settings_path[PATH_MAX], config_path[PATH_MAX];
    if (!realpath("./AppOpt.json", settings_path)) {
        char current[PATH_MAX];
        if (!getcwd(current, sizeof(current)) ||
            !build_str(settings_path, sizeof(settings_path), current, "/AppOpt.json", NULL)) return true;
    }
    if (!realpath(path, config_path)) {
        const char* slash = strrchr(path, '/');
        const char* name = slash ? slash + 1 : path;
        if (strcmp(name, "AppOpt.json")) return false;
        char parent[PATH_MAX], resolved[PATH_MAX];
        size_t length = slash ? (size_t)(slash - path) : 0;
        if (length >= sizeof(parent)) return true;
        if (length) { memcpy(parent, path, length); parent[length] = '\0'; }
        else strcpy(parent, slash ? "/" : ".");
        if (!realpath(parent, resolved) ||
            !build_str(config_path, sizeof(config_path), resolved, "/", name, NULL)) return false;
    }
    return !strcmp(config_path, settings_path);
}

static bool settings_write(const AppSettings* settings) {
    cJSON* doc = cJSON_CreateObject();
    if (!doc) return false;
    bool built = cJSON_AddBoolToObject(doc, "web_enable", settings->web_enable) &&
        cJSON_AddNumberToObject(doc, "check_interval", settings->check_interval) &&
        cJSON_AddStringToObject(doc, "cpuset_name", settings->cpuset_name) &&
        cJSON_AddStringToObject(doc, "config_file", settings->config_file);
    char* json = built ? cJSON_Print(doc) : NULL;
    cJSON_Delete(doc);
    if (!json) return false;
    char temporary[] = "./AppOpt.json.tmp.XXXXXX";
    int fd = mkstemp(temporary);
    bool ok = fd != -1;
    if (ok) {
        size_t remaining = strlen(json), offset = 0;
        while (remaining) {
            ssize_t n = write(fd, json + offset, remaining);
            if (n == -1 && errno == EINTR) continue;
            if (n <= 0) { ok = false; break; }
            offset += (size_t)n;
            remaining -= (size_t)n;
        }
        if (ok) ok = write(fd, "\n", 1) == 1 && fsync(fd) == 0;
        if (close(fd) != 0) ok = false;
        if (ok) ok = rename(temporary, "./AppOpt.json") == 0;
        if (!ok) unlink(temporary);
    }
    free(json);
    if (!ok) perror("无法保存 AppOpt.json");
    return ok;
}

static bool settings_save(void) {
    pthread_mutex_lock(&settings_mutex);
    bool ok = settings_write(&app_settings);
    pthread_mutex_unlock(&settings_mutex);
    return ok;
}

static void settings_load(void) {
    FILE* file = fopen("./AppOpt.json", "r");
    if (!file) return;
    char text[16385];
    size_t n = fread(text, 1, sizeof(text) - 1, file);
    bool readable = !ferror(file) && (n < sizeof(text) - 1 || fgetc(file) == EOF);
    fclose(file);
    text[n] = '\0';
    cJSON* doc = readable ? cJSON_ParseWithOpts(text, NULL, true) : NULL;
    if (!cJSON_IsObject(doc)) {
        fprintf(stderr, "警告: AppOpt.json 无效，使用默认设置\n");
        cJSON_Delete(doc);
        return;
    }
    const cJSON* value = cJSON_GetObjectItemCaseSensitive(doc, "web_enable");
    if (cJSON_IsBool(value)) app_settings.web_enable = cJSON_IsTrue(value);
    value = cJSON_GetObjectItemCaseSensitive(doc, "check_interval");
    (void)json_integer(value, 1, 3600, &app_settings.check_interval);
    value = cJSON_GetObjectItemCaseSensitive(doc, "cpuset_name");
    if (cJSON_IsString(value) && settings_name_valid(value->valuestring))
        strcpy(app_settings.cpuset_name, value->valuestring);
    value = cJSON_GetObjectItemCaseSensitive(doc, "config_file");
    if (cJSON_IsString(value) && settings_path_valid(value->valuestring))
        strcpy(app_settings.config_file, value->valuestring);
    cJSON_Delete(doc);
}

/* Validate and prepare all resources before publishing a settings change. */
static bool runtime_set_settings(const cJSON* doc, char* error, size_t error_cap) {
    if (!cJSON_IsObject(doc)) { snprintf(error, error_cap, "请求体必须是 JSON 对象"); return false; }
    pthread_mutex_lock(&config_edit_mutex);
    pthread_mutex_lock(&settings_mutex);
    AppSettings next = app_settings;
    pthread_mutex_unlock(&settings_mutex);
    const cJSON* interval = cJSON_GetObjectItemCaseSensitive(doc, "interval");
    const cJSON* name = cJSON_GetObjectItemCaseSensitive(doc, "cpuset_name");
    const cJSON* path = cJSON_GetObjectItemCaseSensitive(doc, "config_file");
    if ((!interval && !name && !path) ||
        (interval && !json_integer(interval, 1, 3600, &next.check_interval)) ||
        (name && (!cJSON_IsString(name) || !settings_name_valid(name->valuestring))) ||
        (path && (!cJSON_IsString(path) || !settings_path_valid(path->valuestring)))) {
        snprintf(error, error_cap, "请设置检查间隔（1-3600 秒）、有效的 cpuset 目录名或规则文件路径");
        pthread_mutex_unlock(&config_edit_mutex);
        return false;
    }
    if (name) strcpy(next.cpuset_name, name->valuestring);
    if (path) strcpy(next.config_file, path->valuestring);
    if (settings_config_conflicts(next.config_file)) {
        snprintf(error, error_cap, "规则文件不能与 AppOpt.json 设置文件相同");
        pthread_mutex_unlock(&config_edit_mutex);
        return false;
    }
    AppConfig* previous = get_config();
    AppConfig* replacement = NULL;
    bool ok = previous != NULL;
    bool resources_changed = strcmp(next.config_file, app_settings.config_file) ||
                             strcmp(next.cpuset_name, app_settings.cpuset_name);
    if (ok && resources_changed) {
        int fd = open(next.config_file, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd != -1) close(fd);
        else if (errno != EEXIST) ok = false;
        char old_path[PATH_MAX], new_path[PATH_MAX];
        int lock_fd = -1, legacy_fd = -1, old_fd = -1;
        bool same_path = false;
        if (ok) {
            if (realpath(previous->config_file, old_path) && realpath(next.config_file, new_path) &&
                strcmp(old_path, new_path) == 0) same_path = true;
            if (!same_path) {
                lock_fd = acquire_instance_lock(next.config_file, &legacy_fd, &old_fd);
                ok = lock_fd != -1;
            }
        }
        CpuTopology topo = previous->topo;
        bool new_topology = strcmp(next.cpuset_name, app_settings.cpuset_name) != 0;
        if (ok && new_topology) {
            set_base_cpuset(next.cpuset_name);
            topo = init_cpu_topo();
            set_base_cpuset(app_settings.cpuset_name);
        }
        if (ok) {
            replacement = load_config(next.config_file, &topo, NULL);
            ok = replacement != NULL;
        }
        if (new_topology && topo.base_cpuset_fd != previous->topo.base_cpuset_fd && topo.base_cpuset_fd != -1)
            close(topo.base_cpuset_fd);
        if (replacement) {
            if (same_path) ok = copy_instance_locks(replacement, previous);
            else {
                replacement->instance_lock_fd = lock_fd;
                replacement->legacy_lock_fd = legacy_fd;
                replacement->old_lock_fd = old_fd;
            }
        } else {
            if (lock_fd != -1) close(lock_fd);
            if (legacy_fd != -1) close(legacy_fd);
            if (old_fd != -1) close(old_fd);
        }
    }
    if (ok) {
        pthread_mutex_lock(&settings_mutex);
        ok = settings_write(&next);
        if (ok) app_settings = next;
        pthread_mutex_unlock(&settings_mutex);
    }
    if (ok) {
        set_base_cpuset(next.cpuset_name);
        int old_interval = atomic_exchange(&check_interval, next.check_interval);
        if (replacement) {
            config_release(replace_config(replacement));
        } else if (old_interval != next.check_interval) {
            wake_main();
        }
    } else {
        config_release(replacement);
        snprintf(error, error_cap, "无法保存设置或加载配置；配置可能已被其他实例锁定");
    }
    config_release(previous);
    pthread_mutex_unlock(&config_edit_mutex);
    return ok;
}
