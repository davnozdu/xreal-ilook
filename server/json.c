#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct jblock {
    struct jblock *next;
    size_t used, cap;
    char data[];
};

struct parser {
    struct jdoc *d;
    const char *p;
    int depth, failed;
};

static void *grab(struct parser *s, size_t n) {
    n = (n + 7) & ~(size_t)7;
    struct jblock *b = s->d->blocks;
    if (!b || b->cap - b->used < n) {
        size_t cap = n > 32768 ? n : 32768;
        b = malloc(sizeof *b + cap);
        if (!b) { s->failed = 1; return NULL; }
        b->next = s->d->blocks;
        b->used = 0;
        b->cap = cap;
        s->d->blocks = b;
    }
    void *out = b->data + b->used;
    b->used += n;
    return out;
}

static void space(struct parser *s) {
    while (*s->p == ' ' || *s->p == '\t' || *s->p == '\n' || *s->p == '\r') s->p++;
}

static int hex4(const char *p, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
              : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return -1;
        v = v * 16 + (unsigned)d;
    }
    *out = v;
    return 0;
}

static char *put_utf8(char *o, unsigned c) {
    if (c < 0x80) *o++ = (char)c;
    else if (c < 0x800) { *o++ = (char)(0xc0 | c >> 6); *o++ = (char)(0x80 | (c & 63)); }
    else if (c < 0x10000) {
        *o++ = (char)(0xe0 | c >> 12); *o++ = (char)(0x80 | (c >> 6 & 63)); *o++ = (char)(0x80 | (c & 63));
    } else {
        *o++ = (char)(0xf0 | c >> 18); *o++ = (char)(0x80 | (c >> 12 & 63));
        *o++ = (char)(0x80 | (c >> 6 & 63)); *o++ = (char)(0x80 | (c & 63));
    }
    return o;
}

/* at the opening quote; the decoded text is never longer than the written one */
static const char *string(struct parser *s) {
    const char *p = ++s->p;
    while (*p && *p != '"') {
        if (*p == '\\' && !*++p) break;
        p++;
    }
    if (*p != '"') { s->failed = 1; return NULL; }
    char *out = grab(s, (size_t)(p - s->p) + 1), *o = out;
    if (!out) return NULL;
    const char *end = p;
    for (p = s->p; p < end; p++) {
        if (*p != '\\') { *o++ = *p; continue; }
        unsigned c, low;
        switch (*++p) {
        case 'n': *o++ = '\n'; break;
        case 't': *o++ = '\t'; break;
        case 'r': *o++ = '\r'; break;
        case 'b': case 'f': *o++ = ' '; break;
        case 'u':
            if (end - p < 5 || hex4(p + 1, &c)) { s->failed = 1; return NULL; }
            p += 4;
            if (c >= 0xd800 && c < 0xdc00) {
                if (end - p >= 7 && p[1] == '\\' && p[2] == 'u' && !hex4(p + 3, &low) && low >= 0xdc00 && low < 0xe000) {
                    c = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
                    p += 6;
                } else c = '?';
            } else if ((c >= 0xdc00 && c < 0xe000) || !c) c = '?';
            o = put_utf8(o, c);
            break;
        default: *o++ = *p;
        }
    }
    *o = 0;
    s->p = end + 1;
    return out;
}

static struct jv *value(struct parser *s) {
    space(s);
    struct jv *v = grab(s, sizeof *v);
    if (!v || ++s->depth > 40) { s->failed = 1; return NULL; }
    memset(v, 0, sizeof *v);
    v->raw = s->p;
    char c = *s->p;
    if (c == '"') {
        v->type = J_STR;
        v->str = string(s);
    } else if (c == '{' || c == '[') {
        char close = c == '{' ? '}' : ']';
        v->type = c == '{' ? J_OBJ : J_ARR;
        struct jv **tail = &v->child;
        s->p++;
        space(s);
        if (*s->p == close) s->p++;
        else for (;;) {
            const char *key = NULL;
            if (close == '}') {
                space(s);
                if (*s->p != '"' || !(key = string(s))) { s->failed = 1; break; }
                space(s);
                if (*s->p++ != ':') { s->failed = 1; break; }
            }
            struct jv *item = value(s);
            if (s->failed) break;
            item->key = key;
            *tail = item;
            tail = &item->next;
            space(s);
            if (*s->p == ',') { s->p++; continue; }
            if (*s->p == close) { s->p++; break; }
            s->failed = 1;
            break;
        }
    } else if (!strncmp(s->p, "true", 4)) { v->type = J_BOOL; v->num = 1; s->p += 4; }
    else if (!strncmp(s->p, "false", 5)) { v->type = J_BOOL; s->p += 5; }
    else if (!strncmp(s->p, "null", 4)) s->p += 4;
    else {
        char *end;
        v->type = J_NUM;
        v->num = strtod(s->p, &end);
        if (end == s->p) s->failed = 1;
        s->p = end;
    }
    s->depth--;
    v->raw_len = (int)(s->p - v->raw);
    return s->failed ? NULL : v;
}

int json_parse(struct jdoc *d, char *text) {
    memset(d, 0, sizeof *d);
    d->text = text;
    struct parser s = {.d = d, .p = text};
    if (!text) return -1;
    if (!strncmp(s.p, "\xef\xbb\xbf", 3)) s.p += 3;
    d->root = value(&s);
    space(&s);
    return s.failed || *s.p ? -1 : 0;
}

void json_free(struct jdoc *d) {
    for (struct jblock *b = d->blocks; b;) {
        struct jblock *next = b->next;
        free(b);
        b = next;
    }
    free(d->text);
    memset(d, 0, sizeof *d);
}

const struct jv *json_get(const struct jv *o, const char *key) {
    if (!o || o->type != J_OBJ) return NULL;
    for (const struct jv *v = o->child; v; v = v->next)
        if (!strcmp(v->key, key)) return v;
    return NULL;
}

double json_num(const struct jv *o, const char *key) {
    const struct jv *v = json_get(o, key);
    if (!v) return 0;
    double n = v->type == J_NUM || v->type == J_BOOL ? v->num : v->type == J_STR ? strtod(v->str, NULL) : 0;
    return n > -1e15 && n < 1e15 ? n : 0;   /* also drops NaN */
}

int json_true(const struct jv *o, const char *key) { return json_num(o, key) == 1; }

const char *json_str(const struct jv *o, const char *key) {
    const struct jv *v = json_get(o, key);
    return v && v->type == J_STR && v->str[0] ? v->str : NULL;
}

void json_text(const struct jv *o, const char *key, char *out, size_t cap) {
    const struct jv *v = json_get(o, key);
    if (v && v->type == J_STR) snprintf(out, cap, "%s", v->str);
    else if (v && v->type == J_NUM) snprintf(out, cap, "%.*s", v->raw_len, v->raw);
    else out[0] = 0;
}
