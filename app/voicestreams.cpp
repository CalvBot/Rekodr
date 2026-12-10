// VoiceStreams (a Vencord plugin, github.com/CalvBot/vencord-voicestreams) plays each person in a Discord call from
// an exe of their own, "discord-<username>-<user id>.exe" ("discord-<user id>.exe" when the username has nothing a
// file name can hold), whose File description is their username as typed. Rekodr records each as an app, so each
// person is a track; with the File description at hand (the exe is still there) the track goes by it, like any app.
// This names the rest: after the username in the exe's name, else the user id. VOICESTREAMS_ON is the one switch:
// off, those exes are named like any other app.
static const bool VOICESTREAMS_ON = true;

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
