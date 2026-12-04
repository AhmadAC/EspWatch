// File: Smartwatch_OS/main/ui_app.c
#include "ui_app.h"
#include "wifi_app.h"
#include "battery.h"
#include "rtc_clock.h"
#include "hardware_button.h"
#include "camera_recv.h"
#include "file_explorer.h"
#include "lvgl.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <sys/time.h>

// Include the EEZ UI header from the my_eez_ui component
#include "../apps/my_eez_ui/ui.h"

#define LCD_H_RES 410
#define LCD_V_RES 502

extern const lv_font_t arial_160;

#ifdef __cplusplus
extern "C" {
#endif
void esp_restart(void); 
lv_obj_t * lv_indev_get_active_obj(void);
i2c_master_bus_handle_t bsp_i2c_get_handle(void);
esp_err_t bsp_i2c_init(void);
#ifdef __cplusplus
}
#endif

static lv_obj_t * tv;
static lv_obj_t * tile_launcher;
static lv_obj_t * tile_clock;
static lv_obj_t * tile_settings;
static lv_obj_t * tile_camera;
lv_obj_t * tile_tools;

static lv_obj_t * label_clock_hours;
static lv_obj_t * label_clock_minutes;
static lv_obj_t * lbl_battery;     // "100%" text (top-right, on lv_layer_top)
static lv_obj_t * batt_body;       // battery outline
static lv_obj_t * batt_fill;       // battery level bar
static lv_obj_t * batt_tip;        // battery "nub"
static lv_obj_t * lbl_wifi;
static lv_obj_t * btn_wifi_toggle;
static lv_obj_t * lbl_wifi_toggle;
static lv_obj_t * reboot_overlay = NULL;
lv_obj_t * canvas = NULL;
static lv_obj_t * lbl_cam_status = NULL;
static lv_obj_t * lbl_cam_diag = NULL;   // transport diagnostics under the picture
static lv_obj_t * lbl_cam_mode = NULL;   // "Mode: ALL" button label

void action_open_clock(lv_event_t * e) {
    lv_obj_set_tile(tv, tile_clock, LV_ANIM_ON);
}

void action_open_settings(lv_event_t * e) {
    lv_obj_set_tile(tv, tile_settings, LV_ANIM_ON);
}

void action_camera(lv_event_t * e) {
    lv_obj_set_tile(tv, tile_camera, LV_ANIM_ON);
    
    // Hide video canvas and show loading text
    if (canvas) {
        lv_obj_add_flag(canvas, LV_OBJ_FLAG_HIDDEN);
    }
    
    if (!lbl_cam_status) {
        lbl_cam_status = lv_label_create(tile_camera);
        lv_obj_set_style_text_color(lbl_cam_status, lv_color_white(), 0);
        lv_obj_set_style_text_font(lbl_cam_status, &lv_font_montserrat_20, 0);
        lv_obj_align(lbl_cam_status, LV_ALIGN_CENTER, 0, -40);
    }
    lv_label_set_text(lbl_cam_status, "Searching for Cam...");
    lv_obj_remove_flag(lbl_cam_status, LV_OBJ_FLAG_HIDDEN);

    start_camera_stream();
}

void action_tools(lv_event_t * e) {
    // Only transition if the SD card actually successfully mounts
    if (mount_sd_card()) {
        lv_obj_set_tile(tv, tile_tools, LV_ANIM_ON);
        start_file_explorer();
    } else {
        ESP_LOGE("UI", "SD Card Mount Failed. Aborting Tools App entry.");
    }
}

void action_custom_action(lv_event_t * e) {
    // Unused but declared by EEZ
}

static void btn_back_settings_cb(lv_event_t * e) {
    lv_obj_set_tile(tv, tile_launcher, LV_ANIM_ON);
}

static void btn_back_camera_cb(lv_event_t * e) {
    stop_camera_stream();
    lv_obj_set_tile(tv, tile_launcher, LV_ANIM_ON);
}

static void btn_cam_mode_cb(lv_event_t * e) {
    // Cycles ALL -> Wi-Fi raw -> ESP-NOW -> BLE; applied live by the camera task
    uint8_t m = camera_cycle_transports();
    if (lbl_cam_mode) lv_label_set_text_fmt(lbl_cam_mode, "Mode: %s", camera_transports_name(m));
}

static void btn_back_tools_cb(lv_event_t * e) {
    close_file_explorer();
    lv_obj_set_tile(tv, tile_launcher, LV_ANIM_ON);
}

static void tile_click_cb(lv_event_t * e) {
    lv_obj_set_tile(tv, tile_launcher, LV_ANIM_ON);
}

void trigger_return_home(void) {
    if (bsp_display_lock(1000)) {
        lv_obj_t * launcher_scr = lv_obj_get_screen(tv);
        if (lv_screen_active() != launcher_scr) {
            lv_scr_load_anim(launcher_scr, LV_SCR_LOAD_ANIM_FADE_IN, 200, 0, false);
        }
        stop_camera_stream();
        close_file_explorer();
        lv_obj_set_tile(tv, tile_launcher, LV_ANIM_OFF);
        bsp_display_unlock();
    }
}

static void indev_event_cb(lv_event_t * e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_CLICKED) {
        lv_obj_t * launcher_scr = lv_obj_get_screen(tv);
        if (lv_screen_active() != launcher_scr) {
            lv_obj_t * act_obj = lv_indev_get_active_obj();
            if (act_obj == lv_screen_active() || act_obj == NULL) {
                lv_scr_load_anim(launcher_scr, LV_SCR_LOAD_ANIM_FADE_IN, 200, 0, false);
                stop_camera_stream();
                close_file_explorer();
                lv_obj_set_tile(tv, tile_launcher, LV_ANIM_OFF);
            }
        }
    }
}

static void update_wifi_toggle_button_ui(void) {
    if (is_wifi_enabled()) {
        lv_obj_set_style_bg_color(btn_wifi_toggle, lv_color_make(0, 150, 255), 0);
        lv_label_set_text(lbl_wifi_toggle, LV_SYMBOL_WIFI " Wi-Fi: ON");
    } else {
        lv_obj_set_style_bg_color(btn_wifi_toggle, lv_color_make(80, 80, 80), 0);
        lv_label_set_text(lbl_wifi_toggle, LV_SYMBOL_WIFI " Wi-Fi: OFF");
    }
}

static void btn_wifi_toggle_cb(lv_event_t * e) {
    toggle_wifi();
    update_wifi_toggle_button_ui();
}

static void btn_ap_mode_cb(lv_event_t * e) {
    start_ap_mode_task();
    lv_obj_t * ap_overlay = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(ap_overlay);
    lv_obj_set_size(ap_overlay, LCD_H_RES, LCD_V_RES);
    lv_obj_set_style_bg_color(ap_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ap_overlay, LV_OPA_COVER, 0);
    
    lv_obj_t * lbl = lv_label_create(ap_overlay);
    lv_label_set_text(lbl, "Network Setup\n\nSSID: Smartwatch_AP\nPass: 12345678\n\nConnect on your phone\nto configure Wi-Fi.");
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_20, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 15);
}

static void btn_capture_cb(lv_event_t * e) {
    save_photo_to_sd();
}

// ---------------------------------------------------------------------------
// Battery indicator (top-right corner, visible on every tile)
// The icon is drawn from plain LVGL rectangles so it never depends on font glyphs.
// ---------------------------------------------------------------------------
#define BATT_BODY_W   28
#define BATT_BODY_H   14
#define BATT_BORDER   2
#define BATT_FILL_MAXW (BATT_BODY_W - 2 * BATT_BORDER)

static void create_battery_indicator(void) {
    lv_obj_t * cont = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(cont);
    lv_obj_set_size(cont, 110, 26);
    lv_obj_remove_flag(cont, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);  // never steal touches
    lv_obj_align(cont, LV_ALIGN_TOP_RIGHT, -26, 16);   // inset for the rounded AMOLED corner

    batt_tip = lv_obj_create(cont);
    lv_obj_remove_style_all(batt_tip);
    lv_obj_set_size(batt_tip, 3, 6);
    lv_obj_set_style_bg_opa(batt_tip, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(batt_tip, lv_color_white(), 0);
    lv_obj_remove_flag(batt_tip, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(batt_tip, LV_ALIGN_RIGHT_MID, 0, 0);

    batt_body = lv_obj_create(cont);
    lv_obj_remove_style_all(batt_body);
    lv_obj_set_size(batt_body, BATT_BODY_W, BATT_BODY_H);
    lv_obj_set_style_bg_opa(batt_body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(batt_body, BATT_BORDER, 0);
    lv_obj_set_style_border_color(batt_body, lv_color_white(), 0);
    lv_obj_set_style_radius(batt_body, 3, 0);
    lv_obj_remove_flag(batt_body, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(batt_body, LV_ALIGN_RIGHT_MID, -3, 0);

    batt_fill = lv_obj_create(batt_body);
    lv_obj_remove_style_all(batt_fill);
    lv_obj_set_size(batt_fill, 2, BATT_BODY_H - 2 * BATT_BORDER);
    lv_obj_set_style_bg_opa(batt_fill, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(batt_fill, lv_color_white(), 0);
    lv_obj_set_style_radius(batt_fill, 1, 0);
    lv_obj_remove_flag(batt_fill, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(batt_fill, LV_ALIGN_LEFT_MID, 0, 0);

    lbl_battery = lv_label_create(cont);
    lv_obj_set_style_text_font(lbl_battery, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl_battery, lv_color_white(), 0);
    lv_label_set_text(lbl_battery, "--%");
    lv_obj_align(lbl_battery, LV_ALIGN_RIGHT_MID, -(3 + BATT_BODY_W + 6), 0);
}

static void update_battery_indicator(const battery_status_t * st) {
    if (!lbl_battery) return;

    static int last_pct = -2;          // -2 = nothing drawn yet
    static int last_state = -1;
    int pct = st->present ? st->percent : -1;
    int state = (!st->present) ? (st->vbus_good ? 3 : 4)
              : (st->charging || st->charge_done) ? 2 : (pct <= 10 ? 1 : 0);
    if (pct == last_pct && state == last_state) return;   // nothing changed
    last_pct = pct; last_state = state;

    lv_color_t col;
    switch (state) {
        case 2:  col = lv_color_make(0, 220, 90);   break;  // charging / full on USB: green
        case 1:  col = lv_color_make(255, 50, 50);  break;  // <=10%: red
        case 3:
        case 4:  col = lv_color_make(150, 150, 150); break; // no battery: grey
        default: col = (pct <= 20) ? lv_color_make(255, 170, 0) : lv_color_white(); break;
    }

    char b[16];
    if (st->present && pct >= 0)  snprintf(b, sizeof(b), "%d%%", pct);
    else if (state == 3)          snprintf(b, sizeof(b), "USB");
    else                          snprintf(b, sizeof(b), "--%%");
    lv_label_set_text(lbl_battery, b);
    lv_obj_set_style_text_color(lbl_battery, col, 0);

    int fill_w = (pct <= 0) ? 0 : (BATT_FILL_MAXW * pct) / 100;
    if (pct > 0 && fill_w < 2) fill_w = 2;
    lv_obj_set_width(batt_fill, fill_w > 0 ? fill_w : 1);
    if (fill_w == 0) lv_obj_add_flag(batt_fill, LV_OBJ_FLAG_HIDDEN);
    else             lv_obj_remove_flag(batt_fill, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_bg_color(batt_fill, col, 0);
    lv_obj_set_style_border_color(batt_body, col, 0);
    lv_obj_set_style_bg_color(batt_tip, col, 0);
}

static void hardware_poll_timer_cb(lv_timer_t * timer) {
    if (axp2101_check_short_press()) {
        is_screen_on = !is_screen_on;
        if (is_screen_on) {
            bsp_display_backlight_on();
        } else {
            bsp_display_backlight_off();
        }
    }

    if (!is_screen_on) return;

    time_t now; struct tm timeinfo; time(&now); localtime_r(&now, &timeinfo);
    char h[8], m[8]; snprintf(h, sizeof(h), "%d", timeinfo.tm_hour); snprintf(m, sizeof(m), "%02d", timeinfo.tm_min);
    if (label_clock_hours) lv_label_set_text(label_clock_hours, h);
    if (label_clock_minutes) lv_label_set_text(label_clock_minutes, m);

    int r_timer = get_reboot_timer();
    if (r_timer >= 0) {
        if (!reboot_overlay) {
            reboot_overlay = lv_obj_create(lv_screen_active());
            lv_obj_remove_style_all(reboot_overlay);
            lv_obj_set_size(reboot_overlay, LCD_H_RES, LCD_V_RES);
            lv_obj_set_style_bg_color(reboot_overlay, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(reboot_overlay, LV_OPA_COVER, 0);
            lv_obj_t * l = lv_label_create(reboot_overlay);
            lv_obj_set_style_text_color(l, lv_color_white(), 0);
            lv_obj_set_style_text_font(l, &lv_font_montserrat_32, 0);
            lv_obj_center(l);
        }
        if (r_timer == 0) esp_restart();
        char buf[64]; snprintf(buf, sizeof(buf), "Connecting...\nRebooting in %ds", r_timer);
        lv_label_set_text(lv_obj_get_child(reboot_overlay, 0), buf);
        lv_obj_set_style_text_align(lv_obj_get_child(reboot_overlay, 0), LV_TEXT_ALIGN_CENTER, 0);
        decrement_reboot_timer();
    }

    // Battery: poll the PMU on a slow cadence (quick re-polls right after boot so
    // the fuel gauge has settled), then refresh the indicator.
    static battery_tracker_t my_battery = {
        .alpha = 0.05f,
        .filtered_voltage = 0.0f,
        .is_initialized = false
    };
    static battery_status_t batt_status = { .percent = -1 };
    static uint32_t battery_ticks_to_poll = 0;
    static uint8_t  battery_polls_done = 0;

    if (battery_ticks_to_poll == 0) {
        battery_status_t fresh;
        if (battery_poll(&my_battery, &fresh)) batt_status = fresh;
        update_battery_indicator(&batt_status);
        battery_ticks_to_poll = (battery_polls_done < 3) ? 20 : 100;   // 1 s, then every 5 s
        if (battery_polls_done < 255) battery_polls_done++;
    }
    battery_ticks_to_poll--;
    
    if (lbl_wifi) lv_label_set_text(lbl_wifi, get_wifi_connected_status() ? LV_SYMBOL_WIFI : "");

    // Camera tile: connection state, diagnostics, frame rendering.
    // (reassembly + JPEG decode live in camera_recv.c)
    if (is_camera_connected()) {
        if (lbl_cam_status && !lv_obj_has_flag(lbl_cam_status, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(lbl_cam_status, LV_OBJ_FLAG_HIDDEN);
            if (canvas) {
                lv_obj_remove_flag(canvas, LV_OBJ_FLAG_HIDDEN);
            }
        }
    } else {
        if (canvas && !lv_obj_has_flag(canvas, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(canvas, LV_OBJ_FLAG_HIDDEN);
            if (lbl_cam_status) {
                lv_label_set_text(lbl_cam_status, "Searching for Cam...");
                lv_obj_remove_flag(lbl_cam_status, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    if (lbl_cam_diag) {
        static int cam_diag_div = 0;
        static char cam_diag_last[384];
        if (++cam_diag_div >= 10) {                       // ~2x per second, only redraw on change
            cam_diag_div = 0;
            const char *d = camera_diag_text();
            if (strcmp(d, cam_diag_last) != 0) {
                strncpy(cam_diag_last, d, sizeof(cam_diag_last) - 1);
                cam_diag_last[sizeof(cam_diag_last) - 1] = '\0';
                lv_label_set_text(lbl_cam_diag, cam_diag_last);
            }
        }
    }

    if (canvas != NULL && new_frame_ready) {
        if (bsp_display_lock(100)) {
            if (camera_render_frame()) lv_obj_invalidate(canvas);
            bsp_display_unlock();
        }
    }

    ui_tick();
}

void build_ui(void) {
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (bus == NULL) {
        bsp_i2c_init();
        bus = bsp_i2c_get_handle();
    }

    if (bus != NULL) {
        axp2101_init_pmu(bus);
        init_pcf85063_rtc(bus);
    }

    init_hardware_button();

    lv_obj_t * scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_text_color(scr, lv_color_white(), 0);
    
    tv = lv_tileview_create(scr);
    lv_obj_set_size(tv, LCD_H_RES, LCD_V_RES);
    lv_obj_set_scrollbar_mode(tv, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(tv, lv_color_black(), 0);
    
    tile_clock = lv_tileview_add_tile(tv, 0, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
    lv_obj_set_style_bg_color(tile_clock, lv_color_black(), 0);
    
    tile_launcher = lv_tileview_add_tile(tv, 1, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
    lv_obj_set_style_bg_color(tile_launcher, lv_color_black(), 0);
    
    tile_settings = lv_tileview_add_tile(tv, 2, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
    lv_obj_set_style_bg_color(tile_settings, lv_color_black(), 0);

    tile_camera = lv_tileview_add_tile(tv, 3, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
    lv_obj_set_style_bg_color(tile_camera, lv_color_black(), 0);

    tile_tools = lv_tileview_add_tile(tv, 4, 0, LV_DIR_LEFT | LV_DIR_RIGHT);
    lv_obj_set_style_bg_color(tile_tools, lv_color_black(), 0);

    // --- CLOCK TILE ---
    label_clock_hours = lv_label_create(tile_clock);
    lv_obj_set_style_text_color(label_clock_hours, lv_color_make(0, 150, 255), 0);
    lv_obj_set_style_text_font(label_clock_hours, &arial_160, 0);
    lv_obj_align(label_clock_hours, LV_ALIGN_CENTER, 0, -110); 

    label_clock_minutes = lv_label_create(tile_clock);
    lv_obj_set_style_text_color(label_clock_minutes, lv_color_white(), 0);
    lv_obj_set_style_text_font(label_clock_minutes, &arial_160, 0);
    lv_obj_align(label_clock_minutes, LV_ALIGN_CENTER, 0, 110); 

    lv_obj_add_flag(tile_clock, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(tile_clock, tile_click_cb, LV_EVENT_CLICKED, NULL);

    // --- EEZ UI LAUNCHER INTERACTION ---
    create_screens();
    if (objects.main != NULL) {
        lv_obj_set_style_bg_opa(objects.main, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(objects.main, 0, LV_PART_MAIN);

        if (objects.app_settings_icon_2 != NULL) {
            lv_obj_set_style_bg_opa(objects.app_settings_icon_2, LV_OPA_TRANSP, LV_PART_MAIN);
            lv_obj_set_style_border_width(objects.app_settings_icon_2, 0, LV_PART_MAIN);
        }
        if (objects.obj0 != NULL) {
            lv_obj_set_style_bg_opa(objects.obj0, LV_OPA_TRANSP, LV_PART_MAIN);
            lv_obj_set_style_border_width(objects.obj0, 0, LV_PART_MAIN);
        }
        if (objects.obj0__app_settings_icon_1 != NULL) {
            lv_obj_set_style_bg_opa(objects.obj0__app_settings_icon_1, LV_OPA_TRANSP, LV_PART_MAIN);
            lv_obj_set_style_border_width(objects.obj0__app_settings_icon_1, 0, LV_PART_MAIN);
        }

        uint32_t child_cnt = lv_obj_get_child_count(objects.main);
        for (uint32_t i = 0; i < child_cnt; i++) {
            lv_obj_t * child = lv_obj_get_child(objects.main, 0);
            if (child != NULL) {
                lv_obj_set_parent(child, tile_launcher);
            }
        }
        
        if (objects.obj0__app_settings_icon_1 != NULL) {
            lv_obj_add_event_cb(objects.obj0__app_settings_icon_1, action_open_settings, LV_EVENT_CLICKED, NULL);
        }
        if (objects.app_settings_icon_2 != NULL) {
            lv_obj_add_event_cb(objects.app_settings_icon_2, action_open_clock, LV_EVENT_CLICKED, NULL);
        }
        if (objects.app_cam_icon != NULL) {
            lv_obj_add_event_cb(objects.app_cam_icon, action_camera, LV_EVENT_CLICKED, NULL);
        }
        if (objects.app_tools_icon != NULL) {
            lv_obj_add_event_cb(objects.app_tools_icon, action_tools, LV_EVENT_CLICKED, NULL);
        }

        lbl_wifi = lv_label_create(tile_launcher);
        lv_obj_set_style_text_color(lbl_wifi, lv_color_white(), 0);
        lv_obj_align(lbl_wifi, LV_ALIGN_TOP_MID, -40, 20);
    }

    // --- SETTINGS TILE ---
    lv_obj_add_flag(tile_settings, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(tile_settings, tile_click_cb, LV_EVENT_CLICKED, NULL);

    btn_wifi_toggle = lv_button_create(tile_settings);
    lv_obj_set_size(btn_wifi_toggle, 240, 60);
    lv_obj_align(btn_wifi_toggle, LV_ALIGN_CENTER, 0, -70);
    
    lbl_wifi_toggle = lv_label_create(btn_wifi_toggle);
    lv_obj_set_style_text_color(lbl_wifi_toggle, lv_color_white(), 0);
    lv_obj_center(lbl_wifi_toggle);
    
    update_wifi_toggle_button_ui();
    lv_obj_add_event_cb(btn_wifi_toggle, btn_wifi_toggle_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t * btn_ap = lv_button_create(tile_settings);
    lv_obj_set_size(btn_ap, 240, 60);
    lv_obj_set_style_bg_color(btn_ap, lv_color_make(50, 50, 50), 0);
    lv_obj_align(btn_ap, LV_ALIGN_CENTER, 0, 10);
    
    lv_obj_t * lbl_ap = lv_label_create(btn_ap);
    lv_label_set_text(lbl_ap, LV_SYMBOL_SETTINGS " Setup AP Mode");
    lv_obj_set_style_text_color(lbl_ap, lv_color_white(), 0);
    lv_obj_center(lbl_ap);
    lv_obj_add_event_cb(btn_ap, btn_ap_mode_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t * btn_back_settings = lv_button_create(tile_settings);
    lv_obj_set_size(btn_back_settings, 240, 60);
    lv_obj_set_style_bg_color(btn_back_settings, lv_color_make(100, 100, 100), 0);
    lv_obj_align(btn_back_settings, LV_ALIGN_CENTER, 0, 90);
    
    lv_obj_t * lbl_back_settings = lv_label_create(btn_back_settings);
    lv_label_set_text(lbl_back_settings, LV_SYMBOL_LEFT " Back");
    lv_obj_set_style_text_color(lbl_back_settings, lv_color_white(), 0);
    lv_obj_center(lbl_back_settings);
    lv_obj_add_event_cb(btn_back_settings, btn_back_settings_cb, LV_EVENT_CLICKED, NULL);

    // --- CAMERA TILE ---
    canvas = lv_canvas_create(tile_camera);
    if (canvas_buffer == NULL) {
        canvas_buffer = heap_caps_malloc(CAM_WIDTH * CAM_HEIGHT * 2, MALLOC_CAP_SPIRAM);
    }
    lv_canvas_set_buffer(canvas, canvas_buffer, CAM_WIDTH, CAM_HEIGHT, LV_COLOR_FORMAT_RGB565);
    lv_obj_align(canvas, LV_ALIGN_CENTER, 0, -40);

    lbl_cam_diag = lv_label_create(tile_camera);
    lv_obj_set_width(lbl_cam_diag, 380);
    lv_obj_set_style_text_font(lbl_cam_diag, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lbl_cam_diag, lv_color_make(170, 170, 170), 0);
    lv_obj_set_style_text_align(lbl_cam_diag, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(lbl_cam_diag, "");
    lv_obj_align(lbl_cam_diag, LV_ALIGN_BOTTOM_MID, 0, -80);

    lv_obj_t * btn_cam_mode = lv_button_create(tile_camera);
    lv_obj_set_size(btn_cam_mode, 200, 40);
    lv_obj_align(btn_cam_mode, LV_ALIGN_TOP_MID, 0, 42);
    lbl_cam_mode = lv_label_create(btn_cam_mode);
    lv_label_set_text_fmt(lbl_cam_mode, "Mode: %s", camera_transports_name(camera_get_transports()));
    lv_obj_center(lbl_cam_mode);
    lv_obj_add_event_cb(btn_cam_mode, btn_cam_mode_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t * btn_capture = lv_button_create(tile_camera);
    lv_obj_set_size(btn_capture, 120, 50);
    lv_obj_align(btn_capture, LV_ALIGN_BOTTOM_LEFT, 30, -20);
    lv_obj_t * lbl_capture = lv_label_create(btn_capture);
    lv_label_set_text(lbl_capture, LV_SYMBOL_SAVE " Save");
    lv_obj_center(lbl_capture);
    lv_obj_add_event_cb(btn_capture, btn_capture_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t * btn_back_camera = lv_button_create(tile_camera);
    lv_obj_set_size(btn_back_camera, 120, 50);
    lv_obj_align(btn_back_camera, LV_ALIGN_BOTTOM_RIGHT, -30, -20);
    lv_obj_t * lbl_back_camera = lv_label_create(btn_back_camera);
    lv_label_set_text(lbl_back_camera, LV_SYMBOL_LEFT " Exit");
    lv_obj_center(lbl_back_camera);
    lv_obj_add_event_cb(btn_back_camera, btn_back_camera_cb, LV_EVENT_CLICKED, NULL);

    // --- TOOLS (FILE EXPLORER) TILE ---
    lv_obj_t * btn_back_tools = lv_button_create(tile_tools);
    lv_obj_set_size(btn_back_tools, 120, 45);
    lv_obj_align(btn_back_tools, LV_ALIGN_BOTTOM_MID, 0, -5);
    lv_obj_t * lbl_back_tools = lv_label_create(btn_back_tools);
    lv_label_set_text(lbl_back_tools, LV_SYMBOL_LEFT " Close");
    lv_obj_center(lbl_back_tools);
    lv_obj_add_event_cb(btn_back_tools, btn_back_tools_cb, LV_EVENT_CLICKED, NULL);

    // Setup global touchpad indev event cb
    lv_indev_t * indev = lv_indev_get_next(NULL);
    if (indev) {
        lv_indev_add_event_cb(indev, indev_event_cb, LV_EVENT_CLICKED, NULL);
    }

    create_battery_indicator();

    lv_obj_set_tile(tv, tile_launcher, LV_ANIM_OFF);
    lv_timer_create(hardware_poll_timer_cb, 50, NULL);
}