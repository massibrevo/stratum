# Run Stratum in a container

Install Docker with the Compose plugin. From the repository root, build and start the workbench on a Linux amd64 or arm64 container runtime.

```sh
docker compose up --build -d
```

Open [Stratum Workbench](http://127.0.0.1:8675). Use **Import CSV** to load `datasets/transactions.csv` into a table named `transactions`. Query the same table from the terminal to check the shared database.

```sh
docker compose exec workbench stratum sql --db /data/database \
  'SELECT country, SUM(amount) AS revenue FROM transactions GROUP BY country ORDER BY revenue DESC'
```

`docker compose down` stops the workbench and preserves the named data volume. Stop the service and other writers before backing up the database directory. Use `docker compose logs workbench` to see startup diagnostics.

## Set resource limits

The supplied service publishes on host loopback, runs as UID and GID 10001, uses a read-only root filesystem, and drops Linux capabilities. The database persists under `/data/database` in the Compose volume. A 64 MiB temporary filesystem holds uploads and transient files. The workbench allows individual uploads up to 32 MiB.

| Environment setting | Default | Effect |
| --- | ---: | --- |
| `STRATUM_PORT` | `8675` | Workbench port on loopback. |
| `STRATUM_CPUS` | `2` | Container CPU quota. |
| `STRATUM_MEMORY` | `1g` | Container memory limit. |
| `STRATUM_MAX_CONCURRENT` | `2` | Maximum active workbench engine processes. |
| `STRATUM_SCAN_LIMIT` | `10000000` | Maximum row visits per SQL statement submitted through the workbench. |
| `STRATUM_QUERY_MEMORY` | `268435456` | Managed SELECT working-memory budget in bytes. |
| `STRATUM_QUERY_TEMP` | `1073741824` | Maximum live temporary disk bytes used by each SELECT. |
| `STRATUM_QUERY_THREADS` | `1` | Maximum workers in a filtered count on a block table. |

Set overrides in the shell or in Compose's local `.env` file. An extra request receives HTTP 503 when all engine slots are occupied. The workbench applies a 60-second deadline to read-only SQL. CLI commands launched through `docker compose exec` share the container CPU and memory limits and accept their own `--max-scan-rows` setting. [Compose service settings](https://docs.docker.com/reference/compose-file/services/), [Docker port publishing](https://docs.docker.com/engine/network/port-publishing/)

## Reproduce the build and smoke test

The multi-stage build pins its GCC and Python images by digest and verifies the CMake 3.31.6 archive against an architecture-specific SHA-256. It compiles the native engine from the current source checkout and copies the CLI, workbench, and license into the runtime image. The C++ build and Python workbench use their respective standard libraries. [Multi-stage builds](https://docs.docker.com/build/building/multi-stage/), [Image digest pinning](https://docs.docker.com/build/building/best-practices/#pin-base-image-versions), [CMake 3.31.6](https://github.com/Kitware/CMake/releases/tag/v3.31.6)

```sh
python3 scripts/container_smoke.py
```

The smoke test builds an image, imports CSV over HTTP, checks SQL results and runtime isolation, verifies that the CLI can read the same database, and recreates the container to check persistence. It uses a temporary Compose project and volume. The GitHub Actions container workflow runs the same script on Linux amd64.

The workbench uses the data volume under `/data/.query-tmp` for temporary query data so disk-backed operations can exceed the upload tmpfs size. Choose query budgets against the total container limits and configured concurrency.

To compare the native CLI binary across two builds on the same architecture, build twice and hash the installed executable. The two Linux arm64 builds tested for v0.3.0 produced the same SHA-256.

```sh
docker build --tag stratum:verify-first .
docker build --no-cache --tag stratum:verify-second .
docker run --rm --network none stratum:verify-first sha256sum /usr/local/bin/stratum
docker run --rm --network none stratum:verify-second sha256sum /usr/local/bin/stratum
```
