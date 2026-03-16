// ============================================================
// takumi_killer_r34_2026_bb_v2 - C++ Implementation
// Replaces GTunerPro GPC script using gcdapi.dll directly
// ============================================================

#include <windows.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")  // for timeBeginPeriod / timeEndPeriod
#include <stdio.h>
#include <conio.h>
#include <stdint.h>
#include <string.h>
#include <thread>
#include <atomic>
#include <mutex>
#include <functional>
#include <chrono>

#define GCAPI_DIRECT
#include "gcapi.h"

// ============================================================
// DLL function pointers
// ============================================================
GCDAPI_Load         gcdapi_Load = NULL;
GCDAPI_Unload       gcdapi_Unload = NULL;
GCAPI_IsConnected   gcapi_IsConnected = NULL;
GCAPI_GetFWVer      gcapi_GetFWVer = NULL;
GCAPI_Read          gcapi_Read = NULL;
GCAPI_Write         gcapi_Write = NULL;
GCAPI_GetTimeVal    gcapi_GetTimeVal = NULL;
GCAPI_CalcPressTime gcapi_CalcPressTime = NULL;

bool InitDLL() {
    HINSTANCE hDll = LoadLibrary(TEXT("gcdapi.dll"));
    if (!hDll) {
        DWORD err = GetLastError();
        char msg[512] = { 0 };
        FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
            NULL, err, 0, msg, sizeof(msg) - 1, NULL);
        printf("[ERROR] Cannot load gcdapi.dll (Error %u): %s\n", err, msg);
        return false;
    }
    gcdapi_Load = (GCDAPI_Load)GetProcAddress(hDll, "gcdapi_Load");
    gcdapi_Unload = (GCDAPI_Unload)GetProcAddress(hDll, "gcdapi_Unload");
    gcapi_IsConnected = (GCAPI_IsConnected)GetProcAddress(hDll, "gcapi_IsConnected");
    gcapi_GetFWVer = (GCAPI_GetFWVer)GetProcAddress(hDll, "gcapi_GetFWVer");
    gcapi_Read = (GCAPI_Read)GetProcAddress(hDll, "gcapi_Read");
    gcapi_Write = (GCAPI_Write)GetProcAddress(hDll, "gcapi_Write");
    gcapi_GetTimeVal = (GCAPI_GetTimeVal)GetProcAddress(hDll, "gcapi_GetTimeVal");
    gcapi_CalcPressTime = (GCAPI_CalcPressTime)GetProcAddress(hDll, "gcapi_CalcPressTime");
    if (!gcdapi_Load || !gcdapi_Unload || !gcapi_IsConnected || !gcapi_GetFWVer ||
        !gcapi_Read || !gcapi_Write || !gcapi_GetTimeVal || !gcapi_CalcPressTime) {
        printf("[ERROR] Failed to resolve one or more DLL functions\n");
        return false;
    }
    if (!gcdapi_Load()) {
        printf("[ERROR] gcdapi_Load() returned false\n");
        return false;
    }
    printf("[OK] gcdapi.dll loaded\n");
    return true;
}

// ============================================================
// Sensitivity scaling
// GPC sensitivity(button, NOT_USE, n): n=6 -> 60%, n=4 -> 40%
// ============================================================
int8_t ApplySensitivity(int8_t rawValue, int sensitivity) {
    int scaled = (int)rawValue * sensitivity / 10;
    if (scaled > 100) scaled = 100;
    if (scaled < -100) scaled = -100;
    return (int8_t)scaled;
}

// ============================================================
// Combo engine
//
// dirty[] is the key fix for analog axes like RY:
//   - CSET marks dirty[slot]=true for ONE tick
//   - CHOLD marks dirty[slot]=true on EVERY ms for the full duration
//   - MergeCombo checks dirty[], not value!=0
// This means explicit zero writes (e.g. L2=0) are honoured,
// and analog holds (RY=15 for 800ms) never bleed passthrough.
// ============================================================
struct ComboState {
    std::atomic<bool> running{ false };
    std::thread       thread;
    int8_t            output[GCAPI_OUTPUT_TOTAL];
    bool              dirty[GCAPI_OUTPUT_TOTAL];
    std::mutex        mtx;

    ComboState() {
        memset(output, 0, sizeof(output));
        memset(dirty, 0, sizeof(dirty));
    }
    ComboState(const ComboState&) = delete;
    ComboState& operator=(const ComboState&) = delete;
};

// Wait ms milliseconds. Returns false if combo was stopped early.
static bool ComboWait(ComboState& c, int ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (c.running.load()) {
        if (std::chrono::steady_clock::now() >= end) return true;
        Sleep(1); // accurate to 1ms after timeBeginPeriod(1)
    }
    return false;
}

// Set a slot once (good for buttons — they only need one tick).
static void ComboSet(ComboState& c, int button, int8_t value) {
    std::lock_guard<std::mutex> lk(c.mtx);
    c.output[button] = value;
    c.dirty[button] = true;
}

// Hold a slot for the ENTIRE duration of ms milliseconds.
// Re-marks dirty every 1ms so the main loop NEVER sees passthrough
// for this slot during the wait — fixes analog axes like RY=15
// that must stay constant across many 20ms main-loop ticks.
static bool ComboHold(ComboState& c, int button, int8_t value, int ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (c.running.load()) {
        {
            std::lock_guard<std::mutex> lk(c.mtx);
            c.output[button] = value;
            c.dirty[button] = true;
        }
        if (std::chrono::steady_clock::now() >= end) return true;
        Sleep(1); // accurate to 1ms after timeBeginPeriod(1)
    }
    return false;
}

// Hold TWO slots simultaneously for the full duration.
// Use when two analog values must both stay locked during the same wait
// (e.g. R2=100 AND RY=15 during an 800ms phase).
static bool ComboHold2(ComboState& c, int btn1, int8_t val1, int btn2, int8_t val2, int ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (c.running.load()) {
        {
            std::lock_guard<std::mutex> lk(c.mtx);
            c.output[btn1] = val1; c.dirty[btn1] = true;
            c.output[btn2] = val2; c.dirty[btn2] = true;
        }
        if (std::chrono::steady_clock::now() >= end) return true;
        Sleep(1);
    }
    return false;
}

// Hold THREE slots simultaneously for the full duration.
static bool ComboHold3(ComboState& c, int btn1, int8_t val1, int btn2, int8_t val2, int btn3, int8_t val3, int ms) {
    auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (c.running.load()) {
        {
            std::lock_guard<std::mutex> lk(c.mtx);
            c.output[btn1] = val1; c.dirty[btn1] = true;
            c.output[btn2] = val2; c.dirty[btn2] = true;
            c.output[btn3] = val3; c.dirty[btn3] = true;
        }
        if (std::chrono::steady_clock::now() >= end) return true;
        Sleep(1);
    }
    return false;
}

// Macros — use CSET for buttons, CHOLD for analog axes that must stay locked
#define CSET(btn, val)       ComboSet(c, btn, (int8_t)(val))
#define CWAIT(ms)            if (!ComboWait(c, ms)) return
#define CHOLD(btn, val, ms)  if (!ComboHold(c, btn, (int8_t)(val), ms)) return
#define CHOLD2(b1,v1,b2,v2,ms)        if (!ComboHold2(c,b1,(int8_t)(v1),b2,(int8_t)(v2),ms)) return
#define CHOLD3(b1,v1,b2,v2,b3,v3,ms)  if (!ComboHold3(c,b1,(int8_t)(v1),b2,(int8_t)(v2),b3,(int8_t)(v3),ms)) return

static void combo_run(ComboState& c, std::function<void(ComboState&)> fn) {
    if (c.running.exchange(true)) return;
    if (c.thread.joinable()) c.thread.join();
    c.thread = std::thread([&c, fn]() {
        fn(c);
        std::lock_guard<std::mutex> lk(c.mtx);
        memset(c.output, 0, sizeof(c.output));
        memset(c.dirty, 0, sizeof(c.dirty));
        c.running = false;
        });
}

static void combo_stop(ComboState& c) {
    c.running = false;
}

// ============================================================
// Merge: copies combo output into main write buffer.
// Uses dirty[] so zero-writes and multi-tick analog holds work.
// ============================================================
static void MergeCombo(int8_t* output, ComboState& c) {
    if (!c.running.load()) return;
    std::lock_guard<std::mutex> lk(c.mtx);
    for (int i = 0; i < GCAPI_OUTPUT_TOTAL; i++) {
        if (c.dirty[i]) {
            output[i] = c.output[i];
            c.dirty[i] = false;
        }
    }
    memset(c.output, 0, sizeof(c.output));
}

// ============================================================
// combo Turbo_1 — L2 rapid fire while L2 held
// ============================================================
void Combo_Turbo1(ComboState& c) {
    while (c.running.load()) {
        CHOLD(PS4_L2, 6, 10);
        CHOLD(PS4_L2, 0, 10);
    }
}

// ============================================================
// combo Turbo_2 — L2 pulse while R1 held
// ============================================================
void Combo_Turbo2(ComboState& c) {
    while (c.running.load()) {
        CHOLD(PS4_L2, 80, 50);
        CHOLD(PS4_L2, 0, 100);
    }
}

// ============================================================
// combo maxcmb — one-shot on CIRCLE release, stopped by SQUARE
//
// CHOLD is used everywhere RY=15 must stay locked.
// Pattern for each step that has both a button and RY:
//   CSET(button, val);     <- sets button for next merge tick
//   CHOLD(PS4_RY, 15, N);  <- holds RY=15 for the full N ms wait
// ============================================================
void Combo_Max(ComboState& c) {

    // --- Reset R2 ---
    CHOLD(PS4_R2, 0, 35);

    // --- Phase 1: R2 + RY held simultaneously ---
    CHOLD2(PS4_R2, 100, PS4_RY, 15, 800);

    CHOLD3(PS4_R1, 100, PS4_R2, 100, PS4_RY, 15, 50);

    CHOLD2(PS4_R2, 100, PS4_RY, 15, 200);

    // --- Phase 2: 4 cycles — R2 + L2 alternation + RY held ---
    CHOLD3(PS4_L2, 0, PS4_R2, 100, PS4_RY, 15, 85);
    CHOLD3(PS4_L2, 80, PS4_R2, 100, PS4_RY, 15, 50);

    CHOLD3(PS4_L2, 0, PS4_R2, 100, PS4_RY, 15, 85);
    CHOLD3(PS4_L2, 80, PS4_R2, 100, PS4_RY, 15, 50);

    CHOLD3(PS4_L2, 0, PS4_R2, 100, PS4_RY, 15, 85);
    CHOLD3(PS4_L2, 80, PS4_R2, 100, PS4_RY, 15, 50);

    CHOLD3(PS4_L2, 0, PS4_R2, 100, PS4_RY, 15, 85);
    CHOLD3(PS4_L2, 80, PS4_R2, 100, PS4_RY, 15, 50);

    CHOLD(PS4_R2, 100, 50);
    CHOLD2(PS4_R1, 100, PS4_L2, 80, 50);

    // --- Phase 3: 2 cycles with RY, then 8 cycles without ---
    CHOLD3(PS4_L2, 0, PS4_R2, 100, PS4_RY, 15, 85);
    CHOLD3(PS4_L2, 80, PS4_R2, 100, PS4_RY, 15, 50);

    CHOLD3(PS4_L2, 0, PS4_R2, 100, PS4_RY, 15, 85);
    CHOLD3(PS4_L2, 80, PS4_R2, 100, PS4_RY, 15, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD(PS4_R2, 100, 50);
    CHOLD2(PS4_R1, 100, PS4_L2, 80, 50);

    // --- Phase 4: 9 cycles ---
    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD(PS4_L2, 80, 50); // note: no R2 in original for this step

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD(PS4_R2, 100, 50);
    CHOLD2(PS4_R1, 100, PS4_L2, 80, 50);

    // --- Phase 5: 16 cycles ---
    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD2(PS4_L2, 0, PS4_R2, 100, 85);
    CHOLD2(PS4_L2, 80, PS4_R2, 100, 50);

    CHOLD(PS4_R2, 100, 50);
    CHOLD2(PS4_R1, 100, PS4_L2, 80, 50);

    // Combo ends naturally
}

// ============================================================
// Edge detection
// ============================================================
static bool event_press(int btn, const GCAPI_REPORT& report, const int8_t* prev) {
    return (report.input[btn].value != 0) && (prev[btn] == 0);
}

static bool event_release(int btn, const GCAPI_REPORT& report, const int8_t* prev) {
    return (report.input[btn].value == 0) && (prev[btn] != 0);
}

// ============================================================
// Main
// ============================================================
int main() {
    printf("============================================\n");
    printf("  takumi_killer_r34_2026_bb_v2\n");
    printf("  GPC -> C++ via gcdapi.dll\n");
    printf("============================================\n\n");

    // Set Windows timer resolution to 1ms.
    // Default is 15.6ms which makes CWAIT(10) actually wait ~15ms.
    // This must be called before any Sleep() or combo waits.
    timeBeginPeriod(1);

    if (!InitDLL()) {
        printf("Press any key to exit...\n");
        _getch();
        return 1;
    }

    if (!gcapi_IsConnected()) {
        printf("[WARN] Titan One not detected. Waiting for connection...\n");
    }
    else {
        printf("[OK] Titan One connected | FW: %u\n", gcapi_GetFWVer());
    }

    printf("\n[INFO] Running. Press ESC to quit.\n\n");

    ComboState turbo1, turbo2, maxcmb;
    int8_t prevVal[GCAPI_INPUT_TOTAL] = { 0 };
    GCAPI_REPORT report = { 0 };
    int8_t output[GCAPI_OUTPUT_TOTAL] = { 0 };
    bool appRunning = true;

    while (appRunning) {

        if (_kbhit()) {
            if (_getch() == 27) { appRunning = false; break; }
        }

        if (!gcapi_IsConnected()) { Sleep(500); continue; }
        if (!gcapi_Read(&report)) { Sleep(20);  continue; }

        // Passthrough
        memset(output, 0, sizeof(output));
        for (int i = 0; i < GCAPI_INPUT_TOTAL && i < GCAPI_OUTPUT_TOTAL; i++)
            output[i] = report.input[i].value;

        // Sensitivity
        output[PS4_L2] = ApplySensitivity(report.input[PS4_L2].value, 6);
        output[PS4_R2] = ApplySensitivity(report.input[PS4_R2].value, 4);

        // Events
        if (event_release(PS4_CIRCLE, report, prevVal)) {
            combo_run(maxcmb, Combo_Max);
            printf("[EVENT] CIRCLE released -> maxcmb started\n");
        }
        if (event_press(PS4_SQUARE, report, prevVal)) {
            combo_stop(maxcmb);
            printf("[EVENT] SQUARE pressed -> maxcmb stopped\n");
        }

        if (report.input[PS4_L2].value != 0) combo_run(turbo1, Combo_Turbo1);
        else                                  combo_stop(turbo1);

        if (report.input[PS4_R1].value != 0) combo_run(turbo2, Combo_Turbo2);
        else                                  combo_stop(turbo2);

        // Merge combos (priority: maxcmb > turbo2 > turbo1)
        MergeCombo(output, turbo1);
        MergeCombo(output, turbo2);
        MergeCombo(output, maxcmb);

        gcapi_Write(output);

        for (int i = 0; i < GCAPI_INPUT_TOTAL; i++)
            prevVal[i] = report.input[i].value;

        // High-resolution fixed-rate tick.
        // Sleeping a fixed 20ms drifts over time — instead we sleep
        // only the REMAINING time until the next 20ms boundary.
        static auto nextTick = std::chrono::steady_clock::now();
        nextTick += std::chrono::milliseconds(20);
        auto now = std::chrono::steady_clock::now();
        if (nextTick > now) {
            auto sleepMs = std::chrono::duration_cast<std::chrono::milliseconds>(nextTick - now).count();
            if (sleepMs > 0) Sleep((DWORD)sleepMs);
        }
        else {
            nextTick = std::chrono::steady_clock::now(); // catch up if we fell behind
        }
    }

    // Cleanup
    combo_stop(turbo1);
    combo_stop(turbo2);
    combo_stop(maxcmb);
    Sleep(200);
    if (turbo1.thread.joinable()) turbo1.thread.join();
    if (turbo2.thread.joinable()) turbo2.thread.join();
    if (maxcmb.thread.joinable()) maxcmb.thread.join();

    if (gcapi_IsConnected()) {
        int8_t zeros[GCAPI_OUTPUT_TOTAL] = { 0 };
        gcapi_Write(zeros);
        Sleep(50);
    }

    timeEndPeriod(1);
    gcdapi_Unload();
    Sleep(500);
    printf("\n[OK] Goodbye!\n");
    return 0;
}