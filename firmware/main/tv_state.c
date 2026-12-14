#include "tv_state.h"
#include <string.h>
#include "lounge_parse.h"

void tv_reset(tv_state_t *s)
{
    memset(s, 0, sizeof(*s));
}

static bool is_true(const char *v) { return v && strcmp(v, "true") == 0; }

// adState "0" = ad finished, "1082" = ad skipped (seen on an LG webOS TV, Dec 2026).
static bool ad_over(const char *st) { return st && (strcmp(st, "0") == 0 || strcmp(st, "1082") == 0); }

unsigned tv_apply(tv_state_t *s, const cJSON *event)
{
    const char *name = lp_event_name(event);
    const cJSON *d = lp_event_dict(event);
    unsigned flags = 0;

    if (strcmp(name, "playlistModified") == 0) {
        // Sent in the bind response: gives the current video before any nowPlaying arrives.
        const char *vid = lp_dict_str(d, "videoId");
        if (vid && !s->video[0]) strncpy(s->video, vid, sizeof(s->video) - 1);
    } else if (strcmp(name, "nowPlaying") == 0) {
        const char *vid = lp_dict_str(d, "videoId");
        if (!vid || !vid[0]) return 0;  // empty nowPlaying: nothing on screen
        if (s->video[0] && strcmp(s->video, vid) != 0) flags |= TV_VIDEO_CHANGED;
        strncpy(s->video, vid, sizeof(s->video) - 1);
        s->video[sizeof(s->video) - 1] = 0;
        const char *ad = lp_dict_str(d, "adState");
        bool was_in_ad = s->in_ad;
        s->in_ad = ad && !ad_over(ad);
        if (was_in_ad && !s->in_ad) flags |= TV_AD_ENDED;
        if (!s->in_ad) s->ad_skippable = s->skip_enabled = false;
        if (!s->known) flags |= TV_KNOWN;
        s->known = true;
    } else if (strcmp(name, "adPlaying") == 0) {
        bool had_skip = s->skip_enabled;
        s->in_ad = true;
        s->ad_skippable = is_true(lp_dict_str(d, "isSkippable"));
        s->skip_enabled = is_true(lp_dict_str(d, "isSkipEnabled"));
        if (s->skip_enabled && !had_skip) flags |= TV_SKIP_ENABLED;
    } else if (strcmp(name, "onAdStateChange") == 0) {
        const char *st = lp_dict_str(d, "adState");
        if (ad_over(st)) {
            if (s->in_ad) flags |= TV_AD_ENDED;
            s->in_ad = s->ad_skippable = s->skip_enabled = false;
        } else {
            bool had_skip = s->skip_enabled;
            s->in_ad = true;
            s->skip_enabled = is_true(lp_dict_str(d, "isSkipEnabled"));
            if (s->skip_enabled && !had_skip) flags |= TV_SKIP_ENABLED;
        }
    }
    return flags;
}
