import concurrent.futures
import http.server
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request


GATEWAY_URL = "http://127.0.0.1:8080"
CONDUCTOR_ADDRESS = ("127.0.0.1", 0)

# {"instances": {"node-3": {"device": 32, "cpu_local": 32,
#   "cpu_share": 32, "disk": 32, "longest_matched": 32}}}
HIT = (
    b"\x81\xa9instances\x81\xa6node-3\x85"
    b"\xa6device\x20\xa9cpu_local\x20\xa9cpu_share\x20"
    b"\xa4disk\x20\xaflongest_matched\x20"
)

EMPTY = b"\x81\xa9instances\x80"
INVALID = b"\xc1"  # Reserved MessagePack byte.

# nlohmann::json writes object keys in sorted order.
EXPECTED_QUERY = (
    b"\x83\xaablock_size\x10\xa5model\xa7qwen-7b"
    b"\xa9token_ids\xdc\x00\x20" + bytes(range(1, 33))
)


class ConductorStub(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        content_length = int(self.headers.get("Content-Length", "0"))
        payload = self.rfile.read(content_length)
        self.server.requests.put(
            (self.path, self.headers.get("Content-Type"), payload)
        )

        try:
            body, delay = self.server.replies.get_nowait()
        except queue.Empty:
            self.send_error(500, "Unexpected Conductor query")
            return

        if delay == "gate":
            self.server.entered.set()
            self.server.release.wait(timeout=4)
        else:
            time.sleep(delay)

        try:
            self.send_response(200)
            self.send_header("Content-Type", "application/msgpack")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            # The gateway can close the connection after its read timeout.
            pass

    def log_message(self, format_string, *args):
        pass


def send_to_gateway(path, body=None, timeout=6):
    data = None if body is None else json.dumps(body).encode("utf-8")
    request = urllib.request.Request(
        GATEWAY_URL + path,
        data=data,
        headers={"Content-Type": "application/json"},
    )

    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            return response.status, json.load(response)
    except urllib.error.HTTPError as error:
        return error.code, json.load(error)


def wait_until_ready(process):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(
                f"Gateway exited with code {process.returncode}"
            )

        try:
            status, body = send_to_gateway("/health", timeout=0.5)
            if status == 200 and body.get("status") == "ok":
                return
        except (urllib.error.URLError, TimeoutError):
            pass

        time.sleep(0.05)

    raise RuntimeError("Gateway did not become ready within 5 seconds")


def check_route(stub, name, reply, delay, expected_fallback, node=None):
    stub.replies.put((reply, delay))
    status, body = send_to_gateway(
        "/v1/route",
        {
            "request_id": name,
            "model_id": "qwen-7b",
            "tokens": list(range(1, 33)),
            "slo_ttft_ms": 500,
        },
    )

    assert status == 200, (name, status, body)
    assert body["ok"] is True, (name, body)
    assert body["simulated_dispatch"] is True, (name, body)
    assert body["attempts"] == 1, (name, body)
    assert body["fallback_used"] is expected_fallback, (name, body)
    assert body["selected_instance_id"] in {
        "node-0", "node-1", "node-2", "node-3"
    }, (name, body)
    if node is not None:
        assert body["selected_instance_id"] == node, (name, body)

    try:
        path, content_type, payload = stub.requests.get_nowait()
    except queue.Empty as error:
        raise AssertionError(f"{name}: no Conductor request received") from error

    assert path == "/query", (name, path)
    assert content_type == "application/msgpack", (name, content_type)
    assert payload == EXPECTED_QUERY, (name, payload.hex())
    assert stub.requests.empty(), (name, "unexpected extra Conductor query")
    print(f"{name}: passed", flush=True)


def main():
    if len(sys.argv) != 2:
        raise SystemExit(
            "Usage: conductor_gateway_smoke.py <gateway executable>"
        )

    env = os.environ.copy()
    env["CACHEPILOT_CONDUCTOR_TIMEOUT_MS"] = "1500"
    env["CACHEPILOT_USE_CONDUCTOR"] = "1"
    env["CACHEPILOT_CONDUCTOR_BLOCK_SIZE"] = "16"

    with http.server.ThreadingHTTPServer(
        CONDUCTOR_ADDRESS, ConductorStub
    ) as stub, tempfile.TemporaryDirectory() as temp_dir:
        env["CACHEPILOT_CONDUCTOR_PORT"] = str(stub.server_port)
        stub.requests = queue.Queue()
        stub.replies = queue.Queue()
        thread = threading.Thread(target=stub.serve_forever, daemon=True)
        thread.start()
        process = None
        log_path = Path(temp_dir) / "gateway.log"

        try:
            with log_path.open("wb") as log:
                process = subprocess.Popen(
                    [sys.argv[1]],
                    env=env,
                    stdout=log,
                    stderr=subprocess.STDOUT,
                )

            wait_until_ready(process)
            check_route(stub, "cache-hit", HIT, 0, False, node="node-3")
            check_route(stub, "empty-result", EMPTY, 0, False)
            check_route(stub, "invalid-msgpack", INVALID, 0, True)

            rank_fields = (
                b"\x84\xa6device\x20\xa9cpu_local\x20\xa9cpu_share\x20\xa4disk\x20"
            )
            full = (HIT.replace(b"node-3\x85", b"node-3\x87")
                    + b"\xa2dp\x81\xa10\x20\xacrank_matches\x81\xa10" + rank_fields)
            check_route(stub, "ranked", full, 0, False, node="node-3")
            check_route(stub, "rank-disagreement", full[:-1] + b"\x1f", 0, True)
            check_route(stub, "truncated", HIT[:-1], 0, True)
            check_route(stub, "extra-byte", HIT + b"\x00", 0, True)
            check_route(stub, "bad-count", HIT[:-1] + b"\x21", 0, True)
            check_route(stub, "negative-count", HIT[:-1] + b"\xff", 0, True)
            check_route(stub, "oversized", EMPTY + bytes(256 * 1024), 0, True)

            # A second query must complete while the first is held at the stub.
            stub.entered = threading.Event()
            stub.release = threading.Event()
            stub.replies.put((EMPTY, "gate"))
            stub.replies.put((HIT, 0))
            request = {"request_id": "blocked", "model_id": "qwen-7b",
                       "tokens": list(range(1, 33))}
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
                blocked = pool.submit(send_to_gateway, "/v1/route", request)
                try:
                    assert stub.entered.wait(timeout=4)
                    status, routed = send_to_gateway("/v1/route", dict(request, request_id="free"))
                    assert status == 200 and routed["selected_instance_id"] == "node-3", routed
                finally:
                    stub.release.set()
                status, routed = blocked.result(timeout=5)
                assert status == 200 and not routed["fallback_used"], routed
            for _ in range(2):
                assert stub.requests.get_nowait() == ("/query", "application/msgpack", EXPECTED_QUERY)
            assert stub.requests.empty()
            # Delay exceeds the configured total transfer timeout.
            check_route(stub, "read-timeout", EMPTY, 3, True)
        except Exception:
            if log_path.exists():
                print(log_path.read_text(errors="replace"), file=sys.stderr)
            raise
        finally:
            if process is not None and process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()

            stub.shutdown()
            thread.join()
            if process is not None and process.returncode != 0:
                print(log_path.read_text(errors="replace"), file=sys.stderr)
                raise RuntimeError(f"Gateway shutdown failed: {process.returncode}")


if __name__ == "__main__":
    main()