// Host (Mac) tests for the pure-C parts: lounge_parse.c and tv_state.c.
// Run: firmware/test/run.sh
#include <stdio.h>
#include <string.h>
#include "lounge_parse.h"
#include "tv_state.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

typedef struct {
    tv_state_t st;
    unsigned flags;     // OR of everything since last clear
    int events, frames;
    char names[512];
} ctx_t;

static void on_event(int aid, const cJSON *ev, void *vctx)
{
    ctx_t *c = vctx;
    (void)aid;
    if (!ev) { c->frames++; return; }
    c->events++;
    strncat(c->names, lp_event_name(ev), sizeof(c->names) - strlen(c->names) - 2);
    strcat(c->names, ",");
    c->flags |= tv_apply(&c->st, ev);
}

static void feed_str(lp_parser_t *p, ctx_t *c, const char *s, size_t step)
{
    size_t n = strlen(s);
    for (size_t i = 0; i < n; i += step) {
        size_t k = (n - i < step) ? n - i : step;
        lp_feed(p, s + i, k, on_event, c);
    }
}

// Frames modelled on what the LG TV sent on 2026-12-13 (trimmed).
static const char *BIND =
    "512\n[[0,[\"c\",\"SID123\",\"\",8]],[1,[\"S\",\"GSESS456\"]],"
    "[2,[\"loungeStatus\",{\"devices\":\"[{\\\"name\\\":\\\"YouTube on TV\\\"}]\"}]],"
    "[3,[\"playlistModified\",{\"listId\":\"L\",\"firstVideoId\":\"AAA\",\"videoId\":\"AAA\"}]],"
    "[4,[\"onAutoplayModeChanged\",{\"autoplayMode\":\"ENABLED\"}]]]\n";

static const char *REPLAY_PLAIN =
    "300\n[[6,[\"onHasPreviousNextChanged\",{\"hasPrevious\":\"false\",\"hasNext\":\"true\"}]],"
    "[7,[\"nowPlaying\",{\"videoId\":\"AAA\",\"currentTime\":\"22.4\",\"state\":\"1\"}]],"
    "[8,[\"onStateChange\",{\"state\":\"1\"}]]]\n";

static const char *NEXT_VIDEO =
    "99\n[[9,[\"nowPlaying\",{\"videoId\":\"BBB\",\"state\":\"3\",\"listId\":\"L\"}]]]\n";

static const char *AD_START =
    "200\n[[10,[\"adPlaying\",{\"adState\":\"-1\",\"isSkippable\":\"true\",\"isSkipEnabled\":\"false\","
    "\"contentVideoId\":\"BBB\",\"adTitle\":\"Caf\xc3\xa9 [promo] \\\"quoted\\\"\"}]],"
    "[11,[\"onAdStateChange\",{\"adState\":\"1\",\"isSkipEnabled\":\"false\"}]]]\n";

static const char *AD_SKIP_ON =
    "80\n[[12,[\"onAdStateChange\",{\"currentTime\":\"5.017\",\"adState\":\"1\",\"isSkipEnabled\":\"true\"}]]]\n";

static const char *AD_SKIPPED =
    "80\n[[13,[\"onAdStateChange\",{\"adState\":\"1082\",\"isSkipEnabled\":\"false\"}]],"
    "[14,[\"onStateChange\",{\"state\":\"-1\",\"duration\":\"155\"}]]]\n";

// Replay when a new session connects in the middle of an ad, Skip already showing.
static const char *REPLAY_IN_AD =
    "400\n[[5,[\"nowPlaying\",{\"videoId\":\"CCC\",\"adState\":\"1\",\"adVideoId\":\"zz\"}]],"
    "[6,[\"adPlaying\",{\"adState\":\"1\",\"isSkippable\":\"true\",\"isSkipEnabled\":\"true\"}]]]\n";

static const char *UNSKIPPABLE =
    "100\n[[20,[\"adPlaying\",{\"adState\":\"1\",\"isSkippable\":\"false\",\"isSkipEnabled\":\"false\"}]]]\n";

static void run_sequence(size_t step)
{
    static lp_parser_t p;
    ctx_t c = {0};
    lp_init(&p);
    tv_reset(&c.st);

    feed_str(&p, &c, BIND, step);
    CHECK(c.frames == 1 && c.events == 5);
    CHECK(strcmp(c.st.video, "AAA") == 0);
    CHECK(!c.st.known);  // playlistModified gives the video but not ad state
    CHECK(p.max_aid == 4);

    c.flags = 0;
    feed_str(&p, &c, REPLAY_PLAIN, step);
    CHECK(c.st.known && !c.st.in_ad);
    CHECK(c.flags == TV_KNOWN);  // replay of the same video is not a change

    c.flags = 0;
    feed_str(&p, &c, NEXT_VIDEO, step);
    CHECK(c.flags == TV_VIDEO_CHANGED);
    CHECK(strcmp(c.st.video, "BBB") == 0);

    c.flags = 0;
    feed_str(&p, &c, AD_START, step);
    CHECK(c.st.in_ad && c.st.ad_skippable && !c.st.skip_enabled);
    CHECK(c.flags == 0);

    feed_str(&p, &c, AD_SKIP_ON, step);
    CHECK(c.st.skip_enabled);
    CHECK(c.flags == TV_SKIP_ENABLED);

    c.flags = 0;
    feed_str(&p, &c, AD_SKIPPED, step);
    CHECK(!c.st.in_ad && !c.st.skip_enabled);
    CHECK(c.flags == TV_AD_ENDED);
    CHECK(p.max_aid == 14);
    CHECK(strcmp(c.st.video, "BBB") == 0);
}

static void test_replay_in_ad(void)
{
    static lp_parser_t p;
    ctx_t c = {0};
    lp_init(&p);
    tv_reset(&c.st);
    feed_str(&p, &c, REPLAY_IN_AD, 1000);
    CHECK(c.st.known && c.st.in_ad && c.st.ad_skippable && c.st.skip_enabled);
    CHECK(c.flags == (TV_KNOWN | TV_SKIP_ENABLED));

    c.flags = 0;
    feed_str(&p, &c, UNSKIPPABLE, 1000);
    CHECK(c.st.in_ad && !c.st.ad_skippable && !c.st.skip_enabled);

    // Content resumes after the ad: nowPlaying without adState ends the ad.
    c.flags = 0;
    feed_str(&p, &c, "60\n[[21,[\"nowPlaying\",{\"videoId\":\"CCC\",\"state\":\"1\"}]]]\n", 1000);
    CHECK(!c.st.in_ad);
    CHECK(c.flags == TV_AD_ENDED);
}

static void test_garbage_and_noop(void)
{
    static lp_parser_t p;
    ctx_t c = {0};
    lp_init(&p);
    tv_reset(&c.st);
    feed_str(&p, &c, "junk line\n14\n[[30,[\"noop\"]]]\n", 3);
    CHECK(c.frames == 1 && c.events == 1);
    CHECK(strcmp(c.names, "noop,") == 0);
    CHECK(c.st.video[0] == 0 && c.flags == 0);
}

int main(void)
{
    size_t steps[] = {1, 2, 7, 64, 100000};
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) run_sequence(steps[i]);
    test_replay_in_ad();
    test_garbage_and_noop();
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("all host tests passed\n");
    return 0;
}
