# ADR-0007: Commit persistent tables as independent snapshots

Status: Accepted

Date: 2026-12-01

## Context

The database needs persistent state, nullable typed columns, and a way to reject a failed statement before changing the current table.

## Decision

Store one versioned columnar file per table in a marked database directory. Hold a directory lock across a write, build and validate the replacement independently, and rename a closed staging file over its predecessor. Keep metadata before payloads so schema inspection and simple row counts can skip the data.

## Alternatives

An append-only log would make small writes cheaper and require replay and recovery rules. A single database file would simplify backup and require a page allocator as soon as tables can grow or be removed.

## Consequences

Each statement that changes a table publishes one replacement. Point updates rewrite the table. Readers opening individual tables can use existing snapshots while another process writes. The format has structural checks and uses whole-file replacement without a write-ahead log.

## Future considerations

Measure incremental updates and design recovery, snapshot isolation, and checksums before promising stronger durability.
