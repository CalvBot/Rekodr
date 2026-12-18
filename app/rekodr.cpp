// rekodr: the whole program, built as one translation unit; build.ps1 links it with vendor.obj (vendor.cpp).
// See docs/SPEC.md for what it does and how it's put together.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define UNICODE
#include <windows.h>
#include <winioctl.h>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <dbghelp.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_4.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wincodec.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <wincred.h>
#include <sddl.h>
#include <dpapi.h>
#include <compressapi.h>
#pragma comment(lib, "cabinet.lib")
#include <tlhelp32.h>
#include <wtsapi32.h>
#pragma comment(lib, "wtsapi32.lib")
#include <setupapi.h>
#include <shellscalingapi.h>
#include <windows.media.ocr.h>
#include <windows.graphics.imaging.h>
#include <windows.globalization.h>
#include <memorybuffer.h>
#include <pdh.h>
#include <pdhmsg.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <wchar.h>
#include <wctype.h>
#include <signal.h>

// Dear ImGui and Zstandard's decoder (v1.5.6, for Rainbow Six Siege's match replays in replays.cpp) are built
// apart, by build.ps1 into vendor.obj; Rekodr's hooks into ImGui are in vendor/imgui/imconfig.h.
#define IMGUI_DEFINE_MATH_OPERATORS
#include "vendor/imgui/imgui.h"
#include "vendor/imgui/imgui_internal.h"
#include "vendor/imgui/imgui_impl_win32.h"
#include "vendor/imgui/imgui_impl_dx11.h"
#include "vendor/imgui/imstb_truetype.h"
#include "vendor/zstd/zstd.h"

// FFmpeg's libraries (media.cpp), linked as DLLs beside the exe
extern "C" {
#pragma warning(push, 0)
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
#include <libavutil/avutil.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavdevice/avdevice.h>
#pragma warning(pop)
}

#include "base.h"
#include "app.h"
#include "version.h"
// Only a release build (release.yml builds with REKODR_RELEASE) updates itself (update.cpp). A dev build never
// checks, offers or installs one: the release would replace newer code with an older build.
#ifdef REKODR_RELEASE
static const bool UPDATE_RELEASE_BUILD = true;
#else
static const bool UPDATE_RELEASE_BUILD = false;
#endif

void imgui_assert_failed(const char *expr, const char *file, int line)
{
    log_line("ImGui assert failed at %s:%d: %s", file, line, expr);
    __debugbreak();
}

void imgui_debug_print(const char *fmt, ...)
{
    char msg[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof msg, fmt, args);
    va_end(args);
    size_t n = strlen(msg);
    while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) msg[--n] = 0;
    log_line("imgui: %s", msg);
}
#include "events.cpp"
#include "crypt.cpp"
#include "http.cpp"
#include "keep.cpp"
#include "config.cpp"
#include "micfx.cpp"
#include "sounds.cpp"
#include "diag.cpp"
#include "proc.cpp"
#include "perf.cpp"
#include "cache.cpp"
#include "media.cpp"
#include "projects.cpp"
#include "export.cpp"
#include "gamedb.cpp"
#include "mcpack.cpp"
#include "storeids.cpp"
#include "livepic.cpp"
#include "preview.cpp"
#include "buflist.cpp"
#include "recorder.cpp"
#include "voicestreams.cpp"
#include "wavefile.cpp"
#include "audio.cpp"
#include "pipe.cpp"
#include "buffer.cpp"
#include "prune.cpp"
#include "layers.cpp"
#include "save.cpp"
#include "mictest.cpp"
#include "plugins.cpp"
#include "busy.cpp"
#include "erase.cpp"
#include "r2.cpp"
#include "p2p.cpp"
#include "r2/pages.cpp"
#include "r2/s3.cpp"
#include "r2/history.cpp"
#include "r2/jobs.cpp"
#include "r2/uploaders.cpp"
#include "r2/cloudflare.cpp"
#include "r2/account.cpp"
#include "r2/remove.cpp"
#include "r2/tasks.cpp"
#include "r2/mainthread.cpp"
#include "share.cpp"
#include "rawshare.cpp"
#include "hotkeys.cpp"
#include "tray.cpp"
#include "backup.cpp"
#include "bufmove.cpp"
#include "telemetry.cpp"
#include "scrub.cpp"
#include "setupcode.cpp"
#include "sharelogs.cpp"
#include "charge.cpp"
#include "quality.cpp"
#include "ui.cpp"
#include "markers.cpp"
#include "automarks.cpp"
#include "replays.cpp"
#include "eftkills.cpp"
#include "rustlog.cpp"
#include "sclog.cpp"
#include "achievements.cpp"
#include "webcam.cpp"
#include "toast.cpp"
#include "install.cpp"
#include "update.cpp"
#include "workerupd.cpp"
#include "render.cpp"
#include "gpureport.cpp"
#include "record.cpp"
#include "state.cpp"
#include "main.cpp"
