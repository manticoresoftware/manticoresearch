# manticore

Build this directory as a standalone CMake project. It needs a C++17 compiler and nlohmann_json 3.7 or newer. Interactive editing loads LibEdit at runtime. Unit tests also require GoogleTest.

From this directory, with the desired toolchain environment already set, run

```sh
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$HOME/.local"
```

Omit `-DBUILD_TESTING=ON` to build without GoogleTest. For the Jammy cross toolchain, set `CMAKE_TOOLCHAIN_FILE`, `DISTR`, `arch` and `CACHEB` as for the server build. CMake looks for the dependency packages under `$CACHEB/linux-$arch`.

The CLI reads `listen`, `pid_file` and `log` from a plain-text `searchd` section. It does not execute configuration generators. You can connect directly with `manticore -h HOST -P PORT`.

Lifecycle commands and `--version` look for `searchd` beside the CLI, in the configured installation bin directory, then on `PATH`. The two recordings under `tests/` require a disposable Linux test-kit container with both binaries installed side by side, Buddy and LibEdit. The local-mode recording temporarily replaces the container's default server configuration.
