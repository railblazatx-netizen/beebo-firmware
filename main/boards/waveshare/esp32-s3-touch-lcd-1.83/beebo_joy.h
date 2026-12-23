// Joy, Beebo's blonde wiener dog friend, as a Tamagotchi-style pet.
// Wade keeps her fed, played with and rested. She never dies: if she is
// neglected she just gets sad and sleepy until Wade looks after her again.
//
// The numbers are shared between the toy screen (LVGL task) and the
// companion (main task), so they are atomics. The companion saves them.

#ifndef BEEBO_JOY_H_
#define BEEBO_JOY_H_

#include <atomic>
#include <cstring>

namespace beebo {

struct JoyPet {
    std::atomic<int> food{70};    // 0 starving .. 100 full
    std::atomic<int> fun{70};     // 0 bored .. 100 happy
    std::atomic<int> energy{80};  // 0 exhausted .. 100 rested
    std::atomic<bool> sleeping{false};
    std::atomic<int> care_points{0};  // goes up every time Wade looks after her

    static int Clamp(int v) { return v < 0 ? 0 : (v > 100 ? 100 : v); }
    static void Add(std::atomic<int>& a, int d) { a = Clamp(a.load() + d); }

    void Feed(int amount) {
        Add(food, amount);
        care_points++;
    }
    void Play(int amount, int tire) {
        Add(fun, amount);
        Add(energy, -tire);
        care_points++;
    }

    // Short mood for the screen and for Beebo to talk about.
    const char* Mood() const {
        if (sleeping) return "sleeping";
        int f = food, u = fun, e = energy;
        if (f < 20 && u < 20) return "sad";
        if (f < 30) return "hungry";
        if (e < 20) return "sleepy";
        if (u < 30) return "bored";
        if (f > 60 && u > 60 && e > 40) return "happy";
        return "okay";
    }
    const char* MoodLine() const {
        const char* m = Mood();
        if (!strcmp(m, "sleeping")) return "Joy is napping... zzz";
        if (!strcmp(m, "sad")) return "Joy is sad. Feed & play!";
        if (!strcmp(m, "hungry")) return "Joy is hungry!";
        if (!strcmp(m, "sleepy")) return "Joy is sleepy. Nap?";
        if (!strcmp(m, "bored")) return "Joy wants to play!";
        if (!strcmp(m, "happy")) return "Joy is happy!";
        return "Joy";
    }
};

inline JoyPet g_joy;

}  // namespace beebo

#endif  // BEEBO_JOY_H_
