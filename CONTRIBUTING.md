# Contributing to Stratum

Open an issue for a bug or a proposed change. Include the Stratum version, OS, compiler, reproduction command, and a small synthetic fixture when applicable. Discuss significant public API or format changes before implementing them.

1. Configure and build with `cmake --preset dev -DSTRATUM_WARNINGS_AS_ERRORS=ON` and `cmake --build --preset dev`.
2. Run `ctest --preset dev`. Add focused unit coverage for invariants and integration coverage for observable workflows.
3. Keep the patch focused and update the docs when behavior changes.
4. Format C++ files with `clang-format -i`. Check the repository's tracked C++ sources with the command below.

```sh
git ls-files -z '*.cpp' '*.hpp' | xargs -0 clang-format --dry-run --Werror
cmake --preset dev -DSTRATUM_CLANG_TIDY=ON
cmake --build --preset dev
```

Use clang-format 20 for consistent output. When diagnosing an issue, the Debug presets preserve symbols for LLDB or GDB. Run the independent sanitizer presets with `cmake --preset asan`, `cmake --build --preset asan`, and `ctest --preset asan`. Repeat with `ubsan`. ThreadSanitizer belongs to the future parallel milestone.

Write source, comments, docs, and GitHub artifacts in English. Describe ownership and failure semantics when introducing an interface. Include repeatable measurement details with changes that claim performance effects. Keep generated datasets out of Git.
