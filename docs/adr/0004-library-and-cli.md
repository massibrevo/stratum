# ADR-0004: Separate the library and CLI

Status: Accepted

Date: 2026-12-01

## Context

C++ consumers need typed data and structured failure handling. Terminal users need argument parsing and formatted output.

## Decision

Expose a stateless `Engine` and owning `Table` through the `stratum::engine` CMake target. Keep CLI flags, formatting, and exit codes in the separate executable.

## Alternatives

Putting everything in a single executable would be simple to build and difficult to embed. Moving presentation into the library would make the terminal format part of the engine contract.

## Consequences

The CLI exercises the same public interface as embedding applications. Library consumers can handle results and failures in their own application.

## Future considerations

Introduce a catalog only when queries need named tables and binding.
