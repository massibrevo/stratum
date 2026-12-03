# Search embeddings with SQL

A vector column stores dense, finite double-precision components. Use a fixed-width column for application embeddings so inserts and updates check the expected size.

## Import and query the sample

In the workbench, use **Import CSV** and choose the [sample embeddings](../datasets/embeddings.csv). Set the table name to `documents` and enter `id:int64,category:string,title:string,embedding:vector(3)` as the column schema. The examples use synthetic vectors.

The CLI imports the same data with an explicit schema.

```sh
stratum import documents datasets/embeddings.csv --db stratum-data \
  --schema 'id:int64,category:string,title:string,embedding:vector(3)'
```

Search by distance while restricting the candidates to one category.

```sql
SELECT id, title, array_cosine_distance(embedding, [1, 0, 0]) AS distance
FROM documents
WHERE category = 'animals' AND embedding IS NOT NULL
ORDER BY distance, id
LIMIT 3;
```

This returns Urban fox, Forest wolf, then Coral ecology. Smaller cosine and Euclidean distances rank first. For similarity or inner product, sort descending. Use a unique secondary sort column for deterministic ties.

Use a ranking window and `QUALIFY` to retrieve the nearest match in each category.

```sql
SELECT category, title,
       ROW_NUMBER() OVER (
           PARTITION BY category
           ORDER BY array_cosine_distance(embedding, [1, 0, 0]), id
       ) AS position
FROM documents
WHERE embedding IS NOT NULL
QUALIFY position = 1
ORDER BY category;
```

## Store and manipulate vectors

```sql
CREATE TABLE knowledge (
    id BIGINT NOT NULL,
    body TEXT NOT NULL,
    embedding VECTOR(3) NOT NULL
);
INSERT INTO knowledge VALUES (1, 'Example document', [1, 0, 0]);
```

`DOUBLE[3]` and `FLOAT[3]` are accepted spellings for a three-dimensional Stratum vector. Both use double-precision storage. `VECTOR` without a dimension permits different widths within the column. A bracket literal, `VECTOR(...)`, or `ARRAY_VALUE(...)` constructs a vector. To import bracketed text, set an explicit CSV schema or use `CAST(text AS VECTOR(3))`. The CLI's JSON output represents vectors as numeric arrays.

Distance operations require equal dimensions. A vector value can be SQL NULL. Individual components must be finite numbers. Cosine operations and normalization return NULL for a zero vector. Maximum width is 16,384 components.

| Function | Result |
| --- | --- |
| `ARRAY_DISTANCE(a, b)` | Euclidean distance. Also `VECTOR_L2_DISTANCE`. |
| `ARRAY_COSINE_DISTANCE(a, b)` | One minus the cosine similarity. Also `VECTOR_COSINE_DISTANCE`. |
| `ARRAY_COSINE_SIMILARITY(a, b)` | Cosine similarity. Also `VECTOR_COSINE_SIMILARITY`. |
| `ARRAY_INNER_PRODUCT(a, b)` | Dot product. Also `VECTOR_DOT`. |
| `ARRAY_NEGATIVE_INNER_PRODUCT(a, b)` | Negative dot product. |
| `VECTOR_DIMS(a)` | Number of components. |
| `VECTOR_NORMALIZE(a)` | Vector scaled to unit length. |

## Storage and scale

Stratum ranks candidates by exact distance after applying the SQL filter. An ordered `LIMIT` keeps a bounded set of the best candidates when it fits the query budget. Work grows with the rows scored and the vector dimensions. Supply the embeddings from your application or model.

Vector columns are stored in the same checksummed blocks as other Stratum data. Verify and back them up with the standard tools. A reader needs a vector-aware Stratum build to open a table with a vector column. Existing scalar tables remain readable. [Backup and migration guide](storage-recovery.md)

## Use an IVF index

Build an index on a fixed-width vector column in a persistent table. An IVF index assigns vectors to lists based on cluster centers. At search time, Stratum selects the closest lists and scores their rows using the original vectors. The index stores centers and row identifiers. The accepted metrics are `cosine` and `l2`. [The Faiss library paper](https://arxiv.org/abs/2401.08281)

```sql
CREATE INDEX documents_cos ON documents USING IVF (embedding)
WITH (lists=2, metric='cosine');
```

```sql
SELECT id, title, array_cosine_distance(embedding, [1, 0, 0]) AS distance
FROM documents
WHERE category = 'animals'
ORDER BY distance, id
LIMIT 3
APPROXIMATE USING INDEX documents_cos PROBES 1;
```

The first order key must be cosine distance or Euclidean distance in ascending order, or cosine similarity in descending order. Use the indexed column and a constant vector of the same dimensions. Cosine index queries require a nonzero query vector. The query accepts one stored table and a positive LIMIT. Filters apply to the selected candidates, so a selective filter can return fewer than LIMIT rows. Partial probes skip NULL embeddings and, for cosine, zero vectors. Omit the approximate clause or request all lists for exact search.

Choose between 1 and 128 lists and a probe count between one and the list count. More probes usually improve recall and increase work. Latency and disk reads depend on list balance and the physical placement of candidates. The workbench shows the candidate count, and `EXPLAIN` shows how many lists a query requests. [Reproducible benchmarks](performance.md#v040-persistent-vector-search)

### Keep the index current

`INSERT` and CSV appends preserve the existing index. While `SHOW INDEXES` reports `append_pending`, a partial-probe query scores eligible appended rows directly in addition to its IVF candidates. SQL filters apply to both groups. The Workbench reports how many appended rows it visited.

```sql
REFRESH INDEX documents_cos;
```

Refresh reads and assigns only appended embeddings to the existing lists, then copies the existing posting lists into the replacement sidecar. It returns the number of new postings. Refreshing a ready index is a no-op. Build and refresh hold the writer lock and publish the checksummed sidecar atomically, so readers can continue using their open snapshots.

A table rewrite, such as a matching `UPDATE`, `DELETE`, or table replacement, makes the index stale. Use `CREATE OR REPLACE INDEX` to rebuild it. A full rebuild also retrains the cluster centers, which can help if the embedding distribution has shifted. Verified backups include the table data. Recreate derived indexes after restoring a backup. `stratum verify` checks index metadata and posting lists in the live database.
