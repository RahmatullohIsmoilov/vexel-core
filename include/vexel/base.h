/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 The VexelUI Authors
 *
 * vexel/base.h -- Shared C11 ABI foundation for every VexelUI module.
 *
 * Contents: export macros, API versioning, error codes, and the plain-old-data
 * geometry/color/surface types that cross module boundaries. This header is
 * strict ISO C11 and also valid C++ (C++20 and later). It must never include
 * C++ standard library headers or expose C++ types.
 */
#ifndef VEXEL_BASE_H
#define VEXEL_BASE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ------------------------------------------------------------------------- */
/* Linkage and symbol export                                                  */
/* ------------------------------------------------------------------------- */

#ifdef __cplusplus
#  define VX_EXTERN_C_BEGIN extern "C" {
#  define VX_EXTERN_C_END }
#else
#  define VX_EXTERN_C_BEGIN
#  define VX_EXTERN_C_END
#endif

#if defined(_WIN32) || defined(__CYGWIN__)
#  define VX_DLL_EXPORT __declspec(dllexport)
#  define VX_DLL_IMPORT __declspec(dllimport)
#elif defined(__GNUC__) || defined(__clang__)
#  define VX_DLL_EXPORT __attribute__((visibility("default")))
#  define VX_DLL_IMPORT __attribute__((visibility("default")))
#else
#  define VX_DLL_EXPORT
#  define VX_DLL_IMPORT
#endif

/*
 * Every module defines its own VX_<MODULE>_API macro using this pattern so
 * that one shared library can import symbols from another while exporting its
 * own. VX_STATIC is defined (by CMake, PUBLIC) for static builds.
 */
#if defined(VX_STATIC)
#  define VX_BASE_API
#elif defined(VX_BUILDING_BASE)
#  define VX_BASE_API VX_DLL_EXPORT
#else
#  define VX_BASE_API VX_DLL_IMPORT
#endif

/* ------------------------------------------------------------------------- */
/* API versioning                                                             */
/* ------------------------------------------------------------------------- */

/*
 * Packed as major(10 bits) | minor(10 bits) | patch(12 bits). The macros use
 * `0U +` instead of casts so they stay warning-free under C++
 * -Wold-style-cast as well as C11.
 */
#define VX_MAKE_VERSION(major, minor, patch)                                   \
    (((0U + (major)) << 22U) | ((0U + (minor)) << 12U) | (0U + (patch)))
#define VX_VERSION_MAJOR(v) (((0U + (v)) >> 22U) & 0x3FFU)
#define VX_VERSION_MINOR(v) (((0U + (v)) >> 12U) & 0x3FFU)
#define VX_VERSION_PATCH(v) ((0U + (v)) & 0xFFFU)

/*
 * ABI STABILITY: the C11 ABI is NOT frozen. Version 0.0.x headers may change
 * in any way until the v0.1 freeze in Phase 4 (symbol export audit, struct
 * size / vtable offset tests). Do not ship binaries against 0.0.x.
 */
#define VX_API_VERSION_MAJOR_VALUE 0
#define VX_API_VERSION_MINOR_VALUE 0
#define VX_API_VERSION_PATCH_VALUE 1

/* The ABI version these headers describe. Compare with vx_api_version(). */
#define VX_API_VERSION                                                         \
    VX_MAKE_VERSION(VX_API_VERSION_MAJOR_VALUE, VX_API_VERSION_MINOR_VALUE,    \
                    VX_API_VERSION_PATCH_VALUE)

/* ------------------------------------------------------------------------- */
/* Error codes                                                                */
/* ------------------------------------------------------------------------- */

/* Fixed-width result type: enum sizes are not part of a stable C ABI. */
typedef int32_t vx_result;

enum vx_result_code {
    VX_OK = 0,
    VX_ERROR_UNKNOWN = -1,
    VX_ERROR_INVALID_ARGUMENT = -2,
    VX_ERROR_OUT_OF_MEMORY = -3,
    /* PHASE 0 PLACEHOLDER marker: the entry point is part of the ABI
     * skeleton but its real implementation belongs to a later phase. Every
     * such function is tagged "PHASE 0 PLACEHOLDER" in its header and source.
     * Never treat this code as finished behavior. */
    VX_ERROR_NOT_IMPLEMENTED = -4,
    VX_ERROR_UNSUPPORTED = -5,
    VX_ERROR_PLATFORM = -6,
    VX_ERROR_ABI_MISMATCH = -7,
    VX_ERROR_ALREADY_EXISTS = -8,
    VX_ERROR_NOT_FOUND = -9,
    VX_ERROR_INVALID_STATE = -10,
    VX_ERROR_LIMIT_REACHED = -11,
    /* The user dismissed a dialog, or an operation was cancelled. */
    VX_ERROR_CANCELLED = -12
};

#define VX_SUCCEEDED(r) ((r) >= 0)
#define VX_FAILED(r) ((r) < 0)

/* ------------------------------------------------------------------------- */
/* Plain data types shared across modules                                     */
/* ------------------------------------------------------------------------- */

typedef struct vx_point {
    float x;
    float y;
} vx_point;

typedef struct vx_size {
    float width;
    float height;
} vx_size;

/* Rectangles are in logical (DPI-independent) pixels unless stated. */
typedef struct vx_rect {
    float x;
    float y;
    float width;
    float height;
} vx_rect;

/* Integer rectangle in physical pixels, used for damage regions. */
typedef struct vx_irect {
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
} vx_irect;

/* Straight (non-premultiplied) RGBA, each channel 0..1. */
typedef struct vx_color {
    float r;
    float g;
    float b;
    float a;
} vx_color;

/* Native platform handle kinds carried by vx_surface_desc. vexel-window
 * produces HEADLESS, WIN32, X11 and WAYLAND; COCOA is reserved (no macOS
 * backend is planned before v0.3). */
enum vx_surface_kind {
    VX_SURFACE_HEADLESS = 0, /* CPU framebuffer, no OS window. */
    VX_SURFACE_WIN32 = 1,    /* native_window = HWND */
    VX_SURFACE_X11 = 2,      /* native_display = Display*, native_window = Window */
    VX_SURFACE_WAYLAND = 3,  /* native_display = wl_display*, native_window = wl_surface* */
    VX_SURFACE_COCOA = 4     /* native_window = NSView* */
};

enum vx_surface_flags {
    /* The window composites per-pixel alpha: render with premultiplied
     * alpha instead of an opaque swap chain. */
    VX_SURFACE_FLAG_TRANSPARENT = 1U << 0
};

/*
 * Describes a drawable target. Produced by vexel-window and consumed by
 * vexel-render, which keeps those two modules link-independent.
 */
typedef struct vx_surface_desc {
    uint32_t struct_size; /* sizeof(vx_surface_desc) */
    uint32_t kind;        /* enum vx_surface_kind */
    void *native_display;
    void *native_window;
    int32_t pixel_width;  /* physical pixels */
    int32_t pixel_height; /* physical pixels */
    float dpi_scale;      /* physical / logical */
    uint32_t flags;       /* enum vx_surface_flags */
} vx_surface_desc;

/* Pixel formats of vx_image_view. */
enum vx_pixel_format {
    /* 1 byte per pixel: coverage. Drawn as the quad color times coverage
     * (grayscale glyphs, masks). */
    VX_PIXEL_A8 = 0,
    /* 4 bytes per pixel: R, G, B coverage for the matching subpixel stripe,
     * then the maximum of the three (subpixel glyphs). */
    VX_PIXEL_LCD_RGBA = 1,
    /* 4 bytes per pixel: premultiplied R, G, B, A (color glyphs, emoji).
     * Drawn as is, times the quad color's alpha. */
    VX_PIXEL_RGBA8_PREMUL = 2
};

/*
 * A CPU image shared between modules without copying, e.g. a glyph atlas
 * page produced by vexel-text and drawn by vexel-render. `id` names the
 * image for as long as it exists (GPU renderers cache a texture per id);
 * `version` changes whenever pixels change. `dirty` is the area changed
 * since version `dirty_base_version`: a renderer whose copy is at that
 * version may update only `dirty`, any other copy is replaced whole.
 */
typedef struct vx_image_view {
    uint32_t struct_size; /* sizeof(vx_image_view) */
    uint32_t format;      /* enum vx_pixel_format */
    int32_t width;
    int32_t height;
    int32_t stride;       /* bytes per row */
    const uint8_t *pixels;
    uint64_t id;          /* unique per image, never 0 */
    uint64_t version;
    uint64_t dirty_base_version;
    vx_irect dirty;       /* physical pixels of the image */
} vx_image_view;

/* Copy a width x height block from (src_x, src_y) in an image to
 * (dst_x, dst_y) on a surface. Physical pixels. */
typedef struct vx_image_quad {
    int32_t dst_x;
    int32_t dst_y;
    int32_t src_x;
    int32_t src_y;
    int32_t width;
    int32_t height;
} vx_image_quad;

VX_EXTERN_C_BEGIN

/* Runtime ABI version of the loaded library (compare with VX_API_VERSION). */
VX_BASE_API uint32_t vx_api_version(void);

/* Human-readable "major.minor.patch" string, static storage. */
VX_BASE_API const char *vx_api_version_string(void);

/*
 * True when code compiled against `header_version` can use this runtime:
 * same major version and runtime minor >= header minor.
 */
VX_BASE_API bool vx_api_version_compatible(uint32_t header_version);

/* Static English description of a vx_result value. Never returns NULL. */
VX_BASE_API const char *vx_result_string(vx_result result);

VX_EXTERN_C_END

#endif /* VEXEL_BASE_H */
