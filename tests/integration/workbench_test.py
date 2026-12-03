"""Exercise the local HTTP bridge with real SQL and a real persisted database."""

import http.client
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
from urllib.parse import urlsplit


def call(parts, method, path, body=None, media=None, origin=True, host=None):
    connection = http.client.HTTPConnection(parts.hostname, parts.port, timeout=5)
    headers = {"Host": host or parts.netloc}
    if origin:
        headers["Origin"] = f"{parts.scheme}://{parts.netloc}"
    if media:
        headers["Content-Type"] = media
    try:
        connection.request(method, path, body, headers)
        response = connection.getresponse()
        return response.status, response.read()
    finally:
        connection.close()


def query(parts, statement):
    status, payload = call(parts, "POST", "/api/query",
                           json.dumps({"sql": statement}).encode(), "application/json")
    assert status == 200, payload
    return json.loads(payload)


def main():
    binary, server = map(Path, sys.argv[1:])
    try:
        with socket.socket() as test:
            test.bind(("127.0.0.1", 0))
    except PermissionError:
        print("Loopback sockets are unavailable in this sandbox.")
        return 77
    with tempfile.TemporaryDirectory(prefix="stratum-integration-") as temporary:
        process = subprocess.Popen(
            [sys.executable, server, "--binary", binary, "--db", Path(temporary) / "database",
             "--port", "0", "--demo", "--query-scan-limit", "1500"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            address = process.stdout.readline().strip().removeprefix("Stratum Workbench at ")
            parts = urlsplit(address)
            assert parts.port, process.stderr.read()
            assert call(parts, "GET", "/")[0] == 200
            assert call(parts, "GET", "/app.js")[0] == 200
            assert call(parts, "GET", "/api/catalog", host="untrusted.test")[0] == 403
            assert call(parts, "POST", "/api/query", b"{}", "application/json", origin=False)[0] == 403
            assert query(parts, "SELECT COUNT(*) FROM sales")["rows"] == [["144"]]
            grouped = query(parts, "WITH q AS (SELECT units FROM sales) SELECT SUM(units) FROM q")
            assert grouped["rows"] == [["1438"]], grouped
            assert grouped["metrics"]["storageBytesRead"] > 0, grouped
            status, payload = call(
                parts, "POST", "/api/query",
                json.dumps({"sql": "SELECT COUNT(*) FROM sales a JOIN sales b ON a.order_id <> b.order_id"}).encode(),
                "application/json",
            )
            assert status == 400 and "row scan limit" in json.loads(payload)["error"], payload
            assert query(parts, "SELECT 9223372036854775807, NULL")["rows"] == [["9223372036854775807", None]]
            assert query(parts, "EXPLAIN SELECT SUM(revenue) FROM sales")["rows"]
            status, payload = call(parts, "POST", "/api/import?table=notes",
                                   b"id,label\n1,alpha\n2,beta\n", "application/octet-stream")
            assert status == 200 and json.loads(payload)["rows"] == 2, payload
            assert query(parts, "UPDATE notes SET label='changed' WHERE id=1")["affectedRows"] == 1
            assert query(parts, "SELECT label FROM notes ORDER BY id")["rows"] == [["changed"], ["beta"]]
            rolling = query(parts, "SELECT id, SUM(id) OVER (ORDER BY id ROWS 1 PRECEDING) AS total, "
                                   "COUNT(*) FILTER (WHERE id=2) OVER () AS selected "
                                   "FROM notes ORDER BY id")
            assert rolling["rows"] == [["1", "1", "1"], ["2", "3", "1"]], rolling
            status, payload = call(parts, "POST", "/api/import?table=notes",
                                   b"id,label\n3,gamma\n", "application/octet-stream")
            assert status == 400 and "already exists" in json.loads(payload)["error"], payload
            status, payload = call(parts, "POST", "/api/import?table=documents&schema=id%3Aint64%2Cembedding%3Avector%283%29",
                                   b'id,embedding\n1,"[1,0,0]"\n2,"[0,1,0]"\n', "application/octet-stream")
            assert status == 200 and json.loads(payload)["rows"] == 2, payload
            nearest = query(parts, "SELECT id, embedding, array_cosine_distance(embedding,[1,0,0]) AS distance "
                                   "FROM documents ORDER BY distance, id LIMIT 1")
            assert nearest["rows"] == [["1", [1, 0, 0], 0]], nearest
            assert nearest["columns"][1]["type"] == "vector", nearest
            assert query(parts, "SELECT id FROM documents EXCEPT SELECT 2")["rows"] == [["1"]]
            committed = query(parts, "-- change two tables together\nBEGIN; "
                                      "UPDATE notes SET label='committed' WHERE id=1; "
                                      "INSERT INTO documents VALUES (3,[0,0,1]); COMMIT; "
                                      "SELECT label FROM notes WHERE id=(SELECT MIN(id) FROM notes);")
            assert committed["rows"] == [["committed"]], committed
            assert query(parts, "SELECT COUNT(*) FROM documents")["rows"] == [["3"]]
            status, payload = call(parts, "POST", "/api/query",
                                   json.dumps({"sql": "BEGIN; DELETE FROM notes;"}).encode(),
                                   "application/json")
            assert status == 400 and "must end" in json.loads(payload)["error"], payload
            assert query(parts, "SELECT COUNT(*) FROM notes")["rows"] == [["2"]]
        finally:
            process.terminate()
            process.communicate(timeout=10)
    return 0


if __name__ == "__main__":
    sys.exit(main())
