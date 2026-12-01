// WiFi live read.
//
// The tester raises its own WPA2 access point (SoftAP). A phone joins it and
// opens http://192.168.4.1/ , which explains the current test in plain
// language, lists the stored ones, and links to the full text report. It is a closed point-to-point link: the board is the
// access point and nothing is routed to any other network.
//
// The radio is brought up WIFI_READ_START_DELAY_MS after boot so it never
// competes with the first, timing-critical USB enumeration. Set
// WIFI_READ_ENABLED to 0 for a radio-silent build.

#include "webread.h"

#include "config.h"

#if WIFI_READ_ENABLED

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "mdns.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "report.h"
#include "session.h"
#include "store.h"
#include "usb_probe.h"

// One HTTP request is served at a time, so these scratch buffers are shared.
static char s_sess_buf[2048];
static char s_tmp[512];

// ---------------------------------------------------------------------------
// The page
// ---------------------------------------------------------------------------

// main/page.html, embedded by the build (see main/CMakeLists.txt).
extern const char page_html_start[] asm("_binary_page_html_start");
extern const char page_html_end[] asm("_binary_page_html_end");

// ---------------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------------

static esp_err_t root_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    // EMBED_TXTFILES appends a NUL; do not send it.
    return httpd_resp_send(req, page_html_start, page_html_end - page_html_start - 1);
}

// Pick up the phone's clock from ?e=<epoch seconds>&z=<tz offset minutes>.
static void absorb_time_query(httpd_req_t *req)
{
    size_t qlen = httpd_req_get_url_query_len(req) + 1;
    if (qlen <= 1 || qlen > sizeof(s_tmp)) {
        return;
    }
    if (httpd_req_get_url_query_str(req, s_tmp, qlen) != ESP_OK) {
        return;
    }
    char ev[16];
    char zv[12];
    if (httpd_query_key_value(s_tmp, "e", ev, sizeof(ev)) != ESP_OK) {
        return;
    }
    uint32_t epoch = (uint32_t)strtoul(ev, NULL, 10);
    int16_t tz = 0;
    if (httpd_query_key_value(s_tmp, "z", zv, sizeof(zv)) == ESP_OK) {
        tz = (int16_t)atoi(zv);
    }
    session_set_wallclock(epoch, tz);
}

// The current test, plus the board state the page needs around it.
static esp_err_t live_get(httpd_req_t *req)
{
    session_rec_t rec;
    bool saved;
    bool fault;
    absorb_time_query(req);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    bool testing = session_live_snapshot(&rec, &saved, &fault);
    size_t n = testing ? report_session_to_json(&rec, s_sess_buf, sizeof(s_sess_buf)) : 0;
    if (n == 0) {
        strcpy(s_sess_buf, "null");
    }
    snprintf(s_tmp, sizeof(s_tmp),
             "{\"mode\":\"%s\",\"now\":%lu,\"saved\":%s,\"fault\":%s,\"count\":%u,\"next\":%u,"
             "\"av\":%d,\"fw\":\"%s\",\"s\":",
             testing ? "test" : "laptop", (unsigned long)probe_now_ms(),
             saved ? "true" : "false", fault ? "true" : "false", (unsigned)store_count(),
             (unsigned)store_next_number(), EICAR_ENABLED, STING_VERSION);
    httpd_resp_sendstr_chunk(req, s_tmp);
    httpd_resp_sendstr_chunk(req, s_sess_buf);
    httpd_resp_sendstr_chunk(req, "}");
    return httpd_resp_sendstr_chunk(req, NULL); // end
}

// Every stored session, oldest first, as a JSON array.
static esp_err_t sessions_get(httpd_req_t *req)
{
    session_rec_t rec;
    uint16_t count = store_count();
    uint16_t first = (uint16_t)(store_next_number() - count);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, "[");
    for (uint16_t i = 1; i <= count; i++) {
        if (!store_read(i, &rec) || report_session_to_json(&rec, s_sess_buf, sizeof(s_sess_buf)) == 0) {
            snprintf(s_sess_buf, sizeof(s_sess_buf), "{\"n\":%u,\"bad\":true}",
                     (unsigned)(first + i - 1));
        }
        if (i > 1) {
            httpd_resp_sendstr_chunk(req, ",");
        }
        if (httpd_resp_sendstr_chunk(req, s_sess_buf) != ESP_OK) {
            return ESP_FAIL; // phone went away
        }
    }
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t report_get(httpd_req_t *req)
{
    session_rec_t rec;
    uint16_t count = store_count();

    httpd_resp_set_type(req, "text/plain");

    int head = snprintf(s_tmp, sizeof(s_tmp),
                        "=== STING USB PORT LIVENESS REPORT ===\n"
                        "firmware : sting %s\n"
                        "tester   : USB %04x:%04x \"%s\" serial %s\n"
                        "window   : %d s observation per session\n"
                        "times    : seconds since tester power-up (no real-time clock)\n"
                        "sessions : %u\n",
                        STING_VERSION, USB_VID, USB_PID, USB_PRODUCT, probe_serial(),
                        OBSERVE_WINDOW_MS / 1000, (unsigned)count);
    if (head < 0) {
        head = 0;
    }
    httpd_resp_send_chunk(req, s_tmp, head);

    for (uint16_t i = 1; i <= count; i++) {
        if (store_read(i, &rec)) {
            size_t n = report_session_to_buf(&rec, s_sess_buf, sizeof(s_sess_buf));
            httpd_resp_send_chunk(req, s_sess_buf, n);
        } else {
            int n = snprintf(s_tmp, sizeof(s_tmp),
                             "\n--- Session %u ---\n  (record unreadable or from a different firmware version)\n",
                             (unsigned)i);
            httpd_resp_send_chunk(req, s_tmp, n > 0 ? n : 0);
        }
    }

    int tail = snprintf(s_tmp, sizeof(s_tmp), "\n=== END OF REPORT ===\n");
    httpd_resp_send_chunk(req, s_tmp, tail > 0 ? tail : 0);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static void start_http(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;
    config.max_uri_handlers = 4;

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) != ESP_OK) {
        return;
    }
    const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = root_get },
        { .uri = "/live", .method = HTTP_GET, .handler = live_get },
        { .uri = "/sessions", .method = HTTP_GET, .handler = sessions_get },
        { .uri = "/report", .method = HTTP_GET, .handler = report_get },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }
}

static void start_ap(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));

    wifi_config_t ap = { 0 };
    strlcpy((char *)ap.ap.ssid, WIFI_READ_SSID, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = (uint8_t)strlen((char *)ap.ap.ssid);
    ap.ap.channel = WIFI_READ_CHANNEL;
    ap.ap.max_connection = WIFI_READ_MAX_CONN;

    const char *pw = WIFI_READ_PASSWORD;
    if (strlen(pw) >= 8) {
        strlcpy((char *)ap.ap.password, pw, sizeof(ap.ap.password));
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        ap.ap.authmode = WIFI_AUTH_OPEN; // too short for WPA2: fall back to open
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());

    // Advertise http://<hostname>.local/ over mDNS. Resolves on Apple devices
    // and most desktops; many Android browsers do not resolve .local, so the
    // page is always reachable at the numeric AP address 192.168.4.1 as well.
    if (mdns_init() == ESP_OK) {
        mdns_hostname_set(WIFI_READ_HOSTNAME);
        mdns_instance_name_set("STING USB Port Liveness Tester");
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    }

    start_http();
}

static void webread_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(WIFI_READ_START_DELAY_MS));
    start_ap();
    vTaskDelete(NULL);
}

void webread_start(void)
{
    xTaskCreate(webread_task, "webread", 4096, NULL, 2, NULL);
}

#else // WIFI_READ_ENABLED == 0

void webread_start(void) {}

#endif
