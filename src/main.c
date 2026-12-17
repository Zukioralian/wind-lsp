#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_DOCS 64
#define MAX_SYMS 512

typedef struct {
    char uri[1024];
    char path[1024];
    char *text;
} Doc;

static Doc g_docs[MAX_DOCS];
static int g_ndocs = 0;
static char g_wind_bin[512] = "wind";

static Doc *find_or_add_doc(const char *uri) {
    for (int i = 0; i < g_ndocs; i++)
        if (!strcmp(g_docs[i].uri, uri)) return &g_docs[i];
    if (g_ndocs >= MAX_DOCS) return NULL;
    Doc *d = &g_docs[g_ndocs++];
    snprintf(d->uri, sizeof d->uri, "%s", uri);
    if (!strncmp(uri, "file://", 7))
        snprintf(d->path, sizeof d->path, "%s", uri + 7);
    else
        snprintf(d->path, sizeof d->path, "%s", uri);
    d->text = NULL;
    return d;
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

static const char *json_find_key(const char *json, const char *key) {
    char pat[128];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = json;
    while ((p = strstr(p, pat)) != NULL) {
        p += strlen(pat);
        while (*p == ' ' || *p == '\t') p++;
        if (*p == ':') {
            p++;
            while (*p == ' ' || *p == '\t') p++;
            return p;
        }
    }
    return NULL;
}

static int json_get_str(const char *json, const char *key, char *out, size_t sz) {
    const char *p = json_find_key(json, key);
    if (!p || *p != '"') return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < sz) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') out[i++] = '\n';
            else if (*p == 'r') out[i++] = '\r';
            else if (*p == 't') out[i++] = '\t';
            else out[i++] = *p;
            p++;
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
        if (len + 4 >= cap) { cap *= 2; out = realloc(out, cap); }
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') out[len++] = '\n';
            else if (*p == 'r') out[len++] = '\r';
            else if (*p == 't') out[len++] = '\t';
            else out[len++] = *p;
            p++;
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

static void json_escape(const char *src, char *dst, size_t sz) {
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 3 < sz; i++) {
        char c = src[i];
        if (c == '"' || c == '\\') { dst[j++] = '\\'; dst[j++] = c; }
        else if (c == '\n') { dst[j++] = '\\'; dst[j++] = 'n'; }
        else if (c == '\r') continue;
        else dst[j++] = c;
    }
    dst[j] = '\0';
}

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

    size_t tlen = strlen(d->text);
    size_t w = 0;
    while (w < tlen) {
        ssize_t r = write(in_p[1], d->text + w, tlen - w);
        if (r <= 0) break;
        w += (size_t)r;
    }
    close(in_p[1]);

    char diag_buf[32768];
    size_t n = 0;
    while (n + 1 < sizeof diag_buf) {
        ssize_t r = read(out_p[0], diag_buf + n, sizeof diag_buf - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    diag_buf[n] = '\0';
    close(out_p[0]);
    waitpid(pid, NULL, 0);

    char out[65536];
    snprintf(out, sizeof out,
             "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\","
             "\"params\":{\"uri\":\"%s\",\"diagnostics\":[", d->uri);

    int first = 1;
    char *line = diag_buf;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (line[0] == '{') {
            int ln = json_get_int(line, "line");
            int col = json_get_int(line, "col");
            char msg[512] = {0};
            if (json_get_str(line, "message", msg, sizeof msg)) {
                if (ln > 0) ln--;
                if (col > 0) col--;
                if (ln < 0) ln = 0;
                if (col < 0) col = 0;
                char emsg[1024], item[1280];
                json_escape(msg, emsg, sizeof emsg);
                snprintf(item, sizeof item,
                         "%s{\"range\":{\"start\":{\"line\":%d,\"character\":%d},"
                         "\"end\":{\"line\":%d,\"character\":%d}},"
                         "\"severity\":1,\"source\":\"wind\",\"message\":\"%s\"}",
                         first ? "" : ",", ln, col, ln, col + 1, emsg);
                strncat(out, item, sizeof out - strlen(out) - 1);
                first = 0;
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    strncat(out, "]}}", sizeof out - strlen(out) - 1);
    send_msg(out);
}


static void handle_completion(int id, Doc *d) {
    static const char *kw[] = {
        "func.", "global ", "int.", "str.", "frac.", "bool.",
        "use ", "c.import <", "if ", "else ", "while ", "for ",
        "return ", "terminal.paste -> ", "time.sleep(", "time.now()"
    };
    char out[32768];
    snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":[", id);
    int first = 1;
    for (size_t i = 0; i < sizeof kw / sizeof kw[0]; i++) {
        char item[256];
        snprintf(item, sizeof item, "%s{\"label\":\"%s\",\"kind\":14}", first ? "" : ",", kw[i]);
        strncat(out, item, sizeof out - strlen(out) - 1);
        first = 0;
    }
    if (d && d->text) {
        const char *p = d->text;
        while ((p = strstr(p, "func.")) != NULL) {
            p += 5;
            char name[128];
            size_t j = 0;
            while (*p && (isalnum((unsigned char)*p) || *p == '_') && j + 1 < sizeof name)
                name[j++] = *p++;
            name[j] = '\0';
            if (j > 0) {
                char item[256];
                snprintf(item, sizeof item, "%s{\"label\":\"%s\",\"kind\":3}", first ? "" : ",", name);
                strncat(out, item, sizeof out - strlen(out) - 1);
                first = 0;
            }
        }
    }
    strncat(out, "]}", sizeof out - strlen(out) - 1);
    send_msg(out);
}


static size_t extract_word_at(const char *text, int line, int ch, char *word, size_t sz) {
    const char *p = text;
    int cur_l = 0;
    while (*p && cur_l < line) {
        if (*p == '\n') cur_l++;
        p++;
    }
    const char *ls = p;
    for (int i = 0; i < ch && *p && *p != '\n'; i++) p++;
    while (p > ls && (isalnum((unsigned char)p[-1]) || p[-1] == '_')) p--;
    size_t wlen = 0;
    while (*p && (isalnum((unsigned char)*p) || *p == '_') && wlen + 1 < sz)
        word[wlen++] = *p++;
    word[wlen] = '\0';
    return wlen;
}

static void handle_definition(int id, Doc *d, int line, int ch) {
    if (!d || !d->text) {
        char out[128];
        snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":null}", id);
        send_msg(out);
        return;
    }
    char word[128];
    size_t wlen = extract_word_at(d->text, line, ch, word, sizeof word);

    char pat[160];
    snprintf(pat, sizeof pat, "func.%s(", word);
    const char *found = wlen > 0 ? strstr(d->text, pat) : NULL;
    if (!found) {
        char out[128];
        snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":null}", id);
        send_msg(out);
        return;
    }
    int fline = 0;
    for (const char *q = d->text; q < found; q++)
        if (*q == '\n') fline++;
    char out[2048];
    snprintf(out, sizeof out,
             "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":{\"uri\":\"%s\","
             "\"range\":{\"start\":{\"line\":%d,\"character\":0},"
             "\"end\":{\"line\":%d,\"character\":0}}}}",
             id, d->uri, fline, fline);
    send_msg(out);
}

static void handle_hover(int id, Doc *d, int line, int ch) {
    if (!d || !d->text) {
        char out[128];
        snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":null}", id);
        send_msg(out);
        return;
    }
    char word[128];
    size_t wlen = extract_word_at(d->text, line, ch, word, sizeof word);
    if (wlen == 0) {
        char out[128];
        snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":null}", id);
        send_msg(out);
        return;
    }

    char sig[512] = {0};
    char pat[160];
    snprintf(pat, sizeof pat, "func.%s(", word);
    const char *found = strstr(d->text, pat);
    if (found) {
        size_t i = 0;
        while (found[i] && found[i] != '\n' && found[i] != '{' && i + 1 < sizeof sig) {
            sig[i] = found[i];
            i++;
        }
        while (i > 0 && (sig[i - 1] == ' ' || sig[i - 1] == '\t' || sig[i - 1] == '\r')) i--;
        sig[i] = '\0';
    } else {
        const char *p = d->text;
        while ((p = strstr(p, "global ")) != NULL) {
            const char *q = p + 7;
            while (*q == ' ' || *q == '\t') q++;
            const char *dot = strchr(q, '.');
            const char *nl = strchr(q, '\n');
            if (dot && (!nl || dot < nl)) {
                const char *name = dot + 1;
                if (!strncmp(name, word, wlen) &&
                    !isalnum((unsigned char)name[wlen]) && name[wlen] != '_') {
                    size_t i = 0;
                    while (p[i] && p[i] != '\n' && p[i] != '\r' && i + 1 < sizeof sig) {
                        sig[i] = p[i];
                        i++;
                    }
                    sig[i] = '\0';
                    break;
                }
            }
            p += 7;
        }
    }

    if (!sig[0]) {
        char out[128];
        snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":null}", id);
        send_msg(out);
        return;
    }

    char esig[1024], out[1536];
    json_escape(sig, esig, sizeof esig);
    snprintf(out, sizeof out,
             "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":{\"contents\":{"
             "\"kind\":\"markdown\",\"value\":\"```wind\\n%s\\n```\"}}}",
             id, esig);
    send_msg(out);
}

static void handle_document_symbol(int id, Doc *d) {
    char out[65536];
    snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":[", id);
    if (d && d->text) {
        int first = 1;
        int ln = 0;
        const char *line_start = d->text;
        while (line_start && *line_start) {
            const char *nl = strchr(line_start, '\n');
            size_t llen = nl ? (size_t)(nl - line_start) : strlen(line_start);

            const char *p = line_start;
            while (p < line_start + llen) {
                const char *f = strstr(p, "func.");
                if (f && f < line_start + llen) {
                    const char *np = f + 5;
                    char name[128];
                    size_t j = 0;
                    while (np < line_start + llen && (isalnum((unsigned char)*np) || *np == '_') && j + 1 < sizeof name)
                        name[j++] = *np++;
                    name[j] = '\0';
                    if (j > 0) {
                        int col = (int)(f - line_start);
                        int ecol = col + 5 + (int)j;
                        char item[512];
                        snprintf(item, sizeof item,
                                 "%s{\"name\":\"%s\",\"kind\":12,"
                                 "\"range\":{\"start\":{\"line\":%d,\"character\":%d},\"end\":{\"line\":%d,\"character\":%d}},"
                                 "\"selectionRange\":{\"start\":{\"line\":%d,\"character\":%d},\"end\":{\"line\":%d,\"character\":%d}}}",
                                 first ? "" : ",", name, ln, col, ln, ecol, ln, col, ln, ecol);
                        strncat(out, item, sizeof out - strlen(out) - 1);
                        first = 0;
                    }
                    p = np;
                } else {
                    break;
                }
            }

            p = line_start;
            while (p < line_start + llen) {
                const char *g = strstr(p, "global ");
                if (g && g < line_start + llen) {
                    const char *q = g + 7;
                    while (q < line_start + llen && (*q == ' ' || *q == '\t')) q++;
                    while (q < line_start + llen && (isalnum((unsigned char)*q) || *q == '_')) q++;
                    if (q < line_start + llen && *q == '.') {
                        q++;
                        char name[128];
                        size_t j = 0;
                        while (q < line_start + llen && (isalnum((unsigned char)*q) || *q == '_') && j + 1 < sizeof name)
                            name[j++] = *q++;
                        name[j] = '\0';
                        if (j > 0) {
                            int col = (int)(g - line_start);
                            int ecol = (int)(q - line_start);
                            char item[512];
                            snprintf(item, sizeof item,
                                     "%s{\"name\":\"%s\",\"kind\":13,"
                                     "\"range\":{\"start\":{\"line\":%d,\"character\":%d},\"end\":{\"line\":%d,\"character\":%d}},"
                                     "\"selectionRange\":{\"start\":{\"line\":%d,\"character\":%d},\"end\":{\"line\":%d,\"character\":%d}}}",
                                     first ? "" : ",", name, ln, col, ln, ecol, ln, col, ln, ecol);
                            strncat(out, item, sizeof out - strlen(out) - 1);
                            first = 0;
                        }
                    }
                    p = g + 7;
                } else {
                    break;
                }
            }

            if (!nl) break;
            line_start = nl + 1;
            ln++;
        }
    }
    strncat(out, "]}", sizeof out - strlen(out) - 1);
    send_msg(out);
}

int main(int argc, char **argv) {
    if (argc > 1) snprintf(g_wind_bin, sizeof g_wind_bin, "%s", argv[1]);
    char *msg;
    while ((msg = read_msg()) != NULL) {
        char method[128] = {0};
        json_get_str(msg, "method", method, sizeof method);
        int id = json_get_int(msg, "id");

        if (!strcmp(method, "initialize")) {
            char out[1024];
            snprintf(out, sizeof out,
                     "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":{\"capabilities\":{"
                     "\"textDocumentSync\":1,"
                     "\"completionProvider\":{\"triggerCharacters\":[\".\"]},"
                     "\"definitionProvider\":true,"
                     "\"hoverProvider\":true,"
                     "\"documentSymbolProvider\":true}}}", id);
            send_msg(out);
        } else if (!strcmp(method, "shutdown")) {
            char out[128];
            snprintf(out, sizeof out, "{\"jsonrpc\":\"2.0\",\"id\":%d,\"result\":null}", id);
            send_msg(out);
        } else if (!strcmp(method, "exit")) {
            free(msg);
            break;
        } else if (!strcmp(method, "textDocument/didOpen") ||
                   !strcmp(method, "textDocument/didChange") ||
                   !strcmp(method, "textDocument/didSave")) {
            char uri[1024] = {0};
            if (json_get_str(msg, "uri", uri, sizeof uri)) {
                Doc *d = find_or_add_doc(uri);
                char *txt = json_get_str_alloc(msg, "text");
                if (d && txt) {
                    free(d->text);
                    d->text = txt;
                    publish_diagnostics(d);
                } else {
                    free(txt);
                }
            }
        } else if (!strcmp(method, "textDocument/completion")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            handle_completion(id, find_or_add_doc(uri));
        } else if (!strcmp(method, "textDocument/definition")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            int line = json_get_int(msg, "line");
            int ch = json_get_int(msg, "character");
            handle_definition(id, find_or_add_doc(uri), line, ch);
        } else if (!strcmp(method, "textDocument/hover")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            int line = json_get_int(msg, "line");
            int ch = json_get_int(msg, "character");
            handle_hover(id, find_or_add_doc(uri), line, ch);
        } else if (!strcmp(method, "textDocument/documentSymbol")) {
            char uri[1024] = {0};
            json_get_str(msg, "uri", uri, sizeof uri);
            handle_document_symbol(id, find_or_add_doc(uri));
        }
        free(msg);
    }
    return 0;
}
