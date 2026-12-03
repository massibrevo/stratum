# Back up, verify, and migrate a database

Stratum stores local tables in an indexed block format. A writer stages immutable blocks, synchronizes them to disk, and atomically publishes a new table manifest. A reader keeps the manifest it opened for its query. It can keep using those blocks while an append commits. The old version remains visible if a writer stops before publishing the replacement. The operating system releases the writer lock when the process exits.

## Verify and back up

The examples use the installed CLI. Substitute `build/release/stratum` for a local build.

```sh
stratum verify --db ./stratum-data
stratum backup ./stratum-backup --db ./stratum-data
stratum verify --db ./stratum-backup
stratum sql --db ./stratum-backup 'SHOW TABLES'
```

Backup holds the database writer lock, copies the committed manifests and their referenced blocks, and checks the copy before publishing it. Use a new directory outside the database as the destination. Readers can continue while the backup is made. To restore, open the verified backup as a database or copy it to a new location while it has no writers. Keep backups on separate storage if recovery must survive the loss of the original disk.

The `verify` command checks manifests, every committed column, and the headers and posting lists of persistent IVF indexes. Version 1 and 2 tables use structural validation. Backups contain the table data and schemas. Recreate any IVF indexes on the restored database. [Vector search guide](vector-search.md#use-an-ivf-index)

## Upgrade existing data

Stratum reads existing version 1 and 2 table files directly. New writes use the block format. Make a backup before converting tables when you need to retain access from v0.3.0.

```sh
stratum migrate transactions --db ./stratum-data
stratum import transactions daily.csv --append --db ./stratum-data
```

Migration of a legacy table materializes that table once. The first append to a legacy table performs the same conversion. Subsequent appends write new blocks and compatible inputs use the existing schema. An append with a malformed record keeps the prior manifest visible. An empty field appends NULL in nullable numeric or Boolean columns and stays empty in TEXT columns.

## Operating limits

Use one version of Stratum against a given database directory. The durability protocol is tested on local Linux and macOS filesystems. It depends on the filesystem and storage honoring synchronization, atomic replacement, and hard links within the database directory. If an I/O error is returned during publication, verify the database before retrying. A database has one active writer. A standalone SQL statement publishes one table change. An explicit transaction publishes all its changes together.

Retired and interrupted blocks stay on disk so an in-flight reader can reference an earlier manifest. A verified backup contains only live blocks. To reclaim the space, move clients to a fresh verified copy while writers are stopped and retire the original directory. SQL `UPDATE`, filtered `DELETE`, and legacy migration may materialize an entire table.

The first explicit transaction commit upgrades the root catalog marker to version 2. Open that directory with a transaction-aware build. The marker points to the committed generation. Older generations stay on disk for concurrent readers. An interrupted writer may leave an unpublished generation, which readers ignore. Verified backups include only the active generation's table data. [Transaction syntax](sql-support.md#transactions-and-scripts)
