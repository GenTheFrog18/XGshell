# XGshell

XGshell is a Linux application for running individual X11 programs on a remote
Linux host over SSH and displaying each program in windows on the local desktop.
The current foundation covers private X11 session startup, process supervision
and window tracking. SSH transport, pixel capture and local presentation are
planned stages.

## Build and test

The foundation needs a C++17 compiler, CMake 3.16 or newer, a build generator and
the Xlib development headers. On Debian, the build dependencies are
`build-essential`, `cmake` and `libx11-dev`.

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

The test runs without an X11 display. It checks that a surviving dialog keeps its
identity and managed status after its owner is destroyed. It also checks that
reusing the owner's numeric X11 ID cannot attach the dialog to the replacement
window through an unchanged hint. To rerun this test, add
`-R window_registry_owner_lifecycle` to the CTest command.

## Code entry points

- `src/server_main.cpp` builds as `xgshell-server`. It connects the private
  Xvfb and Openbox session supervisor to the window observer. A live session
  requires Xvfb, xauth and Openbox, plus an application to launch.
- `src/main.cpp` builds as `xgshell-s02-observer`, a standalone diagnostic for an
  existing authorized X11 display. Configure with
  `-DXGSHELL_BUILD_DIAGNOSTICS=OFF` to omit it.
- `src/s02/x11_window_observer.cpp` translates X11 observations and events into
  registry operations. `src/s02/window_registry.cpp` owns lifetime IDs, geometry
  versions, transient ownership and managed-window counts. Start at
  `WindowRegistry::destroy` and `WindowRegistry::reconcile` when investigating
  a dialog that behaves incorrectly after its owner closes.
