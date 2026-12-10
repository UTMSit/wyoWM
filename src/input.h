#ifndef INPUT_H
#define INPUT_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>

struct Server;
struct View;
struct wlr_buffer;
struct wlr_seat;

/* Cursor theme types, ported in-tree from wlroots. */
typedef struct WyoXCursorImage {
    uint32_t width;
    uint32_t height;
    uint32_t hotspot_x;
    uint32_t hotspot_y;
    uint32_t delay;
    uint8_t *buffer;
} WyoXCursorImage;

typedef struct WyoXCursor {
    unsigned int image_count;
    WyoXCursorImage **images;
    char *name;
    uint32_t total_delay;
} WyoXCursor;

typedef struct WyoXCursorTheme {
    unsigned int cursor_count;
    WyoXCursor **cursors;
    char *name;
    int size;
} WyoXCursorTheme;

typedef struct WyoXCursorManagerTheme {
    float scale;
    WyoXCursorTheme *theme;
    struct wl_list link;
} WyoXCursorManagerTheme;

typedef struct WyoXCursorManager {
    char *name;
    uint32_t size;
    struct wl_list scaled_themes;
} WyoXCursorManager;

typedef struct WyoRelativePointerManager {
    struct wl_global *global;
    struct wl_list relative_pointers;
    struct {
        struct wl_signal destroy;
        struct wl_signal new_relative_pointer;
    } events;
    void *data;
    struct wl_listener display_destroy_listener;
} WyoRelativePointerManager;

typedef struct WyoRelativePointer {
    struct wl_resource *resource;
    struct wl_resource *pointer_resource;
    struct wlr_seat *seat;
    struct wl_list link;
    struct {
        struct wl_signal destroy;
    } events;
    void *data;
    struct wl_listener seat_destroy;
    struct wl_listener pointer_destroy;
} WyoRelativePointer;

typedef struct Keyboard {
    struct Server *server;
    struct wlr_input_device *device;
    struct wlr_keyboard *wlr_keyboard;

    struct wl_listener key;
    struct wl_listener modifiers;
    struct wl_listener destroy;

    struct wl_list link;
} Keyboard;

void input_init(struct Server *server);
void input_destroy(struct Server *server);
void input_spawn_command(const char *command);
void input_reload_keymaps(struct Server *server);
void input_reload_cursor(struct Server *server);
void input_mark_cursor_output(struct Server *server);
void input_refocus_pointer(struct Server *server);
WyoXCursorManager *wyo_xcursor_manager_create(const char *name, uint32_t size);
void wyo_xcursor_manager_destroy(WyoXCursorManager *manager);
bool wyo_xcursor_manager_load(WyoXCursorManager *manager, float scale);
WyoXCursor *wyo_xcursor_manager_get_xcursor(WyoXCursorManager *manager, const char *name, float scale);
struct wlr_buffer *input_cursor_image_to_buffer(struct Server *server, WyoXCursorImage *image);
void input_set_cursor(struct Server *server, const char *name);
WyoRelativePointerManager *wyo_relative_pointer_manager_create(struct wl_display *display);
void wyo_relative_pointer_send_motion(WyoRelativePointerManager *manager,
    struct wlr_seat *seat, uint64_t time_usec, double dx, double dy,
    double dx_unaccel, double dy_unaccel);
#ifdef WYO_WS_DEBUG
void input_debug_click(struct Server *server, double x, double y, int button);
#endif
#endif
