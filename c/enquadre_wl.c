#define _GNU_SOURCE

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H

#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"

#define WL_MAX_OUTPUTS 32
#define WL_SHM_SLOTS 3
#define WL_EV_CAP 256

#define EV_MOUSE_MOVE 1
#define EV_MOUSE_DOWN 2
#define EV_MOUSE_UP   3
#define EV_KEY_DOWN   4
#define EV_RESIZE     5
#define EV_CLOSE      6

#define KEY_ESC       1001
#define KEY_ENTER     1002
#define KEY_BACKSPACE 1003
#define KEY_TAB       1004
#define KEY_LEFT      1005
#define KEY_RIGHT     1006
#define KEY_UP        1007
#define KEY_DOWN      1008
#define KEY_DELETE    1009

#define MOD_CTRL  1
#define MOD_SHIFT 2
#define MOD_ALT   4
#define MOD_SUPER 8

#define BTN_LEFT_LINUX   0x110u
#define BTN_RIGHT_LINUX  0x111u
#define BTN_MIDDLE_LINUX 0x112u

typedef struct {
    struct wl_output *wl_output;
    uint32_t wl_output_version;
    struct zxdg_output_v1 *xdg_output;
    char name[128];
    int32_t scale;
} WlOutputEntry;

typedef struct {
    struct wl_buffer *wl_buf;
    uint8_t *data;
    size_t size;
    uint32_t w;
    uint32_t h;
    bool busy;
} WlShmSlot;

typedef struct {
    int32_t v[6];
} WlEvItem;

typedef struct {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    uint32_t compositor_version;
    struct wl_shm *shm;
    struct wl_seat *seat;
    uint32_t seat_version;
    struct wl_pointer *pointer;
    struct wl_keyboard *keyboard;
    struct xdg_wm_base *xdg_wm_base;
    struct zxdg_decoration_manager_v1 *decoration_mgr;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct zxdg_output_manager_v1 *xdg_output_mgr;
    uint32_t xdg_output_version;

    WlOutputEntry outputs[WL_MAX_OUTPUTS];
    size_t output_count;

    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *xdg_toplevel;
    struct zxdg_toplevel_decoration_v1 *xdg_decoration;
    struct zwlr_layer_surface_v1 *layer_surface;

    struct wl_cursor_theme *cursor_theme;
    struct wl_surface *cursor_surface;
    uint32_t cursor_kind;
    uint32_t enter_serial;
    bool pointer_inside;
    int32_t pointer_x;
    int32_t pointer_y;

    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;
    int32_t mods;

    WlShmSlot slots[WL_SHM_SLOTS];

    uint32_t cur_w;
    uint32_t cur_h;
    uint32_t cur_scale_milli;
    uint32_t pending_w;
    uint32_t pending_h;
    bool configured;
    bool closed;

    WlEvItem ev_ring[WL_EV_CAP];
    size_t ev_head;
    size_t ev_count;
} WlWinState;

static WlWinState g_wl;

/* ------------------------------------------------------------------------- */
/* Event ring buffer                                                         */
/* ------------------------------------------------------------------------- */

static void ev_push(int32_t kind, int32_t a, int32_t b, int32_t c, int32_t d, int32_t mods) {
    if (g_wl.ev_count > 0u) {
        size_t last = (g_wl.ev_head + g_wl.ev_count - 1u) % WL_EV_CAP;
        if (kind == EV_MOUSE_MOVE && g_wl.ev_ring[last].v[0] == EV_MOUSE_MOVE) {
            g_wl.ev_ring[last].v[1] = a;
            g_wl.ev_ring[last].v[2] = b;
            g_wl.ev_ring[last].v[5] = mods;
            return;
        }
        if (kind == EV_RESIZE && g_wl.ev_ring[last].v[0] == EV_RESIZE) {
            g_wl.ev_ring[last].v[1] = a;
            g_wl.ev_ring[last].v[2] = b;
            return;
        }
    }
    if (g_wl.ev_count == WL_EV_CAP) {
        /* Drop oldest event to make room */
        g_wl.ev_head = (g_wl.ev_head + 1u) % WL_EV_CAP;
        g_wl.ev_count--;
    }
    size_t tail = (g_wl.ev_head + g_wl.ev_count) % WL_EV_CAP;
    g_wl.ev_ring[tail].v[0] = kind;
    g_wl.ev_ring[tail].v[1] = a;
    g_wl.ev_ring[tail].v[2] = b;
    g_wl.ev_ring[tail].v[3] = c;
    g_wl.ev_ring[tail].v[4] = d;
    g_wl.ev_ring[tail].v[5] = mods;
    g_wl.ev_count++;
}

/* ------------------------------------------------------------------------- */
/* Cursor management                                                         */
/* ------------------------------------------------------------------------- */

static struct wl_cursor *find_cursor_by_kind(uint32_t kind) {
    if (g_wl.cursor_theme == NULL) {
        return NULL;
    }
    static const char *const names_default[]   = { "left_ptr", "default", "arrow", NULL };
    static const char *const names_crosshair[] = { "crosshair", "tcross", "cross", "left_ptr", NULL };
    static const char *const names_pointer[]   = { "pointer", "hand2", "hand1", "left_ptr", NULL };
    static const char *const names_text[]      = { "text", "xterm", "ibeam", "left_ptr", NULL };

    const char *const *list = names_default;
    switch (kind) {
    case 1u: list = names_crosshair; break;
    case 2u: list = names_pointer; break;
    case 3u: list = names_text; break;
    default: list = names_default; break;
    }

    for (size_t i = 0; list[i] != NULL; i++) {
        struct wl_cursor *c = wl_cursor_theme_get_cursor(g_wl.cursor_theme, list[i]);
        if (c != NULL && c->image_count > 0u) {
            return c;
        }
    }
    return NULL;
}

static void apply_cursor(void) {
    if (g_wl.pointer == NULL || !g_wl.pointer_inside ||
        g_wl.cursor_theme == NULL || g_wl.cursor_surface == NULL) {
        return;
    }
    struct wl_cursor *cursor = find_cursor_by_kind(g_wl.cursor_kind);
    if (cursor == NULL || cursor->image_count == 0u) {
        return;
    }
    struct wl_cursor_image *img = cursor->images[0];
    struct wl_buffer *buf = wl_cursor_image_get_buffer(img);
    if (buf == NULL) {
        return;
    }
    wl_pointer_set_cursor(
        g_wl.pointer,
        g_wl.enter_serial,
        g_wl.cursor_surface,
        (int32_t)img->hotspot_x,
        (int32_t)img->hotspot_y
    );
    wl_surface_attach(g_wl.cursor_surface, buf, 0, 0);
    wl_surface_damage(g_wl.cursor_surface, 0, 0, (int32_t)img->width, (int32_t)img->height);
    wl_surface_commit(g_wl.cursor_surface);
}

/* ------------------------------------------------------------------------- */
/* Output & surface listeners                                                */
/* ------------------------------------------------------------------------- */

static void on_output_geometry(
    void *data, struct wl_output *out, int32_t x, int32_t y,
    int32_t pw, int32_t ph, int32_t subpixel,
    const char *make, const char *model, int32_t transform
) {
    (void)data; (void)out; (void)x; (void)y; (void)pw; (void)ph;
    (void)subpixel; (void)make; (void)model; (void)transform;
}

static void on_output_mode(
    void *data, struct wl_output *out, uint32_t flags,
    int32_t w, int32_t h, int32_t refresh
) {
    (void)data; (void)out; (void)flags; (void)w; (void)h; (void)refresh;
}

static void on_output_done(void *data, struct wl_output *out) {
    (void)data; (void)out;
}

static void on_output_scale(void *data, struct wl_output *out, int32_t factor) {
    (void)out;
    WlOutputEntry *e = (WlOutputEntry *)data;
    if (e != NULL && factor > 0) {
        e->scale = factor;
    }
}

#ifdef WL_OUTPUT_NAME_SINCE_VERSION
static void on_output_name(void *data, struct wl_output *out, const char *name) {
    (void)out;
    WlOutputEntry *e = (WlOutputEntry *)data;
    if (e != NULL && name != NULL) {
        snprintf(e->name, sizeof(e->name), "%s", name);
    }
}

static void on_output_description(void *data, struct wl_output *out, const char *desc) {
    (void)data; (void)out; (void)desc;
}
#endif

static const struct wl_output_listener g_wl_output_listener = {
    .geometry = on_output_geometry,
    .mode = on_output_mode,
    .done = on_output_done,
    .scale = on_output_scale,
#ifdef WL_OUTPUT_NAME_SINCE_VERSION
    .name = on_output_name,
    .description = on_output_description,
#endif
};

static void on_xdg_output_logical_position(void *data, struct zxdg_output_v1 *o, int32_t x, int32_t y) {
    (void)data; (void)o; (void)x; (void)y;
}

static void on_xdg_output_logical_size(void *data, struct zxdg_output_v1 *o, int32_t w, int32_t h) {
    (void)data; (void)o; (void)w; (void)h;
}

static void on_xdg_output_done(void *data, struct zxdg_output_v1 *o) {
    (void)data; (void)o;
}

static void on_xdg_output_name(void *data, struct zxdg_output_v1 *o, const char *name) {
    (void)o;
    WlOutputEntry *e = (WlOutputEntry *)data;
    if (e != NULL && name != NULL && name[0] != '\0') {
        snprintf(e->name, sizeof(e->name), "%s", name);
    }
}

static void on_xdg_output_description(void *data, struct zxdg_output_v1 *o, const char *desc) {
    (void)data; (void)o; (void)desc;
}

static const struct zxdg_output_v1_listener g_wl_xdg_output_listener = {
    .logical_position = on_xdg_output_logical_position,
    .logical_size = on_xdg_output_logical_size,
    .done = on_xdg_output_done,
    .name = on_xdg_output_name,
    .description = on_xdg_output_description,
};

static void on_surface_enter(void *data, struct wl_surface *surface, struct wl_output *output) {
    (void)data; (void)surface;
    for (size_t i = 0; i < g_wl.output_count; i++) {
        if (g_wl.outputs[i].wl_output == output && g_wl.outputs[i].scale > 0) {
            g_wl.cur_scale_milli = (uint32_t)g_wl.outputs[i].scale * 1000u;
            break;
        }
    }
}

static void on_surface_leave(void *data, struct wl_surface *surface, struct wl_output *output) {
    (void)data; (void)surface; (void)output;
}

#ifdef WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION
static void on_surface_preferred_scale(void *data, struct wl_surface *surface, int32_t factor) {
    (void)data; (void)surface;
    if (factor > 0) {
        g_wl.cur_scale_milli = (uint32_t)factor * 1000u;
    }
}

static void on_surface_preferred_transform(void *data, struct wl_surface *surface, uint32_t transform) {
    (void)data; (void)surface; (void)transform;
}
#endif

static const struct wl_surface_listener g_wl_surface_listener = {
    .enter = on_surface_enter,
    .leave = on_surface_leave,
#ifdef WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION
    .preferred_buffer_scale = on_surface_preferred_scale,
    .preferred_buffer_transform = on_surface_preferred_transform,
#endif
};

/* ------------------------------------------------------------------------- */
/* Pointer, keyboard & seat listeners                                        */
/* ------------------------------------------------------------------------- */

static void on_pointer_enter(
    void *data, struct wl_pointer *pointer, uint32_t serial,
    struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy
) {
    (void)data; (void)pointer;
    if (surface != g_wl.surface) {
        return;
    }
    g_wl.pointer_inside = true;
    g_wl.enter_serial = serial;
    g_wl.pointer_x = wl_fixed_to_int(sx);
    g_wl.pointer_y = wl_fixed_to_int(sy);
    apply_cursor();
    ev_push(EV_MOUSE_MOVE, g_wl.pointer_x, g_wl.pointer_y, 0, 0, g_wl.mods);
}

static void on_pointer_leave(
    void *data, struct wl_pointer *pointer, uint32_t serial, struct wl_surface *surface
) {
    (void)data; (void)pointer; (void)serial;
    if (surface == g_wl.surface) {
        g_wl.pointer_inside = false;
    }
}

static void on_pointer_motion(
    void *data, struct wl_pointer *pointer, uint32_t time, wl_fixed_t sx, wl_fixed_t sy
) {
    (void)data; (void)pointer; (void)time;
    g_wl.pointer_x = wl_fixed_to_int(sx);
    g_wl.pointer_y = wl_fixed_to_int(sy);
    ev_push(EV_MOUSE_MOVE, g_wl.pointer_x, g_wl.pointer_y, 0, 0, g_wl.mods);
}

static void on_pointer_button(
    void *data, struct wl_pointer *pointer, uint32_t serial,
    uint32_t time, uint32_t button, uint32_t state
) {
    (void)data; (void)pointer; (void)serial; (void)time;
    int32_t btn = 0;
    if (button == BTN_LEFT_LINUX) {
        btn = 1;
    } else if (button == BTN_RIGHT_LINUX) {
        btn = 2;
    } else if (button == BTN_MIDDLE_LINUX) {
        btn = 3;
    } else {
        return;
    }
    int32_t kind = (state == WL_POINTER_BUTTON_STATE_PRESSED) ? EV_MOUSE_DOWN : EV_MOUSE_UP;
    ev_push(kind, g_wl.pointer_x, g_wl.pointer_y, btn, 0, g_wl.mods);
}

static void on_pointer_axis(
    void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis, wl_fixed_t value
) {
    (void)data; (void)pointer; (void)time; (void)axis; (void)value;
}

static void on_pointer_frame(void *data, struct wl_pointer *pointer) {
    (void)data; (void)pointer;
}

static void on_pointer_axis_source(void *data, struct wl_pointer *pointer, uint32_t source) {
    (void)data; (void)pointer; (void)source;
}

static void on_pointer_axis_stop(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis) {
    (void)data; (void)pointer; (void)time; (void)axis;
}

static void on_pointer_axis_discrete(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t discrete) {
    (void)data; (void)pointer; (void)axis; (void)discrete;
}

static const struct wl_pointer_listener g_wl_pointer_listener = {
    .enter = on_pointer_enter,
    .leave = on_pointer_leave,
    .motion = on_pointer_motion,
    .button = on_pointer_button,
    .axis = on_pointer_axis,
    .frame = on_pointer_frame,
    .axis_source = on_pointer_axis_source,
    .axis_stop = on_pointer_axis_stop,
    .axis_discrete = on_pointer_axis_discrete,
};

static int32_t map_keysym_to_keycode(xkb_keysym_t sym) {
    switch (sym) {
    case XKB_KEY_Escape:    return KEY_ESC;
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:  return KEY_ENTER;
    case XKB_KEY_BackSpace: return KEY_BACKSPACE;
    case XKB_KEY_Tab:
    case XKB_KEY_ISO_Left_Tab: return KEY_TAB;
    case XKB_KEY_Left:
    case XKB_KEY_KP_Left:   return KEY_LEFT;
    case XKB_KEY_Right:
    case XKB_KEY_KP_Right:  return KEY_RIGHT;
    case XKB_KEY_Up:
    case XKB_KEY_KP_Up:     return KEY_UP;
    case XKB_KEY_Down:
    case XKB_KEY_KP_Down:   return KEY_DOWN;
    case XKB_KEY_Delete:
    case XKB_KEY_KP_Delete: return KEY_DELETE;
    case XKB_KEY_KP_Space:  return ' ';
    default:
        break;
    }
    if (sym >= XKB_KEY_KP_0 && sym <= XKB_KEY_KP_9) {
        return '0' + (int32_t)(sym - XKB_KEY_KP_0);
    }
    xkb_keysym_t lower = xkb_keysym_to_lower(sym);
    if (lower >= 0x20u && lower <= 0x7eu) {
        return (int32_t)lower;
    }
    uint32_t u = xkb_keysym_to_utf32(lower);
    if (u >= 0x20u && u <= 0x7eu) {
        return (int32_t)u;
    }
    return 0;
}

static void on_keyboard_keymap(
    void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd, uint32_t size
) {
    (void)data; (void)kb;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0u) {
        if (fd >= 0) {
            close(fd);
        }
        return;
    }
    char *map_str = (char *)mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map_str == MAP_FAILED) {
        return;
    }
    if (g_wl.xkb_ctx == NULL) {
        g_wl.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    }
    if (g_wl.xkb_ctx != NULL) {
        struct xkb_keymap *km = xkb_keymap_new_from_string(
            g_wl.xkb_ctx, map_str, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS
        );
        if (km != NULL) {
            struct xkb_state *st = xkb_state_new(km);
            if (st != NULL) {
                if (g_wl.xkb_state != NULL) {
                    xkb_state_unref(g_wl.xkb_state);
                }
                if (g_wl.xkb_keymap != NULL) {
                    xkb_keymap_unref(g_wl.xkb_keymap);
                }
                g_wl.xkb_keymap = km;
                g_wl.xkb_state = st;
            } else {
                xkb_keymap_unref(km);
            }
        }
    }
    munmap(map_str, size);
}

static void on_keyboard_enter(
    void *data, struct wl_keyboard *kb, uint32_t serial,
    struct wl_surface *surface, struct wl_array *keys
) {
    (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
}

static void on_keyboard_leave(
    void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *surface
) {
    (void)data; (void)kb; (void)serial; (void)surface;
}

static void on_keyboard_key(
    void *data, struct wl_keyboard *kb, uint32_t serial,
    uint32_t time, uint32_t key, uint32_t state
) {
    (void)data; (void)kb; (void)serial; (void)time;
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED || g_wl.xkb_state == NULL) {
        return;
    }
    xkb_keycode_t keycode = key + 8u;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(g_wl.xkb_state, keycode);
    int32_t key_code = map_keysym_to_keycode(sym);

    /* If shifted/modified symbol didn't yield an ASCII/special code, check base level 0 */
    if (key_code == 0 && g_wl.xkb_keymap != NULL) {
        xkb_layout_index_t layout = xkb_state_key_get_layout(g_wl.xkb_state, keycode);
        const xkb_keysym_t *syms = NULL;
        int nsyms = xkb_keymap_key_get_syms_by_level(g_wl.xkb_keymap, keycode, layout, 0u, &syms);
        if (nsyms > 0 && syms != NULL) {
            key_code = map_keysym_to_keycode(syms[0]);
        }
    }

    uint32_t cp = xkb_state_key_get_utf32(g_wl.xkb_state, keycode);
    if (cp < 0x20u || cp == 0x7fu) {
        cp = 0u;
    }

    if (key_code != 0 || cp != 0u) {
        ev_push(EV_KEY_DOWN, key_code, (int32_t)cp, 0, 0, g_wl.mods);
    }
}

static void on_keyboard_modifiers(
    void *data, struct wl_keyboard *kb, uint32_t serial,
    uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked, uint32_t group
) {
    (void)data; (void)kb; (void)serial;
    if (g_wl.xkb_state == NULL) {
        return;
    }
    xkb_state_update_mask(g_wl.xkb_state, mods_depressed, mods_latched, mods_locked, 0u, 0u, group);
    int32_t m = 0;
    if (xkb_state_mod_name_is_active(g_wl.xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0) {
        m |= MOD_CTRL;
    }
    if (xkb_state_mod_name_is_active(g_wl.xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0) {
        m |= MOD_SHIFT;
    }
    if (xkb_state_mod_name_is_active(g_wl.xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0) {
        m |= MOD_ALT;
    }
    if (xkb_state_mod_name_is_active(g_wl.xkb_state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0) {
        m |= MOD_SUPER;
    }
    g_wl.mods = m;
}

static void on_keyboard_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
    (void)data; (void)kb; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener g_wl_keyboard_listener = {
    .keymap = on_keyboard_keymap,
    .enter = on_keyboard_enter,
    .leave = on_keyboard_leave,
    .key = on_keyboard_key,
    .modifiers = on_keyboard_modifiers,
    .repeat_info = on_keyboard_repeat_info,
};

static void on_seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
    (void)data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) != 0u) {
        if (g_wl.pointer == NULL) {
            g_wl.pointer = wl_seat_get_pointer(seat);
            if (g_wl.pointer != NULL) {
                wl_pointer_add_listener(g_wl.pointer, &g_wl_pointer_listener, NULL);
            }
        }
    } else if (g_wl.pointer != NULL) {
        wl_pointer_destroy(g_wl.pointer);
        g_wl.pointer = NULL;
    }

    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0u) {
        if (g_wl.keyboard == NULL) {
            g_wl.keyboard = wl_seat_get_keyboard(seat);
            if (g_wl.keyboard != NULL) {
                wl_keyboard_add_listener(g_wl.keyboard, &g_wl_keyboard_listener, NULL);
            }
        }
    } else if (g_wl.keyboard != NULL) {
        wl_keyboard_destroy(g_wl.keyboard);
        g_wl.keyboard = NULL;
    }
}

static void on_seat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener g_wl_seat_listener = {
    .capabilities = on_seat_capabilities,
    .name = on_seat_name,
};

/* ------------------------------------------------------------------------- */
/* XDG shell, decoration, layer-shell & buffer listeners                     */
/* ------------------------------------------------------------------------- */

static void on_xdg_wm_base_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener g_xdg_wm_base_listener = {
    .ping = on_xdg_wm_base_ping,
};

static void on_xdg_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(xs, serial);
    uint32_t new_w = g_wl.pending_w > 0u ? g_wl.pending_w : g_wl.cur_w;
    uint32_t new_h = g_wl.pending_h > 0u ? g_wl.pending_h : g_wl.cur_h;
    bool changed = g_wl.configured && (new_w != g_wl.cur_w || new_h != g_wl.cur_h);
    g_wl.cur_w = new_w;
    g_wl.cur_h = new_h;
    g_wl.configured = true;
    if (changed && new_w > 0u && new_h > 0u) {
        ev_push(EV_RESIZE, (int32_t)new_w, (int32_t)new_h, 0, 0, 0);
    }
}

static const struct xdg_surface_listener g_xdg_surface_listener = {
    .configure = on_xdg_surface_configure,
};

static void on_xdg_toplevel_configure(
    void *data, struct xdg_toplevel *tl, int32_t width, int32_t height, struct wl_array *states
) {
    (void)data; (void)tl; (void)states;
    g_wl.pending_w = width > 0 ? (uint32_t)width : 0u;
    g_wl.pending_h = height > 0 ? (uint32_t)height : 0u;
}

static void on_xdg_toplevel_close(void *data, struct xdg_toplevel *tl) {
    (void)data; (void)tl;
    g_wl.closed = true;
    ev_push(EV_CLOSE, 0, 0, 0, 0, 0);
}

static void on_xdg_toplevel_configure_bounds(
    void *data, struct xdg_toplevel *tl, int32_t width, int32_t height
) {
    (void)data; (void)tl; (void)width; (void)height;
}

static void on_xdg_toplevel_wm_capabilities(
    void *data, struct xdg_toplevel *tl, struct wl_array *caps
) {
    (void)data; (void)tl; (void)caps;
}

static const struct xdg_toplevel_listener g_xdg_toplevel_listener = {
    .configure = on_xdg_toplevel_configure,
    .close = on_xdg_toplevel_close,
    .configure_bounds = on_xdg_toplevel_configure_bounds,
    .wm_capabilities = on_xdg_toplevel_wm_capabilities,
};

static void on_decoration_configure(
    void *data, struct zxdg_toplevel_decoration_v1 *dec, uint32_t mode
) {
    (void)data; (void)dec; (void)mode;
}

static const struct zxdg_toplevel_decoration_v1_listener g_decoration_listener = {
    .configure = on_decoration_configure,
};

static void on_layer_surface_configure(
    void *data, struct zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t width, uint32_t height
) {
    (void)data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    uint32_t new_w = width > 0u ? width : g_wl.cur_w;
    uint32_t new_h = height > 0u ? height : g_wl.cur_h;
    bool changed = g_wl.configured && (new_w != g_wl.cur_w || new_h != g_wl.cur_h);
    g_wl.cur_w = new_w;
    g_wl.cur_h = new_h;
    g_wl.configured = true;
    if (changed && new_w > 0u && new_h > 0u) {
        ev_push(EV_RESIZE, (int32_t)new_w, (int32_t)new_h, 0, 0, 0);
    }
}

static void on_layer_surface_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    (void)data; (void)ls;
    g_wl.closed = true;
    ev_push(EV_CLOSE, 0, 0, 0, 0, 0);
}

static const struct zwlr_layer_surface_v1_listener g_layer_surface_listener = {
    .configure = on_layer_surface_configure,
    .closed = on_layer_surface_closed,
};

static void on_buffer_release(void *data, struct wl_buffer *buf) {
    (void)buf;
    WlShmSlot *slot = (WlShmSlot *)data;
    if (slot != NULL) {
        slot->busy = false;
    }
}

static const struct wl_buffer_listener g_wl_buffer_listener = {
    .release = on_buffer_release,
};

/* ------------------------------------------------------------------------- */
/* Registry listener                                                         */
/* ------------------------------------------------------------------------- */

static void on_registry_global(
    void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version
) {
    (void)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        uint32_t v = version < 6u ? version : 6u;
        g_wl.compositor_version = v;
        g_wl.compositor = (struct wl_compositor *)wl_registry_bind(reg, name, &wl_compositor_interface, v);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        g_wl.shm = (struct wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        if (g_wl.seat == NULL) {
            uint32_t v = version < 5u ? version : 5u;
            g_wl.seat_version = v;
            g_wl.seat = (struct wl_seat *)wl_registry_bind(reg, name, &wl_seat_interface, v);
            if (g_wl.seat != NULL) {
                wl_seat_add_listener(g_wl.seat, &g_wl_seat_listener, NULL);
            }
        }
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        uint32_t v = version < 5u ? version : 5u;
        g_wl.xdg_wm_base = (struct xdg_wm_base *)wl_registry_bind(reg, name, &xdg_wm_base_interface, v);
        if (g_wl.xdg_wm_base != NULL) {
            xdg_wm_base_add_listener(g_wl.xdg_wm_base, &g_xdg_wm_base_listener, NULL);
        }
    } else if (strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0) {
        g_wl.decoration_mgr = (struct zxdg_decoration_manager_v1 *)wl_registry_bind(
            reg, name, &zxdg_decoration_manager_v1_interface, 1u
        );
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        uint32_t v = version < 4u ? version : 4u;
        g_wl.layer_shell = (struct zwlr_layer_shell_v1 *)wl_registry_bind(
            reg, name, &zwlr_layer_shell_v1_interface, v
        );
    } else if (strcmp(iface, zxdg_output_manager_v1_interface.name) == 0) {
        uint32_t v = version < 3u ? version : 3u;
        g_wl.xdg_output_version = v;
        g_wl.xdg_output_mgr = (struct zxdg_output_manager_v1 *)wl_registry_bind(
            reg, name, &zxdg_output_manager_v1_interface, v
        );
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        if (g_wl.output_count < WL_MAX_OUTPUTS) {
            uint32_t v = version < 4u ? version : 4u;
            WlOutputEntry *e = &g_wl.outputs[g_wl.output_count++];
            memset(e, 0, sizeof(*e));
            e->scale = 1;
            e->wl_output_version = v;
            e->wl_output = (struct wl_output *)wl_registry_bind(reg, name, &wl_output_interface, v);
            if (e->wl_output != NULL) {
                wl_output_add_listener(e->wl_output, &g_wl_output_listener, e);
            }
        }
    }
}

static void on_registry_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener g_wl_registry_listener = {
    .global = on_registry_global,
    .global_remove = on_registry_global_remove,
};

/* ------------------------------------------------------------------------- */
/* SHM slot management                                                       */
/* ------------------------------------------------------------------------- */

static void destroy_shm_slot(WlShmSlot *slot) {
    if (slot->wl_buf != NULL) {
        wl_buffer_destroy(slot->wl_buf);
        slot->wl_buf = NULL;
    }
    if (slot->data != NULL) {
        munmap(slot->data, slot->size);
        slot->data = NULL;
    }
    slot->size = 0u;
    slot->w = 0u;
    slot->h = 0u;
    slot->busy = false;
}

static WlShmSlot *acquire_shm_slot(uint32_t w, uint32_t h) {
    if (g_wl.shm == NULL || w == 0u || h == 0u) {
        return NULL;
    }
    uint64_t size64 = (uint64_t)w * (uint64_t)h * 4ULL;
    if (size64 == 0ULL || size64 > (uint64_t)INT32_MAX) {
        return NULL;
    }
    size_t size = (size_t)size64;

    /* Drain any pending buffer.release events before picking a slot */
    wl_display_dispatch_pending(g_wl.display);

    WlShmSlot *slot = NULL;
    for (int attempt = 0; attempt < 2 && slot == NULL; attempt++) {
        for (size_t i = 0; i < WL_SHM_SLOTS; i++) {
            if (!g_wl.slots[i].busy) {
                slot = &g_wl.slots[i];
                break;
            }
        }
        if (slot == NULL) {
            wl_display_roundtrip(g_wl.display);
        }
    }
    if (slot == NULL) {
        return NULL;
    }

    if (slot->wl_buf != NULL && slot->w == w && slot->h == h) {
        return slot;
    }

    destroy_shm_slot(slot);

    int fd = memfd_create("enquadre-fb", MFD_CLOEXEC);
    if (fd < 0) {
        return NULL;
    }
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return NULL;
    }
    void *mapped = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        close(fd);
        return NULL;
    }

    struct wl_shm_pool *pool = wl_shm_create_pool(g_wl.shm, fd, (int32_t)size);
    close(fd);
    if (pool == NULL) {
        munmap(mapped, size);
        return NULL;
    }

    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, (int32_t)w, (int32_t)h, (int32_t)(w * 4u), WL_SHM_FORMAT_ARGB8888
    );
    wl_shm_pool_destroy(pool);
    if (buf == NULL) {
        munmap(mapped, size);
        return NULL;
    }

    wl_buffer_add_listener(buf, &g_wl_buffer_listener, slot);
    slot->wl_buf = buf;
    slot->data = (uint8_t *)mapped;
    slot->size = size;
    slot->w = w;
    slot->h = h;
    slot->busy = false;
    return slot;
}

static void commit_slot(WlShmSlot *slot) {
    slot->busy = true;
    wl_surface_attach(g_wl.surface, slot->wl_buf, 0, 0);
    if (g_wl.compositor_version >= 4u) {
        wl_surface_damage_buffer(g_wl.surface, 0, 0, (int32_t)slot->w, (int32_t)slot->h);
    } else {
        wl_surface_damage(g_wl.surface, 0, 0, (int32_t)slot->w, (int32_t)slot->h);
    }
    wl_surface_commit(g_wl.surface);
    wl_display_flush(g_wl.display);
}

/* ------------------------------------------------------------------------- */
/* Window lifecycle helpers                                                  */
/* ------------------------------------------------------------------------- */

void enquadre_wl_close(void) {
    for (size_t i = 0; i < WL_SHM_SLOTS; i++) {
        destroy_shm_slot(&g_wl.slots[i]);
    }
    if (g_wl.xdg_decoration != NULL) {
        zxdg_toplevel_decoration_v1_destroy(g_wl.xdg_decoration);
    }
    if (g_wl.xdg_toplevel != NULL) {
        xdg_toplevel_destroy(g_wl.xdg_toplevel);
    }
    if (g_wl.xdg_surface != NULL) {
        xdg_surface_destroy(g_wl.xdg_surface);
    }
    if (g_wl.layer_surface != NULL) {
        zwlr_layer_surface_v1_destroy(g_wl.layer_surface);
    }
    if (g_wl.surface != NULL) {
        wl_surface_destroy(g_wl.surface);
    }
    if (g_wl.cursor_surface != NULL) {
        wl_surface_destroy(g_wl.cursor_surface);
    }
    if (g_wl.cursor_theme != NULL) {
        wl_cursor_theme_destroy(g_wl.cursor_theme);
    }
    if (g_wl.pointer != NULL) {
        wl_pointer_destroy(g_wl.pointer);
    }
    if (g_wl.keyboard != NULL) {
        wl_keyboard_destroy(g_wl.keyboard);
    }
    if (g_wl.xkb_state != NULL) {
        xkb_state_unref(g_wl.xkb_state);
    }
    if (g_wl.xkb_keymap != NULL) {
        xkb_keymap_unref(g_wl.xkb_keymap);
    }
    if (g_wl.xkb_ctx != NULL) {
        xkb_context_unref(g_wl.xkb_ctx);
    }
    for (size_t i = 0; i < g_wl.output_count; i++) {
        if (g_wl.outputs[i].xdg_output != NULL) {
            zxdg_output_v1_destroy(g_wl.outputs[i].xdg_output);
        }
        if (g_wl.outputs[i].wl_output != NULL) {
#ifdef WL_OUTPUT_RELEASE_SINCE_VERSION
            if (g_wl.outputs[i].wl_output_version >= WL_OUTPUT_RELEASE_SINCE_VERSION) {
                wl_output_release(g_wl.outputs[i].wl_output);
            } else {
                wl_output_destroy(g_wl.outputs[i].wl_output);
            }
#else
            wl_output_destroy(g_wl.outputs[i].wl_output);
#endif
        }
    }
    if (g_wl.xdg_output_mgr != NULL) {
        zxdg_output_manager_v1_destroy(g_wl.xdg_output_mgr);
    }
    if (g_wl.layer_shell != NULL) {
        zwlr_layer_shell_v1_destroy(g_wl.layer_shell);
    }
    if (g_wl.decoration_mgr != NULL) {
        zxdg_decoration_manager_v1_destroy(g_wl.decoration_mgr);
    }
    if (g_wl.xdg_wm_base != NULL) {
        xdg_wm_base_destroy(g_wl.xdg_wm_base);
    }
    if (g_wl.seat != NULL) {
        wl_seat_destroy(g_wl.seat);
    }
    if (g_wl.shm != NULL) {
        wl_shm_destroy(g_wl.shm);
    }
    if (g_wl.compositor != NULL) {
        wl_compositor_destroy(g_wl.compositor);
    }
    if (g_wl.registry != NULL) {
        wl_registry_destroy(g_wl.registry);
    }
    if (g_wl.display != NULL) {
        wl_display_disconnect(g_wl.display);
    }
    memset(&g_wl, 0, sizeof(g_wl));
}

static bool wl_connect_and_bind(void) {
    enquadre_wl_close();
    g_wl.cur_scale_milli = 1000u;

    g_wl.display = wl_display_connect(NULL);
    if (g_wl.display == NULL) {
        return false;
    }
    g_wl.registry = wl_display_get_registry(g_wl.display);
    if (g_wl.registry == NULL) {
        enquadre_wl_close();
        return false;
    }
    wl_registry_add_listener(g_wl.registry, &g_wl_registry_listener, NULL);
    if (wl_display_roundtrip(g_wl.display) < 0) {
        enquadre_wl_close();
        return false;
    }
    if (g_wl.compositor == NULL || g_wl.shm == NULL) {
        enquadre_wl_close();
        return false;
    }

    if (g_wl.xdg_output_mgr != NULL && g_wl.xdg_output_version >= 2u) {
        for (size_t i = 0; i < g_wl.output_count; i++) {
            if (g_wl.outputs[i].wl_output != NULL) {
                g_wl.outputs[i].xdg_output = zxdg_output_manager_v1_get_xdg_output(
                    g_wl.xdg_output_mgr, g_wl.outputs[i].wl_output
                );
                if (g_wl.outputs[i].xdg_output != NULL) {
                    zxdg_output_v1_add_listener(
                        g_wl.outputs[i].xdg_output, &g_wl_xdg_output_listener, &g_wl.outputs[i]
                    );
                }
            }
        }
    }

    if (wl_display_roundtrip(g_wl.display) < 0) {
        enquadre_wl_close();
        return false;
    }

    g_wl.cursor_theme = wl_cursor_theme_load(NULL, 24, g_wl.shm);
    g_wl.cursor_surface = wl_compositor_create_surface(g_wl.compositor);
    return true;
}

static void copy_cstr(char *dst, size_t dst_cap, const uint8_t *src, size_t src_len, const char *fallback) {
    if (src != NULL && src_len > 0u) {
        size_t n = src_len < (dst_cap - 1u) ? src_len : (dst_cap - 1u);
        memcpy(dst, src, n);
        dst[n] = '\0';
    } else {
        snprintf(dst, dst_cap, "%s", fallback);
    }
}

/* ------------------------------------------------------------------------- */
/* Exported Wayland window API                                               */
/* ------------------------------------------------------------------------- */

uint32_t enquadre_wl_open_layer(
    const uint8_t *output_ptr,
    size_t output_len,
    const uint8_t *ns_ptr,
    size_t ns_len,
    uint32_t width,
    uint32_t height
) {
    if (!wl_connect_and_bind()) {
        return 0u;
    }
    if (g_wl.layer_shell == NULL) {
        enquadre_wl_close();
        return 0u;
    }

    struct wl_output *target_output = NULL;
    int32_t target_scale = 1;
    if (g_wl.output_count > 0u) {
        if (output_ptr != NULL && output_len > 0u) {
            for (size_t i = 0; i < g_wl.output_count; i++) {
                size_t nlen = strlen(g_wl.outputs[i].name);
                if (nlen == output_len && memcmp(g_wl.outputs[i].name, output_ptr, output_len) == 0) {
                    target_output = g_wl.outputs[i].wl_output;
                    target_scale = g_wl.outputs[i].scale > 0 ? g_wl.outputs[i].scale : 1;
                    break;
                }
            }
        }
        if (target_output == NULL) {
            target_output = g_wl.outputs[0].wl_output;
            target_scale = g_wl.outputs[0].scale > 0 ? g_wl.outputs[0].scale : 1;
        }
    }
    g_wl.cur_scale_milli = (uint32_t)target_scale * 1000u;
    g_wl.cur_w = width;
    g_wl.cur_h = height;
    g_wl.cursor_kind = 1u; /* crosshair */

    g_wl.surface = wl_compositor_create_surface(g_wl.compositor);
    if (g_wl.surface == NULL) {
        enquadre_wl_close();
        return 0u;
    }
    wl_surface_add_listener(g_wl.surface, &g_wl_surface_listener, NULL);

    char ns_buf[128];
    copy_cstr(ns_buf, sizeof(ns_buf), ns_ptr, ns_len, "enquadre");

    g_wl.layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        g_wl.layer_shell,
        g_wl.surface,
        target_output,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
        ns_buf
    );
    if (g_wl.layer_surface == NULL) {
        enquadre_wl_close();
        return 0u;
    }
    zwlr_layer_surface_v1_add_listener(g_wl.layer_surface, &g_layer_surface_listener, NULL);

    zwlr_layer_surface_v1_set_anchor(
        g_wl.layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT
    );
    zwlr_layer_surface_v1_set_exclusive_zone(g_wl.layer_surface, -1);
    zwlr_layer_surface_v1_set_size(g_wl.layer_surface, 0u, 0u);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        g_wl.layer_surface,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
    );
    wl_surface_commit(g_wl.surface);

    while (!g_wl.configured && !g_wl.closed) {
        if (wl_display_dispatch(g_wl.display) < 0) {
            enquadre_wl_close();
            return 0u;
        }
    }
    if (g_wl.closed) {
        enquadre_wl_close();
        return 0u;
    }
    if (g_wl.cur_w == 0u) {
        g_wl.cur_w = width;
    }
    if (g_wl.cur_h == 0u) {
        g_wl.cur_h = height;
    }
    return 1u;
}

uint32_t enquadre_wl_open_xdg(
    const uint8_t *title_ptr,
    size_t title_len,
    const uint8_t *app_id_ptr,
    size_t app_id_len,
    uint32_t width,
    uint32_t height,
    uint32_t min_w,
    uint32_t min_h
) {
    if (!wl_connect_and_bind()) {
        return 0u;
    }
    if (g_wl.xdg_wm_base == NULL) {
        enquadre_wl_close();
        return 0u;
    }

    g_wl.cur_w = width;
    g_wl.cur_h = height;
    g_wl.cursor_kind = 0u; /* left_ptr */

    g_wl.surface = wl_compositor_create_surface(g_wl.compositor);
    if (g_wl.surface == NULL) {
        enquadre_wl_close();
        return 0u;
    }
    wl_surface_add_listener(g_wl.surface, &g_wl_surface_listener, NULL);

    g_wl.xdg_surface = xdg_wm_base_get_xdg_surface(g_wl.xdg_wm_base, g_wl.surface);
    if (g_wl.xdg_surface == NULL) {
        enquadre_wl_close();
        return 0u;
    }
    xdg_surface_add_listener(g_wl.xdg_surface, &g_xdg_surface_listener, NULL);

    g_wl.xdg_toplevel = xdg_surface_get_toplevel(g_wl.xdg_surface);
    if (g_wl.xdg_toplevel == NULL) {
        enquadre_wl_close();
        return 0u;
    }
    xdg_toplevel_add_listener(g_wl.xdg_toplevel, &g_xdg_toplevel_listener, NULL);

    char title_buf[256];
    char app_id_buf[128];
    copy_cstr(title_buf, sizeof(title_buf), title_ptr, title_len, "Enquadre");
    copy_cstr(app_id_buf, sizeof(app_id_buf), app_id_ptr, app_id_len, "enquadre");

    xdg_toplevel_set_title(g_wl.xdg_toplevel, title_buf);
    xdg_toplevel_set_app_id(g_wl.xdg_toplevel, app_id_buf);
    if (min_w > 0u || min_h > 0u) {
        xdg_toplevel_set_min_size(g_wl.xdg_toplevel, (int32_t)min_w, (int32_t)min_h);
    }

    if (g_wl.decoration_mgr != NULL) {
        g_wl.xdg_decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
            g_wl.decoration_mgr, g_wl.xdg_toplevel
        );
        if (g_wl.xdg_decoration != NULL) {
            zxdg_toplevel_decoration_v1_add_listener(g_wl.xdg_decoration, &g_decoration_listener, NULL);
            zxdg_toplevel_decoration_v1_set_mode(
                g_wl.xdg_decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
            );
        }
    }

    wl_surface_commit(g_wl.surface);

    while (!g_wl.configured && !g_wl.closed) {
        if (wl_display_dispatch(g_wl.display) < 0) {
            enquadre_wl_close();
            return 0u;
        }
    }
    if (g_wl.closed) {
        enquadre_wl_close();
        return 0u;
    }
    return 1u;
}

void enquadre_wl_set_cursor(uint32_t kind) {
    g_wl.cursor_kind = kind;
    if (g_wl.pointer_inside) {
        apply_cursor();
        if (g_wl.display != NULL) {
            wl_display_flush(g_wl.display);
        }
    }
}

void enquadre_wl_get_size(uint32_t *out_dims, size_t len) {
    if (out_dims == NULL) {
        return;
    }
    if (len >= 1u) {
        out_dims[0] = g_wl.cur_w;
    }
    if (len >= 2u) {
        out_dims[1] = g_wl.cur_h;
    }
    if (len >= 3u) {
        out_dims[2] = g_wl.cur_scale_milli > 0u ? g_wl.cur_scale_milli : 1000u;
    }
}

uint32_t enquadre_wl_present_rgba(
    const uint8_t *rgba_ptr,
    size_t rgba_len,
    uint32_t w,
    uint32_t h
) {
    if (g_wl.display == NULL || g_wl.surface == NULL || rgba_ptr == NULL || w == 0u || h == 0u) {
        return 0u;
    }
    uint64_t expected = (uint64_t)w * (uint64_t)h * 4ULL;
    if ((uint64_t)rgba_len < expected) {
        return 0u;
    }

    WlShmSlot *slot = acquire_shm_slot(w, h);
    if (slot == NULL) {
        return 0u;
    }

    size_t npix = (size_t)w * (size_t)h;
    uint32_t * restrict dst = (uint32_t *)slot->data;
    const uint8_t * restrict src = rgba_ptr;
    for (size_t i = 0; i < npix; i++) {
        size_t o = i * 4u;
        dst[i] = 0xFF000000u |
                 ((uint32_t)src[o + 0u] << 16u) |
                 ((uint32_t)src[o + 1u] << 8u) |
                 (uint32_t)src[o + 2u];
    }

    commit_slot(slot);
    return 1u;
}

static void fill_argb_rect(
    uint32_t *fb,
    uint32_t fb_w,
    uint32_t fb_h,
    int32_t rx,
    int32_t ry,
    int32_t rw,
    int32_t rh,
    uint32_t color
) {
    if (rw <= 0 || rh <= 0) {
        return;
    }
    int32_t x0 = rx < 0 ? 0 : rx;
    int32_t y0 = ry < 0 ? 0 : ry;
    int64_t x1_64 = (int64_t)rx + (int64_t)rw;
    int64_t y1_64 = (int64_t)ry + (int64_t)rh;
    int32_t x1 = x1_64 > (int64_t)fb_w ? (int32_t)fb_w : (int32_t)x1_64;
    int32_t y1 = y1_64 > (int64_t)fb_h ? (int32_t)fb_h : (int32_t)y1_64;
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    for (int32_t y = y0; y < y1; y++) {
        uint32_t *row = fb + (size_t)y * (size_t)fb_w;
        for (int32_t x = x0; x < x1; x++) {
            row[x] = color;
        }
    }
}

static void blit_rgba_over_argb(
    uint32_t *fb,
    uint32_t fb_w,
    uint32_t fb_h,
    int32_t dx,
    int32_t dy,
    const uint8_t *src_rgba,
    uint32_t sw,
    uint32_t sh
) {
    int32_t sx0 = dx < 0 ? -dx : 0;
    int32_t sy0 = dy < 0 ? -dy : 0;
    int32_t sx1 = (int32_t)sw;
    int32_t sy1 = (int32_t)sh;
    if ((int64_t)dx + (int64_t)sx1 > (int64_t)fb_w) {
        sx1 = (int32_t)((int64_t)fb_w - (int64_t)dx);
    }
    if ((int64_t)dy + (int64_t)sy1 > (int64_t)fb_h) {
        sy1 = (int32_t)((int64_t)fb_h - (int64_t)dy);
    }
    if (sx0 >= sx1 || sy0 >= sy1) {
        return;
    }

    for (int32_t sy = sy0; sy < sy1; sy++) {
        uint32_t *dst_row = fb + (size_t)(dy + sy) * (size_t)fb_w;
        const uint8_t *src_row = src_rgba + (size_t)sy * (size_t)sw * 4u;
        for (int32_t sx = sx0; sx < sx1; sx++) {
            size_t o = (size_t)sx * 4u;
            uint32_t a = src_row[o + 3u];
            if (a == 0u) {
                continue;
            }
            uint32_t sr = src_row[o + 0u];
            uint32_t sg = src_row[o + 1u];
            uint32_t sb = src_row[o + 2u];
            int32_t px = dx + sx;
            if (a == 255u) {
                dst_row[px] = 0xFF000000u | (sr << 16u) | (sg << 8u) | sb;
            } else {
                uint32_t inv = 255u - a;
                uint32_t d = dst_row[px];
                uint32_t dr = (d >> 16u) & 0xFFu;
                uint32_t dg = (d >> 8u) & 0xFFu;
                uint32_t db = d & 0xFFu;
                uint32_t r = (sr * a + dr * inv + 127u) / 255u;
                uint32_t g = (sg * a + dg * inv + 127u) / 255u;
                uint32_t b = (sb * a + db * inv + 127u) / 255u;
                dst_row[px] = 0xFF000000u | (r << 16u) | (g << 8u) | b;
            }
        }
    }
}

uint32_t enquadre_wl_present_capture(
    const uint8_t *src_rgba,
    size_t src_len,
    uint32_t src_w,
    uint32_t src_h,
    uint32_t win_w,
    uint32_t win_h,
    const int32_t *params,
    size_t params_len,
    const uint8_t *mag_rgba,
    size_t mag_len,
    const uint8_t *bar_rgba,
    size_t bar_len
) {
    if (g_wl.display == NULL || g_wl.surface == NULL || src_rgba == NULL ||
        params == NULL || params_len < 13u ||
        src_w == 0u || src_h == 0u || win_w == 0u || win_h == 0u) {
        return 0u;
    }
    uint64_t expected_src = (uint64_t)src_w * (uint64_t)src_h * 4ULL;
    if ((uint64_t)src_len < expected_src) {
        return 0u;
    }

    WlShmSlot *slot = acquire_shm_slot(win_w, win_h);
    if (slot == NULL) {
        return 0u;
    }

    int32_t sel_x   = params[0];
    int32_t sel_y   = params[1];
    int32_t sel_w   = params[2];
    int32_t sel_h   = params[3];
    int32_t has_sel = params[4];
    int32_t mag_x   = params[5];
    int32_t mag_y   = params[6];
    int32_t mag_w   = params[7];
    int32_t mag_h   = params[8];
    int32_t bar_x   = params[9];
    int32_t bar_y   = params[10];
    int32_t bar_w   = params[11];
    int32_t bar_h   = params[12];

    bool active_sel = (has_sel != 0 && sel_w > 0 && sel_h > 0);
    uint32_t dim = (has_sel == 2) ? 164u : 124u;

    uint32_t sx0 = 0u, sy0 = 0u, sx1 = 0u, sy1 = 0u;
    if (active_sel) {
        int32_t cx0 = sel_x < 0 ? 0 : sel_x;
        int32_t cy0 = sel_y < 0 ? 0 : sel_y;
        int64_t cx1 = (int64_t)sel_x + (int64_t)sel_w;
        int64_t cy1 = (int64_t)sel_y + (int64_t)sel_h;
        if (cx1 > (int64_t)win_w) cx1 = (int64_t)win_w;
        if (cy1 > (int64_t)win_h) cy1 = (int64_t)win_h;
        if (cx0 < cx1 && cy0 < cy1) {
            sx0 = (uint32_t)cx0;
            sy0 = (uint32_t)cy0;
            sx1 = (uint32_t)cx1;
            sy1 = (uint32_t)cy1;
        } else {
            active_sel = false;
        }
    }

    uint32_t * restrict fb = (uint32_t *)slot->data;

    if (src_w == win_w && src_h == win_h) {
        for (uint32_t y = 0u; y < win_h; y++) {
            uint32_t * restrict dst_row = fb + (size_t)y * (size_t)win_w;
            const uint8_t * restrict src_row = src_rgba + (size_t)y * (size_t)src_w * 4u;
            if (!active_sel || y < sy0 || y >= sy1) {
                for (uint32_t x = 0u; x < win_w; x++) {
                    size_t o = (size_t)x * 4u;
                    uint32_t r = ((uint32_t)src_row[o + 0u] * dim) >> 8u;
                    uint32_t g = ((uint32_t)src_row[o + 1u] * dim) >> 8u;
                    uint32_t b = ((uint32_t)src_row[o + 2u] * dim) >> 8u;
                    dst_row[x] = 0xFF000000u | (r << 16u) | (g << 8u) | b;
                }
            } else {
                for (uint32_t x = 0u; x < sx0; x++) {
                    size_t o = (size_t)x * 4u;
                    uint32_t r = ((uint32_t)src_row[o + 0u] * dim) >> 8u;
                    uint32_t g = ((uint32_t)src_row[o + 1u] * dim) >> 8u;
                    uint32_t b = ((uint32_t)src_row[o + 2u] * dim) >> 8u;
                    dst_row[x] = 0xFF000000u | (r << 16u) | (g << 8u) | b;
                }
                for (uint32_t x = sx0; x < sx1; x++) {
                    size_t o = (size_t)x * 4u;
                    dst_row[x] = 0xFF000000u |
                                 ((uint32_t)src_row[o + 0u] << 16u) |
                                 ((uint32_t)src_row[o + 1u] << 8u) |
                                 (uint32_t)src_row[o + 2u];
                }
                for (uint32_t x = sx1; x < win_w; x++) {
                    size_t o = (size_t)x * 4u;
                    uint32_t r = ((uint32_t)src_row[o + 0u] * dim) >> 8u;
                    uint32_t g = ((uint32_t)src_row[o + 1u] * dim) >> 8u;
                    uint32_t b = ((uint32_t)src_row[o + 2u] * dim) >> 8u;
                    dst_row[x] = 0xFF000000u | (r << 16u) | (g << 8u) | b;
                }
            }
        }
    } else {
        for (uint32_t y = 0u; y < win_h; y++) {
            uint32_t sy = (uint32_t)(((uint64_t)y * (uint64_t)src_h) / (uint64_t)win_h);
            uint32_t * restrict dst_row = fb + (size_t)y * (size_t)win_w;
            const uint8_t * restrict src_row = src_rgba + (size_t)sy * (size_t)src_w * 4u;
            bool in_y = active_sel && y >= sy0 && y < sy1;
            for (uint32_t x = 0u; x < win_w; x++) {
                uint32_t sx = (uint32_t)(((uint64_t)x * (uint64_t)src_w) / (uint64_t)win_w);
                size_t o = (size_t)sx * 4u;
                if (in_y && x >= sx0 && x < sx1) {
                    dst_row[x] = 0xFF000000u |
                                 ((uint32_t)src_row[o + 0u] << 16u) |
                                 ((uint32_t)src_row[o + 1u] << 8u) |
                                 (uint32_t)src_row[o + 2u];
                } else {
                    uint32_t r = ((uint32_t)src_row[o + 0u] * dim) >> 8u;
                    uint32_t g = ((uint32_t)src_row[o + 1u] * dim) >> 8u;
                    uint32_t b = ((uint32_t)src_row[o + 2u] * dim) >> 8u;
                    dst_row[x] = 0xFF000000u | (r << 16u) | (g << 8u) | b;
                }
            }
        }
    }

    if (active_sel) {
        uint32_t border_col = (has_sel == 2) ? 0xFF7DD3FCu : 0xFFF4F5F7u;
        /* 2px crisp border around selection */
        fill_argb_rect(fb, win_w, win_h, sel_x, sel_y, sel_w, 2, border_col);
        fill_argb_rect(fb, win_w, win_h, sel_x, sel_y + sel_h - 2, sel_w, 2, border_col);
        fill_argb_rect(fb, win_w, win_h, sel_x, sel_y, 2, sel_h, border_col);
        fill_argb_rect(fb, win_w, win_h, sel_x + sel_w - 2, sel_y, 2, sel_h, border_col);

        if (has_sel == 1) {
            /* 6x6 corner handles */
            fill_argb_rect(fb, win_w, win_h, sel_x - 3, sel_y - 3, 6, 6, 0xFFF4F5F7u);
            fill_argb_rect(fb, win_w, win_h, sel_x + sel_w - 3, sel_y - 3, 6, 6, 0xFFF4F5F7u);
            fill_argb_rect(fb, win_w, win_h, sel_x - 3, sel_y + sel_h - 3, 6, 6, 0xFFF4F5F7u);
            fill_argb_rect(fb, win_w, win_h, sel_x + sel_w - 3, sel_y + sel_h - 3, 6, 6, 0xFFF4F5F7u);
        }
    }

    if (mag_rgba != NULL && mag_w > 0 && mag_h > 0 &&
        (uint64_t)mag_len >= (uint64_t)(uint32_t)mag_w * (uint64_t)(uint32_t)mag_h * 4ULL) {
        blit_rgba_over_argb(fb, win_w, win_h, mag_x, mag_y, mag_rgba, (uint32_t)mag_w, (uint32_t)mag_h);
    }

    if (bar_rgba != NULL && bar_w > 0 && bar_h > 0 &&
        (uint64_t)bar_len >= (uint64_t)(uint32_t)bar_w * (uint64_t)(uint32_t)bar_h * 4ULL) {
        blit_rgba_over_argb(fb, win_w, win_h, bar_x, bar_y, bar_rgba, (uint32_t)bar_w, (uint32_t)bar_h);
    }

    commit_slot(slot);
    return 1u;
}

uint32_t enquadre_wl_poll_events(int32_t *out_ev, size_t out_len, int32_t wait_ms) {
    if (g_wl.display == NULL || out_ev == NULL || out_len < 6u) {
        return 0u;
    }

    if (wl_display_dispatch_pending(g_wl.display) < 0) {
        ev_push(EV_CLOSE, 0, 0, 0, 0, 0);
    }

    if (g_wl.ev_count == 0u) {
        bool read_prepared = false;
        while (wl_display_prepare_read(g_wl.display) != 0) {
            if (wl_display_dispatch_pending(g_wl.display) < 0) {
                ev_push(EV_CLOSE, 0, 0, 0, 0, 0);
                break;
            }
            if (g_wl.ev_count > 0u) {
                break;
            }
        }
        if (g_wl.ev_count == 0u) {
            read_prepared = true;
        }
        if (read_prepared) {
            if (wl_display_flush(g_wl.display) < 0 && errno != EAGAIN) {
                wl_display_cancel_read(g_wl.display);
                ev_push(EV_CLOSE, 0, 0, 0, 0, 0);
            } else {
                struct pollfd pfd;
                pfd.fd = wl_display_get_fd(g_wl.display);
                pfd.events = POLLIN;
                pfd.revents = 0;
                int timeout = wait_ms < 0 ? -1 : wait_ms;
                int pr = poll(&pfd, 1, timeout);
                if (pr > 0 && (pfd.revents & POLLIN) != 0) {
                    if (wl_display_read_events(g_wl.display) < 0) {
                        ev_push(EV_CLOSE, 0, 0, 0, 0, 0);
                    } else if (wl_display_dispatch_pending(g_wl.display) < 0) {
                        ev_push(EV_CLOSE, 0, 0, 0, 0, 0);
                    }
                } else {
                    wl_display_cancel_read(g_wl.display);
                    if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                        ev_push(EV_CLOSE, 0, 0, 0, 0, 0);
                    }
                }
            }
        }
    }

    size_t max_ev = out_len / 6u;
    size_t written = 0u;
    while (written < max_ev && g_wl.ev_count > 0u) {
        const WlEvItem *it = &g_wl.ev_ring[g_wl.ev_head];
        memcpy(out_ev + written * 6u, it->v, 6u * sizeof(int32_t));
        g_wl.ev_head = (g_wl.ev_head + 1u) % WL_EV_CAP;
        g_wl.ev_count--;
        written++;
    }
    return (uint32_t)written;
}

/* ------------------------------------------------------------------------- */
/* FreeType + Fontconfig anti-aliased text rasterizer                        */
/* ------------------------------------------------------------------------- */

#define FT_CACHE_SIZE 512u

typedef struct {
    bool valid;
    uint32_t px_size;
    uint32_t codepoint;
    int32_t bitmap_left;
    int32_t bitmap_top;
    uint32_t width;
    uint32_t rows;
    int32_t advance_x;
    int32_t ascender;
    uint8_t *alpha;
} FtGlyphEntry;

typedef struct {
    bool initialized;
    bool failed;
    FT_Library lib;
    FT_Face face;
    uint32_t cur_px_size;
    int32_t cur_ascender;
    FtGlyphEntry cache[FT_CACHE_SIZE];
} FtState;

static FtState g_ft;

static bool ft_ensure_init(void) {
    if (g_ft.initialized) {
        return true;
    }
    if (g_ft.failed) {
        return false;
    }
    if (FT_Init_FreeType(&g_ft.lib) != 0) {
        g_ft.failed = true;
        return false;
    }

    char font_path[1024];
    font_path[0] = '\0';

    FcConfig *fc_cfg = FcInitLoadConfigAndFonts();
    if (fc_cfg != NULL) {
        FcPattern *pat = FcNameParse((const FcChar8 *)"sans-serif");
        if (pat != NULL) {
            FcConfigSubstitute(fc_cfg, pat, FcMatchPattern);
            FcDefaultSubstitute(pat);
            FcResult res = FcResultNoMatch;
            FcPattern *match = FcFontMatch(fc_cfg, pat, &res);
            if (match != NULL) {
                FcChar8 *file = NULL;
                if (FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch && file != NULL) {
                    snprintf(font_path, sizeof(font_path), "%s", (const char *)file);
                }
                FcPatternDestroy(match);
            }
            FcPatternDestroy(pat);
        }
        FcConfigDestroy(fc_cfg);
    }

    if (font_path[0] != '\0' && FT_New_Face(g_ft.lib, font_path, 0, &g_ft.face) == 0) {
        g_ft.initialized = true;
        return true;
    }

    static const char *const fallbacks[] = {
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
        NULL
    };
    for (size_t i = 0; fallbacks[i] != NULL; i++) {
        if (FT_New_Face(g_ft.lib, fallbacks[i], 0, &g_ft.face) == 0) {
            g_ft.initialized = true;
            return true;
        }
    }

    FT_Done_FreeType(g_ft.lib);
    g_ft.lib = NULL;
    g_ft.failed = true;
    return false;
}

static bool ft_set_px_size(uint32_t px_size) {
    if (px_size == 0u) {
        return false;
    }
    if (g_ft.cur_px_size == px_size) {
        return true;
    }
    if (FT_Set_Pixel_Sizes(g_ft.face, 0u, px_size) != 0) {
        return false;
    }
    g_ft.cur_px_size = px_size;
    g_ft.cur_ascender = (int32_t)((g_ft.face->size->metrics.ascender + 32) >> 6);
    if (g_ft.cur_ascender <= 0) {
        g_ft.cur_ascender = (int32_t)((px_size * 4u) / 5u);
    }
    return true;
}

static const FtGlyphEntry *ft_get_glyph(uint32_t px_size, uint32_t cp) {
    uint32_t idx = ((px_size * 2654435761u) ^ (cp * 2246822519u)) & (FT_CACHE_SIZE - 1u);
    FtGlyphEntry *e = &g_ft.cache[idx];
    if (e->valid && e->px_size == px_size && e->codepoint == cp) {
        return e;
    }

    if (!ft_set_px_size(px_size)) {
        return NULL;
    }
    if (FT_Load_Char(g_ft.face, (FT_ULong)cp, FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL) != 0) {
        return NULL;
    }

    free(e->alpha);
    e->alpha = NULL;

    FT_GlyphSlot slot = g_ft.face->glyph;
    FT_Bitmap *bm = &slot->bitmap;
    uint32_t w = bm->width;
    uint32_t h = bm->rows;

    if (w > 0u && h > 0u && bm->buffer != NULL) {
        size_t nbytes = (size_t)w * (size_t)h;
        e->alpha = (uint8_t *)malloc(nbytes);
        if (e->alpha == NULL) {
            e->valid = false;
            return NULL;
        }
        int pitch = bm->pitch;
        for (uint32_t row = 0u; row < h; row++) {
            const uint8_t *src_row = pitch >= 0
                ? (bm->buffer + (size_t)row * (size_t)pitch)
                : (bm->buffer + (size_t)(h - 1u - row) * (size_t)(-pitch));
            memcpy(e->alpha + (size_t)row * (size_t)w, src_row, (size_t)w);
        }
    }

    e->valid = true;
    e->px_size = px_size;
    e->codepoint = cp;
    e->bitmap_left = (int32_t)slot->bitmap_left;
    e->bitmap_top = (int32_t)slot->bitmap_top;
    e->width = w;
    e->rows = h;
    e->advance_x = (int32_t)((slot->advance.x + 32) >> 6);
    e->ascender = g_ft.cur_ascender;
    return e;
}

static uint32_t utf8_next(const uint8_t *s, size_t len, size_t *pos) {
    if (*pos >= len) {
        return 0u;
    }
    uint8_t b0 = s[*pos];
    if (b0 < 0x80u) {
        (*pos) += 1u;
        return (uint32_t)b0;
    }
    if ((b0 & 0xE0u) == 0xC0u && *pos + 1u < len) {
        uint8_t b1 = s[*pos + 1u];
        if ((b1 & 0xC0u) == 0x80u) {
            (*pos) += 2u;
            return (((uint32_t)(b0 & 0x1Fu)) << 6u) | (uint32_t)(b1 & 0x3Fu);
        }
    } else if ((b0 & 0xF0u) == 0xE0u && *pos + 2u < len) {
        uint8_t b1 = s[*pos + 1u];
        uint8_t b2 = s[*pos + 2u];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            (*pos) += 3u;
            return (((uint32_t)(b0 & 0x0Fu)) << 12u) |
                   (((uint32_t)(b1 & 0x3Fu)) << 6u) |
                   (uint32_t)(b2 & 0x3Fu);
        }
    } else if ((b0 & 0xF8u) == 0xF0u && *pos + 3u < len) {
        uint8_t b1 = s[*pos + 1u];
        uint8_t b2 = s[*pos + 2u];
        uint8_t b3 = s[*pos + 3u];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            (*pos) += 4u;
            return (((uint32_t)(b0 & 0x07u)) << 18u) |
                   (((uint32_t)(b1 & 0x3Fu)) << 12u) |
                   (((uint32_t)(b2 & 0x3Fu)) << 6u) |
                   (uint32_t)(b3 & 0x3Fu);
        }
    }
    (*pos) += 1u;
    return 0xFFFDu;
}

uint32_t enquadre_ft_measure(const uint8_t *text_ptr, size_t text_len, uint32_t px_size) {
    if (text_ptr == NULL || text_len == 0u || px_size == 0u) {
        return 0u;
    }
    if (!ft_ensure_init()) {
        return 0u;
    }
    int64_t total = 0;
    size_t pos = 0u;
    while (pos < text_len) {
        uint32_t cp = utf8_next(text_ptr, text_len, &pos);
        const FtGlyphEntry *g = ft_get_glyph(px_size, cp);
        if (g != NULL && g->advance_x > 0) {
            total += (int64_t)g->advance_x;
        }
    }
    return total > 0 ? (uint32_t)total : 0u;
}

void enquadre_ft_draw(
    uint8_t *rgba_ptr,
    size_t rgba_len,
    uint32_t img_w,
    uint32_t img_h,
    int32_t x,
    int32_t y,
    const uint8_t *text_ptr,
    size_t text_len,
    uint32_t px_size,
    uint32_t rgba_color
) {
    if (rgba_ptr == NULL || text_ptr == NULL || text_len == 0u ||
        img_w == 0u || img_h == 0u || px_size == 0u) {
        return;
    }
    uint64_t expected = (uint64_t)img_w * (uint64_t)img_h * 4ULL;
    if ((uint64_t)rgba_len < expected) {
        return;
    }
    uint32_t cr = (rgba_color >> 24u) & 0xFFu;
    uint32_t cg = (rgba_color >> 16u) & 0xFFu;
    uint32_t cb = (rgba_color >> 8u) & 0xFFu;
    uint32_t ca = rgba_color & 0xFFu;
    if (ca == 0u) {
        return;
    }
    if (!ft_ensure_init()) {
        return;
    }

    int32_t pen_x = x;
    size_t pos = 0u;
    while (pos < text_len) {
        uint32_t cp = utf8_next(text_ptr, text_len, &pos);
        const FtGlyphEntry *g = ft_get_glyph(px_size, cp);
        if (g == NULL) {
            continue;
        }
        int32_t baseline_y = y + g->ascender;
        int32_t gx0 = pen_x + g->bitmap_left;
        int32_t gy0 = baseline_y - g->bitmap_top;

        if (g->alpha != NULL && g->width > 0u && g->rows > 0u) {
            for (uint32_t row = 0u; row < g->rows; row++) {
                int32_t py = gy0 + (int32_t)row;
                if (py < 0 || py >= (int32_t)img_h) {
                    continue;
                }
                const uint8_t *alpha_row = g->alpha + (size_t)row * (size_t)g->width;
                uint8_t *dst_row = rgba_ptr + (size_t)py * (size_t)img_w * 4u;
                for (uint32_t col = 0u; col < g->width; col++) {
                    int32_t px = gx0 + (int32_t)col;
                    if (px < 0 || px >= (int32_t)img_w) {
                        continue;
                    }
                    uint32_t cov = alpha_row[col];
                    if (cov == 0u) {
                        continue;
                    }
                    uint32_t sa = (cov * ca + 127u) / 255u;
                    if (sa == 0u) {
                        continue;
                    }
                    uint8_t *dst = dst_row + (size_t)px * 4u;
                    uint32_t da = dst[3];
                    uint32_t inv_sa = 255u - sa;
                    if (da == 255u) {
                        dst[0] = (uint8_t)((cr * sa + (uint32_t)dst[0] * inv_sa + 127u) / 255u);
                        dst[1] = (uint8_t)((cg * sa + (uint32_t)dst[1] * inv_sa + 127u) / 255u);
                        dst[2] = (uint8_t)((cb * sa + (uint32_t)dst[2] * inv_sa + 127u) / 255u);
                        dst[3] = 255u;
                    } else if (da == 0u) {
                        dst[0] = (uint8_t)cr;
                        dst[1] = (uint8_t)cg;
                        dst[2] = (uint8_t)cb;
                        dst[3] = (uint8_t)sa;
                    } else {
                        uint32_t da_term = (da * inv_sa + 127u) / 255u;
                        uint32_t out_a = sa + da_term;
                        if (out_a > 255u) {
                            out_a = 255u;
                        }
                        if (out_a > 0u) {
                            dst[0] = (uint8_t)((cr * sa + (uint32_t)dst[0] * da_term + out_a / 2u) / out_a);
                            dst[1] = (uint8_t)((cg * sa + (uint32_t)dst[1] * da_term + out_a / 2u) / out_a);
                            dst[2] = (uint8_t)((cb * sa + (uint32_t)dst[2] * da_term + out_a / 2u) / out_a);
                            dst[3] = (uint8_t)out_a;
                        }
                    }
                }
            }
        }
        pen_x += g->advance_x;
    }
}
