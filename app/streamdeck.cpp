// Stream Deck: finding its app, a plugged-in deck and its plugin folder, and installing the Rekodr keys.

static const wchar_t SD_PLUGIN[] = L"dev.calvbot.rekodr.sdPlugin";

#pragma comment(lib, "setupapi.lib")

// Where `needle` is in `hay`, any case; null when it isn't.
static const wchar_t *wcs_find_i(const wchar_t *hay, const wchar_t *needle)
{
    size_t n = wcslen(needle);
    for (; *hay; hay++)
        if (!_wcsnicmp(hay, needle, n)) return hay;
    return 0;
}

// The program a command line starts: its first word, quoted or not.
static bool command_exe(const wchar_t *cmd, Path *out)
{
    while (*cmd == L' ') cmd++;
    const wchar_t *end = *cmd == L'"' ? wcschr(++cmd, L'"') : wcschr(cmd, L' ');
    size_t n = end ? (size_t)(end - cmd) : wcslen(cmd);
    if (!n || n >= COUNT(out->s)) return false;
    wmemcpy(out->s, cmd, n);
    out->s[n] = 0;
    return path_is_file(out->s);
}

// The program Windows opens a .streamDeckPlugin file with: Stream Deck, once installed.
static bool streamdeck_opener(Path *out)
{
    wchar_t progid[128], key[200], cmd[MAX_PATH * 2];
    DWORD n = sizeof progid;
    if (RegGetValueW(HKEY_CLASSES_ROOT, L".streamDeckPlugin", 0, RRF_RT_REG_SZ, 0, progid, &n)) return false;
    swprintf(key, COUNT(key), L"%s\\shell\\open\\command", progid);
    n = sizeof cmd;
    if (RegGetValueW(HKEY_CLASSES_ROOT, key, 0, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, 0, cmd, &n)) return false;
    return command_exe(cmd, out);
}

// Stream Deck's exe from its uninstall entry (any of Windows' lists): the folder it names, else its icon's file.
static bool streamdeck_uninstall_exe(Path *out)
{
    static const struct { HKEY root; REGSAM view; } LISTS[] = {
        {HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY}, {HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY}, {HKEY_CURRENT_USER, 0}};
    bool found = false;
    for (const auto &l : LISTS) {
        HKEY list;
        if (RegOpenKeyExW(l.root, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall", 0,
                          KEY_READ | l.view, &list))
            continue;
        wchar_t sub[256], name[256], where[MAX_PATH];
        for (DWORD i = 0; !found; i++) {
            DWORD sn = COUNT(sub);
            if (RegEnumKeyExW(list, i, sub, &sn, 0, 0, 0, 0)) break;
            DWORD n = sizeof name;
            if (RegGetValueW(list, sub, L"DisplayName", RRF_RT_REG_SZ, 0, name, &n) ||
                !wcs_find_i(name, L"Stream Deck"))
                continue;
            n = sizeof where;
            if (!RegGetValueW(list, sub, L"InstallLocation", RRF_RT_REG_SZ, 0, where, &n) && where[0]) {
                size_t k = wcslen(where);
                while (k && (where[k - 1] == L'\\' || where[k - 1] == L'"')) where[--k] = 0;
                swprintf(out->s, COUNT(out->s), L"%s\\StreamDeck.exe", where[0] == L'"' ? where + 1 : where);
                if (path_is_file(out->s)) found = true;
            }
            n = sizeof where;
            if (!found && !RegGetValueW(list, sub, L"DisplayIcon", RRF_RT_REG_SZ, 0, where, &n)) {
                if (wchar_t *comma = wcsrchr(where, L',')) *comma = 0; // "...StreamDeck.exe,0"
                found = command_exe(where, out);
            }
        }
        RegCloseKey(list);
        if (found) return true;
    }
    return false;
}

// Stream Deck's exe: where its installer puts it, else the program that opens its plugin files, else the one its
// uninstall entry names.
static bool streamdeck_exe(Path *out)
{
    wchar_t pf[MAX_PATH];
    if (GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH)) {
        swprintf(out->s, COUNT(out->s), L"%s\\Elgato\\StreamDeck\\StreamDeck.exe", pf);
        if (path_is_file(out->s)) return true;
    }
    return streamdeck_opener(out) || streamdeck_uninstall_exe(out);
}

// Whether a Stream Deck is plugged in: a present USB device of Elgato's (vendor 0FD9) that is a Stream Deck by its
// product number or by the name it reports. Elgato's capture cards share the vendor, so the vendor alone isn't enough.
static bool streamdeck_plugged_in()
{
    static const u16 PIDS[] = {0x0060, 0x0063, 0x006c, 0x006d, 0x0080, 0x0084, 0x0086, 0x008f,
                               0x0090, 0x009a, 0x00a5, 0x00aa, 0x00b8, 0x00b9, 0x00ba};
    // DEVPKEY_Device_BusReportedDeviceDesc: the product name the device itself reports ("Stream Deck XL")
    static const DEVPROPKEY BUS_DESC = {
        {0x540b947e, 0x8b40, 0x45bc, {0xa8, 0xa2, 0x6a, 0x0b, 0x89, 0x4c, 0xbd, 0xa2}}, 4};
    HDEVINFO set = SetupDiGetClassDevsW(0, L"USB", 0, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    SP_DEVINFO_DATA d = {sizeof d};
    wchar_t id[512], desc[256];
    for (DWORD i = 0; !found && SetupDiEnumDeviceInfo(set, i, &d); i++) {
        if (!SetupDiGetDeviceInstanceIdW(set, &d, id, COUNT(id), 0)) continue;
        const wchar_t *v = wcs_find_i(id, L"VID_0FD9&PID_");
        if (!v) continue;
        u16 pid = (u16)wcstoul(v + 13, 0, 16);
        for (u16 k : PIDS) found |= pid == k;
        DEVPROPTYPE type;
        if (!found && SetupDiGetDevicePropertyW(set, &d, &BUS_DESC, &type, (BYTE *)desc,
                                                sizeof desc, 0, 0) && type == DEVPROP_TYPE_STRING)
            found = wcs_find_i(desc, L"Stream Deck") != 0;
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

// Where Stream Deck loads plugins from, and the Rekodr plugin in it.
static Path streamdeck_plugin_dest()
{
    Path p = {};
    wchar_t ad[MAX_PATH];
    if (GetEnvironmentVariableW(L"APPDATA", ad, MAX_PATH))
        swprintf(p.s, COUNT(p.s), L"%s\\Elgato\\StreamDeck\\Plugins\\%s", ad, SD_PLUGIN);
    return p;
}

// The plugin that comes with rekodr: streamdeck\ in the exe's version folder (installed), next to the exe, or in the
// source tree (app\build\rekodr.exe).
static bool streamdeck_plugin_source(Path *out)
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(0, exe, MAX_PATH);
    wchar_t *slash = wcsrchr(exe, L'\\');
    if (slash) *slash = 0;
    wchar_t dirs[3][MAX_PATH];
    swprintf(dirs[0], MAX_PATH, L"%s\\%hs", exe, REKODR_VERSION);
    swprintf(dirs[1], MAX_PATH, L"%s", exe);
    swprintf(dirs[2], MAX_PATH, L"%s\\..\\..", exe);
    for (const wchar_t *d : dirs) {
        swprintf(out->s, COUNT(out->s), L"%s\\streamdeck\\%s\\manifest.json", d, SD_PLUGIN);
        if (path_is_file(out->s)) {
            *wcsrchr(out->s, L'\\') = 0;
            wchar_t full[MAX_PATH];
            if (GetFullPathNameW(out->s, MAX_PATH, full, 0)) wcscpy_s(out->s, full);
            return true;
        }
    }
    return false;
}

// The version in the manifest of the plugin folder `dir`; "" when it can't be read.
static void streamdeck_version(const Path &dir, char (&out)[32])
{
    out[0] = 0;
    i64 n = 0;
    char *text = read_file(path_join(dir, L"manifest.json").s, &n);
    if (!text) return;
    if (!json_path(text, n, "Version", out, sizeof out) || !isdigit((u8)out[0])) out[0] = 0;
    free(text);
}

static i32 version_cmp(const char *a, const char *b); // ui.cpp

// Whether the plugin in `installed` is an older one than the one in `ours`. Not when either version can't be read.
static bool streamdeck_older(const Path &installed, const Path &ours)
{
    char a[32], b[32];
    streamdeck_version(installed, a);
    streamdeck_version(ours, b);
    return a[0] && b[0] && version_cmp(a, b) < 0;
}

// The plugin as Stream Deck's own install file: `dir` zipped under its folder's name into `zip`, every file stored
// as is. Stream Deck installs a .streamDeckPlugin when it is opened. Returns false when a file can't be read or the
// zip written.
static u32 zip_crc(const u8 *p, size_t n)
{
    static u32 table[256];
    if (!table[1])
        for (u32 i = 0; i < 256; i++) {
            u32 c = i;
            for (i32 k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    u32 c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xff] ^ (c >> 8);
    return c ^ 0xffffffffu;
}

struct ZipOut {
    FILE *f;
    u8 *dir;   // the central directory, written at the end
    u32 dir_n, dir_cap, count, at;
    bool ok;
};

static void zip_put(u8 *b, u32 v, i32 n)
{
    for (i32 i = 0; i < n; i++) b[i] = (u8)(v >> (8 * i));
}

static void zip_file(ZipOut &z, const wchar_t *path, const char *name)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    LARGE_INTEGER size = {};
    if (h == INVALID_HANDLE_VALUE || !GetFileSizeEx(h, &size) || size.QuadPart > (64 << 20)) {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        z.ok = false;
        return;
    }
    u32 n = (u32)size.QuadPart, nl = (u32)strlen(name);
    u8 *data = (u8 *)malloc(n ? n : 1);
    DWORD got = 0;
    bool read = ReadFile(h, data, n, &got, 0) && got == n;
    CloseHandle(h);
    if (!read) {
        free(data);
        z.ok = false;
        return;
    }
    u8 local[30] = {};
    zip_put(local, 0x04034b50, 4);
    zip_put(local + 4, 20, 2);
    zip_put(local + 6, 0x0800, 2); // names are UTF-8; method 0, stored
    zip_put(local + 12, (2026 - 1980) << 9 | 1 << 5 | 1, 2);
    zip_put(local + 14, zip_crc(data, n), 4);
    zip_put(local + 18, n, 4);
    zip_put(local + 22, n, 4);
    zip_put(local + 26, nl, 2);
    z.ok &= fwrite(local, 1, 30, z.f) == 30 && fwrite(name, 1, nl, z.f) == nl && fwrite(data, 1, n, z.f) == n;
    free(data);
    if (z.dir_n + 46 + nl > z.dir_cap) {
        z.dir_cap = (z.dir_n + 46 + nl) * 2;
        z.dir = (u8 *)realloc(z.dir, z.dir_cap);
    }
    u8 *e = z.dir + z.dir_n;
    memset(e, 0, 46);
    zip_put(e, 0x02014b50, 4);
    zip_put(e + 4, 20, 2);
    memcpy(e + 6, local + 4, 26);
    zip_put(e + 42, z.at, 4);
    memcpy(e + 46, name, nl);
    z.dir_n += 46 + nl;
    z.at += 30 + nl + n;
    z.count++;
}

static void zip_walk(ZipOut &z, const wchar_t *dir, const char *prefix)
{
    wchar_t pat[MAX_PATH];
    swprintf(pat, MAX_PATH, L"%s\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(pat, &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        wchar_t path[MAX_PATH];
        char name[MAX_PATH * 3], leaf[MAX_PATH * 3];
        swprintf(path, MAX_PATH, L"%s\\%s", dir, fd.cFileName);
        wide_to_utf8(fd.cFileName, leaf, sizeof leaf);
        snprintf(name, sizeof name, "%s/%s", prefix, leaf);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) zip_walk(z, path, name);
        else zip_file(z, path, name);
    } while (z.ok && FindNextFileW(f, &fd));
    FindClose(f);
}

static bool zip_folder(const wchar_t *dir, const wchar_t *zip)
{
    char top[MAX_PATH * 3];
    const wchar_t *leaf = wcsrchr(dir, L'\\');
    wide_to_utf8(leaf ? leaf + 1 : dir, top, sizeof top);
    ZipOut z = {};
    z.ok = true;
    if (_wfopen_s(&z.f, zip, L"wb") || !z.f) return false;
    zip_walk(z, dir, top);
    u8 end[22] = {};
    zip_put(end, 0x06054b50, 4);
    zip_put(end + 8, z.count, 2);
    zip_put(end + 10, z.count, 2);
    zip_put(end + 12, z.dir_n, 4);
    zip_put(end + 16, z.at, 4);
    z.ok &= z.count > 0 && fwrite(z.dir, 1, z.dir_n, z.f) == z.dir_n && fwrite(end, 1, 22, z.f) == 22;
    z.ok &= fclose(z.f) == 0;
    free(z.dir);
    if (!z.ok) DeleteFileW(zip);
    return z.ok;
}

// Copies the plugin into Stream Deck's plugins (replacing an older copy) and restarts Stream Deck so it loads it.
// Stream Deck ignores a polite close, so it's ended. For a Stream Deck that doesn't open plugin files.
static bool streamdeck_copy_restart(const Path &src, const Path &sd, char *msg, i32 cap)
{
    Path dest = streamdeck_plugin_dest();
    if (DWORD pid = process_find(L"StreamDeck.exe")) {
        if (HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid)) {
            TerminateProcess(h, 0);
            WaitForSingleObject(h, 5000);
            CloseHandle(h);
        }
    }
    // SHFileOperation wants double-0-terminated lists; copying the folder into Plugins makes Plugins\<id>
    wchar_t from[MAX_PATH + 2] = {}, to[MAX_PATH + 2] = {};
    wcscpy_s(from, src.s);
    wcscpy_s(to, dest.s);
    *wcsrchr(to, L'\\') = 0;
    SHCreateDirectoryExW(0, to, 0);
    SHFILEOPSTRUCTW op = {};
    op.wFunc = FO_COPY;
    op.pFrom = from;
    op.pTo = to;
    op.fFlags = FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR | FOF_NOERRORUI | FOF_SILENT;
    if (SHFileOperationW(&op) != 0 || op.fAnyOperationsAborted) {
        snprintf(msg, cap, "Couldn't copy the plugin into Stream Deck's folder");
        log_line("integrations: copying the Stream Deck plugin failed");
        return false;
    }
    shell_execute(sd.s, 0, 0, SW_SHOWMINNOACTIVE);
    log_line("integrations: Stream Deck plugin copied in, Stream Deck restarted");
    snprintf(msg, cap, "Installed. Stream Deck restarted: drag the " APP_NAME " keys from its list");
    return true;
}

// Installs the plugin the way Stream Deck installs any: its .streamDeckPlugin file, made from the plugin that comes
// with Rekodr, is opened, and Stream Deck (started if it isn't running) installs and loads it, asking first when
// it replaces a copy. A Stream Deck that doesn't open plugin files gets a copy and a restart. A plugin linked to the
// source tree (a developer's) is left as it is.
static bool streamdeck_install(char *msg, i32 cap)
{
    Path src, sd, opener;
    if (!streamdeck_plugin_source(&src)) {
        snprintf(msg, cap, "The plugin isn't next to rekodr.exe");
        return false;
    }
    if (!streamdeck_exe(&sd)) {
        snprintf(msg, cap, "Install Stream Deck first");
        return false;
    }
    Path dest = streamdeck_plugin_dest();
    DWORD attr = GetFileAttributesW(dest.s);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        log_line("integrations: the Stream Deck plugin is linked to the source; left as it is");
        snprintf(msg, cap, "The keys are linked to the source tree");
        return true;
    }
    if (!streamdeck_opener(&opener)) return streamdeck_copy_restart(src, sd, msg, cap);
    wchar_t file[MAX_PATH];
    swprintf(file, MAX_PATH, L"%s\\%s", g_app.paths.local_dir.s, L"dev.calvbot.rekodr.streamDeckPlugin");
    if (!zip_folder(src.s, file)) {
        log_line("integrations: making the Stream Deck plugin file failed; copying it in");
        return streamdeck_copy_restart(src, sd, msg, cap);
    }
    INT_PTR r = shell_execute(file, 0, 0, SW_SHOWNORMAL);
    if (r <= 32) {
        log_line("integrations: opening the Stream Deck plugin file failed (%d); copying it in", (int)r);
        return streamdeck_copy_restart(src, sd, msg, cap);
    }
    log_line("integrations: Stream Deck plugin file opened in Stream Deck");
    snprintf(msg, cap, "Stream Deck is installing the keys: drag them from its " APP_NAME " list");
    return true;
}

// What Options' Integrations tab shows about Stream Deck. A worker looks while the tab is shown, so the UI thread
// never waits on the process list, the registry, the USB devices or an install. Processes and the plugin folder
// are looked at once a second; Stream Deck itself (its exe, a plugged-in deck) when the tab comes into view and
// every 5 seconds, so one installed or plugged in while Rekodr runs shows up.
struct StreamDeckStatus {
    bool known; // looked at least once
    bool have, device, running, plugin_in, plugin_with_us;
    bool plugin_old; // the installed plugin is older than the one that comes with Rekodr
    bool busy;  // Install keys is running
    bool msg_error;
    char msg[160]; // what the last Install keys said
};

static struct {
    SRWLOCK          lock; // over st
    StreamDeckStatus st;
    volatile LONG    worker;  // the worker runs
    volatile LONG    install; // Install keys was clicked
    volatile LONG64  asked;   // GetTickCount64 of the tab's last frame
} g_sd;

static DWORD WINAPI streamdeck_worker(void *)
{
    u64 looked = 0, checked = 0;
    bool have = false, device = false;
    while (GetTickCount64() - (u64)g_sd.asked < 1000) {
        bool changed = false;
        if (InterlockedExchange(&g_sd.install, 0)) {
            char msg[160];
            bool ok = streamdeck_install(msg, sizeof msg);
            AcquireSRWLockExclusive(&g_sd.lock);
            str_set(g_sd.st.msg, msg);
            g_sd.st.msg_error = !ok;
            g_sd.st.busy = false;
            ReleaseSRWLockExclusive(&g_sd.lock);
            looked = checked = 0;
            changed = true;
        }
        u64 now = GetTickCount64();
        if (!looked || now - looked >= 5000) {
            looked = now;
            Path p;
            have = streamdeck_exe(&p);
            device = streamdeck_plugged_in();
        }
        if (!checked || now - checked >= 1000) {
            checked = now;
            Path p, dest = streamdeck_plugin_dest();
            wchar_t manifest[MAX_PATH];
            swprintf(manifest, MAX_PATH, L"%s\\manifest.json", dest.s);
            bool running = process_find(L"StreamDeck.exe") != 0, plugin_in = dest.s[0] && path_is_file(manifest);
            bool with_us = streamdeck_plugin_source(&p), old = plugin_in && with_us && streamdeck_older(dest, p);
            AcquireSRWLockExclusive(&g_sd.lock);
            StreamDeckStatus &st = g_sd.st;
            changed = changed || !st.known || st.have != have || st.device != device || st.running != running ||
                      st.plugin_in != plugin_in || st.plugin_with_us != with_us ||
                      st.plugin_old != old;
            st.known = true;
            st.have = have, st.device = device, st.running = running, st.plugin_in = plugin_in;
            st.plugin_with_us = with_us, st.plugin_old = old;
            ReleaseSRWLockExclusive(&g_sd.lock);
        }
        if (changed) lib_wake_post();
        Sleep(50);
    }
    InterlockedExchange(&g_sd.worker, 0);
    return 0;
}

// The tab's view of Stream Deck, called each frame it's shown; `install` starts Install keys.
static StreamDeckStatus streamdeck_status(bool install = false)
{
    InterlockedExchange64(&g_sd.asked, (LONG64)GetTickCount64());
    AcquireSRWLockExclusive(&g_sd.lock);
    if (install) {
        g_sd.st.busy = true;
        InterlockedExchange(&g_sd.install, 1);
    }
    StreamDeckStatus st = g_sd.st;
    ReleaseSRWLockExclusive(&g_sd.lock);
    if (!InterlockedExchange(&g_sd.worker, 1)) CloseHandle(thread_start(streamdeck_worker, 0));
    return st;
}
