// Dear ImGui and Zstandard's decoder (v1.5.6, build/single_file_libs), compiled apart from rekodr.cpp: vendor.bat
// builds this into a vendor.obj kept between builds, remade only when a vendor file or a build script changes.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define UNICODE
#include <windows.h>

#include "vendor/imgui/imgui.cpp"
// stb_rectpack and stb_truetype as imgui_draw.cpp would build them, but stb_truetype not static: ui.cpp reads fonts'
// glyphs with it too
#define STBRP_STATIC
#define STBRP_ASSERT(x) do { IM_ASSERT(x); } while (0)
#define STBRP_SORT ImQsort
#define STB_RECT_PACK_IMPLEMENTATION
#include "vendor/imgui/imstb_rectpack.h"
#define STBTT_malloc(x, u) ((void)(u), IM_ALLOC(x))
#define STBTT_free(x, u) ((void)(u), IM_FREE(x))
#define STBTT_assert(x) do { IM_ASSERT(x); } while (0)
#define STBTT_fmod(x, y) ImFmod(x, y)
#define STBTT_sqrt(x) ImSqrt(x)
#define STBTT_pow(x, y) ImPow(x, y)
#define STBTT_fabs(x) ImFabs(x)
#define STBTT_ifloor(x) ((int)ImFloor(x))
#define STBTT_iceil(x) ((int)ImCeil(x))
#define STBTT_strlen(x) ImStrlen(x)
#define STB_TRUETYPE_IMPLEMENTATION
#include "vendor/imgui/imstb_truetype.h"
#include "vendor/imgui/imgui_draw.cpp"
#include "vendor/imgui/imgui_tables.cpp"
#include "vendor/imgui/imgui_widgets.cpp"
#include "vendor/imgui/imgui_impl_win32.cpp"
#include "vendor/imgui/imgui_impl_dx11.cpp"

#pragma warning(push, 0)
#define ZSTD_NO_INLINE_API
#include "vendor/zstd/zstddeclib.c"
#pragma warning(pop)
