import http.server
import json
import os
import socketserver
import struct
import subprocess
import tempfile
import threading
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GUARD_BIN = os.path.join(REPO_ROOT, "scripts", "guard")


def encode_chunk(data: bytes) -> bytes:
    return f"{len(data):x}\r\n".encode("ascii") + data + b"\r\n"


def make_mock_server(pending_msgs, delete_status=200, tail_steps=None, chunked=True):
    calls = {"delete": []}
    tail_steps = tail_steps or []

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, format, *args):
            pass

        def do_POST(self):
            ln = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(ln)
            if self.path.endswith("/GetCascadeTrajectorySteps"):
                resp = json.dumps({"steps": tail_steps}).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                if chunked:
                    self.send_header("Transfer-Encoding", "chunked")
                    self.end_headers()
                    mid = len(resp) // 2
                    self.wfile.write(encode_chunk(resp[:mid]))
                    self.wfile.write(encode_chunk(resp[mid:]))
                    self.wfile.write(b"0\r\n\r\n")
                else:
                    self.send_header("Content-Length", str(len(resp)))
                    self.end_headers()
                    self.wfile.write(resp)
            elif self.path.endswith("/StreamAgentStateUpdates"):
                upd = {"update": {"status": "CASCADE_RUN_STATUS_IDLE"}}
                if pending_msgs is not None:
                    upd["update"]["pendingAgentMessagesUpdate"] = {
                        "pendingAgentMessages": pending_msgs,
                        "totalLength": len(pending_msgs),
                    }
                payload = json.dumps(upd).encode("utf-8")
                frame = struct.pack(">BI", 0, len(payload)) + payload
                self.send_response(200)
                self.send_header("Content-Type", "application/connect+json")
                self.send_header("Transfer-Encoding", "chunked")
                self.end_headers()
                self.wfile.write(encode_chunk(frame[:7]))
                self.wfile.write(encode_chunk(frame[7:]))
                self.wfile.flush()
                time.sleep(0.3)
            elif self.path.endswith("/DeleteAgentMessage"):
                body = json.loads(raw.decode("utf-8"))
                calls["delete"].append(body)
                self.send_response(delete_status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", "2")
                self.end_headers()
                self.wfile.write(b"{}")
            else:
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()

    class ReusableTCPServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
        allow_reuse_address = True

    httpd = ReusableTCPServer(("127.0.0.1", 0), Handler)
    port = httpd.server_address[1]
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()
    return httpd, port, calls


def run_guard(payload_str, hub_dir, log_path):
    env = os.environ.copy()
    env["RESTART_WAKEUP_GUARD_DAEMON_DIR"] = hub_dir
    env["RESTART_WAKEUP_GUARD_LOG"] = log_path
    p = subprocess.run(
        [GUARD_BIN],
        input=payload_str,
        text=True,
        capture_output=True,
        env=env,
        timeout=2.0,
    )
    assert p.returncode == 0, (p.returncode, p.stderr)
    return json.loads(p.stdout.strip())


def main():
    with tempfile.TemporaryDirectory() as tmp:
        hub_dir = os.path.join(tmp, "daemon")
        os.makedirs(hub_dir)
        log_path = os.path.join(tmp, "guard.log")

        tr_error = os.path.join(tmp, "tr_err.jsonl")
        with open(tr_error, "w", encoding="utf-8") as f:
            f.write(
                json.dumps(
                    {
                        "source": "SYSTEM_SDK",
                        "type": "ERROR_MESSAGE",
                        "error": "已拦截服务重启触发的后台任务自动唤醒（Restart Wakeup Guard，未消耗配额）。",
                    }
                )
                + "\n"
            )
        tr_user = os.path.join(tmp, "tr_user.jsonl")
        with open(tr_user, "w", encoding="utf-8") as f:
            f.write(json.dumps({"source": "USER_EXPLICIT", "type": "USER_INPUT"}) + "\n")

        tr_sys = os.path.join(tmp, "tr_sys.jsonl")
        with open(tr_sys, "w", encoding="utf-8") as f:
            f.write(
                json.dumps(
                    {
                        "source": "SYSTEM",
                        "type": "SYSTEM_MESSAGE",
                        "content": "[Notice] All your background tasks have been stopped due to server restart. Interrupted subagents are being resumed automatically.",
                    }
                )
                + "\n"
            )

        # 0. Malformed JSON -> fail-open
        res = run_guard("{broken", hub_dir, log_path)
        assert res == {}, res

        # 1. inv != 0 -> allow
        res = run_guard(json.dumps({"invocationNum": 2, "conversationId": "conv-1"}), hub_dir, log_path)
        assert res == {}, res

        # 2. USER_INPUT tail -> allow & zero log written
        res = run_guard(
            json.dumps({"invocationNum": 0, "conversationId": "conv-1", "transcriptPath": tr_user}),
            hub_dir,
            log_path,
        )
        assert res == {}, res
        assert not os.path.exists(log_path), "normal USER_INPUT should not write log"

        # 3. pending restart wakeup -> deletes message & terminates fast
        wakeup_msg = {
            "id": "msg-wakeup-1",
            "recipient": "conv-1",
            "sender": "system",
            "content": "[Notice] All your background tasks have been stopped due to server restart. Interrupted subagents are being resumed automatically.",
        }
        srv, port, calls = make_mock_server([wakeup_msg])
        try:
            with open(os.path.join(hub_dir, "hub_1.json"), "w") as f:
                json.dump({"httpPort": port, "csrfToken": "tok"}, f)
            t0 = time.perf_counter()
            res = run_guard(
                json.dumps(
                    {
                        "invocationNum": 0,
                        "conversationId": "conv-1",
                        "initialNumSteps": 10,
                        "transcriptPath": tr_error,
                    }
                ),
                hub_dir,
                log_path,
            )
            dt = (time.perf_counter() - t0) * 1000
            assert dt < 200, f"did not close stream immediately after frame 1: {dt}ms"
            assert res.get("terminationBehavior") == "terminate", res
            assert len(res.get("injectSteps", [])) == 1, res
            assert calls["delete"] == [{"recipient": "conv-1", "messageId": "msg-wakeup-1"}], calls
        finally:
            srv.shutdown()
            srv.server_close()

        # 4. DeleteAgentMessage 500 -> fail-open allow
        srv, port, calls = make_mock_server([wakeup_msg], delete_status=500)
        try:
            with open(os.path.join(hub_dir, "hub_1.json"), "w") as f:
                json.dump({"httpPort": port, "csrfToken": "tok"}, f)
            res = run_guard(
                json.dumps(
                    {
                        "invocationNum": 0,
                        "conversationId": "conv-1",
                        "initialNumSteps": 10,
                        "transcriptPath": tr_error,
                    }
                ),
                hub_dir,
                log_path,
            )
            assert res == {}, res
        finally:
            srv.shutdown()
            srv.server_close()

        # 5. Subagent message -> allow & do not delete
        sub_msg = {
            "id": "msg-sub-1",
            "recipient": "conv-1",
            "sender": "subagent-1",
            "content": "Subagent finished work",
        }
        srv, port, calls = make_mock_server([sub_msg])
        try:
            with open(os.path.join(hub_dir, "hub_1.json"), "w") as f:
                json.dump({"httpPort": port, "csrfToken": "tok"}, f)
            res = run_guard(
                json.dumps(
                    {
                        "invocationNum": 0,
                        "conversationId": "conv-1",
                        "initialNumSteps": 10,
                        "transcriptPath": tr_error,
                    }
                ),
                hub_dir,
                log_path,
            )
            assert res == {}, res
            assert calls["delete"] == [], calls
        finally:
            srv.shutdown()
            srv.server_close()

        # 6. Empty pendingAgentMessages + ERROR_MESSAGE tail -> allow
        srv, port, calls = make_mock_server([])
        try:
            with open(os.path.join(hub_dir, "hub_1.json"), "w") as f:
                json.dump({"httpPort": port, "csrfToken": "tok"}, f)
            res = run_guard(
                json.dumps(
                    {
                        "invocationNum": 0,
                        "conversationId": "conv-1",
                        "initialNumSteps": 10,
                        "transcriptPath": tr_error,
                    }
                ),
                hub_dir,
                log_path,
            )
            assert res == {}, res
        finally:
            srv.shutdown()
            srv.server_close()

        # 7. Fallback explicit SYSTEM_MESSAGE in transcript -> terminate
        srv, port, calls = make_mock_server([])
        try:
            with open(os.path.join(hub_dir, "hub_1.json"), "w") as f:
                json.dump({"httpPort": port, "csrfToken": "tok"}, f)
            res = run_guard(
                json.dumps(
                    {
                        "invocationNum": 0,
                        "conversationId": "conv-1",
                        "initialNumSteps": 10,
                        "transcriptPath": tr_sys,
                    }
                ),
                hub_dir,
                log_path,
            )
            assert res.get("terminationBehavior") == "terminate", res
        finally:
            srv.shutdown()
            srv.server_close()

    print("ALL 8 C-GUARD TESTS PASSED")


if __name__ == "__main__":
    main()
