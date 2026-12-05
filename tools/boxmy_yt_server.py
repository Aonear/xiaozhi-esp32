#!/usr/bin/env python3
"""Server musik YouTube kecil untuk Boxmy (C3). Jalan di HP lewat Termux atau di PC.
   C3 memanggil:  GET /find?q=judul+lagu  ->  {"id": "...", "title": "..."}   (balas setelah audio benar-benar mengalir)
                  GET /a/<id>             ->  aliran audio WebM/Opus
   Audio diambil oleh yt-dlp sendiri (bukan diteruskan manual), supaya lolos pemeriksaan YouTube.
   Hanya pustaka standar Python + yt-dlp."""
import json, os, select, shutil, socket, subprocess, sys, threading, time, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(os.environ.get("BOXMY_PORT", "8787"))
YTDLP = os.environ.get("YTDLP", "yt-dlp")
BEACON = os.environ.get("BOXMY_BEACON", "0") == "1"   # siaran UDP; default MATI (hemat baterai). C3 di hotspot HP cukup pakai alamat gateway.
WAKE = os.environ.get("BOXMY_WAKE", "demand")          # demand = kunci CPU hanya saat ada permintaan lagu | always | never
WAKE_HOLD = 120                                         # detik kunci CPU dipertahankan setelah aktivitas terakhir
FIRST_BYTES_TIMEOUT = 40          # detik menunggu data audio pertama
ACTIVE = [0]                      # jumlah aliran /a/ yang sedang dikirim (wake-lock tetap menyala)
STREAMS = {}                      # id -> {"proc", "first", "title", "t"}
LOCK = threading.Lock()


_wake = {"on": False, "t": 0.0}


def wake_touch():
    """Kunci CPU (termux-wake-lock) hanya selama ada aktivitas lagu; dilepas otomatis setelah WAKE_HOLD detik sepi."""
    if WAKE == "never" or not shutil.which("termux-wake-lock"):
        return
    _wake["t"] = time.time()
    if not _wake["on"]:
        subprocess.run(["termux-wake-lock"], capture_output=True)
        _wake["on"] = True
        log("wake-lock ON")


def wake_loop():
    while True:
        time.sleep(15)
        if WAKE == "demand" and _wake["on"] and time.time() - _wake["t"] > WAKE_HOLD and not STREAMS and ACTIVE[0] == 0:
            subprocess.run(["termux-wake-unlock"], capture_output=True)
            _wake["on"] = False
            log("wake-lock OFF (sepi)")


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, flush=True)


def base_cmd():
    cmd = [YTDLP, "--no-warnings", "--no-playlist"]
    if shutil.which("node"):
        cmd += ["--js-runtimes", "node"]
    return cmd


def search(q):
    """Cari id + judul dengan cepat (tanpa ekstraksi format)."""
    q = q.strip()
    if "youtube.com/" in q or "youtu.be/" in q:
        target = q
    elif len(q) == 11 and " " not in q:
        target = "https://www.youtube.com/watch?v=" + q
    else:
        target = "ytsearch1:" + q
    p = subprocess.run(base_cmd() + ["--flat-playlist", "-j", target], capture_output=True, text=True, timeout=60)
    if p.returncode != 0 or not p.stdout.strip():
        err = (p.stderr or "").strip().splitlines()[-1:] or ["pencarian gagal"]
        raise RuntimeError(err[0][:200])
    info = json.loads(p.stdout.strip().splitlines()[0])
    return info.get("id"), info.get("title", "")


def spawn(vid):
    cmd = base_cmd() + ["-q", "-f", "251/bestaudio[acodec=opus]/bestaudio", "--retries", "3", "-o", "-",
                        "https://www.youtube.com/watch?v=" + vid]
    return subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, preexec_fn=lambda: os.nice(5))


def start_stream(vid, title):
    """Jalankan yt-dlp dan tunggu data audio pertama; kembalikan True kalau mengalir."""
    proc = spawn(vid)
    fd = proc.stdout.fileno()
    deadline = time.time() + FIRST_BYTES_TIMEOUT
    first = b""
    while time.time() < deadline and not first:
        r, _, _ = select.select([fd], [], [], 1.0)
        if r:
            first = os.read(fd, 65536)
            if not first:
                break
        elif proc.poll() is not None:
            break
    if not first:
        err = b""
        try:
            proc.kill()
            err = proc.stderr.read()
        except Exception:
            pass
        last = (err.decode(errors="replace").strip().splitlines() or ["tidak ada data audio"])[-1]
        raise RuntimeError(last[:200])
    with LOCK:
        for k in [k for k, v in STREAMS.items() if time.time() - v["t"] > 600]:
            try:
                STREAMS[k]["proc"].kill()
            except Exception:
                pass
            del STREAMS[k]
        old = STREAMS.pop(vid, None)
        if old:
            try:
                old["proc"].kill()
            except Exception:
                pass
        STREAMS[vid] = {"proc": proc, "first": first, "title": title, "t": time.time()}


def beacon():
    """Siarkan 'BOXMY1 <port>' ke UDP 8788 tiap 2 detik agar C3 menemukan server di WiFi mana pun."""
    msg = ("BOXMY1 %d" % PORT).encode()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    while True:
        targets = {"255.255.255.255"}
        try:                                  # alamat HP di WiFi ini -> siaran subnet x.y.z.255
            t = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            t.connect(("10.255.255.255", 1))
            ip = t.getsockname()[0]
            t.close()
            if ip and not ip.startswith("127."):
                targets.add(".".join(ip.split(".")[:3] + ["255"]))
        except Exception:
            pass
        for a in targets:
            try:
                s.sendto(msg, (a, 8788))
            except Exception:
                pass
        time.sleep(2)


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
        if u.path == "/find" or u.path.startswith("/a/"):
            wake_touch()
        if u.path == "/find":
            q = urllib.parse.parse_qs(u.query).get("q", [""])[0]
            if not q:
                return self.send_json({"error": "q kosong"}, 400)
            try:
                vid, title = search(q)
                start_stream(vid, title)
                r = {"id": vid, "title": title}
            except Exception as e:
                r = {"error": str(e)[:200]}
            log("find", q, "->", r)
            return self.send_json(r, 200 if "id" in r else 502)
        if u.path.startswith("/a/"):
            vid = u.path[3:]
            with LOCK:
                item = STREAMS.pop(vid, None)
            if not item:
                return self.send_json({"error": "id tidak dikenal atau sudah dipakai, panggil /find dulu"}, 404)
            proc = item["proc"]
            sent = 0
            ACTIVE[0] += 1
            try:
                self.send_response(200)
                self.send_header("Content-Type", "audio/webm")
                self.end_headers()
                self.wfile.write(item["first"]); sent += len(item["first"])
                while True:
                    chunk = proc.stdout.read(16384)
                    if not chunk:
                        break
                    self.wfile.write(chunk); sent += len(chunk)
                log("selesai", vid, sent, "byte")
            except (BrokenPipeError, ConnectionResetError):
                log("C3 menutup koneksi", vid, sent, "byte")
            except Exception as e:
                log("gagal kirim", vid, e)
            finally:
                ACTIVE[0] -= 1
                wake_touch()
                try:
                    proc.kill()
                except Exception:
                    pass
            return
        self.send_json({"error": "tidak ada"}, 404)


if __name__ == "__main__":
    log("Boxmy YT server di port", PORT, "| yt-dlp:", shutil.which(YTDLP) or "TIDAK DITEMUKAN", "| node:", shutil.which("node") or "-")
    if BEACON:
        threading.Thread(target=beacon, daemon=True).start()
    if WAKE == "always" and shutil.which("termux-wake-lock"):
        subprocess.run(["termux-wake-lock"], capture_output=True)
    threading.Thread(target=wake_loop, daemon=True).start()
    try:
        ThreadingHTTPServer(("0.0.0.0", PORT), H).serve_forever()
    finally:
        if shutil.which("termux-wake-unlock"):
            subprocess.run(["termux-wake-unlock"], capture_output=True)
