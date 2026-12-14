#include "lounge_parse.h"
#include <ctype.h>
#include <string.h>

void lp_init(lp_parser_t *p)
{
    p->len = 0;
    p->max_aid = 0;
}

// Find the end of the JSON array starting at s[0] == '['. Returns index one past the closing
// bracket, or 0 if the array is not complete yet.
static size_t array_end(const char *s, size_t n)
{
    int depth = 0;
    int in_str = 0, esc = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (in_str) {
            if (esc) esc = 0;
            else if (c == '\\') esc = 1;
            else if (c == '"') in_str = 0;
            continue;
        }
        if (c == '"') in_str = 1;
        else if (c == '[') depth++;
        else if (c == ']' && --depth == 0) return i + 1;
    }
    return 0;
}

static void emit_frame(lp_parser_t *p, const char *s, size_t n, lp_event_cb cb, void *ctx)
{
    cJSON *root = cJSON_ParseWithLength(s, n);
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return;
    }
    const cJSON *item;
    cJSON_ArrayForEach(item, root) {
        const cJSON *aid = cJSON_GetArrayItem(item, 0);
        const cJSON *ev = cJSON_GetArrayItem(item, 1);
        if (!cJSON_IsNumber(aid) || !cJSON_IsArray(ev)) continue;
        if (aid->valueint > p->max_aid) p->max_aid = aid->valueint;
        if (cb) cb(aid->valueint, ev, ctx);
    }
    if (cb) cb(p->max_aid, NULL, ctx);
    cJSON_Delete(root);
}

int lp_feed(lp_parser_t *p, const char *data, size_t n, lp_event_cb cb, void *ctx)
{
    int frames = 0;
    while (n > 0) {
        size_t take = n;
        if (take > sizeof(p->buf) - p->len) take = sizeof(p->buf) - p->len;
        memcpy(p->buf + p->len, data, take);
        p->len += take;
        data += take;
        n -= take;

        for (;;) {
            size_t i = 0;
            while (i < p->len && isspace((unsigned char)p->buf[i])) i++;
            size_t digits = i;
            while (i < p->len && isdigit((unsigned char)p->buf[i])) i++;
            if (i == p->len) break;  // need more data
            if (i > digits && p->buf[i] == '\n') i++;  // skip the length prefix
            if (i == p->len) break;
            if (p->buf[i] != '[') {  // garbage: drop up to the next line
                char *nl = memchr(p->buf + i, '\n', p->len - i);
                size_t drop = nl ? (size_t)(nl - p->buf) + 1 : p->len;
                memmove(p->buf, p->buf + drop, p->len - drop);
                p->len -= drop;
                continue;
            }
            size_t end = array_end(p->buf + i, p->len - i);
            if (!end) {
                if (p->len == sizeof(p->buf)) p->len = 0;  // frame too big for us: drop it
                break;
            }
            emit_frame(p, p->buf + i, end, cb, ctx);
            frames++;
            size_t used = i + end;
            memmove(p->buf, p->buf + used, p->len - used);
            p->len -= used;
        }
    }
    return frames;
}

const char *lp_event_name(const cJSON *event)
{
    const cJSON *name = cJSON_GetArrayItem(event, 0);
    return cJSON_IsString(name) ? name->valuestring : "";
}

const cJSON *lp_event_dict(const cJSON *event)
{
    const cJSON *a = cJSON_GetArrayItem(event, 1);
    return cJSON_IsObject(a) ? a : NULL;
}

const char *lp_dict_str(const cJSON *dict, const char *key)
{
    const cJSON *v = dict ? cJSON_GetObjectItemCaseSensitive(dict, key) : NULL;
    return cJSON_IsString(v) ? v->valuestring : NULL;
}
