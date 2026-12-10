# Working in this repository

- This repository is a clean-room **Artemis Engine native runtime and macOS porting toolkit**, with **《HENPRI》** as its 100%-verified flagship reference title.
- Read [CONTRIBUTING.md](CONTRIBUTING.md) for build/test instructions and [docs/engine-maintenance.md](docs/engine-maintenance.md) before changing engine code.
- Design improvements for general Artemis Engine portability across titles while keeping zero regressions on 《HENPRI》 parity and preserving existing Android (`libartemis.so` / JNI / `FileProvider`) and `artemis::core` embedding interfaces (`find_package`, `add_subdirectory`, `examples/embed/`).
- Put C++ regression tests in `tests/` (registered in `tests/CMakeLists.txt`) and pure-synthetic Python toolkit tests in `tools/` (run with `PYTHONDONTWRITEBYTECODE=1`, also registered in `tests/CMakeLists.txt` and CI).
- **Strict clean-room policy**: NEVER commit or include commercial game files, `.pfs` archives, scripts, icons, copyrighted dialogue/text, executables, or personal saves anywhere in the checkout, tests, or git history. All automated tests must use 100% synthetic fixtures.
