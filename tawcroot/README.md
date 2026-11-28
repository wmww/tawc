tawcroot — fast rootless chroot via systrap

Layout:
- `src/`, `include/`              — production C sources (no libc, freestanding)
- `tests/{unit,hosted,handler,integration}/` — cleat-orchestrated test suite
- `tests/testhost/`               — sources for the test-driving twin binary
- `Makefile`                      — the build, for host or an Android ABI
- `build.sh`                      — build driver (NDK lookup, jniLibs staging)
- `test.sh`                       — runs the cleat orchestrator on the host, or
                                    cross-builds and pushes the orchestrator +
                                    tawcroot + testhost + fixtures to a device
                                    and runs it there (`--device`)
- `perf/`                         — micro-benchmark harness comparing backends
- `ando/`                         — guest client for the compositor's exec
                                    broker (static bionic, runs as a guest
                                    under the loader; see ../notes/ando.md)

Design + plan: ../notes/tawcroot/README.md
