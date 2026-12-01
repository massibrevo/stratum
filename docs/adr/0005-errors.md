# ADR-0005: Use typed exceptions at public boundaries

Status: Accepted

Date: 2026-12-01

## Context

File, schema, and access errors can arise at different stages. Callers need an actionable message and a machine-readable classification.

## Decision

Throw `stratum::Error` with an `ErrorCode` for expected engine errors. Use deterministic destruction for temporary buffers and let standard resource exceptions propagate. Translate failures at the CLI boundary.

## Alternatives

A custom result type would make error returns explicit and require a project-specific C++20 result abstraction. Returning an empty value would lose the distinction between failures and valid empty tables.

## Consequences

Public operations either produce complete values or report a failure. Callers who handle expected errors can catch one type. Error text may evolve and callers can branch on the code.

## Future considerations

Review the policy at embedding interfaces that forbid exceptions or require translation across an ABI boundary.
