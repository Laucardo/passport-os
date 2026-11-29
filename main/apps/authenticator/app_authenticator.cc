#include "apps/app_base.h"
#include "apps/authenticator/authenticator_store.h"
#include "apps/home/home_clock.h"
#include "launcher/app_registry.h"
#include "app_fonts.h"
#include "bsp_display.h"
#include "ui_pixel.h"
#include <cstdio>
#include <ctime>

namespace {
constexpr size_t kPageRows = 4;
lv_obj_t *screen;
lv_obj_t *heading;
lv_obj_t *rows[kPageRows];
lv_obj_t *digits;
lv_obj_t *status;
lv_obj_t *action;
lv_timer_t *timer;
size_t count;
size_t selected;
bool list_available;
bool showing_code;
int64_t displayed_period = -1;

lv_obj_t *label(int y, const lv_font_t *font, uint32_t color) {
    auto *object = ui_pixel_label(screen, "", font, color);
    lv_obj_set_pos(object, 14, y);
    lv_obj_set_width(object, 212);
    lv_label_set_long_mode(object, LV_LABEL_LONG_DOT);
    return object;
}

void show_accounts() {
    showing_code = false;
    if (timer) lv_timer_pause(timer);
    displayed_period = -1;
    ui_pixel_label_set_text(digits, "");
    ui_pixel_label_set_text(status, "");
    if (!list_available) {
        ui_pixel_label_set_text(heading, "账号列表读取失败");
        for (auto *row : rows) lv_obj_set_flag(row, LV_OBJ_FLAG_HIDDEN, true);
        ui_pixel_label_set_text(action, "确定重试");
        return;
    }
    ui_pixel_label_set_text(heading, count ? "选择账号" : "还没有账号");
    ui_pixel_label_set_text(action, count ? "上下选择 · 确定打开" : "确定打开手机设置");
    const size_t first = selected / kPageRows * kPageRows;
    for (size_t row = 0; row < kPageRows; ++row) {
        const size_t index = first + row;
        auto *widget = rows[row];
        lv_obj_set_flag(widget, LV_OBJ_FLAG_HIDDEN, index > count);
        if (index > count) continue;
        char name[kAuthenticatorNameBytes + 1]{};
        const char *text = "用手机添加账号";
        if (index < count)
            text = authenticator_name(index, name, sizeof(name)) ? name : "账号读取失败";
        char line[80];
        std::snprintf(line, sizeof(line), "%s  %s", index == selected ? ">" : " ", text);
        ui_pixel_label_set_text(widget, line);
        ui_pixel_text_color(widget, index == selected ? UI_ACCENT : UI_TEXT);
    }
}

void load_accounts() {
    selected = 0;
    list_available = authenticator_count(count);
    show_accounts();
}

void refresh_code(time_t now) {
    if (!home_clock_valid() || now <= 0) {
        displayed_period = -1;
        ui_pixel_label_set_text(digits, "");
        ui_pixel_label_set_text(status, "请回首页联网校时");
        return;
    }
    const int64_t period = now / 30;
    if (displayed_period != period) {
        char code[7]{};
        if (!authenticator_code(selected, now, code)) {
            displayed_period = -1;
            ui_pixel_label_set_text(digits, "");
            ui_pixel_label_set_text(status, "账号读取失败");
            return;
        }
        char grouped[8];
        std::snprintf(grouped, sizeof(grouped), "%.3s %.3s", code, code + 3);
        ui_pixel_label_set_text(digits, grouped);
        displayed_period = period;
    }
    char remaining[32];
    std::snprintf(remaining, sizeof(remaining), "%d 秒后更新", 30 - static_cast<int>(now % 30));
    ui_pixel_label_set_text(status, remaining);
}

void show_code() {
    showing_code = true;
    displayed_period = -1;
    for (auto *row : rows) lv_obj_set_flag(row, LV_OBJ_FLAG_HIDDEN, true);
    char name[kAuthenticatorNameBytes + 1]{};
    ui_pixel_label_set_text(heading, authenticator_name(selected, name, sizeof(name)) ? name : "验证码");
    ui_pixel_label_set_text(action, "确定返回账号列表");
    refresh_code(std::time(nullptr));
    if (timer) lv_timer_resume(timer);
}

void tick(lv_timer_t *) {
    if (showing_code && app_registry_screen_is_on()) refresh_code(std::time(nullptr));
}

void start() {
    if (!bsp_lvgl_lock(-1)) return;
    screen = lv_obj_create(nullptr);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    ui_pixel_background(screen);
    auto *top = ui_pixel_top_bar(screen);
    auto *title = ui_pixel_label(top, "验证器", &buddy_font_16, UI_TEXT);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 16, 0);
    heading = label(55, &buddy_font_16, UI_TEXT_DIM);
    for (size_t i = 0; i < kPageRows; ++i)
        rows[i] = label(95 + 35 * i, &buddy_font_16, UI_TEXT);
    digits = label(115, &ui_digits_32, UI_TEXT);
    status = label(173, &buddy_font_16, UI_ACCENT);
    lv_obj_set_style_text_align(digits, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_align(status, LV_TEXT_ALIGN_CENTER, 0);
    action = ui_pixel_footer(screen, "", "长按确定返回", &buddy_font_16);
    timer = lv_timer_create(tick, 250, nullptr);
    load_accounts();
    lv_screen_load(screen);
    bsp_lvgl_unlock();
}

void stop() {
    if (!bsp_lvgl_lock(-1)) return;
    if (timer) lv_timer_delete(timer);
    if (screen) lv_obj_delete(screen);
    timer = nullptr;
    screen = nullptr;
    showing_code = false;
    bsp_lvgl_unlock();
}

void key(uint8_t btn, app_btn_event_t event, uint16_t) {
    if (event != BTN_EVT_CLICK || !bsp_lvgl_lock(-1)) return;
    bool open_setup = false;
    if (screen) {
        if (btn == BSP_BTN_OK) {
            if (!list_available) load_accounts();
            else if (showing_code) show_accounts();
            else if (selected == count) open_setup = true;
            else show_code();
        } else if (!showing_code && (btn == BSP_BTN_UP || btn == BSP_BTN_DOWN)) {
            const size_t choices = count + 1;
            selected = (selected + (btn == BSP_BTN_DOWN ? 1 : count)) % choices;
            show_accounts();
        }
    }
    bsp_lvgl_unlock();
    if (open_setup) app_registry_switch_to(APP_ID_WIFI);
}

bool back() {
    if (!bsp_lvgl_lock(-1)) return false;
    const bool handled = screen && showing_code;
    if (handled) show_accounts();
    bsp_lvgl_unlock();
    return handled;
}

void conceal() {
    if (screen && showing_code) show_accounts();
}
} // namespace

extern const passport_app_t g_authenticator_app = {
    .id = APP_ID_AUTHENTICATOR,
    .name = "验证器",
    .en_name = "AUTHENTICATOR",
    .desc = "手机添加账号\n查看六位验证码",
    .tag = "TOTP",
    .theme_color = 0x73C6AB,
    .init = nullptr,
    .start = start,
    .stop = stop,
    .on_key = key,
    .on_back = back,
    .on_screen_off = conceal,
};
