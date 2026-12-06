#ifndef WYO_LISTENER_H
#define WYO_LISTENER_H

#include <stddef.h>
#include <wayland-server-core.h>

/*
 * Safely detach a listener from the signal it is connected to (if any).
 *
 * wl_list_empty() only checks whether the list points at itself, so it is
 * not enough for a listener that was never initialized: a zeroed listener has
 * link.next == NULL and wl_list_remove() would dereference NULL. Check both
 * links as well and leave already-detached listeners alone.
 */
static inline void listener_remove(struct wl_listener *listener) {
    if (!listener) {
        return;
    }

    struct wl_list *link = &listener->link;
    if (link->next && link->prev && link->next != link) {
        wl_list_remove(link);
        wl_list_init(link);
    }
}

#endif
