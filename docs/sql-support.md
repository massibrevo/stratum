# SQL support

Stratum v0.1.0 exposes no SQL grammar or query command. The CLI supports `--version`, `inspect`, and `preview`. Use the [native C++ API](getting-started.md) for typed data access.

Milestone 2 adds operators through C++. Milestone 3 plans a documented subset of `SELECT` with projection, filtering, limits, and basic aggregates. This page will define the accepted grammar when tests cover that interface.
