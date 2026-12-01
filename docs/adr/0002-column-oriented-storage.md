# ADR-0002: Use typed column vectors

Status: Accepted

Date: 2026-12-01

## Context

The initial storage layer needs to preserve types and support contiguous single-column traversal.

## Decision

Use one standard vector per column. A variant holds the active vector. A table owns its ordered schema and validates buffer count, types, and lengths before publishing them.

## Alternatives

Row structs would make all fields of a row adjacent. Shared byte buffers with offsets would give more control over string storage and require more layout and lifetime code.

## Consequences

Column spans require no copies. Accessing a full row traverses multiple buffers. The layout grows in memory with the dataset.

## Future considerations

Measure record batches, pooled strings, and validity bitmaps before changing the layout.
