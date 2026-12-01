# ADR-0008: Keep the workbench optional and local

Status: Accepted

Date: 2026-12-01

## Context

The database needs an easy graphical workflow without adding a browser, cloud, or frontend framework dependency to embedding applications.

## Decision

Bundle a static browser workbench and an optional Python standard-library server. Bind to loopback, validate request origin for changes, and use the compiled CLI with argument arrays for database operations.

## Alternatives

A desktop UI toolkit would add platform packaging and dependencies. A separate service driving a second query implementation would duplicate semantics and tests. A native transport inside the C++ engine would put HTTP concerns on the engine's dependency path.

## Consequences

Terminal, embedded, and browser workflows use the same C++ parser and catalog. The workbench starts a process per request. Browser drafts and history are local to the browser. Results are preview-limited to keep the interface responsive.

## Future considerations

Measure a persistent transport before replacing the process boundary. Remote deployment would need a separate authentication, isolation, and operations design.
