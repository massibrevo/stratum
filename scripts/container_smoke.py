#!/usr/bin/env python3
"""Exercise the Compose workbench and CLI using an isolated test volume."""

import argparse
import http.client
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]


def available_port():
    with socket.socket() as test:
        test.bind(("127.0.0.1", 0))
        return test.getsockname()[1]


def request(port, path, body=None, media="application/json"):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
    try:
        headers = {"Content-Type": media, "Origin": f"http://127.0.0.1:{port}"}
        connection.request("GET" if body is None else "POST", path, body, headers)
        response = connection.getresponse()
        payload = response.read()
        if response.status != 200:
            raise RuntimeError(f"{path} returned {response.status}: {payload.decode()}")
        if response.headers.get_content_type() == "application/json":
            return json.loads(payload)
        return payload
    finally:
        connection.close()


def wait_for_workbench(port):
    for attempt in range(45):
        try:
            return request(port, "/api/status")
        except (OSError, http.client.HTTPException):
            if attempt == 44:
                raise
            time.sleep(1)


def query(port, sql):
    return request(port, "/api/query", json.dumps({"sql": sql}).encode())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", help="Reuse a prebuilt image instead of building")
    args = parser.parse_args()
    project = "stratum-smoke-" + secrets.token_hex(4)
    port = available_port()
    image = args.image or f"stratum:{project}"
    environment = {**os.environ, "STRATUM_PORT": str(port), "STRATUM_IMAGE": image,
                   "STRATUM_SCAN_LIMIT": "50", "STRATUM_MAX_CONCURRENT": "2"}
    command = ["docker", "compose", "-f", str(ROOT / "compose.yaml"), "--project-name", project]

    def compose(*arguments, check=True, **kwargs):
        return subprocess.run([*command, *arguments], cwd=ROOT, env=environment,
                              check=check, timeout=480, **kwargs)

    try:
        if not args.image:
            compose("build", "workbench")
        compose("up", "--detach", "--no-build", "workbench")
        print(f"Container reports Stratum {wait_for_workbench(port)['version']}", flush=True)
        assert b'SQL editor' in request(port, "/")
        assert b"storageBytesRead" in request(port, "/app.js")

        imported = request(port, "/api/import?table=sales",
                           b"id,amount,notes\n1,20,first\n2,30,second\n", "application/octet-stream")
        assert imported["rows"] == 2, imported
        result = query(port, "WITH q AS (SELECT amount FROM sales) SELECT SUM(amount) FROM q")
        assert result["rows"] == [["50"]], result
        assert result["metrics"]["rowsScanned"] == 4, result
        assert result["metrics"]["storageBytesRead"] > 0, result

        compose("exec", "-T", "workbench", "python3", "-c",
                "import os; assert os.getuid() == 10001; assert os.statvfs('/').f_flag & os.ST_RDONLY")
        cli = compose("exec", "-T", "workbench", "stratum", "sql", "--db", "/data/database",
                      "--json", "SELECT COUNT(*) FROM sales", capture_output=True, text=True)
        assert json.loads(cli.stdout)["rows"] == [["2"]], cli.stdout

        compose("up", "--detach", "--no-build", "--force-recreate", "workbench")
        wait_for_workbench(port)
        assert query(port, "SELECT COUNT(*) FROM sales")["rows"] == [["2"]]
        print("Container smoke test passed, including volume persistence.", flush=True)
    except Exception:
        compose("logs", "workbench", check=False)
        raise
    finally:
        compose("down", "--volumes", "--remove-orphans", check=False)
        if not args.image:
            subprocess.run(["docker", "image", "rm", image], check=False, timeout=30)


if __name__ == "__main__":
    main()
