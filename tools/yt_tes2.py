# Tes 2: kenapa googlevideo menolak (403)? Coba beberapa bentuk permintaan audio. Hanya pustaka standar.
import json, re, sys, urllib.request, urllib.error
UA = "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)"
def post(url, body, h):
    return urllib.request.urlopen(urllib.request.Request(url, json.dumps(body).encode(), h, method="POST"), timeout=25).read()
vid = "sRxrwjOtIag"
b = post("https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
  {"context": {"client": {"clientName": "IOS", "clientVersion": "20.10.4", "deviceMake": "Apple", "deviceModel": "iPhone16,2", "osName": "iPhone", "osVersion": "18.3.2.22D82", "hl": "en"}},
   "videoId": vid, "contentCheckOk": True, "racyCheckOk": True},
  {"Content-Type": "application/json", "User-Agent": UA, "X-YouTube-Client-Name": "5", "X-YouTube-Client-Version": "20.10.4"})
f = next(x for x in json.loads(b)["streamingData"]["adaptiveFormats"] if x["itag"] == 251)
url = f["url"]; total = int(f.get("contentLength", 0))
print("ukuran audio:", total, "byte | URL:", url[:90], "...")
def t(nama, u, h):
    try:
        with urllib.request.urlopen(urllib.request.Request(u, headers=h), timeout=25) as r:
            d = r.read(4096); print(nama, "->", r.status, r.headers.get("Content-Range"), len(d))
    except urllib.error.HTTPError as e: print(nama, "->", e.code)
    except Exception as e: print(nama, "->", str(e)[:60])
t("A Range 0-            ", url, {"User-Agent": UA, "Range": "bytes=0-"})
t("B Range 0-1048575     ", url, {"User-Agent": UA, "Range": "bytes=0-1048575"})
t("C Range 0-10485759    ", url, {"User-Agent": UA, "Range": "bytes=0-10485759"})
t("D tanpa Range         ", url, {"User-Agent": UA})
t("E query range=0-1048575", url + "&range=0-1048575", {"User-Agent": UA})
t("F seperti C3 (identity+Accept)", url, {"User-Agent": UA, "Range": "bytes=0-", "Accept": "audio/ogg, application/ogg, audio/webm, */*", "Accept-Encoding": "identity"})
t("G Range 0-total-1      ", url, {"User-Agent": UA, "Range": "bytes=0-%d" % (total - 1)})
t("H tanpa User-Agent     ", url, {"Range": "bytes=0-1023"})
