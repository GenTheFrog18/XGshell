# XGshell

XGshell is a Linux application for running individual X11 programs on a remote
Linux host over SSH and displaying each program in windows on the local desktop.
The development build uses OpenSSH, a private Xvfb display with Openbox,
raw full images and changed regions, and native Qt windows. Integrated
acceptance, performance qualification and deployment testing remain open.

## Build and test

The foundation needs Linux with glibc 2.34 or newer, a C++17 compiler,
CMake 3.16 or newer, a build generator and the Xlib development headers.
On Debian, the build dependencies are
`build-essential`, `cmake`, `qt6-base-dev`, `libx11-dev`, `libxcomposite-dev`,
`libxdamage-dev`, `libxfixes-dev`, `libxrender-dev`, `libxext-dev` and
`libxtst-dev`. Install `liblz4-dev` to enable optional lossless compression.
Live checks require Xvfb, Openbox and the Qt xcb plugin.
The optional GTK menu fixture uses Python 3 with PyGObject and GTK 3.

From the parent directory of the checkout:

```sh
cmake -S XGshell -B work/build/xgshell-debug -G 'Unix Makefiles' \
    -DCMAKE_CXX_COMPILER=g++ -DCMAKE_BUILD_TYPE=Debug
cmake --build work/build/xgshell-debug --parallel 2
(
    cd work/build/xgshell-debug
    ctest --output-on-failure
)
```

The registry test runs without an X11 display. It checks that a surviving dialog keeps its
identity and managed status after its owner is destroyed. It also checks that
reusing the owner's numeric X11 ID cannot attach the dialog to the replacement
window through an unchanged hint. To rerun this test, add
`-R window_registry_owner_lifecycle` to the CTest command.

## Code entry points

- `src/server_main.cpp` builds as `xgshell-server`. It connects the private
  Xvfb and Openbox session supervisor to the window observer. A live session
  requires Xvfb and Openbox, plus an application to launch.
- `src/main.cpp` builds as `xgshell-s02-observer`, a standalone diagnostic for an
  existing authorized X11 display. Configure with
  `-DXGSHELL_BUILD_DIAGNOSTICS=OFF` to omit it.
- `src/s02/x11_window_observer.cpp` translates X11 observations and events into
  registry operations. `src/s02/window_registry.cpp` owns lifetime IDs, geometry
  versions, transient ownership and managed-window counts. Start at
  `WindowRegistry::destroy` and `WindowRegistry::reconcile` when investigating
  a dialog that behaves incorrectly after its owner closes.

## Private session startup

The foundation server takes an absolute `--runtime-dir` named `xgshell-*`.
Use an owner-only parent for a new directory, or supply an existing directory
owned by your account with mode `0700`. Supply a readable, regular Openbox
configuration with `--wm-config`. It must be owned by you or root, with group
and other write permissions disabled. The server treats that configuration as an
input file and leaves it in place. The `--xauthority` path and any explicit
log paths must be unused direct children of the runtime directory.

The supervisor writes a new mode-`0600` authority file before it starts Xvfb.
Xvfb selects its display number and disables TCP. The supervisor checks the
authenticated display, checks the Openbox selection and window manager
properties, and waits for Openbox to answer an unmapped window's frame-extents
request before launching the application. Shutdown removes only files
created for the session. A directory supplied by the caller is kept.

To test this with real Xvfb and Openbox, configure a separate build with
`-DXGSHELL_TEST_PRIVATE_DISPLAY=ON`, build it, and run
`ctest --output-on-failure -R session_private_display` from that build
directory. Xvfb uses the system X11 socket and lock directories under `/tmp`.
The test starts and stops disposable displays and checks their cleanup.
It also checks how the observer handles real map, resize, minimize, withdrawal
and destroy events. The observer reads the window inventory at startup, then
refreshes windows when X11 events make their records stale. A vanished window
is an expected race. Loss of the X11 connection ends the server session and
triggers cleanup.

## Application processes

The server launches the app in a private process group. Application standard
input reads from `/dev/null`. Output is discarded
by default. For a diagnostic run, `--application-log` captures both output
streams in a private file. Combine it with `--keep-runtime` to inspect the
file after shutdown.

The supervisor keeps the group leader's exit record until it finishes sending
shutdown signals. This keeps the group ID reserved while descendants in that
group finish or are terminated. Apps that start separate process groups or
sessions can leave this cleanup scope. If cleanup cannot be confirmed, the
server reports the error and preserves the runtime files for investigation.

## Wire protocol

The shared `xgshell_protocol` CMake target implements v1 framing and negotiation
without an X11 link dependency. Start in `src/protocol/wire.cpp` for framing and
field validation, and `src/protocol/session_codec.cpp` for handshake and startup
ordering. Run `ctest --output-on-failure -R protocol_wire_v1` from the build
directory to compare both endpoints against the reviewed byte vectors.

The transfer ledger in `src/protocol/transfer.cpp` tracks object reservations,
staging credit, cancellation and final settlement. `SessionCodec::select_chunk`
commits credit for the entire frame and returns a borrowed view. The transport
must finish writing that view before calling `chunk_written` and check for
eligible control work before selecting another media chunk. The receiver copies
chunks directly into already reserved storage or discards them after a cancel.
The consumer must recheck source identity at commit and keep the retained
surface charged until it is released.

Run `ctest --output-on-failure -R protocol_transfer_v1` from the build directory
to exercise these contracts through two codecs in memory. The foundation
executables still use the diagnostic X11 entry points.

## OpenSSH bootstrap

The adapter in `src/s01/ssh_transport.cpp` supervises the installed OpenSSH
client. It checks the effective configuration for a direct, non-PTY connection
with strict verification against local known-hosts files. Routing, identity,
port and authentication settings come from trusted OpenSSH configuration.
Verify the host key or CA before enrolling it. Proxy routes and external host
verification commands need separate verification before they can be enabled.

The only remote command is `/usr/libexec/xgshell-server --stdio-v1`. Application
arguments travel in a binary LAUNCH frame after negotiation. `src/s01/bootstrap.cpp`
implements the standalone bootstrap helper. The stdio server entry uses the
controller in `src/s01/session_controller.cpp` and hands the validated request
to the runtime owner in `src/s01/controlled_stdio.cpp`. The runtime prepares a
private Xvfb display and Openbox configuration, launches the selected executable
with literal arguments, and cleans up its owned processes and files.

Run `ctest --output-on-failure -R ssh_bootstrap` from the build directory for
effective-configuration and local stdio regressions. The test uses installed
OpenSSH and temporary fixture configuration.

## Session deadlines

Each protocol endpoint sends correlated challenges after negotiation. Its
deadline starts when the challenge is queued, so blocked writes cannot extend
the allowance. The protocol loop uses nonblocking I/O. The server's separate
lifecycle owner can stop a readiness probe and clean up the display while the
peer is unresponsive. The installed SSH client's keepalives run independently.

The client controller checks separate bootstrap, display preparation, and
first-content milestones. Only the local presentation owner can report the
first accepted image. The controller also tracks local SSH child cleanup
separately from the remote cleanup outcome in EXIT. A zero managed-window count after startup starts the three-second grace
timer. A returning window cancels it. A minimized window still counts.
The supervisor checks the owned process group when its leader exits, so a
launcher can hand off to a child before the first window appears.

Run `ctest --output-on-failure -R session_controller` from the build directory
for controller checks. With `-DXGSHELL_TEST_PRIVATE_DISPLAY=ON`, the suite also
launches disposable displays and exercises cancellation, silent peers and a
full write socket.

## Local launcher and attachment

Builds now include the `xgshell` client. Use `xgshell --help` for launch syntax.
The launcher starts an independent worker and passes the SSH destination and
literal arguments over a private inherited socket. The worker owns SSH and
publishes a session socket only after local presentation accepts its first
qualifying image. The client requires a local X11 display and the Qt `xcb`
platform plugin. The graphical path presents managed windows, dialogs and typed popups.
A lost update dependency triggers a new full capture on the remote display. Interactive
authentication from the worker remains pending. Use an
already enrolled host key and configured key or authentication agent for
transport tests. The `--debug` flag can display bounded SSH diagnostics.

After a successful detached launch, `xgshell status SESSION_ID` reads status
without taking control. `xgshell attach SESSION_ID` takes the single terminal
attachment. Ctrl+C or loss of that terminal stops the session. The worker checks
the peer UID as well as the socket's ownership and mode. Sockets live under
an owner-only `xgshell` directory inside `XDG_RUNTIME_DIR`, or under
`/tmp/xgshell-UID` if the variable is unset. Failed or stale lookups never
replace or delete an existing path.

Run `ctest --output-on-failure -R local_ipc_worker` from the build directory to
exercise ownership, startup publication, terminal attachment and cleanup.
Positive detach tests use a synthetic presentation event provided only by
the test executable.

## Full-window capture

The server-side `xgshell_capture` library reads eligible S02 surfaces from
their current XComposite backing pixmaps. It rechecks the lifetime and geometry
epoch before returning an owned image. Opaque pixels use packed RGB24. An
alpha-bearing XRender visual uses packed premultiplied RGBA32. Capture prefers
MIT-SHM and falls back to XGetImage. Local allocation limits apply to scratch
storage and to images retained by callers.

The live path starts XDamage tracking before the initial full read. It extracts
and clears accumulated damage before reading its bounding rectangle from the
current backing pixmap. The transfer owner pulls one image at a time, so paint
can accumulate while the previous transfer settles. The Qt owner checks the
generation and sequence before applying each region to its owned backing.

Build dependencies for capture include the X11 Composite, Damage, Fixes, Render
and Xext development libraries. With `-DXGSHELL_TEST_PRIVATE_DISPLAY=ON`, run
`ctest --output-on-failure -R '^capture_'` to verify pixels, stale epochs
and both image-read paths on disposable Xvfb/Openbox displays.

## Native Qt presentation

The `xgshell_presentation` component uses Qt 6 Widgets with the X11 `xcb`
platform plugin. Keep the presentation owner and its widgets on the
`QApplication` thread. Each published lifetime has its own native window and
an owned `QImage` after full content is accepted. The painter preserves the
source aspect ratio inside the local viewport.

Call `prepare` after session identity, window metadata and remote geometry
are known. It issues an immutable permit and charges the padded Qt backing
before media admission. A decoder may hold the permit while preparing the
pixels. Post the completed data to the GUI thread and call `commit` there.
The owner checks the permit, lifetime, epoch, generation, capture serial,
request correlation and image layout before replacing the backing. Only the
first qualifying native window with accepted full content returns a
first-content event. The client worker uses that event to finish launch.
Closing the local window requests cooperative closure from the remote
application when it supports `WM_DELETE_WINDOW`.

Run `ctest --output-on-failure -R '^presentation_'` for presentation tests.
Enable `-DXGSHELL_TEST_PRIVATE_DISPLAY=ON` to include the real `xcb` test
on a disposable Xvfb/Openbox display.


## Following an interaction

Press **Ctrl+Alt+M** in a managed window for the XGshell menu. Choose
**Refresh Image from Remote** or press **Ctrl+Shift+F5**. The title reports
progress. A successful refresh requires a new capture for that window and a
matching request ID at the GUI commit. Resizing requests a new client size
after a short pause. The window manager decides the actual size. Each change
of geometry invalidates old image permits before the next full image.

1. In `src/s04/presentation.cpp`, `SurfaceWidget` maps pointer coordinates
   through the displayed image rectangle. Events outside the image are
   ignored except for ongoing drags and releases.
2. In `src/s01/graphical_worker.cpp`, `send_action` assigns request IDs.
   A release names the original press. Only consecutive unsent motion in
   the same context can be combined. Focus loss requests release of all
   held input.
3. In `src/s01/capture_bridge.cpp`, `DisplaySession` checks the window
   lifetime, geometry version and event context. `DisplayInput` checks
   focus ancestry or the topmost pointer target on the private display,
   then injects through XTest. It retains the actual remote key or button
   until release, even if the original target becomes stale.
4. The display helper sends lifecycle events and images through a local
   packet socket to the server. The client applies full images, regions
   and XFixes cursor shapes on the GUI thread. A popup is a separate
   transient window and may extend beyond its owner.

For a missed click, inspect the viewport, the target lifetime and the
`InputResult` in that order. For a stale image, compare the geometry
epoch and image generation at capture and commit. Avoid logging typed
characters or private application pixels. Keyboard coverage currently
uses matching X11 layouts. Nonmatching layouts, complex input methods,
ambiguous popup ownership and desktop scaling require further testing.

## Compression and media scheduling

When both endpoints advertise LZ4, the server tries independent blocks of
up to 64 KiB before offering a graphics object. It sends raw pixels when
compression would increase the transmitted size or exceed available limits.
A raw-only build can be selected with `-DXGSHELL_ENABLE_LZ4=OFF`. The client
reserves encoded and decoded storage before admitting the offer and verifies
each block's exact decoded length before the GUI can present it.

A sender selects at most one media chunk at a time. Queued control frames
keep their established order. Once a chunk starts, the writer finishes it
before sending another frame. At that boundary the scheduler serves queued
controls before selecting media. Eligible transfers rotate by transfer ID.
The live capture path currently offers one graphics object at a time. Its
capture loop rotates through windows after settlement.

## Host resource budget

Each graphical worker reserves its tracked memory budget before starting SSH
or preparing a private display. Workers under the same Linux user share a
provisional 2 GiB allowance on a host. A colocated client and server count
against the same allowance. A local client reserves 176 MiB and a remote
server reserves 224 MiB, including their media pools and an allowance for
control data. If the budget cannot be acquired, the new session reports a
resource error. Existing sessions retain their reservations.

The owner-private registry uses `/run/user/<uid>/xgshell-quota/quota`, with
`/tmp/xgshell-<uid>/quota` as the fallback if the user runtime directory is
absent. Linux releases byte-range locks when the last descriptor closes,
including on process exit. The capture helper holds the server lease while
it owns charged pixels. Keep the registry file in place while sessions may
be active. The allowance governs XGshell's tracked allocations. Inspect host
PSS and CPU separately for the application, Xvfb, SSH and desktop dependencies.
