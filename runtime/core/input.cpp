// controllers through SDL: Xbox, PlayStation and Switch pads read into the console controller's report
#include "core/input.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <thread>
#include <utility>

#include <SDL3/SDL.h>

#include "app/app.h"
#include "core/log.h"

namespace input {

namespace {

// a controller takes the lowest free port when it is plugged in and keeps it until it is unplugged
// Every SDL call after SDL_Init is on the pad thread (PadThread): pumping SDL can stall (HIDAPI listing the HID devices
// took about a second on some PCs, every few seconds), and the game's pad reads, the mouse's look among them, waited
// on it (Agent Under Fire issue 12: the mouse stuck for a second every 5 to 8). The game's threads read the pad
// thread's last snapshot (g_snap) and leave rumble for it to set, never waiting on a device, as core/wheel.cpp does.
std::mutex g_lock;  // g_snap
bool g_sdl = false;
SDL_Gamepad* g_pads[4] = {};  // the pad thread's own

struct Snap {
    bool connected = false;
    float in[kControls] = {};
};
Snap g_snap[4];
std::atomic<uint16_t> g_face{0};  // HeldOnAnyController's face buttons on every pad
std::atomic<uint32_t> g_rumble_want[4];  // the motors asked for, left << 16 | right; set by the pad thread

void AddPad(SDL_JoystickID id) {
    // a steering wheel is core/wheel.cpp's, through DirectInput, never a pad here as well
    if (SDL_GetJoystickTypeForID(id) == SDL_JOYSTICK_TYPE_WHEEL) {
        const char* name = SDL_GetJoystickNameForID(id);
        LOGR("input: %s is a steering wheel, left to the wheel support", name ? name : "a controller");
        return;
    }
    for (SDL_Gamepad* pad : g_pads)
        if (pad && SDL_GetGamepadID(pad) == id) return;
    SDL_Gamepad** slot = std::find(std::begin(g_pads), std::end(g_pads), nullptr);
    if (slot == std::end(g_pads)) return;
    *slot = SDL_OpenGamepad(id);
    const char* name = *slot ? SDL_GetGamepadName(*slot) : SDL_GetError();
    LOGI("input: controller %d %s: %s", int(slot - g_pads) + 1, *slot ? "plugged in" : "failed to open", name ? name : "");
}

void RemovePad(SDL_JoystickID id) {
    for (int i = 0; i < 4; i++) {
        if (!g_pads[i] || SDL_GetGamepadID(g_pads[i]) != id) continue;
        SDL_CloseGamepad(g_pads[i]);
        g_pads[i] = nullptr;
        LOGI("input: controller %d unplugged", i + 1);
    }
}

// SDL's events: pads plugged in and unplugged (the pad thread's)
void UpdatePads() {
    SDL_PumpEvents();
    SDL_Event e;
    while (SDL_PeepEvents(&e, 1, SDL_GETEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) == 1) {
        if (e.type == SDL_EVENT_GAMEPAD_ADDED) AddPad(e.gdevice.which);
        else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) RemovePad(e.gdevice.which);
    }
}

void ReadPad(SDL_Gamepad* pad, float* v);

// A controller's motors, the pad thread's. A title may set them anew at every poll, up to 144 times a second; a controller
// on Bluetooth takes a few dozen orders a second, each answered over the air. The rest queued up in the system, out of our
// reach, and the motors played it out long after the title had stopped them (22,500 orders were left when a controller was
// switched off after 50 minutes of PGR2). So it is told once every kMotorsEvery at most: the strongest asked for since the
// order before, so that a short knock is felt.
constexpr auto kMotorsEvery = std::chrono::milliseconds(80);
struct Motors {
    uint16_t left = 0, right = 0;  // the strongest since the last order
    uint32_t told = 0;             // left << 16 | right
    std::chrono::steady_clock::time_point next{};

    void Set(SDL_Gamepad* pad, uint32_t want, std::chrono::steady_clock::time_point now) {
        left = std::max(left, uint16_t(want >> 16)), right = std::max(right, uint16_t(want));
        if (now < next) return;
        const uint32_t order = uint32_t(left) << 16 | right;
        left = right = 0;
        if (order == told) return;
        SDL_RumbleGamepad(pad, uint16_t(order >> 16), uint16_t(order), 0);
        told = order;
        next = now + kMotorsEvery;
    }
};

// reads every pad about once a millisecond into g_snap, sets the motors asked for; nothing the game waits on
void PadThread() {
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; i++) AddPad(ids[i]);
        SDL_free(ids);
    }
    Motors motors[4];
    for (;;) {
        auto pump = std::chrono::steady_clock::now();
        UpdatePads();
        auto took = std::chrono::steady_clock::now() - pump;
        if (took > std::chrono::milliseconds(100)) {
            static std::atomic<int> said{0};
            if (said.fetch_add(1) < 20)
                LOGR("input: SDL took %lld ms to look for controllers (the game's pad reads no longer wait on it)",
                     (long long)std::chrono::duration_cast<std::chrono::milliseconds>(took).count());
        }
        Snap snap[4];
        uint16_t face = 0;
        constexpr std::pair<SDL_GamepadButton, uint16_t> kFaceButtons[] = {
            {SDL_GAMEPAD_BUTTON_SOUTH, 0x1000}, {SDL_GAMEPAD_BUTTON_EAST, 0x2000},
            {SDL_GAMEPAD_BUTTON_WEST, 0x4000},  {SDL_GAMEPAD_BUTTON_NORTH, 0x8000}};
        for (int i = 0; i < 4; i++) {
            if (!g_pads[i]) continue;
            snap[i].connected = true;
            ReadPad(g_pads[i], snap[i].in);
            for (auto [button, mask] : kFaceButtons)
                if (SDL_GetGamepadButton(g_pads[i], button)) face |= mask;
            motors[i].Set(g_pads[i], g_rumble_want[i].load(), std::chrono::steady_clock::now());
        }
        for (int i = 0; i < 4; i++)
            if (!g_pads[i]) motors[i] = {};  // a pad plugged in later starts still, then takes what is asked
        {
            std::lock_guard lock(g_lock);
            for (int i = 0; i < 4; i++) g_snap[i] = snap[i];
        }
        g_face = face;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

}  // namespace

void Init() {
    if (g_sdl) return;  // started already for the game code window
    // WGI reads the triggers apart and HIDAPI takes PlayStation and Switch pads. Reads come from the guest's threads,
    // so SDL's own thread takes the device notices.
    SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_DIRECTINPUT, "0");
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        LOGE("input: SDL failed to start, no controllers: %s", SDL_GetError());
        return;
    }
    int v = SDL_GetVersion();
    LOGI("input: SDL %d.%d.%d", SDL_VERSIONNUM_MAJOR(v), SDL_VERSIONNUM_MINOR(v), SDL_VERSIONNUM_MICRO(v));
    WheelInit(app::Window());
    g_sdl = true;
    std::thread(PadThread).detach();
}

namespace {
constexpr const char* kNames[kControls] = {
    "dpad_up", "dpad_down", "dpad_left", "dpad_right", "start", "back", "left_thumb", "right_thumb",
    "a", "b", "x", "y", "black", "white", "left_trigger", "right_trigger",
    "left_stick_left", "left_stick_right", "left_stick_up", "left_stick_down",
    "right_stick_left", "right_stick_right", "right_stick_up", "right_stick_down"};
constexpr const char* kLabels[kControls] = {
    "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Start", "Back", "Left stick click", "Right stick click",
    "A", "B", "X", "Y", "Black (RB)", "White (LB)", "Left trigger", "Right trigger",
    "Left stick left", "Left stick right", "Left stick up", "Left stick down",
    "Right stick left", "Right stick right", "Right stick up", "Right stick down"};

// a stick by the settings (Settings::stick_deadzone, stick_sensitivity): a round dead zone, the throw past it stretched
// to the full range, then the sensitivity. A game with its own dead zone on each axis (GameInfo::stick_deadzone) reads
// nothing inside it: the sensitivity scales each axis's throw past it, so a lower one still moves (NightFire's 30% on
// foot swallowed all of a stick at 30% sensitivity) and the game's speed changes in proportion.
void TuneStick(float& x, float& y, uint32_t deadzone, uint32_t sensitivity, float game_deadzone) {
    float m = std::hypot(x, y), dz = deadzone / 100.0f;
    if (m <= dz) {
        x = y = 0;
        return;
    }
    float r = std::min(m, 1.0f);  // a square gate's corners read past 1 and keep their full throw
    float k = (r - dz) / (1 - dz) / r, sens = sensitivity / 100.0f, g = std::clamp(game_deadzone, 0.0f, 0.9f);
    for (float* a : {&x, &y}) {
        float v = std::fabs(*a * k);
        if (v > g) v = g + (v - g) * sens;
        *a = std::copysign(std::min(v, 1.0f), *a);
    }
}

// a pad's inputs as 0 to 1 each, in Control order
void ReadPad(SDL_Gamepad* pad, float* v) {
    constexpr SDL_GamepadButton kButtons[] = {
        SDL_GAMEPAD_BUTTON_DPAD_UP,    SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT,
        SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_START,     SDL_GAMEPAD_BUTTON_BACK,
        SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK,
        // A B X Y black white
        SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_NORTH,
        SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER};
    for (int i = 0; i < 14; i++) v[i] = SDL_GetGamepadButton(pad, kButtons[i]) ? 1.0f : 0.0f;
    auto axis = [&](SDL_GamepadAxis a) { return float(SDL_GetGamepadAxis(pad, a)) / 32767.0f; };
    v[kLT] = std::max(axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), 0.0f);
    v[kRT] = std::max(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER), 0.0f);
    // SDL's sticks have y down
    float lx = axis(SDL_GAMEPAD_AXIS_LEFTX), ly = axis(SDL_GAMEPAD_AXIS_LEFTY);
    float rx = axis(SDL_GAMEPAD_AXIS_RIGHTX), ry = axis(SDL_GAMEPAD_AXIS_RIGHTY);
    v[kLSLeft] = std::max(-lx, 0.0f), v[kLSRight] = std::max(lx, 0.0f);
    v[kLSUp] = std::max(-ly, 0.0f), v[kLSDown] = std::max(ly, 0.0f);
    v[kRSLeft] = std::max(-rx, 0.0f), v[kRSRight] = std::max(rx, 0.0f);
    v[kRSUp] = std::max(-ry, 0.0f), v[kRSDown] = std::max(ry, 0.0f);
}

int16_t Stick(float neg, float pos) {
    float v = std::clamp(pos - neg, -1.0f, 1.0f);
    return int16_t(std::lround(v * 32767.0f));
}
std::atomic<uint32_t> g_held[4];  // HeldControls, per port
std::atomic<uint32_t> g_swallow[4];  // held controls kept from the game until let go, per port
std::atomic<uint16_t> g_rumble[2];  // controller 1's motors as the game last set them, for the wheel

// mouse look: the counts moved since the last poll, read as a rate into a stick deflection. kFullRate counts a second
// at 100% sensitivity is full deflection; a deflection begins past kDeadZone (a game's own stick dead zone would
// swallow slow moves) and follows the rate over about a frame (kSmooth seconds), so polls closer than a frame still
// read it
std::atomic<int> g_mouse_dx{0}, g_mouse_dy{0};
std::atomic<bool> g_keyboard{false};    // UsingKeyboard
std::atomic<int> g_mouse_travel{0};     // counts moved since a controller was last used
constexpr int kMouseTravel = 16;        // that many and the mouse is in use
constexpr float kFullRate = 2400.0f, kDeadZone = 0.2f, kSmooth = 1.0f / 60;

void MouseStick(const app::Settings& s, int16_t& rx, int16_t& ry) {
    static std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    static float sx = 0, sy = 0;
    auto now = std::chrono::steady_clock::now();
    float dt = std::clamp(std::chrono::duration<float>(now - last).count(), 0.001f, 0.1f);
    last = now;
    float k = s.mouse_sensitivity / 100.0f / kFullRate / dt;
    auto deflect = [](float v) {
        if (v == 0) return 0.0f;
        float a = std::min(std::fabs(v), 1.0f);
        return std::copysign(kDeadZone + (1 - kDeadZone) * a, v);
    };
    float tx = deflect(g_mouse_dx.exchange(0) * k), ty = deflect(-g_mouse_dy.exchange(0) * k);
    if (s.mouse_invert_y) ty = -ty;
    float f = std::min(1.0f, dt / kSmooth);
    sx += (tx - sx) * f;
    sy += (ty - sy) * f;
    if (std::fabs(sx) < 0.01f) sx = 0;
    if (std::fabs(sy) < 0.01f) sy = 0;
    rx = int16_t(std::clamp(rx + sx * 32767.0f, -32767.0f, 32767.0f));
    ry = int16_t(std::clamp(ry + sy * 32767.0f, -32767.0f, 32767.0f));
}
}  // namespace

void MouseMoved(int dx, int dy) {
    g_mouse_dx += dx;
    g_mouse_dy += dy;
    if ((g_mouse_travel += std::abs(dx) + std::abs(dy)) > kMouseTravel) g_keyboard = true;
}

bool UsingKeyboard() { return g_keyboard; }

std::atomic<int> g_wheel{0};  // WHEEL_DELTA units

void MouseWheel(int delta) {
    g_wheel += delta;
    g_keyboard = true;
}

int TakeWheel() {
    if (!MouseLooking()) {
        g_wheel = 0;
        return 0;
    }
    int w = g_wheel.load(), notches = w / 120;
    g_wheel -= notches * 120;
    return notches;
}

uint32_t MouseButtons() {
    if (!MouseLooking()) return 0;
    return uint32_t((GetAsyncKeyState(VK_LBUTTON) & 0x8000) ? 1 : 0) | ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) ? 2 : 0) |
           ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) ? 4 : 0);
}

bool ActionHeld(int action) {
    const int c = kControls + action;
    if (action < 0 || c >= ControlCount() || !app::Get().keyboard || app::OverlayOpen()) return false;
    HWND hwnd = static_cast<HWND>(app::Window());
    if (!hwnd || GetForegroundWindow() != hwnd) return false;
    for (uint16_t k : ControlKeys(c))
        if (k && (GetAsyncKeyState(k) & 0x8000)) return true;
    return false;
}

std::array<uint16_t, 2> ControlKeys(int c) {
    const app::Settings& s = app::Get();
    return c >= 0 && c < int(s.keys.size()) ? s.keys[size_t(c)] : app::DefaultKeys(c);
}

bool TakeMouse(float& x, float& y) {
    x = y = 0;
    if (!MouseLooking()) return false;
    const app::Settings& s = app::Get();
    static std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    auto now = std::chrono::steady_clock::now();
    float dt = std::clamp(std::chrono::duration<float>(now - last).count(), 0.001f, 0.1f);
    last = now;
    float k = s.mouse_sensitivity / 100.0f / kFullRate / dt;
    x = g_mouse_dx.exchange(0) * k;
    y = -g_mouse_dy.exchange(0) * k * (s.mouse_invert_y ? -1.0f : 1.0f);
    return true;
}

bool MouseLooking() {
    const app::Settings& s = app::Get();
    HWND hwnd = static_cast<HWND>(app::Window());
    return app::kGame.mouse_look && s.mouse_look && s.keyboard && hwnd && GetForegroundWindow() == hwnd &&
           !app::OverlayOpen();
}

int ControlCount() { return kControls + int(app::kGame.actions.size()); }
const char* ControlName(int c) {
    if (c >= kControls && c < ControlCount()) return app::kGame.actions[size_t(c - kControls)].name;
    return c >= 0 && c < kControls ? kNames[c] : "";
}
const char* ControlLabel(int c) {
    if (c >= kControls && c < ControlCount()) return app::kGame.actions[size_t(c - kControls)].label;
    return c >= 0 && c < kControls ? kLabels[c] : "";
}
int ControlByName(const char* name) {
    for (int c = 0; c < ControlCount(); c++)
        if (std::strcmp(ControlName(c), name) == 0) return c;
    return -1;
}

uint32_t HeldControls() { return g_held[0] | g_held[1] | g_held[2] | g_held[3]; }
void SwallowHeld() {
    for (int i = 0; i < 4; i++) g_swallow[i] = g_held[i].load();
}

Pad Poll(int port) {
    Pad p;
    float in[kControls] = {}, out[kControls] = {};
    const app::Settings& s = app::Get();
    if (port >= 0 && port < 4) {
        std::lock_guard lock(g_lock);
        p.connected = g_snap[port].connected;
        std::memcpy(in, g_snap[port].in, sizeof(in));
    }
    // the controller's sticks by the settings, before the remap (the keyboard and the wheel are added after)
    for (int i = 0; i < 2; i++) {
        if (s.stick_deadzone[i] == 0 && s.stick_sensitivity[i] == 100) continue;
        float* v = in + (i ? kRSLeft : kLSLeft);  // left, right, up, down
        float x = v[1] - v[0], y = v[3] - v[2];
        TuneStick(x, y, s.stick_deadzone[i], s.stick_sensitivity[i], app::kGame.stick_deadzone);
        v[0] = std::max(-x, 0.0f), v[1] = std::max(x, 0.0f), v[2] = std::max(-y, 0.0f), v[3] = std::max(y, 0.0f);
    }
    // remapped: each console input reads the physical input the settings name for it
    for (int c = 0; c < kControls; c++) {
        int from = c < int(s.pad_map.size()) && s.pad_map[c] < kControls ? s.pad_map[c] : c;
        out[c] = in[from];
    }
    // a steering wheel plays as controller 1 too, by its own button map (the settings window's Wheel tab)
    float wheel[kControls] = {};
    if (port == 0 && WheelRead(wheel, &p.wheel)) {
        p.connected = true;
        for (int c = 0; c < kControls; c++) {
            out[c] = std::max(out[c], wheel[c]);
            in[c] = std::max(in[c], wheel[c]);  // its Back + Start opens the settings window as a pad's does
        }
        WheelFeel feel;
        if (app::kGame.wheel) app::kGame.wheel(feel);
        WheelFeedback(feel, g_rumble[0], g_rumble[1]);
    }
    // the keyboard is controller 1, plugged in while keyboard play is on (alt-tabbing away must not unplug it), its
    // keys read while the game window has the focus
    HWND hwnd = static_cast<HWND>(app::Window());
    if (port == 0) {
        bool pad_used = false, key_used = false;
        for (int c = 0; c < kControls; c++) pad_used |= in[c] >= 0.5f;
        if (s.keyboard && !p.connected) key_used = true;  // nothing else to play with
        if (s.keyboard) p.connected = true;
        if (s.keyboard && hwnd && GetForegroundWindow() == hwnd) {
            for (int c = 0; c < kControls; c++) {
                std::array<uint16_t, 2> keys = c < int(s.keys.size()) ? s.keys[c] : app::DefaultKeys(c);
                for (uint16_t k : keys)
                    if (k && (GetAsyncKeyState(k) & 0x8000)) out[c] = 1.0f, key_used = true;
            }
        }
        if (pad_used) {
            g_keyboard = false;
            g_mouse_travel = 0;
        } else if (key_used) {
            g_keyboard = true;
        }
    }
    // Back + Start on a controller opens or closes the settings window, Start alone closes it; what was held then
    // stays from the game until let go
    uint32_t held = 0;
    for (int c = 0; c < kControls; c++) held |= uint32_t(in[c] >= 0.5f) << c;
    if (port >= 0 && port < 4) {
        static std::atomic<uint32_t> last[4];
        g_held[port] = held;
        uint32_t pressed = held & ~last[port].exchange(held);
        constexpr uint32_t kStartBit = 1u << kStart, kBackBit = 1u << kBack;
        bool open = app::OverlayOpen();
        if ((pressed & kStartBit) && ((held & kBackBit) || open)) {
            std::lock_guard lock(app::UiLock());
            app::ToggleOverlay();
            for (auto& w : g_swallow) w = kStartBit | kBackBit;
        }
        g_swallow[port] &= held;
        for (int c = 0; c < kControls; c++)
            if (g_swallow[port] & (1u << (s.pad_map.size() > size_t(c) ? s.pad_map[c] : c))) out[c] = 0;
    }
    // the settings window takes the input while it is open
    if (app::OverlayOpen()) std::fill(std::begin(out), std::end(out), 0.0f);
    for (int i = 0; i < 8; i++) p.buttons |= uint16_t(out[i] >= 0.5f) << i;
    for (int i = 0; i < 8; i++) p.analog[i] = uint8_t(std::lround(std::clamp(out[kA + i], 0.0f, 1.0f) * 255.0f));
    p.lx = Stick(out[kLSLeft], out[kLSRight]);
    p.ly = Stick(out[kLSDown], out[kLSUp]);
    p.rx = Stick(out[kRSLeft], out[kRSRight]);
    p.ry = Stick(out[kRSDown], out[kRSUp]);
    if (port == 0 && MouseLooking()) {
        if (!app::kGame.mouse_direct) MouseStick(s, p.rx, p.ry);
    } else if (port == 0) {  // nothing kept from before (the settings window, another window in front)
        g_mouse_dx = 0;
        g_mouse_dy = 0;
    }
    if (app::kGame.pad) app::kGame.pad(port, p);
    return p;
}

uint16_t HeldOnAnyController() { return g_face.load(); }

// the motors run until set again
void Rumble(int port, uint16_t left, uint16_t right) {
    if (app::kGame.rumble) app::kGame.rumble(port, left, right);
    if (port == 0) g_rumble[0] = left, g_rumble[1] = right;
    if (port >= 0 && port < 4) g_rumble_want[port] = uint32_t(left) << 16 | right;  // the pad thread sets it
}

}  // namespace input
