# Security policy

The current development line is v0.2.x. Security fixes are considered for the current line.

Use the repository's private vulnerability reporting feature when enabled, or contact a maintainer through a published private channel. Include the affected version, platform, impact, and the smallest synthetic input that reproduces the issue. Keep affected private datasets out of reports.

The engine reads local files in process and keeps the materialized table in memory. There are no limits on file, record, or field size beyond available resources. Applications that accept untrusted files should apply appropriate resource bounds at their input boundary.

The optional workbench serves a local loopback port and accepts same-origin requests. It provides no remote authentication. SQL and imports run under the local OS user's file permissions. Keep writers stopped during directory backups and use OS permissions to control access to databases.
