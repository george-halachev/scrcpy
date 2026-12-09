#ifndef SC_TITLEBAR_H
#define SC_TITLEBAR_H

#include "common.h"

#include <stdbool.h>
#include <SDL3/SDL_render.h>
#include <SDL3/SDL_video.h>

// Our own title bar (--custom-titlebar), Windows only.
//
// The window keeps its native frame (resize borders, shadow, rounded corners,
// snapping, maximize animations), only the caption is removed: the client
// area extends to the top of the window and the bar is drawn there by the
// renderer. SDL still sizes the window as if it had a caption, so the client
// area it requests is exactly the content area below the bar.

enum sc_titlebar_toggle {
    SC_TITLEBAR_TOGGLE_AUDIO,
    SC_TITLEBAR_TOGGLE_SCREEN_OFF,
    SC_TITLEBAR_TOGGLE_LOCK_ON_HIDE,
    SC_TITLEBAR_TOGGLE_COUNT,
};

// Install the title bar on the window (false if not supported)
bool
sc_titlebar_init(SDL_Window *window);

// Uninstall, and release the textures (before the renderer is destroyed)
void
sc_titlebar_destroy(void);

// Height of the bar at the top of the client area, in window coordinates (0
// if none, for example in fullscreen)
int
sc_titlebar_get_height(void);

// To add to the position reported by SDL (the top of the client area, which
// includes the bar) to get the position SDL expects to set the same position
int
sc_titlebar_get_position_offset(void);

void
sc_titlebar_set_toggle(enum sc_titlebar_toggle toggle, bool on);

// Draw the bar (from the render function, on the main thread)
void
sc_titlebar_render(SDL_Renderer *renderer);

// Center the window in the work area of its monitor (SDL centers the client
// area it knows, which does not include the bar)
void
sc_titlebar_center_window(void);

// Call on SDL_EVENT_WINDOW_ENTER_FULLSCREEN / LEAVE_FULLSCREEN
void
sc_titlebar_on_fullscreen(bool entered);

#endif
