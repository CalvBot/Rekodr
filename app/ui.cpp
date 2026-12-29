// The window: created hidden at startup and shown on demand, so it appears instantly. Dear ImGui on D3D11.
// It draws only while shown, and then only for a few frames after input or a change (ui_wake), or continuously
// while something animates (playback, progress). Closing it hides it.
//
// UI rules (docs/SPEC.md): no tooltips or inline key hints (shortcuts are in Help, F1); controls never move after a
// click; labels explain themselves.

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

struct Gpu {
    ID3D11Device           *device;
    ID3D11DeviceContext    *context;
    IDXGISwapChain1        *swapchain;
    ID3D11RenderTargetView *target;
    u32                     width, height;
    bool                    lost; // the device is gone (gpu_check): main quits and starts a new copy
};

static Gpu g_gpu;

// A texture or view the UI may have drawn: released after the frame is presented. ImGui keeps only the view's pointer
// and binds it when the frame renders, so a view released between AddImage and Present (a player closed by a click
// drawn after its picture) would be bound freed, and the driver would read freed memory.
static struct {
    SRWLOCK    lock;
    IUnknown **items;
    i32        count, cap;
} g_gpu_drop;

static void gpu_release(IUnknown *o)
{
    if (!o) return;
    AcquireSRWLockExclusive(&g_gpu_drop.lock);
    if (g_gpu_drop.count == g_gpu_drop.cap) {
        i32 cap = g_gpu_drop.cap ? g_gpu_drop.cap * 2 : 64;
        IUnknown **items = (IUnknown **)realloc(g_gpu_drop.items, sizeof(IUnknown *) * cap);
        if (!items) {
            ReleaseSRWLockExclusive(&g_gpu_drop.lock);
            o->Release(); // no memory to wait with
            return;
        }
        g_gpu_drop.items = items, g_gpu_drop.cap = cap;
    }
    g_gpu_drop.items[g_gpu_drop.count++] = o;
    ReleaseSRWLockExclusive(&g_gpu_drop.lock);
}

// After Present: what gpu_release was given is no longer named by a frame.
static void gpu_release_done()
{
    AcquireSRWLockExclusive(&g_gpu_drop.lock);
    for (i32 i = 0; i < g_gpu_drop.count; i++) g_gpu_drop.items[i]->Release();
    g_gpu_drop.count = 0;
    ReleaseSRWLockExclusive(&g_gpu_drop.lock);
}

// Colours. One dark theme, flat: a near-black ground (the top bar is the same colour), raised surfaces for cards and
// fields, white for what is selected (a chip, the primary button), and the player's accent (teal unless Options
// picks another colour) only for the selected clip, the current screen's tab line, progress, slider fills, switches
// that are on, the saved check and focus. Recording, deleting and failures stay red whatever the accent. Blue is for
// zoom keys.
static ImVec4 rgb(u32 c, f32 a = 1) { return ImVec4(((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f, a); }
static const u32 COL_BG = 0x0a0a0a,      // the window and the top bar
                 COL_PANEL = 0x161616,   // cards, the timeline
                 COL_PANEL2 = 0x1f1f1f,  // fields, secondary buttons, popups
                 COL_HOVER = 0x262626,   // anything under the mouse; rails
                 COL_LINE = 0x262626,    // hairlines
                 COL_OFF = 0x363636,     // a switch that is off, the picked part of a segmented control
                 COL_WHITE = 0xffffff,   // what is selected, with COL_BG for its text
                 COL_TEXT = 0xf2f2f2, COL_DIM = 0x969696, COL_FAINT = 0x5c5c5c,
                 COL_RED = 0xf0434f,
                 COL_BLUE = 0x5b9cff, COL_OK = 0x3fbf74, COL_WARN = 0xe8a33d;
// Glass: while the main window is drawn over the art texture (ui_frame), its surfaces (cards, panels, fields,
// secondary pills, hovers, rails) are their own grey at GLASS_ALPHA, so the art shows through them a little.
// Popups keep a solid background.
static bool g_glass;
static const f32 GLASS_ALPHA = 0.8f;
// The window's side margin: the screens' content and the top bar's tabs and Help keep this far from its edges.
enum { UI_GUTTER = 24 };
static bool col_is_surface(u32 c) { return c == COL_PANEL || c == COL_PANEL2 || c == COL_HOVER || c == COL_OFF; }
static ImU32 col32(u32 c, f32 a = 1) { return ImGui::GetColorU32(rgb(c, g_glass && col_is_surface(c) ? a * GLASS_ALPHA : a)); }
// What a sound track is, the same colour everywhere it shows (the Apps pills, the editor's lanes).
// The toasts' sizes at 100%, shared by the desktop ones (toast.cpp) and the session popup (sessions.cpp): a tile
// beside a title over a line, then a row of buttons; a marker's note field goes between them.
static const f32 TOAST_W = 400, TOAST_PAD = 16, TOAST_GAP = 12, TOAST_MARGIN = 16, TOAST_ROUND = 8, TOAST_TILE = 40,
                 TOAST_BUTTON_W = 84, TOAST_BUTTON_H = 30, TOAST_BUTTON_GAP = 8, TOAST_BUTTON_ROUND = 7, TOAST_FIELD_H = 34,
                 TOAST_DOT = 22, TOAST_DOT_GAP = 10;

// The accent in use (config.accent, set by ui_apply_accent): the colour, a lighter one under the mouse, a darker one
// while pressed, a dark wash of it for selected rows, and the ink that reads on it (white, or near-black on a light
// pick).
static u32 COL_ACCENT = ACCENT_DEFAULT, COL_ACCENT_HOVER = 0x269b8f, COL_ACCENT_DOWN = 0x00574b,
           COL_ACCENT_SOFT = 0x0e322f, COL_ACCENT_INK = 0xffffff;

// A colour's relative luminance (WCAG), 0 black to 1 white.
static f32 rgb_luminance(u32 c)
{
    f32 l = 0;
    static const f32 weight[3] = {0.2126f, 0.7152f, 0.0722f};
    for (i32 i = 0; i < 3; i++) {
        f32 v = ((c >> (16 - 8 * i)) & 255) / 255.f;
        l += weight[i] * (v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f));
    }
    return l;
}

// `a` moved toward `b` by t (0 = a, 1 = b).
static u32 rgb_mix(u32 a, u32 b, f32 t)
{
    u32 out = 0;
    for (i32 sh = 0; sh <= 16; sh += 8) {
        f32 x = (f32)((a >> sh) & 255), y = (f32)((b >> sh) & 255);
        out |= (u32)(x + (y - x) * t + 0.5f) << sh;
    }
    return out;
}

// The ink for text and icons on a fill: white while white stands out from it (a contrast of 3 or more, enough for
// bold labels and icons), else the page's near-black.
static u32 ink_on(u32 fill) { return 1.05f / (rgb_luminance(fill) + 0.05f) >= 3 ? 0xffffff : COL_BG; }

static void ui_apply_accent(u32 c)
{
    c &= 0xffffff;
    COL_ACCENT = c;
    COL_ACCENT_HOVER = rgb_mix(c, 0xffffff, 0.15f);
    COL_ACCENT_DOWN = c == ACCENT_DEFAULT ? 0x00574b : rgb_mix(c, 0x000000, 0.37f);
    COL_ACCENT_SOFT = rgb_mix(COL_PANEL, COL_ACCENT_DOWN, 0.4f); // a wash of the darker one over a card
    COL_ACCENT_INK = ink_on(c);
    if (ImGui::GetCurrentContext()) {
        ImGui::GetStyle().Colors[ImGuiCol_CheckMark] = rgb(c);
        ImGui::GetStyle().Colors[ImGuiCol_NavCursor] = rgb(c);
    }
}

// Fonts: Onest (built into the exe, fonts\OFL.txt in the source) with Segoe UI behind it for letters Onest lacks,
// and the Segoe Fluent Icons glyphs merged in, so a label can start with an icon (ICON_*). Other scripts, symbols,
// emoji and the icons come from the Windows fonts as the UI first draws them (ui_fonts_tick).
// g_font 14 px, g_font_bold 14 px semibold, g_font_small 12.5 px, g_font_big 18 px bold (card and dialog titles),
// g_font_title 26 px bold (screen titles), g_font_icon 18 px icons alone (icon buttons).
static ImFont *g_font, *g_font_bold, *g_font_small, *g_font_big, *g_font_title, *g_font_icon;
static ImFont *g_font_number; // 40 px bold, ASCII only: a figure shown large
static ImFont *g_font_hero;   // 30 px bold, ASCII only: a screen's greeting
static f32 g_dpi_scale = 1;

// Segoe Fluent Icons code points, as UTF-8
#define ICON_LIBRARY  "\xEE\xA3\xB1" // E8F1
#define ICON_TIMELINE "\xEE\xA0\x9C" // E81C history
#define ICON_SETTINGS "\xEE\x9C\x93" // E713
// Brand marks from Rekodr's own marks.ttf (fonts\marks.mjs), merged into the icon fonts
#define ICON_MARK_DISCORD "\xEE\x80\x80" // E000
#define ICON_MARK_GITHUB  "\xEE\x80\x81" // E001
#define ICON_MARK_KOFI    "\xEE\x80\x82" // E002
#define ICON_MARK_REKODR  "\xEE\x80\x83" // E003
#define ICON_MARK_HELP    "\xEE\x80\x84" // E004
#define ICON_PLAY     "\xEE\x9D\xA8" // E768
#define ICON_PAUSE    "\xEE\x9D\xA9" // E769
#define ICON_RECORD   "\xEE\x9F\x88" // E7C8
#define ICON_SEARCH   "\xEE\x9C\xA1" // E721
#define ICON_SAVE     "\xEE\x9D\x8E" // E74E
#define ICON_EDIT     "\xEE\x9C\x8F" // E70F
#define ICON_DELETE   "\xEE\x9D\x8D" // E74D
#define ICON_SHARE    "\xEE\x9C\xAD" // E72D
#define ICON_FOLDER   "\xEE\xA2\xB7" // E8B7
#define ICON_RENAME   "\xEE\xA2\xAC" // E8AC
#define ICON_CLOSE    "\xEE\x9C\x91" // E711
#define ICON_LEFT     "\xEE\x9D\xAB" // E76B chevron
#define ICON_RIGHT    "\xEE\x9D\xAC" // E76C chevron
#define ICON_DOWN     "\xEE\x9C\x8D" // E70D chevron
#define ICON_CHEVRON_UP "\xEE\x9C\x8E" // E70E
#define ICON_CLOCK    "\xEE\xA0\xA3" // E823 recent
#define ICON_BACK     "\xEE\x9C\xAB" // E72B arrow
#define ICON_FORWARD  "\xEE\x9C\xAA" // E72A arrow
#define ICON_ZOOM_IN  "\xEE\xA2\xA3" // E8A3
#define ICON_ZOOM_OUT "\xEE\x9C\x9F" // E71F
// Icons Rekodr draws itself (kit_icon_at): a first byte of 1, then a digit
#define ICON_ZOOM_SEL "\x01" "1" // two lines, an arrow pointing in at each from outside
#define ICON_ZOOM_ALL "\x01" "2" // two lines at the edges, arrows from the middle out to them
#define ICON_ADD      "\xEE\x9C\x90" // E710
#define ICON_MUTE     "\xEE\x9D\x8F" // E74F
#define ICON_VOLUME   "\xEE\x9D\xA7" // E767
#define ICON_MORE     "\xEE\x9C\x92" // E712
#define ICON_COPY     "\xEE\xA3\x88" // E8C8
#define ICON_GAME     "\xEE\x9F\xBC" // E7FC
#define ICON_MIC      "\xEE\x9C\xA0" // E720
#define ICON_CHECK    "\xEE\x9C\xBE" // E73E
#define ICON_KEYBOARD "\xEE\x9D\xA5" // E765
#define ICON_LINK     "\xEE\x9C\x9B" // E71B
#define ICON_VIDEO    "\xEE\x9C\x94" // E714
#define ICON_WEBCAM   "\xEE\xA2\xB8" // E8B8
#define ICON_WARNING  "\xEE\x9E\xBA" // E7BA
#define ICON_APPS     "\xEE\x9C\x9D" // E71D all apps
#define ICON_SLIDERS  "\xEE\xA7\xA9" // E9E9 equalizer
#define ICON_STAR      "\xEE\x9C\xB4" // E734
#define ICON_UNDO      "\xEE\x9E\xA7" // E7A7
#define ICON_WINDOW    "\xEE\x9C\xB7" // E737
#define ICON_MONITOR   "\xEE\x9F\xB4" // E7F4 TV monitor
#define ICON_CHAT      "\xEE\xA2\xBD" // E8BD
#define ICON_PERSON    "\xEE\x9D\xBB" // E77B contact
#define ICON_TAG       "\xEE\xA3\xAC" // E8EC
#define ICON_FONT      "\xEE\xA3\x92" // E8D2
#define ICON_STAR_FILL "\xEE\x9C\xB5" // E735
#define ICON_COMMENT   "\xEE\xA4\x8A" // E90A
#define ICON_START     "\xEE\xA2\x92" // E892 previous
#define ICON_NEXT      "\xEE\xA2\x93" // E893
#define ICON_BACK10    "\xEE\xB4\xBC" // ED3C skip back 10
#define ICON_FWD30     "\xEE\xB4\xBD" // ED3D skip forward 30
#define ICON_SOLO      "\xEE\x9F\xB6" // E7F6 headphone
#define ICON_PIN       "\xEE\x9C\x98" // E718
#define ICON_REFRESH   "\xEE\x9C\xAC" // E72C
#define ICON_INFO      "\xEE\xA5\x86" // E946
#define ICON_GLOBE     "\xEE\x9D\xB4" // E774
#define ICON_SERVER    "\xEE\xA5\xA8" // E968 network server
#define ICON_UPLOAD    "\xEE\xA2\x98" // E898
#define ICON_OPEN      "\xEE\xA2\xA7" // E8A7 open in new window
#define ICON_VIEW      "\xEE\xA2\x90" // E890 eye
#define ICON_FILE      "\xEE\xA2\xA5" // E8A5 page
#define ICON_SIMPLE    "\xEE\xA3\x86" // E8C6 scissors: the Simple editor, quick cuts
#define ICON_ADVANCED  "\xEE\xA0\x9E" // E81E layers: the Advanced editor, several tracks
#define ICON_PASTE     "\xEE\x9D\xBF" // E77F
#define ICON_SELECT_ALL "\xEE\xA2\xB3" // E8B3
#define ICON_COLOR     "\xEE\x9E\x90" // E790 palette
#define ICON_NEW_FOLDER "\xEE\xA3\xB4" // E8F4 folder with a plus

// Every icon above, and the drive icons drawn by code point: all in the first atlas, so none is added later, which
// would build the atlas and the renderer's objects again in the middle of a click (ui_icons_seed)
static const char *const UI_ICONS[] = {
    ICON_LIBRARY, ICON_TIMELINE, ICON_SETTINGS, ICON_PLAY, ICON_PAUSE, ICON_RECORD, ICON_SEARCH, ICON_SAVE,
    ICON_EDIT, ICON_DELETE, ICON_SHARE, ICON_FOLDER, ICON_RENAME, ICON_CLOSE, ICON_LEFT, ICON_RIGHT, ICON_DOWN,
    ICON_CHEVRON_UP, ICON_CLOCK, ICON_BACK, ICON_FORWARD, ICON_ZOOM_IN, ICON_ZOOM_OUT, ICON_ADD, ICON_MUTE,
    ICON_VOLUME, ICON_MORE, ICON_COPY, ICON_GAME, ICON_MIC, ICON_CHECK, ICON_KEYBOARD, ICON_LINK, ICON_VIDEO,
    ICON_WEBCAM, ICON_WARNING, ICON_APPS, ICON_SLIDERS, ICON_STAR, ICON_UNDO, ICON_WINDOW, ICON_MONITOR, ICON_CHAT,
    ICON_PERSON, ICON_TAG, ICON_FONT, ICON_STAR_FILL, ICON_COMMENT, ICON_START, ICON_NEXT, ICON_BACK10, ICON_FWD30,
    ICON_SOLO, ICON_PIN, ICON_REFRESH, ICON_INFO, ICON_GLOBE, ICON_SERVER, ICON_UPLOAD, ICON_OPEN, ICON_VIEW,
    ICON_FILE, ICON_SIMPLE, ICON_ADVANCED, ICON_PASTE, ICON_SELECT_ALL, ICON_COLOR, ICON_NEW_FOLDER, "\xEE\xA2\x8E",
    "\xEE\xB6\xA2"
};

static const char *g_help_jump; // a section's title: Help opens scrolled to it (Options' info icons)

// The kinds of sound track, in the order their lanes go, and how each is shown wherever tracks are: the Timeline,
// the editor, and the app categories in Options.
enum TrackKind : u8 { KIND_MIC, KIND_GAME, KIND_CHAT, KIND_APP, KIND_MIX, KIND_COUNT };
struct TrackKindLook { const char *name, *icon; };
static const TrackKindLook KIND_LOOK[KIND_COUNT] = {
    {"Mic", ICON_MIC}, {"Game", ICON_GAME}, {"Chat", ICON_CHAT}, {"Apps", ICON_APPS}, {"Mix", ICON_VOLUME},
};

// A kind of sound's colour: its category's (RowColour), the mix white
static u32 kind_rgb(i32 kind)
{
    const Config &c = g_app.config;
    switch (kind) {
    case KIND_MIC: return c.row_colour[ROW_MIC];
    case KIND_GAME: return c.row_colour[ROW_GAME];
    case KIND_CHAT: return c.row_colour[ROW_CHAT];
    case KIND_APP: return c.row_colour[ROW_APP];
    default: return 0xf2f2f2;
    }
}

static void library_window_shown(bool shown); // library.cpp: rescans when shown, frees players and textures when hidden
static const char UI_REPO_URL[] = "https://github.com/CalvBot/Rekodr";

static void ui_wake(i32 frames = 3)
{
    if (g_app.ui.frames_left < frames) g_app.ui.frames_left = frames;
}

#include "uitest.cpp"

// The window's device is lost when the graphics driver resets (some do on waking from sleep), when the GPU hangs
// or goes: nothing drawn on it shows again, and every picture made on it is gone. It's noticed here from what a call
// on it returned, and once a second (gpu_watch). A new device would need every texture made again, so main quits
// and starts a new copy instead (main_gpu_lost). False when `hr` isn't a lost device.
static bool gpu_check(HRESULT hr, const char *what)
{
    if (hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET && hr != DXGI_ERROR_DEVICE_HUNG &&
        hr != DXGI_ERROR_DRIVER_INTERNAL_ERROR)
        return false;
    if (!g_gpu.lost) {
        HRESULT why = g_gpu.device ? g_gpu.device->GetDeviceRemovedReason() : hr;
        log_line("ui: the window's graphics device was lost (%s: 0x%08x, why 0x%08x)", what, (u32)hr, (u32)why);
        g_gpu.lost = true;
    }
    return true;
}

static void gpu_watch()
{
    if (g_gpu.device && !g_gpu.lost) gpu_check(g_gpu.device->GetDeviceRemovedReason(), "checked");
}

static void gpu_create_target()
{
    ID3D11Texture2D *back = 0;
    HRESULT hr = g_gpu.swapchain->GetBuffer(0, IID_PPV_ARGS(&back));
    if (FAILED(hr) || !back) { // a lost device; no target, so nothing is drawn until main starts again
        if (!gpu_check(hr, "GetBuffer")) log_line("ui: the window's back buffer couldn't be had (0x%08x)", (u32)hr);
        return;
    }
    hr = g_gpu.device->CreateRenderTargetView(back, 0, &g_gpu.target);
    back->Release();
    if (FAILED(hr)) {
        g_gpu.target = 0;
        if (!gpu_check(hr, "CreateRenderTargetView"))
            log_line("ui: the window's target couldn't be made (0x%08x)", (u32)hr);
    }
}

// Lets go of a device made only in part, so that gpu_init can start afresh
static void gpu_drop()
{
    if (g_gpu.target) g_gpu.target->Release();
    if (g_gpu.swapchain) g_gpu.swapchain->Release();
    if (g_gpu.context) g_gpu.context->Release();
    if (g_gpu.device) g_gpu.device->Release();
    g_gpu = {};
}

static bool gpu_init(HWND hwnd)
{
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDevice(0, D3D_DRIVER_TYPE_HARDWARE, 0, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1,
                                   D3D11_SDK_VERSION, &g_gpu.device, 0, &g_gpu.context);
    if (FAILED(hr))
        hr = D3D11CreateDevice(0, D3D_DRIVER_TYPE_HARDWARE, 0, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1,
                               D3D11_SDK_VERSION, &g_gpu.device, 0, &g_gpu.context);
    if (SUCCEEDED(hr) && test_gpu("window")) {
        gpu_drop();
        hr = DXGI_ERROR_UNSUPPORTED;
    }
    if (FAILED(hr)) {
        log_line("D3D11 device failed (0x%08x)", (u32)hr);
        return false;
    }
    IDXGIDevice *dxgi_device = 0;
    IDXGIAdapter *adapter = 0;
    IDXGIFactory2 *factory = 0;
    g_gpu.device->QueryInterface(IID_PPV_ARGS(&dxgi_device));
    dxgi_device->GetAdapter(&adapter);
    adapter->GetParent(IID_PPV_ARGS(&factory));

    DXGI_SWAP_CHAIN_DESC1 d = {};
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    hr = factory->CreateSwapChainForHwnd(g_gpu.device, hwnd, &d, 0, 0, &g_gpu.swapchain);
    // One frame queued at most, not DXGI's 3: a frame shows a vblank or two after its Present, so a click's answer
    // (Play's first picture) is on screen sooner
    IDXGIDevice1 *dxgi1 = 0;
    if (SUCCEEDED(dxgi_device->QueryInterface(IID_PPV_ARGS(&dxgi1)))) {
        dxgi1->SetMaximumFrameLatency(1);
        dxgi1->Release();
    }
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    factory->Release();
    adapter->Release();
    dxgi_device->Release();
    if (FAILED(hr)) {
        log_line("swap chain failed (0x%08x)", (u32)hr);
        gpu_drop();
        return false;
    }
    gpu_create_target();
    return true;
}

static void gpu_resize(u32 w, u32 h)
{
    if (!g_gpu.swapchain || w == 0 || h == 0 || (w == g_gpu.width && h == g_gpu.height)) return;
    if (g_gpu.target) g_gpu.target->Release();
    g_gpu.target = 0;
    HRESULT hr = g_gpu.swapchain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr) && !gpu_check(hr, "ResizeBuffers")) log_line("ui: the window's buffers couldn't take %ux%u (0x%08x)",
                                                                   w, h, (u32)hr);
    gpu_create_target();
    g_gpu.width = w;
    g_gpu.height = h;
}

// The icon font draws each icon somewhere in a square, and no two sit quite alike: a magnifier hangs low, a
// camera rides high. So that code can centre an icon by its line like any text, every icon's ink is moved to the
// middle: across, of its own advance; down, of `mid` (the middle of the line for icons alone, and where the
// middle of the letters is for icons that sit in a line of text).
static void ui_center_icons(ImFont *font, f32 mid)
{
    if (!font) return;
    for (ImFontGlyph &g : font->Glyphs) {
        if (g.Codepoint < 0xE000 || g.Codepoint > 0xF8FF) continue;
        f32 w = g.X1 - g.X0, h = g.Y1 - g.Y0;
        g.X0 = floorf((g.AdvanceX - w) / 2 + 0.5f);
        g.X1 = g.X0 + w;
        g.Y0 = floorf(mid - h / 2 + 0.5f);
        g.Y1 = g.Y0 + h;
    }
}

// A font built into the exe (an RCDATA resource, rekodr.rc): an Onest weight or the marks. The atlas reads it in place.
static void *ui_font_resource(i32 id, i32 *size)
{
    HRSRC res = FindResourceW(0, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10)); // RT_RCDATA
    HGLOBAL mem = res ? LoadResource(0, res) : 0;
    *size = res ? (i32)SizeofResource(0, res) : 0;
    return mem ? LockResource(mem) : 0;
}

// A Windows font the atlas draws from: the first one that has a character gets it. Each file is mapped once, when
// first needed, and read in place.
struct UiFontFile {
    const wchar_t *file, *bold; // bold: the heavier face for the bold text fonts, 0 = file
    bool icons;                 // drawn at the icon size
    bool tried;
    const u8 *data, *bold_data;
    i32 n, bold_n;
    stbtt_fontinfo info;
    ImVector<ImWchar> ranges; // the characters it gives, as ImGui ranges
};
static UiFontFile g_font_files[] = {
    {L"segoeui.ttf", L"seguisb.ttf"},           // Latin, Cyrillic, Greek, Arabic, Hebrew; fills Onest's gaps
    {L"SegoeIcons.ttf", 0, true},               // the icons (ICON_*)
    {L"segmdl2.ttf", 0, true},                  // Windows 10's icon font: the same code points
    {L"LeelawUI.ttf", L"LeelaUIb.ttf"},         // Thai, Lao, Khmer
    {L"Nirmala.ttc"},                           // Indian scripts
    {L"Nirmala.ttf"},                           // Windows 10's
    {L"YuGothM.ttc", L"YuGothB.ttc"},           // Japanese
    {L"meiryo.ttc", L"meiryob.ttc"},            // Japanese, where Yu Gothic isn't installed
    {L"msyh.ttc", L"msyhbd.ttc"},               // Chinese
    {L"malgun.ttf", L"malgunbd.ttf"},           // Korean
    {L"seguiemj.ttf"},                          // emoji, in one colour
    {L"seguisym.ttf"},                          // symbols
};
static u8 g_glyph_seen[0x20000 / 8];  // code points reported or looked up
static ImVector<ImWchar> g_glyph_new;  // reported since the last ui_fonts_tick
static bool g_fonts_building;

static const u8 *ui_font_map(const wchar_t *name, i32 *n)
{
    *n = 0;
    if (!name) return 0;
    wchar_t path[MAX_PATH];
    GetWindowsDirectoryW(path, MAX_PATH);
    wcsncat(path, L"\\Fonts\\", MAX_PATH - wcslen(path) - 1);
    wcsncat(path, name, MAX_PATH - wcslen(path) - 1);
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    if (f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER size = {};
    GetFileSizeEx(f, &size);
    HANDLE m = CreateFileMappingW(f, 0, PAGE_READONLY, 0, 0, 0);
    CloseHandle(f);
    const u8 *p = m ? (const u8 *)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : 0;
    if (m) CloseHandle(m); // the view keeps the mapping
    if (p) *n = (i32)size.QuadPart;
    return p;
}

static bool ui_font_file_open(UiFontFile &f)
{
    if (!f.tried) {
        f.tried = true;
        f.data = ui_font_map(f.file, &f.n);
        if (f.data && !stbtt_InitFont(&f.info, f.data, stbtt_GetFontOffsetForIndex(f.data, 0))) f.data = 0;
        f.bold_data = ui_font_map(f.bold, &f.bold_n);
    }
    return f.data != 0;
}

void ui_glyph_missing(unsigned int c)
{
    if (g_fonts_building || c < 0x20 || c >= 0x20000) return;
    u8 bit = (u8)(1 << (c & 7));
    if (g_glyph_seen[c >> 3] & bit) return;
    g_glyph_seen[c >> 3] |= bit;
    g_glyph_new.push_back((ImWchar)c);
}

// Adds a code point to a sorted range list (pairs, then a 0).
static void ui_ranges_add(ImVector<ImWchar> &r, ImWchar c)
{
    if (r.empty()) r.push_back(0);
    r.pop_back();
    i32 at = 0;
    while (at < r.Size && r[at + 1] < c) at += 2;
    if (at < r.Size && r[at] <= c) { // already in
        r.push_back(0);
        return;
    }
    if (at > 0 && r[at - 1] == c - 1) r[at - 1] = c;
    else if (at < r.Size && r[at] == c + 1) r[at] = c;
    else {
        r.insert(r.Data + at, c);
        r.insert(r.Data + at, c);
    }
    if (at > 0 && at < r.Size && r[at - 1] + 1 == r[at]) { // two runs now touch
        r.erase(r.Data + at - 1, r.Data + at + 1);
    }
    r.push_back(0);
}

// UI_ICONS into the ranges of the font files that have them, as ui_fonts_tick adds a character found missing. Once:
// the ranges are kept through every later build.
static void ui_icons_seed()
{
    static bool done;
    if (done) return;
    done = true;
    for (const char *icon : UI_ICONS) {
        unsigned int c = 0;
        ImTextCharFromUtf8(&c, icon, 0);
        if (c >= 0x20000) continue;
        g_glyph_seen[c >> 3] |= (u8)(1 << (c & 7));
        for (UiFontFile &f : g_font_files)
            if (ui_font_file_open(f) && stbtt_FindGlyphIndex(&f.info, (int)c)) {
                ui_ranges_add(f.ranges, (ImWchar)c);
                break;
            }
    }
}

static void ui_load_fonts(f32 scale)
{
    ui_icons_seed();
    i64 t0 = qpc_100ns();
    g_fonts_building = true;
    ImGuiIO &io = ImGui::GetIO();
    io.Fonts->Clear();
    i32 regular_n, semibold_n, bold_n;
    void *regular = ui_font_resource(30, &regular_n);
    void *semibold = ui_font_resource(31, &semibold_n);
    void *bold = ui_font_resource(32, &bold_n);
    i32 marks_n;
    void *marks = ui_font_resource(33, &marks_n);

    // Latin-1, dashes, arrows, * from Onest and Segoe UI; everything else as drawn. Onest goes first for all letters.
    static ImVector<ImWchar> text_ranges;
    static const ImWchar base[] = {0x0020, 0x00FF, 0x2010, 0x2027, 0x2190, 0x2193, 0x25CF, 0x25CF};
    text_ranges.clear();
    for (ImWchar c : base) text_ranges.push_back(c);
    text_ranges.push_back(0);
    i32 extra = 0;
    for (UiFontFile &f : g_font_files)
        for (i32 i = 0; i + 1 < f.ranges.Size; i += 2)
            for (ImWchar c = f.ranges[i]; c <= f.ranges[i + 1]; c++) {
                extra++;
                if (!f.icons) ui_ranges_add(text_ranges, c);
            }
    static ImVector<ImWchar> segoe_ranges;
    segoe_ranges = text_ranges;

    ImFontConfig cfg;
    cfg.OversampleH = 2;
    // The faces are resources or mapped files: marked as the atlas's own so that it reads them in place rather than
    // copying each one for every size, and taken back after the build
    cfg.FontDataOwnedByAtlas = true;
    ImFontConfig merge = cfg;
    merge.MergeMode = true;
    merge.PixelSnapH = true;
    auto add_files = [&](f32 px, f32 icon_px, bool heavy) {
        for (i32 i = 0; i < COUNT(g_font_files); i++) {
            UiFontFile &f = g_font_files[i];
            const ImWchar *r = i == 0 ? segoe_ranges.Data : f.ranges.Data;
            if (!r || !r[0] || !ui_font_file_open(f)) continue;
            const u8 *d = heavy && f.bold_data ? f.bold_data : f.data;
            i32 n = heavy && f.bold_data ? f.bold_n : f.n;
            io.Fonts->AddFontFromMemoryTTF((void *)d, n, (f.icons ? icon_px : px) * scale, &merge, r);
        }
    };
    auto add = [&](void *face, i32 face_n, bool heavy, f32 px, f32 icon_px) {
        ImFont *f = face ? io.Fonts->AddFontFromMemoryTTF(face, face_n, px * scale, &cfg, text_ranges.Data) : 0;
        if (f) add_files(px, icon_px, heavy);
        return f;
    };
    g_font = add(regular, regular_n, false, 14, 14);
    g_font_bold = add(semibold, semibold_n, true, 14, 14);
    g_font_small = add(regular, regular_n, false, 12.5f, 12.5f);
    g_font_big = add(bold, bold_n, true, 18, 17);
    g_font_title = add(bold, bold_n, true, 26, 22);
    // Icons alone: the icon font sets the size; the brand marks fill their em square, so a size under the icons' gives
    // them the same weight
    ImFontConfig alone = cfg;
    alone.PixelSnapH = true;
    static const ImWchar space[] = {0x0020, 0x0020, 0};
    g_font_icon = 0;
    for (UiFontFile &f : g_font_files)
        if (f.icons && !g_font_icon && ui_font_file_open(f))
            g_font_icon = io.Fonts->AddFontFromMemoryTTF((void *)f.data, f.n, 17 * scale, &alone,
                                                         f.ranges.Size ? f.ranges.Data : space);
        else if (f.icons && g_font_icon && f.ranges.Size && ui_font_file_open(f))
            io.Fonts->AddFontFromMemoryTTF((void *)f.data, f.n, 17 * scale, &merge, f.ranges.Data);
    static const ImWchar mark_ranges[] = {0xE000, 0xE004, 0};
    if (g_font_icon && marks) io.Fonts->AddFontFromMemoryTTF(marks, marks_n, 16 * scale, &merge, mark_ranges);
    static const ImWchar ascii[] = {0x0020, 0x007E, 0};
    g_font_number = bold ? io.Fonts->AddFontFromMemoryTTF(bold, bold_n, 40 * scale, &cfg, ascii) : 0;
    g_font_hero = bold ? io.Fonts->AddFontFromMemoryTTF(bold, bold_n, 30 * scale, &cfg, ascii) : 0;
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_bold) g_font_bold = g_font;
    if (!g_font_small) g_font_small = g_font;
    if (!g_font_big) g_font_big = g_font_bold;
    if (!g_font_title) g_font_title = g_font_big;
    if (!g_font_icon) g_font_icon = g_font;
    if (!g_font_number) g_font_number = g_font_title;
    if (!g_font_hero) g_font_hero = g_font_title;
    io.Fonts->Build();
    for (ImFontConfig &src : io.Fonts->Sources) {
        bool ours = src.FontData == regular || src.FontData == semibold || src.FontData == bold || src.FontData == marks;
        for (UiFontFile &f : g_font_files) ours |= f.data && (src.FontData == f.data || src.FontData == f.bold_data);
        if (ours) src.FontData = 0; // never the atlas's to free
    }
    io.Fonts->ClearInputData(); // the glyphs are in the texture now
    ImFont *text_fonts[] = {g_font, g_font_bold, g_font_small, g_font_big, g_font_title};
    for (ImFont *f : text_fonts) // Onest's capitals sit in the middle of their line
        if (f != g_font_icon) ui_center_icons(f, f->FontSize / 2);
    ui_center_icons(g_font_icon, g_font_icon->FontSize / 2);
    g_fonts_building = false;
    log_line("fonts: atlas %dx%d, %d characters as drawn, %.0f ms", io.Fonts->TexWidth, io.Fonts->TexHeight, extra,
             (qpc_100ns() - t0) / 1e4);
    if (io.BackendRendererUserData) ImGui_ImplDX11_InvalidateDeviceObjects(); // remade on the next frame
}

// Called between frames: gives each character drawn since the last call to the first Windows font that has it and
// rebuilds the atlas. True when it did, and the frame just built is drawn again rather than shown.
static bool ui_fonts_tick()
{
    if (g_glyph_new.empty()) return false;
    bool added = false;
    for (ImWchar c : g_glyph_new)
        for (UiFontFile &f : g_font_files)
            if (ui_font_file_open(f) && stbtt_FindGlyphIndex(&f.info, (int)c)) {
                ui_ranges_add(f.ranges, c);
                added = true;
                break;
            }
    g_glyph_new.clear();
    if (!added) return false;
    ui_load_fonts(g_dpi_scale);
    ui_wake();
    return true;
}

static void ui_style(f32 scale)
{
    ImGuiStyle &s = ImGui::GetStyle();
    s = ImGuiStyle();
    // No outlines anywhere: controls are told apart by fill, not by boxes.
    s.WindowRounding = 10;
    s.FrameRounding = 7;
    s.ChildRounding = 10;
    s.PopupRounding = 8;
    s.GrabRounding = 7;
    s.TabRounding = 7;
    s.ScrollbarRounding = 7;
    s.ScrollbarSize = 10;
    s.GrabMinSize = 12;
    s.FramePadding = ImVec2(12, 8);
    s.ItemSpacing = ImVec2(10, 10);
    s.ItemInnerSpacing = ImVec2(8, 6);
    s.WindowPadding = ImVec2(20, 18);
    s.PopupBorderSize = 1; // popups sit over cards of the same colour
    s.WindowBorderSize = 0;
    s.ChildBorderSize = 0;
    s.FrameBorderSize = 0;
    s.SeparatorTextBorderSize = 1;
    s.CellPadding = ImVec2(10, 7);
    s.SelectableTextAlign = ImVec2(0, 0.5f);
    ImVec4 *c = s.Colors;
    c[ImGuiCol_WindowBg] = rgb(COL_BG);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = rgb(COL_PANEL2);
    c[ImGuiCol_Border] = rgb(COL_LINE);
    c[ImGuiCol_Text] = rgb(COL_TEXT);
    c[ImGuiCol_TextDisabled] = rgb(COL_DIM);
    c[ImGuiCol_FrameBg] = rgb(COL_PANEL2);
    c[ImGuiCol_FrameBgHovered] = rgb(COL_HOVER);
    c[ImGuiCol_FrameBgActive] = rgb(COL_HOVER);
    c[ImGuiCol_Button] = rgb(COL_PANEL2);
    c[ImGuiCol_ButtonHovered] = rgb(COL_HOVER);
    c[ImGuiCol_ButtonActive] = rgb(COL_LINE);
    c[ImGuiCol_Header] = rgb(COL_PANEL2);
    c[ImGuiCol_HeaderHovered] = rgb(COL_HOVER);
    c[ImGuiCol_HeaderActive] = rgb(COL_HOVER);
    c[ImGuiCol_CheckMark] = rgb(COL_ACCENT);
    c[ImGuiCol_SliderGrab] = rgb(COL_TEXT);
    c[ImGuiCol_SliderGrabActive] = rgb(COL_TEXT);
    c[ImGuiCol_Separator] = rgb(COL_LINE);
    c[ImGuiCol_TableHeaderBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableBorderLight] = rgb(COL_LINE);
    c[ImGuiCol_TableBorderStrong] = rgb(COL_LINE);
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.02f);
    c[ImGuiCol_TextSelectedBg] = rgb(COL_BLUE, 0.35f);
    c[ImGuiCol_NavCursor] = rgb(COL_ACCENT);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.6f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = rgb(COL_HOVER);
    c[ImGuiCol_ScrollbarGrabHovered] = rgb(COL_FAINT);
    c[ImGuiCol_ScrollbarGrabActive] = rgb(COL_DIM);
    s.ScaleAllSizes(scale);
}

static void ui_set_scale(f32 scale)
{
    g_dpi_scale = scale;
    ui_load_fonts(scale);
    ui_style(scale);
}

static void ui_frame();
static void development_end(const char *how); // setup.cpp

// Windows sends the wheel and the mouse to the window under the pointer even when another window has the focus, but
// Alt, Ctrl and Shift only to the focused one, so without this Alt+wheel over an unfocused Rekodr scrolls instead of
// zooming. While Rekodr isn't in front, the modifiers come from the keyboard itself on each wheel turn and mouse move,
// which also lets go of one released elsewhere.
static void ui_unfocused_modifiers(HWND hwnd, UINT msg)
{
    if (msg != WM_MOUSEWHEEL && msg != WM_MOUSEHWHEEL && msg != WM_MOUSEMOVE) return;
    if (!ImGui::GetCurrentContext() || GetForegroundWindow() == hwnd) return;
    ImGuiIO &io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiMod_Ctrl, (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
    io.AddKeyEvent(ImGuiMod_Shift, (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
    io.AddKeyEvent(ImGuiMod_Alt, (GetAsyncKeyState(VK_MENU) & 0x8000) != 0);
}

static void tl_zoom_key_message(UINT msg, WPARAM wp, LPARAM lp); // timeline.cpp
// A press of the \ key (tl_zoom_key_message): 1 as it types \, 2 with Shift added, 3 with Ctrl added, for the
// Timeline or the editor, whichever is shown; each takes it in its frame, and what's left is dropped as the
// frame's screen is done
static i32 g_tl_backslash;
static void capture_focus(bool has);    // options.cpp
static void capture_watch(bool closed); // setup.cpp

static LRESULT ui_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    off_screen_hold(msg, lp);
    ui_unfocused_modifiers(hwnd, msg);
    tl_zoom_key_message(msg, wp, lp);
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) {
        ui_wake();
        return 1;
    }
    switch (msg) {
    case WM_ACTIVATE: // a frame on getting the focus, for what checks again then (r2_off_watch)
        if (LOWORD(wp) != WA_INACTIVE) ui_wake();
        capture_focus(LOWORD(wp) != WA_INACTIVE);
        break;
    case WM_SIZE: {
        gpu_resize(LOWORD(lp), HIWORD(lp));
        ui_wake();
        // While an edge is dragged Windows runs its own loop and ours doesn't get to draw, which would leave the
        // last picture stretched until the mouse lets go. Draw here, at the new size.
        static bool drawing;
        if (!drawing && g_app.ui.shown && g_gpu.target && !g_gpu.lost && wp != SIZE_MINIMIZED &&
            ImGui::GetCurrentContext() && !ImGui::GetCurrentContext()->WithinFrameScope) {
            drawing = true;
            ui_frame();
            drawing = false;
        }
        return 0;
    }
    case WM_CLOSE:
        DEV_LOG("window closed (hidden)");
        if (!g_app.ui.setup_open) development_end("closed");
        g_app.timeline.quick = false;
        ShowWindow(hwnd, SW_HIDE);
        g_app.ui.shown = false;
        capture_watch(true);
        library_window_shown(false);
        return 0;
    case WM_DPICHANGED: {
        RECT *r = (RECT *)lp;
        SetWindowPos(hwnd, 0, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        ui_set_scale(HIWORD(wp) / 96.f);
        ui_wake();
        return 0;
    }
    case WM_SYSCOMMAND:
        // Alt alone would open the window menu and take the next key; Alt is held to zoom the timelines
        if ((wp & 0xFFF0) == SC_KEYMENU && lp == 0) return 0;
        break;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *m = (MINMAXINFO *)lp;
        m->ptMinTrackSize.x = (LONG)(850 * g_dpi_scale);
        m->ptMinTrackSize.y = (LONG)(560 * g_dpi_scale);
        if (off_screen()) m->ptMaxTrackSize = {3840, 2400}; // Windows' own limit is the size of the monitors
        return 0;
    }
    }
    if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ui_wake();
    if (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) ui_wake();
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// The work area of the monitor furthest right, where a test copy (REKODR_HOME) puts its window and toasts.
static bool rightmost_monitor(RECT *work, HMONITOR *mon)
{
    struct Best { RECT work; HMONITOR mon; } best = {{LONG_MIN}, 0};
    EnumDisplayMonitors(0, 0, [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
        MONITORINFO mi = {sizeof mi};
        Best *b = (Best *)p;
        if (GetMonitorInfoW(m, &mi) && mi.rcWork.left > b->work.left) *b = {mi.rcWork, m};
        return TRUE;
    }, (LPARAM)&best);
    if (!best.mon) return false;
    *work = best.work;
    *mon = best.mon;
    return true;
}

// The work area of the main monitor, the one games run on: the fastest (highest refresh rate), then Windows' primary,
// then the largest. Windows' primary isn't always the gaming monitor. [LookScreen]::Main in rekodr-dev's looklib.ps1
// picks the same.
static bool main_monitor(RECT *work, HMONITOR *mon)
{
    struct Best { RECT work; HMONITOR mon; u64 score; } best = {{}, 0, 0};
    EnumDisplayMonitors(0, 0, [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
        MONITORINFOEXW mi = {};
        mi.cbSize = sizeof mi;
        if (!GetMonitorInfoW(m, &mi)) return TRUE;
        DEVMODEW dm = {};
        dm.dmSize = sizeof dm;
        u64 hz = EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) ? dm.dmDisplayFrequency : 0;
        u64 area = (u64)(mi.rcMonitor.right - mi.rcMonitor.left) * (u64)(mi.rcMonitor.bottom - mi.rcMonitor.top);
        u64 score = (hz << 40) | ((u64)(mi.dwFlags & MONITORINFOF_PRIMARY) << 39) | area;
        Best *b = (Best *)p;
        if (score >= b->score) *b = {mi.rcWork, m, score};
        return TRUE;
    }, (LPARAM)&best);
    if (!best.mon) return false;
    *work = best.work;
    *mon = best.mon;
    return true;
}

// Windows' title bar in the app's own colours, so it reads as part of the window even with "Show accent colour on
// title bars" on
static void ui_caption_colors(HWND hwnd)
{
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
    auto colorref = [](u32 c) { return (COLORREF)RGB((c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff); };
    COLORREF caption = colorref(COL_BG), caption_text = colorref(COL_DIM), edge = colorref(COL_LINE);
    DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &caption, sizeof caption);
    DwmSetWindowAttribute(hwnd, 36 /* DWMWA_TEXT_COLOR */, &caption_text, sizeof caption_text);
    DwmSetWindowAttribute(hwnd, 34 /* DWMWA_BORDER_COLOR */, &edge, sizeof edge);
}

// The window's caption: the name and version, "Rekodr 0.3.1". A dev build (no REKODR_RELEASE) adds "dev" and the
// short commit it was built from, "Rekodr 0.3.1 dev 9edefa9", or just "dev" when `commit` is empty. Windows draws
// the caption in one font and colour, so the version can't be dimmer or smaller than the name.
static void ui_window_title(wchar_t *out, i32 cap, bool release, const char *commit)
{
    if (release) swprintf(out, cap, L"%hs %hs", APP_NAME, REKODR_VERSION);
    else swprintf(out, cap, L"%hs %hs dev%hs%hs", APP_NAME, REKODR_VERSION, commit[0] ? " " : "", commit);
}

static void state_place(i32 *x, i32 *y, i32 *w, i32 *h); // state.cpp
static bool state_open_max();                           // state.cpp
static void clipboard_text(const char *text);           // toast.cpp

// Whether the window can be drawn: it has its graphics device and ImGui draws with it. Windows may have none to give
// (the driver still resetting or being updated, a remote session), so a window without one tries again here, each
// time it's opened.
static bool ui_gpu_ready()
{
    if (!g_app.ui.hwnd || !ImGui::GetCurrentContext()) return false;
    if (ImGui::GetIO().BackendRendererUserData) return true;
    if (!gpu_init(g_app.ui.hwnd)) return false;
    return ImGui_ImplDX11_Init(g_gpu.device, g_gpu.context);
}

// Makes the window, hidden. One that gets no graphics device is there all the same, for ui_show to try again.
static bool ui_init()
{
    HINSTANCE inst = GetModuleHandleW(0);
    WNDCLASSEXW wc = {sizeof wc};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = diag_wndproc<ui_wndproc>;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(0, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(0x0a, 0x0a, 0x0a));
    wc.lpszClassName = L"rekodr.window";
    RegisterClassExW(&wc);

    // Where it was when Rekodr last ran (state_place), else centered on Windows' primary monitor, sized for it. A test
    // copy (REKODR_HOME) starts on the rightmost monitor instead, away from the user's work, unless it's the dev window
    // on the main one or REKODR_MONITOR=main asks for the main monitor (main_monitor: the fastest, for a test of how
    // fast it draws), or REKODR_MONITOR=off for a place past every monitor, drawn but seen by no one. The dev window
    // opens where it was.
    f32 scale = GetDpiForSystem() / 96.f;
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    HMONITOR mon;
    UINT dx, dy;
    char want[8];
    bool on_main = live_main() || (GetEnvironmentVariableA("REKODR_MONITOR", want, sizeof want) == 4 &&
                                   !strcmp(want, "main"));
    if (is_test_copy() && (on_main ? main_monitor(&work, &mon) : rightmost_monitor(&work, &mon)) &&
        GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy) == S_OK)
        scale = dx / 96.f;
    if (off_screen()) work = off_screen_area(); // only the scale is the monitor's: a small one doesn't make it small
    i32 w = ImMin((i32)(1280 * scale), (i32)(work.right - work.left)), h = ImMin((i32)(800 * scale), (i32)(work.bottom - work.top));
    i32 x = work.left + (work.right - work.left - w) / 2, y = work.top + (work.bottom - work.top - h) / 2;
    state_place(&x, &y, &w, &h);
    live_place(work, &x, &y, &w, &h);
    if (off_screen()) x = work.left, y = work.top;
    wchar_t title[64];
    ui_window_title(title, COUNT(title), UPDATE_RELEASE_BUILD, REKODR_COMMIT);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, title, WS_OVERLAPPEDWINDOW, x, y, w, h, 0, 0, inst, 0);
    if (!hwnd) return false;
    ui_caption_colors(hwnd);
    g_app.ui.hwnd = hwnd;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = 0; // nothing to remember: the layout is fixed
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigWindowsMoveFromTitleBarOnly = true; // popups have no title bar, so none of them can be dragged
    if (is_test_copy()) // ImGui::SetClipboardText and Ctrl+C in a text field: a test copy never touches the clipboard
        ImGui::GetPlatformIO().Platform_SetClipboardTextFn = [](ImGuiContext *, const char *text) { clipboard_text(text); };
    ImGui_ImplWin32_Init(hwnd);
    if (!ui_gpu_ready()) log_line("ui: no graphics device for the window: opening it tries again");
    ui_apply_accent(g_app.config.accent);
    ui_set_scale(GetDpiForWindow(hwnd) / 96.f);
    return true;
}

static void toast_notice(const char *title, const char *text, bool failed); // toast.cpp

// Opens the window on `screen`. Without a graphics device (ui_gpu_ready) it stays closed and a toast says why: nothing
// may draw then, and a restart with the window open would only meet the same again.
static void ui_show(Screen screen)
{
    Ui &ui = g_app.ui;
    DEV_LOG("show window, screen %d (was %s)", (int)screen, ui.shown ? "shown" : "hidden");
    ui.screen = screen;
    g_app.timeline.quick = false;
    // A test copy (REKODR_HOME) shows itself without taking the foreground, so tests leave the user's work alone
    bool test = is_test_copy();
    if (!ui.shown && !ui_gpu_ready()) {
        log_line("ui: the window stays closed: there is no graphics device to draw it with");
        toast_notice("Rekodr can't open its window", "Windows has no graphics for it now: try again in a moment", true);
        return;
    }
    if (!ui.shown) {
        bool max = IsZoomed(ui.hwnd) || (state_open_max() && !ui.shown_once);
        ShowWindow(ui.hwnd, max ? SW_SHOWMAXIMIZED : test ? SW_SHOWNOACTIVATE : SW_SHOW);
        ui.shown_once = true;
        ui.shown = true;
        library_window_shown(true);
    }
    if (IsIconic(ui.hwnd)) ShowWindow(ui.hwnd, test ? SW_SHOWNOACTIVATE : SW_RESTORE);
    // A second launch (Stream Deck, hotkey) gave us the right to take the foreground; the tray did too.
    if (!test) SetForegroundWindow(ui.hwnd);
    ui_wake(4);
}

// ---------------------------------------------------------------------------------------------------------------
// Kit: the controls every screen is built from, so the screens look like one app. Rules they keep:
// - No outlines. A control is a filled shape; the fill says what it is (accent = the main action, grey = an
//   ordinary one, none = a quiet one that only shows a fill under the mouse).
// - One accent per screen region at most: the primary button, the selected chip or nav item.
// - Sizes never depend on state: a segmented control sizes every segment to the widest label, a button that
//   changes its label is given a width.

// KIT_ACCENT: filled in the accent, white ink. KIT_TINT: a faint accent fill with accent ink, a quieter state.
// KIT_QUIET: a ghost in dim ink until the mouse is over it, for a button that's always there but rarely used.
// KIT_BLUE: a primary in Cloudflare's blue, for the step that happens on Cloudflare's own page.
enum KitKind { KIT_SECONDARY, KIT_PRIMARY, KIT_GHOST, KIT_DANGER, KIT_ACCENT, KIT_TINT, KIT_QUIET, KIT_BLUE };

static f32 kit_px(f32 v) { return v * g_dpi_scale; }

// Zooming a time view around `at`: where `at` sits across the view from..from+span (0 to 1), so it keeps its place on
// screen, or 0.5 when it is off the view, so it comes to the middle.
static f64 zoom_keep_frac(f64 at, f64 from, f64 span)
{
    return span > 0 && at >= from && at <= from + span ? (at - from) / span : 0.5;
}

// Text cut to max_w with "...", so a long name never runs into what's next to it.
static void text_clipped(ImDrawList *dl, ImVec2 p, f32 max_w, ImU32 col, const char *text)
{
    if (max_w <= 0) return;
    if (ImGui::CalcTextSize(text).x <= max_w) {
        dl->AddText(p, col, text);
        return;
    }
    static const char ell[] = "...";
    f32 ew = ImGui::CalcTextSize(ell).x;
    const char *end = text + strlen(text);
    while (end > text && ImGui::CalcTextSize(text, end).x + ew > max_w) {
        end--;
        while (end > text && ((u8)*end & 0xC0) == 0x80) end--; // whole UTF-8 characters
    }
    while (end > text && end[-1] == ' ') end--;
    if (end == text) return; // not even one letter fits: nothing rather than a lone "..."
    dl->AddText(p, col, text, end);
    dl->AddText(ImVec2(p.x + ImGui::CalcTextSize(text, end).x, p.y), col, ell);
}

// Frosted glass for a panel over the screen (the Library's notes): kit_frost blurs what is already drawn under
// a..b and lays it in as the panel's ground, with the panel's grey over it at KIT_FROST_TINT so text stays readable.
// While ImGui draws, a callback copies that part of the back buffer (with a margin, so the edges blur too) and blurs
// it in two Gaussian passes, across then down; the next draw is that picture, rounded. Flat look, or no shaders,
// gives the plain panel.
static const f32 KIT_FROST_TINT = 0.6f, KIT_FROST_MARGIN = 24;
struct KitFrost {
    ID3D11Texture2D          *tex[2];
    ID3D11ShaderResourceView *srv[2];
    ID3D11RenderTargetView   *rtv[2];
    i32                       w, h;
    ID3D11VertexShader       *vs;
    ID3D11PixelShader        *ps;
    ID3D11Buffer             *cb;
    ID3D11SamplerState       *sampler;
    bool                      failed;
};
static KitFrost g_frost;
struct KitFrostCut {
    i32 x, y, w, h; // the part of the back buffer copied, margin and all
    f32 spread;     // pixels between taps: the blur's width follows the UI's scale
};

static bool kit_frost_ready()
{
    KitFrost &f = g_frost;
    if (f.ps) return true;
    if (f.failed || !g_gpu.device) return false;
    // One triangle over the target; the pixel shader samples texture0 along `step`, clamped to the copied part
    static const char *const vs_src =
        "float4 main(uint id : SV_VertexID) : SV_POSITION {\n"
        "  return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0, 1);\n"
        "}\n";
    static const char *const ps_src =
        "cbuffer C : register(b0) { float2 step; float2 texel; float2 hi; float2 pad; };\n"
        "sampler sampler0;\n"
        "Texture2D texture0;\n"
        "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
        "  float2 uv = pos.xy * texel;\n"
        "  float4 sum = 0; float total = 0;\n"
        "  [unroll] for (int i = -12; i <= 12; i++) {\n"
        "    float w = exp(-i * i / 32.0);\n"
        "    sum += w * texture0.SampleLevel(sampler0, clamp(uv + step * i, texel * 0.5, hi), 0);\n"
        "    total += w;\n"
        "  }\n"
        "  return float4(sum.rgb / total, 1);\n"
        "}\n";
    ID3DBlob *vb = 0, *pb = 0, *err = 0;
    HRESULT hr = D3DCompile(vs_src, strlen(vs_src), 0, 0, 0, "main", "vs_4_0", 0, 0, &vb, &err);
    if (err) log_line("frost: vertex shader: %s", (const char *)err->GetBufferPointer()), err->Release(), err = 0;
    if (SUCCEEDED(hr)) hr = D3DCompile(ps_src, strlen(ps_src), 0, 0, 0, "main", "ps_4_0", 0, 0, &pb, &err);
    if (err) log_line("frost: pixel shader: %s", (const char *)err->GetBufferPointer()), err->Release();
    if (SUCCEEDED(hr)) hr = g_gpu.device->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), 0, &f.vs);
    if (SUCCEEDED(hr)) hr = g_gpu.device->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), 0, &f.ps);
    if (vb) vb->Release();
    if (pb) pb->Release();
    D3D11_BUFFER_DESC d = {};
    d.ByteWidth = 32;
    d.Usage = D3D11_USAGE_DYNAMIC;
    d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (SUCCEEDED(hr)) hr = g_gpu.device->CreateBuffer(&d, 0, &f.cb);
    D3D11_SAMPLER_DESC s = {};
    s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    s.MaxLOD = D3D11_FLOAT32_MAX;
    if (SUCCEEDED(hr)) hr = g_gpu.device->CreateSamplerState(&s, &f.sampler);
    if (FAILED(hr)) {
        log_line("frost: no blur, plain panels (0x%08lx)", (unsigned long)hr);
        if (f.ps) f.ps->Release(), f.ps = 0;
        f.failed = true;
        return false;
    }
    return true;
}

// The two textures, at least w x h: the copy, blurred across into the second, then down back into the first
static bool kit_frost_size(i32 w, i32 h)
{
    KitFrost &f = g_frost;
    if (f.tex[0] && f.w >= w && f.h >= h) return true;
    for (i32 i = 0; i < 2; i++) {
        if (f.srv[i]) f.srv[i]->Release(), f.srv[i] = 0;
        if (f.rtv[i]) f.rtv[i]->Release(), f.rtv[i] = 0;
        if (f.tex[i]) f.tex[i]->Release(), f.tex[i] = 0;
    }
    f.w = w > f.w ? w : f.w;
    f.h = h > f.h ? h : f.h;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = f.w;
    d.Height = f.h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; // the swap chain's
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    for (i32 i = 0; i < 2; i++) {
        if (FAILED(g_gpu.device->CreateTexture2D(&d, 0, &f.tex[i])) ||
            FAILED(g_gpu.device->CreateShaderResourceView(f.tex[i], 0, &f.srv[i])) ||
            FAILED(g_gpu.device->CreateRenderTargetView(f.tex[i], 0, &f.rtv[i]))) {
            log_line("frost: no textures %dx%d", f.w, f.h);
            f.failed = true;
            return false;
        }
    }
    return true;
}

// Runs while ImGui draws: copies the cut out of the back buffer and blurs it in g_frost.tex[0]. ImGui's own state
// comes back with the ImDrawCallback_ResetRenderState after it; the render target is put back here.
static void kit_frost_blur(const ImDrawList *, const ImDrawCmd *cmd)
{
    KitFrost &f = g_frost;
    KitFrostCut c;
    memcpy(&c, cmd->UserCallbackData, sizeof c);
    ID3D11DeviceContext *ctx = g_gpu.context;
    ID3D11Resource *back = 0;
    g_gpu.target->GetResource(&back);
    D3D11_BOX box = {(UINT)c.x, (UINT)c.y, 0, (UINT)(c.x + c.w), (UINT)(c.y + c.h), 1};
    ctx->CopySubresourceRegion(f.tex[0], 0, 0, 0, 0, back, 0, &box);
    back->Release();
    D3D11_VIEWPORT vp = {0, 0, (f32)c.w, (f32)c.h, 0, 1};
    D3D11_RECT all = {0, 0, c.w, c.h};
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetScissorRects(1, &all);
    ctx->IASetInputLayout(0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(f.vs, 0, 0);
    ctx->PSSetShader(f.ps, 0, 0);
    ctx->PSSetSamplers(0, 1, &f.sampler);
    ctx->PSSetConstantBuffers(0, 1, &f.cb);
    ctx->OMSetBlendState(0, 0, 0xffffffff);
    f32 tx = 1.f / f.w, ty = 1.f / f.h;
    ID3D11ShaderResourceView *none = 0;
    for (i32 pass = 0; pass < 2; pass++) {
        f32 k[8] = {pass ? 0 : c.spread * tx, pass ? c.spread * ty : 0, tx, ty, (c.w - 0.5f) * tx, (c.h - 0.5f) * ty, 0, 0};
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(f.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            memcpy(m.pData, k, sizeof k);
            ctx->Unmap(f.cb, 0);
        }
        ctx->PSSetShaderResources(0, 1, &none);
        ctx->OMSetRenderTargets(1, &f.rtv[1 - pass], 0);
        ctx->PSSetShaderResources(0, 1, &f.srv[pass]);
        ctx->Draw(3, 0);
    }
    ctx->PSSetShaderResources(0, 1, &none);
    ctx->OMSetRenderTargets(1, &g_gpu.target, 0);
}

// A panel from a to b with corners of r: frosted glass over what is under it, or the plain panel.
static void kit_frost(ImDrawList *dl, ImVec2 a, ImVec2 b, f32 r)
{
    ImVec2 o = ImGui::GetMainViewport()->Pos; // the back buffer's 0,0
    f32 m = kit_px(KIT_FROST_MARGIN);
    i32 x0 = (i32)fmaxf(a.x - o.x - m, 0), y0 = (i32)fmaxf(a.y - o.y - m, 0);
    i32 x1 = (i32)fminf(b.x - o.x + m, (f32)g_gpu.width), y1 = (i32)fminf(b.y - o.y + m, (f32)g_gpu.height);
    if (!g_glass || !g_gpu.target || x1 <= x0 || y1 <= y0 || !kit_frost_ready() || !kit_frost_size(x1 - x0, y1 - y0)) {
        dl->AddRectFilled(a, b, ImGui::GetColorU32(rgb(COL_PANEL2)), r);
        return;
    }
    KitFrostCut c = {x0, y0, x1 - x0, y1 - y0, fmaxf(g_dpi_scale, 1)};
    dl->AddCallback(kit_frost_blur, &c, sizeof c);
    dl->AddCallback(ImDrawCallback_ResetRenderState, 0);
    f32 u0 = (a.x - o.x - x0) / g_frost.w, v0 = (a.y - o.y - y0) / g_frost.h;
    f32 u1 = u0 + (b.x - a.x) / g_frost.w, v1 = v0 + (b.y - a.y) / g_frost.h;
    dl->AddImageRounded((ImTextureID)(intptr_t)g_frost.srv[0], a, b, ImVec2(u0, v0), ImVec2(u1, v1), IM_COL32_WHITE, r);
    dl->AddRectFilled(a, b, ImGui::GetColorU32(rgb(COL_PANEL2, KIT_FROST_TINT)), r);
}

static const char *const SCREEN_NAMES[] = {"library", "timeline", "editor", "options"};
static const char *screen_name(Screen s) { return (u32)s < COUNT(SCREEN_NAMES) ? SCREEN_NAMES[s] : "?"; }

// Dev mode: a control was used. label is a widget label or id: its icon and "##..." are left out ("##play" = "play").
static void dev_click(const char *what, const char *label, const char *extra = "")
{
    if (!g_dev) return;
    if (!label) label = "";
    while ((u8)label[0] == 0xEE || (u8)label[0] == 0xEF || label[0] == ' ') label += (u8)label[0] == ' ' ? 1 : 3;
    char text[160];
    const char *hash = strstr(label, "##");
    if (hash == label) str_set(text, label + 2);
    else snprintf(text, sizeof text, "%.*s", hash ? (int)(hash - label) : (int)strlen(label), label);
    log_line("%s: %s \"%s\"%s%s", screen_name(g_app.ui.screen), what, text, extra[0] ? " " : "", extra);
}

// A text button. size 0 = fit the label.
// A click outside an open list or menu closes it and also does what was clicked: ImGui by itself would only close
// it and make the click be done again. ui_popups_click_through, at the start of a frame, closes the list before
// anything is drawn, so the click lands as if it had never been open. The one exception is the control the list
// dropped from: clicking that again only closes it, and kit_closed_here tells that control so.
static ImGuiID g_popup_opener;      // the control whose click opened the list that is open
static ImGuiID g_popup_top;         // the list that was on top last frame
static ImGuiID g_popup_closed_from; // the opener of a list closed by the click that is still held

static void ui_popups_click_through()
{
    ImGuiContext &g = *ImGui::GetCurrentContext();
    // The opener stays told until the button that closed its list is let go: its click is the release
    if (g_popup_closed_from && !ImGui::IsMouseDown(ImGuiMouseButton_Left) && !ImGui::IsMouseReleased(ImGuiMouseButton_Left))
        g_popup_closed_from = 0;
    ImGuiID top = g.OpenPopupStack.Size ? g.OpenPopupStack.back().PopupId : 0;
    if (top && top != g_popup_top && g.OpenPopupStack.Size == 1)
        g_popup_opener = g.LastActiveIdTimer < 0.5f ? g.LastActiveId : 0; // newly open: whatever was just pressed
    g_popup_top = top;
    if (!top || !ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::GetTopMostPopupModal()) return;
    ImGuiWindow *over = g.HoveredWindow;
    if (over && (over->RootWindow->Flags & ImGuiWindowFlags_Popup)) return; // a click in the list itself
    ImGui::ClosePopupToLevel(0, true);
    g_popup_closed_from = g_popup_opener;
    g_popup_top = 0;
}

// True for the control (by its id) that the list just closed by this click had dropped from.
static bool kit_closed_here(ImGuiID id)
{
    return id && id == g_popup_closed_from;
}

// A faint outline on the pill just drawn, so a button filled in COL_PANEL2 still reads as one on a surface of the
// same colour: every popup (ImGuiCol_PopupBg), and the cards that are raised to it.
static void kit_outline_item()
{
    ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    ImGui::GetWindowDrawList()->AddRect(a, b, col32(COL_FAINT), (b.y - a.y) / 2, 0, kit_px(1));
}

// Secondary, danger and disabled buttons are filled in COL_PANEL2, a popup's own colour: in a popup they get
// kit_outline_item.
static bool kit_button(const char *label, KitKind kind = KIT_SECONDARY, ImVec2 size = ImVec2(0, 0), bool enabled = true)
{
    u32 bg = COL_PANEL2, hover = COL_HOVER, text = COL_TEXT;
    f32 bg_a = 1;
    bool bold = kind == KIT_PRIMARY || kind == KIT_BLUE;
    switch (kind) {
    case KIT_PRIMARY: bg = COL_WHITE; hover = 0xe6e6e6; text = COL_BG; break;
    case KIT_BLUE: bg = 0x0051c3; hover = 0x003d94; text = COL_WHITE; break;
    case KIT_GHOST: bg_a = 0; break;
    case KIT_DANGER: text = COL_RED; break;
    default: break;
    }
    if (!enabled) { // disabled: a quiet fill and faint text, whatever kind it is
        bg = hover = COL_PANEL2;
        text = COL_FAINT;
        bg_a = kind == KIT_GHOST ? 0.0f : 1.0f;
    }
    ImGui::PushStyleColor(ImGuiCol_Button, rgb(bg, bg_a));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, rgb(hover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kind == KIT_PRIMARY && enabled ? rgb(0xcccccc) : rgb(hover, 0.8f));
    ImGui::PushStyleColor(ImGuiCol_Text, rgb(text));
    // A pill: its ends round right off
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, (size.y > 0 ? size.y : ImGui::GetFrameHeight()) / 2);
    if (bold) ImGui::PushFont(g_font_bold);
    if (!enabled) ImGui::BeginDisabled();
    bool clicked = ImGui::Button(label, size) && !kit_closed_here(ImGui::GetItemID());
    uit_item(label);
    if (!enabled) ImGui::EndDisabled();
    if (bg == COL_PANEL2 && bg_a > 0 && (ImGui::GetCurrentWindow()->RootWindow->Flags & ImGuiWindowFlags_Popup))
        kit_outline_item();
    if (clicked && enabled) dev_click("button", label);
    if (bold) ImGui::PopFont();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
    return clicked && enabled;
}

static void kit_tip(const char *what, const char *keys = 0);

// The tooltip the next kit_icon_button shows: kit_next_tip("Play", "Space") just before drawing it.
static const char *g_next_tip, *g_next_tip_keys;
static void kit_next_tip(const char *what, const char *keys = 0)
{
    g_next_tip = what;
    g_next_tip_keys = keys;
}

// A name's first character, for a letter tile: a whole character in any script, a capital when it's an ASCII letter.
static void ui_first_letter(const char *name, char out[8])
{
    unsigned int c = 0;
    i32 n = name && *name ? ImTextCharFromUtf8(&c, name, 0) : 0;
    memcpy(out, name, n);
    out[n] = 0;
    if (n == 1) out[0] = (char)toupper((u8)out[0]);
}

// Draws an icon (ICON_*) with the middle of its ink on `c`. Placing it by its advance and line instead rounds the ink a
// pixel off the middle in some boxes.
// The icons drawn rather than taken from the font, in a 24 box with a 1.7 stroke, the thin line of the font's icons:
// polylines of x, y pairs, each ended by -1, the last by -2
static const f32 ICON_LINES_ZOOM_SEL[] = {9, 5, 9, 19, -1, 15, 5, 15, 19, -1, 2.5f, 12, 7, 12, -1,
                                          5, 9.5f, 7, 12, 5, 14.5f, -1, 21.5f, 12, 17, 12, -1,
                                          19, 9.5f, 17, 12, 19, 14.5f, -2};
static const f32 ICON_LINES_ZOOM_ALL[] = {3, 5, 3, 19, -1, 21, 5, 21, 19, -1, 12, 12, 6.5f, 12, -1,
                                          8.5f, 9.5f, 6.5f, 12, 8.5f, 14.5f, -1, 12, 12, 17.5f, 12, -1,
                                          15.5f, 9.5f, 17.5f, 12, 15.5f, 14.5f, -2};

static void kit_icon_at(ImDrawList *dl, ImVec2 c, u32 col, const char *icon, f32 size = 0)
{
    ImFont *f = g_font_icon;
    if (!size) size = f->FontSize;
    if (icon[0] == '\x01') {
        const f32 *p = icon[1] == '1' ? ICON_LINES_ZOOM_SEL : ICON_LINES_ZOOM_ALL;
        f32 k = size / 20; // as tall as the font's icons
        ImVec2 pts[8];
        i32 n = 0;
        for (;; p += 2) {
            if (*p < 0) {
                dl->AddPolyline(pts, n, col, 0, 1.7f * k);
                n = 0;
                if (*p < -1) break;
                p--; // a marker is one number, not a pair
                continue;
            }
            pts[n++] = ImVec2(c.x + (p[0] - 12) * k, c.y + (p[1] - 12) * k);
        }
        return;
    }
    unsigned int cp = 0;
    ImTextCharFromUtf8(&cp, icon, 0);
    const ImFontGlyph *g = f->FindGlyphNoFallback((ImWchar)cp);
    f32 s = size / f->FontSize;
    ImVec2 at = g ? ImVec2(roundf(c.x - (g->X0 + g->X1) * s / 2), roundf(c.y - (g->Y0 + g->Y1) * s / 2))
                  : ImVec2(floorf(c.x - size / 2), floorf(c.y - size / 2));
    dl->AddText(f, size, at, col, icon);
}

// A square button showing one icon (ICON_*). id must be unique in the window ("##play"). active draws it selected.
static bool kit_icon_button(const char *icon, const char *id, KitKind kind = KIT_GHOST, bool enabled = true,
                            bool active = false, f32 size = 0)
{
    const char *tip = g_next_tip, *tip_keys = g_next_tip_keys;
    g_next_tip = g_next_tip_keys = 0;
    if (size <= 0) size = ImGui::GetFrameHeight();
    ImVec2 a = ImGui::GetCursorScreenPos();
    if (!enabled) ImGui::BeginDisabled();
    bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size)) && !kit_closed_here(ImGui::GetItemID());
    uit_item(id);
    if (!enabled) ImGui::EndDisabled();
    if (tip) kit_tip(tip, tip_keys);
    if (clicked && enabled) dev_click("button", id);
    bool hot = enabled && ImGui::IsItemHovered(), held = hot && ImGui::IsItemActive();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 z(a.x + size, a.y + size);
    u32 fill = 0, ink = COL_TEXT;
    f32 fill_a = 1;
    switch (kind) {
    case KIT_PRIMARY: fill = held ? 0xcccccc : hot ? 0xe6e6e6 : COL_WHITE; ink = COL_BG; break;
    case KIT_SECONDARY: fill = hot ? COL_HOVER : COL_PANEL2; break;
    case KIT_DANGER: fill = hot ? COL_HOVER : COL_PANEL2; ink = COL_RED; break;
    case KIT_ACCENT: fill = held ? COL_ACCENT_DOWN : hot ? COL_ACCENT_HOVER : COL_ACCENT; ink = COL_WHITE; break;
    case KIT_TINT: fill = COL_ACCENT; fill_a = hot ? 0.32f : 0.2f; ink = COL_ACCENT_HOVER; break;
    default: // a veil of white over whatever is behind it
        fill = COL_WHITE;
        fill_a = active ? 0.14f : hot ? 0.08f : 0;
        if (!active && !hot) ink = kind == KIT_QUIET ? COL_DIM : 0xc8c8c8;
        break;
    }
    if (held && kind != KIT_PRIMARY && kind != KIT_ACCENT) fill_a *= 0.8f;
    if (fill_a > 0) dl->AddRectFilled(a, z, col32(fill, fill_a), size / 2);
    kit_icon_at(dl, ImVec2(a.x + size / 2, a.y + size / 2), col32(ink, enabled ? 1 : 0.35f), icon);
    return clicked && enabled;
}

// A button with an arrow on its right edge, in one piece `size` wide: the main part does the usual thing, the arrow
// (as wide as the button is tall) opens a choice. Returns 1 for the main part, 2 for the arrow or a right-click on
// either, 0 for neither. Each part is on or off by itself.
static i32 kit_split_button(const char *label, const char *id, KitKind kind, ImVec2 size, bool enabled = true,
                            bool arrow_enabled = true, f32 progress = -1, const char *tip = 0, const char *arrow_tip = 0)
{
    f32 h = size.y > 0 ? size.y : ImGui::GetFrameHeight(), aw = h, r = h / 2, inset = ImGui::GetStyle().FrameRounding;
    ImVec2 a = ImGui::GetCursorScreenPos(), z(a.x + size.x, a.y + h);
    f32 split = floorf(z.x - aw);
    ImGui::PushID(id);
    i32 hit = 0;
    bool hot[2], held[2], on[2] = {enabled, arrow_enabled};
    for (i32 i = 0; i < 2; i++) {
        ImGui::SetCursorScreenPos(ImVec2(i ? split : a.x, a.y));
        if (!on[i]) ImGui::BeginDisabled();
        bool clicked = ImGui::InvisibleButton(i ? "##arrow" : "##main", ImVec2(i ? aw : split - a.x, h)) &&
                       !kit_closed_here(ImGui::GetItemID());
        uit_item(id, i ? " arrow" : "");
        bool right = on[1] && ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
        if (!on[i]) ImGui::EndDisabled();
        if (const char *t = i ? arrow_tip : tip) kit_tip(t);
        hot[i] = on[i] && ImGui::IsItemHovered();
        held[i] = hot[i] && ImGui::IsItemActive();
        if (clicked && on[i]) hit = i + 1;
        if (right) hit = 2;
    }
    ImGui::PopID();
    if (hit) dev_click("button", label, hit == 2 ? "(arrow)" : "");
    u32 bg = COL_PANEL2, hover = COL_HOVER, ink = COL_TEXT;
    f32 tint = 0; // KIT_TINT: the accent over the plain fill, this strong
    switch (kind) {
    case KIT_PRIMARY: bg = COL_WHITE; hover = 0xe6e6e6; ink = COL_BG; break;
    case KIT_DANGER: ink = COL_RED; break;
    case KIT_ACCENT: bg = COL_ACCENT; hover = COL_ACCENT_HOVER; ink = COL_WHITE; break;
    case KIT_TINT: tint = 0.2f; ink = COL_ACCENT_HOVER; break;
    default: break;
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    for (i32 i = 0; i < 2; i++) {
        u32 fill = !on[i] ? COL_PANEL2 : hot[i] ? hover : bg;
        ImVec2 p0(i ? split : a.x, a.y), p1(i ? z.x : split, z.y);
        ImDrawFlags corners = i ? ImDrawFlags_RoundCornersRight : ImDrawFlags_RoundCornersLeft;
        dl->AddRectFilled(p0, p1, col32(fill, held[i] ? 0.8f : 1.f), r, corners);
        if (tint > 0 && on[i]) dl->AddRectFilled(p0, p1, col32(COL_ACCENT, hot[i] ? tint + 0.1f : tint), r, corners);
    }
    // One thin divider on whole pixels, so the halves read as one button
    f32 lw = fmaxf(1, floorf(kit_px(1)));
    dl->AddRectFilled(ImVec2(split, floorf(a.y + kit_px(6))), ImVec2(split + lw, floorf(z.y - kit_px(6))),
                      col32(0x000000, 0.3f));
    if (progress >= 0) { // a thin bar along the bottom edge
        f32 by = z.y - kit_px(4), x0 = a.x + inset, x1 = z.x - inset, bh = kit_px(2);
        dl->AddRectFilled(ImVec2(x0, by), ImVec2(x1, by + bh), col32(kind == KIT_PRIMARY ? COL_BG : COL_WHITE, 0.2f), bh);
        dl->AddRectFilled(ImVec2(x0, by), ImVec2(x0 + (x1 - x0) * (progress > 1 ? 1 : progress), by + bh), col32(COL_ACCENT), bh);
    }
    if (kind == KIT_PRIMARY) ImGui::PushFont(g_font_bold);
    const char *end = ImGui::FindRenderedTextEnd(label);
    ImVec2 ts = ImGui::CalcTextSize(label, end);
    dl->AddText(ImVec2(floorf(a.x + (split - a.x - ts.x) / 2), floorf(a.y + (h - ts.y) / 2)),
                col32(enabled ? ink : COL_FAINT), label, end);
    if (kind == KIT_PRIMARY) ImGui::PopFont();
    ImGui::PushFont(g_font_icon);
    ImVec2 is = ImGui::CalcTextSize(ICON_DOWN);
    f32 s = 0.7f; // the arrow a little smaller than an icon
    dl->AddText(g_font_icon, g_font_icon->FontSize * s,
                ImVec2(floorf(split + (aw - is.x * s) / 2), floorf(a.y + (h - is.y * s) / 2)),
                col32(arrow_enabled ? ink : COL_FAINT), ICON_DOWN);
    ImGui::PopFont();
    ImGui::SetCursorScreenPos(a);
    ImGui::Dummy(ImVec2(size.x, h));
    return hit;
}

// The left edge of a split button's menu `menu_w` wide, under a button at `ax` that is `bw` wide, in a window whose
// right edge is `right`: the left edges lined up, or the right edges when that would run past the window.
static f32 kit_split_menu_x(f32 ax, f32 bw, f32 menu_w, f32 right)
{
    f32 mw = menu_w > bw ? menu_w : bw;
    return ax + mw <= right ? ax : ax + bw - mw;
}

// Before BeginPopup(`popup`) of a split button's menu: it opens straight under the button at `a` (its top-left
// corner), at least the button's width `w`, left edges lined up, or right edges when it would run past the window.
// The menu's width is the one it had when last shown.
static void kit_split_menu_next(ImVec2 a, f32 w, const char *popup)
{
    char name[24];
    snprintf(name, sizeof name, "##Popup_%08x", ImGui::GetID(popup));
    ImGuiWindow *menu = ImGui::FindWindowByName(name);
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    f32 x = kit_split_menu_x(a.x, w, menu ? menu->Size.x : w, vp->WorkPos.x + vp->WorkSize.x);
    ImGui::SetNextWindowPos(ImVec2(x, a.y + ImGui::GetFrameHeight() + kit_px(4)), ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0), ImVec2(FLT_MAX, FLT_MAX));
}

// Before BeginPopup(`popup`) of a Share button's menu: it opens under the button s0..s1 like a drop-down, its right
// edge on the button's, a small gap between, or above the button when there's no room under it. The menu's size is
// the one it had when last shown.
static void kit_menu_under(ImVec2 s0, ImVec2 s1, const char *popup)
{
    char name[24];
    snprintf(name, sizeof name, "##Popup_%08x", ImGui::GetID(popup));
    ImGuiWindow *menu = ImGui::FindWindowByName(name);
    ImVec2 size = menu ? menu->Size : ImVec2(0, 0);
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    f32 gap = kit_px(4), x = ImMax(vp->WorkPos.x, s1.x - size.x), y = s1.y + gap;
    if (y + size.y > vp->WorkPos.y + vp->WorkSize.y && s0.y - gap - size.y >= vp->WorkPos.y) y = s0.y - gap - size.y;
    ImGui::SetNextWindowPos(ImVec2(floorf(x), floorf(y)), ImGuiCond_Always);
}

// Is the key named [s, e) held right now? Names as the Help window writes them: Ctrl, Shift, Space, Page Up, Left,
// F1, A, 5, + and so on.
static bool kit_key_held(const char *s, const char *e)
{
    i32 n = (i32)(e - s);
    char k[16];
    if (n <= 0 || n >= (i32)sizeof k) return false;
    for (i32 i = 0; i < n; i++) k[i] = (char)tolower((unsigned char)s[i]);
    k[n] = 0;
    ImGuiIO &io = ImGui::GetIO();
    if (!strcmp(k, "ctrl")) return io.KeyCtrl;
    if (!strcmp(k, "shift")) return io.KeyShift;
    if (!strcmp(k, "alt")) return io.KeyAlt;
    if (!strcmp(k, "+")) return ImGui::IsKeyDown(ImGuiKey_Equal) || ImGui::IsKeyDown(ImGuiKey_KeypadAdd);
    if (!strcmp(k, "-")) return ImGui::IsKeyDown(ImGuiKey_Minus) || ImGui::IsKeyDown(ImGuiKey_KeypadSubtract);
    if (!strcmp(k, "enter")) return ImGui::IsKeyDown(ImGuiKey_Enter) || ImGui::IsKeyDown(ImGuiKey_KeypadEnter);
    if (n == 1 && k[0] >= 'a' && k[0] <= 'z') return ImGui::IsKeyDown((ImGuiKey)(ImGuiKey_A + (k[0] - 'a')));
    if (n == 1 && k[0] >= '0' && k[0] <= '9') return ImGui::IsKeyDown((ImGuiKey)(ImGuiKey_0 + (k[0] - '0')));
    if (k[0] == 'f' && n <= 3 && atoi(k + 1) >= 1 && atoi(k + 1) <= 24)
        return ImGui::IsKeyDown((ImGuiKey)(ImGuiKey_F1 + atoi(k + 1) - 1));
    static const struct { const char *name; ImGuiKey key; } named[] = {
        {"space", ImGuiKey_Space},   {"esc", ImGuiKey_Escape},          {"delete", ImGuiKey_Delete},
        {"home", ImGuiKey_Home},     {"end", ImGuiKey_End},             {"page up", ImGuiKey_PageUp},
        {"page down", ImGuiKey_PageDown}, {"left", ImGuiKey_LeftArrow}, {"right", ImGuiKey_RightArrow},
        {"up", ImGuiKey_UpArrow},    {"down", ImGuiKey_DownArrow},      {"tab", ImGuiKey_Tab},
    };
    for (auto &m : named)
        if (!strcmp(k, m.name)) return ImGui::IsKeyDown(m.key);
    return false;
}

// A key cap with its top-left at (x, y), in the small font: raised, and white while the key is held.
// Returns its width.
static f32 kit_keycap(ImDrawList *dl, f32 x, f32 y, const char *s, const char *e)
{
    ImGui::PushFont(g_font_small);
    f32 sh = ImGui::GetTextLineHeight(), cap_h = sh + kit_px(6);
    ImVec2 ts = ImGui::CalcTextSize(s, e);
    f32 cw = fmaxf(ts.x + kit_px(14), cap_h);
    bool lit = kit_key_held(s, e);
    f32 drop = lit ? kit_px(1) : 0; // pressed in a little
    dl->AddRectFilled(ImVec2(x, y + kit_px(2)), ImVec2(x + cw, y + cap_h + kit_px(2)), col32(0x050505), kit_px(5));
    dl->AddRectFilled(ImVec2(x, y + drop), ImVec2(x + cw, y + cap_h + drop), col32(lit ? COL_WHITE : COL_HOVER), kit_px(5));
    dl->AddText(ImVec2(floorf(x + (cw - ts.x) / 2), floorf(y + drop + (cap_h - sh) / 2)), col32(lit ? COL_BG : COL_TEXT), s, e);
    ImGui::PopFont();
    return cw;
}

// A tooltip for the item just drawn: what it does and, if it has one, its key ("Space", "Ctrl+F") as caps, with
// " or " between alternatives ("Shift+Left or J"). A line break in both gives a row each: "Zoom in\nZoom out" with
// "+\n-"; a row with no key has an empty line. Shown only with Options > General > Tooltips on; that switch is the
// one place tooltips are turned off.
static void kit_tip_show(const char *what, const char *keys);

static void kit_tip(const char *what, const char *keys)
{
    if (!g_app.config.tooltips || !ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        return;
    kit_tip_show(what, keys);
}

// kit_tip for a spot drawn inside a bigger item (a card's tick box): shown once the mouse has rested over a..b for
// as long as kit_tip waits, while the window is under it. `always` shows it with tooltips switched off too.
static void kit_tip_rect(ImVec2 a, ImVec2 b, const char *what, bool always = false)
{
    static ImVec2 at;
    static f64 since;
    if (!(g_app.config.tooltips || always) || !ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) ||
        !ImGui::IsMouseHoveringRect(a, b))
        return;
    f64 now = ImGui::GetTime();
    ImVec2 md = ImGui::GetIO().MouseDelta;
    if (at.x != a.x || at.y != a.y || md.x || md.y) at = a, since = now;
    if (now - since >= ImGui::GetStyle().HoverDelayShort) kit_tip_show(what, 0);
    else ui_wake();
}

static void kit_tip_show(const char *what, const char *keys)
{
    // A row per line of `what`, its keys the same line of `keys` ("" for none), lined up in a column after the
    // widest; " or " between alternatives, drawn as a dim "or" between their caps
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kit_px(10), kit_px(7)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, kit_px(7));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, rgb(COL_PANEL2));
    if (ImGui::BeginTooltip()) {
        ImGui::PushFont(g_font_small);
        f32 cap_h = ImGui::GetTextLineHeight() + kit_px(8), or_w = ImGui::CalcTextSize("or").x;
        ImGui::PopFont();
        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImVec2 a = ImGui::GetCursorScreenPos();
        f32 th = ImGui::GetTextLineHeight(), h = keys ? fmaxf(th, cap_h) : th, gap = kit_px(3);
        auto line_end = [](const char *p) { return p + strcspn(p, "\n"); };
        f32 text_w = 0;
        i32 rows = 0;
        for (const char *p = what;; p = line_end(p) + 1) {
            text_w = fmaxf(text_w, ImGui::CalcTextSize(p, line_end(p)).x);
            rows++;
            if (!*line_end(p)) break;
        }
        f32 kx = a.x + text_w + kit_px(10), right = a.x + text_w;
        const char *k = keys;
        i32 r = 0;
        for (const char *p = what;; p = line_end(p) + 1, r++) {
            f32 y = a.y + r * (h + gap);
            dl->AddText(ImVec2(a.x, y + floorf((h - th) / 2)), ImGui::GetColorU32(ImGuiCol_Text), p, line_end(p));
            if (k) {
                const char *ke = line_end(k), *alt = k;
                f32 x = kx;
                while (alt < ke) {
                    const char *ae = alt; // this alternative's end: " or " or the line's
                    while (ae < ke && !(ae + 4 <= ke && !strncmp(ae, " or ", 4))) ae++;
                    for (const char *c = alt; c < ae;) {
                        const char *q = c;
                        while (q < ae && !(*q == '+' && q > c)) q++; // "Ctrl++" is Ctrl and +
                        x += kit_keycap(dl, x, y, c, q) + kit_px(3);
                        c = q < ae ? q + 1 : q;
                    }
                    if (ae >= ke) break;
                    ImGui::PushFont(g_font_small);
                    dl->AddText(ImVec2(x + kit_px(2), y + floorf((cap_h - ImGui::GetTextLineHeight()) / 2)),
                                col32(COL_DIM), "or");
                    ImGui::PopFont();
                    x += or_w + kit_px(7);
                    alt = ae + 4;
                }
                right = fmaxf(right, x - kit_px(3));
                k = *ke ? ke + 1 : ke;
            }
            if (!*line_end(p)) break;
        }
        ImGui::Dummy(ImVec2(right - a.x, rows * h + (rows - 1) * gap));
        ImGui::EndTooltip();
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
}

// A row of options sharing one rounded track; the chosen one is lifted. Every segment is as wide as the widest
// label (or item_w), so nothing moves. Returns true when *sel changed.
static bool kit_segmented(const char *id, const char *const *labels, i32 n, i32 *sel, f32 item_w = 0)
{
    ImGuiStyle &st = ImGui::GetStyle();
    if (item_w <= 0)
        for (i32 i = 0; i < n; i++) item_w = fmaxf(item_w, ImGui::CalcTextSize(labels[i]).x + 2 * st.FramePadding.x);
    f32 h = ImGui::GetFrameHeight(), pad = kit_px(3);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, ImVec2(a.x + n * item_w + 2 * pad, a.y + h), col32(COL_PANEL2), st.FrameRounding);
    bool changed = false;
    ImGui::PushID(id);
    for (i32 i = 0; i < n; i++) {
        ImVec2 p(a.x + pad + i * item_w, a.y + pad);
        ImGui::SetCursorScreenPos(p);
        ImGui::PushID(i);
        bool clicked = ImGui::InvisibleButton("##seg", ImVec2(item_w, h - 2 * pad));
        uit_item(labels[i]);
        bool hot = ImGui::IsItemHovered();
        ImGui::PopID();
        if (clicked && *sel != i) {
            *sel = i;
            changed = true;
            dev_click(id, labels[i]);
        }
        bool on = *sel == i;
        if (on) dl->AddRectFilled(p, ImVec2(p.x + item_w, p.y + h - 2 * pad), col32(COL_OFF), st.FrameRounding - 2);
        else if (hot) dl->AddRectFilled(p, ImVec2(p.x + item_w, p.y + h - 2 * pad), col32(COL_HOVER), st.FrameRounding - 2);
        ImVec2 ts = ImGui::CalcTextSize(labels[i]);
        dl->AddText(ImVec2(floorf(p.x + (item_w - ts.x) / 2), floorf(a.y + (h - ts.y) / 2)), col32(on || hot ? COL_TEXT : COL_DIM), labels[i]);
    }
    ImGui::PopID();
    ImGui::SetCursorScreenPos(a);
    ImGui::Dummy(ImVec2(n * item_w + 2 * pad, h));
    return changed;
}

// A time of day to the millisecond, hour 0-23
struct KitClock {
    i32 h, m, s, ms;
};

// A typed time of day, Premiere style, read against `now` (the time being changed): digits fill the seconds,
// minutes and hours from the right (221514 is 22:15:14, 51520 is 5:15:20), or, with colons, each part is one field
// from the right ("5:20" is minutes and seconds, "22:15:14" as written). With no hour typed it keeps now's hour. A
// "." adds 1-3 digits of a second (".6" is 600 ms), and on a 12-hour clock an "a" or "p" makes it am or pm, else it
// keeps now's. False when it isn't a time.
static bool kit_clock_typed(const char *s, bool h24, const KitClock &now, KitClock *c)
{
    i32 field[3] = {}, digits[3] = {}, fields = 1, ms = 0, ms_digits = 0, ap = 0;
    bool frac = false;
    for (; *s; s++) {
        char ch = (char)tolower((u8)*s);
        if (ch >= '0' && ch <= '9') {
            if (frac) {
                if (ms_digits == 3) return false;
                ms = ms * 10 + (ch - '0');
                ms_digits++;
            } else if (digits[fields - 1] < 6) {
                field[fields - 1] = field[fields - 1] * 10 + (ch - '0');
                digits[fields - 1]++;
            } else return false;
        } else if (ch == ':' && !frac && fields < 3 && digits[fields - 1]) fields++;
        else if (ch == '.' && !frac) frac = true;
        else if (!h24 && (ch == 'a' || ch == 'p') && !ap) ap = ch;
        else if (!(ch == ' ' || (!h24 && ch == 'm' && ap))) return false;
    }
    if (!digits[fields - 1]) return false;
    i32 h = -1, m, sec; // h -1: no hour typed
    if (fields == 1) { // digits from the right
        i32 v = field[0];
        sec = v % 100, m = v / 100 % 100;
        if (digits[0] >= 5) h = v / 10000;
    } else {
        for (i32 i = 0; i < fields; i++)
            if (digits[i] > 2) return false;
        sec = field[fields - 1], m = field[fields - 2];
        if (fields == 3) h = field[0];
    }
    if (m > 59 || sec > 59) return false;
    bool pm = ap ? ap == 'p' : now.h >= 12;
    if (h < 0) h = h24 ? now.h : now.h % 12 + (pm ? 12 : 0);
    else if (h24) {
        if (h > 23) return false;
    } else {
        if (h < 1 || h > 12) return false;
        h = h % 12 + (pm ? 12 : 0);
    }
    for (; ms_digits && ms_digits < 3; ms_digits++) ms *= 10;
    *c = {h, m, sec, ms};
    return true;
}

// A soft drop shadow under the rounded rect [a, b]: rings just outside it, `size` px wide at the sides and fading
// out, reaching `size * below` px down and half as far up. Nothing is drawn inside the rect, so it may go before or
// after the shape, and a see-through shape isn't darkened. Popups use strength 1.6; the controls lift (kit_lift).
static void kit_shadow(ImDrawList *dl, ImVec2 a, ImVec2 b, f32 rounding, f32 strength = 1, f32 size = 7,
                       f32 below = 1.5f)
{
    i32 n = (i32)ceilf(kit_px(size));
    for (i32 i = 0; i < n; i++) {
        f32 e = i + 1.f, t = 1 - (f32)i / n;
        ImVec2 p(a.x - e + 0.5f, a.y - e * 0.5f + 0.5f), q(b.x + e - 0.5f, b.y + e * below - 0.5f);
        dl->AddRect(p, q, col32(0x000000, 0.16f * strength * t * t), rounding + e, 0, 1.5f);
    }
}

// A control raised off what's behind it: a shadow half the popups' strength, wider and further down than theirs.
// Drawn before the control's fill.
static void kit_lift(ImDrawList *dl, ImVec2 a, ImVec2 b, f32 rounding)
{
    kit_shadow(dl, a, b, rounding, 0.8f, 10, 2.2f);
}

// Every open popup and menu gets a shadow (kit_shadow) on what's under it. Once a frame, after the frame's windows
// and before ImGui::Render.
static void ui_popup_shadows()
{
    ImGuiContext &g = *GImGui;
    for (ImGuiWindow *w : g.Windows) {
        if (!w->Active || w->Hidden || !(w->Flags & ImGuiWindowFlags_Popup) || (w->Flags & ImGuiWindowFlags_Tooltip))
            continue;
        f32 m = kit_px(16);
        ImVec2 a = w->Pos, b(w->Pos.x + w->Size.x, w->Pos.y + w->Size.y);
        w->DrawList->PushClipRect(ImVec2(a.x - m, a.y - m), ImVec2(b.x + m, b.y + m * 2), false);
        kit_shadow(w->DrawList, a, b, w->WindowRounding, 1.6f);
        w->DrawList->PopClipRect();
    }
}

// A filter pill: a veil of white over what is behind it; active = white with black text. count is drawn after the
// label, dimmer. w 0 = fit. A chip that can't be picked stays in its place, fainter.
static bool kit_chip(const char *id_label, bool active, const char *count = 0, f32 w = 0, bool enabled = true)
{
    const char *end = ImGui::FindRenderedTextEnd(id_label);
    ImVec2 ls = ImGui::CalcTextSize(id_label, end);
    f32 gap = kit_px(8), padx = kit_px(14), h = ImGui::GetFrameHeight();
    ImVec2 cs = count ? ImGui::CalcTextSize(count) : ImVec2(0, 0);
    if (w <= 0) w = ls.x + (count ? gap + cs.x : 0) + 2 * padx;
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(!enabled);
    bool clicked = ImGui::InvisibleButton(id_label, ImVec2(w, h));
    uit_item(id_label);
    ImGui::EndDisabled();
    if (clicked) dev_click("chip", id_label, active ? "(was on)" : "");
    bool hot = enabled && ImGui::IsItemHovered();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, ImVec2(a.x + w, a.y + h), col32(COL_WHITE, active ? 1 : hot ? 0.14f : enabled ? 0.08f : 0.04f), h / 2);
    f32 y = floorf(a.y + (h - ls.y) / 2);
    dl->AddText(ImVec2(a.x + padx, y), col32(active ? COL_BG : enabled ? COL_TEXT : COL_DIM), id_label, end);
    if (count) dl->AddText(ImVec2(a.x + w - padx - cs.x, y), active ? col32(COL_BG, 0.55f) : col32(COL_DIM), count);
    return clicked;
}

// How wide kit_chip draws a chip of `label` (the text before any "##") with no count
static f32 kit_chip_w(const char *label) { return ImGui::CalcTextSize(label, 0, true).x + 2 * kit_px(14); }

// How wide kit_chip_row draws `labels`
static f32 kit_chip_row_w(const char *const *labels, i32 n)
{
    f32 w = 0;
    for (i32 i = 0; i < n; i++) w += kit_chip_w(labels[i]) + (i ? kit_px(6) : 0);
    return w;
}

// A row of chips from the cursor, kit_px(6) apart, under the ImGui id `id`: chip i is lit when bit i of `lit` is.
// `each`, when given, runs after each chip with it as the last item (for a hover). Returns the chip clicked, or -1.
static i32 kit_chip_row(const char *id, const char *const *labels, i32 n, u32 lit,
                        void (*each)(i32 i, void *ctx) = 0, void *ctx = 0)
{
    i32 hit = -1;
    ImGui::PushID(id);
    for (i32 i = 0; i < n; i++) {
        if (i) ImGui::SameLine(0, kit_px(6));
        ImGui::PushID(i);
        if (kit_chip(labels[i], (lit >> i) & 1)) hit = i;
        ImGui::PopID();
        if (each) each(i, ctx);
    }
    ImGui::PopID();
    return hit;
}

// An on/off switch. Returns true when flipped.
// A switch. Its knob is white, or `knob` (the recording switch's red while recording).
static bool kit_toggle(const char *id, bool *v, u32 knob = COL_WHITE)
{
    f32 h = kit_px(20), w = kit_px(36);
    ImVec2 a = ImGui::GetCursorScreenPos();
    f32 fh = ImGui::GetFrameHeight();
    a.y += (fh - h) / 2;
    ImGui::SetCursorScreenPos(ImVec2(a.x, a.y - (fh - h) / 2));
    bool clicked = ImGui::InvisibleButton(id, ImVec2(w, fh));
    uit_item(id);
    if (clicked) {
        *v = !*v;
        dev_click("switch", id, *v ? "on" : "off");
    }
    bool hot = ImGui::IsItemHovered();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, ImVec2(a.x + w, a.y + h), col32(*v ? (hot ? COL_ACCENT_HOVER : COL_ACCENT) : (hot ? 0x404040 : COL_OFF)), h / 2);
    f32 r = h / 2 - kit_px(3);
    dl->AddCircleFilled(ImVec2(*v ? a.x + w - h / 2 : a.x + h / 2, a.y + h / 2), r, col32(knob));
    return clicked;
}

// A search field with a magnifier inside it.
static bool kit_search(const char *id, char *buf, i32 cap, const char *hint, f32 w)
{
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(kit_px(36), ImGui::GetStyle().FramePadding.y));
    ImGui::SetNextItemWidth(w);
    bool changed = ImGui::InputTextWithHint(id, hint, buf, cap);
    uit_item(id);
    ImGui::PopStyleVar();
    f32 fh = ImGui::GetFrameHeight(); // the field's, so before the icon font (a taller one) is pushed
    ImGui::PushFont(g_font_icon);
    ImVec2 ts = ImGui::CalcTextSize(ICON_SEARCH);
    ImGui::GetWindowDrawList()->AddText(ImVec2(a.x + kit_px(12), floorf(a.y + (fh - ts.y) / 2)),
                                        col32(COL_DIM), ICON_SEARCH);
    ImGui::PopFont();
    return changed;
}

// A raised panel. Everything between begin and end is drawn inside it, padded.
static bool kit_card_begin(const char *id, ImVec2 size, f32 pad = 18)
{
    ImGui::PushStyleColor(ImGuiCol_ChildBg, rgb(COL_PANEL));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kit_px(pad), kit_px(pad)));
    bool open = ImGui::BeginChild(id, size, ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
    return open;
}
static void kit_card_end()
{
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

// A fade into `bg` at the edges of a scrolling area (a to b on screen) that says there's more: at the bottom while
// `below` px are still below, at the top while `above` px are above. Each comes in over its first KIT_FADE px of
// scroll, so neither pops in, and an area that doesn't scroll has none. Draws on the current window's draw list
// and adds no items, so clicks go through. On COL_BG the fade is into the window's ground itself, art and grain
// included (ui_ground_over); other grounds (popups, cards) are flat.
static void ui_ground_over(ImDrawList *dl, ImVec2 r0, ImVec2 r1, f32 a0, f32 a1);
static const f32 KIT_FADE = 44;
static void kit_scroll_fade(ImVec2 a, ImVec2 b, f32 above, f32 below, u32 bg = COL_BG)
{
    f32 h = fminf(kit_px(KIT_FADE), (b.y - a.y) / 3);
    if (h <= 0 || b.x <= a.x) return;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 top = fminf(1.f, above / h), bot = fminf(1.f, below / h);
    if (bg == COL_BG) {
        if (top > 0) ui_ground_over(dl, a, ImVec2(b.x, a.y + h), top, 0);
        if (bot > 0) ui_ground_over(dl, ImVec2(a.x, b.y - h), b, 0, bot);
        return;
    }
    ImU32 clear = col32(bg, 0);
    if (top > 0) {
        ImU32 c = col32(bg, top);
        dl->AddRectFilledMultiColor(a, ImVec2(b.x, a.y + h), c, c, clear, clear);
    }
    if (bot > 0) {
        ImU32 c = col32(bg, bot);
        dl->AddRectFilledMultiColor(ImVec2(a.x, b.y - h), b, clear, clear, c, c);
    }
}

// The same for the current window from its own scroll, across its clip rect (inside its padding, off its
// scrollbar). Called just before EndChild, EndPopup or EndCombo, with the ground the window's items sit on.
static void kit_scroll_fade_window(u32 bg = COL_BG)
{
    f32 most = ImGui::GetScrollMaxY(), y = ImGui::GetScrollY();
    if (most <= 0) return;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    kit_scroll_fade(dl->GetClipRectMin(), dl->GetClipRectMax(), y, most - y, bg);
}

// Text helpers
static void kit_heading(const char *text) // a card or section title
{
    ImGui::PushFont(g_font_big);
    ImGui::TextUnformatted(text);
    ImGui::PopFont();
}
static void kit_label(const char *text) // a small dim caption above a group: "SOUND", "SELECTION"
{
    ImGui::PushFont(g_font_small);
    ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_FAINT));
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}
static void kit_dim(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_DIM));
    ImGui::TextUnformatted(buf);
    ImGui::PopStyleColor();
}

// The wheel over the control just drawn steps its choice (of `count`, skipping the `disabled` bits, stopping at
// the ends). It takes the wheel while the mouse is there, so the page behind doesn't scroll as well.
static bool kit_wheel_step(i32 *index, i32 count, u32 disabled = 0)
{
    if (!ImGui::IsItemHovered()) return false;
    ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
    f32 wheel = ImGui::GetIO().MouseWheel;
    if (wheel == 0 || ImGui::IsPopupOpen((const char *)0, ImGuiPopupFlags_AnyPopupId)) return false;
    i32 dir = wheel < 0 ? 1 : -1, i = *index + dir;
    while (i >= 0 && i < count && ((disabled >> i) & 1)) i += dir;
    if (i < 0 || i >= count) return false;
    *index = i;
    return true;
}

// A row that slides sideways (KitStrip). It glides to where it's sent, easing out over 380 ms from where it is
// then, so a new target mid-glide sets off again from there. The glide runs on the clock, not on frame times, so a
// first frame after the window slept doesn't jump.
static void kit_strip_go(KitStrip &s, f32 to, f32 max)
{
    to = ImClamp(to, 0.f, max);
    if (to == s.to) return;
    s.from = s.pos;
    s.to = to;
    s.from_us = now_us();
    ui_wake();
}

// Shift + wheel, or a sideways wheel (a tilt wheel, a touchpad swipe), over the strip slides it `notch` a click.
// The plain wheel is left to the page.
static void kit_strip_wheel(KitStrip &s, bool over, f32 notch, f32 max)
{
    ImGuiIO &io = ImGui::GetIO();
    f32 side = io.MouseWheelH + (io.KeyShift ? io.MouseWheel : 0);
    if (over && max > 0 && side != 0) kit_strip_go(s, s.to - side * notch, max);
}

// Moves the strip along its glide, for this frame. max is how far it can slide.
static void kit_strip_glide(KitStrip &s, f32 max)
{
    s.to = ImClamp(s.to, 0.f, max);
    if (s.pos != s.to) {
        f32 t = (f32)(now_us() - s.from_us) / 380000.f;
        if (t >= 1) s.pos = s.to;
        else {
            f32 u = 1 - ImMax(t, 0.f);
            s.pos = s.from + (s.to - s.from) * (1 - u * u * u);
            ui_wake();
        }
    }
    s.pos = ImClamp(s.pos, 0.f, max);
}

// The height kept under a strip for its bar, whether or not the bar shows.
static f32 kit_strip_bar_h() { return kit_px(12); }

// The strip's bar, `w` wide at `at`, when it slides at all (max > 0): a thin thumb like the grid's. Drag the thumb,
// or click the track to go there.
static void kit_strip_bar(const char *id, KitStrip &s, ImVec2 at, f32 w, f32 max)
{
    if (max <= 0 || w <= 0) return;
    ImGuiIO &io = ImGui::GetIO();
    f32 h = kit_strip_bar_h(), thumb = ImMax(floorf(w * w / (w + max)), kit_px(36)), travel = w - thumb;
    f32 tx = at.x + (s.pos / max) * travel;
    static f32 grab; // where in the thumb the drag took hold
    ImGui::SetCursorScreenPos(at);
    ImGui::InvisibleButton(id, ImVec2(w, h));
    bool hot = ImGui::IsItemHovered(), held = ImGui::IsItemActive();
    if (ImGui::IsItemActivated()) grab = io.MousePos.x >= tx && io.MousePos.x <= tx + thumb ? io.MousePos.x - tx : thumb / 2;
    if (held && travel > 0) {
        s.pos = s.to = s.from = ImClamp((io.MousePos.x - grab - at.x) / travel * max, 0.f, max);
        tx = at.x + (s.pos / max) * travel;
    }
    f32 ty = floorf(at.y + (h - kit_px(6)) / 2);
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(tx, ty), ImVec2(tx + thumb, ty + kit_px(6)),
                                              col32(held ? COL_DIM : hot ? COL_FAINT : COL_HOVER), kit_px(3));
}

static void kit_align_right(f32 w)
{
    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - w);
}

// A slider's value `v` moved onto the first tick (`mark`, then `snaps`) within `reach` of it, if any
static f32 kit_slider_snap(f32 v, f32 reach, f32 lo, f32 hi, f32 mark, const f32 *snaps, i32 snap_count)
{
    for (i32 i = -1; i < snap_count; i++) {
        f32 t = i < 0 ? mark : snaps[i];
        if (t >= lo && t <= hi && fabsf(v - t) <= reach) return t;
    }
    return v;
}

// A flat slider: a thin track filled up to the value and a knob, both a little bigger under the mouse. `mark` puts a
// tick on the track (100% on a volume); below `lo` there's none. `snaps` are more ticks. A drag that comes within a
// few pixels of a tick lands on it. Returns true when the value changed.
static bool kit_slider(const char *id, f32 *v, f32 lo, f32 hi, f32 w, f32 h, f32 mark = -1e9f, bool enabled = true,
                       u32 fill = COL_ACCENT, const f32 *snaps = 0, i32 snap_count = 0)
{
    ImVec2 a = ImGui::GetCursorScreenPos();
    if (!enabled) ImGui::BeginDisabled();
    ImGui::InvisibleButton(id, ImVec2(w, h));
    if (!enabled) ImGui::EndDisabled();
    bool held = enabled && ImGui::IsItemActive(), hot = enabled && (ImGui::IsItemHovered() || held);
    f32 pad = kit_px(7); // the knob stays inside the item
    f32 x0 = a.x + pad, x1 = a.x + w - pad;
    bool changed = false;
    if (held && x1 > x0) {
        f32 u = (ImGui::GetIO().MousePos.x - x0) / (x1 - x0);
        u = u < 0 ? 0 : u > 1 ? 1 : u;
        f32 reach = kit_px(6) / (x1 - x0) * (hi - lo);
        f32 nv = kit_slider_snap(lo + u * (hi - lo), reach, lo, hi, mark, snaps, snap_count);
        if (nv != *v) {
            *v = nv;
            changed = true;
        }
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 cy = floorf(a.y + h / 2), th = kit_px(hot ? 5.f : 4.f);
    f32 u = hi > lo ? (*v - lo) / (hi - lo) : 0;
    u = u < 0 ? 0 : u > 1 ? 1 : u;
    f32 kx = x0 + u * (x1 - x0);
    dl->AddRectFilled(ImVec2(x0, cy - th / 2), ImVec2(x1, cy + th / 2), col32(COL_HOVER), th);
    for (i32 i = -1; i < snap_count; i++) {
        f32 t = i < 0 ? mark : snaps[i];
        if (t < lo || t > hi) continue;
        f32 mx = floorf(x0 + (t - lo) / (hi - lo) * (x1 - x0));
        dl->AddRectFilled(ImVec2(mx - kit_px(1), cy - kit_px(6)), ImVec2(mx + kit_px(1), cy + kit_px(6)),
                          col32(COL_FAINT));
    }
    dl->AddRectFilled(ImVec2(x0, cy - th / 2), ImVec2(kx, cy + th / 2), col32(enabled ? fill : COL_FAINT), th);
    dl->AddCircleFilled(ImVec2(kx, cy), kit_px(hot ? 7.f : 6.f), col32(enabled ? 0xffffff : COL_FAINT));
    return changed;
}

// Page controls of a fixed width: "<  3 / 13  >". kit_pager_w() is how wide they are.
static f32 kit_pager_w() { return 2 * ImGui::GetFrameHeight() + kit_px(76); }

static void kit_pager(const char *id, i32 *page, i32 pages)
{
    if (pages < 1) pages = 1;
    if (*page >= pages) *page = pages - 1;
    if (*page < 0) *page = 0;
    f32 fh = ImGui::GetFrameHeight(), tw = kit_px(76);
    ImGui::PushID(id);
    kit_next_tip("Previous page");
    if (kit_icon_button(ICON_LEFT, "##prev", KIT_GHOST, *page > 0)) (*page)--;
    ImGui::SameLine(0, 0);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(tw, fh));
    char t[32];
    snprintf(t, sizeof t, "%d / %d", *page + 1, pages);
    ImVec2 ts = ImGui::CalcTextSize(t);
    ImGui::GetWindowDrawList()->AddText(ImVec2(floorf(p.x + (tw - ts.x) / 2), floorf(p.y + (fh - ts.y) / 2)),
                                        col32(COL_DIM), t);
    ImGui::SameLine(0, 0);
    kit_next_tip("Next page");
    if (kit_icon_button(ICON_RIGHT, "##next", KIT_GHOST, *page + 1 < pages)) (*page)++;
    ImGui::PopID();
}

// A section's caption in a popup menu, `w` wide: small, dim, in capitals ("SHARE SIZE").
static void kit_menu_caption(const char *text, f32 w = 0)
{
    if (w <= 0) w = kit_px(216);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::PushFont(g_font_small);
    f32 h = ImGui::GetFontSize() + kit_px(8);
    ImGui::GetWindowDrawList()->AddText(ImVec2(a.x + kit_px(10), floorf(a.y + kit_px(5))), col32(COL_DIM), text);
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(w, h));
}

// A row in a popup menu: an icon and a label, a fixed width. Closes the menu when clicked.
static bool kit_menu_item(const char *icon, const char *label, bool danger = false, f32 w = 0)
{
    f32 h = kit_px(28);
    if (w <= 0) w = kit_px(216);
    ImVec2 a = ImGui::GetCursorScreenPos();
    char id[64];
    snprintf(id, sizeof id, "##%s", label);
    bool clicked = ImGui::Selectable(id, false, 0, ImVec2(w, h));
    uit_target(label, a, ImVec2(a.x + w, a.y + h));
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + kit_px(2)); // rows 2 apart
    if (clicked) dev_click("menu", label);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    u32 ink = danger ? 0xff8a92 : COL_TEXT;
    ImGui::PushFont(g_font_icon);
    ImVec2 is = ImGui::CalcTextSize(icon);
    dl->AddText(ImVec2(a.x + kit_px(10), floorf(a.y + (h - is.y) / 2)), col32(danger ? ink : COL_DIM), icon);
    ImGui::PopFont();
    ImVec2 ts = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2(a.x + kit_px(36), floorf(a.y + (h - ts.y) / 2)), col32(ink), label);
    return clicked;
}

// A thin line between a popup menu's groups of rows, `w` wide
static void kit_menu_separator(f32 w = 0)
{
    if (w <= 0) w = kit_px(216);
    ImVec2 a = ImGui::GetCursorScreenPos();
    f32 y = floorf(a.y + kit_px(3));
    ImGui::GetWindowDrawList()->AddLine(ImVec2(a.x + kit_px(6), y), ImVec2(a.x + w - kit_px(6), y), col32(COL_HOVER),
                                        1);
    ImGui::Dummy(ImVec2(w, kit_px(4)));
}

// A two-sided switch (Clips / Sessions, Games / Folders): one button, w by h, that a click anywhere flips. The lit
// half shows which side is on; under the mouse the whole track lightens. True when clicked.
static bool kit_switch(const char *id, const char *const *labels, f32 w, f32 h, bool second, u32 track, u32 track_hot,
                       u32 lit)
{
    ImVec2 a = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h)) && !kit_closed_here(ImGui::GetItemID());
    uit_item(id);
    if (clicked) dev_click("switch", labels[second ? 0 : 1]);
    bool hot = ImGui::IsItemHovered();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 round = ImGui::GetStyle().FrameRounding, in = kit_px(3);
    kit_lift(dl, a, ImVec2(a.x + w, a.y + h), round);
    dl->AddRectFilled(a, ImVec2(a.x + w, a.y + h), col32(hot ? track_hot : track), round);
    for (i32 s = 0; s < 2; s++) {
        ImVec2 p(a.x + floorf(s * w / 2), a.y), q(a.x + floorf((s + 1) * w / 2), a.y + h);
        bool on = (s == 1) == second;
        if (on)
            dl->AddRectFilled(ImVec2(p.x + in, p.y + in), ImVec2(q.x - in, q.y - in), col32(lit),
                              ImMax(round - in, 0.0f));
        ImFont *font = on ? g_font_bold : g_font;
        ImVec2 ts = font->CalcTextSizeA(font->FontSize, FLT_MAX, 0, labels[s]);
        dl->AddText(font, font->FontSize, ImVec2(floorf((p.x + q.x - ts.x) / 2), floorf(a.y + (h - ts.y) / 2)),
                    col32(on || hot ? COL_TEXT : COL_DIM), labels[s]);
    }
    return clicked;
}

// Popup and dialog looks: roomy, rounded, no title bar.
static void kit_popup_style_push(f32 pad)
{
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(kit_px(pad), kit_px(pad)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(kit_px(8), pad < 10 ? kit_px(2) : kit_px(10)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, kit_px(10));
}

static void kit_popup_style_pop() { ImGui::PopStyleVar(3); }

// A menu row that opens a submenu beside it, Windows style: kit_menu_item's look with a chevron on the right. The
// submenu opens when the row is hovered or clicked, and closes when another row of the menu is. True while it's
// open: draw the submenu (in the popup look, padded `pad`), then kit_submenu_end. ImGui's BeginMenu does the opening
// and closing; its row is a line of text, made as tall as kit_menu_item's by the item spacing around it.
static ImVec2 g_kit_submenu_next; // where the menu's next row goes, set by kit_submenu_begin

static bool kit_submenu_begin(const char *icon, const char *label, f32 pad = 8, f32 w = 0)
{
    f32 h = kit_px(28);
    if (w <= 0) w = kit_px(216);
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImGuiStyle &st = ImGui::GetStyle();
    f32 gap = st.ItemSpacing.y, sp = h + gap - ImGui::GetFontSize();
    ImGui::SetCursorScreenPos(ImVec2(a.x, a.y - floorf(gap / 2) + floorf(sp / 2)));
    char id[64];
    snprintf(id, sizeof id, "##%s", label);
    kit_popup_style_push(pad); // the submenu's look
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(st.ItemSpacing.x, sp));
    ImGui::PushStyleColor(ImGuiCol_Text, 0); // BeginMenu's own arrow: the chevron below is drawn instead
    bool open = ImGui::BeginMenu(id);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (!open) kit_popup_style_pop();
    ImGui::PushFont(g_font_icon);
    ImVec2 is = ImGui::CalcTextSize(icon), cs = ImGui::CalcTextSize(ICON_RIGHT);
    dl->AddText(ImVec2(a.x + kit_px(10), floorf(a.y + (h - is.y) / 2)), col32(COL_DIM), icon);
    dl->AddText(ImVec2(a.x + w - kit_px(10) - cs.x, floorf(a.y + (h - cs.y) / 2)), col32(COL_DIM), ICON_RIGHT);
    ImGui::PopFont();
    ImVec2 ts = ImGui::CalcTextSize(label);
    dl->AddText(ImVec2(a.x + kit_px(36), floorf(a.y + (h - ts.y) / 2)), col32(COL_TEXT), label);
    g_kit_submenu_next = ImVec2(a.x, a.y + h + kit_px(2));
    if (!open) ImGui::SetCursorScreenPos(g_kit_submenu_next);
    return open;
}

static void kit_submenu_end()
{
    ImGui::EndMenu();
    kit_popup_style_pop();
    ImGui::SetCursorScreenPos(g_kit_submenu_next);
}

// Dialogs: kit_dialog_begin/end around the body, a pair of buttons (Cancel, the action), a tick box, and
// kit_confirm, the confirm dialogs' layout.
#define KIT_CANCEL ICON_CLOSE "  Cancel"

// A modal popup in the popup look (kit_popup_style_push with `pad`): no title bar, not moved or resized by the
// mouse, plus `flags`. True when it's open; end it with ImGui::EndPopup.
static bool kit_modal_begin(const char *id, f32 pad, ImGuiWindowFlags flags = 0)
{
    kit_popup_style_push(pad);
    bool open = ImGui::BeginPopupModal(id, 0, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                                  ImGuiWindowFlags_NoTitleBar | flags);
    kit_popup_style_pop();
    return open;
}

// A big modal sheet (What's new, Help, the privacy policy): w by h in the middle of the work area, padded pad_x by
// pad_y, rounded, no title bar; *open goes false when it's closed. ImGui::EndPopup ends it when it's open, and
// kit_sheet_end after, either way.
static bool kit_sheet_begin(const char *id, f32 w, f32 h, f32 pad_x, f32 pad_y, bool *open)
{
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x / 2, vp->WorkPos.y + vp->WorkSize.y / 2),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, h));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad_x, pad_y));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, kit_px(14));
    return ImGui::BeginPopupModal(id, open, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                                ImGuiWindowFlags_NoMove);
}
static void kit_sheet_end() { ImGui::PopStyleVar(2); }

static bool kit_dialog_begin(const char *id)
{
    bool open = kit_modal_begin(id, 22, ImGuiWindowFlags_AlwaysAutoResize);
    if (open) ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(kit_px(8), kit_px(6)));
    return open;
}

static void kit_dialog_end()
{
    ImGui::PopStyleVar();
    ImGui::EndPopup();
}

// One of the pair: a filled button, both the same size.
static bool kit_dialog_button(const char *label, u32 fill, u32 hover, u32 ink, f32 w)
{
    ImGui::PushStyleColor(ImGuiCol_Button, rgb(fill));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, rgb(hover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, rgb(hover, 0.8f));
    ImGui::PushStyleColor(ImGuiCol_Text, rgb(ink));
    bool hit = ImGui::Button(label, ImVec2(w, kit_px(34)));
    uit_item(label);
    ImGui::PopStyleColor(4);
    if (hit) dev_click("button", label);
    return hit;
}

// The width of each of the pair: the longer label and some room either side.
static f32 kit_dialog_button_w(const char *action, const char *cancel = KIT_CANCEL)
{
    return ImMax(ImGui::CalcTextSize(cancel).x, ImGui::CalcTextSize(action).x) + kit_px(32);
}

// The pair, `cancel` (Cancel) then the action, ending at the right edge `right` (screen x) on the current line: the
// action red for KIT_DANGER and the accent otherwise. 1 = the action, -1 = Cancel.
static i32 kit_dialog_pair(const char *action, KitKind kind, f32 right, const char *cancel = KIT_CANCEL)
{
    f32 bw = kit_dialog_button_w(action, cancel), gap = kit_px(8);
    ImGui::SetCursorScreenPos(ImVec2(right - 2 * bw - gap, ImGui::GetCursorScreenPos().y));
    i32 r = 0;
    if (kit_dialog_button(cancel, COL_HOVER, 0x383838, COL_TEXT, bw)) r = -1;
    ImGui::SameLine(0, gap);
    bool red = kind == KIT_DANGER;
    if (kit_dialog_button(action, red ? COL_RED : COL_WHITE, red ? 0xf45d67 : 0xe6e6e6, red ? 0xffffff : COL_BG, bw))
        r = 1;
    return r;
}

// The pair at the bottom right of a dialog with a set width (an app's name in Options).
static i32 kit_dialog_buttons(const char *action, KitKind kind)
{
    ImGui::Dummy(ImVec2(1, kit_px(4)));
    return kit_dialog_pair(action, kind, ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x);
}

static f32 kit_dialog_check_w(const char *label) { return kit_px(20 + 10) + ImGui::CalcTextSize(label).x; }

static bool kit_dialog_check(const char *label, bool *v, bool enabled);

// A confirm dialog's body (between kit_dialog_begin and kit_dialog_end): `title`, `name` under it, an optional
// dim `note`, then the row: the box `check` (when given, ticked in *ticked, greyed unless check_on) and the pair,
// with `cancel` on the left one.
static i32 kit_confirm(const char *title, const char *name, const char *note, const char *check, bool *ticked,
                       bool check_on, const char *action, KitKind kind, const char *cancel = KIT_CANCEL)
{
    f32 bw = kit_dialog_button_w(action, cancel), gap = kit_px(8);
    f32 row_w = (check ? kit_dialog_check_w(check) + kit_px(40) : 0) + 2 * bw + gap;
    f32 title_w = g_font_title->CalcTextSizeA(g_font_title->FontSize, FLT_MAX, 0, title).x;
    f32 name_w = ImMin(ImGui::CalcTextSize(name).x, kit_px(480));
    f32 w = ImMax(ImMax(row_w, title_w), ImMax(name_w, kit_px(300)));
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImGui::PushFont(g_font_title);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    ImVec2 n = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, ImGui::GetTextLineHeight()));
    text_clipped(dl, n, w, col32(COL_DIM), name);
    if (note) {
        ImGui::PushTextWrapPos(a.x - ImGui::GetWindowPos().x + w);
        kit_dim("%s", note);
        ImGui::PopTextWrapPos();
    }
    ImGui::Dummy(ImVec2(1, kit_px(12)));
    f32 bh = kit_px(34), y = ImGui::GetCursorScreenPos().y;
    if (check) {
        ImGui::SetCursorScreenPos(ImVec2(a.x, floorf(y + (bh - ImMax(kit_px(20), ImGui::GetTextLineHeight())) / 2)));
        kit_dialog_check(check, ticked, check_on);
        ImGui::SetCursorScreenPos(ImVec2(a.x, y));
    }
    return kit_dialog_pair(action, kind, a.x + w, cancel);
}

// A tick box with its label, from the left edge: a ringed box, filled with a tick when on.
static bool kit_dialog_check(const char *label, bool *v, bool enabled)
{
    f32 box = kit_px(20), h = ImMax(box, ImGui::GetTextLineHeight()), gap = kit_px(10);
    ImVec2 a = ImGui::GetCursorScreenPos();
    if (!enabled) ImGui::BeginDisabled();
    bool hit = ImGui::InvisibleButton(label, ImVec2(box + gap + ImGui::CalcTextSize(label).x, h)) && enabled;
    uit_item(label);
    if (!enabled) ImGui::EndDisabled();
    bool hot = enabled && ImGui::IsItemHovered();
    if (hit) {
        *v = !*v;
        dev_click("check", label);
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 b0(a.x, floorf(a.y + (h - box) / 2)), b1(b0.x + box, b0.y + box);
    if (*v && enabled) {
        dl->AddRectFilled(b0, b1, col32(hot ? COL_ACCENT_HOVER : COL_ACCENT), kit_px(4));
        ImGui::PushFont(g_font_icon);
        ImVec2 cs = ImGui::CalcTextSize(ICON_CHECK);
        f32 s = box * 0.8f / ImMax(cs.x, cs.y);
        ImGui::PopFont();
        ImVec2 at(floorf(b0.x + (box - cs.x * s) / 2), floorf(b0.y + (box - cs.y * s) / 2));
        dl->AddText(g_font_icon, g_font_icon->FontSize * s, at, col32(COL_ACCENT_INK), ICON_CHECK);
    } else {
        dl->AddRectFilled(b0, b1, col32(COL_BG), kit_px(4));
        dl->AddRect(b0, b1, col32(!enabled ? COL_LINE : hot ? COL_DIM : COL_FAINT), kit_px(4), 0, kit_px(1.5f));
    }
    dl->AddText(ImVec2(b0.x + box + gap, floorf(a.y + (h - ImGui::GetTextLineHeight()) / 2)),
                col32(enabled ? COL_TEXT : COL_FAINT), label);
    return hit;
}

// A texture from BGRA pixels, for ImGui to draw (thumbnails, app icons, timeline frames).
static ID3D11ShaderResourceView *gpu_texture(const u32 *pixels, i32 w, i32 h)
{
    FRAME_PART("texture upload");
    if (!g_gpu.device) return 0;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = (UINT)w;
    d.Height = (UINT)h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data = {pixels, (UINT)w * 4, 0};
    ID3D11Texture2D *tex = 0;
    ID3D11ShaderResourceView *srv = 0;
    HRESULT hr = g_gpu.device->CreateTexture2D(&d, &data, &tex);
    if (FAILED(hr)) {
        log_line("gpu: a %dx%d texture failed (0x%08x)", w, h, (u32)hr);
        return 0;
    }
    g_gpu.device->CreateShaderResourceView(tex, 0, &srv);
    tex->Release(); // the view keeps it
    return srv;
}

// A BGRA texture to fill again and again (UpdateSubresource), and its view. False, with both 0, if either can't be
// made.
static bool gpu_texture_bgra(i32 w, i32 h, ID3D11Texture2D **tex, ID3D11ShaderResourceView **srv)
{
    *tex = 0;
    *srv = 0;
    if (!g_gpu.device) return false;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = (UINT)w;
    d.Height = (UINT)h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_gpu.device->CreateTexture2D(&d, 0, tex))) return false;
    if (FAILED(g_gpu.device->CreateShaderResourceView(*tex, 0, srv))) {
        (*tex)->Release();
        *tex = 0;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Screens, each in its own file. They can use everything above (theme colours, fonts, ui_wake, the kit).

#include "appicons.cpp"
#include "editors.cpp"
#include "sessions.cpp"
#include "play.cpp"
#include "player.cpp"
#include "clipfile.cpp"
#include "recycle.cpp"
#include "library.cpp"
#include "wave.cpp"
#include "workarea.cpp"
#include "editor.cpp"
#include "evicons.cpp"
#include "timeline.cpp"
#include "oldlinks.cpp"
#include "oldbuf.cpp"
#include "streamdeck.cpp"
static bool update_status(char *ver, i32 cap); // update.cpp
static bool update_apply(bool start_new);       // update.cpp
#include "options.cpp"
#include "rawui.cpp"
#include "setup.cpp"
#include "livestate.cpp"

struct HelpRow { const char *keys, *what; };
struct HelpSection { const char *title; const HelpRow *rows; i32 count; };

// Does text contain q, ignoring case? An empty q is in everything.
static bool help_has(const char *text, const char *q)
{
    if (!*q) return true;
    for (; *text; text++) {
        i32 i = 0;
        while (q[i] && tolower((unsigned char)text[i]) == tolower((unsigned char)q[i])) i++;
        if (!q[i]) return true;
    }
    return false;
}

// Does a row (or its section) match the Help search?
static bool help_row_shown(const char *title, const HelpRow &r, const char *q)
{
    return help_has(title, q) || help_has(r.keys, q) || help_has(r.what, q);
}

// One group of the Help window, in a column w wide, with only the rows matching the search find (none: nothing drawn).
// A row's keys are written with markup: [Ctrl] is drawn as a key cap (lit while held), `Rekodr open` as a command,
// and anything else (mouse actions, "+", " / ") as plain text.
static void help_section(const char *title, const HelpRow *rows, i32 count, f32 w, const char *find)
{
    i32 shown = 0;
    for (i32 i = 0; i < count; i++) shown += help_row_shown(title, rows[i], find);
    if (!shown) return;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 keys_w = kit_px(168), gap = kit_px(8);
    kit_label(title);
    ImGui::Dummy(ImVec2(0, kit_px(2)));
    for (i32 i = 0; i < count; i++) {
        if (!help_row_shown(title, rows[i], find)) continue;
        ImVec2 a = ImGui::GetCursorScreenPos();
        ImGui::PushFont(g_font_small);
        f32 sh = ImGui::GetTextLineHeight(), cap_h = sh + kit_px(6);
        f32 x = a.x, y = a.y;
        for (const char *p = rows[i].keys; *p;) {
            char close = *p == '[' ? ']' : *p == '`' ? '`' : 0;
            const char *end = close ? strchr(p + 1, close) : 0;
            if (end) {
                // A key cap (raised) or a command (flat, darker)
                ImVec2 ts = ImGui::CalcTextSize(p + 1, end);
                f32 cw = ts.x + kit_px(14);
                if (cw < cap_h) cw = cap_h;
                if (close == ']') {
                    cw = kit_keycap(dl, x, y, p + 1, end);
                } else {
                    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + cw, y + cap_h), col32(COL_BG), kit_px(5));
                    dl->AddText(ImVec2(floorf(x + kit_px(7)), floorf(y + (cap_h - sh) / 2)), col32(0xc8c8c8), p + 1, end);
                }
                x += cw + kit_px(3);
                p = end + 1;
            } else {
                // Plain text up to the next cap or command
                const char *q = p + 1;
                while (*q && *q != '[' && *q != '`') q++;
                ImGui::PushFont(g_font);
                f32 fs = ImGui::GetTextLineHeight();
                dl->AddText(ImVec2(x, floorf(y + (cap_h - fs) / 2)), col32(COL_DIM), p, q);
                x += ImGui::CalcTextSize(p, q).x + kit_px(3);
                ImGui::PopFont();
                p = q;
            }
        }
        ImGui::PopFont();
        ImGui::SetCursorScreenPos(ImVec2(a.x + keys_w + gap, floorf(a.y + (cap_h - ImGui::GetTextLineHeight()) / 2)));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w - keys_w - gap);
        ImGui::TextUnformatted(rows[i].what);
        ImGui::PopTextWrapPos();
        f32 bottom = ImGui::GetCursorScreenPos().y;
        if (bottom < a.y + cap_h + kit_px(8)) bottom = a.y + cap_h + kit_px(8);
        ImGui::SetCursorScreenPos(ImVec2(a.x, bottom));
    }
    ImGui::Dummy(ImVec2(w, kit_px(12)));
}

// ---------------------------------------------------------------------------------------------------------------
// What's new: the release notes (whatsnew.txt, built in as RCDATA 70).

// Compares versions "a.b.c" part by part as numbers ("0.10" is after "0.9"): <0, 0 or >0.
static i32 version_cmp(const char *a, const char *b)
{
    while (*a || *b) {
        i32 x = atoi(a), y = atoi(b);
        if (x != y) return x < y ? -1 : 1;
        a += strcspn(a, ".");
        b += strcspn(b, ".");
        if (*a) a++;
        if (*b) b++;
    }
    return 0;
}

struct NewsLine { char ver[16]; const char *text; i32 len; };

// The notes text s (n bytes) as lines, for the versions after `after` ("" = all), in the file's order. Each line
// points into s. Returns the count.
static i32 news_parse(const char *s, i32 n, const char *after, NewsLine *out, i32 max)
{
    char ver[16] = "";
    bool take = false;
    i32 count = 0;
    for (const char *end = s + n, *e; s < end; s = e + 1) {
        e = s;
        while (e < end && *e != '\n') e++;
        const char *t = e;
        while (t > s && (t[-1] == '\r' || t[-1] == ' ')) t--;
        if (s == t) continue;
        if (*s == '#') {
            const char *v = s + 1;
            while (v < t && *v == ' ') v++;
            i32 l = (i32)(t - v) < 15 ? (i32)(t - v) : 15;
            memcpy(ver, v, l);
            ver[l] = 0;
            take = !*after || version_cmp(ver, after) > 0;
        } else if (take && count < max) {
            str_set(out[count].ver, ver);
            out[count].text = s;
            out[count++].len = (i32)(t - s);
        }
    }
    return count;
}

// The built-in notes' lines after `after`.
static i32 news_lines(const char *after, NewsLine *out, i32 max)
{
    i32 size;
    const char *s = (const char *)ui_font_resource(70, &size);
    return s ? news_parse(s, size, after, out, max) : 0;
}

// Has this version notes the player hasn't seen? Then the top bar offers them.
static bool news_unseen()
{
    static i32 known = -1; // seen_version only changes to this version, so once false stays false
    if (known) {
        NewsLine l[1];
        known = version_cmp(REKODR_VERSION, g_app.config.seen_version) > 0 && news_lines(g_app.config.seen_version, l, 1);
    }
    return known;
}

// The notes, newest version first, under a small label per version. Closing it marks this version seen.
static void news_window()
{
    if (g_app.ui.news_open) ImGui::OpenPopup("What's new");
    static NewsLine lines[256];
    static i32 count;
    // The window fits its lines, measured the frame before (the first frame is drawn see-through to measure them), up
    // to a height past which they scroll.
    static f32 rows_h;
    if (g_app.ui.news_open) {
        count = news_lines(g_app.ui.news_since ? g_app.config.seen_version : "", lines, COUNT(lines));
        rows_h = 0;
    }
    g_app.ui.news_open = false;

    const ImGuiViewport *vp = ImGui::GetMainViewport();
    f32 pad = kit_px(28), margin = kit_px(24), head_h = kit_px(46), pad_y = kit_px(24);
    f32 max_h = fminf(vp->WorkSize.y - 2 * margin, kit_px(620));
    f32 win_w = fminf(kit_px(560), vp->WorkSize.x - 2 * margin);
    f32 win_h = rows_h > 0 ? fminf(max_h, 2 * pad_y + head_h + rows_h) : max_h;
    bool measuring = rows_h <= 0;
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, measuring ? 0.0f : ImGui::GetStyle().Alpha);
    bool open = true;
    if (kit_sheet_begin("What's new", win_w, win_h, pad, pad_y, &open)) {
        ImVec2 top = ImGui::GetCursorScreenPos();
        f32 inner_w = win_w - 2 * pad, fh = ImGui::GetFrameHeight();
        kit_heading("What's new");
        ImGui::SetCursorScreenPos(ImVec2(top.x + inner_w - fh + kit_px(8), top.y - kit_px(6)));
        kit_next_tip("Close", "Esc");
        if (kit_icon_button(ICON_CLOSE, "##news_close")) open = false;
        ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + head_h));

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##news_rows", ImVec2(inner_w + pad - kit_px(6), 0), ImGuiChildFlags_None);
        ImGui::PopStyleVar();
        ImDrawList *dl = ImGui::GetWindowDrawList();
        f32 dot_w = kit_px(18);
        for (i32 i = 0; i < count; i++) {
            if (!i || strcmp(lines[i].ver, lines[i - 1].ver)) {
                if (i) ImGui::Dummy(ImVec2(0, kit_px(12)));
                char label[32];
                snprintf(label, sizeof label, APP_NAME " %s", lines[i].ver);
                kit_label(label);
                ImGui::Dummy(ImVec2(0, kit_px(2)));
            }
            ImVec2 a = ImGui::GetCursorScreenPos();
            f32 lh = ImGui::GetTextLineHeight();
            dl->AddCircleFilled(ImVec2(a.x + kit_px(4), a.y + lh / 2), kit_px(2.5f), col32(COL_ACCENT));
            ImGui::SetCursorScreenPos(ImVec2(a.x + dot_w, a.y));
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner_w - dot_w);
            ImGui::TextUnformatted(lines[i].text, lines[i].text + lines[i].len);
            ImGui::PopTextWrapPos();
            ImGui::SetCursorScreenPos(ImVec2(a.x, ImGui::GetCursorScreenPos().y + kit_px(6)));
        }
        if (!count) kit_dim("Nothing new in this version");
        rows_h = fmaxf(ImGui::GetCursorPosY(), 1.0f);
        kit_scroll_fade_window(COL_PANEL2);
        ImGui::EndChild();
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) open = false;
        if (!open) {
            ImGui::CloseCurrentPopup();
            if (strcmp(g_app.config.seen_version, REKODR_VERSION)) {
                str_set(g_app.config.seen_version, REKODR_VERSION);
                config_save(g_app.config, g_app.paths);
            }
        }
        ImGui::EndPopup();
    }
    kit_sheet_end();
    ImGui::PopStyleVar();
}

// The privacy policy: PRIVACY.md, built in as RCDATA 71, in a window whose text scrolls. "# " is the title (the
// window's heading), "## " a heading, "- " a point; any other line is a paragraph.
static void privacy_window()
{
    if (g_app.ui.privacy_open) ImGui::OpenPopup("Privacy policy");
    g_app.ui.privacy_open = false;
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    f32 pad = kit_px(28), margin = kit_px(24), head_h = kit_px(46), pad_y = kit_px(24);
    f32 win_w = fminf(kit_px(620), vp->WorkSize.x - 2 * margin), win_h = fminf(vp->WorkSize.y - 2 * margin, kit_px(680));
    bool open = true;
    if (kit_sheet_begin("Privacy policy", win_w, win_h, pad, pad_y, &open)) {
        ImVec2 top = ImGui::GetCursorScreenPos();
        f32 inner_w = win_w - 2 * pad, fh = ImGui::GetFrameHeight();
        kit_heading("Privacy policy");
        ImGui::SetCursorScreenPos(ImVec2(top.x + inner_w - fh + kit_px(8), top.y - kit_px(6)));
        kit_next_tip("Close", "Esc");
        if (kit_icon_button(ICON_CLOSE, "##privacy_close")) open = false;
        ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + head_h));

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##privacy_text", ImVec2(inner_w + pad - kit_px(6), 0), ImGuiChildFlags_None);
        ImGui::PopStyleVar();
        ImDrawList *dl = ImGui::GetWindowDrawList();
        i32 size;
        const char *s = (const char *)ui_font_resource(71, &size);
        f32 dot_w = kit_px(18);
        for (const char *end = s ? s + size : s, *e; s && s < end; s = e + 1) {
            e = s;
            while (e < end && *e != '\n') e++;
            const char *t = e;
            while (t > s && (t[-1] == '\r' || t[-1] == ' ')) t--;
            if (s == t || !strncmp(s, "# ", 2)) continue;
            if (!strncmp(s, "## ", 3)) {
                ImGui::Dummy(ImVec2(0, kit_px(10)));
                ImGui::PushFont(g_font_bold);
                ImGui::TextUnformatted(s + 3, t);
                ImGui::PopFont();
                ImGui::Dummy(ImVec2(0, kit_px(2)));
                continue;
            }
            ImVec2 a = ImGui::GetCursorScreenPos();
            bool point = !strncmp(s, "- ", 2);
            if (point) {
                f32 lh = ImGui::GetTextLineHeight();
                dl->AddCircleFilled(ImVec2(a.x + kit_px(4), a.y + lh / 2), kit_px(2.5f), col32(COL_ACCENT));
                ImGui::SetCursorScreenPos(ImVec2(a.x + dot_w, a.y));
                s += 2;
            }
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + inner_w - (point ? dot_w : 0));
            ImGui::PushStyleColor(ImGuiCol_Text, rgb(COL_DIM));
            ImGui::TextUnformatted(s, t);
            ImGui::PopStyleColor();
            ImGui::PopTextWrapPos();
            ImGui::SetCursorScreenPos(ImVec2(a.x, ImGui::GetCursorScreenPos().y + kit_px(8)));
        }
        kit_scroll_fade_window(COL_PANEL2);
        ImGui::EndChild();
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) open = false;
        if (!open) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    kit_sheet_end();
}

static void help_window()
{
    if (g_app.ui.help_open) ImGui::OpenPopup("Help");
    static char q[64]; // the search

    // As many columns as fit (one to three) and the window's height, so it always fits the window; the rows scroll.
    f32 col_w = kit_px(372), col_gap = kit_px(40), pad = kit_px(28), margin = kit_px(24);
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    i32 cols = (i32)((vp->WorkSize.x - 2 * margin - 2 * pad + col_gap) / (col_w + col_gap));
    if (cols > 3) cols = 3;
    if (cols < 1) {
        cols = 1;
        col_w = fmaxf(kit_px(200), vp->WorkSize.x - 2 * margin - 2 * pad);
    }
    f32 win_w = cols * col_w + (cols - 1) * col_gap + 2 * pad, win_h = fminf(vp->WorkSize.y - 2 * margin, kit_px(860));
    bool open = true;
    if (kit_sheet_begin("Help", win_w, win_h, pad, kit_px(24), &open)) {
        static const HelpRow anywhere[] = {
            {"`rekodr save 90s`", "Save the last 90 s (or 30s, 2m, 1h ...)"},
            {"`rekodr timeline`", "Open the buffer timeline"},
            {"`rekodr open`", "Open this window"},
            {"`rekodr toggle`", "Recording on / off"},
        };
        static const HelpRow window[] = {{"[F1]", "This help"}, {"[Esc]", "Close this help"},
                                         {"[Ctrl]+[F]", "Options: search the settings"}, {"[Esc]", "Options, setting a hotkey's keys: cancel"}};
        static const HelpRow library[] = {
            {"[Ctrl]+[F]", "Search"},
            {"Mouse wheel", "Scroll"},
            {"[Page Up] / [Page Down]", "A screen up / down"},
            {"[Home] / [End]", "To the top / bottom"},
            {"[Ctrl]+wheel", "Bigger or smaller cards"},
            {"Point at a thumbnail", "Scrub through it; click to play from there"},
            {"Right-click a card", "Edit, rename, delete and more"},
            {"[Ctrl]+[Z]", "Bring back the last delete from the Recycle Bin"},
            {"Right-click a session", "Share raw file: straight from this PC to another player, with a PIN"},
            {"[F2]", "Rename the card under the mouse"},
            {"Drag a card onto a folder", "Add it (or all the selected ones) to the folder"},
            {"[Ctrl]+click a card", "Select it, or take it out of the selection"},
            {"[Shift]+click a card", "Select every card from the last one clicked"},
            {"[Ctrl]+[A]", "Select every card shown"},
            {"[Esc]", "Clear the selection"},
            {"[Shift]+wheel", "Slide the Unsaved sessions row"},
            {"Right-click a game", "Make it a favourite, at the top"},
            {"Right-click a folder", "Favourite, rename or delete it"},
        };
        static const HelpRow player[] = {
            {"[Space]", "Play / pause"},
            {"[Left] / [Right]", "Back / forward 5 s"},
            {"[Shift]+[Left] / [Right]", "Back 10 s / forward 30 s"},
            {"[,] / [.]", "Pause and step one frame"},
            {"[Page Up] / [Page Down]", "Previous / next clip in the Library's list"},
            {"[Shift]+[.] / [,]", "Faster / slower"},
            {"Mouse wheel on the picture", "Zoom in / out around the mouse"},
            {"Drag the picture", "Pan (when zoomed in)"},
            {"Right-click the picture", "Copy frame, reset zoom"},
            {"[M]", "Mute / unmute"},
            {"Right-click Share", "The Share menu: the link, where it goes, the original"},
            {"[Esc]", "Close the player"},
        };
        static const HelpRow editor[] = {
            {ICON_SIMPLE "  Simple", "Quick cuts: trim, zoom and sound keys"},
            {ICON_ADVANCED "  Advanced", "Several tracks from one clip; the clip stays in it"},
            {"[Space]", "Play / pause"},
            {"[Shift]+[Space]", "Play the in to the out, pausing at the out"},
            {"[I] / [O]", "Trim start / end at the playhead"},
            {"Click or drag on the ruler or picture strip", "Move the playhead"},
            {"[Shift]+drag there", "Set a new in and out"},
            {"Drag the in and out's band or ends", "Move them"},
            {"[Shift]+drag an end", "Catch the clip's start, end or the playhead"},
            {"[K]", "Zoom key at the playhead"},
            {"Double-click a lane", "Add a key there"},
            {"[Ctrl]+click a lane", "Add a key on the line"},
            {"Drag a key", "Move it in time and level"},
            {"[Shift]+drag a key", "Time only, catching the playhead"},
            {"[Ctrl]+drag a key", "Level only"},
            {"[Shift]+click a key", "Add it to the selection, or take it out"},
            {"Drag a flat stretch", "Its level, both keys at once"},
            {"Right-click a key", "Ease, copy, delete"},
            {"[1] to [5]", "Ease: linear, smooth, in, out, hold"},
            {"[Delete]", "Delete the selected keys"},
            {"[Ctrl]+[A]", "Select every key"},
            {"[Ctrl]+[C] / [Ctrl]+[V]", "Copy keys / paste at the playhead"},
            {"[Ctrl]+[Z] / [Ctrl]+[Y]", "Undo / redo"},
            {"Mouse wheel, middle-drag", "Pan the timeline"},
            {"[Alt]+wheel", "Zoom around the mouse"},
            {"[Alt]+[Shift]+wheel", "Zoom around the playhead"},
            {"[+] / [-]", "Zoom in / out"},
            {"[\\]", "The whole clip; again, back to the view before"},
            {"[Shift]+[\\]", "Zoom in close around the playhead"},
            {"[Ctrl]+[\\]", "Zoom to the in and out; again, back to the view before"},
            {"Drag the work area bar", "Pan; drag its ends to zoom, double-click for all"},
            {"[Shift]+drag an end of it", "Zoom around the playhead"},
            {"Wheel over the track names", "Scroll the sound tracks"},
            {"[Shift]+wheel", "Taller or shorter lanes"},
            {"[Left] / [Right]", "Previous / next key or trim end"},
            {"[,] / [.]", "Step one frame"},
            {"[Shift]+[Left] / [Right]", "Step 1 s"},
            {"Drag the picture", "Aim the zoom (when zoomed in)"},
            {"Right-click Share", "The Share menu: the link, where it goes, the original"},
            {"[Esc]", "Clear the selection, then back to the library"},
        };
        static const HelpRow timeline[] = {
            {"Click or drag on the tracks", "Move the playhead"},
            {"[Shift]+drag", "Select a range"},
            {"[Shift]+click a game", "Add that part to the selection; again takes it out"},
            {"Drag the selection's band or ends", "Move them; the playhead follows"},
            {"[Shift]+drag an end", "Catch where sound, video, a game or a save starts or ends"},
            {"[Space]", "Play or pause"},
            {"[Shift]+[Space] or [Shift]+click Play", "Play the start to the end"},
            {"[,] / [.]", "Step one frame"},
            {"[Esc]", "Clear the start and end"},
            {"Mouse wheel", "Pan earlier or later"},
            {"[Alt]+wheel", "Zoom around the mouse"},
            {"[Alt]+[Shift]+wheel", "Zoom around the playhead"},
            {"Drag the work area bar", "Pan; drag its ends to zoom, double-click for all"},
            {"[Shift]+drag an end of it", "Zoom around the playhead"},
            {"Wheel over the names", "Scroll the sound tracks"},
            {"Click a sound track's name", "Mute or unmute it"},
            {"[M]", "Mute or unmute the Timeline's sound"},
            {"[Alt]+click a sound track's name", "Solo it, or take its solo off; several can be soloed"},
            {"[Alt]+double-click a track's name", "Hear every track again"},
            {"[Shift]+wheel over the tracks", "Taller or shorter tracks"},
            {"Wheel over the preview", "Zoom the picture in at the mouse"},
            {"Middle drag the preview", "Move around the zoomed picture"},
            {"Right or middle drag", "Pan earlier or later"},
            {"[Left] / [Right]", "Move the selection 1 s (with Shift 10 s)"},
            {"[I] / [O] or [Q] / [E]", "Set the start / end at the playhead"},
            {"Right-click the selection", "Play in to out, or clear them"},
            {"[Enter]", "Save the selection as a clip"},
            {"Right-click Save clip", "Share it (at a lower size too), or save and edit it"},
            {"[Delete]", "Delete the selected footage for good (asks first)"},
            {"[+] / [-]", "Zoom in / out"},
            {"[\\]", "The whole recording; again, back to the view before"},
            {"[Shift]+[\\]", "Zoom in close around the playhead"},
            {"[Ctrl]+[\\]", "Zoom to the start and end; again, back to the view before"},
            {"[Home]", "Live on / off"},
        };
        static const HelpRow sharing[] = {
            {"Share", "A file when the clip fits the max size, at lower quality if it must; else a link"},
            {"Recommended size", "What a clip needs to look right: the Quality table's bitrate for its height and frame rate"},
            {"Use recommended", "YouTube's published upload bitrates. Off, your own table; Reset fills it with theirs"},
            {"Lower quality to fit", "How far under the recommended bitrate a file may go to fit the max size. At 100% bigger clips go as a link"},
            {"Where a link goes", "Your bucket, or without one your servers"},
            {"Link to", "In the Share menu: pick the host yourself"},
            {"Your bucket", "Your own Cloudflare storage: links you can pause and delete"},
            {"Space", "Your bucket uses what's free of Cloudflare's free 10 GB, never paid space. Past it the oldest links go first. Right-click a clip on the bar to delete its link"},
            {"Reads", "Each play of a bucket link counts. 10 million a month are free"},
            {"Free tier", "Near the month's free reads or writes, or past today's share of them, links pause"},
            {"A charge", "If Cloudflare ever bills the account, links stop until you resume them in Options"},
            {"Sign in", "Once on each PC: it joins your clip pages, or sets them up"},
            {"PCs sharing", "Every PC sharing to the account is listed in Options; drop one there"},
            {"Your servers", "Upload servers of your own, added from a .sxcu file"},
        };
        static const HelpRow folders[] = {
            {"Cache folder", "Thumbnails, waveforms, Timeline colours and game art. Safe to delete: Rekodr makes them again"},
            {"Data folder", "In the save folder: edits, layers and render notes. Keep it with the clips"},
        };
        static const HelpRow popups[] = {
            {"Popups", "Click a monitor, then a corner: where they show"},
            {"Other place in games", "A monitor and corner of their own while a game is in front"},
            {"Red dot", "The monitor being recorded"},
            {"Clip saved popup", "Full: with Edit and Share. Small: a pill, gone after 3 s. Off: none"},
        };
        // The hotkeys set in Options, their keys as caps: "Ctrl+Alt+S" becomes [Ctrl]+[Alt]+[S]
        static char hotkey_keys[COUNT(g_app.config.hotkeys)][96];
        static HelpRow hotkeys[COUNT(g_app.config.hotkeys)];
        i32 hk = 0;
        for (; hk < g_app.config.hotkey_count && hk < COUNT(hotkeys); hk++) {
            char *o = hotkey_keys[hk];
            i32 n = 0, cap = (i32)sizeof hotkey_keys[hk];
            o[n++] = '[';
            for (const char *k = g_app.config.hotkeys[hk].keys.s; *k && n < cap - 4; k++) {
                if (*k == '+') {
                    o[n++] = ']';
                    o[n++] = '+';
                    o[n++] = '[';
                } else o[n++] = *k;
            }
            o[n++] = ']';
            o[n] = 0;
            hotkeys[hk].keys = o;
            static char what[COUNT(g_app.config.hotkeys)][160];
            const Hotkey &h = g_app.config.hotkeys[hk];
            if (h.hold.s[0]) snprintf(what[hk], sizeof what[hk], "%s, held: %s", h.action.s, h.hold.s);
            else str_set(what[hk], h.action.s);
            hotkeys[hk].what = what[hk];
        }

        // Title, the search and close
        ImVec2 top = ImGui::GetCursorScreenPos();
        f32 inner_w = win_w - 2 * pad, fh = ImGui::GetFrameHeight(), search_w = fminf(kit_px(240), inner_w / 2);
        kit_heading("Keyboard and mouse");
        f32 search_x = top.x + inner_w - kit_px(8) - fh - kit_px(8) - search_w;
        ImGui::SetCursorScreenPos(ImVec2(search_x - kit_px(8) - fh, top.y - kit_px(6)));
        kit_next_tip("What's new");
        if (kit_icon_button(ICON_STAR, "##help_news")) {
            open = false;
            g_app.ui.news_open = true;
            g_app.ui.news_since = false;
        }
        ImGui::SetCursorScreenPos(ImVec2(search_x, top.y - kit_px(6)));
        if (ImGui::IsWindowAppearing()) q[0] = 0;
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F)) ImGui::SetKeyboardFocusHere();
        kit_search("##help_search", q, sizeof q, "Search", search_w);
        ImGui::SetCursorScreenPos(ImVec2(top.x + inner_w - fh + kit_px(8), top.y - kit_px(6)));
        kit_next_tip("Close", "Esc");
        if (kit_icon_button(ICON_CLOSE, "##help_close")) open = false;
        ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + kit_px(46)));

        // The sections in reading order, down one column and on to the next once it holds its share of the rows.
        // Placed by their full size, so a search only takes rows out and never moves a section to another column.
        HelpSection all[] = {
            {"HOTKEYS", hotkeys, hk},
            {"ANYWHERE (STREAM DECK)", anywhere, COUNT(anywhere)},
            {"LIBRARY", library, COUNT(library)},
            {"PLAYER", player, COUNT(player)},
            {"WINDOW", window, COUNT(window)},
            {"TIMELINE", timeline, COUNT(timeline)},
            {"EDITOR", editor, COUNT(editor)},
            {"SHARING", sharing, COUNT(sharing)},
            {"POPUPS", popups, COUNT(popups)},
            {"FOLDERS", folders, COUNT(folders)},
        };
        i32 n = COUNT(all), col_of[COUNT(all)], total = 0;
        for (i32 i = 0; i < n; i++) total += all[i].count ? all[i].count + 3 : 0; // a heading is about three rows
        for (i32 i = 0, c = 0, load = 0; i < n; i++) {
            i32 size = all[i].count ? all[i].count + 3 : 0;
            if (load > 0 && c < cols - 1 && load + size > (total + cols - 1) / cols) {
                c++;
                load = 0;
            }
            col_of[i] = c;
            load += size;
        }

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##help_rows", ImVec2(inner_w + pad - kit_px(6), 0), ImGuiChildFlags_None);
        ImGui::PopStyleVar();
        i32 shown = 0;
        for (i32 c = 0; c < cols; c++) {
            if (c) ImGui::SameLine(0, col_gap);
            ImGui::BeginGroup();
            ImGui::Dummy(ImVec2(col_w, 0));
            for (i32 i = 0; i < n; i++)
                if (col_of[i] == c && all[i].count) {
                    if (g_help_jump && !strcmp(all[i].title, g_help_jump)) ImGui::SetScrollHereY(0);
                    for (i32 r = 0; r < all[i].count; r++) shown += help_row_shown(all[i].title, all[i].rows[r], q);
                    help_section(all[i].title, all[i].rows, all[i].count, col_w, q);
                }
            ImGui::EndGroup();
        }
        if (!shown) {
            ImGui::SetCursorPos(ImVec2(0, kit_px(8)));
            kit_dim("Nothing matches \"%s\"", q);
        }
        kit_scroll_fade_window(COL_PANEL2);
        ImGui::EndChild();
        if (!ImGui::IsWindowAppearing()) g_help_jump = 0; // held for the second frame, once the rows' size is known
        if (ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_F1, false)) open = false;
        if (!open || g_app.ui.help_close) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    kit_sheet_end();
    g_app.ui.help_open = g_app.ui.help_close = false;
}

// A tab in the top bar: an icon and a label, underlined in the accent when it's the current screen.
static bool top_tab(const char *icon, const char *label, bool active, f32 h)
{
    ImGui::PushFont(g_font_bold);
    ImVec2 ts = ImGui::CalcTextSize(label);
    f32 slot = g_font_icon->FontSize + kit_px(8); // the icon, then the label
    f32 padx = kit_px(12), w = slot + ts.x + 2 * padx;
    ImVec2 a = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton(label, ImVec2(w, h));
    uit_item(label);
    if (clicked) dev_click("tab", label);
    bool hot = ImGui::IsItemHovered();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    // The selected tab in white with a line of the accent under its icon and label; the others dim, brighter under
    // the mouse
    f32 ph = fminf(kit_px(34), h), py = floorf(a.y + (h - ph) / 2);
    if (active)
        dl->AddRectFilled(ImVec2(a.x + padx, py + ph - kit_px(3)), ImVec2(a.x + w - padx, py + ph), col32(COL_ACCENT),
                          kit_px(1.5f));
    u32 ink = col32(active ? COL_WHITE : hot ? COL_TEXT : COL_DIM);
    dl->AddText(g_font_icon, g_font_icon->FontSize, ImVec2(a.x + padx, floorf(a.y + (h - g_font_icon->FontSize) / 2)), ink, icon);
    dl->AddText(ImVec2(a.x + padx + slot, floorf(a.y + (h - ts.y) / 2)), ink, label);
    ImGui::PopFont();
    return clicked;
}

// The bar across the top: the three screens as tabs, and on the right the recording switch with what the
// recorder is doing, Help, then Rekodr's links.
static void open_url(const char *url); // setup.cpp
// Rekodr's Discord server (the invite made for the app). Its button is hidden while it's empty.
static const char UI_DISCORD_URL[] = "https://discord.gg/Z2DsddRTGb";
// Where Support goes (a donation page). Its button is hidden while it's empty.
static const char UI_SUPPORT_URL[] = "https://ko-fi.com/calvbot";
static const char *update_error();              // update.cpp
static bool workerupd_note(char *out, i32 cap);  // workerupd.cpp
static void workerupd_note_seen();               // workerupd.cpp
static bool workerupd_fix_waiting();             // workerupd.cpp
static void workerupd_install_fix();             // workerupd.cpp

// A save or share running, which a restart would cut off
static bool update_jobs_busy()
{
    if (g_app.saving.jobs_running > 0) return true;
    bool sharing = false;
    AcquireSRWLockShared(&g_r2.lock);
    for (i32 i = 0; i < COUNT(g_r2.jobs); i++)
        if (g_r2.jobs[i].id && g_r2.jobs[i].state != R2_DONE && g_r2.jobs[i].state != R2_FAILED) sharing = true;
    ReleaseSRWLockShared(&g_r2.lock);
    return sharing;
}

// A save or share running, or a game in front: no time to offer a restart. The game check runs once a second.
static bool update_busy()
{
    if (update_jobs_busy()) return true;
    static f64 checked = -10;
    static bool game = false;
    f64 now = ImGui::GetTime();
    if (now - checked >= 1) {
        checked = now;
        game = sessions_game_in_front();
    }
    return game;
}

// Discord, GitHub and Ko-fi as round buttons with their marks, from x to the right, each in its own slot whether it
// shows or not.
static void top_links(f32 x, f32 y, f32 gap)
{
    static const char *const link_url[3] = {UI_DISCORD_URL, UI_REPO_URL, UI_SUPPORT_URL};
    static const char *const link_icon[3] = {ICON_MARK_DISCORD, ICON_MARK_GITHUB, ICON_MARK_KOFI};
    static const char *const link_id[3] = {"##discord", "##github", "##kofi"};
    static const char *const link_tip[3] = {"Join the Discord", "Rekodr on GitHub", "Support on Ko-fi"};
    f32 fh = ImGui::GetFrameHeight();
    for (i32 i = 0; i < 3; i++) {
        if (!link_url[i][0]) continue;
        ImGui::SetCursorScreenPos(ImVec2(x + i * (fh + gap), y));
        kit_next_tip(link_tip[i]);
        if (kit_icon_button(link_icon[i], link_id[i], KIT_QUIET)) open_url(link_url[i]);
    }
}

static void top_bar(f32 h)
{
    Recorder &rec = g_app.recorder;
    ImDrawList *dl = ImGui::GetWindowDrawList(); // on the ground itself, so the game's art shows through
    ImVec2 o = ImGui::GetCursorScreenPos();
    f32 w = ImGui::GetContentRegionAvail().x;

    // The first tab's icon lines up with the icons of the Library's games list
    ImGui::SetCursorScreenPos(ImVec2(o.x + kit_px(UI_GUTTER - 14), o.y));
    Screen s = g_app.ui.screen;
    if (top_tab(ICON_LIBRARY, "Library", s == SCREEN_LIBRARY || s == SCREEN_EDITOR, h)) g_app.ui.screen = SCREEN_LIBRARY;
    ImGui::SameLine(0, kit_px(4));
    if (top_tab(ICON_TIMELINE, "Timeline", s == SCREEN_TIMELINE, h)) g_app.ui.screen = SCREEN_TIMELINE;
    ImGui::SameLine(0, kit_px(4));
    if (top_tab(ICON_SETTINGS, "Options", s == SCREEN_OPTIONS, h)) g_app.ui.screen = SCREEN_OPTIONS;

    // Right: recording on or off as one switch, its knob red while recording, what it's doing just before it, then
    // Help, then Discord, GitHub and Ko-fi as their marks, all in the same dim ink. Each link has its own slot whether
    // it shows or not, so the switch and Help stay put; the words end where the switch starts.
    f32 fh = ImGui::GetFrameHeight(), y = o.y + (h - fh) / 2, lgap = kit_px(4);
    f32 links_x = o.x + w - kit_px(UI_GUTTER) - 3 * fh - 2 * lgap, help_x = links_x - lgap - fh;
    f32 sw_w = kit_px(36), sw_x = help_x - kit_px(14) - sw_w;
    ImGui::SetCursorScreenPos(ImVec2(sw_x, y));
    bool on = !rec.paused;
    bool waiting = !rec.paused && keep_waiting(); // Games only, no game in front
    bool recording = rec.recording && !rec.paused && !waiting;
    if (kit_toggle("##recording", &on, recording ? COL_RED : COL_WHITE)) event_post_text(EV_COMMAND, "toggle");
    kit_tip(rec.paused ? "Start recording" : "Stop recording (nothing is kept while off)");
    top_links(links_x, y, lgap);
    ImGui::SetCursorScreenPos(ImVec2(help_x, y));
    kit_next_tip("Keyboard and mouse", "F1");
    if (kit_icon_button(ICON_MARK_HELP, "##help", KIT_QUIET)) g_app.ui.help_open = true;

    const char *status = rec.paused                 ? "Off"
                         : waiting                  ? "Waiting for a game"
                         : rec.recording            ? "Recording"
                         : starts_with(rec.last_error.s, "Disk full") ? "Disk full - see Options"
                         : rec.last_error.s[0]      ? "Not recording - see Options"
                                                    : "Starting";
    ImGui::PushFont(g_font_bold);
    ImVec2 ss = ImGui::CalcTextSize(status);
    f32 tx = sw_x - kit_px(10) - ss.x;
    bool failed = !rec.paused && !waiting && !rec.recording && rec.last_error.s[0];
    u32 ink = rec.paused || waiting ? COL_DIM : failed ? COL_WARN : COL_TEXT;
    dl->AddText(ImVec2(tx, floorf(o.y + (h - ss.y) / 2)), col32(ink), status);
    // The chips start left of the longest status, so they stay put when it changes
    f32 widest = ImGui::CalcTextSize("Not recording - see Options").x;
    ImGui::PopFont();

    // Chips left of the status, right to left
    f32 chip_r = sw_x - kit_px(10) - widest - kit_px(16), ch = kit_px(26), cy = floorf(o.y + (h - ch) / 2);

    // While the webcam is recorded: its icon by the status, so it's never a surprise. A click opens its setting.
    if (!rec.paused && webcam_recording()) {
        ImVec2 is = ImGui::CalcTextSize(ICON_WEBCAM);
        f32 ix = chip_r - is.x, iy = floorf(o.y + (h - is.y) / 2);
        ImGui::SetCursorScreenPos(ImVec2(ix, iy));
        if (ImGui::InvisibleButton("##camicon", is)) {
            dev_click("top bar", "webcam icon");
            g_app.ui.screen = SCREEN_OPTIONS;
            g_app.options.tab = OPT_RECORDING;
        }
        kit_tip("The webcam is being recorded");
        dl->AddText(ImVec2(ix, iy), col32(ImGui::IsItemHovered() ? COL_TEXT : COL_DIM), ICON_WEBCAM);
        chip_r = ix - kit_px(12);
    }

    // While the PC can't keep up: a chip that opens Options > Recording, or Storage when it's the buffer's drive, the
    // full line as its tip.
    if (rec.strain.s[0] && rec.recording && !rec.paused) {
        static const char label[] = ICON_WARNING "  Can't keep up";
        ImVec2 ls = ImGui::CalcTextSize(label);
        f32 cw = ls.x + kit_px(20), cx = chip_r - cw;
        chip_r = cx - kit_px(8);
        ImGui::SetCursorScreenPos(ImVec2(cx, cy));
        if (ImGui::InvisibleButton("##strain", ImVec2(cw, ch))) {
            dev_click("top bar", "strain chip");
            g_app.ui.screen = SCREEN_OPTIONS;
            g_app.options.tab = starts_with(rec.strain.s, "The buffer's drive") ? OPT_STORAGE : OPT_RECORDING;
        }
        bool hot = ImGui::IsItemHovered();
        kit_tip(rec.strain.s);
        dl->AddRectFilled(ImVec2(cx, cy), ImVec2(cx + cw, cy + ch), col32(COL_WARN, hot ? 0.32f : 0.2f), ch / 2);
        dl->AddText(ImVec2(cx + kit_px(10), floorf(cy + (ch - ls.y) / 2)), col32(COL_WARN), label);
    }

    // An encoder gave way (it kept failing, or the one forced in Options failed its test), so recording moved to the
    // next one: a chip until opened, which shows the encoder setting, or dismissed with a right click. It comes back
    // whenever a later run falls back again.
    if (rec.cpu_chip) {
        static const char label[] = ICON_WARNING "  Encoder changed";
        ImVec2 ls = ImGui::CalcTextSize(label);
        f32 cw = ls.x + kit_px(20), cx = chip_r - cw;
        chip_r = cx - kit_px(8);
        ImGui::SetCursorScreenPos(ImVec2(cx, cy));
        bool open = ImGui::InvisibleButton("##cpufallback", ImVec2(cw, ch), ImGuiButtonFlags_MouseButtonLeft |
                                                                         ImGuiButtonFlags_MouseButtonRight);
        bool hot = ImGui::IsItemHovered();
        char why[400], tip[480];
        recorder_fallback_text(rec, why, sizeof why);
        snprintf(tip, sizeof tip, "%s. Click for the encoder setting; right-click to dismiss.", why);
        kit_tip(tip);
        if (open) {
            if (!ImGui::IsMouseReleased(ImGuiMouseButton_Right)) {
                dev_click("top bar", "cpu fallback chip");
                g_app.ui.screen = SCREEN_OPTIONS;
                g_app.options.tab = OPT_RECORDING;
            }
            g_app.recorder.cpu_chip = false;
        }
        dl->AddRectFilled(ImVec2(cx, cy), ImVec2(cx + cw, cy + ch), col32(COL_WARN, hot ? 0.32f : 0.2f), ch / 2);
        dl->AddText(ImVec2(cx + kit_px(10), floorf(cy + (ch - ls.y) / 2)), col32(COL_WARN), label);
    }

    // A verified update waiting: a quiet chip whose click restarts into it. Restarting stops recording for a few
    // seconds, so it isn't offered while a save or share runs or a game is in front.
    // After a failed restart (this copy carries on), the reason in its place until clicked away.
    static bool apply_failed = false;
    const char *why = apply_failed ? update_error() : 0;
    if (why) {
        char label[200];
        snprintf(label, sizeof label, ICON_WARNING "  Couldn't update: %s", why);
        ImVec2 ls = ImGui::CalcTextSize(label);
        f32 cw = ls.x + kit_px(24), cx = chip_r - cw;
        chip_r = cx - kit_px(8);
        ImGui::SetCursorScreenPos(ImVec2(cx, cy));
        if (ImGui::InvisibleButton("##updatefail", ImVec2(cw, ch))) apply_failed = false;
        bool hot = ImGui::IsItemHovered();
        dl->AddRectFilled(ImVec2(cx, cy), ImVec2(cx + cw, cy + ch), col32(COL_WARN, hot ? 0.32f : 0.2f), ch / 2);
        dl->AddText(ImVec2(cx + kit_px(12), floorf(cy + (ch - ls.y) / 2)), col32(COL_WARN), label);
    }
    char ver[32];
    if (!why && update_status(ver, sizeof ver) && !update_busy()) {
        char label[96];
        snprintf(label, sizeof label, APP_NAME " %s is downloaded. Update to restart into it", ver);
        ImVec2 ls = ImGui::CalcTextSize(label);
        f32 cw = ls.x + kit_px(24), cx = chip_r - cw;
        chip_r = cx - kit_px(8);
        ImGui::SetCursorScreenPos(ImVec2(cx, cy));
        if (ImGui::InvisibleButton("##update", ImVec2(cw, ch))) {
            dev_click("top bar", "update chip");
            apply_failed = !update_apply(true);
        }
        bool hot = ImGui::IsItemHovered();
        dl->AddRectFilled(ImVec2(cx, cy), ImVec2(cx + cw, cy + ch), col32(COL_WHITE, hot ? 0.14f : 0.08f), ch / 2);
        dl->AddText(ImVec2(cx + kit_px(12), floorf(cy + (ch - ls.y) / 2)), col32(hot ? COL_TEXT : COL_DIM), label);
    }

    // The clip pages: changes to their Worker waiting for a sign-in (r2_wjob_ask), a release from the feed by its
    // version and note, whose click signs in, or while it runs what it waits for; else (workerupd.cpp) a fix waiting
    // for Update, whose click installs it, or after an install its note, until clicked away
    {
        char label[240], note[200], ready[200];
        bool signing = false;
        u8 wjobs = r2_wjobs(&signing) & (u8)~R2_WJ_RENAME;
        bool fix = !wjobs && workerupd_fix_waiting();
        if (wjobs && signing)
            snprintf(label, sizeof label, "Updating your clip pages: finish signing in to Cloudflare");
        else if (wjobs == R2_WJ_RELEASE && workerupd_ready(ready, sizeof ready))
            snprintf(label, sizeof label, ICON_WARNING "  %s  |  Sign in", ready);
        else if (wjobs) snprintf(label, sizeof label, ICON_WARNING "  Your clip pages need an update  |  Sign in");
        else if (fix) snprintf(label, sizeof label, ICON_WARNING "  A fix for your clip pages is available  |  Update");
        else if (workerupd_note(note, sizeof note)) snprintf(label, sizeof label, "%s", note);
        else label[0] = 0;
        if (label[0]) {
            ImVec2 ls = ImGui::CalcTextSize(label);
            f32 cw = ls.x + kit_px(24), cx = chip_r - cw;
            chip_r = cx - kit_px(8);
            ImGui::SetCursorScreenPos(ImVec2(cx, cy));
            if (ImGui::InvisibleButton("##clippages", ImVec2(cw, ch))) {
                dev_click("top bar", wjobs ? "clip page sign-in chip"
                                     : fix ? "clip page fix chip"
                                           : "clip page note chip");
                if (wjobs) r2_wjob_sign_in();
                else if (fix) workerupd_install_fix();
                else workerupd_note_seen();
            }
            bool hot = ImGui::IsItemHovered();
            dl->AddRectFilled(ImVec2(cx, cy), ImVec2(cx + cw, cy + ch), col32(COL_WHITE, hot ? 0.14f : 0.08f), ch / 2);
            dl->AddText(ImVec2(cx + kit_px(12), floorf(cy + (ch - ls.y) / 2)), col32(hot ? COL_TEXT : COL_DIM), label);
        }
    }

    // After an update, until opened: a quiet chip with what this version brought. Left of
    // the update chips, so closing it moves nothing.
    if (news_unseen()) {
        char label[64];
        snprintf(label, sizeof label, ICON_STAR "  What's new in %s", REKODR_VERSION);
        ImVec2 ls = ImGui::CalcTextSize(label);
        f32 cw = ls.x + kit_px(24), cx = chip_r - cw;
        chip_r = cx - kit_px(8);
        ImGui::SetCursorScreenPos(ImVec2(cx, cy));
        if (ImGui::InvisibleButton("##news", ImVec2(cw, ch))) {
            dev_click("top bar", "what's new chip");
            g_app.ui.news_open = g_app.ui.news_since = true;
        }
        bool hot = ImGui::IsItemHovered();
        dl->AddRectFilled(ImVec2(cx, cy), ImVec2(cx + cw, cy + ch), col32(COL_WHITE, hot ? 0.14f : 0.08f), ch / 2);
        dl->AddText(ImVec2(cx + kit_px(12), floorf(cy + (ch - ls.y) / 2)), col32(hot ? COL_TEXT : COL_DIM), label);
    }

    ImGui::SetCursorScreenPos(o);
    ImGui::Dummy(ImVec2(w, h));
}

// Dev mode: keys pressed, mouse clicks (where, and over which window and item), and screen changes.
static void dev_input()
{
    ImGuiContext &g = *ImGui::GetCurrentContext();
    ImGuiIO &io = ImGui::GetIO();
    for (i32 k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; k++) {
        ImGuiKey key = (ImGuiKey)k;
        if (ImGui::IsMouseKey(key) || ImGui::IsLRModKey(key) || ImGui::IsAliasKey(key) || (k >= ImGuiKey_ReservedForModCtrl && k <= ImGuiKey_ReservedForModSuper)) continue;
        if (!ImGui::IsKeyPressed(key, false)) continue;
        log_line("%s: key %s%s%s%s", screen_name(g_app.ui.screen), io.KeyCtrl ? "Ctrl+" : "", io.KeyShift ? "Shift+" : "",
                 io.KeyAlt ? "Alt+" : "", ImGui::GetKeyName(key));
    }
    static const char *const buttons[] = {"left", "right", "middle", "x1", "x2"};
    for (i32 b = 0; b < 5; b++) {
        if (!ImGui::IsMouseClicked(b)) continue;
        log_line("%s: %s click at %.0f,%.0f over \"%s\" (item %08x)%s", screen_name(g_app.ui.screen), buttons[b],
                 io.MousePos.x, io.MousePos.y, g.HoveredWindow ? g.HoveredWindow->Name : "nothing",
                 g.HoveredIdPreviousFrame, ImGui::IsMouseDoubleClicked(b) ? ", double" : "");
    }
    static i32 last_screen = -1;
    if (last_screen != (i32)g_app.ui.screen) {
        if (last_screen >= 0) log_line("screen %s -> %s", screen_name((Screen)last_screen), screen_name(g_app.ui.screen));
        last_screen = (i32)g_app.ui.screen;
    }
}

// On the Library screen, behind the whole window, under the top bar too: the game's art (game_art_texture),
// filling the window and cut to fit, at g_art_look.opacity on the right and faded out across the window (art_fade),
// and over it a still film grain (art_grain_texture) at g_art_look.grain. The game is the Library's game
// chip, else the game of the newest clip. Other screens have the plain ground. When the game changes, or on going
// to or from the Library, the old art fades into the new (or the ground) over ART_FADE_S, eased out, the grain
// with it, or at once when Windows' "Show animations" is off. Options > General > Flat look turns it all off.
static ID3D11ShaderResourceView *game_art_texture(const char *name, i32 *w, i32 *h); // appicons.cpp
static const f64 ART_FADE_S = 0.35;

// Monochrome noise, ART_GRAIN px square, tiled 1:1 over the window. Each pixel a grey around 48, near the level of
// the art itself, so at the low grain opacity neighbouring pixels differ by a few levels without a haze over it all.
enum { ART_GRAIN = 256 };
static ID3D11ShaderResourceView *art_grain_texture()
{
    static ID3D11ShaderResourceView *srv;
    if (srv) return srv;
    static u32 px[ART_GRAIN * ART_GRAIN];
    u32 seed = 0x9e3779b9u;
    for (i32 i = 0; i < ART_GRAIN * ART_GRAIN; i++) {
        i32 sum = 0;
        for (i32 k = 0; k < 3; k++) { // three uniform draws: a bell-shaped spread
            seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
            sum += (i32)(seed >> 24);
        }
        i32 v = 48 + (sum - 3 * 128) * 2 / 3;
        v = v < 0 ? 0 : v > 255 ? 255 : v;
        px[i] = 0xff000000u | (u32)v * 0x010101u;
    }
    srv = gpu_texture(px, ART_GRAIN, ART_GRAIN);
    return srv;
}

// The grain alone over a0..a1, at the Library's strength and tiled from the window's corner as there, so it stays
// put on the screen while anything over or under it moves. None with Flat look.
static void ui_grain_over(ImDrawList *dl, ImVec2 a0, ImVec2 a1)
{
    if (g_app.config.flat_look || g_art_look.grain <= 0 || a1.x <= a0.x || a1.y <= a0.y) return;
    ID3D11ShaderResourceView *grain = art_grain_texture();
    if (!grain) return;
    ImVec2 o = ImGui::GetMainViewport()->WorkPos;
    const f32 tile = (f32)ART_GRAIN, ox = floorf(o.x), oy = floorf(o.y);
    ImU32 gc = col32(COL_WHITE, g_art_look.grain);
    dl->PushClipRect(a0, a1, true);
    for (f32 y = oy + floorf((a0.y - oy) / tile) * tile; y < a1.y; y += tile)
        for (f32 x = ox + floorf((a0.x - ox) / tile) * tile; x < a1.x; x += tile)
            dl->AddImage((ImTextureID)(intptr_t)grain, ImVec2(x, y), ImVec2(x + tile, y + tile), ImVec2(0, 0),
                         ImVec2(1, 1), gc);
    dl->PopClipRect();
}

static bool ui_reduced_motion()
{
    BOOL animate = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0);
    return !animate;
}

// The art's opacity over the ground at x across a picture (0 its left edge, 1 its right): g_art_look.opacity at the
// right edge, eased (smoothstep) out to none `span` of the width in from it, and none left of that, so the tabs and
// the list on the left stay on the plain ground. `span` is a share of the width: g_art_look.fade_end for the window,
// and the toasts pass their own (g_art_look.toast_fade_end).
static f32 art_fade(f32 x, f32 span = g_art_look.fade_end)
{
    f32 k = (1 - x) / span;
    if (k >= 1) return 0;
    if (k < 0) k = 0;
    return g_art_look.opacity * (1 - k * k * (3 - 2 * k));
}

// The art over p0..p1, cut to fit, faded by art_fade times `alpha` (for crossfades), in ART_FADE_BANDS bands across
// whose ends the GPU blends between.
static const i32 ART_FADE_BANDS = 12;

// Cover: the picture's middle, as much of it as has the shape of a w x h window, as UVs u0..u0+u, v0..v0+v.
static void art_cover(i32 tw, i32 th, f32 w, f32 h, f32 *u0, f32 *v0, f32 *u, f32 *v)
{
    *u = 1, *v = 1;
    if (w / h > (f32)tw / th) *v = ((f32)tw / th) / (w / h);
    else *u = (w / h) / ((f32)tw / th);
    *u0 = (1 - *u) / 2, *v0 = (1 - *v) / 2;
}

static void art_draw(ImDrawList *dl, ID3D11ShaderResourceView *tex, i32 tw, i32 th, ImVec2 p0, ImVec2 p1, f32 alpha)
{
    f32 w = p1.x - p0.x, h = p1.y - p0.y;
    if (!tex || tw <= 0 || th <= 0 || w <= 0 || h <= 0 || alpha <= 0) return;
    f32 u0, v0, u, v;
    art_cover(tw, th, w, h, &u0, &v0, &u, &v);
    f32 v1 = v0 + v, start = 1 - g_art_look.fade_end;
    dl->PushTextureID((ImTextureID)(intptr_t)tex);
    dl->PrimReserve(ART_FADE_BANDS * 6, ART_FADE_BANDS * 4);
    for (i32 i = 0; i < ART_FADE_BANDS; i++) {
        f32 k[2] = {start + (1 - start) * i / ART_FADE_BANDS, start + (1 - start) * (i + 1) / ART_FADE_BANDS};
        ImU32 col[2] = {col32(COL_WHITE, alpha * art_fade(k[0])), col32(COL_WHITE, alpha * art_fade(k[1]))};
        f32 x0 = p0.x + w * k[0], x1 = p0.x + w * k[1];
        ImDrawIdx base = (ImDrawIdx)dl->_VtxCurrentIdx;
        dl->PrimWriteIdx(base), dl->PrimWriteIdx((ImDrawIdx)(base + 1)), dl->PrimWriteIdx((ImDrawIdx)(base + 2));
        dl->PrimWriteIdx(base), dl->PrimWriteIdx((ImDrawIdx)(base + 2)), dl->PrimWriteIdx((ImDrawIdx)(base + 3));
        dl->PrimWriteVtx(ImVec2(x0, p0.y), ImVec2(u0 + u * k[0], v0), col[0]);
        dl->PrimWriteVtx(ImVec2(x1, p0.y), ImVec2(u0 + u * k[1], v0), col[1]);
        dl->PrimWriteVtx(ImVec2(x1, p1.y), ImVec2(u0 + u * k[1], v1), col[1]);
        dl->PrimWriteVtx(ImVec2(x0, p1.y), ImVec2(u0 + u * k[0], v1), col[0]);
    }
    dl->PopTextureID();
}

// The window's ground as ui_art_texture drew it this frame, layer by layer over COL_BG, for ui_ground_over.
struct GroundArt { ID3D11ShaderResourceView *tex; i32 w, h; f32 alpha; };
static struct {
    ImVec2    p0, p1;
    GroundArt art[2]; // the art fading out, then the art shown
    f32       grain;  // the grain's opacity, 0 for none
} g_ground;

static void ui_art_texture(ImVec2 p0, ImVec2 p1)
{
    const Library &lib = g_app.library;
    g_ground = {};
    if (g_app.config.flat_look) return;
    const char *game = !g_app.config.side_folders && lib.game[0] ? lib.game : lib.game_count > 0 ? lib.games[0] : "";
    struct Shown { ID3D11ShaderResourceView *tex; i32 w, h; };
    static Shown now, before; // the art shown, and the one fading out
    static f64 changed = -1;
    Shown want = {};
    if (g_app.ui.screen == SCREEN_LIBRARY || g_app.ui.setup_open) want.tex = game_art_texture(game, &want.w, &want.h);
    f64 t = ImGui::GetTime();
    if (want.tex != now.tex) {
        bool instant = changed < 0 || ui_reduced_motion(); // the first art shown comes in at once
        before = instant ? Shown{} : now;
        now = want;
        changed = t;
    }
    f32 e = 1;
    if (before.tex) {
        f32 k = (f32)((t - changed) / ART_FADE_S);
        if (k >= 1) before = {};
        else {
            e = 1 - (1 - k) * (1 - k) * (1 - k); // ease out
            ui_wake(2);
        }
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    art_draw(dl, before.tex, before.w, before.h, p0, p1, 1 - e);
    art_draw(dl, now.tex, now.w, now.h, p0, p1, e);
    g_ground.p0 = p0, g_ground.p1 = p1;
    g_ground.art[0] = {before.tex, before.w, before.h, 1 - e};
    g_ground.art[1] = {now.tex, now.w, now.h, e};
    f32 shown = (now.tex ? e : 0) + (before.tex ? 1 - e : 0); // how much of the window has art: the grain's share
    if (g_art_look.grain <= 0 || shown <= 0) return;
    ID3D11ShaderResourceView *grain = art_grain_texture();
    if (!grain) return;
    g_ground.grain = g_art_look.grain * (shown > 1 ? 1 : shown);
    ImU32 gc = col32(COL_WHITE, g_ground.grain);
    const f32 tile = (f32)ART_GRAIN;
    for (f32 y = floorf(p0.y); y < p1.y; y += tile)
        for (f32 x = floorf(p0.x); x < p1.x; x += tile)
            dl->AddImage((ImTextureID)(intptr_t)grain, ImVec2(x, y), ImVec2(x + tile, y + tile), ImVec2(0, 0),
                         ImVec2(1, 1), gc);
}

// The opacity art_draw gives a layer at screen x: art_fade at its bands' ends, straight between them as the GPU
// blends.
static f32 ground_art_alpha(const GroundArt &l, f32 x)
{
    f32 w = g_ground.p1.x - g_ground.p0.x;
    if (!l.tex || l.alpha <= 0 || w <= 0) return 0;
    f32 k = (x - g_ground.p0.x) / w, start = 1 - g_art_look.fade_end, band = (1 - start) / ART_FADE_BANDS;
    if (k <= start) return 0;
    i32 i = (i32)((k - start) / band);
    if (i >= ART_FADE_BANDS) i = ART_FADE_BANDS - 1;
    f32 k0 = start + band * i, t = (k - k0) / band;
    return l.alpha * (art_fade(k0) + (art_fade(k0 + band) - art_fade(k0)) * t);
}

// The window's ground again over r0..r1 at an opacity going from a0 at its top to a1 at its bottom, so what's under
// it fades into the ground exactly: each layer (COL_BG, the art, the grain) is drawn at the opacity that leaves it
// the same share of every pixel it has in the ground, times the fade. Drawn in strips and columns small enough that
// the GPU's blending between their corners matches.
static void ui_ground_over(ImDrawList *dl, ImVec2 r0, ImVec2 r1, f32 a0, f32 a1)
{
    if (r1.x <= r0.x || r1.y <= r0.y) return;
    bool art = g_ground.art[0].tex || g_ground.art[1].tex;
    if (!art) {
        ImU32 c0 = col32(COL_BG, a0), c1 = col32(COL_BG, a1);
        dl->AddRectFilledMultiColor(r0, r1, c0, c0, c1, c1);
        return;
    }
    // Columns: split at the art's band ends and the grain's tile edges, so each has one straight piece of both
    enum { MAX_COLS = 96 };
    f32 xs[MAX_COLS];
    i32 nx = 0;
    xs[nx++] = r0.x;
    f32 gw = g_ground.p1.x - g_ground.p0.x, start = 1 - g_art_look.fade_end;
    for (i32 i = 0; i <= ART_FADE_BANDS; i++) {
        f32 x = g_ground.p0.x + gw * (start + (1 - start) * i / ART_FADE_BANDS);
        if (x > r0.x && x < r1.x && nx < MAX_COLS - 1) xs[nx++] = x;
    }
    const f32 tile = (f32)ART_GRAIN, gx = floorf(g_ground.p0.x), gy = floorf(g_ground.p0.y);
    for (f32 x = gx + tile * ceilf((r0.x - gx) / tile); x < r1.x && nx < MAX_COLS - 1; x += tile)
        if (x > r0.x) xs[nx++] = x;
    xs[nx++] = r1.x;
    for (i32 i = 1; i < nx; i++) // the two runs of edges into one
        for (i32 j = i; j > 0 && xs[j] < xs[j - 1]; j--) {
            f32 s = xs[j];
            xs[j] = xs[j - 1], xs[j - 1] = s;
        }
    i32 rows = (i32)ceilf((r1.y - r0.y) / 2); // 2 px strips
    // Layers from the bottom: 0 COL_BG, 1-2 the art, 3 the grain. For the fade `a` and the layers' own opacities
    // al[], layer i gets b[i] = a * al[i] * prod(1 - al[j], j > i) / prod(1 - b[j], j > i).
    auto betas = [&](f32 x, f32 a, f32 *b) {
        f32 al[4] = {1, ground_art_alpha(g_ground.art[0], x), ground_art_alpha(g_ground.art[1], x), g_ground.grain};
        f32 pa = 1, pb = 1;
        for (i32 i = 3; i >= 0; i--) {
            f32 w = a * al[i] * pa;
            b[i] = pb > 1e-6f ? fminf(1.f, w / pb) : 0;
            pa *= 1 - al[i];
            pb *= 1 - b[i];
        }
    };
    ID3D11ShaderResourceView *grain = g_ground.grain > 0 ? art_grain_texture() : 0;
    ImVec2 white = dl->_Data->TexUvWhitePixel;
    for (i32 layer = 0; layer < 4; layer++) {
        ID3D11ShaderResourceView *tex = 0;
        f32 u0 = 0, v0 = 0, u = 1, v = 1;
        if (layer == 1 || layer == 2) {
            const GroundArt &l = g_ground.art[layer - 1];
            if (!l.tex || l.alpha <= 0) continue;
            tex = l.tex;
            art_cover(l.w, l.h, gw, g_ground.p1.y - g_ground.p0.y, &u0, &v0, &u, &v);
        } else if (layer == 3) {
            if (!grain) continue;
            tex = grain;
        }
        if (tex) dl->PushTextureID((ImTextureID)(intptr_t)tex);
        for (i32 r = 0; r < rows; r++) {
            f32 y0 = r0.y + (r1.y - r0.y) * r / rows, y1 = r0.y + (r1.y - r0.y) * (r + 1) / rows;
            f32 fa0 = a0 + (a1 - a0) * r / rows, fa1 = a0 + (a1 - a0) * (r + 1) / rows;
            for (i32 c = 0; c + 1 < nx; c++) {
                f32 x0 = xs[c], x1 = xs[c + 1];
                if (x1 <= x0) continue;
                f32 b00[4], b10[4], b01[4], b11[4];
                betas(x0, fa0, b00), betas(x1, fa0, b10), betas(x0, fa1, b01), betas(x1, fa1, b11);
                if (b00[layer] <= 0 && b10[layer] <= 0 && b01[layer] <= 0 && b11[layer] <= 0) continue;
                u32 col = layer == 0 ? COL_BG : COL_WHITE;
                ImVec2 t00 = white, t10 = white, t11 = white, t01 = white;
                if (layer == 1 || layer == 2) {
                    f32 ka = (x0 - g_ground.p0.x) / gw, kb = (x1 - g_ground.p0.x) / gw;
                    f32 gh = g_ground.p1.y - g_ground.p0.y;
                    f32 va = v0 + v * (y0 - g_ground.p0.y) / gh, vb = v0 + v * (y1 - g_ground.p0.y) / gh;
                    t00 = ImVec2(u0 + u * ka, va), t10 = ImVec2(u0 + u * kb, va);
                    t11 = ImVec2(u0 + u * kb, vb), t01 = ImVec2(u0 + u * ka, vb);
                } else if (layer == 3) {
                    f32 tx = gx + tile * floorf(((x0 + x1) / 2 - gx) / tile);
                    f32 ty = gy + tile * floorf(((y0 + y1) / 2 - gy) / tile);
                    f32 ua = (x0 - tx) / tile, ub = (x1 - tx) / tile, va = (y0 - ty) / tile, vb = (y1 - ty) / tile;
                    t00 = ImVec2(ua, va), t10 = ImVec2(ub, va), t11 = ImVec2(ub, vb), t01 = ImVec2(ua, vb);
                }
                dl->PrimReserve(6, 4);
                ImDrawIdx base = (ImDrawIdx)dl->_VtxCurrentIdx;
                dl->PrimWriteIdx(base), dl->PrimWriteIdx((ImDrawIdx)(base + 1)), dl->PrimWriteIdx((ImDrawIdx)(base + 2));
                dl->PrimWriteIdx(base), dl->PrimWriteIdx((ImDrawIdx)(base + 2)), dl->PrimWriteIdx((ImDrawIdx)(base + 3));
                dl->PrimWriteVtx(ImVec2(x0, y0), t00, col32(col, b00[layer]));
                dl->PrimWriteVtx(ImVec2(x1, y0), t10, col32(col, b10[layer]));
                dl->PrimWriteVtx(ImVec2(x1, y1), t11, col32(col, b11[layer]));
                dl->PrimWriteVtx(ImVec2(x0, y1), t01, col32(col, b01[layer]));
            }
        }
        if (tex) dl->PopTextureID();
    }
}

// A game's window in front (game_window_in_front, looked at four times a second): the game comes first. What is
// playing keeps playing, picture and sound; otherwise nothing is decoded for show: the Timeline asks for no frames, and
// the decoder pool's idle decoders close after SPOOL_QUIET_MS. Recording goes on. Any other window in front, Rekodr's
// own too, changes nothing.
static void ui_game_front_tick()
{
    static u64 at;
    u64 now = GetTickCount64();
    if (now - at < 250) return;
    at = now;
    char exe[96];
    bool front = game_window_in_front(exe, sizeof exe);
    if (front == g_app.ui.game_front) return;
    g_app.ui.game_front = front;
    log_line("ui: %s", front ? "a game is in front: no decoding for show" : "no game in front: decoding again");
    if (front) log_line("ui: the game in front: %s", exe[0] ? exe : "(test)");
    g_scrub_quiet = front;
    AcquireSRWLockExclusive(&g_spool.lock); // the idle decoders wait again, with the quiet closing time
    WakeAllConditionVariable(&g_spool.work);
    ReleaseSRWLockExclusive(&g_spool.lock);
    if (!front) ui_wake();
}

static void ui_frame()
{
    ui_game_front_tick();
    {
        FRAME_PART("new frame");
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        uit_frame();
        ImGui::NewFrame();
    }
    ui_popups_click_through();
    live_frame();
    ImGuiContext &g = *ImGui::GetCurrentContext();
    g.DebugLogFlags = ImGuiDebugLogFlags_EventError | ImGuiDebugLogFlags_OutputToTTY |
                      (g_dev ? ImGuiDebugLogFlags_EventPopup | ImGuiDebugLogFlags_EventFocus : 0);
    ImGui::GetIO().ConfigDebugHighlightIdConflicts = is_test_copy(); // ImGui's red ID conflict box: test copies only
    if (g_dev) dev_input();

    if (ImGui::IsKeyPressed(ImGuiKey_F1, false) && !ImGui::IsPopupOpen("Help")) {
        g_app.ui.help_open = true;
        ui_wake(6); // a modal takes a few frames to open and size itself; don't wait for the mouse to move
    }

    const ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::Begin("main", 0,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleVar(2);
    g_glass = !g_app.config.flat_look;
    if (g_app.ui.setup_open || g_app.ui.development_open) {
        ui_art_texture(vp->WorkPos, ImVec2(vp->WorkPos.x + vp->WorkSize.x, vp->WorkPos.y + vp->WorkSize.y));
        setup_window();
        help_window();
        news_window();
        privacy_window();
        ImGui::End();
        goto rendered;
    }
    ui_art_texture(vp->WorkPos, ImVec2(vp->WorkPos.x + vp->WorkSize.x, vp->WorkPos.y + vp->WorkSize.y));
    static const ImGuiCol glass_cols[] = {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_Button,
                                          ImGuiCol_ButtonHovered, ImGuiCol_ButtonActive, ImGuiCol_Header,
                                          ImGuiCol_HeaderHovered, ImGuiCol_HeaderActive, ImGuiCol_ScrollbarGrab};
    if (g_glass)
        for (ImGuiCol k : glass_cols) {
            ImVec4 v = ImGui::GetStyle().Colors[k];
            v.w *= GLASS_ALPHA;
            ImGui::PushStyleColor(k, v);
        }
    top_bar(kit_px(46));
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y - kit_px(8));
    // The screen: padded content area under the top bar. Screens lay out inside it with GetContentRegionAvail. The
    // Library and Options pad themselves, right of the list each docks to the window's left edge.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, g_app.ui.screen == SCREEN_LIBRARY || g_app.ui.screen == SCREEN_OPTIONS
                                                         ? ImVec2(0, 0)
                                                         : ImVec2(kit_px(UI_GUTTER), kit_px(16)));
    ImGui::BeginChild("##screen", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    screens_left_behind(); // editor.cpp: closes the player of a screen that isn't shown any more
    switch (g_app.ui.screen) { // each screen's layout and drawing, with what it uploads and updates
    case SCREEN_LIBRARY: { FRAME_PART("library screen"); screen_library(); } break;
    case SCREEN_TIMELINE: { FRAME_PART("timeline screen"); screen_timeline(); } break;
    case SCREEN_EDITOR: { FRAME_PART("editor screen"); screen_editor(); } break;
    case SCREEN_OPTIONS: { FRAME_PART("options screen"); screen_options(); } break;
    }
    g_tl_backslash = 0; // a \ press the screen didn't take (it returned early) doesn't wait for a later one
    share_too_big_draw(); // library.cpp: Share's ways out for a clip too big for a file, under its Share button
    raw_window();         // rawui.cpp: Share raw file
    library_hover_end_frame(); // the Library cards' preview stops once no card has the mouse
    ImGui::EndChild();
    help_window();
    news_window();
    privacy_window();
    share_logs_window(); // options.cpp: Share logs, and the question after a crash
    if (g_glass) ImGui::PopStyleColor(COUNT(glass_cols));
    g_glass = false;
    ImGui::End();

rendered:
    {
        FRAME_PART("render");
        ui_popup_shadows();
        // A modal's dim is all there in the frame the modal first shows. ImGui fades it in over about 10 frames, and
        // frames stop soon after a click, so the fade would wait for the mouse to move.
        GImGui->DimBgRatio = ImGui::GetTopMostAndVisiblePopupModal() ? 1.0f : 0.0f;
        ImGui::Render();
        if (ui_fonts_tick()) { // characters it lacked are in the atlas now: draw the frame again
            uit_font_load();
            return;
        }
        uit_rendered();
        const ImVec4 bg = rgb(COL_BG);
        const f32 clear[4] = {bg.x, bg.y, bg.z, 1};
        if (g_gpu.target) { // none while the device is lost
            g_gpu.context->OMSetRenderTargets(1, &g_gpu.target, 0);
            g_gpu.context->ClearRenderTargetView(g_gpu.target, clear);
            play_render_begin();
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            play_render_end();
        }
        uit_drawn();
    }
    {
        FRAME_PART("present");
        if (g_gpu.target) gpu_check(g_gpu.swapchain->Present(1, 0), "Present");
        uit_presented();
        gpu_release_done();
    }
    g.DebugLogBuf.clear(); // already in our log (imgui_debug_print); don't let it grow
    g.DebugLogIndex.clear();
}
