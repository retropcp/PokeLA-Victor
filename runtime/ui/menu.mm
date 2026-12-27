// In-game overlay menu built with Dear ImGui (Metal renderer on macOS, Vulkan elsewhere; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#ifdef __APPLE__
#import <Metal/Metal.h>
#endif
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <atomic>
#include <string>
#include <vector>

#include "imgui.h"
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
extern "C" void launcher_get_online_profile(
    bool *has_save, bool *eligible, bool *save_valid,
    char name_out[16], uint32_t *tid, uint8_t *mission_num,
    uint8_t *max_pkmn_level, uint8_t *star_rank,
    uint8_t party_check_out[6 * 18], uint8_t *party_check_count,
    char save_err_out[160]);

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
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == SDL_GAMEPAD_BUTTON_START) {
        g_kbd = 2;
        return true;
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
    if (uint32_t r = __atomic_exchange_n(&g_window_resize_request, 0u, __ATOMIC_RELAXED))
        SDL_SetWindowSize(w, (int)(r >> 16), (int)(r & 0xffff));
}

// ------------------------------------------------------------------ render thread
static bool g_inited;
static ImGuiContext *g_ctx;  // ours: the start screen (back to it after a reboot) has its own context
static ImFont *g_font, *g_font_big;
static ImFont *g_menu_font, *g_menu_font_big;  // the menu window (Baloo 2); everything else keeps g_font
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
    if (const char *f = getenv("LARECOMP_MENU_FONT")) strlcpy(baloo, f, sizeof baloo);  // (test) another weight / face
    if (getenv("LARECOMP_MENU_FONT") || rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", baloo, sizeof baloo)) {
        g_menu_font = io.Fonts->AddFontFromFileTTF(baloo, 39, &cfg);
        g_menu_font_big = io.Fonts->AddFontFromFileTTF(baloo, 72, &cfg);
    }
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_big) g_font_big = g_font;
    if (!g_menu_font || !g_menu_font_big) g_menu_font = g_font, g_menu_font_big = g_font_big;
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

enum OlIcon { OL_MIC, OL_MIC_OFF, OL_CHAT, OL_CROWN, OL_BLOCK, OL_KICK, OL_BAN,
             OL_COPY, OL_CHECK, OL_LOCK, OL_EDIT, OL_FLAG, OL_EXIT, OL_SEND, OL_USERS,
             OL_STAR, OL_PLUS, OL_REFRESH, OL_FILTER, OL_JOIN, OL_INFO, OL_WARN, OL_CHEV_L, OL_CHEV_R };

static void ol_icon(ImDrawList *dl, OlIcon k, ImVec2 c, float sz, ImU32 col) {
    float u = sz / 24.0f, t = fmaxf(1.4f, 1.9f * u);
    auto Q = [&](float x, float y) { return ImVec2(c.x + (x - 12.0f) * u, c.y + (y - 12.0f) * u); };
    switch (k) {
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

static void tab_online(float scale) {
    float s = scale;
    static const char *const k_rep_reasons[5] = {
        "Inappropriate lobby name", "Inappropriate host name",
        "Spam or fake lobby", "Harassment or toxic behavior", "Cheating or exploiting"
    };
    static double s_copied_until = 0.0;
    static uint64_t s_active_dm_uid = 0;
    static uint64_t s_last_tab_uid = 0;
    static uint32_t s_last_pub_seq = 0;
    static bool s_pub_unread = false;
    static bool s_dm_init = false;
    static char s_chat_in[NET_LOBBY_CHAT_LEN + 1] = "";
    static bool s_open_edit = false, s_open_report = false, s_open_leave = false;
    static int s_rep_reason = -1;
    static char s_ed_name[16] = "", s_ed_pass[32] = "", s_ed_lvl[4] = "", s_ed_maxp_buf[4] = "4";
    static int s_ed_type = 0, s_ed_maxp = 4;
    static bool s_ed_priv = false, s_ed_ffa = false, s_ed_stars = true, s_ed_chat = true, s_ed_mic = false;
    static char s_ed_err[96] = "";
    double now = SDL_GetTicks() / 1000.0;

    pthread_mutex_lock(&g_online_lock);
    int st = net_lobby_state();
    NetLobbyInfo al_copy = {};
    bool has_al = false;
    if (st == NET_STATE_HOSTING || st == NET_STATE_JOINED) {
        const NetLobbyInfo *al = net_lobby_active_info();
        if (al) { al_copy = *al; has_al = true; }
    }
    bool am_host = has_al && net_lobby_is_host();
    bool has_reported = has_al && net_lobby_has_reported(al_copy.id);
    if (has_al && net_lobby_take_edit_prompt()) {
        s_open_edit = true;
        snprintf(s_ed_name, sizeof s_ed_name, "%s", al_copy.name);
        s_ed_type = al_copy.type; s_ed_maxp = al_copy.max_players;
        snprintf(s_ed_maxp_buf, sizeof s_ed_maxp_buf, "%d", s_ed_maxp);
        s_ed_priv = al_copy.is_private; s_ed_pass[0] = 0;
        s_ed_ffa = al_copy.free_for_all; s_ed_stars = al_copy.enforce_stars;
        s_ed_chat = al_copy.chat_enabled; s_ed_mic = (al_copy.type != 2) && al_copy.mic_enabled;
        if (al_copy.level_cap > 0) snprintf(s_ed_lvl, sizeof s_ed_lvl, "%u", al_copy.level_cap);
        else s_ed_lvl[0] = 0;
        s_ed_err[0] = 0;
    }
    NetLobbyPlayer players[NET_LOBBY_MAX_PLAYERS];
    int pcount = has_al ? net_lobby_get_players(players, NET_LOBBY_MAX_PLAYERS) : 0;
    NetDmTab dmtabs[NET_LOBBY_MAX_DM_TABS];
    int dm_count = has_al ? net_lobby_get_dm_tabs(dmtabs, NET_LOBBY_MAX_DM_TABS) : 0;
    bool dm_valid = false;
    for (int i = 0; i < dm_count; i++) if (dmtabs[i].peer_uid == s_active_dm_uid) dm_valid = true;
    if (!dm_valid) s_active_dm_uid = 0;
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
    bool peer_spk[NET_LOBBY_MAX_PLAYERS], peer_blk[NET_LOBBY_MAX_PLAYERS];
    for (int i = 0; i < pcount; i++) {
        peer_blk[i] = !players[i].is_self && net_lobby_is_blocked(players[i].uid);
        peer_spk[i] = !players[i].mic_muted && (players[i].is_self ? self_spk : (!peer_blk[i] && net_voice_is_speaking(players[i].uid)));
    }
    pthread_mutex_unlock(&g_online_lock);

    if (!has_al) {
        s_active_dm_uid = 0;
        static int s_page = 0;
        static int s_ftype = -1, s_fvis = -1, s_fmission = 0, s_frank = -1;
        static char s_flvl[4] = "", s_fid[8] = "";
        static bool s_fchat = false, s_fmic = false;
        static std::vector<std::string> s_blocked_ids;
        static char s_list_copied_id[8] = "";
        static double s_list_copied_until = 0.0;
        static bool s_open_create = false, s_open_filter = false, s_open_join_pw = false, s_open_list_rep = false, s_open_banned = false;
        static NetLobbyInfo s_join_target = {}, s_rep_target = {};
        static char s_join_pw[32] = "", s_join_err[80] = "";
        static std::string s_list_msg;
        static bool s_list_msg_err = false;
        static const char *const k_types[] = { "Casual", "PvP", "Trade" };

        bool prof_has = false, prof_elig = false, prof_valid = false;
        char prof_name[16] = "", prof_err[160] = "";
        uint32_t prof_tid = 0;
        uint8_t prof_mission = 0, prof_maxlv = 0, prof_rank = 0, prof_pchk[6 * 18] = {}, prof_pchk_n = 0;
        launcher_get_online_profile(&prof_has, &prof_elig, &prof_valid, prof_name, &prof_tid,
                                    &prof_mission, &prof_maxlv, &prof_rank, prof_pchk, &prof_pchk_n, prof_err);

        pthread_mutex_lock(&g_online_lock);
        if (!net_lobby_ready()) net_lobby_init();
        if (net_lobby_take_banned_alert()) s_open_banned = true;
        bool nerr = false;
        const char *ns = net_lobby_status(&nerr);
        if (ns && *ns) { s_list_msg = ns; s_list_msg_err = nerr; net_lobby_clear_status(); }
        NetLobbyInfo all[NET_LOBBY_MAX_LIST];
        int nall = net_lobby_get_lobbies(all, NET_LOBBY_MAX_LIST);
        bool refreshing = net_lobby_is_refreshing();
        bool joined_hist[NET_LOBBY_MAX_LIST], rep_hist[NET_LOBBY_MAX_LIST];
        for (int i = 0; i < nall; i++) {
            joined_hist[i] = net_lobby_has_joined(all[i].id);
            rep_hist[i] = net_lobby_has_reported(all[i].id);
        }
        pthread_mutex_unlock(&g_online_lock);

        ImDrawList *dl = ImGui::GetWindowDrawList();
        float avail_w = ImGui::GetContentRegionAvail().x;
        float avail_h = ImGui::GetContentRegionAvail().y;
        ImVec2 top_p = ImGui::GetCursorScreenPos();
        float fs = ImGui::GetFontSize();

        if (!prof_has || !prof_elig || !prof_valid) {
            const char *t_msg = !prof_has ? "No save data found"
                              : !prof_elig ? "Complete the tutorial to unlock Online"
                                           : "Save data verification failed";
            ImVec2 tsz = ImGui::CalcTextSize(t_msg);
            float cy = top_p.y + avail_h * 0.42f;
            dl->AddText(ImVec2(top_p.x + (avail_w - tsz.x) * 0.5f, cy), IM_COL32(255, 248, 241, 255), t_msg);
            const char *sub = !prof_has ? "Start and save your game before using Online Multiplayer."
                            : !prof_elig ? "You need at least 1 Pok\xC3\xA9mon in your party and to join the Galaxy Team."
                                         : (prof_err[0] ? prof_err : "Invalid save or illegal Pok\xC3\xA9mon detected.");
            ImVec2 ssz = ImGui::CalcTextSize(sub);
            dl->AddText(ImVec2(top_p.x + (avail_w - ssz.x) * 0.5f, cy + tsz.y + 12 * s), IM_COL32(185, 174, 204, 255), sub);
            return;
        }

        // Filter & sort (matches launcher 1:1)
        std::string fid_q;
        for (int k = 0; s_fid[k]; k++) {
            char c = s_fid[k];
            if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            if (c != ' ') fid_q.push_back(c);
        }
        int flv = s_flvl[0] ? atoi(s_flvl) : 0;
        if (flv < 1 || flv > 100) flv = 0;
        std::vector<int> filtered;
        for (int i = 0; i < nall; i++) {
            const NetLobbyInfo &l = all[i];
            bool blk = false;
            for (const auto &bid : s_blocked_ids) if (bid == l.id) { blk = true; break; }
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
        int total = (int)filtered.size();
        int total_pages = (total + 9) / 10; if (total_pages < 1) total_pages = 1;
        if (s_page >= total_pages) s_page = total_pages - 1;
        if (s_page < 0) s_page = 0;

        // ---- Header row: Online Multiplayer + [X lobbies] + Create | Refresh | Filter
        ImGui::PushFont(g_menu_font_big ? g_menu_font_big : g_menu_font);
        ImVec2 hsz = ImGui::CalcTextSize("Online Multiplayer");
        dl->AddText(top_p, IM_COL32(255, 248, 241, 255), "Online Multiplayer");
        ImGui::PopFont();
        char cbuf[32]; snprintf(cbuf, sizeof cbuf, total == 1 ? "1 lobby" : "%d lobbies", total);
        ImVec2 csz = ImGui::CalcTextSize(cbuf);
        float cph = fs * 1.1f;
        ImVec2 cp0(top_p.x + hsz.x + 14 * s, top_p.y + (hsz.y - cph) * 0.5f);
        dl->AddRectFilled(cp0, ImVec2(cp0.x + csz.x + 24 * s, cp0.y + cph), IM_COL32(189, 174, 255, 40), cph * 0.5f);
        dl->AddText(ImVec2(cp0.x + 12 * s, cp0.y + (cph - csz.y) * 0.5f), IM_COL32(127, 230, 224, 255), cbuf);

        bool filter_active = s_ftype >= 0 || s_fvis >= 0 || !fid_q.empty() || s_fmission > 0 || s_frank >= 0 || flv > 0 || s_fchat || s_fmic;
        float hbtn_h = fmaxf(44 * s, fs * 1.45f), hbtn_y = top_p.y + (hsz.y - hbtn_h) * 0.5f;
        float rx = top_p.x + avail_w;
        float bw_f = ImGui::CalcTextSize("Filter").x + 58 * s; rx -= bw_f;
        ImGui::SetCursorScreenPos(ImVec2(rx, hbtn_y));
        if (ol_btn("##igl_flt", "Filter", OL_FILTER, true, bw_f, hbtn_h, 0, true, s)) s_open_filter = true;
        if (filter_active) dl->AddCircleFilled(ImVec2(rx + bw_f - 10 * s, hbtn_y + 10 * s), 4.5f * s, IM_COL32(255, 137, 111, 255));
        rx -= 10 * s;
        float bw_r = ImGui::CalcTextSize("Refresh").x + 58 * s; rx -= bw_r;
        ImGui::SetCursorScreenPos(ImVec2(rx, hbtn_y));
        if (ol_btn("##igl_ref", "Refresh", OL_REFRESH, true, bw_r, hbtn_h, 0, true, s)) {
            pthread_mutex_lock(&g_online_lock); net_lobby_refresh(); pthread_mutex_unlock(&g_online_lock);
        }
        rx -= 10 * s;
        float bw_c = ImGui::CalcTextSize("Create").x + 58 * s; rx -= bw_c;
        ImGui::SetCursorScreenPos(ImVec2(rx, hbtn_y));
        if (ol_btn("##igl_cr", "Create", OL_PLUS, true, bw_c, hbtn_h, 1, true, s)) {
            s_ed_name[0] = 0; s_ed_pass[0] = 0; s_ed_lvl[0] = 0;
            s_ed_maxp = 4; snprintf(s_ed_maxp_buf, sizeof s_ed_maxp_buf, "4");
            s_ed_type = 0; s_ed_priv = false; s_ed_ffa = false; s_ed_stars = true; s_ed_chat = true; s_ed_mic = false; s_ed_err[0] = 0;
            s_open_create = true;
        }

        float table_y = top_p.y + fmaxf(hsz.y, hbtn_h) + 18 * s;
        float foot_h = fmaxf(48 * s, fs * 1.55f);
        float list_h = fmaxf(120 * s, (top_p.y + avail_h) - table_y - foot_h - 10 * s);

        if (refreshing) {
            float cy = table_y + list_h * 0.45f, cx = top_p.x + avail_w * 0.5f;
            float phase = (float)fmod(now * 3.0, 3.0);
            for (int d = 0; d < 3; d++) {
                float dist = fabsf(phase - d);
                float lift = dist < 0.7f ? (1.0f - dist / 0.7f) : 0.0f;
                float dh = (12.0f + 16.0f * lift) * s;
                dl->AddRectFilled(ImVec2(cx + (d - 1) * 24 * s - 5 * s, cy - dh * 0.5f),
                                  ImVec2(cx + (d - 1) * 24 * s + 5 * s, cy + dh * 0.5f),
                                  IM_COL32(255, 198, 143, 180 + (int)(75 * lift)), 5 * s);
            }
            const char *lt = "Scanning local LAN...";
            ImVec2 lsz = ImGui::CalcTextSize(lt);
            dl->AddText(ImVec2(cx - lsz.x * 0.5f, cy + 24 * s), IM_COL32(185, 174, 204, 255), lt);
        } else if (total == 0) {
            const char *nt = "No lobbies found";
            ImVec2 nsz = ImGui::CalcTextSize(nt);
            dl->AddText(ImVec2(top_p.x + (avail_w - nsz.x) * 0.5f, table_y + list_h * 0.42f), IM_COL32(255, 248, 241, 255), nt);
            const char *ns2 = "Create a lobby or click Refresh to scan your local / private virtual LAN.";
            ImVec2 ns2z = ImGui::CalcTextSize(ns2);
            dl->AddText(ImVec2(top_p.x + (avail_w - ns2z.x) * 0.5f, table_y + list_h * 0.42f + nsz.y + 10 * s), IM_COL32(185, 174, 204, 255), ns2);
        } else {
            float f_sm = fs * 0.76f;
            float col_lock = 14 * s, col_name = 42 * s, col_type = avail_w * 0.25f, col_req = avail_w * 0.34f;
            float col_host = avail_w * 0.52f, col_id = avail_w * 0.66f, col_pl = avail_w * 0.78f;
            dl->AddText(g_menu_font, f_sm, ImVec2(top_p.x + col_name, table_y), IM_COL32(185, 174, 204, 255), "LOBBY");
            dl->AddText(g_menu_font, f_sm, ImVec2(top_p.x + col_type, table_y), IM_COL32(185, 174, 204, 255), "TYPE");
            dl->AddText(g_menu_font, f_sm, ImVec2(top_p.x + col_req, table_y), IM_COL32(185, 174, 204, 255), "REQUIREMENT");
            dl->AddText(g_menu_font, f_sm, ImVec2(top_p.x + col_host, table_y), IM_COL32(185, 174, 204, 255), "HOST");
            dl->AddText(g_menu_font, f_sm, ImVec2(top_p.x + col_id, table_y), IM_COL32(185, 174, 204, 255), "LOBBY ID");
            dl->AddText(g_menu_font, f_sm, ImVec2(top_p.x + col_pl, table_y), IM_COL32(185, 174, 204, 255), "PLAYERS");
            ImVec2 act_sz = g_menu_font->CalcTextSizeA(f_sm, FLT_MAX, 0, "ACTIONS");
            dl->AddText(g_menu_font, f_sm, ImVec2(top_p.x + avail_w - 18 * s - act_sz.x, table_y), IM_COL32(185, 174, 204, 255), "ACTIONS");

            float row_top = table_y + f_sm + 10 * s;
            int start = s_page * 10, end = start + 10; if (end > total) end = total;
            ImGui::SetCursorScreenPos(ImVec2(top_p.x, row_top));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
            ImGui::BeginChild("##igl_rows", ImVec2(avail_w, (top_p.y + avail_h) - foot_h - 10 * s - row_top), 0);
            ImDrawList *rdl = ImGui::GetWindowDrawList();
            float rw = ImGui::GetContentRegionAvail().x - 2 * s, rh = fmaxf(50 * s, fs * 1.65f);
            const char *row_tip = NULL;
            char req_tip_buf[160] = "";
            for (int r = start; r < end; r++) {
                int idx = filtered[r];
                const NetLobbyInfo &l = all[idx];
                ImVec2 rp0 = ImGui::GetCursorScreenPos(), rp1(rp0.x + rw, rp0.y + rh);
                float rcy = rp0.y + rh * 0.5f;
                rdl->AddRectFilled(rp0, rp1, IM_COL32(37, 32, 57, 215), 11 * s);
                rdl->AddRect(rp0, rp1, IM_COL32(255, 255, 255, 26), 11 * s, 0, 1.0f * s);
                if (l.is_private) ol_icon(rdl, OL_LOCK, ImVec2(rp0.x + col_lock + 6 * s, rcy), fs * 0.65f, IM_COL32(255, 198, 143, 255));
                rdl->AddText(ImVec2(rp0.x + col_name, rcy - fs * 0.5f), IM_COL32(255, 248, 241, 255), l.name);
                if (l.report_count > 2) {
                    ImVec2 nsz = ImGui::CalcTextSize(l.name);
                    char rb[16]; snprintf(rb, sizeof rb, l.report_count >= 5 ? "5+" : "%u", l.report_count);
                    float rwx = rp0.x + col_name + nsz.x + 10 * s;
                    float rbw = 26 * s + g_menu_font->CalcTextSizeA(f_sm, FLT_MAX, 0, rb).x;
                    ImVec2 w0(rwx, rcy - 13 * s), w1(rwx + rbw, rcy + 13 * s);
                    rdl->AddRectFilled(w0, w1, IM_COL32(255, 116, 120, 44), 13 * s);
                    ol_icon(rdl, OL_WARN, ImVec2(rwx + 12 * s, rcy), 14 * s, IM_COL32(255, 138, 112, 255));
                    rdl->AddText(g_menu_font, f_sm, ImVec2(rwx + 21 * s, rcy - f_sm * 0.5f), IM_COL32(255, 198, 143, 255), rb);
                }
                const char *tn = l.type == 1 ? "PvP" : l.type == 2 ? "Trade" : "Casual";
                ImU32 tbg = l.type == 1 ? IM_COL32(255, 137, 111, 46) : l.type == 2 ? IM_COL32(127, 230, 224, 38) : IM_COL32(189, 174, 255, 42);
                ImU32 tfg = l.type == 1 ? IM_COL32(255, 198, 143, 255) : l.type == 2 ? IM_COL32(127, 230, 224, 255) : IM_COL32(189, 174, 255, 255);
                ImVec2 tsz = g_menu_font->CalcTextSizeA(f_sm, FLT_MAX, 0, tn);
                rdl->AddRectFilled(ImVec2(rp0.x + col_type, rcy - 13 * s), ImVec2(rp0.x + col_type + tsz.x + 22 * s, rcy + 13 * s), tbg, 13 * s);
                rdl->AddText(g_menu_font, f_sm, ImVec2(rp0.x + col_type + 11 * s, rcy - tsz.y * 0.5f), tfg, tn);

                // Requirement with crisp vector star (no '?' glyph)
                float qx = rp0.x + col_req;
                char r1[48];
                if (l.type == 2 || l.free_for_all || l.mission_req == 0) snprintf(r1, sizeof r1, "FFA");
                else snprintf(r1, sizeof r1, "M#%u", l.mission_req);
                if (l.level_cap > 0) snprintf(r1 + strlen(r1), sizeof r1 - strlen(r1), " \xC2\xB7 Lv.%u", l.level_cap);
                ImVec2 r1z = g_menu_font->CalcTextSizeA(f_sm, FLT_MAX, 0, r1);
                rdl->AddText(g_menu_font, f_sm, ImVec2(qx, rcy - r1z.y * 0.5f), IM_COL32(224, 215, 232, 255), r1);
                qx += r1z.x + 6 * s;
                if (l.enforce_stars) {
                    rdl->AddText(g_menu_font, f_sm, ImVec2(qx, rcy - r1z.y * 0.5f), IM_COL32(185, 174, 204, 255), "\xC2\xB7");
                    qx += g_menu_font->CalcTextSizeA(f_sm, FLT_MAX, 0, "\xC2\xB7").x + 6 * s;
                    ol_icon(rdl, OL_STAR, ImVec2(qx + f_sm * 0.42f, rcy), f_sm * 0.85f, IM_COL32(255, 198, 143, 255));
                    qx += f_sm * 0.95f;
                    char sb[12]; snprintf(sb, sizeof sb, "%u", l.star_req);
                    ImVec2 sbz = g_menu_font->CalcTextSizeA(f_sm, FLT_MAX, 0, sb);
                    rdl->AddText(g_menu_font, f_sm, ImVec2(qx, rcy - sbz.y * 0.5f), IM_COL32(224, 215, 232, 255), sb);
                    qx += sbz.x + 6 * s;
                }
                if (l.type != 2 && !l.free_for_all && l.mission_req > 0) {
                    ImGui::SetCursorScreenPos(ImVec2(qx, rcy - 11 * s));
                    char iid[24]; snprintf(iid, sizeof iid, "##ir_%d", r);
                    ImGui::InvisibleButton(iid, ImVec2(22 * s, 22 * s));
                    ol_icon(rdl, OL_INFO, ImVec2(qx + 10 * s, rcy), 16 * s, IM_COL32(189, 174, 255, 255));
                    if (ImGui::IsItemHovered()) {
                        snprintf(req_tip_buf, sizeof req_tip_buf, "M#%u: %s", l.mission_req, launcher_pla_mission_title(l.mission_req));
                        row_tip = req_tip_buf;
                    }
                }

                rdl->AddText(g_menu_font, f_sm * 1.05f, ImVec2(rp0.x + col_host, rcy - f_sm * 0.52f), IM_COL32(224, 215, 232, 255), l.host_display);
                rdl->AddText(g_menu_font, f_sm * 1.05f, ImVec2(rp0.x + col_id, rcy - f_sm * 0.52f), IM_COL32(255, 248, 241, 255), l.id);
                float idw = g_menu_font->CalcTextSizeA(f_sm * 1.05f, FLT_MAX, 0, l.id).x;
                bool lcop = (!strcmp(s_list_copied_id, l.id) && now < s_list_copied_until);
                ImGui::PushID(5000 + r);
                ImGui::SetCursorScreenPos(ImVec2(rp0.x + col_id + idw + 8 * s, rcy - 15 * s));
                if (ol_btn("##cp", "", lcop ? OL_CHECK : OL_COPY, true, 30 * s, 30 * s, 0, true, s)) {
                    SDL_SetClipboardText(l.id);
                    snprintf(s_list_copied_id, sizeof s_list_copied_id, "%s", l.id);
                    s_list_copied_until = now + 2.0;
                }
                if (ImGui::IsItemHovered()) row_tip = lcop ? "Copied!" : "Copy ID";

                ol_icon(rdl, OL_USERS, ImVec2(rp0.x + col_pl + 9 * s, rcy), fs * 0.65f, IM_COL32(189, 174, 255, 255));
                char pbuf[24]; snprintf(pbuf, sizeof pbuf, "%u/%u", l.current, l.max_players);
                rdl->AddText(g_menu_font, f_sm * 1.05f, ImVec2(rp0.x + col_pl + 24 * s, rcy - f_sm * 0.52f), IM_COL32(224, 215, 232, 255), pbuf);

                float bsz = fmaxf(34 * s, rh * 0.68f), bx = rp1.x - 12 * s - bsz, by = rcy - bsz * 0.5f;
                ImGui::SetCursorScreenPos(ImVec2(bx, by));
                if (ol_btn("##blk", "", OL_BLOCK, true, bsz, bsz, 0, true, s)) s_blocked_ids.push_back(l.id);
                if (ImGui::IsItemHovered()) row_tip = "Hide lobby";
                bx -= bsz + 6 * s;
                if (joined_hist[idx] && !rep_hist[idx]) {
                    ImGui::SetCursorScreenPos(ImVec2(bx, by));
                    if (ol_btn("##rep", "", OL_FLAG, true, bsz, bsz, 0, true, s)) { s_rep_target = l; s_rep_reason = -1; s_open_list_rep = true; }
                    if (ImGui::IsItemHovered()) row_tip = "Report lobby";
                    bx -= bsz + 6 * s;
                }
                ImGui::SetCursorScreenPos(ImVec2(bx, by));
                if (ol_btn("##join", "", OL_JOIN, true, bsz, bsz, 1, l.current < l.max_players, s)) {
                    if (l.is_private) { s_join_target = l; s_join_pw[0] = 0; s_join_err[0] = 0; s_open_join_pw = true; }
                    else {
                        pthread_mutex_lock(&g_online_lock);
                        net_lobby_join(&l, prof_name, prof_tid, "", prof_mission, prof_maxlv, prof_rank, prof_valid, prof_pchk, prof_pchk_n);
                        pthread_mutex_unlock(&g_online_lock);
                    }
                }
                if (ImGui::IsItemHovered()) row_tip = l.current < l.max_players ? "Join lobby" : "Lobby full";
                ImGui::PopID();
                ImGui::SetCursorScreenPos(ImVec2(rp0.x, rp1.y + 8 * s));
                ImGui::Dummy(ImVec2(1, 1));
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
            if (row_tip) ol_tip(row_tip, s);

            // Pagination footer
            float fy = top_p.y + avail_h - foot_h;
            dl->AddRectFilled(ImVec2(top_p.x, fy), ImVec2(top_p.x + avail_w, fy + foot_h), IM_COL32(37, 32, 57, 175), 10 * s);
            dl->AddRect(ImVec2(top_p.x, fy), ImVec2(top_p.x + avail_w, fy + foot_h), IM_COL32(255, 255, 255, 24), 10 * s, 0, 1.0f * s);
            char rg[48]; snprintf(rg, sizeof rg, "Showing %d\xE2\x80\x93%d of %d", start + 1, end, total);
            dl->AddText(g_menu_font, f_sm * 1.05f, ImVec2(top_p.x + 16 * s, fy + (foot_h - f_sm * 1.05f) * 0.5f), IM_COL32(185, 174, 204, 255), rg);
            float pbw = 104 * s, pbh = foot_h - 14 * s, pby = fy + 7 * s, prx = top_p.x + avail_w - 12 * s - pbw;
            ImGui::SetCursorScreenPos(ImVec2(prx, pby));
            if (ol_btn("##igl_nx", "Next", OL_CHEV_R, true, pbw, pbh, 0, s_page + 1 < total_pages, s)) s_page++;
            char pgt[32]; snprintf(pgt, sizeof pgt, "Page %d / %d", s_page + 1, total_pages);
            ImVec2 pgz = g_menu_font->CalcTextSizeA(f_sm * 1.05f, FLT_MAX, 0, pgt);
            prx -= pgz.x + 22 * s;
            dl->AddText(g_menu_font, f_sm * 1.05f, ImVec2(prx + 4 * s, fy + (foot_h - pgz.y) * 0.5f), IM_COL32(255, 248, 241, 255), pgt);
            prx -= pbw + 12 * s;
            ImGui::SetCursorScreenPos(ImVec2(prx, pby));
            if (ol_btn("##igl_pv", "Prev", OL_CHEV_L, true, pbw, pbh, 0, s_page > 0, s)) s_page--;
        }

        if (!s_list_msg.empty() && total == 0) {
            ImVec2 mz = ImGui::CalcTextSize(s_list_msg.c_str());
            dl->AddText(ImVec2(top_p.x + (avail_w - mz.x) * 0.5f, top_p.y + avail_h - 32 * s),
                        s_list_msg_err ? IM_COL32(255, 138, 112, 255) : IM_COL32(74, 208, 138, 255), s_list_msg.c_str());
        }

        // Listing modals: Create, Join Password, Filter, Report, Banned
        if (s_open_create) { ImGui::OpenPopup("##ig_create_modal"); s_open_create = false; }
        if (s_open_filter) { ImGui::OpenPopup("##ig_filter_modal"); s_open_filter = false; }
        if (s_open_join_pw) { ImGui::OpenPopup("##ig_joinpw_modal"); s_open_join_pw = false; }
        if (s_open_list_rep) { ImGui::OpenPopup("##ig_lrep_modal"); s_open_list_rep = false; }
        if (s_open_banned) { ImGui::OpenPopup("##ig_banned_modal"); s_open_banned = false; }

        ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.09f, 0.078f, 0.157f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.54f, 0.44f, 0.45f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14 * s);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(26 * s, 22 * s));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 9 * s);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.2f * s);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.145f, 0.125f, 0.227f, 1.0f));

        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal("##ig_create_modal", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
            ImGui::TextColored(ImVec4(1.0f, 0.77f, 0.56f, 1.0f), "Create Lobby");
            ImGui::Spacing();
            ImGui::SetNextItemWidth(420 * s); ImGui::InputText("Lobby name (5-15)", s_ed_name, sizeof s_ed_name);
            ImGui::SetNextItemWidth(180 * s); ImGui::Combo("Type", &s_ed_type, k_types, 3);
            int max_cap = (s_ed_type == 2) ? 100 : 5;
            if (s_ed_maxp < 2) s_ed_maxp = 2; if (s_ed_maxp > max_cap) s_ed_maxp = max_cap;
            ImGui::SetNextItemWidth(180 * s); ImGui::SliderInt("Max players", &s_ed_maxp, 2, max_cap);
            ImGui::Checkbox("Private lobby", &s_ed_priv);
            if (s_ed_priv) { ImGui::SetNextItemWidth(420 * s); ImGui::InputText("Password (required)", s_ed_pass, sizeof s_ed_pass, ImGuiInputTextFlags_Password); }
            bool tr = (s_ed_type == 2), ffa_d = tr ? true : s_ed_ffa, mic_d = tr ? false : s_ed_mic;
            ImGui::BeginDisabled(tr);
            if (ImGui::Checkbox(tr ? "Free for all (always on for Trade)" : "Free for all", &ffa_d) && !tr) s_ed_ffa = ffa_d;
            ImGui::EndDisabled();
            ImGui::Checkbox("Enforce Galaxy Star Rank", &s_ed_stars);
            ImGui::Checkbox("Chat enabled", &s_ed_chat);
            ImGui::BeginDisabled(tr);
            if (ImGui::Checkbox(tr ? "Mic enabled (disabled for Trade)" : "Mic enabled", &mic_d) && !tr) s_ed_mic = mic_d;
            ImGui::EndDisabled();
            ImGui::SetNextItemWidth(140 * s); ImGui::InputText("Level cap (1-100)", s_ed_lvl, sizeof s_ed_lvl, ImGuiInputTextFlags_CharsDecimal);
            if (s_ed_err[0]) ImGui::TextColored(ImVec4(1.0f, 0.54f, 0.44f, 1.0f), "%s", s_ed_err);
            ImGui::Spacing();
            if (ol_btn("##cr_go", "Create Lobby", OL_PLUS, true, 200 * s, 46 * s, 1, true, s)) {
                size_t nl = strlen(s_ed_name); int lcap = s_ed_lvl[0] ? atoi(s_ed_lvl) : 0;
                if (nl < 5 || nl > 15) snprintf(s_ed_err, sizeof s_ed_err, "Lobby name must be 5 to 15 characters.");
                else if (s_ed_priv && !s_ed_pass[0]) snprintf(s_ed_err, sizeof s_ed_err, "Password is required for private lobbies.");
                else if (s_ed_lvl[0] && (lcap < 1 || lcap > 100)) snprintf(s_ed_err, sizeof s_ed_err, "Level cap must be 1 to 100.");
                else {
                    static const char *alpha = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
                    uint64_t seed = SDL_GetTicksNS() ^ ((uint64_t)prof_tid * 2654435761ull);
                    char id[7]; for (int k = 0; k < 6; k++) { seed = seed * 6364136223846793005ull + 1; id[k] = alpha[(seed >> 32) % 32]; } id[6] = 0;
                    pthread_mutex_lock(&g_online_lock);
                    net_lobby_create(id, s_ed_name, prof_name, prof_tid, (uint8_t)s_ed_type, (uint8_t)s_ed_maxp, s_ed_priv,
                                     s_ed_priv ? s_ed_pass : "", tr ? true : s_ed_ffa, (tr || s_ed_ffa) ? 0 : prof_mission,
                                     (uint8_t)lcap, s_ed_stars, prof_rank, s_ed_chat, !tr && s_ed_mic);
                    pthread_mutex_unlock(&g_online_lock);
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::SameLine(0, 12 * s);
            if (ol_btn("##cr_no", "Cancel", OL_CHECK, false, 160 * s, 46 * s, 0, true, s)) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal("##ig_joinpw_modal", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
            ImGui::TextColored(ImVec4(1.0f, 0.77f, 0.56f, 1.0f), "Private Lobby");
            ImGui::TextDisabled("%s  (%s)", s_join_target.name, s_join_target.id);
            ImGui::Spacing();
            ImGui::SetNextItemWidth(360 * s); ImGui::InputText("Password", s_join_pw, sizeof s_join_pw, ImGuiInputTextFlags_Password);
            if (s_join_err[0]) ImGui::TextColored(ImVec4(1.0f, 0.54f, 0.44f, 1.0f), "%s", s_join_err);
            ImGui::Spacing();
            if (ol_btn("##jp_go", "Join", OL_JOIN, true, 170 * s, 44 * s, 1, true, s)) {
                if (!s_join_pw[0]) snprintf(s_join_err, sizeof s_join_err, "Please enter the password.");
                else {
                    pthread_mutex_lock(&g_online_lock);
                    net_lobby_join(&s_join_target, prof_name, prof_tid, s_join_pw, prof_mission, prof_maxlv, prof_rank, prof_valid, prof_pchk, prof_pchk_n);
                    pthread_mutex_unlock(&g_online_lock);
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::SameLine(0, 12 * s);
            if (ol_btn("##jp_no", "Cancel", OL_CHECK, false, 170 * s, 44 * s, 0, true, s)) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal("##ig_filter_modal", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
            static const char *const k_ft[] = { "All", "Casual", "PvP", "Trade" };
            static const char *const k_fv[] = { "All", "Public", "Private" };
            ImGui::TextColored(ImVec4(1.0f, 0.77f, 0.56f, 1.0f), "Filter Lobbies");
            ImGui::Spacing();
            int ft = s_ftype + 1, fv = s_fvis + 1, fr = s_frank + 1;
            ImGui::SetNextItemWidth(180 * s); if (ImGui::Combo("Type", &ft, k_ft, 4)) s_ftype = ft - 1;
            ImGui::SetNextItemWidth(180 * s); if (ImGui::Combo("Visibility", &fv, k_fv, 3)) s_fvis = fv - 1;
            ImGui::SetNextItemWidth(180 * s); ImGui::SliderInt("Max mission (0=Any)", &s_fmission, 0, 27);
            ImGui::SetNextItemWidth(180 * s); if (ImGui::SliderInt("Galaxy rank (-1=Any)", &fr, 0, 11)) s_frank = fr - 1;
            ImGui::SetNextItemWidth(140 * s); ImGui::InputText("Level cap (1-100)", s_flvl, sizeof s_flvl, ImGuiInputTextFlags_CharsDecimal);
            ImGui::SetNextItemWidth(220 * s); ImGui::InputText("Lobby ID", s_fid, sizeof s_fid, ImGuiInputTextFlags_CharsUppercase);
            ImGui::Checkbox("Chat enabled", &s_fchat); ImGui::SameLine(0, 18 * s); ImGui::Checkbox("Mic enabled", &s_fmic);
            ImGui::Spacing();
            if (ol_btn("##fl_clr", "Clear", OL_CHECK, false, 170 * s, 44 * s, 0, true, s)) {
                s_ftype = -1; s_fvis = -1; s_fmission = 0; s_frank = -1; s_flvl[0] = 0; s_fid[0] = 0; s_fchat = false; s_fmic = false; s_page = 0;
            }
            ImGui::SameLine(0, 12 * s);
            if (ol_btn("##fl_ok", "Apply", OL_CHECK, true, 170 * s, 44 * s, 1, true, s)) { s_page = 0; ImGui::CloseCurrentPopup(); }
            ImGui::EndPopup();
        }
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal("##ig_lrep_modal", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
            ImGui::TextColored(ImVec4(1.0f, 0.77f, 0.56f, 1.0f), "Report Lobby");
            ImGui::TextDisabled("%s  (%s)", s_rep_target.name, s_rep_target.id);
            ImGui::Spacing();
            for (int r = 0; r < 5; r++) if (ImGui::RadioButton(k_rep_reasons[r], s_rep_reason == r)) s_rep_reason = r;
            ImGui::Spacing();
            if (ol_btn("##lr_go", "Submit Report", OL_FLAG, true, 200 * s, 44 * s, 1, s_rep_reason >= 0, s)) {
                pthread_mutex_lock(&g_online_lock); net_lobby_report(s_rep_target.id, (uint8_t)s_rep_reason); pthread_mutex_unlock(&g_online_lock);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine(0, 12 * s);
            if (ol_btn("##lr_no", "Cancel", OL_CHECK, false, 160 * s, 44 * s, 0, true, s)) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal("##ig_banned_modal", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
            ImGui::TextColored(ImVec4(1.0f, 0.54f, 0.44f, 1.0f), "Banned");
            ImGui::Spacing();
            ImGui::Text("You are banned from this lobby.");
            ImGui::Spacing();
            if (ol_btn("##bn_ok", "OK", OL_CHECK, false, 240 * s, 44 * s, 1, true, s)) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        ImGui::PopStyleColor(3);
        ImGui::PopStyleVar(4);
        return;
    }

    bool voice_ok = (al_copy.type != 2) && al_copy.mic_enabled;
    const char *tname = (al_copy.type == 1) ? "PvP" : (al_copy.type == 2) ? "Trade" : "Casual";
    ImU32 tbg = al_copy.type == 1 ? IM_COL32(255, 137, 111, 46)
              : al_copy.type == 2 ? IM_COL32(127, 230, 224, 38)
                                  : IM_COL32(189, 174, 255, 42);
    ImU32 tfg = al_copy.type == 1 ? IM_COL32(255, 198, 143, 255)
              : al_copy.type == 2 ? IM_COL32(127, 230, 224, 255)
                                  : IM_COL32(189, 174, 255, 255);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    float avail_w = ImGui::GetContentRegionAvail().x;
    float avail_h = ImGui::GetContentRegionAvail().y;
    ImVec2 top_p = ImGui::GetCursorScreenPos();
    float fs = ImGui::GetFontSize();

    // ---- Header row: Lobby name + Type pill + [Edit] [Report] [Exit]
    ImGui::PushFont(g_menu_font_big ? g_menu_font_big : g_menu_font);
    ImVec2 hsz = ImGui::CalcTextSize(al_copy.name);
    dl->AddText(top_p, IM_COL32(255, 248, 241, 255), al_copy.name);
    ImGui::PopFont();
    ImVec2 tsz = ImGui::CalcTextSize(tname);
    float pill_h = fs * 1.15f, pill_w = tsz.x + 28 * s;
    ImVec2 bp0(top_p.x + hsz.x + 16 * s, top_p.y + (hsz.y - pill_h) * 0.5f);
    dl->AddRectFilled(bp0, ImVec2(bp0.x + pill_w, bp0.y + pill_h), tbg, pill_h * 0.5f);
    dl->AddText(ImVec2(bp0.x + 14 * s, bp0.y + (pill_h - tsz.y) * 0.5f), tfg, tname);

    float hbtn_h = fmaxf(44 * s, fs * 1.45f);
    float hbtn_y = top_p.y + (hsz.y - hbtn_h) * 0.5f;
    float rx = top_p.x + avail_w;
    if (!am_host && !has_reported) {
        float bw = ImGui::CalcTextSize("Report").x + 56 * s;
        rx -= bw;
        ImGui::SetCursorScreenPos(ImVec2(rx, hbtn_y));
        if (ol_btn("##ig_rep", "Report", OL_FLAG, true, bw, hbtn_h, 0, true, s)) { s_rep_reason = -1; s_open_report = true; }
        rx -= 10 * s;
    }
    {
        float bw = ImGui::CalcTextSize("Exit").x + 56 * s;
        rx -= bw;
        ImGui::SetCursorScreenPos(ImVec2(rx, hbtn_y));
        if (ol_btn("##ig_exit", "Exit", OL_EXIT, true, bw, hbtn_h, 2, true, s)) s_open_leave = true;
        rx -= 10 * s;
    }
    if (am_host) {
        float bw = ImGui::CalcTextSize("Edit").x + 56 * s;
        rx -= bw;
        ImGui::SetCursorScreenPos(ImVec2(rx, hbtn_y));
        if (ol_btn("##ig_edit", "Edit", OL_EDIT, true, bw, hbtn_h, 0, true, s)) {
            snprintf(s_ed_name, sizeof s_ed_name, "%s", al_copy.name);
            s_ed_type = al_copy.type; s_ed_maxp = al_copy.max_players;
            snprintf(s_ed_maxp_buf, sizeof s_ed_maxp_buf, "%d", s_ed_maxp);
            s_ed_priv = al_copy.is_private; s_ed_pass[0] = 0;
            s_ed_ffa = al_copy.free_for_all; s_ed_stars = al_copy.enforce_stars;
            s_ed_chat = al_copy.chat_enabled; s_ed_mic = (al_copy.type != 2) && al_copy.mic_enabled;
            if (al_copy.level_cap > 0) snprintf(s_ed_lvl, sizeof s_ed_lvl, "%u", al_copy.level_cap);
            else s_ed_lvl[0] = 0;
            s_ed_err[0] = 0;
            s_open_edit = true;
        }
    }

    float body_y = top_p.y + fmaxf(hsz.y, hbtn_h) + 18 * s;
    float body_h = fmaxf(240 * s, (top_p.y + avail_h) - body_y);
    float col_gap = 20 * s;
    float right_w = fmaxf(360 * s, avail_w * 0.37f);
    float players_w = avail_w - right_w - col_gap;

    // ---- Left column: Players card
    ImVec2 pc0(top_p.x, body_y), pc1(pc0.x + players_w, body_y + body_h);
    dl->AddRectFilled(pc0, pc1, IM_COL32(37, 32, 57, 215), 14 * s);
    dl->AddRect(pc0, pc1, IM_COL32(255, 255, 255, 28), 14 * s, 0, 1.2f * s);
    ImVec2 phead_pos(pc0.x + 22 * s, pc0.y + 18 * s);
    dl->AddText(phead_pos, IM_COL32(255, 248, 241, 255), "Players");
    float pw_t = ImGui::CalcTextSize("Players").x;
    float ic_x = phead_pos.x + pw_t + 22 * s, ic_y = phead_pos.y + fs * 0.5f;
    ol_icon(dl, OL_USERS, ImVec2(ic_x, ic_y), fs * 0.85f, IM_COL32(189, 174, 255, 255));
    char cnt_buf[24]; snprintf(cnt_buf, sizeof cnt_buf, "%d/%u", pcount, al_copy.max_players);
    dl->AddText(ImVec2(ic_x + fs * 0.65f, phead_pos.y), IM_COL32(224, 215, 232, 255), cnt_buf);
    float rbx = ic_x + fs * 0.65f + ImGui::CalcTextSize(cnt_buf).x + 14 * s;
    char rbadge[96] = "";
    size_t rpos = 0;
    if (al_copy.type == 2) rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, "FFA");
    else if (al_copy.free_for_all || al_copy.mission_req == 0) rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, "Free for all");
    else rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, "Mission %u", al_copy.mission_req);
    if (al_copy.level_cap > 0) rpos += snprintf(rbadge + rpos, sizeof rbadge - rpos, " \xC2\xB7 Lv.%u", al_copy.level_cap);
    float f_rb = fs * 0.80f;
    ImVec2 rbsz = g_menu_font->CalcTextSizeA(f_rb, FLT_MAX, 0, rbadge);
    float star_extra = 0.0f;
    char st_txt[16] = "";
    ImVec2 st_sz(0, 0);
    if (al_copy.enforce_stars) {
        snprintf(st_txt, sizeof st_txt, "%u", al_copy.star_req);
        st_sz = g_menu_font->CalcTextSizeA(f_rb, FLT_MAX, 0, st_txt);
        star_extra = g_menu_font->CalcTextSizeA(f_rb, FLT_MAX, 0, " \xC2\xB7 ").x + f_rb * 0.95f + 3 * s + st_sz.x;
    }
    float rbh = f_rb * 1.38f;
    dl->AddRectFilled(ImVec2(rbx, ic_y - rbh * 0.5f), ImVec2(rbx + rbsz.x + star_extra + 20 * s, ic_y + rbh * 0.5f),
                      IM_COL32(189, 174, 255, 36), rbh * 0.5f);
    dl->AddText(g_menu_font, f_rb, ImVec2(rbx + 10 * s, ic_y - rbsz.y * 0.5f), IM_COL32(189, 174, 255, 255), rbadge);
    if (al_copy.enforce_stars) {
        float sx = rbx + 10 * s + rbsz.x;
        ImVec2 dotz = g_menu_font->CalcTextSizeA(f_rb, FLT_MAX, 0, " \xC2\xB7 ");
        dl->AddText(g_menu_font, f_rb, ImVec2(sx, ic_y - dotz.y * 0.5f), IM_COL32(189, 174, 255, 255), " \xC2\xB7 ");
        sx += dotz.x;
        ol_icon(dl, OL_STAR, ImVec2(sx + f_rb * 0.42f, ic_y), f_rb * 0.88f, IM_COL32(255, 198, 143, 255));
        sx += f_rb * 0.95f + 3 * s;
        dl->AddText(g_menu_font, f_rb, ImVec2(sx, ic_y - st_sz.y * 0.5f), IM_COL32(189, 174, 255, 255), st_txt);
    }

    if (voice_ok) {
        float mbtn_sz = fmaxf(40 * s, fs * 1.3f);
        ImGui::SetCursorScreenPos(ImVec2(pc1.x - 20 * s - mbtn_sz, ic_y - mbtn_sz * 0.5f));
        bool mic_on_ui = g_settings.mic_enabled && !self_muted;
        if (ol_btn("##ig_mictog", "", mic_on_ui ? OL_MIC : OL_MIC_OFF, true, mbtn_sz, mbtn_sz,
                   mic_on_ui ? (self_spk ? 1 : 0) : 2, !self_muted, s)) {
            g_settings.mic_enabled = !g_settings.mic_enabled;
            settings_save();
        }
        if (ImGui::IsItemHovered()) {
            if (self_muted) ol_tip("Muted by host", s);
            else {
                const char *mkn = SDL_GetScancodeName((SDL_Scancode)g_settings.mic_toggle_key);
                char mtip[64];
                snprintf(mtip, sizeof mtip, "%s (%s)", g_settings.mic_enabled ? "Mute mic" : "Unmute mic",
                         (mkn && *mkn) ? mkn : "M");
                ol_tip(mtip, s);
            }
        }
    }

    int act_kick = -1, act_ban = -1, act_host = -1, act_mute = -1;
    uint64_t act_dm_uid = 0, act_blk_uid = 0;
    char act_dm_name[16] = "", act_blk_name[16] = "";
    const char *hover_tip = NULL;

    float list_top = pc0.y + 26 * s + fmaxf(fs * 1.3f, 44 * s);
    ImGui::SetCursorScreenPos(ImVec2(pc0.x + 16 * s, list_top));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##ig_players", ImVec2(players_w - 32 * s, pc1.y - list_top - 14 * s), 0);
    ImDrawList *pdl = ImGui::GetWindowDrawList();
    float row_h = fmaxf(52 * s, fs * 1.72f);
    float row_w = ImGui::GetContentRegionAvail().x;
    for (int i = 0; i < pcount; i++) {
        const NetLobbyPlayer &pl = players[i];
        ImVec2 rp0 = ImGui::GetCursorScreenPos(), rp1(rp0.x + row_w, rp0.y + row_h);
        pdl->AddRectFilled(rp0, rp1, pl.is_host ? IM_COL32(255, 137, 111, 20) : IM_COL32(255, 255, 255, 13), 10 * s);
        pdl->AddRect(rp0, rp1, IM_COL32(255, 255, 255, 24), 10 * s, 0, 1.0f * s);
        float rcy = rp0.y + row_h * 0.5f;
        if (voice_ok && peer_spk[i])
            pdl->AddCircleFilled(ImVec2(rp0.x + 14 * s, rcy), 5.5f * s, IM_COL32(74, 208, 138, 255), 12);
        float tx = rp0.x + 28 * s;
        ImVec2 nsz = ImGui::CalcTextSize(pl.name);
        pdl->AddText(ImVec2(tx, rcy - nsz.y * 0.5f), IM_COL32(255, 248, 241, 255), pl.name);
        tx += nsz.x + 12 * s;
        auto draw_tag = [&](const char *txt, ImU32 bgc, ImU32 fgc) {
            ImVec2 sz = ImGui::CalcTextSize(txt);
            float th = sz.y + 6 * s, tw = sz.x + 18 * s;
            pdl->AddRectFilled(ImVec2(tx, rcy - th * 0.5f), ImVec2(tx + tw, rcy + th * 0.5f), bgc, th * 0.5f);
            pdl->AddText(ImVec2(tx + 9 * s, rcy - sz.y * 0.5f), fgc, txt);
            tx += tw + 8 * s;
        };
        if (pl.is_host) draw_tag("Host", IM_COL32(255, 137, 111, 44), IM_COL32(255, 198, 143, 255));
        if (pl.is_self) draw_tag("You", IM_COL32(127, 230, 224, 38), IM_COL32(127, 230, 224, 255));
        if (pl.mic_muted) draw_tag("Muted", IM_COL32(255, 137, 111, 38), IM_COL32(255, 198, 143, 255));
        if (peer_blk[i]) draw_tag("Blocked", IM_COL32(255, 116, 120, 38), IM_COL32(255, 138, 112, 255));

        if (!pl.is_self) {
            ImGui::PushID(2000 + i);
            float bsz = fmaxf(38 * s, row_h * 0.68f), bgap = 7 * s;
            float bx = rp1.x - 12 * s - bsz, by = rcy - bsz * 0.5f;
            if (am_host && !pl.is_host) {
                ImGui::SetCursorScreenPos(ImVec2(bx, by));
                if (ol_btn("##ban", "", OL_BAN, true, bsz, bsz, 2, true, s)) act_ban = i;
                if (ImGui::IsItemHovered()) hover_tip = "Ban";
                bx -= bsz + bgap;
                ImGui::SetCursorScreenPos(ImVec2(bx, by));
                if (ol_btn("##kick", "", OL_KICK, true, bsz, bsz, 0, true, s)) act_kick = i;
                if (ImGui::IsItemHovered()) hover_tip = "Kick";
                bx -= bsz + bgap;
                ImGui::SetCursorScreenPos(ImVec2(bx, by));
                if (ol_btn("##blk", "", OL_BLOCK, true, bsz, bsz, peer_blk[i] ? 2 : 0, true, s)) {
                    act_blk_uid = pl.uid; snprintf(act_blk_name, sizeof act_blk_name, "%s", pl.name);
                }
                if (ImGui::IsItemHovered()) hover_tip = peer_blk[i] ? "Unblock" : "Block chat & mic";
                bx -= bsz + bgap;
                if (voice_ok) {
                    ImGui::SetCursorScreenPos(ImVec2(bx, by));
                    if (ol_btn("##fmute", "", pl.mic_muted ? OL_MIC_OFF : OL_MIC, true, bsz, bsz, pl.mic_muted ? 2 : 0, true, s))
                        act_mute = i;
                    if (ImGui::IsItemHovered()) hover_tip = pl.mic_muted ? "Unmute mic" : "Force mute mic";
                    bx -= bsz + bgap;
                }
                ImGui::SetCursorScreenPos(ImVec2(bx, by));
                if (ol_btn("##mkh", "", OL_CROWN, true, bsz, bsz, 0, true, s)) act_host = i;
                if (ImGui::IsItemHovered()) hover_tip = "Make Host";
                bx -= bsz + bgap;
                ImGui::SetCursorScreenPos(ImVec2(bx, by));
                if (ol_btn("##dm", "", OL_CHAT, true, bsz, bsz, 0, true, s)) {
                    act_dm_uid = pl.uid; snprintf(act_dm_name, sizeof act_dm_name, "%s", pl.name);
                }
                if (ImGui::IsItemHovered()) hover_tip = "Chat";
            } else {
                ImGui::SetCursorScreenPos(ImVec2(bx, by));
                if (ol_btn("##blk", "", OL_BLOCK, true, bsz, bsz, peer_blk[i] ? 2 : 0, true, s)) {
                    act_blk_uid = pl.uid; snprintf(act_blk_name, sizeof act_blk_name, "%s", pl.name);
                }
                if (ImGui::IsItemHovered()) hover_tip = peer_blk[i] ? "Unblock" : "Block chat & mic";
                bx -= bsz + bgap;
                ImGui::SetCursorScreenPos(ImVec2(bx, by));
                if (ol_btn("##dm", "", OL_CHAT, true, bsz, bsz, 0, true, s)) {
                    act_dm_uid = pl.uid; snprintf(act_dm_name, sizeof act_dm_name, "%s", pl.name);
                }
                if (ImGui::IsItemHovered()) hover_tip = "Chat";
            }
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos(ImVec2(rp0.x, rp1.y + 8 * s));
        ImGui::Dummy(ImVec2(1, 1));
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    if (hover_tip) ol_tip(hover_tip, s);

    if (act_dm_uid || act_blk_uid || act_mute >= 0 || act_host >= 0 || act_kick >= 0 || act_ban >= 0) {
        pthread_mutex_lock(&g_online_lock);
        if (act_dm_uid) { if (net_lobby_open_dm(act_dm_uid, act_dm_name)) s_active_dm_uid = act_dm_uid; }
        else if (act_blk_uid) { net_lobby_toggle_block(act_blk_uid, act_blk_name); if (s_active_dm_uid == act_blk_uid) s_active_dm_uid = 0; }
        else if (act_mute >= 0) net_lobby_toggle_mic_mute(act_mute);
        else if (act_host >= 0) net_lobby_make_host(act_host);
        else if (act_kick >= 0) net_lobby_kick(act_kick);
        else if (act_ban >= 0) net_lobby_ban(act_ban);
        pthread_mutex_unlock(&g_online_lock);
    }

    // ---- Right top: Lobby ID card
    float rx0 = top_p.x + players_w + col_gap;
    float id_h = al_copy.is_private ? (128 * s) : (104 * s);
    ImVec2 ic0(rx0, body_y), ic1(rx0 + right_w, body_y + id_h);
    dl->AddRectFilled(ic0, ic1, IM_COL32(37, 32, 57, 215), 14 * s);
    dl->AddRect(ic0, ic1, IM_COL32(255, 255, 255, 28), 14 * s, 0, 1.2f * s);
    dl->AddText(ImVec2(ic0.x + 20 * s, ic0.y + 14 * s), IM_COL32(189, 174, 255, 255), "LOBBY ID");
    ImGui::PushFont(g_menu_font_big ? g_menu_font_big : g_menu_font);
    dl->AddText(ImVec2(ic0.x + 20 * s, ic0.y + 14 * s + fs * 0.9f), IM_COL32(255, 248, 241, 255), al_copy.id);
    ImGui::PopFont();
    bool id_copied = now < s_copied_until;
    float cp_sz = fmaxf(44 * s, fs * 1.4f);
    ImGui::SetCursorScreenPos(ImVec2(ic1.x - 20 * s - cp_sz, ic0.y + (id_h - cp_sz) * 0.5f));
    if (ol_btn("##ig_cpid", "", id_copied ? OL_CHECK : OL_COPY, true, cp_sz, cp_sz, 0, true, s)) {
        SDL_SetClipboardText(al_copy.id);
        s_copied_until = now + 2.0;
    }
    if (al_copy.is_private) {
        ol_icon(dl, OL_LOCK, ImVec2(ic0.x + 28 * s, ic1.y - 22 * s), 18 * s, IM_COL32(255, 198, 143, 255));
        dl->AddText(ImVec2(ic0.x + 44 * s, ic1.y - 22 * s - fs * 0.5f), IM_COL32(224, 215, 232, 255), "Private lobby");
    }

    // ---- Right bottom: Chat card (bottom aligned with Players card)
    float chat_y = body_y + id_h + 16 * s;
    float chat_h = (body_y + body_h) - chat_y;
    ImVec2 cc0(rx0, chat_y), cc1(rx0 + right_w, chat_y + chat_h);
    dl->AddRectFilled(cc0, cc1, IM_COL32(37, 32, 57, 215), 14 * s);
    dl->AddRect(cc0, cc1, IM_COL32(255, 255, 255, 28), 14 * s, 0, 1.2f * s);

    float tab_row_y = cc0.y + 12 * s, tab_h = fmaxf(34 * s, fs * 1.15f);
    uint64_t close_dm_uid = 0;
    if (dm_count == 0) {
        dl->AddText(ImVec2(cc0.x + 18 * s, tab_row_y + (tab_h - fs) * 0.5f), IM_COL32(255, 248, 241, 255), "Chat");
    } else {
        ImGui::SetCursorScreenPos(ImVec2(cc0.x + 14 * s, tab_row_y));
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::BeginChild("##ig_dmtabs", ImVec2(right_w - 28 * s, tab_h + 2 * s), 0, ImGuiWindowFlags_HorizontalScrollbar);
        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) && ImGui::GetIO().MouseWheel != 0.0f)
            ImGui::SetScrollX(ImGui::GetScrollX() - ImGui::GetIO().MouseWheel * 48.0f * s);
        ImDrawList *tdl = ImGui::GetWindowDrawList();
        auto dm_tab_btn = [&](const char *tid, const char *tlabel, bool active, bool unread, bool closable, bool *closed_out) {
            ImVec2 sz = ImGui::CalcTextSize(tlabel);
            float tw = sz.x + 22 * s + (unread ? 12 * s : 0) + (closable ? 20 * s : 0);
            ImVec2 tp0 = ImGui::GetCursorScreenPos(), tp1(tp0.x + tw, tp0.y + tab_h);
            bool click = ImGui::InvisibleButton(tid, ImVec2(tw, tab_h));
            bool hot = ImGui::IsItemHovered();
            tdl->AddRectFilled(tp0, tp1, active ? IM_COL32(255, 137, 111, 52) : (hot ? IM_COL32(255, 255, 255, 28) : IM_COL32(255, 255, 255, 12)), 8 * s);
            if (active) tdl->AddRect(tp0, tp1, IM_COL32(255, 137, 111, 180), 8 * s, 0, 1.0f * s);
            tdl->AddText(ImVec2(tp0.x + 11 * s, tp0.y + (tab_h - sz.y) * 0.5f), active ? IM_COL32(255, 198, 143, 255) : IM_COL32(224, 215, 232, 255), tlabel);
            if (unread) tdl->AddCircleFilled(ImVec2(tp0.x + 11 * s + sz.x + 8 * s, tp0.y + tab_h * 0.5f), 4.0f * s, IM_COL32(255, 116, 120, 255), 10);
            if (closable && closed_out) {
                ImVec2 mp = ImGui::GetIO().MousePos;
                if (click && mp.x > tp1.x - 22 * s) { *closed_out = true; click = false; }
                tdl->AddText(ImVec2(tp1.x - 18 * s, tp0.y + (tab_h - sz.y) * 0.5f), IM_COL32(185, 174, 204, 255), "\xC3\x97");
            }
            ImGui::SameLine(0, 6 * s);
            return click;
        };
        if (dm_tab_btn("##ig_tab_pub", "Public", s_active_dm_uid == 0, s_pub_unread, false, NULL)) s_active_dm_uid = 0;
        for (int ti = 0; ti < dm_count; ti++) {
            char tid[32]; snprintf(tid, sizeof tid, "##ig_dm_%d", ti);
            bool cl = false;
            if (dm_tab_btn(tid, dmtabs[ti].peer_name, s_active_dm_uid == dmtabs[ti].peer_uid, dmtabs[ti].unread > 0, true, &cl))
                s_active_dm_uid = dmtabs[ti].peer_uid;
            if (cl) close_dm_uid = dmtabs[ti].peer_uid;
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();
    }
    if (close_dm_uid) {
        pthread_mutex_lock(&g_online_lock);
        net_lobby_close_dm(close_dm_uid);
        pthread_mutex_unlock(&g_online_lock);
        if (s_active_dm_uid == close_dm_uid) s_active_dm_uid = 0;
    }

    float msg_top = tab_row_y + tab_h + 10 * s;
    float input_h = fmaxf(44 * s, fs * 1.45f);
    float msg_h = fmaxf(60 * s, (cc1.y - 16 * s - input_h - 12 * s) - msg_top);
    dl->AddLine(ImVec2(cc0.x + 14 * s, msg_top - 4 * s), ImVec2(cc1.x - 14 * s, msg_top - 4 * s), IM_COL32(255, 255, 255, 24), 1.0f * s);
    ImGui::SetCursorScreenPos(ImVec2(cc0.x + 14 * s, msg_top));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##ig_chatlog", ImVec2(right_w - 28 * s, msg_h), 0);
    for (int i = 0; i < ccount; i++) {
        if (chat[i].is_system) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.73f, 0.68f, 0.80f, 1.0f));
            ImGui::TextWrapped("%s", chat[i].text);
            ImGui::PopStyleColor();
        } else {
            ImVec4 nc = chat[i].is_self ? ImVec4(1.0f, 0.77f, 0.56f, 1.0f) : ImVec4(0.74f, 0.68f, 1.0f, 1.0f);
            ImGui::TextColored(nc, "%s:", chat[i].sender);
            ImGui::SameLine(0, 8 * s);
            ImGui::TextWrapped("%s", chat[i].text);
        }
    }
    static int s_last_ccount = 0;
    if (ccount > s_last_ccount || s_last_tab_uid != s_active_dm_uid) ImGui::SetScrollHereY(1.0f);
    s_last_ccount = ccount;
    s_last_tab_uid = s_active_dm_uid;
    ImGui::EndChild();
    ImGui::PopStyleColor();

    float iy = cc1.y - 14 * s - input_h;
    bool chat_on = (s_active_dm_uid != 0) || al_copy.chat_enabled;
    float send_w = chat_on ? input_h : 0.0f;
    float in_w = right_w - 28 * s - (chat_on ? send_w + 8 * s : 0.0f);
    ImGui::SetCursorScreenPos(ImVec2(cc0.x + 14 * s, iy));
    ImGui::BeginDisabled(!chat_on);
    ImGui::SetNextItemWidth(in_w);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, chat_on ? ImVec4(0.145f, 0.125f, 0.227f, 1.0f) : ImVec4(0.11f, 0.095f, 0.17f, 0.8f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.29f, 0.25f, 0.42f, chat_on ? 0.95f : 0.45f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 10 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.3f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14 * s, fmaxf(6 * s, (input_h - fs) * 0.5f)));
    bool enter_send = ImGui::InputTextWithHint("##ig_chatin",
                                               chat_on ? (s_active_dm_uid ? "Message player..." : "Type a message...") : "Chat disabled by host",
                                               s_chat_in, sizeof s_chat_in, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    ImGui::EndDisabled();
    bool do_send = chat_on && enter_send;
    if (chat_on) {
        ImGui::SetCursorScreenPos(ImVec2(cc0.x + 14 * s + in_w + 8 * s, iy));
        if (ol_btn("##ig_send", "", OL_SEND, true, send_w, input_h, 1, true, s)) do_send = true;
    }
    if (do_send && s_chat_in[0]) {
        pthread_mutex_lock(&g_online_lock);
        bool ok = (s_active_dm_uid == 0) ? net_lobby_send_chat(s_chat_in) : net_lobby_send_dm(s_active_dm_uid, s_chat_in);
        pthread_mutex_unlock(&g_online_lock);
        if (ok) s_chat_in[0] = 0;
    }

    // ---- In-game modals: Edit Lobby, Report Lobby, Leave Lobby?
    if (s_open_edit) { ImGui::OpenPopup("##ig_edit_modal"); s_open_edit = false; }
    if (s_open_report) { ImGui::OpenPopup("##ig_rep_modal"); s_open_report = false; }
    if (s_open_leave) { ImGui::OpenPopup("##ig_leave_modal"); s_open_leave = false; }

    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.09f, 0.078f, 0.157f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.54f, 0.44f, 0.45f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(26 * s, 22 * s));

    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("##ig_leave_modal", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::TextColored(ImVec4(1.0f, 0.77f, 0.56f, 1.0f), "Leave Lobby?");
        ImGui::Spacing();
        ImGui::Text("Are you sure you want to leave \"%s\"?", al_copy.name);
        ImGui::Spacing();
        if (ol_btn("##lv_yes", "Leave", OL_EXIT, true, 170 * s, 46 * s, 1, true, s)) {
            pthread_mutex_lock(&g_online_lock);
            net_lobby_leave();
            pthread_mutex_unlock(&g_online_lock);
            s_active_dm_uid = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine(0, 12 * s);
        if (ol_btn("##lv_no", "Cancel", OL_CHECK, false, 170 * s, 46 * s, 0, true, s)) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("##ig_rep_modal", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::TextColored(ImVec4(1.0f, 0.77f, 0.56f, 1.0f), "Report Lobby");
        ImGui::TextDisabled("%s  (%s)", al_copy.name, al_copy.id);
        ImGui::Spacing();
        for (int r = 0; r < 5; r++) {
            if (ImGui::RadioButton(k_rep_reasons[r], s_rep_reason == r)) s_rep_reason = r;
        }
        ImGui::Spacing();
        if (ol_btn("##rp_go", "Submit Report", OL_FLAG, true, 200 * s, 46 * s, 1, s_rep_reason >= 0, s)) {
            pthread_mutex_lock(&g_online_lock);
            net_lobby_report(al_copy.id, (uint8_t)s_rep_reason);
            pthread_mutex_unlock(&g_online_lock);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine(0, 12 * s);
        if (ol_btn("##rp_no", "Cancel", OL_CHECK, false, 160 * s, 46 * s, 0, true, s)) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("##ig_edit_modal", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::TextColored(ImVec4(1.0f, 0.77f, 0.56f, 1.0f), "Edit Lobby");
        ImGui::Spacing();
        ImGui::SetNextItemWidth(420 * s);
        ImGui::InputText("Lobby name (5-15)", s_ed_name, sizeof s_ed_name);
        static const char *const k_types[] = { "Casual", "PvP", "Trade" };
        ImGui::SetNextItemWidth(180 * s);
        ImGui::Combo("Type", &s_ed_type, k_types, 3);
        int min_p = pcount > 2 ? pcount : 2;
        int max_cap = (s_ed_type == 2) ? 100 : (min_p > 5 ? min_p : 5);
        if (s_ed_maxp < min_p) s_ed_maxp = min_p;
        if (s_ed_maxp > max_cap) s_ed_maxp = max_cap;
        ImGui::SetNextItemWidth(180 * s);
        ImGui::SliderInt("Max players", &s_ed_maxp, min_p, max_cap);
        ImGui::Checkbox("Private lobby", &s_ed_priv);
        if (s_ed_priv) {
            ImGui::SetNextItemWidth(420 * s);
            ImGui::InputText("New password (blank = keep)", s_ed_pass, sizeof s_ed_pass, ImGuiInputTextFlags_Password);
        }
        bool tr = (s_ed_type == 2);
        bool ffa_d = tr ? true : s_ed_ffa;
        ImGui::BeginDisabled(tr);
        if (ImGui::Checkbox(tr ? "Free for all (always on for Trade)" : "Free for all", &ffa_d) && !tr) s_ed_ffa = ffa_d;
        ImGui::EndDisabled();
        ImGui::Checkbox("Enforce Galaxy Star Rank", &s_ed_stars);
        ImGui::Checkbox("Chat enabled", &s_ed_chat);
        bool mic_d = tr ? false : s_ed_mic;
        ImGui::BeginDisabled(tr);
        if (ImGui::Checkbox(tr ? "Mic enabled (disabled for Trade)" : "Mic enabled", &mic_d) && !tr) s_ed_mic = mic_d;
        ImGui::EndDisabled();
        ImGui::SetNextItemWidth(140 * s);
        ImGui::InputText("Level cap (1-100)", s_ed_lvl, sizeof s_ed_lvl, ImGuiInputTextFlags_CharsDecimal);
        if (s_ed_err[0]) ImGui::TextColored(ImVec4(1.0f, 0.54f, 0.44f, 1.0f), "%s", s_ed_err);
        ImGui::Spacing();
        if (ol_btn("##ed_save", "Save Changes", OL_CHECK, true, 200 * s, 46 * s, 1, true, s)) {
            size_t nl = strlen(s_ed_name);
            int lcap = s_ed_lvl[0] ? atoi(s_ed_lvl) : 0;
            if (nl < 5 || nl > 15) snprintf(s_ed_err, sizeof s_ed_err, "Lobby name must be 5 to 15 characters.");
            else if (s_ed_lvl[0] && (lcap < 1 || lcap > 100)) snprintf(s_ed_err, sizeof s_ed_err, "Level cap must be 1 to 100.");
            else {
                pthread_mutex_lock(&g_online_lock);
                net_lobby_update(s_ed_name, (uint8_t)s_ed_type, (uint8_t)s_ed_maxp, s_ed_priv,
                                 s_ed_priv ? s_ed_pass : "", tr ? true : s_ed_ffa,
                                 (tr || s_ed_ffa) ? 0 : al_copy.mission_req, (uint8_t)lcap,
                                 s_ed_stars, al_copy.star_req, s_ed_chat, !tr && s_ed_mic);
                pthread_mutex_unlock(&g_online_lock);
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine(0, 12 * s);
        if (ol_btn("##ed_no", "Cancel", OL_CHECK, false, 160 * s, 46 * s, 0, true, s)) {
            pthread_mutex_lock(&g_online_lock);
            net_lobby_cancel_edit();
            pthread_mutex_unlock(&g_online_lock);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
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
        ImGui::TextDisabled("Enter  confirm      Esc  cancel      (%d / %d)",
                            units, g_kbd_max);
    } else {  // controller: on-screen keyboard (osk.mm, shared with our menus' text fields)
        int r = osk_keys(g_kbd_text, sizeof g_kbd_text, g_kbd_max, appearing, scale, g_font_big);
        if (r) g_kbd = r > 0 ? 2 : 3;  // (Start / + confirms in menu_handle_event too)
    }
    ImGui::End();
    if (g_kbd.load() != 1) was_open = false;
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
    if (!render_needed(open, kbd, inv, trk, trkd, chaos, race, flyin) && !notice) {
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
        if (!open && !kbd && !inv && !trk && !trkd && !chaos && !flyin && !perfmon_get_mode() && race_overlay_key(rk, sizeof rk)) {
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
        // dim the game behind the menu (towards the start screen's night blue)
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(20, 17, 34, 150));
        float w = fminf(io.DisplaySize.x * 0.9f, 1500 * scale), h = io.DisplaySize.y - 2 * 18 * scale;  // (all the height: a slim margin)
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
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
