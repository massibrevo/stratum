# ADR-0003: Keep runtime dependencies to the standard library

Status: Accepted

Date: 2026-12-01

## Context

The engine must work offline and its storage and parsing mechanisms are part of the learning scope.

## Decision

Implement storage and CSV ingestion with the C++ standard library. Pin GoogleTest and Google Benchmark by version and archive checksum in opt-in development presets.

## Alternatives

External CSV or columnar libraries would accelerate feature delivery and obscure code the project intends to study. Maintaining an in-house test or timing framework would consume time outside the engine's learning goals.

## Consequences

A core build avoids dependency downloads. Maintainers own parser compatibility and correctness. Development dependencies can be supplied from verified local archives.

## Future considerations

Evaluate libraries for well-delimited needs such as interoperability or established file formats.
