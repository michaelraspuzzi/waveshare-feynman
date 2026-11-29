/*
 * Wi-Fi: knows several networks, the ones in secrets.h plus any joined from Settings (kept in NVS),
 * and joins whichever known one is strongest, retrying in the background. Nothing waits on this:
 * the lecture plays offline, and questions check net_online() first.
 *
 * Settings can scan (net_scan) and ask to join a network (net_join). A join is tried once, next,
 * and the network is saved only if it connects, so a mistyped password isn't remembered.
 * One mutex keeps scans and connection attempts from overlapping; the radio can't do both.
 */
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "nvs.h"
#include "app.h"
#include "secrets.h"

static const char *TAG = "net";

typedef struct {
    char ssid[33], pass[65];
} known_t;

#define MAX_KNOWN 16
static known_t known[MAX_KNOWN];
static int n_known;

#define GOT_IP BIT0
#define LOST   BIT1
#define JOIN   BIT2

static EventGroupHandle_t ev;
static SemaphoreHandle_t radio;             /* scan vs. connect */
static volatile bool online;
static char current[33];
static known_t pending;                     /* a join asked for from Settings */
static volatile bool have_pending;
static volatile join_state_t join_state;

bool net_online(void) { return online; }
const char *net_name(void) { return online ? current : ""; }
join_state_t net_join_state(void) { return join_state; }

/* ------------------------------------------------------------------ known networks */

static int find_known(const char *ssid)
{
    for (int i = 0; i < n_known; i++)
        if (!strcmp(known[i].ssid, ssid)) return i;
    return -1;
}

static void add_known(const char *ssid, const char *pass)
{
    int i = find_known(ssid);
    if (i < 0) {
        if (n_known == MAX_KNOWN) return;
        i = n_known++;
    }
    strlcpy(known[i].ssid, ssid, sizeof(known[i].ssid));
    strlcpy(known[i].pass, pass, sizeof(known[i].pass));
}

/* NVS "wifi": n = count, s0/p0, s1/p1 ... newest last. */
static void load_saved(void)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) != ESP_OK) return;
    uint8_t n = 0;
    nvs_get_u8(h, "n", &n);
    for (int i = 0; i < n; i++) {
        char ks[8], kp[8], s[33] = "", p[65] = "";
        size_t ls = sizeof(s), lp = sizeof(p);
        snprintf(ks, sizeof(ks), "s%d", i);
        snprintf(kp, sizeof(kp), "p%d", i);
        if (nvs_get_str(h, ks, s, &ls) == ESP_OK && nvs_get_str(h, kp, p, &lp) == ESP_OK) add_known(s, p);
    }
    nvs_close(h);
}

static void save_network(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) != ESP_OK) return;
    uint8_t n = 0;
    nvs_get_u8(h, "n", &n);
    int slot = n;
    for (int i = 0; i < n; i++) {                               /* already saved: update in place */
        char ks[8], s[33] = "";
        size_t ls = sizeof(s);
        snprintf(ks, sizeof(ks), "s%d", i);
        if (nvs_get_str(h, ks, s, &ls) == ESP_OK && !strcmp(s, ssid)) slot = i;
    }
    if (slot < MAX_KNOWN) {
        char ks[8], kp[8];
        snprintf(ks, sizeof(ks), "s%d", slot);
        snprintf(kp, sizeof(kp), "p%d", slot);
        nvs_set_str(h, ks, ssid);
        nvs_set_str(h, kp, pass);
        if (slot == n) nvs_set_u8(h, "n", n + 1);
        nvs_commit(h);
    }
    nvs_close(h);
}

/* ------------------------------------------------------------------ events */

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = data;
        if (online) ESP_LOGW(TAG, "lost '%s' (reason %d)", current, e->reason);
        else ESP_LOGI(TAG, "couldn't join '%s' (reason %d)", current, e->reason);
        online = false;
        xEventGroupSetBits(ev, LOST);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "on '%s' as " IPSTR, current, IP2STR(&e->ip_info.ip));
        online = true;
        xEventGroupSetBits(ev, GOT_IP);
    }
}

/* ------------------------------------------------------------------ scanning */

static int cmp_rssi(const void *a, const void *b)
{
    return ((const net_ap_t *)b)->rssi - ((const net_ap_t *)a)->rssi;
}

/* Scan with the radio already held. Strongest first, one entry per name, hidden networks skipped. */
static int scan_locked(net_ap_t *out, int max)
{
    if (esp_wifi_scan_start(NULL, true) != ESP_OK) return 0;
    uint16_t n = 40;
    wifi_ap_record_t *aps = calloc(n, sizeof(wifi_ap_record_t));
    if (!aps) return 0;
    esp_wifi_scan_get_ap_records(&n, aps);
    int count = 0;
    for (int i = 0; i < n; i++) {
        const char *ssid = (const char *)aps[i].ssid;
        if (!ssid[0]) continue;
        int j;
        for (j = 0; j < count; j++)
            if (!strcmp(out[j].ssid, ssid)) break;
        if (j < count) {
            if (aps[i].rssi > out[j].rssi) out[j].rssi = aps[i].rssi;
            continue;
        }
        if (count == max) continue;
        strlcpy(out[count].ssid, ssid, sizeof(out[count].ssid));
        out[count].rssi = aps[i].rssi;
        out[count].secure = aps[i].authmode != WIFI_AUTH_OPEN;
        out[count].saved = find_known(ssid) >= 0;
        count++;
    }
    free(aps);
    qsort(out, count, sizeof(net_ap_t), cmp_rssi);
    return count;
}

int net_scan(net_ap_t *out, int max)
{
    xSemaphoreTake(radio, portMAX_DELAY);
    int n = scan_locked(out, max);
    xSemaphoreGive(radio);
    return n;
}

/* Strongest known network in range, or -1. Radio held. */
static int pick(void)
{
    net_ap_t aps[24];
    int n = scan_locked(aps, 24);
    for (int i = 0; i < n; i++) {                                /* sorted: the first known one wins */
        int j = find_known(aps[i].ssid);
        if (j >= 0) {
            ESP_LOGI(TAG, "joining '%s' (%d dBm)", known[j].ssid, aps[i].rssi);
            return j;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ joining */

void net_join(const char *ssid, const char *pass)
{
    strlcpy(pending.ssid, ssid, sizeof(pending.ssid));
    strlcpy(pending.pass, pass ? pass : "", sizeof(pending.pass));
    int j = find_known(ssid);                                     /* a saved network: no password typed */
    if (j >= 0 && !(pass && pass[0])) strlcpy(pending.pass, known[j].pass, sizeof(pending.pass));
    join_state = JOIN_TRYING;
    have_pending = true;
    xEventGroupSetBits(ev, JOIN);
}

/* One connection attempt with the radio held. True once it has an IP. */
static bool attempt(const char *ssid, const char *pass)
{
    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, pass, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WEP : WIFI_AUTH_OPEN;
    strlcpy(current, ssid, sizeof(current));
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    xEventGroupClearBits(ev, GOT_IP | LOST);
    esp_wifi_connect();
    EventBits_t b = xEventGroupWaitBits(ev, GOT_IP | LOST, pdTRUE, pdFALSE, pdMS_TO_TICKS(15000));
    if (b & GOT_IP) return true;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));                              /* let the disconnect event land */
    return false;
}

static void start_sntp_once(void)
{
    static bool started;
    if (started) return;
    started = true;
    setenv("TZ", "PST8PDT,M3.2.0,M11.1.0", 1);                  /* Pacific time, for the home screen clock */
    tzset();
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&cfg);
}

static void net_task(void *arg)
{
    for (;;) {
        bool ok = false;
        xSemaphoreTake(radio, portMAX_DELAY);
        if (have_pending) {
            known_t want = pending;
            have_pending = false;
            xEventGroupClearBits(ev, JOIN);
            ok = attempt(want.ssid, want.pass);
            if (ok) {
                add_known(want.ssid, want.pass);
                save_network(want.ssid, want.pass);
            }
            join_state = ok ? JOIN_OK : JOIN_FAILED;
        } else {
            int j = pick();
            if (j >= 0) ok = attempt(known[j].ssid, known[j].pass);
            else ESP_LOGI(TAG, "no known network in range");
        }
        xSemaphoreGive(radio);

        if (ok) {
            start_sntp_once();
            /* stay until we lose it, or Settings asks for another network */
            EventBits_t b = xEventGroupWaitBits(ev, LOST | JOIN, pdFALSE, pdFALSE, portMAX_DELAY);
            if (b & JOIN) {
                esp_wifi_disconnect();
                vTaskDelay(pdMS_TO_TICKS(300));
                online = false;
                continue;
            }
            xEventGroupClearBits(ev, LOST);
        }
        /* wait before trying again, unless a join comes in */
        xEventGroupWaitBits(ev, JOIN, pdFALSE, pdFALSE, pdMS_TO_TICKS(ok ? 3000 : 15000));
    }
}

void net_init(void)
{
    static const struct { const char *ssid, *pass; } builtin[] = WIFI_NETWORKS;
    for (int i = 0; i < (int)(sizeof(builtin) / sizeof(builtin[0])); i++) add_known(builtin[i].ssid, builtin[i].pass);
    load_saved();
    ESP_LOGI(TAG, "%d known networks", n_known);

    ev = xEventGroupCreate();
    radio = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);       /* nothing streams anymore: save battery */
    xTaskCreatePinnedToCore(net_task, "net", 6144, NULL, 4, NULL, 0);
}
