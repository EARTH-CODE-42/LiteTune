#!/usr/bin/env python3
"""Refresh the LiteTune promo page from live download counts.

Rewrites the DATA block inside index.html and regenerates litetune-downloads.svg.
Nothing else in the page is touched.

    python "update_litetune(更新统计数据).py"              # GitHub live; SourceForge via a browser window
    python "update_litetune(更新统计数据).py" --no-browser # SourceForge: use the cache, no window
    python "update_litetune(更新统计数据).py" --offline    # network only for GitHub

GitHub: open JSON API, no token needed (60 requests/hour per IP; set GITHUB_TOKEN
to lift it). SourceForge: the stats endpoints sit behind Cloudflare and answer 403
to scripts, so the script opens a browser window, waits while you tick the
verification box, then reads the stats through that page and refreshes the cache.
"""

import base64
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.parse
import urllib.request
from datetime import date, datetime

HERE = os.path.dirname(os.path.abspath(__file__))
HTML = os.path.join(HERE, "index.html")
SVG = os.path.join(HERE, "litetune-downloads.svg")
CACHE = os.path.join(HERE, "litetune-sf-cache.json")

REPO = "EARTH-CODE-42/LiteTune"
SF = "litetune"
SF_START = "2026-10-18"          # SourceForge only has data from project registration
SF_PAGE = "https://sourceforge.net/projects/%s/files/stats/timeline" % SF
UA = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"

BROWSERS = [
    r"%ProgramFiles%\Google\Chrome\Application\chrome.exe",
    r"%ProgramFiles(x86)%\Google\Chrome\Application\chrome.exe",
    r"%LocalAppData%\Google\Chrome\Application\chrome.exe",
    r"%ProgramFiles%\Microsoft\Edge\Application\msedge.exe",
    r"%ProgramFiles(x86)%\Microsoft\Edge\Application\msedge.exe",
]


def get(url, timeout=25):
    headers = {"User-Agent": UA, "Accept": "application/json"}
    token = os.environ.get("GITHUB_TOKEN")
    if token and "api.github.com" in url:
        headers["Authorization"] = "Bearer " + token
    req = urllib.request.Request(url, headers=headers)
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8"))


def releases():
    """[{v, published(date), gh}] oldest first."""
    raw = get("https://api.github.com/repos/%s/releases?per_page=100" % REPO)
    out = []
    for rel in raw:
        if rel.get("draft"):
            continue
        out.append({
            "v": re.sub(r"^v", "", rel["tag_name"].strip()),
            "published": (rel.get("published_at") or "")[:10],
            "gh": sum(a.get("download_count", 0) for a in rel.get("assets", [])),
        })
    out.sort(key=lambda r: r["published"])
    return out


def sf_url(version=""):
    return ("https://sourceforge.net/projects/%s/files/%sstats/json"
            "?start_date=%s&end_date=%s&period=daily"
            % (SF, version + "/" if version else "", SF_START, date.today().isoformat()))


def sourceforge(versions):
    """Plain HTTP attempt. Returns None when Cloudflare pushes back."""
    try:
        agg = get(sf_url())
    except Exception as exc:                       # noqa: BLE001 - any failure means "blocked"
        print("  SourceForge blocked (%s)" % type(exc).__name__)
        return None
    per = {}
    for v in versions:
        try:
            per[v] = get(sf_url(v)).get("total", 0)
        except Exception:
            per[v] = 0
    return sf_snapshot(agg, per)


def sf_snapshot(agg, per):
    """Cache-shaped dict from one aggregate stats payload plus per-version totals."""
    return {
        "fetched": datetime.now().strftime("%Y-%m-%dT%H:%M:%S"),
        "start_date": SF_START,
        "end_date": date.today().isoformat(),
        "versions": per,
        "oses": dict((k, v) for k, v in agg.get("oses", [])),
        "countries": agg.get("countries", []),
        "daily": [[d, n] for d, n in agg.get("downloads", [])],
    }


# ---------------------------------------------------------------- browser mode
# Chrome DevTools Protocol over a bare WebSocket, so no extra packages are needed.

def find_browser():
    for pattern in BROWSERS:
        path = os.path.expandvars(pattern)
        if os.path.isfile(path):
            return path
    return None


def _ws_open(ws_url, timeout=30):
    u = urllib.parse.urlparse(ws_url)
    sock = socket.create_connection((u.hostname, u.port), timeout=timeout)
    key = base64.b64encode(os.urandom(16)).decode()
    req = ("GET %s HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
           "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n"
           "Origin: http://%s:%d\r\n\r\n" % (u.path, u.hostname, u.port, key, u.hostname, u.port))
    sock.sendall(req.encode())
    head = b""
    while b"\r\n\r\n" not in head:
        chunk = sock.recv(4096)
        if not chunk:
            raise RuntimeError("websocket handshake: connection closed")
        head += chunk
    status = head.split(b"\r\n", 1)[0]
    if b" 101 " not in status:
        raise RuntimeError("websocket handshake failed: %r" % status[:80])
    return sock, head.split(b"\r\n\r\n", 1)[1]


def _ws_frame(sock, opcode, payload):
    mask = os.urandom(4)
    n = len(payload)
    head = bytearray([0x80 | opcode])
    if n < 126:
        head.append(0x80 | n)
    elif n < 65536:
        head.append(0x80 | 126)
        head += struct.pack(">H", n)
    else:
        head.append(0x80 | 127)
        head += struct.pack(">Q", n)
    head += mask
    sock.sendall(bytes(head) + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))


def _ws_read(sock, buf):
    def take(n):
        nonlocal buf
        while len(buf) < n:
            chunk = sock.recv(1 << 16)
            if not chunk:
                raise RuntimeError("websocket closed")
            buf += chunk
        out, buf = buf[:n], buf[n:]
        return out

    msg = b""
    while True:
        first, second = take(2)
        fin, opcode, masked, length = first & 0x80, first & 0x0F, second & 0x80, second & 0x7F
        if length == 126:
            length = struct.unpack(">H", take(2))[0]
        elif length == 127:
            length = struct.unpack(">Q", take(8))[0]
        key = take(4) if masked else None
        payload = take(length)
        if key:
            payload = bytes(b ^ key[i % 4] for i, b in enumerate(payload))
        if opcode == 0x9:                                  # ping
            _ws_frame(sock, 0xA, payload)
            continue
        if opcode == 0x8:                                  # close
            raise RuntimeError("websocket closed by browser")
        msg += payload
        if fin:
            return msg, buf


def wait_page(port, timeout=30):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            targets = get("http://127.0.0.1:%d/json/list" % port, timeout=2)
        except Exception:
            time.sleep(0.4)
            continue
        for t in targets:
            if t.get("type") == "page" and t.get("webSocketDebuggerUrl"):
                return t["webSocketDebuggerUrl"]
        time.sleep(0.4)
    raise RuntimeError("browser did not expose a debugger page")


def cdp_call(sock, buf, method, params=None, timeout=60):
    _ws_frame(sock, 0x1, json.dumps({"id": 1, "method": method, "params": params or {}}).encode())
    sock.settimeout(timeout)
    while True:
        raw, buf = _ws_read(sock, buf)
        reply = json.loads(raw)
        if reply.get("id") != 1:
            continue
        if "error" in reply:
            raise RuntimeError("%s: %s" % (method, json.dumps(reply["error"])[:200]))
        return reply.get("result") or {}, buf


def cdp_eval(sock, buf, expression, timeout=180):
    result, buf = cdp_call(sock, buf, "Runtime.evaluate",
                           {"expression": expression, "awaitPromise": True, "returnByValue": True},
                           timeout=timeout)
    if result.get("exceptionDetails"):
        raise RuntimeError(json.dumps(result["exceptionDetails"])[:300])
    return result["result"].get("value"), buf


def cdp_goto(sock, buf, url, timeout=40):
    """Navigate the tab we attached to, then wait until that document is ready."""
    cdp_call(sock, buf, "Page.navigate", {"url": url})
    host = urllib.parse.urlparse(url).hostname
    deadline = time.time() + timeout
    while time.time() < deadline:
        time.sleep(0.5)
        try:
            href, buf = cdp_eval(sock, buf, "location.href", timeout=10)
            state, buf = cdp_eval(sock, buf, "document.readyState", timeout=10)
        except Exception:                      # context may be swapped mid-navigation
            continue
        if href and host in href and state == "complete":
            return buf
    return buf


HARVEST_JS = """
(async () => {
  const start = %s, end = %s, vs = %s;
  const base = 'https://sourceforge.net/projects/%s/files';
  const q = '?start_date=' + start + '&end_date=' + end + '&period=daily';
  const grab = async (u) => {
    const r = await fetch(u, { credentials: 'include' });
    const t = await r.text();
    try { return JSON.parse(t); } catch (e) { throw new Error('not JSON (HTTP ' + r.status + ')'); }
  };
  try {
    const agg = await grab(base + '/stats/json' + q);
    const per = {}, bad = [];
    for (const v of vs) {
      try { per[v] = (await grab(base + '/' + v + '/stats/json' + q)).total || 0; }
      catch (e) { per[v] = 0; bad.push(v); }
    }
    return JSON.stringify({ ok: true, agg: agg, per: per, bad: bad });
  } catch (e) {
    return JSON.stringify({ ok: false, error: String(e) });
  }
})()
"""


def sourceforge_via_browser(versions, selftest_url=None):
    """Open a real browser, let the user clear the check, read the stats from the page."""
    exe = find_browser()
    if not exe:
        print("  no Chrome/Edge found - cannot open a browser window")
        return None

    probe = socket.socket()
    probe.bind(("127.0.0.1", 0))
    port = probe.getsockname()[1]
    probe.close()

    profile = tempfile.mkdtemp(prefix="litetune-cf-")
    url = selftest_url or SF_PAGE
    proc = subprocess.Popen([exe, "--user-data-dir=" + profile,
                             "--remote-debugging-port=%d" % port,
                             "--no-first-run", "--no-default-browser-check",
                             "--new-window", url])
    sock = buf = None
    try:
        ws_url = wait_page(port)
        sock, buf = _ws_open(ws_url)
        buf = cdp_goto(sock, buf, url)

        if selftest_url:
            title, buf = cdp_eval(sock, buf, "document.title")
            print("  selftest title: %s" % title)
            return {"selftest": True}

        print("  已打开浏览器窗口。点一下「Verify you are human」，等下面的统计图/日期出来，")
        print("  再回到这里按回车，脚本自己去读数据。")
        input("  按回车继续… ")

        raw, buf = cdp_eval(sock, buf, HARVEST_JS % (
            json.dumps(SF_START), json.dumps(date.today().isoformat()),
            json.dumps(list(versions)), SF))
        payload = json.loads(raw)
        if not payload.get("ok"):
            print("  抓取失败：%s" % payload.get("error"))
            return None
        if payload.get("bad"):
            print("  这些版本没有 SourceForge 数据：%s" % ", ".join(payload["bad"]))
        print("  SourceForge 读取成功（%d 个版本）" % len(payload["per"]))
        return sf_snapshot(payload["agg"], payload["per"])
    finally:
        try:
            if sock:
                sock.close()
        except Exception:
            pass
        subprocess.run(["taskkill", "/PID", str(proc.pid), "/T", "/F"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        shutil.rmtree(profile, ignore_errors=True)


# ---------------------------------------------------------------------- build

def fmt_day(iso):
    return datetime.strptime(iso[:10], "%Y-%m-%d").strftime("%d %b").lstrip("0")


def build(rels, sf):
    per = sf.get("versions") or {}
    rows = [{"v": r["v"], "d": fmt_day(r["published"]) if r["published"] else "",
             "gh": r["gh"], "sf": int(per.get(r["v"], 0))} for r in rels]

    daily = sf.get("daily") or []
    busiest = max(daily, key=lambda x: x[1]) if daily else ["", 0]
    oses = sf.get("oses") or {}
    total_os = sum(oses.values()) or 1

    return {
        "asOf": date.today().strftime("%d %b %Y").replace(" 0", " "),
        "versions": rows,
        "busiestDay": {"day": fmt_day(busiest[0]) if busiest[0] else "", "n": busiest[1]},
        "windowsShare": round(oses.get("Windows", 0) / total_os * 100),
        "countries": sf.get("countries", []),
    }


def write_html(data):
    src = open(HTML, encoding="utf-8").read()
    rows = ",\n".join("    " + json.dumps(r, ensure_ascii=False) for r in data["versions"])
    countries = ",\n    ".join(json.dumps(c, ensure_ascii=False) for c in data["countries"])
    body = (
        'var DATA = {\n'
        '  "asOf": %s,\n'
        '  "versions": [\n%s\n  ],\n'
        '  "busiestDay": %s,\n'
        '  "windowsShare": %d,\n'
        '  "countries": [\n    %s\n  ]\n'
        '};' % (
            json.dumps(data["asOf"], ensure_ascii=False),
            rows,
            json.dumps(data["busiestDay"], ensure_ascii=False),
            data["windowsShare"],
            countries,
        )
    )
    block = ("/* ==== DATA-START ==== (rewritten by update_litetune, everything else is untouched) */\n"
             + body + "\n"
             "/* ==== DATA-END ==== */")
    new, n = re.subn(r"/\* ==== DATA-START ====.*?/\* ==== DATA-END ==== \*/", lambda m: block, src, flags=re.S)
    if n != 1:
        sys.exit("DATA block not found in index.html - aborting, file untouched")
    open(HTML, "w", encoding="utf-8", newline="\n").write(new)


def write_svg(data):
    rows = data["versions"]
    gh_sum = sum(r["gh"] for r in rows)
    sf_sum = sum(r["sf"] for r in rows)
    total = gh_sum + sf_sum
    pgh = gh_sum / total * 100 if total else 0

    W, H, ml, mr, mt, mb = 880, 418, 52, 24, 64, 80
    pw, ph = W - ml - mr, H - mt - mb
    max_v = max([r["gh"] + r["sf"] for r in rows] + [1])
    top = -(-max_v // 20) * 20
    band = pw / len(rows)
    bw = min(34, band * 0.56)
    GH, SF_, INK, MUT, DIM, GRID = "#58a6ff", "#ff7a45", "#e6edf3", "#9198a1", "#6e7681", "#30363d"

    def y(v):
        return mt + ph - (v / top) * ph

    def n(x):
        return ("%.1f" % x).rstrip("0").rstrip(".")

    s = ['<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d" viewBox="0 0 %d %d" '
         'role="img" aria-label="LiteTune downloads per version, split by GitHub and SourceForge">' % (W, H, W, H)]
    s.append('<rect width="%d" height="%d" rx="14" fill="#0d1117"/>' % (W, H))
    s.append('<rect x="0.5" y="0.5" width="%d" height="%d" rx="13.5" fill="none" stroke="%s"/>' % (W - 1, H - 1, GRID))
    s.append('<text x="%d" y="30" fill="%s" font-size="15" font-weight="600" font-family="-apple-system,Segoe UI,Helvetica,Arial,sans-serif">'
             'LiteTune — downloads per version</text>' % (ml, INK))
    s.append('<text x="%d" y="48" fill="%s" font-size="11.5" font-family="-apple-system,Segoe UI,Helvetica,Arial,sans-serif">'
             '%d total across %d releases · GitHub %d (%.1f%%) · SourceForge %d (%.1f%%) · %s</text>'
             % (ml, DIM, total, len(rows), gh_sum, pgh, sf_sum, 100 - pgh, data["asOf"]))
    s.append('<rect x="%d" y="18" width="9" height="9" rx="2" fill="%s"/>'
             '<text x="%d" y="26" fill="%s" font-size="11" font-family="ui-monospace,Consolas,monospace">GitHub</text>'
             % (W - mr - 120, GH, W - mr - 106, MUT))
    s.append('<rect x="%d" y="18" width="9" height="9" rx="2" fill="%s"/>'
             '<text x="%d" y="26" fill="%s" font-size="11" font-family="ui-monospace,Consolas,monospace">SF</text>'
             % (W - mr - 56, SF_, W - mr - 42, MUT))

    for i in range(5):
        t = top / 4 * i
        s.append('<line x1="%d" y1="%s" x2="%d" y2="%s" stroke="%s"/>' % (ml, n(y(t)), W - mr, n(y(t)), GRID))
        s.append('<text x="%d" y="%s" fill="%s" font-size="10.5" text-anchor="end" '
                 'font-family="ui-monospace,Consolas,monospace">%d</text>' % (ml - 10, n(y(t) + 4), DIM, t))

    base = mt + ph
    for i, r in enumerate(rows):
        cx = ml + band * i + band / 2
        x0 = cx - bw / 2
        h_sf = (r["sf"] / top) * ph
        h_gh = (r["gh"] / top) * ph
        tot = r["gh"] + r["sf"]
        s.append('<g><title>%s — %d total (%d GitHub, %d SourceForge)</title>' % (r["v"], tot, r["gh"], r["sf"]))
        s.append('<rect x="%s" y="%s" width="%s" height="%s" fill="%s" rx="2"/>' % (n(x0), n(base - h_sf), n(bw), n(h_sf), SF_))
        s.append('<rect x="%s" y="%s" width="%s" height="%s" fill="%s" rx="2"/>'
                 % (n(x0), n(base - h_sf - h_gh), n(bw), n(max(h_gh, 1.5)), GH))
        s.append('<text x="%s" y="%s" fill="%s" font-size="11.5" text-anchor="middle" '
                 'font-family="ui-monospace,Consolas,monospace">%d</text>' % (n(cx), n(base - h_sf - h_gh - 7), INK, tot))
        s.append('<text x="%s" y="%d" fill="%s" font-size="11" text-anchor="middle" '
                 'font-family="ui-monospace,Consolas,monospace">%s</text>' % (n(cx), base + 20, MUT, r["v"]))
        s.append('<text x="%s" y="%d" fill="%s" font-size="9.5" text-anchor="middle" '
                 'font-family="ui-monospace,Consolas,monospace">%s</text>' % (n(cx), base + 35, DIM, r["d"]))
        s.append('</g>')

    s.append('<line x1="%d" y1="%d" x2="%d" y2="%d" stroke="%s"/>' % (ml, base, W - mr, base, GRID))
    s.append('<text x="%d" y="%d" fill="%s" font-size="10" font-family="-apple-system,Segoe UI,Helvetica,Arial,sans-serif">'
             'SourceForge stacked below GitHub · counts include mirror and winget traffic</text>' % (ml, H - 18, DIM))
    s.append("</svg>")
    open(SVG, "w", encoding="utf-8", newline="\n").write("\n".join(s))


def main():
    if "--selftest" in sys.argv:
        sourceforge_via_browser([], selftest_url="https://earth-code-42.github.io/LiteTune/")
        return

    print("GitHub ...")
    rels = releases()
    versions = [r["v"] for r in rels]

    sf = None
    if "--offline" not in sys.argv:
        print("SourceForge ...")
        sf = sourceforge(versions)
        if sf is None and "--no-browser" not in sys.argv:
            sf = sourceforge_via_browser(versions)
    if sf is None:
        sf = json.load(open(CACHE, encoding="utf-8"))
        print("  using cache from %s" % sf.get("fetched", "?"))
    else:
        json.dump(sf, open(CACHE, "w", encoding="utf-8"), ensure_ascii=False, indent=2)

    data = build(rels, sf)
    write_html(data)
    write_svg(data)

    rows = data["versions"]
    gh = sum(r["gh"] for r in rows)
    s = sum(r["sf"] for r in rows)
    print("  %d versions · GitHub %d + SourceForge %d = %d total" % (len(rows), gh, s, gh + s))
    print("  wrote index.html and litetune-downloads.svg (%s)" % data["asOf"])


if __name__ == "__main__":
    main()
