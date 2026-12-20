/* AppOptR 2.2.6 local management API, ported to C (GPL-3.0). */
#ifndef APPOPT_WEB_H
#define APPOPT_WEB_H
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/sysinfo.h>
#include "AppOpt_rule_edit.h"

#define WEB_PORT 8889
#define WEB_BODY_LIMIT 16384
typedef struct {
    char method[8], path[512], host[128], origin[256], site[32], content_type[128];
    char *body;
    size_t body_len;
} WebRequest;
static atomic_int web_connections = 0;
static char web_asset_path[PATH_MAX];

static void web_send(int fd, int code, const char *ctype, const char *body, size_t len) {
    const char *reason = code == 200 ? "OK" : code == 400 ? "Bad Request" :
        code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 409 ? "Conflict" : "Error";
    char head[512];
    int n = snprintf(head, sizeof(head),
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\nX-Content-Type-Options: nosniff\r\n\r\n",
        code, reason, ctype, len);
    if (n <= 0 || n >= (int)sizeof(head)) return;
    const char *parts[] = {head, body}; size_t sizes[] = {(size_t)n, len};
    for (size_t i = 0; i < 2; i++) {
        size_t done = 0;
        while (done < sizes[i]) {
            ssize_t sent = send(fd, parts[i] + done, sizes[i] - done, MSG_NOSIGNAL);
            if (sent < 0 && errno == EINTR) continue;
            if (sent <= 0) return;
            done += (size_t)sent;
        }
    }
}

static void web_json_send(int fd, int code, cJSON *json) {
    char *body = json ? cJSON_PrintUnformatted(json) : NULL;
    cJSON_Delete(json);
    if (!body) { web_send(fd, 500, "application/json", "{\"ok\":false,\"err\":\"out of memory\"}", 34); return; }
    web_send(fd, code, "application/json; charset=utf-8", body, strlen(body));
    cJSON_free(body);
}

static void web_error(int fd, int code, const char *err) {
    cJSON *v = cJSON_CreateObject();
    cJSON_AddBoolToObject(v, "ok", false); cJSON_AddStringToObject(v, "err", err);
    web_json_send(fd, code, v);
}

static void web_success(int fd) {
    cJSON *v = cJSON_CreateObject(); cJSON_AddBoolToObject(v, "ok", true); web_json_send(fd, 200, v);
}

static bool web_header_value(char *dest, size_t cap, const char *value) {
    if (*dest || strlen(value) >= cap) return false;
    for (const unsigned char *p = (const unsigned char*)value; *p; p++) {
        if (*p < 0x20 || *p == 0x7f) return false;
    }
    strcpy(dest, value); return true;
}

static bool web_request_read(FILE *f, WebRequest *req) {
    memset(req, 0, sizeof(*req));
    char line[1024], version[16], extra;
    if (!fgets(line, sizeof(line), f) || !strchr(line, '\n') ||
        sscanf(line, "%7s %511s %15s %c", req->method, req->path, version, &extra) != 3 ||
        (strcmp(version, "HTTP/1.1") && strcmp(version, "HTTP/1.0"))) return false;
    size_t total = strlen(line), length = 0; bool seen_length = false, terminated = false;
    while (fgets(line, sizeof(line), f)) {
        if (!strchr(line, '\n')) return false;
        total += strlen(line); if (total > 8192) return false;
        if (!strcmp(line, "\r\n") || !strcmp(line, "\n")) { terminated = true; break; }
        char *colon = strchr(line, ':'); if (!colon) return false;
        *colon = 0; char *value = strtrim(colon + 1);
        if (!strcasecmp(line, "Host")) { if (!web_header_value(req->host, sizeof(req->host), value)) return false; }
        else if (!strcasecmp(line, "Origin")) { if (!web_header_value(req->origin, sizeof(req->origin), value)) return false; }
        else if (!strcasecmp(line, "Sec-Fetch-Site")) { if (!web_header_value(req->site, sizeof(req->site), value)) return false; }
        else if (!strcasecmp(line, "Content-Type")) { if (!web_header_value(req->content_type, sizeof(req->content_type), value)) return false; }
        else if (!strcasecmp(line, "Transfer-Encoding")) return false;
        else if (!strcasecmp(line, "Content-Length")) {
            if (seen_length || !isdigit((unsigned char)*value)) return false;
            char *end; errno = 0; unsigned long long n = strtoull(value, &end, 10);
            if (errno || *end || n > WEB_BODY_LIMIT) return false;
            length = (size_t)n; seen_length = true;
        }
    }
    if (!terminated) return false;
    req->body = calloc(length + 1, 1); if (!req->body) return false;
    req->body_len = length;
    if (length && fread(req->body, 1, length, f) != length) return false;
    char *query = strchr(req->path, '?'); if (query) *query = 0;
    return true;
}

static bool web_origin_ok(const WebRequest *r) {
    if (strcasecmp(r->host, "127.0.0.1:8889") && strcasecmp(r->host, "localhost:8889") &&
        strcasecmp(r->host, "127.0.0.1") && strcasecmp(r->host, "localhost")) return false;
    if (*r->site && strcasecmp(r->site, "none") && strcasecmp(r->site, "same-origin")) return false;
    if (*r->origin && strcmp(r->origin, "null")) {
        char expected[160]; snprintf(expected, sizeof(expected), "http://%s", r->host);
        if (strcasecmp(r->origin, expected)) return false;
    }
    if (!strcmp(r->method, "POST") &&
        (strncasecmp(r->content_type, "application/json", 16) ||
        (r->content_type[16] && r->content_type[16] != ';'))) return false;
    return true;
}

static void web_set_cpu(cJSON *v, const char *key, const cpu_set_t *cpus) {
    char *s = cpu_set_to_str(cpus); cJSON_AddStringToObject(v, key, s ? s : ""); free(s);
}

static char *web_spec_name(const cpu_set_t *cpus, const CpuTopology *topo) {
    if (CPU_COUNT(cpus)) {
        if (CPU_EQUAL(cpus, &topo->e_core)) return strdup("e-core");
        if (CPU_EQUAL(cpus, &topo->p_core)) return strdup("p-core");
        if (CPU_EQUAL(cpus, &topo->hp_core)) return strdup("hp-core");
        if (CPU_EQUAL(cpus, &topo->present_cpus)) return strdup("all-core");
    }
    return cpu_set_to_str(cpus);
}

static cJSON *web_status_json(void) {
    AppConfig *cfg = get_config(); cJSON *v = cJSON_CreateObject();
    struct sysinfo info; unsigned total = sysinfo(&info) == 0 ? info.procs : 0;
    cJSON_AddStringToObject(v, "version", VERSION);
    cJSON_AddStringToObject(v, "mode", "proc");
    cJSON_AddNumberToObject(v, "uptime", (double)((monotonic_ms() - program_started_ms) / 1000));
    cJSON_AddNumberToObject(v, "rules", cfg ? (double)cfg->num_rules : 0);
    cJSON_AddNumberToObject(v, "pkgs", cfg ? (double)cfg->num_packages : 0);
    cJSON_AddNumberToObject(v, "parse_fail", cfg ? (double)cfg->parse_failures : 0);
    cJSON_AddNumberToObject(v, "hit_pkgs", (double)atomic_load(&stats_hit_pkgs));
    cJSON_AddNumberToObject(v, "threads", (double)atomic_load(&stats_threads));
    cJSON_AddNumberToObject(v, "total_procs", total);
    cJSON_AddNumberToObject(v, "interval", atomic_load(&check_interval));
    cpu_set_t empty; CPU_ZERO(&empty);
    web_set_cpu(v, "e_core", cfg ? &cfg->topo.e_core : &empty);
    web_set_cpu(v, "p_core", cfg ? &cfg->topo.p_core : &empty);
    web_set_cpu(v, "hp_core", cfg ? &cfg->topo.hp_core : &empty);
    web_set_cpu(v, "all_core", cfg ? &cfg->topo.present_cpus : &empty);
    cJSON_AddNumberToObject(v, "cores", cfg ? CPU_COUNT(&cfg->topo.present_cpus) : 0);
    cJSON_AddBoolToObject(v, "cpuset_enabled", cfg && cfg->topo.cpuset_enabled);
    config_release(cfg); return v;
}

static cJSON *web_rules_json(void) {
    AppConfig *cfg = get_config(); cJSON *v = cJSON_CreateObject(), *groups = cJSON_CreateArray();
    cJSON_AddItemToObject(v, "rules", groups);
    if (cfg) for (size_t i = 0; i < cfg->num_rules; i++) {
        const AffinityRule *first = &cfg->rules[i];
        if (!first->first_for_package) continue;
        cJSON *group = cJSON_CreateObject(), *items = cJSON_CreateArray();
        cJSON_AddStringToObject(group, "pkg", first->pkg);
        cJSON_AddItemToObject(group, "items", items);
        cJSON_AddItemToArray(groups, group);
        for (const AffinityRule *r = first; r; r = r->next_package_rule) {
            cJSON *item = cJSON_CreateObject();
            char *spec = web_spec_name(&r->cpus, &cfg->topo);
            cJSON_AddStringToObject(item, "thread", r->thread);
            cJSON_AddStringToObject(item, "spec", spec ? spec : "");
            cJSON_AddNumberToObject(item, "delay", (double)(r->delay_ms / DELAY_UNIT_MS));
            cJSON_AddItemToArray(items, item);
            free(spec);
        }
    }
    config_release(cfg); return v;
}

static cJSON *web_config_json(void) {
    cJSON *v = cJSON_CreateObject(); AppConfig *cfg = get_config();
    cJSON_AddNumberToObject(v, "interval", atomic_load(&check_interval));
    pthread_mutex_lock(&settings_mutex);
    cJSON_AddStringToObject(v, "cpuset_name", app_settings.cpuset_name);
    cJSON_AddStringToObject(v, "config_file", app_settings.config_file);
    pthread_mutex_unlock(&settings_mutex);
    cJSON_AddBoolToObject(v, "cpuset_enabled", cfg && cfg->topo.cpuset_enabled);
    config_release(cfg); return v;
}

/* The configuration has no escape syntax: reject tokens that could add syntax or comments. */
static bool web_token_ok(const char *s, size_t cap, bool thread) {
    if (!s || !*s || strlen(s) >= cap || strstr(s, "//")) return false;
    for (const unsigned char *p = (const unsigned char*)s; *p; p++) {
        if (*p < 0x20 || *p == 0x7f || *p == '#' || *p == '=' || *p == '{' || *p == '}') return false;
    }
    if (thread) {
        const char *colon = strrchr(s, ':');
        if (colon && isdigit((unsigned char)colon[1])) return false;
    }
    return true;
}

static const char *web_string(cJSON *v, const char *key) {
    cJSON *s = cJSON_GetObjectItemCaseSensitive(v, key);
    return cJSON_IsString(s) ? strtrim(s->valuestring) : NULL;
}

static void web_rule_result(int fd, RuleEditResult result) {
    if (result == EDIT_OK) { web_success(fd); return; }
    web_error(fd, result == EDIT_NOT_FOUND ? 404 : result == EDIT_CONFLICT || result == EDIT_MALFORMED ? 409 : 500,
        result == EDIT_NOT_FOUND ? "规则不存在" : result == EDIT_CONFLICT ? "配置已改变或目标包名已存在，请刷新重试" :
        result == EDIT_MALFORMED ? "配置文件存在破损规则或未闭合块，请修复后重试" : "配置文件写入失败");
}

static void web_rule_api(int fd, const char *path, cJSON *v) {
    const char *pkg = web_string(v, "pkg"), *thread = web_string(v, "thread"), *cpus = web_string(v, "cpus");
    const char *old = web_string(v, "old"), *new_pkg = web_string(v, "new");
    bool rename_rule = !strcmp(path, "/api/rule/rename"), upsert = !strcmp(path, "/api/rule");
    const cJSON *thread_field = cJSON_GetObjectItemCaseSensitive(v, "thread");
    const cJSON *all_field = cJSON_GetObjectItemCaseSensitive(v, "all");
    if ((thread_field && !cJSON_IsString(thread_field)) || (all_field && !cJSON_IsBool(all_field))) {
        web_error(fd, 400, "thread 必须是字符串，all 必须是布尔值"); return;
    }
    if (!thread) thread = "";
    if (rename_rule) pkg = old;
    if (!web_token_ok(pkg, MAX_PKG_LEN, false) ||
        (*thread && !web_token_ok(thread, MAX_THREAD_LEN, true)) ||
        (rename_rule && !web_token_ok(new_pkg, MAX_PKG_LEN, false))) {
        web_error(fd, 400, "名称为空、过长或含有非法字符"); return;
    }
    if (rename_rule && !strcmp(pkg, new_pkg)) { web_success(fd); return; }
    pthread_mutex_lock(&config_edit_mutex);
    AppConfig *cfg = get_config();
    if (!cfg) { pthread_mutex_unlock(&config_edit_mutex); web_error(fd, 500, "配置未就绪"); return; }
    if (upsert) {
        cpu_set_t set; CPU_ZERO(&set);
        bool controls = false;
        if (cpus) for (const unsigned char *p = (const unsigned char*)cpus; *p; p++) {
            if (*p < 0x20 || *p == 0x7f) controls = true;
        }
        if (!cpus || !*cpus || controls || strlen(cpus) >= 64 || !parse_cpu_spec(cpus, &set, &cfg->topo) || !CPU_COUNT(&set)) {
            config_release(cfg); pthread_mutex_unlock(&config_edit_mutex); web_error(fd, 400, "无效的 CPU 规格"); return;
        }
    }
    bool all = !rename_rule && !upsert && cJSON_IsTrue(all_field);
    RuleEditResult result = rule_edit_file(cfg->config_file, pkg, thread, upsert ? cpus : NULL,
                                          rename_rule ? new_pkg : NULL, all);
    bool reload_failed = result == EDIT_OK && !reload_config_locked(cfg, true);
    config_release(cfg);
    pthread_mutex_unlock(&config_edit_mutex);
    if (reload_failed) { web_error(fd, 500, "规则已保存，配置重新加载失败"); return; }
    web_rule_result(fd, result);
}

typedef struct { char name[MAX_PKG_LEN]; size_t count; unsigned rank; } WebSuggestion;
static bool web_suggest_add(WebSuggestion **items, size_t *count, const char *name, const char *q) {
    if (!*name || strlen(name) >= MAX_PKG_LEN) return true;
    char lower[MAX_PKG_LEN], query[65];
    for (size_t i = 0; i <= strlen(name); i++) lower[i] = (char)tolower((unsigned char)name[i]);
    for (size_t i = 0; i <= strlen(q); i++) query[i] = (char)tolower((unsigned char)q[i]);
    char *hit = strstr(lower, query); if (!hit) return true;
    for (size_t i = 0; i < *count; i++) if (!strcmp((*items)[i].name, name)) { (*items)[i].count++; return true; }
    if (*count >= 16384) return false;
    WebSuggestion *next = realloc(*items, (*count + 1) * sizeof(*next)); if (!next) return false;
    *items = next; strcpy(next[*count].name, name); next[*count].count = 1; next[*count].rank = hit == lower ? 0 : 1;
    (*count)++; return true;
}

static int web_suggest_compare(const void *a_, const void *b_) {
    const WebSuggestion *a = a_, *b = b_;
    if (a->rank != b->rank) return a->rank < b->rank ? -1 : 1;
    if (a->count != b->count) return a->count > b->count ? -1 : 1;
    return strcmp(a->name, b->name);
}

static cJSON *web_suggest_json(const char *pkg, const char *q) {
    WebSuggestion *items = NULL; size_t count = 0; struct dirent *entry;
    if (!pkg || !*pkg) {
        DIR *apps = opendir("/data/data");
        if (apps) {
            while ((entry = readdir(apps))) {
                if (entry->d_name[0] != '.' && strchr(entry->d_name, '.')) web_suggest_add(&items, &count, entry->d_name, q);
            }
            closedir(apps);
        }
    }
    DIR *procs = opendir("/proc");
    if (procs) {
        while ((entry = readdir(procs))) {
            char *end; long pid = strtol(entry->d_name, &end, 10); if (*end || pid <= 0 || pid > INT_MAX) continue;
            char path[96], name[MAX_PKG_LEN]; snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
            if (!read_file(AT_FDCWD, path, name, sizeof(name))) continue;
            char *slash = strrchr(name, '/'); const char *process_name = slash ? slash + 1 : name;
            if (!pkg || !*pkg) {
                if (strchr(process_name, '.')) web_suggest_add(&items, &count, process_name, q);
                continue;
            }
            if (strcmp(pkg, process_name)) continue;
            snprintf(path, sizeof(path), "/proc/%ld/task", pid); DIR *tasks = opendir(path);
            if (!tasks) continue;
            struct dirent *task;
            while ((task = readdir(tasks))) {
                long tid = strtol(task->d_name, &end, 10); if (*end || tid <= 0 || tid > INT_MAX) continue;
                snprintf(path, sizeof(path), "/proc/%ld/task/%ld/comm", pid, tid);
                if (read_file(AT_FDCWD, path, name, sizeof(name))) web_suggest_add(&items, &count, strtrim(name), q);
            }
            closedir(tasks);
        }
        closedir(procs);
    }
    if (count > 1) qsort(items, count, sizeof(*items), web_suggest_compare);
    cJSON *v = cJSON_CreateObject(), *list = cJSON_CreateArray();
    cJSON_AddBoolToObject(v, "ok", true); cJSON_AddItemToObject(v, "list", list);
    for (size_t i = 0; i < count && i < 20; i++) cJSON_AddItemToArray(list, cJSON_CreateString(items[i].name));
    free(items); return v;
}

static void web_dispatch(int fd, WebRequest *req) {
    if (!web_origin_ok(req)) { web_error(fd, 403, "forbidden"); return; }
    if (!strcmp(req->method, "GET")) {
        if (!strcmp(req->path, "/") || !strcmp(req->path, "/index.html")) {
            FILE *f = fopen(web_asset_path, "rb");
            if (!f) { web_error(fd, 500, "Web 页面文件缺失"); return; }
            struct stat st;
            if (fstat(fileno(f), &st) || st.st_size <= 0 || st.st_size > 1024 * 1024) {
                fclose(f); web_error(fd, 500, "Web 页面文件无效"); return;
            }
            char *html = malloc((size_t)st.st_size);
            if (!html || fread(html, 1, (size_t)st.st_size, f) != (size_t)st.st_size) {
                fclose(f); free(html); web_error(fd, 500, "Web 页面读取失败"); return;
            }
            fclose(f); web_send(fd, 200, "text/html; charset=utf-8", html, (size_t)st.st_size); free(html); return;
        }
        if (!strcmp(req->path, "/api/status")) { web_json_send(fd, 200, web_status_json()); return; }
        if (!strcmp(req->path, "/api/rules")) { web_json_send(fd, 200, web_rules_json()); return; }
        if (!strcmp(req->path, "/api/config")) { web_json_send(fd, 200, web_config_json()); return; }
    } else if (!strcmp(req->method, "POST")) {
        if (memchr(req->body, 0, req->body_len) || strstr(req->body, "\\u0000")) {
            web_error(fd, 400, "请求体含有 NUL 字符"); return;
        }
        const char *parse_end = NULL;
        cJSON *v = cJSON_ParseWithLengthOpts(req->body, req->body_len + 1, &parse_end, true);
        if (!cJSON_IsObject(v)) { cJSON_Delete(v); web_error(fd, 400, "请求体不是合法 JSON 对象"); return; }
        if (!strcmp(req->path, "/api/rule") || !strcmp(req->path, "/api/rule/del") || !strcmp(req->path, "/api/rule/rename")) {
            web_rule_api(fd, req->path, v); cJSON_Delete(v); return;
        }
        if (!strcmp(req->path, "/api/config")) {
            char err[256] = {0}; bool ok = runtime_set_settings(v, err, sizeof(err)); cJSON_Delete(v);
            if (ok) web_success(fd); else web_error(fd, 400, *err ? err : "设置保存失败"); return;
        }
        if (!strcmp(req->path, "/api/suggest")) {
            const char *q = web_string(v, "q"), *pkg = web_string(v, "pkg"); if (!q) q = "";
            if (strlen(q) > 64 || (pkg && *pkg && !web_token_ok(pkg, MAX_PKG_LEN, false))) {
                cJSON_Delete(v); web_error(fd, 400, "无效的包名或查询过长"); return;
            }
            cJSON *result = web_suggest_json(pkg, q); cJSON_Delete(v); web_json_send(fd, 200, result); return;
        }
        cJSON_Delete(v);
    }
    web_error(fd, 404, "not found");
}

static void *web_connection_thread(void *arg) {
    int fd = (int)(intptr_t)arg;
    struct timeval timeout = {.tv_sec = 5}; int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    FILE *f = fdopen(fd, "r"); WebRequest req = {0};
    if (f) {
        if (web_request_read(f, &req)) web_dispatch(fd, &req);
        else web_error(fd, 400, "invalid HTTP request");
        fclose(f);
    } else close(fd);
    free(req.body); atomic_fetch_sub(&web_connections, 1); return NULL;
}

static void *web_listener_thread(void *arg) {
    int listener = (int)(intptr_t)arg;
    for (;;) {
        int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        if (atomic_fetch_add(&web_connections, 1) >= 8) {
            atomic_fetch_sub(&web_connections, 1); close(fd); continue;
        }
        pthread_t worker;
        if (pthread_create(&worker, NULL, web_connection_thread, (void*)(intptr_t)fd)) {
            atomic_fetch_sub(&web_connections, 1); close(fd);
        } else pthread_detach(worker);
    }
    close(listener); return NULL;
}

static bool web_start(void) {
    ssize_t n = readlink("/proc/self/exe", web_asset_path, sizeof(web_asset_path) - 1);
    if (n > 0) {
        web_asset_path[n] = 0; char *slash = strrchr(web_asset_path, '/');
        if (!slash || (size_t)(slash - web_asset_path) + strlen("/web/index.html") >= sizeof(web_asset_path)) return false;
        strcpy(slash, "/web/index.html");
    } else strcpy(web_asset_path, "./web/index.html");
    if (access(web_asset_path, R_OK)) { fprintf(stderr, "Web: 页面文件不可读: %s\n", web_asset_path); return false; }
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener < 0) return false;
    int one = 1; setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(WEB_PORT), .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)}};
    if (bind(listener, (struct sockaddr*)&addr, sizeof(addr)) || listen(listener, 8)) {
        perror("Web: 监听 127.0.0.1:8889 失败"); close(listener); return false;
    }
    pthread_t server;
    if (pthread_create(&server, NULL, web_listener_thread, (void*)(intptr_t)listener)) { close(listener); return false; }
    pthread_detach(server);
    printf("Web: 前端已启用 http://127.0.0.1:8889/\n"); return true;
}
#endif
