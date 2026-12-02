# SQL reference

Stratum accepts one statement at a time, with an optional trailing semicolon. SQL keywords and unquoted identifiers use ASCII case folding. Use double quotes for exact column names and single quotes for strings. Double the matching quote to embed it. Both `--` line comments and non-nested `/* ... */` comments are accepted. Persistent table names use lowercase ASCII letters, digits, or underscores, must start with a letter or underscore, and may be up to 63 bytes.

## SELECT

```sql
[WITH cte_name [(column, ...)] AS (select), ...]
SELECT [DISTINCT] expression [AS alias], ...
[FROM source
    [INNER JOIN | LEFT [OUTER] JOIN] source ON predicate ...]
[WHERE predicate]
[GROUP BY expression, ...]
[HAVING predicate]
[ORDER BY expression [ASC | DESC] [NULLS FIRST | NULLS LAST], ...]
[LIMIT nonnegative_integer] [OFFSET nonnegative_integer];
```

A source is a table or CTE name followed by an optional alias, or `(select) [AS] alias`.

`*` and `alias.*` expand in schema order. Bare `JOIN` means inner join. A left join emits NULLs for an unmatched right side. Simple cross-source equality joins build a hash index on the right. Other join conditions use nested loops. Use qualified column names when more than one source contains the same name.

`GROUP BY` takes expressions, and `HAVING` filters groups. Projection expressions must refer to group expressions, aggregates, or constants. `ORDER BY` can reference an output alias or a 1-based output column position. With `SELECT DISTINCT`, order keys must appear in the projection. Sort ties preserve traversal order. NULLs sort last by default in both directions. Use `ORDER BY` when the order is a requirement.

`EXPLAIN SELECT ...` and `EXPLAIN WITH ... SELECT ...` return the physical execution steps. Binding reads persistent schemas from headers, and EXPLAIN skips column payloads and relational operators. A plain `COUNT(*)` from a stored table uses the table header and examines zero rows.

### Common table expressions and derived tables

```sql
WITH totals (country, revenue) AS (
    SELECT country, SUM(amount) FROM orders GROUP BY country
)
SELECT country, revenue FROM totals WHERE revenue > 1000 ORDER BY revenue DESC;

SELECT ranked.country, ranked.revenue
FROM (
    SELECT country, SUM(amount) AS revenue FROM orders GROUP BY country
) AS ranked
ORDER BY ranked.revenue DESC;
```

CTEs are local to the statement. A definition can refer to an earlier CTE in the same `WITH` block. CTE references take precedence over persistent tables with the same name. An explicit CTE column list must match its SELECT width. A referenced CTE is materialized in memory once per statement and shared across its uses. Derived tables also materialize in memory. A derived table requires an alias.

## Expressions and values

| Feature | Syntax or behavior |
| --- | --- |
| Types | `INT64`, `DOUBLE`, `BOOLEAN`, and `TEXT`. Aliases include `INT`, `INTEGER`, `BIGINT`, `REAL`, `FLOAT`, `BOOL`, `STRING`, and `VARCHAR`. |
| Math | `+`, `-`, `*`, `/`, and integer `%`. Integer division truncates toward zero. Integer overflow, zero division, and non-finite floating-point results produce errors. Mixed numeric arithmetic uses double precision. |
| Comparisons | `=`, `!=`, `<>`, `<`, `<=`, `>`, `>=`, `IS [NOT] NULL`, `[NOT] BETWEEN`, `[NOT] IN`, and `[NOT] LIKE`. |
| Logic | `AND`, `OR`, and `NOT` use three-valued logic. Conditions retain rows or groups only on TRUE. |
| Text | `\|\|` concatenates strings. `LIKE` uses `%` for any number of bytes and `_` for exactly one byte. Matching is case-sensitive. `LOWER` and `UPPER` fold ASCII characters. `LENGTH` counts bytes. |
| Scalars | `ABS`, `COALESCE`, searched `CASE WHEN ... THEN ... [ELSE ...] END`, and `CAST(expression AS type)`. |
| Aggregates | `COUNT(*)`, `COUNT(x)`, `SUM`, `AVG`, `MIN`, and `MAX`. Expression aggregates accept `DISTINCT` and ignore NULLs. A global aggregate over no matches returns one row. COUNT returns zero and the other aggregates return NULL. |

Ordinary binary comparisons with a NULL operand yield NULL. IN and BETWEEN combine comparisons under three-valued logic. NULL values share a single key for grouping and DISTINCT. Mixed INT64/DOUBLE comparisons compare the represented values without rounding the integer to double first. `CAST` checks conversions and reports invalid values. A double cast to INT64 truncates toward zero within range. Text-to-Boolean accepts `true`, `false`, `1`, and `0`. Numeric-to-Boolean accepts zero and one. Strings are byte sequences. The semantics for three-valued predicates follow common SQL conventions. [SQL logical operators](https://www.postgresql.org/docs/18/functions-logical.html)

## Catalog and changes

```sql
CREATE TABLE IF NOT EXISTS accounts (id INT64 NOT NULL, owner TEXT, credit DOUBLE);
INSERT INTO accounts (id, owner) VALUES (1, 'Ada'), (2, 'Lin');
UPDATE accounts SET credit = 120.5 WHERE id = 1;
CREATE TABLE credited AS SELECT id, owner FROM accounts WHERE credit IS NOT NULL;
INSERT INTO credited SELECT id, owner FROM accounts WHERE id = 2;
DELETE FROM accounts WHERE id = 2;
DESCRIBE accounts;
SHOW TABLES;
DROP TABLE IF EXISTS credited;
```

Columns are nullable unless marked `NOT NULL`. Omitted INSERT columns receive NULL. Assignment accepts the declared type and permits INT64 to DOUBLE promotion. Other conversions require CAST. UPDATE assignments read the original row. CREATE TABLE AS SELECT takes names and types from the result. Add aliases for duplicate output names. A result column whose values are all NULL and whose type cannot be inferred becomes TEXT.

`CREATE TABLE ... AS WITH ... SELECT ...` and `INSERT INTO ... WITH ... SELECT ...` accept the same SELECT syntax. Use `--max-scan-rows N` to stop a statement when it exceeds its row-visit budget. This includes rows visited in nested SELECTs and join processing. Exceeding the budget leaves pending table changes uncommitted.

Use `--max-memory-bytes N` to bound major SELECT buffers and `--max-temp-bytes N` to cap live scratch space. A temporary limit of zero disables disk-backed execution. `--temp-dir PATH` selects the filesystem for scratch. `ORDER BY` and equality hash joins can use disk under a memory limit. Use `--threads N` to opt into parallel single-table filtered `COUNT(*)` on block tables. The JSON metrics include `blocksSkipped`, `spillBytesWritten`, and `scanWorkers`.

Recursive CTEs, scalar and correlated subqueries, set operators, window functions, date types, secondary indexes, ALTER TABLE, and multi-statement transactions are future work. For execution limits and persistence semantics, see [database internals](internals/database.md).
