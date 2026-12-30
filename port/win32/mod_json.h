/* Lightweight JSON parser shared by glTF, sidecars and mod manifests. */
#ifndef WIN32_MOD_JSON_H
#define WIN32_MOD_JSON_H

#include <stdlib.h>
#include <string.h>

enum { MOD_JSON_MAX_DEPTH = 64 };

typedef enum {
    J_NULL = 0,
    J_BOOL,
    J_NUM,
    J_STR,
    J_ARR,
    J_OBJ
} JType;

typedef struct JVal JVal;

typedef struct {
    char *key;
    JVal *val;
} JMember;

struct JVal {
    JType type;
    union {
        int b;
        double num;
        char *str;
        struct { JVal **items; size_t count; size_t cap; } arr;
        struct { JMember *items; size_t count; size_t cap; } obj;
    } u;
};

typedef struct {
    const char *p;
    const char *end;
    int depth;
} JParser;

static inline void jval_free(JVal *v) {
    if (!v) return;
    if (v->type == J_STR) {
        free(v->u.str);
    } else if (v->type == J_ARR) {
        for (size_t i = 0; i < v->u.arr.count; i++)
            jval_free(v->u.arr.items[i]);
        free(v->u.arr.items);
    } else if (v->type == J_OBJ) {
        for (size_t i = 0; i < v->u.obj.count; i++) {
            free(v->u.obj.items[i].key);
            jval_free(v->u.obj.items[i].val);
        }
        free(v->u.obj.items);
    }
    free(v);
}

static inline void j_skip_ws(JParser *jp) {
    while (jp->p < jp->end) {
        const char c = *jp->p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            jp->p++;
        else
            break;
    }
}

static inline unsigned j_hex4(const char *p) {
    unsigned value = 0;
    for (int i = 0; i < 4; i++) {
        unsigned digit;
        if (p[i] >= '0' && p[i] <= '9') digit = p[i] - '0';
        else if (p[i] >= 'a' && p[i] <= 'f') digit = p[i] - 'a' + 10;
        else if (p[i] >= 'A' && p[i] <= 'F') digit = p[i] - 'A' + 10;
        else return 0;
        value = (value << 4) | digit;
    }
    return value;
}

static inline size_t j_parse_unicode(JParser *jp, char out[4]) {
    unsigned cp = 0;
    if (jp->end - jp->p >= 4) {
        cp = j_hex4(jp->p);
        jp->p += 4;
    }
    if (cp >= 0xd800 && cp <= 0xdbff && jp->end - jp->p >= 6 &&
        jp->p[0] == '\\' && jp->p[1] == 'u') {
        unsigned low = j_hex4(jp->p + 2);
        if (low >= 0xdc00 && low <= 0xdfff) {
            jp->p += 6;
            cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
        }
    }
    if (!cp || (cp >= 0xd800 && cp <= 0xdfff))
        cp = 0xfffd; /* Preserve the C-string terminator for callers. */
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    size_t len = cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
    const unsigned prefix[] = {0, 0, 0xc0, 0xe0, 0xf0};
    for (size_t i = len - 1; i > 0; i--) {
        out[i] = (char)(0x80 | (cp & 0x3f));
        cp >>= 6;
    }
    out[0] = (char)(prefix[len] | cp);
    return len;
}

static inline char *j_parse_string(JParser *jp) {
    if (jp->p >= jp->end || *jp->p != '"')
        return NULL;
    jp->p++;
    size_t cap = 32, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;
    while (jp->p < jp->end) {
        char c = *jp->p++;
        if (c == '"') {
            buf[len] = '\0';
            return buf;
        }
        if (len + 5 > cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        if (c == '\\') {
            if (jp->p >= jp->end) break;
            const char e = *jp->p++;
            switch (e) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u':
                len += j_parse_unicode(jp, buf + len);
                continue;
            default: c = e; break;
            }
        }
        buf[len++] = c;
    }
    free(buf);
    return NULL;
}

static inline JVal *j_parse_value(JParser *jp) {
    if (jp->depth >= MOD_JSON_MAX_DEPTH)
        return NULL;
    j_skip_ws(jp);
    if (jp->p >= jp->end)
        return NULL;

    JVal *v = (JVal *)calloc(1, sizeof(JVal));
    if (!v) return NULL;

    const char c = *jp->p;
    if (c == 'n' && jp->end - jp->p >= 4 && !memcmp(jp->p, "null", 4)) {
        v->type = J_NULL;
        jp->p += 4;
        return v;
    }
    if (c == 't' && jp->end - jp->p >= 4 && !memcmp(jp->p, "true", 4)) {
        v->type = J_BOOL;
        v->u.b = 1;
        jp->p += 4;
        return v;
    }
    if (c == 'f' && jp->end - jp->p >= 5 && !memcmp(jp->p, "false", 5)) {
        v->type = J_BOOL;
        v->u.b = 0;
        jp->p += 5;
        return v;
    }
    if (c == '"') {
        v->type = J_STR;
        v->u.str = j_parse_string(jp);
        if (!v->u.str) { free(v); return NULL; }
        return v;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        char *num_end = NULL;
        v->type = J_NUM;
        v->u.num = strtod(jp->p, &num_end);
        if (num_end == jp->p || num_end > jp->end) {
            free(v);
            return NULL;
        }
        jp->p = num_end;
        return v;
    }
    if (c == '[') {
        v->type = J_ARR;
        jp->p++;
        jp->depth++;
        j_skip_ws(jp);
        if (jp->p < jp->end && *jp->p == ']') {
            jp->p++;
            jp->depth--;
            return v;
        }
        while (jp->p < jp->end) {
            JVal *item = j_parse_value(jp);
            if (!item) { jp->depth--; jval_free(v); return NULL; }
            if (v->u.arr.count == v->u.arr.cap) {
                size_t ncap = v->u.arr.cap ? v->u.arr.cap * 2 : 8;
                JVal **ni = (JVal **)realloc(v->u.arr.items, ncap * sizeof(JVal *));
                if (!ni) { jval_free(item); jp->depth--; jval_free(v); return NULL; }
                v->u.arr.items = ni;
                v->u.arr.cap = ncap;
            }
            v->u.arr.items[v->u.arr.count++] = item;
            j_skip_ws(jp);
            if (jp->p < jp->end && *jp->p == ',') {
                jp->p++;
                continue;
            }
            if (jp->p < jp->end && *jp->p == ']') {
                jp->p++;
                jp->depth--;
                return v;
            }
            break;
        }
        jp->depth--;
        jval_free(v);
        return NULL;
    }
    if (c == '{') {
        v->type = J_OBJ;
        jp->p++;
        jp->depth++;
        j_skip_ws(jp);
        if (jp->p < jp->end && *jp->p == '}') {
            jp->p++;
            jp->depth--;
            return v;
        }
        while (jp->p < jp->end) {
            j_skip_ws(jp);
            char *key = j_parse_string(jp);
            if (!key) { jp->depth--; jval_free(v); return NULL; }
            j_skip_ws(jp);
            if (jp->p >= jp->end || *jp->p != ':') {
                free(key);
                jp->depth--;
                jval_free(v);
                return NULL;
            }
            jp->p++;
            JVal *val = j_parse_value(jp);
            if (!val) {
                free(key);
                jp->depth--;
                jval_free(v);
                return NULL;
            }
            if (v->u.obj.count == v->u.obj.cap) {
                size_t ncap = v->u.obj.cap ? v->u.obj.cap * 2 : 8;
                JMember *nm = (JMember *)realloc(v->u.obj.items, ncap * sizeof(JMember));
                if (!nm) {
                    free(key);
                    jval_free(val);
                    jp->depth--;
                    jval_free(v);
                    return NULL;
                }
                v->u.obj.items = nm;
                v->u.obj.cap = ncap;
            }
            v->u.obj.items[v->u.obj.count].key = key;
            v->u.obj.items[v->u.obj.count].val = val;
            v->u.obj.count++;
            j_skip_ws(jp);
            if (jp->p < jp->end && *jp->p == ',') {
                jp->p++;
                continue;
            }
            if (jp->p < jp->end && *jp->p == '}') {
                jp->p++;
                jp->depth--;
                return v;
            }
            break;
        }
        jp->depth--;
        jval_free(v);
        return NULL;
    }

    free(v);
    return NULL;
}

static inline const JVal *j_get(const JVal *obj, const char *key) {
    if (!obj || obj->type != J_OBJ) return NULL;
    for (size_t i = 0; i < obj->u.obj.count; i++) {
        if (!strcmp(obj->u.obj.items[i].key, key))
            return obj->u.obj.items[i].val;
    }
    return NULL;
}

static inline const JVal *j_at(const JVal *arr, size_t idx) {
    if (!arr || arr->type != J_ARR || idx >= arr->u.arr.count) return NULL;
    return arr->u.arr.items[idx];
}

static inline int j_int(const JVal *v, int def) {
    return (v && v->type == J_NUM) ? (int)v->u.num : def;
}

static inline double j_num(const JVal *v, double def) {
    return (v && v->type == J_NUM) ? v->u.num : def;
}

static inline int j_bool(const JVal *v, int def) {
    return (v && v->type == J_BOOL) ? v->u.b : def;
}

static inline const char *j_str(const JVal *v) {
    return (v && v->type == J_STR) ? v->u.str : NULL;
}

#endif
