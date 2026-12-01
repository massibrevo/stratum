# CSV ingestion and input contract

## Input rules

- The delimiter is a comma. The first logical record is a required header with nonempty, unique, case-sensitive names. The header alone is a valid zero-row table. An empty file is an error.
- An explicit schema must match every header name in file order. Without a schema, every column is text. Each data record must have exactly the header's field count.
- Fields can be unquoted or double-quoted. Quoting must start at the first byte of a field. A doubled quote inside a quoted field decodes to one quote. A closing quote must be followed by a delimiter, record terminator, or end of file.
- LF and CRLF end records. The last record can omit the terminator. CR and LF inside quoted fields are preserved byte for byte. Bare CR outside quotes is an error. Blank records are parsed as one empty field and undergo ordinary field-count checks.
- Empty fields become empty strings in a text column and cause an error in a typed numeric or Boolean column. Strings are byte sequences. The reader performs no UTF-8 validation, normalization, or whitespace trimming.
- A leading UTF-8 BOM, alternate delimiters, comments, backslash escaping, NULL markers, and locale-specific number formats are outside the format. In a text column, tokens such as `NULL` remain ordinary text.

| Type | Conversion |
| --- | --- |
| `int64` | Decimal digits with an optional leading sign. Partial parses and values outside the signed 64-bit range produce errors. |
| `double` | Finite decimal values, including optional sign, decimal point, and exponent. Values round to binary double precision. Overflow, underflow to zero from a nonzero mantissa, NaN, infinity, and hexadecimal syntax produce errors. Finite representable subnormals and signed zero are accepted. |
| `bool` | Exactly `true`, `false`, `1`, or `0`. |
| `string` | Decoded field bytes, including empty strings and any preserved whitespace. |

Double conversion follows the compiler's standard-library implementation with the classic locale. Decimal money values can be rounded in binary. Use an integer count of minor units when exact arithmetic is required.

## Database import

`Database::import_csv` adds inference without changing `Engine::load_csv`. It considers the entire column and infers Boolean from `true` and `false`, INT64 from integral fields, and DOUBLE from finite decimals or safe mixed numeric values. Inferred numeric or Boolean columns turn decoded empty fields into SQL NULL. Text columns preserve empty fields, and an all-empty column remains text. Leading-zero integers and mixed numbers that would lose integer precision stay text. Date-like strings stay text. Explicit typed schemas retain strict conversion rules. Supply `--text` if exact decoded field spelling is required.

## Implementation and ownership

`Engine::load_csv` owns a binary-mode `std::ifstream` for the duration of a call. Its internal `read_csv` function takes a stream, so unit tests can exercise decoding directly. `CsvRecords::next` consumes bytes in field-start, unquoted, quoted, and after-quote states. The after-quote state distinguishes an escaped quote from a delimiter or a malformed field. The reader validates the header before processing rows and converts fields into one growable vector per column. Completed vectors move into a table. Any malformed input or exception discards the local buffers by normal destruction.

An error includes the source path, logical record number when available, and 1-based field number for field-level failures. The header is record 1. Embedded newlines do not increment the record count.

Reading B bytes takes O(B) parser work, assuming ordinary amortized vector growth and excluding standard-library number conversion costs. Buffered data uses O(B) worst-case space, including the materialized table, plus per-cell and vector metadata. The parser needs additional space proportional to the longest decoded record it holds. The input stream is opened once and the reader makes one pass.

Splitting lines with `getline` would be smaller but would cut valid multiline fields. A two-pass reader could reserve exact capacities at the cost of additional I/O or metadata. The current implementation favors one-pass correctness and straightforward error locations. Future experiments include block reads and storage limits. The format is inspired by the common CSV conventions described in [RFC 4180](https://www.rfc-editor.org/rfc/rfc4180).
