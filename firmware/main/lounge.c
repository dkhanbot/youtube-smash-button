// YouTube lounge protocol, ported from tools/yt_remote.py (tested against an LG TV, Dec 2026).
#include "lounge.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lounge_parse.h"
#include "settings.h"

#define API "https://www.youtube.com/api/lounge"
#define REMOTE_NAME "Smash%%20Button"  /* inside a printf format */

static const char *TAG = "lounge";

static struct {
    char sid[64];
    char gsid[96];
    char token[512];
    int rid, ofs;
    bool bound;
} S;

static SemaphoreHandle_t s_lock;
static EventGroupHandle_t s_ev;
static tv_state_t s_tv;
static lp_parser_t s_parser;      // used only by the session task
static unsigned s_frame_flags;    // tv_apply flags gathered over one frame
static esp_http_client_handle_t s_cmd;  // reused for commands: keeps the TLS connection warm
#define LOUNGE_KICK BIT7          // internal: drop this session and bind a fresh one now
static int64_t s_bound_us;        // when the current session was bound

static size_t url_encode(char *dst, size_t size, const char *src)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (; *src && o + 4 < size; src++) {
        unsigned char c = (unsigned char)*src;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[o++] = (char)c;
        } else {
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 15];
        }
    }
    dst[o] = 0;
    return o;
}

static char s_https_err[160];

// Remember why the last HTTPS request failed, with memory figures (for the status page)
static void https_note_error(const char *step, esp_err_t err, int sock_errno)
{
    snprintf(s_https_err, sizeof(s_https_err), "%s: %s, errno %d; free memory %u, biggest block %u",
             step, esp_err_to_name(err), sock_errno,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    ESP_LOGW(TAG, "https %s", s_https_err);
}

const char *https_last_error(void) { return s_https_err; }

int https_post(const char *url, const char *content_type, const char *body,
               const char *extra_header_name, const char *extra_header_value,
               char *out, size_t out_size)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        https_note_error("client init failed", ESP_ERR_NO_MEM, 0);
        return -1;
    }
    esp_http_client_set_header(c, "Content-Type", content_type);
    if (extra_header_name) esp_http_client_set_header(c, extra_header_name, extra_header_value);
    int len = body ? (int)strlen(body) : 0;
    int status = -1;
    if (out && out_size) out[0] = 0;
    esp_err_t err = esp_http_client_open(c, len);
    if (err != ESP_OK) https_note_error("connect", err, esp_http_client_get_errno(c));
    else if (len && esp_http_client_write(c, body, len) != len) https_note_error("send", ESP_FAIL, esp_http_client_get_errno(c));
    else if (esp_http_client_fetch_headers(c) < 0) https_note_error("reply", ESP_FAIL, esp_http_client_get_errno(c));
    else {
        status = esp_http_client_get_status_code(c);
        if (status >= 300) snprintf(s_https_err, sizeof(s_https_err), "server answered HTTP %d", status);
        if (out && out_size) {
            size_t got = 0;
            int r;
            while (got < out_size - 1 &&
                   (r = esp_http_client_read(c, out + got, (int)(out_size - 1 - got))) > 0) {
                got += (size_t)r;
            }
            out[got] = 0;
        }
    }
    esp_http_client_cleanup(c);
    return status;
}

// ---- events -------------------------------------------------------------------------------

static EventBits_t to_bits(unsigned f)
{
    EventBits_t b = 0;
    if (f & TV_VIDEO_CHANGED) b |= LOUNGE_VIDEO_CHANGED;
    if (f & TV_AD_ENDED) b |= LOUNGE_AD_ENDED;
    if (f & TV_SKIP_ENABLED) b |= LOUNGE_SKIP_ENABLED;
    if (f & TV_KNOWN) b |= LOUNGE_STATE_KNOWN;
    return b;
}

static void on_event(int aid, const cJSON *ev, void *ctx)
{
    (void)aid;
    bool in_bind = ctx != NULL;
    if (!ev) {  // end of a frame: publish everything it changed at once
        if (s_frame_flags) xEventGroupSetBits(s_ev, to_bits(s_frame_flags));
        s_frame_flags = 0;
        return;
    }
    const char *name = lp_event_name(ev);
    if (in_bind && (strcmp(name, "c") == 0 || strcmp(name, "S") == 0)) {
        const cJSON *v = cJSON_GetArrayItem(ev, 1);
        if (cJSON_IsString(v)) {
            if (name[0] == 'c') strlcpy(S.sid, v->valuestring, sizeof(S.sid));
            else strlcpy(S.gsid, v->valuestring, sizeof(S.gsid));
        }
        return;
    }
    if (strcmp(name, "noop") == 0) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    unsigned f = tv_apply(&s_tv, ev);
    xSemaphoreGive(s_lock);
    s_frame_flags |= f;
    if (f || strcmp(name, "nowPlaying") == 0) {
        ESP_LOGI(TAG, "%s%s%s%s", name, (f & TV_VIDEO_CHANGED) ? " [video changed]" : "",
                 (f & TV_SKIP_ENABLED) ? " [skip enabled]" : "", (f & TV_AD_ENDED) ? " [ad ended]" : "");
    }
}

// ---- session ------------------------------------------------------------------------------

static bool refresh_token(void)
{
    char enc[200], body[220];
    url_encode(enc, sizeof(enc), g_settings.screen_id);
    snprintf(body, sizeof(body), "screen_ids=%s", enc);
    char *resp = malloc(4096);
    if (!resp) return false;
    int st = https_post(API "/pairing/get_lounge_token_batch", "application/x-www-form-urlencoded",
                        body, NULL, NULL, resp, 4096);
    bool ok = false;
    cJSON *j = st == 200 ? cJSON_Parse(resp) : NULL;
    const cJSON *tok = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(j, "screens"), 0), "loungeToken");
    if (cJSON_IsString(tok)) {
        strlcpy(S.token, tok->valuestring, sizeof(S.token));
        ok = true;
    } else {
        ESP_LOGW(TAG, "token refresh failed (HTTP %d)", st);
    }
    cJSON_Delete(j);
    free(resp);
    return ok;
}

static bool session_bind(void)
{
    char tok[600], rid[64];
    url_encode(tok, sizeof(tok), S.token);
    url_encode(rid, sizeof(rid), g_settings.remote_id);
    char *body = malloc(1024);
    char *resp = malloc(16384);
    if (!body || !resp) {
        free(body);
        free(resp);
        return false;
    }
    snprintf(body, 1024,
             "app=web&mdx-version=3&name=" REMOTE_NAME "&id=%s&device=REMOTE_CONTROL"
             "&capabilities=que%%2Cdsdtr%%2Catp&magnaKey=cloudPairedDevice&ui=false&theme=cl"
             "&loungeIdToken=%s", rid, tok);
    int st = https_post(API "/bc/bind?RID=1&VER=8&CVER=1&auth_failure_option=send_error",
                        "application/x-www-form-urlencoded", body, NULL, NULL, resp, 16384);
    bool ok = false;
    if (st == 200) {
        S.sid[0] = S.gsid[0] = 0;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        tv_reset(&s_tv);
        xSemaphoreGive(s_lock);
        lp_init(&s_parser);
        s_frame_flags = 0;
        lp_feed(&s_parser, resp, strlen(resp), on_event, (void *)1);
        ok = S.sid[0] && S.gsid[0];
    }
    if (!ok) ESP_LOGW(TAG, "bind failed (HTTP %d)", st);
    free(body);
    free(resp);
    return ok;
}

// One long-poll request. Returns 0 when the server ended it normally, 1 when the session is
// gone (rebind needed), 2 on a network error.
static int poll_once(void)
{
    char *url = malloc(1024);
    char tok[600], sid[96], gsid[128];
    if (!url) return 2;
    url_encode(tok, sizeof(tok), S.token);
    url_encode(sid, sizeof(sid), S.sid);
    url_encode(gsid, sizeof(gsid), S.gsid);
    snprintf(url, 1024, API "/bc/bind?SID=%s&gsessionid=%s&RID=rpc&VER=8&CVER=1&AID=%d"
             "&loungeIdToken=%s&TYPE=xmlhttp&CI=0", sid, gsid, s_parser.max_aid, tok);
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
        .buffer_size = 2048,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    free(url);
    if (!c) return 2;
    int result = 2;
    if (esp_http_client_open(c, 0) == ESP_OK && esp_http_client_fetch_headers(c) >= 0) {
        int st = esp_http_client_get_status_code(c);
        if (st == 200) {
            // Short reads, so a request for a fresh session (lounge_reconnect) is noticed within
            // a second instead of when the server ends the poll. 90 s of silence: connection dead.
            esp_http_client_set_timeout_ms(c, 1000);
            char buf[1024];
            int64_t last_data = esp_timer_get_time();
            for (;;) {
                int r = esp_http_client_read(c, buf, sizeof(buf));
                if (r > 0) {
                    lp_feed(&s_parser, buf, (size_t)r, on_event, NULL);
                    last_data = esp_timer_get_time();
                } else if (r == -ESP_ERR_HTTP_EAGAIN) {
                    if (xEventGroupGetBits(s_ev) & LOUNGE_KICK) { result = 1; break; }
                    if (esp_timer_get_time() - last_data > 90LL * 1000000) { result = 2; break; }
                } else {
                    result = r == 0 ? 0 : 2;
                    break;
                }
            }
        } else {
            ESP_LOGW(TAG, "long-poll HTTP %d: rebinding", st);
            result = 1;
        }
    }
    esp_http_client_cleanup(c);
    return result;
}

static void set_bound(bool b)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    S.bound = b;
    if (b) {
        S.rid = 2;
        S.ofs = 0;
        s_bound_us = esp_timer_get_time();
    }
    xSemaphoreGive(s_lock);
    if (b) xEventGroupSetBits(s_ev, LOUNGE_READY);
    else xEventGroupClearBits(s_ev, LOUNGE_READY | LOUNGE_STATE_KNOWN);
}

static void session_task(void *arg)
{
    (void)arg;
    int backoff_ms = 1000;
    for (;;) {
        if (!S.bound) {
            xEventGroupClearBits(s_ev, LOUNGE_KICK);
            if (g_settings.screen_id[0] && refresh_token() && session_bind()) {
                ESP_LOGI(TAG, "session bound");
                xEventGroupClearBits(s_ev, LOUNGE_KICK);  // this one is fresh: requests made during the bind are met
                set_bound(true);
                backoff_ms = 1000;
            } else {
                // wait, but wake at once for lounge_reconnect (a press, a new TV, Wi-Fi back)
                if (xEventGroupWaitBits(s_ev, LOUNGE_KICK, pdFALSE, pdFALSE, pdMS_TO_TICKS(backoff_ms)) & LOUNGE_KICK)
                    backoff_ms = 1000;
                else if (backoff_ms < 30000) backoff_ms *= 2;
                continue;
            }
        }
        int r = poll_once();
        if (r == 1) set_bound(false);
        else if (r == 2) vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// ---- public -------------------------------------------------------------------------------

void lounge_start(void)
{
    if (s_lock) return;
    s_lock = xSemaphoreCreateMutex();
    s_ev = xEventGroupCreate();
    xTaskCreate(session_task, "lounge", 8192, NULL, 5, NULL);
}

EventGroupHandle_t lounge_events(void) { return s_ev; }

void lounge_reconnect(void)
{
    if (!s_ev) return;  // not started yet
    set_bound(false);
    xEventGroupSetBits(s_ev, LOUNGE_KICK);
}

int64_t lounge_session_age_ms(void)
{
    return (xEventGroupGetBits(s_ev) & LOUNGE_READY) ? (esp_timer_get_time() - s_bound_us) / 1000 : -1;
}

void lounge_get_state(tv_state_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_tv;
    xSemaphoreGive(s_lock);
}

static int send_once(const char *url, const char *body)
{
    if (!s_cmd) {
        esp_http_client_config_t cfg = {
            .url = url,
            .method = HTTP_METHOD_POST,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .timeout_ms = 10000,
            .keep_alive_enable = true,
        };
        s_cmd = esp_http_client_init(&cfg);
        if (!s_cmd) return -1;
    }
    esp_http_client_set_url(s_cmd, url);
    esp_http_client_set_method(s_cmd, HTTP_METHOD_POST);
    esp_http_client_set_header(s_cmd, "Content-Type", "application/x-www-form-urlencoded");
    esp_http_client_set_post_field(s_cmd, body, (int)strlen(body));
    if (esp_http_client_perform(s_cmd) != ESP_OK) {
        esp_http_client_cleanup(s_cmd);  // likely a stale kept-alive connection
        s_cmd = NULL;
        return -1;
    }
    return esp_http_client_get_status_code(s_cmd);
}

esp_err_t lounge_command(const char *cmd)
{
    char *url = malloc(1024);
    char body[96], tok[600], sid[96], gsid[128];
    if (!url) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!S.bound) {
        xSemaphoreGive(s_lock);
        free(url);
        return ESP_ERR_INVALID_STATE;
    }
    url_encode(tok, sizeof(tok), S.token);
    url_encode(sid, sizeof(sid), S.sid);
    url_encode(gsid, sizeof(gsid), S.gsid);
    snprintf(url, 1024, API "/bc/bind?SID=%s&gsessionid=%s&RID=%d&VER=8&CVER=1&AID=%d&loungeIdToken=%s",
             sid, gsid, S.rid++, s_parser.max_aid, tok);
    snprintf(body, sizeof(body), "count=1&ofs=%d&req0__sc=%s", S.ofs++, cmd);
    xSemaphoreGive(s_lock);

    int st = send_once(url, body);
    if (st < 0) st = send_once(url, body);  // one retry on a fresh connection
    free(url);
    ESP_LOGI(TAG, "%s -> HTTP %d", cmd, st);
    if (st < 0 || st == 400 || st == 404 || st == 410) lounge_reconnect();  // next press gets a fresh one
    return st == 200 ? ESP_OK : ESP_FAIL;
}

esp_err_t lounge_pair(const char *code, char *err, size_t err_size)
{
    char digits[24];
    size_t n = 0;
    for (const char *p = code; *p && n < sizeof(digits) - 1; p++) {
        if (isdigit((unsigned char)*p)) digits[n++] = *p;
    }
    digits[n] = 0;
    if (n < 6) {
        snprintf(err, err_size, "That doesn't look like a TV code (expected 12 digits).");
        return ESP_ERR_INVALID_ARG;
    }
    char body[48];
    snprintf(body, sizeof(body), "pairing_code=%s", digits);
    char *resp = malloc(4096);
    if (!resp) return ESP_ERR_NO_MEM;
    int st = https_post(API "/pairing/get_screen", "application/x-www-form-urlencoded", body,
                        NULL, NULL, resp, 4096);
    cJSON *j = st == 200 ? cJSON_Parse(resp) : NULL;
    const cJSON *screen = cJSON_GetObjectItem(j, "screen");
    const cJSON *id = cJSON_GetObjectItem(screen, "screenId");
    const cJSON *name = cJSON_GetObjectItem(screen, "name");
    esp_err_t ret = ESP_FAIL;
    if (cJSON_IsString(id)) {
        strlcpy(g_settings.screen_id, id->valuestring, sizeof(g_settings.screen_id));
        strlcpy(g_settings.screen_name, cJSON_IsString(name) ? name->valuestring : "TV",
                sizeof(g_settings.screen_name));
        settings_save();
        ESP_LOGI(TAG, "paired with '%s'", g_settings.screen_name);
        lounge_reconnect();  // bind to the new TV now
        ret = ESP_OK;
    } else if (st < 0) {
        snprintf(err, err_size, "Couldn't reach YouTube. Check the Wi-Fi has internet.");
    } else {
        snprintf(err, err_size, "YouTube didn't accept the code (HTTP %d). Codes expire after a few "
                 "minutes: get a fresh one from the TV and try again.", st);
    }
    cJSON_Delete(j);
    free(resp);
    return ret;
}
