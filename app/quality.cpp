// quality.cpp: which recording settings are more than this PC keeps up with, and why, for the amber lines in
// Options > Recording: frames the recorder actually lost while games were played, and estimates from the
// hardware. Nothing is blocked; the player decides.
//
// The limits are rough rates, in pixels a second (height * 16/9 * height * fps):
// - the CPU encoder (x264 at its fast presets) does about 12 million per logical processor, a third of that for
//   HEVC and AV1
// - a GPU encoder keeps up to about 4K at 60 (500 million); the slow presets (P6, P7) to about 1440p at 60
// - the buffer on a spinning disk is kept under 160 Mbps, so a game loading from it still has room

enum QualityRow { Q_RES, Q_FPS, Q_BITRATE, Q_DESKTOP_BITRATE, Q_ENCODER, Q_PRESET, Q_COUNT };

struct QualityHw {
    i32  mon_h, mon_hz; // the recorded monitor; 0 = unknown
    i32  threads;       // logical processors
    i32  vendor;        // the encoder that records (Vendor), -1 = not known yet
    bool hdd;           // the buffer is on a spinning disk
    i32  lost_pct;      // frames lost in the last 10 minutes of play (quality_lost), -1 = not enough measured
};

// What the recorder measured while a game was played, one 10 s window each (recorder.cpp REC_PACE), with the game
// (its exe). The newest windows are kept, for this run only. A frame is lost only when its slot passed while the
// capture thread was still at work on the frame before (late). Frames dropped for coming twice in one slot,
// repeats while the picture stood still or the game drew fewer frames, and video behind real time after a still
// stretch or a restart lose nothing.
struct QualityPace { i64 wall_ms, video_ms, frames, drops, late; char game[64]; };
static QualityPace g_pace[256];
static i32 g_pace_count, g_pace_next;
static const i64 QUALITY_SPAN_MS = 10 * 60 * 1000; // the play the warning looks at
static const i32 QUALITY_LOST_PCT = 3; // shown from this many percent lost

// A window from the recorder while `game` was played: "wall_ms|video_ms|frames|drops|late".
static void quality_pace(const char *game, const char *text)
{
    QualityPace p = {};
    if (sscanf(text, "%lld|%lld|%lld|%lld|%lld", &p.wall_ms, &p.video_ms, &p.frames, &p.drops, &p.late) != 5 ||
        p.wall_ms <= 0)
        return;
    str_set(p.game, game);
    g_pace[g_pace_next] = p;
    g_pace_next = (g_pace_next + 1) % COUNT(g_pace);
    if (g_pace_count < COUNT(g_pace)) g_pace_count++;
}

// The percent of frames lost over the last 10 minutes of play of the game played last, -1 below a minute of it.
static i32 quality_lost()
{
    if (!g_pace_count) return -1;
    i32 newest = (g_pace_next + COUNT(g_pace) - 1) % COUNT(g_pace);
    const char *game = g_pace[newest].game;
    i64 wall = 0, frames = 0, late = 0;
    for (i32 k = 0; k < g_pace_count && wall < QUALITY_SPAN_MS; k++) {
        const QualityPace &p = g_pace[(newest - k + COUNT(g_pace)) % COUNT(g_pace)];
        if (strcmp(p.game, game)) continue;
        wall += p.wall_ms;
        frames += p.frames;
        late += p.late;
    }
    if (wall < 60000) return -1;
    return frames > 0 ? (i32)((f64)late / frames * 100 + 0.5) : 0;
}

struct QualityWarn { char why[Q_COUNT][96]; };

static const i32 QUALITY_HEIGHTS[] = {2160, 1440, 1080, 900, 720};
static const i32 QUALITY_FPS[] = {240, 165, 144, 120, 60, 30};
static const f32 QUALITY_HDD_MBPS = 160;

static f64 quality_px(i32 h, i32 fps) { return (f64)h * h * 16 / 9 * fps; }

// The pixel rate the encoder keeps up with, 0 = no limit known.
static f64 quality_budget(const Config &c, const QualityHw &hw)
{
    if (hw.vendor < 0) return 0;
    if (hw.vendor == VENDOR_CPU) {
        f64 per = strcmp(c.codec.s, "h264") ? 4e6 : 12e6;
        return per * (hw.threads > 0 ? hw.threads : 4);
    }
    return preset_step(c.preset.s) >= 5 ? quality_px(1440, 60) : quality_px(2160, 60);
}

static void quality_check(const Config &c, const QualityHw &hw, QualityWarn *w)
{
    *w = {};
    i32 h = c.height > 0 ? c.height : hw.mon_h;
    if (hw.mon_h > 0 && h > hw.mon_h) h = hw.mon_h;
    i32 fps = c.fps;
    if (hw.mon_hz > 0 && fps > hw.mon_hz) {
        snprintf(w->why[Q_FPS], sizeof w->why[Q_FPS], "This monitor shows %d Hz: recorded at %d fps", hw.mon_hz, hw.mon_hz);
        fps = hw.mon_hz;
    }

    // Too many pixels a second for the encoder: name the most that keeps up at the other setting
    f64 budget = quality_budget(c, hw);
    if (h > 0 && budget > 0 && quality_px(h, fps) > budget) {
        const char *who = hw.vendor == VENDOR_CPU ? "the CPU" : "this encoder";
        i32 ok_h = 0, ok_fps = 0;
        for (i32 i = 0; i < COUNT(QUALITY_HEIGHTS) && !ok_h; i++)
            if (QUALITY_HEIGHTS[i] < h && quality_px(QUALITY_HEIGHTS[i], fps) <= budget) ok_h = QUALITY_HEIGHTS[i];
        for (i32 i = 0; i < COUNT(QUALITY_FPS) && !ok_fps; i++)
            if (QUALITY_FPS[i] < fps && quality_px(h, QUALITY_FPS[i]) <= budget) ok_fps = QUALITY_FPS[i];
        if (ok_h) snprintf(w->why[Q_RES], sizeof w->why[Q_RES], "Too much for %s at %d fps: %dp keeps up", who, fps, ok_h);
        else snprintf(w->why[Q_RES], sizeof w->why[Q_RES], "Too much for %s at %d fps", who, fps);
        if (ok_fps) snprintf(w->why[Q_FPS], sizeof w->why[Q_FPS], "Too much for %s at %dp: %d fps keeps up", who, h, ok_fps);
        else snprintf(w->why[Q_FPS], sizeof w->why[Q_FPS], "Too much for %s at %dp", who, h);
        if (hw.vendor == VENDOR_CPU) snprintf(w->why[Q_ENCODER], sizeof w->why[Q_ENCODER], "The CPU encoder costs game frames at %dp %d fps", h, fps);
        else if (preset_step(c.preset.s) >= 5 && quality_px(h, fps) <= quality_px(2160, 60))
            snprintf(w->why[Q_PRESET], sizeof w->why[Q_PRESET], "Slow at %dp %d fps: P5 or faster keeps up", h, fps);
    }

    // What happened on this PC wins over the estimate
    if (hw.lost_pct >= QUALITY_LOST_PCT)
        snprintf(w->why[Q_FPS], sizeof w->why[Q_FPS], "Lost %d%% of frames in the last 10 min of play", hw.lost_pct);

    if (hw.hdd) {
        if (c.bitrate_mbps > QUALITY_HDD_MBPS)
            snprintf(w->why[Q_BITRATE], sizeof w->why[Q_BITRATE], "The buffer is on a hard disk: %g Mbps or less", QUALITY_HDD_MBPS);
        if (c.desktop_bitrate_mbps > QUALITY_HDD_MBPS)
            snprintf(w->why[Q_DESKTOP_BITRATE], sizeof w->why[Q_DESKTOP_BITRATE], "The buffer is on a hard disk: %g Mbps or less", QUALITY_HDD_MBPS);
    }
}

// What kind of drive a letter is, as Windows' storage driver says: its bus (NVMe, SATA, USB, SD) and whether it has a
// seek penalty (a spinning disk). A USB or SD drive, or one Windows calls removable, is removable whatever is in it.
enum DriveKind : u8 { DRIVE_KIND_UNKNOWN, DRIVE_KIND_NVME, DRIVE_KIND_SATA_SSD, DRIVE_KIND_SSD, DRIVE_KIND_HDD,
                      DRIVE_KIND_REMOVABLE, DRIVE_KIND_NETWORK };
static DriveKind drive_kind(wchar_t letter)
{
    wchar_t root[] = {letter, L':', L'\\', 0};
    UINT type = GetDriveTypeW(root);
    if (type == DRIVE_REMOTE) return DRIVE_KIND_NETWORK;
    wchar_t dev[] = {L'\\', L'\\', L'.', L'\\', letter, L':', 0};
    HANDLE hd = CreateFileW(dev, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
    bool removable = type == DRIVE_REMOVABLE;
    if (hd == INVALID_HANDLE_VALUE) return removable ? DRIVE_KIND_REMOVABLE : DRIVE_KIND_UNKNOWN;
    STORAGE_PROPERTY_QUERY q = {};
    q.PropertyId = StorageDeviceProperty;
    q.QueryType = PropertyStandardQuery;
    union {
        STORAGE_DEVICE_DESCRIPTOR d;
        u8 bytes[1024];
    } dev_desc = {};
    DWORD got = 0;
    STORAGE_BUS_TYPE bus = BusTypeUnknown;
    if (DeviceIoControl(hd, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &dev_desc, sizeof dev_desc, &got, 0) &&
        got >= offsetof(STORAGE_DEVICE_DESCRIPTOR, RawPropertiesLength)) {
        bus = dev_desc.d.BusType;
        removable |= dev_desc.d.RemovableMedia != 0;
    }
    q.PropertyId = StorageDeviceSeekPenaltyProperty;
    DEVICE_SEEK_PENALTY_DESCRIPTOR seek = {};
    i32 penalty = -1;
    if (DeviceIoControl(hd, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &seek, sizeof seek, &got, 0) && got >= sizeof seek)
        penalty = seek.IncursSeekPenalty ? 1 : 0;
    CloseHandle(hd);
    if (removable || bus == BusTypeUsb || bus == BusTypeSd || bus == BusTypeMmc) return DRIVE_KIND_REMOVABLE;
    if (bus == BusTypeNvme) return DRIVE_KIND_NVME; // NVMe is always solid state
    if (penalty == 0) return bus == BusTypeSata ? DRIVE_KIND_SATA_SSD : DRIVE_KIND_SSD;
    return penalty == 1 ? DRIVE_KIND_HDD : DRIVE_KIND_UNKNOWN;
}

// Is the drive holding dir a spinning disk? False when it can't be told.
static bool quality_drive_hdd(const wchar_t *dir)
{
    return dir[0] && dir[1] == L':' && drive_kind(dir[0]) == DRIVE_KIND_HDD;
}
