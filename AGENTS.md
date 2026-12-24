# Working in this repository

- Native Artemis Engine runtime (`artemis-mac`), embeddable `artemis::core` library, and macOS porting scripts; 《HENPRI》 is the primary verified reference title.
- Read [CONTRIBUTING.md](CONTRIBUTING.md) for build/test commands and [docs/engine-maintenance.md](docs/engine-maintenance.md) before changing engine internals.
- Keep fixes general across Artemis titles without regressing 《HENPRI》 behavior, Android (`libartemis.so` / JNI / `FileProvider`), or `artemis::core` embedding (`find_package`, `add_subdirectory`, `examples/embed/`).
- Add C++ regression tests under `tests/` (`tests/CMakeLists.txt`) and synthetic Python tests under `tools/` (run with `PYTHONDONTWRITEBYTECODE=1`).
- Never commit commercial game assets, `.pfs` archives, scripts, icons, dialogue text, executables, or personal saves to the repository; use synthetic fixtures in tests.
