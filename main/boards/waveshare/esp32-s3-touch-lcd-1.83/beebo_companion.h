// Beebo companion behaviors for the Waveshare ESP32-S3-Touch-LCD-1.83.
//
// - Petting: tapping or rubbing the touchscreen while idle shows happy eyes
//   (and a little sound during the day).
// - Bedtime: between kBedHour and kWakeHour (US Central time) Beebo shows
//   sleepy eyes and dims the screen; at wake-up he plays a cheerful chime.
// - Clock: time comes from SNTP (UTC) with a Central time zone rule, and is
//   backed up to the on-board PCF85063 RTC so bedtime still works offline
//   once a battery keeps the RTC powered.
//
// Everything here is board-local. Shared/core firmware is untouched.

#ifndef BEEBO_COMPANION_H_
#define BEEBO_COMPANION_H_

#include <atomic>
#include <map>
#include <cmath>
#include <string>
#include <cstdlib>
#include <ctime>
#include <functional>

#include <driver/i2c_master.h>
#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <esp_timer.h>
#include <lvgl.h>
#include <sys/time.h>

#include "application.h"
#include "assets/lang_config.h"
#include "backlight.h"
#include "board.h"
#include "display.h"
#include "mcp_server.h"
#include "settings.h"
#include "beebo_eyes.h"
#include "beebo_spotify.h"
#include "beebo_wake_song.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace beebo {

// ---- Settings (change these, rebuild, reflash) ----
constexpr const char* kTimeZone = "CST6CDT,M3.2.0,M11.1.0";  // US Central with DST
constexpr int kBedHour = 22;                                  // 10:00 PM
constexpr int kWakeHour = 7;                                  // 7:00 AM
constexpr uint8_t kBedtimeBrightness = 8;                     // percent
constexpr int64_t kTickUs = 20LL * 1000 * 1000;               // housekeeping every 20 s
constexpr int64_t kPetShowUs = 3LL * 1000 * 1000;             // happy face for 3 s
constexpr int64_t kRtcFallbackUs = 180LL * 1000 * 1000;       // use RTC if no internet time after 3 min
constexpr int64_t kImuPeriodUs = 40LL * 1000;                 // read motion sensor 25x per second
constexpr int kMotionMilliG = 150;                            // any movement (for boredom check-in)
constexpr int kShakeMilliG = 700;                             // strong deviation from 1 g = shake sample
constexpr int kShakeHits = 4;                                 // shake samples needed...
constexpr int64_t kShakeWindowUs = 1000LL * 1000;             // ...within 1 second
constexpr int64_t kTapDebounceUs = 250LL * 1000;              // ignore taps closer than this
constexpr int64_t kTapWindowUs = 2500LL * 1000;               // taps in this window add up
constexpr int kTapsForTickle = 4;                             // 4 quick taps = tickle
constexpr int32_t kRubTravelPx = 220;                         // rubbing finger this far = tickle
constexpr int64_t kBoredAfterUs = 60LL * 60 * 1000000;        // still + untouched for 60 min
constexpr int64_t kCheckinBackoffUs = 2LL * 60 * 60 * 1000000;  // then wait 2 h before trying again
constexpr int64_t kHungerStepUs = 15LL * 60 * 1000000;        // tummy -1 every 15 min awake
constexpr int64_t kDizzyCooldownUs = 4LL * 1000 * 1000;       // between dizzy faces
constexpr int64_t kTalkCooldownUs = 30LL * 1000 * 1000;       // between spoken tickle/dizzy reactions
constexpr int64_t kDizzyShowUs = 4LL * 1000 * 1000;           // dizzy face duration
constexpr uint32_t kToyHoldMs = 1200;                          // hold finger still this long = toys
// "Message Dad" goes through ntfy.sh. The private topic name is entered on Beebo's setup
// page (saved in NVS "beebo"/"ntfy"), never in the source code.
constexpr int kMaxMessagesPerDay = 15;

static const char* const kTag = "Beebo";

// ---------------------------------------------------------------------------
// PCF85063 real-time clock. Stores UTC. Every bus error is non-fatal.
// ---------------------------------------------------------------------------
class Pcf85063 {
public:
    static constexpr uint8_t kAddr = 0x51;

    bool Init(i2c_master_bus_handle_t bus) {
        if (bus == nullptr || i2c_master_probe(bus, kAddr, 50) != ESP_OK) {
            ESP_LOGW(kTag, "RTC not found at 0x%02X, continuing without it", kAddr);
            return false;
        }
        i2c_device_config_t cfg = {};
        cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        cfg.device_address = kAddr;
        cfg.scl_speed_hz = 400 * 1000;
        if (i2c_master_bus_add_device(bus, &cfg, &dev_) != ESP_OK) {
            dev_ = nullptr;
            return false;
        }
        ESP_LOGI(kTag, "RTC found");
        return true;
    }

    bool ok() const { return dev_ != nullptr; }

    // Returns false when the RTC is missing, lost power, or holds a bogus date.
    bool Read(time_t& out) {
        if (!dev_) return false;
        uint8_t reg = 0x04;
        uint8_t b[7] = {};
        if (i2c_master_transmit_receive(dev_, &reg, 1, b, sizeof(b), 100) != ESP_OK) return false;
        if (b[0] & 0x80) return false;  // OS flag: oscillator stopped, time invalid
        int sec = Bcd(b[0] & 0x7F), min = Bcd(b[1] & 0x7F), hour = Bcd(b[2] & 0x3F);
        int day = Bcd(b[3] & 0x3F), mon = Bcd(b[5] & 0x1F), year = 2000 + Bcd(b[6]);
        if (year < 2025 || mon < 1 || mon > 12 || day < 1 || day > 31) return false;
        out = (time_t)DaysFromCivil(year, mon, day) * 86400 + hour * 3600 + min * 60 + sec;
        return true;
    }

    void Write(time_t t) {
        if (!dev_) return;
        struct tm u;
        gmtime_r(&t, &u);
        uint8_t buf[8] = {
            0x04,
            ToBcd(u.tm_sec),  // writing seconds also clears the OS flag
            ToBcd(u.tm_min),
            ToBcd(u.tm_hour),
            ToBcd(u.tm_mday),
            (uint8_t)u.tm_wday,
            ToBcd(u.tm_mon + 1),
            ToBcd((u.tm_year + 1900) % 100),
        };
        if (i2c_master_transmit(dev_, buf, sizeof(buf), 100) == ESP_OK) {
            ESP_LOGI(kTag, "RTC updated");
        }
    }

private:
    i2c_master_dev_handle_t dev_ = nullptr;

    static int Bcd(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
    static uint8_t ToBcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

    // Days since 1970-01-01 for a proleptic Gregorian date (H. Hinnant's algorithm).
    static long DaysFromCivil(int y, int m, int d) {
        y -= m <= 2;
        const long era = (y >= 0 ? y : y - 399) / 400;
        const unsigned yoe = (unsigned)(y - era * 400);
        const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
        const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        return era * 146097 + (long)doe - 719468;
    }
};

// ---------------------------------------------------------------------------
// QMI8658 6-axis IMU (accelerometer only). Same setup as the CyberVoCat board.
// ---------------------------------------------------------------------------
class Qmi8658 {
public:
    bool Init(i2c_master_bus_handle_t bus) {
        if (bus == nullptr) return false;
        for (uint8_t addr : {uint8_t{0x6B}, uint8_t{0x6A}}) {
            if (i2c_master_probe(bus, addr, 50) != ESP_OK) continue;
            i2c_device_config_t cfg = {};
            cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
            cfg.device_address = addr;
            cfg.scl_speed_hz = 400 * 1000;
            if (i2c_master_bus_add_device(bus, &cfg, &dev_) != ESP_OK) {
                dev_ = nullptr;
                continue;
            }
            uint8_t id = 0;
            if (Read(0x00, &id, 1) == ESP_OK && id == 0x05 &&
                Write(0x02, 0x60) == ESP_OK &&   // auto-increment
                Write(0x03, 0x25) == ESP_OK &&   // +/-8 g, 250 Hz
                Write(0x08, 0x01) == ESP_OK) {   // accelerometer on
                ESP_LOGI(kTag, "IMU found at 0x%02X", addr);
                return true;
            }
            i2c_master_bus_rm_device(dev_);
            dev_ = nullptr;
        }
        ESP_LOGW(kTag, "IMU not found; shake reactions disabled");
        return false;
    }

    bool ok() const { return dev_ != nullptr; }

    // Milli-g on each axis.
    bool ReadAccel(int& x, int& y, int& z) {
        uint8_t d[6];
        if (!dev_ || Read(0x35, d, 6) != ESP_OK) return false;
        auto v = [&](int i) { return (int)(int16_t)(d[i] | (d[i + 1] << 8)) * 1000 / 4096; };
        x = v(0);
        y = v(2);
        z = v(4);
        return true;
    }

private:
    i2c_master_dev_handle_t dev_ = nullptr;
    esp_err_t Read(uint8_t reg, uint8_t* data, size_t len) {
        return i2c_master_transmit_receive(dev_, &reg, 1, data, len, 50);
    }
    esp_err_t Write(uint8_t reg, uint8_t value) {
        uint8_t b[2] = {reg, value};
        return i2c_master_transmit(dev_, b, 2, 50);
    }
};

// ---------------------------------------------------------------------------
// Companion behaviors.
// ---------------------------------------------------------------------------
class Companion {
public:
    // wake_screen: called on every touch/motion so the screen leaves power-save.
    void Start(i2c_master_bus_handle_t bus, lv_indev_t* touch, EyesDisplay* eyes,
               std::function<void()> wake_screen) {
        wake_screen_ = std::move(wake_screen);
        eyes_ = eyes;
        if (eyes_ && touch) eyes_->SetTouchInput(touch);
        setenv("TZ", kTimeZone, 1);
        tzset();

        rtc_.Init(bus);
        LoadState();

        if (imu_.Init(bus)) {
            esp_timer_create_args_t imu = {};
            imu.callback = [](void* arg) { static_cast<Companion*>(arg)->PollImu(); };
            imu.arg = this;
            imu.name = "beebo_imu";
            if (esp_timer_create(&imu, &imu_timer_) == ESP_OK) {
                esp_timer_start_periodic(imu_timer_, kImuPeriodUs);
            }
        }

        touch_ = touch;
        if (touch != nullptr) {
            lv_indev_add_event_cb(touch, &Companion::OnTouchEvent, LV_EVENT_PRESSED, this);
            lv_indev_add_event_cb(touch, &Companion::OnTouchEvent, LV_EVENT_PRESSING, this);
            lv_indev_add_event_cb(touch, &Companion::OnTouchEvent, LV_EVENT_RELEASED, this);
        } else {
            ESP_LOGW(kTag, "No touch input; petting disabled");
        }

        esp_timer_create_args_t tick = {};
        tick.callback = [](void* arg) {
            auto* self = static_cast<Companion*>(arg);
            Application::GetInstance().Schedule([self]() { self->Tick(); });
        };
        tick.arg = this;
        tick.name = "beebo_tick";
        if (esp_timer_create(&tick, &tick_timer_) == ESP_OK) {
            esp_timer_start_periodic(tick_timer_, kTickUs);
        }

        esp_timer_create_args_t face_end = {};
        face_end.callback = [](void* arg) {
            auto* self = static_cast<Companion*>(arg);
            Application::GetInstance().Schedule([self]() { self->EndFace(); });
        };
        face_end.arg = this;
        face_end.name = "beebo_face";
        esp_timer_create(&face_end, &face_timer_);

        esp_timer_create_args_t alarm = {};
        alarm.callback = [](void* arg) {
            auto* self = static_cast<Companion*>(arg);
            Application::GetInstance().Schedule([self]() { self->OnTimerDone(); });
        };
        alarm.arg = this;
        alarm.name = "beebo_timer";
        esp_timer_create(&alarm, &user_timer_);

        last_activity_us_ = esp_timer_get_time();
        RegisterTools();
        RegisterGroupedTools();
        spotify_.Register();
        ESP_LOGI(kTag, "Beebo companion started (bedtime %02d:00-%02d:00)", kBedHour, kWakeHour);
    }

private:
    Pcf85063 rtc_;
    Qmi8658 imu_;
    lv_indev_t* touch_ = nullptr;
    esp_timer_handle_t imu_timer_ = nullptr;
    esp_timer_handle_t tick_timer_ = nullptr;
    esp_timer_handle_t face_timer_ = nullptr;
    esp_timer_handle_t user_timer_ = nullptr;
    std::function<void()> wake_screen_;
    EyesDisplay* eyes_ = nullptr;
    Spotify spotify_;
    int theme_override_ = -1;  // -1 = pick by date
    int64_t last_message_us_ = 0;
    int messages_today_ = 0;
    int message_day_ = -1;

    // Wake-up alarm: plays Dad's song. Mode 0 off, 1 every day, 2 weekdays, 3 weekends.
    int alarm_hour_ = 7, alarm_min_ = 0, alarm_mode_ = 2;
    int alarm_fired_yday_ = -1;
    std::atomic<bool> song_playing_{false};
    std::atomic<bool> song_stop_{false};

    // Joy the pet: decay bookkeeping and reminders.
    int64_t last_joy_step_us_ = 0;
    int64_t last_joy_save_us_ = 0;
    int last_saved_joy_[4] = {-1, -1, -1, -1};
    int64_t last_joy_nudge_us_ = 0;
    // "Did you know" tips so Wade finds everything Beebo can do.
    int64_t last_tip_us_ = 0;
    int tip_index_ = 0;
    esp_timer_handle_t song_timer_ = nullptr;

    // IMU polling state (esp_timer task only).
    int shake_hits_ = 0;
    int64_t shake_window_start_us_ = 0;
    int64_t last_shake_us_ = 0;
    std::atomic<int64_t> last_motion_us_{0};

    // Touch state (LVGL task only).
    lv_point_t press_start_{0, 0};
    lv_point_t press_last_{0, 0};
    int32_t press_travel_ = 0;
    bool press_tickled_ = false;
    uint32_t press_ms_ = 0;
    bool press_opened_toys_ = false;

    // Main-task state.
    static inline std::atomic<bool> sntp_synced_{false};
    bool sntp_started_ = false;
    bool time_trusted_ = false;
    bool rtc_written_ = false;
    bool bedtime_known_ = false;
    std::atomic<bool> bedtime_{false};
    bool face_hold_ = false;  // a timed reaction face is showing
    int64_t last_pet_us_ = 0;
    int64_t tap_window_start_us_ = 0;
    int tap_count_ = 0;
    int64_t last_talk_us_ = 0;
    int64_t last_activity_us_ = 0;
    int64_t last_interaction_us_ = 0;  // real touches or conversations only (not boot, not motion)
    int64_t last_checkin_us_ = 0;
    std::string timer_label_;
    int64_t timer_end_us_ = 0;

    // Saved pet stats (NVS namespace "beebo").
    int treats_ = 0;
    int fullness_ = 70;      // 0..100, slowly drops while awake
    int64_t last_hunger_tick_us_ = 0;

    static bool IsIdle() {
        return Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
    }
    static bool IsSpeaking() {
        return Application::GetInstance().GetDeviceState() == kDeviceStateSpeaking;
    }
    static Display* GetDisplay() { return Board::GetInstance().GetDisplay(); }

    bool CanTalk(int64_t now) const {
        return IsIdle() && !bedtime_ && (last_talk_us_ == 0 || now - last_talk_us_ > kTalkCooldownUs);
    }

    // Start a short spoken reaction. The text is a stage direction the
    // personality prompt knows how to answer.
    void Say(const char* cue) {
        last_talk_us_ = esp_timer_get_time();
        Application::GetInstance().WakeWordInvoke(cue);
    }

    void HoldFace(const char* face, int64_t duration_us) {
        GetDisplay()->SetEmotion(face);
        face_hold_ = true;
        if (face_timer_) {
            esp_timer_stop(face_timer_);
            esp_timer_start_once(face_timer_, duration_us);
        }
    }

    void EndFace() {
        face_hold_ = false;
        if (IsIdle()) GetDisplay()->SetEmotion(bedtime_ ? "sleepy" : "neutral");
    }

    // ---- Saved state ----

    void LoadState() {
        Settings st("beebo", false);
        treats_ = st.GetInt("treats", 0);
        fullness_ = st.GetInt("fullness", 70);
        alarm_hour_ = st.GetInt("alarm_h", 7);
        alarm_min_ = st.GetInt("alarm_m", 0);
        alarm_mode_ = st.GetInt("alarm_mode", 2);
        tip_index_ = st.GetInt("tip_idx", 0);
        g_joy.food = st.GetInt("joy_food", 70);
        g_joy.fun = st.GetInt("joy_fun", 70);
        g_joy.energy = st.GetInt("joy_energy", 80);
        g_joy.sleeping = st.GetInt("joy_sleep", 0) != 0;
        g_joy.care_points = st.GetInt("joy_care", 0);
        joy_saved_epoch_ = st.GetInt("joy_epoch", 0);
    }
    int joy_saved_epoch_ = 0;

    void SaveJoy(bool force = false) {
        int now_vals[4] = {g_joy.food, g_joy.fun, g_joy.energy, g_joy.sleeping ? 1 : 0};
        bool changed = false;
        for (int i = 0; i < 4; i++) changed |= now_vals[i] != last_saved_joy_[i];
        if (!changed && !force) return;
        for (int i = 0; i < 4; i++) last_saved_joy_[i] = now_vals[i];
        Settings st("beebo", true);
        st.SetInt("joy_food", now_vals[0]);
        st.SetInt("joy_fun", now_vals[1]);
        st.SetInt("joy_energy", now_vals[2]);
        st.SetInt("joy_sleep", now_vals[3]);
        st.SetInt("joy_care", g_joy.care_points);
        st.SetInt("joy_epoch", (int)time(nullptr));
    }

    // Joy's needs change with time: awake she gets hungry, bored and tired;
    // asleep (her nap, or Beebo's bedtime) she rests and gets hungry slowly.
    void StepJoy(int minutes, bool night) {
        static int acc_food = 0, acc_fun = 0, acc_energy = 0;
        bool resting = night || g_joy.sleeping;
        acc_food += minutes;
        acc_fun += night ? 0 : minutes;
        acc_energy += minutes;
        int food_every = resting ? 45 : 20, fun_every = 15, energy_every = resting ? 3 : 30;
        while (acc_food >= food_every) { acc_food -= food_every; JoyPet::Add(g_joy.food, -1); }
        while (acc_fun >= fun_every) { acc_fun -= fun_every; JoyPet::Add(g_joy.fun, -1); }
        while (acc_energy >= energy_every) {
            acc_energy -= energy_every;
            JoyPet::Add(g_joy.energy, resting ? 1 : -1);
        }
        // A rested nap ends by itself in the daytime.
        if (g_joy.sleeping && !night && g_joy.energy >= 95) g_joy.sleeping = false;
    }

    // Catch up on time that passed while Beebo was switched off (gently:
    // never drops a need below 15 that way).
    void CatchUpJoy() {
        if (joy_saved_epoch_ <= 0) return;
        int mins = (int)((time(nullptr) - joy_saved_epoch_) / 60);
        joy_saved_epoch_ = 0;
        if (mins <= 0) return;
        if (mins > 3 * 24 * 60) mins = 3 * 24 * 60;
        int f = g_joy.food, u = g_joy.fun;
        StepJoy(mins, false);
        if (g_joy.food < 15) g_joy.food = f < 15 ? f : 15;
        if (g_joy.fun < 15) g_joy.fun = u < 15 ? u : 15;
    }

    static const char* NextTip(int i) {
        // Kept short: the AI server rejects long cue messages.
        static const char* const kTips[] = {
            "hold a finger still on your screen to open the toys",
            "the spinner and guitar strings in your toys",
            "the Newton's cradle in your toys",
            "tilt ball game: roll it into the green ring",
            "Joy needs food, fetch and naps in your toys",
            "pet Joy by rubbing her, tap her to jump",
            "your toy clock counts down to holidays",
            "ask you to play songs on his tablet",
            "ask you to set a timer",
            "you keep notes and a weekend to-do list",
            "ask you to message Dad, Mom or his sisters",
            "his wake-up alarm plays Dad's song",
            "earn treats by being active, plus a wish list",
            "ask for jokes, fun facts, kid news or movies",
            "ask you to change your eye colors",
        };
        constexpr int n = sizeof(kTips) / sizeof(kTips[0]);
        return kTips[((i % n) + n) % n];
    }

    // Occasionally, right after Wade has been playing with Beebo (so someone is
    // there to hear it), mention one feature he might not know about yet.
    void MaybeTip(int64_t now) {
        if (!CanTalk(now) || bedtime_ || (eyes_ && eyes_->ToysActive())) return;
        if (last_interaction_us_ == 0) return;  // nobody has played with Beebo since boot
        int64_t since_touch = now - last_interaction_us_;
        bool just_played = since_touch > 20LL * 1000000 && since_touch < 3LL * 60 * 1000000;
        if (!just_played) return;
        if (last_tip_us_ != 0 && now - last_tip_us_ < 150LL * 60 * 1000000) return;  // 2.5 hours
        last_tip_us_ = now;
        char cue[96];
        snprintf(cue, sizeof(cue), "(tip: %s)", NextTip(tip_index_));
        tip_index_++;
        Settings st("beebo", true);
        st.SetInt("tip_idx", tip_index_);
        Say(cue);
    }

    // If Joy really needs something, Beebo asks Wade to help her (every few hours at most).
    void MaybeJoyNudge(int64_t now) {
        if (!CanTalk(now) || bedtime_ || (eyes_ && eyes_->ToysActive())) return;
        if (last_joy_nudge_us_ != 0 && now - last_joy_nudge_us_ < 3LL * 3600 * 1000000) return;
        const char* need = nullptr;
        if (g_joy.food < 25) need = "hungry";
        else if (g_joy.fun < 25) need = "bored";
        if (need == nullptr) return;
        // Only when someone has been around recently.
        if (last_interaction_us_ == 0 || now - last_interaction_us_ > 20LL * 60 * 1000000) return;
        last_joy_nudge_us_ = now;
        char cue[64];
        snprintf(cue, sizeof(cue), "(Joy is %s: ask Wade to help her)", need);
        Say(cue);
    }
    void SaveAlarm() {
        Settings st("beebo", true);
        st.SetInt("alarm_h", alarm_hour_);
        st.SetInt("alarm_m", alarm_min_);
        st.SetInt("alarm_mode", alarm_mode_);
    }

    // ---- Dad's wake-up song ----
    // Played from its own task in ~4 s chunks: queuing audio blocks while the
    // speaker catches up, and checking between chunks lets a tap stop it.
    void PlaySong() {
        if (song_playing_.exchange(true)) return;
        song_stop_ = false;
        auto task = [](void* arg) {
            auto* self = static_cast<Companion*>(arg);
            auto& audio = Application::GetInstance().GetAudioService();
            for (size_t i = 0; i < kWakeSongChunkCount && !self->song_stop_; i++) {
                const auto& c = kWakeSongChunks[i];
                audio.PlaySound(std::string_view((const char*)kWakeSong + c.offset, c.size));
            }
            self->song_playing_ = false;
            vTaskDelete(nullptr);
        };
        if (xTaskCreate(task, "beebo_song", 6144, this, 3, nullptr) != pdPASS) {
            song_playing_ = false;
        }
    }
    void StopSong() {
        if (!song_playing_) return;
        song_stop_ = true;
        Application::GetInstance().GetAudioService().ResetDecoder();
    }
    static const char* AlarmModeName(int m) {
        static const char* const kNames[] = {"off", "every day", "weekdays", "weekends"};
        return (m >= 0 && m <= 3) ? kNames[m] : "off";
    }
    void CheckAlarm(const struct tm& lt) {
        if (alarm_mode_ == 0 || lt.tm_yday == alarm_fired_yday_) return;
        bool weekend = lt.tm_wday == 0 || lt.tm_wday == 6;
        if ((alarm_mode_ == 2 && weekend) || (alarm_mode_ == 3 && !weekend)) return;
        int now_min = lt.tm_hour * 60 + lt.tm_min, want = alarm_hour_ * 60 + alarm_min_;
        if (now_min < want || now_min > want + 2) return;  // fire within 2 minutes of the time
        alarm_fired_yday_ = lt.tm_yday;
        ESP_LOGI(kTag, "Wake-up alarm");
        bedtime_ = false;
        if (eyes_ && eyes_->ToysActive()) eyes_->CloseToys();
        if (auto* bl = Board::GetInstance().GetBacklight()) bl->RestoreBrightness();
        if (wake_screen_) wake_screen_();
        HoldFace("happy", 10LL * 1000 * 1000);
        last_activity_us_ = esp_timer_get_time();
        if (IsIdle()) PlaySong();
    }
    void SaveState() {
        Settings st("beebo", true);
        st.SetInt("treats", treats_);
        st.SetInt("fullness", fullness_);
    }

    // ---- Touch (LVGL task) ----

    static void OnTouchEvent(lv_event_t* e) {
        auto* self = static_cast<Companion*>(lv_event_get_user_data(e));
        lv_indev_t* indev = lv_event_get_indev(e);
        if (indev == nullptr) indev = self->touch_;
        lv_point_t p = {0, 0};
        if (indev) lv_indev_get_point(indev, &p);

        lv_event_code_t code = lv_event_get_code(e);
        EyesDisplay* eyes = self->eyes_;

        // Toy mode: the toys read the touchscreen themselves each frame.
        if (eyes && eyes->ToysActive()) {
            if (code == LV_EVENT_PRESSED) {
                Application::GetInstance().Schedule([self]() { self->Touched(); });
            } else if (code == LV_EVENT_RELEASED) {
                self->press_opened_toys_ = false;
            }
            return;
        }
        if (code == LV_EVENT_RELEASED) {
            self->press_opened_toys_ = false;
            return;
        }

        if (code == LV_EVENT_PRESSED) {
            self->press_ms_ = lv_tick_get();
            self->press_opened_toys_ = false;
            self->press_start_ = self->press_last_ = p;
            self->press_travel_ = 0;
            self->press_tickled_ = false;
            Application::GetInstance().Schedule([self]() { self->OnTap(); });
            return;
        }
        // PRESSING: add up how far the finger has rubbed back and forth.
        self->press_travel_ += abs(p.x - self->press_last_.x) + abs(p.y - self->press_last_.y);
        self->press_last_ = p;
        // Holding a finger still opens the fidget toys (not at bedtime).
        if (eyes && !self->press_tickled_ && self->press_travel_ < 25 && !self->bedtime_ &&
            lv_tick_get() - self->press_ms_ > kToyHoldMs) {
            self->press_opened_toys_ = true;
            eyes->toys().Open(-1);
            return;
        }
        if (!self->press_tickled_ && self->press_travel_ > kRubTravelPx) {
            self->press_tickled_ = true;
            Application::GetInstance().Schedule([self]() { self->OnTickle(); });
        }
    }

    // ---- IMU (esp_timer task) ----

    void PollImu() {
        int x, y, z;
        if (!imu_.ReadAccel(x, y, z)) return;
        int64_t now = esp_timer_get_time();
        // Deviation of total acceleration from 1 g: near 0 at rest, large when shaken.
        float mag = sqrtf((float)x * x + (float)y * y + (float)z * z);
        int dev = (int)fabsf(mag - 1000.0f);
        g_accel_x = x;
        g_accel_y = y;
        if (dev > kMotionMilliG) last_motion_us_ = now;
        if (dev > kShakeMilliG) {
            if (now - shake_window_start_us_ > kShakeWindowUs) {
                shake_window_start_us_ = now;
                shake_hits_ = 0;
            }
            if (++shake_hits_ >= kShakeHits && now - last_shake_us_ > kDizzyCooldownUs) {
                last_shake_us_ = now;
                shake_hits_ = 0;
                Application::GetInstance().Schedule([this]() { OnShake(); });
            }
        }
    }

    // ---- Reactions (main task) ----

    void Touched() {
        last_activity_us_ = esp_timer_get_time();
        last_interaction_us_ = last_activity_us_;
        if (wake_screen_) wake_screen_();
    }

    void OnTap() {
        Touched();
        if (song_playing_) {  // a tap turns the wake-up song off
            StopSong();
            HoldFace("happy", kPetShowUs);
            return;
        }
        if (IsSpeaking()) return;  // don't fight the talking face
        int64_t now = esp_timer_get_time();
        if (now - last_pet_us_ < kTapDebounceUs) return;
        last_pet_us_ = now;

        if (now - tap_window_start_us_ > kTapWindowUs) {
            tap_window_start_us_ = now;
            tap_count_ = 0;
        }
        tap_count_++;

        if (tap_count_ >= kTapsForTickle) {
            tap_count_ = 0;
            OnTickle();
            return;
        }
        if (bedtime_) {
            HoldFace("relaxed", kPetShowUs);  // content and quiet at night
            return;
        }
        HoldFace(tap_count_ >= 2 ? "laughing" : "happy", kPetShowUs);
        if (IsIdle()) Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
    }

    void OnTickle() {
        Touched();
        if (IsSpeaking()) return;
        int64_t now = esp_timer_get_time();
        if (bedtime_) {
            HoldFace("relaxed", kPetShowUs);
            return;
        }
        HoldFace("laughing", kPetShowUs + kPetShowUs);
        if (CanTalk(now)) {
            Say("(tickles you)");
        } else if (IsIdle()) {
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        }
    }

    void OnShake() {
        Touched();
        if (IsSpeaking()) return;
        ESP_LOGI(kTag, "Shaken! Dizzy time");
        HoldFace("dizzy", kDizzyShowUs);
        if (bedtime_) return;  // quiet at night: just the face
        int64_t now = esp_timer_get_time();
        if (CanTalk(now)) {
            Say("(shakes you around really hard)");
        } else if (IsIdle()) {
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_VIBRATION);
        }
    }

    void OnTimerDone() {
        std::string label = timer_label_.empty() ? std::string("timer") : timer_label_;
        timer_end_us_ = 0;
        timer_label_.clear();
        if (wake_screen_) wake_screen_();
        HoldFace("surprised", kPetShowUs);
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
        std::string cue = "(your " + label + " timer just finished)";
        last_talk_us_ = esp_timer_get_time();
        Application::GetInstance().WakeWordInvoke(cue);
    }

    // ---- Housekeeping every kTickUs (main task) ----

    void Tick() {
        int64_t now = esp_timer_get_time();

        // Being carried around counts as activity for the boredom check-in.
        int64_t moved = last_motion_us_.load();
        if (moved > last_activity_us_) last_activity_us_ = moved;
        if (!IsIdle()) last_activity_us_ = now;  // talking counts too
        if (!IsIdle() && now - last_talk_us_ > 15LL * 1000000) last_interaction_us_ = now;

        // Internet time once the device is online (idle means connected and activated).
        if (!sntp_started_ && IsIdle()) {
            esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
            cfg.sync_cb = [](struct timeval*) { sntp_synced_ = true; };
            if (esp_netif_sntp_init(&cfg) == ESP_OK) {
                sntp_started_ = true;
                ESP_LOGI(kTag, "SNTP started");
            }
        }
        if (sntp_synced_ && !rtc_written_) {
            time_trusted_ = true;
            rtc_written_ = true;
            rtc_.Write(time(nullptr));
        }
        // Offline fallback: no internet time after a few minutes, trust the RTC.
        if (!time_trusted_ && now > kRtcFallbackUs) {
            time_t t;
            if (rtc_.Read(t)) {
                struct timeval tv = {.tv_sec = t, .tv_usec = 0};
                settimeofday(&tv, nullptr);
                time_trusted_ = true;
                ESP_LOGI(kTag, "Using RTC time (offline)");
            }
        }

        // Show a countdown while a timer runs.
        if (timer_end_us_ > now) {
            int left = (int)((timer_end_us_ - now) / 1000000);
            char buf[48];
            snprintf(buf, sizeof(buf), "%s %d:%02d", timer_label_.c_str(), left / 60, left % 60);
            GetDisplay()->ShowNotification(buf, (int)(kTickUs / 1000) + 500);
        }

        if (!time_trusted_) return;

        time_t t = time(nullptr);
        struct tm local;
        localtime_r(&t, &local);
        bool should_sleep = kBedHour > kWakeHour
                                ? (local.tm_hour >= kBedHour || local.tm_hour < kWakeHour)
                                : (local.tm_hour >= kBedHour && local.tm_hour < kWakeHour);
        auto* backlight = Board::GetInstance().GetBacklight();
        CatchUpJoy();
        if (last_joy_step_us_ == 0) last_joy_step_us_ = now;
        if (now - last_joy_step_us_ >= 60LL * 1000000) {
            int mins = (int)((now - last_joy_step_us_) / (60LL * 1000000));
            last_joy_step_us_ += mins * 60LL * 1000000;
            StepJoy(mins, should_sleep);
        }
        if (now - last_joy_save_us_ > 5LL * 60 * 1000000) {
            last_joy_save_us_ = now;
            SaveJoy();
        }
        CheckAlarm(local);
        // Up early with the alarm: stay awake for the rest of the morning.
        if (alarm_fired_yday_ == local.tm_yday && local.tm_hour < kWakeHour) should_sleep = false;

        if (!bedtime_known_) {
            bedtime_known_ = true;  // first reading after boot: adopt quietly
            bedtime_ = should_sleep;
        } else if (should_sleep && !bedtime_) {
            bedtime_ = true;
            ESP_LOGI(kTag, "Bedtime");
        } else if (!should_sleep && bedtime_) {
            bedtime_ = false;
            ESP_LOGI(kTag, "Good morning");
            if (backlight) backlight->RestoreBrightness();
            if (IsIdle() && !face_hold_ && !song_playing_) {
                GetDisplay()->SetEmotion("happy");
                Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
            }
            last_activity_us_ = now;
            return;
        }

        UpdateTheme(local);
        if (bedtime_ && eyes_ && eyes_->ToysActive()) eyes_->CloseToys();

        if (bedtime_) {
            if (IsIdle() && !face_hold_) {
                GetDisplay()->SetEmotion("sleepy");
                if (backlight && backlight->brightness() > kBedtimeBrightness) {
                    backlight->SetBrightness(kBedtimeBrightness);
                }
            }
            return;
        }

        // Tummy slowly empties while awake (about 4 points an hour).
        if (last_hunger_tick_us_ == 0) last_hunger_tick_us_ = now;
        if (now - last_hunger_tick_us_ > kHungerStepUs) {
            last_hunger_tick_us_ = now;
            if (fullness_ > 0) {
                fullness_--;
                SaveState();
            }
        }

        MaybeJoyNudge(now);
        MaybeTip(now);

        // Boredom check-in: sitting still and untouched for a long while.
        if (IsIdle() && now - last_activity_us_ > kBoredAfterUs &&
            (last_checkin_us_ == 0 || now - last_checkin_us_ > kCheckinBackoffUs)) {
            last_checkin_us_ = now;
            last_activity_us_ = now;
            ESP_LOGI(kTag, "Boredom check-in");
            if (wake_screen_) wake_screen_();
            Say("(you have been sitting still for a long time and want Wade to come play)");
        }
    }

    // ---- Holiday and season themes ----

    static int EasterDayOfYear(int y, int& mon, int& day) {
        int a = y % 19, b = y / 100, c = y % 100, d = b / 4, e = b % 4;
        int f = (b + 8) / 25, g = (b - f + 1) / 3, h = (19 * a + b - d - g + 15) % 30;
        int i = c / 4, k = c % 4, l = (32 + 2 * e + 2 * i - h - k) % 7;
        int m = (a + 11 * h + 22 * l) / 451;
        mon = (h + l - 7 * m + 114) / 31;  // 3 = March, 4 = April
        day = ((h + l - 7 * m + 114) % 31) + 1;
        return 0;
    }

    static int ThemeForDate(const struct tm& lt) {
        int mon = lt.tm_mon + 1, day = lt.tm_mday;
        auto doy = [&lt](int m, int d) {
            struct tm t = {};
            t.tm_year = lt.tm_year;
            t.tm_mon = m - 1;
            t.tm_mday = d;
            t.tm_hour = 12;
            mktime(&t);
            return t.tm_yday;
        };
        int today = lt.tm_yday;
        if ((mon == 12 && day == 31) || (mon == 1 && day == 1)) return EyesDisplay::kThemeNewYear;
        if (mon == 12 && day <= 30) return EyesDisplay::kThemeChristmas;
        if (mon == 2 && day >= 7 && day <= 14) return EyesDisplay::kThemeValentine;
        if (mon == 1 || mon == 2) return EyesDisplay::kThemeWinter;
        if (mon == 3 && day >= 14 && day <= 17) return EyesDisplay::kThemeStPatrick;
        int em, ed;
        EasterDayOfYear(lt.tm_year + 1900, em, ed);
        int easter = doy(em, ed);
        if (today >= easter - 7 && today <= easter) return EyesDisplay::kThemeEaster;
        if (mon == 7 && day <= 4) return EyesDisplay::kThemeJuly4;
        if (mon == 10 && day >= 15) return EyesDisplay::kThemeHalloween;
        if (mon == 11) {
            struct tm nov1 = {};
            nov1.tm_year = lt.tm_year;
            nov1.tm_mon = 10;
            nov1.tm_mday = 1;
            nov1.tm_hour = 12;
            mktime(&nov1);
            int thanks = 1 + (4 - nov1.tm_wday + 7) % 7 + 21;
            if (day >= thanks - 3 && day <= thanks + 1) return EyesDisplay::kThemeThanksgiving;
        }
        return EyesDisplay::kThemeNone;
    }

    void UpdateTheme(const struct tm& lt) {
        if (eyes_ == nullptr) return;
        eyes_->SetHolidayTheme(theme_override_ >= 0 ? theme_override_ : ThemeForDate(lt));
    }

    // ---- Notes / to-do helpers (one item per line in NVS) ----

    static std::string CleanItem(std::string item, size_t max_len = 80) {
        for (auto& c : item) {
            if (c == '\n' || c == '\r') c = ' ';
        }
        if (item.size() > max_len) item.resize(max_len);
        return item;
    }

    static std::string NumberedList(const std::string& list) {
        std::string out;
        int n = 0;
        size_t pos = 0;
        while (pos < list.size()) {
            size_t nl = list.find('\n', pos);
            if (nl == std::string::npos) nl = list.size();
            if (nl > pos) out += std::to_string(++n) + ". " + list.substr(pos, nl - pos) + "\n";
            pos = nl + 1;
        }
        return out;
    }

    static ReturnValue ListAdd(const char* key, const std::string& raw, const char* what) {
        std::string item = CleanItem(raw);
        if (item.empty()) return std::string("nothing to add");
        Settings st("beebo", true);
        std::string list = st.GetString(key, "");
        if (list.size() + item.size() > 1500) return std::string("the ") + what + " is full";
        list += item + "\n";
        st.SetString(key, list);
        return std::string("added to the ") + what + ": " + item;
    }

    static ReturnValue ListRemove(const char* key, int number, const char* what) {
        Settings st("beebo", true);
        std::string list = st.GetString(key, ""), out, removed;
        int n = 0;
        size_t pos = 0;
        while (pos < list.size()) {
            size_t nl = list.find('\n', pos);
            if (nl == std::string::npos) nl = list.size();
            if (nl > pos) {
                std::string line = list.substr(pos, nl - pos);
                if (++n == number) {
                    removed = line;
                } else {
                    out += line + "\n";
                }
            }
            pos = nl + 1;
        }
        if (removed.empty()) return std::string("there is no number ") + std::to_string(number);
        st.SetString(key, out);
        return std::string("checked off from the ") + what + ": " + removed;
    }

    // Who Wade can message, the words he might use, and the setup page key
    // holding that person's private ntfy topic.
    struct FamilyMember {
        const char* name;
        const char* words[4];
        const char* key;
    };
    static constexpr FamilyMember kFamily[] = {
        {"Dad (Matt)", {"dad", "matt", "daddy", "father"}, "ntfy"},
        {"Mom (Alyson)", {"mom", "alyson", "mommy", "mother"}, "ntfy_mom"},
        {"Catherine", {"catherine", "cat", "cathy", ""}, "ntfy_cath"},
        {"Ellen", {"ellen", "elle", "", ""}, "ntfy_ellen"},
    };

    ReturnValue MessageFamily(std::string who, const std::string& raw) {
        for (auto& c : who) c = (char)tolower((unsigned char)c);
        const FamilyMember* to = nullptr;
        for (const auto& m : kFamily) {
            for (const char* w : m.words) {
                if (w[0] && who.find(w) != std::string::npos) to = &m;
            }
            if (to) break;
        }
        if (to == nullptr) return std::string("who should get it: Dad, Mom, Catherine or Ellen?");
        int64_t now = esp_timer_get_time();
        time_t t = time(nullptr);
        struct tm lt;
        localtime_r(&t, &lt);
        if (lt.tm_yday != message_day_) {
            message_day_ = lt.tm_yday;
            messages_today_ = 0;
        }
        if (last_message_us_ != 0 && now - last_message_us_ < 60LL * 1000000) {
            return std::string("just sent one; wait a minute before sending another");
        }
        if (messages_today_ >= kMaxMessagesPerDay) {
            return std::string("that's enough messages for today; tell them in person");
        }
        std::string topic;
        {
            Settings st("beebo", false);
            topic = st.GetString(to->key, "");
        }
        if (topic.empty()) {
            return std::string("messages to ") + to->name +
                   " aren't set up yet; ask Dad to open Beebo's setup page";
        }
        std::string text = CleanItem(raw, 200);
        if (text.empty()) return std::string("what should the message say?");
        auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);
        http->SetTimeout(8000);
        http->SetHeader("Title", "Message from Wade (via Beebo)");
        http->SetHeader("Tags", "dog");
        http->SetHeader("Content-Type", "text/plain");
        http->SetContent(std::string(text));
        if (auto opened = http->Open("POST", "https://ntfy.sh/" + UrlEncode(topic)); !opened) {
            return std::string("couldn't send the message right now");
        }
        auto status = http->GetStatusCode();
        http->Close();
        if (!status || *status != 200) return std::string("couldn't send the message right now");
        last_message_us_ = now;
        messages_today_++;
        return std::string("sent to ") + to->name + "'s phone: " + text;
    }

    // ---- Tools the AI can use during a conversation ----

    // The AI server allows at most 32 tools in total, so related actions share
    // one tool with an "action" argument. These hold the individual actions.
    std::map<std::string, ToolCallback> subs_;

    ToolResult RunSub(const std::string& group, std::string action,
                      const std::map<std::string, std::string>& aliases, const PropertyList& props) {
        for (auto& c : action) c = (char)tolower((unsigned char)c);
        std::string key;
        for (const auto& [word, sub] : aliases) {
            if (action.find(word) != std::string::npos) {
                key = sub;
                break;
            }
        }
        auto it = subs_.find(key);
        if (it == subs_.end()) return std::string("unknown action for ") + group;
        return it->second(props);
    }

    void RegisterGroupedTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool(
            "self.beebo.timer",
            "Countdown timer on Beebo's screen (homework, chores, brushing teeth, a game); Beebo "
            "chimes when it ends. action: start or cancel. minutes 1-120, label: short name like "
            "'homework'. A new timer replaces the old one.",
            PropertyList({Property("action", kPropertyTypeString),
                          Property("minutes", kPropertyTypeInteger, 5, 1, 120),
                          Property("label", kPropertyTypeString, std::string("timer"))}),
            [this](const PropertyList& props) -> ToolResult {
                return RunSub("timer", props["action"].value<std::string>(),
                              {{"cancel", "timer_cancel"}, {"stop", "timer_cancel"}, {"start", "timer_start"},
                               {"set", "timer_start"}}, props);
            });
        mcp.AddTool(
            "self.beebo.wishlist",
            "Wade's wish list of gift or shopping ideas for Mom and Dad (never buys anything). "
            "action: add, read or clear. item: the idea, for add.",
            PropertyList({Property("action", kPropertyTypeString),
                          Property("item", kPropertyTypeString, std::string(""))}),
            [this](const PropertyList& props) -> ToolResult {
                return RunSub("wishlist", props["action"].value<std::string>(),
                              {{"add", "wishlist_add"}, {"read", "wishlist_read"}, {"list", "wishlist_read"},
                               {"clear", "wishlist_clear"}}, props);
            });
        mcp.AddTool(
            "self.beebo.notes",
            "Wade's notes (ideas, reminders, things to remember). action: add, read or delete. "
            "note: the text, for add. number: which note, for delete.",
            PropertyList({Property("action", kPropertyTypeString),
                          Property("note", kPropertyTypeString, std::string("")),
                          Property("number", kPropertyTypeInteger, 1, 1, 100)}),
            [this](const PropertyList& props) -> ToolResult {
                return RunSub("notes", props["action"].value<std::string>(),
                              {{"add", "notes_add"}, {"save", "notes_add"}, {"read", "notes_read"},
                               {"list", "notes_read"}, {"delete", "notes_delete"}, {"remove", "notes_delete"}},
                              props);
            });
        mcp.AddTool(
            "self.beebo.todo",
            "Wade's to-do list (weekend plans, chores). action: add, read or done. item: the "
            "thing to do, for add. number: which item, for done (consider a reward for chores "
            "and active things).",
            PropertyList({Property("action", kPropertyTypeString),
                          Property("item", kPropertyTypeString, std::string("")),
                          Property("number", kPropertyTypeInteger, 1, 1, 100)}),
            [this](const PropertyList& props) -> ToolResult {
                return RunSub("todo", props["action"].value<std::string>(),
                              {{"add", "todo_add"}, {"read", "todo_read"}, {"list", "todo_read"},
                               {"done", "todo_done"}, {"check", "todo_done"}, {"finish", "todo_done"}},
                              props);
            });
        mcp.AddTool(
            "self.beebo.alarm",
            "Wade's wake-up alarm, which plays Dad's song 'Eyes Open Wide'. action: set, get or "
            "play_song (play the song now; say one short line first, a tap stops it). For set: "
            "hour 0-23 and minute 0-59 (Central time), days: every day, weekdays, weekends or off. "
            "Only change it when Wade or a parent asks.",
            PropertyList({Property("action", kPropertyTypeString),
                          Property("hour", kPropertyTypeInteger, 7, 0, 23),
                          Property("minute", kPropertyTypeInteger, 0, 0, 59),
                          Property("days", kPropertyTypeString, std::string("weekdays"))}),
            [this](const PropertyList& props) -> ToolResult {
                return RunSub("alarm", props["action"].value<std::string>(),
                              {{"song", "play_wake_song"}, {"play", "play_wake_song"}, {"set", "alarm_set"},
                               {"change", "alarm_set"}, {"off", "alarm_set"}, {"get", "alarm_get"},
                               {"check", "alarm_get"}}, props);
            });
        mcp.AddTool(
            "self.beebo.joy",
            "Joy, Beebo's blonde wiener dog pet who lives in his toys (food, fun and energy "
            "0-100). action: status, feed, play or nap. Wade usually looks after her on the "
            "screen (Feed, Play fetch, Nap, petting), which is more fun, so suggest that too.",
            PropertyList({Property("action", kPropertyTypeString, std::string("status"))}),
            [this](const PropertyList& props) -> ToolResult {
                return RunSub("joy", props["action"].value<std::string>(),
                              {{"status", "joy_status"}, {"check", "joy_status"}, {"how", "joy_status"},
                               {"feed", "joy_care"}, {"food", "joy_care"}, {"play", "joy_care"},
                               {"nap", "joy_care"}, {"sleep", "joy_care"}}, props);
            });
    }

    void RegisterTools() {
        auto& mcp = McpServer::GetInstance();
        auto sub = [this](const std::string& name, const std::string&, const PropertyList&,
                          ToolCallback cb) { subs_[name] = std::move(cb); };

        mcp.AddTool(
            "self.beebo.toys",
            "Open or close Beebo's fidget toys on his screen. toy: spinner, strings, cradle "
            "(Newton's cradle), ball (tilt to roll it), joy (Joy the wiener dog), clock, or close. "
            "Wade can also hold a finger still on the screen to open them. Not at bedtime.",
            PropertyList({Property("toy", kPropertyTypeString)}),
            [this](const PropertyList& props) -> ReturnValue {
                if (eyes_ == nullptr) return std::string("toys unavailable");
                std::string toy = props["toy"].value<std::string>();
                for (auto& c : toy) c = (char)tolower((unsigned char)c);
                if (toy == "close" || toy == "off" || toy == "eyes") {
                    eyes_->CloseToys();
                    return std::string("toys closed");
                }
                if (bedtime_) return std::string("it's bedtime, no toys now");
                static const char* kKeys[] = {"spin", "string", "cradle", "ball", "joy", "clock"};
                int kind = 0;
                for (int i = 0; i < Toys::kCount; i++) {
                    if (toy.find(kKeys[i]) != std::string::npos) kind = i;
                }
                eyes_->OpenToys(kind);
                return std::string("opened the ") + Toys::Name(kind) +
                       " toy. Tap the bottom of the screen to switch toys, hold still to close.";
            });

        mcp.AddTool(
            "self.beebo.set_theme",
            "Change Beebo's eye colors for fun. theme: auto (follows the holidays and seasons), "
            "normal, christmas, winter, new year, valentine, st patrick, easter, july 4th, "
            "halloween or thanksgiving.",
            PropertyList({Property("theme", kPropertyTypeString)}),
            [this](const PropertyList& props) -> ReturnValue {
                std::string want = props["theme"].value<std::string>();
                for (auto& c : want) c = (char)tolower((unsigned char)c);
                if (want == "auto") {
                    theme_override_ = -1;
                } else {
                    theme_override_ = -2;
                    for (int i = 0; i <= EyesDisplay::kThemeThanksgiving; i++) {
                        if (want.find(EyesDisplay::ThemeName(i)) != std::string::npos ||
                            (i == EyesDisplay::kThemeJuly4 && want.find("july") != std::string::npos)) {
                            theme_override_ = i;
                        }
                    }
                    if (theme_override_ == -2) {
                        theme_override_ = -1;
                        return std::string("unknown theme");
                    }
                }
                time_t t = time(nullptr);
                struct tm lt;
                localtime_r(&t, &lt);
                UpdateTheme(lt);
                return std::string("theme set to ") + want;
            });

        sub("notes_add", "Save a note for Wade (an idea, a reminder, something to remember).",
            PropertyList({Property("note", kPropertyTypeString)}),
            [](const PropertyList& props) -> ReturnValue {
                return ListAdd("notes", props["note"].value<std::string>(), "notes");
            });
        sub("notes_read", "Read Wade's saved notes (numbered).", PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                Settings st("beebo", false);
                std::string l = NumberedList(st.GetString("notes", ""));
                return l.empty() ? std::string("no notes yet") : l;
            });
        sub("notes_delete", "Delete one of Wade's notes by its number.",
            PropertyList({Property("number", kPropertyTypeInteger, 1, 100)}),
            [](const PropertyList& props) -> ReturnValue {
                return ListRemove("notes", props["number"].value<int>(), "notes");
            });

        sub("todo_add",
            "Add something to Wade's to-do list (weekend plans, chores, things to do).",
            PropertyList({Property("item", kPropertyTypeString)}),
            [](const PropertyList& props) -> ReturnValue {
                return ListAdd("todo", props["item"].value<std::string>(), "to-do list");
            });
        sub("todo_read", "Read Wade's to-do list (numbered).", PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                Settings st("beebo", false);
                std::string l = NumberedList(st.GetString("todo", ""));
                return l.empty() ? std::string("the to-do list is empty") : l;
            });
        sub("todo_done",
            "Check off (remove) a finished item from Wade's to-do list by its number. Consider a "
            "reward if it was a chore or something active.",
            PropertyList({Property("number", kPropertyTypeInteger, 1, 100)}),
            [](const PropertyList& props) -> ReturnValue {
                return ListRemove("todo", props["number"].value<int>(), "to-do list");
            });

        sub("joy_status",
            "Check on Joy, Beebo's blonde wiener dog pet who lives in his toys: her food, fun and "
            "energy (0-100) and mood. Wade looks after her on the screen (Feed, Play fetch, Nap, "
            "petting).",
            PropertyList(), [](const PropertyList&) -> ReturnValue {
                char buf[160];
                snprintf(buf, sizeof(buf), "Joy is %s. food %d, fun %d, energy %d, care points %d",
                         g_joy.Mood(), g_joy.food.load(), g_joy.fun.load(), g_joy.energy.load(),
                         g_joy.care_points.load());
                return std::string(buf);
            });

        sub("joy_care",
            "When Wade asks you to look after Joy by voice. action: feed, play or nap. Feeding on "
            "the screen is more fun, so suggest that too.",
            PropertyList({Property("action", kPropertyTypeString)}),
            [this](const PropertyList& props) -> ReturnValue {
                std::string a = props["action"].value<std::string>();
                if (a.find("feed") != std::string::npos || a.find("food") != std::string::npos) {
                    g_joy.Feed(15);
                } else if (a.find("nap") != std::string::npos || a.find("sleep") != std::string::npos) {
                    g_joy.sleeping = true;
                } else {
                    if (g_joy.energy < 10) return std::string("Joy is too tired to play; she needs a nap");
                    g_joy.sleeping = false;
                    g_joy.Play(10, 4);
                }
                SaveJoy(true);
                return std::string("done. Joy is now ") + g_joy.Mood();
            });

        sub("alarm_set",
            "Set Wade's wake-up alarm, which plays Dad's song 'Eyes Open Wide'. hour 0-23 and "
            "minute 0-59 (Central time). days: every day, weekdays, weekends or off. Only when "
            "Wade or a parent asks.",
            PropertyList({Property("hour", kPropertyTypeInteger, 0, 23),
                          Property("minute", kPropertyTypeInteger, 0, 59),
                          Property("days", kPropertyTypeString, std::string("weekdays"))}),
            [this](const PropertyList& props) -> ReturnValue {
                std::string days = props["days"].value<std::string>();
                for (auto& c : days) c = (char)tolower((unsigned char)c);
                int mode = 2;
                if (days.find("off") != std::string::npos || days.find("no") == 0) mode = 0;
                else if (days.find("every") != std::string::npos || days.find("daily") != std::string::npos) mode = 1;
                else if (days.find("weekend") != std::string::npos) mode = 3;
                alarm_hour_ = props["hour"].value<int>();
                alarm_min_ = props["minute"].value<int>();
                alarm_mode_ = mode;
                alarm_fired_yday_ = -1;
                SaveAlarm();
                if (mode == 0) return std::string("wake-up alarm is off");
                char buf[80];
                snprintf(buf, sizeof(buf), "wake-up alarm set for %d:%02d %s, %s",
                         alarm_hour_ % 12 == 0 ? 12 : alarm_hour_ % 12, alarm_min_,
                         alarm_hour_ < 12 ? "AM" : "PM", AlarmModeName(mode));
                return std::string(buf);
            });

        sub("alarm_get", "Tell when Wade's wake-up alarm is set for.", PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                if (alarm_mode_ == 0) return std::string("the wake-up alarm is off");
                char buf[80];
                snprintf(buf, sizeof(buf), "the wake-up alarm is %d:%02d %s, %s",
                         alarm_hour_ % 12 == 0 ? 12 : alarm_hour_ % 12, alarm_min_,
                         alarm_hour_ < 12 ? "AM" : "PM", AlarmModeName(alarm_mode_));
                return std::string(buf);
            });

        sub("play_wake_song",
            "Play Dad's song 'Eyes Open Wide' on Beebo's speaker right now (it's Wade's wake-up "
            "song). A tap on the screen stops it. Say one short line first, then stop talking.",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                // Start after Beebo finishes his sentence so the song isn't cut off.
                esp_timer_create_args_t args = {};
                args.callback = [](void* arg) {
                    auto* self = static_cast<Companion*>(arg);
                    Application::GetInstance().Schedule([self]() {
                        if (IsIdle()) self->PlaySong();
                    });
                };
                args.arg = this;
                args.name = "beebo_song_go";
                if (song_timer_ == nullptr) esp_timer_create(&args, &song_timer_);
                if (song_timer_) {
                    esp_timer_stop(song_timer_);
                    esp_timer_start_once(song_timer_, 6LL * 1000 * 1000);
                }
                return std::string("the song will start in a few seconds when you're done talking");
            });

        mcp.AddTool(
            "self.beebo.message_family",
            "Text a short message from Wade to Dad, Mom, Catherine or Ellen's phone. Only when "
            "Wade asks. Tell him exactly what was sent.",
            PropertyList({Property("person", kPropertyTypeString),
                          Property("message", kPropertyTypeString)}),
            [this](const PropertyList& props) -> ReturnValue {
                return MessageFamily(props["person"].value<std::string>(),
                                     props["message"].value<std::string>());
            });

        mcp.AddTool(
            "self.beebo.show_feeling",
            "Show a feeling with Beebo's eyes for a few seconds. feeling: happy, laughing, "
            "loving, sad, surprised, thinking, sleepy, dizzy, angry, winking or neutral.",
            PropertyList({Property("feeling", kPropertyTypeString)}),
            [this](const PropertyList& props) -> ReturnValue {
                std::string f = props["feeling"].value<std::string>();
                static const char* kOk[] = {"happy", "laughing", "loving", "sad", "surprised",
                                            "thinking", "sleepy", "dizzy", "angry", "winking",
                                            "neutral"};
                for (auto* k : kOk) {
                    if (f == k) {
                        GetDisplay()->SetEmotion(k);
                        return std::string("showing ") + k;
                    }
                }
                return std::string("unknown feeling; use happy, laughing, loving, sad, surprised, "
                                   "thinking, sleepy, dizzy, angry, winking or neutral");
            });

        mcp.AddTool(
            "self.beebo.reward",
            "Celebrate when Wade finishes a real-world mission or does something active, kind or "
            "responsible (jumping jacks, cleaning up, finishing homework, playing outside). Beebo "
            "does a happy dance and Wade earns one treat point, saved on Beebo. Returns the new "
            "total. Only use it after Wade says he actually did it.",
            PropertyList({Property("reason", kPropertyTypeString)}),
            [this](const PropertyList& props) -> ReturnValue {
                treats_++;
                SaveState();
                HoldFace("loving", kPetShowUs + kPetShowUs);
                Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
                ESP_LOGI(kTag, "Reward: %s", props["reason"].value<std::string>().c_str());
                return std::string("Wade now has ") + std::to_string(treats_) + " treat points";
            });

        mcp.AddTool(
            "self.beebo.feed",
            "Wade gives Beebo a pretend snack or meal. Fills Beebo's tummy (0 = starving, "
            "100 = stuffed). Returns how full Beebo is now.",
            PropertyList({Property("food", kPropertyTypeString)}),
            [this](const PropertyList& props) -> ReturnValue {
                fullness_ = fullness_ + 35 > 100 ? 100 : fullness_ + 35;
                SaveState();
                HoldFace("happy", kPetShowUs);
                return std::string("Yum, ") + props["food"].value<std::string>() +
                       "! Tummy is now " + std::to_string(fullness_) + "/100 full";
            });

        mcp.AddTool(
            "self.beebo.get_status",
            "Get Beebo's status: local time and date, whether it is bedtime, how full Beebo's "
            "tummy is, Wade's treat points, any running timer, and battery level.",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                char when[48] = "unknown";
                if (time_trusted_) {
                    time_t t = time(nullptr);
                    struct tm lt;
                    localtime_r(&t, &lt);
                    strftime(when, sizeof(when), "%A %B %d, %I:%M %p", &lt);
                }
                std::string out = std::string("time: ") + when;
                out += bedtime_ ? "; it is bedtime" : "; awake time";
                out += "; tummy " + std::to_string(fullness_) + "/100";
                out += "; Wade's treat points " + std::to_string(treats_);
                int64_t now = esp_timer_get_time();
                if (timer_end_us_ > now) {
                    out += "; timer '" + timer_label_ + "' has " +
                           std::to_string((int)((timer_end_us_ - now) / 1000000)) + "s left";
                }
                int level = 0;
                bool charging = false, discharging = false;
                if (Board::GetInstance().GetBatteryLevel(level, charging, discharging)) {
                    out += "; battery " + std::to_string(level) + "%";
                    if (charging) out += " (charging)";
                }
                return out;
            });

        sub("timer_start",
            "Start a countdown timer shown on Beebo's screen (for homework, chores, brushing "
            "teeth, a game). Beebo chimes and says so when it ends. minutes 1-120, label is a "
            "short name like 'homework'. Starting a new timer replaces the old one.",
            PropertyList({Property("minutes", kPropertyTypeInteger, 1, 120),
                          Property("label", kPropertyTypeString)}),
            [this](const PropertyList& props) -> ReturnValue {
                int minutes = props["minutes"].value<int>();
                timer_label_ = props["label"].value<std::string>();
                if (timer_label_.size() > 20) timer_label_.resize(20);
                if (!user_timer_) return std::string("timer unavailable");
                esp_timer_stop(user_timer_);
                esp_timer_start_once(user_timer_, (uint64_t)minutes * 60 * 1000000ULL);
                timer_end_us_ = esp_timer_get_time() + (int64_t)minutes * 60 * 1000000LL;
                return std::to_string(minutes) + " minute " + timer_label_ + " timer started";
            });

        sub("timer_cancel", "Cancel the running countdown timer.", PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                if (user_timer_) esp_timer_stop(user_timer_);
                timer_end_us_ = 0;
                timer_label_.clear();
                return std::string("timer cancelled");
            });

        sub("wishlist_add",
            "Save a gift or shopping idea to Wade's wish list for Mom and Dad to look at later. "
            "Never buys anything.",
            PropertyList({Property("item", kPropertyTypeString)}),
            [](const PropertyList& props) -> ReturnValue {
                std::string item = props["item"].value<std::string>();
                for (auto& c : item) {
                    if (c == '\n') c = ' ';
                }
                if (item.size() > 60) item.resize(60);
                Settings st("beebo", true);
                std::string list = st.GetString("wish", "");
                if (list.size() + item.size() > 1200) {
                    return std::string("the wish list is full; ask Dad to clear it");
                }
                list += item + "\n";
                st.SetString("wish", list);
                return std::string("added '") + item + "' to Wade's wish list";
            });

        sub("wishlist_read", "Read Wade's saved wish list (one item per line).",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                Settings st("beebo", false);
                std::string list = st.GetString("wish", "");
                return list.empty() ? std::string("the wish list is empty") : list;
            });

        sub("wishlist_clear",
            "Erase Wade's whole wish list. Only when Mom or Dad asks for it.", PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                Settings st("beebo", true);
                st.SetString("wish", "");
                return std::string("wish list cleared");
            });
    }
};

}  // namespace beebo

#endif  // BEEBO_COMPANION_H_
