// In-game overlay menu built with Dear ImGui (Metal renderer on macOS, Vulkan elsewhere; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#ifdef __APPLE__
#import <Metal/Metal.h>
#endif
#include <SDL3/SDL.h>
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <atomic>
#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

#include "imgui.h"
#include "peer_ping.h"
#include "../hle/pla_world_tags.h"
#ifdef IMGUI_ENABLE_FREETYPE
#include "misc/freetype/imgui_freetype.h"
#endif
#include "victor.h"
#include "../net_lobby.h"
#include "../net_voice.h"
extern "C" const char *rt_version(void);
#include "option_rows.h"
#include "imgui_internal.h"  // (NavCursorVisible)
#include "osk.h"
#include "pad_nav.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
extern "C" bool vk_imgui_backend_init(void);  // runtime/nvn/vulkan/imgui_glue.cpp
// runtime/nvn/vulkan/device.c: the command buffer ImGui records into (a secondary one the recorder thread executes in
// the window image's commands, or that buffer itself after the recorder caught up), then handed back
extern "C" void *vk_overlay_begin(void *window_cmd);
extern "C" void vk_overlay_end(void *window_cmd, void *cmd);
extern "C" int vk_hdr_state(void);  // device.c: 0 the display isn't in HDR mode, 1 it is, 2 HDR output on
#endif

extern "C" {
#include "../hle.h"
#include "../settings.h"
#include "../perfmon.h"
extern int g_game_is_la;  // runtime/kernel.c: Link's Awakening (its own tabs: randomizer, warp, cheats...)
extern int g_start_screen;
extern bool g_za_frame_hook, g_fps60_fell_back;  // runtime/hle/framepace.c
bool am_handheld(void);                          // runtime/services/am.c
#include "menu.h"
void input_reset(void);
void save_editor_draw(float scale);  // save_editor.mm
extern "C" int game_in_play(void);  // hle/warp.c
void save_editor_on_open(void);
void rando_tab_draw(float scale);
bool warp_tab_draw(float scale);  // warp_tab.mm: true when a warp started
extern "C" void cheats_draw(float scale);  // cheats.mm
void pla_cheats_draw(float scale);         // pla_cheats_ui.mm (Pokémon Legends: Arceus)
extern "C" int settings_on_steam_deck(void);  // settings.c
extern "C" void difficulty_draw(float scale);  // difficulty.mm
void controls_tab_draw(float scale);  // controls_ui.mm
bool controls_ui_took_back(void);
bool rando_tab_took_back(void);  // rando_tab.mm: B went back from the Triforce hunt's count
#include "../input_bind.h"
#include "../paths.h"
}


// ------------------------------------------------------------------ state shared with the main thread
static std::atomic<bool> g_open{false};
static std::atomic<bool> g_text_busy{false};  // a text field / the on-screen keyboard has the keys (render thread: ui_text_busy)
static std::atomic<bool> g_want_fullscreen_apply{false};

struct QEvent {
    enum { KEY, ANALOG, MOUSE_POS, MOUSE_BUTTON, WHEEL, TEXT } kind;
    ImGuiKey key;
    bool down;
    float value, x, y;
    int button;
    char text[32];
};
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<QEvent> q_events;
static float g_pixel_density = 1;

static void push(const QEvent &e) {
    pthread_mutex_lock(&q_lock);
    q_events.push_back(e);
    pthread_mutex_unlock(&q_lock);
}

// A line at the bottom of the screen for a few seconds, from any thread (runtime/hle/framepace.c: 60 fps turned off)
static char g_notice_text[256];
static std::atomic<uint64_t> g_notice_until{0};
extern "C" void menu_notice(const char *text, int seconds) {
    pthread_mutex_lock(&q_lock);
    snprintf(g_notice_text, sizeof g_notice_text, "%s", text);
    pthread_mutex_unlock(&q_lock);
    g_notice_until = SDL_GetTicks() + (uint64_t)seconds * 1000;
}

bool menu_is_open(void) { return g_open.load(); }
static void set_open(bool open);
extern "C" void menu_test_open(void) {
    set_open(true);
    if (getenv("LARECOMP_MENU_TAB")) { extern int g_tab_request_ext; g_tab_request_ext = atoi(getenv("LARECOMP_MENU_TAB")); }
}

void menu_tabs_focus(bool first_tab);
static void set_open(bool open) {
    if (open == g_open.load()) return;
    g_open.store(open);
    input_reset();  // nothing held while the menu had focus leaks into the game
    bind_capture_cancel();
    if (open) {
        save_editor_on_open();
        static bool opened;  // the controller's cursor: the first tab (Controls) the first time this session, later the
        menu_tabs_focus(!opened);  // selected one
        opened = true;
    }
    else { settings_save(); osk_cancel(); g_text_busy = false; }
}

static ImGuiKey key_from_scancode(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
    case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
    case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
    case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
    case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
    case SDL_SCANCODE_LGUI: return ImGuiKey_LeftSuper;
    case SDL_SCANCODE_RGUI: return ImGuiKey_RightSuper;
    case SDL_SCANCODE_A: return ImGuiKey_A;
    case SDL_SCANCODE_C: return ImGuiKey_C;
    case SDL_SCANCODE_V: return ImGuiKey_V;
    case SDL_SCANCODE_X: return ImGuiKey_X;
    case SDL_SCANCODE_Z: return ImGuiKey_Z;
    case SDL_SCANCODE_Q: return ImGuiKey_Q;  // previous tab
    case SDL_SCANCODE_E: return ImGuiKey_E;  // next tab
    default: return ImGuiKey_None;
    }
}


// ---- software keyboard (runtime/hle/swkbd.c: the game's name entry etc.) --------------------------------------
// The game thread waits in menu_keyboard_run (re-presenting the last frame); this dialog takes the text: typed
// directly when the player last used a keyboard, an on-screen keyboard (d-pad + confirm, back deletes, Start / + OK; buttons as in pad_nav.h) when
// they last used a controller.
static std::atomic<int> g_kbd{0};  // 1 open, 2 confirmed, 3 cancelled
static std::atomic<bool> g_last_pad{false};
static char g_kbd_text[96];
static int g_kbd_max = 8;
static bool capturing() { return g_open.load() || g_kbd.load() == 1; }
// The game's name limit counts characters as the console's keyboard does, in UTF-16 units (a character past U+FFFF
// takes two); the text is UTF-8. Cuts s after max_units of them, only between characters (a character left incomplete
// - a cut inside it, or bytes that are no character - goes too, with the rest), and returns how many units are left.
static int kbd_cut(char *s, int max_units) {
    int units = 0;
    for (unsigned char *p = (unsigned char *)s; *p;) {
        int n = *p < 0x80 ? 1 : *p >= 0xc2 && *p <= 0xdf ? 2 : *p >= 0xe0 && *p <= 0xef ? 3 : *p >= 0xf0 && *p <= 0xf4 ? 4 : 0;
        int i = 1;
        while (i < n && (p[i] & 0xc0) == 0x80) i++;
        if (i == n && n > 2 && ((*p == 0xe0 && p[1] < 0xa0) || (*p == 0xed && p[1] > 0x9f) || (*p == 0xf0 && p[1] < 0x90) ||
                                (*p == 0xf4 && p[1] > 0x8f)))
            n = 0;  // (overlong, a surrogate or past U+10FFFF: the game's UTF-8 conversion refuses those too)
        int u = n == 4 ? 2 : 1;
        if (!n || i < n || units + u > max_units) { *p = 0; break; }
        units += u, p += n;
    }
    return units;
}
// The game gets no input while this is true (runtime/hle/input.c): menu or name entry up.
extern "C" bool menu_input_captured(void) { return capturing(); }

static int g_voice_capture = 0;  // 0 = none, 1 = push-to-talk key, 2 = mic on/off key
extern "C" bool menu_ptt_capturing(void);
extern "C" bool menu_ptt_capture_key(int scancode);
extern "C" const char *launcher_pla_mission_title(int m);
// The launcher's online backend setup (save verifier + save path + profile scan); the in-game Online tab calls these
// since it has no launcher loop (runtime/ui/launcher.mm).
extern "C" void launcher_online_prepare(void);
extern "C" void launcher_online_rescan_profile(void);
extern "C" void launcher_get_online_profile(
    bool *has_save, bool *eligible, bool *save_valid,
    char name_out[16], uint32_t *tid, uint8_t *mission_num,
    uint8_t *max_pkmn_level, uint8_t *star_rank,
    uint8_t party_check_out[6 * 18], uint8_t *party_check_count,
    char save_err_out[160], int *party_count_out, bool *in_galaxy_out);

bool menu_handle_event(const SDL_Event *e) {
    static bool back_down, start_down;
    if (g_open.load() && bind_capture_event(e)) return true;  // Controls tab waiting for a new binding: it takes the press
    if (e->type == SDL_EVENT_KEY_DOWN) g_last_pad = false;
    if (g_voice_capture && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat)
        return menu_ptt_capture_key((int)e->key.scancode);
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) g_last_pad = true;
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {  // Enter confirms, Esc cancels
        if (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER) { g_kbd = 2; return true; }
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { g_kbd = 3; return true; }
    }
    // typing (a text field, the on-screen keyboard, the name entry): keys are text, not menu shortcuts
    bool typing = g_kbd.load() == 1 || (g_open.load() && g_text_busy.load());
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F1 ||
                               (e->key.scancode == SDL_SCANCODE_ESCAPE && !g_open.load()))) {
            if (!typing) set_open(!g_open.load());  // (Esc with the menu open goes to ImGui below: it cancels a field)
            return true;
        }
        if (!e->key.repeat && !typing && g_settings.mic_toggle_key >= 4 &&
            (int)e->key.scancode == g_settings.mic_toggle_key) {
            g_settings.mic_enabled = !g_settings.mic_enabled;
            settings_save();
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F11 ||
                               (e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) ||
                               (e->key.scancode == SDL_SCANCODE_F && (e->key.mod & SDL_KMOD_GUI) && (e->key.mod & SDL_KMOD_CTRL)))) {
            g_settings.fullscreen = !g_settings.fullscreen;
            g_want_fullscreen_apply.store(true);
            settings_save();
            return true;
        }
        /* fallthrough */
    case SDL_EVENT_KEY_UP: {
        if (!capturing()) return false;
        bool down = e->type == SDL_EVENT_KEY_DOWN;
        if (down && e->key.scancode == SDL_SCANCODE_ESCAPE) {  // Esc: back out of popups, else close
            QEvent q = {};
            q.kind = QEvent::KEY; q.key = ImGuiKey_Escape; q.down = true; push(q);
            q.down = false; push(q);
            return true;
        }
        ImGuiKey k = key_from_scancode(e->key.scancode);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::TEXT; strlcpy(q.text, e->text.text, sizeof q.text); push(q); }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        // Queue Start with the letter buttons. Confirming here can wake the game
        // before the on-screen keyboard has processed the last button press.
        bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) back_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START) start_down = down;
        if (down && !typing && ((back_down && start_down) || e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE)) {
            set_open(!g_open.load());
            return true;
        }
        if (!capturing()) return false;
        ImGuiKey k = ui_pad_key(e->gbutton.which, e->gbutton.button, down);  // (confirm / back: pad_nav.h)
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (!capturing()) return false;
        float v = e->gaxis.value / 32767.0f;
        QEvent q = {};
        q.kind = QEvent::ANALOG;
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX:
            q.key = ImGuiKey_GamepadLStickLeft; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickRight; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFTY:
            q.key = ImGuiKey_GamepadLStickUp; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickDown; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: q.key = ImGuiKey_GamepadL2; q.value = v; push(q); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: q.key = ImGuiKey_GamepadR2; q.value = v; push(q); break;
        default: break;
        }
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::MOUSE_POS; q.x = e->motion.x * g_pixel_density; q.y = e->motion.y * g_pixel_density; push(q); }
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (!capturing()) return false;
        {
            QEvent q = {};
            q.kind = QEvent::MOUSE_BUTTON;
            q.button = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 : 2;
            q.down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            push(q);
        }
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::WHEEL; q.x = e->wheel.x; q.y = e->wheel.y; push(q); }
        return true;
    default:
        return false;
    }
}

#ifdef _WIN32
#include "../platform/world_windows.h"
static void arrange_world_window(SDL_Window *window, bool launched) {
    static const bool enabled = getenv("LARECOMP_WORLD_TILES") && !getenv("LARECOMP_HIDDEN");
    if (!enabled) return;
    static Uint64 next;
    static int previous = -1;
    static WINDOWPLACEMENT original = {};
    Uint64 now = SDL_GetTicks();
    if (!launched && now < next) return;
    next = now+500;
    HWND hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    RECT tile;
    int slot = world_window_slot(hwnd, &tile);
    if (!hwnd || (previous == slot && !launched)) return;
    if (slot >= 0) {
        SDL_SetWindowFullscreen(window, false);
        SDL_SyncWindow(window);
        if (previous < 0) {
            original.length = sizeof original;
            GetWindowPlacement(hwnd, &original);
        }
        if (IsZoomed(hwnd)) ShowWindow(hwnd, SW_RESTORE);
        SetWindowPos(hwnd, nullptr, tile.left, tile.top, tile.right-tile.left, tile.bottom-tile.top,
                     SWP_NOACTIVATE | SWP_NOZORDER);
    } else if (previous >= 0) {
        SetWindowPlacement(hwnd, &original);
        if (!g_start_screen && g_settings.fullscreen) SDL_SetWindowFullscreen(window, true);
    }
    previous = slot;
}
#endif

extern "C" uint32_t g_window_resize_request;  // (test scripts: runtime/hle/input.c "resize")
void menu_apply_window_requests(void *win) {
    SDL_Window *w = (SDL_Window *)win;
    g_pixel_density = SDL_GetWindowPixelDensity(w);
    static bool text_input;
    bool want_text = capturing();
    // A focus loss (an overlay, a click on another window) stops SDL's text input by itself. Re-arm it when the
    // window has the focus again: the open/closed transition alone left the field unable to take typed text
    // (upstream 02b53a0; the name entry, issue #20).
    if (want_text && !SDL_TextInputActive(w)) SDL_StartTextInput(w);
    else if (!want_text && text_input) SDL_StopTextInput(w);
    text_input = want_text;
    static bool first_game = true;
#ifdef _WIN32
    bool launched = !g_start_screen && first_game;
#endif
    if (g_start_screen) {
        if (g_want_fullscreen_apply.exchange(false)) {
            SDL_SetWindowFullscreen(w, g_settings.fullscreen);
        }
    } else {
        if (first_game || g_want_fullscreen_apply.exchange(false)) {
            first_game = false;
            SDL_SetWindowFullscreen(w, g_settings.fullscreen);
        }
    }
#ifdef _WIN32
    arrange_world_window(w, launched);
#endif
    if (uint32_t r = __atomic_exchange_n(&g_window_resize_request, 0u, __ATOMIC_RELAXED))
        SDL_SetWindowSize(w, (int)(r >> 16), (int)(r & 0xffff));
}

// ------------------------------------------------------------------ render thread
static bool g_inited;
static ImGuiContext *g_ctx;  // ours: the start screen (back to it after a reboot) has its own context
static ImFont *g_font, *g_font_big;
static ImFont *g_menu_font, *g_menu_font_big;  // the menu window (Baloo 2); everything else keeps g_font
// The Online tab's launcher-parity fonts (baked at 2.25x the launcher's nominal 720p sizes, like launcher.mm's F_*):
// with the menu's io.FontGlobalScale = H/1080 they land on the launcher's pixels at 16:9 (see ol_font_scale).
static ImFont *LO_F_SMALL, *LO_F_BODY, *LO_F_LABEL, *LO_F_H2, *LO_F_H1, *LO_F_BTN;
static int g_tab, g_tab_request = -2;  // (-2: no request; -1 is the Prelaunch tab)
static int g_focus_tab = -99;  // put the nav cursor on this tab next frame (-100: the selected one; -99: none)
static int g_focus_frames;

// The start screen's Settings opening: the controller's cursor starts on the first tab the first time in a session,
// later on the tab that's selected
static bool g_page_fresh_seen;  // (focus_check: the menu opened)
static bool g_page_fresh;  // the page shown hasn't been entered yet: the first Down goes to its first enabled row
static bool g_page_focus_next;  // (that page has no option rows: its first control takes the cursor next frame)
static int g_shown_tab = -1000;  // the page drawn last (its id)
void menu_tabs_focus(bool first_tab) {
    g_focus_tab = first_tab ? -1 : -100, g_focus_frames = 0, g_page_fresh = g_page_fresh_seen = true;
}
int g_tab_request_ext = -1;

// ZA Recomp's look, as its start screen: night blue panels, gold for what's selected, teal for headings
static void style_init(void) {
    ImGuiStyle &s = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    s.WindowRounding = 10; s.FrameRounding = 6; s.GrabRounding = 5; s.TabRounding = 5; s.ChildRounding = 8;
    s.PopupRounding = 9;
    s.WindowPadding = ImVec2(28, 24); s.FramePadding = ImVec2(14, 8); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 1; s.PopupBorderSize = 1; s.ScrollbarSize = 16; s.TabBarBorderSize = 1;
    ImVec4 *c = s.Colors;
    ImVec4 gold(1.0f, 0.54f, 0.44f, 1), gold_dim(0.82f, 0.36f, 0.33f, 1), glass(1, 1, 1, 0.07f), glass_hi(1, 1, 1, 0.13f);
    c[ImGuiCol_WindowBg] = ImVec4(0.085f, 0.074f, 0.145f, 0.95f);
    c[ImGuiCol_ChildBg] = ImVec4(0.16f, 0.14f, 0.24f, 0.80f);
    c[ImGuiCol_PopupBg] = ImVec4(0.125f, 0.105f, 0.19f, 0.98f);
    c[ImGuiCol_Border] = ImVec4(1, 1, 1, 0.10f);
    c[ImGuiCol_Text] = ImVec4(0.93f, 0.95f, 0.96f, 1);
    c[ImGuiCol_TextDisabled] = ImVec4(0.62f, 0.70f, 0.76f, 1);
    c[ImGuiCol_FrameBg] = glass;
    c[ImGuiCol_FrameBgHovered] = glass_hi;
    c[ImGuiCol_FrameBgActive] = ImVec4(1.0f, 0.54f, 0.44f, 0.25f);
    c[ImGuiCol_Button] = glass;
    c[ImGuiCol_ButtonHovered] = ImVec4(1.0f, 0.54f, 0.44f, 0.30f);
    c[ImGuiCol_ButtonActive] = ImVec4(1.0f, 0.54f, 0.44f, 0.50f);
    c[ImGuiCol_Header] = glass_hi;
    c[ImGuiCol_HeaderHovered] = ImVec4(1.0f, 0.54f, 0.44f, 0.22f);
    c[ImGuiCol_HeaderActive] = ImVec4(1.0f, 0.54f, 0.44f, 0.38f);
    c[ImGuiCol_Tab] = ImVec4(.20f, .17f, .30f, .76f);
    c[ImGuiCol_TabHovered] = ImVec4(1, 1, 1, 0.12f);
    c[ImGuiCol_TabSelected] = ImVec4(1.0f, 0.54f, 0.44f, 0.20f);
    c[ImGuiCol_TabSelectedOverline] = gold;
    c[ImGuiCol_TabDimmed] = c[ImGuiCol_Tab];
    c[ImGuiCol_TabDimmedSelected] = c[ImGuiCol_TabSelected];
    c[ImGuiCol_CheckMark] = gold;
    c[ImGuiCol_SliderGrab] = gold_dim;
    c[ImGuiCol_SliderGrabActive] = gold;
    c[ImGuiCol_NavCursor] = gold;
    c[ImGuiCol_Separator] = ImVec4(1, 1, 1, 0.10f);
    c[ImGuiCol_TableHeaderBg] = ImVec4(1, 1, 1, 0.06f);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(1, 1, 1, 0.14f);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_WindowBg];
}


#ifdef __APPLE__
static void init(id<MTLDevice> dev) {
#else
static void init(void) {
#endif
    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.IniFilename = NULL;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    char dejavu[1024];  // none of the system's: the bundled DejaVu Sans (third_party/fonts/DejaVu, in every release)
    const char *bundled = rt_resource("DejaVuSans.ttf", "third_party/fonts/DejaVu/DejaVuSans.ttf", dejavu, sizeof dejavu) ? dejavu : NULL;
    const char *paths[] = {"/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                           "C:/Windows/Fonts/segoeui.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                           "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf", bundled};
    for (const char *p : paths) {
        if (!p) continue;
        if (FILE *f = fopen(p, "rb")) fclose(f);  // a missing file is an assertion in ImGui, not a NULL return
        else continue;
        if (!g_font) g_font = io.Fonts->AddFontFromFileTTF(p, 34, &cfg);
        if (g_font && !g_font_big) { ImFontConfig b = cfg; b.FontNo = 0; g_font_big = io.Fonts->AddFontFromFileTTF(p, 56, &b); }
    }
    // the menu window itself: Baloo 2 SemiBold, as on the start screen (shipped, OFL), at its Settings window's sizes; the
    // FPS counter, overlays and on-screen keyboard keep the fonts above
    char baloo[1024];
    bool has_baloo = false;
    if (const char *f = getenv("LARECOMP_MENU_FONT")) strlcpy(baloo, f, sizeof baloo);  // (test) another weight / face
    if (getenv("LARECOMP_MENU_FONT") || rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", baloo, sizeof baloo)) {
        g_menu_font = io.Fonts->AddFontFromFileTTF(baloo, 39, &cfg);
        g_menu_font_big = io.Fonts->AddFontFromFileTTF(baloo, 72, &cfg);
        has_baloo = g_menu_font && g_menu_font_big;
    }
    // Online tab: the launcher's own Baloo sizes (F_SMALL..F_H1) with its glyph ranges, so its list, active-lobby view
    // and modals are 1:1 with the start screen. Baked at units*1.5*1.5 = 2.25x like launcher.mm's F_* (Baloo 2 runs
    // small: its nominal size needs a 1.5x pixel factor); drawn text uses AddText at units*1.5*ol_u, widgets go through
    // io.FontGlobalScale = H/1080 = (H/720)/1.5 at 16:9 (equal to the launcher's 2.25u * g_s*0.5 * 4/3 = 1.5u*g_s).
    static const ImWchar ol_ranges[] = {0x20, 0xFF, 0x2013, 0x2014, 0x2022, 0x2022, 0x2026, 0x2026, 0x2039, 0x203A,
                                        0x2192, 0x2192, 0x2264, 0x2264, 0x25B8, 0x25B8, 0x2713, 0x2713, 0};
    static const ImWchar ol_sym_ranges[] = {0x2013, 0x2014, 0x2022, 0x2022, 0x2264, 0x2264, 0x25B8, 0x25B8,
                                            0x2605, 0x2605, 0x2713, 0x2713, 0};
    const char *ol_sym = bundled;
    if (!ol_sym) {
        if (FILE *sf = fopen("C:/Windows/Fonts/seguisym.ttf", "rb")) { fclose(sf); ol_sym = "C:/Windows/Fonts/seguisym.ttf"; }
        else if (FILE *sf2 = fopen("C:/Windows/Fonts/segoeui.ttf", "rb")) { fclose(sf2); ol_sym = "C:/Windows/Fonts/segoeui.ttf"; }
    }
    auto ol_merge_syms = [&](float units) {
        if (!ol_sym) return;
        ImFontConfig scfg;
        scfg.MergeMode = true;
        scfg.PixelSnapH = true;
        io.Fonts->AddFontFromFileTTF(ol_sym, units * 1.5f * 1.45f, &scfg, ol_sym_ranges);
    };
    if (has_baloo) {
        auto ol_add = [&](float units) { return io.Fonts->AddFontFromFileTTF(baloo, units * 1.5f * 1.5f, &cfg, ol_ranges); };
        LO_F_SMALL = ol_add(13); ol_merge_syms(13);
        LO_F_BODY = ol_add(15); ol_merge_syms(15);
        // Windows color emoji (seguiemj.ttf) into F_BODY, as on the start screen (WCHAR32 + FreeType LoadColor)
        static const ImWchar ol_emoji_ranges[] = {0x2600, 0x27BF, 0x2B00, 0x2BFF, 0x1F000, 0x1FAFF, 0};
        const char *emoji_font = "C:/Windows/Fonts/seguiemj.ttf";
        if (FILE *ef = fopen(emoji_font, "rb")) {
            fclose(ef);
            ImFontConfig ecfg;
            ecfg.MergeMode = true;
            ecfg.PixelSnapH = true;
#ifdef IMGUI_ENABLE_FREETYPE
            ecfg.FontBuilderFlags |= ImGuiFreeTypeBuilderFlags_LoadColor;
#endif
            ecfg.GlyphOffset = ImVec2(0.0f, 2.0f);
            io.Fonts->AddFontFromFileTTF(emoji_font, 15 * 1.5f * 1.5f * 0.60f, &ecfg, ol_emoji_ranges);
        }
        LO_F_LABEL = ol_add(17); ol_merge_syms(17);
        LO_F_H2 = ol_add(26);
        LO_F_BTN = ol_add(28);
        LO_F_H1 = ol_add(56);
    }
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_big) g_font_big = g_font;
    if (!g_menu_font || !g_menu_font_big) g_menu_font = g_font, g_menu_font_big = g_font_big;
    if (!has_baloo) LO_F_SMALL = LO_F_BODY = LO_F_LABEL = LO_F_H2 = LO_F_BTN = LO_F_H1 = g_menu_font;
    style_init();
#ifdef __APPLE__
    ImGui_ImplMetal_Init(dev);
#else
    vk_imgui_backend_init();
#endif
    g_inited = true;
}

static void drain_events(ImGuiIO &io) {
    pthread_mutex_lock(&q_lock);
    std::vector<QEvent> ev;
    ev.swap(q_events);
    pthread_mutex_unlock(&q_lock);
    for (const QEvent &q : ev) {
        switch (q.kind) {
        case QEvent::KEY: io.AddKeyEvent(q.key, q.down); break;
        case QEvent::ANALOG: io.AddKeyAnalogEvent(q.key, q.value > 0.1f, q.value); break;
        case QEvent::MOUSE_POS: io.AddMousePosEvent(q.x, q.y); break;
        case QEvent::MOUSE_BUTTON: io.AddMouseButtonEvent(q.button, q.down); break;
        case QEvent::WHEEL: io.AddMouseWheelEvent(q.x, q.y); break;
        case QEvent::TEXT: io.AddInputCharactersUTF8(q.text); break;
        }
    }
}

static bool menu_la_tabs = true;  // tabs_body: Link's Awakening's tabs and rows are shown (false: ZA Recomp's own set)
extern "C" bool menu_la_rows(void) { return menu_la_tabs; }  // (runtime/ui/controls_ui.mm)
extern "C" void renderer_get_scale(float *sx, float *sy);
extern "C" int input_pad_family(void);  // runtime/hle/input.c
extern "C" double output_scale_dynamic_factor(void);

static void tab_display(bool in_game) {
    float scale = ImGui::GetFontSize() / 34;
    bool la = g_game_is_la && menu_la_tabs;  // (Link's Awakening's own rows)
    opt_begin("##video", scale);
    opt_section("Display");
    const char *aspects[] = {"Unlocked (ultrawide)", "Original 16:9"};
    opt_choice("Aspect ratio", &g_settings.aspect, aspects, 2, ASPECT_UNLOCKED,
               "Unlocked: the view fills the window, so wider (or taller) windows show more of the world - up to "
                  "ultrawide 21:9 / 32:9, detected from the window by itself. Experimental in Pokémon Legends: Arceus: "
                  "report what looks wrong (issue #1). Original 16:9: the game's own framing, with bars.");
    bool fs = g_settings.fullscreen;
    if (opt_toggle("Fullscreen", &fs, false,
                   "Fills the screen. Also: F11, Alt+Enter or Cmd+Ctrl+F.")) {
        g_settings.fullscreen = fs;
        g_want_fullscreen_apply.store(true);
    }
    opt_toggle("Show FPS", &g_settings.show_fps, false,
               "Shows the frame rate in the top right corner.");
    {   // Pokémon Z-A's frame mode (runtime/hle/framepace.c rt_za_frame_cfg): applies from the next frame. Two rows: the
        // rate, and whether 60 falls back to 30 by itself (fps60_lock off) - that fallback is the player's own choice,
        // the recommended settings (settings.c) set 60 without it. Shown on the start screen too (saved for the next
        // start); in game only with the frame hook (a supported game version).
        if (!in_game || g_za_frame_hook) {  // (g_game_is_la stays 1 until the boot: no help on the start screen)
            int fr = g_settings.fps60 ? 1 : 0;
            // (Pokémon Legends: Arceus at 60: runtime/hle/framepace.c rt_pla_is_60fps - the systems that count frames)
            const char *rates[] = {"30 fps (Switch)",
                                   "60 fps"};
            if (opt_choice("Frame rate", &fr, rates, 2, 0,
                           "30 fps: original Switch cadence.\n"
                              "60 fps: smooth 60 fps camera, movement, battles, and physics scaled via delta time. "
                              "Frame generation can show 120 on top of 60 fps."))
                g_settings.fps60 = fr == 1;
            bool fall = !g_settings.fps60_lock;
            ImGui::BeginDisabled(!g_settings.fps60);
            if (opt_toggle("Drop to 30 fps when needed", &fall, false,
                           "With 60 fps: when this PC doesn't keep 60 for a few seconds, the game goes back to 30 fps by "
                              "itself instead of running in slow motion (choose 60 fps again to retry). Off: it stays at "
                              "60 - smoother when the PC keeps up, slow motion whenever it doesn't."))
                g_settings.fps60_lock = !fall;
            ImGui::EndDisabled();
            if (in_game && g_settings.fps60 && g_fps60_fell_back)
                ImGui::TextColored(ImVec4(1.0f, 0.54f, 0.44f, 1), "%s",
                                   "Running at 30 fps: this PC didn't keep 60 fps.");
        }
    }
#ifndef __APPLE__
    {   // Vertical sync and presentation mode
        int vs = g_settings.vsync;
        const char *vs_names[] = {
            "Off (Mailbox)",
            "On (VSync 60 Hz)",
            "Off (Uncapped)"
        };
        if (opt_choice("VSync Mode", &vs, vs_names, 3, 0,
                       "Off (Mailbox): newest frame shown at display refresh - tear-free low latency, optimal for Frame Generation.\n"
                          "On (VSync 60 Hz): locks presentation to 60 Hz display refresh (FIFO).\n"
                          "Off (Unlimited): presents without waiting for the display (lowest latency, may tear), still capped at "
                          "the chosen 30 / 60 fps - above that, the game's frame-counting systems (menus, thrown food) ran too fast.")) {
            g_settings.vsync = vs;
            g_settings.present_fifo = (vs == 1);
        }
    }
#endif
#ifndef __APPLE__
    {   // HDR output (runtime/nvn/vulkan/device.c create_swapchain, exec.c vk_hdr_encode): applies at once
        bool avail = vk_hdr_state() > 0;
        opt_toggle("HDR", &g_settings.hdr, false,
                   avail ? "For HDR displays: the game's bright highlights - sky, sun, lights, neon - get brighter than "
                              "white, up to the peak brightness below. The HUD and menus stay at the UI brightness."
                         : "Needs an HDR display with HDR turned on in Windows (Settings > System > Display > Use HDR).");
        if (g_settings.hdr) {
            static const int peaks[] = {400, 600, 800, 1000, 1500}, papers[] = {100, 150, 200, 250, 300};
            static const char *const peak_names[] = {"400 nits", "600 nits", "800 nits", "1000 nits", "1500 nits"};
            static const char *const paper_names[] = {"100 nits", "150 nits", "200 nits", "250 nits", "300 nits"};
            int pk = 0, pw = 0;
            for (int i = 0; i < 5; i++) {
                if (abs(peaks[i] - g_settings.hdr_peak) < abs(peaks[pk] - g_settings.hdr_peak)) pk = i;
                if (abs(papers[i] - g_settings.hdr_paper) < abs(papers[pw] - g_settings.hdr_paper)) pw = i;
            }
            if (opt_choice("HDR peak brightness", &pk, peak_names, 5, 1,
                           "The brightest highlights. Set it to your display's peak (its HDR rating: DisplayHDR 600 = 600 "
                              "nits) or a little below."))
                g_settings.hdr_peak = peaks[pk];
            if (opt_choice("HDR UI brightness", &pw, paper_names, 5, 2,
                           "White in the HUD and menus, and the rest of the picture below its highlights (\"paper white\")."))
                g_settings.hdr_paper = papers[pw];
        }
    }
#endif
    {   // Pokémon Z-A's dynamic resolution (runtime/nvn/vulkan/exec.c vk_counter_mode)
        if (g_za_frame_hook) {
            int dr = g_settings.game_drs ? 1 : 0;
            const char *drs[] = {"Off (full)", "Game's"};
            if (opt_choice("Dynamic resolution", &dr, drs, 2, 0,
                           "Off: the game always renders at its full resolution - sharp. Game's: as on the Switch, it "
                              "lowers the resolution (to about 55%) whenever it thinks the GPU is busy."))
                g_settings.game_drs = dr == 1;
        }
    }
    {   // the mode the game is told it runs in (runtime/services/am.c): read when the game starts
        if (g_za_frame_hook) {
            int hh = g_settings.opmode;
            const char *modes[] = {"Auto (handheld on a Steam Deck)",
                                   "Docked (1080p)", "Handheld (720p)"};
            if (opt_choice("Game mode", &hh, modes, 3, 0,
                           "The mode the game believes it runs in, from the next start. Handheld: the game draws 720p and lighter "
                              "effects, like on the Switch's own screen - far less for the GPU (a Steam Deck: ~25 fps instead of ~12). "
                              "Docked: 1080p. Auto picks handheld on a Steam Deck."))
                g_settings.opmode = hh;
        }
    }

    opt_section("Rendering");
    // display order -> RES_* (the ini / enum order predates the menu order)
    // (up to 4x: 7680 x 4320, 8K - more only ran out of GPU memory, and sat next to 75% in the list)
    // (Match display in the middle: left from it 75% / 50% / 25%, right Dynamic then 1x-4x; user 2026-10-11)
    const char *res[] = {"25%", "50%", "75%", "Match display", "Dynamic",
                         "720p (Switch handheld)", "1x",
                         "1.5x (experimental)", "2x", "3x", "4x"};
    static const int res_mode[] = {RES_Q25, RES_Q50, RES_Q75, RES_MATCH, RES_DYNAMIC, RES_720, 1, RES_X15, 2, 3, 4};
    enum { RES_MATCH_AT = 3 };
    enum { NRES = sizeof res_mode / sizeof res_mode[0] };
    {
        int ri = RES_MATCH_AT, rdef = RES_MATCH_AT;  // (rdef: the GPU's default - Dynamic on an integrated GPU)
        for (int i = 0; i < NRES; i++) {
            if (res_mode[i] == g_settings.res_mode) ri = i;
            if (res_mode[i] == g_default_res_mode) rdef = i;
        }
        float sx, sy;
        renderer_get_scale(&sx, &sy);
        bool hh = g_za_frame_hook && am_handheld();
        double base_w = hh ? 1280.0 : 1920.0, base_h = hh ? 720.0 : 1080.0;
        double rw = base_w * sx, rh = base_h * sy;
        static int prev_res = -1, prev_asp = -1;
        static float stale_sx = -1, stale_sy = -1;
        if (prev_res != g_settings.res_mode || prev_asp != g_settings.aspect) {
            prev_res = g_settings.res_mode;
            prev_asp = g_settings.aspect;
            stale_sx = sx;
            stale_sy = sy;
        }
        // On the start screen (no game frames presenting) or right after changing resolution/aspect before the next
        // present updates g_rs_x/g_rs_y, preview the target render size directly from the active settings.
        if (!in_game || (sx == stale_sx && sy == stale_sy && g_settings.res_mode != RES_DYNAMIC)) {
            const ImGuiIO &io = ImGui::GetIO();
            double fbx = io.DisplayFramebufferScale.x > 0 ? io.DisplayFramebufferScale.x : 1.0;
            double fby = io.DisplayFramebufferScale.y > 0 ? io.DisplayFramebufferScale.y : 1.0;
            double dw = io.DisplaySize.x > 0 ? io.DisplaySize.x * fbx : 1920.0;
            double dh = io.DisplaySize.y > 0 ? io.DisplaySize.y * fby : 1080.0;
            double fit = fmin(dw / 1920.0, dh / 1080.0);
            double shape = (g_settings.aspect != ASPECT_ORIGINAL && fabs((dw / dh) / (16.0 / 9.0) - 1.0) > 0.005)
                         ? (dw / dh) / (16.0 / 9.0) : 1.0;
            int m = g_settings.res_mode;
            double h;
            if (m >= 1 && m <= 8) h = (m == 1 && g_gpu_integrated) ? (720.0 / 1080.0) : (double)m;
            else if (m == RES_X15) h = 1.5;
            else if (m == RES_720) h = 720.0 / 1080.0;
            else {
                h = (shape != 1.0) ? (dh / 1080.0) : fit;
                if (hh) h *= 1080.0 / 720.0;
                if (m == RES_DYNAMIC) h *= output_scale_dynamic_factor();
                else if (m == RES_Q75) h *= 0.75;
                else if (m == RES_Q50) h *= 0.5;
                else if (m == RES_Q25) h *= 0.25;
            }
            if (h < 0.1) h = 0.1;
            rw = base_w * h * shape;
            rh = base_h * h;
        } else {
            stale_sx = -1;
            stale_sy = -1;
        }
        char d[1024];
        int n = snprintf(d, sizeof d, "How sharp the 3D image is. Match display: your screen's own resolution. Dynamic: "
                                         "as sharp as your GPU keeps at full speed. 720p: the Switch's handheld image - light on the GPU, for the Steam "
                                         "Deck and older PCs. 1x-4x: the Switch's 1080p times that%s. "
                                         "75%% / 50%% / 25%%: a share of the display, for slower machines. Only 1x-4x are "
                                         "exact: at the other sizes (1.5x, Match display, Dynamic, the shares) some objects "
                                         "can vanish for a moment - being fixed.\n\nRendering at %.0f x %.0f.",
                         g_gpu_integrated ? " (1x: 720p on this GPU)" : "", rw, rh);
        if (g_settings.res_mode == RES_DYNAMIC)
            snprintf(d + n, sizeof d - n, " Dynamic: %.0f%% of the display right now.",
                     output_scale_dynamic_factor() * 100);
        if (opt_choice("Internal resolution", &ri, res, NRES, rdef, d, false))
            g_settings.res_mode = res_mode[ri], g_settings.res_auto = false;
    }

    opt_section("Upscaling & Anti-Aliasing");
    {   // each OS's own upscaler next to bilinear (UPSCALE_SHARP: MetalFX on macOS, AMD FSR 1 / Intel XeSS on Windows)
#ifdef __APPLE__
        const char *ups[] = {"Bilinear", "MetalFX"};
        const char *ud = "How the image is scaled up to the window when it renders at a lower resolution. MetalFX: Apple's "
                            "upscaler, sharper. Bilinear: plain and soft.";
        int ui = g_settings.upscaler == UPSCALE_BILINEAR ? 0 : 1;
        char udm[700];
        if (g_settings.res_mode == RES_MATCH) {
            snprintf(udm, sizeof udm, "%s\n\n%s", ud,
                     "Not used at Match display: the game already renders at your display's resolution.");
            ud = udm;
            opt_disable_next();
        }
        if (opt_choice("Upscaler", &ui, ups, 2, g_default_upscaler == UPSCALE_BILINEAR ? 0 : 1, ud))
            g_settings.upscaler = ui ? UPSCALE_SHARP : UPSCALE_BILINEAR, g_settings.upscaler_auto = false;
#else
        const char *ups[] = {"Bilinear", "AMD FSR 1", "Intel XeSS"};
        const char *ud = "How the image is scaled up to the window when it renders at a lower resolution. Intel XeSS: "
                            "AI-accelerated upscaling (XMX on Intel Arc, DP4a on other GPUs). AMD FSR 1: edge-aware "
                            "upscaling and sharpening. Bilinear: plain and soft.";
        int ui = g_settings.upscaler == UPSCALE_BILINEAR ? 0 : g_settings.upscaler == UPSCALE_XESS ? 2 : 1;
        char udm[700];
        if (g_settings.res_mode == RES_MATCH) {  // (renders at the window's size: nothing to scale up)
            snprintf(udm, sizeof udm, "%s\n\n%s", ud,
                     "Not used at Match display: the game already renders at your display's resolution.");
            ud = udm;
            opt_disable_next();
        }
        if (opt_choice("Upscaler", &ui, ups, 3, g_default_upscaler == UPSCALE_BILINEAR ? 0 : 1, ud)) {
            g_settings.upscaler = ui == 0 ? UPSCALE_BILINEAR : ui == 2 ? UPSCALE_XESS : UPSCALE_FSR1;
            g_settings.upscaler_auto = false;
        }
        if (g_settings.upscaler == UPSCALE_XESS) {
            const char *xq[] = {"Ultra Performance", "Performance",
                                "Balanced", "Quality",
                                "Ultra Quality", "Native AA"};
            int qi = g_settings.xess_quality >= 0 && g_settings.xess_quality <= 5 ? g_settings.xess_quality : 3;
            if (opt_choice("XeSS quality", &qi, xq, 6, 3,
                           "Intel XeSS 3.0.2 quality preset (XMX hardware accelerated on Intel Arc GPUs)."))
                g_settings.xess_quality = qi;
        }
#endif
    }
    const char *aa[] = {"Off", "SMAA"};
    opt_choice("Anti-aliasing", &g_settings.antialias, aa, 2, AA_OFF,
               "Smooths jagged edges of the game image before it is scaled to the window. SMAA: finds the edges and "
                  "blends only along them, so textures stay sharp. Most useful at a lower internal resolution.");
    {   // shadow map size (vulkan/textures.c tex_shadow_scale: taken at start) and filter width (vulkan/exec.c texture_info)
        const char *sz[] = {"Game's", "2x", "3x", "4x"};
        int si = g_settings.shadow_res - 1;
        if (opt_choice("Shadow resolution", &si, sz, 4, 0,
                       "The size of the map the sun's shadows are drawn from (the game's: 1024 x 1024). Higher: smoother "
                          "shadow edges, without the stair steps, at a little GPU time and more GPU memory (4x: about 240 MB, "
                          "2x: 60 MB). From the next start."))
            g_settings.shadow_res = si + 1;
        int sh = g_settings.shadow_sharp - 1;
        const char *shd = "How soft the edges of the sun's shadows are: the game's own blur, or 2-4 times narrower - "
                             "sharper shadows. At most the shadow resolution (its blur is measured in the map's texels). "
                             "Changes at once.";
        if (g_settings.shadow_res == 1) opt_disable_next();  // (nothing to narrow at the game's size)
        if (opt_choice("Shadow sharpness", &sh, sz, 4, 0, shd))
            g_settings.shadow_sharp = sh + 1;
    }
#ifndef __APPLE__
    {   // (runtime/nvn/vulkan/exec.c post_process)
        const char *sh[] = {"Auto", "Off", "Low", "Medium", "High"};
        opt_choice("Sharpening", &g_settings.sharpen, sh, SHARPEN_N, SHARPEN_AUTO,
                   "Sharpens the image in the window (AMD FSR 1's contrast-adaptive sharpening), at any internal "
                      "resolution. Auto: only after the upscaler's own upscale, as before. Off: never. Low / Medium / High: "
                      "always, stronger each step.");
    }
#endif
    {   // Frame Generation & HUD Decoupling
        int fg = g_settings.framegen ? 1 : 0;
        // (runtime/nvn/vulkan/device.c: one blended frame between two game frames, framegen.frag - no motion estimation)
        const char *fg_rates[] = {"Off (1x)", "On (2x: 30 -> 60 / 60 -> 120)"};
        if (opt_choice("Frame generation", &fg, fg_rates, 2, 0,
                       "Shows an extra frame between every two game frames: 60 on screen with the game at 30 fps (its "
                          "logic stays at the Switch's speed), 120 at 60 fps. The extra frame is a blend of the two around "
                          "it (no motion estimation): smoother in slow camera pans, with a ghost / trail on fast movement. "
                          "Uses Mailbox presentation."))
            g_settings.framegen = fg == 1;

        opt_toggle("HUD Decoupling", &g_settings.hud_decoupling, true,
                   "Isolates 3D scene from 2D interface (minimap, HP bars, text, crosshairs) via hdr_snapshot. "
                      "Keeps interface crisp and eliminates ghosting artifacts during frame generation.");
    }

    opt_section("Graphics Quality & Textures");
    {
        const char *sf_names[] = {
            "Off (Original)",
            "Game Boy",
            "Game Boy Color",
            "Grayscale",
            "Hisui Vibrant (Recommended)",
            "Hisui Cinematic"
        };
        if (opt_choice("Color enhancement", &g_settings.screen_filter, sf_names, N_SCREEN_FILTERS, 4,
                       "Tonemapper and vibrance filter in Vulkan to eliminate the washed-out gray haze of Hisui.")) {
            settings_save();
        }
    }
    {
        const char *presets[] = {
            "Low (-25%)",
            "Standard (1x - Switch)",
            "High (2.5x)",
            "Ultra (4x - Maximum)"
        };
        if (g_settings.draw_distance < 0 || g_settings.draw_distance >= N_DRAW_DISTANCES)
            g_settings.draw_distance = DRAW_DISTANCE_HIGH;
        if (opt_choice("Draw distance", &g_settings.draw_distance, presets, N_DRAW_DISTANCES, DRAW_DISTANCE_HIGH,
                       "Controls how far Pokémon, NPCs, and terrain trees are drawn across Hisui. Changes at once.")) {
            settings_save();
            pla_draw_distance_apply_live();
        }
    }
    {
        if (opt_int("Field of view (FOV)", &g_settings.fov, 45, 90, 5, 60, "%d°",
                    "Adjusts the 3D camera field of view. Lower values zoom in, higher values zoom out for a wider panoramic perspective of Hisui. Default is 60°.")) {
            settings_save();
        }
    }
    {   // HD texture pack (textures/hd: runtime/nvn/vulkan/textures.c hd_switch, tools/za/hd_pack.py): switches at once
        int tx = g_settings.tex_hd ? 1 : 0;
        const char *tex[] = {"Original", "HD"};
        if (opt_choice("Textures", &tx, tex, 2, 1,
                       "Original: the game's own. HD: the HD texture pack (textures/hd), where it has a texture - "
                          "sharper, more GPU memory."))
            g_settings.tex_hd = tx == 1;
    }
    {   // (runtime/nvn/vulkan/textures.c vk_sampler_settings: every sampler made again, at once)
        int tf = g_settings.aniso16 ? 1 : 0;
        const char *tfs[] = {"Game's", "High"};
        if (opt_choice("Texture filtering", &tf, tfs, 2, 0,
                       "High: 16x anisotropic and trilinear filtering - the ground and walls stay sharp at a distance and "
                          "at grazing angles, with no visible bands where their detail steps down. Game's: as on the Switch."))
            g_settings.aniso16 = tf == 1;
    }
    {   // GTAO (vulkan/exec.c gtao_*): Pokémon Z-A has no ambient occlusion of its own
        const char *ao[] = {"Off", "Low", "Medium", "High"};
        opt_choice("Ambient occlusion", &g_settings.gtao, ao, 4, 0,
                   "Soft shadows where things meet: the base of walls and lamp posts, under bushes and characters, in "
                      "corners (GTAO). Higher: smoother, at more GPU time (about 1-2 ms at 1.5x). Changes at once.");
        static const int pct[] = {25, 50, 75, 100};
        const char *ps[] = {"25%", "50%", "75%", "100%"};
        int pi = 3;
        for (int i = 0; i < 4; i++) if (pct[i] == g_settings.gtao_strength) pi = i;
        if (g_settings.gtao == 0) opt_disable_next();
        if (opt_choice("Ambient occlusion strength", &pi, ps, 4, 3,
                       "How dark those soft shadows get: 100% the default, lower for a subtler look. The same GPU time "
                          "at any strength. Changes at once."))
            g_settings.gtao_strength = pct[pi];
    }
    {   // indirect light (vulkan/exec.c ssgi_apply): one bounce of the game's light from what is on screen
        const char *gi[] = {"Off", "Low", "Medium", "High"};
        opt_choice("Indirect light", &g_settings.ssgi, gi, 4, 0,
                   "Light bouncing off what is on screen (screen-space global illumination): sunlit ground and walls "
                      "light up shaded corners, characters and walls nearby in their own colour. Strongest in shade and "
                      "near colourful walls. Higher: smoother, at more GPU time (about 0.5 ms). Changes at once.");
        static const int gp[] = {50, 100, 150, 200, 300};
        const char *gps[] = {"50%", "100%", "150%", "200%", "300%"};
        int gpi = 1;
        for (int i = 0; i < 5; i++) if (gp[i] == g_settings.ssgi_strength) gpi = i;
        if (g_settings.ssgi == 0) opt_disable_next();
        if (opt_choice("Indirect light strength", &gpi, gps, 5, 1,
                       "How much light bounces: 100% one physical bounce, more for a brighter, more colourful look. "
                          "The same GPU time at any strength. Changes at once."))
            g_settings.ssgi_strength = gp[gpi];
    }
    opt_toggle("Water reflections", &g_settings.water_ssr, false,  // (vulkan/exec.c water_apply)
               "Fountains, ponds and the sea mirror the buildings, characters and sky around them, with gentle "
                  "moving ripples; where the picture has nothing to mirror, the game's own sky reflection. Most visible "
                  "at low angles. Changes at once.");
#ifndef __APPLE__
    if (!la) {  // (runtime/nvn/vulkan/exec.c fsr2_copy: applies at once)
        int t = g_settings.taa <= 2 ? g_settings.taa : 0;
        const char *taa[] = {"Game's", "AMD FSR 2", "AMD FSR 3.1 (experimental)"};
        if (opt_choice("Temporal anti-aliasing", &t, taa, 3, 0,
                       "AMD FSR in place of the game's own edge smoothing: it combines several frames, so fences, "
                          "railings, leaves and thin lines stay smooth and stop flickering as you move. FSR 3.1 keeps more "
                          "detail in motion and leaves fewer trails than FSR 2. Uses a little GPU time. With it on, "
                          "Anti-aliasing (SMAA) above isn't needed. FSR 3.1 is experimental: report anything odd."))
            g_settings.taa = (uint8_t)t;
    }
#endif
    if (!la) {
        opt_section("Multiplayer");
        const char *players[] = {"Unlimited", "30 m", "60 m", "100 m", "200 m"};
        const char *partners[] = {"Unlimited", "15 m", "30 m", "60 m", "100 m"};
        const char *limits[] = {"Unlimited", "6", "8", "10", "12"};
        const char *tags[] = {"Off", "Names", "Names + ping"};
        opt_choice("Player distance", &g_settings.mp_player_range, players, 5, 0,
                   "Show other trainers and their parties within this distance. Unlimited covers the entire current map.");
        opt_choice("Pokémon distance", &g_settings.mp_partner_range, partners, 5, 0,
                   "Reduce the distance for other trainers' Pokémon independently to save rendering time.");
        opt_choice("Max remote Pokémon", &g_settings.mp_partner_limit, limits, 5, 0,
                   "Keep the nearest Pokémon across all other parties. Your own party is always visible.");
        opt_choice("Trainer tags", &g_settings.mp_name_tags, tags, 3, 2,
                   "Show trainer names above other players. Ping measures round-trip time in milliseconds.");
        opt_section("System");
        opt_toggle("Discord status", &g_settings.discord, true,
                   "Shows \"Playing PokeLA-Victor\" on your Discord profile while the game runs (Discord must be open). "
                      "Turning it on again takes effect at the next start.");
        opt_button("Mods", "Manage installed mods on the Mods tab of the start screen.");
        opt_button("Menu shortcuts",
                   "Open / close: F1, Esc, the controller's Home / Xbox / PlayStation button, or Back + Start.\n"
                      "Change tabs: L / R (Q / E). Back: B (Esc).\nFullscreen: F11 or Alt+Enter.");
    }
#ifndef __APPLE__
    {   // F1 > Rendering > Compatibility (settings.h GPU_*): GPU features some drivers fail with; from the next start
        opt_section("Compatibility");
        const char *aoo[] = {"Auto", "On", "Off"};
        static const char *const what[GPU_COMPAT_N] = {
            "Dynamic vertex input",
            "CPU / GPU overlap",
            "Straight-line shaders",
            "Skinning mirror",
            "Robust GPU access",
            "Early texture uploads",
            "Prepare shaders at start",
            "Page tracking outside the window"};
        for (int i = 0; i < GPU_COMPAT_N; i++) {
            if (i == GPU_SHADER_PREP) continue;
            opt_choice(what[i], &g_settings.gpu_compat[i], aoo, 3, GPU_AUTO,
                       "For crashes with a graphics driver error (\"Your graphics driver crashed\", a GPU page fault): "
                          "turn these off one at a time. Auto: what works on your GPU (some are off on AMD GPUs). Applies from the next start.");
        }
    }
#endif

    if (la) {
        opt_section("Game");
        opt_toggle("Remove blur", &g_settings.blur_removal, false,
                   "Turns off the tilt-shift blur at the top and bottom of the screen.");
        opt_toggle("Hide Hero Mode icon", &g_settings.hide_hero_icon, false,
                   "Hides the Hero Mode emblem in the corner of the screen while playing a Hero Mode file.");
    }
    opt_end();
}

extern "C" bool cosmetics_seed_on(void);  // runtime/cosmetics_seed.c

// Cosmetics: tunic / heart colours, live (runtime/nvn/texpatch.c), and recolours by draw (runtime/nvn/recolour*.c);
// a seed made with "Random cosmetics" fills the rows left on Default (shown as "Seed: <colour>")
static void tab_cosmetics(void) {
    opt_begin("##cosmetics", ImGui::GetFontSize() / 34);
    CosColour *rows[] = {&g_settings.tunic, &g_settings.hearts, &g_settings.hair, &g_settings.skin, &g_settings.shield,
                         &g_settings.leaves, &g_settings.grass, &g_settings.sand};
    if (opt_button("Randomize all", "Every color below gets a random color."))
        for (CosColour *c : rows) c->pick = 1 + rand() % (COL_RANDOM - 1);  // (a named colour: shown as what it is)
    if (opt_button("Default all", "Everything on this page back to the game's own look.")) {
        for (CosColour *c : rows) c->pick = COL_DEFAULT;
        g_settings.enemy_colours = 0;
        g_settings.screen_filter = 0;
    }
    opt_section("Colors");
    opt_colour("Tunic color", &g_settings.tunic, COL_SLOT_TUNIC,
               "Link's tunic color. Default: the game's own (or the randomizer seed's).");
    opt_colour("Heart color", &g_settings.hearts, COL_SLOT_HEARTS, "The color of the hearts on the HUD.");
    opt_colour("Hair color", &g_settings.hair, COL_SLOT_HAIR, "Link's hair color.");
    opt_colour("Body color", &g_settings.skin, COL_SLOT_SKIN, "Link's body color.");  // (larecomp.ini: skin)
    opt_colour("Shield color", &g_settings.shield, COL_SLOT_SHIELD, "The color of Link's shield.");
    opt_section("Overworld");
    {   // Season: fills Leaves, Grass and Sand at once (palette: Orange 2, Gold 3, Pink 9, White 10); "Mixed" when
        // they match none
        static const char *const names[] = {"Spring", "Autumn", "Winter", "Cherry blossom", "Mixed"};
        static const int preset[4][3] = {{COL_DEFAULT, COL_DEFAULT, COL_DEFAULT}, {2, 3, 3}, {10, 10, 10},
                                         {9, COL_DEFAULT, COL_DEFAULT}};
        int cur = 4;  // (as shown: a row on Default shows the seed's colour, if it has its own)
        for (int i = 0; i < 4; i++)
            if (col_pick(&g_settings.leaves, COL_SLOT_LEAVES) == preset[i][0] &&
                col_pick(&g_settings.grass, COL_SLOT_GRASS) == preset[i][1] &&
                col_pick(&g_settings.sand, COL_SLOT_SAND) == preset[i][2])
                cur = i;
        int v = cur;
        if (opt_choice("Season", &v, names, 5, 0, "Sets the leaves, grass and sand colors below.") && v != cur) {
            if (v == 4) v = cur == 0 ? 3 : 0;  // (Mixed is never chosen: past the ends, back round)
            g_settings.leaves.pick = preset[v][0];
            g_settings.grass.pick = preset[v][1];
            g_settings.sand.pick = preset[v][2];
        }
    }
    opt_colour("Leaves color", &g_settings.leaves, COL_SLOT_LEAVES, "The overworld's tree leaves and bushes.");
    opt_colour("Grass color", &g_settings.grass, COL_SLOT_GRASS, "The overworld's grass.");
    opt_colour("Sand color", &g_settings.sand, COL_SLOT_SAND, "The beaches, the desert and the sandy south.");
    opt_section("Enemies");
    {   // (Off in a seed with its own cosmetics: "Seed", its enemies are per seed)
        const char *modes[N_ENEMY_COLOUR_MODES];
        for (int i = 0; i < N_ENEMY_COLOUR_MODES; i++) modes[i] = g_enemy_colour_modes[i];
        if (cosmetics_seed_on()) modes[0] = "Seed";
        opt_choice("Enemy colors", &g_settings.enemy_colours, modes, N_ENEMY_COLOUR_MODES, 0,
                   "Each kind of enemy in another color. Enemies whose color shows their strength or type keep theirs.");
    }
    opt_section("Screen & Colors");
    {
        const char *sf_names[] = {
            "Off (Original)",
            "Game Boy",
            "Game Boy Color",
            "Grayscale",
            "Hisui Vibrant (Recommended)",
            "Hisui Cinematic"
        };
        opt_choice("Screen filter", &g_settings.screen_filter, sf_names, N_SCREEN_FILTERS, 0,
                   "A filter over the whole picture, the HUD included.");
    }
    opt_end();
}

extern "C" bool menu_ptt_capturing(void) { return g_voice_capture != 0; }
extern "C" bool menu_ptt_capture_key(int scancode) {
    if (!g_voice_capture) return false;
    if (scancode == SDL_SCANCODE_ESCAPE) { g_voice_capture = 0; return true; }
    if (scancode >= 4 && scancode < 512) {
        if (g_voice_capture == 1) g_settings.ptt_key = scancode;
        else if (g_voice_capture == 2) g_settings.mic_toggle_key = scancode;
        g_voice_capture = 0;
        settings_save();
    }
    return true;
}

static pthread_mutex_t g_online_lock = PTHREAD_MUTEX_INITIALIZER;

extern "C" void menu_online_tick(void) {
    bool in_online_tab = g_open.load() && (g_tab == 13);
    if (!in_online_tab && net_lobby_state() == NET_STATE_IDLE) return;
    bool typing = g_kbd.load() == 1 || (g_open.load() && g_text_busy.load());
    pthread_mutex_lock(&g_online_lock);
    launcher_online_prepare();
    if (!net_lobby_ready()) net_lobby_init();
    bool allowed = net_lobby_voice_allowed();
    bool tx_active = false;
    if (allowed && g_settings.mic_enabled) {
        if (!g_settings.mic_push_to_talk) {
            tx_active = true;
        } else if (!typing) {
            const bool *ks = SDL_GetKeyboardState(NULL);
            int psc = g_settings.ptt_key;
            if (ks && psc >= 4 && psc < SDL_SCANCODE_COUNT && ks[psc]) tx_active = true;
        }
    }
    net_voice_set_config(g_settings.mic_enabled, g_settings.mic_device, tx_active, allowed);
    net_lobby_tick();
    pthread_mutex_unlock(&g_online_lock);
}

enum OlIcon { OL_NONE, OL_MIC, OL_MIC_OFF, OL_CHAT, OL_CHAT_OFF, OL_CROWN, OL_BLOCK, OL_KICK, OL_BAN,
             OL_COPY, OL_CHECK, OL_LOCK, OL_EDIT, OL_FLAG, OL_EXIT, OL_SEND, OL_USERS,
             OL_STAR, OL_PLUS, OL_REFRESH, OL_FILTER, OL_JOIN, OL_INFO, OL_WARN, OL_CHEV_L, OL_CHEV_R,
             OL_CHEV_D, OL_CLOSE };

static void ol_icon(ImDrawList *dl, OlIcon k, ImVec2 c, float sz, ImU32 col) {
    float u = sz / 24.0f, t = fmaxf(1.4f, 1.9f * u);
    auto Q = [&](float x, float y) { return ImVec2(c.x + (x - 12.0f) * u, c.y + (y - 12.0f) * u); };
    switch (k) {
    case OL_NONE:
        break;
    case OL_MIC:
        dl->AddRect(Q(9, 3), Q(15, 13), col, 3.0f * u, 0, t);
        dl->PathArcTo(Q(12, 11.5f), 5.6f * u, 0.0f, 3.14159f, 14);
        dl->PathStroke(col, 0, t);
        dl->AddLine(Q(12, 17.1f), Q(12, 20.5f), col, t);
        dl->AddLine(Q(8.5f, 20.5f), Q(15.5f, 20.5f), col, t);
        break;
    case OL_MIC_OFF:
        dl->AddRect(Q(9, 3), Q(15, 13), col, 3.0f * u, 0, t);
        dl->PathArcTo(Q(12, 11.5f), 5.6f * u, 0.0f, 3.14159f, 14);
        dl->PathStroke(col, 0, t);
        dl->AddLine(Q(12, 17.1f), Q(12, 20.5f), col, t);
        dl->AddLine(Q(8.5f, 20.5f), Q(15.5f, 20.5f), col, t);
        dl->AddLine(Q(4.2f, 4.2f), Q(19.8f, 19.8f), col, t);
        break;
    case OL_CHAT: {
        ImVec2 pts[] = { Q(4, 5), Q(20, 5), Q(20, 15.5f), Q(10.5f, 15.5f), Q(6, 19.5f), Q(6.6f, 15.5f), Q(4, 15.5f) };
        dl->AddPolyline(pts, 7, col, ImDrawFlags_Closed, t);
        dl->AddLine(Q(8, 9), Q(16, 9), col, t * 0.8f);
        dl->AddLine(Q(8, 12.2f), Q(13.5f, 12.2f), col, t * 0.8f);
        break;
    }
    case OL_CHAT_OFF: {
        ImVec2 pts[] = { Q(4, 5), Q(20, 5), Q(20, 15.5f), Q(10.5f, 15.5f), Q(6, 19.5f), Q(6.6f, 15.5f), Q(4, 15.5f) };
        dl->AddPolyline(pts, 7, col, ImDrawFlags_Closed, t);
        dl->AddLine(Q(8, 9), Q(16, 9), col, t * 0.8f);
        dl->AddLine(Q(8, 12.2f), Q(13.5f, 12.2f), col, t * 0.8f);
        dl->AddLine(Q(3.5f, 3.5f), Q(20.5f, 20.5f), col, t);
        break;
    }
    case OL_CROWN: {
        ImVec2 pts[] = { Q(3.5f, 16.5f), Q(4.8f, 7.2f), Q(9.3f, 11.8f), Q(12, 5.2f), Q(14.7f, 11.8f), Q(19.2f, 7.2f), Q(20.5f, 16.5f) };
        dl->AddPolyline(pts, 7, col, ImDrawFlags_Closed, t);
        dl->AddLine(Q(4.2f, 19.2f), Q(19.8f, 19.2f), col, t);
        break;
    }
    case OL_BLOCK:
        dl->AddCircle(c, 8.2f * u, col, 20, t);
        dl->AddLine(Q(6.2f, 6.2f), Q(17.8f, 17.8f), col, t);
        break;
    case OL_KICK:
        dl->AddCircle(Q(9.5f, 8.5f), 3.3f * u, col, 14, t);
        dl->PathArcTo(Q(9.5f, 20.5f), 6.2f * u, 3.52f, 5.90f, 12);
        dl->PathStroke(col, 0, t);
        dl->AddLine(Q(16, 12), Q(21, 12), col, t);
        break;
    case OL_BAN: {
        ImVec2 pts[] = { Q(12, 3), Q(19.5f, 6), Q(19.5f, 12.2f), Q(12, 20.5f), Q(4.5f, 12.2f), Q(4.5f, 6) };
        dl->AddPolyline(pts, 6, col, ImDrawFlags_Closed, t);
        dl->AddLine(Q(9.5f, 9.5f), Q(14.5f, 14.5f), col, t * 0.9f);
        dl->AddLine(Q(14.5f, 9.5f), Q(9.5f, 14.5f), col, t * 0.9f);
        break;
    }
    case OL_COPY:
        dl->AddRect(Q(9, 9), Q(19.5f, 19.5f), col, 2.0f * u, 0, t);
        dl->AddLine(Q(15, 9), Q(15, 5), col, t);
        dl->AddLine(Q(15, 5), Q(5, 5), col, t);
        dl->AddLine(Q(5, 5), Q(5, 15), col, t);
        dl->AddLine(Q(5, 15), Q(9, 15), col, t);
        break;
    case OL_CHECK:
        dl->AddLine(Q(5, 12), Q(10, 17), col, t * 1.1f);
        dl->AddLine(Q(10, 17), Q(19, 7), col, t * 1.1f);
        break;
    case OL_LOCK:
        dl->AddRect(Q(5.5f, 11), Q(18.5f, 20.5f), col, 2.2f * u, 0, t);
        dl->PathArcTo(Q(12, 11), 4.0f * u, 3.14159f, 6.28318f, 12);
        dl->PathStroke(col, 0, t);
        dl->AddCircleFilled(Q(12, 15.6f), 1.3f * u, col);
        break;
    case OL_EDIT: {
        ImVec2 pts[] = { Q(4, 20), Q(4, 15.5f), Q(15.5f, 4), Q(20, 8.5f), Q(8.5f, 20) };
        dl->AddPolyline(pts, 5, col, ImDrawFlags_Closed, t);
        dl->AddLine(Q(13, 6.5f), Q(17.5f, 11), col, t * 0.9f);
        break;
    }
    case OL_FLAG:
        dl->AddLine(Q(6, 4), Q(6, 20.5f), col, t);
        dl->AddLine(Q(6, 5), Q(18.5f, 5), col, t);
        dl->AddLine(Q(18.5f, 5), Q(15.5f, 9.2f), col, t);
        dl->AddLine(Q(15.5f, 9.2f), Q(18.5f, 13.5f), col, t);
        dl->AddLine(Q(18.5f, 13.5f), Q(6, 13.5f), col, t);
        break;
    case OL_EXIT:
        dl->AddLine(Q(10, 4), Q(4, 4), col, t);
        dl->AddLine(Q(4, 4), Q(4, 20), col, t);
        dl->AddLine(Q(4, 20), Q(10, 20), col, t);
        dl->AddLine(Q(9, 12), Q(20, 12), col, t);
        dl->AddLine(Q(16, 8), Q(20, 12), col, t);
        dl->AddLine(Q(16, 16), Q(20, 12), col, t);
        break;
    case OL_SEND: {
        ImVec2 pts[] = { Q(3, 11), Q(21, 3), Q(14, 21), Q(11, 13) };
        dl->AddPolyline(pts, 4, col, ImDrawFlags_Closed, t);
        dl->AddLine(Q(11, 13), Q(21, 3), col, t * 0.9f);
        break;
    }
    case OL_USERS:
        dl->AddCircle(Q(9.5f, 8.5f), 3.3f * u, col, 14, t);
        dl->PathArcTo(Q(9.5f, 20.5f), 6.2f * u, 3.52f, 5.90f, 12);
        dl->PathStroke(col, 0, t);
        dl->AddCircle(Q(16.5f, 9.5f), 2.5f * u, col, 12, t * 0.9f);
        dl->PathArcTo(Q(16.5f, 19.5f), 4.6f * u, 3.92f, 5.90f, 10);
        dl->PathStroke(col, 0, t * 0.9f);
        break;
    case OL_STAR: {
        ImVec2 pts[10];
        for (int k = 0; k < 10; k++) {
            float a = -1.5707963f + k * 0.6283185f;
            float r = (k & 1 ? 4.2f : 9.8f) * u;
            pts[k] = ImVec2(c.x + cosf(a) * r, c.y + sinf(a) * r);
        }
        dl->AddConcavePolyFilled(pts, 10, col);
        break;
    }
    case OL_PLUS:
        dl->AddLine(Q(12, 5), Q(12, 19), col, t);
        dl->AddLine(Q(5, 12), Q(19, 12), col, t);
        break;
    case OL_REFRESH:
        dl->PathArcTo(c, 7.5f * u, 0.35f, 5.58f, 18);
        dl->PathStroke(col, 0, t);
        dl->AddLine(Q(17.5f, 4), Q(18.2f, 8.8f), col, t);
        dl->AddLine(Q(13.5f, 8.2f), Q(18.2f, 8.8f), col, t);
        break;
    case OL_FILTER: {
        ImVec2 pts[] = { Q(3, 5), Q(21, 5), Q(14, 13), Q(14, 19.5f), Q(10, 17.5f), Q(10, 13) };
        dl->AddPolyline(pts, 6, col, ImDrawFlags_Closed, t);
        break;
    }
    case OL_JOIN:
        dl->AddLine(Q(14, 4), Q(20, 4), col, t);
        dl->AddLine(Q(20, 4), Q(20, 20), col, t);
        dl->AddLine(Q(20, 20), Q(14, 20), col, t);
        dl->AddLine(Q(4, 12), Q(15, 12), col, t);
        dl->AddLine(Q(11, 8), Q(15, 12), col, t);
        dl->AddLine(Q(11, 16), Q(15, 12), col, t);
        break;
    case OL_INFO:
        dl->AddCircle(c, 8.5f * u, col, 18, fmaxf(1.2f, 1.7f * u));
        dl->AddCircleFilled(Q(12, 8.2f), 1.3f * u, col);
        dl->AddLine(Q(12, 11.4f), Q(12, 16.4f), col, fmaxf(1.2f, 1.8f * u));
        break;
    case OL_WARN: {
        ImVec2 pts[] = { Q(12, 4), Q(20.5f, 19), Q(3.5f, 19) };
        dl->AddPolyline(pts, 3, col, ImDrawFlags_Closed, fmaxf(1.2f, 1.7f * u));
        dl->AddLine(Q(12, 9.5f), Q(12, 14), col, fmaxf(1.2f, 1.7f * u));
        dl->AddCircleFilled(Q(12, 16.7f), 1.2f * u, col);
        break;
    }
    case OL_CHEV_L:
        dl->AddLine(Q(15, 6), Q(9, 12), col, t);
        dl->AddLine(Q(9, 12), Q(15, 18), col, t);
        break;
    case OL_CHEV_R:
        dl->AddLine(Q(9, 6), Q(15, 12), col, t);
        dl->AddLine(Q(15, 12), Q(9, 18), col, t);
        break;
    case OL_CHEV_D:
        dl->AddLine(Q(6, 9), Q(12, 15), col, t);
        dl->AddLine(Q(12, 15), Q(18, 9), col, t);
        break;
    case OL_CLOSE:
        dl->AddLine(Q(6, 6), Q(18, 18), col, t);
        dl->AddLine(Q(18, 6), Q(6, 18), col, t);
        break;
    }
}

static bool ol_btn(const char *id, const char *label, OlIcon ic, bool has_ic, float w, float h,
                   int style, bool enabled, float s) {
    // style: 0=secondary, 1=primary(coral), 2=danger
    ImVec2 p0 = ImGui::GetCursorScreenPos(), p1(p0.x + w, p0.y + h);
    bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
    bool hot = enabled && (ImGui::IsItemHovered() || ImGui::IsItemFocused());
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (!enabled) pressed = false;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 bg, bd, fg;
    if (!enabled) {
        bg = IM_COL32(255, 255, 255, 12); bd = IM_COL32(255, 255, 255, 26); fg = IM_COL32(185, 174, 204, 150);
    } else if (style == 1) {
        bg = hot ? IM_COL32(255, 198, 143, 255) : IM_COL32(255, 137, 111, 255);
        bd = bg; fg = IM_COL32(39, 20, 36, 255);
    } else if (style == 2) {
        bg = hot ? IM_COL32(255, 255, 255, 32) : IM_COL32(255, 138, 112, 22);
        bd = hot ? IM_COL32(255, 138, 112, 210) : IM_COL32(255, 138, 112, 125);
        fg = IM_COL32(255, 138, 112, 255);
    } else {
        bg = hot ? IM_COL32(255, 255, 255, 34) : IM_COL32(255, 255, 255, 16);
        bd = hot ? IM_COL32(255, 255, 255, 92) : IM_COL32(255, 255, 255, 42);
        fg = IM_COL32(255, 248, 241, 255);
    }
    float rad = fminf(10.0f * s, h * 0.24f);
    dl->AddRectFilled(p0, p1, bg, rad);
    if (style != 1 || !enabled) dl->AddRect(p0, p1, bd, rad, 0, 1.2f * s);
    float fs = ImGui::GetFontSize();
    bool has_lbl = label && label[0];
    float isz = has_lbl ? fs * 0.85f : fminf(w, h) * 0.56f;
    ImVec2 ts = has_lbl ? ImGui::CalcTextSize(label) : ImVec2(0, 0);
    float gap = (has_ic && has_lbl) ? 8.0f * s : 0.0f;
    float cx = p0.x + (w - ((has_ic ? isz : 0.0f) + gap + ts.x)) * 0.5f;
    float cy = p0.y + h * 0.5f;
    if (has_ic) { ol_icon(dl, ic, ImVec2(cx + isz * 0.5f, cy), isz, fg); cx += isz + gap; }
    if (has_lbl) dl->AddText(ImVec2(cx, cy - ts.y * 0.5f), fg, label);
    return pressed;
}

static void ol_tip(const char *txt, float s) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10 * s, 6 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8 * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.09f, 0.08f, 0.16f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.54f, 0.44f, 0.55f));
    ImGui::BeginTooltip();
    ImGui::TextColored(ImVec4(1.0f, 0.77f, 0.56f, 1.0f), "%s", txt);
    ImGui::EndTooltip();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
}

// ---- Online modal kit: 1:1 with launcher.mm (design units, Baloo 2 sizes, colors). The menu's fonts are baked at
// 2.25 * units and io.FontGlobalScale = H/1080, so widget text is scaled by g_ol_wfs to land on 1.5 * units * ol_u;
// drawn text uses AddText at ol_fpx() pixels, independent of FontGlobalScale.
static const ImU32 OLC_TEXT = IM_COL32(255, 248, 241, 255), OLC_SOFT = IM_COL32(224, 215, 232, 255),
                   OLC_MUTED = IM_COL32(185, 174, 204, 255), OLC_CORAL = IM_COL32(255, 137, 111, 255),
                   OLC_CORAL_HI = IM_COL32(255, 198, 143, 255), OLC_LILAC = IM_COL32(189, 174, 255, 255),
                   OLC_GREEN = IM_COL32(74, 208, 138, 255), OLC_RED = IM_COL32(255, 138, 112, 255),
                   OLC_INK = IM_COL32(39, 20, 36, 255), OLC_PANEL = IM_COL32(37, 32, 57, 218),
                   OLC_LINE = IM_COL32(255, 255, 255, 28), OLC_GLASS = IM_COL32(255, 255, 255, 16);
static float g_ol_u = 1.0f;    // layout pixels per design unit = min(H/720, W/1024) (launcher g_s)
static float g_ol_wfs = 1.0f;  // widget WindowFontScale (see above)
static float g_ol_modal_u = 1.0f, g_ol_modal_wfs = 1.0f;  // page scale around modals (which use the display's)
static void ol_set_scale(float u) {
    g_ol_u = u;
    g_ol_wfs = u / fmaxf(1.5f * ImGui::GetIO().FontGlobalScale, 0.0001f);
}
static float ol_px(float units) { return units * g_ol_u; }
static float ol_fpx(float units) { return units * 1.5f * g_ol_u; }
static ImVec2 ol_calc(ImFont *f, float units, const char *t) {
    return f->CalcTextSizeA(ol_fpx(units), FLT_MAX, 0, t);
}
static void ol_draw(ImDrawList *dl, ImFont *f, float units, float x, float y, ImU32 col, const char *t) {
    dl->AddText(f, ol_fpx(units), ImVec2(x, y), col, t);
}
static void ol_draw_wrap(ImDrawList *dl, ImFont *f, float units, float x, float y, ImU32 col, const char *t, float wrap_px) {
    dl->AddText(f, ol_fpx(units), ImVec2(x, y), col, t, NULL, wrap_px);
}
static void ol_font_scale_widgets(void) { ImGui::SetWindowFontScale(g_ol_wfs); }

static bool ol_begin_modal(const char *id, float width_units = 468.0f) {
    g_ol_modal_u = g_ol_u; g_ol_modal_wfs = g_ol_wfs;
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ol_set_scale(fminf(ds.y / 720.0f, ds.x / 1024.0f));
    float s = g_ol_u;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.90f, width_units * s), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * s, 22 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.3f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 9 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.2f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14 * s, 9 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12 * s, 6 * s));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.039f, 0.031f, 0.086f, 0.61f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.090f, 0.078f, 0.157f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.537f, 0.435f, 0.45f));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.145f, 0.125f, 0.227f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.176f, 0.153f, 0.275f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.145f, 0.125f, 0.227f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.973f, 0.945f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.157f, 0.137f, 0.243f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.220f, 0.196f, 0.322f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.250f, 0.220f, 0.360f, 1.0f));
    bool open = ImGui::BeginPopupModal(id, NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                           ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    if (open) ol_font_scale_widgets();
    else {
        ImGui::PopStyleColor(10);
        ImGui::PopStyleVar(8);
        g_ol_u = g_ol_modal_u;
        g_ol_wfs = g_ol_modal_wfs;
    }
    return open;
}
static void ol_end_modal(void) {
    ImGui::EndPopup();
    ImGui::PopStyleColor(10);
    ImGui::PopStyleVar(8);
    g_ol_u = g_ol_modal_u;
    g_ol_wfs = g_ol_modal_wfs;
}
static bool ol_modal_header(const char *title, ImU32 title_col, const char *subtitle, float title_px = 24.0f) {
    float s = g_ol_u;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    float avail_w = ImGui::GetContentRegionAvail().x;
    ImVec2 xb_pos(p0.x + avail_w - 22 * s, p0.y - 4 * s);
    ImGui::SetCursorScreenPos(xb_pos);
    bool closed = ImGui::InvisibleButton("##modal_close_x", ImVec2(28 * s, 28 * s));
    bool xhot = ImGui::IsItemHovered();
    if (xhot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (xhot) dl->AddRectFilled(xb_pos, ImVec2(xb_pos.x + 28 * s, xb_pos.y + 28 * s), IM_COL32(255, 255, 255, 22), 7 * s);
    ol_icon(dl, OL_CLOSE, ImVec2(xb_pos.x + 14 * s, xb_pos.y + 14 * s), 13 * s,
            xhot ? OLC_TEXT : OLC_MUTED);
    ImGui::SetCursorScreenPos(p0);
    dl->AddText(LO_F_H2, title_px * 1.5f * s, p0, title_col, title);
    float y_next = p0.y + (title_px + 6) * s;
    if (subtitle && *subtitle) {
        dl->AddText(LO_F_SMALL, 13.0f * 1.5f * s, ImVec2(p0.x, y_next), OLC_MUTED, subtitle);
        y_next += 24 * s;
    } else {
        y_next += 8 * s;
    }
    ImGui::SetCursorScreenPos(ImVec2(p0.x, y_next));
    return closed;
}
static void ol_field_label(const char *lbl, float px = 14.0f) {
    float s = g_ol_u;
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddText(LO_F_LABEL, px * 1.5f * s, p0, OLC_SOFT, lbl);
    ImGui::Dummy(ImVec2(0, (px + 4) * s));
}
static bool ol_modal_btn(const char *id, const char *label, float w, float h, bool primary) {
    float s = g_ol_u;
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImVec2 sz(w, h);
    bool pressed = ImGui::InvisibleButton(id, sz);
    bool hot = ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float rad = 9.0f * s;
    ImVec2 p1(p0.x + w, p0.y + h);
    if (primary) {
        dl->AddRectFilled(ImVec2(p0.x, p0.y + 3 * s), ImVec2(p1.x, p1.y + 3 * s), IM_COL32(142, 55, 67, 255), rad);
        dl->AddRectFilled(p0, p1, hot ? OLC_CORAL_HI : OLC_CORAL, rad);
    } else {
        dl->AddRectFilled(p0, p1, hot ? IM_COL32(56, 50, 82, 255) : IM_COL32(40, 35, 62, 255), rad);
        dl->AddRect(p0, p1, IM_COL32(78, 70, 108, 255), rad, 0, 1.2f * s);
    }
    float fpx = 15.0f * 1.5f * s;
    ImVec2 ts = LO_F_LABEL->CalcTextSizeA(fpx, FLT_MAX, 0, label);
    dl->AddText(LO_F_LABEL, fpx, ImVec2(p0.x + (w - ts.x) * 0.5f, p0.y + (h - ts.y) * 0.5f),
                primary ? OLC_INK : OLC_TEXT, label);
    return pressed;
}
static bool ol_input_styled(const char *id, char *buf, size_t sz, ImGuiInputTextFlags flags, const char *hint,
                            const char *title, float w, float h) {
    float s = g_ol_u;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float prev_fws = ImGui::GetCurrentWindow()->FontWindowScale;
    ol_font_scale_widgets();
    ImGui::PushFont(LO_F_BODY);
    float pad_y = fmaxf(3.0f * s, (h - ImGui::GetFontSize()) * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14 * s, pad_y));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0, 0, 0, 0));
    ImGui::SetNextItemWidth(w);
    dl->ChannelsSplit(2);
    dl->ChannelsSetCurrent(1);
    bool changed = ui_input_text(id, buf, sz, flags, hint, title);
    bool active = ImGui::IsItemActive();
    bool hovered = ImGui::IsItemHovered();
    ImVec2 bg_p0 = ImGui::GetItemRectMin();
    ImVec2 bg_p1 = ImGui::GetItemRectMax();
    dl->ChannelsSetCurrent(0);
    dl->AddRectFilled(bg_p0, bg_p1, (hovered && !active) ? IM_COL32(45, 39, 70, 255) : IM_COL32(37, 32, 58, 255), 9 * s);
    dl->AddRect(bg_p0, bg_p1, active ? OLC_CORAL : hovered ? IM_COL32(78, 70, 108, 255) : IM_COL32(70, 62, 102, 255),
                9 * s, 0, (active ? 1.6f : 1.2f) * s);
    dl->ChannelsMerge();
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(2);
    ImGui::PopFont();
    ImGui::SetWindowFontScale(prev_fws);
    return changed;
}
static bool ol_stepper_editable(const char *id, int *val, char *buf, size_t buf_sz, int min_v, int max_v, float w, float h) {
    float s = g_ol_u;
    ImVec2 p0 = ImGui::GetCursorScreenPos(), p1(p0.x + w, p0.y + h);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    bool changed = false;
    float bw = 30 * s;
    ImGui::PushID(id);
    dl->AddRectFilled(p0, p1, IM_COL32(37, 32, 58, 255), 9 * s);
    dl->AddRect(p0, p1, IM_COL32(70, 62, 102, 255), 9 * s, 0, 1.2f * s);
    ImGui::SetCursorScreenPos(p0);
    bool dec_en = *val > min_v;
    bool dec = ImGui::InvisibleButton("##dec", ImVec2(bw, h)) && dec_en;
    if (dec_en && ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddRectFilled(ImVec2(p0.x + 2 * s, p0.y + 2 * s), ImVec2(p0.x + bw, p1.y - 2 * s), IM_COL32(255, 255, 255, 18), 7 * s);
    }
    dl->AddLine(ImVec2(p0.x + bw * 0.5f - 4.5f * s, p0.y + h * 0.5f),
                ImVec2(p0.x + bw * 0.5f + 4.5f * s, p0.y + h * 0.5f),
                dec_en ? OLC_TEXT : IM_COL32(130, 120, 152, 255), 1.8f * s);
    if (dec) { (*val)--; snprintf(buf, buf_sz, "%d", *val); changed = true; }
    ImGui::SetCursorScreenPos(ImVec2(p1.x - bw, p0.y));
    bool inc_en = *val < max_v;
    bool inc = ImGui::InvisibleButton("##inc", ImVec2(bw, h)) && inc_en;
    if (inc_en && ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddRectFilled(ImVec2(p1.x - bw, p0.y + 2 * s), ImVec2(p1.x - 2 * s, p1.y - 2 * s), IM_COL32(255, 255, 255, 18), 7 * s);
    }
    ol_icon(dl, OL_PLUS, ImVec2(p1.x - bw * 0.5f, p0.y + h * 0.5f), 12 * s,
            inc_en ? OLC_TEXT : IM_COL32(130, 120, 152, 255));
    if (inc) { (*val)++; snprintf(buf, buf_sz, "%d", *val); changed = true; }
    float prev_fws = ImGui::GetCurrentWindow()->FontWindowScale;
    ol_font_scale_widgets();
    ImGui::PushFont(LO_F_LABEL);
    float inner_w = w - bw * 2;
    const char *disp = buf[0] ? buf : "2";
    ImVec2 dsz = ImGui::CalcTextSize(disp);
    float pad_x = fmaxf(2.0f * s, (inner_w - dsz.x) * 0.5f);
    float pad_y = fmaxf(3.0f * s, (h - ImGui::GetFontSize()) * 0.5f);
    ImGui::SetCursorScreenPos(ImVec2(p0.x + bw, p0.y));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(pad_x, pad_y));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0, 0, 0, 0));
    ImGui::SetNextItemWidth(inner_w);
    if (ui_input_text("##num", buf, buf_sz, ImGuiInputTextFlags_CharsDecimal, "2", "Max players")) {
        int parsed = atoi(buf);
        if (parsed >= min_v && parsed <= max_v) *val = parsed;
        changed = true;
    }
    if (ImGui::IsItemDeactivated()) {
        int parsed = atoi(buf);
        if (parsed < min_v) parsed = min_v;
        if (parsed > max_v) parsed = max_v;
        *val = parsed;
        snprintf(buf, buf_sz, "%d", *val);
    }
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(2);
    ImGui::PopFont();
    ImGui::SetWindowFontScale(prev_fws);
    ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y));
    ImGui::Dummy(ImVec2(w, 0));
    ImGui::PopID();
    return changed;
}
static bool ol_checkbox(const char *id, const char *label, bool *val, bool disabled = false) {
    float s = g_ol_u;
    ImVec2 p0 = ImGui::GetCursorScreenPos();
    float box = 20 * s;
    ImVec2 ts = ol_calc(LO_F_BODY, 14, label);
    float total_w = box + 10 * s + ts.x;
    bool pressed = ImGui::InvisibleButton(id, ImVec2(total_w, fmaxf(box, ts.y) + 4 * s));
    bool hot = !disabled && ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (disabled) pressed = false;
    else if (pressed) *val = !*val;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float by = p0.y + (fmaxf(box, ts.y) + 4 * s - box) * 0.5f;
    ImVec2 b0(p0.x, by), b1(p0.x + box, by + box);
    if (*val) {
        ImU32 fill = disabled ? IM_COL32(115, 86, 86, 130) : (hot ? OLC_CORAL_HI : OLC_CORAL);
        ImU32 chk = disabled ? IM_COL32(220, 200, 200, 150) : OLC_INK;
        dl->AddRectFilled(b0, b1, fill, 6 * s);
        ol_icon(dl, OL_CHECK, ImVec2(b0.x + box * 0.5f, b0.y + box * 0.5f), 14 * s, chk);
    } else {
        ImU32 fill = disabled ? IM_COL32(30, 26, 46, 170) : (hot ? IM_COL32(45, 39, 70, 255) : IM_COL32(37, 32, 58, 255));
        ImU32 bd = disabled ? IM_COL32(58, 52, 82, 140) : (hot ? IM_COL32(120, 108, 158, 255) : IM_COL32(78, 70, 108, 255));
        dl->AddRectFilled(b0, b1, fill, 6 * s);
        dl->AddRect(b0, b1, bd, 6 * s, 0, 1.3f * s);
    }
    dl->AddText(LO_F_BODY, ol_fpx(14), ImVec2(p0.x + box + 10 * s, p0.y + (fmaxf(box, ts.y) + 4 * s - ts.y) * 0.5f),
                disabled ? IM_COL32(130, 120, 152, 165) : OLC_SOFT, label);
    return pressed;
}
static bool ol_radio_row(const char *id, const char *label, bool selected, float w, float h) {
    float s = g_ol_u;
    ImVec2 p0 = ImGui::GetCursorScreenPos(), p1(p0.x + w, p0.y + h);
    bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
    bool hot = ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 bg = selected ? IM_COL32(255, 137, 111, 38) : hot ? IM_COL32(58, 50, 88, 180) : IM_COL32(37, 32, 58, 220);
    ImU32 bd = selected ? IM_COL32(255, 137, 111, 210) : hot ? IM_COL32(105, 95, 145, 255) : IM_COL32(70, 62, 102, 200);
    dl->AddRectFilled(p0, p1, bg, 8 * s);
    dl->AddRect(p0, p1, bd, 8 * s, 0, 1.2f * s);
    ImVec2 rc(p0.x + 17 * s, p0.y + h * 0.5f);
    if (selected) {
        dl->AddCircle(rc, 7.0f * s, OLC_CORAL, 20, 1.6f * s);
        dl->AddCircleFilled(rc, 3.8f * s, OLC_CORAL, 16);
    } else {
        dl->AddCircle(rc, 7.0f * s, IM_COL32(130, 120, 152, 255), 20, 1.4f * s);
    }
    ImVec2 ts = ol_calc(LO_F_BODY, 14, label);
    dl->AddText(LO_F_BODY, ol_fpx(14), ImVec2(p0.x + 32 * s, p0.y + (h - ts.y) * 0.5f),
                selected ? OLC_CORAL_HI : hot ? OLC_TEXT : OLC_SOFT, label);
    return pressed;
}
static bool ol_dropdown(const char *id, const char *const *items, int count, int *sel, float w, float h) {
    float s = g_ol_u;
    bool changed = false;
    ImVec2 p0 = ImGui::GetCursorScreenPos(), p1(p0.x + w, p0.y + h);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    char pop_id[64];
    snprintf(pop_id, sizeof pop_id, "%s_pop", id);
    ImGui::PushID(id);
    bool is_open = ImGui::IsPopupOpen(pop_id);
    if (ImGui::InvisibleButton("##ddbtn", ImVec2(w, h))) ImGui::OpenPopup(pop_id);
    bool hot = ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    dl->AddRectFilled(p0, p1, (hot && !is_open) ? IM_COL32(45, 39, 70, 255) : IM_COL32(37, 32, 58, 255), 9 * s);
    dl->AddRect(p0, p1, is_open ? OLC_CORAL : hot ? IM_COL32(78, 70, 108, 255) : IM_COL32(70, 62, 102, 255),
                9 * s, 0, (is_open ? 1.6f : 1.2f) * s);
    const char *cur = (*sel >= 0 && *sel < count) ? items[*sel] : "";
    dl->PushClipRect(ImVec2(p0.x + 12 * s, p0.y), ImVec2(p1.x - 32 * s, p1.y), true);
    ImVec2 ts = ol_calc(LO_F_BODY, 14.5f, cur);
    dl->AddText(LO_F_BODY, ol_fpx(14.5f), ImVec2(p0.x + 14 * s, p0.y + (h - ts.y) * 0.5f), OLC_TEXT, cur);
    dl->PopClipRect();
    ol_icon(dl, OL_CHEV_D, ImVec2(p1.x - 18 * s, p0.y + h * 0.5f), 14 * s, is_open ? OLC_CORAL_HI : OLC_MUTED);
    ImGui::SetNextWindowPos(ImVec2(p0.x, p1.y + 4 * s));
    float max_h = fminf((float)count, 7.0f) * 34 * s + 12 * s;
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0), ImVec2(w, max_h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6 * s, 6 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.3f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 5 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 3 * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.122f, 0.106f, 0.196f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.537f, 0.435f, 0.45f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(1.0f, 0.537f, 0.435f, 0.55f));
    ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(1.0f, 0.537f, 0.435f, 0.85f));
    if (ImGui::BeginPopup(pop_id)) {
        ImDrawList *pdl = ImGui::GetWindowDrawList();
        float iw = ImGui::GetContentRegionAvail().x;
        for (int i = 0; i < count; i++) {
            ImVec2 rp0 = ImGui::GetCursorScreenPos(), rp1(rp0.x + iw, rp0.y + 32 * s);
            ImGui::PushID(i);
            bool clicked = ImGui::InvisibleButton("##opt", ImVec2(iw, 32 * s));
            bool rhot = ImGui::IsItemHovered();
            ImGui::PopID();
            bool rsel = (*sel == i);
            if (rhot) { ImGui::SetMouseCursor(ImGuiMouseCursor_Hand); pdl->AddRectFilled(rp0, rp1, IM_COL32(58, 50, 88, 255), 7 * s); }
            else if (rsel) pdl->AddRectFilled(rp0, rp1, IM_COL32(255, 137, 111, 42), 7 * s);
            if (rsel) pdl->AddCircleFilled(ImVec2(rp0.x + 12 * s, rp0.y + 16 * s), 3.0f * s, OLC_CORAL, 12);
            pdl->PushClipRect(ImVec2(rp0.x + (rsel ? 22 : 12) * s, rp0.y), ImVec2(rp1.x - 6 * s, rp1.y), true);
            ImVec2 ots = ol_calc(LO_F_BODY, 14, items[i]);
            pdl->AddText(LO_F_BODY, ol_fpx(14), ImVec2(rp0.x + (rsel ? 24 : 12) * s, rp0.y + (32 * s - ots.y) * 0.5f),
                         rsel ? OLC_CORAL_HI : rhot ? OLC_TEXT : OLC_SOFT, items[i]);
            pdl->PopClipRect();
            if (clicked) { *sel = i; changed = true; ImGui::CloseCurrentPopup(); }
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(5);
    ImGui::PopID();
    return changed;
}
static void ol_mini_tooltip(const char *label, const ImVec2 *anc_min = NULL, const ImVec2 *anc_max = NULL) {
    float s = g_ol_u;
    ImVec2 rmin = anc_min ? *anc_min : ImGui::GetItemRectMin();
    ImVec2 rmax = anc_max ? *anc_max : ImGui::GetItemRectMax();
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    float gap = 8.0f * s;
    float tw = LO_F_SMALL ? (ol_calc(LO_F_SMALL, 13.0f, label).x + 18.0f * s) : 80.0f * s;
    float tx = (rmin.x + rmax.x) * 0.5f;
    if (tx - tw * 0.5f < 8.0f) tx = 8.0f + tw * 0.5f;
    if (tx + tw * 0.5f > ds.x - 8.0f) tx = ds.x - 8.0f - tw * 0.5f;
    bool below = (rmax.y + gap + 30.0f * s <= ds.y);
    ImGui::SetNextWindowPos(ImVec2(tx, below ? (rmax.y + gap) : (rmin.y - gap)), ImGuiCond_Always,
                            ImVec2(0.5f, below ? 0.0f : 1.0f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.094f, 0.078f, 0.157f, 0.98f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.537f, 0.435f, 0.55f));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 7 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(9 * s, 4 * s));
    ImGui::BeginTooltip();
    ol_font_scale_widgets();
    ImGui::PushFont(LO_F_SMALL);
    ImGui::TextColored(ImVec4(1.0f, 0.776f, 0.561f, 1.0f), "%s", label);
    ImGui::PopFont();
    ImGui::EndTooltip();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}
static bool ol_stepper(const char *id, int *val, int min_v, int max_v, float w, float h) {
    float s = g_ol_u;
    ImVec2 p0 = ImGui::GetCursorScreenPos(), p1(p0.x + w, p0.y + h);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    bool changed = false;
    float bw = 34 * s;
    ImGui::PushID(id);
    dl->AddRectFilled(p0, p1, IM_COL32(37, 32, 58, 255), 9 * s);
    dl->AddRect(p0, p1, IM_COL32(70, 62, 102, 255), 9 * s, 0, 1.2f * s);
    ImGui::SetCursorScreenPos(p0);
    bool dec_en = *val > min_v;
    bool dec = ImGui::InvisibleButton("##dec", ImVec2(bw, h)) && dec_en;
    if (dec_en && ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddRectFilled(ImVec2(p0.x + 2 * s, p0.y + 2 * s), ImVec2(p0.x + bw, p1.y - 2 * s), IM_COL32(255, 255, 255, 18), 7 * s);
    }
    dl->AddLine(ImVec2(p0.x + bw * 0.5f - 5 * s, p0.y + h * 0.5f), ImVec2(p0.x + bw * 0.5f + 5 * s, p0.y + h * 0.5f),
                dec_en ? OLC_TEXT : IM_COL32(130, 120, 152, 255), 1.8f * s);
    if (dec) { (*val)--; changed = true; }
    ImGui::SetCursorScreenPos(ImVec2(p1.x - bw, p0.y));
    bool inc_en = *val < max_v;
    bool inc = ImGui::InvisibleButton("##inc", ImVec2(bw, h)) && inc_en;
    if (inc_en && ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddRectFilled(ImVec2(p1.x - bw, p0.y + 2 * s), ImVec2(p1.x - 2 * s, p1.y - 2 * s), IM_COL32(255, 255, 255, 18), 7 * s);
    }
    dl->AddLine(ImVec2(p1.x - bw * 0.5f - 5 * s, p0.y + h * 0.5f), ImVec2(p1.x - bw * 0.5f + 5 * s, p0.y + h * 0.5f),
                inc_en ? OLC_TEXT : IM_COL32(130, 120, 152, 255), 1.8f * s);
    dl->AddLine(ImVec2(p1.x - bw * 0.5f, p0.y + h * 0.5f - 5 * s), ImVec2(p1.x - bw * 0.5f, p0.y + h * 0.5f + 5 * s),
                inc_en ? OLC_TEXT : IM_COL32(130, 120, 152, 255), 1.8f * s);
    if (inc) { (*val)++; changed = true; }
    char buf[16];
    snprintf(buf, sizeof buf, "%d", *val);
    ImVec2 tsz = ol_calc(LO_F_LABEL, 15, buf);
    dl->AddText(LO_F_LABEL, ol_fpx(15), ImVec2(p0.x + (w - tsz.x) * 0.5f, p0.y + (h - tsz.y) * 0.5f), OLC_TEXT, buf);
    ImGui::SetCursorScreenPos(ImVec2(p0.x, p1.y));
    ImGui::Dummy(ImVec2(w, 0));
    ImGui::PopID();
    return changed;
}

// ---- Page layout helpers (design units, origin at the Online page's top-left, launcher geometry)
static ImVec2 g_ol_o;
static ImVec2 ol_P(float x, float y) { return ImVec2(g_ol_o.x + x * g_ol_u, g_ol_o.y + y * g_ol_u); }
static ImVec2 ol_S(float w, float h) { return ImVec2(w * g_ol_u, h * g_ol_u); }
static ImVec2 ol_tsz(ImFont *f, float units, const char *t, float wrap = 0) {
    if (!f) f = LO_F_BODY;
    ImVec2 v = f->CalcTextSizeA(ol_fpx(units), FLT_MAX, wrap * g_ol_u, t);
    return ImVec2(v.x / g_ol_u, v.y / g_ol_u);
}
static ImVec2 ol_text(ImDrawList *dl, ImFont *f, float units, float x, float y, ImU32 col, const char *t, float wrap = 0) {
    if (!f) f = LO_F_BODY;
    dl->AddText(f, ol_fpx(units), ol_P(x, y), col, t, NULL, wrap * g_ol_u);
    return ol_tsz(f, units, t, wrap);
}
static void ol_panel_u(ImDrawList *dl, float x, float y, float w, float h, ImU32 fill = OLC_PANEL,
                       ImU32 border = OLC_LINE, float r = 9) {
    dl->AddRectFilled(ol_P(x, y), ol_P(x + w, y + h), fill, r * g_ol_u);
    if (border) dl->AddRect(ol_P(x, y), ol_P(x + w, y + h), border, r * g_ol_u, 0, 1.2f * g_ol_u);
}
static void ol_icon_u(ImDrawList *dl, OlIcon k, float cx, float cy, float size, ImU32 col) {
    ol_icon(dl, k, ol_P(cx, cy), size * g_ol_u, col);
}
static bool ol_item_hot(void) { return ImGui::IsItemHovered() || (ImGui::IsItemFocused() && GImGui->NavCursorVisible); }
enum { OLB_PRIMARY, OLB_SECONDARY, OLB_GHOST, OLB_DANGER };
static bool ol_button_u(const char *id, const char *label, float x, float y, float w, float h, int kind, bool enabled = true,
                        OlIcon ic = OL_NONE, ImFont *f = NULL, float fs = 15, bool default_focus = false) {
    if (!f) f = LO_F_LABEL;
    float isz = fs * 1.15f, pad = h * 0.42f;
    float tw = (label && *label) ? ol_tsz(f, fs, label).x : 0;
    float gap = (ic != OL_NONE && label && *label) ? isz * 0.55f : 0;
    if (w <= 0) w = tw + 2 * pad + (ic != OL_NONE ? isz + gap : 0);
    ImGui::SetCursorScreenPos(ol_P(x, y));
    ImGui::BeginDisabled(!enabled);
    bool pressed = ui_invisible_button(id, ol_S(w, h), ImGuiButtonFlags_EnableNav);
    if (default_focus) ImGui::SetItemDefaultFocus();
    bool hot = enabled && ol_item_hot();
    ImGui::EndDisabled();
    if (hot && ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float r = fminf(9, h * 0.2f);
    ImU32 fg = OLC_TEXT;
    if (!enabled && kind == OLB_GHOST) {
        fg = IM_COL32(185, 174, 204, 70);
    } else if (!enabled) {
        dl->AddRectFilled(ol_P(x, y), ol_P(x + w, y + h), IM_COL32(255, 255, 255, 14), r * g_ol_u);
        dl->AddRect(ol_P(x, y), ol_P(x + w, y + h), IM_COL32(255, 255, 255, 30), r * g_ol_u, 0, 1.2f * g_ol_u);
        fg = OLC_MUTED;
    } else if (kind == OLB_PRIMARY) {
        dl->AddRectFilled(ol_P(x, y + 3), ol_P(x + w, y + h + 3), IM_COL32(142, 55, 67, 255), r * g_ol_u);
        dl->AddRectFilled(ol_P(x, y), ol_P(x + w, y + h), hot ? OLC_CORAL_HI : OLC_CORAL, r * g_ol_u);
        fg = OLC_INK;
    } else if (kind == OLB_SECONDARY || kind == OLB_DANGER) {
        dl->AddRectFilled(ol_P(x, y), ol_P(x + w, y + h), hot ? IM_COL32(255, 255, 255, 34) : OLC_GLASS, r * g_ol_u);
        dl->AddRect(ol_P(x, y), ol_P(x + w, y + h),
                    kind == OLB_DANGER ? IM_COL32(255, 138, 112, hot ? 200 : 120)
                                       : IM_COL32(255, 255, 255, hot ? 90 : 42), r * g_ol_u, 0, 1.2f * g_ol_u);
        if (kind == OLB_DANGER) fg = OLC_RED;
    } else {
        if (hot) dl->AddRectFilled(ol_P(x, y), ol_P(x + w, y + h), IM_COL32(255, 255, 255, 22), r * g_ol_u);
        fg = hot ? OLC_TEXT : OLC_SOFT;
    }
    float cx = x + (w - tw - (ic != OL_NONE ? isz + gap : 0)) / 2;
    float th = (label && *label) ? ol_tsz(f, fs, label).y : 0;
    ImU32 ic_col = (ic == OL_CHECK && enabled && kind != OLB_PRIMARY) ? OLC_GREEN : fg;
    if (ic != OL_NONE) { ol_icon_u(dl, ic, cx + isz / 2, y + h / 2, isz, ic_col); cx += isz + gap; }
    if (label && *label) ol_text(dl, f, fs, cx, y + (h - th) / 2, fg, label);
    return pressed;
}
static void ol_tooltip(const char *title, const char *sub1, const char *sub2, const char *sub3 = NULL,
                       const ImVec2 *anc_min = NULL, const ImVec2 *anc_max = NULL) {
    float s = g_ol_u;
    ImVec2 rmin = anc_min ? *anc_min : ImGui::GetIO().MousePos;
    ImVec2 rmax = anc_max ? *anc_max : ImGui::GetIO().MousePos;
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    float gap = 10.0f * s;
    float est_w = 240.0f * s;
    if (LO_F_LABEL && title) est_w = fmaxf(est_w, ol_calc(LO_F_LABEL, 15.0f, title).x + 36.0f * s);
    if (LO_F_SMALL && sub1) est_w = fmaxf(est_w, ol_calc(LO_F_SMALL, 13.0f, sub1).x + 36.0f * s);
    float tx = (rmin.x + rmax.x) * 0.5f;
    if (tx - est_w * 0.5f < 8.0f) tx = 8.0f + est_w * 0.5f;
    if (tx + est_w * 0.5f > ds.x - 8.0f) tx = ds.x - 8.0f - est_w * 0.5f;
    bool below = (rmax.y + gap + 88.0f * s <= ds.y);
    ImGui::SetNextWindowPos(ImVec2(tx, below ? (rmax.y + gap) : (rmin.y - gap)), ImGuiCond_Always,
                            ImVec2(0.5f, below ? 0.0f : 1.0f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.094f, 0.078f, 0.157f, 0.98f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.537f, 0.435f, 0.60f));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 10 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.3f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * s, 10 * s));
    ImGui::BeginTooltip();
    ol_font_scale_widgets();
    ImGui::PushFont(LO_F_LABEL);
    ImGui::TextColored(ImVec4(1.0f, 0.776f, 0.561f, 1.0f), "%s", title);
    ImGui::PopFont();
    ImGui::PushFont(LO_F_SMALL);
    if (sub1 && *sub1) ImGui::TextColored(ImVec4(0.878f, 0.843f, 0.910f, 1.0f), "%s", sub1);
    if (sub2 && *sub2) ImGui::TextColored(ImVec4(0.741f, 0.682f, 1.0f, 1.0f), "%s", sub2);
    if (sub3 && *sub3) ImGui::TextColored(ImVec4(0.725f, 0.682f, 0.800f, 1.0f), "%s", sub3);
    ImGui::PopFont();
    ImGui::EndTooltip();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

static std::string ol_trim(const char *raw) {
    if (!raw) return "";
    std::string r = raw;
    while (!r.empty() && isspace((unsigned char)r.front())) r.erase(r.begin());
    while (!r.empty() && isspace((unsigned char)r.back())) r.pop_back();
    return r;
}

static void tab_online(float scale) {
    (void)scale;
    static const char *const k_rep_reasons[5] = {
        "Inappropriate lobby name", "Inappropriate host name",
        "Spam or fake lobby", "Harassment or toxic behavior", "Cheating or exploiting"
    };
    static const char *const k_type_items[3] = { "Casual", "PvP", "Trade" };
    static const char *const k_vis_items[2] = { "Public", "Private" };
    static int s_page = 0;
    static int s_ftype = -1, s_fvis = -1, s_fmission = 0, s_frank = -1;
    static char s_flvl[4] = "", s_fid[8] = "";
    static bool s_fchat = false, s_fmic = false;
    static std::vector<std::string> s_blocked_ids;
    static std::string s_list_copied_id, s_active_copied_id;
    static double s_list_copied_until = 0.0, s_active_copied_until = 0.0;
    static uint64_t s_active_dm_uid = 0, s_last_dm_tab = 0;
    static uint32_t s_last_pub_seq = 0;
    static bool s_pub_unread = false, s_dm_init = false;
    static char s_chat_in[NET_LOBBY_CHAT_LEN + 1] = "";
    static int s_last_chat_cnt = 0;
    static bool s_open_create = false, s_open_edit = false, s_edit_from_promote = false;
    static bool s_open_filter = false, s_open_join = false, s_open_report = false, s_open_exit = false, s_open_banned = false;
    static char s_cr_name[16] = "", s_cr_pass[32] = "", s_cr_lvl[4] = "", s_cr_maxp_buf[4] = "4";
    static int s_cr_maxp = 4, s_cr_type = 0;
    static bool s_cr_priv = false, s_cr_ffa = false, s_cr_stars = true, s_cr_chat = true, s_cr_mic = false;
    static std::string s_cr_err;
    static NetLobbyInfo s_join_target = {}, s_rep_target = {};
    static char s_join_pass[32] = "";
    static std::string s_join_err, s_rep_err;
    static int s_rep_reason = -1;
    static std::string s_status_msg;
    static bool s_status_err = false;
    double now = SDL_GetTicks() / 1000.0;

    ImVec2 top_p = ImGui::GetCursorScreenPos();
    ImVec2 avail = ImGui::GetContentRegionAvail();
    float u = fminf(avail.x / 1168.0f, avail.y / 592.0f);
    if (u < 0.45f) u = 0.45f;
    ol_set_scale(u);
    g_ol_o = top_p;
    float W_ = avail.x / u;
    float H_ = avail.y / u;
    float x = 0.0f, w = W_, y = 0.0f;

    ImDrawList *dl = ImGui::GetWindowDrawList();
    bool prof_has = false, prof_elig = false, prof_valid = false, prof_galaxy = false;
    int prof_party = 0;
    char prof_name[16] = "", prof_err[160] = "";
    uint32_t prof_tid = 0;
    uint8_t prof_mission = 0, prof_maxlv = 0, prof_rank = 0, prof_pchk[6 * 18] = {}, prof_pchk_n = 0;

    pthread_mutex_lock(&g_online_lock);
    launcher_online_prepare();
    if (!net_lobby_ready()) net_lobby_init();
    launcher_get_online_profile(&prof_has, &prof_elig, &prof_valid, prof_name, &prof_tid,
                                &prof_mission, &prof_maxlv, &prof_rank, prof_pchk, &prof_pchk_n, prof_err,
                                &prof_party, &prof_galaxy);
    if (net_lobby_take_banned_alert()) s_open_banned = true;
    bool nerr = false;
    const char *ns = net_lobby_status(&nerr);
    if (ns && *ns) { s_status_msg = ns; s_status_err = nerr; net_lobby_clear_status(); }
    int st = net_lobby_state();
    NetLobbyInfo al_copy = {};
    bool has_al = false;
    if (st == NET_STATE_HOSTING || st == NET_STATE_JOINED) {
        const NetLobbyInfo *al = net_lobby_active_info();
        if (al) { al_copy = *al; has_al = true; }
    }
    bool am_host = has_al && net_lobby_is_host();
    bool has_reported = has_al && net_lobby_has_reported(al_copy.id);
    auto load_edit = [&](const NetLobbyInfo &src) {
        snprintf(s_cr_name, sizeof s_cr_name, "%s", src.name);
        s_cr_pass[0] = 0;
        if (src.level_cap > 0) snprintf(s_cr_lvl, sizeof s_cr_lvl, "%u", src.level_cap);
        else s_cr_lvl[0] = 0;
        s_cr_maxp = src.max_players;
        snprintf(s_cr_maxp_buf, sizeof s_cr_maxp_buf, "%d", s_cr_maxp);
        s_cr_type = src.type;
        s_cr_priv = src.is_private;
        s_cr_ffa = src.free_for_all;
        s_cr_stars = src.enforce_stars;
        s_cr_chat = src.chat_enabled;
        s_cr_mic = (src.type != 2) && src.mic_enabled;
        s_cr_err.clear();
    };
    if (has_al && net_lobby_take_edit_prompt()) {
        load_edit(al_copy);
        s_edit_from_promote = true;
        s_open_edit = true;
    }
    NetLobbyPlayer plist[NET_LOBBY_MAX_PLAYERS];
    int pcount = has_al ? net_lobby_get_players(plist, NET_LOBBY_MAX_PLAYERS) : 0;
    NetDmTab dm_tabs[NET_LOBBY_MAX_DM_TABS];
    int dm_count = has_al ? net_lobby_get_dm_tabs(dm_tabs, NET_LOBBY_MAX_DM_TABS) : 0;
    bool dm_found = false;
    for (int i = 0; i < dm_count; i++) if (dm_tabs[i].peer_uid == s_active_dm_uid) dm_found = true;
    if (!dm_found) s_active_dm_uid = 0;
    if (s_active_dm_uid != 0) net_lobby_mark_dm_read(s_active_dm_uid);
    uint32_t pub_seq = has_al ? net_lobby_chat_seq() : 0;
    if (!s_dm_init || !has_al) { s_last_pub_seq = pub_seq; s_pub_unread = false; s_dm_init = true; }
    else if (pub_seq != s_last_pub_seq) {
        if (s_active_dm_uid != 0 && dm_count > 0) s_pub_unread = true;
        s_last_pub_seq = pub_seq;
    }
    if (s_active_dm_uid == 0) s_pub_unread = false;
    NetChatMsg chat[NET_LOBBY_MAX_CHAT];
    int ccount = has_al ? (s_active_dm_uid == 0
                           ? net_lobby_get_chat(chat, NET_LOBBY_MAX_CHAT)
                           : net_lobby_get_dm_chat(s_active_dm_uid, chat, NET_LOBBY_MAX_CHAT)) : 0;
    bool self_muted = has_al && net_lobby_self_mic_muted();
    bool self_spk = has_al && !self_muted && net_voice_self_speaking();
    bool peer_blk[NET_LOBBY_MAX_PLAYERS], peer_spk[NET_LOBBY_MAX_PLAYERS];
    for (int i = 0; i < pcount; i++) {
        peer_blk[i] = !plist[i].is_self && net_lobby_is_blocked(plist[i].uid);
        peer_spk[i] = !plist[i].mic_muted && (plist[i].is_self ? self_spk : (!peer_blk[i] && net_voice_is_speaking(plist[i].uid)));
    }
    NetLobbyInfo raw_lobbies[NET_LOBBY_MAX_LIST];
    int raw_count = has_al ? 0 : net_lobby_get_lobbies(raw_lobbies, NET_LOBBY_MAX_LIST);
    bool refreshing = has_al ? false : net_lobby_is_refreshing();
    bool joined_hist[NET_LOBBY_MAX_LIST], rep_hist[NET_LOBBY_MAX_LIST];
    for (int i = 0; i < raw_count; i++) {
        joined_hist[i] = net_lobby_has_joined(raw_lobbies[i].id);
        rep_hist[i] = net_lobby_has_reported(raw_lobbies[i].id);
    }
    pthread_mutex_unlock(&g_online_lock);

    auto ltype_lbl = [](int t) { return t == 1 ? "PvP" : t == 2 ? "Trade" : "Casual"; };
    auto ltype_fg = [](int t) { return t == 1 ? OLC_CORAL_HI : t == 2 ? IM_COL32(127, 230, 224, 255) : OLC_LILAC; };
    auto ltype_bg = [](int t) {
        return t == 1 ? IM_COL32(255, 137, 111, 42)
             : t == 2 ? IM_COL32(127, 230, 224, 34)
                      : IM_COL32(189, 174, 255, 38);
    };
    auto btn_w = [&](const char *lbl, float fs_u, float h_u) {
        float isz = fs_u * 1.15f, pad = h_u * 0.42f, gap = isz * 0.55f;
        return ol_tsz(LO_F_LABEL, fs_u, lbl).x + 2 * pad + isz + gap + 6;
    };
    auto render_report_modal = [&](const char *pop_id) {
        if (!ol_begin_modal(pop_id, 460.0f)) return;
        float s = g_ol_u;
        char rsub[48]; snprintf(rsub, sizeof rsub, "%s  (%s)", s_rep_target.name, s_rep_target.id);
        bool x_closed = ol_modal_header("Report Lobby", OLC_CORAL_HI, rsub);
        float cw = ImGui::GetContentRegionAvail().x;
        ol_field_label("Select a reason");
        for (int r = 0; r < 5; r++) {
            char rid[24]; snprintf(rid, sizeof rid, "##rp_opt_%d", r);
            if (ol_radio_row(rid, k_rep_reasons[r], s_rep_reason == r, cw, 32 * s)) {
                s_rep_reason = r; s_rep_err.clear();
            }
            if (r < 4) ImGui::Dummy(ImVec2(0, 3 * s));
        }
        if (!s_rep_err.empty()) {
            ImGui::Dummy(ImVec2(0, 4 * s));
            ol_font_scale_widgets();
            ImGui::PushFont(LO_F_SMALL);
            ImGui::TextColored(ImVec4(1.0f, 0.541f, 0.439f, 1.0f), "%s", s_rep_err.c_str());
            ImGui::PopFont();
        }
        ImGui::Dummy(ImVec2(0, 12 * s));
        float abw = (cw - 12 * s) * 0.5f;
        if (ol_modal_btn("##rp_sub", "Submit Report", abw, 42 * s, true)) {
            if (s_rep_reason < 0) s_rep_err = "Please select a reason.";
            else {
                pthread_mutex_lock(&g_online_lock);
                bool ok = net_lobby_report(s_rep_target.id, (uint8_t)s_rep_reason);
                bool rerr = true;
                const char *rs = ok ? NULL : net_lobby_status(&rerr);
                if (!ok) { s_status_msg = (rs && *rs) ? rs : "Could not submit report."; s_status_err = true; if (rs && *rs) net_lobby_clear_status(); }
                else if (ok) { s_status_msg = std::string("Report submitted for \"") + s_rep_target.name + "\" (" + s_rep_target.id + ")"; s_status_err = false; }
                pthread_mutex_unlock(&g_online_lock);
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine(0, 12 * s);
        if (ol_modal_btn("##rp_can", "Cancel", abw, 42 * s, false) || x_closed ||
            (!ui_text_busy() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))))
            ImGui::CloseCurrentPopup();
        ol_end_modal();
    };
    auto render_create_edit_modal = [&](const char *pop_id, bool is_edit) {
        if (!ol_begin_modal(pop_id, 468.0f)) return;
        float s = g_ol_u;
        const char *hdr = is_edit ? (s_edit_from_promote ? "You are now Host \xE2\x80\x94 Review Settings" : "Edit Lobby") : "Create Lobby";
        const char *sub = is_edit ? (s_edit_from_promote ? "Joins are paused until you save or cancel." : "Update lobby rules for incoming players.")
                                  : "Visible to players on your local or virtual LAN.";
        bool x_closed = ol_modal_header(hdr, OLC_CORAL_HI, sub, is_edit && s_edit_from_promote ? 19.0f : 24.0f);
        float cw = ImGui::GetContentRegionAvail().x;
        ol_field_label("Lobby name (5\xE2\x80\x93" "15 characters)");
        ol_input_styled("##cr_name", s_cr_name, sizeof s_cr_name, 0, "e.g. Hisui Hangout", "Lobby name", cw, 40 * s);
        ImGui::Dummy(ImVec2(0, 12 * s));

        float gap_c = 12 * s;
        float col1_w = 136 * s;
        float col2_w = (cw - col1_w - gap_c * 2) * 0.5f;
        float col3_w = cw - col1_w - col2_w - gap_c * 2;
        int min_p = is_edit ? (pcount > 2 ? pcount : 2) : 2;
        int vis_idx = s_cr_priv ? 1 : 0;

        ImGui::BeginGroup();
        if (s_cr_type == 2) {
            ol_field_label("Max players (2\xE2\x80\x93" "100)");
            if (s_cr_maxp < min_p) { s_cr_maxp = min_p; snprintf(s_cr_maxp_buf, sizeof s_cr_maxp_buf, "%d", s_cr_maxp); }
            ol_stepper_editable("##cr_maxp_tr", &s_cr_maxp, s_cr_maxp_buf, sizeof s_cr_maxp_buf, min_p, 100, col1_w, 40 * s);
        } else {
            ol_field_label("Max players (2\xE2\x80\x93" "5)");
            if (s_cr_maxp < min_p) s_cr_maxp = min_p;
            int norm_cap = min_p > 5 ? min_p : 5;
            if (s_cr_maxp > norm_cap) s_cr_maxp = norm_cap;
            snprintf(s_cr_maxp_buf, sizeof s_cr_maxp_buf, "%d", s_cr_maxp);
            ol_stepper("##cr_maxp", &s_cr_maxp, min_p, norm_cap, col1_w, 40 * s);
        }
        ImGui::EndGroup();
        ImGui::SameLine(0, gap_c);
        ImGui::BeginGroup();
        ol_field_label("Type");
        if (ol_dropdown("##cr_type", k_type_items, 3, &s_cr_type, col2_w, 40 * s)) {
            int tcap = (s_cr_type == 2) ? 100 : (min_p > 5 ? min_p : 5);
            if (s_cr_maxp > tcap) s_cr_maxp = tcap;
            snprintf(s_cr_maxp_buf, sizeof s_cr_maxp_buf, "%d", s_cr_maxp);
            s_cr_err.clear();
        }
        ImGui::EndGroup();
        ImGui::SameLine(0, gap_c);
        ImGui::BeginGroup();
        ol_field_label("Visibility");
        if (ol_dropdown("##cr_vis", k_vis_items, 2, &vis_idx, col3_w, 40 * s)) {
            s_cr_priv = (vis_idx == 1);
            if (!s_cr_priv) s_cr_pass[0] = 0;
            s_cr_err.clear();
        }
        ImGui::EndGroup();

        if (s_cr_priv) {
            ImGui::Dummy(ImVec2(0, 12 * s));
            ol_field_label(is_edit ? "Password (leave blank to keep current)" : "Password (required)");
            ol_input_styled("##cr_pass", s_cr_pass, sizeof s_cr_pass, ImGuiInputTextFlags_Password,
                            "Enter lobby password", "Password", cw, 40 * s);
        }

        ImGui::Dummy(ImVec2(0, 12 * s));
        bool is_tr = (s_cr_type == 2);
        bool ffa_d = is_tr ? true : s_cr_ffa;
        ol_checkbox("##cr_ffa", is_tr ? "Free for all (always on for Trade)" : "Free for all (allow any main mission)", &ffa_d, is_tr);
        if (!is_tr) s_cr_ffa = ffa_d;
        ImGui::Dummy(ImVec2(0, 4 * s));
        char star_lbl[64];
        snprintf(star_lbl, sizeof star_lbl, "Enforce Galaxy Star Rank (max \xE2\x98\x85%u)", prof_rank);
        ol_checkbox("##cr_stars", star_lbl, &s_cr_stars);
        ImGui::Dummy(ImVec2(0, 4 * s));
        ol_checkbox("##cr_chat", "Chat enabled", &s_cr_chat);
        ImGui::Dummy(ImVec2(0, 4 * s));
        bool mic_d = is_tr ? false : s_cr_mic;
        ol_checkbox("##cr_mic", is_tr ? "Mic enabled (disabled for Trade)" : "Mic enabled", &mic_d, is_tr);
        if (!is_tr) s_cr_mic = mic_d;

        ImGui::Dummy(ImVec2(0, 10 * s));
        ol_field_label("Level cap (1\xE2\x80\x93" "100, optional)");
        ol_input_styled("##cr_lvlcap", s_cr_lvl, sizeof s_cr_lvl, ImGuiInputTextFlags_CharsDecimal, "No cap", "Level cap", 148 * s, 40 * s);
        ImGui::SameLine(0, 12 * s);
        ImVec2 hp = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddText(LO_F_SMALL, ol_fpx(12.5f),
            ImVec2(hp.x, hp.y + (40 * s - ol_fpx(12.5f)) * 0.5f), OLC_MUTED, "Checks Party & Boxes");
        ImGui::Dummy(ImVec2(140 * s, 0));

        if (!s_cr_err.empty()) {
            ImGui::Dummy(ImVec2(0, 6 * s));
            ol_font_scale_widgets();
            ImGui::PushFont(LO_F_SMALL);
            ImGui::TextColored(ImVec4(1.0f, 0.541f, 0.439f, 1.0f), "%s", s_cr_err.c_str());
            ImGui::PopFont();
        }
        ImGui::Dummy(ImVec2(0, 14 * s));
        float abw = (cw - 12 * s) * 0.5f;
        if (ol_modal_btn("##cr_submit", is_edit ? "Save Changes" : "Create Lobby", abw, 44 * s, true)) {
            std::string nm = ol_trim(s_cr_name), pw = ol_trim(s_cr_pass), lc = ol_trim(s_cr_lvl);
            int parsed_cap = 0; bool bad_cap = false;
            if (!lc.empty()) {
                for (char c : lc) if (c < '0' || c > '9') bad_cap = true;
                if (!bad_cap) { parsed_cap = atoi(lc.c_str()); if (parsed_cap < 1 || parsed_cap > 100) bad_cap = true; }
            }
            int eff_max_p = s_cr_maxp; bool bad_maxp = false;
            if (is_tr) {
                std::string mps = ol_trim(s_cr_maxp_buf);
                if (mps.empty()) bad_maxp = true;
                for (char c : mps) if (c < '0' || c > '9') bad_maxp = true;
                if (!bad_maxp) { eff_max_p = atoi(mps.c_str()); if (eff_max_p < min_p || eff_max_p > 100) bad_maxp = true; }
            }
            if (nm.size() < 5 || nm.size() > 15) s_cr_err = "Lobby name must be 5 to 15 characters.";
            else if (bad_maxp) {
                char em[80]; snprintf(em, sizeof em, "Max players must be a whole number from %d to 100.", min_p);
                s_cr_err = em;
            } else if (!is_edit && s_cr_priv && pw.empty()) s_cr_err = "Password is required for private lobbies.";
            else if (s_cr_priv && !pw.empty() && pw.size() < 8) s_cr_err = "Password must be at least 8 characters.";
            else if (bad_cap) s_cr_err = "Level cap must be a whole number from 1 to 100.";
            else {
                s_cr_maxp = eff_max_p;
                bool ffa = is_tr ? true : s_cr_ffa;
                uint8_t mreq = ffa ? 0 : prof_mission;
                bool eff_mic = !is_tr && s_cr_mic;
                pthread_mutex_lock(&g_online_lock);
                if (is_edit) {
                    net_lobby_update(nm.c_str(), (uint8_t)s_cr_type, (uint8_t)s_cr_maxp, s_cr_priv,
                                     s_cr_priv ? pw.c_str() : "", ffa, mreq, (uint8_t)parsed_cap, s_cr_stars,
                                     prof_rank, s_cr_chat, eff_mic);
                    s_edit_from_promote = false;
                } else {
                    char id[7];
                    net_lobby_new_id(id);  // CSPRNG (was a tick-seeded LCG)
                    net_lobby_create(id, nm.c_str(), prof_name, prof_tid, (uint8_t)s_cr_type,
                                     (uint8_t)s_cr_maxp, s_cr_priv, s_cr_priv ? pw.c_str() : "",
                                     ffa, mreq, (uint8_t)parsed_cap, s_cr_stars, prof_rank, s_cr_chat, eff_mic);
                }
                pthread_mutex_unlock(&g_online_lock);
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine(0, 12 * s);
        if (ol_modal_btn("##cr_cancel", "Cancel", abw, 44 * s, false) || x_closed ||
            (!ui_text_busy() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))) {
            if (is_edit) {
                pthread_mutex_lock(&g_online_lock); net_lobby_cancel_edit(); pthread_mutex_unlock(&g_online_lock);
                s_edit_from_promote = false;
            }
            ImGui::CloseCurrentPopup();
        }
        ol_end_modal();
    };

    // ---- Save Gate (matches launcher 1:1)
    if (!prof_has || !prof_elig || !prof_valid) {
        ol_text(dl, LO_F_H1, 34, x, y + 2, OLC_TEXT, "Online Multiplayer");
        float area_y = y + 66, area_h = H_ - area_y;
        const char *t_msg = !prof_has ? "No save data found"
                          : !prof_elig ? "Complete the tutorial to unlock Online"
                                       : "Save verification failed";
        char s_msg[256];
        if (!prof_has) snprintf(s_msg, sizeof s_msg, "Start Pok\xC3\xA9mon Legends: Arceus and save your game before using Online Multiplayer.");
        else if (!prof_elig) snprintf(s_msg, sizeof s_msg, "You need at least 1 Pok\xC3\xA9mon in your party and to officially join the Galaxy Team (no star required).\nTrainer: %s   \xC2\xB7   Party: %d   \xC2\xB7   Galaxy Team: %s",
                                     prof_name, prof_party, (prof_galaxy || prof_rank >= 1) ? "Joined" : "Not joined");
        else snprintf(s_msg, sizeof s_msg, "Your save file did not pass integrity and Pok\xC3\xA9mon legality checks.\n%s",
                      prof_err[0] ? prof_err : "Invalid save or illegal Pok\xC3\xA9mon detected.");
        ImVec2 tsz = ol_tsz(LO_F_H2, 22, t_msg);
        ImVec2 ssz = ol_tsz(LO_F_BODY, 14, s_msg, w - 120);
        float block_h = tsz.y + 12 + ssz.y + 52;
        float cy0 = area_y + (area_h - block_h) / 2.0f;
        ol_text(dl, LO_F_H2, 22, x + (w - tsz.x) / 2.0f, cy0, OLC_TEXT, t_msg);
        ol_text(dl, LO_F_BODY, 14, x + (w - ssz.x) / 2.0f, cy0 + tsz.y + 12, OLC_MUTED, s_msg, w - 120);
        if (ol_button_u("##ol_rescan", "Check again", x + (w - 150) / 2.0f, cy0 + tsz.y + 12 + ssz.y + 18, 150, 38,
                        OLB_SECONDARY, true, OL_REFRESH, LO_F_LABEL, 13)) {
            pthread_mutex_lock(&g_online_lock); launcher_online_rescan_profile(); pthread_mutex_unlock(&g_online_lock);
        }
        return;
    }

    if (has_al) {
        // ---- Active Lobby View (1:1 copy of launcher)
        int alt = al_copy.type;
        ImVec2 ts = ol_text(dl, LO_F_H1, 34, x, y + 2, OLC_TEXT, al_copy.name);
        const char *tl = ltype_lbl(alt);
        ImVec2 tsz = ol_tsz(LO_F_LABEL, 13, tl);
        float cw_b = tsz.x + 24;
        dl->AddRectFilled(ol_P(x + ts.x + 14, y + ts.y / 2 - 11), ol_P(x + ts.x + 14 + cw_b, y + ts.y / 2 + 15),
                          ltype_bg(alt), 13 * u);
        ol_text(dl, LO_F_LABEL, 13, x + ts.x + 26, y + ts.y / 2 + 2 - tsz.y / 2, ltype_fg(alt), tl);

        float bw_rep = fmaxf(108, btn_w("Report", 14, 40));
        float bw_exit = fmaxf(92, btn_w("Exit", 14, 40));
        float bw_edit = fmaxf(90, btn_w("Edit", 14, 40));
        float rx = x + w;
        if (!am_host && !has_reported) {
            rx -= bw_rep;
            if (ol_button_u("##al_report", "Report", rx, y + 3, bw_rep, 40, OLB_SECONDARY, true, OL_FLAG, LO_F_LABEL, 14)) {
                s_rep_target = al_copy; s_rep_reason = -1; s_rep_err.clear(); s_open_report = true;
            }
            rx -= 8;
        }
        rx -= bw_exit;
        if (ol_button_u("##al_exit", "Exit", rx, y + 3, bw_exit, 40, OLB_DANGER, true, OL_EXIT, LO_F_LABEL, 14))
            s_open_exit = true;
        if (am_host) {
            rx -= bw_edit + 8;
            if (ol_button_u("##al_edit", "Edit", rx, y + 3, bw_edit, 40, OLB_SECONDARY, true, OL_EDIT, LO_F_LABEL, 14)) {
                load_edit(al_copy); s_edit_from_promote = false; s_open_edit = true;
            }
        }

        float status_h = 26.0f;
        float body_y = y + 66, right_w = fmaxf(320.0f, w * 0.34f), gap_col = 20.0f;
        float players_w = w - right_w - gap_col, body_h = H_ - status_h - 6 - body_y;

        // Players panel
        ol_panel_u(dl, x, body_y, players_w, body_h, OLC_PANEL, OLC_LINE, 14);
        ImVec2 ph = ol_text(dl, LO_F_H2, 22, x + 24, body_y + 20, OLC_TEXT, "Players");
        char pcnt[32]; snprintf(pcnt, sizeof pcnt, "%d/%u", pcount, al_copy.max_players);
        float picon_x = x + 24 + ph.x + 16, picon_y = body_y + 20 + ph.y / 2;
        ol_icon_u(dl, OL_USERS, picon_x + 8, picon_y, 18, OLC_LILAC);
        ImVec2 pc_sz = ol_text(dl, LO_F_LABEL, 15, picon_x + 24, picon_y - ol_tsz(LO_F_LABEL, 15, "A").y / 2, OLC_SOFT, pcnt);
        char rbadge[96] = "";
        size_t rpos = 0;
        if (alt == 2) rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, "FFA");
        else if (al_copy.free_for_all || al_copy.mission_req == 0) rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, "Free for all");
        else rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, "Mission %u", al_copy.mission_req);
        if (al_copy.level_cap > 0) rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, " \xC2\xB7 Lv.%u", al_copy.level_cap);
        if (al_copy.enforce_stars) rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, " \xC2\xB7 \xE2\x98\x85%u", al_copy.star_req);
        ImVec2 rb_sz = ol_tsz(LO_F_LABEL, 12, rbadge);
        float rbx = picon_x + 24 + pc_sz.x + 14;
        dl->AddRectFilled(ol_P(rbx, picon_y - 11), ol_P(rbx + rb_sz.x + 20, picon_y + 11), IM_COL32(189, 174, 255, 36), 11 * u);
        ol_text(dl, LO_F_LABEL, 12, rbx + 10, picon_y - rb_sz.y / 2, OLC_LILAC, rbadge);

        bool voice_ok = (alt != 2) && al_copy.mic_enabled;
        if (voice_ok) {
            float vrx = x + players_w - 20 - 34, vry = body_y + 20 + ph.y / 2 - 16;
            bool mic_on_ui = g_settings.mic_enabled && !self_muted;
            if (ol_button_u("##al_mictog", "", vrx, vry, 34, 32,
                            mic_on_ui ? (self_spk ? OLB_PRIMARY : OLB_SECONDARY) : OLB_DANGER, !self_muted,
                            mic_on_ui ? OL_MIC : OL_MIC_OFF, LO_F_LABEL, 15)) {
                g_settings.mic_enabled = !g_settings.mic_enabled; settings_save();
            }
            if (ImGui::IsItemHovered()) {
                if (self_muted) ol_mini_tooltip("Muted by host");
                else {
                    const char *mkn = SDL_GetScancodeName((SDL_Scancode)g_settings.mic_toggle_key);
                    char mtip[64]; snprintf(mtip, sizeof mtip, "%s (%s)", g_settings.mic_enabled ? "Mute mic" : "Unmute mic", (mkn && *mkn) ? mkn : "M");
                    ol_mini_tooltip(mtip);
                }
            }
        }

        float prh = 48, list_px = x + 20, list_py = body_y + 66, list_pw = players_w - 40, list_ph = body_h - 84;
        float total_list_h = pcount * (prh + 8) - 8;
        float row_w = total_list_h > list_ph ? list_pw - 12 : list_pw - 2;
        int order[NET_LOBBY_MAX_PLAYERS];
        for (int i = 0; i < pcount; i++) order[i] = i;
        int host_pos = -1;
        for (int i = 0; i < pcount; i++) if (plist[i].is_host) host_pos = i;
        if (host_pos >= 0 && host_pos != pcount - 1) {
            for (int i = host_pos; i < pcount - 1; i++) order[i] = order[i + 1];
            order[pcount - 1] = host_pos;
        }
        // Smooth vertical slide animation when Host transfers (matches launcher.mm)
        static std::unordered_map<uint64_t, float> s_ig_row_y;
        static std::unordered_map<uint64_t, double> s_ig_host_glow;
        static std::unordered_map<uint64_t, bool> s_ig_was_host;
        float dt = ImGui::GetIO().DeltaTime;
        if (dt <= 0.0f || dt > 0.1f) dt = 0.016f;
        float ease = 1.0f - expf(-dt * 14.0f);
        double now_sec = ImGui::GetTime();
        int kick_idx = -1, ban_idx = -1, host_idx = -1, mute_idx = -1;
        uint64_t dm_open_uid = 0, block_uid = 0;
        char dm_open_name[16] = "", block_name[16] = "";
        const char *icon_tip = NULL;
        ImVec2 tip_p0(0, 0), tip_p1(0, 0);
        auto set_icon_tip = [&](const char *t) {
            icon_tip = t;
            tip_p0 = ImGui::GetItemRectMin();
            tip_p1 = ImGui::GetItemRectMax();
        };

        ImGui::SetCursorScreenPos(ol_P(list_px, list_py));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.11f, 0.09f, 0.19f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.38f, 0.33f, 0.52f, 0.72f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(1.0f, 0.54f, 0.44f, 0.80f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(1.0f, 0.54f, 0.44f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6 * u);
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 4 * u);
        ImGui::BeginChild("##ol_ig_players", ol_S(list_pw, list_ph), 0, ImGuiWindowFlags_None);
        ImDrawList *pdl = ImGui::GetWindowDrawList();
        ImVec2 save_o = g_ol_o;
        g_ol_o = ImGui::GetCursorScreenPos();
        for (int oi = 0; oi < pcount; oi++) {
            int pi = order[oi];
            const NetLobbyPlayer &pl = plist[pi];
            float target_y = pi * (prh + 8);
            if (!s_ig_row_y.count(pl.uid)) s_ig_row_y[pl.uid] = target_y;
            float &cur_y = s_ig_row_y[pl.uid];
            cur_y += (target_y - cur_y) * ease;
            if (fabsf(target_y - cur_y) < 0.4f) cur_y = target_y;
            if (pl.is_host && !s_ig_was_host[pl.uid]) s_ig_host_glow[pl.uid] = now_sec + 0.9;
            s_ig_was_host[pl.uid] = pl.is_host;
            float py = cur_y;
            float glow = 0.0f;
            if (s_ig_host_glow.count(pl.uid) && now_sec < s_ig_host_glow[pl.uid])
                glow = (float)((s_ig_host_glow[pl.uid] - now_sec) / 0.9);
            ImU32 rbg = glow > 0 ? IM_COL32(255, 137, 111, (int)(16 + 44 * glow)) : IM_COL32(255, 255, 255, 13);
            ImU32 rbd = glow > 0 ? IM_COL32(255, 152, 128, (int)(120 + 130 * glow)) : OLC_LINE;
            ol_panel_u(pdl, 0, py, row_w, prh, rbg, rbd, 10);
            if (voice_ok && peer_spk[pi])
                pdl->AddCircleFilled(ol_P(10, py + prh / 2), 4.0f * u, OLC_GREEN, 12);
            ImVec2 nsz = ol_text(pdl, LO_F_LABEL, 15, 18, py + (prh - ol_tsz(LO_F_LABEL, 15, "A").y) / 2
                                 - (pl.is_self ? 0 : 8), OLC_TEXT, pl.name);
            if (!pl.is_self) peer_ping(pdl, LO_F_LABEL, ol_P(18, py+26), 13*u, pl.ping_ms);
            float tag_x = 18 + (pl.is_self ? nsz.x : fmaxf(68, nsz.x)) + 10;
            auto draw_tag = [&](const char *txt, ImU32 bgc, ImU32 fgc, float h_u, float f_u) {
                ImVec2 sz = ol_tsz(LO_F_LABEL, f_u, txt);
                float tw = sz.x + 16;
                pdl->AddRectFilled(ol_P(tag_x, py + (prh - h_u) / 2), ol_P(tag_x + tw, py + (prh + h_u) / 2), bgc, (h_u * 0.5f) * u);
                ol_text(pdl, LO_F_LABEL, f_u, tag_x + 8, py + (prh - sz.y) / 2, fgc, txt);
                tag_x += tw + 6;
            };
            if (pl.is_host) draw_tag("Host", IM_COL32(255, 137, 111, 44), OLC_CORAL_HI, 22, 12);
            if (pl.is_self) draw_tag("You", IM_COL32(127, 230, 224, 38), IM_COL32(127, 230, 224, 255), 22, 12);
            if (pl.mic_muted) draw_tag("Muted", IM_COL32(255, 137, 111, 38), OLC_CORAL_HI, 20, 11);
            if (peer_blk[pi]) draw_tag("Blocked", IM_COL32(255, 116, 120, 38), OLC_RED, 20, 11);
            if (!pl.is_self) {
                ImGui::PushID(1000 + pi);
                const float bw_i = 34, bh_i = 32, bgap = 6;
                float bx = row_w - 12 - bw_i, by = py + (prh - bh_i) / 2;
                if (am_host && !pl.is_host) {
                    if (ol_button_u("##ban", "", bx, by, bw_i, bh_i, OLB_DANGER, true, OL_BAN, LO_F_LABEL, 16)) ban_idx = pi;
                    if (ImGui::IsItemHovered()) set_icon_tip("Ban");
                    bx -= bw_i + bgap;
                    if (ol_button_u("##kick", "", bx, by, bw_i, bh_i, OLB_SECONDARY, true, OL_KICK, LO_F_LABEL, 16)) kick_idx = pi;
                    if (ImGui::IsItemHovered()) set_icon_tip("Kick");
                    bx -= bw_i + bgap;
                    if (ol_button_u("##blk", "", bx, by, bw_i, bh_i, peer_blk[pi] ? OLB_DANGER : OLB_SECONDARY, true, OL_BLOCK, LO_F_LABEL, 16)) {
                        block_uid = pl.uid; snprintf(block_name, sizeof block_name, "%s", pl.name);
                    }
                    if (ImGui::IsItemHovered()) set_icon_tip(peer_blk[pi] ? "Unblock" : "Block chat & mic");
                    bx -= bw_i + bgap;
                    if (voice_ok) {
                        if (ol_button_u("##fmute", "", bx, by, bw_i, bh_i, pl.mic_muted ? OLB_DANGER : OLB_SECONDARY, true,
                                        pl.mic_muted ? OL_MIC_OFF : OL_MIC, LO_F_LABEL, 15)) mute_idx = pi;
                        if (ImGui::IsItemHovered()) set_icon_tip(pl.mic_muted ? "Unmute mic" : "Force mute mic");
                        bx -= bw_i + bgap;
                    }
                    if (ol_button_u("##mkh", "", bx, by, bw_i, bh_i, OLB_SECONDARY, true, OL_CROWN, LO_F_LABEL, 16)) host_idx = pi;
                    if (ImGui::IsItemHovered()) set_icon_tip("Make Host");
                    bx -= bw_i + bgap;
                    if (ol_button_u("##dm", "", bx, by, bw_i, bh_i, OLB_SECONDARY, true, OL_CHAT, LO_F_LABEL, 16)) {
                        dm_open_uid = pl.uid; snprintf(dm_open_name, sizeof dm_open_name, "%s", pl.name);
                    }
                    if (ImGui::IsItemHovered()) set_icon_tip("Chat");
                } else {
                    if (ol_button_u("##blk", "", bx, by, bw_i, bh_i, peer_blk[pi] ? OLB_DANGER : OLB_SECONDARY, true, OL_BLOCK, LO_F_LABEL, 16)) {
                        block_uid = pl.uid; snprintf(block_name, sizeof block_name, "%s", pl.name);
                    }
                    if (ImGui::IsItemHovered()) set_icon_tip(peer_blk[pi] ? "Unblock" : "Block chat & mic");
                    bx -= bw_i + bgap;
                    if (ol_button_u("##dm", "", bx, by, bw_i, bh_i, OLB_SECONDARY, true, OL_CHAT, LO_F_LABEL, 16)) {
                        dm_open_uid = pl.uid; snprintf(dm_open_name, sizeof dm_open_name, "%s", pl.name);
                    }
                    if (ImGui::IsItemHovered()) set_icon_tip("Chat");
                }
                ImGui::PopID();
            }
        }
        ImGui::SetCursorScreenPos(ol_P(0, total_list_h > 0 ? total_list_h : 1));
        ImGui::Dummy(ol_S(row_w, 4));
        g_ol_o = save_o;
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(5);
        if (icon_tip) ol_mini_tooltip(icon_tip, &tip_p0, &tip_p1);
        if (dm_open_uid || block_uid || mute_idx >= 0 || host_idx >= 0 || kick_idx >= 0 || ban_idx >= 0) {
            pthread_mutex_lock(&g_online_lock);
            if (dm_open_uid) { if (net_lobby_open_dm(dm_open_uid, dm_open_name)) s_active_dm_uid = dm_open_uid; }
            else if (block_uid) { net_lobby_toggle_block(block_uid, block_name); if (s_active_dm_uid == block_uid) s_active_dm_uid = 0; }
            else if (mute_idx >= 0) net_lobby_toggle_mic_mute(mute_idx);
            else if (host_idx >= 0) net_lobby_make_host(host_idx);
            else if (kick_idx >= 0) net_lobby_kick(kick_idx);
            else if (ban_idx >= 0) net_lobby_ban(ban_idx);
            pthread_mutex_unlock(&g_online_lock);
        }

        // Right top: Lobby ID box
        float ix = x + players_w + gap_col;
        float id_h = al_copy.is_private ? 136.0f : 112.0f;
        ol_panel_u(dl, ix, body_y, right_w, id_h, OLC_PANEL, OLC_LINE, 14);
        ol_text(dl, LO_F_SMALL, 12, ix + 22, body_y + 18, OLC_LILAC, "LOBBY ID");
        ol_text(dl, LO_F_H2, 26, ix + 22, body_y + 42, OLC_TEXT, al_copy.id);
        bool id_copied = (!s_active_copied_id.empty() && s_active_copied_id == al_copy.id && now < s_active_copied_until);
        if (ol_button_u("##al_copy_id", "", ix + right_w - 22 - 38, body_y + 40, 38, 38, OLB_SECONDARY, true,
                        id_copied ? OL_CHECK : OL_COPY, LO_F_LABEL, 14)) {
            SDL_SetClipboardText(al_copy.id);
            s_active_copied_id = al_copy.id; s_active_copied_until = now + 2.0;
        }
        if (al_copy.is_private) {
            ol_icon_u(dl, OL_LOCK, ix + 30, body_y + 104, 15, OLC_CORAL_HI);
            ol_text(dl, LO_F_BODY, 13, ix + 44, body_y + 104 - ol_tsz(LO_F_BODY, 13, "A").y / 2, OLC_SOFT, "Private lobby");
        }

        // Right bottom: Chat card (bottom matches Players card)
        float chat_y = body_y + id_h + 16.0f;
        float chat_h = (body_y + body_h) - chat_y;
        ol_panel_u(dl, ix, chat_y, right_w, chat_h, OLC_PANEL, OLC_LINE, 14);
        if (dm_count == 0) {
            ImVec2 ch_t = ol_text(dl, LO_F_H2, 18, ix + 20, chat_y + 14, OLC_TEXT, "Chat");
            float lock_x = ix + 20 + ch_t.x + 12;
            ol_icon_u(dl, OL_LOCK, lock_x + 6, chat_y + 14 + ch_t.y / 2, 13, OLC_GREEN);
            ol_text(dl, LO_F_SMALL, 11, lock_x + 18, chat_y + 14 + ch_t.y / 2 - ol_tsz(LO_F_SMALL, 11, "E").y / 2, OLC_GREEN, "Encrypted");
        } else {
            ImGui::SetCursorScreenPos(ol_P(ix + 14, chat_y + 12));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
            ImGui::BeginChild("##ol_ig_ctabs", ol_S(right_w - 28, 30), 0,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            ol_font_scale_widgets();
            if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)) {
                float mw = ImGui::GetIO().MouseWheel;
                float mwh = ImGui::GetIO().MouseWheelH;
                if (mw != 0.0f || mwh != 0.0f) {
                    float next_x = ImGui::GetScrollX() + (mwh != 0.0f ? -mwh : -mw) * 48.0f * u;
                    float max_x = ImGui::GetScrollMaxX();
                    if (next_x < 0.0f) next_x = 0.0f;
                    if (next_x > max_x) next_x = max_x;
                    ImGui::SetScrollX(next_x);
                }
            }
            ImDrawList *tdl = ImGui::GetWindowDrawList();
            uint64_t close_dm = 0;
            auto draw_ctab = [&](const char *tid, const char *lbl, bool act, int unread, bool closable, bool *closed) {
                ImVec2 p0 = ImGui::GetCursorScreenPos();
                ImVec2 lsz = ol_calc(LO_F_LABEL, 12.5f, lbl);
                float tw = lsz.x + (closable ? 36.0f : 20.0f) * u + (unread > 0 && !act ? 10.0f * u : 0.0f);
                float th = 26.0f * u;
                ImVec2 p1(p0.x + tw, p0.y + th);
                bool click = ImGui::InvisibleButton(tid, ImVec2(tw - (closable ? 18 * u : 0), th));
                bool hot = ImGui::IsItemHovered();
                if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                tdl->AddRectFilled(p0, p1, act ? IM_COL32(255, 137, 111, 44) : hot ? IM_COL32(255, 255, 255, 22) : IM_COL32(255, 255, 255, 10), 7 * u);
                if (act) tdl->AddRect(p0, p1, IM_COL32(255, 137, 111, 140), 7 * u, 0, 1.0f * u);
                tdl->AddText(LO_F_LABEL, ol_fpx(12.5f), ImVec2(p0.x + 10 * u, p0.y + (th - lsz.y) * 0.5f), act ? OLC_CORAL_HI : OLC_SOFT, lbl);
                if (unread > 0 && !act) tdl->AddCircleFilled(ImVec2(p0.x + 10 * u + lsz.x + 7 * u, p0.y + th * 0.5f), 3.4f * u, OLC_CORAL, 12);
                if (closable && closed) {
                    char cid[32]; snprintf(cid, sizeof cid, "%s_x", tid);
                    ImGui::SetCursorScreenPos(ImVec2(p1.x - 19 * u, p0.y));
                    *closed = ImGui::InvisibleButton(cid, ImVec2(19 * u, th));
                    bool xh = ImGui::IsItemHovered();
                    if (xh) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    ol_icon(tdl, OL_CLOSE, ImVec2(p1.x - 9.5f * u, p0.y + th * 0.5f), 9.5f * u, xh ? OLC_RED : OLC_MUTED);
                }
                ImGui::SetCursorScreenPos(ImVec2(p1.x + 6 * u, p0.y));
                return click;
            };
            if (draw_ctab("##ct_pub", "Public", s_active_dm_uid == 0, s_pub_unread ? 1 : 0, false, NULL)) s_active_dm_uid = 0;
            for (int ti = 0; ti < dm_count; ti++) {
                char tid[24]; snprintf(tid, sizeof tid, "##ct_dm_%d", ti);
                bool cl = false;
                if (draw_ctab(tid, dm_tabs[ti].peer_name, s_active_dm_uid == dm_tabs[ti].peer_uid, dm_tabs[ti].unread, true, &cl))
                    s_active_dm_uid = dm_tabs[ti].peer_uid;
                if (cl) close_dm = dm_tabs[ti].peer_uid;
            }
            ImGui::Dummy(ImVec2(1, 1));
            ImGui::EndChild();
            ImGui::PopStyleColor();
            if (close_dm) {
                pthread_mutex_lock(&g_online_lock); net_lobby_close_dm(close_dm); pthread_mutex_unlock(&g_online_lock);
                if (s_active_dm_uid == close_dm) s_active_dm_uid = 0;
            }
        }
        dl->AddLine(ol_P(ix + 16, chat_y + 46), ol_P(ix + right_w - 16, chat_y + 46), OLC_LINE, 1.0f * u);
        char active_dm_name[16] = "";
        for (int ti = 0; ti < dm_count; ti++)
            if (dm_tabs[ti].peer_uid == s_active_dm_uid) snprintf(active_dm_name, sizeof active_dm_name, "%s", dm_tabs[ti].peer_name);
        float msgs_y = chat_y + 52, msgs_h = chat_h - 52 - 56;
        ImGui::SetCursorScreenPos(ol_P(ix + 14, msgs_y));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.11f, 0.09f, 0.19f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.38f, 0.33f, 0.52f, 0.72f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(1.0f, 0.54f, 0.44f, 0.80f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(1.0f, 0.54f, 0.44f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6 * u);
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 4 * u);
        ImGui::BeginChild("##ol_ig_msgs", ol_S(right_w - 28, msgs_h), 0, ImGuiWindowFlags_None);
        ol_font_scale_widgets();
        ImGui::PushFont(LO_F_BODY);
        ImGui::PushTextWrapPos(0.0f);
        if (s_active_dm_uid != 0 && ccount == 0)
            ImGui::TextColored(ImVec4(0.725f, 0.682f, 0.800f, 1.0f), "Private encrypted chat with %s.", active_dm_name);
        for (int i = 0; i < ccount; i++) {
            if (chat[i].is_system) {
                ImGui::TextColored(ImVec4(0.725f, 0.682f, 0.800f, 1.0f), "%s", chat[i].text);
            } else {
                ImVec4 nc = chat[i].is_self ? ImVec4(1.0f, 0.776f, 0.561f, 1.0f) : ImVec4(0.741f, 0.682f, 1.0f, 1.0f);
                ImGui::TextColored(nc, "%s:", chat[i].sender);
                ImGui::SameLine(0, 5 * u);
                ImGui::TextWrapped("%s", chat[i].text);
            }
            ImGui::Dummy(ImVec2(0, 2 * u));
        }
        ImGui::PopTextWrapPos();
        if (ccount > s_last_chat_cnt || s_last_dm_tab != s_active_dm_uid) ImGui::SetScrollHereY(1.0f);
        s_last_chat_cnt = ccount; s_last_dm_tab = s_active_dm_uid;
        ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(5);

        bool dm_blocked = false;
        if (s_active_dm_uid != 0) {
            pthread_mutex_lock(&g_online_lock); dm_blocked = net_lobby_is_blocked(s_active_dm_uid); pthread_mutex_unlock(&g_online_lock);
        }
        bool chat_on = al_copy.chat_enabled && (s_active_dm_uid == 0 || !dm_blocked);
        char dm_hint[48]; snprintf(dm_hint, sizeof dm_hint, "Message %s...", active_dm_name[0] ? active_dm_name : "player");
        float iy = chat_y + chat_h - 46, in_w = chat_on ? (right_w - 28 - 46) : (right_w - 28);
        ImGui::SetCursorScreenPos(ol_P(ix + 14, iy));
        ImGui::BeginDisabled(!chat_on);
        bool enter_send = ol_input_styled("##ol_ig_chatin", s_chat_in, sizeof s_chat_in, ImGuiInputTextFlags_EnterReturnsTrue,
                                          !al_copy.chat_enabled ? "Chat is disabled by host"
                                          : !chat_on ? "Player is blocked"
                                          : s_active_dm_uid == 0 ? "Type a message..." : dm_hint,
                                          "Chat", in_w * u, 36 * u);
        ImGui::EndDisabled();
        bool do_send = chat_on && enter_send;
        if (chat_on && ol_button_u("##ol_ig_send", "", ix + 14 + in_w + 8, iy, 38, 36, OLB_PRIMARY, true, OL_SEND, LO_F_LABEL, 14))
            do_send = true;
        if (do_send && s_chat_in[0]) {
            pthread_mutex_lock(&g_online_lock);
            bool ok = (s_active_dm_uid == 0) ? net_lobby_send_chat(s_chat_in) : net_lobby_send_dm(s_active_dm_uid, s_chat_in);
            pthread_mutex_unlock(&g_online_lock);
            if (ok) s_chat_in[0] = 0;
        }
        {
            char sbuf[256];
            ImU32 scol = s_status_msg.empty() ? OLC_GREEN : (s_status_err ? OLC_RED : OLC_GREEN);
            if (s_status_msg.empty()) snprintf(sbuf, sizeof sbuf, "In lobby: %s (%s) \xC2\xB7 Encrypted chat", al_copy.name, al_copy.id);
            else snprintf(sbuf, sizeof sbuf, "%s", s_status_msg.c_str());
            float sy_b = H_ - status_h + 6;
            dl->AddCircleFilled(ol_P(x + 6, sy_b + 8), 3.8f * u, scol, 12);
            ol_text(dl, LO_F_BODY, 13, x + 16, sy_b, scol == OLC_GREEN ? OLC_SOFT : OLC_RED, sbuf);
        }

        if (s_open_edit) { ImGui::OpenPopup("##ig_edit_pop"); s_open_edit = false; }
        if (s_open_exit) { ImGui::OpenPopup("##ig_exit_pop"); s_open_exit = false; }
        if (s_open_report) { ImGui::OpenPopup("##ig_rep_pop"); s_open_report = false; }
        render_create_edit_modal("##ig_edit_pop", true);
        render_report_modal("##ig_rep_pop");
        if (ol_begin_modal("##ig_exit_pop", 420.0f)) {
            float s = g_ol_u;
            bool x_closed = ol_modal_header("Leave Lobby?", OLC_CORAL_HI, NULL);
            float cw = ImGui::GetContentRegionAvail().x;
            ol_font_scale_widgets();
            ImGui::PushFont(LO_F_BODY);
            ImGui::TextWrapped("Are you sure you want to leave \"%s\"?", al_copy.name);
            ImGui::PopFont();
            ImGui::Dummy(ImVec2(0, 14 * s));
            float abw = (cw - 12 * s) * 0.5f;
            if (ol_modal_btn("##ex_yes", "Leave", abw, 42 * s, true)) {
                std::string left_name = al_copy.name, left_id = al_copy.id;
                pthread_mutex_lock(&g_online_lock); net_lobby_leave(); pthread_mutex_unlock(&g_online_lock);
                s_status_msg = "Left lobby \"" + left_name + "\" (" + left_id + ")";
                s_status_err = false;
                s_active_dm_uid = 0; ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine(0, 12 * s);
            if (ol_modal_btn("##ex_no", "Cancel", abw, 42 * s, false) || x_closed ||
                (!ui_text_busy() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))))
                ImGui::CloseCurrentPopup();
            ol_end_modal();
        }
        return;
    }

    // ---- Lobby Browser Listing (1:1 copy of launcher)
    std::vector<int> filtered;
    std::string fid_q = ol_trim(s_fid);
    for (char &c : fid_q) if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    int flv = atoi(s_flvl); if (flv < 1 || flv > 100) flv = 0;
    for (int i = 0; i < raw_count; i++) {
        const NetLobbyInfo &l = raw_lobbies[i];
        bool blk = false;
        for (const auto &b : s_blocked_ids) if (b == l.id) { blk = true; break; }
        if (blk) continue;
        if (s_ftype >= 0 && l.type != s_ftype) continue;
        if (s_fvis == 0 && l.is_private) continue;
        if (s_fvis == 1 && !l.is_private) continue;
        if (!fid_q.empty() && strstr(l.id, fid_q.c_str()) == NULL) continue;
        if (s_fmission > 0) {
            int lm = (l.type == 2 || l.free_for_all) ? 0 : l.mission_req;
            if (lm > s_fmission) continue;
        }
        if (s_frank >= 0 && l.star_req > s_frank) continue;
        if (flv > 0 && (l.level_cap == 0 || l.level_cap > flv)) continue;
        if (s_fchat && !l.chat_enabled) continue;
        if (s_fmic && (l.type == 2 || !l.mic_enabled)) continue;
        filtered.push_back(i);
    }
    if (s_fmission > 0 || s_frank >= 0 || flv > 0) {
        std::stable_sort(filtered.begin(), filtered.end(), [&](int a, int b) {
            const NetLobbyInfo &la = raw_lobbies[a], &lb = raw_lobbies[b];
            if (s_fmission > 0) {
                int ma = (la.type == 2 || la.free_for_all) ? 0 : (int)la.mission_req;
                int mb = (lb.type == 2 || lb.free_for_all) ? 0 : (int)lb.mission_req;
                if (ma != mb) return ma > mb;
            }
            if (s_frank >= 0 && la.star_req != lb.star_req) return la.star_req > lb.star_req;
            if (flv > 0 && la.level_cap != lb.level_cap) return la.level_cap > lb.level_cap;
            return false;
        });
    }
    int total = (int)filtered.size();
    int total_pages = (total + 9) / 10; if (total_pages < 1) total_pages = 1;
    if (s_page >= total_pages) s_page = total_pages - 1;
    if (s_page < 0) s_page = 0;

    ImVec2 ts = ol_text(dl, LO_F_H1, 34, x, y + 2, OLC_TEXT, "Online Multiplayer");
    char cnt[48]; snprintf(cnt, sizeof cnt, total == 1 ? "1 lobby" : "%d lobbies", total);
    float cnt_w = ol_tsz(LO_F_LABEL, 13, cnt).x + 24;
    dl->AddRectFilled(ol_P(x + ts.x + 14, y + ts.y / 2 - 11), ol_P(x + ts.x + 14 + cnt_w, y + ts.y / 2 + 15), IM_COL32(189, 174, 255, 40), 13 * u);
    ol_text(dl, LO_F_LABEL, 13, x + ts.x + 26, y + ts.y / 2 + 2 - ol_tsz(LO_F_LABEL, 13, cnt).y / 2, IM_COL32(127, 230, 224, 255), cnt);

    bool filter_active = s_ftype >= 0 || s_fvis >= 0 || !fid_q.empty() || s_fmission > 0 || s_frank >= 0 || flv > 0 || s_fchat || s_fmic;
    float bw_f = fmaxf(104, btn_w("Filter", 14, 40)), bw_r = fmaxf(116, btn_w("Refresh", 14, 40)), bw_c = fmaxf(112, btn_w("Create", 14, 40));
    float rx = x + w - bw_f;
    if (ol_button_u("##ol_flt", "Filter", rx, y + 3, bw_f, 40, OLB_SECONDARY, true, OL_FILTER, LO_F_LABEL, 14)) s_open_filter = true;
    if (filter_active) dl->AddCircleFilled(ol_P(rx + bw_f - 10, y + 11), 4 * u, OLC_CORAL);
    rx -= bw_r + 8;
    if (ol_button_u("##ol_ref", "Refresh", rx, y + 3, bw_r, 40, OLB_SECONDARY, true, OL_REFRESH, LO_F_LABEL, 14)) {
        pthread_mutex_lock(&g_online_lock); net_lobby_refresh(); pthread_mutex_unlock(&g_online_lock);
    }
    rx -= bw_c + 8;
    if (ol_button_u("##ol_cr", "Create", rx, y + 3, bw_c, 40, OLB_PRIMARY, true, OL_PLUS, LO_F_LABEL, 14)) {
        s_cr_name[0] = 0; s_cr_pass[0] = 0; s_cr_lvl[0] = 0;
        s_cr_maxp = 4; snprintf(s_cr_maxp_buf, sizeof s_cr_maxp_buf, "4");
        s_cr_type = 0; s_cr_priv = false; s_cr_ffa = false; s_cr_stars = true; s_cr_chat = true; s_cr_mic = false;
        s_cr_err.clear(); s_edit_from_promote = false; s_open_create = true;
    }

    float col_lock = 14, col_name = 40, col_type = w * 0.23f, col_req = w * 0.31f;
    float col_host = w * 0.45f, col_feat = w * 0.57f, col_id = w * 0.66f, col_pl = w * 0.78f;
    float hdr_y = y + 52;
    if (!refreshing && total > 0) {
        ol_text(dl, LO_F_SMALL, 11, x + col_name, hdr_y, OLC_MUTED, "LOBBY");
        ol_text(dl, LO_F_SMALL, 11, x + col_type, hdr_y, OLC_MUTED, "TYPE");
        ol_text(dl, LO_F_SMALL, 11, x + col_req, hdr_y, OLC_MUTED, "REQUIREMENT");
        ol_text(dl, LO_F_SMALL, 11, x + col_host, hdr_y, OLC_MUTED, "HOST");
        ol_text(dl, LO_F_SMALL, 11, x + col_feat, hdr_y, OLC_MUTED, "FEATURES");
        ol_text(dl, LO_F_SMALL, 11, x + col_id, hdr_y, OLC_MUTED, "LOBBY ID");
        ol_text(dl, LO_F_SMALL, 11, x + col_pl, hdr_y, OLC_MUTED, "PLAYERS");
        ol_text(dl, LO_F_SMALL, 11, x + w - 16 - ol_tsz(LO_F_SMALL, 11, "ACTIONS").x, hdr_y, OLC_MUTED, "ACTIONS");
    }

    float list_y = hdr_y + 22, footer_h = 44, status_h = 26.0f;
    float list_h = fmaxf(120, H_ - status_h - 6 - footer_h - 8 - list_y);
    if (refreshing) {
        float cx = x + w * 0.5f, cy = list_y + list_h * 0.45f;
        float phase = (float)fmod(now * 3.0, 3.0);
        for (int d = 0; d < 3; d++) {
            float dist = fabsf(phase - d), lift = dist < 0.7f ? (1.0f - dist / 0.7f) : 0.0f;
            float dh = 12.0f + 16.0f * lift;
            dl->AddRectFilled(ol_P(cx + (d - 1) * 22 - 4.5f, cy - dh * 0.5f),
                              ol_P(cx + (d - 1) * 22 + 4.5f, cy + dh * 0.5f),
                              IM_COL32(255, 198, 143, 180 + (int)(75 * lift)), 4.5f * u);
        }
        ImVec2 lt = ol_tsz(LO_F_BODY, 14, "Scanning local LAN...");
        ol_text(dl, LO_F_BODY, 14, cx - lt.x * 0.5f, cy + 24, OLC_MUTED, "Scanning local LAN...");
    } else if (total == 0) {
        const char *e1 = filter_active ? "No lobbies match your current filter." : "No lobbies found";
        const char *e2 = filter_active ? "" : "Create a lobby above, or connect with friends on a private network (ZeroTier, Tailscale, Radmin).";
        ImVec2 s1 = ol_tsz(LO_F_H2, 20, e1), s2 = e2[0] ? ol_tsz(LO_F_BODY, 14, e2) : ImVec2(0, 0);
        float th_e = s1.y + (e2[0] ? 10 + s2.y : 0);
        float cy0 = list_y + (list_h - th_e) * 0.5f;
        ol_text(dl, LO_F_H2, 20, x + (w - s1.x) * 0.5f, cy0, OLC_TEXT, e1);
        if (e2[0]) ol_text(dl, LO_F_BODY, 14, x + (w - s2.x) * 0.5f, cy0 + s1.y + 10, OLC_MUTED, e2);
    } else {
        int start = s_page * 10, end = start + 10; if (end > total) end = total;
        ImGui::SetCursorScreenPos(ol_P(x, list_y));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0.11f, 0.09f, 0.19f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, ImVec4(0.38f, 0.33f, 0.52f, 0.72f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, ImVec4(1.0f, 0.54f, 0.44f, 0.80f));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, ImVec4(1.0f, 0.54f, 0.44f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6 * u);
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 4 * u);
        ImGui::BeginChild("##ol_ig_list", ol_S(w, list_h), 0, ImGuiWindowFlags_NavFlattened);
        ImDrawList *cl = ImGui::GetWindowDrawList();
        ImVec2 save_o = g_ol_o;
        float rh = 44, rgap = 4;
        float rw = (end - start) * (rh + rgap) > list_h ? w - 12 : w - 2;
        for (int r = start; r < end; r++) {
            int idx = filtered[r];
            const NetLobbyInfo &l = raw_lobbies[idx];
            g_ol_o = ol_P(x, list_y + (r - start) * (rh + rgap) - ImGui::GetScrollY() / u);
            ImGui::SetCursorScreenPos(g_ol_o);
            ol_panel_u(cl, 0, 0, rw, rh, OLC_PANEL, OLC_LINE, 10);
            if (l.is_private) ol_icon_u(cl, OL_LOCK, col_lock + 6, rh / 2, 15, OLC_CORAL_HI);
            float name_max = col_type - col_name - (l.report_count > 2 ? 52 : 12);
            cl->PushClipRect(ol_P(col_name, 0), ol_P(col_name + name_max, rh), true);
            ImVec2 nsz = ol_text(cl, LO_F_LABEL, 14, col_name, (rh - ol_tsz(LO_F_LABEL, 14, "A").y) / 2, OLC_TEXT, l.name);
            cl->PopClipRect();
            if (l.report_count > 2) {
                char rb[12]; snprintf(rb, sizeof rb, l.report_count >= 5 ? "5+" : "%u", l.report_count);
                ImVec2 rlsz = ol_tsz(LO_F_SMALL, 11, rb);
                float wrx = col_name + fminf(nsz.x, name_max) + 8;
                float wrw = 20.0f + rlsz.x + 8.0f;
                float wry = (rh - 22) / 2;
                ImVec2 mp = ImGui::GetIO().MousePos;
                ImVec2 wp0 = ol_P(wrx, wry), wp1 = ol_P(wrx + wrw, wry + 22);
                bool whot = (mp.x >= wp0.x && mp.x <= wp1.x && mp.y >= wp0.y && mp.y <= wp1.y);
                cl->AddRectFilled(wp0, wp1, whot ? IM_COL32(255, 116, 120, 80) : IM_COL32(255, 116, 120, 42), 9 * u);
                ol_icon_u(cl, OL_WARN, wrx + 10.5f, rh / 2, 12.0f, OLC_RED);
                ol_text(cl, LO_F_SMALL, 11, wrx + 20.0f, (rh - rlsz.y) / 2, OLC_RED, rb);
                if (whot) {
                    char rt[48], s1[192] = "", s2[192] = "";
                    snprintf(rt, sizeof rt, l.report_count >= 5 ? "5+ reports on this lobby" : "%u reports on this lobby", l.report_count);
                    int added = 0; size_t o1 = 0, o2 = 0;
                    for (int ri = 0; ri < 5; ri++) {
                        if (!l.report_reasons[ri]) continue;
                        if (added < 2) o1 += snprintf(s1 + o1, sizeof s1 - o1, "%s\xE2\x80\xA2 %s (%u)", o1 ? "   " : "", k_rep_reasons[ri], l.report_reasons[ri]);
                        else o2 += snprintf(s2 + o2, sizeof s2 - o2, "%s\xE2\x80\xA2 %s (%u)", o2 ? "   " : "", k_rep_reasons[ri], l.report_reasons[ri]);
                        added++;
                    }
                    if (!o1) snprintf(s1, sizeof s1, "\xE2\x80\xA2 Reported by multiple players");
                    ImVec2 rp0 = ol_P(wrx, 6), rp1 = ol_P(wrx + wrw, rh - 6);
                    ol_tooltip(rt, s1, s2[0] ? s2 : NULL, l.report_count >= 5 ? "and more..." : NULL, &rp0, &rp1);
                }
            }
            const char *tl = ltype_lbl(l.type);
            ImVec2 tsz = ol_tsz(LO_F_LABEL, 12, tl);
            cl->AddRectFilled(ol_P(col_type, (rh - 22) / 2), ol_P(col_type + tsz.x + 20, (rh + 22) / 2), ltype_bg(l.type), 11 * u);
            ol_text(cl, LO_F_LABEL, 12, col_type + 10, (rh - tsz.y) / 2, ltype_fg(l.type), tl);

            char req_buf[64] = ""; size_t rq = 0;
            if (l.type == 2 || l.free_for_all || l.mission_req == 0) rq += snprintf(req_buf + rq, sizeof req_buf - rq, "FFA");
            else rq += snprintf(req_buf + rq, sizeof req_buf - rq, "M#%u", l.mission_req);
            if (l.level_cap > 0) rq += snprintf(req_buf + rq, sizeof req_buf - rq, " \xC2\xB7 Lv.%u", l.level_cap);
            if (l.enforce_stars) rq += snprintf(req_buf + rq, sizeof req_buf - rq, " \xC2\xB7 \xE2\x98\x85%u", l.star_req);
            ImVec2 rsz = ol_text(cl, LO_F_BODY, 13, col_req, (rh - ol_tsz(LO_F_BODY, 13, "A").y) / 2, OLC_SOFT, req_buf);
            if (l.type != 2 && !l.free_for_all && l.mission_req >= 1 && l.mission_req <= 27) {
                float ix_ic = col_req + rsz.x + 12;
                ImVec2 mp = ImGui::GetIO().MousePos, ic_s = ol_P(ix_ic, rh / 2);
                bool ihot = fabsf(mp.x - ic_s.x) <= 10 * u && fabsf(mp.y - ic_s.y) <= 10 * u;
                ol_icon_u(cl, OL_INFO, ix_ic, rh / 2, 14, ihot ? OLC_CORAL_HI : OLC_LILAC);
                if (ihot) {
                    char tt[96], s1[96], s2[96] = "";
                    snprintf(tt, sizeof tt, "Mission %u: %s", l.mission_req, launcher_pla_mission_title(l.mission_req));
                    snprintf(s1, sizeof s1, "Only players on Mission %u or earlier can join.", l.mission_req);
                    size_t o2 = 0;
                    if (l.level_cap > 0) o2 += snprintf(s2 + o2, sizeof s2 - o2, "Lv. %u cap (Party & Boxes)", l.level_cap);
                    if (l.enforce_stars) o2 += snprintf(s2 + o2, sizeof s2 - o2, "%sMax Galaxy Rank: \xE2\x98\x85%u", o2 ? "  \xC2\xB7  " : "", l.star_req);
                    ImVec2 ip0 = ol_P(ix_ic - 10, 6), ip1 = ol_P(ix_ic + 10, rh - 6);
                    ol_tooltip(tt, s1, s2[0] ? s2 : NULL, NULL, &ip0, &ip1);
                }
            }
            cl->PushClipRect(ol_P(col_host, 0), ol_P(col_feat - 10, rh), true);
            ol_text(cl, LO_F_BODY, 14, col_host, (rh - ol_tsz(LO_F_BODY, 14, "A").y) / 2, OLC_SOFT, l.host_display);
            cl->PopClipRect();
            {
                bool f_chat = l.chat_enabled;
                bool f_mic = (l.type != 2) && l.mic_enabled;
                ImVec2 mp = ImGui::GetIO().MousePos;
                float cx_ch = col_feat + 14, cy_ch = rh / 2;
                ol_icon_u(cl, f_chat ? OL_CHAT : OL_CHAT_OFF, cx_ch, cy_ch, 16, f_chat ? OLC_GREEN : OLC_RED);
                ImVec2 ch_p0 = ol_P(cx_ch - 10, 6), ch_p1 = ol_P(cx_ch + 10, rh - 6);
                if (mp.x >= ch_p0.x && mp.x <= ch_p1.x && mp.y >= ch_p0.y && mp.y <= ch_p1.y)
                    ol_mini_tooltip(f_chat ? "Chat enabled" : "Chat disabled", &ch_p0, &ch_p1);
                float cx_mc = col_feat + 42, cy_mc = rh / 2;
                ol_icon_u(cl, f_mic ? OL_MIC : OL_MIC_OFF, cx_mc, cy_mc, 16, f_mic ? OLC_GREEN : OLC_RED);
                ImVec2 mc_p0 = ol_P(cx_mc - 10, 6), mc_p1 = ol_P(cx_mc + 10, rh - 6);
                if (mp.x >= mc_p0.x && mp.x <= mc_p1.x && mp.y >= mc_p0.y && mp.y <= mc_p1.y)
                    ol_mini_tooltip(f_mic ? "Mic enabled" : "Mic disabled", &mc_p0, &mc_p1);
            }
            ImVec2 idsz = ol_text(cl, LO_F_LABEL, 13, col_id, (rh - ol_tsz(LO_F_LABEL, 13, "A").y) / 2, OLC_LILAC, l.id);
            bool lcop = (!s_list_copied_id.empty() && s_list_copied_id == l.id && now < s_list_copied_until);
            ImGui::PushID(5000 + r);
            if (ol_button_u("##cp", "", col_id + idsz.x + 6, (rh - 24) / 2, 24, 24, OLB_GHOST, true, lcop ? OL_CHECK : OL_COPY, LO_F_LABEL, 12)) {
                SDL_SetClipboardText(l.id); s_list_copied_id = l.id; s_list_copied_until = now + 2.0;
            }
            ol_icon_u(cl, OL_USERS, col_pl + 9, rh / 2, 16, OLC_MUTED);
            char pc[24]; snprintf(pc, sizeof pc, "%u/%u", l.current, l.max_players);
            ol_text(cl, LO_F_BODY, 14, col_pl + 24, (rh - ol_tsz(LO_F_BODY, 14, "A").y) / 2, OLC_TEXT, pc);

            float bx = rw - 10 - 34, by = (rh - 30) / 2;
            if (ol_button_u("##blk", "", bx, by, 34, 30, OLB_DANGER, true, OL_BLOCK, LO_F_LABEL, 14)) {
                s_blocked_ids.push_back(l.id);
                s_status_msg = std::string("Blocked lobby \"") + l.name + "\" (" + l.id + ")";
                s_status_err = false;
            }
            if (ImGui::IsItemHovered()) ol_mini_tooltip("Hide lobby");
            bx -= 40;
            if (joined_hist[idx] && !rep_hist[idx]) {
                if (ol_button_u("##rep", "", bx, by, 34, 30, OLB_DANGER, true, OL_FLAG, LO_F_LABEL, 14)) {
                    s_rep_target = l; s_rep_reason = -1; s_rep_err.clear(); s_open_report = true;
                }
                if (ImGui::IsItemHovered()) ol_mini_tooltip("Report lobby");
                bx -= 40;
            }
            if (ol_button_u("##join", "", bx, by, 34, 30, OLB_SECONDARY, l.current < l.max_players, OL_JOIN, LO_F_LABEL, 14)) {
                if (l.is_private) { s_join_target = l; s_join_pass[0] = 0; s_join_err.clear(); s_open_join = true; }
                else {
                    pthread_mutex_lock(&g_online_lock);
                    net_lobby_join(&l, prof_name, prof_tid, "", prof_mission, prof_maxlv, prof_rank, prof_valid, prof_pchk, prof_pchk_n);
                    pthread_mutex_unlock(&g_online_lock);
                }
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ol_mini_tooltip(l.current < l.max_players ? "Join lobby" : "Lobby full");
            ImGui::PopID();
        }
        g_ol_o = save_o;
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(5);

        float fy = H_ - status_h - 6 - footer_h;
        ol_panel_u(dl, x, fy, w, footer_h, IM_COL32(37, 32, 57, 175), OLC_LINE, 10);
        char range_t[64]; snprintf(range_t, sizeof range_t, "Showing %d\xE2\x80\x93%d of %d", start + 1, end, total);
        ol_text(dl, LO_F_BODY, 13, x + 16, fy + (footer_h - ol_tsz(LO_F_BODY, 13, "A").y) / 2, OLC_MUTED, range_t);
        float pbtn_w = 88, pbtn_h = 30, pby = fy + (footer_h - pbtn_h) / 2, prx = x + w - 12 - pbtn_w;
        if (ol_button_u("##ol_nx", "Next", prx, pby, pbtn_w, pbtn_h, OLB_SECONDARY, s_page + 1 < total_pages, OL_CHEV_R, LO_F_LABEL, 13)) s_page++;
        char pgt[32]; snprintf(pgt, sizeof pgt, "Page %d / %d", s_page + 1, total_pages);
        prx -= ol_tsz(LO_F_LABEL, 13, pgt).x + 22;
        ol_text(dl, LO_F_LABEL, 13, prx + 4, fy + (footer_h - ol_tsz(LO_F_LABEL, 13, "A").y) / 2, OLC_TEXT, pgt);
        prx -= pbtn_w + 12;
        if (ol_button_u("##ol_pv", "Prev", prx, pby, pbtn_w, pbtn_h, OLB_SECONDARY, s_page > 0, OL_CHEV_L, LO_F_LABEL, 13)) s_page--;
    }
    {
        const char *stxt = s_status_msg.empty() ? "LAN / private virtual-LAN discovery active" : s_status_msg.c_str();
        ImU32 scol = s_status_msg.empty() ? OLC_LILAC : (s_status_err ? OLC_RED : OLC_GREEN);
        float sy_b = H_ - status_h + 6;
        dl->AddCircleFilled(ol_P(x + 6, sy_b + 8), 3.8f * u, scol, 12);
        ol_text(dl, LO_F_BODY, 13, x + 16, sy_b, scol == OLC_RED ? OLC_RED : OLC_SOFT, stxt);
    }

    if (s_open_create) { ImGui::OpenPopup("##ig_create_pop"); s_open_create = false; }
    if (s_open_filter) { ImGui::OpenPopup("##ig_filter_pop"); s_open_filter = false; }
    if (s_open_join) { ImGui::OpenPopup("##ig_join_pop"); s_open_join = false; }
    if (s_open_report) { ImGui::OpenPopup("##ig_lrep_pop"); s_open_report = false; }
    if (s_open_banned) { ImGui::OpenPopup("##ig_ban_pop"); s_open_banned = false; }

    render_create_edit_modal("##ig_create_pop", false);
    render_report_modal("##ig_lrep_pop");
    if (ol_begin_modal("##ig_join_pop", 420.0f)) {
        float s = g_ol_u;
        char jsub[128]; snprintf(jsub, sizeof jsub, "%s  (%s)  \xC2\xB7  Host: %s  \xC2\xB7  %u/%u",
                                 s_join_target.name, s_join_target.id, s_join_target.host_display, s_join_target.current, s_join_target.max_players);
        bool x_closed = ol_modal_header("Private Lobby", OLC_CORAL_HI, jsub);
        float cw = ImGui::GetContentRegionAvail().x;
        ol_field_label("Enter password");
        bool enter = ol_input_styled("##jp_pw", s_join_pass, sizeof s_join_pass, ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue,
                                     "Lobby password", "Password", cw, 40 * s);
        if (!s_join_err.empty()) {
            ImGui::Dummy(ImVec2(0, 6 * s));
            ol_font_scale_widgets();
            ImGui::PushFont(LO_F_SMALL); ImGui::TextColored(ImVec4(1.0f, 0.541f, 0.439f, 1.0f), "%s", s_join_err.c_str()); ImGui::PopFont();
        }
        ImGui::Dummy(ImVec2(0, 14 * s));
        float abw = (cw - 12 * s) * 0.5f;
        if (enter || ol_modal_btn("##jp_ok", "Join", abw, 42 * s, true)) {
            std::string pw = ol_trim(s_join_pass);
            if (pw.empty()) s_join_err = "Please enter the password.";
            else {
                pthread_mutex_lock(&g_online_lock);
                net_lobby_join(&s_join_target, prof_name, prof_tid, pw.c_str(), prof_mission, prof_maxlv, prof_rank, prof_valid, prof_pchk, prof_pchk_n);
                pthread_mutex_unlock(&g_online_lock);
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine(0, 12 * s);
        if (ol_modal_btn("##jp_no", "Cancel", abw, 42 * s, false) || x_closed || (!ui_text_busy() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))))
            ImGui::CloseCurrentPopup();
        ol_end_modal();
    }
    if (ol_begin_modal("##ig_filter_pop", 428.0f)) {
        float s = g_ol_u;
        bool x_closed = ol_modal_header("Filter Lobbies", OLC_CORAL_HI, NULL);
        float cw = ImGui::GetContentRegionAvail().x, hw = (cw - 12 * s) * 0.5f;
        static const char *const k_ft[] = { "All", "Casual", "PvP", "Trade" };
        static const char *const k_fv[] = { "All", "Public", "Private" };
        int ft = s_ftype + 1, fv = s_fvis + 1, fr = s_frank + 1;
        static char mission_buf[28][72]; static const char *mission_ptrs[28]; static bool m_init = false;
        if (!m_init) {
            snprintf(mission_buf[0], sizeof mission_buf[0], "Any mission"); mission_ptrs[0] = mission_buf[0];
            for (int m = 1; m <= 27; m++) { snprintf(mission_buf[m], sizeof mission_buf[m], "M#%d \xE2\x80\x94 %s", m, launcher_pla_mission_title(m)); mission_ptrs[m] = mission_buf[m]; }
            m_init = true;
        }
        static const char *const k_ranks[12] = { "Any rank", "\xE2\x98\x85" "0 Stars", "\xE2\x98\x85" "1 Star", "\xE2\x98\x85" "2 Stars", "\xE2\x98\x85" "3 Stars",
                                                 "\xE2\x98\x85" "4 Stars", "\xE2\x98\x85" "5 Stars", "\xE2\x98\x85" "6 Stars", "\xE2\x98\x85" "7 Stars", "\xE2\x98\x85" "8 Stars", "\xE2\x98\x85" "9 Stars", "\xE2\x98\x85" "10 Stars" };
        ImGui::BeginGroup(); ol_field_label("Type"); if (ol_dropdown("##ft_t", k_ft, 4, &ft, hw, 40 * s)) { s_ftype = ft - 1; s_page = 0; } ImGui::EndGroup();
        ImGui::SameLine(0, 12 * s);
        ImGui::BeginGroup(); ol_field_label("Visibility"); if (ol_dropdown("##ft_v", k_fv, 3, &fv, hw, 40 * s)) { s_fvis = fv - 1; s_page = 0; } ImGui::EndGroup();
        ImGui::Dummy(ImVec2(0, 10 * s));
        ol_field_label("Mission (shows selected & lower)");
        if (ol_dropdown("##ft_m", mission_ptrs, 28, &s_fmission, cw, 40 * s)) s_page = 0;
        ImGui::Dummy(ImVec2(0, 10 * s));
        ImGui::BeginGroup(); ol_field_label("Galaxy Rank (\xE2\x89\xA4)"); if (ol_dropdown("##ft_r", k_ranks, 12, &fr, hw, 40 * s)) { s_frank = fr - 1; s_page = 0; } ImGui::EndGroup();
        ImGui::SameLine(0, 12 * s);
        ImGui::BeginGroup(); ol_field_label("Level cap (\xE2\x89\xA4 1\xE2\x80\x93" "100)");
        if (ol_input_styled("##ft_lv", s_flvl, sizeof s_flvl, ImGuiInputTextFlags_CharsDecimal, "Any (1\xE2\x80\x93" "100)", "Level cap", hw, 40 * s)) {
            if (atoi(s_flvl) > 100) snprintf(s_flvl, sizeof s_flvl, "100");
            else if (s_flvl[0] == '0') s_flvl[0] = 0;
            s_page = 0;
        }
        ImGui::EndGroup();
        ImGui::Dummy(ImVec2(0, 10 * s));
        ol_field_label("Lobby ID");
        if (ol_input_styled("##ft_id", s_fid, sizeof s_fid, ImGuiInputTextFlags_CharsUppercase, "e.g. H7K2P9", "Lobby ID", cw, 40 * s)) s_page = 0;
        ImGui::Dummy(ImVec2(0, 10 * s));
        if (ol_checkbox("##ft_chat", "Chat enabled", &s_fchat)) s_page = 0;
        ImGui::SameLine(0, 18 * s);
        if (ol_checkbox("##ft_mic", "Mic enabled", &s_fmic)) s_page = 0;
        ImGui::Dummy(ImVec2(0, 14 * s));
        if (ol_modal_btn("##ft_clr", "Clear", hw, 42 * s, false)) {
            s_ftype = -1; s_fvis = -1; s_fmission = 0; s_frank = -1; s_flvl[0] = 0; s_fid[0] = 0; s_fchat = false; s_fmic = false; s_page = 0;
        }
        ImGui::SameLine(0, 12 * s);
        if (ol_modal_btn("##ft_ok", "Apply", hw, 42 * s, true) || x_closed || (!ui_text_busy() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))))
            ImGui::CloseCurrentPopup();
        ol_end_modal();
    }
    if (ol_begin_modal("##ig_ban_pop", 400.0f)) {
        float s = g_ol_u;
        bool x_closed = ol_modal_header("Banned", OLC_RED, NULL);
        float cw = ImGui::GetContentRegionAvail().x;
        ol_font_scale_widgets();
        ImGui::PushFont(LO_F_BODY); ImGui::TextColored(ImVec4(0.878f, 0.843f, 0.910f, 1.0f), "You are banned from this lobby."); ImGui::PopFont();
        ImGui::Dummy(ImVec2(0, 14 * s));
        if (ol_modal_btn("##bn_ok", "OK", cw, 42 * s, true) || x_closed ||
            (!ui_text_busy() && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_Enter, false))))
            ImGui::CloseCurrentPopup();
        ol_end_modal();
    }
}

static void tab_audio(void) {
    opt_begin("##audio", ImGui::GetFontSize() / 34);
    opt_section("Voice Chat (Online)");
    if (opt_toggle("Microphone", &g_settings.mic_enabled, false,
                   "Enable your microphone for Online voice chat. Always disabled in Trade lobbies."))
        settings_save();
    int vmode = g_settings.mic_push_to_talk ? 1 : 0;
    const char *vmodes[] = { "Open mic", "Push-to-talk" };
    if (opt_choice("Voice mode", &vmode, vmodes, 2, 0,
                   "Choose Open mic to talk normally whenever your mic is on, or Push-to-talk to transmit only while holding a key.")) {
        g_settings.mic_push_to_talk = (vmode == 1);
        if (!g_settings.mic_push_to_talk && g_voice_capture == 1) g_voice_capture = 0;
        settings_save();
    }
    int dev_n = net_voice_device_count();
    if (dev_n > 16) dev_n = 16;
    const char *dev_ptrs[16];
    for (int i = 0; i < dev_n; i++) dev_ptrs[i] = net_voice_device_name(i);
    int dev_idx = net_voice_device_index_by_name(g_settings.mic_device);
    if (opt_choice("Input device", &dev_idx, dev_ptrs, dev_n, 0,
                   "Choose your microphone with the arrows. Auto uses your system default recording device.")) {
        if (dev_idx == 0) g_settings.mic_device[0] = 0;
        else snprintf(g_settings.mic_device, sizeof g_settings.mic_device, "%s", net_voice_device_name(dev_idx));
        settings_save();
    }
    const char *tkn = (g_voice_capture == 2) ? "Press any key..." : SDL_GetScancodeName((SDL_Scancode)g_settings.mic_toggle_key);
    if (opt_action("Mic on/off key", (tkn && *tkn) ? tkn : "M",
                   "Press this key to quickly toggle your microphone on or off. Click or press A to rebind, Esc cancels."))
        g_voice_capture = (g_voice_capture == 2) ? 0 : 2;
    if (g_settings.mic_push_to_talk) {
        const char *kn = (g_voice_capture == 1) ? "Press any key..." : SDL_GetScancodeName((SDL_Scancode)g_settings.ptt_key);
        if (opt_action("Push-to-talk key", (kn && *kn) ? kn : "V",
                       "Hold this key in an Online lobby (when mic is enabled) to talk. Click or press A to rebind, Esc cancels."))
            g_voice_capture = (g_voice_capture == 1) ? 0 : 1;
    }
    if (opt_button("Refresh microphones", "Re-scan connected recording devices."))
        net_voice_refresh_devices();

    opt_section("Sound");
    float pct = roundf(g_settings.volume * 100);
    if (opt_slider("Volume", &pct, 0, 300, 10, 100, "%g%%",
                   "The game's volume. 100% is normalized to full level; above it, louder, with a noise-free peak "
                      "limiter that keeps the loud moments from distorting."))
        g_settings.volume = pct / 100.0f;
    opt_toggle("Room reverb", &g_settings.reverb, true,
               "The game's echo in caves, buildings and big rooms.");
    opt_toggle("Movie audio", &g_settings.movie_audio, true,
               "Sound in the game's movies. Applies the next time a movie starts.");
    opt_end();
}

// Quit: back to the start screen (in game: the game reboots to it) or out to the desktop. Each asks first (progress
// since the last save is lost); B / Esc or Cancel backs out.
extern "C" void rt_request_reboot(int kind);  // runtime/main.c (RT_REBOOT_TITLE = 2: the start screen)
static void tab_quit(float scale, bool in_game) {
    static int ask;  // 0: the two choices; 1: start screen?; 2: desktop?
    if (ask && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        ask = 0;
    const char *lost = in_game ? "\n\nProgress since your last save is lost." : "";
    char d1[300], d2[300];
    snprintf(d1, sizeof d1, "%s%s", "Leaves the game and goes back to the PokeLA-Victor start screen.", lost);
    snprintf(d2, sizeof d2, "%s%s", "Closes PokeLA-Victor.", lost);
    opt_begin("##quit", scale);
    opt_section("Quit");
    if (!ask) {
        if (!in_game) opt_disable_next();  // (already on it)
        if (opt_action("Quit to Start Screen", "",
                       in_game ? d1 : "You're on the start screen.")) ask = 1;
        if (opt_action("Quit to Desktop", "", d2)) ask = 2;
    } else {
        if (opt_action(ask == 1 ? "Yes, quit to Start Screen"
                                : "Yes, quit to Desktop", "", ask == 1 ? d1 : d2)) {
            settings_save();
            if (ask == 1) {
                rt_request_reboot(2);
                set_open(false);
            } else {
                SDL_Event q = {};
                q.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&q);
            }
            ask = 0;
        }
        if (opt_action("Cancel", "", "Stays where you are.")) ask = 0;
    }
    opt_end();
}

// End of tab_display (Video + System merged)

extern "C" bool inventory_overlay_wanted(void);
extern "C" bool tracker_overlay_wanted(void);
extern "C" bool tracker_dungeon_wanted(void);
extern "C" void tracker_dungeon_draw(ImVec2 display, ImFont *font);
extern "C" void tracker_overlay_draw(ImVec2 display, ImFont *font);
extern "C" bool chaos_overlay_wanted(void);
extern "C" void chaos_overlay_draw(ImVec2 display, ImFont *font);
extern "C" void inventory_overlay_draw(ImVec2 display, ImFont *font);
extern "C" bool race_overlay_wanted(void);
extern "C" void race_overlay_draw(ImVec2 display, ImFont *font, float scale);
extern "C" bool pickup_flyin_wanted(void);  // (silent pickups: pickup_flyin.mm)
extern "C" void pickup_flyin_draw(ImVec2 display, ImFont *font, float scale);
extern "C" bool race_overlay_key(char *out, size_t cap);

// ---- reusing the overlay's last drawing (LARECOMP_OVERLAY_CACHE=0: off, a new ImGui frame every present as before)
// While only the FPS counter and / or the run timer are up (no menu, no input, nothing interactive or animated), the
// overlay draws the same thing frame after frame: ImGui's NewFrame + layout + Render then run for nothing on the
// render thread. Their drawing is described by a key (the text shown, the window size); while it stays the same, the
// last frame's draw data (ImGui keeps it until the next NewFrame) is drawn again. Only after three frames in a row
// built with that key: an auto-sized window (the FPS counter) settles over the frames after its text changes.
// The FPS counter then shows the same average as ImGui's io.Framerate (the last 60 frame times), sampled twice a
// second instead of every frame.
static int g_ov_cache = -1;
static char g_ov_key[96];
static int g_ov_same;  // frames built in a row with g_ov_key
static float g_fps_dt[60];
static int g_fps_n, g_fps_i;
static double g_fps_sum, g_fps_shown, g_fps_at;
static void fps_note(double now, float dt) {
    if (g_fps_n == 60) g_fps_sum -= g_fps_dt[g_fps_i];
    else g_fps_n++;
    g_fps_dt[g_fps_i] = dt;
    g_fps_sum += dt;
    g_fps_i = (g_fps_i + 1) % 60;
    if (now - g_fps_at >= 0.5 || now < g_fps_at) {
        g_fps_at = now;
        g_fps_shown = g_fps_sum > 0 ? g_fps_n / g_fps_sum : 0;
    }
}

// Reboot (runtime/main.c): the game is gone - menu and name dialog close; the ImGui context stays.
RT_ON_RESET(menu_reset) {
    set_open(false);
    g_kbd = 0;
    osk_cancel();
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
}

static void keyboard_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 120));
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(ImVec4(1.0f, 0.54f, 0.44f, 1), "%s", "Enter your name");
    ImGui::PopFont();
    static bool was_open, was_pad;
    // LARECOMP_KBD_KEYBOARD=1: type with the physical keyboard even while a pad is connected.
    bool pad = !getenv("LARECOMP_KBD_KEYBOARD") && g_last_pad.load(),
         appearing = !was_open || pad != was_pad;  // (switching device: focus the new one)
    was_open = true, was_pad = pad;
    if (!pad) {  // keyboard: type straight into the field
        if (appearing || !ImGui::IsAnyItemActive()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        ImGui::PushFont(g_font_big);
        ImGui::InputText("##name", g_kbd_text, (size_t)(g_kbd_max * 4 + 1 < (int)sizeof g_kbd_text ? g_kbd_max * 4 + 1 : sizeof g_kbd_text),
                         ImGuiInputTextFlags_CallbackCharFilter,
                         [](ImGuiInputTextCallbackData *d) -> int { return d->EventChar < 0x20 ? 1 : 0; });
        ImGui::PopFont();
        int units = kbd_cut(g_kbd_text, g_kbd_max);
        if (units && ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false)) g_kbd = 2;
        ImGui::TextDisabled("Enter  confirm      Esc  cancel      (%d / %d)",
                            units, g_kbd_max);
    } else {  // controller: on-screen keyboard (osk.mm, shared with our menus' text fields)
        int r = osk_keys(g_kbd_text, sizeof g_kbd_text, g_kbd_max, appearing, scale, g_font_big);
        if (r < 0) g_kbd = 3;
        else if (r > 0 && g_kbd_text[0]) g_kbd = 2;
    }
    ImGui::End();
    if (g_kbd.load() != 1) {
        // Releases after closing go to the game. Don't leave Start or a letter
        // button held in ImGui when the next dialog opens.
        io.ClearInputKeys();
        was_open = false;
    }
}

// Game thread (runtime/hle/swkbd.c): show the dialog, re-present the last frame until it's answered.
// Returns 1 confirmed (out = text, UTF-8), 0 cancelled.
extern "C" int menu_keyboard_run(const char *initial, int max_len, char *out, int cap) {
    extern void backend_represent(void);
    snprintf(g_kbd_text, sizeof g_kbd_text, "%s", initial ? initial : "");
    g_kbd_max = max_len > 0 && max_len < (int)sizeof g_kbd_text / 4 ? max_len : 8;
    input_reset();
    g_kbd = 1;
    // (test) LARECOMP_KBD_AUTO=<text>: answer at once
    if (getenv("LARECOMP_KBD_AUTO")) { snprintf(g_kbd_text, sizeof g_kbd_text, "%s", getenv("LARECOMP_KBD_AUTO")); g_kbd = 2; }
    // Re-present only while the game itself doesn't: a game with its own render thread (Pokémon Z-A) keeps presenting
    // (its menu_render draws this dialog), and two threads in the backend at once break it (ImGui, Vulkan)
    extern uint64_t renderer_present_count(void);
    uint64_t seen = renderer_present_count(), quiet_since = SDL_GetTicks();
    while (g_kbd.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot cancels)
        uint64_t t0 = SDL_GetTicks();
        if (renderer_present_count() != seen) {
            seen = renderer_present_count();
            quiet_since = t0;
        } else if (t0 - quiet_since >= 250) {
            backend_represent();
            seen = renderer_present_count();
        }
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    kbd_cut(g_kbd_text, g_kbd_max);  // (whatever entered it: typed, on-screen keys, the test hook)
    bool ok = g_kbd.load() == 2 && g_kbd_text[0];
    if (ok) snprintf(out, cap, "%s", g_kbd_text);
    g_kbd = 0;
    input_reset();
    return ok;
}

// LARECOMP_MENU_FOCUS_LOG=1 (test; tools/menu_focus_sweep.sh): every Down / Up on a page of option rows is checked a
// few frames later against the rows' order and logged "[menu] focus check ... OK / FAIL": the first Down after a tab
// switch (however it came) or the menu opening, and Down from the tab bar, land on the page's first enabled row; Down
// goes to the next row (the last one stays), Up to the row before, and Up from the top row onto the selected tab.
static void focus_check(bool down, bool up, bool any_down, int focused_tab, int tab, const char *tab_name) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_MENU_FOCUS_LOG") != NULL;
    if (!on) return;
    static int shown = -1000, due_in, want, from, prev_focus = -1;  // (want: a row index, -1: the selected tab)
    static bool first_down_due;
    static const char *what;
    if (tab != shown || g_page_fresh_seen) shown = tab, first_down_due = true, g_page_fresh_seen = false, prev_focus = -1;
    int n = opt_row_count(), first = opt_first_row(), focus = opt_focused_row();
    if (any_down && !down) first_down_due = false;  // (a held Down's repeat: the first Down was checked or skipped)
    if ((down || up) && !due_in && n > 0) {
        from = prev_focus, due_in = 4;
        if (down && (first_down_due || from < 0)) want = first, what = first_down_due ? "first Down" : "Down from the tab bar";
        else if (down) want = from + 1 < n ? from + 1 : from, what = "Down";
        else if (from > 0) want = from - 1, what = "Up";
        else if (from == 0) want = -1, what = "Up from the top row";
        else due_in = 0;  // (Up on the tab bar: not a page move)
        if (down) first_down_due = false;
    } else if (down && n == 0 && first_down_due) {
        first_down_due = false;
        LOG("[menu] focus check: first Down on %s SKIP (no option rows)\n", tab_name);
    }
    prev_focus = focus;
    if (!due_in || --due_in) return;
    bool ok = want >= 0 ? focus == want : focused_tab == tab;
    char got[160];
    if (focus >= 0) snprintf(got, sizeof got, "\"%s\"", opt_row_label(focus));
    else snprintf(got, sizeof got, "tab %d", focused_tab);
    char exp[160];
    if (want >= 0) snprintf(exp, sizeof exp, "\"%s\"", opt_row_label(want));
    else snprintf(exp, sizeof exp, "tab %d", tab);
    LOG("[menu] focus check: %s on %s from %s -> %s (want %s) %s\n", what, tab_name,
        from >= 0 ? opt_row_label(from) : "the tab bar", got, exp, ok ? "OK" : "FAIL");
}

// The tab bar and its pages, into the current window: the in-game menu, and the start screen's Settings (in_game
// false: nothing of the game is loaded yet - the tabs that need it are greyed out; prelaunch: the start screen's own
// first tab, game files and fonts, drawn by launcher.mm).
static void tabs_body(float scale, bool in_game, void (*prelaunch)(float)) {
    // (id: the page; -1 = Prelaunch)
    struct Tab { const char *name; int id; bool on; };
    Tab tabs[16];
    int ntabs = 0;
    // Pokémon Legends: Arceus (PokeLA-Victor): Controls, Video (with Advanced Video + System), Audio, Cheats, Quit. Link's Awakening
    // keeps its own set (randomizer, cheats, warp, save editor...). (ids stay: test hooks)
    menu_la_tabs = in_game && g_game_is_la;
    if (prelaunch) tabs[ntabs++] = {"Files", -1, true};
    if (!menu_la_tabs) {
        const char *names[] = {"Controls", "Video",
                               "Audio", "Online", "Cheats", "Quit"};
        static const int ids[] = {8, 0, 1, 13, 12, 9};  // (13: Online - in-game lobby/voice; 12: Cheats - pla_cheats_draw)
        for (int i = 0; i < 6; i++)
            if ((ids[i] != 9 && ids[i] != 13) || !prelaunch) tabs[ntabs++] = {names[i], ids[i], true};
    } else {
        static const char *names[] = {"Video", "Audio", "Save Editor", "Randomizer", "Warp", "Cheats", "Gameplay",
                                      "Cosmetics", "Controls", "Quit"};
        static const int order[] = {8, 0, 1, 6, 7, 3, 5, 4, 2, 9};  // Controls, Video, Audio, Gameplay, Cosmetics,
                                                                    // Randomizer, Cheats, Warp, Save Editor, Quit
        for (int i : order)  // (Quit: in game only - the start screen has its own QUIT, and an eleventh tab cut names short)
            if (i != 9 || !prelaunch) tabs[ntabs++] = {names[i], i, in_game || (i != 2 && i != 4 && i != 5)};
    }
    int cur = 0;  // g_tab / g_tab_request hold ids
    for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab) cur = i;
    if (!tabs[cur].on) cur = 0;
    // L/R (or Q/E) switch tabs, skipping greyed-out ones (not while typing: Q / E are letters then, and the on-screen
    // keyboard has the controller)
    if (g_tab_request_ext >= 0) { g_tab_request = g_tab_request_ext; g_tab_request_ext = -1; }
    bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
    static int focused_tab = -99;  // the tab the controller's cursor is on (from the frame before; -99: none)
    bool switching = false;  // (L / R this frame: the page changes next frame)
    if (!any_popup && !typing) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
        if (step) {
            int i = cur;
            do i = (i + step + ntabs) % ntabs; while (!tabs[i].on);
            g_tab_request = tabs[i].id;
            // the cursor goes onto the new tab (left behind on the tab bar, A on it switched straight back - user
            // 2026-10-11; left in the old page, it stayed on a row that is gone, and Down went on from where that row
            // had been)
            g_focus_tab = tabs[i].id, g_focus_frames = 0;
            switching = true;
        }
    }
    bool down = !any_popup && !typing && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) ||
                                          ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown) ||
                                          ImGui::IsKeyPressed(ImGuiKey_DownArrow));
    bool up = !any_popup && !typing && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp) ||
                                        ImGui::IsKeyPressed(ImGuiKey_GamepadLStickUp) || ImGui::IsKeyPressed(ImGuiKey_UpArrow));
    // The first Down on a page just switched to (L / R, a click or A on a tab, the menu opening), or Down with the
    // cursor on the tab bar: the page's first enabled row, top to bottom - never ImGui's pick from wherever its cursor
    // was (a row of the page before, the tab bar's x). Option rows take it (opt_focus_first); a page without them gets
    // its first control (g_page_focus_next).
    if (ImGui::GetIO().MouseClicked[0]) g_page_fresh = false;  // (the mouse went into the page)
    bool down_from_tab = down && !switching &&
                         ((focused_tab != -99 && ImGui::GetCurrentContext()->NavCursorVisible) || g_page_fresh);
    if (down_from_tab) {
        ImGui::NavMoveRequestCancel();  // (ImGui's own move this frame)
        g_page_fresh = false;
        g_focus_tab = -99, g_focus_frames = 0;  // (the cursor stops going back to the tab)
    }
    opt_focus_first(down_from_tab);
    // Up / Down on a page of option rows: the next / previous row in order (opt_nav_step), not ImGui's spatial pick
    if ((down || up) && !down_from_tab && !switching && opt_nav_step(down ? 1 : -1)) ImGui::NavMoveRequestCancel();
    opt_frame_reset();
    // The cursor moved out of the page (ImGui's pick, applied this frame for last frame's press - Up from the page's
    // top control): onto the selected tab. ImGui's pick was the tab nearest the control's x (Controls, from most
    // rows), or the close button
    ImGuiContext &g = *ImGui::GetCurrentContext();
    ImGuiWindow *root = ImGui::GetCurrentWindow()->RootWindow;
    static bool nav_in_page;  // (the frame before: the cursor on a control of the page - its child windows)
    if (nav_in_page && g.NavJustMovedToId && g.NavWindow == root && !any_popup) g_focus_tab = -100, g_focus_frames = 0;
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        for (int k = 0; k < ntabs; k++) {
            const Tab &t = tabs[k];
            ImGuiTabItemFlags f = g_tab_request == t.id && t.on ? ImGuiTabItemFlags_SetSelected : 0;
            char lbl[80];
            snprintf(lbl, sizeof lbl, menu_la_tabs ? (prelaunch ? " %s ###t%d" : "  %s  ###t%d") : "   %s   ###t%d", t.name, t.id);
            ImGui::BeginDisabled(!t.on);  // (out of the game: Save Editor, Warp, Cheats)
            // focus (controller / keyboard): the tab lights up a little with a gold bar along its bottom, instead of
            // ImGui's outline (it sits 4 px outside the tab and the tab bar's clipping could cut its top off on macOS)
            // (focused_tab: from the frame before - colours go in before the tab is drawn)
            bool lit = focused_tab == t.id && ImGui::GetCurrentContext()->NavCursorVisible;
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            if (lit) {
                ImGui::PushStyleColor(ImGuiCol_Tab, ImVec4(1, 1, 1, 0.14f));
                ImGui::PushStyleColor(ImGuiCol_TabHovered, ImVec4(1, 1, 1, 0.14f));
            }
            if (g_focus_tab == -1 && !prelaunch) g_focus_tab = 8;  // (no Prelaunch in game: Controls, the first tab)
            bool focus_here = g_focus_tab == t.id || (g_focus_tab == -100 && t.id == g_tab);
            bool open = ImGui::BeginTabItem(lbl, NULL, f);
            ImGui::PopStyleColor(lit ? 3 : 1);
            if (focus_here) {  // the controller's cursor starts on this tab (SetKeyboardFocusHere skips tabs: no tab stop)
                ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                ImGui::SetNavCursorVisible(true);
                // a few frames: the page's child window appearing makes ImGui pick its first widget once it's laid out
                if (++g_focus_frames >= 4) g_focus_tab = -99, g_focus_frames = 0;
                else g_focus_tab = t.id;
            }
            if (lit) {
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                float h = 4 * scale > 2 ? 4 * scale : 2;
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(a.x + 2, b.y - h), ImVec2(b.x - 2, b.y),
                                                          IM_COL32(255, 137, 111, 255));  // (the menu's gold)
            }
            if (ImGui::IsItemFocused()) focused_tab = t.id;
            else if (focused_tab == t.id) focused_tab = -99;
            ImGui::EndDisabled();
            if (open) {
                if (t.id != g_shown_tab) g_shown_tab = t.id, g_page_fresh = true, g_page_focus_next = false;
                g_tab = t.id;
                ImGui::Spacing();
                // Borderless children drop the style padding unless explicitly requested.
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24 * scale, 18 * scale));
                ImGui::BeginChild("##page", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding,
                                  ImGuiWindowFlags_NavFlattened);
                ImGui::PopStyleVar();
                if (g_page_focus_next) {  // (a page without option rows: its first control)
                    g_page_focus_next = false;
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                switch (t.id) {
                case -1: prelaunch(scale); break;
                case 0: tab_display(in_game); break;
                case 1: tab_audio(); break;
                case 2:
                    if (game_in_play()) save_editor_draw(scale);
                    else ImGui::TextDisabled("Load a save file and get into the game to edit it.");
                    break;
                case 3: rando_tab_draw(scale); break;
                case 4: if (warp_tab_draw(scale)) set_open(false); break;
                case 5: cheats_draw(scale); break;
                case 6: difficulty_draw(scale); break;
                case 7: tab_cosmetics(); break;
                case 8: controls_tab_draw(scale); break;
                case 9: tab_quit(scale, in_game); break;
                case 12: pla_cheats_draw(scale); break;
                case 13: tab_online(scale); break;
                }
                static const char *scroll_test = getenv("LARECOMP_MENU_SCROLL");  // test hook: page scroll, 0..1
                if (scroll_test) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(scroll_test));
                // no enabled option row took the cursor: the page's first control, next frame (SetKeyboardFocusHere:
                // the first item that takes the cursor, in order)
                if (opt_focus_first_left() && down_from_tab) g_page_focus_next = true;
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        g_tab_request = -2;
        opt_focus_first_left();  // (no page drawn: nothing took it)
        ImGui::EndTabBar();
    }
    nav_in_page = g.NavWindow && g.NavWindow != g.NavWindow->RootWindow && g.NavWindow->RootWindow == root;
    // (checks: fresh presses only - a held key's repeats come faster than a check's few frames)
    bool down1 = down && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, false) ||
                          ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown, false) || ImGui::IsKeyPressed(ImGuiKey_DownArrow, false));
    bool up1 = up && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp, false) ||
                      ImGui::IsKeyPressed(ImGuiKey_GamepadLStickUp, false) || ImGui::IsKeyPressed(ImGuiKey_UpArrow, false));
    for (int k = 0; k < ntabs; k++)
        if (tabs[k].id == g_tab) focus_check(down1, up1, down, focused_tab, g_tab, tabs[k].name);
}

void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float)) {
    ImFont *f0 = g_font, *f1 = g_font_big;
    g_font = font, g_font_big = font_big;
    ImGuiStyle saved = ImGui::GetStyle();  // the menu's look (the start screen has its own style)
    style_init();
    ImGui::GetStyle().ScaleAllSizes(scale);
    tabs_body(scale, in_game, prelaunch);
    ImGui::GetStyle() = saved;
    g_font = f0, g_font_big = f1;
}

static void perf_right_str(const char *s, bool dim) {
    float pad = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(s).x;
    if (pad > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + pad);
    if (dim) ImGui::TextDisabled("%s", s);
    else ImGui::TextUnformatted(s);
}

static void perf_cell_fmt(const char *fmt, float v) {
    ImGui::TableNextColumn();
    if (v < 0) return perf_right_str("-", true);
    char b[64];
    snprintf(b, sizeof b, fmt, v);
    perf_right_str(b, false);
}

static void perf_label_str(const char *label, const ImVec4 &c) {
    ImGui::TableNextColumn();
    ImGui::TextColored(c, "%s", label);
}

static float perf_gb(float mb) { return mb < 0 ? -1.0f : mb / 1024.0f; }

static void perfmon_draw(const ImVec2 &display, float scale) {
    int mode = perfmon_get_mode();
    if (!mode && !g_settings.show_fps) return;
    PerfStats s;
    perfmon_snapshot(&s);

    if (mode == 1 || (mode == 0 && g_settings.show_fps)) {
        // Mode 1: Compact FPS pill in the top-right corner (TotK style)
        char buf[64];
        float cur_fps = s.fps > 0 ? s.fps : ImGui::GetIO().Framerate;
        float cur_ms = s.frame_ms_avg > 0 ? s.frame_ms_avg : (cur_fps > 0 ? 1000.0f / cur_fps : 16.6f);
        snprintf(buf, sizeof buf, "%.0f FPS  %.1f ms", cur_fps, cur_ms);
        ImDrawList *dl = g_open.load() ? ImGui::GetBackgroundDrawList() : ImGui::GetForegroundDrawList();
        ImVec2 sz = ImGui::CalcTextSize(buf);
        float pad = 6.0f * scale;
        ImVec2 p(display.x - 12.0f * scale - sz.x - pad * 2, 12.0f * scale);
        dl->AddRectFilled(p, ImVec2(p.x + sz.x + pad * 2, p.y + sz.y + pad * 2), IM_COL32(0, 0, 0, 150), 4.0f * scale);
        dl->AddText(ImVec2(p.x + pad, p.y + pad), IM_COL32(255, 255, 255, 235), buf);
        return;
    }

    if (mode == 2) {
        // Mode 2: Full TotK Recomp Performance Monitor (3 auto-sized tables + graph + hardware footer)
        ImGui::SetNextWindowPos(ImVec2(display.x - 12.0f * scale, 12.0f * scale), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.65f);
        ImGui::Begin("##perf", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
        if (g_open.load()) ImGui::BringWindowToDisplayBack(ImGui::GetCurrentWindow());
        else ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        ImGui::SetWindowFontScale(0.72f);

        const ImVec4 gpu_c(0.55f, 0.83f, 0.31f, 1.0f), cpu_c(0.18f, 0.59f, 0.80f, 1.0f),
                     ram_c(0.80f, 0.45f, 0.70f, 1.0f), fps_c(0.95f, 0.95f, 0.95f, 1.0f),
                     wait_c(0.93f, 0.76f, 0.33f, 1.0f), pic_c(0.62f, 0.70f, 0.95f, 1.0f);

        ImGui::TextDisabled("PokeLA-Victor %s, game 1.1.1", rt_version());

        if (ImGui::BeginTable("##perft", 4, ImGuiTableFlags_SizingFixedFit)) {
            float w0 = ImGui::CalcTextSize("Frame").x + 8.0f * scale;
            float w1 = ImGui::CalcTextSize("888.8 ms").x + 8.0f * scale;
            float w2 = ImGui::CalcTextSize("max 8888.8 ms").x + 8.0f * scale;
            float w3 = ImGui::CalcTextSize("0.1% low 888").x + 8.0f * scale;
            ImGui::TableSetupColumn("##c0", ImGuiTableColumnFlags_WidthFixed, w0);
            ImGui::TableSetupColumn("##c1", ImGuiTableColumnFlags_WidthFixed, w1);
            ImGui::TableSetupColumn("##c2", ImGuiTableColumnFlags_WidthFixed, w2);
            ImGui::TableSetupColumn("##c3", ImGuiTableColumnFlags_WidthFixed, w3);

            perf_label_str("GPU", gpu_c);
            perf_cell_fmt("%.0f%%", s.gpu_pct);
            perf_cell_fmt("%.0f °C", s.gpu_temp_c);
            perf_cell_fmt("%.0f W", s.gpu_power_w);

            perf_label_str("VRAM", gpu_c);
            perf_cell_fmt("%.1f GB", perf_gb(s.vram_used_mb));
            perf_cell_fmt("/ %.1f GB", perf_gb(s.vram_total_mb));
            perf_cell_fmt("%.0f MHz", s.gpu_clock_mhz);

            perf_label_str("CPU", cpu_c);
            perf_cell_fmt("%.0f%%", s.cpu_total_pct);
            perf_cell_fmt("%.0f °C", s.cpu_temp_c);
            perf_cell_fmt("game %.0f%%", s.cpu_game_pct);

            perf_label_str("RAM", ram_c);
            perf_cell_fmt("%.1f GB", perf_gb(s.ram_used_mb));
            perf_cell_fmt("/ %.1f GB", perf_gb(s.ram_total_mb));
            perf_cell_fmt("game %.1f GB", perf_gb(s.ram_game_mb));

            ImGui::TableNextRow(ImGuiTableRowFlags_None, 6.0f * scale);

            float cur_fps = s.fps > 0 ? s.fps : ImGui::GetIO().Framerate;
            float cur_ms = s.frame_ms_avg > 0 ? s.frame_ms_avg : (cur_fps > 0 ? 1000.0f / cur_fps : 16.6f);
            perf_label_str("FPS", fps_c);
            perf_cell_fmt("%.0f", cur_fps);
            perf_cell_fmt("1%% low %.0f", s.low1_fps);
            perf_cell_fmt("0.1%% low %.0f", s.low01_fps);

            perf_label_str("Frame", fps_c);
            perf_cell_fmt("%.1f ms", cur_ms);
            perf_cell_fmt("max %.1f ms", s.frame_ms_max > 0 ? s.frame_ms_max : cur_ms);
            ImGui::TableNextColumn();
            ImGui::EndTable();
        }

        float top = s.frame_ms_max > 50.0f ? s.frame_ms_max : 50.0f;
        ImGuiWindow *win = ImGui::GetCurrentWindow();
        float max_x = win->DC.CursorMaxPos.x;
        ImGui::PlotLines("##ft", s.frame_ms, PERF_HISTORY, 0, nullptr, 0.0f, top, ImVec2(-FLT_MIN, 48.0f * scale));
        win->DC.CursorMaxPos.x = max_x;

        if (ImGui::BeginTable("##perfw", 2, ImGuiTableFlags_SizingFixedFit)) {
            float w1 = fmaxf(ImGui::CalcTextSize("888.88 ms").x, ImGui::CalcTextSize("888.8 per frame").x) + 8.0f * scale;
            ImGui::TableSetupColumn("##w0", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("##w1", ImGuiTableColumnFlags_WidthFixed, w1);

            perf_label_str("GPU frame prep", wait_c);
            perf_cell_fmt("%.2f ms", s.replay_ms);
            perf_label_str("GPU busy per frame", wait_c);
            perf_cell_fmt("%.2f ms", s.gpu_ms);
            perf_label_str("Pipeline waits", wait_c);
            perf_cell_fmt("%.2f ms", s.pipe_wait_ms);
            perf_label_str("Shader waits", wait_c);
            perf_cell_fmt("%.2f ms", s.xlate_ms);
            perf_label_str("Texture uploads", wait_c);
            perf_cell_fmt("%.1f per frame", s.tex_uploads);
            ImGui::EndTable();
        }

        {
            uint32_t ww = s.win_w ? s.win_w : (uint32_t)display.x, wh = s.win_h ? s.win_h : (uint32_t)display.y;
            uint32_t iw = s.image_w ? s.image_w : ww, ih = s.image_h ? s.image_h : wh;
            uint32_t sw = s.scene_w ? s.scene_w : iw, sh = s.scene_h ? s.scene_h : ih;
            char v[6][64];
            snprintf(v[0], sizeof v[0], "%ux%u", ww, wh);
            snprintf(v[1], sizeof v[1], "%ux%u", iw, ih);
            snprintf(v[2], sizeof v[2], "%ux%u, %.0f%%", sw, sh, ww ? (sw * 100.0 / ww) : 100.0);
            snprintf(v[3], sizeof v[3], "%s",
                     s.scaler == 3 ? "Intel XeSS" :
                     s.scaler == 2 ? "AMD FSR 1" :
                     s.scaler == 4 ? "downscale" :
                     s.scaler == 1 ? "bilinear" : "none (1:1)");
            snprintf(v[4], sizeof v[4], "%s",
                     g_settings.framegen ? (g_settings.fps60 ? "120 FPS (FG 2x)" : "60 FPS (FG 2x)") :
                     (g_settings.fps60 ? "60 FPS" : "30 FPS"));
            snprintf(v[5], sizeof v[5], "%s", g_settings.vsync == 1 ? "VSync (FIFO)" : g_settings.vsync == 2 ? "Unlimited" : "Low latency");

            const char *labels[6] = {
                "Window",
                "Game image",
                "3D scene",
                "Scaling",
                "Frame limit",
                "Presentation"
            };
            if (ImGui::BeginTable("##perfp", 2, ImGuiTableFlags_SizingFixedFit)) {
                float vw = 0;
                for (int i = 0; i < 6; i++) vw = fmaxf(vw, ImGui::CalcTextSize(v[i]).x);
                ImGui::TableSetupColumn("##p0", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("##p1", ImGuiTableColumnFlags_WidthFixed, vw + 8.0f * scale);
                for (int i = 0; i < 6; i++) {
                    perf_label_str(labels[i], pic_c);
                    ImGui::TableNextColumn();
                    perf_right_str(v[i], false);
                }
                ImGui::EndTable();
            }
        }

        if (s.gpu_name[0]) ImGui::TextDisabled("%s", s.gpu_name);
        if (s.cpu_name[0]) ImGui::TextDisabled("%s", s.cpu_name);

        ImGui::End();
    }
}

static void draw_trainer_tags(const WorldTag *tags, int count, const WildNotice *marks, int nmarks, ImVec2 screen) {
    float m[16], aspect;
    if (!pla_tag_camera(m, &aspect)) return;
    NetLobbyPlayer players[NET_LOBBY_MAX_PLAYERS];
    pthread_mutex_lock(&g_online_lock);
    int n = net_lobby_get_players(players, NET_LOBBY_MAX_PLAYERS);
    pthread_mutex_unlock(&g_online_lock);
    float h = fminf(screen.y, screen.x/aspect), w = h*aspect;
    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    ImFont *font = g_font ? g_font : ImGui::GetFont();
    for (int i = -nmarks; i < count; ++i) {
        const float *p = i < 0 ? marks[-i-1].at : tags[i].head;
        auto row = [&](int j) { return m[j]*p[0] + m[j+1]*p[1] + m[j+2]*p[2] + m[j+3]; };
        float depth = row(12);
        if (!(depth > .05f)) continue;
        float x = row(0)/depth, y = row(4)/depth;
        if (!(fabsf(x) < 1 && fabsf(y) < 1)) continue;
        if (g_settings.mirror_mode) x = -x;
        if (i < 0) {
            if (depth > 60) continue;
            x = (screen.x + w*x)*.5f;
            y = (screen.y - h*y)*.5f;
            float r = fmaxf(1.4f, h/295.f);
            if (marks[-i-1].busy) {
                dl->AddCircleFilled({x,y}, 4.6f*r, IM_COL32(35,25,30,215));
                dl->AddCircle({x,y}, 4.5f*r, IM_COL32(255,237,210,230), 24, .65f*r);
                for (int k : {-1,1})
                    dl->AddLine({x-2.2f*r,y-k*2.2f*r}, {x+2.2f*r,y+k*2.2f*r},
                                IM_COL32(255,95,73,255), 1.55f*r);
                continue;
            }
            dl->AddRectFilled({x-7*r,y-3*r}, {x+7*r,y+3*r}, IM_COL32(30,34,49,202), 3*r);
            for (int k = -1; k <= 1; ++k)
                dl->AddCircleFilled({x+3.6f*r*k,y}, r, IM_COL32(255,249,223,255));
            continue;
        }
        const WorldTag &tag = tags[i];
        const char *name = nullptr;
        int ms = -1;
        for (int j = 0; j < n; ++j) {
            if (players[j].uid != tag.uid || players[j].is_self) continue;
            name = players[j].name;
            ms = players[j].ping_ms;
            break;
        }
        if (!name && getenv("LARECOMP_WORLD_TEST")) name = "Trainer";
        if (!name || !*name) continue;
        float s = fmaxf(.72f, h/720.f) * fmaxf(.8f, fminf(1, 12/depth));
        bool ping = g_settings.mp_name_tags == 2;
        float nw = font->CalcTextSizeA(17*s, FLT_MAX, 0, name).x;
        float width = nw + 18*s + (ping ? 9*s + peer_ping(nullptr, font, {}, 14*s, ms) : 0);
        float left = (screen.x + w*x - width)*.5f, top = (screen.y - h*y)*.5f - 30*s;
        int a = (int)(255*tag.opacity);
        dl->AddRectFilled(ImVec2(left,top), ImVec2(left+width,top+26*s), IM_COL32(13,21,34,a*2/5), 9*s);
        dl->AddText(font, 17*s, ImVec2(left+9*s,top+4*s), IM_COL32(255,255,255,a), name);
        if (ping) peer_ping(dl, font, ImVec2(left+nw+18*s,top+6*s), 14*s, ms, a);
    }
}

// Whether menu_render draws anything: the menu, the keyboard, an overlay (FPS, inventory, tracker, chaos, race, a
// pickup card).
static bool render_needed(bool open, bool kbd, bool inv, bool trk, bool trkd, bool chaos, bool race, bool flyin) {
    return open || kbd || g_settings.show_fps || perfmon_get_mode() || inv || trk || trkd || chaos || race || flyin;
}

#ifdef __APPLE__
void menu_render(id<MTLDevice> dev, id<MTLCommandBuffer> cb, id<MTLTexture> target) {
    const double tw = target.width, th = target.height;
#else
void menu_render(void *cmd, uint32_t target_w, uint32_t target_h) {
    const double tw = target_w, th = target_h;
#endif
    bool open = g_open.load();
    bool inv = !open && inventory_overlay_wanted();
    bool trk = !open && tracker_overlay_wanted();
    bool trkd = !open && tracker_dungeon_wanted();
    bool chaos = !open && chaos_overlay_wanted();
    bool kbd = g_kbd.load() == 1;
    bool notice = SDL_GetTicks() < g_notice_until.load();  // (menu_notice: a line at the bottom for a few seconds)
    bool race = race_overlay_wanted();  // (run timer, race seed hash: race_overlay.mm)
    bool flyin = pickup_flyin_wanted() && !open;  // (a silent pickup's card)
    WorldTag tags[PLA_WORLD_TAGS];
    WildNotice marks[PLA_WILD_NOTICES];
    int nmarks = !open && !kbd ? pla_wild_notices(marks) : 0;
    int ntags = !open && !kbd && g_settings.mp_name_tags ? pla_world_tags(tags) : 0;
    if (!ntags && !nmarks && !render_needed(open, kbd, inv, trk, trkd, chaos, race, flyin) && !notice) {
        if (g_inited) { pthread_mutex_lock(&q_lock); q_events.clear(); pthread_mutex_unlock(&q_lock); }
        g_ov_same = 0;  // (shown again: built afresh first)
        return;
    }
#ifdef __APPLE__
    if (!g_inited) init(dev);
#else
    if (!g_inited) init();
#endif
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)tw, (float)th);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    static double last;
    double now = SDL_GetTicks() / 1000.0;
    io.DeltaTime = last > 0 && now > last ? (float)(now - last) : 1.0f / 60;
    last = now;
    if (g_ov_cache < 0) g_ov_cache = !getenv("LARECOMP_OVERLAY_CACHE") || atoi(getenv("LARECOMP_OVERLAY_CACHE")) != 0;
    char key[sizeof g_ov_key];
    key[0] = 0;
    if (g_ov_cache) {
        fps_note(now, io.DeltaTime);
        char rk[64];
        // (only the FPS counter and the run timer; input only reaches ImGui while the menu or the name entry is up)
        if (!ntags && !nmarks && !open && !kbd && !inv && !trk && !trkd && !chaos && !flyin && !perfmon_get_mode() && race_overlay_key(rk, sizeof rk)) {
            pthread_mutex_lock(&q_lock);
            bool events = !q_events.empty();
            pthread_mutex_unlock(&q_lock);
            if (!events) snprintf(key, sizeof key, "%.0fx%.0f fps %d %.0f | %s", tw, th, (int)g_settings.show_fps,
                                  g_settings.show_fps ? g_fps_shown : 0.0, rk);
        }
        ImDrawData *dd = ImGui::GetDrawData();
        if (key[0] && g_ov_same >= 3 && !strcmp(key, g_ov_key) && dd && dd->Valid) {
            g_text_busy = false;  // (the menu is closed)
#ifdef __APPLE__
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = target;
            rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            ImGui_ImplMetal_NewFrame(rp);  // (the backend's target description only)
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            ImGui_ImplMetal_RenderDrawData(dd, cb, enc);
            [enc endEncoding];
#else
            void *oc = vk_overlay_begin(cmd);  // (as below)
            ImGui_ImplVulkan_RenderDrawData(dd, (VkCommandBuffer)oc);
            vk_overlay_end(cmd, oc);
#endif
            return;
        }
        if (key[0] && !strcmp(key, g_ov_key)) g_ov_same++;
        else { memcpy(g_ov_key, key, sizeof key); g_ov_same = key[0] ? 1 : 0; }
    }
    drain_events(io);
    // fonts are built at 34/56 px for a ~1080 px tall output; scale to the window
    float scale = (float)(th / 1080.0);
    if (scale < 0.45f) scale = 0.45f;
    io.FontGlobalScale = scale;

#ifdef __APPLE__
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
#endif
    // spacing/rounding follow the output size too (style tuned for 1080 p)
    static ImGuiStyle base;
    static float style_scale = -1;
    if (style_scale < 0) base = ImGui::GetStyle();
    if (fabsf(style_scale - scale) > 0.01f) {
        ImGui::GetStyle() = base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        style_scale = scale;
    }
#ifdef __APPLE__
    ImGui_ImplMetal_NewFrame(rp);
#else
    ImGui_ImplVulkan_NewFrame();
#endif
    ImGui::NewFrame();

    if (ntags || nmarks) draw_trainer_tags(tags, ntags, marks, nmarks, io.DisplaySize);
    perfmon_draw(io.DisplaySize, scale);

    if (notice) {  // menu_notice: a line at the bottom for a few seconds
        char text[sizeof g_notice_text];
        pthread_mutex_lock(&q_lock);
        memcpy(text, g_notice_text, sizeof text);
        pthread_mutex_unlock(&q_lock);
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - 40 * scale), 0, ImVec2(0.5f, 1));
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(io.DisplaySize.x * 0.8f, FLT_MAX));
        ImGui::SetNextWindowBgAlpha(0.8f);
        ImGui::Begin("##notice", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::PushTextWrapPos(io.DisplaySize.x * 0.75f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::End();
    }

    if (race) race_overlay_draw(io.DisplaySize, g_menu_font_big, scale);
    if (flyin) pickup_flyin_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont(), scale);
    if (trk) tracker_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (chaos) chaos_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (trkd) tracker_dungeon_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (inv) {
        inventory_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    }

    if (open) {
        // Full width & height pause menu (matches the launcher layout and gives the Online tab full room)
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(20, 17, 34, 150));
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImFont *keep_big = g_font_big;  // (the window in the menu's font; header() uses g_font_big)
        g_font_big = g_menu_font_big;
        ImGui::PushFont(g_menu_font);
        // header as on the start screen's Settings: the title, and a close X in the corner (B / Esc too). ("Title
        // screen" - rt_request_reboot(RT_REBOOT_TITLE) - is to find a new home; user 2026-10-11.)
        {
            float u = ImGui::GetFontSize() * 1.15f / 30;
            ImVec2 o = ImGui::GetCursorScreenPos();
            o.y += ImGui::GetFontSize() * 0.35f;
            victor_mark(ImGui::GetWindowDrawList(), o, 30*u);
            ImGui::Dummy(ImVec2(32 * u, 1));
            ImGui::SameLine();
        }
        ImGui::PushFont(g_font_big);
        ImGui::TextColored(ImVec4(1.0f, 0.54f, 0.44f, 1), "%s", "PokeLA-Victor Settings");
        ImGui::PopFont();
        {
            float bx = 44 * scale;
            ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            bool close = ui_invisible_button("##close", ImVec2(bx, bx), ImGuiButtonFlags_EnableNav);
            ImGui::PopStyleColor();
            bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
            ImU32 col = hot ? IM_COL32(255, 137, 111, 255) : IM_COL32(224, 215, 232, 255);
            float m = bx * 0.3f, t = (hot ? 3.0f : 2.4f) * scale * 1.5f;
            ImDrawList *dl = ImGui::GetWindowDrawList();
            if (hot) dl->AddRectFilled(p, ImVec2(p.x + bx, p.y + bx), IM_COL32(255, 255, 255, 20), 8 * scale);
            dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
            dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
            if (close) set_open(false);
        }

        bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();  // (before the
        tabs_body(scale, true, NULL);                                                                          //  pages run)
        // B with nothing focused-deeper closes the menu (not the Esc / B that ends typing: typing is from the frame
        // before, so it's still true the frame a field lets go)
        if (!any_popup && !typing && !ui_text_busy() && !controls_ui_took_back() && !rando_tab_took_back() &&
            ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            set_open(false);
        ImGui::PopFont();
        g_font_big = keep_big;
        ImGui::End();
        ImGui::PopStyleVar(2);
        osk_draw(g_font_big, scale);  // (a text field activated with the controller)
    }

    if (kbd) keyboard_draw(io, scale);
    ImGui::Render();
    g_text_busy = open && ui_text_busy();
#ifdef __APPLE__
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
    [enc endEncoding];
#else
    // ImGui records its commands itself. Not into cmd, the window image's command buffer, while the recorder thread
    // (record.c) may still be recording it (one thread at a time on a command buffer and its pool: f054d8b, the device
    // loss entering Mabe Village), and without waiting for the recorder to catch up every frame either (a full drain:
    // 20-30 ms a frame on the Steam Deck): into a secondary command buffer of device.c's, which the recorder executes
    // in cmd in order - after the uploads queued above (overlay icons). Decided right here, where the draw data is
    // final, so an overlay turning on during this function can't miss it. (Recorder off: into cmd directly.)
    void *oc = vk_overlay_begin(cmd);
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)oc);  // inside the window image's rendering
    vk_overlay_end(cmd, oc);
#endif
}

extern "C" void menu_render_repeat(void *cmd) {
#ifndef __APPLE__
    if (g_open.load() || !g_inited) return;
    ImDrawData *dd = ImGui::GetDrawData();
    if (dd && dd->Valid && dd->CmdListsCount > 0) {
        void *oc = vk_overlay_begin(cmd);
        ImGui_ImplVulkan_RenderDrawData(dd, (VkCommandBuffer)oc);
        vk_overlay_end(cmd, oc);
    }
#endif
}
