// What the TV is doing, built from lounge events. Pure C, unit-tested on the Mac.
#pragma once
#include <stdbool.h>
#include "cJSON.h"

typedef struct {
    char video[24];     // current (content) video id, "" if unknown
    bool known;         // TV has reported nowPlaying since the session started
    bool in_ad;
    bool ad_skippable;  // the current ad will offer a Skip button
    bool skip_enabled;  // the Skip button is showing now
} tv_state_t;

// Change flags returned by tv_apply.
#define TV_VIDEO_CHANGED (1u << 0)  // a different video started (only when one was known)
#define TV_AD_ENDED      (1u << 1)  // the ad was skipped or finished
#define TV_SKIP_ENABLED  (1u << 2)  // the ad's Skip button appeared
#define TV_KNOWN         (1u << 3)  // first nowPlaying of the session

void tv_reset(tv_state_t *s);
unsigned tv_apply(tv_state_t *s, const cJSON *event);
