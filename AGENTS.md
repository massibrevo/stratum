# Repository instructions

- Keep runtime code in C++20 with standard-library facilities. Add dependencies only with a documented need.
- Keep the CLI on the public API. Storage must remain independent of ingestion, SQL, and execution.
- Preserve table invariants and explicit ownership. Update tests and documentation when behavior changes.
- Use the `dev` preset with warnings as errors for normal validation. Run affected sanitizer presets when testing lifetime or numeric changes.
- Keep large generated datasets out of Git. Record only measured performance and include the reproduction configuration.
- Follow the scope in `docs/roadmap.md`. Discuss new milestones and public capabilities before expanding the implementation.
