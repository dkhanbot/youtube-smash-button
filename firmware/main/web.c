#include "web.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lounge.h"
#include "lwip/sockets.h"
#include "power.h"
#include "settings.h"
#include "wifi.h"

static const char *TAG = "web";
static volatile bool s_busy;
static volatile int64_t s_last_activity;
static bool s_setup_mode;

bool web_busy(void) { return s_busy; }
int64_t web_last_activity_us(void) { return s_last_activity; }
static void touch(void) { s_last_activity = esp_timer_get_time(); }

// ---- pages --------------------------------------------------------------------------------

#define STYLE \
    "<meta name=viewport content='width=device-width,initial-scale=1'><style>" \
    "body{font:17px -apple-system,system-ui,sans-serif;max-width:520px;margin:auto;padding:16px;" \
    "background:#111;color:#eee}h1{font-size:24px}h2{font-size:18px;margin-top:28px}" \
    "input,select,button{font:inherit;width:100%;box-sizing:border-box;padding:10px;margin:6px 0;" \
    "border-radius:8px;border:1px solid #555;background:#222;color:#eee}" \
    "button{background:#d22;border:0;font-weight:700}small{color:#aaa}" \
    "#msg{margin-top:14px;white-space:pre-wrap}.big{height:120px;font-size:30px;border-radius:60px}" \
    "td{padding:3px 12px 3px 0}</style>"

static const char SETUP_PAGE[] =
    "<!DOCTYPE html><html><head><meta charset=utf-8><title>Smash Button setup</title>" STYLE
    "</head><body><h1>Smash Button setup</h1>"
    "<h2>1. Your Wi-Fi</h2><select id=ssid><option>Scanning...</option></select>"
    "<input id=other placeholder='...or type a network name' autocapitalize=off>"
    "<input id=pass type=password placeholder='Wi-Fi password'>"
    "<small>Use a 2.4 GHz or 5 GHz network that has internet.</small>"
    "<h2>2. Your TV</h2><small>On the TV, open YouTube &rarr; Settings &rarr; <b>Link with TV code</b>, "
    "then type the 12-digit code here.</small>"
    "<input id=code inputmode=numeric placeholder='123 456 789 012'>"
    "<h2>3. Phone alerts (optional)</h2><small>Install the <b>ntfy</b> app and subscribe to this "
    "topic to get a low-battery alert. Clear it to turn alerts off.</small><input id=ntfy autocapitalize=off>"
    "<button id=go>Save and connect</button><div id=msg></div>"
    "<script>"
    "const $=id=>document.getElementById(id),msg=t=>$('msg').textContent=t;"
    "fetch('/status').then(r=>r.json()).then(s=>{$('ntfy').value=s.ntfy||''});"
    "fetch('/scan').then(r=>r.json()).then(l=>{$('ssid').innerHTML=l.map(n=>"
    "`<option>${n.ssid.replace(/</g,'&lt;')}</option>`).join('')||'<option></option>'});"
    "$('go').onclick=async()=>{const b=new URLSearchParams({ssid:$('other').value||$('ssid').value,"
    "pass:$('pass').value,code:$('code').value,ntfy:$('ntfy').value});"
    "$('go').disabled=true;msg('Connecting... your phone may drop off this network for a moment.');"
    "await fetch('/setup',{method:'POST',body:b});"
    "const t=setInterval(async()=>{try{const s=await (await fetch('/setupstatus')).json();msg(s.msg);"
    "if(s.done){clearInterval(t);if(!s.ok)$('go').disabled=false}}catch(e){}},1000)};"
    "</script></body></html>";

static const char STATUS_PAGE[] =
    "<!DOCTYPE html><html><head><meta charset=utf-8><title>Smash Button</title>" STYLE
    "</head><body><h1>Smash Button</h1><table id=st></table>"
    "<button class=big id=smash>SMASH</button><div id=msg></div>"
    "<h2>Link a TV</h2><small>On the TV: YouTube &rarr; Settings &rarr; Link with TV code.</small>"
    "<input id=code inputmode=numeric placeholder='123 456 789 012'><button id=pair>Link</button>"
    "<h2>Timers</h2><small>Sleep after this many minutes without a press (1-240):</small>"
    "<input id=sleepm type=number min=1 max=240>"
    "<small>At least this many seconds between skips (0 = as soon as the TV confirms; up to 60):</small>"
    "<input id=lock type=number min=0 max=60><button id=savetm>Save</button>"
    "<h2>Phone alerts (ntfy topic)</h2><input id=ntfy autocapitalize=off>"
    "<button id=savent>Save</button><button id=test>Send test alert</button>"
    "<h2>Firmware update</h2><input type=file id=fw accept=.bin><button id=up>Upload</button>"
    "<p><small>The button sleeps after its last press (see Timers). Press it to wake it before using "
    "this page. Changing Wi-Fi: hold the button 10 seconds to start setup.</small></p>"
    "<script>"
    "const $=id=>document.getElementById(id),msg=t=>$('msg').textContent=t;"
    "const post=(u,b)=>fetch(u,{method:'POST',body:b}).then(r=>r.json());"
    "async function load(){const s=await (await fetch('/status')).json();"
    "const rows={Battery:s.battery,TV:s.tv,'Now':s.now,'Wi-Fi':s.wifi,Signal:s.signal,Firmware:s.version};"
    "$('st').innerHTML=Object.entries(rows).map(([k,v])=>`<tr><td>${k}</td><td>${v}</td></tr>`).join('');"
    "if(document.activeElement!==$('ntfy'))$('ntfy').value=s.ntfy;"
    "for(const[id,v]of[['sleepm',s.sleep_min],['lock',s.lockout_s]])"
    "if(document.activeElement!==$(id)&&!$(id).dataset.edited)$(id).value=v}"
    "for(const id of['sleepm','lock'])$(id).oninput=()=>$(id).dataset.edited=1;"
    "load();setInterval(load,3000);"
    "$('smash').onclick=async()=>{msg('Smashing...');msg((await post('/smash','')).msg)};"
    "$('pair').onclick=async()=>{msg('Linking...');msg((await post('/pair',new URLSearchParams({code:$('code').value}))).msg)};"
    "$('savent').onclick=async()=>{msg((await post('/ntfy',new URLSearchParams({topic:$('ntfy').value}))).msg)};"
    "$('savetm').onclick=async()=>{const r=await post('/timers',new URLSearchParams({sleep:$('sleepm').value,lock:$('lock').value}));"
    "delete $('sleepm').dataset.edited;delete $('lock').dataset.edited;msg(r.msg);load()};"
    "$('test').onclick=async()=>{msg((await post('/ntfytest','')).msg)};"
    "$('up').onclick=async()=>{const f=$('fw').files[0];if(!f)return;msg('Uploading '+f.size+' bytes...');"
    "try{msg((await post('/update',f)).msg)}catch(e){msg('Upload failed: '+e)}};"
    "</script></body></html>";

// ---- helpers ------------------------------------------------------------------------------

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') {
            *o++ = ' ';
        } else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char hex[3] = {s[1], s[2], 0};
            *o++ = (char)strtol(hex, NULL, 16);
            s += 2;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

static bool form_get(const char *body, const char *key, char *out, size_t size)
{
    if (httpd_query_key_value(body, key, out, size) != ESP_OK) {
        out[0] = 0;
        return false;
    }
    url_decode(out);
    return true;
}

static char *read_body(httpd_req_t *req, size_t max)
{
    if (req->content_len > max) return NULL;
    char *b = calloc(1, req->content_len + 1);
    if (!b) return NULL;
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, b + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) {
            free(b);
            return NULL;
        }
        got += (size_t)r;
    }
    return b;
}

static esp_err_t send_json_msg(httpd_req_t *req, bool ok, const char *m)
{
    char out[400], esc[300];
    size_t o = 0;
    for (; *m && o + 2 < sizeof(esc); m++) {
        if (*m == '"' || *m == '\\') esc[o++] = '\\';
        esc[o++] = *m;
    }
    esc[o] = 0;
    snprintf(out, sizeof(out), "{\"ok\":%s,\"msg\":\"%s\"}", ok ? "true" : "false", esc);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

// ---- handlers -----------------------------------------------------------------------------

static esp_err_t root_get(httpd_req_t *req)
{
    touch();
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, s_setup_mode ? SETUP_PAGE : STATUS_PAGE);
}

static esp_err_t status_get(httpd_req_t *req)
{
    touch();
    char *out = malloc(1024);
    if (!out) return httpd_resp_send_500(req);
    app_status_json(out, 1024);
    httpd_resp_set_type(req, "application/json");
    esp_err_t r = httpd_resp_sendstr(req, out);
    free(out);
    return r;
}

static esp_err_t scan_get(httpd_req_t *req)
{
    touch();
    char *out = malloc(3072);
    if (!out) return httpd_resp_send_500(req);
    wifi_scan_json(out, 3072);
    httpd_resp_set_type(req, "application/json");
    esp_err_t r = httpd_resp_sendstr(req, out);
    free(out);
    return r;
}

// Setup runs in its own task: joining Wi-Fi can make the phone drop off the setup network,
// so the page polls /setupstatus instead of waiting on one long request.
static struct {
    char ssid[33], pass[65], code[32];
    volatile bool done, ok;
    char msg[240];
} s_setup;

static void setup_task(void *arg)
{
    (void)arg;
    s_busy = true;
    snprintf(s_setup.msg, sizeof(s_setup.msg), "Joining '%s'...", s_setup.ssid);
    if (!wifi_connect(s_setup.ssid, s_setup.pass, 20000)) {
        snprintf(s_setup.msg, sizeof(s_setup.msg),
                 "Couldn't join '%s'. Check the network name and password and try again.", s_setup.ssid);
        s_setup.ok = false;
        s_setup.done = true;
        s_busy = false;
        vTaskDelete(NULL);
    }
    strlcpy(g_settings.wifi_ssid, s_setup.ssid, sizeof(g_settings.wifi_ssid));
    strlcpy(g_settings.wifi_pass, s_setup.pass, sizeof(g_settings.wifi_pass));
    settings_save();
    if (s_setup.code[0]) {
        snprintf(s_setup.msg, sizeof(s_setup.msg), "Wi-Fi OK. Linking the TV...");
        char err[200];
        if (lounge_pair(s_setup.code, err, sizeof(err)) != ESP_OK) {
            snprintf(s_setup.msg, sizeof(s_setup.msg), "Wi-Fi saved, but the TV link failed: %s", err);
            s_setup.ok = false;
            s_setup.done = true;
            s_busy = false;
            vTaskDelete(NULL);
        }
    }
    if (!g_settings.screen_id[0]) {
        snprintf(s_setup.msg, sizeof(s_setup.msg), "Wi-Fi saved. Now enter the TV code to finish.");
        s_setup.ok = false;
        s_setup.done = true;
        s_busy = false;
        vTaskDelete(NULL);
    }
    snprintf(s_setup.msg, sizeof(s_setup.msg),
             "All set! Linked to '%s'. The button is restarting and ready to smash. "
             "You can switch your phone back to your normal Wi-Fi.", g_settings.screen_name);
    s_setup.ok = true;
    s_setup.done = true;
    vTaskDelay(pdMS_TO_TICKS(4000));  // let the page show the result
    esp_restart();
}

static esp_err_t setup_post(httpd_req_t *req)
{
    touch();
    if (s_busy) return send_json_msg(req, false, "Already working on it...");
    char *b = read_body(req, 1024);
    if (!b) return send_json_msg(req, false, "Bad request");
    char ntfy[64];
    form_get(b, "ssid", s_setup.ssid, sizeof(s_setup.ssid));
    form_get(b, "pass", s_setup.pass, sizeof(s_setup.pass));
    form_get(b, "code", s_setup.code, sizeof(s_setup.code));
    if (form_get(b, "ntfy", ntfy, sizeof(ntfy))) {
        strlcpy(g_settings.ntfy_topic, ntfy, sizeof(g_settings.ntfy_topic));
    }
    free(b);
    if (!s_setup.ssid[0]) return send_json_msg(req, false, "Pick a Wi-Fi network first.");
    s_setup.done = s_setup.ok = false;
    snprintf(s_setup.msg, sizeof(s_setup.msg), "Starting...");
    xTaskCreate(setup_task, "setup", 8192, NULL, 5, NULL);
    return send_json_msg(req, true, "Started");
}

static esp_err_t setupstatus_get(httpd_req_t *req)
{
    touch();
    char out[400], esc[300];
    size_t o = 0;
    for (const char *m = s_setup.msg; *m && o + 2 < sizeof(esc); m++) {
        if (*m == '"' || *m == '\\') esc[o++] = '\\';
        esc[o++] = *m;
    }
    esc[o] = 0;
    snprintf(out, sizeof(out), "{\"done\":%s,\"ok\":%s,\"msg\":\"%s\"}", s_setup.done ? "true" : "false",
             s_setup.ok ? "true" : "false", esc);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

static esp_err_t pair_post(httpd_req_t *req)
{
    touch();
    char *b = read_body(req, 256);
    char code[32], err[200];
    if (!b) return send_json_msg(req, false, "Bad request");
    form_get(b, "code", code, sizeof(code));
    free(b);
    if (lounge_pair(code, err, sizeof(err)) != ESP_OK) return send_json_msg(req, false, err);
    char m[120];
    snprintf(m, sizeof(m), "Linked to '%s'.", g_settings.screen_name);
    return send_json_msg(req, true, m);
}

static esp_err_t ntfy_post(httpd_req_t *req)
{
    touch();
    char *b = read_body(req, 256);
    if (!b) return send_json_msg(req, false, "Bad request");
    form_get(b, "topic", g_settings.ntfy_topic, sizeof(g_settings.ntfy_topic));
    free(b);
    settings_save();
    return send_json_msg(req, true, g_settings.ntfy_topic[0] ? "Saved." : "Phone alerts turned off.");
}

static esp_err_t timers_post(httpd_req_t *req)
{
    touch();
    char *b = read_body(req, 128);
    if (!b) return send_json_msg(req, false, "Bad request");
    char sl[8] = "", lk[8] = "";
    form_get(b, "sleep", sl, sizeof(sl));
    form_get(b, "lock", lk, sizeof(lk));
    free(b);
    char *e1, *e2;
    long s = strtol(sl, &e1, 10), l = strtol(lk, &e2, 10);
    if (!sl[0] || *e1 || s < 1 || s > SLEEP_MIN_MAX || !lk[0] || *e2 || l < 0 || l > LOCKOUT_S_MAX)
        return send_json_msg(req, false, "Sleep must be 1-240 minutes and the lockout 0-60 seconds.");
    g_settings.sleep_min = (uint16_t)s;
    g_settings.lockout_s = (uint16_t)l;
    settings_save();
    char m[120];
    if (l == 0) snprintf(m, sizeof(m), "Saved: sleeps after %ld min; next skip as soon as the TV confirms.", s);
    else snprintf(m, sizeof(m), "Saved: sleeps after %ld min; at least %ld second%s between skips.", s, l,
                  l == 1 ? "" : "s");
    return send_json_msg(req, true, m);
}

static esp_err_t ntfytest_post(httpd_req_t *req)
{
    touch();
    bool ok = ntfy_send("Smash Button", "Test alert: phone alerts are working.");
    if (ok) return send_json_msg(req, true, "Sent. Check your phone.");
    char m[220];
    snprintf(m, sizeof(m), "Couldn't send (%s).", g_settings.ntfy_topic[0] ? https_last_error() : "no topic");
    return send_json_msg(req, false, m);
}

static esp_err_t smash_post(httpd_req_t *req)
{
    touch();
    app_request_smash();
    return send_json_msg(req, true, "Pressed. Watch the TV (the status above updates in a few seconds).");
}

static esp_err_t update_post(httpd_req_t *req)
{
    touch();
    if (s_busy) return send_json_msg(req, false, "Busy, try again in a moment.");
    s_busy = true;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    esp_ota_handle_t h;
    if (!part || esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK) {
        s_busy = false;
        return send_json_msg(req, false, "Couldn't start the update.");
    }
    char *buf = malloc(4096);
    size_t left = req->content_len;
    bool ok = buf != NULL;
    while (ok && left > 0) {
        int r = httpd_req_recv(req, buf, left < 4096 ? left : 4096);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0 || esp_ota_write(h, buf, (size_t)r) != ESP_OK) ok = false;
        else left -= (size_t)r;
        touch();
    }
    free(buf);
    if (!ok) {
        esp_ota_abort(h);
        s_busy = false;
        return send_json_msg(req, false, "Upload failed part-way. Nothing was changed.");
    }
    if (esp_ota_end(h) != ESP_OK || esp_ota_set_boot_partition(part) != ESP_OK) {
        s_busy = false;
        return send_json_msg(req, false, "That file isn't valid firmware for this button. Nothing was changed.");
    }
    send_json_msg(req, true, "Updated. Restarting... reload this page in about 20 seconds.");
    ESP_LOGI(TAG, "firmware updated, restarting");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

// Phones probe a few URLs to detect sign-in pages; send all unknown paths to the setup page.
static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    if (!s_setup_mode) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, NULL, 0);
}

// ---- tiny DNS server for setup mode: every name resolves to 192.168.4.1 -------------------

static void dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (sock < 0 || bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "dns: socket failed");
        vTaskDelete(NULL);
    }
    uint8_t pkt[512];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(sock, pkt, sizeof(pkt) - 16, 0, (struct sockaddr *)&from, &fl);
        if (n < 12) continue;
        int qd = (pkt[4] << 8) | pkt[5];
        int i = 12;  // skip the question name
        while (i < n && pkt[i]) i += pkt[i] + 1;
        i += 5;      // zero byte + type + class
        if (qd < 1 || i > n) continue;
        bool is_a = pkt[i - 4] == 0 && pkt[i - 3] == 1;
        pkt[2] = 0x84 | (pkt[2] & 0x01);  // response, authoritative, keep RD
        pkt[3] = 0x80;                    // recursion available, no error
        pkt[4] = 0; pkt[5] = 1;           // one question
        pkt[6] = 0; pkt[7] = is_a ? 1 : 0;
        pkt[8] = pkt[9] = pkt[10] = pkt[11] = 0;
        n = i;
        if (is_a) {
            const uint8_t ans[] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1};
            memcpy(pkt + n, ans, sizeof(ans));
            n += sizeof(ans);
        }
        sendto(sock, pkt, n, 0, (struct sockaddr *)&from, fl);
    }
}

// ---- start --------------------------------------------------------------------------------

void web_start(bool setup_mode)
{
    s_setup_mode = setup_mode;
    touch();
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 10240;  // TV linking does HTTPS inside a handler
    cfg.max_uri_handlers = 16;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 20;
    httpd_handle_t srv;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "web server failed to start");
        return;
    }
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = root_get},
        {.uri = "/status", .method = HTTP_GET, .handler = status_get},
        {.uri = "/scan", .method = HTTP_GET, .handler = scan_get},
        {.uri = "/setup", .method = HTTP_POST, .handler = setup_post},
        {.uri = "/setupstatus", .method = HTTP_GET, .handler = setupstatus_get},
        {.uri = "/pair", .method = HTTP_POST, .handler = pair_post},
        {.uri = "/ntfy", .method = HTTP_POST, .handler = ntfy_post},
        {.uri = "/ntfytest", .method = HTTP_POST, .handler = ntfytest_post},
        {.uri = "/timers", .method = HTTP_POST, .handler = timers_post},
        {.uri = "/smash", .method = HTTP_POST, .handler = smash_post},
        {.uri = "/update", .method = HTTP_POST, .handler = update_post},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) httpd_register_uri_handler(srv, &uris[i]);
    httpd_register_err_handler(srv, HTTPD_404_NOT_FOUND, not_found);
    if (setup_mode) xTaskCreate(dns_task, "dns", 3072, NULL, 4, NULL);
    ESP_LOGI(TAG, "web server up (%s)", setup_mode ? "setup" : "status");
}
