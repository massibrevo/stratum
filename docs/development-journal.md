# Development journal

## 2026-12-01 — Foundations and CSV storage

The initial development session delivered milestones 0 and 1 together. Keeping the library independent of the CLI made the same CSV and typed-column operations available to both native consumers and command-line users.

The CSV reader uses a four-state parser to distinguish closing quotes from doubled quotes and supports multiline fields as logical records. Header order and field widths are checked before a typed row is accepted. Typed buffers move into the table after the complete file passes validation.

Cross-platform numeric tests exposed two standard-library details. Apple's floating-point `from_chars` is unavailable at the macOS 14 deployment target, so the reader uses classic-locale stream extraction. The parser constrains the accepted decimal characters because libc++ can accept hex floats through that stream. Its range handling also preserves a valid subnormal when libc++ reports a range condition.

The first performance baseline covers a full typed CSV load and repeated scans of one contiguous numeric column. See the [benchmark record](performance.md) for the workloads and environment. The next engineering decision is how to represent intermediate C++ operator results while preserving the table's ownership and bounds contracts.

## 2026-12-01 — SQL, persistence, and the workbench

The v0.2.0 implementation added a catalog and a statement pipeline. Binding separates names from execution slots so scans can read known column buffers. Tests cover ambiguous names, three-valued predicates, checked arithmetic, grouped expressions, and rows left unmatched by a join.

The storage format places metadata before column data. DESCRIBE and plain COUNT(*) can verify the header without materializing the table. Mutations build replacements independently of the committed file. The workbench sits on the existing CLI boundary, where its SQL and CSV paths can be tested against a real on-disk database.
