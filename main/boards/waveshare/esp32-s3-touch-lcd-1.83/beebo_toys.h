// Beebo's fidget toys: spinner, strings, Newton's cradle, tilt ball, Joy the
// wiener dog and a clock. Drawn with plain LVGL boxes and lines on a layer
// above the eyes. Everything here runs in the LVGL task (touch callbacks and
// lv_timer), so no extra locking is needed inside this class.
//
// Controls (in toy mode):
//   - tap the bottom bar: left half = previous toy, right half = next toy
//   - press and hold still for 1.5 s anywhere = back to Beebo's eyes
//   - 60 s without a touch = back to Beebo's eyes

#ifndef BEEBO_TOYS_H_
#define BEEBO_TOYS_H_

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include <esp_random.h>
#include <lvgl.h>

#include "application.h"
#include "assets/lang_config.h"
#include "beebo_joy.h"

namespace beebo {

// Latest accelerometer reading in milli-g, written by the IMU poller.
inline std::atomic<int> g_accel_x{0};
inline std::atomic<int> g_accel_y{0};
// Flip these if the tilt ball rolls the wrong way on the real hardware.
constexpr int kTiltSignX = -1;
constexpr int kTiltSignY = 1;

class Toys {
public:
    static constexpr int kCount = 6;
    enum Kind { kSpinner = 0, kStrings, kCradle, kBall, kJoy, kClock };

    // parent: the screen. index: z-order slot (above eyes, below status bar).
    void Create(lv_obj_t* parent, int w, int h, int index) {
        w_ = w;
        h_ = h;
        nav_y_ = h - 40;
        root_ = Box(parent, 0, 0, w, h, lv_color_black(), 0);
        lv_obj_move_to_index(root_, index);
        stage_ = Box(root_, 0, 0, w, h, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(stage_, LV_OPA_TRANSP, 0);

        nav_ = lv_label_create(root_);
        lv_obj_set_style_text_color(nav_, lv_color_hex(0x9FB3C8), 0);
        lv_obj_set_width(nav_, w);
        lv_obj_set_style_text_align(nav_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(nav_, 0, nav_y_ + 10);

        lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
        timer_ = lv_timer_create(&Toys::OnTimer, 33, this);
        lv_timer_pause(timer_);
    }

    bool active() const { return active_; }

    // Touch is read straight from the input device every frame (more reliable
    // than indev events, which didn't reach the toys on the real hardware).
    void SetIndev(lv_indev_t* indev) { indev_ = indev; }

    void Open(int kind) {
        if (root_ == nullptr) return;
        active_ = true;
        last_touch_ms_ = lv_tick_get();
        lv_obj_remove_flag(root_, LV_OBJ_FLAG_HIDDEN);
        Show(kind < 0 ? kind_ : kind);
        last_frame_ms_ = lv_tick_get();
        // Ignore the finger that is still down from opening the toys.
        ignore_until_release_ = indev_ && lv_indev_get_state(indev_) == LV_INDEV_STATE_PRESSED;
        was_pressed_ = ignore_until_release_;
        lv_timer_resume(timer_);
    }

    void Close() {
        if (!active_) return;
        active_ = false;
        lv_timer_pause(timer_);
        lv_obj_clean(stage_);
        lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
    }

    static const char* Name(int kind) {
        static const char* const kNames[kCount] = {"Spinner", "Strings", "Cradle",
                                                   "Tilt ball", "Joy", "Clock"};
        return (kind >= 0 && kind < kCount) ? kNames[kind] : "?";
    }

    // Touch events forwarded from the companion's indev callback.
    // Returns true when the user asked to leave toy mode (long still hold).
    bool OnPress(lv_point_t p) {
        last_touch_ms_ = press_ms_ = lv_tick_get();
        press_start_ = last_pt_ = p;
        press_travel_ = 0;
        pressing_ = true;
        if (p.y >= nav_y_) {
            Show((kind_ + (p.x < w_ / 2 ? kCount - 1 : 1)) % kCount);
            Sound();
            pressing_ = false;  // nav taps don't touch the toy
            return false;
        }
        ToyPress(p);
        return false;
    }

    bool OnPressing(lv_point_t p) {
        if (!pressing_) return false;
        last_touch_ms_ = lv_tick_get();
        press_travel_ += abs(p.x - last_pt_.x) + abs(p.y - last_pt_.y);
        ToyDrag(last_pt_, p);
        last_pt_ = p;
        if (press_travel_ < 20 && lv_tick_get() - press_ms_ > 1500) {
            pressing_ = false;
            return true;
        }
        return false;
    }

    void OnRelease() {
        if (!pressing_) return;
        pressing_ = false;
        ToyRelease();
    }

private:
    int w_ = 240, h_ = 284, nav_y_ = 244;
    lv_obj_t* root_ = nullptr;
    lv_obj_t* stage_ = nullptr;
    lv_obj_t* nav_ = nullptr;
    lv_timer_t* timer_ = nullptr;
    lv_indev_t* indev_ = nullptr;
    bool was_pressed_ = false;
    bool ignore_until_release_ = false;
    bool active_ = false;
    int kind_ = kSpinner;
    uint32_t last_frame_ms_ = 0, last_touch_ms_ = 0, press_ms_ = 0, last_sound_ms_ = 0;
    lv_point_t press_start_{0, 0}, last_pt_{0, 0};
    int32_t press_travel_ = 0;
    bool pressing_ = false;

    // Shared scratch for the current toy (reset by Show).
    static constexpr int kMaxObj = 40;
    lv_obj_t* o_[kMaxObj] = {};
    lv_point_precise_t pts_[8][5] = {};
    float a_ = 0, v_ = 0;        // spinner angle/speed, cradle left angle/speed
    float a2_ = 0, v2_ = 0;      // cradle right angle/speed
    float amp_[8] = {}, ph_[8] = {};
    float bx_ = 0, by_ = 0, bvx_ = 0, bvy_ = 0;
    bool grab_ = false;
    int grab_side_ = 0;
    float last_angle_ = 0;
    float grab_start_v_ = 0;
    // Tilt-ball game: keep the ball in the target ring.
    float tx_ = 120, ty_ = 136;
    int target_r_ = 40, level_ = 1;
    uint32_t hold_ms_ = 0, win_ms_ = 0;
    int last_clock_min_ = -1;

    static constexpr float kPi = 3.14159265f;
    static inline const lv_color_t kCyan = lv_color_hex(0x38E1FF);
    static inline const lv_color_t kPink = lv_color_hex(0xFF5FA8);
    static inline const lv_color_t kBlonde = lv_color_hex(0xE2B467);
    static inline const lv_color_t kBlondeDark = lv_color_hex(0xB9853E);

    static lv_obj_t* Box(lv_obj_t* parent, int x, int y, int w, int h, lv_color_t c, int radius) {
        lv_obj_t* o = lv_obj_create(parent);
        lv_obj_set_pos(o, x, y);
        lv_obj_set_size(o, w, h);
        lv_obj_set_style_bg_color(o, c, 0);
        lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(o, radius, 0);
        lv_obj_set_style_border_width(o, 0, 0);
        lv_obj_set_style_pad_all(o, 0, 0);
        lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
        return o;
    }
    lv_obj_t* Circle(int cx, int cy, int r, lv_color_t c) {
        return Box(stage_, cx - r, cy - r, r * 2, r * 2, c, LV_RADIUS_CIRCLE);
    }
    static void Move(lv_obj_t* o, float cx, float cy, int r) {
        lv_obj_set_pos(o, (int32_t)(cx - r), (int32_t)(cy - r));
    }
    lv_obj_t* Line(lv_point_precise_t* pts, int n, lv_color_t c, int width) {
        lv_obj_t* l = lv_line_create(stage_);
        lv_line_set_points(l, pts, n);
        lv_obj_set_style_line_color(l, c, 0);
        lv_obj_set_style_line_width(l, width, 0);
        lv_obj_set_style_line_rounded(l, true, 0);
        return l;
    }
    lv_obj_t* Label(const char* text, int y, lv_color_t c) {
        lv_obj_t* l = lv_label_create(stage_);
        lv_label_set_text(l, text);
        lv_obj_set_width(l, w_);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(l, c, 0);
        lv_obj_set_pos(l, 0, y);
        return l;
    }

    void Sound(int min_gap_ms = 120) {
        uint32_t now = lv_tick_get();
        if (now - last_sound_ms_ < (uint32_t)min_gap_ms) return;
        last_sound_ms_ = now;
        Application::GetInstance().Schedule([]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateIdle) app.PlaySound(Lang::Sounds::OGG_POPUP);
        });
    }

    static void OnTimer(lv_timer_t* t) { static_cast<Toys*>(lv_timer_get_user_data(t))->Frame(); }

    void Show(int kind) {
        kind_ = kind;
        lv_obj_clean(stage_);
        for (auto& o : o_) o = nullptr;
        a_ = v_ = a2_ = v2_ = 0;
        for (int i = 0; i < 8; i++) amp_[i] = ph_[i] = 0;
        grab_ = false;
        last_clock_min_ = -1;
        char buf[48];
        snprintf(buf, sizeof(buf), "<    %s    >", Name(kind));
        lv_label_set_text(nav_, buf);
        switch (kind) {
            case kSpinner: BuildSpinner(); break;
            case kStrings: BuildStrings(); break;
            case kCradle: BuildCradle(); break;
            case kBall: BuildBall(); break;
            case kJoy: BuildJoy(); break;
            case kClock: BuildClock(); break;
        }
    }

    void Frame() {
        if (!active_) return;
        uint32_t now = lv_tick_get();
        float dt = (now - last_frame_ms_) / 1000.0f;
        last_frame_ms_ = now;
        if (dt > 0.1f) dt = 0.1f;
        if (now - last_touch_ms_ > 60000) {
            Close();
            return;
        }
        if (indev_) {
            bool down = lv_indev_get_state(indev_) == LV_INDEV_STATE_PRESSED;
            lv_point_t p = {0, 0};
            lv_indev_get_point(indev_, &p);
            if (!down) ignore_until_release_ = false;
            if (!ignore_until_release_) {
                if (down && !was_pressed_) {
                    OnPress(p);
                } else if (down) {
                    if (OnPressing(p)) {
                        Close();
                        return;
                    }
                } else if (was_pressed_) {
                    OnRelease();
                }
            }
            was_pressed_ = down;
        }
        switch (kind_) {
            case kSpinner: StepSpinner(dt); break;
            case kStrings: StepStrings(dt); break;
            case kCradle: StepCradle(dt); break;
            case kBall: StepBall(dt); break;
            case kJoy: StepJoy(dt); break;
            case kClock: StepClock(); break;
        }
    }

    void ToyPress(lv_point_t p) {
        switch (kind_) {
            case kSpinner:
                grab_ = true;
                last_angle_ = atan2f(p.y - Cy(), p.x - Cx());
                grab_start_v_ = v_;
                break;
            case kCradle: {
                grab_ = true;
                grab_side_ = p.x < w_ / 2 ? -1 : 1;
                break;
            }
            case kBall: {
                float r = 1 + (esp_random() % 100) / 50.0f;
                bvx_ += (p.x < bx_ ? 1 : -1) * 260 * r;
                bvy_ -= 260 * r;
                Sound();
                break;
            }
            case kJoy:
                JoyPress(p);
                break;
            default: break;
        }
    }

    void ToyDrag(lv_point_t from, lv_point_t to) {
        switch (kind_) {
            case kSpinner: {
                float ang = atan2f(to.y - Cy(), to.x - Cx());
                float d = ang - last_angle_;
                if (d > kPi) d -= 2 * kPi;
                if (d < -kPi) d += 2 * kPi;
                last_angle_ = ang;
                a_ += d;
                v_ = v_ * 0.5f + (d / 0.033f) * 0.5f;
                break;
            }
            case kStrings:
                for (int i = 0; i < 6; i++) {
                    int sx = StringX(i);
                    if ((from.x < sx) != (to.x < sx)) {
                        amp_[i] = (to.x > from.x ? 1 : -1) * 15.0f;
                        ph_[i] = 0;
                        Sound(70);
                    }
                }
                break;
            case kJoy:
                JoyDrag(to);
                break;
            case kCradle: {
                if (!grab_) break;
                float px = grab_side_ < 0 ? Pivot(0) : Pivot(4);
                float s = (to.x - px) / kCradleLen;
                if (s > 0.95f) s = 0.95f;
                if (s < -0.95f) s = -0.95f;
                float ang = asinf(s);
                if (grab_side_ < 0) {
                    a_ = ang > 0 ? 0 : ang;
                    v_ = 0;
                } else {
                    a2_ = ang < 0 ? 0 : ang;
                    v2_ = 0;
                }
                break;
            }
            default: break;
        }
    }

    void ToyRelease() {
        // A quick tap (no drag) on the spinner gives it a flick.
        if (kind_ == kSpinner && press_travel_ < 10) v_ = grab_start_v_ + (v_ >= 0 ? 6.0f : -6.0f);
        grab_ = false;
    }

    // ---------------- Spinner ----------------
    float Cx() const { return w_ / 2.0f; }
    float Cy() const { return (nav_y_ + 24) / 2.0f; }
    static constexpr int kLobeR = 30, kLobeDist = 60, kHubR = 22;

    void BuildSpinner() {
        for (int i = 0; i < 3; i++) {
            o_[i] = Circle(Cx(), Cy(), kLobeR, kCyan);
            o_[3 + i] = Circle(Cx(), Cy(), 12, lv_color_black());
        }
        o_[6] = Circle(Cx(), Cy(), kHubR, kPink);
        Label("Swipe or tap to spin!", 36, lv_color_hex(0x9FB3C8));
        v_ = 7.0f;  // already spinning when it opens
        StepSpinner(0);
    }
    void StepSpinner(float dt) {
        if (!grab_) {
            a_ += v_ * dt;
            v_ *= expf(-0.35f * dt);
            if (fabsf(v_) < 0.05f) v_ = 0;
        }
        static float last_tick = 0;
        if (fabsf(a_ - last_tick) > 2 * kPi / 3) {
            last_tick = a_;
            if (fabsf(v_) > 1.0f) Sound(90);
        }
        for (int i = 0; i < 3; i++) {
            float ang = a_ + i * 2 * kPi / 3;
            float x = Cx() + kLobeDist * cosf(ang), y = Cy() + kLobeDist * sinf(ang);
            Move(o_[i], x, y, kLobeR);
            Move(o_[3 + i], x, y, 12);
        }
    }

    // ---------------- Strings ----------------
    int StringX(int i) const { return 30 + i * 36; }
    void BuildStrings() {
        static const uint32_t kColors[6] = {0xFF5A4E, 0xFFB84E, 0xFFE34E,
                                            0x6BFF8A, 0x38E1FF, 0xB07BFF};
        for (int i = 0; i < 6; i++) {
            o_[i] = Line(pts_[i], 5, lv_color_hex(kColors[i]), 4);
        }
        StepStrings(0);
    }
    void StepStrings(float dt) {
        int top = 36, bot = nav_y_ - 10;
        for (int i = 0; i < 6; i++) {
            ph_[i] += dt * 38.0f;
            amp_[i] *= expf(-2.2f * dt);
            if (fabsf(amp_[i]) < 0.3f) amp_[i] = 0;
            float d = amp_[i] * cosf(ph_[i]);
            static const float kShape[5] = {0, 0.7f, 1.0f, 0.7f, 0};
            for (int k = 0; k < 5; k++) {
                pts_[i][k].x = StringX(i) + d * kShape[k];
                pts_[i][k].y = top + (bot - top) * k / 4;
            }
            lv_line_set_points(o_[i], pts_[i], 5);
        }
    }

    // ---------------- Newton's cradle ----------------
    static constexpr float kCradleLen = 130;
    static constexpr int kBallR = 15;
    float Pivot(int i) const { return w_ / 2.0f + (i - 2) * kBallR * 2; }
    int BarY() const { return 44; }
    void BuildCradle() {
        o_[10] = Box(stage_, (int)Pivot(0) - 30, BarY() - 4, (int)(Pivot(4) - Pivot(0)) + 60, 6,
                     lv_color_hex(0x9FB3C8), 3);
        for (int i = 0; i < 5; i++) {
            o_[i] = Line(pts_[i], 2, lv_color_hex(0x5A6B7D), 2);
            o_[5 + i] = Circle(Pivot(i), BarY() + kCradleLen, kBallR, kCyan);
        }
        a_ = -0.7f;  // start with the left ball pulled out
        StepCradle(0);
    }
    void StepCradle(float dt) {
        const float k = 16.0f, damp = 0.12f;
        bool held_l = grab_ && grab_side_ < 0, held_r = grab_ && grab_side_ > 0;
        if (!held_l) {
            v_ += (-k * sinf(a_) - damp * v_) * dt;
            a_ += v_ * dt;
        }
        if (!held_r) {
            v2_ += (-k * sinf(a2_) - damp * v2_) * dt;
            a2_ += v2_ * dt;
        }
        // Left ball swings back into the row: its energy jumps to the right ball.
        if (a_ > 0 && v_ > 0) {
            if (v_ > 0.4f) Sound(60);
            v2_ = v_ * 0.97f;
            a2_ = a_;
            a_ = 0;
            v_ = 0;
        }
        if (a2_ < 0 && v2_ < 0) {
            if (v2_ < -0.4f) Sound(60);
            v_ = v2_ * 0.97f;
            a_ = a2_;
            a2_ = 0;
            v2_ = 0;
        }
        for (int i = 0; i < 5; i++) {
            float ang = i == 0 ? a_ : (i == 4 ? a2_ : 0);
            float x = Pivot(i) + kCradleLen * sinf(ang);
            float y = BarY() + kCradleLen * cosf(ang);
            pts_[i][0] = {(lv_value_precise_t)Pivot(i), (lv_value_precise_t)BarY()};
            pts_[i][1] = {(lv_value_precise_t)x, (lv_value_precise_t)y};
            lv_line_set_points(o_[i], pts_[i], 2);
            Move(o_[5 + i], x, y, kBallR);
        }
    }

    // ---------------- Tilt ball ----------------
    static constexpr int kTiltR = 20;
    void BuildBall() {
        level_ = 1;
        target_r_ = 40;
        tx_ = Cx();
        ty_ = Cy();
        hold_ms_ = win_ms_ = 0;
        // Target ring (o_[3]) and its fill that grows while the ball is held inside (o_[4]).
        o_[4] = Circle(tx_, ty_, 4, lv_color_hex(0x123F2A));
        o_[3] = Circle(tx_, ty_, target_r_, lv_color_black());
        lv_obj_set_style_bg_opa(o_[3], LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(o_[3], 4, 0);
        lv_obj_set_style_border_color(o_[3], lv_color_hex(0x6BFF8A), 0);
        o_[5] = Label("Tilt the ball into the ring!", 36, lv_color_hex(0x9FB3C8));
        o_[0] = Circle(Cx(), Cy(), kTiltR + 6, lv_color_hex(0x0B3A48));  // glow
        o_[1] = Circle(Cx(), Cy(), kTiltR, kCyan);
        o_[2] = Circle(Cx(), Cy(), 6, lv_color_white());
        bx_ = Cx() - 60;
        by_ = Cy() + 50;
        bvx_ = bvy_ = 0;
    }
    void PlaceTarget() {
        target_r_ = level_ >= 8 ? 26 : 42 - level_ * 2;
        int margin = target_r_ + 6;
        tx_ = (float)(margin + esp_random() % (w_ - 2 * margin));
        ty_ = (float)(30 + margin + esp_random() % (nav_y_ - 30 - 2 * margin));
        lv_obj_set_size(o_[3], target_r_ * 2, target_r_ * 2);
        Move(o_[3], tx_, ty_, target_r_);
        hold_ms_ = 0;
    }
    void StepBall(float dt) {
        // Gentler and steadier than before so the ball can be held still.
        float ax = g_accel_x.load(), ay = g_accel_y.load();
        if (fabsf(ax) < 25) ax = 0;  // small dead zone: a level Beebo keeps the ball still
        if (fabsf(ay) < 25) ay = 0;
        float gx = kTiltSignX * ax * 0.55f;  // px/s^2 per milli-g
        float gy = kTiltSignY * ay * 0.55f;
        bvx_ += gx * dt;
        bvy_ += gy * dt;
        bvx_ *= expf(-1.6f * dt);
        bvy_ *= expf(-1.6f * dt);
        bx_ += bvx_ * dt;
        by_ += bvy_ * dt;
        float minx = kTiltR, maxx = w_ - kTiltR, miny = 30 + kTiltR, maxy = nav_y_ - kTiltR;
        auto bounce = [this](float& p, float& v, float lo, float hi) {
            if (p < lo || p > hi) {
                p = p < lo ? lo : hi;
                if (fabsf(v) > 120) Sound(80);
                v = -v * 0.6f;
            }
        };
        bounce(bx_, bvx_, minx, maxx);
        bounce(by_, bvy_, miny, maxy);
        Move(o_[0], bx_, by_, kTiltR + 6);
        Move(o_[1], bx_, by_, kTiltR);
        Move(o_[2], bx_ - 7, by_ - 7, 6);

        // Game: hold the ball inside the ring for 3 seconds.
        uint32_t now = lv_tick_get();
        if (win_ms_ != 0) {
            if (now - win_ms_ > 1200) {
                win_ms_ = 0;
                level_++;
                PlaceTarget();
                char buf[40];
                snprintf(buf, sizeof(buf), "Level %d", level_);
                lv_label_set_text(o_[5], buf);
            }
            return;
        }
        float dx = bx_ - tx_, dy = by_ - ty_;
        bool inside = sqrtf(dx * dx + dy * dy) < target_r_ - kTiltR * 0.4f;
        hold_ms_ = inside ? hold_ms_ + (uint32_t)(dt * 1000) : 0;
        int fill = (int)(target_r_ * hold_ms_ / 3000);
        if (fill > target_r_) fill = target_r_;
        lv_obj_set_size(o_[4], fill * 2 + 2, fill * 2 + 2);
        Move(o_[4], tx_, ty_, fill + 1);
        if (hold_ms_ >= 3000) {
            win_ms_ = now;
            lv_label_set_text(o_[5], "You did it!");
            Sound(0);
        }
    }

    // ---------------- Joy the wiener dog (pet) ----------------
    // Layout: mood line, three need bars, Joy walking on the floor, and a row
    // of Feed / Play / Nap buttons above the toy switcher.
    // o_: 0-3 legs, 4 body, 5 tail, 6 head, 7 snout, 8 nose, 9 eye, 10 ear,
    //     11 zzz, 12 bone, 13 ball, 14 heart, 15 mood, 16-18 bar fills,
    //     19-21 bar backs, 22-24 bar labels, 25-27 buttons, 28-30 button labels, 31 floor.
    int Ground() const { return nav_y_ - 64; }
    int BtnY() const { return nav_y_ - 40; }
    uint32_t fetch_until_ms_ = 0, feed_until_ms_ = 0, heart_until_ms_ = 0, last_pet_ms_ = 0;
    uint32_t joy_msg_until_ms_ = 0;
    int pet_strokes_ = 0, fetches_ = 0;
    float ball_x_ = 0;
    int last_bar_[3] = {-1, -1, -1};
    char last_mood_[40] = "";

    void BuildJoy() {
        static const char* kBar[3] = {"Food", "Fun", "Energy"};
        static const uint32_t kBarColor[3] = {0xFFB84E, 0xFF5FA8, 0x38E1FF};
        for (int i = 0; i < 3; i++) {
            int y = 58 + i * 18;
            o_[22 + i] = lv_label_create(stage_);
            lv_label_set_text(o_[22 + i], kBar[i]);
            lv_obj_set_style_text_color(o_[22 + i], lv_color_hex(0x9FB3C8), 0);
            lv_obj_set_pos(o_[22 + i], 14, y - 3);
            o_[19 + i] = Box(stage_, 80, y, 140, 10, lv_color_hex(0x1A2633), 5);
            o_[16 + i] = Box(stage_, 80, y, 70, 10, lv_color_hex(kBarColor[i]), 5);
            last_bar_[i] = -1;
        }
        o_[15] = Label("Joy", 32, kBlonde);
        last_mood_[0] = 0;
        o_[31] = Box(stage_, 0, Ground() + 22, w_, 3, lv_color_hex(0x2A3A4A), 1);  // floor
        o_[13] = Circle(-40, Ground() + 12, 9, lv_color_hex(0x6BFF8A));             // ball
        for (int i = 0; i < 4; i++) o_[i] = Box(stage_, 0, 0, 9, 18, kBlondeDark, 4);
        o_[4] = Box(stage_, 0, 0, 120, 34, kBlonde, 17);
        o_[5] = Box(stage_, 0, 0, 22, 6, kBlondeDark, 3);
        o_[6] = Box(stage_, 0, 0, 44, 40, kBlonde, 20);
        o_[7] = Box(stage_, 0, 0, 20, 12, kBlonde, 6);
        o_[8] = Box(stage_, 0, 0, 8, 7, lv_color_hex(0x3A2A1A), 4);
        o_[9] = Box(stage_, 0, 0, 6, 8, lv_color_black(), 3);
        o_[10] = Box(stage_, 0, 0, 16, 28, kBlondeDark, 8);
        o_[11] = lv_label_create(stage_);
        lv_label_set_text(o_[11], "z Z");
        lv_obj_set_style_text_color(o_[11], lv_color_white(), 0);
        o_[12] = Box(stage_, 0, 0, 22, 9, lv_color_hex(0xF2EAD8), 4);  // bone
        o_[14] = Circle(0, 0, 6, kPink);                                // heart puff
        static const char* kBtn[3] = {"Feed", "Play", "Nap"};
        for (int i = 0; i < 3; i++) {
            int bw = (w_ - 32) / 3;
            o_[25 + i] = Box(stage_, 8 + i * (bw + 8), BtnY(), bw, 34, lv_color_hex(0x1A2633), 12);
            o_[28 + i] = lv_label_create(o_[25 + i]);
            lv_label_set_text(o_[28 + i], kBtn[i]);
            lv_obj_set_style_text_color(o_[28 + i], lv_color_white(), 0);
            lv_obj_center(o_[28 + i]);
        }
        bx_ = 20;
        by_ = 0;
        bvy_ = 0;
        ph_[0] = 0;
        fetch_until_ms_ = feed_until_ms_ = heart_until_ms_ = joy_msg_until_ms_ = 0;
        fetches_ = pet_strokes_ = 0;
    }

    void JoyMessage(const char* text, uint32_t ms = 2500) {
        lv_label_set_text(o_[15], text);
        snprintf(last_mood_, sizeof(last_mood_), "%s", text);
        joy_msg_until_ms_ = lv_tick_get() + ms;
    }

    bool OnJoy(lv_point_t p) const {
        int x = (int)bx_, y = Ground() - 20 + (int)by_;
        return p.x > x - 20 && p.x < x + 165 && p.y > y - 30 && p.y < y + 50;
    }

    void JoyPress(lv_point_t p) {
        uint32_t now = lv_tick_get();
        if (p.y >= BtnY() - 4) {  // button row
            int b = p.x * 3 / w_;
            if (b == 0) {  // Feed
                if (g_joy.food >= 95) {
                    JoyMessage("Joy is full!");
                } else {
                    g_joy.Feed(25);
                    feed_until_ms_ = now + 1800;
                    if (g_joy.sleeping) g_joy.sleeping = false;
                    JoyMessage("Yum! Thank you!");
                    Sound(0);
                }
            } else if (b == 1) {  // Play fetch
                if (g_joy.sleeping) {
                    g_joy.sleeping = false;
                    JoyMessage("Joy woke up!");
                } else if (g_joy.energy < 10) {
                    JoyMessage("Too tired... let her nap");
                } else {
                    fetch_until_ms_ = now + 9000;
                    fetches_ = 0;
                    ball_x_ = bx_ + 210;
                    JoyMessage("Fetch!");
                    Sound(0);
                }
            } else {  // Nap
                g_joy.sleeping = !g_joy.sleeping;
                fetch_until_ms_ = 0;
                JoyMessage(g_joy.sleeping ? "Night night, Joy" : "Good morning, Joy!");
            }
            return;
        }
        if (OnJoy(p)) {
            if (g_joy.sleeping) {
                g_joy.sleeping = false;
                JoyMessage("Joy woke up!");
            } else if (by_ == 0 && bvy_ == 0) {
                bvy_ = -320;  // jump!
                g_joy.Play(3, 1);
                Sound();
            }
        }
    }

    void JoyDrag(lv_point_t p) {
        uint32_t now = lv_tick_get();
        if (!OnJoy(p) || g_joy.sleeping || now - last_pet_ms_ < 350) return;
        last_pet_ms_ = now;
        if (++pet_strokes_ % 3 == 0) g_joy.Play(2, 0);  // petting makes her happy
        heart_until_ms_ = now + 700;
    }

    void StepJoy(float dt) {
        uint32_t now = lv_tick_get();
        bool sleeping = g_joy.sleeping;
        bool fetching = now < fetch_until_ms_;
        float speed = sleeping ? 0 : (fetching ? 150 : (g_joy.energy < 20 ? 22 : 45));

        if (fetching) {
            // Chase the ball; each catch throws it again.
            if (bx_ + 150 >= ball_x_) {
                fetches_++;
                g_joy.Play(6, 2);
                ball_x_ = bx_ + 220;
                Sound(150);
            }
        } else if (fetch_until_ms_ != 0) {
            fetch_until_ms_ = 0;
            JoyMessage(fetches_ > 0 ? "That was fun!" : "Maybe later");
        }
        bx_ += speed * dt;
        if (bx_ > w_ + 10) {
            bx_ = -190;
            if (fetching) ball_x_ = bx_ + 220;
        }
        if (by_ < 0 || bvy_ != 0) {
            bvy_ += 900 * dt;
            by_ += bvy_ * dt;
            if (by_ >= 0) {
                by_ = 0;
                bvy_ = 0;
            }
        }
        if (speed > 0) ph_[0] += dt * speed / 4.5f;
        int x = (int)bx_, y = Ground() - 20 + (int)by_ + (sleeping ? 12 : 0);
        int step = sleeping ? 0 : (int)(3 * sinf(ph_[0]));
        int legx[4] = {x + 10, x + 26, x + 84, x + 100};
        for (int i = 0; i < 4; i++) {
            int lift = (i % 2 == 0) ? step : -step;
            lv_obj_set_pos(o_[i], legx[i], y + 26 - (lift > 0 ? lift : 0));
        }
        lv_obj_set_pos(o_[4], x, y);
        lv_obj_set_pos(o_[5], x - 16, y + 6 + (sleeping ? 0 : (int)(3 * sinf(ph_[0] * 1.7f))));
        lv_obj_set_pos(o_[6], x + 104, y - 20 + (sleeping ? 10 : 0));
        lv_obj_set_pos(o_[7], x + 140, y - 4 + (sleeping ? 10 : 0));
        lv_obj_set_pos(o_[8], x + 155, y - 4 + (sleeping ? 10 : 0));
        lv_obj_set_pos(o_[9], x + 128, y - 10 + (sleeping ? 12 : 0));
        lv_obj_set_size(o_[9], 6, sleeping ? 2 : 8);  // closed eyes when napping
        lv_obj_set_pos(o_[10], x + 106, y - 12 + (sleeping ? 10 : 0));

        // zzz while napping
        if (sleeping) {
            lv_obj_remove_flag(o_[11], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_pos(o_[11], x + 150, y - 40 - (int)((now / 60) % 20));
        } else {
            lv_obj_add_flag(o_[11], LV_OBJ_FLAG_HIDDEN);
        }
        // bone in her mouth while eating
        if (now < feed_until_ms_) {
            lv_obj_remove_flag(o_[12], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_pos(o_[12], x + 150, y + 6);
        } else {
            lv_obj_add_flag(o_[12], LV_OBJ_FLAG_HIDDEN);
        }
        // ball while playing fetch
        Move(o_[13], fetching ? ball_x_ : -40, Ground() + 12, 9);
        // pink puff when petted
        if (now < heart_until_ms_) {
            lv_obj_remove_flag(o_[14], LV_OBJ_FLAG_HIDDEN);
            Move(o_[14], x + 125, y - 40 - (heart_until_ms_ - now) / -40.0f, 6);
        } else {
            lv_obj_add_flag(o_[14], LV_OBJ_FLAG_HIDDEN);
        }

        // Need bars (only redrawn when a value changes).
        int vals[3] = {g_joy.food, g_joy.fun, g_joy.energy};
        for (int i = 0; i < 3; i++) {
            if (vals[i] == last_bar_[i]) continue;
            last_bar_[i] = vals[i];
            lv_obj_set_width(o_[16 + i], 4 + vals[i] * 136 / 100);
            lv_obj_set_style_bg_opa(o_[16 + i], vals[i] < 25 && (now / 500) % 2 ? LV_OPA_50 : LV_OPA_COVER, 0);
        }
        if (now > joy_msg_until_ms_) {
            const char* mood = g_joy.MoodLine();
            if (strcmp(mood, last_mood_) != 0) {
                snprintf(last_mood_, sizeof(last_mood_), "%s", mood);
                lv_label_set_text(o_[15], mood);
            }
        }
    }

    // ---------------- Clock ----------------
    // Four 7-segment digits (o_[0..27]), colon (o_[28..29]), date (o_[30]), countdown (o_[31]).
    static constexpr int kDigW = 40, kDigH = 72, kSegT = 8;
    void BuildClock() {
        int y = 70;
        int xs[4] = {14, 62, 132, 180};
        for (int d = 0; d < 4; d++) {
            int x = xs[d];
            int half = kDigH / 2;
            // a, b, c, d, e, f, g
            int seg[7][4] = {{x + kSegT, y, kDigW - 2 * kSegT, kSegT},
                             {x + kDigW - kSegT, y + kSegT, kSegT, half - kSegT},
                             {x + kDigW - kSegT, y + half, kSegT, half - kSegT},
                             {x + kSegT, y + kDigH - kSegT, kDigW - 2 * kSegT, kSegT},
                             {x, y + half, kSegT, half - kSegT},
                             {x, y + kSegT, kSegT, half - kSegT},
                             {x + kSegT, y + half - kSegT / 2, kDigW - 2 * kSegT, kSegT}};
            for (int s = 0; s < 7; s++) {
                o_[d * 7 + s] = Box(stage_, seg[s][0], seg[s][1], seg[s][2], seg[s][3], kCyan, 3);
            }
        }
        o_[28] = Box(stage_, 113, y + 18, 10, 10, kCyan, 5);
        o_[29] = Box(stage_, 113, y + 46, 10, 10, kCyan, 5);
        o_[30] = Label("", y + kDigH + 22, lv_color_white());
        o_[31] = Label("", y + kDigH + 52, kPink);
        StepClock();
    }
    void StepClock() {
        time_t t = time(nullptr);
        struct tm lt;
        localtime_r(&t, &lt);
        if (lt.tm_year < 120) {  // clock not set yet
            if (last_clock_min_ != -2) {
                lv_label_set_text(o_[30], "Waiting for the time...");
                last_clock_min_ = -2;
            }
            return;
        }
        bool blink = (lv_tick_get() / 500) % 2;
        lv_obj_set_style_bg_opa(o_[28], blink ? LV_OPA_COVER : LV_OPA_30, 0);
        lv_obj_set_style_bg_opa(o_[29], blink ? LV_OPA_COVER : LV_OPA_30, 0);
        if (lt.tm_min == last_clock_min_) return;
        last_clock_min_ = lt.tm_min;
        int h = lt.tm_hour % 12;
        if (h == 0) h = 12;
        int digits[4] = {h / 10, h % 10, lt.tm_min / 10, lt.tm_min % 10};
        static const uint8_t kMap[10] = {0x3F, 0x06, 0x5B, 0x4F, 0x66,
                                         0x6D, 0x7D, 0x07, 0x7F, 0x6F};
        for (int d = 0; d < 4; d++) {
            uint8_t bits = (d == 0 && digits[0] == 0) ? 0 : kMap[digits[d]];
            for (int s = 0; s < 7; s++) {
                lv_obj_set_style_bg_opa(o_[d * 7 + s], (bits >> s) & 1 ? LV_OPA_COVER : LV_OPA_10,
                                        0);
            }
        }
        char buf[64];
        strftime(buf, sizeof(buf), lt.tm_hour < 12 ? "%A, %b %d  AM" : "%A, %b %d  PM", &lt);
        lv_label_set_text(o_[30], buf);
        lv_label_set_text(o_[31], Countdown(lt).c_str());
    }

public:
    // "2 days until Christmas!" for the next holiday within 45 days ("" if none).
    static std::string Countdown(const struct tm& now) {
        struct H {
            const char* name;
            int mon, day;
        };
        int year = now.tm_year + 1900;
        // Thanksgiving: 4th Thursday of November.
        struct tm nov1 = {};
        nov1.tm_year = now.tm_year;
        nov1.tm_mon = 10;
        nov1.tm_mday = 1;
        nov1.tm_hour = 12;
        mktime(&nov1);
        int thanks = 1 + (4 - nov1.tm_wday + 7) % 7 + 21;
        H list[] = {{"New Year's Day", 0, 1}, {"Valentine's Day", 1, 14},
                    {"St. Patrick's Day", 2, 17}, {"the Fourth of July", 6, 4},
                    {"Halloween", 9, 31}, {"Thanksgiving", 10, thanks},
                    {"Christmas", 11, 25}};
        struct tm today = now;
        today.tm_hour = 12;
        today.tm_min = today.tm_sec = 0;
        time_t t0 = mktime(&today);
        int best = 999;
        const char* best_name = nullptr;
        for (auto& h : list) {
            for (int y = year; y <= year + 1; y++) {
                struct tm d = {};
                d.tm_year = y - 1900;
                d.tm_mon = h.mon;
                d.tm_mday = h.day;
                d.tm_hour = 12;
                int days = (int)lround(difftime(mktime(&d), t0) / 86400.0);
                if (days >= 0 && days < best) {
                    best = days;
                    best_name = h.name;
                }
            }
        }
        if (best_name == nullptr || best > 45) return "";
        char buf[64];
        if (best == 0) {
            snprintf(buf, sizeof(buf), "Happy %s!", best_name);
        } else {
            snprintf(buf, sizeof(buf), "%d day%s until %s!", best, best == 1 ? "" : "s",
                     best_name);
        }
        return buf;
    }
};

}  // namespace beebo

#endif  // BEEBO_TOYS_H_
