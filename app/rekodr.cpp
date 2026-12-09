// rekodr: the whole program, built as one translation unit (build.bat compiles only this file).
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
#include <d3d11_4.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <wincodec.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <wincred.h>
#include <compressapi.h>
#pragma comment(lib, "cabinet.lib")
#include <tlhelp32.h>
#include <setupapi.h>
#include <shellscalingapi.h>
#include <windows.media.ocr.h>
#include <windows.graphics.imaging.h>
#include <windows.globalization.h>
#include <windows.applicationmodel.h>
#include <appmodel.h>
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

// A failed ImGui assert would show a message box and abort with nothing in the log; log it and crash instead,
// so the crash handler writes a minidump (main.cpp).
static void imgui_assert_failed(const char *expr, const char *file, int line);
#define IM_ASSERT(e) ((e) ? (void)0 : imgui_assert_failed(#e, __FILE__, __LINE__))
// ImGui's own debug log (errors always; popups and focus in dev mode, see ui_frame) goes to Rekodr's log.
static void imgui_debug_print(const char *fmt, ...);
#define IMGUI_DEBUG_PRINTF(_FMT, ...) imgui_debug_print(_FMT, __VA_ARGS__)
// Code points past 0xFFFF (emoji) reach the fonts whole.
#define IMGUI_USE_WCHAR32
// ImFont::FindGlyph reports each character the font atlas lacks (imgui_draw.cpp); ui.cpp adds it before the next frame.
static void ui_glyph_missing(unsigned int c);

#include "vendor/imgui/imgui.cpp"
#include "vendor/imgui/imgui_draw.cpp"
#include "vendor/imgui/imgui_tables.cpp"
#include "vendor/imgui/imgui_widgets.cpp"
#include "vendor/imgui/imgui_impl_win32.cpp"
#include "vendor/imgui/imgui_impl_dx11.cpp"

// Zstandard's decoder (v1.5.6, build/single_file_libs), for Rainbow Six Siege's match replays (replays.cpp)
#pragma warning(push, 0)
#define ZSTD_NO_INLINE_API
#define ZSTD_STATIC_LINKING_ONLY
#include "vendor/zstd/zstddeclib.c"
#undef KB
#undef MB
#undef GB
#pragma warning(pop)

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

static void imgui_assert_failed(const char *expr, const char *file, int line)
{
    log_line("ImGui assert failed at %s:%d: %s", file, line, expr);
    __debugbreak();
}

static void imgui_debug_print(const char *fmt, ...)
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
#include "package.cpp"
#include "micfx.cpp"
#include "sounds.cpp"
#include "diag.cpp"
#include "proc.cpp"
#include "media.cpp"
#include "export.cpp"
#include "gamedb.cpp"
#include "mcpack.cpp"
#include "storeids.cpp"
#include "livepic.cpp"
#include "buflist.cpp"
#include "recorder.cpp"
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
#include "hotkeys.cpp"
#include "tray.cpp"
#include "backup.cpp"
#include "bufmove.cpp"
#include "telemetry.cpp"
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
#include "record.cpp"
#include "main.cpp"
