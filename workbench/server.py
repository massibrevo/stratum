#!/usr/bin/env python3
"""Local browser workbench for the Stratum command-line database."""

import argparse
from hashlib import sha256
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
from threading import BoundedSemaphore
from urllib.parse import parse_qs, urlsplit
import webbrowser

ASSETS = Path(__file__).resolve().parent
SQL_LIMIT = 1024 * 1024
UPLOAD_LIMIT = 32 * 1024 * 1024
RESULT_LIMIT = 16 * 1024 * 1024
PREVIEW_ROWS = 1000
READ_QUERY = re.compile(r"(select|with|explain|show|describe|desc)\b", re.IGNORECASE)
BEGIN_QUERY = re.compile(r"begin\b", re.IGNORECASE)
STATIC = {
    "/": ("index.html", "text/html; charset=utf-8"),
    "/app.js": ("app.js", "text/javascript; charset=utf-8"),
    "/app.css": ("app.css", "text/css; charset=utf-8"),
    "/favicon.png": ("favicon.png", "image/png"),
}


class RequestError(Exception):
    def __init__(self, status, message):
        super().__init__(message)
        self.status = status


def locate_binary(explicit):
    if explicit:
        return Path(explicit).expanduser().resolve()
    for profile in ("release", "dev", "debug"):
        for filename in ("stratum", "stratum.exe"):
            candidate = ASSETS.parent / "build" / profile / filename
            if candidate.is_file():
                return candidate.resolve()
    installed = shutil.which("stratum")
    if installed:
        return Path(installed).resolve()
    raise ValueError("Build Stratum first or pass --binary /path/to/stratum")


def starts_with_query(sql, pattern):
    position = 0
    while position < len(sql):
        if sql[position].isspace() or sql[position] == "(":
            position += 1
        elif sql.startswith("--", position):
            newline = sql.find("\n", position + 2)
            if newline == -1:
                return False
            position = newline + 1
        elif sql.startswith("/*", position):
            end = sql.find("*/", position + 2)
            if end == -1:
                return False
            position = end + 2
        else:
            return bool(pattern.match(sql, position))
    return False


class Workspace:
    def __init__(self, binary, database, demo, query_options, max_concurrent):
        self.binary = str(binary)
        self.database = database
        self.demo = demo
        self.query_options = query_options
        self.engine_slots = BoundedSemaphore(max_concurrent)
        self.workspace_id = sha256(str(database).encode()).hexdigest()[:16]
        result = subprocess.run([self.binary, "--version"], check=True, capture_output=True,
                                text=True, timeout=10)
        self.version = result.stdout.strip().removeprefix("stratum ")

    def run(self, args, data=None, timeout=None):
        if not self.engine_slots.acquire(blocking=False):
            raise RequestError(HTTPStatus.SERVICE_UNAVAILABLE, "Stratum is busy. Retry after a query finishes.")
        try:
            result = subprocess.run([self.binary, *args, "--db", str(self.database), "--json"],
                                    input=data, capture_output=True, timeout=timeout, check=False)
        except subprocess.TimeoutExpired as error:
            raise RequestError(HTTPStatus.GATEWAY_TIMEOUT, "The read query exceeded 60 seconds.") from error
        finally:
            self.engine_slots.release()
        if result.returncode:
            message = result.stderr.decode("utf-8", "replace").strip().removeprefix("stratum: ")
            raise RequestError(HTTPStatus.BAD_REQUEST, message or "Stratum exited without a result.")
        if len(result.stdout) > RESULT_LIMIT:
            raise RequestError(HTTPStatus.REQUEST_ENTITY_TOO_LARGE,
                               "The result exceeds 16 MiB. Select fewer columns or add a LIMIT.")
        return result.stdout

    def query(self, sql, *, preview=True):
        args = ["sql", "--max-rows", str(PREVIEW_ROWS)] if preview else ["sql"]
        if starts_with_query(sql, BEGIN_QUERY):
            args.append("--script")
        args.extend(self.query_options)
        return self.run(args, sql.encode("utf-8"),
                        timeout=60 if starts_with_query(sql, READ_QUERY) else None)

    def import_csv(self, table, path, text=False, schema=None):
        args = ["import", table, str(path)]
        if text:
            args.append("--text")
        if schema:
            args.extend(["--schema", schema])
        return self.run(args)

    def load_sample(self):
        names = json.loads(self.query("SHOW TABLES", preview=False))
        if ["sales"] in names["rows"]:
            return {"table": "sales", "existing": True}
        result = json.loads(self.import_csv("sales", ASSETS / "sample-sales.csv"))
        return {**result, "existing": False}


class WorkbenchServer(ThreadingHTTPServer):
    def __init__(self, port, workspace, container):
        super().__init__(("0.0.0.0" if container else "127.0.0.1", port), Handler)
        self.workspace = workspace
        self.authority = f"127.0.0.1:{self.server_port}"
        self.origin = f"http://{self.authority}"


class Handler(BaseHTTPRequestHandler):
    server_version = "StratumWorkbench"
    sys_version = ""

    def setup(self):
        super().setup()
        self.connection.settimeout(30)

    def log_message(self, _format, *_args):
        # Query text, paths, and uploads stay out of request logs.
        pass

    def send_payload(self, status, content_type, payload):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("Content-Security-Policy",
                         "default-src 'self'; style-src 'self' 'unsafe-inline'; object-src 'none'; "
                         "frame-ancestors 'none'; base-uri 'none'; form-action 'none'")
        self.end_headers()
        self.wfile.write(payload)

    def send_json(self, payload, status=HTTPStatus.OK):
        if not isinstance(payload, bytes):
            payload = json.dumps(payload, ensure_ascii=True).encode()
        self.send_payload(status, "application/json; charset=utf-8", payload)

    def read_body(self, limit, content_type):
        if self.headers.get_content_type() != content_type:
            raise RequestError(HTTPStatus.UNSUPPORTED_MEDIA_TYPE, f"Expected {content_type}.")
        try:
            size = int(self.headers.get("Content-Length", "-1"))
        except ValueError as error:
            raise RequestError(HTTPStatus.BAD_REQUEST, "Invalid Content-Length.") from error
        if self.headers.get("Transfer-Encoding") or size < 0:
            raise RequestError(HTTPStatus.LENGTH_REQUIRED, "A Content-Length is required.")
        if size > limit:
            raise RequestError(HTTPStatus.REQUEST_ENTITY_TOO_LARGE,
                               f"Request exceeds {limit:,} bytes.")
        value = self.rfile.read(size)
        if len(value) != size:
            raise RequestError(HTTPStatus.BAD_REQUEST, "Incomplete request body.")
        return value

    def post(self, url):
        workspace = self.server.workspace
        if url.path == "/api/query":
            try:
                payload = json.loads(self.read_body(SQL_LIMIT * 6 + 64, "application/json"))
                sql = payload.get("sql") if isinstance(payload, dict) else None
                if not isinstance(sql, str) or not sql.strip() or len(sql.encode()) > SQL_LIMIT:
                    raise ValueError
            except (UnicodeError, ValueError, RecursionError) as error:
                raise RequestError(HTTPStatus.BAD_REQUEST,
                                   "Provide a nonempty SQL statement up to 1 MiB.") from error
            self.send_json(workspace.query(sql))
        elif url.path == "/api/import":
            parameters = parse_qs(url.query, max_num_fields=4)
            table = parameters.get("table", [""])[0]
            text = parameters.get("text", ["0"])[0] == "1"
            schema = parameters.get("schema", [""])[0]
            if len(schema) > 2048 or "\x00" in schema or (text and schema):
                raise RequestError(HTTPStatus.BAD_REQUEST,
                                   "Provide a column schema up to 2,048 characters or use text mode.")
            if not re.fullmatch(r"[a-z_][a-z0-9_]{0,62}", table):
                raise RequestError(HTTPStatus.BAD_REQUEST,
                                   "Use 1–63 lowercase letters, digits or underscores for the table name.")
            csv = self.read_body(UPLOAD_LIMIT, "application/octet-stream")
            with tempfile.TemporaryDirectory(prefix="stratum-upload-") as directory:
                path = Path(directory) / "upload.csv"
                path.write_bytes(csv)
                self.send_json(workspace.import_csv(table, path, text, schema))
        elif url.path == "/api/sample":
            self.read_body(64, "application/json")
            self.send_json(workspace.load_sample())
        else:
            raise RequestError(HTTPStatus.NOT_FOUND, "Endpoint not found.")

    def get(self, url):
        if url.path == "/api/status":
            self.send_json({"database": self.server.workspace.database.name,
                            "workspace": self.server.workspace.workspace_id,
                            "version": self.server.workspace.version,
                            "demo": self.server.workspace.demo,
                            "previewLimit": PREVIEW_ROWS})
        elif url.path == "/api/catalog":
            self.send_json(self.server.workspace.query("SHOW TABLES", preview=False))
        elif url.path in STATIC:
            name, content_type = STATIC[url.path]
            self.send_payload(HTTPStatus.OK, content_type, (ASSETS / name).read_bytes())
        else:
            raise RequestError(HTTPStatus.NOT_FOUND, "Endpoint not found.")

    def dispatch(self, post):
        try:
            if self.headers.get_all("Host") != [self.server.authority]:
                raise RequestError(HTTPStatus.FORBIDDEN, "Use the printed loopback address.")
            url = urlsplit(self.path)
            if url.scheme or url.netloc:
                raise RequestError(HTTPStatus.BAD_REQUEST, "Use a relative request path.")
            if post:
                if self.headers.get_all("Origin") != [self.server.origin]:
                    raise RequestError(HTTPStatus.FORBIDDEN, "Open the Stratum Workbench before submitting changes.")
                self.post(url)
            else:
                self.get(url)
        except RequestError as error:
            self.send_json({"error": str(error)}, error.status)
        except (BrokenPipeError, ConnectionResetError, TimeoutError):
            return
        except ValueError:
            self.send_json({"error": "Invalid request."}, HTTPStatus.BAD_REQUEST)
        except (OSError, subprocess.SubprocessError) as error:
            self.send_json({"error": f"Workbench could not access Stratum: {error}"},
                           HTTPStatus.INTERNAL_SERVER_ERROR)

    def do_GET(self):
        self.dispatch(post=False)

    def do_POST(self):
        self.dispatch(post=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", help="Path to the compiled stratum CLI")
    parser.add_argument("--db", type=Path, default=Path("stratum-data"), help="Persistent database directory")
    parser.add_argument("--port", type=int, default=8675, help="Local port, or 0 to choose a free port")
    parser.add_argument("--demo", action="store_true", help="Add the sample sales table if missing")
    parser.add_argument("--open", action="store_true", help="Open the local URL in the default browser")
    parser.add_argument("--container", action="store_true",
                        help="Listen on the container interface; publish the port only on host loopback")
    parser.add_argument("--max-concurrent", type=int, default=4, help="Maximum concurrent engine processes")
    parser.add_argument("--query-scan-limit", type=int, help="Maximum row visits per SQL statement")
    parser.add_argument("--query-memory-bytes", type=int, help="Managed working memory per SELECT")
    parser.add_argument("--query-temp-bytes", type=int, help="Maximum temporary disk space per SELECT")
    parser.add_argument("--query-temp-dir", type=Path, help="Directory for temporary disk data")
    parser.add_argument("--query-threads", type=int, help="Maximum workers for an eligible SQL scan")
    args = parser.parse_args()
    if not 0 <= args.port <= 65535:
        parser.error("--port must be between 0 and 65535")
    if not 1 <= args.max_concurrent <= 128:
        parser.error("--max-concurrent must be between 1 and 128")
    query_options = []
    for value, flag in ((args.query_scan_limit, "--max-scan-rows"),
                        (args.query_memory_bytes, "--max-memory-bytes"),
                        (args.query_temp_bytes, "--max-temp-bytes")):
        if value is not None:
            if not 0 <= value <= sys.maxsize:
                parser.error(f"{flag} must be a nonnegative integer in range")
            query_options.extend([flag, str(value)])
    if args.query_temp_dir is not None:
        query_options.extend(["--temp-dir", str(args.query_temp_dir.expanduser().resolve())])
    if args.query_threads is not None:
        if not 1 <= args.query_threads <= 32:
            parser.error("--query-threads must be between 1 and 32")
        query_options.extend(["--threads", str(args.query_threads)])
    try:
        workspace = Workspace(locate_binary(args.binary), args.db.expanduser().resolve(), args.demo,
                              query_options, args.max_concurrent)
        if args.demo:
            workspace.load_sample()
        else:
            workspace.query("SHOW TABLES", preview=False)
        with WorkbenchServer(args.port, workspace, args.container) as server:
            print(f"Stratum Workbench at {server.origin}", flush=True)
            if args.open:
                webbrowser.open(server.origin)
            server.serve_forever()
    except KeyboardInterrupt:
        return
    except (OSError, subprocess.SubprocessError, RequestError, ValueError) as error:
        parser.exit(1, f"stratum-workbench: {error}\n")


if __name__ == "__main__":
    main()
