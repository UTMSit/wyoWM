# Core cluster port - work in progress

Goal: absorb the remaining wlroots core into the WM (seat, cursor,
data-device, compositor/surface), then Xwayland, backend, renderer.

## State

- Seat implementation (types/seat/*.c + public/private headers +
  util/global helper) has been merged into src/input.c / src/input.h
  under wyo_seat_* names by /tmp/opencode/merge_seat.py.
- It does NOT build yet: the ported header redefines types that the
  installed wlroots header still declares (struct wlr_touch_point,
  wlr_pointer_grab_interface, wlr_keyboard_grab_interface,
  wlr_touch_grab_interface, wlr_surface_accepts_touch).

## Conclusion

Coexistence is not possible for the core types. The seat port must be
done as one atomic change together with data-device and compositor:
remove <wlr/types/wlr_seat.h> and <wlr/types/wlr_compositor.h> from the
WM headers at the same time, and rename every remaining non-seat
prefixed type (touch_point, grab interfaces, ...) to wyo_*.

## Next steps

1. Merge wlr_compositor.c + wlr_subcompositor.c and data-device.
2. Rename all types in the seat/compositor headers, no exceptions.
3. Flip all consumers at once (server.h/input.h/view.h/...).
4. Build until green, run the headless harness, then merge to master.

## Update

- wlr_compositor/wlr_subcompositor sources merged into server.c/server.h
  (wyo_compositor/wyo_surface/wyo_subsurface).
- Still not building: the flip requires removing the wlroots seat and
  compositor headers from every WM header at once and renaming all
  remaining types; input.h must then include server.h for the surface
  types used by the seat.

## Update 2

- Data-device sources (device, source, offer, drag) merged into input.c
  under wyo_data_device_*/wyo_data_source_*/wyo_drag_* names, with
  their types in input.h.
- Still not building: the final flip (remove the wlroots core headers
  from all WM headers, rename every remaining non-prefixed type, fix
  the include layering) has not been done.
