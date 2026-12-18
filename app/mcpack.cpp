// Minecraft's modpacks. javaw.exe is every Minecraft there is, so which modpack a running one is comes from the
// record its launcher keeps by the game's folder (mc_game_dir), else the pack's own manifest beside it, else its
// mods. What is sent to the art service to name the pack is only: the launcher, the pack's platform (Modrinth or
// CurseForge) and its project and version ids, the manifest's name, version and author, the Minecraft version and
// loader, how many mods there are, and the mods: each one's Modrinth or CurseForge project from the manifest, else
// its file name with the version cut off; and every jar in mods by its name (version cut off), its SHA-1 and its
// CurseForge fingerprint. Never a path, and never an instance's name, which the player chose.
// Where each launcher keeps its record, from the game's folder:
//   Prism, MultiMC   ..\instance.cfg: ManagedPack, ManagedPackType (flame = CurseForge, modrinth), ManagedPackID,
//                    ManagedPackVersionID, and with an ID ManagedPackName and ManagedPackVersionName (without one,
//                    the name is the imported file's); ..\mmc-pack.json: the net.minecraft component's version, and
//                    the loader by its component (Prism's command line names no main class). A pack imported from
//                    a file keeps its manifest: ..\mrpack\modrinth.index.json or ..\flame\manifest.json
//   CurseForge       minecraftinstance.json (in it, or one up): projectID, fileID (0 for a pack imported from a zip)
//   FTB App          ..\instance.json (or in it): id and versionId are FTB's own and its name is the player's, so
//                    its packs go by their mods
//   GDLauncher       ..\instance.json: modpack {platform, project_id, version_id or file_id}
//   ATLauncher       instance.json: launcher {modrinthProject {id}, curseForgeProject {id}} (from its source; not
//                    tried on a real one)
//   Modrinth App     nothing near it (its records are in a database), so its packs go by their mods
// No launcher's account files are ever opened.

struct McClues {
    char launcher[16], platform[16], project[48], version[48], mc[24], loader[12];
    char man_name[129], man_version[129], man_author[129]; // the pack's manifest
    char mods[300][48];   // best first: mr:<Modrinth project>, cf:<CurseForge project>, then names
    i32  mods_listed;
    i32  mod_count;       // every jar in mods
    struct { char name[48], sha1[41]; u32 fp; } jars[300]; // each jar's name and fingerprints (mc_jar_hashes)
    i32  jars_listed;
    bool hashing;         // a jar's fingerprints are still being worked out
};

// A jar's fingerprints: its SHA-1, and CurseForge's fingerprint (MurmurHash2, seed 1, over its bytes without 9, 10,
// 13 and 32), the two the mod sites look files up by. Each jar is read once, on a worker, and its fingerprints are
// kept in the cache's Game lookups\modhash.tsv by a hash of its path, its size and its time, so the file holds no path:
// "<key> <size> <time> <sha1> <fp>" a line, sha1 "-" for a jar that couldn't be read.
struct McHash {
    u64 key, size, time;
    char sha1[41];
    u32 fp;
};
static struct {
    SRWLOCK lock;
    McHash have[4096]; // the oldest go when it is full
    i32 count;
    bool loaded, busy;
    struct { Path path; u64 key, size, time; } todo[300];
    i32 todo_count;
} g_mch;

// CurseForge's fingerprint of b[0..n); b is changed, its whitespace taken out.
static u32 mc_cf_fingerprint(u8 *b, size_t n)
{
    size_t len = 0;
    for (size_t i = 0; i < n; i++)
        if (b[i] != 9 && b[i] != 10 && b[i] != 13 && b[i] != 32) b[len++] = b[i];
    const u32 m = 0x5bd1e995;
    u32 h = 1 ^ (u32)len;
    size_t i = 0;
    for (; len - i >= 4; i += 4) {
        u32 k = (u32)b[i] | (u32)b[i + 1] << 8 | (u32)b[i + 2] << 16 | (u32)b[i + 3] << 24;
        k *= m;
        k ^= k >> 24;
        k *= m;
        h *= m;
        h ^= k;
    }
    size_t r = len - i;
    if (r == 3) h ^= (u32)b[i + 2] << 16;
    if (r >= 2) h ^= (u32)b[i + 1] << 8;
    if (r >= 1) {
        h ^= b[i];
        h *= m;
    }
    h ^= h >> 13;
    h *= m;
    h ^= h >> 15;
    return h;
}

// SHA-1 of b[0..n) in lower-case hex.
static bool mc_sha1(const u8 *b, size_t n, char out[41])
{
    BCRYPT_ALG_HANDLE alg = 0;
    BCRYPT_HASH_HANDLE h = 0;
    u8 d[20];
    bool ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, 0, 0)) &&
              BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, 0, 0, 0, 0, 0)) &&
              BCRYPT_SUCCESS(BCryptHashData(h, (PUCHAR)b, (ULONG)n, 0)) && BCRYPT_SUCCESS(BCryptFinishHash(h, d, sizeof d, 0));
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    for (i32 i = 0; ok && i < 20; i++) snprintf(out + i * 2, 3, "%02x", d[i]);
    return ok;
}

// A file's fingerprints. False if it can't be read or is over 1 GB.
static bool mc_hash_file(const Path &p, char sha1[41], u32 *fp)
{
    HANDLE f = CreateFileW(p.s, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, 0);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {};
    u8 *b = 0;
    bool ok = GetFileSizeEx(f, &sz) && sz.QuadPart <= (1ll << 30) && (b = (u8 *)malloc((size_t)sz.QuadPart + 1)) != 0;
    size_t got = 0, total = ok ? (size_t)sz.QuadPart : 0;
    while (ok && got < total) {
        DWORD r = 0, want = (DWORD)(total - got < (1u << 22) ? total - got : (1u << 22));
        ok = ReadFile(f, b + got, want, &r, 0) && r;
        got += r;
    }
    CloseHandle(f);
    ok = ok && mc_sha1(b, got, sha1);
    if (ok) *fp = mc_cf_fingerprint(b, got);
    free(b);
    return ok;
}

static Path mc_hash_path() { return path_join(gamedb_dir(), L"modhash.tsv"); }

// The kept fingerprints, read once. Under the lock.
static void mc_hash_load()
{
    if (g_mch.loaded) return;
    g_mch.loaded = true;
    if (!g_app.config.cache_dir.s[0]) return;
    FILE *f = _wfopen(mc_hash_path().s, L"rb");
    if (!f) return;
    char line[200], sha1[48];
    unsigned long long key, size, time;
    unsigned fp;
    while (g_mch.count < COUNT(g_mch.have) && fgets(line, sizeof line, f)) {
        if (sscanf(line, "%llx %llu %llu %47s %u", &key, &size, &time, sha1, &fp) != 5) continue;
        bool none = !strcmp(sha1, "-");
        if (!none && strlen(sha1) != 40) continue;
        McHash &h = g_mch.have[g_mch.count++];
        h = {key, size, time, "", fp};
        if (!none) str_set(h.sha1, sha1);
    }
    fclose(f);
}

// Works out the queued jars' fingerprints, then tells the naming (GAMEDB_RESOLVED) to look again.
static DWORD WINAPI mc_hash_thread(void *)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    if (g_app.config.cache_dir.s[0]) SHCreateDirectoryExW(0, gamedb_dir().s, 0);
    for (;;) {
        AcquireSRWLockExclusive(&g_mch.lock);
        if (!g_mch.todo_count) {
            g_mch.busy = false;
            ReleaseSRWLockExclusive(&g_mch.lock);
            break;
        }
        Path path = g_mch.todo[0].path;
        McHash h = {g_mch.todo[0].key, g_mch.todo[0].size, g_mch.todo[0].time, "", 0};
        ReleaseSRWLockExclusive(&g_mch.lock);
        if (!mc_hash_file(path, h.sha1, &h.fp)) h.sha1[0] = 0, h.fp = 0;
        AcquireSRWLockExclusive(&g_mch.lock);
        bool full = g_mch.count == COUNT(g_mch.have);
        if (full) g_mch.count = 0;
        g_mch.have[g_mch.count++] = h;
        g_mch.todo[0] = g_mch.todo[--g_mch.todo_count];
        ReleaseSRWLockExclusive(&g_mch.lock);
        if (g_app.config.cache_dir.s[0]) {
            FILE *f = _wfopen(mc_hash_path().s, full ? L"wb" : L"ab");
            if (f) {
                fprintf(f, "%016llx %llu %llu %s %u\n", (unsigned long long)h.key, (unsigned long long)h.size,
                        (unsigned long long)h.time, h.sha1[0] ? h.sha1 : "-", h.fp);
                fclose(f);
            }
        }
    }
    Event e = {};
    e.kind = EV_GAMEDB;
    e.a = GAMEDB_RESOLVED;
    event_post(e);
    return 0;
}

// A jar's fingerprints, by its path, size and time: 1 known, 0 it couldn't be read, -1 still to be worked out (it is
// queued for the worker).
static i32 mc_jar_hashes(const Path &p, u64 size, u64 time, char sha1[41], u32 *fp)
{
    u64 key = 0xcbf29ce484222325ull;
    for (const wchar_t *s = p.s; *s; s++) key = (key ^ (u64)towlower(*s)) * 0x100000001b3ull;
    AcquireSRWLockExclusive(&g_mch.lock);
    mc_hash_load();
    i32 r = -1;
    for (i32 i = g_mch.count - 1; i >= 0 && r < 0; i--) {
        const McHash &h = g_mch.have[i];
        if (h.key != key || h.size != size || h.time != time) continue;
        memcpy(sha1, h.sha1, sizeof h.sha1);
        *fp = h.fp;
        r = sha1[0] ? 1 : 0;
    }
    if (r < 0) {
        bool queued = false;
        for (i32 i = 0; i < g_mch.todo_count && !queued; i++)
            queued = g_mch.todo[i].key == key && g_mch.todo[i].size == size && g_mch.todo[i].time == time;
        if (!queued && g_mch.todo_count < COUNT(g_mch.todo)) {
            auto &t = g_mch.todo[g_mch.todo_count++];
            t.path = p;
            t.key = key, t.size = size, t.time = time;
        }
        if (!g_mch.busy) {
            HANDLE t = CreateThread(0, 0, mc_hash_thread, 0, 0, 0);
            if (t) {
                g_mch.busy = true;
                CloseHandle(t);
            } else {
                r = 0; // no worker: the jar goes without its fingerprints
            }
        }
    }
    ReleaseSRWLockExclusive(&g_mch.lock);
    return r;
}

// One of files[] in a pack's manifest: the mod's file name (modrinth.index.json only) and its project, "mr:<id>"
// from a Modrinth download address or "cf:<projectID>"
struct McFile {
    char file[128], id[32];
};

// files[] of modrinth.index.json or CurseForge's manifest.json. Returns how many have a project.
static i32 mc_manifest_files(const char *t, i64 len, McFile *out, i32 cap)
{
    Json j = {t, t + len};
    if (!j_find(&j, "files") || !j_eat(&j, '[')) return 0;
    i32 n = 0;
    while (j.p < j.end && !j_eat(&j, ']')) {
        McFile f = {};
        if (!j_eat(&j, '{')) break;
        while (j.p < j.end && !j_eat(&j, '}')) {
            char k[32];
            if (!j_string(&j, k, sizeof k)) { j.p = j.end; break; }
            j_eat(&j, ':');
            j_ws(&j);
            if (!strcmp(k, "path") && j.p < j.end && *j.p == '"') {
                char path[200];
                j_string(&j, path, sizeof path);
                if (!_strnicmp(path, "mods/", 5) && !strchr(path + 5, '/')) str_set(f.file, path + 5);
            } else if (!strcmp(k, "downloads") && j_eat(&j, '[')) {
                while (j.p < j.end && !j_eat(&j, ']')) {
                    char url[512];
                    static const char host[] = "https://cdn.modrinth.com/data/";
                    if (!j_string(&j, url, sizeof url)) j_skip(&j);
                    else if (!f.id[0] && !strncmp(url, host, sizeof host - 1)) {
                        const char *d = url + sizeof host - 1;
                        i32 m = 0;
                        while (isalnum((u8)d[m]) && m < 20) m++;
                        if (m && d[m] == '/') snprintf(f.id, sizeof f.id, "mr:%.*s", m, d);
                    }
                    j_eat(&j, ',');
                }
            } else if (!strcmp(k, "projectID") && j.p < j.end && isdigit((u8)*j.p)) {
                i32 m = 0;
                while (j.p + m < j.end && isdigit((u8)j.p[m]) && m < 12) m++;
                snprintf(f.id, sizeof f.id, "cf:%.*s", m, j.p);
                j_skip(&j);
            } else {
                j_skip(&j);
            }
            j_eat(&j, ',');
        }
        j_eat(&j, ',');
        if (f.id[0] && n < cap) out[n++] = f;
    }
    return n;
}

// The value of one argument on a command line: --gameDir X, or --gameDir "X Y". False if it isn't there.
static bool mc_arg(const char *cmd, const char *name, char *out, i32 cap)
{
    out[0] = 0;
    size_t nl = strlen(name);
    for (const char *p = cmd; (p = strstr(p, name)) != 0; p += nl) {
        if (p > cmd && p[-1] != ' ' && p[-1] != '"') continue;
        const char *v = p + nl;
        if (*v != ' ' && *v != '=') continue;
        while (*v == ' ' || *v == '=') v++;
        i32 n = 0;
        if (p > cmd && p[-1] == '"') { // "-Dname=a value with spaces"
            while (*v && *v != '"' && n < cap - 1) out[n++] = *v++;
        } else if (*v == '"') {
            for (v++; *v && *v != '"' && n < cap - 1;) out[n++] = *v++;
        } else {
            while (*v && *v != ' ' && n < cap - 1) out[n++] = *v++;
        }
        out[n] = 0;
        return n > 0;
    }
    return false;
}

// A running Minecraft's game folder: --gameDir on its command line, else for Prism and MultiMC, which hand the game
// its arguments on stdin, the instance's minecraft or .minecraft folder (the instance is the folder that holds the
// natives folder in -Djava.library.path, which needn't exist). Else `found` (may be ""), the folder mc_running_dir
// found, when it holds a logs folder. False if none of them is there.
static bool mc_game_dir(const char *cmd, const char *found, char *out, i32 cap)
{
    if (mc_arg(cmd, "--gameDir", out, cap)) return true;
    out[0] = 0;
    char inst[MAX_PATH * 2] = "";
    bool prism = strstr(cmd, "org.prismlauncher.EntryPoint") || strstr(cmd, "org.multimc.EntryPoint");
    if (!prism || !mc_arg(cmd, "-Djava.library.path", inst, sizeof inst)) {
        if (!found[0]) return false;
        char logs[MAX_PATH * 2];
        snprintf(logs, sizeof logs, "%s/logs", found);
        wchar_t w[MAX_PATH];
        utf8_to_wide(logs, w, MAX_PATH);
        DWORD at = GetFileAttributesW(w);
        if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) return false;
        snprintf(out, cap, "%s", found);
        return true;
    }
    char *cut = strrchr(inst, '/'), *cut2 = strrchr(inst, '\\');
    if (cut2 > cut) cut = cut2;
    if (!cut) return false;
    *cut = 0;
    static const char *const names[] = {"minecraft", ".minecraft"};
    for (const char *name : names) {
        char dir[MAX_PATH * 2];
        snprintf(dir, sizeof dir, "%s/%s", inst, name);
        wchar_t w[MAX_PATH];
        utf8_to_wide(dir, w, MAX_PATH);
        DWORD at = GetFileAttributesW(w);
        if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) {
            snprintf(out, cap, "%s", dir);
            return true;
        }
    }
    return false;
}

// A mod's name from its file's: "jei-1.20.1-forge-15.2.0.27.jar" is "jei", "[1.12.2]Botania r1.10.jar" "botania".
static void mc_mod_name(const char *file, char *out, i32 cap)
{
    const char *s = file;
    if (*s == '[') { // a version in brackets first
        const char *close = strchr(s, ']');
        if (close) s = close + 1;
    }
    while (*s == ' ' || *s == '-' || *s == '_' || *s == '+') s++;
    i32 n = 0;
    for (; s[0] && n < cap - 1; s++) {
        char c = (char)tolower((u8)s[0]), d = (char)tolower((u8)s[1]);
        if (c == '[' || c == '(' || (c == '.' && !_stricmp(s, ".jar"))) break;
        bool sep = c == '-' || c == '_' || c == '+' || c == ' ';
        if (sep && (isdigit((u8)d) || (d == 'm' && tolower((u8)s[2]) == 'c') || (isalpha((u8)d) && isdigit((u8)s[2])) ||
                    d == '[' || d == '(')) break;
        out[n++] = c;
    }
    while (n && (out[n - 1] == '-' || out[n - 1] == '_' || out[n - 1] == ' ' || out[n - 1] == '.')) n--;
    out[n] = 0;
}

// key=value from an .ini-like file
static bool ini_get(const char *text, const char *key, char *out, i32 cap)
{
    out[0] = 0;
    size_t kl = strlen(key);
    for (const char *line = text; line && *line; line = strchr(line, '\n'), line = line ? line + 1 : 0) {
        if (strncmp(line, key, kl) || line[kl] != '=') continue;
        const char *v = line + kl + 1;
        i32 n = 0;
        while (v[n] && v[n] != '\r' && v[n] != '\n' && n < cap - 1) { out[n] = v[n]; n++; }
        out[n] = 0;
        return n > 0;
    }
    return false;
}

static char *mc_read(const Path &dir, const wchar_t *file, i64 *len)
{
    *len = 0;
    char *t = read_file(path_join(dir, file).s, len);
    if (t && *len <= 0) { free(t); t = 0; }
    return t;
}

// The `nth` folder path (from 0) a launcher's JSON keeps under "key", its escaping undone. CurseForge's storage.json
// keeps its settings as JSON inside a JSON string, so its backslashes come doubled twice.
static bool mc_json_dir(const char *text, const char *key, i32 nth, char *out, i32 cap)
{
    out[0] = 0;
    size_t kl = strlen(key);
    const char *k = text;
    for (i32 i = 0;; i++) {
        k = strstr(k, key);
        if (!k) return false;
        k += kl;
        if (i == nth) break;
    }
    while (*k == '"' || *k == '\\' || *k == ':' || *k == ' ') k++; // the key's quote, the colon, the value's quote
    i32 n = 0;
    for (; *k && *k != '"' && n < cap - 1; k++) {
        if (*k == '\\') {
            while (k[1] == '\\') k++;
            if (k[1] == '"') break;
        }
        out[n++] = *k;
    }
    out[n] = 0;
    return n > 0;
}

// Of the folders `dirs` names (a "*" stands for each folder in the one before it), the one whose logs\latest.log was
// written last, if that was at or after `since` (FILETIME units). False if there's none.
static bool mc_newest_log(const wchar_t *const *dirs, i32 n, u64 since, char *out, i32 cap)
{
    out[0] = 0;
    u64 best = 0;
    auto check = [&](const wchar_t *dir) {
        wchar_t log[MAX_PATH];
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (swprintf(log, MAX_PATH, L"%s\\logs\\latest.log", dir) < 0 ||
            !GetFileAttributesExW(log, GetFileExInfoStandard, &a))
            return;
        u64 t = (u64)a.ftLastWriteTime.dwHighDateTime << 32 | a.ftLastWriteTime.dwLowDateTime;
        if (t < since || t <= best) return;
        best = t;
        wide_to_utf8(dir, out, cap);
    };
    for (i32 i = 0; i < n; i++) {
        const wchar_t *star = wcschr(dirs[i], L'*');
        if (!star) { check(dirs[i]); continue; }
        wchar_t pat[MAX_PATH], dir[MAX_PATH];
        i32 pre = (i32)(star - dirs[i]);
        if (swprintf(pat, MAX_PATH, L"%.*s*", pre, dirs[i]) < 0) continue;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchLimitToDirectories, 0, 0);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            bool sub = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && wcscmp(fd.cFileName, L".") &&
                       wcscmp(fd.cFileName, L"..");
            if (!sub) continue;
            if (swprintf(dir, MAX_PATH, L"%.*s%s%s", pre, dirs[i], fd.cFileName, star + 1) >= 0) check(dir);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return out[0] != 0;
}

// The game folder of a running Minecraft whose command line names none (Sodium on Windows replaces the command line
// the process shows), which started at `started` (FILETIME units). The game writes logs\latest.log in its folder as
// it runs, so it's the instance folder of a known launcher whose latest.log was written last, and since the game
// started. Where a launcher lets the player move its instances, its own files say where (Prism's prismlauncher.cfg,
// CurseForge's storage.json, the Minecraft Launcher's launcher_profiles.json). False if none was written since.
static bool mc_running_dir(u64 started, char *out, i32 cap)
{
    out[0] = 0;
    wchar_t app[MAX_PATH], local[MAX_PATH], home[MAX_PATH];
    if (!GetEnvironmentVariableW(L"APPDATA", app, MAX_PATH) ||
        !GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH) ||
        !GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH))
        return false;
    enum { MAX = 32 };
    static thread_local wchar_t list[MAX][MAX_PATH];
    const wchar_t *dirs[MAX];
    i32 n = 0;
    auto add = [&](const wchar_t *fmt, const wchar_t *a, const wchar_t *b) {
        if (n < MAX && swprintf(list[n], MAX_PATH, fmt, a, b) >= 0) dirs[n] = list[n], n++;
    };
    Path base = {};
    char v[MAX_PATH * 2];
    wchar_t w[MAX_PATH];
    i64 len = 0;
    // The Minecraft Launcher: .minecraft, and each profile's own folder
    add(L"%s\\.minecraft%s", app, L"");
    swprintf(base.s, MAX_PATH, L"%s\\.minecraft", app);
    if (char *t = mc_read(base, L"launcher_profiles.json", &len)) {
        for (i32 i = 0; mc_json_dir(t, "\"gameDir\"", i, v, sizeof v); i++) {
            utf8_to_wide(v, w, MAX_PATH);
            add(L"%s%s", w, L"");
        }
        free(t);
    }
    // Prism: InstanceDir, relative to its own folder unless it's a whole path
    swprintf(base.s, MAX_PATH, L"%s\\PrismLauncher", app);
    wchar_t inst[MAX_PATH];
    swprintf(inst, MAX_PATH, L"%s\\instances", base.s);
    if (char *t = mc_read(base, L"prismlauncher.cfg", &len)) {
        if (ini_get(t, "InstanceDir", v, sizeof v)) {
            utf8_to_wide(v, w, MAX_PATH);
            if (w[0] && w[1] == L':') wcscpy(inst, w);
            else swprintf(inst, MAX_PATH, L"%s\\%s", base.s, w);
        }
        free(t);
    }
    add(L"%s\\*\\.minecraft%s", inst, L"");
    add(L"%s\\*\\minecraft%s", inst, L"");
    // CurseForge: minecraftRoot\Instances
    wchar_t cf[MAX_PATH];
    swprintf(cf, MAX_PATH, L"%s\\curseforge\\minecraft", home);
    swprintf(base.s, MAX_PATH, L"%s\\CurseForge", app);
    if (char *t = mc_read(base, L"storage.json", &len)) {
        if (mc_json_dir(t, "minecraftRoot", 0, v, sizeof v)) utf8_to_wide(v, cf, MAX_PATH);
        free(t);
    }
    add(L"%s\\Instances\\*%s", cf, L"");
    add(L"%s\\ModrinthApp\\profiles\\*%s", app, L"");
    add(L"%s\\ATLauncher\\instances\\*%s", app, L"");
    add(L"%s\\gdlauncher_carbon\\data\\instances\\*\\instance%s", app, L"");
    add(L"%s\\.ftba\\instances\\*%s", local, L"");
    add(L"%s\\.technic\\modpacks\\*%s", app, L"");
    return mc_newest_log(dirs, n, started, out, cap);
}

// A running modpack's icon, as its launcher shows it: Prism's and MultiMC's instance.cfg names it (iconKey), a file
// of that name in the launcher's icons folder (beside its instances folder). Prism's own built-in icons aren't files
// and give none, and nor does any other launcher. False when there is none.
static bool mc_pack_icon(const char *cmd, const char *found, Path *out)
{
    char dir[MAX_PATH * 2];
    if (!mc_game_dir(cmd, found, dir, sizeof dir)) return false;
    // A folder's parent, without trailing slashes; false at the top
    auto parent = [](Path *p) {
        size_t n = wcslen(p->s);
        while (n > 3 && (p->s[n - 1] == L'\\' || p->s[n - 1] == L'/')) p->s[--n] = 0;
        wchar_t *cut = wcsrchr(p->s, L'\\'), *cut2 = wcsrchr(p->s, L'/');
        if (cut2 > cut) cut = cut2;
        if (!cut) return false;
        *cut = 0;
        return true;
    };
    Path inst = {};
    utf8_to_wide(dir, inst.s, MAX_PATH);
    if (!parent(&inst)) return false; // the game's folder is in its instance's
    i64 len = 0;
    char *t = mc_read(inst, L"instance.cfg", &len), key[128] = "";
    if (!t) return false;
    bool named = ini_get(t, "iconKey", key, sizeof key) && key[0];
    free(t);
    if (!named || strpbrk(key, "\\/:")) return false;
    Path root = inst;
    if (!parent(&root) || !parent(&root)) return false; // the instance is in instances, in the launcher's folder
    static const wchar_t *const exts[] = {L".png", L".jpg", L".jpeg", L".ico"};
    for (const wchar_t *ext : exts) {
        wchar_t name[160];
        swprintf(name, COUNT(name), L"icons\\%hs%s", key, ext);
        *out = path_join(root, name);
        if (GetFileAttributesW(out->s) != INVALID_FILE_ATTRIBUTES) return true;
    }
    return false;
}

// What the game's folder and the record by it say. False if there is no folder.
static bool mc_read_record(const char *game_dir, McClues *c)
{
    *c = {};
    Path here = {};
    utf8_to_wide(game_dir, here.s, MAX_PATH);
    size_t hl = wcslen(here.s);
    while (hl > 3 && (here.s[hl - 1] == L'\\' || here.s[hl - 1] == L'/')) here.s[--hl] = 0;
    if (!hl || GetFileAttributesW(here.s) == INVALID_FILE_ATTRIBUTES) return false;
    Path up = here;
    wchar_t *cut = wcsrchr(up.s, L'\\'), *cut2 = wcsrchr(up.s, L'/');
    if (cut2 > cut) cut = cut2;
    if (cut) *cut = 0;

    i64 len = 0;
    char *t = 0, v[64];
    if ((t = mc_read(up, L"instance.cfg", &len)) != 0) {
        str_set(c->launcher, "prism");
        if (ini_get(t, "ManagedPack", v, sizeof v) && !_stricmp(v, "true") && ini_get(t, "ManagedPackType", v, sizeof v)) {
            str_set(c->platform, !_stricmp(v, "flame") ? "curseforge" : !_stricmp(v, "modrinth") ? "modrinth" : "");
            ini_get(t, "ManagedPackID", c->project, sizeof c->project);
            ini_get(t, "ManagedPackVersionID", c->version, sizeof c->version);
            if (c->project[0]) { // without an ID the name is the file's the pack was imported from
                ini_get(t, "ManagedPackName", c->man_name, sizeof c->man_name);
                ini_get(t, "ManagedPackVersionName", c->man_version, sizeof c->man_version);
            }
        }
        free(t);
        t = 0;
        // The Minecraft version and the loader: Prism puts neither --version nor the loader's main class on the
        // command line
        if ((t = mc_read(up, L"mmc-pack.json", &len)) != 0) {
            const char *u = strstr(t, "\"net.minecraft\"");
            const char *k = u ? strstr(u, "\"version\"") : 0;
            const char *q = k ? strchr(k + 9, '"') : 0;
            for (i32 n = 0; q && n < (i32)sizeof c->mc - 1 && (isdigit((u8)q[1 + n]) || q[1 + n] == '.'); n++) c->mc[n] = q[1 + n], c->mc[n + 1] = 0;
            str_set(c->loader, strstr(t, "\"org.quiltmc.quilt-loader\"") ? "quilt" : strstr(t, "\"net.fabricmc.fabric-loader\"") ? "fabric"
                               : strstr(t, "\"net.neoforged\"") ? "neoforge" : strstr(t, "\"net.minecraftforge\"") ? "forge" : "");
        }
    } else if ((t = mc_read(here, L"minecraftinstance.json", &len)) != 0 || (t = mc_read(up, L"minecraftinstance.json", &len)) != 0) {
        str_set(c->launcher, "curseforge");
        if (json_path(t, len, "projectID", c->project, sizeof c->project) && strcmp(c->project, "0")) {
            str_set(c->platform, "curseforge");
            json_path(t, len, "fileID", c->version, sizeof c->version);
        } else {
            c->project[0] = 0;
        }
    } else if ((t = mc_read(up, L"instance.json", &len)) != 0 || (t = mc_read(here, L"instance.json", &len)) != 0) {
        if (json_path(t, len, "modpack.project_id", c->project, sizeof c->project)) {
            str_set(c->launcher, "gdlauncher");
            json_path(t, len, "modpack.platform", v, sizeof v);
            str_set(c->platform, !_stricmp(v, "curseforge") ? "curseforge" : !_stricmp(v, "modrinth") ? "modrinth" : "");
            if (!json_path(t, len, "modpack.version_id", c->version, sizeof c->version))
                json_path(t, len, "modpack.file_id", c->version, sizeof c->version);
        } else if (json_path(t, len, "launcher.modrinthProject.id", c->project, sizeof c->project)) {
            str_set(c->launcher, "atlauncher");
            str_set(c->platform, "modrinth");
        } else if (json_path(t, len, "launcher.curseForgeProject.id", c->project, sizeof c->project)) {
            str_set(c->launcher, "atlauncher");
            str_set(c->platform, "curseforge");
        } else if (json_path(t, len, "versionId", v, sizeof v) && json_path(t, len, "id", v, sizeof v)) {
            str_set(c->launcher, "ftb");
        }
    }
    free(t);
    t = 0;
    if (!c->platform[0] || !c->project[0]) c->platform[0] = c->project[0] = c->version[0] = 0;

    // The pack's own manifest, kept by an instance imported from a file: its name and its mods' projects
    static McFile files[1024]; // the main thread is the only one asking
    i32 nfiles = 0;
    bool flame = false;
    if ((t = mc_read(path_join(up, L"mrpack"), L"modrinth.index.json", &len)) != 0) {
        c->man_name[0] = c->man_version[0] = 0;
        json_path(t, len, "name", c->man_name, sizeof c->man_name);
        json_path(t, len, "versionId", c->man_version, sizeof c->man_version);
        nfiles = mc_manifest_files(t, len, files, COUNT(files));
    } else if ((t = mc_read(path_join(up, L"flame"), L"manifest.json", &len)) != 0) {
        c->man_name[0] = c->man_version[0] = 0;
        json_path(t, len, "name", c->man_name, sizeof c->man_name);
        json_path(t, len, "version", c->man_version, sizeof c->man_version);
        json_path(t, len, "author", c->man_author, sizeof c->man_author);
        nfiles = mc_manifest_files(t, len, files, COUNT(files));
        flame = true;
    }
    free(t);
    if (!c->man_name[0]) c->man_version[0] = c->man_author[0] = 0;
    // CurseForge's manifest names no files: its projects stand for the mods
    if (flame)
        for (i32 i = 0; i < nfiles && c->mods_listed < COUNT(c->mods); i++) str_set(c->mods[c->mods_listed++], files[i].id);

    // The mods folder: every jar counts, and is listed with its fingerprints. In mods, each is listed by its
    // Modrinth project when the manifest has its file, those first, else by its name
    static char names[COUNT(c->mods)][48];
    i32 nnames = 0;
    WIN32_FIND_DATAW fd;
    Path mods = path_join(here, L"mods");
    HANDLE h = FindFirstFileW(path_join(mods, L"*.jar").s, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char file[160], name[48];
            wide_to_utf8(fd.cFileName, file, sizeof file);
            c->mod_count++;
            if (c->jars_listed < COUNT(c->jars)) {
                auto &jar = c->jars[c->jars_listed];
                mc_mod_name(file, jar.name, sizeof jar.name);
                u64 size = (u64)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
                u64 time = (u64)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime;
                i32 r = mc_jar_hashes(path_join(mods, fd.cFileName), size, time, jar.sha1, &jar.fp);
                if (r > 0) c->jars_listed++;
                else if (r < 0) c->hashing = true;
            }
            if (flame) continue;
            const char *id = 0;
            for (i32 i = 0; i < nfiles && !id; i++)
                if (files[i].file[0] && !_stricmp(files[i].file, file)) id = files[i].id;
            if (id) {
                if (c->mods_listed < COUNT(c->mods)) str_set(c->mods[c->mods_listed++], id);
                continue;
            }
            mc_mod_name(file, name, sizeof name);
            bool seen = false; // one name for a mod split over several jars
            for (i32 i = 0; i < nnames && !seen; i++) seen = !strcmp(names[i], name);
            if (strlen(name) >= 2 && !seen && nnames < COUNT(names)) str_set(names[nnames++], name);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    for (i32 i = 0; i < nnames && c->mods_listed < COUNT(c->mods); i++) str_set(c->mods[c->mods_listed++], names[i]);
    return true;
}

// A string into JSON, quoted; anything that isn't printable is left out.
static void mc_put(char *out, i32 cap, i32 *n, const char *s)
{
    if (*n < cap - 1) out[(*n)++] = '"';
    for (; *s && *n < cap - 3; s++) {
        if ((u8)*s < ' ') continue;
        if (*s == '"' || *s == '\\') out[(*n)++] = '\\';
        out[(*n)++] = *s;
    }
    if (*n < cap - 1) out[(*n)++] = '"';
    out[*n] = 0;
}

// The art service's clues for a running Minecraft, from its command line and the folder mc_running_dir found
// (`found`, may be ""): {"mc":{...}}. 1 with them, 0 if it isn't one or its folder can't be found, -1 while its
// jars' fingerprints are being worked out (GAMEDB_RESOLVED says when to ask again).
static i32 mc_clues(const char *cmdline, const char *found, char *out, i32 cap)
{
    char dir[MAX_PATH * 2], ver[64];
    static char low[32768]; // modded command lines run long
    i32 l = 0;
    for (; cmdline[l] && l < (i32)sizeof low - 1; l++) low[l] = (char)tolower((u8)cmdline[l]);
    low[l] = 0;
    if (!strstr(low, "minecraft") || !mc_game_dir(cmdline, found, dir, sizeof dir)) return 0;
    static McClues c; // big; the main thread is the only one asking
    if (!mc_read_record(dir, &c)) return 0;
    if (c.hashing) return -1;
    if (mc_arg(cmdline, "--version", ver, sizeof ver)) {
        i32 n = 0;
        while (n < (i32)sizeof c.mc - 1 && (isdigit((u8)ver[n]) || ver[n] == '.')) { c.mc[n] = ver[n]; n++; }
        c.mc[n] = 0;
    }
    if (!c.loader[0])
        str_set(c.loader, strstr(low, "net.fabricmc") ? "fabric" : strstr(low, "org.quiltmc") ? "quilt"
                          : strstr(low, "neoforge") ? "neoforge" : strstr(low, "forge") || strstr(low, "fml") ? "forge" : "vanilla");
    if (!c.launcher[0]) str_set(c.launcher, "other");

    i32 n = snprintf(out, cap, "{\"mc\":{\"launcher\":");
    mc_put(out, cap, &n, c.launcher);
    n += snprintf(out + n, cap - n, ",\"mc\":");
    mc_put(out, cap, &n, c.mc);
    n += snprintf(out + n, cap - n, ",\"loader\":");
    mc_put(out, cap, &n, c.loader);
    if (c.platform[0]) {
        n += snprintf(out + n, cap - n, ",\"pack\":{\"platform\":");
        mc_put(out, cap, &n, c.platform);
        n += snprintf(out + n, cap - n, ",\"project\":");
        mc_put(out, cap, &n, c.project);
        n += snprintf(out + n, cap - n, ",\"version\":");
        mc_put(out, cap, &n, c.version);
        n += snprintf(out + n, cap - n, "}");
    }
    if (c.man_name[0]) {
        n += snprintf(out + n, cap - n, ",\"manifest\":{\"name\":");
        mc_put(out, cap, &n, c.man_name);
        if (c.man_version[0]) {
            n += snprintf(out + n, cap - n, ",\"version\":");
            mc_put(out, cap, &n, c.man_version);
        }
        if (c.man_author[0]) {
            n += snprintf(out + n, cap - n, ",\"author\":");
            mc_put(out, cap, &n, c.man_author);
        }
        n += snprintf(out + n, cap - n, "}");
    }
    n += snprintf(out + n, cap - n, ",\"mod_count\":%d,\"mods\":[", c.mod_count);
    for (i32 i = 0; i < c.mods_listed && n < cap - 120; i++) {
        if (i) out[n++] = ',';
        mc_put(out, cap, &n, c.mods[i]);
    }
    n += snprintf(out + n, cap - n, "],\"files\":[");
    for (i32 i = 0; i < c.jars_listed && n < cap - 160; i++) {
        if (i) out[n++] = ',';
        out[n++] = '[';
        mc_put(out, cap, &n, c.jars[i].name);
        n += snprintf(out + n, cap - n, ",\"%s\",%u]", c.jars[i].sha1, c.jars[i].fp);
    }
    n += snprintf(out + n, cap - n, "]}}");
    return n < cap - 1 ? 1 : 0;
}
