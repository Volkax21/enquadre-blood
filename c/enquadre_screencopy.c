#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>

#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"

#define ENQUADRE_MAX_OUTPUTS 64

typedef struct {
    uint8_t *map;
    size_t map_size;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    bool y_invert;
} EnquadreStagedFrame;

static EnquadreStagedFrame g_staged = {0};

static void clear_staged(void) {
    if (g_staged.map != NULL) {
        munmap(g_staged.map, g_staged.map_size);
    }
    memset(&g_staged, 0, sizeof(g_staged));
}

typedef struct {
    struct wl_output *wl_output;
    uint32_t wl_output_version;
    struct zxdg_output_v1 *xdg_output;
    char name[128];
} OutputEntry;

typedef struct {
    struct wl_shm *shm;
    struct zwlr_screencopy_manager_v1 *screencopy_mgr;
    uint32_t screencopy_version;
    struct zxdg_output_manager_v1 *xdg_output_mgr;
    uint32_t xdg_output_version;
    OutputEntry outputs[ENQUADRE_MAX_OUTPUTS];
    size_t output_count;
} WaylandState;

typedef struct {
    uint32_t screencopy_version;
    bool has_buffer;
    int best_priority;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t flags;
    bool buffer_done;
    bool ready;
    bool failed;
} FrameState;

static int format_priority(uint32_t fmt) {
    switch (fmt) {
    case WL_SHM_FORMAT_XBGR8888:
    case WL_SHM_FORMAT_ABGR8888:
        return 3;
    case WL_SHM_FORMAT_XRGB8888:
    case WL_SHM_FORMAT_ARGB8888:
        return 2;
    case WL_SHM_FORMAT_BGR888:
    case WL_SHM_FORMAT_RGB888:
    case WL_SHM_FORMAT_XBGR2101010:
    case WL_SHM_FORMAT_ABGR2101010:
    case WL_SHM_FORMAT_XRGB2101010:
    case WL_SHM_FORMAT_ARGB2101010:
        return 1;
    default:
        return 0;
    }
}

static uint32_t format_bpp(uint32_t fmt) {
    switch (fmt) {
    case WL_SHM_FORMAT_RGB888:
    case WL_SHM_FORMAT_BGR888:
        return 3u;
    default:
        return 4u;
    }
}

static void handle_output_geometry(
    void *data,
    struct wl_output *wl_output,
    int32_t x,
    int32_t y,
    int32_t physical_width,
    int32_t physical_height,
    int32_t subpixel,
    const char *make,
    const char *model,
    int32_t transform
) {
    (void)data;
    (void)wl_output;
    (void)x;
    (void)y;
    (void)physical_width;
    (void)physical_height;
    (void)subpixel;
    (void)make;
    (void)model;
    (void)transform;
}

static void handle_output_mode(
    void *data,
    struct wl_output *wl_output,
    uint32_t flags,
    int32_t width,
    int32_t height,
    int32_t refresh
) {
    (void)data;
    (void)wl_output;
    (void)flags;
    (void)width;
    (void)height;
    (void)refresh;
}

static void handle_output_done(void *data, struct wl_output *wl_output) {
    (void)data;
    (void)wl_output;
}

static void handle_output_scale(void *data, struct wl_output *wl_output, int32_t factor) {
    (void)data;
    (void)wl_output;
    (void)factor;
}

#ifdef WL_OUTPUT_NAME_SINCE_VERSION
static void handle_output_name(void *data, struct wl_output *wl_output, const char *name) {
    (void)wl_output;
    OutputEntry *entry = (OutputEntry *)data;
    if (entry != NULL && name != NULL) {
        snprintf(entry->name, sizeof(entry->name), "%s", name);
    }
}

static void handle_output_description(
    void *data,
    struct wl_output *wl_output,
    const char *description
) {
    (void)data;
    (void)wl_output;
    (void)description;
}
#endif

static const struct wl_output_listener g_output_listener = {
    .geometry = handle_output_geometry,
    .mode = handle_output_mode,
    .done = handle_output_done,
    .scale = handle_output_scale,
#ifdef WL_OUTPUT_NAME_SINCE_VERSION
    .name = handle_output_name,
    .description = handle_output_description,
#endif
};

static void handle_xdg_output_logical_position(
    void *data,
    struct zxdg_output_v1 *xdg_output,
    int32_t x,
    int32_t y
) {
    (void)data;
    (void)xdg_output;
    (void)x;
    (void)y;
}

static void handle_xdg_output_logical_size(
    void *data,
    struct zxdg_output_v1 *xdg_output,
    int32_t width,
    int32_t height
) {
    (void)data;
    (void)xdg_output;
    (void)width;
    (void)height;
}

static void handle_xdg_output_done(void *data, struct zxdg_output_v1 *xdg_output) {
    (void)data;
    (void)xdg_output;
}

static void handle_xdg_output_name(
    void *data,
    struct zxdg_output_v1 *xdg_output,
    const char *name
) {
    (void)xdg_output;
    OutputEntry *entry = (OutputEntry *)data;
    if (entry != NULL && name != NULL && name[0] != '\0') {
        snprintf(entry->name, sizeof(entry->name), "%s", name);
    }
}

static void handle_xdg_output_description(
    void *data,
    struct zxdg_output_v1 *xdg_output,
    const char *description
) {
    (void)data;
    (void)xdg_output;
    (void)description;
}

static const struct zxdg_output_v1_listener g_xdg_output_listener = {
    .logical_position = handle_xdg_output_logical_position,
    .logical_size = handle_xdg_output_logical_size,
    .done = handle_xdg_output_done,
    .name = handle_xdg_output_name,
    .description = handle_xdg_output_description,
};

static void handle_registry_global(
    void *data,
    struct wl_registry *registry,
    uint32_t name,
    const char *interface,
    uint32_t version
) {
    WaylandState *st = (WaylandState *)data;
    if (strcmp(interface, wl_shm_interface.name) == 0) {
        st->shm = (struct wl_shm *)wl_registry_bind(registry, name, &wl_shm_interface, 1u);
    } else if (strcmp(interface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        uint32_t bind_ver = version < 3u ? version : 3u;
        st->screencopy_mgr = (struct zwlr_screencopy_manager_v1 *)wl_registry_bind(
            registry, name, &zwlr_screencopy_manager_v1_interface, bind_ver
        );
        st->screencopy_version = bind_ver;
    } else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
        uint32_t bind_ver = version < 3u ? version : 3u;
        st->xdg_output_mgr = (struct zxdg_output_manager_v1 *)wl_registry_bind(
            registry, name, &zxdg_output_manager_v1_interface, bind_ver
        );
        st->xdg_output_version = bind_ver;
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        if (st->output_count < ENQUADRE_MAX_OUTPUTS) {
            uint32_t bind_ver = version < 4u ? version : 4u;
            OutputEntry *entry = &st->outputs[st->output_count++];
            memset(entry, 0, sizeof(*entry));
            entry->wl_output_version = bind_ver;
            entry->wl_output = (struct wl_output *)wl_registry_bind(
                registry, name, &wl_output_interface, bind_ver
            );
            if (entry->wl_output != NULL) {
                wl_output_add_listener(entry->wl_output, &g_output_listener, entry);
            }
        }
    }
}

static void handle_registry_global_remove(
    void *data,
    struct wl_registry *registry,
    uint32_t name
) {
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener g_registry_listener = {
    .global = handle_registry_global,
    .global_remove = handle_registry_global_remove,
};

static void handle_frame_buffer(
    void *data,
    struct zwlr_screencopy_frame_v1 *frame,
    uint32_t format,
    uint32_t width,
    uint32_t height,
    uint32_t stride
) {
    (void)frame;
    FrameState *fs = (FrameState *)data;
    int prio = format_priority(format);
    if (prio > 0 && (!fs->has_buffer || prio > fs->best_priority)) {
        fs->has_buffer = true;
        fs->best_priority = prio;
        fs->format = format;
        fs->width = width;
        fs->height = height;
        fs->stride = stride;
    }
    if (fs->screencopy_version < 3u) {
        fs->buffer_done = true;
    }
}

static void handle_frame_flags(
    void *data,
    struct zwlr_screencopy_frame_v1 *frame,
    uint32_t flags
) {
    (void)frame;
    FrameState *fs = (FrameState *)data;
    fs->flags = flags;
}

static void handle_frame_ready(
    void *data,
    struct zwlr_screencopy_frame_v1 *frame,
    uint32_t tv_sec_hi,
    uint32_t tv_sec_lo,
    uint32_t tv_nsec
) {
    (void)frame;
    (void)tv_sec_hi;
    (void)tv_sec_lo;
    (void)tv_nsec;
    FrameState *fs = (FrameState *)data;
    fs->ready = true;
}

static void handle_frame_failed(void *data, struct zwlr_screencopy_frame_v1 *frame) {
    (void)frame;
    FrameState *fs = (FrameState *)data;
    fs->failed = true;
}

static void handle_frame_damage(
    void *data,
    struct zwlr_screencopy_frame_v1 *frame,
    uint32_t x,
    uint32_t y,
    uint32_t width,
    uint32_t height
) {
    (void)data;
    (void)frame;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
}

static void handle_frame_linux_dmabuf(
    void *data,
    struct zwlr_screencopy_frame_v1 *frame,
    uint32_t format,
    uint32_t width,
    uint32_t height
) {
    (void)data;
    (void)frame;
    (void)format;
    (void)width;
    (void)height;
}

static void handle_frame_buffer_done(void *data, struct zwlr_screencopy_frame_v1 *frame) {
    (void)frame;
    FrameState *fs = (FrameState *)data;
    fs->buffer_done = true;
}

static const struct zwlr_screencopy_frame_v1_listener g_frame_listener = {
    .buffer = handle_frame_buffer,
    .flags = handle_frame_flags,
    .ready = handle_frame_ready,
    .failed = handle_frame_failed,
    .damage = handle_frame_damage,
    .linux_dmabuf = handle_frame_linux_dmabuf,
    .buffer_done = handle_frame_buffer_done,
};

uint32_t enquadre_screencopy_start(
    const uint8_t *name_ptr,
    size_t name_len,
    uint32_t overlay_cursor,
    uint32_t *out_dims,
    size_t out_dims_len
) {
    clear_staged();
    if (out_dims == NULL || out_dims_len < 2u) {
        return 0u;
    }
    out_dims[0] = 0u;
    out_dims[1] = 0u;

    struct wl_display *display = wl_display_connect(NULL);
    if (display == NULL) {
        return 0u;
    }

    WaylandState st;
    memset(&st, 0, sizeof(st));

    struct wl_registry *registry = wl_display_get_registry(display);
    struct zwlr_screencopy_frame_v1 *frame = NULL;
    struct wl_buffer *wl_buf = NULL;
    uint8_t *map = NULL;
    size_t map_size = 0u;
    uint32_t ok = 0u;

    if (registry == NULL) {
        goto cleanup;
    }

    wl_registry_add_listener(registry, &g_registry_listener, &st);
    if (wl_display_roundtrip(display) < 0) {
        goto cleanup;
    }

    if (st.shm == NULL || st.screencopy_mgr == NULL || st.output_count == 0u) {
        goto cleanup;
    }

    if (st.xdg_output_mgr != NULL && st.xdg_output_version >= 2u) {
        for (size_t i = 0; i < st.output_count; i++) {
            if (st.outputs[i].wl_output != NULL) {
                st.outputs[i].xdg_output = zxdg_output_manager_v1_get_xdg_output(
                    st.xdg_output_mgr, st.outputs[i].wl_output
                );
                if (st.outputs[i].xdg_output != NULL) {
                    zxdg_output_v1_add_listener(
                        st.outputs[i].xdg_output, &g_xdg_output_listener, &st.outputs[i]
                    );
                }
            }
        }
    }

    if (wl_display_roundtrip(display) < 0) {
        goto cleanup;
    }

    struct wl_output *target_output = NULL;
    if (name_len == 0u || name_ptr == NULL) {
        target_output = st.outputs[0].wl_output;
    } else {
        for (size_t i = 0; i < st.output_count; i++) {
            size_t len = strlen(st.outputs[i].name);
            if (len == name_len && memcmp(st.outputs[i].name, name_ptr, name_len) == 0) {
                target_output = st.outputs[i].wl_output;
                break;
            }
        }
    }

    if (target_output == NULL) {
        goto cleanup;
    }

    frame = zwlr_screencopy_manager_v1_capture_output(
        st.screencopy_mgr, overlay_cursor != 0u ? 1 : 0, target_output
    );
    if (frame == NULL) {
        goto cleanup;
    }

    FrameState fs;
    memset(&fs, 0, sizeof(fs));
    fs.screencopy_version = st.screencopy_version;
    zwlr_screencopy_frame_v1_add_listener(frame, &g_frame_listener, &fs);

    while (!fs.buffer_done && !fs.failed) {
        if (wl_display_dispatch(display) < 0) {
            goto cleanup;
        }
    }

    if (fs.failed || !fs.has_buffer || fs.width == 0u || fs.height == 0u) {
        goto cleanup;
    }

    uint32_t bpp = format_bpp(fs.format);
    uint64_t min_stride = (uint64_t)fs.width * (uint64_t)bpp;
    if ((uint64_t)fs.stride < min_stride) {
        goto cleanup;
    }
    uint64_t map_size64 = (uint64_t)fs.stride * (uint64_t)fs.height;
    uint64_t rgba_size64 = (uint64_t)fs.width * (uint64_t)fs.height * 4ULL;
    if (map_size64 == 0ULL || map_size64 > (uint64_t)INT32_MAX || rgba_size64 > (uint64_t)SIZE_MAX) {
        goto cleanup;
    }
    map_size = (size_t)map_size64;

    int fd = memfd_create("enquadre-shm", MFD_CLOEXEC);
    if (fd < 0) {
        goto cleanup;
    }
    if (ftruncate(fd, (off_t)map_size) < 0) {
        close(fd);
        goto cleanup;
    }

    void *mapped = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        close(fd);
        goto cleanup;
    }
    map = (uint8_t *)mapped;

    struct wl_shm_pool *pool = wl_shm_create_pool(st.shm, fd, (int32_t)map_size);
    close(fd);
    if (pool == NULL) {
        goto cleanup;
    }

    wl_buf = wl_shm_pool_create_buffer(
        pool, 0, (int32_t)fs.width, (int32_t)fs.height, (int32_t)fs.stride, fs.format
    );
    wl_shm_pool_destroy(pool);
    if (wl_buf == NULL) {
        goto cleanup;
    }

    zwlr_screencopy_frame_v1_copy(frame, wl_buf);

    while (!fs.ready && !fs.failed) {
        if (wl_display_dispatch(display) < 0) {
            goto cleanup;
        }
    }

    if (fs.ready && !fs.failed) {
        g_staged.map = map;
        g_staged.map_size = map_size;
        g_staged.width = fs.width;
        g_staged.height = fs.height;
        g_staged.stride = fs.stride;
        g_staged.format = fs.format;
        g_staged.y_invert = (fs.flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0u;
        map = NULL;

        out_dims[0] = fs.width;
        out_dims[1] = fs.height;
        ok = 1u;
    }

cleanup:
    if (wl_buf != NULL) {
        wl_buffer_destroy(wl_buf);
    }
    if (frame != NULL) {
        zwlr_screencopy_frame_v1_destroy(frame);
    }
    for (size_t i = 0; i < st.output_count; i++) {
        if (st.outputs[i].xdg_output != NULL) {
            zxdg_output_v1_destroy(st.outputs[i].xdg_output);
        }
        if (st.outputs[i].wl_output != NULL) {
#ifdef WL_OUTPUT_RELEASE_SINCE_VERSION
            if (st.outputs[i].wl_output_version >= WL_OUTPUT_RELEASE_SINCE_VERSION) {
                wl_output_release(st.outputs[i].wl_output);
            } else {
                wl_output_destroy(st.outputs[i].wl_output);
            }
#else
            wl_output_destroy(st.outputs[i].wl_output);
#endif
        }
    }
    if (st.xdg_output_mgr != NULL) {
        zxdg_output_manager_v1_destroy(st.xdg_output_mgr);
    }
    if (st.screencopy_mgr != NULL) {
        zwlr_screencopy_manager_v1_destroy(st.screencopy_mgr);
    }
    if (st.shm != NULL) {
        wl_shm_destroy(st.shm);
    }
    if (registry != NULL) {
        wl_registry_destroy(registry);
    }
    wl_display_disconnect(display);

    if (map != NULL) {
        munmap(map, map_size);
    }
    return ok;
}

static void convert_row_bgra_to_rgba(
    const uint8_t * restrict src,
    uint8_t * restrict dst,
    uint32_t w
) {
    for (uint32_t x = 0; x < w; x++) {
        size_t i = (size_t)x * 4u;
        dst[i + 0u] = src[i + 2u];
        dst[i + 1u] = src[i + 1u];
        dst[i + 2u] = src[i + 0u];
        dst[i + 3u] = 255u;
    }
}

static void convert_row_rgba_opaque(
    const uint8_t * restrict src,
    uint8_t * restrict dst,
    uint32_t w
) {
    for (uint32_t x = 0; x < w; x++) {
        size_t i = (size_t)x * 4u;
        dst[i + 0u] = src[i + 0u];
        dst[i + 1u] = src[i + 1u];
        dst[i + 2u] = src[i + 2u];
        dst[i + 3u] = 255u;
    }
}

static void convert_row_bgr24_to_rgba(
    const uint8_t * restrict src,
    uint8_t * restrict dst,
    uint32_t w
) {
    for (uint32_t x = 0; x < w; x++) {
        size_t si = (size_t)x * 3u;
        size_t di = (size_t)x * 4u;
        dst[di + 0u] = src[si + 2u];
        dst[di + 1u] = src[si + 1u];
        dst[di + 2u] = src[si + 0u];
        dst[di + 3u] = 255u;
    }
}

static void convert_row_rgb24_to_rgba(
    const uint8_t * restrict src,
    uint8_t * restrict dst,
    uint32_t w
) {
    for (uint32_t x = 0; x < w; x++) {
        size_t si = (size_t)x * 3u;
        size_t di = (size_t)x * 4u;
        dst[di + 0u] = src[si + 0u];
        dst[di + 1u] = src[si + 1u];
        dst[di + 2u] = src[si + 2u];
        dst[di + 3u] = 255u;
    }
}

static void convert_row_xbgr2101010_to_rgba(
    const uint8_t * restrict src,
    uint8_t * restrict dst,
    uint32_t w
) {
    for (uint32_t x = 0; x < w; x++) {
        uint32_t px = 0u;
        memcpy(&px, src + (size_t)x * 4u, 4u);
        size_t di = (size_t)x * 4u;
        dst[di + 0u] = (uint8_t)((px >> 2u) & 0xffu);
        dst[di + 1u] = (uint8_t)((px >> 12u) & 0xffu);
        dst[di + 2u] = (uint8_t)((px >> 22u) & 0xffu);
        dst[di + 3u] = 255u;
    }
}

static void convert_row_xrgb2101010_to_rgba(
    const uint8_t * restrict src,
    uint8_t * restrict dst,
    uint32_t w
) {
    for (uint32_t x = 0; x < w; x++) {
        uint32_t px = 0u;
        memcpy(&px, src + (size_t)x * 4u, 4u);
        size_t di = (size_t)x * 4u;
        dst[di + 0u] = (uint8_t)((px >> 22u) & 0xffu);
        dst[di + 1u] = (uint8_t)((px >> 12u) & 0xffu);
        dst[di + 2u] = (uint8_t)((px >> 2u) & 0xffu);
        dst[di + 3u] = 255u;
    }
}

uint64_t enquadre_screencopy_take_rgba(uint8_t *dst_ptr, size_t dst_len) {
    if (g_staged.map == NULL || dst_ptr == NULL) {
        clear_staged();
        return 0ULL;
    }

    uint32_t w = g_staged.width;
    uint32_t h = g_staged.height;
    uint32_t stride = g_staged.stride;
    uint32_t format = g_staged.format;
    bool y_invert = g_staged.y_invert;
    uint64_t expected = (uint64_t)w * (uint64_t)h * 4ULL;

    if ((uint64_t)dst_len < expected) {
        clear_staged();
        return 0ULL;
    }

    for (uint32_t y = 0; y < h; y++) {
        uint32_t src_y = y_invert ? (h - 1u - y) : y;
        const uint8_t *src = g_staged.map + (size_t)src_y * (size_t)stride;
        uint8_t *dst = dst_ptr + (size_t)y * (size_t)w * 4u;

        switch (format) {
        case WL_SHM_FORMAT_XRGB8888:
        case WL_SHM_FORMAT_ARGB8888:
            convert_row_bgra_to_rgba(src, dst, w);
            break;
        case WL_SHM_FORMAT_XBGR8888:
        case WL_SHM_FORMAT_ABGR8888:
            convert_row_rgba_opaque(src, dst, w);
            break;
        case WL_SHM_FORMAT_RGB888:
            convert_row_bgr24_to_rgba(src, dst, w);
            break;
        case WL_SHM_FORMAT_BGR888:
            convert_row_rgb24_to_rgba(src, dst, w);
            break;
        case WL_SHM_FORMAT_XBGR2101010:
        case WL_SHM_FORMAT_ABGR2101010:
            convert_row_xbgr2101010_to_rgba(src, dst, w);
            break;
        case WL_SHM_FORMAT_XRGB2101010:
        case WL_SHM_FORMAT_ARGB2101010:
            convert_row_xrgb2101010_to_rgba(src, dst, w);
            break;
        default:
            clear_staged();
            return 0ULL;
        }
    }

    clear_staged();
    return expected;
}

int64_t enquadre_hypr_ipc(
    const uint8_t *sock_ptr,
    size_t sock_len,
    const uint8_t *req_ptr,
    size_t req_len,
    uint8_t *out_ptr,
    size_t out_cap
) {
    struct sockaddr_un addr;
    if (sock_ptr == NULL || sock_len == 0u || sock_len >= sizeof(addr.sun_path)) {
        return -1;
    }
    if (req_len > 0u && req_ptr == NULL) {
        return -1;
    }
    if (out_cap > 0u && out_ptr == NULL) {
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }

    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 500000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_ptr, sock_len);
    addr.sun_path[sock_len] = '\0';

    int rc = 0;
    do {
        rc = connect(fd, (const struct sockaddr *)&addr, sizeof(addr));
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        close(fd);
        return -1;
    }

    size_t sent = 0u;
    while (sent < req_len) {
        ssize_t n = send(fd, req_ptr + sent, req_len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        if (n == 0) {
            close(fd);
            return -1;
        }
        sent += (size_t)n;
    }

    size_t total = 0u;
    while (total < out_cap) {
        ssize_t n = recv(fd, out_ptr + total, out_cap - total, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        if (n == 0) {
            close(fd);
            return (int64_t)total;
        }
        total += (size_t)n;
    }

    uint8_t extra = 0u;
    ssize_t probe = 0;
    do {
        probe = recv(fd, &extra, 1u, 0);
    } while (probe < 0 && errno == EINTR);

    close(fd);
    if (probe == 0) {
        return (int64_t)total;
    }
    return -1;
}

uint32_t enquadre_platform_copy_image(
    const uint8_t *png_ptr,
    size_t png_len,
    const uint8_t *rgba_ptr,
    size_t rgba_len,
    uint32_t w,
    uint32_t h
) {
    (void)png_ptr;
    (void)png_len;
    (void)rgba_ptr;
    (void)rgba_len;
    (void)w;
    (void)h;
    return 0u;
}

uint32_t enquadre_platform_copy_text(const uint8_t *text_ptr, size_t text_len) {
    (void)text_ptr;
    (void)text_len;
    return 0u;
}

uint64_t enquadre_platform_timestamp(uint8_t *out_ptr, size_t out_cap) {
    if (out_ptr == NULL || out_cap == 0u) {
        return 0ULL;
    }
    time_t now = time(NULL);
    struct tm lt;
    if (localtime_r(&now, &lt) == NULL) {
        return 0ULL;
    }
    int n = snprintf(
        (char *)out_ptr,
        out_cap,
        "Enquadre %04d-%02d-%02d %02d.%02d.%02d",
        lt.tm_year + 1900,
        lt.tm_mon + 1,
        lt.tm_mday,
        lt.tm_hour,
        lt.tm_min,
        lt.tm_sec
    );
    if (n <= 0) {
        return 0ULL;
    }
    size_t written = (size_t)n;
    if (written >= out_cap) {
        written = out_cap - 1u;
    }
    return (uint64_t)written;
}

void enquadre_platform_sleep_ms(uint32_t ms) {
    if (ms == 0u) {
        return;
    }
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000u);
    req.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&req, &req) < 0 && errno == EINTR) {
    }
}

static int g_capture_lock_fd = -1;

uint32_t enquadre_platform_try_capture_lock(void) {
    if (g_capture_lock_fd >= 0) {
        return 1u;
    }
    char path[PATH_MAX];
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    int n = 0;
    if (xdg != NULL && xdg[0] != '\0') {
        n = snprintf(path, sizeof(path), "%s/enquadre-capture.lock", xdg);
    } else {
        n = snprintf(path, sizeof(path), "/tmp/enquadre-capture.lock");
    }
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        snprintf(path, sizeof(path), "/tmp/enquadre-capture.lock");
    }

    int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0 && xdg != NULL && xdg[0] != '\0') {
        fd = open("/tmp/enquadre-capture.lock", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    }
    if (fd < 0) {
        return 0u;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        close(fd);
        return 0u;
    }
    g_capture_lock_fd = fd;
    return 1u;
}

void enquadre_platform_release_capture_lock(void) {
    if (g_capture_lock_fd >= 0) {
        (void)flock(g_capture_lock_fd, LOCK_UN);
        close(g_capture_lock_fd);
        g_capture_lock_fd = -1;
    }
}
