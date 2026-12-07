import base64
import hmac
import json
import logging
import os
import re
import shutil
import tempfile
import textwrap
import threading
import time
import unicodedata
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
SCREEN_COLUMNS = 54
SCREEN_LINES = 8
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
    return sorted(DATA.glob(f'{"[0-9a-f]" * 32}/state.json'))


def sorted_meetings():
    return sorted(((read_json(path), path.parent.name) for path in meeting_paths()),
                  key=lambda row: (row[0]["received"], row[1]), reverse=True)


def stamp(state):
    return state["received"][:16].replace("T", " ") + " UTC"


def screen_page(text, page_index):
    text = text.translate(str.maketrans("‘’“”–—", "''\"\"--"))
    text = unicodedata.normalize("NFKD", text)
    lines = []
    for paragraph in text.splitlines():
        printable = "".join(char if 32 <= ord(char) < 127 else "?"
                            for char in paragraph if not unicodedata.combining(char))
        lines.extend(textwrap.wrap(printable, SCREEN_COLUMNS) or [""])
    lines = lines or [""]
    pages = (len(lines) + SCREEN_LINES - 1) // SCREEN_LINES
    page_index = min(page_index, pages - 1)
    start = page_index * SCREEN_LINES
    return page_index, pages, "\n".join(lines[start:start + SCREEN_LINES])


def worker():
    while True:
        WAKE.clear()
        for path in meeting_paths():
            with LOCK:
                if not path.is_file():
                    continue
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

    def device(self):
        return self.authorized(("Bearer " + os.environ["UPLOAD_TOKEN"]).encode())

    def html(self, title, content):
        self.respond(200, page(title, content), "text/html; charset=utf-8")

    def do_PUT(self):
        path = urlsplit(self.path).path
        task = re.fullmatch(f"/api/library/({ID})/tasks/([0-9]{{1,8}})/(done|open)", path)
        if task:
            if self.device():
                self.set_task_state(task[1], int(task[2]), task[3] == "done")
            return
        match = re.fullmatch(f"/api/recordings/({ID})", path)
        if not match:
            self.respond(404)
            return
        if not self.device():
            return
        deleted = DATA / ".deleted" / match[1]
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
                    if deleted.is_dir():
                        result = (410, "Recording deleted")
                    elif meeting.exists():
                        result = (200, "Already received")
                    else:
                        staging.rename(meeting)
                        result = (201, "Queued")
                        WAKE.set()
        except TimeoutError:
            self.respond(408, "Upload timed out")
            return
        self.respond(*result)

    def set_task_state(self, meeting_id, index, done):
        meeting = DATA / meeting_id
        state_path = meeting / "state.json"
        with LOCK:
            result = (404, "Task not found")
            if state_path.is_file():
                state = read_json(state_path)
                if state["status"] == "ready":
                    notes = read_json(meeting / "notes.json")
                    if index < len(notes["tasks"]):
                        notes["tasks"][index]["done"] = done
                        write_json(meeting / "notes.json", notes)
                        result = (200, "Saved")
        self.respond(*result)

    def do_DELETE(self):
        match = re.fullmatch(f"/api/library/({ID})", urlsplit(self.path).path)
        if not match:
            self.respond(404)
            return
        if not self.device():
            return
        meeting = DATA / match[1]
        deleted = DATA / ".deleted" / match[1]
        with LOCK:
            if deleted.is_dir():
                result = (200, "Deleted")
            elif not (meeting / "state.json").is_file():
                result = (404, "Recording not found")
            elif read_json(meeting / "state.json")["status"] == "processing":
                result = (409, "Try again after processing")
            else:
                deleted.parent.mkdir(exist_ok=True)
                meeting.rename(deleted)
                result = (200, "Deleted")
            if result[0] == 200:
                # Keep an empty tombstone so a delayed upload cannot recreate the meeting.
                for file in deleted.iterdir():
                    file.unlink()
        self.respond(*result)

    def get_library(self, path):
        if not self.device():
            return
        listing = re.fullmatch(r"/api/library/list/([0-9]{1,8})", path)
        all_tasks = re.fullmatch(r"/api/library/tasks/([0-9]{1,8})/([0-9]{1,8})", path)
        summary = re.fullmatch(f"/api/library/({ID})/summary/([0-9]{{1,8}})", path)
        task = re.fullmatch(f"/api/library/({ID})/tasks/([0-9]{{1,8}})/([0-9]{{1,8}})", path)
        result = (404, "Not found")
        with LOCK:
            if listing:
                rows = sorted_meetings()
                if rows:
                    index = min(int(listing[1]), len(rows) - 1)
                    state, name = rows[index]
                    result = (200, "\t".join(map(str, (index, len(rows), name,
                                                        state["status"], stamp(state)))))
                else:
                    result = (200, "0\t0")
            elif all_tasks:
                items = []
                for state, name in sorted_meetings():
                    if state["status"] == "ready":
                        notes = read_json(DATA / name / "notes.json")
                        items.extend((item, name, task_index, stamp(state))
                                     for task_index, item in enumerate(notes["tasks"]))
                if not items:
                    result = (200, "0\t0")
                else:
                    index = min(int(all_tasks[1]), len(items) - 1)
                    item, name, task_index, received = items[index]
                    result = (200, self.task_notes(item, index, len(items), int(all_tasks[2]),
                                                   name, task_index, received))
            elif summary or task:
                match = summary or task
                meeting = DATA / match[1]
                if (meeting / "state.json").is_file():
                    state = read_json(meeting / "state.json")
                    if state["status"] != "ready":
                        result = (409, state["status"])
                    else:
                        notes = read_json(meeting / "notes.json")
                        result = (200, self.library_notes(notes, int(match[2]),
                                                         int(task[3]) if task else None))
        self.respond(*result)

    @staticmethod
    def library_notes(notes, index, task_page):
        tasks = notes["tasks"]
        if task_page is None:
            text = notes["summary"]
            if notes["decisions"]:
                text += "\n\nDecisions\n" + "\n".join("- " + line for line in notes["decisions"])
            index, pages, text = screen_page(text, index)
            return f"{index}\t{pages}\t{len(tasks)}\n{text}"
        if not tasks:
            return "0\t0"
        index = min(index, len(tasks) - 1)
        return Handler.task_notes(tasks[index], index, len(tasks), task_page)

    @staticmethod
    def task_notes(task, index, count, task_page, name="", task_index=0, received=""):
        text = (f'{task["task"]}\n\nOwner: {task["owner"] or "Unassigned"}\n'
                f'Due: {task["due"] or "No due date"}')
        if received:
            text += f"\nMeeting: {received}"
        task_page, pages, text = screen_page(text, task_page)
        return (f'{index}\t{count}\t{int(task.get("done", False))}\t{task_page}\t{pages}'
                f'\t{name}\t{task_index}\n{text}')

    def do_GET(self):
        path = urlsplit(self.path).path
        if path == "/health":
            self.respond(200, "ok")
            return
        if path.startswith("/api/library/"):
            self.get_library(path)
            return
        if not self.dashboard():
            return
        if path == "/":
            with LOCK:
                rows = sorted_meetings()
            cards = "".join(
                f'<article><h2><a href="/meetings/{name}">{escape(stamp(state))}</a></h2>'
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
            try:
                audio = (meeting / "audio.wav").open("rb")
            except FileNotFoundError:
                self.respond(404)
                return
            with audio:
                self.send_response(200)
                self.send_header("Content-Type", "audio/wav")
                self.send_header("Content-Disposition", f'attachment; filename="{match[1]}.wav"')
                self.send_header("Content-Length", str(os.fstat(audio.fileno()).st_size))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                shutil.copyfileobj(audio, self.wfile)
            return
        try:
            self.show_meeting(meeting)
        except FileNotFoundError:
            self.respond(404)

    def show_meeting(self, meeting):
        state = read_json(meeting / "state.json")
        status = state["status"]
        content = (f'<a href="/">All meetings</a><h1>Meeting notes</h1>'
                   f'<p>{escape(stamp(state))} · {escape(status.capitalize())}</p>'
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
                f'<li><strong>{escape(task["task"])}</strong>'
                f'{" (Complete)" if task.get("done") else " (Open)"}<br>'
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
            if not path.is_file():
                self.respond(404)
                return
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
    for deleted in (DATA / ".deleted").glob("[0-9a-f]" * 32):
        for file in deleted.iterdir():
            file.unlink()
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
