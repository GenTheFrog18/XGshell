# Building and testing

Use a normal user and a private working directory with a trusted parent. Linux x86-64, CMake 3.20+, C++23 expected and byteswap, Ninja and the relevant distro development packages are required. See [target.sh](packaging/target.sh) for exact role-specific dependencies. The client uses Qt Core, Gui, Widgets, OpenGL and OpenGLWidgets. The server uses X11, Composite, Damage, Fixes, Render, Ext and Test. Release packaging requires LZ4, Zstd and libjpeg-turbo. Opus and Pulse load dynamically. SSH setup stays separate.

```sh
cmake --preset client
cmake --build --preset client
cmake --preset server
cmake --build --preset server
cmake --preset release
cmake --build --preset release
```

Use `-DXGSHELL_CLIENT=OFF` for a server-only tree or `-DXGSHELL_SERVER=OFF` for a client-only tree. Legacy XGSHELL_BUILD_CLIENT and XGSHELL_BUILD_SERVER aliases remain. The presets build in sibling directories. Avoid mixing manual and package ownership. From a clean checkout or the release source archive with REVISION, create native artifacts outside the source tree.

```sh
./packaging/build.sh client ../packages
./packaging/build.sh server ../packages
```

The builder uses /usr/bin/g++, generic x86-64, staged CMake install, dpkg-shlibdeps and dpkg-deb or a generated PKGBUILD and makepkg. CMake probes the standard library. GCC 16 diagnoses generated nothrow array allocation branches, so those warnings remain visible but nonfatal in two affected files. Other strict warnings and hardening remain enabled. The package serial defaults to UTC build time. Set XGSHELL_SERIAL to a fresh 14-digit increasing value for a coordinated pair. Never reuse a version for changed bytes.

For tests add both roles' dependencies, Xvfb, Openbox, xauth, dbus-run-session, fonts, the Qt xcb plugin, Mesa and OpenSSH client. Private display tests require a working X11 stack. Use a session bus for the native Qt sanitizer tests.

```sh
for preset in debug asan; do
  cmake --preset "$preset"
  cmake --build --preset "$preset" -j2
  dbus-run-session -- ctest --preset "$preset" --output-on-failure
done
bash tests/installed.sh client "$(git rev-parse HEAD)"
```

Run the last command on a matching client install or substitute server. For isolated benchmarks see [BENCHMARKS.md](BENCHMARKS.md). Keep reports of failures as well as successful retries.
