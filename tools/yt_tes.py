# Tes: apakah YouTube mau memberi alamat audio langsung dari IP-mu? (tanpa yt-dlp). Hanya pustaka standar.
import json, re, sys, urllib.request, urllib.error
Q = " ".join(sys.argv[1:]) or "all too well taylor swift"
def post(url, body, headers):
    r = urllib.request.Request(url, json.dumps(body).encode(), headers, method="POST")
    return urllib.request.urlopen(r, timeout=25).read()
def get(url, hdr=None):
    r = urllib.request.Request(url, headers=hdr or {})
    try:
        with urllib.request.urlopen(r, timeout=25) as f:
            return f.status, f.read(2048), f.headers.get("Content-Type")
    except urllib.error.HTTPError as e:
        return e.code, b"", None
    except Exception as e:
        return str(e)[:60], b"", None
print("== cari:", Q)
s = post("https://www.youtube.com/youtubei/v1/search?prettyPrint=false",
         {"context": {"client": {"clientName": "WEB", "clientVersion": "2.20250925.01.00", "hl": "en"}}, "query": Q, "params": "EgIQAQ%3D%3D"},
         {"Content-Type": "application/json"})
print("ukuran jawaban pencarian:", len(s), "byte")
m = re.search(rb'"videoId":"([A-Za-z0-9_-]{11})"', s); vid = m.group(1).decode()
t = re.search(rb'"title":\{"runs":\[\{"text":"((?:[^"\\]|\\.)*)"', s)
print("id:", vid, "| judul:", t.group(1).decode(errors="replace") if t else "?")
CL = {
 "ANDROID_VR": ({"clientName": "ANDROID_VR", "clientVersion": "1.60.19", "deviceMake": "Oculus", "deviceModel": "Quest 3", "osName": "Android", "osVersion": "12L", "androidSdkVersion": 32, "hl": "en"},
   "com.google.android.apps.youtube.vr.oculus/1.60.19 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip", "28", "1.60.19"),
 "ANDROID": ({"clientName": "ANDROID", "clientVersion": "20.10.38", "osName": "Android", "osVersion": "14", "androidSdkVersion": 34, "hl": "en"},
   "com.google.android.youtube/20.10.38 (Linux; U; Android 14) gzip", "3", "20.10.38"),
 "IOS": ({"clientName": "IOS", "clientVersion": "20.10.4", "deviceMake": "Apple", "deviceModel": "iPhone16,2", "osName": "iPhone", "osVersion": "18.3.2.22D82", "hl": "en"},
   "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)", "5", "20.10.4"),
}
for name, (cl, ua, cn, cv) in CL.items():
    print("\n==", name)
    try:
        b = post("https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
                 {"context": {"client": cl}, "videoId": vid, "contentCheckOk": True, "racyCheckOk": True},
                 {"Content-Type": "application/json", "User-Agent": ua, "X-YouTube-Client-Name": cn, "X-YouTube-Client-Version": cv})
    except Exception as e:
        print("gagal:", str(e)[:100]); continue
    j = json.loads(b)
    ps = j.get("playabilityStatus", {})
    print("status:", ps.get("status"), "|", (ps.get("reason") or "")[:80], "| jawaban", len(b), "byte")
    fm = j.get("streamingData", {}).get("adaptiveFormats", [])
    au = [f for f in fm if f.get("mimeType", "").startswith("audio/")]
    print("audio:", [(f["itag"], f.get("bitrate"), "url" if "url" in f else "cipher") for f in au])
    pick = next((f for f in au if f["itag"] == 251 and "url" in f), None) or next((f for f in au if "url" in f), None)
    if not pick:
        continue
    u = pick["url"]; print("itag dipakai:", pick["itag"], "| panjang URL:", len(u))
    rng = {"Range": "bytes=0-1023", "User-Agent": ua}
    c, d, ct = get(u, rng);  print("HTTPS ambil 1 KB ->", c, ct, len(d), "byte", "(EBML ok)" if d[:4] == b"\x1a\x45\xdf\xa3" else "")
    c, d, ct = get(u.replace("https://", "http://", 1), rng);  print("HTTP  ambil 1 KB ->", c, ct, len(d), "byte")
