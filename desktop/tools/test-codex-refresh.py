"""Check real Codex elapsed-time redraws in the isolated native TermControl.

Uses a local, delayed Responses fixture; no model service or token is needed.
Build aicli_terminal_context_menu_tests first, then pass its Release directory.
"""
import argparse
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import subprocess
import threading
import time


class ResponsesFixture(BaseHTTPRequestHandler):
    def log_message(self, *_args):
        pass

    def do_GET(self):
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(b'{"data":[]}')

    def do_POST(self):
        self.rfile.read(int(self.headers.get("Content-Length", 0)))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        def event(value):
            self.wfile.write(("data: " + json.dumps(value) + "\n\n").encode())
            self.wfile.flush()

        try:
            event({"type": "response.created", "response": {
                "id": "probe", "status": "in_progress", "output": []}})
            time.sleep(12)
            item = {"id": "msg_probe", "type": "message", "role": "assistant",
                    "status": "completed", "content": [
                        {"type": "output_text", "text": "OK", "annotations": []}]}
            event({"type": "response.output_item.added", "output_index": 0,
                   "item": {**item, "status": "in_progress", "content": []}})
            event({"type": "response.content_part.added", "output_index": 0,
                   "content_index": 0, "item_id": "msg_probe", "part": {
                       "type": "output_text", "text": "", "annotations": []}})
            event({"type": "response.output_text.delta", "output_index": 0,
                   "content_index": 0, "item_id": "msg_probe", "delta": "OK"})
            event({"type": "response.output_text.done", "output_index": 0,
                   "content_index": 0, "item_id": "msg_probe", "text": "OK"})
            event({"type": "response.content_part.done", "output_index": 0,
                   "content_index": 0, "item_id": "msg_probe", "part": item["content"][0]})
            event({"type": "response.output_item.done", "output_index": 0, "item": item})
            event({"type": "response.completed", "response": {
                "id": "probe", "status": "completed", "output": [item], "usage": {
                    "input_tokens": 1, "output_tokens": 1, "total_tokens": 2}}})
        except (BrokenPipeError, ConnectionResetError):
            pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    server = ThreadingHTTPServer(("127.0.0.1", 0), ResponsesFixture)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        script = Path(__file__).with_name("test-terminal-context-menu.ps1")
        result = subprocess.run(["powershell.exe", "-NoProfile", "-ExecutionPolicy",
                                 "Bypass", "-File", str(script), "-Output",
                                 str(args.output.resolve()), "-CodexRefreshPort",
                                 str(server.server_port)], timeout=70)
        return result.returncode
    finally:
        server.shutdown()
        server.server_close()


if __name__ == "__main__":
    raise SystemExit(main())
