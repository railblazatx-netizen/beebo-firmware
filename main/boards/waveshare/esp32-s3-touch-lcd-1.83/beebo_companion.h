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

namespace beebo {

// ---- Settings (change these, rebuild, reflash) ----
constexpr const char* kTimeZone = "CST6CDT,M3.2.0,M11.1.0";  // US Central with DST
constexpr int kBedHour = 22;                                  // 10:00 PM
constexpr int kWakeHour = 7;                                  // 7:00 AM
constexpr uint8_t kBedtimeBrightness = 8;                     // percent
constexpr int64_t kTickUs = 20LL * 1000 * 1000;               // housekeeping every 20 s
constexpr int64_t kPetShowUs = 3LL * 1000 * 1000;             // happy face for 3 s
constexpr int64_t kPetDebounceUs = 1200LL * 1000;             // ignore taps closer than 1.2 s
constexpr int64_t kRubWindowUs = 4LL * 1000 * 1000;           // taps within 4 s count as a rub
constexpr int64_t kRtcFallbackUs = 180LL * 1000 * 1000;       // use RTC if no internet time after 3 min
constexpr int64_t kImuPeriodUs = 60LL * 1000;                 // read motion sensor ~16x per second
constexpr int kJoltMilliG = 1500;                             // sample-to-sample change counted as a jolt
constexpr int kJoltsForShake = 3;                             // jolts needed...
constexpr int64_t kShakeWindowUs = 1200LL * 1000;             // ...within this window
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
    // wake_screen: called on every pet so the screen leaves power-save.
    void Start(i2c_master_bus_handle_t bus, lv_indev_t* touch, std::function<void()> wake_screen) {
        wake_screen_ = std::move(wake_screen);
        setenv("TZ", kTimeZone, 1);
        tzset();

        rtc_.Init(bus);

        if (imu_.Init(bus)) {
            esp_timer_create_args_t imu = {};
            imu.callback = [](void* arg) { static_cast<Companion*>(arg)->PollImu(); };
            imu.arg = this;
            imu.name = "beebo_imu";
            if (esp_timer_create(&imu, &imu_timer_) == ESP_OK) {
                esp_timer_start_periodic(imu_timer_, kImuPeriodUs);
            }
        }

        if (touch != nullptr) {
            lv_indev_add_event_cb(touch, &Companion::OnTouchEvent, LV_EVENT_PRESSED, this);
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

        esp_timer_create_args_t pet_end = {};
        pet_end.callback = [](void* arg) {
            auto* self = static_cast<Companion*>(arg);
            Application::GetInstance().Schedule([self]() { self->EndPet(); });
        };
        pet_end.arg = this;
        pet_end.name = "beebo_pet";
        esp_timer_create(&pet_end, &pet_timer_);

        ESP_LOGI(kTag, "Beebo companion started (bedtime %02d:00-%02d:00)", kBedHour, kWakeHour);
    }

private:
    Pcf85063 rtc_;
    Qmi8658 imu_;
    esp_timer_handle_t imu_timer_ = nullptr;
    // IMU polling state (esp_timer task only).
    bool have_prev_ = false;
    int px_ = 0, py_ = 0, pz_ = 0;
    int jolts_ = 0;
    int64_t jolt_window_start_us_ = 0;
    int64_t last_shake_us_ = 0;
    // Main-task state.
    int64_t last_talk_us_ = 0;
    std::function<void()> wake_screen_;
    esp_timer_handle_t tick_timer_ = nullptr;
    esp_timer_handle_t pet_timer_ = nullptr;

    static inline std::atomic<bool> sntp_synced_{false};
    bool sntp_started_ = false;
    bool time_trusted_ = false;
    bool rtc_written_ = false;
    bool bedtime_known_ = false;
    bool bedtime_ = false;
    bool petting_ = false;
    int64_t last_pet_us_ = 0;
    int64_t rub_start_us_ = 0;
    int rub_count_ = 0;

    static bool IsIdle() {
        return Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
    }

    static Display* GetDisplay() { return Board::GetInstance().GetDisplay(); }

    // LVGL task context: only hand off to the main task.
    static void OnTouchEvent(lv_event_t* e) {
        auto* self = static_cast<Companion*>(lv_event_get_user_data(e));
        Application::GetInstance().Schedule([self]() { self->OnPet(); });
    }

    // esp_timer task: read the accelerometer and detect a vigorous shake.
    void PollImu() {
        int x, y, z;
        if (!imu_.ReadAccel(x, y, z)) return;
        int64_t now = esp_timer_get_time();
        if (have_prev_) {
            int delta = abs(x - px_) + abs(y - py_) + abs(z - pz_);
            if (delta > kJoltMilliG) {
                if (now - jolt_window_start_us_ > kShakeWindowUs) {
                    jolt_window_start_us_ = now;
                    jolts_ = 0;
                }
                if (++jolts_ >= kJoltsForShake && now - last_shake_us_ > kDizzyCooldownUs) {
                    last_shake_us_ = now;
                    jolts_ = 0;
                    Application::GetInstance().Schedule([this]() { OnShake(); });
                }
            }
        }
        px_ = x;
        py_ = y;
        pz_ = z;
        have_prev_ = true;
    }

    // ---- Main-task handlers ----

    void OnShake() {
        if (wake_screen_) wake_screen_();
        if (!IsIdle()) return;  // never interrupt a conversation
        ESP_LOGI(kTag, "Shaken! Dizzy time");

        GetDisplay()->SetEmotion("dizzy");
        petting_ = true;  // reuse the timed-face logic to return to normal
        if (pet_timer_) {
            esp_timer_stop(pet_timer_);
            esp_timer_start_once(pet_timer_, kDizzyShowUs);
        }
        if (bedtime_) return;  // quiet at night: just the face

        Application::GetInstance().PlaySound(Lang::Sounds::OGG_VIBRATION);

        // Every so often, let Beebo say something silly about it.
        int64_t now = esp_timer_get_time();
        if (last_talk_us_ == 0 || now - last_talk_us_ > kTalkCooldownUs) {
            last_talk_us_ = now;
            Application::GetInstance().WakeWordInvoke("(shakes you around really hard)");
        }
    }

    void OnPet() {
        if (wake_screen_) wake_screen_();
        if (!IsIdle()) return;  // never interrupt a conversation

        int64_t now = esp_timer_get_time();
        if (now - last_pet_us_ < kPetDebounceUs) return;
        last_pet_us_ = now;

        if (now - rub_start_us_ > kRubWindowUs) {
            rub_start_us_ = now;
            rub_count_ = 0;
        }
        rub_count_++;

        const char* face;
        bool tickled = false;
        if (bedtime_) {
            face = "relaxed";  // sleepy contentment, no sound at night
        } else {
            // One tap = happy, quick taps = laughing, 3+ quick taps = tickled (giggles out loud).
            face = rub_count_ >= 2 ? "laughing" : "happy";
            tickled = rub_count_ >= 3;
            if (!tickled) Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        }
        GetDisplay()->SetEmotion(face);

        if (tickled && (last_talk_us_ == 0 || now - last_talk_us_ > kTalkCooldownUs)) {
            last_talk_us_ = now;
            rub_count_ = 0;
            Application::GetInstance().WakeWordInvoke("(tickles you)");
            return;
        }
        petting_ = true;

        if (pet_timer_) {
            esp_timer_stop(pet_timer_);
            esp_timer_start_once(pet_timer_, kPetShowUs);
        }
    }

    void EndPet() {
        petting_ = false;
        if (IsIdle()) {
            GetDisplay()->SetEmotion(bedtime_ ? "sleepy" : "neutral");
        }
    }

    void Tick() {
        int64_t now = esp_timer_get_time();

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

        if (!time_trusted_) return;

        time_t t = time(nullptr);
        struct tm local;
        localtime_r(&t, &local);
        bool should_sleep = kBedHour > kWakeHour
                                ? (local.tm_hour >= kBedHour || local.tm_hour < kWakeHour)
                                : (local.tm_hour >= kBedHour && local.tm_hour < kWakeHour);

        auto* backlight = Board::GetInstance().GetBacklight();

        if (!bedtime_known_) {
            // First trusted reading after boot: adopt the state quietly (no chime).
            bedtime_known_ = true;
            bedtime_ = should_sleep;
        } else if (should_sleep && !bedtime_) {
            bedtime_ = true;
            ESP_LOGI(kTag, "Bedtime");
        } else if (!should_sleep && bedtime_) {
            bedtime_ = false;
            ESP_LOGI(kTag, "Good morning");
            if (backlight) backlight->RestoreBrightness();
            if (IsIdle() && !petting_) {
                GetDisplay()->SetEmotion("happy");
                Application::GetInstance().PlaySound(Lang::Sounds::OGG_SUCCESS);
            }
            return;
        }

        // Keep the sleepy look applied while idle; conversations may change it.
        if (bedtime_ && IsIdle() && !petting_) {
            GetDisplay()->SetEmotion("sleepy");
            if (backlight && backlight->brightness() > kBedtimeBrightness) {
                backlight->SetBrightness(kBedtimeBrightness);
            }
        }
    }
};

}  // namespace beebo

#endif  // BEEBO_COMPANION_H_
