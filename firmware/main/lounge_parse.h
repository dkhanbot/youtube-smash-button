// Parser for the YouTube lounge "BrowserChannel" stream. Pure C (cJSON only), so it can be
// unit-tested on the Mac: see firmware/test/.
//
// The stream is a series of frames:   <length>\n[[aid,["eventName", arg, ...]], ...]
// The length prefix counts JavaScript characters, not bytes, so it is unreliable for UTF-8
// text; frames are found by bracket matching instead and the prefix is only skipped.
#pragma once
#include <stddef.h>
#include "cJSON.h"

#define LP_BUF_SIZE 24576

typedef void (*lp_event_cb)(int aid, const cJSON *event, void *ctx);  // event = ["name", args...]

typedef struct {
    char buf[LP_BUF_SIZE];
    size_t len;
    int max_aid;  // highest event id seen; sent back as AID so the server doesn't resend
} lp_parser_t;

void lp_init(lp_parser_t *p);

// Feed raw bytes (any split). Calls cb for every event of every complete frame, then
// cb(..., NULL, ctx) once per frame so callers can act after a whole batch is applied.
// Returns the number of frames parsed.
int lp_feed(lp_parser_t *p, const char *data, size_t n, lp_event_cb cb, void *ctx);

// Helpers for reading an event.
const char *lp_event_name(const cJSON *event);
const cJSON *lp_event_dict(const cJSON *event);  // first argument if it is an object, else NULL
const char *lp_dict_str(const cJSON *dict, const char *key);  // string value or NULL
