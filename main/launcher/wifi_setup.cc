#include "launcher/wifi_setup.h"
#include "launcher/wifi_setup_qr.h"
#include "launcher/app_registry.h"
#include "apps/home/home_upload.h"
#include "apps/home/home_profile.h"
#include "wifi_manager.h"
#include "ssid_manager.h"
#include "bsp_display.h"
#include "bsp_battery.h"
#include "ui_pixel.h"
#include "app_fonts.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <atomic>

namespace {
std::atomic<bool> s_required{false};
std::atomic<bool> s_active{false};
std::atomic<bool> s_completing{false};
lv_obj_t *s_screen = nullptr;
lv_obj_t *s_status = nullptr;
lv_obj_t *s_qr = nullptr;
lv_obj_t *s_manual = nullptr;
lv_obj_t *s_join_hint = nullptr;
lv_obj_t *s_key_hint = nullptr;
ui_pixel_battery_t s_battery{};
uint32_t s_battery_tick;

lv_obj_t *line(lv_obj_t *parent, const char *text, int y, uint32_t color, const lv_font_t *font = &buddy_font_16) {
    auto *label = ui_pixel_label(parent, text, font, color);
    lv_obj_set_pos(label, 12, y);
    lv_obj_set_width(label, 216);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    return label;
}

void show_join_method(bool scan) {
    if (s_qr) lv_obj_set_flag(s_qr, LV_OBJ_FLAG_HIDDEN, !scan);
    lv_obj_set_flag(s_manual, LV_OBJ_FLAG_HIDDEN, scan);
    ui_pixel_label_set_text(s_join_hint, scan ? "用手机相机扫码连接热点" : "在手机上连接设备热点");
    ui_pixel_label_set_text(s_key_hint, !s_qr ? "" : scan ? "上下键查看热点密码" : "上下键返回二维码");
}
}

void wifi_setup_require_initial(void) { s_required = true; }
bool wifi_setup_can_leave(void) { return !home_upload_busy(); }
void wifi_setup_init(void) {}

void wifi_setup_start(void) {
    s_active = true;
    home_profile_init();
    if (SsidManager::GetInstance().GetSsidList().empty()) s_required = true;
    auto &wifi = WifiManager::GetInstance();
    std::string password;
    wifi.StartConfigAp(true, false, &password);
    const auto err = password.empty() ? ESP_ERR_INVALID_STATE : home_upload_start();
    const std::string ssid = wifi.GetApSsid();
    const std::string qr_payload = wifi_setup_qr_payload(ssid, password);
    bsp_lvgl_lock(-1);
    s_screen = lv_obj_create(nullptr);
    lv_obj_remove_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);
    ui_pixel_background(s_screen);
    auto *top=ui_pixel_top_bar(s_screen);
    auto *name=ui_pixel_label(top,s_required?"欢迎使用 AI Passport OS":"手机设置",&buddy_font_16,UI_TEXT);lv_obj_align(name,LV_ALIGN_LEFT_MID,12,0);
    s_battery=ui_pixel_battery_create(top,UI_STATUS_BATTERY_X,6,UI_TEXT,&lv_font_montserrat_14);
    ui_pixel_battery_set(&s_battery,bsp_battery_soc());s_battery_tick=lv_tick_get();
    s_join_hint = line(s_screen, "", 30, UI_TEXT);
    lv_obj_set_style_text_align(s_join_hint, LV_TEXT_ALIGN_CENTER, 0);
    s_manual = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_manual);
    lv_obj_remove_flag(s_manual, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(s_manual, 0, 53);
    lv_obj_set_size(s_manual, 240, 164);
    line(s_manual, "热点名称", 10, UI_TEXT_DIM);
    auto *ssid_label = line(s_manual, ssid.c_str(), 35, UI_ACCENT, &ui_font_20);
    lv_obj_set_pos(ssid_label, 8, 35);
    lv_obj_set_width(ssid_label, 224);
    line(s_manual, "热点密码", 85, UI_TEXT_DIM);
    line(s_manual, password.c_str(), 110, UI_ACCENT, &lv_font_montserrat_14);
    if (!qr_payload.empty()) {
        s_qr = lv_qrcode_create(s_screen);
        if (s_qr) {
            lv_qrcode_set_size(s_qr, 148);
            lv_qrcode_set_dark_color(s_qr, lv_color_hex(0x000000));
            lv_qrcode_set_light_color(s_qr, lv_color_hex(0xffffff));
            lv_qrcode_set_quiet_zone(s_qr, true);
            // Extend LVGL's white margin to at least four modules on dark themes.
            lv_obj_set_style_outline_width(s_qr, 8, 0);
            lv_obj_set_style_outline_color(s_qr, lv_color_hex(0xffffff), 0);
            lv_obj_set_style_outline_opa(s_qr, LV_OPA_COVER, 0);
            lv_obj_set_style_outline_pad(s_qr, 0, 0);
            lv_obj_set_pos(s_qr, 46, 61);
            if (lv_qrcode_update(s_qr, qr_payload.data(), qr_payload.size()) != LV_RESULT_OK) {
                lv_obj_delete(s_qr);
                s_qr = nullptr;
            }
        }
    }
    auto *url = line(s_screen, "连接后打开 192.168.4.1", 219, UI_ACCENT);
    lv_obj_set_style_text_align(url, LV_TEXT_ALIGN_CENTER, 0);
    s_status=line(s_screen,err==ESP_OK?"提示无互联网时选保留":"服务未启动，确定重试",246,UI_TEXT_DIM);
    lv_obj_set_height(s_status,22);lv_label_set_long_mode(s_status,LV_LABEL_LONG_DOT);
    s_key_hint = ui_pixel_footer(s_screen,"",s_required?"长按确定跳过配网":"长按确定返回首页",&buddy_font_16);
    show_join_method(s_qr != nullptr);
    lv_screen_load(s_screen);
    bsp_lvgl_unlock();
    app_registry_keep_awake();
}

void wifi_setup_stop(void) {
    s_active = false;
    home_upload_stop();
    WifiManager::GetInstance().StopConfigAp();
    if (!SsidManager::GetInstance().GetSsidList().empty()) WifiManager::GetInstance().StartStation();
    bsp_lvgl_lock(-1);
    if (s_screen) lv_obj_delete(s_screen);
    s_screen = s_status = nullptr;
    s_qr = s_manual = s_join_hint = s_key_hint = nullptr;
    bsp_lvgl_unlock();
}

void wifi_setup_on_key(uint8_t btn, app_btn_event_t event, uint16_t) {
    if ((btn == BSP_BTN_UP || btn == BSP_BTN_DOWN) && event == BTN_EVT_CLICK) {
        bsp_lvgl_lock(-1);
        if (s_qr) show_join_method(lv_obj_has_flag(s_qr, LV_OBJ_FLAG_HIDDEN));
        bsp_lvgl_unlock();
        return;
    }
    if (btn == BSP_BTN_OK && event == BTN_EVT_CLICK && !home_upload_active()) {
        const auto err = home_upload_start();
        bsp_lvgl_lock(-1);
        ui_pixel_label_set_text(s_status, err == ESP_OK ? "请在手机浏览器刷新页面" : "启动失败，请重启设备");
        bsp_lvgl_unlock();
    }
}

void wifi_setup_tick(void) {
    if (!s_active.load()) return;
    app_registry_keep_awake();
    if (home_upload_finished()) {
        // Home's JPEG decoder needs >4 KB stack; never switch from sys_mon's 2560 B stack.
        if (!s_completing.exchange(true)) {
            if (xTaskCreate([](void *) {
                s_required = false;
                app_registry_complete_setup();
                s_completing = false;
                vTaskDelete(nullptr);
            }, "setup_done", 8192, nullptr, 4, nullptr) != pdPASS) s_completing = false;
        }
        return;
    }
    if (bsp_lvgl_lock(50)) {
        if(s_screen&&lv_tick_get()-s_battery_tick>=5000){ui_pixel_battery_set(&s_battery,bsp_battery_soc());s_battery_tick=lv_tick_get();}
        if (s_status) ui_pixel_label_set_text(s_status, home_upload_busy() ? "正在连接，请保持热点" :
                    home_upload_network_verified() ? "联网成功，手机继续设置" :
                    home_upload_active() ? "提示无互联网时选保留" : "服务未启动，确定重试");
        bsp_lvgl_unlock();
    }
}

const passport_app_t g_wifi_app = {
    .id = APP_ID_WIFI, .name = "手机设置", .en_name = "PHONE SETUP",
    .desc = "配网、资料与名片", .tag = "SYSTEM", .theme_color = 0x181B1C,
    .init = wifi_setup_init, .start = wifi_setup_start,
    .stop = wifi_setup_stop, .on_key = wifi_setup_on_key,
};
