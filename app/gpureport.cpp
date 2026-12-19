// gpureport.cpp: one GPU report a run, the first time recording takes a two-GPU or fallback path: on a PC with more
// than one GPU, on a monitor that isn't on the first GPU, or after an encoder gave way. What it holds, and the same
// in one log line: each GPU with its driver and monitors (sysinfo_gpus), the GPU the recorded monitor is on, the
// encoder used and why (as set, or picked), whether one gave way and why, the capture method, the frame rate made
// against the one set and the frames Rekodr lost over its first minute of play (QualityPace's late, quality.cpp),
// and whether the first save after it opens and holds video. Nothing of the screen. Sent as a "gpu" report
// (report_send) while gpu_report_allowed; logged either way.

static const u64 GPU_REPORT_WAIT_MS = 60000;  // the first minute after recording started
static const u64 GPU_REPORT_LATEST_MS = 300000; // sent then without a save, if none came

static struct {
    bool armed, done;        // a path worth reporting is in use; the report went (or was logged) this run
    bool gave_way;           // an encoder gave way
    u64  started;            // GetTickCount64 when recording started (the run reported on)
    i32  gpu;                // the DXGI adapter of the recorded monitor, plus 1 when it isn't the first; 0 the first
    char encoder[64], setting[32], capture[8];
    char why[400];           // REC_CPU_FALLBACK's reason
    i64  wall_ms, frames, lost;  // REC_PACE windows over the first minute
    volatile LONG save;      // the first save after it: 0 none yet, 1 opens with video, -1 doesn't, 2 being looked at
    bool have_gpus;          // `gpus` holds the run's one look at each GPU
    char gpus[sizeof g_sysinfo.gpus];
} g_gpur;

// The look at each GPU, taken once a run: started if none is under way, kept here when done. Options' buttons use
// the same look and then let it go, so the report keeps its own copy and never asks for another.
static void gpu_report_look()
{
    if (g_gpur.have_gpus) return;
    if (g_sysinfo.state == SYSINFO_DONE) {
        str_set(g_gpur.gpus, g_sysinfo.gpus);
        g_gpur.have_gpus = true;
    } else {
        sysinfo_start();
    }
}

// GPUs Windows lists (sysinfo_gpus' "GPU n:" lines), 0 before the look is done. Windows' software renderer, which
// every PC lists, isn't one.
static i32 gpu_report_gpus()
{
    if (!g_gpur.have_gpus) return 0;
    i32 n = 0;
    for (const char *p = g_gpur.gpus; *p;) {
        const char *e = strchr(p, '\n');
        i32 len = e ? (i32)(e - p) : (i32)strlen(p);
        static const char soft[] = ", Windows' software renderer";
        bool is_soft = len >= (i32)sizeof soft - 1 && !memcmp(p + len - (sizeof soft - 1), soft, sizeof soft - 1);
        if (!strncmp(p, "GPU ", 4) && !is_soft) n++;
        p += len + (e ? 1 : 0);
    }
    return n;
}

// REC_STARTED: the encoder, run, capture, the recorded monitor's GPU and the encoder setting
static void gpu_report_started(const char *encoder, const char *capture, i32 gpu, const char *setting, bool gave_way)
{
    if (g_gpur.done) return;
    str_set(g_gpur.encoder, encoder);
    str_set(g_gpur.capture, capture);
    str_set(g_gpur.setting, setting);
    g_gpur.gpu = gpu;
    g_gpur.gave_way |= gave_way;
    g_gpur.started = GetTickCount64();
    g_gpur.wall_ms = g_gpur.frames = g_gpur.lost = 0;
    gpu_report_look();
    if (gpu > 0 || g_gpur.gave_way) g_gpur.armed = true;
}

// REC_CPU_FALLBACK: why an encoder gave way
static void gpu_report_fallback(const char *why)
{
    if (g_gpur.done) return;
    str_set(g_gpur.why, why);
    g_gpur.gave_way = g_gpur.armed = true;
}

// REC_PACE: a 10 s window of play, "wall_ms|video_ms|frames|drops|late"
static void gpu_report_pace(const char *text)
{
    if (g_gpur.done || !g_gpur.started || GetTickCount64() - g_gpur.started > GPU_REPORT_WAIT_MS) return;
    i64 wall, video, frames, drops, late;
    if (sscanf(text, "%lld|%lld|%lld|%lld|%lld", &wall, &video, &frames, &drops, &late) != 5) return;
    g_gpur.wall_ms += wall, g_gpur.frames += frames, g_gpur.lost += late;
}

// Opens the saved file (a Path, freed here), on a pool thread
static DWORD WINAPI gpu_report_save_work(void *arg)
{
    Path *p = (Path *)arg;
    static MediaProbe probe; // one look at a time: gpu_report_saved starts none while save isn't 0
    char err[128];
    bool video = false;
    if (media_probe(*p, &probe, err, sizeof err) && probe.duration > 0)
        for (i32 i = 0; i < probe.stream_count; i++) video |= probe.streams[i].type == 'v';
    free(p);
    InterlockedExchange(&g_gpur.save, video ? 1 : -1);
    return 0;
}

// A clip or session saved: the first after recording started, looked at once, off the window's thread
static void gpu_report_saved(const char *path8)
{
    if (g_gpur.done || !g_gpur.started || g_gpur.save) return;
    Path *p = (Path *)calloc(1, sizeof(Path));
    if (!p) return;
    utf8_to_wide(path8, p->s, COUNT(p->s));
    g_gpur.save = 2;
    if (!QueueUserWorkItem(gpu_report_save_work, p, WT_EXECUTELONGFUNCTION)) {
        free(p);
        g_gpur.save = 0; // the next save is looked at instead
    }
}

// The report's fields (the inside of a JSON object) and its log line
static void gpu_report_text(char *json, i32 json_cap, char *line, i32 line_cap)
{
    const Config &c = g_app.config;
    i32 target = c.fps;
    f64 fps = g_gpur.wall_ms > 0 ? g_gpur.frames * 1000.0 / g_gpur.wall_ms : -1;
    LONG saved = g_gpur.save;
    const char *save = saved == 1 ? "opens with video" : saved < 0 ? "doesn't open" : "none yet";
    char gpus[sizeof g_gpur.gpus], gpus_json[sizeof g_gpur.gpus * 2];
    str_set(gpus, g_gpur.gpus);
    i32 k = 0;
    for (const char *s = gpus; *s && k < (i32)sizeof gpus_json - 3; s++) { // one string, lines joined by "; "
        if (*s == '\n') {
            if (s[1] && k < (i32)sizeof gpus_json - 3) gpus_json[k++] = ';', gpus_json[k++] = ' ';
        } else if (*s == '"' || *s == '\\') {
            gpus_json[k++] = '\\', gpus_json[k++] = *s;
        } else if ((u8)*s >= 32) {
            gpus_json[k++] = *s;
        }
    }
    gpus_json[k] = 0;
    char why[sizeof g_gpur.why * 2];
    k = 0;
    for (const char *s = g_gpur.why; *s && k < (i32)sizeof why - 3; s++) {
        if (*s == '"' || *s == '\\') why[k++] = '\\';
        if ((u8)*s >= 32) why[k++] = *s;
    }
    why[k] = 0;
    snprintf(json, json_cap,
             "\"tag\":\"multi-GPU\",\"gpus\":\"%s\",\"gpu_count\":%d,\"monitor_gpu\":%d,\"encoder\":\"%s\","
             "\"encoder_setting\":\"%s\",\"gave_way\":%s,\"gave_way_why\":\"%s\",\"capture\":\"%s\",\"fps\":%.1f,"
             "\"fps_target\":%d,\"lost\":%lld,\"play_s\":%lld,\"first_save\":\"%s\"",
             gpus_json, gpu_report_gpus(), g_gpur.gpu > 0 ? g_gpur.gpu - 1 : 0, g_gpur.encoder, g_gpur.setting,
             g_gpur.gave_way ? "true" : "false", why, g_gpur.capture, fps, target, g_gpur.lost,
             g_gpur.wall_ms / 1000, save);
    snprintf(line, line_cap,
             "gpu report: %d GPU%s, the recorded monitor on GPU %d, encoder %s (%s)%s%s, capture %s, %.1f of %d fps "
             "and %lld lost over %lld s of play, first save %s",
             gpu_report_gpus(), gpu_report_gpus() == 1 ? "" : "s", g_gpur.gpu > 0 ? g_gpur.gpu - 1 : 0,
             g_gpur.encoder, g_gpur.setting[0] && strcmp(g_gpur.setting, "auto") ? "as set" : "picked",
             g_gpur.gave_way ? ", one gave way: " : "", g_gpur.gave_way ? (g_gpur.why[0] ? g_gpur.why : "?") : "",
             g_gpur.capture, fps, target, g_gpur.lost, g_gpur.wall_ms / 1000, save);
}

// Whether the player allows it: "Send crash reports" on, and "Look up games online", which holds every report off
static bool gpu_report_allowed(const Config &c) { return c.send_crashes && c.game_lookup; }

// Each second (telemetry_tick): armed by a two-GPU PC too once its GPUs are known; sent a minute in, once the first
// save is looked at, or after GPU_REPORT_LATEST_MS without one
static void gpu_report_tick()
{
    if (g_gpur.done || !g_gpur.started) return;
    gpu_report_look();
    if (!g_gpur.armed && gpu_report_gpus() >= 2) g_gpur.armed = true;
    if (!g_gpur.armed || !g_gpur.have_gpus) return;
    u64 age = GetTickCount64() - g_gpur.started;
    bool looked = g_gpur.save == 1 || g_gpur.save < 0;
    if (age < GPU_REPORT_WAIT_MS || (!looked && age < GPU_REPORT_LATEST_MS)) return;
    g_gpur.done = true;
    static char json[4096], line[1024];
    gpu_report_text(json, sizeof json, line, sizeof line);
    log_line("%s", line);
    if (gpu_report_allowed(g_app.config) && !report_send("gpu", json, false)) log_line("gpu report: not sent now");
}
