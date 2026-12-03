# SQL reference

The single-statement API accepts an optional trailing semicolon. Script mode accepts semicolon-delimited statements. SQL keywords and unquoted identifiers use ASCII case folding. Use double quotes for exact column names and single quotes for strings. Double the matching quote to embed it. Both `--` line comments and non-nested `/* ... */` comments are accepted. Persistent table names use lowercase ASCII letters, digits, or underscores, must start with a letter or underscore, and may be up to 63 bytes.

## SELECT

```sql
[WITH cte_name [(column, ...)] AS (select), ...]
SELECT [DISTINCT] expression [AS alias], ...
[FROM source
    [INNER JOIN | LEFT [OUTER] JOIN | RIGHT [OUTER] JOIN | FULL [OUTER] JOIN]
        source ON predicate ...]
[WHERE predicate]
[GROUP BY expression, ...]
[HAVING predicate]
[QUALIFY predicate]
[ORDER BY expression [ASC | DESC] [NULLS FIRST | NULLS LAST], ...]
[LIMIT nonnegative_integer] [OFFSET nonnegative_integer]
[APPROXIMATE USING INDEX index_name PROBES positive_integer];
```

A source is a table or CTE name followed by an optional alias, or `(select) [AS] alias`.

`*` and `alias.*` expand in schema order. Bare `JOIN` means inner join. Left and right outer joins preserve their respective sides. A full outer join preserves unmatched rows from both sides with NULLs for the missing columns. `CROSS JOIN source` forms all pairs and takes no predicate. Simple cross-source equality joins build a hash index on the right. Other join conditions use nested loops. Use qualified column names when more than one source contains the same name.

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

### Set operations

`UNION`, `INTERSECT`, and `EXCEPT` combine SELECT results by position. Operands need the same column count. The first operand supplies the result names. Matching types retain their type, and mixed INT64 and DOUBLE columns promote to DOUBLE. Use CAST to choose an explicit common type for other combinations.

The default form eliminates duplicates. `ALL` preserves multiplicity. For intersections, each row appears the smaller of the two counts. For differences, the right count is subtracted from the left count with a minimum of zero. NULL values compare equal for these purposes.

`INTERSECT` binds before `UNION` and `EXCEPT`. Operators of equal precedence associate left to right. Parentheses override precedence and let an operand use its own `ORDER BY`, `LIMIT`, and `OFFSET`. A suffix after the final operand applies to the combined result. Operands and set keys are subject to the statement's SELECT memory budget.

### Expression subqueries

```sql
SELECT customer.id
FROM customers AS customer
WHERE EXISTS (
    SELECT 1 FROM orders AS orders WHERE orders.customer_id = customer.id
);

SELECT id FROM orders WHERE total > (SELECT AVG(total) FROM orders);
SELECT id FROM customers WHERE id IN (SELECT customer_id FROM orders);
```

Use a scalar subquery wherever a SELECT expression is accepted. An empty scalar subquery returns NULL. Multiple rows produce an error, matching DuckDB's default. Scalar and membership subqueries must return one column. `EXISTS` tests whether any row exists, and `IN` and `NOT IN` follow SQL NULL rules. Uncorrelated subqueries run once when first needed. A correlated subquery can reference the immediate outer row and runs for each row that evaluates it. Use direct table sources inside a correlated subquery, and put outer grouping in a derived table before correlating. [DuckDB subquery reference](https://duckdb.org/docs/2.0/sql/expressions/subqueries) · [SQLite expression reference](https://www.sqlite.org/lang_expr.html)

### Window functions

Use `ROW_NUMBER()`, `RANK()`, or `DENSE_RANK()` followed by `OVER (...)` in a SELECT expression or ORDER BY. Window specifications accept optional `PARTITION BY` and `ORDER BY` clauses. The ordering supports ASC, DESC, and explicit NULL placement. Row numbers break ties by input order. RANK gives peers the same number and leaves gaps afterward. DENSE_RANK counts peer groups without gaps.

Use `COUNT(*)`, `COUNT(x)`, `SUM`, `AVG`, `MIN`, `MAX`, `FIRST_VALUE`, or `LAST_VALUE` with `OVER (...)` to evaluate a frame for each output row.

```sql
SELECT store, day, revenue,
       SUM(revenue) OVER (
           PARTITION BY store ORDER BY day
           ROWS BETWEEN 6 PRECEDING AND CURRENT ROW
       ) AS revenue_last_seven_rows,
       COUNT(*) FILTER (WHERE revenue >= 1000) OVER (PARTITION BY store) AS large_sales
FROM sales;
```

With an ordering, the default frame runs from the beginning of the partition through the current row and its peers. Peers share all window sort keys. Without an ordering, the default covers the whole partition. `ROWS` counts individual rows, and `GROUPS` counts peer groups. For both, use nonnegative integer offsets with PRECEDING or FOLLOWING. `RANGE` supports CURRENT ROW and UNBOUNDED boundaries. An omitted end boundary means CURRENT ROW. Empty frames return zero for COUNT and NULL for the other functions. [DuckDB window reference](https://duckdb.org/docs/2.0/sql/functions/window_functions) · [SQLite window reference](https://www.sqlite.org/windowfunctions.html)

Windows run after WHERE, GROUP BY, and HAVING. A query may use grouped aggregates inside a window, such as `SUM(SUM(revenue)) OVER (ORDER BY region)`. `QUALIFY` filters window results before ordering and limits and can reference SELECT aliases. If a name matches an input column and an output alias, it refers to the input column. Window execution buffers inputs and keys and charges aggregate frame indexes against the SELECT memory budget. [QUALIFY clause](https://duckdb.org/docs/current/sql/query_syntax/qualify)

## Expressions and values

| Feature | Syntax or behavior |
| --- | --- |
| Types | `INT64`, `DOUBLE`, `BOOLEAN`, `TEXT`, and `VECTOR`. Numeric, Boolean, and text aliases are accepted. Use `VECTOR(n)`, `FLOAT[n]`, or `DOUBLE[n]` to fix vector width. |
| Math | `+`, `-`, `*`, `/`, and integer `%`. Integer division truncates toward zero. Integer overflow, zero division, and non-finite floating-point results produce errors. Mixed numeric arithmetic uses double precision. |
| Comparisons | `=`, `!=`, `<>`, `<`, `<=`, `>`, `>=`, `IS [NOT] NULL`, `[NOT] BETWEEN`, `[NOT] IN`, and `[NOT] LIKE`. |
| Logic | `AND`, `OR`, and `NOT` use three-valued logic. Conditions retain rows or groups only on TRUE. |
| Text | `\|\|` concatenates strings. `LIKE` uses `%` for any number of bytes and `_` for exactly one byte. Matching is case-sensitive. `LOWER` and `UPPER` fold ASCII characters. `LENGTH` counts bytes. |
| Scalars | `ABS`, `COALESCE`, searched `CASE WHEN ... THEN ... [ELSE ...] END`, and `CAST(expression AS type)`. |
| Aggregates | `COUNT(*)`, `COUNT(x)`, `SUM`, `AVG`, `MIN`, and `MAX`. `FILTER (WHERE predicate)` keeps only input rows where the predicate is TRUE. Expression aggregates ignore NULLs and accept `DISTINCT` outside windows. A global aggregate over no matches returns one row. COUNT returns zero and the other aggregates return NULL. |

Ordinary binary comparisons with a NULL operand yield NULL. IN and BETWEEN combine comparisons under three-valued logic. NULL values share a single key for grouping and DISTINCT. Mixed INT64/DOUBLE comparisons compare the represented values without rounding the integer to double first. `CAST` checks conversions and reports invalid values. A double cast to INT64 truncates toward zero within range. Text-to-Boolean accepts `true`, `false`, `1`, and `0`. Numeric-to-Boolean accepts zero and one. Strings are byte sequences. The semantics for three-valued predicates follow common SQL conventions. [SQL logical operators](https://www.postgresql.org/docs/18/functions-logical.html)

Use brackets to construct a vector, such as `[1, 0, 0]`. `CAST(value AS type)` and `value::type` accept vector types. Use the vector functions for exact similarity search and compare vectors lexicographically in ordinary relational operations. [Vector search guide](vector-search.md)

For indexed retrieval, use `CREATE [OR REPLACE] INDEX name ON table USING IVF (column) WITH (lists=16, metric='cosine')`. Apply the index explicitly with the SELECT suffix shown above. `SHOW INDEXES` reports `ready`, `append_pending`, or `stale`. An `append_pending` index still serves queries, with a scan of rows added since the last build or refresh. `REFRESH INDEX name` adds those rows to the existing lists. `DROP INDEX [IF EXISTS] name` removes the index. [Vector index options and limits](vector-search.md#use-an-ivf-index)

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

Recursive CTEs, numeric RANGE offsets, named windows, date types, secondary indexes, and ALTER TABLE are future work. For execution limits and persistence semantics, see [database internals](internals/database.md).

## Transactions and scripts

```sql
BEGIN;
UPDATE accounts SET credit = credit - 50 WHERE id = 1;
INSERT INTO transfers VALUES (1, 50);
COMMIT;
```

One database handle can run statements between `BEGIN` and either `COMMIT` or `ROLLBACK`. Readers using other handles see the last committed generation. A handle sees its own uncommitted changes. Closing the handle rolls back an open transaction. The CLI runs a script with `stratum sql --script --db PATH < changes.sql`. In the Workbench, run the entire script in one request beginning with `BEGIN`. Script mode returns the last statement's result. A transaction opened by a script must end in that script. A failed or incomplete script rolls back any transaction it opened that is still active.
