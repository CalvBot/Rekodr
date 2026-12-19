// The games database: which exe is which game, its proper name, and where its icon and hero are.
//
// Rekodr fetches it itself; nothing is shipped with it. With Rekodr's service on (ART_SERVICE_HOST; "art_service"
// in settings.txt names another, "" none), a game that starts is looked up there (POST /v1/lookup): the service
// names it and says where its icon and hero (a cover for a game with no hero) are. Only a game is asked about: one sorted as a Game, one
// Discord's list knows, or one a store installed (storeids.cpp). With the service off nothing goes to it: names
// come from Discord's public list of the games it can detect (about 25,000, each with its exe names, the folders
// they sit in and, for an exe many programs share, the command line that tells them apart), and art from
// SteamGridDB with the player's own key ("sgdb_key"), else Discord's image server. Discord's list is also what is
// used when the service can't be asked. All of it is kept in the cache (cache.cpp), in Game lookups:
//   detectable.json   Discord's list as fetched, again after a day
//   games.tsv         the same, one game a line, which is what is loaded:
//                     id, name, icon, cover, Steam id, other names (|), exes (|; "!" first marks a launcher,
//                     ">" a shared exe; the command line it needs follows a \x1f)
//   lookups\<hash>.json   the service's answer to a lookup (its ETag "v" in it), asked again after a day
// and in Game art:
//   <id>-art.json     where a game's pictures are: the service's answer (a lookup's or /v1/art's), or with the
//                     service off, what SteamGridDB has. Asked again after a day (a week with it off)
//   <id>-icon.png, <id>-art.jpg   the pictures, each with a .url file beside it naming the address it came from
//                     ("none" = there is none); one whose address isn't the art file's any more is fetched again
// A game's id is its file name there: the service's key for it (":" made "_"), Discord's id with the service off,
// or "n" and a hash of its name's letters for one known only by its name.
// One worker thread does the fetching and the loading. The index is never changed once built, only replaced, and
// readers copy what they find out of it under the lock, so any thread may ask.

struct GameInfo {
    char id[48];
    char key[48];             // the service's key for it ("d<discord id>", "s<sgdb id>", ...); "" = not known
    char name[128];
    char icon[40], cover[40]; // Discord's hashes; "" = none
    u32  steam;               // Steam's id for it, 0 = not on Steam
    bool launcher;            // matched by its launcher's exe, not the game's
};

struct GameRow {
    const char *id, *name, *icon, *cover, *aliases, *exes;
    u32 steam;
};
struct GameKey {
    u64 hash;
    i32 row;
};
struct GameIndex {
    char    *text; // games.tsv, cut into strings in place
    GameRow *rows;
    i32      row_count;
    GameKey *exes;  // by an exe's file name, sorted
    i32      exe_count;
    GameKey *names; // by the letters of a name or other name, sorted
    i32      name_count;
};

enum { GAMEDB_LOADED = 1, GAMEDB_ART = 2, GAMEDB_RESOLVED = 3, GAMEDB_FOUND = 6, // FOUND: a search answered
       GAMEDB_EMOJI = 7,   // EMOJI: the service gave the game called `text` another emoji than it had
       GAMEDB_ONLINE = 8 }; // ONLINE: a first setup ended, so what wasn't asked for during it is now
enum GameArt { ART_ICON, ART_HERO };

// What the service said to a lookup. `failed`: it couldn't be asked and nothing it said before is kept, so Discord's
// list decides.
struct LookAnswer {
    char name[128], key[48], how[16]; // how: its "matched_by"
    f32  confidence;
    char ask_args[1344];              // a shared exe: what to look for in its command line, one a line; "" = none
    bool software;                    // a Steam app Steam's store calls software, not a game ("steam_type")
    bool not_game;                    // a reviewer marked it as not a game (matched_by "not_game")
    bool launcher;                    // a launcher's exe gave it ("launcher": true), so it is less sure
    bool failed;
};

struct GameDbShared {
    SRWLOCK    lock;
    GameIndex *index;
    HANDLE     thread, wake;
    HANDLE     find_thread, find_wake; // the searches a player types, on a thread of their own
    volatile LONG stop;
    volatile bool online;   // may fetch; a first setup's end sets it while the workers run
    char       service[128]; // the service's host; "" = don't ask it
    char       service_key[72]; // what requests to it are signed with (gamedb_set_service)
    // Where Share raw file asks for links and the PIN check (rawshare.cpp): the service above, or Rekodr's own host
    // with game detection off (gamedb_set_service). Used only with Config.raw_share on.
    char       raw_service[128], raw_service_key[72];
    char       sgdb_key[72]; // the player's own SteamGridDB key; "" = none
    // Art asked for, not fetched yet, newest first. `paced`: it needs the service, which has been asked enough for
    // now. `quiet`: a picture is there, and only whether it is still the one to show is looked at.
    struct { char id[48], key[48], hash[40], name[128]; u32 steam; GameArt kind; bool paced, quiet; } want[64];
    i32        want_count;
    // Lookups and games the player picked (`pick`), by a hash of what is sent: being sent (body set) or answered.
    // The oldest answer makes room.
    struct { u64 hash; char *body; bool answered, pick; LookAnswer ans; } looks[64];
    i32        look_next;
    // A name typed when naming an app, looked for on the service: what to look for (main thread), and what it
    // found for which (the worker).
    char       find_q[128], found_q[128];
    struct { char name[128]; i32 year; } found[8];
    i32        found_count;
    // The service's keys for names its lookups and searches gave, newest at named_next - 1, so a game's art is
    // asked for by its key.
    struct { char letters[128], key[48]; } named[128];
    i32        named_next;
    // The icons searches gave, by key: a game picked from a search shows it without asking /v1/art.
    struct { char key[48], url[256]; } search_icons[32];
    i32        search_icon_next;
    // The service's public files (static_lookup), by number: to be fetched, and when one was last tried (seconds
    // of GetTickCount64, 0 = not this run).
    volatile u8 shard_want[4096];
    u32        shard_tried[4096];
};
static GameDbShared g_gamedb;

// The letters and digits of a name, lower case: how names are compared ("Overwatch(R) 2" is "overwatch2").
static i32 gdb_letters(const char *in, char *out, i32 cap)
{
    i32 n = 0;
    for (; *in && n < cap - 1; in++)
        if (isalnum((u8)*in)) out[n++] = (char)tolower((u8)*in);
    out[n] = 0;
    return n;
}

static Path gamedb_dir() { return cache_path(CACHE_LOOKUPS); }
static Path gamedb_art_dir() { return cache_path(CACHE_ART); }

// Makes gamedb's folders, again after the cache is cleared or moved. Workers only: a new folder can wait seconds on
// a virus scan.
static void gamedb_dirs_make()
{
    static volatile LONG made = -1;
    LONG gen = g_cache.gen;
    if (made == gen) return;
    Path d = gamedb_dir();
    SHCreateDirectoryExW(0, gamedb_art_dir().s, 0);
    SHCreateDirectoryExW(0, path_join(d, L"lookups").s, 0);
    SHCreateDirectoryExW(0, path_join(d, L"g").s, 0);
    InterlockedExchange(&made, gen);
}

// A game's picture, or with `ext` the file beside it (".url").
static Path gamedb_art_file(const char *id, GameArt kind, const wchar_t *ext = L"")
{
    wchar_t name[128];
    swprintf(name, COUNT(name), L"%hs-%s%s", id, kind == ART_ICON ? L"icon.png" : L"art.jpg", ext);
    return path_join(gamedb_art_dir(), name);
}

// Where the addresses of a game's pictures are kept.
static Path gamedb_art_json(const char *id)
{
    wchar_t name[128];
    swprintf(name, COUNT(name), L"%hs-art.json", id);
    return path_join(gamedb_art_dir(), name);
}

// A service key as a file name: "p:modrinth:abc" -> "p_modrinth_abc". Anything but letters, digits and - is _.
static void key_file_id(const char *key, char *out, i32 cap)
{
    i32 n = 0;
    for (; key[n] && n < cap - 1; n++) out[n] = isalnum((u8)key[n]) || key[n] == '-' ? key[n] : '_';
    out[n] = 0;
}

// ---------------------------------------------------------------------------------------------------------------
// Fetching: one GET over https, or a POST of `post` when it is given. The answer goes to a file (through a .part,
// so a half-fetched file is never read) or, with no file, into memory: *body, malloc'd and 0-terminated, which the
// caller frees. `headers` are sent with it ("" = none). Returns the status, 0 if there was no answer; the body is
// only kept for a 200, and with `etag` its ETag header too ("" for none).
// A host written "http://127.0.0.1:<port>" (or localhost) is a test service on this PC: plain http to that port.
// No other http address is asked.

// The port of a test service on this PC, from its host; 0 for any other host.
static u16 loopback_port(const wchar_t *host)
{
    const wchar_t *const loops[] = {L"http://127.0.0.1:", L"http://localhost:"};
    for (const wchar_t *l : loops) {
        size_t n = wcslen(l);
        if (wcsncmp(host, l, n)) continue;
        wchar_t *end = 0;
        long port = wcstol(host + n, &end, 10);
        return port > 0 && port < 65536 && end && !*end ? (u16)port : 0;
    }
    return 0;
}

// What http_get keeps of a 200: the body into `f` (at most 64 MB) or `mem` (at most 1 MB less a byte).
struct HttpGot {
    FILE   *f;
    i64     file_len;
    HttpMem mem;
};

static bool http_get_take(HttpRequest &q, const void *data, DWORD n)
{
    HttpGot &g = *(HttpGot *)q.ctx;
    if (q.status != 200) return true;
    if (!g.f) {
        HttpRequest m = q;
        m.ctx = &g.mem;
        return http_take_mem(m, data, n);
    }
    g.file_len += n;
    return g.file_len <= (64 << 20) && fwrite(data, 1, n, g.f) == n; // no picture or list is that big: not kept
}

static u32 http_get(const wchar_t *host, const wchar_t *path, const wchar_t *headers, const Path *file,
                    char **body = 0, i64 *body_len = 0, const char *post = 0, char *etag = 0, i32 etag_cap = 0)
{
    if (etag && etag_cap) etag[0] = 0;
    u16 port = loopback_port(host);
    if (!port && wcsstr(host, L"://")) return 0;
    Path part = {};
    HttpGot got = {};
    got.mem.max = (1 << 20) - 1; // no answer here is that big
    if (file) {
        part = *file;
        wcsncat(part.s, L".part", MAX_PATH - wcslen(part.s) - 1);
        if (!(got.f = _wfopen(part.s, L"wb"))) return 0;
    }
    HttpRequest q = {};
    q.host = port ? L"127.0.0.1" : host;
    q.port = port;
    q.plain = port != 0;
    q.method = post ? L"POST" : L"GET";
    q.path = path;
    q.headers = headers;
    if (post) q.body[0] = {post, 0, 0, (i64)strlen(post)};
    q.timeouts[0] = q.timeouts[1] = 10000, q.timeouts[2] = 20000, q.timeouts[3] = 30000;
    q.unzip = true;
    q.take = http_get_take;
    q.ctx = &got;
    q.stop = &g_gamedb.stop;
    q.etag = etag;
    q.etag_cap = etag && etag_cap ? etag_cap : 0;
    u32 answer = http_request(q);
    if (answer != 200 && q.etag_cap) etag[0] = 0;
    if (answer && answer != 200 && answer != 404) // "there's no such thing" is an answer: the caller says what it means
        log_line("gamedb: %ls%ls answered %u", host, path, answer);
    if (!answer) log_line("gamedb: %ls%ls: no answer (error %d)", host, path, (int)q.error);
    bool ok = answer == 200;
    if (got.f) fclose(got.f);
    if (file) {
        if (ok) ok = replace_file(part.s, file->s);
        else DeleteFileW(part.s);
    }
    if (body && ok) {
        if (!got.mem.p) got.mem.p = (char *)calloc(1, 1);
        *body = got.mem.p;
        if (body_len) *body_len = got.mem.len;
        got.mem.p = 0;
    }
    free(got.mem.p);
    return answer == 200 && !ok ? 0 : answer;
}

static bool http_get_file(const wchar_t *host, const wchar_t *path, const Path &out)
{
    return http_get(host, path, L"", &out) == 200;
}

// ---------------------------------------------------------------------------------------------------------------
// The fetched list is JSON: an array of games. A small reader, enough for it.

struct Json {
    const char *p, *end;
};
static void j_ws(Json *j) { while (j->p < j->end && (u8)*j->p <= ' ') j->p++; }
static bool j_eat(Json *j, char c)
{
    j_ws(j);
    if (j->p < j->end && *j->p == c) { j->p++; return true; }
    return false;
}

// A string into out (cut at cap), its escapes undone. False if there isn't one here.
static bool j_string(Json *j, char *out, i32 cap)
{
    j_ws(j);
    if (j->p >= j->end || *j->p != '"') return false;
    i32 n = 0;
    auto put = [&](char c) { if (out && n < cap - 1) out[n++] = c; };
    for (j->p++; j->p < j->end && *j->p != '"'; j->p++) {
        if (*j->p != '\\' || j->p + 1 >= j->end) { put(*j->p); continue; }
        char c = *++j->p;
        if (c == 'u' && j->p + 4 < j->end) {
            char hex[5] = {j->p[1], j->p[2], j->p[3], j->p[4], 0};
            u32 u = strtoul(hex, 0, 16);
            j->p += 4;
            if (u < 0x80) put((char)u);
            else if (u < 0x800) { put((char)(0xC0 | (u >> 6))); put((char)(0x80 | (u & 63))); }
            else { put((char)(0xE0 | (u >> 12))); put((char)(0x80 | ((u >> 6) & 63))); put((char)(0x80 | (u & 63))); }
        } else {
            put(c == 'n' || c == 't' || c == 'r' ? ' ' : c);
        }
    }
    if (out && cap > 0) out[n] = 0;
    if (j->p < j->end) j->p++;
    return true;
}

// Past one value. Where it can't go on (a closing bracket with no value before it, as in [}, or more than J_DEEP
// levels of brackets) the reading is over: it goes to the end, so no loop around it stays where it is.
enum { J_DEEP = 64 };
static void j_skip(Json *j, i32 depth = 0)
{
    j_ws(j);
    if (j->p >= j->end) return;
    if (*j->p == '"') { j_string(j, 0, 0); return; }
    if (*j->p == '}' || *j->p == ']' || depth >= J_DEEP) { j->p = j->end; return; }
    if (*j->p == '{' || *j->p == '[') {
        char open = *j->p, close = open == '{' ? '}' : ']';
        j->p++;
        while (j->p < j->end && !j_eat(j, close)) {
            if (open == '{') { j_string(j, 0, 0); j_eat(j, ':'); }
            j_skip(j, depth + 1);
            j_eat(j, ',');
        }
        return;
    }
    while (j->p < j->end && *j->p != ',' && *j->p != '}' && *j->p != ']') j->p++; // a number, true, false, null
}

// After a key in the object at j->p. False if there's none.
static bool j_key(Json *j, const char *k, size_t kl)
{
    if (!j_eat(j, '{')) return false;
    while (!j_eat(j, '}') && j->p < j->end) {
        char name[128];
        if (!j_string(j, name, sizeof name)) return false;
        j_eat(j, ':');
        if (strlen(name) == kl && !strncmp(name, k, kl)) { j_ws(j); return true; }
        j_skip(j);
        j_eat(j, ',');
    }
    return false;
}

// To the value at a path of keys and array indexes ("modpack.project_id", "files[0].url", "[0].link"). False if
// there is none.
static bool j_find(Json *j, const char *path)
{
    for (const char *p = path; *p;) {
        if (*p == '.') { p++; continue; }
        if (*p == '[') {
            i32 n = atoi(p + 1);
            const char *close = strchr(p, ']');
            if (!close || !j_eat(j, '[')) return false;
            for (i32 i = 0; i < n; i++) {
                j_skip(j);
                if (!j_eat(j, ',')) return false;
            }
            j_ws(j);
            p = close + 1;
            continue;
        }
        size_t kl = strcspn(p, ".[");
        if (!j_key(j, p, kl)) return false;
        p += kl;
    }
    j_ws(j);
    return true;
}

// A string or a number at a path (see j_find), as text. False if there is none, or it is null, an object or an
// array.
static bool json_path(const char *text, i64 len, const char *path, char *out, i32 cap)
{
    Json j = {text, text + len};
    out[0] = 0;
    if (!j_find(&j, path) || j.p >= j.end) return false;
    if (*j.p == '"') return j_string(&j, out, cap) && out[0];
    if (*j.p == '{' || *j.p == '[') return false;
    i32 n = 0;
    while (j.p < j.end && *j.p != ',' && *j.p != '}' && *j.p != ']' && (u8)*j.p > ' ' && n < cap - 1) out[n++] = *j.p++;
    out[n] = 0;
    return n > 0 && strcmp(out, "null");
}

// Nothing in a field may be one of the file's own separators.
static void gdb_clean(char *s)
{
    for (; *s; s++)
        if (*s == '\t' || *s == '|' || *s == '\x1f' || *s == '\n' || *s == '\r') *s = ' ';
}

// detectable.json -> games.tsv. Returns how many games were written.
static i32 gamedb_convert(const Path &json, const Path &tsv)
{
    i64 size = 0;
    char *text = read_file(json.s, &size);
    if (!text) return 0;
    Path part = tsv;
    wcsncat(part.s, L".part", MAX_PATH - wcslen(part.s) - 1);
    FILE *out = _wfopen(part.s, L"wb");
    i32 count = 0;
    Json j = {text, text + size};
    if (out && j_eat(&j, '[')) {
        static thread_local char aliases[2048], exes[4096];
        while (j_eat(&j, '{')) {
            char id[24] = "", name[128] = "", icon[40] = "", cover[40] = "", steam[16] = "", key[40];
            aliases[0] = exes[0] = 0;
            while (!j_eat(&j, '}') && j.p < j.end) {
                if (!j_string(&j, key, sizeof key)) break;
                j_eat(&j, ':');
                if (!strcmp(key, "id")) j_string(&j, id, sizeof id) || (j_skip(&j), 0);
                else if (!strcmp(key, "name")) j_string(&j, name, sizeof name) || (j_skip(&j), 0);
                else if (!strcmp(key, "icon_hash")) j_string(&j, icon, sizeof icon) || (j_skip(&j), 0);
                else if (!strcmp(key, "cover_image_hash")) j_string(&j, cover, sizeof cover) || (j_skip(&j), 0);
                else if (!strcmp(key, "aliases") && j_eat(&j, '[')) {
                    while (!j_eat(&j, ']') && j.p < j.end) {
                        char a[128];
                        if (!j_string(&j, a, sizeof a)) { j_skip(&j); j_eat(&j, ','); continue; }
                        gdb_clean(a);
                        size_t n = strlen(aliases);
                        if (a[0] && n + strlen(a) + 2 < sizeof aliases) snprintf(aliases + n, sizeof aliases - n, "%s%s", n ? "|" : "", a);
                        j_eat(&j, ',');
                    }
                } else if (!strcmp(key, "executables") && j_eat(&j, '[')) {
                    while (j_eat(&j, '{')) {
                        char exe[160] = "", os[16] = "", args[160] = "", k[24];
                        bool launcher = false;
                        while (!j_eat(&j, '}') && j.p < j.end) {
                            if (!j_string(&j, k, sizeof k)) break;
                            j_eat(&j, ':');
                            if (!strcmp(k, "name")) j_string(&j, exe, sizeof exe) || (j_skip(&j), 0);
                            else if (!strcmp(k, "os")) j_string(&j, os, sizeof os) || (j_skip(&j), 0);
                            else if (!strcmp(k, "arguments")) j_string(&j, args, sizeof args) || (j_skip(&j), 0);
                            else if (!strcmp(k, "is_launcher")) { j_ws(&j); launcher = j.p < j.end && *j.p == 't'; j_skip(&j); }
                            else j_skip(&j);
                            j_eat(&j, ',');
                        }
                        j_eat(&j, ',');
                        if (strcmp(os, "win32") || !exe[0]) continue;
                        gdb_clean(exe);
                        gdb_clean(args);
                        for (char *c = exe; *c; c++) *c = *c == '\\' ? '/' : (char)tolower((u8)*c);
                        size_t n = strlen(exes);
                        if (n + strlen(exe) + strlen(args) + 4 < sizeof exes)
                            snprintf(exes + n, sizeof exes - n, "%s%s%s%s%s", n ? "|" : "", launcher ? "!" : "", exe, args[0] ? "\x1f" : "", args);
                    }
                    j_eat(&j, ']');
                } else if (!strcmp(key, "third_party_skus") && j_eat(&j, '[')) {
                    while (j_eat(&j, '{')) {
                        char dist[24] = "", sid[32] = "", k[24];
                        while (!j_eat(&j, '}') && j.p < j.end) {
                            if (!j_string(&j, k, sizeof k)) break;
                            j_eat(&j, ':');
                            if (!strcmp(k, "distributor")) j_string(&j, dist, sizeof dist) || (j_skip(&j), 0);
                            else if (!strcmp(k, "id")) j_string(&j, sid, sizeof sid) || (j_skip(&j), 0);
                            else j_skip(&j);
                            j_eat(&j, ',');
                        }
                        j_eat(&j, ',');
                        if (!strcmp(dist, "steam") && !steam[0] && atoi(sid) > 0) snprintf(steam, sizeof steam, "%d", atoi(sid));
                    }
                    j_eat(&j, ']');
                } else {
                    j_skip(&j);
                }
                j_eat(&j, ',');
            }
            j_eat(&j, ',');
            gdb_clean(name);
            if (!id[0] || !name[0]) continue;
            fprintf(out, "%s\t%s\t%s\t%s\t%s\t%s\t%s\n", id, name, icon, cover, steam[0] ? steam : "0", aliases, exes);
            count++;
        }
    }
    free(text);
    bool ok = out && !ferror(out);
    if (out) fclose(out);
    if (ok && count > 1000) replace_file(part.s, tsv.s); // fewer isn't the list
    else DeleteFileW(part.s);
    return ok ? count : 0;
}

// ---------------------------------------------------------------------------------------------------------------
// The index

static int gdb_key_cmp(const void *a, const void *b)
{
    u64 x = ((const GameKey *)a)->hash, y = ((const GameKey *)b)->hash;
    return x < y ? -1 : x > y ? 1 : 0;
}

// The file name of an exe entry ("!win64/cs2.exe\x1f-args" -> "cs2.exe"), and its length.
static const char *gdb_exe_file(const char *e, i32 len, i32 *file_len)
{
    while (len && (*e == '!' || *e == '>')) { e++; len--; }
    i32 n = 0;
    while (n < len && e[n] != '\x1f') n++;
    i32 start = n;
    while (start > 0 && e[start - 1] != '/') start--;
    *file_len = n - start;
    return e + start;
}

// An exe name or path as the list is matched on: lower case, with spaces, '-' and '_' left out, so "Endless Sky.exe"
// is "endless sky/endlesssky.exe"'s file. Returns the length written to out.
static i32 gdb_squeeze(const char *s, i32 len, char *out, i32 cap)
{
    i32 n = 0;
    for (i32 i = 0; i < len && s[i] && n < cap - 1; i++) {
        char c = s[i] == '\\' ? '/' : (char)tolower((u8)s[i]);
        if (c != ' ' && c != '-' && c != '_') out[n++] = c;
    }
    out[n] = 0;
    return n;
}

static GameIndex *gamedb_load(const Path &tsv)
{
    i64 size = 0;
    char *text = read_file(tsv.s, &size);
    if (!text) return 0;
    i32 lines = 0;
    for (i64 i = 0; i < size; i++) lines += text[i] == '\n';
    GameIndex *ix = (GameIndex *)calloc(1, sizeof *ix);
    ix->text = text;
    ix->rows = (GameRow *)calloc(lines + 1, sizeof ix->rows[0]);
    i32 exe_cap = 0, name_cap = 0;
    char *next = 0;
    for (char *line = strtok_s(text, "\n", &next); line; line = strtok_s(0, "\n", &next)) {
        char *f[7];
        i32 n = 0;
        f[n++] = line;
        for (char *c = line; *c && n < 7; c++)
            if (*c == '\t') { *c = 0; f[n++] = c + 1; }
        if (n != 7) continue;
        GameRow *r = &ix->rows[ix->row_count++];
        r->id = f[0]; r->name = f[1]; r->icon = f[2]; r->cover = f[3]; r->steam = (u32)atoi(f[4]); r->aliases = f[5]; r->exes = f[6];
        name_cap += 1;
        for (const char *c = r->aliases; *c; c++) name_cap += *c == '|';
        if (r->aliases[0]) name_cap++;
        for (const char *c = r->exes; *c; c++) exe_cap += *c == '|';
        if (r->exes[0]) exe_cap++;
    }
    ix->exes = (GameKey *)calloc(exe_cap + 1, sizeof ix->exes[0]);
    ix->names = (GameKey *)calloc(name_cap + 1, sizeof ix->names[0]);
    for (i32 i = 0; i < ix->row_count; i++) {
        const GameRow &r = ix->rows[i];
        char letters[128];
        i32 n = gdb_letters(r.name, letters, sizeof letters);
        if (n) ix->names[ix->name_count++] = {fnv64(letters, n), i};
        for (const char *a = r.aliases; *a;) {
            const char *e = strchr(a, '|');
            char one[128];
            snprintf(one, sizeof one, "%.*s", (int)(e ? e - a : strlen(a)), a);
            n = gdb_letters(one, letters, sizeof letters);
            if (n) ix->names[ix->name_count++] = {fnv64(letters, n), i};
            a = e ? e + 1 : a + strlen(a);
        }
        for (const char *x = r.exes; *x;) {
            const char *e = strchr(x, '|');
            i32 len = (i32)(e ? e - x : strlen(x)), fl = 0;
            const char *file = gdb_exe_file(x, len, &fl);
            char key[96];
            fl = gdb_squeeze(file, fl, key, sizeof key);
            if (fl) ix->exes[ix->exe_count++] = {fnv64(key, fl), i};
            x = e ? e + 1 : x + len;
        }
    }
    qsort(ix->exes, ix->exe_count, sizeof ix->exes[0], gdb_key_cmp);
    qsort(ix->names, ix->name_count, sizeof ix->names[0], gdb_key_cmp);
    return ix;
}

static void gamedb_free(GameIndex *ix)
{
    if (!ix) return;
    free(ix->text);
    free(ix->rows);
    free(ix->exes);
    free(ix->names);
    free(ix);
}

static void gdb_fill(const GameRow &r, GameInfo *out)
{
    *out = {};
    str_set(out->id, r.id);
    snprintf(out->key, sizeof out->key, "d%s", r.id);
    str_set(out->name, r.name);
    str_set(out->icon, r.icon);
    str_set(out->cover, r.cover);
    out->steam = r.steam;
}

// The first key with this hash, or -1.
static i32 gdb_find(const GameKey *keys, i32 count, u64 hash)
{
    i32 lo = 0, hi = count;
    while (lo < hi) {
        i32 mid = (lo + hi) / 2;
        if (keys[mid].hash < hash) lo = mid + 1;
        else hi = mid;
    }
    return lo < count && keys[lo].hash == hash ? lo : -1;
}

// A game by its name or one of its other names, letters only. Any thread.
static bool gamedb_by_name(const char *name, GameInfo *out)
{
    char letters[128];
    i32 n = gdb_letters(name, letters, sizeof letters);
    bool found = false;
    AcquireSRWLockShared(&g_gamedb.lock);
    const GameIndex *ix = g_gamedb.index;
    i32 k = ix && n ? gdb_find(ix->names, ix->name_count, fnv64(letters, n)) : -1;
    // The same letters can name a few entries (a game and its test server); the one named exactly so wins
    for (; k >= 0 && k < ix->name_count && ix->names[k].hash == fnv64(letters, n); k++) {
        const GameRow &r = ix->rows[ix->names[k].row];
        char own[128];
        gdb_letters(r.name, own, sizeof own);
        bool exact = !strcmp(own, letters);
        if (found && !exact) continue;
        gdb_fill(r, out);
        found = true;
        if (exact) break;
    }
    ReleaseSRWLockShared(&g_gamedb.lock);
    return found;
}

// How well a game's name answers a search, from its letters: 0 the same, 1 starts with it, 2 a word starts with it,
// 3 holds it, -1 not at all. `name` is the name as written, for its word starts.
static i32 gamedb_match_rank(const char *name, const char *own, const char *want, i32 wl)
{
    if (!strcmp(own, want)) return 0;
    if (!strncmp(own, want, wl)) return 1;
    for (const char *p = name; *p; p++) {
        if (isalnum((u8)*p) && (p == name || !isalnum((u8)p[-1]))) {
            char word[128];
            gdb_letters(p, word, sizeof word);
            if (!strncmp(word, want, wl)) return 2;
        }
    }
    return strstr(own, want) ? 3 : -1;
}

// Games in the list whose name answers a search, best first: by how well it matches, then the ones on Steam (the
// list's better-known games), then the shortest name. Fast enough to run on every key. Main thread.
static i32 gamedb_find_local(const char *q, char (*names)[128], i32 max)
{
    char want[128];
    i32 wl = gdb_letters(q, want, sizeof want);
    if (wl < 1 || max <= 0) return 0;
    struct Hit { i32 row, rank, len; bool steam; } hits[16];
    i32 n = 0, cap = max < (i32)COUNT(hits) ? max : (i32)COUNT(hits);
    auto better = [](const Hit &a, const Hit &b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        if (a.steam != b.steam) return a.steam;
        return a.len < b.len;
    };
    AcquireSRWLockShared(&g_gamedb.lock);
    const GameIndex *ix = g_gamedb.index;
    for (i32 i = 0; ix && i < ix->row_count; i++) {
        const GameRow &r = ix->rows[i];
        char own[128];
        i32 ol = gdb_letters(r.name, own, sizeof own);
        if (ol < wl) continue;
        i32 rank = gamedb_match_rank(r.name, own, want, wl);
        if (rank < 0) continue;
        Hit h = {i, rank, ol, r.steam != 0};
        if (n == cap && !better(h, hits[n - 1])) continue;
        i32 at = n < cap ? n++ : n - 1;
        while (at > 0 && better(h, hits[at - 1])) {
            hits[at] = hits[at - 1];
            at--;
        }
        hits[at] = h;
    }
    for (i32 i = 0; i < n; i++) snprintf(names[i], 128, "%s", ix->rows[hits[i].row].name);
    ReleaseSRWLockShared(&g_gamedb.lock);
    return n;
}

// The game an exe is. `path` is where it runs from (UTF-8, either slash; "" = not known), `cmdline` and `title`
// its command line and window title when the caller has them ("" otherwise). An entry that names folders wants the
// path, when there is one, to end with them; one that names a command line wants it there. With several that fit, the most exact wins.
// A copy unpacked somewhere else (an itch or DRM-free game in its own folder) still is the entry whose folders
// don't fit, when no other entry in the list has an exe of that file name: a name many share (game.exe) isn't one.
// Names are matched squeezed (gdb_squeeze); one that fits only squeezed is the game when no other entry's squeezes
// to the same name.
// The choosing, for Discord's list here (gamedb_by_exe): start with what is known of the running exe, add each way a game's exe is written (`ent`, "folders/file" as the list spells
// it, the argument it needs, whether it is a launcher's and whether it must be told apart by its arguments, and the
// game: `row` and its name), then pick. pick gives the row, or -1, and with *shared that only the command line and
// the title could tell: ask again with them.
struct ExePick {
    char file[96], where[MAX_PATH * 2], title_letters[256], cmd_letters[2048];
    const char *exe, *cmd;
    i32 fl, wl, cl;
    i32 best, best_row, guess_row, file_row, moved_row;
    bool best_launcher, wants_more, file_many, moved_launcher, best_loose;

    void start(const char *exe_, const char *path, const char *cmdline, const char *title)
    {
        static thread_local char low[32768]; // a modded Minecraft's command line is long: every library is on it
        exe = exe_;
        fl = gdb_squeeze(exe, (i32)strlen(exe), file, sizeof file);
        wl = gdb_squeeze(path, (i32)strlen(path), where, sizeof where);
        for (cl = 0; cmdline[cl] && cl < (i32)sizeof low - 1; cl++) low[cl] = (char)tolower((u8)cmdline[cl]);
        low[cl] = 0;
        cmd = low;
        char seen[512];
        snprintf(seen, sizeof seen, "%s", title);
        gdb_letters(seen, title_letters, sizeof title_letters);
        gdb_letters(cmd, cmd_letters, sizeof cmd_letters);
        best = 0;
        best_row = guess_row = file_row = moved_row = -1;
        best_launcher = wants_more = file_many = moved_launcher = best_loose = false;
    }

    void add(const char *ent, i32 len, const char *want_args, bool launcher, bool strict, i32 row, const char *game)
    {
        char raw[200], name[200], args[200];
        snprintf(raw, sizeof raw, "%.*s", len, ent);
        gdb_squeeze(raw, len, name, sizeof name);
        snprintf(args, sizeof args, "%s", want_args);
        for (char *c = args; *c; c++) *c = (char)tolower((u8)*c);
        // The file name must be this exe's; folders named with it must be where it runs from
        const char *slash = strrchr(name, '/');
        if (strcmp(slash ? slash + 1 : name, file)) return;
        if (file_row < 0) file_row = row;
        else if (file_row != row) file_many = true;
        const char *raw_slash = strrchr(raw, '/');
        bool loose = _stricmp(raw_slash ? raw_slash + 1 : raw, exe) != 0; // fits only squeezed
        i32 score = loose ? 1 : 2;
        if (slash && wl) { // where it runs from isn't always known; then the file name has to do
            size_t n = strlen(name);
            if ((size_t)wl < n + 1 || strcmp(where + wl - n, name) || where[wl - n - 1] != '/') {
                if (!args[0] && !strict && moved_row < 0) moved_row = row, moved_launcher = launcher;
                return;
            }
            score += 2;
            for (const char *c = name; *c; c++) score += *c == '/';
        }
        if (args[0] || strict) {
            if (args[0] && cl && strstr(cmd, args)) {
                score += 10;
            } else {
                // Maybe not this one. If the window or the command line names the game, it is a fair guess
                wants_more = true;
                char letters[128];
                i32 n = gdb_letters(game, letters, sizeof letters);
                if (n >= 5 && guess_row < 0 && (strstr(title_letters, letters) || strstr(cmd_letters, letters)))
                    guess_row = row;
                if (!slash || !wl) return;
            }
        }
        if (score > best) { best = score; best_row = row; best_launcher = launcher; best_loose = loose; }
    }

    i32 pick(bool *launcher, bool *shared)
    {
        // An exe whose file name several games have (javaw.exe) isn't told by that name alone: only by where it
        // runs from or its command line
        if (best_row >= 0 && file_many && (best_loose || best < 3)) best_row = -1;
        if (best_row < 0 && guess_row >= 0) best_row = guess_row;
        if (best_row < 0 && moved_row >= 0 && !file_many) best_row = moved_row, best_launcher = moved_launcher;
        if (launcher) *launcher = best_row >= 0 && best_launcher;
        if (shared) *shared = best_row < 0 && wants_more;
        return best_row;
    }
};

// *shared is set when the exe is one that several programs share and what was given couldn't tell which it is:
// ask again with the command line and the title.
static bool gamedb_by_exe(const char *exe, const char *path, const char *cmdline, const char *title, GameInfo *out,
                          bool *shared = 0)
{
    ExePick ep;
    ep.start(exe, path, cmdline, title);
    u64 hash = fnv64(ep.file, ep.fl);
    AcquireSRWLockShared(&g_gamedb.lock);
    const GameIndex *ix = g_gamedb.index;
    i32 k = ix && ep.fl ? gdb_find(ix->exes, ix->exe_count, hash) : -1;
    for (; k >= 0 && k < ix->exe_count && ix->exes[k].hash == hash; k++) {
        const GameRow &r = ix->rows[ix->exes[k].row];
        for (const char *x = r.exes; *x;) {
            const char *e = strchr(x, '|');
            i32 len = (i32)(e ? e - x : strlen(x));
            const char *ent = x;
            x = e ? e + 1 : x + len;
            bool launcher = false, strict = false;
            while (len && (*ent == '!' || *ent == '>')) { launcher |= *ent == '!'; strict |= *ent == '>'; ent++; len--; }
            i32 nl = 0;
            while (nl < len && ent[nl] != '\x1f') nl++;
            char args[200] = "";
            if (nl < len) snprintf(args, sizeof args, "%.*s", len - nl - 1, ent + nl + 1);
            ep.add(ent, nl, args, launcher, strict, ix->exes[k].row, r.name);
        }
    }
    bool launcher = false;
    i32 row = ep.pick(&launcher, shared);
    if (row >= 0) {
        gdb_fill(ix->rows[row], out);
        out->launcher = launcher;
    }
    ReleaseSRWLockShared(&g_gamedb.lock);
    return row >= 0;
}

// ---------------------------------------------------------------------------------------------------------------
// A running copy of an exe, for the exes several games share: its command line, the title of its window, and when
// asked for, where it runs from (UTF-8) and the file name of the program that started it ("" when it has ended).

// The command line of process `p` (opened with PROCESS_QUERY_LIMITED_INFORMATION), "" when it can't be read.
// ProcessCommandLineInformation (60) gives it as a UNICODE_STRING, without reading the process's memory.
static void process_cmdline(HANDLE p, char *cmdline, i32 cap)
{
    cmdline[0] = 0;
    typedef LONG(WINAPI * QueryFn)(HANDLE, ULONG, void *, ULONG, ULONG *);
    static QueryFn query = (QueryFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess");
    if (!p || !query) return;
    static thread_local u8 buf[65552]; // the most a UNICODE_STRING holds, and itself
    ULONG got = 0;
    if (query(p, 60, buf, sizeof buf, &got) < 0) return;
    struct { USHORT len, max; wchar_t *text; } *us = (decltype(us))buf;
    if (!us->text || !us->len) return;
    static thread_local wchar_t wide[32768];
    i32 n = us->len / 2 < COUNT(wide) - 1 ? us->len / 2 : COUNT(wide) - 1;
    memcpy(wide, us->text, n * sizeof(wchar_t));
    wide[n] = 0;
    wide_to_utf8(wide, cmdline, cap);
}

// Whether a java's command line starts a Minecraft client: its main class, a loader's or a launcher's wrapper around
// it, or the brand flag launchers set for the game.
static bool mc_client_cmdline(const char *cmd)
{
    static const char *const client[] = {
        "net.minecraft.client.main.Main", "cpw.mods.bootstraplauncher.BootstrapLauncher", "cpw.mods.modlauncher.Launcher",
        "net.fabricmc.loader.impl.launch.knot.KnotClient", "org.quiltmc.loader.impl.launch.knot.KnotClient",
        "net.minecraft.launchwrapper.Launch", "org.prismlauncher.EntryPoint", "org.multimc.EntryPoint",
        "-Dminecraft.launcher.brand=",
    };
    for (const char *c : client)
        if (strstr(cmd, c)) return true;
    return false;
}

// Of several running copies of one exe, which is the game: a Minecraft client (mc_client_cmdline) before one that
// isn't, then one with a window of its own. A modpack's helper (ATM10's crash assistant) and a launcher written in
// Java (ATLauncher) run as javaw.exe too. Ties go to the first; -1 if n is 0.
struct ProcessSeen { bool client, window; };
static i32 process_pick(const ProcessSeen *seen, i32 n)
{
    i32 best = -1, best_score = -1;
    for (i32 i = 0; i < n; i++) {
        i32 score = (seen[i].client ? 2 : 0) + (seen[i].window ? 1 : 0);
        if (score > best_score) best = i, best_score = score;
    }
    return best;
}

// The running copy of `exe` that is the game (process_pick) and the program that started it. 0 if none runs.
static DWORD process_find(const char *exe, DWORD *parent_pid = 0)
{
    wchar_t want[MAX_PATH];
    utf8_to_wide(exe, want, MAX_PATH);
    enum { MAX = 16 };
    DWORD pids[MAX], ppids[MAX];
    i32 n = 0;
    process_each([&](const ProcEntry &pe) {
        if (!_wcsicmp(pe.exe, want)) pids[n] = pe.pid, ppids[n++] = pe.parent;
        return n < MAX;
    });
    i32 at = n ? 0 : -1;
    if (n > 1) {
        struct Owners { DWORD *pids; i32 n; bool window[MAX]; } own = {pids, n, {}};
        EnumWindows([](HWND w, LPARAM lp) -> BOOL {
            Owners *o = (Owners *)lp;
            DWORD owner = 0;
            GetWindowThreadProcessId(w, &owner);
            if (!IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
            for (i32 i = 0; i < o->n; i++)
                if (o->pids[i] == owner) o->window[i] = true;
            return TRUE;
        }, (LPARAM)&own);
        ProcessSeen seen[MAX];
        for (i32 i = 0; i < n; i++) {
            static thread_local char cmd[32768];
            HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pids[i]);
            process_cmdline(p, cmd, sizeof cmd);
            if (p) CloseHandle(p);
            seen[i] = {mc_client_cmdline(cmd), own.window[i]};
        }
        at = process_pick(seen, n);
    }
    if (at < 0) return 0;
    if (parent_pid) *parent_pid = ppids[at];
    return pids[at];
}

// The longest title of process pid's own visible windows (UTF-8), "" if it has none.
static void process_title(DWORD pid, char *title, i32 cap)
{
    struct Find { DWORD pid; wchar_t title[256]; } find = {pid, L""};
    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        Find *f = (Find *)lp;
        DWORD owner = 0;
        GetWindowThreadProcessId(w, &owner);
        if (owner != f->pid || !IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
        wchar_t t[256];
        if (GetWindowTextW(w, t, COUNT(t)) > (int)wcslen(f->title)) wcscpy(f->title, t);
        return TRUE;
    }, (LPARAM)&find);
    wide_to_utf8(find.title, title, cap);
}

static bool process_facts(const char *exe, char *cmdline, i32 cmd_cap, char *title, i32 title_cap, char *image = 0,
                          i32 image_cap = 0, char *parent = 0, i32 parent_cap = 0)
{
    cmdline[0] = title[0] = 0;
    if (image) image[0] = 0;
    if (parent) parent[0] = 0;
    DWORD ppid = 0, pid = process_find(exe, &ppid);
    if (!pid) return false;
    process_title(pid, title, title_cap);
    if (parent && ppid)
        process_each([&](const ProcEntry &pe) {
            if (pe.pid != ppid) return true;
            wide_to_utf8(pe.exe, parent, parent_cap);
            return false;
        });

    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (p && image) {
        wchar_t full[MAX_PATH * 2];
        DWORD n = COUNT(full);
        if (QueryFullProcessImageNameW(p, 0, full, &n)) wide_to_utf8(full, image, image_cap);
    }
    process_cmdline(p, cmdline, cmd_cap);
    if (p) CloseHandle(p);
    return true;
}

static bool mc_game_dir(const char *cmd, const char *found, char *out, i32 cap); // mcpack.cpp
static bool mc_pack_icon(const char *cmd, const char *found, Path *out); // mcpack.cpp
static void gamedb_pack_seen(const char *name, const char *cmd, const char *found);
static bool mc_running_dir(u64 started, char *out, i32 cap);                     // mcpack.cpp

// The game folder of process `pid`, a java whose command line `cmd` starts Minecraft but names no folder (Sodium on
// Windows replaces the command line the process shows), from the launchers' files by when it started
// (mc_running_dir). "" when the command line names one, or none is found.
static void process_mc_dir(DWORD pid, const char *cmd, char *out, i32 cap)
{
    out[0] = 0;
    char dir[MAX_PATH * 2];
    if (!pid || !mc_client_cmdline(cmd) || mc_game_dir(cmd, "", dir, sizeof dir)) return;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return;
    FILETIME made, ended, kernel, user;
    bool ok = GetProcessTimes(p, &made, &ended, &kernel, &user) != FALSE;
    CloseHandle(p);
    if (ok) mc_running_dir((u64)made.dwHighDateTime << 32 | made.dwLowDateTime, out, cap);
}

// A running program's facts (process_facts, and process_mc_dir for a java) for gamedb_name_app on the main thread.
// Reading them takes process snapshots, a walk of every window and a look through the launchers' folders, which a
// busy PC can stall for seconds, so they are read on their own thread and kept PROC_FACTS_MS. Once a read lands,
// GAMEDB_RESOLVED names the apps again.
static const u64 PROC_FACTS_MS = 10000;
struct ProcFacts {
    char  exe[64];
    u64   tick; // when read, 0 = not since it was asked for or dropped
    u32   gen;  // bumped by proc_facts_drop: a read started before it doesn't land
    bool  asked;
    bool  running;
    DWORD pid;
    char  cmd[32768], title[256], image[MAX_PATH * 2], parent[MAX_PATH], found[MAX_PATH * 2];
};
static struct {
    SRWLOCK            lock;
    CONDITION_VARIABLE wake;
    HANDLE             thread;
    ProcFacts          slots[8];
} g_pf;

static DWORD WINAPI proc_facts_thread(void *)
{
    static ProcFacts got;
    for (;;) {
        AcquireSRWLockExclusive(&g_pf.lock);
        i32 at = -1;
        for (;;) {
            for (i32 i = 0; i < COUNT(g_pf.slots) && at < 0; i++)
                if (g_pf.slots[i].asked) at = i;
            if (at >= 0) break;
            SleepConditionVariableSRW(&g_pf.wake, &g_pf.lock, INFINITE, 0);
        }
        got = {};
        str_set(got.exe, g_pf.slots[at].exe);
        got.gen = g_pf.slots[at].gen;
        g_pf.slots[at].asked = false;
        ReleaseSRWLockExclusive(&g_pf.lock);
        got.running = process_facts(got.exe, got.cmd, sizeof got.cmd, got.title, sizeof got.title, got.image,
                                    sizeof got.image, got.parent, sizeof got.parent);
        if (got.running) {
            got.pid = process_find(got.exe);
            if (is_java_exe(got.exe)) process_mc_dir(got.pid, got.cmd, got.found, sizeof got.found);
        }
        got.tick = GetTickCount64();
        bool landed = false;
        AcquireSRWLockExclusive(&g_pf.lock);
        ProcFacts &slot = g_pf.slots[at];
        if (!strcmp(slot.exe, got.exe) && slot.gen == got.gen) {
            got.asked = slot.asked;
            slot = got;
            landed = true;
        }
        ReleaseSRWLockExclusive(&g_pf.lock);
        if (landed) {
            Event e = {};
            e.kind = EV_GAMEDB;
            e.a = GAMEDB_RESOLVED;
            event_post(e);
        }
    }
}

// exe's facts as last read, into *out: 1 running, 0 not running, -1 not read lately (asked for now). Main thread.
static i32 proc_facts(const char *exe, ProcFacts *out)
{
    if (!g_pf.thread) {
        InitializeSRWLock(&g_pf.lock);
        InitializeConditionVariable(&g_pf.wake);
        g_pf.thread = thread_start(proc_facts_thread, 0);
        if (!g_pf.thread) return -1;
    }
    u64 now = GetTickCount64();
    i32 r = -1;
    AcquireSRWLockExclusive(&g_pf.lock);
    ProcFacts *slot = 0, *spare = 0;
    for (ProcFacts &f : g_pf.slots) {
        if (!strcmp(f.exe, exe)) slot = &f;
        else if (!f.asked && (!spare || f.tick < spare->tick)) spare = &f;
    }
    if (!slot && spare) {
        u32 gen = spare->gen + 1;
        *spare = {};
        str_set(spare->exe, exe);
        spare->gen = gen;
        slot = spare;
    }
    if (slot && slot->tick && now - slot->tick < PROC_FACTS_MS) {
        *out = *slot;
        r = out->running ? 1 : 0;
    } else if (slot && !slot->asked) {
        slot->asked = true;
        WakeConditionVariable(&g_pf.wake);
    }
    ReleaseSRWLockExclusive(&g_pf.lock);
    return r;
}

// exe runs in a new process: what was read about the last one is gone. Main thread.
static void proc_facts_drop(const char *exe)
{
    if (!g_pf.thread) return;
    AcquireSRWLockExclusive(&g_pf.lock);
    for (ProcFacts &f : g_pf.slots)
        if (!strcmp(f.exe, exe)) {
            f.tick = 0;
            f.gen++;
        }
    ReleaseSRWLockExclusive(&g_pf.lock);
}

// Games other than Minecraft that run as java.exe or javaw.exe. Which one a running java is goes by where it runs
// from (the Java each ships in its own folder: java_vm/ from Steam, runtime/ from a game's own installer), then by
// the program that started it, then by its command line; each test is tried on every game before the next. Lists
// are |-separated, lower case, with / for \. A java that is one of these is never taken for Minecraft.
struct JavaGame {
    const char *name;
    u32 steam;
    const char *folders, *parents, *args;
};
static const JavaGame g_java_games[] = {
    {"Starsector", 0, "/starsector/", "starsector.exe", "com.fs.starfarer."},
    {"Slay the Spire", 646570, "/slaythespire/jre/", "", "mts-launcher.jar|modthespire"}, // played with mods
    {"Spiral Knights", 99900, "/spiral knights/java_vm/|/spiral knights/runtime/", "spiral knights.exe", "com.threerings.projectx."},
    {"Puzzle Pirates", 99910, "/puzzle pirates/java_vm/|/puzzle pirates/runtime/", "puzzle pirates.exe", "com.threerings.yohoho."},
    {"Wakfu", 215080, "/wakfu/jre/", "ankama launcher.exe", ""},
    {"StarMade", 244770, "/starmade/", "", "starmade.jar"},
    {"Wurm Unlimited", 366220, "/wurm unlimited/", "", ""},
    {"Wurm Online", 1179680, "/wurm online/", "wurmlauncher64.exe|wurmlauncher.exe", ""},
};

// The game a shared exe (java) was named as, kept while its name is taken away: by a look that couldn't tell it
// apart (seen before its window is up), or by the exe running from another folder (another game's Java). The next
// name it gets is compared with this one, so another game ends the open session rather than renaming it.
static struct { char exe[64], name[128]; } g_untold[8];
static void gamedb_untold_put(const char *exe, const char *name)
{
    i32 k = -1; // its own slot, else a free one, else the first
    for (i32 i = 0; i < COUNT(g_untold) && k < 0; i++)
        if (!strcmp(g_untold[i].exe, exe)) k = i;
    for (i32 i = 0; i < COUNT(g_untold) && k < 0; i++)
        if (!g_untold[i].exe[0]) k = i;
    if (k < 0) k = 0;
    str_set(g_untold[k].exe, exe);
    str_set(g_untold[k].name, name);
}


// Whether any of a |-separated list is in `s` (`whole`: is all of it).
static bool java_list_has(const char *list, const char *s, bool whole)
{
    for (const char *p = list; *p;) {
        const char *e = strchr(p, '|');
        i32 n = (i32)(e ? e - p : strlen(p));
        char one[96];
        snprintf(one, sizeof one, "%.*s", n, p);
        if (one[0] && (whole ? !strcmp(s, one) : strstr(s, one) != 0)) return true;
        p = e ? e + 1 : p + n;
    }
    return false;
}

// The Java game a running java is, from where it runs from, its parent's file name and its command line (any may
// be ""). 0 if none of them.
static const JavaGame *java_game(const char *image, const char *parent, const char *cmdline)
{
    static thread_local char low[3][32768];
    const char *in[3] = {image, parent, cmdline};
    for (i32 k = 0; k < 3; k++) {
        i32 n = 0;
        for (; in[k][n] && n < (i32)sizeof low[k] - 1; n++) low[k][n] = in[k][n] == '\\' ? '/' : (char)tolower((u8)in[k][n]);
        low[k][n] = 0;
    }
    for (i32 k = 0; k < 3; k++)
        for (const JavaGame &g : g_java_games) {
            const char *list = k == 0 ? g.folders : k == 1 ? g.parents : g.args;
            if (low[k][0] && java_list_has(list, low[k], k == 1)) return &g;
        }
    return 0;
}

// A java that isn't Minecraft and isn't one of the Java games, named by its window: a game in Discord's list whose
// name is the whole title (Mindustry, whose entry is its Steam exe, played from its own Java). Any thread.
static bool java_titled_game(const char *cmdline, const char *title, GameInfo *out)
{
    return title[0] && !mc_client_cmdline(cmdline) && gamedb_by_name(title, out);
}

// The modpack a Minecraft client's window names: its title without the versions at its end ("GT: New Horizons
// 2.9.0" is GT: New Horizons). False for a title that is Minecraft's own ("Minecraft 1.20.1 - Singleplayer") or
// has fewer than 4 letters.
static bool mc_pack_from_title(const char *title, char *out, i32 cap)
{
    char t[128];
    str_set(t, title);
    for (;;) {
        i32 n = (i32)strlen(t);
        while (n && (t[n - 1] == ' ' || t[n - 1] == '-')) t[--n] = 0;
        char *w = strrchr(t, ' ');
        if (!w) break;
        const char *v = w + 1;
        if (*v == '(' || *v == 'v' || *v == 'V') v++;
        if (!isdigit((u8)*v)) break;
        *w = 0;
    }
    i32 letters = 0;
    for (const char *c = t; *c; c++) letters += isalpha((u8)*c) != 0;
    if (letters < 4 || !_strnicmp(t, "minecraft", 9)) return false;
    snprintf(out, cap, "%s", t);
    return true;
}

// Whether a running java counts as a game being played: a Minecraft client, one of the Java games, or one whose
// window names a game (java_titled_game). A modpack's helper (ATM10's crash assistant, which can outlive the game)
// or a launcher written in Java doesn't. One whose command line couldn't be read ("") counts, as nothing says it
// isn't the game.
static bool java_counts(const char *image, const char *parent, const char *cmdline, const char *title)
{
    GameInfo g;
    return !cmdline[0] || mc_client_cmdline(cmdline) || java_game(image, parent, cmdline) ||
           java_titled_game(cmdline, title, &g);
}

static void sessions_game_renamed(const char *exe, bool other_game); // sessions.cpp
static i32 mc_clues(const char *cmdline, const char *found, char *out, i32 cap); // mcpack.cpp
static void mc_put(char *out, i32 cap, i32 *n, const char *s); // mcpack.cpp
static bool exe_clues(const char *exe, const char *path, const char *name, bool game, const char *more, char *out,
                      i32 cap); // storeids.cpp

enum StaticKind { STATIC_WAIT, STATIC_LOOKUP, STATIC_ANSWER };
static StaticKind static_lookup(const char *exe, LookAnswer *ans);

// Whether games are looked up on the service: online, and it is on.
static bool gamedb_service_on() { return g_gamedb.online && g_gamedb.service[0]; }

// Keeps the service's key for a name. Under the exclusive lock.
static void gamedb_named_put_locked(const char *name, const char *key)
{
    char letters[128];
    if (!key[0] || gdb_letters(name, letters, sizeof letters) < 1) return;
    for (auto &k : g_gamedb.named)
        if (!strcmp(k.letters, letters)) {
            str_set(k.key, key);
            return;
        }
    auto &k = g_gamedb.named[g_gamedb.named_next++ % COUNT(g_gamedb.named)];
    str_set(k.letters, letters);
    str_set(k.key, key);
}

// Games the player picked by hand, with the service's key for each, by their letters: <local>\picked.tsv, a line
// "letters<TAB>key" each, newest last. A search's keys are known only for that run, so this is how a picked game's
// art is still asked for by its key after a restart, rather than looked for again by its name. It is beside the
// gamedb folder, not in it: that folder is a cache that can be cleared, and a pick can't be made again. Any thread.
static struct {
    SRWLOCK lock;
    struct { char letters[128], key[48]; } list[256];
    i32     count;
    bool    loaded;
} g_picked = {SRWLOCK_INIT};

static Path gamedb_picked_file() { return path_join(g_app.paths.local_dir, L"picked.tsv"); }

static void picked_load_locked()
{
    if (g_picked.loaded) return;
    g_picked.loaded = true;
    g_picked.count = 0;
    char *text = read_file(gamedb_picked_file().s, 0);
    for (char *line = text; line && *line && g_picked.count < COUNT(g_picked.list);) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *tab = strchr(line, '\t');
        if (tab) {
            *tab = 0;
            char *key = trim(tab + 1);
            if (*line && *key) {
                str_set(g_picked.list[g_picked.count].letters, line);
                str_set(g_picked.list[g_picked.count++].key, key);
            }
        }
        line = next;
    }
    free(text);
}

// The key kept for a picked game's letters, else false
static bool picked_key(const char *letters, char *key, i32 cap)
{
    AcquireSRWLockExclusive(&g_picked.lock);
    picked_load_locked();
    bool found = false;
    for (i32 i = g_picked.count - 1; i >= 0 && !found; i--)
        if (!strcmp(g_picked.list[i].letters, letters)) {
            snprintf(key, cap, "%s", g_picked.list[i].key);
            found = true;
        }
    ReleaseSRWLockExclusive(&g_picked.lock);
    return found;
}

// Keeps `key` for a picked game's name (the newest pick of a name wins; the oldest goes when the list is full)
static void picked_put(const char *name, const char *key)
{
    char letters[128];
    if (!key[0] || gdb_letters(name, letters, sizeof letters) < 1) return;
    AcquireSRWLockExclusive(&g_picked.lock);
    picked_load_locked();
    bool same = false;
    for (i32 i = 0; i < g_picked.count; i++)
        if (!strcmp(g_picked.list[i].letters, letters)) {
            same = !strcmp(g_picked.list[i].key, key) && i == g_picked.count - 1;
            if (same) break;
            memmove(&g_picked.list[i], &g_picked.list[i + 1], (g_picked.count - i - 1) * sizeof g_picked.list[0]);
            g_picked.count--;
            break;
        }
    if (!same) {
        if (g_picked.count == COUNT(g_picked.list)) {
            memmove(&g_picked.list[0], &g_picked.list[1], (g_picked.count - 1) * sizeof g_picked.list[0]);
            g_picked.count--;
        }
        str_set(g_picked.list[g_picked.count].letters, letters);
        str_set(g_picked.list[g_picked.count++].key, key);
        FILE *f = file_new(gamedb_picked_file());
        if (f) {
            for (i32 i = 0; i < g_picked.count; i++) fprintf(f, "%s\t%s\r\n", g_picked.list[i].letters, g_picked.list[i].key);
            file_new_done(f, gamedb_picked_file());
        }
    }
    ReleaseSRWLockExclusive(&g_picked.lock);
}

// The service's key for a game's name: the key kept when the player picked it (picked.tsv), else what its lookups
// and searches said, else Discord's id for a game in its list. The player's pick goes first: an old lookup by the
// same name may have given another key.
// The key this run's lookups and searches gave for a game's letters, else false
static bool gamedb_named_key(const char *letters, char *key, i32 cap)
{
    key[0] = 0;
    AcquireSRWLockShared(&g_gamedb.lock);
    for (i32 i = 0; i < COUNT(g_gamedb.named) && !key[0]; i++)
        if (!strcmp(g_gamedb.named[i].letters, letters)) snprintf(key, cap, "%s", g_gamedb.named[i].key);
    ReleaseSRWLockShared(&g_gamedb.lock);
    return key[0] != 0;
}

static bool gamedb_key_for(const char *name, char *key, i32 cap)
{
    char letters[128];
    key[0] = 0;
    if (gdb_letters(name, letters, sizeof letters) < 1) return false;
    if (picked_key(letters, key, cap)) return true;
    gamedb_named_key(letters, key, cap);
    GameInfo g;
    if (!key[0] && gamedb_by_name(name, &g)) snprintf(key, cap, "%s", g.key);
    return key[0] != 0;
}

// Sends `body` to the service: a lookup (POST /v1/lookup), or with `pick` a game the player picked (POST
// /v1/pick). The same body is sent once a run. A lookup returns 1 with *ans once it is answered, 0 while it is
// being asked, -1 when it isn't asked: a new lookup while recording is off (keep.cpp). Main thread.
static i32 gamedb_lookup(const char *body, LookAnswer *ans, bool pick = false)
{
    u64 hash = fnv64(body, strlen(body)) ^ (pick ? 1 : 0);
    i32 state = -1;
    bool ask = false;
    AcquireSRWLockExclusive(&g_gamedb.lock);
    for (i32 i = 0; i < COUNT(g_gamedb.looks) && state < 0; i++) {
        auto &q = g_gamedb.looks[i];
        if (q.hash != hash || (!q.body && !q.answered)) continue;
        state = q.answered ? 1 : 0;
        if (q.answered && ans) *ans = q.ans;
    }
    if (state < 0 && (pick || keep_on())) {
        state = 0;
        for (i32 tries = 0; tries < COUNT(g_gamedb.looks); tries++) { // one being asked keeps its place
            auto &q = g_gamedb.looks[g_gamedb.look_next++ % COUNT(g_gamedb.looks)];
            if (q.body) continue;
            q.hash = hash;
            q.answered = false;
            q.pick = pick;
            q.ans = {};
            q.body = _strdup(body);
            ask = q.body != 0;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_gamedb.lock);
    if (ask) SetEvent(g_gamedb.wake);
    return state;
}

// Which of the arguments the service asked about (one a line) the command line holds: a JSON array, lower case.
// One counts only as whole arguments in a row ("-game garrysmod"), never inside one, so an answer can't tell
// anything about the rest of the line, such as a launcher's sign-in token. lookup_parse keeps only short asks.
static void args_has_json(const char *ask_args, const char *cmdline, char *out, i32 cap)
{
    // The command line's arguments, lower case, quotes taken off
    static char low[32768];
    static const char *arg[1024];
    i32 cl = 0, na = 0;
    for (const char *c = cmdline; *c && cl < (i32)sizeof low - 2 && na < (i32)COUNT(arg);) {
        while (*c == ' ' || *c == '\t') c++;
        if (!*c) break;
        arg[na++] = low + cl;
        for (bool quoted = false; *c && (quoted || (*c != ' ' && *c != '\t')) && cl < (i32)sizeof low - 2; c++)
            if (*c == '"') quoted = !quoted;
            else low[cl++] = (char)tolower((u8)*c);
        low[cl++] = 0;
    }
    i32 n = snprintf(out, cap, "[");
    for (const char *p = ask_args; *p;) {
        const char *e = strchr(p, '\n');
        char one[128], words[128];
        snprintf(one, sizeof one, "%.*s", (int)(e ? e - p : strlen(p)), p);
        for (char *c = one; *c; c++) *c = (char)tolower((u8)*c);
        const char *w[4];
        i32 nw = 0;
        str_set(words, one);
        for (char *t = strtok(words, " "); t && nw < (i32)COUNT(w); t = strtok(0, " ")) w[nw++] = t;
        bool found = false;
        for (i32 a = 0; nw && a + nw <= na && !found; a++) {
            found = true;
            for (i32 k = 0; k < nw && found; k++) found = !strcmp(arg[a + k], w[k]);
        }
        if (found) {
            if (n > 1 && n < cap - 1) out[n++] = ',';
            mc_put(out, cap, &n, one);
        }
        p = e ? e + 1 : p + strlen(p);
    }
    snprintf(out + n, cap - n, "]");
}

// An argument the service may ask about: 1 to 3 words of letters, digits and "-_.=", 64 bytes at most, one space
// between words.
static bool ask_arg_ok(const char *s)
{
    i32 len = (i32)strlen(s), words = 1;
    if (!len || len > 64 || s[0] == ' ' || s[len - 1] == ' ') return false;
    for (const char *c = s; *c; c++) {
        if (*c == ' ') {
            if (c[1] == ' ' || ++words > 3) return false;
        } else if (!isalnum((u8)*c) && !strchr("-_.=", *c)) return false;
    }
    return true;
}

// What a lookup sends about an app: its clues (exe_clues), with its File description, a running Minecraft's
// (mc_clues, from `cmdline` and the folder process_mc_dir found) and, with `args_has`, which of the strings the
// service asked about its command line holds. False if it isn't to be asked about.
static bool lookup_body(const AppInfo &a, bool game, const char *cmdline, const char *found, const char *args_has,
                        char *out, i32 cap)
{
    static char more[32768], mc[28672]; // the service takes 32 KB of clues
    i32 n = 0;
    more[0] = 0;
    if (cmdline[0] && mc_clues(cmdline, found, mc, sizeof mc) > 0) {
        size_t l = strlen(mc); // {"mc":{...}} -> ,"mc":{...}
        if (l > 2 && mc[0] == '{') n += snprintf(more + n, sizeof more - n, ",%.*s", (int)(l - 2), mc + 1);
    }
    if (args_has[0] && n < (i32)sizeof more) snprintf(more + n, sizeof more - n, ",\"args_has\":%s", args_has);
    char desc[128] = "";
    exe_description(a.path, desc, sizeof desc);
    return exe_clues(a.exe.s, a.path, desc, game, more, out, cap);
}

// The clues last sent in a lookup for each exe (its command line's among them), so a pick names the same exe the
// lookup did, and the process they were read from (0 = none). Main thread.
static struct { char exe[64]; u32 pid; char *body; } g_last_looks[32];
static i32 g_last_look_next;

static void last_look_put(const char *exe, const char *body, u32 pid = 0)
{
    i32 at = -1;
    for (i32 i = 0; i < COUNT(g_last_looks) && at < 0; i++)
        if (!strcmp(g_last_looks[i].exe, exe)) at = i;
    if (at < 0) at = g_last_look_next++ % COUNT(g_last_looks);
    g_last_looks[at].pid = pid;
    if (g_last_looks[at].body && !strcmp(g_last_looks[at].body, body)) return;
    free(g_last_looks[at].body);
    str_set(g_last_looks[at].exe, exe);
    g_last_looks[at].body = _strdup(body);
}

static const char *last_look(const char *exe)
{
    for (auto &l : g_last_looks)
        if (l.body && !strcmp(l.exe, exe)) return l.body;
    return 0;
}

// The clues of one run of an exe: only when its last lookup was read from process `pid`.
static const char *last_look_run(const char *exe, u32 pid)
{
    for (auto &l : g_last_looks)
        if (l.body && pid && l.pid == pid && !strcmp(l.exe, exe)) return l.body;
    return 0;
}

// An exe several games share (javaw.exe, a launcher's runner): each run of it is its own game.
static bool exe_shared(const AppInfo &a)
{
    GameInfo g;
    bool shared = false;
    gamedb_by_exe(a.exe.s, a.path, "", "", &g, &shared);
    return shared || is_java_exe(a.exe.s);
}

// Browsers: a game played in one can't be told by its exe, so the service only counts the game.
static bool is_browser(const char *exe)
{
    static const char *const browsers[] = {"chrome.exe", "msedge.exe", "firefox.exe", "brave.exe", "opera.exe",
                                           "vivaldi.exe", "arc.exe", "zen.exe", "librewolf.exe", "waterfox.exe",
                                           "floorp.exe", "chromium.exe", "iexplore.exe", "thorium.exe"};
    for (auto b : browsers)
        if (!_stricmp(exe, b)) return true;
    return false;
}

// The player picked a game for an exe, which was shown as `from` ("" = nothing): the service is told it is `to`
// (POST /v1/pick), with the clues its lookup sent and the keys of both games ("" for `from` when it has none).
// Only a game with a key is sent, so a name the player typed stays on this PC. When enough players pick the same
// game for an exe, the service names it so for everyone. A shared exe (exe_shared) is told only with the clues of
// run `pid`, never by its exe alone, so a pick for one modpack doesn't name every game run by that java. Only with
// the service on. Main thread.
static void gamedb_pick(const AppInfo &a, const char *from, const char *to, u32 pid = 0)
{
    char to_key[48], from_key[48] = "";
    if (!gamedb_service_on() || !to[0] || !strcmp(from, to) || !gamedb_key_for(to, to_key, sizeof to_key)) return;
    if (from[0]) gamedb_key_for(from, from_key, sizeof from_key);
    static char more[1024], body[20 * 1024];
    i32 n = snprintf(more, sizeof more, ",\"to_key\":");
    mc_put(more, sizeof more, &n, to_key);
    n += snprintf(more + n, sizeof more - n, ",\"to\":");
    mc_put(more, sizeof more, &n, to);
    n += snprintf(more + n, sizeof more - n, ",\"from_key\":");
    mc_put(more, sizeof more, &n, from_key);
    if (n >= (i32)sizeof more - 1) return;
    bool shared = !is_browser(a.exe.s) && exe_shared(a);
    const char *clues = is_browser(a.exe.s) ? 0 : shared ? last_look_run(a.exe.s, pid) : last_look(a.exe.s);
    if (shared && !clues) {
        log_line("games: not telling the service %s is %s: that run of a shared exe isn't known", a.exe.s, to);
        return;
    }
    if (is_browser(a.exe.s)) {
        i32 b = snprintf(body, sizeof body, "{\"exe\":");
        mc_put(body, sizeof body, &b, a.exe.s);
        if (snprintf(body + b, sizeof body - b, "%s}", more) >= (i32)sizeof body - b) return;
    } else if (clues) {
        size_t l = strlen(clues); // {...} -> {...,"from":...}
        if (l < 2 || (i32)(l + strlen(more)) >= (i32)sizeof body - 1) return;
        snprintf(body, sizeof body, "%.*s%s}", (int)(l - 1), clues, more);
    } else if (!exe_clues(a.exe.s, a.path, "", true, more, body, sizeof body)) {
        return;
    }
    gamedb_lookup(body, 0, true);
    log_line("games: told the service %s is %s (%s)", a.exe.s, to, to_key);
}

// The program longest in front between from_us and to_us, from focus.tsv text ("us\texe" lines, oldest first).
// Rekodr itself and "nothing in front" don't count. False if nothing was.
static bool focus_longest(char *text, i64 from_us, i64 to_us, char *exe, i32 cap)
{
    struct Spent { char exe[64]; i64 us; } spent[32];
    i32 n = 0;
    i64 at = 0;
    char cur[64] = "";
    auto add = [&](i64 until) {
        i64 a = at > from_us ? at : from_us, b = until < to_us ? until : to_us;
        if (!cur[0] || b <= a || !_stricmp(cur, "rekodr.exe")) return;
        i32 i = 0;
        while (i < n && strcmp(spent[i].exe, cur)) i++;
        if (i == n) {
            if (n == COUNT(spent)) return;
            str_set(spent[n].exe, cur);
            spent[n++].us = 0;
        }
        spent[i].us += b - a;
    };
    for (char *line = text; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *tab = strchr(line, '\t');
        if (tab) {
            *tab = 0;
            i64 t = strtoll(line, 0, 10);
            char *e = tab + 1;
            size_t len = strlen(e);
            while (len && (e[len - 1] == '\r' || e[len - 1] == ' ')) e[--len] = 0;
            if (t > 0) {
                add(t);
                at = t;
                str_set(cur, e);
            }
        }
        line = next;
    }
    add(to_us);
    i32 best = -1;
    for (i32 i = 0; i < n; i++)
        if (best < 0 || spent[i].us > spent[best].us) best = i;
    if (best < 0) return false;
    snprintf(exe, cap, "%s", spent[best].exe);
    return true;
}

static void saved_load();                      // save.cpp
static Path lib_item_path(const LibItem &it);  // library.cpp
static u32 sessions_run_pid(const char *exe, i64 from_us, i64 to_us); // sessions.cpp

// A clip or session was moved from game `from` to `to` by hand: the service is told the program that was in front
// during it is that game (gamedb_pick, so only when `to` has a key; a shared exe only for a run this Rekodr saw).
// Only for a file saved from this buffer while the buffer still covers it. Main thread.
static void gamedb_clip_game(const LibItem &it, const char *from, const char *to)
{
    Config &c = g_app.config;
    char key[48];
    if (!gamedb_service_on() || !to[0] || !gamedb_key_for(to, key, sizeof key)) return;
    char path[1024];
    wide_to_utf8(lib_item_path(it).s, path, sizeof path);
    saved_load();
    const SavedRange *r = 0;
    for (i32 i = g_app.saving.saved_count - 1; i >= 0 && !r; i--)
        if (!_stricmp(g_app.saving.saved[i].path, path)) r = &g_app.saving.saved[i];
    if (!r) return;
    FILE *f = _wfopen(path_join(c.buffer_dir, L"focus.tsv").s, L"rb");
    if (!f) return;
    static char text[256 * 1024];
    size_t got = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    text[got] = 0;
    char exe[64];
    if (!focus_longest(text, r->from_us, r->to_us, exe, sizeof exe)) return;
    AppInfo *a = 0, browser = {};
    for (i32 i = 0; i < c.app_count && !a; i++)
        if (!strcmp(c.apps[i].exe.s, exe)) a = &c.apps[i];
    if (is_browser(exe)) { // only its exe's name is sent
        str_set(browser.exe.s, exe);
        a = &browser;
    }
    if (!a) return;
    AppCategory cat = app_category(c, *a);
    if (a != &browser && cat != CAT_GAME && cat != CAT_NONE) return; // a chat app or a tool in front says nothing
    gamedb_pick(*a, from, to, sessions_run_pid(exe, r->from_us, r->to_us));
}

// Names an app: its description becomes the game's name, and one that hasn't been sorted yet (and that no folder
// rule sorts) becomes a Game. A Steam app Steam's store calls software (Wallpaper Engine) is never made a Game, and
// one only a Game folder rule sorts becomes an App (steam_type_check). A program the service says a reviewer marked
// as not a game is the same, and is never named either: it keeps its exe's name. With the service on, a game is
// looked up there; Discord's list names it while it is asked, and when the service can't be. An exe several games
// share is told apart by its command line: by the strings the service asks about, or by Discord's entries (else its
// window naming a game in the list). A java that is one of the Java games (java_game), or whose window is a game's
// name (java_titled_game), is that game, without asking. A java running a Minecraft client (mc_clues) that nothing
// names more closely is Minecraft. One neither knows goes by its exe's name until it is named by hand. While
// recording is off (keep.cpp) only Rekodr's own list names it: nothing is read from its process, nothing is asked
// and a shared exe keeps its name. Main thread. True if something about it changed.
static bool gamedb_name_app(AppInfo *a)
{
    bool live = keep_on();
    GameInfo g;
    bool shared = false, known = gamedb_by_exe(a->exe.s, a->path, "", "", &g, &shared), facts = false;
    static ProcFacts pf;
    const char *cmd = "", *title = "", *found = "";
    bool read = false;
    // Its process's facts (proc_facts): false while they are being read, and then the app waits for them
    auto get_facts = [&]() -> bool {
        if (read) return true;
        i32 r = proc_facts(a->exe.s, &pf);
        if (r < 0) return false;
        read = true;
        facts = r > 0;
        if (facts) cmd = pf.cmd, title = pf.title, found = pf.found;
        return true;
    };
    bool java = false, mc_run = false;
    if (live && !known && is_java_exe(a->exe.s)) {
        if (!get_facts()) return false;
        const JavaGame *j = facts ? java_game(pf.image, pf.parent, cmd) : 0;
        if (j) {
            if (!gamedb_by_name(j->name, &g)) {
                g = {};
                str_set(g.name, j->name);
            }
            if (!g.steam) g.steam = j->steam;
            known = java = true;
        } else if (facts && java_titled_game(cmd, title, &g)) {
            known = java = true;
        } else if (facts) {
            static char mc[28672];
            i32 r = mc_clues(cmd, found, mc, sizeof mc);
            if (r < 0) return false; // its mods' fingerprints are being worked out
            mc_run = r > 0;
        }
    }
    if (live && !known && shared) {
        if (!get_facts()) return false;
        if (facts) {
            // Never the command line itself: launchers put sign-in tokens and the player's paths on it.
            static char told[320]; // the exe and window logged last: a window is logged once, not on every look
            char now[320];
            snprintf(now, sizeof now, "%s%s", a->exe.s, title);
            if (strcmp(now, told)) DEV_LOG("gamedb: %s is shared; its window is \"%s\"", a->exe.s, title);
            str_set(told, now);
            known = gamedb_by_exe(a->exe.s, a->path, cmd, title, &g);
        }
    }
    AppCategory cat = app_category(g_app.config, *a);
    bool software = false, sorted = false, minecraft = false;
    if (live && !java && gamedb_service_on() && a->path[0] && (cat == CAT_GAME || cat == CAT_NONE)) {
        static char body[40960], has[2048];
        LookAnswer ans = {};
        bool game = cat == CAT_GAME || known || shared;
        i32 state = -1;
        if (lookup_body(*a, game, cmd, found, "", body, sizeof body)) {
            // The service's public files first; a lookup, with every clue, for the rest
            StaticKind k = static_lookup(a->exe.s, &ans);
            state = k == STATIC_WAIT ? 0 : k == STATIC_ANSWER ? 1 : gamedb_lookup(body, &ans);
        }
        if (state == 1 && !ans.failed && !ans.name[0] && ans.ask_args[0]) { // a shared exe: which one is it?
            if (!get_facts()) return false;
            args_has_json(ans.ask_args, cmd, has, sizeof has);
            state = facts && lookup_body(*a, game, cmd, found, has, body, sizeof body) ? gamedb_lookup(body, &ans) : -1;
        }
        if (state >= 0) last_look_put(a->exe.s, body, facts ? pf.pid : 0);
        // Being asked. A shared exe already named waits for the answer too: its window coming up can match a game
        // here ("Minecraft") that the service names more closely (its modpack), and that isn't another game.
        if (state == 0 && (!known || (shared && a->desc.s[0]))) return false;
        bool not_game = state == 1 && !ans.failed && ans.not_game;
        software = (state == 1 && !ans.failed && ans.software && g_app.config.steam_type_check) || not_game;
        if (software && a->category == CAT_NONE && cat == CAT_GAME) {
            a->category = CAT_APP;
            log_line(not_game ? "%s: marked as not a game, sorted as an app"
                              : "%s: Steam's store calls it software, sorted as an app", a->exe.s);
            sorted = true;
        }
        if (not_game) known = false;
        // What it found only by a name is only taken for one sorted as a Game, or when it is sure
        if (state == 1 && !ans.failed && ans.name[0] &&
            (strcmp(ans.how, "name") || ans.confidence >= 0.9f || cat == CAT_GAME)) {
            bool launcher = (known && g.launcher) || ans.launcher;
            g = {};
            str_set(g.name, ans.name);
            str_set(g.key, ans.key);
            g.launcher = launcher;
            known = true;
            minecraft = !strcmp(ans.how, "mc") || !strcmp(ans.how, "mc_pack");
        }
    }
    if (!known && mc_run && !software) {
        g = {};
        str_set(g.name, "Minecraft");
        known = minecraft = true;
    }
    // An exe several games share (java among them) that was named as one game and is now something else is
    // another program: its open session ends rather than taking the new name. It was a game when its description
    // is a name, not the exe's own File description (the runtime's). Minecraft named as one of its modpacks is
    // the same game, found out more about.
    // Its name before: the description, else the game's name taken away since (gamedb_untold_put).
    char own[128] = "";
    bool shared_exe = java || shared || is_java_exe(a->exe.s);
    if (shared_exe) exe_description(a->path, own, sizeof own);
    // A Minecraft named no closer than Minecraft is the modpack its window names (mc_pack_from_title), else, in the
    // same run, the modpack it was named as already
    if (known && minecraft && !_strnicmp(g.name, "Minecraft", 9)) {
        char pack[128] = "";
        if (!mc_pack_from_title(title, pack, sizeof pack) && a->desc.s[0] && strcmp(a->desc.s, own) &&
            _strnicmp(a->desc.s, "Minecraft", 9))
            str_set(pack, a->desc.s);
        if (pack[0]) {
            g = {};
            str_set(g.name, pack);
            gamedb_pack_seen(pack, cmd, found);
        }
    }
    const char *old = a->desc.s;
    for (auto &u : g_untold)
        if ((!old[0] || !strcmp(old, own)) && !strcmp(u.exe, a->exe.s)) old = u.name;
    bool was_game = shared_exe && old[0] && strcmp(old, own) && !(minecraft && !_strnicmp(old, "Minecraft", 9));
    if (!known && shared) {
        if (!a->desc.s[0] || !live) return sorted;
        if (was_game) gamedb_untold_put(a->exe.s, old);
        a->desc.s[0] = 0; // its File description is the runtime's, not a game's
        sessions_game_renamed(a->exe.s, was_game);
        return true;
    }
    // Still being asked: the name before is kept for when the answer comes
    if (!known) return sorted;
    for (auto &u : g_untold)
        if (!strcmp(u.exe, a->exe.s)) u.exe[0] = 0;
    bool changed = sorted;
    if (strcmp(a->desc.s, g.name)) {
        snprintf(a->desc.s, sizeof a->desc.s, "%s", g.name);
        changed = true;
        sessions_game_renamed(a->exe.s, was_game);
    }
    if (a->category == CAT_NONE && !g.launcher && cat == CAT_NONE && !software) {
        a->category = CAT_GAME;
        log_named("%s is %s: sorted as a game", a->exe.s, g.name);
        changed = true;
    }
    return changed;
}

// An exe several games share (java), played in a new process: the game it was named as is put away
// (gamedb_untold_put), as this one may be another game. It has no session until gamedb_name_app names it again.
static void gamedb_new_run(AppInfo *a)
{
    proc_facts_drop(a->exe.s);
    GameInfo g;
    bool shared = false;
    gamedb_by_exe(a->exe.s, a->path, "", "", &g, &shared);
    if (!shared && !is_java_exe(a->exe.s)) return;
    char own[128] = "";
    exe_description(a->path, own, sizeof own);
    if (!a->desc.s[0] || !strcmp(a->desc.s, own)) return;
    gamedb_untold_put(a->exe.s, a->desc.s);
    a->desc.s[0] = 0;
}

// ---------------------------------------------------------------------------------------------------------------
// The game and art service. Its calls, all signed:
//   POST /v1/lookup  an exe's clues -> {"game":{"key","name",...}|null, "matched_by", "confidence",
//                    "art":{"icon":{"url","w","h","from"}|null,"hero":..,"cover":..}, "v", "ask_args"?}
//                    (a cover only for a game with no hero)
//   GET /v1/art/<key>                -> {"key","art":{...},"v"}
//   GET /v1/search?q=<name>          -> {"games":[{"id":"s5367951","name":"...","year":2017,"icon":"<url>"|null},
//                                       ...]}: up to 8, "id" any key; with no icon, /v1/art has it
//   POST /v1/pick    a game the player picked: the clues + "to_key", "to", "from_key" -> 204
//   GET /g/<nnn>.json  unsigned, the public files (static_lookup)
// "v" is the answer's ETag: asked again with If-None-Match, an answer that hasn't changed is a 304. A picture's
// address changes whenever the picture does.

// The signing key comes from the build: REKODR_SERVICE_KEY (build.ps1 reads it from the environment or
// ~\.secrets\rekodr-service-key).
#ifndef REKODR_SERVICE_KEY
#error REKODR_SERVICE_KEY is not defined
#endif
static const char ART_SERVICE_KEY[] = REKODR_SERVICE_KEY;

// A service of the player's own (art_service set to another host) has its own signing key: Options takes it and it
// is kept in Windows' Credential Manager, not settings.txt. A test copy (REKODR_HOME) keeps its own.
static void service_key_target(wchar_t *out, i32 cap)
{
    u32 h = test_home_hash();
    if (h) swprintf(out, cap, L"rekodr-%08x/service-key", h);
    else swprintf(out, cap, L"rekodr/service-key");
}

static void service_key_get(char *out, i32 cap)
{
    out[0] = 0;
    wchar_t target[64];
    service_key_target(target, COUNT(target));
    CREDENTIALW *cred = 0;
    if (!CredReadW(target, CRED_TYPE_GENERIC, 0, &cred)) return;
    i32 n = (i32)cred->CredentialBlobSize;
    if (n >= cap) n = cap - 1;
    memcpy(out, cred->CredentialBlob, n);
    out[n] = 0;
    CredFree(cred);
}

// Stores the key; "" removes it.
static void service_key_store(const char *s)
{
    wchar_t target[64];
    service_key_target(target, COUNT(target));
    if (!s[0]) {
        CredDeleteW(target, CRED_TYPE_GENERIC, 0);
        return;
    }
    CREDENTIALW cred = {};
    cred.Type = CRED_TYPE_GENERIC;
    cred.TargetName = target;
    cred.CredentialBlobSize = (DWORD)strlen(s);
    cred.CredentialBlob = (LPBYTE)s;
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    cred.UserName = (wchar_t *)L"rekodr";
    if (!CredWriteW(&cred, 0)) log_line("gamedb: couldn't store the service key (%d)", (int)GetLastError());
}

// The key requests to `host` are signed with: the player's own if one is set, else the built-in one, which only
// Rekodr's own host gets. "" = none, and then nothing is sent there.
static const char *service_key_for(const char *host, const char *own)
{
    if (!host[0]) return "";
    if (own[0]) return own;
    return strcmp(host, ART_SERVICE_HOST) ? "" : ART_SERVICE_KEY;
}

// HMAC-SHA256 of the parts, one after another, in hex.
static bool hmac_sha256_hex(const char *key, const char *const *parts, i32 n, char out[65])
{
    size_t lens[8];
    for (i32 i = 0; i < n; i++) lens[i] = strlen(parts[i]);
    u8 mac[32];
    out[0] = 0;
    if (!sha256_parts((const void *const *)parts, lens, n, mac, key, strlen(key))) return false;
    hex_of(mac, 32, out);
    return true;
}

// The signature header (ART_SERVICE_SIG_HEADER) for a path (with its query, as sent): "<unix seconds>.<hmac of "seconds\npath">", and
// for a POST "seconds\npath\nbody". The body is hashed as it is, whatever its size.
static void art_service_sign(const char *key, const char *path, i64 seconds, char *out, i32 cap, const char *post = 0)
{
    char secs[24], mac[65];
    snprintf(secs, sizeof secs, "%lld\n", seconds);
    const char *parts[] = {secs, path, "\n", post};
    hmac_sha256_hex(key, parts, post ? 4 : 2, mac);
    snprintf(out, cap, "%lld.%s", seconds, mac);
}

// A name made safe for a query: every byte but A-Z a-z 0-9 - _ . ~ as %XX.
static void url_encode(const char *in, char *out, i32 cap)
{
    i32 n = 0;
    for (; *in && n < cap - 4; in++) {
        u8 c = (u8)*in;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[n++] = (char)c;
        else n += snprintf(out + n, cap - n, "%%%02X", c);
    }
    out[n] = 0;
}

// The service allows an address 30 requests a minute. Art and names are asked for at 20 a minute at most, which
// leaves room for the searches a player types; past that they wait their turn (gamedb_thread looks again shortly).
// The worker and the search thread both count their requests here.
static u64 g_service_calls[20]; // when the last 20 requests were made (GetTickCount64)
static volatile LONG g_service_call_n;
static bool art_service_paced()
{
    u64 oldest = g_service_calls[(u32)g_service_call_n % COUNT(g_service_calls)];
    return g_gamedb.service[0] && oldest && GetTickCount64() - oldest < 60000;
}

// A signed GET to the service, or a POST of the JSON `post`, with If-None-Match when `etag` is given. Returns the
// status (0 = no answer); the body, for a 200, in *body.
// A search being typed doesn't wait out a 429: the next key asks again.
static u32 art_service_get(const char *path, char **body, i64 *len, const char *post = 0, bool wait_out = true,
                           const char *etag = "")
{
    wchar_t host[128], wpath[1024], header[400];
    utf8_to_wide(g_gamedb.service, host, COUNT(host));
    utf8_to_wide(path, wpath, COUNT(wpath));
    for (i32 attempt = 0;; attempt++) {
        char sig[128];
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        i64 unix_seconds = (((i64)now.dwHighDateTime << 32 | now.dwLowDateTime) - 116444736000000000ll) / 10000000;
        art_service_sign(g_gamedb.service_key, path, unix_seconds, sig, sizeof sig, post);
        i32 hl = swprintf(header, COUNT(header), ART_SERVICE_SIG_HEADER L": %hs\r\n%s", sig,
                          post ? L"content-type: application/json\r\n" : L"");
        if (etag[0] && hl > 0 && strlen(etag) < 64) swprintf(header + hl, COUNT(header) - hl, L"If-None-Match: \"%hs\"\r\n", etag);
        g_service_calls[(u32)(InterlockedIncrement(&g_service_call_n) - 1) % COUNT(g_service_calls)] = GetTickCount64();
        u32 status = http_get(host, wpath, header, 0, body, len, post);
        if (status != 429 || attempt || !wait_out || g_gamedb.stop) return status;
        // Asked too often (it allows 30 a minute): wait the minute out, once
        for (i32 s = 0; s < 61 && !g_gamedb.stop; s++) Sleep(1000);
    }
}

// From a search's answer, the id of the game that is this name: the one whose letters are the name's, else the
// first whose letters hold the name's or are held in them ("rustclient" finds "Rust"). False if none is.
static bool art_pick_search(const char *json, i64 len, const char *name, char *id, i32 cap)
{
    char want[128];
    i32 wl = gdb_letters(name, want, sizeof want);
    id[0] = 0;
    if (wl < 2) return false;
    bool exact = false;
    Json j = {json, json + len};
    if (!j_eat(&j, '{')) return false;
    while (!j_eat(&j, '}') && j.p < j.end) {
        char key[24];
        if (!j_string(&j, key, sizeof key)) break;
        j_eat(&j, ':');
        if (strcmp(key, "games") || !j_eat(&j, '[')) { j_skip(&j); j_eat(&j, ','); continue; }
        while (j_eat(&j, '{')) {
            char gid[48] = "", gname[128] = "", k[16];
            while (!j_eat(&j, '}') && j.p < j.end) {
                if (!j_string(&j, k, sizeof k)) break;
                j_eat(&j, ':');
                if (!strcmp(k, "id")) j_string(&j, gid, sizeof gid) || (j_skip(&j), 0);
                else if (!strcmp(k, "name")) j_string(&j, gname, sizeof gname) || (j_skip(&j), 0);
                else j_skip(&j);
                j_eat(&j, ',');
            }
            j_eat(&j, ',');
            char letters[128];
            i32 gl = gdb_letters(gname, letters, sizeof letters);
            if (!gid[0] || gl < 2 || exact) continue;
            if (!strcmp(letters, want)) { snprintf(id, cap, "%s", gid); exact = true; }
            else if (!id[0] && (strstr(letters, want) || strstr(want, letters))) snprintf(id, cap, "%s", gid);
        }
        j_eat(&j, ']');
        j_eat(&j, ',');
    }
    return id[0] != 0;
}

// Whether a picture's address is https on one of the hosts game pictures come from. No other is fetched, so an
// answer can't send every player to another address.
static bool image_url_ok(const char *url)
{
    static const char *const hosts[] = {"cdn2.steamgriddb.com", "cdn.steamgriddb.com", "cdn.discordapp.com",
                                        "shared.steamstatic.com", "images.igdb.com", "cdn.modrinth.com",
                                        "media.forgecdn.net", "cdn.feed-the-beast.com", "apps.modpacks.ch"};
    if (strncmp(url, "https://", 8)) return false;
    const char *host = url + 8;
    size_t hl = strcspn(host, "/?#");
    if (!host[hl] || host[hl] != '/') return false;
    for (const char *h : hosts)
        if (strlen(h) == hl && !_strnicmp(host, h, hl)) return true;
    return false;
}

// From an answer's "art", the address of a game's icon, or of its hero (a wide picture with no title on it, else
// the cover sent in its place), with `from` where the service had it. Only an address image_url_ok allows. False if
// it has neither.
static bool art_pick_url(const char *json, i64 len, GameArt kind, char *url, i32 cap, char *from = 0, i32 from_cap = 0)
{
    url[0] = 0;
    if (from) from[0] = 0;
    const char *const kinds[2] = {kind == ART_ICON ? "icon" : "hero", kind == ART_ICON ? 0 : "cover"};
    for (const char *k : kinds) {
        char path[32];
        if (!k) break;
        snprintf(path, sizeof path, "art.%s.url", k);
        if (!json_path(json, len, path, url, cap) || !image_url_ok(url)) {
            url[0] = 0;
            continue;
        }
        snprintf(path, sizeof path, "art.%s.from", k);
        if (from) json_path(json, len, path, from, from_cap);
        return true;
    }
    return false;
}

// Whether a file is a picture by its first bytes: PNG, JPEG, GIF, WebP, or an icon (.ico, as SteamGridDB gives many
// icons), which WIC reads as it does the others
static bool is_image_file(const Path &file)
{
    u8 b[12] = {};
    FILE *f = _wfopen(file.s, L"rb");
    size_t n = f ? fread(b, 1, sizeof b, f) : 0;
    if (f) fclose(f);
    return (n >= 8 && !memcmp(b, "\x89PNG\r\n\x1a\n", 8)) || (n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) ||
           (n >= 6 && (!memcmp(b, "GIF87a", 6) || !memcmp(b, "GIF89a", 6))) ||
           (n >= 12 && !memcmp(b, "RIFF", 4) && !memcmp(b + 8, "WEBP", 4)) ||
           (n >= 6 && !memcmp(b, "\0\0\1\0", 4) && (b[4] || b[5]));
}

static u32 *wic_load(IWICImagingFactory *wic, const wchar_t *path, i32 *w, i32 *h); // library.cpp

// Whether a picture can be read to its end, so one cut short, or of a kind this PC can't show, is known before it
// takes another's place. True when WIC itself can't be had. Any thread.
static bool image_file_reads(const Path &file)
{
    HRESULT com = CoInitializeEx(0, COINIT_MULTITHREADED);
    IWICImagingFactory *wic = 0;
    bool reads = true;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, 0, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        i32 w = 0, h = 0;
        u32 *px = wic_load(wic, file.s, &w, &h);
        reads = px != 0;
        if (px) HeapFree(GetProcessHeap(), 0, px);
        wic->Release();
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return reads;
}

// Puts the picture in `got` in `out`'s place: 200. One that isn't a picture (is_image_file) or can't be read is 415,
// and `out` stays as it was; 0 when it couldn't be moved.
static u32 picture_keep(const Path &got, const Path &out)
{
    u32 status = is_image_file(got) && image_file_reads(got) ? 200 : 415;
    if (status == 200 && replace_file(got.s, out.s)) return 200;
    DeleteFileW(got.s);
    return status == 200 ? 0 : status;
}

// A picture fetched to a file, from an address image_url_ok allows. Returns the status (0 = not asked, or no
// answer), 415 for a 200 that picture_keep turns away. `out` changes only with a 200.
static u32 http_get_url(const char *url, const Path &out)
{
    if (!image_url_ok(url)) return 0;
    const char *host = url + 8, *slash = strchr(host, '/');
    wchar_t whost[128], wpath[1024];
    char h[128];
    snprintf(h, sizeof h, "%.*s", (int)(slash - host), host);
    utf8_to_wide(h, whost, COUNT(whost));
    utf8_to_wide(slash, wpath, COUNT(wpath));
    Path got = out;
    wcsncat(got.s, L".new", MAX_PATH - wcslen(got.s) - 1);
    u32 status = http_get(whost, wpath, L"", &got);
    if (status == 200) return picture_keep(got, out);
    DeleteFileW(got.s);
    return status;
}
static u32 (*g_picture_get)(const char *url, const Path &out) = http_get_url; // the tests put their own here

static bool file_older_than(const WIN32_FILE_ATTRIBUTE_DATA &fa, i64 seconds)
{
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    i64 age = (((i64)now.dwHighDateTime << 32 | now.dwLowDateTime) -
               ((i64)fa.ftLastWriteTime.dwHighDateTime << 32 | fa.ftLastWriteTime.dwLowDateTime)) / 10000000;
    return age > seconds;
}

// Writes text to a file through a .part, so a reader never sees half of it.
static bool write_whole(const Path &file, const char *text, i64 len)
{
    Path part = file;
    wcsncat(part.s, L".part", MAX_PATH - wcslen(part.s) - 1);
    FILE *f = _wfopen(part.s, L"wb");
    if (!f) return false;
    bool ok = fwrite(text, 1, (size_t)len, f) == (size_t)len;
    ok &= fclose(f) == 0;
    if (ok) ok = replace_file(part.s, file.s);
    if (!ok) DeleteFileW(part.s);
    return ok;
}

// Marks a file as written now: what is in it was just found to be still so.
static void touch_file(const Path &file)
{
    HANDLE h = CreateFileW(file.s, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
    if (h == INVALID_HANDLE_VALUE) return;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    SetFileTime(h, 0, 0, &now);
    CloseHandle(h);
}

// ---- SteamGridDB with the player's own key, for when the service is off

// SteamGridDB's answer to a GET of /api/v2<path>, in *body. Returns the status (0 = none, or no key).
static u32 sgdb_get(const char *path, char **body, i64 *len)
{
    if (!g_gamedb.sgdb_key[0] || !g_gamedb.online) return 0;
    wchar_t wpath[1024], header[128];
    char full[1024];
    snprintf(full, sizeof full, "/api/v2%s", path);
    utf8_to_wide(full, wpath, COUNT(wpath));
    swprintf(header, COUNT(header), L"Authorization: Bearer %hs\r\n", g_gamedb.sgdb_key);
    return http_get(L"www.steamgriddb.com", wpath, header, 0, body, len);
}

// SteamGridDB's search answer ({"data":[{"id":5,"name":"...","release_date":1500000000}]}) as the service gives
// it: {"games":[{"id":"s5","name":"...","year":2017}]}. Into out; false if it has no games list.
static bool sgdb_games(const char *json, i64 len, char *out, i32 cap)
{
    Json j = {json, json + len};
    if (!j_find(&j, "data") || !j_eat(&j, '[')) return false;
    i32 n = snprintf(out, cap, "{\"games\":[");
    bool first = true;
    while (j_eat(&j, '{') && n < cap - 300) {
        char name[128] = "", k[24];
        i64 id = 0, released = 0;
        while (!j_eat(&j, '}') && j.p < j.end) {
            if (!j_string(&j, k, sizeof k)) break;
            j_eat(&j, ':');
            j_ws(&j);
            if (!strcmp(k, "id")) id = _atoi64(j.p);
            else if (!strcmp(k, "release_date")) released = _atoi64(j.p);
            if (!strcmp(k, "name")) j_string(&j, name, sizeof name) || (j_skip(&j), 0);
            else j_skip(&j);
            j_eat(&j, ',');
        }
        j_eat(&j, ',');
        if (id <= 0 || !name[0]) continue;
        char esc[sizeof name * 6];
        json_escape(name, esc, sizeof esc);
        i32 year = released > 0 ? 1970 + (i32)(released / 31556952) : 0;
        n += snprintf(out + n, cap - n, "%s{\"id\":\"s%lld\",\"name\":\"%s\",\"year\":%d}", first ? "" : ",", id, esc, year);
        first = false;
    }
    snprintf(out + n, cap - n, "]}");
    return true;
}

// The first picture's address in a SteamGridDB list answer ({"data":[{"url":"...","thumb":"..."}]}): its `field`.
// "" if there is none.
static void sgdb_first_url(const char *json, i64 len, const char *field, char *url, i32 cap)
{
    char k[16];
    url[0] = 0;
    Json j = {json, json + len};
    if (!json || !j_find(&j, "data") || !j_eat(&j, '[') || !j_eat(&j, '{')) return;
    while (!j_eat(&j, '}') && j.p < j.end) {
        if (!j_string(&j, k, sizeof k)) break;
        j_eat(&j, ':');
        if (!strcmp(k, field)) j_string(&j, url, cap) || (j_skip(&j), 0);
        else j_skip(&j);
        j_eat(&j, ',');
    }
    if (strncmp(url, "https://", 8) || strchr(url, '"') || strchr(url, '\\')) url[0] = 0;
}

// What SteamGridDB has for a game, found by its Steam id, else by its name, in the shape of the service's answers:
// {"art":{"icon":{"url","from":"sgdb"}|null,"hero":..,"cover":..}}. Its icon (as a PNG: an icon itself may be an
// .ico of many sizes), its first hero, and only with no hero its first wide grid as the cover. Into a malloc'd *out;
// false if it couldn't be asked.
static bool sgdb_art_json(u32 steam, const char *name, char **out, i64 *out_len)
{
    char path[400], *text = 0, sid[24] = "";
    i64 tl = 0;
    u32 status = 404;
    if (steam) {
        snprintf(path, sizeof path, "/games/steam/%u", steam);
        status = sgdb_get(path, &text, &tl);
        char id[24];
        if (status == 200 && json_path(text, tl, "data.id", id, sizeof id) &&
            atoi(id) > 0) snprintf(sid, sizeof sid, "s%s", id);
        free(text);
        text = 0;
        if (status != 200 && status != 404) return false;
    }
    if (!sid[0] && name[0]) {
        char enc[400];
        url_encode(name, enc, sizeof enc);
        snprintf(path, sizeof path, "/search/autocomplete/%s", enc);
        status = sgdb_get(path, &text, &tl);
        if (status != 200 && status != 404) { free(text); return false; }
        static char games[8192];
        if (status == 200 && sgdb_games(text, tl, games, sizeof games))
            art_pick_search(games, (i64)strlen(games), name, sid, sizeof sid);
        free(text);
        text = 0;
    }
    char icon[512] = "", hero[512] = "", cover[512] = "";
    if (sid[0]) {
        static const char *const kinds[3][2] = {{"/icons/game/%s?nsfw=false&humor=false", "thumb"},
                                                {"/heroes/game/%s?nsfw=false&humor=false", "url"},
                                                {"/grids/game/%s?dimensions=920x430,460x215&nsfw=false&humor=false", "url"}};
        char *urls[3] = {icon, hero, cover};
        for (i32 i = 0; i < 3 && !(i == 2 && hero[0]); i++) {
            snprintf(path, sizeof path, kinds[i][0], sid + 1);
            status = sgdb_get(path, &text, &tl);
            if (status != 200 && status != 404) { free(text); return false; }
            if (status == 200) sgdb_first_url(text, tl, kinds[i][1], urls[i], 512);
            free(text);
            text = 0;
        }
    }
    i32 cap = 2048;
    *out = (char *)malloc(cap);
    if (!*out) return false;
    i32 n = snprintf(*out, cap, "{\"key\":\"%s\",\"art\":{\"icon\":", sid);
    n += icon[0] ? snprintf(*out + n, cap - n, "{\"url\":\"%s\",\"from\":\"sgdb\"}", icon) : snprintf(*out + n, cap - n, "null");
    for (i32 i = 1; i < 3; i++) {
        const char *u = i == 1 ? hero : cover;
        n += snprintf(*out + n, cap - n, ",\"%s\":", i == 1 ? "hero" : "cover");
        n += u[0] ? snprintf(*out + n, cap - n, "{\"url\":\"%s\",\"from\":\"sgdb\"}", u) : snprintf(*out + n, cap - n, "null");
    }
    n += snprintf(*out + n, cap - n, "}}");
    *out_len = n;
    return true;
}

// A search for a name: the service's, or with it off, SteamGridDB's with the player's own key. Returns the status
// (0: nothing to search with); the answer, as the service gives it, in *body. `typing`: the player is still typing
// it, so a 429 isn't waited out.
static u32 art_search(const char *q, char **body, i64 *len, bool typing = false)
{
    char enc[400], path[512];
    url_encode(q, enc, sizeof enc);
    if (g_gamedb.service[0]) {
        snprintf(path, sizeof path, "/v1/search?q=%s", enc);
        return art_service_get(path, body, len, 0, !typing);
    }
    if (!g_gamedb.sgdb_key[0]) return 0;
    char *text = 0;
    i64 tl = 0;
    snprintf(path, sizeof path, "/search/autocomplete/%s", enc);
    u32 status = sgdb_get(path, &text, &tl);
    if (status == 200) {
        i32 cap = 8192;
        *body = (char *)malloc(cap);
        if (*body && sgdb_games(text, tl, *body, cap)) *len = (i64)strlen(*body);
        else { free(*body); *body = 0; status = 0; }
    }
    free(text);
    return status;
}

// The games in a /v1/search answer, in its order: their names, years (0 = none), with `ids`
// their ids and with `icons` their icons' addresses ("" = none). How many.
static i32 art_search_list(const char *json, i64 len, char (*names)[128], i32 *years, i32 max, char (*ids)[48] = 0,
                           char (*icons)[256] = 0)
{
    i32 n = 0;
    Json j = {json, json + len};
    if (!j_eat(&j, '{')) return 0;
    while (!j_eat(&j, '}') && j.p < j.end) {
        char key[24];
        if (!j_string(&j, key, sizeof key)) break;
        j_eat(&j, ':');
        if (strcmp(key, "games") || !j_eat(&j, '[')) { j_skip(&j); j_eat(&j, ','); continue; }
        while (j_eat(&j, '{')) {
            char gname[128] = "", gid[48] = "", icon[256] = "", k[16];
            i32 year = 0;
            while (!j_eat(&j, '}') && j.p < j.end) {
                if (!j_string(&j, k, sizeof k)) break;
                j_eat(&j, ':');
                if (!strcmp(k, "name")) j_string(&j, gname, sizeof gname) || (j_skip(&j), 0);
                else if (!strcmp(k, "id")) j_string(&j, gid, sizeof gid) || (j_skip(&j), 0);
                else if (!strcmp(k, "icon")) j_string(&j, icon, sizeof icon) || (j_skip(&j), 0);
                else if (!strcmp(k, "year")) { j_ws(&j); year = atoi(j.p); j_skip(&j); }
                else j_skip(&j);
                j_eat(&j, ',');
            }
            j_eat(&j, ',');
            if (gname[0] && n < max) {
                snprintf(names[n], 128, "%s", gname);
                if (ids) snprintf(ids[n], 48, "%s", gid);
                if (icons) snprintf(icons[n], 256, "%s", image_url_ok(icon) ? icon : "");
                years[n++] = year > 0 ? year : 0;
            }
        }
        j_eat(&j, ']');
        j_eat(&j, ',');
    }
    return n;
}

// A search's icon for a key, kept (search_icons) or looked up (search_icon: false if none). Under the lock.
static void search_icon_put_locked(const char *key, const char *url)
{
    i32 at = -1;
    for (i32 i = 0; i < COUNT(g_gamedb.search_icons) && at < 0; i++)
        if (!strcmp(g_gamedb.search_icons[i].key, key)) at = i;
    if (at < 0) at = g_gamedb.search_icon_next++ % COUNT(g_gamedb.search_icons);
    str_set(g_gamedb.search_icons[at].key, key);
    str_set(g_gamedb.search_icons[at].url, url);
}

static bool search_icon(const char *key, char *url, i32 cap)
{
    url[0] = 0;
    AcquireSRWLockShared(&g_gamedb.lock);
    for (auto &si : g_gamedb.search_icons)
        if (key[0] && !strcmp(si.key, key)) snprintf(url, cap, "%s", si.url);
    ReleaseSRWLockShared(&g_gamedb.lock);
    return url[0] != 0;
}

// Looks for the name typed when naming an app (gamedb_find_online asked for it) on the art service. Search thread.
static void gamedb_fetch_find()
{
    char q[128];
    AcquireSRWLockShared(&g_gamedb.lock);
    bool same = !strcmp(g_gamedb.find_q, g_gamedb.found_q);
    snprintf(q, sizeof q, "%s", g_gamedb.find_q);
    ReleaseSRWLockShared(&g_gamedb.lock);
    if (same || !q[0]) return;
    char *body = 0;
    i64 len = 0;
    u32 status = g_gamedb.online ? art_search(q, &body, &len, true) : 0;
    static char names[8][128], ids[8][48], icons[8][256];
    i32 years[8], n = status == 200 && body ? art_search_list(body, len, names, years, 8, ids, icons) : 0;
    free(body);
    DEV_LOG("gamedb: art service search for \"%s\" answered %u, %d games", q, status, n);
    AcquireSRWLockExclusive(&g_gamedb.lock);
    for (i32 i = 0; i < n; i++) {
        gamedb_named_put_locked(names[i], ids[i]);
        if (ids[i][0] && icons[i][0]) search_icon_put_locked(ids[i], icons[i]);
    }
    snprintf(g_gamedb.found_q, sizeof g_gamedb.found_q, "%s", q);
    g_gamedb.found_count = n;
    for (i32 i = 0; i < n; i++) {
        snprintf(g_gamedb.found[i].name, sizeof g_gamedb.found[i].name, "%s", names[i]);
        g_gamedb.found[i].year = years[i];
    }
    ReleaseSRWLockExclusive(&g_gamedb.lock);
    Event e = {}; // the name box shows them now, not at its next input
    e.kind = EV_GAMEDB;
    e.a = GAMEDB_FOUND;
    event_post(e);
}

// Games the art service has by a name, for naming an app: asks for them (the worker looks while this is called
// again), and once it has them, copies them out. -1 = still looking, else how many (0 when it couldn't be asked).
// Main thread.
static i32 gamedb_find_online(const char *q, char (*names)[128], i32 *years, i32 max)
{
    if (!q[0] || !g_gamedb.online || (!g_gamedb.service[0] && !g_gamedb.sgdb_key[0]) || !g_gamedb.find_wake) return 0;
    i32 n = -1;
    bool ask = false;
    AcquireSRWLockExclusive(&g_gamedb.lock);
    if (strcmp(g_gamedb.find_q, q)) {
        snprintf(g_gamedb.find_q, sizeof g_gamedb.find_q, "%s", q);
        ask = true;
    }
    if (!strcmp(g_gamedb.found_q, q)) {
        n = 0;
        for (; n < g_gamedb.found_count && n < max; n++) {
            snprintf(names[n], 128, "%s", g_gamedb.found[n].name);
            years[n] = g_gamedb.found[n].year;
        }
    }
    ReleaseSRWLockExclusive(&g_gamedb.lock);
    if (ask) SetEvent(g_gamedb.find_wake);
    return n;
}

// Custom games: names typed in Change game rather than picked from the library's or the art service's games. Nothing
// looks up art or an icon for one. <config_dir>\custom_games.txt holds one name a line. Any thread.
static struct {
    SRWLOCK lock;
    char    names[256][64];
    i32     count;
    bool    loaded;
} g_custom_games = {SRWLOCK_INIT};

static void custom_games_load_locked()
{
    if (g_custom_games.loaded) return;
    g_custom_games.loaded = true;
    if (!g_app.paths.config_dir.s[0]) return;
    FILE *f = _wfopen(path_join(g_app.paths.config_dir, L"custom_games.txt").s, L"rb");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof line, f) && g_custom_games.count < COUNT(g_custom_games.names)) {
        char *t = trim(line);
        if (*t) str_set(g_custom_games.names[g_custom_games.count++], t);
    }
    fclose(f);
}

static i32 custom_games_find_locked(const char *name)
{
    for (i32 i = 0; i < g_custom_games.count; i++)
        if (!_stricmp(g_custom_games.names[i], name)) return i;
    return -1;
}

static bool game_is_custom(const char *name)
{
    AcquireSRWLockExclusive(&g_custom_games.lock);
    custom_games_load_locked();
    bool found = custom_games_find_locked(name) >= 0;
    ReleaseSRWLockExclusive(&g_custom_games.lock);
    return found;
}

// Marks a name a custom game, or not.
static void game_set_custom(const char *name, bool custom)
{
    AcquireSRWLockExclusive(&g_custom_games.lock);
    custom_games_load_locked();
    i32 at = custom_games_find_locked(name);
    bool change = custom != (at >= 0) && (!custom || g_custom_games.count < COUNT(g_custom_games.names));
    if (change) {
        if (custom) str_set(g_custom_games.names[g_custom_games.count++], name);
        else {
            memmove(&g_custom_games.names[at], &g_custom_games.names[at + 1],
                    (g_custom_games.count - at - 1) * sizeof g_custom_games.names[0]);
            g_custom_games.count--;
        }
        if (g_app.paths.config_dir.s[0]) {
            Path file = path_join(g_app.paths.config_dir, L"custom_games.txt");
            if (FILE *f = file_new(file)) {
                for (i32 i = 0; i < g_custom_games.count; i++) fprintf(f, "%s\r\n", g_custom_games.names[i]);
                file_new_done(f, file);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_custom_games.lock);
    if (change) log_line("games: %s is %s", name, custom ? "a custom game" : "not a custom game");
}

// Minecraft's modpacks: the names a running Minecraft was named as (gamedb_name_app), so their art can fall back to
// Minecraft's. <local>\packs.txt holds one a line, outside the cache as it can't be made again; a pack's icon from its
// launcher (mc_pack_icon) is kept in the cache's Game art as pack-<hash of its name's letters>.png, by its name, so it
// stays whatever the service calls it later. Any thread.
static struct {
    SRWLOCK lock;
    char    names[128][128];
    i32     count;
    bool    loaded;
    u64     iconed[128]; // the packs whose icon was looked for this run, by the hash of their letters
    i32     iconed_count;
} g_packs = {SRWLOCK_INIT};

static Path gamedb_packs_file() { return path_join(g_app.paths.local_dir, L"packs.txt"); }

static void packs_load_locked()
{
    if (g_packs.loaded || !g_app.paths.local_dir.s[0]) return;
    g_packs.loaded = true;
    FILE *f = _wfopen(gamedb_packs_file().s, L"rb");
    if (!f) return;
    char line[160];
    while (fgets(line, sizeof line, f) && g_packs.count < COUNT(g_packs.names)) {
        char *t = trim(line);
        if (*t) str_set(g_packs.names[g_packs.count++], t);
    }
    fclose(f);
}

// Where a pack's own icon is kept, by its name; false for a name with fewer than 2 letters
static bool gamedb_pack_icon_file(const char *name, Path *out)
{
    char letters[128];
    i32 n = gdb_letters(name, letters, sizeof letters);
    if (n < 2) return false;
    wchar_t file[64];
    swprintf(file, COUNT(file), L"pack-%016llx.png", (unsigned long long)fnv64(letters, n));
    *out = path_join(gamedb_art_dir(), file);
    return true;
}

static bool gamedb_is_pack(const char *name)
{
    if (!name[0]) return false;
    AcquireSRWLockExclusive(&g_packs.lock);
    packs_load_locked();
    bool found = false;
    for (i32 i = 0; i < g_packs.count && !found; i++) found = !_stricmp(g_packs.names[i], name);
    ReleaseSRWLockExclusive(&g_packs.lock);
    return found;
}

// A running Minecraft was named as the modpack `name`: it is kept as one, and its launcher's icon for it, once a
// run, copied beside the art. Main thread.
static void gamedb_pack_seen(const char *name, const char *cmd, const char *found)
{
    char letters[128];
    i32 n = gdb_letters(name, letters, sizeof letters);
    if (n < 2) return;
    u64 h = fnv64(letters, n);
    AcquireSRWLockExclusive(&g_packs.lock);
    packs_load_locked();
    bool listed = false, iconed = false;
    for (i32 i = 0; i < g_packs.count && !listed; i++) listed = !_stricmp(g_packs.names[i], name);
    for (i32 i = 0; i < g_packs.iconed_count && !iconed; i++) iconed = g_packs.iconed[i] == h;
    if (!listed && g_packs.count < COUNT(g_packs.names)) {
        str_set(g_packs.names[g_packs.count++], name);
        FILE *f = _wfopen(gamedb_packs_file().s, L"ab");
        if (f) {
            fprintf(f, "%s\r\n", name);
            fclose(f);
        }
        log_line("games: %s is a Minecraft modpack", name);
    }
    if (!iconed && g_packs.iconed_count < COUNT(g_packs.iconed)) g_packs.iconed[g_packs.iconed_count++] = h;
    ReleaseSRWLockExclusive(&g_packs.lock);
    Path from = {}, to = {};
    if (iconed || !cmd[0] || !mc_pack_icon(cmd, found, &from) || !gamedb_pack_icon_file(name, &to)) return;
    if (!CopyFileW(from.s, to.s, FALSE)) return;
    cache_touch(to); // the copy has the launcher's date; the unused sweep goes by when it was copied
    log_line("games: %s has its launcher's icon", name);
}

// A game by its name, for its art. With the service on: by the service's key for it (gamedb_key_for). With it
// off: Discord's list's entry. Else one made up from the name, whose art a search finds. None for a custom game.
static bool gamedb_for_art(const char *name, GameInfo *out)
{
    if (game_is_custom(name)) return false;
    bool listed = gamedb_by_name(name, out);
    char key[48];
    if (g_gamedb.service[0] && gamedb_key_for(name, key, sizeof key)) {
        if (!listed) {
            *out = {};
            str_set(out->name, name);
        }
        str_set(out->key, key);
        key_file_id(key, out->id, sizeof out->id);
        return true;
    }
    if (listed) return true;
    AcquireSRWLockShared(&g_gamedb.lock);
    bool loaded = g_gamedb.index != 0;
    ReleaseSRWLockShared(&g_gamedb.lock);
    if (!loaded) return false; // it may be in the list once the list is there
    char letters[128];
    i32 n = gdb_letters(name, letters, sizeof letters);
    if (n < 2) return false;
    *out = {};
    snprintf(out->id, sizeof out->id, "n%016llx", (unsigned long long)fnv64(letters, n));
    str_set(out->name, name);
    return true;
}

// The player picked the game `name` by hand (from the games list or a search): its key is kept (picked_put), and an
// answer kept from before that said it has no pictures is dropped, so they are asked for now rather than up to
// art_json_days later. Main thread.
static void gamedb_game_picked(const char *name)
{
    // The search the pick came from has the newest key: a pick from a new search replaces the one kept
    char key[48], letters[128];
    if (gdb_letters(name, letters, sizeof letters) > 0 &&
        (gamedb_named_key(letters, key, sizeof key) || gamedb_key_for(name, key, sizeof key)))
        picked_put(name, key);
    GameInfo g;
    if (!gamedb_for_art(name, &g)) return;
    Path json = gamedb_art_json(g.id);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(json.s, GetFileExInfoStandard, &fa) && !fa.nFileSizeHigh && fa.nFileSizeLow <= 2 &&
        DeleteFileW(json.s))
        log_line("games: %s was picked: its pictures are asked for again", name);
}

// ---------------------------------------------------------------------------------------------------------------
// Art. A picture that is there is used; one that isn't is asked for and arrives later (GAMEDB_ART). Where a game's
// pictures are is looked at again after a day (a week with the service off), and a picture whose address changed is
// fetched again; GAMEDB_ART with b = 1 then says the game called `text` has a new one.

// How long where a game's pictures are is trusted before it is asked about again.
static i64 art_json_days() { return g_gamedb.service[0] ? 1 : 7; }

// Where a game's icon or cover is in the queue of art asked for, or -1. Under the lock.
static i32 gamedb_want_at(const char *id, GameArt kind)
{
    for (i32 i = 0; i < g_gamedb.want_count; i++)
        if (g_gamedb.want[i].kind == kind && !strcmp(g_gamedb.want[i].id, id)) return i;
    return -1;
}

// The games kept as having no pictures ("{}") that were asked about again this run. Each is asked again once a run,
// however lately it was asked, so a game the service has learned of since gets its art without waiting a day.
// With `mark`, `id` has just been asked. True if it was asked this run, and for every game once the list is full, so
// none is asked again on every look. Any thread.
static struct { SRWLOCK lock; char ids[256][48]; i32 count; } g_art_retried = {SRWLOCK_INIT};
static bool art_retried(const char *id, bool mark)
{
    AcquireSRWLockExclusive(&g_art_retried.lock);
    bool found = false;
    for (i32 i = 0; i < g_art_retried.count && !found; i++) found = !strcmp(g_art_retried.ids[i], id);
    if (!found && g_art_retried.count >= COUNT(g_art_retried.ids)) found = true;
    else if (!found && mark) str_set(g_art_retried.ids[g_art_retried.count++], id);
    ReleaseSRWLockExclusive(&g_art_retried.lock);
    return found;
}

// Whether where a game's pictures are says it has none, and wasn't asked again this run (art_retried)
static bool art_none_unretried(const char *id, const WIN32_FILE_ATTRIBUTE_DATA &fj)
{
    return !fj.nFileSizeHigh && fj.nFileSizeLow == 2 && !art_retried(id, false);
}

// Whether a game's picture is settled: its .url file was written since where its pictures are was last asked
// about, and that was lately.
static bool art_settled(const char *id, GameArt kind)
{
    WIN32_FILE_ATTRIBUTE_DATA fu, fj;
    if (!GetFileAttributesExW(gamedb_art_file(id, kind, L".url").s, GetFileExInfoStandard, &fu) ||
        !GetFileAttributesExW(gamedb_art_json(id).s, GetFileExInfoStandard, &fj))
        return false;
    return CompareFileTime(&fu.ftLastWriteTime, &fj.ftLastWriteTime) >= 0 &&
           !file_older_than(fj, art_json_days() * 24 * 3600) && !art_none_unretried(id, fj);
}

// Where a game's icon or hero is: true if there is a picture. One not settled (art_settled) is asked for; while
// it comes, one there from before is shown, and with none there *coming is set.
static bool gamedb_art_own(const GameInfo &g, GameArt kind, Path *out, bool *coming)
{
    if (coming) *coming = false;
    const char *hash = kind == ART_ICON ? g.icon : g.cover;
    if (!hash[0] && !g_gamedb.service[0] && !g_gamedb.sgdb_key[0]) return false; // nowhere to get one
    *out = gamedb_art_file(g.id, kind);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    bool have = GetFileAttributesExW(out->s, GetFileExInfoStandard, &fa) && fa.nFileSizeLow > 0;
    if (!g_gamedb.online || art_settled(g.id, kind)) return have;
    // The newest ask goes first, being what is on screen now; one asked again moves to the front, and when the
    // queue is full the oldest gives way. (The worker fetches want[0].)
    AcquireSRWLockExclusive(&g_gamedb.lock);
    i32 at = gamedb_want_at(g.id, kind);
    if (at < 0) at = g_gamedb.want_count < COUNT(g_gamedb.want) ? g_gamedb.want_count++ : g_gamedb.want_count - 1;
    memmove(&g_gamedb.want[1], &g_gamedb.want[0], at * sizeof g_gamedb.want[0]);
    auto &w = g_gamedb.want[0];
    str_set(w.id, g.id);
    str_set(w.key, g.key);
    str_set(w.hash, hash);
    str_set(w.name, g.name);
    w.steam = g.steam;
    w.kind = kind;
    w.paced = false;
    w.quiet = have;
    ReleaseSRWLockExclusive(&g_gamedb.lock);
    SetEvent(g_gamedb.wake);
    if (coming) *coming = !have;
    return have;
}

// gamedb_art_own, for any game. A Minecraft modpack (gamedb_is_pack) shows its launcher's icon before any other, and
// one with no picture of its own, once that is settled, Minecraft's.
static bool gamedb_art(const GameInfo &g, GameArt kind, Path *out, bool *coming = 0)
{
    if (coming) *coming = false;
    bool pack = gamedb_is_pack(g.name);
    if (pack && kind == ART_ICON && gamedb_pack_icon_file(g.name, out) &&
        GetFileAttributesW(out->s) != INVALID_FILE_ATTRIBUTES)
        return true;
    bool wait = false;
    if (gamedb_art_own(g, kind, out, &wait)) return true;
    if (coming) *coming = wait;
    GameInfo m;
    if (!pack || wait || !gamedb_for_art("Minecraft", &m)) return false;
    bool have = gamedb_art_own(m, kind, out, &wait);
    if (coming) *coming = wait;
    return have;
}

static bool art_emoji(const char *text, i64 len, char *out, i32 cap);

// Whether a new answer about a game has another emoji than the one kept from before: a new one, or none where there
// was one. A game's first answer (no old one) changes nothing.
static bool art_emoji_differs(const char *old, i64 old_len, const char *text, i64 len)
{
    if (!old) return false;
    char was[64], now[64];
    art_emoji(old, old_len, was, sizeof was);
    art_emoji(text, len, now, sizeof now);
    return strcmp(was, now) != 0;
}

// Says the game called `name` has another emoji now (GAMEDB_EMOJI): its links' pages are written again with it.
static void art_emoji_post(const char *name)
{
    Event e = {};
    e.kind = EV_GAMEDB;
    e.a = GAMEDB_EMOJI;
    str_set(e.text, name);
    event_post(e);
}

// Asks where a game's pictures are, into art\<id>-art.json, unless that was done lately. With the service on: by
// its key (/v1/art), or for one known only by its name, by a search; with it off, of SteamGridDB with the player's
// own key, and with no key "{}" (Discord's own pictures are all there is). True if the file is there to read, old
// or new. *paced: it needs the service, which has been asked enough for now, so nothing was asked. An answer with
// another emoji than the file had is told on (art_emoji_post).
static bool art_json_fetch(const char *id, const char *key, const char *name, u32 steam, bool *paced)
{
    *paced = false;
    Path file = gamedb_art_json(id);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    bool there = GetFileAttributesExW(file.s, GetFileExInfoStandard, &fa) != 0;
    bool none = there && art_none_unretried(id, fa);
    if (there && !none && !file_older_than(fa, art_json_days() * 24 * 3600)) return true;
    if (!g_gamedb.online) return there;
    // Marked as asked again when this is done, not as it starts: until the answer is in, the "{}" from before isn't
    // settled, so a picture looked for meanwhile is asked for too and shows when it comes
    struct Asked {
        const char *id;
        ~Asked() { if (id) art_retried(id, true); }
    } asked = {};
    char *body = 0;
    i64 len = 0;
    if (!g_gamedb.service[0]) {
        if (none) asked.id = id;
        bool ok = g_gamedb.sgdb_key[0] ? sgdb_art_json(steam, name, &body, &len) : (body = _strdup("{}")) != 0;
        if (ok && body && !g_gamedb.sgdb_key[0]) len = 2;
        if (ok) write_whole(file, body, len);
        free(body);
        return ok || there;
    }
    if (art_service_paced()) {
        *paced = true;
        return there;
    }
    if (none) asked.id = id;
    char k[48];
    snprintf(k, sizeof k, "%s", key);
    if (!k[0]) {
        // Known only by its name: what the service finds by it ("someapp.exe" is looked for without the ".exe")
        char q[128];
        snprintf(q, sizeof q, "%s", name);
        size_t ql = strlen(q);
        if (ql > 4 && !_stricmp(q + ql - 4, ".exe")) q[ql - 4] = 0;
        u32 status = art_search(q, &body, &len);
        bool found = status == 200 && art_pick_search(body, len, q, k, sizeof k);
        free(body);
        body = 0;
        if (status != 200) return there;
        if (!found) return write_whole(file, "{}", 2);
    }
    char path[128], etag[64] = "";
    snprintf(path, sizeof path, "/v1/art/%s", k);
    i64 ol = 0;
    char *old = there ? read_file(file.s, &ol) : 0;
    if (old && !json_path(old, ol, "v", etag, sizeof etag)) etag[0] = 0;
    u32 status = art_service_get(path, &body, &len, 0, true, etag);
    // A key the service doesn't know has no pictures: kept as "{}" like any answer, so it isn't asked again until
    // art_json_days have gone by
    if (status == 404) {
        free(body);
        free(old);
        return write_whole(file, "{}", 2);
    }
    bool ok = status == 304 || (status == 200 && body && write_whole(file, body, len));
    if (status == 304) touch_file(file);
    else if (ok && art_emoji_differs(old, ol, body, len)) art_emoji_post(name);
    free(old);
    if (!ok) DEV_LOG("gamedb: art for %s answered %u", k, status);
    free(body);
    return ok || there;
}

// Makes a game's icon or cover the one where its pictures are says (art_json_fetch first): fetched when its
// address changed, removed when there is none. One that is gone or can't be read leaves the picture there was, with
// its address, so the new one is tried again the next time where the pictures are is asked about. Discord's own
// picture with the service off and no other. An icon a search gave (search_icon) is used while where the game's
// pictures are hasn't been asked.
// *replaced: a picture that was there was swapped for another. False if it couldn't be settled now (offline, or
// the picture didn't come); *paced when it waits its turn for the service.
static bool art_settle(const char *id, const char *key, const char *name, const char *hash, u32 steam, GameArt kind,
                       bool *replaced, bool *paced)
{
    *replaced = false;
    *paced = false;
    Path json = gamedb_art_json(id), pic = gamedb_art_file(id, kind), side = gamedb_art_file(id, kind, L".url");
    char url[512] = "", was[512] = "";
    bool searched = kind == ART_ICON && g_gamedb.service[0] && GetFileAttributesW(json.s) == INVALID_FILE_ATTRIBUTES &&
                    search_icon(key, url, sizeof url);
    if (!searched && !art_json_fetch(id, key, name, steam, paced)) return false;
    i64 jl = 0, sl = 0;
    char *text = searched ? 0 : read_file(json.s, &jl);
    if (!searched && !art_pick_url(text ? text : "", text ? jl : 0, kind, url, sizeof url) && hash[0] &&
        !g_gamedb.service[0])
        snprintf(url, sizeof url, "https://cdn.discordapp.com/app-icons/%s/%s.png?size=%d", id, hash,
                 kind == ART_ICON ? 128 : 512);
    free(text);
    char *s = read_file(side.s, &sl);
    if (s) snprintf(was, sizeof was, "%.*s", (int)(sl < (i64)sizeof was - 1 ? sl : sizeof was - 1), s);
    free(s);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    bool have = GetFileAttributesExW(pic.s, GetFileExInfoStandard, &fa) && fa.nFileSizeLow > 0;
    const char *now = url[0] ? url : "none";
    if (strcmp(was, now) || (url[0] && !have)) {
        u32 status = url[0] ? g_picture_get(url, pic) : 200;
        if (status == 404 || status == 410 || status == 415) {
            log_line("gamedb: the %s for %s can't be used (%u)%s", kind == ART_ICON ? "icon" : "hero", id, status,
                     have ? ": the one there stays" : "");
            const char *of = have ? was : now;
            return write_whole(side, of, (i64)strlen(of));
        }
        if (status != 200) return false;
        if (!url[0]) DeleteFileW(pic.s);
        *replaced = have;
        DEV_LOG("gamedb: %s for %s %s", kind == ART_ICON ? "icon" : "hero", id, url[0] ? "fetched" : "none");
    }
    return write_whole(side, now, (i64)strlen(now));
}

// The game's SteamGridDB icon as a file, for a shared clip's page: its icon, when the service (or SteamGridDB itself,
// with the service off) had that from SteamGridDB or by hand. Waits on the network; not for the UI thread. False if
// there is none or it couldn't be had now.
static bool gamedb_sgdb_icon(const char *name, Path *out)
{
    GameInfo g;
    if (!name || !name[0] || !gamedb_for_art(name, &g)) return false;
    bool replaced, paced;
    if (!art_settled(g.id, ART_ICON) && !art_settle(g.id, g.key, g.name, "", g.steam, ART_ICON, &replaced, &paced))
        return false;
    i64 len = 0;
    char *text = read_file(gamedb_art_json(g.id).s, &len), url[512], from[16];
    bool sgdb = text && art_pick_url(text, len, ART_ICON, url, sizeof url, from, sizeof from) &&
                (!strcmp(from, "sgdb") || !strcmp(from, "override"));
    free(text);
    *out = gamedb_art_file(g.id, ART_ICON);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    return sgdb && GetFileAttributesExW(out->s, GetFileExInfoStandard, &fa) && fa.nFileSizeLow > 0;
}

// Fetches the art asked for, newest first. One that needs the service while it has been asked enough for now
// waits, and those after it go ahead. False if some is left for later.
static bool gamedb_fetch_art()
{
    for (;;) {
        bool paced = art_service_paced();
        AcquireSRWLockExclusive(&g_gamedb.lock);
        i32 at = 0;
        while (at < g_gamedb.want_count && paced && g_gamedb.want[at].paced) at++;
        bool none = at == g_gamedb.want_count, done = !g_gamedb.want_count;
        auto w = none ? g_gamedb.want[0] : g_gamedb.want[at];
        ReleaseSRWLockExclusive(&g_gamedb.lock);
        if (none) return done;

        bool replaced = false, wait = false;
        bool ok = art_settle(w.id, w.key, w.name, w.hash, w.steam, w.kind, &replaced, &wait);
        AcquireSRWLockExclusive(&g_gamedb.lock);
        i32 i = gamedb_want_at(w.id, w.kind); // asks made meanwhile went in front of it
        if (i >= 0 && wait) g_gamedb.want[i].paced = true;
        else if (i >= 0) {
            memmove(&g_gamedb.want[i], &g_gamedb.want[i + 1], (g_gamedb.want_count - i - 1) * sizeof g_gamedb.want[0]);
            g_gamedb.want_count--;
        }
        ReleaseSRWLockExclusive(&g_gamedb.lock);
        // Nothing new to show, or it didn't come: what waits for it is tried again on the next GAMEDB event
        if (g_gamedb.stop) return true;
        if (wait || !ok || (w.quiet && !replaced)) continue;
        Event e = {};
        e.kind = EV_GAMEDB;
        e.a = GAMEDB_ART;
        e.b = replaced;
        str_set(e.text, w.name);
        event_post(e);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Lookups (gamedb_lookup): each answer is kept in lookups\<hash>.json and asked again after a day, with its "v" as
// If-None-Match. When the service can't be asked, the answer from before is used. A game's key and the addresses
// of its pictures go where gamedb_for_art and art_settle look for them.

// The parts of a lookup's answer. False if it isn't one.
static bool lookup_parse(const char *text, i64 len, LookAnswer *ans)
{
    *ans = {};
    char conf[16];
    if (!json_path(text, len, "matched_by", ans->how, sizeof ans->how) && !strstr(text, "\"game\"")) return false;
    json_path(text, len, "game.name", ans->name, sizeof ans->name);
    json_path(text, len, "game.key", ans->key, sizeof ans->key);
    if (json_path(text, len, "confidence", conf, sizeof conf)) ans->confidence = (f32)atof(conf);
    char type[16];
    ans->software = json_path(text, len, "steam_type", type, sizeof type) && !strcmp(type, "software");
    char flag[8];
    ans->launcher = json_path(text, len, "launcher", flag, sizeof flag) && !strcmp(flag, "true");
    ans->not_game = !strcmp(ans->how, "not_game");
    Json j = {text, text + len};
    // At most 20 asks, each one ask_arg_ok allows; the rest go unanswered
    if (j_find(&j, "ask_args") && j_eat(&j, '[')) {
        i32 n = 0, asks = 0;
        while (!j_eat(&j, ']') && j.p < j.end) {
            char one[128];
            if (!j_string(&j, one, sizeof one)) { j_skip(&j); j_eat(&j, ','); continue; }
            if (ask_arg_ok(one) && asks < 20 && n + (i32)strlen(one) + 2 < (i32)sizeof ans->ask_args && ++asks)
                n += snprintf(ans->ask_args + n, sizeof ans->ask_args - n, "%s%s", n ? "\n" : "", one);
            j_eat(&j, ',');
        }
    }
    return true;
}

// A Discord custom emoji as a message writes it: "<:name:id>", or "<a:name:id>" for an animated one; the name 2 to
// 32 letters, digits or _.
static bool emoji_ok(const char *e)
{
    if (!e || e[0] != '<') return false;
    const char *p = e + 1;
    if (*p == 'a') p++;
    if (*p++ != ':') return false;
    i32 n = 0;
    while (isalnum((u8)*p) || *p == '_') p++, n++;
    if (n < 2 || n > 32 || *p++ != ':') return false;
    n = 0;
    while (*p >= '0' && *p <= '9') p++, n++;
    return n >= 1 && n <= 20 && p[0] == '>' && !p[1];
}

// An answer's "emoji" (a lookup's, /v1/art's or the art file's) into out when it is one (emoji_ok); "" and false
// for null or none.
static bool art_emoji(const char *text, i64 len, char *out, i32 cap)
{
    char e[64];
    out[0] = 0;
    if (!json_path(text, len, "emoji", e, sizeof e) || !emoji_ok(e)) return false;
    snprintf(out, cap, "%s", e);
    return true;
}

// Where an answer's "art" is in its text. False if it has none.
static bool answer_art(const char *text, i64 len, const char **art, i64 *art_len)
{
    Json j = {text, text + len};
    if (!j_find(&j, "art") || j.p >= j.end || *j.p != '{') return false;
    *art = j.p;
    j_skip(&j);
    *art_len = j.p - *art;
    return true;
}

// A lookup's answer about a game: its key for the name, where its pictures are and its emoji, as
// {"key","art","emoji"} (no "v": that is the lookup's, not /v1/art's). GAMEDB_ART (b = 1) when those changed, so
// what shows them looks again, and GAMEDB_EMOJI when the emoji did.
static void lookup_keep_art(const char *text, i64 len, const LookAnswer &ans)
{
    const char *art;
    i64 al;
    if (!ans.key[0] || !ans.name[0] || !answer_art(text, len, &art, &al)) return;
    AcquireSRWLockExclusive(&g_gamedb.lock);
    gamedb_named_put_locked(ans.name, ans.key);
    ReleaseSRWLockExclusive(&g_gamedb.lock);
    char id[48];
    key_file_id(ans.key, id, sizeof id);
    Path file = gamedb_art_json(id);
    i64 ol = 0, oal = 0;
    const char *oart;
    char *old = read_file(file.s, &ol), emoji[64], was[64] = "";
    art_emoji(text, len, emoji, sizeof emoji);
    if (old) art_emoji(old, ol, was, sizeof was);
    bool had = old != 0, same = old && answer_art(old, ol, &oart, &oal) && oal == al && !memcmp(oart, art, (size_t)al) &&
                               !strcmp(was, emoji);
    bool new_emoji = art_emoji_differs(old, ol, text, len);
    free(old);
    if (same) {
        touch_file(file);
        return;
    }
    static char keep[16384];
    i32 n = snprintf(keep, sizeof keep, "{\"key\":");
    mc_put(keep, sizeof keep, &n, ans.key);
    if (n + al + 100 >= (i64)sizeof keep) return;
    n += snprintf(keep + n, sizeof keep - n, ",\"art\":%.*s,\"emoji\":", (int)al, art);
    if (emoji[0]) n += snprintf(keep + n, sizeof keep - n, "\"%s\"}", emoji);
    else n += snprintf(keep + n, sizeof keep - n, "null}");
    write_whole(file, keep, n);
    if (!had) return;
    if (new_emoji) art_emoji_post(ans.name);
    Event e = {};
    e.kind = EV_GAMEDB;
    e.a = GAMEDB_ART;
    e.b = 1;
    str_set(e.text, ans.name);
    event_post(e);
}

// The keys of the games looked up before, from lookups\, so their art is found by name from the start.
static void lookups_load()
{
    Path dir = path_join(gamedb_dir(), L"lookups");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(path_join(dir, L"*.json").s, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        i64 len = 0;
        char *text = fd.nFileSizeLow < 256 * 1024 ? read_file(path_join(dir, fd.cFileName).s, &len) : 0;
        LookAnswer ans;
        if (text && lookup_parse(text, len, &ans) && ans.key[0] && ans.name[0]) {
            AcquireSRWLockExclusive(&g_gamedb.lock);
            gamedb_named_put_locked(ans.name, ans.key);
            ReleaseSRWLockExclusive(&g_gamedb.lock);
        }
        free(text);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// The cache's unused sweep (cache.cpp): game art, lookups and public files written before `older_than` (a FILETIME)
// are deleted, but never the art or lookup of a game whose art id is in `keep`. Returns how many went. Any thread.
static i32 gamedb_sweep(const char (*keep)[48], i32 n, u64 older_than)
{
    auto kept = [&](const char *id) {
        for (i32 i = 0; i < n; i++)
            if (!strcmp(keep[i], id)) return true;
        return false;
    };
    i32 gone = 0;
    // Game art: <id>-icon.png, <id>-art.jpg, <id>-art.json, each picture's .url, grid-* covers, pack-* icons,
    // Grey\<id>.grey
    cache_walk(gamedb_art_dir(), [&](const Path &p, const WIN32_FIND_DATAW &fd) {
        if (cache_ft(fd.ftLastWriteTime) >= older_than) return;
        char name[MAX_PATH * 3];
        wide_to_utf8(fd.cFileName, name, sizeof name);
        static const char *const ends[] = {"-icon.png.url", "-art.jpg.url", "-icon.png", "-art.jpg", "-art.json",
                                           ".grey"};
        size_t len = strlen(name);
        for (const char *end : ends) {
            size_t el = strlen(end);
            if (len > el && !_stricmp(name + len - el, end)) {
                name[len - el] = 0;
                break;
            }
        }
        if (!kept(name) && DeleteFileW(p.s)) gone++;
    });
    // Lookups: kept for a game whose answer names one of `keep`
    cache_walk(path_join(gamedb_dir(), L"lookups"), [&](const Path &p, const WIN32_FIND_DATAW &fd) {
        if (cache_ft(fd.ftLastWriteTime) >= older_than) return;
        i64 len = 0;
        char *text = fd.nFileSizeLow < 256 * 1024 && !fd.nFileSizeHigh ? read_file(p.s, &len) : 0;
        LookAnswer ans;
        char id[48] = "";
        if (text && lookup_parse(text, len, &ans) && ans.key[0]) key_file_id(ans.key, id, sizeof id);
        free(text);
        if (!(id[0] && kept(id)) && DeleteFileW(p.s)) gone++;
    });
    // The public files, fetched again when asked for
    cache_walk(path_join(gamedb_dir(), L"g"), [&](const Path &p, const WIN32_FIND_DATAW &fd) {
        if (cache_ft(fd.ftLastWriteTime) < older_than && DeleteFileW(p.s)) gone++;
    });
    return gone;
}

// ---------------------------------------------------------------------------------------------------------------
// The service's public files: GET /g/<nnn>.json, unsigned, {"<name>": entry} for the exe names in it (static_name).
// An entry is one of
//   a whole answer, as a lookup gives it: the exe is that game wherever it is, with nothing else to tell
//   {"ask":["folder","args"]}: the service tells it by its folders and/or its command line, so a lookup asks it,
//     sending every clue (the list only says which ones it matches on)
// A name with no entry is one only a lookup can tell too. Each file is kept in gamedb\g\ and checked again when it
// is a day old, with its ETag; one the service has none for is kept as {}.

// An exe's name as the public files have it: lower case (Windows' lower case, which covers accented letters),
// with no spaces, '-' or '_', in UTF-8, and its file's number: FNV-1a of its UTF-16 units, mod 4096. -1 for no
// name.
static i32 static_name(const char *exe, char *out, i32 cap)
{
    wchar_t w[128], q[128];
    utf8_to_wide(exe, w, COUNT(w));
    CharLowerBuffW(w, (DWORD)wcslen(w));
    i32 n = 0;
    for (const wchar_t *c = w; *c && n < COUNT(q) - 1; c++)
        if (*c != L' ' && *c != L'-' && *c != L'_') q[n++] = *c;
    q[n] = 0;
    u32 h = 0x811c9dc5;
    for (i32 i = 0; i < n; i++) h = (h ^ q[i]) * 0x01000193;
    wide_to_utf8(q, out, cap);
    return n ? (i32)(h % 4096) : -1;
}

static Path static_file(i32 shard, const wchar_t *ext)
{
    wchar_t name[32];
    swprintf(name, COUNT(name), L"g\\%03x%s", shard, ext);
    return path_join(gamedb_dir(), name);
}

// An answer from the public files, kept as a lookup's is (lookup_keep_art), once a run for each.
static void static_keep(const char *text, i64 len, const LookAnswer &ans)
{
    static u64 kept[64];
    static i32 next;
    u64 h = fnv64(text, (size_t)len);
    for (u64 k : kept)
        if (k == h) return;
    kept[next++ % COUNT(kept)] = h;
    lookup_keep_art(text, len, ans);
}

// What the public files say about an exe: STATIC_ANSWER with *ans, STATIC_LOOKUP when only a lookup can tell,
// STATIC_WAIT while its file is being fetched. A file a day old is used while it is checked again. Main thread.
static StaticKind static_lookup(const char *exe, LookAnswer *ans)
{
    *ans = {};
    char name[256];
    i32 shard = static_name(exe, name, sizeof name);
    if (shard < 0) return STATIC_LOOKUP;
    Path file = static_file(shard, L".json");
    WIN32_FILE_ATTRIBUTE_DATA fa;
    bool have = GetFileAttributesExW(file.s, GetFileExInfoStandard, &fa) != 0;
    u32 now = (u32)(GetTickCount64() / 1000) + 1, tried = g_gamedb.shard_tried[shard];
    if ((!have || file_older_than(fa, 24 * 3600)) && !g_gamedb.shard_want[shard] && (!tried || now - tried > 600)) {
        AcquireSRWLockExclusive(&g_gamedb.lock);
        g_gamedb.shard_want[shard] = 1;
        g_gamedb.shard_tried[shard] = tried = now;
        ReleaseSRWLockExclusive(&g_gamedb.lock);
        SetEvent(g_gamedb.wake);
    }
    if (!have) return g_gamedb.shard_want[shard] ? STATIC_WAIT : STATIC_LOOKUP;
    i64 len = 0;
    char *text = read_file(file.s, &len);
    if (!text) return STATIC_LOOKUP;
    const char *e = 0;
    i64 el = 0;
    Json j = {text, text + len};
    if (j_eat(&j, '{')) {
        while (!j_eat(&j, '}') && j.p < j.end) {
            char key[256];
            if (!j_string(&j, key, sizeof key)) break;
            j_eat(&j, ':');
            j_ws(&j);
            const char *v = j.p;
            j_skip(&j);
            if (!strcmp(key, name)) {
                e = v;
                el = j.p - v;
                break;
            }
            j_eat(&j, ',');
        }
    }
    StaticKind kind = STATIC_LOOKUP;
    if (e && *e == '{') {
        Json g = {e, e + el};
        if (!j_find(&g, "ask") && lookup_parse(e, el, ans) && ans->key[0]) {
            static_keep(e, el, *ans);
            kind = STATIC_ANSWER;
        }
    }
    if (kind != STATIC_ANSWER) *ans = {};
    free(text);
    return kind;
}

// Fetches the public files static_lookup wants, each with the ETag it came with. GAMEDB_RESOLVED when one is new
// or changed, or couldn't be had, so the apps waiting for it are named.
static void gamedb_fetch_shards()
{
    for (i32 i = 0; i < COUNT(g_gamedb.shard_want) && !g_gamedb.stop; i++) {
        if (!g_gamedb.shard_want[i]) continue;
        Path file = static_file(i, L".json"), tag = static_file(i, L".etag");
        bool have = GetFileAttributesW(file.s) != INVALID_FILE_ATTRIBUTES;
        u32 status = 0;
        if (g_gamedb.service[0]) {
            char etag[128] = "", got[128] = "";
            i64 tl = 0;
            char *t = have ? read_file(tag.s, &tl) : 0;
            if (t && tl > 0 && tl < (i64)sizeof etag && !strpbrk(t, "\r\n")) snprintf(etag, sizeof etag, "%s", t);
            free(t);
            wchar_t host[128], path[32], header[200] = L"";
            utf8_to_wide(g_gamedb.service, host, COUNT(host));
            swprintf(path, COUNT(path), L"/g/%03x.json", i);
            if (etag[0]) swprintf(header, COUNT(header), L"If-None-Match: %hs\r\n", etag);
            status = http_get(host, path, header, &file, 0, 0, 0, got, sizeof got);
            if (status == 200) {
                if (got[0]) write_whole(tag, got, (i64)strlen(got));
                else DeleteFileW(tag.s);
            } else if (status == 304) {
                touch_file(file);
            } else if (status == 404) { // no exe name of the service's is in it
                write_whole(file, "{}", 2);
                DeleteFileW(tag.s);
            }
            DEV_LOG("gamedb: public file %03x answered %u", i, status);
        }
        AcquireSRWLockExclusive(&g_gamedb.lock);
        g_gamedb.shard_want[i] = 0;
        ReleaseSRWLockExclusive(&g_gamedb.lock);
        if (status == 304 || (have && status != 200 && status != 404)) continue;
        Event e = {};
        e.kind = EV_GAMEDB;
        e.a = GAMEDB_RESOLVED;
        event_post(e);
    }
}

// Sends what gamedb_lookup was given. False if some are left for later, the service having been asked enough for
// now.
static bool gamedb_fetch_looks()
{
    for (;;) {
        AcquireSRWLockExclusive(&g_gamedb.lock);
        i32 at = -1;
        for (i32 i = 0; i < COUNT(g_gamedb.looks) && at < 0; i++)
            if (g_gamedb.looks[i].body && !g_gamedb.looks[i].answered) at = i;
        u64 hash = at >= 0 ? g_gamedb.looks[at].hash : 0;
        bool pick = at >= 0 && g_gamedb.looks[at].pick;
        const char *body = at >= 0 ? g_gamedb.looks[at].body : 0; // its slot isn't reused while it has a body
        ReleaseSRWLockExclusive(&g_gamedb.lock);
        if (at < 0) return true;
        if (!g_gamedb.service[0]) { // turned off meanwhile: nothing is sent
            AcquireSRWLockExclusive(&g_gamedb.lock);
            auto &q = g_gamedb.looks[at];
            q.answered = true;
            q.ans.failed = true;
            free(q.body);
            q.body = 0;
            ReleaseSRWLockExclusive(&g_gamedb.lock);
            continue;
        }
        if (art_service_paced()) return false;

        LookAnswer ans = {};
        if (pick) {
            u32 status = art_service_get("/v1/pick", 0, 0, body);
            DEV_LOG("gamedb: service pick answered %u", status);
        } else {
            wchar_t fname[64];
            swprintf(fname, COUNT(fname), L"lookups\\%016llx.json", (unsigned long long)hash);
            Path file = path_join(gamedb_dir(), fname);
            WIN32_FILE_ATTRIBUTE_DATA fa;
            i64 len = 0, new_len = 0;
            char *text = GetFileAttributesExW(file.s, GetFileExInfoStandard, &fa) ? read_file(file.s, &len) : 0;
            u32 status = 304;
            if (!text || file_older_than(fa, 24 * 3600)) {
                char etag[64] = "", *got = 0;
                if (text && !json_path(text, len, "v", etag, sizeof etag)) etag[0] = 0;
                status = art_service_get("/v1/lookup", &got, &new_len, body, true, etag);
                if (status == 200 && got) {
                    free(text);
                    text = got;
                    len = new_len;
                    write_whole(file, text, len);
                } else {
                    free(got);
                    if (status == 304) touch_file(file);
                    else DEV_LOG("gamedb: service lookup answered %u%s", status, text ? "; using the answer from before" : "");
                }
            }
            if (!text || !lookup_parse(text, len, &ans)) ans.failed = true;
            else lookup_keep_art(text, len, ans);
            if (ans.name[0]) DEV_LOG("gamedb: lookup %016llx is %s (%s %.2f)", (unsigned long long)hash, ans.name, ans.how, ans.confidence);
            else DEV_LOG("gamedb: lookup %016llx is %s", (unsigned long long)hash, ans.ask_args[0] ? "a shared exe" : "none");
            free(text);
        }
        AcquireSRWLockExclusive(&g_gamedb.lock);
        auto &q = g_gamedb.looks[at];
        q.ans = ans;
        q.answered = true;
        free(q.body);
        q.body = 0;
        ReleaseSRWLockExclusive(&g_gamedb.lock);
        if (g_gamedb.stop) return true;
        if (pick) continue;
        Event e = {};
        e.kind = EV_GAMEDB;
        e.a = GAMEDB_RESOLVED;
        event_post(e);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// The worker: load what is on disk, fetch the list if there is none or it is a day old, then look up games and
// fetch art as asked. Until the first-run setup is finished or skipped nothing is fetched (gamedb_may_go_online).

static void gamedb_publish(GameIndex *ix)
{
    if (!ix) return;
    AcquireSRWLockExclusive(&g_gamedb.lock);
    GameIndex *old = g_gamedb.index;
    g_gamedb.index = ix;
    ReleaseSRWLockExclusive(&g_gamedb.lock);
    gamedb_free(old);
    Event e = {};
    e.kind = EV_GAMEDB;
    e.a = GAMEDB_LOADED;
    e.b = ix->row_count;
    event_post(e);
}

// ---------------------------------------------------------------------------------------------------------------
// Game emojis: what a Discord card puts before the game's name. Only some games have one: the service says which
// in a lookup's and /v1/art's "emoji" (null for none), kept with where the game's pictures are.

// The game's emoji for Discord cards into out ("" and false for none). Asks the service where the game's pictures
// are when that wasn't asked lately: waits on the network, not for the UI thread.
static bool gamedb_emoji(const char *name, char *out, i32 cap)
{
    out[0] = 0;
    GameInfo g;
    if (!g_gamedb.service[0] || !name || !name[0] || !gamedb_for_art(name, &g)) return false;
    bool paced;
    if (!art_json_fetch(g.id, g.key, g.name, g.steam, &paced)) return false;
    i64 len = 0;
    char *text = read_file(gamedb_art_json(g.id).s, &len);
    bool ok = text && art_emoji(text, len, out, cap);
    free(text);
    return ok;
}

static DWORD WINAPI gamedb_thread(void *)
{
    gamedb_dirs_make();
    Path dir = gamedb_dir(), json = path_join(dir, L"detectable.json"), tsv = path_join(dir, L"games.tsv");
    lookups_load();
    gamedb_publish(gamedb_load(tsv));
    WIN32_FILE_ATTRIBUTE_DATA fa;
    bool have = GetFileAttributesExW(tsv.s, GetFileExInfoStandard, &fa) != 0;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    i64 age = have ? (((i64)now.dwHighDateTime << 32 | now.dwLowDateTime) - ((i64)fa.ftLastWriteTime.dwHighDateTime << 32 | fa.ftLastWriteTime.dwLowDateTime)) / 10000000 : 0;
    bool fetch = !have || age > 24 * 3600;
    while (!g_gamedb.stop) {
        if (g_gamedb.online && fetch) {
            fetch = false;
            if (http_get_file(L"discord.com", L"/api/v10/applications/detectable", json)) {
                i32 n = gamedb_convert(json, tsv);
                log_line("games list fetched: %d games", n);
                if (n) gamedb_publish(gamedb_load(tsv));
            } else if (!g_gamedb.stop) {
                log_line("games list: couldn't fetch it%s", have ? "; using the one from before" : "");
            }
        }
        gamedb_fetch_shards();
        bool done = gamedb_fetch_looks();
        done &= gamedb_fetch_art();
        // some waiting their turn: look again soon
        WaitForSingleObject(g_gamedb.wake, done ? 3600 * 1000 : 2000);
    }
    return 0;
}

// The searches a player types, apart from the worker, so they never wait behind art.
static DWORD WINAPI gamedb_find_thread(void *)
{
    gamedb_dirs_make();
    while (!g_gamedb.stop) {
        gamedb_fetch_find();
        WaitForSingleObject(g_gamedb.find_wake, INFINITE);
    }
    return 0;
}

// Whether a service host is on this PC: 127.0.0.1, localhost or [::1], with or without a scheme and a port.
static bool service_host_local(const char *host)
{
    const char *h = host;
    if (!_strnicmp(h, "http://", 7)) h += 7;
    else if (!_strnicmp(h, "https://", 8)) h += 8;
    size_t n = h[0] == '[' ? strcspn(h, "]") + 1 : strcspn(h, ":/");
    return (n == 9 && (!_strnicmp(h, "127.0.0.1", 9) || !_strnicmp(h, "localhost", 9))) ||
           (n == 5 && !strncmp(h, "[::1]", 5));
}

// Sets one host and key pair: `want`, or none with "", signed with the key service_key_for picks; a host with no key
// to sign with counts as none. A test copy only ever uses a service on this PC, whatever its settings say. Workers
// read the host without a lock, so the key and the host are written in behind an empty first byte and the first byte
// goes in last.
static void service_set(char (&service)[128], char (&service_key)[72], const char *want, const char *own)
{
    if (want[0] && is_test_copy() && !service_host_local(want)) {
        log_line("service: a test copy never uses %s, only a service on this PC", want);
        want = "";
    }
    const char *key = service_key_for(want, own);
    const char *host = key[0] ? want : "";
    bool same = !strcmp(service, host) && !strcmp(service_key, key);
    if (!same) {
        service[0] = 0;
        MemoryBarrier();
        str_set(service_key, key);
    }
    if (same || !host[0]) return;
    snprintf(service + 1, sizeof service - 1, "%s", host + 1);
    MemoryBarrier();
    service[0] = host[0];
}

// Points the lookups and reports at another service host, or at none with "" (game detection off), while they run.
// Share raw file keeps a service either way: the same host, or Rekodr's own with detection off, as it sends nothing
// about games.
static void gamedb_set_service(const char *want)
{
    char own[72];
    service_key_get(own, sizeof own);
    service_set(g_gamedb.service, g_gamedb.service_key, want, own);
    service_set(g_gamedb.raw_service, g_gamedb.raw_service_key, want[0] ? want : ART_SERVICE_HOST, own);
    SecureZeroMemory(own, sizeof own);
}

// Whether game lookups may fetch anything: "Look up games online" is on, and the first-run setup was finished or skipped.
static bool gamedb_may_go_online(const Config &c) { return c.setup_done && c.game_lookup; }

// Lets the workers fetch, if they may. From online_begin (setup.cpp).
static void gamedb_go_online()
{
    g_gamedb.online = gamedb_may_go_online(g_app.config);
    if (g_gamedb.online && g_gamedb.wake) SetEvent(g_gamedb.wake);
}

// Starts the workers on what is on this PC; gamedb_go_online lets them fetch.
static void gamedb_start()
{
    gamedb_set_service(g_app.config.art_service.s);
    str_set(g_gamedb.sgdb_key, g_app.config.sgdb_key);
    g_gamedb.wake = CreateEventW(0, FALSE, FALSE, 0);
    g_gamedb.thread = thread_start(gamedb_thread, 0);
    g_gamedb.find_wake = CreateEventW(0, FALSE, FALSE, 0);
    g_gamedb.find_thread = thread_start(gamedb_find_thread, 0);
}

static void gamedb_stop()
{
    if (!g_gamedb.thread) return;
    InterlockedExchange(&g_gamedb.stop, 1);
    SetEvent(g_gamedb.wake);
    SetEvent(g_gamedb.find_wake);
    WaitForSingleObject(g_gamedb.thread, 3000);
    WaitForSingleObject(g_gamedb.find_thread, 3000);
}
