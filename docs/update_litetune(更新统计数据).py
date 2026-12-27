#!/usr/bin/env python3
"""Refresh the LiteTune promo page from live download counts.

Rewrites the DATA block inside index.html and regenerates litetune-downloads.svg.
Nothing else in the page is touched.

    python "update_litetune(更新统计数据).py"            # GitHub live, SourceForge if reachable
    python "update_litetune(更新统计数据).py" --offline  # skip SourceForge, reuse the cache

SourceForge sits behind Cloudflare and answers 403 to scripts, so in practice its
numbers come from litetune-sf-cache.json. GitHub always updates (60 requests/hour
per IP; set GITHUB_TOKEN to lift the limit).
"""

import json
import os
import re
import sys
import urllib.request
from datetime import date, datetime

HERE = os.path.dirname(os.path.abspath(__file__))
HTML = os.path.join(HERE, "index.html")
SVG = os.path.join(HERE, "litetune-downloads.svg")
CACHE = os.path.join(HERE, "litetune-sf-cache.json")

REPO = "EARTH-CODE-42/LiteTune"
SF = "litetune"
SF_START = "2026-10-18"          # SourceForge only has data from project registration
UA = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"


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


def sourceforge(versions):
    """Live SourceForge stats for the given versions, or None when blocked."""
    today = date.today().isoformat()

    def url(version):
        return ("https://sourceforge.net/projects/%s/files/%sstats/json"
                "?start_date=%s&end_date=%s&period=daily"
                % (SF, version + "/" if version else "", SF_START, today))

    try:
        agg = get(url(""))
    except Exception as exc:                       # noqa: BLE001 - any failure means "blocked"
        print("  SourceForge blocked (%s) - falling back to cache" % type(exc).__name__)
        return None

    per = {}
    for v in versions:
        try:
            per[v] = get(url(v)).get("total", 0)
        except Exception:                          # new release may not exist there yet
            print("  no per-version stats for %s" % v)
    return {
        "fetched": datetime.now().strftime("%Y-%m-%dT%H:%M:%S"),
        "start_date": SF_START,
        "end_date": today,
        "versions": per,
        "oses": dict((k, v) for k, v in agg.get("oses", [])),
        "countries": agg.get("countries", []),
        "daily": [[d, n] for d, n in agg.get("downloads", [])],
    }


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
    print("GitHub ...")
    rels = releases()

    sf = None
    if "--offline" not in sys.argv:
        print("SourceForge ...")
        sf = sourceforge([r["v"] for r in rels])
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
