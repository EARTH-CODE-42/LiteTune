"""Exercise the single-file JSON Feed parser with synthetic feeds.

Run: python3 tests/test_json_feed.py (requires a C compiler on PATH).
The parser and its structures are extracted unmodified from main.c; only
Win32 text conversion and the localized placeholder are replaced for this
host-side test. No network or media playback is involved.
"""
import os
from pathlib import Path
import subprocess
import shlex
import tempfile

source = Path(__file__).resolve().parents[1].joinpath("main.c").read_text(encoding="utf-8")
structures = source[source.index("/* ================= 数据结构 ================= */"):
                    source.index("} Podcast;") + len("} Podcast;")]
parser = source[source.index("static long long ParseDate("):
                source.index("/* 解析 RSS / JSON Feed，填充 Podcast */")]
crlf = source[source.index("static wchar_t* U8ToWCrlf("):
              source.index("/* 取 RSS 频道文本 */")]
harness = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <ctype.h>
typedef void *HBITMAP;
#define _wcsdup wcsdup
#define TR_UNTITLED 0
static const wchar_t *tr(int id) { (void)id; return L"(untitled)"; }
static wchar_t *U8ToW(const char *src) {
    /* Test fixtures are ASCII; mimic conversion without Win32. */
    size_t len = strlen(src), i;
    wchar_t *out = malloc((len + 1) * sizeof(*out));
    if (out) for (i = 0; i <= len; i++) out[i] = (unsigned char)src[i];
    return out;
}
'''
cases = r'''
static int failures;
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL: %s (line %d)\n", #expr, __LINE__); failures++; } } while (0)
static int eq(const wchar_t *a, const wchar_t *b) { return a && wcscmp(a, b) == 0; }
static void clear(Podcast *pod) {
    int i;
    free(pod->title); free(pod->desc); free(pod->author);
    free(pod->lang); free(pod->link); free(pod->imageUrl);
    for (i = 0; i < pod->epCount; ++i) {
        Episode *e = &pod->eps[i];
        free(e->title); free(e->desc); free(e->url); free(e->author);
        free(e->transcriptUrl); free(e->chaptersUrl);
    }
    free(pod->eps);
    memset(pod, 0, sizeof(*pod));
}
int main(void) {
    Podcast p = {0};
    const char *items_first =
        "{\"version\":\"https://jsonfeed.org/version/1.1\","
        "\"items\":[{\"id\":\"1\",\"title\":\"Episode\",\"content_text\":\"Hello\","
        "\"attachments\":[{\"url\":\"https://example.invalid/audio.mp3\",\"mime_type\":\"audio/mpeg\",\"duration_in_seconds\":60}]}],"
        "\"title\":\"Real show\",\"description\":\"Real description\",\"language\":\"en\","
        "\"home_page_url\":\"https://example.invalid\",\"icon\":\"https://example.invalid/icon.png\","
        "\"authors\":[{\"name\":\"Host\"}]}";
    CHECK(ParseJsonFeed(items_first, &p));
    CHECK(eq(p.title, L"Real show"));
    CHECK(eq(p.desc, L"Real description"));
    CHECK(eq(p.lang, L"en"));
    CHECK(eq(p.link, L"https://example.invalid"));
    CHECK(p.imageUrl && strcmp(p.imageUrl, "https://example.invalid/icon.png") == 0);
    CHECK(eq(p.author, L"Host"));
    CHECK(p.epCount == 1 && eq(p.eps[0].title, L"Episode") && p.eps[0].durationSec == 60);
    clear(&p);

    const char *mixed =
        "{\"_extension\":{\"title\":\"Wrong show\",\"items\":[]},\"title\":\"Show\","
        "\"authors\":[{\"url\":\"https://example.invalid\"},{\"name\":\"Host\"}],"
        "\"items\":[{\"id\":\"1\",\"attachments\":["
        "{\"url\":\"https://example.invalid/video.mp4\",\"mime_type\":\"video/mp4\",\"title\":\"Wrong episode\",\"duration_in_seconds\":600},"
        "{\"url\":\"https://example.invalid/audio.mp3\",\"mime_type\":\"audio/mpeg\",\"duration_in_seconds\":42}],"
        "\"title\":\"Episode\",\"content_text\":\"Line 1\\nLine 2\",\"author\":{\"name\":\"Guest\"}}]}";
    CHECK(ParseJsonFeed(mixed, &p));
    CHECK(eq(p.title, L"Show"));
    CHECK(eq(p.author, L"Host"));
    CHECK(p.epCount == 1 && eq(p.eps[0].title, L"Episode"));
    CHECK(p.epCount == 1 && eq(p.eps[0].url, L"https://example.invalid/audio.mp3") && p.eps[0].durationSec == 42);
    CHECK(p.epCount == 1 && eq(p.eps[0].desc, L"Line 1\r\nLine 2") && eq(p.eps[0].author, L"Guest"));
    clear(&p);

    /* A normal feed with video before audio must get audio duration, not video. */
    const char *multiple =
        "{\"title\":\"Show\",\"items\":[{\"id\":\"1\",\"title\":\"Episode\",\"content_text\":\"Hello\","
        "\"attachments\":[{\"url\":\"https://example.invalid/video.mp4\",\"mime_type\":\"video/mp4\",\"duration_in_seconds\":600},"
        "{\"url\":\"https://example.invalid/audio.mp3\",\"mime_type\":\"audio/mpeg\",\"duration_in_seconds\":42}]}]}";
    CHECK(ParseJsonFeed(multiple, &p));
    CHECK(p.epCount == 1 && eq(p.eps[0].url, L"https://example.invalid/audio.mp3") && p.eps[0].durationSec == 42);
    clear(&p);

    const char *no_duration =
        "{\"title\":\"Show\",\"items\":[{\"id\":\"1\",\"content_text\":\"Hello\","
        "\"attachments\":[{\"url\":\"https://example.invalid/video.mp4\",\"mime_type\":\"video/mp4\",\"title\":\"Video\",\"duration_in_seconds\":600},"
        "{\"url\":\"https://example.invalid/audio.mp3\",\"mime_type\":\"audio/mpeg\"}]}]}";
    CHECK(ParseJsonFeed(no_duration, &p));
    CHECK(p.epCount == 1 && eq(p.eps[0].title, L"(untitled)") && p.eps[0].durationSec == 0);
    clear(&p);

    const char *fallback =
        "{\"title\":\"Show\",\"items\":[{\"id\":\"1\",\"title\":\"Episode\",\"content_text\":\"Hello\","
        "\"attachments\":[{\"url\":\"https://example.invalid/file\",\"mime_type\":\"application/octet-stream\",\"duration_in_seconds\":73}]}]}";
    CHECK(ParseJsonFeed(fallback, &p));
    CHECK(p.epCount == 1 && p.eps[0].durationSec == 73);
    clear(&p);
    const char *legacy =
        "{\"title\":\"Show\",\"items\":[{\"id\":\"1\",\"title\":\"Episode\",\"content_text\":\"Hello\",\"duration_in_seconds\":83,"
        "\"attachments\":[{\"url\":\"https://example.invalid/audio.mp3\",\"mime_type\":\"audio/mpeg\"}]}]}";
    CHECK(ParseJsonFeed(legacy, &p));
    CHECK(p.epCount == 1 && p.eps[0].durationSec == 83);
    clear(&p);

    /* The same lookup helpers also serve Podcasting 2.0 chapter records. */
    const char *chapter = "{\"_ext\":{\"startTime\":99,\"title\":\"Wrong\"},\"startTime\":12.5,\"title\":\"Chapter\"}";
    int found = 0;
    CHECK(JsonGetNumberDouble(chapter, chapter + strlen(chapter), "startTime", &found) == 12.5 && found);
    wchar_t *title = JsonGetTextW(chapter, chapter + strlen(chapter), "title", 0);
    CHECK(eq(title, L"Chapter"));
    free(title);
    const char *bom = "\xEF\xBB\xBF { \"chapters\" : [] }";
    const char *value = JsonFindKey(bom, bom + strlen(bom), "chapters");
    CHECK(value && *value == '[');
    if (failures) { fprintf(stderr, "%d checks failed\n", failures); return 1; }
    puts("JSON Feed and chapter metadata checks passed");
    return 0;
}
'''
with tempfile.TemporaryDirectory() as temp:
    test = Path(temp) / "test_json_feed.c"
    exe = Path(temp) / "test_json_feed"
    test.write_text(harness + structures + crlf + parser + cases, encoding="utf-8")
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu17", "-Wall", "-Wextra",
                    *shlex.split(os.environ.get("CFLAGS", "")), str(test), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
