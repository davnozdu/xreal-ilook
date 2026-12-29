#ifndef ILOOK_JSON_H
#define ILOOK_JSON_H

#include <stddef.h>

/* A small read-only JSON tree. The document owns everything in it. */
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };

struct jv {
    int type;
    const char *key;            /* name inside an object, else NULL */
    const char *str;            /* J_STR */
    double num;                 /* J_NUM, J_BOOL */
    const char *raw;            /* the value as it was written */
    int raw_len;
    struct jv *child, *next;    /* J_ARR, J_OBJ */
};

struct jdoc {
    struct jv *root;
    char *text;
    struct jblock *blocks;
};

/* Takes text (malloc'd, NUL-terminated) in any case. 0 = ok; free with json_free either way. */
int json_parse(struct jdoc *d, char *text);
void json_free(struct jdoc *d);

const struct jv *json_get(const struct jv *o, const char *key);
/* The portal's answers are written by hand: a number may come as text and the other way round. */
double json_num(const struct jv *o, const char *key);
int json_true(const struct jv *o, const char *key);
/* "" when missing; numbers come back as they were written */
void json_text(const struct jv *o, const char *key, char *out, size_t cap);
const char *json_str(const struct jv *o, const char *key);   /* NULL unless a non-empty string */

#endif
