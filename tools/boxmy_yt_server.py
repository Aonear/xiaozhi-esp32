#!/usr/bin/env python3
"""Server musik YouTube kecil untuk Boxmy (C3). Jalan di HP lewat Termux atau di PC.
   C3 memanggil:  GET /find?q=judul+lagu  ->  {"id": "...", "title": "..."}
                  GET /a/<id>             ->  aliran audio WebM/Opus (dibaca C3)
   Hanya pustaka standar Python + yt-dlp."""
import json, os, shutil, subprocess, sys, threading, time, urllib.parse, urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(os.environ.get("BOXMY_PORT", "8787"))
YTDLP = os.environ.get("YTDLP", "yt-dlp")
CACHE = {}                     # id -> {"url","title","headers","t"}
LOCK = threading.Lock()


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, flush=True)


def run_ytdlp(target, with_node):
    cmd = [YTDLP, "-j", "--no-playlist", "--no-warnings", "-f", "251/bestaudio[acodec=opus]/bestaudio", target]
    if with_node:
        cmd[1:1] = ["--js-runtimes", "node"]
    return subprocess.run(cmd, capture_output=True, text=True, timeout=90)


def find(q):
    q = q.strip()
    if q.startswith("http") or (len(q) == 11 and " " not in q):
        target = q
    else:
        target = "ytsearch1:" + q
    tries = [True, False] if shutil.which("node") else [False]
    last = ""
    for with_node in tries:
        p = run_ytdlp(target, with_node)
        if p.returncode == 0 and p.stdout.strip():
            info = json.loads(p.stdout.strip().splitlines()[0])
            url = info.get("url")
            if not url and info.get("requested_formats"):
                url = info["requested_formats"][0].get("url")
            if url:
                vid = info.get("id")
                with LOCK:
                    CACHE[vid] = {"url": url, "title": info.get("title", ""), "headers": info.get("http_headers") or {}, "t": time.time()}
                    for k in [k for k, v in CACHE.items() if time.time() - v["t"] > 3 * 3600]:
                        del CACHE[k]
                return {"id": vid, "title": info.get("title", "")}
        last = (p.stderr or "").strip().splitlines()[-1:] or ["yt-dlp gagal"]
        last = last[0]
    return {"error": last[:200]}


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, fmt, *args):
        log(self.address_string(), fmt % args)

    def send_json(self, obj, code=200):
        b = json.dumps(obj, ensure_ascii=True).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        if u.path == "/ping":
            return self.send_json({"ok": True})
        if u.path == "/find":
            q = urllib.parse.parse_qs(u.query).get("q", [""])[0]
            if not q:
                return self.send_json({"error": "q kosong"}, 400)
            try:
                r = find(q)
            except Exception as e:
                r = {"error": str(e)[:200]}
            log("find", q, "->", r)
            return self.send_json(r, 200 if "id" in r else 502)
        if u.path.startswith("/a/"):
            vid = u.path[3:]
            with LOCK:
                item = CACHE.get(vid)
            if not item:
                return self.send_json({"error": "id tidak dikenal, panggil /find dulu"}, 404)
            hdr = dict(item["headers"])
            hdr["Range"] = "bytes=0-"
            try:
                with urllib.request.urlopen(urllib.request.Request(item["url"], headers=hdr), timeout=30) as r:
                    self.send_response(200)
                    self.send_header("Content-Type", "audio/webm")
                    self.end_headers()
                    sent = 0
                    while True:
                        chunk = r.read(8192)
                        if not chunk:
                            break
                        self.wfile.write(chunk)
                        sent += len(chunk)
                    log("selesai", vid, sent, "byte")
            except (BrokenPipeError, ConnectionResetError):
                log("C3 menutup koneksi", vid)
            except Exception as e:
                log("gagal proxy", vid, e)
            return
        self.send_json({"error": "tidak ada"}, 404)


if __name__ == "__main__":
    log("Boxmy YT server di port", PORT, "| yt-dlp:", shutil.which(YTDLP) or "TIDAK DITEMUKAN", "| node:", shutil.which("node") or "-")
    ThreadingHTTPServer(("0.0.0.0", PORT), H).serve_forever()
