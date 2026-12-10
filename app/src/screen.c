#include "screen.h"

#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>

#include "events.h"
#include "icon.h"
#include "options.h"
#include "titlebar.h"
#include "util/acksync.h"
#include "util/log.h"
#include "util/sdl.h"

#ifdef _WIN32
# include <windows.h>
static DWORD sc_clipboard_seq;
static Uint32 SDLCALL
sc_screen_clipboard_poll_cb(void *userdata, SDL_TimerID timer_id,
                            Uint32 interval);

// Clipboard contents that apps ask clipboard managers to ignore (dictation and
// other transient pastes): the standard markers read by clipboard managers and
// by the Windows clipboard history (which honors them as a DWORD 0).
static bool
sc_clipboard_is_excluded(void) {
    static UINT exclude, history, cloud;
    if (!exclude) {
        exclude = RegisterClipboardFormatW(
            L"ExcludeClipboardContentFromMonitorProcessing");
        history = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
        cloud = RegisterClipboardFormatW(L"CanUploadToCloudClipboard");
    }
    return (exclude && IsClipboardFormatAvailable(exclude))
        || (history && IsClipboardFormatAvailable(history))
        || (cloud && IsClipboardFormatAvailable(cloud));
}
#endif

static void
sc_screen_wake_and_unlock(struct sc_screen *screen);

static void
sc_screen_read_unlock_pin(struct sc_screen *screen, const char *path);

static void
sc_screen_load_toggles(struct sc_screen *screen);

static void
sc_screen_save_toggles(struct sc_screen *screen);

static void
sc_screen_update_toggles(struct sc_screen *screen);

static void
sc_screen_send_show_options(struct sc_screen *screen);

static void
sc_screen_titlebar_action(struct sc_screen *screen, int action);

#define DISPLAY_MARGINS 96

#define DOWNCAST(SINK) container_of(SINK, struct sc_screen, frame_sink)

static void
set_aspect_ratio(struct sc_screen *screen, struct sc_size content_size) {
    assert(content_size.width && content_size.height);

    if (screen->window_aspect_ratio_lock) {
        float ar = (float) content_size.width / content_size.height;
        if (screen->custom_titlebar) {
            // Applied by the title bar, which knows its height
            sc_titlebar_set_aspect_ratio(ar);
            return;
        }
        bool ok = SDL_SetWindowAspectRatio(screen->window, ar, ar);
        if (!ok) {
            LOGW("Could not set window aspect ratio: %s", SDL_GetError());
        }
    }
}

static inline struct sc_size
get_oriented_size(struct sc_size size, enum sc_orientation orientation) {
    struct sc_size oriented_size;
    if (sc_orientation_is_swap(orientation)) {
        oriented_size.width = size.height;
        oriented_size.height = size.width;
    } else {
        oriented_size.width = size.width;
        oriented_size.height = size.height;
    }
    return oriented_size;
}

static inline bool
is_windowed(struct sc_screen *screen) {
    return !(SDL_GetWindowFlags(screen->window) & (SDL_WINDOW_FULLSCREEN
                                                 | SDL_WINDOW_MINIMIZED
                                                 | SDL_WINDOW_MAXIMIZED));
}

// The window size and position excluding our title bar (--custom-titlebar):
// the content area, which is what SDL sizes and positions
static struct sc_size
sc_screen_get_window_size(struct sc_screen *screen) {
    struct sc_size size = sc_sdl_get_window_size(screen->window);
    if (screen->custom_titlebar) {
        int h = sc_titlebar_get_height();
        size.height = (int) size.height > h ? size.height - h : 0;
    }
    return size;
}

// SDL adds the native caption height to the size it is given; the bar may be
// taller
static void
sc_screen_set_window_size(struct sc_screen *screen, struct sc_size size) {
    if (screen->custom_titlebar) {
        size.height += sc_titlebar_get_extra_height();
    }
    sc_sdl_set_window_size(screen->window, size);
}

static struct sc_point
sc_screen_get_window_position(struct sc_screen *screen) {
    struct sc_point point = sc_sdl_get_window_position(screen->window);
    if (screen->custom_titlebar) {
        point.y += sc_titlebar_get_position_offset();
    }
    return point;
}

// get the preferred display bounds (i.e. the screen bounds with some margins)
static bool
get_preferred_display_bounds(struct sc_size *bounds) {
    SDL_Rect rect;
    SDL_DisplayID display = SDL_GetPrimaryDisplay();
    if (!display) {
        LOGW("Could not get primary display: %s", SDL_GetError());
        return false;
    }

    bool ok = SDL_GetDisplayUsableBounds(display, &rect);
    if (!ok) {
        LOGW("Could not get display usable bounds: %s", SDL_GetError());
        return false;
    }

    bounds->width = MAX(0, rect.w - DISPLAY_MARGINS);
    bounds->height = MAX(0, rect.h - DISPLAY_MARGINS);
    return true;
}

static bool
is_optimal_size(struct sc_size current_size, struct sc_size content_size) {
    // The size is optimal if we can recompute one dimension of the current
    // size from the other
    return current_size.height == (uint32_t) current_size.width
                                * content_size.height / content_size.width
        || current_size.width == (uint32_t) current_size.height
                               * content_size.width / content_size.height;
}

// return the optimal size of the window, with the following constraints:
//  - it attempts to keep at least one dimension of the current_size (i.e. it
//    crops the black borders)
//  - it keeps the aspect ratio
//  - it scales down to make it fit in the display_size
static struct sc_size
get_optimal_size(struct sc_size current_size, struct sc_size content_size,
                 bool within_display_bounds) {
    if (content_size.width == 0 || content_size.height == 0) {
        // avoid division by 0
        return current_size;
    }

    struct sc_size window_size;

    struct sc_size display_size;
    if (!within_display_bounds ||
            !get_preferred_display_bounds(&display_size)) {
        // do not constraint the size
        window_size = current_size;
    } else {
        window_size.width = MIN(current_size.width, display_size.width);
        window_size.height = MIN(current_size.height, display_size.height);
    }

    if (is_optimal_size(window_size, content_size)) {
        return window_size;
    }

    bool keep_width = (uint32_t) content_size.width * window_size.height
                    > (uint32_t) content_size.height * window_size.width;
    if (keep_width) {
        // remove black borders on top and bottom
        window_size.height = (uint32_t) content_size.height * window_size.width
                           / content_size.width;
    } else {
        // remove black borders on left and right (or none at all if it already
        // fits)
        window_size.width = (uint32_t) content_size.width * window_size.height
                          / content_size.height;
    }

    return window_size;
}

// initially, there is no current size, so use the frame size as current size
// req_width and req_height, if not 0, are the sizes requested by the user
static inline struct sc_size
get_initial_optimal_size(struct sc_size content_size, uint16_t req_width,
                         uint16_t req_height) {
    struct sc_size window_size;
    if (!req_width && !req_height) {
        window_size = get_optimal_size(content_size, content_size, true);
    } else {
        if (req_width) {
            window_size.width = req_width;
        } else {
            // compute from the requested height
            window_size.width = (uint32_t) req_height * content_size.width
                              / content_size.height;
        }
        if (req_height) {
            window_size.height = req_height;
        } else {
            // compute from the requested width
            window_size.height = (uint32_t) req_width * content_size.height
                               / content_size.width;
        }
    }
    return window_size;
}

static inline void
sc_screen_track_resize(struct sc_screen *screen, struct sc_size size) {
    LOGV("Track resize: %" PRIu16 "x%" PRIu16, size.width, size.height);
    screen->resize_tracker.time = sc_tick_now();
    screen->resize_tracker.size = size;
}

static bool
sc_screen_set_texture_from_surface(struct sc_screen *screen,
                                   SDL_Surface *surface) {
    // The current "frame" texture can be discarded
    sc_texture_reset(&screen->tex);

    if (screen->icon_tex) {
        SDL_DestroyTexture(screen->icon_tex);
    }

    screen->icon_tex = SDL_CreateTextureFromSurface(screen->renderer, surface);
    if (!screen->icon_tex) {
        LOGE("Could not create texture from surface: %s", SDL_GetError());
        return false;
    }

    // Once is_icon_active is true, it may never become false again
    screen->is_icon_active = true;

    return true;
}

static inline bool
sc_screen_is_relative_mode(struct sc_screen *screen) {
    // screen->im.mp may be NULL if --no-control
    return screen->im.mp && screen->im.mp->relative_mode;
}

static void
compute_content_rect(struct sc_size window_size, struct sc_size content_size,
                     bool is_icon, enum sc_render_fit render_fit,
                     SDL_FRect *rect) {
    // Only upscale video frames, not icon
    if (is_icon) {
        if (content_size.width <= window_size.width
                && content_size.height <= window_size.height) {
            // Center without upscaling
            rect->x = (window_size.width - content_size.width) / 2.f;
            rect->y = (window_size.height - content_size.height) / 2.f;
            rect->w = content_size.width;
            rect->h = content_size.height;
            return;
        }
    } else if (render_fit == SC_RENDER_FIT_UNSCALED) {
        // Cast to float first because input sizes are unsigned
        float x = ((float) window_size.width - content_size.width) / 2.f;
        float y = ((float) window_size.height - content_size.height) / 2.f;
        rect->x = MAX(0, x);
        rect->y = MAX(0, y);
        rect->w = content_size.width;
        rect->h = content_size.height;
        return;
    } else if (render_fit == SC_RENDER_FIT_STRETCHED) {
        rect->x = 0;
        rect->y = 0;
        rect->w = window_size.width;
        rect->h = window_size.height;
        return;
    }

    assert(is_icon || render_fit == SC_RENDER_FIT_LETTERBOX);

    if (is_optimal_size(window_size, content_size)) {
        rect->x = 0;
        rect->y = 0;
        rect->w = window_size.width;
        rect->h = window_size.height;
        return;
    }

    bool keep_width = (uint32_t) content_size.width * window_size.height
                    > (uint32_t) content_size.height * window_size.width;
    if (keep_width) {
        rect->x = 0;
        rect->w = window_size.width;
        rect->h = (float) window_size.width * content_size.height
                                            / content_size.width;
        rect->y = (window_size.height - rect->h) / 2.f;
    } else {
        rect->y = 0;
        rect->h = window_size.height;
        rect->w = (float) window_size.height * content_size.width
                                             / content_size.height;
        rect->x = (window_size.width - rect->w) / 2.f;
    }
}

static void
sc_screen_update_content_rect(struct sc_screen *screen) {
    struct sc_size window_size = sc_screen_get_window_size(screen);
    compute_content_rect(window_size, screen->content_size,
                         screen->is_icon_active, screen->render_fit,
                         &screen->rect);
    if (screen->custom_titlebar) {
        screen->rect.y += sc_titlebar_get_height();
    }
}

// render the texture to the renderer
//
// Set the update_content_rect flag if the window or content size may have
// changed, so that the content rectangle is recomputed
static void
sc_screen_render(struct sc_screen *screen, bool update_content_rect) {
    assert(screen->window_shown);

    if (update_content_rect) {
        sc_screen_update_content_rect(screen);
    }

    SDL_Renderer *renderer = screen->renderer;
    struct sc_screen_bg_color bg = screen->bg;
    SDL_SetRenderDrawColor(renderer, bg.r, bg.g, bg.b, 0);
    sc_sdl_render_clear(renderer);

    SDL_Texture *texture = screen->is_icon_active
                         ? screen->icon_tex
                         : sc_texture_get(&screen->tex);
    if (!texture) {
        goto end;
    }

    float scale = SDL_GetWindowPixelDensity(screen->window);
    if (scale == 0) {
        // Just in case, but in practice the function can only fail when window
        // is invalid
        LOGE("Cannot get scale value: %s", SDL_GetError());
        scale = 1;
    }

    SDL_FRect geometry = {
        .x = screen->rect.x * scale,
        .y = screen->rect.y * scale,
        .w = screen->rect.w * scale,
        .h = screen->rect.h * scale,
    };
    enum sc_orientation orientation = screen->orientation;

    const SDL_FRect *srcrect = NULL;
    SDL_FRect frame_rect;
    if (!screen->is_icon_active) {
        struct sc_size frame_size = sc_texture_get_frame_size(&screen->tex);
        frame_rect.x = 0;
        frame_rect.y = 0;
        frame_rect.w = frame_size.width;
        frame_rect.h = frame_size.height;
        srcrect = &frame_rect;
    }

    bool ok = false;
    if (orientation == SC_ORIENTATION_0) {
        // always align to a physical pixel
        geometry.x = (int32_t) geometry.x;
        geometry.y = (int32_t) geometry.y;
        ok = SDL_RenderTexture(renderer, texture, srcrect, &geometry);
    } else {
        unsigned cw_rotation = sc_orientation_get_rotation(orientation);
        double angle = 90 * cw_rotation;

        SDL_FRect *dstrect = NULL;
        SDL_FRect rect;
        if (sc_orientation_is_swap(orientation)) {
            rect.x = geometry.x + (geometry.w - geometry.h) / 2.f;
            rect.y = geometry.y + (geometry.h - geometry.w) / 2.f;
            rect.w = geometry.h;
            rect.h = geometry.w;
            dstrect = &rect;
        } else {
            dstrect = &geometry;
        }

        SDL_FlipMode flip = sc_orientation_is_mirror(orientation)
                              ? SDL_FLIP_HORIZONTAL : 0;

        // always align to a physical pixel
        dstrect->x = (int32_t) dstrect->x;
        dstrect->y = (int32_t) dstrect->y;
        ok = SDL_RenderTextureRotated(renderer, texture, srcrect, dstrect,
                                      angle, NULL, flip);
    }

    if (!ok) {
        LOGE("Could not render texture: %s", SDL_GetError());
    }

    if (screen->toast[0] && SDL_GetTicks() < screen->toast_deadline) {
        // Draw the toast centered near the top, with SDL's built-in 8x8 font
        int out_w, out_h;
        if (SDL_GetCurrentRenderOutputSize(renderer, &out_w, &out_h)) {
            float ts = 3 * scale; // text scale: 24px glyphs
            float text_w = strlen(screen->toast)
                         * SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE;
            float text_h = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE;
            float x = (out_w / ts - text_w) / 2;
            float bar = screen->custom_titlebar
                      ? sc_titlebar_get_height() * scale : 0;
            float y = (16 * scale + bar) / ts;
            float pad = 3;
            SDL_FRect box = {
                .x = x - pad,
                .y = y - pad,
                .w = text_w + 2 * pad,
                .h = text_h + 2 * pad,
            };
            SDL_SetRenderScale(renderer, ts, ts);
            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 190);
            SDL_RenderFillRect(renderer, &box);
            SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
            SDL_RenderDebugText(renderer, x, y, screen->toast);
            SDL_SetRenderScale(renderer, 1, 1);
        }
    }

end:
    if (screen->custom_titlebar) {
        sc_titlebar_render(renderer);
    }
    sc_sdl_render_present(renderer);
}

static Uint32 SDLCALL
sc_screen_toast_timer_cb(void *userdata, SDL_TimerID timer_id,
                         Uint32 interval) {
    (void) userdata;
    (void) timer_id;
    (void) interval;
    sc_push_event(SC_EVENT_TOAST_EXPIRED);
    return 0; // do not repeat
}

static void
sc_screen_show_toast(struct sc_screen *screen, const char *text) {
    const Uint32 duration_ms = 1500;
    snprintf(screen->toast, sizeof(screen->toast), "%s", text);
    screen->toast_deadline = SDL_GetTicks() + duration_ms;
    if (screen->toast_timer) {
        SDL_RemoveTimer(screen->toast_timer);
    }
    screen->toast_timer =
        SDL_AddTimer(duration_ms + 20, sc_screen_toast_timer_cb, NULL);
    if (screen->window_shown) {
        sc_screen_render(screen, false);
    }
}

static void
sc_screen_request_resize_display(struct sc_screen *screen, uint16_t width,
                                 uint16_t height) {
    assert(screen->flex_display);
    assert(!screen->camera);
    if (sc_orientation_is_swap(screen->orientation)) {
        uint16_t tmp = width;
        width = height;
        height = tmp;
    }

    LOGV("resize_display(%" PRIu16 ", %" PRIu16 ")", width, height);
    sc_controller_resize_display(screen->controller, width, height);
}

static void
sc_screen_on_resize(struct sc_screen *screen, const SDL_WindowEvent *event) {
    // This event can be triggered before the window is shown
    if (!screen->window_shown) {
        return;
    }

    if (event->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
        sc_screen_render(screen, true);
    } else {
        assert(event->type == SDL_EVENT_WINDOW_RESIZED);
        if (screen->flex_display) {
            assert(!(event->data1 & ~0xFFFF));
            assert(!(event->data2 & ~0xFFFF));
            uint16_t width = event->data1;
            uint16_t height = event->data2;

            struct sc_resize_tracker *tracker = &screen->resize_tracker;
            if (tracker->time
                    && sc_tick_now() >= tracker->time + SC_TICK_FROM_MS(3000)) {
                // Remove obsolete request
                tracker->time = 0;
            }
            if (tracker->time && tracker->size.width == width
                              && tracker->size.height == height) {
                // This resize event is the result of a previous (recent) resize
                // request triggered by a change in the frame's dimensions.
                LOGV("Ignore local resize: %" PRIu16 "x%" PRIu16,
                     width, height);
                tracker->time = 0;
            } else {
                sc_screen_request_resize_display(screen, width, height);
            }
        }
    }
}

#if defined(__APPLE__) || defined(_WIN32)
# define CONTINUOUS_RESIZING_WORKAROUND
#endif

#ifdef CONTINUOUS_RESIZING_WORKAROUND
// On Windows and MacOS, resizing blocks the event loop, so resizing events are
// not triggered. As a workaround, handle them in an event handler.
//
// <https://bugzilla.libsdl.org/show_bug.cgi?id=2077>
// <https://stackoverflow.com/a/40693139/1987178>
static bool
event_watcher(void *data, SDL_Event *event) {
    struct sc_screen *screen = data;
    assert(screen->video);

    if (event->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED
            || event->type == SDL_EVENT_WINDOW_RESIZED) {
        // In practice, it seems to always be called from the same thread in
        // that specific case. Anyway, it's just a workaround.
        sc_screen_on_resize(screen, &event->window);
    }

    return true;
}
#endif

static bool
sc_screen_frame_sink_open(struct sc_frame_sink *sink,
                          const AVCodecContext *ctx,
                          const struct sc_stream_session *session) {
    assert(ctx->pix_fmt == AV_PIX_FMT_YUV420P);

    struct sc_screen *screen = DOWNCAST(sink);

    if (ctx->width <= 0 || ctx->width > 0xFFFF
            || ctx->height <= 0 || ctx->height > 0xFFFF) {
        LOGE("Invalid video size: %dx%d", ctx->width, ctx->height);
        return false;
    }

    screen->current_session = *session;

    assert(session->video.width && session->video.height);
    if (session->video.width > 0xFFFF || session->video.height > 0xFFFF) {
        LOGE("Size too large: %" PRIu32 "x%" PRIu32, session->video.width,
                                                     session->video.height);
        return false;
    }

    struct sc_size *size = malloc(sizeof(*size));
    if (!size) {
        LOG_OOM();
        return false;
    }
    size->width = session->video.width;
    size->height = session->video.height;

    bool ok = sc_push_event_with_data(SC_EVENT_OPEN_WINDOW, size);
    if (!ok) {
        free(size);
        return false;
    }

#ifndef NDEBUG
    screen->open = true;
#endif

    // nothing to do, the screen is already open on the main thread
    return true;
}

static void
sc_screen_frame_sink_close(struct sc_frame_sink *sink) {
    struct sc_screen *screen = DOWNCAST(sink);
    (void) screen;
#ifndef NDEBUG
    screen->open = false;
#endif

    // nothing to do, the screen lifecycle is not managed by the frame producer
}

static enum sc_sink_result
sc_screen_frame_sink_push(struct sc_frame_sink *sink, const AVFrame *frame) {
    struct sc_screen *screen = DOWNCAST(sink);
    assert(screen->video);

    sc_mutex_lock(&screen->mutex);
    bool previous_skipped = sc_frame_buffer_has_frame(&screen->fb);
    bool ok = sc_frame_buffer_push(&screen->fb, frame);
    screen->prevent_auto_resize = screen->current_session.video.client_resized;
    sc_mutex_unlock(&screen->mutex);
    if (!ok) {
        return SC_SINK_KO;
    }

    if (previous_skipped) {
        sc_fps_counter_add_skipped_frame(&screen->fps_counter);
        // The SC_EVENT_NEW_FRAME triggered for the previous frame will consume
        // this new frame instead
    } else {
        // Post the event on the UI thread
        bool ok = sc_push_event(SC_EVENT_NEW_FRAME);
        if (!ok) {
            return SC_SINK_KO;
        }
    }

    return SC_SINK_OK;
}

static enum sc_sink_result
sc_screen_frame_sink_push_session(struct sc_frame_sink *sink,
                                  const struct sc_stream_session *session) {
    struct sc_screen *screen = DOWNCAST(sink);
    screen->current_session = *session;
    return SC_SINK_OK;
}

bool
sc_screen_init(struct sc_screen *screen,
               const struct sc_screen_params *params) {
    screen->controller = params->controller;

    screen->resize_pending = false;
    screen->window_shown = false;
    screen->paused = false;
    screen->resume_frame = NULL;
    screen->orientation = SC_ORIENTATION_0;
    screen->disconnected = false;
    screen->video_paused = false;
    screen->start_hidden = params->start_hidden;
    screen->audio = params->audio;
    screen->audio_user_paused = params->audio_paused;
    screen->audio_sent_paused = params->audio_paused;
    screen->toast[0] = '\0';
    screen->toast_deadline = 0;
    screen->toast_timer = 0;
    screen->wake_on_show = params->wake_on_show;
    screen->clipboard_to_device = params->clipboard_to_device;
    screen->clipboard_timer = 0;
    screen->clipboard_last_sent = NULL;
    screen->keyboard_lang_count = 0;
    screen->keyboard_lang_sent = -1;
    screen->keyboard_lang_timer = 0;
    if (params->keyboard_languages) {
        // "0409:-613867059,0402:505986749"
        const char *p = params->keyboard_languages;
        while (*p && screen->keyboard_lang_count < 8) {
            char *end;
            unsigned long id = strtoul(p, &end, 16);
            if (*end != ':') {
                LOGW("Invalid --keyboard-languages: %s", params->keyboard_languages);
                screen->keyboard_lang_count = 0;
                break;
            }
            long hash = strtol(end + 1, &end, 10);
            screen->keyboard_lang_ids[screen->keyboard_lang_count] = (uint16_t) id;
            screen->keyboard_lang_hashes[screen->keyboard_lang_count] = (int32_t) hash;
            screen->keyboard_lang_count++;
            p = *end == ',' ? end + 1 : end;
        }
    }
#ifdef _WIN32
    if (screen->clipboard_to_device != SC_CLIPBOARD_TO_DEVICE_OFF) {
        sc_clipboard_seq = GetClipboardSequenceNumber(); // not the current one
        SDL_AddTimer(300, sc_screen_clipboard_poll_cb, NULL);
    }
#endif
    screen->custom_titlebar = false;
    screen->orientation_lock = SC_DEVICE_ORIENTATION_LOCK_NONE;
    screen->screen_off_while_shown = params->screen_off_while_shown;
    screen->lock_on_hide = params->lock_on_hide;
    screen->toggles_file = NULL;
    if (params->toggles_file) {
        screen->toggles_file = strdup(params->toggles_file);
        if (!screen->toggles_file) {
            LOG_OOM();
        } else {
            sc_screen_load_toggles(screen);
        }
    }
    screen->unlock_pin[0] = '\0';
    if (params->unlock_pin_file) {
        sc_screen_read_unlock_pin(screen, params->unlock_pin_file);
    }
    screen->disconnect_started = false;

    screen->video = params->video;
    screen->camera = params->camera;
    screen->window_aspect_ratio_lock = params->window_aspect_ratio_lock;
    screen->render_fit = params->render_fit;
    screen->flex_display = params->flex_display;

    screen->bg.r = (params->background_color >> 16) & 0xFF;
    screen->bg.g = (params->background_color >> 8) & 0xFF;
    screen->bg.b = params->background_color & 0xFF;

    screen->req.x = params->window_x;
    screen->req.y = params->window_y;
    screen->req.width = params->window_width;
    screen->req.height = params->window_height;
    screen->req.fullscreen = params->fullscreen;
    screen->req.start_fps_counter = params->start_fps_counter;

    screen->prevent_auto_resize = false;

    screen->resize_tracker.time = 0;
    screen->resize_tracker.size.width = 0;
    screen->resize_tracker.size.height = 0;

    bool ok = sc_mutex_init(&screen->mutex);
    if (!ok) {
        return false;
    }

    ok = sc_frame_buffer_init(&screen->fb);
    if (!ok) {
        goto error_destroy_mutex;
    }

    if (!sc_fps_counter_init(&screen->fps_counter)) {
        goto error_destroy_frame_buffer;
    }

    if (screen->video) {
        screen->orientation = params->orientation;
        if (screen->orientation != SC_ORIENTATION_0) {
            LOGI("Initial display orientation set to %s",
                 sc_orientation_get_name(screen->orientation));
        }
    }

    // Always create the window hidden to prevent blinking during initialization
    uint32_t window_flags = SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN;
    if (params->always_on_top) {
        window_flags |= SDL_WINDOW_ALWAYS_ON_TOP;
    }
    if (params->window_borderless) {
        window_flags |= SDL_WINDOW_BORDERLESS;
    }
    if (params->video) {
        // The window will be shown on first frame
        window_flags |= SDL_WINDOW_RESIZABLE;
    }

    const char *title = params->window_title;
    assert(title);

    int x = SDL_WINDOWPOS_UNDEFINED;
    int y = SDL_WINDOWPOS_UNDEFINED;
    int width = 256;
    int height = 256;
    if (params->window_x != SC_WINDOW_POSITION_UNDEFINED) {
        x = params->window_x;
    }
    if (params->window_y != SC_WINDOW_POSITION_UNDEFINED) {
        y = params->window_y;
    }
    if (params->window_width) {
        width = params->window_width;
    }
    if (params->window_height) {
        height = params->window_height;
    }

    // The window will be positioned and sized on first video frame
    screen->window =
        sc_sdl_create_window(title, x, y, width, height, window_flags);
    if (!screen->window) {
        LOGE("Could not create window: %s", SDL_GetError());
        goto error_destroy_fps_counter;
    }

    screen->renderer = SDL_CreateRenderer(screen->window, NULL);
    if (!screen->renderer) {
        LOGE("Could not create renderer: %s", SDL_GetError());
        goto error_destroy_window;
    }

    if (params->custom_titlebar) {
        screen->custom_titlebar =
            sc_titlebar_init(screen->window, params->minimize_hides);
        sc_screen_update_toggles(screen);
    }
    // The device applies them (screen off while shown, lock on hide)
    sc_screen_send_show_options(screen);

#ifdef SC_DISPLAY_FORCE_OPENGL_CORE_PROFILE
    screen->gl_context = NULL;

    // starts with "opengl"
    const char *renderer_name = SDL_GetRendererName(screen->renderer);
    bool use_opengl = renderer_name && !strncmp(renderer_name, "opengl", 6);
    if (use_opengl) {
        // Persuade macOS to give us something better than OpenGL 2.1.
        // If we create a Core Profile context, we get the best OpenGL version.
        bool ok = SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                                      SDL_GL_CONTEXT_PROFILE_CORE);
        if (!ok) {
            LOGW("Could not set a GL Core Profile Context");
        }

        LOGD("Creating OpenGL Core Profile context");
        screen->gl_context = SDL_GL_CreateContext(screen->window);
        if (!screen->gl_context) {
            LOGE("Could not create OpenGL context: %s", SDL_GetError());
            goto error_destroy_renderer;
        }
    }
#endif

    bool mipmaps = params->video && params->mipmaps;
    ok = sc_texture_init(&screen->tex, screen->renderer, mipmaps,
                         params->hwdec_mode);
    if (!ok) {
        goto error_destroy_renderer;
    }

    ok = SDL_StartTextInput(screen->window);
    if (!ok) {
        LOGE("Could not enable text input: %s", SDL_GetError());
        goto error_destroy_texture;
    }

    screen->icon_tex = NULL;
    screen->is_icon_active = false;
    SDL_Surface *icon = sc_icon_load(SC_ICON_FILENAME_SCRCPY);
    if (icon) {
        if (!SDL_SetWindowIcon(screen->window, icon)) {
            LOGW("Could not set window icon: %s", SDL_GetError());
        }

        if (!params->video) {
            screen->content_size.width = icon->w;
            screen->content_size.height = icon->h;
            ok = sc_screen_set_texture_from_surface(screen, icon);
            if (!ok) {
                LOGE("Could not set icon: %s", SDL_GetError());
            }
        }

        sc_icon_destroy(icon);
    } else {
        // not fatal
        LOGE("Could not load icon");

        if (!params->video) {
            // Make sure the content size is initialized
            screen->content_size.width = 256;
            screen->content_size.height = 256;
        }
    }

    screen->frame = av_frame_alloc();
    if (!screen->frame) {
        LOG_OOM();
        goto error_destroy_texture;
    }

    struct sc_input_manager_params im_params = {
        .controller = params->controller,
        .fp = params->fp,
        .screen = screen,
        .kp = params->kp,
        .mp = params->mp,
        .gp = params->gp,
        .camera = params->camera,
        .mouse_bindings = params->mouse_bindings,
        .legacy_paste = params->legacy_paste,
        .clipboard_autosync = params->clipboard_autosync,
        .shortcut_mods = params->shortcut_mods,
        .pc_nav_keys = params->pc_nav_keys,
    };

    sc_input_manager_init(&screen->im, &im_params);

    // Initialize even if not used for simplicity
    sc_mouse_capture_init(&screen->mc, screen->window, params->shortcut_mods);

#ifdef CONTINUOUS_RESIZING_WORKAROUND
    if (screen->video) {
        ok = SDL_AddEventWatch(event_watcher, screen);
        if (!ok) {
            LOGW("Could not add event watcher for continuous resizing: %s",
                 SDL_GetError());
        }
    }
#endif

    memset(&screen->current_session, 0, sizeof(screen->current_session));

    static const struct sc_frame_sink_ops ops = {
        .open = sc_screen_frame_sink_open,
        .close = sc_screen_frame_sink_close,
        .push = sc_screen_frame_sink_push,
        .push_session = sc_screen_frame_sink_push_session,
    };

    screen->frame_sink.ops = &ops;

#ifndef NDEBUG
    screen->open = false;
#endif

    if (!screen->video) {
        // Show the window immediately
        screen->window_shown = true;
        sc_sdl_show_window(screen->window);

        if (sc_screen_is_relative_mode(screen)) {
            // Capture mouse immediately if video mirroring is disabled
            sc_mouse_capture_set_active(&screen->mc, true);
        }
    }

    return true;

error_destroy_texture:
    sc_texture_destroy(&screen->tex);
error_destroy_renderer:
#ifdef SC_DISPLAY_FORCE_OPENGL_CORE_PROFILE
    if (screen->gl_context) {
        SDL_GL_DestroyContext(screen->gl_context);
    }
#endif
    SDL_DestroyRenderer(screen->renderer);
error_destroy_window:
    SDL_DestroyWindow(screen->window);
error_destroy_fps_counter:
    sc_fps_counter_destroy(&screen->fps_counter);
error_destroy_frame_buffer:
    sc_frame_buffer_destroy(&screen->fb);
error_destroy_mutex:
    sc_mutex_destroy(&screen->mutex);

    return false;
}

static void
sc_screen_set_video_paused(struct sc_screen *screen, bool paused);

static void
sc_screen_show_initial_window(struct sc_screen *screen) {
    int x = screen->req.x != SC_WINDOW_POSITION_UNDEFINED
          ? screen->req.x : (int) SDL_WINDOWPOS_CENTERED;
    int y = screen->req.y != SC_WINDOW_POSITION_UNDEFINED
          ? screen->req.y : (int) SDL_WINDOWPOS_CENTERED;
    struct sc_point position = {
        .x = x,
        .y = y,
    };

    struct sc_size window_size =
        get_initial_optimal_size(screen->content_size, screen->req.width,
                                                       screen->req.height);

    if (screen->flex_display
            && window_size.width == screen->content_size.width
            && window_size.height == screen->content_size.height) {
        // Avoid sending an unnecessary initial "resize display" request to the
        // server if the size has not changed.
        sc_screen_track_resize(screen, window_size);
    }

    assert(is_windowed(screen));
    set_aspect_ratio(screen, screen->content_size);
    sc_screen_set_window_size(screen, window_size);
    sc_sdl_set_window_position(screen->window, position);
    if (screen->custom_titlebar && screen->req.x == SC_WINDOW_POSITION_UNDEFINED
            && screen->req.y == SC_WINDOW_POSITION_UNDEFINED) {
        sc_titlebar_center_window();
    }

    if (screen->req.fullscreen) {
        sc_screen_toggle_fullscreen(screen);
    }

    if (screen->req.start_fps_counter) {
        sc_fps_counter_start(&screen->fps_counter);
    }

    screen->window_shown = true;
    if (screen->start_hidden) {
        // Stay hidden, without capturing, until the window is shown externally
        sc_screen_set_video_paused(screen, true);
    } else {
        sc_sdl_show_window(screen->window);
        sc_screen_wake_and_unlock(screen);
    }
    sc_screen_update_content_rect(screen);
}

void
sc_screen_hide_window(struct sc_screen *screen) {
    sc_sdl_hide_window(screen->window);
    screen->window_shown = false;
}

void
sc_screen_interrupt(struct sc_screen *screen) {
    sc_fps_counter_interrupt(&screen->fps_counter);
}

static void
sc_screen_interrupt_disconnect(struct sc_screen *screen) {
    if (screen->disconnect_started) {
        sc_disconnect_interrupt(&screen->disconnect);
    }
}

void
sc_screen_join(struct sc_screen *screen) {
    sc_fps_counter_join(&screen->fps_counter);
    if (screen->disconnect_started) {
        sc_disconnect_join(&screen->disconnect);
    }
}

void
sc_screen_destroy(struct sc_screen *screen) {
#ifndef NDEBUG
    assert(!screen->open);
#endif
    if (screen->disconnect_started) {
        sc_disconnect_destroy(&screen->disconnect);
    }
    free(screen->clipboard_last_sent);
    free(screen->toggles_file);
    if (screen->custom_titlebar) {
        sc_titlebar_destroy();
    }
    sc_texture_destroy(&screen->tex);
    av_frame_free(&screen->frame);
#ifdef SC_DISPLAY_FORCE_OPENGL_CORE_PROFILE
    SDL_GL_DestroyContext(screen->gl_context);
#endif
    SDL_DestroyRenderer(screen->renderer);
    SDL_DestroyWindow(screen->window);
    sc_fps_counter_destroy(&screen->fps_counter);
    sc_frame_buffer_destroy(&screen->fb);
    sc_mutex_destroy(&screen->mutex);

    SDL_Event event;
    bool has_event =
        sc_dequeue_event(SC_EVENT_DISCONNECTED_ICON_LOADED, &event);
    if (has_event) {
        assert(event.type == SC_EVENT_DISCONNECTED_ICON_LOADED);
        // The event was posted, but not handled, the icon must be freed
        SDL_Surface *dangling_icon = event.user.data1;
        sc_icon_destroy(dangling_icon);
    }

    has_event = sc_dequeue_event(SC_EVENT_OPEN_WINDOW, &event);
    if (has_event) {
        assert(event.type == SC_EVENT_OPEN_WINDOW);
        // The event was posted, but not handled, the size must be freed
        struct sc_size * size = event.user.data1;
        free(size);
    }
}

static void
resize_for_content(struct sc_screen *screen, struct sc_size old_content_size,
                   struct sc_size new_content_size) {
    assert(screen->video);

    struct sc_size target_size = new_content_size;
    if (!screen->flex_display) {
        struct sc_size window_size = sc_screen_get_window_size(screen);
        // Scale proportionally
        target_size.width = (uint32_t) window_size.width * target_size.width
                          / old_content_size.width;
        target_size.height = (uint32_t) window_size.height * target_size.height
                           / old_content_size.height;
    }
    target_size = get_optimal_size(target_size, new_content_size, true);
    assert(is_windowed(screen));
    set_aspect_ratio(screen, new_content_size);
    sc_screen_set_window_size(screen, target_size);
}

static void
set_content_size(struct sc_screen *screen, struct sc_size new_content_size,
                 bool resize) {
    assert(screen->video);

    if (resize) {
        if (is_windowed(screen)) {
            resize_for_content(screen, screen->content_size, new_content_size);
        } else if (screen->flex_display) {
            // Force a display resize, the client cannot resize in fullscreen
            struct sc_size size = sc_screen_get_window_size(screen);
            sc_screen_request_resize_display(screen, size.width, size.height);
        } else if (!screen->resize_pending) {
            // Store the windowed size to be able to compute the optimal size
            // once fullscreen/maximized/minimized are disabled
            screen->windowed_content_size = screen->content_size;
            screen->resize_pending = true;
        }
    }

    screen->content_size = new_content_size;
}

static void
apply_pending_resize(struct sc_screen *screen) {
    assert(screen->video);

    assert(is_windowed(screen));
    if (screen->resize_pending) {
        resize_for_content(screen, screen->windowed_content_size,
                                   screen->content_size);
        screen->resize_pending = false;
    }
}

void
sc_screen_set_orientation(struct sc_screen *screen,
                          enum sc_orientation orientation) {
    assert(screen->video);

    if (orientation == screen->orientation) {
        return;
    }

    struct sc_size new_content_size =
        get_oriented_size(screen->frame_size, orientation);

    set_content_size(screen, new_content_size, true);

    screen->orientation = orientation;
    LOGI("Display orientation set to %s", sc_orientation_get_name(orientation));

    sc_screen_render(screen, true);
}

static bool
sc_screen_apply_frame(struct sc_screen *screen, bool can_resize) {
    assert(screen->video);
    assert(screen->window_shown);

    sc_fps_counter_add_rendered_frame(&screen->fps_counter);

    AVFrame *frame = screen->frame;
    struct sc_size new_frame_size = {frame->width, frame->height};

    if (!new_frame_size.width || !new_frame_size.height) {
        LOGE("Invalid frame size: %" PRIu32 "x%" PRIu32,
             new_frame_size.width, new_frame_size.height);
        return false;
    }

    if (screen->frame_size.width != new_frame_size.width
            || screen->frame_size.height != new_frame_size.height) {

        // frame dimension changed
        screen->frame_size = new_frame_size;

        struct sc_size new_content_size =
            get_oriented_size(new_frame_size, screen->orientation);

        if (screen->flex_display) {
            sc_screen_track_resize(screen, new_content_size);
        }

        set_content_size(screen, new_content_size, can_resize);
        sc_screen_update_content_rect(screen);
    }

    bool ok = sc_texture_update(&screen->tex, frame);
    if (!ok) {
        return false;
    }

    sc_screen_render(screen, false);
    return true;
}

static bool
sc_screen_update_frame(struct sc_screen *screen) {
    assert(screen->video);

    if (screen->paused) {
        if (!screen->resume_frame) {
            screen->resume_frame = av_frame_alloc();
            if (!screen->resume_frame) {
                LOG_OOM();
                return false;
            }
        } else {
            av_frame_unref(screen->resume_frame);
        }
        sc_mutex_lock(&screen->mutex);
        sc_frame_buffer_consume(&screen->fb, screen->resume_frame);
        sc_mutex_unlock(&screen->mutex);
        return true;
    }

    av_frame_unref(screen->frame);
    sc_mutex_lock(&screen->mutex);
    sc_frame_buffer_consume(&screen->fb, screen->frame);
    // read with lock held
    bool can_resize = !screen->prevent_auto_resize;
    sc_mutex_unlock(&screen->mutex);
    return sc_screen_apply_frame(screen, can_resize);
}

void
sc_screen_set_paused(struct sc_screen *screen, bool paused) {
    assert(screen->video);

    if (!paused && !screen->paused) {
        // nothing to do
        return;
    }

    if (screen->paused && screen->resume_frame) {
        // If display screen was paused, refresh the frame immediately, even if
        // the new state is also paused.
        av_frame_free(&screen->frame);
        screen->frame = screen->resume_frame;
        screen->resume_frame = NULL;
        bool ok = sc_screen_apply_frame(screen, true);
        if (!ok) {
            LOGE("Resume frame update failed");
        }
    }

    if (!paused) {
        LOGI("Display screen unpaused");
    } else if (!screen->paused) {
        LOGI("Display screen paused");
    } else {
        LOGI("Display screen re-paused");
    }

    screen->paused = paused;
}

void
sc_screen_toggle_fullscreen(struct sc_screen *screen) {
    assert(screen->video);

    bool req_fullscreen =
        !(SDL_GetWindowFlags(screen->window) & SDL_WINDOW_FULLSCREEN);

    bool ok = SDL_SetWindowFullscreen(screen->window, req_fullscreen);
    if (!ok) {
        LOGW("Could not switch fullscreen mode: %s", SDL_GetError());
        return;
    }

    LOGD("Requested %s mode", req_fullscreen ? "fullscreen" : "windowed");
}

void
sc_screen_resize_to_fit(struct sc_screen *screen) {
    assert(screen->video);

    if (!is_windowed(screen)) {
        return;
    }

    if (screen->render_fit == SC_RENDER_FIT_STRETCHED) {
        // nothing to do
        return;
    }

    struct sc_size window_size = sc_screen_get_window_size(screen);

    if (screen->render_fit == SC_RENDER_FIT_UNSCALED) {
        struct sc_size content_size = screen->content_size;
        set_aspect_ratio(screen, content_size);
        sc_screen_set_window_size(screen, content_size);

        int32_t x_offset = 0;
        if (content_size.width < window_size.width) {
            x_offset = (window_size.width - content_size.width) / 2;
        }
        int32_t y_offset = 0;
        if (content_size.height < window_size.height) {
            y_offset = (window_size.height - content_size.height) / 2;
        }
        assert(x_offset >= 0 && y_offset >= 0);
        if (x_offset || y_offset) {
            struct sc_point pos = sc_screen_get_window_position(screen);
            pos.x += x_offset;
            pos.y += y_offset;
            sc_sdl_set_window_position(screen->window, pos);
        }

        LOGD("Resized to content size: %ux%u", content_size.width,
                                               content_size.height);
        return;
    }

    assert(screen->render_fit == SC_RENDER_FIT_LETTERBOX);

    struct sc_point point = sc_screen_get_window_position(screen);

    struct sc_size optimal_size =
        get_optimal_size(window_size, screen->content_size, false);

    // Center the window related to the device screen
    assert(optimal_size.width <= window_size.width);
    assert(optimal_size.height <= window_size.height);

    struct sc_point new_position = {
        .x = point.x + (window_size.width - optimal_size.width) / 2,
        .y = point.y + (window_size.height - optimal_size.height) / 2,
    };

    set_aspect_ratio(screen, screen->content_size);
    sc_screen_set_window_size(screen, optimal_size);
    sc_sdl_set_window_position(screen->window, new_position);
    LOGD("Resized to optimal size: %ux%u", optimal_size.width,
                                           optimal_size.height);
}

void
sc_screen_resize_to_pixel_perfect(struct sc_screen *screen) {
    assert(screen->video);

    if (!is_windowed(screen)) {
        return;
    }

    struct sc_size content_size = screen->content_size;
    set_aspect_ratio(screen, content_size);
    sc_screen_set_window_size(screen, content_size);
    LOGD("Resized to pixel-perfect: %ux%u", content_size.width,
                                            content_size.height);
}

static void
sc_disconnect_on_icon_loaded(struct sc_disconnect *d, SDL_Surface *icon,
                             void *userdata) {
    (void) d;
    (void) userdata;

    bool ok = sc_push_event_with_data(SC_EVENT_DISCONNECTED_ICON_LOADED, icon);
    if (!ok) {
        sc_icon_destroy(icon);
    }
}

static void
sc_disconnect_on_timeout(struct sc_disconnect *d, void *userdata) {
    (void) d;
    (void) userdata;

    bool ok = sc_push_event(SC_EVENT_DISCONNECTED_TIMEOUT);
    (void) ok; // ignore failure
}

#ifdef _WIN32
// SDL reports clipboard changes on Windows only when its window has the focus
// (it checks on activation), so a hidden or unfocused window would miss them:
// watch the Windows clipboard sequence number instead.

static Uint32 SDLCALL
sc_screen_clipboard_poll_cb(void *userdata, SDL_TimerID timer_id,
                            Uint32 interval) {
    (void) userdata;
    (void) timer_id;
    DWORD seq = GetClipboardSequenceNumber();
    if (seq != sc_clipboard_seq) {
        sc_clipboard_seq = seq;
        // Ignore the changes made by scrcpy itself (device clipboard copied to
        // the computer)
        DWORD pid = 0;
        HWND owner = GetClipboardOwner();
        if (owner) {
            GetWindowThreadProcessId(owner, &pid);
        }
        if (pid != GetCurrentProcessId() && !sc_clipboard_is_excluded()) {
            sc_push_event(SC_EVENT_CLIPBOARD_CHANGED);
        }
    }
    return interval; // repeat
}
#endif

static Uint32 SDLCALL
sc_screen_keyboard_lang_timer_cb(void *userdata, SDL_TimerID timer_id,
                                 Uint32 interval) {
    (void) userdata;
    (void) timer_id;
    (void) interval;
    sc_push_event(SC_EVENT_KEYBOARD_LANGUAGE);
    return 0; // do not repeat
}

// Check the computer keyboard layout a moment later: the device may also switch
// its language on the same shortcut (Left Alt+Shift); the absolute selection
// sent afterwards wins.
static void
sc_screen_schedule_keyboard_language(struct sc_screen *screen, bool force) {
    if (!screen->keyboard_lang_count || !screen->controller) {
        return;
    }
    if (force) {
        screen->keyboard_lang_sent = -1;
    }
    if (screen->keyboard_lang_timer) {
        SDL_RemoveTimer(screen->keyboard_lang_timer);
    }
    screen->keyboard_lang_timer =
        SDL_AddTimer(400, sc_screen_keyboard_lang_timer_cb, NULL);
}

static void
sc_screen_send_keyboard_language(struct sc_screen *screen) {
    screen->keyboard_lang_timer = 0;
#ifdef _WIN32
    if (screen->disconnected || screen->video_paused) {
        return;
    }
    uint16_t langid = LOWORD((uintptr_t) GetKeyboardLayout(0));
    for (unsigned i = 0; i < screen->keyboard_lang_count; ++i) {
        if (screen->keyboard_lang_ids[i] != langid) {
            continue;
        }
        int32_t hash = screen->keyboard_lang_hashes[i];
        if (hash == screen->keyboard_lang_sent) {
            return;
        }
        struct sc_control_msg msg;
        msg.type = SC_CONTROL_MSG_TYPE_SET_IME_SUBTYPE;
        msg.set_ime_subtype.hash = hash;
        if (sc_controller_push_msg(screen->controller, &msg)) {
            screen->keyboard_lang_sent = hash;
            LOGI("Keyboard language %04x -> input method subtype %" PRIi32,
                 langid, hash);
        }
        return;
    }
#endif
}

static Uint32 SDLCALL
sc_screen_clipboard_timer_cb(void *userdata, SDL_TimerID timer_id,
                             Uint32 interval) {
    (void) userdata;
    (void) timer_id;
    (void) interval;
    sc_push_event(SC_EVENT_CLIPBOARD_DEBOUNCED);
    return 0; // do not repeat
}

// Send the computer clipboard text to the device (debounced, text only, within
// the control message size, never the same text twice)
static void
sc_screen_send_clipboard(struct sc_screen *screen) {
    screen->clipboard_timer = 0;
    if (!screen->controller || screen->disconnected
            || !SDL_HasClipboardText()) {
        return;
    }
#ifdef _WIN32
    // The clipboard may have changed again during the debounce delay
    if (sc_clipboard_is_excluded()) {
        return;
    }
#endif
    char *text = SDL_GetClipboardText();
    if (!text) {
        return;
    }
    size_t len = strlen(text);
    if (!len || len > SC_CONTROL_MSG_CLIPBOARD_TEXT_MAX_LENGTH
            || (screen->clipboard_last_sent
                && !strcmp(screen->clipboard_last_sent, text))) {
        SDL_free(text);
        return;
    }

    char *dup = strdup(text);
    char *last = strdup(text);
    SDL_free(text);
    if (!dup || !last) {
        free(dup);
        free(last);
        LOG_OOM();
        return;
    }

    struct sc_control_msg msg;
    if (screen->clipboard_to_device == SC_CLIPBOARD_TO_DEVICE_UNLOCKED) {
        msg.type = SC_CONTROL_MSG_TYPE_SET_CLIPBOARD_WHEN_UNLOCKED;
        msg.set_clipboard_when_unlocked.text = dup;
    } else {
        msg.type = SC_CONTROL_MSG_TYPE_SET_CLIPBOARD;
        msg.set_clipboard.sequence = SC_SEQUENCE_INVALID;
        msg.set_clipboard.text = dup;
        msg.set_clipboard.paste = false;
    }
    if (!sc_controller_push_msg(screen->controller, &msg)) {
        free(dup);
        free(last);
        LOGW("Could not send the clipboard to the device");
        return;
    }
    free(screen->clipboard_last_sent);
    screen->clipboard_last_sent = last;
}

static void
sc_screen_read_unlock_pin(struct sc_screen *screen, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
        LOGW("Could not open the unlock PIN file: %s", path);
        return;
    }
    char buf[32];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    size_t len = 0;
    while (len < n && buf[len] >= '0' && buf[len] <= '9') {
        ++len;
    }
    // Only trailing whitespace may follow the digits
    for (size_t i = len; i < n; ++i) {
        if (buf[i] != '\r' && buf[i] != '\n' && buf[i] != ' '
                && buf[i] != '\t') {
            len = 0;
            break;
        }
    }
    if (len < 4 || len >= sizeof(screen->unlock_pin)) {
        LOGW("Invalid unlock PIN file (expected 4 to 16 digits): %s", path);
        return;
    }
    memcpy(screen->unlock_pin, buf, len);
    screen->unlock_pin[len] = '\0';
}

static void
sc_screen_wake_and_unlock(struct sc_screen *screen) {
    if (!screen->wake_on_show || !screen->controller || screen->disconnected) {
        return;
    }

    struct sc_control_msg msg;
    msg.type = SC_CONTROL_MSG_TYPE_WAKE_AND_UNLOCK;
    msg.wake_and_unlock.pin = strdup(screen->unlock_pin);
    if (!msg.wake_and_unlock.pin) {
        LOG_OOM();
        return;
    }

    if (!sc_controller_push_msg(screen->controller, &msg)) {
        free(msg.wake_and_unlock.pin);
        LOGW("Could not request 'wake and unlock'");
    }
}

static void
sc_screen_update_audio_paused(struct sc_screen *screen) {
    if (!screen->audio || !screen->controller || screen->disconnected) {
        return;
    }

    bool paused = screen->audio_user_paused || screen->video_paused;
    if (paused == screen->audio_sent_paused) {
        return;
    }

    struct sc_control_msg msg;
    msg.type = SC_CONTROL_MSG_TYPE_SET_AUDIO_PAUSED;
    msg.set_audio_paused.paused = paused;

    if (!sc_controller_push_msg(screen->controller, &msg)) {
        LOGW("Could not request 'set audio paused'");
        return;
    }
    screen->audio_sent_paused = paused;
}

void
sc_screen_toggle_audio(struct sc_screen *screen) {
    if (!screen->audio || !screen->controller) {
        return;
    }
    screen->audio_user_paused = !screen->audio_user_paused;
    LOGI("Audio forwarding %s", screen->audio_user_paused ? "off" : "on");
    sc_screen_show_toast(screen, screen->audio_user_paused ? "Audio: OFF"
                                                           : "Audio: ON");
    sc_screen_update_audio_paused(screen);
    sc_screen_update_toggles(screen);
    sc_screen_save_toggles(screen);
}

static void
sc_screen_send_show_options(struct sc_screen *screen) {
    if (!screen->controller) {
        return;
    }
    struct sc_control_msg msg;
    msg.type = SC_CONTROL_MSG_TYPE_SET_SHOW_OPTIONS;
    msg.set_show_options.flags =
        (screen->screen_off_while_shown ? SC_SHOW_OPTION_SCREEN_OFF : 0)
      | (screen->lock_on_hide ? SC_SHOW_OPTION_LOCK_ON_HIDE : 0);
    if (!sc_controller_push_msg(screen->controller, &msg)) {
        LOGW("Could not request 'set show options'");
    }
}

static void
sc_screen_update_toggles(struct sc_screen *screen) {
    if (!screen->custom_titlebar) {
        return;
    }
    sc_titlebar_set_toggle(SC_TITLEBAR_TOGGLE_AUDIO,
                           screen->audio && !screen->audio_user_paused);
    sc_titlebar_set_toggle(SC_TITLEBAR_TOGGLE_SCREEN_OFF,
                           screen->screen_off_while_shown);
    sc_titlebar_set_toggle(SC_TITLEBAR_TOGGLE_LOCK_ON_HIDE,
                           screen->lock_on_hide);
    sc_titlebar_set_toggle(SC_TITLEBAR_TOGGLE_PORTRAIT,
            screen->orientation_lock == SC_DEVICE_ORIENTATION_LOCK_PORTRAIT);
    sc_titlebar_set_toggle(SC_TITLEBAR_TOGGLE_LANDSCAPE,
            screen->orientation_lock == SC_DEVICE_ORIENTATION_LOCK_LANDSCAPE);
}

static void
sc_screen_set_orientation_lock(struct sc_screen *screen, uint8_t lock) {
    if (!screen->controller || screen->camera || screen->video_paused) {
        return;
    }
    struct sc_control_msg msg;
    msg.type = SC_CONTROL_MSG_TYPE_SET_ORIENTATION_LOCK;
    msg.set_orientation_lock.lock = lock;
    if (!sc_controller_push_msg(screen->controller, &msg)) {
        LOGW("Could not request 'set orientation lock'");
        return;
    }
    screen->orientation_lock = lock;
    sc_screen_update_toggles(screen);
}

void
sc_screen_toggle_orientation_lock(struct sc_screen *screen) {
    uint8_t lock;
    if (screen->orientation_lock == SC_DEVICE_ORIENTATION_LOCK_PORTRAIT) {
        lock = SC_DEVICE_ORIENTATION_LOCK_LANDSCAPE;
    } else if (screen->orientation_lock == SC_DEVICE_ORIENTATION_LOCK_LANDSCAPE) {
        lock = SC_DEVICE_ORIENTATION_LOCK_PORTRAIT;
    } else {
        // The other orientation than the current one
        bool landscape = screen->frame_size.width > screen->frame_size.height;
        lock = landscape ? SC_DEVICE_ORIENTATION_LOCK_PORTRAIT
                         : SC_DEVICE_ORIENTATION_LOCK_LANDSCAPE;
    }
    sc_screen_set_orientation_lock(screen, lock);
}

// Toggles file: "audio=0|1", "screen_off=0|1", "lock_on_hide=0|1" lines
static void
sc_screen_load_toggles(struct sc_screen *screen) {
    FILE *f = fopen(screen->toggles_file, "r");
    if (!f) {
        return; // not saved yet: the options apply
    }
    char line[64];
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        bool on = eq[1] == '1';
        if (!strcmp(line, "audio")) {
            screen->audio_user_paused = !on;
        } else if (!strcmp(line, "screen_off")) {
            screen->screen_off_while_shown = on;
        } else if (!strcmp(line, "lock_on_hide")) {
            screen->lock_on_hide = on;
        }
    }
    fclose(f);
}

static void
sc_screen_save_toggles(struct sc_screen *screen) {
    if (!screen->toggles_file) {
        return;
    }
    FILE *f = fopen(screen->toggles_file, "w");
    if (!f) {
        LOGW("Could not write %s", screen->toggles_file);
        return;
    }
    fprintf(f, "audio=%d\nscreen_off=%d\nlock_on_hide=%d\n",
            !screen->audio_user_paused, screen->screen_off_while_shown,
            screen->lock_on_hide);
    fclose(f);
}

static void
sc_screen_titlebar_action(struct sc_screen *screen, int action) {
    if (action >= SC_TITLEBAR_ACTION_VOLUME) {
        if (screen->controller) {
            struct sc_control_msg msg;
            msg.type = SC_CONTROL_MSG_TYPE_SET_VOLUME;
            msg.set_volume.volume = action - SC_TITLEBAR_ACTION_VOLUME;
            if (!sc_controller_push_msg(screen->controller, &msg)) {
                LOGW("Could not request 'set volume'");
            }
        }
        return;
    }
    switch (action) {
        case SC_TITLEBAR_TOGGLE_AUDIO:
            sc_screen_toggle_audio(screen);
            return;
        case SC_TITLEBAR_TOGGLE_SCREEN_OFF:
            screen->screen_off_while_shown = !screen->screen_off_while_shown;
            sc_screen_show_toast(screen, screen->screen_off_while_shown
                                         ? "Phone screen: dark"
                                         : "Phone screen: on");
            break;
        case SC_TITLEBAR_TOGGLE_PORTRAIT:
        case SC_TITLEBAR_TOGGLE_LANDSCAPE: {
            uint8_t lock = action == SC_TITLEBAR_TOGGLE_PORTRAIT
                         ? SC_DEVICE_ORIENTATION_LOCK_PORTRAIT
                         : SC_DEVICE_ORIENTATION_LOCK_LANDSCAPE;
            // Clicking the selected one unlocks
            sc_screen_set_orientation_lock(screen,
                    screen->orientation_lock == lock
                        ? SC_DEVICE_ORIENTATION_LOCK_NONE : lock);
            return;
        }
        case SC_TITLEBAR_TOGGLE_LOCK_ON_HIDE:
            screen->lock_on_hide = !screen->lock_on_hide;
            sc_screen_show_toast(screen, screen->lock_on_hide
                                         ? "Lock on hide: ON"
                                         : "Lock on hide: OFF");
            break;
        default:
            return;
    }
    sc_screen_send_show_options(screen);
    sc_screen_update_toggles(screen);
    sc_screen_save_toggles(screen);
}

static void
sc_screen_set_video_paused(struct sc_screen *screen, bool paused) {
    if (!screen->video || !screen->controller || screen->disconnected
            || screen->video_paused == paused) {
        return;
    }

    screen->video_paused = paused;

    if (paused && screen->orientation_lock != SC_DEVICE_ORIENTATION_LOCK_NONE) {
        // The device restores its orientation setting when the video is paused
        screen->orientation_lock = SC_DEVICE_ORIENTATION_LOCK_NONE;
        sc_screen_update_toggles(screen);
    }

    if (!paused) {
        // Before resuming: the server attaches the device keyboard (UHID) only
        // after the unlock, so that it does not delay the PIN pad
        sc_screen_wake_and_unlock(screen);
    }

    struct sc_control_msg msg;
    msg.type = SC_CONTROL_MSG_TYPE_SET_VIDEO_PAUSED;
    msg.set_video_paused.paused = paused;

    if (!sc_controller_push_msg(screen->controller, &msg)) {
        LOGW("Could not request 'set video paused'");
    }

    sc_screen_update_audio_paused(screen);

    if (!paused) {
        // The device keyboard (UHID) is recreated on resume
        sc_screen_schedule_keyboard_language(screen, true);
    }
}

void
sc_screen_handle_event(struct sc_screen *screen, const SDL_Event *event) {
    switch (event->type) {
        case SC_EVENT_OPEN_WINDOW: {
            struct sc_size *size = event->user.data1;
            assert(size);

            screen->frame_size = *size;
            free(size);
            screen->content_size = get_oriented_size(screen->frame_size,
                                                     screen->orientation);
            sc_screen_show_initial_window(screen);

            if (sc_screen_is_relative_mode(screen)) {
                // Capture mouse on start
                sc_mouse_capture_set_active(&screen->mc, true);
            }

            sc_screen_render(screen, false);
            return;
        }
        case SC_EVENT_NEW_FRAME: {
            bool ok = sc_screen_update_frame(screen);
            if (!ok) {
                LOGE("Frame update failed\n");
            }
            return;
        }
        case SDL_EVENT_WINDOW_EXPOSED:
            sc_screen_render(screen, true);
            return;
        case SDL_EVENT_CLIPBOARD_UPDATE:
#ifdef _WIN32
            // Handled by sc_screen_clipboard_poll_cb()
            return;
#endif
            // owner: the clipboard was set by scrcpy itself (device clipboard
            // copied to the computer), nothing to send back
            if (event->clipboard.owner) {
                return;
            }
            // fall through
        case SC_EVENT_CLIPBOARD_CHANGED:
            if (screen->clipboard_to_device != SC_CLIPBOARD_TO_DEVICE_OFF) {
                if (screen->clipboard_timer) {
                    SDL_RemoveTimer(screen->clipboard_timer);
                }
                screen->clipboard_timer =
                    SDL_AddTimer(500, sc_screen_clipboard_timer_cb, NULL);
            }
            return;
        case SC_EVENT_CLIPBOARD_DEBOUNCED:
            sc_screen_send_clipboard(screen);
            return;
        case SC_EVENT_TOAST_EXPIRED:
            screen->toast_timer = 0;
            if (screen->window_shown && !screen->disconnected) {
                sc_screen_render(screen, false);
            }
            return;
// If defined, then the actions are already performed by the event watcher
#ifndef CONTINUOUS_RESIZING_WORKAROUND
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            sc_screen_on_resize(screen, &event->window);
            return;
#endif
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            // The device may have locked itself while the window stayed shown
            if (!screen->video_paused) {
                sc_screen_wake_and_unlock(screen);
            }
            sc_screen_schedule_keyboard_language(screen, true);
            break; // not consumed (the input manager also handles focus)
        case SDL_EVENT_KEYMAP_CHANGED:
            sc_screen_schedule_keyboard_language(screen, false);
            break;
        case SC_EVENT_KEYBOARD_LANGUAGE:
            sc_screen_send_keyboard_language(screen);
            return;
        case SC_EVENT_TITLEBAR_REDRAW:
            if (screen->window_shown) {
                sc_screen_render(screen, false);
            }
            return;
        case SC_EVENT_TITLEBAR_ACTION:
            sc_screen_titlebar_action(screen, event->user.code);
            return;
        case SC_EVENT_DEVICE_VOLUME:
            if (screen->custom_titlebar) {
                uintptr_t packed = (uintptr_t) event->user.data1;
                sc_titlebar_set_volume(packed & 0xFF, (packed >> 8) & 0xFF);
            }
            return;
        case SDL_EVENT_WINDOW_HIDDEN:
        case SDL_EVENT_WINDOW_MINIMIZED:
            sc_screen_set_video_paused(screen, true);
            return;
        case SDL_EVENT_WINDOW_SHOWN:
            sc_screen_set_video_paused(screen, false);
            return;
        case SDL_EVENT_WINDOW_RESTORED:
            sc_screen_set_video_paused(screen, false);
            if (screen->video && is_windowed(screen)) {
                apply_pending_resize(screen);
                sc_screen_render(screen, true);
            }
            return;
        case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
            LOGD("Switched to fullscreen mode");
            assert(screen->video);
            if (screen->custom_titlebar) {
                sc_titlebar_on_fullscreen(true);
            }
            return;
        case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
            LOGD("Switched to windowed mode");
            assert(screen->video);
            if (screen->custom_titlebar) {
                sc_titlebar_on_fullscreen(false);
            }
            if (is_windowed(screen)) {
                apply_pending_resize(screen);
                sc_screen_render(screen, true);
            }
            return;
        case SC_EVENT_DEVICE_DISCONNECTED:
            assert(!screen->disconnected);
            screen->disconnected = true;
            if (!screen->window_shown) {
                // No window open
                return;
            }

            sc_input_manager_handle_event(&screen->im, event);

            sc_texture_reset(&screen->tex);
            sc_screen_render(screen, true);

            sc_tick deadline = sc_tick_now() + SC_TICK_FROM_SEC(2);
            static const struct sc_disconnect_callbacks cbs = {
                .on_icon_loaded = sc_disconnect_on_icon_loaded,
                .on_timeout = sc_disconnect_on_timeout,
            };
            bool ok =
                sc_disconnect_start(&screen->disconnect, deadline, &cbs, NULL);
            if (ok) {
                screen->disconnect_started = true;
            }

            return;
    }

    if (sc_screen_is_relative_mode(screen)
            && sc_mouse_capture_handle_event(&screen->mc, event)) {
        // The mouse capture handler consumed the event
        return;
    }

    sc_input_manager_handle_event(&screen->im, event);
}

void
sc_screen_handle_disconnection(struct sc_screen *screen) {
    if (!screen->window_shown) {
        // No window open, quit immediately
        return;
    }

    if (!screen->disconnect_started) {
        // If sc_disconnect_start() failed, quit immediately
        return;
    }

    SDL_Event event;
    while (SDL_WaitEvent(&event)) {
        switch (event.type) {
            case SDL_EVENT_WINDOW_EXPOSED:
                sc_screen_render(screen, true);
                break;
            case SC_EVENT_DISCONNECTED_ICON_LOADED: {
                SDL_Surface *icon_disconnected = event.user.data1;
                assert(icon_disconnected);

                bool ok = sc_screen_set_texture_from_surface(screen,
                                                             icon_disconnected);
                if (ok) {
                    screen->content_size.width = icon_disconnected->w;
                    screen->content_size.height = icon_disconnected->h;
                    sc_screen_render(screen, true);
                } else {
                    // not fatal
                    LOGE("Could not set disconnected icon");
                }

                sc_icon_destroy(icon_disconnected);
                break;
            }
            case SC_EVENT_DISCONNECTED_TIMEOUT:
                LOGD("Closing after device disconnection");
                return;
            case SDL_EVENT_QUIT:
                LOGD("User requested to quit");
                sc_screen_interrupt_disconnect(screen);
                return;
            default:
                sc_input_manager_handle_event(&screen->im, &event);
        }
    }
}

struct sc_point
sc_screen_convert_window_to_frame_coords(struct sc_screen *screen,
                                         int32_t x, int32_t y) {
    assert(screen->video);

    enum sc_orientation orientation = screen->orientation;

    int32_t w = screen->content_size.width;
    int32_t h = screen->content_size.height;

    // screen->rect must be initialized to avoid a division by zero
    assert(screen->rect.w && screen->rect.h);

    x = (int64_t) (x - screen->rect.x) * w / screen->rect.w;
    y = (int64_t) (y - screen->rect.y) * h / screen->rect.h;

    struct sc_point result;
    switch (orientation) {
        case SC_ORIENTATION_0:
            result.x = x;
            result.y = y;
            break;
        case SC_ORIENTATION_90:
            result.x = y;
            result.y = w - x;
            break;
        case SC_ORIENTATION_180:
            result.x = w - x;
            result.y = h - y;
            break;
        case SC_ORIENTATION_270:
            result.x = h - y;
            result.y = x;
            break;
        case SC_ORIENTATION_FLIP_0:
            result.x = w - x;
            result.y = y;
            break;
        case SC_ORIENTATION_FLIP_90:
            result.x = h - y;
            result.y = w - x;
            break;
        case SC_ORIENTATION_FLIP_180:
            result.x = x;
            result.y = h - y;
            break;
        default:
            assert(orientation == SC_ORIENTATION_FLIP_270);
            result.x = y;
            result.y = x;
            break;
    }

    return result;
}
