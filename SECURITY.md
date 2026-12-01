# Security policy

The current development line is v0.3.x. Security fixes are considered for the current line.

Use the repository's private vulnerability reporting feature when enabled, or contact a maintainer through a published private channel. Include the affected version, platform, impact, and the smallest synthetic input that reproduces the issue. Keep affected private datasets out of reports.

The engine reads local files in process. CSV imports and most writes materialize whole tables in memory. A query scan budget limits row visits, and the workbench caps uploads at 32 MiB. Applications that accept untrusted input should set their own limits on file sizes and resource usage.

The native workbench serves a loopback port and accepts same-origin requests. The supplied Compose profile publishes its port on host loopback and runs as an unprivileged user with a read-only root filesystem. Keep the workbench local to the machine. SQL and imports run with the workbench process's file permissions. Keep writers stopped during directory backups and use OS permissions to control access to databases.
