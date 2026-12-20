/* GPL-3.0: lossless edits for the AppOpt configuration syntax. */
#ifndef APPOPT_RULE_EDIT_H
#define APPOPT_RULE_EDIT_H

#define EDIT_FILE_LIMIT (4U * 1024U * 1024U)
typedef enum { EDIT_OK, EDIT_NOT_FOUND, EDIT_CONFLICT, EDIT_MALFORMED, EDIT_IO } RuleEditResult;
typedef struct {
    char *raw;
    char pkg[MAX_PKG_LEN], thread[MAX_THREAD_LEN];
    size_t pkg_at, pkg_len, spec_at, spec_len;
    size_t block;
    bool rule, open, close, outer, remove;
} EditLine;
typedef struct { EditLine *lines; size_t count; char path[PATH_MAX]; struct stat st; } EditDocument;

static void edit_free(EditDocument *doc) {
    for (size_t i = 0; i < doc->count; i++) free(doc->lines[i].raw);
    free(doc->lines);
    memset(doc, 0, sizeof(*doc));
}

static size_t edit_comment(const char *s) {
    const char *a = strchr(s, '#'), *b = strstr(s, "//");
    if (!a || (b && b < a)) a = b;
    return a ? (size_t)(a - s) : strlen(s);
}

static bool edit_name_copy(char *out, size_t cap, const char *s, size_t len) {
    while (len && isspace((unsigned char)*s)) { s++; len--; }
    while (len && isspace((unsigned char)s[len - 1])) len--;
    if (!len || len >= cap) return false;
    memcpy(out, s, len); out[len] = 0;
    return true;
}

/* Metadata references the original bytes, so editing never rewrites unrelated lines. */
static RuleEditResult edit_read(const char *path, EditDocument *doc) {
    memset(doc, 0, sizeof(*doc));
    if (!realpath(path, doc->path)) return EDIT_IO;
    FILE *f = fopen(doc->path, "r");
    if (!f) return EDIT_IO;
    if (fstat(fileno(f), &doc->st) || !S_ISREG(doc->st.st_mode) ||
        doc->st.st_size < 0 || (uint64_t)doc->st.st_size > EDIT_FILE_LIMIT) {
        fclose(f); return EDIT_IO;
    }
    char *raw = NULL; size_t capacity = 0, total = 0, block = SIZE_MAX, pending = SIZE_MAX;
    char owner[MAX_PKG_LEN] = {0};
    RuleEditResult result = EDIT_OK;
    ssize_t len;
    while ((len = getline(&raw, &capacity, f)) >= 0) {
        total += (size_t)len;
        if (total > EDIT_FILE_LIMIT || memchr(raw, 0, (size_t)len)) { result = EDIT_MALFORMED; break; }
        EditLine *next = realloc(doc->lines, (doc->count + 1) * sizeof(*next));
        if (!next) { result = EDIT_IO; break; }
        doc->lines = next;
        EditLine *line = &doc->lines[doc->count++];
        memset(line, 0, sizeof(*line)); line->block = block;
        line->raw = strdup(raw);
        if (!line->raw) { result = EDIT_IO; break; }
        size_t end = edit_comment(raw), start = 0;
        while (start < end && isspace((unsigned char)raw[start])) start++;
        while (end > start && isspace((unsigned char)raw[end - 1])) end--;
        if (start == end) {
            if (block != SIZE_MAX) strcpy(line->pkg, owner);
            continue;
        }
        if (end - start >= 256) { result = EDIT_MALFORMED; break; }
        char *eq = NULL;
        for (size_t i = start; i < end; i++) if (raw[i] == '=') eq = raw + i;
        if (block != SIZE_MAX) {
            strcpy(line->pkg, owner);
            char *close = memchr(raw + start, '}', end - start);
            if (close && (size_t)(close - raw) != end - 1) {
                result = EDIT_MALFORMED; break;
            }
            line->close = close != NULL;
            size_t body_end = close ? (size_t)(close - raw) : end;
            while (body_end > start && isspace((unsigned char)raw[body_end - 1])) body_end--;
            if (body_end > start) {
                if (!eq || eq >= raw + body_end) { result = EDIT_MALFORMED; break; }
                size_t thread_end = (size_t)(eq - raw);
                while (thread_end > start && isspace((unsigned char)raw[thread_end - 1])) thread_end--;
                char *colon = memchr(raw + start, ':', thread_end - start);
                if (colon) {
                    char *last = colon;
                    for (char *p = colon + 1; p < raw + thread_end; p++) if (*p == ':') last = p;
                    if (last + 1 < raw + thread_end && isdigit((unsigned char)last[1])) thread_end = (size_t)(last - raw);
                }
                if (!edit_name_copy(line->thread, sizeof(line->thread), raw + start, thread_end - start)) {
                    result = EDIT_MALFORMED; break;
                }
                line->rule = true;
                line->spec_at = (size_t)(eq - raw) + 1;
                while (line->spec_at < body_end && isspace((unsigned char)raw[line->spec_at])) line->spec_at++;
                line->spec_len = body_end - line->spec_at;
            }
            if (close) { block = SIZE_MAX; owner[0] = 0; }
            continue;
        }
        if (pending != SIZE_MAX) {
            if (end - start != 1 || raw[start] != '{') { result = EDIT_MALFORMED; break; }
            block = pending; line->block = block; line->open = true;
            strcpy(owner, doc->lines[pending].pkg);
            for (size_t i = pending; i < doc->count; i++) {
                strcpy(doc->lines[i].pkg, owner); doc->lines[i].block = block;
            }
            pending = SIZE_MAX;
            continue;
        }
        line->outer = true;
        char *open = memchr(raw + start, '{', end - start);
        char *close = memchr(raw + start, '}', end - start);
        char *block_open = raw[end - 1] == '{' ? raw + end - 1 : NULL;
        size_t pkg_end = eq ? (size_t)(eq - raw) : end;
        if (open && !close) {
            if (open != block_open || (eq && eq > open)) { result = EDIT_MALFORMED; break; }
            line->open = true;
            pkg_end = eq ? (size_t)(eq - raw) : (size_t)(open - raw);
            block = doc->count - 1; line->block = block;
        } else if (open && close) {
            if (!eq || close < open || eq < close) { result = EDIT_MALFORMED; break; }
            pkg_end = (size_t)(open - raw);
            if (!edit_name_copy(line->thread, sizeof(line->thread), open + 1, (size_t)(close - open - 1))) {
                result = EDIT_MALFORMED; break;
            }
            if (block_open) { line->open = true; block = doc->count - 1; line->block = block; }
        } else if (close && !eq) { result = EDIT_MALFORMED; break; }
        while (pkg_end > start && isspace((unsigned char)raw[pkg_end - 1])) pkg_end--;
        if (!edit_name_copy(line->pkg, sizeof(line->pkg), raw + start, pkg_end - start)) {
            result = EDIT_MALFORMED; break;
        }
        line->pkg_at = start; line->pkg_len = pkg_end - start;
        if (line->open) strcpy(owner, line->pkg);
        if (eq) {
            line->rule = true;
            size_t spec_end = line->open ? (size_t)(block_open - raw) : end;
            while (spec_end > (size_t)(eq - raw) && isspace((unsigned char)raw[spec_end - 1])) spec_end--;
            line->spec_at = (size_t)(eq - raw) + 1;
            while (line->spec_at < spec_end && isspace((unsigned char)raw[line->spec_at])) line->spec_at++;
            line->spec_len = spec_end - line->spec_at;
            if (!line->spec_len) line->rule = false;
        }
        if (!line->rule && !line->open) pending = doc->count - 1;
    }
    if (ferror(f)) result = EDIT_IO;
    if ((block != SIZE_MAX || pending != SIZE_MAX) && result == EDIT_OK) result = EDIT_MALFORMED;
    free(raw); fclose(f);
    if (result != EDIT_OK) edit_free(doc);
    return result;
}

static bool edit_replace(EditLine *line, size_t at, size_t len, const char *value) {
    size_t oldlen = strlen(line->raw), value_len = strlen(value);
    if (at > oldlen || len > oldlen - at || value_len > SIZE_MAX - oldlen - 1) return false;
    char *new_raw = malloc(oldlen - len + value_len + 1);
    if (!new_raw) return false;
    memcpy(new_raw, line->raw, at); memcpy(new_raw + at, value, value_len);
    memcpy(new_raw + at + value_len, line->raw + at + len, oldlen - at - len + 1);
    free(line->raw); line->raw = new_raw;
    return true;
}

static bool edit_remove_rule(EditLine *line) {
    size_t comment = edit_comment(line->raw);
    const char *tail = line->raw + comment;
    char replacement[MAX_PKG_LEN + 16];
    if (line->open) snprintf(replacement, sizeof(replacement), "%s { ", line->pkg);
    else if (line->close) strcpy(replacement, "} ");
    else if (*tail) replacement[0] = 0;
    else { line->remove = true; return true; }
    char *raw = malloc(strlen(replacement) + strlen(tail) + 2);
    if (!raw) return false;
    sprintf(raw, "%s%s%s", replacement, tail, strchr(tail, '\n') ? "" : "\n");
    free(line->raw); line->raw = raw;
    return true;
}

static RuleEditResult edit_write(EditDocument *doc, const char *append) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.edit.XXXXXX", doc->path) >= (int)sizeof(tmp)) return EDIT_IO;
    int fd = mkstemp(tmp);
    if (fd < 0) return EDIT_IO;
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); unlink(tmp); return EDIT_IO; }
    bool ok = fchmod(fd, doc->st.st_mode & 0777) == 0;
    if (geteuid() == 0 && fchown(fd, doc->st.st_uid, doc->st.st_gid)) ok = false;
    bool newline = true;
    for (size_t i = 0; i < doc->count && ok; i++) {
        if (doc->lines[i].remove) continue;
        const char *raw = doc->lines[i].raw; size_t len = strlen(raw);
        if (len && fwrite(raw, 1, len, f) != len) ok = false;
        if (len) newline = raw[len - 1] == '\n';
    }
    if (append && *append && ok) {
        if (!newline && fputc('\n', f) == EOF) ok = false;
        if (fputs(append, f) == EOF) ok = false;
    }
    if (fflush(f) || fsync(fd)) ok = false;
    if (fclose(f)) ok = false;
    struct stat current;
    bool conflict = stat(doc->path, &current) || current.st_dev != doc->st.st_dev ||
        current.st_ino != doc->st.st_ino || current.st_size != doc->st.st_size ||
        current.st_mtim.tv_sec != doc->st.st_mtim.tv_sec || current.st_mtim.tv_nsec != doc->st.st_mtim.tv_nsec;
    if (!ok || conflict || rename(tmp, doc->path)) {
        unlink(tmp); return conflict ? EDIT_CONFLICT : EDIT_IO;
    }
    return EDIT_OK;
}

static RuleEditResult rule_edit_file(const char *path, const char *pkg, const char *thread,
                                     const char *cpus, const char *new_pkg, bool all) {
    EditDocument doc; RuleEditResult result = edit_read(path, &doc);
    if (result != EDIT_OK) return result;
    bool found = false, renamed = new_pkg != NULL;
    if (renamed) {
        for (size_t i = 0; i < doc.count; i++) {
            if (!strcmp(doc.lines[i].pkg, new_pkg)) { edit_free(&doc); return EDIT_CONFLICT; }
        }
    }
    char append[MAX_PKG_LEN + MAX_THREAD_LEN + 100] = {0};
    for (size_t i = 0; i < doc.count; i++) {
        EditLine *line = &doc.lines[i];
        if (strcmp(line->pkg, pkg)) continue;
        if (renamed) {
            found = true;
            if (line->outer && !edit_replace(line, line->pkg_at, line->pkg_len, new_pkg)) { result = EDIT_IO; break; }
        } else if (all) {
            found = true; line->remove = true;
        } else if (line->rule && !strcmp(line->thread, thread)) {
            if (cpus && !found) {
                if (!edit_replace(line, line->spec_at, line->spec_len, cpus)) { result = EDIT_IO; break; }
            } else if (!edit_remove_rule(line)) { result = EDIT_IO; break; }
            found = true;
        }
    }
    if (!found && result == EDIT_OK) {
        if (cpus) {
            if (*thread) snprintf(append, sizeof(append), "%s{%s}=%s\n", pkg, thread, cpus);
            else snprintf(append, sizeof(append), "%s=%s\n", pkg, cpus);
        } else result = EDIT_NOT_FOUND;
    }
    if (result == EDIT_OK) result = edit_write(&doc, append);
    edit_free(&doc); return result;
}
#endif
