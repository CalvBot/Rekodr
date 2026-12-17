// Tests for the parts of Rekodr that are plain logic: parsing, folder rules, the settings file. `test.bat` builds
// this into build\tests.exe and runs it; it exits with the number of failures.
//
// It is the whole program (rekodr.cpp) with its entry point renamed, so every function can be called as it is.
// Nothing here starts the recorder, opens a window or touches the real settings: testguard.h refuses every change
// to a real Rekodr's folders.

#include "testguard.h"
#define wWinMain rekodr_main
#include "rekodr.cpp"
#undef wWinMain

static i32 g_failed, g_checked;

#define T(cond) \
    do { \
        g_checked++; \
        if (!(cond)) { \
            g_failed++; \
            printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

// A test: TEST(test_name) { ... } in place of a function. main runs them in the order they are defined, the files
// tests.cpp includes counted where their #include is; with REKODR_TESTS set ("test_a,test_b"), only those.
static void (*g_tests[512])();
static const char *g_test_names[COUNT(g_tests)];
static i32 g_test_count;
struct TestAdd {
    TestAdd(void (*fn)(), const char *name)
    {
        if (g_test_count == COUNT(g_tests)) {
            printf("FAILED: more tests than g_tests holds\n");
            exit(1);
        }
        g_test_names[g_test_count] = name;
        g_tests[g_test_count++] = fn;
    }
};
#define TEST(name) \
    static void name(); \
    static TestAdd name##_add(name, #name); \
    static void name()

// The tests run as a test copy (REKODR_HOME), which records only its test picture: while one of these lives, this
// thread builds captures as the real Rekodr does, for the screen, a window or a camera. Its home, folders, pipes and
// names stay the test copy's.
struct AsRealCopy {
    bool keep;
    AsRealCopy() { keep = t_real_capture; t_real_capture = true; }
    ~AsRealCopy() { t_real_capture = keep; }
};

// Ends a test home's Windows credentials (rekodr-<its hash>/..., as r2/s3.cpp and gamedb.cpp name them): each one
// there is deleted, and each is a failure, as a test home must leave none behind (`say` prints which). Returns how
// many there were.
static i32 test_home_creds_end(const wchar_t *home, bool say = true)
{
    wchar_t filter[32];
    swprintf(filter, COUNT(filter), L"rekodr-%08x/*", home_hash(home));
    DWORD n = 0;
    PCREDENTIALW *creds = 0;
    if (!CredEnumerateW(filter, 0, &n, &creds)) return 0;
    for (DWORD i = 0; i < n; i++) {
        g_failed++;
        if (say) printf("FAILED: the test home %ls left the credential %ls\n", home, creds[i]->TargetName);
        CredDeleteW(creds[i]->TargetName, creds[i]->Type, 0);
    }
    CredFree(creds);
    return (i32)n;
}

// test_home_creds_end finds and deletes what a test home left, and only that home's
TEST(test_home_creds_left)
{
    wchar_t temp[MAX_PATH], home[MAX_PATH], other[MAX_PATH], target[64], other_target[64];
    GetTempPathW(MAX_PATH, temp);
    swprintf(home, MAX_PATH, L"%srekodr-test-creds-%lu", temp, GetCurrentProcessId());
    swprintf(other, MAX_PATH, L"%s-other", home);
    swprintf(target, COUNT(target), L"rekodr-%08x/r2", home_hash(home));
    swprintf(other_target, COUNT(other_target), L"rekodr-%08x/r2", home_hash(other));
    char blob[] = "not a key";
    CREDENTIALW cred = {};
    cred.Type = CRED_TYPE_GENERIC;
    cred.CredentialBlobSize = (DWORD)strlen(blob);
    cred.CredentialBlob = (LPBYTE)blob;
    cred.Persist = CRED_PERSIST_SESSION;
    cred.UserName = (wchar_t *)L"rekodr";
    cred.TargetName = target;
    T(CredWriteW(&cred, 0));
    cred.TargetName = other_target;
    T(CredWriteW(&cred, 0));
    i32 failed = g_failed;
    T(test_home_creds_end(home, false) == 1 && g_failed == failed + 1);
    g_failed = failed;
    PCREDENTIALW left = 0;
    T(!CredReadW(target, CRED_TYPE_GENERIC, 0, &left));
    T(CredReadW(other_target, CRED_TYPE_GENERIC, 0, &left));
    if (left) CredFree(left);
    CredDeleteW(other_target, CRED_TYPE_GENERIC, 0);
    T(test_home_creds_end(home) == 0 && test_home_creds_end(other) == 0 && g_failed == failed);
}

// The window's caption: name and version for a release; a dev build adds "dev" and its commit, or "dev" alone
TEST(test_window_title)
{
    wchar_t t[64];
    ui_window_title(t, COUNT(t), true, "9edefa9");
    T(!wcscmp(t, L"" APP_NAME L" " REKODR_VERSION));
    ui_window_title(t, COUNT(t), false, "9edefa9");
    T(!wcscmp(t, L"" APP_NAME L" " REKODR_VERSION L" dev 9edefa9"));
    ui_window_title(t, COUNT(t), false, "");
    T(!wcscmp(t, L"" APP_NAME L" " REKODR_VERSION L" dev"));
}

// The game picker's rows, and which picks are custom games or may be told to the art service
TEST(test_game_pick)
{
    const char games[3][64] = {"Minecraft", "Desktop", "Other"};
    const char online[2][128] = {"Simon", "Simon Says"};
    const i32 years[2] = {1978, 1990};
    GamePickRow rows[7];
    // Typed, nothing from the list or the art service: the name as typed, alone
    i32 n = game_pick_rows("simon", games, 3, 0, 0, online, years, 0, rows, 7);
    T(n == 1 && rows[0].kind == PICK_TYPED && !strcmp(rows[0].name, "simon") && !game_pick_known(rows[0]));
    // The art service's answer: its rows; the typed row goes, as a row has that name
    n = game_pick_rows("simon", games, 3, 0, 0, online, years, 2, rows, 7);
    T(n == 2 && rows[0].kind == PICK_ONLINE && !strcmp(rows[0].name, "Simon") && rows[0].year == 1978);
    T(rows[1].kind == PICK_ONLINE && game_pick_known(rows[0]));
    // A library game that matches, then the name as typed
    n = game_pick_rows("mine", games, 3, 0, 0, online, years, 0, rows, 7);
    T(n == 2 && rows[0].kind == PICK_LIBRARY && !strcmp(rows[0].name, "Minecraft") && game_pick_known(rows[0]));
    T(rows[1].kind == PICK_TYPED && !strcmp(rows[1].name, "mine"));
    // Nothing typed: the library's games, Other left out; Desktop isn't a known game
    n = game_pick_rows("", games, 3, 0, 0, online, years, 0, rows, 7);
    T(n == 2 && !strcmp(rows[1].name, "Desktop") && !game_pick_known(rows[1]));
    // The games list's answer comes with the key: an exact name first, the library's next, then the list's, and the
    // name as typed last; list games are known
    const char lib2[2][64] = {"Terraria Mods", "Desktop"};
    const char local[3][128] = {"Terraria", "Terraria: Otherworld", "Terra Nil"};
    n = game_pick_rows("terraria", lib2, 2, local, 3, online, years, 0, rows, 7);
    T(n == 4 && rows[0].kind == PICK_LIST && !strcmp(rows[0].name, "Terraria") && game_pick_known(rows[0]));
    T(rows[1].kind == PICK_LIBRARY && !strcmp(rows[1].name, "Terraria Mods"));
    T(rows[2].kind == PICK_LIST && !strcmp(rows[2].name, "Terraria: Otherworld"));
    // ... the typed row isn't there, as a row has that name; with "terra" it is, last
    n = game_pick_rows("terra", lib2, 2, local, 3, online, years, 0, rows, 7);
    T(n == 5 && rows[0].kind == PICK_LIBRARY && rows[4].kind == PICK_TYPED && !strcmp(rows[4].name, "terra"));
    // The art service's answer goes under the list's, one row a name, and moves no row above it
    const char online2[3][128] = {"Terraria", "TERRA-RIA", "Terrarium"};
    const i32 years2[3] = {2011, 2012, 2020};
    GamePickRow before[7];
    i32 nb = game_pick_rows("terraria", lib2, 2, local, 3, online2, years2, 0, before, 7);
    n = game_pick_rows("terraria", lib2, 2, local, 3, online2, years2, 3, rows, 7);
    T(n == nb + 1 && rows[nb].kind == PICK_ONLINE && !strcmp(rows[nb].name, "Terrarium"));
    for (i32 i = 0; i < nb; i++) T(!strcmp(rows[i].name, before[i].name) && rows[i].kind == before[i].kind);
    // The rows never pass `max`, the typed row kept
    n = game_pick_rows("terr", lib2, 2, local, 3, online2, years2, 3, rows, 4);
    T(n == 4 && rows[3].kind == PICK_TYPED);
    GamePickRow listed = {"Terraria", 0, PICK_LIST};
    game_set_custom("Terraria", true);
    game_pick_filed(listed);
    T(!game_is_custom("Terraria"));
    // A typed pick is a custom game until it's picked from the art service
    game_set_custom("Simon", false);
    GamePickRow typed = {"Simon", 0, PICK_TYPED}, lib_row = {"Simon", 0, PICK_LIBRARY}, svc = {"Simon", 1978, PICK_ONLINE};
    game_pick_filed(typed);
    T(game_is_custom("simon") && !game_pick_known(lib_row));
    GameInfo g;
    T(!gamedb_for_art("Simon", &g));
    game_pick_filed(svc);
    T(!game_is_custom("Simon") && game_pick_known(lib_row));
}

TEST(test_select_range)
{
    const u64 keys[] = {10, 20, 30, 40, 50};
    i32 lo = -1, hi = -1;
    T(lib_range_bounds(keys, 5, 20, 40, &lo, &hi) && lo == 1 && hi == 3); // anchor before
    T(lib_range_bounds(keys, 5, 50, 20, &lo, &hi) && lo == 1 && hi == 4); // anchor after
    T(lib_range_bounds(keys, 5, 30, 30, &lo, &hi) && lo == 2 && hi == 2); // the anchor itself
    T(lib_range_bounds(keys, 5, 99, 40, &lo, &hi) && lo == 3 && hi == 3); // anchor not shown: that card alone
    T(lib_range_bounds(keys, 5, 0, 10, &lo, &hi) && lo == 0 && hi == 0);  // no anchor
    T(!lib_range_bounds(keys, 5, 20, 99, &lo, &hi));                      // the card isn't shown
}

// Tags: how a typed one is made into a tag, putting tags on and off a list, and searching for them
TEST(test_tags)
{
    char t[LIB_TAG_MAX];
    lib_tag_clean("  #Ace,|Shot ", t, sizeof t);
    T(!strcmp(t, "aceshot"));
    char tags[LIB_TAGS_MAX] = "";
    T(lib_tag_set(tags, sizeof tags, "ace", true) && !strcmp(tags, "ace"));
    T(lib_tag_set(tags, sizeof tags, "funny", true) && !strcmp(tags, "ace,funny"));
    T(lib_tag_set(tags, sizeof tags, "ace", true) && !strcmp(tags, "ace,funny")); // already on
    T(lib_tag_has(tags, "funny") && !lib_tag_has(tags, "fun") && lib_tag_has(tags, ""));
    T(!lib_tag_has("", ""));
    T(lib_tags_match(tags, "#ace") && !lib_tags_match(tags, "#fun") && lib_tags_match(tags, "fun"));
    T(lib_tag_set(tags, sizeof tags, "ace", false) && !strcmp(tags, "funny"));
    T(lib_tag_set(tags, sizeof tags, "funny", false) && !strcmp(tags, ""));
    char small_list[8] = "abc";
    T(!lib_tag_set(small_list, sizeof small_list, "defgh", true) && !strcmp(small_list, "abc")); // no room
}

// A rename shows at once, and a scan that listed the folder before it can't bring the old name back; one started
// after it ends that.
TEST(test_rename_kept)
{
    Library &lib = g_app.library;
    LibItem it = {};
    it.key = 7;
    it.kind = LIB_SESSIONS;
    str_set(it.name, "Minecraft 18-28");
    lib.items[0] = g_lib.items[0] = it;
    lib.item_count = g_lib.item_count = 1;
    g_lib.scans = 3; // scan 3 is running
    g_lib.renamed_count = 0;
    lib_item_renamed(it, "Herobrine event");
    T(!strcmp(lib.items[0].name, "Herobrine event") && !strcmp(g_lib.items[0].name, "Herobrine event"));
    LibItem clip = it; // a clip with the same key is another file
    clip.kind = LIB_CLIPS;
    LibItem listed[2] = {it, clip}; // what scan 3 found before the rename
    lib_publish(listed, 2);
    T(!strcmp(g_lib.items[0].name, "Herobrine event") && !strcmp(g_lib.items[1].name, "Minecraft 18-28"));
    lib_renames_listed(3); // scan 3 ends: its rename is still needed
    T(g_lib.renamed_count == 1);
    lib_renames_listed(4); // scan 4 started after it
    T(g_lib.renamed_count == 0);
    lib.item_count = g_lib.item_count = 0;
    g_lib.scans = 0;
}

// Clicks on cards: which select, which play, and where the anchor goes. Keys 1 to 10 in the grid's order.
TEST(test_card_clicks)
{
    Library &lib = g_app.library;
    lib.item_count = lib.shown_count = 10;
    for (i32 i = 0; i < 10; i++) {
        lib.items[i] = {};
        lib.items[i].key = 10 - i; // items in any order; the grid's order is lib.shown
        lib.shown[i] = 9 - i;
    }
    lib_sel_clear();
    T(!lib_card_click(4, false, false, false) && lib.selected_count == 0); // a plain click plays
    T(lib_card_click(3, false, false, true) && lib.selected_count == 1 && lib.select_anchor == 3); // the tick box
    T(lib_card_click(7, true, false, true) && lib.selected_count == 5); // Shift on a tick box: 3 to 7
    T(lib.select_anchor == 7 && lib_selected(5) && !lib_selected(8)); // the Shift-clicked card is the anchor
    T(lib_card_click(1, true, false, false) && lib.selected_count == 7 && lib.select_anchor == 1); // 1 to 7
    T(lib_card_click(4, true, false, false) && lib.selected_count == 3 && lib.select_anchor == 4); // a ticked one:
    T(!lib_selected(1) && !lib_selected(4) && lib_selected(5) && lib_selected(7));        // 1 to 4 off
    T(lib_card_click(6, true, false, false) && lib.selected_count == 1 && lib_selected(7)); // 4 to 6 off
    T(lib_card_click(9, true, false, false) && lib.selected_count == 4 && lib.select_anchor == 9); // 6 to 9 on
    T(lib_card_click(10, false, false, false) && lib_selected(10) && lib.select_anchor == 10); // a click while selecting
    T(lib_card_click(9, false, true, false) && !lib_selected(9) && lib.select_anchor == 9);   // Ctrl: off
    T(lib_card_click(9, false, false, false) && lib_selected(9) && lib.select_anchor == 9);   // and on again
    T(lib_card_click(9, false, true, false) && !lib_selected(9) && lib.select_anchor == 9); // Ctrl: off again
    lib_sel_clear();
    T(lib.select_anchor == 0);
    T(lib_card_click(6, true, false, false) && lib.selected_count == 1 && lib.select_anchor == 6); // Shift, none: alone
    T(lib_card_click(8, true, false, false) && lib.selected_count == 3); // 6 to 8
    lib_sel_clear();
    T(lib_card_click(2, false, true, false) && lib.select_anchor == 2); // Ctrl + click
    T(lib_card_click(10, true, false, false) && lib.selected_count == 9);
    lib_sel_clear();
    lib_sel_all();
    T(lib.selected_count == 10 && lib.select_anchor == 1);
    lib_sel_clear();
    lib.item_count = lib.shown_count = 0;
}

// Copies of a file (same size and time) each get a key of their own; the first keeps the plain one.
TEST(test_unique_keys)
{
    static u64 seen[LIB_MAX_ITEMS * 2];
    memset(seen, 0, sizeof seen);
    u64 a = lib_key_unique(seen, 42, "Clip");
    u64 b = lib_key_unique(seen, 42, "Clip - Copy");
    u64 c = lib_key_unique(seen, 42, "Clip"); // the same name again, in another folder
    T(a == 42 && b != 42 && c != 42 && c != b);
    T(lib_key_unique(seen, 7, "Other") == 7);
    T(lib_key_unique(seen, 42 + LIB_MAX_ITEMS * 2, "Same slot") == 42 + LIB_MAX_ITEMS * 2);
}

// The player's sound menu: all of a file's tracks ticked plays its Mix, any fewer plays the ticked ones.
TEST(test_sound_plan)
{
    i32 out[MEDIA_MAX_TRACKS];
    T(lib_sound_plan(true, 4, 0, out) == -1);                          // Mix + 3, all ticked: the Mix
    T(lib_sound_plan(true, 4, 0xe, out) == -1);                        // every bit set is the same
    T(lib_sound_plan(true, 4, 0xa, out) == 2 && out[0] == 1 && out[1] == 3); // two of three
    T(lib_sound_plan(true, 4, 0x4, out) == 1 && out[0] == 2);          // one
    T(lib_sound_plan(false, 3, 0, out) == 3 && out[0] == 0 && out[2] == 2); // no Mix: all of them, each
    T(lib_sound_plan(false, 3, 0x2, out) == 1 && out[0] == 1);
    T(lib_sound_plan(false, 1, 0, out) == 1 && out[0] == 0);           // one track
}

// A test copy records video only when its settings say test_record = true, and sound never: it opens no audio
// capture client, an app's or a mic's, whatever its settings; the real Rekodr always records.
TEST(test_capture_allowed)
{
    static Config c;
    config_defaults(&c, g_app.paths);
    T(!wcscmp(c.buffer_dir.s, path_join(c.save_dir, L"buffer").s)); // a new install's buffer: in its save folder
    {
        AsRealCopy real;
        T(capture_allowed(c));
    }
    T(is_test_copy() && !capture_allowed(c));
    T(!rr_records_video(c, "") && rr_records_video(c, "--test-source")); // no buffer unless asked
    c.test_record = true;
    T(capture_allowed(c) && rr_records_video(c, ""));
    LONG opened = g_audio_clients;
    CoInitializeEx(0, COINIT_MULTITHREADED);
    IAudioClient *client = 0;
    T(audio_client_open(0, GetCurrentProcessId(), &client) == E_ACCESSDENIED && !client);
    IMMDeviceEnumerator *en = device_enumerator();
    IMMDevice *dev = 0;
    if (en && SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, eConsole, &dev))) {
        T(audio_client_open(dev, 0, &client) == E_ACCESSDENIED && !client);
        dev->Release();
    }
    // Started to record sound, but held to one process: no other process and no mic
    SetEnvironmentVariableW(L"REKODR_TEST_SOUND", L"1");
    wchar_t only[16];
    swprintf(only, COUNT(only), L"%lu", GetCurrentProcessId() + 4);
    SetEnvironmentVariableW(L"REKODR_TEST_SOUND_PID", only);
    T(test_sound() && test_sound_pid() == GetCurrentProcessId() + 4);
    T(audio_client_open(0, GetCurrentProcessId(), &client) == E_ACCESSDENIED && !client);
    if (en && SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, eConsole, &dev))) {
        T(audio_client_open(dev, 0, &client) == E_ACCESSDENIED && !client);
        dev->Release();
    }
    SetEnvironmentVariableW(L"REKODR_TEST_SOUND_PID", 0);
    SetEnvironmentVariableW(L"REKODR_TEST_SOUND", 0);
    T(!test_sound_pid());
    if (en) en->Release();
    T(g_audio_clients == opened);
    // and video only from the test picture: never the screen, a window or a camera, whatever its flags
    T(rr_wants_test_source("") && rr_wants_test_source("--test-source"));
    static CapSpec spec;
    RecSettings rs = {};
    rs.fps = 30;
    rs.hmonitor = 7;
    str_set(rs.codec.s, "h264");
    capture_spec(&spec, VENDOR_CPU, rs, true);
    T(spec.test && !strncmp(spec.graph, "testsrc2=", 9));
    T(video_source_allowed("testsrc2=size=64x64") && video_source_allowed("color=c=black"));
    T(!video_source_allowed("gfxcapture=hmonitor=7") && !video_source_allowed("ddagrab=output_idx=0") &&
      !video_source_allowed("dshow"));
    {
        static Capture c;
        CapRun r = {};
        T(!cap_graph(&c, &r, "gfxcapture=hmonitor=7:max_framerate=30", false) && strstr(c.error, "test picture"));
        cap_run_free(&r);
        static CamRun cr;
        T(!cam_open(&cr, "dshow", "video=Any camera", false, VENDOR_CPU, Path{}, 0) && strstr(cr.error, "camera"));
        u64 h;
        T(!screen_sample(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), 0, &h));
    }
    AsRealCopy real;
    T(!rr_wants_test_source("") && video_source_allowed("gfxcapture=hmonitor=7"));
}

// A test copy uses only a service on this PC, whatever its settings say, and never sends stats or settings
TEST(test_test_copy_local_service)
{
    T(service_host_local("127.0.0.1") && service_host_local("http://127.0.0.1:8787") &&
      service_host_local("localhost:8787") && service_host_local("https://LOCALHOST/x") &&
      service_host_local("[::1]:8787"));
    T(!service_host_local(ART_SERVICE_HOST) && !service_host_local("127.0.0.1.example.org") &&
      !service_host_local("localhost.example.org") && !service_host_local("http://10.0.0.1:8787") &&
      !service_host_local("[::2]") && !service_host_local(""));
    T(is_test_copy());
    char keep[sizeof g_gamedb.service], keep_key[sizeof g_gamedb.service_key];
    str_set(keep, g_gamedb.service);
    str_set(keep_key, g_gamedb.service_key);
    gamedb_set_service(ART_SERVICE_HOST);
    T(!g_gamedb.service[0] && !g_gamedb.service_key[0]);
    // Stats and settings stay off even with a service set and the settings asking for them
    Config &c = g_app.config;
    bool stats = c.send_stats, lookup = c.game_lookup;
    c.send_stats = c.game_lookup = true;
    str_set(g_gamedb.service, "127.0.0.1:9");
    T(!tel_games_on());
    c.send_stats = stats;
    c.game_lookup = lookup;
    str_set(g_gamedb.service_key, keep_key);
    str_set(g_gamedb.service, keep);
}

static bool remove_tree(const Path &dir);

// A modal call on the main thread (a shell box, a file picker, the tray's menu) reads as waiting to the watchdog, not
// as stuck, and the state before it comes back; on another thread it changes nothing.
TEST(test_diag_modal)
{
    DWORD main_tid = g_diag.main_tid;
    LONG waiting = g_diag.waiting;
    g_diag.main_tid = GetCurrentThreadId();
    g_diag.waiting = 0;
    {
        DiagModal modal;
        T(g_diag.waiting == 1);
        {
            DiagModal inner;
            T(g_diag.waiting == 1);
        }
        T(g_diag.waiting == 1);
    }
    T(g_diag.waiting == 0);
    HANDLE t = CreateThread(0, 0, [](void *) -> DWORD {
        DiagModal modal;
        return (DWORD)g_diag.waiting;
    }, 0, 0, 0);
    DWORD seen = 1;
    T(t && WaitForSingleObject(t, 5000) == WAIT_OBJECT_0 && GetExitCodeThread(t, &seen) && seen == 0);
    if (t) CloseHandle(t);
    g_diag.main_tid = main_tid;
    g_diag.waiting = waiting;
}

// Only the newest few dumps and report pairs are kept: older ones, and a report's .dmp twin, are deleted
TEST(test_diag_keep_newest)
{
    Path dir = path_join(g_app.paths.local_dir, L"test-diag-keep");
    remove_tree(dir);
    CreateDirectoryW(dir.s, 0);
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    auto make = [&](const wchar_t *name, i32 age_s) {
        Path p = path_join(dir, name);
        HANDLE h = CreateFileW(p.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
        ULARGE_INTEGER u = {{now.dwLowDateTime, now.dwHighDateTime}};
        u.QuadPart -= (u64)age_s * 10000000ull;
        FILETIME ft = {u.LowPart, u.HighPart};
        SetFileTime(h, 0, 0, &ft);
        CloseHandle(h);
    };
    auto there = [&](const wchar_t *name) {
        return GetFileAttributesW(path_join(dir, name).s) != INVALID_FILE_ATTRIBUTES;
    };
    make(L"crash-1.dmp", 50);
    make(L"hang-2.dmp", 40);
    make(L"record-hang-3.dmp", 30);
    make(L"export-crash-4.dmp", 20);
    make(L"crash-5.dmp", 10);
    make(L"keep.txt", 60);
    diag_keep_newest(dir, L"*.dmp", 3);
    T(!there(L"crash-1.dmp") && !there(L"hang-2.dmp") && there(L"record-hang-3.dmp") &&
      there(L"export-crash-4.dmp") && there(L"crash-5.dmp") && there(L"keep.txt"));
    for (i32 i = 0; i < 5; i++) {
        wchar_t n[32];
        swprintf(n, 32, L"r%d.txt", i);
        make(n, 100 - i * 10);
        swprintf(n, 32, L"r%d.dmp", i);
        make(n, 100 - i * 10);
    }
    diag_keep_newest(dir, L"r*.txt", 3, L".dmp");
    T(!there(L"r0.txt") && !there(L"r0.dmp") && !there(L"r1.txt") && !there(L"r1.dmp"));
    T(there(L"r2.txt") && there(L"r2.dmp") && there(L"r4.txt") && there(L"r4.dmp"));
    remove_tree(dir);
}

// A test copy run off screen (REKODR_MONITOR=off) has no tray icon; with the variable unset or "main" it has one
TEST(test_tray_hidden_off_screen)
{
    char had[16] = {};
    bool set = GetEnvironmentVariableA("REKODR_MONITOR", had, sizeof had) != 0;
    SetEnvironmentVariableA("REKODR_MONITOR", "off");
    T(is_test_copy() && tray_hidden());
    SetEnvironmentVariableA("REKODR_MONITOR", "main");
    T(!tray_hidden());
    SetEnvironmentVariableA("REKODR_MONITOR", "offx");
    T(!tray_hidden());
    SetEnvironmentVariableA("REKODR_MONITOR", 0);
    T(!tray_hidden());
    SetEnvironmentVariableA("REKODR_MONITOR", set ? had : 0);
}

// An off-screen test copy's windows and toasts go to a place no monitor shows, the toasts stacking there as in a
// monitor's corner; with REKODR_MONITOR unset a test copy's toasts go on a monitor
TEST(test_off_screen_windows)
{
    char had[16] = {};
    bool set = GetEnvironmentVariableA("REKODR_MONITOR", had, sizeof had) != 0;
    SetEnvironmentVariableA("REKODR_MONITOR", "off");
    T(off_screen());
    RECT area = off_screen_area();
    T(area.right - area.left >= 1280 && area.bottom - area.top >= 800);
    T(!MonitorFromRect(&area, MONITOR_DEFAULTTONULL)); // on no monitor
    RECT work = {};
    PopupCorner corner;
    HMONITOR mon = (HMONITOR)1;
    T(toast_monitor(&work, &corner, &mon) && !mon && EqualRect(&work, &area));
    RECT up = {};
    POINT at = toast_spot(work, CORNER_BR, 360, 120, 16, 0, 0);
    up = {at.x, at.y, at.x + 360, at.y + 120};
    T(!MonitorFromRect(&up, MONITOR_DEFAULTTONULL));
    at = toast_spot(work, CORNER_BR, 360, 120, 16, &up, 1); // a second one stacks above it, still off screen
    RECT second = {at.x, at.y, at.x + 360, at.y + 120};
    T(second.bottom <= up.top && !MonitorFromRect(&second, MONITOR_DEFAULTTONULL));
    SetEnvironmentVariableA("REKODR_MONITOR", 0);
    T(!off_screen());
    T(toast_monitor(&work, &corner, &mon) && mon && MonitorFromRect(&work, MONITOR_DEFAULTTONULL) == mon);
    SetEnvironmentVariableA("REKODR_MONITOR", set ? had : 0);
}

// The PNG toast-png writes: w x h, and how many of its pixels are opaque and how many aren't black
static bool png_look(const wchar_t *file, UINT *w, UINT *h, i32 *opaque, i32 *lit)
{
    IWICImagingFactory *wic = 0;
    IWICBitmapDecoder *dec = 0;
    IWICBitmapFrameDecode *frame = 0;
    IWICFormatConverter *conv = 0;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
              SUCCEEDED(wic->CreateDecoderFromFilename(file, 0, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec)) &&
              SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(w, h)) &&
              SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
              SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, 0, 0,
                                         WICBitmapPaletteTypeCustom));
    *opaque = *lit = 0;
    if (ok) {
        u32 *px = (u32 *)malloc((size_t)*w * *h * 4);
        ok = px && SUCCEEDED(conv->CopyPixels(0, *w * 4, *w * *h * 4, (BYTE *)px));
        for (UINT i = 0; ok && i < *w * *h; i++) *opaque += px[i] >> 24 == 255, *lit += (px[i] & 0xffffff) != 0;
        free(px);
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    if (wic) wic->Release();
    return ok;
}

// toast-png: an open toast past every monitor written as it draws, the whole Clip saved opaque with its picture,
// the small pill with clear corners; none open writes nothing
TEST(test_toast_png)
{
    CoInitializeEx(0, COINIT_APARTMENTTHREADED);
    char had[16] = {};
    bool set = GetEnvironmentVariableA("REKODR_MONITOR", had, sizeof had) != 0;
    SetEnvironmentVariableA("REKODR_MONITOR", "off");
    wchar_t temp[MAX_PATH], png[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(png, MAX_PATH, L"%srekodr-test-toast-%u.png", temp, GetCurrentProcessId());
    T(!toast_png(png) && GetFileAttributesW(png) == INVALID_FILE_ATTRIBUTES);
    UINT w = 0, h = 0;
    i32 opaque = 0, lit = 0;
    toast_saved_show(SAVE_CLIP, "C:\\nowhere\\clip.mp4", false, "");
    RECT r = {};
    T(g_toast_saved.open && GetWindowRect(g_toast_saved.hwnd, &r) && !MonitorFromRect(&r, MONITOR_DEFAULTTONULL));
    T(toast_png(png) && png_look(png, &w, &h, &opaque, &lit));
    T(w > 100 && h > 40 && opaque == (i32)(w * h) && lit > (i32)(w * h) / 2);
    toast_hide(g_toast_saved);
    DeleteFileW(png);
    toast_saved_show(SAVE_CLIP, "C:\\nowhere\\clip.mp4", true, "");
    T(g_toast_saved.open && g_toast_saved.pill);
    T(toast_png(png) && png_look(png, &w, &h, &opaque, &lit));
    T(w > h && h > 10 && opaque < (i32)(w * h) && opaque > (i32)(w * h) / 2); // round ends: its corners clear
    toast_hide(g_toast_saved);
    DeleteFileW(png);
    SetEnvironmentVariableA("REKODR_MONITOR", set ? had : 0);
}

// Report IDs: the version (with d from a dev build), a dash and six of the alphabet with no 0, O, 1 or I; the ones
// sent are listed newest first, five kept, and read back after a restart
TEST(test_report_ids)
{
    char id[REPORT_ID_MAX], other[REPORT_ID_MAX];
    report_id_make(id, sizeof id);
    report_id_make(other, sizeof other);
    T(report_id_valid(id) && report_id_valid(other) && strcmp(id, other));
#ifdef REKODR_RELEASE
    T(!strncmp(id, REKODR_VERSION "-", strlen(REKODR_VERSION) + 1));
#else
    T(!strncmp(id, REKODR_VERSION "d-", strlen(REKODR_VERSION) + 2));
#endif
    T(strlen(id) == strlen(REKODR_VERSION) + (id[strlen(REKODR_VERSION)] == 'd' ? 8 : 7));
    T(!strpbrk(strchr(id, '-') + 1, "0O1I"));
    T(report_id_valid("0.4.0-7F3K2Q") && report_id_valid("0.4.0d-7F3K2Q") && report_id_valid("1.10.2-ZZZZZZ"));
    T(!report_id_valid("0.4.0-7F3K2") && !report_id_valid("0.4.0-7F3K2QQ") && !report_id_valid("0.4.0-7F0K2Q") &&
      !report_id_valid("0.4.0-7f3k2q") && !report_id_valid("-7F3K2Q") && !report_id_valid("0.4.-7F3K2Q") &&
      !report_id_valid("0.4.0x-7F3K2Q") && !report_id_valid(""));
    // Recent reports in a folder of its own
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path keep_local = g_app.paths.local_dir;
    swprintf(g_app.paths.local_dir.s, MAX_PATH, L"%srekodr-test-reports-%u", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.local_dir.s, 0);
    g_reports.loaded = false;
    ReportRecent r[REPORT_RECENT];
    T(report_recent(r, REPORT_RECENT) == 0);
    char ids[7][REPORT_ID_MAX];
    for (i32 i = 0; i < 7; i++) {
        report_id_make(ids[i], sizeof ids[i]);
        report_recent_add(ids[i], i % 2 ? "Idea" : "Bug", i == 6);
    }
    i32 n = report_recent(r, REPORT_RECENT);
    T(n == REPORT_RECENT && !strcmp(r[0].id, ids[6]) && !strcmp(r[0].kind, "Bug") && !strcmp(r[4].id, ids[2]));
    T(!strcmp(g_reports.toast, ids[6]));
    g_reports.toast[0] = 0; // no toast from a test
    g_reports.loaded = false; // a restart
    n = report_recent(r, 2);
    T(n == 2 && !strcmp(r[0].id, ids[6]) && !strcmp(r[1].id, ids[5]) && r[0].at > 0);
    DeleteFileW(path_join(g_app.paths.local_dir, L"reports.txt").s);
    RemoveDirectoryW(g_app.paths.local_dir.s);
    g_app.paths.local_dir = keep_local;
    g_reports.loaded = false;
    // With no service a report doesn't start
    char keep[sizeof g_gamedb.service];
    str_set(keep, g_gamedb.service);
    g_gamedb.service[0] = 0;
    T(!report_send("gpu", "\"a\":1", false));
    str_set(g_gamedb.service, keep);
}

// REKODR_BENCH_SCREEN=1 lets a test copy record a monitor only with REKODR_TEST set too (tests.exe runs with
// REKODR_HOME), and never a window or a camera; without it, or with any other value, only the test picture.
TEST(test_bench_screen)
{
    wchar_t had_test[64] = {};
    bool test_set = GetEnvironmentVariableW(L"REKODR_TEST", had_test, COUNT(had_test)) != 0;
    static Config c;
    config_defaults(&c, g_app.paths);
    auto screen_ok = [] { return video_source_allowed("gfxcapture=hmonitor=7") && video_source_allowed("ddagrab=0"); };
    SetEnvironmentVariableW(L"REKODR_BENCH_SCREEN", 0);
    SetEnvironmentVariableW(L"REKODR_TEST", L"1");
    T(is_test_copy() && !bench_screen() && test_picture_only() && !screen_ok() && !capture_allowed(c));
    SetEnvironmentVariableW(L"REKODR_BENCH_SCREEN", L"2");
    T(!bench_screen() && !screen_ok());
    SetEnvironmentVariableW(L"REKODR_BENCH_SCREEN", L"1");
    SetEnvironmentVariableW(L"REKODR_TEST", 0);
    T(!bench_screen() && test_picture_only() && !screen_ok() && !capture_allowed(c));
    SetEnvironmentVariableW(L"REKODR_TEST", L"1");
    T(bench_screen() && !test_picture_only() && screen_ok() && capture_allowed(c) && !rr_wants_test_source(""));
    T(!video_source_allowed("gfxcapture=hwnd=5") && !video_source_allowed("dshow") &&
      video_source_allowed("testsrc2=size=64x64"));
    SetEnvironmentVariableW(L"REKODR_BENCH_SCREEN", 0);
    SetEnvironmentVariableW(L"REKODR_TEST", test_set ? had_test : 0);
    T(!bench_screen() && test_picture_only());
}

static bool remove_tree(const Path &dir);

// A recorder whose beat stands still is waited for while its video is still being written (its newest run's list
// grew within 5 s), and a dump of it is written before it's ended. ScreenWatch's look never holds up its caller.
TEST(test_recorder_hang)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-hang-%u", temp, GetCurrentProcessId());
    Path old_run = path_join(path_join(root, L"video"), L"20260101_000000_000");
    Path run = path_join(path_join(root, L"video"), L"20260102_000000_000");
    SHCreateDirectoryExW(0, old_run.s, 0);
    SHCreateDirectoryExW(0, run.s, 0);
    const Path *runs[] = {&old_run, &run};
    for (const Path *r : runs) {
        FILE *f = _wfopen(path_join(*r, L"list.csv").s, L"wb");
        if (f) { fputs("v_00000.mkv,0.000000,2.000000\n", f); fclose(f); }
    }
    AcquireSRWLockExclusive(&g_rec.lock);
    Path keep = g_rec.settings.buffer_dir;
    g_rec.settings.buffer_dir = root;
    ReleaseSRWLockExclusive(&g_rec.lock);
    Path list = {};
    T(sup_video_moving(&list) && wcsstr(list.s, L"20260102_000000_000\\list.csv"));
    // a list last written 6 s ago: the video stopped
    HANDLE h = CreateFileW(list.s, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u = {{ft.dwLowDateTime, ft.dwHighDateTime}};
    u.QuadPart -= 60000000ull;
    ft = {u.LowPart, u.HighPart};
    T(h != INVALID_HANDLE_VALUE && SetFileTime(h, 0, 0, &ft));
    CloseHandle(h);
    T(!sup_video_moving(&list));
    Path none = path_join(root, L"none.csv");
    T(!sup_video_moving(&none));
    AcquireSRWLockExclusive(&g_rec.lock);
    g_rec.settings.buffer_dir = keep;
    ReleaseSRWLockExclusive(&g_rec.lock);

    // the dump: of this process, standing in for the recorder, into the local folder (here `root`)
    Path keep_local = g_app.paths.local_dir;
    g_app.paths.local_dir = root;
    HANDLE keep_process = g_sup.process;
    g_sup.process = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE,
                                GetCurrentProcessId());
    WIN32_FIND_DATAW fd;
    auto dumps = [&]() {
        i32 n = 0;
        HANDLE f = FindFirstFileW(path_join(g_app.paths.local_dir, L"record-hang-*.dmp").s, &fd);
        if (f == INVALID_HANDLE_VALUE) return 0;
        do n++; while (FindNextFileW(f, &fd));
        FindClose(f);
        return n;
    };
    i32 before = dumps();
    sup_hang_dump();
    T(dumps() == before + 1 && fd.nFileSizeLow + fd.nFileSizeHigh > 0);
    CloseHandle(g_sup.process);
    g_sup.process = keep_process;
    g_app.paths.local_dir = keep_local;
    remove_tree(root);

    // a look is asked for and handed over later, never waited for (a test copy's are refused, so none comes)
    u64 hash, at, t0 = GetTickCount64();
    bool got = false;
    for (i32 i = 0; i < 5; i++) {
        got |= screen_look(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), 0, &hash, &at);
        Sleep(50);
    }
    T(!got && GetTickCount64() - t0 < 1000 && g_look.thread);
}

// With no copy running, only a plain start or `open` starts Rekodr; quit, save and the rest exit
TEST(test_command_starts_app)
{
    T(command_starts_app(""));
    T(command_starts_app("open"));
    T(!command_starts_app("quit"));
    T(!command_starts_app("save 30s"));
    T(!command_starts_app("show general"));
    T(!command_starts_app("opener"));
}

// The command and show tables: each name once, and no page that an earlier page's prefix would take first
TEST(test_command_tables)
{
    bool once = true;
    for (i32 i = 0; i < COUNT(COMMANDS); i++)
        for (i32 k = 0; k < i; k++) once &= strcmp(COMMANDS[i].name, COMMANDS[k].name) != 0;
    T(once);
    bool reached = true;
    for (i32 i = 0; i < COUNT(SHOW_PAGES); i++)
        for (i32 k = 0; k < i; k++) {
            const ShowPage &a = SHOW_PAGES[k], &b = SHOW_PAGES[i];
            if (a.prefix ? starts_with(b.name, a.name) : !strcmp(a.name, b.name)) {
                printf("show page \"%s\" is taken by \"%s\" first\n", b.name, a.name);
                reached = false;
            }
        }
    T(reached);
}

TEST(test_lengths)
{
    T(parse_length_secs("30s") == 30);
    T(parse_length_secs("2m") == 120);
    T(parse_length_secs("1h") == 3600);
    T(parse_length_secs("90") == 90);
    T(parse_length_secs("1.5m") == 90);
    T(parse_length_secs("") == 0);
    T(parse_length_secs("abc") == 0);
    T(parse_length_secs("-5s") == 0);
    T(parse_length_secs("10x") == 0);

    // An exact range in Unix seconds; one word is a length instead
    i64 rf = 0, rt = 0;
    T(parse_range_us("1794901560 1794901860", &rf, &rt) == 1 && rf == 1794901560000000LL && rt == 1794901860000000LL);
    T(parse_range_us("1794901560.250 1794901860.5", &rf, &rt) == 1 && rf == 1794901560250000LL &&
      rt == 1794901860500000LL);
    T(parse_range_us("1794901860 1794901560", &rf, &rt) == -1);
    T(parse_range_us("1794901560", &rf, &rt) == 0);
    T(parse_range_us("abc 1794901860", &rf, &rt) == -1);
    T(parse_range_us("1794901560 x", &rf, &rt) == -1);
    T(parse_range_us("30s", &rf, &rt) == 0);
}

// Names from the template in Options are shown as their date and time; others as they are
TEST(test_shown_names)
{
    str_set(g_app.config.clip_names, SAVE_NAME_DEFAULT);
    g_app.config.clock_24h = false;
    char name[300], out[300];
    lib_shown_name("Minecraft 15-00 20-11-2020", false, out, sizeof out);
    T(!strcmp(out, "20 Nov 2020 3:00 pm"));
    lib_shown_name("Minecraft 21-30 20-11-2020 (2)", false, out, sizeof out);
    T(!strcmp(out, "20 Nov 2020 9:30 pm (2)"));
    lib_shown_name("Clip 21-30 20-11-2020", false, out, sizeof out);
    T(!strcmp(out, "20 Nov 2020 9:30 pm") && lib_name_dated("Clip 21-30 20-11-2020", false));
    lib_shown_name("Minecraft 2026-11-19 21-30-00", false, out, sizeof out);
    T(!strcmp(out, "Minecraft 2026-11-19 21-30-00"));
    lib_shown_name("Minecraft 25-00 20-11-2020", false, out, sizeof out);
    T(!strcmp(out, "Minecraft 25-00 20-11-2020"));
    T(!lib_name_dated("Minecraft 25-00 20-11-2020", false));
    save_name_expand(SAVE_NAME_DEFAULT, "Minecraft", now_us(), name, sizeof name);
    lib_shown_name(name, false, out, sizeof out);
    T(lib_name_dated(name, false) && !strstr(out, "Minecraft") && (strstr(out, " pm") || strstr(out, " am")));
    lib_shown_name("Over 9 15-05 20-11-2020", false, out, sizeof out);
    T(!strcmp(out, "20 Nov 2020 3:05 pm"));
    T(lib_name_matches("Clip 15-05 20-11-2020", false, "nov 2020"));
    g_app.config.clock_24h = true;
    lib_shown_name("Minecraft 14-32 27-11-2026", false, out, sizeof out);
    T(!strcmp(out, "27 Nov 2026 14:32"));
    g_app.config.clock_24h = false;
    // A card's own date and time, with the year when it isn't this one
    char when[48];
    fmt_when(lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 17-32 07-10-2020", 0), when, sizeof when);
    T(!strcmp(when, "7 Oct 2020 5:32 pm"));
    g_app.config.clock_24h = true;
    fmt_when(lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 17-32 07-10-2020", 0), when, sizeof when);
    T(!strcmp(when, "7 Oct 2020 17:32"));
    // Sorting and the Library's periods go by the name's time, or the file's when the name has none
    i64 at = now_us() - 3600ll * 1000000;
    save_name_expand(SAVE_NAME_DEFAULT, "Minecraft", at, name, sizeof name);
    i64 got = lib_name_us(SAVE_NAME_DEFAULT, name, at);
    T(got <= at && at - got < 60ll * 1000000);
    T(lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 2026-11-19 21-30-00", 5) == 5);
    // The default has no year: a name is from the last year in which its day isn't after the file's time. Names in
    // the {game} {hh}-{mm} {DD}-{MM}-{YYYY} form (Calvin's clips) are read under any template.
    T(!strcmp(SAVE_NAME_DEFAULT, "{game} {MM}-{DD} {hh}-{mm}"));
    i64 nov21 = lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 12-00 21-11-2026", 0);
    i64 jan5 = lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 12-00 05-01-2027", 0);
    fmt_when(lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 11-20 15-00", nov21), when, sizeof when);
    T(strstr(when, "20 Nov") == when && (strstr(when, " 2026 ") || !strstr(when, " 20")));
    fmt_when(lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 11-20 15-00", jan5), when, sizeof when);
    T(strstr(when, "20 Nov") == when && (strstr(when, " 2026 ") || !strstr(when, " 20")));
    T(lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 11-20 15-00", jan5) == lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 15-00 20-11-2026", 0));
    T(lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 11-20 15-00", nov21) == lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 15-00 20-11-2026", 0));
    T(lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 13-20 15-00", 5) == 5); // no 13th month
    char game[64];
    game_from_name(SAVE_NAME_DEFAULT, "Over 9 11-20 21-30 (2)", game, sizeof game);
    T(!strcmp(game, "Over 9"));
    game_from_name("{YYYY}-{MM}-{DD} {hh}.{mm} {game}", "Rust 21-30 20-11-2020", game, sizeof game);
    T(!strcmp(game, "Rust"));
    str_set(g_app.config.clip_names, "{YYYY}-{MM}-{DD} {hh}.{mm} {game}");
    lib_shown_name("2020-11-20 15.05 Overwatch 2", false, out, sizeof out);
    T(!strcmp(out, "20 Nov 2020 15:05"));
    str_set(g_app.config.clip_names, "{game} {DD}-{MM}-{YYYY}");
    lib_shown_name("Overwatch 2 20-11-2020", false, out, sizeof out);
    T(!strcmp(out, "20 Nov 2020"));
    str_set(g_app.config.clip_names, SAVE_NAME_DEFAULT);
    // Clips and sessions each go by their own template
    str_set(g_app.config.session_names, "{game} session {DD}-{MM}-{YYYY}");
    lib_shown_name("Rust session 20-11-2020", true, out, sizeof out);
    T(!strcmp(out, "20 Nov 2020") && !lib_name_dated("Rust session 20-11-2020", false));
    SYSTEMTIME nov20 = {2020, 11, 0, 20, 15, 5, 0, 0};
    i64 at20 = replay_local_us(nov20);
    save_file_name("", "Rust", at20, true, out, sizeof out);
    T(!strcmp(out, "Rust session 20-11-2020"));
    save_file_name("", "Rust", at20, false, out, sizeof out);
    T(!strcmp(out, "Rust 11-20 15-05"));
    str_set(g_app.config.session_names, SAVE_NAME_DEFAULT);
}

// The Library's headings: periods back from today, then months, each period one run of days
TEST(test_lib_periods)
{
    char out[32];
    i64 now = now_us(), day_us = 86400ll * 1000000;
    lib_period(now, out, sizeof out);
    T(!strcmp(out, "Today"));
    lib_period(now - day_us, out, sizeof out);
    T(!strcmp(out, "Yesterday"));
    lib_period(lib_name_us(SAVE_NAME_DEFAULT, "Minecraft 12-00 15-05-2020", 0), out, sizeof out);
    T(!strcmp(out, "May 2020"));
    // Going back a day at a time, the headings come in order and none comes back once left
    static const char *const order[] = {"Today", "Yesterday", "This week", "Last week", "This month", "Last month"};
    i32 at = 0;
    i64 last = lib_period(now, 0, 0), changes = 0;
    bool ordered = true, seen_month = false;
    for (i32 d = 1; d < 120; d++) {
        i64 key = lib_period(now - d * day_us, out, sizeof out);
        if (key == last) continue;
        changes++;
        last = key;
        i32 k = 0;
        while (k < COUNT(order) && strcmp(out, order[k])) k++;
        if (k < COUNT(order)) {
            ordered = ordered && !seen_month && k > at;
            at = k;
        } else seen_month = true;
    }
    T(ordered && seen_month && changes >= 4);
}

// The game in a file name comes from the save template; a name it doesn't read isn't ours
TEST(test_game_from_name)
{
    char g[64];
    game_from_name(SAVE_NAME_DEFAULT, "Minecraft 15-00 20-11-2020", g, sizeof g);
    T(!strcmp(g, "Minecraft"));
    game_from_name(SAVE_NAME_DEFAULT, "Over 9 21-30 20-11-2020 (2)", g, sizeof g);
    T(!strcmp(g, "Over 9"));
    game_from_name(SAVE_NAME_DEFAULT, "Clip 15-00 20-11-2020", g, sizeof g);
    T(!strcmp(g, GAME_DESKTOP));
    game_from_name(SAVE_NAME_DEFAULT, "Desktop 15-00 20-11-2020", g, sizeof g);
    T(!strcmp(g, GAME_DESKTOP));
    game_from_name("{YYYY}-{MM}-{DD} {hh}.{mm} {game}", "2020-11-20 15.05 Overwatch 2", g, sizeof g);
    T(!strcmp(g, "Overwatch 2"));
    game_from_name("{YYYY}-{MM}-{DD} {hh}.{mm}", "2020-11-20 15.05", g, sizeof g);
    T(!strcmp(g, GAME_DESKTOP));
    game_from_name(SAVE_NAME_DEFAULT, "Holiday video", g, sizeof g);
    T(!strcmp(g, GAME_NOT_OURS));
    game_from_name(SAVE_NAME_DEFAULT, "Minecraft 2026-11-19 21-30-00", g, sizeof g);
    T(!strcmp(g, GAME_NOT_OURS));
}

// A made-up games list for game_guess: Overwatch, Overwatch 2 and Minecraft, by their letters
static bool test_known(const char *name, char *out, i32 cap)
{
    char l[128];
    gdb_letters(name, l, sizeof l);
    const char *g = !strcmp(l, "overwatch2") ? "Overwatch 2" : !strcmp(l, "overwatch") ? "Overwatch" : !strcmp(l, "minecraft") ? "Minecraft" : 0;
    if (g) snprintf(out, cap, "%s", g);
    return g != 0;
}

// One run that goes on from one game to another (the capture switched windows in place): a save's games come from
// activity.tsv by time, not from the run, so a stretch across the switch has both games, the one played longer
// first (it names the save), and a stretch after the switch has only the second.
TEST(test_run_two_games)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-two-games-%u", temp, GetCurrentProcessId());
    Path run = path_join(path_join(root, L"video"), L"run1");
    SHCreateDirectoryExW(0, run.s, 0);
    auto put = [](const Path &p, const char *text) {
        FILE *f = _wfopen(p.s, L"wb");
        if (f) { fputs(text, f); fclose(f); }
    };
    put(path_join(run, L"anchor.txt"), "5000000000");
    char list[1024] = "";
    for (i32 k = 0; k < 10; k++) {
        char line[64];
        snprintf(line, sizeof line, "v_%05d.mkv,%d.000000,%d.000000\n", k, k * 2, k * 2 + 2);
        strcat(list, line);
        wchar_t seg[32];
        swprintf(seg, 32, L"v_%05d.mkv", k);
        put(path_join(run, seg), "x");
    }
    put(path_join(run, L"list.csv"), list);
    put(path_join(root, L"activity.tsv"), "5000000000\toverwatch.exe\n5012000000\tjavaw.exe\n");
    BufferIdx *b = (BufferIdx *)calloc(1, sizeof(BufferIdx));
    T(buffer_read(root, b) && b->run_count == 1 && b->seg_count == 10);
    GameTime g[4];
    i32 n = games_in(*b, 5004000000ll, 5016000000ll, g, COUNT(g)); // 8 s of one, 4 s of the other
    T(n == 2 && !strcmp(g[0].exe, "overwatch.exe") && g[0].us == 8000000 && !strcmp(g[1].exe, "javaw.exe") &&
      g[1].us == 4000000);
    n = games_in(*b, 5010000000ll, 5020000000ll, g, COUNT(g)); // 2 s, then 8 s: the second names it
    T(n == 2 && !strcmp(g[0].exe, "javaw.exe") && g[0].us == 8000000);
    n = games_in(*b, 5013000000ll, 5019000000ll, g, COUNT(g));
    T(n == 1 && !strcmp(g[0].exe, "javaw.exe") && g[0].us == 6000000);
    buffer_idx_free(b);
    free(b);
    for (i32 k = 0; k < 10; k++) {
        wchar_t seg[32];
        swprintf(seg, 32, L"v_%05d.mkv", k);
        DeleteFileW(path_join(run, seg).s);
    }
    DeleteFileW(path_join(run, L"list.csv").s);
    DeleteFileW(path_join(run, L"anchor.txt").s);
    DeleteFileW(path_join(root, L"activity.tsv").s);
    RemoveDirectoryW(run.s);
    RemoveDirectoryW(path_join(root, L"video").s);
    T(RemoveDirectoryW(root.s));
}

// prune_pass on a buffer placed on the wall clock: past the length limit the oldest go, listed or settled and
// unlisted, but never the newest minute or an unlisted file of the run being written; a finished folder goes whole.
// By size it takes the oldest until the buffer fits; short on free space it takes footage of any age.
TEST(test_prune_pass)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-prune-%u", temp, GetCurrentProcessId());
    Path video = path_join(root, L"video"), audio = path_join(root, L"audio");
    Path run1 = path_join(video, L"run1"), run2 = path_join(video, L"run2"), run3 = path_join(video, L"run3");
    Path mic = path_join(audio, L"s1");
    Path dirs[] = {run1, run2, run3, mic};
    for (const Path &d : dirs) SHCreateDirectoryExW(0, d.s, 0);
    i64 now = now_us(), hour = 3600ll * 1000000;
    auto put = [](const Path &p, const char *text) {
        FILE *f = _wfopen(p.s, L"wb");
        if (f) { fputs(text, f); fclose(f); }
    };
    auto put_at = [&](const Path &dir, const wchar_t *name, const char *text, i64 age_s) {
        Path p = path_join(dir, name);
        put(p, text);
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        ULARGE_INTEGER u = {{ft.dwLowDateTime, ft.dwHighDateTime}};
        u.QuadPart -= (u64)age_s * 10000000;
        ft = {u.LowPart, u.HighPart};
        HANDLE h = CreateFileW(p.s, FILE_WRITE_ATTRIBUTES, 0, 0, OPEN_EXISTING, 0, 0);
        SetFileTime(h, 0, 0, &ft);
        CloseHandle(h);
    };
    auto there = [](const Path &dir, const wchar_t *name) {
        return GetFileAttributesW(path_join(dir, name).s) != INVALID_FILE_ATTRIBUTES;
    };
    char text[256];
    const char *ten = "0123456789";
    // run1: two listed segments 3 hours old, one unlisted untouched for 2 hours, one being written, a stranger
    snprintf(text, sizeof text, "%lld", now - 3 * hour);
    put(path_join(run1, L"anchor.txt"), text);
    put(path_join(run1, L"list.csv"), "v_00000.mkv,0.000000,2.000000\nv_00001.mkv,2.000000,4.000000\n");
    put_at(run1, L"v_00000.mkv", ten, 0);
    put_at(run1, L"v_00001.mkv", ten, 0);
    put_at(run1, L"v_00010.mkv", ten, 7200);
    put_at(run1, L"v_00011.mkv", ten, 0);
    put_at(run1, L"x_00001.mkv", ten, 7200);
    // run2, the run being written: a listed segment in the newest minute, an unlisted one 2 hours old
    snprintf(text, sizeof text, "%lld", now - 30 * 1000000ll);
    put(path_join(run2, L"anchor.txt"), text);
    put(path_join(run2, L"list.csv"), "v_00000.mkv,0.000000,10.000000\n");
    put_at(run2, L"v_00000.mkv", ten, 0);
    put_at(run2, L"v_00001.mkv", ten, 7200);
    // run3: finished, its list untouched for 10 minutes
    snprintf(text, sizeof text, "%lld", now - 3 * hour);
    put(path_join(run3, L"anchor.txt"), text);
    put_at(run3, L"v_00000.mkv", ten, 0);
    put_at(run3, L"list.csv", "v_00000.mkv,1.000000,3.000000\n", 600);
    // an audio stream from 3 hours ago: one segment then, two in the last hour
    snprintf(text, sizeof text, "{\"kind\":\"mic\",\"start_us\":%lld}", now - 3 * hour);
    put(path_join(mic, L"meta.json"), text);
    put(path_join(mic, L"list.csv"), "a_00059.mka,0,2\na_00001.mka,9000,9010\na_00002.mka,9600,9610\n");
    put_at(mic, L"a_00059.mka", ten, 0);
    put_at(mic, L"a_00001.mka", ten, 0);
    put_at(mic, L"a_00002.mka", ten, 0);
    put_at(mic, L"w_00000.wave", ten, 0);
    put_at(mic, L"w_00001.wave", ten, 0);

    AcquireSRWLockExclusive(&g_rec.lock);
    RecSettings keep = g_rec.settings;
    wchar_t keep_run[64];
    wcscpy_s(keep_run, g_rec.run);
    g_rec.settings.buffer_dir = root;
    g_rec.settings.buffer_by_size = false;
    g_rec.settings.buffer_hours = 1;
    g_rec.settings.min_free_gb = 0;
    wcscpy_s(g_rec.run, L"run2");
    ReleaseSRWLockExclusive(&g_rec.lock);

    // Quitting: a pass stops at once and deletes nothing, leaving it all for the next start
    HANDLE keep_stop = g_rec.stop, stopped = CreateEventW(0, TRUE, TRUE, 0);
    g_rec.stop = stopped;
    prune_pass();
    g_rec.stop = keep_stop;
    CloseHandle(stopped);
    T(there(run1, L"v_00000.mkv") && there(mic, L"a_00059.mka"));
    T(GetFileAttributesW(run3.s) != INVALID_FILE_ATTRIBUTES);
    // By length: an hour
    prune_pass();
    T(!there(run1, L"v_00000.mkv") && !there(run1, L"v_00001.mkv") && !there(run1, L"v_00010.mkv"));
    T(there(run1, L"v_00011.mkv") && there(run1, L"x_00001.mkv") && there(run1, L"list.csv"));
    T(there(run2, L"v_00000.mkv") && there(run2, L"v_00001.mkv"));
    T(GetFileAttributesW(run3.s) == INVALID_FILE_ATTRIBUTES);
    T(!there(mic, L"a_00059.mka") && there(mic, L"a_00001.mka") && there(mic, L"a_00002.mka"));
    T(!there(mic, L"w_00000.wave") && there(mic, L"w_00001.wave")); // its waveform chunk went with its last segment
    T(!g_prune.freeing);
    // By size: 50 bytes left, 45 allowed, so the oldest 10 go
    AcquireSRWLockExclusive(&g_rec.lock);
    g_rec.settings.buffer_by_size = true;
    g_rec.settings.buffer_gb = 45e-9f;
    ReleaseSRWLockExclusive(&g_rec.lock);
    prune_pass();
    T(!there(mic, L"a_00001.mka") && there(mic, L"a_00002.mka") && there(run1, L"v_00011.mkv"));
    // Short on free space: footage of any age goes, but still not the newest minute or the run being written's
    AcquireSRWLockExclusive(&g_rec.lock);
    g_rec.settings.buffer_by_size = false;
    g_rec.settings.buffer_hours = 24;
    g_rec.settings.min_free_gb = 1e9f;
    ReleaseSRWLockExclusive(&g_rec.lock);
    prune_pass();
    T(!there(mic, L"a_00002.mka") && g_prune.freeing);
    T(there(run2, L"v_00000.mkv") && there(run2, L"v_00001.mkv") && there(run1, L"v_00011.mkv"));

    AcquireSRWLockExclusive(&g_rec.lock);
    g_rec.settings = keep;
    wcscpy_s(g_rec.run, keep_run);
    ReleaseSRWLockExclusive(&g_rec.lock);
    g_prune.freeing = false;
    SHFILEOPSTRUCTW op = {};
    static wchar_t from[MAX_PATH + 2];
    memset(from, 0, sizeof from);
    wcscpy(from, root.s);
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_NO_UI;
    T(SHFileOperationW(&op) == 0);
}

// Calls fn(i) for every i from 0 to n - 1, spread over 8 threads.
template <typename F> static void test_parallel(i32 n, const F &fn)
{
    struct Work { const F *fn; i32 n; volatile LONG next; } w = {&fn, n, -1};
    auto run = [](LPVOID p) -> DWORD {
        Work *w = (Work *)p;
        for (LONG i; (i = InterlockedIncrement(&w->next)) < w->n;) (*w->fn)(i);
        return 0;
    };
    HANDLE th[8];
    for (HANDLE &t : th) t = CreateThread(0, 0, run, &w, 0, 0);
    WaitForMultipleObjects(COUNT(th), th, TRUE, INFINITE);
    for (HANDLE t : th) CloseHandle(t);
}

// A buffer with more stream folders and segments than any fixed size: the index holds all of them, the newest too,
// and a read since the last one keeps them. Pruned segments and a stream folder that's gone leave a read since the
// last one partial.
TEST(test_buffer_many)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-buffer-%u", temp, GetCurrentProcessId());
    Path audio = path_join(root, L"audio");
    SHCreateDirectoryExW(0, audio.s, 0);
    const i32 streams = 1100, segs = 70; // 77000 segments
    auto put = [](const Path &p, const char *text) {
        FILE *f = _wfopen(p.s, L"wb");
        if (f) { fputs(text, f); fclose(f); }
    };
    // Made and later deleted on 8 threads, a stream folder each: one by one, 77000 files take half a minute
    auto stream_dir = [&](i32 i) {
        wchar_t name[64];
        swprintf(name, 64, L"2026%04d_mic_0", i);
        return path_join(audio, name);
    };
    test_parallel(streams, [&](i32 i) {
        Path dir = stream_dir(i);
        CreateDirectoryW(dir.s, 0);
        char meta[128];
        snprintf(meta, sizeof meta, "{\"kind\":\"mic\",\"exe\":\"mic\",\"start_us\":%lld}", 1000000000ll * (i + 1));
        put(path_join(dir, L"meta.json"), meta);
        char list[8192];
        list[0] = 0;
        for (i32 k = 0; k < segs; k++) {
            wchar_t seg[32];
            swprintf(seg, 32, L"a_%05d.mka", k);
            HANDLE fh = CreateFileW(path_join(dir, seg).s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
            if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);
            char line[64];
            snprintf(line, sizeof line, "a_%05d.mka,%d,%d\n", k, k * 10, k * 10 + 10);
            strcat(list, line);
        }
        put(path_join(dir, L"list.csv"), list);
    });
    Path run = path_join(path_join(root, L"video"), L"run1");
    SHCreateDirectoryExW(0, run.s, 0);
    put(path_join(run, L"anchor.txt"), "5000000000");
    put(path_join(run, L"list.csv"), "v_00000.mkv,0.000000,2.000000\nv_00001.mkv,2.000000,4.000000\nv_00002.mkv,4.000000,6.000000\n");
    static const wchar_t *const vids[] = {L"v_00000.mkv", L"v_00001.mkv", L"v_00002.mkv"};
    for (const wchar_t *v : vids) put(path_join(run, v), "x");
    BufferIdx *b = (BufferIdx *)calloc(1, sizeof(BufferIdx)), *again = (BufferIdx *)calloc(1, sizeof(BufferIdx));
    bool full = false;
    T(buffer_read(root, b, 0, &full) && full);
    T(b->stream_count == streams && b->audio_seg_count == streams * segs);
    T(!strcmp(b->streams[streams - 1].dir, "20261099_mic_0") && b->streams[streams - 1].seg_count == segs);
    T(b->audio_segs[b->streams[streams - 1].first_seg + segs - 1].end_us == 1000000000ll * streams + 700000000ll);
    T(buffer_read(root, again, b, &full) && !full); // nothing changed: taken from the last read
    T(again->stream_count == streams && again->audio_seg_count == streams * segs && again->seg_count == 3);
    BufferIdx *copy = (BufferIdx *)calloc(1, sizeof(BufferIdx));
    buffer_idx_copy(copy, b);
    T(copy->audio_seg_count == streams * segs && copy->audio_segs != b->audio_segs &&
      !strcmp(copy->streams[streams - 1].dir, "20261099_mic_0"));
    // The pruner takes the oldest video segment, stream 0's first two and all of stream 1
    DeleteFileW(path_join(run, L"v_00000.mkv").s);
    DeleteFileW(path_join(path_join(audio, L"20260000_mic_0"), L"a_00000.mka").s);
    DeleteFileW(path_join(path_join(audio, L"20260000_mic_0"), L"a_00001.mka").s);
    T(remove_tree(path_join(audio, L"20260001_mic_0")));
    BufferIdx *pruned = (BufferIdx *)calloc(1, sizeof(BufferIdx));
    T(buffer_read(root, pruned, again, &full) && !full);
    T(pruned->seg_count == 2 && !strcmp(pruned->segs[0].name, "v_00001.mkv") && pruned->oldest_us == 5002000000ll);
    T(pruned->stream_count == streams - 1 && pruned->audio_seg_count == (streams - 1) * segs - 2);
    T(pruned->streams[0].seg_count == segs - 2 && !strcmp(pruned->audio_segs[0].name, "a_00002.mka"));
    T(!strcmp(pruned->streams[1].dir, "20260002_mic_0") && pruned->streams[1].first_seg == segs - 2);
    // The shared cache: a second read takes what changed since the first, and a forget makes the next one whole
    T(buffer_read_cached(root, b, &full) && full);
    T(buffer_read_cached(root, again, &full) && !full && again->seg_count == 2);
    buffer_read_forget();
    T(buffer_read_cached(root, again, &full) && full && again->audio_seg_count == pruned->audio_seg_count);
    AcquireSRWLockExclusive(&g_buf_cache.lock);
    buffer_idx_free(&g_buf_cache.idx);
    g_buf_cache.have = false;
    ReleaseSRWLockExclusive(&g_buf_cache.lock);
    BufferIdx *all[] = {b, again, copy, pruned};
    for (BufferIdx *x : all) {
        buffer_idx_free(x);
        free(x);
    }
    volatile LONG left = 0;
    test_parallel(streams, [&](i32 i) {
        if (!remove_tree(stream_dir(i))) InterlockedIncrement(&left);
    });
    T(!left && remove_tree(root));
}

// The preview page's picture (r2.cpp): a short clip gives a JPEG of its size.
// A renamed clip: its links and a share of it on its way take the new file and name; the pages stamp follows the
// accent
TEST(test_r2_retitle)
{
    static R2Share keep_shares[R2_MAX_SHARES];
    memcpy(keep_shares, g_r2.shares, sizeof keep_shares);
    i32 keep_count = g_r2.count;
    R2Job keep_job = g_r2.jobs[0];
    R2Work keep_work = g_r2.work[0];
    g_r2.count = 2;
    g_r2.shares[0] = {};
    g_r2.shares[1] = {};
    str_set(g_r2.shares[0].path, "C:\\clips\\a.mp4");
    str_set(g_r2.shares[0].title, "a");
    str_set(g_r2.shares[1].path, "C:\\clips\\other.mp4");
    str_set(g_r2.shares[1].title, "other");
    g_r2.jobs[0].id = 77;
    wcscpy(g_r2.work[0].src.s, L"C:\\clips\\a.mp4");
    str_set(g_r2.work[0].title, "a");
    r2_retitle(L"c:\\clips\\A.mp4", L"C:\\clips\\b.mp4", "Best one");
    T(!strcmp(g_r2.shares[0].path, "C:\\clips\\b.mp4") && !strcmp(g_r2.shares[0].title, "Best one"));
    T(!strcmp(g_r2.shares[1].title, "other"));
    T(!wcscmp(g_r2.work[0].src.s, L"C:\\clips\\b.mp4") && !strcmp(g_r2.work[0].title, "Best one"));
    memcpy(g_r2.shares, keep_shares, sizeof keep_shares);
    g_r2.count = keep_count;
    g_r2.jobs[0] = keep_job;
    g_r2.work[0] = keep_work;

    u32 keep_accent = g_app.config.accent;
    char a[65], b[65], c[65];
    T(r2_pages_stamp(a) && r2_pages_stamp(b) && !strcmp(a, b));
    g_app.config.accent = keep_accent ^ 0x102030;
    T(r2_pages_stamp(c) && strcmp(a, c));
    g_app.config.accent = keep_accent;
}

// The ffmpeg.exe the fixtures run (a test tool, not Rekodr's): the one on the PATH, else the one winget linked
static Path g_test_ffmpeg;

// A test that can't run here says so and is counted; with REKODR_NO_SKIP set (the release build) any skip fails
// the run, except one that needs what the release build's machine doesn't have (test_skip_env): those are listed by
// name at the end.
static i32 g_skipped;
static const char *g_skipped_env[32][2]; // test, kind
static i32 g_skipped_env_n;
// Removes the empty folder `dir`. A file deleted from it that another program (a virus scanner, the search indexer)
// still had open is only gone once it lets go, so this waits up to 2 s for the folder to empty.
static bool test_dir_removed(const Path &dir)
{
    for (i32 i = 0; i < 100; i++) {
        if (RemoveDirectoryW(dir.s) || GetLastError() == ERROR_FILE_NOT_FOUND) return true;
        Sleep(20);
    }
    return false;
}

static void test_skip(const char *test, const char *why)
{
    printf("%s: %s, skipped\n", test, why);
    g_skipped++;
}

// A test that needs what a generic build machine doesn't have: kind "local", a file a developer points it at (a long
// recording, a speech sample), or "hardware", a GPU, NVENC or an AV1 encoder. Its skip never fails a run.
static void test_skip_env(const char *test, const char *kind, const char *why)
{
    printf("%s: %s, skipped (needs %s)\n", test, why, kind);
    if (g_skipped_env_n < COUNT(g_skipped_env)) {
        g_skipped_env[g_skipped_env_n][0] = test;
        g_skipped_env[g_skipped_env_n++][1] = kind;
    }
}

static bool test_ffmpeg(Path *out)
{
    *out = g_test_ffmpeg;
    return out->s[0] != 0;
}

// The clock counts QPC from the home's shared anchor: on the system clock, never going back, and a new anchor reaches
// every process through the mapping. Readings a thread switch apart get three tries.
TEST(test_clock)
{
    bool agree = false;
    for (i32 i = 0; i < 3 && !agree; i++) agree = llabs(now_us() - system_us()) < 20000;
    T(agree);
    i64 last = now_us();
    bool forward = true;
    for (i32 i = 0; i < 100000; i++) {
        i64 n = now_us();
        if (n < last) forward = false;
        last = n;
    }
    T(forward);
    i64 q = clock_qpc();
    T(clock_from_qpc(q + g_clock_freq) - clock_from_qpc(q) == 1000000);
    agree = false;
    for (i32 i = 0; i < 3 && !agree; i++) {
        q = clock_qpc();
        agree = llabs(clock_from_qpc(q) - now_us()) < 5000;
    }
    T(agree);

    T(test_home_hash() != 0); // never the running Rekodr's anchor
    wchar_t name[64];
    swprintf(name, 64, L"Local\\rekodr.clock.%08x", test_home_hash());
    HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
    T(m != 0);
    if (!m) return;
    const ClockAnchor *shared = (const ClockAnchor *)MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(ClockAnchor));
    T(shared && shared->seq > 0 && !(shared->seq & 1));
    if (shared) {
        i64 seq = shared->seq, at = clock_anchor();
        T(shared->seq == seq + 2 && shared->wall_us == at && llabs(at - system_us()) < 20000);
        UnmapViewOfFile(shared);
    }
    CloseHandle(m);
}

// ffmpeg.exe's arguments, for the fixtures that run it
static void arg_list(wchar_t *a, i32 cap, const char *const *args, i32 n)
{
    for (i32 i = 0; i < n; i++) cmd_arg8(a, cap, args[i]);
}

static void arg_pair(wchar_t *a, i32 cap, const char *key, const char *fmt, ...)
{
    char value[1200];
    va_list args;
    va_start(args, fmt);
    vsnprintf(value, sizeof value, fmt, args);
    va_end(args);
    cmd_arg8(a, cap, key);
    cmd_arg8(a, cap, value);
}

// Reads an export worker's output to the end.
static void export_drain(Proc *p, char *out, i32 cap)
{
    i32 n = 0;
    char buf[4096];
    for (DWORD got = 0; ReadFile(p->out, buf, sizeof buf, &got, 0) && got;) {
        i32 keep = (i32)got < cap - 1 - n ? (i32)got : cap - 1 - n;
        if (keep > 0) { memcpy(out + n, buf, keep); n += keep; }
    }
    out[n] = 0;
}

// An export worker is in the kill-on-close job, so it ends with the process that started it, a force-kill too:
// closing the job's handle is what the process's end does.
TEST(test_export_worker_job)
{
    proc_init();
    Proc p;
    T(export_send({EXPORT_SCRUB, 0}, 0, 0, 0, &p, true)); // a scrub worker waits on stdin for as long as it's open
    BOOL in_job = FALSE;
    T(IsProcessInJob(p.process, g_job, &in_job) && in_job);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = {};
    T(QueryInformationJobObject(g_job, JobObjectExtendedLimitInformation, &info, sizeof info, 0));
    T(info.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE);
    T(proc_wait(&p, 200) == -1);
    CloseHandle(g_job);
    T(proc_wait(&p, 5000) != -1);
    proc_close(&p);
    proc_init();
}

// The export worker runs a job; a queued job waits for the one running, and killing that one lets the next run.
TEST(test_export_worker)
{
    proc_init();
    // The workers log into a home of their own
    wchar_t home[MAX_PATH], old_home[MAX_PATH] = {};
    bool had_home = GetEnvironmentVariableW(L"REKODR_HOME", old_home, MAX_PATH) > 0;
    GetTempPathW(MAX_PATH, home);
    swprintf(home + wcslen(home), MAX_PATH - wcslen(home), L"rekodr-test-export-%u", GetCurrentProcessId());
    SetEnvironmentVariableW(L"REKODR_HOME", home);
    f64 load = gpu_encode_load();
    T(load >= 0 && load <= 100);
    static char out[65536];
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path clip = {};
    swprintf(clip.s, MAX_PATH, L"%srekodr-test-export-%u.mp4", temp, GetCurrentProcessId());

    // A long job at idle priority, and a short one queued behind it
    static MediaJob slow, quick;
    media_job_reset(&slow);
    str_set(media_add_input(&slow, Path{L"testsrc2=size=1920x1080:rate=60:duration=600"}, false)->format, "lavfi");
    slow.graph = "[0:v]format=yuv420p[v]";
    MediaOut *o = media_add_output(&slow, "v", false);
    str_set(o->encoder, "libx264");
    str_set(o->opts, "preset=medium");
    slow.out_path = Path{L"-"};
    str_set(slow.out_format, "null");
    media_job_reset(&quick);
    str_set(media_add_input(&quick, Path{L"testsrc2=size=160x90:rate=30:duration=1"}, false)->format, "lavfi");
    quick.graph = "[0:v]format=yuv420p[v]";
    o = media_add_output(&quick, "v", false);
    str_set(o->encoder, "libx264");
    str_set(o->opts, "preset=ultrafast");
    quick.out_path = clip;
    str_set(quick.out_format, "mp4");
    Proc a, b;
    T(export_media_start(&slow, EXPORT_QUEUE | EXPORT_IDLE, &a));
    char line[256];
    T(pipe_read_line(a.out, line, sizeof line) && starts_with(line, "progress ")); // running
    T(GetPriorityClass(a.process) == IDLE_PRIORITY_CLASS);
    T(export_media_start(&quick, EXPORT_QUEUE, &b));
    T(proc_wait(&b, 1500) == -1); // waiting for its turn
    proc_kill(&a);
    T(proc_wait(&a, 5000) != 0);
    proc_close(&a);
    export_drain(&b, out, sizeof out);
    T(proc_wait(&b, 30000) == 0 && GetFileAttributesW(clip.s) != INVALID_FILE_ATTRIBUTES);
    proc_close(&b);
    DeleteFileW(clip.s);

    // Each worker logged its job, by its process id
    Path local = local_dir_from_env(), log = path_join(local, L"export.log");
    i64 len = 0;
    char *text = read_file(log.s, &len);
    T(text && strstr(text, ": media, flags 3, waited") != 0 && strstr(text, ": media ended with 0") != 0);
    free(text);
    DeleteFileW(log.s);
    RemoveDirectoryW(local.s);
    RemoveDirectoryW(home);
    test_home_creds_end(home);
    SetEnvironmentVariableW(L"REKODR_HOME", had_home ? old_home : 0);
}

TEST(test_r2_thumb)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_r2_thumb", "no ffmpeg");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path clip = {}, jpg = {};
    swprintf(clip.s, MAX_PATH, L"%srekodr-test-thumb-%u.mp4", temp, GetCurrentProcessId());
    swprintf(jpg.s, MAX_PATH, L"%s.jpg", clip.s);
    wchar_t args[2048] = {};
    static const char *const gen[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-f", "lavfi", "-i",
                                      "testsrc=size=320x180:rate=30:duration=2", "-pix_fmt", "yuv420p"};
    arg_list(args, COUNT(args), gen, COUNT(gen));
    cmd_arg(args, COUNT(args), clip.s);
    T(proc_run(ffmpeg.s, args, 60000, 0, 0) == 0);
    i32 w = 0, h = 0;
    T(r2_make_thumb(clip, jpg, &w, &h));
    T(w == 320 && h == 180);
    i64 len = 0;
    char *pic = read_file(jpg.s, &len);
    T(pic && len > 2 && (u8)pic[0] == 0xFF && (u8)pic[1] == 0xD8);
    free(pic);
    DeleteFileW(jpg.s);
    DeleteFileW(clip.s);
}

// A stream's sound as the recorder writes it: an ffmpeg lavfi source's samples (or, with !lavfi, a file's) through
// AudioEnc into `stream`.
static bool test_audio_stream(const Path &ffmpeg, const char *src, const Path &stream, bool lavfi = true)
{
    Path raw = path_join(stream, L"src.f32");
    wchar_t args[2048] = {};
    static const char *const head[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-f", "lavfi", "-i"};
    static const char *const tail[] = {"-ac", "2", "-ar", "48000", "-f", "f32le"};
    if (lavfi) arg_list(args, COUNT(args), head, COUNT(head));
    else arg_list(args, COUNT(args), head, 5), arg_list(args, COUNT(args), head + 7, 1);
    cmd_arg8(args, COUNT(args), src);
    arg_list(args, COUNT(args), tail, COUNT(tail));
    cmd_arg(args, COUNT(args), raw.s);
    i64 len = 0;
    char *pcm = proc_run(ffmpeg.s, args, 60000, 0, 0) == 0 ? read_file(raw.s, &len) : 0;
    DeleteFileW(raw.s);
    static AudioEnc e;
    bool ok = pcm && audio_enc_open(&e, stream) && audio_enc_write(&e, (const f32 *)pcm, len / AUDIO_FRAME_BYTES);
    ok = audio_enc_close(&e) && ok;
    free(pcm);
    return ok;
}

// A stream's waveform as the audio writer measures it: chunks of 10 minutes, the one being written read as it grows
// (its levels built from the finest), each finished with its levels when the next starts, reading back what Delete
// footage zeroed.
TEST(test_buffer_wave)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-wave-%u", temp, GetCurrentProcessId());
    static AudioWriter w;
    w = {};
    w.dir = path_join(path_join(root, L"audio"), L"s1");
    SHCreateDirectoryExW(0, w.dir.s, 0);
    w.wave = INVALID_HANDLE_VALUE;
    w.wave_chunk = -1;
    w.open = true;
    w.wave_ms = 1;
    w.start_us = 1700000000000000ll;
    static f32 pcm[48000 * 2];
    auto feed = [&](i64 frames, f32 amp) {
        for (i32 i = 0; i < COUNT(pcm); i++) pcm[i] = amp;
        while (frames > 0) {
            i64 n = frames < 48000 ? frames : 48000;
            writer_peaks(&w, (const u8 *)pcm, (u32)(n * AUDIO_FRAME_BYTES));
            w.frames += n;
            frames -= n;
        }
    };
    // 10 minutes and 1.5 s: loud for a millisecond at 600.150 s and at 601.000 s
    i64 ms = AUDIO_RATE / 1000;
    feed(600150 * ms, 0);
    feed(ms, 0.5f);
    feed(849 * ms, 0);
    feed(ms, 0.5f);
    feed(499 * ms, 0);
    writer_wave_flush(&w);
    T(w.wave_chunk == 1 && path_exists(wave_chunk_path(w.dir, 0).s));
    WaveChunk c;
    T(wave_chunk_open(wave_chunk_path(w.dir, 0), false, &c) && !c.open && c.values == wave_buf_values(1) &&
      c.start_us == w.start_us);
    wave_chunk_shut(&c);
    T(wave_chunk_open(wave_chunk_path(w.dir, 1), false, &c) && c.open && c.values == 1500 &&
      c.start_us == w.start_us + WAVE_BUF_CHUNK_US);
    wave_chunk_shut(&c);
    u8 loud = (u8)(sqrtf(0.5f) * 255 + 0.5f);
    // The timeline's peaks: chunk 0's, then the whole ones of the chunk being written
    i32 n = 0;
    u8 *pk = tl_peaks_read(root, "s1", 0, &n);
    T(pk && n == TL_PEAK_CHUNK + 1500 / 64 && pk[TL_PEAK_CHUNK + 2] == loud && pk[TL_PEAK_CHUNK + 15] == loud &&
      pk[TL_PEAK_CHUNK + 3] == 0);
    free(pk);
    pk = tl_peaks_read(root, "s1", TL_PEAK_CHUNK + 10, &n);
    T(pk && n == 1500 / 64 - 10 && pk[5] == loud);
    free(pk);
    i64 fine_us = 0;
    u8 *fine = tl_fine_read(root, "s1", 1, 0, 0, &n, &fine_us);
    T(fine && n == 1500 && fine_us == 1000 && fine[150] == loud && fine[149] == 0 && fine[1000] == loud);
    free(fine);
    // Delete footage over 600.100 to 600.200 s, then the chunk finishes: its levels leave the stretch out
    wave_chunk_zero(wave_chunk_path(w.dir, 1), w.start_us + 600100000, w.start_us + 600200000);
    writer_wave_close(&w);
    T(wave_chunk_open(wave_chunk_path(w.dir, 1), false, &c) && !c.open && c.values == 1500);
    u8 l0[1500] = {}, l6[24] = {};
    T(wave_chunk_level(&c, 0, 0, 1500, l0) == 1500 && l0[150] == 0 && l0[1000] == loud);
    T(wave_chunk_level(&c, 6, 0, 100, l6) == 24 && l6[2] == 0 && l6[15] == loud);
    wave_chunk_shut(&c);
    pk = tl_peaks_read(root, "s1", 0, &n);
    T(pk && n == TL_PEAK_CHUNK + 24 && pk[TL_PEAK_CHUNK + 2] == 0 && pk[TL_PEAK_CHUNK + 15] == loud);
    free(pk);
    // A stream at a Waveform detail of 10 ms: the timeline's 64 ms peaks from its 40 ms values, a value across two
    // peaks in both
    static AudioWriter w10;
    w10 = {};
    w10.dir = path_join(path_join(root, L"audio"), L"s2");
    SHCreateDirectoryExW(0, w10.dir.s, 0);
    w10.wave = INVALID_HANDLE_VALUE;
    w10.wave_chunk = -1;
    w10.open = true;
    w10.wave_ms = 10;
    w10.start_us = w.start_us;
    auto feed10 = [&](i64 frames, f32 amp) {
        for (i32 i = 0; i < COUNT(pcm); i++) pcm[i] = amp;
        while (frames > 0) {
            i64 k = frames < 48000 ? frames : 48000;
            writer_peaks(&w10, (const u8 *)pcm, (u32)(k * AUDIO_FRAME_BYTES));
            w10.frames += k;
            frames -= k;
        }
    };
    feed10(1000 * ms, 0);
    feed10(10 * ms, 0.5f);
    feed10(490 * ms, 0);
    writer_wave_flush(&w10);
    T(wave_chunk_open(wave_chunk_path(w10.dir, 0), false, &c) && c.open && c.ms == 10 && c.values == 150);
    wave_chunk_shut(&c);
    pk = tl_peaks_read(root, "s2", 0, &n);
    T(pk && n == 23 && pk[14] == 0 && pk[15] == loud && pk[16] == loud && pk[17] == 0);
    free(pk);
    i64 per_us = 0;
    fine = tl_fine_read(root, "s2", 0, 0, 0, &n, &per_us); // 1 ms wanted: its finest, 10 ms
    T(fine && n == 150 && per_us == 10000 && fine[100] == loud);
    free(fine);
    writer_wave_close(&w10);
    SHFILEOPSTRUCTW op = {};
    static wchar_t from[MAX_PATH + 2];
    memset(from, 0, sizeof from);
    wcscpy(from, root.s);
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}

// A stream with sound but no waveform chunks gets them built from its segments: in view first, then newest first,
// never the chunk a stream being recorded still writes, never over a chunk that is there.
TEST(test_wave_backfill)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_wave_backfill", "no ffmpeg");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-backfill-%u", temp, GetCurrentProcessId());
    Path stream = path_join(path_join(root, L"audio"), L"s1");
    SHCreateDirectoryExW(0, stream.s, 0);
    // 25 s: silent but for a tone at half scale from 12 s to 12.5 s
    T(test_audio_stream(ffmpeg, "aevalsrc='if(between(t,12,12.5),0.5*sin(2*PI*440*t),0)':d=25:s=48000", stream));
    const i64 t0 = 1700000000000000ll;
    TlWaveStream ws = {};
    str_set(ws.dir, "s1");
    ws.start_us = t0;
    bool whole = true;
    // Being recorded, its only chunk is still being written
    ws.open = true;
    T(!tl_wave_stream(root, ws, false, 0, 0, 1, &whole) && !whole && !path_exists(wave_chunk_path(stream, 0).s));
    ws.open = false;
    T(tl_wave_stream(root, ws, false, 0, 0, 1, &whole) && !whole);
    T(!tl_wave_stream(root, ws, false, 0, 0, 1, &whole) && whole);
    WaveChunk c;
    T(wave_chunk_open(wave_chunk_path(stream, 0), false, &c) && !c.open && c.ms == 1 && c.start_us == t0 &&
      c.values >= 24990 && c.values <= 25040);
    static u8 l0[25000];
    u8 l9[64] = {};
    T(wave_chunk_level(&c, 0, 0, c.values, l0) == c.values && wave_chunk_level(&c, 9, 0, 64, l9) > 0);
    // ffmpeg spreads the mono tone over two channels at -3 dB
    u8 loud = (u8)(sqrtf(0.5f * 0.7071f) * 255 + 0.5f), quiet = 0, tone = 255, top = 0;
    for (i64 i = 0; i < c.values; i++) {
        if (i < 11990 || i >= 12520) quiet = l0[i] > quiet ? l0[i] : quiet;
        if (i >= 12010 && i < 12490) tone = l0[i] < tone ? l0[i] : tone;
    }
    for (u8 v : l9) top = v > top ? v : top;
    T(quiet < 20 && tone > loud - 30 && tone < loud + 30 && l9[12000 / 512] == top && top >= tone);
    wave_chunk_shut(&c);
    i32 n = 0;
    u8 *pk = tl_peaks_read(root, "s1", 0, &n);
    T(pk && n == (i32)((c.values + 63) / 64) && pk[12200 / 64] > loud - 30 && pk[5000 / 64] < 20);
    free(pk);

    // Two chunks missing (the second's segment copied in at 10 min): the one in view, then the newest
    CopyFileW(path_join(stream, L"a_00001.mka").s, path_join(stream, L"a_00061.mka").s, FALSE);
    DeleteFileW(wave_chunk_path(stream, 0).s);
    T(!tl_wave_stream(root, ws, true, t0 + WAVE_BUF_CHUNK_US * 3, t0 + WAVE_BUF_CHUNK_US * 4, 1, &whole));
    T(tl_wave_stream(root, ws, true, t0 + 5000000, t0 + 6000000, 1, &whole));
    T(path_exists(wave_chunk_path(stream, 0).s) && !path_exists(wave_chunk_path(stream, 1).s));
    DeleteFileW(wave_chunk_path(stream, 0).s);
    T(tl_wave_stream(root, ws, false, 0, 0, 5, &whole));
    T(wave_chunk_open(wave_chunk_path(stream, 1), false, &c) && !c.open && c.ms == 5 &&
      c.start_us == t0 + WAVE_BUF_CHUNK_US && c.values > 3990 && c.values <= 4010);
    wave_chunk_shut(&c);
    T(!path_exists(wave_chunk_path(stream, 0).s));
    T(tl_wave_stream(root, ws, false, 0, 0, 5, &whole) && path_exists(wave_chunk_path(stream, 0).s));
    T(!tl_wave_stream(root, ws, false, 0, 0, 5, &whole) && whole);
    // Nothing left under another name
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(path_join(stream, L"*.part").s, &fd);
    T(f == INVALID_HANDLE_VALUE);
    if (f != INVALID_HANDLE_VALUE) FindClose(f);
    SHFILEOPSTRUCTW op = {};
    static wchar_t from[MAX_PATH + 2];
    memset(from, 0, sizeof from);
    wcscpy(from, root.s);
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}

// A steady tone across six 10 s segment joins: decoded one file after another, as saves and Play do, the samples
// carry on smoothly at every join, and the waveform built from them is as level there as anywhere.
TEST(test_wave_joins)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_wave_joins", "no ffmpeg");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-joins-%u", temp, GetCurrentProcessId());
    Path stream = path_join(path_join(root, L"audio"), L"s1");
    SHCreateDirectoryExW(0, stream.s, 0);
    T(test_audio_stream(ffmpeg, "sine=frequency=440:duration=70:sample_rate=48000", stream));
    // The samples, each one's size: from one to the next it changes at most 2 pi 440 / 48000 of the tone's height
    TlWaveDec d = {};
    d.per = 1;
    d.cap = 70 * AUDIO_RATE;
    d.peak = (f32 *)calloc((size_t)d.cap, sizeof(f32));
    d.pkt = av_packet_alloc();
    d.fr = av_frame_alloc();
    for (i32 n = 0; n < 7 && d.peak; n++) {
        wchar_t name[32];
        swprintf(name, COUNT(name), L"a_%05d.mka", n);
        tl_wave_dec_file(&d, path_join(stream, name), n ? -1 : tl_wave_seg_at(0, 0));
    }
    if (d.dec && avcodec_send_packet(d.dec, 0) >= 0) tl_wave_dec_take(&d);
    T(d.end > 69 * AUDIO_RATE);
    f32 top = 0, jump = 0;
    for (i64 i = AUDIO_RATE; d.peak && i < 69 * AUDIO_RATE; i++) {
        top = d.peak[i] > top ? d.peak[i] : top;
        f32 j = fabsf(d.peak[i + 1] - d.peak[i]);
        jump = j > jump ? j : jump;
    }
    T(top > 0.05f && jump < top * 2 * 3.1416f * 440 / AUDIO_RATE * 2);
    avcodec_free_context(&d.dec);
    av_frame_free(&d.fr);
    av_packet_free(&d.pkt);
    free(d.peak);
    // The waveform: every value from 1 s to 69 s within a few steps of the rest
    TlWaveStream ws = {};
    str_set(ws.dir, "s1");
    ws.start_us = 1700000000000000ll;
    bool whole = false;
    T(tl_wave_stream(root, ws, false, 0, 0, 1, &whole));
    WaveChunk c;
    static u8 l0[71000];
    T(wave_chunk_open(wave_chunk_path(stream, 0), false, &c) && c.values >= 69900 && c.values <= 71000 &&
      wave_chunk_level(&c, 0, 0, c.values, l0) == c.values);
    wave_chunk_shut(&c);
    u8 lo = 255, hi = 0;
    for (i32 v = 1000; v < 69000; v++) {
        lo = l0[v] < lo ? l0[v] : lo;
        hi = l0[v] > hi ? l0[v] : hi;
    }
    T(hi > 50 && hi - lo <= 4);
    SHFILEOPSTRUCTW op = {};
    static wchar_t from[MAX_PATH + 2];
    memset(from, 0, sizeof from);
    wcscpy(from, root.s);
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}

// Delete footage (erase.cpp): video segments over the stretch go, sound over it is silenced exactly, the rest stays.
TEST(test_erase)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_erase", "no ffmpeg");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-erase-%u", temp, GetCurrentProcessId());
    Path run = path_join(path_join(root, L"video"), L"run1"), stream = path_join(path_join(root, L"audio"), L"s1_mic_0");
    Path posters = path_join(root, L"posters");
    SHCreateDirectoryExW(0, run.s, 0);
    SHCreateDirectoryExW(0, stream.s, 0);
    CreateDirectoryW(posters.s, 0);
    auto put = [](const Path &p, const char *text) {
        FILE *f = _wfopen(p.s, L"wb");
        if (f) { fputs(text, f); fclose(f); }
    };
    // 30 s of a tone, as the recorder writes it: 10 s Opus segments whose timestamps carry on from the start
    const i64 t0 = 1700000000000000ll;
    char text[256];
    snprintf(text, sizeof text, "{\"kind\":\"mic\",\"exe\":\"mic\",\"start_us\":%lld}", t0);
    put(path_join(stream, L"meta.json"), text);
    T(test_audio_stream(ffmpeg, "sine=frequency=440:duration=30:sample_rate=48000", stream));
    // Its waveform: one finished chunk, 200 throughout
    {
        static u8 fine[30000];
        memset(fine, 200, sizeof fine);
        HANDLE h = CreateFileW(wave_chunk_path(stream, 0).s, GENERIC_READ | GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
        T(h != INVALID_HANDLE_VALUE && wave_head_write(h, 1, 1, 1, t0, 0) &&
          wave_file_io(h, true, sizeof(WaveHead), fine, sizeof fine) && wave_chunk_close(h));
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    // 15 video segments of 2 s (their content isn't read)
    snprintf(text, sizeof text, "%lld", t0);
    put(path_join(run, L"anchor.txt"), text);
    static char list[2048];
    list[0] = 0;
    for (i32 k = 0; k < 15; k++) {
        wchar_t seg[32];
        swprintf(seg, 32, L"v_%05d.mkv", k);
        put(path_join(run, seg), "x");
        char line[64];
        snprintf(line, sizeof line, "v_%05d.mkv,%d.000000,%d.000000\n", k, k * 2, k * 2 + 2);
        strcat(list, line);
    }
    put(path_join(run, L"list.csv"), list);
    wchar_t pname[64];
    swprintf(pname, COUNT(pname), L"p-%016llx.jpg", (u64)(t0 + 12000000));
    put(path_join(posters, pname), "x");

    // 13 s to 15.5 s: video segments 6 and 7 (12-16 s) go; sound segment 1 (10-20 s) is silent from 13 s to 15.5 s
    EraseJob j = {};
    j.from_us = t0 + 13000000;
    j.to_us = t0 + 15500000;
    j.buffer_dir = root;
    j.posters = posters;
    BufferIdx *b = (BufferIdx *)calloc(1, sizeof(BufferIdx));
    EraseDone *done = (EraseDone *)malloc(ERASE_DONE_MAX * sizeof(EraseDone));
    i32 done_n = 0, videos = 0;
    bool open = true;
    u64 before0 = 0, before1 = 0;
    {
        WIN32_FILE_ATTRIBUTE_DATA a = {};
        if (GetFileAttributesExW(path_join(stream, L"a_00000.mka").s, GetFileExInfoStandard, &a)) before0 = a.nFileSizeLow;
        if (GetFileAttributesExW(path_join(stream, L"a_00001.mka").s, GetFileExInfoStandard, &a)) before1 = a.nFileSizeLow;
    }
    // Held open: segment 6, a big one, by a scrub worker that read a frame of it (it lets go when the pass begins),
    // and sound segment 1 by a reader that doesn't share deleting, as another program would (it stays until let go)
    {
        static MediaJob mj;
        media_job_reset(&mj);
        str_set(media_add_input(&mj, Path{L"testsrc2=size=160x90:rate=30:duration=2"}, false)->format, "lavfi");
        mj.graph = "[0:v]format=yuv420p[v]";
        MediaOut *o = media_add_output(&mj, "v", false);
        str_set(o->encoder, "libx264");
        str_set(o->opts, "preset=ultrafast");
        mj.out_path = path_join(run, L"v_00006.mkv");
        str_set(mj.out_format, "matroska");
        T(export_media(&mj, 0) == 0);
        // Past SCRUB_WHOLE_BYTES, so the worker keeps the file open rather than reading it whole
        FILE *f = _wfopen(mj.out_path.s, L"ab");
        static u8 pad[1 << 20];
        for (i32 k = 0; f && k < 33; k++) fwrite(pad, 1, sizeof pad, f);
        if (f) fclose(f);
    }
    static ScrubLink held;
    ScrubAsk sa = {};
    ScrubAnswer ans;
    u8 *px = 0;
    sa.file = path_join(run, L"v_00006.mkv");
    sa.at = 1.0;
    sa.max_w = sa.max_h = 80;
    T(scrub_ask(&held, sa, &ans, &px) && px && held.proc.process);
    free(px);
    T(!DeleteFileW(sa.file.s) && GetLastError() == ERROR_SHARING_VIOLATION);
    HANDLE reader = CreateFileW(path_join(stream, L"a_00001.mka").s, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                0, OPEN_EXISTING, 0, 0);
    T(reader != INVALID_HANDLE_VALUE);
    i32 left = 0;
    T(erase_pass(j, b, done, &done_n, &videos, &open, &left));
    T(!held.proc.process && videos == 2 && left == 1 && done_n == 1 && !done[0].placed);
    T(path_exists(path_join(stream, L"erase-a_00001.mka.tmp").s));
    {
        WIN32_FILE_ATTRIBUTE_DATA a = {};
        T(GetFileAttributesExW(path_join(stream, L"a_00001.mka").s, GetFileExInfoStandard, &a) &&
          a.nFileSizeLow == before1);
    }
    CloseHandle(reader);
    // Let go: the silenced copy takes its place on the next pass
    T(erase_pass(j, b, done, &done_n, &videos, &open, &left));
    T(!open && left == 0 && done_n == 1 && done[0].placed && !strcmp(done[0].name, "a_00001.mka"));
    T(!path_exists(path_join(stream, L"erase-a_00001.mka.tmp").s));
    T(!path_exists(path_join(run, L"v_00006.mkv").s) && !path_exists(path_join(run, L"v_00007.mkv").s));
    T(path_exists(path_join(run, L"v_00005.mkv").s) && path_exists(path_join(run, L"v_00008.mkv").s));
    T(!path_exists(path_join(posters, pname).s));
    T(buffer_read(root, b) && b->seg_count == 13 && b->audio_seg_count >= 3);
    {
        WIN32_FILE_ATTRIBUTE_DATA a = {};
        T(GetFileAttributesExW(path_join(stream, L"a_00000.mka").s, GetFileExInfoStandard, &a) && a.nFileSizeLow == before0);
        T(GetFileAttributesExW(path_join(stream, L"a_00001.mka").s, GetFileExInfoStandard, &a) && a.nFileSizeLow != before1);
    }
    // The loudest sound in the stretch, and either side of it
    auto loudest = [&](f64 a, f64 z) {
        wchar_t c[2048] = {};
        static const char *const head[] = {"-hide_banner", "-nostdin", "-copyts", "-i"};
        arg_list(c, COUNT(c), head, COUNT(head));
        cmd_arg(c, COUNT(c), path_join(stream, L"a_00001.mka").s);
        arg_pair(c, COUNT(c), "-af", "atrim=start=%.3f:end=%.3f,volumedetect", a, z);
        cmd_arg8(c, COUNT(c), "-f");
        cmd_arg8(c, COUNT(c), "null");
        cmd_arg8(c, COUNT(c), "-");
        static char out[16384];
        proc_run(ffmpeg.s, c, 60000, out, sizeof out);
        const char *m = strstr(out, "max_volume:");
        return m ? atof(m + 11) : 0.0;
    };
    T(loudest(13.1, 15.4) < -80);
    T(loudest(11.0, 12.8) > -40);
    T(loudest(15.7, 19.0) > -40);
    // The waveform is zeroed over the stretch, in its finest level and those above
    {
        WaveChunk wc;
        static u8 back[30000];
        u8 l6[500] = {};
        T(wave_chunk_open(wave_chunk_path(stream, 0), false, &wc) && !wc.open && wc.values == 30000);
        T(wave_chunk_level(&wc, 0, 0, 30000, back) == 30000 && wave_chunk_level(&wc, 6, 0, 500, l6) == 469);
        T(back[12999] == 200 && back[13000] == 0 && back[15499] == 0 && back[15500] == 200);
        T(l6[202] == 200 && l6[203] == 200 && l6[204] == 0 && l6[241] == 0 && l6[242] == 200);
        wave_chunk_shut(&wc);
    }
    // Again: nothing more to do
    T(!erase_pass(j, b, done, &done_n, &videos, &open, &left) && done_n == 1 && left == 0);
    buffer_idx_free(b);
    free(b);
    free(done);
    SHFILEOPSTRUCTW op = {};
    static wchar_t from[MAX_PATH + 2];
    memset(from, 0, sizeof from);
    wcscpy(from, root.s);
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_NO_UI;
    T(SHFileOperationW(&op) == 0);
}

// Saves from AV1 footage (NVENC): a clip smart cut on its frames, its ends encoded with av1_nvenc and its stream
// header the recording's; a clip encoded whole; and a Share's or a link's copy, of the footage or of the saved clip,
// which is always H.264.
TEST(test_save_av1)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg) || !capture_probe(VENDOR_NVENC, "av1")) {
        test_skip_env("test_save_av1", "hardware", "no AV1 recording here");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-av1save-%u", temp, GetCurrentProcessId());
    Path run = path_join(path_join(root, L"video"), L"run1");
    SHCreateDirectoryExW(0, run.s, 0);
    const i64 t0 = 1700000000000000ll;
    FILE *af = _wfopen(path_join(run, L"anchor.txt").s, L"wb");
    if (af) fprintf(af, "%lld 30", t0), fclose(af);
    wchar_t args[4096] = {};
    static const char *const vid[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-f", "lavfi", "-i",
                                      "testsrc2=size=320x180:rate=30:duration=20", "-c:v", "av1_nvenc", "-g", "60",
                                      "-bf", "0", "-pix_fmt", "yuv420p", "-f", "segment", "-segment_time", "2",
                                      "-segment_format", "matroska", "-reset_timestamps", "0", "-segment_list_type",
                                      "csv", "-segment_list"};
    arg_list(args, COUNT(args), vid, COUNT(vid));
    cmd_arg(args, COUNT(args), path_join(run, L"list.csv").s);
    cmd_arg(args, COUNT(args), path_join(run, L"v_%05d.mkv").s);
    T(proc_run(ffmpeg.s, args, 60000, 0, 0) == 0);
    // Frames in a file's video, by FFmpeg
    auto frames = [&](const char *file) {
        Path list = path_join(root, L"frames.txt");
        wchar_t c[2048] = {};
        static const char *const head[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-i"};
        arg_list(c, COUNT(c), head, COUNT(head));
        cmd_arg8(c, COUNT(c), file);
        static const char *const tail[] = {"-map", "0:v:0", "-fps_mode", "passthrough", "-f", "framecrc"};
        arg_list(c, COUNT(c), tail, COUNT(tail));
        cmd_arg(c, COUNT(c), list.s);
        if (proc_run(ffmpeg.s, c, 60000, 0, 0) != 0) return -1;
        i32 n = 0;
        char line[512];
        FILE *f = _wfopen(list.s, L"rb");
        while (f && fgets(line, sizeof line, f))
            if (line[0] != '#') n++;
        if (f) fclose(f);
        DeleteFileW(list.s);
        return n;
    };
    SaveWork *w = &g_save_work;
    auto setup = [&](u32 id, SaveKind kind) {
        memset(w, 0, sizeof *w);
        w->req.audio = CLIP_AUDIO_DEFAULT;
        w->cfg.buffer_dir = root;
        w->cfg.work_dir = path_join(root, L"work");
        w->cfg.save_dir = path_join(root, L"saved");
        CreateDirectoryW(w->cfg.work_dir.s, 0);
        str_set(w->cfg.codec, "av1");
        w->cfg.vendor = VENDOR_NVENC;
        str_set(w->cfg.rec_encoder, "av1_nvenc");
        str_set(w->cfg.rec_opts, "g=60 bf=0");
        w->cfg.rec_vendor = VENDOR_NVENC;
        w->req.id = id;
        w->req.kind = kind;
        w->req.from_us = t0 + 3300000;
        w->req.to_us = t0 + 15700000;
        w->req.exact = true;
    };
    static MediaProbe p;
    char out[1024], err[256];
    // 3.3 s to 15.7 s: 372 frames at 30 fps
    setup(90, SAVE_CLIP);
    T(save_run(w, out, sizeof out) == SAVE_EV_DONE);
    T(w->smart_ends == 2);
    {
        Path made;
        utf8_to_wide(out, made.s, MAX_PATH);
        T(media_probe(made, &p, err, sizeof err) && p.stream_count >= 1 && !strcmp(p.streams[0].codec, "av1"));
    }
    T(frames(out) == 372);
    Path clip;
    utf8_to_wide(out, clip.s, MAX_PATH);
    // Encoded whole (no recorder's encoder for a smart cut): the last frame too, though AV1's decoders forget the
    // frame rate
    setup(91, SAVE_CLIP);
    w->cfg.rec_encoder[0] = 0;
    T(save_run(w, out, sizeof out) == SAVE_EV_DONE);
    T(w->smart_ends == 0 && frames(out) == 372);
    setup(92, SAVE_SHARE);
    w->req.edit.out_dir = path_join(root, L"share");
    str_set(w->req.edit.stem, "as-is");
    w->req.edit.aim_bytes = 50000000;
    T(save_run(w, out, sizeof out) == SAVE_EV_DONE);
    Path made = path_join(w->req.edit.out_dir, L"as-is.mp4");
    T(media_probe(made, &p, err, sizeof err) && p.stream_count >= 1);
    T(!strcmp(p.streams[0].codec, "h264") && p.streams[0].width == 320 && p.streams[0].height == 180);
    T(fabs(p.duration - 12.4) < 0.1);
    // A link's copy of the footage, with no size to keep to: H.264 too, where a copy of H.264 footage stays as recorded
    setup(93, SAVE_LINK);
    w->req.edit.out_dir = path_join(root, L"share");
    str_set(w->req.edit.stem, "link");
    T(save_run(w, out, sizeof out) == SAVE_EV_DONE);
    made = path_join(w->req.edit.out_dir, L"link.mp4");
    T(media_probe(made, &p, err, sizeof err) && p.stream_count >= 1 && !strcmp(p.streams[0].codec, "h264"));
    // Share and a link of the saved AV1 clip: both H.264
    static const SaveKind kinds[] = {SAVE_SHARE, SAVE_LINK};
    for (SaveKind kind : kinds) {
        setup(kind == SAVE_SHARE ? 94 : 95, kind);
        EditJob &e = w->req.edit;
        e.src = clip;
        e.out_dir = path_join(root, L"share");
        str_set(e.stem, kind == SAVE_SHARE ? "clip-share" : "clip-link");
        if (kind == SAVE_SHARE) e.aim_bytes = 50000000;
        char tagged[256];
        T(lib_probe(clip, &e.info, tagged, sizeof tagged));
        T(save_run(w, out, sizeof out) == SAVE_EV_DONE);
        made = path_join(e.out_dir, kind == SAVE_SHARE ? L"clip-share.mp4" : L"clip-link.mp4");
        T(media_probe(made, &p, err, sizeof err) && p.stream_count >= 1 && !strcmp(p.streams[0].codec, "h264"));
        T(fabs(p.duration - 12.4) < 0.1);
    }
    SHFILEOPSTRUCTW op = {};
    static wchar_t from[MAX_PATH + 2];
    memset(from, 0, sizeof from);
    wcscpy(from, root.s);
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_NO_UI;
    T(SHFileOperationW(&op) == 0);
}

// AV1 saves at their edges: a smart cut whose ends land on a keyframe or one frame past it, a clip inside one segment,
// a smart cut while the recorder records H.264 over AV1 footage, and saves across the switch from H.264 to AV1 footage
// and across a size change, which are made one H.264 stream at the larger size first (save_join). Each case prints
// what it made: every frame there, one size throughout, and the codec and size its header says.
TEST(test_save_av1_edges)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg) || !capture_probe(VENDOR_NVENC, "av1")) {
        test_skip_env("test_save_av1_edges", "hardware", "no AV1 recording here");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-av1edges-%u", temp, GetCurrentProcessId());
    const i64 t0 = 1700000000000000ll;
    // Three runs of 10 s back to back, 2 s segments, a keyframe every 60 frames: H.264 320x180, AV1 320x180,
    // AV1 640x360
    struct RunDef { const wchar_t *name; const char *codec, *size; i64 start; };
    static const RunDef runs[] = {{L"run1", "h264_nvenc", "320x180", t0},
                                  {L"run2", "av1_nvenc", "320x180", t0 + 10000000},
                                  {L"run3", "av1_nvenc", "640x360", t0 + 20000000}};
    for (const RunDef &r : runs) {
        Path run = path_join(path_join(root, L"video"), r.name);
        SHCreateDirectoryExW(0, run.s, 0);
        FILE *af = _wfopen(path_join(run, L"anchor.txt").s, L"wb");
        if (af) fprintf(af, "%lld 30", r.start), fclose(af);
        char src[128];
        snprintf(src, sizeof src, "testsrc2=size=%s:rate=30:duration=10", r.size);
        wchar_t args[4096] = {};
        const char *const vid[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-f", "lavfi", "-i", src,
                                   "-c:v", r.codec, "-g", "60", "-bf", "0", "-pix_fmt", "yuv420p", "-f", "segment",
                                   "-segment_time", "2", "-segment_format", "matroska", "-reset_timestamps", "0",
                                   "-segment_list_type", "csv", "-segment_list"};
        arg_list(args, COUNT(args), vid, COUNT(vid));
        cmd_arg(args, COUNT(args), path_join(run, L"list.csv").s);
        cmd_arg(args, COUNT(args), path_join(run, L"v_%05d.mkv").s);
        T(proc_run(ffmpeg.s, args, 60000, 0, 0) == 0);
    }
    // Frames in a file's video, and whether FFmpeg decodes it without an error
    // How many of a file's decoded frames are another size from its first, by showinfo's "s:WxH"
    auto resized = [&](const char *file) {
        static char said[1 << 20];
        wchar_t c[2048] = {};
        static const char *const head[] = {"-hide_banner", "-nostdin", "-i"};
        arg_list(c, COUNT(c), head, COUNT(head));
        cmd_arg8(c, COUNT(c), file);
        static const char *const tail[] = {"-map", "0:v:0", "-vf", "showinfo", "-f", "null", "-"};
        arg_list(c, COUNT(c), tail, COUNT(tail));
        if (proc_run(ffmpeg.s, c, 60000, said, sizeof said) != 0) return -1;
        char first[32] = {};
        i32 other = 0;
        for (const char *at = strstr(said, " s:"); at; at = strstr(at + 3, " s:")) {
            char size[32] = {};
            sscanf(at + 3, "%31s", size);
            if (!first[0]) str_set(first, size);
            else if (strcmp(first, size)) other++;
        }
        return other;
    };
    auto frames = [&](const char *file, bool *clean) {
        Path list = path_join(root, L"frames.txt");
        static char said[4096];
        wchar_t c[2048] = {};
        static const char *const head[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-i"};
        arg_list(c, COUNT(c), head, COUNT(head));
        cmd_arg8(c, COUNT(c), file);
        static const char *const tail[] = {"-map", "0:v:0", "-fps_mode", "passthrough", "-f", "framecrc"};
        arg_list(c, COUNT(c), tail, COUNT(tail));
        cmd_arg(c, COUNT(c), list.s);
        i32 rc = proc_run(ffmpeg.s, c, 60000, said, sizeof said);
        i32 n = 0;
        char line[512];
        FILE *f = _wfopen(list.s, L"rb");
        while (f && fgets(line, sizeof line, f))
            if (line[0] != '#') n++;
        if (f) fclose(f);
        DeleteFileW(list.s);
        *clean = rc == 0 && !said[0];
        return n;
    };
    SaveWork *w = &g_save_work;
    auto setup = [&](u32 id, i64 from, i64 to, const char *rec_encoder) {
        memset(w, 0, sizeof *w);
        w->req.audio = CLIP_AUDIO_DEFAULT;
        w->cfg.buffer_dir = root;
        w->cfg.work_dir = path_join(root, L"work");
        w->cfg.save_dir = path_join(root, L"saved");
        CreateDirectoryW(w->cfg.work_dir.s, 0);
        str_set(w->cfg.codec, "av1");
        w->cfg.vendor = VENDOR_NVENC;
        str_set(w->cfg.rec_encoder, rec_encoder);
        str_set(w->cfg.rec_opts, "g=60 bf=0");
        w->cfg.rec_vendor = VENDOR_NVENC;
        w->req.id = id;
        w->req.kind = SAVE_CLIP;
        w->req.from_us = t0 + from;
        w->req.to_us = t0 + to;
        w->req.exact = true;
    };
    struct Case { const char *what; i64 from, to; const char *enc; i32 want; const char *codec; i32 w; bool exact; };
    static const Case cases[] = {
        {"ends on keyframes (12 s to 16 s)", 12000000, 16000000, "av1_nvenc", 120, "av1", 320, true},
        {"ends a frame past keyframes", 12033334, 16033334, "av1_nvenc", 120, "av1", 320, true},
        {"inside one segment (12.5 s to 13.5 s)", 12500000, 13500000, "av1_nvenc", 30, "h264", 320, true},
        {"AV1 footage, recorder on H.264 (11.3 s to 17.7 s)", 11300000, 17700000, "h264_nvenc", 192, "h264", 320, true},
        {"across H.264 to AV1 (7.3 s to 13.7 s)", 7300000, 13700000, "av1_nvenc", 192, "h264", 320, true},
        {"across 320x180 to 640x360 (17.3 s to 23.7 s)", 17300000, 23700000, "av1_nvenc", 192, "h264", 640, true},
        {"all three runs, as recorded (0 s to 30 s)", 0, 30000000, "av1_nvenc", 900, "h264", 640, false},
    };
    static MediaProbe p;
    char out[1024], err[256];
    u32 id = 300;
    for (const Case &k : cases) {
        setup(id++, k.from, k.to, k.enc);
        w->req.exact = k.exact;
        u64 t = GetTickCount64();
        i64 ev = save_run(w, out, sizeof out);
        u64 ms = GetTickCount64() - t;
        if (ev != SAVE_EV_DONE) {
            printf("av1 edge: %s: failed (%s), %llu ms\n", k.what, out, ms);
            T(ev == SAVE_EV_DONE);
            continue;
        }
        Path made;
        utf8_to_wide(out, made.s, MAX_PATH);
        bool probed = media_probe(made, &p, err, sizeof err) && p.stream_count >= 1;
        bool clean = false;
        i32 n = frames(out, &clean), other = resized(out);
        printf("av1 edge: %s: %s %dx%d, %d frames (want %d, %d of another size), %s, smart ends %d, %llu ms\n", k.what,
               probed ? p.streams[0].codec : "?", probed ? p.streams[0].width : 0, probed ? p.streams[0].height : 0,
               n, k.want, other, clean ? "decodes clean" : "decode errors", w->smart_ends, ms);
        T(probed && clean && n == k.want && !other);
        T(probed && !strcmp(p.streams[0].codec, k.codec) && p.streams[0].width == k.w);
    }
    SHFILEOPSTRUCTW op = {};
    static wchar_t from[MAX_PATH + 2];
    memset(from, 0, sizeof from);
    wcscpy(from, root.s);
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_NO_UI;
    T(SHFileOperationW(&op) == 0);
}

// A save over the recorder's 10 s Opus segments: the sound runs on across each join, sample for sample, and stays
// where it was recorded to the end of the clip. An exact save starts and ends on its frames, the sound with it. A
// Share's copy of the buffer is made from it too.
TEST(test_save_seams)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_save_seams", "no ffmpeg");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-seams-%u", temp, GetCurrentProcessId());
    Path run = path_join(path_join(root, L"video"), L"run1"), stream = path_join(path_join(root, L"audio"), L"s1_game_0");
    SHCreateDirectoryExW(0, run.s, 0);
    SHCreateDirectoryExW(0, stream.s, 0);
    auto put = [](const Path &p, const char *text) {
        FILE *f = _wfopen(p.s, L"wb");
        if (f) { fputs(text, f); fclose(f); }
    };
    const i64 t0 = 1700000000000000ll;
    char text[256];
    snprintf(text, sizeof text, "{\"kind\":\"app\",\"exe\":\"game.exe\",\"start_us\":%lld}", t0);
    put(path_join(stream, L"meta.json"), text);
    snprintf(text, sizeof text, "%lld 30", t0);
    put(path_join(run, L"anchor.txt"), text);
    // 36 s of noise, encoded and cut as the recorder does it, and 36 s of video in 2 s segments
    static const char *const noise = "anoisesrc=d=36:c=pink:r=48000:a=0.3:seed=7";
    T(test_audio_stream(ffmpeg, noise, stream));
    wchar_t args[4096] = {};
    static const char *const vid[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-f", "lavfi", "-i",
                                      "testsrc=size=64x64:rate=30:duration=36", "-c:v", "libx264", "-g", "30", "-bf",
                                      "0", "-pix_fmt", "yuv420p", "-f", "segment", "-segment_time", "2",
                                      "-segment_format", "matroska", "-reset_timestamps", "0", "-segment_list_type",
                                      "csv", "-segment_list"};
    arg_list(args, COUNT(args), vid, COUNT(vid));
    cmd_arg(args, COUNT(args), path_join(run, L"list.csv").s);
    cmd_arg(args, COUNT(args), path_join(run, L"v_%05d.mkv").s);
    T(proc_run(ffmpeg.s, args, 60000, 0, 0) == 0);

    // Raw mono samples: the noise as made, and a file's first sound track
    auto decode = [&](const char *input, bool lavfi, i32 *count) {
        Path raw = path_join(root, L"raw.f32");
        wchar_t c[2048] = {};
        static const char *const head[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-y"};
        arg_list(c, COUNT(c), head, COUNT(head));
        if (lavfi) arg_pair(c, COUNT(c), "-f", "lavfi");
        cmd_arg8(c, COUNT(c), "-i");
        cmd_arg8(c, COUNT(c), input);
        static const char *const tail[] = {"-map", "0:a:0", "-ac", "1", "-ar", "48000", "-f", "f32le"};
        arg_list(c, COUNT(c), tail, COUNT(tail));
        cmd_arg(c, COUNT(c), raw.s);
        *count = 0;
        if (proc_run(ffmpeg.s, c, 60000, 0, 0) != 0) return (f32 *)0;
        FILE *f = _wfopen(raw.s, L"rb");
        if (!f) return (f32 *)0;
        fseek(f, 0, SEEK_END);
        long bytes = ftell(f);
        fseek(f, 0, SEEK_SET);
        f32 *s = (f32 *)malloc(bytes + 4);
        *count = (i32)(fread(s, 1, bytes, f) / 4);
        fclose(f);
        DeleteFileW(raw.s);
        return s;
    };
    i32 src_n = 0;
    f32 *src = decode(noise, true, &src_n);
    T(src && src_n == 36 * 48000);

    SaveWork *w = &g_save_work;
    // The recorder's encoder for a smart cut: the segments' own (libx264, a keyframe every 30 frames, no B-frames)
    struct { i64 from, to; bool exact, smart; } saves[] = {
        {3000000, 33000000, false, false},  // from the stream's first segment
        {13000000, 35500000, false, false}, // from its second, to its end
        {5300000, 30700000, true, false},   // on frames inside segments: 762 frames at 30 fps
        {5300000, 30700000, true, true},    // a saved clip: smart cut, the two ends encoded and the rest copied
    };
    for (auto &sv : saves) {
        memset(w, 0, sizeof *w);
        w->req.audio = CLIP_AUDIO_DEFAULT;
        w->cfg.buffer_dir = root;
        w->cfg.work_dir = path_join(root, L"work");
        str_set(w->cfg.codec, "h264");
        CreateDirectoryW(w->cfg.work_dir.s, 0);
        w->req.id = 77;
        w->req.kind = SAVE_CLIP;
        w->req.audio.main_only = !sv.smart; // the Mix alone
        w->req.from_us = t0 + sv.from;
        w->req.to_us = t0 + sv.to;
        w->req.exact = sv.exact;
        w->cfg.vendor = VENDOR_CPU;
        w->cfg.save_dir = path_join(root, L"saved");
        if (sv.smart) {
            str_set(w->cfg.rec_encoder, "libx264");
            str_set(w->cfg.rec_opts, "g=30 bf=0");
            w->cfg.rec_vendor = VENDOR_CPU;
        }
        char out[1024];
        T(save_run(w, out, sizeof out) == SAVE_EV_DONE);
        T(w->smart_ends == (sv.smart ? 2 : 0));
        T(w->buf.audio_seg_count == 4);
        // The clip is the video segments the stretch reaches into, or for an exact save the stretch itself
        i64 clip_start = sv.exact ? sv.from : -1, clip_end = sv.exact ? sv.to : 0;
        if (sv.exact) {
            Path list = path_join(root, L"frames.txt");
            wchar_t c[2048] = {};
            static const char *const head[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-i"};
            arg_list(c, COUNT(c), head, COUNT(head));
            cmd_arg8(c, COUNT(c), out);
            static const char *const tail[] = {"-map", "0:v:0", "-fps_mode", "passthrough", "-f", "framecrc"};
            arg_list(c, COUNT(c), tail, COUNT(tail));
            cmd_arg(c, COUNT(c), list.s);
            T(proc_run(ffmpeg.s, c, 60000, 0, 0) == 0);
            i32 frames = 0;
            char line[512];
            FILE *f = _wfopen(list.s, L"rb");
            while (f && fgets(line, sizeof line, f))
                if (line[0] != '#') frames++;
            if (f) fclose(f);
            DeleteFileW(list.s);
            if (frames != 762)
                printf("exact save%s: %d frames, the ends %d and %d\n", sv.smart ? " (smart cut)" : "", frames,
                       w->smart_frames[0], w->smart_frames[1]);
            T(frames == 762);
        }
        for (i32 i = 0; !sv.exact && i < w->buf.seg_count; i++) {
            const VideoSeg &v = w->buf.segs[i];
            if (v.end_us <= w->req.from_us || v.start_us >= w->req.to_us) continue;
            if (clip_start < 0) clip_start = v.start_us - t0;
            clip_end = v.end_us - t0;
        }
        i32 n = 0;
        f32 *got = decode(out, false, &n);
        i64 len = (clip_end - clip_start) * 48000 / 1000000;
        T(got && n >= len - 2048 && n <= len + 2048);
        // Every 0.5 s, across the joins too: the sound found where it was recorded, to the sample
        i64 lead = clip_start * 48000 / 1000000;
        i32 off_lags = 0, weak = 0;
        const i32 W = 2400, R = 480;
        for (i32 at = R; got && at + W + R < n && lead + at + W + R < src_n; at += 24000) {
            f64 best = -1;
            i32 lag = 0;
            for (i32 d = -R; d <= R; d++) {
                f64 xy = 0, xx = 0, yy = 0;
                const f32 *x = got + at, *y = src + lead + at + d;
                for (i32 k = 0; k < W; k++) xy += x[k] * y[k], xx += x[k] * x[k], yy += y[k] * y[k];
                f64 r = xy / sqrt(xx * yy + 1e-12);
                if (r > best) best = r, lag = d;
            }
            if (lag < -1 || lag > 1) off_lags++;
            if (best < 0.6) weak++;
        }
        T(off_lags == 0 && weak == 0);
        free(got);
    }
    // A Share's copy of the buffer itself (save_range_copy): cut on the frame, the picture at the height asked for,
    // the Mix alone, in its folder under its stem, under the size it must fit
    {
        memset(w, 0, sizeof *w);
        w->req.audio = CLIP_AUDIO_DEFAULT;
        w->cfg.buffer_dir = root;
        w->cfg.work_dir = path_join(root, L"work");
        str_set(w->cfg.codec, "h264");
        w->cfg.vendor = VENDOR_CPU;
        w->req.id = 78;
        w->req.kind = SAVE_SHARE;
        w->req.from_us = t0 + 5300000;
        w->req.to_us = t0 + 30700000;
        w->req.exact = true;
        w->req.edit.out_dir = path_join(root, L"share");
        str_set(w->req.edit.stem, "copy");
        w->req.edit.edit.height = 32;
        w->req.edit.aim_bytes = 800000;
        w->req.edit.limit_bytes = 1000000;
        char out[1024];
        T(save_run(w, out, sizeof out) == SAVE_EV_DONE);
        Path made = path_join(w->req.edit.out_dir, L"copy.mp4");
        static MediaProbe p;
        char err[256];
        T(media_probe(made, &p, err, sizeof err) && p.stream_count == 2);
        const MediaStreamInfo &v = p.streams[0], &a = p.streams[1];
        T(v.type == 'v' && !strcmp(v.codec, "h264") && v.width == 32 && v.height == 32);
        T(a.type == 'a' && !strcmp(a.codec, "aac") && a.channels == 2 && !strcmp(a.title, "Mix"));
        T(fabs(p.duration - 25.4) < 0.1);
        T(strstr(w->graph, "[loud]") && strstr(w->graph, SHARE_FADE_IN)); // the sound starts with its short fade in
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        T(GetFileAttributesExW(made.s, GetFileExInfoStandard, &fa) && fa.nFileSizeLow > 0 &&
          fa.nFileSizeLow <= 1000000 * 0.97);
        // A small copy's preview from the footage (save_social_range): the stretch, then the end card
        w->req.id = 79;
        w->req.kind = SAVE_LINK;
        w->req.to_us = t0 + 15300000;
        w->req.edit.end_card = END_CARD_S;
        str_set(w->req.edit.stem, "social");
        T(save_run(w, out, sizeof out) == SAVE_EV_DONE);
        made = path_join(w->req.edit.out_dir, L"social.mp4");
        T(media_probe(made, &p, err, sizeof err) && p.stream_count == 2 && p.streams[0].width == 32);
        T(fabs(p.duration - (10 + END_CARD_S)) < 0.15);
        // A copy that may be as big as the footage, at its own size: its video as recorded, smart cut on the frame
        w->req.id = 80;
        w->req.kind = SAVE_SHARE;
        w->req.to_us = t0 + 30700000;
        w->req.edit.end_card = 0;
        w->req.edit.edit.height = 0;
        w->req.edit.aim_bytes = 50000000;
        w->req.edit.limit_bytes = 0;
        str_set(w->req.edit.stem, "as-is");
        str_set(w->cfg.rec_encoder, "libx264");
        str_set(w->cfg.rec_opts, "g=30 bf=0");
        w->cfg.rec_vendor = VENDOR_CPU;
        T(save_run(w, out, sizeof out) == SAVE_EV_DONE);
        T(w->smart_ends == 2);
        made = path_join(w->req.edit.out_dir, L"as-is.mp4");
        T(media_probe(made, &p, err, sizeof err) && p.stream_count == 2);
        T(!strcmp(p.streams[0].codec, "h264") && p.streams[0].width == 64 && p.streams[0].height == 64);
        T(!strcmp(p.streams[1].title, "Mix") && fabs(p.duration - 25.4) < 0.1);
        // A recorder whose stream isn't the footage's: the copy is encoded whole
        w->req.id = 81;
        str_set(w->req.edit.stem, "whole");
        str_set(w->cfg.rec_opts, "g=30 bf=0 profile=baseline");
        T(save_run(w, out, sizeof out) == SAVE_EV_DONE);
        T(w->smart_ends == 0);
        made = path_join(w->req.edit.out_dir, L"whole.mp4");
        T(media_probe(made, &p, err, sizeof err) && p.streams[0].width == 64 && fabs(p.duration - 25.4) < 0.1);
    }
    free(src);
    T(remove_tree(root));
}

// media.cpp: a job makes a short clip from generated picture and sound (copy-free: both encoded through the graph),
// a probe reads it back, a frame comes out of its middle, a second job copies its video beside a re-encoded sound
// track, and a cancelled job and a broken graph both leave no file.
static bool media_test_stop(void *) { return true; }

// The colour strip's colour as drawn (g_tl_look's defaults): a small vivid part beats a larger grey one, the most
// saturated of the leading colours wins, and plain grey stays grey (lifted)
static void test_look(const u8 *px, i32 n, u8 bgr[3])
{
    u8 prom[3], avg[3];
    media_colours(px, n, prom, avg);
    f32 p[3], a[3], o[3];
    for (i32 k = 0; k < 3; k++) p[k] = prom[k], a[k] = avg[k];
    media_col_look(p, a, g_tl_look.prominent, g_tl_look.sat_lift, g_tl_look.dark_lift, o);
    for (i32 k = 0; k < 3; k++) bgr[k] = (u8)(o[k] + 0.5f);
}

TEST(test_media_colours)
{
    static u8 px[100 * 4];
    for (i32 i = 0; i < 100; i++) {
        u8 *c = px + i * 4;
        bool red = i < 30; // 30 vivid red pixels, 70 mid grey
        c[0] = red ? 20 : 128, c[1] = red ? 30 : 128, c[2] = red ? 220 : 128, c[3] = 255;
    }
    u8 bgr[3];
    test_look(px, 100, bgr);
    T(bgr[2] > bgr[1] + 60 && bgr[2] > bgr[0] + 60); // red leads, mixed with the grey
    for (i32 i = 0; i < 100; i++) px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = 128;
    test_look(px, 100, bgr);
    T(bgr[0] == bgr[1] && bgr[1] == bgr[2] && bgr[0] > 128);
    // 60 dull blue against 40 vivid green: the green, the more saturated of the two leading colours
    for (i32 i = 0; i < 100; i++) {
        u8 *c = px + i * 4;
        bool green = i < 40;
        c[0] = green ? 30 : 140, c[1] = green ? 200 : 110, c[2] = green ? 40 : 100, c[3] = 255;
    }
    test_look(px, 100, bgr);
    T(bgr[1] > bgr[0] && bgr[1] > bgr[2]);
    // The average stays the plain average, and the mix follows the prominent share
    u8 prom[3], avg[3];
    media_colours(px, 100, prom, avg);
    T(avg[1] == (u8)((40 * 200 + 60 * 110) / 100.0 + 0.5) && prom[1] > avg[1]);
    f32 p[3] = {prom[0], prom[1], prom[2]}, a[3] = {avg[0], avg[1], avg[2]}, o[3];
    media_col_look(p, a, 0, 1, 0, o);
    T(fabsf(o[1] - a[1]) < 1);
}

// Whether every video frame of `file` lasts the same: its packets' times, in order, one step apart, and each packet
// that step long. The step in seconds goes to `*step`.
static bool frames_even(const Path &file, f64 *step)
{
    char u8[MAX_PATH * 3];
    wide_to_utf8(file.s, u8, sizeof u8);
    AVFormatContext *f = 0;
    if (avformat_open_input(&f, u8, 0, 0) < 0) return false;
    bool ok = avformat_find_stream_info(f, 0) >= 0;
    i32 vs = ok ? av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0) : -1;
    static i64 pts[4096];
    i32 n = 0;
    i64 dur = -1;
    AVPacket *p = av_packet_alloc();
    while (vs >= 0 && p && av_read_frame(f, p) >= 0) {
        if (p->stream_index == vs && n < (i32)COUNT(pts)) {
            pts[n++] = p->pts;
            if (dur < 0) dur = p->duration;
            ok &= p->duration == dur;
        }
        av_packet_unref(p);
    }
    av_packet_free(&p);
    ok &= vs >= 0 && n > 10 && dur > 0;
    for (i32 i = 1; i < n; i++) // in time order: the packets come in decode order
        for (i32 k = i; k > 0 && pts[k - 1] > pts[k]; k--) {
            i64 t = pts[k];
            pts[k] = pts[k - 1], pts[k - 1] = t;
        }
    for (i32 i = 1; ok && i < n; i++) ok &= pts[i] - pts[i - 1] == dur;
    *step = vs >= 0 && dur > 0 ? dur * av_q2d(f->streams[vs]->time_base) : 0;
    avformat_close_input(&f);
    return ok;
}

// Frames last the same at every frame rate the recorder offers: footage recorded at 1/fps into a Matroska segment
// (which keeps milliseconds), then copied into an MP4 as a save does (MediaOut.fps), or encoded again as an edit is
// (its graph's microseconds), comes out one frame a step
TEST(test_frame_grid)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-frames-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, root.s, 0);
    Path seg = path_join(root, L"v_00000.mkv"), copy = path_join(root, L"copy.mp4");
    Path edit = path_join(root, L"edit.mp4");
    static const i32 rates[] = {30, 60, 120, 144, 165};
    static MediaJob j;
    for (i32 fps : rates) {
        wchar_t src[96];
        swprintf(src, COUNT(src), L"testsrc2=size=64x64:rate=%d:duration=1", fps);
        media_job_reset(&j);
        str_set(media_add_input(&j, Path{}, false)->format, "lavfi");
        wcscpy_s(j.in[0].path.s, MAX_PATH, src);
        j.graph = "[0:v]format=yuv420p[v]";
        MediaOut *o = media_add_output(&j, "v", false);
        str_set(o->encoder, "libx264");
        str_set(o->opts, "preset=ultrafast bf=0");
        j.out_path = seg;
        str_set(j.out_format, "matroska");
        j.total_us = 1000000;
        T(media_run(&j) == 0);

        // A save: the segment copied, put on its frames
        media_job_reset(&j);
        media_add_input(&j, seg, false);
        o = media_add_output(&j, "0:v", true);
        o->fps = fps;
        j.out_path = copy;
        str_set(j.out_format, "mp4");
        j.total_us = 1000000;
        T(media_run(&j) == 0);
        f64 step = 0;
        bool even = frames_even(copy, &step);
        T(even && fabs(step - 1.0 / fps) < 1e-9);
        if (!even) log_line("test_frame_grid: the copy at %d fps isn't even (step %.6f)", fps, step);

        // An edit whose graph keeps the rate (an Advanced edit's fps filter), encoded again from the graph's
        // microseconds with that rate given
        media_job_reset(&j);
        media_add_input(&j, seg, false);
        char graph[96];
        snprintf(graph, sizeof graph, "[0:v]format=yuv420p,fps=%d,settb=AVTB[v]", fps);
        j.graph = graph;
        o = media_add_output(&j, "v", false);
        str_set(o->encoder, "libx264");
        str_set(o->opts, "preset=ultrafast");
        o->fps = fps;
        j.out_path = edit;
        str_set(j.out_format, "mp4");
        j.total_us = 1000000;
        T(media_run(&j) == 0);
        even = frames_even(edit, &step);
        T(even && fabs(step - 1.0 / fps) < 1e-9);
        if (!even) log_line("test_frame_grid: the edit at %d fps isn't even (step %.6f)", fps, step);
    }

    // With no rate given, footage faster than its stream says (half at 60 fps, then half at 120, as a Share's copy
    // across a change of setting has it) keeps each frame's time: the picture lasts as long as the sound would, 2 s,
    // not drifting later frame by frame
    Path mixed = path_join(root, L"mixed.mkv"), share = path_join(root, L"share.mp4");
    media_job_reset(&j);
    str_set(media_add_input(&j, Path{L"testsrc2=size=64x64:rate=60:duration=1"}, false)->format, "lavfi");
    str_set(media_add_input(&j, Path{L"testsrc2=size=64x64:rate=120:duration=1"}, false)->format, "lavfi");
    j.graph = "[0:v][1:v]concat=n=2:v=1,format=yuv420p[v]";
    MediaOut *mo = media_add_output(&j, "v", false);
    str_set(mo->encoder, "libx264");
    str_set(mo->opts, "preset=ultrafast bf=0");
    j.out_path = mixed;
    str_set(j.out_format, "matroska");
    j.total_us = 2000000;
    T(media_run(&j) == 0);
    media_job_reset(&j);
    media_add_input(&j, mixed, false);
    j.graph = "[0:v]format=yuv420p[v]";
    mo = media_add_output(&j, "v", false);
    str_set(mo->encoder, "libx264");
    str_set(mo->opts, "preset=ultrafast bf=0");
    j.out_path = share;
    str_set(j.out_format, "mp4");
    j.total_us = 2000000;
    T(media_run(&j) == 0);
    static MediaProbe mp;
    char perr[256];
    T(media_probe(share, &mp, perr, sizeof perr) && mp.duration > 1.95 && mp.duration < 2.05);
    DeleteFileW(mixed.s);
    DeleteFileW(share.s);
    DeleteFileW(seg.s);
    DeleteFileW(copy.s);
    DeleteFileW(edit.s);
    RemoveDirectoryW(root.s);
}

TEST(test_media)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-media-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, root.s, 0);
    Path clip = path_join(root, L"clip.mp4"), copy = path_join(root, L"copy.mp4");
    static MediaJob j;
    media_job_reset(&j);
    MediaIn *in = media_add_input(&j, Path{L"testsrc2=size=160x90:rate=30:duration=3"}, false);
    str_set(in->format, "lavfi");
    in = media_add_input(&j, Path{L"sine=frequency=440:sample_rate=44100:duration=3"}, false);
    str_set(in->format, "lavfi");
    j.graph = "[0:v]format=yuv420p[v];[1:a]aformat=channel_layouts=stereo[a]";
    MediaOut *o = media_add_output(&j, "v", false);
    str_set(o->encoder, "libx264");
    str_set(o->opts, "preset=ultrafast g=30");
    o->is_default = true;
    o = media_add_output(&j, "a", false);
    str_set(o->encoder, "aac");
    str_set(o->opts, "b=128k");
    o->rate = 48000;
    str_set(o->title, "Mix");
    media_meta(&j, "genre", "Test Game");
    j.out_path = clip;
    str_set(j.out_format, "mp4");
    j.faststart = true;
    j.total_us = 3000000;
    T(media_run(&j) == 0);

    static MediaProbe p;
    char err[256];
    T(media_probe(clip, &p, err, sizeof err));
    T(p.duration > 2.9 && p.duration < 3.2 && p.stream_count == 2 && !strcmp(p.genre, "Test Game"));
    T(p.streams[0].type == 'v' && !strcmp(p.streams[0].codec, "h264") && p.streams[0].width == 160 &&
      p.streams[0].height == 90 && fabs(p.streams[0].fps - 30) < 0.01);
    T(p.streams[1].type == 'a' && !strcmp(p.streams[1].codec, "aac") && p.streams[1].rate == 48000 &&
      p.streams[1].channels == 2 && !strcmp(p.streams[1].title, "Mix"));
    T(!media_probe(path_join(root, L"none.mp4"), &p, err, sizeof err) && err[0]);

    // A frame from the middle, fitted to half size: the one showing then; past the end, the last one
    static ScrubState ss;
    ScrubAsk sa = {};
    ScrubAnswer ans;
    sa.file = clip;
    sa.at = 1.5;
    sa.max_w = sa.max_h = 80;
    const ScrubShot *shot = scrub_frame(&ss, sa, &ans);
    T(shot && ans.ok && ans.w == 80 && ans.h == 45 && ans.t <= 1.5 + 0.001 && ans.t > 1.5 - 1.0 / 30);
    u32 sum = 0;
    for (i32 k = 0; shot && k < shot->w * shot->h * 4; k++) sum += shot->px[k];
    T(sum > 0);
    sa.at = 60;
    sa.max_w = sa.max_h = 0;
    shot = scrub_frame(&ss, sa, &ans);
    T(shot && ans.w == 160 && ans.h == 90 && ans.t > 2.9);
    sa.file = path_join(root, L"none.mp4");
    T(!scrub_frame(&ss, sa, &ans) && !ans.ok && ans.err[0]);

    // The frames before a time, for stepping back: the last is the one at it, as scrub_frame gives it, one frame
    // apart, the oldest first however the ring turned; near the start, from the first frame
    MediaFrames fs;
    T(media_frames(clip, 1.5, 80, 80, 10, &fs, err, sizeof err) && fs.n == 10 && fs.w == 80 && fs.h == 45);
    f64 last = fs.n ? media_frames_t(fs, fs.n - 1) : -1;
    T(last <= 1.5 + 0.001 && last > 1.5 - 1.0 / 30);
    bool spaced = true;
    for (i32 k = 1; k < fs.n; k++) spaced &= fabs(media_frames_t(fs, k) - media_frames_t(fs, k - 1) - 1.0 / 30) < 0.002;
    T(spaced);
    media_frames_free(&fs);

    // Scrubbing on (decoded on from where it was), back (a seek), to a frame kept on the way, and between two
    // files: each the frame media_frames gives as the one at that time
    sa.max_w = sa.max_h = 80;
    const f64 scrub_ts[] = {0.4, 0.5, 1.2, 2.9, 1.0, 0.6, 0.0, 1.21};
    bool all_same = true;
    for (f64 at : scrub_ts) {
        sa.file = clip;
        sa.at = at;
        shot = scrub_frame(&ss, sa, &ans);
        bool same = shot && media_frames(clip, at, 80, 80, 1, &fs, err, sizeof err) && fs.n == 1 &&
                    fabs(media_frames_t(fs, 0) - ans.t) < 0.001 && fs.w == shot->w && fs.h == shot->h;
        i64 diff = 0; // the two scale differently (bilinear, bicubic): about 2 a channel
        for (i32 k = 0; same && k < shot->w * shot->h * 4; k++) diff += abs(shot->px[k] - media_frames_at(fs, 0)[k]);
        same = same && diff < (i64)shot->w * shot->h * 4 * 4;
        if (!same) printf("  scrub_frame at %.2f gave %.3f\n", at, ans.t);
        all_same &= same;
        media_frames_free(&fs);
    }
    T(all_same);
    // A picture kept nearby will do when asked so: one before the frame at 1.29 (1.267), none decoded
    sa.at = 1.29;
    sa.near_s = 0.1f;
    T(scrub_frame(&ss, sa, &ans) && ans.t > 1.19 && ans.t < 1.25);
    scrub_free(&ss);
    T(media_frames(clip, 0.1, 0, 0, 10, &fs, err, sizeof err) && fs.n == 4 && media_frames_t(fs, 0) == 0 &&
      fs.w == 160);
    media_frames_free(&fs);
    T(!media_frames(path_join(root, L"none.mp4"), 1, 0, 0, 10, &fs, err, sizeof err) && !fs.n && err[0]);

    // The video copied, the sound re-encoded from the same file, side by side, 1.5 s from 1 s on
    media_job_reset(&j);
    in = media_add_input(&j, clip, false);
    in->seek_us = 1000000;
    in->duration_us = 1500000;
    j.graph = "[0:a]volume=0.5[a]";
    media_add_output(&j, "0:v", true);
    o = media_add_output(&j, "a", false);
    str_set(o->encoder, "aac");
    j.out_path = copy;
    str_set(j.out_format, "mp4");
    T(media_run(&j) == 0);
    T(media_probe(copy, &p, err, sizeof err) && p.stream_count == 2 && p.duration > 1.4 && p.duration < 1.7);

    // Stopped at once: no file. A graph that reads nothing there is: an error, and no file.
    DeleteFileW(copy.s);
    j.cancelled = media_test_stop;
    T(media_run(&j) == -2 && GetFileAttributesW(copy.s) == INVALID_FILE_ATTRIBUTES);
    j.cancelled = 0;
    j.graph = "[3:a]volume=0.5[a]";
    T(media_run(&j) == -1 && strstr(j.error, "[3:a]") && GetFileAttributesW(copy.s) == INVALID_FILE_ATTRIBUTES);

    // Sound from Matroska, which counts in milliseconds, re-encoded: it keeps its length
    Path mka = path_join(root, L"sound.mka"), aac = path_join(root, L"sound.mp4");
    media_job_reset(&j);
    in = media_add_input(&j, Path{L"sine=frequency=440:sample_rate=48000:duration=3"}, false);
    str_set(in->format, "lavfi");
    j.graph = "[0:a]aformat=channel_layouts=stereo[a]";
    o = media_add_output(&j, "a", false);
    str_set(o->encoder, "aac");
    o->rate = 48000;
    j.out_path = mka;
    str_set(j.out_format, "matroska");
    T(media_run(&j) == 0);
    media_job_reset(&j);
    media_add_input(&j, mka, false);
    j.graph = "[0:a]volume=0.5[a]";
    o = media_add_output(&j, "a", false);
    str_set(o->encoder, "aac");
    o->rate = 48000;
    j.out_path = aac;
    str_set(j.out_format, "mp4");
    T(media_run(&j) == 0);
    T(media_probe(aac, &p, err, sizeof err) && p.stream_count == 1 && p.duration > 2.9 && p.duration < 3.2);
    DeleteFileW(mka.s);
    DeleteFileW(aac.s);

    DeleteFileW(clip.s);
    T(RemoveDirectoryW(root.s));
}

// The times of a file's video keyframes, in seconds (at most `cap`); how many, or -1 if it can't be read
static i32 test_keyframes(const Path &file, f64 *out, i32 cap)
{
    char path[MAX_PATH * 3];
    wide_to_utf8(file.s, path, sizeof path);
    AVFormatContext *f = 0;
    if (avformat_open_input(&f, path, 0, 0) < 0) return -1;
    i32 v = av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0), n = 0;
    AVPacket *pkt = av_packet_alloc();
    while (v >= 0 && av_read_frame(f, pkt) >= 0) {
        i64 ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        if (pkt->stream_index == v && (pkt->flags & AV_PKT_FLAG_KEY) && ts != AV_NOPTS_VALUE && n < cap)
            out[n++] = ts * av_q2d(f->streams[v]->time_base);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    avformat_close_input(&f);
    return v >= 0 ? n : -1;
}

// Rekodr's re-encodes (edit_encoder) have a keyframe every SEGMENT_SECS, from the picture's frame rate; an output
// with no key_secs keeps the encoder's own interval (x264's 250 frames: one keyframe in 7 s at 30 fps).
TEST(test_edit_encoder_keys)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-keys-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, root.s, 0);
    Path clip = path_join(root, L"keys.mp4");
    static MediaJob j;
    for (i32 pass = 0; pass < 2; pass++) {
        media_job_reset(&j);
        MediaIn *in = media_add_input(&j, Path{L"testsrc2=size=160x90:rate=30:duration=7"}, false);
        str_set(in->format, "lavfi");
        j.graph = "[0:v]format=yuv420p[v]";
        MediaOut *o = media_add_output(&j, "v", false);
        edit_encoder(o, VENDOR_CPU, 0);
        T(!strcmp(o->encoder, "libx264") && o->key_secs == SEGMENT_SECS);
        if (pass) o->key_secs = 0;
        j.out_path = clip;
        str_set(j.out_format, "mp4");
        j.total_us = 7000000;
        T(media_run(&j) == 0);
        f64 keys[16];
        i32 n = test_keyframes(clip, keys, COUNT(keys));
        if (pass) {
            T(n == 1);
        } else {
            T(n == 4);
            for (i32 k = 0; k < n && k < 4; k++) T(fabs(keys[k] - k * SEGMENT_SECS) < 0.02);
        }
        DeleteFileW(clip.s);
    }
    T(RemoveDirectoryW(root.s));
}

// media.cpp in an export worker: a job makes a clip with its progress, a probe and a frame read it back, a piped job
// gives its raw frames on the pipe, and a cancelled job and a broken graph both leave no file.
static i32 g_export_progress;
static void export_test_progress(void *, i64 out_us, f64) { if (out_us > 0) g_export_progress++; }

// Keep, Share and Link through edit_run, each made in an export worker: a copy, cuts, a sized share, a link with
// its end card.
TEST(test_edit_run)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-edit-run-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, root.s, 0);
    Path src = path_join(root, L"clip.mp4"), meta = path_join(root, L"chapters.txt");
    FILE *mf = _wfopen(meta.s, L"wb");
    fputs(";FFMETADATA1\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=2000\ntitle=Start\n"
          "[CHAPTER]\nTIMEBASE=1/1000\nSTART=2000\nEND=4000\ntitle=Kill\n", mf);
    fclose(mf);
    // A Rekodr clip: picture, webcam, Mix and two tracks, chapters and the clip's tags
    static MediaJob j;
    media_job_reset(&j);
    str_set(media_add_input(&j, Path{L"testsrc2=size=320x180:rate=30:duration=4"}, false)->format, "lavfi");
    str_set(media_add_input(&j, Path{L"sine=frequency=440:sample_rate=48000:duration=4"}, false)->format, "lavfi");
    str_set(media_add_input(&j, meta, false)->format, "ffmetadata");
    j.chapters_from = 2;
    j.graph = "[0:v]format=yuv420p,split[v][c0];[c0]scale=64:36[cam];"
              "[1:a]aformat=channel_layouts=stereo,asplit=3[a0][a1][a2]";
    const char *outs[] = {"v", "cam", "a0", "a1", "a2"}, *titles[] = {"", CAM_STREAM_TITLE, "Mix", "Game", "Mic"};
    for (i32 i = 0; i < 5; i++) {
        MediaOut *o = media_add_output(&j, outs[i], false);
        str_set(o->encoder, i < 2 ? "libx264" : "aac");
        str_set(o->opts, i < 2 ? "preset=ultrafast g=30" : "b=96k");
        str_set(o->title, titles[i]);
        o->is_default = i == 0 || i == 2;
    }
    media_meta(&j, "genre", "Test Game");
    media_meta(&j, "comment", "rekodr; games=test.exe");
    j.out_path = src;
    str_set(j.out_format, "mp4");
    T(export_media(&j, 0) == 0);

    SaveWork *w = &g_save_work;
    w->cfg = {};
    w->cfg.work_dir = root;
    w->cfg.save_dir = path_join(root, L"none");
    w->cfg.vendor = VENDOR_CPU;
    static SaveRequest req;
    req = {};
    req.id = 900;
    EditJob &e = req.edit;
    e.src = src;
    e.out_dir = path_join(root, L"out");
    char tagged[256];
    T(lib_probe(src, &e.info, tagged, sizeof tagged) && e.info.track_count == 3 && e.info.cam_w == 64);
    static MediaProbe p;
    char err[512], out[512];

    // Keep as it is: copied, webcam, tracks, chapters and tags and all
    req.kind = SAVE_KEEP;
    str_set(e.stem, "keep");
    w->req = req;
    T(edit_run(w, out, sizeof out) == SAVE_EV_DONE);
    Path made = path_join(e.out_dir, L"keep.mp4");
    T(export_probe(made, &p, err, sizeof err) && p.stream_count >= 5 && p.duration > 3.9 && p.duration < 4.2);
    T(!strcmp(p.streams[1].title, CAM_STREAM_TITLE) && !strcmp(p.streams[2].title, "Mix") &&
      !strcmp(p.streams[4].title, "Mic") && !strcmp(p.genre, "Test Game") && p.chapter_count == 2);

    // Kept at a lower height: re-encoded smaller in its shape, the webcam, tracks and chapters kept
    e.edit.height = 90;
    str_set(e.stem, "lower");
    w->req = req;
    T(edit_run(w, out, sizeof out) == SAVE_EV_DONE);
    made = path_join(e.out_dir, L"lower.mp4");
    T(export_probe(made, &p, err, sizeof err) && p.streams[0].type == 'v' && p.streams[0].width == 160 &&
      p.streams[0].height == 90 && p.duration > 3.9 && p.duration < 4.2);
    T(p.stream_count >= 5 && !strcmp(p.streams[1].title, CAM_STREAM_TITLE) && p.streams[1].width == 64 &&
      !strcmp(p.streams[2].title, "Mix") && p.chapter_count == 2);
    e.edit.height = 0;

    // Keep with two pieces: re-encoded on the CPU, the webcam and every track cut and joined, the Kill chapter moved
    // up with its piece
    e.edit.pieces[0] = {0.5, 1.5, 0, 0};
    e.edit.pieces[1] = {1.8, 2.8, 0, 0};
    e.edit.piece_count = 2;
    str_set(e.stem, "cuts");
    w->req = req;
    T(edit_run(w, out, sizeof out) == SAVE_EV_DONE);
    made = path_join(e.out_dir, L"cuts.mp4");
    T(export_probe(made, &p, err, sizeof err) && p.streams[0].type == 'v' && p.duration > 1.9 && p.duration < 2.2);
    T(p.stream_count >= 5 && !strcmp(p.streams[1].title, CAM_STREAM_TITLE) && !strcmp(p.streams[2].title, "Mix") &&
      !strcmp(p.streams[4].title, "Mic") && p.chapter_count == 2 && fabs(p.chapters[1].start - 1.2) < 0.05);

    // A clip cut from a saved session (a source in the save folder): it gets the source's layers that play in it,
    // moved with the pieces, and is filed under the game the Library has now
    w->cfg.save_dir = root;
    const i64 T0 = 1000000000000ll, S = 1000000;
    static LayerSet ls;
    ls = {};
    ls.count = 1;
    str_set(ls.layers[0].name, "test heart");
    str_set(ls.layers[0].label, "Heart");
    ls.layers[0].kind = LAYER_VALUE;
    const i64 at[] = {3, 6, 10, 16, 20, 25, 35}; // tenths of a second into the source
    for (i32 i = 0; i < COUNT(at); i++) {
        LayerSample s = {};
        s.t_us = T0 + at[i] * S / 10, s.value = 80 + i;
        layer_insert(&ls.layers[0], s);
    }
    Piece whole = {T0, T0 + 4 * S, 0};
    T(layers_write(layers_clip_path(root, L"clip"), ls, &whole, 1));
    layer_set_free(&ls);
    char game_was[sizeof e.info.game];
    str_set(game_was, e.info.game);
    str_set(e.info.game, "Changed Game");
    str_set(e.stem, "carry");
    w->req = req;
    T(edit_run(w, out, sizeof out) == SAVE_EV_DONE);
    made = path_join(e.out_dir, L"carry.mp4");
    T(export_probe(made, &p, err, sizeof err) && !strcmp(p.genre, "Changed Game") &&
      !strcmp(p.streams[1].title, CAM_STREAM_TITLE));
    // 0.3 s is the value at the start; 1.6 s, between the pieces, waits for the second; 3.5 s is past the end
    T(layers_read(layers_clip_path(root, L"carry"), &ls) && ls.count == 1 && ls.layers[0].count == 6);
    const i64 want[] = {0, S / 10, S / 2, S, S * 12 / 10, S * 17 / 10};
    for (i32 i = 0; i < ls.layers[0].count && i < COUNT(want); i++)
        T(llabs(ls.layers[0].s[i].t_us - want[i]) < 1000 && ls.layers[0].s[i].value == 80 + i);
    layer_set_free(&ls);
    // A source outside the save folder has no layers to give
    w->cfg.save_dir = path_join(root, L"none");
    str_set(e.stem, "elsewhere");
    w->req = req;
    T(edit_run(w, out, sizeof out) == SAVE_EV_DONE);
    T(GetFileAttributesW(layers_clip_path(root, L"elsewhere").s) == INVALID_FILE_ATTRIBUTES);
    DeleteFileW(layers_clip_path(root, L"clip").s);
    DeleteFileW(layers_clip_path(root, L"carry").s);
    RemoveDirectoryW(save_data_dir(root).s);
    str_set(e.info.game, game_was);

    // Share at a size: one sound stream, the mix made evenly loud
    e.edit.piece_count = 0;
    req.kind = SAVE_SHARE;
    e.aim_bytes = 400000;
    e.limit_bytes = 500000;
    str_set(e.stem, "share");
    w->req = req;
    T(edit_run(w, out, sizeof out) == SAVE_EV_DONE);
    made = path_join(e.out_dir, L"share.mp4");
    i64 size = 0;
    free(read_file(made.s, &size));
    T(export_probe(made, &p, err, sizeof err) && p.streams[1].type == 'a' && size > 0 && size <= 500000);
    T(p.stream_count == 2 || (p.stream_count == 3 && p.streams[2].type == 'd'));

    // A link made smaller, with its end card
    req.kind = SAVE_LINK;
    e.aim_bytes = e.limit_bytes = 0;
    e.max_h = 90;
    e.end_card = 1;
    str_set(e.stem, "link");
    w->req = req;
    T(edit_run(w, out, sizeof out) == SAVE_EV_DONE);
    made = path_join(e.out_dir, L"link.mp4");
    T(export_probe(made, &p, err, sizeof err) && p.streams[0].height == 90 && p.duration > 4.9 && p.duration < 5.3);

    const wchar_t *names[] = {L"keep.mp4",  L"lower.mp4", L"cuts.mp4", L"carry.mp4",
                             L"elsewhere.mp4", L"share.mp4", L"link.mp4"};
    for (const wchar_t *n : names) DeleteFileW(path_join(e.out_dir, n).s);
    RemoveDirectoryW(e.out_dir.s);
    DeleteFileW(src.s);
    DeleteFileW(meta.s);
    RemoveDirectoryW(root.s);
}

TEST(test_export_media)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-export-media-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, root.s, 0);
    Path clip = path_join(root, L"clip.mp4"), meta = path_join(root, L"chapters.txt");
    FILE *mf = _wfopen(meta.s, L"wb");
    fputs(";FFMETADATA1\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=1500\ntitle=Start\n"
          "[CHAPTER]\nTIMEBASE=1/1000\nSTART=1500\nEND=3000\ntitle=Kill\n", mf);
    fclose(mf);
    static MediaJob j;
    media_job_reset(&j);
    MediaIn *in = media_add_input(&j, Path{L"testsrc2=size=160x90:rate=30:duration=3"}, false);
    str_set(in->format, "lavfi");
    in = media_add_input(&j, Path{L"sine=frequency=440:sample_rate=44100:duration=3"}, false);
    str_set(in->format, "lavfi");
    in = media_add_input(&j, meta, false);
    str_set(in->format, "ffmetadata");
    j.chapters_from = 2;
    j.graph = "[0:v]format=yuv420p[v];[1:a]aformat=channel_layouts=stereo[a]";
    MediaOut *o = media_add_output(&j, "v", false);
    str_set(o->encoder, "libx264");
    str_set(o->opts, "preset=ultrafast g=30");
    o = media_add_output(&j, "a", false);
    str_set(o->encoder, "aac");
    j.out_path = clip;
    str_set(j.out_format, "mp4");
    j.total_us = 3000000;
    j.progress = export_test_progress;
    g_export_progress = 0;
    T(export_media(&j, EXPORT_QUEUE) == 0 && g_export_progress > 0 && j.ran_ms > 0);

    static MediaProbe p;
    char err[256];
    T(export_probe(clip, &p, err, sizeof err) && p.streams[1].type == 'a' && p.duration > 2.9 && p.duration < 3.2 &&
      p.streams[0].width == 160);
    T(p.chapter_count == 2 && p.chapters[0].start == 0 && !strcmp(p.chapters[0].title, "Start") &&
      fabs(p.chapters[1].start - 1.5) < 0.01 && !strcmp(p.chapters[1].title, "Kill"));
    T(!export_probe(path_join(root, L"none.mp4"), &p, err, sizeof err) && err[0]);
    // Frames from one scrub worker: a file it can't read fails that ask only
    static ScrubLink link;
    ScrubAsk sa = {};
    ScrubAnswer ans;
    u8 *px = 0;
    sa.file = clip;
    sa.at = 1.5;
    sa.max_w = sa.max_h = 80;
    T(scrub_ask(&link, sa, &ans, &px) && ans.w == 80 && ans.h == 45 && px);
    free(px);
    DWORD scrub_pid = link.proc.process ? GetProcessId(link.proc.process) : 0;
    sa.file = path_join(root, L"none.mp4");
    T(!scrub_ask(&link, sa, &ans, &px) && !px && ans.err[0]);
    sa.file = clip;
    sa.at = 0.5;
    T(scrub_ask(&link, sa, &ans, &px) && ans.w == 80 && px && scrub_pid &&
      GetProcessId(link.proc.process) == scrub_pid);
    free(px);
    MediaFrames fs, ws;
    T(export_frames(clip, 2.0, 80, 80, 12, &ws, err, sizeof err) && ws.n == 12 && ws.first == 0);
    T(media_frames(clip, 2.0, 80, 80, 12, &fs, err, sizeof err) && fs.n == 12);
    bool same = ws.n == fs.n && ws.w == fs.w && ws.h == fs.h;
    for (i32 k = 0; same && k < ws.n; k++)
        same = ws.t[k] == media_frames_t(fs, k) &&
               !memcmp(media_frames_at(ws, k), media_frames_at(fs, k), (size_t)ws.w * ws.h * 4);
    T(same);
    media_frames_free(&ws);
    media_frames_free(&fs);
    T(!export_frames(path_join(root, L"none.mp4"), 1, 0, 0, 10, &ws, err, sizeof err) && !ws.n && err[0]);

    // A strip from keyframes, as one JPEG; a timeline frame fitted and letterboxed on black
    Path jpg = path_join(root, L"strip.jpg");
    T(export_jpeg(clip, MEDIA_NONE, 0, true, "fps=4/3,scale=40:-2,tile=4x1", 6, 30000, jpg));
    i64 len = 0;
    char *pic = read_file(jpg.s, &len);
    T(pic && len > 2 && (u8)pic[0] == 0xFF && (u8)pic[1] == 0xD8);
    free(pic);
    DeleteFileW(jpg.s);
    T(!export_jpeg(path_join(root, L"none.mp4"), MEDIA_NONE, 0, false, "", 6, 30000, jpg) &&
      GetFileAttributesW(jpg.s) == INVALID_FILE_ATTRIBUTES);
    // A card's picture before its strip is made: one frame from the file, kept as <key>.card.jpg and read from there
    {
        IWICImagingFactory *wic = 0;
        T(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))));
        LibTask lt = {};
        lt.kind = LT_THUMB;
        lt.key = 0x1234;
        lt.duration = 3;
        lt.path = clip;
        lt.poster = 12;
        Path card = lib_cache_file(root, lt.key, L".card.jpg");
        for (i32 pass = 0; pass < 2; pass++) { // made, then read back
            i32 cw = 0, ch = 0;
            u32 *cp = wic ? lib_card_frame(wic, &link, lt, root, &cw, &ch) : 0;
            T(cp && cw == 160 && ch == 90 && !lib_dark(cp, cw, ch, cw) && path_exists(card.s));
            if (cp) HeapFree(GetProcessHeap(), 0, cp);
        }
        lt.path = path_join(root, L"none.mp4");
        lt.key = 0x5678;
        i32 cw = 0, ch = 0;
        T(!(wic && lib_card_frame(wic, &link, lt, root, &cw, &ch)) &&
          !path_exists(lib_cache_file(root, lt.key, L".card.jpg").s));
        DeleteFileW(card.s);
        if (wic) wic->Release();
    }
    TlPreviewReq tr = {};
    tr.file = clip;
    tr.exact = true;
    tr.offset = 1;
    static u8 tpx[TL_FRAME_BYTES];
    T(tl_extract(tr, tpx, &link, false) && ((u32 *)tpx)[0] == 0xff000000 &&
      ((u32 *)tpx)[TL_FRAME_H / 2 * TL_FRAME_W + TL_FRAME_W / 2] != 0xff000000);
    AcquireSRWLockExclusive(&link.lock); // the worker lets go of the clip
    scrub_link_close(&link);
    ReleaseSRWLockExclusive(&link.lock);

    // Sound down the pipe as the waveform reads it: 1 s from 1 s in, padded past the end, two tracks side by side
    media_job_reset(&j);
    in = media_add_input(&j, clip, false);
    in->seek_us = 2500000;
    in->duration_us = 1000000;
    j.graph = "[0:a:0]aformat=channel_layouts=mono,aresample=8000,aformat=sample_fmts=s16:channel_layouts=mono:"
              "sample_rates=8000,asplit[x][y];[x]apad=whole_len=8000,atrim=end_sample=8000[w0];"
              "[y]apad=whole_len=8000,atrim=end_sample=8000[w1];[w0][w1]amerge=inputs=2[w]";
    str_set(media_add_output(&j, "w", false)->encoder, "pcm_s16le");
    j.out_path = Path{L"pipe:1"};
    str_set(j.out_format, "s16le");
    Proc ap;
    T(export_media_start(&j, 0, &ap));
    i64 got = 0;
    char buf[4096];
    for (DWORD r = 0; ReadFile(ap.out, buf, sizeof buf, &r, 0) && r;) got += r;
    T(proc_wait(&ap, 10000) == 0 && got == 8000 * 2 * 2);
    proc_close(&ap);

    // Raw frames down the pipe: 1 s at 10 fps of 16 x 16 BGRA
    media_job_reset(&j);
    in = media_add_input(&j, Path{L"testsrc2=size=160x90:rate=10:duration=1"}, false);
    str_set(in->format, "lavfi");
    j.graph = "[0:v]scale=16:16,format=bgra[v]";
    o = media_add_output(&j, "v", false);
    str_set(o->encoder, "rawvideo");
    j.out_path = Path{L"pipe:1"};
    str_set(j.out_format, "rawvideo");
    Proc pp;
    T(export_media_start(&j, 0, &pp));
    got = 0;
    for (DWORD r = 0; ReadFile(pp.out, buf, sizeof buf, &r, 0) && r;) got += r;
    T(proc_wait(&pp, 10000) == 0 && got == 10 * 16 * 16 * 4);
    proc_close(&pp);

    // Stopped at once: no file. A graph that reads nothing there is: an error, and no file.
    Path copy = path_join(root, L"copy.mp4");
    media_job_reset(&j);
    media_add_input(&j, clip, false);
    j.graph = "[0:a]volume=0.5[a]";
    media_add_output(&j, "0:v", true);
    o = media_add_output(&j, "a", false);
    str_set(o->encoder, "aac");
    j.out_path = copy;
    str_set(j.out_format, "mp4");
    j.cancelled = media_test_stop;
    T(export_media(&j, 0) == -2 && GetFileAttributesW(copy.s) == INVALID_FILE_ATTRIBUTES);
    j.cancelled = 0;
    j.graph = "[3:a]volume=0.5[a]";
    T(export_media(&j, 0) == -1 && strstr(j.error, "[3:a]") && GetFileAttributesW(copy.s) == INVALID_FILE_ATTRIBUTES);
    j.graph = "[0:a]volume=0.5[a]";
    T(export_media(&j, 0) == 0 && export_probe(copy, &p, err, sizeof err) && p.stream_count == 2);

    DeleteFileW(copy.s);
    DeleteFileW(clip.s);
    DeleteFileW(meta.s);
    T(RemoveDirectoryW(root.s));
}

// Timeline scrubbing, measured. The playhead is dragged as the preview pane sees it: each tick, 240 a second so a
// fast screen's rate is reached, asks for the frame at the playhead as the preview pane does (tl_preview_want),
// takes what the preview worker answered (as tl_take_preview does, with no texture) and picks the frame shown
// (tl_frame_pick). The footage is REKODR_SCRUB_DIR when set (a buffer folder: a read-only copy of real footage),
// else generated 1280x720 60 fps segments of 2 s, a keyframe each, as the recorder makes them, with their preview
// copies. Measured from the masters (the decoder pool), then from the preview copies where there are any.

static void scrub_take()
{
    Timeline &tl = g_app.timeline;
    AcquireSRWLockExclusive(&g_tl.lock);
    bool have = g_tl.result_ready, ok = g_tl.result_ok;
    i64 key = g_tl.result_key;
    g_tl.result_ready = false;
    ReleaseSRWLockExclusive(&g_tl.lock);
    if (!have) return;
    if (key == tl.pending_key) tl.pending_key = 0;
    if (ok) tl_frame_store(key, 0);
    else tl.failed_key = key;
}

// An empty cache, nothing asked for and the worker idle
static void scrub_reset()
{
    Timeline &tl = g_app.timeline;
    for (f64 until = scrub_ms() + 10000; tl.pending_key && scrub_ms() < until; Sleep(2)) scrub_take();
    for (i32 i = 0; i < COUNT(tl.frames); i++) tl.frames[i] = {};
    tl.shown_key = tl.pending_key = tl.failed_key = 0;
    tl.drag = TL_DRAG_NONE;
    tl.dragged = false;
}

// How long until the exact frame at `t` shows, the playhead still; -1 when it doesn't within 10 s
static f64 scrub_settle(const BufferIdx &b, const Path &dir, i64 t)
{
    f64 t0 = scrub_ms();
    while (scrub_ms() - t0 < 10000) {
        i64 want = tl_preview_want(b, dir, t);
        scrub_take();
        TimelineFrame *f = tl_frame_pick(want, t, false);
        if (want && f && f->key == want) return scrub_ms() - t0;
        Sleep(1);
    }
    return -1;
}

struct ScrubDrag {
    f64 fps;     // new frames shown a second
    f64 apart_s; // how far the frame shown was from the playhead, on average (seconds of footage)
    f64 exact_ms; // from letting go to the exact frame
    f64 ask_ms;   // the preview thread's asks while dragging, on average: the round trip, and the worker's parts
    ScrubTimes took;
    f64 decoded;
    f64 answers; // a second
};

// A drag from `a` to `z` over `ms`, the playhead moving evenly, asking as the preview pane does (tl_preview_want);
// `keyframes` false asks for exact frames all along
static ScrubDrag scrub_drag(const BufferIdx &b, const Path &dir, i64 a, i64 z, f64 ms, bool keyframes)
{
    Timeline &tl = g_app.timeline;
    scrub_reset();
    tl.drag = TL_DRAG_SEEK;
    tl.dragged = true;
    i64 last = 0;
    i32 changes = 0, ticks = 0;
    g_tl_took = {};
    g_tl_took_n = 0;
    g_tl_ask_ms = 0;
    f64 apart = 0, t0 = scrub_ms();
    for (i32 tick = 0;; tick++) {
        f64 at = t0 + tick * (1000.0 / 240);
        while (scrub_ms() < at) Sleep(1);
        f64 el = scrub_ms() - t0;
        if (el > ms) break;
        i64 t = a + (i64)((f64)(z - a) * el / ms);
        i64 want = keyframes ? tl_preview_want(b, dir, t) : tl_want_frame_in(b, dir, t, true);
        scrub_take();
        TimelineFrame *f = tl_frame_pick(want, t, false);
        if (f && f->key != last) changes++, last = f->key;
        if (f) apart += fabs((f64)(f->key / 2 - t)) / 1e6, ticks++;
    }
    ScrubDrag d = {};
    d.fps = changes / (ms / 1000);
    d.apart_s = ticks ? apart / ticks : -1;
    if (f64 n = g_tl_took_n) {
        d.ask_ms = g_tl_ask_ms / n;
        d.took = {(f32)(g_tl_took.open / n), (f32)(g_tl_took.decode / n), (f32)(g_tl_took.down / n),
                  (f32)(g_tl_took.scale / n), 0};
        d.decoded = g_tl_took.decoded / n;
        d.answers = n / (ms / 1000);
    }
    tl.drag = TL_DRAG_NONE;
    tl.dragged = false;
    d.exact_ms = scrub_settle(b, dir, z);
    return d;
}
// AV1 decodes on the GPU wherever the GPU decodes it (FFmpeg's own av1 decoder), on dav1d elsewhere; it is offered
// to record only on NVENC, and only where the GPU decodes the test encode's frame too. An AV1 master opens for the
// scrub on the GPU and gives D3D11 frames.
TEST(test_av1_gpu_decode)
{
    T(probe_vendor_offered(VENDOR_NVENC, "av1") && !probe_vendor_offered(VENDOR_AMF, "av1") &&
      !probe_vendor_offered(VENDOR_QSV, "av1") && !probe_vendor_offered(VENDOR_CPU, "av1"));
    for (i32 v = 0; v < VENDOR_COUNT; v++) T(probe_vendor_offered(v, "h264") && probe_vendor_offered(v, "hevc"));
    const AVCodec *cpu = media_decoder(AV_CODEC_ID_AV1, 0);
    T(cpu && strcmp(cpu->name, "av1"));
    AVBufferRef *dev = 0;
    if (av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_D3D11VA, 0, 0, 0) < 0) {
        test_skip_env("test_av1_gpu_decode", "hardware", "no D3D11 device");
        return;
    }
    T(!strcmp(media_decoder(AV_CODEC_ID_H264, dev)->name, "h264"));
    bool gpu = media_gpu_av1(dev);
    T(!strcmp(media_decoder(AV_CODEC_ID_AV1, dev)->name, gpu ? "av1" : cpu->name));
    bool records = capture_probe(VENDOR_NVENC, "av1");
    T(!records || gpu); // offered only where it decodes on the GPU
    av_buffer_unref(&dev);
    Path ffmpeg;
    if (!records || !test_ffmpeg(&ffmpeg)) {
        test_skip_env("test_av1_gpu_decode", "hardware", "no AV1 recording here");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path file;
    swprintf(file.s, MAX_PATH, L"%srekodr-test-av1-%u.mkv", temp, GetCurrentProcessId());
    wchar_t args[2048] = {};
    static const char *const a[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-f", "lavfi", "-i",
                                    "testsrc2=size=1920x1080:rate=60:duration=1", "-c:v", "av1_nvenc", "-g", "120",
                                    "-bf", "0", "-pix_fmt", "yuv420p"};
    arg_list(args, COUNT(args), a, COUNT(a));
    cmd_arg(args, COUNT(args), file.s);
    T(proc_run(ffmpeg.s, args, 60000, 0, 0) == 0);
    static ScrubState st;
    st = {};
    st.pkt = av_packet_alloc();
    char err[256] = "";
    ScrubDec *d = &st.dec[0];
    T(scrub_open(&st, d, file, true, err, sizeof err));
    AVFrame *fr = 0;
    if (d->dec) {
        T(!strcmp(d->dec->codec->name, "av1"));
        T(scrub_next(&st, d, &fr) && fr && fr->format == AV_PIX_FMT_D3D11);
    }
    av_frame_free(&fr);
    scrub_free(&st);
    DeleteFileW(file.s);
}

// Play from made footage, on the tests' clock: a run of 1080p segments (masters on the GPU, two with their 540p
// preview copies, so the picture goes master, copy, master), a 3 s gap, then a run of 540p segments, and a tone
// across both in the recorder's 10 s sound segments. Every frame shows once and in turn, the gap is skipped, the
// tone runs on unbroken across the sound's segments, and the picture stays with the sound. Then a segment of
// garbage and a cut-short one: the rest still plays to the end.

// A run of `secs` of footage at w x h, 60 fps, 2 s segments, encoded with `enc` (libx264, or a GPU's encoder at its
// fastest preset), and its 540p preview copies when it's taller than that
static bool play_test_run(const Path &ffmpeg, const Path &run, i32 w, i32 h, i32 secs, const char *anchor,
                          const char *enc = "libx264")
{
    SHCreateDirectoryExW(0, run.s, 0);
    FILE *f = _wfopen(path_join(run, L"anchor.txt").s, L"wb");
    if (f) fputs(anchor, f), fclose(f);
    char src[128];
    snprintf(src, sizeof src, "testsrc2=size=%dx%d:rate=60:duration=%d", w, h, secs);
    wchar_t args[4096] = {};
    bool x264 = !strcmp(enc, "libx264");
    const char *const vid[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-f", "lavfi", "-i", src, "-c:v",
                               enc, "-preset", x264 ? "ultrafast" : "p1", "-g", "120", "-bf", "0", "-pix_fmt",
                               "yuv420p", "-f", "segment", "-segment_time", "2", "-segment_format", "matroska",
                               "-reset_timestamps", "0", "-segment_list_type", "csv", "-segment_list"};
    arg_list(args, COUNT(args), vid, COUNT(vid));
    cmd_arg(args, COUNT(args), path_join(run, L"list.csv").s);
    cmd_arg(args, COUNT(args), path_join(run, L"v_%05d.mkv").s);
    if (proc_run(ffmpeg.s, args, 120000, 0, 0) != 0) return false;
    if (h <= 540) return true;
    const char *const pre[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-f", "lavfi", "-i", src, "-vf",
                               "scale=-2:540", "-c:v", "libx264", "-preset", "ultrafast", "-g", "6", "-bf", "0",
                               "-pix_fmt", "yuv420p", "-f", "segment", "-segment_time", "2", "-segment_format",
                               "matroska", "-reset_timestamps", "0"};
    args[0] = 0;
    arg_list(args, COUNT(args), pre, COUNT(pre));
    cmd_arg(args, COUNT(args), path_join(run, L"p_%05d.mkv").s);
    return proc_run(ffmpeg.s, args, 120000, 0, 0) == 0;
}

// A stand-in DeepFilterNet: a pure delay line of TEST_DF_DELAY samples
static const i32 TEST_DF_DELAY = 1440;
static f32 g_test_df_line[TEST_DF_DELAY];
static i32 g_test_df_at;
static void *test_df_create(f32)
{
    memset(g_test_df_line, 0, sizeof g_test_df_line);
    g_test_df_at = 0;
    return g_test_df_line;
}
static size_t test_df_frame(const void *) { return MIC_DF_FRAME; }
static size_t test_df_delay(const void *) { return TEST_DF_DELAY; }
static i32 test_df_process(void *, const f32 *in, f32 *out)
{
    for (i32 i = 0; i < MIC_DF_FRAME; i++) {
        out[i] = g_test_df_line[g_test_df_at];
        g_test_df_line[g_test_df_at] = in[i];
        g_test_df_at = (g_test_df_at + 1) % TEST_DF_DELAY;
    }
    return 0;
}
static void test_df_free(void *) {}

struct PlayTestRun {
    i32 frames, repeats, skips, jumps; // pictures shown; shown twice in a row, frames passed over, gaps jumped
    i32 steps;                        // 60ths of a second played before it ended
    f64 worst_av_ms;                  // the picture's furthest from the sound
    i32 breaks;                       // samples where the tone breaks (jumps further than it moves)
    i32 quiet_blocks;                 // 60ths of a second with no tone in them
    bool ended;
    i32 kept;                         // samples of the left channel put in `keep`
};

// Plays `l` from `from` to its end on the tests' clock, a 60th of a second at a time; its left channel into `keep`
// (up to `keep_cap` samples) when given
static PlayTestRun play_test_play(const PlayList &l, i64 from, f32 *keep = 0, i32 keep_cap = 0)
{
    PlayTestRun r = {};
    Play *p = play_open(l, 0, true);
    if (!p) return r;
    play_seek(p, from);
    static f32 pcm[800 * 2];
    i64 last = -1;
    f32 prev = 0;
    for (i32 step = 0; step < 60 * 120; step++) {
        play_test_pull(p, pcm, 800);
        bool ended = false;
        i64 pos = play_pos(p, &ended);
        if (ended) {
            r.ended = true;
            break;
        }
        r.steps = step + 1;
        i64 t = play_test_shown(p);
        if (t >= 0) {
            f64 av = fabs((f64)(pos - t)) / 1000;
            if (av > r.worst_av_ms) r.worst_av_ms = av;
            if (t == last) r.repeats++;
            else if (last >= 0 && t - last >= 1000000) r.jumps++;
            else if (last >= 0 && t - last > 2 * 16667) r.skips++;
            if (t != last) r.frames++;
            last = t;
        }
        // The tone: no break, no hole (the first block holds the limiter's lookahead)
        f32 peak = 0;
        for (i32 i = 0; i < 800; i++) {
            f32 x = pcm[i * 2];
            if (fabsf(x) > peak) peak = fabsf(x);
            if (step && fabs((f64)x - prev) > 0.03) r.breaks++;
            prev = x;
            if (keep && r.kept < keep_cap) keep[r.kept++] = x;
        }
        if (step && peak < 0.05f) r.quiet_blocks++;
    }
    play_free(p);
    return r;
}

TEST(test_play_engine)
{
    Path ffmpeg;
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_play_engine", "no ffmpeg.exe");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-play-%u", temp, GetCurrentProcessId());
    const i64 t0 = 1767268800000000ll;
    char a1[32], a2[32], meta[160];
    snprintf(a1, sizeof a1, "%lld", t0);
    snprintf(a2, sizeof a2, "%lld", t0 + 15000000); // 12 s of the first run, then 3 s of nothing
    Path run1 = path_join(path_join(root, L"video"), L"20260101_120000_000");
    Path run2 = path_join(path_join(root, L"video"), L"20260101_120015_000");
    Path stream = path_join(path_join(root, L"audio"), L"s1_app_0");
    T(play_test_run(ffmpeg, run1, 1920, 1080, 12, a1));
    T(play_test_run(ffmpeg, run2, 960, 540, 4, a2));
    for (i32 k = 0; k < 6; k++) { // preview copies for segments 2 and 3 only
        if (k == 2 || k == 3) continue;
        wchar_t name[32];
        swprintf(name, 32, L"p_%05d.mkv", k);
        DeleteFileW(path_join(run1, name).s);
    }
    SHCreateDirectoryExW(0, stream.s, 0);
    snprintf(meta, sizeof meta, "{\"kind\":\"app\",\"exe\":\"tone.exe\",\"pid\":1,\"start_us\":%lld}", t0);
    FILE *f = _wfopen(path_join(stream, L"meta.json").s, L"wb");
    if (f) fputs(meta, f), fclose(f);
    T(test_audio_stream(ffmpeg, "sine=frequency=440:duration=20:sample_rate=48000", stream));

    bool keep_copies = g_app.config.dev_scrub_copies;
    g_app.config.dev_scrub_copies = true; // the preview copies where there are any
    BufferIdx *b = (BufferIdx *)calloc(1, sizeof(BufferIdx));
    T(buffer_read(root, b) && b->seg_count == 8 && b->stream_count == 1);
    static PlayList l;
    play_list_buffer(&l, *b, root, b->oldest_us, b->newest_us);
    printf("play list: %d video clips, %d lanes, %d sound clips\n", l.vn, l.lane_n, l.an);
    T(l.vn == 8 && l.lane_n == 1 && l.an >= 2);
    T(l.vn == 8 && l.names[l.vclips[2].name] == 'p' && l.names[l.vclips[0].name] == 'v');
    PlayTestRun r = play_test_play(l, b->oldest_us);
    printf("play: %d frames, %d repeats, %d skipped, %d gaps jumped; picture at most %.1f ms from the sound; "
           "%d breaks in the tone, %d quiet blocks\n",
           r.frames, r.repeats, r.skips, r.jumps, r.worst_av_ms, r.breaks, r.quiet_blocks);
    T(r.ended);
    T(r.frames >= 16 * 60 - 2 && r.repeats == 0 && r.skips == 0 && r.jumps == 1);
    T(r.worst_av_ms < 20);
    T(r.quiet_blocks == 0);
    T(r.breaks <= 1); // the gap's jump in the tone

    // Its gaps played, as the Timeline plays the buffer: the clock runs on through the 3 s with no video in real time
    // (the tone with it), then into the second run, and it ends at the list's end
    {
        static PlayList g;
        play_list_buffer(&g, *b, root, b->oldest_us, b->newest_us);
        g.gaps = true;
        g.end_us = b->newest_us;
        PlayTestRun gr = play_test_play(g, b->oldest_us);
        printf("play through the gap: %d steps (60ths), %d frames, %d quiet blocks, ended %d\n", gr.steps, gr.frames,
               gr.quiet_blocks, gr.ended);
        T(gr.ended && gr.steps >= 19 * 60 - 3 && gr.steps <= 19 * 60 + 30 && gr.frames >= 16 * 60 - 2);
        T(r.steps < 17 * 60 && gr.quiet_blocks == 0);
        play_list_free(&g);
    }

    // The tone as a mic with every effect on: Steady's levelling holds seconds back, and the lane still plays the
    // tone through to the end. DeepFilterNet takes a steady tone out as noise, so Clean's step is the stand-in here
    // (a delay line, test_mic_df_step); speech through the real one is test_play_clean_speech.
    {
        static PlayList m;
        play_list_buffer(&m, *b, root, b->oldest_us, b->newest_us);
        m.lanes[0].fx = true;
        m.lanes[0].sound = {};
        m.lanes[0].sound.clean = m.lanes[0].sound.steady = m.lanes[0].sound.comp = true;
        rdf_ready();
        auto keep = g_rdf;
        g_rdf.ok = true, g_rdf.create = test_df_create, g_rdf.frame = test_df_frame, g_rdf.delay = test_df_delay;
        g_rdf.process = test_df_process, g_rdf.free = test_df_free;
        PlayTestRun fx = play_test_play(m, b->oldest_us);
        g_rdf = keep;
        printf("play, the tone through the mic's effects: %d frames, ended %d, %d quiet blocks\n", fx.frames, fx.ended,
               fx.quiet_blocks);
        T(fx.ended && fx.frames >= 16 * 60 - 2 && fx.quiet_blocks < 60); // the levelling eases in over its first second
        play_list_free(&m);
    }

    // A buffer with more streams than Play has lanes, 30 of them an hour older than the tone: the tone's stretch gets
    // a lane for the tone alone, and is heard; the old stretch fills the lanes and leaves the rest out
    {
        static const i32 OLD = 30;
        BufferIdx big = *b;
        big.streams = (AudioStreamInfo *)calloc(OLD + 1, sizeof(AudioStreamInfo));
        big.audio_segs = (AudioSeg *)calloc(b->audio_seg_count + OLD, sizeof(AudioSeg));
        memcpy(big.audio_segs, b->audio_segs, b->audio_seg_count * sizeof(AudioSeg));
        i64 old_at = b->oldest_us - 3600 * TL_SEC;
        for (i32 k = 0; k < OLD; k++) {
            AudioStreamInfo &st = big.streams[k];
            snprintf(st.dir, sizeof st.dir, "s%d_app_old", k);
            str_set(st.exe, "old.exe");
            st.start_us = old_at + k;
            st.first_seg = b->audio_seg_count + k, st.seg_count = 1;
            AudioSeg &a = big.audio_segs[st.first_seg];
            a.start_us = st.start_us, a.end_us = st.start_us + 10 * TL_SEC;
            str_set(a.name, "a_00000.mka");
        }
        big.streams[OLD] = b->streams[0];
        big.stream_count = OLD + 1, big.audio_seg_count = b->audio_seg_count + OLD;
        static PlayList w;
        i32 left_out = play_list_buffer(&w, big, root, b->oldest_us, b->newest_us);
        T(left_out == 0 && w.lane_n == 1 && w.lanes[0].src == OLD);
        PlayTestRun heard = play_test_play(w, b->oldest_us);
        printf("play, the tone among %d older streams: %d lanes, %d quiet blocks\n", OLD, w.lane_n,
               heard.quiet_blocks);
        T(heard.ended && heard.quiet_blocks == 0);
        // Play moved to the old stretch: the lanes go to the old streams, as many as there are
        left_out = play_list_buffer(&w, big, root, old_at, old_at + 20 * TL_SEC);
        T(w.lane_n == 24 && left_out == OLD - 24 && w.lanes[0].src == 0 && w.lanes[23].src == 23);
        // and back: the tone's lane again
        left_out = play_list_buffer(&w, big, root, b->oldest_us, b->newest_us);
        T(left_out == 0 && w.lane_n == 1 && w.lanes[0].src == OLD);
        play_list_free(&w);

        // A lane's stream is found by its folder once a read has dropped older streams, and is -1 once it's gone
        Timeline &tl = g_app.timeline;
        BufferIdx *was_idx = tl.idx;
        tl.idx = &big;
        str_set(tl.eng_dir[0], big.streams[OLD].dir);
        tl.eng_stream[0] = OLD;
        T(tl_eng_stream(0) == OLD);
        BufferIdx pruned = big;
        pruned.streams += 5, pruned.stream_count -= 5;
        tl.idx = &pruned;
        T(tl_eng_stream(0) == OLD - 5 && tl.eng_stream[0] == OLD - 5);
        str_set(tl.eng_dir[0], big.streams[0].dir);
        T(tl_eng_stream(0) == -1);
        tl.idx = was_idx;
        tl.eng_dir[0][0] = 0, tl.eng_stream[0] = 0;
        free(big.streams);
        free(big.audio_segs);
    }

    // Garbage in segment 4, segment 5 cut to half: the rest plays, and play goes on to the end
    f = _wfopen(path_join(run1, L"v_00004.mkv").s, L"wb");
    if (f) fputs("not a video at all", f), fclose(f);
    i64 len = 0;
    char *half = read_file(path_join(run1, L"v_00005.mkv").s, &len);
    f = _wfopen(path_join(run1, L"v_00005.mkv").s, L"wb");
    if (f && half) fwrite(half, 1, (size_t)(len / 2), f);
    if (f) fclose(f);
    free(half);
    PlayTestRun bad = play_test_play(l, b->oldest_us);
    printf("play, a broken segment and a short one: %d frames, %d repeats, ended %d\n", bad.frames, bad.repeats,
           bad.ended);
    T(bad.ended && bad.frames >= 12 * 60 - 2 && bad.frames < r.frames);
    T(bad.quiet_blocks == 0);

    play_list_free(&l);
    buffer_idx_free(b);
    free(b);
    g_app.config.dev_scrub_copies = keep_copies;
    remove_tree(root);
}

// Speech through Timeline Play with Clean on (DeepFilterNet itself): it comes through, in time with the same Play
// without Clean. The speech is a mono 48 kHz recording REKODR_TEST_SPEECH names, kept out of the repo for its
// licence; without it the test is skipped.
TEST(test_play_clean_speech)
{
    Path ffmpeg;
    char speech[MAX_PATH];
    if (!GetEnvironmentVariableA("REKODR_TEST_SPEECH", speech, sizeof speech) || !test_ffmpeg(&ffmpeg)) {
        test_skip_env("test_play_clean_speech", "local",
                      "no REKODR_TEST_SPEECH (a speech recording) or no ffmpeg.exe");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-speech-%u", temp, GetCurrentProcessId());
    const i64 t0 = 1767268800000000ll;
    char a1[32], meta[160];
    snprintf(a1, sizeof a1, "%lld", t0);
    Path run = path_join(path_join(root, L"video"), L"20260101_120000_000");
    Path stream = path_join(path_join(root, L"audio"), L"s1_mic_0");
    T(play_test_run(ffmpeg, run, 960, 540, 10, a1));
    SHCreateDirectoryExW(0, stream.s, 0);
    snprintf(meta, sizeof meta, "{\"kind\":\"mic\",\"exe\":\"mic\",\"pid\":0,\"start_us\":%lld}", t0);
    FILE *f = _wfopen(path_join(stream, L"meta.json").s, L"wb");
    if (f) fputs(meta, f), fclose(f);
    T(test_audio_stream(ffmpeg, speech, stream, false));
    BufferIdx *b = (BufferIdx *)calloc(1, sizeof(BufferIdx));
    T(buffer_read(root, b) && b->stream_count == 1);
    static PlayList l;
    play_list_buffer(&l, *b, root, b->oldest_us, b->newest_us);
    static const i32 CAP = 48000 * 12;
    static f32 dry[CAP], wet[CAP];
    l.lanes[0].fx = false;
    PlayTestRun r0 = play_test_play(l, b->oldest_us, dry, CAP);
    l.lanes[0].fx = true;
    l.lanes[0].sound = {};
    l.lanes[0].sound.clean = true;
    T(rdf_ready());
    PlayTestRun r1 = play_test_play(l, b->oldest_us, wet, CAP);
    i32 n = r0.kept < r1.kept ? r0.kept : r1.kept;
    f64 e0 = 0, e1 = 0;
    for (i32 i = 0; i < n; i++) e0 += (f64)dry[i] * dry[i], e1 += (f64)wet[i] * wet[i];
    // The lag that lines Clean's sound up with the dry one best, within 50 ms
    i32 best = 0;
    f64 best_c = -1;
    for (i32 lag = -2400; lag <= 2400; lag++) {
        f64 c = 0;
        for (i32 i = 2400; i < n - 2400; i += 3) c += (f64)dry[i] * wet[i + lag];
        if (c > best_c) best_c = c, best = lag;
    }
    printf("play, speech through Clean: %d samples, %.0f%% of its energy, %d samples from the dry sound\n", n,
           e0 > 0 ? 100 * e1 / e0 : 0, best);
    T(r0.ended && r1.ended && n > 48000 * 8);
    T(e0 > 0 && e1 > e0 / 4); // the voice comes through
    T(abs(best) <= 2);        // in time (the 80 Hz cut shifts it by a sample)
    play_list_free(&l);
    buffer_idx_free(b);
    free(b);
    remove_tree(root);
}

// Plain Play goes on past Out; Play In to Out stops at Out from inside them, and from outside them is plain Play
TEST(test_timeline_play_end)
{
    Timeline &tl = g_app.timeline;
    i64 was_in = tl.sel_in, was_out = tl.sel_out;
    bool was_range = tl.play_range;
    tl.sel_in = 100 * TL_SEC, tl.sel_out = 200 * TL_SEC;
    tl.play_range = false;
    T(tl_play_end(150 * TL_SEC) == INT64_MAX / 2);
    tl.play_range = true;
    T(tl_play_end(100 * TL_SEC) == tl.sel_out && tl_play_end(150 * TL_SEC) == tl.sel_out && tl.play_range);
    T(tl_play_end(250 * TL_SEC) == INT64_MAX / 2 && !tl.play_range);
    tl.play_range = true;
    tl.sel_in = tl.sel_out = 0;
    T(tl_play_end(150 * TL_SEC) == INT64_MAX / 2 && !tl.play_range);
    // A range play that ended leaves no range behind: a double-click on a saved bar inside In-Out (tl_play_stop,
    // then tl_play_start) is plain Play, as is Play after Pause
    tl.sel_in = 100 * TL_SEC, tl.sel_out = 200 * TL_SEC;
    BufferIdx empty = {};
    BufferIdx *was_idx = tl.idx;
    tl.idx = &empty;
    tl.play_range = true;
    tl_play_stop();
    T(!tl.play_range);
    tl.play_range = true;
    tl_play_start(150 * TL_SEC);
    T(!tl.play_range && tl_play_end(150 * TL_SEC) == INT64_MAX / 2);
    tl_play_start(150 * TL_SEC, true);
    T(tl.play_range);
    tl.idx = was_idx;
    tl.sel_in = was_in, tl.sel_out = was_out, tl.play_range = was_range;
}

// A saved clip as the Library plays it: one file, each audio stream a lane
TEST(test_play_clip)
{
    Path ffmpeg;
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_play_clip", "no ffmpeg.exe");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-play-clip-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, root.s, 0);
    // 30 s at 60 fps, a keyframe every 2 s; the first audio stream silent, the second a tone
    wchar_t args[4096] = {};
    static const char *const mk[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-f", "lavfi", "-i",
                                     "testsrc2=size=640x360:rate=60:duration=30", "-f", "lavfi", "-i",
                                     "anullsrc=r=48000:cl=stereo", "-f", "lavfi", "-i",
                                     "sine=frequency=440:sample_rate=48000:duration=30", "-map", "0", "-map", "1",
                                     "-map", "2", "-c:v", "libx264", "-preset", "ultrafast", "-g", "120", "-bf", "0",
                                     "-pix_fmt", "yuv420p", "-c:a", "aac", "-t", "30"};
    arg_list(args, COUNT(args), mk, COUNT(mk));
    cmd_arg(args, COUNT(args), path_join(root, L"clip.mp4").s);
    T(proc_run(ffmpeg.s, args, 120000, 0, 0) == 0);
    static PlayList l;
    i32 d = play_list_dir(&l, root);
    const i64 end = 30000000;
    play_list_video(&l, d, "clip.mp4", 0, end);
    for (i32 a = 0; a < 2; a++) {
        play_list_lane(&l, a == 1 ? 1.f : 0.f);
        l.lanes[a].stream = a;
        play_list_audio(&l, d, "clip.mp4", 0, end);
    }
    static f32 pcm[800 * 2];
    // Plays `secs` from `from` (a 60th of a second at a time): the picture's furthest from the sound, the blocks
    // with no tone (after the first few, which hold the start), and where the clock and the picture got to
    struct Run {
        f64 worst_av_ms;
        i32 quiet, frames;
        i64 pos, shown, first;
    };
    auto run = [&](Play *p, i64 from, f64 secs) {
        Run r = {};
        play_seek(p, from);
        i64 last = -1;
        for (i32 step = 0; step < (i32)(secs * 60); step++) {
            play_test_pull(p, pcm, 800);
            r.pos = play_pos(p);
            i64 t = play_test_shown(p);
            if (t >= 0) {
                if (!step) r.first = t;
                f64 av = fabs((f64)(r.pos - t)) / 1000;
                if (av > r.worst_av_ms) r.worst_av_ms = av;
                if (t != last) r.frames++;
                last = t, r.shown = t;
            }
            f32 peak = 0;
            for (i32 i = 0; i < 800; i++) peak = ImMax(peak, fabsf(pcm[i * 2]));
            if (step >= 6 && peak < 0.05f) r.quiet++;
        }
        return r;
    };
    Play *p = play_open(l, 0, true);
    T(p != 0);
    if (p) {
        // Far into the file: the sound found by a seek in it, the tone heard from there, the picture with it
        Run late = run(p, 20000000, 3);
        printf("play clip from 20 s: first frame %.3f s, %d frames, at most %.1f ms off, %d quiet blocks\n",
               late.first / 1e6, late.frames, late.worst_av_ms, late.quiet);
        T(llabs(late.first - 20000000) < 17000 && late.frames >= 3 * 60 - 2);
        T(late.worst_av_ms < 20 && late.quiet == 0);
        // The silent stream only: nothing heard
        play_lane_gain(p, 0, 1), play_lane_gain(p, 1, 0);
        Run quiet = run(p, 5000000, 1);
        T(quiet.quiet >= 60 - 6 - 1);
        play_lane_gain(p, 0, 0), play_lane_gain(p, 1, 1);
        // Twice the speed: 2 s of list time in a second, the tone still heard, the picture with the sound
        play_set_rate(p, 2);
        Run fast = run(p, 5000000, 1);
        printf("play clip at 2x: 1 s played to %.3f s, picture %.3f s, at most %.1f ms off, %d quiet blocks\n",
               fast.pos / 1e6, fast.shown / 1e6, fast.worst_av_ms, fast.quiet);
        T(llabs(fast.pos - 7000000) < 60000 && fast.worst_av_ms < 40 && fast.quiet <= 2);
        play_set_rate(p, 1);
        // A step on and a step back from where it stands: each the frame next to it
        play_seek(p, 10000000);
        i64 at = play_test_shown(p);
        play_seek(p, at + 16667);
        i64 on = play_test_shown(p);
        play_seek(p, on - 16667);
        i64 back = play_test_shown(p);
        printf("play clip steps: at %lld, on %lld, back %lld\n", at, on, back);
        T(llabs(at - 10000000) < 17000 && on - at > 16000 && on - at < 17500 && back == at);
        play_free(p);
    }
    // An Advanced sequence: the picture from 5 s in the file for 2 s, a 1 s gap, then from 20 s for 1 s; the tone's
    // track from 10 s for all 4 s. The clock runs on over the gap, the picture's file time follows the items, and
    // it ends at the sequence's end.
    {
        EditItem items[3] = {};
        items[0].start = 0, items[0].from = 5, items[0].to = 7, items[0].track = 0, items[0].id = 1;
        items[1].start = 3, items[1].from = 20, items[1].to = 21, items[1].track = 0, items[1].id = 2;
        items[2].start = 0, items[2].from = 10, items[2].to = 14, items[2].track = 2, items[2].id = 3;
        f32 gain[2] = {0, 1};
        static PlayList q;
        player_list_file(&q, path_join(root, L"clip.mp4"), 30, true, 2, gain, items, 3);
        T(q.gaps && q.vn == 2 && q.lane_n == 2 && q.lanes[0].n == 0 && q.lanes[1].n == 1);
        Play *sp = play_open(q, 0, true);
        T(sp != 0);
        if (sp) {
            play_seek(sp, 0);
            i32 quiet = 0, in_gap = 0, steps = 0;
            f64 src1 = -1, src35 = -1;
            bool ended = false;
            for (; steps < 60 * 6 && !ended; steps++) {
                play_test_pull(sp, pcm, 800);
                i64 pos = play_pos(sp, &ended);
                i64 t = play_test_shown(sp);
                if (pos > 2050000 && pos < 2950000 && t >= 2000000 && t < 3000000) in_gap++;
                if (llabs(pos - 1000000) < 9000) play_source(sp, pos, &src1);
                if (llabs(pos - 3500000) < 9000) play_source(sp, pos, &src35);
                f32 peak = 0;
                for (i32 i = 0; i < 800; i++) peak = ImMax(peak, fabsf(pcm[i * 2]));
                if (steps >= 6 && !ended && peak < 0.05f) quiet++;
            }
            printf("play sequence: ended %d after %.2f s, source %.3f s at 1 s and %.3f s at 3.5 s, %d quiet blocks\n",
                   ended, steps / 60.0, src1, src35, quiet);
            T(ended && steps >= 4 * 60 - 3 && steps <= 4 * 60 + 3);
            T(fabs(src1 - 6) < 0.02 && fabs(src35 - 20.5) < 0.02);
            T(in_gap == 0 && quiet == 0);
            play_free(sp);
        }
        play_list_free(&q);
    }
    play_list_free(&l);
    remove_tree(root);
}

// Play from AV1 masters (NVENC), decoded on the GPU as the scrub decodes them: every frame shows once and in turn, to
// the last, with the picture beside the sound.
TEST(test_play_av1)
{
    Path ffmpeg;
    if (!test_ffmpeg(&ffmpeg) || !capture_probe(VENDOR_NVENC, "av1")) {
        test_skip_env("test_play_av1", "hardware", "no AV1 recording here");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-play-av1-%u", temp, GetCurrentProcessId());
    const i64 t0 = 1767268800000000ll;
    char a1[32], meta[160];
    snprintf(a1, sizeof a1, "%lld", t0);
    Path run = path_join(path_join(root, L"video"), L"20260101_120000_000");
    Path stream = path_join(path_join(root, L"audio"), L"s1_app_0");
    T(play_test_run(ffmpeg, run, 1920, 1080, 8, a1, "av1_nvenc"));
    for (i32 k = 0; k < 4; k++) { // the masters alone
        wchar_t name[32];
        swprintf(name, 32, L"p_%05d.mkv", k);
        DeleteFileW(path_join(run, name).s);
    }
    SHCreateDirectoryExW(0, stream.s, 0);
    snprintf(meta, sizeof meta, "{\"kind\":\"app\",\"exe\":\"tone.exe\",\"pid\":1,\"start_us\":%lld}", t0);
    FILE *f = _wfopen(path_join(stream, L"meta.json").s, L"wb");
    if (f) fputs(meta, f), fclose(f);
    T(test_audio_stream(ffmpeg, "sine=frequency=440:duration=10:sample_rate=48000", stream));
    bool keep_copies = g_app.config.dev_scrub_copies;
    g_app.config.dev_scrub_copies = true; // the preview copies where there are any
    BufferIdx *b = (BufferIdx *)calloc(1, sizeof(BufferIdx));
    T(buffer_read(root, b) && b->seg_count == 4);
    static PlayList l;
    play_list_buffer(&l, *b, root, b->oldest_us, b->newest_us);
    PlayTestRun r = play_test_play(l, b->oldest_us);
    printf("play, AV1: %d frames, %d repeats, %d skipped; picture at most %.1f ms from the sound\n", r.frames,
           r.repeats, r.skips, r.worst_av_ms);
    T(r.ended && r.frames >= 8 * 60 - 2 && r.repeats == 0 && r.skips == 0);
    T(r.worst_av_ms < 20);
    play_list_free(&l);
    buffer_idx_free(b);
    free(b);
    g_app.config.dev_scrub_copies = keep_copies;
    remove_tree(root);
}

// A kept picture is the frame at a time when it shows then, its own time from its pts rounding a hair past it too:
// an exact ask at 115 s finds the frame kept as 115.00002 s (from a fast drag's walk), as the decoder took it
TEST(test_scrub_shot_off)
{
    ScrubShot k = {};
    k.t = 115.00002, k.end = 115.01669;
    T(scrub_shot_off(k, 115.0) == 0 && scrub_shot_off(k, 115.01) == 0);
    T(fabs(scrub_shot_off(k, 114.99) - 0.01002) < 1e-9); // before it: the frame before is the one
    T(fabs(scrub_shot_off(k, 115.02) - 0.01998) < 1e-9); // past its end
    k.t = 115.0, k.end = 115.001;                         // a checkpoint, its end unknown
    T(scrub_shot_off(k, 115.0) == 0 && scrub_shot_off(k, 115.0005) == 0 && scrub_shot_off(k, 115.002) > 0);
}

// dev_scrub_light: only while a game runs; then every pool ask goes to the first decoder and the others' are dropped
TEST(test_scrub_light)
{
    bool keep = g_app.config.dev_scrub_light;
    Str64 game = g_app.audio.game;
    g_app.config.dev_scrub_light = false;
    str_set(g_app.audio.game.s, "game.exe");
    T(!scrub_light());
    g_app.config.dev_scrub_light = true;
    T(scrub_light());
    g_app.audio.game.s[0] = 0;
    T(!scrub_light());
    g_app.config.dev_scrub_light = keep;
    g_app.audio.game = game;

    if (g_spool.n) return; // a pool already runs in this process: its threads would take the asks
    AcquireSRWLockExclusive(&g_spool.lock);
    g_spool.n = 3;
    g_spool.light = true;
    g_spool.dec[1].has = true, g_spool.dec[1].target = 9;
    g_spool.dec[2].opened = true;
    u32 cancels = g_spool.cancels;
    spool_send(5, false);
    T(g_spool.dec[0].has && g_spool.dec[0].target == 5 && g_spool.dec[0].drag);
    T(!g_spool.dec[1].has && !g_spool.dec[2].has && g_spool.cancels == cancels + 1);
    spool_send(7, true);
    T(g_spool.dec[0].target == 7 && !g_spool.dec[0].drag && !g_spool.dec[2].has);
    for (i32 i = 0; i < 3; i++) g_spool.dec[i] = {};
    g_spool.n = 0;
    g_spool.light = false;
    g_spool.cancels = cancels;
    ReleaseSRWLockExclusive(&g_spool.lock);
}

TEST(test_timeline_scrub)
{
    timeBeginPeriod(1); // the drags tick at 240 Hz, as a fast monitor draws: Sleep(1) is 15.6 ms without this
    Path dir = {};
    wchar_t env[MAX_PATH];
    bool real = GetEnvironmentVariableW(L"REKODR_SCRUB_DIR", env, MAX_PATH) > 0;
    Path root = {};
    if (real) {
        wcscpy(dir.s, env);
    } else {
        Path ffmpeg;
        if (!test_ffmpeg(&ffmpeg)) {
            test_skip("test_timeline_scrub", "no ffmpeg.exe");
            timeEndPeriod(1);
            return;
        }
        wchar_t temp[MAX_PATH];
        GetTempPathW(MAX_PATH, temp);
        swprintf(root.s, MAX_PATH, L"%srekodr-test-scrub-%u", temp, GetCurrentProcessId());
        dir = root;
        Path run = path_join(path_join(root, L"video"), L"20260101_120000_000");
        SHCreateDirectoryExW(0, run.s, 0);
        FILE *f = _wfopen(path_join(run, L"anchor.txt").s, L"wb");
        if (f) fputs("1767268800000000", f), fclose(f);
        wchar_t args[4096] = {};
        static const char *const vid[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-f", "lavfi", "-i",
                                          "testsrc2=size=1280x720:rate=60:duration=40", "-c:v", "libx264", "-preset",
                                          "ultrafast", "-g", "120", "-bf", "0", "-pix_fmt", "yuv420p", "-f",
                                          "segment", "-segment_time", "2", "-segment_format", "matroska",
                                          "-reset_timestamps", "0", "-segment_list_type", "csv", "-segment_list"};
        arg_list(args, COUNT(args), vid, COUNT(vid));
        cmd_arg(args, COUNT(args), path_join(run, L"list.csv").s);
        cmd_arg(args, COUNT(args), path_join(run, L"v_%05d.mkv").s);
        T(proc_run(ffmpeg.s, args, 120000, 0, 0) == 0);
        // Their preview copies, cut at the same frames: 540p, a keyframe every 6 frames
        static const char *const pre[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-f", "lavfi", "-i",
                                          "testsrc2=size=1280x720:rate=60:duration=40", "-vf", "scale=-2:540",
                                          "-c:v", "libx264", "-preset", "ultrafast", "-g", "6", "-bf", "0",
                                          "-pix_fmt", "yuv420p", "-f", "segment", "-segment_time", "2",
                                          "-segment_format", "matroska", "-reset_timestamps", "0"};
        arg_list(args, COUNT(args), pre, COUNT(pre));
        cmd_arg(args, COUNT(args), path_join(run, L"p_%05d.mkv").s);
        T(proc_run(ffmpeg.s, args, 120000, 0, 0) == 0);
    }
    BufferIdx *b = (BufferIdx *)calloc(1, sizeof(BufferIdx));
    T(buffer_read(dir, b) && b->seg_count >= 20);
    if (b->seg_count >= 20) {
        // A fast drag over up to 2 minutes of footage in 2 s, a slow one over 8 s in 4 s, from a run's start
        const VideoSeg &s0 = b->segs[0];
        i32 last = 0;
        while (last + 1 < b->seg_count && b->segs[last + 1].run == s0.run && last < 60) last++;
        i64 a = s0.start_us + TL_SEC / 2, z = b->segs[last].end_us - TL_SEC / 2;
        // From the masters, exact frames all along and as the preview asks; then from the preview copies
        const char *const names[] = {"masters, exact frames all along:", "masters, as the preview asks:",
                                     "preview copies:"};
        bool previews = path_exists(preview_path(tl_seg_file(*b, dir, s0)).s);
        ScrubDrag fast[3] = {}, slow[3] = {};
        f64 click_ms[2] = {-1, -1};
        printf("scrub (%s footage, %d segments):\n", real ? "real" : "generated", b->seg_count);
        for (i32 k = 0; k < (previews ? 3 : 2); k++) {
            g_app.config.dev_scrub_copies = k == 2;
            g_tl_frames_gpu = g_tl_frames_cpu = 0;
            fast[k] = scrub_drag(*b, dir, a, z, 2000, k == 1);
            slow[k] = scrub_drag(*b, dir, a, a + 8 * TL_SEC, 4000, k == 1);
            printf("  %-34s fast drag %5.1f frames/s, %5.1f s apart, exact %4.0f ms after; slow drag %5.1f "
                   "frames/s, %4.1f s apart, exact %4.0f ms after\n",
                   names[k], fast[k].fps, fast[k].apart_s, fast[k].exact_ms, slow[k].fps, slow[k].apart_s,
                   slow[k].exact_ms);
            printf("  %-34s %ld frames decoded on the GPU, %ld on the CPU\n", "", g_tl_frames_gpu, g_tl_frames_cpu);
            const ScrubDrag *both[] = {&fast[k], &slow[k]};
            for (const ScrubDrag *d : both)
                printf("  %-34s %s drag: %.0f answers/s, an ask: %.1f ms (open %.1f, decode %.1f for %.1f frames, "
                       "from the GPU %.1f, scale %.1f)\n",
                       "", d == &fast[k] ? "fast" : "slow", d->answers, d->ask_ms, d->took.open, d->took.decode,
                       d->decoded, d->took.down, d->took.scale);
            T(fast[k].exact_ms >= 0 && slow[k].exact_ms >= 0);
            if (k == 0) continue;
            // Clicks part way into a segment, the playhead still: the exact frame, from a cold cache
            f64 click[8];
            i32 nc = 0;
            for (i32 i = 2; i < b->seg_count && nc < COUNT(click); i += 2) {
                scrub_reset();
                const VideoSeg &s = b->segs[i];
                click[nc++] = scrub_settle(*b, dir, s.start_us + (s.end_us - s.start_us) * (3 + nc % 5) / 8);
            }
            for (i32 i = 1; i < nc; i++) // in order, for the median
                for (i32 j = i; j > 0 && click[j] < click[j - 1]; j--) {
                    f64 x = click[j];
                    click[j] = click[j - 1], click[j - 1] = x;
                }
            click_ms[k - 1] = nc ? click[nc / 2] : -1;
            printf("  %-34s click part way into a segment: exact frame in %.0f ms (median of %d, %.0f-%.0f)\n", "",
                   click_ms[k - 1], nc, nc ? click[0] : -1, nc ? click[nc - 1] : -1);
            T(nc > 0 && click[0] >= 0);
        }
        g_app.config.dev_scrub_copies = false;
        T(slow[1].fps > 0); // keyframes show while dragging
        T(real || previews);
        if (previews) T(fast[2].fps > fast[0].fps); // a fast drag shows more from the preview copies
    }
    scrub_reset();
    free(b);
    if (root.s[0]) {
        SHFILEOPSTRUCTW op = {};
        static wchar_t from[MAX_PATH + 2];
        memset(from, 0, sizeof from);
        wcscpy(from, root.s);
        op.wFunc = FO_DELETE;
        op.pFrom = from;
        op.fFlags = FOF_NO_UI;
        SHFileOperationW(&op);
    }
    timeEndPeriod(1);
}

// The recorder restarting can begin a run a second before the last one stopped. A save over both is one piece: the
// earlier run is cut where the later one starts, and the sound of every stream carries on across the join. A run
// after a gap is the next piece, and the sound goes on to the end of it.
// TODO: prototype bench. The editor's scrubbing of one file (REKODR_SCRUB_FILE; skipped without), as the editor's
// player asks: the playhead moves 240 times a second, and a thread asks the scrub worker for the newest playhead's
// picture (1280x720, near 0.1 s) as soon as the last answer is in, as pscrub_thread does. A fast drag over 110 s in
// 2 s, a slow one over 10 s in 4 s, then the exact frame after letting go; and clicks, the exact frame at each.

static struct {
    SRWLOCK            lock;
    CONDITION_VARIABLE wake;
    bool               want, quit, asking;
    ScrubAsk           ask;
    f64                playhead;
    i32                answers, pictures;
    f64                last_t, apart;
    bool               exact_in;
    f64                exact_got_ms;
    f64                ask_ms;
    ScrubTimes         took, last;
    HANDLE             thread;
} g_pb;
static ScrubLink g_pb_link;

static DWORD WINAPI pb_thread(void *)
{
    for (;;) {
        AcquireSRWLockExclusive(&g_pb.lock);
        while (!g_pb.want && !g_pb.quit) SleepConditionVariableSRW(&g_pb.wake, &g_pb.lock, INFINITE, 0);
        if (g_pb.quit) {
            ReleaseSRWLockExclusive(&g_pb.lock);
            return 0;
        }
        ScrubAsk a = g_pb.ask;
        g_pb.want = false;
        g_pb.asking = true;
        ReleaseSRWLockExclusive(&g_pb.lock);
        ScrubAnswer ans;
        u8 *px = 0;
        f64 t0 = scrub_ms();
        bool ok = scrub_ask(&g_pb_link, a, &ans, &px);
        f64 t1 = scrub_ms();
        free(px);
        AcquireSRWLockExclusive(&g_pb.lock);
        g_pb.asking = false;
        if (ok) {
            g_pb.answers++;
            if (fabs(ans.t - g_pb.last_t) > 0.0005) g_pb.pictures++;
            g_pb.last_t = ans.t;
            g_pb.apart += fabs(ans.t - g_pb.playhead);
            g_pb.ask_ms += t1 - t0;
            g_pb.took.decode += ans.took.decode;
            g_pb.took.down += ans.took.down;
            g_pb.took.gpu_wait += ans.took.gpu_wait;
            g_pb.took.scale += ans.took.scale;
            g_pb.took.open += ans.took.open;
            g_pb.took.decoded += ans.took.decoded;
            g_pb.last = ans.took;
            if (a.near_s == 0) g_pb.exact_in = true, g_pb.exact_got_ms = t1;
        }
        ReleaseSRWLockExclusive(&g_pb.lock);
    }
}

static void pb_want(const Path &file, f64 at, bool exact)
{
    AcquireSRWLockExclusive(&g_pb.lock);
    g_pb.ask = {};
    g_pb.ask.file = file;
    g_pb.ask.at = at;
    g_pb.ask.near_s = exact ? 0 : 0.1f;
    g_pb.ask.max_w = 1280;
    g_pb.ask.max_h = 720;
    g_pb.ask.hw = 1;
    g_pb.playhead = at;
    g_pb.want = true;
    if (exact) g_pb.exact_in = false;
    WakeConditionVariable(&g_pb.wake);
    ReleaseSRWLockExclusive(&g_pb.lock);
}

// Waits for the asks under way to end
static void pb_idle()
{
    for (;;) {
        Sleep(20);
        AcquireSRWLockShared(&g_pb.lock);
        bool idle = !g_pb.want && !g_pb.asking;
        ReleaseSRWLockShared(&g_pb.lock);
        if (idle) return;
    }
}

static void pb_drag(const Path &file, const char *name, f64 a, f64 z, f64 ms)
{
    pb_idle();
    AcquireSRWLockExclusive(&g_pb.lock);
    g_pb.answers = g_pb.pictures = 0;
    g_pb.apart = g_pb.ask_ms = 0;
    g_pb.took = {};
    g_pb.last_t = -1;
    ReleaseSRWLockExclusive(&g_pb.lock);
    f64 t0 = scrub_ms();
    for (i32 tick = 0;; tick++) {
        f64 at = t0 + tick * (1000.0 / 240);
        while (scrub_ms() < at) Sleep(1);
        f64 el = scrub_ms() - t0;
        if (el > ms) break;
        pb_want(file, a + (z - a) * el / ms, false);
    }
    AcquireSRWLockExclusive(&g_pb.lock);
    i32 n = g_pb.answers, pics = g_pb.pictures;
    f64 apart = g_pb.apart, ask = g_pb.ask_ms;
    ScrubTimes tk = g_pb.took;
    ReleaseSRWLockExclusive(&g_pb.lock);
    f64 let_go = scrub_ms();
    pb_want(file, z, true);
    f64 exact = -1;
    while (scrub_ms() - let_go < 10000) {
        AcquireSRWLockShared(&g_pb.lock);
        bool in = g_pb.exact_in;
        f64 got = g_pb.exact_got_ms;
        ReleaseSRWLockShared(&g_pb.lock);
        if (in) {
            exact = got - let_go;
            break;
        }
        Sleep(1);
    }
    f64 k = n ? n : 1;
    printf("  %-10s %5.1f new pictures/s (%5.1f answers/s), %.2f s from the playhead; exact %4.0f ms after; an ask "
           "%5.1f ms (decode %5.1f for %4.1f frames, shrink+copy %5.1f of which GPU wait %5.1f)\n",
           name, pics / (ms / 1000), n / (ms / 1000), apart / k, exact, ask / k, tk.decode / k, tk.decoded / k,
           tk.down / k, tk.gpu_wait / k);
}

TEST(test_player_scrub_bench)
{
    wchar_t env[MAX_PATH];
    if (!GetEnvironmentVariableW(L"REKODR_SCRUB_FILE", env, MAX_PATH)) {
        test_skip_env("test_player_scrub_bench", "local", "no REKODR_SCRUB_FILE");
        return;
    }
    timeBeginPeriod(1);
    Path file = {};
    wcscpy(file.s, env);
    static MediaProbe p;
    char err[256];
    T(export_probe(file, &p, err, sizeof err));
    f64 dur = p.duration;
    char pool[16] = "off";
    GetEnvironmentVariableA("REKODR_SCRUB_POOL", pool, sizeof pool);
    printf("player scrub bench: %.0f s, %dx%d, pool %s\n", dur, p.streams[0].width, p.streams[0].height, pool);
    if (!g_pb.thread) g_pb.thread = thread_start(pb_thread, 0);
    // Cold: the worker started and the file opened by a click part way in, as after everything was let go
    f64 c0 = scrub_ms();
    pb_want(file, dur * 0.43 + 0.7, true);
    pb_idle();
    printf("  cold click exact frame in %.0f ms (worker started, decoder opened)\n", g_pb.exact_got_ms - c0);
    f64 fa = 5, fz = ImMin(115.0, dur - 5);
    pb_drag(file, "fast drag", fa, fz, 2000);
    f64 sa = ImMin(30.0, dur / 3), sz = sa + 10;
    pb_drag(file, "slow drag", sa, sz, 4000);
    // Clicks at spots not yet seen, part way between keyframes
    f64 click[8];
    i32 nc = 0;
    for (i32 i = 0; i < 8; i++) {
        pb_idle();
        f64 at = dur * (i + 0.37) / 8.3 + 0.7;
        f64 t0 = scrub_ms();
        pb_want(file, at, true);
        for (;;) {
            AcquireSRWLockShared(&g_pb.lock);
            bool in = g_pb.exact_in;
            f64 got = g_pb.exact_got_ms;
            ReleaseSRWLockShared(&g_pb.lock);
            if (in) {
                click[nc++] = got - t0;
                break;
            }
            if (scrub_ms() - t0 > 10000) break;
            Sleep(1);
        }
    }
    for (i32 i = 1; i < nc; i++)
        for (i32 j = i; j > 0 && click[j] < click[j - 1]; j--) {
            f64 x = click[j];
            click[j] = click[j - 1], click[j - 1] = x;
        }
    printf("  clicks     exact frame in %.0f ms (median of %d, %.0f-%.0f)\n", nc ? click[nc / 2] : -1, nc,
           nc ? click[0] : -1, nc ? click[nc - 1] : -1);
    T(nc == 8);
    pb_idle();
    if (pool[0] != 'o')
        printf("  decoders   %.0f opened, %.1f ms each; at most %d open at once (cap %d)\n", g_pb.last.scale,
               g_pb.last.open, (i32)g_pb.last.gpu_wait / 1000, (i32)g_pb.last.gpu_wait % 1000);
    scrub_link_close(&g_pb_link);
    timeEndPeriod(1);
}

TEST(test_save_overlap)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_save_overlap", "no ffmpeg");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-overlap-%u", temp, GetCurrentProcessId());
    Path video = path_join(root, L"video");
    auto put = [](const Path &p, const char *text) {
        FILE *f = _wfopen(p.s, L"wb");
        if (f) { fputs(text, f); fclose(f); }
    };
    const i64 t0 = 1700000000000000ll;
    char text[256];
    wchar_t args[4096];
    // The mic and a game's sound, 50 s each, encoded and cut as the recorder does it
    const char *const kinds[] = {"mic", "app"}, *const exes[] = {"mic", "game.exe"};
    for (i32 s = 0; s < 2; s++) {
        wchar_t name[32];
        swprintf(name, COUNT(name), L"s%d_%hs_0", s + 1, kinds[s]);
        Path stream = path_join(path_join(root, L"audio"), name);
        SHCreateDirectoryExW(0, stream.s, 0);
        snprintf(text, sizeof text, "{\"kind\":\"%s\",\"exe\":\"%s\",\"start_us\":%lld}", kinds[s], exes[s], t0);
        put(path_join(stream, L"meta.json"), text);
        T(test_audio_stream(ffmpeg, s ? "sine=f=330:r=48000:d=50" : "anoisesrc=d=50:c=pink:r=48000:a=0.3:seed=7",
                            stream));
    }
    // Run 1 records 0-20 s; run 2 starts at 19 s and records 16 s; run 3 records 40-48 s
    struct { const wchar_t *name; i64 anchor; const char *src; } runs[] = {
        {L"run1", t0, "testsrc=size=64x64:rate=30:duration=20"},
        {L"run2", t0 + 19000000, "testsrc=size=64x64:rate=30:duration=16"},
        {L"run3", t0 + 40000000, "testsrc=size=64x64:rate=30:duration=8"},
    };
    for (auto &r : runs) {
        Path run = path_join(video, r.name);
        SHCreateDirectoryExW(0, run.s, 0);
        snprintf(text, sizeof text, "%lld", r.anchor);
        put(path_join(run, L"anchor.txt"), text);
        args[0] = 0;
        const char *const vid[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-f", "lavfi", "-i", r.src,
                                   "-c:v", "libx264", "-g", "30", "-pix_fmt", "yuv420p", "-f", "segment",
                                   "-segment_time", "2", "-segment_format", "matroska", "-reset_timestamps", "0",
                                   "-segment_list_type", "csv", "-segment_list"};
        arg_list(args, COUNT(args), vid, COUNT(vid));
        cmd_arg(args, COUNT(args), path_join(run, L"list.csv").s);
        cmd_arg(args, COUNT(args), path_join(run, L"v_%05d.mkv").s);
        T(proc_run(ffmpeg.s, args, 60000, 0, 0) == 0);
    }

    SaveWork *w = &g_save_work;
    memset(w, 0, sizeof *w);
    w->req.audio = CLIP_AUDIO_DEFAULT;
    w->cfg.buffer_dir = root;
    w->cfg.work_dir = path_join(root, L"work");
    str_set(w->cfg.codec, "h264");
    CreateDirectoryW(w->cfg.work_dir.s, 0);
    w->cfg.save_dir = path_join(root, L"saved");
    w->req.id = 78;
    w->req.kind = SAVE_CLIP;
    w->req.audio.main_only = true; // the Mix alone
    w->req.from_us = t0 + 1000000;
    w->req.to_us = t0 + 47500000;
    char out[1024];
    T(save_run(w, out, sizeof out) == SAVE_EV_DONE);
    T(w->stream_count == 2 && w->piece_count == 2);
    // (A run's last segment ends with its last frame, a moment past the whole second.)
    auto just_past = [](i64 us, i64 want) { return us >= want && us < want + 100000; };
    T(w->pieces[0].start_us == t0 && just_past(w->pieces[0].end_us, t0 + 35000000));
    T(w->pieces[1].start_us == t0 + 40000000 && just_past(w->pieces[1].end_us, t0 + 48000000));
    // The mic's two parts are mixed into its track, and timed afresh for the Mix
    T(strstr(w->graph, "[p0_0][p0_1]amix=inputs=2:normalize=0:dropout_transition=0,asetpts=N/SR/TB,apad") != 0);

    // The file's sound is the whole of both pieces, and there is sound to its end
    Path raw = path_join(root, L"raw.f32");
    wchar_t c[2048] = {};
    static const char *const head[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-i"};
    arg_list(c, COUNT(c), head, COUNT(head));
    cmd_arg8(c, COUNT(c), out);
    static const char *const tail[] = {"-map", "0:a:0", "-ac", "1", "-ar", "48000", "-f", "f32le"};
    arg_list(c, COUNT(c), tail, COUNT(tail));
    cmd_arg(c, COUNT(c), raw.s);
    T(proc_run(ffmpeg.s, c, 60000, 0, 0) == 0);
    FILE *rf = _wfopen(raw.s, L"rb");
    static f32 got[50 * 48000];
    i32 n = rf ? (i32)fread(got, 4, COUNT(got), rf) : 0;
    if (rf) fclose(rf);
    i64 len = (w->pieces[0].end_us - w->pieces[0].start_us + w->pieces[1].end_us - w->pieces[1].start_us) * 48000 / 1000000;
    T(n >= len - 2048 && n <= len + 2048);
    f64 tail_sum = 0;
    for (i32 i = 39 * 48000; i < 42 * 48000 && i < n; i++) tail_sum += got[i] * got[i];
    T(n > 42 * 48000 && sqrt(tail_sum / (3 * 48000)) > 0.01);

    T(remove_tree(root));
}

// Other apps' folders: a watched folder's videos and those a folder down are listed, the game named by that folder,
// and Rekodr's own save folder inside it isn't listed twice.
TEST(test_watch_scan)
{
    wchar_t t1[MAX_PATH] = L"C:/Videos/OBS/ ", t2[MAX_PATH] = L"D:\\";
    watch_tidy(t1);
    watch_tidy(t2);
    T(!wcscmp(t1, L"C:\\Videos\\OBS") && !wcscmp(t2, L"D:\\"));
    T(path_within(L"C:\\Videos\\Rekodr\\Clips", L"C:\\Videos") && path_within(L"C:\\Videos", L"C:\\Videos\\"));
    T(!path_within(L"C:\\Videos2", L"C:\\Videos") && !path_within(L"C:\\Videos", L"C:\\Videos\\Rekodr"));
    {
        // A drive's root gets no second separator, so a folder in it compares equal to the same folder typed out
        Path root = {}, dir = {};
        wcscpy_s(root.s, L"D:\\");
        wcscpy_s(dir.s, L"D:\\Videos");
        T(!wcscmp(path_join(root, L"OBS").s, L"D:\\OBS") && !wcscmp(path_join(dir, L"OBS").s, L"D:\\Videos\\OBS"));
    }
    T(display_hz(59) == 60 && display_hz(119) == 120 && display_hz(144) == 144 && display_hz(60) == 60);
    { // an own sound: 12 s of 8 kHz 8-bit mono, cut to its first 10 s
        static u8 wav[44 + 96000];
        u32 v;
        memcpy(wav, "RIFF", 4), v = sizeof wav - 8, memcpy(wav + 4, &v, 4), memcpy(wav + 8, "WAVEfmt ", 8);
        v = 16, memcpy(wav + 16, &v, 4);
        u16 fmt[2] = {1, 1};
        memcpy(wav + 20, fmt, 4);
        v = 8000, memcpy(wav + 24, &v, 4), memcpy(wav + 28, &v, 4);
        fmt[0] = 1, fmt[1] = 8;
        memcpy(wav + 32, fmt, 4), memcpy(wav + 36, "data", 4);
        v = 96000, memcpy(wav + 40, &v, 4);
        u32 len = 0, data, riff;
        f64 secs = 0;
        T(sound_wav_cut(wav, sizeof wav, &len, &secs) && secs == 12.0 && len == 44 + 80000);
        memcpy(&data, wav + 40, 4), memcpy(&riff, wav + 4, 4);
        T(data == 80000 && riff == len - 8);
        T(!sound_wav_cut(wav + 1, 40, &len, &secs));
        // A test copy plays no sound: a library sound and this own one, both waited on, return at once unplayed
        wchar_t temp[MAX_PATH];
        GetTempPathW(MAX_PATH, temp);
        Path own = {};
        swprintf(own.s, MAX_PATH, L"%srekodr-test-own-%u.wav", temp, GetCurrentProcessId());
        FILE *f = _wfopen(own.s, L"wb");
        if (f) fwrite(wav, 1, len, f), fclose(f);
        u64 t0 = GetTickCount64();
        T(is_test_copy() && !sound_play_pick(0, own, true) && !sound_play_pick(SOUND_OWN, own, true));
        T(GetTickCount64() - t0 < 500 && !sound_heard("mic test Before"));
        DeleteFileW(own.s);
        // Nor does it open a file in another program (this one isn't there, so a missed gate fails to open it)
        Path gone = {};
        swprintf(gone.s, MAX_PATH, L"%srekodr-test-gone-%u.mp4", temp, GetCurrentProcessId());
        T(test_silent() && shell_execute(gone.s, 0, 0, SW_SHOWNORMAL) == 33);
        { // off screen, not even what the user asked for opens (a sign-in's page)
            char was[16] = {};
            bool had = GetEnvironmentVariableA("REKODR_MONITOR", was, sizeof was) > 0;
            SetEnvironmentVariableA("REKODR_MONITOR", "off");
            T(shell_execute(L"https://dash.cloudflare.com/oauth2/auth", 0, 0, SW_SHOWNORMAL, true) == 33);
            SetEnvironmentVariableA("REKODR_MONITOR", had ? was : 0);
        }
        // REKODR_SOUND=1 (the dev window): only a sound the user starts there is heard, never an event's, and not
        // from a process whose window isn't in front (this one has none) or while a driven test runs
        SetEnvironmentVariableA("REKODR_SOUND", "1");
        T(!test_silent() && !sound_heard("x") && !sound_in_front() && !sound_by_user() && !sound_heard("x", true));
        T(!sound_play_pick(0, own, true, true));
        g_driven = true;
        T(!sound_by_user());
        g_driven = false;
        { // a Play not started by the user is silent; one going on from a heard Play stays heard
            static Play pl;
            InitializeSRWLock(&pl.lock);
            play_run(&pl, true);
            T(pl.running && !pl.audible);
            g_play_audible = true;
            play_run(&pl, true, true);
            T(pl.audible);
            play_run(&pl, true);
            T(!pl.audible && !g_play_audible);
            play_run(&pl, false);
        }
        SetEnvironmentVariableA("REKODR_SOUND", 0);
        T(test_silent() && !sound_by_user());
    }

    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-watch-%u", temp, GetCurrentProcessId());
    Path watch = path_join(root, L"Videos"), save = path_join(watch, L"Rekodr"), game = path_join(watch, L"Some Game");
    auto put = [](const Path &dir, const wchar_t *name) {
        SHCreateDirectoryExW(0, dir.s, 0);
        FILE *f = _wfopen(path_join(dir, name).s, L"wb");
        if (f) { fputs("x", f); fclose(f); }
    };
    put(save_clips_dir(save, 2026), L"ours.mp4");
    put(watch, L"obs.mkv");
    put(watch, L"notes.txt");
    put(game, L"sp.mp4");
    Path empty = path_join(watch, L"Empty Game");
    SHCreateDirectoryExW(0, empty.s, 0);
    LibNames names;
    str_set(names.clips, SAVE_NAME_DEFAULT);
    str_set(names.sessions, SAVE_NAME_DEFAULT);
    lib_scan(save, path_join(root, L"cache"), names, path_join(root, L"buffer"), &watch, 1);
    { // a folder with no videos yet is watched too
        bool held = false;
        for (i32 i = 0; i < (i32)g_lib_dir_count; i++) held |= !_wcsicmp(g_lib_dirs[i].path.s, empty.s) && g_lib_dirs[i].live;
        T(held);
    }
    i32 n = g_lib.item_count, ours = 0, obs = -1, sp = -1;
    for (i32 i = 0; i < n; i++) {
        const LibItem &it = g_lib.items[i];
        if (!strcmp(it.name, "ours")) ours += !it.dir;
        if (!strcmp(it.name, "obs")) obs = i;
        if (!strcmp(it.name, "sp")) sp = i;
    }
    T(n == 3 && ours == 1 && obs >= 0 && sp >= 0);
    if (obs >= 0 && sp >= 0) {
        T(!wcscmp(lib_file_path(save, g_lib.items[sp]).s, path_join(game, L"sp.mp4").s));
        T(!wcscmp(lib_file_path(save, g_lib.items[obs]).s, path_join(watch, L"obs.mkv").s));
        T(!strcmp(g_lib.items[sp].info.game, "Some Game") && g_lib.items[sp].kind == LIB_CLIPS);
        // another app's clips keep their edits apart: from a Rekodr clip of the same name, and from each other
        LibItem own = {}, other = g_lib.items[sp];
        str_set(own.name, "sp");
        other.dir = g_lib.items[obs].dir;
        Path e_own = lib_edit_path(own), e_sp = lib_edit_path(g_lib.items[sp]), e_other = lib_edit_path(other);
        T(wcscmp(e_own.s, e_sp.s) && wcscmp(e_sp.s, e_other.s) && wcscmp(e_own.s, e_other.s));
        T(wcsstr(e_sp.s, L"\\sp.") && !wcscmp(e_sp.s + wcslen(e_sp.s) - 5, L".rkdr"));
    }
    g_lib.item_count = 0;
    { // the watch thread sees a file added in a watched folder, then closes its watches at the end
        if (!g_lib_watch.wake) g_lib_watch.wake = CreateEventW(0, FALSE, FALSE, 0);
        if (!g_lib_watch.thread) g_lib_watch.thread = thread_start(lib_watch_thread, 0);
        InterlockedExchange(&g_lib_watch.fired, 0);
        InterlockedExchange(&g_lib_watch.sync, 1);
        SetEvent(g_lib_watch.wake);
        bool fired = false;
        for (i32 i = 0; i < 40 && !fired; i++) {
            wchar_t name[32];
            swprintf(name, COUNT(name), L"new%d.mp4", i);
            put(empty, name);
            SetEvent(g_lib_watch.wake);
            Sleep(50);
            fired = InterlockedExchange(&g_lib_watch.fired, 0) != 0;
        }
        T(fired);
        library_stop();
        T(!g_lib_watch.thread);
        g_lib_watch.quit = 0;
    }

    SHFILEOPSTRUCTW op = {};
    wchar_t dbl[MAX_PATH + 2] = {};
    wcscpy_s(dbl, MAX_PATH, root.s);
    op.wFunc = FO_DELETE;
    op.pFrom = dbl;
    op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}

static bool remove_tree(const Path &dir);

// The webcam's capture, from a test picture in place of a camera: the Options picture alone, then a recording.
TEST(test_webcam)
{
    char opts[256];
    T(!strcmp(cam_encoder(VENDOR_NVENC, opts, sizeof opts), "h264_nvenc") && strstr(opts, "cq=26") &&
      strstr(opts, "bf=0 g=60"));
    T(!strcmp(cam_encoder(VENDOR_CPU, opts, sizeof opts), "libx264") && strstr(opts, "sc_threshold=0"));
    char graph[512];
    cam_graph(false, graph, sizeof graph);
    T(strstr(graph, "scale=256:144") && !strstr(graph, "[rec]"));

    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path buffer = {};
    swprintf(buffer.s, MAX_PATH, L"%srekodr-test-cam-%u", temp, GetCurrentProcessId());
    const char *src = "testsrc2=size=640x480:rate=30,realtime";
    static CamRun r;
    wchar_t run[64];
    T(cam_attach(false));
    u64 seq0 = g_cam->pic_seq;
    T(cam_open(&r, "lavfi", src, false, VENDOR_CPU, buffer, run) && !run[0]);
    for (i32 i = 0; i < 100 && g_cam->pic_seq < seq0 + 3; i++) Sleep(20);
    T(g_cam->pic_seq >= seq0 + 3 && !r.ended);
    T(g_cam->pic[CAM_PW * CAM_PH / 2] != 0); // a picture, not black
    cam_close(&r);
    T(GetFileAttributesW(path_join(buffer, L"cam").s) == INVALID_FILE_ATTRIBUTES);

    i64 before = now_us();
    T(cam_open(&r, "lavfi", src, true, VENDOR_CPU, buffer, run) && run[0]);
    Path dir = path_join(path_join(buffer, L"cam"), run);
    char *list = 0;
    for (i32 i = 0; i < 200 && !r.ended && !(list && strstr(list, "v_00001.mkv,")); i++) {
        free(list);
        Sleep(50);
        list = read_file(path_join(dir, L"list.csv").s, 0);
    }
    T(!r.ended && !r.error[0]);
    cam_close(&r);
    T(list && strstr(list, "v_00000.mkv,") && strstr(list, "v_00001.mkv,"));
    free(list);
    char *anchor = read_file(path_join(dir, L"anchor.txt").s, 0);
    i64 at = anchor ? _atoi64(anchor) : 0;
    T(at >= before && at < before + 2000000);
    free(anchor);
    char *size = read_file(path_join(dir, L"size.txt").s, 0);
    T(size && !strcmp(size, "640 480"));
    free(size);
    static MediaProbe p;
    char err[256];
    T(media_probe(path_join(dir, L"v_00000.mkv"), &p, err, sizeof err) && p.stream_count == 1 &&
      !strcmp(p.streams[0].codec, "h264") && p.streams[0].width == 640 && p.streams[0].height == 480 &&
      fabs(p.duration - SEGMENT_SECS) < 0.1);

    // A camera that can't be opened ends with why
    {
        AsRealCopy real;
        T(cam_open(&r, "lavfi", "nosuchfilter", false, VENDOR_CPU, buffer, run));
    }
    for (i32 i = 0; i < 100 && !r.ended; i++) Sleep(20);
    T(r.ended && strstr(r.error, "opening the camera"));
    cam_close(&r);
    remove_tree(buffer);
}

TEST(test_backup_places)
{
    const char *info = "{\"personal\": {\"path\": \"C:\\\\Users\\\\me\\\\Dropbox\", \"host\": 1, \"is_team\": false},"
                       " \"business\": {\"path\": \"D:\\\\Dropbox (Work)\"}}";
    static char paths[2][MAX_PATH * 3];
    const char *names[2];
    T(backup_dropbox_paths(info, (i64)strlen(info), paths, names) == 2 && !strcmp(paths[0], "C:\\Users\\me\\Dropbox") &&
      !strcmp(names[0], "Dropbox") && !strcmp(paths[1], "D:\\Dropbox (Work)") && !strcmp(names[1], "Dropbox (work)"));
    const char *one = "{\"business\": {\"path\": \"E:\\\\Box\"}}";
    T(backup_dropbox_paths(one, (i64)strlen(one), paths, names) == 1 && !strcmp(names[0], "Dropbox (work)"));
    T(backup_dropbox_paths("{}", 2, paths, names) == 0);

    wchar_t d[MAX_PATH];
    backup_mount_dir(L"g", d, MAX_PATH);
    T(!wcscmp(d, L"G:\\"));
    backup_mount_dir(L"G:", d, MAX_PATH);
    T(!wcscmp(d, L"G:\\"));
    backup_mount_dir(L"G:\\", d, MAX_PATH);
    T(!wcscmp(d, L"G:\\"));
    backup_mount_dir(L"D:\\Google Drive", d, MAX_PATH);
    T(!wcscmp(d, L"D:\\Google Drive"));

    BackupPlace p = {};
    wcscpy_s(p.dir.s, L"G:\\My Drive");
    T(!wcscmp(backup_place_target(p).s, L"G:\\My Drive\\" APP_NAME));
    wcscpy_s(p.dir.s, L"N:\\");
    T(!wcscmp(backup_place_target(p).s, L"N:\\" APP_NAME));
}

// Backup's plan: Data, then the newest clips, then the newest sessions, up to the cap; past it the oldest sessions go
// first, then the oldest clips. A clip gone from the save folder stays 30 days; a session it let go stays while it
// fits. Fresh files and unwanted sessions aren't copied.
TEST(test_backup_plan)
{
    const i64 DAY = 24ll * 3600 * 10000000, now = 400 * DAY;
    const u64 GB = BACKUP_GB;
    static BackupFile f[8];
    auto file = [&](i32 i, const wchar_t *rel, u8 kind, u64 gb, i64 age_days, bool src, bool bk) {
        BackupFile &e = f[i];
        e = {};
        wcscpy_s(e.rel, rel);
        e.kind = kind;
        e.size = gb * GB;
        e.bk_size = bk ? e.size : 0;
        e.written = now - age_days * DAY;
        e.at_src = src;
        e.at_bk = bk;
        e.newer = src && !bk;
    };
    auto at = [&](const wchar_t *rel) -> BackupFile & {
        for (BackupFile &e : f)
            if (!wcscmp(e.rel, rel)) return e;
        return f[0];
    };
    file(0, L"Data\\a.rkdr", BK_DATA, 0, 50, true, false);
    file(1, L"Clips\\new", BK_CLIP, 10, 1, true, false);
    file(2, L"Clips\\old", BK_CLIP, 10, 9, true, true);
    file(3, L"Sessions\\new", BK_SESSION, 30, 2, true, true);
    file(4, L"Sessions\\old", BK_SESSION, 30, 8, false, true); // the save folder let it go
    file(5, L"Clips\\gone", BK_CLIP, 5, 20, false, true);
    f[5].gone_since = now - 29 * DAY;
    file(6, L"Clips\\long gone", BK_CLIP, 5, 40, false, true);
    f[6].gone_since = now - 30 * DAY;
    file(7, L"Sessions\\fresh", BK_SESSION, 1, 0, true, false);
    f[7].fresh = true;

    // Room for all: only the clip gone 30 days goes, and the fresh session waits
    T(backup_plan(f, 8, 100 * GB, now, true) == 85 * GB);
    T(f[0].kind == BK_DATA && f[1].kind == BK_CLIP && f[1].written > f[2].written);
    T(at(L"Data\\a.rkdr").act == BK_COPY && at(L"Clips\\new").act == BK_COPY && at(L"Clips\\old").act == BK_KEEP);
    T(at(L"Clips\\gone").act == BK_KEEP && at(L"Clips\\long gone").act == BK_DROP);
    T(at(L"Sessions\\old").act == BK_KEEP && at(L"Sessions\\fresh").act == BK_SKIP);
    // Less room: the oldest session, then the other, then the oldest clip; Data stays
    T(backup_plan(f, 8, 60 * GB, now, true) == 55 * GB && at(L"Sessions\\old").act == BK_DROP &&
      at(L"Sessions\\new").act == BK_KEEP);
    T(backup_plan(f, 8, 30 * GB, now, true) == 25 * GB && at(L"Sessions\\new").act == BK_DROP);
    T(backup_plan(f, 8, 20 * GB, now, true) == 20 * GB && at(L"Clips\\gone").act == BK_DROP &&
      at(L"Clips\\old").act == BK_KEEP && at(L"Data\\a.rkdr").act == BK_COPY);
    T(backup_plan(f, 8, 5 * GB, now, true) == 0 && at(L"Clips\\new").act == BK_SKIP && at(L"Clips\\old").act == BK_DROP);
    // Sessions not wanted: one only at the save folder isn't copied; one at the backup stays, however long gone
    BackupFile &sn = at(L"Sessions\\new");
    sn.at_bk = false;
    sn.bk_size = 0;
    sn.newer = true;
    at(L"Sessions\\old").gone_since = now - 100 * DAY;
    T(backup_plan(f, 8, 100 * GB, now, false) == 55 * GB && at(L"Sessions\\new").act == BK_SKIP &&
      at(L"Sessions\\old").act == BK_KEEP);

    // The cap: the player's, else half the room in whole GB, at least 1
    T(backup_default_cap(301 * GB) == 150 * GB && backup_default_cap(GB) == GB);
    T(backup_cap(-1, 400 * GB) == 200 * GB && backup_cap(50, 400 * GB) == 50 * GB);
}

// Backup on folders: clips by default, sessions when asked, never fresh or .part files; a deleted clip is listed in
// Deleted.txt and goes 30 days on; past the cap the oldest session goes first; a measure changes nothing.
TEST(test_backup)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-backup-%u", temp, GetCurrentProcessId());
    Path from = path_join(root, L"from"), to = path_join(root, L"to");
    auto put = [](const Path &dir, const wchar_t *name, const char *text, i64 age_s) {
        SHCreateDirectoryExW(0, dir.s, 0);
        Path p = path_join(dir, name);
        FILE *f = _wfopen(p.s, L"wb");
        if (f) { fputs(text, f); fclose(f); }
        HANDLE h = CreateFileW(p.s, FILE_WRITE_ATTRIBUTES, 0, 0, OPEN_EXISTING, 0, 0);
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        u64 t = (((u64)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - (u64)age_s * 10000000;
        ft.dwLowDateTime = (DWORD)t;
        ft.dwHighDateTime = (DWORD)(t >> 32);
        SetFileTime(h, 0, 0, &ft);
        CloseHandle(h);
    };
    auto has = [](const Path &p) { return GetFileAttributesW(p.s) != INVALID_FILE_ATTRIBUTES; };
    auto run = []() {
        g_backup.error[0] = 0;
        g_backup.done = g_backup.total = g_backup.failed = g_backup.dropped = 0;
        g_backup.before = g_backup.state;
        backup_thread(0);
    };
    Path ses = save_sessions_dir(from, 2026), clips = save_clips_dir(from, 2026);
    Path bses = save_sessions_dir(to, 2026), bclips = save_clips_dir(to, 2026);
    put(ses, L"a.mp4", "a", 3600);
    put(ses, L"fresh.mp4", "f", 10); // still being written, maybe
    put(ses, L"b.mp4.part", "p", 3600);
    put(clips, L"c.mp4", "c", 3600);
    put(save_source_dir(from, 2026), L"d.mp4", "d", 3600);
    put(save_data_dir(from), L"a.session.txt", "r", 3600);
    put(save_data_dir(from), L"c.rkdr", "e", 3600);
    put(bses, L"old.mp4", "o", 7200);     // a session the save folder let go
    put(bclips, L"gone.mp4", "g", 7200);  // a clip deleted from the save folder

    g_backup.from = from;
    g_backup.to = to;
    g_backup.sessions = false;
    g_backup.cap_gb = -1;
    g_backup.measure_only = false;
    g_backup.state = BACKUP_IDLE;
    InitializeCriticalSection(&g_backup.lock);
    run();
    T(g_backup.state == BACKUP_DONE && g_backup.done == 4 && g_backup.total == 4 && !g_backup.dropped);
    T(has(path_join(bclips, L"c.mp4")) && has(path_join(save_source_dir(to, 2026), L"d.mp4")));
    T(has(path_join(save_data_dir(to), L"a.session.txt")) && !has(path_join(bses, L"a.mp4")));
    T(has(path_join(bses, L"old.mp4")) && has(path_join(bclips, L"gone.mp4")));
    T(g_backup.used[BK_DATA] == 2 && g_backup.used[BK_CLIP] == 3 && g_backup.used[BK_SESSION] == 1 && g_backup.last_us > 0);
    char line[256] = "";
    Path ledger = path_join(to, BACKUP_LEDGER);
    if (FILE *lf = _wfopen(ledger.s, L"rb")) {
        if (!fgets(line, sizeof line, lf)) line[0] = 0;
        fclose(lf);
    }
    T(strstr(line, " Clips\\2026\\gone.mp4") != 0);

    // Sessions too: a.mp4, not the fresh one nor the .part
    g_backup.sessions = true;
    run();
    T(g_backup.done == 1 && has(path_join(bses, L"a.mp4")) && !has(path_join(bses, L"fresh.mp4")) &&
      !has(path_join(bses, L"b.mp4.part")));

    // Thirty days on, the deleted clip goes; the session the save folder let go stays
    if (FILE *lf = _wfopen(ledger.s, L"wb")) {
        fprintf(lf, "%lld Clips\\2026\\gone.mp4\n", (long long)(backup_now_100ns() - BACKUP_KEEP_GONE_100NS - 10000000));
        fclose(lf);
    }
    run();
    T(g_backup.dropped == 1 && !has(path_join(bclips, L"gone.mp4")) && has(path_join(bses, L"old.mp4")));

    // A measure only reads, whatever the cap
    g_backup.cap_gb = 4.5e-9f; // 4 bytes
    g_backup.measure_only = true;
    LONG was = g_backup.state;
    run();
    T(g_backup.state == was && has(path_join(bses, L"old.mp4")) && has(path_join(bses, L"a.mp4")));
    g_backup.measure_only = false;
    // 5 bytes: Data (2) and both clips fit, then the newer session; the older one goes
    g_backup.cap_gb = 5.5e-9f;
    run();
    T(has(path_join(bses, L"a.mp4")) && !has(path_join(bses, L"old.mp4")) && g_backup.used[BK_SESSION] == 1);
    // 4 bytes: the other session too, the clips stay
    g_backup.cap_gb = 4.5e-9f;
    run();
    T(!has(path_join(bses, L"a.mp4")) && has(path_join(bclips, L"c.mp4")) && g_backup.used[BK_SESSION] == 0);

    T(backup_same_folder(from, from) && !backup_same_folder(from, to));
    DeleteCriticalSection(&g_backup.lock);
    g_backup.state = BACKUP_IDLE;
    g_backup.sessions = false;
    g_backup.cap_gb = -1;

    SHFILEOPSTRUCTW op = {};
    wchar_t dbl[MAX_PATH + 2] = {};
    wcscpy_s(dbl, MAX_PATH, root.s);
    op.wFunc = FO_DELETE;
    op.pFrom = dbl;
    op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}

// The perf object of the daily stats: percentiles and bands, and an object that's small and has only numbers, on/off,
// fixed choices and hardware model names: no path, no user name. Its hardware part is this PC's.
TEST(test_perf_report)
{
    i32 v[] = {50, 10, 40, 20, 30};
    T(perf_pct(v, 5, 50) == 30 && perf_pct(v, 5, 95) == 50 && perf_pct(v, 1, 95) == 50 && perf_pct(v, 0, 50) == -1);
    static const f64 b[] = {10, 20};
    static const char *const names[] = {"a", "b", "c"};
    T(!strcmp(perf_band(5, b, names, 2), "a") && !strcmp(perf_band(10, b, names, 2), "b") &&
      !strcmp(perf_band(99, b, names, 2), "c"));
    static PerfState st;
    st = {};
    st.counts[PERF_SAVES_HOTKEY] = 2;
    st.counts[PERF_HANGS] = 1;
    st.v[PERF_SAVE_SHORT][0] = 1200, st.v[PERF_SAVE_SHORT][1] = 2400, st.n[PERF_SAVE_SHORT] = 2;
    st.v[PERF_UPLOAD][0] = 300, st.n[PERF_UPLOAD] = 1; // 30 MB/s
    st.v[PERF_CLIP_S][0] = 45, st.n[PERF_CLIP_S] = 1;
    static char out[3072];
    perf_json(st, out, sizeof out);
    T(out[0] == '{' && out[strlen(out) - 1] == '}' && strlen(out) < 1500);
    T(strstr(out, "\"chroma\":\"420\"") && strstr(out, "\"saves_hotkey\":2") && strstr(out, "\"hangs\":1") &&
      strstr(out, "\"save_short_ms\":[1200,2400,2]") && strstr(out, "\"play_ms\":[-1,-1,0]") &&
      strstr(out, "\"upload_mbs\":\"20-50\"") && strstr(out, "\"clip_s\":\"30-60\"") && strstr(out, "\"cpu\":\"") &&
      strstr(out, "\"monitors\":["));
    char user[128] = "";
    GetEnvironmentVariableA("USERNAME", user, sizeof user);
    T(!strchr(out, '\\') && (!user[0] || !strstr(out, user)));
}

// Telemetry: the report and feedback bodies are the JSON the service takes, and feedback is cut to its limit.
TEST(test_telemetry)
{
    static char out[8192];
    StatCounts c = {3, 1, 2, 4, 5};
    tel_stats_json(c, 0, 0, "", out, sizeof out);
    T(strstr(out, "\"version\":\"" REKODR_VERSION "\"") && strstr(out, "\"clips\":3,\"saves\":1,\"shares\":2,\"links\":4,\"strain\":5,\"games\":[]}"));
    // With sharing set up, the clip page Worker's version
    {
        char account[sizeof g_app.config.r2_account];
        str_set(account, g_app.config.r2_account);
        str_set(g_app.config.r2_account, "0123456789abcdef");
        tel_stats_json(c, 0, 0, "", out, sizeof out);
        str_set(g_app.config.r2_account, account);
        T(strstr(out, "\"games\":[],\"worker\":\"") && !strstr(out, "0123456789abcdef"));
    }
    // Per game: minutes to the nearest 15, the most played first, at most TEL_GAMES_SENT; one with nothing to
    // show waits
    T(tel_minutes(0) == 0 && tel_minutes(449) == 0 && tel_minutes(450) == 15 && tel_minutes(5400) == 90 && tel_minutes(6300) == 105);
    static TelGame games[TEL_GAMES], picked[TEL_GAMES_SENT];
    games[0] = {"d1", 1000, 0};
    games[1] = {"d2", 60, 0};   // under 7.5 minutes and no clips: not yet
    games[2] = {"s9", 60, 2};   // no minutes but clips
    games[3] = {"d3", 5400, 4};
    i32 n = tel_games_pick(games, 4, picked);
    T(n == 3 && !strcmp(picked[0].key, "d3") && !strcmp(picked[1].key, "d1") && !strcmp(picked[2].key, "s9"));
    tel_stats_json(c, picked, n, "", out, sizeof out);
    T(strstr(out, "\"games\":[{\"key\":\"d3\",\"minutes\":90,\"clips\":4},{\"key\":\"d1\",\"minutes\":15,\"clips\":0},"
                  "{\"key\":\"s9\",\"minutes\":0,\"clips\":2}]}"));
    for (i32 i = 0; i < TEL_GAMES; i++) {
        games[i] = {};
        snprintf(games[i].key, sizeof games[i].key, "d%d", i);
        games[i].secs = 900 * (i + 1);
    }
    n = tel_games_pick(games, TEL_GAMES, picked);
    T(n == TEL_GAMES_SENT && !strcmp(picked[0].key, "d63") && !strcmp(picked[TEL_GAMES_SENT - 1].key, "d34"));
    // Settings: plain values, and for personal ones only whether they changed; never a path, key or name
    {
        static Config d, s;
        config_defaults(&d, g_app.paths);
        s = d;
        tel_settings_json(s, d, out, sizeof out);
        T(out[0] == '{' && strstr(out, "\"fps\":60,") && strstr(out, "\"codec\":\"h264\"") && strstr(out, "\"draw_mouse\":true") &&
          strstr(out, "\"hotkey_changed\":false") && strstr(out, "\"save_dir_changed\":false") && strstr(out, "\"r2_set\":false,") && strstr(out, "\"uploaders_set\":false}"));
        i32 names = 0;
        for (const char *p = out; *p; p++) names += *p == ':';
        T(names == 70);
        swprintf(s.save_dir.s, MAX_PATH, L"D:\\Secret Folder");
        str_set(s.hotkeys[0].keys.s, "Ctrl+F9");
        str_set(s.sgdb_key, "abcdef0123456789");
        str_set(s.r2_account, "0123456789abcdef");
        str_set(s.codec.s, "typed by hand");
        s.bitrate_mbps = 34.6f;
        tel_settings_json(s, d, out, sizeof out);
        T(strstr(out, "\"save_dir_changed\":true") && strstr(out, "\"hotkey_changed\":true") && strstr(out, "\"sgdb_key_set\":true") &&
          strstr(out, "\"r2_set\":true") && strstr(out, "\"bitrate_mbps\":35,") && !strstr(out, "codec"));
        T(!strstr(out, "Secret") && !strstr(out, "Ctrl") && !strstr(out, "abcdef") && !strstr(out, "\\"));
    }
    tel_feedback_json("0.4.0-ABCDEF", 1, "  it \"works\"\n", out, sizeof out);
    T(!strcmp(out, "{\"id\":\"0.4.0-ABCDEF\",\"version\":\"" REKODR_VERSION
                   "\",\"kind\":\"idea\",\"text\":\"it \\\"works\\\"\"}"));
    static char longer[3000];
    memset(longer, 'a', sizeof longer - 1);
    ((u8 *)longer)[FB_TEXT_MAX - 1] = 0xc3; // a two-byte character across the limit is dropped whole
    ((u8 *)longer)[FB_TEXT_MAX] = 0xa9;
    tel_feedback_json("0.4.0-ABCDEF", 0, longer, out, sizeof out);
    const char *t = strstr(out, "\"text\":\"") + 8;
    T((i32)(strrchr(out, '"') - t) == FB_TEXT_MAX - 1);
    // Send waits a minute after a send
    T(feedback_wait_left(0, 5000) == 0);                           // nothing sent yet
    T(feedback_wait_left(1000, 1000) == 1);                        // just sent
    T(fabsf(feedback_wait_left(1000, 31000) - 0.5f) < 0.001f);     // half way
    T(feedback_wait_left(1000, 60999) > 0 && feedback_wait_left(1000, 61000) == 0);
    T(feedback_wait_left(5000, 1000) == 0);                        // a clock before the send
    // An art report: the game's key and name and the note, nothing about the player
    tel_art_json("0.4.0-ABCDEF", "d123", "Game \"X\"", "  too dark\n", out, sizeof out);
    T(!strcmp(out, "{\"id\":\"0.4.0-ABCDEF\",\"version\":\"" REKODR_VERSION
                   "\",\"key\":\"d123\",\"name\":\"Game \\\"X\\\"\",\"note\":\"too dark\"}"));
    memset(longer, 'b', 300);
    longer[300] = 0;
    tel_art_json("0.4.0-ABCDEF", "s1", "G", longer, out, sizeof out);
    t = strstr(out, "\"note\":\"") + 8;
    T((i32)(strrchr(out, '"') - t) == ART_NOTE_MAX);
}

// The GPU report: armed by a monitor on a second GPU or an encoder giving way, a minute of play counted, and its
// fields and log line say what was used; nothing goes before a minute, and it goes once. It keeps the one look at
// each GPU, so Options using that look up doesn't make it start another.
TEST(test_gpu_report)
{
    auto keep = g_gpur;
    LONG state = g_sysinfo.state;
    static char gpus[sizeof g_sysinfo.gpus];
    str_set(gpus, g_sysinfo.gpus);
    g_gpur = {};
    g_sysinfo.state = SYSINFO_DONE;
    str_set(g_sysinfo.gpus, "GPU 0: Intel(R) UHD Graphics (8086:9bc4), driver 31.0, 128 MB, 1 monitor\n"
                            "GPU 1: NVIDIA GeForce RTX 3060 Laptop GPU (10de:2520), driver 32.0, 6000 MB, "
                            "0 monitors\n");
    T(gpu_report_gpus() == 0); // no look taken yet
    gpu_report_started("h264_nvenc", "wgc", 2, "auto", false);
    T(g_gpur.armed && g_gpur.gpu == 2 && gpu_report_gpus() == 2);
    g_sysinfo.state = SYSINFO_IDLE; // Copy system info used the look and let it go
    gpu_report_tick();
    T(g_sysinfo.state == SYSINFO_IDLE && gpu_report_gpus() == 2);
    gpu_report_pace("10000|10000|598|2");
    gpu_report_pace("10000|10000|600|0");
    gpu_report_fallback("h264_amf failed 3 times (no device); recording with h264_nvenc");
    T(g_gpur.gave_way && g_gpur.frames == 1198 && g_gpur.drops == 2);
    static char json[4096], line[1024];
    gpu_report_text(json, sizeof json, line, sizeof line);
    T(strstr(json, "\"tag\":\"multi-GPU\"") && strstr(json, "\"monitor_gpu\":1") && strstr(json, "\"gpu_count\":2"));
    T(strstr(json, "\"encoder\":\"h264_nvenc\"") && strstr(json, "\"gave_way\":true") && strstr(json, "\"fps\":59.9"));
    T(strstr(json, "\"dropped\":2") && strstr(json, "\"first_save\":\"none yet\"") && !strchr(json, '\n'));
    T(strstr(line, "2 GPUs, the recorded monitor on GPU 1, encoder h264_nvenc (picked), one gave way: h264_amf"));
    gpu_report_tick(); // not a minute yet: nothing sent
    T(!g_gpur.done);
    g_gpur.started -= GPU_REPORT_LATEST_MS;
    gpu_report_tick();
    T(g_gpur.done);
    // One GPU and Windows' software renderer, the encoder as set and no fallback: nothing to report
    g_gpur = {};
    g_sysinfo.state = SYSINFO_DONE;
    str_set(g_sysinfo.gpus, "GPU 0: NVIDIA GeForce RTX 4070 (10de:2786), driver 32.0, 12000 MB, 2 monitors\n"
                            "GPU 1: Microsoft Basic Render Driver (Microsoft 1414:008c), driver unknown, 0 MB, "
                            "0 monitors, Windows' software renderer\n");
    gpu_report_started("h264_nvenc", "wgc", 0, "h264_nvenc", false);
    g_gpur.started -= GPU_REPORT_LATEST_MS;
    T(gpu_report_gpus() == 1);
    gpu_report_tick();
    T(!g_gpur.armed && !g_gpur.done);
    str_set(g_sysinfo.gpus, gpus);
    g_sysinfo.state = state;
    g_gpur = keep;
}

// A game coming to the front: what plays keeps playing (the Timeline's play isn't stopped), and the decoder pool goes
// quiet; when it leaves, the pool comes back
TEST(test_game_front_keeps_playing)
{
    Timeline &tl = g_app.timeline;
    char env[8] = {};
    bool had = GetEnvironmentVariableA("REKODR_TEST_GAME_FRONT", env, sizeof env) > 0;
    bool front = g_app.ui.game_front, quiet = g_scrub_quiet, range = tl.play_range;
    static char row[sizeof tl.row_play];
    str_set(row, tl.row_play);
    g_app.ui.game_front = false;
    tl.play_range = true;
    str_set(tl.row_play, "save.mp4");
    SetEnvironmentVariableA("REKODR_TEST_GAME_FRONT", "1");
    Sleep(260); // the tick looks four times a second
    ui_game_front_tick();
    T(g_app.ui.game_front && g_scrub_quiet);
    T(tl.play_range && !strcmp(tl.row_play, "save.mp4"));
    SetEnvironmentVariableA("REKODR_TEST_GAME_FRONT", "0");
    Sleep(260);
    ui_game_front_tick();
    T(!g_app.ui.game_front && !g_scrub_quiet);
    SetEnvironmentVariableA("REKODR_TEST_GAME_FRONT", had ? env : 0);
    g_app.ui.game_front = front;
    g_scrub_quiet = quiet;
    tl.play_range = range;
    str_set(tl.row_play, row);
}

// Crash reports: a log line loses the player's folder, paths, links, quoted text and account IDs, and the lines
// that carry names are left out; the body has the report's facts, those lines and the dump in base64.
TEST(test_crash_reports)
{
    char out[512];
    const char *prof = "C:\\Users\\Someone";
    T(!crash_scrub_line("[2026-11-20 22:45:37.574 t34340] library: renamed \"my clip\"", prof, out, sizeof out));
    T(!crash_scrub_line("share: link for x", prof, out, sizeof out));
    T(!crash_scrub_line("[2026-11-20 22:45:37.574] record library: x", prof, out, sizeof out));
    T(crash_scrub_line("[2026-11-20 22:45:37.574] export 12: ffmpeg.exe ended with 0", prof, out, sizeof out) &&
      !strcmp(out, "export 12: ffmpeg.exe ended with 0"));
    T(crash_scrub_line("[2026-11-20 22:45:37.574 t34340] game: C:\\Users\\Someone\\Games\\x.exe started", prof, out, sizeof out) &&
      !strcmp(out, "game: %USERPROFILE%\\Games\\x.exe started"));
    T(crash_scrub_line("open D:\\Clips\\My clip.mp4, failed (5)", prof, out, sizeof out) && !strcmp(out, "open <path>, failed (5)"));
    T(crash_scrub_line("fetch https://a.example/c?d=1 done", prof, out, sizeof out) && !strcmp(out, "fetch <url> done"));
    T(crash_scrub_line("window \"Secret title\" exe 'game.exe'", prof, out, sizeof out) && !strcmp(out, "window \"<text>\" exe 'game.exe'"));
    T(crash_scrub_line("user 76561198000000000 ok, 1080p 60 fps", prof, out, sizeof out) && !strcmp(out, "user <id> ok, 1080p 60 fps"));
    T(crash_scrub_line("proc discord-someone-222222222222222222.exe 12-34", prof, out, sizeof out) && !strcmp(out, "proc discord-<id>.exe 12-34"));
    T(crash_scrub_line("short\r\n", prof, out, 4) && !strcmp(out, "sho"));
    // Base64
    base64((const u8 *)"Man", 3, out);
    T(!strcmp(out, "TWFu"));
    base64((const u8 *)"Ma", 2, out);
    T(!strcmp(out, "TWE="));
    base64((const u8 *)"M", 1, out);
    T(!strcmp(out, "TQ=="));
    const u8 ff[] = {0xfb, 0xff};
    base64(ff, 2, out);
    T(!strcmp(out, "+/8="));
    base64(ff, 2, out, true);
    T(!strcmp(out, "-_8"));
    // The body
    char *b = crash_body("0.4.0-ABCDEF", "kind crash\ncode 0xc0000005\nwhere rekodr.exe+0x1a2b\nuptime 42\nlog\n"
                         "[2026-11-20 22:45:37.574 t1] library: x\ngame: \"Title\"\n", (const u8 *)"abc", 3, prof, "26300");
    T(b && strstr(b, "{\"id\":\"0.4.0-ABCDEF\",\"version\":\"" REKODR_VERSION
                     "\",\"windows\":\"26300\",\"kind\":\"crash\",\"code\":\"0xc0000005\","
                     "\"where\":\"rekodr.exe+0x1a2b\",\"uptime\":42,\"log\":\"game: \\\"<text>\\\"\\u000a\",\"dump\":\"YWJj\"}"));
    free(b);
    b = crash_body("0.4.0-ABCDEF", "kind hang\ncode 0x00000000\nwhere \nuptime 7\nlog\n", (const u8 *)"", 0, prof, "1");
    T(b && strstr(b, "\"kind\":\"hang\"") && strstr(b, "\"where\":\"\",\"uptime\":7,\"log\":\"\",\"dump\":\"\"}"));
    free(b);
    T(!crash_body("0.4.0-ABCDEF", "not a report", (const u8 *)"", 0, prof, "1"));
    // The log's last lines
    wchar_t temp[MAX_PATH], path[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(path, MAX_PATH, L"%lsrekodr-tail-%u.txt", temp, GetCurrentProcessId());
    FILE *f = _wfopen(path, L"wb");
    fputs("a\nb\nc\nd\ne\n", f);
    fclose(f);
    T(diag_file_tail(path, 2, out, sizeof out) == 4 && !strcmp(out, "d\ne\n"));
    T(diag_file_tail(path, 10, out, 6) == 4 && !strcmp(out, "d\ne\n")); // the cut first line is dropped
    T(diag_file_tail(path, 10, out, sizeof out) == 10);
    DeleteFileW(path);
    T(diag_file_tail(path, 2, out, sizeof out) == 0 && !out[0]);

    // Every role's log, merged in time order, each stamped line with its role
    Path saved = g_app.paths.local_dir;
    swprintf(g_app.paths.local_dir.s, MAX_PATH, L"%lsrekodr-logs-%u", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.local_dir.s, 0);
    const wchar_t *names[3] = {L"rekodr-native.log", L"record.log", L"export.log"};
    const char *texts[3] = {"[2026-12-06 01:00:00.000] m1\r\n[2026-12-06 01:00:03.000] m2\r\n",
                            "[2026-12-06 01:00:01.000] r1\r\n  at frame\r\n[2026-12-06 01:00:04.000] r2\r\n",
                            "[2026-12-06 01:00:02.000] export 9: e1\r\n"};
    for (i32 i = 0; i < 3; i++) {
        f = _wfopen(path_join(g_app.paths.local_dir, names[i]).s, L"wb");
        fputs(texts[i], f);
        fclose(f);
    }
    static char merged[4096];
    diag_logs_tail(merged, sizeof merged);
    T(!strcmp(merged, "[2026-12-06 01:00:00.000] main m1\r\n[2026-12-06 01:00:01.000] record r1\r\n  at frame\r\n"
                      "[2026-12-06 01:00:02.000] export export 9: e1\r\n[2026-12-06 01:00:03.000] main m2\r\n"
                      "[2026-12-06 01:00:04.000] record r2\r\n"));
    T(diag_logs_tail(merged, 80) < 80 && !strcmp(merged, "[2026-12-06 01:00:04.000] record r2\r\n")); // newest kept
    for (i32 i = 0; i < 3; i++) DeleteFileW(path_join(g_app.paths.local_dir, names[i]).s);
    RemoveDirectoryW(g_app.paths.local_dir.s);
    g_app.paths.local_dir = saved;
}

// Setup codes: deflate and its reading round-trip; SETUP_KEYS follows config_write; a code carries the changed
// settings (secrets as <set>, the user name as <user>), the games and the state, reads back with each default and
// the out-of-range ones marked, and loads into a test copy's settings without the marked ones or the service.
TEST(test_setup_code)
{
    static u8 raw[70000], z[80000], back[70000];
    for (i32 i = 0; i < (i32)sizeof raw; i++) raw[i] = (u8)(i % 7 == 0 ? i * 31 : "settings = value\n"[i % 17]);
    static const i32 lens[] = {0, 1, 5, 300, (i32)sizeof raw};
    for (i32 len : lens) {
        i32 zn = setup_deflate(raw, len, z, sizeof z);
        T(zn > 0 && setup_inflate(z, zn, back, sizeof back) == len && !memcmp(raw, back, len));
    }
    T(setup_inflate((const u8 *)"\xff\xff", 2, back, sizeof back) < 0);
    // The keys, in config_write's order
    static Config d, c;
    config_defaults(&d, g_app.paths);
    char *text = config_text(d);
    T(text != 0);
    i32 at = 0;
    bool in_order = true;
    for (const char *s = text; text && *s;) {
        i32 len = (i32)strcspn(s, "\n");
        const char *eq = (const char *)memchr(s, '=', len);
        if (s[0] != '#' && eq && eq > s + 1) {
            char key[80];
            snprintf(key, sizeof key, "%.*s", (i32)(eq - 1 - s), s);
            bool listed = setup_known_key(key);
            if (listed) {
                while (at < (i32)COUNT(SETUP_KEYS) && strcmp(SETUP_KEYS[at], key)) at++;
                if (at == (i32)COUNT(SETUP_KEYS)) in_order = false;
            }
            if (!listed && !setup_not_setting(key) && strcmp(key, "app")) {
                in_order = false;
                log_line("setup code: %s isn't in SETUP_KEYS", key);
            }
        }
        s += len + (s[len] == '\n');
    }
    T(in_order);
    free(text);
    // A code
    static ScrubKnown k;
    memset(&k, 0, sizeof k);
    strcpy_s(k.user, "Someone");
    { // the scrubber keeps what tells a setup apart and drops what names the player
        char sc[512];
        scrub_text("C:\\Program Files (x86)\\Steam\\steamapps\\common\\Steamworks Shared|C:\\Users\\Someone\\x", k, sc,
                   sizeof sc);
        T(!strcmp(sc, "C:\\Program Files (x86)\\Steam\\steamapps\\common\\Steamworks Shared|C:\\Users\\<user>\\x"));
        scrub_text("NVIDIA 10de:2782, driver 32.0.16.2124, from 192.168.0.67 encoder h264_nvenc id a8Fk29dLq0", k, sc,
                   sizeof sc);
        T(!strcmp(sc, "NVIDIA 10de:2782, driver 32.0.16.2124, from <ip> encoder h264_nvenc id <id>"));
    }
    c = d;
    c.fps = 120;
    c.cq = 60; // past Options' 51
    wcscpy_s(c.save_dir.s, L"C:\\Users\\Someone\\Videos\\Clips");
    strcpy_s(c.sgdb_key, "abcdef0123456789abcdef0123456789");
    strcpy_s(c.r2_bucket, "rekodr-someone");
    str_set(c.clip_names, "{game} {hh}-{mm}");
    c.app_count = 0;
    AppInfo &g = c.apps[c.app_count++];
    g = {};
    str_set(g.exe.s, "cs2.exe");
    str_set(g.name.s, "Counter-Strike 2");
    g.category = CAT_GAME;
    g.rec.fps = 144;
    AppInfo &ap = c.apps[c.app_count++];
    ap = {};
    str_set(ap.exe.s, "notepad.exe");
    ap.category = CAT_APP;
    static char code[8192], out[64 * 1024];
    i32 n = setup_code_make(c, d,
                            "gpu GPU 0: NVIDIA Test (NVIDIA 10de:1234), driver 1.2\n"
                            "monitor 0 1920x1080 144 Hz, recorded\nrecording on\n",
                            k, code, sizeof code);
    char version[24];
    setup_code_version(version, sizeof version);
    T(n > 0 && n == (i32)strlen(code) && !strncmp(code, version, strlen(version)) && code[strlen(version)] == '-');
    T(n < SETUP_CODE_FITS);
    for (const char *p = code + strlen(version) + 1; *p; p++) T(isalnum((u8)*p) || *p == '-' || *p == '_');
    T(setup_code_read(code, d, out, sizeof out));
    T(strstr(out, " fps = 120 (default "));
    T(strstr(out, "!cq = 60 (out of range: Options allows 0 to 51"));
    T(strstr(out, " sgdb_key = <set> (default )"));
    T(strstr(out, " r2_bucket = <set>"));
    T(strstr(out, " save_dir = C:\\Users\\<user>\\Videos\\Clips"));
    T(strstr(out, " clip_names = {game} {hh}-{mm}"));
    T(strstr(out, " app: cs2.exe|game|ask|0|144|") && !strstr(out, "notepad.exe") && strstr(out, " apps known: 2"));
    T(strstr(out, " gpu GPU 0: NVIDIA Test") && strstr(out, " monitor 0 1920x1080 144 Hz, recorded"));
    T(!strstr(out, "Someone") && !strstr(out, "abcdef0123") && !strstr(out, "rekodr-someone"));
    T(!strstr(out, " fps = 30") && !strstr(out, " tooltips =")); // what's at its default isn't in it
    // A conflict: an encoder for a GPU the code doesn't list
    c.cq = d.cq;
    str_set(c.encoder.s, "h264_amf");
    T(setup_code_make(c, d, "gpu GPU 0: NVIDIA Test\n", k, code, sizeof code) &&
      setup_code_read(code, d, out, sizeof out) &&
      strstr(out, "!encoder h264_amf needs an AMD GPU"));
    // Loaded into a test copy
    static char st[32 * 1024];
    T(setup_code_settings(code, st, sizeof st));
    T(strstr(st, "\nfps = 120\n") && strstr(st, "\nclip_names = {game} {hh}-{mm}\n") && !strstr(st, "<"));
    T(strstr(st, "\napp = cs2.exe | cs2.exe | game | ask | 0 | 144 |"));
    T(strstr(st, "\nart_service =\n") && strstr(st, "\nsend_stats = false\n") && strstr(st, "\nsetup_done = true\n"));
    T(!strstr(st, "save_dir") && strstr(st, "\nwatch = none\n") && strstr(st, "\nsound_clip_saved = off\n") &&
      strstr(st, "\ncam_on = false\n"));
    // Copied: a test copy writes the file, in a folder of the test's home here, and leaves the clipboard alone
    Path keep_config = g_app.paths.config_dir;
    wchar_t home[MAX_PATH] = {};
    GetEnvironmentVariableW(L"REKODR_HOME", home, MAX_PATH);
    swprintf(g_app.paths.config_dir.s, COUNT(g_app.paths.config_dir.s), L"%s\\setup-code-test", home);
    T(is_test_copy() && home[0] && setup_code_copy(code));
    char *copied = read_file(setup_code_file().s, 0);
    T(copied && !strcmp(copied, code));
    free(copied);
    DeleteFileW(setup_code_file().s);
    RemoveDirectoryW(g_app.paths.config_dir.s);
    g_app.paths.config_dir = keep_config;
    T(!setup_code_read("0.4.0-notacode!", d, out, sizeof out) && !setup_code_read("nothing", d, out, sizeof out));
    // The length of a real setup's code: REKODR_SETUP_SAMPLE names a copy of a settings.txt (only read)
    wchar_t sample[MAX_PATH];
    if (GetEnvironmentVariableW(L"REKODR_SETUP_SAMPLE", sample, MAX_PATH)) {
        static Paths p;
        p = g_app.paths;
        wcscpy_s(p.settings.s, sample);
        static Config real;
        if (config_load(&real, p)) {
            static ScrubKnown rk;
            setup_known(real, &rk);
            i32 rn = setup_code_make(real, d,
                                     "gpu GPU 0: NVIDIA GeForce RTX 4070 Ti (NVIDIA 10de:2782), driver 32.0.16.2124, "
                                     "11994 MB, 3 monitors\nencoders H.264, HEVC, AV1 (NVENC)\n",
                                     rk, code, sizeof code);
            printf("setup code: a real setup's code is %d characters\n%s\n", rn, code);
            setup_code_read(code, d, out, sizeof out);
            printf("setup code read:\n%s", out);
        }
    }
}

// Edit files: an edit is written as <name>.rkdr whose first line is "rkdr 1"; a file without that line reads as no
// edit. Each old <name>.edit.txt in the Data folder becomes a .rkdr once, the old file deleted: its edit kept, one with
// nothing in it gone, and a .rkdr already there left as it is. One whose .rkdr can't be written (a folder in its way)
// stays, and goes on a later run once it can.
TEST(test_edit_rkdr)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path data = {};
    swprintf(data.s, MAX_PATH, L"%srekodr-test-rkdr-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, data.s, 0);
    auto put = [&](const wchar_t *name, const char *text) {
        if (FILE *f = _wfopen(path_join(data, name).s, L"wb")) {
            fputs(text, f);
            fclose(f);
        }
    };
    auto first_line = [&](const wchar_t *name, char *out, i32 cap) {
        out[0] = 0;
        if (FILE *f = _wfopen(path_join(data, name).s, L"rb")) {
            if (fgets(out, cap, f)) trim(out);
            fclose(f);
        }
    };
    static EditRecord e, r;
    e = {};
    e.height = 720;
    Path fresh = path_join(data, L"New.rkdr");
    edit_write(fresh, e);
    char line[64];
    first_line(L"New.rkdr", line, sizeof line);
    T(!strcmp(line, "rkdr 1"));
    edit_read(fresh, &r);
    T(r.height == 720);
    put(L"Bare.rkdr", "height = 720\n");
    edit_read(path_join(data, L"Bare.rkdr"), &r);
    T(r.height == 0); // no "rkdr 1" line: no edit
    put(L"Later.rkdr", "rkdr 2\nheight = 720\n");
    edit_read(path_join(data, L"Later.rkdr"), &r);
    T(r.height == 0);

    put(L"Clip A.edit.txt", "# Rekodr edit\npiece = 1.000 4.000\npiece = 6.000 9.000 x 0.500\nheight = 720\n");
    put(L"Other.0123456789abcdef.edit.txt", "mode = advanced\nitem = 1 0 0.000 2.000 5.000 0 0 0 0 0 0 0\n");
    put(L"Empty.edit.txt", "# Rekodr edit\n");
    put(L"Both.edit.txt", "height = 1080\n");
    edit_write(path_join(data, L"Both.rkdr"), e);
    put(L"Stuck.edit.txt", "piece = 2.000 3.000\n");
    put(L"Stuck empty.edit.txt", "# Rekodr edit\n");
    Path stuck = path_join(data, L"Stuck.rkdr"), stuck_empty = path_join(data, L"Stuck empty.rkdr");
    CreateDirectoryW(stuck.s, 0); // the write fails: a folder has its name
    CreateDirectoryW(stuck_empty.s, 0);
    T(edit_files_migrate(data) == 5);
    T(path_exists(path_join(data, L"Stuck.edit.txt").s) && !path_exists(path_join(data, L"Stuck empty.edit.txt").s));
    T(!path_exists(path_join(data, L"Stuck.rkdr.tmp").s)); // no half-written file left
    T(edit_files_migrate(data) == 0); // still in the way: still kept
    T(path_exists(path_join(data, L"Stuck.edit.txt").s));
    RemoveDirectoryW(stuck.s);
    RemoveDirectoryW(stuck_empty.s);
    T(edit_files_migrate(data) == 1 && !path_exists(path_join(data, L"Stuck.edit.txt").s));
    edit_read(stuck, &r);
    T(r.piece_count == 1 && r.pieces[0].from == 2);
    T(!path_exists(path_join(data, L"Clip A.edit.txt").s) && !path_exists(path_join(data, L"Empty.edit.txt").s) &&
      !path_exists(path_join(data, L"Other.0123456789abcdef.edit.txt").s) &&
      !path_exists(path_join(data, L"Both.edit.txt").s));
    first_line(L"Clip A.rkdr", line, sizeof line);
    T(!strcmp(line, "rkdr 1"));
    edit_read(path_join(data, L"Clip A.rkdr"), &r);
    T(r.piece_count == 2 && r.pieces[0].from == 1 && r.pieces[1].to == 9 && r.pieces[1].trans == TRANS_CROSS &&
      r.height == 720);
    edit_read(path_join(data, L"Other.0123456789abcdef.rkdr"), &r);
    T(r.mode == EDIT_ADVANCED && r.item_count == 1 && r.items[0].to == 5);
    T(!path_exists(path_join(data, L"Empty.rkdr").s)); // nothing to keep
    edit_read(path_join(data, L"Both.rkdr"), &r);
    T(r.height == 720); // the .rkdr there stays
    T(edit_files_migrate(data) == 0);
    DeleteFileW(stuck.s);

    // The library's paths follow: the edit, and the render note and waveform beside it
    LibItem it = {};
    str_set(it.name, "Clip A");
    T(!wcscmp(wcsrchr(lib_edit_path(it).s, L'\\'), L"\\Clip A.rkdr") &&
      !wcscmp(wcsrchr(lib_render_note_path(it).s, L'\\'), L"\\Clip A.render.txt") &&
      !wcscmp(wcsrchr(lib_wave_path(it).s, L'\\'), L"\\Clip A.wave"));

    const wchar_t *names[] = {L"New.rkdr", L"Bare.rkdr", L"Later.rkdr", L"Clip A.rkdr",
                              L"Other.0123456789abcdef.rkdr", L"Both.rkdr"};
    for (const wchar_t *n : names) DeleteFileW(path_join(data, n).s);
    T(RemoveDirectoryW(data.s));
}

// Charge reports: the scrubber takes out the player's names, the account ID, links, paths, quotes, hosts, files,
// addresses and anything like a key or token, and keeps counts, units and fixed words; the Worker's status keeps its
// shape with "removed" as a count; the log keeps the r2: and share lines since the event, newest first to stay.
TEST(test_charge_reports)
{
    static ScrubKnown k;
    memset(&k, 0, sizeof k);
    strcpy_s(k.account, "0123456789abcdef0123456789abcdef");
    strcpy_s(k.user, "Someone");
    scrub_known_add(&k, "rekodr-clips-ab12");
    scrub_known_url(&k, "https://rekodr.sunnyfox.workers.dev");
    scrub_known_key(&k, "rekodr/Ab3dEfGh1jKlMnOp/clip.mp4");
    scrub_known_add(&k, "Best Clutch Ever");
    scrub_known_path(&k, "D:\\Videos\\Rekodr\\Clips\\Best Clutch Ever.mp4");
    char out[1024];
    auto is = [&](const char *in, const char *want) {
        scrub_text(in, k, out, sizeof out);
        if (strcmp(out, want)) printf("scrub_text: \"%s\" gave \"%s\"\n", in, out);
        return !strcmp(out, want);
    };
    T(is("r2: made the bucket rekodr-clips-ab12", "r2: made the bucket <name>"));
    T(is("r2: links now at https://rekodr.sunnyfox.workers.dev", "r2: links now at <url>"));
    T(is("r2: the workers.dev subdomain is now sunnyfox", "r2: the <name> subdomain is now <name>"));
    T(is("r2: rekodr/Ab3dEfGh1jKlMnOp/clip.mp4 deleted: its share was cancelled",
         "r2: <name> deleted: its share was cancelled"));
    T(is("r2: removed rekodr/Zz9YyXx8WwVv7Uu6/clip.mp4 for room", "r2: removed <name> for room"));
    T(is("r2: link Zz9YyXx8WwVv7Uu6 and QwErTyUiOpAsDfGh", "r2: link <id> and <id>"));
    T(is("share 3: made Best Clutch Ever.mp4 (it went out early)", "share 3: made <name> (it went out early)"));
    T(is("share: too big: Best Clutch Ever", "share: too big: <name>"));
    T(is("share: too big: best clutch ever.", "share: too big: <name>."));
    T(is("r2: account 0123456789abcdef0123456789abcdef ok", "r2: account <account> ok"));
    T(is("r2: account fedcba9876543210fedcba9876543210 ok", "r2: account <id> ok"));
    T(is("r2: from 203.0.113.7:443 and 2001:db8::1, 198.51.100.2", "r2: from <ip> and <ip>, <ip>"));
    T(is("r2: sent X-Amz-Signature=deadbeefdeadbeef12 and abc.DEF_ghi-jkl+mno/pqr==",
         "r2: sent <id> and <name>"));
    T(is("r2: key eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxIn0.c2ln", "r2: key <name>"));
    T(is("r2: token Kq9vT3xLm2Pz8Rw4Yb7Nc1Hd", "r2: token <id>"));
    T(is("r2: picture C:\\Users\\Someone\\x.png not made: no ffmpeg",
         "r2: picture C:\\Users\\<user>\\<file>.png not made: no ffmpeg"));
    T(is("r2: the Worker on tag \"my tag\" is deleted", "r2: the Worker on tag \"<text>\" is deleted"));
    T(is("r2: the domain clips.example.com is back", "r2: the domain <name> is back"));
    T(is("r2: no billing email player@example.com", "r2: no billing email <name>"));
    T(is("r2: user 76561198000000000 ok", "r2: user <id> ok"));
    const char *kept[] = {"r2: job 12: 52428800 bytes in 3.5 s (14.3 MB/s)",
                          "share 4: 1920x1080 60 fps, 8000 kbps, 1080p, 12.5MB, 0xc0000005",
                          "r2: the bucket answered 403 RekodrDayShare", "r2: couldn't write count.txt",
                          "r2: Worker 0.4.0, API 1, 3/5 checks"};
    for (const char *line : kept) T(is(line, line));
    T(is("r2: GET /_s3/rekodr/x: no answer (error 12002)", "r2: GET <name>: no answer (error 12002)"));
    // The Worker's status
    const char *st = "{\"paused\":\"charged\",\"api\":1,\"billing\":{\"cents\":12,\"currency\":\"USD\",\"items\":"
                     "[{\"product\":\"R2 storage\",\"cents\":12}]},"
                     "\"log\":[{\"t\":1765900000,\"op\":\"put\",\"ok\":false,"
                     "\"why\":\"RekodrDayShare\",\"n\":5,\"removed\":[\"rekodr/Ab3dEfGh1jKlMnOp/clip.mp4\",\"x\"]}],"
                     "\"bucket\":\"rekodr-clips-ab12\",\"ok\":true,\"none\":null,\"neg\":-1.5e3,"
                     "\"plays\":[{\"k\":\"rekodr/Ab3dEfGh1jKlMnOp/clip.mp4\",\"m\":3,\"t\":1,\"d\":1},{\"k\":\"y\"}]}";
    Json j = {st, st + strlen(st)};
    char js[1024];
    charge_json(&j, k, js, sizeof js);
    T(!strcmp(js, "{\"paused\":\"charged\",\"api\":1,\"billing\":{\"cents\":12,\"currency\":\"USD\",\"items\":"
                  "[{\"product\":\"R2 storage\",\"cents\":12}]},"
                  "\"log\":[{\"t\":1765900000,\"op\":\"put\",\"ok\":false,"
                  "\"why\":\"RekodrDayShare\",\"n\":5,\"removed\":2}],\"bucket\":\"<name>\",\"ok\":true,\"none\":null,"
                  "\"neg\":-1.5e3,\"plays\":2}"));
    // The log lines since the event
    const char *tail = "[2026-12-16 16:59:59.999] r2: before it\n"
                       "[2026-12-16 17:05:01.123 t44] r2: made the bucket rekodr-clips-ab12\r\n"
                       "[2026-12-16 17:05:02.000] library: renamed Best Clutch Ever\n"
                       "[2026-12-16 17:05:03.000] share 2: done\n";
    char lines[512];
    charge_lines(tail, "2026-12-16 17:00:00", k, lines, sizeof lines);
    T(!strcmp(lines, "17:05:01.123 r2: made the bucket <name>\n17:05:03.000 share 2: done\n"));
    charge_lines(tail, "2026-12-16 17:00:00", k, lines, 60);
    T(!strcmp(lines, "17:05:03.000 share 2: done\n"));
    // The account's hash
    char h1[17], h2[17], h3[17];
    charge_account_hash("salt-a", k.account, h1);
    charge_account_hash("salt-a", k.account, h2);
    charge_account_hash("salt-b", k.account, h3);
    T(strlen(h1) == 16 && !strcmp(h1, h2) && strcmp(h1, h3) && !strstr(h1, "0123456789abcdef"));
    // The body: the log fits the service's 24 KB, the newest lines kept
    static char big[400 * 1024];
    i32 bn = 0;
    for (i32 i = 0; i < 5000; i++)
        bn += snprintf(big + bn, sizeof big - bn, "[2026-12-16 17:%02d:%02d.000] r2: job %d: 100 bytes\n",
                       10 + i / 600, i / 10 % 60, i);
    char *b = charge_body("0.4.0-TEST01", "charged", st, (i64)strlen(st), big, "2026-12-16 17:00:00", k, h1, "26300", 90);
    T(b && strstr(b, "{\"id\":\"0.4.0-TEST01\",") &&
      strstr(b, "\"kind\":\"charge\",\"uptime\":90,\"log\":\"reason charged\\u000aaccount ") &&
      strstr(b, h1) && strstr(b, "\\\"removed\\\":2") && strstr(b, "job 4999: 100 bytes") && !strstr(b, "job 0:") &&
      !strstr(b, "0123456789abcdef0123") && !strstr(b, "rekodr-clips") && !strstr(b, "sunnyfox"));
    if (b) { // the log, its escapes undone, is under the cap
        const char *l = strstr(b, "\"log\":\"") + 7;
        i32 len = 0;
        for (const char *p = l; *p && !(p[0] == '"' && p[1] == '}'); p++, len++)
            if (p[0] == '\\') p += p[1] == 'u' ? 5 : 1;
        T(len <= CHARGE_LOG_MAX);
    }
    free(b);
    b = charge_body("0.4.0-TEST02", "RekodrDayShare", "", 0, "", "2026-12-16 17:00:00", k, h1, "26300", 1);
    T(b && strstr(b, "reason RekodrDayShare\\u000aaccount ") && strstr(b, "worker (no answer)"));
    free(b);
    // Once a stop, at most CHARGE_A_DAY a day and CHARGE_A_MONTH in 30 days
    ChargeFile cf = {};
    i64 now = 1765900000;
    T(charge_may(cf, 111, now));
    cf.stops[0] = 111, cf.sent[0] = now - 60, cf.n = 1;
    T(!charge_may(cf, 111, now) && charge_may(cf, 222, now));
    cf.stops[1] = 222, cf.sent[1] = now - 30, cf.n = 2;
    T(!charge_may(cf, 333, now) && charge_may(cf, 333, now + 24 * 3600));
    for (i32 i = 0; i < CHARGE_A_MONTH; i++) cf.stops[i] = 1000 + i, cf.sent[i] = now - (i + 2) * 24 * 3600;
    cf.n = CHARGE_A_MONTH;
    T(!charge_may(cf, 333, now) && charge_may(cf, 333, now + 40 * 24 * 3600));
}

TEST(test_help_snapshot)
{
    // A help snapshot carries the setup, the log's end and the reports, with none of the player's names in it
    static Config c;
    config_defaults(&c, g_app.paths);
    char user[128] = "";
    const char *slash = 0;
    char profile[MAX_PATH] = "";
    GetEnvironmentVariableA("USERPROFILE", profile, sizeof profile);
    for (const char *p = profile; *p; p++)
        if (*p == '\\') slash = p + 1;
    if (slash) str_set(user, slash);
    T(user[0]);
    swprintf(c.save_dir.s, COUNT(c.save_dir.s), L"%hs\\Videos\\Clips", profile);
    str_set(c.sgdb_key, "abcdef0123456789abcdef0123456789");
    str_set(c.r2_account, "0123456789abcdef0123456789abcdef");
    str_set(c.r2_access_key, "AKIDHELPTEST0123456789");
    str_set(c.r2_public_url, "https://clips.example-player.net");
    c.fps = 120;
    static char log[8192];
    i32 lw = 0;
    lw += snprintf(log + lw, sizeof log - lw, "old line that falls off\n");
    for (i32 i = 0; i < HELP_LOG_LINES - 2; i++) lw += snprintf(log + lw, sizeof log - lw, "line %d\n", i);
    lw += snprintf(log + lw, sizeof log - lw, "share: uploaded %s\\Videos\\Clips\\Ace round.mp4 to "
                   "https://clips.example-player.net/rekodr/AbCdEfGh12345678/clip.mp4?X-Amz-Signature=deadbeef1234 "
                   "from 203.0.113.5 key AKIDHELPTEST0123456789\r\n", profile);
    lw += snprintf(log + lw, sizeof log - lw, "account 0123456789abcdef0123456789abcdef last line\n");
    static char out[HELP_MAX];
    i32 n = help_snapshot(c, log, out, sizeof out);
    T(n > 0 && n < HELP_MAX && (i32)strlen(out) == n);
    static ScrubKnown k0;
    T(strstr(out, "Rekodr " REKODR_VERSION) && strstr(out, "\n[setup code]\n" REKODR_VERSION));
    T(strstr(out, "\nshare: uploaded C:\\Users\\<user>\\Videos\\Clips\\<file>.mp4 to <url> from <ip> key <name>\n"));
    T(strstr(out, "\nfps = 120\n") && strstr(out, "\nsgdb_key = <set>\n"));
    char hk[64];
    scrub_text("Ctrl+Shift+F10 | save 30s", k0, hk, sizeof hk);
    T(!strcmp(hk, "Ctrl+Shift+F10 | save 30s"));
    T(strstr(out, "\n[log, the last ") && !strstr(out, "old line that falls off") && strstr(out, "\nline 0\n"));
    T(strstr(out, "<account> last line\n") && strstr(out, "\n[recent reports]\n"));
    char lower[128];
    str_set(lower, user);
    _strlwr_s(lower);
    static char low[HELP_MAX];
    str_set(low, out);
    _strlwr_s(low);
    T(!strstr(low, lower) && !strstr(out, "Ace round") && !strstr(out, "deadbeef") && !strstr(out, "203.0.113.5"));
    T(!strstr(out, "AKIDHELPTEST") && !strstr(out, "abcdef0123") && !strstr(out, "example-player"));
    T(!strstr(out, "AbCdEfGh12345678") && !strstr(out, "0123456789abcdef"));
    bool ascii = true;
    for (const char *p = out; *p; p++) ascii &= (u8)*p < 0x80;
    T(ascii);
    // An audio device's owner
    static ScrubKnown k;
    memset(&k, 0, sizeof k);
    char dn[256];
    help_device_name("Headphones (Sam's AirPods Pro)", k, dn, sizeof dn);
    T(!strcmp(dn, "Headphones (<name>'s AirPods Pro)"));
    help_device_name("Sam\x92s Buds", k, dn, sizeof dn);
    T(!strcmp(dn, "<name>'s Buds"));
    // Copied as text: a test copy writes the file and leaves the clipboard alone
    Path keep_config = g_app.paths.config_dir;
    wchar_t home[MAX_PATH] = {};
    GetEnvironmentVariableW(L"REKODR_HOME", home, MAX_PATH);
    swprintf(g_app.paths.config_dir.s, COUNT(g_app.paths.config_dir.s), L"%s\\help-test", home);
    T(is_test_copy() && home[0] && text_copy(out, L"help-snapshot.txt"));
    Path f = path_join(g_app.paths.config_dir, L"help-snapshot.txt");
    char *copied = read_file(f.s, 0);
    T(copied && !strcmp(copied, out));
    free(copied);
    DeleteFileW(f.s);
    RemoveDirectoryW(g_app.paths.config_dir.s);
    g_app.paths.config_dir = keep_config;
}

// Odd art: no game is picked at first, and a pick stays on its game when the list is made again in a new order.
TEST(test_art_pick)
{
    const char *keys[] = {"d1", "s2", "d3"};
    T(art_pick_at(keys, 3, "") == -1);
    T(art_pick_at(keys, 3, "s2") == 1);
    const char *later[] = {"s2", "d3", "d1"};
    T(art_pick_at(later, 3, "s2") == 0);
    T(art_pick_at(later, 2, "d1") == -1); // gone from the list
    T(art_pick_at(keys, 0, "d1") == -1);
}

TEST(test_first_run)
{
    f32 gb, keep;
    buffer_for_free(1000, &gb, &keep); // a big drive: the most
    T(gb == 200 && keep == 50);
    buffer_for_free(500, &gb, &keep); // a quarter, in tens
    T(gb == 120 && keep == 50);
    buffer_for_free(60, &gb, &keep); // a small drive keeps less free
    T(gb == 10 && keep == 12);
    buffer_for_free(5, &gb, &keep);
    T(gb == 10 && keep == 1);

    Config c = {};
    T(setup_clip_key(c) < 0);
    str_set(c.hotkeys[0].keys.s, "Alt+F9");
    str_set(c.hotkeys[0].action.s, "timeline");
    str_set(c.hotkeys[1].keys.s, "Alt+F7");
    str_set(c.hotkeys[1].action.s, "save 45s");
    c.hotkey_count = 2;
    T(setup_clip_key(c) == 1);
}

static bool test_has_discord_steam(const FirstApp &a) { return strstr(a.where, "Discord") || strstr(a.where, "Valve"); }
static bool test_has_none(const FirstApp &) { return false; }

TEST(test_ffmpeg_tools_ignored)
{
    // ffplay sorted as a Game in Options is still never one, nor are ffmpeg and ffprobe; javaw keeps its category
    Config c = {};
    AppInfo *ffplay = config_app(&c, "ffplay.exe");
    ffplay->category = CAT_GAME;
    config_app(&c, "javaw.exe")->category = CAT_GAME;
    T(app_category(c, *ffplay) == CAT_IGNORED);
    T(app_category_in(c.apps, c.app_count, c.folders, c.folder_count, "ffplay.exe", "") == CAT_IGNORED);
    T(app_category_in(c.apps, c.app_count, c.folders, c.folder_count, "FFmpeg.exe", "") == CAT_IGNORED);
    T(app_category_in(c.apps, c.app_count, c.folders, c.folder_count, "ffprobe.exe", "") == CAT_IGNORED);
    T(app_category_in(c.apps, c.app_count, c.folders, c.folder_count, "javaw.exe", "") == CAT_GAME);
}

TEST(test_first_apps)
{
    // Only what is installed is added, with its category and name
    Config c = {};
    config_first_apps(&c, test_has_none);
    T(c.app_count == 0);
    config_first_apps(&c, test_has_discord_steam);
    T(c.app_count == 3);
    const AppInfo *discord = 0, *steam = 0, *helper = 0;
    for (i32 i = 0; i < c.app_count; i++) {
        if (!strcmp(c.apps[i].exe.s, "discord.exe")) discord = &c.apps[i];
        if (!strcmp(c.apps[i].exe.s, "steam.exe")) steam = &c.apps[i];
        if (!strcmp(c.apps[i].exe.s, "steamwebhelper.exe")) helper = &c.apps[i];
    }
    T(discord && discord->category == CAT_COMMUNICATION && !strcmp(discord->name.s, "Discord"));
    T(steam && steam->category == CAT_IGNORED && helper && helper->category == CAT_IGNORED);
    // An exe named like Discord's is New like any other
    T(app_category_in(c.apps, c.app_count, c.folders, c.folder_count, "discord-sam-1234.exe", "") == CAT_NONE);

    // A launcher installed after the first run is sorted when it is first listed; any other app stays New
    const char *late[] = {"eadesktop.exe",     "upc.exe",          "galaxyclient.exe", "epicgamesupdater.exe",
                          "uplaywebcore.exe",  "prismlauncher.exe", "modrinth app.exe"};
    for (i32 i = 0; i < COUNT(late); i++) {
        AppInfo *a = config_app(&c, late[i]);
        T(a && first_app_sort(a) && a->category == CAT_IGNORED && a->name.s[0]);
    }
    // A browser or Spotify installed later is an app of its own
    const char *apps[] = {"chrome.exe", "msedge.exe", "firefox.exe", "brave.exe", "opera.exe", "spotify.exe"};
    for (i32 i = 0; i < COUNT(apps); i++) {
        AppInfo *a = config_app(&c, apps[i]);
        T(a && first_app_sort(a) && a->category == CAT_APP && a->name.s[0]);
    }
    AppInfo *other = config_app(&c, "supertuxkart.exe");
    T(other && !first_app_sort(other) && other->category == CAT_NONE && !other->name.s[0]);

    // Qt's helper is GOG Galaxy's only from GOG Galaxy's folder, not a game's in its Games folder or another app's
    const char *gog = "C:\\Program Files (x86)\\GOG Galaxy\\QtWebEngineProcess.exe";
    T(app_category_in(c.apps, c.app_count, 0, 0, "qtwebengineprocess.exe", gog) == CAT_IGNORED);
    T(app_category_in(c.apps, c.app_count, 0, 0, "qtwebengineprocess.exe",
                      "C:\\Program Files (x86)\\GOG Galaxy\\Games\\Some Game\\QtWebEngineProcess.exe") == CAT_NONE);
    T(app_category_in(c.apps, c.app_count, 0, 0, "qtwebengineprocess.exe",
                      "C:\\Program Files\\Other\\QtWebEngineProcess.exe") == CAT_NONE);
    // A launcher not listed yet is already ignored when its first sound is heard, before the main thread lists it
    T(app_category_in(c.apps, c.app_count, 0, 0, "epicgameslauncher.exe", "D:\\Stand-in\\EpicGamesLauncher.exe") ==
      CAT_IGNORED);
    i32 count = c.app_count;
    AppInfo *qt = config_app(&c, "qtwebengineprocess.exe");
    T(qt && c.app_count == count + 1);
    str_set(qt->path, gog);
    T(first_app_sort(qt) && qt->category == CAT_IGNORED && !strcmp(qt->name.s, "GOG Galaxy"));

    // The list is only Chat, App and Ignored: never a game
    for (i32 i = 0; i < COUNT(FIRST_APPS); i++)
        T(FIRST_APPS[i].category == CAT_COMMUNICATION || FIRST_APPS[i].category == CAT_APP ||
          FIRST_APPS[i].category == CAT_IGNORED);

    // Every entry: a lower-case exe, listed once, with at least one place to look or the folder it runs from
    for (i32 i = 0; i < COUNT(FIRST_APPS); i++) {
        const FirstApp &f = FIRST_APPS[i];
        bool lower = true;
        for (const char *p = f.exe; *p; p++) lower &= !(*p >= 'A' && *p <= 'Z');
        size_t n = strlen(f.exe);
        T(lower && n > 4 && !strcmp(f.exe + n - 4, ".exe") && f.name[0] && (f.where[0] || (f.in && f.in[0])));
        for (i32 k = 0; k < i; k++) T(strcmp(FIRST_APPS[k].exe, f.exe) != 0);
        // A place under a variable goes on into a folder: "%VAR%\..."
        for (const char *p = f.where; (p = strchr(p, '%')) != 0;) {
            const char *close = strchr(p + 1, '%');
            T(close && close[1] == '\\');
            if (!close) break;
            p = close + 1;
        }
    }

    // The places: a file after expanding variables, a Store package, a registry value
    wchar_t temp[MAX_PATH], file[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(file, MAX_PATH, L"%srekodr_first_app.exe", temp);
    DeleteFileW(file);
    SetEnvironmentVariableW(L"REKODR_TEST_DIR", temp);
    FirstApp probe = {"rekodr_first_app.exe", "Probe", CAT_APP, "%REKODR_TEST_DIR%\\rekodr_first_app.exe"};
    T(!first_app_installed(probe));
    FILE *f = _wfopen(file, L"wb");
    T(f != 0);
    if (f) fclose(f);
    T(first_app_installed(probe));
    DeleteFileW(file);
    T(!first_app_installed(probe));
    T(!first_app_place("%REKODR_NO_SUCH_VAR%\\x.exe")); // an unknown variable is never a match
    T(!first_app_place("pkg:Rekodr.NoSuchPackage_0000000000000"));
    T(!first_app_place("reg:Software\\Rekodr\\NoSuchKey|Path"));
    T(first_app_place("%WINDIR%\\explorer.exe"));
    SetEnvironmentVariableW(L"REKODR_TEST_DIR", 0);

    // Windows' own programs never join the list: the Windows folder and Windows' packages, not Microsoft's store apps
    const char *win = "C:\\Windows";
    T(windows_own_exe("C:\\Windows\\SystemApps\\MicrosoftWindows.Client.CBS_cw5n1h2txyewy\\TextInputHost.exe", win));
    T(windows_own_exe("c:\\windows\\explorer.exe", win) && windows_own_exe("C:/Windows/System32/rundll32.exe", win));
    T(windows_own_exe("C:\\Program Files\\WindowsApps\\MicrosoftWindows.WindowsSandbox_0.8.114.0_x64__cw5n1h2txyewy\\"
                      "WindowsSandboxRemoteSession.exe", win));
    T(!windows_own_exe("C:\\WindowsGames\\game.exe", win) && !windows_own_exe("D:\\Windows\\game.exe", win));
    T(!windows_own_exe("C:\\Program Files\\WindowsApps\\Microsoft.PowerShell_7.7.0.0_x64__8wekyb3d8bbwe\\pwsh.exe", win));
    T(!windows_own_exe("C:\\Program Files\\WindowsApps\\TelegramMessengerLLP.TelegramDesktop_7.3.3.0_x64__t4vj0pshhgkwm\\"
                       "Telegram.exe", win));
    T(!windows_own_exe("C:\\Program Files (x86)\\Windows Media Player\\wmplayer.exe", win));
    T(!windows_own_exe("C:\\Games\\cw5n1h2txyewy\\game.exe", win) && !windows_own_exe("", win));
    T(windows_own_exe("C:\\Program Files (x86)\\Microsoft\\EdgeWebView\\Application\\142.0.3595.53\\msedgewebview2.exe", win));
    T(windows_own_exe("D:\\Apps\\Tool\\WebView2\\MSEdgeWebView2.exe", win) && windows_own_exe("msedgewebview2.exe", win));
    T(!windows_own_exe("C:\\Games\\msedgewebview2.exe.game\\game.exe", win) && !windows_own_exe("C:\\Apps\\msedge.exe", win));

    // A Windows program heard playing sound is left out of the list
    i32 keep_count = g_app.config.app_count;
    char heard[300];
    GetWindowsDirectoryA(heard, MAX_PATH);
    strcat(heard, "\\SystemApps\\ShellExperienceHost_cw5n1h2txyewy\\ShellExperienceHost.exe");
    Event e = {};
    e.kind = EV_AUDIO;
    e.a = AE_HEARD;
    e.b = 1;
    snprintf(e.text, sizeof e.text, "shellexperiencehost.exe\t%s", heard);
    audio_on_event(e);
    T(g_app.config.app_count == keep_count);
    g_app.config.app_count = keep_count;
}

TEST(test_game_guess)
{
    char g[64];
    T(game_guess("Overwatch 2 2024.01.15 - 20.14.03.02.DVR", test_known, g, sizeof g) && !strcmp(g, "Overwatch 2"));
    T(game_guess("Minecraft 2024-01-15 20-14-03", test_known, g, sizeof g) && !strcmp(g, "Minecraft"));
    T(game_guess("Overwatch_20240115_201403", test_known, g, sizeof g) && !strcmp(g, "Overwatch"));
    T(!game_guess("Minecraft castle tour 2024", test_known, g, sizeof g)); // words after the game: not sure
    T(!game_guess("Minecraft", test_known, g, sizeof g));                  // no date or time after it
    T(!game_guess("2024-01-15 20-14-03", test_known, g, sizeof g));        // OBS: no game in it
    T(!game_guess("Holiday 2024-01-15", test_known, g, sizeof g));
    // Discord's clips: the start before "_<uuid>"
    T(game_guess("Overwatch_13f42b6b-cc7a-4451-a7ad-d0e082dfde9e", test_known, g, sizeof g) && !strcmp(g, "Overwatch"));
    T(!game_guess("Screen_1_00e6ddea-a00a-4d9e-8b00-975773ff70b2", test_known, g, sizeof g));
    T(!game_guess("You_Know_This_Song__a0b18aa2-7c1d-4e2f-9a3b-0c1d2e3f4a5b", test_known, g, sizeof g));
    T(!game_guess("Overwatch_13f42b6b-cc7a-4451-a7ad-d0e082dfdeXX", test_known, g, sizeof g));
}

// Discord's clip files: the mix is the Mix, each person a chat track named through VoiceStreams (else by id), the
// shared app Application, and the copy of the mix at the end left out; other files keep their tracks
TEST(test_discord_clip_tracks)
{
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    swprintf(g_voicestreams_dir, MAX_PATH, L"%srekodr-vs-%lu", tmp, GetCurrentProcessId());
    Path on = {};
    swprintf(on.s, MAX_PATH, L"%s\\clips-on", g_voicestreams_dir);
    SHCreateDirectoryExW(0, on.s, 0);
    Path exe = path_join(on, L"discord-test_user-111111111111111111.exe");
    CloseHandle(CreateFileW(exe.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0)); // no File description: by its name
    char name[64];
    T(voicestreams_user_name("111111111111111111", name, sizeof name) && !strcmp(name, "test_user"));
    T(!voicestreams_user_name("222222222222222222", name, sizeof name) && !name[0]);

    MediaInfo m = {};
    const char *raw[] = {"0:all", "111111111111111111:voice", "222222222222222222:voice", "0:application",
                         "0:all_copy"};
    for (const char *r : raw) str_set(m.tracks[m.track_count++], r);
    lib_discord_tracks(&m);
    T(m.track_count == 4 && edit_has_mix(m) && !strcmp(m.tracks[1], "test_user"));
    T(!strcmp(m.tracks[2], "222222222222222222") && !strcmp(m.tracks[3], "Application") && !strcmp(m.kinds, "xcca"));
    T(ed_track_kind(m, 1) == KIND_CHAT && ed_track_kind(m, 3) == KIND_APP);
    MediaInfo again = m;
    lib_discord_tracks(&again); // as a cache written with these names is read: the same
    T(!memcmp(&again, &m, sizeof m));
    // A copy of the mix that isn't last stays, named so
    m = {};
    const char *mid[] = {"0:all", "0:all_copy", "111111111111111111:voice"};
    for (const char *r : mid) str_set(m.tracks[m.track_count++], r);
    lib_discord_tracks(&m);
    T(m.track_count == 3 && !strcmp(m.tracks[1], "Mix (copy)"));
    // Not Discord's
    m = {};
    str_set(m.tracks[m.track_count++], "Mix"), str_set(m.tracks[m.track_count++], "Mic");
    lib_discord_tracks(&m);
    T(m.track_count == 2 && !strcmp(m.tracks[1], "Mic"));

    DeleteFileW(exe.s);
    RemoveDirectoryW(on.s);
    RemoveDirectoryW(g_voicestreams_dir);
    g_voicestreams_dir[0] = 0;
}


static void put_file(const Path &p, const char *text);

TEST(test_buffer_names)
{
    u32 n = 0;
    T(seg_number("v_00012.mkv", &n) && n == 12);
    T(!seg_number("list.csv", &n));
    T(!seg_number("v_x.mkv", &n));

    // list.csv and anchor.txt (buflist.cpp): only whole lines, sorted by number, a quoted name, Windows line ends
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    Path dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-buflist-%lu", tmp, GetCurrentProcessId());
    CreateDirectoryW(dir.s, 0);
    put_file(path_join(dir, L"list.csv"), "v_00001.mkv,2.000000,4.000000\r\n\"v_00000.mkv\",0.000000,2.000000\n"
                                          "list.csv,1,2\nv_00002.mkv,4.000000,6.0");
    ListLine *lines = 0;
    i32 cap = 0, got = list_read(dir, lines, cap);
    T(got == 2 && lines[0].num == 0 && !strcmp(lines[0].name, "v_00000.mkv") && lines[1].num == 1 &&
      lines[1].start == 2.0 && lines[1].end == 4.0);
    free(lines);
    put_file(path_join(dir, L"list.csv"), "v_00000.mkv,0.000000,2.000000\nv_00001.mkv,2.000000,4.000000\n"
                                          "v_00002.mkv,4.000000,6.0");
    ListLine last;
    T(list_last(dir, &last) && last.num == 1 && last.end == 4.0); // the half-written v_00002 line isn't read
    T(!run_anchor(dir));
    put_file(path_join(dir, L"anchor.txt"), " 1700000000000000\r\n");
    T(run_anchor(dir) == 1700000000000000LL);
    i32 fps = -1;
    T(run_anchor(dir, &fps) && fps == 0);
    put_file(path_join(dir, L"anchor.txt"), "1700000000000000 60");
    T(run_anchor(dir, &fps) == 1700000000000000LL && fps == 60);
    put_file(path_join(dir, L"anchor.txt"), "x");
    T(!run_anchor(dir));
    remove_tree(dir);

    const char *json = "{\"game\": \"Over\\\"watch\", \"start_us\": 123, \"paused\":true}";
    char out[64];
    T(json_field(json, "game", out, sizeof out) && !strcmp(out, "Over\"watch"));
    T(json_field(json, "start_us", out, sizeof out) && !strcmp(out, "123"));
    T(json_field(json, "paused", out, sizeof out) && !strcmp(out, "true"));
    T(!json_field(json, "missing", out, sizeof out));
}

TEST(test_folder_rules)
{
    // How deep the folder is when the exe is inside it; 0 when it isn't
    T(path_under("C:\\A\\B\\x.exe", "C:\\A") == 2);
    T(path_under("C:\\A\\B\\x.exe", "c:/a/b/") == 3); // case, slashes and a trailing slash make no difference
    T(path_under("C:\\A", "C:\\A") == 0);             // the folder itself is not inside it
    T(path_under("C:\\AB\\x.exe", "C:\\A") == 0);     // a name that only starts the same
    T(path_under("C:\\A\\x.exe", "") == 0);
    T(path_under("C:\\V\\user1\\off\\x.exe", "C:\\V\\*\\off") == 4); // * is any one folder
    T(path_under("C:\\V\\off\\x.exe", "C:\\V\\*\\off") == 0);

    static FolderRule rules[4];
    str_set(rules[0].path, "C:\\V");
    rules[0].category = CAT_APP;
    str_set(rules[1].path, "C:\\V\\off");
    rules[1].category = CAT_IGNORED;
    str_set(rules[2].path, "C:\\V\\on");
    rules[2].category = CAT_COMMUNICATION;
    str_set(rules[3].path, "C:\\V\\on");
    rules[3].category = CAT_IGNORED;
    T(folder_rule_for(rules, 3, "C:\\V\\x.exe") == 0);
    T(folder_rule_for(rules, 3, "C:\\V\\off\\x.exe") == 1); // the deepest wins
    T(folder_rule_for(rules, 3, "C:\\V\\on\\x.exe") == 2);
    T(folder_rule_for(rules, 4, "C:\\V\\on\\x.exe") == 3);  // a tie goes to ignored
    T(folder_rule_for(rules, 3, "D:\\x.exe") == -1);
    T(folder_rule_for(rules, 3, "") == -1);
    T(folder_rule_for(rules, 3, 0) == -1);

    static AppInfo apps[2];
    str_set(apps[0].exe.s, "own.exe"); // has its own category: the folder leaves it alone
    apps[0].category = CAT_GAME;
    str_set(apps[0].path, "C:\\V\\off\\own.exe");
    str_set(apps[1].exe.s, "new.exe"); // has none: the folder it was last heard from decides
    str_set(apps[1].path, "C:\\V\\off\\new.exe");
    T(app_category_in(apps, 2, rules, 3, "own.exe", "") == CAT_GAME);
    T(app_category_in(apps, 2, rules, 3, "new.exe", "") == CAT_IGNORED);
    T(app_category_in(apps, 2, rules, 3, "new.exe", "C:\\V\\on\\new.exe") == CAT_COMMUNICATION); // where it runs now
    T(app_category_in(apps, 2, rules, 3, "unknown.exe", "C:\\V\\unknown.exe") == CAT_APP);
    T(app_category_in(apps, 2, rules, 3, "unknown.exe", "D:\\unknown.exe") == CAT_NONE);
}

TEST(test_fields)
{
    char a[] = "  a | b |c \r\n", *f[4];
    T(split_fields(a, f, 4) == 3 && !strcmp(f[0], "a") && !strcmp(f[1], "b") && !strcmp(f[2], "c"));
    char b[] = "a||c";
    T(split_fields(b, f, 4) == 3 && !strcmp(f[1], ""));
    char c[] = "a|b|c";
    T(split_fields(c, f, 2) == 2 && !strcmp(f[1], "b"));

    for (i32 i = CAT_NONE; i <= CAT_IGNORED; i++) T(category_parse(category_name((AppCategory)i)) == i);
    T(session_mode_parse(session_mode_name(SESSION_ALWAYS)) == SESSION_ALWAYS);
    T(session_mode_parse(session_mode_name(SESSION_NEVER)) == SESSION_NEVER);
    T(session_mode_parse("nonsense") == SESSION_ASK);
    for (i32 i = TOAST_CLIP_DEFAULT; i <= TOAST_CLIP_OFF; i++) T(toast_clip_parse(toast_clip_name((ToastClip)i)) == i);
    T(toast_clip_parse("nonsense") == TOAST_CLIP_DEFAULT);
}

// The monitor and corner the toasts pick, in games too; from a top corner they stack downward. Small is small only
// on the game's monitor.
TEST(test_popup_place)
{
    RECT work = {0, 0, 1920, 1040};
    POINT a = toast_spot(work, CORNER_TR, 400, 100, 16, 0, 0);
    T(a.x == 1920 - 400 - 16 && a.y == 16);
    RECT up[] = {{a.x, a.y, a.x + 400, a.y + 100}};
    POINT b = toast_spot(work, CORNER_TR, 400, 80, 16, up, 1);
    T(b.x == a.x && b.y == 16 + 100 + 16);
    RECT two[] = {{b.x, b.y, b.x + 400, b.y + 80}, up[0]}; // either order
    POINT c = toast_spot(work, CORNER_TR, 400, 60, 16, two, 2);
    T(c.y == b.y + 80 + 16);
    POINT d = toast_spot(work, CORNER_TL, 400, 100, 16, up, 1); // the other side: not in its way
    T(d.x == 16 && d.y == 16);
    POINT e = toast_spot(work, CORNER_BR, 400, 100, 16, 0, 0);
    T(e.x == a.x && e.y == 1040 - 16 - 100);
    RECT low[] = {{e.x, e.y, e.x + 400, e.y + 100}};
    POINT f = toast_spot(work, CORNER_BR, 400, 50, 16, low, 1);
    T(f.y == e.y - 16 - 50);
    POINT g = toast_spot(work, CORNER_BL, 300, 50, 16, 0, 0);
    T(g.x == 16 && g.y == 1040 - 16 - 50);

    // The monitor picked: fake monitors 1, 2 and 3 (left to right), outputs 0 to 2 on them
    static Config pc;
    pc = {};
    pc.popup_monitor = POPUP_RECORDED;
    pc.output_idx = 1;
    pc.popup_corner = CORNER_TR;
    pc.popup_monitor_game = 2;
    pc.popup_corner_game = CORNER_BL;
    HMONITOR (*outputs)(i32) = [](i32 out) -> HMONITOR {
        return out >= 0 && out < 3 ? (HMONITOR)(intptr_t)(out + 1) : 0;
    };
    HMONITOR (*no_outputs)(i32) = [](i32) -> HMONITOR { return 0; };
    PopupCorner pcorner;
    T(popup_monitor_for(pc, false, (HMONITOR)3, outputs, &pcorner) == (HMONITOR)2 && pcorner == CORNER_TR);
    T(popup_monitor_for(pc, true, (HMONITOR)1, outputs, &pcorner) == (HMONITOR)3 && pcorner == CORNER_BL);
    pc.popup_monitor_game = POPUP_RECORDED;
    T(popup_monitor_for(pc, true, (HMONITOR)1, outputs, &pcorner) == (HMONITOR)2 && pcorner == CORNER_BL);
    pc.popup_monitor_game = 5; // an output that's gone: the game's monitor
    HMONITOR gone = popup_monitor_for(pc, true, (HMONITOR)1, outputs, &pcorner);
    T(gone == (HMONITOR)1 && toast_clip_on(TOAST_CLIP_SMALL, (u64)gone, 1) == TOAST_CLIP_SMALL);
    T(popup_monitor_for(pc, true, (HMONITOR)1, no_outputs, &pcorner) == (HMONITOR)1); // none: the game's too
    pc.popup_monitor_game = POPUP_AS_NORMAL;
    T(popup_monitor_for(pc, true, (HMONITOR)3, outputs, &pcorner) == (HMONITOR)2 && pcorner == CORNER_TR);

    T(toast_clip_on(TOAST_CLIP_SMALL, 1, 1) == TOAST_CLIP_SMALL); // game on 1, popups on 1
    T(toast_clip_on(TOAST_CLIP_SMALL, 2, 1) == TOAST_CLIP_FULL);  // popups on 2
    T(toast_clip_on(TOAST_CLIP_OFF, 2, 1) == TOAST_CLIP_OFF && toast_clip_on(TOAST_CLIP_FULL, 1, 1) == TOAST_CLIP_FULL);
}

// Clip saved over a game: the game's own choice, else the one for all games.
TEST(test_toast_clip)
{
    static Config c;
    config_defaults(&c, g_app.paths);
    T(toast_clip_for(c, "") == TOAST_CLIP_FULL); // nothing set: the whole popup
    c.toast_clip = TOAST_CLIP_SMALL;
    T(toast_clip_for(c, "") == TOAST_CLIP_SMALL && toast_clip_for(c, 0) == TOAST_CLIP_SMALL);
    AppInfo *same = config_app(&c, "same.exe"), *off = config_app(&c, "off.exe"), *full = config_app(&c, "full.exe");
    off->toast_clip = TOAST_CLIP_OFF;
    full->toast_clip = TOAST_CLIP_FULL;
    T(same->toast_clip == TOAST_CLIP_DEFAULT && toast_clip_for(c, "same.exe") == TOAST_CLIP_SMALL);
    T(toast_clip_for(c, "off.exe") == TOAST_CLIP_OFF && toast_clip_for(c, "full.exe") == TOAST_CLIP_FULL);
    T(toast_clip_for(c, "unknown.exe") == TOAST_CLIP_SMALL);
    c.toast_clip = TOAST_CLIP_OFF;
    T(toast_clip_for(c, "same.exe") == TOAST_CLIP_OFF && toast_clip_for(c, "full.exe") == TOAST_CLIP_FULL);
    // A saved clip goes by its own game, whatever is in front; with no game in front, the whole popup
    T(toast_clip_style(c, true, "full.exe") == TOAST_CLIP_FULL && toast_clip_style(c, true, "off.exe") == TOAST_CLIP_OFF);
    T(toast_clip_style(c, false, "off.exe") == TOAST_CLIP_FULL);
}

// An unsaved session is new until session_seen, and stays seen through sessions.txt.
TEST(test_sessions_seen)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    Path buffer = g_app.config.buffer_dir;
    swprintf(g_app.paths.local_dir.s, MAX_PATH, L"%srekodr-tests-ses-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.local_dir.s, 0);
    g_app.config.buffer_dir = g_app.paths.local_dir; // no activity.tsv: only the file comes back
    Sessions &ss = g_app.sessions;
    memset(&ss, 0, sizeof ss);
    ss.loaded = true;
    SessionState states[] = {SES_NOT_SAVED, SES_ASKING, SES_SAVED, SES_NOT_SAVED};
    for (i32 i = 0; i < COUNT(states); i++) {
        Session &s = ss.items[i];
        s.id = 1 + i;
        s.state = states[i];
        s.start_us = 1000000ll * (i + 1);
        s.end_us = s.start_us + 600000000;
        snprintf(s.name, sizeof s.name, "game %d", i);
        s.buffer = g_app.config.buffer_dir;
    }
    ss.next_id = 4;
    T(sessions_unseen_count() == 3); // the saved one isn't in the list
    session_seen(1);
    session_seen(1); // once is enough
    session_seen(99); // no such session
    T(sessions_unseen_count() == 2 && ss.items[0].seen && ss.dirty);
    session_seen(2);
    sessions_stop(); // writes sessions.txt and waits for it
    memset(&ss, 0, sizeof ss);
    sessions_load();
    i32 seen = 0, unseen = 0;
    for (const Session &s : ss.items) {
        if (s.state == SES_FREE) continue;
        if (s.seen) seen++;
        else unseen++;
        T(s.seen == (s.id == 1 || s.id == 2));
    }
    T(seen == 2 && unseen == 2 && sessions_unseen_count() == 1);
    DeleteFileW(path_join(g_app.paths.local_dir, L"sessions.txt").s);
    RemoveDirectoryW(g_app.paths.local_dir.s);
    memset(&ss, 0, sizeof ss);
    g_app.paths = keep;
    g_app.config.buffer_dir = buffer;
}

// Each session keeps the buffer folder its footage is in. Only those in the recorder's folder expire with it; one
// in another folder goes only when its footage there is gone, and waits while that folder's drive isn't there. A
// buffer move takes along only the sessions in the folder it moved.
TEST(test_sessions_buffer)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    static Config keep_config; // big: not on the stack
    keep_config = g_app.config;
    i64 keep_oldest = g_app.recorder.oldest_us;
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-tests-sesbuf-%lu", temp, GetCurrentProcessId());
    remove_tree(root);
    CreateDirectoryW(root.s, 0);
    g_app.paths.local_dir = root;
    Path old_buf = path_join(root, L"old"), new_buf = path_join(root, L"new");
    // The old folder's footage: one segment, 1 s to 3 s
    auto put = [](const Path &p, const char *text) {
        FILE *f = _wfopen(p.s, L"wb");
        if (f) { fputs(text, f); fclose(f); }
    };
    Path run = path_join(path_join(old_buf, L"video"), L"run1");
    SHCreateDirectoryExW(0, run.s, 0);
    put(path_join(run, L"anchor.txt"), "1000000");
    put(path_join(run, L"list.csv"), "v_00000.mkv,0.000000,2.000000\n");
    put(path_join(run, L"v_00000.mkv"), "x");
    CreateDirectoryW(new_buf.s, 0);
    // A folder on a drive that isn't there
    Path missing = {};
    DWORD drives = GetLogicalDrives();
    for (i32 d = 25; d >= 3 && !missing.s[0]; d--)
        if (!(drives & (1u << d))) swprintf(missing.s, MAX_PATH, L"%c:\\Rekodr\\buffer", L'A' + d);

    Sessions &ss = g_app.sessions;
    memset(&ss, 0, sizeof ss);
    ss.loaded = true;
    g_app.config.buffer_dir = new_buf;
    struct { u32 id; i64 from, to; Path dir; } made[] = {
        {7, 1500000, 2500000, old_buf},    // its footage is in the old folder
        {8, 1500000, 2500000, new_buf},    // in the buffer, older than its oldest
        {9, 10000000, 20000000, old_buf},  // the old folder has none of it
        {10, 1500000, 2500000, missing},   // its drive isn't there
    };
    for (auto &m : made) {
        Session *s = session_new("game.exe", "Game", m.from, m.to);
        s->id = m.id;
        s->state = SES_NOT_SAVED;
        s->buffer = m.dir;
    }
    T(!_wcsicmp(session_find(8)->buffer.s, new_buf.s)); // a new one is the buffer's

    // The recorder's oldest is now: only the session in its folder goes
    g_app.recorder.oldest_us = now_us();
    sessions_expire();
    T(session_find(7) && !session_find(8) && session_find(9) && session_find(10));

    // sessions.txt keeps each one's folder; at start the old folder is checked for their footage, on a thread, and
    // the main thread drops what it found gone
    ss.dirty = true;
    sessions_stop();
    memset(&ss, 0, sizeof ss);
    sessions_load();
    T(g_ses_away.thread && WaitForSingleObject(g_ses_away.thread, 10000) == WAIT_OBJECT_0);
    T(session_find(9)); // only the main thread drops
    sessions_away_take();
    T(session_find(7) && !_wcsicmp(session_find(7)->buffer.s, old_buf.s));
    T(!session_find(9));
    // The old folder's index is kept: the Library's poster of a session there comes from its footage
    const BufferIdx *away = sessions_away_index(old_buf);
    T(away && away->seg_count == 1 && !sessions_away_index(new_buf) && !sessions_away_index(missing));
    T(tl_index_of(old_buf) == away && lib_poster_key(*session_find(7)) == 1000000);
    // Its tile says which drive it's on, not a time left: nothing trims that folder
    char left[64], want[8];
    session_time_left(*session_find(7), left, sizeof left);
    snprintf(want, sizeof want, "On %c:", (char)towupper(old_buf.s[0]));
    T(!strcmp(left, want));
    T(session_find(10) && !_wcsicmp(session_find(10)->buffer.s, missing.s));

    // A move from the old folder takes its sessions along; the others stay
    ss.dirty = false;
    sessions_buffer_moved(path_join(root, L"third"), new_buf);
    T(!ss.dirty && !_wcsicmp(session_find(7)->buffer.s, old_buf.s));
    sessions_buffer_moved(old_buf, new_buf);
    T(ss.dirty && !_wcsicmp(session_find(7)->buffer.s, new_buf.s) && !_wcsicmp(session_find(10)->buffer.s, missing.s));

    sessions_stop();
    sessions_away_reset();
    memset(&ss, 0, sizeof ss);
    remove_tree(root);
    g_app.paths = keep;
    g_app.config = keep_config;
    g_app.recorder.oldest_us = keep_oldest;
}

// The log: lines queue on the calling thread and reach the file in order once flushed
TEST(test_log_queue)
{
    wchar_t temp[MAX_PATH], path[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(path, MAX_PATH, L"%srekodr-tests-log-%lu.log", temp, GetCurrentProcessId());
    DeleteFileW(path);
    wcscpy_s(g_log_path, path);
    for (i32 i = 0; i < 300; i++) log_line("line %d", i);
    log_flush();
    g_log_path[0] = 0;
    FILE *f = _wfopen(path, L"rb");
    T(f != 0);
    i32 next = 0;
    char line[256];
    while (f && fgets(line, sizeof line, f)) {
        const char *at = strstr(line, "] line ");
        if (at && atoi(at + 7) == next) next++;
    }
    if (f) fclose(f);
    T(next == 300);
    DeleteFileW(path);
}

// A capture that fails: what ended it is the reason given, and FFmpeg's last error lines reach the log once per kind
// of failure, the addresses FFmpeg prints aside.
TEST(test_capture_failure_lines)
{
    wchar_t temp[MAX_PATH], path[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(path, MAX_PATH, L"%srekodr-tests-capfail-%lu.log", temp, GetCurrentProcessId());
    DeleteFileW(path);
    auto run = [&](const char *addr, const char *err) {
        Capture *c = new Capture();
        char line[256];
        snprintf(line, sizeof line, "[h264_amf @ %s] %s", addr, err);
        cap_line(c, line);
        snprintf(line, sizeof line, "[h264_amf @ %s] Error submitting a frame", addr);
        cap_line(c, line);
        cap_fail(c, "encoding", AVERROR_EXTERNAL);
        return c;
    };
    wcscpy_s(g_log_path, path);
    u64 logged = 0;
    Capture *a = run("000001a2b3c4d5e0", "Encode failed: AMF_INPUT_FULL");
    T(!strcmp(rec_why(*a), "encoding: Generic error in an external library") && a->recent_n == 2);
    rec_log_recent(*a, &logged);
    Capture *b = run("00000277ffee1230", "Encode failed: AMF_INPUT_FULL"); // the same failure, elsewhere in memory
    rec_log_recent(*b, &logged);
    Capture *c = run("000001a2b3c4d5e0", "Unsupported pixel format");
    rec_log_recent(*c, &logged);
    log_flush();
    g_log_path[0] = 0;
    i32 heads = 0, amf = 0, fmt = 0;
    FILE *f = _wfopen(path, L"rb");
    char line[512];
    while (f && fgets(line, sizeof line, f)) {
        heads += strstr(line, "] recorder: FFmpeg's last lines:") != 0;
        amf += strstr(line, "]   [h264_amf @ ") && strstr(line, "AMF_INPUT_FULL");
        fmt += strstr(line, "Unsupported pixel format") != 0;
    }
    if (f) fclose(f);
    T(heads == 2 && amf == 1 && fmt == 1);
    delete a;
    delete b;
    delete c;
    DeleteFileW(path);
}

// A capture of the test picture, in this process: 2 s segments listed in list.csv, the anchor from the shared clock,
// and a steady frame rate. Built again in place, and then changed in place (another picture, another bitrate), it
// goes on in the same run with no gap, every segment 2 s: the new encoder takes over at a segment's start. Stopped
// when asked, it closes and lists its last segment. On the CPU encoder, and on each GPU encoder this PC has, its
// frames uploaded to the GPU as a screen capture's are (so the renewed capture's frames are copied into the
// encoder's own). The encoders' captures run side by side, each in its own run folder.
// What a test reads from a preview (or its master): the video stream's shape and colours, its first time, its frames
// and the longest run between keyframes; its audio streams' titles.
struct PvProbe {
    i32  w, h, frames, max_key_gap, audio;
    bool yuv420, bt709, limited, key_first;
    f64  first_s;
    char titles[4][64];
};

static bool pv_test_probe(const Path &file, PvProbe *q)
{
    *q = {};
    char u8[MAX_PATH * 3];
    wide_to_utf8(file.s, u8, sizeof u8);
    AVFormatContext *in = 0;
    if (avformat_open_input(&in, u8, 0, 0) < 0) return false;
    bool ok = avformat_find_stream_info(in, 0) >= 0;
    i32 vs = ok ? av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, 0, 0) : -1;
    if (vs >= 0) {
        const AVCodecParameters *c = in->streams[vs]->codecpar;
        q->w = c->width, q->h = c->height;
        q->yuv420 = c->format == AV_PIX_FMT_YUV420P;
        q->bt709 = c->color_space == AVCOL_SPC_BT709;
        q->limited = c->color_range == AVCOL_RANGE_MPEG;
        for (u32 i = 0; i < in->nb_streams; i++) {
            if (in->streams[i]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
            const AVDictionaryEntry *t = av_dict_get(in->streams[i]->metadata, "title", 0, 0);
            if (!t) t = av_dict_get(in->streams[i]->metadata, "handler_name", 0, 0);
            if (q->audio < 4) snprintf(q->titles[q->audio], sizeof q->titles[0], "%s", t ? t->value : "");
            q->audio++;
        }
        AVPacket *pkt = av_packet_alloc();
        i32 since_key = 0;
        while (pkt && av_read_frame(in, pkt) >= 0) {
            if (pkt->stream_index == vs) {
                bool key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
                if (!q->frames) {
                    q->key_first = key;
                    q->first_s = pkt->pts * av_q2d(in->streams[vs]->time_base);
                }
                since_key = key ? 1 : since_key + 1;
                if (since_key > q->max_key_gap) q->max_key_gap = since_key;
                q->frames++;
            }
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
    }
    avformat_close_input(&in);
    return ok && vs >= 0;
}

TEST(test_capture_run)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    RecSettings rs = {};
    rs.test_source = true;
    rs.fps = 30;
    rs.bitrate_mbps = 4;
    rs.peak_factor = 2;
    str_set(rs.codec.s, "h264");
    str_set(rs.preset.s, "p1");
    str_set(rs.rate_control.s, "vbr");
    static CapSpec spec[VENDOR_COUNT], next[VENDOR_COUNT];
    Path run_dir[VENDOR_COUNT] = {};
    Capture *cap[VENDOR_COUNT] = {};
    i64 before[VENDOR_COUNT] = {};
    for (i32 v = 0; v < VENDOR_COUNT; v++) {
        if (v != VENDOR_CPU && !capture_probe(v, "h264")) continue;
        printf("test_capture_run: %s\n", VENDOR_KEYS[v]);
        swprintf(run_dir[v].s, MAX_PATH, L"%srekodr-test-capture-%u-%d", temp, GetCurrentProcessId(), v);
        SHCreateDirectoryExW(0, run_dir[v].s, 0);
        capture_spec(&spec[v], VENDOR_CPU, rs, false);
        T(!strcmp(spec[v].encoder, "libx264") && spec[v].test && strstr(spec[v].graph, "testsrc2="));
        if (v != VENDOR_CPU) {
            capture_spec(&spec[v], v, rs, false);
            snprintf(spec[v].graph, sizeof spec[v].graph,
                     "testsrc2=size=1280x720:rate=30,realtime,format=bgra,hwupload%s", capture_filter(v));
            spec[v].test = false;
        }
        before[v] = now_us();
        cap[v] = capture_start(spec[v], run_dir[v]);
        T(cap[v] != 0);
    }
    // Until every capture still running is past `us` of output and `wait` (for one) is done, up to `ms`
    auto until = [&](i64 us, u32 ms, auto wait) {
        u64 t0 = GetTickCount64();
        for (;;) {
            bool all = true;
            for (Capture *c : cap)
                if (c && capture_code(c) < 0 && (c->out_us < us || wait(c))) all = false;
            if (all || GetTickCount64() - t0 >= ms) return;
            Sleep(20);
        }
    };
    until(2500000, 20000, [](Capture *) { return false; });
    for (Capture *c : cap) {
        if (!c) continue;
        T(capture_code(c) < 0 && c->out_us >= 2500000 && c->segment_tick);
        InterlockedExchange(&c->renew, 1);
    }
    until(0, 5000, [](Capture *c) { return c->renew == 1; });
    for (Capture *c : cap)
        if (c) T(c->renew == 0 && c->renewals == 1);
    until(4500000, 20000, [](Capture *) { return false; });
    for (i32 v = 0; v < VENDOR_COUNT; v++) {
        if (!cap[v]) continue;
        RecSettings rs2 = rs;
        rs2.bitrate_mbps = 1;
        capture_spec(&next[v], v, rs2, false);
        T(memcmp(&next[v].opts, &spec[v].opts, sizeof spec[v].opts) != 0);
        str_set(next[v].graph, spec[v].graph);
        char *src = strstr(next[v].graph, "testsrc2=");
        if (src) memmove(src + 7, src + 8, strlen(src + 8) + 1); // testsrc: another picture, the same size
        next[v].test = spec[v].test;
        cap[v]->next = next[v];
        InterlockedExchange(&cap[v]->change, 1);
    }
    until(0, 6000, [](Capture *c) { return c->change == 1; });
    until(8500000, 20000, [](Capture *) { return false; });
    for (i32 v = 0; v < VENDOR_COUNT; v++) {
        Capture *c = cap[v];
        if (!c) continue;
        T(c->change == 0 && !memcmp(&c->spec, &next[v], sizeof next[v]));
        T(capture_code(c) < 0 && c->out_us >= 8500000);
        capture_stop(c, 0, true, 5000);
        T(capture_code(c) == 0 && !rec_error(*c));
        T(c->frames >= 255);
        char *anchor = read_file(path_join(run_dir[v], L"anchor.txt").s, 0);
        i64 at = anchor ? _strtoi64(anchor, 0, 10) : 0;
        T(at >= before[v] && at < before[v] + 5000000);
        free(anchor);
        // Every segment listed, end to end, each 2 s of H.264 but the last
        char *list = read_file(path_join(run_dir[v], L"list.csv").s, 0);
        i32 listed = 0, short_ones = 0;
        f64 last_end = 0, last_len = 0;
        bool joined = true;
        for (char *l = list; l && *l;) {
            char *line_end = strchr(l, '\n');
            if (line_end) *line_end++ = 0;
            char name[64];
            f64 start = 0, end = 0;
            if (sscanf(l, "%63[^,],%lf,%lf", name, &start, &end) == 3) {
                joined &= fabs(start - last_end) < 0.05;
                if (listed && fabs(last_len - 2) > 0.05) short_ones++; // the one before, now known not to be the last
                last_end = end;
                last_len = end - start;
                listed++;
            }
            l = line_end ? line_end : l + strlen(l);
        }
        free(list);
        T(listed >= 5 && joined && !short_ones && last_end >= 8.4);
        // A segment after the change is H.264 of the same size, from the new encoder (its times go on from the run's)
        char seg[32];
        snprintf(seg, sizeof seg, "v_%05d.mkv", listed - 2);
        wchar_t wseg[32];
        utf8_to_wide(seg, wseg, COUNT(wseg));
        static MediaProbe after;
        char err2[256];
        T(media_probe(path_join(run_dir[v], wseg), &after, err2, sizeof err2) && after.stream_count == 1 &&
          !strcmp(after.streams[0].codec, "h264") && after.streams[0].width == 1280 &&
          fabs(after.duration - 2.0 * (listed - 1)) < 0.1);
        static MediaProbe p;
        char err[256];
        T(media_probe(path_join(run_dir[v], L"v_00000.mkv"), &p, err, sizeof err) && p.stream_count == 1 &&
          !strcmp(p.streams[0].codec, "h264") && p.streams[0].width == 1280 && fabs(p.duration - 2) < 0.1);
        // Each segment has its preview, renamed into place: 960x540 4:2:0, BT.709 limited range, the master's first
        // time and frames, a keyframe first and every 0.1 s (3 frames at 30 fps)
        for (i32 n = 0; n < listed; n++) {
            wchar_t vn[32], pn[32];
            swprintf(vn, COUNT(vn), L"v_%05d.mkv", n);
            swprintf(pn, COUNT(pn), L"p_%05d.mkv", n);
            PvProbe mq, pq;
            T(pv_test_probe(path_join(run_dir[v], vn), &mq) && pv_test_probe(path_join(run_dir[v], pn), &pq));
            T(pq.w == 960 && pq.h == 540 && pq.yuv420 && pq.bt709 && pq.limited && pq.audio == 0);
            T(pq.key_first && pq.max_key_gap <= 3);
            T(pq.frames == mq.frames && fabs(pq.first_s - mq.first_s) < 0.002);
        }
        {
            wchar_t pn[32];
            swprintf(pn, COUNT(pn), L"p_%05d.mkv.part", listed - 1);
            T(GetFileAttributesW(path_join(run_dir[v], pn).s) == INVALID_FILE_ATTRIBUTES);
        }
        capture_release(c);
        Path pattern = path_join(run_dir[v], L"*");
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pattern.s, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                    DeleteFileW(path_join(run_dir[v], fd.cFileName).s);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        T(RemoveDirectoryW(run_dir[v].s));
    }
}

// The middle pixel of a file's first picture, as Y, Cb, Cr (decoded as 4:2:0), and the colours the decoded picture
// says it has: the H.264 stream's own, where it names them.
static bool pv_test_pixel(const Path &file, i32 *y, i32 *cb, i32 *cr, i32 *range = 0, i32 *space = 0)
{
    char u8[MAX_PATH * 3];
    wide_to_utf8(file.s, u8, sizeof u8);
    AVFormatContext *in = 0;
    if (avformat_open_input(&in, u8, 0, 0) < 0) return false;
    bool ok = false;
    const AVCodec *codec = 0;
    i32 vs = -1;
    if (avformat_find_stream_info(in, 0) >= 0) vs = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    AVCodecContext *dec = vs >= 0 ? avcodec_alloc_context3(codec) : 0;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *f = av_frame_alloc();
    if (dec && avcodec_parameters_to_context(dec, in->streams[vs]->codecpar) >= 0 &&
        avcodec_open2(dec, codec, 0) >= 0) {
        bool got = false;
        while (!got && av_read_frame(in, pkt) >= 0) {
            if (pkt->stream_index == vs && avcodec_send_packet(dec, pkt) >= 0) got = avcodec_receive_frame(dec, f) >= 0;
            av_packet_unref(pkt);
        }
        if (!got && avcodec_send_packet(dec, 0) >= 0) got = avcodec_receive_frame(dec, f) >= 0;
        if (got && (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P)) {
            *y = f->data[0][(f->height / 2) * f->linesize[0] + f->width / 2];
            *cb = f->data[1][(f->height / 4) * f->linesize[1] + f->width / 4];
            *cr = f->data[2][(f->height / 4) * f->linesize[2] + f->width / 4];
            if (range) *range = f->color_range;
            if (space) *space = f->colorspace;
            ok = true;
        }
    }
    av_frame_free(&f);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&in);
    return ok;
}

// The previews' colours. A BGRA picture of one colour on the GPU, as a capture hands it over, becomes BT.709 limited
// range in the buffer's preview. NVENC's own master of it is 4:2:0 BT.601 at limited range; a clip preview made from
// that master comes out the same as the buffer's.
TEST(test_preview_colours)
{
    if (!capture_probe(VENDOR_NVENC, "h264")) {
        test_skip_env("test_preview_colours", "hardware", "no NVENC");
        return;
    }
    media_init();
    const i32 R = 200, G = 100, B = 50, W = 1280, H = 720;
    f64 yl = 0.2126 * R + 0.7152 * G + 0.0722 * B;
    i32 want_y = (i32)lround(16 + 219 * yl / 255), want_cb = (i32)lround(128 + 224 * (B - yl) / 1.8556 / 255),
        want_cr = (i32)lround(128 + 224 * (R - yl) / 1.5748 / 255);
    f64 ys = 0.299 * R + 0.587 * G + 0.114 * B;
    i32 sd_y = (i32)lround(16 + 219 * ys / 255), sd_cb = (i32)lround(128 + 224 * (B - ys) / 1.772 / 255),
        sd_cr = (i32)lround(128 + 224 * (R - ys) / 1.402 / 255);
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    AVBufferRef *dev = 0;
    T(av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_D3D11VA, 0, 0, 0) >= 0);
    AVFrame *sw = av_frame_alloc();
    sw->format = AV_PIX_FMT_BGRA, sw->width = W, sw->height = H;
    T(av_frame_get_buffer(sw, 0) >= 0);
    for (i32 y = 0; y < H; y++)
        for (i32 x = 0; x < W; x++) {
            u8 *px = sw->data[0] + y * sw->linesize[0] + x * 4;
            px[0] = B, px[1] = G, px[2] = R, px[3] = 255;
        }
    static const UINT binds[2] = {D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0};
    for (i32 b = 0; b < 2; b++) {
        AVBufferRef *pool = av_hwframe_ctx_alloc(dev);
        AVHWFramesContext *fc = (AVHWFramesContext *)pool->data;
        fc->format = AV_PIX_FMT_D3D11, fc->sw_format = AV_PIX_FMT_BGRA, fc->width = W, fc->height = H;
        ((AVD3D11VAFramesContext *)fc->hwctx)->BindFlags = binds[b];
        T(av_hwframe_ctx_init(pool) >= 0);
        Path run = {};
        swprintf(run.s, MAX_PATH, L"%srekodr-test-pvcolour-%u-%d", temp, GetCurrentProcessId(), b);
        SHCreateDirectoryExW(0, run.s, 0);
        // The master, as cap_encoder opens it (cap_colours)
        const AVCodec *nv = avcodec_find_encoder_by_name("h264_nvenc");
        AVCodecContext *m = avcodec_alloc_context3(nv);
        m->width = W, m->height = H, m->pix_fmt = AV_PIX_FMT_D3D11, m->hw_frames_ctx = av_buffer_ref(pool);
        m->time_base = {1, 30}, m->framerate = {30, 1}, m->max_b_frames = 0;
        m->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        m->color_range = AVCOL_RANGE_MPEG, m->colorspace = AVCOL_SPC_BT470BG;
        m->color_primaries = AVCOL_PRI_BT709, m->color_trc = AVCOL_TRC_IEC61966_2_1;
        T(avcodec_open2(m, nv, 0) >= 0);
        PvFile mf;
        T(pv_file_open(&mf, path_join(run, L"master.mkv"), "matroska", m));
        PvCapture pc = {};
        AVPacket *pkt = av_packet_alloc();
        for (i64 slot = 0; slot < 10; slot++) {
            AVFrame *hf = av_frame_alloc();
            T(av_hwframe_get_buffer(pool, hf, 0) >= 0 && av_hwframe_transfer_data(hf, sw, 0) >= 0);
            hf->colorspace = AVCOL_SPC_RGB, hf->color_range = AVCOL_RANGE_JPEG;
            hf->pts = slot;
            T(avcodec_send_frame(m, hf) >= 0);
            pv_cap_put(&pc, run, 30, 60, "h264_nvenc", hf, slot);
            av_frame_free(&hf);
            while (avcodec_receive_packet(m, pkt) >= 0) {
                T(pv_file_write(&mf, pkt, m->time_base));
                av_packet_unref(pkt);
            }
        }
        avcodec_send_frame(m, 0);
        while (avcodec_receive_packet(m, pkt) >= 0) {
            T(pv_file_write(&mf, pkt, m->time_base));
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
        T(pv_file_close(&mf, true));
        avcodec_free_context(&m);
        T(pc.on && !pc.off);
        pv_cap_end(&pc);
        i32 y = 0, cb = 0, cr = 0;
        T(pv_test_pixel(path_join(run, L"p_00000.mkv"), &y, &cb, &cr));
        printf("test_preview_colours: binds %u: buffer preview %d %d %d (want %d %d %d)\n", binds[b], y, cb, cr,
               want_y, want_cb, want_cr);
        T(abs(y - want_y) <= 3 && abs(cb - want_cb) <= 3 && abs(cr - want_cr) <= 3);
        T(pv_test_pixel(path_join(run, L"master.mkv"), &y, &cb, &cr));
        printf("test_preview_colours: master %d %d %d (BT.601 limited range: %d %d %d)\n", y, cb, cr, sd_y, sd_cb,
               sd_cr);
        T(abs(y - sd_y) <= 3 && abs(cb - sd_cb) <= 3 && abs(cr - sd_cr) <= 3);
        T(pv_build_file(path_join(run, L"master.mkv"), path_join(run, L"clip.mp4")));
        T(pv_test_pixel(path_join(run, L"clip.mp4"), &y, &cb, &cr));
        printf("test_preview_colours: clip preview %d %d %d\n", y, cb, cr);
        T(abs(y - want_y) <= 3 && abs(cb - want_cb) <= 3 && abs(cr - want_cr) <= 3);
        static const wchar_t *const made[] = {L"p_00000.mkv", L"master.mkv", L"clip.mp4"};
        for (const wchar_t *n : made) DeleteFileW(path_join(run, n).s);
        T(RemoveDirectoryW(run.s));
        av_buffer_unref(&pool);
    }
    av_frame_free(&sw);
    av_buffer_unref(&dev);
}

// Y, Cb, Cr of an sRGB colour in BT.709 (hd) or BT.601, at full or limited range.
static void test_yuv_of(i32 r, i32 g, i32 b, bool hd, bool full, i32 *y, i32 *cb, i32 *cr)
{
    f64 kr = hd ? 0.2126 : 0.299, kb = hd ? 0.0722 : 0.114;
    f64 l = kr * r + (1 - kr - kb) * g + kb * b;
    f64 ys = full ? 1.0 : 219.0 / 255, cs = full ? 1.0 : 224.0 / 255;
    *y = (i32)lround((full ? 0 : 16) + ys * l);
    *cb = (i32)lround(128 + cs * (b - l) / (2 * (1 - kb)));
    *cr = (i32)lround(128 + cs * (r - l) / (2 * (1 - kr)));
}

// A master of one colour, made as the recorder makes one: the screen's BGRA (tagged as gfxcapture tags it) on the GPU
// of D3D11 adapter `adapter` (-1: the default one), then `filter` (capture_filter's), then cap_encoder's `encoder`,
// at `size`. False when that GPU can't run it.
static bool test_colour_master(const char *encoder, const char *filter, i32 adapter, const Path &file,
                               const char *size = "1280x720")
{
    Capture c = {};
    CapRun r = {};
    t_media_lines = cap_line; // a GPU that can't run it says so on its own lines, which aren't the test's
    t_media_lines_ctx = &c;
    char a[8];
    snprintf(a, sizeof a, "%d", adapter);
    bool ok = adapter < 0 || av_hwdevice_ctx_create(&r.device, AV_HWDEVICE_TYPE_D3D11VA, a, 0, 0) >= 0;
    char graph[384];
    snprintf(graph, sizeof graph,
             "color=c=0xC86432:s=%s:r=30:d=0.2,format=bgra,"
             "setparams=range=pc:colorspace=gbr:color_primaries=bt709:color_trc=iec61966-2-1,hwupload%s",
             size, filter);
    ok = ok && cap_graph(&c, &r, graph, true) && cap_pull(&c, &r) && cap_encoder(&c, &r, encoder, 0, 30, true, r.frame);
    PvFile out = {};
    ok = ok && pv_file_open(&out, file, "matroska", r.enc);
    for (i64 n = 0; ok; n++) {
        r.frame->pts = n;
        AVFrame *f = cap_nv12(&r, r.frame); // as cap_encode gives it
        ok = f && avcodec_send_frame(r.enc, f) >= 0;
        av_frame_unref(r.frame);
        while (ok && avcodec_receive_packet(r.enc, r.pkt) >= 0) ok = pv_file_write(&out, r.pkt, r.enc->time_base);
        if (ok && !cap_pull(&c, &r)) break;
    }
    ok = ok && r.closed && avcodec_send_frame(r.enc, 0) >= 0;
    while (ok && avcodec_receive_packet(r.enc, r.pkt) >= 0) ok = pv_file_write(&out, r.pkt, r.enc->time_base);
    ok = pv_file_close(&out, ok) && ok;
    cap_run_free(&r);
    t_media_lines = 0;
    return ok;
}

// The matrix a file's tags name, BT.601's two names counted as one; -1 when they name no YUV matrix.
static i32 test_yuv_matrix(i32 space)
{
    if (space == AVCOL_SPC_BT470BG || space == AVCOL_SPC_SMPTE170M) return AVCOL_SPC_BT470BG;
    return space == AVCOL_SPC_BT709 ? AVCOL_SPC_BT709 : -1;
}

// A file's tags, in its header and in its H.264 stream, name the colours its picture of (200, 100, 50) decodes to, as
// a player decodes it (AMF's stream leaves the matrix out, for the header to name). `what` names the file in the
// lines printed.
static void test_colours_true(const Path &file, const char *what)
{
    StreamHead h = {};
    i32 y = 0, cb = 0, cr = 0, range = 0, space = 0, wy, wcb, wcr;
    T(stream_head(file, &h) && pv_test_pixel(file, &y, &cb, &cr, &range, &space));
    test_yuv_of(200, 100, 50, h.space == AVCOL_SPC_BT709, h.range == AVCOL_RANGE_JPEG, &wy, &wcb, &wcr);
    printf("test_master_colours: %s: header range %d matrix %d, stream range %d matrix %d, %d %d %d (want %d %d %d)\n",
           what, h.range, h.space, range, space, y, cb, cr, wy, wcb, wcr);
    T(test_yuv_matrix(h.space) >= 0 &&
      (space == AVCOL_SPC_UNSPECIFIED || test_yuv_matrix(h.space) == test_yuv_matrix(space)));
    T(h.range != AVCOL_RANGE_UNSPECIFIED && h.range == range);
    T(abs(y - wy) <= 2 && abs(cb - wcb) <= 2 && abs(cr - wcr) <= 2);
}

// Each way the recorder makes a master tags it with the colours it is coded in, the same in the file's header as in
// the H.264 stream. Every encoder this PC has, on whichever of its GPUs runs it, at the screen's size and scaled. A
// re-encode of a master and a copy of its stream into MP4, as a Share makes them, carry the colours on.
// Monitors on every GPU: the first GPU's outputs come first, in its own order, so a PC with one GPU numbers its
// monitors as it always has; a monitor's GPU and output index there go into the capture (ddagrab counts per GPU).
// A second GPU's own encoders are tested there: on a PC with an AMD GPU beside the first, AMF's H.264 works on it.
TEST(test_monitors_every_gpu)
{
    HMONITOR first[16];
    i32 nf = 0;
    IDXGIFactory1 *factory = 0;
    T(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
    IDXGIAdapter1 *a0 = 0;
    if (factory->EnumAdapters1(0, &a0) == S_OK) {
        IDXGIOutput *out = 0;
        for (UINT o = 0; nf < 16 && a0->EnumOutputs(o, &out) == S_OK; o++) {
            DXGI_OUTPUT_DESC d = {};
            out->GetDesc(&d);
            out->Release();
            first[nf++] = d.Monitor;
        }
        a0->Release();
    }
    i32 n = 0;
    bool order = true;
    monitors_each([&](i32 adapter, i32 output, const DXGI_OUTPUT_DESC &d) {
        if (n < nf) order = order && adapter == 0 && output == n && d.Monitor == first[n];
        n++;
        return true;
    });
    T(order && n >= nf);
    for (i32 i = 0; i < n; i++) {
        i32 w, h, hz, adapter = -1, output = -1;
        u64 hmon;
        T(monitor_mode(i, &w, &h, &hz, &hmon, &adapter, &output) && hmon && adapter >= 0 && output >= 0);
        if (i < nf) T(adapter == 0 && output == i && hmon == (u64)(uintptr_t)first[i]);
    }
    i32 w, h, hz;
    u64 hmon;
    T(!monitor_mode(n, &w, &h, &hz, &hmon));
    // The capture runs on the monitor's GPU, and ddagrab counts its outputs there
    RecSettings rs = {};
    rs.fps = 60;
    str_set(rs.codec.s, "h264");
    rs.output_idx = 3, rs.dxgi_output = 1, rs.gpu = 2;
    CapSpec spec;
    capture_spec(&spec, VENDOR_CPU, rs, false);
    T(spec.gpu == 2 && (spec.test || strstr(spec.graph, "ddagrab=output_idx=1:")));
    // A second AMD GPU's own encoders
    IDXGIAdapter1 *a1 = 0;
    if (factory->EnumAdapters1(1, &a1) == S_OK) {
        DXGI_ADAPTER_DESC1 d = {};
        a1->GetDesc1(&d);
        a1->Release();
        if (d.VendorId == 0x1002) {
            u8 works = works_on_gpu(1, "h264");
            T((works & (1 << VENDOR_AMF)) && (works & (1 << VENDOR_CPU)));
            printf("test_monitors_every_gpu: GPU 1 (AMD) records H.264 with AMF\n");
        }
    }
    factory->Release();
}

TEST(test_master_colours)
{
    media_init();
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path file = {}, share = {};
    swprintf(file.s, MAX_PATH, L"%srekodr-test-mastercolour-%u.mkv", temp, GetCurrentProcessId());
    swprintf(share.s, MAX_PATH, L"%srekodr-test-mastercolour-%u.mp4", temp, GetCurrentProcessId());
    i32 made = 0;
    for (i32 v = 0; v < VENDOR_COUNT; v++)
        for (i32 scaled = 0; scaled < 2; scaled++) {
            char filter[160], what[64];
            capture_filter_scaled(v, scaled ? 960 : 0, scaled ? 540 : 0, filter, sizeof filter);
            const char *enc = encoder_name(v, "h264");
            i32 adapter = -1;
            while (adapter < 4 && !test_colour_master(enc, filter, adapter, file)) adapter++;
            if (adapter == 4) continue;
            made++;
            snprintf(what, sizeof what, "%s%s", enc, scaled ? " scaled" : "");
            test_colours_true(file, what);
            for (i32 copy = 0; copy < 2; copy++) {
                MediaJob j;
                media_job_reset(&j);
                media_add_input(&j, file, false);
                if (!copy) j.graph = "[0:v]scale=640:360,format=yuv420p[v]";
                MediaOut *o = media_add_output(&j, copy ? "0:v" : "v", copy != 0);
                if (!copy) str_set(o->encoder, "libx264"), str_set(o->opts, "preset=ultrafast");
                o->is_default = true;
                j.out_path = share;
                str_set(j.out_format, "mp4");
                T(media_run(&j) == 0);
                snprintf(what, sizeof what, "%s%s, %s", enc, scaled ? " scaled" : "", copy ? "copied" : "re-encoded");
                test_colours_true(share, what);
                DeleteFileW(share.s);
            }
            DeleteFileW(file.s);
        }
    T(made >= 2);
}

// A clip's preview: 540 lines at the clip's frame rate up to 60, its timing, and its audio streams copied as they are
// with their titles.
TEST(test_preview_clip)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_preview_clip", "no ffmpeg");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    static const struct { const char *rate; i32 secs, want; } cases[] = {{"60", 3, 180}, {"120", 2, 120}};
    for (const auto &k : cases) {
        Path clip = {}, out = {};
        swprintf(clip.s, MAX_PATH, L"%srekodr-test-pvclip-%u-%hs.mkv", temp, GetCurrentProcessId(), k.rate);
        swprintf(out.s, MAX_PATH, L"%s.preview.mp4", clip.s);
        char src[96], secs[8];
        snprintf(src, sizeof src, "testsrc2=size=1280x720:rate=%s:duration=%d", k.rate, k.secs);
        snprintf(secs, sizeof secs, "%d", k.secs);
        const char *gen[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-f", "lavfi", "-i", src, "-f",
                             "lavfi", "-i", "sine=f=440", "-f", "lavfi", "-i", "sine=f=880", "-map", "0", "-map", "1",
                             "-map", "2", "-t", secs, "-c:v", "libx264", "-preset", "ultrafast", "-bf", "2",
                             "-pix_fmt", "yuv420p", "-c:a", "aac", "-metadata:s:a:0", "title=Game",
                             "-metadata:s:a:1", "title=Mic"};
        wchar_t args[2048] = {};
        arg_list(args, COUNT(args), gen, COUNT(gen));
        cmd_arg(args, COUNT(args), clip.s);
        T(proc_run(ffmpeg.s, args, 60000, 0, 0) == 0);
        T(pv_build_file(clip, out));
        PvProbe cq, pq;
        T(pv_test_probe(clip, &cq) && pv_test_probe(out, &pq));
        T(pq.w == 960 && pq.h == 540 && pq.yuv420 && pq.bt709 && pq.limited && pq.key_first);
        T(pq.max_key_gap <= 6 && abs(pq.frames - k.want) <= 2 && fabs(pq.first_s - cq.first_s) < 0.002);
        T(pq.audio == 2 && !strcmp(pq.titles[0], "Game") && !strcmp(pq.titles[1], "Mic"));
        Path part = {};
        swprintf(part.s, MAX_PATH, L"%s.part", out.s);
        T(GetFileAttributesW(part.s) == INVALID_FILE_ATTRIBUTES);
        DeleteFileW(clip.s);
        DeleteFileW(out.s);
    }
}

// A capture that isn't a window's and ends by itself (a monitor's capture item closing) is built again in place: the
// run goes on with no gap, every segment 2 s. The test picture ends every 1.5 s here, as a closing item would.
TEST(test_capture_closed)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path run_dir = {};
    swprintf(run_dir.s, MAX_PATH, L"%srekodr-test-closed-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, run_dir.s, 0);
    RecSettings rs = {};
    rs.test_source = true;
    rs.fps = 30;
    rs.bitrate_mbps = 4;
    rs.peak_factor = 2;
    str_set(rs.codec.s, "h264");
    static CapSpec spec;
    capture_spec(&spec, VENDOR_CPU, rs, false);
    str_set(spec.graph, "testsrc2=size=640x360:rate=30:duration=1.5,realtime,format=yuv420p");
    Capture *c = capture_start(spec, run_dir);
    T(c != 0);
    u64 t0 = GetTickCount64();
    while (c && capture_code(c) < 0 && c->out_us < 4500000 && GetTickCount64() - t0 < 20000) Sleep(50);
    T(c && capture_code(c) < 0 && c->out_us >= 4500000 && c->renewals >= 2);
    if (c) capture_stop(c, 0, true, 5000);
    T(c && capture_code(c) == 0 && !rec_error(*c));
    char *list = read_file(path_join(run_dir, L"list.csv").s, 0);
    i32 listed = 0, short_ones = 0;
    f64 last_end = 0, last_len = 0;
    bool joined = true;
    for (char *l = list; l && *l;) {
        char *line_end = strchr(l, '\n');
        if (line_end) *line_end++ = 0;
        char name[64];
        f64 start = 0, end = 0;
        if (sscanf(l, "%63[^,],%lf,%lf", name, &start, &end) == 3) {
            joined &= fabs(start - last_end) < 0.05;
            if (listed && fabs(last_len - 2) > 0.05) short_ones++;
            last_end = end;
            last_len = end - start;
            listed++;
        }
        l = line_end ? line_end : l + strlen(l);
    }
    free(list);
    T(listed >= 3 && joined && !short_ones && last_end >= 4.4);
    if (c) capture_release(c);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(run_dir, L"*").s, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(path_join(run_dir, fd.cFileName).s);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    T(RemoveDirectoryW(run_dir.s));
}

// A one-frame last segment (the same start and end in list.csv) is unlisted and deleted; a last segment of more than
// one frame stays. A run whose only segment is one frame is told apart, for the capture to delete the run.
TEST(test_capture_one_frame_tail)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-test-tail-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, dir.s, 0);
    auto put = [&](const wchar_t *name, const char *text) {
        FILE *f = _wfopen(path_join(dir, name).s, L"wb");
        if (f) fputs(text, f), fclose(f);
    };
    auto list = [&]() {
        char *t = read_file(path_join(dir, L"list.csv").s, 0);
        static char out[256];
        snprintf(out, sizeof out, "%s", t ? t : "");
        free(t);
        return (const char *)out;
    };
    auto there = [&](const wchar_t *name) { return GetFileAttributesW(path_join(dir, name).s) != INVALID_FILE_ATTRIBUTES; };
    put(L"v_00000.mkv", "x");
    put(L"v_00001.mkv", "x");
    put(L"list.csv", "v_00000.mkv,0.000000,2.000000\nv_00001.mkv,2.000000,2.000000\n");
    T(!cap_drop_one_frame_tail(dir));
    T(!strcmp(list(), "v_00000.mkv,0.000000,2.000000\n") && there(L"v_00000.mkv") && !there(L"v_00001.mkv"));
    put(L"v_00001.mkv", "x");
    put(L"list.csv", "v_00000.mkv,0.000000,2.000000\nv_00001.mkv,2.000000,2.033000\n");
    T(!cap_drop_one_frame_tail(dir));
    T(strstr(list(), "v_00001.mkv") && there(L"v_00001.mkv"));
    put(L"list.csv", "v_00000.mkv,0.000000,0.000000\n");
    T(cap_drop_one_frame_tail(dir) && !there(L"list.csv.tmp"));
    put(L"anchor.txt", "1");
    cap_remove_run(dir);
    T(GetFileAttributesW(dir.s) == INVALID_FILE_ATTRIBUTES);
}

// A capture stopped before its first frame writes nothing, and its run folder goes: the picture here starts 1 s in,
// and the stop is asked for at once.
// The scrub copy switch: off from the start, a run writes its segments and no preview copies; turned off during a
// run, the segments finished before keep theirs and none come after
TEST(test_capture_scrub_copy)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    RecSettings rs = {};
    rs.test_source = true;
    rs.fps = 30;
    rs.bitrate_mbps = 4;
    rs.peak_factor = 2;
    str_set(rs.codec.s, "h264");
    str_set(rs.preset.s, "p1");
    str_set(rs.rate_control.s, "vbr");
    static CapSpec spec;
    capture_spec(&spec, VENDOR_CPU, rs, false);
    snprintf(spec.graph, sizeof spec.graph, "testsrc2=size=320x240:rate=30,realtime,format=yuv420p");
    auto has = [](const Path &dir, const wchar_t *fmt, i32 n) {
        wchar_t name[32];
        swprintf(name, COUNT(name), fmt, n);
        return GetFileAttributesW(path_join(dir, name).s) != INVALID_FILE_ATTRIBUTES;
    };
    for (i32 pass = 0; pass < 2; pass++) { // 0: off from the start, 1: on, then off after the first segments
        Path run_dir = {};
        swprintf(run_dir.s, MAX_PATH, L"%srekodr-test-scrub-%u-%d", temp, GetCurrentProcessId(), pass);
        SHCreateDirectoryExW(0, run_dir.s, 0);
        Capture *c = capture_start(spec, run_dir, -1, 0, pass == 1);
        T(c != 0);
        if (!c) continue;
        u64 t0 = GetTickCount64();
        if (pass == 1) {
            while (capture_code(c) < 0 && c->out_us < 4300000 && GetTickCount64() - t0 < 20000) Sleep(20);
            InterlockedExchange(&c->no_scrub, 1);
        }
        while (capture_code(c) < 0 && c->out_us < 8500000 && GetTickCount64() - t0 < 30000) Sleep(20);
        capture_stop(c, 0, true, 5000);
        T(capture_code(c) == 0);
        T(has(run_dir, L"v_%05d.mkv", 0) && has(run_dir, L"v_%05d.mkv", 3));
        if (pass == 0) {
            for (i32 n = 0; n < 6; n++) T(!has(run_dir, L"p_%05d.mkv", n) && !has(run_dir, L"p_%05d.mkv.part", n));
        } else {
            T(has(run_dir, L"p_%05d.mkv", 0) && has(run_dir, L"p_%05d.mkv", 1)); // finished before it was turned off
            for (i32 n = 3; n < 6; n++) T(!has(run_dir, L"p_%05d.mkv", n) && !has(run_dir, L"p_%05d.mkv.part", n));
        }
        capture_release(c);
        remove_tree(run_dir);
    }
}

TEST(test_capture_stop_first)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path run_dir = {};
    swprintf(run_dir.s, MAX_PATH, L"%srekodr-test-stopfirst-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, run_dir.s, 0);
    RecSettings rs = {};
    rs.test_source = true;
    rs.fps = 30;
    rs.bitrate_mbps = 4;
    rs.peak_factor = 2;
    str_set(rs.codec.s, "h264");
    str_set(rs.preset.s, "p1");
    str_set(rs.rate_control.s, "vbr");
    static CapSpec spec;
    capture_spec(&spec, VENDOR_CPU, rs, false);
    snprintf(spec.graph, sizeof spec.graph, "testsrc2=size=320x240:rate=30,realtime,trim=start=1,format=yuv420p");
    Capture *c = capture_start(spec, run_dir);
    T(c != 0);
    if (!c) return;
    capture_stop(c, 0, true, 5000);
    u64 t0 = GetTickCount64();
    while (GetFileAttributesW(run_dir.s) != INVALID_FILE_ATTRIBUTES && GetTickCount64() - t0 < 5000) Sleep(20);
    T(capture_code(c) == 0 && c->frames == 0);
    T(GetFileAttributesW(run_dir.s) == INVALID_FILE_ATTRIBUTES);
    capture_release(c);
    if (GetFileAttributesW(run_dir.s) != INVALID_FILE_ATTRIBUTES) remove_tree(run_dir);
}

// The window main asks for is recorded, or nothing is: one that closed records nothing, and one that couldn't be
// recorded stands in as its monitor only while it's in front (these windows never are: they're never shown).
TEST(test_rec_window_plan)
{
    T(rec_window_plan(0, 0) == WIN_RECORD);
    HWND w = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 10, 10, 0, 0, 0, 0);
    T(w != 0);
    u64 h = (u64)(intptr_t)w;
    T(rec_window_plan(h, 0) == WIN_RECORD);
    T(rec_window_plan(h, h) == WIN_NONE); // couldn't be recorded, and not in front
    DestroyWindow(w);
    T(rec_window_plan(h, 0) == WIN_NONE); // closed: never the monitor in its place
    T(rec_window_plan(h, h) == WIN_NONE);
}

// Capture memory: a game whose window couldn't be recorded starts on its monitor, its window is tried again after a
// week or on another Windows build (once, counting as that week's try), and a recorded window takes it off the list
TEST(test_capmem)
{
    static CapMem m;
    m = {};
    i32 plan;
    T(!capmem_plan(&m, "game.exe", "26100", 1000, &plan) && plan == CAPMEM_WINDOW);
    capmem_bad(&m, "game.exe", "26100", 1000);
    T(m.n == 1);
    T(!capmem_plan(&m, "game.exe", "26100", 1000 + 3600, &plan) && plan == CAPMEM_MONITOR);
    T(!capmem_plan(&m, "other.exe", "26100", 1000, &plan) && plan == CAPMEM_WINDOW);
    // a week on: the window once more, then the monitor for another week
    i64 week = 1000 + CAPMEM_RETRY_S;
    T(capmem_plan(&m, "game.exe", "26100", week, &plan) && plan == CAPMEM_RETRY);
    T(!capmem_plan(&m, "game.exe", "26100", week + 60, &plan) && plan == CAPMEM_MONITOR);
    // another Windows build: tried again at once
    T(capmem_plan(&m, "game.exe", "26200", week + 120, &plan) && plan == CAPMEM_RETRY);
    // a clock set back doesn't keep it on the monitor for good
    T(capmem_plan(&m, "game.exe", "26200", 10, &plan) && plan == CAPMEM_RETRY);

    // saved and loaded as it was
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path file = {};
    swprintf(file.s, MAX_PATH, L"%srekodr-test-capture-%u.tsv", temp, GetCurrentProcessId());
    capmem_bad(&m, "b.exe", "26100", 5000);
    capmem_save(m, file);
    static CapMem l;
    l = {};
    capmem_load(&l, file);
    T(l.n == 2 && !strcmp(l.e[0].exe.s, "game.exe") && !strcmp(l.e[0].build, "26200") && l.e[0].tried == 10 &&
      !strcmp(l.e[1].exe.s, "b.exe") && l.e[1].tried == 5000);
    DeleteFileW(file.s);
    capmem_load(&l, file);
    T(l.n == 0); // no file: nothing listed

    // recorded: off the list
    T(capmem_ok(&m, "game.exe") && m.n == 1 && !strcmp(m.e[0].exe.s, "b.exe"));
    T(!capmem_ok(&m, "game.exe"));
    // a full list drops its oldest try
    m = {};
    for (i32 i = 0; i < CAPMEM_MAX; i++) {
        char exe[32];
        snprintf(exe, sizeof exe, "g%d.exe", i);
        capmem_bad(&m, exe, "26100", 100 + i);
    }
    capmem_bad(&m, "new.exe", "26100", 9999);
    T(m.n == CAPMEM_MAX && capmem_find(m, "g0.exe") < 0 && capmem_find(m, "new.exe") >= 0 && capmem_find(m, "g1.exe") >= 0);
}

// The encoder's options: each vendor's names for the rate control, and the player's own, written as for the command
// line, last.
TEST(test_capture_opts)
{
    AsRealCopy real;
    RecSettings rs = {};
    rs.fps = 60;
    rs.bitrate_mbps = 20;
    rs.peak_factor = 1.5f;
    rs.cq = 23;
    rs.spatial_aq = true;
    str_set(rs.codec.s, "h264");
    str_set(rs.preset.s, "p4");
    str_set(rs.rate_control.s, "vbr");
    str_set(rs.encoder_args, "-rc-lookahead 20 -b:v 25M -tune:v \"hq ll\" stray");
    static CapSpec c;
    capture_spec(&c, VENDOR_NVENC, rs, true);
    auto get = [&](const char *k) -> const char * {
        for (i32 i = 0; i < c.opts.n; i++)
            if (!strcmp(c.opts.o[i].k, k)) return c.opts.o[i].v;
        return "";
    };
    T(!strcmp(c.encoder, "h264_nvenc") && !strcmp(get("preset"), "p4") && !strcmp(get("rc"), "vbr"));
    T(!strcmp(get("maxrate"), "30000k") && !strcmp(get("spatial-aq"), "1") && !strcmp(get("g"), "120") && !strcmp(get("bf"), "0"));
    T(!strcmp(get("rc-lookahead"), "20") && !strcmp(get("b"), "25M") && !strcmp(get("tune"), "hq ll"));
    str_set(rs.rate_control.s, "cq");
    rs.encoder_args[0] = 0;
    capture_spec(&c, VENDOR_CPU, rs, true);
    T(!strcmp(c.encoder, "libx264") && !strcmp(get("crf"), "23") && !strcmp(get("sc_threshold"), "0") && !get("b")[0]);
    str_set(rs.codec.s, "av1");
    capture_spec(&c, VENDOR_AMF, rs, false);
    T(!strcmp(c.encoder, "av1_amf") && !strcmp(get("rc"), "cqp") && !strcmp(get("qp_i"), "115") && !strcmp(get("aq_mode"), "caq"));
    T(strstr(c.graph, "ddagrab=output_idx=0:framerate=60:") != 0);
}

// The bar's time box: typed digits (or colon-split fields) fill the seconds, minutes and hours from the right on
// both clocks, a missing hour or am/pm is kept, the time as shown reads back, a clock time lands on its day, and In
// can't be set at or after Out (nor Out at or before In) while the playhead is kept on footage
TEST(test_timeline_time_box)
{
    KitClock c;
    KitClock am = {9, 30, 0, 0}, pm = {21, 30, 0, 0}; // the time being changed
    T(kit_clock_typed("221514", true, am, &c) && c.h == 22 && c.m == 15 && c.s == 14 && c.ms == 0);
    T(kit_clock_typed("51520", true, am, &c) && c.h == 5 && c.m == 15 && c.s == 20);
    T(kit_clock_typed("1520", true, pm, &c) && c.h == 21 && c.m == 15 && c.s == 20); // no hour: keeps it
    T(kit_clock_typed("520", false, pm, &c) && c.h == 21 && c.m == 5 && c.s == 20);
    T(kit_clock_typed("1520a", false, pm, &c) && c.h == 9 && c.m == 15);
    T(kit_clock_typed("5:20", true, pm, &c) && c.h == 21 && c.m == 5 && c.s == 20); // colons: fields from the right
    T(kit_clock_typed("22:15:14", true, am, &c) && c.h == 22 && c.m == 15 && c.s == 14);
    T(kit_clock_typed("13:04:05.6", true, am, &c) && c.h == 13 && c.m == 4 && c.s == 5 && c.ms == 600);
    T(kit_clock_typed("221514.61", true, am, &c) && c.ms == 610 && kit_clock_typed("221514.617", true, am, &c) &&
      c.ms == 617 && kit_clock_typed("221514.007", true, am, &c) && c.ms == 7);
    T(kit_clock_typed("101514.25", false, am, &c) && c.h == 10 && c.ms == 250); // keeps am
    T(kit_clock_typed("101514", false, pm, &c) && c.h == 22);                    // keeps pm
    T(kit_clock_typed("101514p", false, am, &c) && c.h == 22 && c.m == 15 && c.s == 14);
    T(kit_clock_typed("120000a", false, pm, &c) && c.h == 0);
    T(kit_clock_typed("1:04:05.6 pm", false, am, &c) && c.h == 13 && c.m == 4 && c.s == 5 && c.ms == 600);
    T(!kit_clock_typed("240000", true, am, &c) && !kit_clock_typed("136000", true, am, &c));
    T(!kit_clock_typed("130000", false, am, &c) && !kit_clock_typed("15:20:00", false, am, &c)); // no hour 13
    T(!kit_clock_typed("5:60", true, am, &c) && !kit_clock_typed("5:200", true, am, &c));
    T(!kit_clock_typed("5:", true, am, &c));
    T(!kit_clock_typed("1:2:3:4", true, am, &c) && !kit_clock_typed(":20", true, am, &c));
    T(!kit_clock_typed("", true, am, &c) && !kit_clock_typed("noon", false, am, &c));
    T(!kit_clock_typed("1234567", true, am, &c) && !kit_clock_typed("101514p", true, am, &c));
    T(!kit_clock_typed("1.2.3", true, am, &c) && !kit_clock_typed("221514.6170", true, am, &c));
    i64 base = 1796880000LL * 1000000; // a December afternoon
    i64 t = tl_clock_us(tl_clock_of(base + 1234567 * 1000LL), base, base, base + TL_DAY);
    T(t == base + 1234567 * 1000LL);
    // Across midnight: 23:50 typed at 00:10 is last night's when the footage reaches back to it, else tonight's
    SYSTEMTIME m = local_time(base);
    m.wHour = 0, m.wMinute = 10, m.wSecond = 0, m.wMilliseconds = 0;
    i64 ten_past = replay_local_us(m);
    KitClock late = {23, 50, 0, 0};
    T(tl_clock_us(late, ten_past, ten_past - 3600 * TL_SEC, ten_past) == ten_past - 20 * 60 * TL_SEC);
    i64 eleven = ten_past + (22 * 60 + 50) * 60 * TL_SEC; // 23:00 that day
    T(tl_clock_us(late, eleven, ten_past, ten_past + TL_DAY) == eleven + 50 * 60 * TL_SEC);

    static BufferIdx b;
    b = {};
    Timeline &tl = g_app.timeline;
    BufferIdx *idx = tl.idx;
    i64 in = tl.sel_in, out = tl.sel_out, play = tl.playhead_us, span = tl.view_span_us, end = tl.view_end_us;
    bool follow = tl.follow;
    i64 t0 = base, now = base + 3600 * TL_SEC;
    b.oldest_us = t0, b.newest_us = now;
    tl.idx = &b;
    tl.sel_in = t0 + 100 * TL_SEC;
    tl.sel_out = t0 + 200 * TL_SEC;
    tl.view_span_us = 600 * TL_SEC;
    tl.view_end_us = now;
    g_tl_edit.what = TL_EDIT_IN;
    T(!tl_edit_apply(t0 + 200 * TL_SEC, now) && tl.sel_in == t0 + 100 * TL_SEC);
    T(tl_edit_apply(t0 + 50 * TL_SEC, now) && tl.sel_in == t0 + 50 * TL_SEC);
    T(tl_edit_apply(t0 - 50 * TL_SEC, now) && tl.sel_in == t0); // before the footage: its start
    g_tl_edit.what = TL_EDIT_OUT;
    T(!tl_edit_apply(t0, now) && tl.sel_out == t0 + 200 * TL_SEC); // at In, which is now the footage's start
    T(tl_edit_apply(now + 50 * TL_SEC, now) && tl.sel_out == now); // after it: its end
    g_tl_edit.what = TL_EDIT_PLAY;
    T(tl_edit_apply(now + 60 * TL_SEC, now) && tl.playhead_us == now); // after it: its end
    T(tl_edit_apply(t0 + 60 * TL_SEC, now) && tl.playhead_us == t0 + 60 * TL_SEC);
    T(!tl.follow && tl.view_end_us - tl.view_span_us <= tl.playhead_us && tl.playhead_us <= tl.view_end_us);
    // On footage, a typed time lands on the nearest frame of the run there, at that run's own frame rate whatever
    // the setting is now: .617 is frame 37 of its second at 60 fps and frame 19 (.633) at 30 fps; a run that doesn't
    // say its rate keeps the time as typed
    static VideoRun runs[3];
    static VideoSeg segs[3];
    i32 rates[3] = {60, 30, 0};
    for (i32 i = 0; i < 3; i++) {
        runs[i] = {}, segs[i] = {};
        runs[i].anchor_us = t0 + i * 1000 * TL_SEC, runs[i].fps = rates[i];
        runs[i].first_seg = i, runs[i].seg_count = 1;
        segs[i].start_us = runs[i].anchor_us, segs[i].end_us = runs[i].anchor_us + 1000 * TL_SEC, segs[i].run = i;
    }
    b.runs = runs, b.run_count = 3, b.segs = segs, b.seg_count = 3, b.newest_us = t0 + 3000 * TL_SEC;
    i32 setting = g_app.config.fps;
    g_app.config.fps = 144;
    tl.sel_in = 0, tl.sel_out = t0 + 3000 * TL_SEC;
    g_tl_edit.what = TL_EDIT_IN;
    T(tl_edit_apply(t0 + 50 * TL_SEC + 617000, now) && tl.sel_in == t0 + 50 * TL_SEC + 616667);
    T(tl_edit_apply(t0 + 1050 * TL_SEC + 617000, now) && tl.sel_in == t0 + 1050 * TL_SEC + 633333);
    T(tl_edit_apply(t0 + 2050 * TL_SEC + 617000, now) && tl.sel_in == t0 + 2050 * TL_SEC + 617000);
    g_app.config.fps = setting;
    g_tl_edit.what = TL_EDIT_NONE;
    tl.idx = idx, tl.sel_in = in, tl.sel_out = out, tl.playhead_us = play;
    tl.view_span_us = span, tl.view_end_us = end, tl.follow = follow;
}

// The save panel's game: picking the guess is no pick, another game is, and Delete footage asks only when nothing
// is saving for the editor or sharing, and only for the buffer's own footage
TEST(test_timeline_game_pick)
{
    static BufferIdx b;
    b = {};
    Timeline &tl = g_app.timeline;
    BufferIdx *idx = tl.idx;
    i64 in = tl.sel_in, out = tl.sel_out;
    bool job_edit = tl.job_edit;
    u8 share = tl.share_step;
    Path folder = tl.folder;
    b.oldest_us = 1796880000LL * 1000000, b.newest_us = b.oldest_us + 3600 * TL_SEC;
    tl.idx = &b;
    tl.sel_in = b.oldest_us + 100 * TL_SEC;
    tl.sel_out = b.oldest_us + 200 * TL_SEC;
    tl.game_pick[0] = 0;
    char game[96];
    tl_game_now(game, sizeof game);
    T(!strcmp(game, GAME_DESKTOP)); // no game played in it
    T(!tl_game_set(GAME_DESKTOP) && !tl.game_pick[0]);
    T(tl_game_set("Chess") && !strcmp(tl.game_pick, "Chess"));
    tl_game_now(game, sizeof game);
    T(!strcmp(game, "Chess"));
    T(tl_game_set(GAME_DESKTOP) && !tl.game_pick[0]); // back to the guess
    // A pick from the picker's list takes that game's exe along; a game with none in the list has none
    g_tl_game_count = 0;
    tl_games_add("Beta Game", "beta.exe");
    tl_games_add("Chess");
    T(tl_game_set("Beta Game") && !strcmp(tl.game_pick_exe, "beta.exe"));
    T(tl_game_set("Chess") && !tl.game_pick_exe[0]);
    T(tl_game_set(GAME_DESKTOP) && !tl.game_pick[0] && !tl.game_pick_exe[0]);
    g_tl_game_count = 0;
    // A save filed under a game keeps the exe it's given (a session's game renamed since), else the exe of the game
    // played in it by that name, the most played or not; another game has none
    static SaveSettings ss;
    ss = {};
    GameTime played[2] = {{"alpha.exe", 60 * TL_SEC}, {"beta.exe", 30 * TL_SEC}};
    char second[256];
    display_name(ss, "beta.exe", second, sizeof second);
    clean_name(second);
    T(!strcmp(save_game_exe(ss, played, 2, "Beta Before Renaming", "beta.exe"), "beta.exe"));
    T(!strcmp(save_game_exe(ss, played, 2, second, ""), "beta.exe"));
    T(!save_game_exe(ss, played, 2, "Chess", "")[0] && !save_game_exe(ss, played, 0, second, "")[0]);
    tl.folder = {};
    tl.job_edit = false;
    tl.share_step = TL_SHARE_NONE;
    T(tl_erase_ok());
    tl.job_edit = true;
    T(!tl_erase_ok());
    tl.job_edit = false;
    tl.share_step = TL_SHARE_SAVING;
    T(!tl_erase_ok());
    tl.share_step = TL_SHARE_NONE;
    wcscpy(tl.folder.s, L"C:\\old buffer");
    T(!tl_erase_ok());
    tl.folder = {};
    tl.sel_out = tl.sel_in;
    T(!tl_erase_ok());
    tl.idx = idx, tl.sel_in = in, tl.sel_out = out, tl.job_edit = job_edit, tl.share_step = share, tl.folder = folder;
}

// The bar's zoom button: the first press shows In/Out with 8% of the view free each side, the next the whole
// buffer, and clearing the selection makes the next press fit again. With no In/Out it only shows the whole buffer.
TEST(test_timeline_fit)
{
    static BufferIdx b;
    b = {};
    Timeline &tl = g_app.timeline;
    BufferIdx *idx = tl.idx;
    i64 span = tl.view_span_us, end = tl.view_end_us, play = tl.playhead_us, in = tl.sel_in, out = tl.sel_out;
    bool follow = tl.follow;
    i64 t0 = 1000 * TL_SEC, now = t0 + 3600 * TL_SEC;
    b.oldest_us = t0, b.newest_us = now;
    tl.idx = &b;
    tl.follow = true;
    tl.playhead_us = 0;
    tl.view_span_us = 60 * TL_SEC;
    T(tl_fit_next_all(false));
    tl_fit_press(b, false, now);
    T(tl.view_span_us == 3600 * TL_SEC * 30 / 28 && tl_fit_next_all(false));
    tl.view_span_us = 60 * TL_SEC;
    tl_fit_press(b, false, now);
    T(tl.view_span_us == 3600 * TL_SEC * 30 / 28);
    tl.sel_in = t0 + 1000 * TL_SEC;
    tl.sel_out = t0 + 1100 * TL_SEC;
    T(!tl_fit_next_all(true));
    tl_fit_press(b, true, now);
    i64 start = tl.view_end_us - tl.view_span_us;
    f64 before = (f64)(tl.sel_in - start) / tl.view_span_us;
    f64 after = (f64)(tl.view_end_us - tl.sel_out) / tl.view_span_us;
    T(!tl.follow && fabs(before - 0.08) < 0.001 && fabs(after - 0.08) < 0.001);
    T(tl_fit_next_all(true));
    tl_fit_press(b, true, now);
    T(tl.view_span_us == 3600 * TL_SEC * 30 / 28 && llabs(tl.view_end_us - (now + tl.view_span_us / 30)) < TL_SEC);
    T(!tl_fit_next_all(true));
    tl_fit_press(b, true, now);
    T(tl_fit_next_all(true) && tl_fit_next_all(false) && !tl_fit_next_all(true));
    tl_fit_next_all(false);
    tl.idx = idx, tl.view_span_us = span, tl.view_end_us = end, tl.playhead_us = play;
    tl.sel_in = in, tl.sel_out = out, tl.follow = follow;
}

// The Activity row shows only while Activity is recorded, whatever timeline_show says; then it follows it
TEST(test_timeline_activity_row_needs_recording)
{
    static Config cfg;
    cfg = {};
    static Layer l;
    l = {};
    l.kind = LAYER_VALUE;
    str_set(l.name, BUSY_LAYER);
    word_list_toggle(cfg.timeline_show, sizeof cfg.timeline_show, BUSY_LAYER);
    cfg.input_busy = false;
    T(!tl_data_shown(cfg, l));
    cfg.input_busy = true;
    T(tl_data_shown(cfg, l));
    word_list_toggle(cfg.timeline_show, sizeof cfg.timeline_show, BUSY_LAYER);
    T(!tl_data_shown(cfg, l));
    str_set(l.name, "Front window"); // other layers don't depend on it
    word_list_toggle(cfg.timeline_show, sizeof cfg.timeline_show, "Front window");
    cfg.input_busy = false;
    T(tl_data_shown(cfg, l));

    // The rows menu lists Activity greyed while it isn't recorded, with no Activity data at all too
    static Layer heads[2];
    heads[0] = l; // Front window
    static TlRowItem items[4];
    i32 n = tl_rows_list(cfg, heads, 1, items, COUNT(items));
    T(n == 2 && !strcmp(items[0].name, "Front window") && !items[0].greyed);
    T(!strcmp(items[1].name, BUSY_LAYER) && !strcmp(items[1].label, BUSY_LABEL) && items[1].greyed);
    heads[1] = {};
    heads[1].kind = LAYER_VALUE;
    str_set(heads[1].name, BUSY_LAYER);
    str_set(heads[1].label, BUSY_LABEL);
    n = tl_rows_list(cfg, heads, 2, items, COUNT(items)); // with data: listed once, greyed
    T(n == 2 && items[1].greyed);
    cfg.input_busy = true; // recorded: as every layer, listed only with data, and not greyed
    T(tl_rows_list(cfg, heads, 1, items, COUNT(items)) == 1);
    n = tl_rows_list(cfg, heads, 2, items, COUNT(items));
    T(n == 2 && !items[1].greyed);
}

// \ shows the whole buffer and, pressed again, the view before it exactly; a zoom or pan in between makes the next
// press show the whole buffer again. Shift+\ shows 15 s around the playhead, even one out of view. Ctrl+\ shows In to
// Out as the bar's button does and, again, the view before; with no In/Out it does nothing.
TEST(test_timeline_fit_toggle)
{
    static BufferIdx b;
    b = {};
    Timeline &tl = g_app.timeline;
    BufferIdx *idx = tl.idx;
    i64 span = tl.view_span_us, end = tl.view_end_us, play = tl.playhead_us;
    bool follow = tl.follow;
    i64 t0 = 1000 * TL_SEC, now = t0 + 3600 * TL_SEC, all = 3600 * TL_SEC * 30 / 28;
    b.oldest_us = t0, b.newest_us = now;
    tl.idx = &b;
    g_tl_fit_back = {};
    tl.playhead_us = t0 + 600 * TL_SEC;
    tl.follow = false;
    tl.view_span_us = 90 * TL_SEC;
    tl.view_end_us = t0 + 700 * TL_SEC;
    tl_fit_toggle(b, now);
    T(tl.view_span_us == all && !tl.follow);
    tl_fit_toggle(b, now);
    T(tl.view_span_us == 90 * TL_SEC && tl.view_end_us == t0 + 700 * TL_SEC && !tl.follow); // exactly as it was
    tl_fit_toggle(b, now);
    T(tl.view_span_us == all);
    tl.view_end_us += 1; // moved a us as the view is kept in the buffer: still the whole buffer's view
    tl_fit_toggle(b, now);
    T(tl.view_span_us == 90 * TL_SEC && tl.view_end_us == t0 + 700 * TL_SEC);
    tl_fit_toggle(b, now);
    T(tl.view_span_us == all);
    tl_zoom(0.5, tl.view_end_us - tl.view_span_us / 2, now); // a zoom in between
    tl_fit_toggle(b, now);
    T(tl.view_span_us == all); // the whole buffer again, not the view before
    tl_fit_toggle(b, now);
    T(tl.view_span_us == all / 2); // back to the zoomed view it left

    // Ctrl+\: In to Out with 8% free either side, and back; \ from there zooms out and back to In to Out
    i64 in = tl.sel_in, out = tl.sel_out;
    bool fitted = g_tl_fitted;
    tl.sel_in = tl.sel_out = 0;
    i64 e0 = tl.view_end_us, s0 = tl.view_span_us;
    tl_fit_toggle(b, now, 3);
    T(tl.view_end_us == e0 && tl.view_span_us == s0 && !g_tl_fit_back.back); // no In/Out: nothing
    tl.sel_in = t0 + 1000 * TL_SEC, tl.sel_out = t0 + 1042 * TL_SEC;
    tl_fit_toggle(b, now, 3);
    T(tl.view_span_us == 50 * TL_SEC && tl.view_end_us == t0 + 1046 * TL_SEC && !tl.follow && g_tl_fitted);
    tl_fit_toggle(b, now, 3);
    T(tl.view_end_us == e0 && tl.view_span_us == s0 && !g_tl_fitted);
    tl_fit_toggle(b, now, 3);
    tl_fit_toggle(b, now);
    T(tl.view_span_us == all);
    tl_fit_toggle(b, now);
    T(tl.view_span_us == 50 * TL_SEC && tl.view_end_us == t0 + 1046 * TL_SEC);
    tl.sel_in = in, tl.sel_out = out, g_tl_fitted = fitted;
    g_tl_pin_hold = {};

    // A view following now goes back to following
    tl.playhead_us = 0;
    tl.follow = true;
    tl.view_span_us = 20 * TL_SEC;
    tl_clamp_view(now);
    tl_fit_toggle(b, now);
    tl_fit_toggle(b, now);
    T(tl.follow && tl.view_span_us == 20 * TL_SEC && tl.view_end_us == now + 20 * TL_SEC / 30);

    // Shift+\, with the playhead out of view: centred on it
    tl.playhead_us = t0 + 100 * TL_SEC;
    tl_fit_toggle(b, now);
    tl_zoom_playhead(tl.playhead_us, now);
    T(tl.view_span_us == 15 * TL_SEC && !tl.follow);
    T(tl.view_end_us - tl.view_span_us / 2 == tl.playhead_us);
    tl_fit_toggle(b, now);
    T(tl.view_span_us == all); // the zoom in forgot the view to go back to
    // At Live, it keeps following now
    tl.playhead_us = 0;
    tl_zoom_playhead(now, now);
    T(tl.follow && tl.view_span_us == 15 * TL_SEC);

    g_tl_fit_back = {};
    tl.idx = idx, tl.view_span_us = span, tl.view_end_us = end, tl.playhead_us = play, tl.follow = follow;
}

// The editor's \ key: the whole clip, then back to the view before; Shift+\ close around the playhead; Ctrl+\ the
// in and out, then back. Each glides there (ed_glide_step lands it at once here), and a press on the way acts on
// where the view is going.
TEST(test_editor_zoom_keys)
{
    Editor &ed = g_app.editor;
    f64 dur = ed.player.duration, pos = ed.player.pos, from = ed.view_from, span = ed.view_span;
    T(!adv_on() && !ed_joined());
    ed.player.duration = 120, ed.player.pos = 60;
    ed.view_from = 30, ed.view_span = 10;
    g_ed_fit_back = {};
    g_ed_glide = {};
    auto ed_zoom_key = [](i32 k) {
        ::ed_zoom_key(k);
        ed_glide_step(0, true);
    };
    ed_zoom_key(1);
    T(ed.view_from == 0 && ed.view_span == 120);
    ed_zoom_key(1);
    T(ed.view_from == 30 && ed.view_span == 10);
    ed_zoom_key(1);
    ed.view_from = 5; // panned: the next press shows the whole clip again
    ed_zoom_key(1);
    T(ed.view_from == 0 && ed.view_span == 120);
    ed_zoom_key(2);
    T(ed.view_span == ED_CLOSE_S && fabs(ed.view_from - (60 - ED_CLOSE_S / 2)) < 1e-9);
    ed.player.pos = 1; // near the start: kept in the clip
    ed_zoom_key(2);
    T(ed.view_from == 0 && ed.view_span == ED_CLOSE_S);
    // Ctrl+\: nothing without an in and out; with them, 8% of the view free either side, and back
    static EditRecord trim;
    trim = ed.edit;
    ed.edit.piece_count = 0;
    ed_zoom_key(3);
    T(ed.view_from == 0 && ed.view_span == ED_CLOSE_S && !g_ed_fit_back.back);
    ed_set_trim(40, 82);
    ed_zoom_key(3);
    T(fabs(ed.view_span - 50) < 1e-9 && fabs(ed.view_from - 36) < 1e-9);
    ed_zoom_key(3);
    T(ed.view_from == 0 && ed.view_span == ED_CLOSE_S);
    // The glide: half way the view is between, and a press then goes back from where it was going
    ::ed_zoom_key(3);
    ed_glide_step(1 / 60.f);
    T(g_ed_glide.on && ed.view_span > ED_CLOSE_S && ed.view_span < 50);
    ::ed_zoom_key(3);
    T(g_ed_glide.from == 0 && g_ed_glide.span == ED_CLOSE_S);
    ed_glide_step(0, true);
    T(ed.view_from == 0 && ed.view_span == ED_CLOSE_S && !g_ed_glide.on);
    ::ed_zoom_key(1);
    ed.view_from = 3; // moved another way on the way: the glide stops there
    ed_glide_step(1 / 60.f);
    T(!g_ed_glide.on && ed.view_from == 3);
    ed.edit = trim;
    // Advanced, its sequence longer than the file: the whole sequence, and close around its playhead
    static EditRecord keep;
    keep = ed.edit;
    f64 adv_u = ed.adv_u;
    ed.edit.mode = EDIT_ADVANCED;
    ed.edit.item_count = 1;
    ed.edit.items[0] = {};
    ed.edit.items[0].start = 100, ed.edit.items[0].from = 0, ed.edit.items[0].to = 100, ed.edit.items[0].id = 1;
    ed.adv_u = 150;
    g_ed_fit_back = {};
    ed_zoom_key(1);
    T(adv_on() && ed.view_from == 0 && ed.view_span == 200);
    ed_zoom_key(2);
    T(ed.view_span == ED_CLOSE_S && fabs(ed.view_from - (150 - ED_CLOSE_S / 2)) < 1e-9);
    ed_zoom_key(3); // no in and out in Advanced
    T(ed.view_span == ED_CLOSE_S && !g_ed_fit_back.back);
    ed.edit = keep, ed.adv_u = adv_u;
    ed.player.duration = dur, ed.player.pos = pos, ed.view_from = from, ed.view_span = span;
    g_ed_fit_back = {};
    g_ed_glide = {};
}

// In and Out leave Pin active's lanes alone: the view zoomed to them still looks for sound where the view was, and
// moving the view another way (a pan) looks in the view again. The zoom out to the whole buffer is such a move.
TEST(test_tl_pin_keeps_on_zoom_to_sel)
{
    static BufferIdx b;
    b = {};
    Timeline &tl = g_app.timeline;
    BufferIdx *idx = tl.idx;
    i64 span = tl.view_span_us, end = tl.view_end_us, in = tl.sel_in, out = tl.sel_out;
    bool follow = tl.follow;
    i64 t0 = 1000 * TL_SEC, now = t0 + 3600 * TL_SEC;
    b.oldest_us = t0, b.newest_us = now;
    tl.idx = &b;
    tl.follow = false;
    g_tl_pin_hold = {};
    tl.view_span_us = 600 * TL_SEC;
    tl.view_end_us = t0 + 1500 * TL_SEC;
    i64 a = 0, z = 0;
    auto range = [&]() {
        a = tl.view_end_us - tl.view_span_us, z = tl.view_end_us;
        tl_pin_range(&a, &z);
    };
    range();
    T(a == t0 + 900 * TL_SEC && z == t0 + 1500 * TL_SEC); // no In/Out zoom: the view
    tl.sel_in = t0 + 1000 * TL_SEC;
    tl.sel_out = t0 + 1010 * TL_SEC;
    tl_zoom_to_sel(now);
    T(tl.view_span_us < 600 * TL_SEC);
    range();
    T(a == t0 + 900 * TL_SEC && z == t0 + 1500 * TL_SEC); // zoomed to In/Out: still the view before
    tl.sel_in = t0 + 1001 * TL_SEC;
    tl_zoom_to_sel(now);
    range();
    T(a == t0 + 900 * TL_SEC && z == t0 + 1500 * TL_SEC); // zoomed again: still the first view
    tl.view_end_us += TL_SEC; // a pan
    range();
    T(a == tl.view_end_us - tl.view_span_us && z == tl.view_end_us && !g_tl_pin_hold.span);
    tl_zoom_all(b, now);
    range();
    T(a == tl.view_end_us - tl.view_span_us && z == tl.view_end_us);
    g_tl_pin_hold = {};
    tl.idx = idx, tl.view_span_us = span, tl.view_end_us = end;
    tl.sel_in = in, tl.sel_out = out, tl.follow = follow;
}

// The Timeline's view eases: a zoom keeps the time it zooms around in place and changes the span by even ratios,
// a minute-to-a-day zoom passes through the zooms between, a pan goes evenly, and each lands on the view it goes to.
// What Play hears of each buffer stream (tl_stream_gain, tl_stream_fx): mutes, solos (a soloed row plays even when
// muted; mutes count again once nothing is soloed) and the mic picked.
TEST(test_timeline_solo_mic)
{
    Timeline &tl = g_app.timeline;
    Config &cfg = g_app.config;
    BufferIdx *was_idx = tl.idx;
    char was_mic[128], was_primary[128];
    str_set(was_mic, cfg.timeline_mic);
    str_set(was_primary, cfg.primary_mic);
    BufferIdx *b = (BufferIdx *)calloc(1, sizeof(BufferIdx));
    if (!b) return;
    b->stream_cap = 8;
    b->streams = (AudioStreamInfo *)calloc(b->stream_cap, sizeof(AudioStreamInfo));
    if (!b->streams) return free(b);
    // The default mic twice (a restart), an added mic, a game and a chat app
    const char *exes[] = {"mic", "mic", "headset", "game.exe", "discord.exe"};
    const char *paths[] = {"", "", "{ep-headset}", "C:\\g\\game.exe", "C:\\d\\discord.exe"};
    for (i32 i = 0; i < COUNT(exes); i++) {
        AudioStreamInfo &st = b->streams[b->stream_count++];
        snprintf(st.dir, sizeof st.dir, "s%d", i);
        str_set(st.exe, exes[i]);
        str_set(st.path, paths[i]);
        st.mic = i < 3;
        st.seg_count = 1;
    }
    tl.idx = b;
    tl_make_rows();
    tl.muted[0] = tl.solo[0] = 0;
    cfg.primary_mic[0] = cfg.timeline_mic[0] = 0;
    auto gains = [&]() { // "11010": streams 0, 1 and 3 play
        static char out[8];
        for (i32 i = 0; i < b->stream_count; i++) out[i] = tl_stream_gain(tl, i) > 0 ? '1' : '0';
        out[b->stream_count] = 0;
        return (const char *)out;
    };
    i32 mic_row = tl.stream_row[0], game_row = tl.stream_row[3], chat_row = tl.stream_row[4];
    T(mic_row >= 0 && tl.stream_row[2] == mic_row && game_row >= 0 && chat_row >= 0 && game_row != chat_row);
    // The main mic with its sound; the added one is another version of the mic, not heard
    T(!strcmp(gains(), "11011") && tl_stream_fx(tl, 0) && !tl_stream_fx(tl, 3));
    str_set(cfg.timeline_mic, "raw");
    T(!strcmp(gains(), "11011") && !tl_stream_fx(tl, 0));
    str_set(cfg.timeline_mic, "{ep-headset}");
    T(!strcmp(gains(), "00111") && tl_stream_fx(tl, 2));
    str_set(cfg.timeline_mic, "{ep-gone}"); // a mic the buffer doesn't have: the main one
    T(!strcmp(gains(), "11011") && tl_stream_fx(tl, 0));
    cfg.timeline_mic[0] = 0;
    str_set(cfg.primary_mic, "{ep-headset}"); // the main mic is the one set
    T(!strcmp(gains(), "00111"));
    cfg.primary_mic[0] = 0;
    // Mute the chat, solo the game: only the game; solo the chat too: both; take both solos off: the chat's mute is back
    tl_lane_mute_toggle(chat_row, false);
    T(!strcmp(gains(), "11010") && tl_lane_heard(mic_row, false) && !tl_lane_heard(chat_row, false));
    tl_lane_solo_toggle(game_row, false);
    T(!strcmp(gains(), "00010") && tl_lane_soloed(game_row, false) && !tl_lane_heard(mic_row, false));
    tl_lane_solo_toggle(chat_row, false);
    T(!strcmp(gains(), "00011") && tl_lane_muted(chat_row, false));
    tl_lane_solo_toggle(game_row, false);
    tl_lane_solo_toggle(chat_row, false);
    T(!strcmp(gains(), "11010") && !tl.solo[0] && tl_lane_muted(chat_row, false));
    // Summed, the mic's lane is every mic row
    tl_lane_solo_toggle(KIND_MIC, true);
    T(!strcmp(gains(), "11000") && tl_lane_soloed(KIND_MIC, true));
    tl_lane_solo_toggle(KIND_MIC, true);
    T(!tl.solo[0]);
    // Two soloed, then every solo off at once: the chat's mute is back
    tl_lane_solo_toggle(game_row, false);
    tl_lane_solo_toggle(mic_row, false);
    T(tl_lane_heard(game_row, false) && tl_lane_heard(mic_row, false) && !tl_lane_heard(chat_row, false));
    tl_solo_clear();
    T(!strcmp(gains(), "11010") && !tl.solo[0] && tl_lane_muted(chat_row, false));
    tl.muted[0] = tl.solo[0] = 0;
    tl.idx = was_idx;
    if (was_idx) tl_make_rows();
    else tl.row_count = 0;
    str_set(cfg.timeline_mic, was_mic);
    str_set(cfg.primary_mic, was_primary);
    free(b->streams);
    free(b);
}

TEST(test_timeline_ease)
{
    const i64 M = 60 * TL_SEC;
    const f64 W = 1000;
    // Zooming out 2x around the time 1/4 across (end 100 min, span 10: around 92.5 min)
    i64 end = 100 * M, span = 10 * M;
    i64 to_span = 20 * M, to_end = 92 * M + 30 * TL_SEC + to_span * 3 / 4;
    T(tl_ease_view(&end, &span, to_end, to_span, 0.5, W));
    T(llabs(span - (i64)(10 * M * sqrt(2.0))) <= 2);
    T(llabs(end - span + span / 4 - (92 * M + 30 * TL_SEC)) <= 2);
    // A minute to a day around the right edge: a fifth of the way in ratio after one step of 0.2
    end = 100 * M, span = M;
    T(tl_ease_view(&end, &span, 100 * M, 1440 * M, 0.2, W));
    T(span > 2 * M && span < 1440 * M / 10 && llabs(end - 100 * M) <= 2);
    // A pan goes evenly
    end = 100 * M, span = 10 * M;
    T(tl_ease_view(&end, &span, 160 * M, 10 * M, 0.25, W));
    T(end == 115 * M && span == 10 * M);
    // Each lands, then stays
    for (i32 i = 0; i < 200 && tl_ease_view(&end, &span, 160 * M, 30 * M, 0.3, W); i++) {}
    T(end == 160 * M && span == 30 * M);
    T(!tl_ease_view(&end, &span, 160 * M, 30 * M, 0.3, W));
}

// The playhead goes anywhere up to now, gaps and the stretches before and after the footage too, and Play starts
// where it's asked, there too (black and silence until the footage); tl_no_video says where no video was recorded.
TEST(test_play_gap)
{
    static BufferIdx b;
    b = {};
    VideoSeg segs[3] = {};
    i64 t0 = 1000 * TL_SEC;
    segs[0].start_us = t0, segs[0].end_us = t0 + 2 * TL_SEC;
    segs[1].start_us = t0 + 12 * TL_SEC, segs[1].end_us = t0 + 14 * TL_SEC; // after a 10 s restart
    segs[2].start_us = t0 + 3600 * TL_SEC, segs[2].end_us = t0 + 3602 * TL_SEC; // an hour later
    b.segs = segs, b.seg_count = 3;
    b.oldest_us = segs[0].start_us, b.newest_us = segs[2].end_us;
    BufferIdx *before = g_app.timeline.idx;
    g_app.timeline.idx = &b;
    T(!tl_no_video(b, t0 + TL_SEC) && !tl_no_video(b, t0 + 2 * TL_SEC + 20000));
    T(tl_no_video(b, t0 + 5 * TL_SEC) && tl_no_video(b, t0 + 100 * TL_SEC) && tl_no_video(b, t0 - TL_SEC));
    T(tl_no_video(b, t0 + 3700 * TL_SEC) && !tl_no_video(b, t0 + 3601 * TL_SEC));
    T(tl_play_from(t0 - 10 * TL_SEC) == t0 - 10 * TL_SEC && tl_play_from(t0 + 100 * TL_SEC) == t0 + 100 * TL_SEC);
    T(tl_play_from(t0 + 3602 * TL_SEC) == t0 + 3572 * TL_SEC); // at the end: 30 s back
    T(tl_on_footage(b, t0 - 10 * TL_SEC) == t0 - 10 * TL_SEC);
    T(tl_on_footage(b, t0 + 100 * TL_SEC) == t0 + 100 * TL_SEC);
    i64 later = tl_on_footage(b, now_us() + 60 * TL_SEC); // never past now
    T(later < now_us() && later > now_us() - TL_SEC);
    // A save while a Share saves would take over the Share's job
    Timeline &tl = g_app.timeline;
    i64 in = tl.sel_in, out = tl.sel_out;
    u8 step = tl.share_step;
    tl.sel_in = t0 + TL_SEC;
    tl.sel_out = t0 + 5 * TL_SEC;
    tl.share_step = TL_SHARE_SAVING;
    T(!tl_save(SAVE_CLIP, false) && !tl_save(SAVE_SESSION, false));
    tl.sel_in = in;
    tl.sel_out = out;
    tl.share_step = step;
    g_app.timeline.idx = before;
    // A typed name is for one save: the saved tab's box goes back to the template, the other tab keeps its name
    char clip_name[128], session_name[128];
    bool clip_typed = tl.clip_typed, session_typed = tl.session_typed;
    str_set(clip_name, tl.clip_name);
    str_set(session_name, tl.session_name);
    str_set(tl.clip_name, "Big play");
    str_set(tl.session_name, "Long night");
    tl.clip_typed = tl.session_typed = true;
    tl_name_reset(SAVE_CLIP);
    T(!tl.clip_typed && !tl.clip_name[0] && tl.session_typed && !strcmp(tl.session_name, "Long night"));
    tl_name_reset(SAVE_SESSION);
    T(!tl.session_typed && !tl.session_name[0]);
    str_set(tl.clip_name, clip_name);
    str_set(tl.session_name, session_name);
    tl.clip_typed = clip_typed, tl.session_typed = session_typed;
}

// A split button's menu lines up its left edge with the button's, or its right edge when it would run past the window
TEST(test_split_menu_x)
{
    T(kit_split_menu_x(100, 150, 300, 1000) == 100);   // fits: left edges lined up
    T(kit_split_menu_x(100, 150, 100, 1000) == 100);   // never narrower than the button
    T(kit_split_menu_x(800, 150, 300, 1000) == 650);   // past the right edge: right edges lined up (950)
    T(kit_split_menu_x(700, 150, 300, 1000) == 700);   // just fits: 700 + 300 = 1000
    T(kit_split_menu_x(850, 150, 100, 1000) == 850);   // as wide as the button: in place
}

// The Timeline's top never gets so short that the save panel loses its list's first whole row
TEST(test_timeline_top_min)
{
    T(tl_top_min(30, 1) == 4 * 30 + 112);       // padding, 3 control rows, one 50 px row and the status line
    T(tl_top_min(45, 1.5f) == 4 * 45 + 168);    // scales with the controls
    T(tl_top_min(4, 1) == 160);                 // never under the old least
}

// With the save panel at its half-width cap (a short top), the gap between the preview and the panel is centred on
// the window, on the same x as the splitter's bar; under the cap the preview is the picture's 16:9 width
TEST(test_timeline_top_split)
{
    const f32 widths[] = {1280, 1920, 2578, 2579};
    const f32 scales[] = {1, 1.5f};
    for (f32 s : scales)
        for (f32 win_w : widths) {
            f32 left = 24 * s, avail = win_w - 2 * left, gap = 12 * s; // the screen's gutters and the Timeline's gap
            f32 pv_w = tl_preview_area_w(avail, 160 * s, gap, 260 * s);
            f32 gap_mid = left + pv_w + gap / 2, bar_mid = left + avail / 2;
            T(fabsf(gap_mid - win_w / 2) <= 0.5f && fabsf(bar_mid - win_w / 2) <= 0.5f);
            f32 top_h = floorf(avail * 0.6f * 9 / 16);
            T(tl_preview_area_w(avail, top_h, gap, 260 * s) == floorf(top_h * 16 / 9));
        }
}

// The preview's black area is rounded only where every corner lies in a black bar at least the radius wide; with
// the footage at or near its edges it is square, so no rounded corner shows half beside the square footage
TEST(test_timeline_preview_corners)
{
    const f32 r = 10;
    ImVec2 a0(0, 0), a1(1000, 400);
    T(tl_preview_round(a0, a1, a0, a1, r) == 0);                                   // footage fills the area
    T(tl_preview_round(a0, a1, ImVec2(145, 0), ImVec2(855, 400), r) == r);          // bars left and right
    T(tl_preview_round(a0, a1, ImVec2(0, 50), ImVec2(1000, 350), r) == r);          // bars above and below
    T(tl_preview_round(a0, a1, ImVec2(4, 0), ImVec2(996, 400), r) == 0);            // bars thinner than the corner
    T(tl_preview_round(a0, a1, ImVec2(10, 0), ImVec2(990, 400), r) == r);           // bars just the corner's width
    T(tl_preview_round(a0, a1, ImVec2(10, 0), ImVec2(991, 400), r) == 0);           // one side a pixel short: square
    T(tl_preview_round(a0, a1, ImVec2(3, 3), ImVec2(997, 397), r) == 0);            // a thin edge all round
    T(tl_preview_round(a0, a1, ImVec2(3, 20), ImVec2(997, 380), r) == r);           // wide bars above and below
}

// One clip per selection: a clip saved from exactly the selection, unedited and still there, is used again, even
// after the Timeline was reopened (saved.tsv read back); any other selection, In or Out moved included, or a clip
// edited or gone since, saves a new clip and leaves the saved one as it is, with nothing asked.
TEST(test_clip_per_selection)
{
    static Saving sv;
    sv = {};
    i64 t0 = now_us() - 3600 * TL_SEC; // within the 30 days saved.tsv keeps
    SavedRange rs[] = {{t0, t0 + 10 * TL_SEC, SAVE_CLIP, false, "a"},
                       {t0 + 20 * TL_SEC, t0 + 30 * TL_SEC, SAVE_CLIP, false, "b"},
                       {t0, t0 + 60 * TL_SEC, SAVE_SESSION, false, "s"},
                       {t0 + 40 * TL_SEC, t0 + 50 * TL_SEC, SAVE_CLIP, true, "g"}};
    for (const SavedRange &r : rs) sv.saved[sv.saved_count++] = r;
    T(tl_clip_saved_at(sv, t0, t0 + 10 * TL_SEC) == 0);
    T(tl_clip_saved_at(sv, t0 + 2 * TL_SEC, t0 + 10 * TL_SEC) == -1); // In moved
    T(tl_clip_saved_at(sv, t0 + 5 * TL_SEC, t0 + 25 * TL_SEC) == -1); // reaching into both
    T(tl_clip_saved_at(sv, t0, t0 + 60 * TL_SEC) == -1);              // a session's range: not a clip
    T(tl_clip_saved_at(sv, t0 + 40 * TL_SEC, t0 + 50 * TL_SEC) == -1); // its file has gone

    // Edited: anything but the height a clip is kept at
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path keep = g_app.config.save_dir;
    swprintf(g_app.config.save_dir.s, MAX_PATH, L"%srekodr-test-oneclip-%u", temp, GetCurrentProcessId());
    Path data = save_data_dir(g_app.config.save_dir), clips = path_join(g_app.config.save_dir, L"Clips");
    SHCreateDirectoryExW(0, data.s, 0);
    SHCreateDirectoryExW(0, clips.s, 0);
    Path clip = path_join(clips, L"Clip 1.mp4"), edit = path_join(data, L"Clip 1.rkdr");
    FILE *f = _wfopen(clip.s, L"wb");
    if (f) fclose(f);
    char clip8[MAX_PATH * 3];
    wide_to_utf8(clip.s, clip8, sizeof clip8);
    T(!tl_clip_edited(clip8));
    static EditRecord e;
    e = {};
    e.height = 720;
    edit_write(edit, e);
    T(!tl_clip_edited(clip8));
    e.fade_in = 1;
    edit_write(edit, e);
    T(tl_clip_edited(clip8));
    DeleteFileW(edit.s);

    // The Timeline reopened: the ranges come back from saved.tsv, and the same range is used again
    static Saving was;
    was = g_app.saving;
    Path keep_local = g_app.paths.local_dir;
    g_app.paths.local_dir = g_app.config.save_dir;
    g_app.saving = {};
    g_app.saving.saved[0] = {t0, t0 + 10 * TL_SEC, SAVE_CLIP, false, ""};
    str_set(g_app.saving.saved[0].path, clip8);
    g_app.saving.saved_count = 1;
    saved_write_all();
    g_app.saving = {};
    saved_load();
    const char *again = tl_clip_reuse(g_app.saving, t0, t0 + 10 * TL_SEC);
    T(again && !strcmp(again, clip8));
    T(!tl_clip_reuse(g_app.saving, t0 + TL_SEC, t0 + 10 * TL_SEC));  // In moved: a new clip
    T(!tl_clip_reuse(g_app.saving, t0, t0 + 11 * TL_SEC));           // Out moved: a new clip
    edit_write(edit, e);
    T(!tl_clip_reuse(g_app.saving, t0, t0 + 10 * TL_SEC)); // edited since: a new clip
    DeleteFileW(edit.s);

    // The buttons: Save of the same selection says it's saved already; with In moved, nothing is asked, the saved clip
    // stays, and Save goes on to save a new clip
    Timeline &tl = g_app.timeline;
    static Timeline keep_tl;
    keep_tl = tl;
    tl.sel_in = t0, tl.sel_out = t0 + 10 * TL_SEC;
    tl.job = 0, tl.job_edit = false, tl.share_step = TL_SHARE_NONE, tl.quick = false;
    tl.note[0] = 0;
    tl_clip_act(TL_ACT_SAVE);
    T(!tl.job && strstr(tl.note, "Saved already as Clip 1.mp4"));
    tl.note[0] = 0;
    tl.sel_in = t0 + TL_SEC;
    tl_clip_act(TL_ACT_SAVE);
    T(!strstr(tl.note, "Saved already") && path_is_file(clip.s));

    // Gone: the buffer is used again
    DeleteFileW(clip.s);
    T(!tl_clip_reuse(g_app.saving, t0, t0 + 10 * TL_SEC));
    tl = keep_tl;
    g_app.saving = was;
    DeleteFileW(path_join(g_app.paths.local_dir, L"saved.tsv").s);
    g_app.paths.local_dir = keep_local;

    RemoveDirectoryW(data.s);
    RemoveDirectoryW(clips.s);
    RemoveDirectoryW(g_app.config.save_dir.s);
    g_app.config.save_dir = keep;
}

// Only clips are shared: a session has no Share, and one asked for doesn't start
TEST(test_sessions_not_shared)
{
    LibItem clip = {}, session = {};
    clip.kind = LIB_CLIPS;
    session.kind = LIB_SESSIONS;
    str_set(session.name, "Session 1");
    T(lib_shares(clip) && !lib_shares(session));
    T(lib_share_now(session, SHARE_FILE) == 0 && lib_share_now(session, SHARE_LINK) == 0);
}

// A name typed on a row still saving: checked when typed, kept for its job, and given to the file once the save is
// done and listed; dropped when the save fails. The editor asked to open the save waits for it too.
TEST(test_timeline_rename_later)
{
    Saving &sv = g_app.saving;
    static Saving was;
    was = sv;
    Library &lib = g_app.library;
    i32 had_items = lib.item_count;
    static LibItem had_item;
    had_item = lib.items[0];
    Path keep_dir = g_app.config.save_dir;
    Timeline &tl = g_app.timeline;
    char keep_note[sizeof tl.note];
    str_set(keep_note, tl.note);
    static TlRenameLater keep_later[COUNT(g_tl_ren_later)];
    memcpy(keep_later, g_tl_ren_later, sizeof keep_later);
    memset(g_tl_ren_later, 0, sizeof g_tl_ren_later);
    u32 keep_ed_job = g_app.editor.pending_job;

    wcscpy_s(g_app.config.save_dir.s, L"C:\\rekodr-test-none");
    sv.jobs[0] = {};
    sv.jobs[0].id = 41, sv.jobs[0].kind = SAVE_CLIP, sv.jobs[0].state = SAVE_RUNNING;
    str_set(sv.jobs[0].path, "C:\\rekodr-test-none\\Clips\\2026\\Clip 1.mp4");

    T(!tl_ren_later_set(41, "  ") && strstr(tl.note, "empty") && !tl_ren_later_has(41));
    T(!tl_ren_later_set(41, "a:b") && strstr(tl.note, "can't hold") && !tl_ren_later_has(41));
    T(tl_ren_later_set(41, " Big play ") && tl_ren_later_has(41) && !strcmp(tl_ren_later_find(41)->name, "Big play"));
    T(tl_ren_later_set(41, "Bigger play") && !strcmp(tl_ren_later_find(41)->name, "Bigger play"));
    i32 n = 0;
    for (const TlRenameLater &r : g_tl_ren_later) n += r.job == 41;
    T(n == 1);

    TlRenameLater &r = *tl_ren_later_find(41);
    T(tl_ren_later_step(r) == TL_REN_WAIT); // saving
    g_app.editor.pending_job = 41;
    ed_check_pending();
    T(g_app.editor.pending_job == 41);
    sv.jobs[0].state = SAVE_DONE;
    lib.item_count = 0;
    T(tl_ren_later_step(r) == TL_REN_WAIT); // saved, not listed yet
    ed_check_pending();
    T(g_app.editor.pending_job == 41); // waits for the name
    lib.items[0] = {};
    str_set(lib.items[0].name, "Clip 1");
    str_set(lib.items[0].ext, ".mp4");
    lib.items[0].year = 2026;
    lib.item_count = 1;
    T(tl_ren_later_step(r) == 0); // listed: renamed
    sv.jobs[0].state = SAVE_FAILED;
    T(tl_ren_later_step(r) == TL_REN_DROP);
    r.job = 0;
    ed_check_pending();
    T(!g_app.editor.pending_job); // a failed save opens nothing
    sv.jobs[0] = {};
    T(tl_ren_later_step(TlRenameLater{41, "x"}) == TL_REN_DROP); // gone

    g_app.editor.pending_job = keep_ed_job;
    memcpy(g_tl_ren_later, keep_later, sizeof keep_later);
    str_set(tl.note, keep_note);
    g_app.config.save_dir = keep_dir;
    lib.items[0] = had_item;
    lib.item_count = had_items;
    sv = was;
}

// The save panel's lists: a save still running from the footage first, then the saves whose files are there and
// whose footage is still in it, newest saved first or newest in the timeline first; and the footage's size in a range
TEST(test_timeline_rows)
{
    static BufferIdx b;
    b = {};
    static VideoSeg seg;
    i64 t0 = 7000 * TL_SEC;
    seg = {};
    seg.start_us = t0, seg.end_us = t0 + 100 * TL_SEC, seg.size = 1000;
    b.segs = &seg, b.seg_count = 1, b.oldest_us = t0, b.newest_us = seg.end_us;
    T(tl_range_bytes(b, t0 + 25 * TL_SEC, t0 + 75 * TL_SEC) == 500);
    T(tl_range_bytes(b, t0 - 50 * TL_SEC, t0 + 10 * TL_SEC) == 100);

    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-test-rows-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, dir.s, 0);
    const wchar_t *names[] = {L"c.mp4", L"a.mp4", L"s.mp4", L"old.mp4"};
    char paths[5][MAX_PATH * 3];
    for (i32 i = 0; i < 4; i++) {
        Path f = path_join(dir, names[i]);
        if (FILE *h = _wfopen(f.s, L"wb")) fclose(h);
        wide_to_utf8(f.s, paths[i], sizeof paths[i]);
    }
    Path missing = path_join(dir, L"missing.mp4");
    wide_to_utf8(missing.s, paths[4], sizeof paths[4]);

    static Saving was;
    was = g_app.saving;
    bool by_time = g_app.config.timeline_rows_by_time;
    Saving &sv = g_app.saving;
    sv = {};
    sv.saved_loaded = true;
    SavedRange rs[] = {{t0 + 20 * TL_SEC, t0 + 30 * TL_SEC, SAVE_CLIP, false, ""},    // c, saved first
                       {t0, t0 + 10 * TL_SEC, SAVE_CLIP, false, ""},                    // a
                       {t0, t0 + 60 * TL_SEC, SAVE_SESSION, false, ""},                 // s
                       {t0 - 900 * TL_SEC, t0 - 800 * TL_SEC, SAVE_CLIP, false, ""},    // old: not in the footage
                       {t0 + 40 * TL_SEC, t0 + 50 * TL_SEC, SAVE_CLIP, false, ""},      // missing: no file
                       {t0 + 40 * TL_SEC, t0 + 50 * TL_SEC, SAVE_CLIP, true, ""}};      // gone
    i32 file_of[] = {0, 1, 2, 3, 4, 4};
    for (i32 i = 0; i < COUNT(rs); i++) {
        sv.saved[sv.saved_count] = rs[i];
        str_set(sv.saved[sv.saved_count++].path, paths[file_of[i]]);
    }
    sv.jobs[3] = {};
    sv.jobs[3].id = 7, sv.jobs[3].kind = SAVE_CLIP, sv.jobs[3].state = SAVE_RUNNING;
    sv.jobs[3].from_us = t0 + 70 * TL_SEC, sv.jobs[3].to_us = t0 + 80 * TL_SEC;
    sv.jobs[5] = sv.jobs[3];
    sv.jobs[5].id = 8, sv.jobs[5].kind = SAVE_LINK; // a link's copy isn't listed

    g_app.config.timeline_rows_by_time = false;
    tl_rows_make(b);
    T(g_tl_row_count[0] == 3 && g_tl_rows[0][0].job == 7 && strstr(g_tl_rows[0][1].path, "a.mp4") &&
      strstr(g_tl_rows[0][2].path, "c.mp4") && !strcmp(g_tl_rows[0][1].name, "a"));
    T(g_tl_row_count[1] == 1 && strstr(g_tl_rows[1][0].path, "s.mp4") && !g_tl_rows[1][0].job);
    g_app.config.timeline_rows_by_time = true;
    tl_rows_make(b);
    T(g_tl_row_count[0] == 3 && g_tl_rows[0][0].job == 7 && strstr(g_tl_rows[0][1].path, "c.mp4") &&
      strstr(g_tl_rows[0][2].path, "a.mp4"));

    // In view: rows whose footage overlaps the view, and saving or just saved ones wherever they are
    bool in_view = g_app.config.timeline_rows_in_view;
    i64 view_end = g_app.timeline.view_end_us, view_span = g_app.timeline.view_span_us;
    g_app.timeline.view_end_us = t0 + 100 * TL_SEC, g_app.timeline.view_span_us = 50 * TL_SEC;
    TlSaveRow r = {};
    r.a = t0 + 10 * TL_SEC, r.z = t0 + 20 * TL_SEC;
    g_app.config.timeline_rows_in_view = false;
    T(tl_row_in_view(r));
    g_app.config.timeline_rows_in_view = true;
    T(!tl_row_in_view(r));
    r.z = t0 + 51 * TL_SEC;
    T(tl_row_in_view(r));
    r.a = t0 + 100 * TL_SEC, r.z = t0 + 110 * TL_SEC;
    T(!tl_row_in_view(r));
    r.job = 9;
    T(tl_row_in_view(r));
    r.job = 0, r.fresh_ms = 1;
    T(tl_row_in_view(r));
    g_app.config.timeline_rows_in_view = in_view;
    g_app.timeline.view_end_us = view_end, g_app.timeline.view_span_us = view_span;

    // A row's step and bar (tl_row_step): its save, then the Timeline's share of it once it's saved
    {
        Timeline &tl = g_app.timeline;
        u8 step0 = tl.share_step;
        u32 for0 = tl.share_for, save0 = tl.share_save;
        char line[64];
        f32 p;
        TlSaveRow s = {};
        s.job = 7;
        sv.jobs[3].progress = 0.45f;
        T(tl_row_step(s, line, sizeof line, &p) && !strcmp(line, "Saving clip... 45%") && p > 0.44f && p < 0.46f);
        // Share pressed while it saves: the share shows (its copy, then its upload), the save held; once the link
        // is ready the row is the save again, where it was held
        {
            static ShareJob keep_jobs[COUNT(g_share.jobs)];
            memcpy(keep_jobs, g_share.jobs, sizeof keep_jobs);
            u32 share0 = tl.share;
            memset(g_share.jobs, 0, sizeof g_share.jobs);
            ShareJob &sj = g_share.jobs[0];
            sj.v.id = 41, sj.v.state = SHARE_MAKING, sj.v.progress = 0.2f;
            str_set(sj.v.verb, "Compressing for upload");
            tl.share_for = 7, tl.share = 41, tl.share_step = TL_SHARE_RUNNING;
            T(tl_row_step(s, line, sizeof line, &p) && !strcmp(line, "Making share copy... 20%") && p > 0.19f &&
              p < 0.21f);
            sj.v.state = SHARE_UPLOADING, sj.v.progress = 0.6f;
            str_set(sj.v.verb, "Uploading");
            T(tl_row_step(s, line, sizeof line, &p) && !strcmp(line, "Uploading... 60%"));
            sj.v.state = SHARE_DONE;
            tl.share_step = TL_SHARE_DONE;
            T(tl_row_step(s, line, sizeof line, &p) && !strcmp(line, "Saving clip... 45%") && p > 0.44f);
            memcpy(g_share.jobs, keep_jobs, sizeof keep_jobs);
            tl.share = share0;
        }
        sv.jobs[3].state = SAVE_QUEUED;
        T(tl_row_step(s, line, sizeof line, &p) && !strcmp(line, "Waiting to save") && p == 0);
        sv.jobs[3].state = SAVE_DONE;
        str_set(sv.jobs[3].path, paths[0]);
        TlSaveRow d = {};
        str_set(d.path, paths[0]);
        tl.share_step = TL_SHARE_NONE;
        T(!tl_row_step(d, line, sizeof line, &p)); // nothing runs in it
        tl.share_for = 7, tl.share_step = TL_SHARE_READING;
        T(tl_row_step(d, line, sizeof line, &p) && !strcmp(line, "Making share copy..."));
        tl.share_step = TL_SHARE_SAVING, tl.share_save = 7;
        T(tl_row_step(d, line, sizeof line, &p) && !strcmp(line, "Saving clip... 100%") && p == 1);
        d.path[0] = 0; // another saved row: not its share
        T(!tl_row_step(d, line, sizeof line, &p));
        tl.share_step = step0, tl.share_for = for0, tl.share_save = save0;
    }

    g_app.config.timeline_rows_by_time = by_time;
    g_app.saving = was;
    g_tl_rows_of = 0;
    g_tl_rows_saved = -1;
    g_tl_row_count[0] = g_tl_row_count[1] = 0;
    for (i32 i = 0; i < 4; i++) DeleteFileW(path_join(dir, names[i]).s);
    RemoveDirectoryW(dir.s);
}

// Live: off holds the playhead on the newest footage and the view still; on puts the playhead back to live and the
// view on now. While live, a view panned back to the now edge follows again; otherwise it stays where it was put.
// Playback's pure parts: engines following a clock
TEST(test_playback)
{
    T(sync_carries(10.05, 10.0) && !sync_carries(10.1, 10.0) && sync_carries(9.95, 10.0));
    T(!sync_drifted(10.2, 10.0, 5.0, 5.5));  // off, but moved too lately to judge
    T(sync_drifted(10.2, 10.0, 5.0, 6.5) && sync_drifted(9.8, 10.0, 5.0, 6.5));
    T(!sync_drifted(10.1, 10.0, 5.0, 6.5)); // near enough
    // Zooming keeps the time under the mouse in place, or brings one off the view to the middle
    T(zoom_keep_frac(25, 20, 10) == 0.5 && fabs(zoom_keep_frac(22, 20, 10) - 0.2) < 1e-9);
    T(zoom_keep_frac(35, 20, 10) == 0.5 && zoom_keep_frac(5, 20, 10) == 0.5 && zoom_keep_frac(5, 0, 0) == 0.5);
    // The held frames: two chunks joined, the second's first `skip` frames the same as the first's last ones
    {
        f64 t0[] = {1.0, 1.1, 1.2, 1.3}, t1[] = {1.2, 1.3, 1.4, 1.5};
        StepCache sc = {};
        sc.c[0].n = 4, sc.c[0].t = t0;
        T(step_n(sc) == 4 && step_index(sc, 1.0) == 0 && step_index(sc, 1.25) == 2 && step_index(sc, 1.3) == 3);
        T(step_index(sc, 0.9) == -1 && step_index(sc, 1.5) == -1); // before the first; past the last by too much
        sc.c[1].n = 4, sc.c[1].t = t1, sc.skip = 2;
        T(step_n(sc) == 6 && step_t(sc, 3) == 1.3 && step_t(sc, 4) == 1.4 && step_index(sc, 1.5) == 5);
    }
    // Clock text, and a picture fitted into a box with bars
    char ft[32];
    fmt_time(65, ft, sizeof ft);
    T(!strcmp(ft, "1:05"));
    fmt_time(3723.36, ft, sizeof ft, true);
    T(!strcmp(ft, "1:02:03.3"));
    fmt_time(-4, ft, sizeof ft);
    T(!strcmp(ft, "0:00"));
    {
        Player fp = {};
        fp.width = 1920, fp.height = 1080;
        ImVec2 mn, mx;
        player_fit(fp, ImVec2(0, 0), ImVec2(400, 400), &mn, &mx);
        T(mn.x == 0 && mx.x == 400 && fabsf(mx.y - mn.y - 225) < 0.01f && fabsf(mn.y - 87.5f) < 0.01f);
        player_fit(fp, ImVec2(10, 0), ImVec2(1000, 90), &mn, &mx);
        T(mn.y == 0 && mx.y == 90 && fabsf(mx.x - mn.x - 160) < 0.01f && fabsf(mn.x - 430) < 0.01f);
    }
    // The Timeline's lengths and ruler steps
    tl_length(59 * TL_SEC + 400000, ft, sizeof ft);
    T(!strcmp(ft, "59 s"));
    tl_length(65 * TL_SEC, ft, sizeof ft);
    T(!strcmp(ft, "1 min 05 s"));
    tl_length(3725 * TL_SEC, ft, sizeof ft);
    T(!strcmp(ft, "1 h 02 min"));
    tl_length_tenths(12340000, ft, sizeof ft);
    T(!strcmp(ft, "12.3 s"));
    tl_length_tenths(65 * TL_SEC + 250000, ft, sizeof ft);
    T(!strcmp(ft, "1 min 05.3 s"));
    T(tl_tick_step(1.0 / TL_SEC * 100, 50) == TL_SEC);      // 100 px a second: every second
    T(tl_tick_step(1.0 / TL_SEC * 3, 50) == 30 * TL_SEC);   // 3 px a second: every 30 s
    T(tl_tick_step(1e-12, 50) == 86400 * TL_SEC);           // the widest: a day
    // Ruler bands: every other step of local time, so they alternate and keep their place across zooms
    {
        i64 M = 60 * TL_SEC, off = 3600 * TL_SEC; // UTC+1
        T(tl_band_on(0 * M - off, 5 * M, off) && !tl_band_on(5 * M - off, 5 * M, off) && tl_band_on(10 * M - off, 5 * M, off));
        T(tl_band_on(60 * M - off, 60 * M, off) != tl_band_on(120 * M - off, 60 * M, off));
        // Zoomed out they fade smoothly to one even tint: whole at 160 px a band, gone at 100 px
        const f32 G = g_tl_look.band_gone_px, F = g_tl_look.band_full_px;
        T(G == 100 && F == 160);
        T(tl_band_fade(160, 1, G, F) == 1 && tl_band_fade(400, 1, G, F) == 1);
        T(tl_band_fade(100, 1, G, F) == 0 && tl_band_fade(20, 1, G, F) == 0);
        T(tl_band_fade(130, 1, G, F) > 0.4f && tl_band_fade(130, 1, G, F) < 0.6f);
        T(tl_band_fade(320, 2, G, F) == 1 && tl_band_fade(200, 2, G, F) == 0);
        f32 last = 0;
        bool rising = true;
        for (f32 px = 100; px <= 160; px += 0.5f) {
            rising = rising && tl_band_fade(px, 1, G, F) >= last;
            last = tl_band_fade(px, 1, G, F);
        }
        T(rising);
        // Tiers: the 5 s bands close in, 1 min then 10 min then 1 h as it zooms out, then the even tint; the shares
        // always add up to one, at most two tiers show, each hand-over is smooth, and no band under 100 px shows
        f32 w[TL_BAND_TIER_N];
        T(tl_band_weights(40.0 / TL_SEC, 1, G, F, w) == 0 && w[0] == 1); // 40 px a second: 200 px 5 s bands
        T(tl_band_weights(4.0 / TL_SEC, 1, G, F, w) == 0 && w[0] == 0 && w[1] == 1); // 20 px 5 s bands: 1 min, 240 px
        tl_band_weights(2.6 / (60 * TL_SEC), 1, G, F, w); // 2.6 px a minute: 10 min bands 26 px, 1 h 156 px, near full
        T(w[0] == 0 && w[1] == 0 && w[2] == 0 && w[3] > 0.9f && w[3] < 1);
        tl_band_weights(1.0 / (600 * TL_SEC), 1, G, F, w); // 1 px each 10 min: 1 h bands 6 px, all gone
        T(w[0] == 0 && w[1] == 0 && w[2] == 0 && w[3] == 0);
        T(tl_band_weights(1e-12, 1, G, F, w) == 1); // a day across a few pixels: the tint alone
        bool sums = true, two = true, smooth = true, narrow = true; // narrow: no band under 100 px shows
        f32 prev[TL_BAND_TIER_N + 1] = {};
        for (i32 n = 0; n <= 400; n++) {
            f64 ppu = 100.0 / TL_SEC * pow(10.0, -n / 50.0); // 100 px a second down to 1 px each 10^6 s
            f32 even = tl_band_weights(ppu, 1, G, F, w), sum = even;
            for (i32 i = 0; i < TL_BAND_TIER_N; i++) narrow = narrow && (w[i] == 0 || TL_BAND_TIERS[i] * ppu > G);
            i32 on = 0;
            for (i32 i = 0; i < TL_BAND_TIER_N; i++) sum += w[i], on += w[i] > 0;
            sums = sums && fabsf(sum - 1) < 1e-5f;
            two = two && on <= 2;
            for (i32 i = 0; n && i < TL_BAND_TIER_N; i++) smooth = smooth && fabsf(w[i] - prev[i]) < 0.2f;
            smooth = smooth && (!n || fabsf(even - prev[TL_BAND_TIER_N]) < 0.2f);
            for (i32 i = 0; i < TL_BAND_TIER_N; i++) prev[i] = w[i];
            prev[TL_BAND_TIER_N] = even;
        }
        T(sums && two && smooth && narrow);
    }
    // Advanced's item keys: found by what they are, erased with the rest moved up
    {
        EditRecord *er = (EditRecord *)calloc(1, sizeof(EditRecord));
        er->ikey_count = 3;
        for (i32 k = 0; k < 3; k++) er->ikeys[k] = {(f64)k, 1, 0, 0, 7, 0, 0};
        ItemKey q = {1, 1, 0, 0, 7, 0, 0};
        T(ikey_find(*er, q) == 1);
        q.v = 2;
        T(ikey_find(*er, q) == -1);
        ikey_erase(er, 0);
        T(er->ikey_count == 2 && er->ikeys[0].t == 1 && er->ikeys[1].t == 2 && er->ikeys[2].item == 0);
        ikey_erase(er, 5);
        T(er->ikey_count == 2);
        free(er);
    }
    // What the Timeline drew from an index goes with it
    g_tl_foot = (TlSpan *)calloc(4, sizeof(TlSpan));
    g_tl_foot_count = 4;
    g_tl_snd_first = (i32 *)calloc(2, sizeof(i32));
    g_tl_snd_streams = 1;
    tl_drawn_free();
    T(!g_tl_foot && !g_tl_foot_count && !g_tl_snd && !g_tl_snd_first && !g_tl_snd_streams && !g_tl_data.at_ms);
    // The editors' stops: the nearest past `at` by more than eps, either way
    f64 best = 10;
    ed_stop_take(&best, 4, 2, 1, 0.01);
    ed_stop_take(&best, 2.005, 2, 1, 0.01); // not past it
    ed_stop_take(&best, 6, 2, 1, 0.01);
    T(best == 4);
    best = 0;
    ed_stop_take(&best, 1, 2, -1, 0.01);
    ed_stop_take(&best, 1.5, 2, -1, 0.01);
    ed_stop_take(&best, -1, 2, -1, 0.01); // none
    T(best == 1.5);
}

TEST(test_tl_live)
{
    static BufferIdx b;
    static VideoSeg segs[2];
    b = {};
    memset(segs, 0, sizeof segs);
    i64 now = 200000 * TL_SEC;
    segs[0].start_us = now - 3600 * TL_SEC, segs[0].end_us = now - 2 * TL_SEC;
    segs[1].start_us = now - 2 * TL_SEC, segs[1].end_us = now;
    b.segs = segs, b.seg_count = 2;
    b.oldest_us = segs[0].start_us, b.newest_us = now;
    Timeline &tl = g_app.timeline;
    Timeline before = tl;
    tl.idx = &b;
    tl.playhead_us = 0;
    tl.follow = true;
    tl.view_span_us = 600 * TL_SEC;
    tl_live_to(false, now);
    T(tl.playhead_us == segs[1].start_us && !tl.follow);
    tl.view_end_us = now + 3600 * TL_SEC;
    tl_clamp_view(now);
    T(!tl.follow); // not live: reaching now doesn't follow
    tl_live_to(true, now);
    T(!tl.playhead_us && tl.follow && tl.view_end_us == now + tl.view_span_us / 30);
    tl.follow = false;
    tl.view_end_us -= 60 * TL_SEC;
    tl_clamp_view(now);
    T(!tl.follow && !tl.playhead_us); // a pan while live keeps the playhead live
    tl.view_end_us += 3600 * TL_SEC;
    tl_clamp_view(now);
    T(tl.follow);
    tl = before;
}

// A view given to gpu_release is released only after Present (gpu_release_done), never at once.
TEST(test_gpu_release)
{
    struct Counted : IUnknown {
        LONG refs = 1;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **) override { return E_NOINTERFACE; }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
        ULONG STDMETHODCALLTYPE Release() override { return --refs; }
    };
    Counted a, b;
    gpu_release(&a);
    gpu_release(&b);
    gpu_release(0);
    T(a.refs == 1 && b.refs == 1);
    gpu_release_done();
    T(a.refs == 0 && b.refs == 0);
    gpu_release_done();
    T(a.refs == 0);
}

// The live picture: a frame from memory is copied only while the Timeline asks, fitted into 960x540, and not
// again within LP_EVERY_MS.
// The live picture draws when the recorder's next picture is due, quickly while one is late, slowly after a second
TEST(test_live_picture_due)
{
    i64 put = 50000000;
    T(tl_live_due(put + 1000, put) == put + 32000); // on time: the next picture's time
    T(tl_live_due(put + 31000, put) == put + 32000);
    T(tl_live_due(put + 40000, put) == put + 40000 + 15000); // late: every half period
    T(tl_live_due(put + 900000, put) == put + 900000 + 15000);
    T(tl_live_due(put + 1500000, put) == put + 1500000 + 100000); // none for a second: every 100 ms
}

TEST(test_live_picture)
{
    T(live_attach(false));
    AVFrame *f = av_frame_alloc();
    f->format = AV_PIX_FMT_YUV420P, f->width = 1280, f->height = 720;
    T(av_frame_get_buffer(f, 0) >= 0);
    memset(f->data[0], 235, (size_t)f->linesize[0] * 720); // white
    memset(f->data[1], 128, (size_t)f->linesize[1] * 360);
    memset(f->data[2], 128, (size_t)f->linesize[2] * 360);
    i64 seq = g_live->seq;
    g_live->want_tick = 0;
    g_lp.last = 0;
    livepic_put(f);
    T(g_live->seq == seq); // not asked for
    g_live->want_tick = (LONG64)GetTickCount64();
    livepic_put(f);
    LONG cur = g_live->cur;
    T(g_live->seq == seq + 1 && g_live->w[cur] == 960 && g_live->h[cur] == 540);
    T((g_live->px[cur][0] & 0xff) >= 0xf0 && (g_live->px[cur][960 * 540 - 1] & 0xff00) >= 0xf000);
    livepic_put(f);
    T(g_live->seq == seq + 1); // too soon
    g_live->want_tick = 0;
    av_frame_free(&f);
}

// Pin active: only the lanes with sound get a place, in lane order; the quiet ones are hidden (-1). With none
// loud nothing shows; with all loud (Pin active off) every lane keeps its own place.
TEST(test_tl_pin_order)
{
    i8 pos[5];
    bool loud[5] = {false, true, false, true, false};
    T(tl_pin_order(loud, 5, pos) == 2);
    T(pos[1] == 0 && pos[3] == 1 && pos[0] == -1 && pos[2] == -1 && pos[4] == -1);
    bool none[5] = {}, all[5] = {true, true, true, true, true};
    T(tl_pin_order(none, 5, pos) == 0 && pos[0] == -1 && pos[4] == -1);
    T(tl_pin_order(all, 5, pos) == 5 && pos[0] == 0 && pos[2] == 2 && pos[4] == 4);
}

// A save that Play took the status line from shows while it runs and when it fails, never its "Saved" again
TEST(test_tl_job_shown)
{
    SaveJobView v = {};
    T(!tl_job_shown(0, false));
    v.state = SAVE_DONE;
    T(tl_job_shown(&v, false) && !tl_job_shown(&v, true));
    v.state = SAVE_CANCELLED;
    T(!tl_job_shown(&v, true));
    v.state = SAVE_FAILED;
    T(tl_job_shown(&v, true));
    v.state = SAVE_RUNNING;
    T(tl_job_shown(&v, true));
    v.state = SAVE_QUEUED;
    T(tl_job_shown(&v, true));
}

// Zooming a view that follows now: in around the mouse, the time under it stays put and the view stops following;
// out around the now edge, it keeps following.
TEST(test_tl_zoom_live)
{
    static BufferIdx b;
    b = {};
    i64 now = 100000 * TL_SEC;
    b.oldest_us = now - 3600 * TL_SEC, b.newest_us = now;
    Timeline &tl = g_app.timeline;
    BufferIdx *before = tl.idx;
    bool follow = tl.follow;
    i64 end = tl.view_end_us, span = tl.view_span_us;
    tl.idx = &b;
    tl.follow = true;
    tl.view_span_us = 600 * TL_SEC;
    tl_clamp_view(now);
    i64 mouse = tl.view_end_us - 300 * TL_SEC;
    f64 frac = (f64)(mouse - (tl.view_end_us - tl.view_span_us)) / (f64)tl.view_span_us;
    tl_zoom(0.5, mouse, now);
    T(!tl.follow && tl.view_span_us == 300 * TL_SEC);
    i64 at = tl.view_end_us - tl.view_span_us + (i64)(frac * (f64)tl.view_span_us);
    T(_abs64(at - mouse) < TL_SEC);
    tl.follow = true;
    tl_clamp_view(now);
    tl_zoom(2, now, now);
    T(tl.follow && tl.view_span_us == 600 * TL_SEC && tl.view_end_us == now + tl.view_span_us / 30);
    tl.idx = before;
    tl.follow = follow;
    tl.view_end_us = end, tl.view_span_us = span;
}

// The GPU encoder gives way after three failed runs in a row whose capture worked or whose encoder failed. A locked
// screen, a capture that never got the screen or a run past a minute doesn't count, and a run that lasted clears the
// count. The next encoder is another GPU's family that works, then the CPU; a forced one that failed its test encode,
// or kept failing, gives way the same way.
TEST(test_gpu_fallback)
{
    {
        RecSettings rs = {};
        const u8 nv = 1 << VENDOR_NVENC, amf = 1 << VENDOR_AMF, cpu = 1 << VENDOR_CPU;
        bool gave = true;
        str_set(rs.encoder.s, "auto");
        T(pick_vendor(rs, nv | cpu, 0, &gave) == VENDOR_NVENC && !gave); // as it always was while NVENC works
        T(pick_vendor(rs, nv | cpu, nv) == VENDOR_CPU);
        T(pick_vendor(rs, nv | amf | cpu, nv) == VENDOR_AMF);
        T(pick_vendor(rs, nv | amf | cpu, nv | amf) == VENDOR_CPU);
        T(pick_vendor(rs, nv, nv) == -1);
        str_set(rs.encoder.s, VENDOR_KEYS[VENDOR_NVENC]);
        T(pick_vendor(rs, nv | cpu, 0, &gave) == VENDOR_NVENC && !gave); // forced, and it works
        T(pick_vendor(rs, cpu, 0, &gave) == VENDOR_CPU && gave);         // forced, but its test encode failed
        T(pick_vendor(rs, nv | cpu, nv, &gave) == VENDOR_CPU && gave);   // forced, but it kept failing
        str_set(rs.encoder.s, VENDOR_KEYS[VENDOR_AMF]);
        T(pick_vendor(rs, nv | cpu, 0, &gave) == VENDOR_NVENC && gave);
        // What counts as the encoder's fault
        T(rec_encoder_fault("h264_nvenc: Generic error in an external library", "h264_nvenc"));
        T(rec_encoder_fault("encoding: Generic error in an external library", "h264_amf"));
        T(rec_encoder_fault("turning the frame into NV12: Generic error", "h264_amf"));
        T(!rec_encoder_fault("capturing: I/O error", "h264_nvenc"));
        T(!rec_encoder_fault("writing: No space", "h264_nvenc"));
        T(!rec_encoder_fault("h264_nvencx: no", "h264_nvenc") && !rec_encoder_fault(0, "h264_nvenc"));
    }
    i32 n = 0;
    T(!rec_gpu_failed(&n, true, true, 5000, false) && n == 1);
    T(!rec_gpu_failed(&n, true, true, 5000, true) && n == 1);   // locked
    T(!rec_gpu_failed(&n, true, false, 5000, false) && n == 1); // no frames: the capture's problem
    T(!rec_gpu_failed(&n, false, true, 3000, false) && n == 1); // a settings restart, or Rekodr stopping it
    T(!rec_gpu_failed(&n, true, true, 8000, false) && n == 2);
    T(rec_gpu_failed(&n, true, true, 8000, false) && n == 3);
    n = 2;
    T(!rec_gpu_failed(&n, false, true, 90000, false) && n == 2); // a minute and a half: still a quick run
    T(!rec_gpu_failed(&n, false, true, 150000, false) && n == 0); // over two minutes: the count starts again

    // Two quick failures earlier in the day, then an 8-hour run that ends with an encoder error, then the retry that
    // Rekodr stops itself after a second: none of the last two counts, and recording stays on the GPU.
    n = 2;
    T(!rec_gpu_failed(&n, true, true, 8ull * 3600 * 1000, false) && n == 0);
    T(!rec_gpu_failed(&n, false, true, 1080, false) && n == 0);

    // The reason: the step that failed, else FFmpeg's newest error line, one that starts with "Error" first
    Capture *r = new Capture();
    cap_line(r, "[h264_nvenc @ 0000019a94d61680] OpenEncodeSessionEx failed: out of memory (10): (no details)");
    cap_line(r, "[h264_nvenc @ 0000019a94d61680] Error sending a frame for encoding");
    cap_line(r, "[h264_nvenc @ 0000019a94d61680] Frame dropped");
    T(!strcmp(rec_why(*r), "[h264_nvenc @ 0000019a94d61680] Error sending a frame for encoding") && rec_error(*r) == rec_why(*r));
    cap_fail(r, "encoding", AVERROR_EXTERNAL);
    T(!strcmp(rec_why(*r), "encoding: Generic error in an external library"));
    delete r;
    r = new Capture();
    cap_line(r, "[segment @ 0000020b83f42440] More than 1000 frames duplicated");
    T(!rec_error(*r) && !strcmp(rec_why(*r), "no error from FFmpeg"));
    delete r;
}

// REKODR_TEST_GPU for the length of a scope, then unset
struct TestGpuEnv {
    TestGpuEnv(const wchar_t *v) { SetEnvironmentVariableW(L"REKODR_TEST_GPU", v); }
    ~TestGpuEnv() { SetEnvironmentVariableW(L"REKODR_TEST_GPU", 0); }
};

// REKODR_TEST_GPU names whole words, "adapter" with its number, and only counts in a test copy with REKODR_TEST.
TEST(test_gpu_switches)
{
    SetEnvironmentVariableW(L"REKODR_TEST_GPU", 0);
    T(!test_gpu("") && !test_gpu("nvenc") && !test_gpu_encoder_missing("h264_nvenc"));
    {
        TestGpuEnv e(L"nvenc, av1decode,adapter=2,amf-run");
        i32 n = -1;
        T(test_gpu("") && test_gpu("nvenc") && test_gpu("av1decode") && !test_gpu("amf") && !test_gpu("gpudecode"));
        T(test_gpu("adapter", &n) && n == 2 && !test_gpu("adapt") && !test_gpu("nvenc-run"));
        T(test_gpu_encoder_missing("h264_nvenc") && test_gpu_encoder_missing("av1_nvenc"));
        T(!test_gpu_encoder_missing("h264_amf") && test_gpu_encoder_breaks("hevc_amf") && !test_gpu_encoder_breaks("hevc_nvenc"));
        T(!test_gpu_encoder_missing("libx264") && !test_gpu_encoder_breaks("libx264") && !test_gpu_encoder_missing("aac"));
        wchar_t had[64] = {};
        GetEnvironmentVariableW(L"REKODR_TEST", had, COUNT(had));
        SetEnvironmentVariableW(L"REKODR_TEST", 0);
        T(!test_gpu("") && !test_gpu("nvenc"));
        SetEnvironmentVariableW(L"REKODR_TEST", had[0] ? had : L"1");
    }
    T(!test_gpu(""));
}

// A master of (200, 100, 50) at `size`, coded by libx264 as the CPU's recording codes it
static bool test_gpu_master(const Path &file, const char *size)
{
    char filter[160];
    capture_filter_scaled(VENDOR_CPU, 0, 0, filter, sizeof filter);
    return test_colour_master("libx264", filter, -1, file, size);
}

// A clip preview of `master` is made, and shows (200, 100, 50) in BT.709 at limited range.
static void test_gpu_preview_true(const Path &master, const Path &preview, const char *what)
{
    i32 y = 0, cb = 0, cr = 0, wy, wcb, wcr;
    test_yuv_of(200, 100, 50, true, false, &wy, &wcb, &wcr);
    T(pv_build_file(master, preview) && pv_test_pixel(preview, &y, &cb, &cr));
    printf("test_gpu: %s: clip preview %d %d %d (want %d %d %d)\n", what, y, cb, cr, wy, wcb, wcr);
    T(abs(y - wy) <= 3 && abs(cb - wcb) <= 3 && abs(cr - wcr) <= 3);
    DeleteFileW(preview.s);
}

// The first frame the scrub decodes of `file` (asked to decode on the GPU), and whether it's a D3D11 texture
static bool test_gpu_scrub_frame(const Path &file, bool *gpu)
{
    static ScrubState st;
    st = {};
    st.pkt = av_packet_alloc();
    char err[256] = "";
    ScrubDec *d = &st.dec[0];
    AVFrame *fr = 0;
    bool ok = scrub_open(&st, d, file, true, err, sizeof err) && scrub_next(&st, d, &fr) && fr;
    *gpu = ok && fr->format == AV_PIX_FMT_D3D11;
    av_frame_free(&fr);
    scrub_free(&st);
    return ok;
}

// Each GPU fallback, forced through REKODR_TEST_GPU on a PC whose GPU has it all. A missing NVENC fails its test
// encode, so the detection and recording pick the next that works; a clip preview of frames decoded on a GPU whose
// encoders don't open copies them to libx264, in the right colours; with no GPU decoding the scrub gets frames in
// memory and AV1 isn't offered; with no AV1 decoding AV1 goes to dav1d and isn't offered either; an encoder that
// fails a second into each recording fails it with an error after frames were written, which counts towards the CPU.
TEST(test_gpu_fallbacks_forced)
{
    media_init();
    if (!capture_probe(VENDOR_NVENC, "h264")) {
        test_skip_env("test_gpu_fallbacks_forced", "hardware", "no NVENC");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path master = {}, preview = {};
    swprintf(master.s, MAX_PATH, L"%srekodr-test-gpufb-%u.mkv", temp, GetCurrentProcessId());
    swprintf(preview.s, MAX_PATH, L"%srekodr-test-gpufb-%u.mp4", temp, GetCurrentProcessId());
    T(test_gpu_master(master, "1920x1080"));
    bool gpu = false;
    T(test_gpu_scrub_frame(master, &gpu) && gpu); // decoded on the GPU when nothing is forced
    {
        TestGpuEnv e(L"nvenc");
        T(!capture_probe(VENDOR_NVENC, "h264") && capture_probe(VENDOR_CPU, "h264"));
        DetectJob j = {0, 0};
        detect_codec_thread(&j);
        RecSettings rs = {};
        str_set(rs.encoder.s, "auto");
        T(!(j.works & (1 << VENDOR_NVENC)) && (j.works & (1 << VENDOR_CPU)));
        i32 v = pick_vendor(rs, j.works);
        T(v >= 0 && v != VENDOR_NVENC);
        test_gpu_preview_true(master, preview, "no NVENC");
    }
    {
        TestGpuEnv e(L"gpudecode");
        T(test_gpu_scrub_frame(master, &gpu) && !gpu);
        T(!capture_probe(VENDOR_NVENC, "av1"));
        test_gpu_preview_true(master, preview, "no GPU decoding");
    }
    {
        TestGpuEnv e(L"av1decode");
        AVBufferRef *dev = 0;
        T(gpu_device_new(&dev) >= 0);
        T(!media_gpu_av1(dev) && strcmp(media_decoder(AV_CODEC_ID_AV1, dev)->name, "av1"));
        av_buffer_unref(&dev);
        T(!capture_probe(VENDOR_NVENC, "av1"));
    }
    DeleteFileW(master.s);
    {
        TestGpuEnv e(L"nvenc-run");
        T(capture_probe(VENDOR_NVENC, "h264"));
        Path run = {};
        swprintf(run.s, MAX_PATH, L"%srekodr-test-gpufb-run-%u", temp, GetCurrentProcessId());
        SHCreateDirectoryExW(0, run.s, 0);
        RecSettings rs = {};
        rs.fps = 30;
        rs.bitrate_mbps = 4;
        rs.peak_factor = 2;
        str_set(rs.codec.s, "h264");
        str_set(rs.preset.s, "p1");
        str_set(rs.rate_control.s, "vbr");
        rs.test_source = true;
        static CapSpec spec;
        capture_spec(&spec, VENDOR_NVENC, rs, false);
        T(strstr(spec.graph, ",hwupload") && !strcmp(spec.encoder, "h264_nvenc")); // the test picture as a texture
        Capture *c = capture_start(spec, run, -1, 0, false);
        T(c != 0);
        u64 t0 = GetTickCount64();
        while (c && capture_code(c) < 0 && GetTickCount64() - t0 < 15000) Sleep(50);
        T(c && capture_code(c) == 1 && c->frames >= 30 && rec_error(*c));
        T(c && rec_encoder_fault(rec_error(*c), "h264_nvenc")); // it counts as the encoder's fault
        i32 fails = 0;
        if (c) T(!rec_gpu_failed(&fails, true, c->frames > 0, GetTickCount64() - t0, false) && fails == 1);
        if (c) {
            if (capture_code(c) < 0) capture_stop(c, 0, true, 5000);
            capture_release(c);
        }
        T(remove_tree(run));
    }
}

// A GPU other than the first: with REKODR_TEST_GPU adapter=N Rekodr's test encodes, the scrub's decoding and clip
// previews run on it. Here an AMD or Intel GPU next to the first: its own encoder passes HEVC's test encode (AMF or
// Quick Sync), it decodes the scrub's H.264, and a clip preview made on it has the right colours.
TEST(test_gpu_second_adapter)
{
    media_init();
    IDXGIFactory1 *factory = 0;
    i32 found = -1, family = -1;
    char name[64] = "";
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        IDXGIAdapter1 *a = 0;
        u32 first = 0;
        for (UINT i = 0; found < 0 && factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d = {};
            a->GetDesc1(&d);
            if (!i) first = d.VendorId;
            i32 v = gpu_vendor_encoder(d.VendorId);
            if (i && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && v >= 0 && d.VendorId != first) {
                found = (i32)i, family = v;
                perf_model(d.Description, name, sizeof name);
            }
            a->Release();
        }
        factory->Release();
    }
    if (found < 0) {
        test_skip_env("test_gpu_second_adapter", "hardware", "no second GPU of another vendor");
        return;
    }
    wchar_t temp[MAX_PATH], env[32];
    GetTempPathW(MAX_PATH, temp);
    Path master = {}, preview = {};
    swprintf(master.s, MAX_PATH, L"%srekodr-test-gpu2-%u.mkv", temp, GetCurrentProcessId());
    swprintf(preview.s, MAX_PATH, L"%srekodr-test-gpu2-%u.mp4", temp, GetCurrentProcessId());
    T(test_gpu_master(master, "1920x1080"));
    swprintf(env, COUNT(env), L"adapter=%d", found);
    {
        TestGpuEnv e(env);
        // HEVC: AMF's H.264 fails on the screen's BGRA textures on some AMD GPUs (printed, not checked)
        bool h264 = capture_probe(family, "h264"), hevc = capture_probe(family, "hevc");
        printf("test_gpu_second_adapter: GPU %d %s: %s test encodes: H.264 %s, HEVC %s\n", found, name,
               VENDOR_KEYS[family], h264 ? "passed" : "failed", hevc ? "passed" : "failed");
        T(hevc && !capture_probe(family == VENDOR_NVENC ? VENDOR_AMF : VENDOR_NVENC, "hevc"));
        bool gpu = false;
        T(test_gpu_scrub_frame(master, &gpu) && gpu);
        test_gpu_preview_true(master, preview, name);
    }
    DeleteFileW(master.s);
}

// System info lists every GPU Windows has, with its vendor, driver and what it encodes and decodes; ASCII only.
TEST(test_sysinfo)
{
    static char gpus[4096], text[6144];
    sysinfo_gpus(gpus, sizeof gpus);
    str_set(g_sysinfo.gpus, gpus);
    sysinfo_text(text, sizeof text);
    printf("test_sysinfo:\n%s", text);
    T(starts_with(text, APP_NAME " ") && strstr(text, ", Windows ") && strstr(text, "\nGPU 0: ") &&
      strstr(text, ", driver ") && strstr(text, "  encodes: ") && strstr(text, " - decodes: ") &&
      strstr(text, "Encoders that passed at start: "));
    for (const char *c = text; *c; c++) T((u8)*c < 128);
    g_sysinfo.gpus[0] = 0;
}

// While recording is off (keep.cpp) nothing about what the player does is kept: no timeline lines, sessions, new
// apps, lookups, markers or log lines naming an app, and that holds afterwards for moments in the off stretch. Games
// only, with no game in front, records nothing.
TEST(test_keep_off)
{
    wchar_t temp[MAX_PATH], log_path[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths paths_before = g_app.paths;
    Path buffer_before = g_app.config.buffer_dir;
    i32 apps_before = g_app.config.app_count;
    swprintf(g_app.paths.local_dir.s, MAX_PATH, L"%srekodr-tests-keep-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.local_dir.s, 0);
    g_app.config.buffer_dir = g_app.paths.local_dir;
    swprintf(log_path, MAX_PATH, L"%srekodr-tests-keep-%lu.log", temp, GetCurrentProcessId());
    DeleteFileW(log_path);
    wcscpy_s(g_log_path, log_path);
    for (i32 k = 0; k < g_layers.set.count; k++) layer_free_samples(&g_layers.set.layers[k]);
    g_layers = {};
    g_layers.dir = path_join(g_app.paths.local_dir, L"layers");
    g_markers.loaded = true, g_markers.count = 0;
    g_keep = {};
    Sessions &ss = g_app.sessions;
    memset(&ss, 0, sizeof ss);
    ss.loaded = true;

    i32 front = layer_register("test front", LAYER_SPANS, 0, 0, 0, 0);
    T(front >= 0 && keep_on() && keep_at(now_us()));

    // Off: the player stopped recording
    keep_set(KEEP_PAUSED, true);
    const i64 from = g_keep.stretches[0].from;
    T(!keep_on() && keep_paused() && !keep_waiting() && g_keep.count == 1 && !g_keep.stretches[0].to);
    T(keep_at(from - 1) && !keep_at(from) && !keep_at(now_us() + 1000000));
    RecSnapshot snap = {};
    rec_snapshot(&snap);
    T(snap.paused);

    T(!layer_hold(front, now_us(), "secret.exe") && !layer_value(front, now_us(), 1));
    T(markers_add(now_us(), 1, "a note") == 0 && g_markers.count == 0);
    LookAnswer ans = {};
    T(gamedb_lookup("{\"exe\":\"secret.exe\"}", &ans) == -1);

    i32 n_apps = g_app.config.app_count;
    g_app.options.capture_slot = 1; // no hotkeys taken by a test
    Event e = {};
    e.kind = EV_AUDIO;
    e.a = AE_HEARD;
    e.b = now_us();
    snprintf(e.text, sizeof e.text, "secret.exe\tC:\\Games\\Secret\\secret.exe");
    audio_on_event(e);
    T(g_app.config.app_count == n_apps);
    e.a = AE_GAME;
    e.b = 1234 | (1ll << 33); // the watcher still thought recording was on
    snprintf(e.text, sizeof e.text, "secret2.exe\tC:\\Games\\Secret\\secret2.exe");
    audio_on_event(e);
    T(g_app.config.app_count == n_apps);
    sessions_on_game("secret.exe");
    bool open = false;
    for (const Session &s : ss.items) open |= s.state != SES_FREE;
    T(!open);
    g_app.options.capture_slot = 0;
    g_app.audio.game = {};
    g_app.audio.game_pid = 0;

    log_named("playing %s", "secret.exe");
    log_line("plain line");

    // On again: from now on things are kept, but nothing for a moment while it was off
    keep_set(KEEP_PAUSED, false);
    const i64 to = g_keep.stretches[0].to;
    T(keep_on() && to >= from && keep_at(to) && !keep_at(to - 1) && keep_at(from - 1));
    T(!layer_hold(front, from + 1, "a.exe") && layer_hold(front, to + 1, "b.exe"));
    T(markers_add(from + 1, 1, "late") == 0 && markers_add(to + 1, 1, "kept") == to + 1 && g_markers.count == 1);
    log_named("playing %s", "kept.exe");

    // Games only: the desktop waits; a game in front or its window recorded doesn't
    static Config cfg;
    cfg = {};
    cfg.record_mode = RECORD_GAMES;
    T(audio_waiting(cfg, false, false) && !audio_waiting(cfg, true, false) && !audio_waiting(cfg, false, true));
    cfg.record_mode = RECORD_ALL;
    T(!audio_waiting(cfg, false, false));
    keep_set(KEEP_WAITING, true);
    rec_snapshot(&snap);
    T(snap.paused && keep_waiting() && !keep_paused() && !keep_on() && g_keep.count == 2);
    T(!layer_value(front, now_us(), 2) && markers_add(now_us(), 1, "x") == 0);
    keep_set(KEEP_PAUSED, true); // stopped while waiting: still the one stretch
    T(!keep_waiting() && g_keep.count == 2);
    keep_set(KEEP_WAITING, false);
    keep_set(KEEP_PAUSED, false);
    rec_snapshot(&snap);
    T(keep_on() && !snap.paused && g_keep.count == 2 && g_keep.stretches[1].to);

    log_flush();
    g_log_path[0] = 0;
    FILE *f = _wfopen(log_path, L"rb");
    bool plain = false, secret = false, kept = false;
    char line[512];
    while (f && fgets(line, sizeof line, f)) {
        plain |= strstr(line, "plain line") != 0;
        secret |= strstr(line, "secret") != 0;
        kept |= strstr(line, "playing kept.exe") != 0;
    }
    if (f) fclose(f);
    T(plain && !secret && kept);
    DeleteFileW(log_path);

    for (i32 k = 0; k < g_layers.set.count; k++) layer_free_samples(&g_layers.set.layers[k]);
    g_layers = {};
    g_markers.loaded = false, g_markers.count = 0;
    g_keep = {};
    memset(&ss, 0, sizeof ss);
    g_app.config.app_count = apps_before;
    SHFILEOPSTRUCTW op = {};
    wchar_t dir[MAX_PATH + 1] = {};
    wcscpy_s(dir, g_app.paths.local_dir.s);
    op.wFunc = FO_DELETE, op.pFrom = dir, op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
    g_app.paths = paths_before;
    g_app.config.buffer_dir = buffer_before;
}

// A mic that fails the same way on every retry is logged once; another failure, or one after it worked, is logged
TEST(test_audio_fail_once)
{
    u32 last = 0;
    T(audio_fail_new(&last, 0x80070490u) && !audio_fail_new(&last, 0x80070490u) && !audio_fail_new(&last, 0x80070490u));
    T(audio_fail_new(&last, 0x88890004u) && audio_fail_new(&last, 0x80070490u));
    last = 0; // the capture started
    T(audio_fail_new(&last, 0x80070490u));
}

// A person in a Discord call through VoiceStreams: their track goes by a name from Options, else the exe's File
// description (their username as typed), else the username in the exe's name, else their user id.
TEST(test_voicestreams_names)
{
    char name[64], id[24];
    T(voicestreams_person("discord-test_user-222222222222222222.exe", name, sizeof name, id, sizeof id));
    T(!strcmp(name, "test_user") && !strcmp(id, "222222222222222222"));
    T(voicestreams_person("discord-a-b.c-222222222222222222.exe", name, sizeof name, id, sizeof id));
    T(!strcmp(name, "a-b.c"));
    T(voicestreams_person("discord-222222222222222222.exe", name, sizeof name, id, sizeof id) && !name[0] &&
      !strcmp(id, "222222222222222222"));
    T(!voicestreams_person("discord.exe", name, sizeof name, id, sizeof id));
    T(!voicestreams_person("discord-ptb.exe", name, sizeof name, id, sizeof id));
    T(!voicestreams_person("discord-sam-1234.exe", name, sizeof name, id, sizeof id)); // too short for an id
    T(!voicestreams_person("discord--222222222222222222.exe", name, sizeof name, id, sizeof id));
    T(!voicestreams_person("discord-sam222222222222222222.exe", name, sizeof name, id, sizeof id));
    T(!voicestreams_person("discord-sam-222222222222222222.dll", name, sizeof name, id, sizeof id));

    static Config keep;
    keep = g_app.config;
    Config &c = g_app.config;
    c.app_count = 0;
    char shown[128];
    audio_display_name(c, "discord-test_user-222222222222222222.exe", shown, sizeof shown);
    T(!strcmp(shown, "test_user"));
    audio_display_name(c, "discord-222222222222222222.exe", shown, sizeof shown);
    T(!strcmp(shown, "222222222222222222"));
    c.app_count = 1;
    c.apps[0] = {};
    str_set(c.apps[0].exe.s, "discord-test_user-222222222222222222.exe");
    str_set(c.apps[0].desc.s, "sam.k");
    audio_display_name(c, c.apps[0].exe.s, shown, sizeof shown);
    T(!strcmp(shown, "sam.k"));
    str_set(c.apps[0].name.s, "Sam");
    audio_display_name(c, c.apps[0].exe.s, shown, sizeof shown);
    T(!strcmp(shown, "Sam"));
    // A save names the track the same way
    static SaveSettings s;
    s = {};
    display_name(s, "discord-test_user-222222222222222222.exe", shown, sizeof shown);
    T(!strcmp(shown, "test_user"));
    display_name(s, "overwatch.exe", shown, sizeof shown);
    T(!strcmp(shown, "Overwatch"));
    g_app.config = keep;
}

// Windows' cached name for the exe goes when it isn't Rekodr's own, so an old one isn't shown after an update
TEST(test_install_name_stale)
{
    T(install_name_stale(L"Rekodr replay buffer") && install_name_stale(L"rekodr"));
    T(!install_name_stale(L"" APP_NAME) && !install_name_stale(L""));
}

// A name given to javaw.exe in Options names no game: each run is what was found out about it (vanilla is Minecraft,
// a modpack is the modpack), while any other exe's given name stands.
TEST(test_java_given_name)
{
    static Config keep;
    keep = g_app.config;
    Config &c = g_app.config;
    c.app_count = 2;
    c.apps[0] = {};
    str_set(c.apps[0].exe.s, "javaw.exe");
    str_set(c.apps[0].name.s, "GregTech New Horizons");
    c.apps[0].category = CAT_GAME;
    c.apps[0].session_mode = SESSION_ASK;
    c.apps[1] = {};
    str_set(c.apps[1].exe.s, "game.exe");
    str_set(c.apps[1].name.s, "The Game");
    str_set(c.apps[1].desc.s, "Game Launcher");
    char name[128];
    str_set(c.apps[0].desc.s, "Minecraft");
    audio_display_name(c, "javaw.exe", name, sizeof name);
    T(!strcmp(name, "Minecraft"));
    str_set(c.apps[0].desc.s, "GT New Horizons");
    audio_display_name(c, "javaw.exe", name, sizeof name);
    T(!strcmp(name, "GT New Horizons"));
    audio_display_name(c, "game.exe", name, sizeof name);
    T(!strcmp(name, "The Game"));
    str_set(c.apps[0].desc.s, "Minecraft (Modded)"); // a loader with many mods that no pack matches
    audio_display_name(c, "javaw.exe", name, sizeof name);
    T(!strcmp(name, "Minecraft (Modded)"));
    // a java not named yet is never shown by its exe's name: Minecraft as a game, else Java
    str_set(c.apps[0].desc.s, "");
    audio_display_name(c, "javaw.exe", name, sizeof name);
    T(!strcmp(name, "Minecraft"));
    c.apps[0].category = CAT_APP;
    audio_display_name(c, "javaw.exe", name, sizeof name);
    T(!strcmp(name, "Java"));
    c.apps[0].category = CAT_GAME;
    audio_display_name(c, "java.exe", name, sizeof name); // not listed at all
    T(!strcmp(name, "Java"));
    // a java's File description is the runtime's, never a game's name
    char desc[128] = "x";
    exe_description("C:\\Program Files\\Java\\bin\\javaw.exe", desc, sizeof desc);
    T(!desc[0]);
    // a java not told apart yet isn't a game's session, whatever name it was given
    T(!sessions_game_ok("javaw.exe"));
    // the open session of a vanilla run is Minecraft once the service says so
    Sessions &ss = g_app.sessions;
    memset(&ss, 0, sizeof ss);
    ss.loaded = true;
    i64 t = 1000000000000ll;
    Session *s = session_new("javaw.exe", "Javaw", t, t + 60000000ll);
    str_set(c.apps[0].desc.s, "Minecraft");
    sessions_game_renamed("javaw.exe", false);
    T(s->state == SES_OPEN && !strcmp(s->name, "Minecraft"));
    memset(&ss, 0, sizeof ss);
    g_app.config = keep;
}

// Change game on an unsaved session files it under the game picked, detection doesn't rename it after, and a saved
// one can't be changed this way
TEST(test_session_change_game)
{
    static Config keep;
    keep = g_app.config;
    Config &c = g_app.config;
    c.app_count = 1;
    c.apps[0] = {};
    str_set(c.apps[0].exe.s, "javaw.exe");
    str_set(c.apps[0].desc.s, "GT New Horizons");
    c.apps[0].category = CAT_GAME;
    c.apps[0].session_mode = SESSION_ASK;
    Sessions &ss = g_app.sessions;
    memset(&ss, 0, sizeof ss);
    ss.loaded = true;
    i64 t = 1000000000000ll;
    Session *s = session_new("javaw.exe", "GT New Horizons", t, t + 60000000ll);
    T(s);
    s->state = SES_NOT_SAVED;
    T(sessions_set_game(s->id, "Minecraft") && !strcmp(s->name, "Minecraft") && s->picked);
    T(!sessions_set_game(s->id, "Minecraft"));
    s->state = SES_OPEN; // still being played: what detection names it doesn't replace the game picked
    sessions_game_renamed("javaw.exe", false);
    T(!strcmp(s->name, "Minecraft"));
    s->state = SES_SAVED;
    T(!sessions_set_game(s->id, "Terraria") && !strcmp(s->name, "Minecraft"));
    s->pid = 4242;
    T(sessions_run_pid("javaw.exe", t + 1000, t + 2000) == 4242 && !sessions_run_pid("javaw.exe", t - 2000, t - 1000) &&
      !sessions_run_pid("game.exe", t + 1000, t + 2000));
    // Its save passes its exe with its name, so a game renamed since keeps its own choices; after Change game it's
    // another game and passes none. No worker runs: the queued requests are only read, then dropped.
    save_stop();
    static Saving keep_saving;
    keep_saving = g_app.saving;
    g_save_q.thread = GetCurrentThread(); // a pseudo handle: save_queue starts no worker
    g_save_q.count = 0;
    Session *r = session_new("javaw.exe", "GT New Horizons", t + 120000000ll, t + 180000000ll);
    T(r);
    if (r) {
        r->state = SES_NOT_SAVED;
        T(session_save(r) && g_save_q.count == 1 && !strcmp(g_save_q.items[0].game_exe, "javaw.exe"));
        r->picked = true;
        r->state = SES_NOT_SAVED;
        T(session_save(r) && g_save_q.count == 2 && !g_save_q.items[1].game_exe[0]);
    }
    g_save_q.count = 0;
    g_pending_count = 0; // its clips were never made: not left to be made again
    pending_write();
    g_save_q.thread = 0;
    g_app.saving = keep_saving;
    memset(&ss, 0, sizeof ss);
    g_app.config = keep;
}

// Share's and links' copies go in the share lane, of the buffer or of a file, beside a clip's save in the other.
// Cancelling takes a queued job out of its own lane. No worker runs: the requests are only read.
TEST(test_save_lanes)
{
    save_stop();
    static Saving keep_saving;
    keep_saving = g_app.saving;
    g_save_q.thread = g_share_q.thread = GetCurrentThread(); // pseudo handles: save_queue starts no worker
    g_save_q.count = g_share_q.count = 0;
    i64 t = 1000000000000ll;
    static EditJob e;
    e = {};
    u32 copy = save_range_copy(SAVE_SHARE, t, t + 5000000, e);
    u32 clip = save_range(t, t + 5000000, SAVE_CLIP, "");
    e.src.s[0] = L'x';
    u32 edit = save_edit(SAVE_SHARE, e);
    e.src.s[0] = L'x';
    u32 keep = save_edit(SAVE_KEEP, e);
    T(copy && clip && edit && keep && g_share_q.count == 2 && g_share_q.items[0].id == copy &&
      g_share_q.items[1].id == edit && g_save_q.count == 2 && g_save_q.items[0].id == clip &&
      g_save_q.items[1].id == keep);
    save_cancel(copy);
    T(g_share_q.count == 1 && g_save_q.count == 2 && save_view(copy)->state == SAVE_CANCELLED);
    g_save_q.count = g_share_q.count = 0;
    g_pending_count = 0; // its clips were never made: not left to be made again
    pending_write();
    g_save_q.thread = g_share_q.thread = 0;
    g_app.saving = keep_saving;
}

// The pipe's "saved" lines name every kind of saved file, and none for a link's copy or a render
TEST(test_pipe_kind_names)
{
    T(!strcmp(pipe_kind_name(SAVE_CLIP), "clip") && !strcmp(pipe_kind_name(SAVE_SESSION), "session"));
    T(!strcmp(pipe_kind_name(SAVE_KEEP), "keep") && !strcmp(pipe_kind_name(SAVE_SHARE), "share"));
    T(!pipe_kind_name(SAVE_LINK) && !pipe_kind_name(SAVE_RENDER));
    T(!pipe_kind_name((SaveKind)(SAVE_RENDER + 1))); // a kind with no case
}

// Share has the GPU's encoder first: a save lane job encoding on the GPU is held while the share lane runs one, and
// carries on after; a cancel ends a hold. Only a GPU encoder's job gets the hold (save_media sets it).
TEST(test_save_held_for_share)
{
    static SaveWork keep_work;
    keep_work = g_save_work;
    g_save_work.req = {};
    g_save_work.req.id = 777;
    bool stops[2] = {g_save_q.stop, g_share_q.stop};
    g_save_q.stop = g_share_q.stop = false;
    InterlockedExchange(&g_share_busy, 0);
    T(!save_media_hold(&g_save_work) && !g_save_held);
    InterlockedExchange(&g_share_busy, 1);
    T(save_media_hold(&g_save_work) && g_save_held);
    InterlockedExchange(&g_share_busy, 0);
    T(!save_media_hold(&g_save_work) && !g_save_held);
    static MediaJob j;
    media_job_reset(&j);
    str_set(media_add_output(&j, "vout", false)->encoder, "libx264");
    media_add_output(&j, "1:a", true);
    T(!media_gpu_out(j));
    str_set(media_add_output(&j, "vcam", false)->encoder, "h264_nvenc");
    T(media_gpu_out(j) == &j.out[2]);
    // What a job did to the video, for Share's log
    g_save_work.method[0] = 0;
    edit_encoder(&j.out[0], VENDOR_CPU, 5000);
    save_method_note(&g_save_work, j);
    T(!strcmp(g_save_work.method, "re-encode libx264 medium"));
    media_job_reset(&j);
    media_add_output(&j, "0:v", true);
    g_save_work.method[0] = 0;
    save_method_note(&g_save_work, j);
    T(!strcmp(g_save_work.method, "stream copy"));
    g_save_work = keep_work;
    g_save_q.stop = stops[0], g_share_q.stop = stops[1];
}

// Share's timings, measured, only with REKODR_SHARE_BENCH set to a clip (a copy of real footage): the Share is that
// clip squeezed to a third of its size with no sound. REKODR_SHARE_BENCH_SAVE is the save run beside it (a Keep's
// re-encode at constant quality on the GPU), else the same clip. Each is timed as Share made it before (p6 in two
// passes, picked by how busy the GPU is with the save running on) and now (p1 in one pass, the save held).
static f64 bench_encode(const Path &src, const Path &out, u8 vendor, i32 kbps, bool fast, i64 *bytes)
{
    static MediaJob j;
    media_job_reset(&j);
    media_add_input(&j, src, false);
    j.graph = "[0:v]null[vout]";
    edit_encoder(media_add_output(&j, "vout", false), vendor, kbps, fast);
    j.out_path = out;
    str_set(j.out_format, "mp4");
    u64 t0 = GetTickCount64();
    i32 code = media_run(&j);
    f64 s = (GetTickCount64() - t0) / 1000.0;
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    *bytes = GetFileAttributesExW(out.s, GetFileExInfoStandard, &fa)
                 ? (i64)(((u64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) : 0;
    DeleteFileW(out.s);
    return code == 0 ? s : -1;
}

struct BenchSave {
    Path          src, out;
    f64           secs;
    volatile LONG done;
};

static DWORD WINAPI bench_save_thread(void *arg)
{
    BenchSave *b = (BenchSave *)arg;
    SaveWork *w = &g_save_work;
    w->req = {};
    w->req.id = 900001;
    w->req.kind = SAVE_KEEP;
    media_job_reset(&w->job);
    media_add_input(&w->job, b->src, false);
    w->job.graph = "[0:v]null[vout]";
    edit_encoder(media_add_output(&w->job, "vout", false), VENDOR_NVENC, 0);
    w->job.out_path = b->out;
    str_set(w->job.out_format, "mp4");
    char err[256];
    u64 t0 = GetTickCount64();
    i32 code = save_media(w, err, sizeof err);
    b->secs = code == 0 ? (GetTickCount64() - t0) / 1000.0 : -1;
    DeleteFileW(b->out.s);
    InterlockedExchange(&b->done, 1);
    return 0;
}

TEST(test_share_bench)
{
    wchar_t clip[MAX_PATH], save_src[MAX_PATH];
    if (!GetEnvironmentVariableW(L"REKODR_SHARE_BENCH", clip, MAX_PATH)) return;
    if (!GetEnvironmentVariableW(L"REKODR_SHARE_BENCH_SAVE", save_src, MAX_PATH)) wcscpy(save_src, clip);
    static SaveWork keep_work;
    keep_work = g_save_work;
    bool stops[2] = {g_save_q.stop, g_share_q.stop};
    g_save_q.stop = g_share_q.stop = false;
    Path src = {}, out = {};
    wcscpy(src.s, clip);
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(out.s, MAX_PATH, L"%srekodr-bench-share-%u.mp4", temp, GetCurrentProcessId());
    static MediaProbe p;
    char err[256];
    T(media_probe(src, &p, err, sizeof err) && p.duration > 1);
    i64 src_bytes = 0;
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    if (GetFileAttributesExW(src.s, GetFileExInfoStandard, &fa))
        src_bytes = (i64)(((u64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow);
    i64 limit = src_bytes / 3;
    i32 kbps = (i32)(limit * (1 - SHARE_MARGIN) * 8 * 0.98 / 1000 / p.duration);
    printf("share bench: %.1f s clip, %.1f MB, squeezed to %.1f MB at %d kbps\n", p.duration, src_bytes / SHARE_MIB,
           limit / SHARE_MIB, kbps);
    // A squeezed Share alone
    i64 b6 = 0, b1 = 0;
    f64 s6 = bench_encode(src, out, VENDOR_NVENC, kbps, false, &b6);
    f64 s1 = bench_encode(src, out, VENDOR_NVENC, kbps, true, &b1);
    printf("  squeezed alone: p6 two passes %.1f s (%.1f MB), p1 one pass %.1f s (%.1f MB)\n", s6, b6 / SHARE_MIB, s1,
           b1 / SHARE_MIB);
    T(s6 > 0 && s1 > 0 && b1 <= limit);
    // A squeezed Share pressed while a save re-encodes on the GPU: before, and now
    for (i32 now = 0; now < 2; now++) {
        static BenchSave bs;
        bs = {};
        wcscpy(bs.src.s, save_src);
        swprintf(bs.out.s, MAX_PATH, L"%srekodr-bench-save-%u.mp4", temp, GetCurrentProcessId());
        HANDLE th = CreateThread(0, 0, bench_save_thread, &bs, 0, 0);
        Sleep(2000); // the save is encoding
        u64 t0 = GetTickCount64();
        if (now) InterlockedExchange(&g_share_busy, 1);
        f64 load = now ? share_lane_load() : gpu_encode_load();
        u8 vendor = load >= EXPORT_GPU_BUSY ? VENDOR_CPU : VENDOR_NVENC;
        i64 bytes = 0;
        f64 enc = bench_encode(src, out, vendor, kbps, now == 1, &bytes);
        f64 share_s = (GetTickCount64() - t0) / 1000.0;
        InterlockedExchange(&g_share_busy, 0);
        WaitForSingleObject(th, INFINITE);
        CloseHandle(th);
        printf("  during a save, %s: GPU encoder %.0f%% busy -> %s, share %.1f s (encode %.1f s, %.1f MB), "
               "save %.1f s\n",
               now ? "now (save held)" : "before", load, vendor == VENDOR_CPU ? "CPU" : "NVENC", share_s, enc,
               bytes / SHARE_MIB, bs.secs);
        T(enc > 0 && bs.secs > 0 && bs.done);
    }
    g_save_work = keep_work;
    g_save_q.stop = stops[0], g_share_q.stop = stops[1];
}

// A Share squeezed under its max size takes NVENC's fastest preset in one pass; any other sized copy two passes of
// p6, and a constant quality p5.
TEST(test_share_fast_preset)
{
    MediaOut o = {};
    edit_encoder(&o, VENDOR_NVENC, 6000, true);
    T(!strcmp(o.encoder, "h264_nvenc") && strstr(o.opts, "preset=p1") && !strstr(o.opts, "multipass") &&
      strstr(o.opts, "rc=cbr b=6000k"));
    edit_encoder(&o, VENDOR_NVENC, 6000);
    T(strstr(o.opts, "preset=p6") && strstr(o.opts, "multipass=fullres"));
    edit_encoder(&o, VENDOR_NVENC, 0, true);
    T(strstr(o.opts, "preset=p5 rc=vbr"));
    edit_encoder(&o, VENDOR_CPU, 6000, true);
    T(strstr(o.opts, "preset=medium"));
}

// The newest Share pressed wins: one running for the same press is that Share; any other running is cancelled,
// marked replaced, with no sound and nothing on the clipboard; an edit's quiet link update runs on.
TEST(test_share_press)
{
    static ShareJob keep[COUNT(g_share.jobs)];
    memcpy(keep, g_share.jobs, sizeof keep);
    u32 keep_next = g_share.next_id;
    memset(g_share.jobs, 0, sizeof g_share.jobs);
    ShareJob &a = g_share.jobs[0], &q = g_share.jobs[1], &d = g_share.jobs[2];
    a.v.id = 1, a.v.state = SHARE_MAKING, a.press = 11, a.started_ms = GetTickCount64();
    q.v.id = 2, q.v.state = SHARE_UPLOADING, q.press = 22, q.quiet = true;
    d.v.id = 3, d.v.state = SHARE_DONE, d.press = 33;
    u32 n = share_presses();
    T(share_press(11) == 1 && share_presses() == n && a.v.state == SHARE_MAKING);
    T(share_press(44) == 0 && share_presses() == n + 1);
    T(a.v.state == SHARE_FAILED && a.v.replaced && a.cancelled && !strcmp(a.v.error, "Cancelled"));
    T(q.v.state == SHARE_UPLOADING && !q.v.replaced && d.v.state == SHARE_DONE && !d.v.replaced);
    T(share_press(11) == 0); // a press for what was replaced is a new Share
    memcpy(g_share.jobs, keep, sizeof keep);
    g_share.next_id = keep_next;
}

// The layers are kept back to the buffer's oldest footage, or further for a session whose footage is in another
// folder (nothing trims it); a session in the buffer goes with the buffer
TEST(test_sessions_layers_from)
{
    static Config keep;
    keep = g_app.config;
    wcscpy_s(g_app.config.buffer_dir.s, L"C:\\Buffer");
    Sessions &ss = g_app.sessions;
    memset(&ss, 0, sizeof ss);
    ss.loaded = true;
    const i64 t = 1000000000000ll, oldest = t + 600000000ll;
    T(sessions_layers_from(oldest) == oldest);
    Session *here = session_new("game.exe", "Game", t, t + 60000000ll);
    T(here);
    here->state = SES_NOT_SAVED;
    wcscpy_s(here->buffer.s, L"c:\\buffer");
    T(sessions_layers_from(oldest) == oldest);
    Session *away = session_new("other.exe", "Other", t + 1000, t + 60000000ll);
    T(away);
    away->state = SES_NOT_SAVED;
    wcscpy_s(away->buffer.s, L"D:\\Old buffer");
    T(sessions_layers_from(oldest) == t + 1000 && sessions_layers_from(t) == t);
    away->state = SES_FREE;
    T(sessions_layers_from(oldest) == oldest);
    memset(&ss, 0, sizeof ss);
    g_app.config = keep;
}

// A session that ended while main was down, with the recorder watching, is asked about at main's start as if main
// had seen it end, and only once: sessions.txt keeps it. One that ended while nothing watched (or before this
// recorder started) waits under unsaved sessions. The recorder reads sessions.txt for how far back the layers go.
TEST(test_sessions_ended_while_main_down)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    static Config keep_config;
    keep_config = g_app.config;
    Paths keep_paths = g_app.paths;
    swprintf(g_app.paths.local_dir.s, MAX_PATH, L"%srekodr-tests-sesdown-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.local_dir.s, 0);
    g_app.config.buffer_dir = g_app.paths.local_dir;
    g_app.config.session_gap_min = 1;
    g_app.config.session_min_length_min = 0;
    g_app.config.app_count = 1;
    g_app.config.apps[0] = {};
    str_set(g_app.config.apps[0].exe.s, "game.exe");
    g_app.config.apps[0].category = CAT_GAME;
    g_app.config.apps[0].session_mode = SESSION_ASK;
    FILETIME created, x, k, u;
    GetProcessTimes(GetCurrentProcess(), &created, &x, &k, &u);
    const i64 M = 60000000, base = filetime_to_us(created) - 60 * M;
    {
        FILE *f = _wfopen(path_join(g_app.config.buffer_dir, L"activity.tsv").s, L"wb");
        fprintf(f, "%lld\tgame.exe\n%lld\t\n", (long long)base, (long long)(base + 10 * M));
        fclose(f);
    }
    Sessions &ss = g_app.sessions;
    auto load = [&](i64 rec_since) {
        memset(&ss, 0, sizeof ss);
        g_ses_rec_since_us = rec_since;
        sessions_load();
        for (Session &s : ss.items)
            if (s.state != SES_FREE) return &s;
        return (Session *)0;
    };
    Session *s = load(0); // nothing watched
    T(s && s->state == SES_NOT_SAVED && s->start_us == base && s->end_us == base + 10 * M);
    s = load(base + 30 * M); // the recorder started after it ended
    T(s && s->state == SES_NOT_SAVED);
    s = load(base - M); // the recorder watched it end
    T(s && s->state == SES_ASKING && !s->asked);
    s->asked = true; // the toast asked; no answer
    sessions_not_now();
    T(s->state == SES_NOT_SAVED);
    sessions_stop(); // sessions.txt written
    s = load(base - M); // main starts again: known, not asked again
    T(s && s->state == SES_NOT_SAVED);
    {
        // Not in sessions.txt any more, but a main was up after it ended: it was decided then
        memset(&ss, 0, sizeof ss);
        ss.loaded = ss.dirty = true;
        sessions_stop();
        Session *again = load(base - M);
        T(again && again->state == SES_NOT_SAVED);
        s = again;
    }
    i32 n = 0;
    for (const Session &one : ss.items) n += one.state != SES_FREE;
    T(n == 1);
    // The recorder's cutoff: a session in another folder than the buffer keeps the layers from its start
    T(sessions_file_layers_from(base + 50 * M) == base + 50 * M);
    s->buffer = {};
    wcscpy_s(s->buffer.s, L"D:\\Old buffer");
    ss.dirty = true;
    sessions_stop();
    T(sessions_file_layers_from(base + 50 * M) == base && sessions_file_layers_from(base - M) == base - M);
    memset(&ss, 0, sizeof ss);
    g_ses_rec_since_us = 0;
    DeleteFileW(path_join(g_app.paths.local_dir, L"sessions.txt").s);
    DeleteFileW(path_join(g_app.paths.local_dir, L"activity.tsv").s);
    RemoveDirectoryW(g_app.paths.local_dir.s);
    g_app.paths = keep_paths;
    g_app.config = keep_config;
}

// A java named as one game and then as another ends the first game's session instead of renaming it; a name found
// out later for the same game (a modpack's) is taken by the open session.
TEST(test_sessions_other_game)
{
    static Config keep;
    keep = g_app.config;
    Config &c = g_app.config;
    c.app_count = 1;
    c.apps[0] = {};
    str_set(c.apps[0].exe.s, "javaw.exe");
    c.apps[0].category = CAT_GAME;
    c.apps[0].session_mode = SESSION_ASK;
    c.session_min_length_min = 1;
    Sessions &ss = g_app.sessions;
    memset(&ss, 0, sizeof ss);
    ss.loaded = true;
    i64 t = 1000000000000ll;
    Session *s = session_new("javaw.exe", "Spiral Knights", t, t + 600000000ll);
    str_set(c.apps[0].desc.s, "Spiral Knights");
    sessions_game_renamed("javaw.exe", true); // the same name: nothing to do
    T(s->state == SES_OPEN && !strcmp(s->name, "Spiral Knights"));
    str_set(c.apps[0].desc.s, "Puzzle Pirates");
    sessions_game_renamed("javaw.exe", true);
    T(s->state == SES_ASKING && !strcmp(s->name, "Spiral Knights"));
    sessions_observe(t + 660000000ll, "javaw.exe");
    i32 open = 0;
    for (const Session &o : ss.items)
        if (o.state == SES_OPEN) {
            open++;
            T(!strcmp(o.name, "Puzzle Pirates") && o.start_us == t + 660000000ll);
        }
    T(open == 1);
    memset(&ss, 0, sizeof ss);
    ss.loaded = true;
    s = session_new("javaw.exe", "javaw", t, t + 600000000ll);
    sessions_game_renamed("javaw.exe", false);
    T(s->state == SES_OPEN && !strcmp(s->name, "Puzzle Pirates"));
    // A java not yet told apart (no name, no description: Rekodr just started, Prism's Java check): the session
    // keeps the game's name and no "Javaw" session starts
    str_set(c.apps[0].desc.s, "");
    sessions_game_renamed("javaw.exe", true);
    sessions_game_renamed("javaw.exe", false);
    T(s->state == SES_OPEN && !strcmp(s->name, "Puzzle Pirates"));
    s->state = SES_ASKING;
    sessions_observe(t + 1200000000ll, "javaw.exe");
    open = 0;
    for (const Session &o : ss.items) open += o.state == SES_OPEN;
    T(open == 0);
    memset(&ss, 0, sizeof ss);
    // A new java process ends the open session, even inside the gap (FO killed, ATM10 started); the same one
    // extends it, and one carried over from the last run (no process known yet) takes the first one seen
    ss.loaded = true;
    str_set(c.apps[0].desc.s, "Fabulously Optimized");
    sessions_observe(t, "javaw.exe", 100);
    sessions_observe(t + 600000000ll, "javaw.exe", 100);
    Session *fo = 0;
    for (Session &o : ss.items)
        if (o.state == SES_OPEN) fo = &o;
    T(fo && fo->pid == 100 && fo->end_us == t + 600000000ll);
    str_set(c.apps[0].desc.s, "All the Mods 10");
    sessions_observe(t + 620000000ll, "javaw.exe", 200);
    open = 0;
    for (const Session &o : ss.items)
        if (o.state == SES_OPEN) {
            open++;
            T(o.pid == 200 && o.start_us == t + 620000000ll && !strcmp(o.name, "All the Mods 10"));
        }
    T(open == 1 && fo->state == SES_ASKING && !strcmp(fo->name, "Fabulously Optimized"));
    memset(&ss, 0, sizeof ss); // ss = {} would put a copy of every slot on the stack
    ss.loaded = true;
    s = session_new("javaw.exe", "All the Mods 10", t, t);
    sessions_observe(t + 1000000ll, "javaw.exe", 300);
    T(s->state == SES_OPEN && s->pid == 300 && s->end_us == t + 1000000ll);
    // Carried over a restart and the exe named another game (Rekodr restarted between two packs, inside the gap):
    // it ends where it was last seen before the restart. The window's "Minecraft" before the pack's name isn't it.
    memset(&ss, 0, sizeof ss);
    ss.loaded = true;
    s = session_new("javaw.exe", "All the Mods 10", t - 600000000ll, t);
    s->carried_us = t;
    sessions_observe(t + 1000000ll, "javaw.exe", 300);
    str_set(c.apps[0].desc.s, "Minecraft");
    sessions_game_renamed("javaw.exe", false);
    T(s->state == SES_OPEN && !strcmp(s->name, "All the Mods 10") && s->carried_us == t);
    str_set(c.apps[0].desc.s, "Fabulously Optimized");
    sessions_game_renamed("javaw.exe", false);
    T(s->state == SES_ASKING && s->end_us == t && !strcmp(s->name, "All the Mods 10"));
    sessions_observe(t + 2000000ll, "javaw.exe", 300);
    open = 0;
    for (const Session &o : ss.items)
        if (o.state == SES_OPEN) {
            open++;
            T(o.pid == 300 && !strcmp(o.name, "Fabulously Optimized") && !o.carried_us);
        }
    T(open == 1);
    // The same game named again: it carries on, and is renamed like any other from then on
    memset(&ss, 0, sizeof ss);
    ss.loaded = true;
    s = session_new("javaw.exe", "Fabulously Optimized", t - 600000000ll, t);
    s->carried_us = t;
    sessions_game_renamed("javaw.exe", false);
    T(s->state == SES_OPEN && !s->carried_us);
    str_set(c.apps[0].desc.s, "Fabulously Optimized 6");
    sessions_game_renamed("javaw.exe", false);
    T(s->state == SES_OPEN && !strcmp(s->name, "Fabulously Optimized 6"));
    memset(&ss, 0, sizeof ss);
    g_app.config = keep;
}

TEST(test_hotkeys)
{
    HotkeyKeys k;
    T(hotkey_parse("Alt+F7", &k) && k.mods == (MOD_NOREPEAT | MOD_ALT) && k.vk == VK_F7 && !k.pad);
    T(hotkey_parse("ctrl + shift + s", &k) && k.mods == (MOD_NOREPEAT | MOD_CONTROL | MOD_SHIFT) && k.vk == 'S');
    T(hotkey_parse("Win+Num5", &k) && k.vk == VK_NUMPAD5);
    T(hotkey_parse("F24", &k) && k.vk == VK_F24);
    T(!hotkey_parse("F25", &k));
    T(!hotkey_parse("Ctrl", &k));     // no key
    T(!hotkey_parse("Ctrl+A+B", &k)); // two keys
    T(!hotkey_parse("Alt+Nope", &k));
    T(!hotkey_parse("", &k));

    // Mouse buttons, with modifiers like a key
    T(hotkey_parse("Mouse4", &k) && k.vk == VK_XBUTTON1 && k.mods == MOD_NOREPEAT && hotkey_is_mouse(k));
    T(hotkey_parse("Ctrl+Mouse5", &k) && k.vk == VK_XBUTTON2 && k.mods == (MOD_NOREPEAT | MOD_CONTROL));
    T(hotkey_parse("MouseMiddle", &k) && k.vk == VK_MBUTTON);
    T(!hotkey_parse("Mouse4+A", &k));
    T(hotkey_parse("Alt+F7", &k) && !hotkey_is_mouse(k));

    // Controller buttons, alone or held together, never with keys
    T(hotkey_parse("PadA", &k) && k.pad == XINPUT_GAMEPAD_A && !k.vk && !hotkey_is_mouse(k));
    T(hotkey_parse("PadLB+PadRT", &k) && k.pad == (XINPUT_GAMEPAD_LEFT_SHOULDER | PAD_RT));
    T(!hotkey_parse("Ctrl+PadA", &k));
    T(!hotkey_parse("PadA+F7", &k));
    T(!hotkey_parse("PadZ", &k));
    char name[64];
    hotkey_pad_name(XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_BACK | PAD_LT, name, sizeof name);
    T(!strcmp(name, "PadA+PadLT+PadBack") && hotkey_parse(name, &k) &&
      k.pad == (XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_BACK | PAD_LT));

    // A controller hotkey fires once, when its last button goes down
    u32 lb = XINPUT_GAMEPAD_LEFT_SHOULDER, a = XINPUT_GAMEPAD_A, mask = lb | a;
    T(!hotkey_pad_fired(0, lb, mask));
    T(hotkey_pad_fired(lb, lb | a, mask));
    T(hotkey_pad_fired(0, lb | a | XINPUT_GAMEPAD_B, mask)); // other buttons held too
    T(!hotkey_pad_fired(lb | a, lb | a, mask));               // held: once
    T(!hotkey_pad_fired(lb | a, lb, mask));
    T(!hotkey_pad_fired(0, a, 0));

    // Tap or hold: let go first and it's a tap; still down at HOTKEY_HOLD_MS and it's a hold
    T(hotkey_hold_verdict(true, 0) == HOLD_WAIT);
    T(hotkey_hold_verdict(true, HOTKEY_HOLD_MS - 1) == HOLD_WAIT);
    T(hotkey_hold_verdict(false, 100) == HOLD_TAP);
    T(hotkey_hold_verdict(true, HOTKEY_HOLD_MS) == HOLD_HELD);
    T(hotkey_hold_verdict(false, HOTKEY_HOLD_MS + 500) == HOLD_TAP); // released before the check saw it held

    // The tray's Save clip: the first save hotkey's length, else 30 s
    static Config c;
    char action[64];
    wchar_t label[64];
    c.hotkey_count = 0;
    tray_save(c, action, sizeof action, label, COUNT(label));
    T(!strcmp(action, "save 30s") && !wcscmp(label, L"Save clip (30 s)"));
    c.hotkey_count = 2;
    str_set(c.hotkeys[0].action.s, "open");
    str_set(c.hotkeys[1].action.s, "save 2m");
    tray_save(c, action, sizeof action, label, COUNT(label));
    T(!strcmp(action, "save 2m") && !wcscmp(label, L"Save clip (2 min)"));
    // The default hotkey isn't any other clip tool's
    config_defaults(&c, g_app.paths);
    T(c.hotkey_count == 1 && !strcmp(c.hotkeys[0].keys.s, "Alt+F6"));
    // A game's own hotkey works only in it and wins there over an every-game one on the same keys
    c.hotkey_count = 3;
    str_set(c.hotkeys[1].keys.s, "alt+f6");
    str_set(c.hotkeys[1].game.s, "game.exe");
    str_set(c.hotkeys[2].keys.s, "Alt+F8");
    str_set(c.hotkeys[2].game.s, "other.exe");
    T(hotkey_active(c, 0, "") && hotkey_active(c, 0, "notepad.exe") && !hotkey_active(c, 0, "game.exe"));
    T(hotkey_active(c, 1, "game.exe") && !hotkey_active(c, 1, "") && !hotkey_active(c, 1, "other.exe"));
    T(hotkey_active(c, 2, "other.exe") && !hotkey_active(c, 2, "game.exe"));
    T(hotkey_active(c, 0, "other.exe")); // other.exe's own is on different keys
    // A game's own Mic choice wins over the default while it's played
    c.mic = true;
    c.app_count = 1;
    str_set(c.apps[0].exe.s, "game.exe");
    c.apps[0].mic = -1;
    T(!mic_for(c, "game.exe") && mic_for(c, "") && mic_for(c, "other.exe"));
    c.apps[0].mic = 0;
    T(mic_for(c, "game.exe"));
    c.mic = false;
    c.apps[0].mic = 1;
    T(mic_for(c, "game.exe") && !mic_for(c, ""));
}

// What's new: versions compare as numbers, and the notes after a version are its newer ones only
TEST(test_news)
{
    T(version_cmp("0.2.0", "0.2.0") == 0 && version_cmp("0.2", "0.2.0") == 0);
    T(version_cmp("0.10.0", "0.9.9") > 0 && version_cmp("0.2.0", "0.2.1") < 0 && version_cmp("1.0", "0.99.99") > 0);
    static const char notes[] = "About the file\r\n\r\n# 0.3.0\r\nThree a  \r\n\r\nThree b\r\n#0.2.1\nTwo\n# 0.1.0\nOne";
    NewsLine l[8];
    i32 n = news_parse(notes, (i32)strlen(notes), "", l, 8);
    T(n == 4 && !strcmp(l[0].ver, "0.3.0") && l[0].len == 7 && !memcmp(l[0].text, "Three a", 7));
    T(!strcmp(l[2].ver, "0.2.1") && l[2].len == 3 && !strcmp(l[3].ver, "0.1.0") && l[3].len == 3);
    n = news_parse(notes, (i32)strlen(notes), "0.2.0", l, 8);
    T(n == 3 && !strcmp(l[2].ver, "0.2.1"));
    T(news_parse(notes, (i32)strlen(notes), "0.3.0", l, 8) == 0);
    T(news_parse(notes, (i32)strlen(notes), "", l, 2) == 2);
}

// Not packaged (tests.exe is a plain exe): the startup task can't be asked, and that is told without a wait
TEST(test_package)
{
    T(!app_packaged());
    u64 t0 = GetTickCount64();
    T(pkg_startup() == PKG_STARTUP_UNKNOWN && GetTickCount64() - t0 < 9000);
}

// The quality warning: what's too much for the encoder, the monitor or the disk, and what keeps up
// The picture watch: a first sample is no change, a repeated one neither, a new one is
TEST(test_screen_watch)
{
    ScreenWatch w = {};
    screen_watch_push(&w, 5, 1000);
    screen_watch_push(&w, 5, 2000);
    T(w.changes == 0 && w.change_tick == 0);
    screen_watch_push(&w, 7, 3000);
    screen_watch_push(&w, 7, 4000);
    screen_watch_push(&w, 5, 5000);
    T(w.changes == 2 && w.change_tick == 5000);
    // A second with new frames: the next look is a first sample again, whatever the picture did meanwhile
    T(screen_watch_new_frames(&w, 1, 5500));
    screen_watch_push(&w, 9, 6000);
    T(w.changes == 2 && w.change_tick == 5000);
    screen_watch_push(&w, 4, 7000);
    T(w.changes == 3 && w.change_tick == 7000);
    // A frame from the capture after a still stretch: while the repeats before it are encoded, only repeats are
    // written, and the picture already shows the frame. The frame counts as it comes, so that look starts afresh.
    ScreenWatch v = {};
    T(!screen_watch_new_frames(&v, 0, 1000));
    screen_watch_push(&v, 1, 1000);
    T(!screen_watch_new_frames(&v, 0, 2000));
    screen_watch_push(&v, 1, 2000);
    T(screen_watch_new_frames(&v, 1, 3000));  // the frame came; its gap is still being filled
    T(!screen_watch_new_frames(&v, 1, 4000)); // still filling: no frame since, and a look is taken
    screen_watch_push(&v, 2, 4000);           // the picture with that frame: the first look after it
    T(v.changes == 0 && v.change_tick == 0);
    T(!screen_watch_new_frames(&v, 1, 5000));
    screen_watch_push(&v, 3, 5000);           // a change with no frame from the capture: one it missed
    T(v.changes == 1 && v.change_tick == 5000);
    // A look begun before a frame came and handed over after it shows the picture before the frame: it's left out,
    // and the look after it starts afresh rather than see the frame's change as a missed one
    ScreenWatch u = {};
    T(!screen_watch_new_frames(&u, 0, 1000));
    screen_watch_push(&u, 1, 1000);
    T(screen_watch_new_frames(&u, 1, 2000));  // the frame, between the look at 1900 and the next second
    T(!screen_watch_new_frames(&u, 1, 3000));
    screen_watch_push(&u, 1, 1900);           // that look: the old picture
    T(!u.have);
    T(!screen_watch_new_frames(&u, 1, 4000));
    screen_watch_push(&u, 2, 3000);           // the new picture
    T(!screen_watch_new_frames(&u, 1, 5000));
    screen_watch_push(&u, 2, 4000);
    T(u.changes == 0 && u.change_tick == 0);
}

TEST(test_quality)
{
    Config c = {};
    str_set(c.codec.s, "h264");
    str_set(c.preset.s, "p4");
    c.height = 1080;
    c.fps = 60;
    c.bitrate_mbps = 50;
    c.desktop_bitrate_mbps = 10;
    QualityHw hw = {1440, 144, 16, VENDOR_NVENC, false};
    QualityWarn w;
    quality_check(c, hw, &w);
    for (i32 i = 0; i < Q_COUNT; i++) T(!w.why[i][0]); // a usual setup on a GPU: nothing
    // A 4K monitor at 120 on the GPU: too much; 1440p keeps up at 120, 60 fps at 4K
    c.height = 0;
    c.fps = 120;
    hw.mon_h = 2160;
    quality_check(c, hw, &w);
    T(strstr(w.why[Q_RES], "1440p keeps up") && strstr(w.why[Q_FPS], "60 fps keeps up") && !w.why[Q_ENCODER][0]);
    // Above the monitor's refresh: said once, and checked at the refresh
    c.height = 1080;
    c.fps = 240;
    quality_check(c, hw, &w);
    T(strstr(w.why[Q_FPS], "144 Hz") && !w.why[Q_RES][0]);
    // The CPU with 6 threads at 1080p60: names the CPU and the encoder row
    c.fps = 60;
    hw.vendor = VENDOR_CPU;
    hw.threads = 6;
    quality_check(c, hw, &w);
    T(strstr(w.why[Q_RES], "the CPU") && strstr(w.why[Q_RES], "720p keeps up") && w.why[Q_ENCODER][0]);
    // A slow preset at 4K60 on the GPU: the preset is named
    hw = {2160, 60, 16, VENDOR_NVENC, false};
    c.height = 0;
    str_set(c.preset.s, "p7");
    quality_check(c, hw, &w);
    T(strstr(w.why[Q_PRESET], "P5") && w.why[Q_RES][0]);
    // A hard disk: only the bitrate over its limit
    str_set(c.preset.s, "p4");
    c.bitrate_mbps = 200;
    hw.hdd = true;
    quality_check(c, hw, &w);
    T(w.why[Q_BITRATE][0] && !w.why[Q_DESKTOP_BITRATE][0] && !w.why[Q_RES][0]);
    // Unknown encoder: no pixel-rate guess
    hw = {2160, 240, 2, -1, false, -1};
    c.fps = 240;
    quality_check(c, hw, &w);
    T(!w.why[Q_RES][0] && !w.why[Q_FPS][0]);

    // Measured: under a minute of play says nothing; then lag or drops, whichever lost more, from the last 10 min
    g_pace_count = g_pace_next = 0;
    u64 t = 100000000;
    quality_pace(t, "10000|9900|594|0");
    T(quality_lost(t) == -1);
    for (i32 i = 1; i < 6; i++) quality_pace(t + i * 10000, "10000|9900|594|0");
    T(quality_lost(t + 50000) == 1);
    quality_pace(t + 60000, "10000|10000|500|100"); // 100 dropped: 2.4% of all frames, more than the lag
    T(quality_lost(t + 60000) == 2);
    T(quality_lost(t + 60000 + QUALITY_SPAN_MS) == -1); // all older than 10 min
    quality_pace(t, "bad");
    T(g_pace_count == 7);
    for (i32 i = 0; i < 100; i++) quality_pace(t + i * 10000, "10000|9000|540|0"); // the ring keeps the newest
    T(g_pace_count == COUNT(g_pace) && quality_lost(t + 990000) == 10);
    hw.lost_pct = 10;
    c.fps = 60;
    quality_check(c, hw, &w);
    T(!strcmp(w.why[Q_FPS], "Lost 10% of frames in the last 10 min of play"));
    hw.lost_pct = 2;
    quality_check(c, hw, &w);
    T(!w.why[Q_FPS][0]);
    g_pace_count = g_pace_next = 0;
}

// Each mic track gets its device's sound before the Mix takes it; "<track> (raw)" is that mic as recorded, on its
// own, in no Mix, and left out of the editor's tracks. Only the main mic is in the Mix; the others are
// extra ones (kind e), on their own like the raw ones.
TEST(test_mic_tracks)
{
    static AudioStreamInfo st[3];
    static AudioSeg segs[3];
    st[0] = {}, st[1] = {}, st[2] = {};
    st[0].mic = true, str_set(st[0].exe, "mic"), str_set(st[0].device, "{dev}.{default}");
    str_set(st[1].exe, "game.exe");
    for (i32 i = 0; i < 3; i++) st[i].first_seg = i, st[i].seg_count = 1, segs[i] = {}, segs[i].end_us = 10000000;
    SaveWork *w = &g_save_work;
    w->buf = {};
    w->buf.streams = st, w->buf.stream_count = 2; // the Mic and the game
    w->buf.audio_segs = segs, w->buf.audio_seg_count = 3;
    w->cfg = {};
    w->cfg.voice_mono = true;
    w->req = {};
    w->req.audio = CLIP_AUDIO_DEFAULT;
    w->stream_count = 2;
    for (i32 i = 0; i < 3; i++) w->streams[i] = i, w->stream_segs[i][0] = 0, w->stream_segs[i][1] = 1;
    w->pieces[0] = {0, 10000000, 0};
    w->piece_count = 1;
    w->game_count = 0;

    // A mic nobody has set is cleaned
    w->cfg.mic_raw = true;
    make_tracks(w);
    T(w->track_count == 3 && !strcmp(w->tracks[1].title, "Mic (raw)") && w->tracks[1].raw && w->tracks[1].mono);
    T(!strcmp(w->tracks[0].device, "{dev}.{default}"));
    T(w->stream_track[0] == 0 && w->stream_track[1] == 2);
    make_graph(w, 10000000, false);
    T(strstr(w->graph, "[u0]asplit=2[v0][r0];\n[v0]highpass=f=80,") != 0 && strstr(w->graph, "[dfin0];[dfout0]") != 0);
    T(strstr(w->graph, "[r0]pan=mono|c0=0.5*c0+0.5*c1[o1]") != 0);
    T(strstr(w->graph, "[m0][m2]amix=inputs=2:") != 0 && strstr(w->graph, "[m1]") == 0);
    make_graph(w, 10000000, true); // a preview: the Mix only, nothing left unused
    T(strstr(w->graph, "[r0]") == 0 && strstr(w->graph, "[u0]highpass") != 0 && strstr(w->graph, "[m0][m2]amix") != 0);

    w->cfg.mic_raw = false;
    make_tracks(w);
    T(w->track_count == 2 && w->stream_track[1] == 1);
    make_graph(w, 10000000, false);
    T(strstr(w->graph, "[u0]highpass=f=80,") != 0 && strstr(w->graph, "[r0]") == 0);

    // Its device's sound left plain: nothing done, no raw track
    w->cfg.mic_raw = true;
    w->cfg.mic_sound_count = 1;
    w->cfg.mic_sounds[0] = {};
    str_set(w->cfg.mic_sounds[0].id, "{DEV}.{DEFAULT}"); // ids match ignoring case
    make_tracks(w);
    T(w->track_count == 2);
    make_graph(w, 10000000, false);
    T(strstr(w->graph, "[dfin") == 0 && strstr(w->graph, "[u0]") == 0);

    // Another input with an EQ: its own track, processed, with its raw track after it, in no Mix while the default
    // input is the main mic
    st[2] = st[1];
    st[2].first_seg = 2;
    st[1] = {};
    st[1].mic = true, str_set(st[1].exe, "Line (RODE AI-1)"), str_set(st[1].path, "{dev}.{rode}");
    st[1].first_seg = 1, st[1].seg_count = 1;
    w->buf.stream_count = 3, w->stream_count = 3;
    w->cfg.mic_sound_count = 2;
    w->cfg.mic_sounds[1] = mic_sound_default("{dev}.{rode}");
    w->cfg.mic_sounds[1].clean = w->cfg.mic_sounds[1].steady = false;
    w->cfg.mic_sounds[1].bands[2] = 4;
    make_tracks(w);
    T(w->track_count == 4 && w->stream_track[1] == 1 && w->stream_track[2] == 3);
    T(!strcmp(w->tracks[1].title, "RODE AI-1") && !strcmp(w->tracks[2].title, "RODE AI-1 (raw)") &&
      track_kind_letter(w->tracks[1]) == 'e' && track_kind_letter(w->tracks[2]) == 'r' &&
      track_kind_letter(w->tracks[0]) == 'm' && track_kind_letter(w->tracks[3]) == 'a' &&
      w->tracks[2].raw && w->tracks[2].raw_of == 1 && w->tracks[1].extra && !w->tracks[0].extra);
    make_graph(w, 10000000, false);
    T(strstr(w->graph, "[u1]asplit=2[v1][r1];\n[v1]equalizer=f=1000:t=q:w=1:g=4.0[t1]") != 0);
    T(strstr(w->graph, "[r1]pan=mono") != 0 && strstr(w->graph, "[t1]pan=mono|c0=0.5*c0+0.5*c1[o1]") != 0);
    T(strstr(w->graph, "[m0][m3]amix=inputs=2:") != 0 && strstr(w->graph, "[m1]") == 0);
    make_graph(w, 10000000, true);
    T(strstr(w->graph, "[t1]anullsink") != 0 && strstr(w->graph, "[m0][m3]amix=inputs=2:") != 0);

    // The RODE as the main mic: the Mic is the extra one
    str_set(w->cfg.primary_mic, "{DEV}.{RODE}");
    make_tracks(w);
    T(!strcmp(w->tracks[0].title, "Mic") && w->tracks[0].extra && !strcmp(w->tracks[1].title, "RODE AI-1"));
    make_graph(w, 10000000, false);
    T(strstr(w->graph, "[m1][m3]amix=inputs=2:") != 0 && strstr(w->graph, "[m0]") == 0);

    // The main mic set isn't in the clip: the first mic heard is
    str_set(w->cfg.primary_mic, "{dev}.{gone}");
    make_tracks(w);
    T(!w->tracks[0].extra && w->tracks[1].extra);
    w->cfg.primary_mic[0] = 0;

    // No Mic heard: no Mic raw track
    w->cfg.mic_sound_count = 0;
    st[0].mic = false, str_set(st[0].exe, "app.exe");
    w->buf.stream_count = 1, w->stream_count = 1;
    make_tracks(w);
    T(w->track_count == 2 && !w->tracks[1].raw);
    make_graph(w, 10000000, false);
    T(strstr(w->graph, "[dfin") == 0);
    w->buf = {};

    static MediaInfo m;
    m = {};
    m.track_count = 5;
    str_set(m.tracks[0], "Mix"), str_set(m.tracks[1], "Mic"), str_set(m.tracks[2], "Mic (raw)");
    str_set(m.tracks[3], "Game"), str_set(m.tracks[4], "RODE AI-1 (raw)");
    str_set(m.kinds, "xmrgr");
    i32 tracks[MEDIA_MAX_TRACKS];
    T(ed_tracks(m, tracks, MEDIA_MAX_TRACKS) == 2 && tracks[0] == 1 && tracks[1] == 3);
    T(track_is_spare(m, 2) && track_is_spare(m, 4) && !track_is_spare(m, 1));
    str_set(m.tracks[4], "RODE AI-1"), m.kinds[4] = 'e';
    T(track_is_spare(m, 4) && ed_tracks(m, tracks, MEDIA_MAX_TRACKS) == 2);
    m.kinds[0] = 0; // a file that doesn't say: nothing is spare
    T(!track_is_spare(m, 4) && !track_is_spare(m, 2));

    // An edit's comment says the kinds of what it puts out
    char c[128];
    comment_with_kinds("rekodr; games=a.exe; kinds=xmrgr", "xmg", c, sizeof c);
    T(!strcmp(c, "rekodr; games=a.exe; kinds=xmg"));
    comment_with_kinds("rekodr; games=a.exe; kinds=xmrgr", "", c, sizeof c);
    T(!strcmp(c, "rekodr; games=a.exe"));
    comment_with_kinds("made elsewhere", "xm", c, sizeof c);
    T(!strcmp(c, "made elsewhere"));
}

// Clip audio: the Mix takes the kinds of track picked, the mics in it before or after their sound, and "Main track
// only" writes the Mix alone. Its words in the config file.
TEST(test_clip_audio)
{
    static AudioStreamInfo st[3];
    static AudioSeg segs[3];
    for (i32 i = 0; i < 3; i++) st[i] = {}, st[i].first_seg = i, st[i].seg_count = 1, segs[i] = {}, segs[i].end_us = 10000000;
    st[0].mic = true, str_set(st[0].exe, "mic"), str_set(st[0].device, "{dev}.{default}");
    str_set(st[1].exe, "app.exe");
    st[2].mic = true, str_set(st[2].exe, "Line (RODE AI-1)"), str_set(st[2].path, "{dev}.{rode}");
    SaveWork *w = &g_save_work;
    w->buf = {};
    w->buf.streams = st, w->buf.stream_count = 3;
    w->buf.audio_segs = segs, w->buf.audio_seg_count = 3;
    w->cfg = {};
    w->req = {};
    w->req.audio = CLIP_AUDIO_DEFAULT;
    w->stream_count = 3;
    for (i32 i = 0; i < 3; i++) w->streams[i] = i, w->stream_segs[i][0] = 0, w->stream_segs[i][1] = 1;
    w->pieces[0] = {0, 10000000, 0};
    w->piece_count = 1;
    w->game_count = 0;

    // The default: the app and the main mic, not the extra one. Tracks: Mic 0, RODE 1 (extra), app 2.
    make_tracks(w);
    T(w->track_count == 3 && w->tracks[0].in_mix && w->tracks[1].extra && !w->tracks[1].in_mix && w->tracks[2].in_mix);
    make_graph(w, 10000000, false);
    T(strstr(w->graph, "[m0][m2]amix=inputs=2:") != 0 && strstr(w->graph, "[m1]") == 0);

    // Extra mics too, without the app
    w->req.audio.mix = MIX_MIC | MIX_EXTRA_MICS;
    make_tracks(w);
    T(w->tracks[1].in_mix && !w->tracks[2].in_mix);
    make_graph(w, 10000000, false);
    T(strstr(w->graph, "[m0][m1]amix=inputs=2:") != 0 && strstr(w->graph, "[t2]anull[o2]") != 0);

    // The mic raw in the Mix: taken before its cleaning, which still makes its own track
    w->req.audio.mix = MIX_MIC | MIX_APPS;
    w->req.audio.mic_raw = true;
    make_tracks(w);
    make_graph(w, 10000000, false);
    T(strstr(w->graph, "[u0]asplit=2[v0][m0];\n[v0]highpass=f=80,") != 0);
    T(strstr(w->graph, "[t0]anull[o0]") != 0 && strstr(w->graph, "[m0][m2]amix=inputs=2:") != 0);
    // ... and beside its raw track (Mic 0, its raw 1, RODE 2, its raw 3, app 4)
    w->cfg.mic_raw = true;
    make_tracks(w);
    T(w->track_count == 5 && w->tracks[1].raw && !w->tracks[1].in_mix && !w->tracks[3].in_mix && w->tracks[4].in_mix);
    make_graph(w, 10000000, false);
    T(strstr(w->graph, "[u0]asplit=3[v0][r0][m0];\n") != 0 && strstr(w->graph, "[m0][m4]amix=inputs=2:") != 0);
    // Main track only: no track of its own, the cleaned mic goes nowhere
    make_graph(w, 10000000, true);
    T(strstr(w->graph, "[o") == 0 && strstr(w->graph, "[u0]asplit=2[v0][m0];\n") != 0 && strstr(w->graph, "[t0]anullsink") != 0);
    w->cfg.mic_raw = false;
    w->req.audio.mic_raw = false;

    // Nothing picked: a silent Mix, every track still its own
    w->req.audio.mix = 0;
    make_tracks(w);
    make_graph(w, 10000000, false);
    T(strstr(w->graph, "[mix]") != 0 && strstr(w->graph, "amix=") == 0 && strstr(w->graph, "[m") == strstr(w->graph, "[mix]"));
    T(strstr(w->graph, "[o0]") != 0 && strstr(w->graph, "[o2]") != 0);
    w->buf = {};

    char text[64];
    clip_mix_text(CLIP_AUDIO_DEFAULT.mix, text, sizeof text);
    T(!strcmp(text, "games chat apps mic"));
    clip_mix_text(0, text, sizeof text);
    T(!strcmp(text, "none") && clip_mix_parse("none") == 0);
    T(clip_mix_parse("games, mic extra_mics bogus") == (MIX_GAMES | MIX_MIC | MIX_EXTRA_MICS));
    clip_audio_text({MIX_MIC, true, true}, text, sizeof text);
    T(!strcmp(text, "Mic, raw mic, main track only"));
}

// A mic's sound as filters, its presets, and the curve the panel draws.
// Runs n stereo samples `in` (48 kHz float, interleaved) through graph text `spec` (from [in] to [out]) with its
// DeepFilterNet steps, in frames of 1000 samples. Returns the stereo samples that came out into `out` (up to cap),
// the first one's pts in *first.
static i32 test_df_graph(const char *spec, const f32 *in, i32 n, f32 *out, i32 cap, i64 *first)
{
    AVFilterGraph *g = avfilter_graph_alloc();
    AVFilterContext *src = 0, *sink = 0;
    MicDfSet set = {};
    AVFilterInOut *outs = avfilter_inout_alloc(), *ins = avfilter_inout_alloc();
    bool ok = g && outs && ins &&
              avfilter_graph_create_filter(&src, avfilter_get_by_name("abuffer"), "in",
                                           "time_base=1/48000:sample_rate=48000:sample_fmt=flt:channel_layout=stereo",
                                           0, g) >= 0 &&
              avfilter_graph_create_filter(&sink, avfilter_get_by_name("abuffersink"), "out", 0, 0, g) >= 0;
    if (ok) {
        outs->name = av_strdup("in"), outs->filter_ctx = src, outs->pad_idx = 0, outs->next = 0;
        ins->name = av_strdup("out"), ins->filter_ctx = sink, ins->pad_idx = 0, ins->next = 0;
        ok = avfilter_graph_parse_ptr(g, spec, &ins, &outs, 0) >= 0 && mic_df_link(g, ins, outs, &set) &&
             avfilter_graph_config(g, 0) >= 0;
    }
    avfilter_inout_free(&ins);
    avfilter_inout_free(&outs);
    i32 got = 0;
    *first = -1;
    AVFrame *f = av_frame_alloc();
    auto drain = [&](bool request) {
        while (av_buffersink_get_frame_flags(sink, f, request ? 0 : AV_BUFFERSINK_FLAG_NO_REQUEST) >= 0) {
            if (*first < 0) *first = f->pts;
            i32 k = f->nb_samples < cap - got ? f->nb_samples : cap - got;
            memcpy(out + got * 2, f->data[0], sizeof(f32) * 2 * k);
            got += k;
            av_frame_unref(f);
        }
    };
    for (i32 at = 0; ok && at < n; at += 1000) {
        AVFrame *x = av_frame_alloc();
        x->format = AV_SAMPLE_FMT_FLT, x->sample_rate = 48000, x->nb_samples = n - at < 1000 ? n - at : 1000;
        av_channel_layout_default(&x->ch_layout, 2);
        x->pts = at;
        av_frame_get_buffer(x, 0);
        memcpy(x->data[0], in + at * 2, sizeof(f32) * 2 * x->nb_samples);
        av_buffersrc_add_frame(src, x);
        av_frame_free(&x);
        mic_df_pump(&set, true);
        drain(true);
    }
    if (ok) {
        av_buffersrc_add_frame(src, 0);
        while (mic_df_pump(&set, true)) {}
        drain(true);
    }
    av_frame_free(&f);
    avfilter_graph_free(&g);
    mic_df_free(&set);
    return ok ? got : -1;
}

TEST(test_mic_df_step)
{
    static const char STEP[] = "pan=mono|c0=0.5*c0+0.5*c1[dfin0];[dfout0]pan=stereo|c0=c0|c1=c0";
    static const i32 N = 48000 + 123; // not a whole number of frames
    static f32 in[N * 2], out[(N + 4800) * 2];
    u32 seed = 7;
    for (i32 i = 0; i < N; i++) {
        seed = seed * 1664525 + 1013904223;
        in[i * 2] = in[i * 2 + 1] = ((i32)(seed >> 9) - (1 << 22)) / (f32)(1 << 22) * 0.5f;
    }
    i64 first;
    // Its delay is taken out: what comes out is the input, sample for sample, all of it and no more
    bool real = rdf_ready();
    auto keep = g_rdf;
    g_rdf.ok = true, g_rdf.create = test_df_create, g_rdf.frame = test_df_frame, g_rdf.delay = test_df_delay;
    g_rdf.process = test_df_process, g_rdf.free = test_df_free;
    i32 got = test_df_graph(STEP, in, N, out, N + 4800, &first);
    g_rdf = keep;
    T(got == N && first == 0);
    i32 same = 0;
    for (i32 i = 0; i < got * 2; i++) same += out[i] == in[i];
    T(same == N * 2);
    // Two steps in one graph, each its own
    got = test_df_graph("asplit=2[a][b];[a]pan=mono|c0=c0[dfin1];[dfout1]pan=stereo|c0=c0|c1=c0[x];"
                        "[b]pan=mono|c0=c0[dfin2];[dfout2]pan=stereo|c0=c0|c1=c0[y];[x][y]amix=inputs=2",
                        in, N, out, N + 4800, &first);
    T(got == N);
    // One end alone is refused
    T(test_df_graph("pan=mono|c0=c0[dfin0];anullsrc=r=48000:cl=stereo,atrim=duration=1", in, N, out, N + 4800,
                    &first) == -1);
    // The real one, from rekodr_df.dll beside the tests: white noise is taken down a long way, and all of it comes out
    T(real);
    if (real) {
        got = test_df_graph(STEP, in, N, out, N + 4800, &first);
        T(got == N && first == 0);
        f64 e_in = 0, e_out = 0;
        for (i32 i = N; i < N * 2; i++) e_in += in[i] * in[i], e_out += out[i] * out[i];
        T(e_out < e_in / 100); // over 20 dB down
    }
}

TEST(test_mic_chain)
{
    char chain[1024];
    MicSound s = mic_sound_default("x");
    mic_chain(s, chain, sizeof chain, 3);
    char want[1024], clean[512];
    snprintf(clean, sizeof clean, MIC_CLEAN, 3, 3);
    snprintf(want, sizeof want, "%s,%s,%s", clean, MIC_LEVEL, MIC_LIMIT);
    T(!strcmp(chain, want));
    T(strstr(chain, "[dfin3];[dfout3]") != 0);
    T(mic_preset_of(s) == 0 && !mic_sound_plain(s));
    // Steady with a gain and the compressor: the gain moves the level it holds, the limiter is last
    s.clean = false, s.gain_db = -3, s.comp = true;
    mic_chain(s, chain, sizeof chain);
    snprintf(want, sizeof want, "%s,volume=-3.0dB,%s,%s", MIC_LEVEL, MIC_COMPRESS, MIC_LIMIT);
    T(!strcmp(chain, want));
    s.gain_db = 0, s.comp = false;
    T(!mic_sound_plain(s));
    s.steady = false;
    T(mic_sound_plain(s));
    mic_chain(s, chain, sizeof chain);
    T(!strcmp(chain, "anull"));
    s.bands[0] = -6, s.bands[4] = 3.5f, s.gain_db = 2, s.comp = true;
    mic_chain(s, chain, sizeof chain);
    T(!strcmp(chain, "lowshelf=f=100:t=q:w=0.707:g=-6.0,highshelf=f=8000:t=q:w=0.707:g=3.5,volume=2.0dB,"
                     "acompressor=threshold=0.1:ratio=3:attack=10:release=150:makeup=1.5"));
    T(mic_preset_of(s) == -1);
    memcpy(s.bands, MIC_PRESETS[3].bands, sizeof s.bands);
    T(mic_preset_of(s) == 3);

    MicSound flat = mic_sound_default(0);
    T(fabsf(mic_curve_db(flat, 1000)) < 0.01f);
    MicSound peak = flat;
    peak.bands[2] = 6;
    T(fabsf(mic_curve_db(peak, 1000) - 6) < 0.05f && fabsf(mic_curve_db(peak, 20)) < 0.1f);
    MicSound shelf = flat;
    shelf.bands[0] = -9, shelf.gain_db = 1;
    T(fabsf(mic_curve_db(shelf, 20) - -8) < 0.3f && fabsf(mic_curve_db(shelf, 5000) - 1) < 0.1f);

    MicSound list[2] = {mic_sound_default("{a}"), mic_sound_default("{b}")};
    list[1].gain_db = 5;
    MicSound c = mic_sound_get(list, 2, "{c}");
    T(mic_sound_get(list, 2, "{B}").gain_db == 5 && c.clean && !c.comp && c.steady);
    i32 n = 2;
    T(mic_sound_edit(list, &n, 2, "{a}") == &list[0] && n == 2 && !mic_sound_edit(list, &n, 2, "{c}"));
}

// The EQ ffmpeg runs does what mic_curve_db() draws: generated tones through the chain, measured.
TEST(test_mic_eq_ffmpeg)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_mic_eq_ffmpeg", "no ffmpeg");
        return;
    }
    MicSound s = mic_sound_default(0);
    s.clean = s.steady = false;
    s.bands[0] = -8, s.bands[2] = 6, s.bands[3] = -3, s.bands[4] = 5, s.gain_db = 1.5f;
    char chain[512];
    mic_chain(s, chain, sizeof chain);
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    static const f32 tones[] = {60, 300, 1000, 3000, 12000};
    for (f32 hz : tones) {
        Path out = {};
        swprintf(out.s, MAX_PATH, L"%srekodr-test-eq-%u.f32", temp, GetCurrentProcessId());
        char src[96];
        snprintf(src, sizeof src, "sine=frequency=%g:sample_rate=48000:duration=1", hz);
        const char *gen[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-f", "lavfi", "-i", src,
                             "-af", chain, "-f", "f32le", "-ac", "1"};
        wchar_t args[2048] = {};
        arg_list(args, COUNT(args), gen, COUNT(gen));
        cmd_arg(args, COUNT(args), out.s);
        T(proc_run(ffmpeg.s, args, 60000, 0, 0) == 0);
        i64 len = 0;
        f32 *pcm = (f32 *)read_file(out.s, &len);
        i64 n = pcm ? len / 4 : 0, from = n / 4; // past the filters' start
        f64 sum = 0;
        for (i64 i = from; i < n; i++) sum += (f64)pcm[i] * pcm[i];
        free(pcm);
        DeleteFileW(out.s);
        f64 rms = n > from ? sqrt(sum / (f64)(n - from)) : 0;
        f64 got = rms > 0 ? 20 * log10(rms / (0.125 / sqrt(2.0))) : -999, want = mic_curve_db(s, hz); // sine is at 1/8
        if (fabs(got - want) > 0.5) printf("test_mic_eq_ffmpeg: %g Hz got %.2f dB, curve %.2f dB\n", hz, got, want);
        T(fabs(got - want) <= 0.5);
    }
}

// Steady: a quiet voice and a loud one, 23.5 dB apart, come out within 2.5 dB of each other, the loud one at about
// -18 dBFS RMS, with no peak over -1 dBFS. Tones stand in for them; the second half of each is measured, once the
// levelling has settled.
TEST(test_mic_steady_ffmpeg)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_mic_steady_ffmpeg", "no ffmpeg");
        return;
    }
    MicSound s = mic_sound_default(0);
    s.clean = false;
    char chain[512];
    mic_chain(s, chain, sizeof chain);
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    static const f32 amps[] = {0.06f, 0.9f}; // -27.5 and -4 dBFS RMS
    f64 got[2] = {};
    for (i32 k = 0; k < 2; k++) {
        f32 amp = amps[k];
        Path out = {};
        swprintf(out.s, MAX_PATH, L"%srekodr-test-steady-%u.f32", temp, GetCurrentProcessId());
        char src[128];
        snprintf(src, sizeof src, "sine=frequency=300:sample_rate=48000:duration=12,volume=%g", amp * 8); // sine at 1/8
        const char *gen[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-y", "-f", "lavfi", "-i", src,
                             "-af", chain, "-f", "f32le", "-ac", "1"};
        wchar_t args[2048] = {};
        arg_list(args, COUNT(args), gen, COUNT(gen));
        cmd_arg(args, COUNT(args), out.s);
        T(proc_run(ffmpeg.s, args, 60000, 0, 0) == 0);
        i64 len = 0;
        f32 *pcm = (f32 *)read_file(out.s, &len);
        i64 n = pcm ? len / 4 : 0, from = n / 2;
        f64 sum = 0, peak = 0;
        for (i64 i = from; i < n; i++) sum += (f64)pcm[i] * pcm[i], peak = fmax(peak, fabs(pcm[i]));
        free(pcm);
        DeleteFileW(out.s);
        f64 rms = n > from ? 20 * log10(sqrt(sum / (f64)(n - from)) + 1e-12) : -999;
        got[k] = rms;
        T(peak <= 0.9);
    }
    bool level = fabs(got[1] + 18) <= 1.5 && fabs(got[0] - got[1]) <= 2.5;
    if (!level) printf("test_mic_steady_ffmpeg: quiet %.2f, loud %.2f dBFS RMS out\n", got[0], got[1]);
    T(level);
}

// The Sound panel's Test on the made-up voice (a test never opens a mic): Before is written, After is Before through
// the sound, and a changed sound makes After again.
static f64 test_wav_rms(const Path &p)
{
    i64 len = 0;
    char *b = read_file(p.s, &len);
    f64 sum = 0;
    i64 n = 0;
    for (i64 at = 12; b && at + 8 <= len;) { // the chunks after "WAVE"
        u32 size;
        memcpy(&size, b + at + 4, 4);
        if (!memcmp(b + at, "data", 4)) {
            n = (i64)(size < len - at - 8 ? size : len - at - 8) / 2;
            const i16 *pcm = (const i16 *)(b + at + 8);
            for (i64 i = 0; i < n; i++) sum += (f64)pcm[i] * pcm[i];
            break;
        }
        at += 8 + size + (size & 1);
    }
    free(b);
    return n ? sqrt(sum / (f64)n) : 0;
}

TEST(test_mic_test)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_mic_test", "no ffmpeg");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-test-mic-%u", temp, GetCurrentProcessId());
    MicSound s = mic_sound_default(0);
    s.clean = s.steady = false, s.gain_db = 3;
    MicTest &t = g_mic_test;
    t.fast = true;
    auto wait = [&] {
        for (i32 i = 0; i < 600 && (t.state == MT_RECORDING || t.state == MT_RENDERING); i++) Sleep(50);
    };
    mic_test_start("", s, true, dir);
    wait();
    T(t.state == MT_READY && t.autoplay == 1 && t.progress == 1);
    t.autoplay = 0;
    f64 before = test_wav_rms(t.before), after = test_wav_rms(t.after);
    T(before > 1000 && fabs(20 * log10(after / before) - 3) < 0.3);

    s.gain_db = -6;
    mic_test_resound(s);
    wait();
    T(t.state == MT_READY && t.autoplay == 2);
    t.autoplay = 0;
    after = test_wav_rms(t.after);
    T(test_wav_rms(t.before) == before && fabs(20 * log10(after / before) + 6) < 0.3);

    Path b = t.before, a = t.after;
    mic_test_end();
    T(t.state == MT_IDLE && GetFileAttributesW(b.s) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(a.s) == INVALID_FILE_ATTRIBUTES);
    RemoveDirectoryW(dir.s);
    t.fast = false;
}

// With the colour strip the video row is as tall as the game row; with frames it's taller
TEST(test_tl_video_row_h)
{
    T(tl_video_row_h(true) == TL_GAME_ROW_H && tl_video_row_h(false) == 36);
}

// The video row's menu: Thumbnails or Colours, kept in the settings, so a restart shows the same
TEST(test_tl_video_style)
{
    static Paths paths;
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(paths.config_dir.s, MAX_PATH, L"%srekodr-tests-vs-%lu", temp, GetCurrentProcessId());
    paths.local_dir = paths.config_dir;
    paths.settings = path_join(paths.config_dir, L"settings.txt");
    CreateDirectoryW(paths.config_dir.s, 0);
    Paths keep = g_app.paths;
    bool was = g_app.config.timeline_colours;
    g_app.paths = paths;
    static Config back;
    g_app.config.timeline_colours = false;
    tl_video_style(true);
    T(g_app.config.timeline_colours && config_load(&back, paths) && back.timeline_colours);
    tl_video_style(false);
    T(!g_app.config.timeline_colours && config_load(&back, paths) && !back.timeline_colours);
    g_app.paths = keep;
    g_app.config.timeline_colours = was;
    DeleteFileW(paths.settings.s);
    RemoveDirectoryW(paths.config_dir.s);
}

// What is saved comes back the same.
TEST(test_settings_round_trip)
{
    static Paths paths;
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(paths.config_dir.s, MAX_PATH, L"%srekodr-tests-%lu", temp, GetCurrentProcessId());
    paths.local_dir = paths.config_dir;
    paths.settings = path_join(paths.config_dir, L"settings.txt");
    CreateDirectoryW(paths.config_dir.s, 0);

    static Config a, b;
    T(!config_load(&b, paths)); // no file yet
    config_defaults(&a, paths);
    a.bitrate_mbps = 42.5f;
    a.fps = 120;
    a.buffer_by_size = true;
    a.dev_log = true;
    a.clock_24h = false; // on by default
    str_set(a.clip_names, "{game} {hh}-{mm}");
    str_set(a.session_names, "{game} session {MM}-{DD}");
    a.timeline_live = false; // on by default
    a.timeline_colours = false; // on by default
    a.start_with_windows = false; // on by default
    a.setup_done = false;
    a.setup_page = 3; // a setup left on its fourth page
    a.scrub_copy = true; // off by default
    a.scrub_cache_mb = 1024;
    a.voice_mono = false;        // the default is on
    a.accent = 0x0a1b2c;         // a colour with leading zeros
    a.row_colour[ROW_TEXT] = 0x10c0a0; // one row colour changed, the rest as they were
    a.timeline_top = 0.4f;
    a.timeline_names = 220;
    a.play_volume = 0.35f;
    a.play_muted = true;
    a.editor_top = 0.6f;
    a.editor_lane = 60;
    a.editor_zoom_view = 1;
    a.record_mode = RECORD_GAMES;
    str_set(a.codec.s, "hevc");
    a.hotkey_count = 1;
    str_set(a.hotkeys[0].keys.s, "Alt+F7");
    str_set(a.hotkeys[0].action.s, "save 30s");
    a.app_count = 0;
    AppInfo *app = config_app(&a, "game.exe");
    str_set(app->name.s, "The Game");
    app->category = CAT_GAME;
    app->session_mode = SESSION_ALWAYS;
    app->rec.fps = 60;
    app->rec.window = -1;
    app->toast_clip = TOAST_CLIP_OFF;
    config_app(&a, "other.exe")->category = CAT_GAME; // same as all games
    a.toast_clip = TOAST_CLIP_SMALL;
    a.popup_corner = CORNER_TL;
    a.popup_monitor_game = 1;
    a.popup_corner_game = CORNER_BL;
    a.window_capture = true;
    str_set(app->path, "C:\\Games\\The Game\\game.exe");
    a.folder_count = 1;
    str_set(a.folders[0].path, "C:\\V\\*\\off");
    a.folders[0].category = CAT_IGNORED;
    a.input_count = 2;
    a.inputs[0] = {"{0.0.1.00000000}.{a}", "Line (RODE AI-1)", true, true};
    a.inputs[1] = {"{0.0.1.00000000}.{b}", "Off one", false, false}; // added and off: kept
    a.mic_sound_count = 1;
    a.mic_sounds[0] = mic_sound_default("{0.0.1.00000000}.{a}");
    a.mic_sounds[0].comp = true, a.mic_sounds[0].gain_db = -2.5f, a.mic_sounds[0].bands[1] = 3, a.mic_sounds[0].bands[4] = -12;
    a.mic_sounds[0].steady = false;

    str_set(a.link_uploaders, "mine"); // one uploader on
    a.rust_binds = (1u << RUST_BIND_DEATH) | (1u << RUST_BIND_SPACE);
    wcscpy_s(a.editors[0].s, L"D:\\VEGAS\\vegas220.exe");
    wcscpy_s(a.editors_added[0].s, L"C:\\Tools\\one.exe");
    wcscpy_s(a.editors_added[2].s, L"C:\\Tools\\two (x).exe");
    a.editors_xml = 1u << 2; // two takes the XML
    wcscpy_s(a.buffer_dir.s, L"C:\\buf");
    wcscpy_s(a.buffer_want.s, L"G:\\usb buffer"); // its drive missing: the setting is what's saved
    a.buffer_size_own = true;
    T(config_save(a, paths));
    T(config_load(&b, paths));
    T(!wcscmp(b.buffer_dir.s, L"G:\\usb buffer") && !b.buffer_want.s[0] && b.buffer_size_own);
    a.buffer_dir = b.buffer_dir, a.buffer_want = {};
    T(b.rust_binds == a.rust_binds);
    // Open with: a picked editor, and the added exes packed together in their order
    T(!wcscmp(b.editors[0].s, L"D:\\VEGAS\\vegas220.exe") && !b.editors[1].s[0]);
    T(!wcscmp(b.editors_added[0].s, L"C:\\Tools\\one.exe") && !wcscmp(b.editors_added[1].s, L"C:\\Tools\\two (x).exe") &&
      !b.editors_added[2].s[0]);
    T(b.editors_xml == 1u << 1); // two's mark moved with it
    T(!strcmp(b.link_uploaders, "mine"));
    {
        // An empty bucket name reads as the default
        static Config e;
        config_defaults(&e, paths);
        char empty[] = "";
        config_set(&e, "r2_bucket", empty);
        T(!strcmp(e.r2_bucket, "rekodr"));
        // The accent: six hex digits, taken as their hue; anything else keeps the default
        T(e.accent == ACCENT_DEFAULT && accent_lock(ACCENT_DEFAULT) == ACCENT_DEFAULT && accent_at_step(0) == ACCENT_DEFAULT);
        bool steady = true, same_light = true;
        f64 teal[3];
        rgb_oklab(ACCENT_DEFAULT, teal);
        for (i32 k = 0; k < ACCENT_HUES; k++) {
            u32 v = accent_at_step(k);
            f64 lab[3];
            rgb_oklab(v, lab);
            steady = steady && accent_lock(v) == v && accent_step(v) == k;
            same_light = same_light && fabs(lab[0] - teal[0]) < 0.01;
        }
        T(steady && same_light);
        T(accent_lock(0xff0000) == accent_lock(0x400000) && accent_lock(0x0000ff) != accent_lock(0xff0000));
        char acc[16];
        static const char *const bad[] = {"0", "+12345", "12345g", "1234567", " 12345", ""};
        for (const char *v : bad) {
            str_set(acc, v);
            config_set(&e, "accent", acc);
            T(e.accent == ACCENT_DEFAULT);
        }
        str_set(acc, "FFe066");
        config_set(&e, "accent", acc);
        T(e.accent == accent_lock(0xffe066) && e.accent != 0xffe066);
        // The Timeline's row colours: ROW_COLOURS hex colours are taken as they are; a line with a bad colour or
        // another count (the six of an older layout) is dropped
        bool rows_steady = true;
        for (i32 i = 0; i < ROW_COLOURS; i++) rows_steady = rows_steady && e.row_colour[i] == row_default(i);
        T(rows_steady);
        char rows[96];
        str_set(rows, "ff0000,zzzzzz,00ff00,000001,000002,000003,000004");
        config_set(&e, "row_colours", rows);
        T(e.row_colour[0] == row_default(0) && e.row_colour[2] == row_default(2));
        str_set(rows, "ff0000,111111,00ff00,000001,000002,000003");
        config_set(&e, "row_colours", rows);
        T(e.row_colour[0] == row_default(0) && e.row_colour[5] == row_default(5));
        str_set(rows, "ff0000,111111,00ff00,000001,000002,000003,000004,000005");
        config_set(&e, "row_colours", rows);
        T(e.row_colour[0] == row_default(0));
        str_set(rows, "ff0000,111111,00ff00,000001,000002,000003,000004");
        config_set(&e, "row_colours", rows);
        T(e.row_colour[0] == 0xff0000 && e.row_colour[2] == 0x00ff00 && e.row_colour[6] == 0x000004);
        for (i32 i = 0; i < ROW_COLOURS; i++) e.row_colour[i] = row_default(i);
        // Shades of a row are lighter or darker of its hue; the kinds of sound take their categories' colours
        static Config keep;
        keep = g_app.config;
        for (i32 i = 0; i < ROW_COLOURS; i++) g_app.config.row_colour[i] = row_default(i);
        f64 l0[3], l1[3], l2[3];
        rgb_oklab(row_shade(ROW_GAME, -1), l0), rgb_oklab(row_shade(ROW_GAME), l1);
        rgb_oklab(row_shade(ROW_GAME, 1), l2);
        T(l0[0] < l1[0] && l1[0] < l2[0] && fabs(rgb_hue(row_shade(ROW_GAME, 1)) - rgb_hue(row_default(ROW_GAME))) < 3);
        g_app.config.row_colour[ROW_DATA] = 0x808080; // a grey row's shades stay grey
        u32 g = row_shade(ROW_DATA, 2);
        i32 r = (g >> 16) & 255, gr = (g >> 8) & 255, bl = g & 255;
        T(g != 0x808080 && abs(r - gr) <= 2 && abs(gr - bl) <= 2 && abs(r - bl) <= 2);
        T(kind_rgb(KIND_MIC) == row_default(ROW_MIC) && kind_rgb(KIND_GAME) == row_default(ROW_GAME) &&
          kind_rgb(KIND_CHAT) == row_default(ROW_CHAT) && kind_rgb(KIND_APP) == row_default(ROW_APP));
        T(ROW_GROUND_ALPHA < ROW_BODY_ALPHA && ROW_BODY_ALPHA < ROW_WAVE_ALPHA); // ground, body, waveform
        g_app.config.row_colour[ROW_MIC] = 0x00a0ff; // a setting changed: its colour follows
        T(kind_rgb(KIND_MIC) == 0x00a0ff);
        g_app.config = keep;
    }
    T(b.accent == accent_lock(0x0a1b2c));
    T(b.row_colour[ROW_TEXT] == 0x10c0a0 && b.row_colour[ROW_GAME] == row_default(ROW_GAME));
    T(b.bitrate_mbps == 42.5f && b.fps == 120 && b.buffer_by_size && b.dev_log && !strcmp(b.codec.s, "hevc"));
    T(b.hotkey_count == 1 && !strcmp(b.hotkeys[0].keys.s, "Alt+F7") && !strcmp(b.hotkeys[0].action.s, "save 30s"));
    {
        // Every hotkey removed stays removed: the default one doesn't come back
        static Config none, back;
        none = a;
        none.hotkey_count = 0;
        T(config_save(none, paths) && config_load(&back, paths) && back.hotkey_count == 0);
        T(config_save(a, paths) && config_load(&back, paths) && back.hotkey_count == 1); // and one comes back as one
        T(!back.hotkeys[0].hold.s[0]);
        // A hold action comes back with its hotkey
        none = a;
        str_set(none.hotkeys[0].hold.s, "save 3m");
        T(config_save(none, paths) && config_load(&back, paths) && back.hotkey_count == 1 &&
          !strcmp(back.hotkeys[0].action.s, "save 30s") && !strcmp(back.hotkeys[0].hold.s, "save 3m"));
        // A hotkey for one game comes back for it, with or without a hold action, and so does a game's Mic
        str_set(none.hotkeys[0].game.s, "game.exe");
        T(config_save(none, paths) && config_load(&back, paths) && !strcmp(back.hotkeys[0].game.s, "game.exe") &&
          !strcmp(back.hotkeys[0].hold.s, "save 3m"));
        none.hotkeys[0].hold = {};
        none.apps[0].mic = -1;
        none.apps[1].mic = 1;
        T(config_save(none, paths) && config_load(&back, paths) && !strcmp(back.hotkeys[0].game.s, "game.exe") &&
          !back.hotkeys[0].hold.s[0] && !strcmp(back.hotkeys[0].action.s, "save 30s"));
        T(back.app_count == 2 && back.apps[0].mic == -1 && back.apps[1].mic == 1);
        // Other apps' folders: the ones saved come back in place of those found on the PC, and none stays none
        none = a;
        none.watch_count = 2;
        wcscpy_s(none.watch_dirs[0].s, L"D:\\Videos\\NVIDIA");
        wcscpy_s(none.watch_dirs[1].s, L"E:\\");
        T(config_save(none, paths) && config_load(&back, paths) && back.watch_count == 2 &&
          !wcscmp(back.watch_dirs[0].s, L"D:\\Videos\\NVIDIA") && !wcscmp(back.watch_dirs[1].s, L"E:\\"));
        none.watch_count = 0;
        T(config_save(none, paths) && config_load(&back, paths) && back.watch_count == 0);
        // Discord's folder comes back, and none stays none
        wcscpy_s(none.discord_dir.s, L"D:\\Discord clips");
        T(config_save(none, paths) && config_load(&back, paths) && !wcscmp(back.discord_dir.s, L"D:\\Discord clips"));
        none.discord_dir = {};
        T(config_save(none, paths) && config_load(&back, paths) && !back.discord_dir.s[0]);
        // The version whose notes were seen comes back
        str_set(none.seen_version, "0.3.1");
        T(config_save(none, paths) && config_load(&back, paths) && !strcmp(back.seen_version, "0.3.1"));
        T(config_save(a, paths));
    }
    T(b.app_count == 2 && b.toast_clip == TOAST_CLIP_SMALL);
    T(b.popup_corner == CORNER_TL && b.popup_monitor_game == 1 && b.popup_corner_game == CORNER_BL);
    for (i32 i = CORNER_BR; i <= CORNER_TL; i++) T(corner_parse(corner_name((PopupCorner)i)) == i);
    T(b.apps[0].toast_clip == TOAST_CLIP_OFF && b.apps[1].toast_clip == TOAST_CLIP_DEFAULT);
    if (b.app_count == 2) {
        const AppInfo &g = b.apps[0];
        T(!strcmp(g.exe.s, "game.exe") && !strcmp(g.name.s, "The Game") && g.category == CAT_GAME);
        T(g.session_mode == SESSION_ALWAYS && g.rec.fps == 60 && !strcmp(g.path, "C:\\Games\\The Game\\game.exe"));
        T(g.rec.window == -1 && b.window_capture);
        // capture window: a game's own setting wins over the default, and only a game has a window to record
        T(!window_capture_for(b, "game.exe", g.path));
        b.apps[0].rec.window = 0;
        T(window_capture_for(b, "game.exe", g.path));
        b.window_capture = false;
        T(!window_capture_for(b, "game.exe", g.path));
        b.apps[0].rec.window = 1;
        T(window_capture_for(b, "game.exe", g.path) && !window_capture_for(b, "notepad.exe", "C:\\Windows\\notepad.exe"));
        // a window is recorded through Windows Graphics Capture by its handle, fitted into a fixed size
        AsRealCopy real;
        static CapSpec spec;
        RecSettings rs = {};
        rs.fps = 60;
        rs.hmonitor = 7;
        str_set(rs.codec.s, "h264");
        capture_spec(&spec, VENDOR_CPU, rs, true);
        T(strstr(spec.graph, "gfxcapture=hmonitor=7:") && !strstr(spec.graph, "hwnd="));
        // a monitor that comes back with a new handle: only the handle changes
        char moved[sizeof spec.graph];
        memcpy(moved, spec.graph, sizeof moved);
        graph_set_monitor(moved, sizeof moved, 123456789);
        T(!strncmp(moved, "gfxcapture=hmonitor=123456789:", 30) && !strcmp(moved + 30, spec.graph + 22));
        rs.hwnd = 1234;
        rs.width = 2560;
        rs.height = 1440;
        capture_spec(&spec, VENDOR_CPU, rs, true);
        T(strstr(spec.graph, "gfxcapture=hwnd=1234:") && strstr(spec.graph, ":width=2560:height=1440:resize_mode=scale_aspect"));
    }
    T(b.clock_24h == a.clock_24h);
    T(!b.start_with_windows);
    T(!b.setup_done && b.setup_page == 3);
    { // once the setup is done, its page isn't kept
        static Config d, e;
        d = a;
        d.setup_done = true;
        T(config_save(d, paths) && config_load(&e, paths) && e.setup_done && e.setup_page == 0);
        T(config_save(a, paths));
    }
    T(!strcmp(b.clip_names, a.clip_names) && !strcmp(b.session_names, a.session_names));
    T(!b.timeline_live);
    T(!b.timeline_colours);
    T(b.scrub_copy);
    T(b.scrub_cache_mb == 1024);
    T(!b.voice_mono);
    T(b.timeline_top == 0.4f);
    T(b.timeline_names == 220);
    T(b.play_volume == 0.35f && b.play_muted);
    T(b.editor_top == 0.6f);
    T(b.editor_lane == 60);
    T(b.editor_zoom_view == 1);
    T(b.record_mode == RECORD_GAMES);
    T(b.input_count == 2 && !strcmp(b.inputs[0].id, "{0.0.1.00000000}.{a}") &&
      !strcmp(b.inputs[0].name, "Line (RODE AI-1)") && b.inputs[0].on && b.inputs[0].stereo);
    T(!strcmp(b.inputs[1].name, "Off one") && !b.inputs[1].on && !b.inputs[1].stereo);
    T(b.mic_sound_count == 1 && !memcmp(&a.mic_sounds[0], &b.mic_sounds[0], sizeof a.mic_sounds[0]));
    char short_name[64];
    input_short_name("Line (RODE AI-1)", short_name, sizeof short_name);
    T(!strcmp(short_name, "RODE AI-1"));
    input_short_name("Stereo Mix", short_name, sizeof short_name);
    T(!strcmp(short_name, "Stereo Mix"));
    T(b.folder_count == 1 && !strcmp(b.folders[0].path, "C:\\V\\*\\off") && b.folders[0].category == CAT_IGNORED);
    T(!wcscmp(a.save_dir.s, b.save_dir.s) && !wcscmp(a.buffer_dir.s, b.buffer_dir.s));

    DeleteFileW(paths.settings.s);
    RemoveDirectoryW(paths.config_dir.s);
}

// The editor's volume keys and eases: the curve, the volume at a time, and the edit file round trip.
// The editor's lanes: keys go in by time, and a selection stays on the same keys through inserts, erases and sorts.
// Share: the recommended rate, the bitrates for a size, and what one click does with a clip.
// Playable copies (render.cpp): where a rendered clip's files are, what the copies come to, when one is made or put
// back, and the swap into Clips and back on real files.
// The height a clip is kept at: a game's own, else the one for all; the edit that says it; the size it makes; and a
// clip saved from the buffer kept at its game's.
// Characters past Latin-1 and the icons reach the atlas once drawn, from the Windows fonts
TEST(test_fonts)
{
    ImGuiContext *ctx = ImGui::CreateContext();
    ui_load_fonts(1);
    T(g_font->FindGlyphNoFallback('A') && !g_font->FindGlyphNoFallback(0x0416));
    T(!ui_fonts_tick());
    // Cyrillic, Greek, Chinese, Japanese, Korean, Arabic, Thai, emoji, an icon, an unassigned code point
    const unsigned int cps[] = {0x0416, 0x03A9, 0x795E, 0x30D5, 0xD55C, 0x0639, 0x0E01, 0x1F3AE, 0xE768, 0x0378};
    for (unsigned int c : cps) g_font->FindGlyph((ImWchar)c);
    g_font_icon->FindGlyph(0xE768);
    T(ui_fonts_tick());
    ImFont *fonts[] = {g_font, g_font_bold, g_font_small, g_font_big, g_font_title};
    for (ImFont *f : fonts)
        for (i32 i = 0; i < COUNT(cps) - 1; i++) T(f->FindGlyphNoFallback((ImWchar)cps[i]));
    T(g_font_icon->FindGlyphNoFallback(0xE768) && g_font_icon->FindGlyphNoFallback(0xE000));
    T(!g_font->FindGlyphNoFallback(0x0378));
    g_font->FindGlyph(0x0378); // no font has it: asked once
    T(!ui_fonts_tick());
    // Lists of ranges stay sorted and joined
    ImVector<ImWchar> r;
    const ImWchar adds[] = {10, 12, 11, 20, 9, 19, 11};
    for (ImWchar c : adds) ui_ranges_add(r, c);
    T(r.Size == 5 && r[0] == 9 && r[1] == 12 && r[2] == 19 && r[3] == 20 && r[4] == 0);
    // A letter tile shows a whole character
    char l[8];
    ui_first_letter("overwatch", l);
    T(!strcmp(l, "O"));
    char mir[16], game[16];
    ImTextCharToUtf8(mir, 0x041C); // Mir, in Cyrillic
    ImTextCharToUtf8(mir + strlen(mir), 0x0438);
    ImTextCharToUtf8(mir + strlen(mir), 0x0440);
    ui_first_letter(mir, l);
    T(strlen(l) == 2 && !memcmp(l, mir, 2));
    ImTextCharToUtf8(game, 0x1F3AE); // an emoji
    strcat(game, "!");
    ui_first_letter(game, l);
    T(strlen(l) == 4 && !memcmp(l, game, 4));
    ui_first_letter("", l);
    T(!l[0]);
    // A game with no icon shows its initials
    {
        char ini[16];
        game_initials("GregTech New Horizons", ini);
        T(!strcmp(ini, "GN"));
        game_initials("overwatch", ini);
        T(!strcmp(ini, "O"));
        game_initials("  -the (last) of us", ini);
        T(!strcmp(ini, "TL"));
        char dashed[32] = "Doom ";
        ImTextCharToUtf8(dashed + strlen(dashed), 0x2013); // an en dash between words isn't one
        strcat(dashed, " Eternal");
        game_initials(dashed, ini);
        T(!strcmp(ini, "DE"));
        game_initials(mir, ini); // a word in Cyrillic: its whole first letter
        T(strlen(ini) == 2 && !memcmp(ini, mir, 2));
        game_initials("", ini);
        T(!ini[0]);
    }
    ImGui::DestroyContext(ctx);
}

TEST(test_save_height)
{
    static Config c;
    c = {};
    T(save_h_for(c, "") == 0 && save_h_for(c, 0) == 0);
    c.save_h = 720;
    AppInfo *same = config_app(&c, "same.exe"), *src = config_app(&c, "src.exe"), *low = config_app(&c, "low.exe");
    src->save_h = -1;
    low->save_h = 480;
    T(save_h_for(c, "same.exe") == 720 && save_h_for(c, "src.exe") == 0 && save_h_for(c, "low.exe") == 480);
    T(save_h_for(c, "unknown.exe") == 720 && same->save_h == 0);
    T(save_h_valid(1080) == 1080 && save_h_valid(480) == 480 && save_h_valid(900) == 0 && save_h_valid(-1) == 0);

    // The size made: the height kept, the shape too, any width unless capped
    i32 w, h;
    link_fit_size(2560, 1440, 720, &w, &h, 0);
    T(w == 1280 && h == 720);
    link_fit_size(3440, 1440, 1080, &w, &h, 0);
    T(w == 2580 && h == 1080);
    link_fit_size(3440, 1440, 1080, &w, &h);
    T(w == 1920 && h == 804);
    link_fit_size(1280, 720, 1080, &w, &h, 0);
    T(w == 0 && h == 0); // fits already

    // An edit with only a height: something to render only for a taller clip
    static EditRecord e;
    e = {};
    e.height = 720;
    T(!edit_is_default(e));
    MediaInfo tall = {}, same_h = {};
    tall.height = 1080;
    same_h.height = 720;
    T(edit_shrinks(e, tall) && edit_makes_copy(e, tall));
    T(!edit_shrinks(e, same_h) && !edit_makes_copy(e, same_h));
    e.fade_in = 1;
    T(edit_makes_copy(e, same_h)); // the fade is still an edit
    e = {};
    T(!edit_makes_copy(e, tall));

    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path file = {};
    swprintf(file.s, MAX_PATH, L"%srekodr-test-h-%u.rkdr", temp, GetCurrentProcessId());
    e.height = 480;
    edit_write(file, e);
    static EditRecord r;
    edit_read(file, &r);
    T(r.height == 480);
    FILE *f = _wfopen(file.s, L"wb");
    if (f) { fputs("rkdr 1\nheight = 900\n", f); fclose(f); }
    edit_read(file, &r);
    T(r.height == 0); // not a height clips are kept at
    DeleteFileW(file.s);

    // A clip saved from the buffer: its edit says its game's height, the rest of an edit already there kept; one saved
    // from the timeline stays as recorded
    Path keep = g_app.config.save_dir;
    i32 keep_h = g_app.config.save_h;
    swprintf(g_app.config.save_dir.s, MAX_PATH, L"%srekodr-test-saveh-%u", temp, GetCurrentProcessId());
    Path data = save_data_dir(g_app.config.save_dir), edit = path_join(data, L"Clip 2.rkdr");
    static SaveJobView saved;
    saved = {};
    saved.kind = SAVE_CLIP;
    wide_to_utf8(path_join(path_join(g_app.config.save_dir, L"Clips"), L"Clip 2.mp4").s, saved.path, sizeof saved.path);
    g_app.config.save_h = 0;
    render_saved_clip(saved);
    T(!path_exists(edit.s)); // as recorded: no edit
    g_app.config.save_h = 720;
    static EditRecord had;
    had = {};
    had.fade_out = 2;
    SHCreateDirectoryExW(0, data.s, 0);
    edit_write(edit, had);
    saved.source = true; // the timeline's: kept as recorded whatever the save height
    render_saved_clip(saved);
    edit_read(edit, &r);
    T(r.height == 0 && r.fade_out == 2);
    saved.source = false;
    render_saved_clip(saved);
    edit_read(edit, &r);
    T(r.height == 720 && r.fade_out == 2);
    DeleteFileW(edit.s);
    RemoveDirectoryW(data.s);
    RemoveDirectoryW(g_app.config.save_dir.s);
    g_app.config.save_dir = keep;
    g_app.config.save_h = keep_h;
}

TEST(test_render)
{
    LibItem items[3] = {};
    items[0].rendered = true;
    items[0].render_size = 1000;
    items[1].render_size = 0;
    items[2].rendered = true; // its render not in Clips: nothing to free
    i64 bytes = -1;
    T(render_copies_in(items, 3, &bytes) == 1 && bytes == 1000);
    T(render_copies_in(items, 0, &bytes) == 0 && bytes == 0);

    T(render_need(true, false, true, false) == RENDER_MAKE);
    T(render_need(true, true, true, false) == RENDER_MAKE);   // the edit changed
    T(render_need(true, true, true, true) == RENDER_NOTHING);
    T(render_need(true, true, false, false) == RENDER_RESTORE); // reset to nothing
    T(render_need(false, true, true, true) == RENDER_RESTORE);  // rendering off
    T(render_need(false, false, true, false) == RENDER_NOTHING);
    T(render_need(true, false, false, false) == RENDER_NOTHING);

    T(render_settled(false, false, 0, 1));
    T(!render_settled(true, false, 0, RENDER_SETTLE_US * 10)); // the editor holds the original in Clips
    T(!render_settled(true, true, 0, RENDER_SETTLE_US - 1));
    T(render_settled(true, true, 0, RENDER_SETTLE_US));

    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path keep = g_app.config.save_dir;
    swprintf(g_app.config.save_dir.s, MAX_PATH, L"%srekodr-test-render-%u", temp, GetCurrentProcessId());
    Path root = g_app.config.save_dir;
    Path clips = path_join(path_join(root, L"Clips"), L"2026"), data = path_join(root, L"Data");
    Path source = path_join(clips, L"Source");
    LibItem it = {};
    str_set(it.name, "Clip 1");
    str_set(it.ext, ".mp4");
    it.year = 2026;
    it.kind = LIB_CLIPS;
    T(!wcscmp(lib_item_path(it).s, path_join(clips, L"Clip 1.mp4").s));
    T(!wcscmp(lib_playable_path(it).s, lib_item_path(it).s));
    T(!wcscmp(lib_render_note_path(it).s, path_join(data, L"Clip 1.render.txt").s));
    LibItem done = it;
    done.rendered = true;
    T(!wcscmp(lib_item_path(done).s, path_join(source, L"Clip 1.mp4").s));
    T(!wcscmp(lib_playable_path(done).s, path_join(clips, L"Clip 1.mp4").s));

    auto put = [](const Path &p, const char *text) {
        Path dir = p;
        *wcsrchr(dir.s, L'\\') = 0;
        SHCreateDirectoryExW(0, dir.s, 0);
        FILE *f = _wfopen(p.s, L"wb");
        if (f) { fputs(text, f); fclose(f); }
    };
    auto text = [](const Path &p, char *out, i32 cap) {
        out[0] = 0;
        FILE *f = _wfopen(p.s, L"rb");
        if (!f) return false;
        size_t n = fread(out, 1, cap - 1, f);
        out[n] = 0;
        fclose(f);
        return true;
    };
    char got[64];
    Path clip = path_join(clips, L"Clip 1.mp4"), orig = path_join(source, L"Clip 1.mp4");
    Path made = path_join(render_dir(), L"Clip 1.mp4");
    put(clip, "original");
    put(made, "render 1");
    T(render_swap(it, made));
    T(text(clip, got, sizeof got) && !strcmp(got, "render 1"));
    T(text(orig, got, sizeof got) && !strcmp(got, "original"));
    T(!path_exists(made.s));
    put(made, "render 2"); // the edit changed: the render is replaced, the original stays
    T(render_swap(done, made));
    T(text(clip, got, sizeof got) && !strcmp(got, "render 2"));
    T(text(orig, got, sizeof got) && !strcmp(got, "original"));
    put(made, "render 3");
    T(!render_swap(it, made)); // as if not rendered while an original is in Source: left alone
    T(text(orig, got, sizeof got) && !strcmp(got, "original"));
    DeleteFileW(made.s);

    RenderNote note = {123456789, 0xabcdef0123456789ull}, back;
    render_note_write(done, note);
    T(render_note_read(done, &back) && back.edit_mtime_us == note.edit_mtime_us && back.edit_hash == note.edit_hash);
    put(lib_edit_path(done), "edit");
    Path files[LIB_ITEM_FILES];
    T(lib_item_files(done, files) == 4 && !wcscmp(files[0].s, orig.s) && !wcscmp(files[1].s, clip.s));
    i64 mtime = 0;
    u64 h1 = 0, h2 = 0;
    T(render_edit_stamp(done, &mtime, &h1) && mtime > 0);
    put(lib_edit_path(done), "edit 2");
    T(render_edit_stamp(done, &mtime, &h2) && h1 != h2);

    T(render_restore(done));
    T(text(clip, got, sizeof got) && !strcmp(got, "original"));
    T(!path_exists(orig.s) && !path_exists(lib_render_note_path(done).s));
    T(render_restore(done)); // nothing left to put back
    T(lib_item_files(it, files) == 2); // the clip and its edit

    DeleteFileW(clip.s);
    DeleteFileW(lib_edit_path(it).s);
    RemoveDirectoryW(source.s);
    RemoveDirectoryW(clips.s);
    RemoveDirectoryW(render_dir().s);
    RemoveDirectoryW(data.s);
    RemoveDirectoryW(path_join(root, L"Clips").s);
    T(RemoveDirectoryW(root.s));
    g_app.config.save_dir = keep;
}

TEST(test_share)
{
    // Recommended video rates: the table's rows at 30 and 60 fps, along the pixel count between them
    Config &cf = g_app.config;
    Config saved_cf = cf;
    share_kbps_reset();
    T(share_kbps_is_default());
    T(share_reco_kbps(1920, 1080, 60) == 12000 && share_reco_kbps(1920, 1080, 30) == 8000);
    T(share_reco_kbps(1280, 720, 60) == 7500 && share_reco_kbps(3840, 2160, 60) == 53000);
    T(share_reco_kbps(640, 360, 60) == 1500 && share_reco_kbps(0, 0, 0) == 12000);
    f64 mid = share_reco_kbps(2240, 1260, 60); // between 1080p and 1440p
    T(mid > 12000 && mid < 24000);
    // Linear between 30 and 60 fps, the 30 fps column below, in proportion above 60, and below 360p and above 2160p
    T(share_reco_kbps(1920, 1080, 45) == 10000 && share_reco_kbps(1920, 1080, 24) == 8000);
    T(share_reco_kbps(1920, 1080, 120) == 24000 && share_reco_kbps(7680, 4320, 60) == 4 * 53000.0);
    T(share_reco_kbps(320, 180, 60) == 375);
    // The lowest a copy goes at 67%, and the table set and reset
    T(fabs(share_lowest_kbps(1920, 1080, 60, 67) - 8040) < 0.01);
    share_kbps_set(3, true, 20000);
    cf.share_kbps_custom = false; // Use recommended: the table's kept but not used
    T(share_reco_kbps(1920, 1080, 60) == 12000 && !share_kbps_is_default());
    cf.share_kbps_custom = true;
    T(share_reco_kbps(1920, 1080, 60) == 20000);
    share_kbps_set(3, true, 5);
    T(cf.share_kbps[3][1] == 100);
    share_kbps_set(9, true, 5000); // no such row
    share_kbps_reset();
    T(share_kbps_is_default() && share_floor(67) == 0.67 && share_floor(10) == 0.5 && share_floor(200) == 1);
    // 20 s of 1080p60 with sound: (12000 + 128) kbit/s
    T(share_reco_bytes(20, 1920, 1080, 60, true) == 30320000);
    T(share_reco_bytes(20, 1920, 1080, 60, false) == 30000000);
    // The Share size: 20 s of 1080p60 made 720p is judged at 720p; File picked is that size whatever the max
    MediaInfo m1080 = {};
    m1080.width = 1920, m1080.height = 1080, m1080.fps = 60, m1080.duration = 20, m1080.track_count = 1;
    EditRecord e720 = {};
    e720.height = 720;
    T(share_reco(m1080, 0) == 30320000 && share_reco(m1080, &e720) == share_reco_bytes(20, 1280, 720, 60, true));
    cf.share_max_mb = 20;
    cf.share_min_quality = 67;
    ShareAims fa = share_aims(false, L"", m1080, 0, 0, true);
    T(fa.aim == 30320000 && !fa.limit && !fa.squeezed);
    fa = share_aims(false, L"", m1080, 0);
    T(fa.squeezed && fa.limit == (i64)(20 * SHARE_MIB) && fa.aim == fa.limit);
    // A saved clip's Share at a lower Share size is decided at that size: squeezed at Source, as is at 480p
    T(share_clip_kind(m1080, 0, 0, SHARE_AS_IS) == SHARE_SQUEEZED);
    T(share_clip_kind(m1080, 0, 480, SHARE_AS_IS) == SHARE_AS_IS);
    T(share_clip_kind(m1080, "bucket", 480, SHARE_FILE) == SHARE_LINK);
    T(share_clip_kind(m1080, 0, 0, SHARE_FILE) == SHARE_FILE);
    // Too big even squeezed with no host for a link (the share hotkey in a game): the file anyway, over the max, and
    // a line that says so
    MediaInfo mlong = m1080;
    mlong.duration = 600;
    str_set(cf.link_uploaders, "");
    if (!r2_set_up()) {
        char over[64];
        T(share_clip_kind(mlong, 0, 0, SHARE_AS_IS) == SHARE_FILE);
        share_clip_over(mlong, 0, over, sizeof over);
        T(!strcmp(over, "Copied, over the 20 MB limit"));
        share_clip_over(m1080, 0, over, sizeof over);
        T(!over[0]);
    }
    cf = saved_cf;

    // Bitrates for 20 s squeezed to 20 MB: the top sound tier, the video the rest, under the ceiling
    const i64 mb = (i64)SHARE_MIB;
    ShareRate r;
    T(share_rate(20, true, 20 * mb, 20 * mb, 0, &r));
    T(r.audio_kbps == 128 && r.video_kbps > 7800 && r.video_kbps < 7900 && r.ceiling < 20 * mb && !r.capped);
    // Never more than the source has
    T(share_rate(20, true, 50 * mb, 0, 3000, &r) && r.capped && r.video_kbps == 3000 && !r.ceiling);
    // An hour into 1 MB: too few bits
    T(!share_rate(3600, true, mb, mb, 0, &r));
    // Little room: a smaller sound tier
    T(share_rate(60, true, 3 * mb, 3 * mb, 0, &r) && r.audio_kbps == 96);
    // A session's four tracks: each stream's sound comes out of the video's share, and all of it fits the ceiling
    ShareRate r1;
    T(share_rate(20, 1, 20 * mb, 20 * mb, 0, &r1) && share_rate(20, 4, 20 * mb, 20 * mb, 0, &r));
    T(r.audio_kbps == r1.audio_kbps && r.video_kbps == r1.video_kbps - 3 * r1.audio_kbps);
    T((r.video_kbps + 4.0 * r.audio_kbps) * 125 * 20 <= r.ceiling);

    // One click: a file as is under the max, squeezed to it when 67% of it fits, a link further over
    ShareHosts bucket = {true, ""}, none = {};
    ShareDecision d = share_decide_for(15 * mb, 20, 0.67, bucket);
    T(d.kind == SHARE_AS_IS && d.file_ok && !d.file_squeezed && d.file_bytes == 15 * mb && !strcmp(d.why, "15 MB, as is"));
    d = share_decide_for(25 * mb, 20, 0.67, bucket);
    T(d.kind == SHARE_SQUEEZED && d.file_ok && d.file_squeezed && d.file_bytes < 20 * mb);
    T(!strcmp(d.why, "25 MB squeezed to 20 MB"));
    d = share_decide_for(31 * mb, 20, 0.67, bucket);
    T(d.kind == SHARE_LINK && !d.file_ok && d.link_ok && d.host == HOST_R2 && d.link_bytes == 31 * mb);
    T(!strcmp(d.host_label, "your bucket"));
    d = share_decide_for(21 * mb, 20, 1.0, bucket); // never lower
    T(d.kind == SHARE_LINK);
    d = share_decide_for(5000000000, 20, 0.67, bucket); // the bucket takes it as is, however big
    T(d.link_ok && d.host == HOST_R2 && d.link_bytes == 5000000000);
    // No bucket: the first uploader as is; with none, the way to sign in
    d = share_decide_for(2000000000, 20, 0.67, none);
    T(!d.link_ok && !strcmp(d.link_why, SHARE_NO_BUCKET));
    ShareHosts up = {false, "MyUploader"};
    d = share_decide_for(2000000000, 20, 0.67, up);
    T(d.link_ok && d.host == HOST_CUSTOM && d.link_bytes == 2000000000 && !strcmp(d.host_label, "MyUploader"));
    // No host for a link and too big even squeezed: Share's ways out, never a sign-in. A file that fits, or a host
    // that takes the link, is no such case.
    T(share_decide_for(2000000000, 20, 0.67, none).too_big && !d.too_big);
    T(!share_decide_for(25 * mb, 20, 0.67, none).too_big && !share_decide_for(31 * mb, 20, 0.67, bucket).too_big);
    // Their numbers: the longest whole seconds whose file fits squeezed, and the tallest lower size that fits
    ShareTooBig tb = share_too_big_for(120, 2560, 1440, 60, true, 20, 0.67);
    T(tb.bytes == share_reco_bytes(120, 2560, 1440, 60, true) && tb.max_bytes == 20 * mb);
    T(tb.trim_s > 0 && tb.trim_s < 120 && share_reco_bytes(tb.trim_s, 2560, 1440, 60, true) * 0.67 <= 20 * mb);
    T(share_reco_bytes(tb.trim_s + 1, 2560, 1440, 60, true) * 0.67 > 20 * mb);
    tb = share_too_big_for(25, 2560, 1440, 60, true, 20, 0.67);
    i32 lower = 0;
    for (i32 sh : SAVE_HEIGHTS)
        if (!lower && share_reco_bytes(25, (i32)((i64)2560 * sh / 1440) & ~1, sh, 60, true) * 0.67 <= 20 * mb)
            lower = sh;
    T(lower && lower < 1440 && tb.lower_h == lower && tb.lower_bytes > 0 && tb.lower_bytes <= 20 * mb);
    T(!share_too_big_for(25, 640, 360, 60, true, 20, 0.67).lower_h); // nothing lower than the lowest
    // A bucket: the uploaders are left out by the rule even when on
    ShareHosts all = {true, "Up1,Up2", 3000000000};
    d = share_decide_for(1200000000, 20, 0.67, all);
    T(d.host == HOST_R2);
    // The hosts to pick from: each that's on, with whether a clip fits
    ShareHostChoice ch[8];
    T(share_hosts_for(250000000, all, ch, 8) == 3);
    T(!strcmp(ch[0].name, "bucket") && ch[0].host == HOST_R2 && ch[0].fits && ch[0].bytes == 250000000);
    T(!strcmp(ch[1].name, "Up1") && !strcmp(ch[2].name, "Up2") && ch[2].host == HOST_CUSTOM);
    T(share_hosts_for(4000000000, all, ch, 8) == 3);
    T(!ch[0].fits && starts_with(ch[0].why, "Bigger than your bucket's") && !ch[0].bytes);
    T(ch[1].fits && ch[1].bytes == 4000000000);
    T(share_hosts_for(mb, none, ch, 8) == 0 && share_hosts_for(mb, all, ch, 2) == 2);
    // A picked host: there when it fits, or no link with why
    d = share_decide_on(250000000, 20, 0.67, all, "r2");
    T(d.link_ok && d.host == HOST_R2 && !strcmp(d.host_label, "your bucket"));
    d = share_decide_on(250000000, 20, 0.67, all, "up2");
    T(d.link_ok && d.host == HOST_CUSTOM && !strcmp(d.host_label, "Up2"));
    d = share_decide_on(4000000000, 20, 0.67, all, "bucket");
    T(!d.link_ok && starts_with(d.link_why, "Bigger than your bucket's"));
    d = share_decide_on(mb, 20, 0.67, up, "bucket");
    T(!d.link_ok && !strcmp(d.link_why, SHARE_NO_BUCKET));
    d = share_decide_on(mb, 20, 0.67, up, "other");
    T(!d.link_ok && !strcmp(d.link_why, "other isn't switched on in Options"));
    // Sizes in the menu: whole MB from 10, one decimal under, GB from 1000
    char t[24];
    share_size_text(5 * mb + mb / 2, t, sizeof t);
    T(!strcmp(t, "5.5 MB"));
    share_size_text(2000 * mb, t, sizeof t);
    T(!strcmp(t, "2 GB"));
    share_size_label(1024, t, sizeof t); // Options' largest Max file size and Card video size chips
    T(!strcmp(t, "1 GB"));
}

// Card video size: the social copy's budget is 8 MB to 1 GB, 200 MB by default.
TEST(test_social_copy_size)
{
    static Config keep, c;
    keep = g_app.config;
    config_defaults(&c, g_app.paths);
    T(c.social_copy_mb == 200);
    g_app.config.social_copy_mb = 200;
    T(r2_social_bytes() == 200000000);
    g_app.config.social_copy_mb = 1024;
    T(r2_social_bytes() == 1024000000);
    g_app.config.social_copy_mb = 5000;
    T(r2_social_bytes() == 1024000000);
    g_app.config.social_copy_mb = 1;
    T(r2_social_bytes() == 8000000);
    g_app.config = keep;
}

// The editor's lanes: a track's kind as its file says, and waveforms read only where a chunk is measured.
TEST(test_wave_chunks)
{
    MediaInfo k = {};
    k.track_count = 5;
    str_set(k.kinds, "xmcga");
    T(ed_track_kind(k, 2) == KIND_CHAT && ed_track_kind(k, 3) == KIND_GAME);
    T(ed_track_kind(k, 1) == KIND_MIC && ed_track_kind(k, 4) == KIND_APP && ed_track_kind(k, 0) == KIND_MIX);
    T(ed_track_kind(k, EDIT_MASTER) == KIND_MIX && ed_track_kind(k, 9) == KIND_APP);

    // 25 s of one track: three chunks (10, 10 and 5 s), the middle one measured, loud at 15 s.
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path file = {};
    swprintf(file.s, MAX_PATH, L"%srekodr-tests-%lu.wave", temp, GetCurrentProcessId());
    DeleteFileW(file.s);
    WaveData *w = wave_new(file, 25, 1, 1, 0);
    T(w && wave_clear(w));
    if (!w) return;
    i32 lane = 0;
    wave_lanes(w, &lane, 1);
    T(w->chunks == 3 && w->fine == WAVE_DISK_LEVELS && !w->lvl[0][0] && w->lvl[0][WAVE_DISK_LEVELS]);
    static u8 fine[WAVE_FINE_BYTES];
    memset(fine, 0, sizeof fine);
    fine[5000] = 255;
    f32 pk;
    T(!wave_peak(w, 0, 14, 16, &pk));
    wave_chunk_done(w, 1, fine);
    T(wave_peak(w, 0, 14.9, 15.1, &pk) && pk > 0.99f);       // a coarse level, in memory
    T(wave_peak(w, 0, 14.9995, 15.0015, &pk) && pk > 0.99f); // a fine one, read back from the file
    T(wave_peak(w, 0, 14.990, 14.995, &pk) && pk == 0);
    T(wave_peak(w, 0, 0, 25, &pk) && pk > 0.99f);
    T(!wave_peak(w, 0, 1, 9, &pk)); // chunk 0 isn't measured
    T(wave_peak(w, 0, 11, 12, &pk) && pk == 0);
    T(w->known_count == 1);

    // Claiming: the view's chunks first, then outwards, never one already taken.
    for (i32 k = 0; k < 3; k++) w->known[k] = WAVE_UNKNOWN;
    w->view_from = 21;
    w->view_to = 24;
    i32 first, end;
    T(wave_claim(w, &first, &end) && first == 2 && end == 3);
    T(wave_claim(w, &first, &end) && first == 1 && end == 2);
    T(wave_claim(w, &first, &end) && first == 0 && end == 1);
    T(!wave_claim(w, &first, &end));

    // Measured in any order: a coarse value across a chunk's edge (9.984 to 10.016 s) keeps the louder side when
    // the quiet one comes after.
    for (i32 k = 0; k < 3; k++) w->known[k] = WAVE_UNKNOWN;
    w->known_count = 0;
    fine[0] = 200;
    wave_chunk_done(w, 1, fine);
    memset(fine, 0, sizeof fine);
    wave_chunk_done(w, 0, fine);
    wave_chunk_done(w, 2, 0);
    T(wave_peak(w, 0, 9.984, 10.030, &pk) && pk > 0.6f && pk < 0.99f);

    // Half made, it isn't read. Finished, it's read back by another opener: the coarse levels from the file into
    // memory, the fine ones as they're needed. A file of another length isn't read.
    WaveData *r = wave_new(file, 25, 1, 1, 0);
    T(r && !wave_load(r));
    wave_release(r);
    wave_finish(w);
    r = wave_new(file, 25, 1, 1, 0);
    T(r);
    if (r) {
        wave_lanes(r, &lane, 1);
        T(wave_load(r) && r->known_count == 3);
        T(wave_peak(r, 0, 14.9995, 15.0015, &pk) && pk > 0.99f);
        T(wave_peak(r, 0, 0, 25, &pk) && pk > 0.99f);
        T(wave_peak(r, 0, 9.984, 10.030, &pk) && pk > 0.6f);
        wave_release(r);
    }
    r = wave_new(file, 24, 1, 1, 0);
    T(r && !wave_load(r));
    wave_release(r);
    FILE *f = _wfopen(file.s, L"rb");
    WaveHead h = {};
    T(f && fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, "RKWV", 4) && h.ms == 1 && h.tracks == 1 &&
      h.values == 25000);
    if (f) fclose(f);
    f = _wfopen(file.s, L"rb"); // shared: the waveform still holds it for writing
    T(f && _fseeki64(f, 0, SEEK_END) == 0 &&
      _ftelli64(f) == (i64)sizeof h + w->track_bytes);
    if (f) fclose(f);
    wave_release(w);
    DeleteFileW(file.s);

    // A file made at 5 ms is read at 5 ms whatever the setting, and measured again at the setting
    Path f5 = {};
    swprintf(f5.s, MAX_PATH, L"%srekodr-tests-%lu-5.wave", temp, GetCurrentProcessId());
    WaveData *m5 = wave_new(f5, 25, 1, 5, 0);
    T(m5 && m5->ms == 5 && m5->slices == 5000 && m5->chunks == 1 && wave_clear(m5));
    if (m5) {
        memset(fine, 0, sizeof fine);
        fine[3000] = 255; // 15 s
        wave_chunk_done(m5, 0, fine);
        wave_finish(m5);
        wave_release(m5);
    }
    WaveData *r5 = wave_new(f5, 25, 1, 1, 0);
    T(r5 && r5->ms == 5 && r5->slices == 5000);
    if (r5) {
        wave_lanes(r5, &lane, 1);
        T(wave_load(r5));
        T(wave_peak(r5, 0, 14.99, 15.01, &pk) && pk > 0.99f); // a fine level, from the file
        T(wave_peak(r5, 0, 0, 25, &pk) && pk > 0.99f);
        T(wave_peak(r5, 0, 10, 12, &pk) && pk == 0);
        wave_release(r5);
    }
    r5 = wave_new(f5, 25, 1, 1, WAVE_AGAIN);
    T(r5 && r5->ms == 1);
    wave_release(r5);
    DeleteFileW(f5.s);

    // A long session holds a 32nd of its file in memory: 12 hours of 10 tracks, an 864 MB file, under 32 MB.
    Path big = {};
    swprintf(big.s, MAX_PATH, L"%srekodr-tests-%lu-big.wave", temp, GetCurrentProcessId());
    WaveData *lw = wave_new(big, 12 * 3600, 10, 1, 0);
    T(lw && wave_memory(lw) < (32ll << 20) && lw->count * lw->track_bytes > (800ll << 20));
    wave_release(lw);
    DeleteFileW(big.s);

    // A file being measured is measured once: a second open shares it (the editor opening a clip measured after its
    // save), and the measure stops only when both let go. Another length is another measure, and so is measuring
    // again.
    Path none = {};
    swprintf(none.s, MAX_PATH, L"%srekodr-tests-%lu-none.mkv", temp, GetCurrentProcessId());
    WaveData *bg = wave_open(none, file, 5, 1, 0, 0, 1, WAVE_BACKGROUND);
    WaveData *ed = wave_open(none, file, 5, 1, &lane, 1, 1);
    WaveData *other = wave_open(none, file, 6, 1, &lane, 1, 1);
    WaveData *again = wave_open(none, file, 5, 1, &lane, 1, 1, WAVE_AGAIN);
    T(bg && ed == bg && other && other != bg && again && again != bg && bg->lanes == 1);
    T(bg && bg->max_workers == 1 && (bg->flags & WAVE_BACKGROUND));
    wave_close(&bg);
    T(ed && !ed->cancel);
    wave_close(&ed);
    wave_close(&other);
    wave_close(&again);
    AcquireSRWLockShared(&g_wave_lock);
    bool listed = false;
    for (i32 i = 0; i < g_wave_open_count; i++) listed |= !g_wave_open[i]->cancel;
    ReleaseSRWLockShared(&g_wave_lock);
    T(!listed);
    DeleteFileW(file.s);
}

TEST(test_lanes)
{
    T(bits_insert(0b101, 1) == 0b1001);
    T(bits_insert(0b1, 0) == 0b10);
    T(bits_erase(0b1101, 1) == 0b111);
    T(bits_erase(0b1, 0) == 0);
    T(bits_all(3) == 0b111 && bits_all(64) == ~0ull);
    static EditRecord e;
    e = {};
    u64 sel = 0;
    LaneKey q = {};
    q.t = 2; q.v = 0.5; T(ln_insert(e, 3, q, &sel) == 0);
    q.t = 1; q.v = 1.5; T(ln_insert(e, 3, q, &sel) == 0);
    q.t = 3; q.v = 1.0; T(ln_insert(e, 3, q, &sel) == 2);
    T(e.vol_count[2] == 3 && e.vol[2][0].t == 1 && e.vol[2][1].t == 2);
    sel = 0b100; // the key at 3 s
    e.vol[2][2].t = 0.5; // dragged to the front
    ln_sort(e, 3, &sel);
    T(e.vol[2][0].t == 0.5 && e.vol[2][0].v == 1.0f && sel == 0b1);
    ln_erase(e, 3, 0, &sel);
    T(e.vol_count[2] == 2 && sel == 0);
    T(fabs(ln_value_at(e, 3, 1.5) - 1.0) < 1e-6); // linear from 1.5 to 0.5
    // A zoom key keeps its aim through the lane.
    q = {};
    q.t = 4; q.v = 2; q.x = 0.25; q.y = 0.75; q.ease = EASE_HOLD;
    T(ln_insert(e, 0, q, 0) == 0);
    LaneKey g = ln_get(e, 0, 0);
    T(g.v == 2 && g.x == 0.25 && g.y == 0.75 && g.ease == EASE_HOLD);
}

// Pieces: their length, output time and source time both ways, and one whole piece stored as none.
// The colour row's fill: colours that come in show as one run from where the fill stands, in time order. One that came
// in further on waits until the fill reaches it, the fill waits at a segment still being read, and crosses a stretch
// that has none at once.
// colours.bin: a file made by another pick is emptied when first read; one of this pick's keeps its colours and the
// segments that gave none, so neither is read again
TEST(test_colour_file)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-colours-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, root.s, 0);
    Path old_dir = path_join(root, L"old"), new_dir = path_join(root, L"new");
    CreateDirectoryW(old_dir.s, 0), CreateDirectoryW(new_dir.s, 0);
    {
        u32 old_file[3] = {0x434c0004u, 0xff445566u, 0xff778899u}; // another pick's stamp
        FILE *f = _wfopen(path_join(old_dir, L"colours.bin").s, L"wb");
        fwrite(old_file, 4, 3, f);
        fclose(f);
        u32 new_file[7] = {TL_COL_FILE, 0xff102030u, 0xff405060u, TL_COL_NONE, 0, 0x00abcdefu, 0x00123456u};
        f = _wfopen(path_join(new_dir, L"colours.bin").s, L"wb");
        fwrite(new_file, 4, 7, f);
        fclose(f);
    }
    i32 keep_n = g_tl_col_run_n;
    i32 o = tl_col_run(old_dir), n = tl_col_run(new_dir);
    T(o >= 0 && g_tl_col_runs[o].n == 0);
    u32 stamp[2] = {};
    FILE *f = _wfopen(path_join(old_dir, L"colours.bin").s, L"rb");
    T(f && fread(stamp, 4, 2, f) == 1 && stamp[0] == TL_COL_FILE);
    if (f) fclose(f);
    T(n >= 0 && g_tl_col_runs[n].n == 3 && g_tl_col_runs[n].c[0][0] == 0xff102030u &&
      g_tl_col_runs[n].c[0][1] == 0xff405060u && g_tl_col_runs[n].c[1][0] == TL_COL_NONE &&
      g_tl_col_runs[n].c[2][0] == 0 && g_tl_col_runs[n].c[2][1] == 0);
    // An answer that couldn't be read now isn't kept; one with no picture to give is
    g_tl_colw.bins[0] = g_tl_colw.bins[1] = path_join(new_dir, L"colours.bin");
    g_tl_colw.num[0] = 5, g_tl_colw.num[1] = 6;
    tl_col_write(0, 0, 0);
    tl_col_write(1, TL_COL_NONE, 0);
    u32 back[15] = {};
    f = _wfopen(path_join(new_dir, L"colours.bin").s, L"rb");
    size_t nb = f ? fread(back, 4, 15, f) : 0;
    if (f) fclose(f);
    T(nb == 15 && back[1 + 5 * 2] == 0 && back[1 + 6 * 2] == TL_COL_NONE);
    for (i32 i = keep_n; i < g_tl_col_run_n; i++) free(g_tl_col_runs[i].c);
    g_tl_col_run_n = keep_n;
    remove_tree(root);
}

// The Video row's strip sits on whole pixels at 100, 125 and 150%, the same gap above and below to a pixel
TEST(test_video_strip)
{
    static const f32 scales[] = {1.0f, 1.25f, 1.5f};
    for (f32 sc : scales)
        for (f32 row_y = 100; row_y < 102; row_y += 0.25f) {
            f32 y, h, row_h = roundf(32 * sc * 4) / 4;
            tl_video_strip(row_y, row_h, sc, &y, &h);
            f32 above = y - row_y, below = row_y + row_h - (y + h);
            T(y == floorf(y) && h == floorf(h) && h > 0 && fabsf(above - below) <= 1.0f);
        }
}

TEST(test_colour_fill)
{
    g_tl_fill = {};
    i64 reading_a = -1, reading_z = -1; // a stretch with a segment still being read
    auto pending = [&](i64 a, i64 z) { return a < reading_z && z > reading_a; };
    i64 ha[8], hz[8];
    // Out of order: 10-12 s came in before 0-2 s; the fill starts at the earliest and holds 10-12 hidden
    tl_fill_add(10 * TL_SEC, 12 * TL_SEC);
    tl_fill_add(0, 2 * TL_SEC);
    T(g_tl_fill.at == 0 && g_tl_fill.n == 2);
    T(tl_col_hidden(0, 20 * TL_SEC, ha, hz, 8) == 2 && ha[0] == 0 && ha[1] == 10 * TL_SEC);
    tl_fill_step(TL_SEC, pending);
    T(g_tl_fill.at == TL_SEC && tl_col_hidden(0, 20 * TL_SEC, ha, hz, 8) == 2 && ha[0] == TL_SEC);
    // 2-10 s is still being read: the fill waits at 2 s however long it's given
    reading_a = 4 * TL_SEC, reading_z = 6 * TL_SEC;
    tl_fill_step(30 * TL_SEC, pending);
    T(g_tl_fill.at == 2 * TL_SEC && g_tl_fill.n == 1 && tl_col_hidden(0, 20 * TL_SEC, ha, hz, 8) == 1 &&
      ha[0] == 10 * TL_SEC);
    // Read: 2-10 s comes in, then the fill runs on through it and 10-12 s, and ends
    reading_a = reading_z = -1;
    tl_fill_add(2 * TL_SEC, 10 * TL_SEC);
    tl_fill_step(5 * TL_SEC, pending);
    T(g_tl_fill.at == 7 * TL_SEC && tl_col_hidden(0, 20 * TL_SEC, ha, hz, 8) == 1 && ha[0] == 7 * TL_SEC &&
      hz[0] == 12 * TL_SEC); // touching spans as one
    tl_fill_step(30 * TL_SEC, pending);
    T(!g_tl_fill.n && !g_tl_fill.at && !tl_col_hidden(0, 20 * TL_SEC, ha, hz, 8));
    // Nothing pending between: a gap is crossed at once
    tl_fill_add(0, TL_SEC);
    tl_fill_add(5 * TL_SEC, 6 * TL_SEC);
    tl_fill_step(TL_SEC + 1, pending);
    T(g_tl_fill.at == 5 * TL_SEC + 1);
    g_tl_fill = {};
}

TEST(test_pieces)
{
    static EditRecord e;
    e = {};
    const f64 dur = 10;
    EditPiece p[EDIT_MAX_PIECES];
    auto same = [](f64 a, f64 b) { return fabs(a - b) < 1e-9; };
    T(pieces_of(e, dur, p) == 1 && p[0].from == 0 && p[0].to == dur);
    T(same(pieces_len(e, dur), 10));

    // 0-4 and 7-10: 7 s long. 5 s out is 8 s in; 8 s in is 5 s out; 5 s in is cut.
    e.pieces[0] = {0, 4};
    e.pieces[1] = {7, 10};
    e.piece_count = 2;
    T(same(pieces_len(e, dur), 7));
    i32 at = -1;
    f64 u = 0;
    T(same(piece_src(e, dur, 5, &at), 8) && at == 1);
    T(piece_out(e, dur, 8, &u, &at) && same(u, 5) && at == 1);
    T(!piece_out(e, dur, 5, &u));
    T(piece_out(e, dur, 10, &u) && same(u, 7)); // the end is the last piece's
    T(same(piece_src(e, dur, 99), 10) && same(piece_src(e, dur, -1), 0));
    T(same(piece_start(e, dur, 1), 4));

    // Out of order, 7-10 then 0-4: the moment 3 s in plays at 6.
    e.pieces[0] = {7, 10};
    e.pieces[1] = {0, 4};
    T(piece_out(e, dur, 3, &u, &at) && same(u, 6) && at == 1);

    // One whole piece is stored as none.
    EditPiece whole = {0, dur};
    pieces_store(&e, &whole, 1, dur);
    T(e.piece_count == 0);
}

TEST(test_edit_volumes)
{
    T(ease_curve(EASE_LINEAR, EASE_LINEAR, 0.25) == 0.25);
    T(ease_curve(EASE_HOLD, EASE_LINEAR, 0.9) == 0);
    T(fabs(ease_curve(EASE_SMOOTH, EASE_SMOOTH, 0.5) - 0.5) < 1e-9);
    T(ease_curve(EASE_OUT, EASE_LINEAR, 0.5) == 0.25);   // slow leaving: f^2
    T(ease_curve(EASE_LINEAR, EASE_IN, 0.5) == 0.75);    // slow arriving: f(2 - f)

    static EditRecord e;
    e = {};
    T(vol_at(e, 2, 5) == 1);
    e.boost[2] = 0.5f;
    T(fabs(vol_at(e, 2, 5) - 1.5) < 1e-6);
    e.vol[2][0] = {1.0, 0.0f, EASE_LINEAR};
    e.vol[2][1] = {3.0, 2.0f, EASE_LINEAR};
    e.vol_count[2] = 2;
    T(vol_at(e, 2, 0) == 0);               // holds before the first key
    T(fabs(vol_at(e, 2, 2) - 1) < 1e-6);   // halfway
    T(vol_at(e, 2, 9) == 2);               // and after the last
    e.muted[2] = true;
    T(vol_heard(e, 2, 2) == 0);
    e.muted[2] = false;
    e.vol[EDIT_MASTER][0] = {4.0, 0.5f, EASE_HOLD};
    e.vol_count[EDIT_MASTER] = 1;
    e.keys[0] = {2.0, 2.0, 0.25, 0.75, EASE_OUT};
    e.key_count = 1;
    e.pieces[0] = {1.5, 6};
    e.pieces[1] = {0.25, 1};
    e.piece_count = 2;
    // Colour: as recorded without keys; eased between keys; brightness given to eq as an offset
    T(color_at(e, COLOR_SATURATION, 3) == 1 && !edit_colored(e));
    e.color[COLOR_SATURATION][0] = {2.0, 0.0f, EASE_LINEAR};
    e.color[COLOR_SATURATION][1] = {4.0, 2.0f, EASE_LINEAR};
    e.color_count[COLOR_SATURATION] = 2;
    T(fabs(color_at(e, COLOR_SATURATION, 3) - 1) < 1e-6 && edit_colored(e));
    T(color_eq(COLOR_BRIGHTNESS, 1) == 0 && fabs(color_eq(COLOR_BRIGHTNESS, 2) - EQ_BRIGHTNESS) < 1e-9);
    T(color_eq(COLOR_CONTRAST, 1.5) == 1.5);
    // Transitions: held to the pieces and, for a crossfade, to the footage past the cut; fades scale towards black
    e.pieces[1].trans = TRANS_CROSS;
    e.pieces[1].trans_len = 2;
    e.fade_in = e.fade_out = 1;
    {
        EditPiece pc[EDIT_MAX_PIECES];
        i32 np = pieces_of(e, 10, pc);
        Transitions tr = transitions_of(e, pc, np, 10);
        T(tr.into[1] == TRANS_CROSS && fabs(tr.len[1] - 0.5) < 1e-9); // 0.25 s before the second piece's start
        T(tr.fade_in == 1 && fabs(tr.fade_out - 0.375) < 1e-9);         // half the 0.75 s last piece
        T(fabs(fade_gain(e, 10, 0, 2.0) - 0.5) < 1e-6 && fade_gain(e, 10, 0, 4) == 1);
        T(fabs(fade_gain(e, 10, 1, 1 - 0.1875) - 0.5) < 1e-6);
        e.pieces[1].trans = TRANS_FADE;
        np = pieces_of(e, 10, pc);
        tr = transitions_of(e, pc, np, 10);
        T(tr.into[1] == TRANS_FADE && fabs(tr.len[1] - 0.75) < 1e-9 && transitions_any(tr, np));
        T(fabs(fade_gain(e, 10, 1, 0.25 + 0.1875) - 0.5) < 1e-6);
        e.pieces[1].trans = TRANS_CROSS;
    }

    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    Path file = {};
    swprintf(file.s, MAX_PATH, L"%srekodr-test-%u.rkdr", dir, GetCurrentProcessId());
    edit_write(file, e);
    static EditRecord r;
    edit_read(file, &r);
    DeleteFileW(file.s);
    T(r.piece_count == 2 && r.pieces[0].from == 1.5 && r.pieces[0].to == 6 && r.pieces[1].from == 0.25);
    T(r.vol_count[2] == 2 && r.vol[2][1].t == 3.0 && r.vol[2][1].v == 2.0f);
    T(fabs(r.boost[2] - 0.5f) < 1e-4f);
    T(r.vol_count[EDIT_MASTER] == 1 && r.vol[EDIT_MASTER][0].ease == EASE_HOLD && r.vol[EDIT_MASTER][0].v == 0.5f);
    T(r.key_count == 1 && r.keys[0].ease == EASE_OUT && r.keys[0].x == 0.25);
    T(r.color_count[COLOR_SATURATION] == 2 && r.color[COLOR_SATURATION][1].v == 2.0f &&
      r.color[COLOR_SATURATION][1].ease == EASE_LINEAR && r.color_count[COLOR_BRIGHTNESS] == 0);
    T(r.pieces[1].trans == TRANS_CROSS && r.pieces[1].trans_len == 2.0f && r.pieces[0].trans == TRANS_CUT);
    T(r.fade_in == 1.0f && r.fade_out == 1.0f);
    T(edit_is_default(EditRecord{}));
}

// The games list: the fetched JSON to the file that is loaded, and finding a game by its exe and by its name.
TEST(test_gamedb)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-test-gamedb-%u", temp, GetCurrentProcessId());
    CreateDirectoryW(dir.s, 0);
    Path json = path_join(dir, L"d.json"), tsv = path_join(dir, L"g.tsv");
    static const char *list =
        "[{\"id\":\"1\",\"name\":\"Minecraft\",\"aliases\":[\"Minecraft Launcher\"],\"icon_hash\":\"aa\",\"cover_image_hash\":null,"
        "\"executables\":[{\"is_launcher\":false,\"name\":\">javaw.exe\",\"os\":\"win32\",\"arguments\":\"net.minecraft.client.main.Main\"},"
        "{\"name\":\">java\",\"os\":\"darwin\"}],\"third_party_skus\":[],\"hook\":true},"
        "{\"id\":\"2\",\"name\":\"Counter-Strike 2\",\"aliases\":[],\"icon_hash\":\"bb\",\"cover_image_hash\":\"cc\","
        "\"executables\":[{\"is_launcher\":false,\"name\":\"win64/cs2.exe\",\"os\":\"win32\"}],"
        "\"third_party_skus\":[{\"distributor\":\"xbox\",\"id\":\"9X\"},{\"distributor\":\"steam\",\"id\":\"730\"}]},"
        "{\"id\":\"3\",\"name\":\"Rust\",\"aliases\":[\"Rust\"],\"icon_hash\":null,\"cover_image_hash\":null,"
        "\"executables\":[{\"is_launcher\":true,\"name\":\"rust.exe\",\"os\":\"win32\"},{\"is_launcher\":false,\"name\":\"rustclient.exe\",\"os\":\"win32\"}],"
        "\"third_party_skus\":[{\"distributor\":\"steam\",\"id\":\"252490\"}]},"
        "{\"id\":\"4\",\"name\":\"Garry\u0027s Mod\",\"aliases\":[],\"icon_hash\":null,\"cover_image_hash\":null,"
        "\"executables\":[{\"name\":\"garrysmod/hl2.exe\",\"os\":\"win32\",\"arguments\":\"-game garrysmod\"},{\"name\":\">hl2.exe\",\"os\":\"win32\",\"arguments\":\"-game garrysmod\"}],"
        "\"third_party_skus\":[]}]";
    FILE *f = _wfopen(json.s, L"wb");
    T(f != 0);
    if (!f) return;
    fwrite(list, 1, strlen(list), f);
    fclose(f);
    // gamedb_convert keeps only a list of over 1000 (anything less isn't the real one), so read its .part
    gamedb_convert(json, tsv);
    Path part = tsv;
    wcsncat(part.s, L".part", MAX_PATH - wcslen(part.s) - 1);
    T(!path_exists(tsv.s) && !path_exists(part.s));
    // So write the four lines the way it does, by converting with the limit out of the way: load what it wrote
    f = _wfopen(tsv.s, L"wb");
    if (f) {
        fprintf(f, "1\tMinecraft\taa\t\t0\tMinecraft Launcher\t>javaw.exe\x1fnet.minecraft.client.main.Main\n");
        fprintf(f, "2\tCounter-Strike 2\tbb\tcc\t730\t\twin64/cs2.exe\n");
        fprintf(f, "3\tRust\t\t\t252490\tRust\t!rust.exe|rustclient.exe\n");
        fprintf(f, "4\tGarry's Mod\t\t\t0\t\tgarrysmod/hl2.exe\x1f-game garrysmod|>hl2.exe\x1f-game garrysmod\n");
        fprintf(f, "5\tWurm Online\t\t\t1179680\tWurm Online\twurm online/wurmlauncher64.exe|wurmlauncher64.exe\n");
        fprintf(f, "6\tSpiral Knights\t\t\t99900\t\tspiral knights/java_vm/bin/javaw.exe\n");
        fclose(f);
    }
    InitializeSRWLock(&g_gamedb.lock);
    g_gamedb.index = gamedb_load(tsv);
    T(g_gamedb.index && g_gamedb.index->row_count == 6);
    GameInfo g;
    bool shared = false;
    // A name, whatever its case and punctuation, and another name of the same game
    T(gamedb_by_name("counter strike 2", &g) && !strcmp(g.id, "2") && g.steam == 730 && !strcmp(g.cover, "cc"));
    T(gamedb_by_name("Minecraft Launcher", &g) && !strcmp(g.id, "1"));
    T(!gamedb_by_name("Counter-Strike", &g));
    // A search from the list, as typed: the same name first, then a start, then a word's start, then inside
    {
        char found[4][128];
        T(gamedb_find_local("minecraft", found, 4) == 1 && !strcmp(found[0], "Minecraft"));
        T(gamedb_find_local("Mine", found, 4) == 1 && !strcmp(found[0], "Minecraft"));
        T(gamedb_find_local("strike", found, 4) == 1 && !strcmp(found[0], "Counter-Strike 2"));
        T(gamedb_find_local("u", found, 4) == 3 && !strcmp(found[0], "Rust") && !strcmp(found[1], "Wurm Online") &&
          !strcmp(found[2], "Counter-Strike 2"));
        T(gamedb_find_local("zzz", found, 4) == 0 && gamedb_find_local("", found, 4) == 0);
        T(gamedb_find_local("u", found, 1) == 1 && !strcmp(found[0], "Rust"));
    }
    // An exe: with no path the file name is enough; with one, the folders are right, or no other entry has its name
    T(gamedb_by_exe("cs2.exe", "", "", "", &g) && !strcmp(g.name, "Counter-Strike 2"));
    T(gamedb_by_exe("CS2.exe", "E:\\Steam\\game\\bin\\win64\\cs2.exe", "", "", &g));
    T(gamedb_by_exe("cs2.exe", "E:\\Other\\cs2.exe", "", "", &g) && !strcmp(g.id, "2"));
    T(gamedb_by_exe("rust.exe", "", "", "", &g) && g.launcher);
    T(gamedb_by_exe("rustclient.exe", "", "", "", &g) && !g.launcher);
    T(!gamedb_by_exe("notepad.exe", "", "", "", &g, &shared) && !shared);
    // A shared exe: not without its command line, and then only the game whose command line it is
    T(!gamedb_by_exe("javaw.exe", "C:\\java\\bin\\javaw.exe", "", "", &g, &shared) && shared);
    T(gamedb_by_exe("javaw.exe", "C:\\java\\bin\\javaw.exe", "javaw -cp x net.minecraft.client.main.Main --demo", "", &g) && !strcmp(g.id, "1"));
    T(!gamedb_by_exe("javaw.exe", "C:\\java\\bin\\javaw.exe", "javaw -jar other.jar", "Some Tool", &g));
    // javaw.exe by its name alone is no game, though one game's entry is only its folder and javaw.exe; in that
    // folder it is that game
    T(!gamedb_by_exe("javaw.exe", "", "", "", &g));
    T(gamedb_by_exe("javaw.exe", "D:\\Steam\\steamapps\\common\\Spiral Knights\\java_vm\\bin\\javaw.exe", "", "", &g) &&
      !strcmp(g.id, "6"));
    // A modpack named by its Minecraft's window
    {
        char pack[128];
        T(mc_pack_from_title("GT: New Horizons 2.9.0", pack, sizeof pack) && !strcmp(pack, "GT: New Horizons"));
        T(mc_pack_from_title("Some Pack - v1.2 (1.7.10)", pack, sizeof pack) && !strcmp(pack, "Some Pack"));
        T(!mc_pack_from_title("Minecraft 1.20.1 - Singleplayer", pack, sizeof pack));
        T(!mc_pack_from_title("Minecraft* 1.21", pack, sizeof pack));
        T(!mc_pack_from_title("", pack, sizeof pack) && !mc_pack_from_title("1.7.10", pack, sizeof pack));
    }
    // Its window naming the game is a fair guess when the command line doesn't say
    T(gamedb_by_exe("javaw.exe", "C:\\java\\bin\\javaw.exe", "javaw org.launcher.EntryPoint", "Minecraft 1.7.10", &g) && !strcmp(g.id, "1"));
    T(gamedb_by_exe("hl2.exe", "D:\\steamapps\\common\\GarrysMod\\hl2.exe", "hl2.exe -game garrysmod", "", &g) && !strcmp(g.id, "4"));
    // Wurm Online as its own setup installs it: WurmLauncher64.exe loads the JVM itself, so the launcher's login
    // window and the game are that one process. The command line of a logged-in client is unverified.
    T(gamedb_by_exe("WurmLauncher64.exe", "C:\\Users\\x\\AppData\\Local\\Programs\\Wurm Online\\WurmLauncher64.exe", "", "", &g) &&
      !strcmp(g.name, "Wurm Online") && g.steam == 1179680);
    // A Java game: by the Java in its folder, then by what started it, then by its command line
    {
        auto jg = [](const char *image, const char *parent, const char *cmd) {
            const JavaGame *j = java_game(image, parent, cmd);
            return j ? j->name : "";
        };
        T(!strcmp(jg("D:\\SteamLibrary\\steamapps\\common\\Spiral Knights\\java_vm\\bin\\javaw.exe", "steam.exe", ""), "Spiral Knights"));
        T(!strcmp(jg("C:\\Games\\SteamApps\\common\\SlayTheSpire\\jre\\bin\\javaw.exe", "", "javaw -jar mts-launcher.jar"), "Slay the Spire"));
        T(!strcmp(jg("E:\\Steam\\steamapps\\common\\Wurm Unlimited\\jre\\bin\\java.exe", "WurmLauncher64.exe", ""), "Wurm Unlimited"));
        T(!strcmp(jg("C:\\Program Files\\Java\\bin\\java.exe", "WurmLauncher64.exe", ""), "Wurm Online"));
        T(!strcmp(jg("C:\\Users\\x\\AppData\\Local\\Programs\\Wurm Online\\21-win64\\runtime\\bin\\java.exe", "", ""), "Wurm Online"));
        T(!strcmp(jg("C:\\Program Files\\Java\\bin\\java.exe", "Starsector.exe", ""), "Starsector"));
        T(!strcmp(jg("C:\\Program Files\\Java\\bin\\java.exe", "", "java -cp x com.fs.starfarer.StarfarerLauncher"), "Starsector"));
        T(!strcmp(jg("C:\\Java\\bin\\javaw.exe", "cmd.exe", "javaw -jar StarMade.jar -force"), "StarMade"));
        T(!strcmp(jg("C:\\Users\\x\\AppData\\Local\\Ankama\\Wakfu\\jre\\bin\\java.exe", "", ""), "Wakfu"));
        T(!strcmp(jg("", "", "javaw com.threerings.yohoho.client.YoClient"), "Puzzle Pirates"));
        // Three Rings' own installers: the Java in a runtime folder, started by the game's exe
        T(!strcmp(jg("C:\\Users\\x\\AppData\\Local\\Spiral Knights\\runtime\\bin\\javaw.exe", "", ""), "Spiral Knights"));
        T(!strcmp(jg("C:\\Users\\x\\AppData\\Local\\Puzzle Pirates\\runtime\\bin\\javaw.exe", "", ""), "Puzzle Pirates"));
        T(!strcmp(jg("C:\\Java\\bin\\javaw.exe", "Spiral Knights.exe", ""), "Spiral Knights"));
        // Minecraft, and a parent's name only as a whole file name
        T(!strcmp(jg("C:\\java\\bin\\javaw.exe", "MinecraftLauncher.exe", "javaw net.minecraft.client.main.Main"), ""));
        T(!strcmp(jg("C:\\java\\bin\\javaw.exe", "notstarsector.exe", ""), ""));
        T(!strcmp(jg("", "", ""), ""));
    }
    // Of several javaw.exe, the Minecraft client is the one read: not ATLauncher's own window, not a pack's helper
    T(mc_client_cmdline("javaw -cp x.jar cpw.mods.bootstraplauncher.BootstrapLauncher --launchTarget forgeclient"));
    T(mc_client_cmdline("javaw -Dminecraft.launcher.brand=ATLauncher -cp x net.neoforged.fml.startup.Client"));
    T(mc_client_cmdline("javaw -cp x net.fabricmc.loader.impl.launch.knot.KnotClient"));
    T(mc_client_cmdline("javaw -Djava.library.path=n -cp x org.prismlauncher.EntryPoint"));
    T(!mc_client_cmdline("javaw -jar C:\\ATLauncher\\ATLauncher.exe"));
    T(!mc_client_cmdline("javaw -cp mods\\crash_assistant.jar dev.kostromdan.mods.crash_assistant.app.CrashAssistantApp"));
    T(!mc_client_cmdline(""));
    {
        ProcessSeen launcher_first[] = {{false, true}, {false, false}, {true, true}}; // ATLauncher, helper, game
        T(process_pick(launcher_first, 3) == 2);
        ProcessSeen helper_first[] = {{false, false}, {true, false}}; // the game's window not up yet
        T(process_pick(helper_first, 2) == 1);
        ProcessSeen unread[] = {{false, false}, {false, true}}; // neither line read: the one with a window
        T(process_pick(unread, 2) == 1);
        ProcessSeen one[] = {{false, false}};
        T(process_pick(one, 1) == 0 && process_pick(one, 0) == -1);
    }
    // Which javas count as a game being played: a client or a Java game, not a pack's helper left behind
    T(java_counts("C:\\java\\bin\\javaw.exe", "ATLauncher.exe", "javaw -cp x cpw.mods.bootstraplauncher.BootstrapLauncher", ""));
    T(java_counts("C:\\Starsector\\jre\\bin\\java.exe", "starsector.exe", "java -cp x com.fs.starfarer.StarfarerLauncher", ""));
    T(java_counts("C:\\java\\bin\\javaw.exe", "", "", "")); // not read: nothing says it isn't the game
    T(!java_counts("C:\\java\\bin\\javaw.exe", "javaw.exe",
                   "javaw -cp mods\\crash_assistant.jar dev.kostromdan.mods.crash_assistant.app.CrashAssistantApp", ""));
    T(!java_counts("C:\\java\\bin\\javaw.exe", "ATLauncher.exe", "javaw -jar C:\\ATLauncher\\ATLauncher.exe", "ATLauncher"));
    // Exes in folders the list doesn't name, and a java named by its window, against a list that has them
    {
        Path tsv2 = path_join(dir, L"g2.tsv");
        FILE *f2 = _wfopen(tsv2.s, L"wb");
        if (f2) {
            fprintf(f2, "6\tShattered Pixel Dungeon\t\t\t1769170\t\tshattered pixel dungeon/shattered pixel dungeon.exe\n");
            fprintf(f2, "7\tFirst Game\t\t\t0\t\tfirst/game.exe\n");
            fprintf(f2, "8\tSecond Game\t\t\t0\t\tsecond/game.exe\n");
            fprintf(f2, "9\tMindustry\t\t\t1127400\t\tmindustry/mindustry.exe\n");
            fprintf(f2, "10\tEndless Sky\t\t\t404410\t\tendless sky/endlesssky.exe\n");
            fprintf(f2, "11\tMy Game\t\t\t0\t\ta/my-game.exe\n");
            fprintf(f2, "12\tMygame\t\t\t0\t\tb/mygame.exe\n");
            fclose(f2);
        }
        GameIndex *keep = g_gamedb.index;
        g_gamedb.index = gamedb_load(tsv2);
        // An itch copy unpacked anywhere: no other entry has its exe's name, so it is that game
        T(gamedb_by_exe("Shattered Pixel Dungeon.exe", "C:\\games\\spd\\Shattered Pixel Dungeon.exe", "", "", &g) && !strcmp(g.id, "6"));
        T(gamedb_by_exe("shattered pixel dungeon.exe", "D:\\Itch\\shattered-pixel-dungeon-v3.0.2\\shattered pixel dungeon.exe", "", "", &g));
        // A name two entries have needs its folder: in another folder it is neither
        T(!gamedb_by_exe("game.exe", "C:\\games\\x\\game.exe", "", "", &g));
        T(gamedb_by_exe("game.exe", "C:\\games\\second\\game.exe", "", "", &g) && !strcmp(g.id, "8"));
        // Names match without spaces, '-' and '_': the GitHub build's "Endless Sky.exe" is "endlesssky.exe"
        T(gamedb_by_exe("Endless Sky.exe", "C:\\Games\\Endless Sky\\Endless Sky.exe", "", "", &g) && !strcmp(g.id, "10"));
        T(gamedb_by_exe("Endless Sky.exe", "D:\\endless-sky-win64\\Endless Sky.exe", "", "", &g) && !strcmp(g.id, "10"));
        T(gamedb_by_exe("endless_sky.exe", "", "", "", &g) && !strcmp(g.id, "10"));
        // Two that squeeze to one name: the exact name in its folder is its game, any other spelling is neither
        T(gamedb_by_exe("my-game.exe", "C:\\a\\my-game.exe", "", "", &g) && !strcmp(g.id, "11"));
        T(gamedb_by_exe("mygame.exe", "C:\\b\\mygame.exe", "", "", &g) && !strcmp(g.id, "12"));
        T(!gamedb_by_exe("My Game.exe", "C:\\b\\My Game.exe", "", "", &g));
        T(!gamedb_by_exe("my_game.exe", "", "", "", &g) && !gamedb_by_exe("mygame.exe", "C:\\x\\mygame.exe", "", "", &g));
        // Mindustry from its own Java: its window is the game's whole name; a window that only holds it isn't
        T(java_titled_game("javaw -jar Mindustry.jar", "Mindustry", &g) && !strcmp(g.id, "9") && g.steam == 1127400);
        T(java_counts("C:\\Games\\Mindustry\\jre\\bin\\javaw.exe", "Mindustry.exe", "javaw -jar Mindustry.jar", "Mindustry"));
        T(!java_titled_game("javaw -jar tool.jar", "Mindustry map editor", &g));
        T(!java_counts("C:\\java\\bin\\javaw.exe", "", "javaw -jar tool.jar", "Some Tool"));
        T(!java_titled_game("javaw -jar Mindustry.jar", "", &g));
        // An exe the settings don't have yet (cs2.exe after a reset) is named from the list, else by its file name
        {
            static Config none = {};
            char shown[128];
            audio_display_name(none, "mindustry.exe", shown, sizeof shown);
            T(!strcmp(shown, "Mindustry"));
            audio_display_name(none, "cs2d.exe", shown, sizeof shown);
            T(!strcmp(shown, "Cs2d"));
            // and a clip's name the same way
            display_name_of(0, "mindustry.exe", shown, sizeof shown);
            T(!strcmp(shown, "Mindustry"));
            display_name_of(0, "cs2d.exe", shown, sizeof shown);
            T(!strcmp(shown, "Cs2d"));
        }
        gamedb_free(g_gamedb.index);
        g_gamedb.index = keep;
    }
    // A game the list doesn't have still gets an id for its art, the same for the same letters
    GameInfo h;
    T(gamedb_for_art("Hollow Knight", &g) && g.id[0] == 'n' && !strcmp(g.name, "Hollow Knight"));
    T(gamedb_for_art("hollow-knight", &h) && !strcmp(g.id, h.id));
    T(gamedb_for_art("Counter-Strike 2", &g) && !strcmp(g.id, "2"));

    // The art service: signed with the test key as the service checks it (worked out with Python's hmac)
    char sig[128], enc[64];
    art_service_sign(ART_SERVICE_KEY, "/v1/search?q=Hollow%20Knight", 1763500000, sig, sizeof sig);
    T(!strcmp(sig, "1763500000.bf1a864ff50bb641a940c034d9b582241797b3bc1a47efbe5a422179fbc284e5"));
    url_encode("Garry's Mod: 2 & co~", enc, sizeof enc);
    T(!strcmp(enc, "Garry%27s%20Mod%3A%202%20%26%20co~"));
    // Its search: the game named so, else one whose name holds the name or is held in it, else none
    static const char search[] = "{\"games\":[{\"id\":\"s1\",\"name\":\"Hollow Knight: Silksong\",\"year\":2025},"
                                 "{\"id\":\"s2\",\"name\":\"Hollow Knight\",\"year\":2017},{\"id\":\"s3\",\"name\":\"X\"}]}";
    char id[24];
    T(art_pick_search(search, sizeof search - 1, "hollow knight", id, sizeof id) && !strcmp(id, "s2"));
    T(art_pick_search(search, sizeof search - 1, "Hollow", id, sizeof id) && !strcmp(id, "s1"));
    T(!art_pick_search(search, sizeof search - 1, "Celeste", id, sizeof id));
    T(!art_pick_search("{\"games\":[]}", 12, "Celeste", id, sizeof id));
    {
        char names[8][128];
        i32 years[8];
        const char games[] = "{\"games\":[{\"id\":\"s9\",\"name\":\"GregTech: New Horizons\",\"year\":2016},{\"id\":\"s8\",\"name\":\"Greg\",\"year\":null}]}";
        T(art_search_list(games, sizeof games - 1, names, years, 8) == 2);
        T(!strcmp(names[0], "GregTech: New Horizons") && years[0] == 2016 && !strcmp(names[1], "Greg") && years[1] == 0);
        T(art_search_list(games, sizeof games - 1, names, years, 1) == 1);
        T(art_search_list("{\"games\":[]}", 12, names, years, 8) == 0);
        // SteamGridDB's own answers, with the player's key, made into the service's
        const char sg[] = "{\"success\":true,\"data\":[{\"id\":5,\"name\":\"Say \\\"Hi\\\"\",\"release_date\":1500000000,\"types\":[\"steam\"]},{\"id\":6,\"name\":\"B\"}]}";
        static char conv[1024];
        T(sgdb_games(sg, sizeof sg - 1, conv, sizeof conv));
        T(!strcmp(conv, "{\"games\":[{\"id\":\"s5\",\"name\":\"Say \\\"Hi\\\"\",\"year\":2017},{\"id\":\"s6\",\"name\":\"B\",\"year\":0}]}"));
        T(art_search_list(conv, (i64)strlen(conv), names, years, 8) == 2 && !strcmp(names[0], "Say \"Hi\"") && years[0] == 2017);
        T(!sgdb_games("{\"success\":false}", 17, conv, sizeof conv));
        // a control character in a name is escaped, so the answer stays valid JSON
        const char tab[] = "{\"data\":[{\"id\":7,\"name\":\"A\\u0001B\"}]}";
        T(sgdb_games(tab, sizeof tab - 1, conv, sizeof conv) && !strchr(conv, 1) && strstr(conv, "A\\u0001B"));
        char pic[512];
        const char grids[] = "{\"success\":true,\"data\":[{\"id\":1,\"url\":\"https://cdn2.steamgriddb.com/a.png\",\"thumb\":\"https://cdn2.steamgriddb.com/t.png\"},{\"url\":\"https://x\"}]}";
        sgdb_first_url(grids, sizeof grids - 1, "url", pic, sizeof pic);
        T(!strcmp(pic, "https://cdn2.steamgriddb.com/a.png"));
        sgdb_first_url(grids, sizeof grids - 1, "thumb", pic, sizeof pic);
        T(!strcmp(pic, "https://cdn2.steamgriddb.com/t.png"));
        sgdb_first_url("{\"success\":true,\"data\":[]}", 26, "url", pic, sizeof pic);
        T(!pic[0]);
        sgdb_first_url(0, 0, "url", pic, sizeof pic);
        T(!pic[0]);
    }
    // Its art: the icon for an icon; the hero, else the cover sent in its place; only https on a picture host
    static const char art[] = "{\"key\":\"s2\",\"art\":{\"icon\":{\"url\":\"http://x/i.png\",\"from\":\"sgdb\"},\"hero\":null,"
                              "\"cover\":{\"url\":\"https://cdn2.steamgriddb.com/grid/g.png\",\"w\":920,\"h\":430,\"from\":\"sgdb\"}}}";
    char url[512], from[16];
    T(art_pick_url(art, sizeof art - 1, ART_HERO, url, sizeof url, from, sizeof from) &&
      !strcmp(url, "https://cdn2.steamgriddb.com/grid/g.png") && !strcmp(from, "sgdb"));
    T(!art_pick_url(art, sizeof art - 1, ART_ICON, url, sizeof url));
    static const char art2[] = "{\"art\":{\"cover\":{\"url\":\"https://images.igdb.com/g.png\"},"
                               "\"hero\":{\"url\":\"https://cdn.steamgriddb.com/h.png\",\"w\":1920},"
                               "\"icon\":{\"url\":\"https://cdn.discordapp.com/i.png\",\"from\":\"discord\"}}}";
    T(art_pick_url(art2, sizeof art2 - 1, ART_HERO, url, sizeof url) && !strcmp(url, "https://cdn.steamgriddb.com/h.png"));
    static const char art3[] = "{\"art\":{\"grid\":{\"url\":\"https://images.igdb.com/g.png\"},\"hero\":null}}";
    T(!art_pick_url(art3, sizeof art3 - 1, ART_HERO, url, sizeof url));
    T(art_pick_url(art2, sizeof art2 - 1, ART_ICON, url, sizeof url, from, sizeof from) &&
      !strcmp(url, "https://cdn.discordapp.com/i.png") && !strcmp(from, "discord"));
    T(!art_pick_url("{}", 2, ART_HERO, url, sizeof url));
    // A picture on another host is left out, and the cover is sent in the hero's place
    static const char art4[] = "{\"art\":{\"hero\":{\"url\":\"https://evil.example/h.png\"},"
                               "\"cover\":{\"url\":\"https://media.forgecdn.net/c.png\"}}}";
    T(art_pick_url(art4, sizeof art4 - 1, ART_HERO, url, sizeof url) && !strcmp(url, "https://media.forgecdn.net/c.png"));
    T(image_url_ok("https://cdn2.steamgriddb.com/grid/x.png") && image_url_ok("https://CDN.Modrinth.com/a"));
    T(!image_url_ok("http://cdn2.steamgriddb.com/grid/x.png") && !image_url_ok("https://cdn2.steamgriddb.com"));
    T(!image_url_ok("https://cdn2.steamgriddb.com.evil.example/x.png") && !image_url_ok("https://evil.example/cdn.modrinth.com/"));
    T(!image_url_ok("https://images.igdb.com@evil.example/x.png") && !image_url_ok("https://images.igdb.com:8443/x.png"));
    T(!image_url_ok("https://x.images.igdb.com/x.png") && !image_url_ok(""));
    {
        // A picture is one by its first bytes
        Path pic = dir;
        wcscat(pic.s, L"\\pic.bin");
        static const char png[] = "\x89PNG\r\n\x1a\n....", jpg[] = "\xff\330\xff\340", gif[] = "GIF89a..",
                          webp[] = "RIFF....WEBPVP8 ", html[] = "<html><body>";
        const char *const good[] = {png, jpg, gif, webp};
        const i64 good_len[] = {sizeof png - 1, sizeof jpg - 1, sizeof gif - 1, sizeof webp - 1};
        for (i32 i = 0; i < 4; i++) {
            write_whole(pic, good[i], good_len[i]);
            T(is_image_file(pic));
        }
        write_whole(pic, html, sizeof html - 1);
        T(!is_image_file(pic));
        write_whole(pic, "", 0);
        T(!is_image_file(pic));
        DeleteFileW(pic.s);
        T(!is_image_file(pic));
    }
    gamedb_free(g_gamedb.index);
    g_gamedb.index = 0;
    DeleteFileW(json.s);
    DeleteFileW(tsv.s);
    DeleteFileW(path_join(dir, L"g2.tsv").s);
    RemoveDirectoryW(dir.s);
}

static void put_file(const Path &p, const char *text)
{
    FILE *f = _wfopen(p.s, L"wb");
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

// mc_clues once its jars' fingerprints are worked out (mc_hash_thread)
static i32 mc_clues_settled(const char *cmdline, const char *cwd, char *out, i32 cap)
{
    i32 r = mc_clues(cmdline, cwd, out, cap);
    for (i32 i = 0; r < 0 && i < 1000; i++) {
        Sleep(5);
        r = mc_clues(cmdline, cwd, out, cap);
    }
    return r;
}

// Minecraft's modpacks: what is read from a game's folder, and what goes to the art service
// A file in the repo, by its path from the repo's top, found from this source file rather than the working directory
static Path test_repo_file(const wchar_t *rel)
{
    wchar_t at[MAX_PATH];
    swprintf(at, MAX_PATH, L"%hs\\..\\..\\%ls", __FILE__, rel);
    Path p = {};
    GetFullPathNameW(at, MAX_PATH, p.s, 0);
    return p;
}

#include "tests/r2.cpp"

// The network as a cancelled share sees it: each request is noted, and the one named cancels the job as it goes.
static struct {
    char        log[32][200];
    i32         n;
    const char *cancel_on; // the method whose request cancels the job, 0 = none
    u32         job;
    i32         fail;      // this many requests from now answer fail_status
    u32         fail_status;
    const char *list;      // the bucket listing's answer, 0 = an empty bucket
    const char *list_after_delete; // the listing's answer once a DELETE was sent, 0 = as before
    const char *fail_on;   // the method whose every request answers fail_status, 0 = none
    const char *uploads;   // the unfinished uploads' listing (ListMultipartUploads), 0 = none
    const char *lock;      // another uploader's lock in the bucket (R2_LOCK_KEY), 0 = none
    bool        lock_mine; // this PC holds it
    bool        lock_lost; // another took it over: renewing ours fails
    i32         lock_puts, lock_deletes;
    bool        deleted;   // a DELETE was sent
} g_net;

static u32 net_fake(const char *method, const char *where, const char *query, const char *cond, R2Progress *,
                    char *resp, i32 cap, char *etag, i32 etag_cap)
{
    // The bucket's upload lock: kept apart from the log; conditional writes as R2 does them
    if (!strcmp(where, R2_LOCK_KEY)) {
        if (cap) resp[0] = 0;
        if (!strcmp(method, "PUT")) {
            g_net.lock_puts++;
            bool ok = cond && strstr(cond, "If-None-Match")
                          ? !g_net.lock && !g_net.lock_mine
                          : cond && ((g_net.lock_mine && !g_net.lock_lost && strstr(cond, "\"m\"")) ||
                                     (g_net.lock && strstr(cond, "\"o\"")));
            if (!ok) return 412;
            g_net.lock = 0;
            g_net.lock_mine = true;
            if (etag_cap) snprintf(etag, etag_cap, "\"m\"");
            return 200;
        }
        if (!strcmp(method, "GET")) {
            if (!g_net.lock) return 404;
            if (cap) snprintf(resp, cap, "%s", g_net.lock);
            if (etag_cap) snprintf(etag, etag_cap, "\"o\"");
            return 200;
        }
        g_net.lock_deletes++;
        g_net.lock_mine = false;
        return 204;
    }
    if (g_net.n < COUNT(g_net.log))
        snprintf(g_net.log[g_net.n++], sizeof g_net.log[0], "%s %s?%s", method, where, query);
    if (g_net.cancel_on && !strcmp(method, g_net.cancel_on)) {
        AcquireSRWLockExclusive(&g_r2.lock);
        for (i32 i = 0; i < COUNT(g_r2.jobs); i++)
            if (g_r2.jobs[i].id == g_net.job) g_r2.cancel[i] = 1;
        ReleaseSRWLockExclusive(&g_r2.lock);
    }
    if (g_net.fail > 0 || (g_net.fail_on && !strcmp(method, g_net.fail_on))) {
        if (g_net.fail > 0) g_net.fail--;
        if (cap) resp[0] = 0;
        return g_net.fail_status;
    }
    if (!strcmp(method, "DELETE")) g_net.deleted = true;
    const char *body = "";
    if (!strcmp(method, "POST") && !strcmp(query, "uploads=")) body = "<UploadId>u1</UploadId>";
    else if (!strcmp(method, "POST") && strstr(where, "up.example"))
        body = "{\"url\":\"https://up.example/f/1.mp4\",\"del\":\"https://up.example/del/1\"}";
    else if (!strcmp(method, "GET") && !strcmp(query, "uploads="))
        body = g_net.uploads ? g_net.uploads : "<ListMultipartUploadsResult></ListMultipartUploadsResult>";
    else if (!strcmp(method, "GET") && strstr(query, "list-type"))
        body = g_net.deleted && g_net.list_after_delete ? g_net.list_after_delete
               : g_net.list ? g_net.list : "<ListBucketResult></ListBucketResult>";
    if (cap) snprintf(resp, cap, "%s", body);
    if (etag_cap) snprintf(etag, etag_cap, "\"e\"");
    return 200;
}

static i32 net_count(const char *prefix)
{
    i32 n = 0;
    for (i32 i = 0; i < g_net.n; i++) n += starts_with(g_net.log[i], prefix);
    return n;
}

// Which links count as ready to share: one that plays for the clip as it is. A link cleanup removed, one gone from
// the bucket, an uploader's past its time, or one made before the clip changed is not.
TEST(test_share_ready)
{
    Config &cf = g_app.config;
    f32 keep_days = cf.share_keep_days;
    cf.share_keep_days = 7;
    i64 now = now_us(), day = 86400ll * 1000000;

    // Live: an R2 link plays until removed or paused; an uploader's only for share_keep_days
    R2Share s = {};
    s.host = HOST_R2;
    s.uploaded_us = now - 30 * day;
    T(r2_share_live(s, now));
    s.removed = true;
    T(!r2_share_live(s, now));
    s.removed = false;
    s.paused = 1;
    T(!r2_share_live(s, now));
    s.paused = 0;
    s.host = HOST_CUSTOM;
    T(!r2_share_live(s, now));
    s.uploaded_us = now - day;
    T(r2_share_live(s, now));

    // A full listing: a link whose file isn't there is marked removed; one listed, one moving, one put up after
    // the listing began and an uploader's are left alone. A paused link's file stays where it was.
    static R2Share sh[6];
    memset(sh, 0, sizeof sh);
    for (i32 i = 0; i < COUNT(sh); i++) {
        sh[i].host = HOST_R2;
        snprintf(sh[i].key, sizeof sh[i].key, "rekodr/k%d/clip.mp4", i);
        sh[i].uploaded_us = now - day;
    }
    sh[2].moving = true;
    sh[3].uploaded_us = now + 1;
    sh[4].host = HOST_CUSTOM;
    sh[5].paused = 1;
    u64 listed[] = {fnv64(sh[0].key, strlen(sh[0].key)), fnv64(sh[5].key, strlen(sh[5].key))};
    qsort(listed, COUNT(listed), sizeof listed[0], r2_cmp_u64);
    T(r2_mark_missing(sh, COUNT(sh), listed, COUNT(listed), now) == 1);
    T(!sh[0].removed && sh[1].removed && !sh[2].removed && !sh[3].removed && !sh[4].removed);
    T(!sh[5].removed && sh[5].paused == 1); // listed under its own name

    // Through the made list and the history
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep_paths = g_app.paths;
    swprintf(g_app.paths.local_dir.s, MAX_PATH, L"%srekodr-tests-ready-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.local_dir.s, 0);
    static R2Share keep_shares[R2_MAX_SHARES];
    memcpy(keep_shares, g_r2.shares, sizeof keep_shares);
    i32 keep_count = g_r2.count;
    bool keep_loaded = g_r2.loaded;
    g_r2.loaded = true;
    g_r2.count = 3;
    R2Share *h = g_r2.shares;
    memset(h, 0, 3 * sizeof *h);
    const char *a = "https://clips.example/a", *b = "https://clips.example/b", *c = "https://up.example/c";
    h[0].host = HOST_R2, h[0].lib_key = 5, h[0].uploaded_us = now - 30 * day, str_set(h[0].url, a);
    h[1].host = HOST_R2, h[1].lib_key = 6, h[1].uploaded_us = now, h[1].removed = true, str_set(h[1].url, b);
    h[2].host = HOST_CUSTOM, h[2].lib_key = 7, h[2].uploaded_us = now - 30 * day, str_set(h[2].url, c);
    u64 src = 0x1234;
    g_made = {};
    g_made.loaded = true;
    auto made = [&](u64 lib_key, i64 at, const char *what) {
        ShareMade &m = g_made.items[g_made.count++];
        m = {};
        m.hash = g_made.count;
        m.lib_key = lib_key;
        m.made_us = at;
        m.source = src;
        str_set(m.what, what);
    };
    made(5, now - 30 * day, a); // old, but the link plays: kept
    made(6, now, b);            // removed by cleanup: dropped
    made(7, now - 30 * day, c); // an uploader's, past its time: dropped
    share_made_load();
    T(g_made.count == 1 && !strcmp(g_made.items[0].what, a));
    char url[512];
    T(share_ready_link(5, src, url, sizeof url) && !strcmp(url, a));
    T(!share_ready_link(5, src + 1, url, sizeof url)); // the clip changed since
    T(!share_ready_link(0, src, url, sizeof url));     // not a library clip
    T(!share_ready_link(6, src, url, sizeof url));
    h[0].paused = 1;
    T(!share_ready_link(5, src, url, sizeof url) && r2_url_state(a) == R2_URL_PAUSED);
    h[0].paused = 0;
    h[0].removed = true; // cleanup took it
    T(!share_ready_link(5, src, url, sizeof url) && r2_url_state(a) == R2_URL_GONE);
    T(r2_url_state("https://clips.example/unknown") == R2_URL_GONE);

    g_made = {};
    memcpy(g_r2.shares, keep_shares, sizeof keep_shares);
    g_r2.count = keep_count;
    g_r2.loaded = keep_loaded;
    remove_tree(g_app.paths.local_dir);
    g_app.paths = keep_paths;
    cf.share_keep_days = keep_days;
}

// A clip's ready share copy and link go with its edit: a trim, a muted track or the edit taken away makes Share's
// button plain again, and going back to the edit they were made from makes them ready again.
TEST(test_share_ready_edit)
{
    f32 keep_days = g_app.config.share_keep_days;
    g_app.config.share_keep_days = 7;
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep_paths = g_app.paths;
    swprintf(g_app.paths.local_dir.s, MAX_PATH, L"%srekodr-tests-redit-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.local_dir.s, 0);
    Path clip = path_join(g_app.paths.local_dir, L"clip.mp4"), copy = path_join(g_app.paths.local_dir, L"copy.mp4");
    const Path *made_files[] = {&clip, &copy};
    for (const Path *p : made_files) {
        FILE *f = _wfopen(p->s, L"wb");
        if (f) fputs("x", f), fclose(f);
    }
    static R2Share keep_shares[R2_MAX_SHARES];
    memcpy(keep_shares, g_r2.shares, sizeof keep_shares);
    i32 keep_count = g_r2.count;
    bool keep_loaded = g_r2.loaded;
    g_r2.loaded = true;
    g_r2.count = 1;
    R2Share &h = g_r2.shares[0];
    h = {};
    h.host = HOST_R2, h.lib_key = 9, h.uploaded_us = now_us();
    str_set(h.url, "https://clips.example/r");
    g_made = {};
    g_made.loaded = true;

    MediaInfo m = {};
    m.duration = 10, m.width = 1280, m.height = 720, m.fps = 30, m.track_count = 1;
    static EditRecord a, b;
    a = {};
    a.piece_count = 1, a.pieces[0].from = 1, a.pieces[0].to = 8;
    char copy8[MAX_PATH * 3];
    wide_to_utf8(copy.s, copy8, sizeof copy8);
    share_made_add(share_aims(false, clip.s, m, &a).hash, 9, share_source_hash(clip.s, &a), copy8);
    share_made_add(share_aims(true, clip.s, m, &a).hash, 9, share_source_hash(clip.s, &a), h.url);
    ClipShareState st = share_clip_state(9, clip.s, m, &a);
    T(st.file && st.link_ready);
    b = a;
    b.pieces[0].to = 7; // trimmed
    st = share_clip_state(9, clip.s, m, &b);
    T(!st.file && !st.link_ready && st.link); // the link still plays, for its menu row
    b = a;
    b.muted[0] = true;
    st = share_clip_state(9, clip.s, m, &b);
    T(!st.file && !st.link_ready);
    st = share_clip_state(9, clip.s, m, 0); // the edit taken away
    T(!st.file && !st.link_ready);
    st = share_clip_state(9, clip.s, m, &a);
    T(st.file && st.link_ready);
    // A ready copy and a ready link tint the Share button alike; only the glyph tells them apart
    ClipShareState only_file = {};
    only_file.file = true;
    T(share_ready_kind(only_file, KIT_SECONDARY) == KIT_TINT && share_ready_kind(st, KIT_SECONDARY) == KIT_TINT);
    T(share_ready_kind(ClipShareState{}, KIT_SECONDARY) == KIT_SECONDARY);
    T(!strcmp(share_ready_icon(only_file), ICON_FILE) && !strcmp(share_ready_icon(st), ICON_LINK));
    T(!strcmp(share_ready_icon(ClipShareState{}), ICON_SHARE));
    // A slider drag near a tick lands on it: the reads limit's free 10 M, or a preset among `snaps`
    static const f32 snaps[] = {1, 7};
    T(kit_slider_snap(10.4f, 0.6f, 1, 100, 10, 0, 0) == 10 && kit_slider_snap(11, 0.6f, 1, 100, 10, 0, 0) == 11);
    T(kit_slider_snap(6.7f, 0.5f, 0, 30, -1e9f, snaps, 2) == 7 && kit_slider_snap(4, 0.5f, 0, 30, -1e9f, snaps, 2) == 4);
    T(kit_slider_snap(0.5f, 1, 2, 30, -1e9f, snaps, 2) == 0.5f); // a tick outside the range is none
    // How long a link lasts, as the Share menu names it
    {
        char t[24];
        link_hours_text(0, t, sizeof t);
        T(!strcmp(t, "Forever"));
        link_hours_text(168, t, sizeof t);
        T(!strcmp(t, "1 week"));
        link_hours_text(12 * 24, t, sizeof t);
        T(!strcmp(t, "12 days"));
        link_hours_text(2, t, sizeof t, true);
        T(!strcmp(t, "2h"));
        link_hours_text(6 * 720, t, sizeof t, true);
        T(!strcmp(t, "6m"));
        link_hours_text(8760, t, sizeof t, true);
        T(!strcmp(t, "1y"));
        // Typed lengths: a number and a unit letter, any case, spaces allowed; from 1h to LINK_HOURS_MAX
        T(link_length_parse("2h") == 2 && link_length_parse("3d") == 72 && link_length_parse("2w") == 336);
        T(link_length_parse("6m") == 6 * 720 && link_length_parse("1y") == 8760 && link_length_parse(" 3 D ") == 72);
        T(link_length_parse("1H") == 1 && link_length_parse("10y") == LINK_HOURS_MAX);
        T(!link_length_parse("0h") && !link_length_parse("11y") && !link_length_parse("") && !link_length_parse("3"));
        T(!link_length_parse("h") && !link_length_parse("3x") && !link_length_parse("3dd"));
        T(!link_length_parse("1.5d"));
        T(!link_length_parse("-2h") && !link_length_parse("99999999999h") && !link_length_parse("30 min"));
        static const i32 lengths[] = {2, 72, 336, 4320, 8760};
        for (i32 h : lengths) {
            link_hours_text(h, t, sizeof t, true);
            T(link_length_parse(t) == h); // what the field shows reads back the same
        }
        // When a link ends
        link_expiry_text(now_us(), 0, t, sizeof t);
        T(!strcmp(t, "Never expires"));
        char e[48];
        link_expiry_text(now_us(), 48, e, sizeof e);
        T(!strncmp(e, "Expires ", 8) && strchr(e, ','));
    }

    // The library's note shows the link glyph only for a link that went on the clipboard
    lib_note_link("clip");
    T(g_lib_note_link && !strcmp(g_lib_note, "Link copied: clip"));
    lib_note(false, "Copied %s, ready to paste", "clip");
    T(!g_lib_note_link);
    g_lib_note[0] = 0;
    // A link with nowhere to go says why where Share was pressed
    if (!r2_signed_in()) T(!strcmp(share_link_why_none(), "Sign in to Cloudflare to share links"));

    g_made = {};
    memcpy(g_r2.shares, keep_shares, sizeof keep_shares);
    g_r2.count = keep_count;
    g_r2.loaded = keep_loaded;
    DeleteFileW(path_join(g_app.paths.local_dir, L"made-shares.tsv").s);
    DeleteFileW(clip.s);
    DeleteFileW(copy.s);
    RemoveDirectoryW(g_app.paths.local_dir.s);
    g_app.paths = keep_paths;
    g_app.config.share_keep_days = keep_days;
}

// The library's side files (comments, tags, folders, favourites) are written whole or not at all.
// Names: a clip goes by its file name (a display name in names.txt is a session's alone), and another app's clip
// isn't renamed
TEST(test_lib_names)
{
    Library &lib = g_app.library;
    i32 count = g_name_count;
    NameNote note = g_names[0];
    g_names[0] = {0x1234, "Grand final"};
    g_name_count = 1;
    LibItem clip = {}, session = {};
    clip.key = session.key = 0x1234;
    clip.kind = LIB_CLIPS, session.kind = LIB_SESSIONS;
    lib_set_display_name(&clip);
    lib_set_display_name(&session);
    T(!clip.display_name[0] && !strcmp(session.display_name, "Grand final"));
    u64 key = lib.rename_key;
    lib.rename_key = 0;
    clip.dir = 1;
    lib_rename_start(clip);
    T(!lib.rename_key);
    clip.dir = 0;
    str_set(clip.name, "Rust 12-11 13-20");
    lib_rename_start(clip);
    T(lib.rename_key == 0x1234 && !lib.rename_display_name && !strcmp(lib.rename_buf, "Rust 12-11 13-20"));
    lib.rename_key = key;
    g_names[0] = note;
    g_name_count = count;
}

TEST(test_lib_side_files)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-side-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    Path comments = path_join(g_app.paths.config_dir, L"comments.txt"), tags = path_join(g_app.paths.config_dir, L"tags.txt");
    lib_comment_put(0x1234, "a.mp4", "line one\nback\\slash");
    lib_tags_put(0x1234, "a.mp4", "ace,funny");
    T(lib_comments_save() && lib_tags_save());
    T(GetFileAttributesW(file_new_tmp(comments).s) == INVALID_FILE_ATTRIBUTES);
    lib_comments_load();
    lib_tags_load();
    T(!strcmp(lib_comment(0x1234), "line one\nback\\slash") && !strcmp(lib_tags(0x1234), "ace,funny"));
    // a save that can't write leaves the old file as it was
    CreateDirectoryW(file_new_tmp(comments).s, 0);
    lib_comment_put(0x1234, "a.mp4", "changed");
    T(!lib_comments_save());
    lib_comments_load();
    T(!strcmp(lib_comment(0x1234), "line one\nback\\slash"));
    RemoveDirectoryW(file_new_tmp(comments).s);
    lib_comment_put(0x1234, "", "");
    lib_tags_put(0x1234, "", "");
    DeleteFileW(comments.s);
    DeleteFileW(tags.s);
    RemoveDirectoryW(g_app.paths.config_dir.s);
    g_app.paths = keep;
}

#include "tests/share.cpp"

// Removing Rekodr from Cloudflare, against a made-up account and bucket: what is Rekodr's goes, nothing else does.
static struct {
    char keys[16][64]; // the bucket's files
    i32  n;
    char log[64][200]; // the API's requests, "<method> <path>"
    i32  calls;
    const char *fail;  // a request whose path holds this answers 500, 0 = none
    bool bound;        // the Worker is bound to the bucket
    bool worker_gone, bucket_gone;
    char rules[512];   // the last lifecycle PUT's body
} g_rmf;

static u32 rm_s3_fake(const char *method, const char *where, const char *query, const char *, R2Progress *,
                      char *resp, i32 cap, char *etag, i32 etag_cap)
{
    if (cap) resp[0] = 0;
    if (etag_cap) etag[0] = 0;
    if (!strcmp(method, "GET") && !strcmp(query, "uploads=")) {
        if (cap) snprintf(resp, cap, "<ListMultipartUploadsResult></ListMultipartUploadsResult>");
        return 200;
    }
    if (!strcmp(method, "GET") && strstr(query, "list-type")) {
        if (g_rmf.bucket_gone) return 404;
        char prefix[64] = "";
        const char *p = strstr(query, "prefix=");
        if (p) str_set(prefix, p + 7);
        if (char *e = strstr(prefix, "%2F")) e[0] = '/', e[1] = 0;
        i32 max = atoi(strstr(query, "max-keys=") + 9), n = 0, at = 0;
        at += snprintf(resp + at, cap - at, "<ListBucketResult>");
        for (i32 i = 0; i < g_rmf.n && n < max; i++)
            if (starts_with(g_rmf.keys[i], prefix)) {
                at += snprintf(resp + at, cap - at, "<Contents><Key>%s</Key></Contents>", g_rmf.keys[i]);
                n++;
            }
        snprintf(resp + at, cap - at, "</ListBucketResult>");
        return 200;
    }
    i32 at = -1;
    for (i32 i = 0; i < g_rmf.n; i++)
        if (!strcmp(g_rmf.keys[i], where)) at = i;
    if (!strcmp(method, "DELETE")) {
        if (at >= 0) memmove(g_rmf.keys[at], g_rmf.keys[at + 1], sizeof g_rmf.keys[0] * (--g_rmf.n - at));
        return 204;
    }
    if (!strcmp(method, "GET")) {
        if (at < 0) return 404;
        if (cap) snprintf(resp, cap, "clip bytes");
        return 200;
    }
    return 500;
}

static u32 rm_api_fake(const char *method, const char *where, const char *body, char *resp, i32 cap)
{
    const char *path = strstr(where, "/client/v4");
    path = path ? path + 10 : where;
    if (g_rmf.calls < COUNT(g_rmf.log)) snprintf(g_rmf.log[g_rmf.calls++], sizeof g_rmf.log[0], "%s %s", method, path);
    resp[0] = 0;
    if (g_rmf.fail && strstr(path, g_rmf.fail)) return 500;
    auto is = [&](const char *m, const char *p) { return !strcmp(method, m) && !strcmp(path, p); };
    if (is("GET", "/user/tokens/verify")) {
        snprintf(resp, cap, "{\"result\":{\"id\":\"key\",\"status\":\"active\"},\"success\":true}");
    } else if (is("GET", "/accounts/acct/workers/scripts/rekodr/settings")) {
        if (g_rmf.worker_gone) return 404;
        snprintf(resp, cap, "{\"result\":{\"bindings\":[{\"type\":\"r2_bucket\",\"name\":\"BUCKET\",\"bucket_name\":"
                 "\"%s\"}]}}", g_rmf.bound ? "bucket" : "theirs");
    } else if (is("GET", "/accounts/acct/workers/domains?service=rekodr")) {
        snprintf(resp, cap, "{\"result\":[{\"id\":\"d1\",\"hostname\":\"clips.example\",\"service\":\"rekodr\"},"
                 "{\"id\":\"d2\",\"hostname\":\"shop.example\",\"service\":\"shop\"}]}");
    } else if (is("DELETE", "/accounts/acct/workers/scripts/rekodr?force=true")) {
        g_rmf.worker_gone = true;
    } else if (is("DELETE", "/accounts/acct/r2/buckets/bucket")) {
        g_rmf.bucket_gone = true;
    } else if (is("GET", "/accounts/acct/r2/buckets/bucket/lifecycle")) {
        snprintf(resp, cap, "{\"result\":{\"rules\":[{\"id\":\"%s\",\"enabled\":true},{\"id\":\"theirs\",\"enabled\":"
                 "true}]}}", R2_RULE_ID);
    } else if (is("PUT", "/accounts/acct/r2/buckets/bucket/lifecycle")) {
        str_set(g_rmf.rules, body);
    } else if (is("GET", "/accounts/acct/alerting/v3/policies")) {
        snprintf(resp, cap, "{\"result\":[{\"id\":\"a1\",\"name\":\"%s\",\"description\":\"%s\"},{\"id\":\"a2\","
                 "\"name\":\"Default\",\"description\":\"$10\"},{\"id\":\"a3\",\"name\":\"%s\",\"description\":"
                 "\"My own\"}]}", R2_ALERT_NAME, R2_ALERT_DESC, R2_ALERT_NAME);
    } else if (is("POST", "/user/tokens")) { // the budget alert's token, made for the alert step
        snprintf(resp, cap, "{\"result\":{\"id\":\"alert\",\"value\":\"alert-token\"},\"success\":true}");
    } else if (is("GET", "/user/tokens?per_page=100")) {
        snprintf(resp, cap, "{\"result\":[{\"id\":\"key\",\"name\":\"Rekodr (bucket)\"},{\"id\":\"old\",\"name\":"
                 "\"Rekodr (bucket)\"},{\"id\":\"t2\",\"name\":\"rekodr-batch\"},{\"id\":\"t3\",\"name\":"
                 "\"Rekodr (other)\"}]}");
    } else if (strcmp(method, "DELETE")) return 404;
    if (!resp[0]) snprintf(resp, cap, "{\"success\":true}");
    return 200;
}

static i32 rm_calls(const char *line)
{
    i32 n = 0;
    for (i32 i = 0; i < g_rmf.calls; i++) n += !strcmp(g_rmf.log[i], line);
    return n;
}

// The address window's calls: Cloudflare renames the subdomain, or says the name is taken.
static bool g_addr_taken;
static char g_addr_body[128];
static u32 addr_api_fake(const char *method, const char *where, const char *body, char *resp, i32 cap)
{
    if (strcmp(method, "PUT") || !strstr(where, "/accounts/acct/workers/subdomain")) return 404;
    str_set(g_addr_body, body ? body : "");
    if (!g_r2_fake_rename) { // a move without allow-rename: refused, the way Cloudflare does
        snprintf(resp, cap, "{\"success\":false,\"errors\":[{\"code\":10032,\"message\":\"Subdomain already "
                 "set\"}]}");
        return 409;
    }
    if (g_addr_taken) {
        snprintf(resp, cap, "{\"success\":false,\"errors\":[{\"code\":10031,\"message\":\"Your requested subdomain "
                 "is not available\"}]}");
        return 403;
    }
    snprintf(resp, cap, "{\"success\":true,\"result\":{\"subdomain\":\"new-name\"}}");
    return 200;
}

// The Worker step's calls, in order (each "METHOD what"): the account's subdomain, made when it has none, comes before
// the Worker; Cloudflare refuses to make one when g_wsub_refuse.
static bool g_wsub_refuse;
static char g_wsub_log[32][48];
static i32 g_wsub_calls;
static i32 wsub_find(const char *line)
{
    for (i32 i = 0; i < g_wsub_calls; i++)
        if (!strcmp(g_wsub_log[i], line)) return i;
    return -1;
}
static u32 wsub_api_fake(const char *method, const char *where, const char *, char *resp, i32 cap)
{
    const char *what = strstr(where, "/workers/subdomain")             ? "subdomain"
                       : strstr(where, "/workers/scripts/rekodr/subdomain") ? "address"
                       : strstr(where, "/workers/scripts/rekodr")      ? "worker"
                                                                       : "other";
    if (g_wsub_calls < 32) snprintf(g_wsub_log[g_wsub_calls++], 48, "%s %s", method, what);
    if (!strcmp(what, "subdomain") && !strcmp(method, "GET")) {
        snprintf(resp, cap, "{\"success\":false,\"errors\":[{\"code\":10007,\"message\":\"Not found\"}]}");
        return 404;
    }
    if (!strcmp(what, "subdomain")) {
        if (g_wsub_refuse) {
            snprintf(resp, cap, "{\"success\":false,\"errors\":[{\"code\":10000,\"message\":\"Authentication "
                     "error\"}]}");
            return 403;
        }
        snprintf(resp, cap, "{\"success\":true,\"result\":{\"subdomain\":\"made1\"}}");
        return 200;
    }
    if (strcmp(what, "other")) {
        snprintf(resp, cap, "{\"success\":true,\"result\":{}}");
        return 200;
    }
    snprintf(resp, cap, "{\"success\":false,\"errors\":[{\"code\":10000,\"message\":\"Not here\"}]}");
    return 404;
}

TEST(test_r2_worker_subdomain)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-wsub-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    R2Status was = g_r2.status;
    bool keep_retry = g_r2.retry;
    R2Address keep_address = g_r2.address;
    r2_api_fake = wsub_api_fake;
    static R2Conf c;
    c = {};
    str_set(c.account, "acct");
    str_set(c.bucket, "rekodr");

    // An account with no subdomain: it's made, then the Worker goes up and gets its address there
    g_wsub_calls = 0;
    g_wsub_refuse = false;
    T(r2_worker_setup(&c, "token"));
    i32 made = wsub_find("PUT subdomain"), worker = wsub_find("PUT worker");
    T(wsub_find("GET subdomain") == 0 && made > 0 && worker > made && wsub_find("POST address") > worker);
    T(!strcmp(c.public_url, "https://rekodr.made1.workers.dev"));

    // Cloudflare won't make one: no Worker, one try, and the status says to open Workers in
    // the dashboard, links there, and the quiet check tries once more
    g_wsub_calls = 0;
    g_wsub_refuse = true;
    g_r2.retry = false;
    c.public_url[0] = 0;
    T(!r2_worker_setup(&c, "token"));
    T(wsub_find("PUT worker") < 0 && g_wsub_calls == 2 && g_r2.status.state == R2_SETUP_FAILED && g_r2.retry);
    T(strstr(g_r2.status.text, "workers.dev") &&
      !strcmp(g_r2.status.fix, "https://dash.cloudflare.com/acct/workers-and-pages"));
    // A new status drops the link
    r2_set_status(R2_SETUP_BUSY, "Testing...");
    T(!g_r2.status.fix[0]);

    // The page moves on only while a setup past R2 is busy; then it ends in toasts, not the address window
    g_r2.status = {};
    g_r2.status.state = R2_SETUP_BUSY;
    g_r2.background = false;
    T(!r2_setup_background() && !g_r2.background);
    g_r2.status.r2_on = true;
    T(r2_setup_background() && g_r2.background);
    g_r2.address = {};
    str_set(g_r2.address.sub, "made1");
    r2_set_status(R2_SETUP_OK, "Ready");
    T(!g_r2.status.r2_on);
    r2_setup_end(false);
    T(!g_r2.background && !g_r2.address.ask);
    r2_setup_end(false);
    T(g_r2.address.ask);

    r2_api_fake = 0;
    g_r2.status = was;
    g_r2.retry = keep_retry;
    g_r2.address = keep_address;
    DeleteFileW(path_join(g_app.paths.config_dir, L"worker.txt").s);
    DeleteFileW(path_join(g_app.paths.config_dir, L"count.txt").s);
    RemoveDirectoryW(g_app.paths.config_dir.s);
    g_app.paths = keep;
}

// A new Worker whose address gives no answer yet (here nothing listens at it): the setup isn't failed but starting up,
// its probe runs again later with longer waits, and a stopped setup ends the checks.
TEST(test_r2_warm)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-warm-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    Path mark = path_join(g_app.paths.config_dir, L"page-starting.txt");
    R2Status was = g_r2.status;
    R2Address keep_address = g_r2.address;
    r2_net_fake = [](const char *method, const char *, const char *, const char *, R2Progress *, char *resp, i32 cap,
                     char *, i32) -> u32 {
        if (cap) resp[0] = 0;
        return strcmp(method, "DELETE") ? 200 : 204;
    };
    static R2Conf c;
    c = {};
    str_set(c.account, "acct");
    str_set(c.bucket, "rekodr");
    str_set(c.secret, "k");
    // No answer at once: a connect to 0.0.0.0 fails straight away, one to a closed port here only after 2 s
    str_set(c.public_url, "https://0.0.0.0");
    g_r2.warm = {};
    g_r2.status = {};
    g_r2.status.state = R2_SETUP_BUSY;
    i64 t0 = now_us();
    r2_run_probe(c, false);
    T(g_r2.status.state == R2_SETUP_STARTING && !strcmp(g_r2.status.text, "Starting up your clip page..."));
    T(GetFileAttributesW(mark.s) != INVALID_FILE_ATTRIBUTES && g_r2.warm.wait_s == 15);
    T(g_r2.warm.next_us >= t0 + 15000000ll && g_r2.warm.until_us >= t0 + 1800ll * 1000000);
    // Its setup ends without a toast or the address window: the check says when it's ready
    g_r2.background = true;
    g_r2.address = {};
    str_set(g_r2.address.sub, "made1");
    r2_setup_end(false);
    T(!g_r2.background && !g_r2.address.ask);
    // Checked again: still nothing, so the next wait is twice as long; up to 5 minutes, and none past the 30
    R2Task w = {};
    w.kind = R2_T_WARM;
    w.conf = c;
    g_r2.warm.running = true;
    r2_run_warm(w);
    T(g_r2.status.state == R2_SETUP_STARTING && g_r2.warm.wait_s == 30 && !g_r2.warm.running);
    g_r2.warm.wait_s = 300;
    r2_warm_later();
    T(g_r2.warm.wait_s == 300 && g_r2.warm.next_us);
    g_r2.warm.until_us = now_us() - 1;
    r2_warm_later();
    T(!g_r2.warm.next_us);
    // Only while starting up
    g_r2.status.state = R2_SETUP_FAILED;
    g_r2.warm.running = true;
    r2_run_warm(w);
    T(g_r2.status.state == R2_SETUP_FAILED && !g_r2.warm.running);
    r2_warm_mark(false);
    T(GetFileAttributesW(mark.s) == INVALID_FILE_ATTRIBUTES && !g_r2.warm.until_us && !g_r2.warm.next_us);

    r2_net_fake = 0;
    g_r2.warm = {};
    g_r2.status = was;
    g_r2.address = keep_address;
    RemoveDirectoryW(g_app.paths.config_dir.s);
    g_app.paths = keep;
}

// This PC's upload key: joined with the sign-in (the key before named for the Worker to drop), and dropped
static i32 join_calls;
static char join_body[512];
static bool join_dropped;
TEST(test_r2_join)
{
    join_calls = 0;
    join_body[0] = 0;
    r2_api_fake = [](const char *method, const char *where, const char *body, char *resp, i32 cap) -> u32 {
        join_calls++;
        if (!strcmp(method, "POST") && !strcmp(where, "rekodr.player.workers.dev/_join")) {
            str_set(join_body, body ? body : "");
            snprintf(resp, cap, "{\"key\":\"%064d\",\"id\":\"0123456789abcdef\"}", 7);
            return 200;
        }
        if (!strcmp(method, "DELETE") && !strcmp(where, "rekodr.player.workers.dev/_keys/me")) return 204;
        if (!strcmp(method, "DELETE") && !strcmp(where, "rekodr.player.workers.dev/_keys/0123456789abcdef")) {
            join_dropped = true;
            return 204;
        }
        if (!strcmp(method, "GET") && !strcmp(where, "rekodr.player.workers.dev/_keys")) {
            snprintf(resp, cap, "{\"keys\":[{\"id\":\"aaaaaaaaaaaaaaaa\",\"name\":\"Desk\",\"at\":1,\"used\":"
                     "\"2026-12-16\",\"me\":true}%s]}", join_dropped ? "" : ",{\"id\":\"0123456789abcdef\",\"name\":"
                     "\"Laptop\",\"at\":2,\"used\":\"2026-11-02\",\"me\":false}");
            return 200;
        }
        return 404;
    };
    char keep_access[2048];
    str_set(keep_access, g_r2.access);
    i64 keep_until = g_r2.access_until_us;
    str_set(g_r2.access, "signin-access");
    g_r2.access_until_us = now_us() + 3600ll * 1000000;
    R2Conf c = {};
    str_set(c.public_url, "https://rekodr.player.workers.dev");
    r2_key_store("b");
    r2_key_renew(); // setup: the key goes, its SHA-256 kept for the join
    char got[72];
    T(!r2_key_get(got, sizeof got) && !strcmp(g_r2.key_old,
                                              "3e23e8160039594a33894f6564e1b1348bbd7a0088d42c4acb73eeaed59c009d"));
    T(r2_join(&c) == 200 && strlen(c.secret) == 64 && r2_key_get(got, sizeof got) && !strcmp(got, c.secret));
    T(strstr(join_body, "\"old\":\"3e23e8160039594a33894f6564e1b1348bbd7a0088d42c4acb73eeaed59c009d\"") &&
      strstr(join_body, "\"name\":\"") && !g_r2.key_old[0]);
    // The PCs sharing, read from the Worker; another PC's key dropped from here
    join_dropped = false;
    R2Task kt = {};
    kt.kind = R2_T_KEYS;
    kt.conf = c;
    r2_run_keys(kt);
    T(g_r2.pcs_state == 2 && g_r2.pc_count == 2 && g_r2.pcs[0].me && !strcmp(g_r2.pcs[0].name, "Desk") &&
      !g_r2.pcs[1].me && !strcmp(g_r2.pcs[1].id, "0123456789abcdef") && !strcmp(g_r2.pcs[1].used, "2026-11-02"));
    str_set(kt.key, "0123456789abcdef");
    r2_run_keys(kt);
    T(join_dropped && g_r2.pc_count == 1 && g_r2.pcs[0].me);
    kt.conf.secret[0] = 0;
    r2_run_keys(kt);
    T(g_r2.pcs_state == -1 && g_r2.pc_count == 0); // no key here: nothing to read with
    g_r2.pcs_state = 0;
    // Dropped at the Worker and here
    i32 before = join_calls;
    r2_key_drop(c.public_url);
    T(join_calls == before + 1 && !r2_key_get(got, sizeof got));
    // No sign-in: no join
    g_r2.access[0] = 0;
    g_r2.access_until_us = 0;
    if (!r2_token_get(got, sizeof got)) T(r2_join(&c) == 401);
    r2_api_fake = 0;
    str_set(g_r2.access, keep_access);
    g_r2.access_until_us = keep_until;
}

static bool join_sub_read; // the join sign-in's token reads the workers.dev address

TEST(test_r2_join_signin)
{
    r2_api_fake = [](const char *method, const char *where, const char *body, char *resp, i32 cap) -> u32 {
        (void)body;
        if (!strcmp(method, "GET") && !strcmp(where, "api.cloudflare.com/client/v4/accounts?per_page=50")) {
            snprintf(resp, cap, "{\"result\":[{\"id\":\"other\",\"name\":\"B\"},{\"id\":\"acct1\","
                     "\"name\":\"A\"}],\"success\":true}");
            return 200;
        }
        if (!strcmp(method, "GET") && !strcmp(where, "api.cloudflare.com/client/v4/accounts/acct1/workers/subdomain")) {
            if (!join_sub_read) return 403;
            snprintf(resp, cap, "{\"result\":{\"subdomain\":\"player\"},\"success\":true}");
            return 200;
        }
        if (!strcmp(method, "POST") && !strcmp(where, "rekodr.player.workers.dev/_join")) {
            snprintf(resp, cap, "{\"key\":\"%064d\",\"id\":\"0123456789abcdef\",\"bucket\":\"clips\"}", 9);
            return 200;
        }
        return 404;
    };
    R2Task t = {};
    t.kind = R2_T_SIGNIN;
    t.join = true;
    str_set(t.conf.account, "acct1");
    // The token can't read where the Worker is: a full sign-in follows, nothing kept
    join_sub_read = false;
    char got[72];
    r2_key_store("");
    T(!r2_join_signin(t, "narrow-token") && !r2_key_get(got, sizeof got));
    // It can: the PC joins, with the account, address and bucket the Worker names
    join_sub_read = true;
    T(r2_join_signin(t, "narrow-token") && r2_key_get(got, sizeof got) && strlen(got) == 64 && r2_has_key());
    AcquireSRWLockShared(&g_r2.lock);
    R2Conf f = g_r2.found;
    ReleaseSRWLockShared(&g_r2.lock);
    T(!strcmp(f.account, "acct1") && !strcmp(f.bucket, "clips") &&
      !strcmp(f.public_url, "https://rekodr.player.workers.dev") && !f.secret[0]);
    r2_key_store("");
    T(!r2_has_key());
    r2_api_fake = 0;
    g_r2.found = {};
    r2_set_status(R2_SETUP_IDLE, "");
}

TEST(test_r2_keyless)
{
    Config &c = g_app.config;
    static Config keep;
    keep = c;
    str_set(c.r2_account, "acct1");
    str_set(c.r2_bucket, "clips");
    str_set(c.r2_public_url, "https://rekodr.player.workers.dev");
    r2_set_status(R2_SETUP_IDLE, "");
    // Set up with a full sign-in, no upload key: Sign in again, and links say why
    r2_key_store("");
    r2_token_store("refresh");
    T(r2_keyless() && r2_status().state == R2_SETUP_LOST && !strcmp(r2_status().text, R2_KEYLESS));
    T(r2_bucket_refuses() == R2_KEYLESS);
    r2_key_store("k");
    T(!r2_keyless() && r2_status().state != R2_SETUP_LOST);
    // A PC that joined keeps no sign-in: it isn't one
    r2_key_store("");
    r2_token_store("");
    T(!r2_keyless());
    // Setup: an API token kept under r2 goes
    char got[72];
    T(r2_cred_put(L"r2", "old-token") && r2_cred_get(L"r2", got, sizeof got));
    r2_cred_tidy();
    T(!r2_cred_get(L"r2", got, sizeof got));
    c = keep;
}

TEST(test_r2_address)
{
    T(r2_subdomain_valid("my-clips") && r2_subdomain_valid("a") && r2_subdomain_valid("x1-2"));
    T(!r2_subdomain_valid("") && !r2_subdomain_valid("-a") && !r2_subdomain_valid("a-") &&
      !r2_subdomain_valid("My") && !r2_subdomain_valid("a.b") && !r2_subdomain_valid("a b"));
    char long64[65];
    memset(long64, 'a', 64);
    long64[64] = 0;
    T(!r2_subdomain_valid(long64) && r2_subdomain_valid(long64 + 1));
    T(r2_parse_other_workers("{\"result\":[{\"id\":\"rekodr\"},{\"id\":\"shop\"},{\"id\":\"blog\"}]}") == 2);
    T(r2_parse_other_workers("{\"result\":[{\"id\":\"rekodr\"}]}") == 0);
    T(r2_parse_other_workers("{\"result\":[]}") == 0);
    // A made-up name starts the address window empty; a picked one is kept
    for (i32 i = 0; i < 20; i++) {
        char made[11] = {};
        r2_new_subdomain(made);
        T(r2_subdomain_valid(made) && r2_subdomain_random(made));
    }
    T(r2_subdomain_random("jgzu6gi1pa") && !r2_subdomain_random("my-clips") && !r2_subdomain_random("calvinclip") &&
      !r2_subdomain_random("9gzu6gi1pa") && !r2_subdomain_random("jgzu-gi1p1"));
    // Free names to offer for a taken one: the usual endings, then digits, all valid and within 63 letters
    {
        char ideas[7][64];
        i32 n = r2_name_ideas("legend", ideas, 7, 4207);
        T(n == 7 && !strcmp(ideas[0], "legend-clips") && !strcmp(ideas[1], "legendclips") &&
          !strcmp(ideas[2], "legend-gg") && !strcmp(ideas[3], "legend-tv") && !strcmp(ideas[4], "legend-plays") &&
          !strcmp(ideas[5], "legend-07") && !strcmp(ideas[6], "legend-042"));
        T(r2_name_ideas("legend", ideas, 3, 1) == 3);
        char long60[61];
        memset(long60, 'a', 60);
        long60[60] = 0;
        n = r2_name_ideas(long60, ideas, 7, 1);
        T(n == 3 && !strcmp(ideas[0] + 60, "-gg") && !strcmp(ideas[1] + 60, "-tv") && !strcmp(ideas[2] + 60, "-01"));
    }
    // A screenshot's made-up check covers its own name only: another name typed is looked up
    r2_name_fake("legend27", R2_NAME_FREE);
    T(r2_name_faked("legend27") && !r2_name_faked("calvbot") && r2_name_check("legend27").state == R2_NAME_FREE);
    g_r2_name_fake[0] = 0;
    T(!strcmp(r2_link_name("https://rekodr.my-clips.workers.dev"), "my-clips"));
    T(!r2_link_name("https://clips.example")[0] && !r2_link_name("https://rekodr..workers.dev")[0] &&
      !r2_link_name("https://rekodr.a.workers.dev/x")[0]);

    char why[160];
    T(!r2_address_why(403, "{\"errors\":[{\"code\":10031,\"message\":\"x\"}]}", why, sizeof why) &&
      !strcmp(why, "That name is taken. Try another."));
    // A 409 is a move Cloudflare refused, not a taken name
    T(r2_address_why(409, "{\"errors\":[{\"code\":10032,\"message\":\"Subdomain already set\"}]}", why, sizeof why));
    T(!strcmp(why, "Couldn't save the name. Try again."));
    T(!r2_address_why(400, "{\"errors\":[{\"code\":1,\"message\":\"This subdomain is unavailable\"}]}", why,
                      sizeof why));
    T(!strcmp(why, "That name is taken. Try another."));
    // Cloudflare's own words go to the log only
    T(r2_address_why(400, "{\"errors\":[{\"code\":1,\"message\":\"Missing X-Auth-Key\"}]}", why, sizeof why));
    T(!strcmp(why, "Couldn't save the name. Try again."));
    T(r2_address_why(0, "", why, sizeof why) && !strcmp(why, "Couldn't reach Cloudflare. Try again."));

    Config c = {};
    str_set(c.r2_public_url, "https://rekodr.old-name.workers.dev");
    r2_address_apply(c, "new-name");
    T(!strcmp(c.r2_public_url, "https://rekodr.new-name.workers.dev"));
    str_set(c.r2_public_url, "https://clips.example");
    r2_address_apply(c, "new-name");
    T(!strcmp(c.r2_public_url, "https://clips.example"));

    R2Address keep = g_r2.address;
    r2_api_fake = addr_api_fake;
    static R2Task t;
    t = {};
    str_set(t.conf.account, "acct");
    str_set(t.key, "new-name");
    g_r2.address = {};
    g_r2.address.ask = true;
    str_set(g_r2.address.sub, "first-last");
    g_addr_taken = true;
    r2_run_address(t);
    T(g_r2.address.state == R2_ADDR_FAILED && g_r2.address.ask && !strcmp(g_r2.address.sub, "first-last"));
    T(!strcmp(g_r2.address.why, "That name is taken. Try another.") && !g_r2.address.retry);
    T(!strcmp(g_addr_body, "{\"subdomain\":\"new-name\"}"));
    g_addr_taken = false;
    str_set(g_r2.address.want, "new-name");
    r2_run_address(t); // the rename moves the account's name: it goes with allow-rename
    T(g_r2.address.state == R2_ADDR_IDLE && !g_r2.address.ask && !strcmp(g_r2.address.sub, "new-name") &&
      !g_r2.address.why[0] && !g_r2.address.want[0]);
    // A rename waits for a sign-in: its run renames with the sign-in's token and clears the change
    u8 keep_wjobs = g_r2.wjobs;
    g_r2.address = {};
    g_r2.address.state = R2_ADDR_SAVING;
    str_set(g_r2.address.sub, "first-last");
    g_r2.wjobs = R2_WJ_RENAME;
    g_r2.wsigning = true;
    str_set(g_r2.wname, "new-name");
    r2_run_wjobs(t, "sign-in-token");
    T(!g_r2.wjobs && !g_r2.wsigning && !g_r2.wwhy[0] && g_r2.address.state == R2_ADDR_IDLE &&
      !strcmp(g_r2.address.sub, "new-name"));
    // A sign-in for it that fails says why in the address window
    g_r2.wjobs = R2_WJ_RENAME;
    g_r2.wsigning = true;
    g_r2.address.state = R2_ADDR_SAVING;
    r2_wjob_failed("The sign-in was cancelled");
    T(!g_r2.wjobs && !g_r2.wsigning && g_r2.address.state == R2_ADDR_FAILED &&
      !strcmp(g_r2.address.why, "The sign-in was cancelled"));
    g_r2.wjobs = keep_wjobs;
    g_r2.wwhy[0] = 0;

    // A name picked in setup and refused: the window asks again, as Change link name with that name, saying why
    g_r2.address = {};
    r2_pick_refused(409, "{\"errors\":[{\"code\":10032,\"message\":\"Subdomain already set\"}]}", "calvbot",
                    "jgzu6gi1pa");
    T(g_r2.address.ask && g_r2.address.change && !g_r2.address.pick && g_r2.address.state == R2_ADDR_FAILED);
    T(!strcmp(g_r2.address.want, "calvbot") && !strcmp(g_r2.address.sub, "jgzu6gi1pa") && g_r2.address.retry &&
      !strcmp(g_r2.address.why, "Couldn't save the name. Try again."));
    r2_address_ask(false);
    T(!g_r2.address.ask && !g_r2.address.want[0]);
    r2_api_fake = 0;

    // Setup's name window cancelled: closed, the page back to idle, and the setup still running says nothing more
    // until it stops at the name
    R2Status was_status = g_r2.status;
    g_r2.address = {};
    g_r2.address.ask = g_r2.address.pick = true;
    g_r2.status.state = R2_SETUP_BUSY;
    r2_address_drop();
    T(!g_r2.address.ask && !g_r2.address.pick && g_r2.address.dropped && g_r2.status.state == R2_SETUP_IDLE);
    r2_set_status(R2_SETUP_BUSY, "Making the bucket...");
    T(g_r2.status.state == R2_SETUP_IDLE && !g_r2.status.text[0]);
    r2_set_status(R2_SETUP_FAILED, "Couldn't reach Cloudflare");
    T(g_r2.status.state == R2_SETUP_FAILED);
    g_r2.status = was_status;
    g_r2.address = keep;

    // R2 turned off on the account: its own state, so the page that says so shows
    R2Status was = g_r2.status;
    r2_cf_fail(403, "{\"errors\":[{\"code\":10042,\"message\":\"Please enable R2 through the Cloudflare "
               "Dashboard.\"}]}", "making the bucket");
    T(g_r2.status.state == R2_SETUP_R2_OFF);
    r2_cf_fail(403, "{\"errors\":[{\"code\":10000,\"message\":\"Authentication error\"}]}", "making the bucket");
    T(g_r2.status.state == R2_SETUP_FAILED);

    // While it's off, the check lists one bucket with the sign-in's access token and changes nothing; once R2 answers,
    // the sign-in carries on from "R2 is on" (here to an account list Cloudflare refuses)
    char keep_access[sizeof g_r2.access];
    memcpy(keep_access, g_r2.access, sizeof keep_access);
    i64 keep_until = g_r2.access_until_us;
    str_set(g_r2.access, "test-access");
    g_r2.access_until_us = now_us() + 3600ll * 1000000;
    g_r2.status = {};
    g_r2.status.state = R2_SETUP_R2_OFF;
    str_set(g_r2.status.account, "0123abcd");
    static i32 check_calls;
    static bool r2_on;
    check_calls = 0;
    r2_on = false;
    r2_api_fake = [](const char *method, const char *where, const char *, char *resp, i32 cap) -> u32 {
        check_calls++;
        if (strstr(where, "/accounts/0123abcd/r2/buckets?per_page=1") && !strcmp(method, "GET")) {
            if (r2_on) {
                snprintf(resp, cap, "{\"success\":true,\"result\":{\"buckets\":[]}}");
                return 200;
            }
            snprintf(resp, cap, "{\"success\":false,\"errors\":[{\"code\":10042,\"message\":\"Please enable R2\"}]}");
            return 403;
        }
        snprintf(resp, cap, "{\"success\":false,\"errors\":[{\"code\":10000,\"message\":\"Authentication error\"}]}");
        return 403;
    };
    R2Task check = {};
    check.kind = R2_T_R2CHECK;
    g_r2_off_checking = 1;
    r2_run_r2_check(check);
    T(check_calls == 1 && g_r2.status.state == R2_SETUP_R2_OFF && !g_r2_off_checking);
    r2_on = true;
    g_r2_off_checking = 1;
    r2_run_r2_check(check);
    T(check_calls == 3 && g_r2.status.state == R2_SETUP_FAILED && !g_r2_off_checking);
    // With R2 on already, or no account yet, it calls nothing
    r2_run_r2_check(check);
    g_r2.status = {};
    g_r2.status.state = R2_SETUP_R2_OFF;
    r2_run_r2_check(check);
    T(check_calls == 3 && g_r2.status.state == R2_SETUP_R2_OFF);

    // The quiet check, from a start with no status: it finds the account, then R2 off only sets the status; once R2 is
    // on it sets up (here to the refused account list again)
    r2_api_fake = [](const char *method, const char *where, const char *, char *resp, i32 cap) -> u32 {
        check_calls++;
        if (strstr(where, "/accounts?per_page=50") && check_calls < 4 + 2) {
            snprintf(resp, cap, "{\"success\":true,\"result\":[{\"id\":\"0123abcd\",\"name\":\"Test\"}]}");
            return 200;
        }
        if (strstr(where, "/accounts/0123abcd/r2/buckets?per_page=1") && !strcmp(method, "GET")) {
            if (r2_on) {
                snprintf(resp, cap, "{\"success\":true,\"result\":{\"buckets\":[]}}");
                return 200;
            }
            snprintf(resp, cap, "{\"success\":false,\"errors\":[{\"code\":10042,\"message\":\"Please enable R2\"}]}");
            return 403;
        }
        snprintf(resp, cap, "{\"success\":false,\"errors\":[{\"code\":10000,\"message\":\"Authentication error\"}]}");
        return 403;
    };
    R2Task quiet = {};
    quiet.kind = R2_T_R2CHECK;
    quiet.quiet = true;
    r2_on = false;
    check_calls = 3;
    g_r2.status = {};
    r2_run_r2_check(quiet);
    T(check_calls == 5 && g_r2.status.state == R2_SETUP_R2_OFF && !strcmp(g_r2.status.account, "0123abcd"));
    r2_on = true;
    r2_run_r2_check(quiet);
    T(check_calls == 7 && g_r2.status.state == R2_SETUP_FAILED);
    // Never over a status that isn't idle or R2 off
    r2_run_r2_check(quiet);
    T(check_calls == 7);
    r2_api_fake = 0;
    memcpy(g_r2.access, keep_access, sizeof keep_access);
    g_r2.access_until_us = keep_until;
    g_r2.status = was;

    // Its dashboard link goes straight to R2's payment step, in the account when it is known
    R2Status off = {};
    char url[160];
    r2_dashboard_url(off, url, sizeof url);
    T(!strcmp(url, "https://dash.cloudflare.com/?to=/:account/r2/checkout/payment"));
    str_set(off.account, "0123abcd");
    r2_dashboard_url(off, url, sizeof url);
    T(!strcmp(url, "https://dash.cloudflare.com/0123abcd/r2/checkout/payment"));
}

TEST(test_r2_remove)
{
    wchar_t temp[MAX_PATH], home[MAX_PATH], keep_home[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-remove-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    // The sign-in's refresh token is read from a test home's own Credential Manager entry, which is empty
    bool had_home = GetEnvironmentVariableW(L"REKODR_HOME", keep_home, MAX_PATH) != 0;
    swprintf(home, MAX_PATH, L"%ls\\home", g_app.paths.config_dir.s);
    SetEnvironmentVariableW(L"REKODR_HOME", home);
    char keep_access[sizeof g_r2.access];
    memcpy(keep_access, g_r2.access, sizeof keep_access);
    i64 keep_until = g_r2.access_until_us;
    str_set(g_r2.access, "bearer");
    g_r2.access_until_us = now_us() + 3600ll * 1000000;
    r2_net_fake = rm_s3_fake;
    r2_api_fake = rm_api_fake;
    g_r2.count = 0;
    g_r2.loaded = true;
    R2Task t = {};
    t.kind = R2_T_REMOVE;
    t.conf = {"acct", "key", "", "bucket", "https://clips.example"};
    str_set(t.token, "token");
    t.file = path_join(g_app.paths.config_dir, L"Cloudflare");
    auto bucket = [](const char *k0, const char *k1 = 0, const char *k2 = 0, const char *k3 = 0, const char *k4 = 0) {
        g_rmf = {};
        g_rmf.bound = true;
        const char *keys[] = {k0, k1, k2, k3, k4};
        for (const char *k : keys)
            if (k) str_set(g_rmf.keys[g_rmf.n++], k);
    };
    auto start = [&](bool save) {
        g_r2.removal = {};
        g_r2.removal_read = true;
        r2_removing_mark(save ? R2_RM_SAVE : R2_RM_FILES, save, false);
    };

    // A bucket Rekodr made: everything of Rekodr's goes, the bucket too, and a clip not on this PC is saved first
    bucket(R2_MARKER_KEY, "rekodr/a/clip.mp4", "rekodr/a/social.mp4", "rekodr/a", ".rekodr-lock");
    R2Share s = {};
    s.host = HOST_R2;
    str_set(s.key, "rekodr/a/clip.mp4");
    str_set(s.title, "Ace: clutch?");
    s.uploaded_us = 1;
    s.bytes = 10;
    g_r2.shares[g_r2.count++] = s;
    i32 links = 0;
    i64 bytes = 0;
    bool unsaved = false;
    r2_remove_preview(&links, &bytes, &unsaved);
    T(links == 1 && bytes == 10 && unsaved);
    start(true);
    T(r2_run_remove(t) && g_r2.removal.state == R2_RM_DONE && !g_r2.removal.left[0]);
    T(g_rmf.n == 0 && g_rmf.worker_gone && g_rmf.bucket_gone);
    T(rm_calls("DELETE /accounts/acct/workers/domains/d1") == 1);
    T(!rm_calls("DELETE /accounts/acct/workers/domains/d2"));
    T(rm_calls("DELETE /accounts/acct/alerting/v3/policies/a1") == 1);
    T(rm_calls("POST /user/tokens") == 1 && rm_calls("DELETE /user/tokens/alert") == 1); // its own token, then gone
    T(!rm_calls("DELETE /accounts/acct/alerting/v3/policies/a2"));
    T(!rm_calls("DELETE /accounts/acct/alerting/v3/policies/a3"));
    T(rm_calls("DELETE /user/tokens/key") == 1 && rm_calls("DELETE /user/tokens/old") == 1);
    T(!rm_calls("DELETE /user/tokens/t2") && !rm_calls("DELETE /user/tokens/t3"));
    T(!rm_calls("PUT /accounts/acct/r2/buckets/bucket/lifecycle"));
    T(GetFileAttributesW(r2_removing_file().s) == INVALID_FILE_ATTRIBUTES);
    {
        wchar_t name[300];
        r2_rm_name(s.title, s.uploaded_us, name, COUNT(name));
        Path saved = path_join(t.file, name);
        i64 n = 0;
        char *got = read_file(saved.s, &n);
        T(got && !strcmp(got, "clip bytes") && !wcschr(name, L':') && !wcschr(name, L'?'));
        free(got);
        DeleteFileW(saved.s);
        RemoveDirectoryW(t.file.s);
    }

    // A bucket with someone else's file and no marker: it stays, with its own lifecycle rule; only Rekodr's go
    bucket("rekodr/b/clip.mp4", "photos/cat.jpg");
    g_r2.count = 0;
    start(false);
    T(r2_run_remove(t) && g_r2.removal.state == R2_RM_DONE);
    T(g_rmf.n == 1 && !strcmp(g_rmf.keys[0], "photos/cat.jpg") && !g_rmf.bucket_gone);
    T(strstr(g_r2.removal.left, "The bucket bucket: it holds files that aren't Rekodr's"));
    T(strstr(g_rmf.rules, "\"theirs\"") && !strstr(g_rmf.rules, R2_RULE_ID));
    T(GetFileAttributesW(t.file.s) == INVALID_FILE_ATTRIBUTES); // nothing to save, no folder

    // Stopped at the alert: the steps before are done; Retry goes on there, not from the start
    bucket(R2_MARKER_KEY);
    g_rmf.fail = "/alerting/";
    start(false);
    T(!r2_run_remove(t) && g_r2.removal.state == R2_RM_STOPPED && g_r2.removal.step == R2_RM_ALERT);
    T(strstr(g_r2.removal.why, "500") && g_rmf.bucket_gone && rm_calls("DELETE /user/tokens/key") == 0);
    bool save = true, marked = false;
    T(r2_removing_step(&save, &marked) == R2_RM_ALERT && !save && marked);
    g_rmf.fail = 0;
    g_rmf.calls = 0;
    T(r2_run_remove(t) && g_r2.removal.state == R2_RM_DONE);
    T(!rm_calls("GET /accounts/acct/workers/scripts/rekodr/settings") && rm_calls("DELETE /user/tokens/key") == 1);

    // No marker, but setup made the bucket (made-bucket.txt): it goes, and so does the file
    bucket("rekodr/m/clip.mp4");
    r2_made_set("acct", "bucket");
    start(false);
    T(r2_run_remove(t) && g_rmf.bucket_gone && g_rmf.n == 0 && !g_r2.removal.left[0]);
    T(GetFileAttributesW(r2_made_file().s) == INVALID_FILE_ATTRIBUTES);
    // Made for another account or bucket: not this one
    bucket("rekodr/m/clip.mp4");
    r2_made_set("acct", "other");
    start(false);
    T(r2_run_remove(t) && !g_rmf.bucket_gone && strstr(g_r2.removal.left, "Rekodr didn't make it"));
    T(GetFileAttributesW(r2_made_file().s) == INVALID_FILE_ATTRIBUTES);

    // Setup's marker: written, and then the made-bucket file goes; one the bucket refused keeps the file
    bucket(R2_MARKER_KEY);
    g_rmf.n = 0;
    r2_made_set("acct", "bucket");
    T(r2_made_here("acct", "bucket") && !r2_made_here("acct", "other") && !r2_made_here("other", "bucket"));
    T(!r2_mark_bucket(t.conf) && r2_made_here("acct", "bucket"));
    r2_net_fake = net_fake;
    g_net = {};
    T(r2_mark_bucket(t.conf) && net_count("PUT rekodr/.made-by-rekodr?") == 1 && !r2_made_here("acct", "bucket"));
    g_net = {};
    r2_net_fake = rm_s3_fake;

    // A Worker of that name the bucket isn't bound to is the player's: it stays
    bucket(R2_MARKER_KEY);
    g_rmf.bound = false;
    start(false);
    T(r2_run_remove(t) && !g_rmf.worker_gone && strstr(g_r2.removal.left, "The Worker rekodr"));
    T(!rm_calls("DELETE /accounts/acct/workers/domains/d1"));

    // A key that isn't Rekodr's own any more: nothing is touched, and it asks for a new sign-in
    bucket(R2_MARKER_KEY, "rekodr/c/clip.mp4");
    t.conf.access[0] = 'x';
    start(false);
    T(!r2_run_remove(t) && g_r2.removal.state == R2_RM_STOPPED && !strcmp(g_r2.removal.why, R2_RM_SIGN_IN));
    T(g_rmf.n == 2 && g_rmf.calls == 1);
    t.conf.access[0] = 'k';

    // Sign out (the sign-out command, Options' Sign out) with no refresh token: the access token deletes the key
    {
        Config &c = g_app.config;
        char keep_acct[sizeof c.r2_account], keep_key[sizeof c.r2_access_key], keep_url[sizeof c.r2_public_url];
        str_set(keep_acct, c.r2_account);
        str_set(keep_key, c.r2_access_key);
        str_set(keep_url, c.r2_public_url);
        // No links' worker starts: the revoke the sign-out queues runs below, on this thread, while the fakes answer
        // (a worker outliving the test would send a later request to Cloudflare itself)
        HANDLE had_worker = g_r2.thread;
        if (!had_worker) g_r2.thread = (HANDLE)(intptr_t)-2;
        i32 keep_tasks = g_r2.task_count;
        Path keep_settings = g_app.paths.settings;
        g_app.paths.settings = path_join(g_app.paths.config_dir, L"settings.ini");
        str_set(c.r2_account, "acct");
        str_set(c.r2_access_key, "key");
        str_set(c.r2_public_url, "https://clips.example");
        g_rmf = {};
        r2_sign_out();
        if (had_worker) {
            for (i32 i = 0; i < 500 && !rm_calls("DELETE /user/tokens/key"); i++) Sleep(10);
        } else {
            for (i32 i = keep_tasks; i < g_r2.task_count; i++)
                if (g_r2.tasks[i].kind == R2_T_SIGNOUT) r2_revoke(g_r2.tasks[i].token, g_r2.tasks[i].conf.access);
            SecureZeroMemory(g_r2.tasks + keep_tasks, (g_r2.task_count - keep_tasks) * sizeof g_r2.tasks[0]);
            g_r2.task_count = keep_tasks;
        }
        T(rm_calls("DELETE /user/tokens/key") == 1 && !c.r2_account[0] && !c.r2_access_key[0] && !c.r2_public_url[0]);
        // Signed out already: nothing to delete, nothing queued
        g_rmf = {};
        g_r2.access_until_us = 0;
        r2_sign_out();
        Sleep(50);
        T(g_rmf.calls == 0 && g_r2.task_count == 0);
        str_set(g_r2.access, "bearer");
        g_r2.access_until_us = now_us() + 3600ll * 1000000;
        // A sign-out still queued at quit: the R2 thread revokes it as it ends, with short timeouts. It runs here on a
        // thread that is stopping already, so it ends while the fakes answer.
        if (!had_worker) {
            g_rmf = {};
            static R2Task q;
            q = {};
            q.kind = R2_T_SIGNOUT;
            str_set(q.conf.access, "key");
            g_r2.tasks[g_r2.task_count++] = q;
            InterlockedExchange(&g_r2.stop, 1);
            HANDLE t = CreateThread(0, 0, r2_thread, 0, 0, 0);
            bool ended = t && WaitForSingleObject(t, 10000) == WAIT_OBJECT_0;
            if (t) CloseHandle(t);
            InterlockedExchange(&g_r2.stop, 0);
            T(ended && rm_calls("DELETE /user/tokens/key") == 1 && !g_r2_quick);
            SecureZeroMemory(g_r2.tasks + keep_tasks, (g_r2.task_count - keep_tasks) * sizeof g_r2.tasks[0]);
            g_r2.task_count = keep_tasks;
            str_set(g_r2.access, "bearer");
            g_r2.access_until_us = now_us() + 3600ll * 1000000;
        }
        if (!had_worker) g_r2.thread = 0;
        DeleteFileW(g_app.paths.settings.s);
        g_app.paths.settings = keep_settings;
        str_set(c.r2_account, keep_acct);
        str_set(c.r2_access_key, keep_key);
        str_set(c.r2_public_url, keep_url);
    }

    DeleteFileW(r2_removing_file().s);
    RemoveDirectoryW(g_app.paths.config_dir.s);
    T(GetFileAttributesW(g_app.paths.config_dir.s) == INVALID_FILE_ATTRIBUTES); // nothing else was left in it
    r2_net_fake = 0;
    r2_api_fake = 0;
    g_r2.removal = {};
    g_r2.removal_read = false;
    g_r2.count = 0;
    g_r2.loaded = false;
    memcpy(g_r2.access, keep_access, sizeof keep_access);
    g_r2.access_until_us = keep_until;
    test_home_creds_end(home);
    SetEnvironmentVariableW(L"REKODR_HOME", had_home ? keep_home : 0);
    g_app.paths = keep;
}

// Deletes a folder and everything in it (install_delete_tree). A file an export worker still has open goes once it
// lets go: tried again for up to 5 s. True when the folder is gone.
static bool remove_tree(const Path &dir)
{
    for (i32 tries = 0;; tries++) {
        install_delete_tree(dir);
        if (GetFileAttributesW(dir.s) == INVALID_FILE_ATTRIBUTES) return true;
        if (tries == 100) return false;
        Sleep(50);
    }
}

// Deletes what earlier test runs left in %TEMP% when they were stopped midway: every rekodr-test* whose name ends
// in the id of a process that is gone
static void remove_old_test_files()
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path pattern = {};
    swprintf(pattern.s, MAX_PATH, L"%srekodr-test*", temp);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern.s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const wchar_t *dash = wcsrchr(fd.cFileName, L'-');
        DWORD pid = (DWORD)wcstoul(dash + 1, 0, 10);
        if (!pid || pid == GetCurrentProcessId()) continue;
        HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (p) {
            CloseHandle(p);
            continue;
        }
        Path old = {};
        swprintf(old.s, MAX_PATH, L"%s%s", temp, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) remove_tree(old);
        else DeleteFileW(old.s);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// The service's public files (static_lookup): an exe's name and file number, each kind of entry, and what a
// search's icons and a test service's address come to
TEST(test_static_tier)
{
    char name[256];
    T(static_name("cs2.exe", name, sizeof name) == 0x4ad && !strcmp(name, "cs2.exe"));
    T(static_name("Endless Sky.exe", name, sizeof name) == 0xb46 && !strcmp(name, "endlesssky.exe"));
    T(static_name("End_less-Sky.exe", name, sizeof name) == 0xb46);
    T(static_name("javaw.exe", name, sizeof name) == 0x3e8);
    // An E with acute in UTF-8, upper and lower case
    T(static_name("Pok\303\211mon.exe", name, sizeof name) == 0x934 && !strcmp(name, "pok\303\251mon.exe"));
    T(static_name("", name, sizeof name) == -1 && static_name(" -_", name, sizeof name) == -1);

    Path keep = g_app.paths.local_dir;
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(g_app.paths.local_dir.s, MAX_PATH, L"%srekodr-tests-static-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.local_dir.s, 0);
    gamedb_dirs_make();
    // Each name's file holds its entry; written here for the names the checks ask about
    static const char *const entries[][2] = {
        {"Endless Sky.exe", "{\"game\":{\"key\":\"s5\",\"name\":\"Endless Sky\"},\"matched_by\":\"exe\",\"confidence\":0.9,\"art\":{}}"},
        {"asked.exe", "{\"ask\":[\"-mod\"]}"},
        {"folder.exe", "{\"ask\":[\"folder\"]}"},
        {"launch.exe", "{\"game\":{\"key\":\"d9\",\"name\":\"Launched\"},\"matched_by\":\"discord\",\"confidence\":0.6,\"launcher\":true,\"art\":{}}"},
        // As the service writes it: the game's whole answer
        {"cs2.exe", "{\"game\":{\"key\":\"d1158877933042143272\",\"name\":\"Counter-Strike 2\",\"year\":2023,"
                    "\"discord\":\"1158877933042143272\",\"sgdb\":5363838,\"igdb\":242408,\"stores\":{\"steam\":\"730\"}},"
                    "\"matched_by\":\"discord\",\"confidence\":0.9,\"art\":{\"icon\":{\"url\":\"https://cdn2.steamgriddb.com/icon/a.png\"}}}"},
    };
    for (auto &e : entries) {
        i32 shard = static_name(e[0], name, sizeof name);
        Path f = static_file(shard, L".json");
        i64 ol = 0;
        char *old = read_file(f.s, &ol);
        static char text[8192];
        i32 n = 0;
        if (old && ol > 2) n = snprintf(text, sizeof text, "%.*s,", (int)(ol - 1), old); // two names in one file
        else n = snprintf(text, sizeof text, "{");
        snprintf(text + n, sizeof text - n, "\"%s\":%s}", name, e[1]);
        free(old);
        write_whole(f, text, (i64)strlen(text));
    }
    LookAnswer ans;
    T(static_lookup("endless sky.exe", &ans) == STATIC_ANSWER && !strcmp(ans.name, "Endless Sky") &&
      !strcmp(ans.key, "s5") && !ans.launcher);
    T(static_lookup("cs2.exe", &ans) == STATIC_ANSWER && !strcmp(ans.name, "Counter-Strike 2") &&
      !strcmp(ans.key, "d1158877933042143272"));
    // Only a lookup can tell: an "ask" entry, a name the file hasn't, a file that is {}
    T(static_lookup("launch.exe", &ans) == STATIC_ANSWER && !strcmp(ans.key, "d9") && ans.launcher && ans.confidence < 0.61f);
    T(static_lookup("asked.exe", &ans) == STATIC_LOOKUP && !ans.name[0]);
    T(static_lookup("folder.exe", &ans) == STATIC_LOOKUP && !ans.name[0]);
    {
        i32 shard = static_name("endlesssky.exe", name, sizeof name);
        char other[64] = "";
        for (i32 i = 0; i < 100000 && !other[0]; i++) { // another name in the same file
            char cand[32], sq[64];
            snprintf(cand, sizeof cand, "x%d.exe", i);
            if (static_name(cand, sq, sizeof sq) == shard) str_set(other, cand);
        }
        T(other[0] && static_lookup(other, &ans) == STATIC_LOOKUP);
        write_whole(static_file(shard, L".json"), "{}", 2);
        T(static_lookup("endlesssky.exe", &ans) == STATIC_LOOKUP);
    }
    remove_tree(g_app.paths.local_dir);
    g_app.paths.local_dir = keep;

    // A search's icons, only from a picture host; a picked game's key finds its icon
    {
        char names[8][128], ids[8][48], icons[8][256];
        i32 years[8];
        static const char games[] =
            "{\"games\":[{\"id\":\"p:modrinth:fabulously-optimized-and-more\",\"name\":\"FO\",\"year\":2021,"
            "\"icon\":\"https://cdn.modrinth.com/data/1/icon.png\"},{\"id\":\"s8\",\"name\":\"Greg\",\"icon\":null},"
            "{\"id\":\"s9\",\"name\":\"Bad\",\"icon\":\"https://evil.example/i.png\"}]}";
        T(art_search_list(games, sizeof games - 1, names, years, 8, ids, icons) == 3);
        T(!strcmp(ids[0], "p:modrinth:fabulously-optimized-and-more") && !strcmp(icons[0], "https://cdn.modrinth.com/data/1/icon.png"));
        T(!strcmp(ids[1], "s8") && !icons[1][0] && !icons[2][0]);
        static decltype(g_gamedb.search_icons) was;
        memcpy(was, g_gamedb.search_icons, sizeof was);
        i32 was_next = g_gamedb.search_icon_next;
        AcquireSRWLockExclusive(&g_gamedb.lock);
        search_icon_put_locked(ids[0], icons[0]);
        search_icon_put_locked("s8", "https://cdn2.steamgriddb.com/icon/a.png");
        search_icon_put_locked("s8", "https://cdn2.steamgriddb.com/icon/b.png");
        ReleaseSRWLockExclusive(&g_gamedb.lock);
        char url[256];
        T(search_icon(ids[0], url, sizeof url) && !strcmp(url, icons[0]));
        T(search_icon("s8", url, sizeof url) && !strcmp(url, "https://cdn2.steamgriddb.com/icon/b.png"));
        T(!search_icon("s9", url, sizeof url) && !search_icon("", url, sizeof url));
        memcpy(g_gamedb.search_icons, was, sizeof was);
        g_gamedb.search_icon_next = was_next;
    }

    // A test service on this PC is plain http to its port; no other http address is
    T(loopback_port(L"http://127.0.0.1:8787") == 8787 && loopback_port(L"http://localhost:1") == 1);
    T(!loopback_port(L"http://127.0.0.1:0") && !loopback_port(L"http://127.0.0.1:8787x") &&
      !loopback_port(L"http://127.0.0.1:") && !loopback_port(L"http://127.0.0.1:70000"));
    T(!loopback_port(L"http://example.com:80") && !loopback_port(L"rekodr.example") && !loopback_port(L"https://127.0.0.1:1"));
    T(http_get(L"http://example.com", L"/", L"", 0) == 0);
}

TEST(test_mcpack)
{
    char v[256];
    T(mc_arg("java -cp x --gameDir \"C:/My Packs/inst/.minecraft\" --version 1.20.1", "--gameDir", v, sizeof v) &&
      !strcmp(v, "C:/My Packs/inst/.minecraft"));
    T(mc_arg("java --gameDirX no --gameDir D:/mc --width 854", "--gameDir", v, sizeof v) && !strcmp(v, "D:/mc"));
    T(!mc_arg("java --version 1.20.1", "--gameDir", v, sizeof v));

    char m[48];
    mc_mod_name("jei-1.20.1-forge-15.2.0.27.jar", m, sizeof m);
    T(!strcmp(m, "jei"));
    mc_mod_name("[1.12.2]Botania r1.10.jar", m, sizeof m);
    T(!strcmp(m, "botania"));
    mc_mod_name("sodium-fabric-mc1.20.1-0.5.3.jar", m, sizeof m);
    T(!strcmp(m, "sodium-fabric"));
    mc_mod_name("fabric-api-0.92.0+1.20.1.jar", m, sizeof m);
    T(!strcmp(m, "fabric-api"));
    mc_mod_name("Xaeros_Minimap_23.9.7_Forge_1.20.jar", m, sizeof m);
    T(!strcmp(m, "xaeros_minimap"));
    mc_mod_name("+unimixins-all-1.7.10-0.1.17.jar", m, sizeof m);
    T(!strcmp(m, "unimixins-all"));

    T(ini_get("a=1\r\nManagedPackID=abc\r\nb=2", "ManagedPackID", v, sizeof v) && !strcmp(v, "abc"));
    T(!ini_get("XManagedPackID=abc\n", "ManagedPackID", v, sizeof v));
    static const char nested[] = "{\"a\":{\"b\":[1,2],\"c\":{\"d\":42}},\"e\":\"x\"}";
    T(json_path(nested, sizeof nested - 1, "a.c.d", v, sizeof v) && !strcmp(v, "42"));
    T(json_path(nested, sizeof nested - 1, "e", v, sizeof v) && !strcmp(v, "x"));
    T(!json_path(nested, sizeof nested - 1, "a.b", v, sizeof v) &&
      !json_path(nested, sizeof nested - 1, "a.z", v, sizeof v));

    // Each launcher's record, in folders made here
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-mcpack-%lu", tmp, GetCurrentProcessId());
    remove_tree(root); // a run that stopped early, under a process id used again
    CreateDirectoryW(root.s, 0);
    // The jars' fingerprints: CurseForge's (checked against a separate MurmurHash2) and SHA-1, kept under the
    // test's own folder
    {
        u8 none[1] = {};
        T(mc_cf_fingerprint(none, 0) == 1540447798u);
        u8 zip[] = "PK\x03\x04 hello\tworld\r\n";
        char sha1[41];
        T(mc_sha1(zip, sizeof zip - 1, sha1) && !strcmp(sha1, "2c783cc1d72ad59985e79a9cc6800d62a6b7724d"));
        T(mc_cf_fingerprint(zip, sizeof zip - 1) == 1485988620u);
        static u8 big[771];
        for (i32 i = 0; i < 768; i++) big[i] = (u8)i;
        memcpy(big + 768, "abc", 3);
        T(mc_sha1(big, sizeof big, sha1) && !strcmp(sha1, "7a3be0f28aed60500de9decf232c4bafde228736"));
        T(mc_cf_fingerprint(big, sizeof big) == 3306085026u);
    }
    Path keep_local = g_app.paths.local_dir;
    g_app.paths.local_dir = root;
    CreateDirectoryW(path_join(root, L"gamedb").s, 0);
    Path prism = path_join(root, L"prism"), pgame = path_join(prism, L".minecraft"), pmods = path_join(pgame, L"mods");
    CreateDirectoryW(prism.s, 0);
    CreateDirectoryW(pgame.s, 0);
    CreateDirectoryW(pmods.s, 0);
    put_file(path_join(prism, L"instance.cfg"), "name=My Own Pack Name\r\nManagedPack=true\r\nManagedPackType=modrinth\r\n"
                                                "ManagedPackID=1KVo5zza\r\nManagedPackVersionID=vXyZ\r\n");
    put_file(path_join(pmods, L"jei-1.20.1-forge-15.2.0.27.jar"), "");
    put_file(path_join(pmods, L"create-1.20.1-0.5.1.f.jar"), "");
    put_file(path_join(pmods, L"notes.txt"), "");
    char dir[MAX_PATH * 2];
    wide_to_utf8(pgame.s, dir, sizeof dir);
    static McClues c;
    T(mc_read_record(dir, &c) && !strcmp(c.launcher, "prism") && !strcmp(c.platform, "modrinth") &&
      !strcmp(c.project, "1KVo5zza") && !strcmp(c.version, "vXyZ") && c.mod_count == 2);

    Path cf = path_join(root, L"cf");
    CreateDirectoryW(cf.s, 0);
    put_file(path_join(cf, L"minecraftinstance.json"), "{\"name\":\"x\",\"projectID\":285109,\"fileID\":4567}");
    wide_to_utf8(cf.s, dir, sizeof dir);
    T(mc_read_record(dir, &c) && !strcmp(c.launcher, "curseforge") && !strcmp(c.platform, "curseforge") &&
      !strcmp(c.project, "285109") && !strcmp(c.version, "4567"));
    put_file(path_join(cf, L"minecraftinstance.json"), "{\"projectID\":0,\"fileID\":0}"); // imported from a zip
    T(mc_read_record(dir, &c) && !strcmp(c.launcher, "curseforge") && !c.platform[0] && !c.project[0]);

    Path ftb = path_join(root, L"ftb");
    CreateDirectoryW(ftb.s, 0);
    put_file(path_join(ftb, L"instance.json"), "{\"id\":79,\"versionId\":12345,\"name\":\"x\"}");
    wide_to_utf8(ftb.s, dir, sizeof dir);
    T(mc_read_record(dir, &c) && !strcmp(c.launcher, "ftb") && !c.platform[0] && !c.project[0] && !c.man_name[0]);
    T(!mc_read_record("Z:/no/such/folder", &c));

    // The clues: launcher, versions, loader and mods; never the path or the instance's name
    char cmd[1024], body[4096];
    wide_to_utf8(pgame.s, dir, sizeof dir);
    snprintf(cmd, sizeof cmd, "javaw -cp net/minecraftforge/x.jar cpw.mods.bootstraplauncher.BootstrapLauncher "
                              "--gameDir \"%s\" --version 1.20.1-forge-47.2.0", dir);
    T(mc_clues_settled(cmd, "", body, sizeof body) > 0);
    T(!strncmp(body, "{\"mc\":{\"launcher\":\"prism\",\"mc\":\"1.20.1\",\"loader\":\"forge\",\"pack\":{\"platform\":\"modrinth\","
                     "\"project\":\"1KVo5zza\",\"version\":\"vXyZ\"},\"mod_count\":2,\"mods\":[", 148));
    T(strstr(body, "\"mods\":[\"create\",\"jei\"],") || strstr(body, "\"mods\":[\"jei\",\"create\"],"));
    // Every jar by its name and fingerprints (both are empty files here)
    T(strstr(body, "[\"create\",\"da39a3ee5e6b4b0d3255bfef95601890afd80709\",1540447798]") &&
      strstr(body, "[\"jei\",\"da39a3ee5e6b4b0d3255bfef95601890afd80709\",1540447798]") && !strcmp(body + strlen(body) - 3, "]}}"));
    T(!strstr(body, "My Own") && !strstr(body, "rekodr-test-mcpack"));
    {   // Kept by a hash of the path, never the path; a changed jar is read again
        char kept[2048] = "";
        FILE *f = _wfopen(path_join(path_join(root, L"gamedb"), L"modhash.tsv").s, L"rb");
        if (f) {
            kept[fread(kept, 1, sizeof kept - 1, f)] = 0;
            fclose(f);
        }
        T(strstr(kept, " da39a3ee5e6b4b0d3255bfef95601890afd80709 1540447798\n") && !strstr(kept, "rekodr") && !strstr(kept, "jei"));
        put_file(path_join(pmods, L"jei-1.20.1-forge-15.2.0.27.jar"), "PK\x03\x04 hello\tworld\r\n");
        T(mc_clues(cmd, "", body, sizeof body) < 0 && mc_clues_settled(cmd, "", body, sizeof body) > 0);
        T(strstr(body, "[\"jei\",\"2c783cc1d72ad59985e79a9cc6800d62a6b7724d\",1485988620]"));
        put_file(path_join(pmods, L"jei-1.20.1-forge-15.2.0.27.jar"), "");
    }
    T(!mc_clues("javaw -jar notagame.jar --gameDir C:/x", "", body, sizeof body));

    // A pack Prism installed by its ID: Prism's name for it is the pack's
    put_file(path_join(prism, L"instance.cfg"), "name=My Own Pack Name\r\nManagedPack=true\r\nManagedPackType=modrinth\r\n"
                                                "ManagedPackID=1KVo5zza\r\nManagedPackName=Fabulously Optimized\r\n"
                                                "ManagedPackVersionName=15.0.0\r\n");
    T(mc_clues_settled(cmd, "", body, sizeof body) && strstr(body, ",\"manifest\":{\"name\":\"Fabulously Optimized\",\"version\":\"15.0.0\"},"));
    T(!strstr(body, "My Own"));

    // A Modrinth pack imported from a file: no ID, and Prism's name for it is the file's. The manifest names the
    // pack, and the mods it lists go by their Modrinth projects, first
    Path mi = path_join(root, L"mrimport"), mig = path_join(mi, L"minecraft"), mim = path_join(mig, L"mods");
    CreateDirectoryW(mi.s, 0);
    CreateDirectoryW(mig.s, 0);
    CreateDirectoryW(mim.s, 0);
    CreateDirectoryW(path_join(mi, L"mrpack").s, 0);
    put_file(path_join(mi, L"instance.cfg"), "ManagedPack=true\r\nManagedPackType=modrinth\r\nManagedPackName=my-download\r\n");
    put_file(path_join(path_join(mi, L"mrpack"), L"modrinth.index.json"),
             "{\"game\":\"minecraft\",\"versionId\":\"1.8.4\",\"name\":\"Cobblemon Official Modpack [Fabric]\",\"files\":["
             "{\"path\":\"mods/krypton-0.2.8.jar\",\"hashes\":{\"sha1\":\"73e7\"},\"env\":{\"client\":\"required\"},"
             "\"downloads\":[\"https://cdn.modrinth.com/data/fQEb0iXm/versions/Acz3ttTp/krypton-0.2.8.jar\"],\"fileSize\":161045},"
             "{\"path\":\"mods/other-1.0.jar\",\"downloads\":[\"https://example.com/data/zzzz/other.jar\"]},"
             "{\"path\":\"config/x.txt\",\"downloads\":[\"https://cdn.modrinth.com/data/AAAA/versions/b/x.txt\"]}]}");
    put_file(path_join(mim, L"krypton-0.2.8.jar"), "");
    put_file(path_join(mim, L"other-1.0.jar"), "");
    put_file(path_join(mim, L"zeta-mod-2.1.jar"), "");
    wide_to_utf8(mig.s, dir, sizeof dir);
    T(mc_read_record(dir, &c) && !c.platform[0] && !strcmp(c.man_name, "Cobblemon Official Modpack [Fabric]") &&
      !strcmp(c.man_version, "1.8.4") && c.mod_count == 3 && c.mods_listed == 3 && !strcmp(c.mods[0], "mr:fQEb0iXm"));
    snprintf(cmd, sizeof cmd, "javaw -cp x net.fabricmc.loader.impl.launch.knot.KnotClient --gameDir \"%s\" --version 1.21.1", dir);
    T(mc_clues_settled(cmd, "", body, sizeof body) && !strstr(body, "\"pack\"") && !strstr(body, "my-download") &&
      strstr(body, "\"manifest\":{\"name\":\"Cobblemon Official Modpack [Fabric]\",\"version\":\"1.8.4\"},\"mod_count\":3,"
                   "\"mods\":[\"mr:fQEb0iXm\","));
    T(strstr(body, "\"other\"") && strstr(body, "\"zeta-mod\"") && !strstr(body, "AAAA") && !strstr(body, "zzzz"));

    // A CurseForge pack imported from a file: its manifest names no files, so its projects stand for the mods
    Path fi = path_join(root, L"cfimport"), fig = path_join(fi, L"minecraft"), fim = path_join(fig, L"mods");
    CreateDirectoryW(fi.s, 0);
    CreateDirectoryW(fig.s, 0);
    CreateDirectoryW(fim.s, 0);
    CreateDirectoryW(path_join(fi, L"flame").s, 0);
    put_file(path_join(fi, L"instance.cfg"), "ManagedPack=true\r\nManagedPackType=flame\r\nManagedPackName=cf-zip\r\n");
    put_file(path_join(path_join(fi, L"flame"), L"manifest.json"),
             "{\"minecraft\":{\"version\":\"1.7.10\",\"modLoaders\":[{\"id\":\"forge-10.13.4.1614\",\"primary\":true}]},"
             "\"manifestType\":\"minecraftModpack\",\"name\":\"GT New Horizons\",\"version\":\"2.7.0\",\"author\":\"DreamMasterXXL\","
             "\"files\":[{\"projectID\":238222,\"fileID\":1,\"required\":true},{\"projectID\":225643,\"fileID\":2,\"required\":true}]}");
    put_file(path_join(fim, L"a-1.0.jar"), "");
    put_file(path_join(fim, L"b-1.0.jar"), "");
    put_file(path_join(fim, L"c-1.0.jar"), "");
    wide_to_utf8(fig.s, dir, sizeof dir);
    T(mc_read_record(dir, &c) && !strcmp(c.man_name, "GT New Horizons") && !strcmp(c.man_author, "DreamMasterXXL") &&
      c.mod_count == 3 && c.mods_listed == 2 && !strcmp(c.mods[0], "cf:238222") && !strcmp(c.mods[1], "cf:225643"));
    snprintf(cmd, sizeof cmd, "javaw -cp x net.minecraft.launchwrapper.Launch --gameDir \"%s\" --version 1.7.10 --tweakClass cpw.mods.fml", dir);
    T(mc_clues_settled(cmd, "", body, sizeof body) && strstr(body, "\"manifest\":{\"name\":\"GT New Horizons\",\"version\":\"2.7.0\","
                                                         "\"author\":\"DreamMasterXXL\"},\"mod_count\":3,\"mods\":[\"cf:238222\",\"cf:225643\"],\"files\":[["));
    T(!strstr(body, "cf-zip") && strstr(body, "\"files\":[[\"a\","));
    wide_to_utf8(pgame.s, dir, sizeof dir);

    // Prism hands the game its arguments on stdin: the folder from the instance beside the natives, the version
    // and the loader from mmc-pack.json
    put_file(path_join(prism, L"mmc-pack.json"), "{\"components\": [{\"uid\": \"org.lwjgl3\", \"version\": \"3.3.3\"}, "
                                                 "{\"cachedVersion\": \"1.21.1\", \"uid\": \"net.minecraft\", \"version\": \"1.21.1\"}, "
                                                 "{\"uid\": \"net.fabricmc.intermediary\"}, {\"uid\": \"net.fabricmc.fabric-loader\"}]}");
    char pdir[MAX_PATH * 2], got[MAX_PATH * 2];
    wide_to_utf8(prism.s, pdir, sizeof pdir);
    snprintf(cmd, sizeof cmd, "javaw -XX:HeapDumpPath=MojangTricksIntelDriversForPerformance_javaw.exe_minecraft.exe.heapdump "
                              "-Djava.library.path=%s/natives -cp x org.prismlauncher.EntryPoint", pdir);
    T(mc_game_dir(cmd, "", got, sizeof got) && strstr(got, ".minecraft"));
    T(mc_clues_settled(cmd, "", body, sizeof body) && strstr(body, "\"launcher\":\"prism\",\"mc\":\"1.21.1\",\"loader\":\"fabric\""));
    T(!mc_game_dir("javaw -Djava.library.path=C:/x/natives -cp x some.other.Main", "", got, sizeof got));
    // Sodium on Windows replaces the command line the process shows: the folder it runs in, when it holds logs
    static const char sodium[] = "net.caffeinemc.sodium / net.minecraft.client.main.Main /";
    char pgdir[MAX_PATH * 2];
    wide_to_utf8(pgame.s, pgdir, sizeof pgdir);
    T(!mc_game_dir(sodium, pgdir, got, sizeof got));
    CreateDirectoryW(path_join(pgame, L"logs").s, 0);
    T(mc_game_dir(sodium, pgdir, got, sizeof got) && !strcmp(got, pgdir));
    T(mc_clues_settled(sodium, pgdir, body, sizeof body) && strstr(body, "\"launcher\":\"prism\",\"mc\":\"1.21.1\",\"loader\":\"fabric\""));
    T(!mc_game_dir(sodium, "", got, sizeof got));
    // ...which the launchers' instance folders give: the one whose latest.log was written last, since the game started
    {
        Path la = path_join(root, L"la");
        CreateDirectoryW(la.s, 0);
        const wchar_t *names[] = {L"a", L"b", L"c"};
        u64 t0 = 133000000000000000ull;
        for (i32 i = 0; i < 3; i++) {
            Path inst = path_join(la, names[i]);
            CreateDirectoryW(inst.s, 0);
            if (i == 2) continue; // c has no logs
            CreateDirectoryW(path_join(inst, L"logs").s, 0);
            Path log = path_join(path_join(inst, L"logs"), L"latest.log");
            put_file(log, "[main/INFO]: Setting user: x\n");
            HANDLE h = CreateFileW(log.s, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
            u64 t = t0 + (u64)i * 100000000; // b 10 s after a
            FILETIME ft = {(DWORD)t, (DWORD)(t >> 32)};
            T(h != INVALID_HANDLE_VALUE && SetFileTime(h, 0, 0, &ft));
            CloseHandle(h);
        }
        wchar_t all[MAX_PATH], one[MAX_PATH];
        swprintf(all, MAX_PATH, L"%s\\*", la.s);
        swprintf(one, MAX_PATH, L"%s\\a", la.s);
        const wchar_t *dirs[] = {one, all};
        char want[MAX_PATH * 2];
        wide_to_utf8(path_join(la, L"b").s, want, sizeof want);
        T(mc_newest_log(dirs, 2, t0, got, sizeof got) && !strcmp(got, want));
        wide_to_utf8(path_join(la, L"a").s, want, sizeof want);
        T(mc_newest_log(dirs, 1, t0, got, sizeof got) && !strcmp(got, want));
        T(!mc_newest_log(dirs, 2, t0 + 200000000, got, sizeof got)); // neither written since
    }
    // ...and the launchers' own files where they keep them: CurseForge's settings are JSON in a JSON string
    static const char cf_storage[] =
        "{\"x\":\"{\\\"minecraftRoot\\\":\\\"D:\\\\\\\\cf\\\\\\\\minecraft\\\",\\\"y\\\":1}\"}";
    T(mc_json_dir(cf_storage, "minecraftRoot", 0, got, sizeof got) && !strcmp(got, "D:\\cf\\minecraft"));
    static const char profiles[] = "{\"profiles\":{\"a\":{\"gameDir\":\"C:\\\\mc\\\\one\"},"
                                   "\"b\":{\"gameDir\" : \"E:/two\"}}}";
    T(mc_json_dir(profiles, "\"gameDir\"", 0, got, sizeof got) && !strcmp(got, "C:\\mc\\one"));
    T(mc_json_dir(profiles, "\"gameDir\"", 1, got, sizeof got) && !strcmp(got, "E:/two"));
    T(!mc_json_dir(profiles, "\"gameDir\"", 2, got, sizeof got));
    // An instance name with spaces: Prism quotes the whole -D argument
    T(mc_arg("javaw \"-Djava.library.path=C:/i/Cobblemon Official Modpack [Fabric]/natives\" -cp x", "-Djava.library.path",
             got, sizeof got) && !strcmp(got, "C:/i/Cobblemon Official Modpack [Fabric]/natives"));
    T(mc_arg("x --gameDir \"C:/a b\" --version 1", "--gameDir", got, sizeof got) && !strcmp(got, "C:/a b"));

    // The service's answer for a pack its launcher named: the pack, keyed by its platform's project
    static const char answer[] = "{\"game\":{\"key\":\"p:modrinth:1KVo5zza\",\"name\":\"Fabulously Optimized\"},\"matched_by\":\"mc_pack\","
                                 "\"confidence\":0.95,\"art\":{\"icon\":null,\"hero\":null,\"cover\":{\"url\":\"https://a/g.png\"}},\"v\":\"3\"}";
    LookAnswer ans;
    T(lookup_parse(answer, sizeof answer - 1, &ans) && !strcmp(ans.name, "Fabulously Optimized") &&
      !strcmp(ans.key, "p:modrinth:1KVo5zza") && !strcmp(ans.how, "mc_pack"));
    char kf[48];
    key_file_id(ans.key, kf, sizeof kf);
    T(!strcmp(kf, "p_modrinth_1KVo5zza"));

    // A POST is signed with its body, a body bigger than any buffer (a crash report with its dump) whole (worked
    // out with Python's hmac)
    char sig[128];
    {
        static char big[40016];
        i32 bn = snprintf(big, sizeof big, "{\"dump\":\"");
        memset(big + bn, 'A', 40000);
        strcpy(big + bn + 40000, "\"}");
        art_service_sign(ART_SERVICE_KEY, "/v1/crash", 1763500000, sig, sizeof sig, big);
        T(!strcmp(sig, "1763500000.aec7cabcf1e78ff30f5bb78a34fc599bbda7d2285b7039f5ae98381d83bb3d20"));
    }
    // Requests are signed with the player's own key if one is set; the built-in key goes only to Rekodr's host
    T(!strcmp(service_key_for(ART_SERVICE_HOST, ""), ART_SERVICE_KEY));
    T(!strcmp(service_key_for("api.example.org", ""), ""));
    T(!strcmp(service_key_for("api.example.org", "theirs"), "theirs"));
    T(!strcmp(service_key_for(ART_SERVICE_HOST, "theirs"), "theirs"));
    T(!strcmp(service_key_for("", "theirs"), ""));
    // A host with no key to sign with is no service at all, so nothing (reports included) is sent there
    {
        char keep[128], keep_key[72];
        str_set(keep, g_gamedb.service);
        str_set(keep_key, g_gamedb.service_key);
        gamedb_set_service("api.example.org");
        T(!g_gamedb.service[0] && !g_gamedb.service_key[0] && tel_post("/v1/feedback", "{}") == 0);
        // tests.exe is a test copy: Rekodr's own host is refused
        gamedb_set_service(ART_SERVICE_HOST);
        T(!g_gamedb.service[0]);
        str_set(g_gamedb.service_key, keep_key);
        str_set(g_gamedb.service, keep);
    }

    // A modpack's launcher icon (Prism's iconKey, a file in the launcher's icons folder), kept as the pack's when a
    // running Minecraft is named as it; a pack's name is kept in packs.txt
    {
        Path launcher = path_join(root, L"launcher"), insts = path_join(launcher, L"instances");
        Path inst = path_join(insts, L"gt"), game = path_join(inst, L"minecraft");
        Path icons = path_join(launcher, L"icons");
        CreateDirectoryW(launcher.s, 0);
        CreateDirectoryW(insts.s, 0);
        CreateDirectoryW(inst.s, 0);
        CreateDirectoryW(game.s, 0);
        CreateDirectoryW(icons.s, 0);
        CreateDirectoryW(path_join(root, L"gamedb\\art").s, 0);
        put_file(path_join(icons, L"gt_icon.png"), "icon");
        char gdir[MAX_PATH * 2], pcmd[MAX_PATH * 3];
        wide_to_utf8(game.s, gdir, sizeof gdir);
        snprintf(pcmd, sizeof pcmd, "javaw.exe -Xmx4G net.minecraft.client.main.Main --gameDir %s --version 1.7.10",
                 gdir);
        Path icon = {};
        put_file(path_join(inst, L"instance.cfg"), "name=Mine\r\n");
        T(!mc_pack_icon(pcmd, "", &icon)); // no iconKey
        put_file(path_join(inst, L"instance.cfg"), "iconKey=../gt_icon\r\n");
        T(!mc_pack_icon(pcmd, "", &icon)); // a key that isn't a plain name
        put_file(path_join(inst, L"instance.cfg"), "iconKey=default\r\n");
        T(!mc_pack_icon(pcmd, "", &icon)); // one of Prism's own icons: not a file
        put_file(path_join(inst, L"instance.cfg"), "name=Mine\r\niconKey=gt_icon\r\n");
        T(mc_pack_icon(pcmd, "", &icon) && !_wcsicmp(icon.s, path_join(icons, L"gt_icon.png").s));
        T(!mc_pack_icon("javaw.exe -jar other.jar", "", &icon));

        g_packs.count = g_packs.iconed_count = 0;
        g_packs.loaded = false;
        T(!gamedb_is_pack("GT Test Pack"));
        gamedb_pack_seen("GT Test Pack", pcmd, "");
        gamedb_pack_seen("GT Test Pack", pcmd, ""); // again: listed once
        Path kept = {};
        T(gamedb_is_pack("GT Test Pack") && gamedb_is_pack("gt test pack") && !gamedb_is_pack("Minecraft"));
        T(gamedb_pack_icon_file("GT Test Pack", &kept) && GetFileAttributesW(kept.s) != INVALID_FILE_ATTRIBUTES);
        char *listed = read_file(path_join(root, L"gamedb\\packs.txt").s, 0);
        T(listed && !strcmp(listed, "GT Test Pack\r\n"));
        free(listed);
        g_packs.count = g_packs.iconed_count = 0; // read back from packs.txt
        g_packs.loaded = false;
        T(gamedb_is_pack("GT Test Pack"));
        GameInfo gi = {};
        str_set(gi.name, "GT Test Pack");
        Path art = {};
        bool coming = true;
        T(gamedb_art(gi, ART_ICON, &art, &coming) && !coming && !_wcsicmp(art.s, kept.s)); // its own icon first
        gamedb_pack_seen("No Icon Pack", "", "");
        T(gamedb_is_pack("No Icon Pack") && gamedb_pack_icon_file("No Icon Pack", &kept) &&
          GetFileAttributesW(kept.s) == INVALID_FILE_ATTRIBUTES);
        g_packs.count = g_packs.iconed_count = 0;
        g_packs.loaded = false;
    }

    // A game kept as having no pictures ("{}") is asked about again once a run
    {
        i32 keep_retried = g_art_retried.count;
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        fa.nFileSizeLow = 2;
        T(art_none_unretried("ntestnone", fa));
        T(!art_retried("ntestnone", true) && art_retried("ntestnone", false) && !art_none_unretried("ntestnone", fa));
        fa.nFileSizeLow = 300;
        T(!art_none_unretried("ntestother", fa));
        // Once the list is full every game counts as asked again, so none is asked on every look
        fa.nFileSizeLow = 2;
        g_art_retried.count = COUNT(g_art_retried.ids);
        T(art_retried("ntestfull", true) && !art_none_unretried("ntestfull", fa));
        g_art_retried.count = keep_retried;
    }

    g_app.paths.local_dir = keep_local;
    remove_tree(root);
    T(GetFileAttributesW(root.s) == INVALID_FILE_ATTRIBUTES);
}

static void make_dirs(const char *utf8)
{
    Path p = {};
    utf8_to_wide(utf8, p.s, MAX_PATH);
    for (wchar_t *c = p.s + 3; *c; c++)
        if (*c == L'/') {
            *c = 0;
            CreateDirectoryW(p.s, 0);
            *c = L'/';
        }
    CreateDirectoryW(p.s, 0);
}

static void put_text(const char *utf8, const char *text)
{
    Path p = {};
    utf8_to_wide(utf8, p.s, MAX_PATH);
    put_file(p, text);
}

// Markers: what follows `mark`, their line in markers.tsv, and the list kept in time order
#include "tests/automarks.cpp"

// Binary KeyValues, as Steam writes them, for the achievement tests.
struct KvOut {
    u8 b[4096];
    i32 n;
    void tag(u8 t, const char *name) { b[n++] = t; size_t l = strlen(name) + 1; memcpy(b + n, name, l); n += (i32)l; }
    void open(const char *name) { tag(0, name); }
    void close() { b[n++] = 8; }
    void num(const char *name, i32 v) { tag(2, name); memcpy(b + n, &v, 4); n += 4; }
    void str(const char *name, const char *v) { tag(1, name); size_t l = strlen(v) + 1; memcpy(b + n, v, l); n += (i32)l; }
};

TEST(test_achievements)
{
    static KvOut u;
    u = {};
    u.open("cache");
    u.num("crc", 5);
    u.open("67");
    u.num("data", 7);
    u.open("AchievementTimes");
    u.num("0", 1688115185);
    u.num("1", 1700000000);
    u.num("2", 1600000000);
    u.close();
    u.close();
    u.open("93");
    u.open("AchievementTimes");
    u.num("4", 1700000100);
    u.close();
    u.close();
    u.close();
    u.close();
    AchUnlock found[16];
    i64 newest = 0;
    T(ach_unlocks(u.b, u.n, 0, found, 16, &newest) == 4 && newest == 1700000100);
    i32 n = ach_unlocks(u.b, u.n, 1690000000, found, 16, &newest);
    T(n == 2 && found[0].stat == 67 && found[0].bit == 1 && found[0].time == 1700000000 && found[1].stat == 93 && found[1].bit == 4);
    T(ach_unlocks(u.b, u.n, 1700000100, found, 16, &newest) == 0);
    T(ach_unlocks(u.b, 7, 0, found, 16, &newest) == 0); // cut short

    static KvOut s;
    s = {};
    s.open("252490");
    s.open("stats");
    s.open("67");
    s.str("type", "ACHIEVEMENTS");
    s.open("bits");
    s.open("0");
    s.str("name", "PLACE_CAMPFIRE");
    s.open("display");
    s.open("name");
    s.str("english", "Place Camp Fire");
    s.str("token", "NEW_ACHIEVEMENT_67_0_NAME");
    s.close();
    s.str("icon", "8dde5848abac85e61a376bcadc2a6f267c909324.jpg");
    s.close();
    s.close();
    s.open("1");
    s.str("name", "CRAFT_CAMPFIRE");
    s.open("display");
    s.str("name", "Craft Camp Fire");
    s.close();
    s.close();
    s.close();
    s.close();
    s.close();
    s.close();
    char api[128], shown[128], icon[128];
    T(ach_names(s.b, s.n, 67, 0, api, sizeof api, shown, sizeof shown, icon, sizeof icon) && !strcmp(api, "PLACE_CAMPFIRE") &&
      !strcmp(shown, "Place Camp Fire") && !strcmp(icon, "8dde5848abac85e61a376bcadc2a6f267c909324.jpg"));
    T(ach_names(s.b, s.n, 67, 1, api, sizeof api, shown, sizeof shown, icon, sizeof icon) && !strcmp(api, "CRAFT_CAMPFIRE") &&
      !strcmp(shown, "Craft Camp Fire") && !icon[0]);
    T(!ach_names(s.b, s.n, 67, 2, api, sizeof api, shown, sizeof shown, icon, sizeof icon));
    // The marker's detail: the achievement, the app and the player's SteamID64 from the stats file's account
    char ad[256], av[64];
    ach_detail(ad, 252490, 39734287, "PLACE_CAMPFIRE", "Place Camp Fire", "8dde5848abac85e61a376bcadc2a6f267c909324.jpg");
    T(marker_detail_get(ad, "achievement", av, sizeof av) && !strcmp(av, "PLACE_CAMPFIRE"));
    T(marker_detail_get(ad, "name", av, sizeof av) && !strcmp(av, "Place Camp Fire"));
    T(marker_detail_get(ad, "icon", av, sizeof av) && !strcmp(av, "8dde5848abac85e61a376bcadc2a6f267c909324.jpg"));
    T(marker_detail_get(ad, "app", av, sizeof av) && !strcmp(av, "252490"));
    T(marker_detail_get(ad, "player", av, sizeof av) && !strcmp(av, "76561198000000015"));

    const char *pct = "{\"achievementpercentages\":{\"achievements\":[{\"name\":\"PLACE_CAMPFIRE\",\"percent\":\"73.5\"},"
                      "{\"name\":\"CRAFT_CAMPFIRE\",\"percent\":0.8}]}}";
    T(fabsf(ach_percent(pct, (i64)strlen(pct), "PLACE_CAMPFIRE") - 73.5f) < 0.01f);
    T(fabsf(ach_percent(pct, (i64)strlen(pct), "CRAFT_CAMPFIRE") - 0.8f) < 0.01f);
    T(ach_percent(pct, (i64)strlen(pct), "NOPE") < 0);
}

TEST(test_markers)
{
    u8 colour;
    char note[256];
    marker_args("", &colour, note);
    T(colour == 0 && !note[0]);
    marker_args("nice kill", &colour, note);
    T(colour == 0 && !strcmp(note, "nice kill"));
    marker_args("Blue  boss fight\tphase 2 ", &colour, note);
    T(colour == 5 && !strcmp(note, "boss fight phase 2"));
    marker_args("red", &colour, note);
    T(colour == 1 && !note[0]);
    marker_args("reddish thing", &colour, note); // a word that only starts like a colour is part of the note
    T(colour == 0 && !strcmp(note, "reddish thing"));

    Marker m = {1763500000000000, 4, "clutch"}, back;
    char line[512];
    T(marker_line(m, line, sizeof line) > 0 && !strcmp(line, "1763500000000000\tgreen\tclutch\n"));
    T(marker_from_line(line, &back) && back.t_us == m.t_us && back.colour == 4 && !strcmp(back.note, "clutch"));
    char plain[] = "1763500000000001\t\t\r\n", bad[] = "not a marker";
    T(marker_from_line(plain, &back) && back.colour == 0 && !back.note[0]);
    T(!marker_from_line(bad, &back));
    // Detail: key=value pairs, values escaped, kept through a line
    Marker d = {1763500000000002, 1, "Death"};
    marker_detail_add(d.detail, "killer", "A;b=c 100%");
    marker_detail_add(d.detail, "steam_id", "76561198000000001");
    marker_detail_add(d.detail, "empty", "");
    T(!strcmp(d.detail, "killer=A%3Bb%3Dc 100%25;steam_id=76561198000000001"));
    T(marker_line(d, line, sizeof line) > 0 && marker_from_line(line, &back) && !strcmp(back.note, "Death") && !strcmp(back.detail, d.detail));
    char dv[64];
    T(marker_detail_get(back.detail, "killer", dv, sizeof dv) && !strcmp(dv, "A;b=c 100%"));
    T(!marker_detail_get(back.detail, "weapon", dv, sizeof dv) && !marker_detail_get("", "killer", dv, sizeof dv));
    marker_detail_set(back.detail, "a=1\nb");
    T(!strcmp(back.detail, "a=1b"));

    static Markers ms;
    memset(&ms, 0, sizeof ms); // not "= {}": that builds the 1 MB list on the stack first
    Marker a = {300}, b = {100}, c = {200};
    T(markers_insert(&ms, a) == 300 && markers_insert(&ms, b) == 100 && markers_insert(&ms, c) == 200);
    T(ms.count == 3 && ms.items[0].t_us == 100 && ms.items[1].t_us == 200 && ms.items[2].t_us == 300);
    T(markers_insert(&ms, c) == 201 && ms.items[2].t_us == 201); // two at one moment: the second is moved on
    Marker got[8];
    T(markers_range(&ms, 150, 250, got, 8) == 2 && got[0].t_us == 200 && got[1].t_us == 201);
    T(markers_range(&ms, 0, 1000, got, 2) == 2);
    for (i32 i = 0; i < MARKER_MAX; i++) { Marker x = {1000 + i}; markers_insert(&ms, x); }
    T(ms.count == MARKER_MAX && ms.items[0].t_us == 1000 && ms.items[MARKER_MAX - 1].t_us == 1000 + MARKER_MAX - 1); // the oldest went
}

// markers.tsv has one writer, the recorder. Main changes its own copy and tells each change as a line, which the
// recorder makes in the file; main reads the file again only when it was written since, and wakes the UI only when
// what it holds differs.
static char g_test_told[8][1100];
static i32 g_test_told_n;
TEST(test_markers_recorder_writes)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path local_before = g_app.paths.local_dir;
    swprintf(g_app.paths.local_dir.s, MAX_PATH, L"%srekodr-tests-markers-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.local_dir.s, 0);
    Path file = path_join(g_app.paths.local_dir, L"markers.tsv");
    g_keep = {};
    auto fresh = [] {
        g_markers.loaded = false, g_markers.count = 0;
        g_markers.file_size = 0, g_markers.file_written = {};
    };
    auto fsize = [&] {
        WIN32_FILE_ATTRIBUTE_DATA a;
        return GetFileAttributesExW(file.s, GetFileExInfoStandard, &a) ? (i64)a.nFileSizeLow : -1;
    };
    const i64 T0 = 1765000000000000;
    // Main: changes are its own and told, the file isn't touched
    fresh();
    g_markers_tell = [](const char *line) {
        if (g_test_told_n < 8) str_set(g_test_told[g_test_told_n++], line);
    };
    g_test_told_n = 0;
    T(markers_add(T0, 1, "mine") == T0 && fsize() == -1);
    markers_detail_put(T0, "killer", "A;b");
    markers_colour_set(T0, 4);
    markers_set(T0, 4, "renamed");
    T(g_test_told_n == 4 && !strncmp(g_test_told[0], "marker add ", 11));
    T(!strncmp(g_test_told[1], "marker detail ", 14));
    T(!strncmp(g_test_told[2], "marker colour ", 14) && !strncmp(g_test_told[3], "marker set ", 11));
    T(g_markers.count == 1 && g_markers.items[0].colour == 4 && !strcmp(g_markers.items[0].note, "renamed"));
    // The recorder makes them in the file, in order, with what it made itself meanwhile kept
    g_markers_tell = 0;
    fresh();
    T(markers_add(T0 + 5000000, 2, "hotkey") == T0 + 5000000);
    for (i32 i = 0; i < g_test_told_n; i++) markers_apply(g_test_told[i] + 7);
    fresh();
    Marker got[4];
    T(markers_in(T0 - 1, T0 + 9000000, got, 4) == 2);
    T(got[0].t_us == T0 && got[0].colour == 4 && !strcmp(got[0].note, "renamed"));
    char v[64];
    T(marker_detail_get(got[0].detail, "killer", v, sizeof v) && !strcmp(v, "A;b"));
    T(!strcmp(got[1].note, "hotkey"));
    // Main reads the file again once it was written: not before, and the UI is woken only for a difference
    g_markers_tell = [](const char *) {};
    g_markers_unsent = 0, g_markers_settle_ms = 0;
    fresh();
    T(markers_in(T0 - 1, T0 + 9000000, got, 4) == 2);
    g_app.ui.frames_left = 0;
    markers_pickup();
    T(g_app.ui.frames_left == 0);
    {
        Path tmp = file;
        wcscat_s(tmp.s, L".tmp");
        FILE *f = _wfopen(tmp.s, L"wb");
        fprintf(f, "%lld\tgreen\trenamed\tkiller=A%%3Bb\n%lld\tred\tlater\n", (long long)T0,
                (long long)(T0 + 7000000));
        fclose(f);
        T(MoveFileExW(tmp.s, file.s, MOVEFILE_REPLACE_EXISTING));
    }
    markers_pickup();
    T(g_app.ui.frames_left > 0 && markers_in(T0 - 1, T0 + 9000000, got, 4) == 2 && !strcmp(got[1].note, "later"));
    g_app.ui.frames_left = 0;
    markers_pickup();
    T(g_app.ui.frames_left == 0); // read, nothing new
    // A change of main's own on its way isn't lost to a file written without it: not read until it was sent and the
    // recorder had time to write it
    T(markers_add(T0 + 8000000, 0, "pending") == T0 + 8000000);
    g_markers_unsent = 1; // queued (sup_marker_tell)
    {
        Path tmp = file;
        wcscat_s(tmp.s, L".tmp");
        FILE *f = _wfopen(tmp.s, L"wb");
        fprintf(f, "%lld\tred\tlater\n", (long long)(T0 + 7000000));
        fclose(f);
        T(MoveFileExW(tmp.s, file.s, MOVEFILE_REPLACE_EXISTING));
    }
    markers_pickup();
    T(markers_in(T0 + 8000000, T0 + 8000000, got, 4) == 1); // still queued
    g_markers_unsent = 0, g_markers_settle_ms = (i64)GetTickCount64() + 60000;
    markers_pickup();
    T(markers_in(T0 + 8000000, T0 + 8000000, got, 4) == 1); // sent, the recorder may not have written it yet
    g_markers_settle_ms = 0;
    markers_pickup();
    T(markers_in(T0 - 1, T0 + 9000000, got, 4) == 1 && !strcmp(got[0].note, "later")); // the file is what counts
    g_markers_tell = 0;
    fresh();
    g_markers.loaded = true;
    DeleteFileW(file.s);
    RemoveDirectoryW(g_app.paths.local_dir.s);
    g_app.paths.local_dir = local_before;
}

// Auto markers finds a game by an exe Apps heard, or a part of its path, and a game whose every app is Ignored in
// Apps is left out.
TEST(test_am_pc)
{
    for (i32 g = 0; g < AMG_COUNT; g++) T(!strcmp(AM_FIND[g].key, AM_GAMES[g].key));
    static Config c;
    c = {};
    T(am_pc_apps(c, AMG_CS2) == AM_PC_NONE);
    c.app_count = 3;
    str_set(c.apps[0].exe.s, "cs2.exe");
    c.apps[0].category = CAT_GAME;
    str_set(c.apps[1].exe.s, "pathofexilesteam.exe");
    str_set(c.apps[1].path, "D:\\SteamLibrary\\steamapps\\common\\Path of Exile 2\\PathOfExileSteam.exe");
    str_set(c.apps[2].exe.s, "rustclient.exe");
    c.apps[2].category = CAT_IGNORED;
    T(am_pc_apps(c, AMG_CS2) == AM_PC_HERE);
    T(am_pc_apps(c, AMG_POE2) == AM_PC_HERE && am_pc_apps(c, AMG_POE) == AM_PC_NONE);
    T(am_pc_apps(c, AMG_RUST) == AM_PC_LEFT_OUT && am_pc_apps(c, AMG_DOTA2) == AM_PC_NONE);
    // One app of the game kept is enough
    c.app_count = 4;
    str_set(c.apps[3].exe.s, "RustClient.exe");
    T(am_pc_apps(c, AMG_RUST) == AM_PC_HERE);
}

// Writes text in white on a black box at (x, y) of a w-wide grey picture, `size` pixels high, in Segoe UI
static void test_grey_text(u8 *px, i32 w, i32 x, i32 y, i32 bw, i32 bh, i32 size, const wchar_t *text)
{
    BITMAPINFO bi = {};
    bi.bmiHeader = {sizeof bi.bmiHeader, bw, -bh, 1, 32, BI_RGB};
    void *bits = 0;
    HDC dc = CreateCompatibleDC(0);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, 0, 0);
    if (!bmp) {
        DeleteDC(dc);
        return;
    }
    HGDIOBJ old = SelectObject(dc, bmp);
    HFONT font = CreateFontW(-size, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ oldf = SelectObject(dc, font);
    SetBkColor(dc, RGB(0, 0, 0));
    SetTextColor(dc, RGB(255, 255, 255));
    RECT r = {0, 0, bw, bh};
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &r, 0, 0, 0);
    TextOutW(dc, 0, 0, text, (int)wcslen(text));
    GdiFlush();
    for (i32 j = 0; j < bh; j++)
        for (i32 i = 0; i < bw; i++) px[(size_t)(y + j) * w + x + i] = ((u8 *)bits)[((size_t)j * bw + i) * 4 + 1];
    SelectObject(dc, oldf);
    SelectObject(dc, old);
    DeleteObject(font);
    DeleteObject(bmp);
    DeleteDC(dc);
}

// A grey picture from a PNG in testdata, w by h; free() it. 0 if it can't be read.
static u8 *test_png_grey(const wchar_t *name, i32 *w, i32 *h)
{
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"testdata\\%s", name);
    IWICImagingFactory *wic = 0;
    IWICBitmapDecoder *dec = 0;
    IWICBitmapFrameDecode *frame = 0;
    IWICFormatConverter *conv = 0;
    u8 *px = 0;
    UINT uw = 0, uh = 0;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
        SUCCEEDED(wic->CreateDecoderFromFilename(path, 0, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat8bppGray, WICBitmapDitherTypeNone, 0, 0, WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(conv->GetSize(&uw, &uh)) && (px = (u8 *)malloc((size_t)uw * uh)) != 0 &&
        FAILED(conv->CopyPixels(0, uw, uw * uh, px))) {
        free(px);
        px = 0;
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    if (wic) wic->Release();
    *w = (i32)uw, *h = (i32)uh;
    return px;
}

// Escape from Tarkov's kills: log lines in the shapes of a real output log, a kill list frame from a real PvE raid's
// footage, and the time cell of a PvP one
TEST(test_eft_kills)
{
    static char log[] =
        "2026-11-27 03:36:10.000|1.3.5.0.48914|Info|output|application|scene preset path:maps/sandbox_preset.bundle rcid:sandbox\r\n"
        "2026-11-27 03:36:12.000|1.3.5.0.48914|Info|output|application|Session mode: Pve\r\n"
        "2026-11-27 03:37:00.499|1.3.5.0.48914|Info|output|application|PlayerSpawnEvent:17.33(17.33) real:28.38(28.38) diff:11.04\r\n"
        "2026-11-27 03:37:30.636|1.3.5.0.48914|Info|output|application|GameStarted:43.51(0) real:58.51(0) diff:15\r\n"
        "2026-11-27 03:43:16.350|1.3.5.0.48914|Info|output|backend|---> Request HTTPS, id [99]: URL: https://x/client/match/local/end, crc: .\r\n"
        "{\r\n"
        "2026-11-27 03:43:24.783|1.3.5.0.48914|Warn|output|Unloading the last loaded scene Assets/Scenes/UI/SessionEndUIScene.unity(build index: 50), is not supported.\r\n";
    auto local = [](WORD h, WORD m, WORD s, WORD ms) {
        SYSTEMTIME st = {2026, 11, 0, 27, h, m, s, ms};
        return replay_local_us(st);
    };
    EftSeen seen = {};
    EkRaid raids[4];
    EkLogMark marks[8];
    i32 nr = 0, nm = 0;
    ek_log_read(log, AM_RAID_START | AM_RAID_END, &seen, raids, COUNT(raids), &nr, marks, COUNT(marks), &nm);
    T(nr == 1 && raids[0].spawn_us == local(3, 37, 0, 499) && raids[0].end_us == local(3, 43, 16, 350) &&
      raids[0].close_us == local(3, 43, 24, 783) && !strcmp(raids[0].map, "Ground Zero"));
    T(nm == 2 && marks[0].t_us == local(3, 37, 30, 636) && !strcmp(marks[0].note, "Raid start (Ground Zero)") &&
      strstr(marks[0].detail, "mode=PvE") && marks[1].t_us == raids[0].end_us && !strcmp(marks[1].note, "Raid end"));

    i32 w, h;
    u8 *cell = test_png_grey(L"eft-kill-time.png", &w, &h);
    T(cell && ek_time_secs(cell, w, w, h) == 100);
    free(cell);

    // Frames of a scrolling list: a row seen again adds nothing, two kills in one second are two, a weapon one read
    // missed comes from another
    EkKill a = {173, "Scav", ""}, b = {173, "Scav", "MPX"}, c = {174, "Scav", "MPX"}, d = {173, "USEC", "MPX"};
    EkKill all[8];
    i32 n = 0;
    EkKill first[] = {a, c};
    ek_merge(all, COUNT(all), &n, first, 2);
    EkKill next[] = {b, c, d};
    ek_merge(all, COUNT(all), &n, next, 3);
    T(n == 3 && !strcmp(all[0].weapon, "MPX") && !strcmp(all[2].side, "USEC"));
    EkKill twice[] = {a, b};
    ek_merge(all, COUNT(all), &n, twice, 2);
    T(n == 4);
    ek_merge(all, COUNT(all), &n, twice, 2);
    T(n == 4);

    CoInitializeEx(0, COINIT_MULTITHREADED);
    T(ek_ocr_open(L"en-US"));
    u8 *frame = test_png_grey(L"eft-kill-list.png", &w, &h);
    T(frame && w == EK_W && h == EK_H);
    if (!frame) return;
    EkKill got[16];
    n = ek_kill_list(frame, EK_LANGS[0], got, COUNT(got));
    static const i32 secs[] = {173, 174, 178, 209, 220, 223, 272, 333, 338, 360};
    T(n == 10);
    for (i32 i = 0; i < n && i < 10; i++) T(got[i].secs == secs[i] && !strcmp(got[i].side, "Scav"));
    T(n == 10 && !strcmp(got[0].weapon, "MPX") && !strcmp(got[9].weapon, "MP-443 Grach"));
    char note[80];
    ek_kill_note(got[0], note, sizeof note);
    T(!strcmp(note, "MPX kill on Scav"));
    ek_kill_note(d, note, sizeof note);
    T(!strcmp(note, "MPX kill on USEC"));
    ek_kill_note(a, note, sizeof note);
    T(!strcmp(note, "Kill on Scav"));

    // Rows must fit the columns
    const EkLang &en = EK_LANGS[0];
    // Every faction the list names is the kill's side, as the list says it
    T(ek_side(en, "USEC") == 0 && ek_side(en, "bear") == 1 && !strcmp(EK_SIDES[ek_side(en, "SCAV")], "Scav"));
    T(!strcmp(EK_SIDES[ek_side(en, "BOSS")], "Boss") && !strcmp(EK_SIDES[ek_side(en, "GUARD")], "Guard") &&
      !strcmp(EK_SIDES[ek_side(en, "RAIDER")], "Raider") && !strcmp(EK_SIDES[ek_side(en, "ROGUE")], "Rogue") &&
      !strcmp(EK_SIDES[ek_side(en, "CULTIST")], "Cultist"));
    T(ek_side(en, "PMC") < 0 && ek_side(en, "LOOT") < 0 && ek_side(en, "") < 0);
    T(ek_row_fits(en, "Lighthouse", "", "ROGUE", "Killed (M4A1, thorax, 80m)") &&
      ek_row_fits(en, "Reserve", "", "RAIDER", "Headshot (MPX, 12m)") && ek_row_fits(en, "Customs", "", "BOSS", "Killed (SVD, 140m)"));
    EkKill boss = {300, "Boss", ""};
    ek_kill_note(boss, note, sizeof note);
    T(!strcmp(note, "Kill on Boss"));
    T(ek_row_fits(en, "Ground Zero", "", "SCAV", "Headshot (MPX, 22m)") &&
      ek_row_fits(en, "Customs", "--", "BEAR", "Killed (MP-443 Grach, thorax, 16.8m)") &&
      ek_row_fits(en, "Woods", "42", "usec", "Headshot (M4A1, 101rn)"));
    T(!ek_row_fits(en, "", "", "SCAV", "Headshot (MPX, 22m)") && !ek_row_fits(en, "Ground Zero", "100", "SCAV", "Headshot (MPX, 22m)") &&
      !ek_row_fits(en, "Ground Zero", "4x", "SCAV", "Headshot (MPX, 22m)") &&
      !ek_row_fits(en, "Ground Zero", "", "LOOT", "Headshot (MPX, 22m)") &&
      !ek_row_fits(en, "Ground Zero", "", "SCAV", "Headshot") && !ek_row_fits(en, "Ground Zero", "", "SCAV", "Headshot (MPX)") &&
      !ek_row_fits(en, "Ground Zero", "", "SCAV", "(MPX, 22m)") && !ek_row_fits(en, "Ground Zero", "", "SCAV", "Sold for 12,000 (2)"));

    // Stray text on the kill list is no kill; a row whose faction cell says something else is dropped
    test_grey_text(frame, w, 960, 1160, 900, 60, 40, L"Garik Morgan 00:02:54 Headshot (MPX, 22m)");
    test_grey_text(frame, w, 1490, 1060, 200, 60, 40, L"LOOT");
    n = ek_kill_list(frame, en, got, COUNT(got));
    T(n == 9);
    for (i32 i = 0; i < n && i < 9; i++) T(got[i].secs == secs[i]);
    // The same row killing a guard
    test_grey_text(frame, w, 1490, 1060, 200, 60, 40, L"GUARD");
    n = ek_kill_list(frame, en, got, COUNT(got));
    i32 guards = 0;
    for (i32 i = 0; i < n; i++) guards += !strcmp(got[i].side, "Guard");
    T(n == 10 && guards == 1);
    test_grey_text(frame, w, 1490, 1060, 200, 60, 40, L"LOOT");
    // Without its STATUS column head it isn't the kill list's table
    test_grey_text(frame, w, 1700, 270, 200, 50, 30, L" ");
    T(ek_kill_list(frame, en, got, COUNT(got)) == 0);

    // Other screens: the kill list's title over other text, another end-of-raid screen, and a page of text
    static const struct {
        const wchar_t *head, *line;
        const wchar_t *rows[4];
        i32 want;
    } screens[] = {
        {L"RAID ENDED", L"YOUR KILL LIST", {L"Experience  12,345", L"Kills  3", L"Time in raid  00:06:00"}, 0},
        {L"RAID ENDED", L"SURVIVED", {L"LOCATION    TIME    PLAYER    LVL    FACTION    STATUS", L"Ground Zero  Garik Morgan  SCAV  Headshot (MPX, 22m)"}, -1},
        {L"KILL LIST", L"", {L"TIME  PLAYER  LVL  FACTION  STATUS", L"Garik Morgan  SCAV  Headshot (MPX, 22m)"}, -1},
        {L"RAID ENDED", L"YOUR KILL LIST", {L"STATUS    FACTION    LVL    PLAYER    TIME    LOCATION", L"Headshot (MPX, 22m)  SCAV  --  Garik Morgan  Ground Zero"}, 0},
    };
    for (const auto &s : screens) {
        memset(frame, 0, (size_t)w * h);
        test_grey_text(frame, w, 1000, 20, 560, 70, 56, s.head);
        test_grey_text(frame, w, 1000, 95, 560, 34, 26, s.line);
        for (i32 i = 0; i < 4 && s.rows[i]; i++) test_grey_text(frame, w, 400, 280 + 80 * i, 1800, 60, 34, s.rows[i]);
        T(ek_kill_list(frame, en, got, COUNT(got)) == s.want);
    }
    memset(frame, 0, (size_t)w * h);
    T(ek_kill_list(frame, en, got, COUNT(got)) == -1);
    free(frame);
}

// Tarkov's pass is due while the game runs and for EK_GIVE_UP after, and as long after a start or a settings change
TEST(test_ek_due)
{
    static char cmd[4096];
    char title[8];
    bool tarkov = process_facts("EscapeFromTarkov.exe", cmd, sizeof cmd, title, sizeof title);
    i64 keep = g_ek.seen_us;
    wchar_t keep_dir[MAX_PATH];
    wcscpy_s(keep_dir, g_ek.eft_dir);
    g_ek.seen_us = now_us() - 3600000000ll; // last seen an hour ago
    T(ek_due() == tarkov);                  // with the game closed, the pass returns before reading
    g_ek.seen_us = 0;                       // a start
    T(ek_due() && g_ek.seen_us && ek_due());
    g_ek.seen_us = now_us() - 3600000000ll;
    eftkills_apply(keep_dir); // a settings change opens the window at once
    T(!g_ek.seen_us && ek_due());
    g_ek.seen_us = keep;
}

// A picture with several frames loads its largest: an .ico storing 16x16 (red) before 64x64 (green) gives the 64x64.
TEST(test_wic_largest_frame)
{
    static u8 ico[20000];
    i32 n = 0;
    auto put16 = [&](u32 v) { ico[n++] = (u8)v; ico[n++] = (u8)(v >> 8); };
    auto put32 = [&](u32 v) { put16(v & 0xffff); put16(v >> 16); };
    const u32 sizes[] = {16, 64}, colours[] = {0xffff0000, 0xff00ff00};
    put16(0); put16(1); put16(2); // ICONDIR: an icon with two entries
    u32 offset = 6 + 16 * 2;
    for (i32 i = 0; i < 2; i++) {
        u32 s = sizes[i], bytes = 40 + s * s * 4 + ((s + 31) / 32) * 4 * s;
        ico[n++] = (u8)s; ico[n++] = (u8)s; ico[n++] = 0; ico[n++] = 0;
        put16(1); put16(32); put32(bytes); put32(offset);
        offset += bytes;
    }
    for (i32 i = 0; i < 2; i++) {
        u32 s = sizes[i];
        put32(40); put32(s); put32(s * 2); put16(1); put16(32); put32(0); put32(s * s * 4); put32(0); put32(0); put32(0); put32(0);
        for (u32 p = 0; p < s * s; p++) put32(colours[i]);
        for (u32 p = 0; p < ((s + 31) / 32) * 4 * s; p++) ico[n++] = 0; // AND mask: all shown
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path file = {};
    swprintf(file.s, MAX_PATH, L"%srekodr-test-icon-%u.ico", temp, GetCurrentProcessId());
    FILE *f = _wfopen(file.s, L"wb");
    if (!f) { T(false); return; }
    fwrite(ico, 1, (size_t)n, f);
    fclose(f);
    CoInitializeEx(0, COINIT_MULTITHREADED);
    IWICImagingFactory *wic = 0;
    T(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))));
    i32 w = 0, h = 0;
    u32 *px = wic ? wic_load(wic, file.s, &w, &h) : 0;
    T(px && w == 64 && h == 64 && px[0] == 0xff00ff00);
    if (px) HeapFree(GetProcessHeap(), 0, px);
    if (wic) wic->Release();
    DeleteFileW(file.s);
}

// Bands between paired markers: to the end, else to where the game stopped being played, the next start, the cap
// A marker's icon: its event word, a kill as its weapon's class or a headshot, an achievement's medal.
TEST(test_event_icons)
{
    char d[256];
    marker_detail_event(d, AM_KILL, "weapon=ak47");
    T(!strcmp(d, "event=kill;weapon=ak47"));
    T(evi_of_marker(d) == EVI_RIFLE);
    marker_detail_event(d, AM_DEATH, 0);
    T(!strcmp(d, "event=death") && evi_of_marker(d) == EVI_DEATH);
    T(evi_of_marker("event=kill;weapon=ak47;area=head") == EVI_HEADSHOT);
    T(evi_of_marker("event=kill") == EVI_KILL && evi_of_marker("event=multi;weapon=awp") == EVI_SNIPER);
    T(evi_of_marker("event=kill;weapon=knife_karambit") == EVI_MELEE);
    T(evi_of_marker("event=kill;weapon=Steering wheel") == EVI_KILL); // a weapon of no class
    T(evi_of_marker("event=plant") == EVI_PLANT && evi_of_marker("event=raid_start;span=raid") == EVI_RAID_START);
    T(evi_of_marker("achievement=ACH_1;name=First") == EVI_ACHIEVEMENT);
    T(evi_of_marker("") == EVI_NONE && evi_of_marker("event=frag") == EVI_NONE && evi_of_marker("map=Customs") == EVI_NONE);
    T(evi_weapon_class("usp_silencer") == EVI_PISTOL && evi_weapon_class("mag7") == EVI_SHOTGUN);
    // Team Fortress 2's kill icon names
    struct { const char *w; EvIcon i; } kinds[] = {
        {"scattergun", EVI_SHOTGUN}, {"shotgun_soldier", EVI_SHOTGUN}, {"tf_projectile_rocket", EVI_LAUNCHER},
        {"tf_projectile_pipe_remote", EVI_LAUNCHER}, {"sniperrifle", EVI_SNIPER}, {"minigun", EVI_LMG}, {"smg", EVI_SMG},
        {"pistol_scout", EVI_PISTOL}, {"revolver", EVI_PISTOL}, {"knife", EVI_MELEE}, {"bat", EVI_MELEE},
        {"fireaxe", EVI_MELEE}, {"wrench", EVI_MELEE}, {"flamethrower", EVI_NONE}, {"combat", EVI_NONE},
        // Rust's combat log (".entity" taken off)
        {"ak47u", EVI_RIFLE}, {"lr300", EVI_RIFLE}, {"semi_auto_rifle", EVI_RIFLE}, {"bolt_rifle", EVI_SNIPER},
        {"l96", EVI_SNIPER}, {"m39", EVI_RIFLE}, {"mp5", EVI_SMG}, {"thompson", EVI_SMG}, {"m249", EVI_LMG},
        {"hmlmg", EVI_LMG}, {"spas12", EVI_SHOTGUN}, {"shotgun_waterpipe", EVI_SHOTGUN}, {"pistol_eoka", EVI_SHOTGUN},
        {"python", EVI_PISTOL}, {"m92", EVI_PISTOL}, {"pistol_semiauto", EVI_PISTOL}, {"rocket_basic", EVI_LAUNCHER},
        {"grenade.f1", EVI_GRENADE}, {"grenade.beancan", EVI_GRENADE}, {"knife_bone", EVI_MELEE}, {"rock", EVI_MELEE},
        {"salvaged_cleaver", EVI_MELEE}, {"mace", EVI_MELEE},
        // Star Citizen's weapon classes
        {"behr_rifle_ballistic_01", EVI_RIFLE}, {"klwe_pistol_energy_01", EVI_PISTOL}, {"gmni_lmg_energy_01", EVI_LMG},
        {"behr_sniper_ballistic_01", EVI_SNIPER}, {"ksar_shotgun_energy_01", EVI_SHOTGUN}, {"klwe_smg_energy_01", EVI_SMG},
        {"behr_glauncher_ballistic_01", EVI_LAUNCHER},
    };
    for (auto &k : kinds) {
        T(evi_weapon_class(k.w) == k.i);
    }
    T(evi_weapon_class("hegrenade") == EVI_GRENADE && evi_weapon_class("mp9") == EVI_SMG);
    T(evi_weapon_class("AK-74N") == EVI_RIFLE && evi_weapon_class("Mosin rifle (infantry)") == EVI_SNIPER);
    T(evi_weapon_class("Makarov PM") == EVI_PISTOL && evi_weapon_class("MP-133 12ga shotgun") == EVI_SHOTGUN);
    T(evi_weapon_class("MPX") == EVI_SMG && evi_weapon_class("MP-443 Grach") == EVI_PISTOL && evi_weapon_class("SA-58") == EVI_RIFLE);
        // machine guns and launchers are kinds of their own, in any game
    T(evi_weapon_class("negev") == EVI_LMG && evi_weapon_class("M249") == EVI_LMG && evi_weapon_class("RPK-16") == EVI_LMG);
    T(evi_weapon_class("Rocket Launcher") == EVI_LAUNCHER && evi_weapon_class("Multiple Grenade Launcher") == EVI_LAUNCHER);
    T(evi_weapon_class("awp") == EVI_SNIPER && evi_weapon_class("L96 Rifle") == EVI_SNIPER);
    T(evi_weapon_class("") == EVI_NONE);
    for (i32 i = EVI_RIFLE; i < EVI_COUNT; i++) T(EVI_NAMES[i][0] && EVI_SHAPES[i][0]);
    for (i32 i = 0; i < COUNT(AM_EVENT_WORDS); i++) T(EVI_OF_EVENT[i] != EVI_NONE && EVI_NAMES[EVI_OF_EVENT[i]][0]);
}

TEST(test_marker_spans)
{
    const i64 T0 = 1000000000000ll, M = 60 * 1000000ll;
    Marker start = {}, after[3] = {};
    start.t_us = T0;
    str_set(start.detail, "map=Customs;span=raid");
    ActivityEntry act[3] = {};
    act[0].us = T0 - 10 * M, str_set(act[0].exe, "escapefromtarkov.exe");
    act[1].us = T0 + 50 * M; // the game closed
    act[2].us = T0 + 60 * M, str_set(act[2].exe, "escapefromtarkov.exe");
    i64 z = 0;
    // An end, with other markers between
    after[0].t_us = T0 + 5 * M, str_set(after[0].detail, "killer=x");
    after[1].t_us = T0 + 30 * M, str_set(after[1].detail, "span_end=raid");
    T(tl_marker_span(start, after, 2, act, 3, T0 + 100 * M, &z) && z == T0 + 30 * M);
    // No end: cut where the game closed, and never past now
    T(tl_marker_span(start, after, 1, act, 3, T0 + 100 * M, &z) && z == T0 + 50 * M);
    T(tl_marker_span(start, after, 1, act, 3, T0 + 20 * M, &z) && z == T0 + 20 * M);
    // The game still played: to now, at most the cap
    T(tl_marker_span(start, after, 1, act, 1, T0 + 20 * M, &z) && z == T0 + 20 * M);
    T(tl_marker_span(start, after, 1, act, 1, T0 + TL_SPAN_MAX_US * 2, &z) && z == T0 + TL_SPAN_MAX_US);
    // The next start of its kind ends it; another kind's end doesn't
    after[1].t_us = T0 + 40 * M, str_set(after[1].detail, "span_end=match");
    after[2].t_us = T0 + 45 * M, str_set(after[2].detail, "span=raid");
    T(tl_marker_span(start, after, 3, act, 1, T0 + 100 * M, &z) && z == T0 + 45 * M);
    // No game known: only an end makes a band
    after[1].t_us = T0 + 30 * M, str_set(after[1].detail, "span_end=raid");
    T(!tl_marker_span(start, after, 1, 0, 0, T0 + 100 * M, &z));
    T(tl_marker_span(start, after, 2, 0, 0, T0 + 100 * M, &z) && z == T0 + 30 * M);
    // Not a start
    str_set(start.detail, "map=Customs");
    T(!tl_marker_span(start, after, 2, act, 3, T0 + 100 * M, &z));
}

// Crowded markers on the ruler: one icon a crowd, a kill's before a death's before any other, the first of equals
TEST(test_marker_crowds)
{
    Marker m[8] = {};
    const char *details[8] = {"event=quest", "event=death", "event=kill;weapon=MPX", "event=kill;weapon=MPX", "",
                              "event=raid_end;span_end=raid", "", ""};
    for (i32 i = 0; i < 8; i++) str_set(m[i].detail, details[i]);
    f32 x[8] = {0, 5, 9, 12, 100, 200, 300, 305};
    i16 lead[8];
    tl_marker_crowds(m, 8, x, 17, lead);
    T(lead[0] == 2 && lead[1] == 2 && lead[2] == 2 && lead[3] == 2); // the first kill leads the crowd
    T(lead[4] == 4 && lead[5] == 5);                                  // alone, each shows itself
    T(lead[6] == -1 && lead[7] == -1);                                // a crowd of the player's own: diamonds
    str_set(m[2].detail, "event=round"), str_set(m[3].detail, "event=round");
    tl_marker_crowds(m, 4, x, 17, lead);
    T(lead[0] == 1 && lead[3] == 1); // no kill: the death
    tl_marker_crowds(m, 4, x, 3, lead);
    T(lead[0] == 0 && lead[1] == 1 && lead[2] == 2 && lead[3] == 3); // zoomed in, they split
    T(tl_mark_rank("event=multi") == 3 && tl_mark_rank("event=death") == 2 && tl_mark_rank("event=quest") == 1 && tl_mark_rank("") == 0);
}

// Star Citizen's Game.log: lines from a real log and in the shapes public trackers read, with neutral names
TEST(test_star_citizen)
{
    u32 ev = AM_GAMES[AMG_STAR_CITIZEN].events;
    ScSeen s = {};
    AutoMark m[8];
    char v[128];
    T(sc_line(&s, ev, "<2026-11-27T10:00:00.000Z> [Notice] <Legacy login response> [CIG-net] User Login Success - Handle[Pilot-1_A] - Time[1]", true, m, 8) == 0 &&
      !strcmp(s.me, "Pilot-1_A"));
    const char *kill = "<2026-11-27T10:05:00.000Z> [Notice] <Actor Death> CActor::Kill: 'PU_Human-NineTails-Grunt-Male-Grunt_10_123456789012' "
                       "[123456789012] in zone 'OOC_Stanton_3a_Lyria' killed by 'Pilot-1_A' [123456789013] using "
                       "'GATS_BallisticGatling_Mounted_S1_123456789014' [Class GATS_BallisticGatling_Mounted_S1] with damage type 'Bullet' "
                       "from direction x: 0, y: 0, z: 0 [Team_ActorTech][Actor]";
    T(sc_line(&s, ev, kill, true, m, 8) == 0); // there before Rekodr looked
    T(sc_line(&s, ev, kill, false, m, 8) == 1 && !strcmp(m[0].note, "Kill") && m[0].colour == 4 &&
      marker_detail_get(m[0].detail, "target", v, sizeof v) && !strcmp(v, "PU_Human-NineTails-Grunt-Male-Grunt_10") &&
      marker_detail_get(m[0].detail, "weapon", v, sizeof v) && !strcmp(v, "GATS_BallisticGatling_Mounted_S1") &&
      marker_detail_get(m[0].detail, "damage", v, sizeof v) && !strcmp(v, "Bullet") &&
      marker_detail_get(m[0].detail, "zone", v, sizeof v) && !strcmp(v, "OOC_Stanton_3a_Lyria"));
    T(sc_line(&s, AM_DEATH, kill, false, m, 8) == 0);
    // A death: the killer's weapon by its name when its class is unknown, another player as "player", never their
    // handle; killing oneself has no killer
    T(sc_line(&s, ev, "<2026-11-27T10:06:00.000Z> [Notice] <Actor Death> CActor::Kill: 'Pilot-1_A' [123456789013] in zone "
                      "'ANVL_Valkyrie_PU_AI_NT_QIG_1234567890123' killed by 'Pilot-2_B' [123456789015] using 'BEHR_LaserCannon_S5_1234567890123' "
                      "[Class unknown] with damage type 'VehicleDestruction' from direction x: 0, y: 0, z: 0", false, m, 8) == 1 &&
      !strcmp(m[0].note, "Death") && m[0].colour == 1 && marker_detail_get(m[0].detail, "killer", v, sizeof v) && !strcmp(v, "player") &&
      marker_detail_get(m[0].detail, "weapon", v, sizeof v) && !strcmp(v, "BEHR_LaserCannon_S5") &&
      marker_detail_get(m[0].detail, "zone", v, sizeof v) && !strcmp(v, "ANVL_Valkyrie_PU_AI_NT_QIG"));
    T(sc_line(&s, ev, "<2026-11-27T10:07:00.000Z> [Notice] <Actor Death> CActor::Kill: 'Pilot-1_A' [1] in zone 'Stanton1' killed by "
                      "'Pilot-1_A' [1] using 'unknown' [Class unknown] with damage type 'Crash' from direction x: 0", false, m, 8) == 1 &&
      !strcmp(m[0].note, "Death: suicide") && !marker_detail_get(m[0].detail, "killer", v, sizeof v));
    T(sc_line(&s, ev, "<2026-11-27T10:07:10.000Z> [Notice] <Actor Death> CActor::Kill: 'Pilot-2_B' [2] in zone 'Stanton1' killed by "
                      "'Pilot-1_A' [1] using 'x' [Class x] with damage type 'Bullet' from", false, m, 8) == 1 &&
      !strcmp(m[0].note, "Kill") && marker_detail_get(m[0].detail, "target", v, sizeof v) && !strcmp(v, "player"));
    T(sc_line(&s, ev, "<2026-11-27T10:07:20.000Z> [Notice] <Actor Death> CActor::Kill: 'Pilot-1_A' [1] in zone 'Stanton1' killed by "
                      "'PU_Pilots-Human-Criminal-Gunner_Light_123456789012' [3] using 'x' [Class x] with damage type 'Bullet' from",
                      false, m, 8) == 1 &&
      marker_detail_get(m[0].detail, "killer", v, sizeof v) && !strcmp(v, "PU_Pilots-Human-Criminal-Gunner_Light"));
    T(sc_line(&s, ev, "<2026-11-27T10:07:30.000Z> [Notice] <Actor Death> CActor::Kill: 'Pilot-3_C' [1] in zone 'Stanton1' killed by "
                      "'Pilot-2_B' [2] using 'x' [Class x] with damage type 'Bullet' from", false, m, 8) == 0); // not the player's
    T(sc_line(&s, ev, "<2026-11-27T10:08:00.000Z> Logged an incap.! nickname: Pilot-1_A, causes: [Bleed (0.350000 damage)]", false, m, 8) == 1 &&
      !strcmp(m[0].note, "Downed") && !strcmp(m[0].detail, "cause=Bleed"));
    T(sc_line(&s, ev, "<2026-11-27T10:08:00.000Z> Logged an incap.! nickname: Pilot-2_B, causes: [Bleed (0.350000 damage)]", false, m, 8) == 0);
    // The menu's spawn is none; the universe's after Join PU is, until the game goes back to the menu
    const char *spawned = "<2026-11-14T14:38:46.099Z> [CSessionManager::OnClientSpawned] Spawned!";
    T(sc_line(&s, ev, spawned, false, m, 8) == 0);
    T(sc_line(&s, ev, "<2026-11-14T14:41:56.901Z> [Notice] <Join PU> address[34.151.75.230] port[64344] shard[pub_apse2a_13165946_020] "
                      "locationId[-281470681677823] [Team_GameServices][GIM][Matchmaking]", false, m, 8) == 0);
    T(sc_line(&s, ev, spawned, false, m, 8) == 1 && !strcmp(m[0].note, "Spawned"));
    T(sc_line(&s, ev, "<2026-11-14T15:00:00.000Z> [CSessionManager::RequestFrontEnd] Started - RequestFrontEndReason=\"x\"!", false, m, 8) == 0);
    T(sc_line(&s, ev, spawned, false, m, 8) == 0);
    T(sc_line(&s, ev, "<2026-11-14T15:01:00.000Z> [Notice] <Join PU> address[1.2.3.4] port[1] shard[x]", true, m, 8) == 0); // read before
    T(sc_line(&s, ev, spawned, false, m, 8) == 1);
    T(sc_line(&s, ev, "<2026-11-14T14:43:20.728Z> [Notice] <SHUDEvent_OnNotification> Added notification \"Entered Hurston Dynamics "
                      "Jurisdiction: \" [0] to queue. New queue size: 1, MissionId: [00000000-0000-0000-0000-000000000000], ObjectiveId: [] "
                      "[Team_CoreGameplayFeatures][Missions][Comms]", false, m, 8) == 1 && !strcmp(m[0].note, "Entered Hurston Dynamics Jurisdiction"));
    // HUD notifications: contracts with their titles, zones
    T(sc_line(&s, ev, "<2026-11-27T10:10:00.000Z> [Notice] <SHUDEvent_OnNotification> Added notification \"Contract Accepted:  Standard | "
                      "<EM3>DIRECT</EM3> Small Haul | Rappel > Jackson's Swap <EM4>[JS]*</EM4>: \" [16] to queue. New queue size: 8, MissionId: [x]",
              false, m, 8) == 1 && !strcmp(m[0].note, "Contract accepted") && m[0].colour == 5 &&
      marker_detail_get(m[0].detail, "contract", v, sizeof v) && !strcmp(v, "Standard | DIRECT Small Haul | Rappel > Jackson's Swap [JS]*"));
    T(sc_line(&s, ev, "<2026-11-27T10:30:00.000Z> [Notice] <SHUDEvent_OnNotification> Added notification \"Contract Complete: Big Delivery: \" [3] to queue.",
              false, m, 8) == 1 && !strcmp(m[0].note, "Contract complete") && m[0].colour == 3 && !strcmp(m[0].detail, "contract=Big Delivery"));
    T(sc_line(&s, AM_CONTRACT, "<2026-11-27T10:30:00.000Z> [Notice] <SHUDEvent_OnNotification> Added notification \"Contract Complete: Big Delivery: \" [3] to queue.",
              false, m, 8) == 0);
    T(sc_line(&s, ev, "<2026-11-27T10:31:00.000Z> [Notice] <SHUDEvent_OnNotification> Added notification \"Leaving Armistice Zone\" [3] to queue.", false, m, 8) == 1 &&
      !strcmp(m[0].note, "Left armistice zone") && m[0].colour == 6);
    T(sc_line(&s, ev, "<2026-11-27T10:31:00.000Z> [Notice] <SHUDEvent_OnNotification> Added notification \"Entering Armistice Zone: \" [3] to queue.", false, m, 8) == 1 &&
      !strcmp(m[0].note, "Armistice zone"));
    T(sc_line(&s, ev, "<2026-11-27T10:32:00.000Z> [Notice] <SHUDEvent_OnNotification> Added notification \"Entered People's Alliance Jurisdiction: \" [3] to queue.",
              false, m, 8) == 1 && !strcmp(m[0].note, "Entered People's Alliance Jurisdiction"));
    T(sc_line(&s, ev, "<2026-11-27T10:32:00.000Z> [Notice] <SHUDEvent_OnNotification> Added notification \"Entered Monitored Space: \" [3] to queue.", false, m, 8) == 0);
    T(sc_line(&s, ev, "<2026-11-27T10:32:00.000Z> [Notice] <SHUDEvent_OnNotification> Added notification \"Received Blueprint: Bolide: \" [32] to queue.", false, m, 8) == 0);
    // A quantum jump once per target; a jump to another system
    const char *qt = "<2026-11-27T10:40:00.000Z> [Notice] <Quantum Navtarget> CSCItemQuantumDrive::RmMulticastOnQTToPoint : Local client user "
                     "Pilot-1_A[123456789013] received QT data for Entity:RSI_Aurora_123456789016[123456789016] to Target Stanton1b_Aberdeen_123456789017 [x]";
    T(sc_line(&s, ev, qt, false, m, 8) == 1 && !strcmp(m[0].note, "Quantum jump") && !strcmp(m[0].detail, "to=Stanton1b_Aberdeen"));
    T(sc_line(&s, ev, qt, false, m, 8) == 0);
    T(sc_line(&s, ev, "<2026-11-27T10:50:00.000Z> [Notice] <Changing Solar System> CSystem::Change: Client entity Pilot-1_A [1] "
                      "changing system from Stanton to Pyro [Team_x]", false, m, 8) == 1 && !strcmp(m[0].note, "Jump to Pyro") &&
      !strcmp(m[0].detail, "from=Stanton;to=Pyro"));
    T(am_events_parse("contract,zone,travel,spawn", ev) == (AM_CONTRACT | AM_ZONE | AM_TRAVEL | AM_SPAWN));
}

// Rust's output_log.txt: deaths with who, kills and downs out of the combat log, each once across its prints
TEST(test_rust)
{
    // Lines in the shape of a real log, with made-up players, and a fall. Its two non-ASCII names go in as UTF-8
    // bytes: a Cyrillic one, "<ru> RAMPAGE", and a Korean one
    static const u8 ru[] = {0xD0, 0x9F, 0xD0, 0xB5, 0xD1, 0x82, 0xD1, 0x8F, 0};
    static const u8 ko[] = {0xED, 0x95, 0x98, 0xEB, 0x8A, 0x98, 0};
    char ru_name[32];
    snprintf(ru_name, sizeof ru_name, "%s RAMPAGE", (const char *)ru);
    static const char form[] =
        "2026-11-25T11:32:14.389Z|0x5c28|You died: killed by Marlow (76561198000000011)\n"
        "2026-11-25T11:50:46.587Z|0x5c28|You died: killed by Captain Wobble (76561198000000012)\n"
        "2026-11-25T12:20:20.446Z|0x5c28|You died: killed by %s RAMPAGE (76561198000000013)\n"
        "2026-11-25T13:40:59.375Z|0x5c28|time    attacker       target                      weapon                 ammo                      area    distance old_hp new_hp info   hits integrity travel mismatch desync \n"
        "468.07s you            player_505050               pistol_semiauto.entity pistolbullet              head    16.8m    52.6   0.0    killed 0    1.00      0.06s  0.00m    48     \n"
        "+ 5 events in the last 10 seconds\n"
        "2026-11-25T13:41:01.331Z|0x5c28|time    attacker       target                      weapon                 ammo                      area    distance old_hp new_hp info   hits integrity travel mismatch desync \n"
        "470.02s you            player_505050               pistol_semiauto.entity pistolbullet              head    16.8m    52.6   0.0    killed 0    1.00      0.06s  0.00m    48     \n"
        "+ 5 events in the last 10 seconds\n"
        "2026-11-25T13:41:08.644Z|0x5c28|time    attacker       target                      weapon                 ammo                      area    distance old_hp new_hp info    hits integrity travel mismatch desync \n"
        "477.33s you            player_505050               pistol_semiauto.entity pistolbullet              head    16.8m    52.6   0.0    killed  0    1.00      0.06s  0.00m    48     \n"
        "27.16s  you            player_6060606              pistol_semiauto.entity pistolbullet              stomach 33.9m    89.5   79.6           0    1.00      0.12s  0.00m    108    \n"
        "14.52s  player_6060606 you                         ak47u.entity           riflebullet               arm     17.4m    11.8   7.0    wounded 0    1.00      0.05s  0.00m    38     \n"
        "UnityEngine.DebugLogHandler:Internal_Log(LogType, LogOption, String, Object)\n"
        "2026-11-25T13:41:11.284Z|0x5c28|You died: killed by %s (76561198000000014)\n"
        "2026-11-25T13:45:00.000Z|0x5c28|You died: Fall\n";
    static char log[sizeof form + 64];
    snprintf(log, sizeof log, form, (const char *)ru, (const char *)ko);
    static RustMark m[16];
    T(rust_marks(log, m, 16) == 7);
    char v[128];
    T(m[0].event == AM_DEATH && m[0].t_us == rust_time("2026-11-25T11:32:14.389Z|") && !strcmp(m[0].note, "Death"));
    T(marker_detail_get(m[0].detail, "killer", v, sizeof v) && !strcmp(v, "Marlow"));
    T(marker_detail_get(m[0].detail, "steam_id", v, sizeof v) && !strcmp(v, "76561198000000011"));
    T(marker_detail_get(m[1].detail, "killer", v, sizeof v) && !strcmp(v, "Captain Wobble"));
    T(marker_detail_get(m[2].detail, "killer", v, sizeof v) && !strcmp(v, ru_name));
    T(marker_detail_get(m[2].detail, "steam_id", v, sizeof v) && !strcmp(v, "76561198000000013"));
    // The kill, in three prints, is one: a headshot, at the first print less its age
    T(m[3].event == AM_KILL && !strcmp(m[3].note, "Headshot") && m[3].t_us == rust_time("2026-11-25T13:40:59.375Z|") - 468070000);
    T(marker_detail_get(m[3].detail, "target", v, sizeof v) && !strcmp(v, "player_505050"));
    T(marker_detail_get(m[3].detail, "weapon", v, sizeof v) && !strcmp(v, "pistol_semiauto"));
    T(marker_detail_get(m[3].detail, "distance", v, sizeof v) && !strcmp(v, "16.8m"));
    T(m[4].event == AM_DOWNED && !strcmp(m[4].note, "Downed") && m[4].t_us == rust_time("2026-11-25T13:41:08.644Z|") - 14520000);
    T(marker_detail_get(m[4].detail, "attacker", v, sizeof v) && !strcmp(v, "player_6060606"));
    T(marker_detail_get(m[5].detail, "killer", v, sizeof v) && !strcmp(v, (const char *)ko));
    T(m[6].event == AM_DEATH && !strcmp(m[6].note, "Death: Fall") && !m[6].detail[0]);
    T(rust_time("2026-11-25 13:45:00|x") == 0 && rust_marks("", m, 16) == 0 && rust_marks(log, m, 2) == 2);
    // A name with brackets of its own, and no id
    T(rust_marks("2026-11-25T13:45:00.000Z|0x1|You died: killed by [AB] (x) (76561198000000001)\n"
                 "2026-11-25T13:46:00.000Z|0x1|You died: killed by Scientist\n", m, 16) == 2);
    T(marker_detail_get(m[0].detail, "killer", v, sizeof v) && !strcmp(v, "[AB] (x)"));
    T(marker_detail_get(m[1].detail, "killer", v, sizeof v) && !strcmp(v, "Scientist"));
    T(!marker_detail_get(m[1].detail, "steam_id", v, sizeof v));
    // The account played as, kept on this PC; a join at its map's load, named by its welcome
    T(rust_marks("2026-11-25T11:25:28.375Z|0x1|SteamID: 76561198000000002 (A Name That Is Thirty-Two Chars)\n"
                 "2026-11-25T11:25:58.517Z|0x1|Loading custom map from https://maps.example/a.map\n"
                 "2026-11-25T11:26:28.867Z|0x1|<size=45><color=#ffff00>Welcome to</color> <color=#FF5B33>Some.GG</color></size>\n",
                 m, 16) == 2);
    T(m[0].event == AM_ACCOUNT && !strcmp(m[0].note, "Playing as A Name That Is Thirty-Two Chars") && marker_local(m[0].detail));
    T(marker_detail_get(m[0].detail, "steam_id", v, sizeof v) && !strcmp(v, "76561198000000002"));
    T(m[1].event == AM_SERVER && !strcmp(m[1].note, "Joined server") && m[1].t_us == rust_time("2026-11-25T11:25:58.517Z|"));
    T(marker_detail_get(m[1].detail, "server", v, sizeof v) && !strcmp(v, "Some.GG"));
    // A server join never makes a band: hours go by reloading into one
    T(!marker_detail_get(m[1].detail, "span", v, sizeof v) && !marker_detail_get(m[1].detail, "span_end", v, sizeof v));
    T(!(AM_GAMES[AMG_RUST].events & (AM_RAID_START | AM_RAID_END)));
    T(marker_detail_get(m[1].detail, "map", v, sizeof v) && !strcmp(v, "https://maps.example/a.map"));
    T(!marker_local(m[1].detail) && marker_local("x=1;local=1") && !marker_local("x=1"));
    // A map whose welcome never comes is joined unnamed once the log runs on; a welcome with no map is a join
    T(rust_marks("2026-11-25T11:00:00.000Z|0x1|Loading custom map from https://maps.example/b.map\n"
                 "2026-11-25T11:05:00.000Z|0x1|<color=#fff>Welcome to Other</color>\n", m, 16) == 2);
    T(m[0].t_us == rust_time("2026-11-25T11:00:00.000Z|") && !marker_detail_get(m[0].detail, "server", v, sizeof v));
    T(marker_detail_get(m[0].detail, "map", v, sizeof v) && !strcmp(v, "https://maps.example/b.map"));
    T(m[1].t_us == rust_time("2026-11-25T11:05:00.000Z|") && marker_detail_get(m[1].detail, "server", v, sizeof v) &&
      !strcmp(v, "Other") && !marker_detail_get(m[1].detail, "map", v, sizeof v));
    // A map just loaded still waits; a SteamID line without its name is not an account
    T(rust_marks("2026-11-25T11:00:00.000Z|0x1|Loading custom map from https://maps.example/c.map\n"
                 "2026-11-25T11:00:30.000Z|0x1|SteamID: 76561198000000002\n", m, 16) == 0);

    // The bind line for a key, from keys.cfg as Rust writes it: the key keeps what it does
    char bl[160];
    const char *cfg = "bind space +jump\r\nbind tab inventory.togglecrafting\r\n"
                      "bind e +use;+nextskin;+nextskin\r\nbind f1 consoletoggle;combatlog\r\nbind f13 no_input\r\n"
                      "bind f14 demo.pause\r\nbind f15 demo.resume\r\nbind mouse0 +attack\r\n"
                      "bind backquote consoletoggle\r\nbind joy0 +rocket.maxfishpertype 0\r\n";
    T(!rust_bind_line(cfg, "space", bl, sizeof bl) && !strcmp(bl, "bind space +jump;combatlog"));
    T(rust_bind_line(cfg, "f1", bl, sizeof bl) && !strcmp(bl, "bind f1 consoletoggle;combatlog"));
    T(!rust_bind_line(cfg, "f15", bl, sizeof bl) && !strcmp(bl, "bind f15 demo.resume;combatlog"));
    T(!rust_bind_line(cfg, "f16", bl, sizeof bl) && !strcmp(bl, "bind f16 combatlog"));
    T(rust_bind_line("bind space +jump\nbind space \"+jump; combatlog\"\n", "space", bl, sizeof bl));
    T(!rust_bind_line("bind space \"+jump\"\n", "space", bl, sizeof bl) && !strcmp(bl, "bind space \"+jump;combatlog\""));
    T(!rust_bind_line("bind f15 combatlogs\nbind f150 combatlog\n", "f15", bl, sizeof bl) && !rust_bind_line("", "f15", bl, sizeof bl));

    // keys.cfg written: combatlog added to the key's own line and nothing else changed, then taken out to give the
    // file back as it was
    typedef char Cfg[1024];
    auto set = [&](Cfg &out, const char *text, const char *key, bool on) -> const char * {
        char *o = rust_cfg_set(text, key, on);
        str_set(out, o ? o : "(none)");
        free(o);
        return out;
    };
    Cfg sp, f15, f16, t1, t2, want;
    set(sp, cfg, "space", true);
    snprintf(want, sizeof want, "bind space +jump;combatlog\r\n%s", cfg + strlen("bind space +jump\r\n"));
    T(!strcmp(sp, want));
    T(!strcmp(set(t1, sp, "space", true), "(none)") && !strcmp(set(t1, sp, "space", false), cfg));
    set(f15, sp, "f15", true);
    T(strstr(f15, "\r\nbind f15 demo.resume;combatlog\r\nbind mouse0 +attack\r\n") && strlen(f15) == strlen(sp) + 10);
    set(t1, f15, "f15", false);
    T(!strcmp(set(t2, t1, "space", false), cfg));
    snprintf(want, sizeof want, "%.*sbind f1 consoletoggle\r\n%s", (int)(strstr(cfg, "bind f1 ") - cfg), cfg, strstr(cfg, "bind f13"));
    T(!strcmp(set(t1, cfg, "f1", false), want));
    T(!strcmp(set(t1, cfg, "tab", false), "(none)"));
    // A key with no line gets one at the end, in the file's line breaks, and goes again whole
    set(f16, cfg, "f16", true);
    snprintf(want, sizeof want, "%sbind f16 combatlog\r\n", cfg);
    T(!strcmp(f16, want) && !strcmp(set(t1, f16, "f16", false), cfg));
    T(!strcmp(set(t1, "bind a +left", "f15", true), "bind a +left\nbind f15 combatlog\n"));
    T(!strcmp(set(t1, "bind f15 \"combatlog\"\r\nbind a b\r\n", "f15", false), "bind a b\r\n"));
    T(!strcmp(set(t1, "bind space \"+jump; combatlog\"\n", "space", false), "bind space \"+jump\"\n"));
    T(!strcmp(set(t1, "bind space combatlog;+jump;combatlog\n", "space", false), "bind space +jump\n"));
    T(!strcmp(set(t1, "bind space \"+jump\"\n", "space", true), "bind space \"+jump;combatlog\"\n"));
    // The key pressed after a death: F15 when bound, else one bound to combatlog alone, else F15
    char dk[16];
    T(!rust_death_key(cfg, dk) && !strcmp(dk, "f15"));
    T(rust_death_key(f15, dk) && !strcmp(dk, "f15"));
    T(rust_death_key("bind f1 consoletoggle;combatlog\nbind mouse3 combatlog\nbind f13 combatlog\n", dk) && !strcmp(dk, "f13"));
    T(rust_key_vk("f15") == VK_F15 && rust_key_vk("f1") == VK_F1 && rust_key_vk("f24") == VK_F24 && rust_key_vk("k") == 'K' &&
      rust_key_vk("7") == '7' && !rust_key_vk("f25") && !rust_key_vk("mouse3") && !rust_key_vk("f1x"));
    // The press: down then up, due from its moment for RUST_EVERY
    INPUT in[2];
    rust_key_inputs(VK_F15, in);
    T(in[0].type == INPUT_KEYBOARD && in[0].ki.wVk == VK_F15 && !in[0].ki.dwFlags && in[1].ki.wVk == VK_F15 && in[1].ki.dwFlags == KEYEVENTF_KEYUP);
    T(!rust_press_due(99, 100) && rust_press_due(100, 100) && rust_press_due(100 + RUST_EVERY, 100) && !rust_press_due(101 + RUST_EVERY, 100) && !rust_press_due(5, 0));

    // The watcher: each mark once, also after a restart (rust.tsv), and none it wasn't asked for
    Path keep = g_app.paths.local_dir, home;
    wchar_t temp[MAX_PATH], file[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(home.s, MAX_PATH, L"%srekodr-tests-rust-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(home.s, 0);
    g_app.paths.local_dir = home;
    swprintf(file, MAX_PATH, L"%s\\output_log.txt", home.s);
    FILE *o = _wfopen(file, L"wb");
    fwrite(log, 1, strlen(log), o);
    fclose(o);
    Event e;
    while (event_take(&e)) {}
    auto poll = [&]() {
        g_rust.next = 0, g_rust.size = 0;
        rust_poll();
        i32 n = 0;
        while (event_take(&e)) {
            n += e.kind == EV_MARKER;
            if (e.kind == EV_MARKER && strstr(e.text, "Marlow")) T(!strcmp(e.text, "Death\tevent=death;killer=Marlow;steam_id=76561198000000011"));
        }
        return n;
    };
    g_rust = {};
    wcscpy_s(g_rust.dir, home.s);
    g_am.events[AMG_RUST] = AM_DEATH;
    T(poll() == 5 && poll() == 0);
    g_am.events[AMG_RUST] = AM_DEATH | AM_KILL;
    g_rust.loaded = false; // a restart: only the kill is new
    T(poll() == 1 && g_rust.press_at == 0); // print on death is off, and these deaths are old
    g_rust.loaded = false;
    T(poll() == 0);
    g_am.events[AMG_RUST] = 0;
    g_rust = {};
    g_app.paths.local_dir = keep;
    DeleteFileW(file);
    swprintf(file, MAX_PATH, L"%s\\rust.tsv", home.s);
    DeleteFileW(file);
    RemoveDirectoryW(home.s);
}

// Chapters: wall clock to file time across a gap, sorted, titles escaped
TEST(test_chapters)
{
    Piece pieces[2] = {{1000000, 5000000, 0}, {9000000, 12000000, 4000000}}; // a 4 s gap; 7 s in all
    Chapter ch[5] = {{10000000, "second; part=2"}, {2000000, "Marker"}, {6000000, "in the gap"},
                     {2000000, "same ms"}, {1000000, "a\nb"}};
    char out[1024];
    T(chapters_text(pieces, 2, 7000000, ch, 5, "Game", out, sizeof out) == 3);
    T(!strcmp(out, ";FFMETADATA1\n"
                   "[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=1000\ntitle=a b\n"
                   "[CHAPTER]\nTIMEBASE=1/1000\nSTART=1000\nEND=5000\ntitle=Marker\n"
                   "[CHAPTER]\nTIMEBASE=1/1000\nSTART=5000\nEND=7000\ntitle=second\\; part\\=2\n"));
    T(chapters_text(pieces, 2, 7000000, ch, 5, "Game", out, 40) == 0); // doesn't fit: none
    Chapter late[1] = {{3000000, "Late"}}; // the first after the start: a lead chapter from 0
    T(chapters_text(pieces, 2, 7000000, late, 1, "Game", out, sizeof out) == 2);
    T(!strcmp(out, ";FFMETADATA1\n"
                   "[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=2000\ntitle=Game\n"
                   "[CHAPTER]\nTIMEBASE=1/1000\nSTART=2000\nEND=7000\ntitle=Late\n"));
    // The same as XMP markers, for Premiere: in ms, without the lead, names escaped
    static char xmp[4096];
    Chapter two[2] = {{3000000, "Kill & <run>"}, {10000000, "Round"}};
    T(chapters_text(pieces, 2, 7000000, two, 2, "Game", out, sizeof out, xmp, sizeof xmp) == 3);
    T(strstr(xmp, "<xmpDM:frameRate>f1000</xmpDM:frameRate>") && !strstr(xmp, ">Game<"));
    T(strstr(xmp, "<xmpDM:startTime>2000</xmpDM:startTime><xmpDM:duration>0</xmpDM:duration>"
                  "<xmpDM:name>Kill &amp; &lt;run&gt;</xmpDM:name>"));
    T(strstr(xmp, "<xmpDM:startTime>5000</xmpDM:startTime>") && strstr(xmp, "<?xpacket end=\"w\"?>"));
    T(chapters_text(pieces, 2, 7000000, two, 2, "Game", out, sizeof out, xmp, 64) == 3 && !xmp[0]); // too small: none
    // xmp_append: XMP's uuid box after what's there
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path mp4 = {}, xf = {};
    swprintf(mp4.s, MAX_PATH, L"%srekodr-test-xmp-%u.mp4", temp, GetCurrentProcessId());
    swprintf(xf.s, MAX_PATH, L"%srekodr-test-xmp-%u.xmp", temp, GetCurrentProcessId());
    FILE *f = _wfopen(mp4.s, L"wb");
    fwrite("12345678", 1, 8, f);
    fclose(f);
    f = _wfopen(xf.s, L"wb");
    fwrite("<x/>", 1, 4, f);
    fclose(f);
    xmp_append(mp4, xf, 0);
    u8 got[64] = {};
    f = _wfopen(mp4.s, L"rb");
    size_t n = fread(got, 1, sizeof got, f);
    fclose(f);
    T(n == 8 + 8 + 16 + 4 && got[11] == 28 && !memcmp(got + 12, "uuid", 4) && !memcmp(got + 16, XMP_UUID, 16) &&
      !memcmp(got + 32, "<x/>", 4));
    DeleteFileW(mp4.s);
    DeleteFileW(xf.s);
}

// Games the list doesn't know: their folder, the store id their launcher left, and what goes to the art service
TEST(test_storeids)
{
    char f[MAX_PATH];
    bool steam;
    T(game_folder("D:/Lib/steamapps/common/Satisfactory/FactoryGame/Binaries/Win64/FactoryGame-Win64-Shipping.exe", f, sizeof f, &steam) &&
      !strcmp(f, "Satisfactory") && steam);
    T(game_folder("C:/Games/Celeste/Celeste.exe", f, sizeof f, &steam) && !strcmp(f, "Celeste") && !steam);
    T(game_folder("C:/Games/Foo Bar/bin/x64/foo.exe", f, sizeof f, &steam) && !strcmp(f, "Foo Bar"));
    T(!game_folder("C:/foo.exe", f, sizeof f, &steam) && !game_folder("C:/bin/foo.exe", f, sizeof f, &steam));
    T(!game_folder("D:/Lib/steamapps/common/x.exe", f, sizeof f, &steam));
    // a folder that could name the player is never sent
    T(!game_folder("C:/Users/Sam/game.exe", f, sizeof f, &steam));
    T(!game_folder("C:/Users/Sam/Downloads/game.exe", f, sizeof f, &steam));
    T(!game_folder("C:/Users/Sam/OneDrive - Acme/Desktop/bin/game.exe", f, sizeof f, &steam));
    T(game_folder("C:/Users/Sam/AppData/Local/Programs/Foo/foo.exe", f, sizeof f, &steam) && !strcmp(f, "Foo"));
    {
        wchar_t me[128];
        char path[400], mine[384];
        if (GetEnvironmentVariableW(L"USERNAME", me, COUNT(me))) {
            wide_to_utf8(me, mine, sizeof mine);
            snprintf(path, sizeof path, "D:/%s/game.exe", mine);
            T(!game_folder(path, f, sizeof f, &steam));
        }
    }

    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    char root[MAX_PATH * 2], p[MAX_PATH * 3], body[2048];
    wide_to_utf8(tmp, root, sizeof root);
    for (char *c = root; *c; c++)
        if (*c == '\\') *c = '/';
    snprintf(root + strlen(root), sizeof root - strlen(root), "rekodr-test-stores-%lu", GetCurrentProcessId());
    snprintf(p, sizeof p, "%s/Lib/steamapps/common/Hollow Knight", root);
    make_dirs(p);
    snprintf(p, sizeof p, "%s/Lib/steamapps/appmanifest_367520.acf", root);
    put_text(p, "\"AppState\"\n{\n\t\"appid\"\t\t\"367520\"\n\t\"name\"\t\t\"Hollow Knight\"\n\t\"installdir\"\t\t\"Hollow Knight\"\n}\n");
    snprintf(p, sizeof p, "%s/Lib/steamapps/appmanifest_10.acf", root);
    put_text(p, "\"AppState\"\n{\n\t\"installdir\"\t\t\"Hollow\"\n}\n");
    snprintf(p, sizeof p, "%s/Lib/steamapps/common/Hollow Knight/hollow_knight.exe", root);
    T(steam_app_for(p, "Hollow Knight") == 367520 && steam_app_for(p, "hollow knight") == 367520 && !steam_app_for(p, "Silksong"));
    T(exe_clues("hollow_knight.exe", p, "Hollow Knight", false, 0, body, sizeof body) &&
      !strcmp(body, "{\"exe\":\"hollow_knight.exe\",\"folder\":\"Hollow Knight\",\"dirs\":[\"steamapps\",\"common\",\"Hollow Knight\"],"
                    "\"name\":\"Hollow Knight\",\"steam\":367520}"));
    T(!strstr(body, "rekodr-test-stores"));

    snprintf(p, sizeof p, "%s/GOG/Witcher 3/bin/x64", root);
    make_dirs(p);
    snprintf(p, sizeof p, "%s/GOG/Witcher 3/goggame-1207664643.info", root);
    put_text(p, "{}");
    snprintf(p, sizeof p, "%s/GOG/Witcher 3/bin/x64/witcher3.exe", root);
    T(gog_game_for(p) == 1207664643ull);
    T(exe_clues("witcher3.exe", p, "", false, ",\"args_has\":[]", body, sizeof body) &&
      !strcmp(body, "{\"exe\":\"witcher3.exe\",\"folder\":\"Witcher 3\",\"dirs\":[\"Witcher 3\",\"bin\",\"x64\"],"
                    "\"gog\":\"1207664643\",\"args_has\":[]}"));

    // Epic: the AppName of the launcher's manifest whose install folder holds the exe
    {
        wchar_t keep[MAX_PATH] = L"";
        DWORD had = GetEnvironmentVariableW(L"ProgramData", keep, MAX_PATH);
        snprintf(p, sizeof p, "%s/PD/Epic/EpicGamesLauncher/Data/Manifests", root);
        make_dirs(p);
        snprintf(p, sizeof p, "%s/Epic/Fall Guys", root);
        make_dirs(p);
        char item[1024], at[MAX_PATH * 3];
        i32 an = 0;
        for (const char *c = root; *c && an < (i32)sizeof at - 2; c++) {
            if (*c == '/') { at[an++] = '\\'; at[an++] = '\\'; }
            else at[an++] = *c;
        }
        at[an] = 0;
        snprintf(item, sizeof item, "{\"AppName\":\"Fall\",\"InstallLocation\":\"%s\\\\Epic\\\\Fall Guys\"}", at);
        snprintf(p, sizeof p, "%s/PD/Epic/EpicGamesLauncher/Data/Manifests/1.item", root);
        put_text(p, item);
        snprintf(p, sizeof p, "%s/PD", root);
        Path pd = {};
        utf8_to_wide(p, pd.s, MAX_PATH);
        SetEnvironmentVariableW(L"ProgramData", pd.s);
        char epic[128];
        snprintf(p, sizeof p, "%s/Epic/Fall Guys/FallGuys_client.exe", root);
        T(epic_app_for(p, epic, sizeof epic) && !strcmp(epic, "Fall"));
        T(exe_clues("FallGuys_client.exe", p, "", false, 0, body, sizeof body) && strstr(body, ",\"epic\":\"Fall\"}"));
        snprintf(p, sizeof p, "%s/Epic/Fall Guys Two/x.exe", root);
        T(!epic_app_for(p, epic, sizeof epic));
        SetEnvironmentVariableW(L"ProgramData", had ? keep : 0);
    }

    // Not a game and not from a store: not asked about. Sorted as a Game: asked about with what there is.
    snprintf(p, sizeof p, "%s/Tools/Thing/thing.exe", root);
    T(!exe_clues("thing.exe", p, "Thing", false, 0, body, sizeof body));
    T(exe_clues("thing.exe", p, "Thing", true, 0, body, sizeof body) &&
      !strncmp(body, "{\"exe\":\"thing.exe\",\"folder\":\"Thing\",\"dirs\":[", 38) &&
      strstr(body, "\"Tools\",\"Thing\"],\"name\":\"Thing\"}"));
    // Folders that could name the player are never among them
    {
        char dirs[512];
        T(exe_dirs("C:\\Users\\someone\\Desktop\\Games\\Thing\\thing.exe", dirs, sizeof dirs) &&
          !strcmp(dirs, "[\"Games\",\"Thing\"]"));
        T(!exe_dirs("C:\\thing.exe", dirs, sizeof dirs));
    }

    // A lookup's answer: the game's name and key, how it was matched, and for a shared exe what to look for
    LookAnswer ans;
    static const char by_id[] = "{\"game\":{\"key\":\"d356875221482618880\",\"name\":\"Hollow Knight\"},\"matched_by\":\"store_id\","
                                "\"confidence\":0.99,\"art\":{\"icon\":null,\"hero\":null,\"cover\":null},\"v\":\"7\"}";
    T(lookup_parse(by_id, sizeof by_id - 1, &ans) && !strcmp(ans.name, "Hollow Knight") && !strcmp(ans.key, "d356875221482618880") &&
      !strcmp(ans.how, "store_id") && ans.confidence > 0.98f && !ans.ask_args[0] && !ans.software);
    static const char software[] = "{\"game\":{\"key\":\"s1\",\"name\":\"Wallpaper Engine\"},\"matched_by\":\"store_id\","
                                   "\"confidence\":0.99,\"art\":{},\"steam_type\":\"software\",\"v\":\"7\"}";
    T(lookup_parse(software, sizeof software - 1, &ans) && ans.software);
    const char *art_at;
    i64 art_len;
    T(answer_art(by_id, sizeof by_id - 1, &art_at, &art_len) && art_len == 38 && art_at[0] == '{');
    static const char shared_exe[] = "{\"game\":null,\"ask_args\":[\"-game garrysmod\",\"-game cstrike\"],\"v\":\"7\"}";
    T(lookup_parse(shared_exe, sizeof shared_exe - 1, &ans) && !ans.name[0] && !strcmp(ans.ask_args, "-game garrysmod\n-game cstrike"));
    char has[256];
    args_has_json(ans.ask_args, "hl2.exe -GAME garrysmod -windowed", has, sizeof has);
    T(!strcmp(has, "[\"-game garrysmod\"]"));
    args_has_json(ans.ask_args, "\"C:\\hl2.exe\" -game \"garrysmod\"", has, sizeof has);
    T(!strcmp(has, "[\"-game garrysmod\"]"));
    // Only whole arguments count: nothing is told about part of one, such as a token's first letters
    static const char probe[] = "{\"game\":null,\"ask_args\":[\"--accesstoken a\",\"--accesstoken abc123\",\"-game gar\","
                                "\"-game\",\"net.minecraft.client.main.main\"],\"v\":\"7\"}";
    T(lookup_parse(probe, sizeof probe - 1, &ans));
    args_has_json(ans.ask_args, "launcher.exe --accesstoken=x --AccessToken abc123def -game garrysmod "
                                "net.minecraft.client.main.Main", has, sizeof has);
    T(!strcmp(has, "[\"-game\",\"net.minecraft.client.main.main\"]"));
    // Asks with other characters, more than three words or over 64 bytes are dropped, and only 20 are kept
    static const char odd[] = "{\"game\":null,\"ask_args\":[\"a\\\\b\",\"x*\",\"a  b\",\"a b c d\",\" a\",\"-game tf\","
                              "\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"]}";
    T(lookup_parse(odd, sizeof odd - 1, &ans) && !strcmp(ans.ask_args, "-game tf"));
    {
        static char many[2048];
        i32 mn = snprintf(many, sizeof many, "{\"game\":null,\"ask_args\":[");
        for (i32 i = 0; i < 25; i++) mn += snprintf(many + mn, sizeof many - mn, "%s\"-a%d\"", i ? "," : "", i);
        snprintf(many + mn, sizeof many - mn, "]}");
        T(lookup_parse(many, (i64)strlen(many), &ans) && strstr(ans.ask_args, "-a19") && !strstr(ans.ask_args, "-a20"));
    }
    static const char none[] = "{\"game\":null,\"matched_by\":\"none\",\"confidence\":0,\"art\":{}}";
    T(lookup_parse(none, sizeof none - 1, &ans) && !ans.name[0] && !strcmp(ans.how, "none") && !ans.not_game);
    static const char not_game[] = "{\"game\":null,\"matched_by\":\"not_game\",\"confidence\":1,\"art\":{}}";
    T(lookup_parse(not_game, sizeof not_game - 1, &ans) && !ans.name[0] && ans.not_game && !ans.software);
    T(!lookup_parse("{\"error\":1}", 11, &ans));

    // A game picked by hand is told to the service, what it was shown as and what it is now, with both keys;
    // nothing is sent for a name with no key, or when the name didn't change
    {
        static Config saved;
        saved = g_app.config;
        bool online = g_gamedb.online;
        char service[128];
        str_set(service, g_gamedb.service);
        g_gamedb.online = true;
        str_set(g_gamedb.service, "test.invalid");
        AppInfo app = {};
        str_set(app.exe.s, "thing.exe");
        snprintf(app.path, sizeof app.path, "%s/Tools/Thing/thing.exe", root);
        app.category = CAT_GAME;
        HANDLE wake = g_gamedb.wake;
        g_gamedb.wake = 0;
        auto renames = [](const char **body) {
            i32 n = 0;
            for (auto &q : g_gamedb.looks)
                if (q.pick && q.body) { n++; *body = q.body; }
            return n;
        };
        const char *sent = 0;
        static decltype(g_gamedb.named) named_keep;
        memcpy(named_keep, g_gamedb.named, sizeof named_keep);
        i32 named_next = g_gamedb.named_next;
        AcquireSRWLockExclusive(&g_gamedb.lock);
        gamedb_named_put_locked("Thing", "s77");
        gamedb_named_put_locked("Thing 2", "p:thing-2");
        gamedb_named_put_locked("Chess", "i9");
        gamedb_named_put_locked("Old Thing", "d123");
        ReleaseSRWLockExclusive(&g_gamedb.lock);
        gamedb_pick(app, "thing", "No Such Game Typed");
        T(renames(&sent) == 0);
        gamedb_pick(app, "Thing", "Thing");
        T(renames(&sent) == 0);
        gamedb_pick(app, "", "Thing");
        T(renames(&sent) == 1 && strstr(sent, "{\"exe\":\"thing.exe\",\"folder\":\"Thing\",\"dirs\":[") &&
          strstr(sent, "],\"to_key\":\"s77\",\"to\":\"Thing\",\"from_key\":\"\"}"));
        // with the clues its lookup sent, when there was one, and the key of what it was shown as
        last_look_put("thing.exe", "{\"exe\":\"thing.exe\",\"folder\":\"Thing\",\"args_has\":[\"-x\"]}");
        gamedb_pick(app, "Old Thing", "Thing 2");
        T(renames(&sent) == 2 && !strcmp(sent, "{\"exe\":\"thing.exe\",\"folder\":\"Thing\",\"args_has\":[\"-x\"],"
                                                "\"to_key\":\"p:thing-2\",\"to\":\"Thing 2\",\"from_key\":\"d123\"}"));

        // A clip given a game by hand: the program longest in front during it is voted for, and a browser
        // only counts the game
        char focus[] = "100\tgame.exe\n200\trekodr.exe\n900\tfirefox.exe\n1000\tgame.exe\n";
        char exe[64];
        T(focus_longest(focus, 150, 1020, exe, sizeof exe) && !strcmp(exe, "firefox.exe"));
        char focus2[] = "100\tgame.exe\n200\trekodr.exe\n900\tfirefox.exe\n1000\tgame.exe\n";
        T(focus_longest(focus2, 0, 1500, exe, sizeof exe) && !strcmp(exe, "game.exe"));
        char focus3[] = "100\trekodr.exe\n200\t\n";
        T(!focus_longest(focus3, 0, 300, exe, sizeof exe));
        T(is_browser("Chrome.exe") && !is_browser("game.exe"));
        {
            Saving keep = g_app.saving;
            Path buffer = g_app.config.buffer_dir, save_dir = g_app.config.save_dir;
            swprintf(g_app.config.buffer_dir.s, MAX_PATH, L"%hs/clipbuf", root);
            swprintf(g_app.config.save_dir.s, MAX_PATH, L"%hs/clipsave", root);
            CreateDirectoryW(g_app.config.buffer_dir.s, 0);
            LibItem it = {};
            str_set(it.name, "Clip 1");
            str_set(it.ext, ".mp4");
            it.year = 2026;
            g_app.saving = {};
            g_app.saving.saved_loaded = true;
            g_app.saving.saved_count = 1;
            g_app.saving.saved[0].from_us = 1000;
            g_app.saving.saved[0].to_us = 5000;
            wide_to_utf8(lib_item_path(it).s, g_app.saving.saved[0].path, sizeof g_app.saving.saved[0].path);
            FILE *ff = _wfopen(path_join(g_app.config.buffer_dir, L"focus.tsv").s, L"wb");
            fputs("500\tdiscord.exe\n1500\tchrome.exe\n4800\tdiscord.exe\n", ff);
            fclose(ff);
            gamedb_clip_game(it, "", "Chess");
            T(renames(&sent) == 3 && !strcmp(sent, "{\"exe\":\"chrome.exe\",\"to_key\":\"i9\",\"to\":\"Chess\",\"from_key\":\"\"}"));
            gamedb_clip_game(it, "", "Checkers, a game with no key");
            T(renames(&sent) == 3);
            str_set(it.name, "Not saved here");
            gamedb_clip_game(it, "", "Chess");
            T(renames(&sent) == 3);
            g_app.saving = keep;
            // a shared exe is told only with the clues of the run picked for, never by its exe alone
            AppInfo java = {};
            str_set(java.exe.s, "javaw.exe");
            java.category = CAT_GAME;
            gamedb_pick(java, "", "Thing");
            T(renames(&sent) == 3);
            last_look_put("javaw.exe", "{\"exe\":\"javaw.exe\",\"args_has\":[\"-y\"]}", 4242);
            gamedb_pick(java, "", "Thing", 1111);
            T(renames(&sent) == 3);
            gamedb_pick(java, "", "Thing", 4242);
            T(renames(&sent) == 4 && strstr(sent, "\"args_has\":[\"-y\"],\"to_key\":\"s77\""));
            g_app.config.buffer_dir = buffer;
            g_app.config.save_dir = save_dir;
        }
        for (auto &q : g_gamedb.looks) {
            free(q.body);
            q = {};
        }
        memcpy(g_gamedb.named, named_keep, sizeof named_keep);
        g_gamedb.named_next = named_next;
        g_gamedb.wake = wake;
        g_gamedb.online = online;
        str_set(g_gamedb.service, service);
        g_app.config = saved;
    }

    Path w = {};
    utf8_to_wide(root, w.s, MAX_PATH);
    for (wchar_t *c = w.s; *c; c++)
        if (*c == L'/') *c = L'\\';
    remove_tree(w);
    T(GetFileAttributesW(w.s) == INVALID_FILE_ATTRIBUTES);
}

TEST(test_store_folders)
{
    // Steam's libraryfolders.vdf: each library's path, unescaped
    static const char vdf[] = "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"C:\\\\Program Files (x86)\\\\Steam\"\n"
                              "\t\t\"apps\"\n\t\t{\n\t\t\t\"228980\"\t\t\"0\"\n\t\t}\n\t}\n\t\"1\"\n\t{\n\t\t\"path\"\t\t\"E:\\\\SteamLibrary\"\n\t}\n}\n";
    char libs[4][MAX_PATH * 2];
    T(steam_libraries(vdf, libs, 4) == 2 && !strcmp(libs[0], "C:\\Program Files (x86)\\Steam") && !strcmp(libs[1], "E:\\SteamLibrary"));
    T(steam_libraries(vdf, libs, 1) == 1);
    T(steam_libraries("", libs, 4) == 0);
    char v[64];
    T(vdf_value("\"AppState\"\n{\n\t\"appid\"\t\t\"431960\"\n\t\"installdir\"\t\t\"wallpaper_engine\"\n}", "installdir", v, sizeof v) &&
      !strcmp(v, "wallpaper_engine"));
    T(!vdf_value("\"AppState\" { }", "installdir", v, sizeof v));

    // A drive's .GamingRoot: "RGBX", a count, then UTF-16 names
    static const u8 root1[] = {'R', 'G', 'B', 'X', 1, 0, 0, 0, 'X', 0, 'b', 0, 'o', 0, 'x', 0, 'G', 0, 'a', 0, 'm', 0, 'e', 0, 's', 0, 0, 0};
    char names[4][MAX_PATH * 2];
    T(gaming_root_folders(root1, sizeof root1, names, 4) == 1 && !strcmp(names[0], "XboxGames"));
    static const u8 root2[] = {'R', 'G', 'B', 'X', 2, 0, 0, 0, 'A', 0, 0, 0, 'B', 0, '\\', 0, 'C', 0, 0, 0};
    T(gaming_root_folders(root2, sizeof root2, names, 4) == 2 && !strcmp(names[0], "A") && !strcmp(names[1], "B\\C"));
    T(gaming_root_folders(root1, 6, names, 4) == 0);
    static const u8 cut[] = {'R', 'G', 'B', 'X', 9, 0, 0, 0, 'X', 0};
    T(gaming_root_folders(cut, sizeof cut, names, 4) == 1 && !strcmp(names[0], "X")); // a file cut short ends where it ends
    static const u8 other[] = {'N', 'O', 'P', 'E', 1, 0, 0, 0, 'X', 0, 0, 0};
    T(gaming_root_folders(other, sizeof other, names, 4) == 0);

    // An Epic manifest: a game's InstallLocation, never Unreal Engine's
    char at[MAX_PATH * 2];
    T(epic_item_folder("{\"AppCategories\": [\"public\", \"games\", \"applications\"], \"InstallLocation\": \"D:\\\\Epic\\\\Fortnite\"}", at,
                       sizeof at) && !strcmp(at, "D:\\Epic\\Fortnite"));
    T(!epic_item_folder("{\"AppCategories\": [\"engines/ue5\", \"engines\"], \"InstallLocation\": \"C:\\\\UE_5.6\"}", at, sizeof at));
    T(!epic_item_folder("{\"AppCategories\": [\"plugins\"], \"Note\": \"games\", \"InstallLocation\": \"C:\\\\X\"}", at, sizeof at));
    T(!epic_item_folder("{\"InstallLocation\": \"C:\\\\X\"}", at, sizeof at));

    // GOG and EA: each game key's install folder (GOG's "path", EA's "Install Dir"), when that folder is there
    {
        wchar_t temp[MAX_PATH], sub[MAX_PATH];
        GetTempPathW(MAX_PATH, temp);
        struct { const wchar_t *key, *value, *path; } games[] = {
            {L"GOG.com\\Games\\1207658930", L"path", temp},
            {L"GOG.com\\Games\\1453375253", L"path", L"Z:\\Gone\\Game"},
            {L"GOG.com\\Games\\1", 0, 0},
            {L"Respawn\\Apex", L"Install Dir", temp},
            {L"Respawn\\Titanfall2", L"Install Dir", L"Z:\\Gone\\Titanfall2"},
            {L"Respawn\\Launcher", L"ClientPath", temp},
            {L"Uninstall\\Overwatch", L"InstallLocation", temp},
            {L"Uninstall\\Battle.net", L"InstallLocation", temp},
            {L"Uninstall\\Other", L"InstallLocation", temp},
        };
        for (auto &g : games) {
            HKEY h;
            swprintf(sub, MAX_PATH, L"Software\\RekodrTest\\%ls", g.key);
            if (RegCreateKeyExW(HKEY_CURRENT_USER, sub, 0, 0, 0, KEY_SET_VALUE | KEY_WOW64_32KEY, 0, &h, 0) != ERROR_SUCCESS) continue;
            if (g.value) RegSetValueExW(h, g.value, 0, REG_SZ, (const BYTE *)g.path, (DWORD)((wcslen(g.path) + 1) * sizeof(wchar_t)));
            RegCloseKey(h);
        }
        char want[MAX_PATH * 2];
        wide_to_utf8(temp, want, sizeof want);
        size_t wl = strlen(want);
        while (wl > 3 && want[wl - 1] == '\\') want[--wl] = 0;
        static StoreFolder got[4];
        i32 gn = 0;
        reg_game_folders(HKEY_CURRENT_USER, L"Software\\RekodrTest\\GOG.com\\Games", L"path", KEY_WOW64_32KEY, got, &gn, COUNT(got));
        T(gn == 1 && !_stricmp(got[0].path, want) && got[0].category == CAT_GAME);
        gn = 0;
        reg_game_folders(HKEY_CURRENT_USER, L"Software\\RekodrTest\\Respawn", L"Install Dir", KEY_WOW64_32KEY, got, &gn, COUNT(got));
        T(gn == 1 && !_stricmp(got[0].path, want)); // the launcher's own key has no Install Dir
        reg_game_folders(HKEY_CURRENT_USER, L"Software\\RekodrTest\\None", L"path", KEY_WOW64_32KEY, got, &gn, COUNT(got));
        T(gn == 1);
        // Battle.net: an Uninstall key whose uninstaller is its agent, for a game and not for Battle.net itself
        static const wchar_t *const UN[] = {
            L"\"C:\\ProgramData\\Battle.net\\Agent\\Blizzard Uninstaller.exe\" --lang=enUS --uid=prometheus --displayname=\"Overwatch\"",
            L"\"C:\\ProgramData\\Battle.net\\Agent\\Blizzard Uninstaller.exe\" --lang=enUS --uid=battle.net --displayname=\"Battle.net\"",
            L"\"C:\\Program Files\\Riot Vanguard\\uninstall.exe\""};
        static const wchar_t *const UN_KEY[] = {L"Overwatch", L"Battle.net", L"Other"};
        T(battlenet_game_uninstall(UN[0]) && !battlenet_game_uninstall(UN[1]) && !battlenet_game_uninstall(UN[2]));
        for (i32 i = 0; i < 3; i++) {
            HKEY h;
            swprintf(sub, MAX_PATH, L"Software\\RekodrTest\\Uninstall\\%ls", UN_KEY[i]);
            if (RegOpenKeyExW(HKEY_CURRENT_USER, sub, 0, KEY_SET_VALUE, &h) != ERROR_SUCCESS) continue;
            RegSetValueExW(h, L"UninstallString", 0, REG_SZ, (const BYTE *)UN[i], (DWORD)((wcslen(UN[i]) + 1) * sizeof(wchar_t)));
            RegCloseKey(h);
        }
        gn = 0;
        battlenet_game_folders(HKEY_CURRENT_USER, L"Software\\RekodrTest\\Uninstall", KEY_WOW64_64KEY, got, &gn, COUNT(got));
        T(gn == 1 && !_stricmp(got[0].path, want));
        RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\RekodrTest");
    }

    // Riot: the game folders RiotClientInstalls.json ties to a Riot Client
    {
        static const char riot[] = "{\n    \"associated_client\": {\n        \"E:/Riot Games/League of Legends/\": "
                                   "\"C:/Riot Games/Riot Client/RiotClientServices.exe\",\n        \"C:/Riot Games/VALORANT/live/\": "
                                   "\"C:/Riot Games/Riot Client/RiotClientServices.exe\"\n    },\n    \"patchlines\": {\n        "
                                   "\"KeystoneFoundationLiveWin\": \"C:/Riot Games/Riot Client/RiotClientServices.exe\"\n    },\n"
                                   "    \"rc_default\": \"C:/Riot Games/Riot Client/RiotClientServices.exe\"\n}\n";
        static char dirs[4][MAX_PATH * 2];
        T(riot_game_folders(riot, sizeof riot - 1, dirs, 4) == 2 && !strcmp(dirs[0], "E:/Riot Games/League of Legends/") &&
          !strcmp(dirs[1], "C:/Riot Games/VALORANT/live/"));
        T(riot_game_folders(riot, sizeof riot - 1, dirs, 1) == 1);
        static const char none[] = "{\"rc_default\": \"C:/Riot Games/Riot Client/RiotClientServices.exe\"}";
        T(riot_game_folders(none, sizeof none - 1, dirs, 4) == 0);
        T(riot_game_folders("{\"associated_client\": {}}", 25, dirs, 4) == 0);
        static StoreFolder rf[1];
        i32 rn = 0;
        store_folder_add(rf, &rn, 1, dirs[0], CAT_GAME);
        T(rn == 1 && !strcmp(rf[0].path, "E:\\Riot Games\\League of Legends"));
    }

    // Found folders become rules once: a rule the player removed or changed stays that way
    static Config c;
    c = {};
    static StoreFolder found[3];
    i32 n = 0;
    store_folder_add(found, &n, 3, "E:/SteamLibrary/steamapps/common/", CAT_GAME);
    store_folder_add(found, &n, 3, "E:\\SteamLibrary\\steamapps\\common\\wallpaper_engine", CAT_APP);
    store_folder_add(found, &n, 3, "C:\\XboxGames", CAT_GAME);
    T(n == 3 && !strcmp(found[0].path, "E:\\SteamLibrary\\steamapps\\common"));
    T(store_folders_merge(&c, found, n) && c.folder_count == 3 && c.store_seen_count == 3);
    T(app_category_in(c.apps, c.app_count, c.folders, c.folder_count, "wallpaper64.exe",
                      "E:\\SteamLibrary\\steamapps\\common\\wallpaper_engine\\wallpaper64.exe") == CAT_APP);
    T(app_category_in(c.apps, c.app_count, c.folders, c.folder_count, "cs2.exe",
                      "E:\\SteamLibrary\\steamapps\\common\\Counter-Strike Global Offensive\\game\\bin\\win64\\cs2.exe") == CAT_GAME);
    T(!store_folders_merge(&c, found, n)); // the next start: nothing new
    c.folders[2].category = CAT_IGNORED;    // the player changes one
    memmove(&c.folders[0], &c.folders[1], 2 * sizeof c.folders[0]); // and removes another
    c.folder_count = 2;
    T(!store_folders_merge(&c, found, n) && c.folder_count == 2 && c.folders[1].category == CAT_IGNORED);
    // a rule the player made before the store folder was found is left as it is
    static Config d;
    d = {};
    d.folder_count = 1;
    str_set(d.folders[0].path, "c:\\xboxgames");
    d.folders[0].category = CAT_APP;
    T(store_folders_merge(&d, &found[2], 1) && d.folder_count == 1 && d.folders[0].category == CAT_APP && d.store_seen_count == 1);
    // the seen list is saved and read back
    char line[] = "E:\\SteamLibrary\\steamapps\\common";
    config_set(&d, "store_folder", line);
    T(d.store_seen_count == 2 && !store_folders_merge(&d, found, 1) && d.folder_count == 1);
    // with the rules full, a folder waits for room instead of being taken as seen
    d.folder_count = FOLDER_MAX;
    T(!store_folders_merge(&d, &found[1], 1) && d.store_seen_count == 2);

    // Every built-in exception is a Steam app with an id and a name
    for (const SteamNotGame &s : STEAM_NOT_GAMES) T(s.id && s.name[0]);
}

// True when every <tag> in the text is closed in order (self-closing and <? ... ?> / <! ... > tags aside)
static bool xml_balanced(const char *s)
{
    static char stack[64][64];
    i32 depth = 0;
    for (const char *p = strchr(s, '<'); p; p = strchr(p + 1, '<')) {
        if (p[1] == '?' || p[1] == '!') continue;
        const char *end = strchr(p, '>');
        if (!end) return false;
        if (end[-1] == '/') continue;
        bool closing = p[1] == '/';
        const char *n = p + (closing ? 2 : 1);
        i32 len = (i32)strcspn(n, " >");
        if (len >= 64) return false;
        if (closing) {
            if (!depth || strncmp(stack[depth - 1], n, len) || stack[depth - 1][len]) return false;
            depth--;
        } else {
            if (depth == 64) return false;
            memcpy(stack[depth], n, len);
            stack[depth++][len] = 0;
        }
    }
    return depth == 0;
}

// The editor's XML for Premiere Pro and DaVinci Resolve: well formed, the rate (NTSC or not), the file's URL, the
// trim in frames, a track per recorded track (a stereo one a single clip), a Simple and an Advanced edit
// Advanced edits: Simple to Advanced and back, the record on disk, settling overlaps, and the render's graph.
TEST(test_edit_advanced)
{
    static MediaInfo m;
    m = {};
    m.duration = 10, m.width = 1920, m.height = 1080, m.fps = 30, m.track_count = 3;
    str_set(m.tracks[0], "Mix"), str_set(m.tracks[1], "Mic"), str_set(m.tracks[2], "Game");
    m.channels[0] = 2, m.channels[1] = 1, m.channels[2] = 2;
    auto about = [](f64 a, f64 b) { return fabs(a - b) < 1e-4; };

    // Simple: 1-4 then 6-9 with a 1 s crossfade, a fade in, zoom keys at 2 and 7, the Mic at 150%, the mix at 50%
    static EditRecord s;
    s = {};
    s.pieces[0] = {1, 4};
    s.pieces[1] = {6, 9, TRANS_CROSS, 1.0f};
    s.piece_count = 2;
    s.fade_in = 0.5f;
    s.keys[0] = {2, 2, 0.25, 0.5, EASE_LINEAR};
    s.keys[1] = {7, 3, 0.75, 0.5, EASE_LINEAR};
    s.key_count = 2;
    s.boost[1] = 0.5f;
    s.boost[EDIT_MASTER] = -0.5f;
    s.muted[2] = true;
    static EditRecord a;
    a = s;
    edit_to_advanced(&a, m);
    T(a.mode == EDIT_ADVANCED && a.item_count == 6 && !a.piece_count && !a.key_count);
    i32 idx[EDIT_MAX_ITEMS];
    T(track_items(a, 0, idx) == 2 && about(a.items[idx[1]].start, 3) && about(a.items[idx[1]].cross, 1));
    T(about(a.items[idx[0]].fade_in, 0.5) && a.items[idx[0]].link != a.items[idx[1]].link);
    T(track_items(a, 1, idx) == 0 && track_items(a, 2, idx) == 2 && track_items(a, 3, idx) == 2);
    T(a.muted[2] && !a.muted[1]);
    // The Mic's 150% times the mix's 50%, flat: one key
    i32 first, mic = idx[0];
    track_items(a, 2, idx);
    mic = idx[0];
    T(ikey_range(a, a.items[mic].id, IKEY_VOLUME, &first) == 1 && about(a.ikeys[first].v, 0.75));
    // The zoom split at the cuts: 1 (held at 2x), 2, and 4 (a fifth of the way from 2x to 3x)
    track_items(a, 0, idx);
    u16 v0 = a.items[idx[0]].id, v1 = a.items[idx[1]].id;
    T(ikey_range(a, v0, IKEY_ZOOM, &first) == 3 && about(a.ikeys[first].t, 1) && about(a.ikeys[first].v, 2) &&
      about(a.ikeys[first + 2].t, 4) && about(a.ikeys[first + 2].v, 2.4));
    f64 z, x, y;
    item_zoom_at(a, v1, 8, &z, &x, &y);
    T(about(z, 3) && about(x, 0.75));
    T(item_at(a, 0, 3.5) == idx[1] && item_at(a, 0, 2.99) == idx[0] && item_at(a, 0, 6.5) == -1);
    T(about(adv_len(a), 6));
    T(about(item_fade_gain(a, m.duration, idx[0], 1.25), 0.5));

    // Back to Simple and again gives the same edit, so going back needs no asking
    T(edit_round_trips(a, m));
    static EditRecord b;
    b = a;
    edit_to_simple(&b, m);
    T(b.mode == EDIT_SIMPLE && b.piece_count == 2 && b.pieces[1].trans == TRANS_CROSS && about(b.fade_in, 0.5));
    T(!b.item_count && b.vol_count[1] == 2 && about(b.vol[1][0].v, 0.75) && b.muted[2]);
    // An unlinked move of the Mic, a gap or a changed key does not
    b = a;
    track_items(b, 2, idx);
    b.items[idx[1]].start += 0.5;
    T(!edit_round_trips(b, m));
    b = a;
    track_items(b, 0, idx);
    b.items[idx[1]].start += 1;
    T(!edit_round_trips(b, m));

    // The record on disk
    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    Path file = {};
    swprintf(file.s, MAX_PATH, L"%srekodr-test-adv-%u.rkdr", dir, GetCurrentProcessId());
    edit_write(file, a);
    static EditRecord r;
    edit_read(file, &r);
    DeleteFileW(file.s);
    T(r.mode == EDIT_ADVANCED && r.item_count == a.item_count && r.ikey_count == a.ikey_count && adv_same(r, a, m));
    edit_write(file, s);
    DeleteFileW(file.s);

    // An item run over the next one on its track is cut back to it; one left too short goes
    b = a;
    track_items(b, 0, idx);
    b.items[idx[0]].to += 2; // now ends at 5 on the sequence, over the next item at 3
    adv_settle(&b, m.duration);
    track_items(b, 0, idx);
    T(about(item_end(b.items[idx[0]]), 3));
    b.items[idx[1]].start = 0.05; // over all but 0.05 s of the first
    adv_settle(&b, m.duration);
    T(track_items(b, 0, idx) == 1 && b.item_count == 5);
    T(item_find(b, v0) < 0 && ikey_range(b, v0, IKEY_ZOOM, &first) == 0);

    // The graph: the crossfade overlaps the first item's 3.5 s (half the crossfade past its end) by 1 s; with the
    // second item moved on 1 s there's a black second between them instead.
    static EditJob j;
    j = {};
    j.info = m;
    j.edit = a;
    SaveWork *w = &g_save_work;
    w->graph_len = 0, w->graph_full = false, w->graph[0] = 0;
    i32 streams[MEDIA_MAX_TRACKS + 1];
    i32 ns = adv_graph(w, j, 0.5, "", "yuv420p", true, streams);
    T(ns == 3 && streams[0] == -1 && streams[1] == 1 && streams[2] == 2);
    T(strstr(w->graph, "xfade=transition=fade:duration=1.0000:offset=2.5000") != 0);
    T(strstr(w->graph, "acrossfade=d=1.0000") != 0);
    T(strstr(w->graph, "[c0_0]trim=start=0.5000:end=4.0000") != 0); // 1 to 4.5 in the video, read from 0.5
    T(strstr(w->graph, "fade=t=in:st=0:d=0.5000") != 0);
    T(strstr(w->graph, "amix") == 0 && strstr(w->graph, "[x1]alimiter") != 0); // the Game is muted: the Mic alone
    j.edit.items[item_find(j.edit, v1)].start = 4;
    w->graph_len = 0, w->graph[0] = 0;
    adv_graph(w, j, 0.5, "", "yuv420p", false, streams);
    T(strstr(w->graph, "color=c=black:s=1920x1080:r=30.0000:d=1.0000") != 0 && strstr(w->graph, "xfade") == 0);
    T(strstr(w->graph, "[o1]") == 0);

    // Share's graph: the picture zoomed and coloured per item, black in the gap, and one sound stream, the Mic and
    // the Game (unmuted now) at their item volumes, faded and mixed
    j.edit = a;
    j.edit.muted[2] = false;
    track_items(j.edit, 0, idx);
    ItemKey ck = {};
    ck.item = j.edit.items[idx[1]].id, ck.what = IKEY_COLOR + COLOR_SATURATION, ck.t = 7, ck.v = 1.5;
    ikey_add(&j.edit, ck);
    for (i32 i = 0; i < j.edit.item_count; i++) // the second picture item and its sound, a second later
        if (j.edit.items[i].link == j.edit.items[idx[1]].link) j.edit.items[i].start = 4;
    w->graph_len = 0, w->graph[0] = 0;
    ns = adv_graph(w, j, 0.5, "", "yuv420p", false, streams);
    T(ns == 1 && streams[0] == -1);
    T(strstr(w->graph, "perspective=") != 0 && strstr(w->graph, "eq=") != 0 && strstr(w->graph, "color=c=black") != 0);
    T(strstr(w->graph, "amix=inputs=2") != 0 && strstr(w->graph, "volume='") != 0 && strstr(w->graph, "[o0]") != 0);
    T(strstr(w->graph, "afade=t=in:st=0:d=0.5000") != 0);

    // A Share made for an Advanced edit isn't reused once the edit changes, nor for the same cuts in Simple
    u64 h_adv = share_hash(L"C:\\clip.mp4", &a, false, 1000, 2000, HOST_R2, "");
    b = a;
    T(share_hash(L"C:\\clip.mp4", &b, false, 1000, 2000, HOST_R2, "") == h_adv);
    track_items(b, 2, idx);
    b.items[idx[1]].start += 0.5;
    T(share_hash(L"C:\\clip.mp4", &b, false, 1000, 2000, HOST_R2, "") != h_adv);
    b = a;
    b.ikeys[0].v += 0.1;
    T(share_hash(L"C:\\clip.mp4", &b, false, 1000, 2000, HOST_R2, "") != h_adv);
    T(share_hash(L"C:\\clip.mp4", &s, false, 1000, 2000, HOST_R2, "") != h_adv);
    // A deleted item leaves its slot and its keys' slots clear, so the record hashes as if it had never been there
    b = a;
    item_remove(&b, b.item_count - 1);
    static const EditItem clear_item = {};
    T(!memcmp(&b.items[b.item_count], &clear_item, sizeof clear_item) && !b.ikeys[b.ikey_count].item);

    // Split at 1.5 with nothing selected: the picture and both sound items there, the second halves linked to each
    // other and not to the first halves, each with the keys of the item it came from
    Editor &ed = g_app.editor;
    ed.item.info = m;
    ed.edit = a;
    ed.adv_sel_count = 0;
    adv_split(1.5);
    T(ed.edit.item_count == 9 && track_items(ed.edit, 0, idx) == 3);
    const EditItem &h0 = ed.edit.items[idx[0]], &h1 = ed.edit.items[idx[1]];
    T(near(item_end(h0), 1.5) && near(h1.start, 1.5) && near(h1.from, 2.5) && near(h1.to, 4));
    T(h1.link && h1.link != h0.link && ikey_range(ed.edit, h1.id, IKEY_ZOOM, &first) == 3);
    track_items(ed.edit, 2, idx);
    T(ed.edit.items[idx[1]].link == h1.link && near(ed.edit.items[idx[1]].start, 1.5));

    // A dragged key stays inside its item and in its lane's range, the keys stay in order, and it's still selected
    ed.edit = ed.drag_from = a;
    ed.adv_u = 0;
    ed.adv_drag_key = 0;
    const ItemKey k0 = a.ikeys[0];
    const EditItem &ki = a.items[item_find(a, k0.item)];
    i32 kl = k0.what == IKEY_ZOOM ? 0 : 1;
    adv_drag_key(1000, 10, 100, 100, false, false);
    T(ed.edit.ikey_count == a.ikey_count && adv_key_ok());
    const ItemKey &kd = ed.edit.ikeys[ed.adv_key];
    T(kd.item == k0.item && kd.what == k0.what && near(kd.t, ki.to) && near(kd.v, ln_hi(kl)));
    bool ordered = true;
    for (i32 k = 1; k < ed.edit.ikey_count; k++) ordered = ordered && !ikey_before(ed.edit.ikeys[k], ed.edit.ikeys[k - 1]);
    T(ordered);
    // With Ctrl only the value moves; Delete takes the key out and leaves its slot clear
    adv_drag_key(1000, -10, 100, 100, false, true);
    T(near(ed.edit.ikeys[ed.adv_key].t, k0.t) && near(ed.edit.ikeys[ed.adv_key].v, ln_lo(kl)));
    adv_delete_key();
    T(ed.edit.ikey_count == a.ikey_count - 1 && ed.adv_key == -1 && !ed.edit.ikeys[ed.edit.ikey_count].item);
    ed.edit = ed.drag_from = {};
}

// The webcam in an Advanced edit: its items, where they put it, the file they're kept in, and the graph that lays
// them over the picture; and how the library finds a clip's webcam
TEST(test_cam_layer)
{
    static MediaInfo m;
    m = {};
    m.duration = 10, m.width = 1920, m.height = 1080, m.fps = 30, m.track_count = 3;
    str_set(m.tracks[0], "Mix"), str_set(m.tracks[1], "Mic"), str_set(m.tracks[2], "Game");
    m.channels[0] = 2, m.channels[1] = 1, m.channels[2] = 2;
    m.cam_w = 1280, m.cam_h = 720;

    // Simple 1-4 then 6-9 with a 1 s crossfade and a fade in: a cam item per piece, linked with its picture, in the
    // bottom right corner a quarter of the picture wide, 38 px (2% of the width) in from both edges
    static EditRecord s, a, b;
    s = {};
    s.pieces[0] = {1, 4};
    s.pieces[1] = {6, 9, TRANS_CROSS, 1.0f};
    s.piece_count = 2;
    s.fade_in = 0.5f;
    a = s;
    edit_to_advanced(&a, m);
    T(a.item_count == 8);
    i32 pic[EDIT_MAX_ITEMS], cam[EDIT_MAX_ITEMS];
    T(track_items(a, 0, pic) == 2 && track_items(a, EDIT_CAM_TRACK, cam) == 2);
    const EditItem &c0 = a.items[cam[0]], &c1 = a.items[cam[1]];
    T(c0.link == a.items[pic[0]].link && c1.link == a.items[pic[1]].link);
    T(near(c1.start, 3) && near(c1.from, 6) && near(c1.to, 9) && near(c0.fade_in, 0.5) && c1.cross == 0);
    T(near(c0.cam_w, CAM_DEFAULT_W) && cam_corner_of(c0, 1920, 1080, 1280, 720) == CAM_BOTTOM_RIGHT);
    CamRect r = cam_rect(c0, 1920, 1080, 1280, 720);
    T(r.w == 480 && r.h == 270 && r.x == 1402 && r.y == 772 && 1920 - r.x - r.w == 38 && 1080 - r.y - r.h == 38);
    // No webcam, no cam items
    m.cam_w = m.cam_h = 0;
    b = s;
    edit_to_advanced(&b, m);
    T(b.item_count == 6 && track_items(b, EDIT_CAM_TRACK, cam) == 0);
    m.cam_w = 1280, m.cam_h = 720;
    track_items(a, EDIT_CAM_TRACK, cam);

    // The layer maths: corners, held inside the picture, the cam's own shape, the least and most width
    EditItem it = c0;
    cam_corner(&it, CAM_TOP_LEFT, 1920, 1080, 1280, 720);
    r = cam_rect(it, 1920, 1080, 1280, 720);
    T(r.x == 38 && r.y == 38 && cam_corner_of(it, 1920, 1080, 1280, 720) == CAM_TOP_LEFT);
    cam_place(&it, 0.5, 0.5, 0.25, 1920, 1080, 1280, 720);
    r = cam_rect(it, 1920, 1080, 1280, 720);
    T(r.x == 720 && r.y == 405 && cam_corner_of(it, 1920, 1080, 1280, 720) == -1);
    cam_place(&it, 1.2, -0.5, 0.25, 1920, 1080, 1280, 720);
    r = cam_rect(it, 1920, 1080, 1280, 720);
    T(r.x + r.w == 1920 && r.y == 0 && near(it.cam_x, 0.875) && near(it.cam_y, 0.125));
    r = cam_rect(it, 1920, 1080, 640, 480); // 4:3: as wide, taller
    T(r.w == 480 && r.h == 360 && r.x + r.w == 1920 && r.y == 0);
    cam_place(&it, 0.5, 0.5, 1, 1920, 1080, 720, 1280); // a phone held upright: as tall as the picture, no more
    r = cam_rect(it, 1920, 1080, 720, 1280);
    T(r.h == 1080 && r.w == 608 && r.y == 0 && near(it.cam_w, 0.31640625));
    cam_place(&it, 0.5, 0.5, 0.01, 1920, 1080, 1280, 720);
    T(near(it.cam_w, CAM_MIN_W));
    it.cam_x = 2, it.cam_y = 2, it.cam_w = 0.5f; // out of place on disk: the render still keeps it inside
    r = cam_rect(it, 1280, 720, 1280, 720);
    T(r.w == 640 && r.h == 360 && r.x == 640 && r.y == 360);

    // Back to Simple loses a moved webcam, so it asks; one left where it was put goes back as it was
    T(edit_round_trips(a, m));
    b = a;
    cam_corner(&b.items[cam[1]], CAM_TOP_LEFT, 1920, 1080, 1280, 720);
    T(!edit_round_trips(b, m));
    b = a;
    b.items[cam[0]].cam_w = 0.4f;
    T(!edit_round_trips(b, m) && !adv_same(a, b, m));
    b = a;
    edit_to_simple(&b, m);
    T(b.piece_count == 2 && !b.item_count);

    // The record on disk keeps the webcam's place
    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    Path file = {};
    swprintf(file.s, MAX_PATH, L"%srekodr-test-cam-%u.rkdr", dir, GetCurrentProcessId());
    b = a;
    cam_place(&b.items[cam[1]], 0.3, 0.4, 0.33, 1920, 1080, 1280, 720);
    edit_write(file, b);
    static EditRecord rd;
    edit_read(file, &rd);
    DeleteFileW(file.s);
    i32 rc[EDIT_MAX_ITEMS];
    T(rd.item_count == 8 && track_items(rd, EDIT_CAM_TRACK, rc) == 2 && adv_same(rd, b, m));
    T(fabs(rd.items[rc[1]].cam_x - 0.3) < 1e-4 && fabs(rd.items[rc[1]].cam_w - 0.33) < 1e-4);

    // The graph: each cam item cut from the webcam stream, sized, faded by its alpha, moved to its start and laid over
    // the picture in turn; the picture's format last
    static EditJob j;
    j = {};
    j.info = m;
    j.edit = a;
    SaveWork *w = &g_save_work;
    w->graph_len = 0, w->graph_full = false, w->graph[0] = 0;
    i32 streams[MEDIA_MAX_TRACKS + 1];
    adv_graph(w, j, 0.5, "", "yuv420p", false, streams);
    T(strstr(w->graph, "[0:v:1]split=2[cm0][cm1];") != 0);
    T(strstr(w->graph, "[cm0]trim=start=0.5000:end=3.5000,setpts=PTS-STARTPTS,fps=30.0000,scale=480:270,setsar=1,"
                       "format=yuva420p,fade=t=in:st=0:d=0.5000:alpha=1,settb=AVTB,setpts=PTS+0.0000/TB[cq0];") != 0);
    T(strstr(w->graph, "[cm1]trim=start=5.5000:end=8.5000,") != 0 && strstr(w->graph, "setpts=PTS+3.0000/TB[cq1];") != 0);
    T(strstr(w->graph, "[cq0]overlay=x=1402:y=772:eof_action=pass:repeatlast=0[cv0];") != 0);
    T(strstr(w->graph, "[cv0][cq1]overlay=x=1402:y=772:eof_action=pass:repeatlast=0[cv1];") != 0);
    T(strstr(w->graph, "[cv1]format=yuv420p[v];") != 0);
    // A clip without a webcam: the picture alone
    j.info.cam_w = j.info.cam_h = 0;
    w->graph_len = 0, w->graph[0] = 0;
    adv_graph(w, j, 0.5, "", "yuv420p", false, streams);
    T(strstr(w->graph, "[0:v:1]") == 0 && strstr(w->graph, "overlay") == 0);

    // The library: the picture is the first video stream that isn't the webcam or a cover, and the webcam's size is
    // kept
    static MediaProbe pr;
    pr = {};
    pr.duration = 12.5;
    str_set(pr.genre, "Overwatch");
    str_set(pr.comment, "rekodr 1.0");
    pr.stream_count = 4;
    pr.streams[0].type = 'a', pr.streams[0].channels = 2, str_set(pr.streams[0].title, "Mix");
    pr.streams[1].type = 'v', pr.streams[1].width = 640, pr.streams[1].height = 360, pr.streams[1].cover = true;
    pr.streams[2].type = 'v', pr.streams[2].width = 1920, pr.streams[2].height = 1080, pr.streams[2].fps = 60;
    str_set(pr.streams[2].title, "VideoHandler");
    pr.streams[3].type = 'v', pr.streams[3].width = 1280, pr.streams[3].height = 720, pr.streams[3].fps = 30;
    str_set(pr.streams[3].title, "Webcam");
    MediaInfo pm;
    char tagged[64];
    T(lib_probe_info(pr, &pm, tagged, sizeof tagged));
    T(pm.width == 1920 && pm.height == 1080 && near(pm.fps, 60) && pm.cam_w == 1280 && pm.cam_h == 720);
    T(pm.track_count == 1 && !strcmp(pm.tracks[0], "Mix") && near(pm.duration, 12.5) && !strcmp(tagged, "Overwatch"));
    pr = {};
    pr.duration = 5;
    pr.stream_count = 2;
    pr.streams[0].type = 'v', pr.streams[0].width = 2560, pr.streams[0].height = 1440;
    pr.streams[1].type = 'a', pr.streams[1].channels = 6, str_set(pr.streams[1].title, "SoundHandler");
    T(lib_probe_info(pr, &pm, tagged, sizeof tagged) && pm.width == 2560 && pm.cam_w == 0 && !tagged[0]);
    T(!strcmp(pm.tracks[0], "Track 1") && pm.channels[0] == 6);
    // And the probe cache keeps it; a cache file without it is probed again
    Path cache = {};
    swprintf(cache.s, MAX_PATH, L"%srekodr-test-cam-cache-%u", dir, GetCurrentProcessId());
    CreateDirectoryW(cache.s, 0);
    MediaInfo cm;
    lib_cache_write(cache, 7, m, "Overwatch");
    T(lib_cache_read(cache, 7, &cm, tagged, sizeof tagged) && cm.cam_w == 1280 && cm.cam_h == 720 && cm.width == 1920);
    Path cf = lib_cache_file(cache, 7, L".txt");
    FILE *f = _wfopen(cf.s, L"wb");
    if (f) fputs("duration = 5.000\nwidth = 1920\nheight = 1080\nfps = 30.000\ntagged = \n", f), fclose(f);
    T(!lib_cache_read(cache, 7, &cm, tagged, sizeof tagged));
    DeleteFileW(cf.s);

    // A deleted clip's cached files go together (lib_cache_drop); the sweep takes those of keys no card has, other
    // than files written since it started, and leaves other names alone
    auto touch = [&](u64 key, const wchar_t *ext, i64 age_s) {
        Path p = ext ? lib_cache_file(cache, key, ext) : path_join(cache, L"w2-0123456789abcdef.bin");
        HANDLE h = CreateFileW(p.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        u64 t = (((u64)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - (u64)age_s * 10000000;
        ft.dwHighDateTime = (DWORD)(t >> 32), ft.dwLowDateTime = (DWORD)t;
        SetFileTime(h, 0, 0, &ft);
        CloseHandle(h);
        return p;
    };
    const wchar_t *exts[] = {L".txt", L".card.jpg", L".jpg", L".jpg.failed", L".preview.mp4"};
    for (const wchar_t *e : exts) touch(0x11, e, 60), touch(0x22, e, 60);
    T(lib_cache_drop(cache, 0x11) == 5 && !path_exists(lib_cache_file(cache, 0x11, L".preview.mp4").s));
    T(path_exists(lib_cache_file(cache, 0x22, L".card.jpg").s));
    touch(0x33, L".txt", 60);
    Path fresh = touch(0x44, L".preview.mp4", 0), wave = touch(0, 0, 60);
    FILETIME since;
    GetSystemTimeAsFileTime(&since);
    u64 since_t = (((u64)since.dwHighDateTime << 32) | since.dwLowDateTime) - 5ull * 10000000;
    u64 keep[] = {0x10, 0x22};
    T(lib_cache_sweep(cache, keep, 2, since_t) == 1); // 0x33's probe; 0x44's preview is newer than the sweep
    T(path_exists(lib_cache_file(cache, 0x22, L".txt").s) && path_exists(fresh.s) && path_exists(wave.s));
    T(!path_exists(lib_cache_file(cache, 0x33, L".txt").s));
    lib_cache_drop(cache, 0x22);
    lib_cache_drop(cache, 0x44);
    DeleteFileW(wave.s);
    T(RemoveDirectoryW(cache.s));
}

static const Layer *test_layer_named(const LayerSet &set, const char *name)
{
    for (i32 k = 0; k < set.count; k++)
        if (!strcmp(set.layers[k].name, name)) return &set.layers[k];
    return 0;
}

static void test_remove_dir(const Path &dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(dir, L"*").s, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(path_join(dir, fd.cFileName).s);
        while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.s);
}

// Layers, through a test source: one of each kind registered, pushed to and a span replaced; the store read back
// from its files and pruned; a save's slice in the clip's time through its pieces, read back by the library; an
// edit's switches kept; and the render's .ass drawing what is switched on where the pieces play it
// A Siege round built by hand: its header, then the packets in zstd frames of raw blocks, with junk between them
struct TestBytes {
    u8 b[4096];
    size_t n;
    void put(const void *p, size_t k) { memcpy(b + n, p, k), n += k; }
    void byte(u8 v) { b[n++] = v; }
    void zeros(size_t k) { memset(b + n, 0, k), n += k; }
    void hstr(const char *s) { byte((u8)strlen(s)), zeros(7), put(s, strlen(s)); }
    void str(const char *s) { byte((u8)strlen(s)), put(s, strlen(s)); }
    void clock(u32 left) { put(R6_TIME, 4), byte(4), put(&left, 4); }
    void feed(const char *killer, const char *target)
    {
        put(R6_FEED, 5), zeros(38), byte(0), put(R6_KILL, 5), str(killer), zeros(15), str(target), zeros(56), byte(1);
    }
    void frame(const TestBytes &in) // a single-segment frame, one raw block
    {
        put(R6_ZSTD_MAGIC, 4);
        if (in.n < 256) byte(0x20), byte((u8)in.n); // its size in a byte
        else byte(0x60), byte((u8)(in.n - 256)), byte((u8)((in.n - 256) >> 8)); // in two, less 256
        u32 h = (u32)in.n << 3 | 1;
        byte((u8)h), byte((u8)(h >> 8)), byte((u8)(h >> 16));
        put(in.b, in.n);
    }
};

TEST(test_r6_replay)
{
    static TestBytes f, p1, p2;
    f = {}, p1 = {}, p2 = {};
    f.put("dissect", 7), f.byte(8), f.zeros(7), f.put("UNKNOWN", 7), f.zeros(7);
    const char *head[] = {"version", "Y9S1", "code", "8211379", "datetime", "2024-05-04-02-14-08", "recordingplayerid", "7",
                          "playerid", "5", "playername", "Other", "playerid", "7", "playername", "Me", "teamscore1", "0"};
    for (const char *h : head) f.hstr(h);
    // The prep clock, then the action phase: a kill 3 s in, a kill of someone else's, the same kill again, a death
    p1.clock(45), p1.clock(44), p1.clock(180), p1.clock(179), p1.feed("Me", "Other");
    p2.feed("Other", "Someone"), p2.feed("Me", "Other"), p2.clock(178), p2.clock(177), p2.feed("Other", "Me");
    f.frame(p1), f.put("junk", 4), f.frame(p2);
    ReplayMark m[8];
    const i64 start = r6_datetime("2024-05-04-02-14-08");
    // The PC's local time: the same moment as Unreal's local ticks for it, a whole quarter hour off UTC
    const i64 off = start - 1714788848ll * 1000000;
    T(start == fn_local_ticks_us((1714788848ll + 62135596800ll) * 10000000));
    T(off % (900ll * 1000000) == 0 && llabs(off) <= 14 * 3600ll * 1000000);
    T(r6_marks(f.b, f.n, m, 8) == 2);
    T(m[0].t_us == start + 3 * 1000000ll && m[0].colour == 4 && !strcmp(m[0].note, "Kill"));
    T(m[1].t_us == start + 5 * 1000000ll && m[1].colour == 1 && !strcmp(m[1].note, "Death"));
    // Cut short: what is whole is read; not a round, -1
    T(r6_marks(f.b, f.n - 20, m, 8) == 2 && r6_marks(f.b, f.n - 70, m, 8) == 1);
    T(r6_marks(f.b, 300, m, 8) == -1 && r6_marks((const u8 *)"dissect", 7, m, 8) == -1 && r6_marks(f.b, 0, m, 8) == -1);
}

// A Fortnite replay built by hand: its header and key, an event chunk per elimination, encrypted as the game does
struct TestReplay : TestBytes {
    u8 key[32];
    void u32le(u32 v) { put(&v, 4); }
    void fstring(const char *s) { u32le((u32)strlen(s) + 1), put(s, strlen(s) + 1); }
    void header(i64 ticks, bool live)
    {
        for (i32 i = 0; i < 32; i++) key[i] = (u8)(i * 7 + 1);
        u32le(FN_MAGIC), u32le(7), u32le(0), zeros(12), fstring(""), u32le(live), put(&ticks, 8), u32le(0);
        u32le(1), u32le(32), put(key, 32);
    }
    void elim(u32 at_ms, char victim, char killer, bool knock)
    {
        u8 d[256] = {};
        u32 dn = 4 + 1 + 160;
        d[0] = 10;
        const char who[2] = {victim, killer};
        for (char c : who) {
            d[dn++] = 0x11, d[dn++] = 16;
            memset(d + dn, (u8)c, 16), dn += 16;
        }
        dn++; // the weapon
        d[dn] = knock, dn += 4 + 4;
        u8 pad = (u8)(16 - dn % 16);
        memset(d + dn, pad, pad), dn += pad;
        BCRYPT_ALG_HANDLE alg;
        BCRYPT_KEY_HANDLE k;
        ULONG got;
        BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, 0, 0);
        BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof BCRYPT_CHAIN_MODE_ECB, 0);
        BCryptGenerateSymmetricKey(alg, &k, 0, 0, key, 32, 0);
        BCryptEncrypt(k, d, dn, 0, 0, 0, d, dn, &got, 0);
        BCryptDestroyKey(k), BCryptCloseAlgorithmProvider(alg, 0);
        u32le(3);
        size_t size_at = n;
        u32le(0), fstring("event"), fstring("playerElim"), fstring(""), u32le(at_ms), u32le(at_ms), u32le(dn), put(d, dn);
        u32 size = (u32)(n - size_at - 4);
        memcpy(b + size_at, &size, 4);
    }
};

// A game block's label stays inside the block: icon and name, the icon alone, or nothing
TEST(test_label_fit)
{
    f32 isz = 16, s = 1;
    TlLabelFit f = tl_label_fit(100, 300, isz, s, true);
    T(f.icon && f.icon_x == 106 && f.text_x == 127 && f.text_x + f.text_w == 294);
    f = tl_label_fit(100, 128, isz, s, true); // just room for the icon
    T(f.icon && f.text_x + f.text_w == 122 && f.text_w < 1);
    f = tl_label_fit(100, 127, isz, s, true); // a pixel short of the icon: nothing
    T(!f.icon && f.text_w <= 0);
    f = tl_label_fit(100, 140, isz, s, false); // no icon: the name gets the room
    T(!f.icon && f.text_x == 106 && f.text_w == 28);
    f = tl_label_fit(100, 105, isz, s, false);
    T(f.text_w <= 0);
}

// The Busy layer's count: presses (not a held key's repeats), buttons, wheel notches, and a tenth for each 10 ms the
// mouse moved in, as a value per second whatever the step
TEST(test_busy)
{
    BusyCount b = {};
    RAWINPUT in = {};
    auto key = [&](USHORT vk, bool up) {
        in = {};
        in.header.dwType = RIM_TYPEKEYBOARD;
        in.data.keyboard.VKey = vk;
        in.data.keyboard.Flags = up ? RI_KEY_BREAK : RI_KEY_MAKE;
        busy_feed(&b, in, 0);
    };
    auto mouse = [&](USHORT flags, USHORT data, LONG dx, i64 t_us) {
        in = {};
        in.header.dwType = RIM_TYPEMOUSE;
        in.data.mouse.usButtonFlags = flags;
        in.data.mouse.usButtonData = data;
        in.data.mouse.lLastX = dx;
        busy_feed(&b, in, t_us);
    };
    const i64 S = 1000000;
    T(busy_take(&b, S) == 0);
    key('W', false), key('W', false), key('W', false); // held: its repeats aren't presses
    key('A', false), key('W', true), key('W', false);
    key(0, false), key(255, false);
    T(busy_take(&b, S) == 3);
    key('A', true);
    T(busy_take(&b, S) == 0);
    mouse(RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN, 0, 0, 0);
    mouse(RI_MOUSE_LEFT_BUTTON_UP, 0, 0, 0);
    mouse(RI_MOUSE_WHEEL, (USHORT)(SHORT)(-3 * WHEEL_DELTA), 0, 0);
    mouse(RI_MOUSE_WHEEL, 30, 0, 0); // a fine wheel's part notch is one
    T(busy_take(&b, S) == 6);
    // The mouse: each 10 ms it moved in once, a still report not at all
    mouse(0, 0, 5, S), mouse(0, 0, -2, S + 5000), mouse(0, 0, 1, S + 15000), mouse(0, 0, 0, S + 250000);
    T(busy_take(&b, S) == 0.2);
    T(busy_take(&b, S) == 0);
    // Per second, whatever the step: one press in a quarter second is 4, in a tenth 10
    key('Q', false), key('Q', true);
    T(busy_take(&b, S / 4) == 4);
    key('Q', false), key('Q', true);
    T(busy_take(&b, S / 10) == 10);
    // A mouse moving all the time is 10 a second at every step, and a tenth of the time 1
    for (i64 t = 0; t < S; t += 1000) mouse(0, 0, 1, 2 * S + t);
    T(busy_take(&b, S) == 10);
    for (i64 t = 0; t < S / 10; t += 1000) mouse(0, 0, 1, 4 * S + t);
    T(busy_take(&b, S / 10) == 10);
    for (i64 t = 0; t < S; t += 100000) mouse(0, 0, 1, 6 * S + t);
    T(busy_take(&b, S) == 1);
    // A value is kept to a tenth: a late timer's odd span doesn't make long numbers
    key('Q', false), key('Q', true);
    T(busy_take(&b, 260000) == 3.8);
    // The steps: the nearest offered
    T(busy_step_fit(250) == 250 && busy_step_fit(1000) == 1000 && busy_step_fit(100) == 100 &&
      busy_step_fit(300) == 250 && busy_step_fit(0) == 100 && busy_step_fit(60000) == 1000);
}

// The Activity bar's columns: each sample lasts until the next (or a step like the one before it, across a gap),
// one column inside a sample shows it, a wide column the average over what it covers; samples 1 s apart and 0.1 s
// apart alike
TEST(test_busy_mean)
{
    const i64 S = 1000000, T0 = 1000 * S;
    LayerSample s[64] = {};
    auto at = [](LayerSample &x, i64 t, f64 v) { x = {}, x.t_us = t, x.value = v; };
    // Seconds 0-3 at 1 s: 2, 4, 6, 8; then nothing until 10 s
    for (i32 k = 0; k < 4; k++) at(s[k], T0 + k * S, 2 + 2 * k);
    T(busy_sample_end(s, 4, 0) == T0 + S && busy_sample_end(s, 4, 3) == T0 + 4 * S);
    i32 i = 0;
    T(busy_mean(s, 4, &i, T0 + S / 4, T0 + S / 2) == 2);        // inside a sample: its value
    T(busy_mean(s, 4, &i, T0 + S + S / 2, T0 + 2 * S) == 4);
    i = 0;
    T(busy_mean(s, 4, &i, T0, T0 + 4 * S) == 5);                 // over all four: their average
    i = 0;
    T(busy_mean(s, 4, &i, T0 + S / 2, T0 + 3 * S / 2) == 3);     // half of each
    i = 0;
    T(busy_mean(s, 4, &i, T0, T0 + 8 * S) == 5);                 // past the end: over what they cover
    i = 0;
    T(isnan(busy_mean(s, 4, &i, T0 + 5 * S, T0 + 6 * S)) && i == 4); // nothing recorded then
    // A gap: the sample before it lasts as long as the one before that
    at(s[4], T0 + 10 * S, 1);
    T(busy_sample_end(s, 5, 3) == T0 + 4 * S && busy_sample_end(s, 5, 4) == T0 + 11 * S);
    at(s[0], T0, 3);
    T(busy_sample_end(s, 1, 0) == T0 + S); // alone: a second
    // At 0.1 s: ten in a second, a column of the whole second is their average, one of 0.05 s the one it is in
    for (i32 k = 0; k < 10; k++) at(s[k], T0 + k * S / 10, k < 5 ? 0 : 10);
    i = 0;
    T(busy_mean(s, 10, &i, T0, T0 + S) == 5);
    T(busy_sample_end(s, 10, 9) == T0 + S);
    i = 0;
    T(busy_mean(s, 10, &i, T0 + 7 * S / 10, T0 + 7 * S / 10 + S / 20) == 10);
    // Mixed: 1 s samples, then 0.25 s ones, the first's end the next one's start
    at(s[0], T0, 4);
    for (i32 k = 0; k < 4; k++) at(s[1 + k], T0 + S + k * S / 4, 8);
    i = 0;
    T(busy_mean(s, 5, &i, T0, T0 + 2 * S) == 6 && busy_sample_end(s, 5, 0) == T0 + S);
}

// Layer heights: the words, medium when unsaid, and the rows they stack into
TEST(test_layer_heights)
{
    T(layer_height_named("thin") == LAYER_THIN && layer_height_named("medium") == LAYER_MEDIUM &&
      layer_height_named("large") == LAYER_LARGE && layer_height_named("huge") == -1 && layer_height_named("") == -1);
    Layer heads[3] = {};
    T(heads[0].height == LAYER_MEDIUM); // a layer that doesn't say is medium
    heads[0].height = LAYER_THIN, heads[2].height = LAYER_LARGE;
    T(layer_row_px(LAYER_THIN) < layer_row_px(LAYER_MEDIUM) && layer_row_px(LAYER_MEDIUM) == 22 &&
      layer_row_px(LAYER_MEDIUM) < layer_row_px(LAYER_LARGE));
    f32 tops[4];
    layer_row_tops(heads, 3, 2, tops);
    T(tops[0] == 0 && tops[1] == 24 && tops[2] == 68 && tops[3] == 140);
    T(layer_row_hit(tops, 3, 0) == 0 && layer_row_hit(tops, 3, 23.5f) == 0 && layer_row_hit(tops, 3, 24) == 1 &&
      layer_row_hit(tops, 3, 67) == 1 && layer_row_hit(tops, 3, 68) == 2 && layer_row_hit(tops, 3, 500) == 2 &&
      layer_row_hit(tops, 3, -5) == 0 && layer_row_hit(tops, 0, 3) == -1);
}

TEST(test_fn_replay)
{
    static TestReplay f;
    f = {};
    const i64 ticks = 638705738100000000ll; // 2024-12-23 23:43:30 on this PC's clock
    f.header(ticks, false);
    // A data chunk, skipped; then A knocks B and finishes them, takes C out, is knocked by B and finished by C, is
    // back and taken out by D; and E and F's own fight
    f.u32le(1), f.u32le(4), f.u32le(0);
    f.elim(1000, 'A', 'A', false); // the start of a respawn mode
    f.elim(10000, 'B', 'A', true), f.elim(20000, 'B', 'A', false), f.elim(30000, 'C', 'A', false);
    f.elim(40000, 'A', 'B', true), f.elim(50000, 'A', 'C', false), f.elim(60000, 'E', 'F', false);
    f.elim(200000, 'A', 'A', false);
    char owner[40];
    memset(owner, 'A', 32), owner[32] = 0;
    for (i32 i = 0; i < 32; i += 2) owner[i] = '4', owner[i + 1] = '1'; // 'A' is 0x41
    ReplayMark m[8];
    const i64 start = fn_local_ticks_us(ticks);
    T(start > 1734900000ll * 1000000 && start < 1735100000ll * 1000000);
    T(fn_marks(f.b, f.n, owner, m, 8) == 4);
    T(m[0].t_us == start + 10000000 && m[0].colour == 4 && !strcmp(m[0].note, "Knock"));
    T(m[1].t_us == start + 30000000 && m[1].colour == 4 && !strcmp(m[1].note, "Kill"));
    T(m[2].t_us == start + 40000000 && m[2].colour == 1 && !strcmp(m[2].note, "Knocked"));
    T(m[3].t_us == start + 200000000 && m[3].colour == 1 && !strcmp(m[3].note, "Death"));
    // Whose it is comes from the log; without that, nothing. Still recording, or not a replay: -1
    T(fn_marks(f.b, f.n, 0, m, 8) == 0 && fn_marks(f.b, f.n - 5, owner, m, 8) == 3);
    static TestReplay live;
    live = {};
    live.header(ticks, true);
    T(fn_marks(live.b, live.n, owner, m, 8) == -1 && fn_marks(f.b, 10, owner, m, 8) == -1);
    char id[40];
    const char *log = "[2024.12.23-23.40.01:000][  0]LogOnlineAccount: Successfully logged in user. UserId=[41414141414141414141414141414141]\n"
                      "LogOnline: Successfully logged in user. UserId=[0123456789ABCDEF0123456789abcdef] DisplayName=[x]\n"
                      "Successfully logged in user. UserId=[123]\n";
    T(fn_log_owner(log, id) && !strcmp(id, "0123456789abcdef0123456789abcdef"));
    T(!fn_log_owner("LogOnline: nothing", id) && !id[0]);

    // The watcher: a finished replay in Demos is read once, even after a restart, and sends the events asked for
    Path keep = g_app.paths.local_dir, home;
    wchar_t temp[MAX_PATH], demos[MAX_PATH], logs[MAX_PATH], file[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(home.s, MAX_PATH, L"%srekodr-tests-rp-%lu", temp, GetCurrentProcessId());
    swprintf(demos, MAX_PATH, L"%s\\Saved\\Demos", home.s);
    swprintf(logs, MAX_PATH, L"%s\\Saved\\Logs", home.s);
    SHCreateDirectoryExW(0, demos, 0), SHCreateDirectoryExW(0, logs, 0);
    g_app.paths.local_dir = home;
    auto put = [](const wchar_t *path, const void *data, size_t n, i64 ago_us) {
        FILE *o = _wfopen(path, L"wb");
        fwrite(data, 1, n, o);
        fclose(o);
        HANDLE h = CreateFileW(path, FILE_WRITE_ATTRIBUTES, 0, 0, OPEN_EXISTING, 0, 0);
        i64 t = (now_us() - ago_us) * 10 + 116444736000000000LL;
        FILETIME ft = {(DWORD)t, (DWORD)(t >> 32)};
        SetFileTime(h, 0, 0, &ft), CloseHandle(h);
    };
    swprintf(file, MAX_PATH, L"%s\\FortniteGame.log", logs);
    put(file, log, strlen(log), 0); // the log says whose; its last login is 0123..., then A's below
    const char *mine = "LogOnline: Successfully logged in user. UserId=[41414141414141414141414141414141]\n";
    put(file, mine, strlen(mine), 0);
    swprintf(file, MAX_PATH, L"%s\\done.replay", demos);
    put(file, f.b, f.n, 3600000000ll);
    swprintf(file, MAX_PATH, L"%s\\now.replay", demos);
    put(file, f.b, f.n, 0);
    swprintf(file, MAX_PATH, L"%s\\old.replay", demos);
    put(file, f.b, f.n, 40ll * 86400 * 1000000);
    Event e;
    while (event_take(&e)) {}
    auto poll = [&]() {
        g_rp.next = 0;
        replays_poll();
        i32 n = 0;
        while (event_take(&e)) n += e.kind == EV_MARKER && e.b == 4 && e.a >= start;
        return n;
    };
    g_rp = {};
    wcscpy_s(g_rp.fn_dir, demos);
    g_am.events[AMG_FORTNITE] = AM_KILL;
    T(poll() == 2 && poll() == 0);
    g_rp.loaded = false; // a restart: replays.tsv says it was read
    T(poll() == 0);
    // The log is read again when it changes: another player's login, so a new replay isn't theirs
    swprintf(file, MAX_PATH, L"%s\\FortniteGame.log", logs);
    // Z's: not a player in the replay
    const char *other = "LogOnline: Successfully logged in user. UserId=[5A5A5A5A5A5A5A5A5A5A5A5A5A5A5A5A]\n\n";
    put(file, other, strlen(other), 0);
    swprintf(file, MAX_PATH, L"%s\\next.replay", demos);
    put(file, f.b, f.n, 3600000000ll);
    T(poll() == 0 && !strcmp(g_rp.fn_owner, "5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a"));
    g_am.events[AMG_FORTNITE] = 0;
    g_rp = {};
    g_app.paths.local_dir = keep;
    SHFILEOPSTRUCTW op = {};
    wchar_t from[MAX_PATH + 1] = {};
    wcscpy_s(from, home.s);
    op.wFunc = FO_DELETE, op.pFrom = from, op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}

TEST(test_layers)
{
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    Path dir = {}, save_dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-test-layers-%u", tmp, GetCurrentProcessId());
    swprintf(save_dir.s, MAX_PATH, L"%srekodr-test-layers-save-%u", tmp, GetCurrentProcessId());
    auto fresh_store = [&]() {
        for (i32 k = 0; k < g_layers.set.count; k++) layer_free_samples(&g_layers.set.layers[k]);
        g_layers = {};
        g_layers.dir = dir;
    };
    fresh_store();
    const i64 T0 = 1000000000000ll, S = 1000000;
    i32 hr = layer_register("test heart", LAYER_VALUE, "Heart rate", "bpm", 50, 190),
        words = layer_register("test words", LAYER_TEXT, 0, 0, 0, 0), keys = layer_register("test keys", LAYER_INPUT, 0, 0, 0, 0);
    T(hr == 0 && words == 1 && keys == 2);
    T(layer_register("test heart", LAYER_VALUE, "Heart rate", "bpm", 50, 190) == hr &&
      layer_register("test heart", LAYER_TEXT, 0, 0, 0, 0) == -1);
    T(layer_register("", LAYER_VALUE, 0, 0, 0, 0) == -1 && layer_register(" x", LAYER_VALUE, 0, 0, 0, 0) == -1 &&
      layer_register("a\tb", LAYER_VALUE, 0, 0, 0, 0) == -1 && layer_register("x", LAYER_KINDS, 0, 0, 0, 0) == -1 &&
      layer_register("a|b", LAYER_VALUE, 0, 0, 0, 0) == -1);
    // The label is the name when none is given; a range only on a Value, and only when it is one
    T(!strcmp(g_layers.set.layers[words].label, "test words") && g_layers.set.layers[words].hi == 0);
    T(!strcmp(g_layers.set.layers[hr].label, "Heart rate") && !strcmp(g_layers.set.layers[hr].unit, "bpm"));
    // A minute: the heart every 10 s from 80, a line every 20 s, W held from 5 s to 25 s and Space tapped at 40 s
    for (i32 i = 0; i < 6; i++) T(layer_value(hr, T0 + i * 10 * S, 80 + i));
    layer_text(words, T0, T0 + 4 * S, "first words");
    layer_text(words, T0 + 20 * S, T0 + 24 * S, "rough guess");
    layer_text(words, T0 + 40 * S, T0 + 44 * S, "last\twords");
    layer_input(keys, T0 + 5 * S, 'W', true);
    layer_input(keys, T0 + 25 * S, 'W', false);
    layer_input(keys, T0 + 40 * S, VK_SPACE, true);
    layer_input(keys, T0 + 40 * S + S / 10, VK_SPACE, false);
    // The source's better guess at 15-30 s, in place of its own
    LayerSample better[2] = {};
    better[0].t_us = T0 + 26 * S, better[0].end_us = T0 + 28 * S, better[0].text = (char *)"and more";
    better[1].t_us = T0 + 21 * S, better[1].end_us = T0 + 23 * S, better[1].text = (char *)"better words";
    T(layer_replace(words, T0 + 15 * S, T0 + 30 * S, better, 2));
    T(!layer_replace(7, 0, 1, 0, 0) && !layer_value(-1, T0, 1) && !layer_value(hr, 0, 1));

    // Read again from its files, as after a restart: the same samples, each layer under its own name
    fresh_store();
    layers_load(&g_layers); // the header as read back, before a register could set it again
    const Layer *heart = test_layer_named(g_layers.set, "test heart");
    T(g_layers.set.count == 3 && heart && heart->lo == 50 && heart->hi == 190 && !strcmp(heart->label, "Heart rate") &&
      !strcmp(heart->unit, "bpm"));
    hr = layer_register("test heart", LAYER_VALUE, "Heart rate", "bpm", 50, 190);
    words = layer_register("test words", LAYER_TEXT, 0, 0, 0, 0);
    keys = layer_register("test keys", LAYER_INPUT, 0, 0, 0, 0);
    T(g_layers.set.count == 3 && hr >= 0 && words >= 0 && keys >= 0);
    const Layer &w0 = g_layers.set.layers[words];
    T(g_layers.set.layers[hr].count == 6 && w0.count == 4 && g_layers.set.layers[keys].count == 4);
    T(w0.s[1].t_us == T0 + 21 * S && !strcmp(w0.s[1].text, "better words") && !strcmp(w0.s[2].text, "and more"));
    T(!strcmp(w0.s[3].text, "last words") && w0.s[3].end_us == T0 + 44 * S);

    // A save of 8-50 s with a gap at 20-30 s: the heart from its last before, the lines that overlap, W held from
    // the start; then in the file's time, the gap closed up
    static LayerSet set;
    layers_slice(T0 + 8 * S, T0 + 50 * S, &set);
    const Layer *h = test_layer_named(set, "test heart"), *t = test_layer_named(set, "test words"),
                *k = test_layer_named(set, "test keys");
    T(set.count == 3 && h && t && k);
    if (h && t && k) {
        T(h->count == 5 && h->s[0].t_us == T0 && h->s[0].value == 80 && h->s[4].value == 84);
        T(t->count == 3 && !strcmp(t->s[0].text, "better words"));
        T(k->count == 4 && k->s[0].t_us == T0 + 8 * S && k->s[0].code == 'W' && k->s[0].value == 1);
    }
    layer_set_free(&set);
    SaveWork *w = &g_save_work;
    Path keep_save = w->cfg.save_dir, keep_lib = g_app.config.save_dir;
    w->cfg.save_dir = g_app.config.save_dir = save_dir;
    w->piece_count = 2;
    w->pieces[0] = {T0 + 8 * S, T0 + 20 * S, 0};
    w->pieces[1] = {T0 + 30 * S, T0 + 50 * S, 12 * S};
    Path video = {};
    swprintf(video.s, MAX_PATH, L"%s\\Clips\\2026\\Test clip.mp4", save_dir.s);
    save_layers(w, T0 + 8 * S, T0 + 50 * S, video);
    LibItem it = {};
    str_set(it.name, "Test clip");
    Path data = save_data_dir(save_dir);
    T(!wcscmp(lib_layers_path(it).s, path_join(data, L"Test clip.layers.txt").s));
    { // on disk: the wall clock in UTC microseconds, and the pieces that place it in the video
        static char text[8192];
        FILE *lf = _wfopen(lib_layers_path(it).s, L"rb");
        text[0] = 0;
        if (lf) text[fread(text, 1, sizeof text - 1, lf)] = 0, fclose(lf);
        T(strstr(text, "piece = 1000008000000 1000020000000 0\n") && strstr(text, "piece = 1000030000000 1000050000000 12000000\n"));
        T(strstr(text, "v = 1000000000000 80\n") && strstr(text, "i = 1000025000000 87 0\n"));
    }
    static LayerSet clip;
    T(lib_layers_read(it, &clip) && clip.count == 3);
    Path files[LIB_ITEM_FILES];
    T(lib_item_files(it, files) == 2 && !wcscmp(files[1].s, lib_layers_path(it).s));
    h = test_layer_named(clip, "test heart"), t = test_layer_named(clip, "test words"), k = test_layer_named(clip, "test keys");
    T(h && t && k);
    if (h && t && k) {
        T(h->count == 5 && h->s[0].t_us == 0 && h->s[1].t_us == 2 * S && h->s[2].t_us == 12 * S && h->s[3].t_us == 12 * S);
        T(h->s[4].t_us == 22 * S && h->s[4].value == 84);
        T(t->count == 1 && t->s[0].t_us == 22 * S && t->s[0].end_us == 26 * S && !strcmp(t->s[0].text, "last words"));
        T(k->count == 4 && k->s[0].t_us == 0 && k->s[1].t_us == 12 * S && k->s[1].value == 0 && k->s[2].code == VK_SPACE);
        T(k->s[3].t_us == 22 * S + S / 10);
        T(!strcmp(h->label, "Heart rate") && !strcmp(h->unit, "bpm") && h->lo == 50 && h->hi == 190);
    }
    // Nothing in a slice (before the first sample): the file still has the pieces, for markers that come later
    swprintf(video.s, MAX_PATH, L"%s\\Clips\\2026\\Empty clip.mp4", save_dir.s);
    save_layers(w, T0 - 100 * S, T0 - 80 * S, video);
    Path late_file = layers_video_path(save_dir, video);
    static LayerSet none;
    T(!wcscmp(late_file.s, path_join(data, L"Empty clip.layers.txt").s) && !layers_read(late_file, &none) && GetFileAttributesW(late_file.s) != INVALID_FILE_ATTRIBUTES);
    layer_set_free(&none);
    // Late markers: in video time, oldest first; one in the gap between pieces, or a second of the same, isn't added
    T(layers_mark_add(late_file, T0 + 40 * S, 4, "Kill") && layers_mark_add(late_file, T0 + 10 * S, 1, "Death"));
    T(!layers_mark_add(late_file, T0 + 25 * S, 4, "Gap") && !layers_mark_add(late_file, T0 + 60 * S, 4, "After"));
    T(!layers_mark_add(late_file, T0 + 40 * S, 4, "Kill"));
    T(layers_mark_add(late_file, T0 + 12 * S, 1, "Death", "killer=player;weapon=ak47u"));
    Marker late[8];
    T(layers_marks_read(late_file, late, 8) == 3);
    T(late[0].t_us == 2 * S && late[0].colour == 1 && !strcmp(late[0].note, "Death") && !late[0].detail[0]);
    T(late[1].t_us == 4 * S && !strcmp(late[1].note, "Death") && !strcmp(late[1].detail, "killer=player;weapon=ak47u"));
    T(late[2].t_us == 22 * S && late[2].colour == 4 && !strcmp(late[2].note, "Kill"));
    T(!layers_read(late_file, &none));
    layer_set_free(&none);
    T(layers_marks_read(path_join(data, L"No such clip.layers.txt"), late, 8) == 0);
    w->piece_count = 0;

    // An edit's switches: kept on disk, kept through Advanced and back
    static EditRecord e, er;
    static MediaInfo m;
    e = {}, m = {};
    m.duration = 32, m.width = 1920, m.height = 1080, m.fps = 30;
    str_set(e.layer_on[0], "test heart"), str_set(e.layer_on[1], "test words"), str_set(e.layer_on[2], "test keys");
    e.layer_on_count = 3;
    e.pieces[0] = {10, 30};
    e.piece_count = 1;
    T(!edit_is_default(e));
    Path ef = path_join(data, L"Test clip.rkdr");
    edit_write(ef, e);
    edit_read(ef, &er);
    T(er.layer_on_count == 3 && !strcmp(er.layer_on[1], "test words") && er.piece_count == 1);
    DeleteFileW(ef.s);
    er = e;
    edit_to_advanced(&er, m);
    T(er.mode == EDIT_ADVANCED && er.layer_on_count == 3 && !strcmp(er.layer_on[2], "test keys"));
    edit_to_simple(&er, m);
    T(er.layer_on_count == 3);

    // The render's layers: 10-30 s of the clip played from the start; the heart's number at the top right while it
    // holds, the line at the bottom, the keys held at the bottom left
    LayerSpan spans[] = {{10, 30, 0}};
    T(layers_ass(0, clip, e.layer_on, 0, spans, 1, 20, 1920, 1080) == 0);
    T(layers_ass(0, clip, e.layer_on, 3, spans, 1, 20, 1920, 1080) == 6);
    T(layers_ass(0, clip, e.layer_on + 1, 1, spans, 1, 20, 1920, 1080) == 1);
    Path ass = path_join(data, L"test.ass");
    FILE *f = _wfopen(ass.s, L"wb");
    if (f) layers_ass(f, clip, e.layer_on, 3, spans, 1, 20, 1920, 1080), fclose(f);
    static char text[8192];
    text[0] = 0;
    f = _wfopen(ass.s, L"rb");
    if (f) text[fread(text, 1, sizeof text - 1, f)] = 0, fclose(f);
    DeleteFileW(ass.s);
    T(strstr(text, "PlayResX: 1920\nPlayResY: 1080\n") != 0);
    T(strstr(text, "Style: Value,Segoe UI,49,") != 0 && strstr(text, ",9,36,36,36,1\n") != 0);
    T(strstr(text, "Dialogue: 0,0:00:00.00,0:00:02.00,Value,,0,0,36,,81\n") != 0);
    T(strstr(text, "Dialogue: 0,0:00:02.00,0:00:12.00,Value,,0,0,36,,83\n") != 0);
    T(strstr(text, "Dialogue: 0,0:00:12.00,0:00:20.00,Value,,0,0,36,,84\n") != 0);
    T(strstr(text, ",82\n") == 0);
    T(strstr(text, "Dialogue: 0,0:00:12.00,0:00:16.00,Text,,0,0,36,,last words\n") != 0);
    T(strstr(text, "Dialogue: 0,0:00:00.00,0:00:02.00,Input,,0,0,36,,W\n") != 0);
    T(strstr(text, "Dialogue: 0,0:00:12.00,0:00:12.10,Input,,0,0,36,,#32\n") != 0);
    // Two of a kind stack, and a line's braces and backslashes stay text
    static LayerSet two;
    two = {};
    two.count = 2;
    str_set(two.layers[0].name, "a"), str_set(two.layers[1].name, "b");
    two.layers[0].kind = two.layers[1].kind = LAYER_TEXT;
    LayerSample line = {};
    line.t_us = 11 * S, line.end_us = 12 * S, line.text = (char *)"x {y} \\n";
    layer_insert(&two.layers[0], layer_sample_clean(LAYER_TEXT, line));
    layer_insert(&two.layers[1], layer_sample_clean(LAYER_TEXT, line));
    char on2[2][LAYER_NAME_MAX] = {"a", "b"};
    f = _wfopen(ass.s, L"wb");
    i32 events = 0;
    if (f) events = layers_ass(f, two, on2, 2, spans, 1, 20, 1920, 1080), fclose(f);
    T(events == 2);
    f = _wfopen(ass.s, L"rb");
    text[0] = 0;
    if (f) text[fread(text, 1, sizeof text - 1, f)] = 0, fclose(f);
    DeleteFileW(ass.s);
    T(strstr(text, "Text,,0,0,36,,x \\{y\\} \\") != 0 && strstr(text, "Text,,0,0,97,,x") != 0);
    T(strstr(text, "\\n\n") == 0);
    layer_set_free(&two);
    layer_set_free(&clip);

    // Spans held until the next: Discord 0-10 s, a 1 s flick to Steam, Discord on to 20 s, nothing in front 20-30 s,
    // then the game from 30 s on. Shown steady: Discord 0-20 s whole, a gap, the game from 30 s.
    i32 front = layer_register("test front", LAYER_SPANS, "Front window", 0, 0, 0);
    T(front >= 0);
    layer_hold(front, T0, "Discord");
    layer_hold(front, T0 + 10 * S, "Steam");
    layer_hold(front, T0 + 11 * S, "Discord");
    layer_hold(front, T0 + 20 * S, "");
    layer_hold(front, T0 + 30 * S, "Overwatch");
    const Layer &fl = g_layers.set.layers[front];
    T(fl.count == 5 && fl.s[0].end_us == 0 && layer_end_of(fl, 0, 0) == T0 + 10 * S && layer_end_of(fl, 4, 7) == 7);
    LayerRun runs[8];
    i32 nr = layer_steady_runs(fl, T0, T0 + 60 * S, T0 + 60 * S, LAYER_STEADY_US, 0, runs, COUNT(runs));
    T(nr == 2 && runs[0].a == T0 && runs[0].z == T0 + 20 * S && !strcmp(runs[0].label, "Discord"));
    T(runs[1].a == T0 + 30 * S && runs[1].z == T0 + 60 * S && !strcmp(runs[1].label, "Overwatch"));
    // Unsteady, every switch shows; a view starting mid-run keeps the run's start
    T(layer_steady_runs(fl, T0, T0 + 60 * S, T0 + 60 * S, 0, 0, runs, COUNT(runs)) == 4);
    T(layer_steady_runs(fl, T0 + 15 * S, T0 + 16 * S, T0 + 60 * S, LAYER_STEADY_US, 0, runs, COUNT(runs)) == 1 &&
      runs[0].a == T0 && runs[0].z == T0 + 20 * S);
    // Gathered into pixel columns: a column of short runs shows the label covering most of it, long runs stay as
    // they are, and past the cap the last run reaches on to the end
    {
        LayerRun lod[16];
        LayerRunLod b = layer_lod_begin(lod, COUNT(lod), 0, 10 * S);
        layer_lod_add(&b, {0, 3 * S, "A"});
        layer_lod_add(&b, {3 * S, 9 * S, "B"});
        layer_lod_add(&b, {9 * S, 10 * S, "A"});
        layer_lod_add(&b, {10 * S, 40 * S, "C"});
        layer_lod_add(&b, {40 * S, 42 * S, "D"});
        layer_lod_add(&b, {42 * S, 70 * S, "C"});
        i32 n = layer_lod_end(&b);
        T(!strcmp(lod[0].label, "B") && lod[0].a == 0 && lod[0].z == 10 * S);
        T(!strcmp(lod[1].label, "C") && lod[1].a == 10 * S && lod[1].z == 40 * S);
        T(n == 4 && !strcmp(lod[2].label, "D") && lod[2].a == 40 * S && lod[2].z == 42 * S);
        T(!strcmp(lod[3].label, "C") && lod[3].z == 70 * S);
        b = layer_lod_begin(lod, 4, 0, 0);
        for (i32 i = 0; i < 100; i++) layer_lod_add(&b, {i * 10 * S, (i + 1) * 10 * S, i % 2 ? "A" : "B"});
        T(layer_lod_end(&b) == 4 && lod[3].z == 1000 * S);
    }
    {
        // A day of switching every 30 s, more runs than the cap holds: at a column of 10 minutes there is about a
        // run a column, the newest reaches now, and nothing is past the cap
        i32 busy = layer_register("test switching", LAYER_SPANS, "Switching", 0, 0, 0);
        T(busy >= 0);
        const i64 day = 24 * 3600 * S, step = 30 * S;
        for (i64 at = 0; at < day; at += step) layer_hold(busy, T0 + at, (at / step) % 3 ? "Code" : "Brave Browser");
        const Layer &bl = g_layers.set.layers[busy];
        static LayerRun many[512];
        i32 plain = layer_steady_runs(bl, T0, T0 + day, T0 + day, LAYER_STEADY_US, 0, many, COUNT(many));
        T(plain == COUNT(many) && many[plain - 1].z == T0 + day); // at the cap, the last run reaches on to the end
        i64 col = 600 * S;
        i32 n = layer_steady_runs(bl, T0, T0 + day, T0 + day, LAYER_STEADY_US, col, many, COUNT(many));
        T(n > 0 && n <= (i32)(day / col) + 2 && many[n - 1].z == T0 + day && many[0].a == T0);
        bool ordered = true;
        for (i32 i = 1; i < n; i++) ordered = ordered && many[i].a >= many[i - 1].z;
        T(ordered && !strcmp(many[0].label, "Code"));
    }
    {
        // The timeline's runs: segments 50 ms apart or less are one run; an open segment reaches on to now, 12 s at most
        TlSpan r[4];
        i32 n = 0;
        n = tl_span_join(r, n, 0, 2 * TL_SEC, 0);
        n = tl_span_join(r, n, 2 * TL_SEC + 30000, 4 * TL_SEC, 0);
        n = tl_span_join(r, n, 5 * TL_SEC, 7 * TL_SEC, 0);
        n = tl_span_join(r, n, 7 * TL_SEC + 10000, 7 * TL_SEC + 10000, 7 * TL_SEC + 10000);
        T(n == 2 && r[0].a == 0 && r[0].z == 4 * TL_SEC && r[1].a == 5 * TL_SEC && r[1].open == 7 * TL_SEC + 10000);
        T(tl_snd_end(r[1], 100 * TL_SEC) == 19 * TL_SEC + 10000 && tl_snd_end(r[1], 8 * TL_SEC) == 8 * TL_SEC);
        T(tl_snd_end(r[0], 100 * TL_SEC) == 4 * TL_SEC);
        T(tl_span_after(r, n, 3 * TL_SEC) == 0 && tl_span_after(r, n, 4 * TL_SEC) == 1 && tl_span_after(r, n, 9 * TL_SEC) == 2);
        // A stream's peaks summed up, read in two goes: the loudest of each 64 and of each 1024
        static u8 v[3000];
        for (i32 i = 0; i < 3000; i++) v[i] = (u8)(i % 200);
        v[2500] = 250;
        TlPeakSum p = {};
        tl_peak_sum_add(&p, v, 1000, 0);
        tl_peak_sum_add(&p, v + 1000, 2000, 1000);
        T(p.count == 3000 && p.c1[0] == 63 && p.c1[2500 / 64] == 250 && p.c2[0] == 199 && p.c2[2] == 250);
        T(tl_peak_sum_in(p, 0, 0, 3000 * TL_PEAK_US) == 250 / 255.f);    // wide: from the coarser copy
        T(tl_peak_sum_in(p, 0, 0, 100 * TL_PEAK_US) == 127 / 255.f);     // the 64s it touches
        T(tl_peak_sum_in(p, 0, 4000 * TL_PEAK_US, 5000 * TL_PEAK_US) == 0); // past its end
        // A coarse value is in one column only, the one its first peak is in: the loud first 64 aren't in 60-128
        p.c1[0] = 240;
        T(tl_peak_sum_in(p, 0, 0, 60 * TL_PEAK_US) == 240 / 255.f);
        T(tl_peak_sum_in(p, 0, 60 * TL_PEAK_US, 128 * TL_PEAK_US) == 127 / 255.f);
        T(tl_peak_sum_in(p, 0, 10 * TL_PEAK_US, 20 * TL_PEAK_US) == 240 / 255.f); // none starts in it: the one it's in
        free(p.c1);
        free(p.c2);
    }
    // A save of 5-40 s: the held lines get their ends, the last one the save's end; in the clip they are spans again
    layers_slice(T0 + 5 * S, T0 + 40 * S, &set);
    const Layer *fs = test_layer_named(set, "test front");
    T(fs && fs->kind == LAYER_SPANS && fs->count == 5 && fs->s[0].end_us == T0 + 10 * S && fs->s[4].end_us == T0 + 40 * S);
    T(fs && !strcmp(fs->label, "Front window"));
    layer_set_free(&set);
    swprintf(video.s, MAX_PATH, L"%s\\Clips\\2026\\Front clip.mp4", save_dir.s);
    w->piece_count = 1;
    w->pieces[0] = {T0 + 5 * S, T0 + 40 * S, 0};
    save_layers(w, T0 + 5 * S, T0 + 40 * S, video);
    w->piece_count = 0;
    str_set(it.name, "Front clip");
    T(lib_layers_read(it, &clip));
    fs = test_layer_named(clip, "test front");
    T(fs && fs->kind == LAYER_SPANS && fs->count == 5 && fs->s[0].t_us == 0 && fs->s[0].end_us == 5 * S);
    T(fs && fs->s[3].text && !fs->s[3].text[0] && !strcmp(fs->s[4].text, "Overwatch") && fs->s[4].end_us == 35 * S);
    // Burned in at the top left, steady
    char on_front[1][LAYER_NAME_MAX] = {"test front"};
    LayerSpan whole[] = {{0, 35, 0}};
    f = _wfopen(ass.s, L"wb");
    if (f) layers_ass(f, clip, on_front, 1, whole, 1, 35, 1920, 1080), fclose(f);
    f = _wfopen(ass.s, L"rb");
    text[0] = 0;
    if (f) text[fread(text, 1, sizeof text - 1, f)] = 0, fclose(f);
    DeleteFileW(ass.s);
    T(strstr(text, "Style: Spans,") != 0 && strstr(text, "0:00:00.00,0:00:15.00,Spans,,0,0,36,,Discord\n") != 0);
    T(strstr(text, "0:00:25.00,0:00:35.00,Spans,,0,0,36,,Overwatch\n") != 0 && strstr(text, "Steam") == 0);
    layer_set_free(&clip);

    // Pruned as the buffer moves on: not until the oldest is well behind, then all but the heart's last
    layers_prune(T0 + 45 * S);
    T(g_layers.set.layers[hr].count == 6 && g_layers.set.layers[keys].count == 4);
    layers_prune(T0 + 700 * S);
    fresh_store();
    hr = layer_register("test heart", LAYER_VALUE, "Heart rate", "bpm", 50, 190), words = layer_register("test words", LAYER_TEXT, 0, 0, 0, 0);
    keys = layer_register("test keys", LAYER_INPUT, 0, 0, 0, 0);
    T(g_layers.set.layers[hr].count == 1 && g_layers.set.layers[hr].s[0].value == 85);
    T(g_layers.set.layers[words].count == 0 && g_layers.set.layers[keys].count == 0);

    // A write stuck on the disk holds no one up: with io held (a slow disk), a push from another thread waits in
    // layers_flush, not on the lock, and the heads still come at once; the sample is on disk once io is let go
    struct Pusher {
        static DWORD WINAPI run(void *arg) // T0 + 800 s
        {
            return layer_value(*(i32 *)arg, 1000800000000ll, 77) ? 0 : 1;
        }
    };
    AcquireSRWLockExclusive(&g_layers.io);
    HANDLE th = thread_start(Pusher::run, &hr);
    u64 t0 = GetTickCount64();
    while (true) {
        AcquireSRWLockShared(&g_layers.lock);
        bool queued = g_layers.first != 0;
        ReleaseSRWLockShared(&g_layers.lock);
        if (queued || GetTickCount64() - t0 > 5000) break;
        Sleep(1);
    }
    Layer heads[LAYER_MAX];
    u64 t1 = GetTickCount64();
    T(layers_heads(heads, LAYER_MAX) == g_layers.set.count && GetTickCount64() - t1 < 100);
    T(g_layers.first != 0 && WaitForSingleObject(th, 0) == WAIT_TIMEOUT);
    ReleaseSRWLockExclusive(&g_layers.io);
    DWORD code = 1;
    T(WaitForSingleObject(th, 5000) == WAIT_OBJECT_0 && GetExitCodeThread(th, &code) && code == 0);
    CloseHandle(th);
    T(g_layers.first == 0);
    fresh_store();
    hr = layer_register("test heart", LAYER_VALUE, "Heart rate", "bpm", 50, 190);
    T(g_layers.set.layers[hr].count == 2 && g_layers.set.layers[hr].s[1].value == 77);

    fresh_store();
    g_layers.dir = {};
    test_remove_dir(dir);
    test_remove_dir(data);
    RemoveDirectoryW(save_dir.s);
    w->cfg.save_dir = keep_save, g_app.config.save_dir = keep_lib;
}

// A held line (the program in front) never runs across a time Rekodr wasn't watching: it ends where Rekodr was last
// seen, when held lines are closed (sleep, session end, quitting), and on the next start if Rekodr stopped unseen.
TEST(test_layers_held)
{
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    Path dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-test-held-%u", tmp, GetCurrentProcessId());
    auto fresh_store = [&]() {
        for (i32 k = 0; k < g_layers.set.count; k++) layer_free_samples(&g_layers.set.layers[k]);
        g_layers = {};
        g_layers.dir = dir;
    };
    fresh_store();
    const i64 T0 = 1000000000000ll, S = 1000000;
    i32 front = layer_register("test front", LAYER_SPANS, 0, 0, 0, 0), heart = layer_register("test bpm", LAYER_VALUE, 0, 0, 0, 0);
    T(layer_hold(front, T0, "Terminal") && layer_value(heart, T0, 70));
    layers_seen(T0 + 30 * S);
    // Rekodr stopped without a word: the next start ends the line where it was last seen
    fresh_store();
    front = layer_register("test front", LAYER_SPANS, 0, 0, 0, 0), heart = layer_register("test bpm", LAYER_VALUE, 0, 0, 0, 0);
    const Layer *l = &g_layers.set.layers[front];
    T(l->count == 1 && l->s[0].end_us == T0 + 30 * S && g_layers.set.layers[heart].s[0].end_us == 0);
    // A line held this run, then sleep: it ends then, and the source is told to hold it afresh
    T(layer_hold(front, T0 + 3600 * S, "Terminal"));
    LONG closed = layers_closed();
    layers_close_held(T0 + 3700 * S);
    T(l->s[1].end_us == T0 + 3700 * S && layers_closed() != closed);
    closed = layers_closed();
    layers_close_held(T0 + 3800 * S); // nothing held: nothing changes
    T(l->s[1].end_us == T0 + 3700 * S && layers_closed() == closed);
    // Seen before the line began (the clock moved): it ends where it began
    T(layer_hold(front, T0 + 4000 * S, "Browser"));
    layers_seen(T0 + 3900 * S);
    fresh_store();
    front = layer_register("test front", LAYER_SPANS, 0, 0, 0, 0);
    l = &g_layers.set.layers[front];
    T(l->count == 3 && l->s[1].end_us == T0 + 3700 * S && l->s[2].end_us == T0 + 4000 * S);
    // Read once more: the ends were written, and a line that ended stays as it is
    layers_seen(T0 + 9000 * S);
    fresh_store();
    front = layer_register("test front", LAYER_SPANS, 0, 0, 0, 0);
    l = &g_layers.set.layers[front];
    T(l->count == 3 && l->s[0].end_us == T0 + 30 * S && l->s[2].end_us == T0 + 4000 * S);
    // Main's store: it reads the files and writes none. A line held in them stays held: the recorder ends it.
    T(layer_hold(front, T0 + 9500 * S, "Terminal"));
    fresh_store();
    g_layer_seen_count = 0;
    g_layers_read_only = true;
    front = layer_register("test front", LAYER_SPANS, 0, 0, 0, 0);
    l = &g_layers.set.layers[front];
    T(l->count == 4 && l->s[3].end_us == 0);
    Path file = layer_file(dir, "test front");
    auto fsize = [](const Path &f) {
        WIN32_FILE_ATTRIBUTE_DATA a;
        return GetFileAttributesExW(f.s, GetFileExInfoStandard, &a) ? (i64)a.nFileSizeHigh << 32 | a.nFileSizeLow : -1;
    };
    i64 size_before = fsize(file);
    T(layer_hold(front, T0 + 9550 * S, "Mine") && l->count == 5);
    layers_close_held(T0 + 9560 * S);
    layers_seen(T0 + 9570 * S);
    T(fsize(file) == size_before && layers_seen_read(dir) == T0 + 9000 * S); // nothing written
    // What the recorder adds is picked up; a line it is still writing waits until it is whole
    fresh_store();
    g_layer_seen_count = 0;
    front = layer_register("test front", LAYER_SPANS, 0, 0, 0, 0);
    l = &g_layers.set.layers[front];
    T(l->count == 4);
    auto add = [&](const char *text) {
        FILE *f = _wfopen(file.s, L"ab");
        fputs(text, f);
        fclose(f);
    };
    char more[160];
    snprintf(more, sizeof more, "%lld\t0\t0\t0\tBrowser\n%lld\t0\t0\t0\tHal", (long long)(T0 + 9600 * S),
             (long long)(T0 + 9700 * S));
    add(more);
    layers_pickup();
    T(l->count == 5 && !strcmp(l->s[4].text, "Browser"));
    add("f\n");
    layers_pickup();
    T(l->count == 6 && !strcmp(l->s[5].text, "Half"));
    layers_pickup();
    T(l->count == 6); // nothing new
    // Written whole again (its held line ended, or pruned): read whole, in the same place
    {
        Path tmp = file;
        wcscat_s(tmp.s, L".tmp");
        FILE *f = _wfopen(tmp.s, L"wb");
        fprintf(f, "spans\ttest front\ttest front\t\t0\t0\tmedium\n%lld\t%lld\t0\t0\tBrowser\n",
                (long long)(T0 + 9600 * S), (long long)(T0 + 9800 * S));
        fclose(f);
        T(MoveFileExW(tmp.s, file.s, MOVEFILE_REPLACE_EXISTING));
    }
    layers_pickup();
    l = &g_layers.set.layers[front];
    T(l->count == 1 && l->s[0].end_us == T0 + 9800 * S && !strcmp(l->name, "test front"));
    // A new layer's file is read too
    {
        Path other = layer_file(dir, "test new");
        FILE *f = _wfopen(other.s, L"wb");
        fprintf(f, "value\ttest new\ttest new\t\t0\t0\tmedium\n%lld\t0\t5\t0\t\n", (long long)(T0 + 9900 * S));
        fclose(f);
    }
    i32 before = g_layers.set.count;
    layers_pickup();
    T(g_layers.set.count == before + 1 && !strcmp(g_layers.set.layers[before].name, "test new") &&
      g_layers.set.layers[before].s[0].value == 5);
    // A file that grew for a layer not in the set (it was full) is read whole: no line is passed over
    Path other = layer_file(dir, "test new");
    layer_free_samples(&g_layers.set.layers[before]);
    g_layers.set.count = before;
    {
        FILE *f = _wfopen(other.s, L"ab");
        fprintf(f, "%lld\t0\t6\t0\t\n", (long long)(T0 + 9950 * S));
        fclose(f);
    }
    layers_pickup();
    T(g_layers.set.count == before + 1 && g_layers.set.layers[before].count == 2 &&
      g_layers.set.layers[before].s[1].value == 6);
    // A file that went away frees its slot and empties its layer, which keeps its place
    i32 slots = g_layer_seen_count;
    T(DeleteFileW(other.s));
    layers_pickup();
    T(g_layer_seen_count == slots - 1 && g_layers.set.count == before + 1 && g_layers.set.layers[before].count == 0);
    T(g_layers.set.layers[front].count == 1);
    g_layers_read_only = false;
    g_layer_seen_count = 0;
    fresh_store();
    g_layers.dir = {};
    test_remove_dir(dir);
}

// The Activity layer: kept as "Busy", shown as "Activity" whatever label its file has, and the file left as it is.
// Spans named "Busy/away" or labelled "AFK", in the store or a clip's file, are never read.
TEST(test_layers_activity)
{
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    Path dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-test-activity-%u", tmp, GetCurrentProcessId());
    CreateDirectoryW(dir.s, 0);
    auto put = [&](const Path &p, const char *text) {
        FILE *f = _wfopen(p.s, L"wb");
        if (f) fputs(text, f), fclose(f);
    };
    auto first_line = [&](const Path &p, char *out, i32 cap) {
        out[0] = 0;
        FILE *f = _wfopen(p.s, L"rb");
        if (f) fgets(out, cap, f), fclose(f);
    };
    const char busy_head[] = "value\tBusy\tBusy\t/s\t0\t12\n";
    Path busy = layer_file(dir, BUSY_LAYER);
    put(busy, "value\tBusy\tBusy\t/s\t0\t12\n1000000000000\t0\t4\t0\t\n");
    put(layer_file(dir, "Busy/away"), "spans\tBusy/away\tAFK\t\t0\t0\n1000000000000\t1000060000000\t0\t0\tAFK\n");
    put(layer_file(dir, "p/idle"), "spans\tp/idle\tAFK\t\t0\t0\n1000000000000\t1000060000000\t0\t0\tAFK\n");
    put(layer_file(dir, "Front window"),
        "spans\tFront window\tFront window\t\t0\t0\n1000000000000\t1000060000000\t0\t0\tTerminal\n");
    auto fresh_store = [&]() {
        for (i32 k = 0; k < g_layers.set.count; k++) layer_free_samples(&g_layers.set.layers[k]);
        g_layers = {};
        g_layers.dir = dir;
    };
    fresh_store();
    Layer heads[LAYER_MAX];
    i32 n = layers_heads(heads, LAYER_MAX);
    const Layer *b = test_layer_named(g_layers.set, BUSY_LAYER);
    T(n == 2 && b && !strcmp(b->label, "Activity") && b->count == 1 && test_layer_named(g_layers.set, "Front window"));
    T(b->height == LAYER_THIN && test_layer_named(g_layers.set, "Front window")->height == LAYER_MEDIUM); // unsaid
    T(!test_layer_named(g_layers.set, "Busy/away") && !test_layer_named(g_layers.set, "p/idle"));
    for (i32 i = 0; i < n; i++) T(strcmp(heads[i].label, "AFK") && strcmp(heads[i].label, "Busy"));
    // Registered as busy_apply does: the same layer, already thin, so its file not rewritten
    T(layer_register(BUSY_LAYER, LAYER_VALUE, BUSY_LABEL, "/s", 0, BUSY_HI, LAYER_THIN) >= 0 && g_layers.set.count == 2);
    char line[128];
    first_line(busy, line, sizeof line);
    T(!strcmp(line, busy_head));
    // Another height for it is written into its head, after the range
    T(layer_register(BUSY_LAYER, LAYER_VALUE, BUSY_LABEL, "/s", 0, BUSY_HI, LAYER_LARGE) >= 0);
    first_line(busy, line, sizeof line);
    T(!strcmp(line, "value\tBusy\tActivity\t/s\t0\t12\tlarge\n"));
    fresh_store();
    n = layers_heads(heads, LAYER_MAX);
    b = test_layer_named(g_layers.set, BUSY_LAYER);
    T(b && b->height == LAYER_THIN && b->count == 1 && b->s[0].value == 4); // the Activity layer always thin
    fresh_store();
    T(layer_register("p/heart", LAYER_VALUE, "Heart", "bpm", 50, 190, LAYER_LARGE) >= 0);
    fresh_store();
    n = layers_heads(heads, LAYER_MAX);
    T(test_layer_named(g_layers.set, "p/heart") && test_layer_named(g_layers.set, "p/heart")->height == LAYER_LARGE);
    // A clip's layers file with both: Activity read, AFK left out
    Path clip = path_join(dir, L"clip.layers.txt");
    put(clip, "piece = 1000000000000 1000060000000 0\n"
              "layer = value | Busy | Busy | /s | 0 | 12\nv = 1000000000000 4\n"
              "layer = spans | Busy/away | AFK |  | 0 | 0\ns = 1000000000000 1000060000000 AFK\n");
    LayerSet set;
    T(layers_read(clip, &set) && set.count == 1 && !strcmp(set.layers[0].name, BUSY_LAYER) &&
      !strcmp(set.layers[0].label, "Activity") && set.layers[0].count == 1);
    layer_set_free(&set);
    fresh_store();
    g_layers.dir = {};
    test_remove_dir(dir);
}

// Plugins: plugin.txt read and refused, and the lines a plugin sends kept or dropped
TEST(test_plugins)
{
    // The timeline's value colours run grey to red, through green
    T(tl_value_colour(0) == 0x96a0a8 && tl_value_colour(1) == 0xe82014 && tl_value_colour(-3) == 0x96a0a8 &&
      tl_value_colour(0.42) == 0x3cbe5a);
    // Data rows: only those in timeline_show, never Input
    {
        Config rc = {};
        Layer in = {}, val = {};
        in.kind = LAYER_INPUT, val.kind = LAYER_VALUE;
        str_set(in.name, "p/keys");
        str_set(val.name, "p/heart");
        str_set(rc.timeline_show, "Clips|p/keys|p/heart");
        T(tl_data_shown(rc, val) && !tl_data_shown(rc, in));
        str_set(rc.timeline_show, "Clips");
        T(!tl_data_shown(rc, val));
    }

    char list[64] = "";
    word_list_toggle(list, sizeof list, "heart");
    word_list_toggle(list, sizeof list, "keys");
    T(!strcmp(list, "heart|keys") && word_list_has(list, "keys") && !word_list_has(list, "key"));
    word_list_toggle(list, sizeof list, "heart");
    T(!strcmp(list, "keys") && !word_list_has(list, "heart") && !word_list_has(list, ""));

    Plugin p;
    T(plugin_manifest_parse("heart", "# a test\r\nname = Heart\r\nexe = heart.exe\r\nrun = game\r\n"
                                     "layer = bpm | value | Heart rate | bpm | 50-190\r\n"
                                     "layer = song | text large\nlayer = app | spans  thin | Window\n"
                                     "layer = keys | input | Keys | 0x57 65, 32\n", &p));
    T(!strcmp(p.name, "Heart") && !wcscmp(p.exe, L"heart.exe") && p.game_only && p.layer_count == 4);
    T(p.layers[0].height == LAYER_MEDIUM && p.layers[1].height == LAYER_LARGE && p.layers[2].height == LAYER_THIN);
    T(p.layers[0].kind == LAYER_VALUE && !strcmp(p.layers[0].unit, "bpm") && p.layers[0].lo == 50 &&
      p.layers[0].hi == 190 && !strcmp(p.layers[0].label, "Heart rate"));
    T(p.layers[1].kind == LAYER_TEXT && !strcmp(p.layers[1].label, "song") && p.layers[2].kind == LAYER_SPANS);
    T(p.layers[3].code_count == 3 && p.layers[3].codes[0] == 'W' && p.layers[3].codes[1] == 'A' &&
      p.layers[3].codes[2] == ' ');
    T(plugin_manifest_parse("x", "exe = x.exe\nlayer = a | value\n", &p) && !strcmp(p.name, "x") && !p.game_only);
    const char *bad[] = {
        "layer = a | value\n",                                  // no exe
        "exe = x.exe\n",                                        // no layers
        "exe = ..\\x.exe\nlayer = a | value\n",                 // not in the folder
        "exe = x.bat\nlayer = a | value\n",                     // not a program
        "exe = x.exe\nrun = sometimes\nlayer = a | value\n",
        "exe = x.exe\nlayer = a b | value\n",                   // the id has a space
        "exe = x.exe\nlayer = a | sound\n",
        "exe = x.exe\nlayer = a | value huge\n",                // not a height
        "exe = x.exe\nlayer = a | value | A | u | 9-3\n",       // the range runs backwards
        "exe = x.exe\nlayer = a | input | A\n",                 // no codes
        "exe = x.exe\nlayer = a | input | A | W\n",             // a code that isn't a number
        "exe = x.exe\nlayer = a | value\nlayer = a | text\n",   // twice
        "exe = x.exe\nlayer = a | value\nlayer = b | value\nlayer = c | value\nlayer = d | value\nlayer = e | value\n",
        "exe = x.exe\nwhat\nlayer = a | value\n",
    };
    for (const char *b : bad) T(!plugin_manifest_parse("x", b, &p) && p.why[0]);
    T(!plugin_manifest_parse("a folder name far too long", "exe = x.exe\nlayer = a | value\n", &p));
    T(!plugin_manifest_parse("a=b", "exe = x.exe\nlayer = a | value\n", &p)); // its config key would break

    // Events: a plugin with only events is fine; game is kept in lower case
    T(plugin_manifest_parse("ow", "name = Overwatch\nexe = owmarks.exe\ngame = Overwatch.exe\nevents = kill, death win\n", &p));
    T(!strcmp(p.game, "overwatch.exe") && p.events == (AM_KILL | AM_DEATH | AM_WIN) && !p.layer_count);
    const char *bad_events[] = {
        "exe = x.exe\nevents = kill frag\n",        // not an event
        "exe = x.exe\nevents = \n",                 // no layers or events
        "exe = x.exe\ngame = x\nevents = kill\n",   // not a program
        "exe = x.exe\ngame = c:\\x.exe\nevents = kill\n",
    };
    for (const char *b : bad_events) T(!plugin_manifest_parse("x", b, &p) && p.why[0]);
    // The sample plugin in docs reads
    {
        char *sample = read_file(test_repo_file(L"docs\\examples\\log-markers\\plugin.txt").s, 0);
        T(sample && plugin_manifest_parse("log-markers", sample, &p) && !strcmp(p.game, "mygame.exe") &&
          p.events == (AM_KILL | AM_DEATH | AM_WIN));
        free(sample);
    }

    // Event lines: a marker each, with the event's colour and note, or the plugin's note; @-<ms> moves it back
    {
        Event e;
        while (event_take(&e)) {}
        T(plugin_manifest_parse("ow", "name = Overwatch\nexe = owmarks.exe\ngame = overwatch.exe\nevents = kill death win\n", &p));
        p.marking = AM_KILL | AM_WIN;
        const i64 E0 = 1000000000000ll;
        auto ev = [&](const char *s) { return plugin_line(&p, s, (i32)strlen(s), E0); };
        T(ev("e kill") == PDROP_NONE && ev("e win Victory @-1500") == PDROP_NONE && ev("e kill Ana @-0") == PDROP_NONE);
        T(ev("e death") == PDROP_OFF);                                    // its tick is off
        T(ev("e goal") == PDROP_EVENT && ev("e frag") == PDROP_EVENT);    // not in plugin.txt
        T(ev("e ") == PDROP_BAD && ev("e kill @-x") == PDROP_BAD && ev("e kill @-700000") == PDROP_BAD);
        T(ev("e kill mail a@b") == PDROP_NONE);                           // an @ in the note is the note's
        Event got[8];
        i32 n = 0;
        while (n < 8 && event_take(&got[n])) n += got[n].kind == EV_MARKER;
        T(n == 4);
        T(got[0].a == E0 && got[0].b == 4 && !strcmp(got[0].text, "Kill\tevent=kill"));
        T(got[1].a == E0 - 1500000 && got[1].b == 3 && !strcmp(got[1].text, "Victory\tevent=win"));
        T(got[2].a == E0 && !strcmp(got[2].text, "Ana\tevent=kill") && !strcmp(got[3].text, "mail a@b\tevent=kill"));

        // Ticks: all its events until some are saved, then only those it has
        Config tc = {};
        T(plugin_ticks(&tc, &p) == (AM_KILL | AM_DEATH | AM_WIN));
        char v1[] = "death,goal";
        config_set(&tc, "am_events_plugin_ow", v1);
        T(tc.am_plugin_count == 1 && plugin_ticks(&tc, &p) == AM_DEATH);
        char v2[] = "";
        config_set(&tc, "am_events_plugin_ow", v2);
        T(tc.am_plugin_count == 1 && plugin_ticks(&tc, &p) == 0);
        for (i32 k = 0; k < AM_PLUGIN_TICKS + 2; k++) {
            char key[40], v3[] = "kill";
            snprintf(key, sizeof key, "am_events_plugin_p%d", k);
            config_set(&tc, key, v3);
        }
        T(tc.am_plugin_count == AM_PLUGIN_TICKS && !am_plugin_ticks(&tc, "ow", false) &&
          am_plugin_ticks(&tc, "p17", false));                            // the oldest went
    }

    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    Path dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-test-plugins-%u", tmp, GetCurrentProcessId());
    for (i32 k = 0; k < g_layers.set.count; k++) layer_free_samples(&g_layers.set.layers[k]);
    g_layers = {};
    g_layers.dir = dir;
    T(plugin_manifest_parse("heart", "exe = heart.exe\nlayer = bpm | value | Heart rate | bpm | 50-190\n"
                                     "layer = song | text\nlayer = app | spans\nlayer = keys | input | Keys | 87 65\n",
                            &p));
    T(plugin_register(&p));
    const Layer *bpm = test_layer_named(g_layers.set, "heart/bpm");
    T(bpm && bpm->kind == LAYER_VALUE && bpm->lo == 50 && bpm->hi == 190 && !strcmp(bpm->label, "Heart rate"));
    T(test_layer_named(g_layers.set, "heart/keys") != 0);
    const i64 T0 = 1000000000000ll, MS = 1000;
    auto line = [&](const char *s, i64 t) { return plugin_line(&p, s, (i32)strlen(s), t); };
    T(line("v bpm 80", T0) == PDROP_NONE && line("v bpm 81.5 ", T0 + 150 * MS) == PDROP_NONE);
    T(line("v bpm 99", T0 + 200 * MS) == PDROP_FAST);          // under 100 ms after the last one kept
    T(line("v bpm x", T0 + 400 * MS) == PDROP_BAD && line("v bpm", T0 + 400 * MS) == PDROP_BAD &&
      line("v bpm 1e999", T0 + 400 * MS) == PDROP_BAD && line("v song 3", T0 + 400 * MS) == PDROP_BAD);
    T(line("v pulse 80", T0) == PDROP_ID && line("x bpm 80", T0) == PDROP_BAD && line("v  80", T0) == PDROP_BAD);
    T(line("t song Some song", T0) == PDROP_NONE && line("t app Discord", T0) == PDROP_NONE &&
      line("t song", T0 + 5000 * MS) == PDROP_NONE && line("t bpm 3", T0) == PDROP_BAD);
    T(line("k keys 87 down", T0) == PDROP_NONE && line("k keys 0x57 up", T0 + 50 * MS) == PDROP_NONE);
    T(line("k keys 32 down", T0) == PDROP_CODE && line("k keys 87 held", T0) == PDROP_BAD &&
      line("k keys down", T0) == PDROP_BAD);
    char lng[700];
    memset(lng, 'a', sizeof lng);
    memcpy(lng, "t song ", 7);
    lng[sizeof lng - 1] = 0;
    T(line(lng, T0) == PDROP_LONG);
    bpm = test_layer_named(g_layers.set, "heart/bpm");
    const Layer *song = test_layer_named(g_layers.set, "heart/song"), *keys = test_layer_named(g_layers.set, "heart/keys");
    T(bpm->count == 2 && bpm->s[1].value == 81.5 && bpm->s[1].t_us == T0 + 150 * MS);
    T(song->count == 2 && !strcmp(song->s[0].text, "Some song") && song->s[0].end_us == 0 && (!song->s[1].text || !song->s[1].text[0]));
    T(keys->count == 2 && keys->s[0].code == 87 && keys->s[0].value == 1 && keys->s[1].value == 0);

    // Spikes on 50-190: a jump of 18% of the range (25.2) over the mean of the samples 3-6 before, held while 9%
    // (12.6) over it. 80 steady, up to 110 and 120, 100 (still 20 over), then 85: one spike, its peak 120.
    {
        Layer v = {};
        v.kind = LAYER_VALUE, v.lo = 50, v.hi = 190;
        f64 vals[] = {80, 80, 80, 80, 80, 80, 104, 110, 120, 100, 85, 80, 80, 80, 80, 80, 80, 80};
        for (i32 i = 0; i < COUNT(vals); i++) {
            LayerSample sm = {};
            sm.t_us = T0 + i * 1000 * MS, sm.value = vals[i];
            layer_insert(&v, sm);
        }
        LayerSpike sp[4];
        f64 lo, hi;
        layer_range(v, &lo, &hi);
        T(lo == 50 && hi == 190);
        T(layer_spikes(v, lo, hi, sp, COUNT(sp)) == 1 && sp[0].a == T0 + 7000 * MS && sp[0].z == T0 + 9000 * MS &&
          sp[0].peak == 120 && sp[0].peak_us == T0 + 8000 * MS);
        v.lo = v.hi = 0; // no range of its own: the samples' 80-120
        layer_range(v, &lo, &hi);
        T(lo == 80 && hi == 120);
        layer_free_samples(&v);
    }

    // Lines as they come down a pipe: split at \n, \r\n taken off, a long one whole in length, the last unended
    HANDLE r, w;
    CreatePipe(&r, &w, 0, 1 << 16);
    char big[1200];
    memset(big, 'b', sizeof big);
    DWORD put;
    WriteFile(w, "v bpm 80\r\nt song x\n\n", 20, &put, 0);
    WriteFile(w, big, sizeof big, &put, 0);
    WriteFile(w, "\nk keys 87 up", 13, &put, 0);
    CloseHandle(w);
    char got[4][40] = {};
    i32 lens[4] = {}, n = 0;
    plugin_read_lines(r, [&](const char *s, i32 len) {
        if (n < 4) snprintf(got[n], sizeof got[n], "%s", s), lens[n] = len;
        n++;
    });
    CloseHandle(r);
    T(n == 4 && !strcmp(got[0], "v bpm 80") && lens[0] == 8 && !strcmp(got[1], "t song x"));
    T(lens[2] == 1200 && !strcmp(got[3], "k keys 87 up"));

    for (i32 k = 0; k < g_layers.set.count; k++) layer_free_samples(&g_layers.set.layers[k]);
    g_layers = {};
    test_remove_dir(dir);
}

// The social copy: whole when it fits, else a preview as long as the budget allows; the edit cut to its first part
TEST(test_social_preview)
{
    const i64 MB = 1024 * 1024;
    T(social_preview_len(60, true, 150 * MB, 1080, 5000) == 0); // a minute fits at well over the floor
    f64 p = social_preview_len(25 * 60, true, 150 * MB, 1080, 5000);
    T(!SOCIAL_PREVIEW || (p > 200 && p < 240 && p == floor(p)));   // about 3.8 minutes at 5 Mbps
    T(!SOCIAL_PREVIEW || social_preview_len(25 * 60, true, 150 * MB, -1, 5000) == p);
    T(social_preview_len(20, true, 150 * MB, -1, 5000) == 0);      // shorter than the preview would be
    T(social_whole_fits(200, true, 150 * MB, 5000) && !social_whole_fits(300, true, 150 * MB, 5000));

    EditRecord e = {};
    e.pieces[0] = {10, 40};
    e.pieces[1] = {100, 200};
    e.piece_count = 2;
    e.fade_out = 1;
    edit_first(&e, 600, 50);
    T(e.piece_count == 2 && e.pieces[0].to == 40 && e.pieces[1].from == 100 && e.pieces[1].to == 120);
    T(pieces_len(e, 600) == 50 && e.fade_out == 0);
    EditRecord w = {};
    edit_first(&w, 600, 90);
    T(w.piece_count == 1 && w.pieces[0].from == 0 && w.pieces[0].to == 90);

    EditRecord a = {};
    a.mode = EDIT_ADVANCED;
    a.items[0] = {0, 0, 30, 0, 0, 0, 1, 0, 0};
    a.items[1] = {30, 50, 100, 0, 2, 0, 2, 0, 0};
    a.items[2] = {90, 200, 210, 0, 0, 0, 3, 0, 0};
    a.item_count = 3;
    a.ikeys[0].item = 2;
    a.ikeys[1].item = 3;
    a.ikey_count = 2;
    edit_first(&a, 600, 60);
    T(a.item_count == 2 && a.items[1].to == 80 && a.items[1].fade_out == 0 && adv_len(a) == 60);
    T(a.ikey_count == 1 && a.ikeys[0].item == 2);

    // a session keeps its tracks in the bucket: a file in a year folder of a Sessions folder
    T(path_is_session(L"D:\\Videos\\Rekodr\\Sessions\\2026\\Overwatch 2026-11-24.mp4"));
    T(path_is_session(L"D:\\Videos\\Rekodr\\sessions\\2026\\a.mp4"));
    T(!path_is_session(L"D:\\Videos\\Rekodr\\Clips\\2026\\Sessions.mp4"));
    T(!path_is_session(L"D:\\Videos\\Rekodr\\Sessions\\a.mp4") && !path_is_session(L"D:\\Sessions\\20x6\\a.mp4"));
    T(!path_is_session(L"D:\\Videos\\Rekodr\\Clips\\2026\\a.mp4") && !path_is_session(L"a.mp4"));
}

// Open with's finding: exe names with a *, version numbers, the newest version folder and its exe, an uninstaller
// never.
TEST(test_open_with_find)
{
    T(name_fits(L"vegas220.exe", L"vegas*.exe") && name_fits(L"VEGAS.EXE", L"vegas*.exe") && !name_fits(L"vegas.dll", L"vegas*.exe"));
    T(name_fits(L"Cut.exe", L"cut.exe") && !name_fits(L"cut2.exe", L"cut.exe"));
    T(name_version(L"VEGAS Pro 22.0") == 22000 && name_version(L"VEGAS Pro 9.0") == 9000 && name_version(L"vegas220.exe") == 220000);
    T(name_version(L"CapCut") == 0);
    // CapCut, which ignores a file argument, is started without one, wherever it is; the others get the file
    T(editor_bare(L"C:\\Users\\a\\AppData\\Local\\CapCut\\Apps\\9.9.0\\CapCut.exe") && editor_bare(L"D:\\capcut.exe"));
    T(!editor_bare(L"C:\\Program Files\\Cut\\cut.exe") && !editor_bare(L"vegas220.exe"));
    wchar_t tmp[MAX_PATH], root[MAX_PATH], d[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    swprintf(root, MAX_PATH, L"%srekodr open with %u", tmp, GetCurrentProcessId());
    CreateDirectoryW(root, 0);
    const wchar_t *dirs[] = {L"VEGAS Pro 9.0", L"VEGAS Pro 22.0", L"VEGAS Pro 21.0"};
    for (const wchar_t *v : dirs) {
        swprintf(d, MAX_PATH, L"%s\\%s", root, v);
        CreateDirectoryW(d, 0);
        const wchar_t *files[] = {L"vegas.exe", L"vegas_unins.exe"};
        for (const wchar_t *fn : files) {
            wchar_t f[MAX_PATH];
            swprintf(f, MAX_PATH, L"%s\\%s", d, fn);
            FILE *h = _wfopen(f, L"wb");
            if (h) fclose(h);
        }
    }
    wchar_t pat[MAX_PATH];
    swprintf(pat, MAX_PATH, L"%s\\VEGAS Pro *", root);
    EditorKind k = {"VEGAS Pro", L"VEGAS Pro", L"vegas*.exe", pat};
    Path exe = {};
    T(editor_in_dir(k, &exe) && wcsstr(exe.s, L"VEGAS Pro 22.0\\vegas.exe"));
    swprintf(d, MAX_PATH, L"%s\\VEGAS Pro 9.0", root);
    T(exe_in(d, L"vegas*.exe", &exe) && !wcsstr(exe.s, L"unins"));
    T(!exe_in(d, L"cut.exe", &exe));
    for (const wchar_t *v : dirs) {
        const wchar_t *files[] = {L"vegas.exe", L"vegas_unins.exe"};
        for (const wchar_t *fn : files) {
            wchar_t f[MAX_PATH];
            swprintf(f, MAX_PATH, L"%s\\%s\\%s", root, v, fn);
            DeleteFileW(f);
        }
        swprintf(d, MAX_PATH, L"%s\\%s", root, v);
        RemoveDirectoryW(d);
    }
    RemoveDirectoryW(root);
}

// The keys a curve goes to the XML as: each end, each key between, a hold's key one frame before the next, and
// whether the move from each is eased
TEST(test_xml_keys)
{
    static const VolKey k[] = {{2, 1, EASE_SMOOTH}, {4, 2, EASE_HOLD}, {6, 1, EASE_LINEAR}, {8, 0, EASE_LINEAR}};
    XmlKeySrc s = {&k[0].t, &k[0].ease, 4, (i32)sizeof k[0]};
    XmlKey out[16];
    i32 n = xml_keys(&s, 1, 1, 7, 10, out, 16);
    T(n == 6);
    T(out[0].t == 1 && !out[0].curve);                      // before the first key: nothing moves
    T(out[1].t == 2 && out[1].curve);                       // smooth into the hold's key
    T(out[2].t == 4 && !out[2].curve);                      // the hold
    T(fabs(out[3].t - 5.9) < 1e-9 && !out[3].curve);        // the hold's last frame, then the jump
    T(out[4].t == 6 && !out[4].curve);                      // the key after the hold, straight on to 8 s
    T(out[5].t == 7 && !out[5].curve);                      // the end
    n = xml_keys(&s, 1, 2.5, 3.5, 10, out, 16);             // inside one eased move: its two ends only
    T(n == 2 && out[0].curve);
    XmlKeySrc none = {&k[0].t, &k[0].ease, 0, (i32)sizeof k[0]};
    T(xml_keys(&none, 1, 0, 3, 10, out, 16) == 2);
}

// Deletes an export's XML and the OTIO beside it
static void drop_exports(const Path &xml)
{
    DeleteFileW(xml.s);
    Path p = xml;
    wcscpy_s(wcsrchr(p.s, L'.'), 8, L".otio");
    DeleteFileW(p.s);
}

TEST(test_edit_xml)
{
    Editor &ed = g_app.editor;
    static const Editor blank = {};
    ed = blank;
    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    swprintf(ed.path.s, MAX_PATH, L"%srekodr test %u & co.mp4", dir, GetCurrentProcessId());
    str_set(ed.item.name, "rekodr test & co");
    MediaInfo &m = ed.item.info;
    m.duration = 10;
    m.width = 1920;
    m.height = 1080;
    m.fps = 59.94;
    m.track_count = 3;
    str_set(m.tracks[0], "Mix");
    str_set(m.tracks[1], "Mic");
    str_set(m.tracks[2], "Overwatch");
    str_set(m.kinds, "xmg");
    m.channels[0] = 2;
    m.channels[1] = 1;
    m.channels[2] = 2;
    EditRecord &e = ed.edit;
    e.pieces[0] = {1, 9};
    e.piece_count = 1;
    e.keys[0] = {2.0, 1.0, 0.5, 0.5, EASE_LINEAR};
    e.keys[1] = {4.0, 2.0, 0.25, 0.75, EASE_SMOOTH};
    e.key_count = 2;
    e.muted[1] = true;
    e.vol[2][0] = {3.0, 0.5f, EASE_LINEAR};
    e.vol_count[2] = 1;

    Path xml = {};
    T(ed_export_xml(&xml));
    FILE *f = _wfopen(xml.s, L"rb");
    static char text[1 << 20];
    size_t n = f ? fread(text, 1, sizeof text - 1, f) : 0;
    if (f) fclose(f);
    text[n] = 0;
    drop_exports(xml);
    T(n > 0 && wcsstr(xml.s, L".xml"));
    T(xml_balanced(text));
    T(strstr(text, "<name>rekodr test &amp; co</name>"));
    T(strstr(text, "<timebase>60</timebase><ntsc>TRUE</ntsc>"));       // 59.94 is NTSC 60
    T(strstr(text, "<duration>479</duration><in>0</in><out>479</out>")); // 8 s at 59.94 fps, In and Out round it
    T(strstr(text, "<in>60</in><out>539</out>"));
    T(strstr(text, "<string>00:00:00:00</string><frame>0</frame><displayformat>NDF</displayformat></timecode>"));
    T(strstr(text, "%20%26%20co.mp4</pathurl>"));                     // the space and & escaped in the URL
    {
        const char *u = strstr(text, "<pathurl>file://localhost/");    // file://localhost/C:/... with forward slashes
        T(u && isalpha((u8)u[26]) && u[27] == ':' && u[28] == '/');
        const char *end = u ? strstr(u, "</pathurl>") : 0;
        T(end && !memchr(u, '\\', end - u) && !memchr(u, ' ', end - u));
    }
    T(strstr(text, "<numOutputChannels>2</numOutputChannels>") && strstr(text, "<numchannels>2</numchannels>"));
    T(strstr(text, "<width>1920</width><height>1080</height>"));
    T(strstr(text, "<effectid>basic</effectid>") && strstr(text, "<value>200.00</value>")); // the zoom, in percent
    {
        // One key per Rekodr key and one at each end of the piece (1, 2, 4 and 9 s), never sampled: the move from
        // the key at 2 s into the smooth one at 4 s is eased (FCPCurve), the rest straight
        const char *scale = strstr(text, "<parameterid>scale</parameterid>");
        const char *scale_end = scale ? strstr(scale, "</parameter>") : 0;
        i32 keys = 0, curves = 0;
        for (const char *p = scale; p && p < scale_end && (p = strstr(p, "<keyframe>")) && p < scale_end; p++) keys++;
        for (const char *p = scale; p && p < scale_end && (p = strstr(p, "FCPCurve")) && p < scale_end; p++) curves++;
        T(keys == 4 && curves == 1);
        T(strstr(text, "<when>120</when><value>100.00</value><interpolation><name>FCPCurve</name></interpolation>"));
        T(strstr(text, "<when>240</when><value>200.00</value><interpolation><name>FCPLinear</name></interpolation>"));
    }
    i32 tracks = 0, disabled = 0;
    for (const char *p = text; (p = strstr(p, "<sourcetrack>")); p++) tracks++;
    for (const char *p = text; (p = strstr(p, "<enabled>FALSE</enabled>")); p++) disabled++;
    i32 want[MEDIA_MAX_TRACKS];
    T(tracks == 2 && ed_tracks(m, want, MEDIA_MAX_TRACKS) == 2);      // Mic and the game; the Mix left out
    T(disabled == 1);                                                  // the muted Mic
    // Each clip's sourcetrack is its stream in the file: Mix 1, Mic 2, the game 3 as one two-channel clip
    T(strstr(text, "<track premiereTrackType=\"Mono\">") && strstr(text, "<track premiereTrackType=\"Stereo\">"));
    T(strstr(text, "<trackindex>2</trackindex></sourcetrack>") &&
      strstr(text, "<trackindex>3</trackindex></sourcetrack>"));
    T(!strstr(text, "<trackindex>1</trackindex></sourcetrack>") &&
      !strstr(text, "<trackindex>4</trackindex></sourcetrack>"));
    T(strstr(text, "premiereChannelType=\"mono\"") && strstr(text, "premiereChannelType=\"stereo\""));
    T(strstr(text, "<linkclipref>clipitem-3</linkclipref>") && !strstr(text, "clipitem-4")); // the piece's clips linked
    T(strstr(text, "<channelcount>1</channelcount><layout>mono</layout>") &&
      strstr(text, "<channelcount>2</channelcount><layout>stereo</layout>"));
    // Each sound clip is named as its row and labelled as its kind
    T(strstr(text, "<name>Mic</name>") && strstr(text, "<name>Overwatch</name>") &&
      strstr(text, "<label2>Rose</label2>") && strstr(text, "<label2>Forest</label2>"));

    // Two pieces, the second first: each a clipitem one after the other on every track.
    e.pieces[0] = {6, 8};
    e.pieces[1] = {1, 3};
    e.piece_count = 2;
    T(ed_export_xml(&xml));
    f = _wfopen(xml.s, L"rb");
    n = f ? fread(text, 1, sizeof text - 1, f) : 0;
    if (f) fclose(f);
    text[n] = 0;
    drop_exports(xml);
    T(xml_balanced(text));
    T(strstr(text, "<duration>240</duration>"));                      // 4 s at 60 fps
    T(strstr(text, "<start>0</start><end>120</end><in>360</in><out>480</out>"));
    T(strstr(text, "<start>120</start><end>240</end><in>60</in><out>180</out>"));
    i32 items = 0;
    for (const char *p = text; (p = strstr(p, "<clipitem ")); p++) items++;
    T(items == 6);                                                     // video, Mic, the game; twice
    T(strstr(text, "<clipindex>2</clipindex>"));

    // A crossfade into the second piece and a fade in: transitionitems on every track (video, Mic, the game's two)
    e.pieces[1].trans = TRANS_CROSS;
    e.pieces[1].trans_len = 1;
    e.fade_in = 0.5f;
    T(ed_export_xml(&xml));
    f = _wfopen(xml.s, L"rb");
    n = f ? fread(text, 1, sizeof text - 1, f) : 0;
    if (f) fclose(f);
    text[n] = 0;
    drop_exports(xml);
    T(xml_balanced(text));
    T(strstr(text, "<start>90</start><end>150</end><alignment>center</alignment>"));
    T(strstr(text, "<start>0</start><end>30</end><alignment>start-black</alignment>"));
    i32 trans = 0;
    for (const char *p = text; (p = strstr(p, "<transitionitem>")); p++) trans++;
    T(trans == 6);

    // The same as an Advanced edit with the Mic's second item moved 5 s later: each item a clip where it was put, the
    // sequence as long as the last one's end, a clip per item
    edit_to_advanced(&e, m);
    i32 idx[EDIT_MAX_ITEMS], nv = track_items(e, 0, idx), nm = track_items(e, 2, idx), ng = track_items(e, 3, idx);
    track_items(e, 2, idx);
    EditItem &mic = e.items[idx[nm - 1]];
    mic.start += 5;
    T(ed_export_xml(&xml));
    f = _wfopen(xml.s, L"rb");
    n = f ? fread(text, 1, sizeof text - 1, f) : 0;
    if (f) fclose(f);
    text[n] = 0;
    drop_exports(xml);
    T(xml_balanced(text) && nv == 2 && nm == 2 && ng == 2 && !strstr(text, "<in>0</in><out>")); // no In and Out
    char want_s[96];
    f64 rate = 60000.0 / 1001;
    i64 ms = (i64)(mic.start * rate + 0.5), mi = (i64)(mic.from * rate + 0.5), mo = (i64)(mic.to * rate + 0.5);
    snprintf(want_s, sizeof want_s, "<start>%lld</start><end>%lld</end><in>%lld</in><out>%lld</out>", ms, ms + mo - mi, mi, mo);
    T(strstr(text, want_s));
    snprintf(want_s, sizeof want_s, "<duration>%lld</duration>", ms + mo - mi);
    T(strstr(text, want_s));
    items = 0;
    for (const char *p = text; (p = strstr(p, "<clipitem ")); p++) items++;
    T(items == nv + nm + ng);
    T(strstr(text, "<effectid>basic</effectid>") && strstr(text, "<value>200.00</value>")); // the item's zoom keys

    // A file at 60 fps is plain 60
    m.fps = 60;
    T(ed_export_xml(&xml));
    f = _wfopen(xml.s, L"rb");
    n = f ? fread(text, 1, sizeof text - 1, f) : 0;
    if (f) fclose(f);
    text[n] = 0;
    drop_exports(xml);
    T(xml_balanced(text) && strstr(text, "<timebase>60</timebase><ntsc>FALSE</ntsc>") && !strstr(text, "<ntsc>TRUE"));
    ed = blank;

    // Premiere Pro is never looked for: Rekodr can't open a file in it, only write the XML it imports
    for (i32 k = 0; k < EDITOR_KINDS; k++) T(strcmp(EDITOR_KIND[k].name, "Premiere Pro"));
}

// The export's markers, links, keys and OTIO, on an Advanced edit of a clip with a mono Mic and a stereo game:
// the layers file's markers (each colour) and Spans stretch (ranged) on the sequence, the picture and the sound of
// one link linked, eased keys with handles; the OTIO with the same tracks, clips and coloured markers
// A ranged marker's end on the sequence (xs_seq_end), on two pieces at 60 fps, 0-10 s and 20-30 s of the video one
// after the other: inside a piece it ends where it is; on the first piece's cut, or in the stretch cut out after it,
// it ends at that cut; past the last piece at the sequence's end. And a control character in a name, which XML
// doesn't allow, goes in as a space
TEST(test_export_marker_ends)
{
    static ExportSeq s;
    s = {};
    s.rate = 60, s.nc[0] = 2;
    s.clips[0][0] = {0, 600, 0, 600, 0, 0, 0, 0, 10, 0};
    s.clips[0][1] = {600, 1200, 1200, 1800, 0, 0, 0, 20, 30, 1};
    s.seq_len = 1200;
    T(xs_seq_end(s, 8, 120) == 480);   // 2-8 s, all in the first piece
    T(xs_seq_end(s, 10, 120) == 600);  // ends on the cut
    T(xs_seq_end(s, 15, 120) == 600);  // ends in the stretch cut out
    T(xs_seq_end(s, 25, 120) == 900);  // runs on into the second piece
    T(xs_seq_end(s, 35, 120) == 1200); // past the end
    T(xs_seq_end(s, 15, 700) == 700);  // never before its start
    wchar_t tmp[MAX_PATH], name[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    swprintf(name, MAX_PATH, L"%srekodr test xml text %u.txt", tmp, GetCurrentProcessId());
    FILE *f = _wfopen(name, L"w+b");
    T(f);
    if (f) {
        xml_text(f, "a\x01" "b\tc<d");
        char got[32] = {};
        rewind(f);
        fread(got, 1, sizeof got - 1, f);
        fclose(f);
        T(!strcmp(got, "a b\tc&lt;d"));
    }
    DeleteFileW(name);
}

TEST(test_export_marks)
{
    Editor &ed = g_app.editor;
    static const Editor blank = {};
    ed = blank;
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    Path save_dir = {}, keep_save = g_app.config.save_dir;
    swprintf(save_dir.s, MAX_PATH, L"%srekodr test export %u", tmp, GetCurrentProcessId());
    g_app.config.save_dir = save_dir;
    swprintf(ed.path.s, MAX_PATH, L"%s\\Clips\\2026\\Raid.mp4", save_dir.s);
    str_set(ed.item.name, "Raid");
    MediaInfo &m = ed.item.info;
    m.duration = 40, m.width = 1920, m.height = 1080, m.fps = 60, m.track_count = 3;
    str_set(m.tracks[0], "Mix"), str_set(m.tracks[1], "Mic"), str_set(m.tracks[2], "Escape from Tarkov");
    str_set(m.kinds, "xmg");
    m.channels[0] = 6, m.channels[1] = 1, m.channels[2] = 2; // a 5.1 Mix
    EditRecord &e = ed.edit;
    e.mode = EDIT_ADVANCED;
    e.items[0] = {0, 4, 34, 0, 0, 0, 1, 1, 0};
    e.items[1] = {0, 4, 34, 0, 0, 0, 2, 1, 2};
    e.items[2] = {0, 4, 34, 0, 0, 0, 3, 1, 3};
    e.item_count = 3;
    e.ikeys[0] = {8, 1, 0.5, 0.5, 1, IKEY_ZOOM, EASE_SMOOTH};
    e.ikeys[1] = {14, 2, 0.3, 0.4, 1, IKEY_ZOOM, EASE_SMOOTH};
    e.ikeys[2] = {6, 1, 0, 0, 3, IKEY_VOLUME, EASE_LINEAR};
    e.ikeys[3] = {12, 0.3, 0, 0, 3, IKEY_VOLUME, EASE_OUT};
    e.ikeys[4] = {20, 1, 0, 0, 3, IKEY_VOLUME, EASE_LINEAR};
    e.ikey_count = 5;
    const i64 T0 = 1797466200000000, S = 1000000;
    Path layers = layers_video_path(save_dir, ed.path);
    Path clips = {};
    swprintf(clips.s, MAX_PATH, L"%s\\Clips\\2026", save_dir.s);
    SHCreateDirectoryExW(0, save_data_dir(save_dir).s, 0);
    SHCreateDirectoryExW(0, clips.s, 0);
    FILE *f = _wfopen(layers.s, L"wb");
    T(f);
    if (f) {
        fprintf(f, "piece = %lld %lld 0\nlayer = spans | eft/raid | Raid |  | 0 | 0\ns = %lld %lld Raid: Customs\n"
                   "mark = %lld 1 Shot\nmark = %lld 4 Kill\n", T0, T0 + 40 * S, T0 + 6 * S, T0 + 30 * S, T0 + 9 * S,
                T0 + 16 * S);
        fclose(f);
    }
    ClipMark marks[8];
    i32 nm = clip_marks(ed.path, marks, 8);
    T(nm == 3 && marks[0].len == 24 && !strcmp(marks[0].name, "Raid: Customs") && marks[1].colour == 1 &&
      marks[2].colour == 4 && marks[2].at == 16);

    Path xml = {}, otio = {};
    T(ed_export_xml(&xml) && ed_export_otio(&otio));
    static char text[1 << 20];
    auto slurp = [&](const Path &p) {
        FILE *r = _wfopen(p.s, L"rb");
        size_t n = r ? fread(text, 1, sizeof text - 1, r) : 0;
        if (r) fclose(r);
        text[n] = 0;
        return n;
    };
    // The XML: markers on the sequence (the clip starts 4 s in), the ranged one with its out, colours as RGB
    T(slurp(xml) && xml_balanced(text));
    T(strstr(text, "<marker><name>Raid: Customs</name><comment></comment><in>120</in><out>1560</out></marker>"));
    T(strstr(text, "<name>Shot</name><comment></comment><in>300</in><out>-1</out><color><red>240</red><green>67</green>"
                   "<blue>79</blue><alpha>255</alpha></color>"));
    T(strstr(text, "<in>720</in><out>-1</out><color><red>63</red>"));
    // The three items linked; the eased zoom has handles, the volume straight from 6 s then eased from 12 s
    T(strstr(text, "<linkclipref>clipitem-1</linkclipref><mediatype>video</mediatype>") &&
      strstr(text, "<linkclipref>clipitem-3</linkclipref><mediatype>audio</mediatype><trackindex>2</trackindex>"));
    T(strstr(text, "<when>480</when><value>100.00</value><interpolation><name>FCPCurve</name></interpolation>"
                   "<outbez><horiz>120.000</horiz><vert>0</vert></outbez>"));
    T(strstr(text, "<when>360</when><value>1.0000</value><interpolation><name>FCPLinear</name></interpolation>"));
    T(strstr(text, "<when>720</when><value>0.3000</value><interpolation><name>FCPCurve</name></interpolation>"));
    T(strstr(text, "<name>Escape from Tarkov</name>") && strstr(text, "<label2>Forest</label2>"));
    // The file's streams with their own channel counts: the 5.1 Mix with six
    T(strstr(text, "<channelcount>6</channelcount></audio><audio>") &&
      strstr(text, "<channelcount>1</channelcount><layout>mono</layout>"));
    // The OTIO beside it: braces and brackets balanced, the picture then Mic and the game as tracks, each clip 4-34 s
    // of the whole file by a plain file:/// URL, the markers with their colours and the Spans one with its length
    T(slurp(otio) && strstr(text, "\"OTIO_SCHEMA\": \"Timeline.1\", \"name\": \"Raid\""));
    i32 depth = 0, low = 0;
    for (const char *p = text; *p; p++) {
        if (*p == '"')
            for (p++; *p && *p != '"'; p++) p += *p == '\\' && p[1];
        else depth += (*p == '{' || *p == '[') - (*p == '}' || *p == ']'), low = ImMin(low, depth);
    }
    T(depth == 0 && low == 0);
    const char *vid = strstr(text, "\"name\": \"Video\", \"kind\": \"Video\"");
    const char *mic = strstr(text, "\"name\": \"Mic\", \"kind\": \"Audio\"");
    const char *game = strstr(text, "\"name\": \"Escape from Tarkov\", \"kind\": \"Audio\"");
    T(vid && mic && game && vid < mic && mic < game && !strstr(text, "\"name\": \"Mix\""));
    T(strstr(text, "\"name\": \"Raid.mp4\""));
    T(strstr(text, "\"source_range\": {\"OTIO_SCHEMA\": \"TimeRange.1\", \"start_time\": {\"OTIO_SCHEMA\": "
                   "\"RationalTime.1\", \"rate\": 60.000000, \"value\": 240}, \"duration\": {\"OTIO_SCHEMA\": "
                   "\"RationalTime.1\", \"rate\": 60.000000, \"value\": 1800}}"));
    char want[MAX_PATH * 3 + 32], p8[MAX_PATH * 3];
    wide_to_utf8(ed.path.s, p8, sizeof p8);
    for (char *p = p8; *p; p++)
        if (*p == '\\') *p = '/';
    snprintf(want, sizeof want, "\"target_url\": \"file:///%s\"", p8);
    T(strstr(text, want) && !strstr(text, "%20"));
    T(strstr(text, "\"name\": \"Raid: Customs\", \"metadata\": {}, \"comment\": \"\", \"color\": \"WHITE\""));
    T(strstr(text, "\"name\": \"Shot\", \"metadata\": {}, \"comment\": \"\", \"color\": \"RED\""));
    T(strstr(text, "\"name\": \"Kill\", \"metadata\": {}, \"comment\": \"\", \"color\": \"GREEN\", "
                   "\"marked_range\": {\"OTIO_SCHEMA\": \"TimeRange.1\", \"start_time\": {\"OTIO_SCHEMA\": "
                   "\"RationalTime.1\", \"rate\": 60.000000, \"value\": 720}, \"duration\": {\"OTIO_SCHEMA\": "
                   "\"RationalTime.1\", \"rate\": 60.000000, \"value\": 0}}"));
    T(strstr(text, "\"value\": 120}, \"duration\": {\"OTIO_SCHEMA\": \"RationalTime.1\", \"rate\": 60.000000, "
                   "\"value\": 1440}}"));
    drop_exports(xml);
    DeleteFileW(layers.s);
    RemoveDirectoryW(save_data_dir(save_dir).s);
    RemoveDirectoryW(clips.s);
    *wcsrchr(clips.s, L'\\') = 0;
    RemoveDirectoryW(clips.s);
    RemoveDirectoryW(save_dir.s);
    g_app.config.save_dir = keep_save;
    ed = blank;
}

// The settings search: every word somewhere in a row's texts, in any case
// The Space bar in Options: each link a block as wide as its bytes, the bucket's other files last. A right-click
// picks the link under the mouse for the Delete link confirm, kept while the bar is read again; its delete queues the
// bucket's delete task for that key (never run here: the worker is held off). The Share menu's link length is kept as
// the default for the next.
TEST(test_space_bar)
{
    static OptSpace keep_space;
    keep_space = g_space;
    OptSpace &v = g_space;
    memset(&v, 0, sizeof v); // 4 MB: never a temporary on the stack
    v.n = 3;
    v.s[0].bytes = 100;
    str_set(v.s[0].key, "rekodr/aaaa/clip.mp4");
    v.s[1].bytes = 0; // no block
    v.s[2].bytes = 300;
    str_set(v.s[2].key, "rekodr/cccc/clip.mp4");
    v.other = 100;
    // 500 bytes over 500 px from x 10
    T(opt_space_hit(v, 10, 500, 500, 9) == -1 && opt_space_hit(v, 10, 500, 500, 10) == 0);
    T(opt_space_hit(v, 10, 500, 500, 109.5f) == 0 && opt_space_hit(v, 10, 500, 500, 110) == 2);
    T(opt_space_hit(v, 10, 500, 500, 409.5f) == 2 && opt_space_hit(v, 10, 500, 500, 410) == -2);
    T(opt_space_hit(v, 10, 500, 500, 510) == -1);
    // Scaled to what's held when that's over the space: the blocks narrow, the end is empty
    T(opt_space_hit(v, 10, 500, 1000, 59) == 0 && opt_space_hit(v, 10, 500, 1000, 70) == 2);
    T(opt_space_hit(v, 10, 500, 1000, 300) == -1);
    // The right-click's pick outlives the bar being read again
    opt_space_pick(2);
    T(!strcmp(g_space_menu.key, "rekodr/cccc/clip.mp4") && g_space_menu.bytes == 300);
    v.s[2] = {};
    T(!strcmp(g_space_menu.key, "rekodr/cccc/clip.mp4"));
    // Its delete: one R2_T_DELETE task for that key, queued, not run
    T(!g_r2.thread);
    if (!g_r2.thread) {
        i32 keep_tasks = g_r2.task_count;
        g_r2.thread = (HANDLE)(intptr_t)-2; // the worker counts as started, so none starts
        r2_delete(g_space_menu.key);
        T(g_r2.task_count == keep_tasks + 1);
        const R2Task &q = g_r2.tasks[g_r2.task_count - 1];
        T(q.kind == R2_T_DELETE && !strcmp(q.key, "rekodr/cccc/clip.mp4"));
        g_r2.task_count = keep_tasks;
        g_r2.thread = 0;
    }
    g_space = keep_space;
    g_space_menu = {};

    // The Share menu's length: for the next share, and the default after it
    Paths keep_paths = g_app.paths;
    i32 keep_hours = g_app.config.share_link_hours;
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-hours-%lu", temp, GetCurrentProcessId());
    g_app.paths.settings = path_join(g_app.paths.config_dir, L"settings.txt");
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    g_app.config.share_link_hours = 0;
    share_pick_link_hours(72);
    T(g_share_link_hours == 72 && g_app.config.share_link_hours == 72);
    static Config read;
    read = {};
    config_defaults(&read, g_app.paths);
    T(config_load(&read, g_app.paths) && read.share_link_hours == 72);
    g_share_link_hours = -1;
    DeleteFileW(path_join(g_app.paths.config_dir, L"settings.txt").s);
    RemoveDirectoryW(g_app.paths.config_dir.s);
    T(GetFileAttributesW(g_app.paths.config_dir.s) == INVALID_FILE_ATTRIBUTES);
    g_app.paths = keep_paths;
    g_app.config.share_link_hours = keep_hours;
}

TEST(test_settings_search)
{
    const char *row[] = {"Bitrate", "How much video a second", 0, "VIDEO"};
    T(opt_search_match("bit", row, 4));
    T(opt_search_match("BITRATE", row, 4));
    T(opt_search_match("video bit", row, 4));
    T(opt_search_match("  second  ", row, 4));
    T(!opt_search_match("bit audio", row, 4));
    T(!opt_search_match("", row, 4));
    T(!opt_search_match("   ", row, 4));
    const char *hotkey[] = {0, 0, "Recording on / off", 0};
    T(opt_search_match("recording", hotkey, 4));
    T(!opt_search_match("save", hotkey, 4));
}

// Only the setup's file name installs: an installed or updated copy is rekodr.exe and starts as the program
// Each start of the installed exe sets Start with Windows from the setting, also with the setup done (a reinstall
// over settings an uninstall kept); it's on in new settings. A package's is turned on at the first-run setup only,
// and a copy that isn't installed is left as it is.
TEST(test_startup_at_start)
{
    bool was = g_startup_test_on;
    static Config c;
    static Paths paths;
    c = Config{};
    config_defaults(&c, paths);
    T(c.start_with_windows);
    c.setup_done = true;
    g_startup_test_on = false;
    startup_at_start(c, true, false);
    T(g_startup_test_on);
    c.start_with_windows = false;
    startup_at_start(c, true, false);
    T(!g_startup_test_on);
    c.start_with_windows = true;
    startup_at_start(c, false, false);
    T(!g_startup_test_on);
    startup_at_start(c, false, true); // a package with its setup done: Windows' to say
    T(!g_startup_test_on);
    c.setup_done = false;
    startup_at_start(c, false, true);
    T(g_startup_test_on);
    g_startup_test_on = was;
}

// The Timeline's themes: each sets its four colours and is known by them again; the defaults are Softened's, one
// colour of the player's own is no theme, and the other colours stay. Within a theme the categories read apart: a
// hue 20 degrees from the others' (both with colour), or a lightness 0.12 apart.
TEST(test_row_themes)
{
    static Config c;
    config_defaults(&c, g_app.paths);
    i32 d = row_theme_of(c);
    T(d >= 0 && !strcmp(ROW_THEMES[d].name, "Softened"));
    for (i32 t = 0; t < ROW_THEME_COUNT; t++) {
        row_theme_set(&c, t);
        T(row_theme_of(c) == t);
        T(c.row_colour[ROW_VIDEO] == row_default(ROW_VIDEO) && c.row_colour[ROW_DATA] == row_default(ROW_DATA));
        for (i32 u = 0; u < t; u++) T(strcmp(ROW_THEMES[t].name, ROW_THEMES[u].name));
    }
    T(ROW_THEME_COUNT == 4);
    c.row_colour[ROW_GAME] ^= 1;
    T(row_theme_of(c) == -1);
    for (i32 t = 0; t < ROW_THEME_COUNT; t++) {
        const RowTheme &th = ROW_THEMES[t];
        f64 lch[ROW_CATEGORY_COUNT][3];
        for (i32 i = 0; i < ROW_CATEGORY_COUNT; i++) {
            f64 l[3];
            rgb_oklab(th.cat[i], l);
            lch[i][0] = l[0], lch[i][1] = sqrt(l[1] * l[1] + l[2] * l[2]), lch[i][2] = rgb_hue(th.cat[i]);
        }
        for (i32 i = 0; i < ROW_CATEGORY_COUNT; i++)
            for (i32 j = i + 1; j < ROW_CATEGORY_COUNT; j++) {
                f64 dl = fabs(lch[i][0] - lch[j][0]), dh = fabs(lch[i][2] - lch[j][2]);
                if (dh > 180) dh = 360 - dh;
                bool apart = (lch[i][1] >= 0.05 && lch[j][1] >= 0.05 && dh >= 20) || dl >= 0.12;
                if (!apart) {
                    T(!"two colours of a theme too alike");
                    printf("  %s: categories %d and %d\n", th.name, i, j);
                }
            }
    }
}

// An icon's own colour (icon_tint_of): an orange icon is orange; a grey one, or a fleck of colour on white, has too
// little chroma (a grey bar); transparent pixels and a dark outline don't count, so orange in a dark outline is as
// orange as without it. Bars: every hue at the one OKLab lightness of the Game row and Front window bars, the hue
// kept, the chroma held in its range (a bright blurple still well coloured), and an icon of too little chroma a
// neutral grey at the same lightness.
TEST(test_icon_tint)
{
    enum { N = 16 * 16 };
    static u32 px[N];
    f32 t[3];
    auto hue = [&]() { f64 h = atan2(t[1], t[0]) * 180 / 3.14159265358979; return h < 0 ? h + 360 : h; };
    for (i32 i = 0; i < N; i++) px[i] = 0xffff6a1au;
    T(icon_tint_of(px, 16, 16, t) && fabs(hue() - rgb_hue(0xff6a1a)) < 3);
    f32 plain = t[2];
    for (i32 i = 0; i < N; i++) px[i] = i < 80 ? 0xffff6a1au : 0xff2a1a10u; // orange in a big dark-brown outline
    T(icon_tint_of(px, 16, 16, t) && fabs(hue() - rgb_hue(0xff6a1a)) < 3 && fabs(t[2] - plain) < 0.001f);
    for (i32 i = 0; i < N; i++) px[i] = 0xff808080u;
    T(icon_tint_of(px, 16, 16, t) && t[2] < TL_APP_GREY_BELOW);
    for (i32 i = 0; i < N; i++) px[i] = i < 10 ? 0xff2060ffu : 0xffffffffu; // a fleck of blue on white
    T(icon_tint_of(px, 16, 16, t) && t[2] < TL_APP_GREY_BELOW);
    for (i32 i = 0; i < N; i++) px[i] = i < 64 ? 0xff2060ffu : 0x00ff0000u; // blue, the rest see-through red
    T(icon_tint_of(px, 16, 16, t) && fabs(hue() - rgb_hue(0x2060ff)) < 3);
    for (i32 i = 0; i < N; i++) px[i] = 0xff101010u; // all dark: nothing counts
    T(!icon_tint_of(px, 16, 16, t));
    const u32 icons[] = {0xff8800, 0xffcc00, 0x2060ff, 0x5865f2, 0x20c040, 0xe02060, 0xa0a0a0};
    for (u32 c : icons) {
        f64 lab[3];
        rgb_oklab(c, lab);
        f64 ch = sqrt(lab[1] * lab[1] + lab[2] * lab[2]);
        f32 tint[3] = {(f32)(lab[1] / ch), (f32)(lab[2] / ch), (f32)ch};
        u32 bar = tl_app_tint_rgb(tint);
        f64 b[3];
        rgb_oklab(bar, b);
        f64 bc = sqrt(b[1] * b[1] + b[2] * b[2]), dh = fabs(rgb_hue(bar) - rgb_hue(c));
        if (dh > 180) dh = 360 - dh;
        T(fabs(b[0] - TL_APP_L) < 0.01 && bc <= TL_APP_CHROMA_MAX + 0.005);
        if (ch < TL_APP_GREY_BELOW) T(bc < 0.005);
        else T(dh < 4 && bc >= TL_APP_CHROMA_MIN - 0.005);
        if (c == 0x5865f2) T(bc >= 0.12); // reads as blurple, not a dark violet
    }
    f32 dull[3] = {1, 0, 0.02f};
    u32 g1 = tl_app_tint_rgb(dull), g2 = tl_app_tint_rgb(0);
    T(g1 == g2 && (g1 >> 16 & 255) == (g1 & 255) && (g1 >> 8 & 255) == (g1 & 255));
}

// Two connections in this process, joined by a queue standing in for the signalling: the offer, the answer and the
// candidates go across, the channel opens, and 4 MiB in 64 KiB messages arrive whole, in order, with backpressure.
// Host candidates only: nothing leaves this PC.
struct TestP2pSignal { P2pPeer *to; char type[16]; char *text; char mid[16]; };
struct TestP2p {
    SRWLOCK        lock;
    TestP2pSignal  q[256];
    i32            n;
    P2pPeer       *a, *b;
    volatile LONG  open_a, open_b, closed;
    volatile LONG  drained;
    i64            got;
    u64            hash;
    bool           in_order;
};
static void test_p2p_push(TestP2p *t, P2pPeer *from, const char *type, const char *text, const char *mid)
{
    AcquireSRWLockExclusive(&t->lock);
    if (t->n < COUNT(t->q)) {
        TestP2pSignal &s = t->q[t->n++];
        s.to = from == t->b ? t->a : t->b; // a can speak before p2p_new has returned it: b is made first
        str_set(s.type, type);
        s.text = _strdup(text);
        str_set(s.mid, mid ? mid : "");
    }
    ReleaseSRWLockExclusive(&t->lock);
}

TEST(test_p2p_loopback)
{
    static TestP2p t;
    t = {};
    InitializeSRWLock(&t.lock);
    t.in_order = true;
    t.hash = 1469598103934665603ull;
    P2pHooks h = {};
    h.ctx = &t;
    h.description = [](void *c, P2pPeer *p, const char *type, const char *sdp) {
        test_p2p_push((TestP2p *)c, p, type, sdp, 0);
    };
    h.candidate = [](void *c, P2pPeer *p, const char *cand, const char *mid) {
        test_p2p_push((TestP2p *)c, p, "candidate", cand, mid);
    };
    h.open = [](void *c, P2pPeer *p) {
        TestP2p *x = (TestP2p *)c;
        InterlockedExchange(p == x->a ? &x->open_a : &x->open_b, 1);
    };
    h.message = [](void *c, P2pPeer *, const u8 *d, i32 n) { // on b: count, check, and hash what arrives
        TestP2p *x = (TestP2p *)c;
        if (n <= 0) return;
        for (i32 i = 0; i < n; i++) {
            if (d[i] != (u8)((x->got + i) * 7)) x->in_order = false;
            x->hash = (x->hash ^ d[i]) * 1099511628211ull;
        }
        x->got += n;
    };
    h.drained = [](void *c, P2pPeer *) { InterlockedExchange(&((TestP2p *)c)->drained, 1); };
    h.closed = [](void *c, P2pPeer *) { InterlockedExchange(&((TestP2p *)c)->closed, 1); };
    static P2pCert cert;
    T(p2p_cert_make(&cert) && strstr(cert.cert, "BEGIN CERTIFICATE") && strstr(cert.key, "PRIVATE KEY"));
    char line[128] = "a=fingerprint:sha-256 ";
    p2p_cert_fingerprint(cert, line + strlen(line));
    bool shown = false;
    t.b = p2p_new(h, 0, false);
    t.a = p2p_new(h, "file", false, &cert);
    T(t.a && t.b);
    if (!t.a || !t.b) {
        p2p_free(t.a);
        p2p_free(t.b);
        return;
    }
    const i64 total = 4ll << 20;
    static u8 chunk[P2P_MESSAGE];
    u64 want = 1469598103934665603ull;
    i64 sent = 0;
    u64 t0 = GetTickCount64();
    while (GetTickCount64() - t0 < 20000 && !t.closed && t.got < total) {
        // The signalling, on this thread
        AcquireSRWLockExclusive(&t.lock);
        static TestP2pSignal q[256];
        i32 n = t.n;
        memcpy(q, t.q, n * sizeof *q);
        t.n = 0;
        ReleaseSRWLockExclusive(&t.lock);
        for (i32 i = 0; i < n; i++) {
            if (!strcmp(q[i].type, "offer") && strstr(q[i].text, line)) shown = true;
            if (!strcmp(q[i].type, "candidate")) p2p_remote_candidate(q[i].to, q[i].text, q[i].mid);
            else p2p_remote(q[i].to, q[i].type, q[i].text);
            free(q[i].text);
        }
        // The bytes, while the channel isn't holding too many
        while (t.open_a && sent < total && p2p_waiting(t.a) < P2P_MESSAGE * 16) {
            for (i32 i = 0; i < P2P_MESSAGE; i++) {
                chunk[i] = (u8)((sent + i) * 7);
                want = (want ^ chunk[i]) * 1099511628211ull;
            }
            if (!p2p_send(t.a, chunk, P2P_MESSAGE)) break;
            sent += P2P_MESSAGE;
        }
        Sleep(1);
    }
    T(t.open_a && t.open_b && shown); // the offer shows the fingerprint of the certificate made for it
    T(sent == total && t.got == total && t.in_order && t.hash == want);
    T(!t.closed);
    p2p_free(t.a);
    p2p_free(t.b);
    for (i32 i = 0; i < t.n; i++) free(t.q[i].text);
}

// The receiver's side of test_p2p_files, as a browser would do it: bytes go where the latest "from" put them,
// the text messages wait for the test's thread
struct TestP2pRecv {
    SRWLOCK lock;
    char   *texts[64];
    i32     text_count;
    u8     *data[2];
    i64     size[2];
    i32     file;
    i64     pos, taken; // where the next bytes go; bytes taken since the last credit
};

// Two files over the data channel, one of 3.5 blocks and an empty one: every byte arrives in place, every block's
// SHA-256 matches, a block the receiver turns down is sent again from its start, and credit holds the sender back.
TEST(test_p2p_files)
{
    i64 keep_block = g_p2p_block;
    g_p2p_block = 1 << 20;
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-p2p-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, root.s, 0);
    static P2pFile files[2];
    files[0] = {path_join(root, L"one.mp4"), "one.mp4", (7ll << 20) / 2};
    files[1] = {path_join(root, L"two.csv"), "two.csv", 0};
    static u8 *want;
    want = (u8 *)malloc((size_t)files[0].size);
    u32 r = 12345;
    for (i64 i = 0; i < files[0].size; i++) want[i] = (u8)((r = r * 1103515245 + 12345) >> 16);
    for (i32 i = 0; i < 2; i++) {
        FILE *f = _wfopen(files[i].path.s, L"wb");
        if (f) { fwrite(want, 1, (size_t)files[i].size, f); fclose(f); }
    }
    static TestP2p t;
    t = {};
    InitializeSRWLock(&t.lock);
    static TestP2pRecv v;
    v = {};
    InitializeSRWLock(&v.lock);
    v.data[0] = (u8 *)calloc(1, (size_t)files[0].size);
    v.size[0] = files[0].size;
    static P2pSend x;
    T(p2p_send_init(&x, 0, files, 2));
    P2pHooks h = {};
    h.ctx = &t;
    h.description = [](void *c, P2pPeer *p, const char *type, const char *sdp) {
        test_p2p_push((TestP2p *)c, p, type, sdp, 0);
    };
    h.candidate = [](void *c, P2pPeer *p, const char *cand, const char *mid) {
        test_p2p_push((TestP2p *)c, p, "candidate", cand, mid);
    };
    h.open = [](void *c, P2pPeer *p) {
        TestP2p *z = (TestP2p *)c;
        InterlockedExchange(p == z->a ? &z->open_a : &z->open_b, 1);
    };
    h.message = [](void *c, P2pPeer *p, const u8 *d, i32 n) {
        TestP2p *z = (TestP2p *)c;
        if (p == z->a) { // the sender hears the receiver
            if (n < 0) p2p_send_control(&x, (const char *)d);
            return;
        }
        AcquireSRWLockExclusive(&v.lock);
        if (n >= 0) {
            if (v.file >= 0 && v.file < 2 && v.pos + n <= v.size[v.file]) memcpy(v.data[v.file] + v.pos, d, n);
            else z->in_order = false;
            v.pos += n;
            v.taken += n;
        } else {
            char f[8], at[24];
            if (strstr((const char *)d, "\"from\"") && json_field((const char *)d, "file", f, sizeof f) &&
                json_field((const char *)d, "at", at, sizeof at))
                v.file = atoi(f), v.pos = _atoi64(at);
            else if (v.text_count < COUNT(v.texts))
                v.texts[v.text_count++] = _strdup((const char *)d);
        }
        ReleaseSRWLockExclusive(&v.lock);
    };
    h.drained = [](void *c, P2pPeer *) { InterlockedExchange(&((TestP2p *)c)->drained, 1); };
    h.closed = [](void *c, P2pPeer *) { InterlockedExchange(&((TestP2p *)c)->closed, 1); };
    t.in_order = true;
    t.b = p2p_new(h, 0, false);
    t.a = p2p_new(h, "files", false);
    x.peer = t.a;
    T(t.a && t.b);
    bool listed = false, turned_down = false, done = false, hashes_ok = true, ended[2] = {};
    i32 blocks = 0;
    i64 most_ahead = 0;
    const i64 credit = 256 << 10;
    u64 t0 = GetTickCount64();
    while (t.a && t.b && GetTickCount64() - t0 < 30000 && !t.closed && !done) {
        AcquireSRWLockExclusive(&t.lock);
        static TestP2pSignal q[256];
        i32 n = t.n;
        memcpy(q, t.q, n * sizeof *q);
        t.n = 0;
        ReleaseSRWLockExclusive(&t.lock);
        for (i32 i = 0; i < n; i++) {
            if (!strcmp(q[i].type, "candidate")) p2p_remote_candidate(q[i].to, q[i].text, q[i].mid);
            else p2p_remote(q[i].to, q[i].type, q[i].text);
            free(q[i].text);
        }
        if (t.open_a && !p2p_send_step(&x)) break;
        AcquireSRWLockExclusive(&v.lock);
        static char *texts[64];
        i32 tn = v.text_count;
        memcpy(texts, v.texts, tn * sizeof *texts);
        v.text_count = 0;
        i64 taken = v.taken;
        most_ahead = ImMax(most_ahead, v.taken);
        if (taken >= credit / 2) v.taken = 0;
        ReleaseSRWLockExclusive(&v.lock);
        char msg[96];
        if (taken >= credit / 2) { // written away: as much credit again
            snprintf(msg, sizeof msg, "{\"t\":\"credit\",\"n\":%lld}", taken);
            p2p_send_text(t.b, msg);
        }
        for (i32 i = 0; i < tn; i++) {
            char ty[16], f[8], at[24], hex[72];
            json_field(texts[i], "t", ty, sizeof ty);
            if (!strcmp(ty, "files")) {
                listed = strstr(texts[i], "\"one.mp4\"") && strstr(texts[i], "\"two.csv\"");
                snprintf(msg, sizeof msg, "{\"t\":\"get\",\"file\":0,\"from\":0,\"credit\":%lld}", credit);
                p2p_send_text(t.b, msg);
            } else if (!strcmp(ty, "block") && json_field(texts[i], "file", f, sizeof f) &&
                       json_field(texts[i], "at", at, sizeof at) && json_field(texts[i], "sha256", hex, sizeof hex)) {
                i64 k = _atoi64(at), a = k * g_p2p_block, z = ImMin(a + g_p2p_block, files[0].size);
                u8 d[32];
                char mine[65];
                sha256(v.data[0] + a, (size_t)(z - a), d);
                for (i32 j = 0; j < 32; j++) snprintf(mine + 2 * j, 3, "%02x", d[j]);
                blocks++;
                if (k == 1 && !turned_down) { // as if it didn't match: block 1 again
                    turned_down = true;
                    snprintf(msg, sizeof msg, "{\"t\":\"get\",\"file\":0,\"from\":%lld,\"credit\":%lld}", a, credit);
                    p2p_send_text(t.b, msg);
                } else if (strcmp(mine, hex)) {
                    hashes_ok = false;
                }
            } else if (!strcmp(ty, "end") && json_field(texts[i], "file", f, sizeof f)) {
                i32 fi = atoi(f);
                if (fi >= 0 && fi < 2) ended[fi] = true;
                if (fi == 0) {
                    snprintf(msg, sizeof msg, "{\"t\":\"get\",\"file\":1,\"from\":0,\"credit\":%lld}", credit);
                    p2p_send_text(t.b, msg);
                } else {
                    done = true;
                }
            }
            free(texts[i]);
        }
        Sleep(1);
    }
    T(t.open_a && t.open_b && listed && done && ended[0] && ended[1]);
    T(t.in_order && hashes_ok && turned_down && blocks == 5);
    T(!memcmp(v.data[0], want, (size_t)files[0].size));
    // Block 1 went again, with what had gone of block 2 before the get came; never past what the credit allowed
    printf("test_p2p_files: sent %lld of %lld, most ahead %lld\n", x.sent, files[0].size, most_ahead);
    T(x.sent >= files[0].size + g_p2p_block && x.sent <= files[0].size + g_p2p_block + 2 * credit);
    T(most_ahead <= 2 * credit);
    p2p_free(t.a);
    p2p_free(t.b);
    p2p_send_free(&x);
    for (i32 i = 0; i < t.n; i++) free(t.q[i].text);
    for (i32 i = 0; i < v.text_count; i++) free(v.texts[i]);
    free(v.data[0]);
    free(want);
    for (i32 i = 0; i < 2; i++) DeleteFileW(files[i].path.s);
    RemoveDirectoryW(root.s);
    g_p2p_block = keep_block;
}

// The signaller's part, as rekodr-api's Durable Object for one link does it, in the same process: what the app made,
// the PIN tries, and what goes to the one receiving page (r 1). Calls come from the test's thread only.
struct TestSig {
    P2pShare *share;
    char      code[40], salt[40], pin[72];
    i64       expires;                      // 0 for Forever
    i32       days, makes;                  // the make's days; make messages heard
    bool      made, stopped, joined, early; // early: something reached the page before the PIN matched
    i32       tries;                        // wrong PINs in a row
    bool      locked;                       // 5 wrong: the link takes no PIN for 15 minutes
    char     *page[256];                    // for the page, in order
    i32       page_count;
};

static void test_sig_from_app(void *c, const char *text)
{
    TestSig *g = (TestSig *)c;
    char t[16];
    if (!json_field(text, "t", t, sizeof t)) return;
    if (!strcmp(t, "make")) { // the service makes the code: 32 base64url characters, and the expiry the first time
        char e[24];
        g->days = json_field(text, "days", e, sizeof e) ? atoi(e) : -1;
        g->made = !strstr(text, "\"code\"") && !strstr(text, "\"expires\"") && g->days >= 0 &&
                  p2p_json_text(text, "salt", g->salt, sizeof g->salt) &&
                  p2p_json_text(text, "pin", g->pin, sizeof g->pin) && strstr(text, "\"one.mp4\"");
        if (!g->makes++) g->expires = g->days ? _time64(0) + (i64)g->days * 86400 : 0;
        str_set(g->code, "AbCdEfGhIjKlMnOpQrStUvWxYz012-_9");
        char made[128];
        snprintf(made, sizeof made, "{\"t\":\"made\",\"code\":\"%s\",\"expires\":%lld}", g->code, g->expires);
        if (g->made) p2p_share_heard(g->share, made);
    } else if (!strcmp(t, "stop")) {
        g->stopped = true;
    } else if (g->page_count < COUNT(g->page)) { // offer and cand: to the page
        if (!g->joined) g->early = true;
        g->page[g->page_count++] = _strdup(text);
    }
}

// The page's own message to the signaller: {"t":"pin","pin":"..."} (or "start" without one), "answer", "cand".
// Returns the signaller's answer to a PIN: "ok", "wrong", "locked" or "expired".
static const char *test_sig_from_page(TestSig *g, const char *text)
{
    char t[16], pin[16] = "";
    json_field(text, "t", t, sizeof t);
    if (!strcmp(t, "pin") || !strcmp(t, "start")) {
        if (g->expires && _time64(0) >= g->expires) return "expired";
        if (g->locked) return "locked";
        if (g->pin[0]) {
            u8 salt[16];
            for (i32 i = 0; i < 16; i++) {
                char two[3] = {g->salt[2 * i], g->salt[2 * i + 1], 0};
                salt[i] = (u8)strtol(two, 0, 16);
            }
            char hash[65];
            p2p_json_text(text, "pin", pin, sizeof pin);
            p2p_pin_hash(salt, pin, hash);
            if (strcmp(hash, g->pin)) {
                if (++g->tries >= 5) g->locked = true;
                return g->locked ? "locked" : "wrong";
            }
        }
        g->tries = 0;
        g->joined = true;
        p2p_share_heard(g->share, "{\"t\":\"join\",\"r\":1}");
        return "ok";
    }
    if (!g->joined) return "wrong";
    char *msg = (char *)malloc(strlen(text) + 16); // the same with r: the app's number for the page
    sprintf(msg, "{\"r\":1,%s", text + 1);
    p2p_share_heard(g->share, msg);
    free(msg);
    return "ok";
}

// The receiving page: a connection that answers, the bytes of file 0 in one buffer, the text messages queued
struct TestPage {
    SRWLOCK       lock;
    TestP2pSignal q[256]; // the page's answer and candidates, for the signaller
    i32           n;
    char         *texts[64];
    i32           text_count;
    u8           *data;
    i64           size, got;
    volatile LONG open;
};

// One share from the start: the link, wrong PINs, the right one, a connection that shows the link's certificate,
// a file over it, the page leaving, then 5 wrong PINs locking the link and an expired link refusing even the right one
TEST(test_p2p_share)
{
    i64 keep_block = g_p2p_block;
    g_p2p_block = 1 << 20;
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-p2p-share-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, root.s, 0);
    static P2pFile files[1];
    files[0] = {path_join(root, L"one.mp4"), "one.mp4", (3ll << 20) / 2};
    static u8 *want;
    want = (u8 *)malloc((size_t)files[0].size);
    u32 rnd = 777;
    for (i64 i = 0; i < files[0].size; i++) want[i] = (u8)((rnd = rnd * 1103515245 + 12345) >> 16);
    FILE *f = _wfopen(files[0].path.s, L"wb");
    if (f) { fwrite(want, 1, (size_t)files[0].size, f); fclose(f); }

    static TestSig g;
    g = {};
    static P2pShare s;
    g.share = &s;
    T(p2p_share_start(&s, files, 1, true, 7, false, &g, test_sig_from_app));
    p2p_share_hello(&s);
    char url[160];
    p2p_link_url(s.link, url, sizeof url);
    T(!url[0]); // no link before the signaller gives the code
    p2p_share_step(&s); // make goes out; made comes back
    p2p_share_step(&s); // made is heard
    p2p_link_url(s.link, url, sizeof url);
    const char *hash = strchr(url, '#');
    T(!strncmp(url, P2P_PAGE, strlen(P2P_PAGE)) && hash && hash - url == (i64)strlen(P2P_PAGE) + 32 &&
      strlen(hash + 1) == 43 && !strcmp(s.link.code, g.code));
    T(strlen(s.link.pin) == 6 && strspn(s.link.pin, "0123456789") == 6);
    T(g.made && g.makes == 1 && strlen(g.pin) == 64 && !strstr(g.pin, s.link.pin) && s.made);
    p2p_share_hello(&s); // a new connection to the signaller: make again, the same link
    T(!s.made); // until it answers on this connection
    p2p_share_step(&s);
    p2p_share_step(&s);
    T(g.makes == 2 && g.made && !strcmp(s.link.code, g.code) && !s.bad);
    p2p_share_heard(&s, "{\"t\":\"bad\"}");
    p2p_share_step(&s);
    T(s.bad && !s.over);
    s.bad = false;
    i64 days = (g.expires - _time64(0) + 60) / 86400;
    T(g.days == 7 && days == 7 && s.link.expires == g.expires); // the expiry is the signaller's

    // Wrong PINs tell the page nothing and the app nothing
    char msg[96], other[8];
    snprintf(other, sizeof other, "%06d", (atoi(s.link.pin) + 1) % 1000000);
    snprintf(msg, sizeof msg, "{\"t\":\"pin\",\"pin\":\"%s\"}", other);
    for (i32 i = 0; i < 4; i++) T(!strcmp(test_sig_from_page(&g, msg), "wrong"));
    p2p_share_step(&s);
    T(g.page_count == 0 && !s.rx[0]);
    snprintf(msg, sizeof msg, "{\"t\":\"pin\",\"pin\":\"%s\"}", s.link.pin);
    T(!strcmp(test_sig_from_page(&g, msg), "ok"));

    static TestPage p;
    p = {};
    InitializeSRWLock(&p.lock);
    p.size = files[0].size;
    p.data = (u8 *)calloc(1, (size_t)p.size);
    P2pHooks h = {};
    h.ctx = &p;
    h.description = [](void *c, P2pPeer *, const char *type, const char *sdp) {
        TestPage *z = (TestPage *)c;
        AcquireSRWLockExclusive(&z->lock);
        if (z->n < COUNT(z->q)) str_set(z->q[z->n].type, type), z->q[z->n++].text = _strdup(sdp);
        ReleaseSRWLockExclusive(&z->lock);
    };
    h.candidate = [](void *c, P2pPeer *, const char *cand, const char *mid) {
        TestPage *z = (TestPage *)c;
        AcquireSRWLockExclusive(&z->lock);
        if (z->n < COUNT(z->q)) {
            str_set(z->q[z->n].type, "cand");
            str_set(z->q[z->n].mid, mid ? mid : "");
            z->q[z->n++].text = _strdup(cand);
        }
        ReleaseSRWLockExclusive(&z->lock);
    };
    h.open = [](void *c, P2pPeer *) { InterlockedExchange(&((TestPage *)c)->open, 1); };
    h.message = [](void *c, P2pPeer *, const u8 *d, i32 n) {
        TestPage *z = (TestPage *)c;
        AcquireSRWLockExclusive(&z->lock);
        if (n >= 0) {
            if (z->got + n <= z->size) memcpy(z->data + z->got, d, n);
            z->got += n;
        } else if (z->text_count < COUNT(z->texts)) {
            z->texts[z->text_count++] = _strdup((const char *)d);
        }
        ReleaseSRWLockExclusive(&z->lock);
    };
    P2pPeer *page = p2p_new(h, 0, false);
    T(page != 0);
    bool fingerprint_ok = false, listed = false, ended = false;
    u64 t0 = GetTickCount64();
    while (page && GetTickCount64() - t0 < 20000 && !ended) {
        p2p_share_step(&s);
        for (i32 i = 0; i < g.page_count; i++) { // what the app sent the page through the signaller
            char t[16], mid[64];
            json_field(g.page[i], "t", t, sizeof t);
            char *text = (char *)malloc(strlen(g.page[i]) + 1);
            if (!strcmp(t, "offer") && p2p_json_text(g.page[i], "sdp", text, (i32)strlen(g.page[i]) + 1)) {
                // The page's check: the offer's fingerprint, as base64url, is the one after the link's #
                const char *fp = strstr(text, "a=fingerprint:sha-256 ");
                u8 raw[32] = {};
                for (i32 k = 0; fp && k < 32; k++) raw[k] = (u8)strtol(fp + 22 + 3 * k, 0, 16);
                char b64[48];
                base64(raw, 32, b64, true);
                fingerprint_ok = fp && !strcmp(b64, hash + 1);
                p2p_remote(page, "offer", text);
            } else if (!strcmp(t, "cand") && p2p_json_text(g.page[i], "cand", text, (i32)strlen(g.page[i]) + 1) &&
                       p2p_json_text(g.page[i], "mid", mid, sizeof mid)) {
                p2p_remote_candidate(page, text, mid);
            }
            free(text);
            free(g.page[i]);
        }
        g.page_count = 0;
        AcquireSRWLockExclusive(&p.lock);
        static TestP2pSignal q[256];
        i32 n = p.n;
        memcpy(q, p.q, n * sizeof *q);
        p.n = 0;
        static char *texts[64];
        i32 tn = p.text_count;
        memcpy(texts, p.texts, tn * sizeof *texts);
        p.text_count = 0;
        ReleaseSRWLockExclusive(&p.lock);
        for (i32 i = 0; i < n; i++) { // the page's answer and candidates, through the signaller
            size_t cap = strlen(q[i].text) * 6 + 128;
            char *esc = (char *)malloc(cap), *m = (char *)malloc(cap + 64);
            json_escape(q[i].text, esc, (i32)cap);
            if (!strcmp(q[i].type, "answer")) snprintf(m, cap + 64, "{\"t\":\"answer\",\"sdp\":\"%s\"}", esc);
            else snprintf(m, cap + 64, "{\"t\":\"cand\",\"cand\":\"%s\",\"mid\":\"%s\"}", esc, q[i].mid);
            test_sig_from_page(&g, m);
            free(esc);
            free(m);
            free(q[i].text);
        }
        for (i32 i = 0; i < tn; i++) {
            char t[16];
            json_field(texts[i], "t", t, sizeof t);
            if (!strcmp(t, "files")) {
                listed = strstr(texts[i], "\"one.mp4\"") != 0;
                snprintf(msg, sizeof msg, "{\"t\":\"get\",\"file\":0,\"from\":0,\"credit\":%lld}", files[0].size);
                p2p_send_text(page, msg);
            } else if (!strcmp(t, "end")) {
                ended = true;
            }
            free(texts[i]);
        }
        Sleep(1);
    }
    p2p_share_step(&s);
    T(fingerprint_ok && !g.early && p.open && listed && ended && s.sending == 1 && s.done == 1);
    T(p2p_share_sent(&s) == files[0].size);
    T(p.got == files[0].size && !memcmp(p.data, want, (size_t)files[0].size));

    // The page goes: the app frees its connection
    p2p_free(page);
    t0 = GetTickCount64();
    while (s.sending && GetTickCount64() - t0 < 10000) {
        p2p_share_step(&s);
        Sleep(5);
    }
    T(s.sending == 0 && !s.rx[0]);

    // 5 wrong PINs lock the link, even against the right one after
    snprintf(msg, sizeof msg, "{\"t\":\"pin\",\"pin\":\"%s\"}", other);
    for (i32 i = 0; i < 4; i++) test_sig_from_page(&g, msg);
    T(!strcmp(test_sig_from_page(&g, msg), "locked"));
    snprintf(msg, sizeof msg, "{\"t\":\"pin\",\"pin\":\"%s\"}", s.link.pin);
    T(!strcmp(test_sig_from_page(&g, msg), "locked"));
    g.locked = false;
    g.expires = _time64(0) - 1;
    T(!strcmp(test_sig_from_page(&g, msg), "expired"));
    p2p_share_stop(&s);
    T(g.stopped && !s.link.code[0]);

    for (i32 i = 0; i < g.page_count; i++) free(g.page[i]);
    for (i32 i = 0; i < p.n; i++) free(p.q[i].text);
    for (i32 i = 0; i < p.text_count; i++) free(p.texts[i]);
    free(p.data);
    free(want);
    DeleteFileW(files[0].path.s);
    RemoveDirectoryW(root.s);
    g_p2p_block = keep_block;
}

// A WebSocket signaller on 127.0.0.1 for test_p2p_line, one connection at a time: it checks each upgrade's path and
// signature, answers make with made, ping with pong, and after its first connection's make drops the line, so the
// app has to come back with ?code=.
struct TestLineSig {
    SOCKET        listen;
    u16           port;
    char          paths[4][96]; // each connection's path
    char          owner[2][80]; // the first connection's make's owner, the second's secret
    volatile LONG connections, makes, pings, bad_sig, stops;
};

static bool test_ws_read(SOCKET c, u8 *buf, i32 n)
{
    for (i32 got = 0; got < n;) {
        i32 k = recv(c, (char *)buf + got, n - got, 0);
        if (k <= 0) return false;
        got += k;
    }
    return true;
}

static void test_ws_text(SOCKET c, const char *text)
{
    u8 f[256];
    i32 n = (i32)strlen(text);
    f[0] = 0x81, f[1] = (u8)n; // a text frame, short, from a server: not masked
    memcpy(f + 2, text, n);
    send(c, (const char *)f, n + 2, 0);
}

static DWORD WINAPI test_line_sig_thread(void *ctx)
{
    TestLineSig *g = (TestLineSig *)ctx;
    for (;;) {
        SOCKET c = accept(g->listen, 0, 0);
        if (c == INVALID_SOCKET) return 0;
        LONG k = InterlockedIncrement(&g->connections) - 1;
        char req[4096] = "";
        i32 n = 0;
        while (n < (i32)sizeof req - 1 && !strstr(req, "\r\n\r\n")) {
            i32 got = recv(c, req + n, (i32)sizeof req - 1 - n, 0);
            if (got <= 0) break;
            n += got;
            req[n] = 0;
        }
        char path[96] = "", sig[128] = "", key[64] = "";
        sscanf(req, "GET %95s", path);
        if (k < 4) str_set(g->paths[k], path);
        const char *h = strstr(req, "x-signature: ");
        if (h) sscanf(h + 13, "%127s", sig);
        h = strstr(req, "Sec-WebSocket-Key: ");
        if (h) sscanf(h + 19, "%63s", key);
        char want[128];
        art_service_sign("line-key", path, _atoi64(sig), want, sizeof want);
        if (strcmp(sig, want)) {
            InterlockedIncrement(&g->bad_sig);
            closesocket(c);
            continue;
        }
        char both[128];
        snprintf(both, sizeof both, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
        u8 sha[20] = {};
        BCRYPT_ALG_HANDLE alg;
        if (!BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, 0, 0)) {
            BCryptHash(alg, 0, 0, (u8 *)both, (ULONG)strlen(both), sha, 20);
            BCryptCloseAlgorithmProvider(alg, 0);
        }
        char accept_key[40], head[256];
        base64(sha, 20, accept_key);
        i32 hn = snprintf(head, sizeof head, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                          "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", accept_key);
        send(c, head, hn, 0);
        for (;;) { // the app's frames: masked text, close
            u8 f[2], mask[4];
            if (!test_ws_read(c, f, 2)) break;
            i64 len = f[1] & 0x7f;
            if (len == 126) {
                u8 e[2];
                if (!test_ws_read(c, e, 2)) break;
                len = (e[0] << 8) | e[1];
            } else if (len == 127) {
                break;
            }
            if (!test_ws_read(c, mask, 4) || len > 60000) break;
            static char msg[60001];
            if (!test_ws_read(c, (u8 *)msg, (i32)len)) break;
            for (i64 i = 0; i < len; i++) msg[i] ^= mask[i & 3];
            msg[len] = 0;
            if ((f[0] & 0x0f) == 8) break;
            char t[16];
            if (!strcmp(msg, "ping")) {
                InterlockedIncrement(&g->pings);
                test_ws_text(c, "pong");
            } else if (json_field(msg, "t", t, sizeof t) && !strcmp(t, "make")) {
                InterlockedIncrement(&g->makes);
                if (k < 2) json_field(msg, k ? "secret" : "owner", g->owner[k], sizeof g->owner[k]);
                test_ws_text(c, "{\"t\":\"made\",\"code\":\"AbCdEfGhIjKlMnOpQrStUvWxYz012-_9\"}");
                if (k == 0) break; // the first line drops after its make
            } else if (json_field(msg, "t", t, sizeof t) && !strcmp(t, "stop")) {
                InterlockedIncrement(&g->stops);
                test_ws_text(c, "{\"t\":\"over\"}");
                break;
            }
        }
        closesocket(c);
    }
}

// The line to the signaller: signed, a make on each connection, the code from made, back with ?code= after a drop,
// a ping answered, and stop heard before it closes
TEST(test_p2p_line)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    static TestLineSig g;
    g = {};
    g.listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int al = sizeof a;
    T(!bind(g.listen, (sockaddr *)&a, sizeof a) && !listen(g.listen, 4) && !getsockname(g.listen, (sockaddr *)&a, &al));
    g.port = ntohs(a.sin_port);
    HANDLE th = CreateThread(0, 0, test_line_sig_thread, &g, 0, 0);

    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    static P2pFile files[1];
    files[0] = {{}, "one.mp4", 1000};
    swprintf(files[0].path.s, MAX_PATH, L"%srekodr-test-p2p-line.mp4", temp);
    static P2pShare s;
    static P2pLine l;
    T(p2p_share_start(&s, files, 1, true, 7, false, 0, 0));
    char host[64];
    snprintf(host, sizeof host, "http://127.0.0.1:%u", g.port);
    T(p2p_line_start(&l, &s, host, "line-key"));
    u64 t0 = GetTickCount64();
    while ((g.makes < 2 || !s.link.code[0]) && GetTickCount64() - t0 < 15000) {
        p2p_share_step(&s);
        Sleep(10);
    }
    if (g.makes != 2) printf("test_p2p_line: %d connections, %d makes, %d bad signatures, paths \"%s\" \"%s\"\n",
                             (int)g.connections, (int)g.makes, (int)g.bad_sig, g.paths[0], g.paths[1]);
    T(g.makes == 2 && !g.bad_sig && !strcmp(s.link.code, "AbCdEfGhIjKlMnOpQrStUvWxYz012-_9"));
    T(!strcmp(g.paths[0], "/v1/p2p") && !strcmp(g.paths[1], "/v1/p2p?code=AbCdEfGhIjKlMnOpQrStUvWxYz012-_9"));
    { // the first make gives the owner's hash, coming back gives the owner itself
        u8 secret[32], d[32];
        char hash[65];
        T(strlen(g.owner[1]) == 64 && unhex(g.owner[1], secret, 32));
        sha256(secret, 32, d);
        hex_of(d, 32, hash);
        T(!strcmp(hash, g.owner[0]) && !memcmp(secret, s.link.owner, 32));
    }
    l.pinged = GetTickCount64() - 31000;
    p2p_line_tick(&l);
    t0 = GetTickCount64();
    while (!g.pings && GetTickCount64() - t0 < 5000) Sleep(10);
    T(g.pings == 1);
    p2p_share_stop(&s);
    t0 = GetTickCount64();
    while (!g.stops && GetTickCount64() - t0 < 5000) Sleep(10);
    T(g.stops == 1);
    t0 = GetTickCount64();
    while (!s.over && GetTickCount64() - t0 < 5000) p2p_share_step(&s), Sleep(10); // "over" is heard
    WaitForSingleObject(l.thread, 5000);
    T(s.over && g.connections == 2); // over: the line doesn't come back
    p2p_line_end(&l);
    closesocket(g.listen);
    WaitForSingleObject(th, 5000);
    CloseHandle(th);

    // A service that takes the connection and never answers: ending the line doesn't wait out the timeouts
    SOCKET mute = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    a.sin_port = 0;
    T(!bind(mute, (sockaddr *)&a, sizeof a) && !listen(mute, 4) && !getsockname(mute, (sockaddr *)&a, &al));
    snprintf(host, sizeof host, "http://127.0.0.1:%u", ntohs(a.sin_port));
    static P2pShare s2;
    T(p2p_share_start(&s2, files, 1, true, 7, false, 0, 0));
    T(p2p_line_start(&l, &s2, host, "line-key"));
    Sleep(1000); // its request is sent and waits for an answer
    t0 = GetTickCount64();
    p2p_line_end(&l);
    T(GetTickCount64() - t0 < 3000);
    closesocket(mute);
    free(s2.make);
    WSACleanup();
}

// The upload limit: nothing held back without one; with one, a quarter second's worth (at least 256 KiB) at once,
// then about per_s a second
TEST(test_p2p_rate)
{
    T(p2p_rate_take(0, 1 << 20));
    P2pRate r = {};
    T(p2p_rate_take(&r, 1 << 20));
    p2p_rate_set(&r, 4ll << 20); // 4 MiB/s: holds 1 MiB
    r.tokens = 0;
    r.at_ms = GetTickCount64();
    T(!p2p_rate_take(&r, 64 << 10));
    Sleep(100); // about 400 KiB comes in
    i64 got = 0;
    while (p2p_rate_take(&r, 16 << 10)) got += 16 << 10;
    T(got >= 300 << 10 && got <= 700 << 10);
    r.at_ms = GetTickCount64() - 10000; // a long wait fills it only to its size
    got = 0;
    while (p2p_rate_take(&r, 16 << 10)) got += 16 << 10;
    T(got >= 1000 << 10 && got <= 1100 << 10);
    p2p_rate_set(&r, 0);
    T(p2p_rate_take(&r, 64 << 20));
}

static bool memmem_find(const char *hay, size_t n, const char *needle)
{
    size_t k = strlen(needle);
    for (size_t i = 0; k && i + k <= n; i++)
        if (!memcmp(hay + i, needle, k)) return true;
    return false;
}

// Raw file links kept across a restart: written encrypted for this user, read back the same (the code, PIN, salt,
// expiry and days, the certificate with its fingerprint, the files), a Forever one too; one that expired comes back
// as ended, "expired", and ended links are kept with why
TEST(test_raw_store)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path keep_local = g_app.paths.local_dir, dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-test-raw-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, dir.s, 0);
    g_app.paths.local_dir = dir;
    static RawShares keep;
    keep = g_raw;
    g_raw = {};
    InitializeSRWLock(&g_raw.lock);
    InitializeSRWLock(&g_raw.view_lock);
    RawShare &a = g_raw.items[0];
    a.id = 1;
    a.state = RAW_LIVE;
    str_set(a.name, "Game 2026-12-16.mp4");
    a.file_count = 1;
    a.files[0].size = 12345;
    str_set(a.files[0].name, "Game 2026-12-16.mp4");
    swprintf(a.files[0].path.s, MAX_PATH, L"%ls\\Game 2026-12-16.mp4", dir.s);
    T(p2p_link_make(&a.share.link, true, 7));
    str_set(a.share.link.code, "AbCdEfGhIjKlMnOpQrStUvWxYz012-_9");
    a.share.link.expires = _time64(0) + 7 * 86400;
    RawShare &b = g_raw.items[1]; // expired by the next start: comes back as ended
    b = a;
    b.id = 2;
    str_set(b.name, "Expired.mp4");
    str_set(b.share.link.code, "ZZCdEfGhIjKlMnOpQrStUvWxYz012-_9");
    b.share.link.expires = _time64(0) + 2;
    RawShare &c = g_raw.items[2]; // Forever, without a PIN
    c = a;
    c.id = 3;
    str_set(c.name, "Forever.mp4");
    T(p2p_link_make(&c.share.link, false, 0));
    str_set(c.share.link.code, "YYCdEfGhIjKlMnOpQrStUvWxYz012-_9");
    RawShare &d = g_raw.items[3]; // still reaching for the signaller, and stopped: kept until it hears stop
    d = a;
    d.id = 4;
    d.state = RAW_OPENING;
    d.stopping = true;
    str_set(d.name, "Stopped.mp4");
    str_set(d.share.link.code, "XXCdEfGhIjKlMnOpQrStUvWxYz012-_9");
    RawShare &e = g_raw.items[4]; // made, but the signaller never gave a code: nothing to keep
    e = a;
    e.id = 5;
    e.state = RAW_OPENING;
    e.share.link.code[0] = 0;
    static RawShare want;
    want = a;
    raw_save_locked();
    FILE *f = _wfopen(raw_store_path().s, L"rb");
    char head[4096] = {};
    size_t n = f ? fread(head, 1, sizeof head - 1, f) : 0;
    if (f) fclose(f);
    T(n > 100 && !memmem_find(head, n, want.share.link.pin) && !memmem_find(head, n, "PRIVATE KEY"));
    for (RawShare &x : g_raw.items) x = {};
    Sleep(2100);
    raw_load_locked();
    RawShare &r = g_raw.items[0];
    T(r.state == RAW_OPENING && !strcmp(r.share.link.code, want.share.link.code));
    T(!strcmp(r.share.link.pin, want.share.link.pin) && r.share.link.expires == want.share.link.expires && r.pin);
    T(r.share.link.days == 7 && r.days == 7);
    RawShare &fv = g_raw.items[1];
    T(fv.state == RAW_OPENING && !strcmp(fv.name, "Forever.mp4") && !fv.share.link.expires && !fv.share.link.days &&
      !fv.pin && !fv.stopping);
    RawShare &st = g_raw.items[2];
    T(st.state == RAW_OPENING && st.stopping && !strcmp(st.share.link.code, "XXCdEfGhIjKlMnOpQrStUvWxYz012-_9"));
    T(!g_raw.items[3].id && !memcmp(r.share.link.owner, want.share.link.owner, 32));
    T(g_raw.ended_count == 1 && g_raw.ended[0].why == RAW_END_EXPIRED && !strcmp(g_raw.ended[0].name, "Expired.mp4") &&
      !wcscmp(g_raw.ended[0].path.s, want.files[0].path.s) && g_raw.ended[0].at >= _time64(0) - 5);
    T(!memcmp(r.share.link.salt, want.share.link.salt, 16) &&
      !memcmp(r.share.link.cert.sha256, want.share.link.cert.sha256, 32));
    T(!strcmp(r.share.link.cert.key, want.share.link.cert.key) && !strcmp(r.name, want.name));
    T(r.file_count == 1 && r.files[0].size == 12345 && !wcscmp(r.files[0].path.s, want.files[0].path.s) &&
      !strcmp(r.files[0].name, want.files[0].name) && r.size == 12345);
    g_raw.items[0] = {};
    g_raw.items[1] = {};
    g_raw.items[2] = {};
    raw_save_locked(); // the ended link alone is kept
    g_raw.ended_count = 0;
    raw_load_locked();
    T(g_raw.ended_count == 1 && g_raw.ended[0].why == RAW_END_EXPIRED && !strcmp(g_raw.ended[0].name, "Expired.mp4"));
    raw_share_forget(g_raw.ended[0].id); // Clear
    T(g_raw.ended_count == 0);
    raw_save_locked(); // nothing live or ended: the file goes
    T(GetFileAttributesW(raw_store_path().s) == INVALID_FILE_ATTRIBUTES);
    g_raw = keep;
    g_app.paths.local_dir = keep_local;
    RemoveDirectoryW(dir.s);
}

// A raw file link's footage: one a different size ends "footage changed", one missing "footage moved or deleted",
// one the Library deletes "footage deleted"; the others go on. The Share menu and the card read why
// (raw_ended_for), until a new link of the same file is made.
TEST(test_raw_footage)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-test-raw-footage-%u", temp, GetCurrentProcessId());
    SHCreateDirectoryExW(0, dir.s, 0);
    static RawShares keep;
    keep = g_raw;
    g_raw = {};
    InitializeSRWLock(&g_raw.lock);
    InitializeSRWLock(&g_raw.view_lock);
    g_raw.thread = (HANDLE)1; // as if running, for raw_file_deleted and raw_ended_for
    const wchar_t *names[4] = {L"same.mp4", L"changed.mp4", L"gone.mp4", L"deleted.mp4"};
    Path paths[4];
    for (i32 i = 0; i < 4; i++) {
        paths[i] = path_join(dir, names[i]);
        FILE *f = _wfopen(paths[i].s, L"wb");
        if (f) { fwrite("0123456789", 1, 10, f); fclose(f); }
        RawShare &r = g_raw.items[i];
        r.id = 10 + i;
        r.state = RAW_LIVE;
        r.file_count = 1;
        r.files[0].path = paths[i];
        r.files[0].size = 10;
        wide_to_utf8(names[i], r.name, sizeof r.name);
    }
    FILE *f = _wfopen(paths[1].s, L"ab");
    if (f) { fwrite("more", 1, 4, f); fclose(f); }
    DeleteFileW(paths[2].s);
    raw_check_files_locked(0);
    T(!g_raw.items[0].ending && g_raw.items[1].ending == RAW_END_CHANGED && g_raw.items[2].ending == RAW_END_GONE &&
      !g_raw.items[3].ending);
    raw_file_deleted(paths[3].s);
    T(g_raw.items[3].ending == RAW_END_DELETED && !g_raw.items[0].ending);
    for (RawShare &r : g_raw.items) // what raw_thread does once each line is up
        if (r.ending) raw_end_locked(r, false, r.ending);
    T(g_raw.ended_count == 3 && g_raw.items[0].state == RAW_LIVE && !g_raw.items[1].id);
    T(g_raw.ended[0].why == RAW_END_DELETED && !strcmp(g_raw.ended[0].name, "deleted.mp4"));
    raw_view_publish_locked();
    T(raw_ended_for(paths[1].s) == RAW_END_CHANGED && raw_ended_for(paths[2].s) == RAW_END_GONE &&
      raw_ended_for(paths[3].s) == RAW_END_DELETED && !raw_ended_for(paths[0].s));
    T(!strcmp(raw_end_text(RAW_END_CHANGED, true), "footage changed"));
    RawShare &again = g_raw.items[1]; // a new link of the changed file
    again = g_raw.items[0];
    again.id = 20;
    again.files[0].path = paths[1];
    raw_view_publish_locked();
    T(!raw_ended_for(paths[1].s));
    g_raw.thread = 0;
    g_raw = keep;
    for (i32 i = 0; i < 4; i++) DeleteFileW(paths[i].s);
    RemoveDirectoryW(dir.s);
}

// A STUN server on 127.0.0.1 for test_p2p_nat: answers each binding request with `ip`:`port` as what it saw, or with
// another transaction id when `wrong`, until `stop`
struct TestStun {
    SOCKET        sock;
    u16           at;   // its own port
    u8            ip[4];
    u16           port;
    bool          wrong;
    volatile LONG stop, asked;
};

static DWORD WINAPI test_stun_run(void *arg)
{
    TestStun *s = (TestStun *)arg;
    while (!s->stop) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(s->sock, &rd);
        timeval tv = {0, 20 * 1000};
        if (select(0, &rd, 0, 0, &tv) <= 0) continue;
        u8 q[64];
        sockaddr_in from;
        int fl = sizeof from;
        i32 k = recvfrom(s->sock, (char *)q, sizeof q, 0, (sockaddr *)&from, &fl);
        if (k < 20 || q[0] != 0 || q[1] != 1) continue;
        InterlockedIncrement(&s->asked);
        u8 r[32] = {0x01, 0x01, 0, 12};
        memcpy(r + 4, q + 4, 16);
        if (s->wrong) r[19] ^= 1;
        u8 *a = r + 20;
        a[0] = 0, a[1] = 0x20, a[2] = 0, a[3] = 8, a[4] = 0, a[5] = 1;
        u16 xp = s->port ^ 0x2112;
        a[6] = (u8)(xp >> 8), a[7] = (u8)xp;
        for (i32 i = 0; i < 4; i++) a[8 + i] = s->ip[i] ^ r[4 + i];
        sendto(s->sock, (const char *)r, 32, 0, (sockaddr *)&from, fl);
    }
    return 0;
}

static void test_stun_open(TestStun *s)
{
    s->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(s->sock, (sockaddr *)&a, sizeof a);
    int al = sizeof a;
    getsockname(s->sock, (sockaddr *)&a, &al);
    s->at = ntohs(a.sin_port);
}

// The kind of NAT from what two STUN servers saw: the same, different, one answering (the other with a wrong
// transaction id, which doesn't count), none. And an IPv6 XOR-MAPPED-ADDRESS read back.
// Only IPv4 goes out or is tried: ours as a private or loopback host or what STUN saw, theirs as IPv4, and the SDP's
// own candidate lines alike
TEST(test_p2p_candidates)
{
    T(p2p_candidate_ok("candidate:1 1 UDP 2122317823 192.168.0.20 50000 typ host", true));
    T(p2p_candidate_ok("a=candidate:1 1 UDP 2122317823 10.0.0.5 50000 typ host", true));
    T(p2p_candidate_ok("candidate:1 1 UDP 2122317823 172.20.1.1 50000 typ host", true));
    T(p2p_candidate_ok("candidate:2 1 UDP 1686052607 203.0.113.7 61000 typ srflx raddr 0.0.0.0 rport 0", true));
    T(!p2p_candidate_ok("candidate:1 1 UDP 2122317823 203.0.113.7 50000 typ host", true)); // a public host address
    T(!p2p_candidate_ok("candidate:1 1 UDP 2122317823 172.32.0.1 50000 typ host", true));
    T(!p2p_candidate_ok("candidate:3 1 UDP 2122317823 2001:db8::1 50000 typ host", true));
    T(!p2p_candidate_ok("candidate:4 1 UDP 1686052607 2001:db8::1 61000 typ srflx raddr :: rport 0", true));
    T(!p2p_candidate_ok("candidate:5 1 UDP 16777215 198.51.100.2 3478 typ relay", true));
    T(!p2p_candidate_ok("", true));
    T(p2p_candidate_ok("candidate:1 1 udp 2122260223 203.0.113.9 50000 typ host", false)); // theirs: any IPv4
    T(!p2p_candidate_ok("candidate:1 1 udp 2122260223 2001:db8::9 50000 typ host", false));
    T(!p2p_candidate_ok("candidate:1 1 udp 2122260223 4b1c3e1a-1111.local 50000 typ host", false));
    const char *sdp = "v=0\r\na=mid:0\r\na=candidate:1 1 UDP 2122317823 192.168.0.20 50000 typ host\r\n"
                      "a=candidate:3 1 UDP 2122317823 2001:db8::1 50000 typ host\r\na=end-of-candidates\r\n";
    char *f = p2p_sdp_filter(sdp, true);
    T(f && strstr(f, "192.168.0.20") && !strstr(f, "2001:db8") && strstr(f, "a=mid:0\r\n") &&
      strstr(f, "a=end-of-candidates\r\n"));
    free(f);
}

TEST(test_p2p_nat)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    static TestStun st[2];
    HANDLE th[2];
    for (i32 i = 0; i < 2; i++) {
        st[i] = {};
        test_stun_open(&st[i]);
        u8 ip[4] = {203, 0, 113, 5};
        memcpy(st[i].ip, ip, 4);
        st[i].port = 40000;
        th[i] = CreateThread(0, 0, test_stun_run, &st[i], 0, 0);
    }
    char a[40], b[40];
    snprintf(a, sizeof a, "stun:127.0.0.1:%u", st[0].at);
    snprintf(b, sizeof b, "127.0.0.1:%u", st[1].at);
    const char *servers[2] = {a, b};
    char seen[2][64];
    T(p2p_nat_check(servers, 2, 2000, seen) == P2P_NAT_EASY);
    T(!strcmp(seen[0], "203.0.113.5:40000") && !strcmp(seen[1], "203.0.113.5:40000"));
    st[1].port = 40001;
    T(p2p_nat_check(servers, 2, 2000, seen) == P2P_NAT_STRICT);
    T(!strcmp(seen[1], "203.0.113.5:40001"));
    st[1].wrong = true;
    LONG asked = st[1].asked;
    u64 t0 = GetTickCount64();
    T(p2p_nat_check(servers, 2, 1200, seen) == P2P_NAT_UNKNOWN && !seen[1][0]);
    T(GetTickCount64() - t0 >= 1200 && st[1].asked - asked >= 2); // asked again while it gave no answer
    for (i32 i = 0; i < 2; i++) {
        InterlockedExchange(&st[i].stop, 1);
        WaitForSingleObject(th[i], 5000);
        CloseHandle(th[i]);
        closesocket(st[i].sock);
    }
    T(p2p_nat_check(servers, 2, 600) == P2P_NAT_BLOCKED); // their ports closed: nobody answers

    // [2001:db8::7]:5000 the way a server writes it: XOR with the cookie and the transaction id
    u8 id[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}, m[44] = {0x01, 0x01, 0, 24, 0x21, 0x12, 0xA4, 0x42};
    memcpy(m + 8, id, 12);
    u8 ip6[16] = {0x20, 0x01, 0x0d, 0xb8};
    ip6[15] = 7;
    u8 *v = m + 20;
    v[0] = 0, v[1] = 0x20, v[2] = 0, v[3] = 20, v[4] = 0, v[5] = 2;
    v[6] = (u8)((5000 ^ 0x2112) >> 8), v[7] = (u8)(5000 ^ 0x2112);
    for (i32 i = 0; i < 16; i++) v[8 + i] = ip6[i] ^ m[4 + i];
    char out[64];
    T(p2p_stun_mapped(m, 44, id, out, sizeof out) && !strcmp(out, "[2001:db8::7]:5000"));
    id[0] ^= 1;
    T(!p2p_stun_mapped(m, 44, id, out, sizeof out));
    WSACleanup();
}

TEST(test_setup_name)
{
    T(install_is_setup_name(L"C:\\Users\\me\\Downloads\\rekodr-setup.exe"));
    T(install_is_setup_name(L"rekodr-setup.exe") && install_is_setup_name(L"D:\\Rekodr-Setup (1).exe"));
    T(!install_is_setup_name(L"C:\\Users\\me\\AppData\\Local\\Programs\\Rekodr\\rekodr.exe"));
    T(!install_is_setup_name(L"C:\\rekodr-setup\\rekodr.exe") && !install_is_setup_name(L"C:\\x\\rekodr.old.exe"));
    T(!install_is_setup_name(L"C:\\Users\\me\\AppData\\Local\\Rekodr\\update\\rekodr-0.3.0.exe"));
}

// A payload file as pack.ps1 writes it: compressed with LZMS when that's smaller, else stored
static void payload_add(FILE *f, const char *name, const void *data, i64 size)
{
    COMPRESSOR_HANDLE c = 0;
    CreateCompressor(COMPRESS_ALGORITHM_LZMS, 0, &c);
    u8 *packed = (u8 *)malloc((size_t)size + 65536);
    SIZE_T n = 0;
    bool shrunk = Compress(c, data, (SIZE_T)size, packed, (SIZE_T)size + 65536, &n) && (i64)n < size;
    CloseCompressor(c);
    u32 nl = (u32)strlen(name);
    i64 stored = shrunk ? (i64)n : size;
    fwrite(&nl, 4, 1, f);
    fwrite(name, 1, nl, f);
    fwrite(&size, 8, 1, f);
    fwrite(&stored, 8, 1, f);
    fwrite(shrunk ? packed : data, 1, (size_t)stored, f);
    free(packed);
}

// The trailer after the payload files: zeros to a multiple of 8, then where it starts, its bytes and the magic
static void payload_end(FILE *f, i64 start, i32 extra_zeros)
{
    i64 bytes = _ftelli64(f) - start;
    while ((_ftelli64(f) + 24) % 8) fputc(0, f);
    fwrite(&start, 8, 1, f);
    fwrite(&bytes, 8, 1, f);
    fwrite(SETUP_MAGIC, 1, 8, f);
    for (i32 i = 0; i < extra_zeros; i++) fputc(0, f); // a signing tool's padding
}

static bool file_is(const Path &p, const void *data, i64 size)
{
    FILE *f = _wfopen(p.s, L"rb");
    if (!f) return false;
    u8 *got = (u8 *)malloc((size_t)size + 1);
    i64 n = (i64)fread(got, 1, (size_t)size + 1, f);
    fclose(f);
    bool same = n == size && !memcmp(got, data, (size_t)size);
    free(got);
    return same;
}

// Uninstall's delete takes a whole tree, read-only files too, and counts the bytes for its bar; a link inside goes
// without what it points to, and a single file goes too.
TEST(test_install_delete_tree)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path dir = {}, out = {}, lone = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-test-deltree-%lu", temp, GetCurrentProcessId());
    swprintf(out.s, MAX_PATH, L"%srekodr-test-deltree-out-%lu", temp, GetCurrentProcessId());
    swprintf(lone.s, MAX_PATH, L"%srekodr-test-deltree-file-%lu", temp, GetCurrentProcessId());
    Path sub = path_join(dir, L"run01"), deep = path_join(sub, L"v"), ro = path_join(dir, L"ro.txt");
    T(CreateDirectoryW(dir.s, 0) && CreateDirectoryW(sub.s, 0) && CreateDirectoryW(deep.s, 0));
    T(CreateDirectoryW(out.s, 0));
    static u8 data[1000];
    FILE *f = _wfopen(path_join(deep, L"seg.mkv").s, L"wb");
    fwrite(data, 1, sizeof data, f);
    fclose(f);
    f = _wfopen(ro.s, L"wb");
    fwrite(data, 1, 10, f);
    fclose(f);
    SetFileAttributesW(ro.s, FILE_ATTRIBUTE_READONLY);
    Path kept = path_join(out, L"keep.txt");
    f = _wfopen(kept.s, L"wb");
    fwrite(data, 1, 7, f);
    fclose(f);
    bool linked = CreateSymbolicLinkW(path_join(dir, L"link").s, out.s,
                                      SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) != 0;
    f = _wfopen(lone.s, L"wb");
    fwrite(data, 1, 3, f);
    fclose(f);

    i64 before = g_install_deleted;
    install_delete_now(dir.s);
    T(GetFileAttributesW(dir.s) == INVALID_FILE_ATTRIBUTES);
    T(g_install_deleted - before == 1010);
    if (linked) T(GetFileAttributesW(kept.s) != INVALID_FILE_ATTRIBUTES);
    install_delete_now(lone.s);
    T(GetFileAttributesW(lone.s) == INVALID_FILE_ATTRIBUTES);
    install_delete_now(out.s);
    T(GetFileAttributesW(out.s) == INVALID_FILE_ATTRIBUTES);
}

// An old buffer's files are deleted, and the folder goes on the done page's list when one of them can't be
TEST(test_install_old_buffer_left)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-test-oldbuf-%lu", temp, GetCurrentProcessId());
    Path run = path_join(path_join(dir, L"video"), L"run01"), seg = path_join(run, L"v_00000.mkv");
    T(SHCreateDirectoryExW(0, run.s, 0) == ERROR_SUCCESS);
    static const wchar_t *const names[] = {L"v_00000.mkv", L"v_00001.mkv", L"list.csv"};
    for (const wchar_t *name : names) {
        FILE *f = _wfopen(path_join(run, name).s, L"wb");
        fputs("x", f);
        fclose(f);
    }
    HANDLE held = CreateFileW(seg.s, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0); // no delete
    T(held != INVALID_HANDLE_VALUE);
    g_install_left_n = 0;
    install_old_buffers_delete(&dir, 1);
    T(g_install_left_n == 1 && !_wcsicmp(g_install_left[0].s, dir.s));
    T(GetFileAttributesW(seg.s) != INVALID_FILE_ATTRIBUTES);
    T(GetFileAttributesW(path_join(run, L"v_00001.mkv").s) == INVALID_FILE_ATTRIBUTES);
    CloseHandle(held);
    g_install_left_n = 0;
    install_old_buffers_delete(&dir, 1); // nothing held: all of it goes, and nothing is listed
    T(g_install_left_n == 0 && GetFileAttributesW(dir.s) == INVALID_FILE_ATTRIBUTES);
    install_delete_now(dir.s);
}

// At start the old FFmpeg download in local_dir\ffmpeg, the old FFmpeg logs and config_dir\player.txt go, and only
// they: the rest stays, and a link in the folder or in its place is removed without what it points to
TEST(test_install_old_files_delete)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path local = {}, out = {};
    swprintf(local.s, MAX_PATH, L"%srekodr-test-oldff-%lu", temp, GetCurrentProcessId());
    swprintf(out.s, MAX_PATH, L"%srekodr-test-oldff-out-%lu", temp, GetCurrentProcessId());
    Path ff = path_join(local, L"ffmpeg"), bin = path_join(path_join(ff, L"ffmpeg-8.1.1-full_build-shared"), L"bin");
    T(SHCreateDirectoryExW(0, bin.s, 0) == ERROR_SUCCESS && CreateDirectoryW(out.s, 0));
    auto put = [](const Path &p) {
        FILE *f = _wfopen(p.s, L"wb");
        fputs("x", f);
        fclose(f);
    };
    Path exe = path_join(bin, L"ffmpeg.exe"), mine = path_join(local, L"saved.tsv"), kept = path_join(out, L"keep.txt");
    Path logs[3] = {path_join(local, L"ffmpeg-video.log"), path_join(local, L"ffmpeg-cam.log"),
                    path_join(out, L"player.txt")};
    put(exe), put(mine), put(kept);
    for (const Path &l : logs) put(l);
    const DWORD link = SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    bool linked = CreateSymbolicLinkW(path_join(ff, L"out").s, out.s, link) != 0;

    install_old_files_delete(local, out);
    T(GetFileAttributesW(ff.s) == INVALID_FILE_ATTRIBUTES);
    for (const Path &l : logs) T(GetFileAttributesW(l.s) == INVALID_FILE_ATTRIBUTES);
    T(GetFileAttributesW(mine.s) != INVALID_FILE_ATTRIBUTES && GetFileAttributesW(kept.s) != INVALID_FILE_ATTRIBUTES);
    install_old_files_delete(local, out); // none: nothing happens

    // A link where the folder was: the link goes, what it points to stays
    if (linked && CreateSymbolicLinkW(ff.s, out.s, link)) {
        install_old_files_delete(local, out);
        T(GetFileAttributesW(ff.s) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(kept.s) != INVALID_FILE_ATTRIBUTES);
    }
    install_delete_now(local.s);
    install_delete_now(out.s);
}

// The setup's payload unpacks into a version folder: big files compressed, small ones stored, subfolders made; a
// setup without one, a damaged one or a name leaving the folder unpacks nothing. Version folders are tidied.
TEST(test_setup_payload)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path dir = {}, setup = {}, bare = {}, evil = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-payload-%lu", temp, GetCurrentProcessId());
    install_delete_now(dir.s);
    CreateDirectoryW(dir.s, 0);
    setup = path_join(dir, L"rekodr-setup.exe");
    bare = path_join(dir, L"bare.exe");
    evil = path_join(dir, L"evil.exe");
    static u8 big[300000];
    for (i32 i = 0; i < COUNT(big); i++) big[i] = (u8)(i % 251 ^ i / 997);
    const char json[] = "{\"Name\":\"Rekodr\"}";

    FILE *f = _wfopen(setup.s, L"wb");
    fwrite("MZ not really an image", 1, 22, f);
    i64 start = _ftelli64(f);
    payload_add(f, "avcodec-63.dll", big, sizeof big);
    payload_add(f, "streamdeck/dev.calvbot.rekodr.sdPlugin/manifest.json", json, sizeof json - 1);
    payload_end(f, start, 5);
    fclose(f);
    f = _wfopen(bare.s, L"wb");
    fwrite("MZ just the exe", 1, 15, f);
    fclose(f);
    f = _wfopen(evil.s, L"wb");
    fwrite("MZ", 1, 2, f);
    start = 2;
    payload_add(f, "..\\outside.txt", json, sizeof json - 1);
    payload_end(f, start, 0);
    fclose(f);

    HANDLE h = CreateFileW(setup.s, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    i64 s = 0, n = 0;
    T(setup_payload(h, &s, &n) && s == 22);
    CloseHandle(h);

    char err[512] = {};
    T(setup_unpack(setup.s, dir.s, "0.4.0", err, sizeof err));
    Path v = path_join(dir, L"0.4.0");
    T(file_is(path_join(v, L"avcodec-63.dll"), big, sizeof big));
    T(file_is(path_join(v, L"streamdeck\\dev.calvbot.rekodr.sdPlugin\\manifest.json"), json, sizeof json - 1));
    T(GetFileAttributesW(path_join(dir, L"0.4.0.part").s) == INVALID_FILE_ATTRIBUTES);
    // Again over the same version: replaced, not added to
    put_file(path_join(v, L"stale.txt"), "x");
    T(setup_unpack(setup.s, dir.s, "0.4.0", err, sizeof err));
    T(GetFileAttributesW(path_join(v, L"stale.txt").s) == INVALID_FILE_ATTRIBUTES);

    T(!setup_unpack(bare.s, dir.s, "0.4.1", err, sizeof err) && strstr(err, "no FFmpeg"));
    T(!setup_unpack(evil.s, dir.s, "0.4.2", err, sizeof err) && strstr(err, "damaged"));
    T(GetFileAttributesW(path_join(dir, L"outside.txt").s) == INVALID_FILE_ATTRIBUTES);
    T(GetFileAttributesW(path_join(dir, L"0.4.1").s) == INVALID_FILE_ATTRIBUTES);
    T(GetFileAttributesW(path_join(dir, L"0.4.2.part").s) == INVALID_FILE_ATTRIBUTES);
    // Damaged: cut short inside the first file
    f = _wfopen(evil.s, L"wb");
    FILE *in = _wfopen(setup.s, L"rb");
    static u8 head[100];
    fread(head, 1, sizeof head, in);
    fclose(in);
    fwrite(head, 1, sizeof head, f);
    payload_end(f, 22, 0);
    fclose(f);
    T(!setup_unpack(evil.s, dir.s, "0.4.3", err, sizeof err) && strstr(err, "damaged"));

    bool part = false;
    T(setup_version_name(L"0.3.1", &part) && !part && setup_version_name(L"0.10.2.part", &part) && part);
    T(!setup_version_name(L"streamdeck", &part) && !setup_version_name(L".1", &part) && !setup_version_name(L"0.3a", &part));
    static const wchar_t *const MADE[] = {L"0.3.0", L"0.3.9", L"0.10.0", L"0.5.0.part", L"keep-me"};
    for (const wchar_t *d : MADE) CreateDirectoryW(path_join(dir, d).s, 0);
    // At start: older ones and half-unpacked ones go, newer ones (an update not swapped in yet) stay
    setup_versions_tidy(dir.s, "0.4.0", true);
    T(GetFileAttributesW(path_join(dir, L"0.3.0").s) == INVALID_FILE_ATTRIBUTES);
    T(GetFileAttributesW(path_join(dir, L"0.3.9").s) == INVALID_FILE_ATTRIBUTES);
    T(GetFileAttributesW(path_join(dir, L"0.5.0.part").s) == INVALID_FILE_ATTRIBUTES);
    T(GetFileAttributesW(path_join(dir, L"0.10.0").s) != INVALID_FILE_ATTRIBUTES);
    T(GetFileAttributesW(path_join(dir, L"0.4.0").s) != INVALID_FILE_ATTRIBUTES);
    // An install keeps only its own; an uninstall none; other folders are never touched
    setup_versions_tidy(dir.s, "0.4.0", false);
    T(GetFileAttributesW(path_join(dir, L"0.10.0").s) == INVALID_FILE_ATTRIBUTES);
    T(GetFileAttributesW(path_join(dir, L"0.4.0").s) != INVALID_FILE_ATTRIBUTES);
    setup_versions_tidy(dir.s, "", false);
    T(GetFileAttributesW(path_join(dir, L"0.4.0").s) == INVALID_FILE_ATTRIBUTES);
    T(GetFileAttributesW(path_join(dir, L"keep-me").s) != INVALID_FILE_ATTRIBUTES);
    install_delete_now(dir.s);
}

static Path g_now[64];
static i32 g_now_n;
static void record_now(const wchar_t *p)
{
    if (g_now_n < COUNT(g_now)) wcscpy_s(g_now[g_now_n++].s, p);
}
static bool was_in(const Path *list, i32 n, const Path &p)
{
    for (i32 i = 0; i < n; i++)
        if (!_wcsicmp(list[i].s, p.s)) return true;
    return false;
}
static bool was_now(const Path &p) { return was_in(g_now, g_now_n, p); }
static i32 item_part(const InstallItem *items, i32 n, const Path &p)
{
    for (i32 i = 0; i < n; i++)
        if (!_wcsicmp(items[i].path.s, p.s)) return items[i].part;
    return -1;
}

// Uninstall: the caches always go; the settings stay and the buffer goes, unless the player chooses; the library is
// never touched
TEST(test_uninstall_parts)
{
    char t[512];
    bool def[PARTS];
    install_keep_defaults(def);
    T(def[PART_SETTINGS] && !def[PART_BUFFER]);
    install_keep_text(def, t, sizeof t);
    T(!strcmp(t, "Your settings are kept; your replay buffer is deleted."));
    bool all[PARTS] = {true, true, true}, none[PARTS] = {}, buffer_only[PARTS] = {false, false, true};
    install_keep_text(all, t, sizeof t);
    T(!strcmp(t, "Your settings and replay buffer are kept."));
    install_keep_text(none, t, sizeof t);
    T(!strcmp(t, "Your settings and replay buffer are deleted."));
    install_keep_text(buffer_only, t, sizeof t);
    T(!strcmp(t, "Your replay buffer is kept; your settings are deleted."));
    install_done_text(all, false, t, sizeof t);
    T(!strcmp(t, "Your settings and replay buffer are kept. Your clips, sessions and footage are kept. Installing "
                 APP_NAME " again picks up what was kept."));
    install_done_text(all, true, t, sizeof t);
    T(strstr(t, " again picks up what was kept. Your shared links keep working. To remove everything from "
                "Cloudflare, use Options > Integrations > Cloudflare > Advanced > Remove before uninstalling.") != 0);
    install_done_text(none, false, t, sizeof t);
    T(strstr(t, "Your settings and replay buffer are deleted. Your clips, sessions and footage are kept.") == t);
    static InstallView v;
    v = {};
    v.bytes[PART_BUFFER] = 4200000000LL;
    v.bytes[PART_SETTINGS] = 300;
    install_size_text(v, PART_BUFFER, t, sizeof t);
    T(!strcmp(t, "..."));
    v.sized = 1;
    install_size_text(v, PART_BUFFER, t, sizeof t);
    T(!strcmp(t, "4.2 GB"));
    install_size_text(v, PART_SETTINGS, t, sizeof t);
    T(!strcmp(t, "Under 1 MB"));
    install_size_text(v, PART_CACHE, t, sizeof t);
    T(!strcmp(t, "Empty"));

    InstallPlace p = {};
    p.test = true;
    SetEnvironmentVariableW(L"REKODR_INSTALL_ANSWER", L"no,yes");
    T(install_scripted(p));
    T(install_box(p, "q1", MB_YESNO) == IDNO);
    T(install_box(p, "q2", MB_YESNO) == IDYES);
    T(install_box(p, "done", MB_OK) == IDYES); // the last answer repeats
    SetEnvironmentVariableW(L"REKODR_INSTALL_ANSWER", 0);
    T(!install_scripted(p));

    T(install_library_file(L"sessions.txt") && install_library_file(L"markers.tsv.bak2") && install_library_file(L"names.txt"));
    T(install_library_file(L"games.txt") && install_library_file(L"folders.txt"));
    T(!install_library_file(L"settings.txt") && !install_library_file(L"markers.tsvx") && !install_library_file(L"stats.txt"));
    T(!install_library_file(L"custom_games.txt") && !install_library_file(L"player.txt"));

    // A Rekodr's folders in a temp folder: the buffer inside the local folder, as when REKODR_HOME isn't set
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-uninstall-%u", temp, GetCurrentProcessId());
    static Paths paths;
    static Config c;
    paths = {};
    paths.config_dir = path_join(root, L"config");
    paths.local_dir = path_join(root, L"local");
    paths.share_dir = path_join(root, L"share");
    paths.link_dir = path_join(root, L"link");
    c.save_dir = path_join(root, L"save");
    c.buffer_dir = path_join(paths.local_dir, L"buffer");
    Path clips = path_join(c.save_dir, L"Clips"), year = path_join(clips, L"2026"), data = save_data_dir(c.save_dir);
    Path thumbs = path_join(paths.local_dir, L"thumbs"), layers = path_join(paths.local_dir, L"layers");
    const Path *dirs[] = {&root, &paths.config_dir, &paths.local_dir, &c.save_dir, &clips, &year, &data, &thumbs, &layers, &c.buffer_dir};
    for (const Path *d : dirs) CreateDirectoryW(d->s, 0);
    Path settings = path_join(paths.config_dir, L"settings.txt"), comments = path_join(paths.config_dir, L"comments.txt");
    Path sessions = path_join(paths.local_dir, L"sessions.txt"), markers = path_join(paths.local_dir, L"markers.tsv");
    Path log = path_join(paths.local_dir, L"rekodr-native.log"), thumb = path_join(thumbs, L"a.jpg");
    Path chunk = path_join(c.buffer_dir, L"0001.ts"), layer = path_join(layers, L"a.tsv");
    Path clip = path_join(year, L"a.mp4"), other = path_join(clips, L"mine.txt"), datum = path_join(data, L"a.txt");
    put_file(settings, "123");
    put_file(comments, "12");
    put_file(sessions, "1234");
    put_file(markers, "1");
    put_file(log, "12345");
    put_file(thumb, "123456");
    put_file(chunk, "1234567890");
    put_file(layer, "12");
    put_file(clip, "1234567");
    put_file(other, "1");
    put_file(datum, "123");

    static InstallItem items[INSTALL_ITEMS];
    i32 n = install_items(paths, c, items, INSTALL_ITEMS);
    T(item_part(items, n, year) == -1 && item_part(items, n, data) == -1); // the library never
    T(item_part(items, n, sessions) == -1 && item_part(items, n, markers) == -1 && item_part(items, n, comments) == -1);
    T(item_part(items, n, settings) == PART_SETTINGS);
    T(item_part(items, n, c.buffer_dir) == PART_BUFFER && item_part(items, n, layers) == PART_BUFFER);
    T(item_part(items, n, thumbs) == PART_CACHE && item_part(items, n, log) == PART_CACHE);
    T(item_part(items, n, other) == -1 && item_part(items, n, clips) == -1); // only Rekodr's own folders
    T(n > 0 && !_wcsicmp(items[n - 1].path.s, log.s)); // the log goes last
    i32 buffers = 0;
    for (i32 i = 0; i < n; i++) buffers += !_wcsicmp(items[i].path.s, c.buffer_dir.s);
    T(buffers == 1); // not again as a child of the local folder

    i64 bytes[PARTS];
    install_sizes(items, n, c.buffer_dir, bytes);
    T(bytes[PART_SETTINGS] == 3 && bytes[PART_BUFFER] == 12);
    T(bytes[PART_CACHE] == 5 + 6);

    g_now_n = 0;
    install_delete_parts(items, n, all, c.buffer_dir, record_now); // keep all: the caches go
    T(g_now_n == 2 && was_now(thumbs) && was_now(log));
    g_now_n = 0;
    install_delete_parts(items, n, none, c.buffer_dir, record_now);
    T(was_now(c.buffer_dir) && was_now(layers) && was_now(thumbs));
    T(!was_now(settings)); // settings_reset's
    T(!was_now(comments) && !was_now(year) && !was_now(data) && !was_now(sessions) && !was_now(other));
    g_now_n = 0;
    install_delete_parts(items, n, buffer_only, c.buffer_dir, record_now);
    T(!was_now(c.buffer_dir) && !was_now(layers) && was_now(thumbs));

    // The logs as they are once logging stops, a log begun after the list was made too; nothing else
    Path late = path_join(paths.config_dir, L"late.log");
    put_file(late, "1");
    g_now_n = 0;
    install_delete_logs(paths, record_now);
    T(g_now_n == 2 && was_now(late) && was_now(log));
    DeleteFileW(late.s);

    // A buffer kept inside a cache folder stays; all beside it goes
    Path inner = path_join(thumbs, L"buffer");
    CreateDirectoryW(inner.s, 0);
    g_now_n = 0;
    install_remove_but(thumbs, inner, record_now);
    T(g_now_n == 1 && was_now(thumb) && !was_now(inner) && !was_now(thumbs));
    g_now_n = 0;
    install_remove_but(thumbs, Path{}, record_now);
    T(g_now_n == 1 && was_now(thumbs));
    RemoveDirectoryW(inner.s);
    T(install_dir_bytes(c.buffer_dir) == 10 && install_dir_bytes(path_join(root, L"none")) == 0);

    // A test copy deletes only its own folders; a buffer some Rekodr records into stays, alone or in its folder
    T(install_never_delete(L"E:\\Rekodr\\buffer") && install_never_delete(L"C:\\Users\\me\\AppData\\Local\\Rekodr"));
    T(!install_never_delete(root.s) && !install_never_delete(c.buffer_dir.s));
    Path seg = path_join(c.buffer_dir, L"video\\r\\v_00000.mkv");
    SHCreateDirectoryExW(0, path_join(c.buffer_dir, L"video\\r").s, 0);
    put_file(seg, "12");
    HANDLE writing = CreateFileW(seg.s, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
    T(writing != INVALID_HANDLE_VALUE && install_never_delete(c.buffer_dir.s) && install_never_delete(paths.local_dir.s));
    install_delete_now(c.buffer_dir.s);
    install_delete_now(paths.local_dir.s);
    T(GetFileAttributesW(chunk.s) != INVALID_FILE_ATTRIBUTES && GetFileAttributesW(log.s) != INVALID_FILE_ATTRIBUTES);
    CloseHandle(writing);

    install_delete_now(c.buffer_dir.s);
    T(GetFileAttributesW(c.buffer_dir.s) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(log.s) != INVALID_FILE_ATTRIBUTES);
    install_delete_now(root.s);
    T(GetFileAttributesW(root.s) == INVALID_FILE_ATTRIBUTES);
}

// A settings reset (Options' Reset all settings, uninstall's Also remove my settings) deletes the settings, sign-ins
// and caches, and keeps the library: sessions.txt as it was, every session's buffer folder with its footage, and the
// files of names, games, folders, markers, comments and shares. Here the buffer is inside the settings folder.
// Options' reset keeps the privacy choices in kept.txt, which the next first run takes; uninstall's deletes it.
TEST(test_settings_reset)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-reset-%u", temp, GetCurrentProcessId());
    static Paths paths;
    static Config c;
    paths = {};
    c = {};
    paths.config_dir = path_join(root, L"config");
    paths.local_dir = path_join(root, L"local");
    paths.share_dir = path_join(root, L"share");
    paths.link_dir = path_join(root, L"link");
    c.save_dir = path_join(root, L"save");
    c.buffer_dir = path_join(paths.config_dir, L"buffer");
    Path old_buffer = path_join(root, L"old-buffer"), clips = path_join(c.save_dir, L"Clips\\2026");
    Path plugins = path_join(paths.config_dir, L"Plugins"), thumbs = path_join(paths.local_dir, L"thumbs");
    Path layers = path_join(paths.local_dir, L"layers");
    const Path *dirs[] = {&root, &paths.config_dir, &paths.local_dir, &paths.share_dir, &c.buffer_dir, &old_buffer,
                          &plugins, &thumbs, &layers};
    for (const Path *d : dirs) CreateDirectoryW(d->s, 0);
    SHCreateDirectoryExW(0, path_join(c.buffer_dir, L"video\\r").s, 0);
    SHCreateDirectoryExW(0, path_join(old_buffer, L"video\\r").s, 0);
    SHCreateDirectoryExW(0, clips.s, 0);
    Path seg = path_join(c.buffer_dir, L"video\\r\\v_00000.mkv"), old_seg = path_join(old_buffer, L"video\\r\\v_00000.mkv");
    char sessions_text[MAX_PATH * 6];
    snprintf(sessions_text, sizeof sessions_text, "session\t1\t%ls\nsession\t2\t%ls\n", c.buffer_dir.s, old_buffer.s);
    static const wchar_t *const KEPT[] = {L"games.txt", L"folders.txt", L"names.txt", L"comments.txt", L"shares.tsv",
                                          L"tags.txt", L"favourites.txt"};
    static const wchar_t *const LOCAL_KEPT[] = {L"markers.tsv", L"saved.tsv", L"made-shares.tsv", L"buffers.txt",
                                                L"rekodr-native.log"};
    static const wchar_t *const CLEARED[] = {L"settings.txt", L"player.txt", L"custom_games.txt", L"made-bucket.txt",
                                             L"pages.txt", L"worker.txt"};
    for (const wchar_t *f : KEPT) put_file(path_join(paths.config_dir, f), "kept");
    for (const wchar_t *f : LOCAL_KEPT) put_file(path_join(paths.local_dir, f), "kept");
    for (const wchar_t *f : CLEARED) put_file(path_join(paths.config_dir, f), "gone");
    Path sessions = path_join(paths.local_dir, L"sessions.txt");
    put_file(sessions, sessions_text);
    put_file(seg, "footage");
    put_file(old_seg, "footage");
    put_file(path_join(clips, L"a.mp4"), "clip");
    put_file(path_join(plugins, L"a.dll"), "gone");
    put_file(path_join(thumbs, L"a.jpg"), "gone");
    put_file(path_join(layers, L"a.tsv"), "kept");
    put_file(path_join(paths.local_dir, L"rust-binds.txt"), "gone");
    put_file(path_join(paths.share_dir, L"a.mp4"), "gone");

    static Path items[INSTALL_ITEMS];
    i32 n = settings_items(paths, items, INSTALL_ITEMS);
    auto listed = [&](const Path &p) { return was_in(items, n, p); };
    T(listed(path_join(paths.config_dir, L"settings.txt")) && listed(plugins) && listed(thumbs) && listed(paths.share_dir));
    T(!listed(sessions) && !listed(path_join(paths.config_dir, L"games.txt")) && !listed(layers));

    c.send_stats = false, c.send_crashes = true;
    settings_reset(paths, c, false, install_delete_now);
    auto here = [](const Path &p) { return GetFileAttributesW(p.s) != INVALID_FILE_ATTRIBUTES; };
    Path kept = path_join(paths.config_dir, L"kept.txt");
    T(here(kept));
    n = settings_items(paths, items, INSTALL_ITEMS);
    T(listed(kept)); // uninstall's reset deletes it
    static Config back;
    back = c; // not = {}: a second Config made on the stack overflows it
    back.send_stats = true, back.send_crashes = false;
    T(config_kept_read(&back, paths, false) && !back.send_stats && back.send_crashes && here(kept));
    back.send_stats = true, back.send_crashes = false;
    T(config_kept_read(&back, paths, true) && !back.send_stats && back.send_crashes && !here(kept));
    T(!config_kept_read(&back, paths, true));
    for (const wchar_t *f : CLEARED) T(!here(path_join(paths.config_dir, f)));
    T(!here(plugins) && !here(thumbs) && !here(paths.share_dir) && !here(path_join(paths.local_dir, L"rust-binds.txt")));
    for (const wchar_t *f : KEPT) T(here(path_join(paths.config_dir, f)));
    for (const wchar_t *f : LOCAL_KEPT) T(here(path_join(paths.local_dir, f)));
    char now[sizeof sessions_text] = "";
    FILE *f = _wfopen(sessions.s, L"rb");
    if (f) {
        now[fread(now, 1, sizeof now - 1, f)] = 0;
        fclose(f);
    }
    T(!strcmp(now, sessions_text)); // sessions.txt as it was, with each session's buffer
    T(here(seg) && here(old_seg) && here(path_join(clips, L"a.mp4")) && here(path_join(layers, L"a.tsv")));
    install_delete_now(root.s);
    T(!here(root));
}

// Before the first-run setup is answered nothing is counted or sent, even with every switch on and a service set.
// The service is a closed local port, so a failure here sends nothing anywhere.
TEST(test_telemetry_waits_for_setup)
{
    Config saved = g_app.config;
    char service[sizeof g_gamedb.service];
    str_set(service, g_gamedb.service);
    g_app.config.setup_done = false;
    g_app.config.send_stats = g_app.config.send_crashes = g_app.config.game_lookup = true;
    str_set(g_gamedb.service, "127.0.0.1:9");
    bool loaded = g_tel.loaded;
    telemetry_tick();
    T(g_tel.loaded == loaded);
    T(g_tel.settings_busy == 0 && g_tel.stats_busy == 0);
    T(!g_tel.settings_thread && !g_tel.stats_thread);
    g_app.config = saved;
    str_set(g_gamedb.service, service);
}

// The update check reads GitHub's release JSON: the rekodr-setup.exe asset among others, and the signature in an
// HTML comment with release notes before and after it. Signed with a key made here.
// The recorder role crashing (the 0.4.0 release gate's crash kill), in a home of its own with `record --test-source`:
// a test picture, nothing on screen captured. This process is main: it starts tests.exe as the recorder, kills it in
// the middle of a segment, and checks that the next one records within 3 s, that gaps.tsv has the gap and that a
// save across the kill decodes to its end. The sound's side waits for the audio to move into the recorder.
// Three deaths of the recorder within 2 minutes step the recording down a level; a settings change ends it
TEST(test_recorder_stepdown)
{
    g_sup = {};
    AcquireSRWLockExclusive(&g_rec.lock);
    g_rec.settings = {};
    str_set(g_rec.settings.codec.s, "h264");
    g_rec.settings.capture = CAPTURE_AUTO;
    g_rec.works[0] = (u8)(1 << VENDOR_NVENC | 1 << VENDOR_AMF | 1 << VENDOR_CPU);
    ReleaseSRWLockExclusive(&g_rec.lock);
    auto stepped = [] {
        RecSettings s = g_rec.settings;
        rec_step_down(&s, g_sup.stepdown, g_rec.works[0]);
        return s;
    };
    T(sup_died("ended", 0) == 1000 && sup_died("ended", 0) == 5000);
    T(g_sup.stepdown == 0);
    T(sup_died("ended", 0) == 30000 && g_sup.stepdown == SUP_STEP_DXGI);
    T(stepped().capture == CAPTURE_DXGI);
    T(sup_died("ended", 0) == 120000 && g_sup.stepdown == SUP_STEP_DXGI); // the count starts again after a step
    sup_died("ended", 0);
    sup_died("ended", 0);
    RecSettings s = stepped();
    T(g_sup.stepdown == SUP_STEP_ENCODER && !strcmp(s.encoder.s, "amf")); // the first GPU after the one in use
    // A recorder that ran calmly starts the backoff over
    T(sup_died("ended", SUP_CALM_MS) == 1000);
    recorder_stepdown_reset();
    T(g_sup.stepdown == 0 && stepped().capture == CAPTURE_AUTO);
    Event e;
    while (event_take(&e)) {}
    g_sup = {};
    g_rec.settings = {};
    memset(g_rec.works, 0, sizeof g_rec.works);
}

// A recorder that dies leaves a gap from where the newest run's video ends to the first frame of a newer run. The
// gap waits in gaps.pending, so a main started after the one that saw the death writes it.
TEST(test_recorder_gap)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-gap-%u", temp, GetCurrentProcessId());
    Path run1 = path_join(path_join(root, L"video"), L"20261206_090000_000");
    Path run2 = path_join(path_join(root, L"video"), L"20261206_090100_000");
    SHCreateDirectoryExW(0, run1.s, 0);
    put_file(path_join(run1, L"anchor.txt"), "1000000");
    put_file(path_join(run1, L"list.csv"), "v_00000.mkv,0.000000,2.000000\n");
    g_sup = {};
    AcquireSRWLockExclusive(&g_rec.lock);
    g_rec.settings = {};
    g_rec.settings.buffer_dir = root;
    ReleaseSRWLockExclusive(&g_rec.lock);
    // A run written long ago: no gap
    FILETIME old = {};
    SYSTEMTIME st = {2026, 1, 0, 1, 0, 0, 0, 0};
    SystemTimeToFileTime(&st, &old);
    auto age = [&](const Path &p, bool dir) {
        HANDLE h = CreateFileW(p.s, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING,
                               dir ? FILE_FLAG_BACKUP_SEMANTICS : 0, 0);
        SetFileTime(h, 0, 0, &old);
        CloseHandle(h);
    };
    age(path_join(run1, L"list.csv"), false);
    age(run1, true);
    sup_died("ended (0x00000009)", 0);
    T(g_sup.gap_from_us == 0);
    put_file(path_join(run1, L"list.csv"), "v_00000.mkv,0.000000,2.000000\n");
    sup_died("ended (0x00000009)", 0);
    T(g_sup.gap_from_us == 3000000 && !strcmp(g_sup.gap_after, "20261206_090000_000"));
    // A main started now picks the gap up
    g_sup = {};
    sup_gap_load();
    T(g_sup.gap_from_us == 3000000 && !strcmp(g_sup.gap_after, "20261206_090000_000") &&
      !strcmp(g_sup.gap_why, "ended (0x00000009)"));
    sup_gap_try(); // no newer run yet
    SHCreateDirectoryExW(0, run2.s, 0);
    sup_gap_try(); // the newer run has no frame yet
    T(g_sup.gap_from_us == 3000000);
    put_file(path_join(run2, L"anchor.txt"), "9000000");
    sup_gap_try();
    char *gaps = read_file(path_join(root, L"gaps.tsv").s, 0);
    T(gaps && !strcmp(gaps, "3000000\t9000000\tended (0x00000009)\n"));
    free(gaps);
    T(g_sup.gap_from_us == 0 && GetFileAttributesW(path_join(root, L"gaps.pending").s) == INVALID_FILE_ATTRIBUTES);
    Event e;
    while (event_take(&e)) {}
    g_sup = {};
    g_rec.settings = {};
    SHFILEOPSTRUCTW op = {};
    static wchar_t from[MAX_PATH + 2];
    memset(from, 0, sizeof from);
    wcscpy(from, root.s);
    op.wFunc = FO_DELETE;
    op.pFrom = from;
    op.fFlags = FOF_NO_UI;
    T(SHFileOperationW(&op) == 0);
}

// Where each stream of a file starts and ends, in seconds, from its packets' times: the video's in v, each audio
// stream's in a (at most `cap`, how many in *na). Nothing starts before 0: what's before it (an AAC encoder's
// priming, an edit list's cut) isn't played. False if it can't be read or has no video.
static bool test_stream_spans(const char *file, f64 v[2], f64 (*a)[2], i32 cap, i32 *na)
{
    *na = 0;
    AVFormatContext *f = 0;
    if (avformat_open_input(&f, file, 0, 0) < 0) return false;
    enum { MAX = 16 };
    f64 from[MAX], to[MAX];
    for (i32 i = 0; i < MAX; i++) from[i] = 1e18, to[i] = -1e18;
    AVPacket *pkt = av_packet_alloc();
    while (av_read_frame(f, pkt) >= 0) {
        i32 s = pkt->stream_index;
        i64 ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        if (s < MAX && ts != AV_NOPTS_VALUE) {
            f64 tb = av_q2d(f->streams[s]->time_base), t = ts * tb;
            if (t < from[s]) from[s] = t;
            if (t + pkt->duration * tb > to[s]) to[s] = t + pkt->duration * tb;
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    bool video = false;
    for (i32 s = 0; s < (i32)f->nb_streams && s < MAX; s++) {
        if (from[s] > to[s]) continue;
        if (from[s] < 0) from[s] = 0;
        AVMediaType type = f->streams[s]->codecpar->codec_type;
        if (type == AVMEDIA_TYPE_VIDEO && !video) v[0] = from[s], v[1] = to[s], video = true;
        else if (type == AVMEDIA_TYPE_AUDIO && *na < cap) a[*na][0] = from[s], a[*na][1] = to[s], ++*na;
    }
    avformat_close_input(&f);
    return video;
}

// The recorder follows the game in front itself, with main there or not: config.ini read again when main says so,
// the player's own pause from main's "pause" line, and with Games only a pause until a game is seen. A game seen
// gets its own recording settings; a step-down from main's "step" line applies on top. Main gone: the same, and in
// Games only the webcam's want goes off.
TEST(test_recorder_follows)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep_paths = g_app.paths;
    static Config keep_config;
    keep_config = g_app.config;
    bool keep_paused = g_rec.paused, keep_rp = g_app.recorder.paused, keep_up = g_rr.main_up;
    AcquireSRWLockShared(&g_rec.lock);
    static RecSettings keep_settings;
    keep_settings = g_rec.settings;
    ReleaseSRWLockShared(&g_rec.lock);
    Str64 keep_game = g_app.audio.game;
    u64 keep_window = g_app.audio.window;
    swprintf(g_app.paths.config_dir.s, MAX_PATH, L"%srekodr-tests-follow-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.config_dir.s, 0);
    g_app.paths.settings = path_join(g_app.paths.config_dir, L"settings.txt");
    // Games only, everything, everything with the player's pause; each with main there and with main gone
    for (i32 run = 0; run < 6; run++) {
        bool games = run % 3 == 0, user = run % 3 == 2, gone = run >= 3;
        g_app.config = keep_config;
        g_app.config.record_mode = games ? RECORD_GAMES : RECORD_ALL;
        g_app.config.fps = 60;
        AppInfo *a = config_app(&g_app.config, "rekodr-test-game.exe");
        T(a != 0);
        if (!a) break;
        a->category = CAT_GAME;
        a->rec.fps = 24;
        T(config_save(g_app.config, g_app.paths));
        g_app.config = keep_config; // what's read below comes from config.ini
        g_app.audio.game = {};
        g_app.audio.window = 0;
        g_rr.step = 0;
        g_rr.main_up = !gone;
        keep_set(KEEP_WAITING, games); // the watcher hasn't looked yet
        char pause_line[16];
        snprintf(pause_line, sizeof pause_line, "pause %d", user ? 1 : 0);
        rr_command(pause_line);
        rr_wndproc_body(0, gone ? WM_APP_MAIN_GONE : WM_APP_CONFIG, 0, 0);
        T(g_app.config.record_mode == (games ? RECORD_GAMES : RECORD_ALL) && g_app.config.fps == 60);
        rr_follow_pause();
        T(g_rec.paused == (games || user) && g_app.recorder.paused == (games || user));
        AcquireSRWLockShared(&g_rec.lock);
        T(g_rec.settings.fps == 60 && !g_rec.settings.game);
        ReleaseSRWLockShared(&g_rec.lock);
        // The watcher sees the test game in front
        keep_set(KEEP_WAITING, false);
        Event e = {};
        e.kind = EV_AUDIO;
        e.a = AE_GAME;
        str_set(e.text, "rekodr-test-game.exe\tC:\\games\\rekodr-test-game.exe");
        rr_follow_event(e);
        AcquireSRWLockShared(&g_rec.lock);
        RecSettings s = g_rec.settings;
        ReleaseSRWLockShared(&g_rec.lock);
        T(s.game && !strcmp(s.game_exe.s, "rekodr-test-game.exe") && s.fps == 24);
        T(g_rec.paused == user);
        // The game closes: the watcher waits again and Games only pauses, with main there or gone (no desktop)
        keep_set(KEEP_WAITING, games);
        rr_follow_pause();
        T(g_rec.paused == (games || user) && g_app.recorder.paused == (games || user));
        keep_set(KEEP_WAITING, false);
        rr_follow_pause();
        T(g_rec.paused == user);
        // A step-down from main
        g_rr.step = SUP_STEP_DXGI;
        rr_wndproc_body(0, WM_APP_CONFIG, 0, 0);
        AcquireSRWLockShared(&g_rec.lock);
        T(g_rec.settings.capture == CAPTURE_DXGI && g_rec.settings.fps == 24);
        ReleaseSRWLockShared(&g_rec.lock);
        if (gone) {
            rr_wndproc_body(0, WM_APP_MAIN_BACK, 0, 0);
            T(g_rr.main_up);
        }
    }
    g_rr.step = 0;
    keep_set(KEEP_WAITING, false);
    keep_set(KEEP_PAUSED, false);
    DeleteFileW(g_app.paths.settings.s);
    RemoveDirectoryW(g_app.paths.config_dir.s);
    T(!path_exists(g_app.paths.config_dir.s)); // nothing else was left in it
    AcquireSRWLockExclusive(&g_rec.lock);
    g_rec.settings = keep_settings;
    g_rec.paused = keep_paused;
    ReleaseSRWLockExclusive(&g_rec.lock);
    g_app.recorder.paused = keep_rp;
    g_rr.main_up = keep_up;
    g_app.audio.game = keep_game;
    g_app.audio.window = keep_window;
    g_app.config = keep_config;
    g_app.paths = keep_paths;
    audio_config_changed();
}

// The recorder's hotkeys and the pipe's commands: main runs them while it is up ("do"); while it is down the
// recorder runs only the saves. Main's side: "do" becomes a command, "clients" is what Integrations shows, "keys"
// goes out with the rest, and a state line for the clients goes to the recorder once until it reconnects.
TEST(test_recorder_commands)
{
    static Config keep_config;
    keep_config = g_app.config;
    bool keep_up = g_rr.main_up;
    RecLink keep_rr = g_rr.link, keep_sup = g_sup.link;
    // Two pipes stand in for the link: the recorder's end to main and main's end to the recorder
    wchar_t names[2][64];
    HANDLE far_end[2] = {};
    RecLink *links[2] = {&g_rr.link, &g_sup.link};
    for (i32 i = 0; i < 2; i++) {
        swprintf(names[i], 64, L"\\\\.\\pipe\\rekodr-tests-commands-%lu-%d", GetCurrentProcessId(), i);
        RecLink *l = links[i];
        *l = {};
        link_init(l);
        l->h = CreateNamedPipeW(names[i], PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_WAIT, 1,
                                65536, 65536, 0, 0);
        far_end[i] = CreateFileW(names[i], GENERIC_READ | GENERIC_WRITE, 0, 0, OPEN_EXISTING, 0, 0);
        T(l->h != INVALID_HANDLE_VALUE && far_end[i] != INVALID_HANDLE_VALUE);
    }
    // What came out of a link since the last look
    auto heard = [](HANDLE h, char *out, i32 cap) {
        i32 n = 0;
        out[0] = 0;
        for (i32 tries = 0; tries < 20; tries++) {
            DWORD avail = 0;
            if (!PeekNamedPipe(h, 0, 0, 0, &avail, 0)) break;
            if (!avail) {
                if (n) break;
                Sleep(10);
                continue;
            }
            DWORD got = 0;
            if (!ReadFile(h, out + n, (DWORD)((i32)avail < cap - 1 - n ? (i32)avail : cap - 1 - n), &got, 0)) break;
            n += (i32)got;
            out[n] = 0;
        }
        return out;
    };
    char text[4096];
    HWND hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, 0, 0, 0);
    T(hwnd != 0);
    g_app.config.hotkey_count = 3;
    g_app.config.hotkeys[0] = {};
    str_set(g_app.config.hotkeys[0].keys.s, "Alt+F7");
    str_set(g_app.config.hotkeys[0].action.s, "save 20s");
    g_app.config.hotkeys[1] = {};
    str_set(g_app.config.hotkeys[1].keys.s, "Ctrl+Alt+Shift+F23");
    str_set(g_app.config.hotkeys[1].action.s, "save 30s");
    str_set(g_app.config.hotkeys[1].hold.s, "mark");
    g_app.config.hotkeys[2] = {};
    str_set(g_app.config.hotkeys[2].keys.s, "Alt+F9");
    str_set(g_app.config.hotkeys[2].action.s, "timeline");

    // Main up: a tap, the timeline key and a client's command go to main as they are
    g_rr.main_up = true;
    rr_wndproc_body(hwnd, WM_HOTKEY, 1, 0);
    T(!strcmp(heard(far_end[0], text, sizeof text), "do hotkey\tsave 20s\n"));
    rr_wndproc_body(hwnd, WM_HOTKEY, 3, 0);
    T(!strcmp(heard(far_end[0], text, sizeof text), "do hotkey\tquick\n"));
    Event from_pipe = {};
    from_pipe.kind = EV_COMMAND;
    from_pipe.a = CMD_FROM_PIPE;
    str_set(from_pipe.text, "streamdeck\topen");
    rr_command_event(from_pipe);
    T(!strcmp(heard(far_end[0], text, sizeof text), "do pipe:streamdeck\topen\n"));
    Event from_line = {};
    from_line.kind = EV_COMMAND;
    from_line.a = CMD_FROM_MAIN_LINE;
    str_set(from_line.text, "save 10s");
    rr_command_event(from_line);
    T(!strcmp(heard(far_end[0], text, sizeof text), "do command-line\tsave 10s\n"));
    // A key with a hold action waits for its timer; let go (its keys aren't down), it is a tap
    rr_wndproc_body(hwnd, WM_HOTKEY, 2, 0);
    T(!heard(far_end[0], text, sizeof text)[0]);
    rr_wndproc_body(hwnd, WM_HOTKEY, 1, 0); // another press while that one is told apart: dropped
    rr_wndproc_body(hwnd, WM_TIMER, TIMER_HOLD, 0);
    T(!strcmp(heard(far_end[0], text, sizeof text), "do hotkey\tsave 30s\n"));
    T(g_hotkey_hold.index < 0);

    // Main down: nothing goes to main; anything but a save is dropped (a save that isn't one is only logged)
    g_rr.main_up = false;
    rr_run("open", "hotkey");
    rr_run("save nope", "hotkey");
    rr_wndproc_body(hwnd, WM_HOTKEY, 3, 0);
    T(!heard(far_end[0], text, sizeof text)[0]);

    // Who is on the pipe: told once main is up, again only when it changes
    g_rr.told_keys = g_rr.told_all = -1;
    rr_tell_clients();
    T(!heard(far_end[0], text, sizeof text)[0]);
    g_rr.main_up = true;
    rr_tell_clients();
    T(!strcmp(heard(far_end[0], text, sizeof text), "clients 0 0\n"));
    rr_tell_clients();
    T(!heard(far_end[0], text, sizeof text)[0]);

    // Main drops the hotkeys while Options takes one's keys, and the recorder follows
    char keys_line[16] = "keys 0";
    rr_command(keys_line);
    T(g_rr.keys_off == 1);
    str_set(keys_line, "keys 1");
    rr_command(keys_line);
    T(g_rr.keys_off == 0);

    // Main's side
    char line[64] = "do hotkey\tsave 20s";
    LONG beat = 0;
    u64 moved = 0;
    sup_line(line, &beat, &moved);
    bool found = false;
    for (Event e; event_take(&e);)
        found |= e.kind == EV_COMMAND && e.a == CMD_FROM_RECORDER && !strcmp(e.text, "hotkey\tsave 20s");
    T(found);
    str_set(line, "clients 1 3");
    sup_line(line, &beat, &moved);
    T(pipe_clients("streamdeck") == 1 && pipe_clients(0) == 3);
    recorder_hotkeys(false);
    sup_push(true);
    T(strstr(heard(far_end[1], text, sizeof text), "keys 0\n") != 0);
    recorder_hotkeys(true);
    sup_push(false);
    T(!strcmp(heard(far_end[1], text, sizeof text), "keys 1\n"));
    // Main's marker changes go in order, and wait while no recorder takes them; the command line's mark goes as is
    {
        HANDLE h = g_sup.link.h;
        g_sup.link.h = 0;
        sup_marker_tell("marker add 1\t\tone");
        sup_marker_tell("marker colour 1\tred\t");
        sup_push(false);
        g_sup.link.h = h;
        T(!heard(far_end[1], text, sizeof text)[0] && g_sup_tell.count == 2);
        sup_push(false);
        T(!strcmp(heard(far_end[1], text, sizeof text), "marker add 1\t\tone\nmarker colour 1\tred\t\n"));
        T(g_sup_tell.count == 0);
        recorder_mark("red");
        T(!strcmp(heard(far_end[1], text, sizeof text), "run mark red\n"));
        // With no recorder, main makes a plain mark itself and it waits in the queue; `ask` is dropped
        KeepState keep_before = g_keep;
        g_keep = {};
        bool loaded = g_markers.loaded;
        i32 count = g_markers.count;
        g_markers.loaded = true;
        g_markers_tell = sup_marker_tell;
        bool sound = g_app.config.sounds[SOUND_MARKER].on;
        g_app.config.sounds[SOUND_MARKER].on = false;
        g_sup.link.h = 0;
        recorder_mark("blue while away");
        recorder_mark("ask");
        g_sup.link.h = h;
        T(g_sup_tell.count == 1 && strstr(g_sup_tell.lines[g_sup_tell.from], "\tblue\twhile away") &&
          !strncmp(g_sup_tell.lines[g_sup_tell.from], "marker add ", 11));
        sup_push(false);
        T(strstr(heard(far_end[1], text, sizeof text), "\tblue\twhile away\n") && g_sup_tell.count == 0);
        T(g_markers_unsent == 0 && g_markers_settle_ms > (i64)GetTickCount64());
        g_markers_tell = 0;
        g_markers_settle_ms = 0;
        g_app.config.sounds[SOUND_MARKER].on = sound;
        g_markers.loaded = loaded, g_markers.count = count;
        g_keep = keep_before;
    }
    // The recorder tells main each game's Auto markers state and Rust's binds, for Options: all when main comes,
    // then only what changed
    {
        LONG states[AMG_COUNT];
        for (i32 g = 0; g < AMG_COUNT; g++) states[g] = g_am.state[g], g_am.state[g] = AM_OFF;
        RustBindView views[RUST_BIND_COUNT];
        memcpy(views, g_rust_view, sizeof views);
        bool live = g_rr.au_live;
        g_rr.au_live = true;
        g_rr.am_told_any = g_rr.rust_told_any = false;
        g_am.state[AMG_CS2] = AM_READY;
        rr_tell_am();
        const char *h = heard(far_end[0], text, sizeof text);
        T(!strncmp(h, "am ", 3) && strstr(h, "\nrustbind 0 ") && strstr(h, "\nrustbind 1 "));
        rr_tell_am();
        T(!heard(far_end[0], text, sizeof text)[0]);
        g_am.state[AMG_CS2] = AM_NOT_FOUND;
        rr_tell_am();
        h = heard(far_end[0], text, sizeof text);
        T(!strncmp(h, "am ", 3) && !strstr(h, "rustbind"));
        char am[256];
        str_set(am, h);
        am[strcspn(am, "\n")] = 0;
        for (i32 g = 0; g < AMG_COUNT; g++) g_am.state[g] = AM_OFF;
        sup_line(am, &beat, &moved);
        T(g_am.state[AMG_CS2] == AM_NOT_FOUND && g_am.state[AMG_DOTA2] == AM_OFF);
        char bind[128] = "rustbind 1 2\tf15\tbind f15 \"x\"";
        sup_line(bind, &beat, &moved);
        RustBindView v;
        rust_bind_view(1, &v);
        T(v.show == 2 && !strcmp(v.key, "f15") && !strcmp(v.line, "bind f15 \"x\""));
        for (Event e; event_take(&e);) {}
        memcpy(g_rust_view, views, sizeof views);
        for (i32 g = 0; g < AMG_COUNT; g++) g_am.state[g] = states[g];
        g_rr.au_live = live;
    }
    const char *state = "{\"type\":\"state\",\"paused\":false}\n";
    pipe_send(state);
    T(!strcmp(heard(far_end[1], text, sizeof text), "out {\"type\":\"state\",\"paused\":false}\n"));
    pipe_send(state); // the same state again: not sent
    T(!heard(far_end[1], text, sizeof text)[0]);
    pipe_state_resend();
    pipe_send(state);
    T(!strcmp(heard(far_end[1], text, sizeof text), "out {\"type\":\"state\",\"paused\":false}\n"));
    pipe_send("{\"type\":\"saved\",\"ok\":true}\n");
    T(!strcmp(heard(far_end[1], text, sizeof text), "out {\"type\":\"saved\",\"ok\":true}\n"));

    // The watcher's events: kept while main is down (an app heard once per exe), told afresh when it connects,
    // then sent as they come, with Games only's waiting before them
    {
        keep_set(KEEP_WAITING, false);
        g_rr.au_live = false;
        g_rr.stream_count = g_rr.heard_count = 0;
        g_rr.game = g_rr.window = {};
        g_rr.main_up = false;
        auto ev = [](i64 a, i64 b, const char *t) {
            Event e = {};
            e.kind = EV_AUDIO;
            e.a = a;
            e.b = b;
            str_set(e.text, t);
            return e;
        };
        rr_audio_event(ev(AE_STARTED, 5 | ((i64)AUDIO_APP << 32), "a.exe\tC:\\a.exe"));
        rr_audio_event(ev(AE_STARTED, 6 | ((i64)AUDIO_APP << 32), "b.exe\tC:\\b.exe"));
        rr_audio_event(ev(AE_STOPPED, 6, ""));
        rr_audio_event(ev(AE_HEARD, 100, "a.exe\tC:\\a.exe"));
        rr_audio_event(ev(AE_HEARD, 200, "c.exe\tC:\\c.exe"));
        rr_audio_event(ev(AE_HEARD, 300, "a.exe\tC:\\a.exe"));
        rr_audio_event(ev(AE_WINDOW, 0, ""));
        rr_audio_event(ev(AE_GAME, 42 | (1ll << 32) | (1ll << 33), "g.exe\tC:\\g.exe"));
        T(!heard(far_end[0], text, sizeof text)[0]);
        T(g_rr.stream_count == 1 && g_rr.heard_count == 2);
        g_rr.main_up = true;
        g_rr.au_reset = 0; // the pipe thread says when main connects
        rr_audio_replay();
        char want[1024];
        snprintf(want, sizeof want,
                 "wait 0\nau %d 0 \nau %d %lld a.exe\tC:\\a.exe\nau %d 0 \nau %d %lld g.exe\tC:\\g.exe\n"
                 "au %d 300 a.exe\tC:\\a.exe\nau %d 200 c.exe\tC:\\c.exe\n",
                 AE_RESET, AE_STARTED, 5 | ((long long)AUDIO_APP << 32), AE_WINDOW, AE_GAME,
                 42 | (1ll << 33), AE_HEARD, AE_HEARD);
        heard(far_end[0], text, sizeof text);
        T(!strncmp(text, want, strlen(want)));
        T(g_rr.au_live && g_rr.heard_count == 0);
        // Live: sent at once, nothing queued; the waiting goes first
        keep_set(KEEP_WAITING, true);
        rr_audio_event(ev(AE_HEARD, 400, "d.exe\tC:\\d.exe"));
        snprintf(want, sizeof want, "wait 1\nau %d 400 d.exe\tC:\\d.exe\n", AE_HEARD);
        T(!strcmp(heard(far_end[0], text, sizeof text), want));
        T(g_rr.heard_count == 0);
        keep_set(KEEP_WAITING, false);
        rr_tell_wait();
        T(!strcmp(heard(far_end[0], text, sizeof text), "wait 0\n"));
        rr_wndproc_body(hwnd, WM_APP_MAIN_GONE, 0, 0);
        T(!g_rr.au_live);
        g_rr.main_up = true;

        // Main's side: "au" is the watcher's event, "wait" Games only's waiting
        for (Event drop; event_take(&drop);) {}
        snprintf(line, sizeof line, "au %d 123 a.exe\tC:\\a.exe", AE_HEARD);
        sup_line(line, &beat, &moved);
        Event got = {};
        T(event_take(&got) && got.kind == EV_AUDIO && got.a == AE_HEARD && got.b == 123 &&
          !strcmp(got.text, "a.exe\tC:\\a.exe"));
        str_set(line, "wait 1");
        sup_line(line, &beat, &moved);
        T(keep_waiting());
        str_set(line, "wait 0");
        sup_line(line, &beat, &moved);
        T(keep_on());
        // A reset empties main's streams. The recorder holds the app in front only with the Front window layer on,
        // and the same app told again while its line is held is not held twice
        Audio keep_audio = g_app.audio;
        AudioFront keep_front = g_front;
        g_app.audio.stream_count = 2;
        audio_on_event(ev(AE_RESET, 0, ""));
        T(g_app.audio.stream_count == 0);
        g_front = {};
        g_front.held = true;
        str_set(g_front.label, "Game");
        g_front.closed = layers_closed();
        g_front.offs = keep_offs();
        audio_front_on(ev(AE_FRONT, 8, "Game"));
        T(!g_front.told);
        g_front.held = false;
        bool fw = g_app.config.front_window;
        g_app.config.front_window = false;
        audio_front_on(ev(AE_FRONT, 9, "Game"));
        T(g_front.told && !strcmp(g_front.label, "Game") && !g_front.layer);
        g_app.config.front_window = fw;
        // Recording going off is counted, so a line it ended waits for the watcher's fresh AE_FRONT
        LONG offs = keep_offs();
        keep_set(KEEP_PAUSED, true);
        keep_set(KEEP_PAUSED, false);
        T(keep_offs() == offs + 1);
        g_app.audio = keep_audio;
        g_front = keep_front;
    }

    // A pipe client that has gone: the write to it fails at once, and the client is let go without a wait
    {
        bool had_event = g_pipe.write_done != 0;
        if (!had_event) g_pipe.write_done = CreateEventW(0, TRUE, FALSE, 0);
        wchar_t gone_name[64];
        swprintf(gone_name, 64, L"\\\\.\\pipe\\rekodr-tests-gone-%lu", GetCurrentProcessId());
        HANDLE srv = CreateNamedPipeW(gone_name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_WAIT,
                                      1, 8192, 8192, 0, 0);
        HANDLE cli = CreateFileW(gone_name, GENERIC_WRITE, 0, 0, OPEN_EXISTING, 0, 0);
        T(srv != INVALID_HANDLE_VALUE && cli != INVALID_HANDLE_VALUE);
        CloseHandle(cli);
        u64 t0 = GetTickCount64();
        pipe_write(srv, "{\"type\":\"saved\"}\n");
        T(GetTickCount64() - t0 < 1000);
        CloseHandle(srv);
        if (!had_event) {
            CloseHandle(g_pipe.write_done);
            g_pipe.write_done = 0;
        }
    }

    pipe_state_resend();
    g_pipe.seen_keys = g_pipe.seen_all = 0;
    for (i32 i = 0; i < 2; i++) {
        CloseHandle(far_end[i]);
        link_close(links[i]);
        CloseHandle(links[i]->rd_ev);
        CloseHandle(links[i]->wr_ev);
    }
    g_rr.link = keep_rr;
    g_sup.link = keep_sup;
    DestroyWindow(hwnd);
    g_rr.main_up = keep_up;
    g_app.config = keep_config;
}

TEST(test_recorder_crash)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_recorder_crash", "no ffmpeg");
        return;
    }
    wchar_t temp[MAX_PATH], home[MAX_PATH], old_home[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    swprintf(home, MAX_PATH, L"%srekodr-test-record-%u", temp, GetCurrentProcessId());
    bool had_home = GetEnvironmentVariableW(L"REKODR_HOME", old_home, MAX_PATH) > 0;
    SetEnvironmentVariableW(L"REKODR_HOME", home);
    static Paths saved_paths;
    static Config saved_config;
    saved_paths = g_app.paths;
    saved_config = g_app.config;
    paths_init(&g_app.paths);
    config_defaults(&g_app.config, g_app.paths);
    g_app.config.fps = 30;
    str_set(g_app.config.codec.s, "h264");
    str_set(g_app.config.encoder.s, "cpu");
    swprintf(g_app.config.save_dir.s, MAX_PATH, L"%s\\save", home);
    SHCreateDirectoryExW(0, g_app.config.buffer_dir.s, 0);
    // The encoders as found already: the recorder skips its test encodes
    g_rec.detected = true;
    for (i32 c = 0; c < CODEC_COUNT; c++) g_rec.works[c] = (u8)(1 << VENDOR_CPU);
    g_sup.test_source = true;
    recorder_start();

    // Main's loop, for the recorder's events: until `done` says so or `ms` pass
    auto pump = [](u32 ms, auto done) {
        u64 until = GetTickCount64() + ms;
        while (GetTickCount64() < until) {
            Event e;
            while (event_take(&e)) {
                if (e.kind == EV_RECORDER) recorder_on_event(e);
                else if (e.kind == EV_SAVE) save_on_event(e);
            }
            if (done()) return true;
            Sleep(50);
        }
        return false;
    };
    bool recording = pump(30000, [] { return g_app.recorder.recording; });
    T(recording);
    if (!recording) { // what the recorder said, and stop here
        char tail[4096];
        i32 n = diag_file_tail(path_join(g_app.paths.local_dir, L"record.log").s, 30, tail, sizeof tail);
        printf("test_recorder_crash: record.log ends:\n%.*s\n", n, tail);
        log_flush();
        n = diag_file_tail(g_log_path, 30, tail, sizeof tail);
        printf("test_recorder_crash: main's log ends:\n%.*s\n", n, tail);
    }
    char first_run[64];
    str_set(first_run, g_app.recorder.run.s);
    // A run's segments as listed so far: the kill comes once one is, into the next
    auto listed = [](const char *seg) {
        wchar_t wrun[64];
        utf8_to_wide(g_app.recorder.run.s, wrun, COUNT(wrun));
        Path dir = path_join(path_join(g_app.config.buffer_dir, L"video"), wrun);
        char *list = read_file(path_join(dir, L"list.csv").s, 0);
        bool found = list && strstr(list, seg);
        free(list);
        return found;
    };
    T(pump(10000, [&] { return listed("v_00000.mkv,"); }));
    Sleep(700);
    i64 killed_us = now_us();
    T(g_sup.process && TerminateProcess(g_sup.process, 9));
    T(pump(15000, [&] { return g_app.recorder.recording && strcmp(g_app.recorder.run.s, first_run); }));
    i64 again_us = sup_run_start_us(g_app.config.buffer_dir, g_app.recorder.run.s);
    printf("test_recorder_crash: recording again %.2f s after the kill\n", (again_us - killed_us) / 1e6);
    T(again_us > killed_us && again_us - killed_us <= 3000000);

    // gaps.tsv: from where the old run's video ends to the new run's first frame
    char *gaps = read_file(path_join(g_app.config.buffer_dir, L"gaps.tsv").s, 0);
    long long from = 0, to = 0;
    char why[64] = "";
    T(gaps && sscanf(gaps, "%lld\t%lld\t%63[^\n]", &from, &to, why) == 3);
    free(gaps);
    T(from <= killed_us && killed_us - from < 3000000 && to == again_us && strstr(why, "ended"));

    // A save across the kill: from before it to the end of the new run's first segment
    T(pump(10000, [&] { return listed("v_00000.mkv,"); }));
    u32 id = save_range(killed_us - 2000000, again_us + 1500000, SAVE_CLIP, "crash kill");
    T(id != 0);
    if (id) save_view(id)->quiet = true; // no sound or toast on the PC running the tests
    T(pump(60000, [&] { SaveJobView *v = save_view(id); return v && v->state >= SAVE_DONE; }));
    SaveJobView *v = save_view(id);
    T(v && v->state == SAVE_DONE);
    if (v && v->state != SAVE_DONE) printf("test_recorder_crash: the save failed: %s\n", v->error);
    // The name asked for is the game it's filed under, in the toast and in the tag the library reads
    T(v && !strcmp(v->game, "crash kill") && !v->game_exe[0]);
    if (v && v->state == SAVE_DONE) {
        static MediaProbe tags;
        Path made = {};
        char err[256];
        utf8_to_wide(v->path, made.s, COUNT(made.s));
        T(export_probe(made, &tags, err, sizeof err) && !strcmp(tags.genre, "crash kill"));
        wchar_t file[MAX_PATH], args[MAX_PATH + 64] = {};
        utf8_to_wide(v->path, file, MAX_PATH);
        static const char *const head[] = {"-hide_banner", "-v", "error", "-nostdin", "-xerror", "-i"};
        arg_list(args, COUNT(args), head, COUNT(head));
        cmd_arg(args, COUNT(args), file);
        static const char *const tail[] = {"-f", "null", "-"};
        arg_list(args, COUNT(args), tail, COUNT(tail));
        T(proc_run(ffmpeg.s, args, 60000, 0, 0) == 0);
        // The gap is cut from the picture, and every audio track is cut to match: each starts and ends within a
        // frame of the video
        f64 vs[2] = {}, as[8][2] = {};
        i32 na = 0;
        T(test_stream_spans(v->path, vs, as, 8, &na) && na >= 2);
        f64 frame = 1.0 / g_app.config.fps;
        for (i32 i = 0; i < na; i++) {
            bool lined = fabs(as[i][0] - vs[0]) <= frame && fabs(as[i][1] - vs[1]) <= frame;
            T(lined);
            if (!lined)
                printf("test_recorder_crash: audio %d runs %.3f-%.3f s, the video %.3f-%.3f s\n", i, as[i][0], as[i][1],
                       vs[0], vs[1]);
        }
    }

    // Rekodr killed mid-save: pending-saves.bin as the save left it while running (taken once it named its file,
    // put back after), and the clip it was making gone. At the next start the list is taken in before anything
    // queues, so a clip saved before the retry leaves it listed; then the clip is made again, with its name, under
    // the same file name, and the list is empty after. One whose file is there (the stop came after the rename) isn't
    // made again, and one cut short a second time is given up.
    {
        Path pend = pending_file();
        T(!g_pending_count && !path_exists(pend.s)); // the save above, done, isn't listed
        u32 again = save_range(killed_us - 2000000, again_us + 1500000, SAVE_CLIP, "crash kill");
        T(again != 0 && path_exists(pend.s));
        if (again) save_view(again)->quiet = true;
        T(pump(30000, [&] { SaveJobView *w = save_view(again); return w && w->path[0]; }));
        auto file_size = [&]() -> i64 {
            WIN32_FILE_ATTRIBUTE_DATA a;
            return GetFileAttributesExW(pend.s, GetFileExInfoStandard, &a) ? (i64)a.nFileSizeLow : -1;
        };
        char *left = 0;
        size_t left_n = 0;
        {
            FILE *r = _wfopen(pend.s, L"rb");
            if (r) {
                fseek(r, 0, SEEK_END);
                left_n = (size_t)ftell(r);
                fseek(r, 0, SEEK_SET);
                left = (char *)malloc(left_n);
                if (left && fread(left, 1, left_n, r) != left_n) left_n = 0;
                fclose(r);
            }
        }
        T(left && left_n == sizeof(u32) + sizeof(PendingSave));
        T(pump(60000, [&] { SaveJobView *w = save_view(again); return w && w->state >= SAVE_DONE; }));
        SaveJobView *w = save_view(again);
        T(w && w->state == SAVE_DONE && !path_exists(pend.s));
        Path made = {};
        if (w) utf8_to_wide(w->path, made.s, MAX_PATH);
        T(made.s[0] && DeleteFileW(made.s));
        auto put_back = [&] {
            FILE *o = _wfopen(pend.s, L"wb");
            if (o) fwrite(left, 1, left_n, o), fclose(o);
            pending_load();
        };
        put_back();
        T(g_pending_count == 1 && g_pending[0].id == 0 && file_size() == (i64)left_n);
        // A clip saved before the retry: both listed while it's made, the left one still after
        u32 early = save_range(killed_us - 2000000, again_us + 1500000, SAVE_CLIP, "crash early");
        if (early) save_view(early)->quiet = true;
        T(early && file_size() == (i64)(sizeof(u32) + 2 * sizeof(PendingSave)));
        T(pump(60000, [&] { SaveJobView *x = save_view(early); return x && x->state >= SAVE_DONE; }));
        T(file_size() == (i64)left_n);
        SaveJobView *ev = save_view(early);
        Path early_file = {};
        if (ev) utf8_to_wide(ev->path, early_file.s, MAX_PATH);
        T(ev && ev->state == SAVE_DONE && early_file.s[0] && DeleteFileW(early_file.s));
        T(saves_retry() == 1);
        u32 retried = g_app.saving.next_id;
        SaveJobView *rv = save_view(retried);
        T(rv && rv->kind == SAVE_CLIP && rv->from_us == killed_us - 2000000 && !strcmp(rv->name, "crash kill"));
        if (rv) rv->quiet = true;
        T(path_exists(pend.s)); // listed again while it's made, now as tried once
        T(pump(60000, [&] { SaveJobView *x = save_view(retried); return x && x->state >= SAVE_DONE; }));
        rv = save_view(retried);
        Path remade = {};
        if (rv) utf8_to_wide(rv->path, remade.s, MAX_PATH);
        T(rv && rv->state == SAVE_DONE && !_wcsicmp(made.s, remade.s));
        T(path_exists(made.s) && !path_exists(pend.s));
        // Stopped after the rename, before it was told done: its file is there, so it isn't made again (no "(2)")
        put_back();
        u32 before = g_app.saving.next_id;
        T(saves_retry() == 0 && g_app.saving.next_id == before && !path_exists(pend.s) && !g_pending_count);
        // Tried once and cut short again: given up (its file deleted once the after-save readers let go of it)
        T(pump(10000, [&] { return DeleteFileW(made.s) != 0; }));
        if (left_n == sizeof(u32) + sizeof(PendingSave)) ((PendingSave *)(left + sizeof(u32)))->tries = 1;
        put_back();
        T(saves_retry() == 0 && g_app.saving.next_id == before && !path_exists(pend.s) && !g_pending_count);
        T(!strncmp(g_pending_gave_up, "Couldn't save the clip from ", 28) &&
          strstr(g_pending_gave_up, ". It's still in the Timeline."));
        free(left);
    }

    // A recorder that hangs (suspended here) is ended after 5 s and a new one records
    str_set(first_run, g_app.recorder.run.s);
    typedef LONG(NTAPI * Suspend)(HANDLE);
    Suspend suspend = (Suspend)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSuspendProcess");
    T(suspend && suspend(g_sup.process) == 0);
    i64 hung_us = now_us();
    T(pump(30000, [&] { return g_app.recorder.recording && strcmp(g_app.recorder.run.s, first_run); }));
    gaps = read_file(path_join(g_app.config.buffer_dir, L"gaps.tsv").s, 0);
    const char *second = gaps ? strchr(gaps, '\n') : 0;
    T(second && sscanf(second + 1, "%lld\t%lld\t%63[^\n]", &from, &to, why) == 3);
    free(gaps);
    // its ffmpeg runs on until the recorder is ended, so the video can reach past the moment it hung
    T(from < to && to > hung_us + 5000000 && !strcmp(why, "stopped responding"));

    recorder_stop();
    T(WaitForSingleObject(g_sup.process, 0) == WAIT_OBJECT_0);
    save_stop();
    g_sup = {};
    g_rec.detected = false;
    g_app.paths = saved_paths;
    g_app.config = saved_config;
    test_home_creds_end(home);
    SetEnvironmentVariableW(L"REKODR_HOME", had_home ? old_home : 0);
    SHFILEOPSTRUCTW op = {};
    wchar_t dbl[MAX_PATH + 1] = {};
    wcscpy_s(dbl, home);
    op.wFunc = FO_DELETE;
    op.pFrom = dbl;
    op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}

// Quitting just as a recorder is started (the stop comes right after the spawn) ends that recorder too, and one left
// running without a main is asked to quit over its pipe by rec_end_left, as the uninstaller does. One serving the
// pipe from another install's exe is neither written to nor ended.
TEST(test_recorder_stop_while_starting)
{
    Path ffmpeg = {};
    if (!test_ffmpeg(&ffmpeg)) {
        test_skip("test_recorder_stop_while_starting", "no ffmpeg");
        return;
    }
    wchar_t temp[MAX_PATH], home[MAX_PATH], old_home[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    swprintf(home, MAX_PATH, L"%srekodr-test-recstop-%u", temp, GetCurrentProcessId());
    bool had_home = GetEnvironmentVariableW(L"REKODR_HOME", old_home, MAX_PATH) > 0;
    SetEnvironmentVariableW(L"REKODR_HOME", home);
    static Paths saved_paths;
    static Config saved_config;
    saved_paths = g_app.paths;
    saved_config = g_app.config;
    paths_init(&g_app.paths);
    config_defaults(&g_app.config, g_app.paths);
    g_app.config.fps = 30;
    str_set(g_app.config.codec.s, "h264");
    str_set(g_app.config.encoder.s, "cpu");
    SHCreateDirectoryExW(0, g_app.config.buffer_dir.s, 0);
    g_rec.detected = true;
    for (i32 c = 0; c < CODEC_COUNT; c++) g_rec.works[c] = (u8)(1 << VENDOR_CPU);

    g_sup.test_source = true;
    g_sup.spawned = [] { SetEvent(g_sup.stop); };
    recorder_start();
    T(WaitForSingleObject(g_sup.thread, 20000) == WAIT_OBJECT_0);
    T(g_sup.process && WaitForSingleObject(g_sup.process, 0) == WAIT_OBJECT_0);
    CloseHandle(g_sup.thread);
    CloseHandle(g_sup.stop);
    if (g_sup.process) CloseHandle(g_sup.process);

    g_sup = {};
    g_sup.test_source = true;
    T(sup_spawn());
    HANDLE left = g_sup.process;
    wchar_t name[64];
    rec_pipe_name(name, COUNT(name));
    u64 until = GetTickCount64() + 15000;
    while (!WaitNamedPipeW(name, 100) && GetTickCount64() < until) Sleep(50);
    Path self = {};
    GetModuleFileNameW(0, self.s, MAX_PATH);
    u64 asked = GetTickCount64();
    T(rec_end_left(self));
    T(GetTickCount64() - asked < 12000); // it quit when asked, not ended after the wait
    T(left && WaitForSingleObject(left, 0) == WAIT_OBJECT_0);
    T(rec_end_left(self)); // none left
    if (left) CloseHandle(left);

    // This process serves the pipe, as another install's recorder would: it gets nothing and lives on
    HANDLE other = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, 0);
    T(other != INVALID_HANDLE_VALUE);
    Path elsewhere = {};
    wcscpy_s(elsewhere.s, L"C:\\Elsewhere\\Rekodr\\rekodr.exe");
    T(!rec_end_left(elsewhere));
    DWORD waiting = 1;
    T(!PeekNamedPipe(other, 0, 0, 0, &waiting, 0) && GetLastError() == ERROR_BROKEN_PIPE); // it hung up, unwritten
    CloseHandle(other);

    g_sup = {};
    g_rec.detected = false;
    g_app.paths = saved_paths;
    g_app.config = saved_config;
    test_home_creds_end(home);
    SetEnvironmentVariableW(L"REKODR_HOME", had_home ? old_home : 0);
    SHFILEOPSTRUCTW op = {};
    wchar_t dbl[MAX_PATH + 1] = {};
    wcscpy_s(dbl, home);
    op.wFunc = FO_DELETE;
    op.pFrom = dbl;
    op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}

TEST(test_update_release)
{
    BCRYPT_ALG_HANDLE alg = 0;
    BCRYPT_KEY_HANDLE k = 0;
    struct { BCRYPT_ECCKEY_BLOB head; u8 xy[64]; } pub = {};
    ULONG got = 0;
    T(BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, 0, 0)));
    T(BCRYPT_SUCCESS(BCryptGenerateKeyPair(alg, &k, 256, 0)) && BCRYPT_SUCCESS(BCryptFinalizeKeyPair(k, 0)));
    T(BCRYPT_SUCCESS(BCryptExportKey(k, 0, BCRYPT_ECCPUBLIC_BLOB, (PUCHAR)&pub, sizeof pub, &got, 0)));
    const char *url = "https://github.com/CalvBot/Rekodr/releases/download/v9.1.0/rekodr-setup.exe";
    const char *sha = "e034a6181a5ca14e8b67a4fbfac79294a5abc30e24d45a029a7d1fd9389a34cf";
    char text[400], sig[129] = {};
    snprintf(text, sizeof text, "version 9.1.0\nurl %s\nsize 13859840\nsha256 %s\n", url, sha);
    u8 digest[32], s[64];
    T(sha256(text, strlen(text), digest));
    T(BCRYPT_SUCCESS(BCryptSignHash(k, 0, digest, 32, s, 64, &got, 0)) && got == 64);
    for (i32 i = 0; i < 64; i++) snprintf(sig + i * 2, 3, "%02x", s[i]);
    BCryptDestroyKey(k);
    BCryptCloseAlgorithmProvider(alg, 0);

    // tag, size and digest as they are signed, or one of them changed
    auto release = [&](char *out, i32 cap, const char *tag, const char *size, const char *sign) {
        snprintf(out, cap,
                 "{\"url\":\"https://api.github.com/repos/CalvBot/Rekodr/releases/1\",\"tag_name\":\"%s\","
                 "\"name\":\"Rekodr 9.1.0\",\"assets\":[{\"name\":\"rekodr-9.1.0.pdb\",\"size\":5,"
                 "\"digest\":\"sha256:%s\",\"browser_download_url\":\"https://example.com/x.pdb\"},"
                 "{\"url\":\"https://api.github.com/x\",\"name\":\"rekodr-setup.exe\",\"uploader\":{\"name\":null,"
                 "\"login\":\"x\"},\"size\":%s,\"digest\":\"sha256:%s\",\"browser_download_url\":\"%s\"}],"
                 "\"body\":\"A better installer\\r\\nFixed audio bugs\\r\\n\\r\\n%s\\r\\nMore below\"}",
                 tag, sha, size, sha, url, sign);
    };
    char json[2048], comment[200];
    snprintf(comment, sizeof comment, "<!-- rekodr-sig %s -->", sig);
    UpdateManifest m;
    release(json, sizeof json, "v9.1.0", "13859840", comment);
    T(update_parse(json, (i64)strlen(json), pub.xy, &m));
    T(!strcmp(m.version, "9.1.0") && !strcmp(m.url, url) && m.size == 13859840 && !strcmp(m.sha256, sha));
    release(json, sizeof json, "v9.2.0", "13859840", comment);
    T(!update_parse(json, (i64)strlen(json), pub.xy, &m));
    release(json, sizeof json, "v9.1.0", "13859841", comment);
    T(!update_parse(json, (i64)strlen(json), pub.xy, &m));
    release(json, sizeof json, "v9.1.0", "13859840", "no signature");
    T(!update_parse(json, (i64)strlen(json), pub.xy, &m));
    u8 other[64];
    memcpy(other, pub.xy, 64);
    other[63] ^= 1;
    release(json, sizeof json, "v9.1.0", "13859840", comment);
    T(!update_parse(json, (i64)strlen(json), other, &m));
    const char *bare = "{\"tag_name\":\"v9.1.0\",\"assets\":[]}";
    T(!update_parse(bare, (i64)strlen(bare), pub.xy, &m));
    InterlockedExchange(&g_update.state, UPDATE_IDLE);
    g_update.error[0] = 0;
}

// update_signed's two refusals, version order, and a test copy's REKODR_UPDATE_KEY
TEST(test_update_signed)
{
    BCRYPT_ALG_HANDLE alg = 0;
    BCRYPT_KEY_HANDLE k = 0;
    struct { BCRYPT_ECCKEY_BLOB head; u8 xy[64]; } pub = {};
    ULONG got = 0;
    T(BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, 0, 0)));
    T(BCRYPT_SUCCESS(BCryptGenerateKeyPair(alg, &k, 256, 0)) && BCRYPT_SUCCESS(BCryptFinalizeKeyPair(k, 0)));
    T(BCRYPT_SUCCESS(BCryptExportKey(k, 0, BCRYPT_ECCPUBLIC_BLOB, (PUCHAR)&pub, sizeof pub, &got, 0)));
    const char *text = "version 9.1.0\nurl https://example.com/rekodr-setup.exe\n";
    u8 digest[32], s[64];
    char sig[129];
    T(sha256(text, strlen(text), digest));
    T(BCRYPT_SUCCESS(BCryptSignHash(k, 0, digest, 32, s, 64, &got, 0)) && got == 64);
    BCryptDestroyKey(k);
    BCryptCloseAlgorithmProvider(alg, 0);
    hex_of(s, 64, sig);

    T(update_signed(text, sig, pub.xy));
    T(!update_signed("version 9.1.1\n", sig, pub.xy) && strstr(g_update.error, "doesn't match"));
    sig[0] = sig[0] == '0' ? '1' : '0';
    T(!update_signed(text, sig, pub.xy) && strstr(g_update.error, "doesn't match"));
    T(!update_signed(text, "abc", pub.xy) && strstr(g_update.error, "isn't 128 hex digits"));
    sig[0] = 'z';
    T(!update_signed(text, sig, pub.xy) && strstr(g_update.error, "isn't 128 hex digits"));

    T(update_compare("1.2.10", "1.2.9") == 1);
    T(update_compare("1.2", "1.2.0") == 0);
    T(update_compare("0.9.1", "1.0.0") == -1);
    T(update_compare("1.0.0", "1.0.0") == 0);

    wchar_t old[160];
    DWORD had = GetEnvironmentVariableW(L"REKODR_UPDATE_KEY", old, COUNT(old));
    char hex[129];
    wchar_t whex[129];
    hex_of(pub.xy, 64, hex);
    for (i32 i = 0; i < 129; i++) whex[i] = (wchar_t)hex[i];
    u8 key[64];
    T(SetEnvironmentVariableW(L"REKODR_UPDATE_KEY", whex));
    T(update_key(key) && !memcmp(key, pub.xy, 64));
    T(SetEnvironmentVariableW(L"REKODR_UPDATE_KEY", L"zz"));
    T(!update_key(key) && strstr(g_update.error, "REKODR_UPDATE_KEY"));
    SetEnvironmentVariableW(L"REKODR_UPDATE_KEY", had && had < COUNT(old) ? old : 0);
    InterlockedExchange(&g_update.state, UPDATE_IDLE);
    g_update.error[0] = 0;
}

// The setup's clips folder on a drive, and which drives its page shows
TEST(test_setup_folder)
{
    Path def = {};
    wcscpy_s(def.s, L"C:\\Users\\me\\Videos\\Rekodr");
    T(!wcscmp(setup_folder_on(def, L'C').s, def.s) && !wcscmp(setup_folder_on(def, L'c').s, def.s));
    T(!wcscmp(setup_folder_on(def, L'D').s, L"D:\\Rekodr") && !wcscmp(setup_folder_on(def, L'e').s, L"E:\\Rekodr"));
    Path share = {};
    wcscpy_s(share.s, L"\\\\nas\\videos\\Rekodr"); // a default that is on no drive
    T(!wcscmp(setup_folder_on(share, L'C').s, L"C:\\Rekodr"));

    // The buffer is a folder in the save folder, C: too, unless the player put it somewhere else
    Path buf = {}, d_save = {}, e_save = {}, own = {};
    wcscpy_s(buf.s, L"C:\\Users\\me\\AppData\\Local\\Rekodr\\buffer");
    wcscpy_s(d_save.s, L"D:\\Rekodr");
    wcscpy_s(e_save.s, L"E:\\Games\\Footage");
    wcscpy_s(own.s, L"F:\\MyBuffer");
    T(!wcscmp(setup_buffer_for(def, d_save, buf, buf).s, L"D:\\Rekodr\\buffer"));
    T(!wcscmp(setup_buffer_for(d_save, e_save, path_join(d_save, L"buffer"), buf).s, L"E:\\Games\\Footage\\buffer"));
    T(!wcscmp(setup_buffer_for(d_save, def, path_join(d_save, L"buffer"), buf).s,
              L"C:\\Users\\me\\Videos\\Rekodr\\buffer")); // back on C: in the save folder there
    T(!wcscmp(setup_buffer_for(def, share, buf, buf).s, buf.s)); // a share: the fallback
    T(!wcscmp(config_buffer_in(d_save, g_app.paths).s, L"D:\\Rekodr\\buffer") &&
      !wcscmp(config_buffer_in(def, g_app.paths).s, L"C:\\Users\\me\\Videos\\Rekodr\\buffer") &&
      !wcscmp(config_buffer_in(share, g_app.paths).s, config_default_buffer_dir(g_app.paths).s));
    T(!wcscmp(setup_buffer_for(def, d_save, own, buf).s, own.s));                        // Options' own folder stays

    // A missing drive records into the default folder and keeps the setting; the drive coming back restores it
    static Config fc;
    fc = {};
    fc.buffer_dir = path_join(d_save, L"buffer");
    auto no_d = [](const Path &p) { return towupper(p.s[0]) != L'D'; };
    auto all = [](const Path &) { return true; };
    T(!config_buffer_follow(&fc, buf, all) && !fc.buffer_want.s[0]);
    T(config_buffer_follow(&fc, buf, no_d) && !wcscmp(fc.buffer_dir.s, buf.s) &&
      !wcscmp(fc.buffer_want.s, L"D:\\Rekodr\\buffer"));
    T(!config_buffer_follow(&fc, buf, no_d)); // still missing: nothing changes
    T(config_buffer_follow(&fc, buf, all) && !wcscmp(fc.buffer_dir.s, L"D:\\Rekodr\\buffer") && !fc.buffer_want.s[0]);

    // The buffer sized for its drive's free space, as on a first start; a share's free space isn't asked
    fc = {};
    fc.buffer_dir = share, fc.buffer_gb = 7, fc.min_free_gb = 3;
    T(!config_buffer_size_for_drive(&fc, fc.buffer_dir) && fc.buffer_gb == 7 && fc.min_free_gb == 3 &&
      !fc.buffer_by_size);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH); // a drive that is there
    swprintf(fc.buffer_dir.s, MAX_PATH, L"%c:\\Rekodr\\buffer", sys[0]);
    f32 want_gb, want_free;
    ULARGE_INTEGER sys_free;
    wchar_t sys_root[4] = {sys[0], L':', L'\\', 0};
    GetDiskFreeSpaceExW(sys_root, &sys_free, 0, 0);
    buffer_for_free((f64)sys_free.QuadPart / 1e9, &want_gb, &want_free);
    T(config_buffer_size_for_drive(&fc, fc.buffer_dir) && fc.buffer_by_size && fc.buffer_gb == want_gb);

    // The drives' grid: four a row at most, two at least, as many rows as they need
    i32 cols, rows;
    setup_drive_grid(1, &cols, &rows);
    T(cols == 2 && rows == 1);
    setup_drive_grid(4, &cols, &rows);
    T(cols == 4 && rows == 1);
    setup_drive_grid(5, &cols, &rows);
    T(cols == 4 && rows == 2);
    setup_drive_grid(12, &cols, &rows);
    T(cols == 4 && rows == 3);
    // The kind of the drive Windows is on: it is the PC's own, so never removable or network
    wchar_t win[MAX_PATH];
    GetWindowsDirectoryW(win, MAX_PATH);
    DriveKind wk = drive_kind(win[0]);
    T(wk != DRIVE_KIND_REMOVABLE && wk != DRIVE_KIND_NETWORK);
}

TEST(test_save_names)
{
    // 2026-11-15 21:04:05 local, whatever the time zone
    SYSTEMTIME lt = {2026, 11, 0, 15, 21, 4, 5, 0}, utc;
    TzSpecificLocalTimeToSystemTime(0, &lt, &utc);
    FILETIME ft;
    SystemTimeToFileTime(&utc, &ft);
    i64 us = ((((i64)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - 116444736000000000LL) / 10;
    char out[256];
    save_name_expand(SAVE_NAME_DEFAULT, "Overwatch", us, out, sizeof out);
    T(!strcmp(out, "Overwatch 11-15 21-04"));
    save_name_expand("{YY}{MM}{DD}_{hh}{mm}{ss} {game}", "Desktop", us, out, sizeof out);
    T(!strcmp(out, "261115_210405 Desktop"));
    save_name_expand("{game}: {hh}:{mm}?", "A/B", us, out, sizeof out);
    T(!strcmp(out, "AB 2104"));
    save_name_expand("{nope} {game}", "X", us, out, sizeof out);
    T(!strcmp(out, "{nope} X"));
    save_name_expand(":/?", "X", us, out, sizeof out);
    T(!strcmp(out, "X"));
}

// Clip page updates (workerupd.cpp): a release is read only when its fields are right and it is signed with the key
// it names; what's installed and what failed are kept per PC.
// A folder picked for Rekodr's things gets a Rekodr folder inside it, unless it is one
TEST(test_app_folder)
{
    auto in = [](const wchar_t *picked, const wchar_t *want) {
        Path p = {};
        wcscpy_s(p.s, picked);
        return !wcscmp(app_folder_in(p).s, want);
    };
    T(in(L"D:\\", L"D:\\Rekodr"));
    T(in(L"D:\\Videos", L"D:\\Videos\\Rekodr"));
    T(in(L"D:\\Videos\\", L"D:\\Videos\\Rekodr"));
    T(in(L"D:\\rekodr", L"D:\\rekodr"));
    T(in(L"E:\\Games\\Rekodr\\", L"E:\\Games\\Rekodr"));
    T(in(L"\\\\nas\\clips", L"\\\\nas\\clips\\Rekodr"));
}

// Picking the buffer's folder: a Rekodr\buffer folder inside it, unless it is a buffer folder already
TEST(test_buffer_folder)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-bufpick-%u", temp, GetCurrentProcessId());
    Path old = path_join(root, L"Old");
    SHCreateDirectoryExW(0, path_join(old, L"video").s, 0);
    auto in = [](const wchar_t *picked, const wchar_t *want) {
        Path p = {};
        wcscpy_s(p.s, picked);
        return !wcscmp(buffer_folder_in(p).s, want);
    };
    T(in(L"D:\\", L"D:\\Rekodr\\buffer"));
    T(in(L"D:\\Videos\\", L"D:\\Videos\\Rekodr\\buffer"));
    T(in(L"D:\\Rekodr", L"D:\\Rekodr\\buffer"));
    T(in(L"D:\\Stuff\\Buffer\\", L"D:\\Stuff\\Buffer"));
    T(!wcscmp(buffer_folder_in(old).s, old.s));
    T(bm_has_buffer(old) && !bm_has_buffer(root));
    RemoveDirectoryW(path_join(old, L"video").s);
    RemoveDirectoryW(old.s);
    RemoveDirectoryW(root.s);
}

// Old buffers: buffers.txt remembers every folder the buffer has been in. The scan lists folders that hold footage
// and aren't the buffer, once each, with the size of the buffer's own files. Deleting one removes only those files,
// then the folder when it's empty, and drops its sessions; the buffer itself is never deleted. Picking a folder
// with footage of its own switches to it without moving anything. Making one the buffer again tells what the
// buffer's limit takes from it.
TEST(test_old_buffers)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    static Config keep_config; // big: not on the stack
    keep_config = g_app.config;
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-tests-oldbuf-%lu", temp, GetCurrentProcessId());
    remove_tree(root);
    CreateDirectoryW(root.s, 0);
    g_app.paths.local_dir = root;
    auto put = [](const Path &p, i32 bytes) {
        Path dir = p;
        *wcsrchr(dir.s, L'\\') = 0;
        SHCreateDirectoryExW(0, dir.s, 0);
        FILE *f = _wfopen(p.s, L"wb");
        if (!f) return;
        for (i32 i = 0; i < bytes; i++) fputc('a', f);
        fclose(f);
    };
    Path cur = path_join(root, L"cur"), a = path_join(root, L"a"), b = path_join(root, L"b"), none = path_join(root, L"none");
    put(bm_in(cur, L"video\\r\\v_00000.mkv"), 10);
    put(bm_in(a, L"video\\r\\v_00000.mkv"), 1000);
    put(bm_in(a, L"video\\r\\list.csv"), 30);
    put(bm_in(a, L"activity.tsv"), 7);
    put(bm_in(a, L"notes.txt"), 5); // not the buffer's
    put(bm_in(b, L"audio\\s\\a_00000.mka"), 200);
    put(bm_in(none, L"other.txt"), 3);
    g_app.config.buffer_dir = cur;

    // buffers.txt: each folder once, newest last
    bm_known_add(a);
    bm_known_add(cur);
    bm_known_add(a);
    Path known[4];
    T(bm_known_read(known, 4) == 2 && !_wcsicmp(known[0].s, a.s) && !_wcsicmp(known[1].s, cur.s));
    bm_known_remove(a);
    T(bm_known_read(known, 4) == 1 && !_wcsicmp(known[0].s, cur.s));
    bm_known_add(a);

    // The scan: the buffer, a folder without footage and a second spelling of one are left out
    Path upper = a;
    _wcsupr_s(upper.s);
    g_ob.cand_count = 0;
    ob_candidate(cur);
    ob_candidate(a);
    ob_candidate(upper);
    ob_candidate(b);
    ob_candidate(none);
    ob_scan_run();
    T(WaitForSingleObject(g_ob.thread, 10000) == WAIT_OBJECT_0);
    T(g_ob.listed && g_ob.count == 2 && !_wcsicmp(g_ob.items[0].dir.s, a.s) && !_wcsicmp(g_ob.items[1].dir.s, b.s));
    T(g_ob.items[0].bytes == 1000 + 30 + 7 && g_ob.items[1].bytes == 200);

    // Sessions in them
    Sessions &ss = g_app.sessions;
    memset(&ss, 0, sizeof ss);
    ss.loaded = true;
    struct { u32 id; SessionState st; Path dir; } made[] = {
        {1, SES_NOT_SAVED, a}, {2, SES_SAVED, a}, {3, SES_ASKING, a}, {4, SES_NOT_SAVED, b}, {5, SES_NOT_SAVED, cur}};
    for (auto &m : made) {
        Session *s = session_new("game.exe", "Game", 1000000, 2000000);
        s->id = m.id;
        s->state = m.st;
        s->buffer = m.dir;
    }
    T(sessions_unsaved_in(a) == 2 && sessions_unsaved_in(b) == 1 && !sessions_saving_in(a));

    // Making one the buffer again: past the buffer's size limit its oldest footage goes, and the sessions in it
    g_app.config.buffer_by_size = true;
    g_app.config.buffer_gb = 0.000001f; // about 1000 bytes: the rest of a's 1037 go
    i64 gone = 0;
    i32 hit = 0;
    ob_use_cost(0, now_us(), &gone, &hit);
    T(gone == 1037 - (i64)((f64)g_app.config.buffer_gb * 1e9) && gone > 0 && gone < 100);
    g_app.config.buffer_gb = 1;
    ob_use_cost(0, now_us(), &gone, &hit);
    T(gone == 0 && hit == 0);

    // A session being saved from it holds the delete back; the buffer is never deleted
    ss.items[0].state = SES_SAVING;
    T(ob_blocked(0) && !ob_delete(0));
    ss.items[0].state = SES_NOT_SAVED;
    g_app.config.buffer_dir = b;
    T(ob_blocked(1) && !ob_delete(1));
    g_app.config.buffer_dir = cur;

    // A folder another Rekodr records into (its newest segment held open by the writer) is neither listed nor deleted
    HANDLE writing = CreateFileW(bm_in(a, L"video\\r\\v_00000.mkv").s, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 0, OPEN_EXISTING, 0, 0);
    T(writing != INVALID_HANDLE_VALUE && bm_in_use(a) && !bm_in_use(b) && !ob_delete(0));
    g_ob.cand_count = 0;
    ob_candidate(a);
    ob_candidate(b);
    i32 listed_before = g_ob.count;
    OldBuffer items_before[OB_MAX];
    memcpy(items_before, g_ob.items, sizeof items_before);
    ob_scan_run();
    T(WaitForSingleObject(g_ob.thread, 10000) == WAIT_OBJECT_0);
    T(g_ob.count == 1 && !_wcsicmp(g_ob.items[0].dir.s, b.s));
    CloseHandle(writing);
    T(!bm_in_use(a));
    g_ob.count = listed_before;
    memcpy(g_ob.items, items_before, sizeof items_before);

    // Deleting a: only the buffer's files go, the folder stays for what else is in it, its sessions go
    T(ob_delete(0));
    T(WaitForSingleObject(g_ob.del_thread, 10000) == WAIT_OBJECT_0);
    ob_tick();
    T(g_ob.items[0].deleted && !g_ob.del_thread && g_ob.del_done == 1037 && !g_ob.del_failed);
    T(!bm_has_buffer(a) && bm_size_of(bm_in(a, L"notes.txt").s) == 5);
    T(!session_find(1) && !session_find(2) && !session_find(3) && session_find(4) && session_find(5));
    T(bm_known_read(known, 4) == 1 && !_wcsicmp(known[0].s, cur.s));
    T(ob_blocked(0)); // deleted: its row stays, greyed
    // A test copy never deletes a buffer outside its home and the temp folder, even one handed to it as a row
    T(ob_never_delete(Path{L"E:\\Rekodr\\buffer"}) && !ob_never_delete(b));
    {
        OldBuffer keep_row = g_ob.items[2];
        i32 keep_count = g_ob.count;
        g_ob.items[2] = {};
        g_ob.items[2].dir = Path{L"E:\\Rekodr\\buffer"};
        g_ob.items[2].bytes = 1;
        g_ob.count = 3;
        T(!ob_delete(2) && !g_ob.del_thread);
        g_ob.items[2] = keep_row;
        g_ob.count = keep_count;
    }
    // Deleting b: nothing else in it, so the folder goes too
    T(ob_delete(1));
    T(WaitForSingleObject(g_ob.del_thread, 10000) == WAIT_OBJECT_0);
    ob_tick();
    T(GetFileAttributesW(b.s) == INVALID_FILE_ATTRIBUTES && !session_find(4) && session_find(5));
    T(bm_size_of(bm_in(cur, L"video\\r\\v_00000.mkv").s) == 10);

    // Picking a folder: nothing to move, a move, or a folder with footage of its own switched to as it is
    T(bm_pick_kind(none, false, a) == BM_PICK_EMPTY && bm_pick_kind(cur, true, a) == BM_PICK_EMPTY);
    T(bm_pick_kind(cur, false, none) == BM_PICK_MOVE);
    put(bm_in(b, L"video\\r\\v_00000.mkv"), 4);
    T(bm_pick_kind(cur, false, b) == BM_PICK_OWN);

    if (g_ob.thread) CloseHandle(g_ob.thread);
    g_ob = {};
    g_ob.del_item = -1;
    memset(&ss, 0, sizeof ss);
    remove_tree(root);
    g_app.paths = keep;
    g_app.config = keep_config;
}

// The buffer's README.txt: written once into a folder that is there, never into one that isn't; on its own it is no
// buffer, and pruning an emptied buffer takes it with the folder.
TEST(test_buffer_readme)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path dir = {};
    swprintf(dir.s, MAX_PATH, L"%srekodr-tests-readme-%lu", temp, GetCurrentProcessId());
    Path missing = path_join(dir, L"not-there");
    CreateDirectoryW(dir.s, 0);
    bm_readme_write(missing);
    T(GetFileAttributesW(missing.s) == INVALID_FILE_ATTRIBUTES);
    bm_readme_write(dir);
    i64 size = bm_size_of(bm_readme(dir).s);
    T(size == (i64)sizeof BM_README - 1 && !bm_has_buffer(dir));
    bm_readme_write(dir); // there already: left as it is
    T(bm_size_of(bm_readme(dir).s) == size);
    CreateDirectoryW(path_join(dir, L"audio").s, 0);
    T(bm_has_buffer(dir));
    bm_prune_root(dir);
    T(GetFileAttributesW(dir.s) == INVALID_FILE_ATTRIBUTES);
}

// The dev window's live.txt gives back what it was given: numbers, words with spaces, an empty field and the scrolls;
// a file with junk lines and none of the keys gives the defaults
TEST(test_live_text)
{
    static LiveState a, b;
    a = {};
    a.win_x = -1920;
    a.win_w = 1280;
    a.screen = SCREEN_TIMELINE;
    a.news = true;
    str_set(a.lib_search, "rust raid");
    str_set(a.ed_path, "C:\Clips\Rust 2026-12-10 20-14-03.mp4");
    a.tl_end = 1796000000123456ll;
    a.tl_span = 120000000;
    a.tl_lanes = 37.5f;
    a.ed_pos = 12.345678901234;
    a.ed_solo = -1;
    str_set(a.tl_muted, "discord.exe|mic");
    a.popup = 0xdeadbeef;
    a.scrolls[0] = {123456789u, 412.25f};
    a.scroll_count = 1;
    static char text[16384];
    live_text(a, text, sizeof text);
    static char parsed[16384], again[16384];
    str_set(parsed, text); // live_parse cuts its text up
    live_parse(parsed, &b);
    live_text(b, again, sizeof again);
    T(!strcmp(text, again));
    T(b.popup == 0xdeadbeef);
    T(b.tl_lanes == 37.5f);
    T(!strcmp(b.tl_muted, "discord.exe|mic") && !strcmp(b.lib_search, "rust raid"));
    char junk[] = "nothing here\r\nwin_w=5\r\n= 3\r\nscroll = 0 9\r\n";
    live_parse(junk, &b);
    T(b.win_w == 0 && b.ed_solo == -1 && b.scroll_count == 0 && !b.ed_path[0]);
}

// The dev window opens where it was when that's on the monitor it goes on, kept inside it; else centred there
TEST(test_live_place)
{
    RECT prim = {0, 0, 2560, 1400}, side = {2560, 0, 4480, 1040};
    RECT r = live_place_rect({100, 50, 1380, 850}, prim);
    T(r.left == 100 && r.top == 50 && r.right == 1380 && r.bottom == 850);
    r = live_place_rect({100, 50, 1380, 850}, side);
    T(r.left == 2560 + (1920 - 1280) / 2 && r.top == (1040 - 800) / 2 && r.right - r.left == 1280);
    r = live_place_rect({1800, 900, 3080, 1700}, prim); // hanging off the bottom right: pulled in
    T(r.right == 2560 && r.bottom == 1400 && r.right - r.left == 1280);
    r = live_place_rect({2600, 10, 5600, 2010}, side); // bigger than the monitor: its size
    T(r.left == 2560 && r.top == 0 && r.right == 4480 && r.bottom == 1040);
}

// Moving the buffer to another drive: every file copied and checked, each list.csv after its folder's segments,
// recording held for the switch, then only the checked old files deleted. A cancelled move leaves the old folder
// as it was and no copies behind. Then a move on the same drive, and which of the two a move is.
TEST(test_buffer_move)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-test-bufmove-%u", temp, GetCurrentProcessId());
    Path from = path_join(root, L"from"), to = path_join(root, L"to");
    auto put = [](const Path &p, i32 bytes) {
        Path dir = p;
        *wcsrchr(dir.s, L'\\') = 0;
        SHCreateDirectoryExW(0, dir.s, 0);
        FILE *f = _wfopen(p.s, L"wb");
        if (!f) return;
        for (i32 i = 0; i < bytes; i++) fputc('a' + i % 26, f);
        fclose(f);
    };
    put(bm_in(from, L"video\\run1\\v_00001.mkv"), 70000);
    put(bm_in(from, L"video\\run1\\v_00002.mkv"), 5000);
    put(bm_in(from, L"video\\run1\\list.csv"), 40);
    put(bm_in(from, L"audio\\s_mic_0\\a_00001.mka"), 3000);
    put(bm_in(from, L"audio\\s_mic_0\\list.csv"), 20);
    put(bm_in(from, L"activity.tsv"), 12);
    put(bm_in(from, L"gaps.tsv"), 7);
    put(bm_in(from, L"gaps.pending"), 9);
    put(bm_in(from, L"notes.txt"), 5); // not the buffer's

    // Each folder's list.csv comes after its other files
    struct Order { wchar_t seen[16][MAX_PATH]; i32 n; };
    static Order order;
    order = {};
    bm_walk(from, [](const wchar_t *rel, i64, void *ctx) {
        Order *o = (Order *)ctx;
        if (o->n < 16) wcscpy_s(o->seen[o->n++], rel);
        return true;
    }, &order);
    T(order.n == 8);
    T(!wcscmp(order.seen[2], L"video\\run1\\list.csv") && !wcscmp(order.seen[4], L"audio\\s_mic_0\\list.csv"));

    HANDLE rec_thread = g_rec.recorder_thread;
    g_rec.recorder_thread = 0;

    // Cancelled: nothing copied stays, the old folder is untouched
    g_bm = {};
    g_bm.from = from;
    g_bm.to = to;
    g_bm.cancel = 1;
    bm_copy_thread(&g_bm);
    T(g_bm.result == BM_RES_CANCELLED);
    T(GetFileAttributesW(to.s) == INVALID_FILE_ATTRIBUTES);
    T(bm_size_of(bm_in(from, L"video\\run1\\v_00001.mkv").s) == 70000);
    T(!InterlockedCompareExchange(&g_buffer_hold, 0, 0));

    // Moved: copies checked, recording held until the switch. A copy cut off by closing (full size, as CopyFileEx
    // makes it) is copied again.
    put(bm_in(to, L"video\\run1\\v_00001.mkv.part"), 70000);
    g_bm = {};
    g_bm.from = from;
    g_bm.to = to;
    bm_copy_thread(&g_bm);
    T(g_bm.result == BM_RES_OK);
    T(bm_size_of(bm_in(to, L"video\\run1\\v_00001.mkv.part").s) == -1);
    T(g_bm.total == 70000 + 5000 + 40 + 3000 + 20 + 12 + 7 + 9 && g_bm.done == g_bm.total);
    T(InterlockedCompareExchange(&g_buffer_hold, 0, 0) == (LONG)g_bm.hold);
    T(bm_size_of(bm_in(to, L"video\\run1\\v_00001.mkv").s) == 70000);
    T(bm_size_of(bm_in(to, L"audio\\s_mic_0\\list.csv").s) == 20);
    T(bm_size_of(bm_in(to, L"activity.tsv").s) == 12);
    T(bm_size_of(bm_in(to, L"gaps.tsv").s) == 7 && bm_size_of(bm_in(to, L"gaps.pending").s) == 9);
    T(bm_size_of(bm_in(to, L"notes.txt").s) == -1);
    bm_hold_end();
    T(!InterlockedCompareExchange(&g_buffer_hold, 0, 0));

    // The old copy goes, except a file whose copy doesn't match and what isn't the buffer's. A log that gained lines
    // in the new folder goes too.
    put(bm_in(to, L"video\\run1\\v_00002.mkv"), 4999);
    put(bm_in(to, L"activity.tsv"), 30);
    g_bm.result = BM_RES_NONE;
    bm_delete_thread(&g_bm);
    T(g_bm.result == BM_RES_OK);
    T(bm_size_of(bm_in(from, L"video\\run1\\v_00001.mkv").s) == -1);
    T(bm_size_of(bm_in(from, L"video\\run1\\v_00002.mkv").s) == 5000);
    T(GetFileAttributesW(path_join(from, L"audio").s) == INVALID_FILE_ATTRIBUTES);
    T(bm_size_of(bm_in(from, L"notes.txt").s) == 5);
    T(bm_size_of(bm_in(from, L"activity.tsv").s) == -1);
    T(bm_size_of(bm_in(from, L"gaps.tsv").s) == -1 && bm_size_of(bm_in(from, L"gaps.pending").s) == -1);

    // The same drive: every item renamed into the new folder in the hold, what isn't the buffer's left. A file held
    // open fails the rename with nothing moved and nothing said, for a copy to take over.
    Path again = path_join(root, L"again");
    put(bm_in(again, L"video\\run2\\v_00001.mkv"), 100);
    put(bm_in(again, L"gaps.pending"), 3);
    HANDLE open_file = CreateFileW(bm_in(again, L"video\\run2\\v_00001.mkv").s, GENERIC_READ, FILE_SHARE_READ, 0,
                                   OPEN_EXISTING, 0, 0);
    Path moved = path_join(root, L"moved");
    g_bm = {};
    g_bm.from = again;
    g_bm.to = moved;
    bm_rename_thread(&g_bm);
    bm_hold_end();
    T(g_bm.result == BM_RES_FAILED && !g_bm.fail[0]);
    T(bm_size_of(bm_in(again, L"gaps.pending").s) == 3 && GetFileAttributesW(moved.s) == INVALID_FILE_ATTRIBUTES);
    CloseHandle(open_file);
    g_bm = {};
    g_bm.from = again;
    g_bm.to = moved;
    bm_rename_thread(&g_bm);
    T(g_bm.result == BM_RES_OK && InterlockedCompareExchange(&g_buffer_hold, 0, 0) == (LONG)g_bm.hold);
    bm_hold_end();
    T(bm_size_of(bm_in(moved, L"video\\run2\\v_00001.mkv").s) == 100 &&
      bm_size_of(bm_in(moved, L"gaps.pending").s) == 3);
    T(GetFileAttributesW(again.s) == INVALID_FILE_ATTRIBUTES);

    // After the count: renamed on the same drive, copied where the footage fits with 2 GB to spare, else left
    i64 gb = (i64)1 << 30;
    T(bm_after_sizing(true, 0, 100 * gb) == BM_RENAME);
    T(bm_after_sizing(false, 12 * gb, 10 * gb) == BM_COPY && bm_after_sizing(false, -1, 10 * gb) == BM_COPY);
    T(bm_after_sizing(false, 11 * gb, 10 * gb) == BM_IDLE);

    // The webcam writes nothing in a hold, and the recorder's hold waits for the watcher and the webcam's worker
    CamWant w = {};
    w.record = true;
    wcscpy_s(w.buffer_dir.s, L"C:\\b");
    T(cam_records(true, w, 0) && !cam_records(true, w, 4) && !cam_records(false, w, 0));
    T(rr_held(4, 4, false, 0) == 4 && rr_held(4, 4, true, 4) == 4 && rr_held(4, 4, true, 0) == 0);
    T(rr_held(4, 3, false, 0) == 0 && rr_held(4, 0, true, 4) == 0);

    g_rec.recorder_thread = rec_thread;
    g_bm = {};
    g_bm.phase = BM_IDLE;
    g_bm.free = -1;
    SHFILEOPSTRUCTW op = {};
    wchar_t dbl[MAX_PATH + 1] = {};
    wcscpy_s(dbl, root.s);
    op.wFunc = FO_DELETE;
    op.pFrom = dbl;
    op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}

// A web server on this PC for the http tests: /ok answers "hello" with an ETag, /missing 404, /echo the body it was
// sent, /big 2 MB. It serves one request per connection until `stop`.
struct TestWeb {
    SOCKET          ls;
    u16             port;
    volatile LONG   stop;
    char            method[8];
};

static DWORD WINAPI test_web_run(void *arg)
{
    TestWeb &w = *(TestWeb *)arg;
    static char req[1 << 20];
    while (!w.stop) {
        SOCKET s = accept(w.ls, 0, 0);
        if (s == INVALID_SOCKET) break;
        i32 have = 0, need = -1;
        while (have < (i32)sizeof req - 1) {
            int got = recv(s, req + have, (int)sizeof req - 1 - have, 0);
            if (got <= 0) break;
            have += got;
            req[have] = 0;
            char *end = strstr(req, "\r\n\r\n");
            if (end && need < 0) {
                const char *cl = strstr(req, "Content-Length: ");
                need = (i32)(end + 4 - req) + (cl && cl < end ? atoi(cl + 16) : 0);
            }
            if (need >= 0 && have >= need) break;
        }
        char *end = strstr(req, "\r\n\r\n");
        const char *body = end ? end + 4 : "";
        i32 body_len = end ? have - (i32)(body - req) : 0;
        sscanf_s(req, "%7s", w.method, (unsigned)sizeof w.method);
        char head[256];
        const char *out = "";
        i32 out_len = 0;
        static char big[2 << 20];
        if (strstr(req, " /ok ")) out = "hello", out_len = 5;
        else if (strstr(req, " /echo ")) out = body, out_len = body_len;
        else if (strstr(req, " /big ")) memset(big, 'x', sizeof big), out = big, out_len = (i32)sizeof big;
        bool found = out_len || strstr(req, " /echo ");
        if (!found) out = "nope", out_len = 4;
        i32 n = snprintf(head, sizeof head, "HTTP/1.1 %s\r\nETag: \"abc\"\r\nContent-Length: %d\r\nConnection: close\r\n\r\n",
                         found ? "200 OK" : "404 Not Found", out_len);
        send(s, head, n, 0);
        for (i32 at = 0; at < out_len;) {
            int sent = send(s, out + at, out_len - at, 0);
            if (sent <= 0) break;
            at += sent;
        }
        shutdown(s, SD_SEND);
        closesocket(s);
    }
    return 0;
}

static bool test_web_start(TestWeb &w, HANDLE *thread)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    w.ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof a;
    if (w.ls == INVALID_SOCKET || bind(w.ls, (sockaddr *)&a, sizeof a) || listen(w.ls, 4) ||
        getsockname(w.ls, (sockaddr *)&a, &len))
        return false;
    w.port = ntohs(a.sin_port);
    *thread = CreateThread(0, 0, test_web_run, &w, 0, 0);
    return *thread != 0;
}

static i64 g_test_http_sent;
static bool test_http_sent(HttpRequest &, i64 n)
{
    g_test_http_sent += n;
    return true;
}

// Requests to the test server: answers, bodies from memory and a file, ETags, limits, and addresses
TEST(test_http)
{
    TestWeb w = {};
    HANDLE thread = 0;
    T(test_web_start(w, &thread));
    wchar_t host[64];
    swprintf(host, COUNT(host), L"http://127.0.0.1:%u", (unsigned)w.port);
    char *body = 0, etag[32];
    i64 n = 0;
    T(http_get(host, L"/ok", L"", 0, &body, &n, 0, etag, sizeof etag) == 200 && n == 5 && !strcmp(body, "hello") &&
      !strcmp(etag, "\"abc\"") && !strcmp(w.method, "GET"));
    free(body);
    body = 0;
    T(http_get(host, L"/missing", L"", 0, &body, &n, 0, etag, sizeof etag) == 404 && !body && !etag[0]);
    T(http_get(host, L"/echo", L"", 0, &body, &n, "hi there") == 200 && !strcmp(body, "hi there") &&
      !strcmp(w.method, "POST"));
    free(body);
    body = 0;
    T(http_get(host, L"/big", L"", 0, &body, &n) == 0 && !body); // over 1 MB: not kept
    // To a file, through a .part that is gone after
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path file = {}, part = {};
    swprintf(file.s, MAX_PATH, L"%srekodr-tests-http-%lu.txt", temp, GetCurrentProcessId());
    swprintf(part.s, MAX_PATH, L"%s.part", file.s);
    T(http_get_file(host, L"/ok", file));
    i64 size = 0;
    char *got = read_file(file.s, &size);
    T(got && size == 5 && !memcmp(got, "hello", 5) && GetFileAttributesW(part.s) == INVALID_FILE_ATTRIBUTES);
    free(got);
    DeleteFileW(file.s);
    T(!http_get_file(host, L"/missing", file) && GetFileAttributesW(file.s) == INVALID_FILE_ATTRIBUTES &&
      GetFileAttributesW(part.s) == INVALID_FILE_ATTRIBUTES);
    // A body in pieces: memory, a range of a file, memory
    FILE *f = _wfopen(file.s, L"wb");
    fputs("0123456789", f);
    fclose(f);
    HANDLE h = CreateFileW(file.s, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    char resp[64];
    HttpText text = {resp, sizeof resp};
    HttpRequest q = {};
    wchar_t lo[] = L"127.0.0.1";
    q.host = lo;
    q.port = w.port;
    q.plain = true;
    q.method = L"POST";
    q.path = L"/echo";
    q.body[0] = {"<", 0, 0, 1};
    q.body[1] = {0, h, 2, 5};
    q.body[2] = {">", 0, 0, 1};
    q.sent = test_http_sent;
    q.take = http_take_text;
    q.ctx = &text;
    T(http_request(q) == 200 && !strcmp(resp, "<23456>") && g_test_http_sent == 5);
    q.sent = 0;
    // Cut at the buffer's size
    text = {resp, 4};
    T(http_request(q) == 200 && !strcmp(resp, "<23"));
    // The bucket's callbacks: upload progress, the answer as text and, for a 2xx, all of it to a sink
    Path sunk = file;
    wcscat_s(sunk.s, L".sink");
    HANDLE sink = CreateFileW(sunk.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
    R2Progress prog = {0, 0, 5};
    R2Http r2h = {{resp, sizeof resp}, &prog, sink};
    q.body[0] = {"<", 0, 0, 1};
    q.sent = r2_http_sent;
    q.take = r2_http_take;
    q.ctx = &r2h;
    T(http_request(q) == 200 && !strcmp(resp, "<23456>") && prog.done == 5);
    CloseHandle(sink);
    got = read_file(sunk.s, &size);
    T(got && size == 7 && !memcmp(got, "<23456>", 7));
    free(got);
    DeleteFileW(sunk.s);
    CloseHandle(h);
    DeleteFileW(file.s);
    // update_get: plain http only from a test copy, a body capped below `max`
    char ub[16], url[64];
    snprintf(url, sizeof url, "http://127.0.0.1:%u/ok", (unsigned)w.port);
    wchar_t home[MAX_PATH] = {};
    DWORD had_home = GetEnvironmentVariableW(L"REKODR_HOME", home, MAX_PATH);
    g_update_as_real = true;
    T(update_get(url, 0, sizeof ub, ub, 0, 0) == -1 && strstr(g_update.error, "not an https address"));
    g_update_as_real = false;
    SetEnvironmentVariableW(L"REKODR_HOME", temp);
    T(update_get(url, 0, sizeof ub, ub, 0, 0) == 5 && !strcmp(ub, "hello"));
    T(update_get(url, 0, 5, ub, 0, 0) == -1 && strstr(g_update.error, "sent too much"));
    snprintf(url, sizeof url, "http://127.0.0.1:%u/missing", (unsigned)w.port);
    T(update_get(url, 0, sizeof ub, ub, 0, 0) == -1 && strstr(g_update.error, "answered 404"));
    test_home_creds_end(temp);
    SetEnvironmentVariableW(L"REKODR_HOME", had_home ? home : 0);
    // Nothing listening: no answer
    q.port = 1;
    q.body[1] = {};
    T(http_request(q) == 0 && q.error);
    w.stop = 1;
    closesocket(w.ls);
    WaitForSingleObject(thread, 5000);
    CloseHandle(thread);
    // Addresses
    HttpRequest u = {};
    wchar_t uh[128], up[256];
    T(http_url_split("https://a.example/x?y=1", u, uh, COUNT(uh), up, COUNT(up)) && !wcscmp(u.host, L"a.example") &&
      !wcscmp(u.path, L"/x?y=1") && u.port == 443 && !u.plain);
    T(http_url_split("https://a.example:8443", u, uh, COUNT(uh), up, COUNT(up)) && u.port == 8443 && !wcscmp(up, L"/"));
    T(http_url_split("http://localhost:8787/p", u, uh, COUNT(uh), up, COUNT(up)) && !wcscmp(uh, L"127.0.0.1") &&
      u.port == 8787 && u.plain && !wcscmp(up, L"/p"));
    T(!http_url_split("http://example.com/x", u, uh, COUNT(uh), up, COUNT(up)) &&
      !http_url_split("http://127.0.0.1/x", u, uh, COUNT(uh), up, COUNT(up)) &&
      !http_url_split("ftp://a.example/x", u, uh, COUNT(uh), up, COUNT(up)) &&
      !http_url_split("", u, uh, COUNT(uh), up, COUNT(up)));
}

// A taken markers port is logged with who holds it
TEST(test_port_owner)
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof a;
    T(ls != INVALID_SOCKET && !bind(ls, (sockaddr *)&a, sizeof a) && !listen(ls, 1) &&
      !getsockname(ls, (sockaddr *)&a, &len));
    char owner[MAX_PATH * 3 + 64], want[32];
    am_port_owner(ntohs(a.sin_port), false, owner, sizeof owner);
    snprintf(want, sizeof want, ", pid %u, started ", (unsigned)GetCurrentProcessId());
    T(!strncmp(owner, " by ", 4) && strstr(owner, ".exe") && strstr(owner, want));
    closesocket(ls);
    am_port_owner(ntohs(a.sin_port), false, owner, sizeof owner);
    T(!owner[0]);
}

TEST(test_worker_releases)
{
    // A key pair of the tests' own, signing as the maintainer's PC does
    BCRYPT_ALG_HANDLE alg = 0;
    BCRYPT_KEY_HANDLE pair = 0;
    struct { BCRYPT_ECCKEY_BLOB head; u8 xy[64]; } pub = {};
    ULONG got = 0;
    T(BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, 0, 0)) &&
      BCRYPT_SUCCESS(BCryptGenerateKeyPair(alg, &pair, 256, 0)) && BCRYPT_SUCCESS(BCryptFinalizeKeyPair(pair, 0)) &&
      BCRYPT_SUCCESS(BCryptExportKey(pair, 0, BCRYPT_ECCPUBLIC_BLOB, (PUCHAR)&pub, sizeof pub, &got, 0)));
    u8 keys[2][64] = {};
    memcpy(keys[0], pub.xy, 64);
    const char *js = "export default {}\nconst WORKER_VERSION = '1.4.0';\n\t// a tab, a \"quote\"\n";
    const char *player = "player\r\n";
    static char json[4096], text[512], b64js[512], b64pl[64];
    base64((const u8 *)js, (i64)strlen(js), b64js);
    base64((const u8 *)player, (i64)strlen(player), b64pl);
    auto make = [&](const char *version, const char *formats, const char *key, const char *code_js, bool good_sig) {
        WorkerRelease r = {};
        str_set(r.version, version);
        r.format_count = 0;
        for (const char *f = formats; *f; f++)
            if (isdigit((u8)*f) && (f == formats || !isdigit((u8)f[-1]))) r.formats[r.format_count++] = atoi(f);
        r.fix = true;
        r.stage = 5;
        str_set(r.note, "Faster pages");
        r.js = (char *)js;
        r.js_len = (i32)strlen(js);
        r.player = (char *)player;
        r.player_len = (i32)strlen(player);
        wu_signed_text(r, text, sizeof text);
        u8 digest[32], sig[64] = {};
        char sig_hex[129] = {};
        sha256(text, strlen(text), digest);
        BCryptSignHash(pair, 0, digest, 32, sig, 64, &got, 0);
        if (!good_sig) sig[5] ^= 1;
        for (i32 i = 0; i < 64; i++) snprintf(sig_hex + i * 2, 3, "%02x", sig[i]);
        snprintf(json, sizeof json, "{\"version\":\"%s\",\"formats\":[%s],\"fix\":true,\"stage\":5,\"note\":\"Faster pages\","
                 "\"key\":\"%s\",\"code\":{\"worker.js\":\"%s\",\"player.txt\":\"%s\"},\"sig\":\"%s\"}",
                 version, formats, key, code_js, b64pl, sig_hex);
    };
    WorkerRelease r;
    char why[300];
    make("1.4.0", "1,2", "main", b64js, true);
    T(!strncmp(text, "version 1.4.0\nformats 1,2\nfix 1\nstage 5\nnote Faster pages\nsha256 worker.js ", 75));
    T(wu_parse(json, (i64)strlen(json), keys, &r, why, sizeof why));
    T(r.js && !strcmp(r.js, js) && r.player_len == 8 && !strcmp(r.player, player) && r.fix && r.stage == 5);
    T(r.format_count == 2 && wu_reads(r.formats, 2, 2) && !wu_reads(r.formats, 2, 3));
    char v[32];
    wu_code_version(r.js, r.js_len, v);
    T(!strcmp(v, "1.4.0"));
    wu_release_free(&r);
    // The backup key's name with only the main key known, a bad signature, other code, formats not rising
    make("1.4.0", "1,2", "backup", b64js, true);
    T(!wu_parse(json, (i64)strlen(json), keys, &r, why, sizeof why) && strstr(why, "no key"));
    memcpy(keys[1], keys[0], 64);
    T(wu_parse(json, (i64)strlen(json), keys, &r, why, sizeof why));
    wu_release_free(&r);
    make("1.4.0", "1,2", "main", b64js, false);
    T(!wu_parse(json, (i64)strlen(json), keys, &r, why, sizeof why) && strstr(why, "isn't signed"));
    make("1.4.0", "1,2", "main", b64js, true);
    char *at = strstr(json, b64js);
    at[0] = at[0] == 'Z' ? 'Y' : 'Z';
    T(!wu_parse(json, (i64)strlen(json), keys, &r, why, sizeof why));
    make("1.4.0", "2,1", "main", b64js, true);
    T(!wu_parse(json, (i64)strlen(json), keys, &r, why, sizeof why));
    make("1.4", "1", "main", b64js, true);
    T(!wu_parse(json, (i64)strlen(json), keys, &r, why, sizeof why));
    make("1.4.0", "1", "main", "not base64!", true);
    T(!wu_parse(json, (i64)strlen(json), keys, &r, why, sizeof why));
    T(r.js == 0 && r.player == 0);
    BCryptDestroyKey(pair);
    // The built-in keys are two different points on P-256
    T(memcmp(WORKER_KEYS[0], WORKER_KEYS[1], 64) != 0);
    for (i32 i = 0; i < 2; i++) {
        struct { BCRYPT_ECCKEY_BLOB head; u8 xy[64]; } blob = {{BCRYPT_ECDSA_PUBLIC_P256_MAGIC, 32}, {}};
        memcpy(blob.xy, WORKER_KEYS[i], 64);
        BCRYPT_KEY_HANDLE k = 0;
        T(BCRYPT_SUCCESS(BCryptImportKeyPair(alg, 0, BCRYPT_ECCPUBLIC_BLOB, &k, (PUCHAR)&blob, sizeof blob, 0)));
        if (k) BCryptDestroyKey(k);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    // base64 lengths and padding
    char *b = 0;
    i32 n = 0;
    T(unbase64("aGk=", 4, 10, &b, &n) && n == 2 && !strcmp(b, "hi"));
    free(b);
    T(unbase64("aGk", 3, 10, &b, &n) == false && !unbase64("aG=k", 4, 10, &b, &n) && !unbase64("aGVsbG8h", 8, 5, &b, &n));
    T(wu_version_ok("10.0.3") && !wu_version_ok("1.0") && !wu_version_ok("1.0.0b") && !wu_version_ok("v1.0.0"));
    // Per PC: the stage place stays, failed versions are remembered, installed.txt reads back
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    swprintf(g_app.paths.local_dir.s, MAX_PATH, L"%srekodr-tests-worker-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(g_app.paths.local_dir.s, 0);
    i32 place = wu_stage_place();
    T(place >= 0 && place < 100 && wu_stage_place() == place);
    T(!wu_failed("1.4.0"));
    wu_mark_failed("1.4.0");
    wu_mark_failed("1.5.0");
    T(wu_failed("1.4.0") && wu_failed("1.5.0") && !wu_failed("1.4"));
    WorkerRelease inst = {};
    str_set(inst.version, "1.6.0");
    inst.formats[0] = 1;
    inst.formats[1] = 2;
    inst.format_count = 2;
    inst.js = (char *)js;
    inst.js_len = (i32)strlen(js);
    inst.player = (char *)player;
    inst.player_len = (i32)strlen(player);
    R2Conf conf = {};
    str_set(conf.account, "acct");
    str_set(conf.bucket, "rekodr");
    wu_write_installed(conf, inst);
    char ver[32], line[300];
    i32 fm[8], fn = 0;
    T(wu_installed(ver, fm, &fn, line, sizeof line) && !strcmp(ver, "1.6.0") && fn == 2 && fm[1] == 2 &&
      starts_with(line, "acct/rekodr\t") && strlen(line) == 12 + 64 + 1);
    DeleteFileW(path_join(wu_dir(), L"failed.txt").s);
    DeleteFileW(path_join(wu_dir(), L"installed.txt").s);
    RemoveDirectoryW(wu_dir().s);
    DeleteFileW(path_join(g_app.paths.local_dir, L"install.txt").s);
    RemoveDirectoryW(g_app.paths.local_dir.s);
    g_app.paths = keep;
}

// No test reaches a real Rekodr's folders: the test copy's folders and settings are outside them, and a change in
// one of them is refused (testguard.h)
// The .part files a save or a Share was writing are listed while they're written; at the next start the ones still
// listed (a crash or a kill left them) are deleted, and nothing that wasn't listed or isn't a .part
TEST(test_parts_sweep)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Paths keep = g_app.paths;
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-tests-parts-%lu", temp, GetCurrentProcessId());
    CreateDirectoryW(root.s, 0);
    g_app.paths.local_dir = root;
    Path dead = path_join(root, L"Clip.mp4.part"), ended = path_join(root, L"Ended.mp4.part");
    Path other = path_join(root, L"other.part"), own = path_join(root, L"notes.txt");
    const Path *made[] = {&dead, &ended, &other, &own};
    for (const Path *p : made) write_whole_file(p->s, "x");
    {
        PartNote a(dead);
        parts_note(own, true); // listed, but not a .part
        { PartNote b(ended); } // its job ended
        T(path_exists(path_join(root, L"parts.txt").s));
        a.part = {}; // the process dies with it listed: its destructor never takes it off
    }
    parts_sweep();
    T(!path_exists(dead.s) && path_exists(ended.s) && path_exists(other.s) && path_exists(own.s));
    T(!path_exists(path_join(root, L"parts.txt").s));
    parts_sweep(); // nothing listed: nothing happens
    T(path_exists(ended.s));
    for (const Path *p : made) DeleteFileW(p->s);
    RemoveDirectoryW(root.s);
    T(!path_exists(root.s)); // nothing else was left
    g_app.paths = keep;
}

// A run cut off by a crash leaves its last segment written but not in list.csv: the next run lists it, from where
// the list ends to its last whole frame
TEST(test_dead_tail_listed)
{
    Path ffmpeg;
    if (!test_ffmpeg(&ffmpeg)) return test_skip("test_dead_tail_listed", "no ffmpeg.exe");
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    Path root = {};
    swprintf(root.s, MAX_PATH, L"%srekodr-tests-tail-%lu", temp, GetCurrentProcessId());
    Path video = path_join(root, L"video"), run = path_join(video, L"20260101-000000");
    SHCreateDirectoryExW(0, run.s, 0);
    write_whole_file(path_join(run, L"anchor.txt").s, "1700000000000000 30");
    wchar_t args[4096] = {};
    static const char *const vid[] = {"-hide_banner", "-loglevel", "error", "-nostdin", "-f", "lavfi", "-i",
                                      "testsrc=size=64x64:rate=30:duration=6", "-c:v", "libx264", "-g", "30", "-bf",
                                      "0", "-pix_fmt", "yuv420p", "-f", "segment", "-segment_time", "2",
                                      "-segment_format", "matroska", "-reset_timestamps", "0", "-segment_list_type",
                                      "csv", "-segment_list"};
    arg_list(args, COUNT(args), vid, COUNT(vid));
    cmd_arg(args, COUNT(args), path_join(run, L"list.csv").s);
    cmd_arg(args, COUNT(args), path_join(run, L"v_%05d.mkv").s);
    T(proc_run(ffmpeg.s, args, 60000, 0, 0) == 0);
    // The crash: the list without its last line, and the last segment cut short
    Path list = path_join(run, L"list.csv"), last = path_join(run, L"v_00002.mkv");
    write_whole_file(list.s, "v_00000.mkv,0.000000,2.000000\nv_00001.mkv,2.000000,4.000000\n");
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    T(GetFileAttributesExW(last.s, GetFileExInfoStandard, &fa));
    HANDLE h = CreateFileW(last.s, GENERIC_WRITE, 0, 0, OPEN_EXISTING, 0, 0);
    LARGE_INTEGER cut = {};
    cut.QuadPart = (i64)fa.nFileSizeLow * 3 / 4;
    SetFilePointerEx(h, cut, 0, FILE_BEGIN);
    SetEndOfFile(h);
    CloseHandle(h);

    cap_list_dead_tail(video, L"20260101-000100");
    ListLine l = {};
    T(list_last(run, &l) && l.num == 2);
    T(fabs(l.start - 4.0) < 0.001 && l.end > 4.5 && l.end < 6.0 + 0.001);
    char *text = read_file(list.s, 0);
    T(text && !strncmp(text, "v_00000.mkv,0.000000,2.000000\nv_00001.mkv,2.000000,4.000000\nv_00002.mkv,", 72));
    free(text);
    remove_tree(root);
}

// The buffer's drive full: told apart from an encoder failing, in the player's words, with the drive named
TEST(test_disk_full_text)
{
    static Capture c;
    c = {};
    T(!rec_out_of_space(c));
    str_set(c.recent[0], "[segment @ 0000020] Failed to write: No space left on device");
    c.recent_n = 1;
    T(rec_out_of_space(c));
    c = {};
    str_set(c.error, "There is not enough space on the disk.");
    T(rec_out_of_space(c));
    char text[MAX_PATH * 3 + 64];
    rec_full_text(Path{L"C:\\Windows"}, text, sizeof text);
    T(!strcmp(text, "Disk full: recording stopped, free space on C:"));
    T(rec_free_bytes(Path{L"C:\\Windows"}) > 0);
}

static void test_real_folders_guarded()
{
    T(g_tg_root_count >= 5);
    T(is_test_copy() && !tg_real(local_dir_from_env().s));
    const Path *ours[] = {&g_app.paths.config_dir, &g_app.paths.local_dir, &g_app.paths.share_dir,
                          &g_app.paths.link_dir,   &g_app.paths.settings,  &g_app.config.buffer_dir,
                          &g_app.config.save_dir};
    for (const Path *p : ours) T(!tg_real(p->s));
    wchar_t *local = 0;
    SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, 0, &local);
    Path real = {};
    swprintf(real.s, MAX_PATH, L"%s\\" APP_NAME L"\\buffer\\video\\x.mkv", local ? local : L"");
    CoTaskMemFree(local);
    T(tg_real(real.s));
    LONG blocked = g_tg_blocked;
    g_tg_quiet = true;
    T(!DeleteFileW(real.s) && GetLastError() == ERROR_ACCESS_DENIED);
    T(!_wfopen(real.s, L"ab"));
    T(CreateFileW(real.s, GENERIC_WRITE, 0, 0, OPEN_EXISTING, 0, 0) == INVALID_HANDLE_VALUE);
    T(g_tg_blocked == blocked + 3);
    g_tg_quiet = false;
    g_tg_blocked = blocked;
}

// A test copy whose REKODR_HOME is emptied stays one: the real Rekodr's pipe, mutex and window class are never named,
// and nothing is sent to a running Rekodr
TEST(test_home_stays)
{
    wchar_t home[MAX_PATH] = {};
    T(GetEnvironmentVariableW(L"REKODR_HOME", home, MAX_PATH) > 0);
    u32 h = test_home_hash();
    T(h != 0);
    SetEnvironmentVariableW(L"REKODR_HOME", 0);
    wchar_t pipe[64];
    pipe_name(pipe, COUNT(pipe));
    T(test_home_hash() == h && is_test_copy() && !test_without_home());
    T(wcscmp(pipe, REAL_PIPE) != 0);
    SetEnvironmentVariableW(L"REKODR_HOME", home);
    T(test_home_hash() == h);
}

// A process tests.exe starts (REKODR_TEST) that has no home ends at once, before it opens anything: it would be the
// real Rekodr. Started here with its own environment, so this one keeps its home.
TEST(test_child_without_home)
{
    wchar_t *env = GetEnvironmentStringsW();
    static wchar_t block[65536];
    i32 n = 0;
    for (const wchar_t *e = env; *e && n < 60000; e += wcslen(e) + 1) {
        if (!_wcsnicmp(e, L"REKODR_HOME=", 12)) continue;
        i32 len = (i32)wcslen(e) + 1;
        if (n + len >= 60000) break;
        memcpy(block + n, e, len * sizeof(wchar_t));
        n += len;
    }
    block[n] = 0;
    FreeEnvironmentStringsW(env);
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 32];
    GetModuleFileNameW(0, exe, MAX_PATH);
    swprintf(cmd, COUNT(cmd), L"\"%s\" record", exe);
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {};
    T(CreateProcessW(exe, cmd, 0, 0, FALSE, CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, block, 0, &si, &pi));
    DWORD code = 0;
    T(WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0 && GetExitCodeProcess(pi.hProcess, &code) && code == 1);
    if (pi.hProcess) TerminateProcess(pi.hProcess, 0), CloseHandle(pi.hProcess), CloseHandle(pi.hThread);
}

int main()
{
    tg_init(); // the real folders, before tests.exe makes its own home
    // tests.exe always runs in a home: one of its own, %TEMP%\rekodr-test-home-<pid>, when started without one. So it
    // never opens the clock, mappings, mutexes, pipes, credentials or folders of the Rekodr running on this PC, and the
    // workers and recorders it starts (it is both, as rekodr.exe is) share its home. REKODR_TEST marks every process
    // it starts: one of those without a home would be the real Rekodr, so it ends at once.
    wchar_t own_home[MAX_PATH] = {};
    bool started_by_tests = GetEnvironmentVariableW(L"REKODR_TEST", 0, 0) != 0;
    if (started_by_tests && !test_home_hash()) return 1;
    SetEnvironmentVariableW(L"REKODR_TEST", L"1");
    if (!SearchPathW(0, L"ffmpeg.exe", 0, MAX_PATH, g_test_ffmpeg.s, 0)) {
        wchar_t local[MAX_PATH];
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH))
            swprintf(g_test_ffmpeg.s, MAX_PATH, L"%s\\Microsoft\\WinGet\\Links\\ffmpeg.exe", local);
        if (GetFileAttributesW(g_test_ffmpeg.s) == INVALID_FILE_ATTRIBUTES) g_test_ffmpeg = {};
    }
    if (!GetEnvironmentVariableW(L"REKODR_HOME", 0, 0)) {
        wchar_t temp[MAX_PATH];
        GetTempPathW(MAX_PATH, temp);
        swprintf(own_home, MAX_PATH, L"%srekodr-test-home-%lu", temp, GetCurrentProcessId());
        SetEnvironmentVariableW(L"REKODR_HOME", own_home);
    }
    { // never the real Rekodr's names: its pipe, its window class's (main.cpp) and its mutex's are hashed off the home
        wchar_t pipe[64];
        pipe_name(pipe, COUNT(pipe));
        if (!test_home_hash() || !wcscmp(pipe, REAL_PIPE)) {
            printf("tests.exe: no test home, so it would name the real Rekodr's pipe and window; not run\n");
            return 1;
        }
    }
    char command[1024];
    command_from_args(command, sizeof command);
    i32 code = 0;
    if (export_command(command, &code)) return code;
    InitializeSRWLock(&g_log_lock);
    InitializeSRWLock(&g_events.lock);
    // and the recorder, for test_recorder_crash
    if (!strncmp(command, "record", 6)) return record_main(command + 6);
    remove_old_test_files();
    test_real_folders_guarded();
    char only[1024] = {};
    GetEnvironmentVariableA("REKODR_TESTS", only, sizeof only);
    for (i32 i = 0; i < g_test_count; i++) {
        if (only[0]) {
            const char *at = strstr(only, g_test_names[i]);
            size_t n = strlen(g_test_names[i]);
            bool listed = false;
            for (; at && !listed; at = strstr(at + 1, g_test_names[i]))
                listed = (at == only || at[-1] == ',') && (at[n] == ',' || !at[n]);
            if (!listed) continue;
        }
        g_tests[i]();
    }
    if (only[0]) printf("only %s (REKODR_TESTS)\n", only);
    test_real_folders_guarded();
    g_failed += g_tg_blocked;
    if (g_tg_blocked) printf("%ld changes to a real Rekodr's folders were refused (BLOCKED above)\n", g_tg_blocked);
    if (own_home[0]) {
        Path own = {};
        wcscpy_s(own.s, own_home);
        remove_tree(own);
        test_home_creds_end(own_home);
    }
    if (g_skipped) printf("%d tests skipped\n", g_skipped);
    static const char *const kinds[] = {"local", "hardware"};
    for (const char *kind : kinds) {
        i32 n = 0;
        for (i32 i = 0; i < g_skipped_env_n; i++) n += !strcmp(g_skipped_env[i][1], kind);
        if (!n) continue;
        printf("%d tests skipped that need %s:", n, kind);
        for (i32 i = 0; i < g_skipped_env_n; i++)
            if (!strcmp(g_skipped_env[i][1], kind)) printf(" %s", g_skipped_env[i][0]);
        printf("\n");
    }
    if (g_skipped && GetEnvironmentVariableW(L"REKODR_NO_SKIP", 0, 0)) {
        printf("REKODR_NO_SKIP: a skipped test fails this run\n");
        g_failed += g_skipped;
    }
    printf("%d checks, %d failed\n", g_checked, g_failed);
    return g_failed;
}
