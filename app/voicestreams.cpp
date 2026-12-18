// VoiceStreams (a Vencord plugin, github.com/CalvBot/vencord-voicestreams) plays each person in a Discord call from
// an exe of their own, "discord-<username>-<user id>.exe" ("discord-<user id>.exe" when the username has nothing a
// file name can hold), whose File description is their username as typed. Rekodr records each as an app, so each
// person is a track; with the File description at hand (the exe is still there) the track goes by it, like any app.
// This names the rest: after the username in the exe's name, else the user id. Discord's own clip files name each
// person by user id only; their names come from the plugin's exes in %LOCALAPPDATA%\VoiceStreams
// (voicestreams_user_name). VOICESTREAMS_ON is the one switch: off, those exes are named like any other app and a
// Discord clip's people by their ids.
static const bool VOICESTREAMS_ON = true;
static wchar_t g_voicestreams_dir[MAX_PATH]; // tests: the plugin's folder instead of %LOCALAPPDATA%\VoiceStreams

// The person a VoiceStreams exe plays: the username in its name ("" when it has none) and their Discord user id
// (15 to 20 digits). False for any other exe.
static bool voicestreams_person(const char *exe, char *name, i32 name_cap, char *id, i32 id_cap)
{
    static const char prefix[] = "discord-";
    size_t n = strlen(exe);
    if (!VOICESTREAMS_ON || _strnicmp(exe, prefix, sizeof prefix - 1) || n < 4 || _stricmp(exe + n - 4, ".exe"))
        return false;
    const char *s = exe + sizeof prefix - 1, *e = exe + n - 4;
    const char *d = e;
    while (d > s && isdigit((u8)d[-1])) d--;
    i64 digits = e - d;
    if (digits < 15 || digits > 20 || (d > s && d[-1] != '-')) return false;
    i64 name_len = d > s ? d - 1 - s : 0;
    if (d > s && name_len < 1) return false;
    snprintf(name, name_cap, "%.*s", (i32)name_len, s);
    snprintf(id, id_cap, "%.*s", (i32)digits, d);
    return true;
}

// The name a VoiceStreams exe goes by without one from Options or its File description: the username in its name,
// else the user id. False for any other exe.
static bool voicestreams_name(const char *exe, char *out, i32 cap)
{
    char name[64], id[24];
    if (!voicestreams_person(exe, name, sizeof name, id, sizeof id)) return false;
    snprintf(out, cap, "%s", name[0] ? name : id);
    return true;
}
// Calls each(exe, path, name, id) for every exe of VoiceStreams' (clips-on, then clips-off) with its full path
// (UTF-8) and the username and user id in its name, until one returns true. Whether one did.
template <typename F> static bool voicestreams_each(F each)
{
    if (!VOICESTREAMS_ON) return false;
    wchar_t dir[MAX_PATH];
    if (g_voicestreams_dir[0]) wcscpy_s(dir, g_voicestreams_dir);
    else {
        wchar_t *local = 0;
        if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, 0, &local))) return false;
        swprintf(dir, COUNT(dir), L"%s\\VoiceStreams", local);
        CoTaskMemFree(local);
    }
    static const wchar_t *const subs[] = {L"clips-on", L"clips-off"};
    for (const wchar_t *sub : subs) {
        wchar_t pat[MAX_PATH];
        swprintf(pat, COUNT(pat), L"%s\\%s\\discord-*.exe", dir, sub);
        WIN32_FIND_DATAW f;
        HANDLE h = FindFirstFileW(pat, &f);
        if (h == INVALID_HANDLE_VALUE) continue;
        bool found = false;
        do {
            char exe[MAX_PATH], name[64], who[24];
            wide_to_utf8(f.cFileName, exe, sizeof exe);
            if (!voicestreams_person(exe, name, sizeof name, who, sizeof who)) continue;
            char path[MAX_PATH * 3];
            snprintf(path, sizeof path, "%ls\\%ls\\%s", dir, sub, exe);
            found = each(exe, path, name, who);
        } while (!found && FindNextFileW(h, &f));
        FindClose(h);
        if (found) return true;
    }
    return false;
}

// The name of Discord user `id` (digits) as VoiceStreams knows it: the File description of the plugin's exe for them
// (their username as typed), else the username in its name. False when the plugin has no exe for them (it isn't
// installed, or they were never in a call with it), and the caller shows the id. Any thread.
static bool voicestreams_user_name(const char *id, char *out, i32 cap)
{
    out[0] = 0;
    if (!id[0]) return false;
    return voicestreams_each([&](const char *, const char *path, const char *name, const char *who) {
        if (strcmp(who, id)) return false;
        exe_description(path, out, cap);
        if (!out[0]) snprintf(out, cap, "%s", name);
        return out[0] != 0;
    });
}

// The VoiceStreams exe of the Discord user named `who` (the username in the exe's name or its File description, any
// case): its file name in `exe` and its full path in `path` (UTF-8). False when the plugin has none for them. Any
// thread.
static bool voicestreams_exe_named(const char *who, char *exe, i32 exe_cap, char *path, i32 path_cap)
{
    if (!who[0]) return false;
    return voicestreams_each([&](const char *e, const char *p, const char *name, const char *) {
        if (_stricmp(name, who)) {
            char desc[64];
            exe_description(p, desc, sizeof desc);
            if (_stricmp(desc, who)) return false;
        }
        snprintf(exe, exe_cap, "%s", e);
        snprintf(path, path_cap, "%s", p);
        return true;
    });
}
