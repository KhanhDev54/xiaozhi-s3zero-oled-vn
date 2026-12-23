#include "idle_screen.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <algorithm>
#include <cstdio>
#include <initializer_list>
#include <ctime>
#include <string>
#include <vector>

#include "alarm_manager.h"
#include "application.h"
#include "display.h"
#include "info_services.h"
#include "lunar_calendar.h"
#include "settings.h"

#define TAG "IdleScreen"

LV_FONT_DECLARE(lv_font_montserrat_32);

static const int kShowAfterIdleSeconds = 5;
static const int kLineRotateSeconds = 5;
static const int kIconX = 102;
static const int kIconY = 6;
static const int kBarsHeight = 42;
static const int kBarPitch = 8;  // 16 bands x 8 px = the full 128 px
static const int kBarWidth = 6;
static const int kBarsPeriodMs = 100;

enum IconKind { kIconNone = -1, kIconSun, kIconMoon, kIconPartly, kIconCloud, kIconRain, kIconStorm, kIconFog };

static int IconFor(int code, bool is_day) {
    if (code < 0) return kIconNone;
    if (code <= 1) return is_day ? kIconSun : kIconMoon;
    if (code == 2) return kIconPartly;
    if (code == 3) return kIconCloud;
    if (code == 45 || code == 48) return kIconFog;
    if (code >= 95) return kIconStorm;
    return kIconRain;  // drizzle, rain, showers, snow
}

void IdleScreen::Start(Display* display, esp_lcd_panel_io_handle_t panel_io) {
    display_ = display;
    panel_io_ = panel_io;
    Settings s("idle", false);
    night_on_ = s.GetInt("night_on", 1) != 0;
    night_start_ = s.GetInt("night_start", 22);
    night_end_ = s.GetInt("night_end", 6);
    xTaskCreate(TaskEntry, "idle_screen", 6144, this, 2, nullptr);
}

void IdleScreen::Bump(int seconds) {
    bump_until_us_ = esp_timer_get_time() + (int64_t)seconds * 1000000;
}

void IdleScreen::TaskEntry(void* arg) {
    auto* self = static_cast<IdleScreen*>(arg);
    // Let the application finish booting (SetupUI, assets/fonts) before drawing
    vTaskDelay(pdMS_TO_TICKS(8000));
    while (true) {
        self->Tick();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static lv_obj_t* MakeLine(lv_obj_t* parent) {
    lv_obj_t* l = lv_line_create(parent);
    lv_obj_set_pos(l, 0, 0);
    lv_obj_set_style_line_width(l, 2, 0);
    lv_obj_set_style_line_color(l, lv_color_black(), 0);
    lv_obj_set_style_line_rounded(l, true, 0);
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    return l;
}

static lv_obj_t* MakeShape(lv_obj_t* parent, bool circle) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_style_bg_color(o, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    if (circle) lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    return o;
}

void IdleScreen::Create() {
    auto* parent = lv_layer_top();
    lv_obj_t* c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_size(c, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_bg_color(c, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* t = lv_label_create(c);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(t, lv_color_black(), 0);
    lv_label_set_text(t, "--:--");
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 4);

    lv_obj_t* l = lv_label_create(c);
    lv_obj_set_style_text_color(l, lv_color_black(), 0);
    lv_obj_set_width(l, LV_HOR_RES);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(l, "");
    lv_obj_align(l, LV_ALIGN_BOTTOM_MID, 0, -4);

    // Weather icon area (24x24), shapes are configured in DrawIcon()
    icon_ = lv_obj_create(c);
    lv_obj_remove_style_all(icon_);
    lv_obj_set_size(icon_, 24, 24);
    lv_obj_set_pos(icon_, kIconX, kIconY);
    lv_obj_clear_flag(icon_, LV_OBJ_FLAG_SCROLLABLE);
    for (auto& d : dots_) d = MakeShape(icon_, true);
    block_ = MakeShape(icon_, false);
    bump_ = MakeShape(icon_, true);
    for (int i = 0; i < 4; i++) {
        inner_[i] = MakeShape(icon_, i < 3);
        lv_obj_set_style_bg_color(inner_[i], lv_color_white(), 0);  // unlit
    }
    for (auto& ln : lines_) ln = MakeLine(icon_);
    lv_obj_add_flag(icon_, LV_OBJ_FLAG_HIDDEN);

    bars_ = lv_obj_create(c);
    lv_obj_remove_style_all(bars_);
    lv_obj_set_size(bars_, LV_HOR_RES, kBarsHeight);
    lv_obj_set_pos(bars_, 0, 2);
    lv_obj_clear_flag(bars_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(bars_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(
        bars_, [](lv_event_t* e) { static_cast<IdleScreen*>(lv_event_get_user_data(e))->DrawBars(e); },
        LV_EVENT_DRAW_MAIN, this);
    bars_timer_ = lv_timer_create(
        [](lv_timer_t* timer) { static_cast<IdleScreen*>(lv_timer_get_user_data(timer))->AnimateBars(); },
        kBarsPeriodMs, this);
    lv_timer_pause(bars_timer_);

    container_ = c;
    time_label_ = t;
    line_label_ = l;
}

// Swap the clock and weather icon for the spectrum bars, and back
void IdleScreen::SetPlaying(bool playing) {
    if (playing == playing_) return;
    playing_ = playing;
    playing_ticks_ = 0;
    if (playing) {
        std::fill(std::begin(bar_), std::end(bar_), 0);
        std::fill(std::begin(cap_), std::end(cap_), 0);
        lv_obj_add_flag(time_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(icon_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(bars_, LV_OBJ_FLAG_HIDDEN);
        lv_timer_resume(bars_timer_);
    } else {
        lv_timer_pause(bars_timer_);
        lv_obj_add_flag(bars_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(time_label_, LV_OBJ_FLAG_HIDDEN);
        icon_kind_ = -2;  // DrawIcon() shows the icon again
    }
}

// LVGL timer: bars jump up with the sound and sink slowly, markers hang for a moment
void IdleScreen::AnimateBars() {
    uint8_t levels[RadioPlayer::kBands];
    RadioPlayer::GetInstance().GetSpectrum(levels);
    bool dirty = false;
    for (int i = 0; i < RadioPlayer::kBands; i++) {
        int target = levels[i] * (kBarsHeight - 3) / 100;
        int bar = std::max(target, bar_[i] - 4);
        int cap = cap_[i];
        if (bar >= cap) {
            cap = bar;
            cap_hold_[i] = 5;
        } else if (cap_hold_[i] > 0) {
            cap_hold_[i]--;
        } else {
            cap = std::max(bar, cap - 2);
        }
        dirty = dirty || bar != bar_[i] || cap != cap_[i];
        bar_[i] = bar;
        cap_[i] = cap;
    }
    if (dirty) lv_obj_invalidate(bars_);
}

void IdleScreen::DrawBars(lv_event_t* e) {
    lv_layer_t* layer = lv_event_get_layer(e);
    lv_area_t box;
    lv_obj_get_coords(bars_, &box);
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = lv_color_black();  // lit pixels
    dsc.bg_opa = LV_OPA_COVER;
    for (int i = 0; i < RadioPlayer::kBands; i++) {
        lv_area_t a;
        a.x1 = box.x1 + i * kBarPitch + (kBarPitch - kBarWidth) / 2;
        a.x2 = a.x1 + kBarWidth - 1;
        a.y2 = box.y2;
        a.y1 = box.y2 - bar_[i];  // at least one row, so silence shows a dotted base line
        lv_draw_rect(layer, &dsc, &a);
        if (cap_[i] > bar_[i] + 1) {
            a.y1 = a.y2 = box.y2 - cap_[i] - 1;
            lv_draw_rect(layer, &dsc, &a);
        }
    }
}

void IdleScreen::SetLine(const std::string& text) {
    // Setting the same text again would restart the scrolling
    if (text != lv_label_get_text(line_label_)) lv_label_set_text(line_label_, text.c_str());
}

void IdleScreen::DrawIcon(int code, bool is_day) {
    int kind = IconFor(code, is_day);
    if (kind == icon_kind_) return;
    icon_kind_ = kind;

    for (auto* d : dots_) lv_obj_add_flag(d, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(block_, LV_OBJ_FLAG_HIDDEN);
    for (auto* o : inner_) lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(bump_, LV_OBJ_FLAG_HIDDEN);
    for (auto* ln : lines_) lv_obj_add_flag(ln, LV_OBJ_FLAG_HIDDEN);

    auto circle = [](lv_obj_t* o, int x, int y, int size, bool black) {
        lv_obj_set_pos(o, x, y);
        lv_obj_set_size(o, size, size);
        lv_obj_set_style_bg_color(o, black ? lv_color_white() : lv_color_black(), 0);
        lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(o);
    };
    int nl = 0;
    auto line = [this, &nl](std::initializer_list<lv_point_precise_t> pts) {
        if (nl >= 4) return;
        int n = 0;
        for (auto& p : pts) {
            if (n < 3) line_pts_[nl][n++] = p;
        }
        lv_line_set_points(lines_[nl], line_pts_[nl], n);
        lv_obj_remove_flag(lines_[nl], LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(lines_[nl]);
        nl++;
    };
    // Outlined cloud (2 px stroke): lit silhouette, then the same shapes inset by 2 px
    // in the unlit colour on top. A filled cloud reads as a blob on a 128x64 OLED.
    auto rect = [](lv_obj_t* o, int x, int y, int w, int h) {
        lv_obj_set_pos(o, x, y);
        lv_obj_set_size(o, w, h);
        lv_obj_set_style_radius(o, 3, 0);
        lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(o);
    };
    auto cloud = [&](int dy) {
        // Three puffs (small left, big middle, small right) on a flat rounded base
        circle(dots_[0], 0, 10 + dy, 10, false);
        circle(dots_[1], 5, 3 + dy, 13, false);
        circle(bump_, 13, 8 + dy, 10, false);
        rect(block_, 3, 13 + dy, 18, 7);
        circle(inner_[0], 2, 12 + dy, 6, true);
        circle(inner_[1], 7, 5 + dy, 9, true);
        circle(inner_[2], 15, 10 + dy, 6, true);
        rect(inner_[3], 5, 13 + dy, 14, 5);
    };

    switch (kind) {
        case kIconSun:
            circle(dots_[0], 7, 7, 10, false);
            line({{12, 0}, {12, 3}});
            line({{12, 21}, {12, 24}});
            line({{0, 12}, {3, 12}});
            line({{21, 12}, {24, 12}});
            break;
        case kIconMoon:
            circle(dots_[0], 4, 4, 16, false);
            circle(dots_[1], 9, 1, 15, true);  // carve the crescent
            break;
        case kIconPartly:
            circle(dots_[2], 12, 1, 10, false);  // sun behind
            line({{21, 2}, {23, 0}});
            cloud(3);
            break;
        case kIconCloud:
            cloud(2);
            break;
        case kIconRain:
            cloud(-2);
            line({{7, 19}, {5, 23}});
            line({{13, 19}, {11, 23}});
            line({{19, 19}, {17, 23}});
            break;
        case kIconStorm:
            cloud(-2);
            line({{14, 17}, {10, 21}, {15, 21}});
            line({{15, 21}, {11, 24}});
            break;
        case kIconFog:
            line({{2, 7}, {22, 7}});
            line({{2, 12}, {22, 12}});
            line({{2, 17}, {22, 17}});
            break;
        default:
            break;
    }
    if (kind == kIconNone) {
        lv_obj_add_flag(icon_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_align(time_label_, LV_ALIGN_TOP_MID, 0, 4);
    } else {
        lv_obj_remove_flag(icon_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_align(time_label_, LV_ALIGN_TOP_LEFT, 2, 4);
    }
}

// SSD1306 contrast: moderate by day, very low during the night window (default 22:00-06:00)
void IdleScreen::UpdateContrast(int hour) {
    if (panel_io_ == nullptr) return;
    bool night = false;
    if (night_on_) {
        night = night_start_ <= night_end_ ? (hour >= night_start_ && hour < night_end_)
                                           : (hour >= night_start_ || hour < night_end_);
    }
    // Moderate brightness by day (saves power, OLED lasts longer), very dim at night
    int want = night ? 0x04 : 0x30;
    if (want == contrast_) return;
    uint8_t v = (uint8_t)want;
    if (esp_lcd_panel_io_tx_param(panel_io_, 0x81, &v, 1) == ESP_OK) {
        contrast_ = want;
        ESP_LOGI(TAG, "OLED contrast -> 0x%02X", want);
    }
}

std::string IdleScreen::LunarCountdown(int day, int month, int year) {
    auto today = lunar::SolarToLunar(day, month, year);
    if (today.day == 15) return "Hôm nay là Rằm";
    if (today.day == 1) return "Hôm nay mùng 1";
    struct tm base = {};
    base.tm_mday = day;
    base.tm_mon = month - 1;
    base.tm_year = year - 1900;
    base.tm_hour = 12;
    for (int i = 1; i <= 31; i++) {
        struct tm t = base;
        t.tm_mday += i;
        mktime(&t);
        auto ld = lunar::SolarToLunar(t.tm_mday, t.tm_mon + 1, t.tm_year + 1900);
        if (ld.day == 15 || ld.day == 1) {
            const char* what = ld.day == 15 ? "Rằm" : "mùng 1";
            if (i == 1) return std::string("Mai là ") + what;
            return "Còn " + std::to_string(i) + " ngày tới " + what;
        }
    }
    return "";
}

void IdleScreen::SetVisible(bool visible) {
    if (visible == visible_ || container_ == nullptr) return;
    if (visible) {
        lv_obj_remove_flag(container_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(container_);
    } else {
        lv_obj_add_flag(container_, LV_OBJ_FLAG_HIDDEN);
    }
    visible_ = visible;
}

void IdleScreen::Tick() {
    tick_++;
    auto& app = Application::GetInstance();
    bool idle = app.GetDeviceState() == kDeviceStateIdle && !AlarmManager::GetInstance().IsRinging();
    idle_seconds_ = idle ? idle_seconds_ + 1 : 0;

    // Weather in the background: retry every minute until the first success,
    // then refresh every 30 minutes (only while idle)
    if (idle) {
        bool have = InfoServices::GetInstance().GetWeather().valid;
        if ((!have && tick_ % 60 == 5) || (have && tick_ % 1800 == 0)) {
            InfoServices::GetInstance().RefreshWeather(1800);
        }
    }

    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    bool time_ok = tmv.tm_year + 1900 >= 2024;
    bool want = time_ok && idle_seconds_ >= kShowAfterIdleSeconds && esp_timer_get_time() >= bump_until_us_;

    // Lunar countdown, recomputed once a day (outside the display lock)
    if (time_ok && tmv.tm_mday != countdown_day_) {
        countdown_day_ = tmv.tm_mday;
        countdown_cache_ = LunarCountdown(tmv.tm_mday, tmv.tm_mon + 1, tmv.tm_year + 1900);
    }

    if (display_ == nullptr) return;
    DisplayLockGuard lock(display_);
    if (container_ == nullptr) {
        Create();
    }
    if (time_ok) UpdateContrast(tmv.tm_hour);
    if (!want) {
        SetPlaying(false);
        SetVisible(false);
        return;
    }

    char hhmm[32];
    snprintf(hhmm, sizeof(hhmm), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
    lv_label_set_text(time_label_, hhmm);

    // Use the theme's text font (supports Vietnamese once assets are loaded)
    lv_obj_set_style_text_font(line_label_, lv_obj_get_style_text_font(lv_screen_active(), LV_PART_MAIN), 0);

    auto& radio = RadioPlayer::GetInstance();
    const std::string title = (radio.IsPodcast() ? "Podcast: " : "Radio: ") + radio.CurrentName();
    SetPlaying(radio.IsPlaying() && radio.IsAudible());
    if (playing_) {
        // The title (long ones need time to scroll), then the time for a few seconds
        if (playing_ticks_++ % 20 < 15) {
            SetLine(title);
        } else {
            int left = radio.SleepMinutesLeft();
            SetLine(left > 0 ? std::string(hhmm) + " · Tắt sau " + std::to_string(left) + "p" : std::string(hhmm));
        }
        SetVisible(true);
        return;
    }

    WeatherNow w = InfoServices::GetInstance().GetWeather();
    DrawIcon(w.valid ? w.code : -1, w.is_day);

    std::vector<std::string> lines;
    if (radio.IsPlaying()) lines.push_back(title);
    {
        static const char* wd[] = {"CN", "T2", "T3", "T4", "T5", "T6", "T7"};
        char date[48];
        snprintf(date, sizeof(date), "%s %02d/%02d", wd[tmv.tm_wday % 7], tmv.tm_mday, tmv.tm_mon + 1);
        auto ld = lunar::SolarToLunar(tmv.tm_mday, tmv.tm_mon + 1, tmv.tm_year + 1900);
        char lunar_buf[48];
        snprintf(lunar_buf, sizeof(lunar_buf), "%d/%d%s ÂL", ld.day, ld.month, ld.leap ? "N" : "");
        lines.push_back(std::string(date) + " · " + lunar_buf);
    }
    if (w.valid) {
        std::string t = std::to_string(w.temp) + "° " + w.desc;
        if (w.aqi >= 0) t += " · AQI " + std::to_string(w.aqi);
        lines.push_back(t);
    }
    if (!countdown_cache_.empty()) lines.push_back(countdown_cache_);

    SetLine(lines[(tick_ / kLineRotateSeconds) % lines.size()]);
    SetVisible(true);
}
