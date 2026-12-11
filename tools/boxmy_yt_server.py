#!/usr/bin/env python3
"""Server musik YouTube kecil untuk Boxmy (C3). Jalan di HP lewat Termux atau di PC.
   C3 memanggil:  GET /find?q=judul+lagu  ->  {"id": "...", "title": "..."}   (balas setelah audio benar-benar mengalir)
                  GET /a/<id>             ->  aliran audio WebM/Opus
   Audio diambil oleh yt-dlp sendiri (bukan diteruskan manual), supaya lolos pemeriksaan YouTube.
   Simpan offline: lagu yang diputar sampai habis disalin ke ~/boxmy_musik sebagai MP3 (butuh ffmpeg) + lirik .lrc (LRCLIB).
   Slot 2 mengambilnya lewat /sync/list, /sync/mp3/<id>, /sync/lrc/<id>, /sync/done/<id>.
   Hanya pustaka standar Python + yt-dlp + ffmpeg."""
import html.parser, json, os, queue, re, select, shutil, socket, subprocess, sys, threading, time, unicodedata, urllib.parse, urllib.request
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
SAVE = os.environ.get("BOXMY_SAVE", "on") != "off"      # off = tanpa simpan offline
KEEP = os.environ.get("BOXMY_KEEP", "0") == "1"         # 1 = berkas tetap di HP setelah disalin ke SD
LIB = os.environ.get("BOXMY_DIR") or os.path.join(os.path.expanduser("~"), "boxmy_musik")
MAX_MP3 = 9_500_000               # slot 2 tidak memutar berkas > ~10 MB
INDEX = {}                        # id -> {"name","title","size","lrc","synced","ok"}
JOBS = queue.Queue()
PENDING = [0]                     # jumlah lagu menunggu / sedang dikonversi


CLIENTS = {}                      # ip -> waktu terakhir minta /sync (untuk keepalive)


def keepalive():
    """Selama C3 sedang menyinkron, kirim paket UDP kecil ke C3 tiap 1,5 detik: menjaga Wi-Fi HP tidak tidur dan
    menyegarkan tabel ARP di C3 (gejala: 'No route to host' / 'open gagal' di tengah unduhan)."""
    sk = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    while True:
        time.sleep(1.5)
        now = time.time()
        for ip, t in list(CLIENTS.items()):
            if now - t > 90:
                CLIENTS.pop(ip, None)
                continue
            try:
                sk.sendto(b"k", (ip, 9))
            except OSError:
                pass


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


# ---------------- simpan offline (MP3 + lirik) untuk sinkron ke slot 2 ----------------
def idx_path():
    return os.path.join(LIB, "index.json")


def idx_load():
    try:
        with open(idx_path()) as f:
            INDEX.update(json.load(f))
    except Exception:
        pass


def idx_save():
    try:
        tmp = idx_path() + ".tmp"
        with open(tmp, "w") as f:
            json.dump(INDEX, f)
        os.replace(tmp, idx_path())
    except Exception as e:
        log("indeks gagal disimpan", e)


NOISE = re.compile(r"\b(official|video|lyrics?|lirik|audio|mv|m/v|hd|4k|hq|remastered|visualizer|live)\b", re.I)


def split_title(title):
    """Judul YouTube -> (artis, lagu) bersih, mirip pembersih judul di C3."""
    t = re.sub(r"\[[^\]]*\]|\([^)]*\)|\{[^}]*\}", " ", title)
    t = t.split("|")[0]
    t = NOISE.sub(" ", t)
    t = re.sub(r"\s+", " ", t).strip(" -_")
    if " - " in t:
        a, b = t.split(" - ", 1)
        a = re.split(r"\s*(?:,|&|feat\.?|ft\.?|x)\s+", a.strip(), maxsplit=1)[0]
        return a.strip(), b.strip()
    return "", t


def safe_name(artist, track, vid):
    raw = (artist + " - " + track) if artist and track else (track or artist)
    raw = unicodedata.normalize("NFKD", raw).encode("ascii", "ignore").decode()
    raw = re.sub(r'[\\/:*?"<>|]+', " ", raw)
    raw = re.sub(r"\s+", " ", raw).strip(" .-_")[:44].strip(" .-_")
    if len(raw) < 3:
        raw = "Lagu " + vid
    used = {v.get("name") for v in INDEX.values()}
    name = raw
    if name in used:
        name = raw[:38].strip() + " " + vid[:5]
    return name


def fetch_lrc(artist, track):
    def get(u):
        rq = urllib.request.Request(u, headers={"User-Agent": "BoxmyServer/1.0"})
        with urllib.request.urlopen(rq, timeout=15) as r:
            return json.loads(r.read().decode("utf-8", "replace"))
    q = urllib.parse.quote
    tries = []
    if artist and track:
        tries.append("https://lrclib.net/api/get?artist_name=%s&track_name=%s" % (q(artist), q(track)))
    tries.append("https://lrclib.net/api/search?q=" + q((artist + " " + track).strip()))
    for u in tries:
        try:
            d = get(u)
            for it in (d if isinstance(d, list) else [d]):
                if isinstance(it, dict) and (it.get("syncedLyrics") or "").count("[") >= 3:
                    return it["syncedLyrics"]
        except Exception:
            continue
    return ""


def convert(src, dst, bitrate, mono=False):
    cmd = ["ffmpeg", "-y", "-loglevel", "error", "-i", src, "-vn", "-map_metadata", "-1",
           "-ac", "1" if mono else "2", "-ar", "44100", "-b:a", bitrate, "-id3v2_version", "0", dst]
    p = subprocess.run(cmd, capture_output=True, preexec_fn=lambda: os.nice(10))
    return p.returncode == 0 and os.path.exists(dst)


def save_worker():
    while True:
        vid, title, src = JOBS.get()
        try:
            wake_touch()
            artist, track = split_title(title)
            name = safe_name(artist, track, vid)
            dst = os.path.join(LIB, name + ".mp3")
            ok = convert(src, dst, "128k")
            if ok and os.path.getsize(dst) > MAX_MP3:
                ok = convert(src, dst, "64k", True)
            if ok and os.path.getsize(dst) > MAX_MP3:
                ok = False
            if not ok:
                log("simpan gagal/terlalu besar:", title)
                if os.path.exists(dst):
                    os.remove(dst)
                INDEX[vid] = {"name": name, "title": title, "size": 0, "lrc": 0, "synced": True, "ok": False}
            else:
                lrc = fetch_lrc(artist, track)
                lsz = 0
                if lrc:
                    with open(os.path.join(LIB, name + ".lrc"), "w", encoding="utf-8") as f:
                        f.write(lrc)
                    lsz = len(lrc.encode("utf-8"))
                INDEX[vid] = {"name": name, "title": title, "size": os.path.getsize(dst), "lrc": lsz, "synced": False, "ok": True}
                log("tersimpan:", name, INDEX[vid]["size"], "byte, lirik", lsz)
            idx_save()
        except Exception as e:
            log("simpan error", title, e)
        finally:
            try:
                os.remove(src)
            except Exception:
                pass
            PENDING[0] -= 1
            wake_touch()


def enqueue_save(vid, title, src):
    if vid in INDEX:                                   # sudah pernah disimpan / disalin
        try:
            os.remove(src)
        except Exception:
            pass
        return
    try:                                               # lagu sama dengan id video lain (judul/nama sama): jangan simpan dua kali
        artist, track = split_title(title)
        key = re.sub(r"[^a-z0-9]", "", safe_name(artist, track, vid).lower())
        for v in INDEX.values():
            if v.get("ok") and re.sub(r"[^a-z0-9]", "", str(v.get("name", "")).lower()) == key:
                os.remove(src)
                return
    except Exception:
        pass
    PENDING[0] += 1
    JOBS.put((vid, title, src))


# ---------------- e-book dari Telegram: /buku <link> atau /buku <judul + teks> ----------------
BOOK_MAX = 400_000                                    # batas teks per buku (byte)
ASCII_MAP = {"\u2018": "'", "\u2019": "'", "\u201c": '"', "\u201d": '"', "\u2013": "-", "\u2014": "-", "\u2026": "...", "\u00a0": " ", "\u2022": "*"}


def ascii_text(t):
    for a, b in ASCII_MAP.items():
        t = t.replace(a, b)
    return unicodedata.normalize("NFKD", t).encode("ascii", "ignore").decode()


class ArticleText(html.parser.HTMLParser):
    """Ambil judul + paragraf dari halaman web (abaikan script, menu, iklan)."""
    SKIP = {"script", "style", "nav", "header", "footer", "aside", "form", "noscript", "svg", "iframe"}
    BLOCK = {"p", "h1", "h2", "h3", "h4", "li", "blockquote", "div", "br", "tr", "article", "section"}

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.skip = 0
        self.title = ""
        self.in_title = False
        self.parts = []

    def handle_starttag(self, tag, attrs):
        if tag in self.SKIP:
            self.skip += 1
        elif tag == "title":
            self.in_title = True
        elif tag in self.BLOCK:
            self.parts.append("\n")

    def handle_endtag(self, tag):
        if tag in self.SKIP and self.skip:
            self.skip -= 1
        elif tag == "title":
            self.in_title = False
        elif tag in self.BLOCK:
            self.parts.append("\n")

    def handle_data(self, data):
        if self.in_title:
            self.title += data
        elif not self.skip:
            self.parts.append(data)


def html_to_book(raw):
    p = ArticleText()
    p.feed(raw)
    lines = [re.sub(r"\s+", " ", ln).strip() for ln in "".join(p.parts).split("\n")]
    lines = [ln for ln in lines if len(ln) >= 3]
    return re.sub(r"\s+", " ", p.title).strip(), "\n\n".join(lines)


def book_make(d):
    if d.get("url"):
        url = str(d["url"]).strip()
        if not re.match(r"^https?://", url):
            raise ValueError("link tidak valid")
        req = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0 (Linux; Android 13) Boxmy"})
        with urllib.request.urlopen(req, timeout=15) as resp:
            ctype = resp.headers.get("Content-Type", "")
            data = resp.read(2_000_000)
            m = re.search(r"charset=([\w-]+)", ctype, re.I) or re.search(rb"charset=[\"']?([\w-]+)", data[:4096], re.I)
            cs = (m.group(1).decode() if isinstance(m.group(1), bytes) else m.group(1)) if m else "utf-8"
        try:
            raw = data.decode(cs, "replace")
        except LookupError:
            raw = data.decode("utf-8", "replace")
        if "html" in ctype.lower() or raw.lstrip()[:15].lower().startswith(("<!doctype", "<html")):
            title, text = html_to_book(raw)
        else:
            title, text = "", raw
        if not title:
            title = re.sub(r"^https?://(www\.)?", "", url)[:40]
    else:
        title = str(d.get("title") or "").strip()
        text = str(d.get("text") or "").strip()
        if not text:
            raise ValueError("teks kosong")
        if not title:
            title = text.split("\n", 1)[0][:40]
    title = ascii_text(title).strip()[:60] or "Buku"
    text = ascii_text(text).replace("\r", "")
    if len(text.strip()) < 20:
        raise ValueError("isi terlalu pendek")
    body = (title + "\n\n" + text).encode("ascii", "ignore")[:BOOK_MAX]
    return title, body


def book_save(title, body):
    raw = re.sub(r"[^A-Za-z0-9 ]+", " ", title)
    raw = re.sub(r"\s+", " ", raw).strip()[:28].strip() or "Buku"
    vid = "bk%08x" % (zlib_crc(body) & 0xFFFFFFFF)
    name = "BK_" + raw
    if any(v.get("name") == name for k, v in INDEX.items() if k != vid):
        name = name[:23] + "_" + vid[2:6]
    os.makedirs(LIB, exist_ok=True)
    with open(os.path.join(LIB, name + ".lrc"), "wb") as f:       # slot 2 menyalin lewat jalur "lrc", lalu menamainya /buku/<nama>.txt
        f.write(body)
    INDEX[vid] = {"name": name, "title": title, "size": 0, "lrc": len(body), "synced": False, "ok": True}
    idx_save()
    log("buku tersimpan:", name, len(body), "byte")
    return name


def apps_book_poll():
    """/buku dari Telegram: C3 menitipkan ke antrean Apps Script (tanpa perlu menemukan server di LAN), server ini mengambilnya.
    Butuh berkas ~/.boxmy_apps berisi 2 baris: URL Apps Script, lalu token (JANGAN dimasukkan ke GitHub)."""
    cfg = os.path.join(os.path.expanduser("~"), ".boxmy_apps")
    if not os.path.exists(cfg):
        log("antrean /buku Telegram nonaktif (buat ~/.boxmy_apps: baris 1 URL Apps Script, baris 2 token)")
        return
    lines = [x.strip() for x in open(cfg, encoding="utf-8").read().splitlines() if x.strip()]
    if len(lines) < 2:
        log("~/.boxmy_apps harus 2 baris: URL lalu token")
        return
    url, tok = lines[0], lines[1]
    log("antrean /buku Telegram aktif")
    while True:
        try:
            q = urllib.parse.urlencode({"token": tok, "buku": "next"})
            with urllib.request.urlopen(url + ("&" if "?" in url else "?") + q, timeout=40) as r:
                job = json.loads(r.read().decode("utf-8", "replace") or "{}")
            if job and (job.get("url") or job.get("text")):
                try:
                    title, body = book_make(job)
                    name = book_save(title, body)
                    msg = "Buku '%s' disimpan di HP. Di slot 2 ketuk Sinkron untuk memasukkannya ke SD (folder /buku)." % name[3:]
                except Exception as e:
                    log("buku gagal:", e)
                    msg = "Gagal membuat buku: %s" % e
                req = urllib.request.Request(url, data=json.dumps({"token": tok, "pesan": msg}).encode(), headers={"Content-Type": "application/json"})
                urllib.request.urlopen(req, timeout=40).read()
                continue
        except Exception as e:
            log("cek antrean buku gagal:", e)
        time.sleep(20)


def zlib_crc(b):
    import zlib
    return zlib.crc32(b)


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

    def send_text(self, text, code=200):
        b = text.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def do_sync(self, u):
        wake_touch()
        parts = u.path.split("/")                       # ['', 'sync', op, id]
        op = parts[2] if len(parts) > 2 else ""
        vid = parts[3] if len(parts) > 3 else ""
        if op == "list":
            rows = [(k, v) for k, v in INDEX.items() if v.get("ok") and not v.get("synced")][:30]
            out = ["#%d" % PENDING[0]] + ["%s|%d|%d|%s" % (k, v["size"], v["lrc"], v["name"]) for k, v in rows]
            return self.send_text("\n".join(out) + "\n")
        it = INDEX.get(vid)
        if not it or not it.get("ok"):
            return self.send_text("tidak ada", 404)
        if op == "done":
            it["synced"] = True
            if not KEEP:
                for ext in (".mp3", ".lrc"):
                    try:
                        os.remove(os.path.join(LIB, it["name"] + ext))
                    except Exception:
                        pass
            idx_save()
            log("disalin ke SD:", it["name"])
            return self.send_text("ok")
        if op in ("mp3", "lrc"):
            path = os.path.join(LIB, it["name"] + "." + op)
            try:
                total = os.path.getsize(path)
                q = urllib.parse.parse_qs(u.query)
                off = max(0, min(int(q.get("o", ["0"])[0]), total))        # potongan: ?o=awal&n=panjang (slot 2 mengunduh per 32 KB)
                size = max(0, min(int(q.get("n", [str(total - off)])[0]), total - off))
                ACTIVE[0] += 1
                try:
                    self.send_response(200)
                    self.send_header("Content-Type", "audio/mpeg" if op == "mp3" else "text/plain; charset=utf-8")
                    self.send_header("Content-Length", str(size))
                    self.end_headers()
                    with open(path, "rb") as f:
                        f.seek(off)
                        left = size
                        while left > 0:
                            c = f.read(min(16384, left))
                            if not c:
                                break
                            self.wfile.write(c)
                            left -= len(c)
                finally:
                    ACTIVE[0] -= 1
                    wake_touch()
            except (BrokenPipeError, ConnectionResetError):
                log("sinkron terputus", it["name"])
            except Exception:
                return self.send_text("tidak ada", 404)
            return
        self.send_text("tidak ada", 404)

    def do_POST(self):
        u = urllib.parse.urlparse(self.path)
        if u.path != "/book/add":
            return self.send_text("tidak ada", 404)
        wake_touch()
        try:
            n = int(self.headers.get("Content-Length", "0") or 0)
            if n <= 0 or n > 600_000:
                return self.send_text("ukuran salah", 400)
            d = json.loads(self.rfile.read(n).decode("utf-8", "replace"))
        except Exception:
            return self.send_text("json salah", 400)
        try:
            title, body = book_make(d)
            name = book_save(title, body)
        except Exception as e:
            log("buku gagal:", e)
            return self.send_text("gagal: %s" % e, 500)
        self.send_text("ok " + name)

    def do_GET(self):
        if self.path.startswith("/sync"):
            CLIENTS[self.client_address[0]] = time.time()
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
            tee, tpath, whole = None, None, False
            if SAVE and vid not in INDEX and shutil.which("ffmpeg"):
                try:
                    os.makedirs(os.path.join(LIB, "tmp"), exist_ok=True)
                    tpath = os.path.join(LIB, "tmp", vid + ".webm")
                    tee = open(tpath, "wb")
                except Exception:
                    tee = None
            try:
                self.send_response(200)
                self.send_header("Content-Type", "audio/webm")
                self.end_headers()
                self.wfile.write(item["first"]); sent += len(item["first"])
                if tee:
                    tee.write(item["first"])
                while True:
                    chunk = proc.stdout.read(16384)
                    if not chunk:
                        whole = True
                        break
                    self.wfile.write(chunk); sent += len(chunk)
                    if tee:
                        tee.write(chunk)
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
                if tee:
                    try:
                        tee.close()
                    except Exception:
                        pass
                    if whole and sent > 100000:
                        enqueue_save(vid, item["title"], tpath)    # didengarkan sampai habis -> simpan
                    else:
                        try:
                            os.remove(tpath)
                        except Exception:
                            pass
            return
        if u.path.startswith("/sync/"):
            return self.do_sync(u)
        self.send_json({"error": "tidak ada"}, 404)


if __name__ == "__main__":
    log("Boxmy YT server di port", PORT, "| yt-dlp:", shutil.which(YTDLP) or "TIDAK DITEMUKAN", "| node:", shutil.which("node") or "-")
    if SAVE:
        os.makedirs(LIB, exist_ok=True)
        idx_load()
        log("simpan offline:", LIB, "| ffmpeg:", shutil.which("ffmpeg") or "TIDAK ADA (pkg install ffmpeg)", "| tersimpan:", sum(1 for v in INDEX.values() if v.get("ok")))
        threading.Thread(target=save_worker, daemon=True).start()
    if BEACON:
        threading.Thread(target=beacon, daemon=True).start()
    if WAKE == "always" and shutil.which("termux-wake-lock"):
        subprocess.run(["termux-wake-lock"], capture_output=True)
    threading.Thread(target=apps_book_poll, daemon=True).start()
    threading.Thread(target=wake_loop, daemon=True).start()
    threading.Thread(target=keepalive, daemon=True).start()
    try:
        ThreadingHTTPServer(("0.0.0.0", PORT), H).serve_forever()
    finally:
        if shutil.which("termux-wake-unlock"):
            subprocess.run(["termux-wake-unlock"], capture_output=True)
