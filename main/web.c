#include "web.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "app_config.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "logbuf.h"
#include "logstore.h"

static const char *TAG = "web";

#define MAX_LIST 64            /* batches shown */
#define NAME_MAX_LEN 40

/* ------------------------------------------------------------- helpers -- */

/* A batch name: digits, letters, '_' and '-', ending in .log. */
static bool valid_name(const char *n)
{
    size_t len = strlen(n);
    if (len < 5 || len >= NAME_MAX_LEN || strcmp(n + len - 4, ".log") != 0) {
        return false;
    }
    for (size_t i = 0; i < len - 4; i++) {
        char c = n[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

static bool query_param(httpd_req_t *req, const char *key, char *val, size_t size)
{
    char q[96];
    return httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
           httpd_query_key_value(q, key, val, size) == ESP_OK;
}

/* "00012_20261215-140322.log" -> "12: 2026-12-15 14:03:22",
 * "00013_boot00042-t000355.log" -> "13: boot 42, 355 s after power-on" */
static void describe(const char *n, char *out, size_t size)
{
    unsigned long batch = 0, boot = 0, up = 0;
    int y, mo, d, h, mi, s;
    if (sscanf(n, "%lu_%4d%2d%2d-%2d%2d%2d.log", &batch, &y, &mo, &d, &h, &mi, &s) == 7) {
        snprintf(out, size, "%lu: %04d-%02d-%02d %02d:%02d:%02d", batch, y, mo, d, h, mi, s);
    } else if (sscanf(n, "%lu_boot%lu-t%lu.log", &batch, &boot, &up) == 3) {
        snprintf(out, size, "%lu: boot %lu, %lu s after power-on (date unknown)", batch, boot, up);
    } else {
        snprintf(out, size, "%s", n);
    }
}

static int by_number_desc(const void *a, const void *b)
{
    long x = strtol(a, NULL, 10), y = strtol(b, NULL, 10);
    return (y > x) - (y < x);
}

/* --------------------------------------------------------------- pages -- */

static const char k_head[] =
    "<!DOCTYPE html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'><title>TV &amp; bed</title><style>"
    "body{font:15px sans-serif;margin:8px}pre{background:#111;color:#ddd;padding:6px;font-size:12px;"
    "white-space:pre-wrap;word-break:break-all}#c{height:60vh;overflow:auto}a{display:block;padding:4px 0}"
    "</style></head><body>";

static const char k_console[] =
    "<h3>Live log <small id=s></small></h3><pre id=c></pre>"
    "<script>"
    "var n=0,c=document.getElementById('c'),s=document.getElementById('s');"
    "fetch('/time?t='+Math.floor(Date.now()/1000)+'&z='+new Date().getTimezoneOffset());"
    "function p(){fetch('/live?from='+n).then(function(r){return r.text()}).then(function(t){"
    "var i=t.indexOf('\\n');n=+t.slice(0,i);t=t.slice(i+1);s.textContent='';if(t){"
    "var b=c.scrollTop+c.clientHeight>=c.scrollHeight-20;c.textContent+=t;"
    "var l=c.textContent.split('\\n');if(l.length>" "%d" ")c.textContent=l.slice(-" "%d" ").join('\\n');"
    "if(b)c.scrollTop=c.scrollHeight}}).catch(function(){s.textContent='(no connection)'})"
    ".then(function(){setTimeout(p," "%d" ")})}p()"
    "</script></body></html>";

static esp_err_t index_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr_chunk(req, k_head);
    httpd_resp_sendstr_chunk(req, "<h3>Saved logs</h3>");

    char (*names)[NAME_MAX_LEN] = malloc(MAX_LIST * NAME_MAX_LEN);
    int count = 0;
    DIR *d = names && logstore_mounted() ? opendir(LOGSTORE_BASE_PATH) : NULL;
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && count < MAX_LIST) {
            if (valid_name(de->d_name)) {    /* also: shorter than NAME_MAX_LEN */
                memcpy(names[count++], de->d_name, strlen(de->d_name) + 1);
            }
        }
        closedir(d);
        qsort(names, count, NAME_MAX_LEN, by_number_desc);
    }
    char line[200], label[80], path[80];
    for (int i = 0; i < count; i++) {
        struct stat st;
        snprintf(path, sizeof(path), LOGSTORE_BASE_PATH "/%s", names[i]);
        long size = stat(path, &st) == 0 ? (long)st.st_size : -1;
        describe(names[i], label, sizeof(label));
        snprintf(line, sizeof(line), "<a href='/batch?f=%s'>%s <small>(%ld kB)</small></a>", names[i], label,
                 (size + 1023) / 1024);
        httpd_resp_sendstr_chunk(req, line);
    }
    free(names);
    if (count == 0) {
        httpd_resp_sendstr_chunk(req, logstore_mounted() ? "<p>none yet - say \"Save logs\"</p>"
                                                         : "<p>log partition not available</p>");
    }

    char *js = malloc(sizeof(k_console) + 32);
    if (js) {
        snprintf(js, sizeof(k_console) + 32, k_console, WEB_CONSOLE_MAX_LINES, WEB_CONSOLE_MAX_LINES,
                 WEB_LIVE_POLL_MS);
        httpd_resp_sendstr_chunk(req, js);
        free(js);
    }
    return httpd_resp_sendstr_chunk(req, NULL);
}

static FILE *open_batch(httpd_req_t *req, char *name, size_t size)
{
    char path[80];
    if (!query_param(req, "f", name, size) || !valid_name(name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad name");
        return NULL;
    }
    snprintf(path, sizeof(path), LOGSTORE_BASE_PATH "/%s", name);
    FILE *f = fopen(path, "r");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such batch");
    }
    return f;
}

/* One batch as a page; the text is HTML-escaped while it is streamed. */
static esp_err_t batch_get(httpd_req_t *req)
{
    char name[NAME_MAX_LEN];
    FILE *f = open_batch(req, name, sizeof(name));
    if (!f) {
        return ESP_OK;
    }
    char label[80], buf[100];
    describe(name, label, sizeof(label));
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr_chunk(req, k_head);
    snprintf(buf, sizeof(buf), "<a href='/'>&larr; back</a><a href='/raw?f=%s'>download</a>", name);
    httpd_resp_sendstr_chunk(req, buf);
    httpd_resp_sendstr_chunk(req, "<h3>Batch ");
    httpd_resp_sendstr_chunk(req, label);
    httpd_resp_sendstr_chunk(req, "</h3><pre>");

    static const size_t IN = 256;
    char *in = malloc(IN), *out = malloc(IN * 5);
    esp_err_t err = (in && out) ? ESP_OK : ESP_ERR_NO_MEM;
    size_t n;
    while (err == ESP_OK && (n = fread(in, 1, IN, f)) > 0) {
        size_t o = 0;
        for (size_t i = 0; i < n; i++) {
            const char *e = in[i] == '<' ? "&lt;" : in[i] == '>' ? "&gt;" : in[i] == '&' ? "&amp;" : NULL;
            if (e) {
                size_t l = strlen(e);
                memcpy(out + o, e, l);
                o += l;
            } else {
                out[o++] = in[i];
            }
        }
        err = httpd_resp_send_chunk(req, out, o);
    }
    fclose(f);
    free(in);
    free(out);
    if (err != ESP_OK) {
        return err;
    }
    httpd_resp_sendstr_chunk(req, "</pre></body></html>");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t raw_get(httpd_req_t *req)
{
    char name[NAME_MAX_LEN];
    FILE *f = open_batch(req, name, sizeof(name));
    if (!f) {
        return ESP_OK;
    }
    char disp[80];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", name);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    char buf[256];
    size_t n;
    esp_err_t err = ESP_OK;
    while (err == ESP_OK && (n = fread(buf, 1, sizeof(buf), f)) > 0) {
        err = httpd_resp_send_chunk(req, buf, n);
    }
    fclose(f);
    return err == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : err;
}

/* First line: the sequence number to ask for next; then the log lines.
 * Read from RAM only. */
static esp_err_t live_get(httpd_req_t *req)
{
    char v[16];
    uint32_t from = query_param(req, "from", v, sizeof(v)) ? strtoul(v, NULL, 10) : 0;
    uint32_t next = logbuf_next_seq();
    uint32_t cap = logbuf_capacity();
    if (from > next) {
        from = 0;                      /* the ESP32 has restarted */
    }
    if (next - from > cap) {
        from = next - cap;
    }
    if (next - from > WEB_LIVE_MAX_LINES) {
        next = from + WEB_LIVE_MAX_LINES;   /* the rest comes with the next poll */
    }
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char line[LOG_LINE_MAX + 1];
    snprintf(line, sizeof(line), "%lu\n", (unsigned long)next);
    esp_err_t err = httpd_resp_sendstr_chunk(req, line);
    for (uint32_t s = from; s != next && err == ESP_OK; s++) {
        if (logbuf_get(s, line, sizeof(line) - 1)) {
            strcat(line, "\n");
            err = httpd_resp_sendstr_chunk(req, line);
        }
    }
    return err == ESP_OK ? httpd_resp_sendstr_chunk(req, NULL) : err;
}

static esp_err_t time_get(httpd_req_t *req)
{
    char v[24];
    if (query_param(req, "t", v, sizeof(v))) {
        time_t t = (time_t)strtoll(v, NULL, 10);
        char z[8];
        if (query_param(req, "z", z, sizeof(z))) {
            /* JS gives minutes west of UTC, POSIX TZ wants the same sign */
            int m = atoi(z);
            char tz[24];
            snprintf(tz, sizeof(tz), "UTC%c%d:%02d", m < 0 ? '-' : '+', abs(m) / 60, abs(m) % 60);
            setenv("TZ", tz, 1);
            tzset();
        }
        logstore_set_time(t);
    }
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "ok");
}

/* --------------------------------------------------------------- start -- */

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "a device connected to WiFi \"%s\" - open http://192.168.4.1", WIFI_AP_SSID);
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        ESP_LOGI(TAG, "a device left WiFi \"%s\"", WIFI_AP_SSID);
    }
}

bool web_start(void)
{
#if WEB_ENABLE
    esp_err_t err = esp_netif_init();
    if (err == ESP_OK) {
        err = esp_event_loop_create_default();
    }
    if (err == ESP_OK && !esp_netif_create_default_wifi_ap()) {
        err = ESP_FAIL;
    }
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if (err == ESP_OK) {
        err = esp_wifi_init(&init);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WiFi init failed: %s", esp_err_to_name(err));
        return false;
    }
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);

    wifi_config_t cfg = {
        .ap = {
            .ssid = WIFI_AP_SSID,
            .ssid_len = sizeof(WIFI_AP_SSID) - 1,
            .password = WIFI_AP_PASSWORD,
            .channel = WIFI_AP_CHANNEL,
            .max_connection = WIFI_AP_MAX_CONN,
            .authmode = sizeof(WIFI_AP_PASSWORD) > 1 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN,
        },
    };
    _Static_assert(sizeof(WIFI_AP_PASSWORD) == 1 || sizeof(WIFI_AP_PASSWORD) > 8,
                   "WIFI_AP_PASSWORD: empty (open network) or at least 8 characters");
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_AP, &cfg);
    }
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WiFi access point failed: %s", esp_err_to_name(err));
        return false;
    }
#ifdef WIFI_AP_MAX_TX_POWER_QDBM
    esp_wifi_set_max_tx_power(WIFI_AP_MAX_TX_POWER_QDBM);
#endif

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.stack_size = 6144;
    hc.max_open_sockets = 3;
    hc.lru_purge_enable = true;
    httpd_handle_t srv;
    err = httpd_start(&srv, &hc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "web server failed: %s", esp_err_to_name(err));
        return false;
    }
    static const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = index_get },
        { .uri = "/batch", .method = HTTP_GET, .handler = batch_get },
        { .uri = "/raw", .method = HTTP_GET, .handler = raw_get },
        { .uri = "/live", .method = HTTP_GET, .handler = live_get },
        { .uri = "/time", .method = HTTP_GET, .handler = time_get },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(srv, &uris[i]);
    }
    ESP_LOGI(TAG, "WiFi \"%s\" (%s) on channel %d - web page http://192.168.4.1", WIFI_AP_SSID,
             sizeof(WIFI_AP_PASSWORD) > 1 ? "password protected" : "OPEN", WIFI_AP_CHANNEL);
    return true;
#else
    ESP_LOGI(TAG, "WiFi / web page disabled (WEB_ENABLE 0)");
    return false;
#endif
}
