/*
 * The home screen: a status bar (clock from SNTP, Wi-Fi, battery) over a grid of app icons on black. Tap an icon to open its app. A running Pomodoro shows its time left under its icon.
 */
#include <time.h>
#include "app.h"

#define ICON   96
#define COLS   4
#define CELL_W 112                          /* 4 x 112 = 448, centred on the 480 px screen */
#define GRID_X ((IMG_W - COLS * CELL_W) / 2)
#define GRID_Y 86

static lv_obj_t *panel, *clock_lbl, *wifi_lbl, *batt_lbl, *batt_pct, *pomo_lbl;

typedef struct {
    const char *name;
    const lv_image_dsc_t *icon;
    app_id_t app;
} app_entry_t;

static void icon_clicked(lv_event_t *e)
{
    app_open((app_id_t)(intptr_t)lv_event_get_user_data(e));
}

static void icon_pressed(lv_event_t *e)
{
    lv_obj_t *img = lv_event_get_user_data(e);
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) lv_obj_add_state(img, LV_STATE_PRESSED);
    else lv_obj_remove_state(img, LV_STATE_PRESSED);
}

static lv_obj_t *add_icon(int idx, const app_entry_t *a)
{
    lv_obj_t *cell = lv_obj_create(panel);
    lv_obj_remove_style_all(cell);
    lv_obj_set_size(cell, CELL_W, ICON + 34);
    lv_obj_set_pos(cell, GRID_X + (idx % COLS) * CELL_W, GRID_Y + (idx / COLS) * (ICON + 52));
    lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(cell, icon_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)a->app);

    lv_obj_t *img = lv_image_create(cell);
    lv_image_set_src(img, a->icon);
    lv_obj_align(img, LV_ALIGN_TOP_MID, 0, 0);
    /* dim the icon while it's held, like iOS */
    lv_obj_set_style_image_recolor(img, lv_color_black(), LV_STATE_PRESSED);
    lv_obj_set_style_image_recolor_opa(img, LV_OPA_40, LV_STATE_PRESSED);
    lv_obj_remove_flag(img, LV_OBJ_FLAG_CLICKABLE);
    /* the touched object is the cell: pass its pressed state on to the image */
    lv_obj_add_event_cb(cell, icon_pressed, LV_EVENT_PRESSED, img);
    lv_obj_add_event_cb(cell, icon_pressed, LV_EVENT_RELEASED, img);
    lv_obj_add_event_cb(cell, icon_pressed, LV_EVENT_PRESS_LOST, img);

    lv_obj_t *l = app_label(cell, &lv_font_montserrat_14, 0x9b9b9b, a->name);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, ICON + 8);
    return l;
}

void launcher_init(lv_obj_t *scr)
{
    panel = lv_obj_create(scr);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, IMG_W, IMG_W);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(panel, lv_color_black(), 0);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);

    clock_lbl = app_label(panel, &lv_font_montserrat_16, 0xebebeb, "");
    lv_obj_set_pos(clock_lbl, 44, 26);
    /* right side, from the edge in: battery icon, percent, Wi-Fi */
    batt_lbl = app_label(panel, &lv_font_montserrat_16, 0xebebeb, "");
    lv_obj_align(batt_lbl, LV_ALIGN_TOP_RIGHT, -44, 26);
    batt_pct = app_label(panel, &lv_font_montserrat_16, 0xebebeb, "");
    wifi_lbl = app_label(panel, &lv_font_montserrat_16, 0xebebeb, "");

    static const app_entry_t apps[] = {
        {"Feynman", &icon_feynman, APP_FEYNMAN},
        {"Focus", &icon_focus, APP_POMODORO},
        {"Settings", &icon_settings, APP_SETTINGS},
    };
    for (int i = 0; i < (int)(sizeof(apps) / sizeof(apps[0])); i++) {
        lv_obj_t *l = add_icon(i, &apps[i]);
        if (apps[i].app == APP_POMODORO) pomo_lbl = l;
    }

    /* the home indicator */
    lv_obj_t *bar = lv_obj_create(panel);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, 120, 5);
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_obj_set_style_radius(bar, 3, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x3a3a3a), 0);

    launcher_tick();
}

void launcher_show(bool on)
{
    if (on) {
        launcher_tick();
        lv_obj_remove_flag(panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(panel);
    } else {
        lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);
    }
}

void launcher_tick(void)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (tm.tm_year >= 2025 - 1900) {
        int h = tm.tm_hour % 12;
        lv_label_set_text_fmt(clock_lbl, "%d:%02d", h ? h : 12, tm.tm_min);
    } else {
        lv_label_set_text(clock_lbl, "");
    }
    lv_label_set_text(wifi_lbl, net_online() ? LV_SYMBOL_WIFI : "");

    bool charging, plugged;
    int pct = app_battery(&charging, &plugged);
    if (pct < 0) {                                   /* no battery: running on USB */
        lv_label_set_text(batt_lbl, plugged ? LV_SYMBOL_USB : "");
        lv_label_set_text(batt_pct, "");
    } else {
        const char *icon = pct > 85 ? LV_SYMBOL_BATTERY_FULL : pct > 60 ? LV_SYMBOL_BATTERY_3 :
                           pct > 35 ? LV_SYMBOL_BATTERY_2 : pct > 12 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
        if (charging) lv_label_set_text_fmt(batt_lbl, LV_SYMBOL_CHARGE " %s", icon);
        else lv_label_set_text(batt_lbl, icon);
        lv_label_set_text_fmt(batt_pct, "%d%%", pct);
        uint32_t c = charging ? 0x4dab9a : pct <= 20 ? 0xe03e3e : 0xebebeb;
        lv_obj_set_style_text_color(batt_lbl, lv_color_hex(c), 0);
    }
    lv_obj_update_layout(panel);
    lv_obj_align_to(batt_pct, batt_lbl, LV_ALIGN_OUT_LEFT_MID, -6, 0);
    lv_obj_align_to(wifi_lbl, pct < 0 && !plugged ? batt_lbl : batt_pct, LV_ALIGN_OUT_LEFT_MID, -12, 0);

    if (pomodoro_running()) {
        uint32_t s = pomodoro_left_s();
        lv_label_set_text_fmt(pomo_lbl, "%u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
        lv_obj_set_style_text_color(pomo_lbl, lv_color_hex(0xebebeb), 0);
    } else {
        lv_label_set_text(pomo_lbl, "Focus");
        lv_obj_set_style_text_color(pomo_lbl, lv_color_hex(0x9b9b9b), 0);
    }
}
