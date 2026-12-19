// Global hotkeys ("Alt+F7" -> save 30s), held by the recorder (record.cpp) for as long as it runs, so they work
// while main is down too. Every kind of key ends as a WM_HOTKEY on the recorder's message window, whose id says which
// hotkey it is (hotkey_of):
// - keyboard keys, with any of Ctrl, Alt, Shift and Win, through RegisterHotKey;
// - the mouse's side and middle buttons ("Mouse4", "Ctrl+Mouse5"), through a low-level mouse hook. The click still
//   reaches the game;
// - controller buttons, one or held together ("PadBack+PadA"), read through XInput (Xbox and compatible pads).
// The mouse hook and the controller reads run on their own thread, and only while a hotkey uses them.
// A key or mouse hotkey also works with Shift, Ctrl or both held on top, as when sprinting or crouching in a game,
// unless those keys are a hotkey of their own (hotkeys_plan).
// Keys another program has (a second Rekodr too) are tried again every HOTKEY_RETRY_MS until they are free, and main
// hears of them: Options says so in the hotkey's row, and a popup the first time.

#include <xinput.h>
#pragma comment(lib, "xinput.lib")

struct KeyName { const char *name; u32 vk; };

static const KeyName g_key_names[] = {
    {"Space", VK_SPACE}, {"Enter", VK_RETURN}, {"Tab", VK_TAB}, {"Esc", VK_ESCAPE}, {"Backspace", VK_BACK},
    {"Insert", VK_INSERT}, {"Delete", VK_DELETE}, {"Home", VK_HOME}, {"End", VK_END}, {"PageUp", VK_PRIOR},
    {"PageDown", VK_NEXT}, {"Up", VK_UP}, {"Down", VK_DOWN}, {"Left", VK_LEFT}, {"Right", VK_RIGHT},
    {"PrintScreen", VK_SNAPSHOT}, {"Pause", VK_PAUSE}, {"ScrollLock", VK_SCROLL},
    {"Num0", VK_NUMPAD0}, {"Num1", VK_NUMPAD1}, {"Num2", VK_NUMPAD2}, {"Num3", VK_NUMPAD3}, {"Num4", VK_NUMPAD4},
    {"Num5", VK_NUMPAD5}, {"Num6", VK_NUMPAD6}, {"Num7", VK_NUMPAD7}, {"Num8", VK_NUMPAD8}, {"Num9", VK_NUMPAD9},
    {"Mouse4", VK_XBUTTON1}, {"Mouse5", VK_XBUTTON2}, {"MouseMiddle", VK_MBUTTON},
};

// Controller buttons: XInput's button bits, and the triggers past XINPUT_GAMEPAD_TRIGGER_THRESHOLD as two more.
static const u32 PAD_LT = 1u << 16, PAD_RT = 1u << 17;
static const KeyName g_pad_names[] = {
    {"PadA", XINPUT_GAMEPAD_A}, {"PadB", XINPUT_GAMEPAD_B}, {"PadX", XINPUT_GAMEPAD_X}, {"PadY", XINPUT_GAMEPAD_Y},
    {"PadLB", XINPUT_GAMEPAD_LEFT_SHOULDER}, {"PadRB", XINPUT_GAMEPAD_RIGHT_SHOULDER}, {"PadLT", PAD_LT},
    {"PadRT", PAD_RT}, {"PadBack", XINPUT_GAMEPAD_BACK}, {"PadStart", XINPUT_GAMEPAD_START},
    {"PadLS", XINPUT_GAMEPAD_LEFT_THUMB}, {"PadRS", XINPUT_GAMEPAD_RIGHT_THUMB}, {"PadUp", XINPUT_GAMEPAD_DPAD_UP},
    {"PadDown", XINPUT_GAMEPAD_DPAD_DOWN}, {"PadLeft", XINPUT_GAMEPAD_DPAD_LEFT},
    {"PadRight", XINPUT_GAMEPAD_DPAD_RIGHT},
};

struct HotkeyKeys {
    u32 mods; // MOD_NOREPEAT and any of MOD_CONTROL, MOD_ALT, MOD_SHIFT, MOD_WIN
    u32 vk;   // a keyboard key or VK_XBUTTON1, VK_XBUTTON2, VK_MBUTTON; 0 for a controller hotkey
    u32 pad;  // the controller buttons held together (g_pad_names); 0 for a key or mouse hotkey
};

static bool hotkey_is_mouse(const HotkeyKeys &k)
{
    return k.vk == VK_XBUTTON1 || k.vk == VK_XBUTTON2 || k.vk == VK_MBUTTON;
}

// "Ctrl+Alt+F9", "Shift+Mouse4" or "PadLB+PadA" -> its keys. Returns false if it isn't a combination we understand:
// one key or mouse button with any modifiers, or controller buttons alone.
static bool hotkey_parse(const char *text, HotkeyKeys *k)
{
    *k = {MOD_NOREPEAT, 0, 0};
    char buf[64];
    str_set(buf, text);
    for (char *part = strtok(buf, "+"); part; part = strtok(0, "+")) {
        part = trim(part);
        u32 pad = 0;
        for (const KeyName &p : g_pad_names)
            if (!_stricmp(part, p.name)) pad = p.vk;
        if (pad) {
            k->pad |= pad;
            continue;
        }
        if (!_stricmp(part, "Ctrl") || !_stricmp(part, "Control")) k->mods |= MOD_CONTROL;
        else if (!_stricmp(part, "Alt")) k->mods |= MOD_ALT;
        else if (!_stricmp(part, "Shift")) k->mods |= MOD_SHIFT;
        else if (!_stricmp(part, "Win")) k->mods |= MOD_WIN;
        else if (k->vk) return false; // two keys
        else if ((part[0] == 'F' || part[0] == 'f') && part[1] >= '1' && part[1] <= '9') {
            int n = atoi(part + 1);
            if (n < 1 || n > 24) return false;
            k->vk = VK_F1 + (n - 1);
        } else if (strlen(part) == 1 && isalnum((u8)part[0])) {
            k->vk = (u32)toupper((u8)part[0]);
        } else {
            for (const KeyName &n : g_key_names)
                if (!_stricmp(part, n.name)) k->vk = n.vk;
            if (!k->vk) return false;
        }
    }
    if (k->pad) return !k->vk && k->mods == MOD_NOREPEAT;
    return k->vk != 0;
}

// The name of controller buttons held together, "PadLB+PadA", in g_pad_names' order. "" for none.
static void hotkey_pad_name(u32 pad, char *out, i32 cap)
{
    out[0] = 0;
    for (const KeyName &p : g_pad_names)
        if (pad & p.vk) snprintf(out + strlen(out), cap - strlen(out), "%s%s", out[0] ? "+" : "", p.name);
}

// Whether controller buttons held together just became all held: none of a hotkey's buttons count until the last
// one goes down, and holding them fires it once.
static bool hotkey_pad_fired(u32 before, u32 now, u32 mask)
{
    return mask && (now & mask) == mask && (before & mask) != mask;
}

// The buttons held on controller `slot` (0 to 3), 0 when none is there.
static u32 hotkey_pad_read(i32 slot, bool *connected)
{
    XINPUT_STATE st = {};
    *connected = XInputGetState((DWORD)slot, &st) == ERROR_SUCCESS;
    if (!*connected) return 0;
    u32 b = st.Gamepad.wButtons;
    if (st.Gamepad.bLeftTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD) b |= PAD_LT;
    if (st.Gamepad.bRightTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD) b |= PAD_RT;
    return b;
}

// The buttons held on every controller together, for setting a hotkey's keys in Options.
static u32 hotkey_pads_now()
{
    u32 b = 0;
    for (i32 s = 0; s < XUSER_MAX_COUNT; s++) {
        bool on;
        b |= hotkey_pad_read(s, &on);
    }
    return b;
}

// Whether a hotkey's keys are held right now: its key or mouse button (modifiers aside), or all its controller
// buttons.
static bool hotkey_down(const HotkeyKeys &k)
{
    if (k.pad) return (hotkey_pads_now() & k.pad) == k.pad;
    return (GetAsyncKeyState((int)k.vk) & 0x8000) != 0;
}

// Tap or hold: a hotkey with a hold action waits after its press. Let go first and it's a tap; still held after
// HOTKEY_HOLD_MS and it's a hold, which acts then without waiting for the release.
static const u64 HOTKEY_HOLD_MS = 400;
enum HoldVerdict { HOLD_WAIT, HOLD_TAP, HOLD_HELD };
static HoldVerdict hotkey_hold_verdict(bool down, u64 held_ms)
{
    return !down ? HOLD_TAP : held_ms >= HOTKEY_HOLD_MS ? HOLD_HELD : HOLD_WAIT;
}

// ---------------------------------------------------------------------------------------------------------------
// The input thread: the mouse hook and the controller reads.

enum { INPUT_SET = WM_APP + 1 };
enum { HOTKEY_MAX = COUNT(((Config *)0)->hotkeys) };
// What Shift and Ctrl may be doing besides a hotkey's own keys: nothing first, both last
static const u32 HOTKEY_HELD[] = {0, MOD_SHIFT, MOD_CONTROL, MOD_SHIFT | MOD_CONTROL};
enum { HOTKEY_BINDS = HOTKEY_MAX * COUNT(HOTKEY_HELD) };
struct InputBind { HotkeyKeys keys; i32 index, held; }; // hotkey `index` with HOTKEY_HELD[held] on top
static struct {
    SRWLOCK   lock;
    InputBind binds[HOTKEY_BINDS]; // the mouse and controller hotkeys
    i32       count;
    HWND      target;    // gets WM_HOTKEY
    DWORD     tid;
} g_input;

static LRESULT CALLBACK hotkey_mouse_hook(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION && (wp == WM_XBUTTONDOWN || wp == WM_MBUTTONDOWN)) {
        const MSLLHOOKSTRUCT *m = (const MSLLHOOKSTRUCT *)lp;
        u32 vk = wp == WM_MBUTTONDOWN ? VK_MBUTTON : HIWORD(m->mouseData) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2;
        auto down = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
        u32 mods = MOD_NOREPEAT | (down(VK_CONTROL) ? MOD_CONTROL : 0) | (down(VK_MENU) ? MOD_ALT : 0) |
                   (down(VK_SHIFT) ? MOD_SHIFT : 0) | (down(VK_LWIN) || down(VK_RWIN) ? MOD_WIN : 0);
        AcquireSRWLockShared(&g_input.lock);
        for (i32 i = 0; i < g_input.count; i++)
            if (g_input.binds[i].keys.vk == vk && g_input.binds[i].keys.mods == mods)
                PostMessageW(g_input.target, WM_HOTKEY, (WPARAM)g_input.binds[i].index + 1, 0);
        ReleaseSRWLockShared(&g_input.lock);
    }
    return CallNextHookEx(0, code, wp, lp);
}

static DWORD WINAPI hotkey_input_thread(void *)
{
    HHOOK hook = 0;
    UINT_PTR timer = 0;
    u32 before[XUSER_MAX_COUNT] = {};
    u64 retry[XUSER_MAX_COUNT] = {}; // a slot with no controller is asked again only every 2 s: that read is slow
    MSG msg;
    PeekMessageW(&msg, 0, 0, 0, PM_NOREMOVE); // the thread's queue, before hotkeys_apply posts to it
    while (GetMessageW(&msg, 0, 0, 0) > 0) {
        if (msg.message == INPUT_SET) {
            bool mouse = false, pad = false;
            AcquireSRWLockShared(&g_input.lock);
            for (i32 i = 0; i < g_input.count; i++) {
                mouse |= hotkey_is_mouse(g_input.binds[i].keys);
                pad |= g_input.binds[i].keys.pad != 0;
            }
            ReleaseSRWLockShared(&g_input.lock);
            if (mouse && !hook) hook = SetWindowsHookExW(WH_MOUSE_LL, hotkey_mouse_hook, GetModuleHandleW(0), 0);
            if (!mouse && hook) UnhookWindowsHookEx(hook), hook = 0;
            if (pad && !timer) timer = SetTimer(0, 0, 16, 0);
            if (!pad && timer) KillTimer(0, timer), timer = 0;
            if (mouse && !hook) log_line("hotkeys: couldn't watch the mouse (%d)", (int)GetLastError());
        } else if (msg.message == WM_TIMER) {
            u64 now = GetTickCount64();
            for (i32 s = 0; s < XUSER_MAX_COUNT; s++) {
                if (now < retry[s]) continue;
                bool on;
                u32 b = hotkey_pad_read(s, &on);
                if (!on) retry[s] = now + 2000;
                AcquireSRWLockShared(&g_input.lock);
                for (i32 i = 0; i < g_input.count; i++)
                    if (hotkey_pad_fired(before[s], b, g_input.binds[i].keys.pad))
                        PostMessageW(g_input.target, WM_HOTKEY, (WPARAM)g_input.binds[i].index + 1, 0);
                ReleaseSRWLockShared(&g_input.lock);
                before[s] = b;
            }
        }
    }
    return 0;
}

// Hands the input thread its mouse and controller hotkeys (none: it stops watching).
static void hotkey_input_set(const InputBind *binds, i32 n, HWND hwnd)
{
    AcquireSRWLockExclusive(&g_input.lock);
    if (n) memcpy(g_input.binds, binds, n * sizeof binds[0]);
    g_input.count = n;
    g_input.target = hwnd;
    bool start = n && !g_input.tid;
    ReleaseSRWLockExclusive(&g_input.lock);
    if (start) {
        HANDLE t = CreateThread(0, 0, hotkey_input_thread, 0, 0, &g_input.tid);
        if (t) CloseHandle(t);
        else g_input.tid = 0;
    }
    // The thread may not have its queue yet: then it reads the binds as it starts its loop
    for (i32 i = 0; i < 50 && g_input.tid && !PostThreadMessageW(g_input.tid, INPUT_SET, 0, 0); i++) Sleep(2);
}

// A bind's id as a Windows hotkey, and the hotkey a WM_HOTKEY's id is of: -1 for hotkeys_retry's
enum { HOTKEY_TRY_ID = HOTKEY_BINDS + 1 };
static i32 hotkey_id(const InputBind &b) { return b.held * HOTKEY_MAX + b.index + 1; }
static i32 hotkey_of(WPARAM id) { return id < 1 || id > HOTKEY_BINDS ? -1 : ((i32)id - 1) % HOTKEY_MAX; }

static bool hotkey_same(const HotkeyKeys &a, const HotkeyKeys &b)
{
    return a.vk == b.vk && a.mods == b.mods && a.pad == b.pad;
}

// Every combination that presses one of the hotkeys that work while `game` is played, into `out` (HOTKEY_BINDS): each
// one's own keys first, then those with Shift or Ctrl held on top, then with both. Own keys always win, and the fewer
// held on top the better: with F6 and Shift+F6 set, Ctrl+Shift+F6 is Shift+F6's. Returns how many.
static i32 hotkeys_plan(const Config &c, const char *game, InputBind *out)
{
    i32 n = 0;
    for (i32 held = 0; held < COUNT(HOTKEY_HELD); held++)
        for (i32 i = 0; i < c.hotkey_count; i++) {
            InputBind b = {{}, i, held};
            HotkeyKeys &k = b.keys;
            if (!hotkey_active(c, i, game) || !hotkey_parse(c.hotkeys[i].keys.s, &k)) continue;
            u32 more = HOTKEY_HELD[held];
            if (more && (k.pad || (k.mods & more))) continue;
            // Never Ctrl on a letter or digit: Ctrl+C is every program's copy, and AltGr+E, which is Ctrl+Alt+E to
            // Windows, types a character
            bool types = (k.vk >= '0' && k.vk <= '9') || (k.vk >= 'A' && k.vk <= 'Z');
            if ((more & MOD_CONTROL) && types) continue;
            k.mods |= more;
            bool had = false;
            for (i32 j = 0; j < n; j++) had |= hotkey_same(out[j].keys, k);
            if (had && (more || !(k.pad || hotkey_is_mouse(k)))) continue;
            out[n++] = b;
        }
    return n;
}

// Windows' own, but for the tests, which take no key of this PC
static decltype(&RegisterHotKey) g_hotkey_take = RegisterHotKey;
static decltype(&UnregisterHotKey) g_hotkey_free = UnregisterHotKey;
static i32 g_hotkeys_ours[HOTKEY_BINDS], g_hotkeys_ours_count; // the ids Windows gave

// The hotkeys whose keys another program has. One for a game that isn't played keeps its last answer.
static const u64 HOTKEY_RETRY_MS = 3000, HOTKEY_REFUSED_MS = 2000; // still refused that long after, main hears of it
struct HotkeyRefused { HotkeyKeys keys; Str64 text; u64 since, last; }; // the first time refused and the latest
static struct {
    HotkeyRefused k[HOTKEY_MAX];
    i32           count;
    u64           tried; // the last retry
} g_hotkeys_refused;

static void hotkey_refused_drop(i32 i)
{
    g_hotkeys_refused.k[i] = g_hotkeys_refused.k[--g_hotkeys_refused.count];
}

static void hotkey_refused_set(const HotkeyKeys &k, const char *text, bool refused, DWORD err)
{
    i32 i = 0;
    while (i < g_hotkeys_refused.count && !hotkey_same(g_hotkeys_refused.k[i].keys, k)) i++;
    if (i < g_hotkeys_refused.count) {
        if (!refused) {
            log_line("hotkey %s: the other program let go of it", text);
            hotkey_refused_drop(i);
        } else {
            g_hotkeys_refused.k[i].last = GetTickCount64();
        }
        return;
    }
    if (!refused || i == HOTKEY_MAX) return;
    log_line("hotkey %s: taken by another program (%lu)", text, err);
    HotkeyRefused &r = g_hotkeys_refused.k[g_hotkeys_refused.count++];
    r = {k};
    r.since = r.last = GetTickCount64();
    str_set(r.text.s, text);
}

// Drops every hotkey (while Options sets one's keys, so pressing them doesn't fire the old one).
static void hotkeys_clear(HWND hwnd)
{
    for (i32 i = 0; i < g_hotkeys_ours_count; i++) g_hotkey_free(hwnd, g_hotkeys_ours[i]);
    g_hotkeys_ours_count = 0;
    hotkey_input_set(0, 0, hwnd);
}

// Re-registers the hotkeys that work while `game` (lower case, "" for none) is played (hotkey_active): call after
// Options changes them and when the game in front changes.
static void hotkeys_apply(const Config &c, HWND hwnd, const char *game)
{
    hotkeys_clear(hwnd);
    InputBind plan[HOTKEY_BINDS], binds[HOTKEY_BINDS];
    i32 n = 0, planned = hotkeys_plan(c, game, plan);
    bool works[HOTKEY_MAX] = {};
    // What's set is logged when it differs from the last time, not on every apply
    static char told[4096];
    char now[4096];
    i32 nl = 0;
    now[0] = 0;
    for (i32 i = 0; i < c.hotkey_count; i++) {
        HotkeyKeys k;
        if (hotkey_active(c, i, game) && !hotkey_parse(c.hotkeys[i].keys.s, &k))
            log_line("hotkey %s: not a key combination", c.hotkeys[i].keys.s);
    }
    for (i32 p = 0; p < planned; p++) {
        const InputBind &b = plan[p];
        i32 i = b.index;
        if (b.keys.pad || hotkey_is_mouse(b.keys)) binds[n++] = b;
        else if (b.held && !works[i]) continue;
        else {
            bool got = g_hotkey_take(hwnd, hotkey_id(b), b.keys.mods, b.keys.vk) != 0;
            DWORD err = got ? 0 : GetLastError();
            // With Shift or Ctrl on top another program may have them: the hotkey itself works all the same
            if (got || !b.held) hotkey_refused_set(b.keys, c.hotkeys[i].keys.s, !got, err);
            if (!got) continue;
            g_hotkeys_ours[g_hotkeys_ours_count++] = hotkey_id(b);
            works[i] = true;
        }
        if (!b.held && nl < (i32)sizeof now)
            nl += snprintf(now + nl, sizeof now - nl, "%s%s -> %s", nl ? ", " : "", c.hotkeys[i].keys.s,
                           c.hotkeys[i].action.s);
    }
    for (i32 r = g_hotkeys_refused.count - 1; r >= 0; r--) { // no hotkey's keys any more
        bool set = false;
        for (i32 i = 0; i < c.hotkey_count; i++) {
            HotkeyKeys k;
            set |= hotkey_parse(c.hotkeys[i].keys.s, &k) && hotkey_same(k, g_hotkeys_refused.k[r].keys);
        }
        if (!set) hotkey_refused_drop(r);
    }
    if (strcmp(now, told)) {
        log_line("hotkeys: %s", now[0] ? now : "none");
        str_set(told, now);
    }
    hotkey_input_set(binds, n, hwnd);
}

// Tries the refused keys again, now and then. The hotkeys that work are left alone until there is one to take.
static void hotkeys_retry(const Config &c, HWND hwnd, const char *game, u64 now_ms)
{
    if (!g_hotkeys_refused.count || now_ms - g_hotkeys_refused.tried < HOTKEY_RETRY_MS) return;
    g_hotkeys_refused.tried = now_ms;
    bool freed = false;
    for (i32 i = g_hotkeys_refused.count - 1; i >= 0; i--) {
        HotkeyRefused r = g_hotkeys_refused.k[i];
        if (!g_hotkey_take(hwnd, HOTKEY_TRY_ID, r.keys.mods, r.keys.vk)) {
            g_hotkeys_refused.k[i].last = now_ms;
            continue;
        }
        g_hotkey_free(hwnd, HOTKEY_TRY_ID); // a press meanwhile runs nothing
        hotkey_refused_set(r.keys, r.text.s, false, 0);
        freed = true;
    }
    if (freed) hotkeys_apply(c, hwnd, game);
}

// The refused keys for main, a tab between them. False until each was refused again HOTKEY_REFUSED_MS or more after the
// first time: one may be let go at once, as when a program is started again.
static bool hotkeys_refused_text(char *out, i32 cap)
{
    out[0] = 0;
    i32 n = 0;
    for (i32 i = 0; i < g_hotkeys_refused.count; i++) {
        const HotkeyRefused &r = g_hotkeys_refused.k[i];
        if (r.last < r.since + HOTKEY_REFUSED_MS) return false;
        if (n + (i32)strlen(r.text.s) + 2 <= cap) n += snprintf(out + n, cap - n, "%s%s", n ? "\t" : "", r.text.s);
    }
    return true;
}

// Main's side: the refused keys as the recorder last told them, and those a popup has told the player about.
static struct {
    HotkeyKeys refused[HOTKEY_MAX], told[32];
    i32        refused_count, told_count;
} g_hotkeys_main;

static bool hotkey_refused(const HotkeyKeys &k)
{
    for (i32 i = 0; i < g_hotkeys_main.refused_count; i++)
        if (hotkey_same(g_hotkeys_main.refused[i], k)) return true;
    return false;
}

// The recorder's list is here. The popup's title, "" when every one in it was told in this run.
static void hotkeys_refused_told(const char *list, char *title, i32 cap)
{
    char text[512], first[64] = "";
    str_set(text, list);
    i32 fresh = 0;
    g_hotkeys_main.refused_count = 0;
    for (char *p = text; *p && g_hotkeys_main.refused_count < HOTKEY_MAX;) {
        char *next = p + strcspn(p, "\t");
        if (*next) *next++ = 0;
        HotkeyKeys k;
        if (hotkey_parse(p, &k)) {
            g_hotkeys_main.refused[g_hotkeys_main.refused_count++] = k;
            bool told = false;
            for (i32 i = 0; i < g_hotkeys_main.told_count; i++) told |= hotkey_same(g_hotkeys_main.told[i], k);
            if (!told && g_hotkeys_main.told_count < COUNT(g_hotkeys_main.told)) {
                g_hotkeys_main.told[g_hotkeys_main.told_count++] = k;
                if (!fresh++) str_set(first, p);
            }
        }
        p = next;
    }
    if (!fresh) title[0] = 0;
    else if (fresh == 1) snprintf(title, cap, "%s doesn't work", first);
    else snprintf(title, cap, "%d hotkeys don't work", fresh);
}

#define TIMER_HOLD 2 // while a hotkey with a hold action is down: tap or hold

// The hotkey whose keys are down, while it's not yet known whether it's a tap or a hold.
// at_us: when it was pressed, kept until the next one.
static struct { i32 index = -1; u64 since; i64 at_us; HotkeyKeys keys; } g_hotkey_hold;

// Hotkey i was pressed at at_us (its WM_HOTKEY): the action to run now, or 0. One with a hold action waits to be told
// apart from a tap: hotkey_hold_tick, on hwnd's TIMER_HOLD, gives its action then.
static const char *hotkey_pressed(HWND hwnd, const Config &c, i32 i, i64 at_us)
{
    if (i < 0 || i >= c.hotkey_count || g_hotkey_hold.index >= 0) return 0; // still telling the last press apart
    const Hotkey &h = c.hotkeys[i];
    if (!h.hold.s[0] || !hotkey_parse(h.keys.s, &g_hotkey_hold.keys)) return h.action.s;
    g_hotkey_hold.index = i;
    g_hotkey_hold.since = GetTickCount64();
    g_hotkey_hold.at_us = at_us;
    SetTimer(hwnd, TIMER_HOLD, 15, 0);
    return 0;
}

// TIMER_HOLD: the held hotkey's action once it is known to be a tap or a hold, else 0.
static const char *hotkey_hold_tick(HWND hwnd, const Config &c)
{
    i32 i = g_hotkey_hold.index;
    HoldVerdict v = i < 0 || i >= c.hotkey_count
                        ? HOLD_TAP
                        : hotkey_hold_verdict(hotkey_down(g_hotkey_hold.keys), GetTickCount64() - g_hotkey_hold.since);
    if (v == HOLD_WAIT) return 0;
    KillTimer(hwnd, TIMER_HOLD);
    g_hotkey_hold.index = -1;
    if (i < 0 || i >= c.hotkey_count) return 0;
    const Hotkey &h = c.hotkeys[i];
    log_line("hotkey %s %s", h.keys.s, v == HOLD_HELD ? "held" : "tapped");
    return v == HOLD_HELD ? h.hold.s : h.action.s;
}
