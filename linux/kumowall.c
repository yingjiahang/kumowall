// kumowall for Linux - a tiny, resource-efficient video live wallpaper for Wayland and X11.
//
// Design goals (in priority order), the same as the Windows and macOS versions:
//   1. Next to no cost when the wallpaper can't be seen. Nothing is polled. On Wayland, the
//      compositor stops sending frame callbacks to a surface it doesn't show (covered, screen
//      off, locked), and that is our signal to pause. On X11, window changes arrive as events and
//      the covered area is worked out once per batch of them. Lock, sleep, battery and the
//      power-saver profile come from D-Bus.
//   2. Minimal cost while visible: libmpv hardware-decodes (VA-API/VDPAU/NVDEC) and renders on
//      the GPU through EGL, with a cheap scaler. One player feeds every monitor, so the video is
//      decoded once however many there are. The main thread sleeps in poll() between frames.
//   3. Small footprint: one native binary, audio never selected, no toolkit, no tray daemon.
//
// Copyright (C) 2026 Jiahang Ying
//
// This program is free software: you can redistribute it and/or modify it under the terms of the
// GNU General Public License as published by the Free Software Foundation, either version 3 of the
// License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without
// even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
// General Public License for more details. You should have received a copy of the GNU General
// Public License along with this program. If not, see <https://www.gnu.org/licenses/>.
//
// Additional terms under GNU GPL version 3 section 7 (see NOTICE): the author attribution and
// project link shown in the About screen (here: `kumowall --about`) must be kept in all copies
// and modified versions, and modified versions must be marked as changed from the original.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <mpv/client.h>
#include <mpv/render_gl.h>
#include <systemd/sd-bus.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include <X11/Xlib.h>
#include <X11/Xlib-xcb.h>
#include <xcb/xcb.h>
#include <xcb/randr.h>
#include <xcb/shape.h>

#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "../src/version.h"

#define LOG(...) (fprintf(stderr, "kumowall: " __VA_ARGS__), fputc('\n', stderr))
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void copy_str(char *dst, size_t n, const char *src) {
    size_t len = strlen(src);
    if (len >= n) len = n - 1;
    memcpy(dst, src, len);
    dst[len] = 0;
}

static bool file_exists(const char *path) {
    struct stat st;
    return path[0] && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

// ---------------------------------------------------------------------------------------------
// Config (~/.config/kumowall/kumowall.conf, plain key=value lines)
// ---------------------------------------------------------------------------------------------
static struct {
    char video[PATH_MAX];
    bool pause_on_battery, all_monitors;
    char hwdec[32];           // mpv's hwdec: auto-safe, or no for a broken GPU driver setup
} cfg = {"", true, true, "auto-safe"};
static char cfg_dir[PATH_MAX], cfg_file[PATH_MAX + 32];

static void config_paths(void) {
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    if (x && x[0] == '/') snprintf(cfg_dir, sizeof cfg_dir, "%s/kumowall", x);
    else snprintf(cfg_dir, sizeof cfg_dir, "%s/.config/kumowall", h ? h : ".");
    snprintf(cfg_file, sizeof cfg_file, "%s/kumowall.conf", cfg_dir);
}

static void load_config(void) {
    FILE *f = fopen(cfg_file, "r");
    if (!f) return;
    char line[PATH_MAX + 64];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        const char *v = eq + 1;
        if (!strcmp(line, "video")) copy_str(cfg.video, sizeof cfg.video, v);
        else if (!strcmp(line, "pause_on_battery")) cfg.pause_on_battery = atoi(v) != 0;
        else if (!strcmp(line, "all_monitors")) cfg.all_monitors = atoi(v) != 0;
        else if (!strcmp(line, "hwdec") && v[0]) copy_str(cfg.hwdec, sizeof cfg.hwdec, v);
    }
    fclose(f);
}

static bool save_config(void) {
    char parent[PATH_MAX];
    copy_str(parent, sizeof parent, cfg_dir);
    char *slash = strrchr(parent, '/');
    if (slash) { *slash = 0; mkdir(parent, 0755); }
    mkdir(cfg_dir, 0755);
    char tmp[PATH_MAX + 64];
    snprintf(tmp, sizeof tmp, "%s.tmp", cfg_file);
    FILE *f = fopen(tmp, "w");
    if (!f) return false;
    fprintf(f, "# kumowall settings. Change them with kumowall --help, or edit and run kumowall --reload.\n"
               "video=%s\npause_on_battery=%d\nall_monitors=%d\n"
               "# GPU video decoding: auto-safe (default), or no if your graphics driver misbehaves.\nhwdec=%s\n",
            cfg.video, cfg.pause_on_battery, cfg.all_monitors, cfg.hwdec);
    bool ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = fclose(f) == 0 && ok;
    return ok && rename(tmp, cfg_file) == 0;
}

// A clouds.mp4 shipped next to the binary, or in ../share/kumowall/ for an installed copy.
static bool bundled_video(char *out, size_t n) {
    char exe[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (len <= 0) return false;
    exe[len] = 0;
    char *slash = strrchr(exe, '/');
    if (!slash) return false;
    *slash = 0;
    snprintf(out, n, "%s/clouds.mp4", exe);
    if (file_exists(out)) return true;
    snprintf(out, n, "%s/../share/kumowall/clouds.mp4", exe);
    return file_exists(out);
}

// ---------------------------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------------------------
struct out {
    struct out *next;
    int w, h;                 // drawable size in pixels
    EGLSurface egl;
    bool swap_set;
    // Wayland
    uint32_t reg_name;
    struct wl_output *output;
    int32_t scale;
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer;
    struct wl_egl_window *ewin;
    struct wp_viewport *viewport;
    struct wp_fractional_scale_v1 *frac;
    uint32_t frac120;         // preferred scale * 120, 0 if unknown
    int lw, lh;               // logical size from the compositor
    struct wl_callback *frame;
    int64_t frame_at;
    bool hidden, missed;      // no frame callback for a while / skipped a video frame meanwhile
    // X11
    xcb_window_t win;
    int x, y;
};

static struct out *outs;
static mpv_handle *mpv;
static mpv_render_context *mpv_gl;
static EGLDisplay egl_dpy = EGL_NO_DISPLAY;
static EGLContext egl_ctx = EGL_NO_CONTEXT;
static EGLConfig egl_cfg;
static int wake_fd = -1, timer_fd = -1, sig_fd = -1, ctl_fd = -1, mount_fd = -1;
static bool timer_armed, quitting;

static char source[PATH_MAX];  // video actually loaded; differs from cfg.video while the saved one is missing
static bool have_source, pending_load, loaded, load_failed, waiting_saved;
static bool playing, manual_pause, locked, sleeping, on_battery, power_saver, all_hidden;

static struct wl_display *wl; // exactly one of these is connected
static Display *xdpy;

static void update_play_state(void);

static const char *state_text(void) {
    if (load_failed) return "couldn't play the video - choose another with: kumowall VIDEO";
    if (!loaded) return have_source ? "loading"
                      : waiting_saved ? "waiting for the saved video's drive to be mounted"
                      : "no video - choose one with: kumowall VIDEO";
    if (manual_pause) return "paused";
    if (playing) return waiting_saved ? "playing the clouds while the saved video's drive isn't there" : "playing";
    // Automatic pauses say why, so a still wallpaper never looks like a bug.
    if (locked) return "idle - session locked";
    if (sleeping) return "idle - going to sleep";
    if (cfg.pause_on_battery && on_battery) return "idle - on battery";
    if (power_saver) return "idle - power saver mode";
    if (!outs) return "idle - no monitor to show it on";
    // On Wayland the compositor only says "not shown": covered, screen off and locked look the same.
    return wl ? "idle - not visible (covered, screen off or locked)" : "idle - desktop covered";
}

// ---------------------------------------------------------------------------------------------
// mpv
// ---------------------------------------------------------------------------------------------
static void wake(void *unused) {
    (void)unused;
    uint64_t one = 1;
    ssize_t r = write(wake_fd, &one, sizeof one);
    (void)r;
}

static void *get_proc(void *ctx, const char *name) {
    (void)ctx;
    return (void *)eglGetProcAddress(name);
}

static bool mpv_start(void) {
    mpv = mpv_create();
    if (!mpv) return false;
    static const char *const opts[][2] = {
        {"profile", "fast"},              // cheapest scalers, no dithering/debanding: fine for a wallpaper
        {"config", "no"}, {"terminal", "no"}, {"load-scripts", "no"}, {"ytdl", "no"}, {"osc", "no"},
        {"input-default-bindings", "no"}, {"input-vo-keyboard", "no"}, {"osd-level", "0"},
        {"stop-screensaver", "no"},       // a wallpaper must never keep the screen awake
        {"vo", "libmpv"},
        {"aid", "no"}, {"sid", "no"}, {"audio-display", "no"}, {"mute", "yes"}, // audio never selected or decoded
        {"loop-file", "inf"}, {"idle", "yes"}, {"pause", "yes"},
        {"keepaspect", "yes"}, {"panscan", "1.0"}, // "cover": fill each monitor, crop the overflow
        {"cache", "no"}, {"demuxer-max-bytes", "16MiB"}, {"demuxer-readahead-secs", "1"},
        {"hr-seek", "no"},
    };
    for (size_t i = 0; i < COUNT(opts); ++i) mpv_set_option_string(mpv, opts[i][0], opts[i][1]);
    mpv_set_option_string(mpv, "hwdec", cfg.hwdec); // auto-safe: GPU decoding wherever the driver does it reliably
    if (!strcmp(cfg.hwdec, "no")) mpv_set_option_string(mpv, "gpu-hwdec-interop", "no"); // don't even probe VA-API
    if (mpv_initialize(mpv) < 0) return false;
    mpv_set_wakeup_callback(mpv, wake, NULL);
    return true;
}

static void issue_load(void) {
    const char *cmd[] = {"loadfile", source, "replace", NULL};
    mpv_command_async(mpv, 0, cmd);
    pending_load = false;
}

static void load(const char *path) {
    copy_str(source, sizeof source, path);
    have_source = true;
    loaded = load_failed = false;
    if (mpv_gl) issue_load();
    else pending_load = true; // the video output needs the render context first
    update_play_state();
}


static void ensure_render_ctx(void) {
    if (mpv_gl) return;
    mpv_opengl_init_params gl = {.get_proc_address = get_proc};
    int advanced = 1; // lets mpv decode straight into GPU-visible memory when it falls back to software
    // The display lets hardware decoding hand frames to the GPU without a copy.
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, (void *)MPV_RENDER_API_TYPE_OPENGL},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl},
        {MPV_RENDER_PARAM_ADVANCED_CONTROL, &advanced},
        {wl ? MPV_RENDER_PARAM_WL_DISPLAY : MPV_RENDER_PARAM_X11_DISPLAY, wl ? (void *)wl : (void *)xdpy},
        {MPV_RENDER_PARAM_INVALID, NULL},
    };
    if (mpv_render_context_create(&mpv_gl, mpv, params) < 0) {
        LOG("couldn't start mpv's OpenGL renderer");
        mpv_gl = NULL;
        return;
    }
    mpv_render_context_set_update_callback(mpv_gl, wake, NULL);
    if (pending_load) issue_load();
}

// With advanced control, the render thread (this one) must only use mpv's async calls.
static void update_play_state(void) {
    bool blocked = manual_pause || locked || sleeping || (cfg.pause_on_battery && on_battery) || power_saver;
    bool want = loaded && outs && !blocked && !all_hidden;
    if (want != playing) {
        playing = want;
        int pause = !want;
        mpv_set_property_async(mpv, 0, "pause", MPV_FORMAT_FLAG, &pause);
    }
}

static void mpv_events(void) {
    for (;;) {
        mpv_event *e = mpv_wait_event(mpv, 0);
        if (e->event_id == MPV_EVENT_NONE) break;
        if (e->event_id == MPV_EVENT_FILE_LOADED) {
            loaded = true;
            load_failed = false;
            update_play_state();
        } else if (e->event_id == MPV_EVENT_END_FILE) {
            mpv_event_end_file *ef = e->data;
            if (ef->reason == MPV_END_FILE_REASON_ERROR) {
                LOG("couldn't play %s (%s). Try an H.264/HEVC .mp4.", source, mpv_error_string(ef->error));
                loaded = false;
                load_failed = true;
                update_play_state();
            }
        } else if (e->event_id == MPV_EVENT_SHUTDOWN) {
            quitting = true;
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------------------------
static const struct wl_callback_listener frame_listener;

static void draw_out(struct out *o) {
    if (!o->egl || !eglMakeCurrent(egl_dpy, o->egl, o->egl, egl_ctx)) return;
    if (!o->swap_set) { eglSwapInterval(egl_dpy, 0); o->swap_set = true; } // never block on one monitor's vsync
    ensure_render_ctx();
    if (o->surface) { // Wayland: ask to hear when this frame is shown; silence means the surface is hidden
        if (o->frame) wl_callback_destroy(o->frame);
        o->frame = wl_surface_frame(o->surface);
        wl_callback_add_listener(o->frame, &frame_listener, o);
        o->frame_at = now_ms();
    }
    o->missed = false;
    if (mpv_gl) {
        mpv_opengl_fbo fbo = {0, o->w, o->h, 0};
        int flip = 1, block = 0;
        mpv_render_param p[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flip},
            {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block},
            {MPV_RENDER_PARAM_INVALID, NULL},
        };
        mpv_render_context_render(mpv_gl, p); // the current frame, or black before there is one
    }
    eglSwapBuffers(egl_dpy, o->egl);
}

static void arm_hidden_timer(void) {
    if (timer_armed || !wl) return;
    struct itimerspec it = {.it_value = {.tv_sec = 1}};
    timerfd_settime(timer_fd, 0, &it, NULL);
    timer_armed = true;
}

// mpv has a new frame: show it on every monitor the compositor is ready for.
static void on_render_update(void) {
    if (!mpv_gl || !(mpv_render_context_update(mpv_gl) & MPV_RENDER_UPDATE_FRAME)) return;
    bool drew = false, waiting = false;
    for (struct out *o = outs; o; o = o->next) {
        if (!o->egl) continue;
        if (o->frame) { // previous frame not shown yet (or hidden)
            o->missed = true;
            waiting = waiting || !o->hidden;
            continue;
        }
        draw_out(o);
        drew = true;
    }
    if (drew) mpv_render_context_report_swap(mpv_gl);
    // Also when nothing was drawn: a surface that went hidden while playback was paused must
    // still be noticed once playback resumes, or the video would keep decoding for nobody.
    if (drew || waiting) arm_hidden_timer();
}

static void recompute_hidden(void) {
    bool any = false, all = true;
    for (struct out *o = outs; o; o = o->next) {
        if (!o->egl) continue;
        any = true;
        all = all && o->hidden;
    }
    all_hidden = any && all;
    update_play_state();
}

// ---------------------------------------------------------------------------------------------
// Wayland (wlr-layer-shell: Sway, Hyprland, KDE Plasma, river, labwc, Wayfire, COSMIC, niri, ...)
// ---------------------------------------------------------------------------------------------
static struct wl_registry *registry;
static struct wl_compositor *compositor;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct wp_viewporter *viewporter;
static struct wp_fractional_scale_manager_v1 *frac_mgr;

static void frame_done(void *data, struct wl_callback *cb, uint32_t t) {
    (void)t;
    struct out *o = data;
    wl_callback_destroy(cb);
    o->frame = NULL;
    if (o->hidden) { o->hidden = false; recompute_hidden(); }
    if (o->missed) draw_out(o); // catch up on the frame skipped while waiting
}
static const struct wl_callback_listener frame_listener = {frame_done};

static void wl_out_resize(struct out *o) {
    if (!o->lw || !o->lh) return;
    int pw, ph;
    if (o->viewport) { // exact pixels at fractional scales: no oversized buffer for the compositor to shrink
        uint32_t s = o->frac120 ? o->frac120 : (uint32_t)(o->scale > 0 ? o->scale : 1) * 120;
        pw = (int)((o->lw * s + 60) / 120);
        ph = (int)((o->lh * s + 60) / 120);
        wp_viewport_set_destination(o->viewport, o->lw, o->lh);
    } else {
        int s = o->scale > 0 ? o->scale : 1;
        pw = o->lw * s;
        ph = o->lh * s;
        wl_surface_set_buffer_scale(o->surface, s);
    }
    struct wl_region *opaque = wl_compositor_create_region(compositor); // lets the compositor skip blending
    wl_region_add(opaque, 0, 0, o->lw, o->lh);
    wl_surface_set_opaque_region(o->surface, opaque);
    wl_region_destroy(opaque);
    if (o->ewin) wl_egl_window_resize(o->ewin, pw, ph, 0, 0);
    else o->ewin = wl_egl_window_create(o->surface, pw, ph);
    if (!o->egl) { // also retries one that failed before
        o->egl = eglCreatePlatformWindowSurface(egl_dpy, egl_cfg, o->ewin, NULL);
        if (o->egl == EGL_NO_SURFACE) { LOG("couldn't create a drawing surface (EGL error 0x%x)", eglGetError()); o->egl = NULL; }
    }
    o->w = pw;
    o->h = ph;
    draw_out(o);
    recompute_hidden();
}

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w, uint32_t h) {
    struct out *o = data;
    zwlr_layer_surface_v1_ack_configure(l, serial);
    o->lw = (int)w;
    o->lh = (int)h;
    wl_out_resize(o);
}

static void wl_out_hide(struct out *o);
static void layer_closed(void *data, struct zwlr_layer_surface_v1 *l) {
    (void)l;
    wl_out_hide(data);
    recompute_hidden();
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {layer_configure, layer_closed};

static void frac_preferred(void *data, struct wp_fractional_scale_v1 *f, uint32_t scale) {
    (void)f;
    struct out *o = data;
    if (o->frac120 == scale) return;
    o->frac120 = scale;
    wl_out_resize(o);
}
static const struct wp_fractional_scale_v1_listener frac_listener = {frac_preferred};

static void wl_out_show(struct out *o) {
    o->surface = wl_compositor_create_surface(compositor);
    if (viewporter) o->viewport = wp_viewporter_get_viewport(viewporter, o->surface);
    if (viewporter && frac_mgr) {
        o->frac = wp_fractional_scale_manager_v1_get_fractional_scale(frac_mgr, o->surface);
        wp_fractional_scale_v1_add_listener(o->frac, &frac_listener, o);
    }
    struct wl_region *none = wl_compositor_create_region(compositor); // clicks go to whatever is below
    wl_surface_set_input_region(o->surface, none);
    wl_region_destroy(none);
    o->layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, o->surface, o->output,
                                                     ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "wallpaper");
    zwlr_layer_surface_v1_set_anchor(o->layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                                   ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(o->layer, -1); // the whole output, under any panels
    zwlr_layer_surface_v1_set_keyboard_interactivity(o->layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    zwlr_layer_surface_v1_add_listener(o->layer, &layer_listener, o);
    wl_surface_commit(o->surface);
}

static void wl_out_hide(struct out *o) {
    if (o->frame) { wl_callback_destroy(o->frame); o->frame = NULL; }
    if (o->egl) {
        if (eglGetCurrentSurface(EGL_DRAW) == o->egl) eglMakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_ctx);
        eglDestroySurface(egl_dpy, o->egl);
        o->egl = NULL;
    }
    if (o->ewin) { wl_egl_window_destroy(o->ewin); o->ewin = NULL; }
    if (o->layer) { zwlr_layer_surface_v1_destroy(o->layer); o->layer = NULL; }
    if (o->frac) { wp_fractional_scale_v1_destroy(o->frac); o->frac = NULL; }
    if (o->viewport) { wp_viewport_destroy(o->viewport); o->viewport = NULL; }
    if (o->surface) { wl_surface_destroy(o->surface); o->surface = NULL; }
    o->swap_set = o->hidden = o->missed = false;
    o->lw = o->lh = 0;
    o->frac120 = 0;
}

// All monitors, or only the first one the compositor announced (Wayland has no "primary").
static bool egl_ready(void);
static void wl_apply_selection(void) {
    if (!egl_ready()) return;
    for (struct out *o = outs; o; o = o->next) {
        bool want = cfg.all_monitors || o == outs;
        if (want && !o->surface) wl_out_show(o);
        else if (!want && o->surface) wl_out_hide(o);
    }
    recompute_hidden();
}

static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sp,
                         const char *make, const char *model, int32_t tr) {
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sp; (void)make; (void)model; (void)tr;
}
static void out_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) {
    (void)d; (void)o; (void)f; (void)w; (void)h; (void)r;
}
static void out_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void out_scale(void *d, struct wl_output *wo, int32_t s) {
    (void)wo;
    struct out *o = d;
    if (o->scale == s) return;
    o->scale = s;
    if (o->surface && !o->frac120) wl_out_resize(o);
}
static void out_name(void *d, struct wl_output *o, const char *n) { (void)d; (void)o; (void)n; }
static void out_desc(void *d, struct wl_output *o, const char *n) { (void)d; (void)o; (void)n; }
static const struct wl_output_listener output_listener = {out_geometry, out_mode, out_done, out_scale, out_name, out_desc};

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    (void)d;
    if (!strcmp(iface, wl_compositor_interface.name)) {
        compositor = wl_registry_bind(r, name, &wl_compositor_interface, ver < 4 ? ver : 4);
    } else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) {
        layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 1);
    } else if (!strcmp(iface, wp_viewporter_interface.name)) {
        viewporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
    } else if (!strcmp(iface, wp_fractional_scale_manager_v1_interface.name)) {
        frac_mgr = wl_registry_bind(r, name, &wp_fractional_scale_manager_v1_interface, 1);
    } else if (!strcmp(iface, wl_output_interface.name) && ver >= 2) {
        struct out *o = calloc(1, sizeof *o);
        if (!o) return;
        o->reg_name = name;
        o->scale = 1;
        o->output = wl_registry_bind(r, name, &wl_output_interface, ver < 4 ? ver : 4);
        wl_output_add_listener(o->output, &output_listener, o);
        struct out **tail = &outs; // keep announcement order: the first one is the "main" monitor
        while (*tail) tail = &(*tail)->next;
        *tail = o;
        wl_apply_selection();
    }
}

static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {
    (void)d; (void)r;
    for (struct out **p = &outs; *p; p = &(*p)->next) {
        if ((*p)->reg_name != name) continue;
        struct out *o = *p;
        wl_out_hide(o);
        if (wl_output_get_version(o->output) >= 3) wl_output_release(o->output);
        else wl_output_destroy(o->output);
        *p = o->next;
        free(o);
        wl_apply_selection(); // the first monitor may have changed
        return;
    }
}
static const struct wl_registry_listener registry_listener = {reg_global, reg_remove};

static bool wl_connect(void) {
    wl = wl_display_connect(NULL);
    if (!wl) return false;
    registry = wl_display_get_registry(wl);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(wl);
    if (!compositor || !layer_shell) {
        LOG("this Wayland compositor doesn't support wlr-layer-shell, which a wallpaper needs.\n"
            "  It works on Sway, Hyprland, KDE Plasma, river, labwc, Wayfire, COSMIC, niri and others.\n"
            "  GNOME doesn't offer it to apps (it needs a GNOME Shell extension instead).");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// X11 (a desktop-type window per monitor, kept at the bottom of the stack)
// ---------------------------------------------------------------------------------------------
enum {
    A_CLIENT_LIST_STACKING, A_CLIENT_LIST, A_WM_STATE, A_STATE_HIDDEN, A_STATE_BELOW, A_STATE_STICKY,
    A_STATE_SKIP_TASKBAR, A_STATE_SKIP_PAGER, A_WINDOW_TYPE, A_TYPE_DESKTOP, A_WM_DESKTOP, A_FRAME_EXTENTS, A_COUNT
};
static const char *const atom_names[A_COUNT] = {
    "_NET_CLIENT_LIST_STACKING", "_NET_CLIENT_LIST", "_NET_WM_STATE", "_NET_WM_STATE_HIDDEN", "_NET_WM_STATE_BELOW",
    "_NET_WM_STATE_STICKY", "_NET_WM_STATE_SKIP_TASKBAR", "_NET_WM_STATE_SKIP_PAGER", "_NET_WM_WINDOW_TYPE",
    "_NET_WM_WINDOW_TYPE_DESKTOP", "_NET_WM_DESKTOP", "_NET_FRAME_EXTENTS",
};
static xcb_atom_t atoms[A_COUNT];
static xcb_connection_t *xc;
static xcb_screen_t *xscreen;
static uint8_t randr_base;
static bool have_randr, have_shape, x_dirty, x_rebuild;
static xcb_colormap_t x_cmap;

static bool x11_connect(void) {
    xdpy = XOpenDisplay(NULL);
    if (!xdpy) return false;
    xc = XGetXCBConnection(xdpy);
    XSetEventQueueOwner(xdpy, XCBOwnsEventQueue);
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(xc));
    for (int i = 0; i < DefaultScreen(xdpy) && it.rem > 1; ++i) xcb_screen_next(&it);
    xscreen = it.data;
    xcb_intern_atom_cookie_t ck[A_COUNT];
    for (int i = 0; i < A_COUNT; ++i) ck[i] = xcb_intern_atom(xc, 0, (uint16_t)strlen(atom_names[i]), atom_names[i]);
    for (int i = 0; i < A_COUNT; ++i) {
        xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(xc, ck[i], NULL);
        atoms[i] = r ? r->atom : XCB_ATOM_NONE;
        free(r);
    }
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(xc, &xcb_randr_id);
    if (ext && ext->present) {
        xcb_randr_query_version_reply_t *v = xcb_randr_query_version_reply(xc, xcb_randr_query_version(xc, 1, 5), NULL);
        have_randr = v && (v->major_version > 1 || v->minor_version >= 5);
        free(v);
        randr_base = ext->first_event;
        if (have_randr) xcb_randr_select_input(xc, xscreen->root, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE);
    }
    ext = xcb_get_extension_data(xc, &xcb_shape_id);
    have_shape = ext && ext->present;
    // Every top-level map/unmap/move/resize, and the window manager's client list, arrive as events.
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    xcb_change_window_attributes(xc, xscreen->root, XCB_CW_EVENT_MASK, &mask);
    xcb_flush(xc);
    return true;
}

static void x11_destroy_outs(void) {
    while (outs) {
        struct out *o = outs;
        outs = o->next;
        if (o->egl) {
            if (eglGetCurrentSurface(EGL_DRAW) == o->egl) eglMakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_ctx);
            eglDestroySurface(egl_dpy, o->egl);
        }
        xcb_destroy_window(xc, o->win);
        free(o);
    }
    if (x_cmap) { xcb_free_colormap(xc, x_cmap); x_cmap = 0; } // only once no window uses it
}

static void x11_add_out(int x, int y, int w, int h, xcb_visualid_t vis, uint8_t depth, xcb_colormap_t cmap) {
    struct out *o = calloc(1, sizeof *o);
    if (!o) return;
    o->x = x; o->y = y; o->w = w; o->h = h;
    o->win = xcb_generate_id(xc);
    uint32_t vals[] = {0, 0, XCB_EVENT_MASK_EXPOSURE, cmap}; // back pixel, border, events, colormap
    xcb_create_window(xc, depth, o->win, xscreen->root, (int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)h, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, vis,
                      XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP, vals);
    xcb_atom_t type = atoms[A_TYPE_DESKTOP];
    xcb_atom_t state[] = {atoms[A_STATE_BELOW], atoms[A_STATE_STICKY], atoms[A_STATE_SKIP_TASKBAR], atoms[A_STATE_SKIP_PAGER]};
    uint32_t all_desktops = 0xFFFFFFFF;
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, o->win, atoms[A_WINDOW_TYPE], XCB_ATOM_ATOM, 32, 1, &type);
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, o->win, atoms[A_WM_STATE], XCB_ATOM_ATOM, 32, COUNT(state), state);
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, o->win, atoms[A_WM_DESKTOP], XCB_ATOM_CARDINAL, 32, 1, &all_desktops);
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, o->win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, 8, "kumowall");
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, o->win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, 18, "kumowall\0kumowall\0");
    if (have_shape) // empty input shape: clicks reach the root window (desktop menus keep working)
        xcb_shape_rectangles(xc, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, XCB_CLIP_ORDERING_UNSORTED, o->win, 0, 0, 0, NULL);
    xcb_map_window(xc, o->win);
    uint32_t geo[] = {(uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h, XCB_STACK_MODE_BELOW};
    xcb_configure_window(xc, o->win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
                                         XCB_CONFIG_WINDOW_HEIGHT | XCB_CONFIG_WINDOW_STACK_MODE, geo);
    Window xw = o->win;
    o->egl = eglCreatePlatformWindowSurface(egl_dpy, egl_cfg, &xw, NULL);
    if (o->egl == EGL_NO_SURFACE) { LOG("couldn't create a drawing surface (EGL error 0x%x)", eglGetError()); o->egl = NULL; }
    struct out **tail = &outs;
    while (*tail) tail = &(*tail)->next;
    *tail = o;
}

static void x11_build_outs(void) {
    x11_destroy_outs();
    EGLint vid = 0;
    eglGetConfigAttrib(egl_dpy, egl_cfg, EGL_NATIVE_VISUAL_ID, &vid);
    uint8_t depth = 0;
    for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(xscreen); d.rem && !depth; xcb_depth_next(&d))
        for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data); v.rem; xcb_visualtype_next(&v))
            if (v.data->visual_id == (xcb_visualid_t)vid) { depth = d.data->depth; break; }
    if (!depth) { vid = (EGLint)xscreen->root_visual; depth = xscreen->root_depth; }
    xcb_colormap_t cmap = x_cmap = xcb_generate_id(xc);
    xcb_create_colormap(xc, XCB_COLORMAP_ALLOC_NONE, cmap, xscreen->root, (xcb_visualid_t)vid);

    bool added = false;
    if (have_randr) {
        xcb_randr_get_monitors_reply_t *m = xcb_randr_get_monitors_reply(xc, xcb_randr_get_monitors(xc, xscreen->root, 1), NULL);
        if (m) {
            bool any_primary = false;
            for (xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(m); it.rem; xcb_randr_monitor_info_next(&it))
                any_primary = any_primary || it.data->primary;
            for (xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(m); it.rem; xcb_randr_monitor_info_next(&it)) {
                xcb_randr_monitor_info_t *mi = it.data;
                if (!cfg.all_monitors && any_primary && !mi->primary) continue; // no primary set: the first one
                x11_add_out(mi->x, mi->y, mi->width, mi->height, (xcb_visualid_t)vid, depth, cmap);
                added = true;
                if (!cfg.all_monitors) break;
            }
            free(m);
        }
    }
    if (!added) x11_add_out(0, 0, xscreen->width_in_pixels, xscreen->height_in_pixels, (xcb_visualid_t)vid, depth, cmap);
    xcb_flush(xc);
    for (struct out *o = outs; o; o = o->next) draw_out(o);
    x_dirty = true;
}

// The still-visible part of a monitor, as a list of rectangles.
struct rect { int x0, y0, x1, y1; };
struct rects { struct rect *r; size_t n, cap; };

static bool rects_push(struct rects *s, struct rect r) {
    if (r.x0 >= r.x1 || r.y0 >= r.y1) return true;
    if (s->n == s->cap) {
        if (s->cap >= 4096) return false; // absurdly fragmented: give up and call it visible
        size_t cap = s->cap ? s->cap * 2 : 16;
        struct rect *p = realloc(s->r, cap * sizeof *p);
        if (!p) return false;
        s->r = p;
        s->cap = cap;
    }
    s->r[s->n++] = r;
    return true;
}

static bool rects_subtract(struct rects *s, struct rect w) {
    struct rects out = {0};
    bool ok = true;
    for (size_t i = 0; i < s->n && ok; ++i) {
        struct rect a = s->r[i];
        if (w.x1 <= a.x0 || w.x0 >= a.x1 || w.y1 <= a.y0 || w.y0 >= a.y1) { ok = rects_push(&out, a); continue; }
        int iy0 = a.y0 > w.y0 ? a.y0 : w.y0, iy1 = a.y1 < w.y1 ? a.y1 : w.y1;
        ok = rects_push(&out, (struct rect){a.x0, a.y0, a.x1, iy0}) &&            // above
             rects_push(&out, (struct rect){a.x0, iy1, a.x1, a.y1}) &&            // below
             rects_push(&out, (struct rect){a.x0, iy0, w.x0 > a.x0 ? w.x0 : a.x0, iy1}) && // left
             rects_push(&out, (struct rect){w.x1 < a.x1 ? w.x1 : a.x1, iy0, a.x1, iy1});   // right
    }
    free(s->r);
    *s = out;
    return ok;
}

static bool prop_has(xcb_get_property_reply_t *r, xcb_atom_t a) {
    if (!r || r->format != 32) return false;
    xcb_atom_t *v = xcb_get_property_value(r);
    for (int i = 0, n = xcb_get_property_value_length(r) / 4; i < n; ++i)
        if (v[i] == a) return true;
    return false;
}

// Windows add up: two side-by-side windows hide the desktop as well as one maximized window.
static void x11_check_covered(void) {
    x_dirty = false;
    xcb_get_property_reply_t *list = xcb_get_property_reply(
        xc, xcb_get_property(xc, 0, xscreen->root, atoms[A_CLIENT_LIST_STACKING], XCB_ATOM_WINDOW, 0, 8192), NULL);
    if (!list || !xcb_get_property_value_length(list)) {
        free(list);
        list = xcb_get_property_reply(xc, xcb_get_property(xc, 0, xscreen->root, atoms[A_CLIENT_LIST], XCB_ATOM_WINDOW, 0, 8192), NULL);
    }
    int n = list ? xcb_get_property_value_length(list) / 4 : 0;
    xcb_window_t *wins = list ? xcb_get_property_value(list) : NULL;

    struct rects *vis = NULL;
    size_t nouts = 0;
    for (struct out *o = outs; o; o = o->next) ++nouts;
    vis = calloc(nouts ? nouts : 1, sizeof *vis);
    bool ok = vis != NULL;
    size_t i = 0;
    for (struct out *o = outs; o && ok; o = o->next, ++i) ok = rects_push(&vis[i], (struct rect){o->x, o->y, o->x + o->w, o->y + o->h});

    if (ok && n > 0) {
        // Send every request first, then read the replies: one round trip for all windows.
        xcb_get_window_attributes_cookie_t *ca = malloc((size_t)n * sizeof *ca);
        xcb_get_geometry_cookie_t *cg = malloc((size_t)n * sizeof *cg);
        xcb_translate_coordinates_cookie_t *ct = malloc((size_t)n * sizeof *ct);
        xcb_get_property_cookie_t *cs = malloc((size_t)n * sizeof *cs), *cy = malloc((size_t)n * sizeof *cy);
        xcb_get_property_cookie_t *cf = malloc((size_t)n * sizeof *cf);
        if (ca && cg && ct && cs && cy && cf) {
            for (int k = 0; k < n; ++k) {
                ca[k] = xcb_get_window_attributes(xc, wins[k]);
                cg[k] = xcb_get_geometry(xc, wins[k]);
                ct[k] = xcb_translate_coordinates(xc, wins[k], xscreen->root, 0, 0);
                cs[k] = xcb_get_property(xc, 0, wins[k], atoms[A_WM_STATE], XCB_ATOM_ATOM, 0, 32);
                cy[k] = xcb_get_property(xc, 0, wins[k], atoms[A_WINDOW_TYPE], XCB_ATOM_ATOM, 0, 32);
                cf[k] = xcb_get_property(xc, 0, wins[k], atoms[A_FRAME_EXTENTS], XCB_ATOM_CARDINAL, 0, 4);
            }
            for (int k = 0; k < n; ++k) {
                xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(xc, ca[k], NULL);
                xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(xc, cg[k], NULL);
                xcb_translate_coordinates_reply_t *t = xcb_translate_coordinates_reply(xc, ct[k], NULL);
                xcb_get_property_reply_t *s = xcb_get_property_reply(xc, cs[k], NULL);
                xcb_get_property_reply_t *y = xcb_get_property_reply(xc, cy[k], NULL);
                xcb_get_property_reply_t *f = xcb_get_property_reply(xc, cf[k], NULL);
                // Panels and docks count too: like the taskbar on Windows, they hide the wallpaper under them.
                bool counts = a && g && t && a->map_state == XCB_MAP_STATE_VIEWABLE && !prop_has(s, atoms[A_STATE_HIDDEN]) &&
                              !prop_has(y, atoms[A_TYPE_DESKTOP]);
                if (counts && ok) {
                    struct rect w = {t->dst_x, t->dst_y, t->dst_x + g->width, t->dst_y + g->height};
                    // The client area leaves out the window manager's frame; a maximized window's title
                    // bar alone is more than the sliver allowance, so add the frame back.
                    if (f && f->format == 32 && xcb_get_property_value_length(f) == 16) {
                        const uint32_t *e = xcb_get_property_value(f); // left, right, top, bottom
                        if (e[0] < 4096 && e[1] < 4096 && e[2] < 4096 && e[3] < 4096) {
                            w.x0 -= (int)e[0]; w.x1 += (int)e[1]; w.y0 -= (int)e[2]; w.y1 += (int)e[3];
                        }
                    }
                    for (size_t m = 0; m < nouts && ok; ++m) ok = rects_subtract(&vis[m], w);
                }
                free(a); free(g); free(t); free(s); free(y); free(f);
            }
        } else ok = false;
        free(ca); free(cg); free(ct); free(cs); free(cy); free(cf);
    }
    free(list);

    // Hidden if nothing is left, or only slivers (gaps between tiled windows): under 0.5% of the screen.
    bool all = ok && nouts > 0;
    i = 0;
    for (struct out *o = outs; o; o = o->next, ++i) {
        long long left = 0, total = (long long)o->w * o->h;
        if (vis) for (size_t k = 0; k < vis[i].n; ++k) left += (long long)(vis[i].r[k].x1 - vis[i].r[k].x0) * (vis[i].r[k].y1 - vis[i].r[k].y0);
        o->hidden = ok && left * 200 < total;
        all = all && o->hidden;
        if (vis) free(vis[i].r);
    }
    free(vis);
    all_hidden = all;
    update_play_state();
}

static void x11_events(void) {
    xcb_generic_event_t *ev;
    while ((ev = xcb_poll_for_event(xc))) {
        uint8_t type = ev->response_type & 0x7f;
        if (type == XCB_EXPOSE) {
            xcb_window_t w = ((xcb_expose_event_t *)ev)->window;
            for (struct out *o = outs; o; o = o->next)
                if (o->win == w && ((xcb_expose_event_t *)ev)->count == 0) draw_out(o);
        } else if (type == XCB_CONFIGURE_NOTIFY || type == XCB_MAP_NOTIFY || type == XCB_UNMAP_NOTIFY ||
                   type == XCB_DESTROY_NOTIFY || type == XCB_PROPERTY_NOTIFY) {
            x_dirty = true;
        } else if (have_randr && type == randr_base + XCB_RANDR_SCREEN_CHANGE_NOTIFY) {
            x_rebuild = true;
        }
        free(ev);
    }
    if (xcb_connection_has_error(xc)) { LOG("lost the connection to the X server"); quitting = true; }
}

// ---------------------------------------------------------------------------------------------
// EGL
// ---------------------------------------------------------------------------------------------
static bool egl_ready(void) { return egl_ctx != EGL_NO_CONTEXT; }

static bool egl_init(void) {
    egl_dpy = wl ? eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, wl, NULL)
                 : eglGetPlatformDisplay(EGL_PLATFORM_X11_KHR, xdpy, NULL);
    EGLint major, minor;
    if (egl_dpy == EGL_NO_DISPLAY || !eglInitialize(egl_dpy, &major, &minor)) return false;
    // No alpha: the surfaces are opaque, so the compositor never has to blend them.
    const struct { EGLenum api; EGLint bit; EGLint ctx[3]; } tries[] = {
        {EGL_OPENGL_API, EGL_OPENGL_BIT, {EGL_NONE}},
        {EGL_OPENGL_ES_API, EGL_OPENGL_ES3_BIT, {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE}},
        {EGL_OPENGL_ES_API, EGL_OPENGL_ES2_BIT, {EGL_CONTEXT_MAJOR_VERSION, 2, EGL_NONE}},
    };
    for (size_t i = 0; i < COUNT(tries) && egl_ctx == EGL_NO_CONTEXT; ++i) {
        EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                          EGL_ALPHA_SIZE, 0, EGL_RENDERABLE_TYPE, tries[i].bit, EGL_NONE};
        EGLint n = 0;
        if (!eglBindAPI(tries[i].api) || !eglChooseConfig(egl_dpy, attrs, &egl_cfg, 1, &n) || n < 1) continue;
        egl_ctx = eglCreateContext(egl_dpy, egl_cfg, EGL_NO_CONTEXT, tries[i].ctx);
    }
    if (egl_ctx == EGL_NO_CONTEXT) return false;
    // Without a surface, if the driver allows it, so the video can start loading right away.
    if (eglMakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_ctx)) ensure_render_ctx();
    return true;
}

// ---------------------------------------------------------------------------------------------
// D-Bus: lock, sleep, battery, power profile
// ---------------------------------------------------------------------------------------------
static sd_bus *bus;
static char session_path[256];

static void read_power(void) {
    int b = 0;
    if (sd_bus_get_property_trivial(bus, "org.freedesktop.UPower", "/org/freedesktop/UPower", "org.freedesktop.UPower",
                                    "OnBattery", NULL, 'b', &b) >= 0)
        on_battery = b;
    char *p = NULL;
    if (sd_bus_get_property_string(bus, "org.freedesktop.UPower.PowerProfiles", "/org/freedesktop/UPower/PowerProfiles",
                                   "org.freedesktop.UPower.PowerProfiles", "ActiveProfile", NULL, &p) < 0)
        sd_bus_get_property_string(bus, "net.hadess.PowerProfiles", "/net/hadess/PowerProfiles", "net.hadess.PowerProfiles",
                                   "ActiveProfile", NULL, &p);
    power_saver = p && !strcmp(p, "power-saver");
    free(p);
}

static void read_lock(void) {
    int b = 0;
    if (session_path[0] && sd_bus_get_property_trivial(bus, "org.freedesktop.login1", session_path,
                                                       "org.freedesktop.login1.Session", "LockedHint", NULL, 'b', &b) >= 0)
        locked = b;
}

static int on_props(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)m; (void)u; (void)e;
    read_power();
    read_lock();
    update_play_state();
    return 0;
}
static int on_sleep(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)u; (void)e;
    int b = 0;
    if (sd_bus_message_read(m, "b", &b) >= 0) sleeping = b;
    update_play_state();
    return 0;
}

static void dbus_init(void) {
    if (sd_bus_open_system(&bus) < 0) { bus = NULL; LOG("no system D-Bus: won't pause on lock or battery"); return; }
    sd_bus_message *reply = NULL;
    const char *path = NULL;
    if (sd_bus_call_method(bus, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
                           "GetSession", NULL, &reply, "s", "auto") >= 0 ||
        sd_bus_call_method(bus, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
                           "GetSessionByPID", NULL, &reply, "u", (uint32_t)getpid()) >= 0) {
        if (sd_bus_message_read(reply, "o", &path) >= 0) copy_str(session_path, sizeof session_path, path);
    }
    sd_bus_message_unref(reply);
    const char *props = "org.freedesktop.DBus.Properties";
    if (session_path[0]) {
        // LockedHint, not the Lock/Unlock signals: those ask lockers to act, and many never send Unlock.
        sd_bus_match_signal(bus, NULL, NULL, session_path, props, "PropertiesChanged", on_props, NULL);
    }
    sd_bus_match_signal(bus, NULL, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
                        "PrepareForSleep", on_sleep, NULL);
    sd_bus_match_signal(bus, NULL, NULL, "/org/freedesktop/UPower", props, "PropertiesChanged", on_props, NULL);
    sd_bus_match_signal(bus, NULL, NULL, "/org/freedesktop/UPower/PowerProfiles", props, "PropertiesChanged", on_props, NULL);
    sd_bus_match_signal(bus, NULL, NULL, "/net/hadess/PowerProfiles", props, "PropertiesChanged", on_props, NULL);
    read_power();
    read_lock();
}

// ---------------------------------------------------------------------------------------------
// Control socket: `kumowall VIDEO`, `kumowall --pause` etc. talk to the running copy through it.
// ---------------------------------------------------------------------------------------------
static char sock_path[sizeof(((struct sockaddr_un *)0)->sun_path)];

static void sock_init_path(void) {
    const char *r = getenv("XDG_RUNTIME_DIR");
    if (r && r[0] == '/') snprintf(sock_path, sizeof sock_path, "%s/kumowall.sock", r);
    else snprintf(sock_path, sizeof sock_path, "/tmp/kumowall-%u.sock", (unsigned)getuid());
}

// Only our own user may be on the other end: the /tmp fallback path is a shared directory.
static bool peer_is_us(int fd) {
    struct ucred c;
    socklen_t len = sizeof c;
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &c, &len) == 0 && c.uid == getuid();
}

static int sock_connect(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    copy_str(a.sun_path, sizeof a.sun_path, sock_path);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a) == 0 && peer_is_us(fd)) return fd;
    if (fd >= 0) close(fd);
    return -1;
}

// Sends one command to the running copy and prints its answer. -1 if none is running.
static int send_cmd(const char *cmd, bool print) {
    int fd = sock_connect();
    if (fd < 0) return -1;
    char buf[PATH_MAX + 32];
    int len = snprintf(buf, sizeof buf, "%s\n", cmd);
    if (len < 0 || len >= (int)sizeof buf || write(fd, buf, (size_t)len) != len) { close(fd); return 1; }
    shutdown(fd, SHUT_WR);
    ssize_t got, total = 0;
    while (total < (ssize_t)sizeof buf - 1 && (got = read(fd, buf + total, sizeof buf - 1 - (size_t)total)) > 0) total += got;
    close(fd);
    buf[total] = 0;
    if (print && total) fputs(buf, stdout);
    return strncmp(buf, "error", 5) ? 0 : 1;
}

static bool sock_listen(void) {
    ctl_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    copy_str(a.sun_path, sizeof a.sun_path, sock_path);
    unlink(sock_path); // only reached when nothing answered on it: a leftover from a crash
    mode_t old = umask(0077);
    bool ok = ctl_fd >= 0 && bind(ctl_fd, (struct sockaddr *)&a, sizeof a) == 0 && listen(ctl_fd, 4) == 0;
    umask(old);
    return ok;
}

static void apply_config(bool monitors_changed);

static void reload(void) {
    bool all = cfg.all_monitors;
    char video[PATH_MAX];
    copy_str(video, sizeof video, cfg.video);
    load_config();
    if (strcmp(video, cfg.video) && file_exists(cfg.video)) { waiting_saved = false; load(cfg.video); }
    apply_config(all != cfg.all_monitors);
}

static void handle_client(void) {
    int fd = accept4(ctl_fd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) return;
    if (!peer_is_us(fd)) { close(fd); return; }
    struct timeval tv = {0, 200000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char buf[PATH_MAX + 32];
    ssize_t got, total = 0;
    while (total < (ssize_t)sizeof buf - 1 && (got = read(fd, buf + total, sizeof buf - 1 - (size_t)total)) > 0) {
        total += got;
        if (memchr(buf, '\n', (size_t)total)) break;
    }
    buf[total] = 0;
    buf[strcspn(buf, "\n")] = 0;
    char reply[PATH_MAX + 64] = "ok\n";
    if (!strncmp(buf, "video ", 6)) {
        if (file_exists(buf + 6)) {
            copy_str(cfg.video, sizeof cfg.video, buf + 6);
            save_config();
            waiting_saved = false;
            load(cfg.video);
            snprintf(reply, sizeof reply, "Wallpaper set to: %s\n", cfg.video);
        } else snprintf(reply, sizeof reply, "error: can't find %s\n", buf + 6);
    } else if (!strcmp(buf, "pause")) { manual_pause = true; update_play_state(); }
    else if (!strcmp(buf, "resume")) { manual_pause = false; update_play_state(); }
    else if (!strcmp(buf, "toggle")) { manual_pause = !manual_pause; update_play_state(); }
    else if (!strcmp(buf, "reload")) reload();
    else if (!strcmp(buf, "quit")) quitting = true;
    else if (!strcmp(buf, "status")) {
        snprintf(reply, sizeof reply, "kumowall %s - %s\nvideo: %s\n", KUMOWALL_VERSION_STR, state_text(), have_source ? source : "(none)");
    } else snprintf(reply, sizeof reply, "error: unknown command\n");
    ssize_t w = write(fd, reply, strlen(reply));
    (void)w;
    close(fd);
}

// ---------------------------------------------------------------------------------------------
// Settings changes, autostart
// ---------------------------------------------------------------------------------------------
static void apply_config(bool monitors_changed) {
    if (monitors_changed) {
        if (wl) wl_apply_selection();
        else { x11_build_outs(); }
    }
    update_play_state();
}

static int set_autostart(bool on) {
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    char dir[PATH_MAX], file[PATH_MAX + 32];
    if (x && x[0] == '/') snprintf(dir, sizeof dir, "%s/autostart", x);
    else snprintf(dir, sizeof dir, "%s/.config/autostart", h ? h : ".");
    snprintf(file, sizeof file, "%s/kumowall.desktop", dir);
    if (!on) {
        if (unlink(file) && errno != ENOENT) { perror(file); return 1; }
        puts("kumowall won't start when you log in.");
        return 0;
    }
    char exe[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (len <= 0) return 1;
    exe[len] = 0;
    char quoted[2 * PATH_MAX + 3], *q = quoted; // Desktop Entry quoting
    *q++ = '"';
    for (const char *s = exe; *s; ++s) {
        if (strchr("\"`$\\", *s)) *q++ = '\\';
        *q++ = *s;
    }
    *q++ = '"';
    *q = 0;
    char parent[PATH_MAX];
    copy_str(parent, sizeof parent, dir);
    char *slash = strrchr(parent, '/');
    if (slash) { *slash = 0; mkdir(parent, 0755); }
    mkdir(dir, 0755);
    FILE *f = fopen(file, "w");
    if (!f) { perror(file); return 1; }
    fprintf(f, "[Desktop Entry]\nType=Application\nName=kumowall\nComment=Video wallpaper\nExec=%s\n"
               "NoDisplay=true\nX-GNOME-Autostart-enabled=true\n", quoted);
    if (fclose(f)) { perror(file); return 1; }
    printf("kumowall will start when you log in (%s).\n"
           "On Sway, Hyprland and other compositors that don't read ~/.config/autostart, add\n"
           "  %s\nto your compositor's startup commands instead.\n", file, exe);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Entry
// ---------------------------------------------------------------------------------------------
static void about(void) {
    printf("kumowall %s\n"
           "Video wallpapers made to use as little of your PC as possible.\n\n"
           "by %s\n%s\n\n"
           "%s\n"
           "kumowall is free software under the GNU General Public License v3.0\n"
           "(https://www.gnu.org/licenses/gpl-3.0.html). You can share and change it under that\n"
           "license. It comes with no warranty.\n",
           KUMOWALL_VERSION_STR, KUMOWALL_AUTHOR, KUMOWALL_URL, KUMOWALL_COPYRIGHT);
}

static void usage(void) {
    puts("Usage:\n"
         "  kumowall                      start kumowall (or show its status if it's running)\n"
         "  kumowall VIDEO                set the wallpaper video (starts kumowall if needed)\n"
         "  kumowall --pause | --resume | --toggle\n"
         "  kumowall --status             what it's doing, and why if it's idle\n"
         "  kumowall --quit\n"
         "  kumowall --pause-on-battery on|off   (default on)\n"
         "  kumowall --all-monitors on|off       (default on; off shows it on the main monitor only)\n"
         "  kumowall --autostart on|off          start when you log in\n"
         "  kumowall --reload             re-read ~/.config/kumowall/kumowall.conf after editing it\n"
         "  kumowall --foreground         don't go to the background (for scripts and service managers)\n"
         "  kumowall --about | --help");
}

static int set_flag(const char *name, const char *v, bool *field) {
    if (!v || (strcmp(v, "on") && strcmp(v, "off"))) { fprintf(stderr, "kumowall: %s needs on or off\n", name); return 2; }
    load_config();
    *field = !strcmp(v, "on");
    if (!save_config()) { perror(cfg_file); return 1; }
    printf("%s is now %s.\n", name + 2, v);
    send_cmd("reload", false);
    return 0;
}

int main(int argc, char **argv) {
    config_paths();
    sock_init_path();
    bool foreground = false;
    char video_arg[PATH_MAX] = "";
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (!strcmp(a, "--help") || !strcmp(a, "-h")) { usage(); return 0; }
        if (!strcmp(a, "--about") || !strcmp(a, "--version")) { about(); return 0; }
        if (!strcmp(a, "--foreground")) { foreground = true; continue; }
        if (!strcmp(a, "--pause-on-battery")) return set_flag(a, i + 1 < argc ? argv[i + 1] : NULL, &cfg.pause_on_battery);
        if (!strcmp(a, "--all-monitors")) return set_flag(a, i + 1 < argc ? argv[i + 1] : NULL, &cfg.all_monitors);
        if (!strcmp(a, "--autostart")) {
            const char *v = i + 1 < argc ? argv[i + 1] : "";
            if (strcmp(v, "on") && strcmp(v, "off")) { fputs("kumowall: --autostart needs on or off\n", stderr); return 2; }
            return set_autostart(!strcmp(v, "on"));
        }
        static const char *const cmds[] = {"--pause", "--resume", "--toggle", "--status", "--quit", "--reload"};
        for (size_t c = 0; c < COUNT(cmds); ++c) {
            if (strcmp(a, cmds[c])) continue;
            int r = send_cmd(a + 2, true);
            if (r < 0) { puts("kumowall isn't running."); return !strcmp(a, "--status") || !strcmp(a, "--quit") ? 0 : 1; }
            return r;
        }
        if (a[0] == '-') { fprintf(stderr, "kumowall: unknown option %s\n", a); usage(); return 2; }
        if (!realpath(a, video_arg) || !file_exists(video_arg)) { fprintf(stderr, "kumowall: can't find %s\n", a); return 1; }
    }

    // Already running: hand it the video (or show what it's doing) and leave.
    if (video_arg[0]) {
        char cmd[PATH_MAX + 8];
        snprintf(cmd, sizeof cmd, "video %s", video_arg);
        int r = send_cmd(cmd, true);
        if (r >= 0) return r;
    } else if (send_cmd("status", true) >= 0) {
        return 0;
    }

    load_config();
    if (video_arg[0]) { copy_str(cfg.video, sizeof cfg.video, video_arg); save_config(); }
    char start[PATH_MAX] = "", bundled[PATH_MAX];
    if (file_exists(cfg.video)) copy_str(start, sizeof start, cfg.video);
    else {
        bool have_bundled = bundled_video(bundled, sizeof bundled);
        if (cfg.video[0]) {
            // The saved video may be on a drive that isn't mounted yet: show the clouds meanwhile,
            // without saving them over the user's choice, and load it as soon as something mounts.
            LOG("can't find %s right now; it'll load when its drive appears.", cfg.video);
            waiting_saved = true;
            if (have_bundled) copy_str(start, sizeof start, bundled);
        } else if (have_bundled) {
            copy_str(start, sizeof start, bundled);
        } else {
            fputs("kumowall: no video set. Start it with one:\n  kumowall /path/to/video.mp4\n", stderr);
            return 1;
        }
    }

    // Connect before going to the background, so "it doesn't work here" is said in the terminal.
    bool is_wl = getenv("WAYLAND_DISPLAY") && getenv("WAYLAND_DISPLAY")[0];
    if (is_wl ? !wl_connect() : !x11_connect()) {
        if (!is_wl) LOG("can't connect to a display (no WAYLAND_DISPLAY or DISPLAY).");
        return 1;
    }
    if (!sock_listen()) { LOG("can't create %s: %s", sock_path, strerror(errno)); return 1; }

    if (!foreground && isatty(STDOUT_FILENO)) {
        pid_t pid = fork();
        if (pid < 0) { perror("fork"); return 1; }
        if (pid > 0) {
            printf("kumowall is running%s. Stop it with: kumowall --quit\n", start[0] ? "" : " (waiting for the video's drive)");
            _exit(0);
        }
        setsid();
        int null = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (null >= 0) { dup2(null, STDIN_FILENO); dup2(null, STDOUT_FILENO); close(null); }
    }

    // Be a good citizen: lower CPU priority. Threads mpv starts later inherit it.
    setpriority(PRIO_PROCESS, 0, 10);
    signal(SIGPIPE, SIG_IGN);
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGHUP);
    sigprocmask(SIG_BLOCK, &sigs, NULL); // before mpv's threads exist, so they inherit the mask
    sig_fd = signalfd(-1, &sigs, SFD_CLOEXEC | SFD_NONBLOCK);
    wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);

    if (!mpv_start()) { LOG("couldn't start libmpv"); return 1; }
    if (!egl_init()) { LOG("couldn't set up OpenGL through EGL (EGL error 0x%x)", eglGetError()); return 1; }
    dbus_init();
    if (wl) wl_apply_selection();
    else x11_build_outs();
    if (start[0]) load(start);

    while (!quitting) {
        struct pollfd p[7] = {
            {wl ? wl_display_get_fd(wl) : xcb_get_file_descriptor(xc), POLLIN, 0},
            {wake_fd, POLLIN, 0}, {ctl_fd, POLLIN, 0}, {timer_fd, POLLIN, 0}, {sig_fd, POLLIN, 0},
            {bus ? sd_bus_get_fd(bus) : -1, bus ? (short)sd_bus_get_events(bus) : 0, 0},
            {-1, POLLPRI, 0},
        };
        if (waiting_saved && mount_fd < 0) mount_fd = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
        if (waiting_saved) p[6].fd = mount_fd;
        int timeout = -1;
        uint64_t usec;
        if (bus && sd_bus_get_timeout(bus, &usec) >= 0 && usec != UINT64_MAX) {
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            uint64_t now = (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
            timeout = usec <= now ? 0 : (int)((usec - now + 999) / 1000);
        }

        if (wl) {
            while (wl_display_prepare_read(wl) != 0) wl_display_dispatch_pending(wl);
            wl_display_flush(wl);
        } else {
            x11_events();
            if (x_rebuild) { x_rebuild = false; x11_build_outs(); }
            if (x_dirty) x11_check_covered();
            xcb_flush(xc);
        }
        int r = poll(p, COUNT(p), timeout);
        if (wl) {
            if (r > 0 && (p[0].revents & POLLIN)) wl_display_read_events(wl);
            else wl_display_cancel_read(wl);
            if (wl_display_dispatch_pending(wl) < 0) { LOG("lost the connection to the compositor"); break; }
        }
        if (r < 0) { if (errno == EINTR) continue; break; }

        if (p[1].revents) {
            uint64_t v;
            ssize_t got = read(wake_fd, &v, sizeof v);
            (void)got;
            mpv_events();
            on_render_update();
        }
        if (p[2].revents) handle_client();
        if (p[3].revents) {
            uint64_t v;
            ssize_t got = read(timer_fd, &v, sizeof v);
            (void)got;
            timer_armed = false;
            // A surface whose last frame hasn't been shown for a second is hidden (covered, off or locked).
            int64_t t = now_ms();
            bool pending = false;
            for (struct out *o = outs; o; o = o->next) {
                if (!o->frame || o->hidden) continue;
                if (t - o->frame_at >= 900) o->hidden = true;
                else pending = true;
            }
            recompute_hidden();
            if (pending && playing) arm_hidden_timer();
        }
        if (p[4].revents) {
            struct signalfd_siginfo si;
            if (read(sig_fd, &si, sizeof si) == sizeof si) {
                if (si.ssi_signo == SIGHUP) reload();
                else quitting = true;
            }
        }
        if (bus && p[5].revents) while (sd_bus_process(bus, NULL) > 0) {}
        if (waiting_saved && p[6].revents) {
            close(mount_fd); // re-open to re-arm the notification
            mount_fd = -1;
            if (file_exists(cfg.video)) { waiting_saved = false; load(cfg.video); }
        }
        if (!waiting_saved && mount_fd >= 0) { close(mount_fd); mount_fd = -1; } // no longer needed
        if (!wl && x_dirty) x11_check_covered();
    }

    // Free the renderer while its context is current, then the player, then the surfaces.
    if (mpv_gl) {
        struct out *o = outs;
        while (o && !o->egl) o = o->next;
        if (o) eglMakeCurrent(egl_dpy, o->egl, o->egl, egl_ctx);
        else eglMakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_ctx);
        mpv_render_context_free(mpv_gl);
    }
    mpv_terminate_destroy(mpv);
    if (wl) {
        for (struct out *o = outs; o; o = o->next) wl_out_hide(o);
        wl_display_flush(wl);
    } else {
        x11_destroy_outs();
        xcb_flush(xc);
    }
    eglMakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(egl_dpy, egl_ctx);
    eglTerminate(egl_dpy);
    if (bus) sd_bus_flush_close_unref(bus);
    unlink(sock_path);
    return 0;
}
