import base64
import hmac
import json
import logging
import os
import re
import shutil
import tempfile
import threading
import time
import wave
from datetime import datetime, timezone
from html import escape
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlsplit

import pipeline

DATA = Path(os.getenv("MEETINGS_DATA", "/data"))
ID = r"[0-9a-f]{32}"
MAX_BYTES = 4 * 3600 * 32000 + 44
WAKE = threading.Event()
LOCK = threading.Lock()

STYLE = """
:root{font:16px/1.6 system-ui;color:#182822;background:#eff3ef}
body{margin:0}main{max-width:58rem;margin:auto;padding:3rem 1.2rem}
h1,h2,h3{line-height:1.15}h1{font-size:clamp(2.4rem,7vw,4rem);letter-spacing:-.06em}
a{color:#245b47}article,section{padding:1.3rem;margin:1rem 0;background:white;border:1px solid #d8e0d8;border-radius:12px}
article h2{margin:0}small{color:#495a51}button{background:#245b47;color:white;padding:.55rem 1rem;border:0;border-radius:5px;font:inherit;cursor:pointer}
p{white-space:pre-wrap}blockquote{margin:.5rem 0;color:#495a51;border-left:3px solid #cad8ce;padding-left:.8rem}
li{margin-bottom:.6rem}time{font-variant-numeric:tabular-nums}audio{max-width:100%}
"""


def write_json(path, contents):
    temporary = path.with_suffix(".tmp")
    with temporary.open("w", encoding="utf-8") as file:
        json.dump(contents, file, ensure_ascii=False)
        file.flush()
        os.fsync(file.fileno())
    temporary.replace(path)


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def meeting_paths():
    return sorted(DATA.glob(f'{"[0-9a-f]" * 32}/state.json'), reverse=False)


def worker():
    while True:
        WAKE.clear()
        for path in meeting_paths():
            with LOCK:
                state = read_json(path)
                if state["status"] != "queued":
                    continue
                state["status"] = "processing"
                write_json(path, state)
            try:
                transcript = path.parent / "transcript.json"
                if not transcript.is_file():
                    write_json(transcript, pipeline.transcribe(path.parent / "audio.wav"))
                write_json(path.parent / "notes.json", pipeline.summarize(read_json(transcript)))
                state["status"] = "ready"
                state.pop("error", None)
            except Exception as error:
                logging.exception("Processing failed for %s", path.parent.name)
                state.update(status="failed", error=f"{type(error).__name__}: {error}"[:500])
            with LOCK:
                write_json(path, state)
        WAKE.wait(5)


def page(title, content):
    return f'''<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>{escape(title)} · Sticky Meetings</title><style>{STYLE}</style></head>
<body><main>{content}</main></body></html>'''


class Handler(BaseHTTPRequestHandler):
    def setup(self):
        super().setup()
        self.connection.settimeout(45)

    def respond(self, status, body="", content_type="text/plain; charset=utf-8", headers=None):
        data = body.encode()
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Content-Security-Policy", "default-src 'none'; style-src 'unsafe-inline'; media-src 'self'; form-action 'self'; frame-ancestors 'none'")
        for name, value in (headers or {}).items():
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(data)

    def authorized(self, expected, dashboard=False):
        actual = self.headers.get("Authorization", "").encode()
        if hmac.compare_digest(actual, expected):
            return True
        headers = {"WWW-Authenticate": 'Basic realm="Sticky Meetings"'} if dashboard else {}
        self.respond(401, "Authentication required", headers=headers)
        return False

    def dashboard(self):
        credentials = base64.b64encode(("meetings:" + os.environ["DASHBOARD_PASSWORD"]).encode())
        return self.authorized(b"Basic " + credentials, dashboard=True)

    def html(self, title, content):
        self.respond(200, page(title, content), "text/html; charset=utf-8")

    def do_PUT(self):
        match = re.fullmatch(f"/api/recordings/({ID})", urlsplit(self.path).path)
        if not match:
            self.respond(404)
            return
        if not self.authorized(("Bearer " + os.environ["UPLOAD_TOKEN"]).encode()):
            return
        try:
            length = int(self.headers.get("Content-Length", ""))
        except ValueError:
            self.respond(411, "Content-Length required")
            return
        if not 44 < length <= MAX_BYTES:
            self.respond(413, "Invalid recording size")
            return
        meeting = DATA / match[1]
        try:
            with tempfile.TemporaryDirectory(dir=DATA, prefix=".upload-") as directory:
                staging = Path(directory) / "meeting"
                staging.mkdir()
                audio = staging / "audio.wav"
                with audio.open("wb") as file:
                    remaining = length
                    while remaining:
                        block = self.rfile.read(min(remaining, 65536))
                        if not block:
                            self.respond(400, "Incomplete audio")
                            return
                        file.write(block)
                        remaining -= len(block)
                    file.flush()
                    os.fsync(file.fileno())
                try:
                    with wave.open(str(audio), "rb") as wav:
                        if ((wav.getnchannels(), wav.getsampwidth(), wav.getframerate()) != (1, 2, 16000)
                                or not 0 < wav.getnframes() * 2 <= length - 44):
                            raise ValueError("Invalid PCM format or size")
                        frames_left = wav.getnframes()
                        while frames_left:
                            frames = min(frames_left, 32768)
                            if len(wav.readframes(frames)) != frames * 2:
                                raise ValueError("Truncated PCM data")
                            frames_left -= frames
                except (wave.Error, EOFError, ValueError):
                    self.respond(422, "Expected mono 16 kHz 16-bit PCM WAV")
                    return
                write_json(staging / "state.json", {
                    "status": "queued", "received": datetime.now(timezone.utc).isoformat(),
                })
                with LOCK:
                    if meeting.exists():
                        self.respond(200, "Already received")
                        return
                    staging.rename(meeting)
                WAKE.set()
        except TimeoutError:
            self.respond(408, "Upload timed out")
            return
        self.respond(201, "Queued")

    def do_GET(self):
        path = urlsplit(self.path).path
        if path == "/health":
            self.respond(200, "ok")
            return
        if not self.dashboard():
            return
        if path == "/":
            rows = sorted(((read_json(p), p.parent.name) for p in meeting_paths()),
                          key=lambda row: row[0]["received"], reverse=True)
            cards = "".join(
                f'<article><h2><a href="/meetings/{name}">{escape(state["received"][:16].replace("T", " "))} UTC</a></h2>'
                f'<small>{escape(state["status"].capitalize())}</small></article>'
                for state, name in rows
            )
            self.html("Meetings", "<h1>Sticky Meetings</h1>" + (cards or "<p>Record a meeting on your Sticky to get started.</p>"))
            return
        match = re.fullmatch(f"/meetings/({ID})(/audio)?", path)
        if not match or not (DATA / match[1] / "state.json").is_file():
            self.respond(404)
            return
        meeting = DATA / match[1]
        if match[2]:
            with (meeting / "audio.wav").open("rb") as audio:
                self.send_response(200)
                self.send_header("Content-Type", "audio/wav")
                self.send_header("Content-Disposition", f'attachment; filename="{match[1]}.wav"')
                self.send_header("Content-Length", str(os.fstat(audio.fileno()).st_size))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                shutil.copyfileobj(audio, self.wfile)
            return
        self.show_meeting(meeting)

    def show_meeting(self, meeting):
        state = read_json(meeting / "state.json")
        status = state["status"]
        content = (f'<a href="/">All meetings</a><h1>Meeting notes</h1>'
                   f'<p>{escape(state["received"][:16].replace("T", " "))} UTC · {escape(status.capitalize())}</p>'
                   f'<a href="/meetings/{meeting.name}/audio">Download recording</a>')
        if status == "failed":
            content += (f'<p>{escape(state["error"])}</p><form method="post" action="/meetings/{meeting.name}/retry">'
                        '<button name="retry" value="yes">Retry processing</button></form>')
        elif status in ("queued", "processing"):
            content += '<p><a href="">Refresh status</a></p>'
        if status == "ready":
            notes = read_json(meeting / "notes.json")
            content += f'<section><h2>Summary</h2><p>{escape(notes["summary"])}</p></section>'
            decisions = "".join(f'<li>{escape(value)}</li>' for value in notes["decisions"])
            content += '<section><h2>Decisions</h2>' + (f'<ul>{decisions}</ul>' if decisions else '<p>No decisions recorded.</p>') + '</section>'
            tasks = "".join(
                f'<li><strong>{escape(task["task"])}</strong><br>'
                f'{escape(task["owner"] or "Unassigned")} · {escape(task["due"] or "No due date")}'
                f'<blockquote>{escape(task["evidence"])}</blockquote></li>'
                for task in notes["tasks"]
            )
            content += '<section><h2>Proposed assignments</h2>' + (f'<ul>{tasks}</ul>' if tasks else '<p>No action items recorded.</p>') + '</section>'
        transcript = meeting / "transcript.json"
        if transcript.is_file():
            lines = "".join(
                f'<p><time>{int(s["start"]) // 60:02}:{int(s["start"]) % 60:02}</time> {escape(s["text"])}</p>'
                for s in read_json(transcript)
            )
            content += '<section><details><summary>Transcript</summary>' + (lines or '<p>No speech detected.</p>') + '</details></section>'
        self.html("Meeting notes", content)

    def do_POST(self):
        match = re.fullmatch(f"/meetings/({ID})/retry", urlsplit(self.path).path)
        if not match or not (DATA / match[1] / "state.json").is_file():
            self.respond(404)
            return
        if not self.dashboard():
            return
        # Browsers mark external form submissions as cross-site.
        if self.headers.get("Sec-Fetch-Site") in ("cross-site", "same-site"):
            self.respond(403)
            return
        path = DATA / match[1] / "state.json"
        with LOCK:
            state = read_json(path)
            if state["status"] == "failed":
                state["status"] = "queued"
                write_json(path, state)
        WAKE.set()
        self.respond(303, headers={"Location": f"/meetings/{match[1]}"})


def main():
    for name in ("UPLOAD_TOKEN", "DASHBOARD_PASSWORD"):
        if len(os.getenv(name, "")) < 24:
            raise SystemExit(f"{name} must have at least 24 characters")
    DATA.mkdir(parents=True, exist_ok=True)
    for path in meeting_paths():
        state = read_json(path)
        if state["status"] == "processing":
            state["status"] = "queued"
            write_json(path, state)
    server = ThreadingHTTPServer(("0.0.0.0", int(os.getenv("PORT", "8765"))), Handler)
    threading.Thread(target=worker, daemon=True).start()
    server.serve_forever()


if __name__ == "__main__":
    main()
