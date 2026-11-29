// Minecraft's modpacks. javaw.exe is every Minecraft there is, so which modpack a running one is comes from the
// record its launcher keeps by the game's folder (mc_game_dir), else the pack's own manifest beside it, else its
// mods. What is sent to the art service to name the pack is only: the launcher, the pack's platform (Modrinth or
// CurseForge) and its project and version ids, the manifest's name, version and author, the Minecraft version and
// loader, how many mods there are, and the mods: each one's Modrinth or CurseForge project from the manifest, else
// its file name with the version cut off. Never a path, and never an instance's name, which the player chose.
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
};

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
// natives folder in -Djava.library.path, which needn't exist). Else the folder it runs in (`cwd`, may be "") when
// that holds a logs folder: launchers start the game in its folder, and Sodium on Windows replaces the command line
// the process shows. False if none of them is there.
static bool mc_game_dir(const char *cmd, const char *cwd, char *out, i32 cap)
{
    if (mc_arg(cmd, "--gameDir", out, cap)) return true;
    out[0] = 0;
    char inst[MAX_PATH * 2] = "";
    bool prism = strstr(cmd, "org.prismlauncher.EntryPoint") || strstr(cmd, "org.multimc.EntryPoint");
    if (!prism || !mc_arg(cmd, "-Djava.library.path", inst, sizeof inst)) {
        if (!cwd[0]) return false;
        char logs[MAX_PATH * 2];
        snprintf(logs, sizeof logs, "%s/logs", cwd);
        wchar_t w[MAX_PATH];
        utf8_to_wide(logs, w, MAX_PATH);
        DWORD at = GetFileAttributesW(w);
        if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) return false;
        snprintf(out, cap, "%s", cwd);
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
        if (j_get(t, len, "projectID", c->project, sizeof c->project) && strcmp(c->project, "0")) {
            str_set(c->platform, "curseforge");
            j_get(t, len, "fileID", c->version, sizeof c->version);
        } else {
            c->project[0] = 0;
        }
    } else if ((t = mc_read(up, L"instance.json", &len)) != 0 || (t = mc_read(here, L"instance.json", &len)) != 0) {
        if (j_get(t, len, "modpack.project_id", c->project, sizeof c->project)) {
            str_set(c->launcher, "gdlauncher");
            j_get(t, len, "modpack.platform", v, sizeof v);
            str_set(c->platform, !_stricmp(v, "curseforge") ? "curseforge" : !_stricmp(v, "modrinth") ? "modrinth" : "");
            if (!j_get(t, len, "modpack.version_id", c->version, sizeof c->version))
                j_get(t, len, "modpack.file_id", c->version, sizeof c->version);
        } else if (j_get(t, len, "launcher.modrinthProject.id", c->project, sizeof c->project)) {
            str_set(c->launcher, "atlauncher");
            str_set(c->platform, "modrinth");
        } else if (j_get(t, len, "launcher.curseForgeProject.id", c->project, sizeof c->project)) {
            str_set(c->launcher, "atlauncher");
            str_set(c->platform, "curseforge");
        } else if (j_get(t, len, "versionId", v, sizeof v) && j_get(t, len, "id", v, sizeof v)) {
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
        j_get(t, len, "name", c->man_name, sizeof c->man_name);
        j_get(t, len, "versionId", c->man_version, sizeof c->man_version);
        nfiles = mc_manifest_files(t, len, files, COUNT(files));
    } else if ((t = mc_read(path_join(up, L"flame"), L"manifest.json", &len)) != 0) {
        c->man_name[0] = c->man_version[0] = 0;
        j_get(t, len, "name", c->man_name, sizeof c->man_name);
        j_get(t, len, "version", c->man_version, sizeof c->man_version);
        j_get(t, len, "author", c->man_author, sizeof c->man_author);
        nfiles = mc_manifest_files(t, len, files, COUNT(files));
        flame = true;
    }
    free(t);
    if (!c->man_name[0]) c->man_version[0] = c->man_author[0] = 0;
    // CurseForge's manifest names no files: its projects stand for the mods
    if (flame)
        for (i32 i = 0; i < nfiles && c->mods_listed < COUNT(c->mods); i++) str_set(c->mods[c->mods_listed++], files[i].id);

    // The mods folder: every jar counts. Each is listed by its Modrinth project when the manifest has its file,
    // those first, else by its name
    static char names[COUNT(c->mods)][48];
    i32 nnames = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(path_join(here, L"mods"), L"*.jar").s, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char file[160], name[48];
            wide_to_utf8(fd.cFileName, file, sizeof file);
            c->mod_count++;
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

// The art service's clues for a running Minecraft, from its command line and the folder it runs in (`cwd`, may be
// ""): {"mc":{...}}. False if it isn't one, or its folder can't be found.
static bool mc_clues(const char *cmdline, const char *cwd, char *out, i32 cap)
{
    char dir[MAX_PATH * 2], ver[64];
    static char low[32768]; // modded command lines run long
    i32 l = 0;
    for (; cmdline[l] && l < (i32)sizeof low - 1; l++) low[l] = (char)tolower((u8)cmdline[l]);
    low[l] = 0;
    if (!strstr(low, "minecraft") || !mc_game_dir(cmdline, cwd, dir, sizeof dir)) return false;
    static McClues c; // big; the main thread is the only one asking
    if (!mc_read_record(dir, &c)) return false;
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
    n += snprintf(out + n, cap - n, "]}}");
    return n < cap - 1;
}
