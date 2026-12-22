// Beebo's full-screen animated eyes for the Waveshare ESP32-S3-Touch-LCD-1.83.
//
// Replaces the small emoji with two big glowing eyes that blink, glance around
// and change shape for each emotion the AI (or Beebo's own code) asks for.
// Status bar and subtitles from the stock UI are kept on top.

#ifndef BEEBO_EYES_H_
#define BEEBO_EYES_H_

#include <cmath>
#include <cstring>

#include <esp_random.h>
#include <lvgl.h>

#include "application.h"
#include "display/lcd_display.h"
#include "lvgl_theme.h"
#include "settings.h"

namespace beebo {

class EyesDisplay : public SpiLcdDisplay {
public:
    EyesDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                bool swap_xy)
        : SpiLcdDisplay(panel_io, panel, width, height, offset_x, offset_y, mirror_x, mirror_y,
                        swap_xy) {
        // Glowing eyes look best on black: use (and remember) the dark theme.
        Settings settings("display", true);
        settings.SetString("theme", "dark");
        if (auto* dark = LvglThemeManager::GetInstance().GetTheme("dark")) {
            current_theme_ = dark;
        }
    }

    void SetupUI() override {
        SpiLcdDisplay::SetupUI();
        DisplayLockGuard lock(this);

        auto screen = lv_screen_active();
        lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
        if (container_) lv_obj_set_style_bg_color(container_, lv_color_black(), 0);
        if (emoji_box_) lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);

        root_ = lv_obj_create(screen);
        lv_obj_set_size(root_, width_, height_);
        lv_obj_set_pos(root_, 0, 0);
        lv_obj_set_style_bg_color(root_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(root_, 0, 0);
        lv_obj_set_style_radius(root_, 0, 0);
        lv_obj_set_style_pad_all(root_, 0, 0);
        lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(root_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_move_to_index(root_, 1);  // above the background, below bars/subtitles

        for (int i = 0; i < 2; i++) {
            Eye& e = eyes_[i];
            e.obj = MakeBox(root_, kCyan);
            lv_obj_add_flag(e.obj, LV_OBJ_FLAG_OVERFLOW_VISIBLE);

            e.lid = MakeBox(e.obj, lv_color_black());   // top eyelid (sad / angry)
            e.smile = MakeBox(e.obj, lv_color_black()); // bottom cut-out (happy "^")
            lv_obj_set_style_radius(e.smile, LV_RADIUS_CIRCLE, 0);
            e.shine = MakeBox(e.obj, lv_color_white());
            lv_obj_set_style_radius(e.shine, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(e.shine, LV_OPA_80, 0);

            e.cur = {kEyeW, kEyeH};
            e.tgt = e.cur;
        }

        zzz_ = lv_label_create(root_);
        lv_label_set_text(zzz_, "z Z");
        lv_obj_set_style_text_color(zzz_, kCyan, 0);
        lv_obj_align(zzz_, LV_ALIGN_TOP_RIGHT, -22, 54);
        lv_obj_add_flag(zzz_, LV_OBJ_FLAG_HIDDEN);

        ApplyExpression("neutral");
        Layout();
        next_blink_ms_ = lv_tick_get() + 1500;
        next_glance_ms_ = lv_tick_get() + 4000;
        lv_timer_create(&EyesDisplay::OnFrame, 50, this);
    }

    bool SetEmotion(const char* emotion) override {
        if (root_ == nullptr || emotion == nullptr) return false;
        DisplayLockGuard lock(this);
        ApplyExpression(emotion);
        return true;
    }

private:
    struct Size {
        float w, h;
    };
    struct Eye {
        lv_obj_t* obj = nullptr;
        lv_obj_t* lid = nullptr;
        lv_obj_t* smile = nullptr;
        lv_obj_t* shine = nullptr;
        Size cur{0, 0};
        Size tgt{0, 0};
        int lid_angle = 0;  // tenths of a degree, 0 = no lid
        bool smile_on = false;
        bool closed = false;  // forced shut (wink / sleepy)
        // Last values pushed to LVGL; only changes are sent, so a still face costs nothing.
        int lx = -1, ly = -1, lw = -1, lh = -1, lr = -1;
        int smile_key = -2, lid_key = -2, shine_key = -2;
    };

    static constexpr float kEyeW = 70;
    static constexpr float kEyeH = 100;
    static constexpr float kGap = 30;
    static inline const lv_color_t kCyan = lv_color_hex(0x38E1FF);
    static inline const lv_color_t kPink = lv_color_hex(0xFF5FA8);
    static inline const lv_color_t kBlue = lv_color_hex(0x5B8DFF);
    static inline const lv_color_t kRed = lv_color_hex(0xFF5A4E);

    lv_obj_t* root_ = nullptr;
    lv_obj_t* zzz_ = nullptr;
    Eye eyes_[2];
    float look_x_ = 0, look_y_ = 0;          // current glance offset
    float look_tx_ = 0, look_ty_ = 0;        // target glance offset
    float base_y_ = 0;                       // per-expression vertical offset
    bool can_glance_ = true;
    bool can_blink_ = true;
    bool bounce_ = false;                    // gentle pulse (laughing / loving)
    bool dizzy_ = false;                     // eyes spin in circles after a shake
    uint32_t dizzy_start_ms_ = 0;
    uint32_t next_blink_ms_ = 0, blink_end_ms_ = 0;
    uint32_t next_glance_ms_ = 0, glance_end_ms_ = 0;

    static lv_obj_t* MakeBox(lv_obj_t* parent, lv_color_t color) {
        lv_obj_t* o = lv_obj_create(parent);
        lv_obj_set_style_bg_color(o, color, 0);
        lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(o, 0, 0);
        lv_obj_set_style_pad_all(o, 0, 0);
        lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
        return o;
    }

    static uint32_t Rand(uint32_t lo, uint32_t hi) { return lo + esp_random() % (hi - lo + 1); }

    void SetColor(lv_color_t c) {
        for (auto& e : eyes_) {
            lv_obj_set_style_bg_color(e.obj, c, 0);
        }
        lv_obj_set_style_text_color(zzz_, c, 0);
    }

    // Map any emotion name the firmware or AI may send to an eye shape.
    void ApplyExpression(const char* name) {
        auto is = [name](const char* n) { return strcmp(name, n) == 0; };

        lv_color_t color = kCyan;
        Size size{kEyeW, kEyeH};
        int lid = 0;            // left eye lid angle; right eye mirrors it
        bool smile = false;
        bool wink = false, sleepy = false;
        base_y_ = 0;
        look_tx_ = look_ty_ = 0;
        can_glance_ = true;
        can_blink_ = true;
        bounce_ = false;
        dizzy_ = false;

        if (is("happy") || is("funny") || is("silly") || is("delicious") || is("kissy") ||
            is("confident") || is("cool")) {
            smile = true;
        } else if (is("laughing")) {
            smile = true;
            bounce_ = true;
            can_glance_ = false;
        } else if (is("loving")) {
            smile = true;
            bounce_ = true;
            color = kPink;
            can_glance_ = false;
        } else if (is("relaxed")) {
            smile = true;
            size = {kEyeW, kEyeH * 0.75f};
            base_y_ = 8;
            can_glance_ = false;
        } else if (is("sad") || is("crying") || is("embarrassed")) {
            lid = -200;  // outer corners droop (left eye counter-clockwise)
            color = kBlue;
            base_y_ = 6;
            look_ty_ = 6;
            can_glance_ = false;
        } else if (is("angry")) {
            lid = 220;  // inner corners down (left eye clockwise)
            color = kRed;
            can_glance_ = false;
        } else if (is("surprised") || is("shocked")) {
            size = {kEyeW + 14, kEyeW + 14};
            can_glance_ = false;
        } else if (is("thinking") || is("confused")) {
            size = {kEyeW - 6, kEyeH - 16};
            look_tx_ = -14;
            look_ty_ = -14;
            can_glance_ = false;
        } else if (is("winking")) {
            smile = true;
            wink = true;
        } else if (is("dizzy")) {
            size = {kEyeW - 8, kEyeW - 8};  // round eyes
            can_glance_ = false;
            dizzy_ = true;
            dizzy_start_ms_ = lv_tick_get();
        } else if (is("sleepy")) {
            sleepy = true;
            base_y_ = 14;
            can_glance_ = false;
            can_blink_ = false;
        }
        // Anything else ("neutral", unknown names): default open eyes.

        SetColor(color);
        for (int i = 0; i < 2; i++) {
            Eye& e = eyes_[i];
            e.tgt = size;
            e.smile_on = smile;
            e.lid_angle = (i == 0) ? lid : -lid;
            e.closed = sleepy || (wink && i == 1);
        }
        if (sleepy) {
            lv_obj_remove_flag(zzz_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(zzz_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    static void OnFrame(lv_timer_t* t) {
        static_cast<EyesDisplay*>(lv_timer_get_user_data(t))->Frame();
    }

    // Runs in the LVGL task with the display lock held.
    void Frame() {
        uint32_t now = lv_tick_get();

        // Keep the CPU free for audio while Beebo is listening or talking:
        // no glancing or bouncing then, only the occasional blink.
        auto state = Application::GetInstance().GetDeviceState();
        bool busy = state == kDeviceStateListening || state == kDeviceStateSpeaking ||
                    state == kDeviceStateConnecting;

        // Blink every few seconds.
        bool blinking = false;
        if (can_blink_) {
            if (blink_end_ms_ == 0 && now >= next_blink_ms_) {
                blink_end_ms_ = now + 130;
            }
            if (blink_end_ms_ != 0) {
                if (now < blink_end_ms_) {
                    blinking = true;
                } else {
                    blink_end_ms_ = 0;
                    // Occasionally a quick double blink.
                    next_blink_ms_ = now + (Rand(0, 5) == 0 ? 220 : Rand(2500, 6000));
                }
            }
        }

        // Glance left/right now and then while idle-looking.
        if (can_glance_ && !busy) {
            if (glance_end_ms_ == 0 && now >= next_glance_ms_) {
                static const int kDirs[] = {-16, 16, -10, 10};
                look_tx_ = kDirs[Rand(0, 3)];
                look_ty_ = (float)Rand(0, 8) - 4;
                glance_end_ms_ = now + Rand(700, 1500);
            } else if (glance_end_ms_ != 0 && now >= glance_end_ms_) {
                look_tx_ = look_ty_ = 0;
                glance_end_ms_ = 0;
                next_glance_ms_ = now + Rand(3500, 8000);
            }
        } else {
            glance_end_ms_ = 0;
            look_tx_ = can_glance_ ? 0 : look_tx_;
            look_ty_ = can_glance_ ? 0 : look_ty_;
        }

        // Dizzy: both eyes swirl in circles, slowing down over ~3.5 s.
        if (dizzy_) {
            float t = (now - dizzy_start_ms_) / 1000.0f;
            if (t < 3.5f) {
                float radius = 16.0f * (1.0f - t / 3.5f) + 4.0f;
                float angle = t * 9.0f;
                look_tx_ = radius * cosf(angle);
                look_ty_ = radius * sinf(angle);
            } else {
                look_tx_ = look_ty_ = 0;
            }
        }

        look_x_ += (look_tx_ - look_x_) * (dizzy_ ? 0.6f : 0.25f);
        look_y_ += (look_ty_ - look_y_) * 0.25f;

        float pulse = 0;
        if (bounce_ && !busy) {
            // Gentle 0..1..0 pulse with a ~0.8 s period.
            uint32_t p = now % 800;
            pulse = (p < 400 ? p : 800 - p) / 400.0f;
        }

        for (auto& e : eyes_) {
            float th = e.tgt.h;
            float tw = e.tgt.w;
            if (e.closed || blinking) th = 8;
            if (bounce_ && !busy && !e.closed) {
                th -= 8 * pulse;
                tw += 4 * pulse;
            }
            e.cur.w += (tw - e.cur.w) * 0.35f;
            e.cur.h += (th - e.cur.h) * (blinking ? 0.7f : 0.35f);
        }
        Layout();
    }

    void Layout() {
        const float cx = width_ / 2.0f;
        const float cy = height_ / 2.0f;
        for (int i = 0; i < 2; i++) {
            Eye& e = eyes_[i];
            int w = (int)(e.cur.w + 0.5f);
            int h = (int)(e.cur.h + 0.5f);
            if (h < 6) h = 6;
            float ex = (i == 0) ? cx - kGap / 2 - e.cur.w : cx + kGap / 2;
            int x = (int)(ex + look_x_);
            int y = (int)(cy - h / 2.0f + base_y_ + look_y_);
            int r = h < 24 ? h / 2 : 28;

            if (x != e.lx || y != e.ly) {
                lv_obj_set_pos(e.obj, x, y);
                e.lx = x;
                e.ly = y;
            }
            bool resized = (w != e.lw || h != e.lh);
            if (resized) {
                lv_obj_set_size(e.obj, w, h);
                e.lw = w;
                e.lh = h;
            }
            if (r != e.lr) {
                lv_obj_set_style_radius(e.obj, r, 0);
                e.lr = r;
            }

            bool tiny = h < 30;

            // Happy "^" eyes: a black circle eats the bottom of the eye.
            int smile_key = (e.smile_on && !tiny) ? (w << 16 | h) : -1;
            if (smile_key != e.smile_key) {
                if (smile_key >= 0) {
                    int d = (int)(w * 1.5f);
                    lv_obj_set_size(e.smile, d, d);
                    lv_obj_set_pos(e.smile, (w - d) / 2, (int)(h * 0.55f));
                    lv_obj_remove_flag(e.smile, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(e.smile, LV_OBJ_FLAG_HIDDEN);
                }
                e.smile_key = smile_key;
            }

            // Slanted top lid for sad / angry.
            int lid_key = (e.lid_angle != 0 && !tiny) ? ((w << 16 | h) ^ (e.lid_angle * 7919)) : -1;
            if (lid_key != e.lid_key) {
                if (lid_key != -1) {
                    int lw = w * 2, lh = h / 2;
                    lv_obj_set_size(e.lid, lw, lh);
                    lv_obj_set_pos(e.lid, (w - lw) / 2, -lh / 2);
                    lv_obj_set_style_transform_pivot_x(e.lid, lw / 2, 0);
                    lv_obj_set_style_transform_pivot_y(e.lid, lh, 0);
                    lv_obj_set_style_transform_rotation(e.lid, e.lid_angle, 0);
                    lv_obj_remove_flag(e.lid, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(e.lid, LV_OBJ_FLAG_HIDDEN);
                }
                e.lid_key = lid_key;
            }

            // Little sparkle in the upper corner of each eye.
            int shine_key = (!tiny && !e.smile_on) ? w : -1;
            if (shine_key != e.shine_key) {
                if (shine_key >= 0) {
                    int sz = w / 5;
                    lv_obj_set_size(e.shine, sz, sz);
                    lv_obj_set_pos(e.shine, w - sz - 10, 12);
                    lv_obj_remove_flag(e.shine, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(e.shine, LV_OBJ_FLAG_HIDDEN);
                }
                e.shine_key = shine_key;
            }
        }
    }
};

}  // namespace beebo

#endif  // BEEBO_EYES_H_
