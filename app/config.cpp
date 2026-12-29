// Folders and settings. Settings live in a plain `key = value` text file (settings.txt), written whenever Options
// changes something. Unknown keys are ignored, missing keys keep their defaults.
//
// REKODR_HOME (for development and tests) moves every folder Rekodr uses under that one folder, so a test copy
// never touches the real settings, buffer or clips.

// A test copy (REKODR_HOME) leaves the hotkeys and Windows' Run list to the real Rekodr.
static bool is_test_copy() { return test_home_hash() != 0; }

// A test copy makes no sound of its own: no event or picked sound, no mic test playback, no sound device for Play, no
// alert sound from a message box, and nothing opened in another program but a folder. With REKODR_SOUND=1 (the dev
// window) it plays only what the user starts there (sound_by_user); event sounds stay off.
static bool sound_switch()
{
    char want[4];
    return GetEnvironmentVariableA("REKODR_SOUND", want, sizeof want) == 1 && want[0] == '1';
}

static bool test_silent() { return is_test_copy() && !sound_switch(); }

// A driven test (uitest) is running: no input counts as the user's
static volatile bool g_driven;

// Whether this process's window is the one in front
static bool sound_in_front()
{
    HWND w = GetForegroundWindow();
    DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}

// Whether a sound starting now comes from the user's own input: always in the real Rekodr. In a test copy only with
// REKODR_SOUND=1, its window in front, input in the last SOUND_INPUT_MS and no driven test running, so nothing a
// script or a test does there is heard.
static const DWORD SOUND_INPUT_MS = 1500;
static bool sound_by_user()
{
    if (!is_test_copy()) return true;
    if (!sound_switch() || g_driven || !sound_in_front()) return false;
    LASTINPUTINFO li = {sizeof li};
    return GetLastInputInfo(&li) && GetTickCount() - li.dwTime < SOUND_INPUT_MS;
}

// A test copy run off screen (REKODR_MONITOR=off) shows nothing on the monitors: its window, toasts and installer
// window go past every monitor (off_screen_area), it asks nothing in a message box, it has no tray icon, and what it
// would open in another program (Explorer, a browser, a player or editor, a file picker) is logged, not opened.
static bool off_screen()
{
    char want[8];
    return is_test_copy() && GetEnvironmentVariableA("REKODR_MONITOR", want, sizeof want) == 3 && !strcmp(want, "off");
}

// A monitor-sized place far past the right edge of any desktop, where an off-screen test copy's windows go: drawn
// (a test can read them back), seen by no one. It is the same whatever monitors there are, as they can change while the
// copy runs (Remote Desktop comes or goes). Below 32767: window messages carry places in 16 bits.
static const i32 OFF_SCREEN_X = 20000;
static RECT off_screen_area() { return {OFF_SCREEN_X, 0, OFF_SCREEN_X + 3840, 2400}; }

// For the window procedures of the main window, the toasts and the installer: an off-screen one stays there, whoever
// moves it. Windows does so itself when the monitors or their scale change. A move that doesn't ask first
// (SWP_NOSENDCHANGING) is taken back. -32000 is where Windows puts a minimised one.
static void off_screen_hold(UINT msg, LPARAM lp)
{
    if ((msg != WM_WINDOWPOSCHANGING && msg != WM_WINDOWPOSCHANGED) || !off_screen()) return;
    WINDOWPOS *p = (WINDOWPOS *)lp;
    if ((p->flags & SWP_NOMOVE) || p->x >= OFF_SCREEN_X || p->x == -32000) return;
    if (msg == WM_WINDOWPOSCHANGING) p->x = OFF_SCREEN_X;
    else SetWindowPos(p->hwnd, 0, OFF_SCREEN_X, p->y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// ShellExecute's "open", but an off-screen test copy only logs it and answers as if it opened, and any other test
// copy opens only folders unless the user asked: just now (sound_by_user), or `asked` for an open that goes on
// with something the user started (a Cloudflare sign-in's pages): a player, a browser or an editor could make a
// sound
static INT_PTR shell_execute(const wchar_t *file, const wchar_t *args, const wchar_t *dir, int show, bool asked = false)
{
    if (off_screen()) {
        log_line("off screen: not opening %ls", file);
        return 33;
    }
    DWORD attr = GetFileAttributesW(file);
    if (!asked && !sound_by_user() && (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))) {
        log_line("test copy, silent: not opening %ls", file);
        return 33;
    }
    return (INT_PTR)ShellExecuteW(0, L"open", file, args, dir, show);
}

// Whether this Rekodr may delete `path`: a test copy only inside its home or the temp folder, where its tests make
// their folders (not %TEMP%\Rekodr, the real Rekodr's); the real Rekodr anywhere.
static bool test_copy_owns(const wchar_t *path)
{
    if (!is_test_copy()) return true;
    wchar_t home[MAX_PATH] = {}, temp[MAX_PATH] = {}, real_temp[MAX_PATH], full[MAX_PATH];
    GetEnvironmentVariableW(L"REKODR_HOME", home, MAX_PATH);
    GetTempPathW(MAX_PATH, temp);
    swprintf(real_temp, MAX_PATH, L"%s" APP_NAME, temp);
    DWORD n = GetFullPathNameW(path, MAX_PATH, full, 0);
    if (!n || n >= MAX_PATH) return false;
    auto within = [&](const wchar_t *top) {
        size_t k = wcslen(top);
        while (k && (top[k - 1] == L'\\' || top[k - 1] == L'/')) k--;
        return k && !_wcsnicmp(full, top, k) && (!full[k] || full[k] == L'\\');
    };
    return within(home) || (within(temp) && !within(real_temp));
}

// tests.exe's AsRealCopy: this thread builds captures as the real Rekodr does, while its folders and names stay the
// test copy's.
static thread_local bool t_real_capture;

// A test copy started with REKODR_HOME, REKODR_TEST and REKODR_BENCH_SCREEN=1 records the screen as the real Rekodr
// does (into its own home), for measuring what recording costs a game. Nothing else turns it on.
static bool bench_screen()
{
    wchar_t v[8] = {};
    return is_test_copy() && GetEnvironmentVariableW(L"REKODR_TEST", 0, 0) &&
           GetEnvironmentVariableW(L"REKODR_BENCH_SCREEN", v, COUNT(v)) == 1 && v[0] == L'1';
}

// A test copy started with REKODR_HOME, REKODR_TEST and REKODR_TEST_SOUND=1 records sound as the real Rekodr does
// (apps and the mic, into its own home), for testing the sound rows live. Nothing else turns it on.
static bool test_sound()
{
    wchar_t v[8] = {};
    return is_test_copy() && GetEnvironmentVariableW(L"REKODR_TEST", 0, 0) &&
           GetEnvironmentVariableW(L"REKODR_TEST_SOUND", v, COUNT(v)) == 1 && v[0] == L'1';
}

// With REKODR_TEST_SOUND_PID=<pid>[,<pid>...] too, that copy records the sound of those processes only: no other app
// and no mic, so a live test hears only the players it started. Returns how many there are (at most `cap`, in
// `pids`), 0 when it isn't set.
static i32 test_sound_pids(u32 *pids, i32 cap)
{
    wchar_t v[128] = {};
    if (!test_sound() || !GetEnvironmentVariableW(L"REKODR_TEST_SOUND_PID", v, COUNT(v))) return 0;
    i32 n = 0;
    for (wchar_t *p = v; *p && n < cap;) {
        wchar_t *end;
        u32 pid = (u32)wcstoul(p, &end, 10);
        if (end == p) break;
        if (pid) pids[n++] = pid;
        p = *end == L',' ? end + 1 : end;
    }
    return n;
}

static bool pid_listed(const u32 *pids, i32 n, u32 pid)
{
    for (i32 i = 0; i < n; i++)
        if (pids[i] == pid) return true;
    return false;
}

// A test copy started with REKODR_HOME, REKODR_TEST and REKODR_TEST_GPU acts as if parts of its GPUs were missing,
// so each fallback can be tried on a PC that has them. REKODR_TEST_GPU is a comma list of:
//   nvenc, amf, qsv       that encoder is missing: its test encode fails, and so does every open of it
//   nvenc-run, amf-run, qsv-run   that encoder passes its test encode, then fails each recording a second in
//   gpudecode             nothing decodes on the GPU: every decoder gives frames in memory
//   av1decode             no GPU decodes AV1
//   window                Windows gives the window no graphics device
//   adapter=N             FFmpeg's D3D11 work (test encodes, recording, decoding) runs on DXGI adapter N
// With it set, the test picture goes to a GPU encoder as the screen does, as a texture. Nothing else turns it on.
// `what` "" asks whether it's set at all; a `value` takes the number after "=".
static bool test_gpu(const char *what, i32 *value = 0)
{
    char v[256] = {};
    if (!is_test_copy() || !GetEnvironmentVariableW(L"REKODR_TEST", 0, 0)) return false;
    DWORD n = GetEnvironmentVariableA("REKODR_TEST_GPU", v, sizeof v);
    if (!n || n >= sizeof v) return false;
    if (!what[0]) return true;
    size_t len = strlen(what);
    for (char *p = v; p && *p;) {
        char *end = strchr(p, ',');
        if (end) *end++ = 0;
        while (*p == ' ') p++;
        if (!strncmp(p, what, len) && (!p[len] || p[len] == ' ' || (value && p[len] == '='))) {
            if (value) *value = p[len] == '=' ? atoi(p + len + 1) : 0;
            return true;
        }
        p = end;
    }
    return false;
}

// The REKODR_TEST_GPU key of a GPU encoder's FFmpeg name ("h264_amf" -> "amf"); 0 for the CPU's.
static const char *test_gpu_encoder_key(const char *encoder)
{
    static const char *const keys[3] = {"nvenc", "amf", "qsv"};
    const char *u = strrchr(encoder, '_');
    for (const char *k : keys)
        if (u && !strcmp(u + 1, k)) return k;
    return 0;
}

// Whether REKODR_TEST_GPU makes `encoder` (an FFmpeg name) missing, or makes it fail a second into each recording
static bool test_gpu_encoder_missing(const char *encoder)
{
    const char *k = test_gpu_encoder_key(encoder);
    return k && test_gpu(k);
}

static bool test_gpu_encoder_breaks(const char *encoder)
{
    const char *k = test_gpu_encoder_key(encoder);
    char run[16];
    snprintf(run, sizeof run, "%s-run", k ? k : "");
    return k && test_gpu(run);
}

// With REKODR_TEST_FRONT=<exe name>, a test copy's watcher takes that program, while it runs, as the one in front,
// whatever window has the focus: a live test of Games only switches what's "in front" by starting and ending a
// program, never by taking the focus. 0 when it isn't set.
static const char *test_front_exe()
{
    static char exe[64];
    wchar_t v[64] = {};
    if (!is_test_copy() || !GetEnvironmentVariableW(L"REKODR_TEST_FRONT", v, COUNT(v))) return 0;
    WideCharToMultiByte(CP_UTF8, 0, v, -1, exe, sizeof exe, 0, 0);
    return exe;
}

// Whether a test copy's capture rules hold on this thread: only its test picture, no screen, window or camera
// (the screen with bench_screen).
static bool test_picture_only() { return is_test_copy() && !t_real_capture && !bench_screen(); }

// Whether Rekodr records video at all: a test copy only with `test_record = true`, and then only a made-up picture
// (video_source_allowed). A test copy records no sound, whatever its settings, unless started with test_sound
// (audio_client_open). Game detection and the rest still run.
static bool capture_allowed(const Config &c) { return !test_picture_only() || c.test_record; }

// Whether video may come from `source` (an FFmpeg filter graph or input format): in a test copy (REKODR_HOME) only a
// made-up picture (testsrc, testsrc2, color), whatever its flags or settings; never a window or a camera, and a
// monitor only with bench_screen.
static bool video_source_allowed(const char *source)
{
    if (!strncmp(source, "testsrc", 7) || !strncmp(source, "color=", 6)) return true;
    if (bench_screen() && !t_real_capture)
        return !strncmp(source, "gfxcapture=hmonitor=", 20) || !strncmp(source, "ddagrab", 7);
    return !test_picture_only();
}

// The local folder (Paths.local_dir) from the environment alone, for a process that doesn't run paths_init.
static Path local_dir_from_env()
{
    Path p = {};
    wchar_t home[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"REKODR_HOME", home, MAX_PATH) && home[0]) {
        swprintf(p.s, MAX_PATH, L"%s\\local", home);
    } else {
        test_home_needed();
        wchar_t *local = 0;
        SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, 0, &local);
        swprintf(p.s, MAX_PATH, L"%s\\" APP_NAME, local ? local : L".");
        CoTaskMemFree(local);
    }
    return p;
}

static void paths_init(Paths *p)
{
    wchar_t home[MAX_PATH] = {};
    p->local_dir = local_dir_from_env();
    if (GetEnvironmentVariableW(L"REKODR_HOME", home, MAX_PATH) && home[0]) {
        swprintf(p->config_dir.s, MAX_PATH, L"%s\\config", home);
        swprintf(p->link_dir.s, MAX_PATH, L"%s\\link", home);
    } else {
        test_home_needed();
        wchar_t *roaming = 0;
        SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, 0, &roaming);
        swprintf(p->config_dir.s, MAX_PATH, L"%s\\" APP_NAME, roaming ? roaming : L".");
        CoTaskMemFree(roaming);
        wchar_t temp[MAX_PATH];
        GetTempPathW(MAX_PATH, temp); // ends in a backslash
        swprintf(p->link_dir.s, MAX_PATH, L"%s" APP_NAME L"\\link", temp);
    }
    p->settings = path_join(p->config_dir, L"settings.txt");
    SHCreateDirectoryExW(0, p->config_dir.s, 0);
    SHCreateDirectoryExW(0, p->local_dir.s, 0);
    log_open(p->local_dir, L"rekodr-native");
}

// The card styles, in r2/pages.cpp.
static i32 embed_style_find(const char *id);
static const char *embed_style_id(i32 style);

// A folder as typed in another app's settings, made plain: backslashes, none at the end, no spaces around it
static void watch_tidy(wchar_t *p)
{
    for (wchar_t *s = p; *s; s++)
        if (*s == L'/') *s = L'\\';
    size_t n = wcslen(p);
    while (n && (p[n - 1] == L' ' || p[n - 1] == L'\\')) p[--n] = 0;
    if (n == 2 && p[1] == L':') wcscat(p, L"\\"); // a drive's root keeps its slash
}

// Adds folder `p` to `out` (with `from`, the app that saves there) unless it's there already or isn't a folder
static void watch_found_add(Path *out, const char **from, i32 *n, i32 max, const wchar_t *p, const char *app)
{
    Path d = {};
    wcsncpy_s(d.s, p, _TRUNCATE);
    watch_tidy(d.s);
    DWORD a = GetFileAttributesW(d.s);
    if (!d.s[0] || a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || *n == max) return;
    for (i32 i = 0; i < *n; i++)
        if (!_wcsicmp(out[i].s, d.s)) return;
    out[*n] = d;
    if (from) from[*n] = app;
    (*n)++;
}

// The folders other recorders on this PC save to, which exist: OBS's recording folders (each profile's basic.ini),
// ShadowPlay's (the NVIDIA app's registry value) and Game Bar's Captures. Returns how many; `from` gets each one's
// app name.
static i32 watch_found(Path *out, const char **from, i32 max)
{
    i32 n = 0;
    wchar_t appdata[MAX_PATH];
    if (GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH)) {
        Path profiles = {};
        swprintf(profiles.s, MAX_PATH, L"%s\\obs-studio\\basic\\profiles", appdata);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(path_join(profiles, L"*").s, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
                FILE *f = _wfopen(path_join(path_join(profiles, fd.cFileName), L"basic.ini").s, L"rb");
                if (!f) continue;
                char line[1024];
                while (fgets(line, sizeof line, f)) {
                    char *v = 0;
                    if (!strncmp(line, "FilePath=", 9)) v = line + 9;
                    else if (!strncmp(line, "RecFilePath=", 12)) v = line + 12;
                    else if (!strncmp(line, "FFFilePath=", 11)) v = line + 11;
                    if (!v) continue;
                    // OBS writes a backslash as two; the line ends with its newline
                    char *w = v;
                    for (char *r = v; *r && *r != '\r' && *r != '\n'; r++) {
                        if (*r == '\\' && r[1] == '\\') r++;
                        *w++ = *r;
                    }
                    *w = 0;
                    wchar_t p[MAX_PATH];
                    utf8_to_wide(v, p, MAX_PATH); // watch_tidy drops spaces at the end
                    watch_found_add(out, from, &n, max, p, "OBS");
                }
                fclose(f);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    wchar_t sp[MAX_PATH] = {};
    DWORD bytes = sizeof sp - sizeof sp[0];
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\NVIDIA Corporation\\Global\\ShadowPlay\\NVSPCAPS", L"DefaultPathW",
                     RRF_RT_REG_BINARY, 0, sp, &bytes) == ERROR_SUCCESS)
        watch_found_add(out, from, &n, max, sp, "ShadowPlay");
    wchar_t *videos = 0;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, 0, &videos))) {
        Path cap = {};
        swprintf(cap.s, MAX_PATH, L"%s\\Captures", videos);
        watch_found_add(out, from, &n, max, cap.s, "Game Bar");
    }
    CoTaskMemFree(videos);
    return n;
}

// Where clips and sessions go until the player picks: <Videos>\Rekodr, or a test copy's <REKODR_HOME>\Rekodr
static Path config_default_save_dir()
{
    Path p = {};
    wchar_t home[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"REKODR_HOME", home, MAX_PATH) && home[0]) {
        swprintf(p.s, MAX_PATH, L"%s\\" APP_NAME, home);
    } else {
        wchar_t *videos = 0;
        SHGetKnownFolderPath(FOLDERID_Videos, 0, 0, &videos);
        swprintf(p.s, MAX_PATH, L"%s\\" APP_NAME, videos ? videos : L".");
        CoTaskMemFree(videos);
    }
    return p;
}

// The buffer's fallback folder, while the drive of the one set is missing (config_buffer_follow): <local>\buffer, or
// <REKODR_HOME>\buffer in a test copy.
static Path config_default_buffer_dir(const Paths &paths)
{
    wchar_t home[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"REKODR_HOME", home, MAX_PATH) || !home[0]) return path_join(paths.local_dir, L"buffer");
    Path p = {};
    swprintf(p.s, MAX_PATH, L"%s\\buffer", home);
    return p;
}

// Where the buffer goes for a save folder: a plain "buffer" folder in it, beside Clips and Sessions, on whatever drive
// it is, so the space the buffer takes is on the drive picked for the footage and can be seen there. A save folder on
// no drive letter (a network share) keeps the buffer in the fallback folder.
static Path config_buffer_in(const Path &save, const Paths &paths)
{
    return save.s[0] && save.s[1] == L':' ? path_join(save, L"buffer") : config_default_buffer_dir(paths);
}

// Whether a folder's drive is there. A path that isn't on a drive letter counts as there.
static bool buffer_drive_present(const Path &dir)
{
    if (dir.s[1] != L':') return true;
    wchar_t root[4] = {dir.s[0], L':', L'\\', 0};
    return GetDriveTypeW(root) != DRIVE_NO_ROOT_DIR;
}

// The buffer records into the Buffer folder setting while its drive is there, and into def while it isn't (an
// unplugged USB drive): buffer_dir is the folder in use, buffer_want holds the setting meanwhile, and the setting
// takes over again when its drive is back. Returns whether buffer_dir changed.
static bool config_buffer_follow(Config *c, const Path &def, bool (*present)(const Path &))
{
    Path want = c->buffer_want.s[0] ? c->buffer_want : c->buffer_dir;
    bool there = present(want);
    const Path &use = there ? want : def;
    if (!_wcsicmp(use.s, c->buffer_dir.s)) return false;
    char want8[MAX_PATH * 3], use8[MAX_PATH * 3];
    wide_to_utf8(want.s, want8, sizeof want8);
    wide_to_utf8(use.s, use8, sizeof use8);
    if (there) log_line("buffer: %s is back, recording there", want8);
    else log_line("buffer: the drive of %s is missing, recording to %s", want8, use8);
    c->buffer_dir = use;
    c->buffer_want = there ? Path{} : want;
    return true;
}

static u32 row_default(i32 row);
// A Config is about 490 KB: memset, as `*c = {}` puts a zeroed copy on the stack first (all zero is the same, as
// Config has no default member values)
static_assert(__is_trivially_constructible(Config) && __is_trivially_copyable(Config), "Config isn't plain data");
static void config_defaults(Config *c, const Paths &paths)
{
    memset((void *)c, 0, sizeof *c);
    c->save_dir = config_default_save_dir();
    c->buffer_dir = config_buffer_in(c->save_dir, paths);
    c->cache_dir = cache_default_dir(paths.local_dir);
    c->watch_count = watch_found(c->watch_dirs, 0, WATCH_MAX);
    const KNOWNFOLDERID *discord_in[] = {&FOLDERID_Videos, &FOLDERID_Documents};
    for (const KNOWNFOLDERID *id : discord_in) {
        wchar_t *dir = 0;
        if (c->discord_dir.s[0] || FAILED(SHGetKnownFolderPath(*id, 0, 0, &dir))) {
            CoTaskMemFree(dir);
            continue;
        }
        Path p = {};
        swprintf(p.s, MAX_PATH, L"%s\\Discord", dir);
        CoTaskMemFree(dir);
        DWORD a = GetFileAttributesW(p.s);
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) c->discord_dir = p;
    }
    c->buffer_hours = 24;
    c->popup_monitor = POPUP_RECORDED;
    c->popup_monitor_game = POPUP_AS_NORMAL;
    c->toast_clip = TOAST_CLIP_FULL;
    c->sound_volume = 100;
    for (i32 i = 0; i < SOUND_EVENT_COUNT; i++) c->sounds[i] = {true, 100};
    c->buffer_gb = 100;
    c->min_free_gb = 50;
    c->fps = 60;
    str_set(c->clip_names, SAVE_NAME_DEFAULT);
    str_set(c->session_names, SAVE_NAME_DEFAULT);
    str_set(c->codec.s, "h264");
    str_set(c->encoder.s, "auto");
    c->bitrate_mbps = 20;
    c->desktop_bitrate_mbps = -1; // not in the file: the game bitrate (fixed up after loading)
    c->draw_mouse = true;
    str_set(c->capture.s, "auto");
    str_set(c->preset.s, "p4");
    str_set(c->rate_control.s, "vbr");
    c->cq = 23;
    c->peak_factor = 2;
    c->mic = true;
    c->session_gap_min = 5;
    c->session_min_length_min = 15;
    c->share_keep_days = 7;
    c->raw_upload = 0;
    c->folder_warn_gb = 500;
    c->share_max_mb = 20;
    c->social_copy_mb = 200;
    c->share_min_quality = 67;
    c->render_edits = true;
    memcpy(c->share_kbps, SHARE_KBPS_DEFAULT, sizeof c->share_kbps);
    c->share_link_page = true;
    str_set(c->timeline_show, "Clips|Sessions");
    c->front_window = true;
    c->dev_xmp_markers = true;
    c->busy_step_ms = 250;
    c->record_mode = RECORD_ALL;
    c->share_link_hours = 0;
    c->share_height = 0;
    c->auto_marks = true;
    for (i32 g = 0; g < AMG_COUNT; g++) {
        c->auto_marks_on[g] = true;
        c->auto_marks_events[g] = AM_GAMES[g].events;
    }
    c->ach_marks = true;
    c->ach_rarer = 5;
    str_set(c->r2_bucket, "rekodr");
    c->r2_read_cap = 8000000;  // under R2's free 10 million Class B requests a month
    c->backup_cap_gb = -1;
    c->scrub_cache_mb = SCRUB_CACHE_DEFAULT_MB;
    c->r2_read_rate = 1000000;
    c->wave_ms = 1;
    c->game_lookup = true;
    c->auto_update = true;
    c->update_chip = true;
    c->tooltips = true;
    c->send_stats = true; // on, the setup asks
    c->send_crashes = false; // off until the player turns it on (the setup's Development page, or Options)
    c->raw_share = false; // off until the player turns it on (the setup's detection page, or Options)
    c->steam_type_check = true;
    c->timeline_pin = true;
    str_set(c->art_service.s, ART_SERVICE_HOST);
    c->voice_mono = true;
    c->clip_audio = CLIP_AUDIO_DEFAULT;
    c->timeline_live = true;
    c->timeline_colours = true;
    c->timeline_col_bright = c->timeline_col_vivid = c->timeline_col_dark = c->timeline_col_blend = 1;
    c->play_volume = 1;
    c->clock_24h = true;
    c->accent = ACCENT_DEFAULT;
    for (i32 i = 0; i < ROW_COLOURS; i++) c->row_colour[i] = row_default(i);
    c->card_width = 270;
    // One hotkey, on keys no other clip tool (NVIDIA, AMD, Steam, Game Bar and others) or common game binding uses.
    str_set(c->hotkeys[0].keys.s, "Alt+F6");
    str_set(c->hotkeys[0].action.s, "save 30s");
    c->hotkey_count = 1;
}

static const char *category_name(AppCategory c)
{
    switch (c) {
    case CAT_APP: return "app";
    case CAT_GAME: return "game";
    case CAT_COMMUNICATION: return "communication";
    case CAT_IGNORED: return "ignored";
    default: return "new";
    }
}

static AppCategory category_parse(const char *s)
{
    if (!strcmp(s, "app")) return CAT_APP;
    if (!strcmp(s, "game")) return CAT_GAME;
    if (!strcmp(s, "communication")) return CAT_COMMUNICATION;
    if (!strcmp(s, "ignored")) return CAT_IGNORED;
    return CAT_NONE;
}

// clip_mix in the config file: the MixPart bits as words, "games chat apps mic"; "none" for nothing.
static const char *const CLIP_MIX_WORDS[] = {"games", "chat", "apps", "mic", "extra_mics"};

static void clip_mix_text(u8 mix, char *out, i32 cap)
{
    i32 len = 0;
    out[0] = 0;
    for (i32 i = 0; i < COUNT(CLIP_MIX_WORDS); i++)
        if (mix & (1 << i)) len += snprintf(out + len, cap - len, "%s%s", len ? " " : "", CLIP_MIX_WORDS[i]);
    if (!len) snprintf(out, cap, "none");
}

static u8 clip_mix_parse(const char *text)
{
    u8 mix = 0;
    char word[32];
    for (const char *p = text; *p;) {
        while (*p == ' ' || *p == ',') p++;
        i32 n = 0;
        while (*p && *p != ' ' && *p != ',') {
            if (n + 1 < (i32)sizeof word) word[n++] = *p;
            p++;
        }
        word[n] = 0;
        for (i32 i = 0; i < COUNT(CLIP_MIX_WORDS); i++)
            if (!strcmp(word, CLIP_MIX_WORDS[i])) mix |= (u8)(1 << i);
    }
    return mix;
}

static const char *session_mode_name(SessionMode m)
{
    return m == SESSION_ALWAYS ? "always" : m == SESSION_NEVER ? "never" : "ask";
}

static SessionMode session_mode_parse(const char *s)
{
    return !strcmp(s, "always") ? SESSION_ALWAYS : !strcmp(s, "never") ? SESSION_NEVER : SESSION_ASK;
}

static const char *corner_name(PopupCorner c)
{
    return c == CORNER_BL ? "bl" : c == CORNER_TR ? "tr" : c == CORNER_TL ? "tl" : "br";
}

static PopupCorner corner_parse(const char *s)
{
    return !strcmp(s, "bl") ? CORNER_BL : !strcmp(s, "tr") ? CORNER_TR : !strcmp(s, "tl") ? CORNER_TL : CORNER_BR;
}

// "" is a game's "same as all games".
static const char *toast_clip_name(ToastClip t)
{
    return t == TOAST_CLIP_FULL ? "full" : t == TOAST_CLIP_SMALL ? "small" : t == TOAST_CLIP_OFF ? "off" : "";
}

static ToastClip toast_clip_parse(const char *s)
{
    return !strcmp(s, "full")    ? TOAST_CLIP_FULL
           : !strcmp(s, "small") ? TOAST_CLIP_SMALL
           : !strcmp(s, "off")   ? TOAST_CLIP_OFF
                                 : TOAST_CLIP_DEFAULT;
}

// A volume setting's value: a whole percent, 0-100
static i32 sound_volume_parse(const char *value)
{
    i32 v = atoi(value);
    return v < 0 ? 0 : v > 100 ? 100 : v;
}

// "sound_volume = <0-100>" (All sounds), "sound_<event> = on|off", "sound_<event>_volume = <0-100>" and
// "sound_<event>_file = <path>". False when `key` isn't one of them.
static bool sound_setting(Config *c, const char *key, const char *value)
{
    if (strncmp(key, "sound_", 6)) return false;
    key += 6;
    if (!strcmp(key, "volume")) {
        c->sound_volume = sound_volume_parse(value);
        return true;
    }
    for (i32 e = 0; e < SOUND_EVENT_COUNT; e++) {
        size_t n = strlen(SOUND_EVENTS[e].key);
        if (strncmp(key, SOUND_EVENTS[e].key, n)) continue;
        SoundPick &p = c->sounds[e];
        if (!strcmp(key + n, "_file")) {
            utf8_to_wide(value, p.own.s, MAX_PATH);
            return true;
        }
        if (!strcmp(key + n, "_volume")) {
            p.volume = sound_volume_parse(value);
            return true;
        }
        if (key[n]) continue;
        p.on = strcmp(value, "off") != 0;
        return true;
    }
    return false;
}

// Finds an app by exe (lower case), adding it if it's new and there's room. Returns 0 only when the table is full.
static AppInfo *config_app(Config *c, const char *exe)
{
    for (i32 i = 0; i < c->app_count; i++)
        if (!strcmp(c->apps[i].exe.s, exe)) return &c->apps[i];
    if (c->app_count == COUNT(c->apps)) return 0;
    AppInfo *a = &c->apps[c->app_count++];
    *a = {};
    str_set(a->exe.s, exe);
    return a;
}

// How Clip saved shows over a game (`game_exe`, lower case): its own choice, else the one for all games.
static ToastClip toast_clip_for(const Config &c, const char *game_exe)
{
    for (i32 i = 0; game_exe && game_exe[0] && i < c.app_count; i++)
        if (!strcmp(c.apps[i].exe.s, game_exe) && c.apps[i].toast_clip != TOAST_CLIP_DEFAULT)
            return c.apps[i].toast_clip;
    return c.toast_clip;
}

// A height clips can be kept at (SAVE_HEIGHTS), else 0: as recorded.
static i32 save_h_valid(i32 h)
{
    for (i32 i = 0; i < COUNT(SAVE_HEIGHTS); i++)
        if (h == SAVE_HEIGHTS[i]) return h;
    return 0;
}

// The height clips of `game_exe` (lower case, "" for none) are kept at: its own choice, else Config.save_h. 0 = as
// recorded.
static i32 save_h_for(const AppInfo *apps, i32 app_count, i32 save_h, const char *game_exe)
{
    for (i32 i = 0; game_exe && game_exe[0] && i < app_count; i++)
        if (!strcmp(apps[i].exe.s, game_exe) && apps[i].save_h) return apps[i].save_h < 0 ? 0 : apps[i].save_h;
    return save_h;
}

// Whether the Mic track records while `game_exe` (lower case, "" for none) is played: its own choice, else Config.mic.
static bool mic_for(const Config &c, const char *game_exe)
{
    for (i32 i = 0; game_exe && game_exe[0] && i < c.app_count; i++)
        if (!strcmp(c.apps[i].exe.s, game_exe) && c.apps[i].mic) return c.apps[i].mic > 0;
    return c.mic;
}

// Whether hotkey i works while `game_exe` (lower case, "" for none) is played: one for that game always does; one
// for every game does unless that game has its own on the same keys; one for another game doesn't.
static bool hotkey_active(const Config &c, i32 i, const char *game_exe)
{
    const Hotkey &h = c.hotkeys[i];
    if (h.game.s[0]) return game_exe && !strcmp(h.game.s, game_exe);
    for (i32 k = 0; game_exe && game_exe[0] && k < c.hotkey_count; k++)
        if (k != i && !strcmp(c.hotkeys[k].game.s, game_exe) && !_stricmp(c.hotkeys[k].keys.s, h.keys.s)) return false;
    return true;
}

// The buffer for a drive with free_gb free: a quarter of it, in steps of 10 GB, between 10 and 200 GB. The space
// kept free is 50 GB, or a fifth of the free space on a small drive.
static void buffer_for_free(f64 free_gb, f32 *buffer_gb, f32 *min_free_gb)
{
    f64 gb = floor(free_gb / 4 / 10) * 10;
    *buffer_gb = (f32)(gb < 10 ? 10 : gb > 200 ? 200 : gb);
    *min_free_gb = (f32)fmin(50, floor(free_gb / 5));
}

// The apps sorted on first start: the chat apps, browsers, music and launchers most players have, each only when it is
// installed for this user (first_app_installed), and each one installed later when it is first heard
// (first_app_sort). Any other app is New until the player sorts it. `where` lists the places that show it is,
// separated by ';':
//   %VAR%\path       a file that exists, environment variables expanded
//   pkg:<family>     a Store package family registered for this user
//   reg:<key>|<val>  a value under HKEY_CURRENT_USER holding the path of a file that exists
// An exe registered under App Paths (for this user or the PC) counts too. Exes are lower case, as heard.
// `in`, when set, is a folder the exe must run from (a helper with a generic name, like Qt's): such an app is only
// sorted once it is heard from there, never on first start.
#include <appmodel.h> // GetPackagesByPackageFamily
struct FirstApp {
    const char *exe, *name;
    AppCategory category;
    const char *where;
    const char *in;
};
static const FirstApp FIRST_APPS[] = {
    // Chat
    {"discord.exe", "Discord", CAT_COMMUNICATION, "%LOCALAPPDATA%\\Discord\\Update.exe"},
    {"ms-teams.exe", "Microsoft Teams", CAT_COMMUNICATION, "pkg:MSTeams_8wekyb3d8bbwe"},
    {"zoom.exe", "Zoom", CAT_COMMUNICATION, "%APPDATA%\\Zoom\\bin\\Zoom.exe;%ProgramFiles%\\Zoom\\bin\\Zoom.exe"},
    {"slack.exe", "Slack", CAT_COMMUNICATION,
     "%LOCALAPPDATA%\\slack\\slack.exe;%ProgramFiles%\\Slack\\slack.exe;pkg:91750D7E.Slack_8she8kybcnzg4"},
    {"ts3client_win64.exe", "TeamSpeak 3", CAT_COMMUNICATION,
     "%ProgramFiles%\\TeamSpeak 3 Client\\ts3client_win64.exe;%LOCALAPPDATA%\\TeamSpeak 3 Client\\ts3client_win64.exe"},
    {"teamspeak.exe", "TeamSpeak", CAT_COMMUNICATION,
     "%LOCALAPPDATA%\\Programs\\TeamSpeak\\TeamSpeak.exe;%ProgramFiles%\\TeamSpeak\\TeamSpeak.exe"},
    // Browsers and music: other apps, each its own track
    {"chrome.exe", "Google Chrome", CAT_APP,
     "%ProgramFiles%\\Google\\Chrome\\Application\\chrome.exe;%LOCALAPPDATA%\\Google\\Chrome\\Application\\chrome.exe"},
    {"msedge.exe", "Microsoft Edge", CAT_APP,
     "%ProgramFiles(x86)%\\Microsoft\\Edge\\Application\\msedge.exe;%ProgramFiles%\\Microsoft\\Edge\\Application\\msedge.exe"},
    {"firefox.exe", "Firefox", CAT_APP,
     "%ProgramFiles%\\Mozilla Firefox\\firefox.exe;%LOCALAPPDATA%\\Mozilla Firefox\\firefox.exe"},
    {"brave.exe", "Brave", CAT_APP,
     "%ProgramFiles%\\BraveSoftware\\Brave-Browser\\Application\\brave.exe;"
     "%LOCALAPPDATA%\\BraveSoftware\\Brave-Browser\\Application\\brave.exe"},
    // Opera and Opera GX both run opera.exe, so they are one app
    {"opera.exe", "Opera", CAT_APP,
     "%LOCALAPPDATA%\\Programs\\Opera\\launcher.exe;%LOCALAPPDATA%\\Programs\\Opera GX\\launcher.exe"},
    {"spotify.exe", "Spotify", CAT_APP, "%APPDATA%\\Spotify\\Spotify.exe;pkg:SpotifyAB.SpotifyMusic_zpdnekdrzrea0"},
    // Launchers, overlays and Windows itself: never recorded
    {"steam.exe", "Steam", CAT_IGNORED, "reg:Software\\Valve\\Steam|SteamExe;%ProgramFiles(x86)%\\Steam\\steam.exe"},
    {"steamwebhelper.exe", "Steam", CAT_IGNORED,
     "reg:Software\\Valve\\Steam|SteamExe;%ProgramFiles(x86)%\\Steam\\steam.exe"},
    {"epicgameslauncher.exe", "Epic Games Launcher", CAT_IGNORED,
     "%ProgramFiles(x86)%\\Epic Games\\Launcher\\Portal\\Binaries\\Win64\\EpicGamesLauncher.exe;"
     "%ProgramFiles%\\Epic Games\\Launcher\\Portal\\Binaries\\Win64\\EpicGamesLauncher.exe"},
    {"epicgamesupdater.exe", "Epic Games Launcher", CAT_IGNORED,
     "%ProgramFiles(x86)%\\Epic Games\\Launcher\\Portal\\Binaries\\Win64\\EpicGamesUpdater.exe;"
     "%ProgramFiles%\\Epic Games\\Launcher\\Portal\\Binaries\\Win64\\EpicGamesUpdater.exe"},
    {"battle.net.exe", "Battle.net", CAT_IGNORED,
     "%ProgramFiles(x86)%\\Battle.net\\Battle.net.exe;%ProgramFiles%\\Battle.net\\Battle.net.exe"},
    {"eadesktop.exe", "EA app", CAT_IGNORED, "%ProgramFiles%\\Electronic Arts\\EA Desktop\\EA Desktop\\EADesktop.exe"},
    {"upc.exe", "Ubisoft Connect", CAT_IGNORED, "%ProgramFiles(x86)%\\Ubisoft\\Ubisoft Game Launcher\\upc.exe"},
    {"uplaywebcore.exe", "Ubisoft Connect", CAT_IGNORED, "%ProgramFiles(x86)%\\Ubisoft\\Ubisoft Game Launcher\\upc.exe"},
    {"galaxyclient.exe", "GOG Galaxy", CAT_IGNORED,
     "%ProgramFiles%\\GOG Galaxy\\GalaxyClient.exe;%ProgramFiles(x86)%\\GOG Galaxy\\GalaxyClient.exe"},
    {"qtwebengineprocess.exe", "GOG Galaxy", CAT_IGNORED, "", "\\GOG Galaxy\\"},
    {"prismlauncher.exe", "Prism Launcher", CAT_IGNORED,
     "%LOCALAPPDATA%\\Programs\\PrismLauncher\\prismlauncher.exe;%ProgramFiles%\\PrismLauncher\\prismlauncher.exe"},
    {"modrinth app.exe", "Modrinth App", CAT_IGNORED,
     "%LOCALAPPDATA%\\Modrinth App\\Modrinth App.exe;%ProgramFiles%\\Modrinth App\\Modrinth App.exe"},
    {"riot client.exe", "Riot Client", CAT_IGNORED, "%SystemDrive%\\Riot Games\\Riot Client\\RiotClientServices.exe"},
    {"nvidia overlay.exe", "NVIDIA Overlay", CAT_IGNORED,
     "%ProgramFiles%\\NVIDIA Corporation\\NVIDIA app\\CEF\\NVIDIA Overlay.exe;"
     "%ProgramFiles%\\NVIDIA Corporation\\NVIDIA GeForce Experience\\NVIDIA Overlay.exe"},
    {"obs64.exe", "OBS Studio", CAT_IGNORED, "%ProgramFiles%\\obs-studio\\bin\\64bit\\obs64.exe"},
    {"xboxpcapp.exe", "Xbox", CAT_IGNORED, "pkg:Microsoft.GamingApp_8wekyb3d8bbwe"},
    {"gamebar.exe", "Game Bar", CAT_IGNORED, "pkg:Microsoft.XboxGamingOverlay_8wekyb3d8bbwe"},
    {"systemsettings.exe", "Settings", CAT_IGNORED, "%WINDIR%\\ImmersiveControlPanel\\SystemSettings.exe"},
    {"explorer.exe", "File Explorer", CAT_IGNORED, "%WINDIR%\\explorer.exe"},
};

// Whether one place in a FirstApp's `where` shows it installed.
static bool first_app_place(const char *place)
{
    wchar_t w[MAX_PATH * 2], path[MAX_PATH * 2];
    if (starts_with(place, "pkg:")) {
        utf8_to_wide(place + 4, w, COUNT(w));
        UINT32 count = 0, buf = 0;
        LONG r = GetPackagesByPackageFamily(w, &count, 0, &buf, 0);
        return (r == ERROR_SUCCESS || r == ERROR_INSUFFICIENT_BUFFER) && count > 0;
    }
    if (starts_with(place, "reg:")) {
        utf8_to_wide(place + 4, w, COUNT(w));
        wchar_t *bar = wcschr(w, L'|');
        if (!bar) return false;
        *bar = 0;
        DWORD bytes = sizeof path;
        if (RegGetValueW(HKEY_CURRENT_USER, w, bar + 1, RRF_RT_REG_SZ, 0, path, &bytes) != ERROR_SUCCESS) return false;
        for (wchar_t *p = path; *p; p++) // Steam writes its path with forward slashes
            if (*p == L'/') *p = L'\\';
        return path_is_file(path);
    }
    utf8_to_wide(place, w, COUNT(w));
    DWORD n = ExpandEnvironmentStringsW(w, path, COUNT(path));
    return n && n <= COUNT(path) && !wcschr(path, L'%') && path_is_file(path);
}

// Whether a FirstApp is installed for this user: one of its places, or its exe under App Paths.
static bool first_app_installed(const FirstApp &a)
{
    char place[MAX_PATH * 2];
    for (const char *p = a.where; *p;) {
        const char *end = strchr(p, ';');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        snprintf(place, sizeof place, "%.*s", (int)len, p);
        if (place[0] && first_app_place(place)) return true;
        p += len + (end ? 1 : 0);
    }
    wchar_t key[MAX_PATH], exe[64], path[MAX_PATH * 2];
    utf8_to_wide(a.exe, exe, COUNT(exe));
    swprintf(key, COUNT(key), L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\%s", exe);
    static const HKEY roots[] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
    for (i32 r = 0; r < COUNT(roots); r++) {
        DWORD bytes = sizeof path;
        if (RegGetValueW(roots[r], key, 0, RRF_RT_REG_SZ, 0, path, &bytes) != ERROR_SUCCESS) continue;
        wchar_t *from = path[0] == L'"' ? path + 1 : path;
        if (wchar_t *q = wcschr(from, L'"')) *q = 0;
        if (path_is_file(from)) return true;
    }
    return false;
}

// Sorts the FIRST_APPS that `installed` says are on this PC, with their names. Nothing for the others.
static void config_first_apps(Config *c, bool (*installed)(const FirstApp &))
{
    for (i32 i = 0; i < COUNT(FIRST_APPS); i++) {
        const FirstApp &f = FIRST_APPS[i];
        if (f.in || !installed(f)) continue;
        AppInfo *a = config_app(c, f.exe);
        if (!a) continue;
        a->category = f.category;
        str_set(a->name.s, f.name);
    }
}

// The FIRST_APPS entry for an exe heard from `path`, or 0. A game in the launcher's Games folder isn't its helper.
static const FirstApp *first_app_for(const char *exe, const char *path)
{
    for (i32 i = 0; i < COUNT(FIRST_APPS); i++) {
        const FirstApp &f = FIRST_APPS[i];
        if (strcmp(f.exe, exe)) continue;
        if (!f.in) return &f;
        size_t n = strlen(f.in);
        for (const char *s = path ? path : ""; *s; s++) {
            if (_strnicmp(s, f.in, n)) continue;
            if (_strnicmp(s + n, "Games\\", 6)) return &f;
            break;
        }
    }
    return 0;
}

// A just-listed app that is one of FIRST_APPS gets its category and name, however late it was installed. True if it
// was one.
static bool first_app_sort(AppInfo *a)
{
    const FirstApp *f = first_app_for(a->exe.s, a->path);
    if (!f) return false;
    a->category = f->category;
    str_set(a->name.s, f->name);
    return true;
}

// Sizes the buffer to the free space on the drive of `dir`, the buffer's folder (buffer_for_free), limited by size.
// `held`, the bytes of footage already in it, count as free. Returns whether the drive's free space was known.
static bool config_buffer_size_for_drive(Config *c, const Path &dir, i64 held = 0)
{
    wchar_t root[4] = {dir.s[0], L':', L'\\', 0};
    ULARGE_INTEGER free_bytes;
    if (dir.s[1] != L':' || !GetDiskFreeSpaceExW(root, &free_bytes, 0, 0)) return false;
    f64 free_gb = (f64)((i64)free_bytes.QuadPart + held) / 1e9;
    c->buffer_by_size = true;
    buffer_for_free(free_gb, &c->buffer_gb, &c->min_free_gb);
    log_line("buffer: %.0f GB free on %ls, buffer %.0f GB, keeping %.0f GB free", free_gb, root, c->buffer_gb,
             c->min_free_gb);
    return true;
}

static bool config_kept_read(Config *c, const Paths &paths, bool take);

// The first settings, when there's no settings.txt yet: the defaults with what a reset kept, or else the buffer sized
// to the free space on its drive, and the installed FIRST_APPS sorted. The caller saves them.
static void config_first_run(Config *c, const Paths &paths)
{
    config_defaults(c, paths);
    if (!config_kept_read(c, paths, true)) config_buffer_size_for_drive(c, c->buffer_dir);
    config_first_apps(c, first_app_installed);
}

// ---------------------------------------------------------------------------------------------------------------
// Folder rules. An exe's own category wins; with none (new), the deepest folder rule over its path
// decides. Paths compare without case, / and \ alike, and a trailing slash doesn't matter.

// The next part of a path from *p ("C:", "Users", ...), skipping separators. Returns its length; 0 at the end.
static i32 path_part(const char **p, const char **part)
{
    while (**p == '\\' || **p == '/') (*p)++;
    *part = *p;
    while (**p && **p != '\\' && **p != '/') (*p)++;
    return (i32)(*p - *part);
}

// How many parts deep `folder` is when `path` (an exe) is inside it or below it; 0 when it isn't. A `*` part of the
// folder matches any one folder name.
static i32 path_under(const char *path, const char *folder)
{
    const char *p = path, *f = folder, *pp, *fp;
    i32 depth = 0;
    for (;;) {
        i32 fl = path_part(&f, &fp);
        if (!fl) break;
        i32 pl = path_part(&p, &pp);
        if (!pl) return 0;
        bool any = fl == 1 && fp[0] == '*';
        if (!any && (fl != pl || _strnicmp(fp, pp, fl))) return 0;
        depth++;
    }
    const char *rest;
    return depth && path_part(&p, &rest) ? depth : 0; // something (the exe) must be left below it
}

// The folder rule for `path`: the deepest that holds it, ignored winning a tie. -1 = none.
static i32 folder_rule_for(const FolderRule *rules, i32 n, const char *path)
{
    i32 best = -1, best_depth = 0;
    if (!path || !path[0]) return -1;
    for (i32 i = 0; i < n; i++) {
        i32 d = path_under(path, rules[i].path);
        if (!d) continue;
        if (d > best_depth || (d == best_depth && rules[i].category == CAT_IGNORED)) {
            best = i;
            best_depth = d;
        }
    }
    return best;
}

// A configured input by endpoint id, ignoring case (Windows gives ids in lower case, Device Manager in upper).
static const InputDevice *config_input(const InputDevice *inputs, i32 count, const char *id)
{
    for (i32 i = 0; i < count; i++)
        if (!_stricmp(inputs[i].id, id)) return &inputs[i];
    return 0;
}

// A track title for an input: the device inside Windows' name, "RODE AI-1" for "Line (RODE AI-1)".
static void input_short_name(const char *name, char *out, i32 cap)
{
    const char *open = strchr(name, '(');
    const char *close = open ? strrchr(name, ')') : 0;
    if (open && close && close > open + 1) snprintf(out, cap, "%.*s", (int)(close - open - 1), open + 1);
    else snprintf(out, cap, "%s", name);
}

// ffmpeg's own tools, Rekodr's copy or anyone's, are never an app to record or a game, whatever Options says.
static bool exe_is_ffmpeg_tool(const char *exe)
{
    return !_stricmp(exe, "ffmpeg.exe") || !_stricmp(exe, "ffprobe.exe") || !_stricmp(exe, "ffplay.exe");
}

// An app's category: its own, else its folder's (by `path`, or where it was last heard when that's empty), else new.
// One not listed yet that FIRST_APPS knows has that category from the start, so an ignored launcher never opens a
// stream in the moment before the main thread lists it.
static AppCategory app_category_in(const AppInfo *apps, i32 app_count, const FolderRule *rules, i32 rule_count,
                                   const char *exe, const char *path)
{
    if (exe_is_ffmpeg_tool(exe)) return CAT_IGNORED;
    const AppInfo *a = 0;
    for (i32 i = 0; i < app_count && !a; i++)
        if (!strcmp(apps[i].exe.s, exe)) a = &apps[i];
    if (a && a->category != CAT_NONE) return a->category;
    if (!a) {
        const FirstApp *f = first_app_for(exe, path);
        if (f) return f->category;
    }
    if ((!path || !path[0]) && a) path = a->path;
    i32 r = folder_rule_for(rules, rule_count, path);
    return r >= 0 ? rules[r].category : CAT_NONE;
}

// A known app's category: its own, else its folder's (by where it was last heard from).
static AppCategory app_category(const Config &c, const AppInfo &a)
{
    if (exe_is_ffmpeg_tool(a.exe.s)) return CAT_IGNORED;
    if (a.category != CAT_NONE) return a.category;
    i32 r = folder_rule_for(c.folders, c.folder_count, a.path);
    return r >= 0 ? c.folders[r].category : CAT_NONE;
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

// Splits "a | b | c" in place. Returns the number of fields.
static i32 split_fields(char *s, char **fields, i32 max)
{
    i32 n = 0;
    while (n < max) {
        char *bar = strchr(s, '|');
        if (bar) *bar = 0;
        fields[n++] = trim(s);
        if (!bar) break;
        s = bar + 1;
    }
    return n;
}

// The accent is a hue alone. Its lightness and chroma are the default teal's in OKLCH (lightness and colourfulness
// as the eye sees them), so every hue stands out from the dark UI as much as teal does; a hue the screen can't show
// at that chroma gives up chroma until it can. Hues go in ACCENT_STEP degree steps from teal's, so a colour snapped
// to one snaps to the same one again and the default stays exactly ACCENT_DEFAULT.
enum { ACCENT_STEP = 2, ACCENT_HUES = 360 / ACCENT_STEP };

static f64 srgb_linear(f64 v) { return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4); }
static f64 linear_srgb(f64 v) { return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1 / 2.4) - 0.055; }

// 0xRRGGBB as OKLab
static void rgb_oklab(u32 c, f64 out[3])
{
    f64 r = srgb_linear(((c >> 16) & 255) / 255.0), g = srgb_linear(((c >> 8) & 255) / 255.0), b = srgb_linear((c & 255) / 255.0);
    f64 l = cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
    f64 m = cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
    f64 s = cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
    out[0] = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s;
    out[1] = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s;
    out[2] = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s;
}

// OKLab as 0xRRGGBB; false when the screen can't show it
static bool oklab_rgb(f64 L, f64 a, f64 b, u32 *out)
{
    f64 l = L + 0.3963377774 * a + 0.2158037573 * b, m = L - 0.1055613458 * a - 0.0638541728 * b,
        s = L - 0.0894841775 * a - 1.2914855480 * b;
    l = l * l * l, m = m * m * m, s = s * s * s;
    f64 v[3] = {4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s,
                -1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s,
                -0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s};
    u32 c = 0;
    for (i32 i = 0; i < 3; i++) {
        if (v[i] < -1e-4 || v[i] > 1 + 1e-4) return false;
        c = c << 8 | (u32)(linear_srgb(v[i] < 0 ? 0 : v[i] > 1 ? 1 : v[i]) * 255 + 0.5);
    }
    *out = c;
    return true;
}

// A colour's OKLCH hue in degrees, 0 to 360
static f64 rgb_hue(u32 c)
{
    f64 lab[3];
    rgb_oklab(c, lab);
    f64 h = atan2(lab[2], lab[1]) * 180 / 3.14159265358979;
    return h < 0 ? h + 360 : h;
}

// The accent of hue step k (0 = teal, ACCENT_HUES of them round the circle)
static u32 accent_at_step(i32 k)
{
    f64 base[3];
    rgb_oklab(ACCENT_DEFAULT, base);
    f64 chroma = sqrt(base[1] * base[1] + base[2] * base[2]);
    f64 h = (rgb_hue(ACCENT_DEFAULT) + (((k % ACCENT_HUES) + ACCENT_HUES) % ACCENT_HUES) * ACCENT_STEP) * 3.14159265358979 / 180;
    u32 out = ACCENT_DEFAULT;
    for (f64 ch = chroma; ch > 0.001; ch *= 0.98)
        if (oklab_rgb(base[0], ch * cos(h), ch * sin(h), &out)) break;
    return out;
}

// The hue step nearest colour c's
static i32 accent_step(u32 c)
{
    f64 d = rgb_hue(c & 0xffffff) - rgb_hue(ACCENT_DEFAULT);
    if (d < 0) d += 360;
    return (i32)floor(d / (f64)ACCENT_STEP + 0.5) % ACCENT_HUES;
}

// Colour c as an accent: the nearest hue, at teal's lightness and chroma
static u32 accent_lock(u32 c) { return accent_at_step(accent_step(c)); }

// Row colour `row`'s default (ROW_DEFAULTS)
static u32 row_default(i32 row) { return ROW_DEFAULTS[row]; }

// The Timeline's themes (Options > General > Timeline colours): the four categories' colours, in ROW_CATEGORIES
// order. Each has a hue of its own, or a clearly different lightness where hues are near. The Video row's border and
// the data layers keep theirs. Softened is the default.
enum { ROW_CATEGORY_COUNT = COUNT(ROW_CATEGORIES) };
struct RowTheme {
    const char *name;
    u32         cat[ROW_CATEGORY_COUNT];
};
static const RowTheme ROW_THEMES[] = {
    {"Softened", {0x6fd973, 0xf66262, 0x9062e0, 0x5bb6ff}},
    {"Pastel", {0xb5a8e8, 0xf4a6a6, 0x9fd8e6, 0xb8e0a8}},
    {"Ocean", {0x3d8bfd, 0xff8a65, 0x2ec4b6, 0xa0c4ff}},
    {"Neon", {0xb14aff, 0xff3d81, 0x00e5ff, 0xc6ff00}},
};
enum { ROW_THEME_COUNT = COUNT(ROW_THEMES) };

// Puts theme t's colours in c
static void row_theme_set(Config *c, i32 t)
{
    for (i32 i = 0; i < ROW_CATEGORY_COUNT; i++) c->row_colour[ROW_CATEGORIES[i]] = ROW_THEMES[t].cat[i];
}

// The theme c's colours are, or -1 for colours of the player's own
static i32 row_theme_of(const Config &c)
{
    for (i32 t = 0; t < ROW_THEME_COUNT; t++) {
        bool same = true;
        for (i32 i = 0; i < ROW_CATEGORY_COUNT && same; i++)
            same = c.row_colour[ROW_CATEGORIES[i]] == ROW_THEMES[t].cat[i];
        if (same) return t;
    }
    return -1;
}

// Colour c `shade` steps of 0.08 lighter (darker below 0), its hue and chroma kept, the chroma given up until the
// screen can show it
static u32 rgb_shade(u32 c, i32 shade)
{
    f64 lab[3];
    rgb_oklab(c, lab);
    u32 out = c;
    for (f64 k = 1; k > 0.001; k *= 0.98)
        if (oklab_rgb(lab[0] + shade * 0.08, lab[1] * k, lab[2] * k, &out)) break;
    return out;
}

// Row colour `row` (RowColour) of the Config, `shade` steps lighter or darker (-2 to 2). Worked out again when the
// setting changes.
static u32 row_shade(i32 row, i32 shade = 0)
{
    static u32 from[ROW_COLOURS], shades[ROW_COLOURS][5];
    u32 c = g_app.config.row_colour[row];
    if (shade < -2) shade = -2;
    if (shade > 2) shade = 2;
    if (from[row] != (c | 0x1000000)) {
        from[row] = c | 0x1000000;
        for (i32 k = -2; k <= 2; k++) shades[row][k + 2] = k ? rgb_shade(c, k) : c;
    }
    return shades[row][shade + 2];
}

// The shade of row colour `row` for a data layer's label: the same label, the same shade
static u32 row_named(i32 row, const char *name)
{
    u32 h = 2166136261u;
    for (const char *p = name; *p; p++) h = (h ^ (u8)*p) * 16777619u;
    return row_shade(row, (i32)(h % 5) - 2);
}

// How strongly a sound row is drawn in its category's colour, over the Timeline's bands so they show through: the
// row's ground across the whole row, the body of what was recorded over it, and the waveform
static const f32 ROW_GROUND_ALPHA = 0.12f, ROW_BODY_ALPHA = 0.30f, ROW_WAVE_ALPHA = 1;

// Auto-marker events as words: "kill,multi,death"; "" = none. Words a game doesn't have are dropped by `only`.
static u32 am_events_parse(const char *s, u32 only)
{
    u32 bits = 0;
    while (*s) {
        while (*s == ',' || *s == ' ') s++;
        size_t len = strcspn(s, ", ");
        for (i32 i = 0; i < COUNT(AM_EVENT_WORDS); i++)
            if (len && strlen(AM_EVENT_WORDS[i]) == len && !strncmp(s, AM_EVENT_WORDS[i], len)) bits |= 1u << i;
        s += len;
    }
    return bits & only;
}

static void am_events_text(u32 bits, char *out, size_t cap)
{
    out[0] = 0;
    for (i32 i = 0; i < COUNT(AM_EVENT_WORDS); i++)
        if (bits & (1u << i)) {
            size_t n = strlen(out);
            snprintf(out + n, cap - n, "%s%s", n ? "," : "", AM_EVENT_WORDS[i]);
        }
}

// The event ticks saved for the plugin in `folder`; with `add`, a new entry when it has none (the oldest goes when
// they're full). Null when it has none and `add` is false.
static AmPluginTicks *am_plugin_ticks(Config *c, const char *folder, bool add)
{
    for (i32 i = 0; i < c->am_plugin_count; i++)
        if (!strcmp(c->am_plugin[i].folder, folder)) return &c->am_plugin[i];
    if (!add || !folder[0] || strlen(folder) >= AM_PLUGIN_FOLDER) return 0;
    if (c->am_plugin_count == AM_PLUGIN_TICKS) {
        memmove(c->am_plugin, c->am_plugin + 1, sizeof c->am_plugin - sizeof *c->am_plugin);
        c->am_plugin_count--;
    }
    AmPluginTicks *t = &c->am_plugin[c->am_plugin_count++];
    *t = {};
    str_set(t->folder, folder);
    return t;
}

// A mic's gain or a band of its EQ, in dB
static f32 mic_db_read(const char *v)
{
    f32 x = (f32)atof(v);
    return x < -12 ? -12.0f : x > 12 ? 12.0f : x;
}

static void config_set_rest(Config *c, const char *key, char *value);
static void config_set(Config *c, const char *key, char *value)
{
    wchar_t wide[MAX_PATH];
    auto path = [&](Path *p) { utf8_to_wide(value, wide, MAX_PATH); wcscpy_s(p->s, wide); };
    auto boolean = [&](bool *b) { *b = !strcmp(value, "true") || !strcmp(value, "1"); };
    auto real = [&](f32 *f) { *f = (f32)atof(value); };

    if (!strcmp(key, "save_dir")) path(&c->save_dir);
    else if (!strcmp(key, "buffer_dir")) path(&c->buffer_dir);
    else if (!strcmp(key, "cache_dir")) path(&c->cache_dir);
    else if (!strcmp(key, "projects_dir")) path(&c->projects_dir);
    else if (!strcmp(key, "discord_dir")) {
        path(&c->discord_dir);
        watch_tidy(c->discord_dir.s);
    }
    else if (!strcmp(key, "watch")) {
        if (c->watch_count < WATCH_MAX) {
            path(&c->watch_dirs[c->watch_count]);
            watch_tidy(c->watch_dirs[c->watch_count].s);
            if (c->watch_dirs[c->watch_count].s[0]) c->watch_count++;
        }
    }
    else if (!strcmp(key, "backup_on")) boolean(&c->backup_on);
    else if (!strcmp(key, "backup_dir")) path(&c->backup_dir);
    else if (!strcmp(key, "backup_sessions")) boolean(&c->backup_sessions);
    else if (!strcmp(key, "backup_cap_gb")) real(&c->backup_cap_gb);
    else if (!strcmp(key, "clip_names")) str_set(c->clip_names, value);
    else if (!strcmp(key, "session_names")) str_set(c->session_names, value);
    else if (!strcmp(key, "buffer_hours")) real(&c->buffer_hours);
    else if (!strcmp(key, "buffer_gb")) real(&c->buffer_gb);
    else if (!strcmp(key, "buffer_by_size")) boolean(&c->buffer_by_size);
    else if (!strcmp(key, "buffer_size_own")) boolean(&c->buffer_size_own);
    else if (!strcmp(key, "desktop_bitrate_mbps")) real(&c->desktop_bitrate_mbps);
    else if (!strcmp(key, "row_colours")) { // ROW_COLOURS hex colours in RowColour order, comma-separated, each
                                             // taken as it is; a line of any other count or a bad colour is dropped
        u32 got[ROW_COLOURS];
        const char *p = value;
        i32 n = 0;
        for (; n < ROW_COLOURS && *p; n++) {
            const char *end = strchr(p, ',');
            size_t len = end ? (size_t)(end - p) : strlen(p);
            if (len != 6 || strspn(p, "0123456789abcdefABCDEF") < 6) break;
            got[n] = (u32)strtoul(p, 0, 16);
            p += len + (end ? 1 : 0);
        }
        if (n == ROW_COLOURS && !*p)
            for (i32 i = 0; i < ROW_COLOURS; i++) c->row_colour[i] = got[i];
    }
    else if (!strcmp(key, "accent")) { // six hex digits, "00897b", taken as its hue (accent_lock); anything else
                                         // keeps the default
        bool hex = strlen(value) == 6;
        for (i32 i = 0; hex && i < 6; i++) hex = isxdigit((u8)value[i]) != 0;
        if (hex) c->accent = accent_lock((u32)strtoul(value, 0, 16));
    }
    else if (!strcmp(key, "card_width")) c->card_width = atoi(value);
    else if (!strcmp(key, "games_collapsed")) c->games_collapsed = atoi(value) != 0;
    else if (!strcmp(key, "unsaved_collapsed")) c->unsaved_collapsed = atoi(value) != 0;
    else if (!strcmp(key, "side_folders")) c->side_folders = atoi(value) != 0;
    else if (!strcmp(key, "timeline_top")) real(&c->timeline_top);
    else if (!strcmp(key, "timeline_names")) c->timeline_names = atoi(value);
    else if (!strcmp(key, "play_volume")) {
        real(&c->play_volume);
        c->play_volume = c->play_volume < 0 ? 0 : c->play_volume > 1 ? 1 : c->play_volume;
    } else if (!strcmp(key, "play_muted")) boolean(&c->play_muted);
    else if (!strcmp(key, "timeline_lane")) c->timeline_lane = atoi(value);
    else if (!strcmp(key, "timeline_simple")) c->timeline_simple = atoi(value) != 0;
    else if (!strcmp(key, "timeline_pin")) boolean(&c->timeline_pin);
    else if (!strcmp(key, "timeline_show")) str_set(c->timeline_show, value);
    else if (!strcmp(key, "front_window")) c->front_window = atoi(value) != 0;
    else if (!strcmp(key, "input_busy")) c->input_busy = atoi(value) != 0;
    else if (!strcmp(key, "busy_step_ms")) c->busy_step_ms = atoi(value);
    else if (!strcmp(key, "plugins_off")) str_set(c->plugins_off, value);
    else if (!strcmp(key, "auto_marks_open")) str_set(c->am_open, value);
    else if (!strcmp(key, "editor_top")) real(&c->editor_top);
    else if (!strcmp(key, "editor_side")) real(&c->editor_side);
    else if (!strcmp(key, "editor_lane")) c->editor_lane = atoi(value);
    else if (!strcmp(key, "editor_zoom_view")) c->editor_zoom_view = atoi(value) == 1;
    else if (!strcmp(key, "min_free_gb")) real(&c->min_free_gb);
    else if (!strcmp(key, "output_idx")) c->output_idx = atoi(value);
    else if (!strcmp(key, "popup_monitor")) c->popup_monitor = atoi(value);
    else if (!strcmp(key, "popup_corner")) c->popup_corner = corner_parse(value);
    else if (!strcmp(key, "popup_monitor_game")) c->popup_monitor_game = atoi(value);
    else if (!strcmp(key, "popup_corner_game")) c->popup_corner_game = corner_parse(value);
    else if (!strcmp(key, "toast_clip")) {
        c->toast_clip = toast_clip_parse(value);
        if (c->toast_clip == TOAST_CLIP_DEFAULT) c->toast_clip = TOAST_CLIP_FULL;
    }
    else if (!strcmp(key, "custom_sounds")) boolean(&c->custom_sounds);
    else if (sound_setting(c, key, value)) {}
    else if (!strcmp(key, "fps")) c->fps = atoi(value);
    else if (!strcmp(key, "height")) c->height = atoi(value);
    else if (!strcmp(key, "codec")) str_set(c->codec.s, value);
    else if (!strcmp(key, "encoder")) str_set(c->encoder.s, value);
    else if (!strcmp(key, "bitrate_mbps")) real(&c->bitrate_mbps);
    else if (!strcmp(key, "draw_mouse")) boolean(&c->draw_mouse);
    else if (!strcmp(key, "scrub_cache_mb")) {
        u32 v = (u32)atoi(value);
        for (u32 m : SCRUB_CACHE_MB)
            if (m == v) c->scrub_cache_mb = v;
    }
    else if (!strcmp(key, "capture")) str_set(c->capture.s, value);
    else if (!strcmp(key, "window_capture")) boolean(&c->window_capture);
    else if (!strcmp(key, "record_mode")) c->record_mode = !strcmp(value, "games") ? RECORD_GAMES : RECORD_ALL;
    else if (!strcmp(key, "encoder_args")) str_set(c->encoder_args, value);
    else if (!strcmp(key, "resolve")) path(&c->resolve);
    else if (!strncmp(key, "open_with_", 10) && strcmp(key + 10, "added") && strcmp(key + 10, "xml")) {
        for (i32 k = 0; k < EDITOR_KINDS; k++)
            if (!strcmp(key + 10, EDITOR_IDS[k])) path(&c->editors[k]);
    }
    else if (!strcmp(key, "open_with_xml")) { // 1 or 0 for each of open_with_added's exes, in its order
        c->editors_xml = 0;
        for (i32 a = 0; a < EDITORS_ADDED && value[a]; a++)
            if (value[a] == '1') c->editors_xml |= (u8)(1u << a);
    }
    else if (!strcmp(key, "open_with_added")) { // exes split by |
        memset(c->editors_added, 0, sizeof c->editors_added);
        const char *from = value;
        for (i32 a = 0; a < EDITORS_ADDED && *from; a++) {
            const char *bar = strchr(from, '|');
            char one[MAX_PATH * 3];
            snprintf(one, sizeof one, "%.*s", (int)(bar ? bar - from : strlen(from)), from);
            utf8_to_wide(one, c->editors_added[a].s, MAX_PATH);
            from = bar ? bar + 1 : from + strlen(from);
        }
    }
    else if (!strcmp(key, "preset")) str_set(c->preset.s, value);
    else if (!strcmp(key, "rate_control")) str_set(c->rate_control.s, value);
    else if (!strcmp(key, "cq")) c->cq = atoi(value);
    else if (!strcmp(key, "peak_factor")) real(&c->peak_factor);
    else if (!strcmp(key, "spatial_aq")) boolean(&c->spatial_aq);
    else if (!strcmp(key, "mic")) boolean(&c->mic);
    else if (!strcmp(key, "session_gap_min")) real(&c->session_gap_min);
    else if (!strcmp(key, "session_min_length_min")) real(&c->session_min_length_min);
    else if (!strcmp(key, "share_keep_days")) real(&c->share_keep_days);
    else if (!strcmp(key, "raw_warned")) boolean(&c->raw_warned);
    else if (!strcmp(key, "raw_share")) boolean(&c->raw_share);
    else if (!strcmp(key, "raw_upload")) c->raw_upload = atoi(value);
    else if (!strcmp(key, "folder_warn_gb")) real(&c->folder_warn_gb);
    else if (!strcmp(key, "wave_ms")) c->wave_ms = atoi(value);
    else if (!strcmp(key, "game_lookup")) c->game_lookup = atoi(value) != 0;
    else if (!strcmp(key, "steam_type_check")) boolean(&c->steam_type_check);
    else config_set_rest(c, key, value);
}

// The rest of config_set's keys: one chain of them all is nested too deep for the compiler.
static void config_set_rest(Config *c, const char *key, char *value)
{
    wchar_t wide[MAX_PATH];
    auto path = [&](Path *p) { utf8_to_wide(value, wide, MAX_PATH); wcscpy_s(p->s, wide); };
    auto boolean = [&](bool *b) { *b = !strcmp(value, "true") || !strcmp(value, "1"); };
    auto real = [&](f32 *f) { *f = (f32)atof(value); };

    if (!strcmp(key, "send_stats")) boolean(&c->send_stats);
    else if (!strcmp(key, "send_crashes")) boolean(&c->send_crashes);
    else if (!strcmp(key, "worker_reports")) boolean(&c->worker_reports);
    else if (!strcmp(key, "clip_updates")) c->clip_updates = !strcmp(value, "app") ? 1 : 0;
    else if (!strcmp(key, "test_record")) boolean(&c->test_record);
    else if (!strcmp(key, "dev_scrub_light")) boolean(&c->dev_scrub_light);
    else if (!strcmp(key, "dev_xmp_markers")) boolean(&c->dev_xmp_markers);
    else if (!strcmp(key, "auto_update")) boolean(&c->auto_update);
    else if (!strcmp(key, "update_chip")) boolean(&c->update_chip);
    else if (!strcmp(key, "update_when_away")) boolean(&c->update_when_away);
    else if (!strcmp(key, "tooltips")) boolean(&c->tooltips);
    else if (!strcmp(key, "seen_version")) str_set(c->seen_version, value);
    else if (!strcmp(key, "flat_look")) boolean(&c->flat_look);
    else if (!strcmp(key, "setup_done")) boolean(&c->setup_done);
    else if (!strcmp(key, "setup_page")) c->setup_page = atoi(value);
    else if (!strcmp(key, "sgdb_key")) str_set(c->sgdb_key, value);
    else if (!strcmp(key, "art_service")) str_set(c->art_service.s, value);
    else if (!strcmp(key, "r2_account")) str_set(c->r2_account, value);
    else if (!strcmp(key, "r2_access_key")) str_set(c->r2_access_key, value);
    else if (!strcmp(key, "r2_bucket")) {
        if (value[0]) str_set(c->r2_bucket, value); // empty keeps the default
    }
    else if (!strcmp(key, "r2_public_url")) str_set(c->r2_public_url, value);
    else if (!strcmp(key, "r2_read_cap")) {
        i32 v = atoi(value);
        c->r2_read_cap = v < 1000000 ? 1000000 : v > 9000000 ? 9000000 : v;
    }
    else if (!strcmp(key, "r2_read_rate")) c->r2_read_rate = atoi(value);
    else if (!strcmp(key, "link_uploaders")) str_set(c->link_uploaders, value);
    else if (!strcmp(key, "share_max_mb")) real(&c->share_max_mb);
    else if (!strcmp(key, "social_copy_mb")) real(&c->social_copy_mb);
    else if (!strcmp(key, "share_min_quality")) c->share_min_quality = atoi(value);
    else if (!strcmp(key, "render_edits")) boolean(&c->render_edits);
    else if (!strcmp(key, "save_height")) c->save_h = save_h_valid(atoi(value));
    else if (!strcmp(key, "share_kbps_custom")) boolean(&c->share_kbps_custom);
    else if (!strncmp(key, "share_kbps_", 11)) { // share_kbps_1080_60 = 12000
        i32 height = 0, fps = 0;
        if (sscanf(key + 11, "%d_%d", &height, &fps) == 2)
            for (i32 i = 0; i < 6; i++)
                if (SHARE_KBPS_HEIGHTS[i] == height && (fps == 30 || fps == 60))
                    c->share_kbps[i][fps == 60] = atoi(value);
    }
    else if (!strcmp(key, "share_link_page")) boolean(&c->share_link_page);
    else if (!strcmp(key, "auto_marks")) boolean(&c->auto_marks);
    else if (!strcmp(key, "war_thunder_name")) str_set(c->wt_name, value);
    else if (!strcmp(key, "rust_binds")) {
        c->rust_binds = 0;
        for (const char *w = value; *w;) {
            size_t l = strcspn(w, ",");
            for (i32 i = 0; i < RUST_BIND_COUNT; i++)
                if (strlen(RUST_BIND_WORDS[i]) == l && !strncmp(w, RUST_BIND_WORDS[i], l)) c->rust_binds |= (u8)(1u << i);
            w += l;
            if (*w) w++;
        }
    }
    else if (!strncmp(key, "am_events_plugin_", 17)) {
        AmPluginTicks *t = am_plugin_ticks(c, key + 17, true);
        if (t) t->events = am_events_parse(value, ~0u);
    }
    else if (!strncmp(key, "auto_marks_", 11)) {
        for (i32 g = 0; g < AMG_COUNT; g++) {
            const char *k = AM_GAMES[g].key, *rest = key + 11;
            size_t n = strlen(k);
            if (strncmp(rest, k, n)) continue;
            if (!rest[n]) c->auto_marks_events[g] = am_events_parse(value, AM_GAMES[g].events);
            else if (!strcmp(rest + n, "_on")) boolean(&c->auto_marks_on[g]);
        }
    }
    else if (!strcmp(key, "ach_marks")) boolean(&c->ach_marks);
    else if (!strcmp(key, "ach_rarer")) { i32 r = atoi(value); c->ach_rarer = r == 1 || r == 10 || r == 100 ? r : 5; }
    else if (!strcmp(key, "share_height")) {
        i32 h = atoi(value);
        c->share_height = h == 1080 || h == 720 || h == 480 ? h : 0;
    }
    else if (!strcmp(key, "share_link_hours")) {
        i32 h = atoi(value);
        c->share_link_hours = h >= 1 && h <= LINK_HOURS_MAX ? h : 0;
    }
    else if (!strcmp(key, "embed_style")) { i32 i = embed_style_find(value); c->embed_style = (u8)(i < 0 ? 0 : i); }
    else if (!strcmp(key, "clock_24h")) boolean(&c->clock_24h);
    else if (!strcmp(key, "timeline_live")) boolean(&c->timeline_live);
    else if (!strcmp(key, "timeline_rows_by_time")) boolean(&c->timeline_rows_by_time);
    else if (!strcmp(key, "timeline_rows_in_view")) boolean(&c->timeline_rows_in_view);
    else if (!strcmp(key, "timeline_colours")) boolean(&c->timeline_colours);
    else if (!strcmp(key, "timeline_colour_brightness")) c->timeline_col_bright = ImClamp((f32)atof(value), 0.f, 3.f);
    else if (!strcmp(key, "timeline_colour_vividness")) c->timeline_col_vivid = ImClamp((f32)atof(value), 0.f, 3.f);
    else if (!strcmp(key, "timeline_colour_darkest")) c->timeline_col_dark = ImClamp((f32)atof(value), 0.f, 3.f);
    else if (!strcmp(key, "timeline_colour_blend")) c->timeline_col_blend = ImClamp((f32)atof(value), 0.f, 3.f);
    else if (!strcmp(key, "voice_mono")) boolean(&c->voice_mono);
    else if (!strcmp(key, "cam_on")) boolean(&c->cam_on);
    else if (!strcmp(key, "cam_device")) str_set(c->cam_device.s, value);
    else if (!strcmp(key, "mic_raw")) boolean(&c->mic_raw);
    else if (!strcmp(key, "clip_mix")) c->clip_audio.mix = clip_mix_parse(value);
    else if (!strcmp(key, "clip_mix_mic")) c->clip_audio.mic_raw = !strcmp(value, "raw");
    else if (!strcmp(key, "clip_tracks")) c->clip_audio.main_only = !strcmp(value, "main");
    else if (!strcmp(key, "primary_mic")) str_set(c->primary_mic, value);
    else if (!strcmp(key, "timeline_mic")) str_set(c->timeline_mic, value);
    else if (!strcmp(key, "dev_log")) boolean(&c->dev_log);
    else if (!strcmp(key, "hotkey")) {
        // hotkey = Alt+F7 | save 30s | game.exe (only in it)
        char *f[3] = {};
        if (split_fields(value, f, 3) >= 2 && c->hotkey_count < COUNT(c->hotkeys)) {
            Hotkey *h = &c->hotkeys[c->hotkey_count++];
            *h = {};
            str_set(h->keys.s, f[0]);
            str_set(h->action.s, f[1]);
            size_t n = f[2] ? strlen(f[2]) : 0; // a game is an exe's name; anything else is all games, so a hotkey
            if (n > 4 && !_stricmp(f[2] + n - 4, ".exe")) str_set(h->game.s, f[2]); // is never for no game
        }
    } else if (!strcmp(key, "app")) {
        // app = overwatch.exe | Overwatch | game | ask | bitrate | fps | rate control | quality | preset | height |
        //       path | window | clip saved | mic | save height
        char *f[15] = {};
        i32 n = split_fields(value, f, 15);
        if (n >= 3) {
            AppInfo *a = config_app(c, f[0]);
            if (!a) return;
            str_set(a->name.s, f[1]);
            a->category = category_parse(f[2]);
            if (n >= 4) a->session_mode = session_mode_parse(f[3]);
            if (n >= 5) a->rec.bitrate_mbps = (f32)atof(f[4]);
            if (n >= 6) a->rec.fps = atoi(f[5]);
            if (n >= 7) str_set(a->rec.rate_control.s, f[6]);
            if (n >= 8) a->rec.cq = atoi(f[7]);
            if (n >= 9) str_set(a->rec.preset.s, f[8]);
            if (n >= 10) a->rec.height = atoi(f[9]);
            if (n >= 11) str_set(a->path, f[10]);
            if (n >= 12) a->rec.window = atoi(f[11]);
            if (n >= 13) a->toast_clip = toast_clip_parse(f[12]);
            if (n >= 14) a->mic = (i8)(atoi(f[13]) > 0 ? 1 : atoi(f[13]) < 0 ? -1 : 0);
            if (n >= 15) a->save_h = (i16)(atoi(f[14]) < 0 ? -1 : save_h_valid(atoi(f[14])));
        }
    } else if (!strcmp(key, "mic_device")) {
        // mic_device = on | mono | Line (RODE AI-1) | {0.0.1.00000000}.{...}
        char *f[4] = {};
        if (split_fields(value, f, 4) == 4 && f[3][0] && c->input_count < COUNT(c->inputs)) {
            InputDevice *d = &c->inputs[c->input_count++];
            *d = {};
            d->on = !strcmp(f[0], "on");
            d->stereo = !strcmp(f[1], "stereo");
            str_set(d->name, f[2]);
            str_set(d->id, f[3]);
        }
    } else if (!strcmp(key, "mic_sound")) {
        // mic_sound = {0.0.1.00000000}.{...} | clean | comp | steady | gain dB | 5 bands in dB
        char *f[10] = {};
        if (split_fields(value, f, 10) == 10 && f[0][0] && c->mic_sound_count < COUNT(c->mic_sounds)) {
            MicSound *s = &c->mic_sounds[c->mic_sound_count++];
            *s = {};
            str_set(s->id, f[0]);
            s->clean = atoi(f[1]) != 0;
            s->comp = atoi(f[2]) != 0;
            s->steady = atoi(f[3]) != 0;
            s->gain_db = mic_db_read(f[4]);
            for (i32 b = 0; b < MIC_BANDS; b++) s->bands[b] = mic_db_read(f[5 + b]);
        }
    } else if (!strcmp(key, "folder")) {
        // folder = ignored | C:\Users\me\AppData\Local\VoiceStreams\*\clips-off
        char *f[2] = {};
        if (split_fields(value, f, 2) == 2 && f[1][0] && c->folder_count < COUNT(c->folders)) {
            FolderRule *r = &c->folders[c->folder_count++];
            r->category = category_parse(f[0]);
            str_set(r->path, f[1]);
        }
    } else if (!strcmp(key, "store_folder")) {
        if (value[0] && c->store_seen_count < COUNT(c->store_seen)) str_set(c->store_seen[c->store_seen_count++], value);
    }
}

#pragma comment(lib, "version.lib")

static bool is_java_exe(const char *exe) { return !_stricmp(exe, "java.exe") || !_stricmp(exe, "javaw.exe"); }

// An exe's File description (what Task Manager and the volume mixer show), "" if it has none. A java has none: its
// description is the runtime's (OpenJDK Platform binary), never the name of the game it runs.
static void exe_description(const char *path, char *out, i32 cap)
{
    out[0] = 0;
    if (!path || !path[0]) return;
    const char *file = path;
    for (const char *p = path; *p; p++)
        if (*p == '\\' || *p == '/') file = p + 1;
    if (is_java_exe(file)) return;
    wchar_t w[MAX_PATH];
    utf8_to_wide(path, w, MAX_PATH);
    DWORD size = GetFileVersionInfoSizeW(w, 0);
    if (!size || size > 1 << 20) return;
    void *info = malloc(size);
    if (!info) return;
    struct Lang { WORD lang, code; } *langs = 0;
    UINT n = 0;
    if (GetFileVersionInfoW(w, 0, size, info) && VerQueryValueW(info, L"\\VarFileInfo\\Translation", (void **)&langs, &n) &&
        n >= sizeof *langs) {
        wchar_t key[64];
        swprintf(key, COUNT(key), L"\\StringFileInfo\\%04x%04x\\FileDescription", langs[0].lang, langs[0].code);
        wchar_t *v = 0;
        UINT len = 0;
        if (VerQueryValueW(info, key, (void **)&v, &len) && v && len > 1) {
            wide_to_utf8(v, out, cap);
            // trim
            char *e = out + strlen(out);
            while (e > out && (e[-1] == ' ' || e[-1] == '|')) *--e = 0;
        }
    }
    free(info);
}

// Settings as 0.3.1 wrote them, read once the whole file is, so the order of the lines doesn't matter: each stands in
// only where the file doesn't have the setting in today's form. config_write never writes them.
struct OldSettings {
    i32  link_days;  // share_link_days = 0 to 90, 0 = forever
    bool link_hours; // the file has share_link_hours
    char names[128]; // name_template: what clips and sessions are both named
    bool clip_names, session_names; // the file has these
    MicSound mics[32]; // mic_sound lines of 9 fields, which have no steady
    i32      mic_count;
};

// mic_sound = {0.0.1.00000000}.{...} | clean | comp | gain dB | 5 bands in dB. Nothing levelled the voice then, so
// steady stays off. False when it isn't one; `value` is left as it was.
static bool old_mic_read(const char *value, MicSound *s)
{
    char copy[1024], *f[10] = {};
    str_set(copy, value);
    if (split_fields(copy, f, 10) != 9 || !f[0][0]) return false;
    *s = {};
    str_set(s->id, f[0]);
    s->clean = atoi(f[1]) != 0;
    s->comp = atoi(f[2]) != 0;
    s->gain_db = mic_db_read(f[3]);
    for (i32 b = 0; b < MIC_BANDS; b++) s->bands[b] = mic_db_read(f[4 + b]);
    return true;
}

// Takes a line of the file that is in the old form, and notes the ones that rule an old one out. True when it took it.
static bool old_setting(OldSettings *o, const char *key, char *value)
{
    if (!strcmp(key, "share_link_hours")) o->link_hours = true;
    if (!strcmp(key, "clip_names")) o->clip_names = true;
    if (!strcmp(key, "session_names")) o->session_names = true;
    if (!strcmp(key, "share_link_days")) o->link_days = atoi(value);
    else if (!strcmp(key, "name_template")) str_set(o->names, value);
    else if (!strcmp(key, "mic_sound")) {
        MicSound s;
        if (!old_mic_read(value, &s)) return false;
        if (o->mic_count < COUNT(o->mics)) o->mics[o->mic_count++] = s;
    } else return false;
    return true;
}

static void old_settings_use(const OldSettings &o, Config *c)
{
    // 0.3.1 wrote its standard name for everyone, so that one is no choice: today's standard stays
    if (o.names[0] && strcmp(o.names, "{game} {hh}-{mm} {DD}-{MM}-{YYYY}")) {
        if (!o.clip_names) str_set(c->clip_names, o.names);
        if (!o.session_names) str_set(c->session_names, o.names);
    }
    for (i32 i = 0; i < o.mic_count; i++) {
        bool has = false;
        for (i32 k = 0; k < c->mic_sound_count; k++) has |= !_stricmp(c->mic_sounds[k].id, o.mics[i].id);
        if (!has && c->mic_sound_count < COUNT(c->mic_sounds)) c->mic_sounds[c->mic_sound_count++] = o.mics[i];
    }
    if (!o.link_hours && o.link_days >= 1 && o.link_days <= 90) c->share_link_hours = o.link_days * 24;
}

// There while Send crash reports is on: the player turned it on. settings.txt alone doesn't say so, as Rekodr 0.3.1
// wrote it on for everyone. 0.3.1 leaves the file alone, so a choice made here holds through a start of it.
static Path config_crashes_path(const Paths &paths)
{
    return path_join(paths.config_dir, L"crash-reports.txt");
}

static void config_crashes_keep(bool on, const Paths &paths)
{
    Path file = config_crashes_path(paths);
    if (on == (GetFileAttributesW(file.s) != INVALID_FILE_ATTRIBUTES)) return;
    if (!on) {
        delete_file(file.s);
        return;
    }
    FILE *f = file_new(file);
    if (f) fprintf(f, "Send crash reports was turned on.\n");
    if (!f || !file_new_done(f, file)) log_line("couldn't keep that crash reports are on (%d)", (int)GetLastError());
}

// Written once "Help development?" was answered or closed here, with the answer about usage stats. The settings of a
// version that didn't ask come without it: nothing is sent then until the page was shown (development_due). 0.3.1
// leaves the file alone, so it isn't asked again after a start of it, and a no holds when its settings are put back.
static Path config_asked_path(const Paths &paths)
{
    return path_join(paths.config_dir, L"help-development.txt");
}

// With the file there but held by another program both are off too, and config_load_wait doesn't take that as an answer.
static void config_asked_read(Config *c, const Paths &paths)
{
    char *text = read_file(config_asked_path(paths).s, 0, &c->asked_unread);
    c->development_asked = text != 0;
    if (text ? !strstr(text, "stats = on") : c->setup_done) c->send_stats = false;
    if (!text && c->setup_done) c->send_crashes = false;
    free(text);
}

static void config_asked_keep(const Config &c, const Paths &paths)
{
    if (!c.development_asked) return;
    Path file = config_asked_path(paths);
    const char *want = c.send_stats ? "stats = on\n" : "stats = off\n";
    char *have = read_file(file.s, 0);
    bool same = have && !strcmp(have, want);
    free(have);
    if (same) return;
    FILE *f = file_new(file);
    if (f) fputs(want, f);
    if (!f || !file_new_done(f, file))
        log_line("couldn't keep the answer to Help development (%d)", (int)GetLastError());
}

// Reads settings.txt into `c`. False without one, with `c` the defaults. False too when it is there but couldn't be
// opened or read to its end (another program has it open for a moment): *err then says why, else it is 0. The defaults
// aren't the player's settings in that case: they must be neither written over the file nor recorded or pruned by.
static bool config_load(Config *c, const Paths &paths, DWORD *err = 0)
{
    config_defaults(c, paths);
    char *text = read_file(paths.settings.s, 0, err);
    if (!text) {
        c->desktop_bitrate_mbps = c->bitrate_mbps;
        return false;
    }
    bool hotkeys_seen = false, watch_seen = false;
    OldSettings old = {};
    for (char *line = text, *next; *line; line = next) {
        char *nl = strchr(line, '\n');
        next = nl ? nl + 1 : line + strlen(line);
        if (nl) *nl = 0;
        if (next - line > 1023) line[1023] = 0;
        char *s = trim(line);
        if (!*s || *s == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = trim(s), *value = trim(eq + 1);
        // The file's hotkeys replace the default one; "hotkeys = none" says the player removed them all
        bool none = !strcmp(key, "hotkeys") && !strcmp(value, "none");
        if ((none || !strcmp(key, "hotkey")) && !hotkeys_seen) {
            c->hotkey_count = 0;
            hotkeys_seen = true;
        }
        if (none) continue;
        // Likewise the file's other folders replace the ones found on the PC; "watch = none" is none
        if (!strcmp(key, "watch") && !watch_seen) {
            c->watch_count = 0;
            watch_seen = true;
        }
        if (!strcmp(key, "watch") && !strcmp(value, "none")) continue;
        if (old_setting(&old, key, value)) continue;
        config_set(c, key, value);
    }
    free(text);
    old_settings_use(old, c);
    if (GetFileAttributesW(config_crashes_path(paths).s) == INVALID_FILE_ATTRIBUTES) c->send_crashes = false;
    config_asked_read(c, paths);
    if (c->desktop_bitrate_mbps < 0) c->desktop_bitrate_mbps = c->bitrate_mbps;
    // An empty or relative cache folder would put the cache under a drive's root: the default instead
    if (!path_is_full(c->cache_dir)) c->cache_dir = cache_default_dir(paths.local_dir);
    for (i32 i = 0; i < c->app_count; i++) exe_description(c->apps[i].path, c->apps[i].desc.s, sizeof c->apps[i].desc.s);
    return true;
}

// What Reset all settings keeps: the privacy choices (the setup's Help development page, and Look up games online),
// Download updates by itself, and the folders, which are the save folder, the buffer's and the backup's. The buffer's limits
// stay with its folder: smaller ones would delete the footage in it, unsaved sessions too. So does the backup's limit;
// whether backups run is a setting, and is cleared.
// settings_reset (install.cpp) writes them to kept.txt in the settings folder, and the first run after it takes them
// from there. Uninstall's Also remove my settings deletes kept.txt with the rest.
static const char *const KEPT_KEYS[] = {"send_stats",   "send_crashes", "save_dir",    "buffer_dir",
                                        "buffer_hours", "buffer_gb",    "min_free_gb", "buffer_by_size",
                                        "buffer_size_own", "backup_dir", "backup_cap_gb",
                                        "game_lookup",     "auto_update"};

static Path config_kept_path(const Paths &paths)
{
    return path_join(paths.config_dir, L"kept.txt");
}

static bool config_kept_write(const Config &c, const Paths &paths)
{
    Path file = config_kept_path(paths);
    FILE *f = file_new(file);
    if (!f) return false;
    fprintf(f, "send_stats = %s\nsend_crashes = %s\n", c.send_stats ? "true" : "false",
            c.send_crashes ? "true" : "false");
    fprintf(f, "game_lookup = %d\nauto_update = %s\n", c.game_lookup ? 1 : 0, c.auto_update ? "true" : "false");
    auto path = [&](const char *key, const Path &p) {
        char u[MAX_PATH * 3];
        wide_to_utf8(p.s, u, sizeof u);
        if (u[0]) fprintf(f, "%s = %s\n", key, u);
    };
    path("save_dir", c.save_dir);
    path("buffer_dir", c.buffer_want.s[0] ? c.buffer_want : c.buffer_dir);
    fprintf(f, "buffer_hours = %g\nbuffer_gb = %g\nmin_free_gb = %g\n", c.buffer_hours, c.buffer_gb, c.min_free_gb);
    fprintf(f, "buffer_by_size = %s\nbuffer_size_own = %s\n", c.buffer_by_size ? "true" : "false",
            c.buffer_size_own ? "true" : "false");
    path("backup_dir", c.backup_dir);
    if (c.backup_cap_gb >= 0) fprintf(f, "backup_cap_gb = %g\n", c.backup_cap_gb);
    return file_new_done(f, file);
}

// Sets c's KEPT_KEYS from kept.txt, if there is one, and with `take` deletes the file. Returns
// whether there was one.
static bool config_kept_read(Config *c, const Paths &paths, bool take)
{
    Path p = config_kept_path(paths);
    FILE *f = _wfopen(p.s, L"rb");
    if (!f) return false;
    char line[MAX_PATH * 3 + 32];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = trim(line), *value = trim(eq + 1);
        for (const char *k : KEPT_KEYS)
            if (!strcmp(key, k)) config_set(c, key, value);
    }
    fclose(f);
    if (take) delete_file(p.s);
    return true;
}

static const u32 CONFIG_WAIT_MS = 10000; // a virus scanner, a backup or a sync program is done with a file well before

// config_load for a start of Rekodr, an uninstall or a reset, tried for `ms`. `first` is set when there's no
// settings.txt. False when settings.txt, or with it the answer to Help development, or without it the kept.txt a reset
// left, is there but can't be read (*err says why): then nothing may be written over them.
static bool config_load_wait(Config *c, const Paths &paths, u32 ms, bool *first, DWORD *err)
{
    for (u64 until = GetTickCount64() + ms;; Sleep(100)) {
        *first = !config_load(c, paths, err);
        if (*first && !*err) free(read_file(config_kept_path(paths).s, 0, err));
        if (!*first) *err = c->asked_unread;
        if (!*err) return true;
        if (GetTickCount64() >= until) return false;
    }
}

// The settings as settings.txt has them, into f.
static void config_write(const Config &c, FILE *f)
{
    char u[MAX_PATH * 3];
    auto path = [&](const char *k, const Path &p) { wide_to_utf8(p.s, u, sizeof u); fprintf(f, "%s = %s\n", k, u); };
    auto boolean = [&](const char *k, bool b) { fprintf(f, "%s = %s\n", k, b ? "true" : "false"); };

    fprintf(f, "# " APP_NAME " settings. Options writes this file; it's safe to edit while " APP_NAME " is closed.\n\n");
    path("save_dir", c.save_dir);
    path("buffer_dir", c.buffer_want.s[0] ? c.buffer_want : c.buffer_dir);
    path("cache_dir", c.cache_dir);
    if (c.projects_dir.s[0]) path("projects_dir", c.projects_dir);
    boolean("backup_on", c.backup_on);
    path("backup_dir", c.backup_dir);
    boolean("backup_sessions", c.backup_sessions);
    if (c.backup_cap_gb >= 0) fprintf(f, "backup_cap_gb = %g\n", c.backup_cap_gb);
    fprintf(f, "clip_names = %s\nsession_names = %s\n", c.clip_names, c.session_names);
    boolean("buffer_by_size", c.buffer_by_size);
    boolean("buffer_size_own", c.buffer_size_own);
    fprintf(f, "buffer_hours = %g\nbuffer_gb = %g\n", c.buffer_hours, c.buffer_gb);
    fprintf(f, "min_free_gb = %g\n", c.min_free_gb);
    if (!c.watch_count) fprintf(f, "watch = none\n");
    for (i32 i = 0; i < c.watch_count; i++) path("watch", c.watch_dirs[i]);
    path("discord_dir", c.discord_dir);
    fprintf(f, "\nrecord_mode = %s\n", c.record_mode == RECORD_GAMES ? "games" : "all");
    fprintf(f, "output_idx = %d\nfps = %d\nheight = %d\ncodec = %s\nencoder = %s\nbitrate_mbps = %g\n"
               "desktop_bitrate_mbps = %g\n",
            c.output_idx, c.fps, c.height, c.codec.s, c.encoder.s, c.bitrate_mbps, c.desktop_bitrate_mbps);
    boolean("draw_mouse", c.draw_mouse);
    fprintf(f, "scrub_cache_mb = %u\n", c.scrub_cache_mb);
    fprintf(f, "capture = %s\n", c.capture.s);
    boolean("window_capture", c.window_capture);
    fprintf(f, "preset = %s\nrate_control = %s\ncq = %d\npeak_factor = %g\n", c.preset.s, c.rate_control.s, c.cq,
            c.peak_factor);
    boolean("spatial_aq", c.spatial_aq);
    fprintf(f, "encoder_args = %s\n", c.encoder_args);
    path("resolve", c.resolve);
    for (i32 k = 0; k < EDITOR_KINDS; k++) {
        char key[32];
        snprintf(key, sizeof key, "open_with_%s", EDITOR_IDS[k]);
        path(key, c.editors[k]);
    }
    fputs("open_with_added = ", f);
    char xml[EDITORS_ADDED + 1] = "";
    for (i32 a = 0, n = 0; a < EDITORS_ADDED; a++) {
        if (!c.editors_added[a].s[0]) continue;
        wide_to_utf8(c.editors_added[a].s, u, sizeof u);
        xml[n] = (c.editors_xml >> a) & 1 ? '1' : '0';
        fprintf(f, "%s%s", n++ ? "|" : "", u);
    }
    fprintf(f, "\nopen_with_xml = %s\n", xml);
    fprintf(f, "\n");
    boolean("mic", c.mic);
    fprintf(f, "\nsession_gap_min = %g\nsession_min_length_min = %g\nshare_keep_days = %g\n", c.session_gap_min,
            c.session_min_length_min, c.share_keep_days);
    fprintf(f, "wave_ms = %d\n", c.wave_ms);
    fprintf(f, "folder_warn_gb = %g\n", c.folder_warn_gb);
    fprintf(f, "game_lookup = %d\n", c.game_lookup ? 1 : 0);
    boolean("steam_type_check", c.steam_type_check);
    boolean("raw_warned", c.raw_warned);
    fprintf(f, "raw_upload = %d\n", c.raw_upload);
    boolean("raw_share", c.raw_share);
    boolean("timeline_pin", c.timeline_pin);
    boolean("send_stats", c.send_stats);
    boolean("send_crashes", c.send_crashes);
    boolean("worker_reports", c.worker_reports);
    fprintf(f, "clip_updates = %s\n", c.clip_updates == 1 ? "app" : "auto");
    if (c.test_record) boolean("test_record", c.test_record);
    if (c.dev_scrub_light) boolean("dev_scrub_light", c.dev_scrub_light);
    if (!c.dev_xmp_markers) boolean("dev_xmp_markers", c.dev_xmp_markers);
    boolean("auto_update", c.auto_update);
    boolean("update_chip", c.update_chip);
    boolean("update_when_away", c.update_when_away);
    boolean("tooltips", c.tooltips);
    fprintf(f, "seen_version = %s\n", c.seen_version);
    boolean("flat_look", c.flat_look);
    boolean("setup_done", c.setup_done);
    if (!c.setup_done) fprintf(f, "setup_page = %d\n", c.setup_page);
    if (c.sgdb_key[0]) fprintf(f, "sgdb_key = %s\n", c.sgdb_key);
    if (strcmp(c.art_service.s, ART_SERVICE_HOST)) fprintf(f, "art_service = %s\n", c.art_service.s); // once changed
    fprintf(f, "r2_account = %s\nr2_access_key = %s\nr2_bucket = %s\nr2_public_url = %s\n",
            c.r2_account, c.r2_access_key, c.r2_bucket, c.r2_public_url);
    fprintf(f, "r2_read_cap = %d\nr2_read_rate = %d\n", c.r2_read_cap, c.r2_read_rate);
    fprintf(f, "link_uploaders = %s\n", c.link_uploaders);
    fprintf(f, "share_max_mb = %g\nshare_min_quality = %d\n", c.share_max_mb, c.share_min_quality);
    fprintf(f, "social_copy_mb = %g\n", c.social_copy_mb);
    for (i32 i = 0; i < 6; i++)
        fprintf(f, "share_kbps_%d_30 = %d\nshare_kbps_%d_60 = %d\n", SHARE_KBPS_HEIGHTS[i], c.share_kbps[i][0],
                SHARE_KBPS_HEIGHTS[i], c.share_kbps[i][1]);
    boolean("share_kbps_custom", c.share_kbps_custom);
    boolean("share_link_page", c.share_link_page);
    boolean("auto_marks", c.auto_marks);
    for (i32 g = 0; g < AMG_COUNT; g++) {
        char ev[256];
        am_events_text(c.auto_marks_events[g], ev, sizeof ev);
        fprintf(f, "auto_marks_%s_on = %s\nauto_marks_%s = %s\n", AM_GAMES[g].key, c.auto_marks_on[g] ? "true" : "false",
                AM_GAMES[g].key, ev);
    }
    fprintf(f, "war_thunder_name = %s\n", c.wt_name);
    fprintf(f, "rust_binds = ");
    for (i32 i = 0, n = 0; i < RUST_BIND_COUNT; i++)
        if (c.rust_binds & (1u << i)) fprintf(f, "%s%s", n++ ? "," : "", RUST_BIND_WORDS[i]);
    fprintf(f, "\n");
    for (i32 i = 0; i < c.am_plugin_count; i++) {
        char ev[256];
        am_events_text(c.am_plugin[i].events, ev, sizeof ev);
        fprintf(f, "am_events_plugin_%s = %s\n", c.am_plugin[i].folder, ev);
    }
    boolean("ach_marks", c.ach_marks);
    fprintf(f, "ach_rarer = %d\n", c.ach_rarer);
    fprintf(f, "share_link_hours = %d\n", c.share_link_hours);
    fprintf(f, "share_height = %d\n", c.share_height);
    fprintf(f, "embed_style = %s\n", embed_style_id(c.embed_style));
    boolean("render_edits", c.render_edits);
    fprintf(f, "save_height = %d\n", c.save_h);
    boolean("clock_24h", c.clock_24h);
    boolean("timeline_live", c.timeline_live);
    boolean("timeline_rows_by_time", c.timeline_rows_by_time);
    boolean("timeline_rows_in_view", c.timeline_rows_in_view);
    boolean("timeline_colours", c.timeline_colours);
    fprintf(f, "timeline_colour_brightness = %g\ntimeline_colour_vividness = %g\n", c.timeline_col_bright,
            c.timeline_col_vivid);
    fprintf(f, "timeline_colour_darkest = %g\ntimeline_colour_blend = %g\n", c.timeline_col_dark, c.timeline_col_blend);
    fprintf(f, "popup_monitor = %d\npopup_corner = %s\n", c.popup_monitor, corner_name(c.popup_corner));
    fprintf(f, "popup_monitor_game = %d\npopup_corner_game = %s\n", c.popup_monitor_game,
            corner_name(c.popup_corner_game));
    fprintf(f, "toast_clip = %s\n", toast_clip_name(c.toast_clip));
    boolean("custom_sounds", c.custom_sounds);
    fprintf(f, "sound_volume = %d\n", c.sound_volume);
    for (i32 e = 0; e < SOUND_EVENT_COUNT; e++) {
        const SoundPick &p = c.sounds[e];
        fprintf(f, "sound_%s = %s\n", SOUND_EVENTS[e].key, p.on ? "on" : "off");
        fprintf(f, "sound_%s_volume = %d\n", SOUND_EVENTS[e].key, p.volume);
        if (p.own.s[0]) {
            char k[64];
            snprintf(k, sizeof k, "sound_%s_file", SOUND_EVENTS[e].key);
            path(k, p.own);
        }
    }
    boolean("voice_mono", c.voice_mono);
    boolean("cam_on", c.cam_on);
    fprintf(f, "cam_device = %s\n", c.cam_device.s);
    boolean("mic_raw", c.mic_raw);
    {
        char mix[64];
        clip_mix_text(c.clip_audio.mix, mix, sizeof mix);
        fprintf(f, "clip_mix = %s\nclip_mix_mic = %s\nclip_tracks = %s\n", mix, c.clip_audio.mic_raw ? "raw" : "effects",
                c.clip_audio.main_only ? "main" : "all");
    }
    fprintf(f, "primary_mic = %s\ntimeline_mic = %s\n", c.primary_mic, c.timeline_mic);
    boolean("dev_log", c.dev_log);
    fprintf(f, "accent = %06x\ncard_width = %d\ngames_collapsed = %d\n", c.accent, c.card_width, c.games_collapsed ? 1 : 0);
    fprintf(f, "row_colours = ");
    for (i32 i = 0; i < ROW_COLOURS; i++) fprintf(f, "%s%06x", i ? "," : "", c.row_colour[i]);
    fprintf(f, "\n");
    fprintf(f, "unsaved_collapsed = %d\nside_folders = %d\n", c.unsaved_collapsed ? 1 : 0, c.side_folders ? 1 : 0);
    fprintf(f, "timeline_lane = %d\n", c.timeline_lane);
    fprintf(f, "timeline_top = %g\ntimeline_names = %d\ntimeline_simple = %d\n", c.timeline_top, c.timeline_names,
            c.timeline_simple ? 1 : 0);
    fprintf(f, "play_volume = %g\n", c.play_volume);
    boolean("play_muted", c.play_muted);
    fprintf(f, "input_busy = %d\nbusy_step_ms = %d\n", c.input_busy ? 1 : 0, c.busy_step_ms);
    fprintf(f, "timeline_show = %s\nfront_window = %d\nplugins_off = %s\n", c.timeline_show, c.front_window ? 1 : 0,
            c.plugins_off);
    fprintf(f, "auto_marks_open = %s\n", c.am_open);
    fprintf(f, "editor_top = %g\neditor_side = %g\neditor_lane = %d\neditor_zoom_view = %d\n", c.editor_top, c.editor_side,
            c.editor_lane, c.editor_zoom_view);
    fprintf(f, "\n# hotkey = keys | action | the one game it's for\n");
    if (!c.hotkey_count) fprintf(f, "hotkeys = none\n");
    for (i32 i = 0; i < c.hotkey_count; i++) {
        const Hotkey &h = c.hotkeys[i];
        fprintf(f, "hotkey = %s | %s", h.keys.s, h.action.s);
        if (h.game.s[0]) fprintf(f, " | %s", h.game.s);
        fprintf(f, "\n");
    }
    fprintf(f, "\n# app = exe | name | category | session mode | bitrate (Mbps) | fps | rate control | quality | preset"
               " | height | where it was last heard | capture window | clip saved | mic | save height\n"
               "# (a game's own settings; 0 or empty = the default. capture window and mic: 1 = yes, -1 = no."
               " clip saved: full, small or off. save height: 1080, 720 or 480, -1 = as recorded)\n");
    for (i32 i = 0; i < c.app_count; i++) {
        const AppInfo &a = c.apps[i];
        fprintf(f, "app = %s | %s | %s | %s | %g | %d | %s | %d | %s | %d | %s | %d | %s | %d | %d\n", a.exe.s, a.name.s,
                category_name(a.category), session_mode_name(a.session_mode), a.rec.bitrate_mbps, a.rec.fps,
                a.rec.rate_control.s, a.rec.cq, a.rec.preset.s, a.rec.height, a.path, a.rec.window,
                toast_clip_name(a.toast_clip), a.mic, a.save_h);
    }
    fprintf(f, "\n# mic_device = on | off, mono | stereo, name | endpoint id (a mic added, on a track of its own)\n");
    for (i32 i = 0; i < c.input_count; i++)
        fprintf(f, "mic_device = %s | %s | %s | %s\n", c.inputs[i].on ? "on" : "off", c.inputs[i].stereo ? "stereo" : "mono",
                c.inputs[i].name, c.inputs[i].id);
    fprintf(f, "\n# mic_sound = endpoint id | clean | compress | steady | gain dB | EQ dB at 100, 300, 1k, 3k, "
               "8k Hz\n");
    for (i32 i = 0; i < c.mic_sound_count; i++) {
        const MicSound &s = c.mic_sounds[i];
        fprintf(f, "mic_sound = %s | %d | %d | %d | %g", s.id, s.clean ? 1 : 0, s.comp ? 1 : 0, s.steady ? 1 : 0,
                s.gain_db);
        for (i32 b = 0; b < MIC_BANDS; b++) fprintf(f, " | %g", s.bands[b]);
        fprintf(f, "\n");
    }
    fprintf(f, "\n# folder = category | path (every app in it or below it, unless the app has its own category)\n");
    for (i32 i = 0; i < c.folder_count; i++)
        fprintf(f, "folder = %s | %s\n", category_name(c.folders[i].category), c.folders[i].path);
    fprintf(f, "\n# store_folder = path (a store's game folder, added as a folder rule once and never again)\n");
    for (i32 i = 0; i < c.store_seen_count; i++) fprintf(f, "store_folder = %s\n", c.store_seen[i]);
}

// Writes settings.txt (through a temp file, so a crash mid-write never leaves half a file).
// The settings that changed between two settings.txt texts, one line each in the normal log: "settings: key = value"
// for a line that's new, "settings: removed <line>" for one gone whose key has no new line (a hotkey, an app). A
// secret's value (setup_secret: keys, tokens, the Cloudflare account) isn't logged, only that it changed. Over 20 at
// once are only counted.
static bool setup_secret(const char *key); // setupcode.cpp
static void config_log_changes(const char *was, const char *now)
{
    struct Line {
        const char *s;
        i32 n;
    };
    auto lines = [](const char *t, Line *out, i32 cap) {
        i32 n = 0;
        for (const char *p = t; p && *p && n < cap;) {
            const char *e = strchr(p, '\n');
            i32 len = e ? (i32)(e - p) : (i32)strlen(p);
            while (len && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;
            if (len && p[0] != '#') out[n++] = {p, len};
            p = e ? e + 1 : 0;
        }
        return n;
    };
    auto has = [](const Line *in, i32 n, Line l) {
        for (i32 i = 0; i < n; i++)
            if (in[i].n == l.n && !memcmp(in[i].s, l.s, l.n)) return true;
        return false;
    };
    auto key_len = [](Line l) {
        const char *eq = (const char *)memchr(l.s, '=', l.n);
        i32 k = eq ? (i32)(eq - l.s) : l.n;
        while (k && l.s[k - 1] == ' ') k--;
        return k;
    };
    static Line a[1024], b[1024];
    i32 an = lines(was, a, COUNT(a)), bn = lines(now, b, COUNT(b));
    // Each change: a line that's new, or one gone that no new line of its key replaces
    auto each = [&](auto fn) {
        for (i32 i = 0; i < bn; i++)
            if (!has(a, an, b[i])) fn(b[i], true);
        for (i32 i = 0; i < an; i++) {
            if (has(b, bn, a[i])) continue;
            i32 k = key_len(a[i]);
            bool replaced = false;
            for (i32 j = 0; j < bn && !replaced; j++)
                replaced = key_len(b[j]) == k && !memcmp(b[j].s, a[i].s, k) && !has(a, an, b[j]);
            if (!replaced) fn(a[i], false);
        }
    };
    i32 changed = 0;
    each([&](Line, bool) { changed++; });
    if (changed > 20) {
        log_line("settings: %d lines changed", changed);
        return;
    }
    each([&](Line l, bool added) {
        char key[64];
        snprintf(key, sizeof key, "%.*s", key_len(l), l.s);
        if (setup_secret(key)) log_line("settings: %s %s", key, added ? "changed" : "removed");
        else if (added) log_line("settings: %.*s", l.n, l.s);
        else log_line("settings: removed %.*s", l.n, l.s);
    });
}

static bool config_save(const Config &c, const Paths &paths)
{
    config_crashes_keep(c.send_crashes, paths);
    config_asked_keep(c, paths);
    FILE *f = file_new(paths.settings);
    if (!f) return false;
    config_write(c, f);
    char *was = read_file(paths.settings.s, 0);
    bool ok = file_new_done(f, paths.settings);
    char *now = ok ? read_file(paths.settings.s, 0) : 0;
    if (was && now) config_log_changes(was, now);
    free(was);
    free(now);
    return ok;
}
