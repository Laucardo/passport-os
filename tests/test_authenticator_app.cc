#include "pomodoro_platform.h"
#include <cstring>
static bool timer_paused;
inline void lv_timer_pause(lv_timer_t *) { timer_paused = true; }
inline void lv_timer_resume(lv_timer_t *) { timer_paused = false; }
inline const lv_font_t ui_digits_32{};

#include "../main/apps/authenticator/app_authenticator.cc"

static size_t entries;
static unsigned calculations;
static bool synced, can_read = true, can_list = true;
static passport_app_id_t destination;
bool app_registry_screen_is_on() { return mock_awake; }
void app_registry_switch_to(passport_app_id_t id) { assert(!mock_locks); destination = id; }
bool home_clock_valid() { return synced; }
bool authenticator_count(size_t &out) { out = entries; return can_list; }
bool authenticator_name(size_t i, char *out, size_t cap) {
    assert(i < entries);
    std::snprintf(out, cap, "Account %zu", i);
    return true;
}
bool authenticator_code(size_t i, uint64_t now, char out[7]) {
    assert(i == selected);
    ++calculations;
    std::snprintf(out, 7, "%06u", static_cast<unsigned>(now / 30 % 1000000));
    return can_read;
}
static void press(uint8_t button) { key(button, BTN_EVT_CLICK, 0); }

int main() {
    start();
    assert(timer_paused && rows[0]->text.find("手机") != std::string::npos);
    press(BSP_BTN_OK);
    assert(destination == APP_ID_WIFI);
    stop();
    entries = 5;
    can_list = false;
    start();
    assert(!list_available && heading->text == "账号列表读取失败");
    can_list = true;
    press(BSP_BTN_OK);
    assert(list_available && !showing_code);
    press(BSP_BTN_UP);
    assert(selected == entries);
    press(BSP_BTN_UP);
    assert(selected == 4 && rows[0]->text.find("Account 4") != std::string::npos);
    press(BSP_BTN_OK);
    assert(!timer_paused && showing_code && digits->text.empty() && !calculations);
    synced = true;
    refresh_code(59);
    assert(digits->text == "000 001" && status->text == "1 秒后更新");
    refresh_code(59);
    assert(calculations == 1);
    refresh_code(60);
    assert(digits->text == "000 002" && status->text == "30 秒后更新");
    can_read = false;
    refresh_code(90);
    assert(digits->text.empty());
    can_read = true;
    refresh_code(90);
    assert(digits->text == "000 003");
    synced = false;
    refresh_code(90);
    assert(digits->text.empty());
    g_authenticator_app.on_screen_off();
    assert(!showing_code && digits->text.empty() && timer_paused);
    assert(!back());
    press(BSP_BTN_OK);
    assert(back() && !showing_code);
    stop();
    assert(!mock_objects && !mock_timers && !mock_locks);
}
