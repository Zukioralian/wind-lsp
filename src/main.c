#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_DOCS  64
#define MAX_SYMS  4096
#define MAX_FILES 256

typedef struct {
    char uri[1024];
    char path[1024];
    char *text;
} Doc;

typedef struct {
    char name[128];
    char uri[1024];
    char sig[512];
    int  line;      /* 0-based */
    int  col;       /* UTF-16 units from line start */
    int  name_len;  /* bytes, ASCII identifiers only */
    int  kind;      /* LSP CompletionItemKind */
} Sym;

typedef struct {
    char uri[1024];
    char path[1024];
    char *text;
    int from_package; /* installed snapshot: rename must not edit it */
} SrcFile;

typedef struct {
    char *s;
    size_t len;
    size_t cap;
} Buf;

static Doc g_docs[MAX_DOCS];
static int g_ndocs = 0;
static char g_wind_bin[512] = "wind";
static Sym g_syms[MAX_SYMS];
static int g_nsyms = 0;
static SrcFile g_files[MAX_FILES];
static int g_nfiles = 0;
static char g_root[1024] = {0};
static char g_id_json[512] = "null";
static int g_has_id = 0;

/* ---------- growable output buffer ---------- */

static void buf_reserve(Buf *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return;
    size_t nc = b->cap ? b->cap : 1024;
    while (nc < b->len + extra + 1) nc *= 2;
    char *ns = realloc(b->s, nc);
    if (!ns) exit(1);
    b->s = ns;
    b->cap = nc;
    b->s[b->len] = '\0';
}

static void buf_addn(Buf *b, const char *s, size_t n) {
    buf_reserve(b, n);
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = '\0';
}

static void buf_adds(Buf *b, const char *s) {
    buf_addn(b, s, strlen(s));
}

static void buf_addf(Buf *b, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0) {
        buf_reserve(b, (size_t)n);
        vsnprintf(b->s + b->len, (size_t)n + 1, fmt, ap2);
        b->len += (size_t)n;
    }
    va_end(ap2);
}

static void buf_json_str(Buf *b, const char *s) {
    buf_adds(b, "\"");
    for (const char *p = s ? s : ""; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"') buf_adds(b, "\\\"");
        else if (c == '\\') buf_adds(b, "\\\\");
        else if (c == '\n') buf_adds(b, "\\n");
        else if (c == '\r') buf_adds(b, "\\r");
        else if (c == '\t') buf_adds(b, "\\t");
        else if (c < 0x20) buf_addf(b, "\\u%04x", c);
        else buf_addn(b, (const char *)p, 1);
    }
    buf_adds(b, "\"");
}

static void send_buf(Buf *b) {
    printf("Content-Length: %zu\r\n\r\n%s", b->len, b->s ? b->s : "");
    fflush(stdout);
    free(b->s);
    b->s = NULL;
    b->len = b->cap = 0;
}

static void send_msg(const char *json) {
    size_t len = strlen(json);
    printf("Content-Length: %zu\r\n\r\n%s", len, json);
    fflush(stdout);
}

static char *read_msg(void) {
    char line[512];
    size_t clen = 0;
    while (fgets(line, sizeof line, stdin)) {
        if (!strcmp(line, "\r\n") || !strcmp(line, "\n")) break;
        if (!strncasecmp(line, "Content-Length:", 15))
            clen = (size_t)strtoull(line + 15, NULL, 10);
    }
    if (clen == 0) return NULL;
    char *buf = malloc(clen + 1);
    if (!buf) return NULL;
    size_t got = 0;
    while (got < clen) {
        size_t r = fread(buf + got, 1, clen - got, stdin);
        if (r == 0) { free(buf); return NULL; }
        got += r;
    }
    buf[clen] = '\0';
    return buf;
}

/* ---------- minimal JSON extraction ---------- */

static const char *json_find_key(const char *json, const char *key) {
    char pat[128];
    if (!json || !key) return NULL;
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = json;
    while ((p = strstr(p, pat)) != NULL) {
        p += strlen(pat);
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (*p == ':') {
            p++;
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
            return p;
        }
    }
    return NULL;
}

static int hex4(const char *p) {
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return -1;
        v = (v << 4) | d;
    }
    return v;
}

/* Writes UTF-8 for codepoint cp at dst, returns bytes written. */
static int put_utf8(unsigned cp, char *dst) {
    if (cp < 0x80) { dst[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        dst[0] = (char)(0xC0 | (cp >> 6));
        dst[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        dst[0] = (char)(0xE0 | (cp >> 12));
        dst[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    dst[0] = (char)(0xF0 | (cp >> 18));
    dst[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    dst[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    dst[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* Decodes a \uXXXX escape (possibly a surrogate pair) at p (pointing at 'u').
   Advances *pp past the sequence and returns bytes written, or 0 on error. */
static int decode_uescape(const char *p, const char **pp, char *dst) {
    if (p[0] != 'u') return 0;
    int cp = hex4(p + 1);
    if (cp < 0) return 0;
    const char *q = p + 5;
    if (cp >= 0xD800 && cp <= 0xDBFF && q[0] == '\\' && q[1] == 'u') {
        int lo = hex4(q + 2);
        if (lo >= 0xDC00 && lo <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            q += 6;
        }
    }
    *pp = q;
    if (cp < 0 || cp > 0x10FFFF) return 0;
    return put_utf8((unsigned)cp, dst);
}

static int json_get_str(const char *json, const char *key, char *out, size_t sz) {
    const char *p = json_find_key(json, key);
    if (!p || *p != '"') return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < sz) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'u') {
                const char *np = p;
                char tmp[4];
                int n = decode_uescape(p, &np, tmp);
                if (n > 0 && i + (size_t)n + 1 <= sz) {
                    memcpy(out + i, tmp, (size_t)n);
                    i += (size_t)n;
                    p = np;
                } else {
                    p++;
                }
            } else {
                if (*p == 'n') out[i++] = '\n';
                else if (*p == 'r') out[i++] = '\r';
                else if (*p == 't') out[i++] = '\t';
                else if (*p == 'b') out[i++] = '\b';
                else if (*p == 'f') out[i++] = '\f';
                else out[i++] = *p;
                p++;
            }
        } else {
            out[i++] = *p++;
        }
    }
    out[i] = '\0';
    return 1;
}

static char *json_get_str_alloc(const char *json, const char *key) {
    const char *p = json_find_key(json, key);
    if (!p || *p != '"') return NULL;
    p++;
    size_t cap = 4096, len = 0;
    char *out = malloc(cap);
    if (!out) return NULL;
    while (*p && *p != '"') {
        if (len + 8 >= cap) { cap *= 2; out = realloc(out, cap); if (!out) return NULL; }
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'u') {
                const char *np = p;
                char tmp[4];
                int n = decode_uescape(p, &np, tmp);
                if (n > 0) {
                    memcpy(out + len, tmp, (size_t)n);
                    len += (size_t)n;
                    p = np;
                } else {
                    p++;
                }
            } else {
                if (*p == 'n') out[len++] = '\n';
                else if (*p == 'r') out[len++] = '\r';
                else if (*p == 't') out[len++] = '\t';
                else out[len++] = *p;
                p++;
            }
        } else {
            out[len++] = *p++;
        }
    }
    out[len] = '\0';
    return out;
}

static int json_get_int(const char *json, const char *key) {
    const char *p = json_find_key(json, key);
    if (!p || (!isdigit((unsigned char)*p) && *p != '-')) return -1;
    return atoi(p);
}

static int json_get_bool(const char *json, const char *key) {
    const char *p = json_find_key(json, key);
    if (!p) return -1;
    if (!strncmp(p, "true", 4)) return 1;
    if (!strncmp(p, "false", 5)) return 0;
    return -1;
}

/* ---------- UTF-8 / UTF-16 positions ---------- */

static int utf8_seq_len(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static unsigned utf8_cp(const unsigned char *s, int n) {
    if (n == 1) return s[0];
    if (n == 2) return ((unsigned)(s[0] & 0x1F) << 6) | (unsigned)(s[1] & 0x3F);
    if (n == 3) return ((unsigned)(s[0] & 0x0F) << 12) | ((unsigned)(s[1] & 0x3F) << 6) |
                       (unsigned)(s[2] & 0x3F);
    return ((unsigned)(s[0] & 0x07) << 18) | ((unsigned)(s[1] & 0x3F) << 12) |
           ((unsigned)(s[2] & 0x3F) << 6) | (unsigned)(s[3] & 0x3F);
}

static const char *line_start_at(const char *text, int line) {
    const char *p = text ? text : "";
    while (line > 0 && *p) {
        if (*p == '\n') line--;
        p++;
    }
    return p;
}

/* LSP position (line, UTF-16 character) to a byte pointer into text. */
static const char *pos_to_ptr(const char *text, int line, int character) {
    const char *p = text ? text : "";
    int l = 0;
    while (l < line && *p) {
        if (*p == '\n') l++;
        p++;
    }
    if (l < line) return p + strlen(p);
    int units = 0;
    while (*p && *p != '\n' && *p != '\r') {
        int n = utf8_seq_len((unsigned char)*p);
        int k = 0;
        while (k < n && p[k] && p[k] != '\n' && p[k] != '\r') k++;
        int w = 1;
        if (k == 4) {
            unsigned cp = utf8_cp((const unsigned char *)p, k);
            w = cp >= 0x10000 ? 2 : 1;
        }
        if (units + w > character) break;
        units += w;
        p += k;
    }
    return p;
}

/* UTF-16 column of byte pointer at inside its line. */
static int col16(const char *line_start, const char *at) {
    int units = 0;
    const char *p = line_start;
    while (p < at && *p && *p != '\n' && *p != '\r') {
        int n = utf8_seq_len((unsigned char)*p);
        int k = 0;
        while (k < n && p[k] && p[k] != '\n' && p[k] != '\r') k++;
        if (k == 4) {
            unsigned cp = utf8_cp((const unsigned char *)p, k);
            units += cp >= 0x10000 ? 2 : 1;
        } else {
            units += 1;
        }
        p += k;
    }
    return units;
}

static void offset_to_pos(const char *text, size_t off, int *line, int *character) {
    int ln = 0;
    const char *ls = text ? text : "";
    const char *end = ls + off;
    if (end > ls + strlen(ls)) end = ls + strlen(ls);
    for (const char *p = ls; p < end; p++)
        if (*p == '\n') { ln++; ls = p + 1; }
    *line = ln;
    *character = col16(ls, end);
}

static int is_ident(unsigned char c) {
    return isalnum(c) || c == '_';
}

/* Identifier around a byte position in text (UTF-16 aware entry point). */
static size_t word_at_pos(const char *text, int line, int ch, char *word, size_t sz) {
    const char *p = pos_to_ptr(text, line, ch);
    const char *start = p;
    while (start > text && is_ident((unsigned char)start[-1])) start--;
    const char *end = p;
    while (is_ident((unsigned char)*end)) end++;
    /* A cursor right after the last letter still belongs to the word. */
    size_t n = (size_t)(end - start);
    if (n >= sz) n = sz - 1;
    memcpy(word, start, n);
    word[n] = '\0';
    return n;
}

/* ---------- workspace index ---------- */

static void index_drop_uri(const char *uri) {
    for (int i = 0; i < g_nfiles; i++) {
        if (!strcmp(g_files[i].uri, uri)) {
            free(g_files[i].text);
            memmove(&g_files[i], &g_files[i + 1], (size_t)(g_nfiles - i - 1) * sizeof(SrcFile));
            g_nfiles--;
            break;
        }
    }
    int w = 0;
    for (int i = 0; i < g_nsyms; i++) {
        if (strcmp(g_syms[i].uri, uri) != 0) {
            if (w != i) g_syms[w] = g_syms[i];
            w++;
        }
    }
    g_nsyms = w;
}

static void add_sym(int kind, const char *name, size_t name_len, const char *uri,
                    int line, int col, const char *sig) {
    if (g_nsyms >= MAX_SYMS) return;
    Sym *s = &g_syms[g_nsyms++];
    if (name_len >= sizeof s->name) name_len = sizeof s->name - 1;
    memcpy(s->name, name, name_len);
    s->name[name_len] = '\0';
    snprintf(s->uri, sizeof s->uri, "%s", uri);
    snprintf(s->sig, sizeof s->sig, "%s", sig ? sig : "");
    s->line = line;
    s->col = col;
    s->name_len = (int)name_len;
    s->kind = kind;
}

static int symbol_kind(int completion_kind) {
    switch (completion_kind) {
        case 3: return 12;  /* function */
        case 7: return 5;   /* class */
        case 8: return 11;  /* interface */
        case 22: return 23; /* struct */
        default: return 13; /* variable */
    }
}

/* The last identifier before '=' is the name, even in
   global Channel<unique<int.list>>.messages or global var messages. */
static const char *global_name(const char *p) {
    const char *end = p + strcspn(p, "=\r\n/}");
    while (end > p && isspace((unsigned char)end[-1])) end--;
    if (end > p && end[-1] == ']') {
        while (end > p && end[-1] != '[') end--;
        if (end > p) end--;
    }
    const char *name = end;
    while (name > p && is_ident((unsigned char)name[-1])) name--;
    return name > p && name < end ? name : NULL;
}

static void parse_syms(const char *uri, const char *text) {
    if (!text) return;
    int ln = 0, block_comment = 0;
    for (const char *ls = text; *ls; ln++) {
        const char *le = ls + strcspn(ls, "\n");
        for (const char *q = ls; q < le; q++) {
            if (block_comment) {
                if (!strncmp(q, "*/", 2)) { block_comment = 0; q++; }
                continue;
            }
            if (!strncmp(q, "//", 2)) break;
            if (!strncmp(q, "/*", 2)) { block_comment = 1; q++; continue; }
            if (*q == '"') {
                while (++q < le && *q != '"')
                    if (*q == '\\' && q + 1 < le) q++;
                if (q == le) break;
                continue;
            }
            if (q > ls && (is_ident((unsigned char)q[-1]) || q[-1] == '.')) continue;
            int kind;
            const char *name;
            const char *decl = q;
            if (!strncmp(q, "worker", 6) && isblank((unsigned char)q[6]))
                decl = q + 6 + strspn(q + 6, " \t");
            if (!strncmp(decl, "func.", 5)) { kind = 3; name = decl + 5; }
            else if (!strncmp(q, "class.", 6)) { kind = 7; name = q + 6; }
            else if (!strncmp(q, "interface.", 10)) { kind = 8; name = q + 10; }
            else if (!strncmp(q, "struct.", 7)) { kind = 22; name = q + 7; }
            else if (!strncmp(q, "global", 6) && isblank((unsigned char)q[6])) {
                kind = 6;
                name = global_name(q + 6 + strspn(q + 6, " \t"));
            } else continue;
            if (!name || !is_ident((unsigned char)*name)) continue;
            const char *end = name;
            while (is_ident((unsigned char)*end)) end++;
            const char *se = kind == 6 ? end : end + strcspn(end, "{\r\n/");
            while (se > end && isblank((unsigned char)se[-1])) se--;
            char sig[512];
            size_t len = (size_t)(se - q);
            if (len >= sizeof sig) len = sizeof sig - 1;
            memcpy(sig, q, len);
            sig[len] = '\0';
            add_sym(kind, name, (size_t)(end - name), uri, ln, col16(ls, name), sig);
            q = end - 1;
        }
        if (!*le) break;
        ls = le + 1;
    }
}

static void index_upsert(const char *uri, const char *path, const char *text) {
    index_drop_uri(uri);
    if (g_nfiles >= MAX_FILES || !text) return;
    SrcFile *f = &g_files[g_nfiles++];
    f->from_package = 0;
    snprintf(f->uri, sizeof f->uri, "%s", uri);
    snprintf(f->path, sizeof f->path, "%s", path ? path : "");
    f->text = malloc(strlen(text) + 1);
    if (!f->text) { g_nfiles--; return; }
    strcpy(f->text, text);
    parse_syms(uri, text);
}

static char *read_whole_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || sz > 4 * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static void path_to_uri(const char *path, char *uri, size_t sz) {
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    const char *prefix = "file://";
    while (*prefix && j + 1 < sz) uri[j++] = *prefix++;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        unsigned char c = *p;
        if (isalnum(c) || strchr("/-._~!$&'()*+,;=:@", c)) {
            if (j + 1 >= sz) break;
            uri[j++] = (char)c;
        } else {
            if (j + 3 >= sz) break;
            uri[j++] = '%';
            uri[j++] = hex[c >> 4];
            uri[j++] = hex[c & 15];
        }
    }
    uri[j] = '\0';
}

/* file:// URI to a filesystem path, percent-decoding included.
   Plain paths pass through unchanged. */
static void uri_to_path(const char *uri, char *path, size_t sz) {
    const char *p = uri;
    if (!strncmp(p, "file://localhost/", 17)) p += 16;
    else if (!strncmp(p, "file://", 7)) p += 7;
    size_t j = 0;
    while (*p && j + 1 < sz) {
        if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char tmp[3] = {p[1], p[2], '\0'};
            path[j++] = (char)strtol(tmp, NULL, 16);
            p += 3;
        } else {
            path[j++] = *p++;
        }
    }
    path[j] = '\0';
}

static Doc *find_doc(const char *uri) {
    for (int i = 0; i < g_ndocs; i++)
        if (!strcmp(g_docs[i].uri, uri)) return &g_docs[i];
    return NULL;
}

static void walk_dir(const char *dir, int depth) {
    if (depth > 8) return;
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char path[2048];
        if (snprintf(path, sizeof path, "%s/%s", dir, de->d_name) >= (int)sizeof path) continue;
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (!strcmp(de->d_name, "node_modules") || !strcmp(de->d_name, "target") ||
                !strcmp(de->d_name, "build"))
                continue;
            walk_dir(path, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
            size_t l = strlen(path);
            if (l > 4 && !strcmp(path + l - 4, ".wnd")) {
                char uri[1024];
                path_to_uri(path, uri, sizeof uri);
                Doc *open = find_doc(uri);
                if (open && open->text) {
                    index_upsert(uri, path, open->text);
                } else {
                    char *txt = read_whole_file(path);
                    if (txt) {
                        index_upsert(uri, path, txt);
                        free(txt);
                    }
                }
            }
        }
        if (g_nfiles >= MAX_FILES) break;
    }
    closedir(dp);
}

static void index_packages(const char *root);

static void index_build(const char *root) {
    while (g_nfiles > 0) {
        g_nfiles--;
        free(g_files[g_nfiles].text);
        g_files[g_nfiles].text = NULL;
    }
    g_nsyms = 0;
    if (root && root[0]) walk_dir(root, 0);
    index_packages(root);
    /* Make sure every open buffer is indexed even outside the workspace. */
    for (int i = 0; i < g_ndocs; i++) {
        if (!g_docs[i].text) continue;
        index_upsert(g_docs[i].uri, g_docs[i].path, g_docs[i].text);
    }
}

/* ---------- installed wndpkg packages ---------- */

#define MAX_PKGS 64
static char g_pkg_names[MAX_PKGS][128];
static int g_npkgs = 0;

static void index_upsert_package(const char *uri, const char *path, const char *text) {
    index_upsert(uri, path, text);
    for (int i = 0; i < g_nfiles; i++)
        if (!strcmp(g_files[i].uri, uri)) g_files[i].from_package = 1;
}

static void walk_package_dir(const char *dir, int depth) {
    if (depth > 4 || g_nfiles >= MAX_FILES) return;
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char path[2048];
        if (snprintf(path, sizeof path, "%s/%s", dir, de->d_name) >= (int)sizeof path)
            continue;
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            walk_package_dir(path, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
            size_t l = strlen(path);
            if (l > 4 && !strcmp(path + l - 4, ".wnd")) {
                char uri[1024];
                path_to_uri(path, uri, sizeof uri);
                char *txt = read_whole_file(path);
                if (txt) {
                    index_upsert_package(uri, path, txt);
                    free(txt);
                }
            }
        }
        if (g_nfiles >= MAX_FILES) break;
    }
    closedir(dp);
}

/* Native packages declare their functions in wind.toml instead of .wnd
   sources. Index those names so completion, hover and definition work
   for them; the location points at the declaration in the manifest. */
static void index_native_manifest(const char *dir) {
    char path[2048];
    snprintf(path, sizeof path, "%.2000s/wind.toml", dir);
    char *toml = read_whole_file(path);
    if (!toml) return;
    char uri[1024];
    path_to_uri(path, uri, sizeof uri);
    const char *funcs = strstr(toml, "functions");
    if (!funcs) { free(toml); return; }
    const char *p = funcs;
    while ((p = strstr(p, "name")) != NULL) {
        const char *q = p + 4;
        while (*q == ' ' || *q == '\t') q++;
        if (*q != '=') { p = q; continue; }
        q++;
        while (*q == ' ' || *q == '\t') q++;
        if (*q != '"') { p = q; continue; }
        const char *name_start = ++q;
        const char *name_end = strchr(q, '"');
        if (!name_end) break;
        /* Only function entries carry params and a result nearby. */
        const char *entry_end = strchr(name_end, '}');
        const char *params = strstr(name_end, "params");
        if (!entry_end || !params || params > entry_end) {
            p = name_end + 1;
            continue;
        }
        char name[128];
        size_t nl = (size_t)(name_end - name_start);
        if (nl >= sizeof name) nl = sizeof name - 1;
        memcpy(name, name_start, nl);
        name[nl] = '\0';
        char param_list[256] = {0};
        const char *lb = strchr(params, '[');
        const char *rb = lb ? strchr(lb, ']') : NULL;
        if (lb && rb && rb < entry_end) {
            size_t j = 0;
            for (const char *t = lb + 1; t < rb && j + 1 < sizeof param_list; t++)
                if (*t != '"') param_list[j++] = *t;
            param_list[j] = '\0';
        }
        char result[64] = "void";
        const char *res = strstr(name_end, "result");
        if (res && res < entry_end) {
            const char *rq = strchr(res, '"');
            const char *rq2 = rq ? strchr(rq + 1, '"') : NULL;
            if (rq && rq2 && rq2 < entry_end) {
                size_t rl = (size_t)(rq2 - rq - 1);
                if (rl >= sizeof result) rl = sizeof result - 1;
                memcpy(result, rq + 1, rl);
                result[rl] = '\0';
            }
        }
        char threading[32] = {0};
        const char *thr = strstr(name_end, "threading");
        if (thr && thr < entry_end) {
            const char *tq = strchr(thr, '"');
            const char *tq2 = tq ? strchr(tq + 1, '"') : NULL;
            if (tq && tq2 && tq2 < entry_end) {
                size_t tl = (size_t)(tq2 - tq - 1);
                if (tl >= sizeof threading) tl = sizeof threading - 1;
                memcpy(threading, tq + 1, tl);
                threading[tl] = '\0';
            }
        }
        char sig[512];
        if (threading[0])
            snprintf(sig, sizeof sig, "func.%s(%s) -> %s (%s)",
                     name, param_list, result, threading);
        else
            snprintf(sig, sizeof sig, "func.%s(%s) -> %s", name, param_list, result);
        int ln, col;
        offset_to_pos(toml, (size_t)(name_start - toml), &ln, &col);
        add_sym(3, name, strlen(name), uri, ln, col, sig);
        p = entry_end + 1;
    }
    free(toml);
}

static int is_hex64(const char *s) {
    if (strlen(s) != 64) return 0;
    for (int i = 0; i < 64; i++)
        if (!isxdigit((unsigned char)s[i])) return 0;
    return 1;
}

static void index_one_package(const char *name, const char *sha) {
    if (!name[0] || !is_hex64(sha)) return;
    if (g_npkgs < MAX_PKGS)
        snprintf(g_pkg_names[g_npkgs++], sizeof g_pkg_names[0], "%.127s", name);
    char candidates[4][2048];
    int ncand = 0;
    const char *store = getenv("WNDPKG_STORE");
    if (store && store[0]) {
        snprintf(candidates[ncand++], sizeof candidates[0],
                 "%s/objects/sha256/%s", store, sha);
        snprintf(candidates[ncand++], sizeof candidates[0],
                 "%s/packages/objects/sha256/%s", store, sha);
    }
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && xdg[0])
        snprintf(candidates[ncand++], sizeof candidates[0],
                 "%s/wind/packages/objects/sha256/%s", xdg, sha);
    const char *home = getenv("HOME");
    if (home && home[0] && ncand < 4)
        snprintf(candidates[ncand++], sizeof candidates[0],
                 "%s/.local/share/wind/packages/objects/sha256/%s", home, sha);
    for (int i = 0; i < ncand; i++) {
        struct stat st;
        if (stat(candidates[i], &st) == 0 && S_ISDIR(st.st_mode)) {
            walk_package_dir(candidates[i], 0);
            index_native_manifest(candidates[i]);
            return;
        }
    }
}

/* Reads wind.lock in the workspace root and indexes every installed
   package snapshot from the wndpkg store. Package files are marked so
   rename never edits them. */
static void index_packages(const char *root) {
    g_npkgs = 0;
    if (!root || !root[0]) return;
    char lock_path[2048];
    snprintf(lock_path, sizeof lock_path, "%s/wind.lock", root);
    char *lock = read_whole_file(lock_path);
    if (!lock) return;
    char name[128] = {0}, sha[128] = {0};
    int in_package = 0;
    for (char *line = lock; line && *line; ) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        char *t = line;
        while (*t == ' ' || *t == '\t') t++;
        if (!strncmp(t, "[[package]]", 11) ||
            (t[0] == '[' && in_package)) {
            if (in_package && name[0]) index_one_package(name, sha);
            in_package = !strncmp(t, "[[package]]", 11);
            name[0] = sha[0] = '\0';
        } else if (in_package) {
            char key[32] = {0}, value[128] = {0};
            if (sscanf(t, "%31[^ =] = \"%127[^\"]\"", key, value) == 2) {
                if (!strcmp(key, "name"))
                    snprintf(name, sizeof name, "%.127s", value);
                else if (!strcmp(key, "sha256"))
                    snprintf(sha, sizeof sha, "%.127s", value);
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    if (in_package && name[0]) index_one_package(name, sha);
    free(lock);
}

static Sym *find_sym(const char *name, const char *prefer_uri, int want_kind) {
    Sym *best = NULL;
    for (int i = 0; i < g_nsyms; i++) {
        if (strcmp(g_syms[i].name, name) != 0) continue;
        if (want_kind && g_syms[i].kind != want_kind) continue;
        if (prefer_uri && !strcmp(g_syms[i].uri, prefer_uri)) return &g_syms[i];
        if (!best) best = &g_syms[i];
    }
    return best;
}

static void buf_location(Buf *b, const char *uri, int line, int col, int len) {
    buf_adds(b, "{\"uri\":");
    buf_json_str(b, uri);
    buf_addf(b, ",\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
                "\"end\":{\"line\":%d,\"character\":%d}}}",
             line, col, line, col + len);
}

static Doc *find_or_add_doc(const char *uri) {
    Doc *d = find_doc(uri);
    if (d) return d;
    if (g_ndocs >= MAX_DOCS) return NULL;
    d = &g_docs[g_ndocs++];
    snprintf(d->uri, sizeof d->uri, "%s", uri);
    uri_to_path(uri, d->path, sizeof d->path);
    d->text = NULL;
    return d;
}

/* ---------- diagnostics ---------- */

static void publish_diagnostics(Doc *d) {
    if (!d || !d->text) return;
    int in_p[2], out_p[2];
    if (pipe(in_p) != 0 || pipe(out_p) != 0) return;

    pid_t pid = fork();
    if (pid == 0) {
        dup2(in_p[0], STDIN_FILENO);
        dup2(out_p[1], STDOUT_FILENO);
        dup2(out_p[1], STDERR_FILENO);
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        execlp(g_wind_bin, g_wind_bin, "check", "--stdin", "--diag-json", d->path, NULL);
        _exit(127);
    }
    close(in_p[0]);
    close(out_p[1]);

    /* Write the document and drain diagnostics at the same time. Writing
       first deadlocks once both sides fill their pipe buffers. */
    size_t tlen = strlen(d->text);
    size_t w = 0, n = 0, cap = 262144;
    char *diag_buf = malloc(cap);
    if (!diag_buf) {
        close(in_p[1]);
        close(out_p[0]);
        waitpid(pid, NULL, 0);
        return;
    }
    fcntl(in_p[1], F_SETFL, O_NONBLOCK);
    fcntl(out_p[0], F_SETFL, O_NONBLOCK);
    int writing = tlen > 0, reading = 1;
    if (!writing) close(in_p[1]);
    while (writing || reading) {
        struct pollfd pf[2] = {
            {writing ? in_p[1] : -1, POLLOUT, 0},
            {reading ? out_p[0] : -1, POLLIN, 0},
        };
        if (poll(pf, 2, -1) < 0) break;
        if (writing && (pf[0].revents & (POLLOUT | POLLERR | POLLHUP))) {
            ssize_t r = write(in_p[1], d->text + w, tlen - w);
            if (r > 0) w += (size_t)r;
            if (r <= 0 || w >= tlen) {
                close(in_p[1]);
                writing = 0;
            }
        }
        if (reading && (pf[1].revents & (POLLIN | POLLERR | POLLHUP))) {
            if (n + 65536 + 1 > cap) {
                cap *= 2;
                char *nb = realloc(diag_buf, cap);
                if (!nb) break;
                diag_buf = nb;
            }
            ssize_t r = read(out_p[0], diag_buf + n, cap - 1 - n);
            if (r > 0) n += (size_t)r;
            else if (r == 0 || (pf[1].revents & (POLLERR | POLLHUP))) reading = 0;
        }
    }
    if (writing) close(in_p[1]);
    diag_buf[n] = '\0';
    close(out_p[0]);
    waitpid(pid, NULL, 0);

    Buf b = {0};
    buf_adds(&b, "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":");
    buf_json_str(&b, d->uri);
    buf_adds(&b, ",\"diagnostics\":[");

    int first = 1;
    char *line = diag_buf;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (line[0] == '{') {
            const char *range = json_find_key(line, "range");
            if (!range) range = line;
            int ln = json_get_int(range, "line");
            int col = json_get_int(range, "column");
            if (col < 0) col = json_get_int(range, "col");
            int end_line = json_get_int(range, "endLine");
            int end_col = json_get_int(range, "endColumn");
            int sev = 1;
            char sevs[32] = {0};
            if (json_get_str(line, "severity", sevs, sizeof sevs) && !strcmp(sevs, "warning"))
                sev = 2;
            char msg[1024] = {0};
            if (json_get_str(line, "message", msg, sizeof msg)) {
                if (ln > 0) ln--; else ln = 0;
                col = col > 0 ? col - 1 : 0;
                const char *ls = line_start_at(d->text, ln);
                size_t len = strcspn(ls, "\r\n");
                const char *at = ls + ((size_t)col > len ? len : (size_t)col);
                int start16 = col16(ls, at);
                int end16;
                /* Wind uses one-based UTF-8 byte columns, exclusive end.
                   A zero end means the compiler supplied only a location. */
                if (end_line > ln && end_col > 0) {
                    end_line--;
                    end_col--;
                    const char *es = line_start_at(d->text, end_line);
                    size_t elen = strcspn(es, "\r\n");
                    if ((size_t)end_col > elen) end_col = (int)elen;
                    end16 = col16(es, es + end_col);
                    if (end_line == ln && end16 < start16) end16 = start16;
                } else {
                    end_line = ln;
                    const char *we = at;
                    while (is_ident((unsigned char)*we)) we++;
                    if (we == at && at < ls + len) we++;
                    end16 = col16(ls, we);
                }
                buf_addf(&b, "%s{\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
                             "\"end\":{\"line\":%d,\"character\":%d}},"
                             "\"severity\":%d,\"source\":\"wind\",\"message\":",
                         first ? "" : ",", ln, start16, end_line, end16, sev);
                buf_json_str(&b, msg);
                char code[32];
                if (json_get_str(line, "code", code, sizeof code)) {
                    buf_adds(&b, ",\"code\":");
                    buf_json_str(&b, code);
                }
                buf_adds(&b, "}");
                first = 0;
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    buf_adds(&b, "]}}");
    free(diag_buf);
    send_buf(&b);
}

/* ---------- completion ---------- */

static void handle_completion(Doc *d, int line, int ch) {
    static const char *kw[] = {
        "func.", "worker func.", "global ", "var ", "const ", "int.", "str.", "frac.", "bool.",
        "i32.", "u32.", "u8.", "void", "true", "false", "int.list.", "str.list.", "dict[",
        "use ", "take ", "from ", "if ", "else ", "while ", "for ", "in ", "repeat ",
        "loop ", "break", "continue", "return ", "try ", "catch ", "throw ", "defer ",
        "defer.func ", "struct.", "class.", "interface.", "constructor(", "self.", "super.",
        "public ", "private ", "protected ", "static ", "abstract ", "override ",
        "export func.", "extern func.", "with lock ", "as ",
        "Channel<", "Atomic<", "Mutex<", "Condvar", "unique<", "borrow<", "borrow_mut<",
        "frozen<", "move(", "freeze(", "thread.spawn(", "thread.channel(", "thread.atomic(",
        "thread.mutex(", "thread.condvar()", "thread.current_id()", "thread.cpu_count()",
        "thread.yield()", "thread.stop_requested()", "console.print(", "console.write(",
        "console.error(", "console.flush()", "console.clear()", "console.input(",
        "time.sleep(", "time.now()"
    };
    static const char *methods[] = {
        "join()", "request_stop()", "is_finished()", "send(", "try_send(", "recv()",
        "try_recv(", "close()", "load()", "store(", "exchange(", "compare_exchange(",
        "recover(", "wait()", "notify_one()", "notify_all()"
    };
    /* Complete a namespace even if the user has typed part of the method. */
    const char *receiver = NULL;
    size_t prefix = 0;
    if (d && d->text && line >= 0 && ch >= 0) {
        const char *p = pos_to_ptr(d->text, line, ch);
        while (p > d->text && is_ident((unsigned char)p[-1])) p--;
        if (p > d->text && p[-1] == '.') {
            receiver = p - 1;
            while (receiver > d->text && is_ident((unsigned char)receiver[-1])) receiver--;
            prefix = (size_t)(p - receiver);
        }
    }
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", g_id_json);
    int first = 1;
    for (size_t i = 0; i < sizeof kw / sizeof kw[0]; i++) {
        if (prefix && (strncmp(kw[i], receiver, prefix) || !kw[i][prefix])) continue;
        buf_addf(&b, "%s{\"label\":\"%s\",\"kind\":%d}", first ? "" : ",",
                 kw[i] + prefix, prefix ? 2 : 14);
        first = 0;
    }
    if (prefix && !first) {
        buf_adds(&b, "]}");
        send_buf(&b);
        return;
    }
    if (prefix) {
        for (size_t i = 0; i < sizeof methods / sizeof methods[0]; i++) {
            buf_addf(&b, "%s{\"label\":\"%s\",\"kind\":2}", first ? "" : ",", methods[i]);
            first = 0;
        }
    }
    if (!prefix) {
        for (int i = 0; i < g_npkgs; i++) {
            buf_addf(&b, "%s{\"label\":", first ? "" : ",");
            buf_json_str(&b, g_pkg_names[i]);
            buf_adds(&b, ",\"kind\":9,\"detail\":\"package\"}");
            first = 0;
        }
    }
    /* Local symbols first, then the rest of the workspace. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < g_nsyms; i++) {
            Sym *s = &g_syms[i];
            int local = d && !strcmp(s->uri, d->uri);
            if ((pass == 0) != local) continue;
            /* Skip duplicates already emitted from another file in pass 1. */
            int dup = 0;
            if (!local) {
                for (int j = 0; j < g_nsyms; j++)
                    if (j != i && g_syms[j].kind == s->kind && !strcmp(g_syms[j].name, s->name) &&
                        (d && !strcmp(g_syms[j].uri, d->uri))) { dup = 1; break; }
            }
            if (dup) continue;
            buf_addf(&b, "%s{\"label\":", first ? "" : ",");
            buf_json_str(&b, s->name);
            buf_addf(&b, ",\"kind\":%d,\"detail\":", s->kind);
            buf_json_str(&b, s->sig);
            buf_adds(&b, "}");
            first = 0;
        }
    }
    buf_adds(&b, "]}");
    send_buf(&b);
}

/* ---------- definition / hover ---------- */

static void handle_definition(Doc *d, int line, int ch) {
    char word[128];
    size_t wlen = (d && d->text) ? word_at_pos(d->text, line, ch, word, sizeof word) : 0;
    Sym *s = wlen > 0 ? find_sym(word, d ? d->uri : NULL, 0) : NULL;
    if (!s) {
        char out[640];
        snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", g_id_json);
        send_msg(out);
        return;
    }
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":", g_id_json);
    buf_location(&b, s->uri, s->line, s->col, s->name_len);
    buf_adds(&b, "}");
    send_buf(&b);
}

static void handle_hover(Doc *d, int line, int ch) {
    char word[128];
    size_t wlen = (d && d->text) ? word_at_pos(d->text, line, ch, word, sizeof word) : 0;
    Sym *s = wlen > 0 ? find_sym(word, d->uri, 0) : NULL;
    if (!s) {
        char out[640];
        snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", g_id_json);
        send_msg(out);
        return;
    }
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"contents\":{\"kind\":\"markdown\",\"value\":", g_id_json);
    char md[1024];
    snprintf(md, sizeof md, "```wind\n%s\n```", s->sig);
    buf_json_str(&b, md);
    buf_adds(&b, "}}}");
    send_buf(&b);
}

/* ---------- document symbols ---------- */

static void handle_document_symbol(Doc *d) {
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", g_id_json);
    int first = 1;
    char *disk = NULL;
    if (d && !d->text) disk = read_whole_file(d->path);
    if (d && (d->text || disk)) {
        const char *text = d->text ? d->text : disk;
        /* Parse this buffer alone: temporarily collect symbols via a scan. */
        int before = g_nsyms;
        parse_syms(d->uri, text);
        for (int i = before; i < g_nsyms; i++) {
            Sym *s = &g_syms[i];
            buf_addf(&b, "%s{\"name\":", first ? "" : ",");
            buf_json_str(&b, s->name);
            buf_addf(&b, ",\"detail\":");
            buf_json_str(&b, s->sig);
            buf_addf(&b, ",\"kind\":%d,\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
                         "\"end\":{\"line\":%d,\"character\":%d}},"
                         "\"selectionRange\":{\"start\":{\"line\":%d,\"character\":%d},"
                         "\"end\":{\"line\":%d,\"character\":%d}}}",
                     symbol_kind(s->kind),
                     s->line, s->col, s->line, s->col + s->name_len,
                     s->line, s->col, s->line, s->col + s->name_len);
            first = 0;
        }
        g_nsyms = before; /* discard temporary parse */
    }
    free(disk);
    buf_adds(&b, "]}");
    send_buf(&b);
}

/* ---------- occurrences: references and rename ---------- */

typedef struct {
    int line, col16, len16;
    size_t off;
} Occ;

static int collect_occurrences(const char *text, const char *word, Occ *out, int max) {
    int count = 0;
    if (!text || !word || !word[0]) return 0;
    size_t wl = strlen(word);
    const char *p = text;
    while (*p) {
        /* Mentions in comments and string literals are not references,
           and rename must not rewrite them. */
        if (!strncmp(p, "//", 2)) {
            p += strcspn(p, "\n");
            continue;
        }
        if (!strncmp(p, "/*", 2)) {
            const char *e = strstr(p + 2, "*/");
            if (!e) break;
            p = e + 2;
            continue;
        }
        if (*p == '"') {
            p++;
            while (*p && *p != '"' && *p != '\n') {
                if (*p == '\\' && p[1]) p++;
                p++;
            }
            if (*p == '"') p++;
            continue;
        }
        if (!strncmp(p, word, wl) &&
            (p == text || !is_ident((unsigned char)p[-1])) &&
            !is_ident((unsigned char)p[wl])) {
            if (count >= max) break;
            int ln, ch;
            offset_to_pos(text, (size_t)(p - text), &ln, &ch);
            out[count].off = (size_t)(p - text);
            out[count].line = ln;
            out[count].col16 = ch;
            out[count].len16 = (int)wl; /* identifiers are ASCII */
            count++;
            p += wl;
            continue;
        }
        p++;
    }
    return count;
}

static int word_in(const char *word, const char *const *list, size_t n);

/* ---------- scope resolution for references and rename ---------- */

typedef struct {
    size_t start, end; /* byte offsets, end past the closing brace */
} Span;

static int collect_blocks(const char *text, Span *out, int max) {
    int count = 0;
    size_t stack[256];
    int nstack = 0;
    const char *p = text;
    while (*p) {
        if (!strncmp(p, "//", 2)) { p += strcspn(p, "\n"); continue; }
        if (!strncmp(p, "/*", 2)) {
            const char *e = strstr(p + 2, "*/");
            if (!e) break;
            p = e + 2;
            continue;
        }
        if (*p == '"') {
            p++;
            while (*p && *p != '"' && *p != '\n') {
                if (*p == '\\' && p[1]) p++;
                p++;
            }
            if (*p == '"') p++;
            continue;
        }
        if (*p == '{') {
            if (nstack < 256) stack[nstack++] = (size_t)(p - text);
        } else if (*p == '}' && nstack > 0) {
            if (count < max) {
                out[count].start = stack[--nstack];
                out[count].end = (size_t)(p - text) + 1;
                count++;
            } else {
                nstack--;
            }
        }
        p++;
    }
    return count;
}

typedef struct {
    size_t name_off;
    Span scope;
} LocalDecl;

static int is_type_word(const char *w) {
    static const char *types[] = {
        "int", "str", "frac", "bool", "void", "i32", "u32", "u8", "i64",
        "u64", "list", "dict", "Channel", "Atomic", "Mutex", "Condvar",
        "unique", "borrow", "borrow_mut", "frozen", "var", "const"
    };
    return word_in(w, types, sizeof types / sizeof types[0]) ||
           isupper((unsigned char)w[0]);
}

/* Finds local declarations of word: type.name, var name, parameters and
   loop variables. Top-level func/class/struct/interface names and global
   variables are not local; the symbol index covers those. */
static int find_local_decls(const char *text, const char *word, LocalDecl *out, int max) {
    Span blocks[512];
    int nblocks = collect_blocks(text, blocks, 512);
    int count = 0;
    size_t wl = strlen(word);
    const char *p = text;
    while (*p && count < max) {
        if (!strncmp(p, "//", 2)) { p += strcspn(p, "\n"); continue; }
        if (!strncmp(p, "/*", 2)) {
            const char *e = strstr(p + 2, "*/");
            if (!e) break;
            p = e + 2;
            continue;
        }
        if (*p == '"') {
            p++;
            while (*p && *p != '"' && *p != '\n') {
                if (*p == '\\' && p[1]) p++;
                p++;
            }
            if (*p == '"') p++;
            continue;
        }
        if (strncmp(p, word, wl) != 0 ||
            (p > text && is_ident((unsigned char)p[-1])) ||
            is_ident((unsigned char)p[wl])) {
            p++;
            continue;
        }
        size_t off = (size_t)(p - text);
        /* Previous non-space character and the word before it. */
        const char *prev = p;
        while (prev > text && isblank((unsigned char)prev[-1])) prev--;
        char prev_word[64] = {0};
        int prev_is_dot = prev > text && prev[-1] == '.';
        if (prev > text) {
            const char *we = prev_is_dot ? prev - 1 : prev;
            const char *ws = we;
            while (ws > text && is_ident((unsigned char)ws[-1])) ws--;
            size_t n = (size_t)(we - ws);
            if (n >= sizeof prev_word) n = sizeof prev_word - 1;
            memcpy(prev_word, ws, n);
            prev_word[n] = '\0';
            if (prev_is_dot && we > text && we[-1] == '>')
                snprintf(prev_word, sizeof prev_word, "unique");
        }
        /* A global declaration on this line is not a local one. */
        const char *ls = p;
        while (ls > text && ls[-1] != '\n') ls--;
        int line_global = 0;
        {
            const char *t = ls;
            while (isblank((unsigned char)*t)) t++;
            line_global = !strncmp(t, "global", 6) && isblank((unsigned char)t[6]);
        }
        int is_decl = 0, is_param = 0;
        if (!line_global) {
            if (prev_is_dot && is_type_word(prev_word) &&
                strcmp(prev_word, "func") && strcmp(prev_word, "class") &&
                strcmp(prev_word, "struct") && strcmp(prev_word, "interface"))
                is_decl = 1;
            else if (!prev_is_dot && (!strcmp(prev_word, "var") ||
                                      !strcmp(prev_word, "const") ||
                                      !strcmp(prev_word, "for") ||
                                      !strcmp(prev_word, "catch")))
                is_decl = 1;
        }
        if (is_decl) {
            /* Parameter: inside the parentheses of a func declaration on
               this line, before its body opens. */
            const char *open_paren = NULL;
            for (const char *q = ls; q < p; q++)
                if (*q == '(') open_paren = q;
            if (open_paren && strstr(ls, "func.") && strstr(ls, "func.") < p) {
                const char *brace = strchr(p, '{');
                const char *close_paren = strchr(p, ')');
                if (brace && close_paren && close_paren < brace) is_param = 1;
            }
            Span scope = {0, strlen(text)};
            if (is_param) {
                const char *brace = strchr(p, '{');
                size_t boff = (size_t)(brace - text);
                for (int i = 0; i < nblocks; i++)
                    if (blocks[i].start == boff) scope = blocks[i];
            } else {
                size_t best = (size_t)-1;
                for (int i = 0; i < nblocks; i++)
                    if (blocks[i].start < off && off < blocks[i].end &&
                        blocks[i].end - blocks[i].start < best) {
                        best = blocks[i].end - blocks[i].start;
                        scope = blocks[i];
                    }
            }
            out[count].name_off = off;
            out[count].scope = scope;
            count++;
        }
        p += wl;
    }
    return count;
}

typedef struct {
    int is_local;
    int found;
    LocalDecl local;      /* when is_local */
    Sym *global;          /* when not local */
    int multi_global;     /* several top-level declarations share the name */
} Target;

static Target resolve_target(Doc *d, const char *word, size_t cursor_off) {
    Target t = {0};
    if (!d || !d->text) return t;
    LocalDecl decls[64];
    int n = find_local_decls(d->text, word, decls, 64);
    LocalDecl *best = NULL;
    for (int i = 0; i < n; i++) {
        if (cursor_off >= decls[i].name_off &&
            cursor_off >= decls[i].scope.start &&
            cursor_off < decls[i].scope.end) {
            if (!best || decls[i].scope.end - decls[i].scope.start <
                             best->scope.end - best->scope.start)
                best = &decls[i];
        }
    }
    if (best) {
        t.is_local = 1;
        t.found = 1;
        t.local = *best;
        return t;
    }
    Sym *s = find_sym(word, d->uri, 0);
    if (s) {
        t.found = 1;
        t.global = s;
        int count = 0;
        for (int i = 0; i < g_nsyms; i++)
            if (!strcmp(g_syms[i].name, word)) count++;
        t.multi_global = count > 1;
    }
    return t;
}

/* Whether an occurrence at off in text refers to the target, given the
   local declarations of the same name in that file. */
static int occurrence_matches(const char *text, const char *word, size_t off,
                              const Target *t, int same_file) {
    LocalDecl decls[64];
    int n = find_local_decls(text, word, decls, 64);
    if (t->is_local) {
        if (!same_file) return 0;
        if (off < t->local.name_off || off >= t->local.scope.end) return 0;
        for (int i = 0; i < n; i++) {
            if (decls[i].name_off == t->local.name_off) continue;
            /* A nested redeclaration shadows the target in its scope. */
            if (decls[i].scope.start >= t->local.scope.start &&
                decls[i].scope.end <= t->local.scope.end &&
                off >= decls[i].name_off && off < decls[i].scope.end)
                return 0;
        }
        return 1;
    }
    for (int i = 0; i < n; i++)
        if (off >= decls[i].name_off && off < decls[i].scope.end)
            return 0; /* shadowed by a local declaration */
    return 1;
}

/* With several top-level declarations of one name, only the declaring
   file and files that use its module can refer to the target. */
static int file_can_refer(SrcFile *f, const Target *t) {
    if (!t->multi_global || !t->global) return 1;
    if (!strcmp(f->uri, t->global->uri)) return 1;
    const char *base = strrchr(t->global->uri, '/');
    base = base ? base + 1 : t->global->uri;
    char module[128];
    snprintf(module, sizeof module, "%.127s", base);
    char *dot = strrchr(module, '.');
    if (dot) *dot = '\0';
    char needle[160];
    snprintf(needle, sizeof needle, "use %s", module);
    return strstr(f->text, needle) != NULL;
}

static void handle_references(Doc *d, int line, int ch, int include_decl) {
    char word[128];
    size_t wlen = (d && d->text) ? word_at_pos(d->text, line, ch, word, sizeof word) : 0;
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", g_id_json);
    if (wlen > 0) {
        size_t cursor_off = (size_t)(pos_to_ptr(d->text, line, ch) - d->text);
        Target t = resolve_target(d, word, cursor_off);
        int first = 1;
        Occ occ[4096];
        for (int fi = 0; fi < g_nfiles; fi++) {
            int same_file = !strcmp(g_files[fi].uri, d->uri);
            if (t.found && !t.is_local && !file_can_refer(&g_files[fi], &t))
                continue;
            if (!t.found && !same_file) continue;
            int n = collect_occurrences(g_files[fi].text, word, occ, 4096);
            for (int i = 0; i < n; i++) {
                if (t.found &&
                    !occurrence_matches(g_files[fi].text, word, occ[i].off, &t, same_file))
                    continue;
                if (!include_decl) {
                    int is_decl = 0;
                    if (t.is_local && same_file && occ[i].off == t.local.name_off)
                        is_decl = 1;
                    for (int k = 0; k < g_nsyms; k++)
                        if (!strcmp(g_syms[k].name, word) &&
                            !strcmp(g_syms[k].uri, g_files[fi].uri) &&
                            g_syms[k].line == occ[i].line &&
                            g_syms[k].col == occ[i].col16)
                            is_decl = 1;
                    if (is_decl) continue;
                }
                buf_adds(&b, first ? "" : ",");
                buf_location(&b, g_files[fi].uri, occ[i].line, occ[i].col16, occ[i].len16);
                first = 0;
            }
        }
    }
    buf_adds(&b, "]}");
    send_buf(&b);
}

static int valid_ident(const char *s) {
    if (!s || !s[0] || !(isalpha((unsigned char)s[0]) || s[0] == '_')) return 0;
    for (const char *p = s + 1; *p; p++)
        if (!is_ident((unsigned char)*p)) return 0;
    return 1;
}

static void handle_prepare_rename(Doc *d, int line, int ch) {
    char word[128];
    size_t wlen = (d && d->text) ? word_at_pos(d->text, line, ch, word, sizeof word) : 0;
    int ok = 0;
    int start_col = 0;
    if (wlen > 0) {
        const char *cur = pos_to_ptr(d->text, line, ch);
        size_t cursor_off = (size_t)(cur - d->text);
        Target t = resolve_target(d, word, cursor_off);
        ok = t.found;
        const char *start = cur;
        while (start > d->text && is_ident((unsigned char)start[-1])) start--;
        start_col = col16(line_start_at(d->text, line), start);
    }
    if (!ok) {
        char out[640];
        snprintf(out, sizeof out,
                 "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32602,"
                 "\"message\":\"cannot rename this symbol\"}}", g_id_json);
        send_msg(out);
        return;
    }
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"range\":"
                 "{\"start\":{\"line\":%d,\"character\":%d},"
                 "\"end\":{\"line\":%d,\"character\":%d}},\"placeholder\":",
             g_id_json, line, start_col, line, start_col + (int)wlen);
    buf_json_str(&b, word);
    buf_adds(&b, "}}");
    send_buf(&b);
}

static void handle_rename(Doc *d, int line, int ch, const char *new_name) {
    char word[128];
    size_t wlen = (d && d->text) ? word_at_pos(d->text, line, ch, word, sizeof word) : 0;
    Target t = {0};
    if (wlen > 0) {
        size_t cursor_off = (size_t)(pos_to_ptr(d->text, line, ch) - d->text);
        t = resolve_target(d, word, cursor_off);
    }
    if (!t.found || !valid_ident(new_name)) {
        char out[768];
        if (t.found && !valid_ident(new_name))
            snprintf(out, sizeof out,
                     "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32602,\"message\":\"invalid identifier\"}}", g_id_json);
        else
            snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", g_id_json);
        send_msg(out);
        return;
    }
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"changes\":{", g_id_json);
    int first_file = 1;
    Occ occ[4096];
    for (int fi = 0; fi < g_nfiles; fi++) {
        if (g_files[fi].from_package) continue;
        int same_file = !strcmp(g_files[fi].uri, d->uri);
        if (!t.is_local && !file_can_refer(&g_files[fi], &t)) continue;
        int n = collect_occurrences(g_files[fi].text, word, occ, 4096);
        int emitted = 0;
        for (int i = 0; i < n; i++) {
            if (!occurrence_matches(g_files[fi].text, word, occ[i].off, &t, same_file))
                continue;
            if (!emitted) {
                buf_adds(&b, first_file ? "" : ",");
                buf_json_str(&b, g_files[fi].uri);
                buf_adds(&b, ":[");
                first_file = 0;
            }
            buf_addf(&b, "%s{\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
                         "\"end\":{\"line\":%d,\"character\":%d}},\"newText\":",
                     emitted ? "," : "", occ[i].line, occ[i].col16,
                     occ[i].line, occ[i].col16 + occ[i].len16);
            buf_json_str(&b, new_name);
            buf_adds(&b, "}");
            emitted++;
        }
        if (emitted) buf_adds(&b, "]");
    }
    buf_adds(&b, "}}}");
    send_buf(&b);
}

/* ---------- signature help ---------- */

static void handle_signature_help(Doc *d, int line, int ch) {
    char fn[128] = {0};
    int active = 0;
    const char *open = NULL;
    if (d && d->text) {
        const char *cur = pos_to_ptr(d->text, line, ch);
        const char *p = cur;
        int depth = 0;
        int in_str = 0;
        while (p > d->text) {
            p--;
            if (in_str) {
                if (*p == '"') {
                    int bs = 0;
                    const char *t = p;
                    while (t > d->text && t[-1] == '\\') { bs++; t--; }
                    if (bs % 2 == 0) in_str = 0;
                }
                continue;
            }
            if (*p == '"') in_str = 1;
            else if (*p == ')') depth++;
            else if (*p == '(') {
                if (depth == 0) { open = p; break; }
                depth--;
            }
        }
        if (open) {
            /* Count top-level commas between '(' and the cursor. */
            const char *q = open + 1;
            int d2 = 0, in_str = 0, esc = 0;
            for (; q < cur; q++) {
                char c = *q;
                if (in_str) {
                    if (esc) esc = 0;
                    else if (c == '\\') esc = 1;
                    else if (c == '"') in_str = 0;
                } else if (c == '"') in_str = 1;
                else if (c == '(' || c == '[') d2++;
                else if (c == ')' || c == ']') d2--;
                else if (c == ',' && d2 == 0) active++;
            }
            /* Identifier before the opening paren. */
            const char *e = open;
            while (e > d->text && (e[-1] == ' ' || e[-1] == '\t')) e--;
            const char *s = e;
            while (s > d->text && is_ident((unsigned char)s[-1])) s--;
            size_t fl = (size_t)(e - s);
            if (fl > 0 && fl < sizeof fn) {
                memcpy(fn, s, fl);
                fn[fl] = '\0';
            }
        }
    }
    Sym *sym = fn[0] ? find_sym(fn, d ? d->uri : NULL, 3) : NULL;
    if (!sym) {
        char out[640];
        snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", g_id_json);
        send_msg(out);
        return;
    }

    /* Parameters between the first '(' and its matching ')'. */
    const char *lp = strchr(sym->sig, '(');
    const char *rp = lp ? strrchr(sym->sig, ')') : NULL;
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"signatures\":[{\"label\":", g_id_json);
    buf_json_str(&b, sym->sig);
    buf_adds(&b, ",\"parameters\":[");
    int pcount = 0;
    if (lp && rp && rp > lp) {
        const char *s = lp + 1;
        int depth = 0;
        for (const char *q = lp + 1; q <= rp; q++) {
            if (q == rp || (*q == ',' && depth == 0)) {
                const char *a = s, *e = q;
                while (a < e && (*a == ' ' || *a == '\t')) a++;
                while (e > a && (e[-1] == ' ' || e[-1] == '\t')) e--;
                if (e > a) {
                    buf_adds(&b, pcount ? ",{\"label\":" : "{\"label\":");
                    char tmp[256];
                    size_t tl = (size_t)(e - a);
                    if (tl >= sizeof tmp) tl = sizeof tmp - 1;
                    memcpy(tmp, a, tl);
                    tmp[tl] = '\0';
                    buf_json_str(&b, tmp);
                    buf_adds(&b, "}");
                    pcount++;
                }
                s = q + 1;
            } else if (*q == '(' || *q == '[' || *q == '{') depth++;
            else if (*q == ')' || *q == ']' || *q == '}') depth--;
        }
    }
    if (active >= pcount) active = pcount > 0 ? pcount - 1 : 0;
    buf_addf(&b, "]}],\"activeSignature\":0,\"activeParameter\":%d}}", active);
    send_buf(&b);
}

/* ---------- workspace symbols ---------- */

static void handle_workspace_symbol(const char *query) {
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", g_id_json);
    int first = 1;
    int emitted = 0;
    for (int i = 0; i < g_nsyms && emitted < 300; i++) {
        Sym *s = &g_syms[i];
        if (query && query[0] && !strcasestr(s->name, query)) continue;
        if (!first) buf_adds(&b, ",");
        buf_adds(&b, "{\"name\":");
        buf_json_str(&b, s->name);
        buf_addf(&b, ",\"kind\":%d,\"location\":", symbol_kind(s->kind));
        buf_location(&b, s->uri, s->line, s->col, s->name_len);
        buf_adds(&b, "}");
        first = 0;
        emitted++;
    }
    buf_adds(&b, "]}");
    send_buf(&b);
}

/* ---------- document highlight and folding ---------- */

static void handle_document_highlight(Doc *d, int line, int ch) {
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", g_id_json);
    char word[128];
    size_t wlen = (d && d->text) ? word_at_pos(d->text, line, ch, word, sizeof word) : 0;
    if (wlen > 0) {
        size_t cursor_off = (size_t)(pos_to_ptr(d->text, line, ch) - d->text);
        Target t = resolve_target(d, word, cursor_off);
        Occ occ[4096];
        int n = collect_occurrences(d->text, word, occ, 4096);
        int emitted = 0;
        for (int i = 0; i < n; i++) {
            if (t.found && !occurrence_matches(d->text, word, occ[i].off, &t, 1))
                continue;
            int kind = 2; /* Read */
            if (t.is_local && occ[i].off == t.local.name_off) kind = 3;
            for (int k = 0; k < g_nsyms; k++)
                if (!strcmp(g_syms[k].name, word) && !strcmp(g_syms[k].uri, d->uri) &&
                    g_syms[k].line == occ[i].line && g_syms[k].col == occ[i].col16)
                    kind = 3; /* Write: the declaration itself */
            buf_addf(&b, "%s{\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
                         "\"end\":{\"line\":%d,\"character\":%d}},\"kind\":%d}",
                     emitted ? "," : "", occ[i].line, occ[i].col16,
                     occ[i].line, occ[i].col16 + occ[i].len16, kind);
            emitted++;
        }
    }
    buf_adds(&b, "]}");
    send_buf(&b);
}

typedef struct {
    int start_line, end_line;
    const char *kind; /* NULL for a brace block */
} Fold;

static void handle_folding_range(Doc *d) {
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", g_id_json);
    if (d && d->text) {
        Fold folds[1024];
        int nfolds = 0;
        int stack[256];
        int nstack = 0;
        int block_comment = 0, comment_start = -1;
        int line_comment_run = -1, line_comment_last = -1;
        int ln = 0;
        for (const char *ls = d->text; *ls; ln++) {
            const char *le = ls + strcspn(ls, "\n");
            const char *t = ls;
            while (t < le && isblank((unsigned char)*t)) t++;
            int is_line_comment = !block_comment && !strncmp(t, "//", 2);
            if (is_line_comment) {
                if (line_comment_run < 0) line_comment_run = ln;
                line_comment_last = ln;
            } else if (line_comment_run >= 0) {
                if (line_comment_last > line_comment_run && nfolds < 1024)
                    folds[nfolds++] = (Fold){line_comment_run, line_comment_last, "comment"};
                line_comment_run = -1;
            }
            for (const char *p = ls; p < le; p++) {
                if (block_comment) {
                    if (!strncmp(p, "*/", 2)) {
                        block_comment = 0;
                        if (comment_start >= 0 && ln > comment_start && nfolds < 1024)
                            folds[nfolds++] = (Fold){comment_start, ln, "comment"};
                        comment_start = -1;
                        p++;
                    }
                    continue;
                }
                if (!strncmp(p, "//", 2)) break;
                if (!strncmp(p, "/*", 2)) {
                    block_comment = 1;
                    comment_start = ln;
                    p++;
                    continue;
                }
                if (*p == '"') {
                    while (++p < le && *p != '"')
                        if (*p == '\\' && p + 1 < le) p++;
                    if (p >= le) break;
                    continue;
                }
                if (*p == '{') {
                    if (nstack < 256) stack[nstack++] = ln;
                } else if (*p == '}' && nstack > 0) {
                    int start = stack[--nstack];
                    /* End on the line before the closing brace so the
                       brace stays visible when folded. */
                    if (ln - 1 > start && nfolds < 1024)
                        folds[nfolds++] = (Fold){start, ln - 1, NULL};
                }
            }
            if (!*le) break;
            ls = le + 1;
        }
        if (line_comment_run >= 0 && line_comment_last > line_comment_run && nfolds < 1024)
            folds[nfolds++] = (Fold){line_comment_run, line_comment_last, "comment"};
        for (int i = 0; i < nfolds; i++)
            for (int j = i + 1; j < nfolds; j++)
                if (folds[j].start_line < folds[i].start_line) {
                    Fold tmp = folds[i];
                    folds[i] = folds[j];
                    folds[j] = tmp;
                }
        for (int i = 0; i < nfolds; i++) {
            buf_addf(&b, "%s{\"startLine\":%d,\"endLine\":%d",
                     i ? "," : "", folds[i].start_line, folds[i].end_line);
            if (folds[i].kind) buf_addf(&b, ",\"kind\":\"%s\"", folds[i].kind);
            buf_adds(&b, "}");
        }
    }
    buf_adds(&b, "]}");
    send_buf(&b);
}

static int json_get_range(const char *msg, int *sl, int *sc, int *el, int *ec);

/* ---------- semantic tokens ---------- */

/* Token type indexes, in legend order. */
enum {
    TOK_KEYWORD, TOK_TYPE, TOK_FUNCTION, TOK_VARIABLE,
    TOK_PROPERTY, TOK_STRING, TOK_NUMBER, TOK_COMMENT
};

static int word_in(const char *word, const char *const *list, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (!strcmp(word, list[i])) return 1;
    return 0;
}

static int classify_ident(Doc *d, const char *word, const char *prev_nonspace,
                          const char *prev_word, char next_nonspace) {
    static const char *keywords[] = {
        "func", "worker", "global", "var", "const", "use", "take", "from",
        "if", "else", "while", "for", "in", "repeat", "loop", "break",
        "continue", "return", "try", "catch", "throw", "defer", "struct",
        "class", "interface", "constructor", "self", "super", "public",
        "private", "protected", "static", "abstract", "override", "export",
        "extern", "with", "lock", "as", "true", "false", "move", "freeze"
    };
    static const char *types[] = {
        "int", "str", "frac", "bool", "void", "i32", "u32", "u8", "i64",
        "u64", "list", "dict", "Channel", "Atomic", "Mutex", "Condvar",
        "unique", "borrow", "borrow_mut", "frozen"
    };
    if (word_in(word, keywords, sizeof keywords / sizeof keywords[0]))
        return TOK_KEYWORD;
    if (word_in(word, types, sizeof types / sizeof types[0]))
        return TOK_TYPE;
    Sym *s = find_sym(word, d ? d->uri : NULL, 0);
    if (s && (s->kind == 7 || s->kind == 8 || s->kind == 22))
        return TOK_TYPE;
    if (isupper((unsigned char)word[0]))
        return TOK_TYPE;
    if (s && s->kind == 6)
        return TOK_VARIABLE;
    /* int.total and str.label declare a variable; obj.field reads one. */
    if (prev_word && (word_in(prev_word, types, sizeof types / sizeof types[0]) ||
                      !strcmp(prev_word, "var") || !strcmp(prev_word, "const")))
        return TOK_VARIABLE;
    if ((s && s->kind == 3) || next_nonspace == '(')
        return TOK_FUNCTION;
    if (prev_nonspace && *prev_nonspace == '.')
        return TOK_PROPERTY;
    return TOK_VARIABLE;
}

static void handle_semantic_tokens(Doc *d, const char *msg, int is_range) {
    int first_line = 0, last_line = -1;
    if (is_range) {
        int sl, sc, el, ec;
        if (json_get_range(msg, &sl, &sc, &el, &ec)) {
            first_line = sl;
            last_line = el;
        }
    }
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"data\":[", g_id_json);
    int prev_line = 0, prev_col = 0, emitted = 0;
    if (d && d->text) {
        int block_comment = 0;
        int ln = 0;
        for (const char *ls = d->text; *ls; ln++) {
            const char *le = ls + strcspn(ls, "\n");
            if (last_line >= 0 && ln > last_line) break;
            const char *p = ls;
            while (p < le) {
                const char *tok_start = NULL, *tok_end = NULL;
                int type = -1, modifiers = 0;
                if (block_comment) {
                    tok_start = p;
                    const char *e = strstr(p, "*/");
                    if (e && e + 2 <= le) {
                        tok_end = e + 2;
                        block_comment = 0;
                    } else {
                        tok_end = le;
                    }
                    type = TOK_COMMENT;
                    p = tok_end;
                } else if (!strncmp(p, "//", 2)) {
                    tok_start = p;
                    tok_end = le;
                    type = TOK_COMMENT;
                    p = le;
                } else if (!strncmp(p, "/*", 2)) {
                    tok_start = p;
                    const char *e = strstr(p + 2, "*/");
                    if (e && e + 2 <= le) {
                        tok_end = e + 2;
                    } else {
                        tok_end = le;
                        block_comment = 1;
                    }
                    type = TOK_COMMENT;
                    p = tok_end;
                } else if (*p == '"') {
                    tok_start = p;
                    p++;
                    while (p < le && *p != '"') {
                        if (*p == '\\' && p + 1 < le) p++;
                        p++;
                    }
                    if (p < le) p++;
                    tok_end = p;
                    type = TOK_STRING;
                } else if (isdigit((unsigned char)*p)) {
                    tok_start = p;
                    while (p < le && (isdigit((unsigned char)*p) || *p == '.' || *p == '_')) p++;
                    tok_end = p;
                    type = TOK_NUMBER;
                } else if (isalpha((unsigned char)*p) || *p == '_') {
                    tok_start = p;
                    while (p < le && is_ident((unsigned char)*p)) p++;
                    tok_end = p;
                    char word[128];
                    size_t wl = (size_t)(tok_end - tok_start);
                    if (wl >= sizeof word) wl = sizeof word - 1;
                    memcpy(word, tok_start, wl);
                    word[wl] = '\0';
                    const char *prev = tok_start;
                    while (prev > ls && isblank((unsigned char)prev[-1])) prev--;
                    const char *next = tok_end;
                    while (next < le && isblank((unsigned char)*next)) next++;
                    int col = col16(ls, tok_start);
                    char prev_word[64] = {0};
                    if (prev > ls && prev[-1] == '.') {
                        const char *pw_end = prev - 1;
                        const char *pw = pw_end;
                        while (pw > ls && is_ident((unsigned char)pw[-1])) pw--;
                        size_t pwl = (size_t)(pw_end - pw);
                        if (pwl >= sizeof prev_word) pwl = sizeof prev_word - 1;
                        memcpy(prev_word, pw, pwl);
                        prev_word[pwl] = '\0';
                    }
                    type = classify_ident(d, word, prev > ls ? prev - 1 : NULL,
                                          prev_word[0] ? prev_word : NULL,
                                          next < le ? *next : '\0');
                    for (int k = 0; k < g_nsyms; k++)
                        if (!strcmp(g_syms[k].name, word) &&
                            !strcmp(g_syms[k].uri, d->uri) &&
                            g_syms[k].line == ln && g_syms[k].col == col)
                            modifiers = 1; /* declaration */
                } else {
                    p++;
                    continue;
                }
                if (ln < first_line) continue;
                int col = col16(ls, tok_start);
                int len = col16(ls, tok_end) - col;
                if (len <= 0) continue;
                int dline = ln - prev_line;
                int dcol = dline == 0 ? col - prev_col : col;
                buf_addf(&b, "%s%d,%d,%d,%d,%d", emitted ? "," : "",
                         dline, dcol, len, type, modifiers);
                prev_line = ln;
                prev_col = col;
                emitted++;
            }
            if (!*le) break;
            ls = le + 1;
        }
    }
    buf_adds(&b, "]}}");
    send_buf(&b);
}

/* ---------- formatting ---------- */

/* Reads params.range start/end. Returns 1 when a range was present. */
static int json_get_range(const char *msg, int *sl, int *sc, int *el, int *ec) {
    const char *range = json_find_key(msg, "range");
    if (!range) return 0;
    const char *start = json_find_key(range, "start");
    const char *end = start ? json_find_key(start, "end") : NULL;
    if (!start || !end) return 0;
    *sl = json_get_int(start, "line");
    *sc = json_get_int(start, "character");
    *el = json_get_int(end, "line");
    *ec = json_get_int(end, "character");
    return *sl >= 0 && *el >= *sl;
}

static void buf_text_edit(Buf *b, int sl, int sc, int el, int ec, const char *new_text) {
    buf_addf(b, "{\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
                "\"end\":{\"line\":%d,\"character\":%d}},\"newText\":",
             sl, sc, el, ec);
    buf_json_str(b, new_text);
    buf_adds(b, "}");
}

/* Brace delta of one line, ignoring strings and comments. block_comment
   carries the state across lines. leading_closes counts the run of closing
   braces at the start of the trimmed line, for dedenting "} else {". */
static int line_brace_delta(const char *ls, const char *le, int *block_comment,
                            int *leading_closes) {
    int delta = 0;
    *leading_closes = 0;
    const char *p = ls;
    while (p < le && isblank((unsigned char)*p)) p++;
    while (p < le && *p == '}') {
        (*leading_closes)++;
        p++;
        while (p < le && isblank((unsigned char)*p)) p++;
    }
    for (p = ls; p < le; p++) {
        if (*block_comment) {
            if (!strncmp(p, "*/", 2)) { *block_comment = 0; p++; }
            continue;
        }
        if (!strncmp(p, "//", 2)) break;
        if (!strncmp(p, "/*", 2)) { *block_comment = 1; p++; continue; }
        if (*p == '"') {
            while (++p < le && *p != '"')
                if (*p == '\\' && p + 1 < le) p++;
            if (p >= le) break;
            continue;
        }
        if (*p == '{') delta++;
        else if (*p == '}') delta--;
    }
    return delta;
}

/* Reindents by brace depth and trims trailing whitespace. Line contents
   are otherwise kept as written: no rewrapping, no spacing changes inside
   a line, lines inside a block comment keep their leading whitespace.
   Returns a malloc'd copy with the same number of lines, plus a final
   newline when the input was not empty. */
static char *format_text(const char *text, int tab_size, int insert_spaces) {
    if (!text || !text[0]) return NULL;
    if (tab_size < 1 || tab_size > 8) tab_size = 4;
    Buf out = {0};
    int depth = 0, block_comment = 0;
    for (const char *ls = text; *ls; ) {
        const char *le = ls + strcspn(ls, "\n");
        const char *trim_end = le;
        while (trim_end > ls && isblank((unsigned char)trim_end[-1])) trim_end--;
        const char *trim_start = ls;
        while (trim_start < trim_end && isblank((unsigned char)*trim_start)) trim_start++;
        int was_block = block_comment;
        int leading = 0;
        int delta = line_brace_delta(ls, le, &block_comment, &leading);
        if (trim_start < trim_end) {
            if (was_block) {
                buf_addn(&out, ls, (size_t)(trim_end - ls));
            } else {
                int indent = depth - leading;
                if (indent < 0) indent = 0;
                for (int i = 0; i < indent; i++) {
                    if (insert_spaces)
                        for (int k = 0; k < tab_size; k++) buf_addn(&out, " ", 1);
                    else
                        buf_addn(&out, "\t", 1);
                }
                buf_addn(&out, trim_start, (size_t)(trim_end - trim_start));
            }
        }
        buf_addn(&out, "\n", 1);
        depth += delta;
        if (depth < 0) depth = 0;
        if (!*le) break;
        ls = le + 1;
        if (!*ls) break; /* trailing newline: no extra empty line */
    }
    if (!out.s) return NULL;
    return out.s;
}

static int count_lines(const char *text) {
    int n = 0;
    for (const char *p = text; *p; p++)
        if (*p == '\n') n++;
    if (text[0] && text[strlen(text) - 1] != '\n') n++;
    return n;
}

/* Extracts lines first..last (0-based, inclusive) joined with \n. */
static char *extract_lines(const char *text, int first, int last) {
    Buf out = {0};
    int ln = 0;
    for (const char *ls = text; *ls && ln <= last; ln++) {
        const char *le = ls + strcspn(ls, "\n");
        if (ln >= first) {
            if (ln > first) buf_addn(&out, "\n", 1);
            buf_addn(&out, ls, (size_t)(le - ls));
        }
        if (!*le) break;
        ls = le + 1;
    }
    if (!out.s) {
        out.s = malloc(1);
        if (out.s) out.s[0] = '\0';
    }
    return out.s;
}

static void handle_formatting(Doc *d, const char *msg, int is_range) {
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", g_id_json);
    if (d && d->text && d->text[0]) {
        int tab_size = json_get_int(msg, "tabSize");
        int insert_spaces = json_get_bool(msg, "insertSpaces");
        if (insert_spaces < 0) insert_spaces = 1;
        char *formatted = format_text(d->text, tab_size, insert_spaces);
        if (formatted) {
            int lines = count_lines(d->text);
            int first = 0, last = lines - 1;
            if (is_range) {
                int sl, sc, el, ec;
                if (json_get_range(msg, &sl, &sc, &el, &ec)) {
                    first = sl;
                    last = el;
                    if (last >= lines) last = lines - 1;
                    if (first > last) first = last;
                }
            }
            char *old_part = extract_lines(d->text, first, last);
            char *new_part = extract_lines(formatted, first, last);
            if (old_part && new_part && strcmp(old_part, new_part) != 0) {
                const char *ls = line_start_at(d->text, last);
                int end_col = col16(ls, ls + strcspn(ls, "\r\n"));
                buf_text_edit(&b, first, 0, last, end_col, new_part);
            } else if (!is_range && strcmp(d->text, formatted) != 0) {
                /* Only the final newline differs. */
                const char *ls = line_start_at(d->text, last);
                int end_col = col16(ls, ls + strcspn(ls, "\r\n"));
                buf_text_edit(&b, last, end_col, last, end_col, "\n");
            }
            free(old_part);
            free(new_part);
            free(formatted);
        }
    }
    buf_adds(&b, "]}");
    send_buf(&b);
}

/* ---------- code actions ---------- */

static int edit_distance(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la > 64 || lb > 64) return 99;
    int prev[65], cur[65];
    for (size_t j = 0; j <= lb; j++) prev[j] = (int)j;
    for (size_t i = 1; i <= la; i++) {
        cur[0] = (int)i;
        for (size_t j = 1; j <= lb; j++) {
            int cost = a[i - 1] == b[j - 1] ? 0 : 1;
            int del = prev[j] + 1, ins = cur[j - 1] + 1, sub = prev[j - 1] + cost;
            cur[j] = del < ins ? (del < sub ? del : sub) : (ins < sub ? ins : sub);
        }
        memcpy(prev, cur, (lb + 1) * sizeof(int));
    }
    return prev[lb];
}

static void buf_action(Buf *b, int *first, const char *title, const char *kind,
                       const char *uri, int sl, int sc, int el, int ec,
                       const char *new_text) {
    buf_addf(b, "%s{\"title\":", *first ? "" : ",");
    buf_json_str(b, title);
    buf_addf(b, ",\"kind\":\"%s\",\"edit\":{\"changes\":{", kind);
    buf_json_str(b, uri);
    buf_adds(b, ":[");
    buf_text_edit(b, sl, sc, el, ec, new_text);
    buf_adds(b, "]}}}");
    *first = 0;
}

/* Brace depth at the start of a line, for choosing a declaration form. */
static int depth_at_line(const char *text, int target) {
    int depth = 0, block_comment = 0, ln = 0;
    for (const char *ls = text; *ls && ln < target; ln++) {
        const char *le = ls + strcspn(ls, "\n");
        int leading = 0;
        depth += line_brace_delta(ls, le, &block_comment, &leading);
        if (depth < 0) depth = 0;
        if (!*le) break;
        ls = le + 1;
    }
    return depth;
}

static void code_action_for_diag(Doc *d, Buf *b, int *first,
                                 int sl, int sc, int el, int ec,
                                 const char *message) {
    char name[128] = {0};
    const char *quote = strchr(message, '\'');
    if (quote && quote[1]) {
        const char *endq = strchr(quote + 1, '\'');
        if (endq && (size_t)(endq - quote - 1) < sizeof name) {
            memcpy(name, quote + 1, (size_t)(endq - quote - 1));
            name[endq - quote - 1] = '\0';
        }
    }
    if (strstr(message, "is not declared") && valid_ident(name)) {
        const char *ls = line_start_at(d->text, sl);
        int indent = 0;
        while (ls[indent] == ' ' || ls[indent] == '\t') indent++;
        char decl[256];
        if (depth_at_line(d->text, sl) > 0)
            snprintf(decl, sizeof decl, "%.*svar %s = 0\n", indent, ls, name);
        else
            snprintf(decl, sizeof decl, "global var %s = 0\n", name);
        char title[192];
        snprintf(title, sizeof title, "Declare variable '%s'", name);
        buf_action(b, first, title, "quickfix", d->uri, sl, 0, sl, 0, decl);
        /* A near miss in the index is often the intended name. */
        char best[128] = {0};
        int best_dist = 3;
        for (int i = 0; i < g_nsyms; i++) {
            if (!strcmp(g_syms[i].name, name)) continue;
            int dist = edit_distance(name, g_syms[i].name);
            if (dist < best_dist) {
                best_dist = dist;
                snprintf(best, sizeof best, "%.127s", g_syms[i].name);
            }
        }
        if (best[0]) {
            /* The compiler range can cover the whole statement, so find
               the name itself on that line before replacing it. */
            const char *le = ls + strcspn(ls, "\r\n");
            size_t nl = strlen(name);
            int nsc = sc, nec = ec;
            for (const char *p = ls; p + nl <= le; p++)
                if (!strncmp(p, name, nl) &&
                    (p == ls || !is_ident((unsigned char)p[-1])) &&
                    !is_ident((unsigned char)p[nl])) {
                    nsc = col16(ls, p);
                    nec = col16(ls, p + nl);
                    break;
                }
            snprintf(title, sizeof title, "Change to '%s'", best);
            buf_action(b, first, title, "quickfix", d->uri, sl, nsc, sl, nec, best);
        }
    } else if (strstr(message, "expects no arguments")) {
        const char *at = pos_to_ptr(d->text, sl, ec);
        const char *le = at + strcspn(at, "\r\n");
        const char *open = NULL;
        for (const char *p = at; p < le; p++)
            if (*p == '(') { open = p; break; }
        if (open) {
            int depth = 0;
            const char *close = NULL;
            for (const char *p = open; p < le; p++) {
                if (*p == '(') depth++;
                else if (*p == ')' && --depth == 0) { close = p; break; }
            }
            if (close && close > open + 1) {
                const char *ls = line_start_at(d->text, sl);
                buf_action(b, first, "Remove arguments", "quickfix", d->uri,
                           sl, col16(ls, open + 1), sl, col16(ls, close), "");
            }
        }
    } else if (strstr(message, "void function cannot return a value")) {
        buf_action(b, first, "Remove return value", "quickfix", d->uri,
                   sl, sc, el, ec, "");
    } else if (strstr(message, "already declared") && valid_ident(name)) {
        const char *ls = line_start_at(d->text, sl);
        const char *le = ls + strcspn(ls, "\r\n");
        size_t nl = strlen(name);
        for (const char *p = ls; p + nl <= le; p++) {
            if (!strncmp(p, name, nl) &&
                (p == ls || !is_ident((unsigned char)p[-1])) &&
                !is_ident((unsigned char)p[nl])) {
                char renamed[160], title[224];
                snprintf(renamed, sizeof renamed, "%s2", name);
                snprintf(title, sizeof title, "Rename this declaration to '%s'", renamed);
                buf_action(b, first, title, "quickfix", d->uri,
                           sl, col16(ls, p), sl, col16(ls, p + nl), renamed);
                break;
            }
        }
    }
}

static void handle_code_action(Doc *d, const char *msg) {
    Buf b = {0};
    buf_addf(&b, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":[", g_id_json);
    int first = 1;
    if (d && d->text) {
        const char *only = json_find_key(msg, "only");
        int want_quickfix = !only || strstr(only, "\"quickfix\"") != NULL;
        int want_source = !only || strstr(only, "\"source\"") != NULL;
        if (want_quickfix) {
            const char *diags = json_find_key(msg, "diagnostics");
            const char *p = diags ? strchr(diags, '[') : NULL;
            while (p && *p) {
                p = strchr(p, '{');
                if (!p) break;
                /* Balance braces, skipping string contents. */
                int depth = 0, in_str = 0, esc = 0;
                const char *q = p;
                for (; *q; q++) {
                    if (in_str) {
                        if (esc) esc = 0;
                        else if (*q == '\\') esc = 1;
                        else if (*q == '"') in_str = 0;
                    } else if (*q == '"') in_str = 1;
                    else if (*q == '{') depth++;
                    else if (*q == '}' && --depth == 0) { q++; break; }
                }
                size_t len = (size_t)(q - p);
                char *obj = malloc(len + 1);
                if (!obj) break;
                memcpy(obj, p, len);
                obj[len] = '\0';
                int sl, sc, el, ec;
                char message[1024] = {0};
                if (json_get_range(obj, &sl, &sc, &el, &ec) &&
                    json_get_str(obj, "message", message, sizeof message))
                    code_action_for_diag(d, &b, &first, sl, sc, el, ec, message);
                free(obj);
                p = q;
                /* Stop at the end of the diagnostics array. */
                const char *next = p;
                while (*next == ' ' || *next == '\t' || *next == '\n' || *next == '\r')
                    next++;
                if (*next == ']') break;
            }
        }
        if (want_source) {
            char *formatted = format_text(d->text, 4, 1);
            if (formatted && strcmp(formatted, d->text) != 0) {
                int lines = count_lines(d->text);
                const char *ls = line_start_at(d->text, lines - 1);
                int end_col = col16(ls, ls + strcspn(ls, "\r\n"));
                buf_action(&b, &first, "Format document", "source", d->uri,
                           0, 0, lines - 1, end_col, formatted);
            }
            free(formatted);
        }
    }
    buf_adds(&b, "]}");
    send_buf(&b);
}

/* Request id echoed back verbatim: JSON-RPC allows strings, and a
   numeric-only read would answer string ids with -1 or drop them. */
static void parse_request_id(const char *msg) {
    const char *p = json_find_key(msg, "id");
    g_has_id = 0;
    snprintf(g_id_json, sizeof g_id_json, "null");
    if (!p) return;
    if (*p == '"') {
        size_t j = 0;
        g_id_json[j++] = *p++;
        while (*p && j + 2 < sizeof g_id_json) {
            char c = *p++;
            g_id_json[j++] = c;
            if (c == '\\' && *p) g_id_json[j++] = *p++;
            else if (c == '"') break;
        }
        g_id_json[j] = '\0';
        g_has_id = j > 1 && g_id_json[j - 1] == '"';
    } else if (isdigit((unsigned char)*p) || *p == '-') {
        size_t j = 0;
        while ((*p && (isdigit((unsigned char)*p) || strchr("-+.eE", *p))) &&
               j + 1 < sizeof g_id_json)
            g_id_json[j++] = *p++;
        g_id_json[j] = '\0';
        g_has_id = j > 0;
    }
}

/* ---------- dispatch ---------- */

static void handle_doc_change(Doc *d, const char *uri, const char *msg, int is_save) {
    if (!d) return;
    char *txt = json_get_str_alloc(msg, "text");
    if (txt) {
        free(d->text);
        d->text = txt;
    }
    if (d->text) {
        index_upsert(uri, d->path, d->text);
        if (is_save || txt) publish_diagnostics(d);
    }
}

int main(int argc, char **argv) {
    /* A missing wind binary closes the diagnostics pipe early; the write
       must fail with EPIPE instead of killing the server. */
    signal(SIGPIPE, SIG_IGN);
    if (argc > 1) snprintf(g_wind_bin, sizeof g_wind_bin, "%s", argv[1]);
    char *msg;
    while ((msg = read_msg()) != NULL) {
        char method[128] = {0};
        json_get_str(msg, "method", method, sizeof method);
        parse_request_id(msg);

        if (!strcmp(method, "initialize")) {
            char root_uri[1024] = {0}, root_path[1024] = {0};
            int has_root_uri = json_get_str(msg, "rootUri", root_uri, sizeof root_uri);
            int has_root_path = json_get_str(msg, "rootPath", root_path, sizeof root_path);
            if (has_root_uri && root_uri[0]) {
                uri_to_path(root_uri, g_root, sizeof g_root);
            } else if (has_root_path && root_path[0]) {
                snprintf(g_root, sizeof g_root, "%s", root_path);
            }
            if (g_root[0]) index_build(g_root);
            char out[2048];
            snprintf(out, sizeof out,
                     "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"capabilities\":{"
                     "\"textDocumentSync\":{\"openClose\":true,\"change\":1,\"save\":{\"includeText\":false}},"
                     "\"completionProvider\":{\"triggerCharacters\":[\".\",\"(\"]},"
                     "\"definitionProvider\":true,"
                     "\"referencesProvider\":true,"
                     "\"renameProvider\":{\"prepareProvider\":true},"

                     "\"hoverProvider\":true,"
                     "\"signatureHelpProvider\":{\"triggerCharacters\":[\"(\",\",\"]},"
                     "\"documentSymbolProvider\":true,"
                     "\"documentFormattingProvider\":true,"
                     "\"documentHighlightProvider\":true,"
                     "\"codeActionProvider\":{\"codeActionKinds\":[\"quickfix\",\"source\"]},"

                     "\"foldingRangeProvider\":true,"
                     "\"semanticTokensProvider\":{\"legend\":{\"tokenTypes\":[\"keyword\",\"type\",\"function\",\"variable\",\"property\",\"string\",\"number\",\"comment\"],\"tokenModifiers\":[\"declaration\"]},\"full\":true,\"range\":true},"

                     "\"documentRangeFormattingProvider\":true,"
                     "\"workspaceSymbolProvider\":true}}}", g_id_json);
            send_msg(out);
        } else if (!strcmp(method, "shutdown")) {
            char out[640];
            snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":null}", g_id_json);
            send_msg(out);
        } else if (!strcmp(method, "exit")) {
            free(msg);
            break;
        } else if (!strcmp(method, "textDocument/didOpen")) {
            char uri[1024] = {0};
            if (json_get_str(msg, "uri", uri, sizeof uri)) {
                Doc *d = find_or_add_doc(uri);
                if (d) {
                    free(d->text);
                    d->text = NULL;
                    handle_doc_change(d, uri, msg, 0);
                }
            }
        } else if (!strcmp(method, "textDocument/didChange")) {
            char uri[1024] = {0};
            if (json_get_str(msg, "uri", uri, sizeof uri))
                handle_doc_change(find_or_add_doc(uri), uri, msg, 0);
        } else if (!strcmp(method, "textDocument/didSave")) {
            char uri[1024] = {0};
            if (json_get_str(msg, "uri", uri, sizeof uri))
                handle_doc_change(find_or_add_doc(uri), uri, msg, 1);
        } else if (!strcmp(method, "textDocument/didClose")) {
            char uri[1024] = {0};
            if (json_get_str(msg, "uri", uri, sizeof uri)) {
                Doc *d = find_doc(uri);
                if (d) {
                    /* Fall back to the on-disk content in the index, then
                       release the slot: closed documents must not pile up
                       against MAX_DOCS. */
                    char *txt = read_whole_file(d->path);
                    if (txt) {
                        index_upsert(uri, d->path, txt);
                        free(txt);
                    } else {
                        index_drop_uri(uri);
                    }
                    free(d->text);
                    int i = (int)(d - g_docs);
                    memmove(&g_docs[i], &g_docs[i + 1],
                            (size_t)(g_ndocs - i - 1) * sizeof(Doc));
                    g_ndocs--;
                }
            }
        } else if (!strcmp(method, "textDocument/completion")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            handle_completion(find_doc(uri),
                              json_get_int(msg, "line"), json_get_int(msg, "character"));
        } else if (!strcmp(method, "textDocument/definition")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            handle_definition(find_doc(uri),
                              json_get_int(msg, "line"), json_get_int(msg, "character"));
        } else if (!strcmp(method, "textDocument/hover")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            handle_hover(find_doc(uri),
                         json_get_int(msg, "line"), json_get_int(msg, "character"));
        } else if (!strcmp(method, "textDocument/signatureHelp")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            handle_signature_help(find_doc(uri),
                                  json_get_int(msg, "line"), json_get_int(msg, "character"));
        } else if (!strcmp(method, "textDocument/documentSymbol")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            Doc *d = find_doc(uri);
            if (d) {
                handle_document_symbol(d);
            } else {
                Doc tmp = {0};
                snprintf(tmp.uri, sizeof tmp.uri, "%s", uri);
                uri_to_path(uri, tmp.path, sizeof tmp.path);
                handle_document_symbol(&tmp);
            }
        } else if (!strcmp(method, "textDocument/references")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            int inc = json_get_bool(msg, "includeDeclaration");
            if (inc < 0) inc = 1;
            handle_references(find_doc(uri),
                              json_get_int(msg, "line"), json_get_int(msg, "character"), inc);
        } else if (!strcmp(method, "textDocument/rename")) {
            char uri[1024] = {0}, newname[128] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            json_get_str(msg, "newName", newname, sizeof newname);
            handle_rename(find_doc(uri),
                          json_get_int(msg, "line"), json_get_int(msg, "character"), newname);
        } else if (!strcmp(method, "textDocument/formatting") ||
                   !strcmp(method, "textDocument/rangeFormatting")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            handle_formatting(find_doc(uri), msg,
                              !strcmp(method, "textDocument/rangeFormatting"));
        } else if (!strcmp(method, "textDocument/documentHighlight")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            handle_document_highlight(find_doc(uri),
                                      json_get_int(msg, "line"), json_get_int(msg, "character"));
        } else if (!strcmp(method, "textDocument/foldingRange")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            handle_folding_range(find_doc(uri));
        } else if (!strcmp(method, "textDocument/semanticTokens/full") ||
                   !strcmp(method, "textDocument/semanticTokens/range")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            handle_semantic_tokens(find_doc(uri), msg,
                                   !strcmp(method, "textDocument/semanticTokens/range"));
        } else if (!strcmp(method, "textDocument/codeAction")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            handle_code_action(find_doc(uri), msg);
        } else if (!strcmp(method, "workspace/didChangeWatchedFiles")) {
            if (g_root[0]) index_build(g_root);
        } else if (!strcmp(method, "textDocument/prepareRename")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            handle_prepare_rename(find_doc(uri),
                                  json_get_int(msg, "line"), json_get_int(msg, "character"));
        } else if (!strcmp(method, "workspace/symbol")) {
            char query[256] = {0};
            json_get_str(msg, "query", query, sizeof query);
            handle_workspace_symbol(query);
        } else if (g_has_id) {
            char out[768];
            snprintf(out, sizeof out,
                     "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32601,\"message\":\"method not found\"}}",
                     g_id_json);
            send_msg(out);
        }
        free(msg);
    }
    return 0;
}
