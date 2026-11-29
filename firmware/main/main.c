/*
 * Waveshare ESP32-S3-Touch-AMOLED-2.16: boot, buttons, volume, switching between apps, and the
 * Feynman tutor's UI. The device starts on the home screen (launcher.c); the tutor is one app.
 *
 * The three keys on the side (which physical key is which: see KEY_LEFT / KEY_MIDDLE / KEY_RIGHT):
 *   left                   volume down (Focus: cycle 25/5/10 min, or reset once started)   hold 1.5 s: home
 *   middle                 Feynman: ask (stops when you pause; press again to finish early).
 *                          Focus: start / pause / resume
 *   right                  volume up (Focus: today's session log)   hold 1.5 s: home
 *
 * In the tutor:
 *   tap the screen         pause / play
 *   drag left / right      rewind / fast-forward, with a timeline and chapter preview
 *   two swipes up          home (pauses; the tutor resumes where you were)
 *
 * See app.h for how the pieces fit together.
 */
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "bsp/esp-bsp.h"
#include "app.h"

static const char *TAG = "feynman";

/* The physical keys. GPIO18 and BOOT are plain inputs; PWR goes to the AXP2101 power chip, which
 * reports presses over I2C (it still turns the board on, and off with a 6 s hold). */
typedef enum { KEY_GPIO18, KEY_BOOT, KEY_PWR, N_KEYS } keyid_t;
static const char *key_names[] = {"GPIO18", "BOOT", "PWR"};
#define KEY_LEFT   KEY_BOOT      /* checked on the board: BOOT, PWR, GPIO18 from left to right */
#define KEY_MIDDLE KEY_PWR
#define KEY_RIGHT  KEY_GPIO18

#define USER_GPIO GPIO_NUM_18
#define BOOT_GPIO GPIO_NUM_0      /* only read after boot */
#define AXP_ADDR  0x34
#define HOLD_MS   1500

volatile app_mode_t mode = MODE_IDLE;
volatile app_id_t current_app = APP_LAUNCHER;
esp_codec_dev_handle_t spk, mic;

static TaskHandle_t button_task_handle;
static void timeline_hide(void);
static void shield_init(void);
static void scrub_init(lv_obj_t *scr);
static uint16_t *fb;
static lv_image_dsc_t fb_dsc;
static lv_obj_t *img, *sub_label, *mode_label, *note_label, *vol_label, *vol_icon, *vol_bar;
static lv_obj_t *home_panel, *home_resume, *home_net;
static lv_timer_t *note_timer, *vol_timer;
static uint32_t saved_pos;
static bool have_lecture;

/* ------------------------------------------------------------------ UI helpers */

void ui_lock(void) { bsp_display_lock(UINT32_MAX); }
void ui_unlock(void) { bsp_display_unlock(); }
uint16_t *ui_framebuffer(void) { return fb; }
lv_obj_t *ui_image(void) { return img; }

void ui_set_sub(const char *text) { lv_label_set_text(sub_label, text); }

void ui_set_mode(app_mode_t m)
{
    static const char *names[] = {"", "", "LISTENING", "THINKING", "ANSWERING", "THE END", "", "PAUSED"};
    static const uint32_t colors[] = {0, 0, 0xff8a8a, 0xb993ff, 0x7be38f, 0x8a8983, 0, 0xe8e6e1};
    if (mode == MODE_HOME && m != MODE_HOME) return;     /* paused: stale queue items can't take over */
    mode = m;
    if (names[m][0]) {
        lv_label_set_text(mode_label, names[m]);
        lv_obj_set_style_text_color(mode_label, lv_color_hex(colors[m]), 0);
        lv_obj_remove_flag(mode_label, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(mode_label, LV_OBJ_FLAG_HIDDEN);
    }
}

lv_obj_t *app_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, text);
    return l;
}
#define text_label app_label

lv_obj_t *app_panel(lv_obj_t *parent)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_remove_style_all(p);
    lv_obj_set_size(p, IMG_W, IMG_W);
    lv_obj_set_pos(p, 0, 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(p, lv_color_black(), 0);
    lv_obj_add_flag(p, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    return p;
}

lv_obj_t *app_header(lv_obj_t *panel, const char *title)
{
    lv_obj_t *back = lv_button_create(panel);
    lv_obj_remove_style_all(back);
    lv_obj_set_size(back, 120, 44);
    lv_obj_set_pos(back, 22, 12);
    lv_obj_set_style_text_color(back, lv_color_hex(0x9b9b9b), 0);
    lv_obj_set_style_text_color(back, lv_color_hex(0x5a5a5a), LV_STATE_PRESSED);
    lv_obj_t *l = lv_label_create(back);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
    lv_label_set_text(l, LV_SYMBOL_LEFT " Home");
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 8, 0);
    lv_obj_t *t = app_label(panel, &lv_font_montserrat_16, 0xffffff, title);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 25);
    return back;
}

static void hide_cb(lv_timer_t *t) { lv_obj_add_flag((lv_obj_t *)lv_timer_get_user_data(t), LV_OBJ_FLAG_HIDDEN); }

/* Show a label for a moment (lock held). */
static void flash_label(lv_obj_t *label, lv_timer_t **timer, int ms)
{
    lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(label);
    if (!*timer) {
        *timer = lv_timer_create(hide_cb, ms, label);
        lv_timer_set_auto_delete(*timer, false);
    }
    lv_timer_set_period(*timer, ms);
    lv_timer_set_repeat_count(*timer, 1);
    lv_timer_reset(*timer);
    lv_timer_resume(*timer);
}

void ui_note_locked(const char *text)
{
    lv_label_set_text(note_label, text);
    flash_label(note_label, &note_timer, 2200);
}

void ui_note(const char *text)
{
    ui_lock();
    ui_note_locked(text);
    ui_unlock();
}

/* ------------------------------------------------------------------ position memory */

static void save_pos(uint32_t pos)
{
    nvs_handle_t h;
    if (nvs_open("feynman", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u32(h, "pos", pos);
        nvs_commit(h);
        nvs_close(h);
    }
    saved_pos = pos;
}

/* ------------------------------------------------------------------ the tutor's start card */

static void refresh_home(void)   /* lock held */
{
    unsigned at = saved_pos / RATE, total = lecture_total() / RATE;
    if (!have_lecture)
        lv_label_set_text(home_resume, "lecture data missing - flash lecture.fqv");
    else if (saved_pos > RATE * 2)
        lv_label_set_text_fmt(home_resume, "resume  %u:%02u / %u:%02u", at / 60, at % 60, total / 60, total % 60);
    else
        lv_label_set_text_fmt(home_resume, "tap to start  -  %u:%02u", total / 60, total % 60);
    if (net_online())
        lv_label_set_text_fmt(home_net, "Wi-Fi: %s  -  questions on", net_name());
    else
        lv_label_set_text(home_net, "offline  -  lecture only");
}

void feynman_leave(void)       /* lock held: stop everything, remember where we were */
{
    if (mode == MODE_HOME) return;
    lecture_stop();
    ask_cancel();
    play_flush();
    if (played_pos) save_pos(played_pos);
    ui_set_mode(MODE_HOME);
    ui_set_sub("");
    timeline_hide();
    ESP_LOGI(TAG, "tutor stopped at %.1fs", saved_pos / (float)RATE);
}

void feynman_show(void)        /* lock held: the start card (resume / start over) */
{
    feynman_leave();
    refresh_home();
    lv_obj_remove_flag(home_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(home_panel);
}

static void go_home(void) { app_go_home(); }

/* ------------------------------------------------------------------ app switching */

void app_go_home(void)   /* lock held */
{
    app_open(APP_LAUNCHER);
}

void app_open(app_id_t a)   /* lock held */
{
    if (current_app == APP_FEYNMAN && a != APP_FEYNMAN) feynman_leave();
    lv_obj_add_flag(home_panel, LV_OBJ_FLAG_HIDDEN);
    launcher_show(false);
    pomodoro_show(false);
    settings_show(false);
    current_app = a;
    switch (a) {
    case APP_LAUNCHER: launcher_show(true); break;
    case APP_FEYNMAN: feynman_show(); break;
    case APP_POMODORO: pomodoro_show(true); break;
    case APP_SETTINGS: settings_show(true); break;
    }
    ESP_LOGI(TAG, "app %d", a);
}

static void leave_home(uint32_t from)
{
    if (!have_lecture) return;
    lv_obj_add_flag(home_panel, LV_OBJ_FLAG_HIDDEN);
    ui_set_sub("");
    mode = MODE_IDLE;
    lecture_play(from);
}

static void resume_clicked(lv_event_t *e) { leave_home(saved_pos); }
static void restart_clicked(lv_event_t *e) { save_pos(0); leave_home(0); }

static void home_timer_cb(lv_timer_t *t)
{
    if (current_app == APP_FEYNMAN && mode == MODE_DONE) feynman_show();
}

void app_lecture_done(void)
{
    save_pos(0);
    ui_lock();
    lv_timer_t *t = lv_timer_create(home_timer_cb, 4000, NULL);
    lv_timer_set_repeat_count(t, 1);
    ui_unlock();
}

static lv_obj_t *home_button(lv_obj_t *parent, int w, int h, uint32_t border)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x121216), 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x24203a), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(b, lv_color_hex(border), 0);
    lv_obj_set_style_border_width(b, 2, 0);
    lv_obj_set_style_radius(b, 22, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    return b;
}

static void home_back_clicked(lv_event_t *e) { app_go_home(); }

static void home_init(lv_obj_t *scr)
{
    home_panel = lv_obj_create(scr);
    lv_obj_set_size(home_panel, IMG_W, IMG_W);
    lv_obj_set_pos(home_panel, 0, 0);
    lv_obj_set_style_bg_color(home_panel, lv_color_black(), 0);
    lv_obj_set_style_border_width(home_panel, 0, 0);
    lv_obj_set_style_radius(home_panel, 0, 0);
    lv_obj_remove_flag(home_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(app_header(home_panel, ""), home_back_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_align(text_label(home_panel, &lv_font_montserrat_28, 0xb993ff, "Feynman Tutor"), LV_ALIGN_TOP_MID, 0, 64);

    lv_obj_t *card = home_button(home_panel, 392, 132, 0xb993ff);
    lv_obj_align(card, LV_ALIGN_CENTER, 0, -30);
    lv_obj_add_event_cb(card, resume_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_align(text_label(card, &lv_font_montserrat_28, 0xe8e6e1, "Quantum Behavior"), LV_ALIGN_TOP_LEFT, 6, 12);
    home_resume = text_label(card, &lv_font_montserrat_16, 0x8a8983, "");
    lv_obj_align(home_resume, LV_ALIGN_BOTTOM_LEFT, 6, -14);

    lv_obj_t *again = home_button(home_panel, 200, 52, 0x55545a);
    lv_obj_align(again, LV_ALIGN_CENTER, 0, 86);
    lv_obj_add_event_cb(again, restart_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_center(text_label(again, &lv_font_montserrat_16, 0xe8e6e1, "Start over"));

    home_net = text_label(home_panel, &lv_font_montserrat_16, 0x7be38f, "");
    lv_obj_align(home_net, LV_ALIGN_BOTTOM_MID, 0, -78);
    lv_obj_align(text_label(home_panel, &lv_font_montserrat_16, 0x55545a, "ask: middle key  -  volume: side keys  -  pause: tap"),
                 LV_ALIGN_BOTTOM_MID, 0, -46);
}

/* ------------------------------------------------------------------ pause, scrub, timeline
 * Tap: pause / play. Drag sideways: scrub (1 px = 0.5 s) with a timeline, a big "-0:15" cue and the
 * chapter name; crossing into another chapter previews its diagram. Let go to jump there.
 * Swipe up twice: home. Touches are logged to check the panel orientation. */

#define SCRUB_SAMPLES_PER_PX (RATE / 2)
#define BAR_X  20
#define BAR_W  400

static lv_obj_t *scrub_panel, *bar_fill, *knob, *time_label, *chap_label, *cue_label, *play_icon;
static lv_point_t press_pt;
static bool swiped, scrubbing, scrub_was_playing;
static uint32_t scrub_from, scrub_to;
static int scrub_scene;
static TickType_t last_swipe_up;

static void mmss(char *out, size_t n, uint32_t samples)
{
    unsigned s = samples / RATE;
    snprintf(out, n, "%u:%02u", s / 60, s % 60);
}

static void timeline_show(uint32_t pos)   /* lock held */
{
    uint32_t total = lecture_total() ? lecture_total() : 1;
    int x = (int)((uint64_t)pos * BAR_W / total);
    lv_obj_set_width(bar_fill, x > 0 ? x : 1);
    lv_obj_set_x(knob, BAR_X + x - 10);
    char a[16], b[16];
    mmss(a, sizeof(a), pos);
    mmss(b, sizeof(b), total);
    lv_label_set_text_fmt(time_label, "%s / %s", a, b);
    lv_label_set_text(chap_label, lecture_scene_name(lecture_scene_at(pos)));
    int cx = BAR_X + x - lv_obj_get_width(chap_label) / 2;
    lv_obj_set_x(chap_label, cx < 8 ? 8 : cx > 440 - lv_obj_get_width(chap_label) ? 440 - lv_obj_get_width(chap_label) : cx);
    lv_obj_add_flag(sub_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(scrub_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(scrub_panel);
}

static void timeline_hide(void)   /* lock held */
{
    lv_obj_add_flag(scrub_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(cue_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(play_icon, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(sub_label, LV_OBJ_FLAG_HIDDEN);
}

static void pause_now(void)   /* lock held */
{
    lecture_stop();
    play_flush();
    ui_set_mode(MODE_PAUSED);
    lv_obj_remove_flag(play_icon, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(play_icon);
    timeline_show(played_pos);
    save_pos(played_pos);
}

static void play_now(uint32_t from)   /* lock held */
{
    timeline_hide();
    mode = MODE_IDLE;
    lecture_play(from);
}

static void scrub_begin(void)   /* lock held */
{
    scrub_was_playing = mode == MODE_LECTURE;
    scrub_from = scrub_to = played_pos;
    scrub_scene = lecture_scene_at(played_pos);
    if (scrub_was_playing) {
        lecture_stop();
        play_flush();
        ui_set_mode(MODE_PAUSED);
    }
    lv_obj_add_flag(play_icon, LV_OBJ_FLAG_HIDDEN);
    scrubbing = swiped = true;
}

static void scrub_move(int dx)   /* lock held */
{
    int64_t to = (int64_t)scrub_from + (int64_t)dx * SCRUB_SAMPLES_PER_PX;
    int64_t total = lecture_total();
    scrub_to = to < 0 ? 0 : to > total - RATE ? total - RATE : to;
    timeline_show(scrub_to);
    char t[16];
    int32_t delta = (int32_t)scrub_to - (int32_t)scrub_from;
    mmss(t, sizeof(t), delta < 0 ? -delta : delta);
    if (delta < 0) lv_label_set_text_fmt(cue_label, LV_SYMBOL_PREV " %s", t);
    else lv_label_set_text_fmt(cue_label, "%s " LV_SYMBOL_NEXT, t);
    lv_obj_remove_flag(cue_label, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(cue_label);
    int sc = lecture_scene_at(scrub_to);
    if (sc != scrub_scene) {                          /* show where you're landing */
        scrub_scene = sc;
        play_final(sc);
    }
}

static void scrub_end(void)   /* lock held */
{
    scrubbing = false;
    lv_obj_add_flag(cue_label, LV_OBJ_FLAG_HIDDEN);
    played_pos = lecture_line_start(scrub_to);
    ESP_LOGI(TAG, "scrub %.1fs -> %.1fs", scrub_from / (float)RATE, played_pos / (float)RATE);
    if (scrub_was_playing) {
        play_now(played_pos);
    } else {
        lecture_preview(played_pos);
        lv_obj_remove_flag(play_icon, LV_OBJ_FLAG_HIDDEN);
        timeline_show(played_pos);
        save_pos(played_pos);
    }
}

static void on_swipe_up(void)   /* lock held */
{
    TickType_t now = xTaskGetTickCount();
    if (last_swipe_up && now - last_swipe_up < pdMS_TO_TICKS(1500)) {
        last_swipe_up = 0;
        go_home();
    } else {
        last_swipe_up = now;
        lv_label_set_text(note_label, "swipe up again for home");
        flash_label(note_label, &note_timer, 1500);
    }
}

static void screen_event(lv_event_t *e)
{
    if (current_app != APP_FEYNMAN) return;
    lv_event_code_t code = lv_event_get_code(e);
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    int dx = p.x - press_pt.x, dy = p.y - press_pt.y;
    if (code == LV_EVENT_PRESSED) {
        press_pt = p;
        swiped = scrubbing = false;
    } else if (code == LV_EVENT_PRESSING) {
        if (!scrubbing && (mode == MODE_LECTURE || mode == MODE_PAUSED) && abs(dx) > 24 && abs(dx) > 2 * abs(dy))
            scrub_begin();
        if (scrubbing) scrub_move(dx);
    } else if (code == LV_EVENT_RELEASED) {
        ESP_LOGI(TAG, "touch %d,%d -> %d,%d (dx %d, dy %d)", press_pt.x, press_pt.y, p.x, p.y, dx, dy);
        if (scrubbing) {
            scrub_end();
            return;
        }
        if (abs(dx) > 50 || abs(dy) > 50) swiped = true;
        if (mode != MODE_HOME && dy < -60 && abs(dy) > abs(dx)) on_swipe_up();
    } else if (code == LV_EVENT_CLICKED) {
        if (swiped) return;
        if (mode == MODE_LECTURE) pause_now();
        else if (mode == MODE_PAUSED) play_now(played_pos);
        else if (mode == MODE_LISTENING) ask_done_talking();
    }
}

static void scrub_init(lv_obj_t *scr)
{
    scrub_panel = lv_obj_create(scr);
    lv_obj_set_size(scrub_panel, 440, 86);
    lv_obj_align(scrub_panel, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_obj_set_style_bg_color(scrub_panel, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scrub_panel, LV_OPA_80, 0);
    lv_obj_set_style_border_width(scrub_panel, 0, 0);
    lv_obj_set_style_radius(scrub_panel, 18, 0);
    lv_obj_set_style_pad_all(scrub_panel, 0, 0);
    lv_obj_remove_flag(scrub_panel, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *bar = lv_obj_create(scrub_panel);                   /* track */
    lv_obj_set_size(bar, BAR_W, 6);
    lv_obj_set_pos(bar, BAR_X, 56);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x3a3940), 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 3, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    bar_fill = lv_obj_create(scrub_panel);                        /* played part */
    lv_obj_set_size(bar_fill, 1, 6);
    lv_obj_set_pos(bar_fill, BAR_X, 56);
    lv_obj_set_style_bg_color(bar_fill, lv_color_hex(0xb993ff), 0);
    lv_obj_set_style_border_width(bar_fill, 0, 0);
    lv_obj_set_style_radius(bar_fill, 3, 0);
    lv_obj_remove_flag(bar_fill, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    for (int i = 1; i < lecture_scene_count(); i++) {             /* chapter ticks */
        lv_obj_t *tick = lv_obj_create(scrub_panel);
        lv_obj_set_size(tick, 2, 14);
        lv_obj_set_pos(tick, BAR_X + (int)((uint64_t)lecture_scene_start(i) * BAR_W / lecture_total()), 52);
        lv_obj_set_style_bg_color(tick, lv_color_hex(0x8a8983), 0);
        lv_obj_set_style_border_width(tick, 0, 0);
        lv_obj_set_style_radius(tick, 1, 0);
        lv_obj_remove_flag(tick, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }
    knob = lv_obj_create(scrub_panel);
    lv_obj_set_size(knob, 20, 20);
    lv_obj_set_pos(knob, BAR_X - 10, 49);
    lv_obj_set_style_bg_color(knob, lv_color_white(), 0);
    lv_obj_set_style_border_width(knob, 0, 0);
    lv_obj_set_style_radius(knob, LV_RADIUS_CIRCLE, 0);
    lv_obj_remove_flag(knob, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    chap_label = text_label(scrub_panel, &lv_font_montserrat_16, 0xe8e6e1, "");
    lv_obj_set_pos(chap_label, BAR_X, 14);
    time_label = text_label(scrub_panel, &lv_font_montserrat_16, 0x8a8983, "");
    lv_obj_align(time_label, LV_ALIGN_TOP_RIGHT, -BAR_X, 14);
    lv_obj_add_flag(scrub_panel, LV_OBJ_FLAG_HIDDEN);

    cue_label = text_label(scr, &lv_font_montserrat_28, 0xffffff, "");
    lv_obj_set_style_bg_color(cue_label, lv_color_hex(0x111111), 0);
    lv_obj_set_style_bg_opa(cue_label, LV_OPA_80, 0);
    lv_obj_set_style_pad_hor(cue_label, 22, 0);
    lv_obj_set_style_pad_ver(cue_label, 12, 0);
    lv_obj_set_style_radius(cue_label, 24, 0);
    lv_obj_align(cue_label, LV_ALIGN_CENTER, 0, -30);
    lv_obj_add_flag(cue_label, LV_OBJ_FLAG_HIDDEN);

    play_icon = lv_obj_create(scr);
    lv_obj_set_size(play_icon, 96, 96);
    lv_obj_align(play_icon, LV_ALIGN_CENTER, 0, -30);
    lv_obj_set_style_bg_color(play_icon, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(play_icon, LV_OPA_70, 0);
    lv_obj_set_style_border_color(play_icon, lv_color_white(), 0);
    lv_obj_set_style_border_width(play_icon, 3, 0);
    lv_obj_set_style_radius(play_icon, LV_RADIUS_CIRCLE, 0);
    lv_obj_remove_flag(play_icon, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *sym = text_label(play_icon, &lv_font_montserrat_28, 0xffffff, LV_SYMBOL_PLAY);
    lv_obj_align(sym, LV_ALIGN_CENTER, 4, 0);
    lv_obj_add_flag(play_icon, LV_OBJ_FLAG_HIDDEN);
}

static void ui_init(void)
{
    fb = heap_caps_calloc(IMG_W * IMG_W, 2, MALLOC_CAP_SPIRAM);
    fb_dsc = (lv_image_dsc_t){
        .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565, .w = IMG_W, .h = IMG_W, .stride = IMG_W * 2},
        .data_size = IMG_W * IMG_W * 2,
        .data = (const uint8_t *)fb,
    };
    ui_lock();
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);

    img = lv_image_create(scr);
    lv_obj_set_pos(img, 0, 0);
    lv_image_set_src(img, &fb_dsc);

    mode_label = text_label(scr, &lv_font_montserrat_16, 0x8a8983, "");
    lv_obj_set_style_text_letter_space(mode_label, 2, 0);
    lv_obj_align(mode_label, LV_ALIGN_TOP_RIGHT, -34, 30);
    lv_obj_add_flag(mode_label, LV_OBJ_FLAG_HIDDEN);

    sub_label = text_label(scr, &lv_font_montserrat_24, 0xe8e6e1, "");
    lv_obj_set_width(sub_label, 420);
    lv_label_set_long_mode(sub_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(sub_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(sub_label, LV_ALIGN_BOTTOM_MID, 0, -22);

    note_label = text_label(lv_layer_top(), &lv_font_montserrat_16, 0xe8e6e1, "");
    lv_obj_set_style_bg_color(note_label, lv_color_hex(0x222222), 0);
    lv_obj_set_style_bg_opa(note_label, LV_OPA_90, 0);
    lv_obj_set_style_pad_all(note_label, 10, 0);
    lv_obj_set_style_radius(note_label, 12, 0);
    lv_obj_align(note_label, LV_ALIGN_TOP_MID, 0, 70);
    lv_obj_add_flag(note_label, LV_OBJ_FLAG_HIDDEN);

    vol_label = lv_obj_create(lv_layer_top());               /* volume HUD: speaker + level bar */
    lv_obj_remove_style_all(vol_label);
    lv_obj_set_size(vol_label, 260, 52);
    lv_obj_align(vol_label, LV_ALIGN_TOP_MID, 0, 30);
    lv_obj_set_style_bg_opa(vol_label, LV_OPA_90, 0);
    lv_obj_set_style_bg_color(vol_label, lv_color_hex(0x2c2c2e), 0);
    lv_obj_set_style_radius(vol_label, 26, 0);
    lv_obj_remove_flag(vol_label, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    vol_icon = text_label(vol_label, &lv_font_montserrat_16, 0xffffff, LV_SYMBOL_VOLUME_MAX);
    lv_obj_align(vol_icon, LV_ALIGN_LEFT_MID, 20, 0);
    vol_bar = lv_bar_create(vol_label);
    lv_obj_set_size(vol_bar, 180, 8);
    lv_obj_align(vol_bar, LV_ALIGN_LEFT_MID, 58, 0);
    lv_bar_set_range(vol_bar, 0, 100);
    lv_obj_set_style_bg_color(vol_bar, lv_color_hex(0x55545a), 0);
    lv_obj_set_style_bg_color(vol_bar, lv_color_white(), LV_PART_INDICATOR);
    lv_obj_add_flag(vol_label, LV_OBJ_FLAG_HIDDEN);

    lv_obj_add_event_cb(scr, screen_event, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(scr, screen_event, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(scr, screen_event, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(scr, screen_event, LV_EVENT_CLICKED, NULL);
    home_init(scr);
    lv_obj_add_flag(home_panel, LV_OBJ_FLAG_HIDDEN);
    pomodoro_init(scr);
    settings_init(scr);
    launcher_init(scr);
    shield_init();
    ui_unlock();
}

/* ------------------------------------------------------------------ buttons */

static void ask_pressed(void)
{
    if (current_app != APP_FEYNMAN || mode == MODE_HOME || mode == MODE_THINKING || !have_lecture) return;
    if (mode == MODE_LISTENING) {
        ask_done_talking();
        return;
    }
    lecture_stop();
    ask_cancel();
    play_flush();
    ui_lock();
    timeline_hide();
    ui_set_sub("");
    ui_set_mode(MODE_LISTENING);
    ui_unlock();
    ESP_LOGI(TAG, "question at %.1fs", played_pos / (float)RATE);
    ask_begin(played_pos);
}

static int volume = 70;   /* percent, steps of 10 */

void app_volume_show(void)   /* lock held */
{
    lv_label_set_text(vol_icon, volume == 0 ? LV_SYMBOL_MUTE : volume < 50 ? LV_SYMBOL_VOLUME_MID : LV_SYMBOL_VOLUME_MAX);
    lv_bar_set_value(vol_bar, volume, LV_ANIM_OFF);
    flash_label(vol_label, &vol_timer, 1500);
}

static void volume_change(int delta)
{
    volume += delta;
    volume = volume < 0 ? 0 : volume > 100 ? 100 : volume;
    esp_codec_dev_set_out_vol(spk, volume);
    nvs_handle_t h;
    if (nvs_open("feynman", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "volp", volume);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "volume %d%%", volume);
    ui_lock();
    app_volume_show();
    ui_unlock();
}

/* ------------------------------------------------------------------ display: brightness, auto-sleep
 * Shortly before the chosen idle time the screen dims, then turns off. A touch or key wakes it,
 * and that touch or press is swallowed, so waking never presses anything. While the tutor is
 * playing, listening or answering, the screen stays on. */

const int app_sleep_s[APP_SLEEP_N] = {0, 15, 30, 60, 120, 300, 600};   /* never, 15 s ... 10 min */
static int brightness = 85, sleep_idx = 4;                                 /* 2 min */
static enum { SCREEN_ON, SCREEN_DIM, SCREEN_OFF } screen = SCREEN_ON;
static lv_obj_t *wake_shield;
static bool swallow[N_KEYS];

static void display_save(void)
{
    nvs_handle_t h;
    if (nvs_open("disp", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "bri", brightness);
        nvs_set_i32(h, "sleep_s", app_sleep_s[sleep_idx]);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void display_load(void)
{
    nvs_handle_t h;
    int32_t v;
    if (nvs_open("disp", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_i32(h, "bri", &v) == ESP_OK && v >= 10 && v <= 100) brightness = v;
        if (nvs_get_i32(h, "sleep_s", &v) == ESP_OK)
            for (int i = 0; i < APP_SLEEP_N; i++)
                if (app_sleep_s[i] == v) sleep_idx = i;
        nvs_close(h);
    }
}

int app_brightness(void) { return brightness; }
int app_sleep_idx(void) { return sleep_idx; }

void app_set_brightness(int pct)
{
    brightness = pct < 10 ? 10 : pct > 100 ? 100 : pct;
    bsp_display_brightness_set(brightness);
    display_save();
}

void app_set_sleep(int idx)
{
    sleep_idx = idx;
    display_save();
}

void app_wake(void)   /* lock held */
{
    lv_display_trigger_activity(NULL);
    if (screen == SCREEN_ON) return;
    screen = SCREEN_ON;
    bsp_display_brightness_set(brightness);
    ESP_LOGI(TAG, "screen on");
}

static void shield_event(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) app_wake();
    else lv_obj_add_flag(wake_shield, LV_OBJ_FLAG_HIDDEN);       /* released: the touch is used up */
}

static void sleep_check(void)   /* lock held; every 200 ms */
{
    /* the tutor never sleeps mid-lecture: anything but its start card or a pause keeps the screen on */
    bool tutor_busy = current_app == APP_FEYNMAN && mode != MODE_HOME && mode != MODE_PAUSED;
    if (tutor_busy) {
        app_wake();
        return;
    }
    int limit = app_sleep_s[sleep_idx] * 1000;
    if (!limit) return;
    int lead = limit / 3 < 10000 ? limit / 3 : 10000;             /* dim for the last third, at most 10 s */
    uint32_t idle = lv_display_get_inactive_time(NULL);
    if (screen == SCREEN_ON && idle > (uint32_t)(limit - lead)) {
        screen = SCREEN_DIM;
        bsp_display_brightness_set(brightness > 15 ? 15 : brightness / 2);
        lv_obj_remove_flag(wake_shield, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(wake_shield);
    } else if (screen == SCREEN_DIM && idle > (uint32_t)limit) {
        screen = SCREEN_OFF;
        bsp_display_brightness_set(0);
        ESP_LOGI(TAG, "screen off");
    }
}

static void shield_init(void)
{
    wake_shield = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(wake_shield);
    lv_obj_set_size(wake_shield, IMG_W, IMG_W);
    lv_obj_add_flag(wake_shield, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(wake_shield, shield_event, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(wake_shield, shield_event, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(wake_shield, shield_event, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_flag(wake_shield, LV_OBJ_FLAG_HIDDEN);
}

/* A key press while the screen is dim or off only wakes it. True if this press is used up. */
static bool key_wakes(keyid_t k)
{
    ui_lock();
    bool asleep = screen != SCREEN_ON;
    app_wake();
    if (asleep) lv_obj_add_flag(wake_shield, LV_OBJ_FLAG_HIDDEN);
    ui_unlock();
    swallow[k] = asleep;
    return asleep;
}

/* What each key does. Presses come from button_task. */
static void key_down(keyid_t k)
{
    ESP_LOGI(TAG, "key %s down", key_names[k]);
    if (key_wakes(k)) return;
    if (k != KEY_MIDDLE) return;
    if (current_app == APP_FEYNMAN) {
        ask_pressed();
    } else if (current_app == APP_POMODORO) {
        ui_lock();
        pomodoro_toggle();
        ui_unlock();
    }
}

static void key_up(keyid_t k, uint32_t held_ms)
{
    if (swallow[k]) {
        swallow[k] = false;
        return;
    }
    if (k == KEY_MIDDLE) {
        if (current_app == APP_FEYNMAN && held_ms > 700 && mode == MODE_LISTENING) ask_done_talking();
    } else if (held_ms < HOLD_MS) {
        if (current_app == APP_POMODORO) {             /* Focus: left resets, right shows today's log */
            ui_lock();
            if (k == KEY_LEFT) pomodoro_reset();
            else pomodoro_log_toggle();
            ui_unlock();
        } else {
            volume_change(k == KEY_LEFT ? -10 : 10);
        }
    }
}

static void key_hold(keyid_t k)
{
    if (swallow[k]) return;
    if (k == KEY_PWR && key_wakes(k)) {                /* PWR's hold arrives without a press first */
        swallow[k] = false;
        return;
    }
    if (k == KEY_MIDDLE) return;                       /* the middle key has no hold action */
    ESP_LOGI(TAG, "key %s held: home", key_names[k]);
    ui_lock();
    app_go_home();
    ui_unlock();
}

/* AXP2101: interrupt status 2 (0x49) has the power key's events: bit 3 short press, bit 2 long
 * press (we write the long-press time). Status bits latch until written back as 1. */
static i2c_master_dev_handle_t axp;

static bool axp_write(uint8_t reg, uint8_t val)
{
    uint8_t b[2] = {reg, val};
    return axp && i2c_master_transmit(axp, b, 2, 50) == ESP_OK;
}

static bool axp_read(uint8_t reg, uint8_t *val)
{
    return axp && i2c_master_transmit_receive(axp, &reg, 1, val, 1, 50) == ESP_OK;
}

/* Battery: 0x00 bit 3 battery present, bit 5 USB power; 0x01 bits 6:5 = 01 charging; 0xA4 fuel
 * gauge percent. Read every 10 s from the main loop and cached. */
static volatile int batt_pct = -1;
static volatile bool batt_charging, batt_plugged;

int app_battery(bool *charging, bool *plugged)
{
    if (charging) *charging = batt_charging;
    if (plugged) *plugged = batt_plugged;
    return batt_pct;
}

static void battery_read(void)
{
    uint8_t st0, st1, pct;
    if (!axp_read(0x00, &st0) || !axp_read(0x01, &st1) || !axp_read(0xA4, &pct)) return;
    batt_plugged = st0 & 0x20;
    batt_charging = ((st1 >> 5) & 0x03) == 0x01;
    batt_pct = (st0 & 0x08) ? (pct > 100 ? 100 : pct) : -1;
}

static void axp_init(void)
{
    i2c_device_config_t cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = AXP_ADDR, .scl_speed_hz = 400000};
    if (i2c_master_bus_add_device(bsp_i2c_get_handle(), &cfg, &axp) != ESP_OK) {
        ESP_LOGW(TAG, "AXP2101 not reachable: PWR key disabled");
        axp = NULL;
        return;
    }
    uint8_t v;
    if (axp_read(0x27, &v)) axp_write(0x27, (v & ~0x30) | 0x10);   /* IRQ long-press time: 1.5 s */
    if (axp_read(0x41, &v)) axp_write(0x41, v | 0x0C);            /* enable short + long press events */
    axp_write(0x49, 0xFF);                                          /* clear anything stale */
    if (axp_read(0x18, &v)) axp_write(0x18, v | 0x08);            /* fuel gauge on */
    if (axp_read(0x30, &v)) axp_write(0x30, v | 0x01);            /* battery voltage ADC on */
    battery_read();
}

static void button_task(void *arg)
{
    gpio_config_t io = {.pin_bit_mask = (1ULL << USER_GPIO) | (1ULL << BOOT_GPIO), .mode = GPIO_MODE_INPUT,
                        .pull_up_en = 1};
    gpio_config(&io);
    vTaskDelay(pdMS_TO_TICKS(20));                               /* let the pull-ups settle */
    const int user_rest = gpio_get_level(USER_GPIO);             /* learn the idle level rather than assume it */
    bool down[N_KEYS] = {0}, held[N_KEYS] = {0};
    TickType_t at[N_KEYS] = {0}, last_save = 0, last_axp = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10));
        TickType_t now = xTaskGetTickCount();

        bool level[2] = {gpio_get_level(USER_GPIO) != user_rest, gpio_get_level(BOOT_GPIO) == 0};
        for (int k = 0; k < 2; k++) {
            if (level[k] && !down[k]) {
                at[k] = now;
                held[k] = false;
                key_down((keyid_t)k);
            } else if (level[k] && !held[k] && now - at[k] > pdMS_TO_TICKS(HOLD_MS)) {
                held[k] = true;
                key_hold((keyid_t)k);
            } else if (!level[k] && down[k] && now - at[k] > pdMS_TO_TICKS(30)) {
                key_up((keyid_t)k, pdTICKS_TO_MS(now - at[k]));
            }
            if (level[k] || now - at[k] > pdMS_TO_TICKS(30)) down[k] = level[k];
        }

        /* PWR: the power chip only tells us "short press" or "long press", every 30 ms */
        if (axp && now - last_axp > pdMS_TO_TICKS(30)) {
            last_axp = now;
            uint8_t st;
            if (axp_read(0x49, &st) && (st & 0x0C)) {
                axp_write(0x49, st & 0x0C);
                if (st & 0x04) {
                    key_hold(KEY_PWR);
                } else {
                    key_down(KEY_PWR);
                    key_up(KEY_PWR, 100);
                }
            }
        }

        if (mode == MODE_LECTURE && now - last_save > pdMS_TO_TICKS(30000)) {   /* survive a flat battery */
            last_save = now;
            save_pos(played_pos);
        }
    }
}

/* ------------------------------------------------------------------ audio */

static void audio_init(void)
{
    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = BSP_I2S_MCLK, .bclk = BSP_I2S_SCLK, .ws = BSP_I2S_LCLK,
                     .dout = BSP_I2S_DOUT, .din = BSP_I2S_DSIN},
    };
    ESP_ERROR_CHECK(bsp_audio_init(&cfg));
    spk = bsp_audio_codec_speaker_init();
    mic = bsp_audio_codec_microphone_init();
    esp_codec_dev_sample_info_t out_fs = {.sample_rate = RATE, .channel = 1, .bits_per_sample = 16};
    esp_codec_dev_sample_info_t in_fs = {.sample_rate = RATE, .channel = 2, .bits_per_sample = 16};
    ESP_ERROR_CHECK(esp_codec_dev_open(spk, &out_fs));
    ESP_ERROR_CHECK(esp_codec_dev_open(mic, &in_fs));
    nvs_handle_t h;
    int32_t v;
    uint32_t p;
    if (nvs_open("feynman", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_i32(h, "volp", &v) == ESP_OK && v >= 0 && v <= 100) volume = v / 10 * 10;
        if (nvs_get_u32(h, "pos", &p) == ESP_OK) saved_pos = p;
        nvs_close(h);
    }
    esp_codec_dev_set_out_vol(spk, volume);
    esp_codec_dev_set_in_gain(mic, 37.5);   /* ES7210 maximum; the mics are quiet */
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    bsp_i2c_init();
    bsp_display_start();
    display_load();
    bsp_display_brightness_set(brightness);
    ui_init();
    audio_init();
    player_init();
    have_lecture = lecture_init();
    ui_lock();
    scrub_init(lv_screen_active());                 /* needs the lecture's chapters for its ticks */
    ui_unlock();
    ask_init();
    axp_init();
    xTaskCreatePinnedToCore(button_task, "button", 4096, NULL, 5, &button_task_handle, 1);
    net_init();

    ui_lock();                                       /* start on the home screen */
    mode = MODE_HOME;
    app_open(APP_LAUNCHER);
    ui_unlock();
    for (int n = 0;; n++) {                          /* auto-sleep; clocks, battery and Wi-Fi lines */
        vTaskDelay(pdMS_TO_TICKS(200));
        if (n % 50 == 0) battery_read();
        ui_lock();
        sleep_check();
        if (n % 5 == 0) {
            if (current_app == APP_LAUNCHER) launcher_tick();
            else if (current_app == APP_FEYNMAN && mode == MODE_HOME) refresh_home();
            settings_tick();
        }
        ui_unlock();
    }
}
