/*
 * Settings: Display (brightness, auto-sleep) and Wi-Fi.
 *
 * Wi-Fi shows the network in use, scans for others, and joins the one you tap: open
 * networks straight away, saved ones with their saved password, others after you type the password
 * on the on-screen keyboard. A network is remembered once it connects.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "app.h"

#define MAX_APS 20
#define BLUE    0xebebeb   /* accent: off-white, like the rest of the UI */

static lv_obj_t *panel, *status_lbl, *status_sub, *list, *scan_btn, *scan_lbl, *spinner;
static lv_obj_t *pw_page, *pw_title, *pw_ta, *pw_err, *kb;
static lv_obj_t *wifi_page, *wifi_value, *bri_slider, *bri_val, *sleep_pill[APP_SLEEP_N];
static net_ap_t aps[MAX_APS];
static volatile int n_aps = -1;             /* -1: never scanned */
static volatile bool scanning, scan_ready;
static char joining[33];
static bool joining_secure;
static bool join_watch;
static TickType_t join_started;

/* ------------------------------------------------------------------ scanning (worker task) */

static void scan_task(void *arg)
{
    static net_ap_t found[MAX_APS];
    int n = net_scan(found, MAX_APS);
    ui_lock();
    memcpy(aps, found, sizeof(found));
    n_aps = n;
    scanning = false;
    scan_ready = true;
    ui_unlock();
    vTaskDelete(NULL);
}

static void start_scan(void)   /* lock held */
{
    if (scanning) return;
    scanning = true;
    lv_label_set_text(scan_lbl, "Scanning...");
    lv_obj_remove_flag(spinner, LV_OBJ_FLAG_HIDDEN);
    xTaskCreatePinnedToCore(scan_task, "scan", 4096, NULL, 3, NULL, 0);
}

/* ------------------------------------------------------------------ list */

static const char *bars(int rssi)
{
    return rssi > -55 ? "||||" : rssi > -67 ? "|||" : rssi > -78 ? "||" : "|";
}

static void show_password(const char *ssid);

static void begin_join(const char *ssid, const char *pass, bool secure)   /* lock held */
{
    strlcpy(joining, ssid, sizeof(joining));
    joining_secure = secure;
    net_join(ssid, pass);
    join_watch = true;
    join_started = xTaskGetTickCount();
    settings_tick();
}

static void ap_clicked(lv_event_t *e)
{
    const net_ap_t *ap = &aps[(intptr_t)lv_event_get_user_data(e)];
    if (!strcmp(ap->ssid, net_name())) return;                  /* already on it */
    if (ap->secure && !ap->saved) show_password(ap->ssid);
    else begin_join(ap->ssid, "", ap->secure);
}

static void build_list(void)   /* lock held */
{
    lv_obj_clean(list);
    if (n_aps == 0) {
        lv_obj_t *l = app_label(list, &lv_font_montserrat_16, 0x9b9b9b, "No networks found");
        lv_obj_set_style_pad_all(l, 14, 0);
        return;
    }
    for (int i = 0; i < n_aps; i++) {
        lv_obj_t *row = lv_obj_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), 52);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x262626), LV_STATE_PRESSED);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
        lv_obj_add_event_cb(row, ap_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        bool here = !strcmp(aps[i].ssid, net_name());
        lv_obj_t *check = app_label(row, &lv_font_montserrat_16, BLUE, here ? LV_SYMBOL_OK : "");
        lv_obj_align(check, LV_ALIGN_LEFT_MID, 14, 0);
        lv_obj_t *name = app_label(row, &lv_font_montserrat_16, 0xffffff, aps[i].ssid);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_obj_set_width(name, 250);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 42, 0);
        lv_obj_t *meta = app_label(row, &lv_font_montserrat_16, 0x9b9b9b, "");
        lv_label_set_text_fmt(meta, "%s%s  %s", aps[i].saved ? "saved  " : "", aps[i].secure ? LV_SYMBOL_EYE_CLOSE : "",
                              bars(aps[i].rssi));
        lv_obj_align(meta, LV_ALIGN_RIGHT_MID, -14, 0);

        if (i < n_aps - 1) {                                       /* hairline separator */
            lv_obj_t *sep = lv_obj_create(row);
            lv_obj_remove_style_all(sep);
            lv_obj_set_size(sep, 374, 1);
            lv_obj_align(sep, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
            lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(sep, lv_color_hex(0x262626), 0);
        }
    }
}

/* ------------------------------------------------------------------ password page */

static void hide_password(void)
{
    lv_obj_add_flag(pw_page, LV_OBJ_FLAG_HIDDEN);
    lv_textarea_set_text(pw_ta, "");
}

static void show_password(const char *ssid)
{
    strlcpy(joining, ssid, sizeof(joining));
    lv_label_set_text_fmt(pw_title, "Password for \"%s\"", ssid);
    lv_label_set_text(pw_err, "");
    lv_textarea_set_text(pw_ta, "");
    lv_obj_remove_flag(pw_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(pw_page);
}

static void kb_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {                                 /* the keyboard's check key */
        const char *pw = lv_textarea_get_text(pw_ta);
        if (strlen(pw) < 8) {
            lv_label_set_text(pw_err, "Wi-Fi passwords are at least 8 characters");
            return;
        }
        char ssid[33];
        strlcpy(ssid, joining, sizeof(ssid));
        begin_join(ssid, pw, true);
        hide_password();
    } else if (code == LV_EVENT_CANCEL) {
        hide_password();
    }
}

static void pw_cancel(lv_event_t *e) { hide_password(); }

static void show_toggle(lv_event_t *e)
{
    bool hidden = lv_textarea_get_password_mode(pw_ta);
    lv_textarea_set_password_mode(pw_ta, !hidden);
    lv_label_set_text(lv_obj_get_child(lv_event_get_target(e), 0), hidden ? "Hide" : "Show");
}

static void password_init(void)
{
    pw_page = app_panel(panel);
    lv_obj_t *cancel = lv_button_create(pw_page);
    lv_obj_remove_style_all(cancel);
    lv_obj_set_size(cancel, 110, 44);
    lv_obj_set_pos(cancel, 22, 14);
    lv_obj_add_event_cb(cancel, pw_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_align(app_label(cancel, &lv_font_montserrat_16, BLUE, "Cancel"), LV_ALIGN_LEFT_MID, 8, 0);

    pw_title = app_label(pw_page, &lv_font_montserrat_16, 0xffffff, "");
    lv_label_set_long_mode(pw_title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(pw_title, 400);
    lv_obj_set_style_text_align(pw_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(pw_title, LV_ALIGN_TOP_MID, 0, 62);

    pw_ta = lv_textarea_create(pw_page);
    lv_textarea_set_one_line(pw_ta, true);
    lv_textarea_set_password_mode(pw_ta, true);
    lv_textarea_set_placeholder_text(pw_ta, "Password");
    lv_obj_set_size(pw_ta, 340, 48);
    lv_obj_align(pw_ta, LV_ALIGN_TOP_LEFT, 30, 92);
    lv_obj_set_style_text_font(pw_ta, &lv_font_montserrat_16, 0);
    lv_obj_set_style_bg_color(pw_ta, lv_color_hex(0x191919), 0);
    lv_obj_set_style_text_color(pw_ta, lv_color_white(), 0);
    lv_obj_set_style_border_color(pw_ta, lv_color_hex(0x262626), 0);
    lv_obj_set_style_radius(pw_ta, 12, 0);

    lv_obj_t *show = lv_button_create(pw_page);
    lv_obj_set_size(show, 72, 48);
    lv_obj_align(show, LV_ALIGN_TOP_RIGHT, -30, 92);
    lv_obj_set_style_bg_color(show, lv_color_hex(0x202020), 0);
    lv_obj_set_style_radius(show, 12, 0);
    lv_obj_set_style_shadow_width(show, 0, 0);
    lv_obj_add_event_cb(show, show_toggle, LV_EVENT_CLICKED, NULL);
    lv_obj_center(app_label(show, &lv_font_montserrat_16, 0xffffff, "Show"));

    pw_err = app_label(pw_page, &lv_font_montserrat_16, 0xff6961, "");
    lv_obj_align(pw_err, LV_ALIGN_TOP_MID, 0, 146);

    kb = lv_keyboard_create(pw_page);
    lv_obj_set_size(kb, IMG_W, 268);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(kb, pw_ta);
    lv_obj_set_style_text_font(kb, &lv_font_montserrat_16, 0);
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x191919), 0);
    lv_obj_set_style_border_width(kb, 0, 0);
    lv_obj_set_style_pad_all(kb, 4, 0);
    lv_obj_set_style_pad_gap(kb, 5, 0);
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x2a2a2a), LV_PART_ITEMS);
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x444444), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(kb, lv_color_white(), LV_PART_ITEMS);
    lv_obj_set_style_radius(kb, 7, LV_PART_ITEMS);
    lv_obj_set_style_border_width(kb, 0, LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(kb, 0, LV_PART_ITEMS);
    lv_obj_add_event_cb(kb, kb_event, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(kb, kb_event, LV_EVENT_CANCEL, NULL);
    lv_obj_add_flag(pw_page, LV_OBJ_FLAG_HIDDEN);
}

/* ------------------------------------------------------------------ Settings page */

static void back_clicked(lv_event_t *e) { app_go_home(); }
static void scan_clicked(lv_event_t *e) { start_scan(); }

static lv_obj_t *card(lv_obj_t *parent, int y, int h)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, 416, h);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(c, lv_color_hex(0x191919), 0);
    lv_obj_set_style_radius(c, 14, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

static void section(lv_obj_t *parent, int y, const char *text)
{
    lv_obj_set_pos(app_label(parent, &lv_font_montserrat_14, 0x9b9b9b, text), 46, y);
}

static void bri_changed(lv_event_t *e)
{
    int v = lv_slider_get_value(bri_slider);
    lv_label_set_text_fmt(bri_val, "%d%%", v);
    app_set_brightness(v);
}

static void sleep_refresh(void)
{
    for (int i = 0; i < APP_SLEEP_N; i++) {
        if (i == app_sleep_idx()) lv_obj_add_state(sleep_pill[i], LV_STATE_CHECKED);
        else lv_obj_remove_state(sleep_pill[i], LV_STATE_CHECKED);
    }
}

static void sleep_clicked(lv_event_t *e)
{
    app_set_sleep((int)(intptr_t)lv_event_get_user_data(e));
    sleep_refresh();
}

static void wifi_open(lv_event_t *e)
{
    hide_password();
    lv_obj_remove_flag(wifi_page, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(wifi_page);
    start_scan();
}

static void wifi_close(lv_event_t *e) { lv_obj_add_flag(wifi_page, LV_OBJ_FLAG_HIDDEN); }

static void display_init(void)
{
    section(panel, 64, "DISPLAY");
    lv_obj_t *c = card(panel, 86, 168);

    lv_obj_align(app_label(c, &lv_font_montserrat_16, 0xffffff, "Brightness"), LV_ALIGN_TOP_LEFT, 18, 16);
    bri_val = app_label(c, &lv_font_montserrat_16, 0x9b9b9b, "");
    lv_obj_align(bri_val, LV_ALIGN_TOP_RIGHT, -18, 16);
    bri_slider = lv_slider_create(c);
    lv_obj_set_size(bri_slider, 360, 8);
    lv_obj_align(bri_slider, LV_ALIGN_TOP_MID, 0, 54);
    lv_slider_set_range(bri_slider, 10, 100);
    lv_obj_set_style_bg_color(bri_slider, lv_color_hex(0x262626), 0);
    lv_obj_set_style_bg_color(bri_slider, lv_color_white(), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bri_slider, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_pad_all(bri_slider, 9, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(bri_slider, 8, LV_PART_KNOB);
    lv_obj_set_style_shadow_opa(bri_slider, LV_OPA_50, LV_PART_KNOB);
    lv_obj_set_ext_click_area(bri_slider, 18);
    lv_obj_add_event_cb(bri_slider, bri_changed, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *sep = lv_obj_create(c);
    lv_obj_remove_style_all(sep);
    lv_obj_set_size(sep, 398, 1);
    lv_obj_align(sep, LV_ALIGN_TOP_RIGHT, 0, 82);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(sep, lv_color_hex(0x262626), 0);

    lv_obj_align(app_label(c, &lv_font_montserrat_16, 0xffffff, "Auto-sleep"), LV_ALIGN_TOP_LEFT, 18, 98);
    lv_obj_t *seg = lv_obj_create(c);                              /* Off / 15s / 30s / 1m / 2m / 5m / 10m */
    lv_obj_remove_style_all(seg);
    lv_obj_set_size(seg, 380, 36);
    lv_obj_align(seg, LV_ALIGN_TOP_MID, 0, 124);
    lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(seg, lv_color_hex(0x202020), 0);
    lv_obj_set_style_radius(seg, 10, 0);
    lv_obj_set_style_pad_all(seg, 3, 0);
    lv_obj_set_flex_flow(seg, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(seg, LV_OBJ_FLAG_SCROLLABLE);
    static const char *names[APP_SLEEP_N] = {"Off", "15s", "30s", "1m", "2m", "5m", "10m"};
    for (int i = 0; i < APP_SLEEP_N; i++) {
        sleep_pill[i] = lv_button_create(seg);
        lv_obj_remove_style_all(sleep_pill[i]);
        lv_obj_set_size(sleep_pill[i], 53, 30);
        lv_obj_set_style_radius(sleep_pill[i], 8, 0);
        lv_obj_set_style_bg_opa(sleep_pill[i], LV_OPA_COVER, LV_STATE_CHECKED);
        lv_obj_set_style_bg_color(sleep_pill[i], lv_color_hex(0x333333), LV_STATE_CHECKED);
        lv_obj_set_style_text_color(sleep_pill[i], lv_color_hex(0x9b9b9b), 0);
        lv_obj_set_style_text_color(sleep_pill[i], lv_color_white(), LV_STATE_CHECKED);
        lv_obj_add_event_cb(sleep_pill[i], sleep_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *l = lv_label_create(sleep_pill[i]);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_label_set_text(l, names[i]);
        lv_obj_center(l);
    }

    section(panel, 272, "NETWORK");
    lv_obj_t *w = card(panel, 294, 56);
    lv_obj_add_flag(w, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(w, lv_color_hex(0x202020), LV_STATE_PRESSED);
    lv_obj_add_event_cb(w, wifi_open, LV_EVENT_CLICKED, NULL);
    lv_obj_align(app_label(w, &lv_font_montserrat_16, BLUE, LV_SYMBOL_WIFI), LV_ALIGN_LEFT_MID, 18, 0);
    lv_obj_align(app_label(w, &lv_font_montserrat_16, 0xffffff, "Wi-Fi"), LV_ALIGN_LEFT_MID, 52, 0);
    lv_obj_t *chev = app_label(w, &lv_font_montserrat_16, 0x333333, LV_SYMBOL_RIGHT);
    lv_obj_align(chev, LV_ALIGN_RIGHT_MID, -18, 0);
    wifi_value = app_label(w, &lv_font_montserrat_16, 0x9b9b9b, "");
    lv_label_set_long_mode(wifi_value, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(wifi_value, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_width(wifi_value, 220);
    lv_obj_align(wifi_value, LV_ALIGN_RIGHT_MID, -44, 0);
}

void settings_init(lv_obj_t *scr)
{
    panel = app_panel(scr);
    lv_obj_add_event_cb(app_header(panel, "Settings"), back_clicked, LV_EVENT_CLICKED, NULL);
    display_init();

    /* the Wi-Fi page, opened from the row above */
    wifi_page = app_panel(panel);
    lv_obj_t *back = lv_button_create(wifi_page);
    lv_obj_remove_style_all(back);
    lv_obj_set_size(back, 140, 44);
    lv_obj_set_pos(back, 22, 12);
    lv_obj_add_event_cb(back, wifi_close, LV_EVENT_CLICKED, NULL);
    lv_obj_align(app_label(back, &lv_font_montserrat_16, BLUE, LV_SYMBOL_LEFT " Settings"), LV_ALIGN_LEFT_MID, 8, 0);
    lv_obj_align(app_label(wifi_page, &lv_font_montserrat_16, 0xffffff, "Wi-Fi"), LV_ALIGN_TOP_MID, 0, 25);

    /* the current network, as a grouped card */
    lv_obj_t *cur = card(wifi_page, 66, 64);
    lv_obj_t *icon = app_label(cur, &lv_font_montserrat_24, BLUE, LV_SYMBOL_WIFI);
    lv_obj_align(icon, LV_ALIGN_LEFT_MID, 16, 0);
    status_lbl = app_label(cur, &lv_font_montserrat_16, 0xffffff, "");
    lv_label_set_long_mode(status_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(status_lbl, 330);
    lv_obj_align(status_lbl, LV_ALIGN_TOP_LEFT, 60, 12);
    status_sub = app_label(cur, &lv_font_montserrat_14, 0x9b9b9b, "");
    lv_obj_align(status_sub, LV_ALIGN_BOTTOM_LEFT, 60, -11);

    /* "NETWORKS" header with a Scan button */
    section(wifi_page, 150, "NETWORKS");
    spinner = lv_spinner_create(wifi_page);
    lv_obj_set_size(spinner, 18, 18);
    lv_obj_set_pos(spinner, 140, 148);
    lv_obj_set_style_arc_width(spinner, 3, 0);
    lv_obj_set_style_arc_width(spinner, 3, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(spinner, lv_color_hex(0x262626), 0);
    lv_obj_set_style_arc_color(spinner, lv_color_hex(0x9b9b9b), LV_PART_INDICATOR);
    lv_obj_add_flag(spinner, LV_OBJ_FLAG_HIDDEN);
    scan_btn = lv_button_create(wifi_page);
    lv_obj_remove_style_all(scan_btn);
    lv_obj_set_size(scan_btn, 130, 36);
    lv_obj_align(scan_btn, LV_ALIGN_TOP_RIGHT, -32, 140);
    lv_obj_add_event_cb(scan_btn, scan_clicked, LV_EVENT_CLICKED, NULL);
    scan_lbl = app_label(scan_btn, &lv_font_montserrat_16, BLUE, "Scan");
    lv_obj_align(scan_lbl, LV_ALIGN_RIGHT_MID, -8, 0);

    list = lv_obj_create(wifi_page);
    lv_obj_remove_style_all(list);
    lv_obj_set_size(list, 416, 290);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 178);
    lv_obj_set_style_bg_opa(list, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(list, lv_color_hex(0x191919), 0);
    lv_obj_set_style_radius(list, 14, 0);
    lv_obj_set_style_clip_corner(list, true, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_add_flag(wifi_page, LV_OBJ_FLAG_HIDDEN);

    password_init();
    lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);
    settings_tick();
}

void settings_show(bool on)
{
    if (on) {
        hide_password();
        lv_obj_add_flag(wifi_page, LV_OBJ_FLAG_HIDDEN);
        lv_slider_set_value(bri_slider, app_brightness(), LV_ANIM_OFF);
        lv_label_set_text_fmt(bri_val, "%d%%", app_brightness());
        sleep_refresh();
        settings_tick();
        lv_obj_remove_flag(panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(panel);
    } else {
        lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);
    }
}

void settings_tick(void)   /* lock held; called every second, and right after a join starts */
{
    lv_label_set_text(wifi_value, net_online() ? net_name() : "Not connected");
    if (scan_ready) {
        scan_ready = false;
        lv_label_set_text(scan_lbl, "Scan");
        lv_obj_add_flag(spinner, LV_OBJ_FLAG_HIDDEN);
        build_list();
    }

    if (join_watch) {
        join_state_t js = net_join_state();
        if (js == JOIN_TRYING) {
            lv_label_set_text_fmt(status_lbl, "Joining \"%s\"...", joining);
            lv_label_set_text(status_sub, "this takes a few seconds");
            return;
        }
        join_watch = false;
        if (js == JOIN_FAILED) {
            lv_label_set_text_fmt(status_lbl, "Couldn't join \"%s\"", joining);
            lv_label_set_text(status_sub, "check the password and try again");
            if (current_app == APP_SETTINGS && joining_secure) {
                show_password(joining);
                lv_label_set_text(pw_err, "Couldn't join. Check the password.");
            }
            return;
        }
        if (current_app == APP_SETTINGS && !lv_obj_has_flag(wifi_page, LV_OBJ_FLAG_HIDDEN))
            start_scan();                                           /* refresh the check marks */
    }
    if (net_online()) {
        lv_label_set_text(status_lbl, net_name());
        lv_label_set_text(status_sub, "Connected");
    } else if (xTaskGetTickCount() - join_started > pdMS_TO_TICKS(5000)) {   /* keep a failure up a moment */
        lv_label_set_text(status_lbl, "Not connected");
        lv_label_set_text(status_sub, "pick a network below");
    }
}
