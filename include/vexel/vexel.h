/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 The VexelUI Authors
 *
 * vexel/vexel.h -- Master C11 ABI header for VexelUI.
 *
 * Includes base.h (shared types, error codes, versioning), every Layer 1
 * module header (window, render, text, layout, a11y) and the Layer 2
 * framework (ui.h: vx_app_*, windows, widgets, signals), and declares the
 * public plugin extension hooks used by vexel-pro and third parties:
 *       vx_register_widget_class  (vexel-ui)
 *       vx_register_render_pass   (vexel-render)
 *       vx_register_theme         (vexel-ui)
 *
 * The ABI is unfrozen until Phase 4 (see base.h).
 *
 * Every vtable starts with `struct_size` and `abi_version` so the host can
 * reject plugins built against an incompatible ABI and so that new trailing
 * fields can be added in minor versions without breaking old plugins.
 */
#ifndef VEXEL_VEXEL_H
#define VEXEL_VEXEL_H

#include "vexel/base.h"
#include "vexel/window.h"
#include "vexel/desktop.h"
#include "vexel/render.h"
#include "vexel/text.h"
#include "vexel/layout.h"
#include "vexel/a11y.h"
#include "vexel/ui.h"

/* ========================================================================= */
/* Plugin hook: widget classes                                               */
/* ========================================================================= */

/* Instances are created with vx_widget_create_custom (ui.h). The class's
 * callbacks run on the UI thread. Logical window coordinates throughout. */

typedef struct vx_widget_class_vtable {
    uint32_t struct_size;   /* sizeof(vx_widget_class_vtable) */
    uint32_t abi_version;   /* VX_API_VERSION the plugin was built against */
    const char *class_name; /* unique, e.g. "pro.DataGrid"; copied by host */
    void *class_userdata;   /* passed to create() */

    /* Allocate per-instance state. Return NULL on failure. Required. */
    void *(*create)(void *class_userdata, vx_widget *widget);
    /* Free per-instance state. Required. */
    void (*destroy)(void *instance);
    /* Optional. Report desired size given the available space. */
    vx_result (*measure)(void *instance, vx_size available,
                         vx_size *out_desired);
    /* Optional. Accept final bounds after layout. */
    vx_result (*arrange)(void *instance, const vx_rect *bounds);
    /* Optional. Draw; `dirty` is the damaged region in logical pixels. */
    vx_result (*paint)(void *instance, vx_canvas *canvas, const vx_rect *dirty);
    /* Optional. Return true if the event was consumed. */
    bool (*handle_event)(void *instance, const vx_event *event);
    /* Optional. Populate the widget's accessibility node. */
    vx_result (*build_a11y)(void *instance, vx_a11y_node *node);
    /* Optional. Called once when the class is unregistered. */
    void (*class_destroy)(void *class_userdata);
} vx_widget_class_vtable;

/* ========================================================================= */
/* Plugin hook: render passes                                                */
/* ========================================================================= */

typedef uint32_t vx_render_pass_id;

typedef struct vx_render_pass_vtable {
    uint32_t struct_size; /* sizeof(vx_render_pass_vtable) */
    uint32_t abi_version; /* VX_API_VERSION the plugin was built against */
    const char *name;     /* unique, copied by host */
    int32_t order;        /* lower runs first; built-in content is order 0 */
    void *userdata;

    /* Required. Called from vx_canvas_end_frame() before present. */
    vx_result (*execute)(void *userdata, vx_canvas *canvas,
                         const vx_irect *damage);
    /* Optional. Called once on unregister. */
    void (*destroy)(void *userdata);
} vx_render_pass_vtable;

/* ========================================================================= */
/* Plugin hook: themes                                                       */
/* ========================================================================= */

/* Themes provide the tokens the chrome presets and widgets draw with (see
 * the token list in ui.h). vexel-ui registers its built-in themes through
 * this same hook. */
typedef uint32_t vx_theme_id;

enum vx_theme_value_kind {
    VX_THEME_VALUE_COLOR = 0,
    VX_THEME_VALUE_NUMBER = 1
};

typedef struct vx_theme_token {
    const char *name; /* e.g. "accent", "window.radius" */
    uint32_t kind;    /* enum vx_theme_value_kind */
    vx_color color;
    float number;
} vx_theme_token;

typedef struct vx_theme_vtable {
    uint32_t struct_size; /* sizeof(vx_theme_vtable) */
    uint32_t abi_version; /* VX_API_VERSION the plugin was built against */
    const char *name;     /* unique, copied by host */
    uint32_t chrome;      /* enum vx_chrome_preset this theme pairs with */
    const vx_theme_token *tokens; /* static tokens, copied by host */
    size_t token_count;
    void *userdata;

    /* Optional dynamic lookup, consulted before static tokens. */
    vx_result (*resolve_token)(void *userdata, const char *token_name,
                               vx_theme_token *out_token);
    /* Optional. Called once on unregister. */
    void (*destroy)(void *userdata);
} vx_theme_vtable;

/* ========================================================================= */
/* Plugin entry point (PHASE 0 PLACEHOLDER: the loader is Phase 5)                             */
/* ========================================================================= */

typedef struct vx_plugin_info {
    uint32_t struct_size; /* sizeof(vx_plugin_info) */
    uint32_t abi_version; /* VX_API_VERSION the plugin was built against */
    const char *name;
    const char *version;
} vx_plugin_info;

/*
 * A plugin shared library exports this symbol with C linkage. The host passes
 * its vx_api_version(); the plugin fills `out_info` and performs its
 * registrations through the hooks below.
 */
#define VX_PLUGIN_ENTRY_SYMBOL "vx_plugin_entry"
typedef vx_result (*vx_plugin_entry_fn)(uint32_t host_api_version,
                                        vx_plugin_info *out_info);

VX_EXTERN_C_BEGIN

/* Widget classes (implemented by vexel-ui). */
VX_UI_API vx_result vx_register_widget_class(
    const vx_widget_class_vtable *vtable, vx_widget_class_id *out_id);
VX_UI_API vx_result vx_unregister_widget_class(vx_widget_class_id id);
VX_UI_API vx_result vx_find_widget_class(const char *class_name,
                                         vx_widget_class_id *out_id);
VX_UI_API size_t vx_widget_class_count(void);

/* Render passes (implemented by vexel-render; usable in library mode). */
VX_RENDER_API vx_result vx_register_render_pass(
    const vx_render_pass_vtable *vtable, vx_render_pass_id *out_id);
VX_RENDER_API vx_result vx_unregister_render_pass(vx_render_pass_id id);
VX_RENDER_API size_t vx_render_pass_count(void);

/* Themes (implemented by vexel-ui). */
VX_UI_API vx_result vx_register_theme(const vx_theme_vtable *vtable,
                                      vx_theme_id *out_id);
VX_UI_API vx_result vx_unregister_theme(vx_theme_id id);
VX_UI_API vx_result vx_find_theme(const char *theme_name, vx_theme_id *out_id);
/* VX_ERROR_NOT_FOUND if the theme or token is unknown. out_token->name
 * points at `token_name`. Dynamic resolve_token() wins over static tokens. */
VX_UI_API vx_result vx_theme_lookup(const char *theme_name,
                                    const char *token_name,
                                    vx_theme_token *out_token);
VX_UI_API size_t vx_theme_count(void);

VX_EXTERN_C_END

#endif /* VEXEL_VEXEL_H */
