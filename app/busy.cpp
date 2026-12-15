// busy.cpp: the Activity layer, how busy the player's hands are, a value each Config.busy_step_ms for the
// timeline's busy bar. Raw Input brings every key, mouse button, wheel notch and mouse move to a window of its own,
// from any app; each step's count is all that is kept, never which key and never where the mouse is. Recorded while
// Config.input_busy is on (off by default).
//
// A step's count: each key or button pressed (a held key's repeats don't count), each wheel notch, and a tenth for
// each BUSY_MOVE_US slot in which the mouse moved, so a mouse moving all the time counts 10 a second. The value kept
// is the count per second, whatever the step, so steps of any length read alike: 0 is nobody there, and a still
// mouse with hands off the keys is too.
//
// The counting and the sample math are plain functions of their arguments, on no particular thread.

static const f64 BUSY_HI = 12; // the value the bar's colours top out at
static const i64 BUSY_MOVE_US = 10000; // the mouse's moving is counted in slots this long
static const f64 BUSY_MOVE_WEIGHT = 0.1; // what a slot it moved in counts
struct BusyCount {
    i32 presses;
    i32 moved;     // the BUSY_MOVE_US slots the mouse moved in
    i64 move_slot; // the last slot it moved in, so a slot counts once
    u8  held[32];  // the keys down now (by virtual key), so a held key's repeats aren't presses
};

// One Raw Input event, at t_us
static void busy_feed(BusyCount *b, const RAWINPUT &in, i64 t_us)
{
    if (in.header.dwType == RIM_TYPEKEYBOARD) {
        const RAWKEYBOARD &k = in.data.keyboard;
        if (k.VKey == 0 || k.VKey >= 255) return; // a fake key, sent as part of another
        u8 bit = (u8)(1u << (k.VKey & 7));
        u8 &byte = b->held[k.VKey >> 3];
        if (k.Flags & RI_KEY_BREAK) byte &= (u8)~bit;
        else if (!(byte & bit)) byte |= bit, b->presses++;
    } else if (in.header.dwType == RIM_TYPEMOUSE) {
        const RAWMOUSE &m = in.data.mouse;
        static const USHORT downs[] = {RI_MOUSE_BUTTON_1_DOWN, RI_MOUSE_BUTTON_2_DOWN, RI_MOUSE_BUTTON_3_DOWN,
                                       RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_5_DOWN};
        for (USHORT d : downs) b->presses += (m.usButtonFlags & d) != 0;
        if (m.usButtonFlags & (RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL)) {
            i32 notches = abs((i32)(SHORT)m.usButtonData) / WHEEL_DELTA;
            b->presses += notches ? notches : 1;
        }
        if (m.lLastX || m.lLastY) {
            i64 slot = t_us / BUSY_MOVE_US + 1; // + 1: slot 0 is "none yet"
            if (slot != b->move_slot) b->move_slot = slot, b->moved++;
        }
    }
}

// The value of a step `span_us` long, per second to a tenth, and a fresh count for the next
static f64 busy_take(BusyCount *b, i64 span_us)
{
    f64 count = b->presses + b->moved * BUSY_MOVE_WEIGHT;
    b->presses = 0, b->moved = 0;
    if (span_us < 1000) span_us = 1000;
    return round(count * 1e6 / span_us * 10) / 10;
}

// The steps Options offers, in ms, the coarsest first; the nearest of them to `ms`
static i32 busy_step_fit(i32 ms)
{
    i32 best = BUSY_STEPS_MS[0];
    for (i32 s : BUSY_STEPS_MS)
        if (abs(s - ms) < abs(best - ms)) best = s;
    return best;
}

// A sample lasts until the next one, unless they are further apart than this (recording or counting stopped in
// between): the coarsest step, with room for a late timer
static const i64 BUSY_SAMPLE_MAX_US = 1500000;

// When sample i of `s` ends: the next one's start, or before a gap (and for the last) as long as the one before it
// lasted, and 1 s with none to go by
static i64 busy_sample_end(const LayerSample *s, i32 n, i32 i)
{
    if (i + 1 < n && s[i + 1].t_us - s[i].t_us <= BUSY_SAMPLE_MAX_US) return s[i + 1].t_us;
    i64 before = i > 0 ? s[i].t_us - s[i - 1].t_us : 0;
    return s[i].t_us + (before > 0 && before <= BUSY_SAMPLE_MAX_US ? before : 1000000);
}

// The Activity over [a, z): the samples' values weighted by how much of it each covers, over the part they cover;
// NAN when none covers any. So a stretch shorter than a sample shows that sample, and a longer one their average.
// `*i` is where to start looking; it moves on, so columns asked for left to right cost a pass in all.
static f64 busy_mean(const LayerSample *s, i32 n, i32 *i, i64 a, i64 z)
{
    while (*i < n && busy_sample_end(s, n, *i) <= a) (*i)++;
    f64 sum = 0;
    i64 cover = 0;
    for (i32 j = *i; j < n && s[j].t_us < z; j++) {
        i64 lo = s[j].t_us > a ? s[j].t_us : a, e = busy_sample_end(s, n, j), hi = e < z ? e : z;
        if (hi > lo) sum += s[j].value * (f64)(hi - lo), cover += hi - lo;
    }
    return cover ? sum / (f64)cover : NAN;
}

static struct {
    HANDLE thread;
    HWND   hwnd;
    volatile bool on;
    i32    layer;      // the layer's id
    BusyCount count;
    i64    since;      // when the step being counted began
    volatile i32 step_ms; // Config.busy_step_ms, as busy_apply last set it
    i32    timer_ms;   // the step the timer runs at
} g_busy;

static LRESULT CALLBACK busy_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_INPUT) {
        RAWINPUT in;
        UINT size = sizeof in;
        if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &in, &size, sizeof in.header) != (UINT)-1)
            busy_feed(&g_busy.count, in, now_us());
        return DefWindowProcW(h, msg, wp, lp);
    }
    if (msg == WM_TIMER) {
        if (!g_busy.on) {
            DestroyWindow(h);
            return 0;
        }
        i64 now = now_us();
        f64 v = busy_take(&g_busy.count, now - g_busy.since);
        layer_value(g_busy.layer, g_busy.since, v);
        g_busy.since = now;
        if (g_busy.timer_ms != g_busy.step_ms) {
            g_busy.timer_ms = g_busy.step_ms;
            SetTimer(h, 1, (UINT)g_busy.timer_ms, 0);
        }
        return 0;
    }
    if (msg == WM_DESTROY) {
        RAWINPUTDEVICE off[2] = {{1, 6, RIDEV_REMOVE, 0}, {1, 2, RIDEV_REMOVE, 0}};
        RegisterRawInputDevices(off, 2, sizeof off[0]);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static DWORD WINAPI busy_thread(void *)
{
    WNDCLASSW wc = {};
    wc.lpfnWndProc = busy_proc;
    wc.hInstance = GetModuleHandleW(0);
    wc.lpszClassName = L"RekodrBusy";
    RegisterClassW(&wc);
    HWND h = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, 0, wc.hInstance, 0);
    RAWINPUTDEVICE on[2] = {{1, 6, RIDEV_INPUTSINK, h}, {1, 2, RIDEV_INPUTSINK, h}}; // keyboards, mice
    if (!h || !RegisterRawInputDevices(on, 2, sizeof on[0])) {
        log_line("busy: Raw Input couldn't be opened (%d)", (int)GetLastError());
        if (h) DestroyWindow(h);
    } else {
        g_busy.hwnd = h;
        g_busy.count = {};
        g_busy.since = now_us();
        g_busy.timer_ms = g_busy.step_ms;
        SetTimer(h, 1, (UINT)g_busy.timer_ms, 0);
        log_line("busy: counting keys and the mouse, a value each %d ms", g_busy.timer_ms);
        MSG m;
        while (GetMessageW(&m, 0, 0, 0) > 0) DispatchMessageW(&m);
        log_line("busy: stopped");
    }
    g_busy.hwnd = 0;
    return 0;
}

static void busy_stop()
{
    g_busy.on = false;
    if (!g_busy.thread) return;
    if (g_busy.hwnd) PostMessageW(g_busy.hwnd, WM_CLOSE, 0, 0);
    WaitForSingleObject(g_busy.thread, 3000);
    CloseHandle(g_busy.thread);
    g_busy.thread = 0;
}

// At the recorder's start and when config.ini changes (rr_reread): counting while its switch is on.
static void busy_apply()
{
    g_busy.step_ms = busy_step_fit(g_app.config.busy_step_ms);
    if (!g_app.config.input_busy) {
        busy_stop();
        return;
    }
    g_busy.on = true;
    if (g_busy.thread) return;
    g_busy.layer = layer_register(BUSY_LAYER, LAYER_VALUE, BUSY_LABEL, "/s", 0, BUSY_HI, LAYER_THIN);
    if (g_busy.layer >= 0) g_busy.thread = CreateThread(0, 0, busy_thread, 0, 0, 0);
}
