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

## Update 3 - flip blockers (measured)

After removing <wlr/types/wlr_seat.h> and <wlr/types/wlr_compositor.h>
from the WM headers, these still pull them back transitively:

  wlr/types/wlr_data_device.h           (already ported - drop the include)
  wlr/types/wlr_subcompositor.h         (already ported - drop the include)
  wlr/types/wlr_primary_selection_v1.h  (needs the seat cluster - port it)
  wlr/types/wlr_text_input_v3.h         (needs the seat cluster - port it)

So the flip also requires porting primary-selection-v1 and
text-input-v3, or removing their includes where the WM does not use
them. After that no installed wlroots header is left that reaches
wlr_seat.h/wlr_compositor.h.

## Update 4

- Dropped the stale <wlr/types/wlr_data_device.h> and
  <wlr/types/wlr_subcompositor.h> includes (their code is in-tree).
- Remaining before the flip can build: port primary-selection-v1 and
  text-input-v3, rename all remaining non-prefixed types, fix the
  input.h/server.h include layering.

## Update 5

- primary-selection-v1 (and the generic primary selection source)
  merged into input.c/input.h under wyo_ names, now that the seat is
  in-tree.

## Update 6

- text-input-v3 merged into input.c/input.h under wyo_ names.
- Still WIP: input-method-v2, the final type rename pass, the
  input.h/server.h include layering fix, and the green build.

## Update 7

- input-method-v2 merged into input.c/input.h under wyo_ names.
- Next: the final rename pass, include layering fix, and the green
  build.

## Update 8 - first build error inventory (input.c)

1. Non-prefixed seat types still collide with wlroots' wlr_seat.h:
   struct wlr_touch_point, wlr_pointer_grab_interface,
   wlr_keyboard_grab_interface, wlr_touch_grab_interface and
   wlr_surface_accepts_touch must be renamed to wyo_* (they are ours
   now).
2. WLR_POINTER_BUTTONS_CAP macro is still the wlroots one.
3. WM consumer code in input.c still uses wlroots names (struct
   wlr_drag, ...) while the ported implementation uses wyo_* - the
   consumer rename pass is not done.

After these: remove <wlr/types/wlr_seat.h>/<wlr/types/wlr_compositor.h>
from all headers, fix input.h/server.h layering, then build.

## Update 9 - after the consumer rename pass

The wlroots core includes are gone from the headers and the
redefinition errors are fixed. Remaining errors are all layering:

  view.h: field 'synced' has incomplete type (wyo_surface_synced)
  view.h: field 'pointer_grab'/'keyboard_grab'/'touch_grab' incomplete
  view.h: unknown type 'wyo_surface_iterator_func_t'
  input.h: WYO_POINTER_BUTTONS_CAP undeclared

Cause: view.h needs the surface/seat types, but they live in
server.h/input.h, and server.h includes view.h - a header cycle.
Fix strategy for next session: make one header the type authority
(e.g. keep all core types in server.h), let view.h and input.h include
it, and remove the server.h -> view.h include by forward-declaring
View/Output. Then rebuild.

## Update 10 - header cycle broken

server.h no longer includes view.h (View/Output are forward declared);
view.h includes server.h. Compile of input.c now reports:

  src/view.h:260:43: error: field ‘synced’ has incomplete type
  src/view.h:266:38: error: field ‘pointer_grab’ has incomplete type
  src/view.h:267:39: error: field ‘keyboard_grab’ has incomplete type
  src/view.h:268:36: error: field ‘touch_grab’ has incomplete type
  src/view.h:375:43: error: field ‘synced’ has incomplete type
  src/view.h:459:43: error: field ‘synced’ has incomplete type
  src/view.h:715:17: error: unknown type name ‘wyo_surface_iterator_func_t’; did you mean ‘wyo_scene_buffer_iterator_func_t’?
  src/view.h:724:17: error: unknown type name ‘wyo_surface_iterator_func_t’; did you mean ‘wyo_scene_buffer_iterator_func_t’?
  src/view.h:790:43: error: field ‘synced’ has incomplete type
  src/input.h:497:48: error: ‘WYO_POINTER_BUTTONS_CAP’ undeclared here (not in a function); did you mean ‘WL_POINTER_BUTTON’?

## Update 11 - where the missing types come from

In the WM tree:
  src/input.h:170:		struct wyo_surface_synced synced;
  src/input.h:497:	struct wyo_seat_pointer_button buttons[WYO_POINTER_BUTTONS_CAP];
  src/layer.h:85:    struct wyo_surface_synced synced;
  src/layer.h:119:    wyo_surface_iterator_func_t iterator, void *user_data);
  src/layer.h:121:    wyo_surface_iterator_func_t iterator, void *user_data);
  src/server.h:326:	// Sync'ed object states, one per struct wyo_surface_synced

In wlroots 0.20.2:
  /tmp/opencode/wlroots-src/include/wlr/types/wlr_compositor.h:291:typedef void (*wlr_surface_iterator_func_t)(struct wlr_surface *surface,
  /tmp/opencode/wlroots-src/include/wlr/types/wlr_compositor.h:526:struct wlr_surface_synced {
  /tmp/opencode/wlroots-src/include/wlr/types/wlr_seat.h:194:	struct wlr_seat_pointer_button buttons[WLR_POINTER_BUTTONS_CAP];
  /tmp/opencode/wlroots-src/include/wlr/types/wlr_pointer.h:17:#define WLR_POINTER_BUTTONS_CAP 16
  /tmp/opencode/wlroots-src/include/wlr/types/wlr_pointer.h:28:	uint32_t buttons[WLR_POINTER_BUTTONS_CAP];

## Update 12 - remaining errors are include ORDER, not missing code

- struct wyo_surface_synced and wyo_surface_iterator_func_t DO exist
  in server.h (lines ~775 and ~540).
- They are incomplete in view.h because layout.h and workspace.h
  include view.h, and server.h includes both: view.h is processed
  while server.h is still half-done.
- Fix: remove the view.h includes from layout.h/workspace.h (forward
  declare View there), or move the core types into a dependency-free
  header included first.
- WYO_POINTER_BUTTONS_CAP has no definition: add
  #define WYO_POINTER_BUTTONS_CAP 16 (from wlr_pointer.h).

## Update 13

input.c now fails only at the wlroots/wyo surface boundary (5 sites:
lines 668, 1264, 1265, 1643, 5195). These need per-site analysis of
which object is which - wlroots-owned subsystems (xwayland) still hand
out wlr_surface objects while the WM's own code produces wyo_surface.
Resolve by converting each site to the owning side's type (no blind
casts).

## Update 14 - whole-tree build inventory

input.c compiles; the remaining errors are:
  - view.c still uses struct wlr_surface (lines 513, 730, 739-786)
  - view.c references Server.foreign_toplevel_manager (field rename mismatch)
  - server.c/ext_workspace.c needed view.h includes (fixed)
  - view.h needed input.h for the grab structs (fixed)

## Update 15 - whole-tree build after view.c fixes

input.c and view.c compile standalone. Remaining whole-tree errors are
the same surface bridge, in render.c and server.c:

  render.c: comparisons of wyo_surface vs wlr_surface (204, 521)
  render.c: wlr_xwayland_surface_try_from_wlr_surface (2034)
  render.c: wlr_linux_dmabuf_v1_set_surface_feedback (3405)
  render.c: wlr_linux_drm_syncobj_v1_get_surface_state (4082)
  render.c: wlr_alpha_modifier_v1_get_surface_state (4167)
  server.c: wlr_xwayland_set_seat (405) - seat pointer
  server.c: surface comparison (459)
  server.c: wyo_seat_keyboard_notify_enter (865)
  server.c: wlr_xwayland_create compositor pointer (1321)

Each is a cast at the owning boundary, same treatment as view.c.

## Update 16 - THE WHOLE TREE BUILDS AND LINKS

- umk -j 8 build: success, wyowm binary 555704 bytes.
- Runtime: the WM starts headless, creates wyo_surfaces, then hits:
    types/wlr_compositor.c:664: wlr_surface_from_resource: Assertion
    `wl_resource_instance_of(resource, &wl_surface_interface, &surface_implementation)` failed.
  when a second client (Xwayland / layer client) connects.
- Likely cause: two copies of wl_surface_interface/surface_implementation
  in one process (our executable's compositor vs. a wlroots-internal
  user), or a protocol handler passing a non-surface resource.
- Next: debug this assertion, then run the full headless harness.

## Update 17 - assertion narrowing

Only one wl_surface creator exists in the WM: server.c:2836
(wl_resource_set_implementation(..., &surface_implementation, ...)).
So the failing wl_resource_instance_of means a caller passed a
resource that is NOT a wl_surface (or a surface from a stale resource).
Next: print wl_resource_get_interface(resource)->name at the assert
(or run with WAYLAND_DEBUG=1) to identify the protocol handler that
passes the wrong resource; likely a get_* request wiring the wrong
argument (e.g. a manager resource instead of the surface).

## Update 18 - Xwayland port plan (next big step)

The runtime seam requires Xwayland to be ours too. Upstream files:
     520 /tmp/opencode/wlroots-src/xwayland/server.c
     241 /tmp/opencode/wlroots-src/xwayland/shell.c
     205 /tmp/opencode/wlroots-src/xwayland/sockets.c
     213 /tmp/opencode/wlroots-src/xwayland/xwayland.c
    2925 /tmp/opencode/wlroots-src/xwayland/xwm.c
     393 /tmp/opencode/wlroots-src/xwayland/selection/dnd.c
     542 /tmp/opencode/wlroots-src/xwayland/selection/incoming.c
     483 /tmp/opencode/wlroots-src/xwayland/selection/outgoing.c
     345 /tmp/opencode/wlroots-src/xwayland/selection/selection.c
    5867 total

Consumers in the WM: server.c (create/destroy, set_seat, set_cursor),
view.c (xsurface types/events), input.c (X11 popup bridging).
Rename: wlr_xwayland* -> wyo_xwayland*; keep xcb types.
Order: xwm.c (window management) first, then xwayland.c/server.c/
sockets.c/shell.c/selection/*.
## Update 19

- Xwayland sources merged into server.c/server.h under wyo_xwayland_*/
  wyo_xwm names. Consumers not flipped yet; the worktree may not build
  until the Xwayland integration is finished.

## Update 20 - remaining splice errors (exact regions)

### server.c around 4323 (expected ; before static)
}

static void safe_close(int fd) {
	if (fd >= 0) {
		close(fd);
	}
}

noreturn static void exec_xwayland(struct wyo_xwayland_server *server,
		int notify_fd) {
	if (!set_cloexec(server->x_fd[0], false) ||
			!set_cloexec(server->x_fd[1], false) ||
			!set_cloexec(server->wl_fd[1], false)) {
		fprintf(stderr, "Failed to unset CLOEXEC on FD");

### verbosity at 4407
	fprintf(stderr, "Starting Xwayland on :%d", server->display);

	// Closes stdout/stderr depending on log verbosity
	enum wlr_log_importance verbosity = wlr_log_get_verbosity();
	int devnull = open("/dev/null", O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
	if (devnull < 0) {
		fprintf(stderr, "XWayland: failed to open /dev/null");

## Update 21 - THE CORE PORT BUILDS, LINKS AND RUNS

- umk build: success, wyowm 644296 bytes, linked against the remaining
  wlroots (backend/renderer) with xcb modules added.
- Runtime: headless layer-shell client gets "layer configured 1280x32"
  and exits 0 - Wayland clients are served by the in-tree core.
- Xwayland does not start yet: it prints 'Please use "-listenfd"
  instead' and cannot connect. Next: pass the wm fd/listenfd the way
  Xwayland expects in the ported server code.

## Update 22 - Xwayland connects

- Root cause of the -listenfd complaint: HAVE_XWAYLAND_LISTENFD (and
  the other HAVE_XWAYLAND_* macros) came from wlroots' generated
  config.h and were never defined in our tree, so the -listen branch
  was compiled. Defining them makes Xwayland use -listenfd.
- After the fix the WM log has no 'Please use "-listenfd"' and no
  'could not connect to wayland server': Xwayland starts and connects.

## Update 23 - harness result

- Built with WYO_WS_DEBUG=1 and ran the full harness: X11 clients
  (test_xmenu) cannot open the display, while Wayland clients work.
- Xwayland starts and connects to the Wayland server, but the X11
  socket exposed to clients is not usable from the harness. Likely the
  ported sockets.c path creates/listens on a different socket than
  /tmp/.X11-unix/X<display> that clients use. Next: compare
  wyo_xwayland_socket_create behavior with the previous wlroots one.

## Update 24 - runtime assert root cause

The Xwayland client connects and maps, then the WM aborts:
  types/wlr_compositor.c:664: wlr_surface_from_resource assert.
This file/line is libwlroots' copy. Callers still in libwlroots that
the WM uses: wlr_linux_dmabuf_v1 (Xwayland binds it for DRI3),
wlr_server_decoration, wlr_session_lock_v1. Any of them validating a
surface created by OUR compositor asserts.
Next required port: wlr_linux_dmabuf_v1 (renderer-coupled: dmabuf
feedback/allocator) - that is the last surface-resource consumer on
the Xwayland path.

## Update 25 - linux-dmabuf was NOT the assert source

With wlr_linux_dmabuf_v1_create disabled the same
wlr_surface_from_resource assert still aborts when the Xwayland
surface maps. Another still-linked wlroots entry point is validating
our surface. Candidates are whatever server.c still creates from
libwlroots (check the wlr_*_create calls that remain).

## Update 26 - remaining wlroots entry points created by server.c

  wlr_linux_dmabuf_v1_create_with_renderer   (disproved as assert source)
  wlr_primary_selection_v1_device_manager_create
  wlr_idle_inhibit_v1_create            (in-tree impl exists - flip it)
  wlr_text_input_manager_v3_create      (in-tree impl exists - flip it)
  wlr_screencopy_manager_v1_create
  wlr_cursor_shape_manager_v1_create
  wlr_output_layout_create
  wlr_client_buffer_create

Bisect order for the surface assert: screencopy, cursor-shape,
primary-selection, then output-layout. Some of these already have
in-tree implementations and only the create call needs flipping.

## Update 27

- Flipped wlr_text_input_manager_v3_create to the in-tree
  wyo_text_input_manager_v3_create.
- The X11 diagnostic still aborts on the surface assert, so the source
  is still among: screencopy, cursor-shape, primary-selection,
  output-layout, idle-inhibit, decoration, or another remaining global.

## Update 28 - bisect result

Disabling screencopy, cursor-shape, primary-selection and idle-inhibit
together did NOT remove the assert. nm -u shows no wlroots Xwayland,
server-decoration, session-lock or xdg-activation imports; only
linux-dmabuf feedback symbols remain (and the dmabuf global is
disabled). So the caller is not any of these globals - next suspect is
a wlroots module used internally by the renderer/backend path, or a
surface resource validated by a code path we have not identified.
Debug approach next: build with -g, get a backtrace from the abort
(coredump/gdb) instead of guessing.

## Update 29 - assert caller identified

Running the same scenario against the unstripped wlroots build gave:
  #5 wlr_surface_from_resource (wlr_compositor.c:664)
  #6 linux_dmabuf_get_surface_feedback (wlr_linux_dmabuf_v1.c:759)
So Xwayland's zwp_linux_dmabuf feedback request is the surface-resource
consumer. The earlier "disproved" bisect was wrong (the disable edit
did not take effect in that build).
Next: port wlr_linux_dmabuf_v1 (and its feedback) to the in-tree core,
or route its surface lookup to our type.

## Update 30 - linux-dmabuf port scope

   1175 /tmp/opencode/wlroots-src/types/wlr_linux_dmabuf_v1.c
    137 /tmp/opencode/wlroots-src/include/wlr/types/wlr_linux_dmabuf_v1.h
   1312 total

Internal deps to resolve:
  #include <assert.h>
  #include <drm_fourcc.h>
  #include <fcntl.h>
  #include <sys/mman.h>
  #include <unistd.h>
  #include <wlr/backend.h>
  #include <wlr/config.h>
  #include <wlr/interfaces/wlr_buffer.h>
  #include <wlr/render/wlr_renderer.h>
  #include <wlr/types/wlr_compositor.h>
  #include <wlr/types/wlr_output_layer.h>
  #include <wlr/util/log.h>
  #include <xf86drm.h>
  #include "linux-dmabuf-v1-protocol.h"
  #include "render/drm_format_set.h"
  #include "util/shm.h"
  #include <wlr/backend/drm.h>

Consumers: scene (wyo_scene_set_linux_dmabuf_v1), server.c create call, Xwayland DRI3.

## Update 31 - HARNESS GREEN

- wlr_linux_dmabuf_v1 ported in-tree (with the shm and drm_format
  helpers it needs), and the bisect's `if (false && ...)` leftover
  removed so the global is registered.
- Full headless harness passes: all three X11 menu cases close
  correctly and the Wayland window receives the real press/release.
- The core cluster port is runtime-verified end to end.

## Update 32 - backend/renderer cluster scope

  total:  22837 total

Order: output core (types/output/*, wlr_output_layout, wlr_cursor),
renderer (render/*, gles2, allocator), then backends
(headless for tests, libinput, session, DRM, wayland/x11).
Keep: libdrm/gbm/EGL/GLES/libinput/xkbcommon as system libs.

## Update 33 - output core ported (WIP branch)

- types/output/* (output, render, state, swapchain, cursor),
  wlr_output_layout, wlr_cursor, wlr_output_layer merged into
  src/output.c/.h with wlr_output*/wlr_cursor* -> wyo_* rename.
- Bridges kept for now: wlroots xcursor-manager in the (dead) cursor
  xcursor path, wlroots-private renderer helpers (render formats,
  drm_format, syncobj timeline, color luminance) declared locally,
  ext-workspace output_enter casts, management backend-state casts.
- output_transform invert/compose/coords ported; global_destroy_safe
  reused from input.c port; env_parse_bool renamed to avoid the
  render.c static.
- Strict -Werror build green; headless harness 5/5.
- wyowm 718,608 B; undefined wlr_* symbols 146 -> 120.
- Next: renderer (render/*, gles2, allocator), then backends.

## Update 34 - renderer cluster scope (next)

- render/*.c + gles2 + allocator ~= 6,932 lines (wc, excl. pixman if any).
- Order: (1) buffer/texture/pass/swapchain/drm_format_set/color/
  drm_syncobj core types into render.c/.h with wlr_* -> wyo_* rename;
  (2) gles2 renderer/texture/pass/pixel_format; (3) egl.c;
  (4) allocator (gbm/shm/drm_dumb/udmabuf).
- Bridges to remove during this: renderer-private helper decls in
  output.c (render formats, drm_format, syncobj timeline,
  color luminance), wlroots xcursor-manager path in cursor code.
- Master merged at 26b63e1: build 718,608 B, stripped 597,976 B,
  undefined wlr_* symbols 120 (was 146).

## Update 35 - leaf utilities ported

- util/box.c, util/region.c, util/addon.c, types/wlr_damage_ring.c
  ported into src/render.c/.h (functions renamed wyo_*; struct tags
  wlr_box/wlr_fbox/wlr_addon*/wlr_damage_ring kept while libwlroots
  headers are still in use).
- types/wlr_region.c was already ported in server.c (compositor
  cluster); the duplicate copy was dropped.
- -DWLR_PRIVATE= added to UMK CFLAGS (wlroots' own build flag) so
  the flattened addon/damage-ring fields are visible; layouts are
  unchanged.
- Strict build green, harness 5/5. wyowm 726,920 B; wlr_* 120 -> 95.
- Next: buffer core (types/buffer/*, single-pixel-buffer),
  then texture/pass/swapchain/drm_format_set/color/syncobj,
  gles2, egl, allocator.

## Update 36 - buffer core ported

- types/buffer/{buffer,client,dmabuf,readonly_data,resource}.c,
  types/wlr_single_pixel_buffer_v1.c and render/pixel_format.c
  ported into src/render.c/.h (wyo_buffer_*/wyo_client_buffer_*/
  wyo_single_pixel_buffer_v1_* functions; struct tags kept).
- Generated single-pixel-buffer-v1 protocol files into src/
  (wayland-scanner, system staging XML); SRCS wildcard picks them up.
- Bridge: wl_shm buffers still come from libwlroots' wlr_shm
  (registered by wlr_renderer_init_wl_display); wyo_buffer_try_
  from_resource falls back to the lib function for unregistered
  types until wlr_shm.c is ported with the renderer.
- wlr_single_pixel_buffer_manager_v1_create keeps its wlr_ name
  (rename pattern does not cover it yet).
- Strict build green, harness 5/5. wyowm 743,088 B; wlr_* 95 -> 82.
- Next: texture/pass/swapchain/drm_format_set/color/drm_syncobj,
  then gles2/egl/allocator, then wlr_shm.

## Update 37 - renderer core ported

- render/{drm_format_set,color,color_lcms2,drm_syncobj,
  drm_syncobj_merger,wlr_texture,pass,swapchain,wlr_renderer}.c
  and util/{env,matrix}.c ported into src/render.c/.h
  (wyo_texture_*/wyo_renderer_*/wyo_render_pass_*/wyo_swapchain_*/
  wyo_drm_format_*/wyo_drm_syncobj_*/wyo_color_*; struct tags kept).
- lcms2 added to UMK PKG_MODULES (system lib, as with libdrm etc).
- Duplicate drm_format helpers previously added to server.c for the
  linux-dmabuf port removed (now provided by render.c).
- Bridges kept: gles2/vulkan/pixman renderer creation and
  wlr_renderer_is_gles2 still from libwlroots (removed with the
  gles2/egl port, next); wl_shm still lib (wlr_shm_create_with_
  renderer via wyo_renderer_init_wl_display); wyo_renderer_init_
  wl_display now ours and calls our wyo_linux_dmabuf_v1.
- Strict build green, harness 5/5. wyowm 752,816 B; wlr_* 82 -> 51.
- Next: egl.c, gles2/*, allocator/* (gbm/shm/drm_dumb/udmabuf),
  pixman renderer, wlr_shm.c; then backends.

## Update 38 - EGL ported

- render/egl.c + private types from include/render/egl.h ported
  into src/render.c/.h (wyo_egl_*; struct wlr_egl tag kept).
  Needs <EGL/eglext.h> for the PFN typedefs and <gbm.h>.
- wyo_egl_get_display/get_context now ours; the create_* functions
  are currently LTO-eliminated (only the lib GLES2 renderer uses
  its own copies) until the GLES2 port references them.
- Strict build green; harness 5/5 (one flake: test_win socket
  race "no display", passed on rerun). wyowm 753,000 B; wlr_* 51 -> 49.
- Next: gles2/{renderer,texture,pass,pixel_format}.c, then
  allocator/* and pixman renderer, then wlr_shm.c.

## Update 39 - GLES2 renderer ported

- render/gles2/{renderer,texture,pass,pixel_format}.c ported into
  src/render.c/.h (wyo_gles2_*; shader sources embedded from
  render/gles2/shaders/*.glsl as byte arrays).
- wyo_renderer_is_gles2 wrapper removed; real definition ported.
  wyo_renderer_autocreate now creates our GLES2 renderer.
- Bug found by harness+gdb: a global rename had turned the wl_shm
  fallback bridge in wyo_buffer_try_from_resource into infinite
  self-recursion (stack-overflow segfault once a Wayland SHM
  client mapped). Bridge restored to call libwlroots explicitly;
  removed for real when wlr_shm.c is ported (next).
- Harness startup sleep raised 3s -> 6s in the local test script
  (fixed-sleep race when the socket appears later under load).
- Strict build green, harness 5/5 with our GLES2 renderer active.
  wyowm 804,208 B; wlr_* 49 -> 48 (gles2 internal lib calls
  renamed to our wyo_ equivalents where defined).
- Next: allocator/{gbm,shm,drm_dumb,udmabuf,allocator}.c, pixman
  renderer, wlr_shm.c; then backends (headless/libinput/drm/multi/
  session/wayland-x11), then ext-workspace/cursor-shape/protocol
  stragglers, then drop libwlroots from UMK.

## Update 40 - allocator ported

- render/allocator/{allocator,gbm,shm,drm_dumb,udmabuf}.c ported
  into src/render.c/.h (wyo_allocator_*/wyo_gbm_allocator_*/
  wyo_drm_dumb_allocator_*/wyo_shm_allocator_*/wyo_udmabuf_
  allocator_*). Per-file static suffixes to avoid TU collisions;
  the allocator shm buffer struct is wyo_shm_allocator_buffer
  (avoids the coming wl_shm struct name clash in this TU).
- allocate_shm_file{,_pair} reused from the server.c dmabuf port.
- Strict build green, harness 5/5 (autocreate exercised).
  wyowm 821,088 B; wlr_* 48 -> 47.
- Next: pixman renderer, wlr_shm.c (removes the buffer fallback
  bridge), then backends + protocol stragglers.

## Update 41 - wl_shm ported, buffer bridge removed

- types/wlr_shm.c ported into src/render.c/.h (wyo_shm_create{,_with_\
  renderer}; statics suffixed _wlshm; buffer struct renamed
  wyo_wl_shm_buffer to avoid the allocator shm-buffer name).
- wyo_renderer_init_wl_display now creates our wl_shm global; the
  libwlroots fallback in wyo_buffer_try_from_resource is removed
  (registration call had initially still pointed at libwlroots -
  caught by harness "Unknown buffer type").
- Strict build green, harness 5/5. wyowm 831,192 B; wlr_* 47.
- Next: pixman renderer (software fallback in autocreate), then
  backends: headless, libinput, session, drm, multi, wayland/x11;
  then protocol stragglers (ext-workspace, cursor-shape,
  color-manager/representation/alpha-modifier-get-state,
  linux-drm-syncobj-v1 get-state) and input-device from_* helpers;
  then drop libwlroots from UMK.

## Update 42 - pixman renderer ported

- render/pixman/{renderer,pass,pixel_format}.c ported into
  src/render.c/.h (wyo_pixman_*; per-file static suffixes;
  pixel-format table renamed formats_pixman_pf).
- Renderer cluster now complete in-tree: core dispatch, GLES2,
  EGL, allocator, pixman, wl_shm. Remaining libwlroots use is
  backends (autocreate/start/test/commit, session) plus protocol
  stragglers (ext-workspace, cursor-shape, color-manager/
  representation/alpha-modifier surface-state getters,
  linux-drm-syncobj-v1 surface-state, image-description data),
  input-device from_* helpers, xcursor-manager (cursor.c bridge),
  log verbosity and wlr_dmabuf_attributes_finish (drm.c backend).
- Strict build green, harness 5/5. wyowm 842,264 B; wlr_* 47 -> 41.
- Next: backends. Order: headless (tests), libinput, session
  (elogind/systemd/direct), drm, multi, wayland, x11. The backend
  interface (wlr_backend_impl) and output impls must match the
  wyo_output layout already ported.

## Update 43 - backend core + headless ported (branch only)

- backend/backend.c and backend/headless/{backend,output}.c ported
  into src/server.c/.h (wyo_backend_* dispatch/autocreate,
  wyo_headless_*; headless output uses wyo_output types).
- Bridges to libwlroots for now: session create/find_gpus/destroy/
  change_vt, libinput/drm/wayland backend creation, multi backend.
  drm_backend_monitor_create is stubbed (returns nothing) until
  the DRM backend lands - DO NOT merge this checkpoint to master.
- Strict build green, harness 5/5 (headless path fully ours).
  wyowm 857,112 B; wlr_* 41 -> 49 (backend/session bridges added).
- Next: session (direct/systemd/elogind), libinput backend,
  DRM backend + monitor, multi backend, wayland/x11 backends.

## Update 42b - session, libinput and multi backends ported

- backend/session/session.c (libseat + udev), backend/libinput/*.c
  and backend/multi/backend.c ported into src/server.c/.h
  (wyo_session_*/wyo_libinput_*/wyo_multi_backend_*; per-file
  static suffixes; libinput handler functions suffixed _libin to
  avoid collisions with the cursor statics in output.c).
- libseat + libudev added to UMK PKG_MODULES;
  HAVE_LIBINPUT_SWITCH_KEYPAD_SLIDE defined (system libinput is
  newer than the wlroots 0.20.2 build config).
- Input-device type helpers (wlr_keyboard/pointer/switch/touch/
  tablet *_from_input_device, *_finish, wlr_input_device_init)
  still from libwlroots until types/wlr_input_device.c etc are
  ported.
- Strict build green, harness 5/5. wyowm 918,376 B; wlr_* 61.
- Next: DRM backend (+ monitor, replacing the stub), wayland and
  x11 backends, input-device types, then protocol stragglers.

## Update 44 - DRM backend ported

- backend/drm/{util,properties,fb,drm,atomic,legacy,renderer,
  backend,monitor}.c ported into src/server.c/.h
  (wyo_drm_backend_*; per-file static suffixes; PNP table generated
  from /usr/share/hwdata/pnp.ids as wlroots' gen_pnpids.sh does).
- libliftoff.c skipped: no system libliftoff and HAVE_LIBLIFTOFF
  left undefined, so the manual atomic path in atomic.c is used.
- Vulkan renderer branch stubbed to NULL in autocreate (not
  ported; gles2 is the default and pixman the fallback).
- libdisplay-info added to UMK PKG_MODULES. Monitor stub removed;
  real drm_backend_monitor_create now provided.
- Strict build green, harness 5/5 (headless). wyowm 1,168,688 B.
- Next: input-device types (wlr_input_device/keyboard/pointer/
  switch/touch/tablet* init/finish/from_*), wayland+x11 backends,
  protocol stragglers, xcursor-manager; then drop libwlroots.

## Update 45 - input device types ported

- types/{wlr_input_device,wlr_keyboard,wlr_pointer,wlr_switch,
  wlr_touch,wlr_tablet_tool,wlr_tablet_pad}.c and util/set.c
  ported into src/input.c/.h (wyo_keyboard_*/wyo_pointer_*/
  wyo_switch_*/wyo_touch_*/wyo_tablet_*/wyo_input_device_*).
- Note: broad regex renames damaged struct tags in input.h/view.c
  during this step; recovered from HEAD and re-applied only
  function-name renames. wyowm 1,177,184 B; wlr_* 52 -> 29.
- Next: wayland backend, protocol stragglers (ext-workspace,
  cursor-shape, color-manager/representation, alpha-modifier,
  linux-drm-syncobj-v1 surface state, image-description),
  wlr_dmabuf_attributes_finish, wlr_log_get_verbosity,
  xcursor-manager; then drop libwlroots from UMK.

## Update 46 - ext-workspace, cursor-shape, surface-state getters

- types/wlr_ext_workspace_v1.c ported into src/ext_workspace.c
  (wyo_ext_workspace_*); protocol files generated into src/ with
  wayland-scanner (ext-workspace-v1, cursor-shape-v1, tablet-v2).
- types/wlr_cursor_shape_v1.c ported into src/input.c
  (wyo_cursor_shape_*). Tablet-tool client lookup stubbed NULL:
  the tablet manager protocol is not ported and no tablet global
  exists, so that path is unreachable.
- render/dmabuf.c (attributes finish/copy), minimal log verbosity,
  and surface-state getters (alpha-modifier, color-representation,
  color-manager converters, linux-drm-syncobj-v1, image-description)
  ported into src/render.c. Getters return NULL: those protocol
  globals are not created yet, matching current behavior exactly;
  converters are verbatim ports.
- Strict build green, harness 5/5. wyowm 1,202,488 B; wlr_* -> 5
  (wayland backend create/output, xcursor manager x3).
- Next: xcursor manager port, wayland backend; then drop
  libwlroots from UMK and measure.

## Update 47 - xcursor manager ported

- xcursor/{xcursor,wlr_xcursor}.c, types/wlr_xcursor_manager.c and
  the generated cursor_data.h ported into src/input.c (+ src/xcursor/).
  wlroots-derived functions are named wyo_wlr_xcursor_* to avoid
  colliding with wyoWM's own WyoXCursor stack in the same TU.
- Strict build green, harness 5/5. wyowm 1,219,080 B; wlr_* -> 2
  (wayland backend create/output only).
- Next: wayland backend, then drop libwlroots from UMK entirely
  and measure size/symbols; then trimming + timing benchmarks.

## Update 48 - Wayland backend ported; libwlroots DROPPED

- backend/wayland/{backend,output,pointer,seat,tablet_v2}.c ported
  into src/server.c/.h (wyo_wl_backend_*/wyo_wl_output_*; client
  protocol headers generated into src/). Zero undefined wlr_*
  symbols remain in the binary.
- wlroots public headers vendored into src/wlr/ (MIT, from the
  installed wlroots-0.20 package) and wlroots-0.20 removed from
  UMK PKG_MODULES. _wlr_log/_wlr_vlog implemented in render.c.
- `ldd wyowm` shows no libwlroots. Strict build green, debug
  harness build without wlroots also green, run.sh 5/5.
- wyowm 1,268,408 B (build), stripped measured next.
- Remaining known stubs: tablet manager protocol in cursor-shape
  (unreachable), surface-state protocol globals not created
  (getters return NULL as before), vulkan renderer branch NULL,
  X11 backend absent (matches system wlroots build config).

## Update 49 - wlroots-free measurements

- Merged to master (21916a2): build 1,268,408 B, stripped install
  1,081,904 B, 0 undefined wlr_* symbols, `ldd` shows no
  libwlroots. Previous footprint for comparison: stripped wyowm
  597,976 B (core-cluster era) plus the 1.3M libwlroots shared
  library it linked against.
- Frame timing (timing.sh, wyowm-debug, 3 runs, 240 frames):
  avg 0.244 / 0.305 / 0.219 ms, median 0.244 ms. Historical
  libwlroots-era A/B medians were 0.371 / 0.385 ms. Variance
  between runs is large and this is not a controlled A/B, so no
  "fastest" claim is made beyond: no regression observed.
- Source tree: ~72,700 lines of C in src/*.c (WM + ported wlroots).
- Next: trimming unused ported code, controlled timing A/B
  (release binary, repeated medians), X11 backend if ever needed,
  tablet manager + surface-state protocol globals.

## Update 50 - controlled timing A/B and -Os adoption

- A/B (release binaries, headless+gles2-software sandbox,
  alternating order, 5 runs each, 240 frames): old libwlroots-era
  (26b63e1) avg values 0.377/0.253/0.307/0.285/0.430 -> median
  0.307 ms. New in-tree (master) 0.215/0.470/0.273/0.249/0.309 ->
  median 0.273 ms. Ranges overlap heavily; no regression, point
  estimate favors new, not statistically significant at n=5.
- --gc-sections test: stripped 1,086,000 B vs 1,081,904 B baseline
  (larger) - rejected.
- -Os adopted: stripped 762,776 B vs 1,081,904 B at -O3 (-29.5%).
  -Oz measured 754,584 B (only -1.1% more) - rejected.
  Spot timing alternating 3 pairs: -O3 medians [0.644,0.206,0.373]
  -> 0.373 ms; -Os [0.247,0.211,0.208] -> 0.211 ms. Software-GL
  bound harness; no -Os regression observed.

## Update 51 - larger timing A/B and PNP table trim

- Larger controlled A/B (release -O3 both, alternating pairs,
  sandbox software-GL, 240 frames/run): old libwlroots-era
  (26b63e1) n=16 median 0.335 ms mean 0.389 stdev 0.195;
  new in-tree n=15 median 0.257 ms mean 0.318 stdev 0.166.
  Paired wins: new faster in 11 of 15 pairs. Point estimate
  ~23% lower median for in-tree, distributions overlap and the
  harness is llvmpipe-bound, so: no regression, likely small
  improvement, not conclusive.
- PNP manufacturer table compressed: generated switch
  (33 KB code + strings) replaced by sorted id-hash array +
  offsets + name blob with binary search. Verified equivalent
  for all 2557 entries plus unknowns with a standalone test.
  Stripped size 762,776 -> 717,720 B (-45,056 B, -5.9%).
  Note: numeric char-array initializer version ballooned .text
  (compiler emits a template copy); per-name string literals
  avoid that and the C octal-escape trap after \0.
- UMK hash cache skipped a server.o recompile after the swap
  (stale object relinked); `umk clean` required to force it.

## Update 52 - dead xcursor loader removed

- The wlroots-derived Xcursor theme loader/manager ported into
  src/input.c was demonstrably dead: its only entry point,
  wyo_cursor_set_xcursor(), has no callers in wyoWM (cursor images
  come from wyoWM's own WyoXCursor stack, which replaced it).
  Measured cost was 16,648 B of symbols (incl. the 12,032 B
  wlroots_cursor_data blob). Removed the port (~1,260 lines plus
  src/xcursor/cursor_data.h) and left NULL-safe stubs for the
  three functions the cursor.c xcursor branch calls; that branch
  already handles NULL by clearing the cursor buffer.
- Stripped size 717,720 -> 701,336 B (-16,384 B). Harness 5/5
  (one socket-race flake on first run, clean on rerun).

## Update 53 - hardware-GL A/B parity; alpha-modifier enabled

- Hardware-GL A/B (sandbox now reaches the RX 570 via /dev bind,
  no LIBGL_ALWAYS_SOFTWARE; release -O3 both, alternating,
  10 pairs, 240 frames): old median 0.351 ms mean 0.351 stdev
  0.095; new median 0.340 ms mean 0.339 stdev 0.102; paired wins
  new 6, old 4. Conclusion: performance parity on hardware GL
  too; combined with the software-GL runs, no regression from
  the in-tree port in either environment.
- wp_alpha_modifier_v1 enabled for real: types/wlr_alpha_modifier_
  v1.c ported into src/server.c (created from
  wyo_compositor_create, protocol generated into src/), replacing
  the NULL stub getter in render.c with the real surface-addon
  getter. Verified advertised via list_globals in the sandbox.
  Stripped size 701,336 -> 701,368 B (+32 B).

## Update 54 - color-representation protocol enabled

- types/wlr_color_representation_v1.c ported into src/server.c
  (created with renderer from wyo_compositor_create, adapted to
  wyo_surface/wyo_surface_synced/wyo_addon; protocol generated
  into src/). Real getter replaces the NULL stub in render.c;
  the two converters already ported there are reused.
- Verified advertised in sandbox (wp_color_representation_manager_v1
  alongside wp_alpha_modifier_v1); harness 5/5 (one socket-race
  flake on first run). Stripped 701,368 -> 709,592 B (+8,224 B).
- Remaining stubs: linux-drm-syncobj-v1 and color-management
  globals (getters NULL), tablet manager, Vulkan, X11 backend.

## Update 55 - linux-drm-syncobj-v1 enabled

- types/wlr_linux_drm_syncobj_v1.c ported into src/server.c
  (manager/timeline/surface objects, acquire-point commit locking
  via wyo_surface_synced + cached-state locks, release merger
  completed on buffer release), created from
  wyo_compositor_create with the renderer's DRM fd. The global
  is only advertised when the DRM fd supports syncobj timeline
  eventfd (checked like upstream), matching wlroots behavior.
- Real getter/add_release_point/signal_release_with_buffer replace
  the NULL stubs in render.c (return types corrected to bool).
- Verified advertised in sandbox (wp_linux_drm_syncobj_manager_v1
  alongside alpha-modifier and color-representation); harness 5/5.
  Stripped 709,592 -> 717,784 B (+8,192 B).
- Remaining stubs: color-management globals, tablet manager,
  Vulkan, X11 backend.

## Update 56 - color-management decision; duplicate dmabuf global removed

- wp_color_management_v1 deliberately NOT enabled: in wlroots
  0.20 only the Vulkan renderer sets
  features.input_color_transform=true (gles2/pixman leave it
  false and their passes ignore texture transfer_function/
  primaries entirely - verified by grep of upstream gles2/pass.c
  and our port). Advertising the protocol on GLES2 would let
  clients set PQ/BT2020 descriptions that are then rendered
  untransformed - wrong colors, worse than not advertising.
  Current behavior (getter NULL -> gamma22/sRGB defaults in
  render.c) is exactly upstream wlroots+GLES2 behavior. Revisit
  only together with a renderer that implements input transforms.
- Fixed duplicate zwp_linux_dmabuf_v1 global: server_create both
  called wyo_renderer_init_wl_display (creates it, wlroots-style)
  and wyo_linux_dmabuf_v1_create_with_renderer directly. Removed
  the direct call; list_globals now shows it once. Harness 5/5.

## Update 57 - flag A/B on hardware GL; dead-code survey

- Hardware-GL -Os vs -O3 (same code, 5 alternating pairs,
  sandbox on RX 570): Os median 0.237 ms mean 0.416; O3 median
  0.314 ms mean 0.400; paired wins Os 2, O3 3. No measurable
  difference; -Os kept (29.5% smaller stripped).
- Dead-code survey: --gc-sections build discarded nothing
  (LTO already eliminates unreferenced code; gc build is larger
  due to section alignment, as measured in Update 50).
  Symbol-size accounting on the current binary: Wayland backend
  ~21 KB (kept - real nested-session feature), DRM backend
  ~14 KB by name patterns (undercount due to LTO clones),
  libinput ~7 KB, GLES2-named ~7 KB. Largest single items are
  all live (main, X11 event handling, PNP now packed).
  No further demonstrably-dead chunks found; remaining size is
  working code.

## Update 57 - tablet manager deferred (evidence-based)

- Investigated porting types/tablet_v2/*.c (2,077 lines). In
  wlroots 0.20.2 nothing in-tree calls wlr_tablet_v2_create() or
  wlr_tablet_create(): types/seat/wlr_seat.c contains no "tablet"
  references at all, and wyo_seat (our seat port) likewise has no
  tablet signals/fields. Upstream leaves manager creation and
  per-device protocol-object creation to compositors listening
  to backend new_input.
- Doing this properly means seat surgery (tablet state + signals
  on wyo_seat), manager creation in wyo_seat_create, and hooking
  libinput tablet device creation in server.c to also create
  protocol tablet/tool/pad objects - a large change on the core
  input path with no tablet hardware to test against here.
- Decision: defer until tablet hardware is available to test.
  The cursor-shape tablet branch stub (returns NULL) is safe:
  without a tablet manager no tablet clients can exist, matching
  upstream-without-manager behavior. Device-level tablet input
  (wlr_tablet/wlr_tablet_tool from the libinput backend) already
  works through the ported input-device types.

## Update 58 - dead-export scan; note-section trim

- Systematic dead-code scan (defined T symbols vs source
  references): only 15 zero-reference symbols totaling 401 B,
  all generated libwayland protocol stubs. LTO already removes
  everything else unreferenced; --gc-sections confirmed nothing
  left to discard. Trimming by deletion is exhausted short of
  cutting features.
- Removed build-id note and compiler .comment via
  -Wl,--build-id=none and -fno-ident: stripped 717,784 ->
  717,704 B (-80 B). Remaining ~1 comment section comes from
  system CRT objects.
- Size context: original wyo-only stripped was 392,792 B but
  required the 1.3 MB libwlroots.so at runtime; current
  717,704 B is the complete self-contained binary.

## Update 59 - scene color plumbing completed; GLES2 transform plan

- Scene render path now forwards transfer_function, primaries
  (via wyo_color_primaries_from_named), color_encoding and
  color_range from scene_buffer into wlr_render_texture_options
  (previously omitted/zeroed). No behavior change today: GLES2
  and pixman passes ignore these fields, exactly as upstream.
  Harness 5/5, stripped size unchanged (717,704 B).
- Implementing input color transforms in the GLES2 pass (the
  prerequisite for honestly advertising wp_color_manager_v1):
  shaders are currently passthrough (`texture2D * alpha`).
  Required: (1) a transform shader variant sampling a per-
  pipeline 1D LUT (generated with the already-ported
  wyo_color_transform_eval/compose: inverse EOTF of source tf +
  primaries adaptation matrix to sRGB), (2) LUT texture cache
  keyed by pipeline identity, (3) selection logic in the gles2
  pass when options describe a non-identity transform, (4) set
  features.input_color_transform=true only after verifying
  pixel-exact output for known PQ/BT2020/gamma inputs via a
  readback test client (none exists in the sandbox harness yet).
  Until verified, the color-management global stays unadvertised
  (upstream wlroots+GLES2 parity).

## Update 60 - screencopy ported; pixel-readback verification infra

- Ported wlroots types/wlr_screencopy_v1.c into src/output.c
  (renamed wyo_*; helpers already existed in-tree). Generated
  protocol code committed as src/wlr-screencopy-unstable-v1-
  protocol.{h,c}. Manager now created in server_create (was
  `if (false)` stub). Stripped size +4,224 B (717,704 -> 721,928).
- Verified in headless sandbox with a dedicated client
  (/tmp/opencode/wmtest/screencopy_test.c): global advertised;
  full-frame capture 1280x720 AR24 contains exactly 60,000 px
  (300x200 test window) of the expected color; region capture
  128x128 correct. Standard harness still 5/5.
- This is the pixel-readback infra Update 59 said was missing:
  GLES2 input color transforms can now be verified pixel-exact
  before enabling wp_color_management_v1.

## Update 61 - lazy Xwayland (RAM)

- wyo_xwayland_create now called with lazy=true (was false).
  Measured in headless sandbox (release binary, VmRSS):
  eager: our Xwayland child ~75 MB RSS present from startup
  even with zero X11 clients. Lazy: no Xwayland process at
  idle; spawns on first X11 client (window maps/exposes fine)
  and terminates ~10 s after the last X11 client exits.
- Sandbox test harness was wiped by a /tmp cleanup; recreated
  minimal clients (test_win, test_xwin, list_globals) under
  /tmp/opencode/wmtest.
- WM idle footprint (headless, 1 output): RSS ~73 MB but
  PSS ~36 MB (52 MB shared-clean = Mesa/LLVM libs shared
  system-wide); private dirty ~18.8 MB (heap 9.9 MB).

## Update 62 - RAM tuning experiments measured and rejected

- malloc_trim(0) at idle (via gdb): private dirty 18,804 ->
  18,644 KB (-160 KB). Heap content is live (Mesa/driver +
  fontconfig), not free top-of-heap. No startup trim added.
- MALLOC_ARENA_MAX=1 + MMAP/TRIM thresholds 64K: private dirty
  18,500 vs 18,836 KB baseline (~1.8%, noise-level). Not adopted.
- PGO (profile from 15 s animated-client sandbox run, -Os):
  stripped size identical (+48 B). Frame-timing A/B (840-frame
  cumulative avgs, alternating): base 0.197/0.694/0.659 ms,
  pgo 0.690/0.521/0.384 ms - host load drift dominates, no
  attributable gain. PGO rejected (build complexity unjustified).
- Frame timing baseline restored (anim_win client): ~0.19-0.26 ms
  avg render+commit per frame at idle load in sandbox.

## Update 63 - GLES2 input color transforms implemented and verified

- New tex_rgba_ct fragment shader: range expansion (limited),
  inverse EOTF (sRGB / ST2084 PQ / linear / gamma2.2 / BT.1886
  simplified pow2.4), primaries matrix to sRGB via
  wyo_color_primaries_transform_absolute_colorimetric, sRGB
  re-encode. Premultiplied-alpha aware. A tex_ext_ct twin covers
  GL_TEXTURE_EXTERNAL_OES (dmabuf) textures, linked best-effort.
  YCbCr encodings still fall back to passthrough (documented).
- Trigger rule preserves exact passthrough for the historical
  default (gamma22 + sRGB primaries + full/none range), so
  existing rendering is bit-identical.
- Verified pixel-exact in sandbox via screencopy readback
  (animations disabled via sandbox config):
  * baseline (200,100,50) -> (200,100,50) exact
  * gamma22/BT2020/full lin(0.40,0.20,0.05) -> bytes (194,117,46),
    expected (194,117,46) exact
  * PQ/BT2020/limited lin(0.30,0.15,0.45) -> (166,100,183),
    expected (166,100,183) exact
- features.input_color_transform now true when both CT programs
  link. wp_color_management_v1 global still not advertised; that
  port is the next step. Debug-only WYO_FORCE_CT env hook kept
  for testing (WYO_WS_DEBUG builds only).
- Note: sandbox captures initially appeared darkened because the
  WM open-fade animation (frame-driven) had not completed in the
  headless harness; solved by zero-duration animation rules in
  the sandbox config, not a rendering bug.

## Update 64 - wp_color_management_v1 ported and enabled

- Ported wlroots types/wlr_color_management_v1.c (1,161 lines)
  into src/server.c (_cm suffix statics); generated protocol
  code committed as src/color-management-v1-protocol.{h,c}
  (from installed wayland-protocols staging XML, advertised
  version 2). The NULL stub getter in render.c was replaced by
  the real synced-state getter.
- Global created in wyo_compositor_create only when the
  renderer reports input_color_transform with non-empty
  tf/primaries lists. Features advertised: parametric +
  set_mastering_display_primaries (the ones the ported handlers
  implement); render intent: perceptual only. ICC creator and
  windows_scrgb report unsupported-feature errors, as upstream.
- Verified end-to-end in sandbox with a protocol client
  (/tmp/opencode/wmtest/cm_test.c): global binds, parametric
  creator PQ/BT2020 -> ready2, set_image_description(perceptual)
  on a surface filled with full-range PQ codes (222,203,233)
  captures as (164,101,183) - exactly the expected sRGB result.
  unset_image_description restores exact passthrough (200,100,50).
  Standard rss/lazy-Xwayland harness still passes.
- Stripped size 726,024 -> 738,536 B (+12,512 B).

## Update 65 - tablet v2 manager ported and wired

- Ported wlroots types/tablet_v2/*.c (1,982 lines) into
  src/input.c (tab_ statics; internal client structs keep their
  wlr_ tags since the vendored public header references them).
  The cursor-shape tablet stub is replaced by the real
  tablet_tool_client_from_resource implementation.
- Wiring (compositor side, as upstream leaves to compositors):
  wyo_tablet_v2_create() at seat creation; handle_new_input
  creates protocol tablet/pad objects (stored in device->data);
  libinput tablet handlers forward to protocol notify calls with
  surface mapping via active-output box + scene hit test;
  protocol tools created lazily per device tool; implicit grabs
  started on tip-down/button-press.
- Verified end-to-end WITHOUT hardware via a debug-only
  synthetic tablet (WYO_FAKE_TABLET=1, WYO_WS_DEBUG builds):
  global advertised; client receives tablet/tool/pad objects
  (name/id/serial/type/capabilities/group), proximity_in,
  motion x17, pressure x16, tip down/up, frames x16, pad enter
  and pad button press/release - RESULT PASS
  (/tmp/opencode/wmtest/tablet_test.c). Real-hardware behavior
  (libinput event shapes, pad groups from hardware) remains
  untested until a physical tablet is tried.
- Stripped size 738,536 -> 754,920 B (+16,384 B).

## Update 66 - YCbCr conversion in GLES2 color-transform shaders

- tex_rgba_ct/tex_ext_ct now handle YCbCr encodings (BT.601,
  BT.709, BT.2020, BT.2020CL approximated with the BT.2020
  matrix, FCC, SMPTE240) for single-plane (TEXTURE_2D)
  textures: per-channel range expansion (luma 16-235, chroma
  centered 128 +/-112 for limited range), YCbCr->RGB matrix
  (Kr/Kb per encoding), then the existing inverse-EOTF +
  primaries pipeline. ICTCP still falls back to passthrough.
  External-OES textures keep driver-side conversion (encoding
  ignored there, documented).
- Verified via screencopy readback with WYO_FORCE_CT:
  * srgb/enc709/limited: YCbCr(117,96,174) -> (200,100,50) exact
  * pq/bt2020/enc709/limited: YCbCr(196,139,135) ->
    (165,102,183), expected (164,101,183) - within 1 LSB
    (quantization through the YCbCr round-trip)
  * baseline passthrough unchanged, exact.
- Stripped size 754,920 -> 759,016 B (+4,096 B).

## Update 67 - ICTCP decode in color-transform shaders

- BT.2100 ICtCp (PQ variant) decoding added to both CT shaders:
  signal->L'M'S' matrix (cross-checked against libplacebo's
  hard-coded decode matrix), per-channel PQ inverse EOTF,
  LMS->BT.2020 RGB matrix precombined with the primaries matrix
  on the CPU. Constants from BT.2100 spec matrices
  ([1688,2146,262;683,2951,462;99,309,3688]/4096 and
  [2048,2048,0;6610,-13613,7003;17933,-17390,-543]/4096),
  inverted in double precision.
- Verified via screencopy: limited-range ICTCP bytes
  (199,161,136) for linear BT.2020 (0.30,0.15,0.45) capture as
  (163,100,183) vs expected (164,101,183) - within 1 LSB.
  (First attempt had chroma range params unset for ICTCP -
  caught by a shader probe, fixed in the helper.)
- All previous CT cases re-verified exact after the change.
  Stripped size unchanged (759,016 B).
- Remaining color gaps: BT.2020CL approximated by the BT.2020
  matrix; ICTCP-HLG variant not handled (PQ variant only,
  which is what the protocol's ICTCP coefficient implies).

## Update 68 - startup latency measured

- Sandbox (headless, release binary): exec -> wayland socket
  ready 268 ms cold / 104-121 ms warm; globals roundtrip done
  ~110-285 ms. Dominated by Mesa/EGL init; lazy Xwayland keeps
  the X server spawn off the startup path. No further startup
  optimization attempted (nothing measurable left above noise).

## Update 69 -Oz adopted (measured parity, smaller)

- -Oz vs -Os frame-timing A/B (animated client, 840 frames/run,
  alternating): Os avgs 0.214/0.181/0.191 ms (median 0.191),
  Oz avgs 0.210/0.186/0.188 ms (median 0.188) - full overlap,
  no regression. Stripped size (UMK build) 759,016 -> 754,920 B
  (-4,096 B; a manual single-shot gcc build measured 750,872 B,
  the difference is LTO partitioning).
  CM protocol and RSS/lazy-Xwayland harnesses pass on the Oz
  binary. CFLAGS switched -Os -> -Oz accordingly.
- Also verified: no HLG transfer function exists in the
  wp_color_manager_v1 protocol enum, so the ICTCP-HLG variant
  is unreachable through the protocol; parametric-creator
  validation keeps unlisted TFs away from the aborting
  converters.

## Update 70 - exact BT.2020CL decoding

- BT.2020CL now decodes per spec (closed form, per
  colour-science/BT.2020): R'/B' = Y' + chroma * coef with
  sign-dependent coefficients (1.7184/0.9936 for Cr,
  1.9404/1.5816 for Cb), inverse OETF per channel, G from the
  linear luma equation. Replaces the BT.2020-matrix
  approximation from Update 66.
- Verified via screencopy: limited CL bytes (198,140,137) for
  linear BT.2020 (0.30,0.15,0.45) under PQ capture as
  (165,100,183) vs expected (164,101,183) - within 1 LSB.
  ICTCP and baseline cases re-verified unchanged.
- All color-representation encodings are now handled exactly
  (ICTCP-HLG remains unreachable via the protocol, see
  Update 69). Stripped size unchanged (754,920 B, -Oz).

## Update 71 - rounded window corners

- New scene-buffer corner radius rendered in the GLES2 pass:
  corner_radius option on wlr_render_texture_options (wyowm
  extension field in the vendored header), SDF rounded-rect
  alpha mask (1px smoothstep AA) in all five texture shaders,
  forced premultiplied blending when radius > 0 so edges blend
  against the background. Pixman fallback ignores radius.
  Scene hit-testing rejects points in the corner cutouts
  (same SDF).
- view.c: replaced the dead dlsym() lookups for a wlroots
  scene corner-radius API that does not exist upstream with a
  direct wyo_scene_buffer_set_corner_radius() call.
  Border rects already shrink by the radius (pre-existing).
- Config: general.corner_radius (already existed, default 0).
- Verified via screencopy with corner_radius=24: corner
  pixels show background, arc boundary exact (outside (14,14)
  = bg, inside (20,20) = window color), edge centers and
  center full color; window pixel count 59,444 of 60,000.
  Radius 0 baseline remains pixel-exact (60000 px).

## Update 72 -fno-plt adopted (measured)

- Manual A/B: -Oz stripped 750,872 B (single-shot) vs
  -Oz -fno-plt 738,448 B (-12,424 B; PLT/GOT overhead across
  hundreds of libc/wayland calls). CM protocol exact, RSS /
  lazy-Xwayland harness pass, frame timing 0.235 ms single run
  (within the host-load noise band of the -Oz runs).
  UMK CFLAGS gained -fno-plt.

## Update 73 - soak, multi-output smoke, size variants measured

- Soak (animated client, 45 s, 3,240 frames, 3 client
  kill/relaunch cycles): WM RSS flat at 78,208 KB throughout,
  frame timing stable 0.186 ms avg. No leak growth detected.
- Multi-output smoke (2 headless outputs): both outputs live,
  Wayland and X11 windows map, lazy Xwayland unaffected.
- Size variants on top of -Oz -fno-plt (manual builds):
  --gc-sections 742,544 B and -fwhole-program 742,544 B vs
  742,488 B shipped - noise-level, not adopted.
- Remaining unverifiable-from-sandbox items: real-session DRM
  comfort and physical tablet behavior (user/hardware), Vulkan
  renderer and X11 backend (absent by design).

## Update 74 -z noseparate-code adopted (measured)

- UMK stripped size 742,488 -> 738,392 B (-4,096 B) by merging
  the R and R-X LOAD segments (removes inter-segment page
  padding). Tradeoff: rodata pages become executable-mapped
  (segment-level W^X separation lost; pages remain non-writable
  and RELRO unaffected). Accepted for a non-setuid desktop
  binary in exchange for the size; revert is one LDFLAGS flag.

## Update 75 - layer configure ack leniency + configure dedup

- Symptom (real session): bar client (vult) disconnected with
  "zwlr_layer_surface_v1#24: error 0: wrong configure serial: 5".
  Reproduced in sandbox with a layer client that acks a serial,
  then acks it again late (render-loop style acks): our ack
  handler pruned the serial on first ack and posted a fatal
  error on the duplicate.
- Fix: ack handler ignores serials already superseded by a
  newer ack (serial <= pending.configure_serial); truly unknown
  serials on a never-configured surface still error.
- wyo_layer_surface_configure now deduplicates same-size
  configures (pending acked size or last sent configure),
  cutting configure/ack churn from arrange.
- Verified: layer test modes 0/1/2 all survive (previously
  mode 1 disconnected); strict build clean.

## Update 76 - scanout radius guard; crash marker handler

- Direct scanout now rejected for buffers with corner_radius>0
  (scanout would present square corners).
- main.c installs a fatal-signal handler (SIGSEGV/SIGABRT/SIGBUS/
  SIGILL/SIGFPE) that writes a "wyoWM: FATAL signal N" marker
  plus backtrace addresses to stderr before re-raising, so a
  crash is distinguishable from a clean quit in /tmp/wyowm.log
  even with ulimit -c 0.
- Context: 2026-12-13 real-session report - bar client died from
  a layer configure-serial protocol error (fixed in Update 75)
  and the compositor died around a Super+Q (exec kitty) press
  with no core (ulimit -c 0) and no shutdown lines in the log.
  Not reproduced in sandbox with real kitty x2 + corner_radius
  + blur rule (headless); suspects are DRM/scanout-specific
  paths. The marker above makes the next occurrence diagnosable
  from the log alone.

## Update 77 - crash handler stack scan

- The fatal-signal handler in main.c now also emits the faulting
  RIP, the executable text range, and a stack scan (words
  pointing into the binary's text, as base-relative offsets).
  Our -fno-unwind-tables build defeats backtrace() unwinding
  (only the handler frame survives), so offsets are resolved
  offline with addr2line against an unstripped UMK build of
  the same source. Verified by SIGABRT injection in sandbox.
- Context: 2026-12-14 real session crashed with SIGABRT
  ("wyoWM: FATAL signal 6", single frame +0x61ead = handler)
  shortly after a kitty window mapped and a 1920x1080 FBO was
  created during HDMI swapchain testing; no glibc/assert message
  in the log. Abort site identity is the open question the
  stack scan will answer on the next occurrence.

## Update 78 - themed cursor invisible: GBM allocator misuse

- Symptom (real session): no cursor at all, no errors logged.
  Root cause: input_cursor_image_to_buffer() created cursor
  buffers with the GBM server allocator and then wrote pixels
  via begin_data_ptr_access, which GBM buffers do not support
  (upstream design: data-ptr access returns false) - so every
  themed-cursor buffer creation failed silently and no cursor
  image was ever set, on either the hardware or software path.
- Fix: cursor image buffers now come from a dedicated shm
  allocator (wyo_shm_allocator_create), which supports CPU
  mapping; XRGB8888 fallback forces the padding byte opaque.
  This also fixes the XWayland cursor (same helper).
- Verified in sandbox (headless, WLR_NO_HARDWARE_CURSORS=1):
  screencopy after a debug-click at (640,360) now contains the
  cursor (40 near-white pixels + black outline at the tip)
  where previously there were none.

## Update 79 - SIGABRT on kitty launch: uninitialized scene-buffer color defaults

- Symptom (real session, reproduced twice): SIGABRT shortly after
  kitty mapped its first dmabuf buffers. Stack-scan offsets
  resolved (byte-identical local build, addr2line) to
  wyo_color_primaries_from_named's abort() via scene_entry_render.
- Root cause: Update 63/64's CT forwarding made scene_entry_render
  call wyo_color_primaries_from_named(scene_buffer->primaries),
  which aborts on anything but SRGB(1)/BT2020(2). But
  wyo_scene_buffer_create left primaries (and transfer_function)
  at the calloc zero, and the enums have no zero value. Directly
  created buffers (wallpaper, wallpaper fade, closing snapshot)
  that never passed a surface commit rendered with primaries=0.
  Upstream initializes these defaults in its create function; the
  port dropped them.
- Fix: create() initializes primaries=SRGB, transfer_function=
  GAMMA22 (matching the surface-commit defaults). Both CM
  converters, the named-primaries converter, and later the
  representation/from-wlr converters now fall back to
  sRGB/GAMMA22/IDENTITY/FULL instead of abort() on unset or
  out-of-range values (values are client-supplied).
- An earlier DF=1 theory (f49c345) was wrong: no std instruction
  exists in any loaded library and no DF warning ever fired in
  the user log; the first crash's pending-resolution abort frame
  was this same frame hitting the next uninitialized-default
  abort downstream. The pending-resolution fallback and DF
  guard from f49c345 remain as cheap belt-and-suspenders.
- Verified: sandbox (headless, real kitty x3) clean, 0 FATAL;
  user confirmed on the real DRM session ('it works').

## Update 80 - layer-shell ack/reset vs GLFW (vult)

- Symptom: vult (GLFW bar) disconnected at startup with
  'wrong configure serial: 4', then (after ack leniency) with
  'layer_surface has never been configured'.
- Root causes: (1) a sent configure pruned by a surface reset
  before the client acked looked bogus; (2) GLFW commits a
  no-buffer surface twice during setup, and our role commit
  treated the post-ack no-buffer commit as an unmap, resetting
  the just-acked configure before the first buffer commit.
- Fix: track last sent serial per surface and ignore acks at or
  below it (only future serials remain fatal); only reset layer
  state after the surface was actually mapped (was_mapped).
- Verified in sandbox with the real vult binary: stays alive,
  no serial/configured errors.

## Update 81 - DRM log macro ignored its level argument

- wlr_drm_conn_log(_errno) were macros that discarded the verb
  argument and always fprintf'd, including WLR_DEBUG atomic
  TEST_ONLY failure lines (671 in one short session log, plus
  per-frame stderr writes). Macros now print only ERROR/INFO,
  matching upstream verbosity semantics.

## Update 82 - DEFUNCT togglefloating investigation (no bug found)

- Win+V (togglefloating) appeared to close kitty on the real
  session. Sandbox tests (WYO_WS_DEBUG IPC 'togfloat' hook)
  with a shm test window and real kitty, with and without
  animation durations: tiled->floating->tiled clean, client
  alive throughout. Log analysis of the real session showed
  the kitty *process* survived (second window remained); only
  the first window closed. view_close now logs its caller
  path (keybind / foreign-toplevel / generic) with the app id
  so any recurrence is attributable from /tmp/wyowm.log.

## Update 83 - blur backdrop cache + scanout test negative cache

- render_with_blur re-rendered the backdrop scene and ran the
  full blur chain every frame (3 fullscreen passes). Now the
  sharp backdrop + blurred textures are cached per output,
  keyed by a hash of blur rects/radius/size and invalidated by
  damage outside the blur rects; frames damaging only the
  blurred window skip backdrop+blur entirely.
- scene_entry_try_direct_scanout issued an atomic TEST commit
  per frame; on amdgpu/DP-1 the same buffer fails EINVAL every
  frame. The failing (buffer, dst box, output size) key is now
  cached per scene output and re-tests skipped until it changes.
- Size experiments measured and rejected (byte-identical
  results): -fno-semantic-interposition, -falign-*=1.
  Later: -fvisibility=hidden stripped 742,488 B (larger than
  738,392 baseline, 0 defined dynamic symbols either way);
  PGO (-fprofile-generate/-use trained on the sandbox anim
  workload) stripped 742,472 B with WM CPU identical within
  jiffy noise over 2000-frame runs (710/720 ms vs 710/760 ms
  baseline). Both rejected; do not retry.
- A/B frame-latency measurement of the blur cache (sandbox,
  headless on radeonsi render node, animating shm client under
  a blur rule, 300 frame-callback commits): pre-cache
  (635425c) 2472.8/2471.2/2456.6 ms; cache build
  2505.5/2438.7 ms (instrumented run 2444.9 ms, cache
  150 hits / 1 miss over 151 blur calls). Distributions fully
  overlap (~8.2 ms/frame both): the blur chain costs <0.1 ms
  per frame at 1280x720 on this GPU, so the cache's gain is
  unmeasurable here; kept as it removes two fullscreen passes
  in principle at 1080p with no correctness change.
- Startup (sandbox, warm): 77-87 ms exec->socket-ready.

## Update 84 - rounded corners: concentric radius, blur overlay mask, border corner patches

- Content corner radius is now config radius minus border width
  (concentric with the border strips' outer radius); previously
  identical radii left a stepped notch at every corner.
- The blur composite overlay was drawn square-cornered (no
  corner_radius option), peeking past the arc; it now uses the
  content radius.
- Border strips are inset by the radius along each edge,
  leaving square holes at corners; four corner patch rects
  (radius x radius, border color, below content in z-order)
  fill them - only the part outside the content arc is visible,
  bounded by the arc itself.

## Update 85 - rounded corners done right: backdrop rect + opaque-region inset

- Update 84's square corner patches protruded past the outer arc
  as tiny square nubs at the tips (user screenshot). Also, pixel
  analysis showed the border ring missing along diagonals.
- Root cause of the missing ring: scene_node_opaque_region
  returned the content's full rectangle, so the visibility pass
  subtracted that rect from everything below - including the
  corner areas where the rounded content is transparent. The
  earlier "cut-out squares" were this same mechanism.
- Fix: opaque region is inset by the corner radius for rounded
  buffers and rects (both opaque and alpha-region paths).
- Corner patches removed. Instead each view has one rounded
  backdrop rect (full window+border box, outer radius,
  concentric with the content arc) behind the content; rect
  rendering gained corner_radius support (pass options field,
  quad shader SDF mask, premultiplied blending; pixman ignores
  it). Only the ring outside the content arc is visible, bounded
  by a true arc on both sides.
- Verified in sandbox screencopy (radius 20, red border):
  diagonal ring now renders as a smooth AA band on all corners,
  background outside the outer arc, no square tips.

- Follow-up: the blur-path scene renderer (render_scene_tree)
  never set corner_radius on rect/texture options, so with a
  blur rule active both the backdrop and the content rendered
  square-cornered (square tip at radius 8, verified by
  screencopy A/B blur on/off). Both branches now forward
  corner_radius * scale; blur-on capture is pixel-identical
  in the corner to blur-off.

- Follow-up: the solid backdrop showed through transparent
  clients (e.g. kitty with background opacity for blur) as a
  window-wide green wash that changed with focus. The backdrop
  is now a ring: quad shader subtracts the inner rounded box
  (inset = border width, inner radius = content radius), via
  new inner_inset/inner_radius rect options threaded through
  scene_entry_render and render_scene_tree. Verified with a
  transparent (alpha 0x80) sandbox client, blur on and off:
  window center shows client-over-background, ring unchanged.

## Update 86 - X11 popup menus (Ardour) never dismiss

- Symptom: X11 menus opened as floating bordered windows and
  never closed; cascades accumulated.
- Reproduced in sandbox with a minimal xcb client (main window
  + override-redirect popup with POPUP_MENU type and pointer
  grab): clicking the client's own main window never reached
  the popup. Two faults: the synthetic dismiss click in
  handle_cursor_button only fired when the click landed on a
  non-Xwayland surface, but the main window is Xwayland too;
  and popup tracking required a menu window type, missing
  transient OR popups without one.
- Fix: synthetic press+release is delivered to the tracked
  popup whenever the click is not on the popup surface itself;
  tracking now covers override-redirect windows that are menus
  or transient (xwayland_surface_is_popup). With a real X grab
  held by the popup, Xwayland's DIX also redirects the actual
  click to the grab window; verified both paths dismiss.
- Popup views no longer get borders/backdrop ring.

## Update 87 - foreign/xdg/Xwayland minimize actually implemented

- The foreign-toplevel protocol advertised set_minimized and
  emitted request_minimize, but View never listened: bars'
  minimize buttons were dead. Same for xdg_toplevel
  set_minimized and Xwayland _NET_WM_STATE_HIDDEN.
- Added View.minimized + view_set_minimized(): hides the
  root node, transfers focus to another visible view,
  restores on activate/unminimize, respects workspace
  show/hide, refuses focus while minimized, and syncs the
  MINIMIZED state bit to foreign clients. Listeners wired
  for all three protocols with matching removals.
- Verified in sandbox with a foreign-toplevel client:
  set_minimized hides the window (screencopy all-background),
  activate restores it; state events track both transitions.

## Update 88 - focus switches workspace (foreign activate / xdg activation)

- Bar/taskbar clicks on windows on hidden workspaces were
  no-ops: server_focus_view nulled views whose output is NULL
  (hidden workspace) without switching. Same for
  xdg_activation requests.
- server_focus_view now switches to the view's workspace
  (via its last output) before focusing; xdg-activation also
  unminimizes. Verified in sandbox: foreign activate of a
  kitty window on ws2 while on ws1 switches to ws2 and shows
  kitty (IPC workspaces active=2, screencopy changed).

## Update 89 - fullscreen entry/exit refreshes border state

- view_toggle_fullscreen never called view_update_border, so
  border strips/backdrop stayed enabled (at stale geometry)
  in fullscreen until some animation tick happened to
  refresh them. Visible as red strips inside fullscreen
  X11 windows.
- Both branches now call view_update_border explicitly.
  Verified with an X11 client sending _NET_WM_STATE
  FULLSCREEN ADD/REMOVE and with foreign-toplevel
  set/unset_fullscreen: 0 border pixels in fullscreen,
  border restored after.

## Update 90 - X11 sticky/above/below requests handled

- request_sticky, request_above and request_below were
  emitted by the XWayland layer but had no View listeners
  (same dead-signal pattern as minimize in Update 87).
- Sticky now mirrors the existing window-rule sticky action
  (float, leave workspace/layout) and unsticky rejoins the
  active workspace floating. Above/below raise/lower the
  root node in its tree.
- Verified with an X11 client sending _NET_WM_STATE
  HIDDEN/STICKY client messages: hidden capture is
  all-background; sticky window remains visible after
  switching to another workspace. 0 FATAL.

## Update 91 - X11 skip-taskbar/skip-pager hide from foreign list

- _NET_WM_STATE_SKIP_TASKBAR/SKIP_PAPER requests were emitted
  but unhandled: such windows (tooltips, helpers, some dialogs)
  still appeared in foreign-toplevel lists/bars.
- view_foreign_create now skips views whose xsurface has
  either flag; request_skip_taskbar/request_skip_pager
  listeners destroy/recreate the handle on change (with a
  state re-sync on recreate).
- Verified in sandbox: X11 client with two windows, one with
  SKIP_TASKBAR set pre-map - foreign client lists only the
  normal window.

## Update 91 - X11 demands-attention pulses the border

- _NET_WM_STATE_DEMANDS_ATTENTION was emitted but unhandled.
  Now the view pulses its border toward red (350 ms swing
  driven by border_blend) until focused or the request is
  withdrawn; focusing clears it.
- Verified in sandbox: X11 client with 3 windows demands
  attention on an unfocused one - screencopy catches 5288
  red-ish border pixels at pulse peak (0 at trough).
- request_shaded remains intentionally unhandled: wyo has
  no titlebar/shading model.

## Update 92 - xdg show_window_menu activates the window

- request_show_window_menu was emitted but unhandled.
  wyo has no window-menu UI, so the handler activates the
  window (unminimizing first) - the useful core response.
- Verified in sandbox: two-window xdg client sends
  show_window_menu on the unfocused window; focused-border
  color centroid moves to it. 0 FATAL.

## Update 93 - property-driven _NET_WM_STATE changes emit signals

- read_surface_net_wm_state (property path: associate reads
  and PropertyNotify) set flags silently, while only the
  client-message path emitted request_* signals. State set
  before map therefore raced with view listeners: e.g.
  skip-taskbar windows intermittently appeared in foreign
  lists depending on read/notify timing (found by flaky
  sandbox test), and pre-map fullscreen was dropped.
- The property path now snapshots flags and emits the same
  request_* signals on change as the client-message path;
  handle_xwayland_map also applies pre-map fullscreen.
- Verified: skip-taskbar absent in 3/3 runs (was flaky),
  fullscreen/hidden/sticky message paths unchanged. 0 FATAL.

- Follow-up: read_surface_net_wm_state only ever set flags
  (except fullscreen, which it reset). Clearing the
  _NET_WM_STATE property therefore never cleared
  minimized/sticky/skip/etc. All flags now reset from the
  property on each read (it is authoritative; the
  client-message path writes it back via
  xsurface_set_net_wm_state). Verified: pre-map HIDDEN
  property hides the window and clearing the property
  restores it; message-driven FS/hidden/sticky unchanged.

## Update 94 - socket-early broke nested wayland backend (startup failure)

- Regression from Update socket-early (b953e0c): creating the
  listening socket before backend init also setenv'd
  WAYLAND_DISPLAY to our own socket. Nested launches then
  had backend autocreate connect the wayland backend to
  OUR socket (loop not running yet) instead of the parent
  compositor - wyo died at startup ("unable to lock
  wayland-0.lock ... Creating wayland backend" then exit).
- Fix: create the socket early but only setenv
  WAYLAND_DISPLAY in server_run, after autocreate.
- Verified in sandbox nested test (outer headless wyo ->
  inner wyo with WLR_BACKENDS=wayland): inner creates
  wayland-1, connects to outer globals, serves clients.

## Update 95 - blur ABOVE pass repainted back windows' outlines

- User screenshot: a back floating window's border line was
  visible ON TOP of the front window's opaque content.
- Root cause: render_scene_tree's ABOVE/ABOVE_NOBLUR passes
  (redrawing non-blurred surfaces above the blur composite)
  drew ALL rects unconditionally, including blurred back
  windows' border strips/backdrop - painting them over front
  blurred contents drawn in the ONLY pass. Additionally the
  backdrop ring was not in the blur-border registry at all.
- Fix: ABOVE modes skip registered blur borders (drawn in
  ONLY), and collect_blur_rects now also registers
  border_backdrop so the ring is treated as a border rect
  in every pass.
- Verified in sandbox (two overlapping floating blurred
  windows): back border pixel inside front window goes from
  solid (255,0,0) to blended (161,17,68); corner/kitty
  captures unchanged. 0 FATAL.

## Update 96 - primary selection + idle inhibit enabled; virtual keyboard ported

- zwlr_primary_selection_device_manager_v1 and
  zwp_idle_inhibit_manager_v1 globals were created with
  `if (false)` (implementations existed in-tree): Wayland
  clients had no primary-selection device (middle-click
  paste broken) and no idle-inhibit. Both enabled.
- zwp_virtual_keyboard_v1 was not ported at all (header only).
  Ported from wlroots types/virtual-keyboard-v1: manager,
  keymap via memfd+xkb, key/modifiers forwarding, seat
  destroy handling; generated protocol bindings added to
  src/. Server creates the manager and feeds new virtual
  keyboards through the normal keyboard_create path.
- Seat focus tracking fixes found while testing headless:
  view_focus now enters the focused surface even when no
  keyboard device exists yet (empty keycodes), and
  wyo_seat_set_keyboard re-enters the focused surface when
  a keyboard appears - without these, hotplugged/virtual
  keyboards never delivered events to already-focused
  windows (and primary-selection delivery needs the same
  focus tracking).
- Verified in sandbox: both globals advertised; X11 PRIMARY
  owner -> bridge -> focused Wayland client offer ->
  receive returns the text; virtual keyboard client sends
  keymap + a/A keys and its window receives them with
  correct keysyms. 0 FATAL.

## Update 97 - virtual pointer protocol ported

- zwlr_virtual_pointer_v1 was header-only. Ported from
  wlroots types/virtual-pointer-v1 (manager, motion via
  cursor warp+process_cursor, motion_absolute via output
  layout extents, button via the cursor button handler,
  axis accumulated until frame), generated bindings added
  to src/. New pointers feed the normal backend new_input
  path so cursor attach works like physical devices.
- Verified in sandbox: client warps to (640,360), clicks
  BTN_LEFT, scrolls axis 15 - its window receives
  enter/button/axis with correct coordinates. 0 FATAL.

## Update 98 - ext-data-control protocol ported

- ext_data_control_manager_v1 was header-only: clipboard
  managers (cliphist-style daemons) had no privileged
  selection interface. Ported from wlroots
  types/ext_data_control_v1: manager/device/source/offer,
  selection + primary-selection forwarding through the
  existing seat data-device machinery.
- data_offer_create generalized into an inner constructor
  parameterized by interface/impl/send callbacks so both
  wl_data_offer and ext_data_control_offer resources share
  the same wyo_data_offer lifecycle; data_offer_from_resource
  accepts either interface. Primary selection from control
  clients uses a wrapper primary source forwarding send to
  the ext source (the two source structs are layout-
  incompatible; an early cast crashed the compositor).
- Verified in sandbox: control client sets selection +
  primary; second control client receives both offers and
  reads back ctrl-hello / prim-hello. 0 FATAL.

## Update 99 - ext-idle-notify protocol ported

- ext_idle_notifier_v1 was header-only: idle daemons
  (swayidle-style) had no way to know when the user went
  idle. Ported from wlroots types/idle_notify_v1: per-
  notification timers, inhibitor-aware (get_idle_notification)
  and input-only (get_input_idle_notification) variants,
  activity hooks in process_cursor/handle_key/touch.
- Verified in sandbox: notifications fire idled at the
  configured 1.2s, a virtual-keyboard key sends resumed,
  then idles again after another timeout. 0 FATAL.

## Update 100 - input-method <-> text-input bridge; TI enter on create

- wyo_input_method_manager_v2_create was never called and
  nothing bridged IM to text-input: IM clients (fcitx/IBus)
  could not connect at all. Manager now created at init.
- Bridge (compositor-side, as in wlroots examples): focus/
  enable changes drive IM activate/deactivate + surrounding
  text + content type + done; IM commits forward
  delete/commit/preedit to the focused text input; IM
  keyboard grabs take over the seat keyboard (keymap/repeat/
  modifiers forwarded). Popup surfaces are not positioned
  by the compositor (candidate windows need a follow-up).
- Also fixed: text input created while its surface already
  has keyboard focus never received `enter` (apps creating
  the object on demand). Get_text_input now sends enter for
  an already-focused client surface.
- Verified in sandbox: app enables TI with surrounding
  "hello" -> IM activates with surroundings; IM preedit
  "ka" + delete + commit "HELLO" arrive at the app.
  Clean shutdown, 0 FATAL.

## Update 101 - IM popup surfaces positioned at the text cursor

- zwp_input_popup_surface_v2 surfaces (candidate windows)
  were mapped by the protocol layer but never placed in the
  scene, so they were invisible. The bridge now creates a
  subsurface tree for each popup under the focused text
  input's view, positioned at its cursor rectangle (clamped
  to the view), following cursor moves and focus changes.
- Verified in sandbox: app with cursor rect (50,30,10,20)
  -> IM popup (120x60 magenta) renders at (58,58) in
  screencopy. 0 FATAL.

## Update 102 - output power management protocol ported

- zwlr_output_power_manager_v1 was header-only: idle
  daemons could not blank outputs. Ported from wlroots
  types/output_power_management_v1 (manager, per-output
  power objects, mode_changed sync from output commits);
  generated bindings added to src/. The compositor applies
  set_mode via the normal output enabled-state commit
  (which drives DPMS off/on in the DRM backend).
- Verified in sandbox: get_output_power reports mode=1,
  set OFF -> mode_changed(0), set ON -> mode_changed(1),
  output survives. 0 FATAL.

## Update 103 - keyboard shortcuts inhibit protocol ported

- zwp_keyboard_shortcuts_inhibit_manager_v1 was header-only:
  guests/remote desktops could not suppress compositor
  keybindings. Ported from wlroots (manager, per-surface
  inhibitors with focus-tracked active/inactive events,
  already_inhibited protocol error); wyoWM honors every
  inhibitor, and handle_key skips keybind dispatch while
  the focused surface inhibits.
- Verified in sandbox: inhibitor active -> Super+Q reaches
  the window and the configured exec keybind does not run;
  after destroying the inhibitor the same keys execute the
  keybind. 0 FATAL.

## Update 104 - content-type protocol ported

- wp_content_type_manager_v1 was header-only. Games/video
  clients can now tag surfaces (photo/video/game); the
  compositor query API wlr_surface_get_content_type_v1
  returns the stored type per surface (entries keyed by
  surface, duplicate get raises already_constructed per
  protocol). Advisory for now - no backend behavior keyed
  on it yet.
- Verified in sandbox: bind manager, get object for a
  window surface, set GAME, destroy cleanly. 0 FATAL.

## Update 105 - ext-session-lock-v1 protocol ported

- Full session lock: manager/lock/surface protocol objects
  (generated bindings in-tree), configure/ack state machine,
  lock surfaces rendered in a topmost lock_tree above all
  normal content, keyboard focus forced to the lock surface.
- While locked: keybinds and workspace switching are inert,
  normal views cannot take focus; unlock only via
  unlock_and_destroy. If the locker client dies without
  unlocking, the session STAYS locked (blank outputs) and a
  new locker can take over, per protocol.
- Two porting bugs fixed along the way: lock destroy must not
  wl_resource_destroy() child surfaces during client teardown
  (libwayland is mid-walk; detach + emit destroy instead), and
  ring (border backdrop) rects must report only their frame as
  opaque in scene_node_opaque_region - reporting the full box
  made the background-cull pass skip the ring's transparent
  centre, leaving stale pixels after unlock (and on any
  repaint where nothing below covered the centre).
  Teardown now damages via wyo_scene_output_damage_whole()
  (ring + pending_commit_damage), not the ring alone.
- Verified in sandbox: lock -> LOCKED_EVENT -> fullscreen
  lock surface pixels -> virtual-keyboard key delivered to
  lock surface (keybinds suppressed) -> unlock_and_destroy
  -> FINISHED_EVENT, normal window restored with 0 stale
  magenta pixels, 0 FATAL. Corner/anim regression spot-checks
  clean, timing at parity (2447 ms/300 anim frames).

## Update 106 - ext-foreign-toplevel-list, xdg-toplevel-tag, xdg-system-bell ported

- ext_foreign_toplevel_list_v1: read-only toplevel list for
  panels/taskbars (toplevel/identifier/title/app_id/done,
  closed on destroy, finished on stop). Per-view handle created
  and synced alongside the existing wlr-foreign-toplevel
  handle; identifier is the stable view pointer. Bind-time
  enumeration and live-create both verified in sandbox.
- xdg_toplevel_tag_manager_v1: set_toplevel_tag/description
  stored on the wyo xdg toplevel (new tag/description fields +
  set_tag/set_description signals), tag manager events emitted.
- xdg_system_bell_v1: ring request emits the ring event; wyoWM
  has no sound server, so the bell's window gets the existing
  demands-attention border pulse instead.
- Verified in sandbox: ext-list client receives
  toplevel+identifier+title+app_id+done for a real window
  (both bind orders), stop -> finished; tag/bell client sets
  tag+description and rings (server log confirms), 0 FATAL.

## Update 107 - xdg-dialog-v1 ported

- xdg_wm_dialog_v1 manager + per-toplevel xdg_dialog_v1
  (already_used error on second get for the same toplevel,
  set_modal/unset_modal toggle + set_modal signal).
- wyoWM policy: modal dialog's scene node is raised to the top
  of its parent. Dialog storage hangs off the wyo xdg toplevel;
  freed via the resource destroy callback (single free path -
  touching the dialog after wl_resource_destroy in the toplevel
  destroy listener was a use-after-free caught in testing).
- Verified in sandbox: get + set_modal + unset_modal round-trip,
  second get raises already_used (client disconnects with
  protocol error), clean teardown, 0 FATAL. ext-list/tag/bell
  regression re-run clean.

## Update 108 - ext-image-copy-capture-v1 ported (shm negotiation)

- ext_output_image_capture_source_manager_v1 +
  ext_image_copy_capture_manager_v1/session/frame: create source
  for an output, create session (buffer_size + shm_format + done),
  create frame, attach_buffer, damage_buffer, capture; replies
  transform/damage/presentation_time/ready, or failed with reason
  (unknown/buffer_constraints/stopped). paint_cursors option locks
  software cursors during capture like screencopy overlay.
- Shm-only negotiation for now: dmabuf_device/dmabuf_format events
  are not sent (clients fall back to shm, same readback path as the
  verified screencopy). Pointer cursor sessions are inert objects.
  Copy reuses screencopy's texture readback on the next output
  commit with a buffer.
- This is the protocol xdg-desktop-portal-wlr uses for screencast
  (browser/Zoom/Discord screen share).
- Verified in sandbox: session negotiation events, frame capture
  of a real window (captured pixels match window color, transform/
  damage/presentation_time/ready received), 0 FATAL.

## Update 109 - wp_pointer_warp_v1 ported

- warp_pointer(surface, pointer, x, y, serial): validated via the
  seat serial ringset and pointer focus, surface-local point
  converted through the scene graph (buffer node position, src_box
  offset, dst/buffer scaling), out-of-bounds/unmapped rejected,
  applied with wyo_cursor_warp + process_cursor.
- Verified in sandbox: virtual-pointer enter (serial captured),
  warp to surface (30,40) -> motion event exactly at 30.0,40.0,
  0 FATAL.

## Update 110 - ext-background-effect-v1 ported + transient configure fix + capture fixes

- ext_background_effect_manager_v1: capabilities(blur) on bind,
  get_background_effect (background_effect_exists error),
  set_blur_region double-buffered state on the wyo surface,
  applied on next commit. Region feeds the existing blur
  pipeline (radius 16, strength 1.0 when no config rule matches);
  a process-wide counter gates the blur path when no config
  rules exist. Removing the effect clears the pending region.
  Sandbox: checkerboard parent + translucent transient child
  with blur on its left half - contrast clearly reduced on the
  blurred side vs the sharp side in captures.
- REAL BUG FIXED (xdg): transient toplevels never received their
  initial configure - the only scheduling paths skipped
  transients, so spec-compliant dialog clients that wait for the
  first configure before drawing hung forever (view stayed
  unmapped, ws=-1). handle_commit now schedules the initial
  configure for transients too when !configured.
- Copy-capture hardening (found via real grim):
  * damage rects are clipped to the buffer instead of rejected
    (grim sends INT_MAX "whole frame" rects; was protocol error)
  * capture sources are refcounted: sessions take a ref, so
    destroying the source object right after create_session
    (what grim/xdpw do) no longer leaves sessions dangling.
- Verified: real grim captures a frame through copy-capture,
  transient child maps + configures, bg-effect blur visible,
  0 FATAL.

## Update 111 - liquid-glass blur mode + quarter-res classic blur + idle memory hygiene

- Config: `general.blur_mode = classic|liquid` (global default,
  classic) and per-rule 4th field
  (`blur = app_id:kitty, 12, 1.0, liquid`; `glass` alias).
  Per-rule mode defaults to inherit, so either key may come first.
- Liquid: blurred backdrop sampled with inward edge refraction
  (rim-weighted UV pull) plus a soft specular rim, strength-
  composited per rect inside the blur pass. Classic path unchanged
  except storage (below). Default remains classic: no visual change
  unless opted in.
- Classic blur storage: quarter-res (w/4 x h/4) blurred buffer +
  proportional sampling in the caller, instead of a second
  full-res buffer. The overlay is low-frequency; this cuts the
  per-output blur scratch from 2 full-res buffers to ~1.06.
  Liquid keeps its full-res buffer (refraction needs detail).
- Memory hygiene: a 10s event-loop timer releases idle (>10s)
  per-output blur scratch (buffers + cached texture views,
  reallocated lazily) and runs malloc_trim(0) at most every 60s.
  Host RSS barely moves (scratch is GPU-backed); VRAM drops.
- Sandbox-verified: classic and liquid captures are distinct and
  stable across two frames (center pixel and patch stdev differ),
  blur initializes cleanly (vertex/fragment precision matched via
  a dedicated liquid vertex shader), 0 FATAL, grim works.
- Measured live PSS on the real session: ~36 MiB total, of which
  heap 14.5 MiB private-dirty (live Mesa/driver state), anon 4.7,
  shared-clean Mesa/LLVM libraries ~54 MiB RSS (PSS ~8). The
  ~93 MiB RSS figure is mostly shared library pages, not wyoWM
  private memory.

## Update 112 - GdkPixbuf loaded lazily (wallpaper only)

- wallpaper.c no longer links libgdk_pixbuf/libglib/libgio/
  libgobject: the ~9 symbols it needs are dlsym'd from
  libgdk_pixbuf-2.0.so.0 on first wallpaper load (RTLD_LAZY).
  The handle is intentionally never dlclose'd (GObject types are
  process-global). GError is treated as opaque except its
  documented leading message field.
- UMK: gdk-pixbuf-2.0 removed from PKG_MODULES (link); headers
  still requested at build time via pkg-config --cflags only
  (wallpaper.c includes them transitively through server.h).
- Effect: sessions without a wallpaper never map the GLib stack
  at all. Sandbox-verified both ways: no-wallpaper_maps shows no
  gdk/glib/gio mappings; with-wallpaper maps them on first load
  and the wallpaper renders (capture differs, 0 FATAL).
- Stripped size unchanged (813,144 B); 0 undefined wlr_* symbols.

## Update 113 - liquid blur actually composited (bugfix)

- Bug: render_with_blur skipped drawing liquid rects from the
  blurred texture, but blur_apply_rects only wrote them into the
  FBO - so liquid windows showed the SHARP backdrop (fully
  transparent look), no blur at all.
- Fix: the liquid shader now bakes strength-mix + refraction +
  rim into the blurred FBO, and the caller draws liquid rects at
  full alpha like classic rects (no double-blend). Mixed
  classic+liquid frames: classic rects in the liquid path get a
  plain mix (rim=0 gate via new u_rim uniform) so every drawn
  rect's FBO content is correct.
- Verified in sandbox with a checkerboard behind a fully
  transparent window: full strength - classic avg step 2.21,
  liquid 1.92 (both blurred; broken liquid was 33.1). Half
  strength: classic oscillates 61<->194, liquid 81<->174 (softer).
  Rim luminance slightly higher for liquid near edges. 0 FATAL.

## Update 114 - code audit: NULL-strdup hardening + per-frame alloc removal

Full-tree audit (extra-warning sweep, ASan+UBSan sandbox runs,
dead-code scan, clone comparison). Most scan hits were noise
(conversion warnings in ported wlroots code; 173 "dead" public
API functions that are intentional wlroots surface). Real fixes:

- NULL-strdup hardening: ext-foreign-list title/app_id/identifier
  now copy-then-swap (OOM keeps the old value; never sends NULL
  to libwayland, which aborts). Same for output name/description
  (plus guards at all three send sites) and cursor xcursor_name
  (previously leaked the old name on every set).
- Per-frame allocation removal: render_direct/render_with_blur
  allocated+freed FrameTextureList/FrameSurfaceList arrays every
  frame (up to 3-4 passes x 60fps). Now reused per-output scratch
  arrays (freed in render_output_cleanup).
- Region helpers (scale/transform/expand/rotated_bounds, called
  from damage paths every frame): stack scratch for <=16 rects,
  heap only above that.
- Verified: ASan+UBSan builds clean in sandbox for classic and
  liquid blur (0 reports, grim works, windows map); release build
  on main tree passes startup/map/grim/idle-CPU smoke. Stripped
  size unchanged (813,144 B); 0 undefined wlr_* symbols.

## Update 115 - liquid blur Y-flip fix + dead helper removal

- Liquid glass sampled the backdrop with un-flipped V:
  texture V is bottom-up (GL FBO origin) while blur rects use
  top-down output coords, and only the viewport/scissor were
  flipped. Result: liquid blur contents mirrored vertically
  (up/down reversed) on real windows. The uv_rect base V is now
  1-(y+h)/H. Also strengthened the look slightly: inward pull
  (was outward), directional specular rim, mild saturation lift.
- Removed 7 unreferenced, headerless internal helpers found by
  the audit dead-scan (chroma-location converter, egl_create_with_context,
  libinput device-handle getters, keysym pointer helpers,
  matrix_project_box, ~170 lines). LTO had already dropped them
  from the binary (size unchanged); source hygiene only. The
  occ=1 wlroots-API names with vendored headers stay by design.
- Verified in sandbox: asymmetric gradient behind a transparent
  liquid window now keeps red on top / blue below (matching
  classic); checkerboard blur strength comparable classic vs
  liquid; clean build, 0 FATAL.

## Update 116 - liquid glass: real SDF refraction, correct bend direction

- Replaced the fake "rim pull" with a rounded-rect SDF lens:
  sample the blurred backdrop displaced along the SDF edge
  normal, weight growing toward the border (glass-slab bevel),
  centre unshifted. Per-channel normal offsets add chromatic
  dispersion; directional specular lights the bevel.
- Direction measured, not guessed (stripe probe, ground truth
  from the sharp backdrop): +k bent stripes ~20px toward the
  window centre; -k bends them away (~30px at full strength,
  now 0.018 = ~18px, subtle). The away-from-centre bend is both
  the Apple look and the correct drag feel (contents lag the
  edge, never lead it - the "blur moves opposite" symptom).
- Coordinate note: v_uv is already up-positive (viewport origin
  bottom-left); an earlier Y-flip of the normal double-flipped
  the displacement and is removed. Base-V flip (whole-image
  mirror) from Update 115 stands.
- Verified: gradient orientation unchanged (red top/blue
  bottom); stripe bend direction correct vs sharp/classic
  references; clean build; stripped 817,240 B; 0 FATAL.

## Update 117 - liquid glass: bevel weight was inverted (diamond facets, counter-moving blur)

Root cause of the "ruby/diamond" look and "blur moves opposite
on Y": the bevel weight was clamp(-d/bevel), i.e. FULL effect in
the window centre and zero at the border - backwards. The whole
window was displaced along the SDF gradient field (whose Y flips
sign across the midline and whose gradient is discontinuous
along the diagonals), stamped with specular facets (the visible
X/diamond pattern) and a 0.006-UV (~12px) chromatic split plus a
1.08 saturation boost (the "ruby").

Fix:
- Weight is now clamp(1 + d/bevel, 0, 1): 0 in the flat centre
  (backdrop registered exactly like classic blur), 1 only in a
  16px band at the border.
- Displacement is pixel-based (6px max at border, converted per
  axis to UV), chromatic split ~1px, specular capped at +0.05
  in the band only, saturation boost removed.
- SDF corner radius now comes from config (corner_radius minus
  border width, plumbed through BlurRect) instead of a hardcoded
  24px; included in the blur cache hash.

Sandbox measurement (stripe probe, stripes 6px inside both
bevels, ground truth = sharp + classic):
- Centre stripes: liquid == classic pixel-identical position
  (362 vs 362) - no centre displacement, no Y swap.
- Top bevel stripe: liquid 123 vs classic 129 (6px outward,
  toward the edge).
- Bottom bevel stripe: pushed outward past the edge (only its
  blurred tail visible inside the rect; classic centred 593.6).
- Sign: negative (inward sample at edge) bends features away
  from centre symmetrically top and bottom. No Y flip anywhere:
  v_uv and texture V are both up-positive.
- Captures show clean blurred stripes, no diamond facets, no
  rainbow fringing. 0 FATAL, clean build.

Note: a synthetic case (floating parent window exactly
overlapped by its transient child) shows no blur in either mode;
verified identical on the previous commit (858843a) - pre-existing,
not from this change, left for a separate investigation.
