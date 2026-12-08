// bbport: SDL3 window for the Vulkan swapchain (X11 or Wayland).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <cstring>
#include <string>
#include <vector>
#include <SDL3/SDL.h>
#include "common/assert.h"
#include "common/logging/log.h"
#include "sdl_window.h"
#include "bbport_golden_cursor.h"
#include "bbport_live.h"
#include "bbport_overlay.h"
#include "../bbgpu.h"
#include "bbport_keyicons.h"
#include "bbport_shot.h"
#include "bbport_sizes.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "bbport_settings.h"

namespace {
// bbport: mouse input for runtime_pad.c (keyboard and mouse controls). The window thread adds
// the motion, buttons and wheel of its events; the pad sampling takes them (bbgpu_mouse_sample).
std::mutex mouse_mutex;
// The mouse's movement with the event times (SDL ns), for bbgpu_mouse_rate: the cameras take the
// mouse's rate over a short window instead of whatever reached the last pad read.
struct MouseMark {
    u64 ns;
    double x, y;
};
std::array<MouseMark, 512> mouse_marks{};
size_t mouse_mark_next = 0, mouse_mark_count = 0;
double mouse_cum_x = 0.0, mouse_cum_y = 0.0;
// The mouse's movement for the camera hooks (src/runtime_mouselook.c, after BilalReloaded's port): a
// second sum of the same motion that a camera hook takes when the game updates its camera
// (bbgpu_mouse_take_look), independent of the pad read; look_taken_ns: the last take.
float look_dx{}, look_dy{};
u64 look_taken_ns = 0;
int mouse_wheel{};
u32 mouse_buttons{};
std::atomic<bool> mouse_look{false}, mouse_captured{false};
std::atomic<bool> menu_drag{false}; // the mouse turns the 3D model of a menu (left button held on it): the free cursor's motion counts
std::atomic<bool> game_menu{false}; // a game menu is open: the cursor is free
std::atomic<bool> menu_cursor_hidden{false}; // menu keys on but no menu drawn (loading, cutscene): no cursor
// A game menu is on screen (bbgpu_menu_cursor, the menu mouse by antikmewzik): the cursor is free and shown;
// cursor_state: its look (0 arrow, 1 hand, 2 pressed), applied by the window thread.
std::atomic<bool> menu_cursor{false};
bool window_focused{true};
// Without mouse look (controller play) the cursor was left showing over the game: it hides after
// two seconds without mouse movement and comes back when the mouse moves (the menu shows it too).
constexpr u64 CursorIdleNs = 2'000'000'000ull;
u64 cursor_moved_ns = 0;
bool cursor_hidden = false;
// The game window is in front (Windows' own answer, set each event poll): the controller is read
// only then (runtime_pad.c, bbgpu_window_foreground). SDL's keyboard focus can be lost while the
// window stays in front, and with it SDL dropped the gamepad events (from BilalReloaded's port).
std::atomic<bool> window_foreground{true};
// Alt+Enter switched between window and fullscreen: its Enter is kept from the game until released
// (Enter is a default key for Options).
std::atomic<bool> enter_swallowed{false};
// Alt+Enter switches only between shapes the game was set up for: the ultrawide field of view and the
// native render size are taken once at start (runtime_ultrawide.c: the screen in fullscreen, else
// BB_WINDOW_SIZE), so another shape would be stretched or pillarboxed. start_aspect: that shape;
// windowed_w/h: the window's own size (as created, or the last size while not fullscreen).
double start_aspect = 0.0;
int windowed_w = 0, windowed_h = 0;
// The two shapes as the window thread last saw them, for the in-game menu's Fullscreen row (another thread:
// BbWindowCanSwitchFullscreen).
std::atomic<double> desktop_aspect_seen{0.0}, windowed_aspect_seen{0.0};

// The shape of the picture in fullscreen: the desktop's, or the Fullscreen resolution's when one below it is chosen
// (BB_FULLSCREEN_RES, bbport_sizes.h: borderless, the picture scaled to the screen).
double DesktopAspect(SDL_Window* window) {
    const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(window));
    unsigned w = 0, h = 0;
    if (mode && mode->w > 0 && mode->h > 0) {
        bb_fullscreen_size(unsigned(mode->w), unsigned(mode->h), &w, &h);
    }
    const double aspect = w && h ? double(w) / double(h) : 0.0;
    desktop_aspect_seen.store(aspect, std::memory_order_relaxed);
    return aspect;
}

// The picture's area in the window, from the window thread's last view (UpdateOutputSize): the presenter fits the
// output size into the swapchain (the window's pixels) keeping its shape, centred. Fractions of the window.
std::atomic<float> picture_x0{0.0f}, picture_y0{0.0f}, picture_w{1.0f}, picture_h{1.0f};
// The output size and the window's pixels as last seen (the in-game menu's "Rendering" line: BbWindowPicture).
std::atomic<int> picture_out_w{0}, picture_out_h{0}, picture_screen_w{0}, picture_screen_h{0};
// Made fullscreen and still hidden: SDL applies fullscreen when the window is shown (its size is the display's
// already), so until then the window counts as fullscreen here (the window thread).
bool fullscreen_until_shown = false;

double WindowedAspect() {
    const double aspect = double(windowed_w) / double(windowed_h > 0 ? windowed_h : 1);
    windowed_aspect_seen.store(aspect, std::memory_order_relaxed);
    return aspect;
}

bool ShapeAsAtStart(double target) {
    return start_aspect > 0.0 && target > 0.0 && std::abs(target / start_aspect - 1.0) <= 0.01;
}

// Window <-> fullscreen while playing (Alt+Enter, the in-game menu's Fullscreen; the launcher's Fullscreen is SDL's
// borderless fullscreen on the desktop's mode, as here; a lower Fullscreen resolution is the picture's size, scaled
// to the screen by the presenter: no display mode change). The swapchain follows the size change through the resize
// events (the presenter recreates it when the window size differs). Leaving fullscreen gives the window its own size
// back (BB_WINDOW_SIZE as the game started, or the last window size). Only when the screen and the window have the
// same shape (within 1%): the game's field of view and render size stay as they were set up at start
// (start_aspect above). The window thread.
void SwitchFullscreen(SDL_Window* window, bool to_fullscreen, const char* by) {
    const double target = to_fullscreen ? DesktopAspect(window) : WindowedAspect();
    if (!ShapeAsAtStart(target)) {
        LOG_WARNING(Frontend,
                    "{}: window and screen shapes differ ({:.3f} set up at start, {:.3f} for {}); "
                    "not switched, change it in the launcher",
                    by, start_aspect, target, to_fullscreen ? "fullscreen" : "the window");
        std::printf("%s: window and screen shapes differ; change it in the launcher\n", by);
        std::fflush(stdout);
    } else if (SDL_SetWindowFullscreen(window, to_fullscreen)) {
        LOG_INFO(Frontend, "{}: {}", by, to_fullscreen ? "fullscreen" : "window");
    } else {
        LOG_WARNING(Frontend, "{}: could not switch: {}", by, SDL_GetError());
    }
}

// bbport: the screenshot key (key.share): two bindings, kinds as bbgpu_overlay_key_configure. A press sets
// share_requested; the presenter takes it (bbgpu_share_take) and saves the next frame.
struct ShareKey {
    int kind = 0; // BBGPU_OVERLAY_KEY_*
    int code = 0;
};
std::mutex share_mutex;
ShareKey share_keys[2];
std::atomic<bool> share_requested{false};

bool IsShareButton(u8 button) {
    std::scoped_lock lock{share_mutex};
    for (const ShareKey& k : share_keys) {
        if (k.kind == BBGPU_OVERLAY_KEY_MOUSE && k.code == button) {
            return true;
        }
    }
    return false;
}

bool IsShareKey(const SDL_KeyboardEvent& key) {
    std::scoped_lock lock{share_mutex};
    for (const ShareKey& k : share_keys) {
        if ((k.kind == BBGPU_OVERLAY_KEY_SCANCODE && static_cast<int>(key.scancode) == k.code) ||
            (k.kind == BBGPU_OVERLAY_KEY_KEYCODE && static_cast<int>(key.key) == k.code)) {
            return true;
        }
    }
    return false;
}

// The device the player used last: 0 keyboard and mouse, 1 PlayStation controller, 2 Xbox (or other) controller. The events of
// the window decide (a key, a click, a clear mouse move, a button or a pushed stick of a controller); runtime_pad.c and the icon
// atlas follow it (bbgpu_input_mode, BbKeyIcons::SetInputMode).
std::atomic<int> input_mode{0};
std::atomic<SDL_JoystickID> active_gamepad{0}; // the controller used last (0: none yet): the pad code reads this one
bool cursor_hidden_for_pad{false};
Uint64 ignore_mouse_until{0}; // SDL_GetTicks() before which a mouse motion does not count as the player's

const char* InputModeName(int mode) {
    return mode == 1 ? "PlayStation controller" : mode == 2 ? "Xbox controller" : "keyboard and mouse";
}

void SetInputMode(int mode) {
    if (input_mode.exchange(mode) != mode) {
        ignore_mouse_until = SDL_GetTicks() + 300;
        std::printf("Input: now %s\n", InputModeName(mode));
        BbKeyIcons::SetInputMode(mode);
    }
}

// The controllers made by Sony keep the PlayStation icons; every other one (Xbox, generic, Switch...) gets the Xbox ones.
int ModeOfGamepad(SDL_JoystickID id) {
    SDL_GamepadType type = SDL_GetRealGamepadTypeForID(id);
    if (type == SDL_GAMEPAD_TYPE_UNKNOWN || type == SDL_GAMEPAD_TYPE_STANDARD) {
        type = SDL_GetGamepadTypeForID(id);
    }
    return type == SDL_GAMEPAD_TYPE_PS3 || type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5 ? 1 : 2;
}

u32 MouseBit(u8 button) {
    switch (button) {
    case SDL_BUTTON_LEFT: return 1u;
    case SDL_BUTTON_RIGHT: return 2u;
    case SDL_BUTTON_MIDDLE: return 4u;
    case SDL_BUTTON_X1: return 8u;
    case SDL_BUTTON_X2: return 16u;
    default: return 0u;
    }
}
#include "bbport_cursor_data.inc"

// The golden arrow of the menus (the cursor of the game's own screens): one master picture per state, scaled to the window
// (about 26 px high at 1080p) and made an SDL colour cursor. runtime_pad.c says the state (0 normal, 1 over something that
// answers a click, 2 pressed); the window thread (PollEvents) puts the cursor on while a game menu is open.
std::atomic<int> cursor_state{0};
SDL_Cursor* menu_cursors[3]{};
int menu_cursor_size{};
int applied_cursor{-1}; // -1: the system's, 0..2: menu_cursors[n]

void FreeMenuCursors() {
    for (SDL_Cursor*& c : menu_cursors) {
        if (c) {
            SDL_DestroyCursor(c);
            c = nullptr;
        }
    }
}

void BuildMenuCursors(int size) {
    if (applied_cursor != -1) {
        SDL_SetCursor(SDL_GetDefaultCursor());
        applied_cursor = -1;
    }
    FreeMenuCursors();
    menu_cursor_size = size;
    const int master = CursorMasterSize;
    std::vector<unsigned char> pixels(static_cast<size_t>(size) * size * 4);
    for (int s = 0; s < 3; ++s) {
        // box filter on premultiplied colours (the picture is larger than the cursor)
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                const int x0 = x * master / size, x1 = std::max(x0 + 1, (x + 1) * master / size);
                const int y0 = y * master / size, y1 = std::max(y0 + 1, (y + 1) * master / size);
                float r = 0, g = 0, b = 0, a = 0;
                int n = 0;
                for (int yy = y0; yy < y1 && yy < master; ++yy) {
                    for (int xx = x0; xx < x1 && xx < master; ++xx) {
                        const unsigned char* p = &CursorPixels[s][(yy * master + xx) * 4];
                        const float pa = p[3] / 255.0f;
                        r += p[0] * pa;
                        g += p[1] * pa;
                        b += p[2] * pa;
                        a += pa;
                        ++n;
                    }
                }
                unsigned char* q = &pixels[(static_cast<size_t>(y) * size + x) * 4];
                if (a > 0.0f && n > 0) {
                    q[0] = static_cast<unsigned char>(std::min(255.0f, r / a));
                    q[1] = static_cast<unsigned char>(std::min(255.0f, g / a));
                    q[2] = static_cast<unsigned char>(std::min(255.0f, b / a));
                    q[3] = static_cast<unsigned char>(std::min(255.0f, a / n * 255.0f));
                } else {
                    q[0] = q[1] = q[2] = q[3] = 0;
                }
            }
        }
        SDL_Surface* surface = SDL_CreateSurfaceFrom(size, size, SDL_PIXELFORMAT_RGBA32, pixels.data(), size * 4);
        if (surface) {
            menu_cursors[s] = SDL_CreateColorCursor(surface, CursorHotX * size / master, CursorHotY * size / master);
            SDL_DestroySurface(surface);
        }
    }
}

void UpdateMenuCursor(SDL_Window* window, bool menu_open) {
    if (!menu_open) {
        if (applied_cursor != -1) {
            SDL_SetCursor(SDL_GetDefaultCursor());
            applied_cursor = -1;
        }
        return;
    }
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    const int size = std::clamp(static_cast<int>(h * 26.0f / 1080.0f + 0.5f), 16, 128);
    if (size != menu_cursor_size || !menu_cursors[0]) {
        BuildMenuCursors(size);
    }
    const int state = std::clamp(cursor_state.load(), 0, 2);
    if (menu_cursors[state] && applied_cursor != state) {
        SDL_SetCursor(menu_cursors[state]);
        applied_cursor = state;
    }
}
#if !defined(_WIN32) && SDL_VERSION_ATLEAST(3, 4, 0)
// The window icon from launcher/uncharted.ico (on Windows the executable's icon resource gives
// it). The .ico holds PNG images: the largest one is used, the desktop scales it.
void SetWindowIcon(SDL_Window* window) {
    const char* base = SDL_GetBasePath(); // out/ in a source tree
    const std::string paths[] = {std::string(base ? base : "") + "../launcher/uncharted.ico",
                                 "launcher/uncharted.ico"};
    for (const std::string& path : paths) {
        size_t size = 0;
        auto* data = static_cast<const u8*>(SDL_LoadFile(path.c_str(), &size));
        if (!data) {
            continue;
        }
        const auto u32_at = [&](size_t at) {
            return u32(data[at]) | u32(data[at + 1]) << 8 | u32(data[at + 2]) << 16 | u32(data[at + 3]) << 24;
        };
        const size_t count = size >= 6 ? (data[4] | data[5] << 8) : 0;
        u32 best_size = 0, best_offset = 0;
        for (size_t i = 0; i < count && 6 + 16 * (i + 1) <= size; ++i) {
            const u32 image_size = u32_at(6 + 16 * i + 8), offset = u32_at(6 + 16 * i + 12);
            if (image_size > best_size && offset <= size && image_size <= size - offset) {
                best_size = image_size;
                best_offset = offset;
            }
        }
        SDL_Surface* icon =
            best_size ? SDL_LoadPNG_IO(SDL_IOFromConstMem(data + best_offset, best_size), true) : nullptr;
        if (icon) {
            SDL_SetWindowIcon(window, icon);
            SDL_DestroySurface(icon);
        }
        SDL_free(const_cast<u8*>(data));
        return;
    }
}
#else
void SetWindowIcon(SDL_Window*) {}
#endif
/// Switches the window between the three modes of bbport_settings.h. SDL wants window calls on
/// the thread that owns the window, so the in-game menu only posts a request
/// (bbgpu_display_mode_request) and the event pump, which runs on that thread, applies it here.
void ApplyDisplayMode(SDL_Window* window, int mode) {
    switch (mode) {
    case BbSettings::DisplayBorderless:
        // The desktop mode as it is, the window covering the screen (no mode switch).
        SDL_SetWindowFullscreenMode(window, nullptr);
        SDL_SetWindowFullscreen(window, true);
        break;
    case BbSettings::DisplayExclusive: {
        // A mode of the display's own: the panel's native one, so the desktop does not scale the
        // picture twice (the upscaler does the scaling). Asking for the mode closest to the
        // window's current size picks small modes (1600x900 on a 1080p screen), so use the
        // desktop's. Wayland compositors may refuse the switch and leave it borderless. On Windows
        // SDL then owns the display mode (ChangeDisplaySettingsEx when it differs from the
        // desktop's) and minimizes the window on focus loss, which gives the mode back; the
        // presenter skips presenting while the window is minimized (0x0).
        const SDL_DisplayID display = SDL_GetDisplayForWindow(window);
        static SDL_DisplayMode chosen; // SDL copies it; kept static for older SDL versions
        if (const SDL_DisplayMode* native = SDL_GetDesktopDisplayMode(display)) {
            chosen = *native;
            if (!SDL_SetWindowFullscreenMode(window, &chosen)) {
                std::printf("Window: exclusive mode %dx%d@%.2f refused (%s), staying borderless\n",
                            chosen.w, chosen.h, chosen.refresh_rate, SDL_GetError());
                SDL_SetWindowFullscreenMode(window, nullptr);
            }
        }
        SDL_SetWindowFullscreen(window, true);
        break;
    }
    default:
        SDL_SetWindowFullscreen(window, false);
        break;
    }
    SDL_SyncWindow(window); // so the new size is known before the next frame
}

std::atomic<int> requested_mode{-1};

// The golden arrow of the game menus (bbport_golden_cursor.h: 0 normal, 1 over something that answers a click,
// 2 pressed) as SDL colour cursors, built again when the window's height changes. Shown while a game menu is on screen
// and the overlay does not have the input (the overlay draws the cursor of its own menu itself); the system arrow and
// hand when they cannot be made. BB_MENU_CURSOR=0: the system ones.
SDL_Cursor* golden_cursors[BbGoldenCursor::States]{};
int golden_size = 0;
bool golden_failed = false;

bool GoldenCursorsOn() {
    return BbGoldenCursor::On() && !golden_failed;
}

void FreeGoldenCursors() {
    for (SDL_Cursor*& c : golden_cursors) {
        if (c) {
            SDL_DestroyCursor(c);
            c = nullptr;
        }
    }
}

// Every state built at `size` px, or none (false).
bool BuildGoldenCursors(int size) {
    FreeGoldenCursors();
    golden_size = size;
    const BbGoldenCursor::Point hot = BbGoldenCursor::Hotspot(size);
    for (int s = 0; s < BbGoldenCursor::States; ++s) {
        std::vector<unsigned char> pixels = BbGoldenCursor::Pixels(static_cast<BbGoldenCursor::State>(s), size);
        SDL_Surface* surface =
            SDL_CreateSurfaceFrom(size, size, SDL_PIXELFORMAT_RGBA32, pixels.data(), size * 4);
        if (surface) {
            golden_cursors[s] = SDL_CreateColorCursor(surface, hot.x, hot.y);
            SDL_DestroySurface(surface);
        }
        if (!golden_cursors[s]) {
            std::printf("Window: the golden menu cursor could not be made (%s): system cursors\n", SDL_GetError());
            FreeGoldenCursors();
            return false;
        }
    }
    std::printf("Window: golden menu cursor built at %d px (antikmewzik's; BB_MENU_CURSOR=0: system cursors)\n", size);
    return true;
}
} // namespace

extern "C" void bbgpu_display_mode_request(int mode) {
    requested_mode = mode;
}

extern "C" void bbgpu_set_cursor(int state) {
    cursor_state = state;
}

extern "C" void bbgpu_mouse_configure(int look) {
    mouse_look = look != 0;
}

extern "C" void bbgpu_share_key_configure(int slot, int kind, int code) {
    if (slot < 0 || slot > 1) {
        return;
    }
    std::scoped_lock lock{share_mutex};
    share_keys[slot] = {kind, code};
}

extern "C" int bbgpu_share_take(void) {
    return share_requested.exchange(false) ? 1 : 0;
}

extern "C" void bbgpu_open_controls(void) {
    BbOverlay::OpenControls();
}

extern "C" void bbgpu_set_language(int language) {
    BbOverlay::SetLanguage(language);
}

extern "C" int bbgpu_controls_changed(void) {
    return BbOverlay::ControlsChanged() ? 1 : 0;
}

extern "C" uint32_t bbgpu_active_gamepad(void) {
    return active_gamepad.load();
}

extern "C" int bbgpu_input_mode(void) {
    return input_mode.load();
}

extern "C" void bbgpu_menu_state(int open) {
    game_menu = open != 0;
    BbKeyIcons::SetMenuMode(open != 0);
}

extern "C" void bbgpu_controls_hint(int show, int hot, float x, float y, float w, float h) {
    BbOverlay::SetControlsHint(show != 0, hot != 0, x, y, w, h);
}

extern "C" void bbgpu_game_menu_cursor(int open) {
    game_menu = open != 0;
}

extern "C" void bbgpu_menu_cursor_hidden(int hidden) {
    menu_cursor_hidden = hidden != 0;
}

extern "C" void bbgpu_jetski_state(int on) {
    BbKeyIcons::SetJetskiMode(on != 0);
}

extern "C" void bbgpu_menu_alt(int shown) {
    BbKeyIcons::SetMenuAlt(shown != 0);
}

// bbport: the game's camera updates start unevenly within the frame (measured in U1: one per shown frame, but 5-10 ms or 15-25 ms
// apart) while frames are shown at an even pace. All the motion up to the moment of sampling made the turn of each shown frame
// uneven (a judder while turning, worse where the camera also moves: running, near walls). Latching the motion at each flip did
// not fix it: an update just before or just after a flip got nothing, then two frames' worth (measured: 0 then 96 counts). And a
// mouse reports at its own rate (125 Hz: 2 or 3 reports in a 60 FPS frame). So each sampling gets the motion of an even slice of
// time: the slice ends one flip interval after the previous one, drawn slowly towards "now less the mouse's delay" (one report
// interval plus how late its events arrive), and the motion at that end is taken between the two reports around it (their time
// stamps). After a pause (menus, loading, no sampling for 100 ms) everything so far goes at once. BB_MOUSE_LATCH=0: all the
// motion up to the sampling, as before.
struct MouseReport {
    u64 ns;
    double x, y; // the motion so far, this report's included
};
constexpr size_t kMouseReports = 256;
MouseReport mouse_reports[kMouseReports];
size_t mouse_report_count{}, mouse_report_next{};
double mouse_total_x{}, mouse_total_y{}; // all motion while captured
double mouse_given_x{}, mouse_given_y{}; // what the pad sampling has taken
u64 given_end_ns{};                      // the time the given motion is of
u64 arrival_ns{};                        // how late recent events arrived (a decaying maximum)
std::atomic<u64> flip_last_ns{}, flip_period_ns{16'666'667ull};
static bool bb_mouse_debug() {
    static const bool on = [] { const char* e = std::getenv("BB_MOUSE_DEBUG"); return e && e[0] == '1'; }();
    return on;
}
static bool MouseLatchOn() {
    static const bool on = [] { const char* e = std::getenv("BB_MOUSE_LATCH"); return !(e && e[0] == '0'); }();
    return on;
}
// (mouse_mutex held) everything so far counts as taken: on capture changes
static void MouseForget() {
    given_end_ns = 0;
    mouse_given_x = mouse_total_x;
    mouse_given_y = mouse_total_y;
    mouse_report_count = 0;
}
// (mouse_mutex held) a motion event of the window thread
static void MouseReportAdd(u64 ns, float dx, float dy) {
    const u64 now = SDL_GetTicksNS();
    if (ns == 0 || ns > now) ns = now;
    arrival_ns = std::max<u64>(now - ns, arrival_ns - arrival_ns / 64);
    mouse_total_x += dx;
    mouse_total_y += dy;
    mouse_reports[mouse_report_next] = {ns, mouse_total_x, mouse_total_y};
    mouse_report_next = (mouse_report_next + 1) % kMouseReports;
    if (mouse_report_count < kMouseReports) ++mouse_report_count;
}
static const MouseReport& MouseReportAt(size_t back) { // 0 = the newest
    return mouse_reports[(mouse_report_next + kMouseReports - 1 - back) % kMouseReports];
}
// (mouse_mutex held) the motion so far at time ns, between the reports around it
static void MouseMotionAt(u64 ns, double* x, double* y) {
    *x = mouse_total_x;
    *y = mouse_total_y;
    if (!mouse_report_count || MouseReportAt(0).ns <= ns) return;
    size_t i = 0; // the oldest report after ns
    while (i + 1 < mouse_report_count && MouseReportAt(i + 1).ns > ns) ++i;
    const MouseReport& after = MouseReportAt(i);
    if (i + 1 >= mouse_report_count) { // all reports are after ns: what was there before the oldest
        *x = mouse_given_x;
        *y = mouse_given_y;
        return;
    }
    const MouseReport& before = MouseReportAt(i + 1);
    // a report after a rest moved during at most 20 ms before it
    const u64 from = std::max(before.ns, after.ns > 20'000'000ull ? after.ns - 20'000'000ull : 0ull);
    const double f = ns <= from ? 0.0 : double(ns - from) / double(after.ns - from);
    *x = before.x + (after.x - before.x) * f;
    *y = before.y + (after.y - before.y) * f;
}
// (mouse_mutex held) one report interval (the median of the recent ones while moving), 0.5 to 10 ms
static u64 MouseReportInterval() {
    u64 gaps[16];
    size_t n = 0;
    for (size_t i = 0; i + 1 < mouse_report_count && n < 16; ++i) {
        const u64 g = MouseReportAt(i).ns - MouseReportAt(i + 1).ns;
        if (g > 0 && g < 20'000'000ull) gaps[n++] = g;
    }
    if (n < 4) return 1'000'000ull;
    std::sort(gaps, gaps + n);
    return std::clamp<u64>(gaps[n / 2], 500'000ull, 10'000'000ull);
}
// every flip (VideoOutDriver::Flip): the pace of the shown frames
extern "C" void bbgpu_mouse_latch(void) {
    const u64 now = SDL_GetTicksNS();
    const u64 last = flip_last_ns.exchange(now);
    if (last && now - last > 4'000'000ull && now - last < 50'000'000ull) {
        const u64 p = flip_period_ns.load();
        flip_period_ns.store(p + (s64(now - last) - s64(p)) / 16);
    }
}
// The mouse's movement over the last `window_s` seconds, per second (pixels/s), from the event times.
extern "C" void bbgpu_mouse_rate(double window_s, float* rate_x, float* rate_y) {
    std::scoped_lock lock{mouse_mutex};
    *rate_x = *rate_y = 0.0f;
    const u64 now = SDL_GetTicksNS();
    const u64 from = now - static_cast<u64>(window_s * 1e9);
    // the movement up to `from`: the newest mark at or before it (all marks newer: the ring's start)
    double base_x = mouse_mark_count < mouse_marks.size() ? 0.0 : mouse_cum_x;
    double base_y = mouse_mark_count < mouse_marks.size() ? 0.0 : mouse_cum_y;
    bool found = false;
    for (size_t i = 0; i < mouse_mark_count; ++i) { // newest first
        const auto& m = mouse_marks[(mouse_mark_next + mouse_marks.size() - 1 - i) % mouse_marks.size()];
        if (m.ns <= from) {
            base_x = m.x;
            base_y = m.y;
            found = true;
            break;
        }
    }
    if (!found && mouse_mark_count == mouse_marks.size()) { // the ring is newer than the window: its oldest
        const auto& m = mouse_marks[mouse_mark_next];
        base_x = m.x;
        base_y = m.y;
    }
    *rate_x = static_cast<float>((mouse_cum_x - base_x) / window_s);
    *rate_y = static_cast<float>((mouse_cum_y - base_y) / window_s);
}

extern "C" void bbgpu_menu_cursor(int open) {
    menu_cursor = open != 0;
}

// bbport (src/runtime_mouselook.c, from BilalReloaded's port, gow3_mouse.cpp gow3gpu_mouse_take_look):
// the motion since the last take, for a camera hook taking it when the game updates the camera.
// Motion older than 250 ms (no camera hook ran meanwhile) is dropped: it would turn the camera all at
// once when a hook runs again. 1 while the cursor is captured.
extern "C" int bbgpu_mouse_take_look(float* dx, float* dy) {
    std::scoped_lock lock{mouse_mutex};
    const u64 now = SDL_GetTicksNS();
    const bool fresh = look_taken_ns && now - look_taken_ns < 250'000'000ull;
    look_taken_ns = now;
    *dx = fresh ? look_dx : 0.0f;
    *dy = fresh ? look_dy : 0.0f;
    look_dx = look_dy = 0.0f;
    return mouse_captured ? 1 : 0;
}

extern "C" int bbgpu_mouse_sample(float* dx, float* dy, uint32_t* buttons, int* wheel) {
    std::scoped_lock lock{mouse_mutex};
    const u64 now = SDL_GetTicksNS();
    double to_x = mouse_total_x, to_y = mouse_total_y;
    const u64 flip = flip_last_ns.load();
    if (MouseLatchOn() && given_end_ns && flip && now - flip < 50'000'000ull && now - given_end_ns < 100'000'000ull) {
        const u64 interval = MouseReportInterval();
        const s64 lag = s64(std::min<u64>(interval + std::min<u64>(arrival_ns, 8'000'000ull) + 500'000ull, 16'000'000ull));
        const s64 next = s64(given_end_ns + flip_period_ns.load());
        const s64 ideal = s64(now) - lag;
        s64 end = next + (ideal - next) / 5;
        // never more than a frame behind the ideal, never ahead of now nor back in time
        end = std::clamp<s64>(end, ideal - s64(flip_period_ns.load()), s64(now));
        end = std::max<s64>(end, s64(given_end_ns));
        MouseMotionAt(u64(end), &to_x, &to_y);
        given_end_ns = u64(end);
        static u64 said_ns;
        if (bb_mouse_debug() && now - said_ns > 5'000'000'000ull) {
            said_ns = now;
            std::printf("Mouse: pace report interval %.2f ms, arrival %.2f ms, lag %.2f ms, flip %.2f ms\n", interval * 1e-6,
                        arrival_ns * 1e-6, lag * 1e-6, flip_period_ns.load() * 1e-6);
        }
    } else {
        given_end_ns = now;
    }
    *dx = float(to_x - mouse_given_x);
    *dy = float(to_y - mouse_given_y);
    mouse_given_x = to_x;
    mouse_given_y = to_y;
    *buttons = mouse_buttons;
    *wheel = mouse_wheel;
    mouse_wheel = 0;
    return (mouse_captured || menu_drag) ? 1 : 0;
}

extern "C" void bbgpu_menu_drag(int on) {
    menu_drag = on != 0;
}

#ifdef _WIN32
// Declared here: windows.h clashes with names used by this file's headers.
extern "C" __declspec(dllimport) void* __stdcall GetForegroundWindow();
extern "C" __declspec(dllimport) void* __stdcall GetAncestor(void* hwnd, unsigned int flags);
#endif

extern "C" int bbgpu_window_foreground(void) {
    return window_foreground.load(std::memory_order_relaxed) ? 1 : 0;
}

extern "C" int bbgpu_window_enter_swallowed(void) {
    return enter_swallowed.load(std::memory_order_relaxed) ? 1 : 0;
}

// bbport (from El Dorado 2bc14455; an option, off by default: BB_PAUSE_ON_FOCUS_LOST=1, launcher "Pause in the
// background"): the window minimized or out of focus stops the game where it is (its threads and clocks, as the
// shader preparation page does: runtime_freeze_reason). Back, it goes on from the same moment and, when it was in
// gameplay as it went (the renderer's scene detection: not a menu, movie or loading screen), the game's pause menu
// opens (runtime_pad.c holds Options once: bbgpu_take_back_request).
extern "C" void runtime_freeze_reason(unsigned reason, int on, const char* why);
namespace Vulkan {
extern std::atomic<bool> g_last_frame_scene; // vk_rasterizer.cpp TakeSceneFrame
}
static std::atomic<int> back_request{0};

// The menu mouse (runtime_menumouse.c): a widened gameplay frame fills the window (its 16:9 layout stretched across it, so
// the pause menu over the play is too); other frames are shown at 16:9 in the middle. The frame presented last, as the
// presenter showed it (review 2026-11-27b window W4: with Always fill the menus fill the window too, their UI not
// squeezed; the detector's view took them as 16:9). In a picture of another shape than the start's the filling frame is
// letterboxed (W3): the position and size become those inside it.
namespace Vulkan {
extern std::atomic<int> g_presented_fill; // vk_presenter.cpp
extern std::atomic<float> g_presented_fill_x0, g_presented_fill_y0, g_presented_fill_w, g_presented_fill_h;
}
extern "C" int bbgpu_frame_fills_window(float* x, float* y, int* w, int* h) {
    const int fill = Vulkan::g_presented_fill.load(std::memory_order_acquire);
    if (!fill) {
        return 0;
    }
    const float fx0 = Vulkan::g_presented_fill_x0.load(std::memory_order_relaxed);
    const float fy0 = Vulkan::g_presented_fill_y0.load(std::memory_order_relaxed);
    const float fw = Vulkan::g_presented_fill_w.load(std::memory_order_relaxed);
    const float fh = Vulkan::g_presented_fill_h.load(std::memory_order_relaxed);
    if (fw < 0.9999f || fh < 0.9999f) {
        const float ww = float(*w), wh = float(*h);
        *x -= fx0 * ww;
        *y -= fy0 * wh;
        *w = std::max(1, int(std::lround(fw * ww)));
        *h = std::max(1, int(std::lround(fh * wh)));
    }
    return fill;
}

// The menu mouse (runtime_menumouse.c): a cursor position in the window's coordinates and the window's size become the
// position in the picture and the picture's size (a fullscreen picture below the screen's size is shown scaled, with
// bars where its shape differs; otherwise the picture is the whole window and nothing changes).
extern "C" void bbgpu_window_to_picture(float* x, float* y, int* w, int* h) {
    const float x0 = picture_x0.load(std::memory_order_relaxed), y0 = picture_y0.load(std::memory_order_relaxed);
    const float pw = picture_w.load(std::memory_order_relaxed), ph = picture_h.load(std::memory_order_relaxed);
    if (pw >= 0.9999f && ph >= 0.9999f) {
        return;
    }
    const float ww = float(*w), wh = float(*h);
    *x -= x0 * ww;
    *y -= y0 * wh;
    *w = std::max(1, int(std::lround(pw * ww)));
    *h = std::max(1, int(std::lround(ph * wh)));
}

extern "C" int bbgpu_take_back_request(void) {
    return back_request.exchange(0, std::memory_order_acq_rel);
}

// bbport_overlay.cpp: the picture's output size and the screen's (the window's pixels); false while they are the same.
bool BbWindowPicture(int& out_w, int& out_h, int& screen_w, int& screen_h) {
    out_w = picture_out_w.load(std::memory_order_relaxed);
    out_h = picture_out_h.load(std::memory_order_relaxed);
    screen_w = picture_screen_w.load(std::memory_order_relaxed);
    screen_h = picture_screen_h.load(std::memory_order_relaxed);
    return out_w > 0 && out_h > 0 && (out_w != screen_w || out_h != screen_h);
}

// bbport_live.cpp: the in-game menu's Fullscreen can be taken over (the shapes as the window thread last saw them).
bool BbWindowCanSwitchFullscreen(bool to_fullscreen) {
    return ShapeAsAtStart((to_fullscreen ? desktop_aspect_seen : windowed_aspect_seen).load(std::memory_order_relaxed));
}

static void BackgroundPause(bool away) {
    // (the option: the window thread's view, BbLive; it changes in the in-game menu, with the window in front)
    const bool pause = away && BbLive::Window().pause_in_background;
    static bool frozen = false, was_gameplay = false;
    if (pause == frozen) {
        return;
    }
    if (pause) {
        was_gameplay = Vulkan::g_last_frame_scene.load(std::memory_order_relaxed);
    }
    frozen = pause;
    runtime_freeze_reason(2, pause ? 1 : 0, "the game's window is in the background");
    // (not with the port's menu open: the player comes back to that menu, and closing it goes on from the same moment)
    if (!pause && was_gameplay && !BbOverlay::MenuOpen()) {
        back_request.store(1, std::memory_order_release);
    }
}

// bbport: the game stands still while the port's own menu is open (the option pause_in_menu, on by default; "Pause
// while the menu is open"), the same freeze as the background pause (another reason bit: either one ending never
// releases the other). The game's threads and clocks stop, and with them its sound (its output thread waits at the
// freeze point); the presenter keeps showing the game's last frame with the menu over it (driver.cpp) and the menu's
// own sounds play on their own streams. Closing the menu goes on from the same moment; the game's pause menu is not
// opened (that is the background pause's return). Checked at the end of every event poll of this thread (the menu
// key's own poll, a few ms apart), so the option changed in the open menu applies at once, and an opening or closing
// from another thread (the menu's own rows, a checkpoint jump, the games' Keyboard / Mouse row) is seen at the next.
// A save the game is writing (mounted, runtime_savedata.c) finishes first: frozen, it stayed half-written for as long
// as the menu was open (the Saves and Checkpoints pages answered "The game is saving" all that time, and the menu's
// Quit cut it short); the freeze follows once it is unmounted (a game frozen a moment after mounting one runs again
// until it is done).
extern "C" int runtime_savedata_mounted(void); // runtime_savedata.c
static void MenuPause() {
    const bool open = BbOverlay::MenuOpen() && BbLive::Window().pause_in_menu;
    const bool saving = open && runtime_savedata_mounted() != 0;
    const bool pause = open && !saving;
    static bool frozen = false;
    if (pause == frozen) {
        return;
    }
    frozen = pause;
    runtime_freeze_reason(8, pause ? 1 : 0, saving ? "the port's menu is open, a save is being written" : "the port's menu is open");
}

namespace Frontend {

WindowSDL::WindowSDL(s32 width_, s32 height_, const char* title) : width{width_}, height{height_} {
    // Gamepads are sampled by runtime_pad.c; their events are pumped here with the window's.
    // Their events come whatever SDL thinks of the keyboard focus; whether the game is in front
    // is decided from Windows instead (window_foreground). BB_PAD_BACKGROUND=0: as before;
    // BB_PAD_BACKGROUND=1: the game also takes them while another window is in front (runtime_pad.c).
    if (const char* env = std::getenv("BB_PAD_BACKGROUND"); !(env && env[0] == '0')) {
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    }
    // Controllers are updated by this window's event pump (SDL's default): this build's runtime_pad.c reads them on
    // the game thread with drakolordx7's active-pad selection and has no pad thread of its own (Mevlock 0.3.6.44's
    // BB_PAD_THREAD, which turned the pump's updates off, is not part of it).
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        UNREACHABLE_MSG("Failed to initialize SDL video: {}", SDL_GetError());
    }
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title);
    // bbport: test windows (scripted runs next to the player's desktop), all off by default:
    //   BB_WINDOW_POS=x,y     where the window opens (e.g. -3000,0: off every screen)
    //   BB_NO_FOCUS=1         never takes the focus or the taskbar button (cannot be activated)
    //   BB_WINDOW_HIDDEN=1    created hidden and never shown; the game keeps rendering, the frame dump still works
    //   BB_WINDOW_MINIMIZED=1 created minimized (the presenter then skips presenting)
    // Otherwise on the primary display (SDL's own default for CENTERED, named here: the game is set up for the primary
    // display's size, runtime_ultrawide.c and the launcher). Fullscreen windows are made there at the display's
    // bounds (SDL_CreateWindowWithProperties), borderless.
    const SDL_DisplayID primary = SDL_GetPrimaryDisplay();
    int pos_x = int(SDL_WINDOWPOS_CENTERED_DISPLAY(primary)), pos_y = int(SDL_WINDOWPOS_CENTERED_DISPLAY(primary));
    if (const char* pos = std::getenv("BB_WINDOW_POS")) {
        int x = 0, y = 0;
        if (std::sscanf(pos, "%d,%d", &x, &y) == 2) {
            pos_x = x;
            pos_y = y;
        }
    }
    const auto flag = [](const char* name) {
        const char* value = std::getenv(name);
        return value && value[0] == '1';
    };
    if (flag("BB_NO_FOCUS")) {
        SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FOCUSABLE_BOOLEAN, false);
        SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_UTILITY_BOOLEAN, true);
        window_focused = false;
    }
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_MINIMIZED_BOOLEAN, flag("BB_WINDOW_MINIMIZED"));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, pos_x);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, pos_y);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width_);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height_);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, true);
    // The mode comes from the settings: the in-game menu (bbport.ini) or BB_FULLSCREEN=1.
    const int display_mode = BbSettings::Get().display_mode;
    const bool fullscreen_on = display_mode != BbSettings::DisplayWindowed;
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, fullscreen_on);
    // Created hidden, at its final size and mode (the swapchain is made once, at that size), and shown once the
    // presenter's first picture is on it (ShowWhenPresented): no empty white window before it. BB_WINDOW_SHOW_EARLY=1:
    // shown at once, as before. (BB_WINDOW_HIDDEN=1: never shown.)
    const char* early = std::getenv("BB_WINDOW_SHOW_EARLY");
    const bool never_shown = flag("BB_WINDOW_HIDDEN");
    shown = (early && early[0] == '1') || never_shown;
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, !shown || never_shown);
    base_title = title;
    window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    ASSERT_MSG(window, "Failed to create window: {}", SDL_GetError());
    SetWindowIcon(window);
    if (display_mode == BbSettings::DisplayExclusive) {
        ApplyDisplayMode(window, display_mode);
    }
    created_ns = SDL_GetTicksNS();
    fullscreen_until_shown = !shown && fullscreen_on;
    windowed_w = width_;
    windowed_h = height_;
    const double desktop_aspect = DesktopAspect(window), windowed_aspect = WindowedAspect();
    start_aspect = fullscreen_on ? desktop_aspect : windowed_aspect;
    // bbport: a game started from the collection menu (run.py sets BB_RAISE_WINDOW) opened behind
    // other windows, as the menu's process had ended: no input until the window was clicked. (A hidden window is
    // raised when it is shown.)
    if (const char* raise = std::getenv("BB_RAISE_WINDOW"); raise && raise[0] == '1') {
        SDL_SetHint(SDL_HINT_FORCE_RAISEWINDOW, "1");
        if (shown) {
            SDL_RaiseWindow(window);
        }
    }

    const char* driver = SDL_GetCurrentVideoDriver();
    const SDL_PropertiesID wp = SDL_GetWindowProperties(window);
#ifdef _WIN32
    if (driver && !std::strcmp(driver, "windows")) {
        window_info.type = WindowSystemType::Windows;
        window_info.render_surface = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    } else
#endif
    if (driver && !std::strcmp(driver, "x11")) {
        window_info.type = WindowSystemType::X11;
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
        window_info.render_surface = reinterpret_cast<void*>(SDL_GetNumberProperty(wp, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
    } else if (driver && !std::strcmp(driver, "wayland")) {
        window_info.type = WindowSystemType::Wayland;
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
        window_info.render_surface = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
    } else {
        UNREACHABLE_MSG("Unsupported SDL video driver {}", driver ? driver : "(none)");
    }
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    width = w;
    height = h;
    LOG_INFO(Frontend, "Window {}x{} on {} ({})", w, h, driver, BbSettings::DisplayModeName(display_mode));
    {
        SDL_Rect bounds{};
        const SDL_DisplayID display = SDL_GetDisplayForWindow(window);
        SDL_GetDisplayBounds(display, &bounds);
        const char* name = SDL_GetDisplayName(display);
        std::printf("Window: %dx%d %s on display %u%s (%s, %dx%d at %d,%d)%s\n", w, h,
                    BbSettings::DisplayModeName(display_mode), unsigned(display),
                    display == primary ? ", the primary" : ", NOT the primary", name ? name : "?", bounds.w,
                    bounds.h, bounds.x, bounds.y, shown ? "" : ", shown at the first picture");
    }
    UpdateOutputSize();
    PublishSizes();
}

void WindowSDL::PublishSizes() {
    const auto field = [](s32 v) { return u64(std::clamp<s32>(v, 0, 0xffff)); };
    sizes.store(field(width.load(std::memory_order_relaxed)) | field(height.load(std::memory_order_relaxed)) << 16 |
                    field(output_width.load(std::memory_order_relaxed)) << 32 |
                    field(output_height.load(std::memory_order_relaxed)) << 48,
                std::memory_order_release);
}

void WindowSDL::UpdateOutputSize() {
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (w <= 0 || h <= 0) {
        return; // minimized: the last size stays
    }
    const bool full = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0 || fullscreen_until_shown;
    unsigned ow = unsigned(w), oh = unsigned(h);
    if (full) {
        bb_fullscreen_size(unsigned(w), unsigned(h), &ow, &oh);
    }
    // The presenter's fit (vk_presenter.cpp OutputRect): the output scaled into the window, shape kept, centred.
    const double scale = std::min(double(w) / ow, double(h) / oh);
    const double fw = ow * scale / w, fh = oh * scale / h;
    picture_w.store(float(fw), std::memory_order_relaxed);
    picture_h.store(float(fh), std::memory_order_relaxed);
    picture_x0.store(float((1.0 - fw) * 0.5), std::memory_order_relaxed);
    picture_y0.store(float((1.0 - fh) * 0.5), std::memory_order_relaxed);
    picture_out_w.store(int(ow), std::memory_order_relaxed);
    picture_out_h.store(int(oh), std::memory_order_relaxed);
    picture_screen_w.store(w, std::memory_order_relaxed);
    picture_screen_h.store(h, std::memory_order_relaxed);
    if (s32(ow) != output_width.load(std::memory_order_relaxed) ||
        s32(oh) != output_height.load(std::memory_order_relaxed)) {
        std::printf("Window: picture %ux%u%s on the screen's %dx%d (%s)\n", ow, oh,
                    ow == unsigned(w) && oh == unsigned(h) ? "" : " scaled", w, h,
                    full ? "fullscreen, borderless" : "window");
        std::fflush(stdout);
    }
    output_width.store(s32(ow), std::memory_order_relaxed);
    output_height.store(s32(oh), std::memory_order_relaxed);
}

void WindowSDL::ShowWhenPresented() {
    if (shown) {
        return;
    }
    const bool presented_now = presented.load(std::memory_order_acquire);
    // (a liveness guard, logged: a renderer that never presents must not leave the game without a window)
    if (!presented_now && SDL_GetTicksNS() - created_ns < 10'000'000'000ull) {
        return;
    }
    shown = true;
    SDL_ShowWindow(window);
    fullscreen_until_shown = false; // (the output size stays as it is until SDL's fullscreen and size events)
    if (const char* raise = std::getenv("BB_RAISE_WINDOW"); raise && raise[0] == '1') {
        SDL_RaiseWindow(window);
    }
    std::printf("Window: shown %s, %.2f s after it was made\n",
                presented_now ? "with the first picture" : "after 10 s without a picture",
                double(SDL_GetTicksNS() - created_ns) / 1e9);
    std::fflush(stdout);
}

WindowSDL::~WindowSDL() {
    SDL_DestroyWindow(window);
}

void WindowSDL::BeginTextInput(const std::string& initial, const std::string& prompt) {
    std::scoped_lock lock{text_mutex};
    text = initial;
    text_prompt = prompt;
    text_state = 0;
    text_requested = true;
}

int WindowSDL::PollTextInput(std::string& out) {
    std::scoped_lock lock{text_mutex};
    out = text;
    return text_state;
}

void WindowSDL::UpdateTextTitle() {
    const std::string title = text_active ? base_title + " \u2014 " + text_prompt + ": " + text + "_  (Enter = OK, Esc = cancel)"
                                          : base_title;
    SDL_SetWindowTitle(window, title.c_str());
    BbOverlay::SetTextEntry(text_active, text_prompt, text);
}

bool WindowSDL::PollEvents() {
    if (const int mode = requested_mode.exchange(-1); mode >= 0) { // the in-game menu asked
        ApplyDisplayMode(window, mode);
        LOG_INFO(Frontend, "Display mode: {}", BbSettings::DisplayModeName(mode));
        std::printf("Window: display mode -> %s\n", BbSettings::DisplayModeName(mode));
    }
    ShowWhenPresented();
    // bbport: the window's options that change while the game runs (bbport_live.h): this thread's boundary. A new
    // Fullscreen value (the in-game menu) is carried out here; Alt+Enter switches without changing the option.
    BbLive::TakeWindow();
    {
        static bool fullscreen_option = BbLive::Window().fullscreen;
        if (const bool wanted = BbLive::Window().fullscreen; wanted != fullscreen_option) {
            fullscreen_option = wanted;
            if (((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0) != wanted) {
                SwitchFullscreen(window, wanted, "Fullscreen (in-game menu)");
            }
        }
    }
    {
        std::scoped_lock lock{text_mutex};
        if (text_requested) { // SDL text input must be toggled from the window thread
            text_requested = false;
            text_active = true;
            SDL_StartTextInput(window);
            UpdateTextTitle();
        }
    }
    if (!text_active) {
        BbOverlay::UpdateTextInput(window);
    }
#ifdef _WIN32
    {
        // In front: the game window, a window it owns (an overlay in exclusive fullscreen), or
        // SDL's keyboard focus on it.
        void* hwnd = SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                            SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
        void* foreground = GetForegroundWindow();
        constexpr unsigned int GA_ROOTOWNER = 3;
        window_foreground = !hwnd || foreground == hwnd ||
                            (foreground && GetAncestor(foreground, GA_ROOTOWNER) == hwnd) ||
                            SDL_GetKeyboardFocus() == window;
    }
#endif
    // Mouse look holds the cursor in the window (relative mode) while the game has the focus;
    // the settings menu, text entry, a game menu and (in play) a held Left Alt give it back.
    {
        static bool drag_was = false;
        static float drag_x = 0.0f, drag_y = 0.0f;
        const bool* keys = SDL_GetKeyboardState(nullptr);
        const bool want = mouse_look && window_focused && !text_active && !menu_cursor && (!game_menu || menu_drag) && input_mode == 0 &&
                          !BbOverlay::CapturesInput() && !(keys && keys[SDL_SCANCODE_LALT]);
        if (want != mouse_captured) {
            ignore_mouse_until = SDL_GetTicks() + 300;
            if (want && menu_drag) SDL_GetMouseState(&drag_x, &drag_y);   // (the cursor comes back where it was taken)
            if (want) {
                // Raw, linear counts for mouse look (as BilalReloaded's port, gow3_mouse.cpp): no system
                // acceleration curve or scale, whatever a user's SDL_* environment variables say.
                SDL_SetHintWithPriority(SDL_HINT_MOUSE_RELATIVE_SYSTEM_SCALE, "0", SDL_HINT_OVERRIDE);
                SDL_SetHintWithPriority(SDL_HINT_MOUSE_RELATIVE_SPEED_SCALE, "1", SDL_HINT_OVERRIDE);
                SDL_SetHintWithPriority(SDL_HINT_MOUSE_RELATIVE_WARP_MOTION, "0", SDL_HINT_OVERRIDE);
            }
            SDL_SetWindowRelativeMouseMode(window, want);
            if (!want && game_menu && drag_was) SDL_WarpMouseInWindow(window, drag_x, drag_y);
            mouse_captured = want;
            std::scoped_lock lock{mouse_mutex};
            look_dx = look_dy = 0.0f;
            MouseForget();
            if (!(want ? menu_drag.load() : (game_menu.load() && drag_was))) mouse_buttons = 0;   // (turning a menu's model: the button is still held, and stays so)
        }
        drag_was = menu_drag;
    }
    UpdateMenuCursor(window, game_menu && !menu_cursor_hidden && input_mode == 0 && !BbOverlay::CapturesInput());
    {   // with a controller in hand, the pointer is out of the way (it comes back with the mouse)
        const bool hide = input_mode != 0 && !text_active && !BbOverlay::CapturesInput();
        if (hide != cursor_hidden_for_pad) {
            cursor_hidden_for_pad = hide;
            if (hide) {
                SDL_HideCursor();
            } else {
                SDL_ShowCursor();
            }
        }
    }
    {   // every controller already plugged in is opened (the ones plugged in later are, at their SDL_EVENT_GAMEPAD_ADDED)
        static bool opened_all = false;
        if (!opened_all) {
            opened_all = true;
            int count = 0;
            if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
                for (int i = 0; i < count; ++i) {
                    SDL_OpenGamepad(ids[i]);
                }
                SDL_free(ids);
            }
        }
        // Mouse look's relative mode hides the cursor itself; otherwise an idle cursor is hidden
        // while the game has the focus and nothing needs it (menu, text entry).
        // While the overlay draws its own cursor (the golden one, or ImGui's), the system one is hidden: one cursor,
        // also in exclusive fullscreen; it comes back with the rules above once the overlay closes.
        const bool overlay_cursor = BbOverlay::DrawsCursor();
        const bool hide = overlay_cursor || (window_focused && !text_active && !BbOverlay::CapturesInput() &&
                                             SDL_GetTicksNS() - cursor_moved_ns > CursorIdleNs);
        // In a game menu the cursor shows a hand over what answers a click (the menu mouse): antikmewzik's golden
        // arrow (normal, hover, pressed), or the system arrow and hand.
        {
            static SDL_Cursor* arrow = nullptr;
            static SDL_Cursor* hand = nullptr;
            static int shown = -1; // 0 arrow, 1 hand, 10 + n golden n
            const int state = menu_cursor ? std::clamp(cursor_state.load(), 0, 2) : 0;
            int want_shape = state == 0 ? 0 : 1;
            if (menu_cursor && GoldenCursorsOn() && !BbOverlay::CapturesInput()) {
                int w = 0, h = 0;
                SDL_GetWindowSizeInPixels(window, &w, &h);
                const int size = BbGoldenCursor::SizeFor(h);
                if (size != golden_size || !golden_cursors[0]) {
                    if (shown >= 10) { // (the one shown is about to be freed)
                        SDL_SetCursor(SDL_GetDefaultCursor());
                        shown = -1;
                    }
                    golden_failed = !BuildGoldenCursors(size);
                }
                if (!golden_failed) {
                    want_shape = 10 + state;
                }
            }
            // (custom build: only once the menu mouse of runtime_menumouse.c, BB_MENU_MOUSE=1, has shown a cursor; the
            // port's own golden arrow is UpdateMenuCursor's)
            if (want_shape != shown && (menu_cursor || shown != -1)) {
                if (!arrow) {
                    arrow = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
                    hand = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER);
                }
                if (SDL_Cursor* c = want_shape >= 10 ? golden_cursors[want_shape - 10] : want_shape ? hand : arrow) {
                    SDL_SetCursor(c);
                }
                shown = want_shape;
            }
        }
        if (!mouse_captured && hide != cursor_hidden) {
            if (hide) {
                SDL_HideCursor();
            } else {
                SDL_ShowCursor();
            }
            cursor_hidden = hide;
        }
    }
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_EVENT_MOUSE_MOTION && !mouse_captured) {
            cursor_moved_ns = SDL_GetTicksNS();
            if (cursor_hidden && !BbOverlay::DrawsCursor()) { // back at once, not at the next poll
                SDL_ShowCursor();
                cursor_hidden = false;
            }
        }
        if (text_active && (event.type == SDL_EVENT_TEXT_INPUT || event.type == SDL_EVENT_KEY_DOWN)) {
            std::scoped_lock lock{text_mutex};
            if (event.type == SDL_EVENT_TEXT_INPUT) {
                text += event.text.text;
            } else if (event.key.key == SDLK_BACKSPACE && !text.empty()) {
                size_t cut = text.size() - 1; // drop one UTF-8 code point
                while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
                text.erase(cut);
            } else if (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER || event.key.key == SDLK_ESCAPE) {
                text_state = event.key.key == SDLK_ESCAPE ? 2 : 1;
                text_active = false;
                SDL_StopTextInput(window);
            }
            UpdateTextTitle();
            continue;
        }
        // Alt+Enter: window <-> fullscreen while playing (SwitchFullscreen). The Enter is kept from the game
        // (Options) until it is released.
        if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
            (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER) && (event.key.mod & SDL_KMOD_ALT)) {
            SwitchFullscreen(window, (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) == 0, "Alt+Enter");
            enter_swallowed = true;
            continue;
        }
        if (event.type == SDL_EVENT_KEY_UP && (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER)) {
            enter_swallowed = false;
        }
        // BB_TEXTURE_DUMP=1: F10 saves the textures of the next frame (user/texture_dump).
        if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_F10 && !event.key.repeat) {
            Vulkan::FrameCapture::ArmTextureDump();
        }
        // F12: a screenshot of the next presented picture (bbport_shot.h).
        if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_F12 && !event.key.repeat) {
            BbShot::Hotkey();
        }
        // The controller finishes the text dialog too: Cross (A) accepts, Circle (B) cancels.
        if (text_active && event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
            (event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ||
             event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST)) {
            std::scoped_lock lock{text_mutex};
            text_state = event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ? 1 : 2;
            text_active = false;
            SDL_StopTextInput(window);
            UpdateTextTitle();
            continue;
        }
        // The screenshot key (a mouse button bound to it stays out of the game, like the menu key).
        if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && IsShareKey(event.key)) {
            share_requested = true;
        } else if ((event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) &&
                   IsShareButton(event.button.button)) {
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                share_requested = true;
            }
            continue;
        }
        // A button released while the overlay window is open (the click that opened it is released over it): the overlay takes the
        // event, but the game must not keep the button as held (Drake fired when the window closed).
        if (event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
            std::scoped_lock lock{mouse_mutex};
            mouse_buttons &= ~MouseBit(event.button.button);
        }
        if (BbOverlay::HandleEvent(event)) {
            continue;
        }
        switch (event.type) {
        case SDL_EVENT_KEY_DOWN:
            if (!event.key.repeat) {
                SetInputMode(0);
            }
            break;
        case SDL_EVENT_GAMEPAD_ADDED:
            SDL_OpenGamepad(event.gdevice.which); // a controller sends events only once opened
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            active_gamepad = event.gbutton.which;
            SetInputMode(ModeOfGamepad(event.gbutton.which));
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION: // a stick pushed well past its drift, or a trigger pulled half way
            if (std::abs(static_cast<int>(event.gaxis.value)) > 16000) {
                active_gamepad = event.gaxis.which;
                SetInputMode(ModeOfGamepad(event.gaxis.which));
            }
            break;
        case SDL_EVENT_GAMEPAD_REMOVED:
            if (active_gamepad == event.gdevice.which) {
                active_gamepad = 0;
            }
            if (SDL_Gamepad* gone = SDL_GetGamepadFromID(event.gdevice.which)) {
                SDL_CloseGamepad(gone);
            }
            if (input_mode != 0) {
                int count = 0;
                SDL_free(SDL_GetGamepads(&count));
                if (count == 0) {
                    SetInputMode(0);
                }
            }
            break;
        default:
            break;
        }
        switch (event.type) {
        case SDL_EVENT_MOUSE_MOTION:
            // (not just after the pointer was captured or given back: SDL may report the jump of the cursor as a motion)
            if (SDL_GetTicks() >= ignore_mouse_until && std::fabs(event.motion.xrel) + std::fabs(event.motion.yrel) >= 2.0f) {
                SetInputMode(0);
            }
            if (mouse_captured || menu_drag) {
                std::scoped_lock lock{mouse_mutex};
                MouseReportAdd(event.motion.timestamp, event.motion.xrel, event.motion.yrel);
                mouse_cum_x += event.motion.xrel;
                mouse_cum_y += event.motion.yrel;
                mouse_marks[mouse_mark_next] = {event.motion.timestamp, mouse_cum_x, mouse_cum_y};
                mouse_mark_next = (mouse_mark_next + 1) % mouse_marks.size();
                mouse_mark_count = std::min(mouse_mark_count + 1, mouse_marks.size());
                look_dx += event.motion.xrel;
                look_dy += event.motion.yrel;
            }
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP: {
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                SetInputMode(0);
            }
            std::scoped_lock lock{mouse_mutex};
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && !BbOverlay::CapturesInput()) {
                mouse_buttons |= MouseBit(event.button.button);
            } else {
                mouse_buttons &= ~MouseBit(event.button.button);
            }
            break;
        }
        case SDL_EVENT_MOUSE_WHEEL: {
            SetInputMode(0);
            std::scoped_lock lock{mouse_mutex};
            const float y = event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -event.wheel.y : event.wheel.y;
            mouse_wheel += y > 0 ? 1 : y < 0 ? -1 : 0;
            break;
        }
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
        case SDL_EVENT_WINDOW_RESTORED:
            window_focused = true;
            BackgroundPause(false);
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST: {
            window_focused = false;
            enter_swallowed = false; // its key-up may go to another window
            BackgroundPause(true);
            std::scoped_lock lock{mouse_mutex};
            mouse_buttons = 0;
            break;
        }
        case SDL_EVENT_WINDOW_MINIMIZED:
            BackgroundPause(true);
            break;
        case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
        case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
            UpdateOutputSize();
            PublishSizes();
            break;
        // The desktop's shape for the in-game menu's Fullscreen row and Alt+Enter (review 2026-11-27b window M2: it
        // was seen only at start and at a switch): again when the desktop's mode changes or the window moves to
        // another display.
        case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
            DesktopAspect(window);
            UpdateOutputSize();
            PublishSizes();
            break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_RESIZED: {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(window, &w, &h);
            UpdateOutputSize(); // before the size: the presenter reads both (the output first fits any swapchain)
            width = w;
            height = h;
            PublishSizes();
            if (event.type == SDL_EVENT_WINDOW_RESIZED && event.window.data1 > 0 && event.window.data2 > 0 &&
                !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN)) {
                windowed_w = event.window.data1;
                windowed_h = event.window.data2;
                WindowedAspect();
            }
            break;
        }
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            is_open = false;
            break;
        default:
            break;
        }
    }
    // The window mode change (or another window holding the keys meanwhile) can swallow Enter's key-up:
    // once neither Enter is held, the game gets Enter again.
    if (enter_swallowed.load(std::memory_order_relaxed)) {
        const bool* keys = SDL_GetKeyboardState(nullptr);
        if (!keys || (!keys[SDL_SCANCODE_RETURN] && !keys[SDL_SCANCODE_KP_ENTER])) enter_swallowed = false;
    }
    MenuPause(); // (after the events: the menu key's own poll)
    return is_open;
}

} // namespace Frontend
