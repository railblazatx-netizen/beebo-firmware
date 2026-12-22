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
    void Start(i2c_master_bus_handle_t bus, lv_indev_t* touch, std::function<void()> wake_screen) {
        wake_screen_ = std::move(wake_screen);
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

    // Main-task state.
    static inline std::atomic<bool> sntp_synced_{false};
    bool sntp_started_ = false;
    bool time_trusted_ = false;
    bool rtc_written_ = false;
    bool bedtime_known_ = false;
    bool bedtime_ = false;
    bool face_hold_ = false;  // a timed reaction face is showing
    int64_t last_pet_us_ = 0;
    int64_t tap_window_start_us_ = 0;
    int tap_count_ = 0;
    int64_t last_talk_us_ = 0;
    int64_t last_activity_us_ = 0;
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

        if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
            self->press_start_ = self->press_last_ = p;
            self->press_travel_ = 0;
            self->press_tickled_ = false;
            Application::GetInstance().Schedule([self]() { self->OnTap(); });
            return;
        }
        // PRESSING: add up how far the finger has rubbed back and forth.
        self->press_travel_ += abs(p.x - self->press_last_.x) + abs(p.y - self->press_last_.y);
        self->press_last_ = p;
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
        if (wake_screen_) wake_screen_();
    }

    void OnTap() {
        Touched();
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
            if (IsIdle() && !face_hold_) {
                GetDisplay()->SetEmotion("happy");
                Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
            }
            last_activity_us_ = now;
            return;
        }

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

    // ---- Tools the AI can use during a conversation ----

    void RegisterTools() {
        auto& mcp = McpServer::GetInstance();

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

        mcp.AddTool(
            "self.beebo.timer_start",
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

        mcp.AddTool(
            "self.beebo.timer_cancel", "Cancel the running countdown timer.", PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                if (user_timer_) esp_timer_stop(user_timer_);
                timer_end_us_ = 0;
                timer_label_.clear();
                return std::string("timer cancelled");
            });

        mcp.AddTool(
            "self.beebo.wishlist_add",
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

        mcp.AddTool(
            "self.beebo.wishlist_read", "Read Wade's saved wish list (one item per line).",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                Settings st("beebo", false);
                std::string list = st.GetString("wish", "");
                return list.empty() ? std::string("the wish list is empty") : list;
            });

        mcp.AddTool(
            "self.beebo.wishlist_clear",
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
