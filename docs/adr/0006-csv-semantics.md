# ADR-0006: Define strict headered CSV ingestion

Status: Accepted

Date: 2026-12-01

## Context

CSV dialects differ in record separators, null conventions, quoting, and inference. A loader needs predictable rules and helpful errors across platforms.

## Decision

Require a unique header and a consistent record width. Support quoted fields, doubled quotes, LF and CRLF, and an optional final record terminator. Use explicit ordered types with text as the default. Preserve text bytes and reject malformed typed fields.

## Alternatives

Sampling for type inference would reduce CLI arguments and introduce sample-dependent behavior. Coercion or row skipping would reduce ingestion failures and could hide bad data.

## Consequences

The same input and schema provide the same field interpretation. A single invalid row stops the load. Text handling supports quoted multiline fields without imposing Unicode normalization.

## Future considerations

Evaluate optional dialects, null policies, and rejected-record reporting once the behavior can remain explicit.
