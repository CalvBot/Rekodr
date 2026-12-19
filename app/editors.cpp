// Open with: video editors a clip opens in the way Explorer's Open with opens it, the editor started with the
// video as its one argument. Nothing is ever rendered for it: the editor gets the original file, and a clip with an
// edit gets the edit as an FCP7 XML (edit_export_xml), the original referred to whole: an editor the player
// added and set to take the XML is started with the XML, VEGAS Pro starts with the file and the XML is shown in Explorer
// for File > Import.
// The editors in EDITORS are found where they install, unless
// the player picked the exe in Options; exes the player added open the same way. Each is shown with its exe's own
// icon, and only the ones found are listed. DaVinci Resolve is listed first when it's found. It takes no file on
// its command line: from the editor it gets the edit as OTIO instead (ed_open_in), and the Library leaves it out.
// CapCut ignores a file on its command line too: it is started bare, and the clip is shown selected in Explorer
// to drag in.

struct EditorKind {
    const char    *name;
    const wchar_t *listed; // its name in Windows' list of installed programs, or the start of it before a space
    const wchar_t *exe;    // its exe's name; one * stands for any run of characters
    const wchar_t *dir;    // where it installs, with %variables%; one * in the last folder for a version
    bool           bare;   // ignores a file on its command line: started without one, the clip shown in Explorer
};
static const EditorKind EDITOR_KIND[EDITOR_KINDS] = {
    {"VEGAS Pro", L"VEGAS Pro", L"vegas*.exe", L"%ProgramFiles%\\VEGAS\\VEGAS Pro *", false},
    {"CapCut", L"CapCut", L"CapCut.exe", L"%LOCALAPPDATA%\\CapCut\\Apps", true},
};

struct OpenWith {
    char name[64];
    Path exe;
    i32  kind;  // EDITOR_KIND's, or -1 for one the player added
    bool resolve; // DaVinci Resolve, which takes the editor's XML
    bool xml;     // one the player added that is started with an edited clip's XML (Config.editors_xml)
    i32  added; // its slot in Config.editors_added
    ID3D11ShaderResourceView *icon;
    bool icon_tried;
};
static OpenWith g_open_with[1 + EDITOR_KINDS + EDITORS_ADDED];
static i32 g_open_with_count;
static bool g_open_with_found;

static Path lib_item_path(const LibItem &it);  // library.cpp
static Path lib_edit_path(const LibItem &it);
static bool edit_export_xml(const LibItem &item, const Path &path, const EditRecord &e, f64 duration, Path *out);
static bool edit_read_wait(const Path &file, EditRecord *e, u32 ms); // editor.cpp
static bool edit_is_default(const EditRecord &e);

static bool name_fits(const wchar_t *name, const wchar_t *pat)
{
    const wchar_t *star = wcschr(pat, L'*');
    if (!star) return !_wcsicmp(name, pat);
    size_t pre = star - pat, post = wcslen(star + 1), n = wcslen(name);
    return n >= pre + post && !_wcsnicmp(name, pat, pre) && !_wcsicmp(name + n - post, star + 1);
}

// Whether the editor at exe is one started without the file (EditorKind.bare), found or added by the player.
static bool editor_bare(const wchar_t *exe)
{
    const wchar_t *slash = wcsrchr(exe, L'\\');
    const wchar_t *name = slash ? slash + 1 : exe;
    for (i32 k = 0; k < EDITOR_KINDS; k++)
        if (EDITOR_KIND[k].bare && name_fits(name, EDITOR_KIND[k].exe)) return true;
    return false;
}

// The first number in a name and the one after its dot: "VEGAS Pro 22.0" 22000, "vegas220.exe" 220000.
static i64 name_version(const wchar_t *s)
{
    while (*s && !iswdigit(*s)) s++;
    i64 major = wcstol(s, (wchar_t **)&s, 10), minor = *s == L'.' ? wcstol(s + 1, 0, 10) : 0;
    return major * 1000 + minor;
}

// The exe in dir whose name fits pat (the shortest name of those, an uninstaller never).
static bool exe_in(const wchar_t *dir, const wchar_t *pat, Path *out)
{
    wchar_t spec[MAX_PATH];
    swprintf(spec, MAX_PATH, L"%s\\%s", dir, pat);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(spec, &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t best = 0;
    do {
        size_t n = wcslen(fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY || wcsstr(fd.cFileName, L"unins") || (best && n >= best)) continue;
        swprintf(out->s, MAX_PATH, L"%s\\%s", dir, fd.cFileName);
        best = n;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best > 0;
}

// Where it installs, the newest version folder when there are several.
static bool editor_in_dir(const EditorKind &k, Path *out)
{
    wchar_t dir[MAX_PATH];
    if (!ExpandEnvironmentStringsW(k.dir, dir, MAX_PATH) || wcschr(dir, L'%')) return false;
    if (!wcschr(dir, L'*')) return exe_in(dir, k.exe, out);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(dir, &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    wchar_t *slash = wcsrchr(dir, L'\\');
    i64 best = -1;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || name_version(fd.cFileName) <= best) continue;
        wchar_t sub[MAX_PATH];
        swprintf(sub, MAX_PATH, L"%.*s\\%s", (int)(slash - dir), dir, fd.cFileName);
        if (exe_in(sub, k.exe, out)) best = name_version(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best >= 0;
}

// Windows' list of installed programs: the newest one with the editor's name, its exe from its icon or the
// folder it's in.
static bool editor_listed(const EditorKind &k, Path *out)
{
    static const struct { HKEY root; const wchar_t *path; } places[] = {
        {HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
        {HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
        {HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"},
    };
    size_t ln = wcslen(k.listed);
    i64 best = -1;
    for (i32 p = 0; p < COUNT(places); p++) {
        HKEY key;
        if (RegOpenKeyExW(places[p].root, places[p].path, 0, KEY_READ, &key) != ERROR_SUCCESS) continue;
        wchar_t sub[256];
        for (DWORD i = 0;; i++) {
            DWORD len = COUNT(sub);
            if (RegEnumKeyExW(key, i, sub, &len, 0, 0, 0, 0) != ERROR_SUCCESS) break;
            wchar_t name[256], icon[MAX_PATH], dir[MAX_PATH];
            DWORD bytes = sizeof name;
            if (RegGetValueW(key, sub, L"DisplayName", RRF_RT_REG_SZ, 0, name, &bytes) != ERROR_SUCCESS) continue;
            if (_wcsnicmp(name, k.listed, ln) || (name[ln] && name[ln] != L' ') || name_version(name) <= best) continue;
            Path exe = {};
            bytes = sizeof icon;
            if (RegGetValueW(key, sub, L"DisplayIcon", RRF_RT_REG_SZ, 0, icon, &bytes) == ERROR_SUCCESS) {
                // "C:\path\file.exe",0 -> C:\path\file.exe
                wchar_t *from = icon[0] == L'"' ? icon + 1 : icon;
                if (wchar_t *q = wcschr(from, L'"')) *q = 0;
                if (wchar_t *comma = wcsrchr(from, L','))
                    if (comma > from + 3 && (iswdigit(comma[1]) || comma[1] == L'-')) *comma = 0;
                const wchar_t *file = wcsrchr(from, L'\\');
                if (file && name_fits(file + 1, k.exe) && path_is_file(from)) swprintf(exe.s, MAX_PATH, L"%s", from);
            }
            bytes = sizeof dir;
            if (!exe.s[0] && RegGetValueW(key, sub, L"InstallLocation", RRF_RT_REG_SZ, 0, dir, &bytes) == ERROR_SUCCESS &&
                dir[0]) {
                size_t n = wcslen(dir);
                if (dir[n - 1] == L'\\') dir[n - 1] = 0;
                exe_in(dir, k.exe, &exe);
            }
            if (!exe.s[0]) continue;
            *out = exe;
            best = name_version(name);
        }
        RegCloseKey(key);
    }
    return best >= 0;
}

// App Paths, for an exe with one name: the path Windows' Run box finds it by.
static bool editor_app_path(const EditorKind &k, Path *out)
{
    if (wcschr(k.exe, L'*')) return false;
    wchar_t key[MAX_PATH];
    swprintf(key, MAX_PATH, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\%s", k.exe);
    HKEY roots[] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
    for (HKEY root : roots) {
        wchar_t v[MAX_PATH];
        DWORD bytes = sizeof v;
        if (RegGetValueW(root, key, 0, RRF_RT_REG_SZ, 0, v, &bytes) != ERROR_SUCCESS) continue;
        wchar_t *from = v[0] == L'"' ? v + 1 : v;
        if (wchar_t *q = wcschr(from, L'"')) *q = 0;
        if (path_is_file(from)) {
            swprintf(out->s, MAX_PATH, L"%s", from);
            return true;
        }
    }
    return false;
}

static bool editor_kind_exe(i32 kind, Path *out)
{
    const Path &set = g_app.config.editors[kind];
    if (set.s[0] && path_is_file(set.s)) {
        *out = set;
        return true;
    }
    const EditorKind &k = EDITOR_KIND[kind];
    return editor_app_path(k, out) || editor_listed(k, out) || editor_in_dir(k, out);
}

// DaVinci Resolve's exe: the one set in Options, else where Blackmagic puts it.
static bool editor_exe(Path *out)
{
    if (g_app.config.resolve.s[0] && path_is_file(g_app.config.resolve.s)) {
        *out = g_app.config.resolve;
        return true;
    }
    wchar_t pf[MAX_PATH];
    if (!GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH)) return false;
    swprintf(out->s, COUNT(out->s), L"%s\\Blackmagic Design\\DaVinci Resolve\\Resolve.exe", pf);
    return path_is_file(out->s);
}

// The editors that import Export's formats (ed_export_tile), each drawn as its exe's icon once it's found where it
// installs, else as a short name (Pr, R). Looked for once, the first time the menu opens.
enum ExportEditor { EXPORT_FOR_PREMIERE, EXPORT_FOR_RESOLVE, EXPORT_EDITORS };

static void export_editor_draw(ImDrawList *dl, i32 which, ImVec2 at, f32 size)
{
    static const EditorKind premiere = {"Premiere Pro", L"Adobe Premiere Pro", L"Adobe Premiere Pro.exe",
                                        L"%ProgramFiles%\\Adobe\\Adobe Premiere Pro *", false};
    static ID3D11ShaderResourceView *icons[EXPORT_EDITORS];
    static bool tried[EXPORT_EDITORS];
    if (which < 0 || which >= EXPORT_EDITORS) return;
    if (!tried[which]) {
        tried[which] = true;
        Path exe;
        bool found = which == EXPORT_FOR_RESOLVE ? editor_exe(&exe)
                                                 : editor_app_path(premiere, &exe) || editor_listed(premiere, &exe) ||
                                                       editor_in_dir(premiere, &exe);
        if (found) icons[which] = app_icon_load(exe);
    }
    if (icons[which]) {
        dl->AddImage((ImTextureID)(intptr_t)icons[which], at, ImVec2(at.x + size, at.y + size));
        return;
    }
    const char *letter = which == EXPORT_FOR_RESOLVE ? "R" : "Pr";
    dl->AddRectFilled(at, ImVec2(at.x + size, at.y + size), col32(COL_PANEL2), kit_px(4));
    ImGui::PushFont(g_font_small);
    ImVec2 ls = ImGui::CalcTextSize(letter);
    ImGui::PopFont();
    ImVec2 lp(floorf(at.x + (size - ls.x) / 2), floorf(at.y + (size - ls.y) / 2));
    dl->AddText(g_font_small, g_font_small->FontSize, lp, col32(COL_TEXT), letter);
}

// Looks for them all again: at start, and when Options is opened or changes one.
static void open_with_find()
{
    for (i32 i = 0; i < g_open_with_count; i++)
        gpu_release(g_open_with[i].icon);
    g_open_with_count = 0;
    g_open_with_found = true;
    OpenWith r = {};
    if (editor_exe(&r.exe)) {
        str_set(r.name, "DaVinci Resolve");
        r.kind = -1, r.resolve = true;
        g_open_with[g_open_with_count++] = r;
    }
    for (i32 k = 0; k < EDITOR_KINDS; k++) {
        OpenWith o = {};
        if (!editor_kind_exe(k, &o.exe)) continue;
        str_set(o.name, EDITOR_KIND[k].name);
        o.kind = k;
        g_open_with[g_open_with_count++] = o;
    }
    for (i32 a = 0; a < EDITORS_ADDED; a++) {
        const Path &p = g_app.config.editors_added[a];
        if (!p.s[0] || !path_is_file(p.s)) continue;
        OpenWith o = {};
        o.exe = p, o.kind = -1, o.added = a, o.xml = (g_app.config.editors_xml >> a) & 1;
        char u[MAX_PATH * 3];
        wide_to_utf8(p.s, u, sizeof u);
        exe_description(u, o.name, sizeof o.name);
        if (!o.name[0]) { // its file name without .exe
            const char *file = strrchr(u, '\\');
            str_set(o.name, file ? file + 1 : u);
            if (char *dot = strrchr(o.name, '.')) *dot = 0;
        }
        g_open_with[g_open_with_count++] = o;
    }
}

static i32 open_with_count()
{
    if (!g_open_with_found) open_with_find();
    return g_open_with_count;
}

static ID3D11ShaderResourceView *open_with_icon(OpenWith &o)
{
    if (!o.icon && !o.icon_tried) {
        o.icon_tried = true;
        o.icon = app_icon_load(o.exe);
    }
    return o.icon;
}

// Starts the editor app `exe` with `file`, or one that ignores a file (editor_bare) with none and the file shown in
// Explorer. Says what happened in msg.
static bool open_with_start(const Path &exe, const char *name, const Path &file, char *msg, i32 cap)
{
    bool bare = editor_bare(exe.s);
    wchar_t arg[MAX_PATH + 2], dir[MAX_PATH];
    swprintf(arg, COUNT(arg), L"\"%s\"", file.s);
    wcscpy_s(dir, exe.s);
    if (wchar_t *slash = wcsrchr(dir, L'\\')) *slash = 0;
    if (shell_execute(exe.s, bare ? 0 : arg, dir, SW_SHOWNORMAL) <= 32) {
        log_line("open with: %s didn't start (%d)", name, (int)GetLastError());
        snprintf(msg, cap, "%s didn't start", name);
        return false;
    }
    if (bare) {
        reveal_file(file);
        log_line("open with: %s, and %s shown in Explorer", name, log_tag(file.s).s);
        snprintf(msg, cap, "Opened %s. Drag the clip in from Explorer", name);
        return true;
    }
    log_line("open with: %s with %s", name, log_tag(file.s).s);
    snprintf(msg, cap, "Opened in %s", name);
    return true;
}

// Starts editor i with the clip, never rendering it: the original file, and with an edit the edit's XML (an
// editor set to take the XML is started with it; VEGAS Pro starts with the file and the XML is shown in Explorer; others get the file alone). Says what
// happened in msg. With an edit that can't be read nothing is started: the editor would get the uncut clip.
static bool open_with(i32 i, const LibItem &item, char *msg, i32 cap)
{
    OpenWith &o = g_open_with[i];
    const LibItem *it = &item;
    for (i32 k = 0; k < g_app.library.item_count; k++) // the library's, which knows where its file is now
        if (g_app.library.items[k].key == item.key) { it = &g_app.library.items[k]; break; }
    Path file = lib_item_path(*it);
    EditRecord rec;
    if (!edit_read_wait(lib_edit_path(*it), &rec, 300)) {
        log_line("open with: %s isn't started, as the clip's edit can't be read", o.name);
        snprintf(msg, cap, "Not opened: its edit can't be read right now. Try again in a moment");
        return false;
    }
    bool edited = !edit_is_default(rec);
    if (!edited || (!o.xml && o.kind != EDITOR_VEGAS))
        return open_with_start(o.exe, o.name, file, msg, cap);
    Path xml;
    if (!edit_export_xml(*it, file, rec, it->info.duration, &xml)) {
        log_line("open with: the edit's XML couldn't be written; %s gets the file", o.name);
        return open_with_start(o.exe, o.name, file, msg, cap);
    }
    if (o.xml) return open_with_start(o.exe, o.name, xml, msg, cap);
    if (!open_with_start(o.exe, o.name, file, msg, cap)) return false;
    reveal_file(xml);
    snprintf(msg, cap, "Opened %s. File > Import the XML shown in Explorer for the edit", o.name);
    return true;
}

// An editor's square button: its icon, or a tile with its first letter while it has none.
static bool open_with_button(i32 i, f32 size)
{
    OpenWith &o = g_open_with[i];
    char id[32];
    snprintf(id, sizeof id, "##openwith%d", i);
    ImVec2 a = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton(id, ImVec2(size, size));
    kit_tip(o.name);
    bool hot = ImGui::IsItemHovered(), held = hot && ImGui::IsItemActive();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 z(a.x + size, a.y + size);
    dl->AddRectFilled(a, z, col32(hot ? COL_HOVER : COL_PANEL2, held ? 0.8f : 1), kit_px(6));
    f32 pad = floorf(size * 0.18f);
    if (ID3D11ShaderResourceView *icon = open_with_icon(o))
        dl->AddImage((ImTextureID)(intptr_t)icon, ImVec2(a.x + pad, a.y + pad), ImVec2(z.x - pad, z.y - pad));
    else {
        char letter[8];
        ui_first_letter(o.name, letter);
        ImVec2 ls = ImGui::CalcTextSize(letter);
        dl->AddText(ImVec2(floorf(a.x + (size - ls.x) / 2), floorf(a.y + (size - ls.y) / 2)), col32(COL_TEXT), letter);
    }
    if (clicked) dev_click("button", o.name);
    return clicked;
}
