import json
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request


BASE_URL = "http://127.0.0.1:8080"


def send(method, path, body=None):
    data = None if body is None else json.dumps(body).encode("utf-8")
    request = urllib.request.Request(
        BASE_URL + path,
        data=data,
        method=method,
        headers={"Content-Type": "application/json"},
    )

    try:
        with urllib.request.urlopen(request, timeout=8) as response:
            return response.status, json.load(response)
    except urllib.error.HTTPError as error:
        return error.code, json.load(error)


def wait_until_ready(process):
    for _ in range(50):
        if process.poll() is not None:
            raise RuntimeError("Gateway exited before becoming ready")

        try:
            status, _ = send("GET", "/health")
            if status == 200:
                return
        except urllib.error.URLError:
            time.sleep(0.1)

    raise RuntimeError("Gateway did not become ready within 5 seconds")


def main():
    if len(sys.argv) != 2:
        raise SystemExit(
            "Usage: http_gateway_smoke.py <gateway executable>"
        )

    # 避免连接到之前手动启动的旧 Gateway。
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        if probe.connect_ex(("127.0.0.1", 8080)) == 0:
            raise RuntimeError(
                "Port 8080 is already in use; stop the running Gateway"
            )

    process = subprocess.Popen(
        [sys.argv[1]],
        stdout=subprocess.DEVNULL,
        stderr=None,
    )

    try:
        wait_until_ready(process)

        status, body = send("GET", "/health")
        assert status == 200, (status, body)
        assert body["status"] == "ok"
        assert body["mode"] == "simulated"

        status, body = send(
            "POST",
            "/v1/route",
            {
                "request_id": "test-1",
                "model_id": "qwen-7b",
                "tokens": [1000, 1001, 1002],
                "slo_ttft_ms": 180,
            },
        )
        assert status == 200, (status, body)
        assert body["ok"] is True
        assert body["simulated_dispatch"] is True
        assert body["selected_instance_id"].startswith("node-")

        status, body = send(
            "POST",
            "/v1/route",
            {
                "request_id": "bad-1",
                "model_id": "qwen-7b",
                "tokens": [],
            },
        )
        assert status == 400, (status, body)
        assert "error" in body

        status, body = send(
            "POST",
            "/v1/route",
            {
                "request_id": "bad-2",
                "model_id": "unknown-model",
                "tokens": [1, 2, 3],
            },
        )
        assert status == 503, (status, body)
        assert body["fallback_reason"] == "no_healthy_candidates"

        valid = {"request_id": "edge", "model_id": "qwen-7b", "tokens": [0]}
        for tokens, expected in [
            ([-2147483648, 2147483647], 200), ([0] * 8192, 200),
            ([0] * 8193, 400), ([-2147483649], 400), ([2147483648], 400),
            ([18446744073709551615], 400), ([False], 400), ([1.5], 400),
            ([[0]], 400),
        ]:
            status, body = send("POST", "/v1/route", dict(valid, tokens=tokens))
            assert status == expected, (status, body, len(tokens))
        for fields in [{"slo_ttft_ms": 0}, {"slo_ttft_ms": -1},
                       {"request_id": "q" * 257}, {"model_id": "bad\x00id"}]:
            status, body = send("POST", "/v1/route", dict(valid, **fields))
            assert status == 400, (fields, status, body)
        for payload in [b'{"request_id":"x","request_id":"y","model_id":"qwen-7b","tokens":[1]}',
                        b'{"tokens":[', b'{"tokens":' + b'[' * 256 + b'0' + b']' * 256 + b'}']:
            req = urllib.request.Request(BASE_URL + "/v1/route", data=payload,
                                         headers={"Content-Type": "application/json"})
            try:
                urllib.request.urlopen(req, timeout=3).close()
            except urllib.error.HTTPError as error:
                assert error.code == 400, error.code
                error.close()
            else:
                raise AssertionError("Malformed JSON accepted")
        print("HTTP Gateway smoke test passed")
    finally:
        process.terminate()
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        if process.returncode != 0:
            raise RuntimeError(f"Gateway shutdown failed: {process.returncode}")


if __name__ == "__main__":
    main()