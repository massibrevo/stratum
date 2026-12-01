# SQL reference

Stratum accepts one statement at a time, with an optional trailing semicolon. SQL keywords and unquoted identifiers use ASCII case folding. Use double quotes for exact column names and single quotes for strings. Double the matching quote to embed it. Both `--` line comments and non-nested `/* ... */` comments are accepted. Persistent table names use lowercase ASCII letters, digits, or underscores, must start with a letter or underscore, and may be up to 63 bytes.

## SELECT

```sql
SELECT [DISTINCT] expression [AS alias], ...
[FROM table [AS alias]
    [INNER JOIN | LEFT [OUTER] JOIN] table [AS alias] ON predicate ...]
[WHERE predicate]
[GROUP BY expression, ...]
[HAVING predicate]
[ORDER BY expression [ASC | DESC] [NULLS FIRST | NULLS LAST], ...]
[LIMIT nonnegative_integer] [OFFSET nonnegative_integer];
```

`*` and `alias.*` expand in schema order. Bare `JOIN` means inner join. A left join emits NULLs for an unmatched right side. Simple cross-source equality joins build a hash index on the right. Other join conditions use nested loops. Use qualified column names when more than one source contains the same name.

`GROUP BY` takes expressions, and `HAVING` filters groups. Projection expressions must refer to group expressions, aggregates, or constants. `ORDER BY` can reference an output alias or a 1-based output column position. With `SELECT DISTINCT`, order keys must appear in the projection. Sort ties preserve traversal order. NULLs sort last by default in both directions. Use `ORDER BY` when the order is a requirement.

`EXPLAIN SELECT ...` returns the physical execution steps without running relational operators. Binding may read data to resolve table schemas. A plain `COUNT(*)` from one table uses the table header and examines no rows.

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

Statements intentionally have a bounded grammar. CTEs, subqueries, set operators, window functions, dates, keys, secondary indexes, ALTER TABLE, and multi-statement transactions are future work. See the [storage and SQL notes](internals/database.md) for execution limits and persistence semantics.
