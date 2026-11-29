/*
 * Focus: a Pomodoro timer (5, 10 or 25 minutes) with a log of today's sessions.
 *
 * Three buttons along the bottom sit over the three keys and do the same thing:
 *   left    before starting: next length (5 / 10 / 25); once started: stop and reset
 *   middle  start / pause / resume
 *   right   today's log
 *
 * It keeps counting when you leave the app (the home screen shows the time left), chimes at the end,
 * and logs every session: finished ones, and ones stopped after at least a minute. The log lives in
 * NVS and starts over each day (once the clock is set over Wi-Fi; until then it all counts as today).
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "app.h"

#define MIN_LOG_S 60

/* palette: black, greys, off-white, one quiet green for "finished" */
#define C_BG      0x000000
#define C_SURFACE 0x191919
#define C_LINE    0x262626
#define C_TEXT    0xebebeb
#define C_TEXT2   0x9b9b9b
#define C_TEXT3   0x5a5a5a
#define C_GREEN   0x4dab9a

static const uint16_t lengths_min[] = {5, 10, 25};
#define N_LENGTHS (int)(sizeof(lengths_min) / sizeof(lengths_min[0]))
static int length_idx = N_LENGTHS - 1;      /* 25 min */
#define FOCUS_S   (lengths_min[length_idx] * 60u)

typedef enum { P_READY, P_RUNNING, P_PAUSED, P_DONE } pstate_t;

static pstate_t state = P_READY;
static TickType_t end_tick;                 /* running: when it hits zero */
static uint32_t left_ms;                    /* ready / paused: time left */
static time_t session_start;                /* wall-clock start, 0 if the clock isn't set */

static lv_obj_t *panel, *arc, *time_lbl, *sub_lbl, *seg, *seg_btn[N_LENGTHS], *ends_lbl, *left_icon, *go_icon;
static lv_obj_t *log_page, *log_total, *log_sub, *log_list;

/* ------------------------------------------------------------------ today's log (NVS "focus") */

typedef struct {
    uint32_t start;   /* epoch seconds, 0 if unknown */
    uint16_t secs;    /* time focused */
    uint8_t done;     /* ran its full length */
    uint8_t pad;
} entry_t;

#define MAX_LOG 32
static entry_t entries[MAX_LOG];
static int n_entries;
static uint32_t log_day;                    /* YYYYMMDD of the entries, 0 if unknown */

static bool clock_set(void) { return time(NULL) > 1735689600; }   /* after 2025-01-01 */

static uint32_t today(void)
{
    if (!clock_set()) return 0;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    return (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
}

static void log_save(void)
{
    nvs_handle_t h;
    if (nvs_open("focus", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u32(h, "day", log_day);
    nvs_set_blob(h, "log", entries, n_entries * sizeof(entry_t));
    nvs_commit(h);
    nvs_close(h);
}

static void log_load(void)
{
    nvs_handle_t h;
    if (nvs_open("focus", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(entries);
    uint16_t m;
    if (nvs_get_u16(h, "minutes", &m) == ESP_OK)
        for (int i = 0; i < N_LENGTHS; i++)
            if (lengths_min[i] == m) length_idx = i;
    nvs_get_u32(h, "day", &log_day);
    if (nvs_get_blob(h, "log", entries, &len) == ESP_OK) n_entries = len / sizeof(entry_t);
    nvs_close(h);
}

/* A new day (by the clock) starts a fresh log. */
static void log_roll(void)
{
    uint32_t d = today();
    if (!d || d == log_day) return;
    if (log_day) n_entries = 0;
    log_day = d;
    log_save();
}

static void log_add(uint32_t secs, bool done)
{
    log_roll();
    if (n_entries == MAX_LOG) memmove(entries, entries + 1, sizeof(entry_t) * --n_entries);
    entries[n_entries++] = (entry_t){.start = (uint32_t)session_start, .secs = secs, .done = done};
    log_save();
}

static uint32_t log_total_s(void)
{
    uint32_t t = 0;
    for (int i = 0; i < n_entries; i++) t += entries[i].secs;
    return t;
}

static int log_done_count(void)
{
    int n = 0;
    for (int i = 0; i < n_entries; i++) n += entries[i].done;
    return n;
}

/* ------------------------------------------------------------------ timer state */

bool pomodoro_running(void) { return state == P_RUNNING || state == P_PAUSED; }

static uint32_t remaining_ms(void)
{
    if (state != P_RUNNING) return left_ms;
    int32_t d = (int32_t)(end_tick - xTaskGetTickCount());
    return d > 0 ? pdTICKS_TO_MS(d) : 0;
}

uint32_t pomodoro_left_s(void) { return (remaining_ms() + 999) / 1000; }

static void fmt_clock(char *out, size_t n, time_t t)
{
    struct tm tm;
    localtime_r(&t, &tm);
    int h = tm.tm_hour % 12;
    snprintf(out, n, "%d:%02d %s", h ? h : 12, tm.tm_min, tm.tm_hour < 12 ? "AM" : "PM");
}

/* ------------------------------------------------------------------ drawing */

static void refresh(void)   /* lock held */
{
    uint32_t ms = remaining_ms(), s = (ms + 999) / 1000;
    lv_label_set_text_fmt(time_lbl, "%02u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
    lv_arc_set_range(arc, 0, (int32_t)FOCUS_S * 10);
    lv_arc_set_value(arc, (int32_t)(ms / 100));

    bool choosing = state == P_READY || state == P_DONE;
    static const char *names[] = {"focus", "focusing", "paused", "done - take a break"};
    lv_label_set_text(sub_lbl, names[state]);
    lv_obj_set_style_text_color(sub_lbl, lv_color_hex(state == P_DONE ? C_GREEN : C_TEXT2), 0);

    /* under the ring: the length picker before starting, the end time once started */
    if (choosing) {
        lv_obj_remove_flag(seg, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ends_lbl, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(seg, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(ends_lbl, LV_OBJ_FLAG_HIDDEN);
        if (state == P_RUNNING && clock_set()) {
            char t[16];
            fmt_clock(t, sizeof(t), time(NULL) + s);
            lv_label_set_text_fmt(ends_lbl, "ends at %s", t);
        } else {
            lv_label_set_text_fmt(ends_lbl, "%u min session", lengths_min[length_idx]);
        }
    }
    for (int i = 0; i < N_LENGTHS; i++) {
        if (i == length_idx) lv_obj_add_state(seg_btn[i], LV_STATE_CHECKED);
        else lv_obj_remove_state(seg_btn[i], LV_STATE_CHECKED);
    }

    lv_label_set_text(left_icon, choosing ? LV_SYMBOL_LOOP : LV_SYMBOL_STOP);
    lv_label_set_text(go_icon, state == P_RUNNING ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
}

static lv_obj_t *circle_button(int size, int x, bool primary, const char *sym, lv_event_cb_t cb, lv_obj_t **icon)
{
    lv_obj_t *b = lv_button_create(panel);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, size, size);
    lv_obj_align(b, LV_ALIGN_BOTTOM_MID, x, -18 - (76 - size) / 2);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(primary ? C_TEXT : C_SURFACE), 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(primary ? C_TEXT2 : C_LINE), LV_STATE_PRESSED);
    if (!primary) {
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_border_color(b, lv_color_hex(C_LINE), 0);
    }
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = app_label(b, primary ? &lv_font_montserrat_24 : &lv_font_montserrat_16, primary ? C_BG : C_TEXT, sym);
    lv_obj_center(l);
    if (icon) *icon = l;
    return b;
}

/* ------------------------------------------------------------------ the log page */

static void build_log(void)   /* lock held */
{
    log_roll();
    uint32_t total = log_total_s();
    if (total >= 3600) lv_label_set_text_fmt(log_total, "%uh %02um", (unsigned)(total / 3600), (unsigned)(total % 3600 / 60));
    else lv_label_set_text_fmt(log_total, "%u min", (unsigned)(total / 60));
    lv_label_set_text_fmt(log_sub, "%d session%s  /  %d finished", n_entries, n_entries == 1 ? "" : "s", log_done_count());

    lv_obj_clean(log_list);
    if (!n_entries) {
        lv_obj_t *l = app_label(log_list, &lv_font_montserrat_16, C_TEXT3, "Nothing yet today.");
        lv_obj_set_style_pad_ver(l, 18, 0);
        return;
    }
    for (int i = n_entries - 1; i >= 0; i--) {                   /* newest first */
        const entry_t *e = &entries[i];
        lv_obj_t *row = lv_obj_create(log_list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, LV_PCT(100), 50);
        lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(C_LINE), 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

        char when[40];
        if (e->start) {
            char a[16], b[16];
            fmt_clock(a, sizeof(a), e->start);
            fmt_clock(b, sizeof(b), e->start + e->secs);
            snprintf(when, sizeof(when), "%s - %s", a, b);
        } else {
            snprintf(when, sizeof(when), "Session %d", i + 1);
        }
        lv_obj_align(app_label(row, &lv_font_montserrat_16, C_TEXT, when), LV_ALIGN_LEFT_MID, 0, 0);

        /* right side: "25 min" then a green check, or "12 min  stopped" */
        lv_obj_t *mark = app_label(row, &lv_font_montserrat_16, e->done ? C_GREEN : C_TEXT3, e->done ? LV_SYMBOL_OK : "stopped");
        lv_obj_align(mark, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_t *dur = app_label(row, &lv_font_montserrat_16, e->done ? C_TEXT2 : C_TEXT3, "");
        lv_label_set_text_fmt(dur, "%u min", (unsigned)(e->secs / 60));
        lv_obj_align_to(dur, mark, LV_ALIGN_OUT_LEFT_MID, -12, 0);
    }
}

void pomodoro_log_toggle(void)   /* lock held */
{
    if (lv_obj_has_flag(log_page, LV_OBJ_FLAG_HIDDEN)) {
        build_log();
        lv_obj_remove_flag(log_page, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(log_page);
    } else {
        lv_obj_add_flag(log_page, LV_OBJ_FLAG_HIDDEN);
    }
}

static void log_back(lv_event_t *e) { lv_obj_add_flag(log_page, LV_OBJ_FLAG_HIDDEN); }

static void log_init(void)
{
    log_page = app_panel(panel);
    lv_obj_t *back = lv_button_create(log_page);
    lv_obj_remove_style_all(back);
    lv_obj_set_size(back, 120, 44);
    lv_obj_set_pos(back, 22, 12);
    lv_obj_set_style_text_color(back, lv_color_hex(C_TEXT2), 0);
    lv_obj_set_style_text_color(back, lv_color_hex(C_TEXT3), LV_STATE_PRESSED);
    lv_obj_add_event_cb(back, log_back, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(back);
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_16, 0);
    lv_label_set_text(bl, LV_SYMBOL_LEFT " Timer");
    lv_obj_align(bl, LV_ALIGN_LEFT_MID, 8, 0);

    lv_obj_t *title = app_label(log_page, &lv_font_montserrat_14, C_TEXT3, "TODAY");
    lv_obj_set_style_text_letter_space(title, 2, 0);
    lv_obj_set_pos(title, 40, 76);
    log_total = app_label(log_page, &lv_font_montserrat_48, C_TEXT, "");
    lv_obj_set_pos(log_total, 38, 98);
    log_sub = app_label(log_page, &lv_font_montserrat_16, C_TEXT2, "");
    lv_obj_set_pos(log_sub, 40, 158);

    log_list = lv_obj_create(log_page);
    lv_obj_remove_style_all(log_list);
    lv_obj_set_size(log_list, 400, 270);
    lv_obj_set_pos(log_list, 40, 196);
    lv_obj_set_style_border_side(log_list, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(log_list, 1, 0);
    lv_obj_set_style_border_color(log_list, lv_color_hex(C_LINE), 0);
    lv_obj_set_flex_flow(log_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(log_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(log_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(log_page, LV_OBJ_FLAG_HIDDEN);
}

/* ------------------------------------------------------------------ actions */

/* Two soft notes, played through the same queue as the lecture. */
static void chime(void)
{
    const int note = RATE * 30 / 100, gap = RATE * 6 / 100, n = 2 * (note + gap);
    static const float freq[] = {880.0f, 1318.5f};
    int16_t *pcm = calloc(n, sizeof(int16_t));
    if (!pcm) return;
    for (int b = 0; b < 2; b++)
        for (int i = 0; i < note; i++) {
            float env = fminf(1.0f, i / 200.0f) * expf(-4.0f * i / note);
            pcm[b * (note + gap) + i] = (int16_t)(10000.0f * env * sinf(2.0f * (float)M_PI * freq[b] * i / RATE));
        }
    play_audio(ANSWER_POS, pcm, n);
    free(pcm);
}

static void finish(void)   /* lock held */
{
    state = P_DONE;
    left_ms = 0;
    log_add(FOCUS_S, true);
    bool tutor_busy = mode == MODE_LECTURE || mode == MODE_ANSWERING || mode == MODE_LISTENING ||
                      mode == MODE_THINKING;
    if (!tutor_busy) chime();
    app_wake();
    if (current_app != APP_POMODORO) ui_note_locked("Focus session done - take a break");
}

static void tick_cb(lv_timer_t *t)   /* LVGL timers run with the UI lock held */
{
    if (state == P_RUNNING && remaining_ms() == 0) finish();
    if (current_app == APP_POMODORO) refresh();
}

static void set_length(int idx)   /* lock held; before starting only */
{
    length_idx = idx;
    state = P_READY;
    left_ms = FOCUS_S * 1000;
    nvs_handle_t h;
    if (nvs_open("focus", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u16(h, "minutes", lengths_min[idx]);
        nvs_commit(h);
        nvs_close(h);
    }
    refresh();
}

void pomodoro_toggle(void)   /* lock held: middle key */
{
    lv_obj_add_flag(log_page, LV_OBJ_FLAG_HIDDEN);
    if (state == P_RUNNING) {
        left_ms = remaining_ms();
        state = P_PAUSED;
    } else {
        if (state == P_DONE || state == P_READY) {
            left_ms = FOCUS_S * 1000;
            session_start = clock_set() ? time(NULL) : 0;
        }
        end_tick = xTaskGetTickCount() + pdMS_TO_TICKS(left_ms);
        state = P_RUNNING;
    }
    refresh();
}

void pomodoro_reset(void)   /* lock held: left key. Before starting it picks the next length. */
{
    lv_obj_add_flag(log_page, LV_OBJ_FLAG_HIDDEN);
    if (state == P_READY || state == P_DONE) {
        set_length((length_idx + 1) % N_LENGTHS);
        return;
    }
    uint32_t focused = FOCUS_S - remaining_ms() / 1000;
    if (focused >= MIN_LOG_S) log_add(focused, false);
    state = P_READY;
    left_ms = FOCUS_S * 1000;
    refresh();
}

static void go_clicked(lv_event_t *e) { pomodoro_toggle(); }
static void left_clicked(lv_event_t *e) { pomodoro_reset(); }
static void log_clicked(lv_event_t *e) { pomodoro_log_toggle(); }
static void seg_clicked(lv_event_t *e) { set_length((int)(intptr_t)lv_event_get_user_data(e)); }
static void back_clicked(lv_event_t *e) { app_go_home(); }

void pomodoro_init(lv_obj_t *scr)
{
    log_load();
    left_ms = FOCUS_S * 1000;
    panel = app_panel(scr);
    lv_obj_add_event_cb(app_header(panel, "Focus"), back_clicked, LV_EVENT_CLICKED, NULL);

    arc = lv_arc_create(panel);
    lv_obj_set_size(arc, 250, 250);
    lv_obj_align(arc, LV_ALIGN_TOP_MID, 0, 66);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_rotation(arc, 270);
    lv_arc_set_mode(arc, LV_ARC_MODE_REVERSE);
    lv_obj_remove_style(arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(arc, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, lv_color_hex(C_TEXT), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);

    time_lbl = app_label(arc, &lv_font_montserrat_48, C_TEXT, "");
    lv_obj_align(time_lbl, LV_ALIGN_CENTER, 0, -6);
    sub_lbl = app_label(arc, &lv_font_montserrat_14, C_TEXT2, "");
    lv_obj_align(sub_lbl, LV_ALIGN_CENTER, 0, 34);

    /* length picker: 5 / 10 / 25, text only, the chosen one on a soft pill */
    seg = lv_obj_create(panel);
    lv_obj_remove_style_all(seg);
    lv_obj_set_size(seg, 228, 34);
    lv_obj_align(seg, LV_ALIGN_TOP_MID, 0, 330);
    lv_obj_set_flex_flow(seg, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(seg, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(seg, LV_OBJ_FLAG_SCROLLABLE);
    for (int i = 0; i < N_LENGTHS; i++) {
        seg_btn[i] = lv_button_create(seg);
        lv_obj_remove_style_all(seg_btn[i]);
        lv_obj_set_size(seg_btn[i], 72, 34);
        lv_obj_set_style_radius(seg_btn[i], 8, 0);
        lv_obj_set_style_bg_opa(seg_btn[i], LV_OPA_COVER, LV_STATE_CHECKED);
        lv_obj_set_style_bg_color(seg_btn[i], lv_color_hex(C_SURFACE), LV_STATE_CHECKED);
        lv_obj_set_style_text_color(seg_btn[i], lv_color_hex(C_TEXT3), 0);
        lv_obj_set_style_text_color(seg_btn[i], lv_color_hex(C_TEXT), LV_STATE_CHECKED);
        lv_obj_add_event_cb(seg_btn[i], seg_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *l = lv_label_create(seg_btn[i]);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
        lv_label_set_text_fmt(l, "%u min", lengths_min[i]);
        lv_obj_center(l);
    }
    ends_lbl = app_label(panel, &lv_font_montserrat_14, C_TEXT3, "");
    lv_obj_align(ends_lbl, LV_ALIGN_TOP_MID, 0, 340);

    /* over the keys: left = next length / stop, middle = start / pause, right = log */
    circle_button(60, -120, false, LV_SYMBOL_LOOP, left_clicked, &left_icon);
    circle_button(76, 0, true, LV_SYMBOL_PLAY, go_clicked, &go_icon);
    circle_button(60, 120, false, LV_SYMBOL_LIST, log_clicked, NULL);

    log_init();
    refresh();
    lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);
    lv_timer_create(tick_cb, 250, NULL);
}

void pomodoro_show(bool on)
{
    if (on) {
        lv_obj_add_flag(log_page, LV_OBJ_FLAG_HIDDEN);
        refresh();
        lv_obj_remove_flag(panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(panel);
    } else {
        lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);
    }
}
