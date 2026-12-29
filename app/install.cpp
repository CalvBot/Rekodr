// Installing and uninstalling, done by rekodr.exe itself in a small window of its own. It installs per user, with
// no admin rights:
//   rekodr-setup.exe, under any name (or rekodr.exe install)
//       asks once, with the folder it goes in (%LOCALAPPDATA%\Programs\Rekodr at first, or where Rekodr is
//       installed already; the player can type or pick another), quits a Rekodr that's running, unpacks its payload
//       into <folder>\<version> and copies this exe there as rekodr.exe (see "The setup's payload" below), adds the
//       Start menu shortcut and the Apps entry, and starts the installed copy. Start with Windows is asked by the
//       first-run setup, not here: each start of the installed copy sets it from the settings (options.cpp).
//   rekodr.exe uninstall (the Apps entry's uninstall command)
//       quits Rekodr, removes everything the install added and deletes Rekodr's caches, logs and FFmpeg. Clips,
//       sessions and footage are always kept. The player's settings are kept unless they tick "Also remove my
//       settings" (settings_reset), and the replay buffer and old buffer folders are deleted unless they tick "Keep
//       the replay buffer". A reinstall picks up what was kept. What isn't kept is deleted outright.
//   rekodr.exe reset-settings (Options' Reset all settings)
//       quits Rekodr, clears its settings (settings_reset) and starts it again if it was running, at its first-run
//       setup.
//
// REKODR_INSTALL_DIR (for tests) puts the program folder and the Start menu under that folder, and writes the
// registry values into <it>\registry.ini instead of the registry, so nothing outside it changes. It needs
// REKODR_HOME too, so that the data it would delete and the Rekodr it quits are a test copy's. Its window opens on
// the rightmost monitor without taking the focus; with REKODR_INSTALL_ANSWER it opens none (install_box).

static const wchar_t INSTALL_RUN_KEY[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t INSTALL_APPS_KEY[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\rekodr";

struct InstallPlace {
    bool test;     // REKODR_INSTALL_DIR is set
    Path root;     // the test folder
    Path dir;      // the program folder
    Path exe;      // dir\rekodr.exe
    Path old_exe;  // dir\rekodr.old.exe, the copy moved aside while it may still be running
    Path shortcut; // the Start menu's rekodr.lnk
    bool installed; // dir is an installed Rekodr's (the Apps entry's InstallLocation), not the default
};

static InstallPlace install_place()
{
    InstallPlace p = {};
    p.test = GetEnvironmentVariableW(L"REKODR_INSTALL_DIR", p.root.s, MAX_PATH) && p.root.s[0];
    wchar_t *programs = 0, *menu = 0;
    if (p.test) {
        swprintf(p.dir.s, MAX_PATH, L"%s\\Programs\\" APP_NAME, p.root.s);
        swprintf(p.shortcut.s, MAX_PATH, L"%s\\Start Menu\\Programs\\" APP_NAME ".lnk", p.root.s);
    } else {
        SHGetKnownFolderPath(FOLDERID_UserProgramFiles, KF_FLAG_CREATE, 0, &programs);
        SHGetKnownFolderPath(FOLDERID_Programs, 0, 0, &menu);
        swprintf(p.dir.s, MAX_PATH, L"%s\\" APP_NAME, programs ? programs : L".");
        swprintf(p.shortcut.s, MAX_PATH, L"%s\\" APP_NAME ".lnk", menu ? menu : L".");
        CoTaskMemFree(programs);
        CoTaskMemFree(menu);
    }
    // Rekodr installed already: its own folder, the Apps entry's InstallLocation, wherever the player put it
    wchar_t at[MAX_PATH] = {};
    if (p.test) {
        GetPrivateProfileStringW(INSTALL_APPS_KEY, L"InstallLocation", L"", at, MAX_PATH,
                                 path_join(p.root, L"registry.ini").s);
    } else {
        DWORD bytes = sizeof at;
        if (RegGetValueW(HKEY_CURRENT_USER, INSTALL_APPS_KEY, L"InstallLocation", RRF_RT_REG_SZ, 0, at, &bytes) !=
            ERROR_SUCCESS)
            at[0] = 0;
    }
    p.installed = at[0] != 0;
    if (p.installed) wcscpy_s(p.dir.s, at);
    p.exe = path_join(p.dir, L"rekodr.exe");
    p.old_exe = path_join(p.dir, L"rekodr.old.exe");
    return p;
}

// Whether this process is the installed rekodr.exe
static bool install_is_self()
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(0, exe, MAX_PATH);
    return !_wcsicmp(exe, install_place().exe.s);
}

// ---------------------------------------------------------------------------------------------------------------
// The setup's payload. rekodr-setup.exe is rekodr.exe with the files it needs beside it (FFmpeg's DLLs, ffmpeg\ with
// FFmpeg's licences and source pointer, rekodr_df.dll with deepfilter\ holding its licences, licences\ with
// those of Rekodr and of what is built into the exe, and streamdeck\) appended after the image, where Windows doesn't
// load them; pack.ps1 writes it. The program folder holds the exe and, per version, a folder named after it
// (Programs\Rekodr\0.3.1\) with those files, which uninstall deletes whole: an install or an update unpacks the
// payload there and puts the whole setup in place as rekodr.exe, so the exe's path (the Run value, the Start menu
// shortcut, the Apps entry) never changes. A start that finds the folder missing or without all its DLLs unpacks it
// itself (setup_files_ready): the updater of 0.3.1 and before only puts the exe in place. The exe loads FFmpeg
// (delay-loaded) and rekodr_df.dll from its version's folder, or from beside it when there is none (app\build).
//
// The payload, little-endian, after the image:
//   per file: u32 name bytes, the name (relative, \ or /), u64 size, u64 stored bytes, then the stored bytes:
//             the file itself when stored == size, else the file compressed with LZMS (Windows' Compression API,
//             buffer mode)
//   zero bytes, so the file's length is a multiple of 8
//   trailer:  u64 where the payload starts, u64 its bytes up to the padding, "RKSETUP1"
// A signed setup has its signature after the trailer (the security directory points at it), and signing may pad
// before it, so the trailer is looked for up to 7 bytes before where the signature starts.

static const char SETUP_MAGIC[8] = {'R', 'K', 'S', 'E', 'T', 'U', 'P', '1'};
static const i64 SETUP_MAX_FILE = 256ll << 20;

// Where the image's appended data ends: where the signature starts, or the end of the file.
static i64 setup_data_end(HANDLE f)
{
    LARGE_INTEGER size = {};
    GetFileSizeEx(f, &size);
    IMAGE_DOS_HEADER dos = {};
    IMAGE_NT_HEADERS64 nt = {};
    DWORD got = 0;
    LARGE_INTEGER at = {};
    if (!SetFilePointerEx(f, at, 0, FILE_BEGIN) || !ReadFile(f, &dos, sizeof dos, &got, 0) || got != sizeof dos ||
        dos.e_magic != IMAGE_DOS_SIGNATURE)
        return size.QuadPart;
    at.QuadPart = dos.e_lfanew;
    if (!SetFilePointerEx(f, at, 0, FILE_BEGIN) || !ReadFile(f, &nt, sizeof nt, &got, 0) || got != sizeof nt ||
        nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return size.QuadPart;
    const IMAGE_DATA_DIRECTORY &sec = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_SECURITY];
    if (sec.Size && sec.VirtualAddress && sec.VirtualAddress <= size.QuadPart) return sec.VirtualAddress;
    return size.QuadPart;
}

// The payload in an open setup file: where it starts and its bytes. False when the file has none.
static bool setup_payload(HANDLE f, i64 *start, i64 *bytes)
{
    i64 end = setup_data_end(f);
    u8 tail[32] = {};
    i64 from = end - (i64)sizeof tail;
    if (from < 0) return false;
    LARGE_INTEGER at = {};
    at.QuadPart = from;
    DWORD got = 0;
    if (!SetFilePointerEx(f, at, 0, FILE_BEGIN) || !ReadFile(f, tail, sizeof tail, &got, 0) || got != sizeof tail)
        return false;
    for (i32 pad = 0; pad < 8; pad++) {
        const u8 *t = tail + sizeof tail - 24 - pad;
        if (memcmp(t + 16, SETUP_MAGIC, 8)) continue;
        i64 s, n;
        memcpy(&s, t, 8);
        memcpy(&n, t + 8, 8);
        if (s <= 0 || n < 0 || s + n > end - 24 - pad) return false;
        *start = s;
        *bytes = n;
        return true;
    }
    return false;
}

// Whether `name`, a payload file's name, stays inside the folder it's unpacked to: relative, no "..", no drive or
// stream. Turns / into \.
static bool setup_name_ok(wchar_t *name)
{
    if (!name[0] || name[0] == L'\\' || name[0] == L'/' || wcschr(name, L':')) return false;
    for (wchar_t *c = name; *c; c++)
        if (*c == L'/') *c = L'\\';
    for (const wchar_t *part = name; *part;) {
        const wchar_t *e = wcschr(part, L'\\');
        size_t n = e ? (size_t)(e - part) : wcslen(part);
        if (!n || (n == 1 && part[0] == L'.') || (n == 2 && part[0] == L'.' && part[1] == L'.')) return false;
        part += n + (e ? 1 : 0);
    }
    return true;
}

static bool setup_read(HANDLE f, void *out, i64 n)
{
    for (u8 *p = (u8 *)out; n > 0;) {
        DWORD got = 0, want = n > (1 << 30) ? (1 << 30) : (DWORD)n;
        if (!ReadFile(f, p, want, &got, 0) || !got) return false;
        p += got;
        n -= got;
    }
    return true;
}

// The next file of a payload, `left` bytes before its end: its name (as stored, and for Windows), its size, and its
// bytes as stored, which the file pointer is at then. False when the payload is damaged.
static bool setup_next(HANDLE f, i64 *left, char (&name8)[MAX_PATH], Path *name, i64 *size, i64 *packed)
{
    u32 n = 0;
    memset(name8, 0, sizeof name8);
    if (!(*left >= 4 && setup_read(f, &n, 4) && n && n < sizeof name8 && *left >= 4 + n + 16 &&
          setup_read(f, name8, n) && setup_read(f, size, 8) && setup_read(f, packed, 8) && *size >= 0 && *packed >= 0 &&
          *size <= SETUP_MAX_FILE && *packed <= *size && *left >= 4 + n + 16 + *packed))
        return false;
    *name = {};
    utf8_to_wide(name8, name->s, MAX_PATH);
    if (!setup_name_ok(name->s)) return false;
    *left -= 4 + n + 16 + *packed;
    return true;
}

// Calls fn(name, size) for each file of `setup`'s payload, without unpacking any. False when it has none, or it is
// damaged (after the files before the damage).
template <class F> static bool setup_each(const wchar_t *setup, F &&fn)
{
    HANDLE f = CreateFileW(setup, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
    if (f == INVALID_HANDLE_VALUE) return false;
    i64 start = 0, left = 0;
    LARGE_INTEGER at = {};
    bool ok = setup_payload(f, &start, &left);
    at.QuadPart = start;
    ok = ok && SetFilePointerEx(f, at, 0, FILE_BEGIN);
    while (ok && left > 0) {
        char name8[MAX_PATH];
        Path name;
        i64 size = 0, packed = 0;
        ok = setup_next(f, &left, name8, &name, &size, &packed);
        if (!ok) break;
        fn(name, size);
        at.QuadPart = packed;
        ok = SetFilePointerEx(f, at, 0, FILE_CURRENT);
    }
    CloseHandle(f);
    return ok;
}

// Windows' error `e` in words the player knows, else its number
static const char *setup_error(DWORD e, char (&out)[40])
{
    if (e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL) return "the drive is full";
    if (e == ERROR_ACCESS_DENIED || e == ERROR_WRITE_PROTECT) return "Windows doesn't allow it";
    snprintf(out, sizeof out, "error %lu", e);
    return out;
}

// Whether `dir` has the payload's file `name`, all `size` bytes of it
static bool setup_has(const Path &dir, const Path &name, i64 size)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    return GetFileAttributesExW(path_join(dir, name.s).s, GetFileExInfoStandard, &a) &&
           !(a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
           ((i64)a.nFileSizeHigh << 32 | a.nFileSizeLow) == size;
}

static bool setup_is_dll(const Path &name)
{
    size_t n = wcslen(name.s);
    return n > 4 && !_wcsicmp(name.s + n - 4, L".dll");
}

// Whether the version folder `dir` has every DLL of `setup`'s payload: what Rekodr can't run without
static bool setup_complete(const wchar_t *setup, const Path &dir)
{
    bool all = true;
    return setup_each(setup, [&](const Path &name, i64 size) {
               if (setup_is_dll(name)) all = all && setup_has(dir, name, size);
           }) && all;
}

// When set on this thread, asked before each file: true stops the unpack, which then fails (update.cpp's game check)
static thread_local bool (*t_setup_stop)();

// Unpacks the payload of `setup` into the folder `dest`, which exists. False with `err` set when the setup has no
// payload or it can't be read or written, or t_setup_stop stopped it.
static bool setup_extract(const wchar_t *setup, const wchar_t *dest, char *err, i32 cap)
{
    HANDLE f = CreateFileW(setup, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
    if (f == INVALID_HANDLE_VALUE) {
        snprintf(err, cap, "couldn't open %ls (%lu)", setup, GetLastError());
        return false;
    }
    i64 start = 0, bytes = 0, files = 0;
    bool ok = setup_payload(f, &start, &bytes);
    if (!ok) snprintf(err, cap, "%ls carries no FFmpeg: install from rekodr-setup.exe", setup);
    DECOMPRESSOR_HANDLE dec = 0;
    if (ok && !CreateDecompressor(COMPRESS_ALGORITHM_LZMS, 0, &dec)) {
        snprintf(err, cap, "no LZMS decompressor (%lu)", GetLastError());
        ok = false;
    }
    LARGE_INTEGER at = {};
    at.QuadPart = start;
    if (ok && !SetFilePointerEx(f, at, 0, FILE_BEGIN)) ok = false;
    u8 *stored = 0, *raw = 0;
    for (i64 left = bytes; ok && left > 0;) {
        if (t_setup_stop && t_setup_stop()) {
            snprintf(err, cap, "stopped after %lld files", (long long)files);
            ok = false;
            break;
        }
        char name8[MAX_PATH];
        i64 size = 0, packed = 0;
        Path name = {};
        ok = setup_next(f, &left, name8, &name, &size, &packed);
        if (!ok) {
            snprintf(err, cap, "the payload is damaged after %lld files", (long long)files);
            break;
        }
        stored = (u8 *)malloc(packed ? (size_t)packed : 1);
        raw = packed == size ? stored : (u8 *)malloc(size ? (size_t)size : 1);
        SIZE_T out_n = 0;
        ok = stored && raw && setup_read(f, stored, packed) &&
             (packed == size || (Decompress(dec, stored, (SIZE_T)packed, raw, (SIZE_T)size, &out_n) && out_n == (SIZE_T)size));
        if (!ok) snprintf(err, cap, "couldn't unpack %s from the payload", name8);
        Path to = {};
        swprintf(to.s, MAX_PATH, L"%s\\%s", dest, name.s);
        if (ok) {
            Path parent = to;
            *wcsrchr(parent.s, L'\\') = 0;
            SHCreateDirectoryExW(0, parent.s, 0);
            HANDLE out = CreateFileW(to.s, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
            DWORD wrote = 0;
            ok = out != INVALID_HANDLE_VALUE && WriteFile(out, raw, (DWORD)size, &wrote, 0) && wrote == (DWORD)size;
            // On the disk before the folder gets its name: a power cut can't leave a DLL of the right size, empty
            if (ok && setup_is_dll(name)) ok = FlushFileBuffers(out) != 0;
            DWORD e = GetLastError();
            char why[40];
            if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
            if (!ok) snprintf(err, cap, "couldn't write %ls (%s)", to.s, setup_error(e, why));
        }
        if (raw != stored) free(raw);
        free(stored);
        stored = raw = 0;
        files++;
    }
    if (dec) CloseDecompressor(dec);
    CloseHandle(f);
    return ok;
}

static void install_delete_now(const wchar_t *dir);
static i64 install_dir_bytes(const Path &dir);
static bool rec_end_left(const Path &exe); // record.cpp

// What an uninstall couldn't delete (install_delete_now, old buffers, the exe): the first few, and how many in all
static Path g_install_left[3];
static i32  g_install_left_n;
static void install_left_add(const wchar_t *path)
{
    if (g_install_left_n < COUNT(g_install_left)) wcscpy_s(g_install_left[g_install_left_n].s, path);
    g_install_left_n++;
}

// Whether `name` is a version folder's name: digits with dots between ("0.3.1"), or one being unpacked (".part").
static bool setup_version_name(const wchar_t *name, bool *part)
{
    size_t n = wcslen(name);
    *part = n > 5 && !_wcsicmp(name + n - 5, L".part");
    if (*part) n -= 5;
    if (!n || !iswdigit(name[0]) || !iswdigit(name[n - 1])) return false;
    for (size_t i = 0; i < n; i++)
        if (!iswdigit(name[i]) && name[i] != L'.') return false;
    return true;
}

// While dir\<version>.part is being unpacked, dir\<version>.part.lock is held open beside it: deleted on close, so a
// setup that crashed leaves none. The lock is outside the folder, which can't be renamed with a file in it open.
static HANDLE setup_part_lock(const wchar_t *part)
{
    Path lock = {};
    swprintf(lock.s, MAX_PATH, L"%s.lock", part);
    return CreateFileW(lock.s, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, 0, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, 0);
}

// The same once whoever else is unpacking there is done, waited for up to `wait_ms`
static HANDLE setup_part_lock_wait(const wchar_t *part, DWORD wait_ms)
{
    for (u64 t0 = GetTickCount64();; Sleep(50)) {
        HANDLE h = setup_part_lock(part);
        if (h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_SHARING_VIOLATION || GetTickCount64() - t0 >= wait_ms)
            return h;
    }
}

static bool setup_part_locked(const wchar_t *part)
{
    Path lock = {};
    swprintf(lock.s, MAX_PATH, L"%s.lock", part);
    return GetFileAttributesW(lock.s) != INVALID_FILE_ATTRIBUTES;
}

// Deletes the version folders in `dir` other than `keep`'s: all of them (an install, an uninstall with keep ""), or
// only older ones (at start: an update ready to swap in, or the one an update rolled back from, stays until a newer
// copy starts). Half-unpacked ones go too, except one a setup or an update is unpacking now (setup_part_lock).
static void setup_versions_tidy(const wchar_t *dir, const char *keep, bool older_only)
{
    WIN32_FIND_DATAW fd;
    Path all = {};
    swprintf(all.s, MAX_PATH, L"%s\\*", dir);
    HANDLE h = FindFirstFileW(all.s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        bool part = false;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            !setup_version_name(fd.cFileName, &part))
            continue;
        char v[64] = {};
        wide_to_utf8(fd.cFileName, v, sizeof v);
        bool go = part || (keep[0] ? (older_only ? version_cmp(v, keep) < 0 : strcmp(v, keep) != 0) : true);
        if (!go) continue;
        Path p = {};
        swprintf(p.s, MAX_PATH, L"%s\\%s", dir, fd.cFileName);
        if (part && setup_part_locked(p.s)) {
            log_line("install: %ls is being unpacked: left alone", p.s);
            continue;
        }
        install_delete_now(p.s);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Whether `need` bytes fit in the `room` a drive has, with 16 MB to spare. False with `err` set.
static bool setup_fits(i64 need, i64 room, const wchar_t *dir, char *err, i32 cap)
{
    need += 16ll << 20;
    if (room >= need) return true;
    snprintf(err, cap, "the drive of %ls is full: it needs %lld MB free and has %lld MB", dir,
             (long long)((need + (1 << 20) - 1) >> 20), (long long)(room >> 20));
    return false;
}

static const DWORD SETUP_LOCK_WAIT_MS = 120000; // another copy's unpack waited for, on a slow drive too

// setup_unpack's work, with the lock held: into `part`, then renamed to `to` over what was there. A virus scanner
// reading a file just unpacked holds the folder's rename up; it is tried again for up to 2 seconds.
static bool setup_unpack_locked(const wchar_t *setup, const wchar_t *dir, const Path &to, const Path &part, bool fill,
                                char *err, i32 cap)
{
    if (fill && path_exists(to.s) && setup_complete(setup, to)) return true;
    install_delete_now(part.s);
    i64 need = 0;
    setup_each(setup, [&](const Path &, i64 size) { need += size; }); // a damaged one: setup_extract says so
    ULARGE_INTEGER room = {};
    if (GetDiskFreeSpaceExW(dir, &room, 0, 0) && !setup_fits(need, (i64)room.QuadPart, dir, err, cap)) return false;
    if (!CreateDirectoryW(part.s, 0)) {
        snprintf(err, cap, "couldn't make %ls (%lu)", part.s, GetLastError());
        return false;
    }
    if (!setup_extract(setup, part.s, err, cap)) {
        install_delete_now(part.s);
        return false;
    }
    if (fill && path_exists(to.s)) {
        setup_each(setup, [&](const Path &name, i64 size) {
            if (setup_has(to, name, size)) return;
            Path file = path_join(to, name.s), parent = file;
            *wcsrchr(parent.s, L'\\') = 0;
            SHCreateDirectoryExW(0, parent.s, 0);
            if (!MoveFileExW(path_join(part, name.s).s, file.s, MOVEFILE_REPLACE_EXISTING))
                log_line("install: couldn't put %ls in place (%lu)", file.s, GetLastError());
        });
        install_delete_now(part.s);
        if (!setup_complete(setup, to)) {
            snprintf(err, cap, "couldn't put the missing files in %ls", to.s);
            return false;
        }
        log_line("install: unpacked what was missing in %ls", to.s);
        return true;
    }
    install_delete_now(to.s);
    DWORD e = 0;
    for (i32 i = 0; !MoveFileExW(part.s, to.s, 0); i++) {
        e = GetLastError();
        if (i == 40 || (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION)) break;
        e = 0;
        Sleep(50);
    }
    if (e) {
        install_delete_now(part.s);
        snprintf(err, cap, "couldn't put %ls in place (%lu)", to.s, e);
        return false;
    }
    log_line("install: unpacked %ls into %ls", setup, to.s);
    return true;
}

// Unpacks `setup`'s payload into dir\<version>, through dir\<version>.part.
// One copy unpacks at a time (setup_part_lock); the others wait for it. With `fill` (a start) a folder that has every
// DLL by then is left as it is, and one that hasn't keeps the files it has and gets the missing ones: a recorder may
// be running from it.
static bool setup_unpack(const wchar_t *setup, const wchar_t *dir, const char *version, char *err, i32 cap,
                         bool fill = false, DWORD wait_ms = SETUP_LOCK_WAIT_MS)
{
    Path to = {}, part = {};
    swprintf(to.s, MAX_PATH, L"%s\\%hs", dir, version);
    swprintf(part.s, MAX_PATH, L"%s.part", to.s);
    HANDLE lock = setup_part_lock_wait(part.s, wait_ms);
    if (lock == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        char why[40];
        if (e == ERROR_SHARING_VIOLATION) snprintf(err, cap, "another " APP_NAME " is still unpacking into %ls", to.s);
        else snprintf(err, cap, "couldn't write in %ls (%s)", dir, setup_error(e, why));
        return false;
    }
    bool ok = setup_unpack_locked(setup, dir, to, part, fill, err, cap);
    CloseHandle(lock);
    return ok;
}

// From main, first thing: FFmpeg's DLLs (delay-loaded) come from this exe's version folder when it has one.
static void setup_dll_dir()
{
    Path dir = {};
    GetModuleFileNameW(0, dir.s, MAX_PATH);
    wchar_t *slash = wcsrchr(dir.s, L'\\');
    if (!slash) return;
    swprintf(slash + 1, MAX_PATH - (slash + 1 - dir.s), L"%hs", REKODR_VERSION);
    DWORD a = GetFileAttributesW(dir.s);
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) SetDllDirectoryW(dir.s);
}

// Makes sure dir\<version> has every DLL of the payload `exe` carries, unpacking it when it hasn't (`unpacked`).
// True at once for an exe without one (a dev build). False with `err` set when it can't be.
static bool setup_files_at(const wchar_t *exe, const wchar_t *dir, const char *version, bool *unpacked, char *err,
                           i32 cap, DWORD wait_ms = SETUP_LOCK_WAIT_MS)
{
    *unpacked = false;
    HANDLE f = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
    i64 start = 0, bytes = 0;
    bool payload = f != INVALID_HANDLE_VALUE && setup_payload(f, &start, &bytes);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    Path to = {};
    swprintf(to.s, MAX_PATH, L"%s\\%hs", dir, version);
    if (!payload || setup_complete(exe, to)) return true;
    log_line("install: %ls is missing or not complete: unpacking it", to.s);
    u64 t0 = GetTickCount64();
    if (!setup_unpack(exe, dir, version, err, cap, true, wait_ms)) return false;
    log_line("install: ready after %llu ms", GetTickCount64() - t0);
    *unpacked = true;
    return true;
}

// The same for this exe's own version folder, from main (update_files_ready) once it is the only one running and
// before anything calls FFmpeg. The recorder main starts finds the folder there.
static bool setup_files_ready(bool *unpacked, char *err, i32 cap)
{
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(0, exe, MAX_PATH);
    Path dir = {};
    wcscpy_s(dir.s, exe);
    if (wchar_t *slash = wcsrchr(dir.s, L'\\')) *slash = 0;
    if (!setup_files_at(exe, dir.s, REKODR_VERSION, unpacked, err, cap)) return false;
    if (*unpacked) setup_dll_dir();
    return true;
}

// Whether a test install takes its answers from REKODR_INSTALL_ANSWER instead of showing its window.
static bool install_scripted(const InstallPlace &p)
{
    wchar_t all[64] = {};
    return p.test && GetEnvironmentVariableW(L"REKODR_INSTALL_ANSWER", all, COUNT(all)) && all[0];
}

// A question or a message without the window (a test's, or when the window can't open): a message box, brought to
// the front when Windows allows it. With REKODR_INSTALL_ANSWER set (yes, no or cancel, or several with commas
// between, one a question in turn, the last for any after) it shows none and gives that answer.
static i32 install_box(const InstallPlace &p, const char *text, UINT flags)
{
    static i32 asked;
    wchar_t all[64] = {}, answer[16] = {};
    if (install_scripted(p)) {
        GetEnvironmentVariableW(L"REKODR_INSTALL_ANSWER", all, COUNT(all));
        const wchar_t *a = all;
        for (i32 i = 0; i < asked && wcschr(a, L','); i++) a = wcschr(a, L',') + 1;
        asked++;
        i32 n = 0;
        while (a[n] && a[n] != L',' && n < COUNT(answer) - 1) answer[n] = a[n], n++;
        char t[1024];
        snprintf(t, sizeof t, "%s", text);
        for (char *c = t; *c; c++)
            if (*c == '\n') *c = ' ';
        log_line("install: asked \"%s\", answered %ls", t, answer);
        return !_wcsicmp(answer, L"yes") ? IDYES : !_wcsicmp(answer, L"no") ? IDNO : !_wcsicmp(answer, L"cancel") ? IDCANCEL : IDOK;
    }
    if (off_screen()) { // no box on the monitors: the answer that changes nothing
        log_line("install: off screen, not asked \"%s\"", text);
        UINT kind = flags & MB_TYPEMASK;
        return kind == MB_OK ? IDOK : kind == MB_YESNO ? IDNO : IDCANCEL;
    }
    if (test_silent()) { // a box's icon plays its alert sound
        log_line("install: test copy, silent: \"%s\" asked with no icon", text);
        flags &= ~MB_ICONMASK;
    }
    wchar_t w[1024];
    utf8_to_wide(text, w, COUNT(w));
    DiagModal modal;
    return MessageBoxW(0, w, L"" APP_NAME, flags | MB_SETFOREGROUND);
}

// A string value under HKCU\<key>, or in registry.ini's [<key>] section for a test install. 0 deletes it.
static bool install_reg_set(const InstallPlace &p, const wchar_t *key, const wchar_t *name, const wchar_t *value)
{
    if (p.test) {
        Path ini = path_join(p.root, L"registry.ini");
        return WritePrivateProfileStringW(key, name, value, ini.s) != 0;
    }
    if (!value) {
        LSTATUS r = RegDeleteKeyValueW(HKEY_CURRENT_USER, key, name);
        return r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND;
    }
    HKEY h = 0;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, 0, 0, KEY_SET_VALUE, 0, &h, 0) != ERROR_SUCCESS) return false;
    LSTATUS r = RegSetValueExW(h, name, 0, REG_SZ, (const BYTE *)value, (DWORD)((wcslen(value) + 1) * sizeof(wchar_t)));
    RegCloseKey(h);
    return r == ERROR_SUCCESS;
}

// A string value under HKCU\<key>, or in registry.ini's [<key>] section for a test install. False when there's none.
static bool install_reg_get(const InstallPlace &p, const wchar_t *key, const wchar_t *name, wchar_t *out, DWORD cap)
{
    out[0] = 0;
    if (p.test) {
        GetPrivateProfileStringW(key, name, L"", out, cap, path_join(p.root, L"registry.ini").s);
        return out[0] != 0;
    }
    DWORD bytes = cap * sizeof(wchar_t);
    return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, 0, out, &bytes) == ERROR_SUCCESS && out[0];
}

static bool install_reg_dword(const InstallPlace &p, const wchar_t *key, const wchar_t *name, DWORD value)
{
    if (p.test) {
        wchar_t text[16];
        swprintf(text, COUNT(text), L"%lu", value);
        return install_reg_set(p, key, name, text);
    }
    return RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_DWORD, &value, sizeof value) == ERROR_SUCCESS;
}

// The whole Apps entry, or (test) its section of registry.ini
static bool install_reg_drop_apps(const InstallPlace &p)
{
    if (p.test) return WritePrivateProfileStringW(INSTALL_APPS_KEY, 0, 0, path_join(p.root, L"registry.ini").s) != 0;
    LSTATUS r = RegDeleteTreeW(HKEY_CURRENT_USER, INSTALL_APPS_KEY);
    return r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND;
}

static bool install_shortcut(const InstallPlace &p)
{
    Path menu_dir = p.shortcut;
    if (wchar_t *slash = wcsrchr(menu_dir.s, L'\\')) *slash = 0;
    SHCreateDirectoryExW(0, menu_dir.s, 0);
    IShellLinkW *link = 0;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
    link->SetPath(p.exe.s);
    link->SetWorkingDirectory(p.dir.s);
    link->SetIconLocation(p.exe.s, 0);
    link->SetDescription(L"Save clips from the last hours of play");
    IPersistFile *file = 0;
    bool ok = SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file))) && SUCCEEDED(file->Save(p.shortcut.s, TRUE));
    if (file) file->Release();
    link->Release();
    return ok;
}

// Asks a running Rekodr (the one whose message window has this class) to quit, and waits up to 30 s for it to go:
// it ends its recorder first, which can take 20 s. Then a recorder from `exe`'s install left running without a main
// is ended too. False if either still runs.
static bool install_quit_running(const wchar_t *msg_class, ULONG_PTR copydata_command, const Path &exe)
{
    if (test_without_home()) return false;
    HWND other = FindWindowExW(HWND_MESSAGE, 0, msg_class, 0);
    if (!other) return rec_end_left(exe);
    DWORD pid = 0;
    GetWindowThreadProcessId(other, &pid);
    HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
    static const char quit[] = "quit";
    COPYDATASTRUCT cd = {copydata_command, (DWORD)strlen(quit), (void *)quit};
    DWORD_PTR result = 0;
    // wp: this process's id, for its log
    SendMessageTimeoutW(other, WM_COPYDATA, GetCurrentProcessId(), (LPARAM)&cd, SMTO_ABORTIFHUNG, 5000, &result);
    bool gone = !proc || WaitForSingleObject(proc, 30000) == WAIT_OBJECT_0;
    if (proc) CloseHandle(proc);
    log_line("install: asked the running Rekodr (pid %lu) to quit: %s", pid, gone ? "it has" : "it's still running");
    return gone && rec_end_left(exe);
}

// Puts `from` in place of `to`, which may be a running exe: Windows lets a running exe be renamed, so the old one
// moves aside to `aside` (deleted when it can be, see install_cleanup) and the new one is copied or moved in.
static bool install_swap(const wchar_t *from, const wchar_t *to, const wchar_t *aside, bool move)
{
    DeleteFileW(aside);
    bool had = GetFileAttributesW(to) != INVALID_FILE_ATTRIBUTES;
    if (had && !MoveFileExW(to, aside, MOVEFILE_REPLACE_EXISTING)) {
        log_line("install: couldn't move %ls aside (%lu)", to, GetLastError());
        return false;
    }
    bool ok = move ? MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) != 0
                   : CopyFileW(from, to, FALSE) != 0;
    if (!ok) {
        log_line("install: couldn't put %ls in place (%lu)", to, GetLastError());
        if (had) MoveFileExW(aside, to, MOVEFILE_REPLACE_EXISTING); // the old one back
        return false;
    }
    return true;
}

// What a Rekodr that starts itself again (after a crash, a restart, an update or its rollback) is given: `open` when
// its window is shown, else `tray`, as a plain start opens the Library
static const wchar_t *install_again_args() { return g_app.ui.shown ? L"open" : L"tray"; }

// Starts an exe with its arguments, not waiting for it. It may bring its window to the front.
static bool install_start(const wchar_t *exe, const wchar_t *args, DWORD *pid = 0)
{
    wchar_t cmd[MAX_PATH * 2];
    swprintf(cmd, COUNT(cmd), L"\"%s\"%s%s", exe, args && args[0] ? L" " : L"", args ? args : L"");
    Path dir = {};
    wcscpy_s(dir.s, exe);
    if (wchar_t *slash = wcsrchr(dir.s, L'\\')) *slash = 0;
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe, cmd, 0, 0, FALSE, 0, 0, dir.s, &si, &pi)) {
        log_line("install: couldn't start %ls (%lu)", exe, GetLastError());
        return false;
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    if (pid) *pid = pi.dwProcessId;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// Windows keeps the name it shows an exe by (its FileDescription when it first saw it) in the MuiCache, by the exe's
// path, and doesn't read it again when the exe changes: Task Manager names the app's group by it, and the Volume
// Mixer and Open with show it. A cached name for this exe that isn't APP_NAME is deleted at start, and Windows reads
// the FileDescription again.
static const wchar_t INSTALL_MUI_KEY[] =
    L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\Shell\\MuiCache";

static bool install_name_stale(const wchar_t *cached) { return cached[0] && wcscmp(cached, L"" APP_NAME); }

static void install_forget_old_name()
{
    wchar_t self[MAX_PATH], name[MAX_PATH + 32], cached[256];
    if (!GetModuleFileNameW(0, self, MAX_PATH)) return;
    swprintf(name, COUNT(name), L"%s.FriendlyAppName", self);
    DWORD bytes = sizeof cached;
    if (RegGetValueW(HKEY_CURRENT_USER, INSTALL_MUI_KEY, name, RRF_RT_REG_SZ, 0, cached, &bytes) != ERROR_SUCCESS ||
        !install_name_stale(cached))
        return;
    if (RegDeleteKeyValueW(HKEY_CURRENT_USER, INSTALL_MUI_KEY, name) == ERROR_SUCCESS)
        log_line("install: Windows' cached name for this exe was \"%ls\": deleted, so it shows " APP_NAME, cached);
}

static void install_old_files_delete(const Path &local_dir, const Path &config_dir);

// At start: the copy moved aside by an install or update, if it has gone by now, and the files of older versions
// that nothing reads (install_old_files_delete).
static void install_cleanup()
{
    install_old_files_delete(g_app.paths.local_dir, g_app.paths.config_dir);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(0, exe, MAX_PATH);
    InstallPlace p = install_place();
    if (install_is_self()) setup_versions_tidy(p.dir.s, REKODR_VERSION, true);
    if (wchar_t *slash = wcsrchr(exe, L'\\')) wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - exe), L"rekodr.old.exe");
    if (DeleteFileW(exe)) log_line("install: deleted %ls", exe);
}

static bool install_is_test_safe(const InstallPlace &p)
{
    if (!p.test || is_test_copy()) return true;
    DiagModal modal;
    MessageBoxW(0, L"REKODR_INSTALL_DIR is set without REKODR_HOME. A test install needs both, so that it "
                   L"leaves the real " APP_NAME " and its files alone.", L"" APP_NAME, MB_ICONERROR);
    return false;
}

// What uninstall deletes, in parts: the caches always, the settings when the player ticks Also remove my settings,
// the buffer unless they tick Keep the replay buffer. The library (clips, saved
// sessions and their lists) is in none of them.
enum InstallPart { PART_CACHE, PART_SETTINGS, PART_BUFFER, PARTS };

// The window: one page at a time, in Rekodr's look. Uninstall's ask page has a line saying what is kept, and a
// link that opens a box for each part under it.
enum InstallPage { IPAGE_ASK, IPAGE_BUSY, IPAGE_DONE };
struct InstallView {
    i32 page;
    bool uninstall;          // the ask page is uninstall's, with the parts
    bool install;            // the ask page is install's, with the folder it goes in
    bool update;             // that folder is the installed Rekodr's, updated where it is: shown, not chosen
    Path dir;                // that folder
    char title[96], text[512];
    const char *go;          // the ask page's button
    bool keep[PARTS];        // uninstall's boxes
    i32 old_buffers;         // old buffer folders deleted with the buffer
    volatile LONG sized;     // bytes[] is worked out (install_size_thread)
    i64 bytes[PARTS];
    i32 answer;              // 1 go, -1 cancel or closed
};
static struct { HWND hwnd; bool closed; } g_install_win;
static volatile LONG64 g_install_deleted; // bytes an uninstall has deleted so far, for its bar
static const i32 INSTALL_WIN_W = 600, INSTALL_WIN_H = 460, INSTALL_WIN_H_INSTALL = 380, INSTALL_WIN_H_SHORT = 300;

// "a", "a and b", "a, b and c"
static void install_join(const char *const *names, i32 n, char *out, i32 cap)
{
    i32 len = 0;
    out[0] = 0;
    for (i32 i = 0; i < n && len < cap; i++)
        len += snprintf(out + len, cap - len, "%s%s", i == 0 ? "" : i == n - 1 ? " and " : ", ", names[i]);
}

// What uninstall keeps when the player doesn't choose: the settings, not the buffer.
static void install_keep_defaults(bool keep[PARTS])
{
    for (i32 i = 0; i < PARTS; i++) keep[i] = i != PART_BUFFER;
}

// What is kept and what goes, as a line: "Your settings are kept; your replay buffer is deleted."
static void install_keep_text(const bool keep[PARTS], char *out, i32 cap)
{
    static const char *const NAME[PARTS] = {0, "settings", "replay buffer"};
    const char *kept[PARTS], *gone[PARTS];
    i32 nk = 0, ng = 0;
    for (i32 i = PART_SETTINGS; i < PARTS; i++) (keep[i] ? kept[nk++] : gone[ng++]) = NAME[i];
    auto verb = [](const char *const *l, i32 n) { return n > 1 || !strcmp(l[0], "settings") ? "are" : "is"; };
    char k[96], g[96];
    install_join(kept, nk, k, sizeof k);
    install_join(gone, ng, g, sizeof g);
    if (nk && ng) snprintf(out, cap, "Your %s %s kept; your %s %s deleted.", k, verb(kept, nk), g, verb(gone, ng));
    else if (nk) snprintf(out, cap, "Your %s %s kept.", k, verb(kept, nk));
    else snprintf(out, cap, "Your %s %s deleted.", g, verb(gone, ng));
}

// The done page's text; with `cloudflare` (sharing was set up), what became of it.
static void install_done_text(const bool keep[PARTS], bool cloudflare, char *out, i32 cap)
{
    install_keep_text(keep, out, cap);
    i32 len = (i32)strlen(out);
    snprintf(out + len, cap - len, " Your clips and saved sessions are kept. Installing " APP_NAME " again picks up "
             "what was kept.%s", cloudflare ? " Your shared links keep working. To take them down, "
                                              "delete the bucket, the Worker named rekodr and the API token "
                                              "named Rekodr in Cloudflare's dashboard." : "");
}

static void install_size_text(const InstallView &v, i32 part, char *out, i32 cap)
{
    if (!v.sized) snprintf(out, cap, "...");
    else if (v.bytes[part] <= 0) snprintf(out, cap, "Empty");
    else if (v.bytes[part] < 1000000) snprintf(out, cap, "Under 1 MB");
    else bytes_text(v.bytes[part], out, cap);
}

// A part's box, w x h: a tick, the title over a line saying what it is while kept (`kept`) or what goes (`gone`, in
// the warning colour), and its size on the right. Ticking keeps it, or with `tick_deletes` deletes it. Click
// anywhere on it to tick or untick.
static bool install_keep_box(const char *id, const char *title, const char *kept, const char *gone, const char *size,
                             bool *on, f32 w, f32 h, bool tick_deletes = false)
{
    ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + w, a.y + h);
    bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    if (clicked) {
        *on = !*on;
        dev_click("keep", title, *on ? "on" : "off");
    }
    bool hot = ImGui::IsItemHovered();
    if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    f32 rr = dp(12), box = dp(20);
    dl->AddRectFilled(a, b, col32(hot ? COL_HOVER : COL_PANEL), rr);
    ImVec2 c0(a.x + dp(20), floorf(a.y + (h - box) / 2)), c1(c0.x + box, c0.y + box);
    if (*on) {
        dl->AddRectFilled(c0, c1, col32(COL_ACCENT), dp(5));
        kit_icon_at(dl, ImVec2((c0.x + c1.x) / 2, (c0.y + c1.y) / 2), col32(COL_ACCENT_INK), ICON_CHECK, dp(13));
    } else {
        dl->AddRect(c0, c1, col32(hot ? COL_DIM : COL_FAINT), dp(5), 0, dp(1.5f));
    }
    f32 sw = text_w(g_font_bold, size), sx = b.x - dp(20) - sw;
    f32 tx = c1.x + dp(16), max_x = sx - dp(16), th = g_font_bold->FontSize, sh = g_font_small->FontSize, gap = dp(5);
    f32 ty = floorf(a.y + (h - th - gap - sh) / 2);
    opt_text_at(dl, g_font_bold, ImVec2(tx, ty), COL_TEXT, title, max_x);
    bool is_kept = *on != tick_deletes;
    opt_text_at(dl, g_font_small, ImVec2(tx, ty + th + gap), is_kept ? COL_DIM : COL_WARN, is_kept ? kept : gone, max_x);
    opt_text_at(dl, g_font_bold, ImVec2(sx, floorf(a.y + (h - th) / 2)), is_kept ? COL_DIM : COL_FAINT, size, b.x);
    return clicked;
}

// The folder to install in, as typed or picked: a Rekodr folder in it unless it is one (app_folder_in). Only a whole
// path (a drive's or a share's) is taken; the folders in it are made when it installs.
static void install_dir_set(InstallView &v, const Path &to)
{
    const wchar_t *s = to.s;
    bool whole = (iswalpha(s[0]) && s[1] == L':' && (s[2] == L'\\' || s[2] == L'/')) || (s[0] == L'\\' && s[1] == L'\\');
    if (!whole) return;
    v.dir = app_folder_in(to);
}

// Where it installs: the folder in a box to type in, and the button to pick one, as the first-run setup's footage page
// has them.
static void install_folder_row(InstallView &v, f32 x0, f32 x1, f32 y)
{
    f32 fh = ImGui::GetFrameHeight();
    char path[MAX_PATH * 3], text[MAX_PATH * 3];
    wide_to_utf8(v.dir.s, path, sizeof path);
    ImGui::SetCursorScreenPos(ImVec2(x0, y));
    if (opt_text("##installdir", path, x1 - x0 - fh - dp(8), 0, 0, text, sizeof text) && trim(text)[0]) {
        Path typed = {};
        utf8_to_wide(trim(text), typed.s, MAX_PATH);
        install_dir_set(v, typed);
    }
    ImGui::SetCursorScreenPos(ImVec2(x1 - fh, y));
    Path picked = {};
    if (kit_icon_button(ICON_FOLDER, "##installpick", KIT_SECONDARY) && pick_folder(v.dir, &picked, g_install_win.hwnd))
        install_dir_set(v, picked);
}

// The page: its title and text, what it shows under them, and its buttons at the window's foot, where they stay
// whatever the page shows.
static void install_page(InstallView &v)
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 top = ImGui::GetCursorScreenPos(), avail = ImGui::GetContentRegionAvail();
    f32 x0 = top.x, x1 = top.x + avail.x;
    f32 y = setup_page_head(dl, x0, x1, top.y, v.title, v.text);
    f32 fh = ImGui::GetFrameHeight(), bw = dp(120), gap = dp(10), by = floorf(top.y + avail.y - fh);
    if (v.page == IPAGE_ASK && v.uninstall) {
        char line[160];
        install_keep_text(v.keep, line, sizeof line);
        opt_text_at(dl, g_font_bold, ImVec2(x0, y), COL_TEXT, line, x1);
        y += g_font_bold->FontSize + dp(20);
        f32 h = dp(68);
        char size[32], gone[128];
        bool remove = !v.keep[PART_SETTINGS];
        install_size_text(v, PART_SETTINGS, size, sizeof size);
        ImGui::SetCursorScreenPos(ImVec2(x0, y));
        install_keep_box("##keepsettings", "Also remove my settings", "Kept, for when you install again",
                         "Options, the app list, sign-ins and the Stream Deck plugin go", size, &remove, x1 - x0, h, true);
        v.keep[PART_SETTINGS] = !remove;
        y += h + gap;
        if (v.old_buffers > 0)
            snprintf(gone, sizeof gone, "Deleted with %d old buffer folder%s, sessions not saved yet too", v.old_buffers,
                     v.old_buffers == 1 ? "" : "s");
        else snprintf(gone, sizeof gone, "Deleted, sessions not saved yet too");
        install_size_text(v, PART_BUFFER, size, sizeof size);
        ImGui::SetCursorScreenPos(ImVec2(x0, y));
        install_keep_box("##keepbuffer", "Keep the replay buffer",
                         "The last minutes ready to save, and sessions not saved yet", gone, size, &v.keep[PART_BUFFER],
                         x1 - x0, h);
    }
    if (v.page == IPAGE_ASK && v.install && v.update) {
        char path[MAX_PATH * 3];
        wide_to_utf8(v.dir.s, path, sizeof path);
        opt_text_at(dl, g_font_bold, ImVec2(x0, y), COL_TEXT, path, x1);
    } else if (v.page == IPAGE_ASK && v.install) {
        install_folder_row(v, x0, x1, y);
    }
    if (v.page == IPAGE_BUSY) {
        // Uninstall's bar fills as the bytes it deletes go; one it can't measure has a stretch of the accent going
        // across it
        i64 total = 0;
        if (v.uninstall && v.sized)
            for (i32 i = 0; i < PARTS; i++)
                if (!v.keep[i]) total += v.bytes[i];
        f32 bh = dp(4);
        dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + bh), col32(COL_PANEL2), bh / 2);
        if (total > 0) {
            f32 f = (f32)((f64)g_install_deleted / (f64)total);
            f = f < 0.02f ? 0.02f : f > 1 ? 1 : f;
            dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + (x1 - x0) * f, y + bh), col32(COL_ACCENT), bh / 2);
        } else {
            f32 seg = (x1 - x0) * 0.3f;
            f32 t = (f32)fmod(ImGui::GetTime(), 1.4) / 1.4f, sx = x0 - seg + (x1 - x0 + seg) * t;
            dl->PushClipRect(ImVec2(x0, y), ImVec2(x1, y + bh), true);
            dl->AddRectFilled(ImVec2(sx, y), ImVec2(sx + seg, y + bh), col32(COL_ACCENT), bh / 2);
            dl->PopClipRect();
        }
    }
    bool enter = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
    bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    if (v.page == IPAGE_ASK) {
        ImGui::SetCursorScreenPos(ImVec2(x1 - 2 * bw - gap, by));
        if (kit_button("Cancel##installcancel", KIT_SECONDARY, ImVec2(bw, 0)) || escape) v.answer = -1;
        ImGui::SetCursorScreenPos(ImVec2(x1 - bw, by));
        if (kit_button(v.go, KIT_PRIMARY, ImVec2(bw, 0)) || enter) v.answer = 1;
    } else if (v.page == IPAGE_DONE) {
        ImGui::SetCursorScreenPos(ImVec2(x1 - bw, by));
        if (kit_button("Close##installclose", KIT_PRIMARY, ImVec2(bw, 0)) || enter || escape) v.answer = 1;
    }
}

static LRESULT install_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    off_screen_hold(msg, lp);
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;
    switch (msg) {
    case WM_CLOSE: g_install_win.closed = true; return 0;
    case WM_SIZE: gpu_resize(LOWORD(lp), HIWORD(lp)); return 0;
    case WM_DPICHANGED: {
        RECT *r = (RECT *)lp;
        SetWindowPos(hwnd, 0, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        ui_set_scale(HIWORD(wp) / 96.f);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Opens the window, h px tall at 100%: centred on the main monitor and brought to the front, or for a test install
// on the rightmost monitor without the focus. False if it can't (no GPU): the questions are then message boxes.
static bool install_ui_open(const InstallPlace &p, const wchar_t *title, u32 accent, i32 h_px)
{
    HINSTANCE inst = GetModuleHandleW(0);
    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = install_wndproc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(0, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB((COL_BG >> 16) & 255, (COL_BG >> 8) & 255, COL_BG & 255));
    wc.lpszClassName = L"rekodr.install";
    RegisterClassExW(&wc);
    RECT work = {};
    HMONITOR mon = 0;
    bool aside = p.test && (off_screen() || rightmost_monitor(&work, &mon));
    if (off_screen()) work = off_screen_area(); // mon 0: drawn at 96 dpi
    if (!aside) {
        mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi = {sizeof mi};
        GetMonitorInfoW(mon, &mi);
        work = mi.rcWork;
    }
    UINT dpi = 96, dpi_y = 96;
    GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpi, &dpi_y);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r = {0, 0, MulDiv(INSTALL_WIN_W, dpi, 96), MulDiv(h_px, dpi, 96)};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi);
    i32 w = r.right - r.left, h = r.bottom - r.top;
    i32 x = work.left + (work.right - work.left - w) / 2, y = work.top + (work.bottom - work.top - h) / 2;
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, title, style, x, y, w, h, 0, 0, inst, 0);
    if (!hwnd) return false;
    ui_caption_colors(hwnd);
    if (!gpu_init(hwnd)) {
        DestroyWindow(hwnd);
        return false;
    }
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = 0;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_gpu.device, g_gpu.context);
    ui_apply_accent(accent);
    ui_set_scale(GetDpiForWindow(hwnd) / 96.f);
    g_install_win.hwnd = hwnd;
    ShowWindow(hwnd, aside ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL);
    // After SmartScreen's Run anyway, Windows doesn't let it take the focus: it still goes on top of the other
    // windows, and its taskbar button flashes.
    if (!aside && !SetForegroundWindow(hwnd)) {
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        FLASHWINFO f = {sizeof f, hwnd, FLASHW_ALL | FLASHW_TIMERNOFG, 0, 0};
        FlashWindowEx(&f);
    }
    return true;
}

static void install_ui_close()
{
    if (!g_install_win.hwnd) return;
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    DestroyWindow(g_install_win.hwnd);
    g_install_win.hwnd = 0;
}

static void install_ui_frame(InstallView &v)
{
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(dp(32), dp(28)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::Begin("install", 0, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar(2);
    install_page(v);
    ImGui::End();
    ImGui::Render();
    if (ui_fonts_tick()) return; // characters it lacked are in the atlas now: draw the frame again
    const ImVec4 bg = rgb(COL_BG);
    const f32 clear[4] = {bg.x, bg.y, bg.z, 1};
    g_gpu.context->OMSetRenderTargets(1, &g_gpu.target, 0);
    g_gpu.context->ClearRenderTargetView(g_gpu.target, clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    g_gpu.swapchain->Present(1, 0);
}

// Runs the window until the page is answered, or with `done` until that is set (a thread's work, which the window
// can't be closed during).
static void install_ui_until(InstallView &v, volatile LONG *done)
{
    v.answer = 0;
    while (done ? !*done : !v.answer) {
        MSG m;
        while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        if (g_install_win.closed) {
            g_install_win.closed = false;
            if (!done) v.answer = -1;
        }
        install_ui_frame(v);
        if (IsIconic(g_install_win.hwnd)) Sleep(50);
    }
}

struct InstallWork { void (*fn)(void *); void *ctx; volatile LONG done; };
static DWORD WINAPI install_work_thread(void *arg)
{
    InstallWork *w = (InstallWork *)arg;
    CoInitializeEx(0, COINIT_APARTMENTTHREADED);
    w->fn(w->ctx);
    CoUninitialize();
    InterlockedExchange(&w->done, 1);
    return 0;
}

// Does fn(ctx) on a thread while the window shows its busy page, or right here without a window.
static void install_ui_work(InstallView *v, void (*fn)(void *), void *ctx)
{
    InstallWork w = {fn, ctx, 0};
    HANDLE t = v ? CreateThread(0, 0, install_work_thread, &w, 0, 0) : 0;
    if (!t) {
        fn(ctx);
        return;
    }
    install_ui_until(*v, &w.done);
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}

// The ask page, in the window or as a yes/no box: true to go ahead.
static bool install_confirm(bool win, InstallView &v, const InstallPlace &p)
{
    v.page = IPAGE_ASK;
    if (win) {
        install_ui_until(v, 0);
        return v.answer > 0;
    }
    char t[1024];
    snprintf(t, sizeof t, "%s\n\n%s", v.title, v.text);
    return install_box(p, t, MB_YESNO | MB_ICONQUESTION) == IDYES;
}

// The done page, in the window or as a box, and the window closes.
static void install_say(bool win, InstallView &v, const InstallPlace &p, const char *title, const char *text)
{
    v.page = IPAGE_DONE;
    snprintf(v.title, sizeof v.title, "%s", title);
    snprintf(v.text, sizeof v.text, "%s", text);
    if (win) {
        install_ui_until(v, 0);
        install_ui_close();
        return;
    }
    char t[1024];
    snprintf(t, sizeof t, "%s\n\n%s", title, text);
    install_box(p, t, MB_ICONINFORMATION);
}

struct InstallJob {
    const InstallPlace *p;
    const wchar_t *self, *msg_class;
    ULONG_PTR copydata_command;
    const char *error; // why it isn't installed
};

static void install_do(void *ctx)
{
    InstallJob &j = *(InstallJob *)ctx;
    const InstallPlace &p = *j.p;
    if (!install_quit_running(j.msg_class, j.copydata_command, p.exe)) {
        j.error = APP_NAME " is still running. Quit it from its tray icon and run the installer again.";
        return;
    }
    SHCreateDirectoryExW(0, p.dir.s, 0);
    char why[512];
    bool unpacked = setup_unpack(j.self, p.dir.s, REKODR_VERSION, why, sizeof why);
    if (!unpacked) {
        // A Rekodr that started meanwhile (Start with Windows at sign-in, a click on the shortcut) holds the version
        // folder: it's asked to quit, and the unpack is tried once more
        log_line("install: %s; trying again after quitting a Rekodr that started meanwhile", why);
        if (!install_quit_running(j.msg_class, j.copydata_command, p.exe)) {
            j.error = APP_NAME " is still running. Quit it from its tray icon and run the installer again.";
            return;
        }
        unpacked = setup_unpack(j.self, p.dir.s, REKODR_VERSION, why, sizeof why);
    }
    if (!unpacked) {
        log_line("install: %s", why);
        j.error = APP_NAME "'s files couldn't be unpacked into its folder. The log says why.";
        return;
    }
    if (!install_swap(j.self, p.exe.s, p.old_exe.s, false)) {
        j.error = APP_NAME " couldn't be copied to its folder. The log says why.";
        return;
    }
    bool ok = install_shortcut(p);
    wchar_t run[MAX_PATH + 16], uninstall[MAX_PATH + 16];
    swprintf(run, COUNT(run), L"\"%s\" tray", p.exe.s); // the start with Windows stays in the tray
    swprintf(uninstall, COUNT(uninstall), L"\"%s\" uninstall", p.exe.s);
    wchar_t had[MAX_PATH + 16]; // a new install (no Apps entry yet) starts with Windows; the setup asks
    if (!install_reg_get(p, INSTALL_APPS_KEY, L"UninstallString", had, COUNT(had)))
        ok &= install_reg_set(p, INSTALL_RUN_KEY, L"rekodr", run);
    ok &= install_reg_set(p, INSTALL_APPS_KEY, L"DisplayName", L"" APP_NAME);
    ok &= install_reg_set(p, INSTALL_APPS_KEY, L"DisplayVersion", L"" REKODR_VERSION);
    ok &= install_reg_set(p, INSTALL_APPS_KEY, L"Publisher", L"CalvBot");
    ok &= install_reg_set(p, INSTALL_APPS_KEY, L"DisplayIcon", p.exe.s);
    ok &= install_reg_set(p, INSTALL_APPS_KEY, L"InstallLocation", p.dir.s);
    ok &= install_reg_set(p, INSTALL_APPS_KEY, L"UninstallString", uninstall);
    ok &= install_reg_set(p, INSTALL_APPS_KEY, L"URLInfoAbout", L"https://github.com/CalvBot/Rekodr");
    ok &= install_reg_dword(p, INSTALL_APPS_KEY, L"NoModify", 1);
    ok &= install_reg_dword(p, INSTALL_APPS_KEY, L"NoRepair", 1);
    setup_versions_tidy(p.dir.s, REKODR_VERSION, false);
    ok &= install_reg_dword(p, INSTALL_APPS_KEY, L"EstimatedSize", (DWORD)(install_dir_bytes(p.dir) / 1024 + 1));
    log_line("install: done%s", ok ? "" : ", but the shortcut or a registry value failed");
}

// The install page's title, text and button: a new install, in a folder the player may change, or an update of the
// installed Rekodr (`installed`, its version `was` when the Apps entry has one) where it is, which says it closes the
// copy that's running (`running`) and opens it again.
static void install_ask_text(InstallView &v, bool installed, bool running, const char *was = "")
{
    v.update = installed;
    if (!installed) {
        snprintf(v.title, sizeof v.title, "Install " APP_NAME " %s", REKODR_VERSION);
        snprintf(v.text, sizeof v.text, "It gets a Start menu entry, and goes in this folder:");
        v.go = "Install##installgo";
        return;
    }
    if (was[0] && strcmp(was, REKODR_VERSION))
        snprintf(v.title, sizeof v.title, "Update " APP_NAME " %s to %s", was, REKODR_VERSION);
    else snprintf(v.title, sizeof v.title, "Update " APP_NAME " to %s", REKODR_VERSION);
    snprintf(v.text, sizeof v.text, "%sClips and settings stay. It updates the " APP_NAME " in:",
             running ? APP_NAME " closes, updates and opens again. " : "");
    v.go = "Update##installgo";
}

static i32 install_run(const wchar_t *msg_class, ULONG_PTR copydata_command)
{
    InstallPlace p = install_place();
    if (!install_is_test_safe(p)) return 1;
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(0, self, MAX_PATH);
    static InstallView v;
    v = {};
    const wchar_t *caption = p.installed ? L"Update " APP_NAME : L"Install " APP_NAME;
    bool win = !install_scripted(p) && install_ui_open(p, caption, ACCENT_DEFAULT, INSTALL_WIN_H_INSTALL);
    if (!_wcsicmp(self, p.exe.s)) {
        install_say(win, v, p, APP_NAME " is installed", "This is the installed " APP_NAME " already.");
        return 0;
    }
    wchar_t was_w[32] = {};
    char was[32] = {};
    if (p.installed && install_reg_get(p, INSTALL_APPS_KEY, L"DisplayVersion", was_w, COUNT(was_w)))
        wide_to_utf8(was_w, was, sizeof was);
    install_ask_text(v, p.installed, FindWindowExW(HWND_MESSAGE, 0, msg_class, 0) != 0, was);
    v.install = true;
    v.dir = p.dir;
    if (!install_confirm(win, v, p)) {
        install_ui_close();
        return 0;
    }
    if (!p.installed && _wcsicmp(v.dir.s, p.dir.s)) { // an update stays where it is
        p.dir = v.dir;
        p.exe = path_join(p.dir, L"rekodr.exe");
        p.old_exe = path_join(p.dir, L"rekodr.old.exe");
    }
    log_line("install: Rekodr %s from %ls to %ls%s", REKODR_VERSION, self, p.dir.s, p.test ? " (test)" : "");
    v.page = IPAGE_BUSY;
    snprintf(v.title, sizeof v.title, p.installed ? "Updating " APP_NAME : "Installing " APP_NAME);
    InstallJob j = {&p, self, msg_class, copydata_command, 0};
    install_ui_work(win ? &v : 0, install_do, &j);
    if (j.error) {
        install_say(win, v, p, APP_NAME " isn't installed", j.error);
        return 1;
    }
    install_ui_close();
    if (p.test) log_line("install: a test install doesn't start %ls", p.exe.s); // it would open its window
    else install_start(p.exe.s, L"open");
    return 0;
}

// Why `dir` is never deleted by an uninstall, or 0: a test copy deletes only its own folders, and a buffer some
// Rekodr is recording into (the folder itself, or a buffer folder in it) stays.
static const char *install_never_delete(const wchar_t *dir)
{
    if (!test_copy_owns(dir)) return "a test copy deletes only its own folders";
    Path p = {};
    wcscpy_s(p.s, dir);
    if (bm_in_use(p) || bm_in_use(path_join(p, L"buffer"))) return "a Rekodr is recording into it";
    return 0;
}

// Deletes a folder and everything in it, file by file, as far as it can. A link inside is removed, not followed.
static void install_delete_tree(const Path &dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(path_join(dir, L"*").s, FindExInfoBasic, &fd, FindExSearchNameMatch, 0,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            Path p = path_join(dir, fd.cFileName);
            // A link's attributes are its target's to keep
            DWORD fa = fd.dwFileAttributes;
            if ((fa & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_READONLY)
                SetFileAttributesW(p.s, FILE_ATTRIBUTE_NORMAL);
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                if (DeleteFileW(p.s))
                    InterlockedExchangeAdd64(&g_install_deleted, ((i64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow);
            } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) RemoveDirectoryW(p.s);
            else install_delete_tree(p);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.s);
}

// Deletes a file, or a folder and everything in it, outright.
static void install_delete_now(const wchar_t *dir)
{
    DWORD a = dir[0] ? GetFileAttributesW(dir) : INVALID_FILE_ATTRIBUTES;
    if (a == INVALID_FILE_ATTRIBUTES) return;
    if (const char *why = install_never_delete(dir)) {
        log_line("install: %ls not deleted: %s", dir, why);
        install_left_add(dir);
        return;
    }
    Path p = {};
    wcscpy_s(p.s, dir);
    if ((a & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_READONLY)
        SetFileAttributesW(p.s, FILE_ATTRIBUTE_NORMAL);
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(p.s);
    else if (a & FILE_ATTRIBUTE_REPARSE_POINT) RemoveDirectoryW(p.s);
    else install_delete_tree(p);
    bool left = GetFileAttributesW(dir) != INVALID_FILE_ATTRIBUTES;
    log_line("install: %ls deleted%s", dir, left ? " (not all)" : "");
    if (left) install_left_add(dir);
}

// What older versions left that nothing reads, deleted: local_dir\ffmpeg, an FFmpeg Rekodr downloaded for itself (it
// comes with its own), the FFmpeg logs local_dir\ffmpeg-video.log and ffmpeg-cam.log, and config_dir\player.txt.
// Only those: a link in the folder's place is removed, not followed, and so is any link inside it.
static void install_old_files_delete(const Path &local_dir, const Path &config_dir)
{
    if (local_dir.s[0]) {
        DeleteFileW(path_join(local_dir, L"ffmpeg-video.log").s);
        DeleteFileW(path_join(local_dir, L"ffmpeg-cam.log").s);
    }
    if (config_dir.s[0]) DeleteFileW(path_join(config_dir, L"player.txt").s);
    if (!local_dir.s[0]) return;
    Path dir = path_join(local_dir, L"ffmpeg");
    DWORD a = GetFileAttributesW(dir.s);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) return;
    if (a & FILE_ATTRIBUTE_REPARSE_POINT) RemoveDirectoryW(dir.s);
    else install_delete_tree(dir);
    bool left = GetFileAttributesW(dir.s) != INVALID_FILE_ATTRIBUTES;
    log_line("install: the old FFmpeg download %ls deleted%s", dir.s, left ? " (not all)" : "");
}

// The size of a folder and everything in it, in bytes; 0 when there is none.
static i64 install_dir_bytes(const Path &dir)
{
    i64 total = 0;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(path_join(dir, L"*").s, &fd);
    if (f == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue; // a link's target isn't the buffer's
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) total += install_dir_bytes(path_join(dir, fd.cFileName));
        else total += (i64)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return total;
}

// Hands `dir` to `remove`, all but `keep` (a folder inside it): then each of the folders and files beside keep
// and its parents goes, and keep and its parents stay.
static void install_remove_but(const Path &dir, const Path &keep, void (*remove)(const wchar_t *))
{
    if (!dir.s[0] || GetFileAttributesW(dir.s) == INVALID_FILE_ATTRIBUTES) return;
    if (!keep.s[0] || !path_within(keep.s, dir.s)) {
        remove(dir.s);
        return;
    }
    if (path_within(dir.s, keep.s)) return; // keep is dir itself
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(path_join(dir, L"*").s, &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        Path child = path_join(dir, fd.cFileName);
        if (path_within(keep.s, child.s)) install_remove_but(child, keep, remove);
        else remove(child.s);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

// The player's settings, for where their files are. 0 when they can't be read: what is deleted and what is kept go by
// them, so nothing may be then.
static Config *install_player_config(Paths *paths)
{
    static Config c;
    paths_init(paths);
    bool first;
    DWORD err = 0;
    if (!config_load_wait(&c, *paths, CONFIG_WAIT_MS, &first, &err)) {
        log_line("install: settings.txt can't be read (%lu): nothing is deleted", err);
        return 0;
    }
    if (first) config_kept_read(&c, *paths, false); // a reset Rekodr hasn't started since
    return &c;
}

static const char INSTALL_NO_SETTINGS[] = "Its settings can't be read, and they say where your clips are. Another "
                                          "program may have settings.txt open. Nothing was deleted: try again later.";

// Files in the settings and local folders that are the library's: lists of what clips and sessions there are, and
// what was put on them (names, games and the games picked by hand, folders, markers, comments, shares), and the
// backup's lists of its copies (backup_list_path), without which it knows none that changed since. Like the footage,
// neither uninstall nor a settings reset deletes them.
static bool install_library_file(const wchar_t *name)
{
    static const wchar_t *const FILES[] = {L"sessions.txt", L"markers.tsv",  L"saved.tsv",      L"made-shares.tsv",
                                           L"shares.tsv",   L"comments.txt", L"favourites.txt", L"tags.txt",
                                           L"names.txt",    L"games.txt",    L"folders.txt",    L"picked.tsv"};
    for (const wchar_t *f : FILES) {
        size_t n = wcslen(f);
        if (!_wcsnicmp(name, f, n) && (!name[n] || name[n] == L'.')) return true; // markers.tsv.bak1 too
    }
    return !_wcsnicmp(name, L"backup-", 7);
}

struct InstallItem { Path path; i32 part; };
static const i32 INSTALL_ITEMS = 256;

static bool install_is_log(const wchar_t *name)
{
    size_t n = wcslen(name);
    return n > 4 && !_wcsicmp(name + n - 4, L".log");
}

// The temp copies' folder: %TEMP%\Rekodr, which holds the link folder; in a test copy only that.
static Path install_temp_dir(const Paths &paths)
{
    Path p = paths.link_dir;
    if (is_test_copy()) return p;
    if (wchar_t *slash = wcsrchr(p.s, L'\\')) *slash = 0;
    return p;
}

// The cache's kind folders and its mark when the cache is a folder of its own Rekodr made (cache_is_ours); none when
// it's in the local folder, which goes whole with the rest of it.
static i32 install_cache_dirs(const Paths &paths, const Config &c, Path out[CACHE_KINDS + 1])
{
    Path parent = c.cache_dir;
    if (wchar_t *slash = wcsrchr(parent.s, L'\\')) *slash = 0;
    if (!cache_is_ours(c.cache_dir, paths.local_dir) || !_wcsicmp(parent.s, paths.local_dir.s)) return 0;
    for (i32 k = 0; k < CACHE_KINDS; k++) out[k] = cache_kind_dir(c.cache_dir, (CacheKind)k);
    out[CACHE_KINDS] = path_join(c.cache_dir, CACHE_MARK);
    return CACHE_KINDS + 1;
}

// Everything uninstall may delete, each with its part: the buffer and its layers (buffer), each file and folder in
// the settings folder (settings) and the local folder (caches) but for the library's files, and the temp copies
// (caches). The logs come last, so the log of the uninstall itself goes with the rest.
static i32 install_items(const Paths &paths, const Config &c, InstallItem *out, i32 cap)
{
    i32 n = 0;
    auto add = [&](const Path &path, i32 part) {
        if (n < cap && path.s[0]) out[n++] = {path, part};
    };
    Path layers = path_join(paths.local_dir, L"layers");
    add(c.buffer_dir, PART_BUFFER);
    add(layers, PART_BUFFER);
    for (i32 pass = 0; pass < 2; pass++) { // the logs in the second
        if (pass == 1) { // the temp copies and a cache of its own before the logs too
            add(install_temp_dir(paths), PART_CACHE);
            Path caches[CACHE_KINDS + 1];
            for (i32 i = 0, k = install_cache_dirs(paths, c, caches); i < k; i++) add(caches[i], PART_CACHE);
        }
        for (i32 top = 0; top < 2; top++) {
            const Path &dir = top ? paths.local_dir : paths.config_dir;
            WIN32_FIND_DATAW fd;
            HANDLE f = FindFirstFileW(path_join(dir, L"*").s, &fd);
            if (f == INVALID_HANDLE_VALUE) continue;
            do {
                if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
                if (install_is_log(fd.cFileName) != (pass == 1)) continue;
                Path child = path_join(dir, fd.cFileName);
                if (!_wcsicmp(child.s, c.buffer_dir.s) || !_wcsicmp(child.s, layers.s)) continue;
                // the fallback buffer folder with footage in it is an old buffer (install_old_buffers), not a cache
                if (!_wcsicmp(child.s, config_default_buffer_dir(paths).s) && bm_has_buffer(child)) continue;
                if (!install_library_file(fd.cFileName)) add(child, top ? PART_CACHE : PART_SETTINGS);
            } while (FindNextFileW(f, &fd));
            FindClose(f);
        }
    }
    return n;
}

static i64 install_path_bytes(const Path &path)
{
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    if (!GetFileAttributesExW(path.s, GetFileExInfoStandard, &fa)) return 0;
    if (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return install_dir_bytes(path);
    return (i64)fa.nFileSizeHigh << 32 | fa.nFileSizeLow;
}

static i64 install_old_bytes(const Path *dirs, i32 n);
static void install_old_buffers_delete(const Path *dirs, i32 n);

// The size of each part. The buffer counts for its own files only (bm_walk), and one kept inside another part's
// folder counts only for the buffer.
static void install_sizes(const InstallItem *items, i32 n, const Path &buffer, i64 out[PARTS])
{
    i64 buffer_bytes = install_old_bytes(&buffer, 1);
    for (i32 i = 0; i < PARTS; i++) out[i] = 0;
    for (i32 i = 0; i < n; i++) {
        bool is_buffer = items[i].part == PART_BUFFER && !_wcsicmp(items[i].path.s, buffer.s);
        i64 b = is_buffer ? buffer_bytes : install_path_bytes(items[i].path);
        if (items[i].part != PART_BUFFER && buffer.s[0] && path_within(buffer.s, items[i].path.s)) b -= buffer_bytes;
        out[items[i].part] += b > 0 ? b : 0;
    }
}

// Deletes the buffer folder's own files (install_old_buffers_delete): the folder may be one the player keeps other
// things in, so it is never deleted as a tree.
static void install_buffer_delete_now(const wchar_t *dir)
{
    Path p = {};
    wcscpy_s(p.s, dir);
    install_old_buffers_delete(&p, 1);
}

// Deletes the caches with `del`, and the buffer folder with `del_buffer` unless it's kept; the settings go with
// settings_reset. A kept buffer inside a cache folder stays where it is.
static void install_delete_parts(const InstallItem *items, i32 n, const bool keep[PARTS], const Path &buffer,
                                 void (*del)(const wchar_t *), void (*del_buffer)(const wchar_t *))
{
    Path spare = keep[PART_BUFFER] ? buffer : Path{};
    for (i32 i = 0; i < n; i++) {
        const InstallItem &it = items[i];
        if (it.part == PART_SETTINGS || (it.part == PART_BUFFER && keep[PART_BUFFER])) continue;
        if (it.part == PART_BUFFER && !_wcsicmp(it.path.s, buffer.s)) del_buffer(it.path.s);
        else install_remove_but(it.path, spare, del);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Resetting the settings. Options' Reset all settings (rekodr.exe reset-settings) and uninstall's Also remove my
// settings both clear them with settings_reset, so Rekodr starts as new, at its first-run setup, with its library as
// it was. Options' reset keeps the privacy choices (Send usage stats, Send crash reports, Look up games online), Update
// by itself and the save, buffer and backup folders in kept.txt (config_kept_write); uninstall's doesn't. It deletes:
//   - every file and folder in the settings folder but the library's (install_library_file): settings.txt (with
//     the first-run state), the app list (custom_games.txt), Plugins, the bucket and Worker notes
//   - the cache (cache.cpp), the reports and game notes in the local folder (SETTINGS_CACHES), and the temp copies
//   - the saved sign-ins: Cloudflare's is revoked first and the PC's upload key dropped at the clip pages' Worker,
//     then they and the service key leave Credential Manager
//   - for uninstall, the Stream Deck plugin
// Never the library's files, the buffer wherever it is, its layers, the save folder or the backup folder.

static const wchar_t *const SETTINGS_CACHES[] = {L"reports", L"crash.txt", L"gsi-dump.txt", L"rust-binds.txt"};

// What a reset from Options leaves, though an uninstall deletes it: the links still to be deleted from the bucket
// (config_dir), so they are once Cloudflare is signed in again, and the update that crashed here
// (<local>\update-skip.txt), so it isn't fetched again.
static const wchar_t RESET_KEEPS_LINKS[] = L"links-deleting.txt", RESET_KEEPS_UPDATE[] = L"update-skip.txt";

// The files and folders settings_reset deletes; `uninstall` adds what a reset from Options keeps.
static i32 settings_items(const Paths &paths, const Config &c, Path *out, i32 cap, bool uninstall)
{
    i32 n = 0;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(path_join(paths.config_dir, L"*").s, &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") || install_library_file(fd.cFileName)) continue;
            if (!uninstall && !_wcsicmp(fd.cFileName, RESET_KEEPS_LINKS)) continue;
            if (n < cap) out[n++] = path_join(paths.config_dir, fd.cFileName);
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    for (const wchar_t *name : SETTINGS_CACHES)
        if (n < cap) out[n++] = path_join(paths.local_dir, name);
    if (uninstall && n < cap) out[n++] = path_join(paths.local_dir, RESET_KEEPS_UPDATE);
    bool cache_ours = cache_is_ours(c.cache_dir, paths.local_dir); // never a folder of the player's (cache_mark)
    for (i32 k = 0; k < CACHE_KINDS; k++)
        if (n < cap && cache_ours) out[n++] = cache_kind_dir(c.cache_dir, (CacheKind)k);
    if (n < cap) out[n++] = paths.link_dir;
    return n;
}

// The saved sign-ins: the PC's upload key is dropped at the clip pages' Worker, Cloudflare's sign-in is revoked
// and deleted, and the service key is deleted. The Worker keeps its usage token, as after r2_forget.
static void settings_sign_out(const Config &c)
{
    r2_key_drop(c.r2_public_url);
    static char refresh[2048];
    if (r2_token_get(refresh, sizeof refresh)) {
        r2_revoke(refresh);
        log_line("settings: signed out of Cloudflare");
    }
    SecureZeroMemory(refresh, sizeof refresh);
    r2_token_store("");
    service_key_store("");
}

// The Stream Deck plugin. A linked one (a developer's, to the source tree) loses only the link. Stream Deck holds
// the plugin's files while it runs, so it's ended first and started again after.
static void settings_streamdeck_remove(void (*del)(const wchar_t *))
{
    Path dest = streamdeck_plugin_dest();
    DWORD attr = GetFileAttributesW(dest.s);
    if (!dest.s[0] || attr == INVALID_FILE_ATTRIBUTES) return;
    if (const char *why = install_never_delete(dest.s)) {
        log_line("settings: Stream Deck plugin not removed: %s", why);
        return;
    }
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) {
        RemoveDirectoryW(dest.s);
        log_line("settings: the Stream Deck plugin's link removed");
        return;
    }
    bool ran = false;
    if (DWORD pid = process_find(L"StreamDeck.exe")) {
        if (HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid)) {
            ran = TerminateProcess(h, 0) != 0;
            WaitForSingleObject(h, 5000);
            CloseHandle(h);
        }
    }
    del(dest.s);
    Path sd;
    if (ran && streamdeck_exe(&sd)) shell_execute(sd.s, 0, 0, SW_SHOWMINNOACTIVE);
}

// Deletes the settings with `del`, a buffer inside their folders aside.
static void settings_delete(const Paths &paths, const Config &c, bool uninstall, void (*del)(const wchar_t *))
{
    static Path items[INSTALL_ITEMS];
    i32 n = settings_items(paths, c, items, INSTALL_ITEMS, uninstall);
    for (i32 i = 0; i < n; i++) install_remove_but(items[i], c.buffer_dir, del);
}

static void settings_reset(const Paths &paths, const Config &c, bool uninstall, void (*del)(const wchar_t *))
{
    log_line("settings: reset%s", uninstall ? " by uninstall" : "");
    settings_sign_out(c);
    settings_delete(paths, c, uninstall, del);
    if (uninstall) settings_streamdeck_remove(del);
    else if (!config_kept_write(c, paths)) log_line("settings: the privacy choices and the folders could not be kept");
}

// rekodr.exe reset-settings: quits the Rekodr that's running, resets the settings and, if one was running, starts
// Rekodr again, at its first-run setup.
static i32 settings_reset_run(const wchar_t *msg_class, ULONG_PTR copydata_command)
{
    bool was_running = FindWindowExW(HWND_MESSAGE, 0, msg_class, 0) != 0;
    Path self = {};
    GetModuleFileNameW(0, self.s, MAX_PATH);
    if (!install_quit_running(msg_class, copydata_command, self)) {
        log_line("settings: not reset: Rekodr is still running");
        return 1;
    }
    static Paths paths;
    const Config *c = install_player_config(&paths);
    if (c) settings_reset(paths, *c, false, install_delete_now);
    else install_box(install_place(), INSTALL_NO_SETTINGS, MB_OK | MB_ICONERROR);
    if (was_running) {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(0, self, MAX_PATH);
        install_start(self, L"open");
    }
    return c ? 0 : 1;
}

// Old buffer folders (oldbuf.cpp), which uninstall deletes with the buffer: the folders the buffer has been in
// (buffers.txt in g_app.paths' local folder) and <drive>:\Rekodr\buffer on each drive, with footage in them. Never
// the buffer, and never one a Rekodr records into or a test copy doesn't own.
static i32 install_old_buffers(const Config &c, Path *out, i32 cap)
{
    Path cand[OB_CANDIDATES];
    i32 k = bm_known_read(cand, 32);
    k += ob_drive_buffers(cand + k, OB_CANDIDATES - k);
    i32 n = 0;
    for (i32 i = 0; i < k && n < cap; i++) {
        const Path &d = cand[i];
        bool seen = !_wcsicmp(d.s, c.buffer_dir.s);
        for (i32 j = 0; j < n && !seen; j++) seen = !_wcsicmp(out[j].s, d.s);
        if (seen || ob_never_delete(d) || !buffer_drive_present(d) || !bm_has_buffer(d)) continue;
        out[n++] = d;
    }
    return n;
}

static i64 install_old_bytes(const Path *dirs, i32 n)
{
    i64 sum = 0;
    for (i32 i = 0; i < n; i++) bm_walk(dirs[i], ob_count_one, &sum);
    return sum;
}

struct InstallOldDelete { const Path *dir; i32 left; };
static bool install_old_delete_one(const wchar_t *rel, i64 bytes, void *ctx)
{
    InstallOldDelete &d = *(InstallOldDelete *)ctx;
    Path p = bm_in(*d.dir, rel);
    if (DeleteFileW(p.s)) InterlockedExchangeAdd64(&g_install_deleted, bytes);
    else if (GetFileAttributesW(p.s) != INVALID_FILE_ATTRIBUTES) d.left++;
    return true;
}

// Deletes the buffer's own files in each folder (bm_walk), then the folder when nothing else is left in it. A
// folder with some of them left goes on the done page's list. What the player keeps in such a folder stays.
static void install_old_buffers_delete(const Path *dirs, i32 n)
{
    for (i32 i = 0; i < n; i++) {
        if (!dirs[i].s[0] || GetFileAttributesW(dirs[i].s) == INVALID_FILE_ATTRIBUTES) continue;
        if (const char *why = ob_never_delete(dirs[i])) {
            log_line("install: buffer %ls not deleted: %s", dirs[i].s, why);
            install_left_add(dirs[i].s);
            continue;
        }
        InstallOldDelete d = {&dirs[i], 0};
        bm_walk(dirs[i], install_old_delete_one, &d);
        bm_prune_root(dirs[i]);
        if (d.left) {
            log_line("install: buffer %ls deleted, but %d files couldn't be", dirs[i].s, d.left);
            install_left_add(dirs[i].s);
        } else log_line("install: buffer %ls deleted", dirs[i].s);
    }
}

// The folders left empty: Clips, Sessions, Projects, the save folder, the settings and local folders.
static void install_tidy(const Paths &paths, const Config &c)
{
    RemoveDirectoryW(c.projects_dir.s[0] ? c.projects_dir.s : path_join(c.save_dir, L"Projects").s);
    RemoveDirectoryW(path_join(c.save_dir, L"Clips").s);
    RemoveDirectoryW(path_join(c.save_dir, L"Sessions").s);
    RemoveDirectoryW(c.save_dir.s);
    RemoveDirectoryW(paths.config_dir.s);
    RemoveDirectoryW(paths.local_dir.s);
}

// Writes what's queued and stops logging, so the log can be deleted.
static void install_log_stop()
{
    log_flush();
    AcquireSRWLockExclusive(&g_log_file_lock);
    g_log_path[0] = 0;
    ReleaseSRWLockExclusive(&g_log_file_lock);
}

// Deletes the logs in the settings and local folders as they are now, after install_log_stop: the list made at the
// start (install_items) misses a log this process began itself, in a folder that had none.
static void install_delete_logs(const Paths &paths, void (*del)(const wchar_t *))
{
    const Path *dirs[] = {&paths.config_dir, &paths.local_dir};
    for (const Path *dir : dirs) {
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW(path_join(*dir, L"*.log").s, &fd);
        if (f == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && install_is_log(fd.cFileName))
                del(path_join(*dir, fd.cFileName).s);
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
}

// Copies a path into a PowerShell single-quoted string, ' doubled.
static void install_ps_quote(wchar_t *out, i32 cap, const wchar_t *path)
{
    i32 n = 0;
    out[n++] = L'\'';
    for (const wchar_t *c = path; *c && n < cap - 3; c++) {
        if (*c == L'\'') out[n++] = L'\'';
        out[n++] = *c;
    }
    out[n++] = L'\'';
    out[n] = 0;
}

// The installed exe can't delete itself while it runs: a hidden PowerShell waits for this process to exit, then
// deletes the exe, the copy moved aside by an update and the folder (if nothing else is in it). Something else
// (a virus scan, Settings reading the icon) can hold the exe or the folder for a moment, so it tries again for up
// to a minute, until both files and the empty folder are gone. A folder with other files in it stays.
static void install_delete_self(const InstallPlace &p)
{
    wchar_t sys[MAX_PATH], ps[MAX_PATH], exe[MAX_PATH * 2], old_exe[MAX_PATH * 2], dir[MAX_PATH * 2], cmd[MAX_PATH * 8];
    GetSystemDirectoryW(sys, MAX_PATH);
    wcscpy_s(ps, sys);
    wcscat_s(ps, L"\\WindowsPowerShell\\v1.0\\powershell.exe");
    install_ps_quote(exe, COUNT(exe), p.exe.s);
    install_ps_quote(old_exe, COUNT(old_exe), p.old_exe.s);
    install_ps_quote(dir, COUNT(dir), p.dir.s);
    swprintf(cmd, COUNT(cmd),
             L"\"%s\" -NoProfile -NonInteractive -WindowStyle Hidden -Command \"$ErrorActionPreference='SilentlyContinue'; "
             L"Wait-Process -Id %lu -Timeout 120; $f = %s,%s; for ($i = 0; $i -lt 60; $i++) { "
             L"Remove-Item -LiteralPath $f -Force; if (!($f | ? { Test-Path -LiteralPath $_ })) { "
             L"Remove-Item -LiteralPath %s; if (!(Test-Path -LiteralPath %s) -or (Get-ChildItem -LiteralPath %s -Force)) { break } }; "
             L"Start-Sleep 1 }\"",
             ps, GetCurrentProcessId(), exe, old_exe, dir, dir, dir);
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {};
    // Started in the system folder: started from the Run box or a shortcut, this process works in the folder it
    // deletes, and PowerShell would inherit that and hold the folder.
    if (!CreateProcessW(ps, cmd, 0, 0, FALSE, CREATE_NO_WINDOW, 0, sys, &si, &pi)) {
        log_line("install: couldn't start PowerShell to delete %ls (%lu)", p.exe.s, GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

struct UninstallJob {
    const InstallPlace *p;
    const wchar_t *msg_class;
    ULONG_PTR copydata_command;
    const Paths *paths;
    const Config *c;
    const InstallItem *items;
    i32 n;
    const Path *old; // old buffers, deleted with the buffer
    i32 old_n;
    bool keep[PARTS];
    bool self_installed;
    bool running; // Rekodr didn't quit: nothing was done
};

static void uninstall_do(void *ctx)
{
    UninstallJob &j = *(UninstallJob *)ctx;
    const InstallPlace &p = *j.p;
    if (!install_quit_running(j.msg_class, j.copydata_command, p.exe)) {
        j.running = true;
        return;
    }
    g_install_left_n = 0;
    DeleteFileW(p.shortcut.s);
    install_reg_set(p, INSTALL_RUN_KEY, L"rekodr", 0);
    install_reg_drop_apps(p);
    automarks_uninstall(); // the file put in Counter-Strike 2's folder
    r2_key_drop(j.c->r2_public_url); // the PC's upload key, at the clip pages' Worker and here; the links stay
    log_line("install: uninstalled, deleting the caches%s%s", j.keep[PART_SETTINGS] ? "" : ", the settings",
             j.keep[PART_BUFFER] ? "" : ", the buffer");
    if (!j.keep[PART_SETTINGS]) settings_reset(*j.paths, *j.c, true, install_delete_now);
    if (!j.keep[PART_BUFFER]) install_old_buffers_delete(j.old, j.old_n);
    install_log_stop(); // the log is a cache too
    install_delete_parts(j.items, j.n, j.keep, j.c->buffer_dir, install_delete_now, install_buffer_delete_now);
    install_delete_logs(*j.paths, install_delete_now);
    install_tidy(*j.paths, *j.c);
    DeleteFileW(p.old_exe.s);
    setup_versions_tidy(p.dir.s, "", false);
    if (!j.self_installed) {
        if (!DeleteFileW(p.exe.s) && GetFileAttributesW(p.exe.s) != INVALID_FILE_ATTRIBUTES) install_left_add(p.exe.s);
        RemoveDirectoryW(p.dir.s);
    }
}

// The done page's text when something couldn't be deleted: what, at most three of them, and how many more
static void install_left_text(char *out, i32 cap)
{
    i32 len = snprintf(out, cap, "These couldn't be deleted:");
    i32 shown = g_install_left_n < COUNT(g_install_left) ? g_install_left_n : COUNT(g_install_left);
    for (i32 i = 0; i < shown && len < cap; i++) {
        char path[MAX_PATH * 3];
        wide_to_utf8(g_install_left[i].s, path, sizeof path);
        len += snprintf(out + len, cap - len, "%s %s", i ? "," : "", path);
    }
    if (g_install_left_n > shown && len < cap)
        len += snprintf(out + len, cap - len, " and %d more", g_install_left_n - shown);
    if (len < cap) snprintf(out + len, cap - len, ". Restart Windows, then delete them.");
}

struct InstallSizing { const InstallItem *items; i32 n; Path buffer; const Path *old; i32 old_n; InstallView *v; };
static void install_sizing(const InstallSizing &s)
{
    install_sizes(s.items, s.n, s.buffer, s.v->bytes);
    s.v->bytes[PART_BUFFER] += install_old_bytes(s.old, s.old_n);
}
static DWORD WINAPI install_size_thread(void *arg)
{
    InstallSizing *s = (InstallSizing *)arg;
    install_sizing(*s);
    InterlockedExchange(&s->v->sized, 1);
    return 0;
}

static i32 install_uninstall(const wchar_t *msg_class, ULONG_PTR copydata_command)
{
    InstallPlace p = install_place();
    if (!install_is_test_safe(p)) return 1;
    // Statics: the threads below may still be reading them when this returns.
    static Paths paths;
    static InstallItem items[INSTALL_ITEMS];
    static InstallView v;
    static InstallSizing sizing;
    static Path old[OB_MAX];
    const Config *player = install_player_config(&paths);
    if (!player) {
        install_box(p, INSTALL_NO_SETTINGS, MB_OK | MB_ICONERROR);
        return 1;
    }
    const Config &c = *player;
    g_app.paths = paths; // buffers.txt's
    i32 n = install_items(paths, c, items, INSTALL_ITEMS), old_n = install_old_buffers(c, old, OB_MAX);
    v = {};
    v.uninstall = true;
    v.old_buffers = old_n;
    install_keep_defaults(v.keep);
    snprintf(v.title, sizeof v.title, "Uninstall " APP_NAME);
    snprintf(v.text, sizeof v.text, APP_NAME ", its Start menu entry and its caches, logs and FFmpeg are deleted. "
             "Your clips and saved sessions are kept.");
    v.go = "Uninstall##installgo";
    bool win = !install_scripted(p) && install_ui_open(p, L"Uninstall " APP_NAME, c.accent, INSTALL_WIN_H);
    if (win) {
        sizing = {items, n, c.buffer_dir, old, old_n, &v};
        if (HANDLE t = CreateThread(0, 0, install_size_thread, &sizing, 0, 0)) CloseHandle(t);
        if (!install_confirm(win, v, p)) {
            install_ui_close();
            return 0;
        }
    } else {
        if (!install_confirm(win, v, p)) return 0;
        sizing = {items, n, c.buffer_dir, old, old_n, &v};
        install_sizing(sizing);
        v.sized = 1;
        char size[32], q[128];
        install_size_text(v, PART_SETTINGS, size, sizeof size);
        snprintf(q, sizeof q, "Also remove your settings (%s)?", size);
        v.keep[PART_SETTINGS] = install_box(p, q, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES;
        install_size_text(v, PART_BUFFER, size, sizeof size);
        snprintf(q, sizeof q, "Keep the replay buffer (%s)?", size);
        v.keep[PART_BUFFER] = install_box(p, q, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
    }
    log_line("install: uninstalling from %ls%s", p.dir.s, p.test ? " (test)" : "");
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(0, self, MAX_PATH);
    static UninstallJob j;
    j = {&p, msg_class, copydata_command, &paths, &c, items, n, old, old_n, {}, !_wcsicmp(self, p.exe.s), false};
    memcpy(j.keep, v.keep, sizeof j.keep);
    v.page = IPAGE_BUSY;
    snprintf(v.title, sizeof v.title, "Uninstalling " APP_NAME);
    v.text[0] = 0;
    install_ui_work(win ? &v : 0, uninstall_do, &j);
    if (j.running) {
        install_say(win, v, p, APP_NAME " is still running", "Quit it from its tray icon and uninstall again.");
        return 1;
    }
    char done[512];
    if (g_install_left_n) {
        install_left_text(done, sizeof done);
        install_say(win, v, p, APP_NAME " is uninstalled, but not all of it", done);
    } else {
        install_done_text(v.keep, c.r2_account[0] != 0, done, sizeof done);
        install_say(win, v, p, APP_NAME " is uninstalled", done);
    }
    if (j.self_installed) install_delete_self(p);
    return 0;
}

// Whether `exe` is a setup: it carries the payload and isn't `installed`, the installed rekodr.exe, which carries it
// too. Its name doesn't matter, so a renamed download ("Rekodr Setup.exe") installs as well.
static bool install_is_setup(const wchar_t *exe, const wchar_t *installed)
{
    if (!_wcsicmp(exe, installed)) return false;
    HANDLE f = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, 0, OPEN_EXISTING, 0, 0);
    if (f == INVALID_HANDLE_VALUE) return false;
    i64 start = 0, bytes = 0;
    bool setup = setup_payload(f, &start, &bytes);
    CloseHandle(f);
    return setup;
}

static bool install_is_setup_exe()
{
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(0, self, MAX_PATH);
    return install_is_setup(self, install_place().exe.s);
}

// For main: runs "install", "uninstall" (and the setup exe with no command) and "reset-settings". True if it was one
// of them, and `*code` is then the exit code.
static bool install_command(const char *command, const wchar_t *msg_class, ULONG_PTR copydata_command, i32 *code)
{
    bool setup = !command[0] && install_is_setup_exe();
    bool reset = !strcmp(command, "reset-settings");
    if (setup || reset || !strcmp(command, "install") || !strcmp(command, "uninstall")) {
        static Paths log_paths; // for the log
        paths_init(&log_paths);
    }
    if (setup || !strcmp(command, "install")) {
        *code = install_run(msg_class, copydata_command);
        return true;
    }
    if (!strcmp(command, "uninstall")) {
        *code = install_uninstall(msg_class, copydata_command);
        return true;
    }
    if (reset) {
        *code = settings_reset_run(msg_class, copydata_command);
        return true;
    }
    return false;
}
