/*
 * LiteTune - 纯 C / Win32 播客播放器
 *
 * 功能：
 *   - 配置双模式（内嵌 exe 尾部 PE overlay / 外挂同目录 feeds.ini）：启动时
 *     由磁盘现状决定——有 feeds.ini 用外挂，否则用内嵌尾部，两者皆无的首启
 *     弹窗询问；设置菜单可随时切换，并支持导入/导出 OPML 订阅列表与配置 ini
 *   - 后台线程下载并解析 RSS 2.0（含 itunes 扩展）
 *   - 音频先下载到 cache\ 缓存，再由自建引擎播放（miniaudio + stb_vorbis + FAAD2），支持离线收听
 *   - 显示码率 / 采样率 / 声道 / 格式 / 进度，支持 seek、暂停、音量、倍速
 *   - 亮色/暗色主题、中英文双语、定时关机、字号调节、任务栏缩略图按钮
 *
 * 编译（MinGW，FAAD2 静态库见 third_party/faad2）:
 *   windres resource.rc -O coff -o resource32.o
 *   gcc -Os -s -mwindows -municode -std=gnu17 -o LiteTune.exe main.c \
 *       build\faad\libfaad.a resource32.o \
 *       -lcomctl32 -lwinhttp -lmf -lmfplat -lmfreadwrite -lole32 -lgdiplus \
 *       -lws2_32 -liphlpapi -lshell32 -lshlwapi -lpropsys -ladvapi32 -luuid \
 *       -lwinmm -ldsound
 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WINVER       0x0601
#define _WIN32_WINNT 0x0601
/* MinGW 默认的 C99 printf（libmingwex）为了浮点/位置参数等特性会带进约 75KB 代码，
 * 而本程序只需要 %d/%u/%x/%s/%hs 和零填充宽度，改用 msvcrt.dll 的实现 */
#define __USE_MINGW_ANSI_STDIO 0

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <winhttp.h>
#include <ole2.h>
#include <oleidl.h>
#include <propidl.h>
#include <propsys.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmsystem.h>   /* PlaySound：新剧集提示音 */
#include <gdiplus.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <math.h>
#include <share.h>
#include <time.h>

/* ================= 2.0 自建播放引擎（接口） =================
 * 实现见本文件末尾。整个工程只有 main.c 一个自有源文件。
 * 线程模型：PbOpen 后由内部线程完成联网、解码与缓冲；事件回调在内部
 * 线程触发，调用方（UI）只应做 PostMessage 之类的轻量操作。
 */
typedef struct PbPlayer PbPlayer;

/* 事件码；回调参数含义见注释 */
enum {
    PB_EV_OPENED = 1,   /* a = 总时长毫秒（直播为 0） */
    PB_EV_FORMAT,       /* a = 采样率，b = 声道数；码率/编码用 PbGetFormat 取 */
    PB_EV_PLAYING,      /* 预缓冲完成，开始出声 */
    PB_EV_PAUSED,       /* 已暂停 */
    PB_EV_BUFFERING,    /* a = 0..100，预缓冲进度 */
    PB_EV_ENDED,        /* 正常播完（本地文件） */
    PB_EV_ERROR,        /* a = PB_ERR_* */
    PB_EV_META,         /* ICY 曲目/台名变化，用 PbGetIcyTitle / PbGetIcyName 取 */
    PB_EV_RECONNECT     /* a = 第几次重连（从 1 开始） */
};

enum {
    PB_ERR_OPEN = 1,    /* 打开失败（文件不存在 / HTTP 拒连） */
    PB_ERR_DECODE,      /* 解码失败 */
    PB_ERR_DEVICE,      /* 音频设备不可用 */
    PB_ERR_FORMAT       /* 容器/编码不支持 */
};

typedef void (*PbEventCb)(void *user, int ev, long long a, long long b);

/* PCM 旁路：音频线程回调，pcm 为立体声 s16，frames 为每声道帧数。
 * 电平表 / 录制等共用；回调内不要做阻塞操作。 */
typedef void (*PbPcmFn)(void *user, const short *pcm, int frames, int channels, int rate);

/* 原始压缩流旁路（电台录制用）：data 为已剥离 ICY 元数据的编码字节。
 * 回调在解码线程触发，只做写文件这类轻量操作。 */
typedef void (*PbRawFn)(void *user, const void *data, int bytes);

/* 电台响应头（icy-*）：播放开始后可从任意线程查询，返回值已加锁复制。 */
typedef struct {
    wchar_t name[128];
    wchar_t desc[256];
    wchar_t genre[64];
    wchar_t home[256];
} PbIcyInfo;

/* user 传 NULL 时回调收到 PbPlayer* 自身，方便判断事件是否属于当前实例 */
PbPlayer *PbCreate(PbEventCb cb, void *user);
void      PbDestroy(PbPlayer *p);

/* 打开并异步开始播放。isRadio != 0 时启用直播重连语义。
 * 返回 0 表示任务已受理；同一实例只允许打开一次。 */
int  PbOpen(PbPlayer *p, const wchar_t *url, int isRadio);

void PbSetPaused(PbPlayer *p, int paused);
int  PbIsPaused(PbPlayer *p);
void PbSetStreamCache(PbPlayer *p, void *sc);
void PbSeekMs(PbPlayer *p, long long ms);      /* 仅本地文件有效 */
void PbSetRate(PbPlayer *p, int percent);      /* 50..300，100 = 原速 */
void PbSetVolume(PbPlayer *p, int percent);    /* 0..100 */
void PbSetMute(PbPlayer *p, int mute);

long long PbGetPosMs(PbPlayer *p);
long long PbGetDurMs(PbPlayer *p);
/* 边下边播：UI 侧探到的总时长回填给引擎，seek 才能算出字节位置并建 seek 表 */
void PbSetDurMs(PbPlayer *p, long long ms);
int  PbGetBuffering(PbPlayer *p);              /* 0..100 */
int  PbGetBufferedMs(PbPlayer *p);             /* 当前环形缓冲余量（毫秒） */
void PbGetFormat(PbPlayer *p, int *rate, int *ch, int *kbps,
                 wchar_t *codec, int codecCap);
int  PbGetIcyTitle(PbPlayer *p, wchar_t *out, int cap);
int  PbGetIcyName(PbPlayer *p, wchar_t *out, int cap);
void PbGetIcyInfo(PbPlayer *p, PbIcyInfo *out);

void PbSetPcmSink(PbPlayer *p, PbPcmFn fn, void *user);
void PbSetRawSink(PbPlayer *p, PbRawFn fn, void *user);
void PbSetRawRelay(PbPlayer *p, PbRawFn fn, void *user);
void PbSetBufferMs(PbPlayer *p, int ms);       /* 预缓冲毫秒，0 = 默认 */
void PbSetRingMs(PbPlayer *p, int ms);         /* 电台环形缓冲容量（毫秒），开播前设置 */
void PbSetReconnect(PbPlayer *p, int delayMs, int maxTries);  /* maxTries 0 = 无限 */

/* 第三方库：实现随本文件一次编译，仓库不再有独立的 .c 实现单元。
 * stb_vorbis 必须先完整包含：它的 include guard 同时启用 miniaudio 的 Vorbis 后端。
 * MA_NO_NULL 禁止无声 Null 设备兜底，否则真实输出设备失效时仍假装播放。 */
#include "third_party/stb_vorbis/stb_vorbis.h"
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_NULL
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#include "third_party/miniaudio/miniaudio.h"
#include "third_party/faad2/include/neaacdec.h"

/* msvcrt 的 _snprintf/_snwprintf 截断时不补 '\0'，包一层保证字符串终止。
 * 宽字符 printf 里 %s 就是宽字符串（%hs 才是窄字符串），与原来的 %ls 用法等价
 * （所有宽格式串已统一为 %s）。 */
static int LtVsnprintf(char *s, size_t n, const char *fmt, va_list ap)
{
    int r = _vsnprintf(s, n ? n - 1 : 0, fmt, ap);
    if (n) s[n - 1] = 0;
    return r;
}
static int LtSnprintf(char *s, size_t n, const char *fmt, ...)
{
    va_list ap; int r;
    va_start(ap, fmt);
    r = LtVsnprintf(s, n, fmt, ap);
    va_end(ap);
    return r;
}
static int LtVsnwprintf(wchar_t *s, size_t n, const wchar_t *fmt, va_list ap)
{
    int r = _vsnwprintf(s, n ? n - 1 : 0, fmt, ap);
    if (n) s[n - 1] = 0;
    return r;
}
static int LtSwprintf(wchar_t *s, size_t n, const wchar_t *fmt, ...)
{
    va_list ap; int r;
    va_start(ap, fmt);
    r = LtVsnwprintf(s, n, fmt, ap);
    va_end(ap);
    return r;
}
#define snprintf LtSnprintf
#define swprintf LtSwprintf

/* 只需 3 个音频属性键，手工定义以避免引入体积庞大的 propkey.h */
static const PROPERTYKEY PKEY_Title_L =
    { {0xf29f85e0,0x4ff9,0x1068,{0xab,0x91,0x08,0x00,0x2b,0x27,0xb3,0xd9}}, 2 };
static const PROPERTYKEY PKEY_Music_Artist_L =
    { {0x56a3372e,0xce9c,0x11d2,{0x9f,0x0e,0x00,0x60,0x97,0xc6,0x86,0xf6}}, 2 };
static const PROPERTYKEY PKEY_Music_AlbumTitle_L =
    { {0x56a3372e,0xce9c,0x11d2,{0x9f,0x0e,0x00,0x60,0x97,0xc6,0x86,0xf6}}, 4 };
static const PROPERTYKEY PKEY_Media_Duration_L =
    { {0x64440490,0x4c8b,0x11d1,{0x8b,0x70,0x08,0x00,0x36,0xb1,0x1a,0x03}}, 3 };

/* 只用到这 9 个 Media Foundation GUID，手工定义，不链接整个 mfuuid
 * 静态库（那会带入数百个 GUID 和属性名字符串，exe 多约 60KB）。
 * 头文件里的 DEFINE_GUID 在未定义 INITGUID 时只是 extern 声明，
 * 所以这里用自带的“定义型”宏真正分配存储。 */
#define DEFINE_GUID_L(name,l,w1,w2,b1,b2,b3,b4,b5,b6,b7,b8) \
    const GUID DECLSPEC_SELECTANY name = { l, w1, w2, { b1,b2,b3,b4,b5,b6,b7,b8 } }
DEFINE_GUID_L(MFAudioFormat_PCM,  0x00000001,0x0000,0x0010,0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71);
DEFINE_GUID_L(MFAudioFormat_MP3,  0x00000055,0x0000,0x0010,0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71);
DEFINE_GUID_L(MFAudioFormat_AAC,  0x00001610,0x0000,0x0010,0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71);
DEFINE_GUID_L(MFAudioFormat_WMAudioV8,0x00000161,0x0000,0x0010,0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71);
DEFINE_GUID_L(MFAudioFormat_WMAudioV9,0x00000162,0x0000,0x0010,0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71);
DEFINE_GUID_L(MF_MT_SUBTYPE,      0xf7e34c9a,0x42e8,0x4714,0xb7,0x4b,0xcb,0x29,0xd7,0x2c,0x35,0xe5);
DEFINE_GUID_L(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,0x1aab75c8,0xcfef,0x451c,0xab,0x95,0xac,0x03,0x4b,0x8e,0x17,0x31);
DEFINE_GUID_L(MF_MT_AUDIO_NUM_CHANNELS,0x37e48bf5,0x645e,0x4c5b,0x89,0xde,0xad,0xa9,0xe2,0x9b,0x69,0x6a);
DEFINE_GUID_L(MF_MT_AUDIO_SAMPLES_PER_SECOND,0x5faeeae7,0x0290,0x4c31,0x9e,0x8a,0xc5,0x34,0xf6,0x8d,0x9d,0xba);
/* IID_IPropertyStore：propsys 用，避免链接整个 libuuid（含数百 GUID，约 50KB） */
DEFINE_GUID_L(IID_IPropertyStore_L,0x886d8eeb,0x8cf2,0x4446,0x8d,0x02,0xcd,0xba,0x1d,0xbd,0xcf,0x99);
#define IID_IPropertyStore IID_IPropertyStore_L
/* 拖放（IDropTarget）只用到这两个 IID，同样手工定义：
 * libuuid 里含 IID_IUnknown/IID_IDropTarget 的目标文件会额外带进约 7KB 只读数据 */
DEFINE_GUID_L(IID_IUnknown_L,0x00000000,0x0000,0x0000,0xc0,0x00,0x00,0x00,0x00,0x00,0x00,0x46);
DEFINE_GUID_L(IID_IDropTarget_L,0x00000122,0x0000,0x0000,0xc0,0x00,0x00,0x00,0x00,0x00,0x00,0x46);
#define IID_IUnknown IID_IUnknown_L
#define IID_IDropTarget IID_IDropTarget_L
/* 任务栏缩略图工具栏（ITaskbarList3）所需 GUID，同样手工定义 */
DEFINE_GUID_L(CLSID_TaskbarList_L,0x56fdf344,0xfd6d,0x11d0,0x95,0x8a,0x00,0x60,0x97,0xc9,0xa0,0x90);
DEFINE_GUID_L(IID_ITaskbarList3_L,0xea1afb91,0x9e28,0x4b86,0x90,0xe9,0x9e,0x9f,0x8a,0x5e,0xef,0xaf);
#define CLSID_TaskbarList CLSID_TaskbarList_L
#define IID_ITaskbarList3 IID_ITaskbarList3_L

/* ================= 常量 ================= */
#define MARGIN    8    /* 区域外边距 */
#define GAP_W     8    /* 区域间距（即可拖动分隔条的宽度） */
#define TOP_H     88   /* 顶部播放区高度（含边框） */
#define MAX_PODCASTS    64
#define MAX_FEED_LINE   2048
#define DL_BUF_SIZE     65536

#define WM_APP_FEED_ADDED   (WM_APP + 1)   /* lParam = Podcast* */
#define WM_APP_FEEDS_DONE   (WM_APP + 2)
#define WM_APP_EP_READY     (WM_APP + 3)   /* lParam = EpReady* */
#define WM_APP_DL_PROGRESS  (WM_APP + 4)   /* wParam = 0..100 */
#define WM_APP_MF_EVENT     (WM_APP + 5)   /* wParam = MFP_EVENT_TYPE, lParam = HRESULT */
#define WM_APP_PB_EVENT     (WM_APP + 25)  /* lParam = PbEvMsg*（自建引擎事件） */
#define WM_APP_SUB_READY    (WM_APP + 20)  /* lParam = SubRaw*（字幕下载完成，UI 线程解析） */

/* 滑块几何消息（部分旧版 commctrl.h 未声明） */
#ifndef TBM_GETTHUMBRECT
#define TBM_GETTHUMBRECT    (WM_USER + 25)
#endif
#ifndef TBM_GETCHANNELRECT
#define TBM_GETCHANNELRECT  (WM_USER + 26)
#endif

/* ================= 数据结构 ================= */
typedef struct {
    wchar_t *title;
    wchar_t *desc;
    wchar_t *url;        /* enclosure URL（离线视图里是本地 mp3 完整路径） */
    char    *transcriptUrl;  /* podcast:transcript 的 VTT/SRT 地址，无则 NULL */
    char    *chaptersUrl;    /* podcast:chapters 的 JSON 地址，无则 NULL */
    wchar_t *author;     /* itunes:author（离线视图里是播客名称） */
    wchar_t  dateText[24];
    long long dateKey;   /* YYYYMMDDHHMM 分钟级，0=未知 */
    int      durationSec;
    int      origIdx;    /* RSS 原始顺序，排序 tiebreak */
    int      localFile;  /* 1=离线缓存视图：url 为本地路径，直接播放不联网 */
    unsigned int cacheHash; /* 离线视图：从缓存文件名解析出的剧集哈希（0=未知） */
} Episode;

/* 字幕条目：起止时间（秒）+ 文本（可能多行） */
typedef struct {
    double start;
    double end;
    wchar_t *text;
} SubCue;

typedef struct {
    wchar_t *title;
    wchar_t *desc;
    wchar_t *author;     /* itunes:author 频道级 */
    wchar_t *lang;       /* language */
    wchar_t *link;       /* 频道主页 */
    wchar_t *copyright;
    char    *imageUrl;   /* 封面图 URL */
    char    *feedUrl;    /* 该播客的 RSS 订阅源地址 */
    char    *srcUrl;     /* 自动发现时的原始网页地址（仅加载途中存在，UI 升级 ini 后即释放） */
    HBITMAP  hImage;     /* 已解码的封面图，NULL=未下载或失败 */
    Episode *eps;
    int      epCount;
    int      epCap;
    int      loadFailed; /* 1=订阅获取/解析失败的占位条目（无剧集，可删除/重试） */
    int      refreshFailed; /* 1=联网刷新失败、退回旧缓存（内容可能过期，列表提示） */
    int      newCount;   /* 新剧集数（超过“已看”水位的集数，列表角标） */
    int      refreshMin; /* 本播客自动刷新间隔：-1=跟随全局 0=关闭 >0=分钟 */
    int      lastRefreshMin; /* 上次自动刷新时刻（time(NULL)/60），瞬时 */
} Podcast;

typedef struct {
    int pod;
    wchar_t *url;   /* 按 URL 标识，排序导致索引变化也不受影响 */
    wchar_t cache[MAX_PATH];   /* 落盘后的完整路径（线程算好，UI 直接用） */
    int ok;
    int diskError;  /* HTTP 成功但写盘失败（缓存目录不可写） */
    long gen;       /* 下载代号，过期任务的完成消息会被丢弃 */
} EpReady;

/* 排序列 */
enum { SORT_TITLE = 0, SORT_DATE = 1, SORT_DUR = 2, SORT_PODCAST = 3 };

/* ================= 控件 ID ================= */
enum {
    IDC_ST_TIME = 100, IDC_ST_FORMAT, IDC_ST_VOL,
    IDC_SLD_SEEK, IDC_SLD_VOL,
    IDC_BTN_PREV, IDC_BTN_PLAY, IDC_BTN_NEXT, IDC_BTN_STOP, IDC_BTN_MUTE,
    IDC_BTN_ADD, IDC_BTN_PLAYMODE,
    IDC_BTN_DIR, IDC_BTN_SPEED, IDC_BTN_CACHE,
    IDC_LIST_POD, IDC_LIST_EP, IDC_EDIT_DESC,
    IDC_EDIT_FILTER, IDC_BTN_FAVONLY, IDC_BTN_PHONE,
    IDC_SB_POD, IDC_SB_EP, IDC_SB_DESC, IDC_SB_EP_H,
    IDC_SB_SUB, IDC_SB_SUB_H,
    IDC_TAB_DESC,
    IDC_BTN_SUBVIEW, IDC_BTN_SUBTAB, IDC_BTN_SUBON, IDC_BTN_CHAPTERS, IDC_LIST_SUB,
    IDC_BTN_TABPOD, IDC_BTN_TABRADIO
};

/* 添加订阅输入框（自建模态弹窗）控件 ID；模态循环 RunModalDlg 也用到 OK/CANCEL/LIST */
#define ID_IB_EDIT   9001
#define ID_IB_OK     9002
#define ID_IB_CANCEL 9003
#define ID_IB_OPML   9004
#define ID_IB_LIST   9006
#define ID_IB_SB     9007   /* ListView 纵向自绘滚动条 */
#define ID_IB_SBH    9008   /* ListView 水平自绘滚动条 */
#define ID_IB_BROWSE 9009   /* mode 2：选择本地字幕文件 */
#define ID_IB_EDIT2  9010   /* mode 4：电台名称（第二个输入框） */

/* ================= 全局状态 ================= */
static Podcast  g_pods[MAX_PODCASTS];
static int      g_podCount = 0;
static int      g_curPod = -1, g_curEp = -1;

/* “已缓存”虚拟播客：聚合当前缓存目录里所有 mp3，断网也可浏览播放。
 * 固定挂在播客列表最后一行，下标哨兵 = g_podCount */
static Podcast  g_cachePod;
static int      g_viewCached = 0;     /* 剧集列表当前是否为缓存视图 */
static int      g_cacheRowHere = 0;   /* 列表框里是否已追加“已缓存”行 */

/* ---- 自定义分类 tab（只过滤播客列表，不动订阅与排序数据） ----
 * 绑定用 feed URL 哈希而不是下标：删除/重排分类、刷新订阅都不会串。
 * 旧配置没有 [tabs] 段时 g_tabCount = 0，只剩“全部”，行为与以前一致 */
#define MAX_TABS 8
typedef struct {
    unsigned int hash;      /* 分类标识，改名不变 */
    wchar_t      name[24];
} PodTab;
/* 分类 ↔ 对象绑定：feed 是对象哈希（播客=feed URL，电台=流地址），tab 是分类哈希 */
typedef struct { unsigned int feed, tab; } TabBind;
static PodTab g_tabs[MAX_TABS];
static int    g_tabCount = 0;
static int    g_curTab   = 0;         /* 0=全部，1..g_tabCount=某个分类 */
static TabBind g_podTabBinds[MAX_PODCASTS * 2];
static int    g_podTabBindN = 0;
/* 列表行 ⇒ g_pods 下标：分类过滤后行号不再等于下标，所有“行→播客”的
 * 代码都必须走 PodIdxOfRow，否则会误删/误播别的订阅 */
static int    g_podView[MAX_PODCASTS];
static int    g_podViewCount = 0;
static int    g_podHintRow  = -1;     /* 空分类提示行（-1=无） */
static int    g_podCacheRow = -1;     /* “已缓存”虚拟行（-1=无） */

/* chip 条状态（绘制/命中等实现在布局段，PanelProc 的拖拽定时器也要用） */
#define CHIP_PAD     10
#define CHIP_GAP     4
#define CHIP_MINW    44
static RECT g_rcChip = {0,0,0,0};   /* chip 条客户区（在播客面板内） */
static int  g_chipScroll = 0;       /* 横向滚动偏移 */
static int  g_chipMaxScroll = 0;
static int  g_chipHover = -1;       /* 悬停中的 chip */
static int  g_chipDownIdx = -1;     /* 按下未抬起（用于区分点击/拖动） */
static int  g_chipDownX = 0;
static int  g_chipDragActive = 0;   /* 正在拖动 chip 排序 */
#define CHIP_DRAG_TIMER  0x4457     /* 拖 chip 时边缘匀速滚动 */
static int  g_podTabDrop = -1;      /* 拖播客时悬停的 chip（>=0 表示松手就归类） */
static DWORD g_chipClickTick = 0;   /* 双击检测 */
static int  g_chipClickIdx = -1;
/* 拖动中的落点（松手才真正改数据，拖动期间只画插入标记） */
static int  g_chipDropSlot = -1;    /* chip 插入槽位：1..g_tabCount+1 */
static int  g_podDropSlot = -1;     /* 播客行插入槽位（行号） */
static int  g_podDropLineY = 0;     /* 插入线在列表客户区的 y */
static int  g_podDropOutside = 0;   /* 1=光标已拖出播客面板（分类视图里=移出分类） */

/* 电台：与播客完全独立的数据模型（界面相似，内容/代码路径不互通） */
#define MAX_RADIOS      64
#define RADIO_HIST_MAX  30    /* 每台保留最近 30 首，控制配置体积 */
typedef struct {
    wchar_t  name[128];
    wchar_t  url[512];
    wchar_t *hist[RADIO_HIST_MAX];   /* 每项 "HH:MM\t曲目"，最旧在前 */
    int      histCount;
    int      autoName;               /* 1=台名是自动取的，收到 icy-name 后自动更新 */
} RadioStation;
static int      g_activeTab = 0;       /* 0 = Podcast, 1 = Radio */
static int      g_radioHistSort = 0;   /* 曲目历史排序键：0=按时间（默认） 1=按曲目名，写入 ini */
static int      g_radioHistDir  = 1;   /* 曲目历史排序方向：1=升序 -1=降序，写入 ini */
static RadioStation g_radios[MAX_RADIOS];
static int      g_radioCount = 0;
static int      g_radioPlayIdx = -1;   /* 正在播放的电台下标，-1 = 无 */
static int      g_radioSel = -1;       /* 当前浏览/选中的电台下标 */
static wchar_t  g_radioSelTrackTime[64] = {0};  /* 选中曲目的完整时间（右侧简介显示） */
static wchar_t  g_radioSelTrack[600]    = {0};  /* 选中曲目名 */
static int      g_radioSelTrackValid = 0;
static wchar_t  g_radioCurUrl[512] = {0};  /* 上次/当前播放的电台地址（ini 持久化） */
static int      g_radioActiveCfg = 0;      /* 退出时电台仍在播放/暂停 */
static int      g_startTab = 0;            /* 上次退出时所在的页签 0=播客 1=电台 */
static int      g_radioHdrValid = 0;
static HWND     g_btnTabPod   = NULL;
static HWND     g_btnTabRadio = NULL;

/* ---- 电台分类 tab：与播客共用 chip 条的绘制/交互，但数据与配置键独立 ----
 * 配置键另起一套：rtab= / radiotab= / lastrtab（播客是 tab= / podtab= / lastcat） */
static PodTab   g_rtabs[MAX_TABS];
static int      g_rtabCount = 0;
static int      g_curRTab   = 0;       /* 0=全部，1..g_rtabCount=某个分类 */
static TabBind  g_radioTabBinds[MAX_RADIOS * 2];
static int      g_radioTabBindN = 0;
static unsigned int g_lastRTabHash = 0;
/* 列表行 ⇒ g_radios 下标：分类过滤后行号不再等于下标，所有“行→电台”的
 * 代码都必须走 RadioIdxOfRow，否则会误删/误播别的台 */
static int      g_radioView[MAX_RADIOS];
static int      g_radioViewCount = 0;
static int      g_radioHintRow  = -1;   /* 空分类提示行（-1=无） */
static int      g_radioRecRow   = -1;   /* “已录制的电台”虚拟行（-1=无） */

/* ICY 曲目（由自建引擎的 PB_EV_META 驱动） */
static wchar_t  g_icyCurTitle[512] = {0}; /* 最新一首（UI 线程写，用于状态栏/章节追加去重） */

struct IcyHeaders {                     /* UI 线程消费 */
    wchar_t name[128];      /* icy-name 或 audio-source-name */
    wchar_t desc[256];      /* icy-description */
    wchar_t genre[64];      /* icy-genre */
    wchar_t br[16];         /* icy-br（码率 kbps） */
    wchar_t ctype[64];      /* content-type */
    wchar_t home[256];      /* icy-url：电台主页 */
    wchar_t sr[16];         /* icy-sr / ice-audio-info 的采样率 */
    wchar_t ch[16];         /* ice-audio-info 的声道数 */
    wchar_t ainfo[256];     /* ice-audio-info 原文（解析后即弃） */
};
/* 添加电台后的一次性台名解析结果（不通电台播放线程，拿完 icy-name 即断） */
struct RadioNamed {
    wchar_t url[512];
    wchar_t name[128];
};
static struct IcyHeaders g_radioHdr;     /* 当前播放台的完整 ICY 头（简介/播放条复用） */

/* 播放器实际解码出来的音频格式（比响应头更可靠：采样率/声道有些电台根本不在头里给） */
struct RadioAf {
    int sr;                 /* 采样率 Hz，0=未知 */
    int ch;                 /* 声道数，0=未知 */
    int br;                 /* 平均码率 kbps，0=未知 */
    wchar_t codec[16];      /* MP3 / AAC / WMA / PCM */
};
static struct RadioAf g_radioAf;
static int g_radioAfValid = 0;

/* 电台录音虚拟项：电台列表最后一行（下标 = g_radioCount），右侧列出全部录音 */
#define MAX_RECS 512
typedef struct {
    wchar_t path[MAX_PATH];
    wchar_t name[192];      /* 文件名去扩展名 */
    wchar_t when[32];       /* MM-DD HH:MM */
    unsigned long long ft;  /* 排序键：最后写入时间 */
} RecItem;
static RecItem g_recs[MAX_RECS];
static int     g_recCount = 0;
static int     g_recSel = -1;   /* 录音列表选中的行 */

static HWND     g_hwnd;   /* 主窗口句柄 */
static HFONT    g_font;          /* 8pt+级别 常规 */
static HFONT    g_fontBold;      /* 8pt+级别 加粗（播客标题） */
static HFONT    g_fontSmall;     /* 7pt+级别 灰色小字（副标题/格式串） */
static HFONT    g_menuFont;      /* 系统标准菜单字体（SPI_GETNONCLIENTMETRICS.lfMenuFont） */
static HBRUSH   g_whiteBrush = NULL;
static HWND     g_sldSeek, g_stTime;
static HWND     g_btnPrev, g_btnPlay, g_btnNext, g_btnStop, g_btnMute;
static HWND     g_sldVol, g_stVol, g_stFormat;
/* 音量条下方 4px 电平指示：音频线程只写本周期峰值（0..100），
 * UI 线程在 100ms 定时器里取走并做衰减，避免电平条闪成碎条 */
static volatile LONG g_pcmPeak = 0;
static int      g_meterLevel = 0;    /* 平滑后的显示值 */
static int      g_meterShown = -1;   /* 上次重绘的值，相等就不重绘 */
static HWND     g_hoverBtn = NULL;   /* 当前鼠标悬停的 owner-draw 按钮（悬停底色用） */
static HWND     g_listPod, g_listEp, g_editDesc;
static HWND     g_editFilter;      /* 剧集标题即时过滤框 */
static RECT     g_rcFilterFrame;   /* 过滤框外圈 1px 细边（父窗口绘制） */
static HWND     g_btnFavOnly;      /* “只显示已收藏”开关按钮 */
static int      g_cacheOnly;       /* “只显示已缓存”开关（缓存按钮） */
static HWND g_vsPod, g_vsEp, g_vsDesc, g_hsEp;   /* 自绘滚动条（hs=剧集水平） */
static HWND g_vsSub, g_hsSub;                    /* 字幕列表纵/横自绘滚动条 */
static RECT g_rcPanel[3];   /* 下方三面板矩形（含滚条带），WM_PAINT 统一画边框 */
static HWND     g_btnAdd, g_btnPlayMode;
static HWND     g_btnDir;
static HWND     g_btnSpeed;        /* 倍速按钮，显示当前倍率如 1.0x */
static HWND     g_btnCache;        /* “只显示已缓存”开关（批量下载在多选右键菜单） */
static HWND     g_btnPhone;        /* 手机播放/遥控开关 */
/* 简介折叠/展开小按钮（自绘，悬停才显示） */
static HWND     g_btnDescTab;
static int      g_descHidden;      /* 1=简介区隐藏，剧集占满右侧 */
static int      g_descTabShown;    /* 小按钮当前是否已显示（避免反复 ShowWindow） */
static RECT     g_rcDescTab;       /* 小按钮矩形（LayoutControls 写入） */

/* “定位正在播放”小按钮（剧集面板右下角，绿行不可见+鼠标在剧集区时出现） */
static HWND     g_btnLocate;
static int      g_locBtnShown;
static int      g_locDirUp;        /* 1=绿行在视口上方（画▲），0=下方（画▼） */

/* 倍速：整数存 100 倍，避免浮点；默认 100=1.0x */
static int      g_speed = 100;
/* 托盘图标已创建标志 */
static int      g_trayAdded = 0;
static HICON    g_trayIco = NULL;    /* 托盘小图标（资源加载，退出时销毁） */
static HICON    g_trayBadgeIco = NULL; /* 带新剧集数字角标的托盘图标（动态合成） */
#define WM_TRAYICON (WM_APP + 100)

/* 媒体键：多数键盘发 WM_APPCOMMAND 广播而非 VK_MEDIA_* 虚拟键，
 * 必须监听 WM_APPCOMMAND 才能像其它播放器一样被键盘/耳机线控控制 */
#ifndef GET_APPCOMMAND_LPARAM
#define GET_APPCOMMAND_LPARAM(lParam) ((short)HIWORD(lParam) & FAPPCOMMAND_MASK)
#endif

/* 托盘迷你控制浮窗：4 个按钮（上一曲/播放暂停/下一曲/随机下一曲），
 * 体验对齐任务栏缩略图工具栏；左键单击托盘图标弹出，再点收起 */
#define FLY_CLASS L"LiteTuneFlyout"
static HWND     g_fly = NULL;        /* 浮窗（popup，平时隐藏） */
static HWND     g_flyTip = NULL;     /* 浮窗按钮 tooltip（tracking） */
static int      g_flyHover = -1;     /* 悬停的按钮下标，-1=无 */
static DWORD    g_trayClickTick;     /* 上次托盘单击时刻（过滤双击的第二击） */
#define FLY_PAD   5                  /* 浮窗内边距 */
#define FLY_BTN   28                 /* 按钮边长 */
#define FLY_GAP   2                  /* 按钮间距 */
#define FLY_W   (FLY_PAD * 2 + FLY_BTN * 5 + FLY_GAP * 4)
#define FLY_H   (FLY_PAD * 2 + FLY_BTN)

/* 缓存目录：默认程序目录下 cache，可由用户更改，退出时存入 ini */
static wchar_t  g_cacheDir[MAX_PATH] = L"";
static int      g_cacheDays = 30;   /* 自动清理天数：0=关（配置 cachedays，默认 30） */
static int      g_autoRefreshMin = 60; /* 自动刷新间隔（分钟）：0=关（配置 autorefresh，默认 60） */
static int      g_traySound = 1;    /* 托盘新剧集提示音：1=开（配置 traysound，默认 1） */
static int      g_radioBufMs = 5000; /* 电台环形缓冲容量毫秒（配置 radiobuf，默认 5000） */
static int      g_prebufPct = 75;   /* 预缓冲占容量百分比（配置 prebufpct，默认 75 = 3.75 秒） */
static int      g_reconnectDelayMs = 2000; /* 断线重连延迟（配置 recondelay，默认 2000） */
static int      g_reconnectMax = 3; /* 重连次数：-1=关 0=无限 >0=次数（配置 reconmax，默认 3） */
static int      g_bufMs = 0;        /* 电台当前缓冲余量（毫秒），100ms 定时器刷新 */
#define RADIO_BUF_DEFAULT_MS 5000   /* 电台缓冲槽默认容量 */

/* ================= 播客“边下边播”内存缓冲 =================
 * 边下边播像网页视频：数据只进内存，不落盘。用户没点“下载”，
 * 缓存目录里就不会多出任何音频文件。
 * 下载线程顺序追加，数据始终是 [0,hw) 的连续前缀；播放器按偏移读，
 * 读到还没下载的位置就等下载线程补齐（阻塞在引擎泵线程里，UI 不卡）。
 * 缓冲只在本次运行有效，停止/换集即释放。 */

static void CacheDir(wchar_t *out, int outMax);   /* 定义在后面，见缓存目录管理 */
static HINTERNET WinHttpOpenUser(void);           /* 定义在后面，见 HTTP 下载 */

/* 一段已下载的内存数据，对应文件的绝对区间 [start, start+len)。
 * 定位不丢弃已缓冲内容：播放期间各段一直留着，拖回旧位置直接读内存。 */
typedef struct ScSeg {
    long long start;
    long long len;
    long long cap;
    unsigned char *buf;
} ScSeg;

typedef struct StreamCache {
    CRITICAL_SECTION cs;
    HANDLE ev;
    HANDLE th;
    wchar_t url[2048];
    ScSeg    *segs;               /* 已下载区间（多次定位可能形成多段） */
    int       segCount, segCap;
    long long total;              /* 总字节：0=未知 */
    long long dlPos;              /* 下载线程下一次要写的绝对偏移 */
    long long maxEnd;             /* 已下载数据的最远结尾（长度未知时兜底） */
    long long seekTo;             /* >=0：下载线程改从该绝对偏移重新开始 */
    int failed, abort;
    volatile LONG seekEpoch;      /* 定位代次：>0 时打断正在等待的 ScEnsureFrom */
    HINTERNET hReq;               /* 当前下载请求：用于打断阻塞读 */
} StreamCache;

static StreamCache *g_sc = NULL;      /* 当前正在边下边播的会话（进度条绘制用） */
static StreamCache *g_pendingSc = NULL; /* 传给下一次 PlayerPlayFile 的会话 */

/* 边下边播起播等待：不阻塞 UI，由定时器轮询首块数据是否就绪 */
#define PRIME_TIMER       8
#define PRIME_TIMEOUT_MS  12000
/* 定位时向前多拉一点，给 MP3 帧头对齐留余量 */
#define SC_SEEK_BACK      4096
static StreamCache *g_primeSc = NULL;
static int      g_primePod = -1, g_primeEp = -1;
static DWORD    g_primeAt = 0;
static wchar_t  g_progFailUrl[2048] = L"";   /* 边下边播失败过的地址（只自动回退一次） */

/* 覆盖 off 的段（调用方持锁）；没有返回 -1 */
static int ScFindSegLocked(StreamCache *sc, long long off)
{
    int i;
    for (i = 0; i < sc->segCount; i++) {
        ScSeg *g = &sc->segs[i];
        if (off >= g->start && off < g->start + g->len) return i;
    }
    return -1;
}

/* 从 off 起连续覆盖到哪（调用方持锁）；off 未被覆盖时原样返回 off */
static long long ScContigEndLocked(StreamCache *sc, long long off)
{
    long long end = off;
    for (;;) {
        int i = ScFindSegLocked(sc, end);
        long long e;
        if (i < 0) break;
        e = sc->segs[i].start + sc->segs[i].len;
        if (e <= end) break;
        end = e;
    }
    return end;
}

/* 把数据写到绝对位置 pos（调用方持锁）。pos 已被覆盖则忽略（重复数据） */
static int ScAppendLocked(StreamCache *sc, long long pos, const unsigned char *data, int n)
{
    ScSeg *g = NULL;
    int i;
    for (i = 0; i < sc->segCount; i++) {
        ScSeg *s = &sc->segs[i];
        if (pos >= s->start && pos < s->start + s->len) return 1;   /* 已有 */
        if (s->start + s->len == pos && g == NULL) g = s;           /* 接在末尾 */
    }
    if (!g) {
        if (sc->segCount >= sc->segCap) {
            int nc = sc->segCap ? sc->segCap * 2 : 8;
            ScSeg *ns = (ScSeg*)realloc(sc->segs, (size_t)nc * sizeof(ScSeg));
            if (!ns) return 0;
            sc->segs = ns;
            sc->segCap = nc;
        }
        g = &sc->segs[sc->segCount++];
        memset(g, 0, sizeof(*g));
        g->start = pos;
    }
    if (g->len + n > g->cap) {
        long long nc = g->cap ? g->cap * 2 : (1 << 20);
        unsigned char *nb;
        while (nc < g->len + n) nc *= 2;
        nb = (unsigned char*)realloc(g->buf, (size_t)nc);
        if (!nb) return 0;
        g->buf = nb;
        g->cap = nc;
    }
    memcpy(g->buf + g->len, data, (size_t)n);
    g->len += n;
    if (g->start + g->len > sc->maxEnd) sc->maxEnd = g->start + g->len;
    return 1;
}

/* 从段里拷数据（调用方持锁），返回拷到的字节数 */
static int ScCopyLocked(StreamCache *sc, long long off, void *dst, int want)
{
    int i = ScFindSegLocked(sc, off);
    long long k;
    if (i < 0) return 0;
    k = sc->segs[i].start + sc->segs[i].len - off;
    if (k > want) k = want;
    memcpy(dst, sc->segs[i].buf + (off - sc->segs[i].start), (size_t)k);
    return (int)k;
}

/* 引擎读数据前调用：拷已下载的数据，返回字节数，0=已到结尾，-1=中止/失败 */
static int ScReadAt(StreamCache *sc, long long off, void *dst, int want,
                    volatile LONG *stopP)
{
    for (;;) {
        int n, err = 0, eof = 0;
        if (stopP && *stopP) return -1;
        EnterCriticalSection(&sc->cs);
        n = ScCopyLocked(sc, off, dst, want);
        if (n == 0) {
            if (sc->abort || sc->failed) err = 1;
            else if (sc->total > 0 && off >= sc->total) eof = 1;
            /* 下载线程已越过该位置却没覆盖它：中间有洞，等也不会补齐 */
            else if (off < sc->dlPos) err = 1;
        }
        LeaveCriticalSection(&sc->cs);
        if (n > 0) return n;
        if (err) return -1;
        if (eof) return 0;
        SetEvent(sc->ev);
        WaitForSingleObject(sc->ev, 60);
    }
}

static int ScQueryHeader(HINTERNET h, LPCWSTR name, wchar_t *out, DWORD capChars)
{
    DWORD sz = capChars * sizeof(wchar_t);
    out[0] = 0;
    return WinHttpQueryHeaders(h, WINHTTP_QUERY_CUSTOM, (LPWSTR)name, out, &sz, NULL) ? 1 : 0;
}

static long long ScParseTotal(const wchar_t *cr)
{
    const wchar_t *sl = wcsrchr(cr, L'/');
    if (!sl || sl[1] == L'*' || !sl[1]) return 0;
    return _wtoi64(sl + 1);
}

/* 所有 WinHTTP 请求统一打开“跟随重定向”：默认策略是 DISALLOW，而喜马拉雅等
 * 源的音频地址会先回 302 跳到 CDN，不设这个策略拿到的就是空响应体 */
static void HttpAllowRedirects(HINTERNET hReq)
{
    DWORD pol = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &pol, sizeof(pol));
}

/* 从绝对偏移 start 下载到 limit（limit=0 表示直到文件末尾），追加到段。
 * 返回 1=到达终点，0=被中止，-1=网络出错，-2=内存不足 */
static int ScDownloadRange(StreamCache *sc, long long start, long long limit)
{
    URL_COMPONENTS uc;
    wchar_t host[256], path[2048], hdrs[96];
    HINTERNET hSes = NULL, hCon = NULL, hReq = NULL;
    unsigned char *buf = NULL;
    long long total = 0, skip = 0, pos;
    DWORD code = 0, sz = sizeof(code);
    int isPartial = 0, ret = -1, registered = 0;

    if (start < 0) start = 0;
    pos = start;

    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(sc->url, 0, 0, &uc)) return -1;
    if (uc.dwHostNameLength == 0 || uc.dwHostNameLength >= 256) return -1;
    if (uc.dwUrlPathLength + uc.dwExtraInfoLength >= 2047) return -1;
    wcsncpy(host, uc.lpszHostName, uc.dwHostNameLength);
    host[uc.dwHostNameLength] = 0;
    memcpy(path, uc.lpszUrlPath, (size_t)uc.dwUrlPathLength * sizeof(wchar_t));
    memcpy(path + uc.dwUrlPathLength, uc.lpszExtraInfo,
           (size_t)uc.dwExtraInfoLength * sizeof(wchar_t));
    path[uc.dwUrlPathLength + uc.dwExtraInfoLength] = 0;
    if (uc.dwUrlPathLength == 0) { path[0] = L'/'; path[1] = 0; }

    /* 必须和订阅/下载走同一套代理设置：DEFAULT_PROXY 只读机器级 WinHTTP 代理，
     * 用 Clash 等用户级代理的机器上直连会失败，导致边下边播全线打不开 */
    hSes = WinHttpOpenUser();
    if (!hSes) goto done;
    WinHttpSetTimeouts(hSes, 8000, 8000, 6000, 6000);
    hCon = WinHttpConnect(hSes, host, (INTERNET_PORT)uc.nPort, 0);
    if (!hCon) goto done;
    hReq = WinHttpOpenRequest(hCon, L"GET", path, NULL, WINHTTP_NO_REFERER,
                              WINHTTP_DEFAULT_ACCEPT_TYPES,
                              uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq) goto done;
    HttpAllowRedirects(hReq);
    {
        DWORD zero = 0;
        WinHttpSetOption(hReq, WINHTTP_OPTION_DECOMPRESSION, &zero, sizeof(zero));
    }
    /* 有下一段时只补两段之间的空档，避免重复下载已缓冲内容 */
    if (limit > start) swprintf(hdrs, 96, L"Range: bytes=%lld-%lld\r\n", start, limit - 1);
    else if (start > 0) swprintf(hdrs, 96, L"Range: bytes=%lld-\r\n", start);
    else hdrs[0] = 0;
    EnterCriticalSection(&sc->cs);
    /* 定位请求已排队：别再从旧位置发请求，交给下载线程立刻重来 */
    if (sc->abort || sc->seekTo >= 0) { LeaveCriticalSection(&sc->cs); goto done; }
    sc->hReq = hReq;
    registered = 1;
    LeaveCriticalSection(&sc->cs);

    if (!WinHttpSendRequest(hReq, hdrs[0] ? hdrs : WINHTTP_NO_ADDITIONAL_HEADERS,
                            (DWORD)-1, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) goto done;
    if (!WinHttpReceiveResponse(hReq, NULL)) goto done;
    if (!WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             NULL, &code, &sz, NULL)) goto done;
    if (code != 200 && code != 206) goto done;
    isPartial = (code == 206);
    if (!isPartial && start > 0) skip = start;   /* 服务器不认 Range：跳过前缀 */

    {
        wchar_t v[128];
        if (ScQueryHeader(hReq, L"Content-Range", v, 128)) total = ScParseTotal(v);
        if (total <= 0 && ScQueryHeader(hReq, L"Content-Length", v, 128))
            total = _wtoi64(v) + (isPartial ? start : 0);
    }
    EnterCriticalSection(&sc->cs);
    if (total > 0 && (sc->total <= 0 || total > sc->total)) sc->total = total;
    total = sc->total;
    LeaveCriticalSection(&sc->cs);

    buf = (unsigned char*)malloc(65536);
    if (!buf) goto done;
    ret = 1;
    for (;;) {
        DWORD got = 0;
        long long use;
        if (!WinHttpReadData(hReq, buf, 65536, &got)) { ret = -1; break; }
        if (got == 0) break;
        use = (long long)got;
        if (skip > 0) {   /* 服务器不认 Range：丢掉前面已经有的字节 */
            long long k = skip < use ? skip : use;
            skip -= k;
            if (k == use) continue;
            memmove(buf, buf + k, (size_t)(use - k));
            use -= k;
        }
        EnterCriticalSection(&sc->cs);
        if (sc->abort) { LeaveCriticalSection(&sc->cs); ret = 0; break; }
        /* 有新的定位：立刻放弃这段旧 Range，让下载线程按新锚点重来 */
        if (sc->seekTo >= 0) { LeaveCriticalSection(&sc->cs); ret = 0; break; }
        if (total > 0 && pos + use > total) use = total - pos;
        if (limit > 0 && pos + use > limit) use = limit - pos;
        if (use > 0 && !ScAppendLocked(sc, pos, buf, (int)use)) {
            LeaveCriticalSection(&sc->cs);
            ret = -2;
            break;
        }
        pos += use;
        LeaveCriticalSection(&sc->cs);
        if (use > 0) SetEvent(sc->ev);
        if (limit > 0 && pos >= limit) break;
        if (total > 0 && pos >= total) break;
    }

done:
    if (ret == 1) {
        EnterCriticalSection(&sc->cs);
        if (total <= 0 && limit <= 0) {
            sc->total = sc->maxEnd;    /* 长度未知且读到末尾：以实际收到为准 */
            if (sc->maxEnd <= 0) ret = -1;
        }
        /* 读出终点却没到文件尾：提前断流，重连续传 */
        if (limit <= 0 && sc->total > 0 && sc->maxEnd < sc->total) ret = -1;
        LeaveCriticalSection(&sc->cs);
        SetEvent(sc->ev);
    }
    /* 句柄归属：没挂到会话上时归本线程；挂上后若被 ScAbort/ScRestartFrom
     * 抢走并关闭，本线程就不能再关一次 */
    if (hReq) {
        if (!registered) WinHttpCloseHandle(hReq);
        else if (InterlockedCompareExchangePointer((PVOID volatile*)&sc->hReq, NULL,
                                                   (PVOID)hReq) == (PVOID)hReq)
            WinHttpCloseHandle(hReq);
    }
    if (hCon) WinHttpCloseHandle(hCon);
    if (hSes) WinHttpCloseHandle(hSes);
    free(buf);
    return ret;
}

static DWORD WINAPI ScThreadProc(LPVOID param)
{
    StreamCache *sc = (StreamCache*)param;
    int fails = 0;
    for (;;) {
        int r, i;
        long long pos, limit, total;
        EnterCriticalSection(&sc->cs);
        if (sc->abort) { LeaveCriticalSection(&sc->cs); break; }
        if (sc->seekTo >= 0) {
            long long want = sc->seekTo;
            sc->seekTo = -1;
            sc->failed = 0;
            /* 目标已被缓冲就从连续覆盖的末尾继续，不重复下载 */
            sc->dlPos = ScContigEndLocked(sc, want);
            fails = 0;
        }
        if (sc->failed) {
            /* 失败后线程不退出：留着待命，定位请求可以重新激活；
             * 退出会让“跳到缓冲外”的等待永远等不到数据 */
            LeaveCriticalSection(&sc->cs);
            WaitForSingleObject(sc->ev, 200);
            continue;
        }
        pos = sc->dlPos;
        total = sc->total;
        limit = 0;
        for (i = 0; i < sc->segCount; i++) {
            long long s = sc->segs[i].start;
            if (s > pos && (limit == 0 || s < limit)) limit = s;   /* 只管补到下一段之前 */
        }
        LeaveCriticalSection(&sc->cs);
        if (total > 0 && pos >= total) {
            WaitForSingleObject(sc->ev, 200);
            continue;
        }

        r = ScDownloadRange(sc, pos, limit);
        EnterCriticalSection(&sc->cs);
        if (sc->seekTo >= 0) { LeaveCriticalSection(&sc->cs); fails = 0; continue; }
        if (r == 1) {
            sc->dlPos = ScContigEndLocked(sc, pos);   /* 跳过刚填满的区间 */
            LeaveCriticalSection(&sc->cs);
            SetEvent(sc->ev);
            fails = 0;
            continue;
        }
        LeaveCriticalSection(&sc->cs);
        if (r == -2 || ++fails > 3) {   /* 内存不足或连续失败：置错，等定位重试 */
            EnterCriticalSection(&sc->cs);
            sc->failed = 1;
            LeaveCriticalSection(&sc->cs);
            SetEvent(sc->ev);
            continue;
        }
        Sleep(800);
    }
    return 0;
}

static void ScAbort(StreamCache *sc)
{
    HINTERNET r;
    if (!sc) return;
    EnterCriticalSection(&sc->cs);
    sc->abort = 1;
    r = sc->hReq;
    sc->hReq = NULL;
    LeaveCriticalSection(&sc->cs);
    if (r) WinHttpCloseHandle(r);   /* 打断阻塞的 WinHttpReadData */
    if (sc->ev) SetEvent(sc->ev);
}

static void ScFree(StreamCache *sc)
{
    int i;
    if (!sc) return;
    ScAbort(sc);
    if (sc->th) { WaitForSingleObject(sc->th, 3000); CloseHandle(sc->th); sc->th = NULL; }
    for (i = 0; i < sc->segCount; i++) free(sc->segs[i].buf);
    free(sc->segs);
    if (sc->ev) CloseHandle(sc->ev);
    DeleteCriticalSection(&sc->cs);
    free(sc);
}

/* 新建并启动一个内存缓冲会话（不碰磁盘） */
static StreamCache *ScStart(const wchar_t *url)
{
    StreamCache *sc;
    if (!url || !url[0]) return NULL;
    sc = (StreamCache*)calloc(1, sizeof(*sc));
    if (!sc) return NULL;
    InitializeCriticalSection(&sc->cs);
    sc->ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!sc->ev) { DeleteCriticalSection(&sc->cs); free(sc); return NULL; }
    wcsncpy(sc->url, url, 2047);
    sc->url[2047] = 0;
    sc->seekTo = -1;
    sc->th = CreateThread(NULL, 0, ScThreadProc, sc, 0, NULL);
    if (!sc->th) { ScFree(sc); return NULL; }
    return sc;
}

/* 让下载线程改从绝对偏移 abs 重新开始（定位用）。已下载的各段都保留。
 * 任意线程可调用；不阻塞，实际续拉由下载线程完成。 */
static void ScRestartFrom(StreamCache *sc, long long abs)
{
    HINTERNET r;
    if (!sc || abs < 0) return;
    EnterCriticalSection(&sc->cs);
    sc->seekTo = abs;
    sc->failed = 0;
    r = sc->hReq;
    sc->hReq = NULL;
    LeaveCriticalSection(&sc->cs);
    if (r) WinHttpCloseHandle(r);   /* 打断正在进行的读 */
    if (sc->ev) SetEvent(sc->ev);
}

/* 定位后把下载锚点对准“播放位置”：目标已缓冲 → 从该连续段末尾续拉；
 * 未缓冲 → 从目标前一点开始补。每次定位都显式调用，不依赖别的分支“顺手”纠正。
 * 这样无论旧的下载跑到了哪里，都会立刻让位给以播放位置为起点的新请求。 */
static void ScAnchorPlayback(StreamCache *sc, long long off)
{
    long long end, dlp, total;
    if (!sc || off < 0) return;
    EnterCriticalSection(&sc->cs);
    end = ScContigEndLocked(sc, off);
    dlp = sc->dlPos;
    total = sc->total;
    LeaveCriticalSection(&sc->cs);
    if (end <= off) {   /* 目标还没缓冲：从目标前一点拉，留出帧头对齐余量 */
        ScRestartFrom(sc, off > SC_SEEK_BACK ? off - SC_SEEK_BACK : 0);
        return;
    }
    if (total > 0 && end >= total) return;   /* 已下到片尾，没有可补的空档 */
    if (dlp != end) ScRestartFrom(sc, end);  /* 只补到下一个空档之前 */
}

/* 绝对偏移 off 是否已在某段缓冲里（判断定位目标是否“热数据”） */
static int ScCoversAbs(StreamCache *sc, long long off)
{
    int hit;
    if (!sc || off < 0) return 0;
    EnterCriticalSection(&sc->cs);
    hit = ScFindSegLocked(sc, off) >= 0;
    LeaveCriticalSection(&sc->cs);
    return hit;
}

/* 确保缓冲覆盖绝对偏移 off：不在已下载区间内就从 off 附近补下载并等待。
 * 返回 1=已覆盖，0=失败/中止。 */static int ScEnsureFrom(StreamCache *sc, long long off, volatile LONG *stop)
{
    long long end, total, dlp;
    int failed;
    LONG epoch;
    if (!sc || off < 0) return 0;
    epoch = InterlockedCompareExchange(&sc->seekEpoch, 0, 0);
    EnterCriticalSection(&sc->cs);
    end = ScContigEndLocked(sc, off);
    total = sc->total;
    dlp = sc->dlPos;
    LeaveCriticalSection(&sc->cs);
    if (end <= off) {
        ScRestartFrom(sc, off > SC_SEEK_BACK ? off - SC_SEEK_BACK : 0);
    } else if ((total <= 0 || end < total) && dlp > end) {
        /* 目标在旧缓冲里，但下载线程已经跑到更后面：让它从这段缓冲的
         * 末尾接着补，播到段尾才不会断（拖回旧位置后能继续往下听） */
        ScRestartFrom(sc, end);
    }
    for (;;) {
        if (stop && *stop) return 0;
        /* 又来了新的定位：放弃这次等待，让解码线程去处理更新的目标；
         * 否则旧目标没等到数据，声音与预缓冲就一直挂在已经被放弃的位置上 */
        if (InterlockedCompareExchange(&sc->seekEpoch, 0, 0) != epoch) return 0;
        EnterCriticalSection(&sc->cs);
        end = ScContigEndLocked(sc, off);
        total = sc->total;
        failed = sc->failed || sc->abort;
        LeaveCriticalSection(&sc->cs);
        if (end > off) return 1;
        if (total > 0 && off >= total) return 1;   /* 已到片尾 */
        if (failed) return 0;
        SetEvent(sc->ev);
        WaitForSingleObject(sc->ev, 60);
    }
}

/* 从绝对偏移 off 起向前找 MP3 帧头（最多约 64KB），返回帧起点；
 * 找不到就原样返回，让解码器自己跳过脏字节。 */
static long long ScAlignMp3(StreamCache *sc, long long off, volatile LONG *stop)
{
    unsigned char b[4096];
    long long pos = off;
    int tries;
    for (tries = 0; tries < 16; tries++) {
        int got = ScReadAt(sc, pos, b, (int)sizeof(b), stop);
        int i;
        if (got <= 0) return off;
        for (i = 0; i + 2 < got; i++) {
            int b1, ver, layer, br, sr;
            if (b[i] != 0xFF || (b[i + 1] & 0xE0) != 0xE0) continue;
            b1 = b[i + 1];
            ver = (b1 >> 3) & 3;
            layer = (b1 >> 1) & 3;
            br = (b[i + 2] >> 4) & 0x0F;
            sr = (b[i + 2] >> 2) & 3;
            /* MPEG1/2/2.5 Layer III，码率/采样率索引都不能是保留值 */
            if (ver != 1 && layer == 1 && br != 0 && br != 0x0F && sr != 3)
                return pos + i;
        }
        pos += got;
    }
    return off;
}

/* 文件最开头是 ID3 标签时返回标签长度（字节），否则 0。
 * 用于“定位到片头附近”时把目标落回真正的音频起点。 */
static long long ScId3End(StreamCache *sc, volatile LONG *stop)
{
    unsigned char h[10];
    long long first = -1;
    int i;
    if (!sc) return 0;
    EnterCriticalSection(&sc->cs);
    for (i = 0; i < sc->segCount; i++)
        if (first < 0 || sc->segs[i].start < first) first = sc->segs[i].start;
    LeaveCriticalSection(&sc->cs);
    if (first != 0) return 0;
    if (ScReadAt(sc, 0, h, 10, stop) < 10) return 0;
    if (h[0] == 'I' && h[1] == 'D' && h[2] == '3')
        return 10 + (long long)(((h[6] & 0x7F) << 21) | ((h[7] & 0x7F) << 14) |
                                ((h[8] & 0x7F) << 7) | (h[9] & 0x7F));
    return 0;
}

/* 首块数据是否就绪（非阻塞，UI 线程由定时器轮询）：
 * 1=可以开播，-1=失败/中止，0=继续等 */
static int ScPrimeState(StreamCache *sc)
{
    int st, i, best = -1;
    EnterCriticalSection(&sc->cs);
    if (sc->failed || sc->abort) st = -1;
    else {
        for (i = 0; i < sc->segCount; i++)
            if (best < 0 || sc->segs[i].start < sc->segs[best].start) best = i;
        /* 攒够几帧数据再开播（解码器会自己阻塞等待后续数据） */
        st = (best >= 0 && sc->segs[best].len >= 2048) ? 1 : 0;
    }
    LeaveCriticalSection(&sc->cs);
    return st;
}

/* 已知总字节数（0=还没拿到），用于无 Xing 头的 MP3 估算时长 */
static long long ScTotalBytes(StreamCache *sc)
{
    long long t;
    EnterCriticalSection(&sc->cs);
    t = sc->total;
    LeaveCriticalSection(&sc->cs);
    return t;
}

/* 旧版边下边播留下的未完成标记 <path>.lts（新版只在内存缓冲，不写这个标记）；
 * 与整段下载的断点文件 <path>.part 分开，两者互不干扰 */
static int CacheIsPartial(const wchar_t *audioPath)
{
    wchar_t mk[MAX_PATH];
    if (!audioPath || !audioPath[0]) return 0;
    swprintf(mk, MAX_PATH, L"%s.lts", audioPath);
    return GetFileAttributesW(mk) != INVALID_FILE_ATTRIBUTES;
}

/* 已有完整缓存？旧版留下的残缺文件直接删掉，
 * 否则会被当成“已缓存”而去播半截数据 */
static int CacheHaveComplete(const wchar_t *path)
{
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return 0;
    if (!CacheIsPartial(path)) return 1;
    DeleteFileW(path);
    return 0;
}

/* 延迟回收：引擎泵线程是异步退出的，立刻 free 会踩到正在读的会话 */
#define SC_DEAD_MAX 8
static StreamCache *g_scDead[SC_DEAD_MAX];
static DWORD         g_scDeadAt[SC_DEAD_MAX];
static int           g_scDeadN = 0;

static void ScFreeLater(StreamCache *sc)
{
    int i;
    if (!sc) return;
    if (g_scDeadN >= SC_DEAD_MAX) {
        /* 表满了：只回收已确认退出线程的最老一项；否则宁可先留在原地 */
        for (i = 0; i < g_scDeadN; i++) {
            if (!g_scDead[i]->th ||
                WaitForSingleObject(g_scDead[i]->th, 0) == WAIT_OBJECT_0) {
                ScFree(g_scDead[i]);
                for (; i + 1 < g_scDeadN; i++) {
                    g_scDead[i] = g_scDead[i + 1];
                    g_scDeadAt[i] = g_scDeadAt[i + 1];
                }
                g_scDeadN--;
                break;
            }
        }
        if (g_scDeadN >= SC_DEAD_MAX) return;   /* 实在腾不出位置就放弃回收这一项 */
    }
    g_scDead[g_scDeadN] = sc;
    g_scDeadAt[g_scDeadN] = GetTickCount();
    g_scDeadN++;
}

static void ScReapDead(void)
{
    DWORD now = GetTickCount();
    int i, w = 0;
    for (i = 0; i < g_scDeadN; i++) {
        int aged = (DWORD)(now - g_scDeadAt[i]) > 3000;
        int exited = !g_scDead[i]->th ||
                     WaitForSingleObject(g_scDead[i]->th, 0) == WAIT_OBJECT_0;
        if (aged && exited) { ScFree(g_scDead[i]); continue; }
        g_scDead[w] = g_scDead[i];
        g_scDeadAt[w] = g_scDeadAt[i];
        w++;
    }
    g_scDeadN = w;
}

/* 取消尚未开播的边下边播（首块数据到达前用户切台/停止/换集） */
static void PrimeCancel(void)
{
    if (!g_primeSc) return;
    if (g_hwnd) KillTimer(g_hwnd, PRIME_TIMER);
    ScAbort(g_primeSc);
    ScFreeLater(g_primeSc);
    g_primeSc = NULL;
}

/* 启动时清掉旧版本边下边播残留的未完成缓冲（新版不落盘，这里只做迁移）。
 * 只看 .lts 标记：<path>.part 是整段下载的断点续传文件，不能动 */
static void ScCleanStale(void)
{
    wchar_t dirs[2][MAX_PATH], pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int di;
    CacheDir(dirs[0], MAX_PATH);
    swprintf(dirs[1], MAX_PATH, L"%spodcasts", dirs[0]);
    for (di = 0; di < 2; di++) {
        if (di == 0) swprintf(pat, MAX_PATH, L"%s*.lts", dirs[0]);   /* 根目录已带反斜杠 */
        else swprintf(pat, MAX_PATH, L"%s\\*.lts", dirs[1]);
        h = FindFirstFileW(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            wchar_t mk[MAX_PATH], au[MAX_PATH];
            size_t n;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            swprintf(mk, MAX_PATH, L"%s\\%s", dirs[di], fd.cFileName);
            wcsncpy(au, mk, MAX_PATH - 1);
            au[MAX_PATH - 1] = 0;
            n = wcslen(au);
            if (n > 4 && _wcsicmp(au + n - 4, L".lts") == 0) {
                au[n - 4] = 0;
                DeleteFileW(au);   /* 残缺音频一起删 */
            }
            DeleteFileW(mk);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

/* 工具提示 */
static HWND     g_hwndTip = NULL;        /* 系统 tooltip：按钮 */
static HWND     g_hwndCapTip = NULL;     /* 标题栏按钮的 tracking tooltip */
static HWND     g_hwndChipTip = NULL;    /* 分类 chip 的 tracking tooltip（名称+播客数） */
static HWND     g_hwndPodTip = NULL;     /* 自定义 tooltip：播客封面+标题+作者 */
static HWND     g_hwndEpTip = NULL;      /* 剧集列表 tracking tooltip（不依赖标题截断） */
static HWND     g_hwndSubTip = NULL;     /* 字幕列表 tracking tooltip（悬停显示整条字幕） */
static int      g_tipPodIdx = -1;        /* 当前播客提示对应的条目下标 */
static int      g_tipIsRadio = 0;        /* 提示内容来自电台 tab 而不是播客 */

/* 顶栏状态文本（自绘跑马灯） */
static wchar_t  g_statusText[512] = L"就绪";   /* 当前显示内容 */
static wchar_t  g_statusBase[512] = L"就绪";   /* 持久内容（如“正在播放：…”），临时提示结束后恢复 */
static int      g_mqOffset = 0;       /* 滚动偏移（像素） */
static int      g_mqTextW = 0;        /* 状态文本像素宽，-1=需重测 */
static int      g_mqActive = 0;       /* 文本超长，正在滚动 */

#define TEMP_STATUS_MS 2600           /* 临时提示持续时间 */
static int      g_statusTempOn = 0;   /* 临时提示正在显示（定时器4在跑） */
static wchar_t  g_batchSavedBase[512] = L"";  /* 批量缓存前的 base（完成后恢复） */
static int      g_batchActive = 0;  /* 批量缓存进行中：SetStatus 重定向到 saved base */

static int      g_muted = 0;          /* 静音 */
static int      g_playMode = 0;       /* 播放模式：0=顺序 1=随机 2=单曲循环 */

/* feeds.txt 中的订阅源（UTF-8）与排序/布局配置 */
static char   **g_feedUrls = NULL;
static int      g_feedUrlCount = 0;
static int      g_sortCol = SORT_DATE;   /* 默认按日期 */
static int      g_sortDir = -1;          /* -1=降序 1=升序 */
static int      g_w1perm = 323;          /* 播客列宽，千分比 */
static int      g_w2perm = 383;          /* 剧集列宽，千分比 */
static int      g_volume = 80;           /* 音量 0-100 */
static int      g_winW = 480, g_winH = 360;  /* 窗口外框尺寸（含标题栏边框），用于保存/恢复 */
static int      g_winX = CW_USEDEFAULT, g_winY = CW_USEDEFAULT;  /* 窗口左上角，CW_USEDEFAULT=首次运行 */
/* 外挂字幕窗位置/大小；w/h<=0 表示没保存过，用默认右下角 */
static int      g_subX = 0, g_subY = 0, g_subW = 0, g_subH = 0;
static int      g_colW[3] = { 110, 88, 44 };  /* 剧集列表三列像素宽 */
static int      g_fontLevel = 0;  /* 字号级别 0=小(默认) 1=中 2=大，全局字体随级别+1pt */
static int      g_cfgExternal = 0;       /* 配置存储模式：1=外挂同目录 feeds.ini 0=内嵌 exe 尾部。
                                          * 仅运行时依据磁盘现状（有 feeds.ini 即外挂）得出，不写进配置 */
static int      g_skipSave = 0;          /* 导入配置后退出：不能让旧内存状态覆盖刚导入的尾部 */
static int      g_factoryReset = 0;      /* 恢复出厂设置：退出时跳过配置/电台历史写盘，避免刚删的痕迹复活 */
static int      g_darkMode = 1;          /* 夜间模式（存 ini：dark=1，默认开） */
static int      g_lang = 1;              /* 界面语言：0=简体中文 1=English（存 ini：lang，默认英文） */
static HBRUSH   g_bgBrush = NULL;        /* 主窗口背景刷，随主题重建 */

/* 定时关机：g_shutdownAt=UTC 秒（0=未启用），倒计时显示在标题栏。
 * g_shutIssued=1 表示 shutdown.exe 已发出，处于可撤销的宽限期。 */
static long long g_shutdownAt = 0;
static int       g_shutIssued = 0;

/* 任务栏缩略图工具栏（上一曲/播放暂停/下一曲/随机下一曲） */
static ITaskbarList3 *g_taskbar = NULL;
static UINT   g_wmTaskbarBtnCreated = 0;
static HICON  g_tbIco[5] = { NULL };   /* 0=prev 1=play 2=pause 3=next 4=shuffle */

static ULONG_PTR g_gdipToken = 0;

static volatile int g_feedsLoading = 0;
static volatile int g_downloading  = 0;
static int      g_fullReload = 0;    /* 本次加载是否为全量刷新（区别于单条添加） */

/* 播放 */
static volatile LONG g_mfInited = 0;  /* Media Foundation 是否已初始化（首次播放才初始化） */
static volatile LONG g_pbGen = 0;     /* 当前播放会话代号：换一次播放 +1，旧会话事件按代号丢弃 */
static int  g_playState = 0;          /* 0=停止 1=播放 2=暂停 */
static int  g_seeking   = 0;
static int  g_playPod = -1;         /* 正在播放的播客下标（哨兵 g_podCount=离线） */
static int  g_playEp  = -1;         /* 正在播放的剧集下标，独立于列表选中行 */
static wchar_t *g_playUrl = NULL;   /* 当前请求播放的音频 URL */
static long long g_dur100ns = 0;
static int  g_posSec = 0, g_durSec = 0;  /* 100ms 定时器缓存的进度（秒），供手机 /status 读 */
static int  g_pbHasPlayer = 0;      /* UI 侧：已投递播放且未 STOP */
static PbPlayer * volatile g_pbPlayer = NULL;   /* 当前自建引擎实例；停止即置空 */
static int g_recActive;                         /* 电台录制中（定义在后面录制段） */
static wchar_t g_recPath[MAX_PATH];             /* 录制文件路径（同上） */
static int RadioRecStop(void);

/* ================= 字幕 ================= */
static SubCue *g_subCues = NULL;     /* 当前剧集的字幕条目 */
static int     g_subCueCount = 0;
static int     g_subCurIdx = -1;     /* 当前播放位置对应的字幕下标，-1=无 */
static int     g_subShownIdx = -1;   /* 外挂窗最后显示过的字幕下标（间隙时沿用） */
static char   *g_subTransUrl = NULL; /* 当前加载内容的 URL（去重用）：字幕时是 transcriptUrl，章节时是 chaptersUrl */
static int     g_subKind = 0;        /* g_subCues 的内容类型：0=空 1=字幕 2=章节 */
static int     g_subBarKind = 1;     /* 桌面字幕内容偏好：1=字幕 2=章节（跟随最近点击的 subs/chapters tab，简介 tab 不改变） */
static int     g_subEnabled = 1;     /* 字幕总开关（按钮2） */
static int     g_subInDesc = 0;      /* 简介区显示模式：0=简介 1=字幕 2=章节 */
static HWND    g_listSub = NULL;     /* 简介区字幕/章节共用列表 */
static HWND    g_btnSubView = NULL;  /* tab1：简介 */
static HWND    g_btnSubTab = NULL;   /* tab2：字幕 */
static HWND    g_btnSubChap = NULL;  /* tab3：章节 */
static HWND    g_btnSubOn = NULL;    /* 方形按钮：外挂字幕开关（图案） */
static HWND    g_hwndSubBar = NULL;  /* 外挂置顶字幕窗口 */
static int     g_subNoSeek = 0;      /* 程序式 LB_SETCURSEL 时置 1，跳过点击跳转 */
static int     g_subTextW = 0;       /* 最长一条字幕的像素宽（横向滚动上限） */
static int     g_subXOff = 0;        /* 字幕列表自绘横向偏移（像素，0=最左） */
static DWORD   g_subSeekTick = 0;    /* 上次手动跳转字幕的时刻，避开 seek 未生效时的旧位置 */

/* 续播记忆：退出时把 g_playUrl+位置写进 ini，下次启动 feeds 加载完自动续播 */
static wchar_t  *g_resumeUrl = NULL;      /* 待续播的剧集 URL/本地路径 */
static long long g_resumeSec = 0;         /* 待续播的位置（秒） */
static long long g_resumeSeek100ns = 0;   /* 播放开始事件里一次性消费的待定位 */
static int       g_resumePaused = 0;      /* 退出时是暂停：重开后定位到位但保持暂停 */
static int       g_resumeKind = 0;        /* 退出时最后在播：0=无 1=播客 2=电台 */

/* 每播客续播标记：记住每个订阅“上次听到哪”（剧集 URL + 秒数）。
 * 键用 feed URL 的 FNV-1a 哈希（列表下标会因增删/排序漂移，URL 不会）；
 * ini 行 lastep=<hex>,<sec>,<utf8url>，启动时清掉对不上现有订阅的孤儿记录。 */
typedef struct {
    unsigned int  hash;
    wchar_t      *epUrl;
    long long     sec;
} LastEp;
static LastEp  *g_lastEps = NULL;
static int      g_lastEpCount = 0, g_lastEpCap = 0;

/* 每播客“已看”水位：新剧集角标用的最大已看 dateKey。
 * 键同 LastEp（feed URL 哈希）；无记录视为全部已看（新订阅不炸角标）。
 * ini 行 seenep=<hex>,<hi>,<lo>（dateKey 拆两个 32 位写，避开 %lld 兼容性） */
typedef struct {
    unsigned int hash;
    long long    seenKey;
} SeenEp;
static SeenEp  *g_seenEps = NULL;
static int      g_seenEpCount = 0, g_seenEpCap = 0;

/* 剧集收藏：键同 LastEp（feed URL 哈希），值为剧集 URL；ini 行 fav=<hex>,<utf8url> */
typedef struct {
    unsigned int  hash;
    wchar_t      *epUrl;
} FavEp;
static FavEp   *g_favs = NULL;
static int      g_favCount = 0, g_favCap = 0;

/* 手动指定的单集字幕地址：RSS 没带 podcast:transcript 时的补救。
 * 键为剧集音频 URL 的 FNV-1a 哈希；ini 行 trans=<hex>,<utf8url> */
typedef struct {
    unsigned int hash;
    char        *url;
} SubOv;
static SubOv   *g_subOvs = NULL;
static int      g_subOvCount = 0, g_subOvCap = 0;

/* 每播客自动刷新间隔：-1 跟随全局 / 0 关闭 / >0 分钟；ini 行 podrefresh=<hex>,<min> */
typedef struct {
    unsigned int hash;
    int          min;
} PodRefresh;
static PodRefresh *g_podRefs = NULL;
static int         g_podRefCount = 0, g_podRefCap = 0;

/* 剧集 ListView 行 → Podcast.eps 下标映射（过滤后行号不再等于剧集下标） */
static int *g_epMap = NULL;
static int  g_epMapCount = 0, g_epMapCap = 0;

/* 剧集过滤：标题子串（空=不过滤）+ 只显示已收藏 */
static wchar_t g_epFilter[128] = L"";
static int     g_favOnly = 0;

static int EpIdxOfRow(int row);
static int RowOfEpIdx(int ep);

/* 手机播放/遥控 HTTP 服务 */
/* 端口优先用 80（Windows 防火墙常已放行，手机最容易连上），占用再依次降级 */
static const unsigned short PHONE_PORTS[] = { 80, 8080, 17532 };
static CRITICAL_SECTION g_nowCs;                      /* 保护下面两个“正在播放”字段 */
static wchar_t g_nowPath[MAX_PATH] = L"";             /* 正在播放的本地 mp3 全路径 */
static wchar_t g_nowTitle[256]     = L"";             /* 正在播放的剧集标题 */
static SOCKET  g_httpSock  = INVALID_SOCKET;
static HANDLE  g_httpThread = NULL;
static volatile int g_httpStop = 0;
static unsigned short g_httpPort = 0;                 /* 实际绑定成功的端口 */
#define WM_APP_REMOTE_SEEK (WM_APP + 6)   /* wParam: 0=后退15秒 1=前进15秒 */
#define WM_APP_REMOTE_SHUT (WM_APP + 7)   /* wParam: 定时分钟数，0=取消 */
#define WM_APP_REMOTE_POS  (WM_APP + 8)   /* wParam: 定位千分比 0..1000（手机进度条拖动） */
#define WM_APP_REMOTE_VOL  (WM_APP + 9)   /* wParam: 音量 0..100（手机音量条） */
#define WM_APP_REMOTE_PLAYEP (WM_APP + 10) /* wParam=pod lParam=ep（手机点选剧集） */
#define WM_APP_REMOTE_MODE   (WM_APP + 11) /* 手机切换播放模式（循环切换） */
#define WM_APP_REMOTE_SPEED  (WM_APP + 12) /* wParam: 倍速 50..300（百分之一） */
#define WM_APP_REMOTE_PLAYRADIO (WM_APP + 19) /* wParam: 电台下标（手机选台播放） */

/* 批量缓存：Ctrl+多选剧集后点缓存按钮，独立线程逐集下载（不打断播放） */
#define WM_APP_BATCH_DONE    (WM_APP + 13) /* wParam=ok(0/1) */
#define WM_APP_BATCH_FINISH  (WM_APP + 14) /* wParam=成功数, lParam=总数 */
#define WM_APP_BATCH_PROGRESS (WM_APP + 16) /* wParam=当前集百分比 0-100 */
#define WM_APP_SEARCH_DONE    (WM_APP + 17) /* lParam=SearchResult* */
#define WM_APP_CACHE_NOT_WRITABLE (WM_APP + 18)  /* 缓存目录不可写（UI 线程提示） */
#define WM_APP_ICY_META     (WM_APP + 21) /* lParam=IcyMeta*（解析好的帧，UI 线程消费后 free） */
#define WM_APP_ICY_HEADERS  (WM_APP + 22) /* lParam=IcyHeaders*（电台响应头信息） */
#define WM_APP_RADIO_NAMED  (WM_APP + 23) /* lParam=RadioNamed*（添加后后台解析到的台名） */
#define WM_APP_AFMT         (WM_APP + 24) /* wParam=会话代号, lParam=RadioAf*（真实音频格式） */

/* 拖放（OLE IDropTarget）：悬停行与拖放状态，实现见 WndProc 之前 */
static IDropTarget *g_pDrop;             /* 全局拖放目标（进程内单例） */
static int g_dragRow = -1;               /* 当前悬停的剧集行，-1=不在剧集列表上 */
#define WM_APP_FEED_PROGRESS (WM_APP + 15) /* wParam=已加载数, lParam=总数 */

/* ================= 多语言（简体中文 / English） ================= */
enum {
    TR_READY = 0,
    TR_SHUTDOWN_TITLE,          /* 标题栏倒计时格式串 */
    TR_COL_TITLE, TR_COL_DATE, TR_COL_DUR, TR_COL_PODCAST,
    TR_UNTITLED,
    TR_CACHED, TR_CACHE_SUBTITLE, TR_UNKNOWN_POD, TR_CACHED_FMT,
    TR_OFFLINE_LOCAL,
    TR_AUDIO, TR_MONO, TR_STEREO, TR_MULTICH,
    TR_CANT_OPEN, TR_LOADING_FEEDS, TR_PREPARING, TR_DL_THREAD_FAIL,
    TR_PLAYING_OFFLINE_FMT, TR_PLAYING_FMT,
    TR_STOPPED, TR_FINISHED, TR_PLAY_ERROR, TR_FMT_UNSUPPORTED,
    TR_DL_PROGRESS_FMT, TR_AUDIO_GONE, TR_DL_FAILED, TR_NO_AUDIO_DEV,
    TR_OFFLINE_HINT, TR_NO_FEEDS_HINT,
    TR_F_TITLE, TR_F_DESC, TR_F_AUTHOR, TR_F_LANG, TR_F_HOME,
    TR_F_COPYRIGHT, TR_F_FEEDURL, TR_F_PUBDATE, TR_F_LOCALFILE, TR_F_LINK,
    TR_TIP_PODCAST_FMT, TR_TIP_PUBDATE_FMT, TR_TIP_DUR_FMT,
    TR_CACHE_VIEW_DESC,
    TR_INPUT_TITLE, TR_OK, TR_CANCEL, TR_YES, TR_NO, TR_IB_OPML, TR_IB_M3U,
    TR_DUP_FEED, TR_MAX_FEEDS,
    TR_M_OPEN_CACHE, TR_M_CHANGE_CACHE, TR_M_DEFAULT_CACHE,
    TR_M_CACHE_CLEAN, TR_CC_OFF, TR_CC_DAYS_FMT, TR_CC_SET_FMT,
    TR_SEARCH_HINT,
    TR_M_NIGHT, TR_M_LANGUAGE, TR_LANG_ZH, TR_LANG_EN,
    TR_M_SHUTDOWN, TR_M_SHUT_CANCEL, TR_SHUT_IN_MINS_FMT,
    TR_M_CUSTOM, TR_CUSTOM_TITLE, TR_CUSTOM_LABEL, TR_CUSTOM_BAD,
    TR_SHUTTING_DOWN,
    TR_M_FONT_FMT, TR_FONT_S, TR_FONT_M, TR_FONT_L,
    TR_M_ABOUT, TR_ABOUT_TEXT,
    TR_NIGHT_ON, TR_NIGHT_OFF, TR_FONT_SWITCHED,
    TR_SHUT_SET, TR_SHUT_CANCELED, TR_SHUT_DENIED,
    TR_CACHE_CHANGED, TR_CACHE_RESET,
    TR_MOVE_Q_NEW_FMT, TR_MOVE_Q_DEF_FMT, TR_MOVE_CACHE, TR_BROWSE_CACHE,
    TR_MOVE_Q_NEW_DL_FMT, TR_DIR_CONFLICT,
    TR_TB_PREV, TR_TB_PLAY, TR_TB_PAUSE, TR_TB_NEXT, TR_TB_SHUFFLE,
    TR_TIP_PREV, TR_TIP_PLAYPAUSE, TR_TIP_NEXT, TR_TIP_STOP, TR_TIP_MUTE,
    TR_TIP_ADD, TR_TIP_SETTINGS,
    TR_TIP_SPEED,
    TR_PM_ORDER, TR_PM_SHUFFLE, TR_PM_REPEAT, TR_PM_ONCE,
    TR_PHONE_TITLE, TR_PHONE_FAIL,
    TR_PHONE_ON, TR_PHONE_OFF, TR_PHONE_FW,
    TR_SPEED_SET,
    TR_TIP_CACHE, TR_BATCH_PROGRESS_FMT, TR_BATCH_DONE_FMT, TR_BATCH_NOSEL, TR_BATCH_RUNNING,
    TR_TIP_SUBON,
    TR_BATCH_DONE_CAP, TR_BATCH_CANCELLED, TR_BATCH_STOPPING,
    TR_LOADING_PROG,
    TR_FEED_FAIL_TITLE, TR_FEED_FAIL_SUB, TR_STALE_SUB,
    TR_M_IMPORT, TR_M_EXPORT, TR_M_EXP_OPML, TR_M_EXP_INI,
    TR_IMP_TITLE, TR_EXP_OPML_CAP, TR_EXP_INI_CAP, TR_EXP_DONE, TR_EXP_FAIL,
    TR_M_EXP_M3U, TR_EXP_M3U_CAP, TR_IMP_M3U_OK_FMT, TR_IMP_M3U_NONE, TR_M3U_EMPTY,
    TR_IMP_INI_Q, TR_IMP_INI_DONE, TR_IMP_WRITE_FAIL,
    TR_IMP_OPML_OK_FMT, TR_IMP_OPML_NONE, TR_IMP_UNKNOWN, TR_IMP_FAIL,
    TR_CFGMODE_CAP, TR_CFGMODE_BODY, TR_CFGMODE_DELINI_Q,
    TR_M_CFGMODE, TR_M_CFG_EMB, TR_M_CFG_EXT,
    TR_CFGMODE_EMB_DONE, TR_CFGMODE_EXT_DONE, TR_CFGMODE_FAIL,
    TR_CTX_REFRESH, TR_CTX_DELETE_POD, TR_CTX_DEL_POD_CACHE,
    TR_CTX_DEL_ALL_CACHE, TR_CTX_OPEN_FOLDER, TR_CTX_DOWNLOAD,
    TR_CTX_DEL_EP_CACHE, TR_REFRESH_QUEUED,
    TR_CTX_COPY_EP_URL, TR_CTX_COPY_FEED_URL,
    TR_CTX_ADD_POD,
    TR_CLIP_OK, TR_CLIP_FAIL,
    TR_M_AUTOREFRESH, TR_AR_MIN_FMT, TR_AR_SET_FMT,
    TR_M_TRAY_SOUND, TR_SOUND_ON, TR_SOUND_OFF,
    TR_BALLOON_NEW_FMT,
    TR_TIP_FILTER, TR_FAV_ONLY_TIP,
    TR_CTX_FAV, TR_CTX_UNFAV, TR_FAV_ON, TR_FAV_OFF,
    TR_M_REFRESH_INT, TR_RI_FOLLOW, TR_TRAY_NEW_FMT,
    TR_CAP_MIN, TR_CAP_TRAY, TR_CAP_MAX, TR_CAP_RESTORE, TR_CAP_CLOSE,
    TR_TIP_PHONE, TR_CTX_REVEAL,
    TR_CTX_FAV_N_FMT, TR_CTX_UNFAV_N_FMT, TR_CTX_DL_N_FMT,
    TR_CTX_DELCACHE_N_FMT, TR_DELCACHE_DONE_FMT,
    TR_FAV_BATCH_ON_FMT, TR_FAV_BATCH_OFF_FMT,
    TR_TB_EXIT, TR_M_REFRESH_NOW,
    TR_CTX_IMPORT_SUB, TR_SUB_TITLE, TR_SUB_LABEL, TR_SUB_SAVED, TR_SUB_BAD,
    TR_DROP_NO_EP,
    TR_SUB_VIEW_DESC, TR_SUB_VIEW_LIST, TR_SUB_ON, TR_SUB_OFF,
    TR_DROP_HINT_FMT, TR_DROP_HINT_SEL, TR_DROP_HINT_IMPORT,
    TR_SUB_VIEW_CHAPTERS,
    TR_M_CLEAN_ORPHAN, TR_ORPHAN_DONE_FMT,
    TR_PH_CHAPTERS, TR_PH_SUBS,
    TR_CLN_TITLE, TR_CLN_SCOPE_ORPHAN, TR_CLN_SCOPE_CUR, TR_CLN_SCOPE_ALL,
    TR_CLN_T_AUDIO, TR_CLN_T_SUB, TR_CLN_T_CHAP, TR_CLN_T_COVER, TR_CLN_T_META,
    TR_CLN_T_REC, TR_CLN_STAT_FMT, TR_CLN_NONE,
    TR_CLN_DEL_FW, TR_CLN_FACTORY,
    TR_CLN_FW_ASK, TR_CLN_FW_OK, TR_CLN_FW_NOOP,
    TR_CLN_FACTORY_ASK,
    TR_RADIO, TR_RADIO_TAB, TR_PLAYING_LIVE_FMT, TR_PODCAST_TAB,
    TR_NOW_PLAYING,
    TR_CTX_ADD_RADIO, TR_CTX_RADIO_PLAY, TR_CTX_RADIO_RENAME, TR_CTX_DEL_RADIO,
    TR_CTX_DEL_RADIO_N_FMT, TR_CTX_DEL_POD_N_FMT,
    TR_RADIO_ADD_TITLE, TR_RADIO_RENAME_TITLE,
    TR_RADIO_NAME_LABEL, TR_RADIO_URL_LABEL, TR_RADIO_RENAME_LABEL,
    TR_RADIO_BAD_URL, TR_RADIO_DUP, TR_RADIO_MAX, TR_RADIO_EMPTY,
    TR_COL_TRACK, TR_COL_TIME,
    TR_F_NOW, TR_F_BITRATE, TR_F_FORMAT, TR_F_GENRE,
    TR_F_SR, TR_F_CH, TR_CTX_REFRESH_N_FMT, TR_CTX_DEL_PODCACHE_N_FMT,
    TR_M_PLAYBACK, TR_PB_SEC_FMT, TR_RC_TIMES_FMT, TR_RC_INF, TR_PLAY_SET_FMT,
    TR_PS_CAP, TR_PS_PRE, TR_PS_DELAY, TR_PS_RETRY,
    TR_PS_PRE_VAL_FMT, TR_PS_SEC1_FMT, TR_PS_HINT,
    TR_M_LISTENBRAINZ, TR_LB_TOKEN, TR_LB_LOGIN, TR_LB_LOGOUT,
    TR_LB_NONE, TR_LB_OK_FMT, TR_LB_BAD, TR_LB_CONNECTING,
    TR_LB_CHK_RADIO, TR_LB_CHK_POD, TR_LB_CHK_NOW, TR_LB_HINT, TR_LB_FAIL_FMT,
    TR_LB_WL_ON, TR_LB_WL_ALLOW_N_FMT, TR_LB_WL_DISALLOW_N_FMT,
    TR_LB_WL_STAT_FMT, TR_LB_WL_CLEAR, TR_LB_WL_CLEARED,
    TR_RADIO_SEARCH_TITLE, TR_RADIO_SEARCH_HINT, TR_COL_COUNTRY,
    TR_RADIO_REC_START, TR_RADIO_REC_STOP, TR_RADIO_REC_SAVED, TR_RADIO_REC_FAIL,
    TR_RADIO_REC_ON_FMT, TR_RADIO_REC_SAVED_FMT,
    TR_REC_LIST_FMT, TR_REC_LIST_EMPTY, TR_REC_LIST_HINT,
    TR_TAB_ALL, TR_TAB_NAME_LABEL, TR_TAB_NEW_TITLE, TR_TAB_RENAME_TITLE,
    TR_TAB_DELETE, TR_TAB_CLEAR, TR_TAB_DEL_ASK_FMT, TR_TAB_MAX,
    TR_TAB_EMPTY_HINT, TR_TAB_MOVE_TO, TR_TAB_ALL_ONLY, TR_TAB_MOVED_FMT,
    TR_TAB_UNMOVED, TR_TAB_CLEARED,
    TR_OPML_IMPORT_TAB_FMT, TR_OPML_EXPORT_GROUP, TR_OPML_UNGROUPED,
    TR_CTX_COPY_RADIO_URL,
    TR_NO_FEEDS_DESC,
    TR_CTX_CLEAN_REC, TR_REC_DEL_ASK_FMT, TR_REC_DEL_DONE_FMT,
    TR_CTX_COPY_CACHE_LINK,
    TR_RTAB_EMPTY_HINT, TR_RTAB_MOVED_FMT, TR_RTAB_CLEARED, TR_RTAB_DEL_ASK_FMT,
    TR_N
};

static const wchar_t *tr(int id)
{
    static const wchar_t *const zh[TR_N] = {
        L"就绪",
        L"LiteTune ｜ %d:%02d 后关机",
        L"标题", L"日期", L"时长", L"播客",
        L"(Untitled)",
        L"已缓存", L"本地缓存音频，断网也可播放", L"未知播客", L"已缓存 (%d)",
        L"离线播放本地音频",
        L"音频", L"单声", L"立体", L"多声",
        L"无法打开音频文件", L"正在加载订阅...", L"准备音频...", L"下载线程创建失败",
        L"正在播放（离线）：%s", L"正在播放：%s",
        L"已停止", L"播放完毕", L"播放出错",
        L"不支持的音频容器或编码",
        L"下载音频中... %d%%", L"音频已失效", L"音频下载失败",
        L"无法开始播放：未找到可用的音频输出设备",
        L"没有订阅也能听：正在播放列表最后的「已缓存」，无需联网",
        L"还没有订阅，点左上角「+」按钮添加播客或电台",
        L"标题", L"描述", L"作者", L"语言", L"主页",
        L"版权", L"订阅地址", L"发布", L"本地文件", L"链接",
        L"\r\n播客：%s", L"\r\n发布：%s", L"\r\n时长：%s",
        L"【已缓存】\r\n本地缓存音频共 %d 个，无需联网即可播放。\r\n\r\n"
            L"缓存内容来自各播客已播放（自动下载）的音频；更改缓存目录请用右上角设置按钮。",
        L"添加播客订阅",
        L"确定", L"取消", L"是", L"否", L"从 OPML 文件导入...", L"从 m3u 文件导入...",
        L"该订阅地址已存在", L"订阅数量已达上限",
        L"打开缓存目录", L"更改缓存目录...", L"恢复默认目录",
        L"自动清理缓存", L"关", L"%d 天", L"自动清理缓存：%s",
        L"输入关键词搜索 iTunes（或直接粘 RSS 地址）：",
        L"夜间模式", L"语言", L"简体中文", L"English",
        L"定时关机", L"取消定时关机", L"%d 分钟后关机",
        L"自定义分钟数...", L"自定义定时关机",
        L"输入多少分钟后关机（1-600）：",
        L"请输入 1 到 600 之间的整数分钟",
        L"正在关机…（60 秒内可取消）",
        L"切换字号（当前：%s）", L"小", L"中", L"大",
        L"关于 LiteTune",
        L"LiteTune  版本 2.0.1\r\n\r\n"
            L"轻量级播客播放器：订阅 RSS、自动缓存、离线收听。\r\n\r\n"
            L"纯 C + Win32 API 编写，单文件绿色便携，\r\n不依赖任何第三方 DLL。",
        L"夜间模式已开启", L"夜间模式已关闭", L"字号已切换",
        L"定时关机已设定（可在菜单中取消）", L"定时关机已取消",
        L"关机请求被系统拒绝",
        L"缓存目录已更改", L"缓存目录已恢复默认",
        L"当前缓存目录有 %d 个缓存文件，是否移动到新目录？",
        L"当前缓存目录有 %d 个缓存文件，是否移动到默认目录？",
        L"移动缓存", L"选择缓存目录",
        L"当前缓存目录有 %d 个缓存文件、%d 个正在下载。\r\n"
            L"下载中的完成后会自动存到新目录；是否移动已有缓存？",
        L"目标文件夹里有与当前缓存同名的文件，为避免覆盖，缓存文件没有移动。\r\n\r\n"
            L"目录已切换，新下载会直接存到新文件夹；旧缓存仍在原位置，可手动移走。",
        L"上一曲", L"播放", L"暂停", L"下一曲", L"随机下一曲",
        L"上一首", L"播放 / 暂停", L"下一首", L"停止", L"静音",
        L"添加播客", L"设置", L"点击选择播放速度",
        L"顺序播放", L"随机播放", L"单曲循环", L"一次性播放",
        L"手机播放/遥控",
        L"手机服务启动失败（端口被占用？）",
        L"手机服务已开启", L"手机服务已关闭",
        L"服务已在本机开启，但防火墙未放行，手机连不上。\r\n\r\n"
            L"请在弹出的权限窗口点「是」；若已错过，可用管理员身份打开命令行执行：\r\n"
            L"netsh advfirewall firewall add rule name=\"LiteTune Phone\" "
            L"dir=in action=allow program=\"本程序完整路径\" enable=yes profile=any\r\n\r\n"
            L"另外，手机要连页面上标注 WiFi/以太网 的地址；复制到别的电脑运行时，"
            L"那台电脑也会重新询问一次防火墙权限。",
        L"倍速 %s",
        L"只显示已缓存",
        L"批量缓存 %d/%d…", L"批量缓存完成（成功 %d/%d 集）",
        L"请先选择要缓存的剧集（Ctrl+点击）", L"批量缓存进行中",
        L"外挂字幕窗开关",
        L"批量缓存完成（成功 %d/%d 集，超上限部分未缓存）",
        L"已取消批量下载", L"正在停止批量下载…",
        L"正在加载订阅 %d/%d ...",
        L"加载失败的订阅",
        L"无法获取或解析，按 × 按钮可删除；刷新可重试",
        L"刷新失败，显示缓存内容",
        L"导入...", L"导出", L"OPML 订阅列表 (opml)", L"配置文件 (feeds.ini)",
        L"导入", L"导出 OPML", L"导出配置",
        L"已导出", L"无法写入文件",
        L"电台列表 (m3u)", L"导出电台列表", L"已从 m3u 导入 %d 个电台",
        L"m3u 中没有可新增的电台（可能都已存在）", L"没有可导出的电台",
        L"导入配置将覆盖当前的订阅与全部设置，重启 LiteTune 后生效。\r\n是否继续？",
        L"配置导入成功，重新打开 LiteTune 后生效。\r\n程序现在将退出。",
        L"写入配置失败（exe 被占用或只读？）",
        L"已从 OPML 导入 %d 个新订阅",
        L"OPML 中没有发现新订阅（可能都已存在）",
        L"无法识别的文件格式", L"无法读取文件",
        L"配置存储方式",
        L"首次运行，请选择配置的保存方式（之后可在设置里随时更改）：\r\n\r\n"
            L"内嵌到程序内：配置写进 exe 尾部，单文件便携，复制 exe 即连配置一起带走。\r\n\r\n"
            L"外挂 feeds.ini：配置存为同目录的 feeds.ini，便于升级、备份，也可手动编辑。",
        L"切换到内嵌会删除同目录的 feeds.ini。\r\n是否继续？",
        L"配置存储位置", L"内嵌到程序内", L"外挂 feeds.ini",
        L"配置已切换为内嵌", L"配置已切换为外挂 feeds.ini",
        L"切换配置存储方式失败（exe 被占用或只读？）",
        L"刷新播客", L"删除播客", L"删除缓存文件",
        L"清理下载剧集...", L"打开缓存文件夹", L"下载", L"删除缓存",
        L"已加入刷新队列，稍后自动开始",
        L"复制剧集链接", L"复制 Feed URL",
        L"添加订阅...",
        L"已复制到剪贴板", L"复制失败",
        L"自动刷新", L"%d 分钟", L"自动刷新：%s",
        L"新剧集提示音", L"提示音已开启", L"提示音已关闭",
        L"发现 %d 集新剧集",
        L"按标题过滤剧集", L"只显示已收藏",
        L"收藏", L"取消收藏", L"已收藏", L"已取消收藏",
        L"刷新间隔", L"跟随全局设置", L"LiteTune - %d 集新剧集",
        L"最小化到任务栏", L"最小化到托盘", L"最大化", L"向下还原", L"关闭",
        L"手机播放/遥控", L"打开文件位置",
        L"收藏选中的 %d 集", L"取消收藏选中的 %d 集", L"下载选中的 %d 集",
        L"删除选中的 %d 集缓存", L"已删除 %d 集缓存",
        L"已收藏 %d 集", L"已取消收藏 %d 集",
        L"退出", L"立即刷新全部订阅",
        L"导入字幕...", L"导入字幕",
        L"输入字幕网络地址，或本地 VTT/SRT 文件(留空则清除)：",
        L"字幕已保存",
        L"需填写 http:// 或 https:// 开头的地址，或选择一个存在的字幕文件",
        L"请把字幕拖到某一集上",
        L"简介", L"字幕", L"字幕开", L"字幕关",
        L"松开鼠标即把字幕挂到「%s」",
        L"松开鼠标即把字幕挂到当前选中的剧集",
        L"松开鼠标即导入",
        L"章节",
        L"清理缓存与程序痕迹...", L"已删除 %d 个无用缓存文件",
        L"（本集没有章节信息）", L"（本集没有字幕）",
        L"清理缓存与痕迹", L"失效的播客（已删除订阅）", L"现有播客的缓存", L"全部缓存文件",
        L"播客音频", L"字幕", L"章节", L"封面", L"订阅信息", L"电台录音",
        L"将删除 %d 个文件，共 %d.%d MB", L"没有可清理的文件",
        L"删除防火墙规则", L"恢复出厂设置并退出",
        L"确定删除 LiteTune Phone 入站防火墙规则吗？\r\n删除后手机遥控将无法连接电脑，需要时会再次询问添加。",
        L"防火墙规则已删除",
        L"防火墙规则未删除（不存在或已取消）",
        L"恢复出厂设置将永久删除：\r\n\r\n· 全部缓存文件与子目录\r\n· 配置（feeds.ini 与内嵌配置）\r\n· LiteTune Phone 防火墙规则\r\n\r\n此操作不可恢复。完成后程序自动退出，你可以直接删除 LiteTune.exe，做到无痕卸载。\r\n\r\n是否继续？",
        L"网络电台", L"电台", L"正在收听：%s", L"播客", L"正在播放：",
        L"添加电台", L"播放", L"修改台名", L"删除电台",
        L"删除 %d 个电台", L"删除 %d 个播客",
        L"添加电台", L"修改台名",
        L"名称（留空自动取名）", L"流地址（http/https）", L"电台名称",
        L"流地址必须以 http:// 或 https:// 开头", L"该电台地址已存在",
        L"电台数量已达上限", L"还没有电台，右键空白处添加电台",
        L"曲目", L"时间",
        L"正在播放", L"码率", L"格式", L"类型",
        L"采样率", L"声道", L"刷新 %d 个播客", L"删除 %d 个播客的缓存文件",
        L"播放缓冲与重连...", L"%d 秒", L"%d 次", L"无限", L"播放设置已更新",
        L"缓冲容量", L"预缓冲", L"重连延迟", L"重连次数",
        L"%d%%（%d.%d 秒）", L"%d.%d 秒",
        L"预缓冲只在开播和卡顿后生效；播放中可一直缓存到容量上限",
        L"ListenBrainz…", L"User Token", L"连接", L"注销",
        L"未连接", L"已连接：%s", L"验证失败", L"验证中…",
        L"上传电台曲目", L"上传播客剧集", L"上报“正在听”",
        L"Token 在 listenbrainz.org 账号设置里生成，仅保存在本地配置",
        L"ListenBrainz 上传失败：HTTP %d",
        L"上传到 ListenBrainz",
        L"允许 %d 个上传到 ListenBrainz",
        L"取消 %d 个上传到 ListenBrainz",
        L"已允许 %d 个电台 / %d 个播客",
        L"清空上传名单",
        L"已清空上传名单",
        L"添加电台", L"输入电台名称搜索（或直接粘流地址）：", L"国家/标签",
        L"录制当前电台", L"停止录制", L"录制已保存", L"录制失败：请在电台播放时操作",
        L"正在录制：%s", L"录制已保存：%s",
        L"已录制的电台 (%d)", L"还没有录音。播放电台时右键选择「录制当前电台」，录完会出现在这里。",
        L"双击任意一行即可播放；录音文件保存在缓存目录的 radio_rec 文件夹。",
        L"全部", L"分类名称", L"新建分类", L"重命名分类",
        L"删除分类", L"清空分类",
        L"删除分类“%s”？该分类下的播客会回到“全部”。", L"最多只能建 8 个分类",
        L"该分类下还没有播客，可拖入",
        L"归入分类", L"移出分类（回到全部）", L"%d 个播客已归入“%s”",
        L"已移出分类", L"分类已清空，播客都还在“全部”里",
        L"把新导入的订阅放进分类“%s”？", L"按分类导出为分组 outline？",
        L"未分类",
        L"复制电台地址",
        L"还没有订阅，右键空白处添加播客",
        L"清理录制电台...",
        L"删除这条录音？\r\n\r\n%s",
        L"已删除 %d 条录音",
        L"复制缓存链接",
        L"该分类下还没有电台，可拖入", L"%d 个电台已归入“%s”",
        L"分类已清空，电台都还在“全部”里",
        L"删除分类“%s”？该分类下的电台会回到“全部”。",
    };
    static const wchar_t *const en[TR_N] = {
        L"Ready",
        L"LiteTune ｜ Shut down in %d:%02d",
        L"Title", L"Date", L"Duration", L"Podcast",
        L"(Untitled)",
        L"Cached", L"Local cached audio, playable offline", L"Unknown podcast",
        L"Cached (%d)",
        L"Play local audio offline",
        L"Audio", L"Mono", L"Stereo", L"Multi",
        L"Cannot open audio file", L"Loading feeds...", L"Preparing audio...",
        L"Failed to start download thread",
        L"Playing (offline): %s", L"Playing: %s",
        L"Stopped", L"Playback finished", L"Playback error",
        L"Unsupported audio container or codec",
        L"Downloading audio... %d%%", L"Audio is no longer available",
        L"Audio download failed",
        L"Cannot play: no available audio output device",
        L"No subscription needed: select the last \"Cached\" entry to listen offline",
        L"No subscriptions yet. Click the \"+\" button at top-left to add a podcast or radio station",
        L"Title", L"Description", L"Author", L"Language", L"Homepage",
        L"Copyright", L"Feed URL", L"Published", L"Local file", L"URL",
        L"\r\nPodcast: %s", L"\r\nPublished: %s", L"\r\nDuration: %s",
        L"[Cached]\r\n%d local audio file(s), playable without a network.\r\n\r\n"
            L"Audio is cached automatically when played. Use the Settings button "
            L"at the top-right to change the cache folder.",
        L"Add Podcast Feed",
        L"OK", L"Cancel", L"Yes", L"No", L"Import from OPML file...", L"Import from m3u file...",
        L"This feed already exists", L"Maximum number of feeds reached",
        L"Open Cache Folder", L"Change Cache Folder...", L"Restore Default Folder",
        L"Auto-Clean Cache", L"Off", L"%d days", L"Auto-clean cache: %s",
        L"Enter keyword to search iTunes (or paste an RSS URL):",
        L"Night Mode", L"Language", L"简体中文", L"English",
        L"Sleep Timer", L"Cancel Sleep Timer", L"Shut down in %d min",
        L"Custom minutes...", L"Custom Sleep Timer",
        L"Shut down in how many minutes (1-600)?",
        L"Please enter a whole number between 1 and 600",
        L"Shutting down... (cancel within 60s)",
        L"Font Size (Current: %s)", L"Small", L"Medium", L"Large",
        L"About LiteTune",
        L"LiteTune  version 2.0.1\r\n\r\n"
            L"A lightweight podcast player: subscribe to RSS feeds,\r\n"
            L"auto-cache episodes and listen offline.\r\n\r\n"
            L"Written in pure C with Win32 API. One portable executable,\r\n"
            L"no third-party DLLs required.",
        L"Night mode on", L"Night mode off", L"Font size changed",
        L"Sleep timer set (cancel from the menu)", L"Sleep timer canceled",
        L"Shutdown request denied by the system",
        L"Cache folder changed", L"Cache folder restored to default",
        L"The current cache folder contains %d cache file(s). Move them to the new folder?",
        L"The current cache folder contains %d cache file(s). Move them to the default folder?",
        L"Move Cache", L"Select Cache Folder",
        L"The current cache folder contains %d cache file(s), and %d download(s) are in progress.\r\n"
            L"Finished downloads will land in the new folder automatically. Move existing cache files?",
        L"The target folder contains files with the same names as the current cache, "
            L"so the cache files were not moved to avoid overwriting.\r\n\r\n"
            L"The folder has been switched; new downloads will go to the new folder. "
            L"The old cache remains in the old folder and can be moved manually.",
        L"Previous", L"Play", L"Pause", L"Next", L"Random next",
        L"Previous", L"Play / Pause", L"Next", L"Stop", L"Mute",
        L"Add podcast", L"Settings", L"Choose playback speed",
        L"Sequential", L"Shuffle", L"Repeat one", L"Play once",
        L"Phone Speaker/Remote",
        L"Failed to start phone service (port in use?)",
        L"Phone service on", L"Phone service off",
        L"The service is running on this PC, but the firewall was not opened, "
            L"so the phone cannot connect.\r\n\r\n"
            L"Click \"Yes\" on the permission prompt. If you missed it, run as "
            L"administrator:\r\n"
            L"netsh advfirewall firewall add rule name=\"LiteTune Phone\" "
            L"dir=in action=allow program=\"full-path-to-this-exe\" "
            L"enable=yes profile=any\r\n\r\n"
            L"Also: on the phone use the address labelled WiFi/Ethernet. "
            L"Copying the program to another PC means that PC will ask for "
            L"firewall permission again.",
        L"Speed %s",
        L"Show cached only",
        L"Batch caching %d/%d...", L"Batch cache done (%d/%d ok)",
        L"Select episodes first (Ctrl+click)", L"Batch cache in progress",
        L"Subtitle window on/off",
        L"Batch cache done (%d/%d ok, rest over limit skipped)",
        L"Batch cache cancelled", L"Stopping batch cache…",
        L"Loading feeds %d/%d ...",
        L"Failed to load feed",
        L"Cannot fetch or parse. Click \u00d7 to remove, Refresh to retry",
        L"Refresh failed, showing cached data",
        L"Import...", L"Export", L"OPML feed list (opml)", L"Configuration (feeds.ini)",
        L"Import", L"Export OPML", L"Export Configuration",
        L"Exported", L"Cannot write the file",
        L"Radio list (m3u)", L"Export radio list", L"Imported %d radio station(s) from m3u",
        L"No new radio stations in the m3u file (maybe already added)", L"No radio stations to export",
        L"Importing a configuration replaces ALL feeds and settings. "
            L"It takes effect after restarting LiteTune.\r\nContinue?",
        L"Configuration imported. It takes effect the next time you start "
            L"LiteTune.\r\nThe program will now exit.",
        L"Failed to write the configuration (exe in use or read-only?)",
        L"Imported %d new feed(s) from OPML",
        L"No new feeds found in the OPML (all may already exist)",
        L"Unrecognized file format", L"Cannot read the file",
        L"Config Storage",
        L"First run: choose where to store the configuration (changeable later in Settings):\r\n\r\n"
            L"Embedded in program: written into the exe's tail; truly single-file "
            L"portable — copying the exe carries the config too.\r\n\r\n"
            L"External feeds.ini: saved as feeds.ini next to the exe; convenient "
            L"for upgrades, backups, and manual editing.",
        L"Switching to embedded will delete the feeds.ini in the same folder.\r\n"
            L"Continue?",
        L"Config Storage", L"Embedded in program", L"External feeds.ini",
        L"Configuration is now embedded",
        L"Configuration is now external (feeds.ini)",
        L"Failed to change config storage (exe in use or read-only?)",
        L"Refresh podcast", L"Delete podcast", L"Delete cached files",
        L"Clean downloaded episodes...", L"Open cache folder", L"Download", L"Delete cache",
        L"Added to refresh queue",
        L"Copy episode URL", L"Copy feed URL",
        L"Add subscription...",
        L"Copied to clipboard", L"Copy failed",
        L"Auto-Refresh", L"%d min", L"Auto-refresh: %s",
        L"New episode sound", L"Notification sound on",
        L"Notification sound off",
        L"Found %d new episode(s)",
        L"Filter episodes by title", L"Show favorites only",
        L"Add to favorites", L"Remove from favorites",
        L"Added to favorites", L"Removed from favorites",
        L"Refresh interval", L"Use global setting",
        L"LiteTune - %d new episode(s)",
        L"Minimize", L"Minimize to tray", L"Maximize", L"Restore", L"Close",
        L"Phone play/remote", L"Show in folder",
        L"Favorite %d selected", L"Unfavorite %d selected", L"Download %d selected",
        L"Delete cache of %d selected", L"Deleted cache of %d episode(s)",
        L"Favorited %d episode(s)", L"Unfavorited %d episode(s)",
        L"Exit", L"Refresh all feeds now",
        L"Import Subtitle...", L"Import Subtitle",
        L"Enter a subtitle URL or a local VTT/SRT file (leave empty to clear):",
        L"Subtitle saved",
        L"Enter a URL starting with http:// or https://, or pick an existing subtitle file",
        L"Drop the subtitle onto an episode row",
        L"Notes", L"Subs", L"Subs on", L"Subs off",
        L"Release to attach the subtitle to \"%s\"",
        L"Release to attach the subtitle to the selected episode",
        L"Release to import",
        L"Chapters",
        L"Clean cache & traces...", L"Removed %d unused cache file(s)",
        L"(No chapters for this episode)", L"(No subtitles for this episode)",
        L"Clean cache & traces", L"Invalid podcasts (unsubscribed)", L"Cache of current podcasts", L"All cache files",
        L"Podcast audio", L"Subtitles", L"Chapters", L"Covers", L"Feed info", L"Radio recordings",
        L"Will remove %d file(s), %d.%d MB", L"Nothing to clean",
        L"Delete firewall rule", L"Factory reset & exit",
        L"Delete the LiteTune Phone inbound firewall rule?\r\nThe phone remote won't connect afterwards; it can be re-added when needed.",
        L"Firewall rule removed",
        L"Firewall rule not removed (not found or cancelled)",
        L"Factory reset will permanently delete:\r\n\r\n· All cache files and subfolders\r\n· Configuration (feeds.ini and embedded config)\r\n· The LiteTune Phone firewall rule\r\n\r\nThis cannot be undone. The app will exit afterwards, so you can delete LiteTune.exe for a trace-free uninstall.\r\n\r\nContinue?",
        L"Radio", L"Radio", L"Listening: %s", L"Podcasts", L"Now playing: ",
        L"Add station", L"Play", L"Rename station", L"Delete station",
        L"Delete %d stations", L"Delete %d podcasts",
        L"Add Station", L"Rename Station",
        L"Name (blank = auto)", L"Stream URL (http/https)", L"Station name",
        L"URL must start with http:// or https://", L"This station URL already exists",
        L"Too many stations", L"No radio stations yet. Right-click the empty area to add a radio station",
        L"Track", L"Time",
        L"Now Playing", L"Bitrate", L"Format", L"Genre",
        L"Sample rate", L"Channels", L"Refresh %d podcasts",
        L"Delete cache files of %d podcasts",
        L"Playback & Reconnect...", L"%d s", L"%d tries", L"Unlimited",
        L"Playback settings updated",
        L"Buffer capacity", L"Prebuffer", L"Reconnect delay", L"Reconnect retries",
        L"%d%% (%d.%d s)", L"%d.%d s",
        L"Prebuffer applies at start and after stalls; playback can fill up to capacity",
        L"ListenBrainz...", L"User Token", L"Connect", L"Log out",
        L"Not connected", L"Connected: %s", L"Validation failed", L"Validating...",
        L"Scrobble radio tracks", L"Scrobble podcast episodes", L"Send Now Playing",
        L"Create a token in your listenbrainz.org account settings; stored only in local config",
        L"ListenBrainz upload failed: HTTP %d",
        L"Upload to ListenBrainz",
        L"Allow %d to upload to ListenBrainz",
        L"Stop %d uploading to ListenBrainz",
        L"Allowed: %d radio / %d podcast",
        L"Clear upload list",
        L"Upload list cleared",
        L"Add Radio", L"Enter a radio name to search (or paste a stream URL):",
        L"Country/Tags",
        L"Record this station", L"Stop recording", L"Recording saved",
        L"Recording failed: start playing a station first",
        L"Recording: %s", L"Recording saved: %s",
        L"Recorded (%d)", L"No recordings yet. Play a station and choose \"Record this station\"; recordings appear here.",
        L"Double-click any row to play. Files are kept in the radio_rec folder of the cache directory.",
        L"All", L"Category name", L"New category", L"Rename category",
        L"Delete category", L"Clear category",
        L"Delete category \"%s\"? Its podcasts go back to \"All\".", L"Up to 8 categories",
        L"No podcasts yet - drag one in",
        L"Move to category", L"Remove from category (back to All)",
        L"%d podcasts moved to \"%s\"", L"Removed from category",
        L"Category cleared; podcasts are still under \"All\"",
        L"Put the imported feeds into \"%s\"?",
        L"Export grouped by category?",
        L"Uncategorized",
        L"Copy stream URL",
        L"No subscriptions yet. Right-click the empty area to add a podcast",
        L"Clear recordings...",
        L"Delete this recording?\r\n\r\n%s",
        L"Deleted %d recording(s)",
        L"Copy cached file path",
        L"No radio stations in this category yet - drag one in",
        L"%d radio stations moved to \"%s\"",
        L"Category cleared; stations are still under \"All\"",
        L"Delete category \"%s\"? Its stations go back to \"All\".",
    };
    return (g_lang ? en : zh)[id];
}

/* exe 同目录 */
static void ExeDir(wchar_t *out, int outMax)
{
    wchar_t *p;
    GetModuleFileNameW(NULL, out, outMax);
    p = wcsrchr(out, L'\\');
    if (p) *(p + 1) = L'\0';
}

/* ================= 小工具 ================= */
static void ApplyLayout(HWND hwnd, int live);   /* 前置声明，字号切换后要重排 */
static void FitListViewHeader(HWND lv);         /* 前置声明，表头宽度对齐 ListView */
static void PositionLocateButton(void);         /* 前置声明，定位按钮跟随剧集列表 */
static void UpdateMarquee(void);                /* 前置声明，字号切换后要重测文本宽 */
static void UpdatePodTipFromPoint(POINT pt);    /* 前置声明，播客列表悬停提示 */
static char* WToU8(const wchar_t *w);           /* 前置声明，SaveConfig 保存缓存目录 */
static long long PlayerGet100ns(int wantDur);   /* 前置声明，SaveConfig 保存续播位置 */
static void UpdateThumbbarPlayPause(void);      /* 前置声明，播放/暂停状态切换时更新任务栏缩略图按钮 */
static void ApplySpeed(void);                   /* 前置声明，播放开始时恢复倍速 */
static void ShowSpeedMenu(void);                /* 前置声明，倍速按钮弹出档位列表 */
static void UpdateTipText(HWND btn, const wchar_t *text);   /* 前置声明，倍速提示要带当前倍率 */
static const wchar_t *SpeedTipText(void);                   /* 前置声明，同上 */

/* ---- 主题配色（夜间模式） ---- */
static COLORREF ThWinBg(void)   { return g_darkMode ? RGB(32,32,36)   : GetSysColor(COLOR_BTNFACE); }
static COLORREF ThPanel(void)   { return g_darkMode ? RGB(40,40,46)   : RGB(255,255,255); }
static COLORREF ThSel(void)     { return g_darkMode ? RGB(56,74,100)  : RGB(204,232,255); }
static COLORREF ThText(void)    { return g_darkMode ? RGB(230,230,230): RGB(20,20,20); }
static COLORREF ThDim(void)     { return g_darkMode ? RGB(160,160,168): RGB(120,120,120); }
static COLORREF ThGreen(void)   { return g_darkMode ? RGB(90,210,130) : RGB(0,130,60); }
static COLORREF ThGreenBg(void) { return g_darkMode ? RGB(28,56,38)   : RGB(222,244,228); }
static COLORREF ThYellow(void)  { return g_darkMode ? RGB(226,186,70) : RGB(190,155,0); }
static COLORREF ThBlue(void)    { return g_darkMode ? RGB(96,175,255)  : RGB(0,95,190);  }  /* 批量下载队列 */
static COLORREF ThTrack(void)   { return g_darkMode ? RGB(58,58,64)   : RGB(229,229,232); }  /* 滑块滑槽 */
static COLORREF ThAccent(void)  { return RGB(0,120,215);  }                                 /* 进度/滑块把手主色 */

/* ---- 按钮主题（DrawDarkBtn / 过滤框边框 / 删除模式） ---- */
static COLORREF ThBtnBg(void)       { return g_darkMode ? RGB(50,50,58) : RGB(240,240,242); }
static COLORREF ThBtnPressed(void)  { return g_darkMode ? RGB(24,24,28) : RGB(205,205,210); }
static COLORREF ThBtnBorder(void)   { return g_darkMode ? RGB(86,86,96) : RGB(160,160,166); }
static COLORREF ThHover(void)       { return g_darkMode ? RGB(46,46,52) : RGB(232,240,250); }  /* 按钮悬停底 */

/* ---- 表头主题（DrawHeaderItem / HeaderProc WM_PAINT 补白） ---- */
static COLORREF ThHeaderBg(void)     { return g_darkMode ? RGB(46,46,52) : RGB(240,240,242); }
static COLORREF ThHeaderSep(void)    { return g_darkMode ? RGB(28,28,32) : RGB(200,200,205); }
static COLORREF ThHeaderText(void)   { return g_darkMode ? RGB(210,210,214) : RGB(30,30,30); }

/* ---- 自绘滚动条（从 L1385-1386 移来） ---- */
static COLORREF ThSbThumb(void)      { return g_darkMode ? RGB(104,104,112) : RGB(202,202,208); }
static COLORREF ThSbArrow(void)      { return g_darkMode ? RGB(175,175,183) : RGB(120,120,128); }

/* ---- 播客列表 ---- */
static COLORREF ThPodCoverBg(void)   { return g_darkMode ? RGB(24,24,28) : RGB(245,245,245); }
static COLORREF ThCacheRowBg(void)   { return g_darkMode ? RGB(48,54,64) : RGB(236,241,248); }
static COLORREF ThCacheRowFg(void)   { return g_darkMode ? RGB(120,170,230) : RGB(70,120,200); }
static COLORREF ThWarn(void)         { return g_darkMode ? RGB(255,200,60) : RGB(200,140,0); }
static COLORREF ThLastListen(void)   { return g_darkMode ? RGB(235,165,80) : RGB(184,106,0); } /* "上次听到"橙色标记 */
static COLORREF ThSelText(void)      { return g_darkMode ? RGB(236,242,250) : RGB(0,30,80); }   /* 选中行上的正常前景色 */

/* ---- 托盘浮窗 ---- */
static COLORREF ThFlyBg(void)        { return g_darkMode ? RGB(40,40,46) : RGB(245,245,247); }
static COLORREF ThFlyHover(void)     { return g_darkMode ? RGB(64,64,74) : RGB(228,235,245); }
static COLORREF ThFlyIcon(void)      { return g_darkMode ? RGB(255,255,255) : RGB(52,52,58); }

/* ---- 标题栏（自绘 WM_NCPAINT） ---- */
static COLORREF ThCapBar(void)       { return g_darkMode ? RGB(30,30,34) : RGB(246,246,246); }
static COLORREF ThCapLine(void)      { return g_darkMode ? RGB(64,64,70) : RGB(178,178,182); }
static COLORREF ThCapTextIdle(void)  { return g_darkMode ? RGB(140,140,146) : RGB(118,118,122); }
static COLORREF ThCapCloseHot(void)  { return g_darkMode ? RGB(196,43,28) : RGB(196,43,28); } /* 关闭按钮悬停红：固定危险语义 */
static COLORREF ThCapBtnIdle(void)   { return g_darkMode ? RGB(58,58,64) : RGB(226,226,230); }

/* ---- FillRectColor 小型画刷缓存（8 槽 ring buffer） ----
 * 高频绘制路径（列表行、滚动条、滑条）调用 FillRectColor 时避免反复 Create/Delete GDI 对象。
 * 主题切换时 FillRectBrushesReset() 清空重建。 */
#define FRC_CACHE_N 8
static HBRUSH  g_frcBr[FRC_CACHE_N] = {0};
static COLORREF g_frcCol[FRC_CACHE_N];
static int     g_frcNext = 0;

static void FillRectBrushesReset(void)
{
    int i;
    for (i = 0; i < FRC_CACHE_N; i++) {
        if (g_frcBr[i]) { DeleteObject(g_frcBr[i]); g_frcBr[i] = NULL; }
    }
    g_frcNext = 0;
}

static HBRUSH FillRectGetBrush(COLORREF col)
{
    int i;
    for (i = 0; i < FRC_CACHE_N; i++)
        if (g_frcBr[i] && g_frcCol[i] == col) return g_frcBr[i];
    /* 未命中：用 ring buffer 最旧槽替换 */
    if (g_frcBr[g_frcNext]) DeleteObject(g_frcBr[g_frcNext]);
    g_frcBr[g_frcNext] = CreateSolidBrush(col);
    g_frcCol[g_frcNext] = col;
    i = g_frcNext;
    g_frcNext = (g_frcNext + 1) % FRC_CACHE_N;
    return g_frcBr[i];
}

/* 用纯色填满矩形（画刷走内部缓存，避免频繁 Create/Delete） */
static void FillRectColor(HDC dc, const RECT *rc, COLORREF col)
{
    FillRect(dc, rc, FillRectGetBrush(col));
}

/* 把一个 Unicode 字符串复制到系统剪贴板。成功返回 1，失败返回 0。 */
static int CopyToClipboardW(const wchar_t *text)
{
    size_t n; HGLOBAL hMem; wchar_t *dst;
    if (!text || !*text) return 0;
    n = (wcslen(text) + 1) * sizeof(wchar_t);
    hMem = GlobalAlloc(GMEM_MOVEABLE, n);
    if (!hMem) return 0;
    dst = (wchar_t*)GlobalLock(hMem);
    if (!dst) { GlobalFree(hMem); return 0; }
    memcpy(dst, text, n);
    GlobalUnlock(hMem);
    if (!OpenClipboard(NULL)) { GlobalFree(hMem); return 0; }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
        CloseClipboard(); GlobalFree(hMem); return 0;
    }
    CloseClipboard();
    return 1;
}

/* 在资源管理器中打开所在目录并选中该文件 */
static void RevealInExplorer(const wchar_t *path)
{
    PIDLIST_ABSOLUTE file = NULL, folder = NULL;
    PCUITEMID_CHILD child;
    if (!path || !*path) return;
    if (FAILED(SHParseDisplayName(path, NULL, &file, 0, NULL))) return;
    /* 必须把绝对 PIDL 拆成「父目录 + 末级子项」再传：
     * 直接把文件 PIDL 当目录传会被 Shell 当成“打开该文件”，
     * 结果用外部播放器播放而不是打开文件夹。 */
    child = ILFindLastID(file);
    folder = ILClone(file);
    if (folder) {
        ILRemoveLastID(folder);
        SHOpenFolderAndSelectItems(folder, 1, (PCUITEMID_CHILD_ARRAY)&child, 0);
        ILFree(folder);
    }
    ILFree(file);
}

/* ---- 自绘弹窗（MessageBox / InputBox 共用，亮暗同款） ---- */
static HBRUSH g_dlgBgBrush = NULL;      /* 弹窗背景刷，随主题重建 */
static HBRUSH g_dlgPanelBrush = NULL;   /* 弹窗输入框底刷 */

static HBRUSH DlgBgBrush(void)
{
    if (!g_dlgBgBrush) g_dlgBgBrush = CreateSolidBrush(ThWinBg());
    return g_dlgBgBrush;
}
static HBRUSH DlgPanelBrush(void)
{
    if (!g_dlgPanelBrush) g_dlgPanelBrush = CreateSolidBrush(ThPanel());
    return g_dlgPanelBrush;
}
/* 主题切换后让缓存刷失效（下次取时按新配色重建） */
static void DlgBrushesReset(void)
{
    if (g_dlgBgBrush) { DeleteObject(g_dlgBgBrush); g_dlgBgBrush = NULL; }
    if (g_dlgPanelBrush) { DeleteObject(g_dlgPanelBrush); g_dlgPanelBrush = NULL; }
}

/* 弹窗客户区整体填暗色背景 */
static void FillDlgBg(HWND h, HDC dc)
{
    RECT rc;
    GetClientRect(h, &rc);
    FillRect(dc, &rc, DlgBgBrush());
}

/* 自绘下压按钮：底色、边框（默认键描主色）、焦点框、文字；亮暗同款 */
static void DrawDarkBtn(const DRAWITEMSTRUCT *di)
{
    wchar_t txt[128];
    HFONT f, of;
    RECT rc = di->rcItem, fr;
    COLORREF bg = (di->itemState & ODS_SELECTED) ? ThBtnPressed() : ThBtnBg();
    COLORREF bd = (di->itemState & ODS_DEFAULT) ? ThAccent() : ThBtnBorder();
    HBRUSH b = CreateSolidBrush(bg);
    HBRUSH bo = CreateSolidBrush(bd);
    FillRect(di->hDC, &rc, b);
    FrameRect(di->hDC, &rc, bo);
    DeleteObject(b);
    DeleteObject(bo);
    if (di->itemState & ODS_FOCUS) {
        fr = rc;
        InflateRect(&fr, -3, -3);
        DrawFocusRect(di->hDC, &fr);
    }
    txt[0] = 0;
    GetWindowTextW(di->hwndItem, txt, 128);
    f = (HFONT)SendMessageW(di->hwndItem, WM_GETFONT, 0, 0);
    if (!f) f = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    of = (HFONT)SelectObject(di->hDC, f);
    SetBkMode(di->hDC, TRANSPARENT);
    SetTextColor(di->hDC, ThText());
    DrawTextW(di->hDC, txt, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(di->hDC, of);
}

/* 自绘弹窗通用消息：背景/文字/编辑框/自绘按钮（配色随主题）。
 * 已处理返回 1（结果写入 *res），否则返回 0 交回调用方 */
static int DarkDlgMsg(HWND h, UINT msg, WPARAM wp, LPARAM lp, LRESULT *res)
{
    switch (msg) {
    case WM_ERASEBKGND:
        FillDlgBg(h, (HDC)wp);
        *res = 1;
        return 1;
    case WM_CTLCOLORSTATIC:
        SetBkColor((HDC)wp, ThWinBg());
        SetTextColor((HDC)wp, ThText());
        *res = (LRESULT)DlgBgBrush();
        return 1;
    case WM_CTLCOLOREDIT:
        SetBkColor((HDC)wp, ThPanel());
        SetTextColor((HDC)wp, ThText());
        *res = (LRESULT)DlgPanelBrush();
        return 1;
    case WM_CTLCOLORLISTBOX:
        SetBkColor((HDC)wp, ThPanel());
        SetTextColor((HDC)wp, ThText());
        *res = (LRESULT)DlgPanelBrush();
        return 1;
    case WM_DRAWITEM:
        if (((DRAWITEMSTRUCT*)lp)->CtlType == ODT_BUTTON) {
            DrawDarkBtn((DRAWITEMSTRUCT*)lp);
            *res = TRUE;
            return 1;
        }
        return 0;
    }
    return 0;
}

/* 注册自绘弹窗窗口类（已注册则跳过） */
static void RegDlgClass(const wchar_t *name, WNDPROC proc)
{
    WNDCLASSW wc;
    if (GetClassInfoW(GetModuleHandleW(NULL), name, &wc)) return;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = name;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassW(&wc);
}

/* 注册一次性自绘窗口类（bg=NULL 表示 WM_PAINT 里自绘背景） */
static void RegChildClass(const wchar_t *name, WNDPROC proc, HBRUSH bg)
{
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = name;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = bg;
    RegisterClassExW(&wc);
}

/* 弹窗居中到主窗口；主窗口还不存在（首启弹窗）时居中到屏幕工作区 */
static void CenterDlg(HWND dlg)
{
    RECT rb = { 0, 0, 0, 0 }, rc;
    if (g_hwnd) GetWindowRect(g_hwnd, &rb);
    else SystemParametersInfoW(SPI_GETWORKAREA, 0, &rb, 0);
    GetWindowRect(dlg, &rc);
    SetWindowPos(dlg, NULL,
        rb.left + ((rb.right - rb.left) - (rc.right - rc.left)) / 2,
        rb.top  + ((rb.bottom - rb.top)  - (rc.bottom - rc.top)) / 2,
        0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

/* 统一模态弹窗循环：dlg 被销毁后返回。focus 非空则在显示后设置焦点。
 * ibKeys=1 时在消息层拦截回车/ESC——IsDialogMessageW 对 BS_OWNERDRAW
 * 的默认按钮识别不可靠，输入框自己处理（列表上回车=选中项） */
static void RunModalDlg(HWND dlg, HWND focus, int ibKeys)
{
    MSG m;
    if (g_hwnd) EnableWindow(g_hwnd, FALSE);
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);
    if (focus) SetFocus(focus);
    while (IsWindow(dlg) && GetMessageW(&m, NULL, 0, 0) > 0) {
        if (ibKeys && m.message == WM_KEYDOWN &&
            (m.wParam == VK_RETURN || m.wParam == VK_ESCAPE)) {
            HWND f = GetFocus();
            if (f == dlg || IsChild(dlg, f)) {
                if (m.wParam == VK_ESCAPE) {
                    SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(ID_IB_CANCEL, BN_CLICKED), 0);
                } else if (f == GetDlgItem(dlg, ID_IB_LIST)) {
                    /* 焦点在结果列表上：回车 = LVN_ITEMACTIVATE */
                    NMHDR nm;
                    nm.code = LVN_ITEMACTIVATE;
                    nm.idFrom = ID_IB_LIST;
                    nm.hwndFrom = f;
                    SendMessageW(dlg, WM_NOTIFY, 0, (LPARAM)&nm);
                } else {
                    SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(ID_IB_OK, BN_CLICKED), 0);
                }
                continue;
            }
        }
        if (!IsDialogMessageW(dlg, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    if (g_hwnd) {
        EnableWindow(g_hwnd, TRUE);
        SetForegroundWindow(g_hwnd);
    }
}

/* MessageBox 暗色：WH_CBT 挂钩在激活时用 SetWindowSubclass 挂上暗色处理，
 * 只处理背景/文字颜色与按钮自绘，图标和布局仍由系统完成。
 * 注意：绝不能用 SetWindowLongPtr(GWLP_USERDATA) 手工链——系统消息框的
 * 对话框窗口自己占用 GWLP_USERDATA 存内部状态，踩掉后 USER32 内部
 * 固定偏移访问违例（点按钮即崩）。SetWindowSubclass 有独立存储，安全 */
static LRESULT CALLBACK MsgBoxSubProc(HWND h, UINT msg, WPARAM wp, LPARAM lp,
                                      UINT_PTR id, DWORD_PTR ref);
static void ApplyDarkTitlebar(HWND hwnd, int dark);

static BOOL CALLBACK MsgBoxBtnEnum(HWND btn, LPARAM lp)
{
    wchar_t cls[16];
    (void)lp;
    if (GetClassNameW(btn, cls, 16) && _wcsicmp(cls, L"Button") == 0) {
        /* 系统消息框的按钮文字跟随系统语言（中文系统上是“确定/是/否”），
         * 界面切到 English 时必须按控件 ID 换成当前语言的文案 */
        int id = GetDlgCtrlID(btn);
        const wchar_t *label = (id == IDOK)     ? tr(TR_OK)
                             : (id == IDCANCEL) ? tr(TR_CANCEL)
                             : (id == IDYES)    ? tr(TR_YES)
                             : (id == IDNO)     ? tr(TR_NO)
                             : NULL;
        if (label) SetWindowTextW(btn, label);
        /* 去掉按钮类型低 4 位改自绘；默认键身份由对话框模板的 defID 保留，
         * 绘制时用 ODS_DEFAULT 补主色描边 */
        SetWindowLongPtrW(btn, GWL_STYLE,
            (GetWindowLongPtrW(btn, GWL_STYLE) & ~0xF) | BS_OWNERDRAW);
        InvalidateRect(btn, NULL, TRUE);
    }
    return TRUE;
}

/* 字号级别大于默认时，系统消息框（「关于 LiteTune」等）也换成本程序的字体：
 * 只改字号，不动窗口尺寸（放大窗口会把弹窗撑得过大） */
static BOOL CALLBACK MsgBoxFontEnum(HWND c, LPARAM lp)
{
    (void)lp;
    if (g_font) SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    return TRUE;
}

static void MsgBoxFollowFont(HWND h)
{
    if (g_fontLevel > 0 && g_font) EnumChildWindows(h, MsgBoxFontEnum, 0);
}

/* 系统弹窗按自己的字体算好尺寸后，我们把字体换成程序字体（更大），
 * 文字控件高度不变 → 长句被裁掉（用户反馈过“删除分类”提示显示不全）。
 * 这里按控件实际字体重量一遍：高度不够就撑高文字控件、把下方按钮整体
 * 下移、窗口同量长高（并上移半个增量保持视觉居中）。 */
typedef struct { HWND hdlg; HWND text; RECT rc; int delta; } MsgBoxReflowCtx;

static BOOL CALLBACK MsgBoxFindTextEnum(HWND c, LPARAM lp)
{
    MsgBoxReflowCtx *f = (MsgBoxReflowCtx*)lp;
    wchar_t cls[16], t[8];
    LONG_PTR st;
    if (!GetClassNameW(c, cls, 16) || _wcsicmp(cls, L"Static") != 0) return TRUE;
    st = GetWindowLongPtrW(c, GWL_STYLE);
    if ((st & SS_TYPEMASK) == SS_ICON) return TRUE;      /* 图标不算文字 */
    if (GetWindowTextW(c, t, 8) <= 0) return TRUE;
    f->text = c;
    GetWindowRect(c, &f->rc);
    MapWindowPoints(NULL, f->hdlg, (POINT*)&f->rc, 2);
    return FALSE;                                        /* 找到就停 */
}

static BOOL CALLBACK MsgBoxShiftEnum(HWND c, LPARAM lp)
{
    MsgBoxReflowCtx *f = (MsgBoxReflowCtx*)lp;
    RECT rc;
    if (c == f->text) return TRUE;
    GetWindowRect(c, &rc);
    MapWindowPoints(NULL, f->hdlg, (POINT*)&rc, 2);
    if (rc.top >= f->rc.bottom)                          /* 文字下方的按钮/附加控件 */
        SetWindowPos(c, NULL, 0, f->delta, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    return TRUE;
}

static void MsgBoxReflow(HWND h)
{
    MsgBoxReflowCtx f;
    wchar_t text[512];
    RECT r, wrc, crc;
    HDC dc;
    HGDIOBJ of;
    int need, cur, origW, w;
    f.hdlg = h; f.text = NULL; f.delta = 0;
    EnumChildWindows(h, MsgBoxFindTextEnum, (LPARAM)&f);
    if (!f.text) return;
    if (GetWindowTextW(f.text, text, 512) <= 0) return;
    origW = w = f.rc.right - f.rc.left;
    cur = f.rc.bottom - f.rc.top;
    /* 文字控件可能比弹窗还宽（换字体前算的宽度）：先收回窗口内再排版 */
    GetClientRect(h, &crc);
    if (crc.right - 12 - f.rc.left < w) {
        w = crc.right - 12 - f.rc.left;
        if (w < 60) w = 60;
    }
    dc = GetDC(f.text);
    if (!dc) return;
    of = SelectObject(dc, (HGDIOBJ)SendMessageW(f.text, WM_GETFONT, 0, 0));
    r.left = 0; r.top = 0; r.right = w; r.bottom = 0;
    DrawTextW(dc, text, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    need = r.bottom;
    SelectObject(dc, of);
    ReleaseDC(f.text, dc);
    if (need <= cur && w == origW) return;               /* 装得下就不动 */
    if (need < cur) need = cur;
    f.delta = need - cur;
    SetWindowPos(f.text, NULL, 0, 0, w, need,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    EnumChildWindows(h, MsgBoxShiftEnum, (LPARAM)&f);
    if (f.delta > 0) {
        GetWindowRect(h, &wrc);
        SetWindowPos(h, NULL, wrc.left, wrc.top - f.delta / 2,
                     wrc.right - wrc.left, wrc.bottom - wrc.top + f.delta,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

static LRESULT CALLBACK MsgBoxSubProc(HWND h, UINT msg, WPARAM wp, LPARAM lp,
                                      UINT_PTR id, DWORD_PTR ref)
{
    LRESULT r;
    (void)id; (void)ref;
    switch (msg) {
    case WM_PAINT: {
        /* 实测激活前系统已按亮色画过、且激活后仍有局部重绘路径绕过
         * WM_ERASEBKGND（底部按钮区白条）：每次绘制都把客户区填满暗色 */
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        FillDlgBg(h, dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_PRINTCLIENT:
        FillDlgBg(h, (HDC)wp);
        return 0;
    case WM_CTLCOLORBTN:
        return (LRESULT)DlgBgBrush();
    }
    if (DarkDlgMsg(h, msg, wp, lp, &r)) return r;
    return DefSubclassProc(h, msg, wp, lp);
}

static LRESULT CALLBACK MsgBoxHookProc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HCBT_ACTIVATE) {
        HWND h = (HWND)wp;
        wchar_t cls[16];
        /* 只认系统对话框类：弹窗关闭、主窗口重新激活时本钩子还在装着，
         * 若不拦会把弹窗专用的暗色过程挂到主窗口上——主窗口自己的
         * WM_DRAWITEM 被截走，按钮图标全部消失 */
        if (!GetClassNameW(h, cls, 16) || _wcsicmp(cls, L"#32770") != 0)
            return CallNextHookEx(NULL, code, wp, lp);
        SetWindowSubclass(h, MsgBoxSubProc, 1, 0);   /* 同 id 重装即更新 */
        EnumChildWindows(h, MsgBoxBtnEnum, 0);
        MsgBoxFollowFont(h);   /* 「关于」等系统消息框也跟随字号级别 */
        MsgBoxReflow(h);       /* 换字体后重排一次，避免长句被裁掉 */
        ApplyDarkTitlebar(h, g_darkMode);   /* 弹窗标题栏跟随暗色（Win10 1809+） */
        /* ApplyDarkMenus 已废弃：弹窗菜单很少，且有 ApplyMenuTheme 在 TrackPopupMenu 时处理 */
        /* 子类化前弹窗可能已按系统配色画过一遍（底部按钮区尤甚），
         * 强制整窗按暗色重画 */
        InvalidateRect(h, NULL, TRUE);
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

/* 统一的消息框入口（全项目都用它）；亮/暗主题同一套自绘 */
static int MessageBoxTh(HWND owner, const wchar_t *text,
                        const wchar_t *title, UINT type)
{
    int r;
    HHOOK hook;
    /* 亮/暗都走同一套自绘，配色由主题函数切换，避免两套外观逻辑 */
    hook = SetWindowsHookExW(WH_CBT, MsgBoxHookProc, NULL, GetCurrentThreadId());
    r = MessageBoxW(owner, text, title, type);
    if (hook) UnhookWindowsHookEx(hook);
    return r;
}


/* 标题栏：定时关机时附倒计时，播放中附剧集标题，否则固定 LiteTune */
static void UpdateWindowTitle(void)
{
    wchar_t t[160];
    if (!g_hwnd) return;
    if (g_shutdownAt > 0) {
        int left = (int)(g_shutdownAt - (long long)time(NULL));
        if (left < 0) left = 0;
        swprintf(t, 160, tr(TR_SHUTDOWN_TITLE), left / 60, left % 60);
    } else if (g_recActive && g_playState != 0 && g_nowTitle[0]) {
        swprintf(t, 160, L"● REC - %s", g_nowTitle);
    } else if (g_recActive) {
        wcscpy_s(t, 160, L"● REC - LiteTune");
    } else if (g_playState != 0 && g_nowTitle[0]) {
        swprintf(t, 160, L"LiteTune - %s", g_nowTitle);
    } else {
        wcscpy_s(t, 160, L"LiteTune");
    }
    SetWindowTextW(g_hwnd, t);
}

/* Win10 1809+ 暗色标题栏：DWMWA_USE_IMMERSIVE_DARK_MODE（20H1+ 属性值为 20，
 * 1809~1903 为 19）。运行时加载 dwmapi，Win7 上静默失败，无副作用。
 * Win10 的 DWM 收到属性后不会马上重画非客户区（要切一次窗口焦点才刷新），
 * 因此设完属性后主动模拟一次激活/取消激活，逼 DWM 立即重绘标题栏。 */
typedef HRESULT (WINAPI *DwmSetAttrFn)(HWND, DWORD, LPCVOID, DWORD);
static void ApplyDarkTitlebar(HWND hwnd, int dark)
{
    HMODULE m;
    DwmSetAttrFn p;
    BOOL on = dark ? TRUE : FALSE;
    HRESULT hr;

    if (!hwnd) return;
    m = LoadLibraryW(L"dwmapi.dll");
    if (!m) return;
    *(void**)&p = (void*)GetProcAddress(m, "DwmSetWindowAttribute");
    if (p) {
        hr = p(hwnd, 20, &on, sizeof(on));
        if (FAILED(hr)) hr = p(hwnd, 19, &on, sizeof(on));
        if (SUCCEEDED(hr)) {
            SendMessageW(hwnd, WM_NCACTIVATE, FALSE, 0);
            SendMessageW(hwnd, WM_NCACTIVATE, TRUE, 0);
        }
    }
    FreeLibrary(m);
}

/* Tooltip 自绘子类：完全控制背景/文字色，绕过视觉样式下 TTM_SETTIPTEXTCOLOR 失效问题。
 * 对 g_hwndTip / g_hwndEpTip / g_ibTip 通用。 */
static LRESULT CALLBACK TipSubProc(HWND h, UINT msg, WPARAM wp, LPARAM lp,
    UINT_PTR id, DWORD_PTR ref)
{
    (void)id; (void)ref;
    if (msg == WM_ERASEBKGND) {
        RECT rc;
        GetClientRect(h, &rc);
        HBRUSH bg = CreateSolidBrush(ThPanel());
        FillRect((HDC)wp, &rc, bg);
        DeleteObject(bg);
        return 1;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HBRUSH bg = CreateSolidBrush(ThPanel());
        FillRect(hdc, &rc, bg);
        DeleteObject(bg);
        /* 取当前工具的文字 */
        wchar_t txt[2048] = {0};
        TOOLINFOW ti;
        ZeroMemory(&ti, sizeof(ti));
        ti.cbSize = sizeof(ti);
        ti.lpszText = txt;
        if (SendMessageW(h, TTM_GETCURRENTTOOL, 0, (LPARAM)&ti)) {
            SetTextColor(hdc, ThText());
            SetBkMode(hdc, TRANSPARENT);
            HFONT old = (HFONT)SelectObject(hdc, g_font ? g_font : GetStockObject(DEFAULT_GUI_FONT));
            RECT trc = rc;
            /* 只做左右留白：上下再内缩会把 g/q/p 这类下伸部的字裁掉
             * （系统已按字体算好窗口高度，垂直方向不需要再让位） */
            trc.left += 6; trc.right -= 6;
            DrawTextW(hdc, txt, -1, &trc, DT_LEFT | DT_WORDBREAK);
            SelectObject(hdc, old);
        }
        EndPaint(h, &ps);
        return 0;
    }
    return DefSubclassProc(h, msg, wp, lp);
}

/* 给 tooltip 挂上自绘子类（重复调用安全，同 id 重装即更新） */
static void ThemeTipSubclass(HWND tip)
{
    if (tip) SetWindowSubclass(tip, TipSubProc, 1, 0);
}

/* 把当前界面字体同步到全部 tooltip。g_font 重建（改字号）后必须调用：
 * tooltip 仍持已删除的旧句柄，系统按旧/默认字体算窗口宽度，而自绘用的是新字体，
 * 文字就会被裁掉——表现为必须重启程序才正常。 */
static void ApplyFontsToTooltips(void)
{
    HWND tips[] = { g_hwndTip, g_hwndEpTip, g_hwndSubTip, g_hwndCapTip, g_hwndChipTip };
    /* 单行按钮提示关折行（-1）；剧集 / 字幕多行限宽 */
    static const int maxw[] = { -1, 400, 520, -1, -1 };
    int k;
    for (k = 0; k < 5; k++) {
        if (!tips[k]) continue;
        if (g_font) SendMessageW(tips[k], WM_SETFONT, (WPARAM)g_font, TRUE);
        SendMessageW(tips[k], TTM_SETMAXTIPWIDTH, 0, maxw[k]);
    }
}

/* 收起字幕列表的悬停提示（列表滚动/切换条目时调用，避免停在旧文本上） */
static void HideSubTip(void)
{
    TOOLINFOW ti;
    if (!g_hwndSubTip) return;
    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(ti);
    ti.hwnd = g_listSub;
    ti.uId = (UINT_PTR)g_listSub;
    SendMessageW(g_hwndSubTip, TTM_TRACKACTIVATE, FALSE, (LPARAM)&ti);
    ShowWindow(g_hwndSubTip, SW_HIDE);
}

/* 给剧集表头的 3 列设置/取消自绘格式（选中播客会重建列，必须重新应用） */
static void SubclassHeader(void);
/* ownerDraw=1 强制自绘（主列表两主题统一）；0 按主题（暗色自绘、亮色系统） */
static void HeaderSetOwnerDraw(HWND hdr, int cols, int ownerDraw)
{
    int ci;
    for (ci = 0; ci < cols; ci++) {
        HDITEMW hi;
        ZeroMemory(&hi, sizeof(hi));
        hi.mask = HDI_FORMAT;
        if (SendMessageW(hdr, HDM_GETITEMW, ci, (LPARAM)&hi)) {
            if (ownerDraw) hi.fmt |= HDF_OWNERDRAW;
            else           hi.fmt &= ~HDF_OWNERDRAW;
            SendMessageW(hdr, HDM_SETITEMW, ci, (LPARAM)&hi);
        }
    }
}

/* 暗色表头：补绘最后一列右侧的空白区（默认是白色）与底部 1px 分隔线 */
static void PaintHeaderGap(HWND hdr)
{
    HDC hdc = GetDC(hdr);
    RECT rc, last;
    int cols = (int)SendMessageW(hdr, HDM_GETITEMCOUNT, 0, 0);
    GetClientRect(hdr, &rc);
    if (hdc && cols > 0 &&
        SendMessageW(hdr, HDM_GETITEMRECT, cols - 1, (LPARAM)&last) &&
        last.right < rc.right) {
        RECT gap = { last.right, rc.top, rc.right, rc.bottom };
        HBRUSH b = CreateSolidBrush(ThHeaderBg());
        HPEN pn = CreatePen(PS_SOLID, 1, ThHeaderSep());
        HGDIOBJ ob1 = SelectObject(hdc, b);
        HGDIOBJ ob2 = SelectObject(hdc, pn);
        FillRect(hdc, &gap, b);
        MoveToEx(hdc, rc.left, rc.bottom - 1, NULL);
        LineTo(hdc, rc.right, rc.bottom - 1);
        SelectObject(hdc, ob1);
        SelectObject(hdc, ob2);
        DeleteObject(b);
        DeleteObject(pn);
    }
    if (hdc) ReleaseDC(hdr, hdc);
}

/* 排序状态变化后刷新表头（列未重建时用）；表头自绘，重画即可读到最新方向 */
static void RefreshHeaderSort(void)
{
    HWND hv = g_listEp ? (HWND)SendMessageW(g_listEp, LVM_GETHEADER, 0, 0) : NULL;
    if (hv) InvalidateRect(hv, NULL, TRUE);
}

static void ApplyHeaderTheme(void)
{
    HWND hdr;
    if (!g_listEp) return;
    hdr = (HWND)SendMessageW(g_listEp, LVM_GETHEADER, 0, 0);
    if (!hdr) return;
    SubclassHeader();
    HeaderSetOwnerDraw(hdr, 3, 1);   /* 主列表两种主题都自绘，绘制逻辑/配色统一 */
    InvalidateRect(hdr, NULL, TRUE);
}

/* 表头自身过程：暗色下补绘最后一列之外的空白区（表头默认背景是白色） */
static WNDPROC g_origHdrProc = NULL;
static LRESULT CALLBACK HeaderProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    /* 表头擦背景用主题色：默认类背景是浅色，滚动/拖动时右边会闪出浅色块。
     * 但擦除阶段单独落笔会形成一帧空屏（“消失又出现”），所以直接吞掉；
     * 表头各列在 WM_DRAWITEM/WM_PAINT 里自己铺满 */
    if (msg == WM_ERASEBKGND) return 1;
    LRESULT lr = CallWindowProcW(g_origHdrProc, hwnd, msg, wp, lp);
    /* ListView 每次重算滚动条都会把表头缩窄，右边露出一条 ListView 底色；
     * 水平滚动更是直接把表头窗口整体左移，露出的右侧根本不归表头画。
     * 所以表头必须加宽到覆盖所有列总宽（见 FitListViewHeader） */
    if (msg == WM_SIZE) {
        HWND par = GetParent(hwnd);
        if (par) FitListViewHeader(par);
    }
    if (msg == WM_PAINT) PaintHeaderGap(hwnd);
    return lr;
}

static void SubclassHeader(void)
{
    HWND hdr = g_listEp ? (HWND)SendMessageW(g_listEp, LVM_GETHEADER, 0, 0) : NULL;
    if (hdr && !g_origHdrProc) {
        g_origHdrProc = (WNDPROC)SetWindowLongPtrW(hdr, GWLP_WNDPROC, (LONG_PTR)HeaderProc);
    }
}

/* 主题切换：重建背景刷、更新控件配色、表头/标题栏/非客户区滚动条一起重绘 */
static LRESULT CALLBACK SliderProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
static void LayoutControls(HWND hwnd);

static WNDPROC g_oldSeekProc = NULL, g_oldVolProc = NULL;   /* 滑块原过程（重建滑块也用） */
static WNDPROC g_oldListEpProc = NULL;   /* 剧集列表原过程（拖拽多选） */
static int g_epDragStart = -1;   /* 拖拽多选起点行，-1=未拖拽 */

/* 剧集列表拖拽多选：按下选中→拖过连续选→松开停止；Ctrl+拖=追加
 * 不用 SetCapture（ListView 内部自己管 capture 会冲突），
 * 改用定时器轮询鼠标位置 + GetAsyncKeyState 检测松开 */
static int g_epDragOn = 0;   /* 1=拖拽多选进行中 */

static LRESULT CALLBACK ListEpDragProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_LBUTTONDOWN: {
        LVHITTESTINFO ht;
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        /* 让 ListView 选中点击的行 */
        LRESULT lr = CallWindowProcW(g_oldListEpProc, hwnd, msg, wp, lp);
        ht.pt = pt;
        g_epDragStart = (int)SendMessageW(hwnd, LVM_HITTEST, 0, (LPARAM)&ht);
        g_epDragOn = 1;
        /* 不调 SetCapture，避免和 ListView 内部冲突 */
        SetTimer(hwnd, 0x4455, 50, NULL);
        return lr;
    }
    case WM_TIMER:
        if (wp == 0x4455) {
            if (g_epDragOn && g_epDragStart >= 0) {
                /* 左键松开 = 停止 */
                if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
                    g_epDragOn = 0;
                    g_epDragStart = -1;
                    KillTimer(hwnd, 0x4455);
                    return 0;
                }
                /* 获取鼠标在列表中的位置 */
                {
                    POINT pt;
                    RECT rc;
                    GetCursorPos(&pt);
                    GetClientRect(hwnd, &rc);
                    ScreenToClient(hwnd, &pt);
                    if (PtInRect(&rc, pt)) {
                        LVHITTESTINFO ht;
                        int cur, lo, hi, i;
                        LVITEMW lvi;
                        ht.pt = pt;
                        cur = (int)SendMessageW(hwnd, LVM_HITTEST, 0, (LPARAM)&ht);
                        if (cur >= 0) {
                            lo = (cur < g_epDragStart) ? cur : g_epDragStart;
                            hi = (cur > g_epDragStart) ? cur : g_epDragStart;
                            ZeroMemory(&lvi, sizeof(lvi));
                            lvi.stateMask = LVIS_SELECTED;
                            if (!(GetAsyncKeyState(VK_CONTROL) & 0x8000)) {
                                lvi.state = 0;
                                SendMessageW(hwnd, LVM_SETITEMSTATE, (WPARAM)-1, (LPARAM)&lvi);
                            }
                            lvi.state = LVIS_SELECTED;
                            for (i = lo; i <= hi; i++)
                                SendMessageW(hwnd, LVM_SETITEMSTATE, i, (LPARAM)&lvi);
                            InvalidateRect(hwnd, NULL, FALSE);
                        }
                    }
                    /* 边界自动滚 */
                    if (pt.y < rc.top + 20)       SendMessageW(hwnd, LVM_SCROLL, 0, -30);
                    else if (pt.y > rc.bottom - 20) SendMessageW(hwnd, LVM_SCROLL, 0, 30);
                }
            } else {
                KillTimer(hwnd, 0x4455);
            }
            return 0;
        }
        break;
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
        g_epDragOn = 0;
        g_epDragStart = -1;
        KillTimer(hwnd, 0x4455);
        break;
    }
    return CallWindowProcW(g_oldListEpProc, hwnd, msg, wp, lp);
}

/* 销毁重建滑块：实测 trackbar 在主题切换后即使 NM_CUSTOMDRAW 正常触发、
 * 绘制代码执行无误，屏幕上仍保留旧亮色外观（comctl v6 显示缓存行为），
 * 而新建控件的首次绘制路径与程序启动时一致、已验证可靠 */
static void RecreateSlider(HWND *ph, WNDPROC *pold, int id, int maxRange, int pos)
{
    if (*ph) { DestroyWindow(*ph); *ph = NULL; }
    if (!g_hwnd) return;
    *ph = CreateWindowExW(0, TRACKBAR_CLASSW, NULL,
        WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_NOTICKS,
        0, 0, 0, 0, g_hwnd, (HMENU)(INT_PTR)id, NULL, NULL);
    SendMessageW(*ph, TBM_SETRANGE, TRUE, MAKELONG(0, maxRange));
    SendMessageW(*ph, TBM_SETPOS, TRUE, pos);
    *pold = (WNDPROC)SetWindowLongPtrW(*ph, GWLP_WNDPROC, (LONG_PTR)SliderProc);
}

static void PaintCaption(HWND hwnd);
static void RepaintCaption(HWND hwnd);

static void ApplyTheme(void)
{
    /* 需要强制重绘的子控件：自绘按钮走 WM_DRAWITEM，滑块走 NM_CUSTOMDRAW，
     * 静态文字走 WM_CTLCOLORSTATIC。实测仅靠 RedrawWindow RDW_ALLCHILDREN
     * 在运行期切换时不会触发这些自绘路径，按钮/滑块会残留亮色。 */
    HWND ctrls[] = {
        g_sldSeek, g_sldVol, g_stTime, g_stVol, g_stFormat,
        g_btnPrev, g_btnPlay, g_btnNext, g_btnStop, g_btnMute,
        g_btnAdd, g_btnPlayMode, g_btnDir, g_btnCache,
        g_listPod, g_listEp, g_editDesc, g_vsPod, g_vsEp, g_vsDesc,
        g_btnDescTab
    };
    int i;
    if (g_hwnd) {
        HBRUSH nb = CreateSolidBrush(ThWinBg());
        SetClassLongPtrW(g_hwnd, GCLP_HBRBACKGROUND, (LONG_PTR)nb);
        if (g_bgBrush) DeleteObject(g_bgBrush);
        g_bgBrush = nb;
    }
    if (g_whiteBrush) DeleteObject(g_whiteBrush);
    g_whiteBrush = CreateSolidBrush(ThPanel());
    DlgBrushesReset();       /* 弹窗缓存刷随新配色重建 */
    FillRectBrushesReset();  /* FillRectColor 内部缓存也清掉 */
    if (g_listEp) {
        SendMessageW(g_listEp, LVM_SETBKCOLOR, 0, (LPARAM)ThPanel());
        SendMessageW(g_listEp, LVM_SETTEXTBKCOLOR, 0, (LPARAM)ThPanel());
        SendMessageW(g_listEp, LVM_SETTEXTCOLOR, 0, (LPARAM)ThText());
        ApplyHeaderTheme();
    }
    for (i = 0; i < (int)(sizeof(ctrls)/sizeof(ctrls[0])); i++)
        if (ctrls[i]) InvalidateRect(ctrls[i], NULL, TRUE);
    /* 两个 trackbar 重建（保留当前位置），并用 LayoutControls 重新定位 */
    if (g_hwnd) {
        int seekPos = g_sldSeek ? (int)SendMessageW(g_sldSeek, TBM_GETPOS, 0, 0) : 0;
        int volPos  = g_sldVol  ? (int)SendMessageW(g_sldVol,  TBM_GETPOS, 0, 0) : g_volume;
        RecreateSlider(&g_sldSeek, &g_oldSeekProc, IDC_SLD_SEEK, 1000, seekPos);
        RecreateSlider(&g_sldVol,  &g_oldVolProc,  IDC_SLD_VOL, 100, volPos);
        LayoutControls(g_hwnd);
    }
    ApplyDarkTitlebar(g_hwnd, g_darkMode);
    /* ApplyMenuTheme 在 TrackPopupMenu 调用点才应用（需要具体 HMENU） */
    /* 系统 tooltip 统一主题色（g_ibTip 在 InputBox 初始化处设置，因为定义在本函数之后） */
    {
        HWND tips[] = { g_hwndTip, g_hwndEpTip, g_hwndSubTip, g_hwndCapTip, g_hwndChipTip };
        int k;
        for (k = 0; k < 5; k++)
            if (tips[k]) ThemeTipSubclass(tips[k]);
    }
    ApplyFontsToTooltips();
    if (g_hwnd) {
        /* DWM 暗色标题栏属性运行期切换后，需重算非客户区并模拟一次
         * 激活同步，标题栏才会立即按新属性重绘 */
        SetWindowPos(g_hwnd, NULL, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
            SWP_FRAMECHANGED);
        SendMessageW(g_hwnd, WM_NCACTIVATE,
            (WPARAM)(GetForegroundWindow() == g_hwnd), 0);
        /* RDW_FRAME：让滚动条等非客户区也重绘为暗色 */
        RedrawWindow(g_hwnd, NULL, NULL,
            RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE |
            RDW_FRAME | RDW_UPDATENOW);
    }

}

/* 滑块完全自绘（亮/暗两种主题同一种圆角造型，仅配色不同）：
 * 滑槽/已播放部分/蓝色把手；返回 1 表示已处理 */
static int DrawSliderTrack(LPNMCUSTOMDRAW cd)
{
    HDC hdc = cd->hdc;
    HWND sld = cd->hdr.hwndFrom;
    RECT rc, ch, tr, pf;
    HBRUSH bg, tb, acb;
    HGDIOBJ oldPen, oldBr;
    int pos, cy, barH;

    /* cd->rc 在 trackbar 的自绘通知里只覆盖通道/部件区域，时高时矮，
     * 电平条要靠它下方留白时会被判成“没有空间”而画不出来。
     * 统一取整个客户区，背景填充与电平条都按它算 */
    GetClientRect(sld, &rc);
    bg = CreateSolidBrush(ThWinBg());
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    SendMessageW(sld, TBM_GETCHANNELRECT, 0, (LPARAM)&ch);

    /* 统一滑槽：以滑道垂直中心固定高度，不依赖控件内部 channel 高度
     * （channel 过薄时圆角矩形会退化成虚线）。音量条不画把手、加粗成实心条
     * （仿 xmplay），进度条去把手后同样按整条轨道换算，自绘与点击定位同一几何 */
    barH = (sld == g_sldVol) ? 8 : 4;
    cy = (ch.top + ch.bottom) / 2;
    tr.left = ch.left; tr.right = ch.right;
    tr.top = cy - barH / 2; tr.bottom = tr.top + barH;

    /* 电台：进度条没有时间线含义，改成缓冲槽——蓝色填充=余量，
     * 细刻度=预缓冲阈值；余量数值由 ShowTimeLabel 在时间标签里显示。
     * 本地播客仍走下面的时间线绘制 */
    if (sld == g_sldSeek && g_radioPlayIdx >= 0) {
        int fillW, x;
        int capMs = g_radioBufMs > 0 ? g_radioBufMs : RADIO_BUF_DEFAULT_MS;
        int thrMs = capMs * g_prebufPct / 100;
        COLORREF col = g_bufMs < 500 ? ThWarn() : ThBlue();
        HBRUSH fb;

        oldPen = SelectObject(hdc, GetStockObject(NULL_PEN));
        tb = CreateSolidBrush(ThTrack());
        oldBr = SelectObject(hdc, tb);
        RoundRect(hdc, tr.left, tr.top, tr.right, tr.bottom, barH, barH);

        fillW = (int)((long long)(tr.right - tr.left) *
                      (g_bufMs < capMs ? g_bufMs : capMs) / capMs);
        if (fillW > 2) {
            HGDIOBJ ofb;
            fb = CreateSolidBrush(col);
            ofb = SelectObject(hdc, fb);
            RoundRect(hdc, tr.left, tr.top, tr.left + fillW, tr.bottom, barH, barH);
            SelectObject(hdc, ofb);       /* 先换出再删，选中的对象删不掉会泄漏 GDI 句柄 */
            DeleteObject(fb);
        }
        if (thrMs > 0 && thrMs < capMs) {
            HPEN tp = CreatePen(PS_SOLID, 1, ThDim());
            HPEN op = SelectObject(hdc, tp);
            x = tr.left + (int)((long long)(tr.right - tr.left) * thrMs / capMs);
            MoveToEx(hdc, x, tr.top - 2, NULL);
            LineTo(hdc, x, tr.bottom + 2);
            SelectObject(hdc, op);
            DeleteObject(tp);
        }
        SelectObject(hdc, oldBr);
        DeleteObject(tb);
        SelectObject(hdc, oldPen);
        return 1;
    }

    oldPen = SelectObject(hdc, GetStockObject(NULL_PEN));
    tb = CreateSolidBrush(ThTrack());
    oldBr = SelectObject(hdc, tb);
    RoundRect(hdc, tr.left, tr.top, tr.right, tr.bottom, barH, barH);

    /* 进度条语义：蓝色只表示“已缓冲”的部分（不再是滑块左侧全部）。
     * 边下边播按已下载比例画；整段已缓存则整条都是已缓冲。
     * 注意：续播还没真正开播时 g_sc 尚未建立，这里必须什么都不画——
     * 旧代码在这时掉进音量条分支，按续播位置从左边填了一整段蓝。 */
    if (sld == g_sldSeek) {
        HBRUSH bb = CreateSolidBrush(ThAccent());
        HGDIOBJ obb = SelectObject(hdc, bb);
        if (g_sc) {
            int i;
            /* 所有已下载区间都保持蓝色；定位不会清掉旧缓冲 */
            EnterCriticalSection(&g_sc->cs);
            if (g_sc->total > 0) {
                for (i = 0; i < g_sc->segCount; i++) {
                    long long lo = g_sc->segs[i].start;
                    long long hi = lo + g_sc->segs[i].len;
                    RECT br = tr;
                    if (hi > g_sc->total) hi = g_sc->total;
                    if (lo >= g_sc->total || hi <= lo) continue;
                    br.left = tr.left + (int)((long long)(tr.right - tr.left) * lo / g_sc->total);
                    br.right = tr.left + (int)((long long)(tr.right - tr.left) * hi / g_sc->total);
                    if (br.right <= br.left) br.right = br.left + 1;
                    /* 与滑槽同款圆角，粗细和旧版进度条一致 */
                    RoundRect(hdc, br.left, br.top, br.right, br.bottom, 4, 4);
                }
            }
            LeaveCriticalSection(&g_sc->cs);
        } else if (g_pbHasPlayer && g_dur100ns > 0) {
            RoundRect(hdc, tr.left, tr.top, tr.right, tr.bottom, barH, barH);
        }
        SelectObject(hdc, obb);
        DeleteObject(bb);
    } else {
        /* 音量条：已调部分填充（进度、音量统一；量程用 TBM_GETRANGE，
         * 进度条 0-1000、音量条 0-100 都正确） */
        int mn = 0, mx = 0, span;
        /* 音量条直接用 g_volume（权威值），不依赖 trackbar 内部位置缓存 */
        pos = (sld == g_sldVol) ? g_volume : (int)SendMessageW(sld, TBM_GETPOS, 0, 0);
        mn = (int)SendMessageW(sld, TBM_GETRANGEMIN, 0, 0);
        mx = (int)SendMessageW(sld, TBM_GETRANGEMAX, 0, 0);
        span = mx - mn;
        if (span > 0 && pos > mn) {
            HGDIOBJ oab;
            pf = tr;
            pf.right = tr.left + (int)((long)(tr.right - tr.left) * (pos - mn) / span);
            if (pf.right < pf.left + 6) pf.right = pf.left + 6;   /* 低音量也留一小段可见 */
            acb = CreateSolidBrush(ThAccent());
            oab = SelectObject(hdc, acb);
            RoundRect(hdc, pf.left, pf.top, pf.right, pf.bottom, barH, barH);
            SelectObject(hdc, oab);
            DeleteObject(acb);
        }
    }
    SelectObject(hdc, oldBr);
    DeleteObject(tb);

    /* 音量条：紧贴蓝条下方 3px 画 4px 圆头电平指示（同一控件内自绘，
     * 位置只依赖滑道几何，不再出现“离得远”的空档） */
    if (sld == g_sldVol) {
        RECT mr = tr;
        int mw;
        mr.top = tr.bottom + 3;
        mr.bottom = mr.top + 4;
        if (mr.bottom > rc.bottom) { mr.bottom = rc.bottom; mr.top = mr.bottom - 4; }
        if (mr.bottom > tr.bottom + 1 && mr.right > mr.left) {
            mw = (int)((long long)(mr.right - mr.left) * g_meterLevel / 100);
            if (mw > 4) {
                HBRUSH mb = CreateSolidBrush(ThBlue());
                HGDIOBJ ob = SelectObject(hdc, mb);
                HGDIOBJ op = SelectObject(hdc, GetStockObject(NULL_PEN));
                RoundRect(hdc, mr.left, mr.top, mr.left + mw, mr.bottom, 4, 4);
                SelectObject(hdc, op);
                SelectObject(hdc, ob);
                DeleteObject(mb);
            }
        }
    } else if (!(sld == g_sldSeek && g_radioPlayIdx >= 0)) {
        /* 播放位置：6px 小圆点。不再画原生大把手——大滑块会挡住蓝色缓冲段。
         * 只有“电台的进度条”是缓冲槽、没有位置语义；设置弹窗里的滑块不是
         * g_sldSeek，照常画圆点（旧写法按全局 g_radioPlayIdx 判断，
         * 电台播放时打开设置弹窗会四个滑块全都没把手） */
        int mn = (int)SendMessageW(sld, TBM_GETRANGEMIN, 0, 0);
        int mx = (int)SendMessageW(sld, TBM_GETRANGEMAX, 0, 0);
        int pm = (int)SendMessageW(sld, TBM_GETPOS, 0, 0);
        int span = mx - mn;
        int x;
        HBRUSH db;
        HGDIOBJ ob;
        if (pm < mn) pm = mn;
        x = (span > 0)
            ? tr.left + (int)((long long)(tr.right - tr.left) * (pm - mn) / span)
            : tr.left;
        if (x < tr.left) x = tr.left;
        if (x > tr.right) x = tr.right;
        db = CreateSolidBrush(ThText());
        ob = SelectObject(hdc, db);
        SelectObject(hdc, GetStockObject(NULL_PEN));
        RoundRect(hdc, x - 3, cy - 3, x + 3, cy + 3, 3, 3);
        SelectObject(hdc, ob);
        DeleteObject(db);
    }

    SelectObject(hdc, oldPen);
    return 1;
}

/* DrawGlyph 统一图标绘制前置声明（完整定义见后文统一枚举处） */
#define DIR_UP_IC    26
#define DIR_DOWN_IC  27
#define DIR_LEFT_IC  28
#define DIR_RIGHT_IC 29
static void DrawGlyph(HDC hdc, const RECT *rc, int kind, COLORREF col, int fill, int param);

/* ================= 自绘滚动条控件 ================= */
/* 真正的子窗口，不是事后覆盖。直接画暗色，永不闪白。 */
#define DSB_CLASS L"LiteTuneScrollBar"
#define DESC_TAB_CLASS L"LiteTuneDescTab"
#define SUBBAR_CLASS   L"LiteTuneSubBar"
#define LOC_BTN_CLASS L"LiteTuneLocBtn"   /* 剧集列表右下角“定位正在播放”按钮 */
/* 滚动条宽度取系统值，确保完全遮盖系统滚动条 */
#define DSB_W 10   /* 自绘滚动条窄宽度（系统条带由 NCCALCSIZE 并回客户区，互不干扰） */

typedef struct {
    int kind;          /* 0=listbox 1=listview 2=多行edit */
    int horizontal;    /* 1=水平（仅 listview 用） */
    int min, max, page, pos;   /* listview=像素，其余=顶部可见项/行索引 */
    int thumbLen, thumbPos;    /* 像素，由 UpdateThumb 计算 */
    int dragging;      /* 正在拖把手 */
    int dragOffset;    /* 拖动起点在把手内的偏移 */
    int repeatDir;     /* 按住箭头/滑槽自动连滚方向：-1 起端 +1 末端 0 无 */
    int repeatPage;    /* 1=滑槽翻页 0=箭头单行 */
    HWND target;       /* 关联的内容控件 */
} DarkScrollBar;

/* 用可见项的实际矩形测行高（顶部项一定已布局，比第 0 项可靠；
 * 绝不在两种取法之间来回摇摆——否则把手长度会忽长忽短） */
static int DSB_RowH(HWND lv)
{
    RECT ri;
    DWORD sp;
    int h, top = (int)SendMessageW(lv, LVM_GETTOPINDEX, 0, 0);
    if (top < 0) top = 0;
    /* LVM_GETITEMRECT 的入参 RECT 与 LVITEM 头部重叠：left 字段即 mask，
     * 必须先填 LVIR_BOUNDS（裸栈垃圾会被当 mask → 调用失败且 rect 未填充，
     * 读出栈垃圾行高，拖动滚动条一步滚出几百行） */
    ri.left = LVIR_BOUNDS;
    if (SendMessageW(lv, LVM_GETITEMRECT, top, (LPARAM)&ri) &&
        ri.bottom > ri.top)
        return ri.bottom - ri.top;
    sp = (DWORD)SendMessageW(lv, LVM_GETITEMSPACING, FALSE, 0);
    h = HIWORD(sp);
    return h > 0 ? h : 18;
}

/* 读取目标控件的滚动状态。listbox/edit/listview 纵向统一用“行”单位，
 * listview 横向用 GetScrollInfo 像素。max=最后有效滚动位置。
 * 返回是否可滚动 */
static int DSB_QueryState(DarkScrollBar *dsb)
{
    HWND t = dsb->target;
    RECT rc;
    int n, ih, vis;
    if (!t) return 0;
    GetClientRect(t, &rc);
    if (dsb->kind == 0 && !dsb->horizontal) {   /* ListBox：行单位 */
        n  = (int)SendMessageW(t, LB_GETCOUNT, 0, 0);
        ih = (int)SendMessageW(t, LB_GETITEMHEIGHT, 0, 0);
        if (ih <= 0) ih = 16;
        vis = (rc.bottom - rc.top) / ih;
        if (vis < 1) vis = 1;
        dsb->min = 0;
        dsb->max = n > vis ? n - vis : 0;
        dsb->page = vis;
        dsb->pos = (int)SendMessageW(t, LB_GETTOPINDEX, 0, 0);
        return n > vis;
    }
    if (dsb->kind == 2) {                 /* 多行 EDIT：行单位 */
        int lines = (int)SendMessageW(t, EM_GETLINECOUNT, 0, 0);
        int lh = 16;
        HDC dc = GetDC(t);
        if (dc) {
            HFONT f = (HFONT)SendMessageW(t, WM_GETFONT, 0, 0);
            HGDIOBJ of = f ? SelectObject(dc, f) : NULL;
            TEXTMETRICW tm;
            if (GetTextMetricsW(dc, &tm) && tm.tmHeight > 0)
                lh = tm.tmHeight + tm.tmExternalLeading;
            if (f) SelectObject(dc, of);
            ReleaseDC(t, dc);
        }
        if (lh <= 0) lh = 16;
        vis = (rc.bottom - rc.top) / lh;
        if (vis < 1) vis = 1;
        dsb->min = 0;
        dsb->max = lines > vis ? lines - vis : 0;
        dsb->page = vis;
        dsb->pos = (int)SendMessageW(t, EM_GETFIRSTVISIBLELINE, 0, 0);
        return lines > vis;
    }
    if (!dsb->horizontal) {               /* ListView 纵向：行单位（用控件自带口径） */
        int count = (int)SendMessageW(t, LVM_GETITEMCOUNT, 0, 0);
        int per   = (int)SendMessageW(t, LVM_GETCOUNTPERPAGE, 0, 0);
        if (per < 1) per = 1;
        dsb->min = 0;
        dsb->max = count > per ? count - per : 0;
        dsb->page = per;
        dsb->pos = (int)SendMessageW(t, LVM_GETTOPINDEX, 0, 0);
        return count > per;
    }
    if (dsb->kind == 0 && dsb->horizontal) {   /* 字幕列表：自绘横向偏移（像素） */
        int cw = rc.right - rc.left;
        if (cw <= 0) cw = 1;
        dsb->min = 0;
        dsb->max = g_subTextW > cw ? g_subTextW - cw : 0;
        dsb->page = cw;
        dsb->pos = g_subXOff;
        return dsb->max > dsb->min;
    }
    /* ListView 横向：控件维护的像素滚动信息。
     * GetScrollInfo 的 nMax 是内容总宽（不是最后滚动位置），
     * 要换算成与纵向一致的口径：max=最后有效滚动位置，
     * 内容不超出一屏时 max==min → SyncScrollBar 自动隐藏 */
    {
        SCROLLINFO si;
        int m;
        ZeroMemory(&si, sizeof(si));
        si.cbSize = sizeof(si);
        si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        if (!GetScrollInfo(t, SB_HORZ, &si)) {
            dsb->min = 0; dsb->max = 0; dsb->page = 1; dsb->pos = 0;
            return 0;
        }
        m = si.nMax - (int)si.nPage + 1;   /* 最后一个有效滚动位置 */
        if (m < si.nMin) m = si.nMin;
        dsb->min = si.nMin;
        dsb->max = m;
        dsb->page = si.nPage ? (int)si.nPage : 1;
        dsb->pos = si.nPos;
        return dsb->max > dsb->min;
    }
}

/* 箭头单击滚动一步：纵向统一 1 行；横向 16px */
static int DSB_LineStep(const DarkScrollBar *dsb)
{
    if (dsb->horizontal && dsb->kind != 2) return 16;
    return 1;
}

/* 把目标控件滚动 delta（相对增量，单位同 dsb->pos）。
 * 不回读实际位置——拖动期间由滚动条记账，把手绝对跟手，
 * 消除回读取整导致的“吸住/延迟/拖不到底” */
static void DSB_ScrollTarget(DarkScrollBar *dsb, int delta)
{
    HWND t = dsb->target;
    if (!t || !delta) return;
    if (dsb->kind == 0) {
        if (dsb->horizontal) {
            /* 字幕列表：不依赖控件原生横条，自己维护像素偏移重绘 */
            int x = dsb->pos + delta;
            if (x < 0) x = 0;
            if (x > dsb->max) x = dsb->max;
            g_subXOff = x;
            InvalidateRect(t, NULL, FALSE);
        } else
            SendMessageW(t, LB_SETTOPINDEX, dsb->pos + delta, 0);
    } else if (dsb->kind == 2) {
        SendMessageW(t, EM_LINESCROLL, 0, (LPARAM)delta);
    } else if (dsb->horizontal) {
        SendMessageW(t, LVM_SCROLL, (WPARAM)delta, 0);     /* 横向：像素 */
    } else {
        SendMessageW(t, LVM_SCROLL, 0,
                     (LPARAM)(delta * DSB_RowH(t)));        /* 纵向：行→像素 */
    }
}

static void DSB_UpdateThumb(DarkScrollBar *dsb, HWND hwnd)
{
    RECT rc;
    int track, virtualSize, range, sc;
    GetClientRect(hwnd, &rc);
    track = (dsb->horizontal ? rc.right : rc.bottom) - 2 * DSB_W;
    virtualSize = (dsb->max - dsb->min) + dsb->page;
    if (track <= 0 || virtualSize <= dsb->page || dsb->page <= 0) {
        dsb->thumbLen = 0;
        return;
    }
    dsb->thumbLen = track * dsb->page / virtualSize;
    if (dsb->thumbLen < 20) dsb->thumbLen = 20;
    if (dsb->thumbLen > track) dsb->thumbLen = track;
    range = dsb->max - dsb->min;
    sc = dsb->pos - dsb->min;
    if (sc < 0) sc = 0;
    if (sc > range) sc = range;
    dsb->thumbPos = (range > 0 && track > dsb->thumbLen)
        ? sc * (track - dsb->thumbLen) / range : 0;
}

/* 滚动到 pos（滚动条自己记账，不回读；拖动期间把手绝对跟手） */
static void DSB_SetPos(DarkScrollBar *dsb, HWND hwnd, int pos)
{
    int last = dsb->max;
    int delta;
    if (pos < dsb->min) pos = dsb->min;
    if (pos > last) pos = last;
    delta = pos - dsb->pos;
    if (!delta) return;
    DSB_ScrollTarget(dsb, delta);
    dsb->pos = pos;
    DSB_UpdateThumb(dsb, hwnd);
    InvalidateRect(hwnd, NULL, FALSE);
}

static void DSB_Draw(HWND hwnd, DarkScrollBar *dsb)
{
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc, btn;
    HBRUSH thumb;
    HGDIOBJ ob, op;
    int horiz = dsb ? dsb->horizontal : 0;

    GetClientRect(hwnd, &rc);
    FillRectColor(hdc, &rc, ThPanel());

    /* 两端箭头 */
    if (horiz) {
        btn.top = 0; btn.bottom = rc.bottom;
        btn.left = 0; btn.right = DSB_W;
        DrawGlyph(hdc, &btn, DIR_LEFT_IC, ThSbArrow(), 0, 0);
        btn.left = rc.right - DSB_W; btn.right = rc.right;
        DrawGlyph(hdc, &btn, DIR_RIGHT_IC, ThSbArrow(), 0, 0);
    } else {
        btn.left = 0; btn.right = rc.right;
        btn.top = 0; btn.bottom = DSB_W;
        DrawGlyph(hdc, &btn, DIR_UP_IC, ThSbArrow(), 0, 0);
        btn.top = rc.bottom - DSB_W; btn.bottom = rc.bottom;
        DrawGlyph(hdc, &btn, DIR_DOWN_IC, ThSbArrow(), 0, 0);
    }

    /* 把手（内容不满一屏时只画空轨道） */
    if (dsb && dsb->thumbLen > 0) {
        int t0 = DSB_W + dsb->thumbPos;
        thumb = CreateSolidBrush(ThSbThumb());
        ob = SelectObject(hdc, thumb);
        op = SelectObject(hdc, GetStockObject(NULL_PEN));
        /* RoundRect 填充只到 right/bottom-1：右/下各让 1px，滑块中心才与两端箭头对齐 */
        if (horiz)
            RoundRect(hdc, t0, 3, t0 + dsb->thumbLen, rc.bottom - 1, 4, 4);
        else
            RoundRect(hdc, 3, t0, rc.right - 1, t0 + dsb->thumbLen, 4, 4);
        SelectObject(hdc, op);
        SelectObject(hdc, ob);
        DeleteObject(thumb);
    }
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK DarkScrollBarProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    DarkScrollBar *dsb = (DarkScrollBar*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW*)lp;
        int prm = (int)(INT_PTR)cs->lpCreateParams;
        dsb = (DarkScrollBar*)calloc(1, sizeof(DarkScrollBar));
        if (!dsb) return -1;
        dsb->kind = prm & 0xFF;
        dsb->horizontal = (prm & 0x100) ? 1 : 0;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)dsb);
        return 0;
    }
    case WM_DESTROY:
        free(dsb);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        DSB_Draw(hwnd, dsb);
        return 0;
    case WM_SIZE:
        if (dsb) {
            DSB_UpdateThumb(dsb, hwnd);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    case WM_LBUTTONDOWN: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        RECT rc;
        int c, len, t0;
        if (!dsb) return 0;
        GetClientRect(hwnd, &rc);
        len = dsb->horizontal ? rc.right : rc.bottom;
        c = dsb->horizontal ? pt.x : pt.y;
        DSB_QueryState(dsb);
        DSB_UpdateThumb(dsb, hwnd);
        if (dsb->thumbLen <= 0) return 0;
        SetCapture(hwnd);
        dsb->repeatDir = 0;
        t0 = DSB_W + dsb->thumbPos;
        if (c < DSB_W) {                     /* 起端箭头：滚一行 */
            DSB_SetPos(dsb, hwnd, dsb->pos - DSB_LineStep(dsb));
            dsb->repeatDir = -1; dsb->repeatPage = 0;
        } else if (c > len - DSB_W) {        /* 末端箭头：滚一行 */
            DSB_SetPos(dsb, hwnd, dsb->pos + DSB_LineStep(dsb));
            dsb->repeatDir = 1; dsb->repeatPage = 0;
        } else if (c >= t0 && c < t0 + dsb->thumbLen) {
            dsb->dragging = 1;
            dsb->dragOffset = c - t0;
        } else if (c < t0) {                 /* 上/左滑槽：翻页 */
            DSB_SetPos(dsb, hwnd, dsb->pos - dsb->page);
            dsb->repeatDir = -1; dsb->repeatPage = 1;
        } else {                             /* 下/右滑槽：翻页 */
            DSB_SetPos(dsb, hwnd, dsb->pos + dsb->page);
            dsb->repeatDir = 1; dsb->repeatPage = 1;
        }
        if (dsb->repeatDir)                  /* 按住箭头/滑槽：先延迟再连滚 */
            SetTimer(hwnd, 2, 350, NULL);
        return 0;
    }
    case WM_TIMER: {
        /* 按住箭头/滑槽自动连滚：首次 350ms 延迟后每 50ms 一步；
         * 每拍重新做命中测试，指针挪开就停 */
        POINT p;
        RECT rc;
        int c, len, t0, dir = 0, page = 0;
        if (!dsb || wp != 2 || !dsb->repeatDir || dsb->dragging) return 0;
        if (!(GetKeyState(VK_LBUTTON) & 0x8000)) {
            KillTimer(hwnd, 2);
            dsb->repeatDir = 0;
            return 0;
        }
        GetCursorPos(&p);
        ScreenToClient(hwnd, &p);
        GetClientRect(hwnd, &rc);
        len = dsb->horizontal ? rc.right : rc.bottom;
        c = dsb->horizontal ? p.x : p.y;
        t0 = DSB_W + dsb->thumbPos;
        if (c < DSB_W)              { dir = -1; page = 0; }
        else if (c > len - DSB_W)   { dir = 1;  page = 0; }
        else if (c < t0)            { dir = -1; page = 1; }
        else if (c >= t0 + dsb->thumbLen) { dir = 1; page = 1; }
        if (!dir || dir != dsb->repeatDir || page != dsb->repeatPage)
            return 0;                        /* 指针离开/跨过把手：原地待命 */
        DSB_SetPos(dsb, hwnd, dsb->pos +
                   (page ? dsb->page : DSB_LineStep(dsb)) * dir);
        SetTimer(hwnd, 2, 50, NULL);         /* 后续连滚间隔 */
        return 0;
    }
    case WM_MOUSEMOVE:
        if (dsb && dsb->dragging) {
            RECT rc;
            int track, c;
            GetClientRect(hwnd, &rc);
            track = (dsb->horizontal ? rc.right : rc.bottom) - 2 * DSB_W;
            c = (dsb->horizontal ? GET_X_LPARAM(lp) : GET_Y_LPARAM(lp)) - DSB_W - dsb->dragOffset;
            if (track > dsb->thumbLen) {
                int range = dsb->max - dsb->min;
                if (range > 0)
                    DSB_SetPos(dsb, hwnd, dsb->min + c * range / (track - dsb->thumbLen));
            }
        }
        return 0;
    case WM_LBUTTONUP:
        if (dsb) {
            dsb->dragging = 0;
            dsb->repeatDir = 0;
            KillTimer(hwnd, 2);
            /* 松手后从控件读回实际位置，修正拖动中累积的夹紧误差 */
            DSB_QueryState(dsb);
            DSB_UpdateThumb(dsb, hwnd);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        ReleaseCapture();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* 创建自绘滚动条。kind：0=listbox 1=listview 2=edit；horizontal 仅 listview 用 */
static HWND CreateDarkScrollBar(HWND parent, HWND target, int kind, int horizontal, int id)
{
    int prm = (kind & 0xFF) | (horizontal ? 0x100 : 0);
    HWND h = CreateWindowExW(0, DSB_CLASS, NULL, WS_CHILD | WS_VISIBLE,
        0, 0, 0, 0, parent, (HMENU)(INT_PTR)id, NULL, (LPVOID)(INT_PTR)prm);
    if (h) {
        DarkScrollBar *dsb = (DarkScrollBar*)GetWindowLongPtrW(h, GWLP_USERDATA);
        if (dsb) dsb->target = target;
    }
    return h;
}

/* 定期同步：从目标控件读实际滚动位置刷新把手。
 * 内容不超范围时隐藏滚动条 */
static void SyncScrollBar(HWND hbar)
{
    DarkScrollBar *dsb;
    int oldLen, oldPos, scrollable;
    if (!hbar) return;
    dsb = (DarkScrollBar*)GetWindowLongPtrW(hbar, GWLP_USERDATA);
    if (!dsb || dsb->dragging) return;
    oldLen = dsb->thumbLen; oldPos = dsb->thumbPos;
    scrollable = DSB_QueryState(dsb);
    DSB_UpdateThumb(dsb, hbar);
    ShowWindow(hbar, scrollable ? SW_SHOW : SW_HIDE);
    if (dsb->thumbLen != oldLen || dsb->thumbPos != oldPos)
        InvalidateRect(hbar, NULL, FALSE);
}

/* 简介区的滚条只在简介可见时同步：SyncScrollBar 会按内容重新 ShowWindow，
 * 简介关闭后若还调它，会把条弹回旧位置，屏幕上就像留了一条残影 */
static void SyncDescScrollBar(void)
{
    /* 字幕列表模式下简介控件是隐藏的，绝不能把它的滚条弹出来盖在字幕条上 */
    if (!g_descHidden && !g_subInDesc) SyncScrollBar(g_vsDesc);
}

/* 暗色表头自绘（WM_DRAWITEM/ODT_HEADER 由表头的父窗口 ListView 接收） */
static int DrawHeaderItem(DRAWITEMSTRUCT *di)
{
    wchar_t htext[64] = L"";
    RECT rc = di->rcItem, tr;
    HBRUSH bg = CreateSolidBrush(ThHeaderBg());
    HPEN sep = CreatePen(PS_SOLID, 1, ThHeaderSep());
    HGDIOBJ op;
    /* 列文本直接向表头控件取，普通/缓存两种列序都能正确显示 */
    if (di->itemID < 3) {
        HDITEMW hi;
        ZeroMemory(&hi, sizeof(hi));
        hi.mask = HDI_TEXT;
        hi.pszText = htext;
        hi.cchTextMax = 64;
        SendMessageW(di->hwndItem, HDM_GETITEMW, di->itemID, (LPARAM)&hi);
    }
    FillRect(di->hDC, &rc, bg);
    DeleteObject(bg);
    /* 底分隔线 */
    op = SelectObject(di->hDC, sep);
    MoveToEx(di->hDC, rc.left, rc.bottom - 1, NULL);
    LineTo(di->hDC, rc.right, rc.bottom - 1);
    /* 列间竖分隔线 */
    if (di->itemID > 0) {
        MoveToEx(di->hDC, rc.left, 3, NULL);
        LineTo(di->hDC, rc.left, rc.bottom - 4);
    }
    SelectObject(di->hDC, op);
    DeleteObject(sep);
    SetBkMode(di->hDC, TRANSPARENT);
    SetTextColor(di->hDC, ThHeaderText());
    SelectObject(di->hDC, g_font);
    tr = rc; tr.left += 8; tr.right -= 14;
    if (htext[0])
        DrawTextW(di->hDC, htext, -1, &tr,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    /* 当前排序列右侧画升降序小三角。
     * di->itemID 是列索引，排序状态是枚举/选项值，需按视图映射回来：
     *   电台：0=曲目 1=时间，方向由 g_radioHistDir 决定
     *   普通视图：0=标题 1=日期 2=时长
     *   缓存视图：0=播客 1=标题 2=时长 */
    {
        int sortColIdx = -1, asc = (g_sortDir > 0);
        if (GetParent(di->hwndItem) == g_listEp && g_activeTab == 1) {
            sortColIdx = g_radioHistSort ? 0 : 1;
            asc = (g_radioHistDir > 0);
        } else if (g_viewCached) {
            if (g_sortCol == SORT_PODCAST) sortColIdx = 0;
            else if (g_sortCol == SORT_TITLE) sortColIdx = 1;
            else if (g_sortCol == SORT_DUR) sortColIdx = 2;
        } else {
            if (g_sortCol == SORT_TITLE) sortColIdx = 0;
            else if (g_sortCol == SORT_DATE) sortColIdx = 1;
            else if (g_sortCol == SORT_DUR) sortColIdx = 2;
        }
        if ((int)di->itemID == sortColIdx && GetParent(di->hwndItem) == g_listEp) {
            int cx = rc.right - 9, cy = rc.top + (rc.bottom - rc.top) / 2;
            HBRUSH ab = CreateSolidBrush(ThHeaderText());
            /* 描边与填充同色：否则 Polygon 会用 DC 默认黑笔描边，
             * 亮色下黑填充+黑边合成一块、暗色下黑边在深底上不可见，视觉一大一小 */
            HPEN ap = CreatePen(PS_SOLID, 1, ThHeaderText());
            HGDIOBJ ob = SelectObject(di->hDC, ab);
            HGDIOBJ op2 = SelectObject(di->hDC, ap);
            POINT tri[3];
            if (!asc) {  /* 降序 ▼ */
                tri[0].x=cx-3; tri[0].y=cy-1;
                tri[1].x=cx+3; tri[1].y=cy-1;
                tri[2].x=cx;   tri[2].y=cy+4;
            } else {             /* 升序 ▲ */
                tri[0].x=cx-3; tri[0].y=cy+2;
                tri[1].x=cx+3; tri[1].y=cy+2;
                tri[2].x=cx;   tri[2].y=cy-3;
            }
            Polygon(di->hDC, tri, 3);
            SelectObject(di->hDC, op2);
            SelectObject(di->hDC, ob);
            DeleteObject(ap);
            DeleteObject(ab);
        }
    }
    return 1;
}

/* 创建指定字号/字重的微软雅黑字体 */
static HFONT CreateUiFont(int pt, int weight)
{
    HDC hdc = GetDC(NULL);
    int h = -MulDiv(pt, GetDeviceCaps(hdc, LOGPIXELSY), 72);
    ReleaseDC(NULL, hdc);
    return CreateFontW(h, 0, 0, 0, weight, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
}

/* 把当前 g_font 应用到所有控件（改字号级别后也要重发 WM_SETFONT） */
static void ApplyFontsToControls(void)
{
    HWND ctrls[] = {
        g_sldSeek, g_stTime,
        g_btnPrev, g_btnPlay, g_btnNext, g_btnStop, g_btnMute,
        g_sldVol, g_stVol, g_stFormat,
        g_btnAdd, g_btnPlayMode, g_btnDir, g_btnCache,
        g_btnPhone, g_listPod, g_listEp, g_editDesc, g_editFilter
    };
    int i;
    for (i = 0; i < (int)(sizeof(ctrls)/sizeof(ctrls[0])); i++)
        if (ctrls[i]) SendMessageW(ctrls[i], WM_SETFONT, (WPARAM)g_font, TRUE);
    if (g_stFormat) SendMessageW(g_stFormat, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);
    if (g_btnFavOnly) SendMessageW(g_btnFavOnly, WM_SETFONT, (WPARAM)g_fontSmall, TRUE);
    ApplyFontsToTooltips();
}

/* 直接设定字号级别 0/1/2 并重建三套字体、刷新界面 */
static void ChangeFontLevel(int nv)
{
    if (nv < 0) nv = 0;
    if (nv > 2) nv = 2;
    if (nv == g_fontLevel) return;
    g_fontLevel = nv;
    if (g_font)      DeleteObject(g_font);
    if (g_fontBold)  DeleteObject(g_fontBold);
    if (g_fontSmall) DeleteObject(g_fontSmall);
    /* 级别0：正文8pt/播客标题8pt加粗/副标题7pt，每升一级全部+1pt */
    g_font      = CreateUiFont(8 + nv, FW_NORMAL);
    g_fontBold  = CreateUiFont(8 + nv, FW_BOLD);
    g_fontSmall = CreateUiFont(7 + nv, FW_NORMAL);
    ApplyFontsToControls();
    InvalidateRect(g_listPod, NULL, TRUE);
    InvalidateRect(g_listEp, NULL, TRUE);
    InvalidateRect(g_btnPlay, NULL, TRUE);
    InvalidateRect(g_btnMute, NULL, TRUE);
    ApplyLayout(g_hwnd, IsWindowVisible(g_hwnd));
    UpdateMarquee();
}

static void FmtTime(long long sec, wchar_t *buf, size_t n)
{
    if (sec < 0) sec = 0;
    if (sec >= 3600)
        swprintf(buf, n, L"%02d:%02d:%02d", (int)(sec/3600), (int)((sec%3600)/60), (int)(sec%60));
    else
        swprintf(buf, n, L"%02d:%02d", (int)(sec/60), (int)(sec%60));
}

/* 进度文字“当前 / 总时长”；总时长未知时显示 --:-- */
static void ShowTimeLabel(int posSec, int durSec)
{
    wchar_t buf[64], a[16], b[16];
    FmtTime(posSec, a, 16);
    if (durSec > 0) FmtTime(durSec, b, 16);
    else wcscpy_s(b, 16, L"--:--");
    if (g_radioPlayIdx >= 0) {
        /* 电台没有总时长，右侧 --:-- 的位置改显缓冲余量：00:23  +1.3s */
        swprintf(buf, 64, L"%s  +%d.%ds", a, g_bufMs / 1000, (g_bufMs % 1000) / 100);
    } else {
        swprintf(buf, 64, L"%s / %s", a, b);
    }
    SetWindowTextW(g_stTime, buf);
}

/* 顶部播放区第一行（状态跑马灯）的客户区矩形，几何与 LayoutControls 保持一致 */
static void StatusRowRect(RECT *r)
{
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    r->left = MARGIN + 8;
    r->right = rc.right - MARGIN - 8;
    r->top = MARGIN + 6;
    r->bottom = r->top + 18;
}

/* 文本变化/字号变化/窗口大小变化后：重测宽度，决定是否开启滚动定时器 */
static void UpdateMarquee(void)
{
    RECT r;
    HDC hdc;
    SIZE sz;
    HFONT old;
    if (!g_hwnd || !IsWindow(g_hwnd)) return;
    StatusRowRect(&r);
    hdc = GetDC(g_hwnd);
    old = (HFONT)SelectObject(hdc, g_font);
    sz.cx = 0; sz.cy = 0;
    GetTextExtentPoint32W(hdc, g_statusText, (int)wcslen(g_statusText), &sz);
    SelectObject(hdc, old);
    ReleaseDC(g_hwnd, hdc);
    g_mqTextW = sz.cx;
    if (sz.cx > (r.right - r.left)) {
        if (!g_mqActive) { g_mqActive = 1; SetTimer(g_hwnd, 2, 40, NULL); }
    } else {
        g_mqActive = 0;
        g_mqOffset = 0;
        KillTimer(g_hwnd, 2);
    }
    InvalidateRect(g_hwnd, &r, FALSE);
}

/* 把 text 显示到状态行：清跑马灯偏移并按新文本重测宽度 */
static void StatusShow(const wchar_t *text)
{
    wcsncpy(g_statusText, text, 511);
    g_statusText[511] = 0;
    g_mqOffset = 0;
    UpdateMarquee();
}

/* 设置持久状态（如“正在播放：…”）；若正在显示临时提示，只更新备份，
 * 等临时提示结束后自然恢复为新内容 */
static void SetStatus(const wchar_t *text)
{
    if (!text) text = L"";
    /* 批量缓存进行中：播放器/其它事件的状态写入 saved base，
     * 不抢批量进度的显示（完成后才恢复） */
    if (g_batchActive) {
        wcsncpy(g_batchSavedBase, text, 511);
        g_batchSavedBase[511] = 0;
        return;
    }
    wcsncpy(g_statusBase, text, 511);
    g_statusBase[511] = 0;
    if (!g_statusTempOn) StatusShow(g_statusBase);   /* 临时提示显示中不抢屏 */
}

/* 批量进度专用：直接写 g_statusBase + g_statusText（绕过重定向） */
static void SetBatchProgress(const wchar_t *text)
{
    if (!text) text = L"";
    wcsncpy(g_statusBase, text, 511);
    g_statusBase[511] = 0;
    if (!g_statusTempOn) StatusShow(g_statusBase);
}

/* 临时提示（如“夜间模式已开启”）：显示片刻后自动恢复持久状态 */
static void SetStatusTemp(const wchar_t *text)
{
    g_statusTempOn = 1;
    StatusShow(text ? text : L"");
    SetTimer(g_hwnd, 4, TEMP_STATUS_MS, NULL);   /* 重复调用会自动重置计时 */
}

/* 常驻临时提示（拖放悬停用）：一直显示到调用 RestoreBaseStatus，
 * 期间其它 SetStatus 只更新基础文本，不会抢走提示 */
static void SetStatusSticky(const wchar_t *text)
{
    g_statusTempOn = 1;
    StatusShow(text ? text : L"");
    KillTimer(g_hwnd, 4);
}

/* 临时提示到期：恢复显示持久状态 */
static void RestoreBaseStatus(void)
{
    g_statusTempOn = 0;
    KillTimer(g_hwnd, 4);
    StatusShow(g_statusBase);
}

static wchar_t* U8ToW(const char *src)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, src, -1, NULL, 0);
    wchar_t *dst;
    if (n <= 0) return NULL;
    dst = (wchar_t*)malloc(n * sizeof(wchar_t));
    if (dst) MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, n);
    return dst;
}

/* ================= HTTP 下载 ================= */
/* 下载整个 URL 到内存。progressMsg!=0 时向 g_hwnd 汇报百分比。 */
/* pReqSlot：调用方提供的槽位，函数把请求句柄放进去，外部线程可关闭它来中止下载；
 * 传 NULL 表示不可取消（RSS/封面图）。句柄归还用 Interlocked 交换，避免双重关闭。
 * pProgGen：进度消息 lParam 带上该代号，主线程据此丢弃过期任务的进度。 */
/* 打开 WinHTTP 会话：优先使用当前用户的 IE/系统代理设置。
 * WINHTTP_ACCESS_TYPE_DEFAULT_PROXY 只读机器级 WinHTTP 代理（通常是直连），
 * 会让 Clash 等用户级代理软件的用户无法访问被墙的订阅源（SendRequest 超时） */
static HINTERNET WinHttpOpenUser(void)
{
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ie;
    HINTERNET s = NULL;
    ZeroMemory(&ie, sizeof(ie));
    if (WinHttpGetIEProxyConfigForCurrentUser(&ie)) {
        if (ie.lpszProxy && ie.lpszProxy[0]) {
            s = WinHttpOpen(L"LiteTune/2.0.1", WINHTTP_ACCESS_TYPE_NAMED_PROXY,
                ie.lpszProxy, ie.lpszProxyBypass, 0);
        }
        if (ie.lpszAutoConfigUrl) GlobalFree(ie.lpszAutoConfigUrl);
        if (ie.lpszProxy) GlobalFree(ie.lpszProxy);
        if (ie.lpszProxyBypass) GlobalFree(ie.lpszProxyBypass);
    }
    if (s) return s;
    return WinHttpOpen(L"LiteTune/2.0.1",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
}

/* 响应元信息：仅订阅源的条件请求（304 增量刷新）使用 */
typedef struct {
    DWORD status;       /* HTTP 状态码；返回 NULL 时凭它区分 304 与真正失败 */
    char  etag[160];    /* 响应 ETag（无则空串） */
    char  lastMod[64];  /* 响应 Last-Modified（无则空串） */
} HttpInfo;

/* 响应头值窄化为 ASCII（ETag/Last-Modified 本就是 ASCII，越界字符兜底 ?） */
static void NarrowHdr(char *dst, int dstMax, const wchar_t *src)
{
    int i = 0;
    while (src[i] && i < dstMax - 1) {
        dst[i] = (src[i] > 0 && src[i] < 128) ? (char)src[i] : '?';
        i++;
    }
    dst[i] = 0;
}

/* extraHdrs：追加请求头（如 If-None-Match），可 NULL；
 * info：回传状态码与验证器，可 NULL。304 时返回 NULL 且 info->status==304 */
static char* HttpFetchEx(const wchar_t *url, DWORD *outLen, UINT progressMsg,
                         void * volatile *pReqSlot, volatile long *pProgGen,
                         const wchar_t *extraHdrs, HttpInfo *info)
{
    URL_COMPONENTS uc;
    wchar_t host[256], path[2048];
    HINTERNET hSes = NULL, hCon = NULL, hReq = NULL;
    char *buf = NULL;
    DWORD cap = 0, total = 0;
    DWORD contentLen = 0;

    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath  = path; uc.dwUrlPathLength  = 2048;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return NULL;

    hSes = WinHttpOpenUser();
    if (!hSes) return NULL;
    WinHttpSetTimeouts(hSes, 30000, 30000, 60000, 60000);

    hCon = WinHttpConnect(hSes, host,
        uc.nScheme == INTERNET_SCHEME_HTTPS ? INTERNET_DEFAULT_HTTPS_PORT
                                            : INTERNET_DEFAULT_HTTP_PORT, 0);
    if (!hCon) goto fail;
    hReq = WinHttpOpenRequest(hCon, L"GET", path, NULL,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq) goto fail;
    HttpAllowRedirects(hReq);

    /* 登记请求句柄到调用方槽位，供 UI 线程关闭以中止下载 */
    if (pReqSlot)
        InterlockedExchangePointer((PVOID volatile*)pReqSlot, (PVOID)hReq);

    /* 允许 gzip/deflate 自动解压 */
    {
        DWORD flags = WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
        WinHttpSetOption(hReq, WINHTTP_OPTION_DECOMPRESSION, &flags, sizeof(flags));
    }

    if (!WinHttpSendRequest(hReq,
            extraHdrs ? extraHdrs : WINHTTP_NO_ADDITIONAL_HEADERS,
            extraHdrs ? (DWORD)-1L : 0,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) goto fail;
    if (!WinHttpReceiveResponse(hReq, NULL)) goto fail;

    {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            NULL, &status, &sz, NULL);
        if (info) { info->status = status; info->etag[0] = info->lastMod[0] = 0; }
        /* 304 走 fail 清理路径返回 NULL，调用方凭 info->status 识别“未变更” */
        if (status < 200 || status >= 300) goto fail;
        if (info) {   /* 成功响应：取回验证器供下次条件请求 */
            wchar_t hb[256];
            sz = sizeof(hb);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_ETAG, NULL,
                    hb, &sz, NULL))
                NarrowHdr(info->etag, (int)sizeof(info->etag), hb);
            sz = sizeof(hb);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_LAST_MODIFIED, NULL,
                    hb, &sz, NULL))
                NarrowHdr(info->lastMod, (int)sizeof(info->lastMod), hb);
        }
        sz = sizeof(contentLen);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
            NULL, &contentLen, &sz, NULL);
    }

    for (;;) {
        DWORD avail = 0, got = 0;
        if (!WinHttpQueryDataAvailable(hReq, &avail)) goto fail;
        if (avail == 0) break;
        if (total + avail + 1 > cap) {
            DWORD ncap = cap ? cap * 2 : 262144;
            char *nb;
            while (ncap < total + avail + 1) ncap *= 2;
            nb = (char*)realloc(buf, ncap);
            if (!nb) goto fail;
            buf = nb; cap = ncap;
        }
        if (!WinHttpReadData(hReq, buf + total, avail, &got)) goto fail;
        if (got == 0) break;
        total += got;
        if (progressMsg && contentLen > 0)
            PostMessageW(g_hwnd, progressMsg,
                (WPARAM)((unsigned __int64)total * 100 / contentLen),
                (LPARAM)(pProgGen ? *pProgGen : 0));
    }

    /* 成功：取回句柄自行关闭；若槽位已空说明被外部取消，数据不完整算失败。
     * WinHTTP 句柄必须从内层到外层释放（request → connect → session）。 */
    {
        HINTERNET own = pReqSlot
            ? (HINTERNET)InterlockedExchangePointer((PVOID volatile*)pReqSlot, NULL)
            : hReq;
        if (pReqSlot && !own) {        /* 被 UI 取消 */
            WinHttpCloseHandle(hCon);
            WinHttpCloseHandle(hSes);
            free(buf);
            return NULL;
        }
        WinHttpCloseHandle(own);      /* request */
        WinHttpCloseHandle(hCon);     /* connect */
        WinHttpCloseHandle(hSes);     /* session */
    }
    if (!buf) { buf = (char*)malloc(1); if (!buf) return NULL; buf[0] = 0; }
    else buf[total] = 0;
    *outLen = total;
    return buf;

fail:
    {
        HINTERNET own = pReqSlot
            ? (HINTERNET)InterlockedExchangePointer((PVOID volatile*)pReqSlot, NULL)
            : hReq;
        if (own) WinHttpCloseHandle(own);   /* 外部已关闭则跳过 */
    }
    if (hCon) WinHttpCloseHandle(hCon);
    if (hSes) WinHttpCloseHandle(hSes);
    free(buf);
    return NULL;
}

/* 普通下载（无条件请求、不回传响应信息）：音频/封面/搜索沿用此入口 */
static char* HttpFetch(const wchar_t *url, DWORD *outLen, UINT progressMsg,
                       void * volatile *pReqSlot, volatile long *pProgGen)
{
    return HttpFetchEx(url, outLen, progressMsg, pReqSlot, pProgGen, NULL, NULL);
}

/* ---- 断点续传辅助：手工做十进制转换，避免 printf 的 %I64 兼容问题 ---- */
static void U64ToW(unsigned __int64 v, wchar_t *out)
{
    wchar_t tmp[24];
    int n = 0, i;
    do { tmp[n++] = (wchar_t)(L'0' + (int)(v % 10)); v /= 10; } while (v);
    for (i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    out[n] = 0;
}

/* 取字符串里第一个连续数字（如 Content-Range: "bytes 1234-5678/9999"） */
static unsigned __int64 WFirstU64(const wchar_t *s)
{
    unsigned __int64 v = 0;
    while (*s && (*s < L'0' || *s > L'9')) s++;
    while (*s >= L'0' && *s <= L'9') { v = v * 10 + (unsigned)(*s - L'0'); s++; }
    return v;
}

/* ================= 流式下载：边下边写 + 断点续传 ================= */
/* 先写 <path>.part，下完再改名为 path：整集不进内存，100MB 播客也只占
 * 64KB 缓冲。中途断线/取消保留 .part，下次从已有字节数续传
 * （Range: bytes=N-）；服务端忽略 Range 返回 200 时自动从头重来。
 * pDiskError 置 1 表示写盘失败（换缓存目录重试可能成功）。
 * 进度消息 wParam=0..100，lParam=gen。返回 1=完成，0=失败/取消。 */
static int HttpDownloadFile(const wchar_t *url, const wchar_t *path,
                            UINT progressMsg, void * volatile *pReqSlot,
                            volatile long *pProgGen, int *pDiskError)
{
    wchar_t part[MAX_PATH + 8];
    wchar_t host[256], upath[2048];
    URL_COMPONENTS uc;
    char *buf;
    int attempt;

    if (pDiskError) *pDiskError = 0;
    swprintf(part, MAX_PATH + 8, L"%s.part", path);
    buf = (char*)malloc(DL_BUF_SIZE);
    if (!buf) return 0;

    for (attempt = 0; attempt < 2; attempt++) {
        HINTERNET hSes = NULL, hCon = NULL, hReq = NULL;
        FILE *f = NULL;
        unsigned __int64 offset = 0, written = 0, total = 0;
        DWORD contentLen = 0, status = 0;
        int ok = 0, diskErr = 0, restart = 0, canceled = 0;

        if (attempt == 0) {   /* 上次没下完的部分接着下 */
            WIN32_FILE_ATTRIBUTE_DATA fa;
            if (GetFileAttributesExW(part, GetFileExInfoStandard, &fa))
                offset = ((unsigned __int64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
        }

        ZeroMemory(&uc, sizeof(uc));
        uc.dwStructSize = sizeof(uc);
        uc.lpszHostName = host; uc.dwHostNameLength = 256;
        uc.lpszUrlPath  = upath; uc.dwUrlPathLength  = 2048;
        if (!WinHttpCrackUrl(url, 0, 0, &uc)) goto done;

        hSes = WinHttpOpenUser();
        if (!hSes) goto done;
        WinHttpSetTimeouts(hSes, 20000, 20000, 20000, 20000);
        hCon = WinHttpConnect(hSes, host,
            uc.nScheme == INTERNET_SCHEME_HTTPS ? INTERNET_DEFAULT_HTTPS_PORT
                                                : INTERNET_DEFAULT_HTTP_PORT, 0);
        if (!hCon) goto done;
        hReq = WinHttpOpenRequest(hCon, L"GET", upath, NULL,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
            uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
        if (!hReq) goto done;
        HttpAllowRedirects(hReq);
        if (pReqSlot)
            InterlockedExchangePointer((PVOID volatile*)pReqSlot, (PVOID)hReq);

        /* 不请求 gzip：音频按原始字节落盘，长度才能和 Content-Length 对上 */
        {
            wchar_t rng[96];
            const wchar_t *hdr = WINHTTP_NO_ADDITIONAL_HEADERS;
            DWORD hdrLen = 0;
            if (offset > 0) {
                wchar_t num[24];
                U64ToW(offset, num);
                swprintf(rng, 96, L"Range: bytes=%s-\r\n", num);
                hdr = rng;
                hdrLen = (DWORD)-1L;
            }
            if (!WinHttpSendRequest(hReq, hdr, hdrLen,
                    WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) goto done;
        }
        if (!WinHttpReceiveResponse(hReq, NULL)) goto done;

        {
            DWORD sz = sizeof(status);
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                NULL, &status, &sz, NULL);
        }
        if (status == 416) { restart = 1; goto done; }   /* 部分文件失效：整份重来 */
        if (status < 200 || status >= 300) goto done;

        if (status == 206 && offset > 0) {
            /* 校验区间起点，服务端给了别的区间就不能往尾部追加 */
            wchar_t cr[128];
            DWORD sz = sizeof(cr);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_RANGE, NULL,
                    cr, &sz, NULL) && WFirstU64(cr) != offset) {
                restart = 1;
                goto done;
            }
        } else if (status != 206 && offset > 0) {
            offset = 0;   /* 服务端忽略了 Range：从头写 */
        }

        {
            DWORD sz = sizeof(contentLen);
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                NULL, &contentLen, &sz, NULL);
        }
        total = offset + contentLen;

        f = _wfopen(part, offset > 0 ? L"ab" : L"wb");
        if (!f) { diskErr = 1; goto done; }

        for (;;) {
            DWORD avail = 0, got = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail)) break;
            if (avail == 0) { ok = 1; break; }
            if (avail > DL_BUF_SIZE) avail = DL_BUF_SIZE;
            if (!WinHttpReadData(hReq, buf, avail, &got)) break;
            if (got == 0) { ok = 1; break; }
            if (fwrite(buf, 1, got, f) != got) { diskErr = 1; break; }
            written += got;
            /* 进度消息：只有服务器给了 Content-Length 才能算真实百分比。
             * 没有 Content-Length（chunked）就不发——UI 靠 0% 占位提示"正在下载"。
             * 用户看到"无百分比 + 蓝色"就知道服务器没给长度，不是程序卡了 */
            if (progressMsg && total > 0) {
                int pct = (int)((offset + written) * 100 / total);
                if (pct > 100) pct = 100;
                PostMessageW(g_hwnd, progressMsg,
                    (WPARAM)pct,
                    (LPARAM)(pProgGen ? *pProgGen : 0));
            }
        }
        if (f) {
            if (fflush(f) != 0) diskErr = 1;
            if (fclose(f) != 0) diskErr = 1;
            f = NULL;
        }
        if (contentLen > 0 && written < contentLen) ok = 0;   /* 提前断流 */

done:
        if (f) fclose(f);
        if (hReq) {
            HINTERNET own = pReqSlot
                ? (HINTERNET)InterlockedExchangePointer((PVOID volatile*)pReqSlot, NULL)
                : hReq;
            if (pReqSlot && !own) canceled = 1;   /* UI 关掉了句柄：用户取消 */
            if (own) WinHttpCloseHandle(own);
        }
        if (hCon) WinHttpCloseHandle(hCon);
        if (hSes) WinHttpCloseHandle(hSes);

        if (restart) { DeleteFileW(part); continue; }
        if (ok && !diskErr && !canceled &&
            MoveFileExW(part, path, MOVEFILE_REPLACE_EXISTING)) {
            free(buf);
            return 1;
        }
        if (diskErr && pDiskError) *pDiskError = 1;
        free(buf);
        return 0;
    }
    free(buf);
    return 0;
}

/* ================= XML 解析 ================= */
/* 在 xml 中找 <tag ...>，tag 后必须是 > 空格 / 等边界 */
static const char* FindOpenTag(const char *xml, const char *tag)
{
    char needle[96];
    const char *p;
    snprintf(needle, sizeof(needle), "<%s", tag);
    p = xml;
    while ((p = strstr(p, needle)) != NULL) {
        char c = p[strlen(needle)];
        if (c == '>' || c == ' ' || c == '/' || c == '\t' || c == '\r' || c == '\n')
            return p;
        p += strlen(needle);
    }
    return NULL;
}

/* 提取 <tag>content</tag> 的原始内容（复制到新缓冲区） */
static char* XmlText(const char *xml, const char *tag)
{
    const char *open = FindOpenTag(xml, tag);
    const char *gt, *close;
    char closeTag[104];
    int len;
    char *buf;
    if (!open) return NULL;
    gt = strchr(open, '>');
    if (!gt) return NULL;
    gt++;
    snprintf(closeTag, sizeof(closeTag), "</%s", tag);
    close = strstr(gt, closeTag);
    if (!close || close <= gt) return NULL;
    len = (int)(close - gt);
    buf = (char*)malloc(len + 1);
    if (!buf) return NULL;
    memcpy(buf, gt, len);
    buf[len] = 0;
    return buf;
}

/* 提取标签属性值（在 [tagStart, tagEnd) 范围内） */
static char* XmlAttrRange(const char *tagStart, const char *tagEnd, const char *attr)
{
    char needle[80];
    const char *p, *q;
    char *buf;
    int len;
    snprintf(needle, sizeof(needle), "%s=\"", attr);
    p = tagStart;
    while ((p = strstr(p, needle)) != NULL && p < tagEnd) {
        p += strlen(needle);
        q = strchr(p, '"');
        if (!q || q > tagEnd) return NULL;
        len = (int)(q - p);
        buf = (char*)malloc(len + 1);
        if (buf) { memcpy(buf, p, len); buf[len] = 0; }
        return buf;
    }
    /* 单引号 */
    snprintf(needle, sizeof(needle), "%s='", attr);
    p = tagStart;
    while ((p = strstr(p, needle)) != NULL && p < tagEnd) {
        p += strlen(needle);
        q = strchr(p, '\'');
        if (!q || q > tagEnd) return NULL;
        len = (int)(q - p);
        buf = (char*)malloc(len + 1);
        if (buf) { memcpy(buf, p, len); buf[len] = 0; }
        return buf;
    }
    return NULL;
}

/* CDATA 解包 + 实体解码 + 去 HTML 标签，原地处理 */
static void CleanXmlText(char *s)
{
    char *dst;
    const char *src;
    size_t n;

    /* CDATA */
    if (strncmp(s, "<![CDATA[", 9) == 0) {
        size_t len = strlen(s);
        if (len >= 12 && strcmp(s + len - 3, "]]>") == 0) {
            memmove(s, s + 9, len - 12);
            s[len - 12] = 0;
        }
    }
    /* 去 HTML 标签 + 解码实体 */
    dst = s; src = s;
    while (*src) {
        if (*src == '<') {
            const char *gt = strchr(src, '>');
            if (gt) {
                /* <br> <p> </p> <div> </div> 转成换行 */
                size_t tagLen = (size_t)(gt - src);
                if (tagLen <= 6 &&
                    (strnicmp(src, "<br", 3) == 0 || strnicmp(src, "</br>", 5) == 0 ||
                     strnicmp(src, "<p>", 3) == 0 || strnicmp(src, "</p>", 4) == 0 ||
                     strnicmp(src, "<div>", 5) == 0 || strnicmp(src, "</div>", 6) == 0)) {
                    *dst++ = '\r'; *dst++ = '\n';
                }
                src = gt + 1; continue;
            }
        }
        if (*src == '&') {
            if (strncmp(src, "&lt;", 4) == 0)        { *dst++ = '<';  src += 4; continue; }
            if (strncmp(src, "&gt;", 4) == 0)        { *dst++ = '>';  src += 4; continue; }
            if (strncmp(src, "&amp;", 5) == 0)       { *dst++ = '&';  src += 5; continue; }
            if (strncmp(src, "&quot;", 6) == 0)      { *dst++ = '"';  src += 6; continue; }
            if (strncmp(src, "&apos;", 6) == 0)      { *dst++ = '\''; src += 6; continue; }
            if (strncmp(src, "&nbsp;", 6) == 0)      { *dst++ = ' ';  src += 6; continue; }
            if (strncmp(src, "&#", 2) == 0) {
                const char *semi = strchr(src, ';');
                long code = 0;
                if (semi && semi - src < 12) {
                    if (src[2] == 'x' || src[2] == 'X') code = strtol(src + 3, NULL, 16);
                    else code = strtol(src + 2, NULL, 10);
                    if (code > 0 && code < 0x110000) {
                        /* 简单转 UTF-8 */
                        if (code < 0x80) *dst++ = (char)code;
                        else if (code < 0x800) {
                            *dst++ = (char)(0xC0 | (code >> 6));
                            *dst++ = (char)(0x80 | (code & 0x3F));
                        } else if (code < 0x10000) {
                            *dst++ = (char)(0xE0 | (code >> 12));
                            *dst++ = (char)(0x80 | ((code >> 6) & 0x3F));
                            *dst++ = (char)(0x80 | (code & 0x3F));
                        } else {
                            *dst++ = (char)(0xF0 | (code >> 18));
                            *dst++ = (char)(0x80 | ((code >> 12) & 0x3F));
                            *dst++ = (char)(0x80 | ((code >> 6) & 0x3F));
                            *dst++ = (char)(0x80 | (code & 0x3F));
                        }
                        src = semi + 1;
                        continue;
                    }
                }
            }
        }
        *dst++ = *src++;
    }
    *dst = 0;

    /* 首尾空白 */
    src = s;
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') src++;
    if (src != s) memmove(s, src, strlen(src) + 1);
    n = strlen(s);
    while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r' || s[n-1] == '\n'))
        s[--n] = 0;
    /* \n -> \r\n（编辑框需要）。重新生成到新缓冲区再拷回太长，直接保留 \n 也可读，
       这里简单替换单个 \n 为 \r\n 需要扩容，交给调用方处理。 */
}

/* 把 UTF-8 文本中的 \n 转成 \r\n 并转为 wchar_t */
static wchar_t* U8ToWCrlf(const char *src)
{
    size_t extra = 0, i, len = strlen(src);
    char *tmp, *d;
    wchar_t *w;
    for (i = 0; i < len; i++)
        if (src[i] == '\n' && (i == 0 || src[i-1] != '\r')) extra++;
    tmp = (char*)malloc(len + extra + 1);
    if (!tmp) return NULL;
    d = tmp;
    for (i = 0; i < len; i++) {
        if (src[i] == '\n' && (i == 0 || src[i-1] != '\r')) *d++ = '\r';
        *d++ = src[i];
    }
    *d = 0;
    w = U8ToW(tmp);
    free(tmp);
    return w;
}

/* 取 RSS 频道文本 */
static wchar_t* GetXmlTextW(const char *xml, const char *tag, int crlf)
{
    char *raw = XmlText(xml, tag);
    wchar_t *w;
    if (!raw) return NULL;
    CleanXmlText(raw);
    w = crlf ? U8ToWCrlf(raw) : U8ToW(raw);
    free(raw);
    return w;
}

static int ParseDuration(const char *s)
{
    int h = 0, m = 0, sec = 0;
    if (!s || !*s) return 0;
    if (sscanf(s, "%d:%d:%d", &h, &m, &sec) == 3) return h*3600 + m*60 + sec;
    if (sscanf(s, "%d:%d", &m, &sec) == 2)         return m*60 + sec;
    return atoi(s);
}

/* RFC822（Tue, 03 Feb 2015 12:34:56 ...）/ ISO8601（2015-02-03T12:34:56...）
 * → 分钟数（year*12*31*24*60 近似），同时输出 "YYYY/MM/DD HH:MM" */
static long long ParseDate(const char *s, wchar_t *outText, int outN)
{
    static const char *months[] =
        { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };
    int year = 0, mon = 0, day = 0, hour = 0, min = 0, i;
    const char *mp = NULL;
    long long key;

    if (outText && outN > 0) outText[0] = 0;
    if (!s) return 0;

    /* ISO8601: 2015-02-03T12:34:56... / 2015-02-03 12:34
     * 先查长度再按下标取字符，避免短字符串越界读 */
    if (strlen(s) >= 10 && isdigit((unsigned char)s[0]) && s[4] == '-' && s[7] == '-') {
        year = atoi(s);
        mon  = atoi(s + 5);
        day  = atoi(s + 8);
        if (strlen(s) >= 16 && (s[10] == 'T' || s[10] == ' ')) {
            hour = atoi(s + 11);
            if (s[13] == ':') min = atoi(s + 14);
        }
    } else {
        for (i = 0; i < 12; i++) {
            const char *hit = strstr(s, months[i]);
            if (hit) { mp = hit; mon = i + 1; break; }
        }
        if (mp) {
            const char *p;
            /* 年份：月份之后第一个 4 位数 */
            for (p = mp + 3; *p; p++) {
                if (isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]) &&
                    isdigit((unsigned char)p[2]) && isdigit((unsigned char)p[3])) {
                    year = (p[0]-'0')*1000 + (p[1]-'0')*100 + (p[2]-'0')*10 + (p[3]-'0');
                    break;
                }
            }
            /* 时分：年份之后形如 "HH:MM" */
            for (p = mp + 3; *p; p++) {
                if (isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]) &&
                    p[2] == ':' && isdigit((unsigned char)p[3]) && isdigit((unsigned char)p[4])) {
                    int h = (p[0]-'0')*10 + (p[1]-'0');
                    int m = (p[3]-'0')*10 + (p[4]-'0');
                    if (h >= 0 && h < 24 && m >= 0 && m < 60) { hour = h; min = m; }
                    break;
                }
            }
            /* 日：月份之前最后一个 1~2 位数 */
            for (p = mp - 1; p >= s; p--) {
                if (isdigit((unsigned char)p[0])) {
                    int d = *p - '0';
                    if (p > s && isdigit((unsigned char)p[-1])) { d += (p[-1]-'0')*10; }
                    day = d;
                    break;
                }
            }
        }
    }

    if (year >= 1900 && mon >= 1 && mon <= 12 && day >= 1 && day <= 31) {
        if (outText) swprintf(outText, outN, L"%04d/%02d/%02d %02d:%02d", year, mon, day, hour, min);
        /* 分钟级排序键：年月日时分压进一个 long long，比较即排序 */
        key = (long long)year * 100000000LL + (long long)mon * 1000000LL
            + (long long)day * 10000LL + (long long)hour * 100LL + min;
        return key;
    }
    return 0;
}

/* ---------- JSON Feed（jsonfeed.org）最小解析 ----------
 * 不引第三方库：字符串感知的扫描器，只取需要的字段。
 * 输入缓冲保证 NUL 结尾，字符串扫描以引号为准。 */

/* 跳过 JSON 字符串（p 指向开引号），返回闭引号之后的位置 */
static const char* JsonSkipString(const char *p)
{
    for (p++; *p && *p != '"'; p++)
        if (*p == '\\' && p[1]) p++;
    return *p ? p + 1 : p;
}

/* 跳过任意 JSON 值（对象/数组按自身括号配对，字符串感知），返回值后第一个字符 */
static const char* JsonSkipValue(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == '"') return JsonSkipString(p);
    if (*p == '{' || *p == '[') {
        char open = *p, close = (*p == '{') ? '}' : ']';
        int depth = 0;
        for (; *p; p++) {
            if (*p == '"') { p = JsonSkipString(p) - 1; continue; }
            if (*p == open) depth++;
            else if (*p == close) { depth--; if (depth == 0) return p + 1; }
        }
        return p;
    }
    /* 数字 / true / false / null */
    while (*p && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    return p;
}

/* 只在当前 JSON 对象的成员中查找 key；跳过完整的嵌套值，
 * 避免扩展字段、attachments 或单集的同名成员覆盖当前对象的字段。 */
static const char* JsonFindKey(const char *begin, const char *end, const char *key)
{
    const char *p = begin;
    size_t klen = strlen(key);
    /* 网络字幕/章节文件可能带 UTF-8 BOM。 */
    if (end - p >= 3 && (unsigned char)p[0] == 0xEF &&
        (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3;
    while (p < end && isspace((unsigned char)*p)) p++;
    if (p >= end || *p++ != '{') return NULL;
    while (p < end) {
        const char *name, *after, *v;
        while (p < end && isspace((unsigned char)*p)) p++;
        if (p >= end || *p != '"') return NULL;
        name = p + 1;
        after = JsonSkipString(p);
        if (after > end || after <= name || after[-1] != '"') return NULL;
        p = after;
        while (p < end && isspace((unsigned char)*p)) p++;
        if (p >= end || *p++ != ':') return NULL;
        while (p < end && isspace((unsigned char)*p)) p++;
        if (p >= end) return NULL;
        v = p;
        p = JsonSkipValue(v);
        if (p <= v || p > end) return NULL;
        if ((size_t)(after - name - 1) == klen && memcmp(name, key, klen) == 0)
            return v;
        while (p < end && isspace((unsigned char)*p)) p++;
        if (p >= end || *p++ != ',') return NULL;
    }
    return NULL;
}

/* 解析 v 处的 JSON 字符串为 malloc 的 UTF-8（调用方 free）；非字符串返回 NULL。
 * 处理 \" \\ \/ \b \f \n \r \t 与 \uXXXX（含代理对） */
static char* JsonGetString(const char *v)
{
    char *out, *d;
    const char *p, *end;
    size_t cap;
    if (!v || *v != '"') return NULL;
    end = JsonSkipString(v);             /* 先定位闭引号，按原串长度分配 */
    cap = (size_t)(end - v) + 1;
    if (cap < 2) cap = 2;
    out = (char*)malloc(cap);            /* 解码只会变短，此上界必够 */
    if (!out) return NULL;
    d = out;
    p = v + 1;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'b': *d++ = '\b'; break;
            case 'f': *d++ = '\f'; break;
            case 'n': *d++ = '\n'; break;
            case 'r': *d++ = '\r'; break;
            case 't': *d++ = '\t'; break;
            case 'u': {
                unsigned cp = 0; int i, ok = 1;
                for (i = 1; i <= 4; i++) {
                    char h = p[i];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                    else { ok = 0; break; }
                }
                if (!ok) { *d++ = '?'; break; }
                p += 4;
                /* 代理对：高代理后紧跟 \uDC00..\uDFFF 低代理 */
                if (cp >= 0xD800 && cp <= 0xDBFF && p[1] == '\\' && p[2] == 'u') {
                    unsigned lo = 0; int ok2 = 1;
                    for (i = 3; i <= 6; i++) {
                        char h = p[i];
                        lo <<= 4;
                        if (h >= '0' && h <= '9') lo |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') lo |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') lo |= (unsigned)(h - 'A' + 10);
                        else { ok2 = 0; break; }
                    }
                    if (ok2 && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000u + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    }
                }
                /* 码点编码为 UTF-8 */
                if (cp < 0x80) *d++ = (char)cp;
                else if (cp < 0x800) {
                    *d++ = (char)(0xC0 | (cp >> 6));
                    *d++ = (char)(0x80 | (cp & 0x3F));
                } else if (cp < 0x10000) {
                    *d++ = (char)(0xE0 | (cp >> 12));
                    *d++ = (char)(0x80 | ((cp >> 6) & 0x3F));
                    *d++ = (char)(0x80 | (cp & 0x3F));
                } else {
                    *d++ = (char)(0xF0 | (cp >> 18));
                    *d++ = (char)(0x80 | ((cp >> 12) & 0x3F));
                    *d++ = (char)(0x80 | ((cp >> 6) & 0x3F));
                    *d++ = (char)(0x80 | (cp & 0x3F));
                }
                break;
            }
            default: *d++ = *p; break;   /* \" \\ \/ 直接输出字符本体 */
            }
            p++;
        } else {
            *d++ = *p++;
        }
    }
    *d = 0;
    return out;
}

/* 按 key 取字符串并转宽字符；空串视为缺失（返回 NULL），便于回退链 */
static wchar_t* JsonGetTextW(const char *begin, const char *end,
                             const char *key, int crlf)
{
    const char *v = JsonFindKey(begin, end, key);
    char *raw;
    wchar_t *w;
    if (!v) return NULL;
    raw = JsonGetString(v);
    if (!raw) return NULL;
    w = crlf ? U8ToWCrlf(raw) : U8ToW(raw);
    free(raw);
    if (w && !*w) { free(w); return NULL; }
    return w;
}

/* 按 key 取字符串原样（UTF-8 char*，给 imageUrl 这类不转宽的字段用） */
static char* JsonGetStrDup(const char *begin, const char *end, const char *key)
{
    const char *v = JsonFindKey(begin, end, key);
    return v ? JsonGetString(v) : NULL;
}

/* 按 key 取数值；found 可为 NULL */
static long long JsonGetNumber(const char *begin, const char *end,
                               const char *key, int *found)
{
    const char *v = JsonFindKey(begin, end, key);
    if (!v || (!isdigit((unsigned char)*v) && *v != '-')) {
        if (found) *found = 0;
        return 0;
    }
    if (found) *found = 1;
    return atoll(v);
}

/* 按 key 取浮点数（Podcasting 2.0 chapters startTime 是秒的浮点） */
static double JsonGetNumberDouble(const char *begin, const char *end,
                                  const char *key, int *found)
{
    const char *v = JsonFindKey(begin, end, key);
    if (!v) { if (found) *found = 0; return 0.0; }
    /* 跳过负号 */
    const char *num = v;
    if (*v == '-') v++;
    if (!isdigit((unsigned char)*v) && *v != '.') {
        if (found) *found = 0;
        return 0.0;
    }
    if (found) *found = 1;
    return atof(num);
}
static wchar_t* JsonAuthorName(const char *begin, const char *end)
{
    const char *v = JsonFindKey(begin, end, "authors");
    if (!v) v = JsonFindKey(begin, end, "author");
    if (!v) return NULL;
    if (*v == '{') return JsonGetTextW(v, JsonSkipValue(v), "name", 0);
    if (*v == '[') {
        const char *aEnd = JsonSkipValue(v);
        const char *p = v + 1;
        while (p < aEnd) {
            const char *next;
            wchar_t *name;
            while (p < aEnd && isspace((unsigned char)*p)) p++;
            if (p >= aEnd || *p == ']') break;
            next = JsonSkipValue(p);
            if (next <= p || next > aEnd) break;
            name = JsonGetTextW(p, next, "name", 0);
            if (name) return name;
            p = next;
            while (p < aEnd && isspace((unsigned char)*p)) p++;
            if (p >= aEnd || *p++ != ',') break;
        }
    }
    return NULL;
}

/* JSON Feed 解析（pod 已由 ParseFeed 清零）。结构同 RSS 路径：
 * 无音频 attachment 的单集跳过；title 缺失回退占位文案 */
static int ParseJsonFeed(const char *json, Podcast *pod)
{
    const char *jend = json + strlen(json);
    const char *itemsV, *itemsEnd, *p;

    /* 对象成员的顺序不固定：在整份根对象中查找频道信息。 */
    itemsV = JsonFindKey(json, jend, "items");
    {
        pod->title = JsonGetTextW(json, jend, "title", 0);
        pod->desc  = JsonGetTextW(json, jend, "description", 1);
        pod->author = JsonAuthorName(json, jend);
        pod->lang  = JsonGetTextW(json, jend, "language", 0);
        pod->link  = JsonGetTextW(json, jend, "home_page_url", 0);
        pod->imageUrl = JsonGetStrDup(json, jend, "icon");
        if (!pod->imageUrl) pod->imageUrl = JsonGetStrDup(json, jend, "favicon");
    }
    if (!pod->title) pod->title = _wcsdup(tr(TR_UNTITLED));
    if (!pod->desc)  pod->desc  = _wcsdup(L"");

    if (!itemsV || *itemsV != '[') return 0;
    itemsEnd = JsonSkipValue(itemsV);

    /* 遍历 items 数组中的每个对象 */
    p = itemsV + 1;
    while (p < itemsEnd) {
        const char *objEnd, *attV;
        char *encUrl = NULL;
        const char *encObj = NULL, *encEnd = NULL;
        Episode *e;

        while (p < itemsEnd && *p != '{' && *p != ']') p++;
        if (p >= itemsEnd || *p == ']') break;
        objEnd = JsonSkipValue(p);
        if (objEnd <= p) break;

        /* enclosure：attachments 里优先音频 mime，否则第一个 attachment */
        attV = JsonFindKey(p, objEnd, "attachments");
        if (attV && *attV == '[') {
            const char *ap = attV + 1, *attEnd = JsonSkipValue(attV);
            char *firstUrl = NULL;
            const char *firstObj = NULL, *firstEnd = NULL;
            while (ap < attEnd) {
                const char *aEnd;
                while (ap < attEnd && *ap != '{' && *ap != ']') ap++;
                if (ap >= attEnd || *ap == ']') break;
                aEnd = JsonSkipValue(ap);
                if (aEnd <= ap) break;
                {
                    char *u = JsonGetStrDup(ap, aEnd, "url");
                    if (u) {
                        char *mt = JsonGetStrDup(ap, aEnd, "mime_type");
                        int isAudio = (mt && strstr(mt, "audio")) ? 1 : 0;
                        free(mt);
                        if (isAudio) {
                            encUrl = u; encObj = ap; encEnd = aEnd; break;
                        }
                        if (!firstUrl) {
                            firstUrl = u; firstObj = ap; firstEnd = aEnd;
                        } else free(u);
                    }
                }
                ap = aEnd;
            }
            if (!encUrl) {
                encUrl = firstUrl; firstUrl = NULL;
                encObj = firstObj; encEnd = firstEnd;
            }
            free(firstUrl);
        }

        if (encUrl && pod->epCount < 10000) {
            char *d;
            if (pod->epCount >= pod->epCap) {
                /* 与 RSS 路径同理：realloc 用临时变量，失败不丢原指针 */
                Episode *ne;
                pod->epCap = pod->epCap ? pod->epCap * 2 : 32;
                ne = (Episode*)realloc(pod->eps, pod->epCap * sizeof(Episode));
                if (!ne) { free(encUrl); return 0; }
                pod->eps = ne;
            }
            e = &pod->eps[pod->epCount];
            memset(e, 0, sizeof(*e));
            e->origIdx = pod->epCount;
            e->title = JsonGetTextW(p, objEnd, "title", 0);
            if (!e->title) e->title = _wcsdup(tr(TR_UNTITLED));
            e->desc = JsonGetTextW(p, objEnd, "content_html", 1);
            if (!e->desc) e->desc = JsonGetTextW(p, objEnd, "content_text", 1);
            if (!e->desc) e->desc = JsonGetTextW(p, objEnd, "summary", 1);
            if (!e->desc) e->desc = _wcsdup(L"");
            e->author = JsonAuthorName(p, objEnd);
            e->url = U8ToW(encUrl);
            if (!e->url) {
                free(e->title); free(e->desc); free(e->author);
                free(encUrl);
                p = objEnd;
                continue;
            }
            {
                int found = 0;
                /* JSON Feed 的时长属于选中的 attachment，而非其它附件。
                 * 保留旧的单集级 duration_in_seconds 字段作为回退。 */
                long long dur = encObj ? JsonGetNumber(encObj, encEnd, "duration_in_seconds", &found) : 0;
                if (!found || dur <= 0 || dur >= 7 * 24 * 3600)
                    dur = JsonGetNumber(p, objEnd, "duration_in_seconds", &found);
                if (found && dur > 0 && dur < 7 * 24 * 3600)
                    e->durationSec = (int)dur;
            }
            /* JSON Feed podcast namespace：transcript 和 chapters 各自处理 */
            {
                const char *trV = JsonFindKey(p, objEnd, "transcript");
                if (trV) {
                    if (*trV == '"') {
                        e->transcriptUrl = JsonGetStrDup(p, objEnd, "transcript");
                    } else if (*trV == '{') {
                        e->transcriptUrl = JsonGetStrDup(trV, JsonSkipValue(trV), "url");
                    }
                }
            }
            {
                const char *chV = JsonFindKey(p, objEnd, "chapters");
                if (chV) {
                    if (*chV == '"') {
                        e->chaptersUrl = JsonGetStrDup(p, objEnd, "chapters");
                    } else if (*chV == '{') {
                        e->chaptersUrl = JsonGetStrDup(chV, JsonSkipValue(chV), "url");
                    }
                }
            }
            /* 发布日期：date_published（RFC3339），date_modified 兜底 */
            d = JsonGetStrDup(p, objEnd, "date_published");
            if (!d) d = JsonGetStrDup(p, objEnd, "date_modified");
            if (d) {
                e->dateKey = ParseDate(d, e->dateText, 24);
                free(d);
            }
            pod->epCount++;
            free(encUrl);
        } else {
            free(encUrl);
        }
        p = objEnd;
    }
    return pod->epCount > 0;
}

/* 解析 RSS / JSON Feed，填充 Podcast */
static int ParseFeed(const char *xml, Podcast *pod)
{
    const char *chanEnd, *item;

    memset(pod, 0, sizeof(*pod));

    /* JSON Feed：首个非空白字符是 { 就走 JSON 解析 */
    {
        const char *p = xml;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == '{') return ParseJsonFeed(p, pod);
    }

    /* 频道信息：只取第一个 <item> 之前的部分，避免拿到单集标题 */
    item = FindOpenTag(xml, "item");
    chanEnd = item ? item : xml + strlen(xml);
    {
        size_t clen = (size_t)(chanEnd - xml);
        char *head = (char*)malloc(clen + 1);
        if (!head) return 0;
        memcpy(head, xml, clen); head[clen] = 0;
        pod->title = GetXmlTextW(head, "title", 0);
        if (!pod->title) pod->title = GetXmlTextW(head, "itunes:name", 0);
        pod->desc = GetXmlTextW(head, "description", 1);
        if (!pod->desc) pod->desc = GetXmlTextW(head, "itunes:summary", 1);
        pod->author = GetXmlTextW(head, "itunes:author", 0);
        pod->lang = GetXmlTextW(head, "language", 0);
        pod->link = GetXmlTextW(head, "link", 0);
        pod->copyright = GetXmlTextW(head, "copyright", 0);

        /* 封面图：itunes:image 属性 或 image/url 子节点 */
        {
            const char *im = strstr(head, "<itunes:image");
            if (im) {
                const char *gt = strchr(im, '>');
                if (gt) pod->imageUrl = XmlAttrRange(im, gt + 1, "href");
            }
            if (!pod->imageUrl) {
                char *u = XmlText(head, "url");
                if (u) { pod->imageUrl = u; }
            }
            if (pod->imageUrl) CleanXmlText(pod->imageUrl);
        }
        free(head);
    }
    if (!pod->title) pod->title = _wcsdup(tr(TR_UNTITLED));
    if (!pod->desc)  pod->desc  = _wcsdup(L"");

    /* 遍历 <item> */
    while (item) {
        const char *itemEnd = strstr(item, "</item>");
        const char *enc, *encClose;
        char *seg;
        size_t segLen;
        Episode *e;
        char *encUrl = NULL;
        char *e_transUrl = NULL;
        char *e_chaptersUrl = NULL;

        if (!itemEnd) break;
        segLen = (size_t)(itemEnd - item) + 7;
        seg = (char*)malloc(segLen + 1);
        if (!seg) break;
        memcpy(seg, item, segLen); seg[segLen] = 0;

        /* enclosure url */
        enc = strstr(seg, "<enclosure");
        if (enc) {
            encClose = strchr(enc, '>');
            if (encClose) encUrl = XmlAttrRange(enc, encClose + 1, "url");
        }
        if (!encUrl) {  /* 部分 Atom 风格 */
            enc = strstr(seg, "<media:content");
            if (enc) {
                encClose = strchr(enc, '>');
                if (encClose) encUrl = XmlAttrRange(enc, encClose + 1, "url");
            }
        }

        /* podcast:transcript：字幕文件地址（VTT/SRT），与 enclosure 同级 */
        {
            const char *tr = strstr(seg, "<podcast:transcript");
            if (tr) {
                const char *trClose = strchr(tr, '>');
                if (trClose) {
                    e_transUrl = XmlAttrRange(tr, trClose + 1, "url");
                    /* 部分 feed 把地址写在标签文本里而非 url 属性 */
                    if (!e_transUrl) {
                        const char *te = strstr(trClose, "</podcast:transcript>");
                        if (te) {
                            int len = (int)(te - (trClose + 1));
                            e_transUrl = (char*)malloc(len + 1);
                            if (e_transUrl) { memcpy(e_transUrl, trClose + 1, len); e_transUrl[len] = 0; }
                        }
                    }
                }
            }
        }

        /* podcast:chapters：章节 JSON 地址（Podcasting 2.0） */
        {
            const char *ch = strstr(seg, "<podcast:chapters");
            if (ch) {
                const char *chClose = strchr(ch, '>');
                if (chClose) {
                    e_chaptersUrl = XmlAttrRange(ch, chClose + 1, "url");
                }
            }
        }

        if (encUrl && pod->epCount < 10000) {
            char *d;
            if (pod->epCount >= pod->epCap) {
                /* realloc 必须用临时变量接收：失败会丢原指针，
                 * 且 eps 变 NULL 后 FreePodcast 按 epCount 访问会崩 */
                Episode *ne;
                pod->epCap = pod->epCap ? pod->epCap * 2 : 32;
                ne = (Episode*)realloc(pod->eps, pod->epCap * sizeof(Episode));
                if (!ne) { free(encUrl); free(e_transUrl); free(e_chaptersUrl); free(seg); return 0; }
                pod->eps = ne;
            }
            e = &pod->eps[pod->epCount];
            memset(e, 0, sizeof(*e));
            e->origIdx = pod->epCount;
            e->title = GetXmlTextW(seg, "title", 0);
            if (!e->title) e->title = _wcsdup(tr(TR_UNTITLED));
            e->desc = GetXmlTextW(seg, "description", 1);
            if (!e->desc) e->desc = GetXmlTextW(seg, "itunes:summary", 1);
            if (!e->desc) e->desc = GetXmlTextW(seg, "content:encoded", 1);
            if (!e->desc) e->desc = _wcsdup(L"");
            e->author = GetXmlTextW(seg, "itunes:author", 0);
            CleanXmlText(encUrl); /* 先解码 XML 转义（如 &amp; -> &），再转宽字符 */
            e->url = U8ToW(encUrl);
            if (!e->url) {
                /* 槽位复用前释放已 dup 的字段，防止泄漏 */
                free(e->title); free(e->desc); free(e->author);
                free(encUrl); free(e_transUrl); free(e_chaptersUrl); free(seg);
                item = FindOpenTag(itemEnd, "item");
                continue;
            }
            if (e_transUrl) { CleanXmlText(e_transUrl); e->transcriptUrl = e_transUrl; e_transUrl = NULL; }
            if (e_chaptersUrl) { CleanXmlText(e_chaptersUrl); e->chaptersUrl = e_chaptersUrl; e_chaptersUrl = NULL; }
            d = XmlText(seg, "itunes:duration");
            if (!d) d = XmlText(seg, "duration");
            if (d) { e->durationSec = ParseDuration(d); free(d); }
            /* 发布日期：RSS pubDate，Atom published/updated 兜底 */
            d = XmlText(seg, "pubDate");
            if (!d) d = XmlText(seg, "published");
            if (!d) d = XmlText(seg, "updated");
            if (!d) d = XmlText(seg, "date");
            if (d) {
                CleanXmlText(d);
                e->dateKey = ParseDate(d, e->dateText, 24);
                free(d);
            }
            pod->epCount++;
            free(encUrl);
        } else {
            free(encUrl);     /* 超过 10000 集上限时同样要释放 */
            free(e_transUrl); free(e_chaptersUrl); /* 没用到的地址也释放 */
        }
        free(seg);
        item = FindOpenTag(itemEnd, "item");
    }
    return pod->epCount > 0;
}

/* ================= 缓存 ================= */
/* 默认缓存目录：%TEMP%\LiteTune（末尾不带反斜杠） */
static void DefaultCacheDir(wchar_t *out, int outMax)
{
    wchar_t tmp[MAX_PATH];
    if (GetTempPathW(MAX_PATH, tmp) > 0) {
        swprintf(out, outMax, L"%sLiteTune", tmp);
    } else {
        ExeDir(out, outMax);
        wcscat_s(out, outMax, L"cache");
    }
}

/* 返回当前缓存目录（末尾带反斜杠）。
 * 用户手动选择过则用 g_cacheDir，否则默认 %TEMP%\LiteTune\ */
static void CacheDir(wchar_t *out, int outMax)
{
    if (g_cacheDir[0]) {
        wcsncpy(out, g_cacheDir, outMax - 1);
        out[outMax - 1] = 0;
    } else {
        DefaultCacheDir(out, outMax);
    }
    int len = (int)wcslen(out);
    if (len > 0 && out[len - 1] != L'\\' && len < outMax - 1) {
        out[len] = L'\\'; out[len + 1] = 0;
    }
}

/* ===== 播客音频子目录：cache\podcasts\ =====
 * 与订阅/字幕/封面等杂项分离；电台录音在 cache\radio_rec\。
 * 末尾带反斜杠，顺带确保目录存在。 */
static void PodcastAudioDir(wchar_t *out, int outMax)
{
    wchar_t dir[MAX_PATH];
    CacheDir(dir, MAX_PATH);
    swprintf(out, outMax, L"%spodcasts\\", dir);
    CreateDirectoryW(out, NULL);
}

/* 在缓存目录根部写一份中英双语说明，告诉用户整个 cache 可安全删除 */
static void WriteCacheReadme(void)
{
    static const char *kReadme = "\xEF\xBB\xBF"   /* UTF-8 BOM：记事本正确识别中文 */
        "LiteTune 缓存目录说明（可以整个删除）\r\n"
        "\r\n"
        "这个文件夹只存放可重新生成的数据，删除它不会影响你收藏的播客与电台，\r\n"
        "只会清掉：\r\n"
        "  - podcasts\\   已缓存的播客剧集音频（联网可重新下载）\r\n"
        "  - radio_rec\\  你录制的电台音频（删了就没了，请先备份！）\r\n"
        "  - 字幕、章节、封面、订阅 XML、电台历史等缓存文件（联网可重新获取）\r\n"
        "\r\n"
        "想彻底清理：退出程序后直接删除整个文件夹即可。\r\n"
        "注意：radio_rec 里的录音是唯一无法重新获得的内容。\r\n"
        "\r\n"
        "------------------------------------------------------------\r\n"
        "\r\n"
        "LiteTune cache folder - safe to delete entirely\r\n"
        "\r\n"
        "This folder contains only regenerable data. Deleting it will NOT affect\r\n"
        "your subscribed podcasts or radio stations. It only removes:\r\n"
        "  - podcasts\\   cached podcast episode audio (re-downloadable)\r\n"
        "  - radio_rec\\  your radio recordings (NOT recoverable - back them up!)\r\n"
        "  - subtitle, chapter, cover, feed XML and radio history caches\r\n"
        "\r\n"
        "To clean up: close the app and delete this whole folder.\r\n"
        "Note: recordings under radio_rec are the only content that cannot be re-created.\r\n";
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    HANDLE h;
    DWORD w;
    CacheDir(dir, MAX_PATH);
    swprintf(path, MAX_PATH, L"%sREADME.txt", dir);
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) return;
    h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    WriteFile(h, kReadme, (DWORD)strlen(kReadme), &w, NULL);
    CloseHandle(h);
}

/* ===== 选择缓存目录：系统文件夹选择器 + 「恢复默认目录」按钮 =====
 * SHBrowseForFolder 不能加自定义按钮，这里用 Vista+ 的 IFileDialog：
 * 额外按钮点击后把选择器直接定位到默认目录，用户确认即可切回默认。 */
static const GUID kGuidIUnknown = {0,0,0,{0xC0,0,0,0,0,0,0,0x46}};
static const GUID kGuidIFileDialog = {0x42f85136,0xdb7e,0x439c,
    {0x85,0xf1,0xe4,0x07,0x5d,0x13,0x5f,0xc8}};
static const GUID kGuidIFileDialogEvents = {0x973510db,0x7d7f,0x452b,
    {0x89,0x75,0x74,0xa8,0x58,0x28,0xd3,0x54}};
static const GUID kGuidIFileDialogCustomize = {0xe6fdd21a,0x163f,0x4975,
    {0x9c,0x8c,0xa6,0x9f,0x1b,0xa3,0x70,0x34}};
static const GUID kGuidIFileDialogControlEvents = {0x36116642,0xd713,0x4b97,
    {0x9b,0x83,0x74,0x84,0xa9,0xd0,0x04,0x33}};
static const GUID kGuidIShellItem = {0x43826d1e,0xe718,0x42ee,
    {0xbc,0x55,0xa1,0xe2,0x61,0xc3,0x7b,0xfe}};
static const GUID kClsidFileOpenDialog = {0xdc1c5a9c,0xe88a,0x4dde,
    {0xa5,0xa1,0x60,0xf8,0x2a,0x20,0xae,0xf7}};

typedef struct { const IFileDialogEventsVtbl *lpVtbl; } DirEvtSink;
typedef struct { const IFileDialogControlEventsVtbl *lpVtbl; } DirCtlSink;
static DirEvtSink g_dirEvt;
static DirCtlSink g_dirCtl;
static IFileDialog *g_dirDlg = NULL;

static HRESULT STDMETHODCALLTYPE DirCtl_QueryInterface(IFileDialogControlEvents *s,
                                                       REFIID riid, void **ppv)
{
    (void)s;
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &kGuidIUnknown) ||
        IsEqualIID(riid, &kGuidIFileDialogControlEvents)) {
        *ppv = &g_dirCtl;
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE DirCtl_AddRef(IFileDialogControlEvents *s) { (void)s; return 2; }
static ULONG STDMETHODCALLTYPE DirCtl_Release(IFileDialogControlEvents *s) { (void)s; return 1; }
static HRESULT STDMETHODCALLTYPE DirCtl_OnItemSelected(IFileDialogControlEvents *s,
    IFileDialogCustomize *c, DWORD id, DWORD item)
{ (void)s; (void)c; (void)id; (void)item; return S_OK; }
static HRESULT STDMETHODCALLTYPE DirCtl_OnButtonClicked(IFileDialogControlEvents *s,
    IFileDialogCustomize *c, DWORD id)
{
    wchar_t def[MAX_PATH];
    IShellItem *item = NULL;
    (void)s; (void)c;
    if (id != 1001) return S_OK;
    DefaultCacheDir(def, MAX_PATH);
    CreateDirectoryW(def, NULL);   /* 默认目录可能还没建 */
    if (SUCCEEDED(SHCreateItemFromParsingName(def, NULL, &kGuidIShellItem,
                                              (void**)&item)) && item) {
        if (g_dirDlg) g_dirDlg->lpVtbl->SetFolder(g_dirDlg, item);
        item->lpVtbl->Release(item);
    }
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE DirCtl_OnCheckButtonToggled(IFileDialogControlEvents *s,
    IFileDialogCustomize *c, DWORD id, WINBOOL on)
{ (void)s; (void)c; (void)id; (void)on; return S_OK; }
static HRESULT STDMETHODCALLTYPE DirCtl_OnControlActivating(IFileDialogControlEvents *s,
    IFileDialogCustomize *c, DWORD id)
{ (void)s; (void)c; (void)id; return S_OK; }

static const IFileDialogControlEventsVtbl g_dirCtlVtbl = {
    DirCtl_QueryInterface, DirCtl_AddRef, DirCtl_Release,
    DirCtl_OnItemSelected, DirCtl_OnButtonClicked,
    DirCtl_OnCheckButtonToggled, DirCtl_OnControlActivating
};

static HRESULT STDMETHODCALLTYPE DirEvt_QueryInterface(IFileDialogEvents *s,
                                                       REFIID riid, void **ppv)
{
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &kGuidIUnknown) || IsEqualIID(riid, &kGuidIFileDialogEvents))
        *ppv = s;
    else if (IsEqualIID(riid, &kGuidIFileDialogControlEvents))
        *ppv = &g_dirCtl;
    else { *ppv = NULL; return E_NOINTERFACE; }
    return S_OK;
}
static ULONG STDMETHODCALLTYPE DirEvt_AddRef(IFileDialogEvents *s) { (void)s; return 2; }
static ULONG STDMETHODCALLTYPE DirEvt_Release(IFileDialogEvents *s) { (void)s; return 1; }
static HRESULT STDMETHODCALLTYPE DirEvt_OnFileOk(IFileDialogEvents *s, IFileDialog *d)
{ (void)s; (void)d; return S_OK; }
static HRESULT STDMETHODCALLTYPE DirEvt_OnFolderChanging(IFileDialogEvents *s,
    IFileDialog *d, IShellItem *i)
{ (void)s; (void)d; (void)i; return S_OK; }
static HRESULT STDMETHODCALLTYPE DirEvt_OnFolderChange(IFileDialogEvents *s, IFileDialog *d)
{ (void)s; (void)d; return S_OK; }
static HRESULT STDMETHODCALLTYPE DirEvt_OnSelectionChange(IFileDialogEvents *s, IFileDialog *d)
{ (void)s; (void)d; return S_OK; }
static HRESULT STDMETHODCALLTYPE DirEvt_OnShareViolation(IFileDialogEvents *s,
    IFileDialog *d, IShellItem *i, FDE_SHAREVIOLATION_RESPONSE *r)
{ (void)s; (void)d; (void)i; (void)r; return S_OK; }
static HRESULT STDMETHODCALLTYPE DirEvt_OnTypeChange(IFileDialogEvents *s, IFileDialog *d)
{ (void)s; (void)d; return S_OK; }
static HRESULT STDMETHODCALLTYPE DirEvt_OnOverwrite(IFileDialogEvents *s,
    IFileDialog *d, IShellItem *i, FDE_OVERWRITE_RESPONSE *r)
{ (void)s; (void)d; (void)i; (void)r; return S_OK; }

static const IFileDialogEventsVtbl g_dirEvtVtbl = {
    DirEvt_QueryInterface, DirEvt_AddRef, DirEvt_Release,
    DirEvt_OnFileOk, DirEvt_OnFolderChanging, DirEvt_OnFolderChange,
    DirEvt_OnSelectionChange, DirEvt_OnShareViolation,
    DirEvt_OnTypeChange, DirEvt_OnOverwrite
};

/* 成功返回 1 并把所选目录写进 out（不含末尾反斜杠） */
static int BrowseCacheDir(HWND owner, wchar_t *out, int outMax)
{
    IFileDialog *dlg = NULL;
    IFileDialogCustomize *cust = NULL;
    IShellItem *item = NULL;
    FILEOPENDIALOGOPTIONS opts = 0;
    wchar_t cur[MAX_PATH];
    DWORD cookie = 0;
    int ok = 0;

    out[0] = 0;
    if (FAILED(CoCreateInstance(&kClsidFileOpenDialog, NULL, CLSCTX_INPROC_SERVER,
                                &kGuidIFileDialog, (void**)&dlg)) || !dlg)
        return 0;

    if (SUCCEEDED(dlg->lpVtbl->GetOptions(dlg, &opts)))
        dlg->lpVtbl->SetOptions(dlg, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->lpVtbl->SetTitle(dlg, tr(TR_BROWSE_CACHE));

    CacheDir(cur, MAX_PATH);
    if (wcslen(cur) > 1) cur[wcslen(cur) - 1] = 0;   /* 去掉末尾反斜杠 */
    if (SUCCEEDED(SHCreateItemFromParsingName(cur, NULL, &kGuidIShellItem,
                                              (void**)&item)) && item) {
        dlg->lpVtbl->SetFolder(dlg, item);
        item->lpVtbl->Release(item);
        item = NULL;
    }

    g_dirDlg = dlg;
    g_dirEvt.lpVtbl = &g_dirEvtVtbl;
    g_dirCtl.lpVtbl = &g_dirCtlVtbl;
    if (SUCCEEDED(dlg->lpVtbl->QueryInterface(dlg, &kGuidIFileDialogCustomize,
                                              (void**)&cust)) && cust) {
        /* 文件夹选择器底部加一个「恢复默认目录」按钮 */
        cust->lpVtbl->AddPushButton(cust, 1001, tr(TR_M_DEFAULT_CACHE));
        cust->lpVtbl->Release(cust);
    }
    if (SUCCEEDED(dlg->lpVtbl->Advise(dlg, (IFileDialogEvents*)&g_dirEvt, &cookie))) {
        if (SUCCEEDED(dlg->lpVtbl->Show(dlg, owner)) &&
            SUCCEEDED(dlg->lpVtbl->GetResult(dlg, &item)) && item) {
            wchar_t *p = NULL;
            if (SUCCEEDED(item->lpVtbl->GetDisplayName(item, SIGDN_FILESYSPATH, &p)) && p) {
                wcsncpy(out, p, (size_t)outMax - 1);
                out[outMax - 1] = 0;
                CoTaskMemFree(p);
                ok = 1;
            }
            item->lpVtbl->Release(item);
        }
        dlg->lpVtbl->Unadvise(dlg, cookie);
    }
    g_dirDlg = NULL;
    g_dirEvt.lpVtbl = NULL;
    g_dirCtl.lpVtbl = NULL;
    dlg->lpVtbl->Release(dlg);
    return ok;
}

/* URL → 缓存名哈希（与旧版一致，保证已下载的文件仍能命中） */
/* 固定 32 位 URL 哈希（djb2），用于音频/字幕缓存文件名。
 * 显式用 unsigned int 确保 64 位 MinGW 下仍是 32 位，避免 %08x 输出格式不固定 */
static unsigned int CacheUrlHash(const wchar_t *url)
{
    unsigned int h = 5381u;
    const wchar_t *p = url;
    while (*p) h = ((h << 5) + h) ^ (unsigned int)*p++;
    return h;
}

/* ================= Radio Hist 持久化 ================= */
/* radio hist 放 cache\radio_hist.txt（不是 ini）。
 * 存每条"秒\t曲目" 到内存 hist[]；txt 是备份：每行 "秒\t<url_hash>\t<曲目>"。
 * 时间秒用 ASCII 数字字典序 = 时间序，排序零额外逻辑。 */

static void RadioHistAppend(int i, const wchar_t *line);   /* 前置声明：后面定义，这里 Load 需要 */

/* radio_hist.txt 完整路径 */
static void RadioHistFile(wchar_t *out, int outMax)
{
    CacheDir(out, outMax);
    wcscat_s(out, outMax, L"radio_hist.txt");
}

/* Unix UTC 秒 → "周X/HH:MM"（1=周一..7=周日）。用本地时间转，保证 weekday 和时分正确 */
static void FormatRadioHistTime(long long sec, wchar_t *out, int outMax)
{
    ULARGE_INTEGER ul;
    FILETIME ft, ftLocal;
    SYSTEMTIME st;
    int dow;
    if (sec < 0) sec = 0;
    ul.QuadPart = (ULONGLONG)sec * 10000000ULL + 116444736000000000ULL;
    ft.dwLowDateTime  = ul.LowPart;
    ft.dwHighDateTime = ul.HighPart;
    if (!FileTimeToLocalFileTime(&ft, &ftLocal) || !FileTimeToSystemTime(&ftLocal, &st)) {
        /* 兜底：直接按 UTC 算 */
        long long days = sec / 86400LL;
        long long rem = sec - days * 86400LL;
        dow = (int)((days + 4LL) % 7LL);
        if (dow == 0) dow = 7;
        swprintf(out, outMax, L"%d/%02u:%02u", dow,
            (unsigned int)(rem / 3600), (unsigned int)((rem % 3600) / 60));
        return;
    }
    dow = st.wDayOfWeek;
    if (dow == 0) dow = 7;
    swprintf(out, outMax, L"%d/%02u:%02u", dow, st.wHour, st.wMinute);
}

/* Unix UTC 秒 → "YYYY-MM-DD HH:MM" 本地时间。电台曲目点击时显示完整时间 */
static void FormatRadioHistFullTime(long long sec, wchar_t *out, int outMax)
{
    ULARGE_INTEGER ul;
    FILETIME ft, ftLocal;
    SYSTEMTIME st;
    if (sec < 0) sec = 0;
    ul.QuadPart = (ULONGLONG)sec * 10000000ULL + 116444736000000000ULL;
    ft.dwLowDateTime  = ul.LowPart;
    ft.dwHighDateTime = ul.HighPart;
    if (!FileTimeToLocalFileTime(&ft, &ftLocal) || !FileTimeToSystemTime(&ftLocal, &st)) {
        swprintf(out, outMax, L"?"); return;
    }
    swprintf(out, outMax, L"%04u-%02u-%02u %02u:%02u",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
}

/* 电台 URL → txt 里的哈希键（8位小写 hex），复用 CacheUrlHash */
static unsigned int RadioUrlHash(const wchar_t *url)
{
    return CacheUrlHash(url ? url : L"");
}

/* 全量写 radio_hist.txt。每行 "秒\t<hex>\t<utf8曲目>"。
 * 先写同目录临时文件，成功关闭后再原子替换，避免中断留下半个文件。 */
static void SaveRadioHistAll(void)
{
    wchar_t path[MAX_PATH];
    wchar_t tmp[MAX_PATH];
    FILE *fp;
    int ri, hi, ok = 1;
    CacheDir(path, MAX_PATH);
    CreateDirectoryW(path, NULL);
    RadioHistFile(path, MAX_PATH);
    wcscpy_s(tmp, MAX_PATH, path);
    wcscat_s(tmp, MAX_PATH, L".tmp");
    fp = _wfopen(tmp, L"wb");
    if (!fp) return;
    for (ri = 0; ri < g_radioCount; ri++) {
        unsigned int h = RadioUrlHash(g_radios[ri].url);
        char hbuf[16];
        snprintf(hbuf, sizeof(hbuf), "%08x", h);
        for (hi = 0; hi < g_radios[ri].histCount; hi++) {
            const wchar_t *line = g_radios[ri].hist[hi];
            const wchar_t *tab;
            char secbuf[16];
            char *u8;
            long long secval;
            if (!line) continue;
            secval = _wtoi64(line);      /* 读到第一个非数字即停，就是秒 */
            tab = wcschr(line, L'\t');
            if (!tab) continue;
            snprintf(secbuf, sizeof(secbuf), "%lld", secval);
            u8 = WToU8(tab + 1);          /* tab 后是曲目 */
            if (!u8) continue;
            fprintf(fp, "%s\t%s\t%s\n", secbuf, hbuf, u8);
            free(u8);
        }
    }
    if (ferror(fp)) ok = 0;
    if (fclose(fp) != 0) ok = 0;
    if (ok) {
        if (MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return;
    }
    DeleteFileW(tmp);   /* 写入/替换失败：保留原文件 */
}

/* 从 radio_hist.txt 恢复各电台的 hist[]。
 * 过期（>7 天）或电台已删除的条目只在加载时跳过，启动过程绝不改写原文件；
 * 物理清理由正常退出时 SaveRadioHistAll 的原子全量保存完成。 */
static void LoadRadioHistFile(void)
{
    wchar_t path[MAX_PATH];
    FILE *fp;
    char buf[1024];
    long long now;
    long long ftnow;
    ULARGE_INTEGER ul;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ul.LowPart = ft.dwLowDateTime; ul.HighPart = ft.dwHighDateTime;
    ftnow = (long long)ul.QuadPart;
    now = (ftnow - 116444736000000000LL) / 10000000LL;
    RadioHistFile(path, MAX_PATH);
    fp = _wfopen(path, L"rb");
    if (!fp) return;
    while (fgets(buf, sizeof(buf), fp)) {
        char *nl = strchr(buf, '\n');
        char *tab2, *tab3;
        long long sec;
        unsigned int want;
        int j, ri = -1;
        wchar_t wline[700];
        char *title_u8;
        wchar_t *title_w;
        char secbuf[16];
        if (nl) *nl = 0;
        nl = strchr(buf, '\r');
        if (nl) *nl = 0;
        if (!buf[0]) continue;
        tab2 = strchr(buf, '\t');
        if (!tab2) continue;
        tab3 = strchr(tab2 + 1, '\t');
        if (!tab3) continue;
        *tab2 = 0; *tab3 = 0;
        sec = atoll(buf);
        if (now - sec > 604800LL) continue;   /* 7 天 = 604800 秒 */
        want = (unsigned int)strtoul(tab2 + 1, NULL, 16);
        title_u8 = tab3 + 1;
        for (j = 0; j < g_radioCount; j++)
            if (RadioUrlHash(g_radios[j].url) == want) { ri = j; break; }
        if (ri >= 0 && title_u8[0]) {
            title_w = U8ToW(title_u8);
            snprintf(secbuf, sizeof(secbuf), "%lld", sec);
            if (title_w && title_w[0]) {
                swprintf(wline, 700, L"%S\t%s", secbuf, title_w);
                RadioHistAppend(ri, wline);
            }
            free(title_w);
        }
    }
    fclose(fp);
}

/* 追加一条 radio hist 到内存 + 文件（时间秒用 _wfopen "ab" 追加） */
static void AppendRadioHistFile(int ri)
{
    wchar_t path[MAX_PATH];
    FILE *fp;
    const wchar_t *line;
    const wchar_t *tab;
    char *u8;
    char hbuf[16];
    char secbuf[16];
    long long secval;
    if (ri < 0 || ri >= g_radioCount || g_radios[ri].histCount <= 0) return;
    line = g_radios[ri].hist[g_radios[ri].histCount - 1];
    if (!line) return;
    tab = wcschr(line, L'\t');
    if (!tab) return;
    secval = _wtoi64(line);
    snprintf(secbuf, sizeof(secbuf), "%lld", secval);
    snprintf(hbuf, sizeof(hbuf), "%08x", RadioUrlHash(g_radios[ri].url));
    u8 = WToU8(tab + 1);
    if (!u8) return;
    CacheDir(path, MAX_PATH);
    CreateDirectoryW(path, NULL);
    RadioHistFile(path, MAX_PATH);
    fp = _wfopen(path, L"ab");
    if (!fp) { free(u8); return; }
    fprintf(fp, "%s\t%s\t%s\n", secbuf, hbuf, u8);
    fclose(fp);
    free(u8);
}

/* 从缓存目录删除 radio_hist.txt（清理缓存时调用） */

/* ================= ListenBrainz =================
 * 免费、无需注册应用：用户在自己账号设置里生成 User Token，程序只保存该 Token。
 * 电台：换曲目时上报 playing_now，累计听满 60 秒记一条 listen；
 * 播客：开播上报 playing_now，听到半程或 4 分钟（先到为准，至少 30 秒）记一条。
 * 所有网络请求都在独立线程里完成，UI 与播放线程不被阻塞。 */
#define WM_APP_LB_VALIDATED (WM_APP + 60)
#define WM_APP_LB_RESULT    (WM_APP + 61)   /* wParam = 上传 HTTP 状态码（仅失败时发） */

static char    g_lbToken[160] = "";   /* User Token（配置 lbtoken，明文存本地） */
static wchar_t g_lbUser[64] = L"";    /* 验证通过的账号名（配置 lbuser） */
/* 上传白名单：只上传勾选的电台/播客；空名单=完全不上传。
 * 电台按 url 哈希、播客按 feed 哈希，两套名单独立，互不干扰。 */
static unsigned int *g_lbWlRadio = NULL;
static int      g_lbWlRadioN = 0, g_lbWlRadioCap = 0;
static unsigned int *g_lbWlPod = NULL;
static int      g_lbWlPodN = 0, g_lbWlPodCap = 0;

static int      g_lbPendActive = 0, g_lbPendRadio = 0, g_lbPendSent = 0;
static long     g_lbPendMs = 0;       /* 累计实际播放毫秒，暂停不计 */
static long long g_lbPendUnix = 0;    /* 该曲目/剧集开始收听的 Unix 秒 */
static wchar_t  g_lbArtist[256], g_lbTrack[512], g_lbRelease[256];
static long     g_lbDurMs = 0;        /* 剧集真实时长，帮助 MusicBrainz 匹配；电台为 0 */

static HWND     g_lbDlg;
static wchar_t  g_lbDlgUser[64];      /* 弹窗里刚验证通过的账号名 */
static char     g_lbDlgToken[160];    /* 已验证通过的 Token，用于判断输入是否被改 */
static int      g_lbDlgState = 0;     /* 0=未连接 1=已连接 2=验证失败 3=验证中 */
enum { LB_EDIT = 1300, LB_LOGIN, LB_LOGOUT, LB_CLEAR };

typedef struct { char token[160]; char json[1]; } LbJob;
typedef struct { int ok; wchar_t user[64]; } LbValResult;

/* 统一 ListenBrainz 请求：verb/path/body，token 可空；resp 可空。返回 HTTP 状态码 */
static int LbHttp(const wchar_t *verb, const wchar_t *path, const char *body,
                  const char *token, char *resp, int respCap)
{
    HINTERNET ses = NULL, con = NULL, req = NULL;
    int status = 0;
    ses = WinHttpOpenUser();
    if (!ses) return 0;
    WinHttpSetTimeouts(ses, 8000, 8000, 8000, 10000);
    con = WinHttpConnect(ses, L"api.listenbrainz.org", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (con)
        req = WinHttpOpenRequest(con, verb, path, NULL, WINHTTP_NO_REFERER,
                                 WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (req) {
        wchar_t hdr[320];
        DWORD blen = body ? (DWORD)strlen(body) : 0;
        swprintf(hdr, 320,
            L"Authorization: Token %hs\r\nContent-Type: application/json; charset=utf-8\r\n",
            token ? token : "");
        if (WinHttpSendRequest(req, hdr, (DWORD)-1, (LPVOID)body, blen, blen, 0) &&
            WinHttpReceiveResponse(req, NULL)) {
            DWORD st = 0, sz = sizeof(st);
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz, WINHTTP_NO_HEADER_INDEX);
            status = (int)st;
            if (resp && respCap > 1) {
                DWORD total = 0, n = 0;
                resp[0] = 0;
                for (;;) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
                    if (total + avail >= (DWORD)respCap) avail = (DWORD)respCap - 1 - total;
                    if (avail == 0) break;
                    if (!WinHttpReadData(req, resp + total, avail, &n) || n == 0) break;
                    total += n;
                    resp[total] = 0;
                }
            }
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return status;
}

/* 宽字符串 → JSON 字符串内容（UTF-8，转义引号/反斜杠，丢弃控制字符） */
static void LbJsonEscape(char *dst, size_t cap, const wchar_t *src)
{
    char *u8 = WToU8(src ? src : L"");
    const unsigned char *p = (const unsigned char*)(u8 ? u8 : "");
    size_t n = 0;
    if (cap == 0) { free(u8); return; }
    while (*p && n + 2 < cap) {
        unsigned char c = *p++;
        if (c == '"' || c == '\\') { dst[n++] = '\\'; dst[n++] = (char)c; }
        else if (c >= 32) dst[n++] = (char)c;
    }
    dst[n] = 0;
    free(u8);
}

/* 白名单查询/增删：哈希 0 视为无效 */
static int LbWlHas(const unsigned int *list, int n, unsigned int h)
{
    int i;
    if (h == 0) return 0;
    for (i = 0; i < n; i++) if (list[i] == h) return 1;
    return 0;
}

static void LbWlSet(unsigned int **plist, int *pn, int *pcap, unsigned int h, int on)
{
    int i;
    if (h == 0) return;
    for (i = 0; i < *pn; i++) {
        if ((*plist)[i] == h) {
            if (on) return;
            (*plist)[i] = (*plist)[--(*pn)];   /* 删除：与末项交换 */
            return;
        }
    }
    if (!on) return;
    if (*pn >= *pcap) {
        int nc = *pcap ? *pcap * 2 : 8;
        unsigned int *nl = (unsigned int*)realloc(*plist,
                                (size_t)nc * sizeof(unsigned int));
        if (!nl) return;
        *plist = nl; *pcap = nc;
    }
    (*plist)[(*pn)++] = h;
}

static DWORD WINAPI LbPostThread(LPVOID param)
{
    LbJob *job = (LbJob*)param;
    if (job) {
        int st = LbHttp(L"POST", L"/1/submit-listens", job->json, job->token, NULL, 0);
        /* 上传失败要能被看见，否则“已连接但没记录”无从排查；成功不打扰状态栏 */
        if (st != 200 && g_hwnd && IsWindow(g_hwnd))
            PostMessageW(g_hwnd, WM_APP_LB_RESULT, (WPARAM)st, 0);
        free(job);
    }
    return 0;
}

/* nowPlaying=1 报“正在听”，=0 记一条 listen（带开始收听时间） */
static void LbSend(int nowPlaying)
{
    char ar[768], trk[1536], rel[768], extra[96];
    LbJob *job;
    size_t cap = 4096;
    if (!g_lbToken[0]) return;
    LbJsonEscape(ar, sizeof(ar), g_lbArtist);
    LbJsonEscape(trk, sizeof(trk), g_lbTrack);
    LbJsonEscape(rel, sizeof(rel), g_lbRelease);
    if (!ar[0] || !trk[0]) return;
    extra[0] = 0;
    if (g_lbDurMs > 0) snprintf(extra, sizeof(extra), ",\"duration_ms\":%ld", g_lbDurMs);
    job = (LbJob*)malloc(sizeof(LbJob) + cap);
    if (!job) return;
    strcpy(job->token, g_lbToken);
    if (nowPlaying) {
        snprintf(job->json, cap,
            "{\"listen_type\":\"playing_now\",\"payload\":[{\"track_metadata\":{"
            "\"artist_name\":\"%s\",\"track_name\":\"%s\",\"release_name\":\"%s\","
            "\"additional_info\":{\"media_player\":\"LiteTune\",\"submission_client\":\"LiteTune\"%s}}}]}",
            ar, trk, rel, extra);
    } else {
        snprintf(job->json, cap,
            "{\"listen_type\":\"single\",\"payload\":[{\"listened_at\":%lld,\"track_metadata\":{"
            "\"artist_name\":\"%s\",\"track_name\":\"%s\",\"release_name\":\"%s\","
            "\"additional_info\":{\"media_player\":\"LiteTune\",\"submission_client\":\"LiteTune\"%s}}}]}",
            g_lbPendUnix, ar, trk, rel, extra);
    }
    if (!CreateThread(NULL, 0, LbPostThread, job, 0, NULL)) free(job);
}

static void LbBeginTrack(int isRadio, unsigned int hash, const wchar_t *artist,
                         const wchar_t *track, const wchar_t *release)
{
    g_lbPendActive = 0;
    if (!g_lbToken[0]) return;
    /* 白名单：不在名单里的电台/播客，listen 与 playing_now 都不发 */
    if (!LbWlHas(isRadio ? g_lbWlRadio : g_lbWlPod,
                 isRadio ? g_lbWlRadioN : g_lbWlPodN, hash)) return;
    if (!track || !track[0]) return;
    wcsncpy(g_lbArtist, artist ? artist : L"", 255); g_lbArtist[255] = 0;
    wcsncpy(g_lbTrack, track, 511); g_lbTrack[511] = 0;
    wcsncpy(g_lbRelease, release ? release : L"", 255); g_lbRelease[255] = 0;
    g_lbDurMs = isRadio ? 0 : (long)(g_dur100ns / 10000);
    g_lbPendRadio = isRadio;
    g_lbPendMs = 0;
    g_lbPendSent = 0;
    g_lbPendUnix = (long long)time(NULL);
    g_lbPendActive = 1;
    LbSend(1);
}

static void LbCancelTrack(void) { g_lbPendActive = 0; }

/* 电台 StreamTitle 常常只有一整串 "Artist - Title"，拆不出艺术家就会被当成曲目名，
 * 台名反而成了艺术家，ListenBrainz/MusicBrainz 匹配与封面都会落空。
 * 只认两侧带空白（含不间断空格）的 - / – / —，避免误伤曲名里的连字符。 */
static void LbSplitTitle(const wchar_t *raw, wchar_t *artist, int acap,
                         wchar_t *track, int tcap)
{
    const wchar_t *p, *sep = NULL;
    artist[0] = 0;
    track[0] = 0;
    if (!raw) return;
    for (p = raw; *p; p++) {
        if (*p == L'-' || *p == 0x2013 || *p == 0x2014) {
            wchar_t before = p > raw ? p[-1] : L' ';
            wchar_t after = p[1];
            int bsp = (before == L' ' || before == L'\t' || before == 0x00A0);
            int asp = (after == L' ' || after == L'\t' || after == 0x00A0 || after == 0);
            if (bsp && asp) { sep = p; break; }
        }
    }
    if (!sep) {
        wcsncpy(track, raw, tcap - 1);
        track[tcap - 1] = 0;
        return;
    }
    {
        int n = (int)(sep - raw);
        while (n > 0 && (raw[n-1] == L' ' || raw[n-1] == L'\t' || raw[n-1] == 0x00A0)) n--;
        if (n >= acap) n = acap - 1;
        if (n > 0) { wcsncpy(artist, raw, n); artist[n] = 0; }
    }
    p = sep + 1;
    while (*p == L' ' || *p == L'\t' || *p == 0x00A0) p++;
    wcsncpy(track, p, tcap - 1);
    track[tcap - 1] = 0;
}

/* 在 100ms 播放定时器里调用；只有播放中才被调用，所以暂停不会虚增收听时长 */
static void LbTick(void)
{
    long need;
    if (!g_lbPendActive || g_lbPendSent) return;
    g_lbPendMs += 100;
    if (g_lbPendRadio) {
        need = 60000;                       /* 电台曲目时长未知：听满 60 秒 */
    } else {
        long dur = (long)(g_dur100ns / 10000000);
        need = dur > 0 ? dur * 500 : 240000; /* 半程或 4 分钟，先到为准 */
        if (need > 240000) need = 240000;
        if (need < 30000) need = 30000;
    }
    if (g_lbPendMs >= need) {
        g_lbPendSent = 1;
        LbSend(0);
    }
}

/* ---- Token 验证（后台线程，结果回投弹窗） ---- */
static DWORD WINAPI LbValidateThread(LPVOID param)
{
    char *token = (char*)param;
    char resp[1024];
    LbValResult *r;
    resp[0] = 0;
    r = (LbValResult*)calloc(1, sizeof(LbValResult));
    int st = LbHttp(L"GET", L"/1/validate-token", NULL, token, resp, (int)sizeof(resp));
    if (r) {
        r->ok = (st == 200 && strstr(resp, "\"valid\":true") != NULL);
        if (r->ok) {
            const char *p = strstr(resp, "\"user_name\"");
            if (p && (p = strchr(p, ':')) != NULL && (p = strchr(p, '"')) != NULL) {
                const char *e = strchr(++p, '"');
                if (e) {
                    char tmp[64];
                    size_t n = (size_t)(e - p);
                    wchar_t *w;
                    if (n > 63) n = 63;
                    memcpy(tmp, p, n); tmp[n] = 0;
                    w = U8ToW(tmp);
                    if (w) { wcsncpy(r->user, w, 63); r->user[63] = 0; free(w); }
                }
            }
        }
        if (g_lbDlg && IsWindow(g_lbDlg))
            PostMessageW(g_lbDlg, WM_APP_LB_VALIDATED, 0, (LPARAM)r);
        else free(r);
    }
    free(token);
    return 0;
}

static LRESULT CALLBACK LbDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        CreateWindowExW(0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL,
            20, 34, 340, 24, hwnd, (HMENU)(INT_PTR)LB_EDIT, NULL, NULL);
        CreateWindowExW(0, L"BUTTON", tr(TR_LB_LOGIN),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW | BS_DEFPUSHBUTTON,
            20, 74, 100, 26, hwnd, (HMENU)(INT_PTR)LB_LOGIN, NULL, NULL);
        CreateWindowExW(0, L"BUTTON", tr(TR_LB_LOGOUT),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            130, 74, 100, 26, hwnd, (HMENU)(INT_PTR)LB_LOGOUT, NULL, NULL);
        CreateWindowExW(0, L"BUTTON", tr(TR_LB_WL_CLEAR),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            20, 172, 150, 26, hwnd, (HMENU)(INT_PTR)LB_CLEAR, NULL, NULL);
        CreateWindowExW(0, L"BUTTON", tr(TR_OK),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            180, 250, 80, 28, hwnd, (HMENU)(INT_PTR)IDOK, NULL, NULL);
        CreateWindowExW(0, L"BUTTON", tr(TR_CANCEL),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            270, 250, 80, 28, hwnd, (HMENU)(INT_PTR)IDCANCEL, NULL, NULL);
        {
            HWND c = GetWindow(hwnd, GW_CHILD);
            while (c) { SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE); c = GetWindow(c, GW_HWNDNEXT); }
            if (g_lbToken[0]) {
                wchar_t *w = U8ToW(g_lbToken);
                if (w) { SetDlgItemTextW(hwnd, LB_EDIT, w); free(w); }
            }
        }
        ApplyDarkTitlebar(hwnd, g_darkMode);
        return 0;
    case WM_CTLCOLOREDIT:
        SetBkColor((HDC)wp, ThPanel());
        SetTextColor((HDC)wp, ThText());
        return (LRESULT)DlgPanelBrush();
    case WM_COMMAND:
        if (LOWORD(wp) == LB_LOGIN) {
            wchar_t wtok[160];
            char *tok;
            GetDlgItemTextW(hwnd, LB_EDIT, wtok, 160);
            tok = WToU8(wtok);
            if (tok) {
                size_t i = strlen(tok);
                while (i > 0 && (tok[i-1] == ' ' || tok[i-1] == '\r' || tok[i-1] == '\n')) tok[--i] = 0;
                if (tok[0]) {
                    g_lbDlgUser[0] = 0;
                    if (!CreateThread(NULL, 0, LbValidateThread, tok, 0, NULL)) free(tok);
                    else { tok = NULL; g_lbDlgState = 3; }
                }
                free(tok);
            }
            InvalidateRect(hwnd, NULL, TRUE);
        } else if (LOWORD(wp) == LB_LOGOUT) {
            SetDlgItemTextW(hwnd, LB_EDIT, L"");
            g_lbDlgUser[0] = 0;
            g_lbDlgToken[0] = 0;
            g_lbDlgState = 0;
            InvalidateRect(hwnd, NULL, TRUE);
        } else if (LOWORD(wp) == IDOK) {
            wchar_t wtok[160];
            char *tok;
            GetDlgItemTextW(hwnd, LB_EDIT, wtok, 160);
            tok = WToU8(wtok);
            if (tok) {
                size_t i = strlen(tok);
                while (i > 0 && (tok[i-1] == ' ' || tok[i-1] == '\r' || tok[i-1] == '\n')) tok[--i] = 0;
                strncpy(g_lbToken, tok, 159); g_lbToken[159] = 0;
                if (strcmp(tok, g_lbDlgToken) == 0) {
                    wcscpy_s(g_lbUser, 64, g_lbDlgUser);
                } else {
                    g_lbUser[0] = 0;
                }
                free(tok);
            }
            DestroyWindow(hwnd);
        } else if (LOWORD(wp) == IDCANCEL) {
            DestroyWindow(hwnd);
        } else if (LOWORD(wp) == LB_CLEAR) {
            g_lbWlRadioN = 0;
            g_lbWlPodN = 0;
            InvalidateRect(hwnd, NULL, TRUE);
        } else {
            InvalidateRect(hwnd, NULL, TRUE);   /* 勾选框自绘刷新 */
        }
        return 0;
    case WM_APP_LB_VALIDATED: {
        LbValResult *r = (LbValResult*)lp;
        wchar_t wtok[160];
        char *tok;
        if (r) {
            GetDlgItemTextW(hwnd, LB_EDIT, wtok, 160);
            tok = WToU8(wtok);
            g_lbDlgState = r->ok ? 1 : 2;
            if (r->ok && tok) {
                size_t i = strlen(tok);
                while (i > 0 && (tok[i-1] == ' ' || tok[i-1] == '\r' || tok[i-1] == '\n')) tok[--i] = 0;
                wcscpy_s(g_lbDlgUser, 64, r->user);
                strncpy(g_lbDlgToken, tok, 159); g_lbDlgToken[159] = 0;
            }
            free(tok);
            free(r);
            InvalidateRect(hwnd, NULL, TRUE);
        }
        return 0;
    }
    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT *di = (const DRAWITEMSTRUCT*)lp;
        DrawDarkBtn(di);
        return TRUE;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        HFONT of;
        wchar_t st[128];
        const wchar_t *s;
        GetClientRect(hwnd, &rc);
        FillRectColor(dc, &rc, ThPanel());
        SetBkMode(dc, TRANSPARENT);
        of = (HFONT)SelectObject(dc, g_font);
        SetTextColor(dc, ThText());
        s = tr(TR_LB_TOKEN);
        TextOutW(dc, 20, 14, s, (int)wcslen(s));
        if (g_lbDlgState == 1 && g_lbDlgUser[0]) swprintf(st, 128, tr(TR_LB_OK_FMT), g_lbDlgUser);
        else if (g_lbDlgState == 2) wcscpy_s(st, 128, tr(TR_LB_BAD));
        else if (g_lbDlgState == 3) wcscpy_s(st, 128, tr(TR_LB_CONNECTING));
        else wcscpy_s(st, 128, tr(TR_LB_NONE));
        SetTextColor(dc, g_lbDlgState == 1 ? ThAccent()
                         : (g_lbDlgState == 2 ? ThWarn() : ThDim()));
        {
            RECT sr = { 240, 78, 360, 100 };
            DrawTextW(dc, st, -1, &sr, DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX);
        }
        /* 白名单统计：已允许多少电台 / 播客 */
        SetTextColor(dc, ThText());
        swprintf(st, 128, tr(TR_LB_WL_STAT_FMT), g_lbWlRadioN, g_lbWlPodN);
        {
            RECT wr = { 20, 140, 360, 162 };
            DrawTextW(dc, st, -1, &wr, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
        }
        SelectObject(dc, g_fontSmall ? g_fontSmall : g_font);
        SetTextColor(dc, ThDim());
        s = tr(TR_LB_HINT);
        {
            RECT hr = { 20, 206, 360, 240 };
            DrawTextW(dc, s, -1, &hr, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
        }
        SelectObject(dc, of);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        g_lbDlg = NULL;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void ShowListenBrainz(void)
{
    if (g_lbDlg && IsWindow(g_lbDlg)) { SetForegroundWindow(g_lbDlg); return; }
    RegDlgClass(L"LTListenBrainz", LbDlgProc);
    g_lbDlgUser[0] = 0;
    wcscpy_s(g_lbDlgUser, 64, g_lbUser);
    strcpy(g_lbDlgToken, g_lbToken);
    g_lbDlgState = g_lbUser[0] ? 1 : 0;
    g_lbDlg = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT,
        L"LTListenBrainz", tr(TR_M_LISTENBRAINZ),
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        0, 0, 400, 330, g_hwnd, NULL, GetModuleHandleW(NULL), NULL);
    if (!g_lbDlg) return;
    CenterDlg(g_lbDlg);
    RunModalDlg(g_lbDlg, GetDlgItem(g_lbDlg, LB_EDIT), 0);
}

/* 从 radio hist 字符串（"秒\t曲目"）拿秒数 */
static long long RadioHistSec(const wchar_t *line)
{
    if (!line) return 0;
    return _wtoi64(line);   /* _wtoi64 只读第一段 tab 前的数字 */
}

/* 从缓存文件名解析哈希：<8hex>.<ext> 或 可读名_<8hex>.<ext>。
 * 返回 1=符合规则；*legacy 置 1 表示旧格式（无前缀） */
static int CacheNameHash(const wchar_t *name, const wchar_t *ext,
                         unsigned int *ph, int *legacy)
{
    size_t n = wcslen(name), el = wcslen(ext), i;
    wchar_t hex[9];
    if (el < 1 || n < el + 9) return 0;
    if (name[n - el - 1] != L'.') return 0;
    if (_wcsicmp(name + n - el, ext) != 0) return 0;
    if (n > el + 9 && name[n - el - 10] != L'_') return 0;
    for (i = 0; i < 8; i++) {
        wchar_t c = name[n - el - 9 + i];
        if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) return 0;
    }
    wcsncpy(hex, name + n - el - 9, 8);
    hex[8] = 0;
    if (ph) *ph = (unsigned int)wcstoul(hex, NULL, 16);
    if (legacy) *legacy = (n == el + 9);
    return 1;
}

static int AudioNameHash(const wchar_t *name, unsigned int *ph, int *legacy)
{
    return CacheNameHash(name, L"mp3", ph, legacy);
}

/* 把标题里的 Windows 非法字符换成空格，并裁掉末尾的点和空格 */
static void SanitizeSeg(const wchar_t *src, wchar_t *dst, int maxChars)
{
    int n = 0;
    if (src) {
        while (*src && n < maxChars) {
            wchar_t c = *src++;
            if (c < 32 || c == L'<' || c == L'>' || c == L':' || c == L'"' ||
                c == L'/' || c == L'\\' || c == L'|' || c == L'?' || c == L'*')
                c = L' ';
            dst[n++] = c;
        }
    }
    while (n > 0 && (dst[n - 1] == L' ' || dst[n - 1] == L'.')) n--;
    dst[n] = 0;
}

/* 生成缓存文件名主干：<dir>播客名_剧集名_<8hex>（不含扩展名）。
 * 两段各限 60 字，再按目录长度压缩，保证加扩展名后不超 MAX_PATH */
static void CacheNameBase(const wchar_t *dir, const wchar_t *podTitle,
                          const wchar_t *epTitle, unsigned int h,
                          wchar_t *out, int outMax)
{
    wchar_t pod[72], ep[72];
    int budget = MAX_PATH - (int)wcslen(dir) - 16;   /* 给 _<8hex>.ext 和结尾留够 */
    int np, ne;
    SanitizeSeg(podTitle, pod, 60);
    SanitizeSeg(epTitle, ep, 60);
    if (!pod[0]) wcscpy(pod, L"Podcast");
    if (!ep[0])  wcscpy(ep, L"Episode");
    if (budget < 24) budget = 24;
    np = (int)wcslen(pod);
    ne = (int)wcslen(ep);
    while (np + ne + 14 > budget) {
        if (np >= ne && np > 8) pod[--np] = 0;
        else if (ne > 8) ep[--ne] = 0;
        else break;
    }
    swprintf(out, outMax, L"%s%s_%s_%08x", dir, pod, ep, h);
}

/* 音频缓存全路径：主名 + .mp3（与字幕同名，仅扩展名不同） */
static void CacheNameFor(const wchar_t *dir, const wchar_t *podTitle,
                         const wchar_t *epTitle, unsigned int h,
                         wchar_t *out, int outMax)
{
    wchar_t base[MAX_PATH];
    CacheNameBase(dir, podTitle, epTitle, h, base, MAX_PATH);
    swprintf(out, outMax, L"%s.mp3", base);
}

/* 在缓存目录里找以 suffix 结尾的文件（大小写不敏感），命中写完整路径 */
static int FindCacheSuffix(const wchar_t *dir, const wchar_t *suffix,
                           wchar_t *out, int outMax)
{
    wchar_t pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE f;
    size_t sl = wcslen(suffix);
    int hit = 0;

    swprintf(pat, MAX_PATH, L"%s*%s", dir, suffix);
    f = FindFirstFileW(pat, &fd);
    if (f == INVALID_HANDLE_VALUE) return 0;
    do {
        size_t nl = wcslen(fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (nl > sl && _wcsicmp(fd.cFileName + nl - sl, suffix) == 0) { hit = 1; break; }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    if (hit) swprintf(out, outMax, L"%s%s", dir, fd.cFileName);
    return hit;
}

/* 查找某哈希已有的缓存文件：先在 podcasts\ 找，再兼容旧版根目录。
 * 先找可读名 *_<hash>.mp3，再找旧格式 <hash>.mp3 */
static int CacheFindFor(unsigned int h, wchar_t *out, int outMax)
{
    wchar_t dir[MAX_PATH], podDir[MAX_PATH], pat[MAX_PATH], suffix[16];
    int pass;

    PodcastAudioDir(podDir, MAX_PATH);
    CacheDir(dir, MAX_PATH);
    swprintf(suffix, 16, L"_%08x.mp3", h);
    for (pass = 0; pass < 2; pass++) {
        const wchar_t *base = pass == 0 ? podDir : dir;
        if (FindCacheSuffix(base, suffix, out, outMax)) return 1;
        swprintf(pat, MAX_PATH, L"%s%08x.mp3", base, h);
        if (GetFileAttributesW(pat) != INVALID_FILE_ATTRIBUTES) {
            wcsncpy(out, pat, outMax - 1);
            out[outMax - 1] = 0;
            return 1;
        }
    }
    return 0;
}

/* 缓存路径：已存在的文件（新/旧命名、新/旧目录）优先，
 * 都没有则给 podcasts\ 下的路径供下载线程写入 */
static void CachePathFor(const wchar_t *url, wchar_t *out, int outMax)
{
    unsigned int h = CacheUrlHash(url);
    wchar_t dir[MAX_PATH];
    if (CacheFindFor(h, out, outMax)) return;
    PodcastAudioDir(dir, MAX_PATH);
    swprintf(out, outMax, L"%s%08x.mp3", dir, h);
}

/* 下载要写入的路径：已有缓存（含旧命名）优先，否则用可读名
 * 播客_剧集_<hash>.mp3——只有用户主动下载才会调用到这里 */
static void CachePathForEp(const wchar_t *url, const wchar_t *podTitle,
                           const wchar_t *epTitle, wchar_t *out, int outMax)
{
    unsigned int h = CacheUrlHash(url);
    wchar_t dir[MAX_PATH];
    if (CacheFindFor(h, out, outMax)) return;
    PodcastAudioDir(dir, MAX_PATH);
    CacheNameFor(dir, podTitle, epTitle, h, out, outMax);
}

/* 顺手删掉断点续传中间文件 <path>.part 与旧版边下边播残缺标记（删缓存/清空时用） */
static void DeletePartFile(const wchar_t *path)
{
    wchar_t part[MAX_PATH + 8];
    swprintf(part, MAX_PATH + 8, L"%s.part", path);
    DeleteFileW(part);
    swprintf(part, MAX_PATH + 8, L"%s.lts", path);
    DeleteFileW(part);
}

/* 查找某剧集已有的字幕：可读名 *_<hash>.vtt/.srt 优先，兼容旧 sub_<hash>.* */
/* 字幕缓存查找：先找 podcasts\（新位置）再找缓存根目录（旧位置兼容）；
 * 每个目录内先找可读名 *_<hash>.vtt/.srt，再找旧格式 sub_<hash>.* */
static int CacheSubFind(unsigned int h, wchar_t *out, int outMax)
{
    static const wchar_t *exts[2] = { L"vtt", L"srt" };
    wchar_t dirs[2][MAX_PATH], suffix[24];
    int i, d;

    PodcastAudioDir(dirs[0], MAX_PATH);
    CacheDir(dirs[1], MAX_PATH);
    for (i = 0; i < 2; i++) {
        swprintf(suffix, 24, L"_%08x.%s", h, exts[i]);
        for (d = 0; d < 2; d++) {
            if (FindCacheSuffix(dirs[d], suffix, out, outMax)) return 1;
            swprintf(out, outMax, L"%ssub_%08x.%s", dirs[d], h, exts[i]);
            if (GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES) return 1;
        }
    }
    return 0;
}

/* 删除某剧集全部字幕缓存（新旧两种命名都覆盖） */
static void CacheSubDelete(unsigned int h)
{
    wchar_t p[MAX_PATH];
    while (CacheSubFind(h, p, MAX_PATH)) DeleteFileW(p);
}

/* 章节缓存查找：播客_剧集_<hash>.chapters.json，或旧 chapters_<hash>.json */
/* 章节缓存查找：podcasts\ 与缓存根目录都找（先 podcasts\）；
 * 可读名 播客_剧集_<hash>.chapters.json，兼容旧 chapters_<hash>.json */
static int CacheChaptersFind(unsigned int h, wchar_t *out, int outMax)
{
    wchar_t dirs[2][MAX_PATH], suffix[32];
    int d;

    PodcastAudioDir(dirs[0], MAX_PATH);
    CacheDir(dirs[1], MAX_PATH);
    swprintf(suffix, 32, L"_%08x.chapters.json", h);
    for (d = 0; d < 2; d++) {
        if (FindCacheSuffix(dirs[d], suffix, out, outMax)) return 1;
        swprintf(out, outMax, L"%schapters_%08x.json", dirs[d], h);
        if (GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES) return 1;
    }
    return 0;
}

static void CacheChaptersDelete(unsigned int h)
{
    wchar_t p[MAX_PATH];
    if (CacheChaptersFind(h, p, MAX_PATH)) DeleteFileW(p);
}

/* 上一版批量下载漏了扩展名，podcasts\ 里留下 <播客>_<剧集>_<hash> 这样的文件。
 * 补回 .mp3 让扫描/查找/播放都认得，省得用户重新下载 */
static void CacheFixNoExt(void)
{
    wchar_t dir[MAX_PATH], pat[MAX_PATH], src[MAX_PATH], dst[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    PodcastAudioDir(dir, MAX_PATH);
    swprintf(pat, MAX_PATH, L"%s*", dir);
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        unsigned int fh;
        int legacy;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (wcschr(fd.cFileName, L'.')) continue;   /* 已有扩展名的不动 */
        if (!AudioNameHash(fd.cFileName, &fh, &legacy)) continue;
        swprintf(src, MAX_PATH, L"%s%s", dir, fd.cFileName);
        swprintf(dst, MAX_PATH, L"%s%s.mp3", dir, fd.cFileName);
        MoveFileW(src, dst);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

/* 旧版把字幕/章节放在缓存根目录；启动时挪进 podcasts\（同名已存在则保留新的） */
static void CacheMigrateSubs(void)
{
    static const wchar_t *pats[3] = {
        L"*_????????.vtt", L"*_????????.srt", L"*_????????.chapters.json"
    };
    wchar_t root[MAX_PATH], pod[MAX_PATH], pat[MAX_PATH], src[MAX_PATH], dst[MAX_PATH];
    int i;

    CacheDir(root, MAX_PATH);
    PodcastAudioDir(pod, MAX_PATH);
    for (i = 0; i < 3; i++) {
        WIN32_FIND_DATAW fd;
        HANDLE f;
        swprintf(pat, MAX_PATH, L"%s%s", root, pats[i]);
        f = FindFirstFileW(pat, &fd);
        if (f == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            swprintf(dst, MAX_PATH, L"%s%s", pod, fd.cFileName);
            if (GetFileAttributesW(dst) != INVALID_FILE_ATTRIBUTES) continue;
            swprintf(src, MAX_PATH, L"%s%s", root, fd.cFileName);
            MoveFileW(src, dst);
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
}

/* 扫描音频目录，把旧格式 <8hex>.mp3 统一改名为可读名（按哈希匹配现有剧集）。
 * 新版下载直接写可读名，这里只负责迁移旧版留下的文件 */
static void CacheRenameKnownAll(void)
{
    wchar_t dir[MAX_PATH], pat[MAX_PATH], dst[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    if (g_podCount <= 0) return;
    PodcastAudioDir(dir, MAX_PATH);   /* 新版音频目录；旧版根目录的留待下次下载时归位 */
    swprintf(pat, MAX_PATH, L"%s*.mp3", dir);
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        wchar_t src[MAX_PATH];
        unsigned int fh;
        int legacy, pi, ei, found = 0;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!AudioNameHash(fd.cFileName, &fh, &legacy) || !legacy) continue;
        for (pi = 0; pi < g_podCount && !found; pi++) {
            Podcast *p = &g_pods[pi];
            for (ei = 0; ei < p->epCount; ei++) {
                Episode *e = &p->eps[ei];
                if (!e->url || e->localFile || CacheUrlHash(e->url) != fh) continue;
                CacheNameFor(dir, p->title, e->title, fh, dst, MAX_PATH);
                found = 1;
                break;
            }
        }
        if (!found) continue;
        swprintf(src, MAX_PATH, L"%s%s", dir, fd.cFileName);
        if (g_nowPath[0] && _wcsicmp(src, g_nowPath) == 0) continue;   /* 正在播：别动 */
        if (_wcsicmp(src, dst) != 0 &&
            MoveFileExW(src, dst, MOVEFILE_REPLACE_EXISTING)) {
            int ci;
            /* 离线视图里的 url 是旧路径，改名后同步，否则播放/删除会扑空 */
            for (ci = 0; ci < g_cachePod.epCount; ci++)
                if (g_cachePod.eps[ci].url &&
                    _wcsicmp(g_cachePod.eps[ci].url, src) == 0) {
                    free(g_cachePod.eps[ci].url);
                    g_cachePod.eps[ci].url = _wcsdup(dst);
                }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

/* 确保当前缓存目录可用：默认目录（%TEMP%\LiteTune）不存在时递归建出来；
 * 用户自定义目录只检查是否存在，不替用户创建（目录没了就走回退，避免凭空造目录）。
 * 返回 1=可用，0=不存在/建不出 */
static int EnsureCacheDir(void)
{
    wchar_t dir[MAX_PATH], sub[MAX_PATH];
    int ok;
    CacheDir(dir, MAX_PATH);
    dir[wcslen(dir) - 1] = 0;   /* 去掉末尾反斜杠 */
    if (!g_cacheDir[0]) {
        int err = SHCreateDirectoryExW(NULL, dir, NULL);
        ok = (err == ERROR_SUCCESS || err == ERROR_ALREADY_EXISTS) ? 1 : 0;
    } else {
        ok = (GetFileAttributesW(dir) != INVALID_FILE_ATTRIBUTES) ? 1 : 0;
    }
    if (ok) {
        /* 音频与其它文件分开放：播客音频 / 电台录音各一个子目录 */
        swprintf(sub, MAX_PATH, L"%s\\podcasts", dir);
        CreateDirectoryW(sub, NULL);
        swprintf(sub, MAX_PATH, L"%s\\radio_rec", dir);
        CreateDirectoryW(sub, NULL);
        WriteCacheReadme();   /* 根目录放一份“可安全删除”的双语说明 */
    }
    return ok;
}

/* 启动自检：确认缓存目录存在且可写。
 * 不存在或不可写时直接把 g_cacheDir 归零（改为默认目录），与设置界面保持一致，
 * 并建出默认目录；返回 0 让调用方提示一次 */
static int EnsureCacheDirWritable(void)
{
    wchar_t dir[MAX_PATH], tmpPath[MAX_PATH];
    FILE *f;

    /* 目录不存在（例如配置是从别的电脑导入的）就回退默认目录；
     * 只有确实存在、但不可写的目录才在下面继续走归零逻辑 */
    if (g_cacheDir[0]) {
        DWORD at = GetFileAttributesW(g_cacheDir);
        if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY))
            g_cacheDir[0] = 0;
    }

    if (EnsureCacheDir()) {
        CacheDir(dir, MAX_PATH);
        swprintf(tmpPath, MAX_PATH, L"%s_litetune_write_test.tmp", dir);
        f = _wfopen(tmpPath, L"wb");
        if (f) {
            fclose(f);
            DeleteFileW(tmpPath);
            return 1;
        }
    }

    g_cacheDir[0] = 0;   /* 改用默认目录，配置同步（避免界面显示与配置不一致） */
    EnsureCacheDir();
    return 0;
}

/* 剧集是否已缓存到本地 */
static int EpisodeIsCached(Episode *e)
{
    wchar_t path[MAX_PATH];
    if (!e || !e->url) return 0;
    CachePathFor(e->url, path, MAX_PATH);
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return 0;
    return !CacheIsPartial(path);   /* 旧版边下边播遗留的残缺文件不算已缓存 */
}

/* ================= 缓存元数据（离线“已缓存”视图用） ================= */
/* 前置声明：离线视图要复用排序/列设置/缓存统计（定义在后面） */
static void SortPodcast(Podcast *p);
static void SetEpisodeColumns(int cached);
static int  CountMp3InDir(const wchar_t *dir);
static void FreePodcast(Podcast *p);
static void ProbeAudioMeta(const wchar_t *path, Episode *e);
static void FreeCachePodcast(void)
{
    FreePodcast(&g_cachePod);
    ZeroMemory(&g_cachePod, sizeof(g_cachePod));
}

/* 扫描缓存目录（podcasts\ 与旧版根目录），用 mp3 重建虚拟播客 */
static void LoadCachePodcast(void)
{
    wchar_t dirs[2][MAX_PATH], pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE hFind;
    int di;

    g_cachePod.title  = _wcsdup(tr(TR_CACHED));
    g_cachePod.author = _wcsdup(tr(TR_CACHE_SUBTITLE));

    PodcastAudioDir(dirs[0], MAX_PATH);   /* 新版：cache\podcasts\ */
    CacheDir(dirs[1], MAX_PATH);          /* 旧版：cache\ 根目录 */

    for (di = 0; di < 2; di++) {
    swprintf(pat, MAX_PATH, L"%s*.mp3", dirs[di]);
    hFind = FindFirstFileW(pat, &fd);
    if (hFind == INVALID_HANDLE_VALUE) continue;

    do {
        Episode *e;
        wchar_t mp[MAX_PATH], base[MAX_PATH];
        int dot;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;

        if (g_cachePod.epCount >= g_cachePod.epCap) {
            int nc = g_cachePod.epCap ? g_cachePod.epCap * 2 : 16;
            Episode *ne = (Episode*)realloc(g_cachePod.eps, nc * sizeof(Episode));
            if (!ne) break;
            g_cachePod.eps = ne;
            g_cachePod.epCap = nc;
        }
        e = &g_cachePod.eps[g_cachePod.epCount];
        ZeroMemory(e, sizeof(Episode));
        e->localFile = 1;
        e->origIdx = g_cachePod.epCount;

        swprintf(mp, MAX_PATH, L"%s%s", dirs[di], fd.cFileName);
        if (CacheIsPartial(mp)) continue;   /* 旧版遗留的残缺文件不列进“已缓存” */
        e->url = _wcsdup(mp);

        /* 默认标题：去掉扩展名；可读名再去掉 _<哈希> 尾巴，最后用
         * mp3 的 ID3 标签覆盖 */
        wcsncpy(base, fd.cFileName, MAX_PATH - 1);
        base[MAX_PATH - 1] = 0;
        dot = (int)wcslen(base);
        if (dot >= 4) base[dot - 4] = 0;
        {
            unsigned int fh;
            int legacy = 0;
            if (AudioNameHash(fd.cFileName, &fh, &legacy)) {
                e->cacheHash = fh;
                if (!legacy && dot > 9 && base[dot - 9] == L'_')
                    base[dot - 9] = 0;
            }
        }
        e->title  = _wcsdup(base);
        e->author = _wcsdup(tr(TR_UNKNOWN_POD));

        /* 直接从 mp3 的 ID3 标签补全标题/播客名/时长（无标签则保留默认值） */
        ProbeAudioMeta(mp, e);
        g_cachePod.epCount++;
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
    }

    SortPodcast(&g_cachePod);
}

/* ---------- 电台模型（独立于 Podcast，不再借用播客结构） ---------- */
static void PlayerStop(void);   /* 删除正在播放的台时停掉播放 */
static void LbSelectOne(HWND lb, int i);   /* 前置声明：拖动重排后同步选中 */

static int RadioFindByUrl(const wchar_t *url)
{
    int i;
    if (!url || !url[0]) return -1;
    for (i = 0; i < g_radioCount; i++)
        if (wcscmp(g_radios[i].url, url) == 0) return i;
    return -1;
}

/* 名称留空时自动取名：取 :// 之后到 / ? # 之前的主机名 */
static void RadioNameFromUrl(const wchar_t *url, wchar_t *out, int outN)
{
    const wchar_t *p, *e;
    int n;
    p = wcsstr(url, L"://");
    p = p ? p + 3 : url;
    e = p;
    while (*e && *e != L'/' && *e != L'?' && *e != L'#') e++;
    n = (int)(e - p);
    if (n <= 0) {
        wcsncpy(out, url, outN - 1);
        out[outN - 1] = 0;
        return;
    }
    if (n > outN - 1) n = outN - 1;
    wcsncpy(out, p, n);
    out[n] = 0;
}

static int AddRadio(const wchar_t *name, const wchar_t *url)
{
    RadioStation *r;
    if (g_radioCount >= MAX_RADIOS || !url || !url[0]) return -1;
    if (RadioFindByUrl(url) >= 0) return -1;
    r = &g_radios[g_radioCount];
    ZeroMemory(r, sizeof(*r));
    wcsncpy(r->url, url, 511); r->url[511] = 0;
    if (name && name[0]) { wcsncpy(r->name, name, 127); r->name[127] = 0; }
    else { RadioNameFromUrl(url, r->name, 128); r->autoName = 1; }
    return g_radioCount++;
}

static void RemoveRadio(int i)
{
    int j;
    if (i < 0 || i >= g_radioCount) return;
    for (j = 0; j < g_radios[i].histCount; j++) free(g_radios[i].hist[j]);
    memmove(&g_radios[i], &g_radios[i + 1],
            (g_radioCount - i - 1) * sizeof(RadioStation));
    g_radioCount--;
    if (g_radioPlayIdx == i) { PlayerStop(); g_radioPlayIdx = -1; }
    else if (g_radioPlayIdx > i) g_radioPlayIdx--;
    if (g_radioSel == i) g_radioSel = -1;
    else if (g_radioSel > i) g_radioSel--;
}

static int  RowOfRadio(int idx);          /* 定义在分类段 */
static int  RadioIdxOfRow(int row);
static void FillRadioList(void);          /* 定义在电台列表段 */

static void MoveRadioTo(int from, int to)
{
    RadioStation tmp;
    int rf, rt;
    if (from == to || from < 0 || to < 0 ||
        from >= g_radioCount || to >= g_radioCount) return;
    rf = RowOfRadio(from);      /* 行号要在数据搬家前算 */
    rt = RowOfRadio(to);
    tmp = g_radios[from];
    if (from < to)
        memmove(&g_radios[from], &g_radios[from + 1], (to - from) * sizeof(RadioStation));
    else
        memmove(&g_radios[to + 1], &g_radios[to], (from - to) * sizeof(RadioStation));
    g_radios[to] = tmp;
    if (g_radioPlayIdx == from) g_radioPlayIdx = to;
    else if (from < g_radioPlayIdx && g_radioPlayIdx <= to) g_radioPlayIdx--;
    else if (to <= g_radioPlayIdx && g_radioPlayIdx < from) g_radioPlayIdx++;
    if (g_radioSel == from) g_radioSel = to;
    else if (from < g_radioSel && g_radioSel <= to) g_radioSel--;
    else if (to <= g_radioSel && g_radioSel < from) g_radioSel++;
    /* 视图表按同一规则搬家（分类视图下只搬可见的子集） */
    if (rf >= 0 && rt >= 0 && rf < g_radioViewCount && rt < g_radioViewCount) {
        int v = g_radioView[rf];
        if (rf < rt)
            memmove(&g_radioView[rf], &g_radioView[rf + 1], (rt - rf) * sizeof(int));
        else
            memmove(&g_radioView[rt + 1], &g_radioView[rt], (rf - rt) * sizeof(int));
        g_radioView[rt] = v;
        /* 拖动时同步列表框行文本（模型与界面一起搬家） */
        if (g_listPod && g_activeTab == 1) {
            SendMessageW(g_listPod, LB_DELETESTRING, (WPARAM)rf, 0);
            SendMessageW(g_listPod, LB_INSERTSTRING, (WPARAM)rt, (LPARAM)g_radios[to].name);
            LbSelectOne(g_listPod, rt);
        }
    } else if (g_listPod && g_activeTab == 1) {
        FillRadioList();   /* 兜底：行号异常时整表重建 */
    }
}

/* 追加一条曲目历史（"HH:MM\t曲目"）；满了丢最旧 */
static void RadioHistAppend(int i, const wchar_t *line)
{
    RadioStation *r;
    wchar_t *dup;
    if (i < 0 || i >= g_radioCount || !line || !line[0]) return;
    r = &g_radios[i];
    /* 与上一条曲目相同（忽略时间戳）就不重复记录：顺带清掉旧版本留下的重复行 */
    if (r->histCount > 0) {
        const wchar_t *last = r->hist[r->histCount - 1];
        const wchar_t *lt = wcschr(last, L'\t');
        const wchar_t *nt = wcschr(line, L'\t');
        if (lt && nt && wcscmp(lt + 1, nt + 1) == 0) return;
    }
    if (r->histCount >= RADIO_HIST_MAX) {
        free(r->hist[0]);
        memmove(&r->hist[0], &r->hist[1], (RADIO_HIST_MAX - 1) * sizeof(wchar_t*));
        r->histCount = RADIO_HIST_MAX - 1;
    }
    dup = _wcsdup(line);
    if (dup) r->hist[r->histCount++] = dup;
}

/* 多选列表（LBS_EXTENDEDSEL）里“只选中一个”：LB_SETCURSEL 只移焦点、不改选中，
 * 必须先用 LB_SETSEL 清空再选中；期间抑制通知，避免触发详情重建 */
static int g_lbQuiet = 0;
static void LbSelectOne(HWND lb, int i)
{
    g_lbQuiet++;
    SendMessageW(lb, LB_SETSEL, FALSE, (LPARAM)-1);
    if (i >= 0) {
        SendMessageW(lb, LB_SETSEL, TRUE, (LPARAM)i);
        SendMessageW(lb, LB_SETCARETINDEX, (WPARAM)i, MAKELPARAM(TRUE, 0));
    }
    g_lbQuiet--;
}

/* 缓存目录里的 mp3 数量（供列表行右侧显示，避免每次绘制都扫盘） */
static int g_cacheFileCount = 0;

/* ---------- 分类 tab：绑定查询与“行 ⇒ 播客下标”映射 ---------- */

static unsigned int LastEpHash(const char *url);   /* 定义在下方配置段 */
static unsigned int TabBindGet(int pg, unsigned int feedHash);
static void TabBindSet(int pg, unsigned int feedHash, unsigned int tabHash);

/* 该播客所属分类的哈希（0=未分类） */
static unsigned int PodTabOfIdx(int pod)
{
    if (pod < 0 || pod >= g_podCount || !g_pods[pod].feedUrl) return 0;
    return TabBindGet(0, LastEpHash(g_pods[pod].feedUrl));
}

/* 该电台所属分类的哈希（0=未分类） */
static unsigned int RadioTabOfIdx(int idx)
{
    if (idx < 0 || idx >= g_radioCount) return 0;
    return TabBindGet(1, RadioUrlHash(g_radios[idx].url));
}

/* 某个分类下的节目/电台数量；hash==0 表示“全部” */
static int TabObjCount(int pg, unsigned int hash)
{
    int i, n = 0, cnt = pg ? g_radioCount : g_podCount;
    if (!hash) return cnt;
    for (i = 0; i < cnt; i++)
        if ((pg ? RadioTabOfIdx(i) : PodTabOfIdx(i)) == hash) n++;
    return n;
}

/* 把某个播客 / 电台归入分类（tabHash=0 表示移出分类） */
static void TabAssignOne(int pg, int idx, unsigned int tabHash)
{
    if (pg) {
        if (idx < 0 || idx >= g_radioCount) return;
        TabBindSet(1, RadioUrlHash(g_radios[idx].url), tabHash);
    } else {
        if (idx < 0 || idx >= g_podCount || !g_pods[idx].feedUrl) return;
        TabBindSet(0, LastEpHash(g_pods[idx].feedUrl), tabHash);
    }
}

/* 分类集合下标：0=播客 1=电台。chip 绘制与交互只认这个参数，两边共用一套代码 */
static PodTab *TabArr(int pg)   { return pg ? g_rtabs : g_tabs; }
static int    *TabCntPtr(int pg){ return pg ? &g_rtabCount : &g_tabCount; }
static int    *TabCurPtr(int pg){ return pg ? &g_curRTab : &g_curTab; }
static TabBind *TabBindArr(int pg)  { return pg ? g_radioTabBinds : g_podTabBinds; }
static int    *TabBindNPtr(int pg)  { return pg ? &g_radioTabBindN : &g_podTabBindN; }

/* 绑定的分类是否还存在（分类被删掉时绑定要一起清） */
static int TabExists(int pg, unsigned int hash)
{
    PodTab *tabs = TabArr(pg);
    int i, n = *TabCntPtr(pg);
    for (i = 0; i < n; i++)
        if (tabs[i].hash == hash) return 1;
    return 0;
}

/* 写/清一条绑定；tabHash==0 表示解绑（直接删记录，不留空行） */
static void TabBindSet(int pg, unsigned int feedHash, unsigned int tabHash)
{
    TabBind *binds = TabBindArr(pg);
    int *bn = TabBindNPtr(pg);
    int i, n = (int)(sizeof(g_podTabBinds) / sizeof(g_podTabBinds[0]));
    if (!feedHash) return;
    for (i = 0; i < *bn; i++) {
        if (binds[i].feed != feedHash) continue;
        if (!tabHash) {
            memmove(&binds[i], &binds[i + 1],
                    (*bn - i - 1) * sizeof(binds[0]));
            (*bn)--;
        } else {
            binds[i].tab = tabHash;
        }
        return;
    }
    if (tabHash && *bn < n) {
        binds[*bn].feed = feedHash;
        binds[*bn].tab = tabHash;
        (*bn)++;
    }
}

/* 按对象哈希查它属于哪个分类（0=未分类） */
static unsigned int TabBindGet(int pg, unsigned int feedHash)
{
    TabBind *binds = TabBindArr(pg);
    int i, n = *TabBindNPtr(pg);
    if (!feedHash) return 0;
    for (i = 0; i < n; i++)
        if (binds[i].feed == feedHash) return binds[i].tab;
    return 0;
}

/* 按哈希找分类，返回 1..分类数；找不到 0 */
static int TabIndexByHash(int pg, unsigned int hash)
{
    PodTab *tabs = TabArr(pg);
    int i, n = *TabCntPtr(pg);
    if (!hash) return 0;
    for (i = 0; i < n; i++)
        if (tabs[i].hash == hash) return i + 1;
    return 0;
}

static int PodIdxOfRow(int row)
{
    if (row < 0 || row >= g_podViewCount) return -1;
    return g_podView[row];
}

static int RowOfPod(int pod)
{
    int i;
    for (i = 0; i < g_podViewCount; i++)
        if (g_podView[i] == pod) return i;
    return -1;
}

/* 行 ⇒ 电台下标；“已录制的电台”虚拟行返回 g_radioCount，提示行返回 -1 */
static int RadioIdxOfRow(int row)
{
    if (row < 0) return -1;
    if (g_radioRecRow >= 0 && row == g_radioRecRow) return g_radioCount;
    if (row >= g_radioViewCount) return -1;
    return g_radioView[row];
}

/* 电台下标 ⇒ 行号；idx == g_radioCount 表示录音虚拟行 */
static int RowOfRadio(int idx)
{
    int i;
    if (idx == g_radioCount) return g_radioRecRow;
    for (i = 0; i < g_radioViewCount; i++)
        if (g_radioView[i] == idx) return i;
    return -1;
}

/* 未过滤（“全部”）时行号恒等于下标：增量增删一行后同步一下视图表，
 * 免得 RefreshCachedEntry 之类按行号算错位置 */
static void PodViewSyncIdentity(void)
{
    int i;
    g_podViewCount = g_podCount;
    for (i = 0; i < g_podCount && i < MAX_PODCASTS; i++) g_podView[i] = i;
}

/* 按播客下标批量重设选中态：拖拽期间列表框会自己改选区，
 * 松手后用按下时的快照恢复（单选=一行，多选=多行） */
static void LbSelectPods(HWND lb, const int *pods, int n)
{
    int i;
    g_lbQuiet++;
    SendMessageW(lb, LB_SETSEL, FALSE, (LPARAM)-1);
    for (i = 0; i < n; i++) {
        int r = RowOfPod(pods[i]);
        if (r < 0) continue;
        SendMessageW(lb, LB_SETSEL, TRUE, (LPARAM)r);
        SendMessageW(lb, LB_SETCARETINDEX, (WPARAM)r, MAKELPARAM(TRUE, 0));
    }
    g_lbQuiet--;
}

/* 批量归类：sel 列表为列表行号，多选后右键用 */
static int TabAssignRows(int pg, const int *rows, int n, unsigned int tabHash)
{
    int i, done = 0;
    for (i = 0; i < n; i++) {
        int idx = pg ? RadioIdxOfRow(rows[i]) : PodIdxOfRow(rows[i]);
        if (idx < 0 || idx >= (pg ? g_radioCount : g_podCount)) continue;
        if (!pg && !g_pods[idx].feedUrl) continue;
        TabAssignOne(pg, idx, tabHash);
        done++;
    }
    return done;
}

/* 批量归类：pods/电台下标（拖拽用快照下标，右键用行号转出来的） */
static int TabAssignObjs(int pg, const int *objs, int n, unsigned int tabHash)
{
    int i, done = 0;
    for (i = 0; i < n; i++) {
        if (pg) {
            if (objs[i] < 0 || objs[i] >= g_radioCount) continue;
        } else if (objs[i] < 0 || objs[i] >= g_podCount || !g_pods[objs[i]].feedUrl) {
            continue;
        }
        TabAssignOne(pg, objs[i], tabHash);
        done++;
    }
    return done;
}

/* 同步播客列表最后的“已缓存”虚拟行：有缓存才显示 */
static void RefreshCachedEntry(void)
{
    int need, base;
    wchar_t row[64];
    if (!g_listPod) return;
    /* 电台页的列表框装的是电台，不能被“已缓存”虚拟行插进来 */
    if (g_activeTab != 0) return;
    {
        wchar_t cdir[MAX_PATH];
        CacheDir(cdir, MAX_PATH);
        g_cacheFileCount = CountMp3InDir(cdir);
    }
    need = g_cacheFileCount > 0;
    /* 行布局：0..g_podViewCount-1 播客，可能有一行空分类提示，最后是虚拟行 */
    base = g_podViewCount + (g_podHintRow >= 0 ? 1 : 0);
    if (need && g_podCacheRow < 0) {
        int sel = (int)SendMessageW(g_listPod, LB_GETCURSEL, 0, 0);
        swprintf(row, 64, tr(TR_CACHED_FMT), g_cacheFileCount);
        SendMessageW(g_listPod, LB_INSERTSTRING, (WPARAM)base, (LPARAM)row);
        g_podCacheRow = base;
        g_cacheRowHere = 1;
        if (sel >= 0) LbSelectOne(g_listPod, sel);
    } else if (!need && g_podCacheRow >= 0) {
        SendMessageW(g_listPod, LB_DELETESTRING, (WPARAM)g_podCacheRow, 0);
        g_podCacheRow = -1;
        g_cacheRowHere = 0;
        if (g_viewCached) {
            /* 缓存被清空/目录变空：退回普通视图 */
            g_viewCached = 0;
            FreeCachePodcast();
            SetEpisodeColumns(0);
            SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
            SetWindowTextW(g_editDesc, L"");
        }
    } else if (need && g_podCacheRow >= 0) {
        /* 数量可能变化（新增下载/移动目录），更新行文本；保留原选中 */
        int sel = (int)SendMessageW(g_listPod, LB_GETCURSEL, 0, 0);
        swprintf(row, 64, tr(TR_CACHED_FMT), g_cacheFileCount);
        SendMessageW(g_listPod, LB_DELETESTRING, (WPARAM)g_podCacheRow, 0);
        SendMessageW(g_listPod, LB_INSERTSTRING, (WPARAM)g_podCacheRow, (LPARAM)row);
        if (sel >= 0) LbSelectOne(g_listPod, sel);
    }
}

/* ================= 配置（feeds.ini：订阅源 + 排序 + 布局） ================= */
static void AddFeedUrl(const char *s)
{
    char **p = (char**)realloc(g_feedUrls, (g_feedUrlCount + 1) * sizeof(char*));
    if (!p) return;
    g_feedUrls = p;
    g_feedUrls[g_feedUrlCount] = _strdup(s);
    if (g_feedUrls[g_feedUrlCount]) g_feedUrlCount++;
}

/* ---------- 每播客续播标记（上次听到哪） ---------- */

/* feed URL 的 FNV-1a 32 位哈希（feedUrl 为 UTF-8 char*，按字节逐个算，跨启动稳定） */
static unsigned int LastEpHash(const char *url)
{
    unsigned int h = 2166136261u;
    if (!url) return 0;
    while (*url) {
        h ^= (unsigned int)(unsigned char)*url++;
        h *= 16777619u;
    }
    return h;
}

/* 该哈希是否属于某个现有订阅（清理 ini 里的孤儿记录用） */
static int HashBelongsToPod(unsigned int h)
{
    int j;
    for (j = 0; j < g_podCount; j++)
        if (g_pods[j].feedUrl && LastEpHash(g_pods[j].feedUrl) == h) return 1;
    return 0;
}

/* 该哈希是否属于某个现有电台（电台分类绑定同理） */
static int HashBelongsToRadio(unsigned int h)
{
    int j;
    for (j = 0; j < g_radioCount; j++)
        if (RadioUrlHash(g_radios[j].url) == h) return 1;
    return 0;
}

/* ---- 缓存清理：按范围 + 内容类型枚举/删除 ---- */
#define CL_AUDIO      1
#define CL_SUB        2
#define CL_CHAP       4
#define CL_COVER      8
#define CL_META      16
#define CL_REC       32   /* 电台录音（radio_rec\）：用户内容，默认不勾选 */
#define CL_ALL       31   /* 默认清理集合：只含可重新生成的内容（1|2|4|8|16） */

typedef struct { const wchar_t *ext; int type; } ClExt;
static const ClExt kClExts[] = {
    { L"mp3", CL_AUDIO }, { L"mp3.part", CL_AUDIO }, { L"mp3.lts", CL_AUDIO },
    { L"vtt", CL_SUB }, { L"srt", CL_SUB },
    { L"chapters.json", CL_CHAP },
    { L"jpg", CL_COVER }, { L"jpeg", CL_COVER }, { L"png", CL_COVER },
    { L"gif", CL_COVER }, { L"webp", CL_COVER }, { L"bmp", CL_COVER },
    { L"img", CL_COVER },
    { L"xml", CL_META }, { L"hdr", CL_META },
};

/* 收集“现有订阅播客”相关的哈希（剧集 URL、feedUrl、封面 URL）。
 * 只算真实订阅，不算“已缓存”虚拟播客——它只是目录的映射。 */
static unsigned int* KeepCacheHashes(int *pn)
{
    int i, j, n = 0, cap = 0;
    unsigned int *keep;
    *pn = 0;
    for (i = 0; i < g_podCount; i++) cap += g_pods[i].epCount + 2;
    keep = (unsigned int*)malloc(sizeof(unsigned int) * (cap > 0 ? cap : 1));
    if (!keep) return NULL;
    for (i = 0; i < g_podCount; i++) {
        Podcast *p = &g_pods[i];
        /* 订阅 XML/.hdr 用 feedUrl 哈希；封面用封面 URL 哈希（两者地址不同） */
        if (p->feedUrl) keep[n++] = LastEpHash(p->feedUrl);
        if (p->imageUrl) keep[n++] = LastEpHash(p->imageUrl);
        for (j = 0; j < p->epCount; j++)
            if (p->eps[j].url) keep[n++] = CacheUrlHash(p->eps[j].url);
    }
    *pn = n;
    return keep;
}

/* 枚举缓存目录；scope: 0=失效(不在保留集) 1=现有播客 2=全部。
 * doDelete=0 只统计。跳过正在播放的文件。 */
static void CacheCleanRun(int scope, int types, int doDelete,
                          int *pFiles, unsigned long long *pBytes)
{
    wchar_t dir[MAX_PATH];
    unsigned int *keep;
    int nkeep = 0, d, j;
    int files = 0;
    unsigned long long bytes = 0;

    *pFiles = 0;
    *pBytes = 0;
    if (!types) return;
    keep = KeepCacheHashes(&nkeep);
    CacheDir(dir, MAX_PATH);
    /* 订阅没加载起来时“失效”判定会把整目录都当孤儿：直接不执行 */
    if (scope == 0 && g_podCount <= 0) { free(keep); return; }

    for (d = 0; d < (int)(sizeof(kClExts) / sizeof(kClExts[0])); d++) {
        wchar_t pat[MAX_PATH];
        WIN32_FIND_DATAW fd;
        HANDLE h;
        int di;
        if (!(types & kClExts[d].type)) continue;
        for (di = 0; di < 2; di++) {
            wchar_t base[MAX_PATH];
            if (di == 0) wcscpy_s(base, MAX_PATH, dir);
            else swprintf(base, MAX_PATH, L"%spodcasts\\", dir);
            swprintf(pat, MAX_PATH, L"%s*.%s", base, kClExts[d].ext);
            h = FindFirstFileW(pat, &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            do {
                wchar_t fp[MAX_PATH];
                unsigned int hv;
                int iscur = 0;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                if (!CacheNameHash(fd.cFileName, kClExts[d].ext, &hv, NULL)) continue;
                for (j = 0; j < nkeep; j++)
                    if (keep[j] == hv) { iscur = 1; break; }
                if (scope == 0 && iscur) continue;
                if (scope == 1 && !iscur) continue;
                swprintf(fp, MAX_PATH, L"%s%s", base, fd.cFileName);
                if (g_nowPath[0] && wcscmp(fp, g_nowPath) == 0) continue;  /* 正在播放的文件 */
                if (doDelete) {
                    if (DeleteFileW(fp)) {   /* 失败（被占用等）不计入 */
                        files++;
                        bytes += ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                    }
                } else {
                    files++;
                    bytes += ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    free(keep);
    /* 电台录音：独立目录 radio_rec\，播客维度的 scope 对它没意义 */
    if (types & CL_REC) {
        wchar_t base[MAX_PATH], pat[MAX_PATH];
        WIN32_FIND_DATAW fd;
        HANDLE h;
        swprintf(base, MAX_PATH, L"%sradio_rec\\", dir);
        swprintf(pat, MAX_PATH, L"%s*", base);
        h = FindFirstFileW(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                wchar_t fp[MAX_PATH];
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                swprintf(fp, MAX_PATH, L"%s%s", base, fd.cFileName);
                if (g_nowPath[0] && wcscmp(fp, g_nowPath) == 0) continue;   /* 正在播放 */
                if (doDelete) {
                    if (DeleteFileW(fp)) {   /* 失败（被占用等）不计入 */
                        files++;
                        bytes += ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                    }
                } else {
                    files++;
                    bytes += ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    *pFiles = files;
    *pBytes = bytes;
}

/* 递归删除 dir 下的全部文件与子目录（dir 本身保留，由调用方决定是否移除空目录）。
 * 只读文件先去只读属性；被占用的文件跳过不阻塞整体。dir 末尾需带反斜杠 */
static void RemoveDirTree(const wchar_t *dir)
{
    wchar_t pat[MAX_PATH], full[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    if (wcslen(dir) >= MAX_PATH - 3) return;
    swprintf(pat, MAX_PATH, L"%s*", dir);
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        swprintf(full, MAX_PATH, L"%s%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            wchar_t sub[MAX_PATH];
            swprintf(sub, MAX_PATH, L"%s\\", full);
            RemoveDirTree(sub);
            RemoveDirectoryW(full);
        } else {
            SetFileAttributesW(full, FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(full);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

/* 清空整个缓存目录（含 podcasts\radio_rec\ 子目录），并尝试移除空目录本身。
 * 恢复出厂设置用：把缓存痕迹一并抹掉 */
static void WipeCacheDir(void)
{
    wchar_t dir[MAX_PATH];
    int n;
    CacheDir(dir, MAX_PATH);
    RemoveDirTree(dir);
    n = (int)wcslen(dir);
    while (n > 0 && dir[n - 1] == L'\\') dir[--n] = 0;
    RemoveDirectoryW(dir);   /* 空则移除；自定义非空目录失败也无害 */
}

static LastEp* LastEpFind(unsigned int hash){
    int i;
    for (i = 0; i < g_lastEpCount; i++)
        if (g_lastEps[i].hash == hash) return &g_lastEps[i];
    return NULL;
}

/* 记录/更新某播客的上次播放位置（epUrl 为空串仅刷新秒数时不替换 URL） */
static void LastEpSet(unsigned int hash, const wchar_t *epUrl, long long sec)
{
    LastEp *le = LastEpFind(hash);
    if (!le) {
        if (g_lastEpCount >= 512) return;   /* 防异常膨胀，播客数远小于此 */
        if (g_lastEpCount >= g_lastEpCap) {
            int nc = g_lastEpCap ? g_lastEpCap * 2 : 16;
            LastEp *nb = (LastEp*)realloc(g_lastEps, nc * sizeof(LastEp));
            if (!nb) return;
            g_lastEps = nb; g_lastEpCap = nc;
        }
        le = &g_lastEps[g_lastEpCount++];
        le->hash = hash;
        le->epUrl = NULL;
    }
    if (!le->epUrl || (epUrl && wcscmp(le->epUrl, epUrl) != 0)) {
        free(le->epUrl);
        le->epUrl = epUrl ? _wcsdup(epUrl) : NULL;
        if (!le->epUrl) { le->sec = 0; return; }
    }
    le->sec = sec;
}

/* 删除某播客的记录（删订阅时调用），返回是否删除 */
static int LastEpDrop(unsigned int hash)
{
    int i;
    for (i = 0; i < g_lastEpCount; i++) {
        if (g_lastEps[i].hash == hash) {
            free(g_lastEps[i].epUrl);
            memmove(&g_lastEps[i], &g_lastEps[i + 1],
                    (g_lastEpCount - i - 1) * sizeof(LastEp));
            g_lastEpCount--;
            return 1;
        }
    }
    return 0;
}

/* 启动清理：哈希对不上任何现有订阅的记录删除（防 ini 手编/异常残留） */
static void LastEpPurgeOrphans(void)
{
    int i, keep = 0;
    for (i = 0; i < g_lastEpCount; i++) {
        unsigned int h = g_lastEps[i].hash;
        if (HashBelongsToPod(h)) g_lastEps[keep++] = g_lastEps[i];
        else free(g_lastEps[i].epUrl);
    }
    g_lastEpCount = keep;
}

static void LastEpFreeAll(void)
{
    int i;
    for (i = 0; i < g_lastEpCount; i++) free(g_lastEps[i].epUrl);
    free(g_lastEps);
    g_lastEps = NULL; g_lastEpCount = 0; g_lastEpCap = 0;
}

static SeenEp* SeenFind(unsigned int hash)
{
    int i;
    for (i = 0; i < g_seenEpCount; i++)
        if (g_seenEps[i].hash == hash) return &g_seenEps[i];
    return NULL;
}

/* 抬高某播客的已看水位（只升不降：旧缓存回退不会让角标复活） */
static void SeenSet(unsigned int hash, long long key)
{
    SeenEp *se = SeenFind(hash);
    if (!se) {
        if (g_seenEpCount >= 512) return;   /* 防异常膨胀，与 LastEp 同上限 */
        if (g_seenEpCount >= g_seenEpCap) {
            int nc = g_seenEpCap ? g_seenEpCap * 2 : 16;
            SeenEp *nb = (SeenEp*)realloc(g_seenEps, nc * sizeof(SeenEp));
            if (!nb) return;
            g_seenEps = nb; g_seenEpCap = nc;
        }
        se = &g_seenEps[g_seenEpCount++];
        se->hash = hash;
        se->seenKey = 0;
    }
    if (key > se->seenKey) se->seenKey = key;
}

/* 删除某播客的记录（删订阅时调用） */
static void SeenDrop(unsigned int hash)
{
    int i;
    for (i = 0; i < g_seenEpCount; i++) {
        if (g_seenEps[i].hash == hash) {
            memmove(&g_seenEps[i], &g_seenEps[i + 1],
                    (g_seenEpCount - i - 1) * sizeof(SeenEp));
            g_seenEpCount--;
            return;
        }
    }
}

/* 启动清理：哈希对不上任何现有订阅的记录删除（与 LastEp 同一时机） */
static void SeenPurgeOrphans(void)
{
    int i, keep = 0;
    for (i = 0; i < g_seenEpCount; i++) {
        unsigned int h = g_seenEps[i].hash;
        if (HashBelongsToPod(h)) g_seenEps[keep++] = g_seenEps[i];
    }
    g_seenEpCount = keep;
}

static void SeenFreeAll(void)
{
    free(g_seenEps);
    g_seenEps = NULL; g_seenEpCount = 0; g_seenEpCap = 0;
}

/* ---------- 剧集收藏 ---------- */

static FavEp* FavFind(unsigned int hash, const wchar_t *url)
{
    int i;
    if (!url) return NULL;
    for (i = 0; i < g_favCount; i++)
        if (g_favs[i].hash == hash && g_favs[i].epUrl &&
            wcscmp(g_favs[i].epUrl, url) == 0)
            return &g_favs[i];
    return NULL;
}

static int FavHas(unsigned int hash, const wchar_t *url)
{
    return FavFind(hash, url) != NULL;
}

/* 收藏/取消收藏（on=0 删除，on!=0 添加） */
static void FavSet(unsigned int hash, const wchar_t *url, int on)
{
    FavEp *fe;
    int i;
    if (!url || !*url || hash == 0) return;
    fe = FavFind(hash, url);
    if (!on) {
        if (fe) {
            i = (int)(fe - g_favs);
            free(fe->epUrl);
            memmove(&g_favs[i], &g_favs[i + 1],
                    (g_favCount - i - 1) * sizeof(FavEp));
            g_favCount--;
        }
        return;
    }
    if (fe) return;
    if (g_favCount >= 512) return;
    if (g_favCount >= g_favCap) {
        int nc = g_favCap ? g_favCap * 2 : 32;
        FavEp *nb = (FavEp*)realloc(g_favs, nc * sizeof(FavEp));
        if (!nb) return;
        g_favs = nb; g_favCap = nc;
    }
    g_favs[g_favCount].epUrl = _wcsdup(url);
    if (!g_favs[g_favCount].epUrl) return;
    g_favs[g_favCount].hash = hash;
    g_favCount++;
}

/* 删除某播客的全部收藏（删订阅时调用） */
static void FavDrop(unsigned int hash)
{
    int i = 0;
    while (i < g_favCount) {
        if (g_favs[i].hash == hash) {
            free(g_favs[i].epUrl);
            memmove(&g_favs[i], &g_favs[i + 1],
                    (g_favCount - i - 1) * sizeof(FavEp));
            g_favCount--;
        } else {
            i++;
        }
    }
}

/* 启动清理：哈希对不上任何现有订阅的收藏删除 */
static void FavPurgeOrphans(void)
{
    int i, keep = 0;
    for (i = 0; i < g_favCount; i++) {
        unsigned int h = g_favs[i].hash;
        if (HashBelongsToPod(h)) g_favs[keep++] = g_favs[i];
        else free(g_favs[i].epUrl);
    }
    g_favCount = keep;
}

static void FavFreeAll(void)
{
    int i;
    for (i = 0; i < g_favCount; i++) free(g_favs[i].epUrl);
    free(g_favs);
    g_favs = NULL; g_favCount = 0; g_favCap = 0;
}

/* ---------- 单集字幕地址覆盖 ---------- */

/* 查找某剧集的手动字幕地址，无则 NULL */
static const char* SubOvFind(unsigned int hash)
{
    int i;
    for (i = 0; i < g_subOvCount; i++)
        if (g_subOvs[i].hash == hash) return g_subOvs[i].url;
    return NULL;
}

/* SubOv 语义升级：
 *   NULL entry          → 无覆盖（用 RSS 原始 transcriptUrl）
 *   entry.url == ""     → 显式覆盖为空（不加载任何字幕，忽略 RSS）
 *   entry.url == "local"→ 本地导入覆盖（CacheSubFind 命中的本地文件有效，忽略 RSS）
 *   entry.url == http…  → 网络地址覆盖
 * 空串/NULL 不再删除 entry，而是保留一个空 entry（能跟"无覆盖"区分开）。
 * 彻底删除 entry 用 SubOvRemove(h)——供"清除本地字幕缓存+恢复RSS默认"使用 */
static void SubOvSet(unsigned int hash, const char *url)
{
    int i;
    if (hash == 0) return;
    for (i = 0; i < g_subOvCount; i++) {
        if (g_subOvs[i].hash == hash) {
            char *nu = _strdup(url ? url : "");
            if (!nu) return;
            free(g_subOvs[i].url);
            g_subOvs[i].url = nu;
            return;
        }
    }
    if (g_subOvCount >= 256) return;
    if (g_subOvCount >= g_subOvCap) {
        int nc = g_subOvCap ? g_subOvCap * 2 : 16;
        SubOv *nb = (SubOv*)realloc(g_subOvs, nc * sizeof(SubOv));
        if (!nb) return;
        g_subOvs = nb; g_subOvCap = nc;
    }
    g_subOvs[g_subOvCount].url = _strdup(url ? url : "");
    if (!g_subOvs[g_subOvCount].url) return;
    g_subOvs[g_subOvCount].hash = hash;
    g_subOvCount++;
}

/* 从覆盖表中完全移除 entry（与 SubOvSet 相反） */
static void SubOvRemove(unsigned int hash)
{
    int i;
    if (hash == 0) return;
    for (i = 0; i < g_subOvCount; i++) {
        if (g_subOvs[i].hash == hash) {
            free(g_subOvs[i].url);
            memmove(&g_subOvs[i], &g_subOvs[i + 1],
                    (g_subOvCount - i - 1) * sizeof(SubOv));
            g_subOvCount--;
            return;
        }
    }
}

static void SubOvFreeAll(void)
{
    int i;
    for (i = 0; i < g_subOvCount; i++) free(g_subOvs[i].url);
    free(g_subOvs);
    g_subOvs = NULL; g_subOvCount = 0; g_subOvCap = 0;
}

/* ---------- 每播客刷新间隔 ---------- */

/* 返回间隔分钟：-1=跟随全局（未记录），0=关闭，>0=自定义 */
static int PodRefreshFind(unsigned int hash)
{
    int i;
    for (i = 0; i < g_podRefCount; i++)
        if (g_podRefs[i].hash == hash) return g_podRefs[i].min;
    return -1;
}

/* min<0 删除记录；否则写入 */
static void PodRefreshSet(unsigned int hash, int min)
{
    int i;
    if (hash == 0) return;
    for (i = 0; i < g_podRefCount; i++) {
        if (g_podRefs[i].hash == hash) {
            if (min < 0) {
                memmove(&g_podRefs[i], &g_podRefs[i + 1],
                        (g_podRefCount - i - 1) * sizeof(PodRefresh));
                g_podRefCount--;
            } else {
                g_podRefs[i].min = min;
            }
            return;
        }
    }
    if (min < 0) return;
    if (g_podRefCount >= 512) return;
    if (g_podRefCount >= g_podRefCap) {
        int nc = g_podRefCap ? g_podRefCap * 2 : 16;
        PodRefresh *nb = (PodRefresh*)realloc(g_podRefs, nc * sizeof(PodRefresh));
        if (!nb) return;
        g_podRefs = nb; g_podRefCap = nc;
    }
    g_podRefs[g_podRefCount].hash = hash;
    g_podRefs[g_podRefCount].min = min;
    g_podRefCount++;
}

static void PodRefreshPurgeOrphans(void)
{
    int i, keep = 0;
    for (i = 0; i < g_podRefCount; i++) {
        unsigned int h = g_podRefs[i].hash;
        if (HashBelongsToPod(h)) g_podRefs[keep++] = g_podRefs[i];
    }
    g_podRefCount = keep;
}

static void PodRefreshFreeAll(void)
{
    free(g_podRefs);
    g_podRefs = NULL; g_podRefCount = 0; g_podRefCap = 0;
}

/* 是否存在自定义间隔>0（决定自动刷新心跳定时器要不要武装） */
static int PodRefreshAnyPositive(void)
{
    int i;
    for (i = 0; i < g_podRefCount; i++)
        if (g_podRefs[i].min > 0) return 1;
    return 0;
}

/* 播客当前最大 dateKey（忽略未知日期的 0） */
static long long PodMaxDateKey(const Podcast *p)
{
    long long mx = 0;
    int i;
    for (i = 0; i < p->epCount; i++)
        if (p->eps[i].dateKey > mx) mx = p->eps[i].dateKey;
    return mx;
}

/* 按“已看”水位重算新剧集数（无记录视为全部已看） */
static void UpdateNewCount(Podcast *p)
{
    SeenEp *se;
    int i, n = 0;
    if (!p->feedUrl) { p->newCount = 0; return; }
    se = SeenFind(LastEpHash(p->feedUrl));
    if (se) {
        for (i = 0; i < p->epCount; i++)
            if (p->eps[i].dateKey > se->seenKey) n++;
    }
    p->newCount = n;
}

/* 从持久化记录初始化本播客刷新间隔与计时起点 */
static void PodInitRefresh(Podcast *p)
{
    p->refreshMin = p->feedUrl ? PodRefreshFind(LastEpHash(p->feedUrl)) : -1;
    p->lastRefreshMin = (int)(time(NULL) / 60);
}

/* 托盘气泡：刷新发现新剧集（仅窗口藏到托盘时弹，可见时角标已足够） */
static void TrayBalloonNewEpisodes(int total)
{
    NOTIFYICONDATAW nid;
    if (!g_trayAdded) return;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO;
    wcscpy_s(nid.szInfoTitle, 64, L"LiteTune");
    swprintf(nid.szInfo, 256, tr(TR_BALLOON_NEW_FMT), total);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
    /* 系统通知音（跟随用户的 Windows 声音方案；未配置该事件时保持安静） */
    if (g_traySound)
        PlaySoundW(L"SystemNotification", NULL, SND_ALIAS | SND_ASYNC | SND_NODEFAULT);
}

/* ================= 托盘新剧集数字角标 ================= */

static int g_lastAutoRefreshMin = 0;   /* 上次全局自动刷新的分钟数，0=未初始化 */
static int g_trayBadgeN = -1;          /* 当前角标数字，-1=未初始化 */

/* 合成“红色圆 + 白色数字”的托盘图标；total<=0 或失败返回 NULL */
static HICON MakeBadgeIcon(int total)
{
    int cx = GetSystemMetrics(SM_CXSMICON), cy = GetSystemMetrics(SM_CYSMICON);
    HDC hdc, mem;
    BITMAPV5HEADER bi;
    void *bits = NULL;
    HBITMAP bmp, mask, old;
    HICON ico = NULL;
    int x, y;
    if (total <= 0 || cx <= 0 || cy <= 0) return NULL;
    hdc = GetDC(NULL);
    mem = CreateCompatibleDC(hdc);
    ZeroMemory(&bi, sizeof(bi));
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = cx; bi.bV5Height = -cy;
    bi.bV5Planes = 1; bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000; bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF; bi.bV5AlphaMask = 0xFF000000;
    bmp = CreateDIBSection(hdc, (BITMAPINFO*)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    old = (HBITMAP)SelectObject(mem, bmp);
    if (bits) {
        /* 红色圆铺满整个图标 + 白色数字 */
        HBRUSH br = CreateSolidBrush(RGB(210, 45, 45));
        HBRUSH obr = (HBRUSH)SelectObject(mem, br);
        wchar_t num[8];
        HFONT f, of;
        RECT rc = { 0, 0, cx, cy };
        SetBkMode(mem, TRANSPARENT);
        SetTextColor(mem, RGB(255, 255, 255));
        Ellipse(mem, 0, 0, cx, cy);
        SelectObject(mem, obr);
        DeleteObject(br);
        if (total > 99) wcscpy_s(num, 8, L"99+");
        else            swprintf(num, 8, L"%d", total);
        f = CreateFontW(-cy * 60 / 100 - 1, 0, 0, 0, FW_BOLD, 0, 0, 0,
                        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                        ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei");
        of = (HFONT)SelectObject(mem, f);
        DrawTextW(mem, num, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(mem, of);
        DeleteObject(f);
        /* GDI 绘制不写 alpha：把“有颜色但 alpha=0”的像素补成不透明 */
        {
            unsigned char *p = (unsigned char*)bits;
            for (y = 0; y < cy; y++)
                for (x = 0; x < cx; x++) {
                    unsigned char *q = p + (y * cx + x) * 4;
                    if (q[3] == 0 && (q[0] | q[1] | q[2])) q[3] = 255;
                }
        }
    }
    SelectObject(mem, old);
    mask = CreateBitmap(cx, cy, 1, 1, NULL);   /* 32bpp 图标下掩码被忽略 */
    if (mask) {
        ICONINFO ii;
        ZeroMemory(&ii, sizeof(ii));
        ii.fIcon = TRUE;
        ii.hbmColor = bmp;
        ii.hbmMask = mask;
        ico = CreateIconIndirect(&ii);
        DeleteObject(mask);
    }
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, hdc);
    return ico;
}

/* 汇总所有播客 newCount → 更新托盘图标与提示（无新剧集恢复基础图标） */
static void UpdateTrayBadge(void)
{
    NOTIFYICONDATAW nid;
    int i, total = 0;
    if (!g_trayAdded) return;
    for (i = 0; i < g_podCount; i++) total += g_pods[i].newCount;
    if (total == g_trayBadgeN) return;
    g_trayBadgeN = total;
    if (g_trayBadgeIco) { DestroyIcon(g_trayBadgeIco); g_trayBadgeIco = NULL; }
    if (total > 0) g_trayBadgeIco = MakeBadgeIcon(total);
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_TIP;
    nid.hIcon = g_trayBadgeIco ? g_trayBadgeIco : g_trayIco;
    if (total > 0) swprintf(nid.szTip, 128, tr(TR_TRAY_NEW_FMT), total);
    else           wcscpy_s(nid.szTip, 128, L"LiteTune");
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

/* ================= 订阅 XML / 封面缓存 =================
 * 可读名：<播客名>_<8hex>.xml / .hdr / .jpg（封面保留原图片格式）；
 * 旧命名 feed_<8hex>.xml、cover_<8hex>.img 仍然兼容，读到后顺手改成新名 */

/* 图片缓存可能出现的扩展名（新格式按真实类型，旧版统一 .img） */
static const wchar_t *const kImgExts[] =
    { L"jpg", L"jpeg", L"png", L"gif", L"webp", L"bmp", L"img" };
#define IMG_EXT_N ((int)(sizeof(kImgExts) / sizeof(kImgExts[0])))

/* 读整份文件到 malloc 缓冲（结尾补 0），失败返回 NULL */
static char *ReadWholeFile(const wchar_t *path, DWORD *outLen)
{
    FILE *f;
    long sz;
    char *buf;

    f = _wfopen(path, L"rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 16 * 1024 * 1024) { fclose(f); return NULL; }
    buf = (char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf); fclose(f); return NULL;
    }
    fclose(f);
    buf[sz] = 0;
    *outLen = (DWORD)sz;
    return buf;
}

/* 找已有缓存：可读名 *_<8hex>.<ext> 优先，再旧前缀名 <prefix><8hex>.<ext> */
static int UrlCacheFind(unsigned int h, const wchar_t *prefix,
                        const wchar_t *ext, wchar_t *out, int outMax)
{
    wchar_t dir[MAX_PATH], suffix[24];

    CacheDir(dir, MAX_PATH);
    swprintf(suffix, 24, L"_%08x.%s", h, ext);
    if (FindCacheSuffix(dir, suffix, out, outMax)) return 1;
    swprintf(out, outMax, L"%s%s%08x.%s", dir, prefix, h, ext);
    return GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES;
}

/* 启动加载前判断该订阅是否有 XML 缓存：没有就一定会联网 */
static int FeedCacheExists(const char *url)
{
    wchar_t p[MAX_PATH];
    return UrlCacheFind(LastEpHash(url), L"feed_", L"xml", p, MAX_PATH);
}

/* 写路径：已有缓存（新名或旧名）就原地更新，否则用旧前缀名 */
static void UrlCachePath(const char *url, const wchar_t *prefix,
                         const wchar_t *ext, wchar_t *out, int outMax)
{
    unsigned int h = LastEpHash(url);
    wchar_t dir[MAX_PATH];
    if (UrlCacheFind(h, prefix, ext, out, outMax)) return;
    CacheDir(dir, MAX_PATH);
    swprintf(out, outMax, L"%s%s%08x.%s", dir, prefix, h, ext);
}

/* 可读元数据缓存名：<dir><标题>_<8hex>.<ext>，标题非法字符已过滤 */
static void MetaCachePath(const wchar_t *dir, const char *url, const wchar_t *title,
                          const wchar_t *ext, wchar_t *out, int outMax)
{
    wchar_t seg[72];
    int budget = MAX_PATH - (int)wcslen(dir) - 16;
    SanitizeSeg(title, seg, 60);
    if (!seg[0]) wcscpy(seg, L"Podcast");
    if (budget < 12) budget = 12;
    if ((int)wcslen(seg) > budget) seg[budget] = 0;
    swprintf(out, outMax, L"%s%s_%08x.%s", dir, seg, LastEpHash(url), ext);
}

/* 写元数据缓存：落盘成可读名，成功后删掉同哈希的旧文件（旧命名或旧标题） */
static void WriteMetaCache(const char *url, const wchar_t *prefix,
                           const wchar_t *title, const wchar_t *ext,
                           const char *data, DWORD len)
{
    wchar_t dir[MAX_PATH], path[MAX_PATH], old[MAX_PATH];
    unsigned int h;
    FILE *f;
    int hadOld;

    if (!data || len == 0) return;
    h = LastEpHash(url);
    CacheDir(dir, MAX_PATH);
    hadOld = UrlCacheFind(h, prefix, ext, old, MAX_PATH);
    MetaCachePath(dir, url, title, ext, path, MAX_PATH);
    f = _wfopen(path, L"wb");
    if (!f) return;
    fwrite(data, 1, len, f);
    fclose(f);
    if (hadOld && _wcsicmp(old, path) != 0) DeleteFileW(old);
}

/* 删除某 URL 的元数据缓存（新旧命名都删） */
static void DeleteMetaCache(const char *url, const wchar_t *prefix,
                            const wchar_t *const *exts, int nExt)
{
    unsigned int h;
    int i;
    if (!url) return;
    h = LastEpHash(url);
    for (i = 0; i < nExt; i++) {
        wchar_t p[MAX_PATH];
        while (UrlCacheFind(h, prefix, exts[i], p, MAX_PATH)) {
            if (!DeleteFileW(p)) break;
        }
    }
}

/* 读取缓存文件到 malloc 缓冲（附带结尾 0），失败返回 NULL */
static char* ReadUrlCache(const char *url, const wchar_t *prefix,
                          const wchar_t *ext, DWORD *outLen)
{
    wchar_t path[MAX_PATH];
    if (!UrlCacheFind(LastEpHash(url), prefix, ext, path, MAX_PATH)) return NULL;
    return ReadWholeFile(path, outLen);
}

/* 按真实文件头判断图片格式，保留原扩展名方便用户直接另存 */
static const wchar_t* ImageExtFor(const char *d, DWORD n)
{
    if (n >= 3 && (unsigned char)d[0] == 0xFF && (unsigned char)d[1] == 0xD8) return L"jpg";
    if (n >= 8 && memcmp(d, "\x89PNG\r\n\x1a\n", 8) == 0) return L"png";
    if (n >= 6 && (memcmp(d, "GIF87a", 6) == 0 || memcmp(d, "GIF89a", 6) == 0)) return L"gif";
    if (n >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0) return L"webp";
    if (n >= 2 && d[0] == 'B' && d[1] == 'M') return L"bmp";
    return L"img";
}

/* ---------- 订阅源验证器（feed_*.hdr：ETag\nLast-Modified\n） ----------
 * 与 feed_*.xml 缓存成对存在，服务器据此对未变更的订阅回 304，
 * 定时/全量刷新只花一个空响应的代价；解析成功才写，保证 hdr 与可用缓存同代 */

/* 200 响应后让验证器与缓存同代：响应带验证器则更新，不带则清除旧记录 */
static void FeedSyncValidators(const char *url, const wchar_t *title,
                               const HttpInfo *info)
{
    char hb[256];
    int n;
    if (info->etag[0] || info->lastMod[0]) {
        n = snprintf(hb, sizeof(hb), "%s\n%s\n", info->etag, info->lastMod);
        if (n > 0) WriteMetaCache(url, L"feed_", title, L"hdr", hb, (DWORD)n);
    } else {
        static const wchar_t *hdrExt[] = { L"hdr" };
        DeleteMetaCache(url, L"feed_", hdrExt, 1);
    }
}

/* 去掉行尾 \r 与空格（hdr 文件按行切分后的防御性清理） */
static void TrimTail(char *s)
{
    char *e = s + strlen(s);
    while (e > s && (e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
}

/* 有验证器且缓存本体在 → 组装条件请求头写入 out，返回 1；否则返回 0 */
static int FeedCondHeaders(const char *url, wchar_t *out, int outMax)
{
    wchar_t cp[MAX_PATH];
    DWORD len = 0;
    char *hdr, *nl, *p;
    char etag[160] = "", lastMod[64] = "";
    int n = 0;

    UrlCachePath(url, L"feed_", L"xml", cp, MAX_PATH);
    if (GetFileAttributesW(cp) == INVALID_FILE_ATTRIBUTES) return 0;
    hdr = ReadUrlCache(url, L"feed_", L"hdr", &len);
    if (!hdr) return 0;
    nl = strchr(hdr, '\n');
    if (nl) {
        *nl = 0;
        strncpy(etag, hdr, sizeof(etag) - 1);
        p = nl + 1;
        nl = strchr(p, '\n');
        if (nl) *nl = 0;
        strncpy(lastMod, p, sizeof(lastMod) - 1);
    }
    free(hdr);
    TrimTail(etag);
    TrimTail(lastMod);
    if (!etag[0] && !lastMod[0]) return 0;
    out[0] = 0;
    if (etag[0])
        n += swprintf(out + n, (size_t)outMax - n, L"If-None-Match: %hs\r\n", etag);
    if (lastMod[0])
        n += swprintf(out + n, (size_t)outMax - n, L"If-Modified-Since: %hs\r\n", lastMod);
    return 1;
}

static void ParseSortValue(const char *v)
{
    if (strncmp(v, "title", 5) == 0)         g_sortCol = SORT_TITLE;
    else if (strncmp(v, "date", 4) == 0)     g_sortCol = SORT_DATE;
    else if (strncmp(v, "duration", 8) == 0) g_sortCol = SORT_DUR;
    if (strstr(v, ":asc"))  g_sortDir = 1;
    if (strstr(v, ":desc")) g_sortDir = -1;
}

/* 配置文本格式（exe 尾部内嵌与旧 feeds.ini 完全同构，互为迁移）：
 *   [settings]     界面/播放/窗口/缓存目录等键值（sort、w1、vol、dark…）
 *   [lastplayed]   resume/resumeplay/resumeurl 与每播客 lastep=
 *   [favorites]    收藏的剧集 fav=
 *   [transcripts]  手动指定的单集字幕地址 trans=
 *   [seen]         每播客已看水位 seenep=
 *   [podrefresh]   每播客刷新间隔 podrefresh=
 *   [feeds]        每行一个 RSS 地址（裸 URL，直接粘贴）
 *   解析按行键名匹配、忽略 [section] 行，兼容旧版无分节的 feeds.txt */

/* ---------- 配置内嵌 exe 尾部（PE overlay）：单文件便携 ----------
 * 配置跟着 exe 走：复制 exe 到 U 盘/别的电脑 = 连配置一起带走。
 * 运行中的 exe 本体不能改写，保存时走「整机换装」：
 *   新镜像（旧文件 + 新尾部）整体写 exe.new → 旧镜像改名挪进 %TEMP%
 *   （跨盘失败退回同目录隐藏 exe.tmp）→ exe.new 原子改名顶上。
 * 残留副本下次启动顺手删除；exe 所在目录正常情况下不留任何临时文件。 */

static const char CFG_TAIL_MAGIC[4] = { 'L','T','S','T' };

/* 读取自身 exe 尾部的配置文本. 成功返回 malloc 缓冲（NUL 结尾），无尾部返回 NULL */
static char* CfgTailRead(void)
{
    wchar_t exe[MAX_PATH];
    HANDLE h; LARGE_INTEGER sz, at; DWORD rd, len; unsigned char hdr[8]; char *buf = NULL;
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return NULL;
    h = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 8) {
        at.QuadPart = sz.QuadPart - 8;
        if (SetFilePointerEx(h, at, NULL, FILE_BEGIN) && ReadFile(h, hdr, 8, &rd, NULL) && rd == 8
            && memcmp(hdr + 4, CFG_TAIL_MAGIC, 4) == 0) {
            memcpy(&len, hdr, 4);
            if (len > 0 && (LONGLONG)len <= sz.QuadPart - 8 && len <= (1u << 20)) {
                buf = (char*)malloc((size_t)len + 1);
                if (buf) {
                    at.QuadPart = sz.QuadPart - 8 - (LONGLONG)len;
                    if (!SetFilePointerEx(h, at, NULL, FILE_BEGIN)
                        || !ReadFile(h, buf, len, &rd, NULL) || rd != len) {
                        free(buf); buf = NULL;
                    } else buf[len] = 0;
                }
            }
        }
    }
    CloseHandle(h);
    return buf;
}

/* 整镜读入自身 exe；tailOff 返回旧内嵌尾部起点（无尾部为 -1）。
 * 成功返回 malloc 缓冲（调用方 free），失败 NULL */
static unsigned char* ExeReadImage(DWORD *lenOut, LONGLONG *tailOff)
{
    wchar_t exe[MAX_PATH];
    HANDLE h;
    LARGE_INTEGER sz;
    DWORD rd, exeLen;
    unsigned char *img;

    *lenOut = 0;
    *tailOff = -1;
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return NULL;
    h = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 8 || sz.QuadPart > (1 << 26)) {
        CloseHandle(h);
        return NULL;
    }
    exeLen = (DWORD)sz.QuadPart;
    img = (unsigned char*)malloc(exeLen);
    if (!img || !ReadFile(h, img, exeLen, &rd, NULL) || rd != exeLen) {
        free(img);
        CloseHandle(h);
        return NULL;
    }
    CloseHandle(h);
    if (memcmp(img + exeLen - 4, CFG_TAIL_MAGIC, 4) == 0) {
        DWORD oldLen;
        memcpy(&oldLen, img + exeLen - 8, 4);
        if (oldLen > 0 && (LONGLONG)oldLen <= (LONGLONG)exeLen - 8)
            *tailOff = (LONGLONG)exeLen - 8 - oldLen;
    }
    *lenOut = exeLen;
    return img;
}

/* 把 img[0..len) 原子换装为当前 exe（见上方「整机换装」说明）。
 * 接管 img 所有权；成功返回 1 */
static int ExeSwapImage(unsigned char *img, DWORD len)
{
    wchar_t exe[MAX_PATH], tmp[MAX_PATH + 8], dump[MAX_PATH + 8], tdir[MAX_PATH];
    HANDLE h;
    DWORD wr;
    int ok = 0, dumped = 0;

    if (!img || !GetModuleFileNameW(NULL, exe, MAX_PATH)) { free(img); return 0; }
    lstrcpynW(tmp, exe, MAX_PATH); lstrcatW(tmp, L".new");
    lstrcpynW(dump, exe, MAX_PATH); lstrcatW(dump, L".tmp");

    DeleteFileW(tmp);
    h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        ok = WriteFile(h, img, len, &wr, NULL) && wr == len;
        CloseHandle(h);
    }
    free(img);
    if (!ok) return 0;

    /* 旧镜像挪走：优先 %TEMP%（exe 目录不留痕迹），跨盘失败退回同目录 .tmp */
    if (GetTempPathW(MAX_PATH, tdir)) {
        lstrcatW(tdir, L"LiteTune_old.exe");
        if (MoveFileExW(exe, tdir, MOVEFILE_REPLACE_EXISTING)) {
            lstrcpynW(dump, tdir, MAX_PATH);
            dumped = 1;
        }
    }
    if (!dumped) {
        DeleteFileW(dump);
        if (!MoveFileExW(exe, dump, MOVEFILE_REPLACE_EXISTING)) return 0;
    }
    if (!MoveFileExW(tmp, exe, MOVEFILE_REPLACE_EXISTING)) {
        MoveFileExW(dump, exe, MOVEFILE_REPLACE_EXISTING);   /* 尽力回滚改名 */
        return 0;
    }
    if (!dumped) SetFileAttributesW(dump, FILE_ATTRIBUTE_HIDDEN);
    return 1;
}

/* 把配置文本写进自身 exe 尾部（有旧尾部则原地覆盖，没有则追加到文件末尾） */
static int CfgTailWrite(const char *data, DWORD len)
{
    unsigned char *img, *ni;
    DWORD exeLen, base, nl;
    LONGLONG tailOff;

    if (!data || len == 0) return 0;
    img = ExeReadImage(&exeLen, &tailOff);
    if (!img) return 0;
    /* 新镜像 = 截掉旧尾部 + 新配置 + 长度 + 魔数 */
    base = (tailOff >= 0) ? (DWORD)tailOff : exeLen;
    nl = base + len + 8;
    ni = (unsigned char*)malloc(nl);
    if (!ni) { free(img); return 0; }
    memcpy(ni, img, base);
    memcpy(ni + base, data, len);
    memcpy(ni + base + len, &len, 4);
    memcpy(ni + base + len + 4, CFG_TAIL_MAGIC, 4);
    free(img);
    return ExeSwapImage(ni, nl);
}

/* 写内嵌配置并读回校验；写失败或校验不符返回 0 */
static int CfgTailWriteVerified(const char *cfg, DWORD len)
{
    char *v;
    int ok = 0;
    if (!CfgTailWrite(cfg, len)) return 0;
    v = CfgTailRead();
    if (v) {
        ok = (len == strlen(v) && memcmp(v, cfg, len) == 0);
        free(v);
    }
    return ok;
}

/* 整段文本覆盖写入文件（失败返回 0）；配置/导出落盘统一走这里 */
static int WriteTextFile(const wchar_t *path, const char *data, DWORD len)
{
    FILE *f = _wfsopen(path, L"wb", _SH_DENYNO);
    int ok = 0;
    if (!f) return 0;
    if ((DWORD)fwrite(data, 1, len, f) == len) ok = 1;
    fclose(f);
    return ok;
}

/* 外挂配置文件的完整路径（exe 同目录 feeds.ini） */
static void CfgExternalPath(wchar_t *out, int outMax)
{
    ExeDir(out, outMax);
    wcscat_s(out, (size_t)outMax, L"feeds.ini");
}

/* 剥离自身 exe 尾部的内嵌配置（切换到外挂模式时调用），走与 CfgTailWrite 相同的
 * 整机换装流程。本就无尾部时视为成功；失败返回 0（不阻断，外挂 ini 仍生效） */
static int CfgStripTail(void)
{
    unsigned char *img;
    DWORD exeLen, base;
    LONGLONG tailOff;

    img = ExeReadImage(&exeLen, &tailOff);
    if (!img) return 0;
    base = (tailOff >= 0) ? (DWORD)tailOff : exeLen;
    if (base == exeLen) { free(img); return 1; }   /* 本就无尾部 */
    return ExeSwapImage(img, base);
}

/* ---------- 配置文本动态缓冲 ---------- */
typedef struct { char *p; size_t len, cap; } StrBuf;

/* 追加一段格式化文本（单行 < 1KB；内存不足时丢该行保主体） */
static void SbAddf(StrBuf *sb, const char *fmt, ...)
{
    char tmp[1024];
    va_list ap; int n;
    va_start(ap, fmt);
    n = _vsnprintf(tmp, sizeof(tmp) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) { tmp[sizeof(tmp) - 1] = 0; n = (int)strlen(tmp); }   /* 截断保护 */
    if (n <= 0) return;
    if (sb->len + (size_t)n + 1 > sb->cap) {
        size_t nc = sb->cap ? sb->cap * 2 : 4096;
        char *np;
        while (nc < sb->len + (size_t)n + 1) nc *= 2;
        np = (char*)realloc(sb->p, nc);
        if (!np) return;
        sb->p = np; sb->cap = nc;
    }
    memcpy(sb->p + sb->len, tmp, (size_t)n);
    sb->len += (size_t)n;
    sb->p[sb->len] = 0;
}

/* 配置里的 lasttab（上次选中的分类哈希）：整份配置读完再解析，顺序无关 */
static unsigned int g_lastTabHash = 0;
static int g_lastTabApplied = 0;   /* 首次整表加载时应用一次，避免被后续刷新覆盖 */

/* 解析单行配置（就地修改缓冲）：key=value 或 [feeds] 段的裸 URL */
static void ParseConfigLine(char *line)
{
    char *s = line, *eq;
    size_t n;
    if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
        s += 3;
    while (*s == ' ' || *s == '\t') s++;
    n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t'))
        s[--n] = 0;
    if (*s == 0 || *s == '#' || *s == ';' || *s == '[') return;

    eq = strchr(s, '=');
    if (eq) {
        char *val = eq + 1;
        *eq = 0;
        while (eq > s && (eq[-1]==' '||eq[-1]=='\t')) { eq--; *eq = 0; }
        if (strcmp(s, "sort") == 0) ParseSortValue(val);
        else if (strcmp(s, "w1") == 0) g_w1perm = atoi(val);
        else if (strcmp(s, "w2") == 0) g_w2perm = atoi(val);
        else if (strcmp(s, "deschide") == 0) g_descHidden = (atoi(val) != 0);
        else if (strcmp(s, "vol") == 0) { g_volume = atoi(val); if (g_volume < 0) g_volume = 0; if (g_volume > 100) g_volume = 100; }
        else if (strcmp(s, "winw") == 0) g_winW = atoi(val);
        else if (strcmp(s, "winh") == 0) g_winH = atoi(val);
        else if (strcmp(s, "winx") == 0) g_winX = atoi(val);
        else if (strcmp(s, "winy") == 0) g_winY = atoi(val);
        else if (strcmp(s, "subwin") == 0) {
            if (sscanf(val, "%d,%d,%d,%d", &g_subX, &g_subY, &g_subW, &g_subH) != 4)
                g_subX = g_subY = g_subW = g_subH = 0;
        }
        else if (strcmp(s, "cw0") == 0) g_colW[0] = atoi(val);
        else if (strcmp(s, "cw1") == 0) g_colW[1] = atoi(val);
        else if (strcmp(s, "cw2") == 0) g_colW[2] = atoi(val);
        else if (strcmp(s, "font") == 0) g_fontLevel = atoi(val);
        else if (strcmp(s, "dark") == 0) g_darkMode = (atoi(val) != 0);
        else if (strcmp(s, "lang") == 0) g_lang = (strcmp(val, "en") == 0) ? 1 : 0;
        else if (strcmp(s, "subon") == 0) g_subEnabled = (atoi(val) != 0);
        else if (strcmp(s, "speed") == 0) { g_speed = atoi(val); if (g_speed < 50) g_speed = 100; if (g_speed > 300) g_speed = 100; }
        else if (strcmp(s, "resume") == 0) { g_resumeSec = atoll(val); if (g_resumeSec < 0) g_resumeSec = 0; }
        else if (strcmp(s, "resumeurl") == 0) { free(g_resumeUrl); g_resumeUrl = U8ToW(val); }
        else if (strcmp(s, "resumekind") == 0) { g_resumeKind = atoi(val); }
        else if (strcmp(s, "resumeplay") == 0) { g_resumePaused = (atoi(val) == 0); }
        else if (strcmp(s, "lastep") == 0) {
            /* 格式 lastep=<hash hex>,<sec>,<utf8url 余下整行> */
            unsigned int h; long long sec;
            char *c1 = strchr(val, ',');
            if (c1) {
                char *c2;
                *c1 = 0; c2 = strchr(c1 + 1, ',');
                if (c2) {
                    wchar_t *w;
                    *c2 = 0;
                    h = (unsigned int)strtoul(val, NULL, 16);
                    sec = atoll(c1 + 1);
                    if (h != 0 && sec >= 0 && (w = U8ToW(c2 + 1)) != NULL) {
                        LastEpSet(h, w, sec);
                        free(w);
                    }
                }
            }
        }
        else if (strcmp(s, "seenep") == 0) {
            /* 格式 seenep=<hash hex>,<hi>,<lo>（dateKey 拆两个 32 位存储） */
            char *c1 = strchr(val, ',');
            if (c1) {
                char *c2;
                *c1 = 0; c2 = strchr(c1 + 1, ',');
                if (c2) {
                    unsigned int h, hi, lo;
                    *c2 = 0;
                    h  = (unsigned int)strtoul(val, NULL, 16);
                    hi = (unsigned int)strtoul(c1 + 1, NULL, 10);
                    lo = (unsigned int)strtoul(c2 + 1, NULL, 10);
                    if (h != 0)
                        SeenSet(h, ((long long)hi << 32) | (long long)lo);
                }
            }
        }
        else if (strcmp(s, "fav") == 0) {
            /* 格式 fav=<hash hex>,<utf8url 余下整段>（URL 可含逗号，只按第一个逗号切） */
            char *c1 = strchr(val, ',');
            if (c1) {
                unsigned int h;
                wchar_t *w;
                *c1 = 0;
                h = (unsigned int)strtoul(val, NULL, 16);
                w = U8ToW(c1 + 1);
                if (h != 0 && w) { FavSet(h, w, 1); free(w); }
            }
        }
        else if (strcmp(s, "trans") == 0) {
            /* 格式 trans=<hash hex>,<utf8url 余下整段>（手动指定的单集字幕地址） */
            char *c1 = strchr(val, ',');
            if (c1) {
                unsigned int h;
                *c1 = 0;
                h = (unsigned int)strtoul(val, NULL, 16);
                if (h != 0) SubOvSet(h, c1 + 1);
            }
        }
        else if (strcmp(s, "podrefresh") == 0) {
            /* 格式 podrefresh=<hash hex>,<min> */
            char *c1 = strchr(val, ',');
            if (c1) {
                unsigned int h;
                int m;
                *c1 = 0;
                h = (unsigned int)strtoul(val, NULL, 16);
                m = atoi(c1 + 1);
                if (m < 0) m = 0;
                if (m > 1440) m = 1440;
                if (h != 0) PodRefreshSet(h, m);
            }
        }
        else if (strcmp(s, "tab") == 0) {
            /* 格式 tab=<hash hex>|<utf8 分类名> */
            char *bar = strchr(val, '|');
            if (bar && g_tabCount < MAX_TABS) {
                unsigned int h;
                wchar_t *w;
                *bar = 0;
                h = (unsigned int)strtoul(val, NULL, 16);
                w = U8ToW(bar + 1);
                if (h != 0 && w && w[0] && !TabIndexByHash(0, h)) {
                    g_tabs[g_tabCount].hash = h;
                    wcsncpy(g_tabs[g_tabCount].name, w, 23);
                    g_tabs[g_tabCount].name[23] = 0;
                    g_tabCount++;
                }
                free(w);
            }
        }
        else if (strcmp(s, "rtab") == 0) {
            /* 电台分类：格式 rtab=<hash hex>|<utf8 分类名>（与播客的 tab= 平行） */
            char *bar = strchr(val, '|');
            if (bar && g_rtabCount < MAX_TABS) {
                unsigned int h;
                wchar_t *w;
                *bar = 0;
                h = (unsigned int)strtoul(val, NULL, 16);
                w = U8ToW(bar + 1);
                if (h != 0 && w && w[0] && !TabIndexByHash(1, h)) {
                    g_rtabs[g_rtabCount].hash = h;
                    wcsncpy(g_rtabs[g_rtabCount].name, w, 23);
                    g_rtabs[g_rtabCount].name[23] = 0;
                    g_rtabCount++;
                }
                free(w);
            }
        }
        else if (strcmp(s, "podtab") == 0) {
            /* 格式 podtab=<feed hash hex>,<tab hash hex> */
            char *c1 = strchr(val, ',');
            if (c1) {
                unsigned int fh, th;
                *c1 = 0;
                fh = (unsigned int)strtoul(val, NULL, 16);
                th = (unsigned int)strtoul(c1 + 1, NULL, 16);
                if (fh != 0 && th != 0) TabBindSet(0, fh, th);
            }
        }
        else if (strcmp(s, "radiotab") == 0) {
            /* 格式 radiotab=<流地址 hash hex>,<分类 hash hex> */
            char *c1 = strchr(val, ',');
            if (c1) {
                unsigned int fh, th;
                *c1 = 0;
                fh = (unsigned int)strtoul(val, NULL, 16);
                th = (unsigned int)strtoul(c1 + 1, NULL, 16);
                if (fh != 0 && th != 0) TabBindSet(1, fh, th);
            }
        }
        else if (strcmp(s, "lastcat") == 0) {
            /* 上次选中的分类：只记哈希，整份配置读完再解析（顺序无关）。
             * 注意键名不能用 lasttab —— 那个已经是“上次的播客/电台页” */
            g_lastTabHash = (unsigned int)strtoul(val, NULL, 16);
        }
        else if (strcmp(s, "lastrtab") == 0) {
            g_lastRTabHash = (unsigned int)strtoul(val, NULL, 16);
        }
        else if (strcmp(s, "cachedir") == 0) {
            wchar_t *w = U8ToW(val);
            if (w) { wcsncpy(g_cacheDir, w, MAX_PATH - 1); g_cacheDir[MAX_PATH - 1] = 0; free(w); }
        }
        else if (strcmp(s, "cachedays") == 0) {
            g_cacheDays = atoi(val);
            if (g_cacheDays < 0) g_cacheDays = 0;
        }
        else if (strcmp(s, "autorefresh") == 0) {
            g_autoRefreshMin = atoi(val);
            if (g_autoRefreshMin < 0) g_autoRefreshMin = 0;
        }
        else if (strcmp(s, "traysound") == 0) {
            g_traySound = (atoi(val) != 0);
        }
        else if (strcmp(s, "radiobuf") == 0) {
            g_radioBufMs = atoi(val);
            if (g_radioBufMs < 1000) g_radioBufMs = 1000;
            if (g_radioBufMs > 30000) g_radioBufMs = 30000;
        }
        else if (strcmp(s, "prebufpct") == 0) {
            g_prebufPct = atoi(val);
            if (g_prebufPct < 5) g_prebufPct = 5;
            if (g_prebufPct > 95) g_prebufPct = 95;
        }
        else if (strcmp(s, "prebuf") == 0) {
            /* 旧版配置是绝对毫秒：按默认 5 秒容量折算成百分比 */
            int ms = atoi(val);
            if (ms > 0) {
                g_prebufPct = ms * 100 / RADIO_BUF_DEFAULT_MS;
                if (g_prebufPct < 5) g_prebufPct = 5;
                if (g_prebufPct > 95) g_prebufPct = 95;
            }
        }
        else if (strcmp(s, "recondelay") == 0) {
            g_reconnectDelayMs = atoi(val);
            if (g_reconnectDelayMs < 0) g_reconnectDelayMs = 2000;
            if (g_reconnectDelayMs > 60000) g_reconnectDelayMs = 60000;
        }
        else if (strcmp(s, "reconmax") == 0) {
            g_reconnectMax = atoi(val);
            if (g_reconnectMax < -1) g_reconnectMax = -1;
            if (g_reconnectMax > 100) g_reconnectMax = 100;
        }
        else if (strcmp(s, "lbtoken") == 0) {
            strncpy(g_lbToken, val, 159); g_lbToken[159] = 0;
        }
        else if (strcmp(s, "lbuser") == 0) {
            wchar_t *w = U8ToW(val);
            if (w) { wcsncpy(g_lbUser, w, 63); g_lbUser[63] = 0; free(w); }
        }
        else if (strcmp(s, "lbwradio") == 0)
            LbWlSet(&g_lbWlRadio, &g_lbWlRadioN, &g_lbWlRadioCap,
                    (unsigned int)strtoul(val, NULL, 16), 1);
        else if (strcmp(s, "lbwpod") == 0)
            LbWlSet(&g_lbWlPod, &g_lbWlPodN, &g_lbWlPodCap,
                    (unsigned int)strtoul(val, NULL, 16), 1);
        else if (strcmp(s, "radio") == 0) {
            /* 格式 radio=<utf8台名>\t<utf8流地址> */
            char *tab = strchr(val, '\t');
            if (tab) {
                wchar_t *nm, *u;
                *tab = 0;
                nm = U8ToW(val);
                u = U8ToW(tab + 1);
                if (u) { AddRadio(nm, u); free(u); }
                free(nm);
            }
        }
        else if (strcmp(s, "hist") == 0) {
            /* radio hist 已迁移到 cache\radio_hist.txt，ini 里的 hist= 行忽略 */
        }
        else if (strcmp(s, "radiocur") == 0) {
            wchar_t *w = U8ToW(val);
            if (w) { wcsncpy(g_radioCurUrl, w, 511); g_radioCurUrl[511] = 0; free(w); }
        }
        else if (strcmp(s, "radioactive") == 0) {
            g_radioActiveCfg = (atoi(val) != 0);
        }
        else if (strcmp(s, "lasttab") == 0) {
            g_startTab = atoi(val);
        }
        else if (strcmp(s, "radiosort") == 0) {
            g_radioHistSort = atoi(val) ? 1 : 0;
        }
        else if (strcmp(s, "radiosortdir") == 0) {
            g_radioHistDir = atoi(val) < 0 ? -1 : 1;
        }
    } else if (strstr(s, "://")) {
        AddFeedUrl(s);   /* [feeds] 段或旧 txt 的裸 URL */
    }
}

/* 整份文本读完后再解析 lasttab（分类行可能在前也可能在后） */
static void PodTabResolveLast(void)
{
    g_curTab = TabIndexByHash(0, g_lastTabHash);
    if (g_curTab > g_tabCount) g_curTab = 0;
    g_curRTab = TabIndexByHash(1, g_lastRTabHash);
    if (g_curRTab > g_rtabCount) g_curRTab = 0;
}

/* 解析内存中的整份配置文本（exe 尾部载荷），按 \n 拆行复用 ParseConfigLine */
static void ParseConfigMem(char *buf)
{    char *p = buf;
    while (p && *p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        ParseConfigLine(p);
        if (!nl) break;
        p = nl + 1;
    }
    PodTabResolveLast();
}

/* 检查配置文本开头是否为 "; LiteTune config" 标记（本程序导出/保存的 ini）。
 * 仅凭标记识别，不认识的文件一律不碰 */
static int MemHasCfgMarker(const char *buf)
{
    const char *s = buf;
    if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB
        && (unsigned char)s[2] == 0xBF) s += 3;   /* UTF-8 BOM */
    return strncmp(s, "; LiteTune config", 17) == 0;
}

/* ---- 首启弹窗：选语言 + 选配置存储方式 ----
 * 主窗口尚未创建、g_lang 仍是默认值时弹出。顶部 中文/English 按钮点选即切换
 * 本弹窗文案（并把 g_lang 定为该语言，稍后建窗即用此语言）；底部两个按钮
 * 选定存储方式。关闭对话框按「内嵌」处理。 */
#define ID_FR_ZH   1
#define ID_FR_EN   2
#define ID_FR_BODY 3
#define ID_FR_EMB  4
#define ID_FR_EXT  5

static int g_frResult = 0;   /* 1=外挂 feeds.ini 0=内嵌 exe 尾部 -1=用户关窗（退出程序） */
static int g_skipStartup = 0;   /* 首启弹窗被关闭：放弃启动，wWinMain 直接退出 */

/* 按当前 g_lang 刷新本弹窗内的文案 */
static void FrRelabel(HWND h)
{
    SetWindowTextW(GetDlgItem(h, ID_FR_BODY), tr(TR_CFGMODE_BODY));
    SetWindowTextW(GetDlgItem(h, ID_FR_EMB), tr(TR_M_CFG_EMB));
    SetWindowTextW(GetDlgItem(h, ID_FR_EXT), tr(TR_M_CFG_EXT));
}

static LRESULT CALLBACK FirstRunProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    LRESULT r;
    if (DarkDlgMsg(h, msg, wp, lp, &r)) return r;

    switch (msg) {
    case WM_CREATE: {
        UINT bs = WS_CHILD | WS_VISIBLE | WS_TABSTOP;
        HFONT f = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        HWND c;
        if (g_darkMode) bs |= BS_OWNERDRAW;   /* 暗色按钮自绘 */
        c = CreateWindowExW(0, L"BUTTON", tr(TR_LANG_ZH), bs | BS_PUSHBUTTON,
            12, 12, 84, 28, h, (HMENU)(INT_PTR)ID_FR_ZH, NULL, NULL);
        SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
        c = CreateWindowExW(0, L"BUTTON", tr(TR_LANG_EN), bs | BS_PUSHBUTTON,
            102, 12, 96, 28, h, (HMENU)(INT_PTR)ID_FR_EN, NULL, NULL);
        SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
        c = CreateWindowExW(0, L"STATIC", tr(TR_CFGMODE_BODY),
            WS_CHILD | WS_VISIBLE | SS_LEFT,
            12, 52, 436, 128, h, (HMENU)(INT_PTR)ID_FR_BODY, NULL, NULL);
        SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
        c = CreateWindowExW(0, L"BUTTON", tr(TR_M_CFG_EMB), bs | BS_DEFPUSHBUTTON,
            42, 190, 180, 30, h, (HMENU)(INT_PTR)ID_FR_EMB, NULL, NULL);
        SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
        c = CreateWindowExW(0, L"BUTTON", tr(TR_M_CFG_EXT), bs | BS_PUSHBUTTON,
            238, 190, 180, 30, h, (HMENU)(INT_PTR)ID_FR_EXT, NULL, NULL);
        SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
        return 0;
    }
    case WM_COMMAND:
        if (HIWORD(wp) != BN_CLICKED) return 0;
        if (LOWORD(wp) == ID_FR_ZH || LOWORD(wp) == ID_FR_EN) {
            int nl = (LOWORD(wp) == ID_FR_EN) ? 1 : 0;
            if (nl != g_lang) { g_lang = nl; FrRelabel(h); }
            return 0;
        }
        if (LOWORD(wp) == ID_FR_EMB || LOWORD(wp) == ID_FR_EXT) {
            g_frResult = (LOWORD(wp) == ID_FR_EXT) ? 1 : 0;
            DestroyWindow(h);
            return 0;
        }
        return 0;
    case WM_CLOSE:
        g_frResult = -1;   /* 关闭 = 什么都不做，退出程序 */
        DestroyWindow(h);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* 模态弹出首启弹窗，返回 1=外挂 0=内嵌 -1=用户关闭弹窗（应退出程序） */
static int AskFirstRunMode(void)
{
    static const wchar_t *FR_CLASS = L"LpFirstRun";
    HWND d;

    RegDlgClass(FR_CLASS, FirstRunProc);
    g_frResult = 0;
    {
        RECT wr = { 0, 0, 460, 232 };
        AdjustWindowRectEx(&wr, WS_POPUP | WS_CAPTION | WS_SYSMENU,
                           FALSE, WS_EX_DLGMODALFRAME);
        d = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, FR_CLASS,
            L"LiteTune", WS_POPUP | WS_CAPTION | WS_SYSMENU,
            0, 0, wr.right - wr.left, wr.bottom - wr.top,
            NULL, NULL, GetModuleHandleW(NULL), NULL);
    }
    if (!d) return 0;

    /* 此刻主窗口还没建：CenterDlg 回退到屏幕工作区居中 */
    CenterDlg(d);
    RunModalDlg(d, NULL, 0);
    return g_frResult;
}

/* 检查文件开头是否带 LiteTune 配置标记（只读前 64 字节） */
static int FileHasCfgMarker(const wchar_t *path)
{
    FILE *f = _wfsopen(path, L"rb", _SH_DENYNO);
    char buf[64];
    if (!f) return 0;
    {
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = 0;
    }
    fclose(f);
    return MemHasCfgMarker(buf);
}

/* 只在程序启动时调用一次（读取订阅与全部界面设置）；
 * 运行期间的增删/排序/刷新都在内存里进行，退出时由 SaveConfig 统一写回。
 * 配置来源由磁盘现状决定：同目录 feeds.ini（外挂）> exe 尾部内嵌；两者皆无
 * 则首启询问用户选哪种，此后一律以文件现状为准（模式不写进配置本身） */
static void LoadConfig(void)
{
    wchar_t iniPath[MAX_PATH];
    FILE *f;
    char line[MAX_FEED_LINE];
    int i;
    char *tailCfg;

    for (i = 0; i < g_feedUrlCount; i++) free(g_feedUrls[i]);
    free(g_feedUrls);
    g_feedUrls = NULL; g_feedUrlCount = 0;
    g_sortCol = SORT_DATE; g_sortDir = -1;
    g_radioHistSort = 0; g_radioHistDir = 1;
    g_w1perm = 323; g_w2perm = 383;
    g_volume = 80; g_winW = 480; g_winH = 360;
    g_colW[0] = 110; g_colW[1] = 88; g_colW[2] = 44;
    g_fontLevel = 0;
    g_darkMode = 1;
    g_lang = 1;
    g_speed = 100;
    g_cfgExternal = 0;
    g_autoRefreshMin = 60;
    g_traySound = 1;
    g_radioBufMs = RADIO_BUF_DEFAULT_MS;
    g_prebufPct = 75;
    g_reconnectDelayMs = 2000;
    g_reconnectMax = 3;
    g_lbToken[0] = 0;
    g_lbUser[0] = 0;
    g_lbWlRadioN = 0; g_lbWlPodN = 0;
    LbCancelTrack();
    free(g_resumeUrl); g_resumeUrl = NULL;
    g_resumeSec = 0;
    g_resumePaused = 0;
    LastEpFreeAll();
    SeenFreeAll();
    FavFreeAll();
    SubOvFreeAll();
    PodRefreshFreeAll();

    /* 上次保存残留的改名副本（此时已无占用），顺手删除 */
    {
        wchar_t exe[MAX_PATH], tmp[MAX_PATH + 8], tdir[MAX_PATH];
        if (GetModuleFileNameW(NULL, exe, MAX_PATH)) {
            lstrcpynW(tmp, exe, MAX_PATH); lstrcatW(tmp, L".tmp");
            DeleteFileW(tmp);
            lstrcpynW(tmp, exe, MAX_PATH); lstrcatW(tmp, L".new");
            DeleteFileW(tmp);
        }
        if (GetTempPathW(MAX_PATH, tdir)) {
            lstrcatW(tdir, L"LiteTune_old.exe");
            DeleteFileW(tdir);
        }
    }

    /* 1) 同目录 feeds.ini 存在 = 外挂模式（内嵌尾部一律作废） */
    CfgExternalPath(iniPath, MAX_PATH);
    if (FileHasCfgMarker(iniPath)) {
        g_cfgExternal = 1;
        f = _wfsopen(iniPath, L"rb", _SH_DENYNO);
        if (f) {
            while (fgets(line, sizeof(line), f)) ParseConfigLine(line);
            fclose(f);
        }
        PodTabResolveLast();
    } else if ((tailCfg = CfgTailRead()) != NULL) {
        /* 2) 无 ini，有内嵌尾部 = 内嵌模式 */
        g_cfgExternal = 0;
        ParseConfigMem(tailCfg);
        free(tailCfg);
    } else {
        /* 3) 首次运行（既无 ini 也无内嵌配置）：弹首启弹窗，选语言 + 选存储方式。
         *    用户关窗 = 放弃启动 */
        g_cfgExternal = AskFirstRunMode();
        if (g_cfgExternal < 0) { g_skipStartup = 1; return; }
    }

    if (g_w1perm < 100 || g_w1perm > 800) g_w1perm = 323;
    if (g_w2perm < 100 || g_w2perm > 800) g_w2perm = 383;
    if (g_winW < 480) g_winW = 480;
    if (g_winH < 360) g_winH = 360;
    if (g_winW > 4000) g_winW = 4000;
    if (g_winH > 2400) g_winH = 2400;
    {
        /* 多显示器安全：如果保存的窗口位置完全在主屏幕外，放弃用它 */
        int scrW = GetSystemMetrics(SM_CXSCREEN);
        int scrH = GetSystemMetrics(SM_CYSCREEN);
        if (g_winX != CW_USEDEFAULT && g_winY != CW_USEDEFAULT) {
            if (g_winX < -g_winW + 40 || g_winX > scrW - 40 ||
                g_winY < -g_winH + 40 || g_winY > scrH - 40) {
                g_winX = CW_USEDEFAULT; g_winY = CW_USEDEFAULT;
            }
        }
    }
    /* 字幕窗：尺寸过小或完全落在所有显示器外就回默认右下角 */
    if (g_subW < 200 || g_subH < 40) {
        g_subX = g_subY = g_subW = g_subH = 0;
    } else {
        RECT r;
        SetRect(&r, g_subX, g_subY, g_subX + g_subW, g_subY + g_subH);
        if (!MonitorFromRect(&r, MONITOR_DEFAULTTONULL))
            g_subX = g_subY = g_subW = g_subH = 0;
    }
    {
        static const int defCw[3] = { 110, 88, 44 };
        int ci;
        for (ci = 0; ci < 3; ci++)
            if (g_colW[ci] < 30 || g_colW[ci] > 2000) g_colW[ci] = defCw[ci];
    }
    if (g_fontLevel < 0 || g_fontLevel > 2) g_fontLevel = 0;
}

static const char *SortColName(void)
{
    return g_sortCol == SORT_TITLE ? "title" : g_sortCol == SORT_DATE ? "date" : "duration";
}

/* 组装当前配置文本（唯一生成处：exe 尾部写盘与「导出配置」共用）。
 * 返回 malloc 缓冲（调用方 free），失败返回 NULL，*lenOut 收字节数 */
static char *BuildConfigText(DWORD *lenOut)
{
    StrBuf sb;
    int i;

    sb.p = NULL; sb.len = 0; sb.cap = 0;
    SbAddf(&sb, "; LiteTune config\n");
    SbAddf(&sb, "; Add one RSS feed URL per line under [feeds]\n");
    SbAddf(&sb, "\n[settings]\n");
    SbAddf(&sb, "sort=%s:%s\n", SortColName(), g_sortDir > 0 ? "asc" : "desc");
    SbAddf(&sb, "w1=%d\n", g_w1perm);
    SbAddf(&sb, "w2=%d\n", g_w2perm);
    if (g_descHidden) SbAddf(&sb, "deschide=1\n");
    SbAddf(&sb, "cw0=%d\n", g_colW[0]);
    SbAddf(&sb, "cw1=%d\n", g_colW[1]);
    SbAddf(&sb, "cw2=%d\n", g_colW[2]);
    SbAddf(&sb, "vol=%d\n", g_volume);
    SbAddf(&sb, "font=%d\n", g_fontLevel);
    SbAddf(&sb, "dark=%d\n", g_darkMode);
    SbAddf(&sb, "lang=%s\n", g_lang ? "en" : "zh");
    SbAddf(&sb, "subon=%d\n", g_subEnabled);
    SbAddf(&sb, "speed=%d\n", g_speed);
    SbAddf(&sb, "winw=%d\n", g_winW);
    SbAddf(&sb, "winh=%d\n", g_winH);
    SbAddf(&sb, "winx=%d\n", g_winX);
    SbAddf(&sb, "winy=%d\n", g_winY);
    if (g_subW > 0 && g_subH > 0)
        SbAddf(&sb, "subwin=%d,%d,%d,%d\n", g_subX, g_subY, g_subW, g_subH);
    if (g_cacheDir[0]) {
        char *u8 = WToU8(g_cacheDir);
        if (u8) { SbAddf(&sb, "cachedir=%s\n", u8); free(u8); }
    }
    if (g_cacheDays != 30)   /* 默认 30 天不写入，保持配置干净 */
        SbAddf(&sb, "cachedays=%d\n", g_cacheDays);
    if (g_autoRefreshMin != 60)   /* 默认 60 分钟不写入 */
        SbAddf(&sb, "autorefresh=%d\n", g_autoRefreshMin);
    if (!g_traySound) SbAddf(&sb, "traysound=0\n");   /* 默认开，仅关时记录 */
    if (g_radioBufMs != RADIO_BUF_DEFAULT_MS) SbAddf(&sb, "radiobuf=%d\n", g_radioBufMs);
    if (g_prebufPct != 75) SbAddf(&sb, "prebufpct=%d\n", g_prebufPct);
    if (g_reconnectDelayMs != 2000) SbAddf(&sb, "recondelay=%d\n", g_reconnectDelayMs);
    if (g_reconnectMax != 3) SbAddf(&sb, "reconmax=%d\n", g_reconnectMax);
    if (g_lbToken[0]) {
        int i;
        char *u8;
        SbAddf(&sb, "lbtoken=%s\n", g_lbToken);
        u8 = WToU8(g_lbUser);
        if (u8) { SbAddf(&sb, "lbuser=%s\n", u8); free(u8); }
        for (i = 0; i < g_lbWlRadioN; i++) SbAddf(&sb, "lbwradio=%x\n", g_lbWlRadio[i]);
        for (i = 0; i < g_lbWlPodN; i++)   SbAddf(&sb, "lbwpod=%x\n", g_lbWlPod[i]);
    }

    SbAddf(&sb, "\n[lastplayed]\n");
    /* 续播记忆：明确记录最后在播的是播客(1)还是电台(2)，与退出时停在哪个页签无关。
     * 电台在播时绝不写播客续播，避免把旧剧集 URL 配上台的当前位置。 */
    {
        int kind = g_radioActiveCfg ? 2 : ((g_playUrl && g_playState != 0) ? 1 : 0);
        if (kind) SbAddf(&sb, "resumekind=%d\n", kind);
        if (kind == 1) {
            long long pos = PlayerGet100ns(0);
            char *u8;
            if (pos < 0) pos = 0;
            SbAddf(&sb, "resume=%d\n", (int)(pos / 10000000LL));
            SbAddf(&sb, "resumeplay=%d\n", g_playState == 1 ? 1 : 0);
            u8 = WToU8(g_playUrl);
            if (u8) { SbAddf(&sb, "resumeurl=%s\n", u8); free(u8); }
            /* 退出时刻把当前剧集精确写入每播客标记（订阅视图才记） */
            if (g_playPod >= 0 && g_playPod < g_podCount &&
                g_pods[g_playPod].feedUrl)
                LastEpSet(LastEpHash(g_pods[g_playPod].feedUrl), g_playUrl,
                          pos / 10000000LL);
        }
    }
    /* 每播客“上次听到哪”：行数=订阅数，体积极小 */
    {
        int li;
        for (li = 0; li < g_lastEpCount; li++) {
            if (g_lastEps[li].epUrl && g_lastEps[li].hash != 0) {
                char *u8 = WToU8(g_lastEps[li].epUrl);
                if (u8) {
                    SbAddf(&sb, "lastep=%x,%d,%s\n",
                           g_lastEps[li].hash, (int)g_lastEps[li].sec, u8);
                    free(u8);
                }
            }
        }
    }
    /* 每播客收藏的剧集（fav=<hash>,<utf8url>，URL 可含逗号，解析按第一个逗号切） */
    SbAddf(&sb, "\n[favorites]\n");
    {
        int li;
        for (li = 0; li < g_favCount; li++) {
            if (g_favs[li].hash != 0 && g_favs[li].epUrl) {
                char *u8 = WToU8(g_favs[li].epUrl);
                if (u8) {
                    SbAddf(&sb, "fav=%x,%s\n", g_favs[li].hash, u8);
                    free(u8);
                }
            }
        }
    }
    /* 手动指定的单集字幕地址（trans=<hash>,<utf8url>） */
    SbAddf(&sb, "\n[transcripts]\n");
    {
        int li;
        for (li = 0; li < g_subOvCount; li++)
            if (g_subOvs[li].hash != 0 && g_subOvs[li].url)
                SbAddf(&sb, "trans=%x,%s\n", g_subOvs[li].hash, g_subOvs[li].url);
    }
    /* 每播客“已看”水位（新剧集角标），dateKey 拆两个 32 位写 */
    SbAddf(&sb, "\n[seen]\n");
    {
        int li;
        for (li = 0; li < g_seenEpCount; li++) {
            if (g_seenEps[li].hash != 0 && g_seenEps[li].seenKey > 0) {
                SbAddf(&sb, "seenep=%x,%u,%u\n", g_seenEps[li].hash,
                       (unsigned int)((unsigned long long)g_seenEps[li].seenKey >> 32),
                       (unsigned int)(g_seenEps[li].seenKey & 0xFFFFFFFFu));
            }
        }
    }
    /* 每播客自动刷新间隔（podrefresh=<hash>,<min>；跟随全局不写） */
    SbAddf(&sb, "\n[podrefresh]\n");
    {
        int li;
        for (li = 0; li < g_podRefCount; li++)
            if (g_podRefs[li].hash != 0)
                SbAddf(&sb, "podrefresh=%x,%d\n",
                       g_podRefs[li].hash, g_podRefs[li].min);
    }

    /* 自定义分类：tab=<hash>|<utf8 名>；podtab=<feed hash>,<tab hash>
     * 电台分类同段存放：rtab= / radiotab= / lastrtab */
    SbAddf(&sb, "\n[tabs]\n");
    {
        int ti;
        for (ti = 0; ti < g_tabCount; ti++) {
            char *n8 = WToU8(g_tabs[ti].name);
            if (n8) { SbAddf(&sb, "tab=%x|%s\n", g_tabs[ti].hash, n8); free(n8); }
        }
        /* 只写还存在的订阅与分类：删订阅/删分类留下的孤儿绑定不回写 */
        for (ti = 0; ti < g_podTabBindN; ti++) {
            if (!TabExists(0, g_podTabBinds[ti].tab)) continue;
            if (!HashBelongsToPod(g_podTabBinds[ti].feed)) continue;
            SbAddf(&sb, "podtab=%x,%x\n",
                   g_podTabBinds[ti].feed, g_podTabBinds[ti].tab);
        }
        /* 记住上次选中的分类（键名 lastcat：0 = 全部） */
        SbAddf(&sb, "lastcat=%x\n",
               (g_curTab >= 1 && g_curTab <= g_tabCount)
                   ? g_tabs[g_curTab - 1].hash : 0);
        for (ti = 0; ti < g_rtabCount; ti++) {
            char *n8 = WToU8(g_rtabs[ti].name);
            if (n8) { SbAddf(&sb, "rtab=%x|%s\n", g_rtabs[ti].hash, n8); free(n8); }
        }
        for (ti = 0; ti < g_radioTabBindN; ti++) {
            if (!TabExists(1, g_radioTabBinds[ti].tab)) continue;
            if (!HashBelongsToRadio(g_radioTabBinds[ti].feed)) continue;
            SbAddf(&sb, "radiotab=%x,%x\n",
                   g_radioTabBinds[ti].feed, g_radioTabBinds[ti].tab);
        }
        SbAddf(&sb, "lastrtab=%x\n",
               (g_curRTab >= 1 && g_curRTab <= g_rtabCount)
                   ? g_rtabs[g_curRTab - 1].hash : 0);
    }

    /* 电台：radio=<名>\t<地址>；曲目历史另存 cache\radio_hist.txt */
    SbAddf(&sb, "\n[radios]\n");
    {
        int ri;
        for (ri = 0; ri < g_radioCount; ri++) {
            char *n8 = WToU8(g_radios[ri].name);
            char *u8 = WToU8(g_radios[ri].url);
            if (n8 && u8) {
                SbAddf(&sb, "radio=%s\t%s\n", n8, u8);   /* hist 已迁到 cache\radio_hist.txt */
            }
            free(n8);
            free(u8);
        }
        if (g_radioCurUrl[0]) {
            char *u8 = WToU8(g_radioCurUrl);
            if (u8) { SbAddf(&sb, "radiocur=%s\n", u8); free(u8); }
        }
        if (g_radioActiveCfg) SbAddf(&sb, "radioactive=1\n");
        SbAddf(&sb, "lasttab=%d\n", g_activeTab);
        SbAddf(&sb, "radiosort=%d\n", g_radioHistSort);
        SbAddf(&sb, "radiosortdir=%d\n", g_radioHistDir);
    }

    SbAddf(&sb, "\n[feeds]\n");
    for (i = 0; i < g_feedUrlCount; i++)
        SbAddf(&sb, "%s\n", g_feedUrls[i]);

    *lenOut = (DWORD)sb.len;
    return sb.p;
}

/* 仅在退出时调用一次：按当前模式分流——外挂直接覆盖写同目录 feeds.ini；
 * 内嵌写进自身 exe 尾部（写后读回校验），失败才回退覆盖写 feeds.ini */
static void SaveConfig(void)
{
    wchar_t iniPath[MAX_PATH];
    DWORD clen = 0;
    char *cfg;

    if (g_skipSave) return;   /* 导入配置后退出：不能让旧内存状态覆盖刚导入的配置 */

    CfgExternalPath(iniPath, MAX_PATH);

    /* 退出前抓取当前窗口外框矩形（最大化/最小化时跳过，保留上次的尺寸位置） */
    if (g_hwnd && IsWindow(g_hwnd)) {
        RECT wr;
        int st = IsIconic(g_hwnd) ? SW_MINIMIZE : IsZoomed(g_hwnd) ? SW_MAXIMIZE : SW_RESTORE;
        if (st == SW_RESTORE && GetWindowRect(g_hwnd, &wr)) {
            g_winX = wr.left;  g_winY = wr.top;
            g_winW = wr.right - wr.left;  g_winH = wr.bottom - wr.top;
        }
    }
    /* 字幕窗位置/大小（隐藏时也抓，下次开启停在原处） */
    if (g_hwndSubBar && IsWindow(g_hwndSubBar)) {
        RECT sr;
        if (GetWindowRect(g_hwndSubBar, &sr)) {
            g_subX = sr.left;  g_subY = sr.top;
            g_subW = sr.right - sr.left;  g_subH = sr.bottom - sr.top;
        }
    }

    /* 退出前回收剧集三列的实际宽度 */
    if (g_listEp) {
        int ci;
        for (ci = 0; ci < 3; ci++) {
            LVCOLUMNW col;
            ZeroMemory(&col, sizeof(col));
            col.mask = LVCF_WIDTH;
            if (SendMessageW(g_listEp, LVM_GETCOLUMNW, ci, (LPARAM)&col))
                g_colW[ci] = col.cx;
        }
    }

    cfg = BuildConfigText(&clen);
    if (!cfg) return;

    if (g_cfgExternal) {
        WriteTextFile(iniPath, cfg, clen);   /* 外挂模式：直接写 feeds.ini */
        free(cfg);
        return;
    }

    /* 内嵌模式：写 exe 尾部，写后读回校验 */
    if (CfgTailWriteVerified(cfg, clen)) {
        free(cfg);
        return;
    }
    /* 回退：尾部写失败或校验不符（只读介质/异常），覆盖写 feeds.ini */
    WriteTextFile(iniPath, cfg, clen);
    free(cfg);
}

/* ================= 排序 ================= */
static int EpCmp(const void *pa, const void *pb)
{
    const Episode *a = (const Episode*)pa, *b = (const Episode*)pb;
    int r = 0;
    switch (g_sortCol) {
    case SORT_TITLE:
        r = lstrcmpiW(a->title ? a->title : L"", b->title ? b->title : L"");
        break;
    case SORT_DATE:
        /* dateKey 是 long long，直接相减截断成 int 会溢出翻转 */
        r = (a->dateKey > b->dateKey) - (a->dateKey < b->dateKey);
        break;
    case SORT_PODCAST:
        r = lstrcmpiW(a->author ? a->author : L"", b->author ? b->author : L"");
        break;
    default:         r = a->durationSec - b->durationSec; break;
    }
    if (r == 0) r = a->origIdx - b->origIdx;
    return r * g_sortDir;
}

static void SortPodcast(Podcast *p)
{
    qsort(p->eps, p->epCount, sizeof(Episode), EpCmp);
}

/* 排序重排 eps 数组后，按 URL 找回“正在播放”的剧集下标。
 * 不重定位的话绿色播放标记会停在旧下标对应的行上（看起来标到了别的剧集） */
static void RebindPlayingEp(Podcast *p)
{
    int i;
    Podcast *playing;
    if (g_playPod < 0 || g_playPod > g_podCount || !g_playUrl) return;
    playing = (g_playPod == g_podCount) ? &g_cachePod : &g_pods[g_playPod];
    if (playing != p) return;
    g_playEp = -1;
    for (i = 0; i < p->epCount; i++)
        if (p->eps[i].url && wcscmp(p->eps[i].url, g_playUrl) == 0) {
            g_playEp = i;
            break;
        }
}

/* 封面只用于 48px 列表项和 96px 提示卡；解码时就把最长边缩到 128
 * （96×96×4≈37KB 是峰值，128×128×4≈64KB，足够两个场景复用） */
#define COVER_DECODE_MAX 128

/* 内存图像数据解码为 HBITMAP（缩放到显示需要的尺寸） */
static HBITMAP DecodeImageMem(const char *data, DWORD len)
{
    HGLOBAL hMem;
    IStream *stm;
    GpBitmap *bmp = NULL;
    HBITMAP hbmp = NULL;

    hMem = GlobalAlloc(GMEM_MOVEABLE, len);
    if (!hMem) return NULL;
    memcpy(GlobalLock(hMem), data, len);
    GlobalUnlock(hMem);

    if (CreateStreamOnHGlobal(hMem, TRUE, &stm) != S_OK) { GlobalFree(hMem); return NULL; }
    if (GdipCreateBitmapFromStream(stm, &bmp) == 0 && bmp) {
        UINT w = 0, h = 0;
        GdipGetImageWidth((GpImage*)bmp, &w);
        GdipGetImageHeight((GpImage*)bmp, &h);
        if (w > COVER_DECODE_MAX || h > COVER_DECODE_MAX) {
            /* 按最长边等比缩小；GdipGetImageThumbnail 可能直接用内嵌缩略图 */
            UINT tw = COVER_DECODE_MAX, th = COVER_DECODE_MAX;
            GpImage *small = NULL;
            if (w >= h) th = (UINT)((unsigned long long)h * COVER_DECODE_MAX / w);
            else        tw = (UINT)((unsigned long long)w * COVER_DECODE_MAX / h);
            if (tw < 1) tw = 1;
            if (th < 1) th = 1;
            if (GdipGetImageThumbnail((GpImage*)bmp, tw, th, &small, NULL, NULL) == 0 && small) {
                GdipCreateHBITMAPFromBitmap((GpBitmap*)small, &hbmp, 0);
                GdipDisposeImage(small);
            }
        }
        if (!hbmp) GdipCreateHBITMAPFromBitmap(bmp, &hbmp, 0);
        GdipDisposeImage((GpImage*)bmp);
    }
    stm->lpVtbl->Release(stm);
    return hbmp;
}

static void FreePodcast(Podcast *p);   /* 定义在 UI 段，加载线程失败时也要用 */

/* 加载封面图并解码为 HBITMAP；缓存成 cache\<播客名>_<hash>.<原始格式>，
 * 二次启动零网络直接从文件解码；旧版 cover_*.img 读到后顺手改成正确扩展名 */
static HBITMAP LoadCoverImage(const char *url, const wchar_t *title)
{
    DWORD len = 0;
    char *data = NULL;
    HBITMAP hbmp = NULL;
    wchar_t path[MAX_PATH];
    int i;

    if (!url) return NULL;
    path[0] = 0;
    for (i = 0; i < IMG_EXT_N; i++)
        if (UrlCacheFind(LastEpHash(url), L"cover_", kImgExts[i], path, MAX_PATH)) {
            data = ReadWholeFile(path, &len);
            if (data) break;
        }
    if (!data) {
        wchar_t *wurl = U8ToW(url);
        if (!wurl) return NULL;
        data = HttpFetch(wurl, &len, 0, NULL, NULL);
        free(wurl);
        if (data && len > 0)
            WriteMetaCache(url, L"cover_", title, ImageExtFor(data, len), data, len);
    } else if (data && len > 0) {
        /* 旧 .img 缓存：顺手换成真实扩展名 */
        const wchar_t *dot = wcsrchr(path, L'.');
        if (dot && _wcsicmp(dot, L".img") == 0)
            WriteMetaCache(url, L"cover_", title, ImageExtFor(data, len), data, len);
    }
    if (data && len > 0) hbmp = DecodeImageMem(data, len);
    free(data);
    return hbmp;
}

/* ================= 字幕（podcast:transcript，VTT/SRT） ================= */

static void FreeSubCues(void)
{
    int i;
    for (i = 0; i < g_subCueCount; i++) free(g_subCues[i].text);
    free(g_subCues);
    g_subCues = NULL;
    g_subCueCount = 0;
    g_subKind = 0;
    g_subCurIdx = -1;
    g_subShownIdx = -1;
}

/* 去掉 VTT 内联标记：<v SPEAKER_4>、<c.xxx>、<i>/<b>、<00:00:00.000> 之类 */
static void StripVttTags(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (*r == '<') {
            while (*r && *r != '>') r++;
            if (*r == '>') r++;
        } else {
            *w++ = *r++;
        }
    }
    *w = 0;
}

static void AddSubCue(double start, double endT, const char *u8text)
{
    SubCue *nc;
    if (g_subCueCount > 0) {
        SubCue *prev = &g_subCues[g_subCueCount - 1];
        /* 与上一条时间完全重合且文本相同则去重（部分 VTT 会重复） */
        if (prev->start == start && prev->end == endT && prev->text && u8text) {
            wchar_t *pw = U8ToW(u8text);
            if (pw && wcscmp(prev->text, pw) == 0) { free(pw); return; }
            free(pw);
        }
    }
    if (g_subCueCount % 32 == 0) {
        nc = (SubCue*)realloc(g_subCues, (g_subCueCount + 32) * sizeof(SubCue));
        if (!nc) return;
        g_subCues = nc;
    }
    nc = &g_subCues[g_subCueCount];
    nc->start = start;
    nc->end = endT;
    nc->text = u8text ? U8ToW(u8text) : _wcsdup(L"");
    g_subCueCount++;
}

/* 解析时间码 "HH:MM:SS.mmm" / "MM:SS.mmm"（VTT 用 .，SRT 用 ,），返回秒；失败 -1 */
static double ParseTimecode(const char *s)
{
    int a = 0, b = 0, c = 0, ms = 0, n;
    while (*s == ' ' || *s == '\t') s++;
    n = sscanf(s, "%d:%d:%d%*[.,]%d", &a, &b, &c, &ms);
    if (n >= 3) return a * 3600.0 + b * 60.0 + c + ms / 1000.0;
    n = sscanf(s, "%d:%d%*[.,]%d", &a, &b, &ms);
    if (n >= 2) return a * 60.0 + b + ms / 1000.0;
    return -1;
}

/* 解析 VTT/SRT 文本到 g_subCues。data 以 \0 结尾（ReadUrlCache 已追加） */
static void ParseTranscript(const char *data, int len)
{
    const char *p = data, *eof = data + len;
    double start = -1, endT = -1;
    char textBuf[8192];
    int textLen = 0;

    FreeSubCues();
    if (!data || len <= 0) return;

    /* WEBVTT 头不必单独跳过：没有 "-->" 的行在 start<0 时本来就会被忽略；
     * 反过来若按 "\n\n" 找头，遇到 \r\n 换行的文件会整篇丢掉 */

    textBuf[0] = 0;
    /* 必须是 p < eof：文件以换行结尾时 p 会走到 eof，若用 <= 则空行长读、
     * p 不再前进 → 死循环（手动填真实字幕地址后界面卡死的原因） */
    while (p < eof) {
        char line[1024];
        int llen = 0;
        const char *arrow;
        while (p < eof && *p != '\n' && llen < (int)sizeof(line) - 1) line[llen++] = *p++;
        line[llen] = 0;
        if (p < eof) p++;
        while (llen > 0 && line[llen - 1] == '\r') line[--llen] = 0;

        arrow = strstr(line, "-->");
        if (arrow) {
            if (start >= 0) AddSubCue(start, endT, textBuf);
            start = ParseTimecode(line);
            endT = ParseTimecode(arrow + 3);
            if (endT < 0 && start >= 0) endT = start + 5.0;
            textBuf[0] = 0; textLen = 0;
        } else if (llen == 0) {
            if (start >= 0) { AddSubCue(start, endT, textBuf); start = -1; }
        } else if (start >= 0) {
            int room;
            StripVttTags(line);
            llen = (int)strlen(line);
            room = (int)sizeof(textBuf) - textLen - 2;
            if (room > 0) {
                if (textLen > 0) textBuf[textLen++] = '\n';
                if (llen > room) llen = room;
                memcpy(textBuf + textLen, line, llen);
                textLen += llen;
                textBuf[textLen] = 0;
            }
        }
        /* start<0 时的非时间码行（SRT 序号、VTT NOTE/STYLE）直接忽略 */
    }
    if (start >= 0) AddSubCue(start, endT, textBuf);
    g_subKind = 1;   /* 字幕 */
}

/* 解析 Podcasting 2.0 chapters JSON 到 g_subCues。
 * 格式：{"version":"1.0.0","chapters":[{"startTime":0.0,"title":"...","img":"...","url":"..."}]}
 * endTime 缺省时用下一章的 startTime 作边界，最后一章兜底 duration。 */
static void ParseChaptersJson(const char *data, int len)
{
    const char *jend, *chapV, *p;
    int idx, nchap;

    FreeSubCues();
    if (!data || len <= 0) return;
    jend = data + len;

    chapV = JsonFindKey(data, jend, "chapters");
    if (!chapV || *chapV != '[') return;
    jend = JsonSkipValue(chapV);

    nchap = 0;
    p = chapV + 1;
    while (p < jend) {
        const char *objEnd;
        SubCue *nc;
        int found;
        double st;
        wchar_t *title;
        while (p < jend && *p != '{' && *p != ']') p++;
        if (p >= jend || *p == ']') break;
        objEnd = JsonSkipValue(p);
        if (objEnd <= p) break;

        st = JsonGetNumberDouble(p, objEnd, "startTime", &found);
        title = JsonGetTextW(p, objEnd, "title", 0);
        if (found && title && st >= 0) {
            if (nchap % 32 == 0) {
                nc = (SubCue*)realloc(g_subCues, (nchap + 32) * sizeof(SubCue));
                if (!nc) { free(title); return; }
                g_subCues = nc;
            }
            nc = &g_subCues[nchap];
            nc->start = st;
            nc->end = -1.0;
            nc->text = title;
            nchap++;
        } else {
            free(title);
        }
        p = objEnd;
    }
    g_subCueCount = nchap;
    g_subKind = 2;   /* 章节 */

    if (nchap >= 2) {
        /* 简单插入排序（章节数一般 <200） */
        for (idx = 1; idx < nchap; idx++) {
            SubCue key = g_subCues[idx];
            int j = idx - 1;
            while (j >= 0 && g_subCues[j].start > key.start) {
                g_subCues[j + 1] = g_subCues[j];
                j--;
            }
            g_subCues[j + 1] = key;
        }
    }
    /* 填 end：下一章的 start；最后一章兜底 startTime + 3600 */
    for (idx = 0; idx < nchap; idx++) {
        if (idx + 1 < nchap)
            g_subCues[idx].end = g_subCues[idx + 1].start;
        else
            g_subCues[idx].end = g_subCues[idx].start + 3600.0;
    }
}

/* 异步加载字幕：工作线程下载（先查本地 sub_ 缓存 → 网络 trans_ 缓存 → 联网），
 * 完成后 PostMessage 回 UI 线程解析。同一 URL 不重复加载 */
typedef struct {
    char *url;     /* 字幕标识：有 transcriptUrl 则用它，否则用剧集 URL；UI 端校验去重用 */
    char *data;    /* 原始文本（已 \0 结尾），NULL 表示失败 */
    int   len;
    int   isChapters; /* 1=章节 JSON，0=字幕 VTT/SRT */
} SubRaw;

/* 线程参数：剧集 URL（查本地字幕）+ transcript URL（联网下载）+ 落盘路径。
 * subPath 由 UI 线程按标题生成（播客_剧集_<hash>.vtt），线程只负责写 */
typedef struct {
    char *epUrl;
    char *transUrl;
    wchar_t *subPath;
    unsigned int hash;   /* 剧集 URL 哈希，与音频同主名 */
} SubLoadParam;

static DWORD WINAPI TranscriptLoaderThread(LPVOID param)
{
    SubLoadParam *sp = (SubLoadParam*)param;
    SubRaw *sr = (SubRaw*)calloc(1, sizeof(SubRaw));
    if (!sr) {
        free(sp->epUrl); free(sp->transUrl); free(sp->subPath); free(sp);
        return 0;
    }

    sr->url = sp->transUrl ? sp->transUrl : sp->epUrl;   /* 标识，UI 端用于去重校验 */
    {
        DWORD len = 0;
        char *data = NULL;
        wchar_t found[MAX_PATH];

        /* 优先级 1：本地已有字幕（可读名，兼容旧 sub_ 名） */
        if (sp->hash && CacheSubFind(sp->hash, found, MAX_PATH))
            data = ReadWholeFile(found, &len);

        /* 优先级 2：联网下载，落盘成 播客_剧集_<hash>.vtt，下次零网络 */
        if (!data && sp->transUrl && sp->transUrl[0]) {
            wchar_t *wurl = U8ToW(sp->transUrl);
            if (wurl) {
                data = HttpFetch(wurl, &len, 0, NULL, NULL);
                free(wurl);
                if (data && len > 0 && sp->subPath) {
                    FILE *f;
                    EnsureCacheDir();
                    f = _wfopen(sp->subPath, L"wb");
                    if (f) { fwrite(data, 1, len, f); fclose(f); }
                }
            }
        }

        sr->data = data;
        sr->len = (int)len;
    }
    free(sp->subPath);
    /* sr->url 借用 transUrl（优先）或 epUrl，所有权转交 UI 线程释放；
     * 只释放另一个，避免 UI 端 strcmp 用到已释放内存 */
    if (sp->transUrl) free(sp->epUrl);
    free(sp);
    PostMessageW(g_hwnd, WM_APP_SUB_READY, 0, (LPARAM)sr);
    return 0;
}

/* 异步加载字幕：本地 播客_剧集_<hash>.vtt/.srt 优先；没有再用 transcriptUrl
 * 联网下载并落盘成同名文件。epUrlW 为剧集 URL，用来算哈希和做去重标识 */
static void LoadTranscript(const wchar_t *epUrlW, const wchar_t *podTitle,
                           const wchar_t *epTitle, const char *transcriptUrl)
{
    char *epU8;
    const char *key;

    if ((!epUrlW || !epUrlW[0]) && (!transcriptUrl || !transcriptUrl[0])) {
        FreeSubCues();
        free(g_subTransUrl); g_subTransUrl = NULL;
        return;
    }
    epU8 = epUrlW ? WToU8(epUrlW) : NULL;
    /* 用 transcriptUrl 作为去重标识（有则优先），否则用剧集 URL */
    key = (transcriptUrl && transcriptUrl[0]) ? transcriptUrl : epU8;
    if (g_subTransUrl && key && strcmp(g_subTransUrl, key) == 0) { free(epU8); return; }

    free(g_subTransUrl);
    g_subTransUrl = key ? _strdup(key) : NULL;
    {
        SubLoadParam *sp = (SubLoadParam*)calloc(1, sizeof(SubLoadParam));
        if (!sp) { free(epU8); return; }
        sp->epUrl = epU8;
        sp->transUrl = transcriptUrl ? _strdup(transcriptUrl) : NULL;
        sp->hash = (epUrlW && epUrlW[0]) ? CacheUrlHash(epUrlW) : 0;
        if (sp->hash) {
            wchar_t dir[MAX_PATH], base[MAX_PATH];
            size_t bl;
            PodcastAudioDir(dir, MAX_PATH);   /* 字幕与音频同目录，方便整集管理 */
            CacheNameBase(dir, podTitle, epTitle, sp->hash, base, MAX_PATH);
            bl = wcslen(base);
            sp->subPath = (wchar_t*)malloc((bl + 5) * sizeof(wchar_t));
            if (sp->subPath) swprintf(sp->subPath, (int)bl + 5, L"%s.vtt", base);
        }
        {
            HANDLE th = CreateThread(NULL, 0, TranscriptLoaderThread, sp, 0, NULL);
            if (th) CloseHandle(th);
            else { free(sp->epUrl); free(sp->transUrl); free(sp->subPath); free(sp); }
        }
    }
}

/* 章节加载线程参数 */
typedef struct {
    char *chapUrl;           /* podcast:chapters 的 JSON URL */
    wchar_t *chapPath;       /* 本地缓存落盘路径（播客_剧集_<hash>.chapters.json） */
    unsigned int hash;
} ChapLoadParam;

static DWORD WINAPI ChaptersLoaderThread(LPVOID param)
{
    ChapLoadParam *cp = (ChapLoadParam*)param;
    SubRaw *sr = (SubRaw*)calloc(1, sizeof(SubRaw));
    if (!sr) { free(cp->chapUrl); free(cp->chapPath); free(cp); return 0; }

    sr->isChapters = 1;
    sr->url = _strdup(cp->chapUrl);
    {
        DWORD len = 0;
        char *data = NULL;
        wchar_t found[MAX_PATH];

        /* 优先级 1：本地已有 chapters.json */
        if (cp->hash && CacheChaptersFind(cp->hash, found, MAX_PATH))
            data = ReadWholeFile(found, &len);

        /* 优先级 2：联网下载并落盘 */
        if (!data && cp->chapUrl && cp->chapUrl[0]) {
            wchar_t *wurl = U8ToW(cp->chapUrl);
            if (wurl) {
                data = HttpFetch(wurl, &len, 0, NULL, NULL);
                free(wurl);
                if (data && len > 0 && cp->chapPath) {
                    FILE *f;
                    EnsureCacheDir();
                    f = _wfopen(cp->chapPath, L"wb");
                    if (f) { fwrite(data, 1, len, f); fclose(f); }
                }
            }
        }

        sr->data = data;
        sr->len = (int)len;
    }
    free(cp->chapPath);
    free(cp->chapUrl);
    free(cp);
    PostMessageW(g_hwnd, WM_APP_SUB_READY, 0, (LPARAM)sr);
    return 0;
}

/* 异步加载章节 JSON：本地播客_剧集_<hash>.chapters.json 优先；
 * 没有再用 chaptersUrl 联网下载并落盘成同名文件 */
static void LoadChapters(const wchar_t *epUrlW, const wchar_t *podTitle,
                         const wchar_t *epTitle, const char *chaptersUrl)
{
    const char *key;

    if (!chaptersUrl || !chaptersUrl[0]) {
        FreeSubCues();
        free(g_subTransUrl); g_subTransUrl = NULL;
        return;
    }
    key = chaptersUrl;
    if (g_subTransUrl && key && strcmp(g_subTransUrl, key) == 0) return;

    free(g_subTransUrl);
    g_subTransUrl = _strdup(key);
    {
        ChapLoadParam *cp = (ChapLoadParam*)calloc(1, sizeof(ChapLoadParam));
        if (!cp) return;
        cp->chapUrl = _strdup(chaptersUrl);
        cp->hash = (epUrlW && epUrlW[0]) ? CacheUrlHash(epUrlW) : 0;
        if (cp->hash) {
            wchar_t dir[MAX_PATH], base[MAX_PATH];
            size_t bl;
            PodcastAudioDir(dir, MAX_PATH);   /* 章节与音频同目录 */
            CacheNameBase(dir, podTitle, epTitle, cp->hash, base, MAX_PATH);
            bl = wcslen(base);
            cp->chapPath = (wchar_t*)malloc((bl + 16) * sizeof(wchar_t));
            if (cp->chapPath) swprintf(cp->chapPath, (int)bl + 16, L"%s.chapters.json", base);
        }
        {
            HANDLE th = CreateThread(NULL, 0, ChaptersLoaderThread, cp, 0, NULL);
            if (th) CloseHandle(th);
            else { free(cp->chapUrl); free(cp->chapPath); free(cp); }
        }
    }
}

/* UI 线程：字幕下载完成 → 解析 + 刷新列表/外挂窗 */
static void SubRefreshUI(void);   /* 定义在 UI 段 */
static void SubUpdateBar(void);   /* 定义在 外挂字幕窗 段 */
static void OnSubReady(SubRaw *sr)
{
    if (sr) {
        /* 仅当返回的 URL 仍是当前剧集的字幕/章节时才采用，避免快速切集时旧结果覆盖新结果 */
        if (sr->url && g_subTransUrl && strcmp(sr->url, g_subTransUrl) == 0) {
            if (sr->data && sr->len > 0) {
                if (sr->isChapters) ParseChaptersJson(sr->data, sr->len);
                else ParseTranscript(sr->data, sr->len);
            } else {
                FreeSubCues();
                /* 加载失败要连标识一起清掉，否则同一集会因“URL 没变”被去重跳过，
                 * 永不重试（表现为一直“本集没有字幕”，换集才恢复） */
                free(g_subTransUrl);
                g_subTransUrl = NULL;
            }
            SubRefreshUI();
        }
        free(sr->url);
        free(sr->data);
        free(sr);
    }
}

/* 根据播放秒数定位当前字幕下标；重叠时取最靠后的一条（新开始的字幕） */
static int SubCueIndexAt(double sec)
{
    int i, best = -1;
    for (i = 0; i < g_subCueCount; i++) {
        if (sec >= g_subCues[i].start && sec < g_subCues[i].end)
            best = i;
    }
    return best;
}

/* ================= 后台线程：加载 feeds ================= */
/* 构造一个"加载失败"占位条目：保留 feedUrl 供删除/重试用，标题由 UI 按语言绘制 */
static Podcast* MakeFailedPod(const char *url)
{
    Podcast *p = (Podcast*)calloc(1, sizeof(Podcast));
    if (!p) return NULL;
    p->loadFailed = 1;
    p->feedUrl = _strdup(url);
    return p;
}

static void DecodeAmp(char *s);   /* 定义在 OPML 段，自动发现解 href 里的 &amp; 用 */

/* ---------- 网页 <link> 自动发现订阅地址 ----------
 * 粘贴播客主页（而非 RSS 地址）时，从 HTML 里找
 * <link rel="alternate" type="application/rss+xml|atom+xml|feed+json" href="...">，
 * 找到就用真实订阅地址重新加载，并把订阅升级过去（UI 在 FEED_ADDED 里同步 ini）。 */

/* 大小写不敏感查找直接用 shlwapi 的 StrStrIA（HTML 标签/属性大小写不定） */

/* 在 HTML 里找 feed <link> 的 href（malloc 返回，未解码实体），找不到返回 NULL */
static char* HtmlFindFeedLink(const char *html)
{
    const char *p = html;
    while ((p = StrStrIA(p, "<link")) != NULL) {
        char tag[2048], lc[2048];
        const char *gt = strchr(p, '>');
        size_t len, i;
        const char *h;
        char c = p[5];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '/')
            { p += 5; continue; }   /* <linkx 之类的误匹配 */
        if (!gt || gt - p >= (ptrdiff_t)sizeof(tag)) { p += 5; continue; }
        len = (size_t)(gt - p + 1);
        memcpy(tag, p, len); tag[len] = 0;
        for (i = 0; i <= len; i++)
            lc[i] = (char)((tag[i] >= 'A' && tag[i] <= 'Z') ? tag[i] + 32 : tag[i]);
        /* type 是精确串，足以判定；rel=alternate 宽松包含即可 */
        if (strstr(lc, "alternate") &&
            (strstr(lc, "application/rss+xml") ||
             strstr(lc, "application/atom+xml") ||
             strstr(lc, "application/feed+json"))) {
            h = StrStrIA(lc, "href");
            if (h) {
                size_t off = (size_t)(h - lc) + 4, vlen;
                char *v;
                while (lc[off] == ' ' || lc[off] == '\t') off++;
                if (lc[off] != '=') { p = gt + 1; continue; }
                off++;
                while (lc[off] == ' ' || lc[off] == '\t') off++;
                if (lc[off] == '"' || lc[off] == '\'') {
                    char q = lc[off++];
                    const char *e = strchr(tag + off, q);
                    if (!e) { p = gt + 1; continue; }
                    vlen = (size_t)(e - (tag + off));
                } else {
                    size_t e = off;
                    while (lc[e] && lc[e] != ' ' && lc[e] != '\t'
                           && lc[e] != '>' && lc[e] != '/') e++;
                    vlen = e - off;
                }
                v = (char*)malloc(vlen + 1);
                if (!v) return NULL;
                memcpy(v, tag + off, vlen); v[vlen] = 0;
                return v;
            }
        }
        p = gt + 1;
    }
    return NULL;
}

/* href 可能是相对地址：按页面地址补全为绝对地址 */
static char* ResolveFeedUrl(const char *pageUrl, const char *href)
{
    wchar_t *bw, *rw, out[2083];
    DWORD n = 2083;
    char *r = NULL;
    if (strstr(href, "://")) return _strdup(href);
    if (href[0] == '/' && href[1] == '/') {   /* //host/path 协议相对 */
        const char *scheme = strstr(pageUrl, "://");
        size_t sl = scheme ? (size_t)(scheme - pageUrl) : 5;
        char *v = (char*)malloc(sl + 1 + strlen(href) + 1);
        if (!v) return NULL;
        memcpy(v, pageUrl, sl);
        v[sl] = ':';
        strcpy(v + sl + 1, href);
        return v;
    }
    bw = U8ToW(pageUrl);
    rw = U8ToW(href);
    if (bw && rw && UrlCombineW(bw, rw, out, &n, 0) == S_OK) r = WToU8(out);
    free(bw); free(rw);
    return r;
}

/* 加载单条订阅：成功返回 Podcast*（已排序、含封面、feedUrl 已设）；
 * 失败时返回 loadFailed=1 的占位条目（让 URL 在列表中可见、可删除、可重试），
 * 仅在内存分配彻底失败时返回 NULL。
 * netFirst=0 启动模式：缓存命中就不联网，秒开且断网可用；
 * netFirst=1 刷新模式：带验证器联网，服务器认 304 就直接吃本地缓存（省流量），
 *            200 才更新缓存与验证器；联网失败时回退缓存（断网刷新列表不清空）。
 * depth=0 时若拿到的是网页则按 <link> 自动发现真实订阅地址（仅一跳，防循环） */
static Podcast* LoadOneFeedDepth(const char *url, int netFirst, int depth)
{
    wchar_t *wurl;
    DWORD xmlLen = 0;
    char *xml;
    int fromNet = 0, stale = 0;
    HttpInfo info;
    Podcast *pod;

    info.status = 0; info.etag[0] = info.lastMod[0] = 0;
    xml = netFirst ? NULL : ReadUrlCache(url, L"feed_", L"xml", &xmlLen);
    if (!xml) {
        wchar_t cond[320];
        const wchar_t *ch = FeedCondHeaders(url, cond, 320) ? cond : NULL;
        wurl = U8ToW(url);
        if (wurl) {
            xml = HttpFetchEx(wurl, &xmlLen, 0, NULL, NULL, ch, &info);
            if (!xml && info.status == 304) {
                /* 未变更：吃本地缓存；缓存意外丢失则去掉条件头重取一次 */
                xml = ReadUrlCache(url, L"feed_", L"xml", &xmlLen);
                if (!xml) {
                    xml = HttpFetchEx(wurl, &xmlLen, 0, NULL, NULL, NULL, &info);
                    if (xml) fromNet = 1;
                }
            } else if (xml) {
                fromNet = 1;
            }
            free(wurl);
        }
        if (!xml) {
            if (netFirst) {
                xml = ReadUrlCache(url, L"feed_", L"xml", &xmlLen);
                if (!xml) return MakeFailedPod(url);
                stale = 1;   /* 联网失败退回缓存：列表里标“可能过期” */
            } else {
                return MakeFailedPod(url);
            }
        }
    }

    pod = (Podcast*)calloc(1, sizeof(Podcast));
    if (pod && ParseFeed(xml, pod)) {
        pod->refreshFailed = stale;
        if (fromNet) {
            WriteMetaCache(url, L"feed_", pod->title, L"xml", xml, xmlLen);
            FeedSyncValidators(url, pod->title, &info);
        }
        SortPodcast(pod);
        pod->feedUrl = _strdup(url);
        if (pod->imageUrl) pod->hImage = LoadCoverImage(pod->imageUrl, pod->title);
        free(xml);
        return pod;
    }
    if (pod) { FreePodcast(pod); free(pod); }

    /* 解析失败且内容来自联网：当是网页处理，尝试 <link> 自动发现真实订阅地址 */
    if (fromNet && depth == 0) {
        char *href = HtmlFindFeedLink(xml);
        if (href) {
            char *f;
            DecodeAmp(href);
            f = ResolveFeedUrl(url, href);
            free(href);
            if (f && strcmp(f, url) != 0) {
                Podcast *dp = LoadOneFeedDepth(f, 1, 1);
                if (dp && !dp->loadFailed) {
                    dp->srcUrl = _strdup(url);   /* UI 据此把 ini 地址升级为真实订阅地址 */
                    free(f);
                    free(xml);
                    return dp;
                }
                if (dp) { FreePodcast(dp); free(dp); }
            }
            free(f);
        }
    }
    free(xml);
    return MakeFailedPod(url);
}

static Podcast* LoadOneFeed(const char *url, int netFirst)
{
    return LoadOneFeedDepth(url, netFirst, 0);
}

/* 加载线程参数：订阅 URL 快照。线程不再读 g_feedUrls，
 * 避免 UI 线程增删订阅（realloc/free）与加载线程竞争 */
typedef struct { char **urls; int count; int netFirst; } FeedLoadArg;

static void FreeFeedLoadArg(FeedLoadArg *a)
{
    int i;
    if (!a) return;
    if (a->urls) {
        for (i = 0; i < a->count; i++) free(a->urls[i]);
        free(a->urls);
    }
    free(a);
}

static DWORD WINAPI FeedLoaderThread(LPVOID param)
{
    FeedLoadArg *a = (FeedLoadArg*)param;
    int i, loaded = 0, nf = a->netFirst;

    for (i = 0; i < a->count; i++) {
        int needNet = a->netFirst || !FeedCacheExists(a->urls[i]);
        Podcast *pod;
        /* 只有真需要联网（刷新或缓存缺失）才上报进度：
         * 启动时缓存全部命中的秒开不该闪“正在加载订阅” */
        if (needNet)
            PostMessageW(g_hwnd, WM_APP_FEED_PROGRESS, i, a->count);
        pod = LoadOneFeed(a->urls[i], a->netFirst);
        if (pod) {
            PostMessageW(g_hwnd, WM_APP_FEED_ADDED, 0, (LPARAM)pod);
            if (!pod->loadFailed) loaded++;
        }
        if (needNet)
            PostMessageW(g_hwnd, WM_APP_FEED_PROGRESS, i + 1, a->count);
    }
    FreeFeedLoadArg(a);
    /* lParam 带 netFirst：启动加载（0）不弹新剧集气泡，联网刷新（1）才弹 */
    PostMessageW(g_hwnd, WM_APP_FEEDS_DONE, loaded, nf);
    return 0;
}

/* 单条订阅加载线程参数。replace=1 表示刷新：按 feedUrl 原位替换 */
typedef struct { char *url; int replace; } SingleFeedArg;

static DWORD WINAPI SingleFeedLoaderThread(LPVOID param)
{
    SingleFeedArg *a = (SingleFeedArg*)param;
    Podcast *pod = LoadOneFeed(a->url, 1);   /* 强制联网取最新 */
    int replace = a->replace;
    free(a->url);
    free(a);
    if (pod) {
        /* wParam=1 增量添加；wParam=2 原位替换（刷新） */
        PostMessageW(g_hwnd, WM_APP_FEED_ADDED, replace ? 2 : 1, (LPARAM)pod);
        PostMessageW(g_hwnd, WM_APP_FEEDS_DONE, 1, 0);
    } else {
        PostMessageW(g_hwnd, WM_APP_FEEDS_DONE, 0, 0);
    }
    return 0;
}

/* 添加单条订阅（不刷新全部）；replace=1 时刷新已有条目（原位替换） */
static void AddSingleFeedEx(const char *url, int replace)
{
    SingleFeedArg *a = (SingleFeedArg*)malloc(sizeof(SingleFeedArg));
    if (!a) return;
    a->url = _strdup(url);
    a->replace = replace;
    if (!a->url) { free(a); return; }
    SetStatus(tr(TR_LOADING_FEEDS));
    g_feedsLoading = 1;
    g_fullReload = 0;
    {
        HANDLE th = CreateThread(NULL, 0, SingleFeedLoaderThread, a, 0, NULL);
        if (!th) {
            g_feedsLoading = 0;
            free(a->url); free(a);
            SetStatus(tr(TR_READY));
            return;
        }
        CloseHandle(th);   /* 线程句柄无需保留：不等待不查询 */
    }
}

static void AddSingleFeed(const char *url)
{
    AddSingleFeedEx(url, 0);
}

/* ============ 下载目标互斥锁（单集播放下载 × 批量下载） ============ */
/* 两个下载通道互相独立，但可能指向同一个缓存文件；同一文件同一时刻只许一个
 * 线程写，后来者等待并在拿到锁后双检文件（对方可能已写完）。 */
static CRITICAL_SECTION g_dlCs;
#define DL_PATH_SLOTS 4   /* 实际并发最多 2（1 个播放下载 + 1 个批量线程） */
static wchar_t *g_dlPaths[DL_PATH_SLOTS];

/* 1=获得该路径的写权（用完必须 DlPathRelease）；0=已有线程在写（应等待） */
static int DlPathTryAcquire(const wchar_t *path)
{
    int i, busy = 0, got = 0;
    EnterCriticalSection(&g_dlCs);
    for (i = 0; i < DL_PATH_SLOTS; i++) {
        if (g_dlPaths[i] && wcscmp(g_dlPaths[i], path) == 0) { busy = 1; break; }
    }
    if (!busy) {
        for (i = 0; i < DL_PATH_SLOTS; i++) {
            if (!g_dlPaths[i]) {
                g_dlPaths[i] = _wcsdup(path);
                if (g_dlPaths[i]) got = 1;
                break;
            }
        }
    }
    LeaveCriticalSection(&g_dlCs);
    return got;
}

static void DlPathRelease(const wchar_t *path)
{
    int i;
    EnterCriticalSection(&g_dlCs);
    for (i = 0; i < DL_PATH_SLOTS; i++) {
        if (g_dlPaths[i] && wcscmp(g_dlPaths[i], path) == 0) {
            free(g_dlPaths[i]);
            g_dlPaths[i] = NULL;
            break;
        }
    }
    LeaveCriticalSection(&g_dlCs);
}

/* 下载落盘后立即检查：下载期间用户可能切换了缓存目录，
 * 若按当前目录算出的路径与写入路径不同，把文件（连同文件名）归位到新目录，
 * 保证播放时按新目录能找到（MOVEFILE_COPY_ALLOWED 支持跨盘） */
static void CacheFileRelocate(wchar_t *path, int cap)
{
    wchar_t dir[MAX_PATH], dst[MAX_PATH];
    const wchar_t *fn = wcsrchr(path, L'\\');
    if (!fn) return;
    PodcastAudioDir(dir, MAX_PATH);
    swprintf(dst, MAX_PATH, L"%s%s", dir, fn + 1);
    if (_wcsicmp(dst, path) != 0) {
        EnsureCacheDir();
        if (MoveFileExW(path, dst,
                        MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING)) {
            wcsncpy(path, dst, (size_t)cap - 1);
            path[cap - 1] = 0;
        }
    }
}

/* ================= 后台线程：下载音频 ================= */
typedef struct {
    int pod;
    wchar_t *url;
    wchar_t *podTitle;   /* 可读缓存文件名需要标题（UI 线程复制，线程内不再碰 g_pods） */
    wchar_t *epTitle;
    long gen;
    void * volatile reqSlot;   /* HttpFetch 在此登记请求句柄，供取消 */
} DlJob;

static volatile LONG g_dlGen = 0;   /* 下载代号，每次新请求 +1 */
static DlJob *g_curDlJob = NULL;    /* 当前下载任务，仅 UI 线程访问 */

/* 仅断开当前下载连接（切歌用，代号由新请求统一作废旧任务） */
static void AbortDownloadConnection(void)
{
    if (g_curDlJob) {
        HINTERNET h = (HINTERNET)InterlockedExchangePointer(
            (PVOID volatile*)&g_curDlJob->reqSlot, NULL);
        if (h) WinHttpCloseHandle(h);
        g_curDlJob = NULL;
    }
    g_downloading = 0;
}

/* 用户点停止：断开下载并作废代号，过期完成消息将被丢弃 */
static void CancelCurrentDownload(void)
{
    AbortDownloadConnection();
    InterlockedIncrement(&g_dlGen);
}

static DWORD WINAPI EpisodeDlThread(LPVOID param)
{
    DlJob *job = (DlJob*)param;
    EpReady *r;
    wchar_t cache[MAX_PATH];

    r = (EpReady*)calloc(1, sizeof(EpReady));
    if (!r) {
        /* 失败也要复位下载状态，否则 UI 永久停在“准备音频” */
        InterlockedIncrement(&g_dlGen);
        g_downloading = 0;
        free(job->url); free(job->podTitle); free(job->epTitle); free(job);
        return 0;
    }
    r->pod = job->pod;
    r->url = job->url;   /* 转移所有权给 r */
    r->gen = job->gen;

    if (r->url) {
        CachePathForEp(r->url, job->podTitle, job->epTitle, cache, MAX_PATH);
        EnsureCacheDir();
        /* 一律先拿路径锁再判文件存在：两个通道可能同时下同一集，
         * 锁保证只有一个线程碰 <hash>.mp3.part；锁内双检则必然看到
         * 对方刚改名完成的完整文件。等待期间被切歌/停止（gen 作废）
         * 就直接放弃，不做无意义下载。gotLock 与 gen 分开判定，
         * 保证拿到的锁一定释放，即使 gen 在拿到锁的瞬间作废 */
        int gotLock = 0;
        while (!gotLock) {
            if (InterlockedCompareExchange(&g_dlGen, 0, 0) != job->gen) break;
            if (DlPathTryAcquire(cache)) { gotLock = 1; break; }
            Sleep(300);
        }
        if (gotLock) {
            if (InterlockedCompareExchange(&g_dlGen, 0, 0) == job->gen) {
                if (CacheHaveComplete(cache)) {
                    r->ok = 1;  /* 已缓存（含批量线程刚写完的） */
                } else {
                    int diskErr = 0;
                    r->ok = HttpDownloadFile(r->url, cache, WM_APP_DL_PROGRESS,
                                             &job->reqSlot, &job->gen, &diskErr);
                    if (!r->ok && diskErr) {
                        /* 缓存目录不可写：直接改用默认目录（配置同步）再试一次 */
                        g_cacheDir[0] = 0;
                        EnsureCacheDir();
                        CachePathForEp(r->url, job->podTitle, job->epTitle, cache, MAX_PATH);
                        diskErr = 0;
                        r->ok = HttpDownloadFile(r->url, cache, WM_APP_DL_PROGRESS,
                                                 &job->reqSlot, &job->gen, &diskErr);
                        r->diskError = diskErr;   /* 换目录仍写不了才报错 */
                    }
                }
            }
            /* 已存在/新写完都要归位：下载期间切过缓存目录时路径会变 */
            if (r->ok) {
                CacheFileRelocate(cache, MAX_PATH);
                wcsncpy(r->cache, cache, MAX_PATH - 1);
                r->cache[MAX_PATH - 1] = 0;
            }
            DlPathRelease(cache);
        }
    }
    free(job->podTitle); free(job->epTitle);
    free(job);
    PostMessageW(g_hwnd, WM_APP_EP_READY, 0, (LPARAM)r);
    return 0;
}

/* ================= 批量缓存（Ctrl+多选后点缓存按钮） ================= */
/* 一个常驻工作线程 + 条件变量队列：队列空了线程休眠，UI 追加 URL 即唤醒；
 * 点停止则 cancel + 关闭当前 HTTP 请求，线程退出，UI 在 FINISH 里回收。
 * 自然下完时结构保留（线程休眠），可继续追加新批次。 */
typedef struct {
    CRITICAL_SECTION    cs;
    CONDITION_VARIABLE  cv;
    HANDLE              thread;      /* NULL=线程未启动/已回收 */
    wchar_t           **urls;        /* 动态数组，UI 线程 realloc 追加 */
    wchar_t           **names;       /* 与 urls 平行：可读文件名（不含目录） */
    int                 cap, count, head;   /* head=已取出数，只增不减 */
    int                 doneCount;          /* 已下完数（≠head：取出后还在下载） */
    int                 okCount;
    int                *pct;         /* 与 urls 平行的每集百分比，cur 有效 */
    int                 cur;         /* 正在下载的队列下标，-1=空闲 */
    int                 truncated;   /* 选中数超过 256 上限时置 1 */
    volatile LONG       cancel;      /* 1=停止：中断当前下载并丢弃剩余队列 */
    void * volatile     reqSlot;     /* 当前 HttpFetch 请求句柄，关闭即中止 */
} BatchCache;

static BatchCache *g_batch = NULL;   /* 生命周期由 UI 线程管理 */

/* 队列项的落盘路径：有可读文件名就用它，否则退回旧命名 */
static void BatchCachePath(const wchar_t *name, const wchar_t *url,
                           wchar_t *out, int outMax)
{
    if (name && name[0]) {
        wchar_t dir[MAX_PATH];
        PodcastAudioDir(dir, MAX_PATH);
        swprintf(out, outMax, L"%s%s", dir, name);
    } else {
        CachePathFor(url, out, outMax);
    }
}

static DWORD WINAPI BatchDlThread(LPVOID param)
{
    BatchCache *bc = (BatchCache*)param;
    for (;;) {
        wchar_t *url;
        const wchar_t *name;
        wchar_t cache[MAX_PATH];
        int ok = 0, idx;

        EnterCriticalSection(&bc->cs);
        while (bc->head >= bc->count && !bc->cancel)
            SleepConditionVariableCS(&bc->cv, &bc->cs, INFINITE);
        if (bc->cancel) {
            LeaveCriticalSection(&bc->cs);
            break;
        }
        idx = bc->head++;
        url = bc->urls[idx];
        name = bc->names ? bc->names[idx] : NULL;   /* 持锁取指针，避免数组 realloc 时读到野指针 */
        bc->cur = idx;            /* 列表行据此显示本集百分比 */
        if (bc->pct && bc->cur < bc->count) bc->pct[bc->cur] = 0;
        LeaveCriticalSection(&bc->cs);

        /* 立即发一条 0% 信号：让 UI 把这一行从"队列待处理"（无百分比）
         * 变成"正在下载"（显示 0%）——哪怕后面握手/服务器响应还要几秒 */
        {
            wchar_t st[128];
            int headNow, cntNow;
            EnterCriticalSection(&bc->cs);
            headNow = bc->head; cntNow = bc->count;
            LeaveCriticalSection(&bc->cs);
            swprintf(st, 128, tr(TR_BATCH_PROGRESS_FMT), headNow, cntNow);
            wcscat_s(st, 128, L" 0%");
            SetBatchProgress(st);
            InvalidateRect(g_listEp, NULL, FALSE);
        }

        if (url && url[0]) {
            BatchCachePath(name, url, cache, MAX_PATH);
            EnsureCacheDir();
            /* lock-first 与单集线程对称：两个通道可能同时下同一集，
             * 锁保证同一时刻只有一个线程写 <hash>.mp3.part。
             * gotLock 与 cancel 分开判定：拿到的锁必须释放，
             * 即使取消信号在拿锁成功的瞬间到达 */
            {
                int gotLock = 0;
                while (!gotLock) {
                    if (bc->cancel) break;
                    if (DlPathTryAcquire(cache)) { gotLock = 1; break; }
                    Sleep(300);
                }
                if (gotLock) {
                    if (!bc->cancel) {
                        if (CacheHaveComplete(cache)) {
                            ok = 1;   /* 单集/本批次其它线程已写完 */
                        } else {
                            int diskErr = 0;
                            ok = HttpDownloadFile(url, cache, WM_APP_BATCH_PROGRESS,
                                                  &bc->reqSlot, NULL, &diskErr);
                            if (!ok && diskErr && !bc->cancel) {
                                /* 缓存目录不可写：直接改用默认目录（配置同步）再试一次 */
                                g_cacheDir[0] = 0;
                                EnsureCacheDir();
                                BatchCachePath(name, url, cache, MAX_PATH);
                                diskErr = 0;
                                ok = HttpDownloadFile(url, cache, WM_APP_BATCH_PROGRESS,
                                                      &bc->reqSlot, NULL, &diskErr);
                                if (!ok && diskErr) {
                                    /* 回退后仍失败：发一次警告（用自定义消息） */
                                    static int warned = 0;
                                    if (!warned) { warned = 1;
                                        PostMessageW(g_hwnd, WM_APP_CACHE_NOT_WRITABLE, 0, 0); }
                                }
                            }
                        }
                        if (ok) CacheFileRelocate(cache, MAX_PATH);
                    }
                    DlPathRelease(cache);
                }
            }
        }
        EnterCriticalSection(&bc->cs);
        if (!ok && bc->pct && bc->cur >= 0 && bc->cur < bc->count)
            bc->pct[bc->cur] = 0;   /* 失败的行不留半截进度 */
        bc->cur = -1;
        if (ok) bc->okCount++;
        bc->doneCount++;
        LeaveCriticalSection(&bc->cs);
        PostMessageW(g_hwnd, WM_APP_BATCH_DONE, (WPARAM)ok, 0);
    }
    /* 仅取消时到达；结构体由 UI 线程在 FINISH 中等待本线程后释放 */
    PostMessageW(g_hwnd, WM_APP_BATCH_FINISH, 0, 0);
    return 0;
}

/* 停止整个批量队列：立即中断当前 HTTP，剩余 URL 全部丢弃 */
static void CancelBatchCache(void)
{
    BatchCache *bc = g_batch;
    HINTERNET h;
    if (!bc || InterlockedCompareExchange(&bc->cancel, 0, 0)) return;
    InterlockedExchange(&bc->cancel, 1);
    h = (HINTERNET)InterlockedExchangePointer((PVOID volatile*)&bc->reqSlot, NULL);
    if (h) WinHttpCloseHandle(h);
    WakeAllConditionVariable(&bc->cv);
}

/* 释放队列结构及其内容（调用方保证线程已退出） */
static void BatchFree(BatchCache *bc)
{
    int i;
    if (!bc) return;
    for (i = 0; bc->urls && i < bc->count; i++) {
        free(bc->urls[i]);
        if (bc->names) free(bc->names[i]);
    }
    free(bc->urls);
    free(bc->names);
    free(bc->pct);
    DeleteCriticalSection(&bc->cs);
    free(bc);
}

/* UI 线程回收：cancel 后工作线程很快退出，等它结束再释放全部资源。
 * FINISH 消息处理和程序退出（消息泵已停、FINISH 不会到达）共用。 */
static void BatchReleaseAfterFinish(void)
{
    BatchCache *bc = g_batch;
    if (!bc) return;
    if (bc->thread) {
        WaitForSingleObject(bc->thread, 10000);
        CloseHandle(bc->thread);
    }
    BatchFree(bc);
    g_batch = NULL;
}

/* 启动或追加批量缓存：收集当前选中剧集的 URL，去重去已缓存后入队 */
static void StartBatchCache(void)
{
    int sel, total = 0, i, truncated = 0, addN = 0;
    int indices[256];
    Podcast *p;
    BatchCache *bc;
    wchar_t st[128];
    int needStart;

    if (g_viewCached || g_curPod < 0 || g_curPod >= g_podCount) return;
    p = &g_pods[g_curPod];

    /* 收集所有选中行（最多 256，超出部分不收集并在完成时提示）。
     * 列表行号经 g_epMap 转成剧集下标（过滤后二者不再一致） */
    sel = -1;
    while ((sel = (int)SendMessageW(g_listEp, LVM_GETNEXTITEM,
                                     (WPARAM)sel, LVNI_SELECTED)) >= 0) {
        int ep = EpIdxOfRow(sel);
        if (ep >= 0 && ep < p->epCount && p->eps[ep].url) {
            if (total < 256) indices[total++] = ep;
            else truncated = 1;
        }
        if (sel >= (int)SendMessageW(g_listEp, LVM_GETITEMCOUNT, 0, 0) - 1) break;
    }

    if (total == 0) {
        SetStatusTemp(tr(TR_BATCH_NOSEL));
        return;
    }

    bc = g_batch;
    if (bc && InterlockedCompareExchange(&bc->cancel, 0, 0)) {
        /* 停止信号已发、FINISH 尚未处理的毫秒级窗口：稍候再试 */
        SetStatusTemp(tr(TR_BATCH_STOPPING));
        return;
    }
    if (!bc) {
        /* 首次：创建队列结构（线程在入队完成后再启动） */
        bc = (BatchCache*)calloc(1, sizeof(BatchCache));
        if (!bc) return;
        InitializeCriticalSection(&bc->cs);
        InitializeConditionVariable(&bc->cv);
        bc->cur = -1;
        bc->cap = total + 8;
        bc->urls = (wchar_t**)calloc((size_t)bc->cap, sizeof(wchar_t*));
        bc->names = (wchar_t**)calloc((size_t)bc->cap, sizeof(wchar_t*));
        bc->pct = (int*)calloc((size_t)bc->cap, sizeof(int));
        if (!bc->urls || !bc->names || !bc->pct) {
            BatchFree(bc);
            return;
        }
        g_batch = bc;
    }

    /* 入队：跳过队列已有（去重）和本地已存在的缓存文件。
     * 队列跨批次累计：边下边播之后，所有右键下载（单选或多选）都进同一个队列，
     * 计数按“本次会话已入队总数”显示（0/2、1/2…），不再每批清零——
     * 原来上一批自然下完就清空 count/head，导致第二次下载又从 0/1 开始 */
    EnterCriticalSection(&bc->cs);
    {
        /* 上一批已下完（线程睡在 CV 上）：本轮是“新一批”，
         * 超上限提示只在真正超上限的那一批里出现 */
        int wasIdle = (bc->thread != NULL && bc->head >= bc->count);
        if (wasIdle) bc->truncated = 0;
    }
    for (i = 0; i < total; i++) {
        Episode *e = &p->eps[indices[i]];
        int j, dup = 0;
        /* 只在“还没处理完”的区间里判重：队列跨批次累计后，
         * 历史已完成项留在数组里，若仍参与判重，删掉缓存文件后
         * 再右键下载会被当成重复项而加不进去 */
        int j0 = (bc->cur >= 0 && bc->cur < bc->count) ? bc->cur : bc->head;
        if (!e->url) continue;
        for (j = j0; j < bc->count; j++)
            if (bc->urls[j] && wcscmp(bc->urls[j], e->url) == 0) { dup = 1; break; }
        if (dup) continue;
        if (e->localFile || EpisodeIsCached(e)) continue;
        if (bc->count >= bc->cap) {
            int ncap = bc->cap * 2;
            int *np = (int*)realloc(bc->pct, (size_t)ncap * sizeof(int));
            wchar_t **nb;
            if (!np) break;
            bc->pct = np;
            memset(np + bc->cap, 0, (size_t)(ncap - bc->cap) * sizeof(int));
            nb = (wchar_t**)realloc(bc->urls, (size_t)ncap * sizeof(wchar_t*));
            if (!nb) break;
            bc->urls = nb;
            nb = (wchar_t**)realloc(bc->names, (size_t)ncap * sizeof(wchar_t*));
            if (!nb) break;
            bc->names = nb;
            memset(bc->names + bc->cap, 0, (size_t)(ncap - bc->cap) * sizeof(wchar_t*));
            bc->cap = ncap;
        }
        bc->urls[bc->count] = _wcsdup(e->url);
        if (!bc->urls[bc->count]) bc->urls[bc->count] = _wcsdup(L"");
        {
            /* 可读文件名：播客_剧集_<hash>.mp3（按当前目录长度裁短）。
             * 必须带扩展名：这里原来用 CacheNameBase 漏了 .mp3，
             * 批量下载出来的文件没有后缀，扫描/查找全都不认 */
            wchar_t dir[MAX_PATH], base[MAX_PATH];
            const wchar_t *fn;
            PodcastAudioDir(dir, MAX_PATH);
            CacheNameFor(dir, p->title, e->title, CacheUrlHash(e->url), base, MAX_PATH);
            fn = wcsrchr(base, L'\\');
            bc->names[bc->count] = _wcsdup(fn ? fn + 1 : base);
        }
        bc->count++;
        addN++;
    }
    if (truncated) bc->truncated = 1;
    LeaveCriticalSection(&bc->cs);

    if (addN == 0) {
        /* 空队列是刚为本次创建的：回收；否则只是没有新东西可加 */
        if (!bc->thread && bc->count == 0) {
            g_batch = NULL;
            BatchFree(bc);
        } else {
            SetStatusTemp(tr(TR_BATCH_RUNNING));
        }
        return;
    }

    /* 清除多选，恢复单选外观（下载过程列表只读） */
    {
        LVITEMW lvi;
        ZeroMemory(&lvi, sizeof(lvi));
        lvi.stateMask = LVIS_SELECTED;
        lvi.state = 0;
        SendMessageW(g_listEp, LVM_SETITEMSTATE, (WPARAM)-1, (LPARAM)&lvi);
    }

    /* 状态栏：首次/上批已自然结束时重新保存 base；批次进行中保持现有 base */
    if (!g_batchActive) {
        wcsncpy(g_batchSavedBase, g_statusBase, 511);
        g_batchSavedBase[511] = 0;
        g_batchActive = 1;
    }

    needStart = (bc->thread == NULL);
    if (needStart) {
        bc->thread = CreateThread(NULL, 0, BatchDlThread, bc, 0, NULL);
        if (!bc->thread) {
            BatchFree(bc);
            g_batch = NULL;
            g_batchActive = 0;
            SetStatusTemp(tr(TR_DL_THREAD_FAIL));
            return;
        }
        /* 入队先于建线程：线程进入时 count>head，不会空睡，故无需唤醒 */
    } else {
        /* 线程上批下完后睡在 CV 上：唤醒它处理新追加的 URL */
        WakeAllConditionVariable(&bc->cv);
    }

    {
        int head, cnt;
        EnterCriticalSection(&bc->cs);
        head = bc->head; cnt = bc->count;
        LeaveCriticalSection(&bc->cs);
        swprintf(st, 128, tr(TR_BATCH_PROGRESS_FMT), head, cnt);
        SetBatchProgress(st);
    }
    InvalidateRect(g_listEp, NULL, TRUE);   /* 新增队列剧集立即标蓝 */
}

/* 在批量队列里按 URL 找当前剧集（只扫"还没处理完"的部分：从 cur 或 head 开始）。
 * 找到返回 1；pct 非空时回填该集百分比（队列没有进度数组则置 0） */
static int BatchQueuedIndex(int ep, int *pct)
{
    int j, start, found = 0;
    Podcast *p;
    BatchCache *bc = g_batch;
    if (!bc || g_viewCached || g_curPod < 0 || g_curPod >= g_podCount)
        return 0;
    p = &g_pods[g_curPod];
    if (ep < 0 || ep >= p->epCount || !p->eps[ep].url) return 0;
    EnterCriticalSection(&bc->cs);
    start = (bc->cur >= 0) ? bc->cur : bc->head;
    for (j = start; j < bc->count; j++) {
        if (bc->urls[j] && bc->urls[j][0] &&
            wcscmp(p->eps[ep].url, bc->urls[j]) == 0) {
            found = 1;
            if (pct) *pct = bc->pct ? bc->pct[j] : 0;
            break;
        }
    }
    LeaveCriticalSection(&bc->cs);
    return found;
}

/* 该集是否在批量下载队列中（尚未完成的保持蓝色；已完成的 cached=1 由黄色优先）。
 * 正在处理（cur>=0）或待处理（j>=head 且 cur=-1）都算 queued。
 * 已处理完的（成功 or 失败）不再算 queued —— 下载行成功转黄、失败去掉蓝色。 */
static int EpisodeBatchQueued(int ep)
{
    return BatchQueuedIndex(ep, NULL);
}

/* 该集当前下载百分比（0=不在下载中 / 已完成），列表行用它当时长列的临时标签。
 * 只有"还没处理完"的才返回百分比。 */
static int EpisodeBatchPercent(int ep)
{
    int pct = 0;
    BatchQueuedIndex(ep, &pct);
    return pct;
}

/* 该行是否就是正在播放目标（下载准备中/播放中/暂停中均算） */
static int EpisodeRowPlaying(int ep)
{
    if (g_playPod < 0 || ep < 0 || ep != g_playEp) return 0;
    if (g_viewCached) return g_playPod == g_podCount;
    return g_curPod >= 0 && g_curPod < g_podCount && g_playPod == g_curPod;
}

/* ================= 音频信息探测 ================= */
/* 最近一次探测到的格式参数：切语言时据此重拼显示串（声道名是翻译过的） */
static const wchar_t *g_fmtName = L"";   /* MP3/AAC/...，空=未知（用“音频”） */
static UINT      g_fmtRate = 0, g_fmtKbps = 0, g_fmtCh = 0;
static int       g_fmtValid = 0;

static void FormatInfoText(wchar_t *out, int max)
{
    const wchar_t *nm;
    if (!out || max <= 0) return;
    if (!g_fmtValid) { out[0] = 0; return; }
    nm = *g_fmtName ? g_fmtName : tr(TR_AUDIO);
    if (g_fmtRate > 0) {
        const wchar_t *chName = g_fmtCh == 1 ? tr(TR_MONO)
                             : (g_fmtCh == 2 ? tr(TR_STEREO) : tr(TR_MULTICH));
        if (g_fmtKbps > 0)
            swprintf(out, max, L"%s|%dkbps|%uHz|%s", nm, g_fmtKbps, g_fmtRate, chName);
        else
            swprintf(out, max, L"%s|%uHz|%s", nm, g_fmtRate, chName);
    } else {
        wcscpy_s(out, max, nm);
    }
}

static void EnsureMF(void);   /* 定义在播放引擎段：探测音频前也要先初始化 */

static void ProbeAudio(const wchar_t *path, wchar_t *out, int outMax, long long *outDur100ns)
{
    IMFSourceReader *reader = NULL;
    IMFMediaType *mt = NULL;
    UINT32 rate = 0, ch = 0, avgBps = 0;
    GUID subtype;
    const wchar_t *fmtName = L"";
    HRESULT hr;

    EnsureMF();   /* MF 延迟到首次使用：探测也可能早于播放，必须先初始化 */
    *outDur100ns = 0;
    wcscpy_s(out, outMax, L"");
    g_fmtValid = 0;
    hr = MFCreateSourceReaderFromURL(path, NULL, &reader);
    if (FAILED(hr) || !reader) return;

    /* 时长（100ns）：直接从文件读，比 MFPlay 的 GetDuration 可靠 */
    {
        PROPVARIANT pv;
        memset(&pv, 0, sizeof(pv));
        if (SUCCEEDED(reader->lpVtbl->GetPresentationAttribute(reader,
                MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &pv))) {
            if (pv.vt == VT_UI8)      *outDur100ns = (long long)pv.uhVal.QuadPart;
            else if (pv.vt == VT_I8)  *outDur100ns = pv.hVal.QuadPart;
            else if (pv.vt == VT_UI4) *outDur100ns = pv.ulVal;
        }
    }

    hr = reader->lpVtbl->GetNativeMediaType(reader, MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &mt);
    if (SUCCEEDED(hr) && mt) {
        mt->lpVtbl->GetUINT32(mt, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
        mt->lpVtbl->GetUINT32(mt, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
        mt->lpVtbl->GetUINT32(mt, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &avgBps);
        if (SUCCEEDED(mt->lpVtbl->GetGUID(mt, &MF_MT_SUBTYPE, &subtype))) {
            if (IsEqualGUID(&subtype, &MFAudioFormat_MP3))       fmtName = L"MP3";
            else if (IsEqualGUID(&subtype, &MFAudioFormat_AAC))  fmtName = L"AAC";
            else if (IsEqualGUID(&subtype, &MFAudioFormat_WMAudioV8) ||
                     IsEqualGUID(&subtype, &MFAudioFormat_WMAudioV9)) fmtName = L"WMA";
            else if (IsEqualGUID(&subtype, &MFAudioFormat_PCM))  fmtName = L"PCM";
        }
        mt->lpVtbl->Release(mt);
    }
    reader->lpVtbl->Release(reader);

    g_fmtName = fmtName;
    g_fmtRate = rate;
    g_fmtKbps = avgBps > 0 ? (int)(avgBps * 8 / 1000) : 0;
    g_fmtCh = ch;
    g_fmtValid = 1;
    FormatInfoText(out, outMax);
}

/* 读一个字符串型属性，返回新分配的宽字符串（调用方 free），无则 NULL */
static wchar_t* PropGetString(IPropertyStore *ps, const PROPERTYKEY *key)
{
    PROPVARIANT pv;
    wchar_t *s = NULL;
    memset(&pv, 0, sizeof(pv));
    if (SUCCEEDED(ps->lpVtbl->GetValue(ps, key, &pv)) &&
        pv.vt == VT_LPWSTR && pv.pwszVal)
        s = _wcsdup(pv.pwszVal);
    PropVariantClear(&pv);
    return s;
}

/* 从 mp3 的 ID3 标签补全离线剧集：标题、播客名（优先艺术家，其次专辑）、时长。
 * 直接替换 e 内已有默认值并接管内存，无该字段时保持默认。 */
static void ProbeAudioMeta(const wchar_t *path, Episode *e)
{
    IPropertyStore *ps = NULL;
    PROPVARIANT pv;
    wchar_t *s;
    if (FAILED(SHGetPropertyStoreFromParsingName(path, NULL, GPS_DEFAULT,
            &IID_IPropertyStore, (void**)&ps)) || !ps)
        return;

    s = PropGetString(ps, &PKEY_Title_L);
    if (s) { free(e->title); e->title = s; }

    s = PropGetString(ps, &PKEY_Music_Artist_L);
    if (!s) s = PropGetString(ps, &PKEY_Music_AlbumTitle_L);
    if (s) { free(e->author); e->author = s; }

    memset(&pv, 0, sizeof(pv));
    if (SUCCEEDED(ps->lpVtbl->GetValue(ps, &PKEY_Media_Duration_L, &pv))) {
        if (pv.vt == VT_UI8 && pv.uhVal.QuadPart > 0)
            e->durationSec = (int)(pv.uhVal.QuadPart / 10000000);
        PropVariantClear(&pv);
    }

    ps->lpVtbl->Release(ps);
}

static void LoadCachePodcast(void);   /* 前置声明：/eps?p=缓存行 懒加载时用 */

/* ================= 自建播放引擎事件 ================= */
/* 引擎在内部线程回调；这里只做 PostMessage，UI 状态一律在窗口过程里改。
 * 带上会话代号，快速切歌时旧实例的滞留事件也不会改到新播放状态。 */
typedef struct {
    PbPlayer *p;
    LONG      gen;
    int       ev;
    long long a, b;
} PbEvMsg;

static void PbOnEvent(void *user, int ev, long long a, long long b)
{
    PbEvMsg *m;
    if ((PbPlayer*)user != g_pbPlayer) return;   /* 已被切走或停止 */
    m = (PbEvMsg*)malloc(sizeof(PbEvMsg));
    if (!m) return;
    m->p = (PbPlayer*)user;
    m->gen = InterlockedCompareExchange(&g_pbGen, 0, 0);
    m->ev = ev;
    m->a = a;
    m->b = b;
    if (!g_hwnd || !PostMessageW(g_hwnd, WM_APP_PB_EVENT, 0, (LPARAM)m)) free(m);
}


/* Media Foundation 仅用于 ProbeAudio/ProbeAudioMeta 的元数据探测：
 * 不探测就不加载 MF 栈。g_mfInited：0=未初始化 1=初始化中 2=已就绪 */
static void EnsureMF(void)
{
    LONG st = InterlockedCompareExchange(&g_mfInited, 1, 0);
    if (st == 2) return;
    if (st == 1) {   /* 别的会话线程正在初始化：等它就绪 */
        while (g_mfInited != 2) Sleep(10);
        return;
    }
    MFStartup(MF_VERSION, MFSTARTUP_FULL);
    InterlockedExchange(&g_mfInited, 2);
}

/* 音频线程回调：取本块 PCM 峰值（转成 0..100）供音量条底部电平条使用。
 * 只写一个 32 位整数，不分配、不加锁，符合 PCM 旁路“不做阻塞操作”的约定 */
static void PbPcmMeter(void *user, const short *pcm, int frames, int channels, int rate)
{
    int i, n, peak = 0;
    (void)user; (void)rate;
    n = frames * channels;
    for (i = 0; i < n; i++) {
        int v = pcm[i] < 0 ? -(int)pcm[i] : (int)pcm[i];
        if (v > peak) peak = v;
    }
    InterlockedExchange(&g_pcmPeak, (LONG)(peak * 100 / 32768));
}

static void PlayerPlayFile(const wchar_t *path, const wchar_t *title)
{
    PbPlayer *p, *old;
    int stream = g_pendingSc != NULL;   /* 有会话=边下边播，数据读内存 */
    int isRadio;

    /* 非边下边播的新播放：旧的缓冲会话到此结束（回到普通本地文件/电台） */
    PrimeCancel();
    if (!stream && g_sc) { ScAbort(g_sc); ScFreeLater(g_sc); g_sc = NULL; }

    /* 记录当前播放的本地文件，供手机 HTTP 服务流式输出（边下边播没有文件） */
    EnterCriticalSection(&g_nowCs);
    wcsncpy(g_nowPath, (!stream && path) ? path : L"", MAX_PATH - 1);
    g_nowPath[MAX_PATH - 1] = 0;
    wcsncpy(g_nowTitle, title ? title : L"", 255);
    g_nowTitle[255] = 0;
    LeaveCriticalSection(&g_nowCs);

    /* 新会话代号先生效：旧实例滞留的事件一律丢弃 */
    InterlockedIncrement(&g_pbGen);
    old = (PbPlayer*)g_pbPlayer;
    g_pbPlayer = NULL;
    if (old) PbDestroy(old);
    g_pbHasPlayer = 1;

    isRadio = !stream && path && (wcsncmp(path, L"http://", 7) == 0 ||
                                  wcsncmp(path, L"https://", 8) == 0);
    p = PbCreate(PbOnEvent, NULL);
    if (!p) {
        if (g_pendingSc) { ScAbort(g_pendingSc); ScFreeLater(g_pendingSc); g_pendingSc = NULL; }
        g_pbHasPlayer = 0;
        SetStatus(tr(TR_CANT_OPEN));
        return;
    }
    {
        StreamCache *pendSc = g_pendingSc;
        g_pendingSc = NULL;
        PbSetStreamCache(p, pendSc);   /* 边下边播会话（普通播放为 NULL） */
        PbSetPcmSink(p, PbPcmMeter, NULL);   /* 音量条电平指示 */
        g_pbPlayer = p;                /* 先挂上再 Open：首个事件不会因身份比对被丢 */
        PbSetVolume(p, (int)SendMessageW(g_sldVol, TBM_GETPOS, 0, 0));
        PbSetMute(p, g_muted ? 1 : 0);
        PbSetRate(p, g_speed);
        if (isRadio) {
            PbSetReconnect(p, g_reconnectDelayMs, g_reconnectMax);
            PbSetRingMs(p, g_radioBufMs);
            PbSetBufferMs(p, g_radioBufMs * g_prebufPct / 100);
        }
        if (PbOpen(p, path ? path : L"", isRadio) != 0) {
            if (pendSc) { ScAbort(pendSc); ScFreeLater(pendSc); }
            g_pbPlayer = NULL;
            g_pbHasPlayer = 0;
            PbDestroy(p);
            SetStatus(tr(TR_CANT_OPEN));
            return;
        }
    }
    /* ListenBrainz：播客剧集开播（艺术家优先 itunes:author，退回播客名） */
    if (!isRadio && g_playPod >= 0) {
        Podcast *pp = (g_playPod == g_podCount) ? &g_cachePod : &g_pods[g_playPod];
        if (g_playEp >= 0 && g_playEp < pp->epCount) {
            Episode *e = &pp->eps[g_playEp];
            const wchar_t *artist = pp->title;
            if (e->author && e->author[0]) artist = e->author;
            LbBeginTrack(0, pp->feedUrl ? LastEpHash(pp->feedUrl) : 0,
                         artist, e->title, pp->title);
        }
    }
    UpdateWindowTitle();
}

static void PlayerStop(void)
{
    PbPlayer *old;
    InterlockedIncrement(&g_pbGen);   /* 旧实例事件立即失效 */
    old = (PbPlayer*)g_pbPlayer;
    g_pbPlayer = NULL;
    if (old) PbDestroy(old);          /* 引擎异步回收线程，UI 不等待 */
    /* 边下边播：先打断下载并延后释放，等旧泵线程真正退出后再回收内存缓冲 */
    PrimeCancel();
    if (g_sc) { ScAbort(g_sc); ScFreeLater(g_sc); g_sc = NULL; }
    if (g_pendingSc) { ScAbort(g_pendingSc); ScFreeLater(g_pendingSc); g_pendingSc = NULL; }
    g_pbHasPlayer = 0;
    g_playState = 0;
    g_dur100ns = 0;
    g_posSec = 0; g_durSec = 0;
    g_playPod = -1;         /* 清空“正在播放”标记，避免和后续列表选中混淆 */
    g_playEp = -1;
    g_radioPlayIdx = -1;    /* 电台同样复位：蓝条/状态与播放器保持一致 */
    g_bufMs = 0;
    LbCancelTrack();        /* 停止即放弃未达标的 listen */
    if (RadioRecStop()) {   /* 切台/停止：结束录制并在状态栏提示已保存 */
        wchar_t rmsg[320];
        swprintf(rmsg, 320, tr(TR_RADIO_REC_SAVED_FMT), g_recPath);
        SetStatusTemp(rmsg);
    }
    g_radioActiveCfg = 0;   /* 已停止：下次启动不再自动续播电台 */
    g_radioHdrValid = 0;
    EnterCriticalSection(&g_nowCs);
    g_nowPath[0] = 0;
    g_nowTitle[0] = 0;
    LeaveCriticalSection(&g_nowCs);
    if (g_btnPlay) InvalidateRect(g_btnPlay, NULL, TRUE);   /* 图标回到“播放” */
    SetWindowTextW(g_stTime, L"00:00 / 00:00");
    SendMessageW(g_sldSeek, TBM_SETPOS, TRUE, 0);
    if (g_stFormat) SetWindowTextW(g_stFormat, L"");
    g_fmtValid = 0;
    if (g_listEp) InvalidateRect(g_listEp, NULL, TRUE);      /* 剧集颜色复位 */
    if (g_listPod) InvalidateRect(g_listPod, NULL, TRUE);    /* 电台蓝条复位 */
    UpdateThumbbarPlayPause();
    UpdateWindowTitle();
}

/* 取当前位置或总时长（wantDur=1），单位 100ns；无播放返回 -1，
 * 时长未知（直播）返回 0。只读引擎原子量，不跨线程做阻塞操作。 */
static long long PlayerGet100ns(int wantDur)
{
    PbPlayer *p = (PbPlayer*)g_pbPlayer;
    long long ms;
    if (!p) return -1;
    ms = wantDur ? PbGetDurMs(p) : PbGetPosMs(p);
    return ms > 0 ? ms * 10000LL : 0;
}

/* 跳转到总时长的千分比位置。未缓冲的部分由引擎用 Range 重新拉流补齐，
 * 这里只按总时长换算，不再限制在已缓冲区间内 */
static void PlayerSeekToFrac(int permille)
{
    long long ms;
    if (!g_pbPlayer || g_dur100ns <= 0) return;
    ms = g_dur100ns / 10000 * permille / 1000;
    PbSeekMs((PbPlayer*)g_pbPlayer, ms);
}

/* 跳转到指定秒数（字幕点击用） */
static void PlayerSeekToSec(double sec)
{
    long long ms, maxMs;
    if (!g_pbPlayer || sec < 0) return;
    ms = (long long)(sec * 1000.0);
    if (g_dur100ns > 0) {
        maxMs = g_dur100ns / 10000;
        if (ms > maxMs) ms = maxMs;
    }
    PbSeekMs((PbPlayer*)g_pbPlayer, ms);
}

/* 应用当前倍速到播放器；g_speed 单位为百分之一（100=1.0x） */
static void ApplySpeed(void)
{
    if (g_pbPlayer) PbSetRate((PbPlayer*)g_pbPlayer, g_speed);
}

/* 倍速文本：v 为百分之一（100=1.0x），如 "1.0x" / "1.25x" */
static void SpeedTextV(int v, wchar_t *out, int outMax)
{
    int whole = v / 100;
    int frac  = v % 100;
    if (frac == 0)
        swprintf(out, outMax, L"%d.0x", whole);
    else if (frac % 10 == 0)
        swprintf(out, outMax, L"%d.%dx", whole, frac / 10);
    else
        swprintf(out, outMax, L"%d.%02dx", whole, frac);
}

/* 倍速按钮显示文本，如 "1.0x" */
static void SpeedText(wchar_t *out, int outMax)
{
    SpeedTextV(g_speed, out, outMax);
}

/* 倍速按钮提示：把当前倍率填进「倍速 %s」。
 * tooltip 控件只存指针，必须用静态缓冲；改倍率时重新调一次即可 */
static const wchar_t *SpeedTipText(void)
{
    static wchar_t buf[64];
    wchar_t t[16];
    SpeedText(t, 16);
    swprintf(buf, 64, tr(TR_TIP_SPEED), t);
    return buf;
}

/* 设置倍速：桌面档位菜单与手机遥控共用；夹紧 50..300、应用到引擎、
 * 刷新按钮，并把带值的提示写到状态行 */
static void SetSpeed(int v)
{
    wchar_t t[16], buf[64];
    if (v < 50) v = 50;
    if (v > 300) v = 300;
    g_speed = v;
    ApplySpeed();
    if (g_btnSpeed) InvalidateRect(g_btnSpeed, NULL, TRUE);
    UpdateTipText(g_btnSpeed, SpeedTipText());
    SpeedText(t, 16);
    swprintf(buf, 64, tr(TR_SPEED_SET), t);
    SetStatusTemp(buf);
}

/* ================= 手机播放/遥控 HTTP 服务 ================= */
/* PC 作为微型 HTTP 服务器：手机浏览器打开首页后，
 * 页面内 <audio> 直接拉 /audio 流（手机出声，支持 Range 拖动），
 * 页面按钮调 /cmd 遥控电脑（PostMessage 回主窗口按钮命令）。 */

/* 发送全部数据（send 可能部分发送） */
static int SendAll(SOCKET s, const char *buf, int len)
{
    int sent = 0;
    while (sent < len) {
        int n = send(s, buf + sent, len - sent, 0);
        if (n <= 0) return 0;
        sent += n;
    }
    return 1;
}

static void HttpRespond(SOCKET s, const char *status, const char *ctype,
                        const char *body, int blen)
{
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
        status, ctype, blen);
    if (n > 0) SendAll(s, hdr, n);
    if (blen > 0 && body) SendAll(s, body, blen);
}

/* 宽字符 → UTF-8 并做 JSON 转义（" \ 控制字符） */
static void JsonEscapeU8(const wchar_t *w, char *out, int outMax)
{
    int o = 0;
    while (*w && o < outMax - 8) {
        unsigned c = (unsigned)*w;   /* 注意不能截成 unsigned char，否则中文变低字节乱码 */
        if (*w == L'"' || *w == L'\\') { out[o++] = '\\'; out[o++] = (char)*w; w++; continue; }
        if (c < 0x20) { out[o++] = ' '; w++; continue; }
        if (c < 0x80) { out[o++] = (char)c; w++; continue; }
        /* 非 ASCII：逐字符 WideCharToMultiByte 太慢，先整串转换更省事——
         * 但这里逐字符调用也无妨（标题最多 255 字符） */
        {
            char tmp[8];
            int n = WideCharToMultiByte(CP_UTF8, 0, w, 1, tmp, sizeof(tmp), NULL, NULL);
            int k;
            if (n <= 0) { w++; continue; }
            for (k = 0; k < n && o < outMax - 2; k++) out[o++] = tmp[k];
            w++;
        }
    }
    out[o] = 0;
}

/* 小缓冲拼接：pos 累计写入位置，超界不溢出 */
static void catf(char *buf, int cap, int *pos, const char *fmt, ...)
{
    va_list ap;
    int left, n;
    if (*pos >= cap - 1) return;
    left = cap - 1 - *pos;
    va_start(ap, fmt);
    n = vsnprintf(buf + *pos, left, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > left) n = left;
    *pos += n;
}

/* 判断虚拟网卡（WSL/VirtualBox/VMware 等手机连不通的适配器）：
 * 按适配器 Description 里的关键词匹配 */
static int IsVirtualAdapter(const wchar_t *desc)
{
    static const wchar_t *kw[] = {
        L"virtual", L"vmware", L"hyper-v", L"loopback",
        L"tailscale", L"wireguard", L"tap-", L"bluetooth"
    };
    wchar_t low[160];
    int i;
    size_t n, k;
    if (!desc) return 0;
    n = wcslen(desc);
    if (n >= sizeof(low) / sizeof(low[0])) n = sizeof(low) / sizeof(low[0]) - 1;
    for (i = 0; i < (int)n; i++) {
        wchar_t ch = desc[i];
        low[i] = (ch >= L'A' && ch <= L'Z') ? (wchar_t)(ch + 32) : ch;
    }
    low[n] = 0;
    for (k = 0; k < sizeof(kw) / sizeof(kw[0]); k++)
        if (wcsstr(low, kw[k])) return 1;
    return 0;
}

/* 枚举所有活动网卡的 IPv4，附带适配器友好名（UTF-8）。
 * 物理网卡（WiFi/以太网）排在前面，虚拟网卡排后——手机上只有物理地址才连得通。
 * 跳过环回和 169.254 链路本地 */
static int EnumLocalIPv4(char ips[][24], char names[][64], int maxN)
{
    ULONG sz = 15000;
    IP_ADAPTER_ADDRESSES *aa = NULL, *p;
    int n = 0, k, pass;
    DWORD r;
    for (k = 0; k < 4; k++) {
        aa = (IP_ADAPTER_ADDRESSES*)malloc(sz);
        if (!aa) return 0;
        r = GetAdaptersAddresses(AF_INET,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
            GAA_FLAG_SKIP_DNS_SERVER,
            NULL, aa, &sz);
        if (r == NO_ERROR) break;
        free(aa); aa = NULL;
        if (r != ERROR_BUFFER_OVERFLOW) return 0;
    }
    if (!aa) return 0;
    /* 两遍扫描：pass0=物理网卡，pass1=虚拟网卡 */
    for (pass = 0; pass < 2; pass++) {
        for (p = aa; p && n < maxN; p = p->Next) {
            IP_ADAPTER_UNICAST_ADDRESS *u;
            int virt;
            if (p->OperStatus != IfOperStatusUp) continue;
            if (p->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            virt = IsVirtualAdapter(p->Description);
            if ((pass == 1) != virt) continue;
            for (u = p->FirstUnicastAddress; u && n < maxN; u = u->Next) {
                struct sockaddr_in *sa = (struct sockaddr_in*)u->Address.lpSockaddr;
                unsigned char *b = (unsigned char*)&sa->sin_addr;
                char tmp[24];
                int j, dup = 0;
                if (sa->sin_family != AF_INET) continue;
                if (b[0] == 127) continue;
                if (b[0] == 169 && b[1] == 254) continue;
                snprintf(tmp, sizeof(tmp), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
                for (j = 0; j < n; j++) if (strcmp(ips[j], tmp) == 0) dup = 1;
                if (dup) continue;
                snprintf(ips[n], 24, "%s", tmp);
                names[n][0] = 0;
                if (p->FriendlyName)
                    WideCharToMultiByte(CP_UTF8, 0, p->FriendlyName, -1,
                                        names[n], 64, NULL, NULL);
                n++;
            }
        }
    }
    free(aa);
    return n;
}

/* 首页：手机端播放/遥控页面（audio + Media Session 锁屏控制） */
static void HttpServeHome(SOCKET s)
{
    char ips[8][24];
    char names[8][64];
    int nip, i;
    int cap = 27000, pos = 0;
    char *pg;
    /* 界面文案（跟随程序语言） */
    const wchar_t *wAddr, *wLocal, *wSpk, *wRem, *wSd, *wCancel;
    const wchar_t *wNoShut, *wNoTitle, *wHint, *wMin, *wSd1, *wHint2;
    const wchar_t *wProg, *wVol, *wEps, *wRadio;
    const wchar_t *wM[4];
    const wchar_t *wMinPH, *wSet;
    char *uAddr="", *uLocal="", *uSpk="", *uRem="", *uSd="", *uCancel="";
    char *uNoShut="", *uNoTitle="", *uHint="", *uMin="", *uSd1="", *uHint2="";
    char *uProg="", *uVol="", *uEps="", *uRadio="", *uM[4]={0,0,0,0};
    char *uMinPH="", *uSet="";

    nip = EnumLocalIPv4(ips, names, 8);
    if (g_lang == 1) {
        wAddr = L"Open on your phone (same Wi-Fi as the PC):";
        wLocal = L"On this PC:";
        wSpk = L"Phone speaker";
        wRem = L"Remote control PC";
        wSd = L"Auto shutdown";
        wCancel = L"Cancel";
        wNoShut = L"Not set";
        wNoTitle = L"Nothing playing on the PC";
        wHint = L"Audio bar above: phone as speaker. Buttons below: remote the PC "
                L"(playback, skip, seek 15s, shutdown).";
        wHint2 = L"Can't connect? 1) Type the full address with http:// and the port. "
                 L"2) Allow the firewall prompt when starting the server. "
                 L"3) Some campus/public Wi-Fi blocks device-to-device traffic; "
                 L"in that case use a hotspot or Tailscale instead.";
        wMin = L" min";
        wSd1 = L"Shutting down in";
        wProg = L"Progress";
        wVol = L"Volume";
        wEps = L"Episodes";
        wRadio = L"Radio Stations";
        wM[0] = L"Order"; wM[1] = L"Shuffle"; wM[2] = L"Repeat"; wM[3] = L"Play once";
        wMinPH = L"Minutes"; wSet = L"Set";
    } else {
        wAddr = L"手机浏览器打开（手机需与电脑在同一 Wi-Fi），认准 WiFi/以太网 地址：";
        wLocal = L"本机浏览器：";
        wSpk = L"手机出声";
        wRem = L"遥控电脑";
        wSd = L"定时关机";
        wCancel = L"取消";
        wNoShut = L"未设定";
        wNoTitle = L"电脑上还没有播放内容";
        wHint = L"上面播放器：手机当喇叭。下面按钮：遥控电脑（播放、上下曲、快进15秒、关机）。";
        wHint2 = L"连不上时：① 手机要输入完整地址（含 http:// 和端口）；"
                 L"② 开启服务时若弹出防火墙/权限请求请点允许；"
                 L"③ 校园网/公共 WiFi 可能禁止设备互连，可改用电脑开热点，"
                 L"或手机和电脑都装 Tailscale 后用它提供的地址。";
        wMin = L" 分";
        wSd1 = L"距离关机";
        wProg = L"进度";
        wVol = L"音量";
        wEps = L"选集播放";
        wRadio = L"电台";
        wM[0] = L"顺序"; wM[1] = L"随机"; wM[2] = L"循环"; wM[3] = L"播完停";
        wMinPH = L"分钟"; wSet = L"设置";
    }
    uAddr = WToU8(wAddr); uLocal = WToU8(wLocal); uSpk = WToU8(wSpk);
    uRem = WToU8(wRem); uSd = WToU8(wSd); uCancel = WToU8(wCancel);
    uNoShut = WToU8(wNoShut); uNoTitle = WToU8(wNoTitle); uHint = WToU8(wHint);
    uMin = WToU8(wMin); uSd1 = WToU8(wSd1); uHint2 = WToU8(wHint2);
    uProg = WToU8(wProg); uVol = WToU8(wVol); uEps = WToU8(wEps); uRadio = WToU8(wRadio);
    for (i = 0; i < 4; i++) uM[i] = WToU8(wM[i]);
    uMinPH = WToU8(wMinPH); uSet = WToU8(wSet);

    pg = (char*)malloc(cap);
    if (!pg) { HttpRespond(s, "500 Server Error", "text/plain", "err", 3); goto done; }

    catf(pg, cap, &pos,
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>LiteTune</title><style>"
        "body{font-family:sans-serif;max-width:560px;margin:14px auto;padding:0 12px;"
        "background:#202024;color:#e6e6e6}"
        "h3{margin:8px 2px;font-weight:600}"
        ".box{background:#28282e;border:1px solid #3a3a40;border-radius:12px;"
        "padding:12px;margin:10px 0}"
        ".lab{font-size:13px;color:#b0b0b8;margin-bottom:8px}"
        "#t{font-size:16px;margin:4px 2px 8px;min-height:22px;word-break:break-all}"
        "audio{width:100%%}"
        ".grid{display:grid;grid-template-columns:repeat(4,1fr);gap:8px;margin-top:8px}"
        "button{font-size:17px;padding:13px 0;border:1px solid #4a4a52;"
        "border-radius:10px;background:#34343c;color:#eee}"
        "button:active{background:#0078d7;border-color:#0078d7}"
        ".ip{display:block;font-size:18px;color:#62b5ff;text-decoration:none;"
        "padding:6px 2px;font-family:monospace}"
        ".muted{font-size:12px;color:#9a9aa2;margin-top:8px;line-height:1.6}"
        "#sd{font-size:14px;color:#ffb84d;margin-top:10px}"
        "input[type=range]{width:100%%;margin:6px 0;accent-color:#0078d7}"
        "#pt{font-size:13px;color:#b0b0b8;text-align:center;font-family:monospace}"
        "select{width:100%%;font-size:15px;padding:8px;border-radius:8px;"
        "background:#34343c;color:#eee;border:1px solid #4a4a52;margin-bottom:8px}"
        "#el{max-height:260px;overflow-y:auto}"
        "#rl{max-height:260px;overflow-y:auto}"
        ".ep{display:block;width:100%%;text-align:left;font-size:14px;"
        "padding:10px;margin:4px 0;border:1px solid #4a4a52;border-radius:8px;"
        "background:#2e2e36;color:#ddd;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
        ".ep.cur{border-color:#3fbf6f;color:#3fbf6f}"
        ".ep .d{color:#8a8a92;font-size:12px;margin-left:6px}"
        ".row2{display:flex;gap:6px;margin-top:8px}"
        ".row2 button{flex:1;padding:9px 2px;font-size:13px}"
        "#mb{flex:1.6}"
        ".spd{display:flex;flex-wrap:wrap;gap:6px;margin-top:8px}"
        ".spd button{flex:1 1 28%%;padding:8px 0;font-size:13px}"
        ".sp.on{border-color:#3fbf6f;color:#3fbf6f}"
        "input[type=number]{flex:1.4;font-size:14px;padding:8px;border-radius:8px;"
        "background:#34343c;color:#eee;border:1px solid #4a4a52}"
        "</style></head><body><h3>LiteTune</h3>");

    /* 地址列表：WiFi/以太网在前并标注网卡名，虚拟网卡在后 */
    catf(pg, cap, &pos, "<div class=\"box\"><div class=\"lab\">%s</div>", uAddr ? uAddr : "");
    for (i = 0; i < nip; i++)
        catf(pg, cap, &pos,
            "<a class=\"ip\" href=\"http://%s:%u/\">http://%s:%u/</a>"
            "<span class=\"muted\" style=\"margin:0\">%s</span>",
            ips[i], g_httpPort, ips[i], g_httpPort, names[i]);
    catf(pg, cap, &pos,
        "<div class=\"muted\">%s <a style=\"color:#62b5ff\" href=\"http://localhost:%u/\">"
        "http://localhost:%u/</a></div></div>",
        uLocal ? uLocal : "", g_httpPort, g_httpPort);

    /* 手机出声：自动拉流预缓冲，但不自动播放；出声由用户点播放器按钮触发 */
    catf(pg, cap, &pos,
        "<div class=\"box\"><div class=\"lab\">%s</div>"
        "<div id=\"t\">-</div>"
        "<audio id=\"a\" src=\"/audio\" controls preload=\"auto\"></audio></div>",
        uSpk ? uSpk : "");

    /* 遥控电脑：进度条（可拖动定位）+ 上下曲/播放暂停/停止/±15 秒 + 音量 */
    catf(pg, cap, &pos,
        "<div class=\"box\"><div class=\"lab\">%s</div>"
        "<div class=\"lab\">%s</div>"
        "<div id=\"pt\">--:-- / --:--</div>"
        "<input type=\"range\" id=\"sk\" min=\"0\" max=\"1000\" value=\"0\">"
        "<div class=\"grid\">"
        "<button onclick=\"cmd('prev')\">&#9198;</button>"
        "<button id=\"pb\" onclick=\"cmd('play')\">&#9654;</button>"
        "<button onclick=\"cmd('next')\">&#9197;</button>"
        "<button onclick=\"cmd('stop')\">&#9632;</button>"
        "<button onclick=\"cmd('back')\">-15s</button>"
        "<button onclick=\"cmd('fwd')\">+15s</button>"
        "</div>"
        "<div class=\"row2\">"
        "<button id=\"mb\" onclick=\"cmd('mode')\">%s</button>"
        "</div>"
        "<div class=\"spd\">"
        "<button class=\"sp\" data-v=\"50\" onclick=\"cmd('speed','v',50)\">0.5x</button>"
        "<button class=\"sp\" data-v=\"75\" onclick=\"cmd('speed','v',75)\">0.75x</button>"
        "<button class=\"sp\" data-v=\"100\" onclick=\"cmd('speed','v',100)\">1x</button>"
        "<button class=\"sp\" data-v=\"125\" onclick=\"cmd('speed','v',125)\">1.25x</button>"
        "<button class=\"sp\" data-v=\"150\" onclick=\"cmd('speed','v',150)\">1.5x</button>"
        "<button class=\"sp\" data-v=\"175\" onclick=\"cmd('speed','v',175)\">1.75x</button>"
        "<button class=\"sp\" data-v=\"200\" onclick=\"cmd('speed','v',200)\">2x</button>"
        "<button class=\"sp\" data-v=\"250\" onclick=\"cmd('speed','v',250)\">2.5x</button>"
        "<button class=\"sp\" data-v=\"300\" onclick=\"cmd('speed','v',300)\">3x</button>"
        "</div>"
        "<div class=\"lab\" style=\"margin-top:10px\">%s</div>"
        "<input type=\"range\" id=\"vl\" min=\"0\" max=\"100\" value=\"80\">"
        "</div>",
        uRem ? uRem : "", uProg ? uProg : "",
        uM[0] ? uM[0] : "", uVol ? uVol : "");

    /* 选集播放：播客下拉 + 剧集按钮列表（点击任意一集播放） */
    catf(pg, cap, &pos,
        "<div class=\"box\"><div class=\"lab\">%s</div>"
        "<select id=\"pl\" onchange=\"epPicked()\"></select>"
        "<div id=\"el\"></div></div>",
        uEps ? uEps : "");

    /* 选台：电台按钮列表（手机选台→电脑播放；手机 <audio> 同步出声） */
    catf(pg, cap, &pos,
        "<div class=\"box\"><div class=\"lab\">%s</div>"
        "<div id=\"rl\"></div></div>",
        uRadio ? uRadio : "");

    /* 定时关机（15/30/60 分 + 自定义分钟 + 取消，倒计时每秒刷新） */
    catf(pg, cap, &pos,
        "<div class=\"box\"><div class=\"lab\">%s</div><div class=\"grid\">"
        "<button onclick=\"cmd('shut','m',15)\">15%s</button>"
        "<button onclick=\"cmd('shut','m',30)\">30%s</button>"
        "<button onclick=\"cmd('shut','m',60)\">60%s</button>"
        "<button onclick=\"cmd('shutoff')\">%s</button>"
        "</div>"
        "<div class=\"row2\">"
        "<input type=\"number\" id=\"sm\" min=\"1\" max=\"720\" placeholder=\"%s\">"
        "<button style=\"flex:1\" onclick=\"customShut()\">%s</button>"
        "</div>"
        "<div id=\"sd\"></div></div>",
        uSd ? uSd : "", uMin ? uMin : "", uMin ? uMin : "", uMin ? uMin : "",
        uCancel ? uCancel : "", uMinPH ? uMinPH : "", uSet ? uSet : "");

    catf(pg, cap, &pos, "<div class=\"muted\">%s</div>", uHint ? uHint : "");
    catf(pg, cap, &pos, "<div class=\"muted\">%s</div>", uHint2 ? uHint2 : "");

    catf(pg, cap, &pos,
        "<script>"
        "var A=document.getElementById('a'),lastT='';"
        "var SK=document.getElementById('sk'),VL=document.getElementById('vl'),"
        "PL=document.getElementById('pl'),EL=document.getElementById('el'),"
        "RL=document.getElementById('rl');"
        "var NOTITLE='%s',NOSHUT='%s',SD1='%s';"
        "var MODES=['%s','%s','%s','%s'];"
        "var skDrag=false,vlDrag=false,userPicked=false,curEpPod=-1,lastPodList='-',lastRadio=-1,podTick=0,epTried='',wn=0;"
        "function cmd(x){var u='/cmd?a='+x;for(var i=1;i<arguments.length;i+=2)"
        "u+='&'+arguments[i]+'='+arguments[i+1];"
        "var f=new XMLHttpRequest();f.open('GET',u);f.send();setTimeout(poll,300);}"
        "function pad(n){return n<10?'0'+n:''+n;}"
        "function hms(s){var h=Math.floor(s/3600),m=Math.floor(s%%3600/60),r=s%%60;"
        "return (h?pad(h)+':':'')+pad(m)+':'+pad(r);}"
        "SK.oninput=function(){skDrag=true;};"
        "SK.onchange=function(){cmd('seek','p',SK.value);skDrag=false;};"
        "VL.oninput=function(){vlDrag=true;};"
        "VL.onchange=function(){cmd('vol','v',VL.value);vlDrag=false;};"
        "function epPicked(){userPicked=true;loadEps(PL.value);}"
        "function reloadAudio(){A.src='/audio?t='+Date.now();A.load();}"
        "function customShut(){var v=parseInt(document.getElementById('sm').value,10);"
        "if(v>0)cmd('shut','m',v);}"
        "function loadPods(cb){"
        "var f=new XMLHttpRequest();f.open('GET','/pods');"
        "f.onload=function(){try{var ps=JSON.parse(f.responseText);"
        "var key=ps.map(function(p){return p.i;}).join(',');"
        "if(key!==lastPodList){lastPodList=key;PL.innerHTML='';"
        "ps.forEach(function(p){var o=document.createElement('option');"
        "o.value=p.i;o.textContent=p.t;PL.appendChild(o);});}"
        "if(cb)cb();}catch(e){}};f.send();}"
        "function loadEps(p){"
        "var f=new XMLHttpRequest();f.open('GET','/eps?p='+p);"
        "f.onload=function(){try{var d=JSON.parse(f.responseText);"
        "curEpPod=d.pod;EL.innerHTML='';"
        "d.eps.forEach(function(e,idx){var b=document.createElement('button');"
        "b.className='ep'+(e.cur?' cur':'');"
        "b.textContent=e.t;"
        "if(e.d>0){var s=document.createElement('span');s.className='d';"
        "s.textContent=hms(e.d);b.appendChild(s);}"
        "b.onclick=function(){wn=10;cmd('playep','p',d.pod,'e',idx);reloadAudio();};"
        "EL.appendChild(b);});}catch(e){}};f.send();}"
        "function loadRadios(cb){"
        "var f=new XMLHttpRequest();f.open('GET','/radios');"
        "f.onload=function(){try{var rs=JSON.parse(f.responseText);RL.innerHTML='';"
        "rs.forEach(function(r){var b=document.createElement('button');"
        "b.className='ep'+(r.cur?' cur':'');b.textContent=r.t;"
        "b.onclick=function(){wn=10;cmd('playradio','i',r.i);reloadAudio();};RL.appendChild(b);});"
        "}catch(e){}if(cb)cb();};f.send();}"
        "function poll(){"
        "var f=new XMLHttpRequest();f.open('GET','/status');"
        "f.onload=function(){try{var s=JSON.parse(f.responseText);"
        "document.getElementById('t').textContent=s.title||NOTITLE;"
        "document.getElementById('pb').innerHTML=s.playing?'&#9208;':'&#9654;';"
        "document.getElementById('sd').textContent=s.shut>0?SD1+' '+hms(s.shut):NOSHUT;"
        "if(!skDrag&&s.dur>0)SK.value=Math.floor(s.pos*1000/s.dur);"
        "document.getElementById('pt').textContent=hms(s.pos)+' / '+(s.dur>0?hms(s.dur):'--:--');"
        "if(!vlDrag)VL.value=s.vol;"
        "var rt=s.speed/100;if(A.playbackRate!==rt){try{A.playbackRate=rt;}catch(e){}}"
        "document.getElementById('mb').textContent=MODES[s.mode]||MODES[0];"
        "document.querySelectorAll('.sp').forEach(function(b){"
        "b.className='sp'+(+b.dataset.v===s.speed?' on':'');});"
        "if(!userPicked&&s.pod>=0&&PL.options.length&&+PL.value!==s.pod){PL.value=s.pod;loadEps(s.pod);}"
        "if(++podTick%%3===0)loadPods();"
        "if(PL.options.length&&!EL.childElementCount&&epTried!==PL.value){epTried=PL.value;loadEps(PL.value);}"
        "if(lastRadio!==s.radio){lastRadio=s.radio;loadRadios();}"
        "if('mediaSession' in navigator){"
        "navigator.mediaSession.metadata=new MediaMetadata({title:s.title||'LiteTune',artist:'LiteTune'});"
        "navigator.mediaSession.playbackState=s.playing?'playing':'paused';}"
        "if(s.title&&s.title!==lastT){lastT=s.title;wn=10;reloadAudio();loadEps(curEpPod<0?s.pod:curEpPod);}"
        "if(wn&&A.error){if(--wn>0)reloadAudio();}"
        "}catch(e){}};f.send();}"
        "if('mediaSession' in navigator){try{"
        "navigator.mediaSession.setActionHandler('play',function(){A.play();});"
        "navigator.mediaSession.setActionHandler('pause',function(){A.pause();});"
        "navigator.mediaSession.setActionHandler('previoustrack',function(){cmd('prev');});"
        "navigator.mediaSession.setActionHandler('nexttrack',function(){cmd('next');});"
        "navigator.mediaSession.setActionHandler('seekbackward',function(){cmd('back');});"
        "navigator.mediaSession.setActionHandler('seekforward',function(){cmd('fwd');});"
        "}catch(e){}}"
        "loadPods(function(){loadRadios();poll();});setInterval(function(){if(!document.hidden)poll();},1000);"
        "</script></body></html>",
        uNoTitle ? uNoTitle : "", uNoShut ? uNoShut : "", uSd1 ? uSd1 : "",
        uM[0] ? uM[0] : "", uM[1] ? uM[1] : "",
        uM[2] ? uM[2] : "", uM[3] ? uM[3] : "");

    HttpRespond(s, "200 OK", "text/html; charset=utf-8", pg, pos);
    free(pg);
done:
    free(uAddr); free(uLocal); free(uSpk); free(uRem); free(uSd); free(uCancel);
    free(uNoShut); free(uNoTitle); free(uHint); free(uMin); free(uSd1);
    free(uHint2);
    free(uProg); free(uVol); free(uEps); free(uRadio);
    for (i = 0; i < 4; i++) free(uM[i]);
    free(uMinPH); free(uSet);
}

/* /status：JSON 返回当前标题、播放状态、进度/时长/音量、正在播放下标、关机剩余秒数 */
static void HttpServeStatus(SOCKET s)
{
    wchar_t path[MAX_PATH], title[256];
    char t8[1024], body[1408];
    long long shutLeft = 0;
    int n;
    EnterCriticalSection(&g_nowCs);
    wcsncpy(path, g_nowPath, MAX_PATH - 1); path[MAX_PATH - 1] = 0;
    wcsncpy(title, g_nowTitle, 255);        title[255] = 0;
    LeaveCriticalSection(&g_nowCs);
    if (g_shutdownAt > 0) {
        shutLeft = g_shutdownAt - (long long)time(NULL);
        if (shutLeft < 0) shutLeft = 0;
    }
    JsonEscapeU8(title, t8, sizeof(t8));
    n = snprintf(body, sizeof(body),
        "{\"title\":\"%s\",\"playing\":%s,\"has\":%s,\"shut\":%d,"
        "\"pos\":%d,\"dur\":%d,\"vol\":%d,\"pod\":%d,\"ep\":%d,"
        "\"mode\":%d,\"speed\":%d,\"radio\":%d}",
        t8, g_playState == 1 ? "true" : "false",
        (path[0] || title[0]) ? "true" : "false", (int)shutLeft,
        g_posSec, g_durSec, g_volume, g_playPod, g_playEp,
        g_playMode, g_speed, g_radioPlayIdx);
    HttpRespond(s, "200 OK", "application/json; charset=utf-8", body, n);
}

/* /pods：JSON 播客列表，供手机选播客；i 为下标（缓存行 = g_podCount） */
static void HttpServePods(SOCKET s)
{
    int cap = 1024 + g_podCount * 768, pos = 0, i;
    char *body = (char*)malloc(cap);
    if (!body) { HttpRespond(s, "500 Server Error", "text/plain", "err", 3); return; }
    pos += snprintf(body + pos, cap - pos, "[");
    for (i = 0; i < g_podCount; i++) {
        char t8[640];
        JsonEscapeU8(g_pods[i].title ? g_pods[i].title : L"", t8, sizeof(t8));
        pos += snprintf(body + pos, cap - pos, "%s{\"i\":%d,\"t\":\"%s\"}",
            i ? "," : "", i, t8);
    }
    if (g_cacheFileCount > 0) {
        /* “已缓存”懒加载：未扫描时用标题占位，点选（/eps）时再真正建列表 */
        wchar_t row[64];
        char t8[640];
        swprintf(row, 64, tr(TR_CACHED_FMT), g_cacheFileCount);
        JsonEscapeU8(g_cachePod.epCount > 0 && g_cachePod.title
                     ? g_cachePod.title : row, t8, sizeof(t8));
        pos += snprintf(body + pos, cap - pos, "%s{\"i\":%d,\"t\":\"%s\"}",
            g_podCount ? "," : "", g_podCount, t8);
    }
    snprintf(body + pos, cap - pos, "]");
    HttpRespond(s, "200 OK", "application/json; charset=utf-8", body, (int)strlen(body));
    free(body);
}

/* /eps?p=N：JSON 某播客的剧集列表（含时长与正在播放标记），N==g_podCount 为缓存视图 */
static void HttpServeEps(SOCKET s, const char *pathq)
{
    const char *pp = strstr(pathq, "p=");
    Podcast *pod;
    int p, j, cap, pos;
    char *body;
    if (!pp) { HttpRespond(s, "400 Bad Request", "text/plain", "no p", 4); return; }
    p = atoi(pp + 2);
    if (p == g_podCount) {
        /* 懒加载：从未打开过“已缓存”视图时这里才真正扫描建列表 */
        if (g_cachePod.epCount == 0 && g_cacheFileCount > 0)
            LoadCachePodcast();
        pod = &g_cachePod;
    }
    else if (p >= 0 && p < g_podCount)          pod = &g_pods[p];
    else { HttpRespond(s, "404 Not Found", "text/plain", "no pod", 6); return; }

    cap = 4096 + pod->epCount * 768;
    body = (char*)malloc(cap);
    if (!body) { HttpRespond(s, "500 Server Error", "text/plain", "err", 3); return; }
    pos = snprintf(body, cap, "{\"pod\":%d,\"eps\":[", p);
    for (j = 0; j < pod->epCount && pos < cap - 800; j++) {
        char t8[640];
        JsonEscapeU8(pod->eps[j].title ? pod->eps[j].title : L"", t8, sizeof(t8));
        pos += snprintf(body + pos, cap - pos, "%s{\"t\":\"%s\",\"d\":%d,\"cur\":%s}",
            j ? "," : "", t8, pod->eps[j].durationSec,
            (g_playPod == p && g_playEp == j) ? "1" : "0");
    }
    snprintf(body + pos, cap - pos, "]}");
    HttpRespond(s, "200 OK", "application/json; charset=utf-8", body, (int)strlen(body));
    free(body);
}

/* /radios：JSON 电台列表，供手机选台；cur 标记正在播放 */
static void HttpServeRadios(SOCKET s)
{
    int cap = 1024 + g_radioCount * 768, pos = 0, i;
    char *body = (char*)malloc(cap);
    if (!body) { HttpRespond(s, "500 Server Error", "text/plain", "err", 3); return; }
    pos += snprintf(body + pos, cap - pos, "[");
    for (i = 0; i < g_radioCount && pos < cap - 800; i++) {
        char t8[640];
        JsonEscapeU8(g_radios[i].name, t8, sizeof(t8));
        pos += snprintf(body + pos, cap - pos, "%s{\"i\":%d,\"t\":\"%s\",\"cur\":%s}",
            i ? "," : "", i, t8, (i == g_radioPlayIdx) ? "1" : "0");
    }
    snprintf(body + pos, cap - pos, "]");
    HttpRespond(s, "200 OK", "application/json; charset=utf-8", body, (int)strlen(body));
    free(body);
}

/* /radio?i=N：手机选台，遥控电脑播放该电台 */
static void HttpServeRadioPlay(SOCKET s, const char *pathq)
{
    const char *ip = strstr(pathq, "i=");
    int idx;
    if (!ip) { HttpRespond(s, "200 OK", "application/json", "{\"ok\":0}", 7); return; }
    idx = atoi(ip + 2);
    if (idx >= 0 && idx < g_radioCount && g_hwnd)
        PostMessageW(g_hwnd, WM_APP_REMOTE_PLAYRADIO, (WPARAM)idx, 0);
    HttpRespond(s, "200 OK", "application/json", "{\"ok\":1}", 7);
}

/* /audio 直播中继：借引擎原始流旁路 rawRelay，把已剥离 ICY 的原流
 * 用 chunked 推给手机 <audio>（手机当喇叭）。电台与边下边播的播客共用；
 * 与录制 rawSink 相互独立。 */
typedef struct {
    SOCKET s;
    CRITICAL_SECTION cs;
    int stop;
} PhoneRelay;

static void RelayRawSink(void *user, const void *data, int bytes)
{
    PhoneRelay *r = (PhoneRelay*)user;
    char hdr[16];
    int hn;
    if (!r) return;
    EnterCriticalSection(&r->cs);
    if (r->stop || !data || bytes <= 0) { LeaveCriticalSection(&r->cs); return; }
    hn = snprintf(hdr, sizeof(hdr), "%x\r\n", (unsigned)bytes);
    if (!SendAll(r->s, hdr, hn) || !SendAll(r->s, (const char*)data, bytes) ||
        !SendAll(r->s, "\r\n", 2))
        r->stop = 1;   /* 发送失败（客户端断开）→ 上层循环收尾 */
    LeaveCriticalSection(&r->cs);
}

static void HttpServeAudioLive(SOCKET s)
{
    PhoneRelay *rc;
    PbPlayer *player;
    int gen;
    wchar_t codec[16] = L"";
    const char *mime = "audio/aacp";
    int rate = 0, ch = 0, kbps = 0;
    char hdr[256];
    int hn;
    DWORD waited = 0;

    /* g_nowPath 只记录本地缓存文件；URL 播放（电台 / 未缓存的播客边下边播）
     * 都是空串，走这里。所以只要求“正在播放且有引擎”，不再限定电台——
     * 旧判断 `g_radioPlayIdx < 0` 直接把未缓存播客判成 404，手机放不出来 */
    if (g_playState == 0 || !g_pbPlayer) {
        HttpRespond(s, "404 Not Found", "text/plain", "not playing", 11);
        return;
    }
    player = (PbPlayer*)g_pbPlayer;
    gen = (int)g_pbGen;
    /* 防读到已销毁的旧实例：代号必须还没变、指针必须还是它 */
    if ((int)g_pbGen != gen || (PbPlayer*)g_pbPlayer != player) {
        HttpRespond(s, "503 Service Unavailable", "text/plain", "busy", 4);
        return;
    }
    PbGetFormat(player, &rate, &ch, &kbps, codec, 16);
    if (wcsstr(codec, L"MP3"))      mime = "audio/mpeg";
    else if (wcsstr(codec, L"OGG")) mime = "audio/ogg";

    /* 堆分配：解码线程通过 rawUser2 持有它，必须比本函数栈帧活得久——
     * 退出时先置停 + 半关闭 socket，让在途/迟到的 sink 调用安全退化为空操作，
     * 再宽限一小段等正在执行的 SrcRead 跑完，最后回收。 */
    rc = (PhoneRelay*)calloc(1, sizeof(PhoneRelay));
    if (!rc) { HttpRespond(s, "500 Server Error", "text/plain", "err", 3); return; }
    rc->s = s; rc->stop = 0;
    InitializeCriticalSection(&rc->cs);
    hn = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nTransfer-Encoding: chunked\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n", mime);
    if (hn <= 0 || !SendAll(s, hdr, hn)) {
        DeleteCriticalSection(&rc->cs); free(rc); return;
    }

    PbSetRawRelay(player, RelayRawSink, rc);
    /* 客户端断开（sink 置 stop）/ 电台停止或切台（代号变）/ 12 小时兜底 */
    while (!rc->stop) {
        if ((int)g_pbGen != gen || (PbPlayer*)g_pbPlayer != player ||
            g_playState == 0 || g_radioPlayIdx < 0) break;
        if (waited >= 12UL * 3600UL * 1000UL) break;
        Sleep(250);
        waited += 250;
    }
    EnterCriticalSection(&rc->cs);
    rc->stop = 1;
    shutdown(rc->s, SD_BOTH);
    LeaveCriticalSection(&rc->cs);
    /* 实例未被替换才安全解绑；已替换说明它已销毁，指针无效，绝不能再碰 */
    if ((int)g_pbGen == gen && (PbPlayer*)g_pbPlayer == player)
        PbSetRawRelay(player, NULL, NULL);
    Sleep(200);   /* 宽限：在途 SrcRead 的最后一次 sink 调用跑完（stop 已置、socket 已关，安全） */
    EnterCriticalSection(&rc->cs);
    SendAll(s, "0\r\n\r\n", 5);
    LeaveCriticalSection(&rc->cs);
    DeleteCriticalSection(&rc->cs);
    free(rc);
}

/* /audio：流式输出当前播放的本地 mp3，支持 Range 拖动 */
static void HttpServeAudio(SOCKET s, const char *req)
{
    wchar_t path[MAX_PATH];
    HANDLE hf;
    LARGE_INTEGER fsize, start, end;
    int partial = 0;
    const char *rp;

    EnterCriticalSection(&g_nowCs);
    wcsncpy(path, g_nowPath, MAX_PATH - 1); path[MAX_PATH - 1] = 0;
    LeaveCriticalSection(&g_nowCs);
    if (!path[0] || wcsncmp(path, L"http://", 7) == 0 ||
        wcsncmp(path, L"https://", 8) == 0) {
        /* 电台直播：走 chunked 中继，把已剥离 ICY 的裸流推给手机 */
        if (g_radioPlayIdx >= 0) {
            HttpServeAudioLive(s);
            return;
        }
        /* 未缓存的播客（边下边播）：把剧集原始地址 302 丢给手机，
         * <audio> 直连流媒体服务器——可拖动进度，也不占中继线程 */
        {
            char *u8 = g_playUrl ? WToU8(g_playUrl) : NULL;
            if (u8 && u8[0]) {
                size_t need = strlen(u8) + 160;
                char *hdr = (char*)malloc(need);
                if (hdr) {
                    int n = snprintf(hdr, need,
                        "HTTP/1.1 302 Found\r\nLocation: %s\r\nContent-Length: 0\r\n"
                        "Cache-Control: no-store\r\nConnection: close\r\n\r\n", u8);
                    if (n > 0) SendAll(s, hdr, n);
                    free(hdr);
                }
            } else {
                HttpRespond(s, "404 Not Found", "text/plain", "not playing", 11);
            }
            free(u8);
        }
        return;
    }

    hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (hf == INVALID_HANDLE_VALUE) {
        HttpRespond(s, "404 Not Found", "text/plain", "no file", 7);
        return;
    }
    fsize.QuadPart = 0;
    GetFileSizeEx(hf, &fsize);
    start.QuadPart = 0;
    end.QuadPart = fsize.QuadPart > 0 ? fsize.QuadPart - 1 : 0;

    rp = strstr(req, "\r\nRange:");
    if (!rp) rp = strstr(req, "\r\nrange:");
    if (rp) {
        const char *bp = strstr(rp, "bytes=");
        if (bp) {
            char *ep1;
            bp += 6;
            if (*bp == '-') {
                /* 后缀形式 bytes=-N：最后 N 字节（iOS Safari 探测时长会用） */
                long long suf = strtoll(bp + 1, NULL, 10);
                if (suf > 0 && fsize.QuadPart > 0) {
                    if (suf > fsize.QuadPart) suf = fsize.QuadPart;
                    start.QuadPart = fsize.QuadPart - suf;
                    partial = 1;
                }
            } else {
                long long a = strtoll(bp, &ep1, 10);
                if (ep1 > bp && a >= 0) {
                    long long b = -1;
                    if (*ep1 == '-' && ep1[1] >= '0' && ep1[1] <= '9')
                        b = strtoll(ep1 + 1, NULL, 10);
                    if (a >= fsize.QuadPart) {
                        /* 起点超出文件：416，浏览器会自行重新请求 */
                        char h[200];
                        int m = snprintf(h, sizeof(h),
                            "HTTP/1.1 416 Range Not Satisfiable\r\n"
                            "Content-Range: bytes */%d\r\nContent-Length: 0\r\n"
                            "Connection: close\r\n\r\n", (int)fsize.QuadPart);
                        if (m > 0) SendAll(s, h, m);
                        CloseHandle(hf);
                        return;
                    }
                    start.QuadPart = a;
                    if (b >= 0 && b < fsize.QuadPart) end.QuadPart = b;
                    partial = 1;
                }
            }
        }
    }
    {
        char hdr[512];
        long long remain = end.QuadPart - start.QuadPart + 1;
        int n;
        if (partial)
            n = snprintf(hdr, sizeof(hdr),
                "HTTP/1.1 206 Partial Content\r\nContent-Type: audio/mpeg\r\n"
                "Accept-Ranges: bytes\r\nContent-Range: bytes %d-%d/%d\r\n"
                "Content-Length: %d\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                (int)start.QuadPart, (int)end.QuadPart, (int)fsize.QuadPart, (int)remain);
        else
            n = snprintf(hdr, sizeof(hdr),
                "HTTP/1.1 200 OK\r\nContent-Type: audio/mpeg\r\n"
                "Accept-Ranges: bytes\r\nContent-Length: %d\r\n"
                "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                (int)remain);
        if (n <= 0 || !SendAll(s, hdr, n)) { CloseHandle(hf); return; }
        SetFilePointerEx(hf, start, NULL, FILE_BEGIN);
        {
            char buf[65536];
            while (remain > 0) {
                DWORD want = remain > (long long)sizeof(buf) ? sizeof(buf) : (DWORD)remain;
                DWORD got = 0;
                if (!ReadFile(hf, buf, want, &got, NULL) || got == 0) break;
                if (!SendAll(s, buf, (int)got)) break;
                remain -= got;
            }
        }
    }
    CloseHandle(hf);
}

/* /cmd?a=xxx[&m=分钟]：遥控电脑（等价于点主窗口按钮 / 快进15秒 / 定时关机） */
static void HttpServeCmd(SOCKET s, const char *pathq)
{
    const char *a = strstr(pathq, "a=");
    int id = 0, mins = 0;
    const char *mp;
    if (!a) { HttpRespond(s, "200 OK", "application/json", "{\"ok\":0}", 7); return; }
    a += 2;
    /* playep 必须在 play 之前判断（前缀匹配），shutoff 同理在 shut 之前 */
    if      (strncmp(a, "playep", 6) == 0) {
        const char *pp = strstr(pathq, "&p="), *ep = strstr(pathq, "&e=");
        if (pp && ep && g_hwnd)
            PostMessageW(g_hwnd, WM_APP_REMOTE_PLAYEP, (WPARAM)atoi(pp + 3), (LPARAM)atoi(ep + 3));
    }
    else if (strncmp(a, "playradio", 9) == 0) {
        const char *ip = strstr(pathq, "&i=");
        if (ip && g_hwnd) {
            int idx = atoi(ip + 3);
            if (idx >= 0 && idx < g_radioCount)
                PostMessageW(g_hwnd, WM_APP_REMOTE_PLAYRADIO, (WPARAM)idx, 0);
        }
    }
    else if (strncmp(a, "play", 4) == 0)    id = IDC_BTN_PLAY;
    else if (strncmp(a, "prev", 4) == 0)    id = IDC_BTN_PREV;
    else if (strncmp(a, "next", 4) == 0)    id = IDC_BTN_NEXT;
    else if (strncmp(a, "stop", 4) == 0)    id = IDC_BTN_STOP;
    else if (strncmp(a, "seek", 4) == 0) {
        const char *pp = strstr(pathq, "&p=");
        if (pp && g_hwnd) {
            int pm = atoi(pp + 3);
            if (pm < 0) pm = 0;
            if (pm > 1000) pm = 1000;
            PostMessageW(g_hwnd, WM_APP_REMOTE_POS, (WPARAM)pm, 0);
        }
    }
    else if (strncmp(a, "vol", 3) == 0) {
        const char *vp = strstr(pathq, "&v=");
        if (vp && g_hwnd)
            PostMessageW(g_hwnd, WM_APP_REMOTE_VOL, (WPARAM)atoi(vp + 3), 0);
    }
    else if (strncmp(a, "mode", 4) == 0) {
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_REMOTE_MODE, 0, 0);
    }
    else if (strncmp(a, "speed", 5) == 0) {
        const char *vp = strstr(pathq, "&v=");
        if (vp && g_hwnd) {
            int v = atoi(vp + 3);
            if (v < 50) v = 50;
            if (v > 300) v = 300;
            PostMessageW(g_hwnd, WM_APP_REMOTE_SPEED, (WPARAM)v, 0);
        }
    }
    else if (strncmp(a, "back", 4) == 0)    { if (g_hwnd) PostMessageW(g_hwnd, WM_APP_REMOTE_SEEK, 0, 0); }
    else if (strncmp(a, "fwd", 3) == 0)     { if (g_hwnd) PostMessageW(g_hwnd, WM_APP_REMOTE_SEEK, 1, 0); }
    else if (strncmp(a, "shutoff", 7) == 0) { if (g_hwnd) PostMessageW(g_hwnd, WM_APP_REMOTE_SHUT, 0, 0); }
    else if (strncmp(a, "shut", 4) == 0) {
        mp = strstr(pathq, "&m=");
        if (mp) {
            mins = atoi(mp + 3);
            if (mins < 1) mins = 1;
            if (mins > 600) mins = 600;
            if (g_hwnd) PostMessageW(g_hwnd, WM_APP_REMOTE_SHUT, (WPARAM)mins, 0);
        }
    }
    if (id && g_hwnd)
        PostMessageW(g_hwnd, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), 0);
    HttpRespond(s, "200 OK", "application/json", "{\"ok\":1}", 7);
}

/* 单个客户端连接：读请求行与头部，路由到对应处理函数，关闭 */
static DWORD WINAPI PhoneClientThread(LPVOID p)
{
    SOCKET c = (SOCKET)(UINT_PTR)p;
    char req[4096];
    int total = 0, n;
    DWORD tv = 8000;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    tv = 15000;   /* 发送也设超时：手机卡住时线程不会永久挂住 */
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));
    while (total < (int)sizeof(req) - 1) {
        n = recv(c, req + total, (int)sizeof(req) - 1 - total, 0);
        if (n <= 0) break;
        total += n;
        req[total] = 0;
        if (strstr(req, "\r\n\r\n")) break;
    }
    if (total > 0) {
        char *sp = strchr(req, ' ');
        if (sp) {
            char *path = sp + 1;
            char *end = strchr(path, ' ');
            if (end) *end = 0;
            if      (strncmp(path, "/audio", 6) == 0) HttpServeAudio(c, req);
            else if (strncmp(path, "/status", 7) == 0) HttpServeStatus(c);
            else if (strncmp(path, "/pods", 5) == 0)  HttpServePods(c);
            else if (strncmp(path, "/radios", 7) == 0) HttpServeRadios(c);
            else if (strncmp(path, "/radio", 6) == 0)  HttpServeRadioPlay(c, path);
            else if (strncmp(path, "/eps", 4) == 0)   HttpServeEps(c, path);
            else if (strncmp(path, "/cmd", 4) == 0)   HttpServeCmd(c, path);
            else HttpServeHome(c);
        }
    }
    closesocket(c);
    return 0;
}

static DWORD WINAPI PhoneServerThread(LPVOID p)
{
    (void)p;
    while (!g_httpStop) {
        SOCKET c = accept(g_httpSock, NULL, NULL);
        HANDLE th;
        if (c == INVALID_SOCKET) {
            /* 监听 socket 被关闭 → 退场退出；其它瞬时错误（如 WSAENOBUFS）
             * 只歇一下继续，不能让服务线程悄悄死掉（表现为手机一直超时） */
            if (g_httpStop || g_httpSock == INVALID_SOCKET) break;
            Sleep(100);
            continue;
        }
        th = CreateThread(NULL, 0, PhoneClientThread, (LPVOID)(UINT_PTR)c, 0, NULL);
        if (th) CloseHandle(th);
        else closesocket(c);
    }
    return 0;
}

/* 防火墙规则是否存在，且指向当前 exe。
 * 只按规则名判断不够：复制或移动过 exe 时，旧规则指向别的路径，本机浏览器
 * 能打开页面，局域网却会被防火墙直接拦掉（手机一直转圈/超时）。
 * netsh verbose 输出带 Program: 完整路径，按路径再校验一次。 */
static int FirewallRuleExists(void)
{
    char tmp[MAX_PATH], cmd[760], buf[4096], exeA[MAX_PATH * 2];
    wchar_t exeW[MAX_PATH];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    HANDLE hf;
    DWORD got;
    int found = 0;
    if (GetTempPathA(sizeof(tmp), tmp) == 0) return 0;   /* 拿不到临时目录：视为无规则，最多多弹一次询问，无害 */
    strncat(tmp, "ltfw.txt", sizeof(tmp) - strlen(tmp) - 1);
    DeleteFileA(tmp);
    snprintf(cmd, sizeof(cmd),
        "cmd /c netsh advfirewall firewall show rule name=\"LiteTune Phone\" verbose "
        "> \"%s\" 2>&1", tmp);
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    ZeroMemory(&pi, sizeof(pi));
    if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE,
                       CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    hf = CreateFileA(tmp, GENERIC_READ, FILE_SHARE_READ, NULL,
                     OPEN_EXISTING, 0, NULL);
    if (hf != INVALID_HANDLE_VALUE) {
        if (ReadFile(hf, buf, sizeof(buf) - 1, &got, NULL) && got > 0) {
            buf[got] = 0;
            /* 重定向文件由 cmd 按控制台 OEM 编码写入，路径也按 OEM 编码比较 */
            if (GetModuleFileNameW(NULL, exeW, MAX_PATH) &&
                WideCharToMultiByte(CP_OEMCP, 0, exeW, -1, exeA, sizeof(exeA),
                                    NULL, NULL) > 0 &&
                StrStrIA(buf, "LiteTune Phone") && StrStrIA(buf, exeA))
                found = 1;
        }
        CloseHandle(hf);
    }
    return found;
}

/* 确保防火墙入站规则存在：不存在就提权添加（弹 UAC），
 * 等待提权进程结束后再校验一次。
 * 先删旧规则（防 exe 路径过期），再按当前路径添加；
 * profile=any 覆盖公用/专用/域网络。返回 1=规则确认存在 */
static int FirewallRuleEnsure(void)
{
    wchar_t exe[MAX_PATH], params[900];
    SHELLEXECUTEINFOW sei;
    if (FirewallRuleExists()) return 1;
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    swprintf(params, 900,
        L"/c netsh advfirewall firewall delete rule name=\"LiteTune Phone\" >nul 2>&1 & "
        L"netsh advfirewall firewall add rule name=\"LiteTune Phone\" "
        L"dir=in action=allow program=\"%s\" enable=yes profile=any", exe);
    ZeroMemory(&sei, sizeof(sei));
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = L"cmd.exe";
    sei.lpParameters = params;
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) return 0;   /* 用户拒绝 UAC 等 */
    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 15000);
        CloseHandle(sei.hProcess);
    }
    return FirewallRuleExists();
}

/* 删除 LiteTune Phone 入站防火墙规则（提权，弹 UAC）。
 * 返回 1=规则已不存在（删除成功或本就没有），0=仍存在或执行被取消 */
static int FirewallRuleDelete(void)
{
    wchar_t params[512];
    SHELLEXECUTEINFOW sei;
    if (!FirewallRuleExists()) return 1;   /* 本就没有，无需操作 */
    swprintf(params, 512,
        L"/c netsh advfirewall firewall delete rule name=\"LiteTune Phone\" >nul 2>&1");
    ZeroMemory(&sei, sizeof(sei));
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = L"cmd.exe";
    sei.lpParameters = params;
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) return 0;   /* 用户拒绝 UAC 等 */
    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 15000);
        CloseHandle(sei.hProcess);
    }
    return !FirewallRuleExists();
}

static int PhoneServerStart(void)
{
    WSADATA wsa;
    struct sockaddr_in addr;
    int one = 1;
    int i, nPorts = (int)(sizeof(PHONE_PORTS) / sizeof(PHONE_PORTS[0]));
    if (g_httpThread) return 1;   /* 已在运行 */
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;
    g_httpSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_httpSock == INVALID_SOCKET) { WSACleanup(); return 0; }
    setsockopt(g_httpSock, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));
    ZeroMemory(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    g_httpPort = 0;
    for (i = 0; i < nPorts; i++) {
        addr.sin_port = htons(PHONE_PORTS[i]);
        if (bind(g_httpSock, (struct sockaddr*)&addr, sizeof(addr)) == 0 &&
            listen(g_httpSock, 32) == 0) {
            g_httpPort = PHONE_PORTS[i];
            break;
        }
    }
    if (!g_httpPort) {
        closesocket(g_httpSock);
        g_httpSock = INVALID_SOCKET;
        WSACleanup();
        return 0;
    }
    g_httpStop = 0;
    g_httpThread = CreateThread(NULL, 0, PhoneServerThread, NULL, 0, NULL);
    if (!g_httpThread) {
        closesocket(g_httpSock);
        g_httpSock = INVALID_SOCKET;
        g_httpPort = 0;
        WSACleanup();
        return 0;
    }
    /* 无论绑到哪个端口，手机都属于“入站连接”，Windows 防火墙默认拦：
     * 提权加一条入站规则（仅弹一次 UAC）。复制到别的电脑首次运行时
     * 也会在这里重新询问——这正是“换电脑就连不上”的原因。
     * 返回 2=服务已启动但规则没建成（用户拒绝 UAC 等） */
    return FirewallRuleEnsure() ? 1 : 2;
}

static void PhoneServerStop(void)
{
    if (!g_httpThread) return;
    g_httpStop = 1;
    if (g_httpSock != INVALID_SOCKET) {
        closesocket(g_httpSock);      /* 使 accept 立即失败退出 */
        g_httpSock = INVALID_SOCKET;
    }
    WaitForSingleObject(g_httpThread, 3000);
    CloseHandle(g_httpThread);
    g_httpThread = NULL;
    WSACleanup();
}

/* ================= UI 逻辑 ================= */
/* 切换剧集列表列头：普通=标题/日期/时长；缓存视图=播客/标题/时长 */
static void SetEpisodeColumns(int cached)
{
    const wchar_t *titlesNormal[3] = { tr(TR_COL_TITLE), tr(TR_COL_DATE), tr(TR_COL_DUR) };
    const wchar_t *titlesCache[3]  = { tr(TR_COL_PODCAST), tr(TR_COL_TITLE), tr(TR_COL_DUR) };
    const wchar_t **titles = cached ? titlesCache : titlesNormal;
    int widths[3], i;
    if (cached) {
        RECT rc;
        int need = 46;
        /* 已缓存视图的列宽是算出来的，不受用户拖拽控制：时长列要同时装下
         * 表头文字（Duration / 时长）和 "01:51:36" 这种值，否则会被硬裁 */
        {
            HDC dc = GetDC(g_listEp);
            if (dc) {
                HFONT f = (HFONT)SendMessageW(g_listEp, WM_GETFONT, 0, 0);
                HGDIOBJ oldf;
                SIZE sz;
                if (!f) f = g_font;
                oldf = SelectObject(dc, f);
                GetTextExtentPoint32W(dc, L"01:51:36", 8, &sz);
                need = sz.cx + 22;
                GetTextExtentPoint32W(dc, titles[2], (int)wcslen(titles[2]), &sz);
                if (need < sz.cx + 22) need = sz.cx + 22;
                SelectObject(dc, oldf);
                ReleaseDC(g_listEp, dc);
            }
        }
        GetClientRect(g_listEp, &rc);
        widths[0] = 84;
        widths[2] = need;
        widths[1] = (rc.right - rc.left) - widths[0] - widths[2] - 24;
        if (widths[1] < 60) widths[1] = 60;
    } else {
        /* 普通视图三列完全按用户拖出来的宽度（退出时回写 g_colW）；
         * 超出可视区时用自绘的 g_hsEp 横向滚动，不自动改列宽 */
        widths[0] = g_colW[0]; widths[1] = g_colW[1]; widths[2] = g_colW[2];
    }
    while (SendMessageW(g_listEp, LVM_DELETECOLUMN, 0, 0)) {}
    for (i = 0; i < 3; i++) {
        LVCOLUMNW col;
        ZeroMemory(&col, sizeof(col));
        col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        col.cx = widths[i];
        col.iSubItem = i;
        col.pszText = (wchar_t*)titles[i];
        SendMessageW(g_listEp, LVM_INSERTCOLUMNW, i, (LPARAM)&col);
    }
    /* 新建列会丢失 HDF_OWNERDRAW，暗色下要重新设置 */
    ApplyHeaderTheme();
}

/* 当前剧集列表对应的播客（可能是“已缓存”虚拟播客） */
static Podcast* ActivePodcast(void)
{
    if (g_activeTab == 1) return NULL;   /* 电台与播客内容互不相通 */
    if (g_viewCached) return &g_cachePod;
    if (g_curPod >= 0 && g_curPod < g_podCount) return &g_pods[g_curPod];
    return NULL;
}

/* ---------- 剧集行映射（过滤后列表行号不再等于剧集下标） ---------- */

static void EpMapPush(int ep)
{
    if (g_epMapCount >= g_epMapCap) {
        int nc = g_epMapCap ? g_epMapCap * 2 : 128;
        int *nb = (int*)realloc(g_epMap, nc * sizeof(int));
        if (!nb) return;
        g_epMap = nb; g_epMapCap = nc;
    }
    g_epMap[g_epMapCount++] = ep;
}

/* 列表行 → 剧集下标；越界/无映射返回 -1 */
static int EpIdxOfRow(int row)
{
    return (row >= 0 && row < g_epMapCount) ? g_epMap[row] : -1;
}

/* 剧集下标 → 列表行；未显示（被过滤掉）返回 -1 */
static int RowOfEpIdx(int ep)
{
    int i;
    for (i = 0; i < g_epMapCount; i++)
        if (g_epMap[i] == ep) return i;
    return -1;
}

/* 列表日期列只显示到天（"YYYY/MM/DD"），完整时分看行悬停提示 */
static const wchar_t* EpListDateShort(const wchar_t *full)
{
    static wchar_t buf[16];
    if (!full || !*full) return L"";
    wcsncpy(buf, full, 10);
    buf[10] = 0;
    return buf;
}

/* 列表标题：订阅视图里已收藏的剧集加 ★ 前缀（静态缓冲，插入即被 ListView 复制） */
static const wchar_t* EpListTitle(const Podcast *p, int ep)
{
    static wchar_t buf[2048];
    Episode *e = &p->eps[ep];
    const wchar_t *t = (e->title && *e->title) ? e->title : L"";
    if (g_viewCached || !p->feedUrl) return t;
    if (!FavHas(LastEpHash(p->feedUrl), e->url)) return t;
    swprintf(buf, 2048, L"★ %s", t);
    return buf;
}

/* 过滤判定：标题子串（大小写不敏感）+ 可选“只看已收藏/已缓存” */
static int EpMatchesFilter(const Podcast *p, int ep)
{
    Episode *e = &p->eps[ep];
    if (g_favOnly) {
        if (g_viewCached || !p->feedUrl) return 0;
        if (!FavHas(LastEpHash(p->feedUrl), e->url)) return 0;
    }
    if (g_cacheOnly && !g_viewCached && !EpisodeIsCached(e)) return 0;
    if (g_epFilter[0]) {
        const wchar_t *t = (e->title && *e->title) ? e->title : L"";
        if (!StrStrIW(t, g_epFilter)) return 0;
    }
    return 1;
}

/* 用当前播客的剧集填充 ListView（调用前数组应已排序）。
 * WM_SETREDRAW 括起来：几百条时逐条插入的中间重绘既闪又慢，一次画完秒出 */
static void FillEpisodeList(void)
{
    Podcast *p = ActivePodcast();
    int i;
    if (!p) return;
    g_epMapCount = 0;
    SendMessageW(g_listEp, WM_SETREDRAW, FALSE, 0);
    SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
    for (i = 0; i < p->epCount; i++) {
        wchar_t dur[16];
        LVITEMW lvi;
        int row;
        if (!EpMatchesFilter(p, i)) continue;
        ZeroMemory(&lvi, sizeof(lvi));
        lvi.mask = LVIF_TEXT | LVIF_PARAM;
        lvi.iItem = g_epMapCount;
        lvi.lParam = i;
        /* 缓存视图列序是 播客/标题/时长，普通视图是 标题/日期/时长 */
        lvi.pszText = (wchar_t*)(g_viewCached
            ? (p->eps[i].author ? p->eps[i].author : L"")
            : EpListTitle(p, i));
        row = (int)SendMessageW(g_listEp, LVM_INSERTITEMW, 0, (LPARAM)&lvi);
        if (row < 0) continue;
        EpMapPush(i);

        /* 子列不能用 LVIF_PARAM（只对 iSubItem=0 合法），否则设置失败，
         * 表现为标题正常、日期/时长空白 */
        lvi.mask = LVIF_TEXT;
        lvi.lParam = 0;
        lvi.iItem = row;
        lvi.iSubItem = 1;
        lvi.pszText = g_viewCached
            ? p->eps[i].title
            : (wchar_t*)EpListDateShort(p->eps[i].dateKey ? p->eps[i].dateText : L"");
        SendMessageW(g_listEp, LVM_SETITEMW, 0, (LPARAM)&lvi);

        FmtTime(p->eps[i].durationSec, dur, 16);
        lvi.iSubItem = 2;
        lvi.pszText = p->eps[i].durationSec > 0 ? dur : L"";
        SendMessageW(g_listEp, LVM_SETITEMW, 0, (LPARAM)&lvi);
    }
    SendMessageW(g_listEp, WM_SETREDRAW, TRUE, 0);
    FitListViewHeader(g_listEp);   /* 条目变化会改原生滚动条状态，表头随之被压窄 */
    InvalidateRect(g_listEp, NULL, TRUE);
}

/* 构建剧集 tooltip 文本（标题+播客/日期+时长），写入 buf */
static void BuildEpisodeTipText(wchar_t *buf, int bufMax, int i)
{
    Podcast *p = ActivePodcast();
    Episode *e;
    wchar_t dur[16];
    int pos = 0;
    buf[0] = 0;
    i = EpIdxOfRow(i);   /* 入参是列表行号，转成剧集下标 */
    if (!p || i < 0 || i >= p->epCount) return;
    e = &p->eps[i];
    if (e->title && *e->title)
        pos += swprintf(buf + pos, bufMax - pos, L"%s", e->title);
    if (g_viewCached) {
        if (e->author && *e->author)
            pos += swprintf(buf + pos, bufMax - pos,
                            tr(TR_TIP_PODCAST_FMT), e->author);
    } else if (p->title && *p->title) {
        pos += swprintf(buf + pos, bufMax - pos,
                        tr(TR_TIP_PODCAST_FMT), p->title);
    }
    if (!g_viewCached && e->dateKey)
        pos += swprintf(buf + pos, bufMax - pos,
                        tr(TR_TIP_PUBDATE_FMT), e->dateText);
    if (e->durationSec > 0) {
        FmtTime(e->durationSec, dur, 16);
        pos += swprintf(buf + pos, bufMax - pos,
                        tr(TR_TIP_DUR_FMT), dur);
    }
}

/* 把字段拼成 "【标题】\r\n内容\r\n\r\n..." 塞进简介框 */
static void ShowDetailField(wchar_t *buf, size_t bufSize, size_t *pos,
                            const wchar_t *label, const wchar_t *value)
{
    if (!value || !*value) return;
    *pos += swprintf(buf + *pos, bufSize - *pos,
        L"【%s】\r\n%s\r\n\r\n", label, value);
}

static void ShowPodcastDetail(int idx)
{
    static wchar_t buf[32768];
    size_t pos = 0;
    Podcast *p;
    wchar_t *feedW = NULL;
    if (idx < 0 || idx >= g_podCount) return;
    p = &g_pods[idx];
    buf[0] = 0;
    ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_F_TITLE), p->title);
    ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_F_DESC), p->desc);
    ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_F_AUTHOR), p->author);
    ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_F_LANG), p->lang);
    ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_F_HOME), p->link);
    ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_F_COPYRIGHT), p->copyright);
    if (p->feedUrl) {
        feedW = U8ToW(p->feedUrl);
        if (feedW) {
            ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_F_FEEDURL), feedW);
            free(feedW);
        }
    }
    SetWindowTextW(g_editDesc, buf);
}

/* 浏览别的剧集时不要换掉正在播放那一集的字幕：桌面字幕和外挂窗只跟播放内容走。
 * 注意用 g_playPod/g_playUrl 判断，而不是 g_playState——先下后播时
 * 下载阶段状态还是 0，但目标剧集已经确定，此时若跟着鼠标走会把章节/字幕清空 */
static Episode* PlayingEpisode(Podcast **outPod);   /* 定义在下 */
static int SubFollowsEpisode(const wchar_t *url)
{
    Episode *pe;
    if (g_playPod < 0 || !g_playUrl) return 1;
    if (url && wcscmp(g_playUrl, url) == 0) return 1;
    if (!url) return 0;
    /* 已缓存视图播的是本地文件，路径与 RSS 地址不同：按缓存哈希认同一集 */
    pe = PlayingEpisode(NULL);
    return pe && pe->localFile && pe->cacheHash && CacheUrlHash(url) == pe->cacheHash;
}

/* 正在播放（或待播）的剧集；没有则返回 NULL */
static Episode* PlayingEpisode(Podcast **outPod)
{
    int i;
    if (g_playPod >= 0 && g_playPod <= g_podCount && g_playUrl) {
        Podcast *pp = (g_playPod == g_podCount) ? &g_cachePod : &g_pods[g_playPod];
        if (g_playEp >= 0 && g_playEp < pp->epCount) {
            Episode *e = &pp->eps[g_playEp];
            if (e->url && wcscmp(e->url, g_playUrl) == 0) {
                if (outPod) *outPod = pp;
                return e;
            }
        }
        /* 列表顺序变了：按 URL 兜底找 */
        for (i = 0; i <= g_podCount; i++) {
            Podcast *q = (i == g_podCount) ? &g_cachePod : &g_pods[i];
            int j;
            for (j = 0; j < q->epCount; j++) {
                if (q->eps[j].url && wcscmp(q->eps[j].url, g_playUrl) == 0) {
                    if (outPod) *outPod = q;
                    return &q->eps[j];
                }
            }
        }
    }
    return NULL;
}

/* 当前列表选中的剧集；未播放时字幕/章节跟随它 */
static Episode* SelectedEpisode(Podcast **outPod)
{
    Podcast *p;
    if (g_curPod < 0 || g_curEp < 0) return NULL;
    p = (g_curPod == g_podCount) ? &g_cachePod : &g_pods[g_curPod];
    if (g_curEp >= p->epCount) return NULL;
    if (outPod) *outPod = p;
    return &p->eps[g_curEp];
}

/* 加载字幕/章节（共用 g_subCues，内容类型由 g_subBarKind 决定，与简介 tab 无关）：
 * 播放中跟播放剧集，未播放跟选中剧集；面板列表与桌面字幕窗共用这份数据。 */
/* 按缓存哈希在已加载订阅里找回原剧集：离线视图也就能用字幕/章节；
 * outPod 回传所属播客，字幕落盘用真实播客名而不是“已缓存”占位名 */
static Episode* FindEpByCacheHash(unsigned int h, Podcast **outPod)
{
    int i, j;
    if (!h) return NULL;
    for (i = 0; i < g_podCount; i++) {
        Podcast *q = &g_pods[i];
        for (j = 0; j < q->epCount; j++) {
            Episode *e = &q->eps[j];
            if (!e->localFile && e->url && CacheUrlHash(e->url) == h) {
                if (outPod) *outPod = q;
                return e;
            }
        }
    }
    return NULL;
}

/* 按列表下标定位“真实的”剧集/播客：已缓存视图只有本地文件，
 * 按哈希找回原条目，导入字幕/网络字幕地址才有落点 */
static Episode* ResolveSubEpisode(int podIdx, int epIdx, Podcast **outPod)
{
    Podcast *p;
    Episode *e;

    if (podIdx == g_podCount) p = &g_cachePod;
    else if (podIdx >= 0 && podIdx < g_podCount) p = &g_pods[podIdx];
    else return NULL;
    if (epIdx < 0 || epIdx >= p->epCount) return NULL;
    e = &p->eps[epIdx];
    if (e->localFile) {
        if (!e->cacheHash) return NULL;
        return FindEpByCacheHash(e->cacheHash, outPod);
    }
    if (!e->url) return NULL;
    if (outPod) *outPod = p;
    return e;
}

static void LoadSubForCurTab(void)
{
    Podcast *p = NULL;
    Episode *e;
    int want = g_subBarKind;

    /* 电台直播流没有字幕与章节：清掉上一集的条目，
     * 章节 tab 由 SubRefreshUI 用 ICY 实时曲目兜底显示 */
    if (g_radioPlayIdx >= 0) {
        FreeSubCues();
        free(g_subTransUrl);
        g_subTransUrl = NULL;
        return;
    }

    e = PlayingEpisode(&p);
    if (!e) e = SelectedEpisode(&p);
    if (!e) return;

    /* 离线视图的条目只有本地文件路径：按文件名哈希找回原剧集，
     * 继续用它的播客名/标题/transcriptUrl/chaptersUrl，字幕和章节才不会丢 */
    if (e->localFile) {
        Podcast *srcPod = NULL;
        Episode *src = FindEpByCacheHash(e->cacheHash, &srcPod);
        if (!src) {
            FreeSubCues();
            free(g_subTransUrl);
            g_subTransUrl = NULL;
            return;
        }
        e = src;
        p = srcPod;
    }

    /* 切换内容类型时同步清空：列表和桌面字幕窗都会显示“没有字幕/章节”提示，
     * 不会把上一种内容当成当前 tab 的数据 */
    if (g_subKind != want) {
        FreeSubCues();
        free(g_subTransUrl);
        g_subTransUrl = NULL;
    }

    if (want == 2) {
        if (e->chaptersUrl && e->chaptersUrl[0]) {
            LoadChapters(e->url, p->title, e->title, e->chaptersUrl);
        } else {
            /* 该集没有章节：立即清掉上一集的章节，不要残留旧数据 */
            FreeSubCues();
            free(g_subTransUrl);
            g_subTransUrl = NULL;
        }
        return;
    }

    {
        char *u8 = WToU8(e->url);
        const char *ov = u8 ? SubOvFind(LastEpHash(u8)) : NULL;
        const char *tu; const wchar_t *eu;
        if (ov && ov[0] == 0) { eu = NULL; tu = NULL; }
        else if (ov && strcmp(ov, "local") == 0) { eu = e->url; tu = NULL; }
        else { eu = e->url; tu = (ov && ov[0]) ? ov : e->transcriptUrl; }
        LoadTranscript(eu, p->title, e->title, tu);
        free(u8);
    }
}

static void ShowEpisodeDetail(int podIdx, int epIdx)
{
    static wchar_t buf[32768];
    size_t pos = 0;
    Podcast *p;
    Episode *e;
    wchar_t dur[16];
    if (podIdx == g_podCount) p = &g_cachePod;
    else if (podIdx >= 0 && podIdx < g_podCount) p = &g_pods[podIdx];
    else return;
    if (epIdx < 0 || epIdx >= p->epCount) return;
    e = &p->eps[epIdx];
    buf[0] = 0;
    ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_F_TITLE), e->title);
    ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_F_DESC), e->desc);
    if (g_viewCached)
        ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_COL_PODCAST), e->author);
    else
        ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_F_AUTHOR), e->author);
    if (e->dateKey) ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_F_PUBDATE), e->dateText);
    if (e->durationSec > 0) {
        FmtTime(e->durationSec, dur, 16);
        ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_COL_DUR), dur);
    }
    ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos,
                    e->localFile ? tr(TR_F_LOCALFILE) : tr(TR_F_LINK), e->url);
    SetWindowTextW(g_editDesc, buf);

    /* 按当前 tab 加载该集字幕/章节（异步，简介 tab 不加载） */
    LoadSubForCurTab();
    SubRefreshUI();
}

/* “已缓存”虚拟行被选中：扫描缓存目录，换成 播客/标题/时长 列 */
static void SelectCachedView(void)
{
    static wchar_t buf[256];
    g_viewCached = 1;
    g_curPod = g_podCount;
    g_curEp = -1;               /* 进入缓存视图时重置剧集选中 */
    FreeCachePodcast();
    LoadCachePodcast();
    RebindPlayingEp(&g_cachePod);   /* 重新扫描会重排，绿色播放标记需按 URL 找回 */
    SetEpisodeColumns(1);
    FillEpisodeList();
    swprintf(buf, 256, tr(TR_CACHE_VIEW_DESC), g_cachePod.epCount);
    SetWindowTextW(g_editDesc, buf);
}

/* ---------- Radio tab ---------- */

static void ShowRadioDetail(int idx);   /* 前置声明：FillRadioList 先用到 */
static void ScanRadioRecs(void);
static void FillRadioRecordings(void);
static void ShowRecSummary(void);
static void PlayRecording(int i);

/* 中间列表切成“曲目 / 时间”两列（电台 tab 专用，与播客剧集列表互不复用） */
static void SetRadioColumns(void)
{
    const wchar_t *titles[2] = { tr(TR_COL_TRACK), tr(TR_COL_TIME) };
    int widths[2], i;
    RECT rc;
    GetClientRect(g_listEp, &rc);
    widths[1] = 88;
    widths[0] = (rc.right - rc.left) - widths[1] - 24;
    if (widths[0] < 80) widths[0] = 80;
    while (SendMessageW(g_listEp, LVM_DELETECOLUMN, 0, 0)) {}
    for (i = 0; i < 2; i++) {
        LVCOLUMNW col;
        ZeroMemory(&col, sizeof(col));
        col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        col.cx = widths[i];
        col.iSubItem = i;
        col.pszText = (wchar_t*)titles[i];
        SendMessageW(g_listEp, LVM_INSERTCOLUMNW, i, (LPARAM)&col);
    }
    ApplyHeaderTheme();
}

/* 一条曲目历史（"秒\t曲目"）→ 中间列表一行。
 * histIdx：该行在 g_radios[i].hist[] 中的真实下标（用于点击回查完整时间）；
 * tab 前是 Unix 秒，用 FormatRadioHistTime 转成 "周X/HH:MM" 显示 */
static void RadioHistAddRow(const wchar_t *line, int histIdx)
{
    wchar_t ts[32], title[512];
    const wchar_t *tab;
    LVITEMW li;
    int idx;
    tab = line ? wcschr(line, L'\t') : NULL;
    if (tab) {
        long long sec = _wtoi64(line);
        FormatRadioHistTime(sec, ts, 32);
        wcsncpy(title, tab + 1, 511); title[511] = 0;
    } else {
        ts[0] = 0;
        wcsncpy(title, line ? line : L"", 511); title[511] = 0;
    }
    /* 电台曲目也走剧集过滤框 */
    if (g_epFilter[0] && !StrStrIW(title, g_epFilter)) return;
    ZeroMemory(&li, sizeof(li));
    li.mask = LVIF_TEXT | LVIF_PARAM;
    li.iItem = INT_MAX;
    li.iSubItem = 0;
    li.pszText = title;
    li.lParam = (LPARAM)(INT_PTR)histIdx;
    idx = (int)SendMessageW(g_listEp, LVM_INSERTITEMW, 0, (LPARAM)&li);
    if (idx >= 0) {
        /* 子项必须用干净的 LVITEM（只带 LVIF_TEXT），复用上面带 LVIF_PARAM 的结构
         * 会让部分 comctl32 把 lParam 当作设置项参数而丢掉子项文本 */
        ZeroMemory(&li, sizeof(li));
        li.mask = LVIF_TEXT;
        li.iItem = idx;
        li.iSubItem = 1;
        li.pszText = ts;
        SendMessageW(g_listEp, LVM_SETITEMW, 0, (LPARAM)&li);
    }
}

/* 曲目行里 tab 之后的部分（没有 tab 时整行就是曲目名） */
static const wchar_t* RadioHistTitle(const wchar_t *line)
{
    const wchar_t *t = line ? wcschr(line, L'\t') : NULL;
    return t ? t + 1 : (line ? line : L"");
}

/* 某台的曲目历史填进中间列表。时间升序时历史数组天然最旧在前；
 * 其它组合只排显示顺序，持久历史仍按时间追加 */
static void FillRadioHistory(int i)
{
    int j, n, *ord = NULL;
    g_radioSelTrackValid = 0;   /* 换台/重排后清掉旧的选中曲目信息 */
    SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
    SetRadioColumns();
    if (i < 0 || i >= g_radioCount) return;
    n = g_radios[i].histCount;
    if (n <= 0) return;
    if (g_radioHistSort == 0 && g_radioHistDir > 0) {
        for (j = 0; j < n; j++) RadioHistAddRow(g_radios[i].hist[j], j);
    } else {
        /* 只排显示顺序：n<=30，插入排序足够 */
        ord = (int*)malloc(n * sizeof(int));
        if (ord) {
            for (j = 0; j < n; j++) ord[j] = j;
            for (j = 1; j < n; j++) {
                int v = ord[j], k = j - 1;
                while (k >= 0) {
                    const wchar_t *a = g_radios[i].hist[ord[k]];
                    const wchar_t *b = g_radios[i].hist[v];
                    int c = (g_radioHistSort ? _wcsicmp(RadioHistTitle(a), RadioHistTitle(b))
                                             : (int)(RadioHistSec(a) - RadioHistSec(b))) * g_radioHistDir;
                    if (c <= 0) break;
                    ord[k + 1] = ord[k];
                    k--;
                }
                ord[k + 1] = v;
            }
            for (j = 0; j < n; j++) RadioHistAddRow(g_radios[i].hist[ord[j]], ord[j]);
            free(ord);
        } else {
            for (j = 0; j < n; j++) RadioHistAddRow(g_radios[i].hist[j], j);
        }
    }
    /* 新曲目在下方（升序）时滚到末尾，降序时滚到顶部 */
    SendMessageW(g_listEp, LVM_ENSUREVISIBLE,
                 g_radioHistDir > 0 ? (WPARAM)(n - 1) : 0, FALSE);
}

static void FillRadioList(void)
{
    int i, sel, row;
    unsigned int only;
    wchar_t recLine[128];
    ScanRadioRecs();
    SendMessageW(g_listPod, LB_RESETCONTENT, 0, 0);
    g_curPod = -1;
    g_curEp = -1;
    g_radioRecRow = -1;
    g_radioHintRow = -1;
    g_radioViewCount = 0;
    /* 分类过滤：只把该分类下的台放进列表，行号与下标从此不再相等 */
    only = (g_curRTab > 0 && g_curRTab <= g_rtabCount)
           ? g_rtabs[g_curRTab - 1].hash : 0;
    for (i = 0; i < g_radioCount; i++) {
        if (only && RadioTabOfIdx(i) != only) continue;
        SendMessageW(g_listPod, LB_ADDSTRING, 0, (LPARAM)g_radios[i].name);
        if (g_radioViewCount < MAX_RADIOS) g_radioView[g_radioViewCount++] = i;
    }
    /* 分类为空时给一行提示（不是可点的电台行，映射为 -1） */
    if (g_radioViewCount == 0 && only) {
        SendMessageW(g_listPod, LB_ADDSTRING, 0, (LPARAM)tr(TR_RTAB_EMPTY_HINT));
        g_radioHintRow = g_radioViewCount;
    }
    if (g_recCount > 0) {
        swprintf(recLine, 128, tr(TR_REC_LIST_FMT), g_recCount);
        SendMessageW(g_listPod, LB_ADDSTRING, 0, (LPARAM)recLine);
        g_radioRecRow = g_radioViewCount + (g_radioHintRow >= 0 ? 1 : 0);
    }
    if (g_radioCount == 0 && g_recCount > 0) {
        /* 只有录音：直接落在虚拟项上并列出录音 */
        g_radioSel = g_radioCount;
        LbSelectOne(g_listPod, g_radioRecRow);
        FillRadioRecordings();
        ShowRecSummary();
        return;
    }
    if (g_radioCount == 0) {
        SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
        SetRadioColumns();
        SetWindowTextW(g_editDesc, tr(TR_RADIO_EMPTY));
        return;
    }
    sel = (g_radioPlayIdx >= 0) ? g_radioPlayIdx : g_radioSel;
    if (sel < 0 || sel > g_radioCount) sel = 0;
    row = RowOfRadio(sel);
    if (row < 0) {
        /* 选中的台/录音不在当前分类里：退到该分类第一行，没有就落到录音行 */
        row = (g_radioViewCount > 0) ? 0 : g_radioRecRow;
        sel = (row >= 0) ? RadioIdxOfRow(row) : -1;
    }
    g_radioSel = sel;
    if (row >= 0) LbSelectOne(g_listPod, row);
    if (sel == g_radioCount && sel >= 0) {
        FillRadioRecordings();
        ShowRecSummary();
    } else if (sel >= 0) {
        FillRadioHistory(sel);
        ShowRadioDetail(sel);
    } else {
        SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
        SetRadioColumns();
        SetWindowTextW(g_editDesc, tr(only ? TR_RTAB_EMPTY_HINT : TR_RADIO_EMPTY));
    }
}

static void FillPodcastsFromMemory(void)
{
    int i, n = 0;
    if (g_activeTab != 0) return;   /* 电台页的清单一律由 FillRadioList 管 */
    SendMessageW(g_listPod, LB_RESETCONTENT, 0, 0);
    g_podCacheRow = -1;
    g_podHintRow = -1;
    g_cacheRowHere = 0;
    if (g_activeTab == 0) {
        unsigned int only = (g_curTab > 0 && g_curTab <= g_tabCount)
                            ? g_tabs[g_curTab - 1].hash : 0;
        for (i = 0; i < g_podCount; i++) {
            const wchar_t *name;
            if (only && PodTabOfIdx(i) != only) continue;
            name = g_pods[i].title;
            SendMessageW(g_listPod, LB_ADDSTRING, 0, (LPARAM)(name ? name : L"?"));
            if (n < MAX_PODCASTS) g_podView[n] = i;
            n++;
        }
        g_podViewCount = n;
        /* 分类为空时给一行提示（不是可点的播客行，映射为 -1） */
        if (n == 0 && only) {
            SendMessageW(g_listPod, LB_ADDSTRING, 0, (LPARAM)tr(TR_TAB_EMPTY_HINT));
            g_podHintRow = n;
        }
    } else {
        g_podViewCount = 0;
    }
    RefreshCachedEntry();
}

/* 重建列表并尽量保持原选中（分类过滤下行号会变） */
static void RefillPodsKeepSel(void)
{
    int cur = g_curPod, r;
    FillPodcastsFromMemory();
    if (cur >= 0 && cur <= g_podCount) {
        r = (cur == g_podCount) ? g_podCacheRow : RowOfPod(cur);
        if (r >= 0) LbSelectOne(g_listPod, r);
    }
}

/* 电台播放条右侧的格式串：直接复用播客那套 g_fmt* + FormatInfoText，
 * 保证两边显示方式完全一致（MP3|320kbps|44100Hz|立体声）。 */
static void RadioFormatText(wchar_t *out, int n)
{
    g_fmtName = (g_radioAfValid && g_radioAf.codec[0]) ? g_radioAf.codec : L"";
    g_fmtKbps = g_radioAfValid && g_radioAf.br > 0 ? (UINT)g_radioAf.br
              : (g_radioHdrValid ? (UINT)_wtoi(g_radioHdr.br) : 0);
    g_fmtRate = g_radioAfValid && g_radioAf.sr > 0 ? (UINT)g_radioAf.sr
              : (g_radioHdrValid ? (UINT)_wtoi(g_radioHdr.sr) : 0);
    g_fmtCh   = g_radioAfValid ? (UINT)g_radioAf.ch
              : (g_radioHdrValid ? (UINT)_wtoi(g_radioHdr.ch) : 0);
    g_fmtValid = (g_radioHdrValid || g_radioAfValid) ? 1 : 0;
    FormatInfoText(out, n);
}

/* 电台简介：和播客一样按【标题】【描述】【订阅地址】分区，而不是堆成一坨 */
static void ShowRadioDetail(int idx)
{
    static wchar_t buf[8192];
    size_t pos = 0;
    wchar_t tmp[64];
    RadioStation *r;
    if (idx < 0 || idx >= g_radioCount) return;
    r = &g_radios[idx];
    buf[0] = 0;
    ShowDetailField(buf, 8192, &pos, tr(TR_F_TITLE), r->name);
    /* 选中某条曲目时，把完整时间 + 曲目名显示在这里（不再塞到播放状态栏） */
    if (g_radioSelTrackValid && idx == g_radioSel) {
        wchar_t sel[700];
        swprintf(sel, 700, L"%s  %s", g_radioSelTrackTime, g_radioSelTrack);
        ShowDetailField(buf, 8192, &pos, tr(TR_COL_TIME), sel);
    }
    if (idx == g_radioPlayIdx && (g_radioHdrValid || g_radioAfValid)) {
        ShowDetailField(buf, 8192, &pos, tr(TR_RADIO), g_radioHdr.name);
        ShowDetailField(buf, 8192, &pos, tr(TR_F_DESC), g_radioHdr.desc);
        ShowDetailField(buf, 8192, &pos, tr(TR_F_GENRE), g_radioHdr.genre);
        if (g_icyCurTitle[0])
            ShowDetailField(buf, 8192, &pos, tr(TR_F_NOW), g_icyCurTitle);
        /* 码率/采样率/声道：播放器实测优先，响应头兜底 */
        if (g_radioAfValid && g_radioAf.br > 0)
            swprintf(tmp, 64, L"%d kbps", g_radioAf.br);
        else if (g_radioHdr.br[0])
            swprintf(tmp, 64, L"%s kbps", g_radioHdr.br);
        else
            tmp[0] = 0;
        ShowDetailField(buf, 8192, &pos, tr(TR_F_BITRATE), tmp);
        if (g_radioAfValid && g_radioAf.sr > 0)
            swprintf(tmp, 64, L"%d Hz", g_radioAf.sr);
        else if (g_radioHdr.sr[0])
            swprintf(tmp, 64, L"%s Hz", g_radioHdr.sr);
        else
            tmp[0] = 0;
        ShowDetailField(buf, 8192, &pos, tr(TR_F_SR), tmp);
        tmp[0] = 0;
        if (g_radioAfValid && g_radioAf.ch > 0)
            wcsncpy_s(tmp, 64, g_radioAf.ch == 1 ? tr(TR_MONO)
                      : (g_radioAf.ch == 2 ? tr(TR_STEREO) : tr(TR_MULTICH)), _TRUNCATE);
        else if (g_radioHdr.ch[0])
            wcsncpy_s(tmp, 64, g_radioHdr.ch, _TRUNCATE);
        ShowDetailField(buf, 8192, &pos, tr(TR_F_CH), tmp);
        ShowDetailField(buf, 8192, &pos, tr(TR_F_FORMAT),
            (g_radioAfValid && g_radioAf.codec[0]) ? g_radioAf.codec : g_radioHdr.ctype);
        ShowDetailField(buf, 8192, &pos, tr(TR_F_HOME), g_radioHdr.home);
    }
    /* 订阅地址固定放最后 */
    ShowDetailField(buf, 8192, &pos, tr(TR_F_FEEDURL), r->url);
    if (g_activeTab == 1)   /* 别用电台简介覆盖播客简介 */
        SetWindowTextW(g_editDesc, buf);
}

/* 电台格式串变化时统一刷新播放条（ICY 头 / 实测音频格式 / 切语言都走这里） */
static void RadioRefreshFormatUI(void)
{
    wchar_t fmt[128];
    RadioFormatText(fmt, 128);
    if (g_stFormat) SetWindowTextW(g_stFormat, fmt);
}

/* ICY 线程回传的响应头 → 右侧简介 + 上方播放条的码率/格式 */
static int ShowRadioDetailHeaders(const struct IcyHeaders *hd)
{
    if (!hd) return 0;
    g_radioHdr = *hd;
    g_radioHdrValid = 1;
    /* 添加时没填台名：用电台自己报的 icy-name 替换自动名，列表立即更新 */
    if (g_radioPlayIdx >= 0 && g_radioPlayIdx < g_radioCount &&
        g_radios[g_radioPlayIdx].autoName && hd->name[0]) {
        RadioStation *r = &g_radios[g_radioPlayIdx];
        wcsncpy(r->name, hd->name, 127);
        r->name[127] = 0;
        r->autoName = 0;
        if (g_activeTab == 1) {   /* 播客页列表装的是订阅，别动它的行 */
            SendMessageW(g_listPod, LB_DELETESTRING, (WPARAM)g_radioPlayIdx, 0);
            SendMessageW(g_listPod, LB_INSERTSTRING, (WPARAM)g_radioPlayIdx, (LPARAM)r->name);
            LbSelectOne(g_listPod, g_radioPlayIdx);
            InvalidateRect(g_listPod, NULL, TRUE);
        }
    }
    ShowRadioDetail(g_radioPlayIdx);
    RadioRefreshFormatUI();
    return 1;
}

/* 播放曲目变化：写入该台持久历史（秒\t曲目 到内存 + radio_hist.txt） */
static void RadioAppendCurrentTrack(const wchar_t *artist, const wchar_t *title)
{
    FILETIME ft;
    ULARGE_INTEGER ul;
    long long sec;
    wchar_t secw[24], full[600], line[700];
    RadioStation *r;
    if (g_radioPlayIdx < 0 || g_radioPlayIdx >= g_radioCount) return;
    r = &g_radios[g_radioPlayIdx];
    GetSystemTimeAsFileTime(&ft);
    ul.LowPart = ft.dwLowDateTime; ul.HighPart = ft.dwHighDateTime;
    sec = (long long)((ul.QuadPart - 116444736000000000ULL) / 10000000LL);
    swprintf(secw, 24, L"%lld", sec);
    if (artist && artist[0]) {
        swprintf(full, 600, L"%s - %s", artist, title ? title : L"?");
    } else {
        wcsncpy(full, title ? title : L"?", 599);
        full[599] = 0;
    }
    /* 与上一条完全相同则不重复记录 */
    if (r->histCount > 0) {
        const wchar_t *last = r->hist[r->histCount - 1];
        const wchar_t *tab = wcschr(last, L'\t');
        if (tab && wcscmp(tab + 1, full) == 0) return;
    }
    swprintf(line, 700, L"%s\t%s", secw, full);
    RadioHistAppend(g_radioPlayIdx, line);
    AppendRadioHistFile(g_radioPlayIdx);
    if (g_activeTab == 1) {
        /* 只有“时间升序”新曲目正好接在末尾；名称序/降序都要重排 */
        if (g_radioHistSort == 1 || g_radioHistDir < 0)
            FillRadioHistory(g_radioPlayIdx);
        else RadioHistAddRow(line, g_radios[g_radioPlayIdx].histCount - 1);   /* 不在电台页就别动播客剧集列表 */
    }
    /* ListenBrainz：电台换曲。元数据只有一整串时先拆 "艺术家 - 曲目"，
     * 实在拆不出来再用台名兜底；专辑一律留空——台名不是专辑，乱填会干扰匹配 */
    {
        unsigned int rh = RadioUrlHash(r->url);
        if (artist && artist[0]) {
            LbBeginTrack(1, rh, artist, (title && title[0]) ? title : L"?", L"");
        } else {
            wchar_t la[256], lt[512];
            LbSplitTitle(title ? title : L"", la, 256, lt, 512);
            LbBeginTrack(1, rh, la[0] ? la : r->name, lt[0] ? lt : L"?", L"");
        }
    }
}

/* 多选批量删除电台（Ctrl 选中后按 Delete / 右键删除） */
static int DeleteSelectedRadios(void)
{
    int cnt, i, removed = 0;
    int *idx;
    wchar_t msg[128];
    if (!g_listPod) return 0;
    cnt = (int)SendMessageW(g_listPod, LB_GETSELCOUNT, 0, 0);
    if (cnt <= 0) return 0;
    idx = (int*)malloc(cnt * sizeof(int));
    if (!idx) return 0;
    SendMessageW(g_listPod, LB_GETSELITEMS, cnt, (LPARAM)idx);
    /* 从后往前删，避免下标移位；行号先换成电台下标（虚拟录音行跳过） */
    for (i = cnt - 1; i >= 0; i--) {
        int ridx = RadioIdxOfRow(idx[i]);
        if (ridx >= 0 && ridx < g_radioCount) {
            RemoveRadio(ridx);
            removed++;
        }
    }
    free(idx);
    if (removed <= 0) return 0;
    FillRadioList();
    swprintf(msg, 128, tr(TR_CTX_DEL_RADIO_N_FMT), removed);
    SetStatusTemp(msg);
    return removed;
}

/* ================= 电台录制 =================
 * 整段写原始压缩流（ICY 元数据已由引擎剥离），按编码给 .aac/.mp3/.ogg 后缀，
 * 不转码、不写 WAV。文件落在 cache\radio_rec\，台名+时间戳命名。 */
static CRITICAL_SECTION g_recCs;
static int     g_recCsInit = 0;
static HANDLE  g_recFile = NULL;
static int     g_recActive = 0;
static wchar_t g_recPath[MAX_PATH] = L"";
static wchar_t g_recExt[8] = L"";             /* 当前录制文件扩展名 */
static unsigned char g_recPeek[4];            /* 首包前 4 字节，按真实内容校正后缀 */
static int     g_recPeekLen = 0;
static int     g_recExtFixed = 0;             /* 是否已按真实字节校正过后缀 */

/* 按真实首包内容猜后缀；判定顺序与引擎 DetectCodec 一致，保证和实际解码相符 */
static const wchar_t *RecGuessExt(const unsigned char *d, int n)
{
    if (n >= 2 && d[0] == 0xFF) {
        if ((d[1] & 0xF6) == 0xF0) return L"aac";
        if ((d[1] & 0xE0) == 0xE0) return L"mp3";
    }
    if (n >= 4) {
        if (!memcmp(d, "OggS", 4)) return L"ogg";
        if (!memcmp(d, "fLaC", 4)) return L"flac";
        if (!memcmp(d, "RIFF", 4)) return L"wav";
    }
    return NULL;
}

/* 把录制文件改后缀：关闭→改名→以追加方式重开（保留已写内容）。
 * 调用方必须已持有 g_recCs。改名失败（如被占用）则保留原名，不丢数据。 */
static void RecFixExtension(const wchar_t *newExt)
{
    wchar_t newPath[MAX_PATH];
    wchar_t *dot;
    HANDLE h;
    if (!newExt || !newExt[0] || !g_recPath[0]) return;
    if (wcscmp(g_recExt, newExt) == 0) return;
    wcsncpy(newPath, g_recPath, MAX_PATH - 1);
    newPath[MAX_PATH - 1] = 0;
    dot = wcsrchr(newPath, L'.');
    if (!dot) return;
    wcscpy(dot + 1, newExt);
    if (g_recFile) { CloseHandle(g_recFile); g_recFile = NULL; }
    if (MoveFileW(g_recPath, newPath)) {
        wcsncpy(g_recPath, newPath, MAX_PATH - 1);
        g_recPath[MAX_PATH - 1] = 0;
        wcscpy(g_recExt, newExt);
    }
    h = CreateFileW(g_recPath, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) g_recFile = NULL;
    else { g_recFile = h; SetFilePointer(h, 0, NULL, FILE_END); }
}

static void RadioRecSink(void *user, const void *data, int bytes)
{
    DWORD w;
    (void)user;
    if (!g_recCsInit) return;
    EnterCriticalSection(&g_recCs);
    if (g_recActive) {
        /* 开播瞬间格式可能尚未探知：先按真实首包内容校正后缀，
         * 避免 MP3 被存成 .aac 之类。只校正一次。 */
        if (!g_recExtFixed && data && bytes > 0) {
            int take = 4 - g_recPeekLen;
            if (take > bytes) take = bytes;
            if (take > 0) {
                memcpy(g_recPeek + g_recPeekLen, data, (size_t)take);
                g_recPeekLen += take;
            }
            if (g_recPeekLen >= 2) {
                const wchar_t *ge = RecGuessExt(g_recPeek, g_recPeekLen);
                if (ge) RecFixExtension(ge);
                g_recExtFixed = 1;
            }
        }
        if (g_recFile) WriteFile(g_recFile, data, (DWORD)bytes, &w, NULL);
    }
    LeaveCriticalSection(&g_recCs);
}

static int RadioRecStart(int idx)
{
    wchar_t dir[MAX_PATH], name[104], path[MAX_PATH];
    wchar_t codec[16] = L"";
    const wchar_t *ext = L"aac";
    SYSTEMTIME st;
    int i, rate = 0, ch = 0, kbps = 0;

    if (g_recActive || idx < 0 || idx >= g_radioCount) return 0;
    if (idx != g_radioPlayIdx || g_playState == 0) return 0;
    if (!g_pbHasPlayer || !g_pbPlayer) return 0;
    if (!EnsureCacheDir()) return 0;

    CacheDir(dir, MAX_PATH);   /* 末尾带反斜杠 */
    swprintf(path, MAX_PATH, L"%sradio_rec", dir);
    CreateDirectoryW(path, NULL);

    PbGetFormat((PbPlayer *)g_pbPlayer, &rate, &ch, &kbps, codec, 16);
    if (!codec[0] && g_radioAfValid) wcscpy(codec, g_radioAf.codec);
    if (wcsstr(codec, L"MP3")) ext = L"mp3";
    else if (wcsstr(codec, L"OGG")) ext = L"ogg";
    else if (wcsstr(codec, L"FLAC")) ext = L"flac";
    else if (wcsstr(codec, L"WAV")) ext = L"wav";
    /* 其余（AAC/HE-AAC/未知）默认 aac；首包到来后还会按真实字节校正一次 */

    wcsncpy(name, g_radios[idx].name, 100);
    name[100] = 0;
    for (i = 0; name[i]; i++)
        if (wcschr(L"\\/:*?\"<>|", name[i])) name[i] = L'_';
    if (!name[0]) wcscpy(name, L"radio");

    GetLocalTime(&st);
    swprintf(path, MAX_PATH, L"%sradio_rec\\%s_%04d%02d%02d_%02d%02d%02d.%s",
             dir, name, st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond, ext);

    if (!g_recCsInit) { InitializeCriticalSection(&g_recCs); g_recCsInit = 1; }
    EnterCriticalSection(&g_recCs);
    g_recFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_recFile == INVALID_HANDLE_VALUE) {
        g_recFile = NULL;
        LeaveCriticalSection(&g_recCs);
        return 0;
    }
    wcsncpy(g_recPath, path, MAX_PATH - 1);
    g_recPath[MAX_PATH - 1] = 0;
    wcscpy(g_recExt, ext);
    g_recPeekLen = 0;
    g_recExtFixed = 0;
    g_recActive = 1;
    LeaveCriticalSection(&g_recCs);

    PbSetRawSink((PbPlayer *)g_pbPlayer, RadioRecSink, NULL);
    {
        wchar_t msg[320];
        swprintf(msg, 320, tr(TR_RADIO_REC_ON_FMT), g_radios[idx].name);
        SetStatusTemp(msg);
    }
    UpdateWindowTitle();
    if (g_listPod) InvalidateRect(g_listPod, NULL, TRUE);
    return 1;
}

static int RadioRecStop(void)
{
    int was;
    wchar_t codec[16] = L"";
    int rate = 0, ch = 0, kbps = 0;
    if (!g_recCsInit) return 0;
    if (g_pbPlayer) PbSetRawSink((PbPlayer *)g_pbPlayer, NULL, NULL);
    EnterCriticalSection(&g_recCs);
    was = g_recActive;
    g_recActive = 0;
    /* 兜底：录制太短没拿到足够首包字节时，按最终已知编码再校正一次后缀 */
    if (!g_recExtFixed && g_pbPlayer) {
        PbGetFormat((PbPlayer *)g_pbPlayer, &rate, &ch, &kbps, codec, 16);
        if (!codec[0] && g_radioAfValid) wcscpy(codec, g_radioAf.codec);
        if (wcsstr(codec, L"MP3")) RecFixExtension(L"mp3");
        else if (wcsstr(codec, L"OGG")) RecFixExtension(L"ogg");
        else if (wcsstr(codec, L"FLAC")) RecFixExtension(L"flac");
        else if (wcsstr(codec, L"WAV")) RecFixExtension(L"wav");
    }
    if (g_recFile) { CloseHandle(g_recFile); g_recFile = NULL; }
    LeaveCriticalSection(&g_recCs);
    if (was) {
        UpdateWindowTitle();
        if (g_listPod) InvalidateRect(g_listPod, NULL, TRUE);
    }
    return was;
}

/* ===== 已录制的电台：扫描 cache\radio_rec\ 下的录音，供电台列表虚拟项使用 ===== */

static void ScanRadioRecs(void)
{
    wchar_t dir[MAX_PATH], pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int n = 0, i;

    g_recCount = 0;
    CacheDir(dir, MAX_PATH);
    swprintf(pat, MAX_PATH, L"%sradio_rec\\*", dir);
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const wchar_t *dot;
        size_t cp;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        dot = wcsrchr(fd.cFileName, L'.');
        if (!dot) continue;
        if (_wcsicmp(dot, L".mp3") && _wcsicmp(dot, L".aac") &&
            _wcsicmp(dot, L".ogg") && _wcsicmp(dot, L".flac") &&
            _wcsicmp(dot, L".wav") && _wcsicmp(dot, L".m4a"))
            continue;
        if (n >= MAX_RECS) break;
        swprintf(g_recs[n].path, MAX_PATH, L"%sradio_rec\\%s", dir, fd.cFileName);
        cp = (size_t)(dot - fd.cFileName);
        if (cp > 190) cp = 190;
        memcpy(g_recs[n].name, fd.cFileName, cp * sizeof(wchar_t));
        g_recs[n].name[cp] = 0;
        g_recs[n].ft = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) |
                       fd.ftLastWriteTime.dwLowDateTime;
        {
            SYSTEMTIME st;
            FileTimeToSystemTime(&fd.ftLastWriteTime, &st);
            swprintf(g_recs[n].when, 32, L"%02d-%02d %02d:%02d",
                     st.wMonth, st.wDay, st.wHour, st.wMinute);
        }
        n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    /* 新的在前（插入排序，录音数量有限） */
    for (i = 1; i < n; i++) {
        RecItem key = g_recs[i];
        int j = i - 1;
        while (j >= 0 && g_recs[j].ft < key.ft) { g_recs[j + 1] = g_recs[j]; j--; }
        g_recs[j + 1] = key;
    }
    g_recCount = n;
}

static void FillRadioRecordings(void)
{
    int i;
    SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
    SetRadioColumns();
    g_radioSelTrackValid = 0;
    for (i = 0; i < g_recCount; i++) {
        LVITEMW li;
        int row;
        ZeroMemory(&li, sizeof(li));
        li.mask = LVIF_TEXT | LVIF_PARAM;
        li.iItem = INT_MAX;
        li.iSubItem = 0;
        li.pszText = g_recs[i].name;
        li.lParam = (LPARAM)(INT_PTR)i;
        row = (int)SendMessageW(g_listEp, LVM_INSERTITEMW, 0, (LPARAM)&li);
        if (row >= 0) {
            ZeroMemory(&li, sizeof(li));
            li.mask = LVIF_TEXT;
            li.iItem = row;
            li.iSubItem = 1;
            li.pszText = g_recs[i].when;
            SendMessageW(g_listEp, LVM_SETITEMW, 0, (LPARAM)&li);
        }
    }
    if (g_activeTab == 1)
        SetWindowTextW(g_editDesc, g_recCount ? tr(TR_REC_LIST_HINT)
                                              : tr(TR_REC_LIST_EMPTY));
}

static void ShowRecSummary(void)
{
    wchar_t t[128], buf[512];
    if (g_activeTab != 1) return;
    if (g_recCount > 0) {
        swprintf(t, 128, tr(TR_REC_LIST_FMT), g_recCount);
        swprintf(buf, 512, L"%s\r\n\r\n%s", t, tr(TR_REC_LIST_HINT));
    } else {
        wcscpy_s(buf, 512, tr(TR_REC_LIST_EMPTY));
    }
    SetWindowTextW(g_editDesc, buf);
}

/* 播放一段录音：按本地文件走播客那套时间线（g_radioPlayIdx 保持 -1） */
static void PlayRecording(int i)
{
    wchar_t info[128] = L"", st[512];
    long long pd = 0;

    if (i < 0 || i >= g_recCount) return;
    if (g_downloading) AbortDownloadConnection();
    PlayerStop();
    FreeSubCues();
    SubRefreshUI();
    g_resumeSeek100ns = 0;
    g_resumePaused = 0;
    g_radioPlayIdx = -1;
    g_playPod = -1;
    g_playEp = -1;
    free(g_playUrl);
    g_playUrl = NULL;
    g_bufMs = 0;
    g_radioHdrValid = 0;
    g_radioAfValid = 0;
    g_fmtValid = 0;
    g_icyCurTitle[0] = 0;
    g_radioActiveCfg = 0;
    g_recSel = i;
    g_radioSel = g_radioCount;   /* 保持在虚拟项上 */
    ProbeAudio(g_recs[i].path, info, 128, &pd);
    g_dur100ns = pd;
    if (g_stFormat) SetWindowTextW(g_stFormat, info);
    swprintf(st, 512, tr(TR_PLAYING_OFFLINE_FMT), g_recs[i].name);
    SetStatus(st);
    PlayerPlayFile(g_recs[i].path, g_recs[i].name);
    if (g_listPod) InvalidateRect(g_listPod, NULL, TRUE);
}

static void PlayRadioStation(int idx)
{
    wchar_t msg[256];
    if (idx < 0 || idx >= g_radioCount) return;
    if (g_downloading) AbortDownloadConnection();
    PlayerStop();               /* 清状态 */
    FreeSubCues();
    g_radioPlayIdx = idx;
    g_bufMs = 0;
    if (g_sldSeek) InvalidateRect(g_sldSeek, NULL, FALSE);
    g_radioSel = idx;
    g_radioHdrValid = 0;
    g_radioAfValid = 0;
    g_fmtValid = 0;   /* 清掉上一集播客的格式串，等电台信息到了再拼 */
    g_icyCurTitle[0] = 0;
    ZeroMemory(&g_radioHdr, sizeof(g_radioHdr));
    ZeroMemory(&g_radioAf, sizeof(g_radioAf));
    wcsncpy(g_radioCurUrl, g_radios[idx].url, 511);
    g_radioCurUrl[511] = 0;
    g_radioActiveCfg = 1;
    FillRadioHistory(idx);
    ShowRadioDetail(idx);
    SubRefreshUI();             /* 章节 tab 的“本集没有章节”换成电台实时曲目 */
    g_playState = 1;            /* 让播放/暂停按钮立即显示暂停 */
    UpdateThumbbarPlayPause();
    g_fmtValid = 0;
    if (g_stFormat) SetWindowTextW(g_stFormat, L"");
    PlayerPlayFile(g_radios[idx].url, g_radios[idx].name);
    swprintf(msg, 256, tr(TR_PLAYING_LIVE_FMT), g_radios[idx].name);
    SetStatus(msg);
    {
        int row = RowOfRadio(idx);
        if (row >= 0) LbSelectOne(g_listPod, row);
    }
    InvalidateRect(g_listPod, NULL, TRUE);
    if (g_btnPlay) InvalidateRect(g_btnPlay, NULL, TRUE);
    SendMessageW(g_sldSeek, TBM_SETPOS, TRUE, 0);
    ShowTimeLabel(0, 0);
}


/* 添加电台后立即在后台取 icy-name（不用等双击播放）。
 * 只发请求拿响应头、不读音频，失败就静默放弃（列表保留按主机名起的名字）。 */
static DWORD WINAPI RadioNameThread(LPVOID param)
{
    struct RadioNamed *rn = (struct RadioNamed*)param;
    HINTERNET hSes = NULL, hCon = NULL, hReq = NULL;
    URL_COMPONENTS uc;
    wchar_t host[256], path[1024];
    if (!rn) return 0;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = uc.dwHostNameLength = uc.dwUrlPathLength = (DWORD)-1;
    if (!WinHttpCrackUrl(rn->url, 0, 0, &uc)) goto done;
    if (uc.dwHostNameLength >= 256 || uc.dwUrlPathLength >= 1024) goto done;
    wcsncpy(host, uc.lpszHostName, uc.dwHostNameLength); host[uc.dwHostNameLength] = 0;
    wcsncpy(path, uc.lpszUrlPath, uc.dwUrlPathLength);   path[uc.dwUrlPathLength] = 0;

    hSes = WinHttpOpen(L"LiteTune/2.0.1 +Icy-MetaData",
                       WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                       WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSes) goto done;
    hCon = WinHttpConnect(hSes, host, (INTERNET_PORT)uc.nPort, 0);
    if (!hCon) goto done;
    hReq = WinHttpOpenRequest(hCon, L"GET", path, NULL, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!hReq) goto done;
    HttpAllowRedirects(hReq);
    {
        DWORD t = 8000, z = 0;
        WinHttpSetOption(hReq, WINHTTP_OPTION_CONNECT_TIMEOUT, &t, sizeof(t));
        WinHttpSetOption(hReq, WINHTTP_OPTION_RECEIVE_TIMEOUT, &t, sizeof(t));
        WinHttpSetOption(hReq, WINHTTP_OPTION_DECOMPRESSION, &z, sizeof(z));
    }
    if (!WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) goto done;
    if (!WinHttpReceiveResponse(hReq, NULL)) goto done;
    {
        wchar_t hname[] = L"icy-name\0";
        wchar_t val[128];
        DWORD sz = sizeof(val);
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CUSTOM, hname, val, &sz, NULL) && val[0]) {
            wcsncpy(rn->name, val, 127);
            rn->name[127] = 0;
            if (g_hwnd && PostMessageW(g_hwnd, WM_APP_RADIO_NAMED, 0, (LPARAM)rn))
                rn = NULL;             /* 所有权交给 UI 线程 */
        }
    }
done:
    if (hReq) WinHttpCloseHandle(hReq);
    if (hCon) WinHttpCloseHandle(hCon);
    if (hSes) WinHttpCloseHandle(hSes);
    free(rn);
    return 0;
}

static void RadioAutoNameStart(const wchar_t *url)
{
    struct RadioNamed *rn;
    HANDLE th;
    if (!url || !url[0]) return;
    rn = (struct RadioNamed*)calloc(1, sizeof(*rn));
    if (!rn) return;
    wcsncpy(rn->url, url, 511);
    rn->url[511] = 0;
    th = CreateThread(NULL, 0, RadioNameThread, rn, 0, NULL);
    if (!th) { free(rn); return; }
    CloseHandle(th);
}

static void SelectPodcast(int idx);   /* 前置声明：SwitchTab 切换回播客 tab 时选中首条 */
static void ChipTipHide(void);        /* 前置声明：切页时收起 chip 悬停提示 */

static void SwitchTab(int tab)
{
    if (tab == g_activeTab) return;
    g_activeTab = tab;
    /* 两页各有自己的 chip 条：切页后悬停/滚动状态从头开始 */
    g_chipScroll = 0;
    g_chipHover = -1;
    g_chipDownIdx = -1;
    g_chipDragActive = 0;
    ChipTipHide();
    if (tab == 0) {
        g_cacheRowHere = 0;
        g_viewCached = 0;
        FillPodcastsFromMemory();
        SetEpisodeColumns(0);
        if (g_podViewCount > 0) {
            LbSelectOne(g_listPod, 0);
            SelectPodcast(g_podView[0]);
        } else {
            g_curPod = -1;
            g_curEp = -1;
            SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
            SetWindowTextW(g_editDesc, tr(TR_NO_FEEDS_DESC));
        }
    } else {
        g_cacheRowHere = 0;
        g_viewCached = 0;
        g_curPod = -1;
        g_curEp = -1;
        /* 电台页本身没有字幕，但后台若仍在播某一集播客，右侧继续显示那一集的
         * 字幕/章节（LoadSubForCurTab 跟播放剧集走；数据已加载时不会重复请求）。
         * 只有确实没在播播客时才清空，避免把正在看的字幕误清成“本集没字幕”。 */
        if (g_playPod >= 0 && g_playEp >= 0) {
            LoadSubForCurTab();
            SubRefreshUI();
        } else {
            FreeSubCues();
            SubRefreshUI();
        }
        FillRadioList();
    }
    /* ListBox 行高随 tab 变化：WM_MEASUREITEM 只在创建时触发一次，
     * 切 tab 时靠 LB_SETITEMHEIGHT 覆盖；这是改内部数据，不动 LayoutControls */
    SendMessageW(g_listPod, LB_SETITEMHEIGHT, 0,
                 (LPARAM)(g_activeTab == 1 ? 26 : 54));
    /* 电台页没有剧集表头带，播客页要留出 chip 条：切页后重排一次 */
    if (g_hwnd && IsWindow(g_hwnd)) {
        LayoutControls(g_hwnd);
        InvalidateRect(g_hwnd, NULL, TRUE);
    }
    InvalidateRect(g_listPod, NULL, TRUE);
    InvalidateRect(g_btnTabPod, NULL, TRUE);
    InvalidateRect(g_btnTabRadio, NULL, TRUE);
}

static void SelectPodcast(int idx)
{
    if (idx == g_podCount) { SelectCachedView(); return; }
    if (idx < 0 || idx >= g_podCount) return;
    if (g_viewCached) {
        /* 从缓存视图切回普通播客：恢复列头并释放扫描数据 */
        g_viewCached = 0;
        FreeCachePodcast();
        SetEpisodeColumns(0);
        g_curPod = -1;          /* 防止旧缓存下标越界 */
        g_curEp = -1;
    }
    g_curPod = idx;
    if (g_pods[idx].loadFailed) {
        /* 加载失败占位条目：清空剧集列表，详情区只显示订阅地址，避免访问空字段 */
        wchar_t *feedW;
        SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
        SetWindowTextW(g_editDesc, L"");
        feedW = U8ToW(g_pods[idx].feedUrl);
        if (feedW) {
            wchar_t buf[1024];
            size_t pos = 0;
            ShowDetailField(buf, sizeof(buf)/sizeof(buf[0]), &pos, tr(TR_F_FEEDURL), feedW);
            SetWindowTextW(g_editDesc, buf);
            free(feedW);
        }
        SyncScrollBar(g_vsEp);
        SyncScrollBar(g_hsEp);
        SyncDescScrollBar();
        return;
    }
    SortPodcast(&g_pods[idx]);
    RebindPlayingEp(&g_pods[idx]);
    FillEpisodeList();
    ShowPodcastDetail(idx);
    SyncScrollBar(g_vsEp);
    SyncScrollBar(g_hsEp);
    SyncDescScrollBar();
}

static void SelectEpisode(int idx)
{
    Podcast *p = ActivePodcast();
    if (!p || idx < 0 || idx >= p->epCount) return;
    g_curEp = idx;
    ShowEpisodeDetail(g_curPod, idx);
    SyncDescScrollBar();
}

/* 点击列头：同列切换方向，换列用默认方向（日期/时长降序，标题升序） */
static void ChangeSort(int col)
{
    int oldOrig = -1, i, sel;
    Podcast *p;
    int sortCol;

    if (g_viewCached) {
        /* 缓存视图列：0=播客 1=标题 2=时长 */
        if (col == 0) sortCol = SORT_PODCAST;
        else if (col == 1) sortCol = SORT_TITLE;
        else if (col == 2) sortCol = SORT_DUR;
        else return;
        col = sortCol;
    }
    if (g_sortCol == col) g_sortDir = -g_sortDir;
    else {
        g_sortCol = col;
        g_sortDir = (col == SORT_TITLE || col == SORT_PODCAST) ? 1 : -1;
    }
    /* 排序只更新内存，退出时统一保存 */

    if (g_curPod < 0) return;
    p = ActivePodcast();
    if (!p) return;
    sel = (int)SendMessageW(g_listEp, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_SELECTED);
    sel = EpIdxOfRow(sel);
    if (sel >= 0 && sel < p->epCount) oldOrig = p->eps[sel].origIdx;

    SortPodcast(p);
    RebindPlayingEp(p);
    FillEpisodeList();
    RefreshHeaderSort();   /* 列未重建，单独刷新亮色排序箭头 */

    for (i = 0; i < p->epCount; i++) {
        int row;
        if (p->eps[i].origIdx == oldOrig) {
            row = RowOfEpIdx(i);
            if (row < 0) break;   /* 被过滤掉：不再恢复选中 */
            g_curEp = i;          /* 选中项跟着剧集走，而不是旧下标 */
            SendMessageW(g_listEp, LVM_ENSUREVISIBLE, row, FALSE);
            SendMessageW(g_listEp, LVM_SETITEMSTATE, row,
                (LPARAM)&(LVITEMW){ .state = LVIS_SELECTED|LVIS_FOCUSED,
                                    .stateMask = LVIS_SELECTED|LVIS_FOCUSED });
            break;
        }
    }
}

/* 剧集列表里把第 ep 行设为唯一选中并滚到可见处 */
static void HighlightEpisodeRow(int ep)
{
    LVITEMW lvi;
    int row = RowOfEpIdx(ep);
    if (row < 0) return;   /* 该集被过滤隐藏，无需高亮 */
    ZeroMemory(&lvi, sizeof(lvi));
    lvi.stateMask = LVIS_SELECTED | LVIS_FOCUSED;
    lvi.state = 0;
    SendMessageW(g_listEp, LVM_SETITEMSTATE, (WPARAM)-1, (LPARAM)&lvi);
    lvi.state = LVIS_SELECTED | LVIS_FOCUSED;
    SendMessageW(g_listEp, LVM_SETITEMSTATE, (WPARAM)row, (LPARAM)&lvi);
    SendMessageW(g_listEp, LVM_ENSUREVISIBLE, (WPARAM)row, FALSE);
    InvalidateRect(g_listEp, NULL, TRUE);
}

/* 离线缓存视图：直接播放本地文件，不联网、不起下载线程 */
static void PlayLocalEpisode(int ep)
{
    Episode *e;
    wchar_t info[128], st[512];
    long long pd = 0;
    if (ep < 0 || ep >= g_cachePod.epCount) return;
    e = &g_cachePod.eps[ep];

    if (g_downloading) AbortDownloadConnection();
    PlayerStop();

    g_playPod = g_podCount;
    g_playEp  = ep;
    free(g_playUrl);
    g_playUrl = _wcsdup(e->url);

    /* 只有正在浏览“已缓存”时才同步列表选中/当前下标，避免后台自动连播抢走视图 */
    if (g_viewCached) {
        g_curPod = g_podCount;
        g_curEp = ep;
        HighlightEpisodeRow(ep);
    }

    ShowEpisodeDetail(g_podCount, ep);
    ProbeAudio(e->url, info, 128, &pd);
    g_dur100ns = pd;
    SetWindowTextW(g_stFormat, info);
    swprintf(st, 512, tr(TR_PLAYING_OFFLINE_FMT), e->title ? e->title : L"");
    SetStatus(st);
    PlayerPlayFile(e->url, e->title);
}

/* 直接读 MP3 首帧的 Xing/Info（帧数）算时长；没有 Xing 头时按首帧码率与
 * 总字节数估算（CBR 足够准），totalBytes<=0（未知长度）则返回 0。
 * 边下边播靠它给进度条设量程，所以不能全文件扫描。 */
static int Mp3DurationFromBuf(const unsigned char *b, int got, long long totalBytes)
{
    int off = 0, ver, layer, chMode, srate = 0, side, frames = 0, brIdx = 0;
    static const int sr1[] = { 44100, 48000, 32000 };
    static const int sr2[] = { 22050, 24000, 16000 };
    static const int sr25[] = { 11025, 12000, 8000 };
    static const int br1[] = { 0,32,40,48,56,64,80,96,112,128,160,192,224,256,320 };
    static const int br2[] = { 0,8,16,24,32,40,48,56,64,80,96,112,128,144,160 };

    if (got < 64) return 0;

    if (b[0] == 'I' && b[1] == 'D' && b[2] == '3' && got > 10) {
        int sz = ((b[6] & 0x7F) << 21) | ((b[7] & 0x7F) << 14) |
                 ((b[8] & 0x7F) << 7) | (b[9] & 0x7F);
        off = 10 + sz;
    }
    while (off + 4 < got && !(b[off] == 0xFF && (b[off + 1] & 0xE0) == 0xE0)) off++;
    if (off + 4 >= got) return 0;

    ver = (b[off + 1] >> 3) & 3;      /* 3=MPEG1 2=MPEG2 0=MPEG2.5 */
    layer = (b[off + 1] >> 1) & 3;    /* 1=Layer3 */
    chMode = (b[off + 3] >> 6) & 3;   /* 3=单声道 */
    if (layer != 1) return 0;
    {
        int si = (b[off + 2] >> 2) & 3;
        srate = (ver == 3) ? sr1[si] : (ver == 2 ? sr2[si] : sr25[si]);
    }
    if (!srate) return 0;
    brIdx = (b[off + 2] >> 4) & 0xF;
    side = (ver == 3) ? (chMode == 3 ? 17 : 32) : (chMode == 3 ? 9 : 17);
    {
        int p = off + 4 + side;
        if (p + 12 <= (int)got &&
            (!memcmp(b + p, "Xing", 4) || !memcmp(b + p, "Info", 4))) {
            unsigned int flags = ((unsigned)b[p + 4] << 24) | ((unsigned)b[p + 5] << 16) |
                                 ((unsigned)b[p + 6] << 8) | b[p + 7];
            if (flags & 1) {
                frames = (b[p + 8] << 24) | (b[p + 9] << 16) | (b[p + 10] << 8) | b[p + 11];
            }
        }
    }
    if (frames > 0)
        return (int)((long long)frames * ((ver == 3) ? 1152 : 576) * 1000 / srate);
    /* 无 Xing：按首帧码率估算整段时长（VBR 会偏，但至少量程可用） */
    if (totalBytes > (long long)off && brIdx > 0) {
        int kbps = (ver == 3) ? br1[brIdx] : br2[brIdx];
        if (kbps > 0)
            return (int)((totalBytes - (long long)off) * 8 / kbps);
    }
    return 0;
}

static void StartEpisodeDownload(int pod, int ep);   /* 定义在 PrimeTick 之后 */

static int ScProbeDuration(StreamCache *sc);   /* 定义在 PrimeTick 之后 */

/* 尝试边下边播：起内存缓冲下载后立即返回，不阻塞 UI。
 * 返回 1=已受理（能否开播由 PrimeTick 决定），0=起不来（调用方直接整段下载） */
static int StartProgressivePlay(int pod, int ep)
{
    StreamCache *sc;
    Episode *e;

    if (pod < 0 || pod >= g_podCount || ep < 0 || ep >= g_pods[pod].epCount) return 0;
    e = &g_pods[pod].eps[ep];
    sc = ScStart(e->url);
    if (!sc) return 0;
    PrimeCancel();
    g_primeSc = sc;
    g_primePod = pod;
    g_primeEp = ep;
    g_primeAt = GetTickCount();
    /* 总时长先用 RSS 带的 duration 顶上：不用等探测，进度条/续播立刻可用 */
    if (e->durationSec > 0 && e->durationSec < 86400) {
        g_dur100ns = (long long)e->durationSec * 10000000LL;
        g_durSec = e->durationSec;
        g_posSec = 0;
        if (g_resumeSeek100ns > 0 && g_resumeSeek100ns < g_dur100ns) {
            g_posSec = (int)(g_resumeSeek100ns / 10000000);
            SendMessageW(g_sldSeek, TBM_SETPOS, TRUE,
                         (LPARAM)(g_resumeSeek100ns * 1000 / g_dur100ns));
        } else {
            SendMessageW(g_sldSeek, TBM_SETPOS, TRUE, 0);
        }
        ShowTimeLabel(g_posSec, g_durSec);
    } else {
        /* RSS 没给时长：清掉上一集的量程，等探测/定时器补上 */
        g_dur100ns = 0;
        g_durSec = 0;
        g_posSec = 0;
        ShowTimeLabel(0, 0);
    }
    SetStatus(tr(TR_PREPARING));
    SetTimer(g_hwnd, PRIME_TIMER, 60, NULL);
    return 1;
}

/* 首块数据就绪→用内存缓冲开播；失败/超时→改整段下载 */
static void PrimeTick(void)
{
    StreamCache *sc = g_primeSc;
    int st, pod, ep;

    if (!sc) { KillTimer(g_hwnd, PRIME_TIMER); return; }
    st = ScPrimeState(sc);
    if (st == 0 && GetTickCount() - g_primeAt < PRIME_TIMEOUT_MS) return;
    KillTimer(g_hwnd, PRIME_TIMER);
    g_primeSc = NULL;
    pod = g_primePod;
    ep = g_primeEp;
    if (st > 0 && pod >= 0 && pod < g_podCount && ep >= 0 && ep < g_pods[pod].epCount &&
        pod == g_playPod && ep == g_playEp &&
        wcscmp(g_pods[pod].eps[ep].url, sc->url) == 0) {   /* 防期间刷新订阅换了列表 */
        Episode *e = &g_pods[pod].eps[ep];
        wchar_t st2[512];
        int durms = ScProbeDuration(sc);
        /* 探不到就沿用 StartProgressivePlay 按 RSS duration 设的估计值 */
        if (durms <= 0 && e->durationSec > 0 && e->durationSec < 86400)
            durms = e->durationSec * 1000;
        /* 换集：先把上一段边下边播收掉，避免旧下载线程和旧会话一直挂着 */
        if (g_sc) { ScAbort(g_sc); ScFreeLater(g_sc); }
        if (g_pendingSc) { ScAbort(g_pendingSc); ScFreeLater(g_pendingSc); }
        g_sc = sc;
        g_pendingSc = sc;
        if (durms > 0) {
            g_dur100ns = (long long)durms * 10000LL;
            g_durSec = durms / 1000;
        }
        /* 播放地址仍用剧集 URL（PlayerPlayFile 看到 pendingSc 就知道读内存），
         * g_playUrl 保持 URL 才能让“正在播放/续播/字幕跟随”按剧集对上 */
        PlayerPlayFile(e->url, e->title);
        if (!g_pbHasPlayer) {
            if (g_sc == sc) g_sc = NULL;   /* PlayerPlayFile 已回收 pendingSc */
            return;
        }
        if (durms > 0 && g_pbPlayer) PbSetDurMs((PbPlayer*)g_pbPlayer, durms);
        g_progFailUrl[0] = 0;   /* 这一集播起来了：失败记录清零，下次还能回退一次 */
        swprintf(st2, 512, tr(TR_PLAYING_FMT), e->title ? e->title : L"");
        SetStatus(st2);
        return;
    }
    /* 失败或用户已换集：内存缓冲直接丢弃 */
    ScAbort(sc);
    ScFree(sc);
    if (st < 0 && pod >= 0 && pod == g_playPod && ep == g_playEp)
        StartEpisodeDownload(pod, ep);
}

/* 边下边播探时长：从已下载的段里找 MP3 首帧，先按 Xing/Info 取，再按码率估算。
 * 新段优先——跳过大型 ID3 后，真正的音频在最新段里。探不到返回 0，
 * 由定时器随下载推进反复调用。 */
static int ScProbeDuration(StreamCache *sc)
{
    unsigned char tmp[4096];
    int i, got, durms;
    long long start, total;
    if (!sc) return 0;
    for (i = sc->segCount - 1; i >= 0; i--) {
        EnterCriticalSection(&sc->cs);
        if (i >= sc->segCount) { LeaveCriticalSection(&sc->cs); continue; }
        start = sc->segs[i].start;
        total = sc->total;
        got = (int)(sc->segs[i].len > (long long)sizeof(tmp)
                        ? (long long)sizeof(tmp) : sc->segs[i].len);
        if (got > 0) memcpy(tmp, sc->segs[i].buf, (size_t)got);
        LeaveCriticalSection(&sc->cs);
        if (got < 64) continue;
        durms = Mp3DurationFromBuf(tmp, got, total > start ? total - start : 0);
        if (durms > 0) return durms;
    }
    return 0;
}

/* 整段下载后播放（边下边播起不来时的回退路径，也用于把剧集补存为缓存） */
static void StartEpisodeDownload(int pod, int ep)
{
    DlJob *job;
    Episode *e;
    long myGen;

    if (pod < 0 || pod >= g_podCount || ep < 0 || ep >= g_pods[pod].epCount) return;
    e = &g_pods[pod].eps[ep];
    PrimeCancel();
    job = (DlJob*)calloc(1, sizeof(DlJob));
    if (!job) return;
    job->pod = pod;
    job->url = _wcsdup(e->url);
    job->podTitle = g_pods[pod].title ? _wcsdup(g_pods[pod].title) : NULL;
    job->epTitle = e->title ? _wcsdup(e->title) : NULL;
    if (!job->url) { free(job->podTitle); free(job->epTitle); free(job); return; }
    myGen = InterlockedIncrement(&g_dlGen);
    job->gen = myGen;
    g_curDlJob = job;
    g_downloading = 1;
    {
        HANDLE th = CreateThread(NULL, 0, EpisodeDlThread, job, 0, NULL);
        if (!th) {
            g_curDlJob = NULL;
            g_downloading = 0;
            free(job->url); free(job->podTitle); free(job->epTitle); free(job);
            /* 先纠正 base（前一条 SetStatus(TR_PREPARING) 已写入），
             * 否则 SetStatusTemp 到期会恢复到陈旧的“准备音频” */
            SetStatus(tr(TR_READY));
            SetStatusTemp(tr(TR_DL_THREAD_FAIL));
        } else {
            CloseHandle(th);   /* 线程句柄无需保留：不等待不查询 */
        }
    }
}

static void RequestPlayEpisode(int pod, int ep)
{
    Episode *e;
    if (pod == g_podCount) { PlayLocalEpisode(ep); return; }
    if (pod < 0 || pod >= g_podCount || ep < 0 || ep >= g_pods[pod].epCount) return;
    e = &g_pods[pod].eps[ep];

    /* 改主意了：立即中止旧下载，转入新任务。
     * 电台还在放就先停掉它（新架构下 PlayerStop 只是作废旧会话，不会阻塞）；
     * 播客之间切换则让旧音频继续响到新条目就绪，再由新会话接管。 */
    if (g_downloading) AbortDownloadConnection();
    if (g_radioPlayIdx >= 0) PlayerStop();
    g_playPod = pod;
    g_playEp  = ep;
    free(g_playUrl);
    g_playUrl = _wcsdup(e->url);
    /* 播放的正是当前浏览的播客：同步选中行；后台连播到别的播客时不动视图 */
    if (!g_viewCached && pod == g_curPod) {
        g_curEp = ep;
        HighlightEpisodeRow(ep);   /* 播放目标确定，立即标绿 */
    }
    ShowEpisodeDetail(pod, ep);
    SetStatus(tr(TR_PREPARING));

    /* 已完整缓存：直接本地播放；否则边下边播（内存缓冲，不落盘），
     * 起不来才退回整段下载 */
    {
        wchar_t cp[MAX_PATH];
        CachePathFor(e->url, cp, MAX_PATH);
        if (CacheHaveComplete(cp)) { StartEpisodeDownload(pod, ep); return; }
    }
    if (StartProgressivePlay(pod, ep)) return;
    StartEpisodeDownload(pod, ep);
}

static void PauseResume(void)
{
    if (g_activeTab == 1) {
        int sel = g_radioSel;
        /* 有播放器就切换它（电台或录音）；停止状态下才播放选中的电台 */
        if (g_pbHasPlayer && g_pbPlayer && (g_playState != 0 || g_radioPlayIdx >= 0)) {
            if (g_playState == 2) { PbSetPaused((PbPlayer*)g_pbPlayer, 0); g_playState = 1; }
            else { PbSetPaused((PbPlayer*)g_pbPlayer, 1); g_playState = 2; }
            UpdateThumbbarPlayPause();
            return;
        }
        if (sel >= 0 && sel < g_radioCount) PlayRadioStation(sel);
        return;
    }
    if (!g_pbHasPlayer) {
        if (g_curPod >= 0 && g_curEp >= 0) RequestPlayEpisode(g_curPod, g_curEp);
        return;
    }
    if (g_playState == 2) {
        PbSetPaused((PbPlayer*)g_pbPlayer, 0);
        g_playState = 1;
    } else {
        /* 含缓冲中（状态还停在 0）也按暂停处理，不要重新起播 */
        PbSetPaused((PbPlayer*)g_pbPlayer, 1);
        g_playState = 2;
    }
    UpdateThumbbarPlayPause();
}

/* 上一曲/下一曲：按正在播放的剧集顺序，越界首尾循环；随机模式下取随机项。
 * 没有正在播放的内容时退化为当前浏览的选中行。 */
static void PlayAdjacent(int delta)
{
    if (g_activeTab == 1) {
        int n = g_radioCount, cur, target;
        if (n <= 0) return;
        cur = (g_radioPlayIdx >= 0) ? g_radioPlayIdx : g_radioSel;
        if (cur < 0 || cur >= n) cur = 0;
        target = cur + delta;
        if (target < 0) target = n - 1;
        if (target >= n) target = 0;
        PlayRadioStation(target);
        return;
    }
    {
    int pod = (g_playPod >= 0) ? g_playPod : g_curPod;
    int ep  = (g_playPod >= 0) ? g_playEp  : g_curEp;
    int n, target;
    if (pod < 0) return;
    n = (pod == g_podCount) ? g_cachePod.epCount : g_pods[pod].epCount;
    if (n <= 0) return;
    if (g_playMode == 1 && n > 1) {
        do { target = rand() % n; } while (target == ep);
    } else {
        target = (ep < 0) ? 0 : ep + delta;
        if (target < 0) target = n - 1;
        if (target >= n) target = 0;
    }
    RequestPlayEpisode(pod, target);
    }
}

/* 续播回退：按“上次听到”恢复时往回退几秒，避免一开场重复刚听过的半句话 */
#define RESUME_BACK_SEC 3
static long long ResumeSeek100ns(long long sec)
{
    if (sec <= 0) return 0;
    sec -= RESUME_BACK_SEC;
    return (sec > 0 ? sec : 0) * 10000000LL;
}

/* 与双击等价地播放列表中的一集：命中该播客“上次听到”的集续播，否则从头 */
static void PlayEpisodeFromList(int row)
{
    int ep = EpIdxOfRow(row);
    if (ep >= 0 && g_curPod >= 0 && g_curPod < g_podCount) {
        Podcast *p = &g_pods[g_curPod];
        LastEp *le = p->feedUrl ? LastEpFind(LastEpHash(p->feedUrl)) : NULL;
        g_resumeSeek100ns =
            (le && le->sec > 0 && ep < p->epCount &&
             p->eps[ep].url && le->epUrl &&
             wcscmp(p->eps[ep].url, le->epUrl) == 0)
                ? ResumeSeek100ns(le->sec) : 0;
    } else {
        g_resumeSeek100ns = 0;   /* 缓存聚合视图/无 feed：从头播 */
    }
    if (ep >= 0) RequestPlayEpisode(g_curPod, ep);
}

/* 双击播客：优先续播“上次听到哪”的橙色剧集，无记录则从第 1 集开始。
 * 与剧集列表双击同一约定：先置 g_resumeSeek100ns，再由 PLAY 事件一次性定位。 */
static void PlayPodcastDefault(int pod)
{
    int target = 0, i;
    Podcast *p;
    LastEp *le;
    if (pod < 0 || pod > g_podCount) return;
    if (pod == g_podCount) {            /* 缓存聚合视图：无“上次听到”概念 */
        if (g_cachePod.epCount <= 0) return;
        g_resumeSeek100ns = 0;
        RequestPlayEpisode(pod, 0);
        return;
    }
    p = &g_pods[pod];
    if (p->epCount <= 0) return;        /* 加载失败/无剧集 */
    le = p->feedUrl ? LastEpFind(LastEpHash(p->feedUrl)) : NULL;
    g_resumeSeek100ns = 0;
    if (le && le->sec > 0 && le->epUrl) {
        for (i = 0; i < p->epCount; i++) {
            if (p->eps[i].url && wcscmp(p->eps[i].url, le->epUrl) == 0) {
                target = i;
                g_resumeSeek100ns = ResumeSeek100ns(le->sec);
                break;
            }
        }
        /* 记录里的那集已不在当前列表（订阅源下架等）→ 落回第 1 集 */
    }
    RequestPlayEpisode(pod, target);
}

/* 启动续播：feeds 加载完成后按 g_resumeUrl 定位剧集恢复播放。
 * 退出时是暂停（g_resumePaused）则在 PLAY 事件里定位后立即暂停回暂停态。
 * 匹配依据是剧集 enclosure URL（离线视图里是本地 mp3 路径），排序/增删不影响。
 * 找到后置 g_resumeSeek100ns，由 MFP_EVENT_TYPE_PLAY 一次性应用定位。 */
static void TryResumePlayback(void)
{
    int i, j, pod = -1, ep = -1;
    if (g_resumeKind == 2 || g_radioActiveCfg) return;   /* 最后在播电台：不抢回播客 */
    if (!g_resumeUrl || !g_resumeUrl[0]) return;
    /* 先查“已缓存”聚合视图，再查普通订阅；pod=g_podCount 表示缓存视图 */
    for (j = 0; j < g_cachePod.epCount && pod < 0; j++)
        if (g_cachePod.eps[j].url && wcscmp(g_cachePod.eps[j].url, g_resumeUrl) == 0) {
            pod = g_podCount;
            ep = j;
        }
    for (i = 0; i < g_podCount && pod < 0; i++)
        for (j = 0; j < g_pods[i].epCount; j++)
            if (g_pods[i].eps[j].url && wcscmp(g_pods[i].eps[j].url, g_resumeUrl) == 0) {
                pod = i;
                ep = j;
                break;
            }
    if (pod >= 0) {
        g_resumeSeek100ns = ResumeSeek100ns(g_resumeSec);
        if (g_activeTab != 0) SwitchTab(0);   /* 续播播客：界面切回播客页 */
        /* 不再强制回“全部”：保留上次分类（lasttab），目标不在当前分类时
         * 只是不画选中行，剧集列表与播放照常 */
        FillPodcastsFromMemory();
        if (RowOfPod(pod) >= 0) LbSelectOne(g_listPod, RowOfPod(pod));
        SelectPodcast(pod);
        RequestPlayEpisode(pod, ep);
    }
    free(g_resumeUrl); g_resumeUrl = NULL;
    g_resumeSec = 0;
}

/* 喇叭按钮：静音切换（滑块位置不动） */
static void ToggleMute(void)
{
    g_muted = !g_muted;
    if (g_pbPlayer) PbSetMute((PbPlayer*)g_pbPlayer, g_muted ? 1 : 0);
    InvalidateRect(g_btnMute, NULL, TRUE);
}

/* 设定音量（0..100）：滑块、数字、播放器与静音状态一起同步，
 * 音量滑块拖动、手机遥控、启动恢复共用这一条路径
 * （手动调音量时自动解除静音） */
static void SetVolumeValue(int v)
{
    wchar_t buf[16];
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    g_volume = v;
    if (g_sldVol) SendMessageW(g_sldVol, TBM_SETPOS, TRUE, v);
    swprintf(buf, 16, L"%d", v);
    if (g_stVol) SetWindowTextW(g_stVol, buf);
    if (g_pbPlayer) PbSetVolume((PbPlayer*)g_pbPlayer, v);
    if (g_muted) {
        g_muted = 0;
        if (g_pbPlayer) PbSetMute((PbPlayer*)g_pbPlayer, 0);
        InvalidateRect(g_btnMute, NULL, TRUE);
    }
}

/* 释放单个播客的全部堆内存与图片（字段允许为 NULL） */
static void FreePodcast(Podcast *p)
{
    int j;
    for (j = 0; j < p->epCount; j++) {
        free(p->eps[j].title);
        free(p->eps[j].desc);
        free(p->eps[j].url);
        free(p->eps[j].transcriptUrl);
        free(p->eps[j].chaptersUrl);
        free(p->eps[j].author);
    }
    free(p->eps);
    free(p->title);
    free(p->desc);
    free(p->author);
    free(p->lang);
    free(p->link);
    free(p->copyright);
    free(p->imageUrl);
    free(p->feedUrl);
    free(p->srcUrl);
    if (p->hImage) DeleteObject(p->hImage);
}

static void FreePodcasts(void)
{
    int i;
    for (i = 0; i < g_podCount; i++) FreePodcast(&g_pods[i]);
    g_podCount = 0;
    g_curPod = g_curEp = -1;
}

/* netFirst=0 启动加载（缓存优先、秒开）；=1 手动刷新（强制联网取最新） */
static void ReloadFeeds(int netFirst)
{
    if (g_feedsLoading) return;
    /* 整表重载：清空过滤条件，列表回到完整内容 */
    g_epFilter[0] = 0; g_favOnly = 0;
    if (g_editFilter) SetWindowTextW(g_editFilter, L"");
    if (g_downloading) CancelCurrentDownload();   /* 刷新时中止正在进行的下载 */
    PlayerStop();
    /* 退出可能正处于的离线“已缓存”视图，列头恢复成 标题/日期/时长 */
    if (g_viewCached) {
        g_viewCached = 0;
        SetEpisodeColumns(0);
    }
    FreeCachePodcast();
    g_cacheRowHere = 0;
    g_cacheFileCount = 0;
    FreePodcasts();
    SendMessageW(g_listPod, LB_RESETCONTENT, 0, 0);
    SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
    SetWindowTextW(g_editDesc, L"");
    /* 启动时缓存全部命中会立即显示就绪；缺缓存的那条由加载线程发进度，
     * 状态栏随即变成“正在加载订阅” */
    SetStatus(tr(netFirst ? TR_LOADING_FEEDS : TR_READY));
    /* 刷新只用内存里的订阅链接；feeds.ini 仅启动读一次、退出写一次，
     * 因此运行中的删除/排序不会被刷新覆盖。
     * 给加载线程一份 URL 快照：加载期间增删订阅不会踩内存 */
    g_feedsLoading = 1;
    g_fullReload = 1;
    {
        FeedLoadArg *a = (FeedLoadArg*)calloc(1, sizeof(FeedLoadArg));
        HANDLE th = NULL;
        int i, ok = (a != NULL);
        if (ok) a->netFirst = netFirst;
        if (ok && g_feedUrlCount > 0) {
            a->urls = (char**)calloc(g_feedUrlCount, sizeof(char*));
            a->count = g_feedUrlCount;
            if (!a->urls) ok = 0;
            for (i = 0; ok && i < a->count; i++) {
                a->urls[i] = _strdup(g_feedUrls[i]);
                if (!a->urls[i]) ok = 0;
            }
        }
        if (ok)
            th = CreateThread(NULL, 0, FeedLoaderThread, a, 0, NULL);
        if (!th) {          /* 参数构造或线程创建失败：复位状态，不卡死刷新 */
            FreeFeedLoadArg(a);
            g_feedsLoading = 0;
            SetStatus(tr(TR_READY));
            return;
        }
        CloseHandle(th);    /* 线程句柄无需保留：不等待不查询 */
    }
}

/* ================= 播客订阅管理（增删/排序） ================= */

static char* WToU8(const wchar_t *w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *p;
    if (n <= 0) return NULL;
    p = (char*)malloc(n);
    if (p) WideCharToMultiByte(CP_UTF8, 0, w, -1, p, n, NULL, NULL);
    return p;
}

/* 删除一个播客：同时从 g_pods、列表、g_feedUrls 三处移除 */
static void RemovePodcast(int i)
{
    int ui;
    int oldCount = g_podCount;   /* 哨兵 g_playPod/g_curPod 可能等于它（离线播放/缓存视图） */
    if (i < 0 || i >= g_podCount) return;

    if (g_playPod == i) {
        if (g_downloading) CancelCurrentDownload();
        PlayerStop();
        g_playPod = -1;
    } else {
        if (g_downloading && g_curDlJob && g_curDlJob->pod == i)
            CancelCurrentDownload();
        if (g_playPod > i && g_playPod < oldCount) g_playPod--;
        /* g_playPod == oldCount（离线播放中）：哨兵随 g_podCount 自然前移，不动 */
    }

    /* 失败的订阅没有对应 pod，按 feedUrl 精确匹配 URL */
    if (g_pods[i].feedUrl) {
        for (ui = 0; ui < g_feedUrlCount; ui++) {
            if (strcmp(g_feedUrls[ui], g_pods[i].feedUrl) == 0) {
                free(g_feedUrls[ui]);
                memmove(&g_feedUrls[ui], &g_feedUrls[ui + 1],
                        (g_feedUrlCount - ui - 1) * sizeof(char*));
                g_feedUrlCount--;
                break;
            }
        }
    }

    if (g_pods[i].feedUrl) {
        /* 顺带清掉该订阅的 RSS/封面缓存与验证器（已缓存音频 mp3 保留） */
        static const wchar_t *feedExts[] = { L"xml", L"hdr" };
        DeleteMetaCache(g_pods[i].feedUrl, L"feed_", feedExts, 2);
        if (g_pods[i].imageUrl)
            DeleteMetaCache(g_pods[i].imageUrl, L"cover_", kImgExts, IMG_EXT_N);
        LastEpDrop(LastEpHash(g_pods[i].feedUrl));
        SeenDrop(LastEpHash(g_pods[i].feedUrl));
        FavDrop(LastEpHash(g_pods[i].feedUrl));
        PodRefreshSet(LastEpHash(g_pods[i].feedUrl), -1);
    }
    FreePodcast(&g_pods[i]);
    memmove(&g_pods[i], &g_pods[i + 1], (g_podCount - i - 1) * sizeof(Podcast));
    g_podCount--;
    if (g_curTab > 0) {
        /* 分类视图：行号≠下标，且被删的播客可能根本不在当前分类里，
         * 整表重建比删某一行稳；选中项按重建后的可见行恢复 */
        if (g_curPod == i) {
            g_curPod = -1; g_curEp = -1;
            SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
            SetWindowTextW(g_editDesc, L"");
        } else if (g_curPod > i) g_curPod--;
        if (g_viewCached) g_curPod = g_podCount;
        RefillPodsKeepSel();
        InvalidateRect(g_listPod, NULL, TRUE);
        UpdateTrayBadge();
        return;
    }
    SendMessageW(g_listPod, LB_DELETESTRING, (WPARAM)i, 0);
    if (g_podCacheRow > i) g_podCacheRow--;
    PodViewSyncIdentity();

    if (g_curPod == i) {
        g_curPod = -1; g_curEp = -1;
        SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
        SetWindowTextW(g_editDesc, L"");
    } else if (g_curPod > i) {
        g_curPod--;
    }

    if (g_viewCached) {
        /* 正在离线视图里删真实播客：缓存聚合不受影响，留在“已缓存”行 */
        g_curPod = g_podCount;
        if (g_podCacheRow >= 0) LbSelectOne(g_listPod, g_podCacheRow);
    } else if (g_podCount > 0) {
        int pod = (i >= g_podCount) ? g_podCount - 1 : i;
        int row = RowOfPod(pod);
        if (row < 0) { row = 0; pod = PodIdxOfRow(0); }
        if (row >= 0 && pod >= 0) {
            LbSelectOne(g_listPod, row);
            SelectPodcast(pod);
        } else {
            g_curPod = -1; g_curEp = -1;
            SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
            SetWindowTextW(g_editDesc, L"");
        }
    }
    InvalidateRect(g_listPod, NULL, TRUE);
    UpdateTrayBadge();
}

/* Ctrl 多选后批量删除播客（忽略末尾“已缓存”虚拟行） */
static void DeleteSelectedPodcasts(void)
{
    int cnt, i, removed = 0;
    int *idx;
    wchar_t msg[128];
    cnt = (int)SendMessageW(g_listPod, LB_GETSELCOUNT, 0, 0);
    if (cnt <= 0) return;
    idx = (int*)malloc(cnt * sizeof(int));
    if (!idx) return;
    SendMessageW(g_listPod, LB_GETSELITEMS, cnt, (LPARAM)idx);
    /* 先整体映射成播客下标再删：分类视图下每删一个都会重建列表，行号会失效。
     * 行号与下标都按 g_pods 顺序，倒着删下标不会乱 */
    for (i = 0; i < cnt; i++) idx[i] = PodIdxOfRow(idx[i]);
    for (i = cnt - 1; i >= 0; i--) {
        if (idx[i] >= 0) {
            RemovePodcast(idx[i]);
            removed++;
        }
    }
    free(idx);
    RefreshCachedEntry();
    if (removed > 0) {
        swprintf(msg, 128, tr(TR_CTX_DEL_POD_N_FMT), removed);
        SetStatusTemp(msg);
    }
}

/* ================= 单播客刷新队列 =================
 * 连续右键刷新多个播客时串行执行：入队 + FEEDS_DONE 接续，
 * 避免并发加载线程与主线程状态竞争。 */
static char *g_refreshQ[32];
static int   g_refreshQN = 0;

static void PumpRefreshQueue(void)
{
    char *url;
    static const wchar_t *feedExts[] = { L"xml", L"hdr" };
    if (g_refreshQN == 0 || g_feedsLoading) return;
    url = g_refreshQ[0];
    memmove(&g_refreshQ[0], &g_refreshQ[1], (g_refreshQN - 1) * sizeof(char*));
    g_refreshQN--;
    /* 清掉 RSS 缓存与验证器，强制联网全量取最新 */
    DeleteMetaCache(url, L"feed_", feedExts, 2);
    AddSingleFeedEx(url, 1);   /* 原位替换，不改变订阅顺序 */
    free(url);
}

/* 入队一个 feed URL，串行原位刷新 */
static void EnqueueRefreshUrl(const char *url)
{
    char *u;
    int q;
    if (!url || g_refreshQN >= 32) return;
    for (q = 0; q < g_refreshQN; q++)   /* 已在队列：不重复排 */
        if (strcmp(g_refreshQ[q], url) == 0) {
            SetStatusTemp(tr(TR_REFRESH_QUEUED));
            return;
        }
    u = _strdup(url);
    if (!u) return;
    g_refreshQ[g_refreshQN++] = u;
    if (g_refreshQN == 1) PumpRefreshQueue();
    else SetStatusTemp(tr(TR_REFRESH_QUEUED));
}

/* 右键"刷新播客"：入队，串行原位刷新 */
static void RefreshSinglePodcast(int i)
{
    if (i < 0 || i >= g_podCount) return;
    EnqueueRefreshUrl(g_pods[i].feedUrl);
}

/* 删除某集的字幕缓存（可读名/旧 sub_ 名，外加旧版本按字幕地址存的 trans_）。
 * 同时移除 SubOv 里的覆盖 entry——删完字幕就回到"RSS 默认"状态，
 * 不会再因为还留着 URL 覆盖而自动重下。离线视图的本地文件没有字幕缓存，跳过 */
static void DropEpTranscript(const Episode *e)
{
    char *u8;
    const char *t;
    wchar_t path[MAX_PATH];
    if (!e || e->localFile || !e->url) return;
    u8 = WToU8(e->url);
    if (!u8) return;
    t = SubOvFind(LastEpHash(u8));
    /* 移除覆盖 entry：不管原来是网络 URL / "local" / ""，都彻底恢复默认 */
    SubOvRemove(LastEpHash(u8));
    free(u8);

    CacheSubDelete(CacheUrlHash(e->url));
    CacheChaptersDelete(CacheUrlHash(e->url));
    if (t && t[0] && strcmp(t, "local") != 0) {
        UrlCachePath(t, L"trans_", L"vtt", path, MAX_PATH);
        DeleteFileW(path);
    }
}

/* 旧命名 feed_<hash>.xml/.hdr 统一改成 播客名_<hash>.xml/.hdr。
 * 只在 UI 线程调用（标题已就绪）；封面由 LoadCoverImage 顺手改名 */
static void MetaCacheRenameAll(void)
{
    static const wchar_t *feedExts[] = { L"xml", L"hdr" };
    int i, k;
    for (i = 0; i < g_podCount; i++) {
        Podcast *p = &g_pods[i];
        if (p->loadFailed || !p->title || !p->feedUrl) continue;
        for (k = 0; k < 2; k++) {
            wchar_t dir[MAX_PATH], old[MAX_PATH], dst[MAX_PATH];
            unsigned int h = LastEpHash(p->feedUrl);
            if (!UrlCacheFind(h, L"feed_", feedExts[k], old, MAX_PATH)) continue;
            CacheDir(dir, MAX_PATH);
            MetaCachePath(dir, p->feedUrl, p->title, feedExts[k], dst, MAX_PATH);
            if (_wcsicmp(old, dst) != 0)
                MoveFileExW(old, dst, MOVEFILE_REPLACE_EXISTING);
        }
    }
}

/* 删除某集的缓存音频与字幕/章节缓存（url 须为网络地址） */
static void DeleteEpCacheFiles(Episode *e)
{
    wchar_t path[MAX_PATH];
    CachePathFor(e->url, path, MAX_PATH);
    DeleteFileW(path);
    DeletePartFile(path);
    DropEpTranscript(e);
}

/* 删除某播客全部已缓存的音频文件 */
static void DeletePodcastCache(int i)
{
    int j;
    if (i < 0 || i >= g_podCount) return;
    for (j = 0; j < g_pods[i].epCount; j++) {
        Episode *e = &g_pods[i].eps[j];
        if (e && e->url) DeleteEpCacheFiles(e);
    }
    RefreshCachedEntry();
    InvalidateRect(g_listEp, NULL, TRUE);
}

/* 多选批量刷新：逐个入队，队列串行原位刷新，不改变订阅顺序 */
static void RefreshSelectedPodcasts(void)
{
    int cnt, i, *idx;
    if (!g_listPod) return;
    cnt = (int)SendMessageW(g_listPod, LB_GETSELCOUNT, 0, 0);
    if (cnt <= 0) return;
    idx = (int*)malloc(cnt * sizeof(int));
    if (!idx) return;
    SendMessageW(g_listPod, LB_GETSELITEMS, cnt, (LPARAM)idx);
    for (i = 0; i < cnt; i++) {
        int pod = PodIdxOfRow(idx[i]);
        if (pod >= 0) RefreshSinglePodcast(pod);
    }
    free(idx);
}

/* 多选批量删除缓存：每个选中播客的音频 + 字幕/章节缓存 */
static void DeleteSelectedPodcastCaches(void)
{
    int cnt, i, *idx;
    wchar_t msg[128];
    if (!g_listPod) return;
    cnt = (int)SendMessageW(g_listPod, LB_GETSELCOUNT, 0, 0);
    if (cnt <= 0) return;
    idx = (int*)malloc(cnt * sizeof(int));
    if (!idx) return;
    SendMessageW(g_listPod, LB_GETSELITEMS, cnt, (LPARAM)idx);
    for (i = 0; i < cnt; i++) {
        int pod = PodIdxOfRow(idx[i]);
        if (pod >= 0) DeletePodcastCache(pod);
    }
    free(idx);
    if (g_viewCached) SelectPodcast(g_podCount);
    swprintf(msg, 128, tr(TR_CTX_DEL_PODCACHE_N_FMT), cnt);
    SetStatusTemp(msg);
}

/* 删除单集缓存文件。pod==g_podCount 表示离线视图：url 即本地文件路径 */
static void DeleteEpisodeCache(int pod, int ep)
{
    Episode *e;
    if (pod < 0 || ep < 0) return;
    if (pod == g_podCount) {
        if (ep >= g_cachePod.epCount) return;
        e = &g_cachePod.eps[ep];
    } else {
        if (pod >= g_podCount || ep >= g_pods[pod].epCount) return;
        e = &g_pods[pod].eps[ep];
    }
    if (e && e->url) {
        if (g_playPod == pod && g_playEp == ep) PlayerStop();   /* 正在播这集：先停 */
        if (pod == g_podCount) {
            DeleteFileW(e->url);
        } else {
            DeleteEpCacheFiles(e);
        }
    }
    RefreshCachedEntry();
    if (g_viewCached) SelectPodcast(g_podCount);   /* 重建离线列表 */
    else InvalidateRect(g_listEp, NULL, TRUE);
}

/* 打开缓存目录下的子目录（podcasts\ / radio_rec\），没有就先建 */
static void OpenCacheSubFolder(const wchar_t *sub)
{
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    EnsureCacheDir();
    CacheDir(dir, MAX_PATH);
    swprintf(path, MAX_PATH, L"%s%s", dir, sub);
    CreateDirectoryW(path, NULL);
    ShellExecuteW(NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL);
}

/* 删一条录音；正在放这条就先停。返回 1 成功 */
static int DeleteRecordingFile(int i)
{
    if (i < 0 || i >= g_recCount) return 0;
    if (g_playState != 0 && g_nowPath[0] && wcscmp(g_nowPath, g_recs[i].path) == 0)
        PlayerStop();
    return DeleteFileW(g_recs[i].path) ? 1 : 0;
}

/* 清理后刷新缓存视图 */
static void AfterCacheClean(void)
{
    if (g_playPod == g_podCount) PlayerStop();   /* 正在离线播放：停掉 */
    RefreshCachedEntry();                        /* 缓存清空会自动撤掉虚拟行 */
    if (g_viewCached) {
        if (g_cacheRowHere) {
            SelectPodcast(g_podCount);           /* 重建离线列表 */
        } else {
            g_viewCached = 0;
            SetEpisodeColumns(0);
            if (g_podViewCount > 0) {
                LbSelectOne(g_listPod, 0);
                SelectPodcast(g_podView[0]);
            } else {
                g_curPod = -1; g_curEp = -1;
                SendMessageW(g_listEp, LVM_DELETEALLITEMS, 0, 0);
                SetWindowTextW(g_editDesc, L"");
            }
        }
    } else {
        InvalidateRect(g_listPod, NULL, TRUE);
    }
    /* 电台页：录音可能刚被清掉，重扫列表 */
    if (g_activeTab == 1) {
        ScanRadioRecs();
        if (g_radioSel == g_radioCount && g_recCount == 0)
            g_radioSel = (g_radioCount > 0) ? 0 : -1;   /* 录音清空：回到台列表 */
        FillRadioList();
    }
}

/* ---- 清理缓存对话框 ---- */
#define CL_RADIO_BASE 3400
#define CL_CHK_BASE   3410
#define CL_BTN_DELFW  3420
#define CL_BTN_FACTORY 3421

static HWND g_clDlg = NULL;
static int  g_clScope = 0, g_clTypes = CL_ALL;
static int  g_clFiles = 0;
static int  g_clDone = 0;
static wchar_t g_clStatText[96];

/* 扁平按钮底（定义在主窗口绘制段，这里先声明） */
static void DrawFlatBtnBase(const DRAWITEMSTRUCT *di, int active, int borderless);

static void ClRefreshStats(HWND hwnd)
{
    int files = 0;
    unsigned long long bytes = 0;
    int mb10;
    CacheCleanRun(g_clScope, g_clTypes, 0, &files, &bytes);
    mb10 = (int)((bytes * 10ULL + 524288ULL) / 1048576ULL);
    swprintf(g_clStatText, 96, tr(TR_CLN_STAT_FMT), files, mb10 / 10, mb10 % 10);
    InvalidateRect(hwnd, NULL, FALSE);
}

static void ClDrawItem(const DRAWITEMSTRUCT *di)
{
    RECT rc = di->rcItem;
    wchar_t txt[64];
    HFONT of;
    GetWindowTextW(di->hwndItem, txt, 64);
    if (di->CtlID == IDOK || di->CtlID == IDCANCEL ||
        di->CtlID == CL_BTN_DELFW || di->CtlID == CL_BTN_FACTORY) {
        DrawFlatBtnBase(di, 0, 0);   /* 扁平按钮：与主窗口一致，不再画 3D 边 */
        SetBkMode(di->hDC, TRANSPARENT);
        SetTextColor(di->hDC, ThText());
        of = (HFONT)SelectObject(di->hDC, g_font);
        DrawTextW(di->hDC, txt, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(di->hDC, of);
        return;
    }
    if ((di->CtlID >= CL_RADIO_BASE && di->CtlID < CL_RADIO_BASE + 3) ||
        (di->CtlID >= CL_CHK_BASE && di->CtlID < CL_CHK_BASE + 6)) {
        int radio = (di->CtlID < CL_CHK_BASE);
        int idx = radio ? (int)di->CtlID - CL_RADIO_BASE : (int)di->CtlID - CL_CHK_BASE;
        static const int bt[6] = { CL_AUDIO, CL_SUB, CL_CHAP, CL_COVER, CL_META, CL_REC };
        int on = radio ? (g_clScope == idx) : ((g_clTypes & bt[idx]) != 0);
        HPEN pen, op;
        HBRUSH br, ob;
        int cx = rc.left + 10, cy = (rc.top + rc.bottom) / 2;
        RECT trc = rc;
        FillRectColor(di->hDC, &rc, ThPanel());
        SetBkMode(di->hDC, TRANSPARENT);
        SetTextColor(di->hDC, ThText());
        trc.left = cx + 14;
        of = (HFONT)SelectObject(di->hDC, g_font);
        DrawTextW(di->hDC, txt, -1, &trc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(di->hDC, of);
        pen = CreatePen(PS_SOLID, 1, on ? ThAccent() : ThDim());
        op = (HPEN)SelectObject(di->hDC, pen);
        if (radio) {
            br = CreateSolidBrush(on ? ThAccent() : ThPanel());
            ob = (HBRUSH)SelectObject(di->hDC, br);
            Ellipse(di->hDC, cx - 6, cy - 6, cx + 6, cy + 6);
            SelectObject(di->hDC, ob);
            DeleteObject(br);
        } else {
            br = CreateSolidBrush(ThPanel());
            ob = (HBRUSH)SelectObject(di->hDC, br);
            Rectangle(di->hDC, cx - 6, cy - 6, cx + 6, cy + 6);
            SelectObject(di->hDC, ob);
            DeleteObject(br);
            if (on) {
                HPEN p2 = CreatePen(PS_SOLID, 2, ThAccent());
                HPEN o2 = (HPEN)SelectObject(di->hDC, p2);
                MoveToEx(di->hDC, cx - 4, cy, NULL);
                LineTo(di->hDC, cx - 1, cy + 3);
                LineTo(di->hDC, cx + 4, cy - 3);
                SelectObject(di->hDC, o2);
                DeleteObject(p2);
            }
        }
        SelectObject(di->hDC, op);
        DeleteObject(pen);
    }
}

/* 恢复出厂设置：删配置（feeds.ini + 内嵌尾部）、清缓存、删防火墙规则，然后退出。
 * 退出时不写配置/电台历史（g_factoryReset 标志），用户删 exe 即无痕卸载 */
static void FactoryReset(HWND dlg)
{
    wchar_t ini[MAX_PATH];
    if (MessageBoxTh(dlg, tr(TR_CLN_FACTORY_ASK), tr(TR_CLN_FACTORY),
                     MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
    /* 先停播放/录音/手机服务，释放文件与端口占用 */
    if (g_downloading) CancelCurrentDownload();
    PlayerStop();
    RadioRecStop();
    PhoneServerStop();
    g_factoryReset = 1;
    g_skipSave = 1;   /* 双保险：退出时 SaveConfig 内部也会判这个 */
    /* 1) 配置：外挂 feeds.ini 与内嵌尾部都删，确保下次启动是干净首启 */
    CfgExternalPath(ini, MAX_PATH);
    DeleteFileW(ini);
    CfgStripTail();
    /* 2) 缓存：整目录清空 */
    WipeCacheDir();
    /* 3) 防火墙规则：尽力删（用户拒 UAC 则残留，不阻断退出） */
    FirewallRuleDelete();
    /* 关闭对话框，走主窗口正常退出收尾（托盘/线程清理），但跳过保存 */
    DestroyWindow(dlg);
    PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
}

static LRESULT CALLBACK CleanDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        static const int radios[3] = { TR_CLN_SCOPE_ORPHAN, TR_CLN_SCOPE_CUR, TR_CLN_SCOPE_ALL };
        static const int chks[6] = { TR_CLN_T_AUDIO, TR_CLN_T_SUB, TR_CLN_T_CHAP, TR_CLN_T_COVER, TR_CLN_T_META, TR_CLN_T_REC };
        int i;
        for (i = 0; i < 3; i++)
            CreateWindowExW(0, L"BUTTON", tr(radios[i]),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                24, 12 + i * 28, 372, 24, hwnd, (HMENU)(INT_PTR)(CL_RADIO_BASE + i), NULL, NULL);
        /* 6 个 checkbox：2 列 × 3 行，全部并排，不独占 */
        for (i = 0; i < 6; i++) {
            int x = (i % 2) ? 216 : 24;
            int y = 104 + (i / 2) * 26;
            CreateWindowExW(0, L"BUTTON", tr(chks[i]),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                x, y, 180, 22, hwnd, (HMENU)(INT_PTR)(CL_CHK_BASE + i), NULL, NULL);
        }
        CreateWindowExW(0, L"BUTTON", tr(TR_OK),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW | BS_DEFPUSHBUTTON,
            228, 292, 80, 28, hwnd, (HMENU)(INT_PTR)IDOK, NULL, NULL);
        CreateWindowExW(0, L"BUTTON", tr(TR_CANCEL),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            316, 292, 80, 28, hwnd, (HMENU)(INT_PTR)IDCANCEL, NULL, NULL);
        /* 系统痕迹清理：删防火墙规则 / 恢复出厂设置（与缓存清理同框，体现"清理痕迹"用途）
         * 与 OK/取消 不同排：这两个是破坏性操作，单独一行铺满内容宽度 */
        CreateWindowExW(0, L"BUTTON", tr(TR_CLN_DEL_FW),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            24, 252, 180, 28, hwnd, (HMENU)(INT_PTR)CL_BTN_DELFW, NULL, NULL);
        CreateWindowExW(0, L"BUTTON", tr(TR_CLN_FACTORY),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            216, 252, 180, 28, hwnd, (HMENU)(INT_PTR)CL_BTN_FACTORY, NULL, NULL);
        {   /* 统一字体 */
            HWND c = GetWindow(hwnd, GW_CHILD);
            while (c) { SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE); c = GetWindow(c, GW_HWNDNEXT); }
        }
        ClRefreshStats(hwnd);
        ApplyDarkTitlebar(hwnd, g_darkMode);
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id >= CL_RADIO_BASE && id < CL_RADIO_BASE + 3) {
            g_clScope = id - CL_RADIO_BASE;
            InvalidateRect(hwnd, NULL, TRUE);
            ClRefreshStats(hwnd);
        } else if (id >= CL_CHK_BASE && id < CL_CHK_BASE + 6) {
            static const int bt[6] = { CL_AUDIO, CL_SUB, CL_CHAP, CL_COVER, CL_META, CL_REC };
            g_clTypes ^= bt[id - CL_CHK_BASE];
            InvalidateRect(hwnd, NULL, TRUE);
            ClRefreshStats(hwnd);
        } else if (id == IDOK) {
            unsigned long long bytes = 0;
            CacheCleanRun(g_clScope, g_clTypes, 1, &g_clFiles, &bytes);
            g_clDone = 1;
            DestroyWindow(hwnd);
        } else if (id == IDCANCEL) {
            DestroyWindow(hwnd);
        } else if (id == CL_BTN_DELFW) {
            if (MessageBoxTh(hwnd, tr(TR_CLN_FW_ASK), tr(TR_CLN_DEL_FW),
                             MB_YESNO | MB_ICONQUESTION) == IDYES) {
                if (FirewallRuleDelete())
                    MessageBoxTh(hwnd, tr(TR_CLN_FW_OK), tr(TR_CLN_DEL_FW),
                                 MB_OK | MB_ICONINFORMATION);
                else
                    MessageBoxTh(hwnd, tr(TR_CLN_FW_NOOP), tr(TR_CLN_DEL_FW),
                                 MB_OK | MB_ICONWARNING);
            }
        } else if (id == CL_BTN_FACTORY) {
            FactoryReset(hwnd);
        }
        return 0;
    }
    case WM_DRAWITEM:
        ClDrawItem((const DRAWITEMSTRUCT*)lp);
        return TRUE;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        HFONT of;
        GetClientRect(hwnd, &rc);
        FillRectColor(dc, &rc, ThPanel());
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, ThText());
        of = (HFONT)SelectObject(dc, g_font);
        TextOutW(dc, 24, 190, g_clStatText, (int)wcslen(g_clStatText));
        SelectObject(dc, of);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        g_clDlg = NULL;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* scope: 0=失效播客 1=现有播客 2=全部；types 为 CL_* 组合 */
static void ShowCleanCacheDialog(int scope, int types)
{
    int w = 420, h = 344;
    /* CreateWindow 的宽高是整个窗口，不换算会把底部按钮切掉 */
    RECT rc = { 0, 0, w, h };
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    DWORD exStyle = WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT;

    if (g_clDlg && IsWindow(g_clDlg)) { SetForegroundWindow(g_clDlg); return; }
    RegDlgClass(L"LTCleanCache", CleanDlgProc);
    g_clScope = scope;
    g_clTypes = types;
    g_clDone = 0;
    g_clFiles = 0;
    g_clStatText[0] = 0;
    AdjustWindowRectEx(&rc, style, FALSE, exStyle);
    g_clDlg = CreateWindowExW(exStyle,
        L"LTCleanCache", tr(TR_CLN_TITLE),
        style,
        0, 0, rc.right - rc.left, rc.bottom - rc.top,
        g_hwnd, NULL, GetModuleHandleW(NULL), NULL);
    if (!g_clDlg) return;
    CenterDlg(g_clDlg);
    RunModalDlg(g_clDlg, g_clDlg, 0);
    if (g_clDone) {
        wchar_t t[64];
        if (g_clFiles > 0) {
            swprintf(t, 64, tr(TR_ORPHAN_DONE_FMT), g_clFiles);
            SetStatusTemp(t);
            AfterCacheClean();
        } else {
            SetStatusTemp(tr(TR_CLN_NONE));
        }
    }
}

/* ================= 播放设置弹窗 =================
 * 容量（秒）/ 预缓冲（占容量百分比）/ 重连延迟（0.5 秒步进）/ 重连次数。
 * 只作用于电台；本地播客仍用短缓冲保证 seek、倍速响应。
 * 重连参数确定后立即生效，容量与预缓冲在下次开台时生效。 */
static void ApplyPlaybackSettings(void);
static HWND g_psDlg;
static int  g_psCap, g_psPct, g_psDelay, g_psRetry;
enum { PS_SLD_CAP = 1200, PS_SLD_PRE, PS_SLD_DELAY, PS_SLD_RETRY };

static void PsValueText(int i, wchar_t *out, int cap)
{
    switch (i) {
    case 0:
        swprintf(out, cap, tr(TR_PB_SEC_FMT), g_psCap);
        break;
    case 1: {
        int ms = g_psCap * 1000 * g_psPct / 100;
        swprintf(out, cap, tr(TR_PS_PRE_VAL_FMT), g_psPct, ms / 1000, (ms % 1000) / 100);
        break;
    }
    case 2:
        swprintf(out, cap, tr(TR_PS_SEC1_FMT), g_psDelay / 2, (g_psDelay % 2) * 5);
        break;
    default:
        if (g_psRetry == 0) wcscpy_s(out, cap, tr(TR_CC_OFF));
        else if (g_psRetry >= 11) wcscpy_s(out, cap, tr(TR_RC_INF));
        else swprintf(out, cap, tr(TR_RC_TIMES_FMT), g_psRetry);
        break;
    }
}

/* 弹窗滑块：接管 WM_PAINT 自绘，避免原生浅色通道。
 * 与主窗口共用 DrawSliderTrack，合成一个 PREPAINT 的 NMCUSTOMDRAW。 */
/* 播放设置弹窗里的滑块：点击/拖动都按滑道整段换算。
 * 原生 trackbar 点通道只翻一页，看起来就是“点一下跳一大截” */
static void PsSliderSetFromX(HWND h, int x)
{
    RECT ch;
    int mn, mx, span, v;
    SendMessageW(h, TBM_GETCHANNELRECT, 0, (LPARAM)&ch);
    mn = (int)SendMessageW(h, TBM_GETRANGEMIN, 0, 0);
    mx = (int)SendMessageW(h, TBM_GETRANGEMAX, 0, 0);
    span = mx - mn;
    if (span <= 0 || ch.right <= ch.left) return;
    if (x < ch.left) x = ch.left;
    if (x > ch.right) x = ch.right;
    v = mn + (int)((long long)(x - ch.left) * span / (ch.right - ch.left));
    SendMessageW(h, TBM_SETPOS, TRUE, v);
    InvalidateRect(h, NULL, FALSE);
    if (GetParent(h))
        SendMessageW(GetParent(h), WM_HSCROLL, MAKEWPARAM(TB_THUMBTRACK, v), (LPARAM)h);
}

static LRESULT CALLBACK PsSliderProc(HWND h, UINT msg, WPARAM wp, LPARAM lp,
                                     UINT_PTR id, DWORD_PTR ref)
{
    (void)ref;
    if (msg == WM_LBUTTONDOWN) {
        SetCapture(h);
        PsSliderSetFromX(h, GET_X_LPARAM(lp));
        return 0;
    }
    if (msg == WM_MOUSEMOVE && GetCapture() == h) {
        PsSliderSetFromX(h, GET_X_LPARAM(lp));
        return 0;
    }
    if (msg == WM_LBUTTONUP) {
        if (GetCapture() == h) ReleaseCapture();
        return 0;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        NMCUSTOMDRAW cd;
        ZeroMemory(&cd, sizeof(cd));
        cd.hdr.hwndFrom = h;
        cd.hdr.idFrom = (UINT_PTR)GetDlgCtrlID(h);
        cd.hdc = dc;
        GetClientRect(h, &cd.rc);
        cd.dwDrawStage = CDDS_PREPAINT;
        DrawSliderTrack(&cd);
        EndPaint(h, &ps);
        return 0;
    }
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(h, PsSliderProc, id);
    return DefSubclassProc(h, msg, wp, lp);
}

static LRESULT CALLBACK PlaySetDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        static const int mins[4] = { 1, 5, 0, 0 };
        static const int maxs[4] = { 30, 95, 20, 11 };
        int vals[4];
        int i;
        vals[0] = g_psCap; vals[1] = g_psPct;
        vals[2] = g_psDelay; vals[3] = g_psRetry;
        for (i = 0; i < 4; i++) {
            HWND s = CreateWindowExW(0, TRACKBAR_CLASSW, L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_NOTICKS,
                20, 30 + i * 52, 340, 22, hwnd,
                (HMENU)(INT_PTR)(PS_SLD_CAP + i), NULL, NULL);
            SetWindowSubclass(s, PsSliderProc, 0, 0);   /* 自绘，统一暗色 */
            SendMessageW(s, TBM_SETRANGEMIN, FALSE, mins[i]);
            SendMessageW(s, TBM_SETRANGEMAX, TRUE, maxs[i]);
            SendMessageW(s, TBM_SETPOS, TRUE, vals[i]);
        }
        CreateWindowExW(0, L"BUTTON", tr(TR_OK),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW | BS_DEFPUSHBUTTON,
            180, 248, 80, 28, hwnd, (HMENU)(INT_PTR)IDOK, NULL, NULL);
        CreateWindowExW(0, L"BUTTON", tr(TR_CANCEL),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            270, 248, 80, 28, hwnd, (HMENU)(INT_PTR)IDCANCEL, NULL, NULL);
        {   /* 统一字体 */
            HWND c = GetWindow(hwnd, GW_CHILD);
            while (c) { SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE); c = GetWindow(c, GW_HWNDNEXT); }
        }
        ApplyDarkTitlebar(hwnd, g_darkMode);
        return 0;
    }
    case WM_HSCROLL: {  /* 拖动任一滑块：更新编辑值并重画数值 */
        int id = (int)GetDlgCtrlID((HWND)lp);
        int pos = (int)SendMessageW((HWND)lp, TBM_GETPOS, 0, 0);
        if (id == PS_SLD_CAP) g_psCap = pos;
        else if (id == PS_SLD_PRE) g_psPct = pos;
        else if (id == PS_SLD_DELAY) g_psDelay = pos;
        else if (id == PS_SLD_RETRY) g_psRetry = pos;
        InvalidateRect(hwnd, NULL, TRUE);
        return 0;
    }
    case WM_NOTIFY: {   /* 滑块暗色自绘，与主窗口同一套 */
        NMHDR *nm = (NMHDR*)lp;
        if (nm->code == NM_CUSTOMDRAW) {
            NMCUSTOMDRAW *cd = (NMCUSTOMDRAW*)lp;
            if (cd->dwDrawStage == CDDS_PREPAINT)
                return DrawSliderTrack(cd) ? CDRF_SKIPDEFAULT : CDRF_DODEFAULT;
        }
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            g_radioBufMs = g_psCap * 1000;
            g_prebufPct = g_psPct;
            g_reconnectDelayMs = g_psDelay * 500;
            g_reconnectMax = g_psRetry == 0 ? -1 : (g_psRetry >= 11 ? 0 : g_psRetry);
            ApplyPlaybackSettings();
            SetStatusTemp(tr(TR_PLAY_SET_FMT));
            DestroyWindow(hwnd);
        } else if (LOWORD(wp) == IDCANCEL) {
            DestroyWindow(hwnd);
        }
        return 0;
    case WM_DRAWITEM:
        DrawDarkBtn((const DRAWITEMSTRUCT*)lp);  /* 弹窗按钮统一走暗色自绘 */
        return TRUE;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        static const int labels[4] = { TR_PS_CAP, TR_PS_PRE, TR_PS_DELAY, TR_PS_RETRY };
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        HFONT of;
        RECT rc;
        int i;
        GetClientRect(hwnd, &rc);
        FillRectColor(dc, &rc, ThPanel());
        SetBkMode(dc, TRANSPARENT);
        of = (HFONT)SelectObject(dc, g_font);
        for (i = 0; i < 4; i++) {
            const wchar_t *name = tr(labels[i]);
            wchar_t val[64];
            RECT vr;
            int y = 10 + i * 52;
            SetTextColor(dc, ThText());
            TextOutW(dc, 20, y, name, (int)wcslen(name));
            PsValueText(i, val, 64);
            vr.left = 160; vr.right = 360;
            vr.top = y; vr.bottom = vr.top + 18;
            SetTextColor(dc, ThDim());
            DrawTextW(dc, val, -1, &vr, DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX);
        }
        SelectObject(dc, g_fontSmall ? g_fontSmall : g_font);
        {
            const wchar_t *hint = tr(TR_PS_HINT);
            RECT hr = { 20, 218, 360, 240 };
            DrawTextW(dc, hint, -1, &hr, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
        }
        SelectObject(dc, of);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        g_psDlg = NULL;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void ShowPlaybackSettings(void)
{
    if (g_psDlg && IsWindow(g_psDlg)) { SetForegroundWindow(g_psDlg); return; }
    RegDlgClass(L"LTPlaySettings", PlaySetDlgProc);
    g_psCap = g_radioBufMs / 1000;
    if (g_psCap < 1) g_psCap = 1;
    if (g_psCap > 30) g_psCap = 30;
    g_psPct = g_prebufPct;
    g_psDelay = g_reconnectDelayMs / 500;
    if (g_psDelay > 20) g_psDelay = 20;
    g_psRetry = g_reconnectMax < 0 ? 0 : (g_reconnectMax == 0 ? 11 : g_reconnectMax);
    if (g_psRetry > 11) g_psRetry = 11;
    g_psDlg = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT,
        L"LTPlaySettings", tr(TR_M_PLAYBACK),
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        0, 0, 400, 320, g_hwnd, NULL, GetModuleHandleW(NULL), NULL);
    if (!g_psDlg) return;
    CenterDlg(g_psDlg);
    RunModalDlg(g_psDlg, g_psDlg, 0);
}

/* 下载单集到缓存：选中该行后走批量缓存队列（StartBatchCache 读列表选中） */
static void DownloadSingleEpisode(int pod, int ep)
{
    LVITEMW lvi;
    if (pod < 0 || pod != g_curPod || pod >= g_podCount) return;
    if (ep < 0 || ep >= g_pods[pod].epCount) return;
    if (!g_pods[pod].eps[ep].url) return;
    if (EpisodeIsCached(&g_pods[pod].eps[ep])) return;
    ZeroMemory(&lvi, sizeof(lvi));
    lvi.stateMask = LVIS_SELECTED;
    lvi.state = 0;
    SendMessageW(g_listEp, LVM_SETITEMSTATE, (WPARAM)-1, (LPARAM)&lvi);
    lvi.state = LVIS_SELECTED;
    SendMessageW(g_listEp, LVM_SETITEMSTATE, (WPARAM)ep, (LPARAM)&lvi);
    StartBatchCache();
}

/* 把播客从位置 i 搬到位置 j（任意距离）。
 * feedUrls 一并重排：按 pods 顺序重建，没挂到任何播客的 URL
 * （加载失败的订阅）保持相对顺序追加在末尾——比旧的相邻交换
 * 可靠，交换在有失败订阅时会让 pods 与 feedUrls 顺序错位 */
static void MovePodcastTo(int i, int j)
{
    wchar_t *title;
    Podcast tmp;
    int k;
    if (i < 0 || i >= g_podCount || j < 0 || j >= g_podCount || i == j) return;

    tmp = g_pods[i];
    if (j > i) memmove(&g_pods[i], &g_pods[i + 1], (j - i) * sizeof(Podcast));
    else       memmove(&g_pods[j + 1], &g_pods[j], (i - j) * sizeof(Podcast));
    g_pods[j] = tmp;

    /* g_feedUrls 按 pods 顺序重建（SaveConfig 写 [feeds] 用它） */
    if (g_feedUrlCount > 0) {
        char **nu = (char**)calloc(g_feedUrlCount, sizeof(char*));
        int n = 0, ui;
        if (nu) {
            for (k = 0; k < g_podCount; k++) {
                if (!g_pods[k].feedUrl) continue;
                for (ui = 0; ui < g_feedUrlCount; ui++) {
                    if (g_feedUrls[ui] &&
                        strcmp(g_feedUrls[ui], g_pods[k].feedUrl) == 0) {
                        nu[n++] = g_feedUrls[ui];
                        g_feedUrls[ui] = NULL;
                        break;
                    }
                }
            }
            for (ui = 0; ui < g_feedUrlCount; ui++)
                if (g_feedUrls[ui]) nu[n++] = g_feedUrls[ui];
            free(g_feedUrls);
            g_feedUrls = nu;
            g_feedUrlCount = n;
        }
    }

    title = g_pods[j].title;   /* 搬家后目标位置的标题（失败占位为 NULL，owner-draw 自绘） */
    if (g_curTab > 0) {
        /* 分类视图下模型下标与行号不一致：整表重建，别做行级搬运 */
        RefillPodsKeepSel();
    } else {
        SendMessageW(g_listPod, LB_DELETESTRING, (WPARAM)i, 0);
        SendMessageW(g_listPod, LB_INSERTSTRING, (WPARAM)j,
            (LPARAM)(title ? title : tr(TR_FEED_FAIL_TITLE)));
        LbSelectOne(g_listPod, j);
    }

    /* 选中/正在播放的播客下标跟着搬 */
    if (g_curPod == i) g_curPod = j;
    else if (i < j && g_curPod > i && g_curPod <= j) g_curPod--;
    else if (j < i && g_curPod >= j && g_curPod < i) g_curPod++;
    if (g_playPod == i) g_playPod = j;
    else if (i < j && g_playPod > i && g_playPod <= j) g_playPod--;
    else if (j < i && g_playPod >= j && g_playPod < i) g_playPod++;
    InvalidateRect(g_listPod, NULL, TRUE);
}


/* ================= 添加订阅输入框（自建模态弹窗） ================= */
static HWND g_ibSb;
static HWND g_ibSbH;
static HWND g_ibList = NULL;   /* 搜索结果 ListView，供 PanelProc 识别（同 g_listEp 一套处理） */
static HWND g_ibTip  = NULL;   /* 搜索结果悬停提示 */
static int  g_ibBorderDeltaX;   /* 窗口外宽 - 客户区宽 */
static int  g_ibBorderDeltaY;   /* 窗口外高 - 客户区高 */
static WNDPROC g_ibOrigHdrProc = NULL;

static wchar_t g_ibBuf[2048];
static wchar_t g_ibName[256];   /* mode 4：电台名称（可空） */
static int     g_ibResult = 0;
static int     g_ibMode = 0;   /* 0=订阅 URL，1=定时关机分钟数 */

/* iTunes 搜索结果（线程结束后 Post 给 UI，UI 负责 free） */
#define MAX_SEARCH_RES 30
typedef struct {
    int count;
    char *title[MAX_SEARCH_RES];     /* UTF-8 */
    char *author[MAX_SEARCH_RES];    /* UTF-8 */
    char *feedUrl[MAX_SEARCH_RES];   /* UTF-8 */
} SearchResult;

/* 前置声明（实现在导入导出段） */
static BOOL FileDlg(HWND owner, int save, const wchar_t *title,
                    const wchar_t *filter, const wchar_t *defExt,
                    wchar_t *path, int pathMax);
static char *ReadFileAll(const wchar_t *path, DWORD *lenOut);
static int ImportOpmlText(const char *buf);
static int ImportM3uText(char *buf);
static int FeedUrlDup(const char *url);

/* 新导入的订阅是否放进当前分类（只有停在某个分类时才问，默认“否”） */
static unsigned int AskImportTabHash(void)
{
    wchar_t msg[256];
    if (g_curTab < 1 || g_curTab > g_tabCount) return 0;
    swprintf(msg, 256, tr(TR_OPML_IMPORT_TAB_FMT), g_tabs[g_curTab - 1].name);
    if (MessageBoxTh(g_hwnd, msg, L"LiteTune",
                     MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES)
        return g_tabs[g_curTab - 1].hash;
    return 0;
}

/* 把 [from, g_feedUrlCount) 这段新导入的订阅归入当前分类 */
static void ImportBindNewToTab(int from)
{
    unsigned int th;
    int i;
    if (from < 0 || from >= g_feedUrlCount) return;
    th = AskImportTabHash();
    if (!th) return;
    for (i = from; i < g_feedUrlCount; i++)
        TabBindSet(0, LastEpHash(g_feedUrls[i]), th);
}

/* 添加订阅对话框内直接选 OPML 导入（与设置→导入同一套解析） */
static void DoOpmlPickImport(HWND h)
{
    static const wchar_t *FILTER =
        L"OPML files (*.opml)\0*.opml\0All Files (*.*)\0*.*\0";
    wchar_t path[MAX_PATH];
    DWORD len;
    char *buf;
    int added, before;

    if (!FileDlg(h, 0, tr(TR_IMP_TITLE), FILTER, NULL, path, MAX_PATH)) return;
    buf = ReadFileAll(path, &len);
    if (!buf) {
        MessageBoxTh(h, tr(TR_IMP_FAIL), L"LiteTune", MB_OK | MB_ICONERROR);
        return;
    }
    before = g_feedUrlCount;
    added = ImportOpmlText(buf);
    free(buf);
    if (added > 0) {
        wchar_t msg[96];
        ImportBindNewToTab(before);
        swprintf(msg, 96, tr(TR_IMP_OPML_OK_FMT), added);
        MessageBoxTh(h, msg, tr(TR_IMP_TITLE), MB_OK | MB_ICONINFORMATION);
        ReloadFeeds(0);   /* 新订阅无缓存联网拉取，老订阅走缓存秒开 */
        g_ibResult = 0;
        DestroyWindow(h); /* 导入完成，关闭添加对话框（URL 留空即不添加） */
    } else {
        MessageBoxTh(h, tr(TR_IMP_OPML_NONE), tr(TR_IMP_TITLE),
                     MB_OK | MB_ICONINFORMATION);
    }
}

/* 添加电台对话框内直接选 m3u 导入：与设置→导入同一套解析，成功后关闭弹窗 */
static void DoM3uPickImport(HWND h)
{
    static const wchar_t *FILTER =
        L"Playlist (*.m3u;*.m3u8)\0*.m3u;*.m3u8\0All Files (*.*)\0*.*\0";
    wchar_t path[MAX_PATH];
    DWORD len;
    char *buf;
    int added;

    if (!FileDlg(h, 0, tr(TR_EXP_M3U_CAP), FILTER, NULL, path, MAX_PATH)) return;
    buf = ReadFileAll(path, &len);
    if (!buf) {
        MessageBoxTh(h, tr(TR_IMP_FAIL), L"LiteTune", MB_OK | MB_ICONERROR);
        return;
    }
    added = ImportM3uText(buf);
    free(buf);
    if (added > 0) {
        wchar_t msg[96];
        g_ibResult = 0;
        DestroyWindow(h);           /* 导入完成，关闭添加电台对话框 */
        swprintf(msg, 96, tr(TR_IMP_M3U_OK_FMT), added);
        MessageBoxTh(g_hwnd, msg, tr(TR_IMP_TITLE), MB_OK | MB_ICONINFORMATION);
        if (g_activeTab == 1) FillRadioList();
        else SwitchTab(1);
    } else {
        MessageBoxTh(h, tr(TR_IMP_M3U_NONE), tr(TR_IMP_TITLE),
                     MB_OK | MB_ICONINFORMATION);
    }
}

/* ================= iTunes 播客搜索 ================= */

/* URL 编码：只保留 ASCII 字母数字和 -_.~，其他转 %XX；空格 → + */
static char *UrlEncode(const wchar_t *in)
{
    char *utf8 = WToU8(in);
    char *out, *p, *r;
    int n, sz;
    if (!utf8) return NULL;
    sz = 0;
    for (p = utf8; *p; p++) sz += ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                                    (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' ||
                                    *p == '.' || *p == '~') ? 1 : 3;
    out = (char *)malloc(sz + 1);
    if (!out) { free(utf8); return NULL; }
    r = out;
    for (p = utf8; *p; p++) {
        if (*p == ' ') { *r++ = '+'; continue; }
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
            (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            *r++ = *p;
        } else {
            n = (unsigned char)*p;
            *r++ = '%';
            *r++ = "0123456789ABCDEF"[n >> 4];
            *r++ = "0123456789ABCDEF"[n & 15];
        }
    }
    *r = 0;
    free(utf8);
    return out;
}

/* 从 JSON 字符串中提取指定 key 的字符串值。
 * 只处理最朴素的 "key":"value" 形式，遇到转义反斜杠会正确处理；
 * 不支持嵌套对象、数组、数字。找不到返回 NULL。 */
/* 在 JSON 对象 buf 里提取 key 对应的字符串值。
 * 返回 malloc 出来的独立副本（调用方负责 free），失败返回 NULL。 */
static char *JsonStrVal(const char *buf, const char *key)
{
    char pat[64];
    const char *p, *end;
    int esc;
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(buf, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == ':' || *p == '\t') p++;
    if (*p != '"') return NULL;
    p++; /* 跳过起始引号，p 指向 value 首字符 */
    end = p;
    esc = 0;
    while (*end) {
        if (esc) { esc = 0; end++; continue; }
        if (*end == '\\') { esc = 1; end++; continue; }
        if (*end == '"') break;
        end++;
    }
    if (*end != '"') return NULL;
    /* [p, end) 是纯 value，拷贝成独立字符串
     * （MinGW 未声明 strndup，就地实现） */
    {
        size_t n = (size_t)(end - p);
        char *out = (char *)malloc(n + 1);
        if (!out) return NULL;
        memcpy(out, p, n);
        out[n] = 0;
        return out;
    }
}

/* iTunes 搜索后台线程：抓 JSON → 解析 → Post 给调用者 */
typedef struct { HWND hwnd; wchar_t kw[2048]; int isRadio; } SearchParam;

static DWORD WINAPI ItunesSearchThread(LPVOID param)
{
    SearchParam *sp = (SearchParam *)param;
    HWND dst = sp->hwnd;
    wchar_t url[2048];
    wchar_t *enc;
    char *json;
    DWORD len;
    SearchResult *res;
    char *p;

    enc = U8ToW(UrlEncode(sp->kw));
    free(sp);
    if (!enc) { PostMessageW(dst, WM_APP_SEARCH_DONE, 0, 0); return 1; }
    swprintf(url, 2048, L"https://itunes.apple.com/search?term=%s&media=podcast&limit=20", enc);
    free(enc);

    json = HttpFetch(url, &len, 0, NULL, NULL);
    if (!json) { PostMessageW(dst, WM_APP_SEARCH_DONE, 0, 0); return 1; }

    res = (SearchResult *)calloc(1, sizeof(SearchResult));
    if (!res) { free(json); PostMessageW(dst, WM_APP_SEARCH_DONE, 0, 0); return 1; }

    /* 遍历 results 数组：按 { ... } 对象边界切，每个对象独立提取三个字段。
     * count 只在成功提取后才自增，不在 for 里无条件自增 */
    p = strstr(json, "\"results\"");
    if (p) p = strchr(p, '[');
    if (p) for (p++; *p && res->count < MAX_SEARCH_RES; ) {
        char *ob, *cb, save;
        int depth;
        char *title, *author, *url2;
        while (*p && *p != '{') p++;
        if (*p != '{') break;
        ob = p++;
        depth = 1;
        while (*p && depth > 0) {
            if (*p == '{') depth++;
            else if (*p == '}') depth--;
            if (depth > 0) p++;
        }
        cb = p;
        save = *cb;
        *cb = 0;
        title = JsonStrVal(ob, "collectionName");
        author = JsonStrVal(ob, "artistName");
        url2 = JsonStrVal(ob, "feedUrl");
        *cb = save;
        p++;
        if (title && url2) {
            res->title[res->count] = title;
            res->author[res->count] = author ? author : strdup("");
            res->feedUrl[res->count] = url2;
            res->count++;
        } else {
            /* 解析失败，释放 JsonStrVal 已分配的 */
            free(title); free(author); free(url2);
        }
    }
    free(json);
    PostMessageW(dst, WM_APP_SEARCH_DONE, 0, (LPARAM)res);
    return 0;
}

/* Radio-Browser 电台搜索后台线程：GET 返回顶层 JSON 数组，
 * 每个电台取 name / url_resolved(空则 url) / country(空则 tags) 三个字段 */
static DWORD WINAPI RadioSearchThread(LPVOID param)
{
    SearchParam *sp = (SearchParam *)param;
    HWND dst = sp->hwnd;
    wchar_t url[2048];
    char *enc, *json;
    DWORD len;
    SearchResult *res;
    char *p;

    enc = UrlEncode(sp->kw);
    free(sp);
    if (!enc) { PostMessageW(dst, WM_APP_SEARCH_DONE, 0, 0); return 1; }
    /* 用 search?name= 查询形式（空格编码成 + 才符合语义；byname 是路径段） */
    swprintf(url, 2048,
        L"https://de1.api.radio-browser.info/json/stations/search?name=%hs"
        L"&limit=30&hidebroken=true&order=clickcount&reverse=true", enc);
    free(enc);

    json = HttpFetch(url, &len, 0, NULL, NULL);
    if (!json) { PostMessageW(dst, WM_APP_SEARCH_DONE, 0, 0); return 1; }

    res = (SearchResult *)calloc(1, sizeof(SearchResult));
    if (!res) { free(json); PostMessageW(dst, WM_APP_SEARCH_DONE, 0, 0); return 1; }

    p = strchr(json, '[');   /* 顶层就是数组，不像 iTunes 有 "results" 前缀 */
    if (p) for (p++; *p && res->count < MAX_SEARCH_RES; ) {
        char *ob, *cb, save;
        int depth;
        char *title, *u1, *u2, *country, *tags;
        while (*p && *p != '{') p++;
        if (*p != '{') break;
        ob = p++;
        depth = 1;
        while (*p && depth > 0) {
            if (*p == '{') depth++;
            else if (*p == '}') depth--;
            if (depth > 0) p++;
        }
        cb = p;
        save = *cb;
        *cb = 0;
        title   = JsonStrVal(ob, "name");
        u1      = JsonStrVal(ob, "url_resolved");
        u2      = JsonStrVal(ob, "url");
        country = JsonStrVal(ob, "country");
        tags    = JsonStrVal(ob, "tags");
        *cb = save;
        p++;
        if (u1 && !u1[0]) { free(u1); u1 = NULL; }
        if (!u1) { u1 = u2; u2 = NULL; }
        free(u2);
        if (country && !country[0]) { free(country); country = NULL; }
        if (!country) { country = tags; tags = NULL; }
        free(tags);
        if (title && u1) {
            res->title[res->count] = title;
            res->author[res->count] = country ? country : strdup("");
            res->feedUrl[res->count] = u1;
            res->count++;
        } else {
            free(title); free(u1); free(country);
        }
    }
    free(json);
    PostMessageW(dst, WM_APP_SEARCH_DONE, 0, (LPARAM)res);
    return 0;
}

static void FreeSearchResult(SearchResult *r)
{
    int i;
    if (!r) return;
    for (i = 0; i < r->count; i++) {
        free(r->title[i]); free(r->author[i]); free(r->feedUrl[i]);
    }
    free(r);
}

/* 搜索 ListView 表头子类化：暗色主题 gap 填黑 + 通过 NM_CUSTOMDRAW 改文字颜色 */
static LRESULT CALLBACK IbHeaderProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    LRESULT lr = CallWindowProcW(g_ibOrigHdrProc, hwnd, msg, wp, lp);
    if (g_darkMode && msg == WM_NOTIFY) {
        NMHDR *nm = (NMHDR *)lp;
        if (nm->code == NM_CUSTOMDRAW) {
            NMCUSTOMDRAW *cd = (NMCUSTOMDRAW *)lp;
            if (cd->dwDrawStage == CDDS_PREPAINT) {
                return CDRF_NOTIFYITEMDRAW;
            } else if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
                SetTextColor(cd->hdc, ThText());
                SetBkColor(cd->hdc, RGB(46, 46, 52));
                return CDRF_NEWFONT;
            }
        }
    }
    if (g_darkMode && msg == WM_PAINT) PaintHeaderGap(hwnd);
    return lr;
}

/* 前向声明 —— 定义在主窗口 PanelProc 附近 */
static void SubclassForFontWheel(HWND w);

/* 输入框底部的确定/取消按钮对（模式 0 与 2 布局相同） */
static void IbOkCancelAt(HWND h, UINT btnStyle, int y)
{
    CreateWindowExW(0, L"BUTTON", tr(TR_OK),
        btnStyle | BS_DEFPUSHBUTTON,
        236, y, 88, 24, h, (HMENU)(INT_PTR)ID_IB_OK, NULL, NULL);
    CreateWindowExW(0, L"BUTTON", tr(TR_CANCEL),
        btnStyle | BS_PUSHBUTTON,
        332, y, 88, 24, h, (HMENU)(INT_PTR)ID_IB_CANCEL, NULL, NULL);
}
static void IbOkCancelButtons(HWND h, UINT btnStyle)
{
    IbOkCancelAt(h, btnStyle, 70);
}

/* 把搜索列表选中项的 feedUrl 填进输入框 */
static void IbFillFromSelected(HWND h)
{
    HWND lv = GetDlgItem(h, ID_IB_LIST);
    int sel = (int)SendMessageW(lv, LVM_GETNEXTITEM, -1, LVNI_SELECTED);
    LVITEMW li;
    if (sel < 0) return;
    ZeroMemory(&li, sizeof(li));
    li.mask = LVIF_PARAM;
    li.iItem = sel;
    if (SendMessageW(lv, LVM_GETITEMW, 0, (LPARAM)&li)) {
        wchar_t *url = (wchar_t *)li.lParam;
        if (url && *url) SetDlgItemTextW(h, ID_IB_EDIT, url);
        if (g_ibMode == 5) {
            /* 电台搜索结果把台名一并带出，添加时直接用，不再自动取名 */
            wchar_t name[256] = {0};
            LVITEMW ti;
            ZeroMemory(&ti, sizeof(ti));
            ti.iSubItem = 0;
            ti.pszText = name;
            ti.cchTextMax = 256;
            if (SendMessageW(lv, LVM_GETITEMTEXTW, (WPARAM)sel, (LPARAM)&ti)) {
                wcsncpy(g_ibName, name, 255);
                g_ibName[255] = 0;
            }
        }
    }
}

static LRESULT CALLBACK InputBoxProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    LRESULT r;
    if (DarkDlgMsg(h, msg, wp, lp, &r)) return r;

    switch (msg) {
    case WM_SIZE: {
        /* 搜索后窗口尺寸变化，重排 ListView + 纵向 + 水平滚动条 */
        HWND lv = GetDlgItem(h, ID_IB_LIST);
        if (lv && IsWindowVisible(lv)) {
            RECT rc;
            GetClientRect(h, &rc);
            int x0 = 12;
            int y0 = 104;
            int w  = rc.right - rc.left - 24;   /* 客户区总宽减去左右各 12px */
            int hgt = rc.bottom - rc.top - 12 - y0;  /* ListView 可用高 */
            int sbw = DSB_W, sbh = DSB_W;
            MoveWindow(lv, x0, y0, w - sbw - 2, hgt - sbh - 2, TRUE);
            if (g_ibSb) MoveWindow(g_ibSb, x0 + w - sbw - 2, y0 + 2, sbw, hgt - sbh - 6, TRUE);
            if (g_ibSbH) MoveWindow(g_ibSbH, x0 + 2, y0 + hgt - sbh - 2, w - sbw - 6, sbh, TRUE);
            if (g_ibSb) SyncScrollBar(g_ibSb);
            if (g_ibSbH) SyncScrollBar(g_ibSbH);
            /* 重排后把按钮提到顶层，防止被 ListView 盖住 */
            {
                HWND b1 = GetDlgItem(h, ID_IB_OPML);
                HWND b2 = GetDlgItem(h, ID_IB_OK);
                HWND b3 = GetDlgItem(h, ID_IB_CANCEL);
                if (b1) SetWindowPos(b1, HWND_TOP, 0,0,0,0, SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE);
                if (b2) SetWindowPos(b2, HWND_TOP, 0,0,0,0, SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE);
                if (b3) SetWindowPos(b3, HWND_TOP, 0,0,0,0, SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE);
            }
        }
        return 0;
    }
    case WM_CREATE: {
        HWND e, lab;
        UINT btnStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP;
        if (g_ibMode == 3) {
            /* 添加电台：流地址在上（默认焦点，最常见的粘贴目标）+ 名称（可空）在下 */
            e = CreateWindowExW(0, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL,
                12, 36, 408, 24, h, (HMENU)(INT_PTR)ID_IB_EDIT, NULL, NULL);
            CreateWindowExW(0, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL,
                12, 92, 408, 24, h, (HMENU)(INT_PTR)ID_IB_EDIT2, NULL, NULL);
            CreateWindowExW(0, L"STATIC", tr(TR_RADIO_URL_LABEL),
                WS_CHILD | WS_VISIBLE | SS_LEFT, 12, 12, 408, 18, h, NULL, NULL, NULL);
            CreateWindowExW(0, L"STATIC", tr(TR_RADIO_NAME_LABEL),
                WS_CHILD | WS_VISIBLE | SS_LEFT, 12, 68, 408, 18, h, NULL, NULL, NULL);
            if (g_darkMode) btnStyle |= BS_OWNERDRAW;
            IbOkCancelAt(h, btnStyle, 126);
            {
                HWND c = GetWindow(h, GW_CHILD);
                while (c) { SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE); c = GetWindow(c, GW_HWNDNEXT); }
            }
            ApplyDarkTitlebar(h, g_darkMode);
            SetFocus(e);
            return 0;
        }
        /* 只用 WS_BORDER，不加 WS_EX_CLIENTEDGE：Win11 会给带 client edge
         * 的编辑框在聚焦时补画一条主题色下划线（亮色下就是输入框底部的
         * 蓝色横条），且与暗色模式的朴素 1px 边框不一致 */
        e = CreateWindowExW(0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER |
            (g_ibMode == 1 ? ES_NUMBER : ES_AUTOHSCROLL),
            12, 36, g_ibMode == 2 ? 364 : 408, 24, h,
            (HMENU)(INT_PTR)ID_IB_EDIT, NULL, NULL);
        if (g_ibMode == 2 && g_ibBuf[0])
            SetWindowTextW(e, g_ibBuf);   /* 预填当前字幕地址 */
        if (g_ibMode == 4 || g_ibMode == 6)
            SetWindowTextW(e, g_ibName);
        lab = CreateWindowExW(0, L"STATIC",
            g_ibMode == 1 ? tr(TR_CUSTOM_LABEL)
                          : (g_ibMode == 2 ? tr(TR_SUB_LABEL)
                                           : (g_ibMode == 4 ? tr(TR_RADIO_RENAME_LABEL)
                                                            : (g_ibMode == 5 ? tr(TR_RADIO_SEARCH_HINT)
                                                                             : (g_ibMode == 6 ? tr(TR_TAB_NAME_LABEL)
                                                                                              : tr(TR_SEARCH_HINT))))),
            WS_CHILD | WS_VISIBLE | SS_LEFT, 12, 12, 408, 18, h, NULL, NULL, NULL);
        if (g_darkMode) btnStyle |= BS_OWNERDRAW;
        if (g_ibMode == 2 || g_ibMode == 4 || g_ibMode == 6) {
            if (g_ibMode == 2) {
                /* 字幕：右侧浏览按钮，文本 "..." 提示可点选本地文件 */
                CreateWindowExW(0, L"BUTTON", L"...",
                    btnStyle | BS_PUSHBUTTON,
                    384, 36, 36, 24, h, (HMENU)(INT_PTR)ID_IB_BROWSE, NULL, NULL);
            }
            IbOkCancelButtons(h, btnStyle);
        } else if (g_ibMode == 0 || g_ibMode == 5) {
            /* 客户区 432px，margin 12px 两边 → 可用 408px
             * 左侧导入按钮（订阅=OPML / 电台=m3u），确定/取消靠右成对 */
            CreateWindowExW(0, L"BUTTON", tr(g_ibMode == 0 ? TR_IB_OPML : TR_IB_M3U),
                btnStyle | BS_PUSHBUTTON,
                12, 70, 160, 24, h, (HMENU)(INT_PTR)ID_IB_OPML, NULL, NULL);
            IbOkCancelButtons(h, btnStyle);
            /* ListView：两列标题+作者；初始隐藏，仅在真正搜索后显示；
             * 原生滚动条由 PanelProc 的 WM_NCCALCSIZE 并回客户区，
             * 自绘 DSB 覆盖（与主界面 g_listEp 同一套） */
            {
                HWND lv, hdr;
                lv = CreateWindowExW(0, WC_LISTVIEWW, NULL,
                    WS_CHILD | LVS_REPORT | LVS_SHOWSELALWAYS,
                    12, 104, 408 - DSB_W - 2, 204, h,
                    (HMENU)(INT_PTR)ID_IB_LIST, NULL, NULL);
                g_ibList = lv;
                {
                    LVCOLUMNW col;
                    ZeroMemory(&col, sizeof(col));
                    col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM | LVCF_FMT;
                    col.fmt = LVCFMT_LEFT | (g_darkMode ? HDF_OWNERDRAW : 0);
                    col.cx = 260; col.iSubItem = 0;
                    col.pszText = (wchar_t *)tr(TR_COL_TITLE);
                    SendMessageW(lv, LVM_INSERTCOLUMNW, 0, (LPARAM)&col);
                    col.cx = 140; col.iSubItem = 1;
                    col.pszText = (wchar_t *)tr(g_ibMode == 5 ? TR_COL_COUNTRY : TR_F_AUTHOR);
                    SendMessageW(lv, LVM_INSERTCOLUMNW, 1, (LPARAM)&col);
                }
                ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
                /* 搜索结果列表也用应用字体，和标签/按钮/编辑框保持一致 */
                SendMessageW(lv, WM_SETFONT, (WPARAM)g_font, TRUE);
                /* 条目颜色 */
                SendMessageW(lv, LVM_SETBKCOLOR, 0, (LPARAM)ThPanel());
                SendMessageW(lv, LVM_SETTEXTBKCOLOR, 0, (LPARAM)ThPanel());
                SendMessageW(lv, LVM_SETTEXTCOLOR, 0, (LPARAM)ThText());
                /* 给 ListView 挂 PanelProc：WM_NCCALCSIZE 抑制原生滚动条，
                 * WM_VSCROLL/WM_MOUSEWHEEL 同步 DSB。主界面 g_listEp 同一套。 */
                SubclassForFontWheel(lv);
                /* 表头：暗色下用 HDF_OWNERDRAW + WM_DRAWITEM（DrawHeaderItem）；
                 * IbHeaderProc 仅负责最后一列右侧空白区的暗色填充。
                 * 用 HDM_SETITEMW 显式打 HDF_OWNERDRAW（与主列表 ApplyHeaderTheme 同口径，
                 * 经 LVCFMT 透传在部分 comctl32 版本上不可靠） */
                hdr = (HWND)SendMessageW(lv, LVM_GETHEADER, 0, 0);
                if (hdr) {
                    HeaderSetOwnerDraw(hdr, 2, g_darkMode);
                    if (!g_ibOrigHdrProc)
                        g_ibOrigHdrProc = (WNDPROC)SetWindowLongPtrW(hdr, GWLP_WNDPROC, (LONG_PTR)IbHeaderProc);
                    SendMessageW(hdr, WM_SETFONT, (WPARAM)g_font, TRUE);
                }
                /* 自绘纵向滚动条，贴 ListView 右边；初始隐藏，搜索后由 SyncScrollBar 决定显隐 */
                g_ibSb = CreateDarkScrollBar(h, lv, 1, 0, ID_IB_SB);
                if (g_ibSb) {
                    MoveWindow(g_ibSb, 12 + 408 - DSB_W - 2, 104 + 2, DSB_W, 204 - 4, TRUE);
                    ShowWindow(g_ibSb, SW_HIDE);
                }
                /* 自绘水平滚动条，初始隐藏，搜索后 ShowWindow */
                g_ibSbH = CreateDarkScrollBar(h, lv, 1, 1, ID_IB_SBH);
                if (g_ibSbH) {
                    MoveWindow(g_ibSbH, 12 + 2, 104 + 204 - 12 - DSB_W, 408 - DSB_W - 4, DSB_W, TRUE);
                    ShowWindow(g_ibSbH, SW_HIDE);
                }
                /* 悬停提示：显示标题/作者/订阅地址 */
                {
                    TOOLINFOW ti;
                    g_ibTip = CreateWindowExW(0, TOOLTIPS_CLASSW, NULL,
                        WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                        0, 0, 0, 0, h, NULL, GetModuleHandleW(NULL), NULL);
                    if (g_ibTip) {
                        if (g_font) SendMessageW(g_ibTip, WM_SETFONT, (WPARAM)g_font, TRUE);
                        SendMessageW(g_ibTip, TTM_SETMAXTIPWIDTH, 0, 400);
                        ThemeTipSubclass(g_ibTip);
                        ZeroMemory(&ti, sizeof(ti));
                        ti.cbSize = sizeof(ti);
                        ti.uFlags = TTF_TRACK;
                        ti.hwnd = lv;
                        ti.uId = (UINT_PTR)lv;
                        ti.lpszText = L"";
                        SendMessageW(g_ibTip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
                    }
                }
            }
            /* 创建顺序：按钮先→ListView后。把按钮 Z-order 提到 ListView 前面，
             * 否则 ListView 显示后会盖住按钮行 */
            {
                HWND b1 = GetDlgItem(h, ID_IB_OPML);
                HWND b2 = GetDlgItem(h, ID_IB_OK);
                HWND b3 = GetDlgItem(h, ID_IB_CANCEL);
                if (b1) SetWindowPos(b1, HWND_TOP, 0,0,0,0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                if (b2) SetWindowPos(b2, HWND_TOP, 0,0,0,0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                if (b3) SetWindowPos(b3, HWND_TOP, 0,0,0,0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        } else {
            CreateWindowExW(0, L"BUTTON", tr(TR_OK),
                btnStyle | BS_DEFPUSHBUTTON,
                276, 74, 72, 26, h, (HMENU)(INT_PTR)ID_IB_OK, NULL, NULL);
            CreateWindowExW(0, L"BUTTON", tr(TR_CANCEL),
                btnStyle | BS_PUSHBUTTON,
                348, 74, 72, 26, h, (HMENU)(INT_PTR)ID_IB_CANCEL, NULL, NULL);
        }
        /* 弹窗里的按钮必须显式设字体：不设时亮色用系统主题按钮字体，
         * 暗色自绘回落到 DEFAULT_GUI_FONT（中文系统是宋体 9pt），
         * 两种模式字号、字形都不同，看着像两套 UI */
        {
            static const int kBtnIds[] = { ID_IB_OPML, ID_IB_OK, ID_IB_CANCEL };
            int bi;
            for (bi = 0; bi < 3; bi++) {
                HWND b = GetDlgItem(h, kBtnIds[bi]);
                if (b) SendMessageW(b, WM_SETFONT, (WPARAM)g_font, TRUE);
            }
        }
        SendMessageW(e, WM_SETFONT, (WPARAM)g_font, TRUE);
        SendMessageW(lab, WM_SETFONT, (WPARAM)g_font, TRUE);
        ApplyDarkTitlebar(h, g_darkMode);
        SetFocus(e);
        return 0;
    }
    case WM_CHAR:
        /* 自注册窗口类不是 DialogBox，DefaultButton 不会自动处理 VK_RETURN，手动转 */
        if (wp == VK_RETURN) {
            SendMessageW(h, WM_COMMAND, MAKEWPARAM(ID_IB_OK, BN_CLICKED), 0);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    case WM_COMMAND:
        if (HIWORD(wp) == BN_CLICKED && LOWORD(wp) == ID_IB_CANCEL) {
            g_ibResult = 0;
            DestroyWindow(h);
        } else if (HIWORD(wp) == BN_CLICKED && LOWORD(wp) == ID_IB_OPML) {
            if (g_ibMode == 5) DoM3uPickImport(h);
            else DoOpmlPickImport(h);
        } else if (HIWORD(wp) == BN_CLICKED && LOWORD(wp) == ID_IB_BROWSE) {
            /* 选本地字幕文件，把路径填进输入框；确定时再按文件导入 */
            static const wchar_t *FILTER =
                L"Subtitles (*.vtt;*.srt)\0*.vtt;*.srt\0All Files (*.*)\0*.*\0";
            wchar_t path[MAX_PATH];
            if (FileDlg(h, 0, tr(TR_CTX_IMPORT_SUB), FILTER, NULL, path, MAX_PATH))
                SetDlgItemTextW(h, ID_IB_EDIT, path);
        } else if (HIWORD(wp) == BN_CLICKED && LOWORD(wp) == ID_IB_OK) {
            wchar_t raw[2048];
            wchar_t *s, *e;
            GetDlgItemTextW(h, ID_IB_EDIT, raw, 2048);
            s = raw;
            while (*s == L' ' || *s == L'\t') s++;
            e = s + wcslen(s);
            while (e > s && (e[-1] == L' ' || e[-1] == L'\t' ||
                             e[-1] == L'\r' || e[-1] == L'\n')) *--e = 0;

            if (g_ibMode == 3) {
                wchar_t name[256];
                GetDlgItemTextW(h, ID_IB_EDIT2, name, 256);
                if (wcsncmp(s, L"http://", 7) != 0 && wcsncmp(s, L"https://", 8) != 0) {
                    MessageBoxTh(h, tr(TR_RADIO_BAD_URL), L"LiteTune", MB_ICONWARNING);
                    return 0;
                }
                if (RadioFindByUrl(s) >= 0) {
                    MessageBoxTh(h, tr(TR_RADIO_DUP), L"LiteTune", MB_ICONINFORMATION);
                    return 0;
                }
                if (g_radioCount >= MAX_RADIOS) {
                    MessageBoxTh(h, tr(TR_RADIO_MAX), L"LiteTune", MB_ICONWARNING);
                    return 0;
                }
                wcsncpy(g_ibName, name, 255);
                g_ibName[255] = 0;
                wcsncpy(g_ibBuf, s, 2047);
                g_ibBuf[2047] = 0;
                g_ibResult = 1;
                DestroyWindow(h);
                return 0;
            }
            if (g_ibMode == 4 || g_ibMode == 6) {
                wcsncpy(g_ibName, s, 255);
                g_ibName[255] = 0;
                g_ibResult = 1;
                DestroyWindow(h);
                return 0;
            }
            if (g_ibMode == 5) {
                if (!wcsstr(s, L"://")) {
                    /* 关键词：Radio-Browser 搜索，复用订阅搜索的列表 UI */
                    HWND lb = GetDlgItem(h, ID_IB_LIST);
                    SendMessageW(lb, LVM_DELETEALLITEMS, 0, 0);
                    ShowWindow(lb, SW_SHOW);
                    { RECT rc; GetWindowRect(h, &rc);
                      MoveWindow(h, rc.left, rc.top,
                                 432 + g_ibBorderDeltaX, 356 + g_ibBorderDeltaY, TRUE); }
                    if (g_ibSb) SyncScrollBar(g_ibSb);
                    if (g_ibSbH) SyncScrollBar(g_ibSbH);
                    {
                        SearchParam *sp = (SearchParam *)malloc(sizeof(SearchParam));
                        if (sp) {
                            sp->hwnd = h;
                            sp->isRadio = 1;
                            wcsncpy(sp->kw, s, 2047);
                            sp->kw[2047] = 0;
                            CreateThread(NULL, 0, RadioSearchThread, sp, 0, NULL);
                        }
                    }
                    return 0;
                }
                /* 直接粘流地址：校验后添加 */
                if (wcsncmp(s, L"http://", 7) != 0 && wcsncmp(s, L"https://", 8) != 0) {
                    MessageBoxTh(h, tr(TR_RADIO_BAD_URL), L"LiteTune", MB_ICONWARNING);
                    return 0;
                }
                if (RadioFindByUrl(s) >= 0) {
                    MessageBoxTh(h, tr(TR_RADIO_DUP), L"LiteTune", MB_ICONINFORMATION);
                    return 0;
                }
                if (g_radioCount >= MAX_RADIOS) {
                    MessageBoxTh(h, tr(TR_RADIO_MAX), L"LiteTune", MB_ICONWARNING);
                    return 0;
                }
                wcsncpy(g_ibBuf, s, 2047);
                g_ibBuf[2047] = 0;
                g_ibResult = 1;
                DestroyWindow(h);
                return 0;
            }

            if (g_ibMode == 2) {
                /* 字幕：留空=清除覆盖；非空须是 http(s) 地址或存在的本地文件 */
                if (s[0] && wcsncmp(s, L"http://", 7) != 0 &&
                    wcsncmp(s, L"https://", 8) != 0) {
                    DWORD fa = GetFileAttributesW(s);
                    if (fa == INVALID_FILE_ATTRIBUTES || (fa & FILE_ATTRIBUTE_DIRECTORY)) {
                        MessageBoxTh(h, tr(TR_SUB_BAD), L"LiteTune", MB_ICONWARNING);
                        return 0;
                    }
                }
                wcsncpy(g_ibBuf, s, 2047);
                g_ibBuf[2047] = 0;
                g_ibResult = 1;
                DestroyWindow(h);
                return 0;
            }

            if (g_ibMode == 1) {
                int mins = _wtoi(s);
                if (mins < 1 || mins > 600) {
                    MessageBoxTh(h, tr(TR_CUSTOM_BAD), L"LiteTune", MB_ICONWARNING);
                    return 0;
                }
                wcsncpy(g_ibBuf, s, 2047);
                g_ibBuf[2047] = 0;
                g_ibResult = 1;
                DestroyWindow(h);
                return 0;
            }

            if (!wcsstr(s, L"://")) {
                /* 无协议头：关键词 → iTunes 搜索（而不是报 URL 错） */
                HWND lb = GetDlgItem(h, ID_IB_LIST);
                SendMessageW(lb, LVM_DELETEALLITEMS, 0, 0);
                ShowWindow(lb, SW_SHOW);
                { RECT rc; GetWindowRect(h, &rc);
                  MoveWindow(h, rc.left, rc.top,
                             432 + g_ibBorderDeltaX, 356 + g_ibBorderDeltaY, TRUE); }
                /* 结果回来前列表为空，先让 SyncScrollBar 隐藏空轨道；
                 * WM_APP_SEARCH_DONE 里会根据实际条目数再决定显隐 */
                if (g_ibSb) SyncScrollBar(g_ibSb);
                if (g_ibSbH) SyncScrollBar(g_ibSbH);
                {
                    SearchParam *sp = (SearchParam *)malloc(sizeof(SearchParam));
                    if (sp) {
                        sp->hwnd = h;
                        sp->isRadio = 0;
                        wcsncpy(sp->kw, s, 2047);
                        sp->kw[2047] = 0;
                        CreateThread(NULL, 0, ItunesSearchThread, sp, 0, NULL);
                    }
                }
                return 0;
            }
            /* 有协议头：直接添加 RSS */
            {
                char *u8 = WToU8(s);
                if (u8) {
                    if (FeedUrlDup(u8)) {
                        free(u8);
                        MessageBoxTh(h, tr(TR_DUP_FEED), L"LiteTune", MB_ICONINFORMATION);
                        return 0;
                    }
                    free(u8);
                }
            }
            if (g_feedUrlCount >= MAX_PODCASTS) {
                MessageBoxTh(h, tr(TR_MAX_FEEDS), L"LiteTune", MB_ICONWARNING);
                return 0;
            }
            wcsncpy(g_ibBuf, s, 2047);
            g_ibBuf[2047] = 0;
            g_ibResult = 1;
            DestroyWindow(h);
        }
        return 0;
    case WM_APP_SEARCH_DONE: {
        HWND lb = GetDlgItem(h, ID_IB_LIST);
        SearchResult *res = (SearchResult *)lp;
        if (!lb) { FreeSearchResult(res); return 0; }
        SendMessageW(lb, WM_SETREDRAW, FALSE, 0);
        SendMessageW(lb, LVM_DELETEALLITEMS, 0, 0);
        if (!res) {
            /* 搜索失败，不往 ListView 填东西 */
        } else if (res->count == 0) {
            /* 搜索无结果 */
        } else {
            int i;
            for (i = 0; i < res->count; i++) {
                wchar_t *tw = U8ToW(res->title[i]);
                wchar_t *aw = U8ToW(res->author[i]);
                wchar_t *fu = U8ToW(res->feedUrl[i]);
                LVITEMW li;
                int idx;
                ZeroMemory(&li, sizeof(li));
                li.mask = LVIF_TEXT | LVIF_PARAM;
                li.pszText = tw;
                li.iItem = i;
                li.lParam = (LPARAM)fu;   /* lParam 直接存 feedUrl 宽串指针 */
                idx = (int)SendMessageW(lb, LVM_INSERTITEMW, 0, (LPARAM)&li);
                if (idx >= 0 && aw && aw[0]) {
                    li.mask = LVIF_TEXT;
                    li.iItem = idx;
                    li.iSubItem = 1;
                    li.pszText = aw;
                    SendMessageW(lb, LVM_SETITEMW, 0, (LPARAM)&li);
                }
                free(tw); free(aw);
                /* fu 不 free，由 ListView 持有，WM_DESTROY 统一清理 */
            }
        }
        SendMessageW(lb, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(lb, NULL, TRUE);
        if (g_ibSb) SyncScrollBar(g_ibSb);
        if (g_ibSbH) SyncScrollBar(g_ibSbH);
        FreeSearchResult(res);
        return 0;
    }
    case WM_DRAWITEM: {
        /* 兜底：若表头的 WM_DRAWITEM 被 ListView 转发到对话框，也走自绘深色表头 */
        DRAWITEMSTRUCT *di = (DRAWITEMSTRUCT *)lp;
        if (g_darkMode && di->CtlType == ODT_HEADER &&
            GetParent(di->hwndItem) == GetDlgItem(h, ID_IB_LIST))
            return DrawHeaderItem(di) ? TRUE : FALSE;
        break;
    }
    case WM_NOTIFY: {
        NMHDR *nm = (NMHDR *)lp;
        if (nm->idFrom == ID_IB_LIST) {
            if (nm->code == LVN_ITEMCHANGED) {
                /* 选中搜索结果：把 feedUrl 自动填进输入框 */
                IbFillFromSelected(h);
                if (g_ibSb) SyncScrollBar(g_ibSb);
            } else if (nm->code == LVN_ITEMACTIVATE) {
                /* 双击/回车：取 feedUrl 直接添加 */
                IbFillFromSelected(h);
                SendMessageW(h, WM_COMMAND, MAKEWPARAM(ID_IB_OK, BN_CLICKED), 0);
            }
        }
        return 0;
    }
    case WM_CLOSE:
        g_ibResult = 0;
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: {
        /* 清理 ListView lParam 里的 feedUrl 宽串指针 */
        HWND lb = GetDlgItem(h, ID_IB_LIST);
        if (lb) {
            int n = (int)SendMessageW(lb, LVM_GETITEMCOUNT, 0, 0);
            int i;
            for (i = 0; i < n; i++) {
                LVITEMW li;
                ZeroMemory(&li, sizeof(li));
                li.mask = LVIF_PARAM;
                li.iItem = i;
                if (SendMessageW(lb, LVM_GETITEMW, 0, (LPARAM)&li))
                    free((wchar_t *)li.lParam);
            }
        }
        g_ibSb = NULL;
        g_ibSbH = NULL;
        g_ibList = NULL;
        g_ibTip = NULL;
        g_ibOrigHdrProc = NULL;   /* 表头随窗口销毁，原 proc 指针失效 */
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* 模态输入框：title 为窗口标题，mode 0=订阅 URL 1=分钟数。
 * 确认返回 1（结果在 g_ibBuf），取消返回 0 */
static int AskInputBox(const wchar_t *title, int mode)
{
    static const wchar_t *IB_CLASS = L"LpInputBox";
    HWND d;

    RegDlgClass(IB_CLASS, InputBoxProc);

    g_ibMode = mode;
    g_ibResult = 0;
    if (mode != 2 && mode != 4) g_ibBuf[0] = 0;   /* 2/4 由调用方预填当前值 */
    if (mode == 3 || mode == 5) g_ibName[0] = 0;
    /* 按目标客户区 432x112 反算含边框标题栏的外尺寸（四边留出间距） */
    {
        RECT wr = { 0, 0, 432, mode == 3 ? 160 : 112 };
        AdjustWindowRectEx(&wr, WS_POPUP | WS_CAPTION | WS_SYSMENU,
                           FALSE, WS_EX_DLGMODALFRAME);
        g_ibBorderDeltaX = (wr.right - wr.left) - 432;   /* 外宽 - 客户区宽 */
        g_ibBorderDeltaY = (wr.bottom - wr.top) - (mode == 3 ? 160 : 112);   /* 外高 - 客户区高 */
        d = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, IB_CLASS,
            title,
            WS_POPUP | WS_CAPTION | WS_SYSMENU,
            0, 0, wr.right - wr.left, wr.bottom - wr.top,
            g_hwnd, NULL, GetModuleHandleW(NULL), NULL);
    }
    if (!d) return 0;

    /* 焦点由 WM_CREATE 里的 SetFocus(编辑框) 负责 */
    CenterDlg(d);
    RunModalDlg(d, NULL, 1);
    /* mode=2（字幕地址）允许空输入（留空 = 清除覆盖）；
     * 其他 mode 必须非空（订阅 URL、定时分钟数都不能空） */
    return g_ibResult && (g_ibMode == 2 || g_ibMode == 4 || g_ibMode == 6 ||
                          g_ibBuf[0]);
}

/* 弹出输入框；确认后追加订阅并自动刷新 */
static void AskAddFeed(void)
{
    if (AskInputBox(tr(TR_INPUT_TITLE), 0)) {
        char *u8 = WToU8(g_ibBuf);
        if (u8) {
            AddFeedUrl(u8);        /* ini 只在退出时统一写，运行中全部走内存 */
            AddSingleFeed(u8);     /* 只加载新增的这一条，不刷新全部 */
            free(u8);
        }
    }
}

/* 搜索电台：仿订阅搜索，输入名称搜出结果列表；也可直接粘流地址。
 * 选中结果时台名随 URL 一起带出，添加后无需再自动取名 */
static void AskSearchRadio(void)
{
    int idx;
    if (!AskInputBox(tr(TR_RADIO_SEARCH_TITLE), 5)) return;
    idx = AddRadio(g_ibName, g_ibBuf);
    if (idx < 0) return;
    /* 正在某个分类里加台：顺手归入该分类，否则它在当前视图里“消失” */
    if (g_activeTab == 1 && g_curRTab > 0 && g_curRTab <= g_rtabCount)
        TabAssignOne(1, idx, g_rtabs[g_curRTab - 1].hash);
    g_radioSel = idx;
    FillRadioList();
    /* 直接粘地址（没有台名）时后台问 icy-name */
    if (g_radios[idx].autoName) RadioAutoNameStart(g_radios[idx].url);
}

/* 修改电台名称（不影响地址、历史与播放状态） */
static void AskRenameRadio(int idx)
{
    if (idx < 0 || idx >= g_radioCount) return;
    wcsncpy(g_ibName, g_radios[idx].name, 255);
    g_ibName[255] = 0;
    wcsncpy(g_ibBuf, g_radios[idx].name, 2047);
    g_ibBuf[2047] = 0;
    if (!AskInputBox(tr(TR_RADIO_RENAME_TITLE), 4)) return;
    if (!g_ibName[0]) return;
    wcsncpy(g_radios[idx].name, g_ibName, 127);
    g_radios[idx].name[127] = 0;
    g_radios[idx].autoName = 0;   /* 用户改过名，不再被 icy-name 覆盖 */
    {
        int row = RowOfRadio(idx);
        if (row >= 0) {
            SendMessageW(g_listPod, LB_DELETESTRING, (WPARAM)row, 0);
            SendMessageW(g_listPod, LB_INSERTSTRING, (WPARAM)row, (LPARAM)g_radios[idx].name);
            LbSelectOne(g_listPod, row);
        }
    }
    ShowRadioDetail(idx);
    InvalidateRect(g_listPod, NULL, TRUE);
}

/* 自定义分钟数定时关机 */
static void SetShutdownTimer(int minutes);   /* 定义在设置菜单段 */
static void AskCustomShutdown(void)
{
    if (AskInputBox(tr(TR_CUSTOM_TITLE), 1))
        SetShutdownTimer(_wtoi(g_ibBuf));
}

/* 把本地字幕存成 播客_剧集_<hash>.<ext>（与音频同名，仅扩展名不同），失败返回 0 */
static int SaveLocalSub(const Podcast *p, const Episode *e, const wchar_t *srcPath)
{
    char *data;
    DWORD len = 0;
    unsigned int h;
    const wchar_t *slash, *dot;
    wchar_t ext[8], dir[MAX_PATH], base[MAX_PATH], dstPath[MAX_PATH];
    FILE *f;

    data = ReadFileAll(srcPath, &len);
    if (!data || len == 0) {
        MessageBoxTh(g_hwnd, L"无法读取字幕文件", L"LiteTune", MB_OK | MB_ICONERROR);
        free(data);
        return 0;
    }
    if (!e->url) { free(data); return 0; }
    h = CacheUrlHash(e->url);

    /* 取源文件扩展名（只认 .vtt/.srt，其余默认 .vtt） */
    slash = wcsrchr(srcPath, L'\\');
    if (!slash) slash = srcPath;
    dot = wcsrchr(slash, L'.');
    if (dot && (wcscmp(dot, L".vtt") == 0 || wcscmp(dot, L".srt") == 0)) {
        wcsncpy(ext, dot, 7);
        ext[7] = 0;
    } else {
        wcscpy(ext, L".vtt");
    }

    PodcastAudioDir(dir, MAX_PATH);   /* 手动导入的字幕也放进 podcasts\，与音频同目录 */
    CacheNameBase(dir, p->title, e->title, h, base, MAX_PATH);
    swprintf(dstPath, MAX_PATH, L"%s%s", base, ext);
    CreateDirectoryW(dir, NULL);
    CacheSubDelete(h);   /* 换扩展名时先清旧文件，避免查找先命中旧 .vtt */
    f = _wfopen(dstPath, L"wb");
    if (!f) {
        MessageBoxTh(g_hwnd, L"缓存目录不可写", L"LiteTune", MB_OK | MB_ICONERROR);
        free(data);
        return 0;
    }
    fwrite(data, 1, len, f);
    fclose(f);
    free(data);
    return 1;
}

/* 把本地字幕文件复制进缓存并立即生效（菜单导入 / 拖放共用）。
 * 同时清掉网络地址覆盖，保证本地同名文件优先。 */
static void BindLocalSub(int podIdx, int epIdx, const wchar_t *srcPath)
{
    Podcast *p = NULL;
    Episode *e;
    char *u8;
    unsigned int h;

    e = ResolveSubEpisode(podIdx, epIdx, &p);
    if (!e) return;
    if (!SaveLocalSub(p, e, srcPath)) return;

    u8 = WToU8(e->url);
    if (u8) {
        h = LastEpHash(u8);
        free(u8);
        if (h) {
            /* 本地导入后：SubOv 标记 "local"（让 LoadTranscript 忽略 RSS 原始，
             * 让 CacheSubFind 命中本地文件即可）。
             * SaveLocalSub 内部已先删旧字幕缓存（幂等）再写新的 */
            SubOvSet(h, "local");
        }
    }
    SetStatusTemp(tr(TR_SUB_SAVED));

    /* 正在播别的集时只保存，等真正播这一集再生效 */
    if (SubFollowsEpisode(e->url)) {
        free(g_subTransUrl);
        g_subTransUrl = NULL;
        LoadTranscript(e->url, p->title, e->title, e->transcriptUrl);
        SubRefreshUI();
    }
}

/* 导入字幕：对话框预填明确区分四种覆盖状态，提交分支清晰。
 *
 * SubOv 四种状态 → 输入框预填:
 *   NULL        (无覆盖)   → 空（默认用 RSS 原始 transcriptUrl）
 *   ""          (显式空)   → 空（不管 RSS，都不加载字幕）
 *   "local"     (本地导入) → 显示缓存中的文件名（让用户看得见"有本地字幕"）
 *   http…       (网络地址) → 显示 URL
 *
 * 用户留空 OK 的语义：
 *   原来 NULL  → 啥都不做（用户没改，别瞎改配置）
 *   原来有覆盖 → 移除覆盖 + 删本地缓存（恢复 RSS 默认）
 *
 * 用户填 URL → SubOvSet + 删旧本地；填本地路径 → BindLocalSub */
static void ImportSubtitle(int podIdx, int epIdx)
{
    Podcast *p = NULL;
    Episode *e;
    unsigned int h;   /* SubOv 用：LastEpHash(e->url as UTF-8) */
    unsigned int ah;  /* 字幕缓存用：CacheUrlHash(e->url) */
    char *u8;
    const char *ov;
    int isUrl;

    e = ResolveSubEpisode(podIdx, epIdx, &p);
    if (!e) return;

    /* 两种不同哈希：SubOv（配置里"URL 覆盖表"）用 LastEpHash；
     * 字幕缓存文件用 CacheUrlHash（和音频同主名的哈希）。
     * 后者是字幕实际落盘的查找依据 */
    u8 = WToU8(e->url);
    if (!u8) return;
    h = LastEpHash(u8);
    ah = CacheUrlHash(e->url);
    free(u8);
    if (h == 0) return;

    /* 预填：让用户一眼看出当前字幕状态 */
    ov = SubOvFind(h);
    g_ibBuf[0] = 0;
    if (ov && strcmp(ov, "local") == 0) {
        /* 本地导入 → 显示缓存里的文件名（不是源路径，是当前生效的那个） */
        wchar_t found[MAX_PATH], *fn;
        if (CacheSubFind(ah, found, MAX_PATH)) {
            fn = wcsrchr(found, L'\\');
            fn = fn ? fn + 1 : found;
            wcsncpy(g_ibBuf, fn, 2047);
            g_ibBuf[2047] = 0;
        }
    } else if (ov && ov[0]) {
        /* 网络 URL → 直接显示 */
        wchar_t *w = U8ToW(ov);
        if (w) { wcsncpy(g_ibBuf, w, 2047); g_ibBuf[2047] = 0; free(w); }
    }
    /* ov==NULL 或 ov=="" → 输入框空（默认状态或显式清除状态） */

    if (!AskInputBox(tr(TR_SUB_TITLE), 2)) return;   /* Cancel 不做改动 */

    isUrl = (wcsncmp(g_ibBuf, L"http://", 7) == 0 ||
             wcsncmp(g_ibBuf, L"https://", 8) == 0);

    if (g_ibBuf[0] == 0) {
        /* 留空 OK：只有原来有覆盖才清除。
         * 原来 NULL（无覆盖）时啥都不做——用户看到空框直接 OK 不应该改配置 */
        if (ov == NULL) return;
        SubOvRemove(h);
        CacheSubDelete(ah);
        SetStatusTemp(tr(TR_SUB_SAVED));
    } else if (!isUrl) {
        /* 本地文件路径 → BindLocalSub（内部做 SubOvSet("local") + 删旧缓存 + SaveLocalSub） */
        BindLocalSub(podIdx, epIdx, g_ibBuf);
        return;   /* BindLocalSub 已经处理重载 */
    } else {
        /* 网络 URL → 写覆盖 + 删本地缓存 */
        u8 = WToU8(g_ibBuf);
        if (!u8) return;
        SubOvSet(h, u8);
        free(u8);
        CacheSubDelete(ah);   /* 旧本地字幕一并清掉，否则同名文件会继续优先于新地址 */
        SetStatusTemp(tr(TR_SUB_SAVED));
    }

    /* 走到这里：清除了覆盖（留空 OK 且原来有覆盖）或写了新 URL —— 都需要重载。
     * BindLocalSub 已提前 return，不会走过来 */
    if (SubFollowsEpisode(e->url)) {
        free(g_subTransUrl);
        g_subTransUrl = NULL;
        ov = SubOvFind(h);
        LoadTranscript(e->url, p->title, e->title,
                       (ov && ov[0] && strcmp(ov, "local") != 0) ? ov : e->transcriptUrl);
        SubRefreshUI();
    }
}

/* ================= 播客列表拖拽调序（普通模式按住整行拖动） =================
 * 同剧集拖拽多选：不用 SetCapture，定时器轮询 + GetAsyncKeyState 检测松开。
 * 移动超过阈值才进入拖拽（避免误点搬动条目）；拖动中实时搬家，
 * 复用 MovePodcast（g_feedUrls/g_curPod/g_playPod 同步）。 */
#define POD_DRAG_TIMER  0x4456
#define POD_DRAG_THRESH 8       /* 垂直位移阈值(px)，超过才算拖拽 */
static int  g_podDragOn = 0;      /* 按下且命中真实播客行（待判定） */
static int  g_podDragStarted = 0; /* 超过阈值，正式进入拖拽 */
static int  g_podDragIdx = -1;    /* 被拖行当前下标 */
static int  g_podDragCount = 0;   /* 按下时的条目数（中途重建列表则中止） */
static int  g_podDragRadio = 0;   /* 1=拖的是电台，0=播客 */
static POINT g_podDragDown;       /* 按下时光标（屏幕坐标） */
static int  g_podDragSelN = 0;    /* 按下时的选中条数（1=单选，拖完清掉误选的行） */
static int  g_podDragSelPods[MAX_PODCASTS];  /* 按下时选中的播客下标（拖拽期间列表框会自己改选区） */
static int  g_podEdgeAcc = 0;     /* 拖拽滚边缘的累加器（1/100 行） */
static int  g_podSelFix = 0;      /* 1=按下后要把多选恢复回来（列表框按下会收成单选） */
static int  g_chipMenuOpen = 0;   /* chip 右键菜单弹着：期间不要对齐滚动，否则条子会错位 */

/* ================= 滑块滚轮修正 ================= */
/* trackbar 默认滚轮方向是反的（向上滚反而减小），子类化后自己处理 */

/* 进度条拖动状态：按下时按整条轨道定位一次，拖动中只更新位置与时间标签，
 * 松手时才提交一次 seek（避免拖一次连续 seek 卡顿） */
static int g_seekDrag = 0;
static int g_seekDownPm = -1;

/* 音量条换算：整条轨道 0..100（无把手，与自绘填充同一几何） */
static void SetVolFromClientX(HWND h, int x)
{
    RECT ch;
    int left, right, v;
    SendMessageW(h, TBM_GETCHANNELRECT, 0, (LPARAM)&ch);
    left = ch.left;
    right = ch.right;
    if (right <= left) return;
    if (x <= left) v = 0;
    else if (x >= right) v = 100;
    else v = (int)(((long long)(x - left) * 100 + (right - left) / 2) / (right - left));
    if (v != g_volume) SetVolumeValue(v);
}

/* 进度条换算：整条轨道 0..1000（与蓝色缓冲段同一几何，去把手后不再留半宽内缩） */
static int SeekPosFromClientX(HWND h, int x)
{
    RECT ch;
    int left, right, v;
    SendMessageW(h, TBM_GETCHANNELRECT, 0, (LPARAM)&ch);
    left = ch.left;
    right = ch.right;
    if (right <= left) return (int)SendMessageW(h, TBM_GETPOS, 0, 0);
    if (x <= left) v = 0;
    else if (x >= right) v = 1000;
    else v = (int)(((long long)(x - left) * 1000 + (right - left) / 2) / (right - left));
    return v;
}

/* 拖动进度条时同步时间标签（总时长未知就只更新位置标签） */
static void SeekDragLabel(int pm)
{
    if (g_dur100ns > 0)
        ShowTimeLabel((int)(g_dur100ns / 10000000 * pm / 1000),
                      (int)(g_dur100ns / 10000000));
}

static LRESULT CALLBACK SliderProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    WNDPROC old = (hwnd == g_sldSeek) ? g_oldSeekProc : g_oldVolProc;
    /* 暗色拖动窗口时，擦背景会被单独呈现成一帧空屏，再画内容 → “消失又出现”。
     * 这里直接吞掉 WM_ERASEBKGND：滑块整条自绘（CDRF_SKIPDEFAULT 覆盖全区域），
     * 内容在 WM_PAINT 里一次画完，不再有空帧 */
    if (msg == WM_ERASEBKGND) return 1;
    /* 音量条没有把手：点击与拖动都自己按整条轨道换算，不和原生 trackbar
     * （按把手行程换算）纠缠，蓝条末端就正好落在鼠标处 */
    if (hwnd == g_sldVol && msg == WM_LBUTTONDOWN) {
        SetCapture(hwnd);
        SetVolFromClientX(hwnd, GET_X_LPARAM(lp));
        return 0;
    }
    if (hwnd == g_sldVol && msg == WM_MOUSEMOVE && GetCapture() == hwnd) {
        SetVolFromClientX(hwnd, GET_X_LPARAM(lp));
        return 0;
    }
    if (hwnd == g_sldVol && msg == WM_LBUTTONUP) {
        if (GetCapture() == hwnd) ReleaseCapture();
        return 0;
    }
    /* 进度条没有把手：点击与拖动都自己按整条轨道换算（原生只做翻页，
     * 去把手后原生换算口径也不适用），按下即定位，松手才补一次 seek */
    if (hwnd == g_sldSeek && msg == WM_LBUTTONDOWN) {
        int v = SeekPosFromClientX(hwnd, GET_X_LPARAM(lp));
        SetCapture(hwnd);
        g_seekDrag = 1;
        g_seekDownPm = v;
        SendMessageW(hwnd, TBM_SETPOS, TRUE, v);
        if (g_dur100ns > 0) {
            g_seeking = 1;
            SeekDragLabel(v);
            PlayerSeekToFrac(v);
        }
        return 0;
    }
    if (hwnd == g_sldSeek && msg == WM_MOUSEMOVE && g_seekDrag && GetCapture() == hwnd) {
        int v = SeekPosFromClientX(hwnd, GET_X_LPARAM(lp));
        if (v != (int)SendMessageW(hwnd, TBM_GETPOS, 0, 0)) {
            SendMessageW(hwnd, TBM_SETPOS, TRUE, v);
            SeekDragLabel(v);
        }
        return 0;
    }
    if (hwnd == g_sldSeek && msg == WM_LBUTTONUP) {
        int v;
        if (!g_seekDrag) return CallWindowProcW(old, hwnd, msg, wp, lp);
        v = (int)SendMessageW(hwnd, TBM_GETPOS, 0, 0);
        g_seekDrag = 0;
        if (GetCapture() == hwnd) ReleaseCapture();
        if (v != g_seekDownPm) PlayerSeekToFrac(v);
        g_seekDownPm = -1;
        g_seeking = 0;
        return 0;
    }
    if (hwnd == g_sldSeek && msg == WM_CAPTURECHANGED) {
        g_seekDrag = 0;
        g_seekDownPm = -1;
        g_seeking = 0;
    }
    if (msg == WM_MOUSEWHEEL) {
        /* Ctrl+滚轮：调全局字号（普通滚轮才是调滑块） */
        if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) {
            ChangeFontLevel(g_fontLevel + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1 : -1));
            return 0;
        }
        int isVol = (hwnd == g_sldVol);
        int maxPos = isVol ? 100 : 1000;
        int step  = isVol ? 5 : 20;      /* 音量 5%/格，进度 2%/格 */
        int pos = (int)SendMessageW(hwnd, TBM_GETPOS, 0, 0);
        pos += (GET_WHEEL_DELTA_WPARAM(wp) > 0) ? step : -step;  /* 上滚 = 增大 */
        if (pos < 0) pos = 0;
        if (pos > maxPos) pos = maxPos;
        SendMessageW(hwnd, TBM_SETPOS, TRUE, pos);
        /* 复用主窗口 WM_HSCROLL 里的现有逻辑 */
        SendMessageW(g_hwnd, WM_HSCROLL,
            MAKEWPARAM(isVol ? TB_THUMBTRACK : TB_ENDTRACK, pos), (LPARAM)hwnd);
        return 0;
    }
    /* 自绘填充横跨 0..pos，而 trackbar 在位置变化时只重绘把手附近条带，
     * 会导致填充区残缺（拖快了出现断条）。凡位置可能变化的消息都全量失效：
     * TBM_SETPOS 覆盖定时器/远程/停止等程序性更新；
     * 拖动（capture 中）的 mousemove 覆盖用户拖拽。 */
    if (msg == TBM_SETPOS) {
        LRESULT lr = CallWindowProcW(old, hwnd, msg, wp, lp);
        InvalidateRect(hwnd, NULL, FALSE);
        return lr;
    }
    if (msg == WM_MOUSEMOVE && GetCapture() == hwnd) {
        LRESULT lr = CallWindowProcW(old, hwnd, msg, wp, lp);
        InvalidateRect(hwnd, NULL, FALSE);
        return lr;
    }
    return CallWindowProcW(old, hwnd, msg, wp, lp);
}

/* 鼠标进入控件时统一注册悬停/离开跟踪 */
static void TrackHover(HWND hwnd)
{
    TRACKMOUSEEVENT tme;
    tme.cbSize = sizeof(tme);
    tme.dwFlags = TME_HOVER | TME_LEAVE;
    tme.hwndTrack = hwnd;
    tme.dwHoverTime = HOVER_DEFAULT;
    TrackMouseEvent(&tme);
}

/* 跟踪提示：pt 是控件客户区坐标，提示显示在指针右下方 */
static void TrackTipShow(HWND tip, HWND hwnd, POINT pt, const wchar_t *text)
{
    TOOLINFOW ti;
    POINT scr = pt;
    ClientToScreen(hwnd, &scr);
    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(ti);
    ti.hwnd = hwnd;
    ti.uId = (UINT_PTR)hwnd;
    ti.lpszText = (LPWSTR)text;
    SendMessageW(tip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
    SendMessageW(tip, TTM_TRACKPOSITION, 0, MAKELPARAM(scr.x + 12, scr.y + 18));
    SendMessageW(tip, TTM_TRACKACTIVATE, TRUE, (LPARAM)&ti);
}

static void TrackTipHide(HWND tip, HWND hwnd)
{
    TOOLINFOW ti;
    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(ti);
    ti.hwnd = hwnd;
    ti.uId = (UINT_PTR)hwnd;
    SendMessageW(tip, TTM_TRACKACTIVATE, FALSE, (LPARAM)&ti);
}

/* 内容面板与按钮共用：Ctrl+滚轮调字号。
 * 滚动条暗色由 33ms 定时器统一兜底，这里不拦截任何消息。 */
/* 是否是 owner-draw 按钮：PanelProc 也挂在列表/编辑框上，
 * 不能按样式位一律当按钮处理（ListBox 的低 4 位会与 BS_* 撞车） */
static int IsOwnerdrawButton(HWND h)
{
    wchar_t cls[16];
    if (!h) return 0;
    if (GetClassNameW(h, cls, 16) <= 0) return 0;
    if (lstrcmpiW(cls, L"Button") != 0) return 0;
    return (GetWindowLongW(h, GWL_STYLE) & 0xF) == BS_OWNERDRAW;
}

/* 分类 chip 条（实现在布局段）：PanelProc 的拖动定时器要用命中测试。
 * pg：0=播客 1=电台（chip 条在两边都有，代码共用） */
static int  ChipHit(int pg, int x);
static void ChipBandUpdate(void);
static void ChipSnapScroll(void);
static void ChipEnsureVisible(void);

static LRESULT CALLBACK PanelProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    WNDPROC old;
    /* owner-draw 按钮悬停：只维护一个全局和两次失效，具体配色由 WM_DRAWITEM 决定 */
    if (msg == WM_MOUSEMOVE || msg == WM_MOUSELEAVE) {
        if (IsOwnerdrawButton(hwnd)) {
            if (msg == WM_MOUSEMOVE) {
                if (g_hoverBtn != hwnd) {
                    HWND prev = g_hoverBtn;
                    TRACKMOUSEEVENT tme;
                    g_hoverBtn = hwnd;
                    tme.cbSize = sizeof(tme);
                    tme.dwFlags = TME_LEAVE;
                    tme.hwndTrack = hwnd;
                    tme.dwHoverTime = 0;
                    TrackMouseEvent(&tme);
                    InvalidateRect(hwnd, NULL, FALSE);
                    if (prev) InvalidateRect(prev, NULL, FALSE);
                }
            } else if (g_hoverBtn == hwnd) {
                g_hoverBtn = NULL;
                InvalidateRect(hwnd, NULL, FALSE);
            }
        }
    }
    /* 暗色拖动窗口时，擦背景会被单独呈现成一帧空屏，再画内容 → “消失又出现”。
     * 吞掉 WM_ERASEBKGND：列表/编辑框/按钮的 WM_PAINT 自身会铺满更新区，
     * 背景与内容在同一帧内完成，不再有空帧 */
    if (msg == WM_ERASEBKGND) return 1;
    /* 列表类控件逐项重绘在 DWM 下会被分批呈现（闪），滚动时又可能只
     * 重绘部分区域（条目缺失/要点击才出现）。改为整窗离屏双缓冲：
     * 一次画进内存位图、一次 BitBlt 上屏，天然只有一帧 */
    if (msg == WM_PAINT && (hwnd == g_listPod || hwnd == g_listSub)) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (rc.right > 0 && rc.bottom > 0) {
            HDC mem = CreateCompatibleDC(dc);
            HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
            if (mem && bmp) {
                HGDIOBJ ob = SelectObject(mem, bmp);
                HBRUSH br = CreateSolidBrush(ThPanel());
                FillRect(mem, &rc, br);
                DeleteObject(br);
                SendMessageW(hwnd, WM_PRINTCLIENT, (WPARAM)mem, PRF_CLIENT);
                /* 拖动排序只画插入线，松手才真正调序（避免边拖边重排） */
                if (hwnd == g_listPod && g_podDragStarted && g_podDropSlot >= 0 &&
                    g_podTabDrop < 0 && !g_podDropOutside) {
                    RECT ln;
                    HBRUSH lb;
                    ln.left = 0;
                    ln.right = rc.right;
                    ln.top = g_podDropLineY - 1;
                    ln.bottom = g_podDropLineY + 1;
                    if (ln.top < 0) { ln.top = 0; ln.bottom = 2; }
                    if (ln.bottom > rc.bottom) { ln.bottom = rc.bottom; ln.top = rc.bottom - 2; }
                    lb = CreateSolidBrush(ThAccent());
                    FillRect(mem, &ln, lb);
                    DeleteObject(lb);
                }
                BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top,
                       ps.rcPaint.right - ps.rcPaint.left,
                       ps.rcPaint.bottom - ps.rcPaint.top,
                       mem, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
                SelectObject(mem, ob);
            }
            if (bmp) DeleteObject(bmp);
            if (mem) DeleteDC(mem);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    /* 暗色表头：ODT_HEADER 的 WM_DRAWITEM 发给表头的父窗口 ListView */
    /* 表头：ODT_HEADER 的 WM_DRAWITEM 发给表头的父窗口 ListView。
     * 主列表两种主题都自绘；IB 列表仅暗色自绘（其 header 未打 OWNERDRAW 时不会发此消息） */
    if (msg == WM_DRAWITEM &&
        (hwnd == g_listEp || hwnd == g_ibList)) {
        DRAWITEMSTRUCT *di = (DRAWITEMSTRUCT*)lp;
        if (di->CtlType == ODT_HEADER)
            return DrawHeaderItem(di) ? TRUE : FALSE;
    }
    /* 按下真实播客/电台行：记录起点进入拖拽判定（Ctrl/Shift 多选时不拖，
     * 不吞消息，选中仍由 ListBox 自己完成；不到阈值就是一次普通点击） */
    if (hwnd == g_listPod && msg == WM_LBUTTONDOWN &&
        !(GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_SHIFT) & 0x8000)) {
        DWORD v = (DWORD)SendMessageW(hwnd, LB_ITEMFROMPOINT, 0, lp);
        int isRadio = (g_activeTab == 1);
        int cnt = isRadio ? g_radioViewCount : g_podViewCount;
        if (!HIWORD(v) && cnt > 0 && (int)LOWORD(v) < cnt) {
            g_podDragOn = 1;
            g_podDragStarted = 0;
            g_podDragIdx = (int)LOWORD(v);
            g_podDragSelN = (int)SendMessageW(hwnd, LB_GETSELCOUNT, 0, 0);
            g_podEdgeAcc = 0;
            if (g_podDragSelN > 1) {
                int rws[MAX_PODCASTS];
                int sn = g_podDragSelN < MAX_PODCASTS ? g_podDragSelN : MAX_PODCASTS;
                int k;
                SendMessageW(hwnd, LB_GETSELITEMS, sn, (LPARAM)rws);
                for (k = 0; k < sn; k++)
                    g_podDragSelPods[k] = isRadio ? RadioIdxOfRow(rws[k])
                                                  : PodIdxOfRow(rws[k]);
                g_podDragSelN = sn;
                g_podSelFix = 1;   /* 列表框按下会把多选收成一行，下一拍恢复 */
            } else {
                g_podDragSelN = 1;
                g_podDragSelPods[0] = isRadio ? RadioIdxOfRow(g_podDragIdx)
                                              : PodIdxOfRow(g_podDragIdx);
            }
            g_podDragCount = cnt;
            g_podDragRadio = isRadio;
            GetCursorPos(&g_podDragDown);
            SetTimer(hwnd, POD_DRAG_TIMER, 50, NULL);
        }
    }
    /* 拖拽调序的轮询定时器（挂在 g_listPod 上） */
    if (hwnd == g_listPod && msg == WM_TIMER && wp == POD_DRAG_TIMER) {
        int curCnt = g_podDragRadio ? g_radioViewCount : g_podViewCount;
        if (!g_podDragOn || g_podDragIdx < 0 || curCnt != g_podDragCount ||
            (g_podDragRadio ? 0 : (g_activeTab == 1))) {
            g_podDragOn = g_podDragStarted = 0;   /* 列表被重建/切 tab 等异常，中止 */
            g_podDragIdx = -1;
            g_podDropSlot = -1;
            g_podDropOutside = 0;
            if (g_podTabDrop >= 0) { g_podTabDrop = -1; InvalidateRect(g_hwnd, &g_rcChip, FALSE); }
            InvalidateRect(hwnd, NULL, FALSE);
            KillTimer(hwnd, POD_DRAG_TIMER);
            return 0;
        }
        if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {   /* 松开 = 结束 */
            int drop = g_podTabDrop;
            int dragIdx = g_podDragIdx;
            int slot = g_podDropSlot;
            int outside = g_podDropOutside;
            int started = g_podDragStarted;
            g_podDragOn = g_podDragStarted = 0;
            g_podSelFix = 0;
            g_podTabDrop = -1;
            g_podDropSlot = -1;
            g_podDropOutside = 0;
            g_podDragIdx = -1;
            KillTimer(hwnd, POD_DRAG_TIMER);
            if (GetCapture() == hwnd) ReleaseCapture();
            SyncScrollBar(g_vsPod);
            if (started) {
                int pg = g_podDragRadio ? 1 : 0;
                int tabCnt = *TabCntPtr(pg);
                int curTab = *TabCurPtr(pg);
                /* 一律用按下时抓到的快照：拖拽期间列表框会自己改选区，
                 * 实时查询会把扫过的行也当成选中 */
                int objs[MAX_PODCASTS], pn = 0, k;
                if (g_podDragSelN > 1) {
                    for (k = 0; k < g_podDragSelN; k++) objs[pn++] = g_podDragSelPods[k];
                } else if (g_podDragSelPods[0] >= 0) {
                    objs[pn++] = g_podDragSelPods[0];
                }
                if (drop >= 1 && drop <= tabCnt) {
                    /* 落在分类 chip 上 = 归入该分类（多选时批量） */
                    unsigned int th = TabArr(pg)[drop - 1].hash;
                    int moved = 0;
                    if (pn > 1) moved = TabAssignObjs(pg, objs, pn, th);
                    else if (pn == 1) { TabAssignOne(pg, objs[0], th); moved = 1; }
                    if (moved > 0) {
                        wchar_t msg[128];
                        if (pg) {
                            g_radioSel = objs[0];
                            FillRadioList();
                        } else {
                            RefillPodsKeepSel();
                            LbSelectPods(hwnd, objs, pn);
                        }
                        swprintf(msg, 128,
                                 tr(pg ? TR_RTAB_MOVED_FMT : TR_TAB_MOVED_FMT),
                                 moved, TabArr(pg)[drop - 1].name);
                        SetStatusTemp(msg);
                    }
                } else if (slot >= 0) {
                    /* 松手才调序：插入槽位 → 下标（移除后下标前移一位） */
                    if (pg) {
                        int from = (pn == 1) ? objs[0] : RadioIdxOfRow(dragIdx), to;
                        if (from >= 0) {
                            to = (slot >= curCnt)
                                 ? (curCnt > 0 ? RadioIdxOfRow(curCnt - 1) + 1 : 0)
                                 : RadioIdxOfRow(slot);
                            if (to > from) to--;
                            if (to < 0) to = 0;
                            if (to >= g_radioCount) to = g_radioCount - 1;
                            if (to != from) {
                                MoveRadioTo(from, to);
                                g_radioSel = to;
                            }
                        }
                    } else {
                        int from = pn == 1 ? objs[0] : PodIdxOfRow(dragIdx), to;
                        if (from >= 0) {
                            to = (slot >= curCnt)
                                 ? (curCnt > 0 ? PodIdxOfRow(curCnt - 1) + 1 : 0)
                                 : PodIdxOfRow(slot);
                            if (to > from) to--;
                            if (to < 0) to = 0;
                            if (to >= g_podCount) to = g_podCount - 1;
                            if (to != from) MovePodcastTo(from, to);
                        }
                    }
                } else if (outside && curTab > 0) {
                    /* 拖出面板（分类视图里）= 从当前分类移除，多选批量 */
                    int moved = 0;
                    if (pn > 1) moved = TabAssignObjs(pg, objs, pn, 0);
                    else if (pn == 1) { TabAssignOne(pg, objs[0], 0); moved = 1; }
                    if (moved > 0) {
                        if (pg) {
                            g_radioSel = objs[0];
                            FillRadioList();
                        } else {
                            RefillPodsKeepSel();
                            LbSelectPods(hwnd, objs, pn);
                        }
                        SetStatusTemp(tr(TR_TAB_UNMOVED));
                    }
                }
                /* 恢复按下时的选中态（单选=一行；多选=多行） */
                if (pn > 0) {
                    if (pg) {
                        int r = RowOfRadio(g_radioSel);
                        if (r >= 0) LbSelectOne(hwnd, r);
                    } else LbSelectPods(hwnd, objs, pn);
                }
            }
            InvalidateRect(g_hwnd, &g_rcChip, FALSE);
            InvalidateRect(hwnd, NULL, FALSE);
            ChipSnapScroll();
            return 0;
        }
        /* 列表框在按下的瞬间会把 Ctrl 多选收成一行：只有真正开始拖拽时才按快照
         * 恢复（否则普通单击也会被“救回来”，导致永远取消不掉多选） */
        if (g_podSelFix && g_podDragStarted) {
            g_podSelFix = 0;
            if (g_podDragSelN > 1) LbSelectPods(hwnd, g_podDragSelPods, g_podDragSelN);
        }
        if (!g_podDragStarted) {
            POINT pt;
            GetCursorPos(&pt);
            /* 横向也要算：拖出播客面板（分类视图里=移出分类）往往是横着拖的 */
            if (pt.y > g_podDragDown.y + POD_DRAG_THRESH ||
                g_podDragDown.y > pt.y + POD_DRAG_THRESH ||
                pt.x > g_podDragDown.x + POD_DRAG_THRESH ||
                g_podDragDown.x > pt.x + POD_DRAG_THRESH)
                g_podDragStarted = 1;   /* 超过阈值，开始拖 */
        }
        if (g_podDragStarted) {
            POINT pt, cp;
            RECT rc;
            int chip = -1;
            GetCursorPos(&pt);
            cp = pt;
            ScreenToClient(g_hwnd, &cp);
            ScreenToClient(hwnd, &pt);
            /* 拖到 chip 条上：按鼠标横坐标滚动 chip，并高亮目标分类 */
            if (g_rcChip.bottom > g_rcChip.top &&
                cp.y >= g_rcChip.top && cp.y < g_rcChip.bottom) {
                int avail = g_rcChip.right - g_rcChip.left;
                if (g_chipMaxScroll > 0 && avail > 0) {
                    int rel = cp.x - g_rcChip.left, ns;
                    if (rel < 0) rel = 0;
                    if (rel > avail) rel = avail;
                    ns = rel * g_chipMaxScroll / avail;
                    if (ns != g_chipScroll) {
                        g_chipScroll = ns;
                        ChipBandUpdate();
                    }
                }
                chip = ChipHit(g_activeTab, cp.x);
                {   /* “全部”/“+”不是落点 */
                    int tc = *TabCntPtr(g_activeTab);
                    if (chip == 0 || chip == tc + 1) chip = -1;
                }
            }
            if (chip != g_podTabDrop) {
                g_podTabDrop = chip;
                ChipBandUpdate();
            }
            if (g_podTabDrop >= 0) {
                if (g_podDropSlot >= 0) {
                    g_podDropSlot = -1;
                    InvalidateRect(hwnd, NULL, FALSE);
                }
                return 0;
            }
            /* 悬在 chip 条空白处：既不归类也不排序，别画插入线 */
            if (g_rcChip.bottom > g_rcChip.top &&
                cp.y >= g_rcChip.top && cp.y < g_rcChip.bottom) {
                if (g_podDropSlot >= 0) {
                    g_podDropSlot = -1;
                    InvalidateRect(hwnd, NULL, FALSE);
                }
                return 0;
            }
            /* 拖出播客面板：分类视图里松手 = 移出分类 */
            {
                RECT pn = g_rcPanel[0];
                int outside = (cp.x < pn.left || cp.x >= pn.right ||
                               cp.y < pn.top || cp.y >= pn.bottom);
                if (outside != g_podDropOutside) {
                    g_podDropOutside = outside;
                    g_podDropSlot = -1;
                    InvalidateRect(hwnd, NULL, FALSE);
                }
                if (outside) return 0;
            }
            GetClientRect(hwnd, &rc);
            /* 上下 48px 边缘区自动滚：越贴边越快（线性），刚进入时几乎不动。
             * 用 1/100 行的累加器，避免“一进边缘就跳一行” */
            {
                const int zone = 48;
                int dt = pt.y - rc.top, db = rc.bottom - pt.y, inc = 0, dir = 0;
                if (dt < zone) {
                    if (dt < 0) dt = 0;
                    inc = (zone - dt) * 50 / zone;   /* 0..50 = 0.5 行/拍 */
                    dir = -1;
                } else if (db < zone) {
                    if (db < 0) db = 0;
                    inc = (zone - db) * 50 / zone;
                    dir = 1;
                }
                if (inc > 0) {
                    g_podEdgeAcc += inc;
                    if (g_podEdgeAcc >= 100) {
                        int n = g_podEdgeAcc / 100, i2;
                        g_podEdgeAcc -= n * 100;
                        {
                            int top = (int)SendMessageW(hwnd, LB_GETTOPINDEX, 0, 0);
                            for (i2 = 0; i2 < n; i2++) {
                                if (dir < 0) {
                                    if (top > 0) top--;
                                    else break;
                                } else top++;
                            }
                            SendMessageW(hwnd, LB_SETTOPINDEX, top, 0);
                            SyncScrollBar(g_vsPod);
                        }
                    }
                } else {
                    g_podEdgeAcc = 0;
                }
            }
            /* 计算插入槽位并画分隔线，不动数据 */
            {
                DWORD v = (DWORD)SendMessageW(hwnd, LB_ITEMFROMPOINT, 0,
                                               MAKELPARAM(pt.x, pt.y));
                int r = (int)LOWORD(v), slot, lineY;
                RECT ir;
                if (!HIWORD(v) && r >= 0 && r < curCnt) {
                    SendMessageW(hwnd, LB_GETITEMRECT, r, (LPARAM)&ir);
                    if (pt.y < (ir.top + ir.bottom) / 2) { slot = r; lineY = ir.top; }
                    else { slot = r + 1; lineY = ir.bottom; }
                } else if (curCnt > 0) {
                    SendMessageW(hwnd, LB_GETITEMRECT, curCnt - 1, (LPARAM)&ir);
                    slot = curCnt;
                    lineY = ir.bottom;
                } else {
                    slot = 0;
                    lineY = 0;
                }
                if (slot != g_podDropSlot || lineY != g_podDropLineY) {
                    g_podDropSlot = slot;
                    g_podDropLineY = lineY;
                    InvalidateRect(hwnd, NULL, FALSE);
                }
            }
        }
        return 0;
    }
    /* 播客列表悬停 → 显示封面+标题+作者提示 */
    if (hwnd == g_listPod) {
        if (msg == WM_MOUSEMOVE) {
            /* 按下期间一律不给列表框：它会把扫过的行加进选区（蓝底乱闪），
             * 松手时还会按释放点扩选。拖拽判定由 POD_DRAG_TIMER 负责。 */
            if (GetKeyState(VK_LBUTTON) & 0x8000) {
                ShowWindow(g_hwndPodTip, SW_HIDE);
                return 0;
            }
            TrackHover(hwnd);
        } else if (msg == WM_LBUTTONUP) {
            /* 真正拖动过才吞松手：让列表框按释放点重新扩选的行为失效；
             * 普通点击仍然交给它，保持原生手感 */
            if (g_podDragStarted) {
                ShowWindow(g_hwndPodTip, SW_HIDE);
                if (GetCapture() == hwnd) ReleaseCapture();
                return 0;
            }
        } else if (msg == WM_MOUSEHOVER) {
            POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (!g_podDragStarted)
                UpdatePodTipFromPoint(pt);
        } else if (msg == WM_MOUSELEAVE) {
            ShowWindow(g_hwndPodTip, SW_HIDE);
        }
    }
    /* 剧集列表：tracking tooltip（不依赖标题截断，悬停即显示） */
    if (hwnd == g_listEp && g_hwndEpTip) {
        if (msg == WM_MOUSEMOVE) {
            TrackHover(hwnd);
        } else if (msg == WM_MOUSEHOVER) {
            LVHITTESTINFO ht;
            POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ht.pt = pt;
            int idx = (int)SendMessageW(hwnd, LVM_HITTEST, 0, (LPARAM)&ht);
            if (idx >= 0) {
                wchar_t tip[1024];
                if (g_activeTab == 1) {
                    /* 电台曲目历史：悬停显示完整曲目名 + 完整时间（YYYY-MM-DD HH:MM） */
                    LVITEMW li;
                    wchar_t title[512] = L"";
                    int histIdx = -1;
                    ZeroMemory(&li, sizeof(li));
                    li.mask = LVIF_TEXT | LVIF_PARAM;
                    li.iItem = idx;
                    li.pszText = title; li.cchTextMax = 512;
                    if (SendMessageW(hwnd, LVM_GETITEMW, 0, (LPARAM)&li))
                        histIdx = (int)(INT_PTR)li.lParam;
                    if (g_radioSel >= 0 && g_radioSel < g_radioCount &&
                        histIdx >= 0 && histIdx < g_radios[g_radioSel].histCount) {
                        const wchar_t *line = g_radios[g_radioSel].hist[histIdx];
                        const wchar_t *tab = wcschr(line, L'\t');
                        wchar_t full[64], name[512];
                        FormatRadioHistFullTime(_wtoi64(line), full, 64);
                        if (tab) { wcsncpy(name, tab + 1, 511); name[511] = 0; }
                        else     { wcsncpy(name, line, 511);     name[511] = 0; }
                        swprintf(tip, 1024, L"%s\r\n%s", name, full);
                    } else {
                        swprintf(tip, 1024, L"%s", title);
                    }
                } else {
                    BuildEpisodeTipText(tip, 1024, idx);
                }
                TrackTipShow(g_hwndEpTip, hwnd, pt, tip);
            }
            return 0;
        } else if (msg == WM_MOUSELEAVE) {
            TrackTipHide(g_hwndEpTip, hwnd);
        }
    }
    /* 搜索结果列表：悬停显示标题 / 作者 / 订阅地址 */
    if (hwnd == g_ibList && g_ibTip) {
        if (msg == WM_MOUSEMOVE) {
            TrackHover(hwnd);
        } else if (msg == WM_MOUSEHOVER) {
            LVHITTESTINFO ht;
            POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ht.pt = pt;
            int idx = (int)SendMessageW(hwnd, LVM_HITTEST, 0, (LPARAM)&ht);
            if (idx >= 0) {
                wchar_t title[512] = L"", author[512] = L"";
                wchar_t *url = NULL;
                wchar_t tip[2048];
                LVITEMW li;
                ZeroMemory(&li, sizeof(li));
                li.mask = LVIF_TEXT | LVIF_PARAM;
                li.iItem = idx;
                li.iSubItem = 0;
                li.pszText = title;
                li.cchTextMax = 512;
                SendMessageW(hwnd, LVM_GETITEMW, 0, (LPARAM)&li);
                url = (wchar_t *)li.lParam;
                li.mask = LVIF_TEXT;
                li.iSubItem = 1;
                li.pszText = author;
                li.cchTextMax = 512;
                SendMessageW(hwnd, LVM_GETITEMW, 0, (LPARAM)&li);
                swprintf(tip, 2048, L"%s\r\n%s\r\n%s",
                         title, author, url ? url : L"");
                TrackTipShow(g_ibTip, hwnd, pt, tip);
            }
            return 0;
        } else if (msg == WM_MOUSELEAVE) {
            TrackTipHide(g_ibTip, hwnd);
        }
    }
    /* 字幕列表：悬停显示该条字幕全文 */
    if (hwnd == g_listSub && g_hwndSubTip) {
        if (msg == WM_MOUSEMOVE) {
            TrackHover(hwnd);
        } else if (msg == WM_MOUSEHOVER) {
            POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            DWORD r = (DWORD)SendMessageW(hwnd, LB_ITEMFROMPOINT, 0,
                                          MAKELPARAM(pt.x, pt.y));
            int idx = (int)LOWORD(r);
            if (HIWORD(r) == 0 && idx >= 0 && idx < g_subCueCount &&
                g_subCues[idx].text) {
                wchar_t tip[1024];
                wcsncpy(tip, g_subCues[idx].text, 1023);
                tip[1023] = 0;
                TrackTipShow(g_hwndSubTip, hwnd, pt, tip);
            }
            return 0;
        } else if (msg == WM_MOUSELEAVE) {
            HideSubTip();
        }
    }
    if (msg == WM_MOUSEWHEEL && (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL)) {
        ChangeFontLevel(g_fontLevel + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1 : -1));
        return 0;
    }
    /* 播客列表滚动时，隐藏悬停提示避免显示旧条目 */
    if (hwnd == g_listPod && msg == WM_MOUSEWHEEL)
        ShowWindow(g_hwndPodTip, SW_HIDE);
    /* 内容控件已无系统滚动条：滚轮由这里手动驱动（ListView 除外，
     * 它保留默认平滑滚动）。LB_SETTOPINDEX/EM_LINESCROLL 自动夹紧边界 */
    if (msg == WM_MOUSEWHEEL && hwnd == g_listPod) {
        int d = GET_WHEEL_DELTA_WPARAM(wp) > 0 ? -3 : 3;
        int top = (int)SendMessageW(hwnd, LB_GETTOPINDEX, 0, 0);
        if (top + d < 0) d = -top;
        SendMessageW(hwnd, LB_SETTOPINDEX, top + d, 0);
        SyncScrollBar(g_vsPod);
        return 0;
    }
    if (msg == WM_MOUSEWHEEL && hwnd == g_listSub) {
        int d = GET_WHEEL_DELTA_WPARAM(wp) > 0 ? -3 : 3;
        int top = (int)SendMessageW(hwnd, LB_GETTOPINDEX, 0, 0);
        if (top + d < 0) d = -top;
        SendMessageW(hwnd, LB_SETTOPINDEX, top + d, 0);
        SyncScrollBar(g_vsSub);
        return 0;
    }
    if (msg == WM_MOUSEWHEEL && hwnd == g_editDesc) {
        int d = GET_WHEEL_DELTA_WPARAM(wp) > 0 ? -3 : 3;
        SendMessageW(hwnd, EM_LINESCROLL, 0, (LPARAM)d);
        SyncScrollBar(g_vsDesc);
        return 0;
    }
    /* ListView 的滚轮是 comctl32 靠原生滚动条实现的，而下面 WM_SIZE 把原生条
     * 隐藏了（否则右下角闪白方块）→ 滚轮失效。这里自己按行滚动 */
    if (msg == WM_MOUSEWHEEL && (hwnd == g_listEp || hwnd == g_ibList)) {
        int d = GET_WHEEL_DELTA_WPARAM(wp) > 0 ? -3 : 3;
        SendMessageW(hwnd, LVM_SCROLL, 0, (LPARAM)(d * DSB_RowH(hwnd)));
        if (hwnd == g_listEp) {
            SyncScrollBar(g_vsEp); SyncScrollBar(g_hsEp);
        } else {
            if (g_ibSb) SyncScrollBar(g_ibSb);
            if (g_ibSbH) SyncScrollBar(g_ibSbH);
        }
        return 0;
    }
    /* ListView 会自动显示自带滚动条：在 WM_NCCALCSIZE 里把条带并回
     * 客户区（永不显示白条，内容宽度也不抖动）。剧集列表与搜索结果列表通用 */
    if (msg == WM_NCCALCSIZE && wp &&
        (hwnd == g_listEp || hwnd == g_ibList || hwnd == g_editDesc)) {
        WNDPROC oldp = (WNDPROC)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        LRESULT lr = CallWindowProcW(oldp, hwnd, msg, wp, lp);
        SCROLLBARINFO sb;
        RECT *rc = &((NCCALCSIZE_PARAMS*)lp)->rgrc[0];
        sb.cbSize = sizeof(sb);
        if (GetScrollBarInfo(hwnd, OBJID_VSCROLL, &sb) &&
            !(sb.rgstate[0] & STATE_SYSTEM_INVISIBLE))
            rc->right += GetSystemMetrics(SM_CXVSCROLL);
        sb.cbSize = sizeof(sb);
        if (GetScrollBarInfo(hwnd, OBJID_HSCROLL, &sb) &&
            !(sb.rgstate[0] & STATE_SYSTEM_INVISIBLE))
            rc->bottom += GetSystemMetrics(SM_CYHSCROLL);
        return lr;
    }
    /* 滚动/尺寸变化后立即同步自绘滚动条（不依赖定时器） */
    if (msg == WM_VSCROLL || msg == WM_HSCROLL ||
        msg == WM_SIZE || msg == WM_MOUSEWHEEL) {
        old = (WNDPROC)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
        LRESULT lr = CallWindowProcW(old, hwnd, msg, wp, lp);
        if (hwnd == g_listPod)       SyncScrollBar(g_vsPod);
        else if (hwnd == g_listEp) {
            HWND hdr;
            SyncScrollBar(g_vsEp); SyncScrollBar(g_hsEp);
            if (msg == WM_SIZE) {
                /* 原生滚动条不显示（自绘条是唯一滚动条）：留着它系统会在
                 * 右下角补一块 COLOR_3DFACE 尺寸盒，暗色主题下闪白方块 */
                ShowScrollBar(hwnd, SB_BOTH, FALSE);
                FitListViewHeader(hwnd);
            } else if (msg == WM_HSCROLL) {
                /* HDF_OWNERDRAW 下系统水平滚动只刷背景，不给新位置重发
                 * WM_DRAWITEM → 列文本像被橡皮擦擦掉。手动强制 header 重画各列 */
                hdr = (HWND)SendMessageW(hwnd, LVM_GETHEADER, 0, 0);
                if (hdr) InvalidateRect(hdr, NULL, TRUE);
            }
        }
        else if (hwnd == g_ibList) { if (msg == WM_SIZE) ShowScrollBar(hwnd, SB_BOTH, FALSE);
                                     if (g_ibSb) SyncScrollBar(g_ibSb);
                                     if (g_ibSbH) SyncScrollBar(g_ibSbH); }
        else if (hwnd == g_editDesc) SyncScrollBar(g_vsDesc);
        else if (hwnd == g_listSub) { SyncScrollBar(g_vsSub); SyncScrollBar(g_hsSub); }
        return lr;
    }
    old = (WNDPROC)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    return CallWindowProcW(old, hwnd, msg, wp, lp);
}

/* 给一个控件挂上 PanelProc，并把其原始过程保存在该窗口的 USERDATA */
static void SubclassForFontWheel(HWND w)
{
    SetWindowLongPtrW(w, GWLP_USERDATA, GetWindowLongPtrW(w, GWLP_WNDPROC));
    SetWindowLongPtrW(w, GWLP_WNDPROC, (LONG_PTR)PanelProc);
}

/* ================= 可拖动分隔条 ================= */
#define SPLIT_MINPX  90    /* 每列最小像素宽 */
#define DESC_TAB_W   14    /* 简介折叠按钮宽（跨在面板边界上，一半在缝里） */
#define DESC_TAB_H   40    /* 简介折叠按钮高 */
#ifndef LBS_SHOWSELALWAYS
#define LBS_SHOWSELALWAYS 0x80
#endif
static int g_dragSplit = -1;   /* -1=无 0=第一根 1=第二根 */

static void LayoutControls(HWND hwnd);   /* 前置声明 */

/* ================= 播客分类 chip 条 =================
 * 状态变量在文件顶部（PanelProc 的拖拽定时器也要用），这里只放绘制与交互。 */

/* 剧集表头高度：chip 条与它同高，两栏首行才能齐平 */
static int EpHeaderH(void)
{
    HWND hdr;
    RECT hr;
    int h = 0;
    if (g_listEp) {
        hdr = (HWND)SendMessageW(g_listEp, LVM_GETHEADER, 0, 0);
        if (hdr && GetWindowRect(hdr, &hr)) h = hr.bottom - hr.top;
    }
    if (h < 16) h = 22;
    return h;
}

/* 计算每个 chip 的宽度与左边界（相对内容原点，不含滚动偏移）。
 * 顺序：0=“全部”，1..分类数=分类，分类数+1=“+”。返回 chip 数。
 * pg：0=播客 1=电台，两边 chip 条共用这一套绘制与命中代码 */
static int ChipLayout(int pg, HDC dc, int *left, int *w, int maxN)
{
    PodTab *tabs = TabArr(pg);
    int tc = *TabCntPtr(pg);
    int i, n = 0, x = 0;
    HGDIOBJ of;
    of = SelectObject(dc, g_font);
    for (i = 0; i <= tc + 1 && n < maxN; i++) {
        const wchar_t *t;
        SIZE sz;
        int cw;
        if (i == 0) t = tr(TR_TAB_ALL);
        else if (i == tc + 1) t = L"+";
        else t = tabs[i - 1].name;
        sz.cx = CHIP_MINW;
        GetTextExtentPoint32W(dc, t, (int)wcslen(t), &sz);
        cw = sz.cx + 2 * CHIP_PAD;
        if (cw < CHIP_MINW) cw = CHIP_MINW;
        left[n] = x;
        w[n] = cw;
        x += cw + CHIP_GAP;
        n++;
    }
    SelectObject(dc, of);
    return n;
}

/* 客户区横坐标 → chip 序号；-1=不在任何 chip 上 */
static int ChipHit(int pg, int x)
{
    int left[MAX_TABS + 2], w[MAX_TABS + 2], n, i, ret = -1;
    HDC dc;
    if (g_rcChip.right <= g_rcChip.left) return -1;
    if (x < g_rcChip.left || x >= g_rcChip.right) return -1;
    dc = GetDC(g_hwnd);
    if (!dc) return -1;
    n = ChipLayout(pg, dc, left, w, MAX_TABS + 2);
    for (i = 0; i < n; i++) {
        int l = g_rcChip.left + left[i] - g_chipScroll;
        if (x >= l && x < l + w[i]) { ret = i; break; }
    }
    ReleaseDC(g_hwnd, dc);
    return ret;
}

/* 两端渐隐已去掉（用户反馈：看起来像有东西挡住 chip 文字） */

/* 画整条 chip 带（由主窗口 WM_PAINT 调用）。
 * 离屏双缓冲：位置映射滚动时每秒要重画几十次，直接往屏幕画会闪 */
static void DrawChipStrip(HDC dc)
{
    int left[MAX_TABS + 2], w[MAX_TABS + 2], n, i, total, avail, saved;
    RECT rc = g_rcChip, sep;
    HDC mem;
    HBITMAP bmp;
    HGDIOBJ obmp;
    int bw, bh, pg = g_activeTab;
    PodTab *tabs = TabArr(pg);
    int tc = *TabCntPtr(pg), cur = *TabCurPtr(pg);
    HDC dst = dc;
    if (rc.right <= rc.left) return;
    bw = rc.right - rc.left;
    bh = rc.bottom - rc.top;
    if (bw <= 0 || bh <= 0) return;
    mem = CreateCompatibleDC(dc);
    bmp = mem ? CreateCompatibleBitmap(dc, bw, bh) : NULL;
    if (!mem || !bmp) {                     /* 兜底：退回直接画 */
        if (bmp) DeleteObject(bmp);
        if (mem) DeleteDC(mem);
        mem = NULL;
    }
    if (mem) {
        obmp = SelectObject(mem, bmp);
        SetViewportOrgEx(mem, -rc.left, -rc.top, NULL);
        dc = mem;
    } else {
        obmp = NULL;
    }

    FillRectColor(dc, &rc, ThHeaderBg());
    sep = rc;
    sep.top = sep.bottom - 1;
    FillRectColor(dc, &sep, ThHeaderSep());

    n = ChipLayout(pg, dc, left, w, MAX_TABS + 2);
    total = n ? left[n - 1] + w[n - 1] : 0;
    avail = rc.right - rc.left;
    g_chipMaxScroll = total > avail ? total - avail : 0;
    if (g_chipScroll > g_chipMaxScroll) g_chipScroll = g_chipMaxScroll;
    if (g_chipScroll < 0) g_chipScroll = 0;

    saved = SaveDC(dc);
    IntersectClipRect(dc, rc.left, rc.top, rc.right, rc.bottom - 1);
    for (i = 0; i < n; i++) {
        RECT cr;
        int on = (i == cur);
        int isPlus = (i == tc + 1);
        /* 悬停高亮：用户要求溢出时也要有（位置映射会让 chip 移动，接受这点跳动） */
        int hot = (i == g_chipHover && !g_chipDragActive);
        int drop = (i == g_podTabDrop);     /* 拖着播客悬在这个分类上 */
        HBRUSH bg;
        HPEN pen;
        HGDIOBJ ob, op, of;
        const wchar_t *t;
        cr.left = rc.left + left[i] - g_chipScroll;
        cr.right = cr.left + w[i];
        cr.top = rc.top + 2;
        cr.bottom = rc.bottom - 2;
        if (cr.right <= rc.left || cr.left >= rc.right) continue;
        bg = CreateSolidBrush(on ? ThSel() : (hot ? ThHover() : ThHeaderBg()));
        /* 选中/悬停/落点都靠强调色描边区分（底色在暗色下差别太小） */
        pen = CreatePen(PS_SOLID, 1, (on || drop || hot) ? ThAccent() : ThBtnBorder());
        ob = SelectObject(dc, bg);
        op = SelectObject(dc, pen);
        RoundRect(dc, cr.left, cr.top, cr.right, cr.bottom, 8, 8);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(bg);
        DeleteObject(pen);

        t = (i == 0) ? tr(TR_TAB_ALL)
          : isPlus ? L"+"
          : tabs[i - 1].name;
        SetBkMode(dc, TRANSPARENT);
        /* 文字一律用正文色：暗色下主色/灰字压在深底上看不清（用户反馈） */
        SetTextColor(dc, ThText());
        of = SelectObject(dc, g_font);
        DrawTextW(dc, t, -1, &cr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, of);
    }
    /* 拖 chip 排序：只在目标位置画一道竖线，松手才真正调序 */
    if (g_chipDragActive && g_chipDropSlot >= 1) {
        int lx = (g_chipDropSlot > tc)
                 ? rc.left + left[n - 1] + w[n - 1] - g_chipScroll
                 : rc.left + left[g_chipDropSlot] - g_chipScroll - CHIP_GAP / 2;
        if (lx < rc.left) lx = rc.left;
        if (lx > rc.right - 2) lx = rc.right - 2;
        FillRectColor(dc, &(RECT){lx, rc.top + 2, lx + 2, rc.bottom - 2}, ThAccent());
    }
    RestoreDC(dc, saved);

    if (mem) {   /* 一帧上屏 */
        SetViewportOrgEx(mem, 0, 0, NULL);
        BitBlt(dst, rc.left, rc.top, bw, bh, mem, 0, 0, SRCCOPY);
        SelectObject(mem, obmp);
        DeleteObject(bmp);
        DeleteDC(mem);
    }
}

/* 光标 x ⇒ chip 插入槽位（1..分类数+1，表示插在第几个分类之前） */
static int ChipSlotAt(int pg, int x)
{
    int left[MAX_TABS + 2], w[MAX_TABS + 2], n, i;
    int tc = *TabCntPtr(pg);
    HDC dc;
    if (tc <= 0) return 1;
    dc = GetDC(g_hwnd);
    if (!dc) return 1;
    n = ChipLayout(pg, dc, left, w, MAX_TABS + 2);
    ReleaseDC(g_hwnd, dc);
    (void)n;
    for (i = 1; i <= tc; i++) {
        int l = g_rcChip.left + left[i] - g_chipScroll;
        if (x < l + w[i] / 2) return i;
    }
    return tc + 1;
}

/* 立即重画整条 chip 带：滚动/悬停路径直接上屏，不等 WM_PAINT 的更新区
 * （更新区被切成几块时会出现“只重画了一半”的闪） */
static void ChipBandUpdate(void)
{
    HDC dc;
    if (g_rcChip.right <= g_rcChip.left) return;
    dc = GetDC(g_hwnd);
    if (!dc) return;
    DrawChipStrip(dc);
    ReleaseDC(g_hwnd, dc);
}

/* 滚动偏移对齐到最近的 chip 左边界：停手时不会出现半个字被切掉 */
static void ChipSnapScroll(void)
{
    int left[MAX_TABS + 2], w[MAX_TABS + 2], n, i, best = 0, bd = 0x7fffffff;
    HDC dc;
    if (g_rcChip.right <= g_rcChip.left) return;
    dc = GetDC(g_hwnd);
    if (!dc) return;
    n = ChipLayout(g_activeTab, dc, left, w, MAX_TABS + 2);
    ReleaseDC(g_hwnd, dc);
    if (n <= 0) return;
    for (i = 0; i < n; i++) {
        int d = left[i] - g_chipScroll;
        if (d < 0) d = -d;
        if (d < bd) { bd = d; best = left[i]; }
    }
    if (best > g_chipMaxScroll) best = g_chipMaxScroll;
    if (best < 0) best = 0;
    if (best != g_chipScroll) {
        g_chipScroll = best;
        ChipBandUpdate();
    }
}

/* 拖 chip 排序时：靠近左右边缘匀速滚，越贴边越快（线性），同时更新落点竖线 */
static void ChipDragTick(void)
{
    POINT p;
    int changed = 0, slot, sp = 0;
    const int zone = 48;
    if (!g_chipDragActive) return;
    GetCursorPos(&p);
    ScreenToClient(g_hwnd, &p);
    {
        int dl = p.x - g_rcChip.left;
        int dr = g_rcChip.right - p.x;
        if (dl < 0) dl = 0;          /* 已经拖到条子外面：按贴边算 */
        if (dr < 0) dr = 0;
        if (dl < zone) sp = -((zone - dl) * 10 / zone);        /* 1..10 px/拍 */
        else if (dr < zone) sp = (zone - dr) * 10 / zone;
    }
    if (sp < 0 && g_chipScroll > 0) {
        g_chipScroll += sp;
        if (g_chipScroll < 0) g_chipScroll = 0;
        changed = 1;
    } else if (sp > 0 && g_chipScroll < g_chipMaxScroll) {
        g_chipScroll += sp;
        if (g_chipScroll > g_chipMaxScroll) g_chipScroll = g_chipMaxScroll;
        changed = 1;
    }
    slot = ChipSlotAt(g_activeTab, p.x);
    if (slot != g_chipDropSlot) {
        g_chipDropSlot = slot;
        changed = 1;
    }
    if (changed) ChipBandUpdate();
}

/* 悬停 chip 的提示：名称 (条目数) */
static void ChipTipShow(HWND hwnd, int idx)
{
    TOOLINFOW ti;
    POINT p;
    wchar_t buf[96];
    int pg = g_activeTab;
    PodTab *tabs = TabArr(pg);
    int tc = *TabCntPtr(pg);
    if (!g_hwndChipTip || idx < 0 || idx > tc) return;
    if (idx == 0) swprintf(buf, 96, L"%s (%d)", tr(TR_TAB_ALL), TabObjCount(pg, 0));
    else swprintf(buf, 96, L"%s (%d)", tabs[idx - 1].name,
                  TabObjCount(pg, tabs[idx - 1].hash));
    /* 定位在光标右下（和其它按钮的系统 tooltip 一样）：压在 chip/cursor 上
     * 会让主窗口立刻收到 WM_MOUSELEAVE，提示藏了又显，闪个不停 */
    GetCursorPos(&p);
    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_TRACK | TTF_ABSOLUTE;
    ti.hwnd = hwnd;
    ti.uId = 1;
    ti.lpszText = buf;
    SendMessageW(g_hwndChipTip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
    SendMessageW(g_hwndChipTip, TTM_TRACKPOSITION, 0, MAKELPARAM(p.x + 16, p.y + 20));
    SendMessageW(g_hwndChipTip, TTM_TRACKACTIVATE, TRUE, (LPARAM)&ti);
}

static void ChipTipHide(void)
{
    TOOLINFOW ti;
    if (!g_hwndChipTip) return;
    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(ti);
    ti.hwnd = g_hwnd;
    ti.uId = 1;
    SendMessageW(g_hwndChipTip, TTM_TRACKACTIVATE, FALSE, (LPARAM)&ti);
}

/* 让当前选中分类可见（新建分类后调用，不参与鼠标离开等高频路径） */
static void ChipEnsureVisible(void)
{
    int left[MAX_TABS + 2], w[MAX_TABS + 2], n, avail;
    int pg = g_activeTab, cur = *TabCurPtr(pg);
    HDC dc;
    if (g_rcChip.right <= g_rcChip.left) return;
    dc = GetDC(g_hwnd);
    if (!dc) return;
    n = ChipLayout(pg, dc, left, w, MAX_TABS + 2);
    ReleaseDC(g_hwnd, dc);
    if (cur >= n) return;
    avail = g_rcChip.right - g_rcChip.left;
    if (left[cur] - g_chipScroll < 0)
        g_chipScroll = left[cur];
    else if (left[cur] + w[cur] - g_chipScroll > avail)
        g_chipScroll = left[cur] + w[cur] - avail;
    if (g_chipScroll < 0) g_chipScroll = 0;
    if (g_chipScroll > g_chipMaxScroll) g_chipScroll = g_chipMaxScroll;
    InvalidateRect(g_hwnd, &g_rcChip, FALSE);
}

/* 新建/改名/删除/清空分类后统一收尾 */
static void ChipRefresh(int pg, int keepSel)
{
    if (pg) FillRadioList();
    else if (keepSel) RefillPodsKeepSel();
    else FillPodcastsFromMemory();
    InvalidateRect(g_hwnd, &g_rcChip, FALSE);
    InvalidateRect(g_listPod, NULL, TRUE);
}

static void ChipNew(int pg)
{
    unsigned int h;
    int tc = *TabCntPtr(pg);
    PodTab *tabs = TabArr(pg);
    if (tc >= MAX_TABS) {
        MessageBoxTh(g_hwnd, tr(TR_TAB_MAX), L"LiteTune", MB_ICONINFORMATION);
        return;
    }
    g_ibName[0] = 0;
    if (!AskInputBox(tr(TR_TAB_NEW_TITLE), 6) || !g_ibName[0]) return;
    g_ibName[23] = 0;
    {
        char *u8 = WToU8(g_ibName);
        h = LastEpHash(u8 ? u8 : "");
        free(u8);
        h ^= (unsigned int)GetTickCount();
        if (!h) h = 0x9e3779b9u;
        while (TabIndexByHash(pg, h)) h += 0x9e3779b9u;   /* 撞了就换一个 */
    }
    tabs[tc].hash = h;
    wcsncpy(tabs[tc].name, g_ibName, 23);
    tabs[tc].name[23] = 0;
    *TabCntPtr(pg) = tc + 1;
    *TabCurPtr(pg) = tc + 1;    /* 建完直接切过去，方便拖条目进来 */
    ChipRefresh(pg, 0);
    ChipEnsureVisible();
}

static void ChipRenameAsk(int pg, int idx)
{
    PodTab *tabs = TabArr(pg);
    if (idx < 1 || idx > *TabCntPtr(pg)) return;
    wcsncpy(g_ibName, tabs[idx - 1].name, 23);
    g_ibName[23] = 0;
    if (!AskInputBox(tr(TR_TAB_RENAME_TITLE), 6) || !g_ibName[0]) return;
    g_ibName[23] = 0;
    wcsncpy(tabs[idx - 1].name, g_ibName, 23);
    tabs[idx - 1].name[23] = 0;
    InvalidateRect(g_hwnd, &g_rcChip, FALSE);
}

/* 清掉某个分类的全部绑定；返回清掉的条数 */
static int TabBindsDropFor(int pg, unsigned int h)
{
    TabBind *binds = TabBindArr(pg);
    int *bn = TabBindNPtr(pg);
    int i, n = 0;
    for (i = 0; i < *bn; ) {
        if (binds[i].tab == h) {
            memmove(&binds[i], &binds[i + 1], (*bn - i - 1) * sizeof(binds[0]));
            (*bn)--;
            n++;
        } else i++;
    }
    return n;
}

static void ChipDelete(int pg, int idx)
{
    PodTab *tabs = TabArr(pg);
    int *tc = TabCntPtr(pg), *cur = TabCurPtr(pg);
    unsigned int h;
    wchar_t msg[256];
    int i;
    if (idx < 1 || idx > *tc) return;
    h = tabs[idx - 1].hash;
    swprintf(msg, 256, tr(pg ? TR_RTAB_DEL_ASK_FMT : TR_TAB_DEL_ASK_FMT),
             tabs[idx - 1].name);
    if (MessageBoxTh(g_hwnd, msg, L"LiteTune", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    /* 绑定一起清：被删分类下的条目回到“全部” */
    TabBindsDropFor(pg, h);
    for (i = idx - 1; i < *tc - 1; i++) tabs[i] = tabs[i + 1];
    (*tc)--;
    if (*cur == idx) *cur = 0;
    else if (*cur > idx) (*cur)--;
    if (*cur > *tc) *cur = 0;
    g_chipScroll = 0;
    ChipRefresh(pg, 1);
}

static void ChipClear(int pg, int idx)
{
    if (idx < 1 || idx > *TabCntPtr(pg)) return;
    if (TabBindsDropFor(pg, TabArr(pg)[idx - 1].hash) > 0)
        SetStatusTemp(tr(pg ? TR_RTAB_CLEARED : TR_TAB_CLEARED));
    ChipRefresh(pg, 1);
}

/* chip 拖动排序：from/to 为 1..分类数 的分类序号 */
static void ChipMoveTo(int pg, int from, int to)
{
    PodTab *tabs = TabArr(pg);
    int *tc = TabCntPtr(pg), *cur = TabCurPtr(pg);
    PodTab tmp;
    unsigned int curHash;
    if (from < 1 || to < 1 || from > *tc || to > *tc || from == to) return;
    curHash = (*cur >= 1 && *cur <= *tc) ? tabs[*cur - 1].hash : 0;
    tmp = tabs[from - 1];
    if (from < to)
        memmove(&tabs[from - 1], &tabs[from], (to - from) * sizeof(PodTab));
    else
        memmove(&tabs[to], &tabs[to - 1], (from - to) * sizeof(PodTab));
    tabs[to - 1] = tmp;
    /* 当前分类跟着它的哈希走，跟顺序无关 */
    *cur = TabIndexByHash(pg, curHash);
    InvalidateRect(g_hwnd, &g_rcChip, FALSE);
}

static void LayoutControls(HWND hwnd);   /* 前置声明 */

/* 三面板像素宽度：简介隐藏时剧集吃掉简介那份宽度 */
static void PanelWidthsPx(int totalW, int *w1, int *w2, int *w3)
{
    *w1 = totalW * g_w1perm / 1000;
    if (g_descHidden) {
        /* 简介隐藏：剧集占据简介那份宽度，并连同原第二道缝隙一起占满，
         * 面板右缘与窗口右边距对齐（否则右侧会留下一条空白带） */
        *w2 = totalW - *w1 + GAP_W;
        *w3 = 0;
    } else {
        *w2 = totalW * g_w2perm / 1000;
        *w3 = totalW - *w1 - *w2;
    }
}

/* 返回 (x,y) 命中的分隔条；-1=未命中 */
static int SplitterHitTest(HWND hwnd, int x, int y)
{
    RECT rc;
    int W, H, totalW, w1, w2, w3, by, bh;
    int s1, s2;
    GetClientRect(hwnd, &rc);
    W = rc.right; H = rc.bottom;
    by = MARGIN + TOP_H + GAP_W;
    bh = H - by - MARGIN;
    by += 28;   /* 播客工具栏占去顶部 28px，分隔条只在列表区域生效 */
    if (y < by || y > by + bh - 28) return -1;
    totalW = W - 2*MARGIN - 2*GAP_W;
    PanelWidthsPx(totalW, &w1, &w2, &w3);
    s1 = MARGIN + w1 + GAP_W / 2;
    s2 = MARGIN + w1 + GAP_W + w2 + GAP_W / 2;
    if (abs(x - s1) <= 4) return 0;
    if (!g_descHidden && abs(x - s2) <= 4) return 1;   /* 简介隐藏时没有第二条分隔 */
    return -1;
}

/* 表头宽度 = max(ListView 窗口宽, 所有列总宽)。
 * 系统实现水平滚动的方式是把表头窗口整体左移，表头若只有可视区那么宽，
 * 移出去后右边会露出 ListView 底色（看起来像列文本被擦掉），而且那块
 * 区域不属于表头，怎么重画表头都盖不住。加宽到列总宽即可彻底覆盖 */
static void FitListViewHeader(HWND lv)
{
    HWND hdr = (HWND)SendMessageW(lv, LVM_GETHEADER, 0, 0);
    RECT hr, wr;
    int i, n, total = 0, target;
    if (!hdr) return;
    n = (int)SendMessageW(hdr, HDM_GETITEMCOUNT, 0, 0);
    for (i = 0; i < n; i++)
        total += (int)SendMessageW(lv, LVM_GETCOLUMNWIDTH, i, 0);
    GetWindowRect(hdr, &hr);
    GetWindowRect(lv, &wr);
    target = wr.right - wr.left;
    if (total > target) target = total;
    if (hr.right - hr.left == target) return;   /* 宽度没变就不折腾 */
    SetWindowPos(hdr, NULL, 0, 0, target, hr.bottom - hr.top,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

/* 冻结重绘的整体布局，拖动/缩放共用 */
static void ApplyLayout(HWND hwnd, int live)
{
    if (live) {
        SendMessageW(hwnd, WM_SETREDRAW, FALSE, 0);
        LayoutControls(hwnd);
        SendMessageW(hwnd, WM_SETREDRAW, TRUE, 0);
        RedrawWindow(hwnd, NULL, NULL,
            RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE |
            RDW_FRAME | RDW_UPDATENOW);
    } else {
        LayoutControls(hwnd);
    }
}

/* ================= 布局 ================= */
static void LayoutControls(HWND hwnd)
{
    RECT rc;
    int W, H;
    int by, bh, totalW, w1, w2, w3, x, gx, gw, gy, bx;
    int volW = 24, sw = 84, fmtX;

    GetClientRect(hwnd, &rc);
    W = rc.right; H = rc.bottom;

    /* 顶部播放区：边框由 WM_PAINT 绘制，控件向内缩。
     * 第1行状态跑马灯由 WM_PAINT 自绘，这里只管第2、3行。 */
    gx = MARGIN + 8;
    gw = W - 2*MARGIN - 16;

    gy = MARGIN + 6 + 22;
    MoveWindow(g_sldSeek, gx, gy, gw - 108, 22, TRUE);
    MoveWindow(g_stTime,  gx + gw - 104, gy + 2, 104, 18, TRUE);
    gy += 28;

    /* 第3行：上一曲/播放/下一曲/停止/播放模式/倍速/静音（间距统一 26，给格式串留空间） */
    bx = gx;
    MoveWindow(g_btnPrev,     bx, gy, 24, 24, TRUE); bx += 26;
    MoveWindow(g_btnPlay,     bx, gy, 24, 24, TRUE); bx += 26;
    MoveWindow(g_btnNext,     bx, gy, 24, 24, TRUE); bx += 26;
    MoveWindow(g_btnStop,     bx, gy, 24, 24, TRUE); bx += 26;
    MoveWindow(g_btnPlayMode, bx, gy, 24, 24, TRUE); bx += 26;
    MoveWindow(g_btnSpeed,    bx, gy, 46, 24, TRUE); bx += 48;
    MoveWindow(g_btnMute,     bx, gy, 24, 24, TRUE); bx += 26;
    /* 音量滑块固定宽 + 数字；格式串右靠齐，占满剩余空间 */
    fmtX = bx + sw + 4 + volW + 8;
    /* 音量滑块 24px：8px 蓝条居中，蓝条下方留出 4px 电平条（滑块内自绘，
     * 不再由父窗口画——父窗口会被滑块子窗口盖住，中间就空出一段） */
    MoveWindow(g_sldVol,   bx, gy, sw, 24, TRUE);
    MoveWindow(g_stVol,    bx + sw + 4, gy + 4, volW, 16, TRUE);
    MoveWindow(g_stFormat, fmtX, gy + 4, gx + gw - fmtX, 16, TRUE);

    by = MARGIN + TOP_H + GAP_W;
    bh = H - by - MARGIN;
    if (bh < 40) bh = 40;
    totalW = W - 2*MARGIN - 2*GAP_W;
    PanelWidthsPx(totalW, &w1, &w2, &w3);

    /* 播客 / 电台 tab 置于工具栏最左侧，随第一列缩放（同右侧简介/章节 tab 风格） */
    x = MARGIN;
    {
        int fixedBtns = 78;   /* +目录手机 三个 24px + 间距，共 3*24+2*3 = 78 */
        int avail = w1 - fixedBtns - 4;
        if (avail < 40) avail = 40;
        int tabW = avail / 2;
        MoveWindow(g_btnTabPod,   x,               by, tabW,           24, TRUE);
        MoveWindow(g_btnTabRadio, x + tabW + 2,    by, avail - tabW,   24, TRUE);
        MoveWindow(g_btnAdd, x + avail + 4,         by, 24, 24, TRUE);
        MoveWindow(g_btnDir, x + avail + 31,        by, 24, 24, TRUE);
        if (g_btnPhone) MoveWindow(g_btnPhone, x + avail + 58, by, 24, 24, TRUE);
    }
    /* 滚动条带预留：列表让出窄条宽度，自绘条放在旁边；
     * 内容不超范围时条会自动隐藏（SyncScrollBar），带子露出背景 */
    {
        int sbw = DSB_W, sbh = DSB_W;
        /* 面板边框由父窗口 WM_PAINT 统一绘制，控件一律在面板内缩 2px，
         * 滚条带收进边框内（亮/暗主题同一套边框，不再依赖控件自身样式） */
        g_rcPanel[0].left = x;           g_rcPanel[0].top = by + 28;
        g_rcPanel[0].right = x + w1;     g_rcPanel[0].bottom = by + bh;
        /* chip 条占住与剧集表头相同的纵向带，播客/电台列表下移到带子下沿，
         * 两栏第一行齐平（两页都有分类 chip 条） */
        {
            int hh = EpHeaderH();
            g_rcChip.left = x + 2;
            g_rcChip.top = by + 30;
            /* 条子铺到面板右缘：竖向滚动条从条子下沿才开始，不切掉 chip 条 */
            g_rcChip.right = x + w1 - 2;
            g_rcChip.bottom = by + 30 + hh;
            MoveWindow(g_listPod, x + 2, by + 30 + hh, w1 - sbw - 4, bh - 32 - hh, TRUE);
            if (g_vsPod) MoveWindow(g_vsPod, x + w1 - 2 - sbw, by + 30 + hh,
                                    sbw, bh - 32 - hh, TRUE);
            if (hh <= 0) SetRectEmpty(&g_rcChip);
        }
        /* 剧集工具栏与播客工具栏同基线，放在面板边框之外：
         * 右侧是收藏/缓存开关，左侧过滤框自动填满剩余宽度 */
        {
            int ex = x + w1 + GAP_W;
            int cx = ex + w2 - 24;   /* 缓存按钮右缘贴面板右缘，与播客工具栏同口径对齐 */
            if (g_btnCache)   MoveWindow(g_btnCache,   cx,      by, 24, 24, TRUE);
            if (g_btnFavOnly) MoveWindow(g_btnFavOnly, cx - 27, by, 24, 24, TRUE);
            if (g_editFilter) {
                int ex2 = cx - 27 - 6;
                int th = 16, etop;
                HDC dc = GetDC(g_editFilter);
                if (dc) {
                    TEXTMETRICW tm;
                    HFONT of = g_font ? (HFONT)SelectObject(dc, g_font) : NULL;
                    if (GetTextMetricsW(dc, &tm) && tm.tmHeight > 0) th = tm.tmHeight;
                    if (of) SelectObject(dc, of);
                    ReleaseDC(g_editFilter, dc);
                }
                /* 外框保持 24px 与按钮同高；编辑框缩到文字行高、在框内垂直居中，
                 * 文字与右侧方形按钮中心对齐。编辑框底色与工具栏一致，上下不留白条 */
                etop = by + (24 - th) / 2;
                MoveWindow(g_editFilter, ex + 2, etop, ex2 - (ex + 2), th, TRUE);
                SetRect(&g_rcFilterFrame, ex + 1, by, ex2 + 1, by + 24);
            } else {
                SetRectEmpty(&g_rcFilterFrame);
            }
        }
        x += w1 + GAP_W;
        g_rcPanel[1].left = x;           g_rcPanel[1].top = by + 28;
        g_rcPanel[1].right = x + w2;     g_rcPanel[1].bottom = by + bh;
        MoveWindow(g_listEp, x + 2, by + 30, w2 - sbw - 4, bh - sbh - 32, TRUE);
        FitListViewHeader(g_listEp);
        if (g_vsEp) MoveWindow(g_vsEp, x + w2 - 2 - sbw, by + 30, sbw, bh - sbh - 32, TRUE);
        if (g_hsEp) MoveWindow(g_hsEp, x + 2, by + bh - 2 - sbh, w2 - sbw - 4, sbh, TRUE);
        PositionLocateButton();
        x += w2 + GAP_W;
        if (g_descHidden) {
            SetRectEmpty(&g_rcPanel[2]);
            ShowWindow(g_editDesc, SW_HIDE);
            ShowWindow(g_listSub, SW_HIDE);
            ShowWindow(g_btnSubView, SW_HIDE);
            ShowWindow(g_btnSubChap, SW_HIDE);
            ShowWindow(g_btnSubTab, SW_HIDE);
            ShowWindow(g_btnSubOn, SW_HIDE);
            if (g_vsDesc) ShowWindow(g_vsDesc, SW_HIDE);
            if (g_vsSub) ShowWindow(g_vsSub, SW_HIDE);
            if (g_hsSub) ShowWindow(g_hsSub, SW_HIDE);
        } else {
            int contY = by + 30;
            int contH = bh - 32;
            int subBtnW = 24;   /* 方形字幕开关（图案），与 tab 同高，确保正方便于区分于切换 tab */
            int tabLeft = x + 2;
            int subX = x + w3 - subBtnW;   /* 方块右缘贴面板右缘，与播客工具栏同口径对齐 */
            int tabAreaW = subX - 2 - tabLeft; /* 三个 tab 均分剩余宽度，预留 2 个 2px 间隔 */
            int tabW = (tabAreaW - 4) / 3;
            if (tabW < 20) tabW = 20;
            /* 内容框顶边与另两列对齐（同为 by+28），按钮行放在工具栏基线 */
            g_rcPanel[2].left = x;           g_rcPanel[2].top = by + 28;
            g_rcPanel[2].right = x + w3;     g_rcPanel[2].bottom = by + bh;
            MoveWindow(g_btnSubView, tabLeft,                    by, tabW, 24, TRUE);
            MoveWindow(g_btnSubChap, tabLeft + tabW + 2,         by, tabW, 24, TRUE);
            MoveWindow(g_btnSubTab,  tabLeft + (tabW + 2) * 2,   by, tabW, 24, TRUE);
            MoveWindow(g_btnSubOn,   subX,                       by, subBtnW, 24, TRUE);
            ShowWindow(g_btnSubView, SW_SHOWNA);
            ShowWindow(g_btnSubChap, SW_SHOWNA);
            ShowWindow(g_btnSubTab, SW_SHOWNA);
            ShowWindow(g_btnSubOn, SW_SHOWNA);
            if (g_subInDesc != 0) {   /* 1=字幕 2=章节：都用共用列表 */
                /* 字幕列表模式：纵/横自绘条，原生横条已隐藏 */
                ShowWindow(g_editDesc, SW_HIDE);
                if (g_vsDesc) ShowWindow(g_vsDesc, SW_HIDE);
                MoveWindow(g_listSub, x + 2, contY, w3 - sbw - 4, contH - sbh, TRUE);
                ShowWindow(g_listSub, SW_SHOWNA);
                if (g_vsSub) {
                    MoveWindow(g_vsSub, x + w3 - 2 - sbw, contY, sbw, contH - sbh, TRUE);
                    ShowWindow(g_vsSub, SW_SHOWNA); SyncScrollBar(g_vsSub);
                    SetWindowPos(g_vsSub, HWND_TOP, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                }
                if (g_hsSub) {
                    MoveWindow(g_hsSub, x + 2, by + bh - 2 - sbh, w3 - sbw - 4, sbh, TRUE);
                    ShowWindow(g_hsSub, SW_SHOWNA); SyncScrollBar(g_hsSub);
                    SetWindowPos(g_hsSub, HWND_TOP, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                }
            } else {
                /* 简介模式 */
                ShowWindow(g_listSub, SW_HIDE);
                if (g_vsSub) ShowWindow(g_vsSub, SW_HIDE);
                if (g_hsSub) ShowWindow(g_hsSub, SW_HIDE);
                MoveWindow(g_editDesc, x + 2, contY, w3 - sbw - 4, contH, TRUE);
                if (g_vsDesc) {
                    MoveWindow(g_vsDesc, x + w3 - 2 - sbw, contY, sbw, contH, TRUE);
                    ShowWindow(g_vsDesc, SW_SHOWNA);
                    SyncScrollBar(g_vsDesc);
                    SetWindowPos(g_vsDesc, HWND_TOP, 0, 0, 0, 0,
                                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                }
                ShowWindow(g_editDesc, SW_SHOWNA);
            }
        }
    }
    /* 简介折叠按钮：贴在简介左缘中段；简介关闭后贴到剧集列表右缘中段 */
    if (g_btnDescTab) {
        RECT pr = g_rcPanel[g_descHidden ? 1 : 2];
        int tx, ty;
        if (g_descHidden) {
            /* 贴在竖向滚条左侧：跨在滚条上会挡住拖动，还会显得像残留物 */
            tx = pr.right - 2 - DSB_W - DESC_TAB_W;
        } else {
            /* 跨在简介左缘（一半在缝里） */
            tx = pr.left - DESC_TAB_W / 2;
        }
        ty = (pr.top + pr.bottom - DESC_TAB_H) / 2;
        g_rcDescTab.left = tx;             g_rcDescTab.top = ty;
        g_rcDescTab.right = tx + DESC_TAB_W; g_rcDescTab.bottom = ty + DESC_TAB_H;
        MoveWindow(g_btnDescTab, tx, ty, DESC_TAB_W, DESC_TAB_H, TRUE);
        SetWindowPos(g_btnDescTab, HWND_TOP, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (!g_descTabShown) ShowWindow(g_btnDescTab, SW_HIDE);
    }
}

/* ================= 字幕 UI ================= */
/* 把宽字符里的换行换成空格，供列表框单行显示 */
static wchar_t* SubFlatten(const wchar_t *s)
{
    wchar_t *out, *p;
    if (!s) return _wcsdup(L"");
    out = _wcsdup(s);
    if (!out) return NULL;
    for (p = out; *p; p++) if (*p == L'\n' || *p == L'\r') *p = L' ';
    return out;
}

/* 电台没有章节/字幕：章节 tab 与桌面字幕窗改为显示 ICY 实时曲目。
 * StreamTitle 常见形式就是 "艺术家 - 曲目"，拆不出艺术家就原样显示。 */
static int RadioLiveText(wchar_t *out, int cap)
{
    wchar_t artist[128], track[512];
    if (!out || cap <= 1) return 0;
    out[0] = 0;
    if (g_radioPlayIdx < 0 || g_radioPlayIdx >= g_radioCount) return 0;
    if (!g_icyCurTitle[0]) return 0;
    LbSplitTitle(g_icyCurTitle, artist, 128, track, 512);
    if (artist[0]) swprintf(out, cap, L"%s - %s", artist, track);
    else { wcsncpy(out, track, cap - 1); out[cap - 1] = 0; }
    return out[0] ? 1 : 0;
}

/* 刷新简介区字幕列表 + 按钮文案 + 外挂窗；当前字幕高亮并滚到可视区 */
static void SubRefreshUI(void)
{
    int i, maxW = 0;
    HDC dc = NULL;
    HGDIOBJ oldf = NULL;
    if (g_listSub) {
        dc = GetDC(g_listSub);
        if (dc) oldf = SelectObject(dc, g_font ? g_font : GetStockObject(DEFAULT_GUI_FONT));
        SendMessageW(g_listSub, LB_RESETCONTENT, 0, 0);
        for (i = 0; i < g_subCueCount; i++) {
            wchar_t *flat = SubFlatten(g_subCues[i].text);
            SIZE sz;
            SendMessageW(g_listSub, LB_ADDSTRING, 0, (LPARAM)(flat ? flat : L""));
            if (flat && dc && GetTextExtentPoint32W(dc, flat, lstrlenW(flat), &sz) &&
                sz.cx > maxW)
                maxW = sz.cx;
            free(flat);
        }
        /* 字幕/章节 tab 下没有数据时给一行占位提示，避免看起来像坏了。
         * 电台没有章节：章节 tab 直接显示正在播放的艺术家与曲目 */
        if (g_subCueCount == 0 && g_subInDesc != 0) {
            wchar_t live[700];
            const wchar_t *ph = tr(g_subInDesc == 2 ? TR_PH_CHAPTERS : TR_PH_SUBS);
            SIZE sz;
            if (g_subInDesc == 2 && RadioLiveText(live, 700)) ph = live;
            SendMessageW(g_listSub, LB_ADDSTRING, 0, (LPARAM)ph);
            /* 占位行宽度也要计入 maxW，否则自绘按 g_subTextW=0 裁剪，提示只剩一个字符 */
            if (dc && GetTextExtentPoint32W(dc, ph, lstrlenW(ph), &sz) && sz.cx > maxW)
                maxW = sz.cx;
        }
        if (dc) {
            if (oldf) SelectObject(dc, oldf);
            ReleaseDC(g_listSub, dc);
        }
        /* 横向滚动：只改自绘偏移重绘，不用控件原生横条（那会重影/乱码） */
        g_subTextW = maxW;
        g_subXOff = 0;
        {
            HDC mdc = GetDC(g_listSub);
            if (mdc) {
                HFONT f = (HFONT)SendMessageW(g_listSub, WM_GETFONT, 0, 0);
                HGDIOBJ of = SelectObject(mdc, f ? f : GetStockObject(DEFAULT_GUI_FONT));
                TEXTMETRICW tm;
                if (GetTextMetricsW(mdc, &tm))
                    SendMessageW(g_listSub, LB_SETITEMHEIGHT, 0,
                                 (WPARAM)(tm.tmHeight + 6));
                SelectObject(mdc, of);
                ReleaseDC(g_listSub, mdc);
            }
        }
        if (g_subCurIdx >= 0 && g_subCurIdx < g_subCueCount) {
            g_subNoSeek = 1;
            SendMessageW(g_listSub, LB_SETCURSEL, (WPARAM)g_subCurIdx, 0);
            SendMessageW(g_listSub, LB_SETTOPINDEX, (WPARAM)g_subCurIdx, 0);
            g_subNoSeek = 0;
        }
        if (IsWindowVisible(g_listSub)) {
            SyncScrollBar(g_vsSub);
            SyncScrollBar(g_hsSub);
        }
        InvalidateRect(g_listSub, NULL, TRUE);
    }
    if (g_btnSubView) {
        SetWindowTextW(g_btnSubView, tr(TR_SUB_VIEW_DESC));
        InvalidateRect(g_btnSubView, NULL, TRUE);   /* tab 高亮只在自绘里，需重画 */
    }
    if (g_btnSubTab) {
        SetWindowTextW(g_btnSubTab, tr(TR_SUB_VIEW_LIST));
        InvalidateRect(g_btnSubTab, NULL, TRUE);
    }
    if (g_btnSubChap) {
        SetWindowTextW(g_btnSubChap, tr(TR_SUB_VIEW_CHAPTERS));
        InvalidateRect(g_btnSubChap, NULL, TRUE);
    }
    if (g_btnSubOn) {
        SetWindowTextW(g_btnSubOn, tr(g_subEnabled ? TR_SUB_ON : TR_SUB_OFF));
        InvalidateRect(g_btnSubOn, NULL, TRUE);
    }
    SubUpdateBar();
}

/* 播放进度联动：根据当前秒数更新高亮字幕（由 100ms 定时器调用） */
static void SubTick(double sec)
{
    /* 刚手动跳到某条字幕时，播放器位置可能还是旧值（seek 异步生效），
     * 此时若按位置重算，会把 g_subCurIdx 拉回旧条目，导致下一次滚轮从错位置起算 */
    if (GetTickCount() - g_subSeekTick < 250) return;
    int idx = SubCueIndexAt(sec);
    if (idx != g_subCurIdx) {
        g_subCurIdx = idx;
        if (idx >= 0) g_subShownIdx = idx;
        if (g_listSub && IsWindowVisible(g_listSub) && idx >= 0) {
            HideSubTip();   /* 列表要滚动了，收掉停在旧行上的提示 */
            g_subNoSeek = 1;
            SendMessageW(g_listSub, LB_SETCURSEL, (WPARAM)idx, 0);
            SendMessageW(g_listSub, LB_SETTOPINDEX, (WPARAM)idx, 0);
            g_subNoSeek = 0;
            SyncScrollBar(g_vsSub);
        }
        SubUpdateBar();
    }
}

/* 点击字幕列表某行 → 跳转到该字幕开始时间 */
static void SubListSeek(int idx)
{
    if (idx < 0 || idx >= g_subCueCount) return;
    g_subShownIdx = idx;
    g_subSeekTick = GetTickCount();
    PlayerSeekToSec(g_subCues[idx].start);
}

/* ================= 外挂置顶字幕窗（桌面歌词式） ================= */
static POINT g_barDragStart = {0,0};
static POINT g_barDragWin   = {0,0};
static int   g_barMoved = 0;
static int   g_barHoverBtn = -1;   /* 悬停的控制条按钮，-1=无 */
static int   g_barShow = 0;        /* 光标在控制区内：显示控制条（音量条也算） */
static int   g_barVolDrag = 0;     /* 正在拖音量条，此时按下/移动不移动窗口 */
static int   g_barTracking = 0;    /* 已在等 WM_MOUSELEAVE */

/* 悬停控制条（迷你播放器）：音量 + -15 / +15 / ⏯ / ★ / ✕，右上角一排；
 * 音量条在按钮左侧，宽度固定，避免把整条拉满盖住字幕 */
#define BAR_BTN_N    5
#define BAR_BTN_W    24
#define BAR_BTN_H    24
#define BAR_VOL_ICON 14   /* 扬声器图标宽度 */
#define BAR_VOL_H    8    /* 音量条粗细（与主界面音量条同款实心圆角条） */
#define BAR_VOL_W    64   /* 音量条宽度上限 */

/* 圆角填充小按钮，避免方块底色看起来"被拉长" */
static void FillRoundRect(HDC dc, const RECT *b, COLORREF fill, int rad)
{
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pn = CreatePen(PS_SOLID, 1, fill);
    HGDIOBJ ob = SelectObject(dc, br);
    HGDIOBJ op = SelectObject(dc, pn);
    RoundRect(dc, b->left, b->top, b->right, b->bottom, rad, rad);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(br);
    DeleteObject(pn);
}

/* 字幕窗整窗圆角（region 由系统接管，重设时旧的会自动释放） */
static void SubBarRound(HWND h)
{
    RECT rc;
    if (!GetClientRect(h, &rc) || rc.right <= 0 || rc.bottom <= 0) return;
    SetWindowRgn(h, CreateRoundRectRgn(0, 0, rc.right + 1, rc.bottom + 1, 14, 14), TRUE);
}

static RECT BarBtnRect(const RECT *rc, int i)
{
    RECT r;
    int x = rc->right - 6 - (BAR_BTN_N - i) * (BAR_BTN_W + 2) + 2;
    SetRect(&r, x, rc->top + 4, x + BAR_BTN_W, rc->top + 4 + BAR_BTN_H);
    return r;
}

/* 命中的按钮下标，-1=不在任何按钮上 */
static int BarBtnAt(const RECT *rc, POINT pt)
{
    int i;
    for (i = 0; i < BAR_BTN_N; i++) {
        RECT b = BarBtnRect(rc, i);
        if (PtInRect(&b, pt)) return i;
    }
    return -1;
}

/* 音量条：按钮左侧固定宽度一段，与按钮同高居中对齐；窗口太窄时返回空矩形（不画也不响应） */
static RECT BarVolRect(const RECT *rc)
{
    RECT b = BarBtnRect(rc, 0), r;
    int x0 = rc->left + 8 + BAR_VOL_ICON + 4;
    int x1 = b.left - 10;
    SetRectEmpty(&r);
    if (x1 - x0 < 20) return r;
    if (x1 - x0 > BAR_VOL_W) x0 = x1 - BAR_VOL_W;   /* 上限 64px，不铺满整条 */
    r.left = x0;
    r.right = x1;
    r.top = b.top + BAR_BTN_H / 2 - BAR_VOL_H / 2;
    r.bottom = r.top + BAR_VOL_H;
    return r;
}

/* 悬停控制区整体范围：光标落在其中就显示控制条（含音量条与扬声器图标） */
static RECT BarCtrlRect(const RECT *rc)
{
    RECT b = BarBtnRect(rc, 0), v = BarVolRect(rc), r;
    SetRect(&r, rc->left + 6, b.top - 2, rc->right - 2, b.bottom + 2);
    if (!IsRectEmpty(&v) && v.left - 24 < r.left) r.left = v.left - 24;   /* 含扬声器图标 */
    return r;
}

/* 命中音量条（纵向放宽，便于抓取） */
static int BarVolAt(const RECT *rc, POINT pt)
{
    RECT v = BarVolRect(rc), z;
    if (IsRectEmpty(&v)) return 0;
    z = v;
    InflateRect(&z, 4, 7);
    return PtInRect(&z, pt);
}

/* 按横坐标把音量映射到 0..100；走 SetVolumeValue 统一路径（解除静音、同步滑块） */
static void BarSetVolFromX(const RECT *rc, int x)
{
    RECT v = BarVolRect(rc);
    int span = v.right - v.left;
    int val;
    if (span <= 0) return;
    val = (int)((long long)(x - v.left) * 100 / span);
    if (val < 0) val = 0;
    if (val > 100) val = 100;
    if (val != g_volume) SetVolumeValue(val);
}

/* 小扬声器图标：提示左侧这段是可拖动的音量条 */
static void DrawSpkIcon(HDC dc, const RECT *b, COLORREF col)
{
    int cy = (b->top + b->bottom) / 2;
    int w = b->right - b->left;
    POINT p[6];
    HBRUSH br = CreateSolidBrush(col);
    HGDIOBJ ob = SelectObject(dc, br);
    HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
    p[0].x = b->left;              p[0].y = cy - 2;
    p[1].x = b->left + w / 3;      p[1].y = cy - 2;
    p[2].x = b->left + w * 2 / 3;  p[2].y = cy - 6;
    p[3].x = b->left + w * 2 / 3;  p[3].y = cy + 6;
    p[4].x = b->left + w / 3;      p[4].y = cy + 2;
    p[5].x = b->left;              p[5].y = cy + 2;
    Polygon(dc, p, 6);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(br);
}

/* 控制条星标的目标剧集：正在播放优先，否则选中的那集；
 * 已缓存视图只有本地文件，按哈希找回原剧集才能对上收藏表 */
static Episode* BarFavEp(Podcast **outPod)
{
    Podcast *p = NULL;
    Episode *e = PlayingEpisode(&p);
    if (!e) e = SelectedEpisode(&p);
    if (!e) return NULL;
    if (e->localFile) {
        Episode *src = e->cacheHash ? FindEpByCacheHash(e->cacheHash, &p) : NULL;
        if (!src) return NULL;
        e = src;
    }
    if (!p || !p->feedUrl || !e->url) return NULL;
    if (outPod) *outPod = p;
    return e;
}

/* 当前星标状态：1=已收藏 0=未收藏（没有可收藏的剧集时也返回 0，星标画成空心） */
static int BarFavOn(void)
{
    Podcast *p = NULL;
    Episode *e = BarFavEp(&p);
    return (e && FavHas(LastEpHash(p->feedUrl), e->url)) ? 1 : 0;
}

/* 星标点击：收藏/取消收藏当前剧集，与列表右键同一套收藏表 */
static void ToggleBarFav(void)
{
    Podcast *p = NULL;
    Episode *e = BarFavEp(&p);
    unsigned int h;
    int on;
    if (!e) return;
    h = LastEpHash(p->feedUrl);
    on = FavHas(h, e->url);
    FavSet(h, e->url, on ? 0 : 1);
    SetStatusTemp(tr(on ? TR_FAV_OFF : TR_FAV_ON));
    if (g_favOnly) {
        FillEpisodeList();
        SyncScrollBar(g_vsEp);
    } else if (g_curPod >= 0 && g_curPod < g_podCount && &g_pods[g_curPod] == p) {
        /* 列表标题的 ★ 前缀要跟着变：只在当前视图正显示该播客时刷那一行 */
        int i, row = -1;
        for (i = 0; i < p->epCount; i++)
            if (&p->eps[i] == e) break;
        if (i < p->epCount) row = RowOfEpIdx(i);
        if (row >= 0) {
            LVITEMW li;
            ZeroMemory(&li, sizeof(li));
            li.mask = LVIF_TEXT;
            li.iItem = row;
            li.iSubItem = 0;
            li.pszText = (wchar_t*)EpListTitle(p, i);
            SendMessageW(g_listEp, LVM_SETITEMW, 0, (LPARAM)&li);
        }
    }
}

/* 拿到要显示的字幕文本：当前条目；字幕间隙时沿用上一条，不要跳回第一条 */
static const wchar_t* SubBarText(void)
{
    if (g_subBarKind == 2 && g_radioPlayIdx >= 0) {
        /* 电台：章节态显示正在播放的艺术家与曲目 */
        static wchar_t live[700];
        if (RadioLiveText(live, 700)) return live;
    }
    if (g_subCurIdx >= 0 && g_subCurIdx < g_subCueCount)
        return g_subCues[g_subCurIdx].text;
    if (g_subShownIdx >= 0 && g_subShownIdx < g_subCueCount)
        return g_subCues[g_subShownIdx].text;
    return NULL;
}

/* 去掉 Win11 给顶层窗口自动描的 1px 边框（点击/失焦时会出现白边） */
static void BarNoDwmBorder(HWND h)
{
    typedef HRESULT (WINAPI *PFN_DwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);
    HMODULE m = LoadLibraryW(L"dwmapi.dll");
    if (!m) return;
    {
        PFN_DwmSetWindowAttribute f =
            (PFN_DwmSetWindowAttribute)GetProcAddress(m, "DwmSetWindowAttribute");
        if (f) {
            DWORD round = 1;            /* DWMWCP_DONOTROUND */
            DWORD none  = 0xFFFFFFFE;   /* DWMWA_COLOR_NONE */
            f(h, 33, &round, sizeof(round));   /* DWMWA_WINDOW_CORNER_PREFERENCE */
            f(h, 34, &none,  sizeof(none));    /* DWMWA_BORDER_COLOR */
        }
    }
    FreeLibrary(m);
}

static LRESULT CALLBACK SubBarProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;   /* 背景在 WM_PAINT 里铺，拖动该窗口不闪 */
    case WM_NCACTIVATE:
        return TRUE;   /* 不画激活/失焦边框（右侧截图的白边） */
    case WM_NCPAINT:
        return 0;      /* 无边框可画，避免系统补画 1px 描边 */
    case WM_NCCALCSIZE:
        /* 客户区铺满整个窗口：去掉 WS_THICKFRAME 画出的系统边框
         * （暗色下是顶端那条白条），缩放仍在 WM_NCHITTEST 里自己做 */
        return 0;
    case WM_NCHITTEST: {
        POINT p;
        RECT rc;
        int m = 5, x, y;
        GetCursorPos(&p);
        GetWindowRect(hwnd, &rc);
        x = p.x - rc.left; y = p.y - rc.top;
        if (y < m) return (x < m) ? HTTOPLEFT : (x >= rc.right - rc.left - m ? HTTOPRIGHT : HTTOP);
        if (y >= rc.bottom - rc.top - m)
            return (x < m) ? HTBOTTOMLEFT : (x >= rc.right - rc.left - m ? HTBOTTOMRIGHT : HTBOTTOM);
        if (x < m) return HTLEFT;
        if (x >= rc.right - rc.left - m) return HTRIGHT;
        return HTCLIENT;
    }
    case WM_SIZE:
        SubBarRound(hwnd);   /* 缩放后重设圆角 region */
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc, inner;
        HFONT hf, old;
        int h;
        const wchar_t *txt = SubBarText();
        GetClientRect(hwnd, &rc);
        SetBkMode(hdc, TRANSPARENT);
        if (!txt || !txt[0]) {
            /* 无当前条目：有数据只是还没播到第一句（或未播放），显示对应剧集标题；
             * 完全没有数据才按最近查看的 tab 提示“没有字幕/章节” */
            Episode *se = NULL;
            if (g_subCueCount > 0) {
                se = PlayingEpisode(NULL);
                if (!se) se = SelectedEpisode(NULL);
            }
            txt = (se && se->title) ? se->title
                  : tr(g_subBarKind == 2 ? TR_PH_CHAPTERS : TR_PH_SUBS);
        }
        {
            HBRUSH br = CreateSolidBrush(ThPanel());
            FillRect(hdc, &rc, br);
            DeleteObject(br);
        }
        {
            /* 1px 边框，圆角与窗口 region 的 14px 对齐 */
            HBRUSH ob = (HBRUSH)SelectObject(hdc, GetStockObject(NULL_BRUSH));
            HPEN pn = CreatePen(PS_SOLID, 1, ThBtnBorder());
            HGDIOBJ op = SelectObject(hdc, pn);
            RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 14, 14);
            SelectObject(hdc, ob);
            SelectObject(hdc, op);
            DeleteObject(pn);
        }
        if (txt && txt[0]) {
            /* 基准字号由窗口高度决定：默认正好装下 2 行，字号在不同句子间保持一致 */
            int textH = 0, base, ly;
            RECT dr;
            inner = rc;
            InflateRect(&inner, -10, -6);
            ly = inner.bottom - inner.top;
            base = ly * 5 / 12;          /* ≈ 2.4 倍行高放两行 */
            if (base < 11) base = 11;
            if (base > 72) base = 72;
            for (h = base; h >= 11; h--) {
                RECT cr = inner;
                hf = CreateFontW(-h, 0, 0, 0, FW_NORMAL, 0, 0, 0,
                                 DEFAULT_CHARSET, 0, 0, DEFAULT_QUALITY, 0, L"Microsoft YaHei UI");
                old = (HFONT)SelectObject(hdc, hf);
                DrawTextW(hdc, txt, -1, &cr, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
                SelectObject(hdc, old);
                DeleteObject(hf);
                textH = cr.bottom - cr.top;
                if (textH <= inner.bottom - inner.top) break;
            }
            if (h < 11) h = 11;
            hf = CreateFontW(-h, 0, 0, 0, FW_NORMAL, 0, 0, 0,
                             DEFAULT_CHARSET, 0, 0, DEFAULT_QUALITY, 0, L"Microsoft YaHei UI");
            old = (HFONT)SelectObject(hdc, hf);
            SetTextColor(hdc, ThText());
            /* DT_VCENTER 对多行文本无效，手动居中 */
            dr = inner;
            if (textH > 0 && textH < inner.bottom - inner.top)
                dr.top += (inner.bottom - inner.top - textH) / 2;
            DrawTextW(hdc, txt, -1, &dr,
                      DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
            SelectObject(hdc, old);
            DeleteObject(hf);
        }
        if (g_barShow) {
            /* 悬停时右上角出现迷你控制条：音量 + -15 / +15 / ⏯ / ★ / ✕ */
            RECT vr = BarVolRect(&rc);
            int i;
            if (!IsRectEmpty(&vr)) {
                RECT ir;
                HBRUSH tb, ab;
                HGDIOBJ ob, op;
                int fill;
                /* 扬声器图标紧贴音量条左侧（不是窗口左缘），否则中间一长段空白 */
                SetRect(&ir, vr.left - 6 - BAR_VOL_ICON, vr.top - 3,
                        vr.left - 6, vr.bottom + 3);
                DrawSpkIcon(hdc, &ir, ThText());
                tb = CreateSolidBrush(ThTrack());
                ob = SelectObject(hdc, tb);
                op = SelectObject(hdc, GetStockObject(NULL_PEN));
                RoundRect(hdc, vr.left, vr.top, vr.right, vr.bottom, BAR_VOL_H, BAR_VOL_H);
                fill = vr.left + (int)((long long)(vr.right - vr.left) * g_volume / 100);
                if (fill > vr.left + 4) {
                    ab = CreateSolidBrush(ThAccent());
                    SelectObject(hdc, ab);
                    RoundRect(hdc, vr.left, vr.top, fill, vr.bottom, BAR_VOL_H, BAR_VOL_H);
                    DeleteObject(ab);
                }
                SelectObject(hdc, op);
                SelectObject(hdc, ob);
                DeleteObject(tb);
            }
            for (i = 0; i < BAR_BTN_N; i++) {
                RECT b = BarBtnRect(&rc, i);
                int cx, cy;
                if (i == g_barHoverBtn) FillRoundRect(hdc, &b, ThFlyHover(), 10);
                cx = (b.left + b.right) / 2;
                cy = (b.top + b.bottom) / 2;
                if (i == 0 || i == 1) {
                    /* -15 / +15 秒：文字按钮 */
                    HFONT f = CreateFontW(-10, 0, 0, 0, FW_NORMAL, 0, 0, 0,
                                          DEFAULT_CHARSET, 0, 0, DEFAULT_QUALITY, 0, L"Segoe UI");
                    HFONT of = (HFONT)SelectObject(hdc, f);
                    SetTextColor(hdc, ThText());
                    DrawTextW(hdc, i == 0 ? L"-15" : L"+15", -1, &b,
                              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(hdc, of);
                    DeleteObject(f);
                } else if (i == 2) {
                    HBRUSH pb = CreateSolidBrush(ThText());
                    if (g_playState == 1) {   /* 播放中 → 暂停图标 */
                        RECT r1, r2;
                        SetRect(&r1, cx - 5, cy - 5, cx - 1, cy + 5);
                        SetRect(&r2, cx + 1, cy - 5, cx + 5, cy + 5);
                        FillRect(hdc, &r1, pb);
                        FillRect(hdc, &r2, pb);
                    } else {                  /* 暂停/停止 → 播放三角 */
                        POINT p[3];
                        HGDIOBJ obr = SelectObject(hdc, pb);
                        p[0].x = cx - 4; p[0].y = cy - 6;
                        p[1].x = cx - 4; p[1].y = cy + 6;
                        p[2].x = cx + 6; p[2].y = cy;
                        Polygon(hdc, p, 3);
                        SelectObject(hdc, obr);
                    }
                    DeleteObject(pb);
                } else if (i == 3) {
                    /* 星标：已收藏黄色实心，未收藏镂空（与主界面收藏开关同一个黄） */
                    static const COLORREF STAR_ON = RGB(255, 190, 60);
                    int on = BarFavOn();
                    POINT sp[10];
                    HPEN pen = CreatePen(PS_SOLID, 1, on ? STAR_ON : ThDim());
                    HGDIOBJ op = SelectObject(hdc, pen);
                    int k;
                    for (k = 0; k < 10; k++) {
                        double a = (-90.0 + k * 36.0) * 3.14159265358979 / 180.0;
                        int rad = (k & 1) ? 3 : 8;
                        sp[k].x = cx + (int)(rad * cos(a));
                        sp[k].y = cy + (int)(rad * sin(a));
                    }
                    if (on) {
                        HBRUSH sb = CreateSolidBrush(STAR_ON);
                        HGDIOBJ ob = SelectObject(hdc, sb);
                        Polygon(hdc, sp, 10);
                        SelectObject(hdc, ob);
                        DeleteObject(sb);
                    } else {
                        HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
                        Polygon(hdc, sp, 10);
                        SelectObject(hdc, ob);
                    }
                    SelectObject(hdc, op);
                    DeleteObject(pen);
                } else {
                    HPEN pen = CreatePen(PS_SOLID, 2, ThText());
                    HGDIOBJ op = SelectObject(hdc, pen);
                    int s = 7;
                    MoveToEx(hdc, b.left + s, b.top + s, NULL);
                    LineTo(hdc, b.right - s, b.bottom - s);
                    MoveToEx(hdc, b.right - s, b.top + s, NULL);
                    LineTo(hdc, b.left + s, b.bottom - s);
                    SelectObject(hdc, op);
                    DeleteObject(pen);
                }
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_RBUTTONUP:
        PauseResume();           /* 右键：暂停/继续 */
        return 0;
    case WM_LBUTTONDOWN: {
        POINT cur;
        RECT rc;
        GetClientRect(hwnd, &rc);
        cur.x = GET_X_LPARAM(lParam);
        cur.y = GET_Y_LPARAM(lParam);
        if (g_barShow && BarVolAt(&rc, cur)) {
            /* 音量条：按下即设值、拖动连续调；这段不参与窗口拖动 */
            g_barVolDrag = 1;
            g_barMoved = 1;
            SetCapture(hwnd);
            BarSetVolFromX(&rc, cur.x);
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        SetCapture(hwnd);
        GetCursorPos(&g_barDragStart);
        {
            RECT r;
            GetWindowRect(hwnd, &r);
            g_barDragWin.x = r.left; g_barDragWin.y = r.top;
        }
        g_barMoved = 0;
        return 0;
    }
    case WM_MOUSEMOVE:
        if (g_barVolDrag) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            BarSetVolFromX(&rc, (int)(short)LOWORD(lParam));
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        if (!(wParam & MK_LBUTTON)) {
            POINT cur;
            RECT rc, band;
            int hov, show;
            GetCursorPos(&cur);
            ScreenToClient(hwnd, &cur);
            GetClientRect(hwnd, &rc);
            band = BarCtrlRect(&rc);
            show = PtInRect(&band, cur) ? 1 : 0;
            hov = show ? BarBtnAt(&rc, cur) : -1;
            if (hov != g_barHoverBtn || show != g_barShow) {
                g_barHoverBtn = hov;
                g_barShow = show;
                InvalidateRect(hwnd, NULL, FALSE);
            }
            if (!g_barTracking) {
                TRACKMOUSEEVENT tme;
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                tme.dwHoverTime = 0;
                TrackMouseEvent(&tme);
                g_barTracking = 1;
            }
        }
        if (wParam & MK_LBUTTON) {
            POINT cur;
            GetCursorPos(&cur);
            if (abs(cur.x - g_barDragStart.x) + abs(cur.y - g_barDragStart.y) > 3)
                g_barMoved = 1;
            if (g_barMoved)
                SetWindowPos(hwnd, HWND_TOPMOST,
                    g_barDragWin.x + (cur.x - g_barDragStart.x),
                    g_barDragWin.y + (cur.y - g_barDragStart.y),
                    0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    case WM_MOUSELEAVE:
        g_barTracking = 0;
        /* 拖音量时鼠标移出窗口仍在捕获中，控制条不能收起，否则拖到一半就断 */
        if (!g_barVolDrag && (g_barHoverBtn >= 0 || g_barShow)) {
            g_barHoverBtn = -1;
            g_barShow = 0;
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    case WM_LBUTTONUP: {
        POINT cur;
        RECT rc;
        int btn;
        if (g_barVolDrag) {   /* 音量拖动结束：不再走按钮/拖动判定 */
            g_barVolDrag = 0;
            ReleaseCapture();
            return 0;
        }
        ReleaseCapture();
        GetCursorPos(&cur);
        ScreenToClient(hwnd, &cur);
        GetClientRect(hwnd, &rc);
        btn = BarBtnAt(&rc, cur);
        if (!g_barMoved && btn >= 0) {
            if (btn == 0) {
                PostMessageW(g_hwnd, WM_APP_REMOTE_SEEK, 0, 0);   /* 后退 15s */
            } else if (btn == 1) {
                PostMessageW(g_hwnd, WM_APP_REMOTE_SEEK, 1, 0);   /* 前进 15s */
            } else if (btn == 2) {
                PauseResume();
            } else if (btn == 3) {
                ToggleBarFav();   /* 星标：收藏/取消收藏当前剧集 */
            } else {
                /* 点叉叉：关闭外挂字幕（等同关闭按钮） */
                ShowWindow(hwnd, SW_HIDE);
                g_subEnabled = 0;
                if (g_btnSubOn) SetWindowTextW(g_btnSubOn, tr(TR_SUB_OFF));
            }
            InvalidateRect(hwnd, NULL, TRUE);   /* 播放/暂停、星标随状态刷新 */
        } else if (!g_barMoved && g_subCurIdx >= 0 && g_subCurIdx < g_subCueCount) {
            PlayerSeekToSec(g_subCues[g_subCurIdx].start);
        }
        g_barHoverBtn = -1;
        return 0;
    }
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        {
            /* 光标在音量条上：滚轮调音量（每次 5） */
            POINT cur;
            RECT rc;
            GetCursorPos(&cur);
            ScreenToClient(hwnd, &cur);
            GetClientRect(hwnd, &rc);
            if (BarVolAt(&rc, cur)) {
                int v = g_volume + (delta > 0 ? 5 : -5);
                if (v < 0) v = 0;
                if (v > 100) v = 100;
                if (v != g_volume) {
                    SetVolumeValue(v);
                    InvalidateRect(hwnd, NULL, FALSE);
                }
                return 0;
            }
        }
        /* 滚轮切换上/下一条字幕并跳转。
         * 锚点用“上次显示的那条”：两条字幕之间的空隙里 g_subCurIdx 是 -1，
         * 若按 0 起算，上滚会把 idx 夹到 0 而 seek 到第 1 条（通常是 00:00），
         * 表现为莫名跳回音频开头。 */
        {
            int idx = g_subCurIdx >= 0 ? g_subCurIdx : g_subShownIdx;
            if (idx < 0 || idx >= g_subCueCount) return 0;
            idx += (delta > 0) ? -1 : 1;
            if (idx < 0) idx = 0;
            if (idx >= g_subCueCount) idx = g_subCueCount - 1;
            g_subCurIdx = idx; g_subShownIdx = idx;
            g_subSeekTick = GetTickCount();
            PlayerSeekToSec(g_subCues[idx].start);
            InvalidateRect(hwnd, NULL, TRUE);
        }
        return 0;
    }
    case WM_EXITSIZEMOVE: {
        /* 拖完/缩放完记住位置和大小（退出时 SaveConfig 落盘） */
        RECT r;
        if (GetWindowRect(hwnd, &r)) {
            g_subX = r.left;  g_subY = r.top;
            g_subW = r.right - r.left;  g_subH = r.bottom - r.top;
        }
        return 0;
    }
    case WM_CLOSE:
        /* 关闭即隐藏（保留位置/尺寸），并同步字幕开关状态 */
        ShowWindow(hwnd, SW_HIDE);
        g_subEnabled = 0;
        if (g_btnSubOn) SetWindowTextW(g_btnSubOn, tr(TR_SUB_OFF));
        return 0;
    case WM_DESTROY:
        if (g_hwndSubBar == hwnd) g_hwndSubBar = NULL;
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* 字幕窗位置收敛到可见工作区：换显示器/改分辨率后旧坐标可能完全落在屏幕外，
 * 表现为“字幕有数据但看不到窗口” */
static void ClampBarRect(int *px, int *py, int w, int h)
{
    RECT wr;
    HMONITOR mon;
    MONITORINFO mi;
    RECT wa;

    SetRect(&wr, *px, *py, *px + w, *py + h);
    mon = MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST);
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return;
    wa = mi.rcWork;
    if (w > wa.right - wa.left) w = wa.right - wa.left;
    if (h > wa.bottom - wa.top) h = wa.bottom - wa.top;
    if (wr.right <= wa.left || wr.left >= wa.right ||
        wr.bottom <= wa.top || wr.top >= wa.bottom) {
        /* 完全在屏幕外：回到该屏右下角 */
        *px = wa.right - w - 40;
        *py = wa.bottom - h - 60;
    }
    if (*px < wa.left) *px = wa.left;
    if (*py < wa.top) *py = wa.top;
    if (*px + w > wa.right) *px = wa.right - w;
    if (*py + h > wa.bottom) *py = wa.bottom - h;
}

/* 控制外挂字幕窗的创建/显隐/重绘；g_subEnabled=0 时隐藏但不销毁（保留位置） */
static void SubUpdateBar(void)
{
    if (g_subEnabled) {
        if (!g_hwndSubBar) {
            int sw = GetSystemMetrics(SM_CXSCREEN);
            int sh = GetSystemMetrics(SM_CYSCREEN);
            int x = (g_subW > 0) ? g_subX : sw - 360;
            int y = (g_subH > 0) ? g_subY : sh - 180;
            int w = (g_subW > 0) ? g_subW : 340;
            int h = (g_subH > 0) ? g_subH : 90;
            ClampBarRect(&x, &y, w, h);
            g_hwndSubBar = CreateWindowExW(
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                SUBBAR_CLASS, L"",
                WS_POPUP | WS_THICKFRAME | WS_CLIPSIBLINGS,
                x, y, w, h,
                NULL, NULL, GetModuleHandleW(NULL), NULL);   /* 无属主：主窗口最小化不牵连字幕窗 */
            if (g_hwndSubBar) BarNoDwmBorder(g_hwndSubBar);
            if (g_hwndSubBar) SubBarRound(g_hwndSubBar);
        }
        ShowWindow(g_hwndSubBar, SW_SHOWNA);
        InvalidateRect(g_hwndSubBar, NULL, TRUE);
    } else if (g_hwndSubBar) {
        ShowWindow(g_hwndSubBar, SW_HIDE);
    }
}

/* ================= 简介折叠按钮 ================= */
/* 悬停才出现的窄条按钮：简介显示时贴在左缘画 ›，点击收起简介；
 * 收起后贴到剧集右缘画 ‹，点击恢复。只走鼠标，不进 Tab 焦点链。 */
static void DescTabShow(int show)
{
    if (!g_btnDescTab || show == g_descTabShown) return;
    g_descTabShown = show;
    ShowWindow(g_btnDescTab, show ? SW_SHOWNA : SW_HIDE);
    if (show) {
        SetWindowPos(g_btnDescTab, HWND_TOP, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        InvalidateRect(g_btnDescTab, NULL, TRUE);
    }
}

/* 每次定时器触发：光标靠近按钮（矩形外扩一圈）才显示 */
static void DescTabHoverTick(HWND hwnd)
{
    POINT p;
    RECT z;
    int nearIt = 0;
    if (!g_btnDescTab) return;
    if (IsIconic(hwnd) || !IsWindowVisible(hwnd)) nearIt = 0;
    else if (!IsRectEmpty(&g_rcDescTab) && GetCursorPos(&p)) {
        ScreenToClient(hwnd, &p);
        z = g_rcDescTab;
        InflateRect(&z, 16, 14);
        nearIt = PtInRect(&z, p);
    }
    DescTabShow(nearIt);
}

static LRESULT CALLBACK DescTabProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)wp;
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(NULL, IDC_HAND));
            return TRUE;
        }
        break;

    case WM_LBUTTONDOWN:
        g_descHidden = !g_descHidden;
        /* 简介关闭时焦点若还在简介编辑框里，先交还主窗口，避免输入进了看不见的控件 */
        if (g_descHidden && g_editDesc && GetFocus() == g_editDesc) SetFocus(g_hwnd);
        /* 走 ApplyLayout：见/隐简介区会牵动父窗口背景与边框，必须整体重绘，
         * 否则旧滚动条、旧边框会以像素残留的形式留在界面上 */
        ApplyLayout(g_hwnd, 1);
        /* 折叠/恢复后把剧集列表连同表头（主窗口的孙窗口）整体强制重绘：
         * 悬浮控件盖过的区域平时画不进去，布局一变会露出旧像素，
         * 与标题栏换色同理——触发一次完整重绘即可 */
        if (g_listEp) {
            HWND hdr = (HWND)SendMessageW(g_listEp, LVM_GETHEADER, 0, 0);
            RedrawWindow(g_listEp, NULL, NULL,
                RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
            if (hdr) RedrawWindow(hdr, NULL, NULL,
                RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
        }
        DescTabShow(0);   /* 按钮已贴到另一侧，光标不在附近 → 收起 */
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        int cx, cy;
        HBRUSH br = CreateSolidBrush(ThPanel());
        HPEN pn = CreatePen(PS_SOLID, 1, ThDim());
        HBRUSH obr = (HBRUSH)SelectObject(dc, br);
        HPEN opn = (HPEN)SelectObject(dc, pn);
        GetClientRect(h, &rc);
        RoundRect(dc, rc.left + 1, rc.top + 1, rc.right - 1, rc.bottom - 1, 10, 10);
        SelectObject(dc, obr);
        SelectObject(dc, opn);
        DeleteObject(br);
        DeleteObject(pn);

        /* 1px 细 chevron：› 收起 / ‹ 展开。从顶点向外逐点镜像铺两条臂，
         * SetPixel 保证上下严格对称（LineTo 端点排他 + GDI 斜线方向归一化，
         * 一条线拐着画两臂像素集必然不对称） */
        cx = (rc.left + rc.right) / 2;
        cy = (rc.top + rc.bottom) / 2;
        {
            COLORREF col = ThText();
            int vx = cx + (g_descHidden ? -2 : 2);  /* 顶点：‹ 偏左 / › 偏右 */
            int sx = g_descHidden ? 1 : -1;         /* 臂自顶点向外延伸的方向 */
            int i;
            for (i = 0; i <= 4; i++) {
                SetPixel(dc, vx + sx * i, cy - i, col);
                SetPixel(dc, vx + sx * i, cy + i, col);
            }
        }
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ================= “定位正在播放”按钮 ================= */

/* 定位按钮跟随剧集列表：右下角内缩（列表宽度已让出滚条，这里只留 8px 边距） */
static void PositionLocateButton(void)
{
    RECT rc;
    if (!g_btnLocate || !g_listEp) return;
    GetClientRect(g_listEp, &rc);
    MoveWindow(g_btnLocate, rc.right - 36, rc.bottom - 36, 28, 28, TRUE);
}

/* 点击：把正在播放的绿行滚到视口中央（自定义滚动条随后同步） */
static void LocatePlayingEpisode(void)
{
    int row, per, top, curTop, ih;
    if (g_playPod < 0 || g_playEp < 0) return;
    row = RowOfEpIdx(g_playEp);
    if (row < 0) return;
    per = (int)SendMessageW(g_listEp, LVM_GETCOUNTPERPAGE, 0, 0);
    if (per < 1) per = 1;
    top = row - per / 2;
    if (top < 0) top = 0;
    curTop = (int)SendMessageW(g_listEp, LVM_GETTOPINDEX, 0, 0);
    if (top != curTop) {
        ih = DSB_RowH(g_listEp);
        SendMessageW(g_listEp, LVM_SCROLL, 0, (LPARAM)((top - curTop) * ih));
        SyncScrollBar(g_vsEp);
    }
}

/* 150ms 轮询显隐：正在播放的集属于当前视图、绿行不在可视区、
 * 且鼠标在剧集面板内时才出现（鼠标不在时就没必要打扰） */
static void UpdateLocateButton(void)
{
    int show = 0;
    if (g_btnLocate && g_hwnd && !IsIconic(g_hwnd) &&
        g_playPod >= 0 && g_playPod == g_curPod && g_playEp >= 0) {
        int row = RowOfEpIdx(g_playEp);
        if (row >= 0) {
            RECT rc, ir;
            HWND hdr = (HWND)SendMessageW(g_listEp, LVM_GETHEADER, 0, 0);
            GetClientRect(g_listEp, &rc);
            if (hdr) {   /* 表头占客户区顶部，绿行被表头压住也算不可见 */
                RECT hr;
                GetWindowRect(hdr, &hr);
                rc.top += hr.bottom - hr.top;
            }
            /* 完整可见才算可见：上下边缘都要落在可视区里。
             * 注意 LVM_GETITEMRECT 要求发送前把 left 设为 LVIR_BOUNDS */
            SetRectEmpty(&ir);
            ir.left = LVIR_BOUNDS;
            if (SendMessageW(g_listEp, LVM_GETITEMRECT, row, (LPARAM)&ir) &&
                (ir.top < rc.top || ir.bottom > rc.bottom)) {
                POINT p;
                int dirUp = (ir.top < rc.top);   /* 绿行在视口上方 */
                if (dirUp != g_locDirUp) {
                    g_locDirUp = dirUp;
                    if (g_locBtnShown) InvalidateRect(g_btnLocate, NULL, TRUE);
                }
                if (GetCursorPos(&p)) {
                    ScreenToClient(g_hwnd, &p);
                    show = PtInRect(&g_rcPanel[1], p);
                }
            }
        }
    }
    if (g_btnLocate && show != g_locBtnShown) {
        g_locBtnShown = show;
        ShowWindow(g_btnLocate, show ? SW_SHOWNA : SW_HIDE);
        if (show) {
            SetWindowPos(g_btnLocate, HWND_TOP, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            InvalidateRect(g_btnLocate, NULL, TRUE);
        }
    }
}

static LRESULT CALLBACK LocBtnProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)wp;
    switch (msg) {
    case WM_CREATE:
        /* 裁剪成圆形，四角不遮挡列表内容（SetWindowRgn 会接管 region 所有权） */
        SetWindowRgn(h, CreateEllipticRgn(0, 0, 28, 28), TRUE);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(NULL, IDC_HAND));
            return TRUE;
        }
        break;

    case WM_LBUTTONDOWN:
        LocatePlayingEpisode();
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        HBRUSH fill, dot;
        HPEN ring, op;
        HBRUSH ob;
        POINT tri[3];
        GetClientRect(h, &rc);
        /* 圆币：面板底色填充 + 绿色描边；中间绿色三角指向绿行方位 */
        fill = CreateSolidBrush(ThPanel());
        ring = CreatePen(PS_SOLID, 1, ThGreen());
        dot = CreateSolidBrush(ThGreen());
        FillRect(dc, &rc, fill);   /* 类背景为 NULL，先铺满圆域避免露列表残影 */
        op = (HPEN)SelectObject(dc, ring);
        ob = (HBRUSH)SelectObject(dc, fill);
        /* 内缩 2px：CreateEllipticRgn 在右/下与斜角处比 GDI 椭圆路径更靠内，
         * 只缩 1px 仍会有 8 个环像素被裁（右下弧线缺口），缩 2px 才完整 */
        Ellipse(dc, 2, 2, rc.right - 2, rc.bottom - 2);
        SelectObject(dc, GetStockObject(NULL_PEN));
        SelectObject(dc, dot);
        if (g_locDirUp) {
            tri[0].x = 9;  tri[0].y = 17;
            tri[1].x = 19; tri[1].y = 17;
            tri[2].x = 14; tri[2].y = 9;
        } else {
            tri[0].x = 9;  tri[0].y = 11;
            tri[1].x = 19; tri[1].y = 11;
            tri[2].x = 14; tri[2].y = 19;
        }
        Polygon(dc, tri, 3);
        SelectObject(dc, op);
        SelectObject(dc, ob);
        DeleteObject(fill);
        DeleteObject(ring);
        DeleteObject(dot);
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ================= 统一图标枚举 ================= */
/* 坐标系分三组，DrawIcon 内部按 kind 值域自动选：
 *  [0..16]  ICO_*     → 16×16 等比缩放（DrawGlyphC 系）
 *  [17..21] TB_*      → 固定 16×16 左上角原点（任务栏缩略图）
 *  [22..25] CAP_*_IC  → rc 中心偏移（标题栏按钮）
 *  [26..29] DIR_*_IC  → rc 中心偏移（滚动条箭头）
 */
enum {
    ICO_PREV, ICO_PLAY, ICO_PAUSE, ICO_NEXT, ICO_STOP,
    ICO_MUTE, ICO_MUTED, ICO_PLUS, ICO_CROSS, ICO_SORT,
    ICO_ORDER, ICO_SHUFFLE, ICO_REPEATONE, ICO_PLAYONCE, ICO_GEAR,
    ICO_DOWNLOAD, ICO_PHONE,                         /* 0..16 */

    TB_PREV, TB_PLAY, TB_PAUSE, TB_NEXT, TB_SHUFFLE, /* 17..21 */

    CAP_MIN_IC, CAP_TRAY_IC, CAP_MAX_IC, CAP_CLOSE_IC  /* 22..25 */
    /* DIR_*_IC 已在前置 #define 里定义（26..29） */
};

/* 统一图标绘制入口（ICO_*, TB_*, CAP_*_IC, DIR_*_IC）。
 * param 仅 CAP_MAX_IC 时传 IsZoomed(hwnd)，其余 kind 忽略。 */
static void DrawGlyph(HDC hdc, const RECT *rc, int kind, COLORREF col, int fill, int param)
{
    int w = rc->right - rc->left, h = rc->bottom - rc->top;
    int cx = rc->left + w / 2, cy = rc->top + h / 2; /* 中心偏移系 */
    int s = (w < h ? w : h) - 8;                      /* 等比缩放系 盒尺寸 */
    int x0 = rc->left + (w - s) / 2;
    int y0 = rc->top + (h - s) / 2;
    HPEN pen2 = CreatePen(PS_SOLID, 2, col);
    HPEN pen3 = CreatePen(PS_SOLID, 3, col);
    HPEN pen1 = CreatePen(PS_SOLID, 1, col);
    HBRUSH br = CreateSolidBrush(col);
    HGDIOBJ op = SelectObject(hdc, pen1);
    HGDIOBJ ob = SelectObject(hdc, br);
    /* 图标横向坐标按 16 格设计，随 s 等比缩放（16px 设计在任意按钮上都居中） */
    #define GX(k) (x0 + (k) * s / 16)

    switch (kind) {
    /* 运输类图标按 16 格设计（GX(k)=x0+k*s/16），随按钮尺寸等比缩放，
     * 保证在 28~32px 大按钮（托盘浮窗）里依然居中不偏左 */
    case ICO_PLAY: {
        POINT t[3] = { {GX(3),y0+1},{GX(3),y0+s-1},{x0+s-2,cy} };
        Polygon(hdc, t, 3);
        break;
    }
    case ICO_PAUSE: {
        /* 双竖杠：宽度随 s 缩放并整体居中 */
        int bw = s * 3 / 16, gap = s * 2 / 16;
        int px = x0 + (s - (bw * 2 + gap) + 1) / 2;
        Rectangle(hdc, px, y0 + 2, px + bw, y0 + s - 2);
        Rectangle(hdc, px + bw + gap, y0 + 2, px + bw * 2 + gap, y0 + s - 2);
        break;
    }
    case ICO_STOP:
        Rectangle(hdc, x0+3, y0+3, x0+s-3, y0+s-3);
        break;
    case ICO_PREV: {
        /* 竖杠 + 左向三角，三角随 s 拉宽 */
        POINT t[3] = { {GX(14),y0+2},{GX(5),cy},{GX(14),y0+s-2} };
        Rectangle(hdc, GX(2), y0+2, GX(5), y0+s-2);
        Polygon(hdc, t, 3);
        break;
    }
    case ICO_NEXT: {
        /* PREV 的镜像 */
        POINT t[3] = { {GX(2),y0+2},{GX(11),cy},{GX(2),y0+s-2} };
        Polygon(hdc, t, 3);
        Rectangle(hdc, GX(11), y0+2, GX(14), y0+s-2);
        break;
    }
    case ICO_MUTE:
    case ICO_MUTED: {
        /* 喇叭整体左移，音波弧收在 16px 图标盒内，避免被按钮边缘裁掉 */
        POINT cone[6] = {
            {x0+3,y0+5},{x0+7,y0+5},{x0+12,y0+1},
            {x0+12,y0+s-1},{x0+7,y0+s-5},{x0+3,y0+s-5} };
        Rectangle(hdc, x0+1, y0+5, x0+4, y0+s-5);
        Polygon(hdc, cone, 6);
        if (kind == ICO_MUTE) {
            /* 两道声波弧（开口朝右） */
            SelectObject(hdc, pen2);
            {
                POINT a1[5] = { {x0+12,y0+5},{x0+14,y0+7},{x0+14,cy},{x0+14,y0+s-7},{x0+12,y0+s-5} };
                POINT a2[5] = { {x0+14,y0+3},{x0+15,y0+6},{x0+15,cy},{x0+15,y0+s-6},{x0+14,y0+s-3} };
                Polyline(hdc, a1, 5);
                Polyline(hdc, a2, 5);
            }
        } else {
            /* 静音：喇叭右侧红叉 */
            HPEN rp = CreatePen(PS_SOLID, 2, RGB(200, 40, 40));
            SelectObject(hdc, rp);
            MoveToEx(hdc, x0+11, y0+3, NULL); LineTo(hdc, x0+16, y0+s-3);
            MoveToEx(hdc, x0+16, y0+3, NULL); LineTo(hdc, x0+11, y0+s-3);
            DeleteObject(rp);
        }
        break;
    }
    case ICO_PLUS:
        SelectObject(hdc, pen3);
        MoveToEx(hdc, x0+2, cy, NULL); LineTo(hdc, x0+s-2, cy);
        MoveToEx(hdc, x0+s/2, y0+2, NULL); LineTo(hdc, x0+s/2, y0+s-2);
        break;
    case ICO_CROSS:
        /* 删除按钮：× */
        SelectObject(hdc, pen3);
        MoveToEx(hdc, x0+3, y0+3, NULL); LineTo(hdc, x0+s-3, y0+s-3);
        MoveToEx(hdc, x0+s-3, y0+3, NULL); LineTo(hdc, x0+3, y0+s-3);
        break;
    case ICO_SORT: {
        /* 上下两个箭头（背靠背）：与“调整播客次序”用途一致 */
        int cx = x0 + s / 2;
        POINT up[3]   = { {cx-5,y0+9},{cx+5,y0+9},{cx,y0+2} };
        POINT down[3] = { {cx-5,y0+s-9},{cx+5,y0+s-9},{cx,y0+s-2} };
        Polygon(hdc, up, 3);
        Polygon(hdc, down, 3);
        break;
    }
    case ICO_ORDER: {
        /* 顺序播放：三条横线 + 右下播放三角 */
        SelectObject(hdc, pen2);
        MoveToEx(hdc, x0+2, y0+4, NULL);  LineTo(hdc, x0+11, y0+4);
        MoveToEx(hdc, x0+2, y0+8, NULL);  LineTo(hdc, x0+11, y0+8);
        MoveToEx(hdc, x0+2, y0+12, NULL); LineTo(hdc, x0+8,  y0+12);
        {
            POINT t[3] = { {x0+10,y0+9},{x0+10,y0+s-1},{x0+s-2,cy+1} };
            Polygon(hdc, t, 3);
        }
        break;
    }
    case ICO_SHUFFLE: {
        /* 随机播放：两条交叉的折线箭头 */
        SelectObject(hdc, pen2);
        MoveToEx(hdc, x0+2, y0+3, NULL);
        LineTo(hdc, x0+7, y0+3); LineTo(hdc, x0+11, cy); LineTo(hdc, x0+7, y0+s-3); LineTo(hdc, x0+2, y0+s-3);
        MoveToEx(hdc, x0+9, y0+3, NULL);
        LineTo(hdc, x0+13, y0+3); LineTo(hdc, x0+9, cy); LineTo(hdc, x0+13, y0+s-3);
        /* 右箭头 */
        MoveToEx(hdc, x0+11, y0+s-3, NULL); LineTo(hdc, x0+s-2, y0+s-3);
        {
            POINT ah[3] = { {x0+s-5,y0+s-6},{x0+s-2,y0+s-3},{x0+s-5,y0+s} };
            SelectObject(hdc, pen1);
            Polygon(hdc, ah, 3);
        }
        break;
    }
    case ICO_REPEATONE: {
        /* 单曲循环：上下回环箭头 + 中间数字 1 */
        SelectObject(hdc, pen2);
        MoveToEx(hdc, x0+5, y0+4, NULL);
        LineTo(hdc, x0+s-4, y0+4); LineTo(hdc, x0+s-4, y0+8);
        LineTo(hdc, x0+s-7, y0+8);
        {
            POINT ah[3] = { {x0+s-10,y0+5},{x0+s-7,y0+8},{x0+s-10,y0+11} };
            Polygon(hdc, ah, 3);
        }
        MoveToEx(hdc, x0+s-5, y0+s-4, NULL);
        LineTo(hdc, x0+4, y0+s-4); LineTo(hdc, x0+4, y0+s-8);
        LineTo(hdc, x0+7, y0+s-8);
        {
            POINT ah2[3] = { {x0+10,y0+s-5},{x0+7,y0+s-8},{x0+10,y0+s-11} };
            Polygon(hdc, ah2, 3);
        }
        /* 中间 1 */
        SelectObject(hdc, pen3);
        MoveToEx(hdc, x0+s/2, y0+6, NULL); LineTo(hdc, x0+s/2, y0+s-6);
        break;
    }
    case ICO_PLAYONCE: {
        /* 一次性播放：播放三角 + 右侧数字 1（区别于“下一曲”的竖杠） */
        POINT t[3] = { {x0+1,y0+2},{x0+1,y0+s-2},{x0+9,cy} };
        Polygon(hdc, t, 3);
        SelectObject(hdc, pen2);
        /* 小旗 */
        MoveToEx(hdc, x0+10, y0+5, NULL); LineTo(hdc, x0+13, y0+3);
        /* 竖杆 */
        MoveToEx(hdc, x0+13, y0+3, NULL); LineTo(hdc, x0+13, y0+s-3);
        /* 底座 */
        MoveToEx(hdc, x0+10, y0+s-3, NULL); LineTo(hdc, x0+15, y0+s-3);
        break;
    }
    case ICO_GEAR: {
        /* 设置齿轮：8 根齿 + 外圈 + 中心孔 */
        double cx2 = x0 + s / 2.0 + 0.5, cy2 = y0 + s / 2.0 + 0.5;
        int k;
        SelectObject(hdc, pen2);
        SelectObject(hdc, GetStockObject(NULL_BRUSH));
        for (k = 0; k < 8; k++) {   /* 齿：沿半径方向的短辐条 */
            double rad = k * 3.14159265358979 / 4.0;
            double c = cos(rad), sn = sin(rad);
            MoveToEx(hdc, (int)(cx2 + c * 4.5 + 0.5), (int)(cy2 - sn * 4.5 + 0.5), NULL);
            LineTo(hdc,  (int)(cx2 + c * 7.5 + 0.5), (int)(cy2 - sn * 7.5 + 0.5));
        }
        Ellipse(hdc, (int)(cx2 - 4.5 + 0.5), (int)(cy2 - 4.5 + 0.5),
                     (int)(cx2 + 4.5 + 0.5), (int)(cy2 + 4.5 + 0.5));
        SelectObject(hdc, pen1);
        Ellipse(hdc, (int)(cx2 - 1.5 + 0.5), (int)(cy2 - 1.5 + 0.5),
                     (int)(cx2 + 1.5 + 0.5), (int)(cy2 + 1.5 + 0.5));
        break;
    }
    case ICO_DOWNLOAD: {
        /* 下载箭头：关=空心轮廓（1px pen + 空 Brush），开=实心填充。
         * 上下左右完全对称：竖杆居中、三角形底边等于顶边、上下各 2px 留白 */
        int mid = x0 + s / 2;
        int top = y0 + 2, bot = y0 + s - 6;
        int arrow_w = 5, arrow_h = 4;
        HGDIOBJ oldBrush2 = SelectObject(hdc,
            fill ? br : GetStockObject(NULL_BRUSH));
        SelectObject(hdc, pen1);
        /* 竖杆：居中 1px × arrow_h 以上部分 */
        Rectangle(hdc, mid - 1, top, mid + 1, bot - arrow_h);
        /* 箭头：顶点 mid 下 1px，底边左右对称 */
        {
            POINT t[3] = {
                {mid - arrow_w, bot - arrow_h},
                {mid + arrow_w, bot - arrow_h},
                {mid, bot + 1}
            };
            Polygon(hdc, t, 3);
        }
        /* 底线：贯穿整个图标宽 */
        Rectangle(hdc, x0 + 2, bot + 2, x0 + s - 2, bot + 4);
        SelectObject(hdc, oldBrush2);
        break;
    }
    case ICO_PHONE: {
        /* 简洁手机图标：直角矩形机身 + 顶部听筒 + 底部椭圆按键。
         * 彻底不圆角——避免任何 RoundRect 越界导致的畸形 */
        int l = x0 + 4, r = x0 + s - 4;   /* 机身宽 = s-8 */
        int t = y0 + 1, b = y0 + s - 1;   /* 机身高 = s-2，上下各 1px 留白 */
        int mid = (l + r) / 2;
        SelectObject(hdc, pen1);
        SelectObject(hdc, GetStockObject(NULL_BRUSH));
        /* 机身：直角矩形 */
        Rectangle(hdc, l, t, r, b);
        /* 顶部听筒：一条短线 */
        MoveToEx(hdc, mid - 2, t + 4, NULL);
        LineTo(hdc, mid + 2, t + 4);
        /* 底部按键：实心椭圆 */
        SelectObject(hdc, br);
        Ellipse(hdc, mid - 1, b - 5, mid + 1, b - 3);
        break;
    }

    /* -------- TB_* : 固定 16×16 左上角原点（任务栏缩略图） -------- */
    case TB_PLAY: {
        POINT t[3] = { {rc->left+3,rc->top+2},{rc->left+3,rc->top+14},{rc->left+13,rc->top+8} };
        Polygon(hdc, t, 3); break;
    }
    case TB_PAUSE:
        Rectangle(hdc, rc->left+3, rc->top+2, rc->left+7, rc->top+14);
        Rectangle(hdc, rc->left+9, rc->top+2, rc->left+13, rc->top+14);
        break;
    case TB_PREV: {
        POINT t[3] = { {rc->left+12,rc->top+2},{rc->left+4,rc->top+8},{rc->left+12,rc->top+14} };
        Rectangle(hdc, rc->left+1, rc->top+3, rc->left+4, rc->top+13);
        Polygon(hdc, t, 3); break;
    }
    case TB_NEXT: {
        POINT t[3] = { {rc->left+4,rc->top+2},{rc->left+12,rc->top+8},{rc->left+4,rc->top+14} };
        Polygon(hdc, t, 3);
        Rectangle(hdc, rc->left+12, rc->top+3, rc->left+15, rc->top+13); break;
    }
    case TB_SHUFFLE: {
        POINT ah[3] = { {rc->left+11,rc->top+9},{rc->left+11,rc->top+15},{rc->left+15,rc->top+12} };
        SelectObject(hdc, pen2);
        MoveToEx(hdc, rc->left+2, rc->top+4, NULL);
        LineTo(hdc, rc->left+7, rc->top+4); LineTo(hdc, rc->left+12, rc->top+12);
        MoveToEx(hdc, rc->left+2, rc->top+12, NULL);
        LineTo(hdc, rc->left+7, rc->top+12); LineTo(hdc, rc->left+12, rc->top+4);
        MoveToEx(hdc, rc->left+9, rc->top+12, NULL); LineTo(hdc, rc->left+14, rc->top+12);
        SelectObject(hdc, br);
        Polygon(hdc, ah, 3); break;
    }

    /* -------- CAP_*_IC : rc 中心偏移（标题栏按钮） -------- */
    case CAP_MIN_IC:
        SelectObject(hdc, pen1);
        MoveToEx(hdc, cx - 5, cy + 4, NULL); LineTo(hdc, cx + 6, cy + 4);
        break;
    case CAP_TRAY_IC:
        SelectObject(hdc, pen1);
        MoveToEx(hdc, cx, cy - 8, NULL); LineTo(hdc, cx, cy - 1);
        MoveToEx(hdc, cx - 4, cy - 4, NULL); LineTo(hdc, cx, cy - 1);
        MoveToEx(hdc, cx + 4, cy - 4, NULL); LineTo(hdc, cx, cy - 1);
        MoveToEx(hdc, cx - 6, cy + 5, NULL); LineTo(hdc, cx + 7, cy + 5);
        MoveToEx(hdc, cx - 6, cy + 5, NULL); LineTo(hdc, cx - 6, cy + 2);
        MoveToEx(hdc, cx + 7, cy + 5, NULL); LineTo(hdc, cx + 7, cy + 2);
        break;
    case CAP_MAX_IC:
        SelectObject(hdc, pen1);
        SelectObject(hdc, GetStockObject(NULL_BRUSH));
        if (param) {
            Rectangle(hdc, cx - 7, cy - 6, cx + 1, cy + 1);
            Rectangle(hdc, cx - 3, cy - 2, cx + 5, cy + 6);
        } else {
            Rectangle(hdc, cx - 5, cy - 5, cx + 6, cy + 5);
        }
        SelectObject(hdc, br);
        break;
    case CAP_CLOSE_IC: {
        int i;
        SelectObject(hdc, pen1);
        for (i = 0; i <= 10; i++) {
            SetPixel(hdc, cx - 5 + i, cy - 5 + i, col);
            SetPixel(hdc, cx + 5 - i, cy - 5 + i, col);
        }
        break;
    }

    /* -------- DIR_*_IC : rc 中心偏移（滚动条箭头） -------- */
    case DIR_UP_IC: {
        POINT tri[3] = { {cx-3,cy+2},{cx+3,cy+2},{cx,cy-3} };
        Polygon(hdc, tri, 3); break;
    }
    case DIR_DOWN_IC: {
        POINT tri[3] = { {cx-3,cy-2},{cx+3,cy-2},{cx,cy+3} };
        Polygon(hdc, tri, 3); break;
    }
    case DIR_LEFT_IC: {
        POINT tri[3] = { {cx+2,cy-3},{cx+2,cy+3},{cx-3,cy} };
        Polygon(hdc, tri, 3); break;
    }
    case DIR_RIGHT_IC: {
        POINT tri[3] = { {cx-2,cy-3},{cx-2,cy+3},{cx+3,cy} };
        Polygon(hdc, tri, 3); break;
    }

    }

    SelectObject(hdc, op);
    SelectObject(hdc, ob);
    #undef GX
    DeleteObject(pen1);
    DeleteObject(pen2);
    DeleteObject(pen3);
    DeleteObject(br);
}

/* 扁平按钮底：常态无边框（工具栏图标钮）或 1px 细边（页签/弹窗按钮），
 * 悬停浅底 + 主色细边，按下更深，激活（开关打开/页签选中）浅强调底。
 * borderless=1 用于工具栏图标钮：常态与背景同色，不再画 3D 立体边 */
static void DrawFlatBtnBase(const DRAWITEMSTRUCT *di, int active, int borderless)
{
    RECT rc = di->rcItem;
    int pressed = (di->itemState & ODS_SELECTED) != 0;
    int hover = (!pressed && di->hwndItem && g_hoverBtn == di->hwndItem);
    COLORREF bg, edge;
    HPEN pen;
    HGDIOBJ op, ob;

    if (pressed)     bg = ThBtnPressed();
    else if (active) bg = ThSel();
    else if (hover)  bg = ThHover();
    else             bg = borderless ? ThWinBg() : ThPanel();
    FillRectColor(di->hDC, &rc, bg);

    if (pressed)          edge = ThBtnBorder();
    else if (active)      edge = ThAccent();
    else if (hover)       edge = ThAccent();
    else if (!borderless) edge = ThBtnBorder();
    else return;

    pen = CreatePen(PS_SOLID, 1, edge);
    op = SelectObject(di->hDC, pen);
    ob = SelectObject(di->hDC, GetStockObject(NULL_BRUSH));
    Rectangle(di->hDC, rc.left, rc.top, rc.right, rc.bottom);
    SelectObject(di->hDC, ob);
    SelectObject(di->hDC, op);
    DeleteObject(pen);
}

/* 开关型按钮统一风格：常态灰色镂空图标，悬停文字色，开=主色实心图标+浅强调底 */
static void DrawIconButton(DRAWITEMSTRUCT *di, int kind, int on)
{
    COLORREF ic = on ? ThAccent()
                     : (di->hwndItem && g_hoverBtn == di->hwndItem) ? ThText() : ThDim();
    DrawFlatBtnBase(di, on, 1);
    DrawGlyph(di->hDC, &di->rcItem, kind, ic, on, 0);
}

/* 控件 ID → 图标种类；*on 返回是否按下态，不认识返回 -1 */
static int IconKindOf(int id, int *on)
{
    *on = 0;
    switch (id) {
    case IDC_BTN_PREV:  return ICO_PREV;
    case IDC_BTN_PLAY:  return g_playState == 1 ? ICO_PAUSE : ICO_PLAY;
    case IDC_BTN_NEXT:  return ICO_NEXT;
    case IDC_BTN_STOP:  return ICO_STOP;
    case IDC_BTN_MUTE:  *on = g_muted; return g_muted ? ICO_MUTED : ICO_MUTE;
    case IDC_BTN_ADD:   return ICO_PLUS;
    case IDC_BTN_PLAYMODE:
        return (g_playMode == 1) ? ICO_SHUFFLE :
               (g_playMode == 2) ? ICO_REPEATONE :
               (g_playMode == 3) ? ICO_PLAYONCE : ICO_ORDER;
    case IDC_BTN_DIR:   return ICO_GEAR;
    case IDC_BTN_CACHE: *on = g_cacheOnly; return ICO_DOWNLOAD;
    case IDC_BTN_PHONE: *on = (g_httpThread != NULL); return ICO_PHONE;
    }
    return -1;
}

/* ================= 缓存目录管理 ================= */
/* 统计某目录下 .mp3 文件数量（“已缓存 (N)”虚拟行用，只算音频）。
 * 音频现在放在 podcasts\ 子目录，同时兼容旧版根目录 */
static int CountMp3InDir(const wchar_t *dir)
{
    wchar_t pat[MAX_PATH], pod[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int pass, n = 0;
    swprintf(pod, MAX_PATH, L"%spodcasts\\", dir);
    for (pass = 0; pass < 2; pass++) {
        const wchar_t *base = pass == 0 ? pod : dir;
        swprintf(pat, MAX_PATH, L"%s*.mp3", base);
        h = FindFirstFileW(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            {
                wchar_t fp[MAX_PATH];
                swprintf(fp, MAX_PATH, L"%s%s", base, fd.cFileName);
                if (CacheIsPartial(fp)) continue;
            }
            n++;
        }
        while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return n;
}

/* 统计某目录下全部缓存文件数量（.mp3/.img/.xml/.hdr/.vtt）。
 * 切换缓存目录时用它判断是否需要提示搬家，确保只有封面/订阅缓存时也会被搬走 */
static int CountCacheFiles(const wchar_t *dir)
{
    static const wchar_t *exts[] = { L"mp3", L"img", L"xml", L"hdr", L"vtt" };
    static const wchar_t *aexts[] = { L"mp3", L"aac", L"ogg", L"flac", L"wav", L"m4a" };
    static const wchar_t *subs[] = { L"", L"podcasts\\", L"radio_rec\\" };
    wchar_t pat[MAX_PATH], base[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int i, si, n = 0;
    for (si = 0; si < 3; si++) {
        int ne = (si == 0) ? 5 : 6;
        const wchar_t *const *el = (si == 0) ? exts : aexts;
        swprintf(base, MAX_PATH, L"%s%s", dir, subs[si]);
        for (i = 0; i < ne; i++) {
            swprintf(pat, MAX_PATH, L"%s*.%s", base, el[i]);
            h = FindFirstFileW(pat, &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) n++; }
            while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    return n;
}

/* 新旧缓存目录是否存在同名缓存文件（根目录查 .mp3/.img/.xml/.hdr/.vtt，
 * podcasts\ 与 radio_rec\ 子目录查音频）：
 * 有同名就拒绝切换，防止移动或后续下载覆盖目标文件夹里的文件。
 * 目标里只有不同名文件（比如以前的封面/feed 缓存）则放行。 */
static int CacheDirHasConflict(const wchar_t *oldDir, const wchar_t *newDir)
{
    static const wchar_t *exts[] = { L"mp3", L"img", L"xml", L"hdr", L"vtt" };
    static const wchar_t *aexts[] = { L"mp3", L"aac", L"ogg", L"flac", L"wav", L"m4a" };
    static const wchar_t *subs[] = { L"", L"podcasts\\", L"radio_rec\\" };
    wchar_t pat[MAX_PATH], dst[MAX_PATH], ob[MAX_PATH], nb[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int i, si;
    for (si = 0; si < 3; si++) {
        int ne = (si == 0) ? 5 : 6;
        const wchar_t *const *el = (si == 0) ? exts : aexts;
        swprintf(ob, MAX_PATH, L"%s%s", oldDir, subs[si]);
        swprintf(nb, MAX_PATH, L"%s%s", newDir, subs[si]);
        for (i = 0; i < ne; i++) {
            swprintf(pat, MAX_PATH, L"%s*.%s", ob, el[i]);
            h = FindFirstFileW(pat, &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                swprintf(dst, MAX_PATH, L"%s%s", nb, fd.cFileName);
                if (GetFileAttributesW(dst) != INVALID_FILE_ATTRIBUTES) {
                    FindClose(h);
                    return 1;
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    return 0;
}

/* 正在下载中的数量：单集下载 + 批量队列未完成数（切换目录提示用） */
static int ActiveDownloadCount(void)
{
    int n = g_downloading ? 1 : 0;
    if (g_batch) {
        EnterCriticalSection(&g_batch->cs);
        n += g_batch->count - g_batch->doneCount;
        LeaveCriticalSection(&g_batch->cs);
    }
    return n;
}

/* 把旧目录里所有缓存文件移动到新目录（含 podcasts\ 与 radio_rec\ 子目录） */
static void MoveCacheFiles(const wchar_t *oldDir, const wchar_t *newDir)
{
    static const wchar_t *exts[] = { L"mp3", L"img", L"xml", L"hdr", L"vtt" };
    static const wchar_t *aexts[] = { L"mp3", L"aac", L"ogg", L"flac", L"wav", L"m4a" };
    static const wchar_t *subs[] = { L"", L"podcasts\\", L"radio_rec\\" };
    wchar_t pat[MAX_PATH], src[MAX_PATH], dst[MAX_PATH], ob[MAX_PATH], nb[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int i, si;
    for (si = 0; si < 3; si++) {
        int ne = (si == 0) ? 5 : 6;
        const wchar_t *const *el = (si == 0) ? exts : aexts;
        swprintf(ob, MAX_PATH, L"%s%s", oldDir, subs[si]);
        swprintf(nb, MAX_PATH, L"%s%s", newDir, subs[si]);
        if (si > 0) CreateDirectoryW(nb, NULL);
        for (i = 0; i < ne; i++) {
            swprintf(pat, MAX_PATH, L"%s*.%s", ob, el[i]);
            h = FindFirstFileW(pat, &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                swprintf(src, MAX_PATH, L"%s%s", ob, fd.cFileName);
                swprintf(dst, MAX_PATH, L"%s%s", nb, fd.cFileName);
                MoveFileW(src, dst);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
}

static void DoSystemShutdown(void);
static void CancelShutdownRequest(void);

/* 启动/取消定时关机：minutes>0 设定，0 取消；倒计时显示在窗口标题栏 */
static void SetShutdownTimer(int minutes)
{
    if (minutes > 0) {
        if (g_shutIssued) CancelShutdownRequest();   /* 已发出关机请求：先撤销再重设 */
        g_shutdownAt = (long long)time(NULL) + minutes * 60;
        SetTimer(g_hwnd, 3, 1000, NULL);
        SetStatusTemp(tr(TR_SHUT_SET));
    } else {
        if (g_shutIssued) CancelShutdownRequest();
        g_shutdownAt = 0;
        KillTimer(g_hwnd, 3);
        SetStatusTemp(tr(TR_SHUT_CANCELED));
    }
    UpdateWindowTitle();
}

/* 到点执行关机：调用系统自带 shutdown.exe（/s 关机 /t 60 倒计时 /f 强制关闭应用）。
 * 不直接调用 AdjustTokenPrivileges/InitiateSystemShutdownExW/ExitWindowsEx 等
 * 提权关机 API——这些符号在导入表里与木马特征重合，容易被杀毒软件启发式误报。
 * 发出请求后进入 60 秒宽限期：本程序继续在标题栏倒计时，期间可从菜单或手机
 * 遥控页取消（内部执行 shutdown /a），而不是只剩系统自带的 15 秒提示。 */
#define SHUT_GRACE_SEC 60
static void DoSystemShutdown(void)
{
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    wchar_t cmd[128];

    swprintf(cmd, 128, L"shutdown.exe /s /t %d /f /c \"LiteTune 定时关机\"", SHUT_GRACE_SEC);

    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));

    if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        g_shutIssued = 1;
        g_shutdownAt = (long long)time(NULL) + SHUT_GRACE_SEC;
        SetTimer(g_hwnd, 3, 1000, NULL);
        SetStatusTemp(tr(TR_SHUTTING_DOWN));
    } else {
        g_shutIssued = 0;
        g_shutdownAt = 0;
        KillTimer(g_hwnd, 3);
        SetStatusTemp(tr(TR_SHUT_DENIED));
    }
    UpdateWindowTitle();
}

/* 撤销已发出的关机请求（shutdown /a） */
static void CancelShutdownRequest(void)
{
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    wchar_t cmd[] = L"shutdown.exe /a";

    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));

    if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    g_shutIssued = 0;
}

/* 设置按钮（原目录按钮）：缓存目录 3 项 + 夜间模式 + 语言 + 定时关机 + 字号 + 关于 */
static void SetEpisodeColumns(int cached);
static void FillEpisodeList(void);
static void RefreshCachedEntry(void);
static void ShowPodcastDetail(int idx);
static void ShowEpisodeDetail(int podIdx, int epIdx);
static const wchar_t *PlayModeTipText(void);

/* 更新某个按钮的系统 tooltip 文本（语言切换时用） */
static void UpdateTipText(HWND btn, const wchar_t *text)
{
    TOOLINFOW ti;
    if (!g_hwndTip || !btn) return;
    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND;
    ti.hwnd = g_hwnd;
    ti.uId = (UINT_PTR)btn;
    ti.lpszText = (LPWSTR)text;
    SendMessageW(g_hwndTip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
    /* 文字换了（如切语言变长）要让 tooltip 按新文字重算宽度，否则被裁，
     * 之前必须重启程序才恢复 */
    SendMessageW(g_hwndTip, TTM_SETMAXTIPWIDTH, 0, -1);
}

/* 只换任务栏 4 个按钮的 tooltip，图标复用 */
static void UpdateThumbbarLanguage(void)
{
    THUMBBUTTON tb[4];
    const wchar_t *tips[4] = {
        tr(TR_TB_PREV),
        g_playState == 1 ? tr(TR_TB_PAUSE) : tr(TR_TB_PLAY),
        tr(TR_TB_NEXT), tr(TR_TB_SHUFFLE)
    };
    int i;
    if (!g_taskbar) return;
    for (i = 0; i < 4; i++) {
        ZeroMemory(&tb[i], sizeof(tb[i]));
        tb[i].dwMask = THB_TOOLTIP;
        tb[i].iId = i;
        wcscpy_s(tb[i].szTip, 260, tips[i]);
    }
    g_taskbar->lpVtbl->ThumbBarUpdateButtons(g_taskbar, g_hwnd, 4, tb);
}

/* 切换语言后刷新所有已创建的界面文本 */
static void ApplyLanguage(void)
{
    wchar_t buf[256];

    /* “已缓存”虚拟播客的固定标题/副标题 */
    if (g_cachePod.title)  { free(g_cachePod.title);  g_cachePod.title  = _wcsdup(tr(TR_CACHED)); }
    if (g_cachePod.author) { free(g_cachePod.author); g_cachePod.author = _wcsdup(tr(TR_CACHE_SUBTITLE)); }

    if (g_listEp) {
        if (g_activeTab == 0) {
            SetEpisodeColumns(g_viewCached);
            FillEpisodeList();
        } else {
            FillRadioHistory(g_radioSel);
            ShowRadioDetail(g_radioSel);
        }
    }
    RefreshCachedEntry();
    if (g_listPod) InvalidateRect(g_listPod, NULL, TRUE);

    /* 详情框：按当前选中重显（电台页由上面的 ShowRadioDetail 负责） */
    if (g_activeTab == 0) {
        if (g_viewCached) {
            if (g_curEp >= 0) ShowEpisodeDetail(g_podCount, g_curEp);
            else { swprintf(buf, 256, tr(TR_CACHE_VIEW_DESC), g_cachePod.epCount);
                   SetWindowTextW(g_editDesc, buf); }
        } else if (g_curPod >= 0 && g_curPod < g_podCount) {
            if (g_curEp >= 0) ShowEpisodeDetail(g_curPod, g_curEp);
            else ShowPodcastDetail(g_curPod);
        }
    }

    UpdateTipText(g_btnPrev,     tr(TR_TIP_PREV));
    UpdateTipText(g_btnPlay,     tr(TR_TIP_PLAYPAUSE));
    UpdateTipText(g_btnNext,     tr(TR_TIP_NEXT));
    UpdateTipText(g_btnStop,     tr(TR_TIP_STOP));
    UpdateTipText(g_btnMute,     tr(TR_TIP_MUTE));
    UpdateTipText(g_btnAdd,      g_activeTab == 1 ? tr(TR_CTX_ADD_RADIO) : tr(TR_TIP_ADD));
    UpdateTipText(g_btnPlayMode, PlayModeTipText());
    UpdateTipText(g_btnDir,      tr(TR_TIP_SETTINGS));
    UpdateTipText(g_btnCache,    tr(TR_TIP_CACHE));
    UpdateTipText(g_btnFavOnly,  tr(TR_FAV_ONLY_TIP));
    UpdateTipText(g_editFilter,  tr(TR_TIP_FILTER));
    UpdateTipText(g_btnPhone,    tr(TR_TIP_PHONE));
    UpdateTipText(g_btnSpeed,    SpeedTipText());
    UpdateTipText(g_btnSubOn,    tr(TR_TIP_SUBON));
    UpdateThumbbarLanguage();
    UpdateWindowTitle();

    /* 格式串（含“立体”等声道名）是探测时拼好的，切语言要重拼；
     * 电台播放中则用 ICY 头里的码率/格式，别被空的播客格式覆盖 */
    if (g_stFormat) {
        wchar_t fi[128];
        if (g_radioPlayIdx >= 0) {
            RadioFormatText(fi, 128);
        } else {
            FormatInfoText(fi, 128);
        }
        SetWindowTextW(g_stFormat, fi);
    }
    /* 简介/字幕 tab 与开关文案 */
    if (g_btnTabPod)   SetWindowTextW(g_btnTabPod,   tr(TR_PODCAST_TAB));
    if (g_btnTabRadio) SetWindowTextW(g_btnTabRadio, tr(TR_RADIO_TAB));
    if (g_btnSubView) SetWindowTextW(g_btnSubView, tr(TR_SUB_VIEW_DESC));
    if (g_btnSubTab)  SetWindowTextW(g_btnSubTab,  tr(TR_SUB_VIEW_LIST));
    if (g_btnSubChap) SetWindowTextW(g_btnSubChap, tr(TR_SUB_VIEW_CHAPTERS));
    if (g_btnSubOn)
        SetWindowTextW(g_btnSubOn, tr(g_subEnabled ? TR_SUB_ON : TR_SUB_OFF));

    /* 状态行：下载中不打断；播放中重拼“正在播放”，其余回到就绪 */
    if (!g_downloading) {
        if (g_playPod >= 0 && g_playEp >= 0 &&
            (g_playState == 1 || g_playState == 2)) {
            Podcast *pp = (g_playPod == g_podCount) ? &g_cachePod : &g_pods[g_playPod];
            if (g_playEp < pp->epCount) {
                wchar_t st[512];
                swprintf(st, 512,
                    g_playPod == g_podCount ? tr(TR_PLAYING_OFFLINE_FMT) : tr(TR_PLAYING_FMT),
                    pp->eps[g_playEp].title ? pp->eps[g_playEp].title : L"");
                SetStatus(st);
            }
        } else {
            SetStatus(tr(TR_READY));
        }
    }
}

/* ================= 设置菜单：导入 / 导出 ================= */

/* 通用打开/保存文件对话框（comdlg32），owner 决定模态归属与层级，返回是否选中路径 */
static BOOL FileDlg(HWND owner, int save, const wchar_t *title,
                    const wchar_t *filter, const wchar_t *defExt,
                    wchar_t *path, int pathMax)
{
    OPENFILENAMEW ofn;
    ZeroMemory(&ofn, sizeof(ofn));
    path[0] = 0;
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile   = path;
    ofn.nMaxFile    = pathMax;
    ofn.lpstrTitle  = title;
    ofn.lpstrDefExt = defExt;
    ofn.Flags = OFN_HIDEREADONLY | (save ? OFN_OVERWRITEPROMPT
                                         : OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST);
    return save ? GetSaveFileNameW(&ofn) : GetOpenFileNameW(&ofn);
}

/* 读整个文件到内存（上限 4MB），返回 malloc 缓冲（NUL 结尾），失败 NULL */
static char *ReadFileAll(const wchar_t *path, DWORD *lenOut)
{
    FILE *f = _wfsopen(path, L"rb", _SH_DENYNO);
    char *buf;
    long sz;
    *lenOut = 0;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 4 * 1024 * 1024) { fclose(f); return NULL; }
    buf = (char*)malloc((size_t)sz + 1);
    if (buf) {
        if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
            free(buf); buf = NULL;
        } else {
            buf[sz] = 0;
            *lenOut = (DWORD)sz;
        }
    }
    fclose(f);
    return buf;
}

/* URL 是否已在订阅列表（与添加对话框同口径：宽字符不区分大小写比较） */
static int FeedUrlDup(const char *url)
{
    int k;
    wchar_t *w = U8ToW(url);
    if (!w) return 0;
    for (k = 0; k < g_feedUrlCount; k++) {
        wchar_t *e = U8ToW(g_feedUrls[k]);
        if (e) {
            int same = (_wcsicmp(e, w) == 0);
            free(e);
            if (same) { free(w); return 1; }
        }
    }
    free(w);
    return 0;
}

/* 就地还原 OPML 里的 &amp; 实体（URL 查询串最常见），其余实体不处理 */
static void DecodeAmp(char *s)
{
    char *w = s;
    while (*s) {
        if (strncmp(s, "&amp;", 5) == 0) { *w++ = '&'; s += 5; }
        else *w++ = *s++;
    }
    *w = 0;
}

/* 扫描 OPML 文本里的 xmlUrl="..." / xmlUrl='...'，去重后加入订阅列表。
 * 返回新导入数量（受 MAX_PODCASTS 上限约束） */
static int ImportOpmlText(const char *buf)
{
    const char *p = buf;
    int added = 0;
    while (g_feedUrlCount < MAX_PODCASTS && (p = strstr(p, "xmlUrl")) != NULL) {
        p += 6;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == '=') {
            p++;
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
            if (*p == '"' || *p == '\'') {
                char q = *p++;
                const char *e = strchr(p, q);
                if (!e) break;
                if (e - p > 4 && e - p < MAX_FEED_LINE && strstr(p, "://")) {
                    char *url = (char*)malloc((size_t)(e - p) + 1);
                    if (url) {
                        int before = g_feedUrlCount;
                        memcpy(url, p, (size_t)(e - p));
                        url[e - p] = 0;
                        DecodeAmp(url);
                        if (!FeedUrlDup(url)) AddFeedUrl(url);
                        if (g_feedUrlCount > before) added++;
                        free(url);
                    }
                }
                p = e + 1;
            }
        }
    }
    return added;
}

/* XML 属性转义（& < > " '）；UTF-8 多字节序列高位为 1，不会被误改 */
static char *XmlEscapeUtf8(const char *s)
{
    size_t n = strlen(s), w = 0;
    char *o = (char*)malloc(n * 6 + 1);
    if (!o) return NULL;
    for (; *s; s++) {
        const char *rep;
        switch (*s) {
        case '&':  rep = "&amp;";  break;
        case '<':  rep = "&lt;";   break;
        case '>':  rep = "&gt;";   break;
        case '"':  rep = "&quot;"; break;
        case '\'': rep = "&apos;"; break;
        default:   o[w++] = *s;    continue;
        }
        memcpy(o + w, rep, strlen(rep));
        w += strlen(rep);
    }
    o[w] = 0;
    return o;
}

/* 按 feedUrl 在播客列表里找显示名（失败占位条目 title 为 NULL，调用方自回退） */
static const wchar_t *PodTitleByUrl(const char *url)
{
    int i;
    for (i = 0; i < g_podCount; i++)
        if (g_pods[i].feedUrl && strcmp(g_pods[i].feedUrl, url) == 0)
            return g_pods[i].title;
    return NULL;
}

/* 导出订阅列表为标准 OPML 2.0（text 用播客名，加载失败/未就绪则用 URL） */
static void DoExportOpml(void)
{
    static const wchar_t *FILTER =
        L"OPML (*.opml)\0*.opml\0All Files (*.*)\0*.*\0";
    wchar_t path[MAX_PATH];
    FILE *f;
    int i;
    int grouped = 0;

    if (g_tabCount > 0 &&
        MessageBoxTh(g_hwnd, tr(TR_OPML_EXPORT_GROUP), L"LiteTune",
                     MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES)
        grouped = 1;
    if (!FileDlg(g_hwnd, 1, tr(TR_EXP_OPML_CAP), FILTER, L"opml", path, MAX_PATH)) return;
    f = _wfsopen(path, L"wb", _SH_DENYNO);
    if (!f) {
        MessageBoxTh(g_hwnd, tr(TR_EXP_FAIL), L"LiteTune", MB_OK | MB_ICONERROR);
        return;
    }
    fputs("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
          "<opml version=\"2.0\">\n"
          "  <head><title>LiteTune subscriptions</title></head>\n"
          "  <body>\n", f);
    if (!grouped) {
        for (i = 0; i < g_feedUrlCount; i++) {
            const wchar_t *t = PodTitleByUrl(g_feedUrls[i]);
            char *t8  = t ? WToU8(t) : NULL;
            char *txt = XmlEscapeUtf8(t8 ? t8 : g_feedUrls[i]);
            char *url = XmlEscapeUtf8(g_feedUrls[i]);
            free(t8);
            if (txt && url)
                fprintf(f, "    <outline type=\"rss\" text=\"%s\" xmlUrl=\"%s\"/>\n",
                        txt, url);
            free(txt);
            free(url);
        }
    } else {
        /* 按分类分组：每个分类一个 outline，未归类的放最后一组 */
        int t, k;
        for (t = -1; t < g_tabCount; t++) {
            unsigned int th = (t < 0) ? 0 : g_tabs[t].hash;
            int opened = 0;
            for (k = 0; k < g_feedUrlCount; k++) {
                const wchar_t *t1;
                char *t8, *txt, *url, *gname;
                if (TabBindGet(0, LastEpHash(g_feedUrls[k])) != th) continue;
                if (!opened) {
                    const wchar_t *gn = (t < 0) ? tr(TR_OPML_UNGROUPED) : g_tabs[t].name;
                    char *g8 = WToU8(gn);
                    gname = XmlEscapeUtf8(g8 ? g8 : "?");
                    free(g8);
                    if (gname) {
                        fprintf(f, "    <outline text=\"%s\">\n", gname);
                        free(gname);
                    }
                    opened = 1;
                }
                t1 = PodTitleByUrl(g_feedUrls[k]);
                t8 = t1 ? WToU8(t1) : NULL;
                txt = XmlEscapeUtf8(t8 ? t8 : g_feedUrls[k]);
                url = XmlEscapeUtf8(g_feedUrls[k]);
                free(t8);
                if (txt && url)
                    fprintf(f, "      <outline type=\"rss\" text=\"%s\" xmlUrl=\"%s\"/>\n",
                            txt, url);
                free(txt);
                free(url);
            }
            if (opened) fputs("    </outline>\n", f);
        }
    }
    fputs("  </body>\n</opml>\n", f);
    fclose(f);
    SetStatusTemp(tr(TR_EXP_DONE));
}

/* 导出完整配置为 ini（文本与 exe 尾部内嵌配置完全一致，可导入回来） */
static void DoExportIni(void)
{
    static const wchar_t *FILTER =
        L"Configuration (*.ini)\0*.ini\0All Files (*.*)\0*.*\0";
    wchar_t path[MAX_PATH];
    DWORD len = 0;
    char *cfg;

    if (!FileDlg(g_hwnd, 1, tr(TR_EXP_INI_CAP), FILTER, L"ini", path, MAX_PATH)) return;
    cfg = BuildConfigText(&len);
    if (!cfg) return;
    if (WriteTextFile(path, cfg, len))
        SetStatusTemp(tr(TR_EXP_DONE));
    else
        MessageBoxTh(g_hwnd, tr(TR_EXP_FAIL), L"LiteTune", MB_OK | MB_ICONERROR);
    free(cfg);
}

/* 导出电台列表为标准 m3u（UTF-8，`#EXTINF` 带台名 + 流地址），
 * 可被 VLC / foobar2000 / 其它播放器直接打开 */
static void DoExportM3u(void)
{
    static const wchar_t *FILTER =
        L"Playlist (*.m3u)\0*.m3u\0All Files (*.*)\0*.*\0";
    wchar_t path[MAX_PATH];
    FILE *f;
    int i;

    if (g_radioCount <= 0) {
        SetStatusTemp(tr(TR_M3U_EMPTY));
        return;
    }
    if (!FileDlg(g_hwnd, 1, tr(TR_EXP_M3U_CAP), FILTER, L"m3u", path, MAX_PATH)) return;
    f = _wfsopen(path, L"wb", _SH_DENYNO);
    if (!f) {
        MessageBoxTh(g_hwnd, tr(TR_EXP_FAIL), L"LiteTune", MB_OK | MB_ICONERROR);
        return;
    }
    fputs("#EXTM3U\n", f);
    for (i = 0; i < g_radioCount; i++) {
        char *nm = WToU8(g_radios[i].name);
        char *u  = WToU8(g_radios[i].url);
        if (u) fprintf(f, "#EXTINF:-1,%s\n%s\n", nm ? nm : "", u);
        free(nm);
        free(u);
    }
    fclose(f);
    SetStatusTemp(tr(TR_EXP_DONE));
}

/* 解析 m3u / m3u8 文本并加入电台：认 `#EXTINF` 后的台名，只收 http(s) 流地址，
 * 本地文件路径与其它指令行直接跳过。返回新增台数 */
static int ImportM3uText(char *buf)
{
    int added = 0;
    char *p = buf;
    char title[512] = {0};

    while (p && *p) {
        char *nl = strchr(p, '\n');
        char *line = p;
        size_t len;

        if (nl) *nl = 0;
        len = strlen(line);
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ' ||
                           line[len - 1] == '\t'))
            line[--len] = 0;
        while (*line == ' ' || *line == '\t') line++;

        if (!*line) {
            /* 空行：保留上一个 #EXTINF 的台名 */
        } else if (_strnicmp(line, "#EXTM3U", 7) == 0 || line[0] == '#') {
            if (_strnicmp(line, "#EXTINF:", 8) == 0) {
                char *comma = strchr(line, ',');
                title[0] = 0;
                if (comma) {
                    strncpy(title, comma + 1, sizeof(title) - 1);
                    title[sizeof(title) - 1] = 0;
                }
            }
        } else if (_strnicmp(line, "http://", 7) == 0 ||
                   _strnicmp(line, "https://", 8) == 0) {
            wchar_t *w  = U8ToW(line);
            wchar_t *wt = title[0] ? U8ToW(title) : NULL;
            if (w && AddRadio(wt, w) >= 0) added++;
            free(w);
            free(wt);
            title[0] = 0;
        } else {
            title[0] = 0;   /* 未识别行（本地路径等）：丢弃，避免串到下一行 */
        }
        p = nl ? nl + 1 : NULL;
    }
    return added;
}

/* 菜单“导入…”：选文件后交给 ImportFileAt */
static void ImportFileAt(const wchar_t *path);
static void DoImport(void)
{
    static const wchar_t *FILTER =
        L"Supported files (*.opml;*.ini;*.m3u;*.m3u8)\0*.opml;*.ini;*.m3u;*.m3u8\0"
        L"OPML (*.opml)\0*.opml\0Configuration (*.ini)\0*.ini\0"
        L"Radio playlist (*.m3u;*.m3u8)\0*.m3u;*.m3u8\0"
        L"All Files (*.*)\0*.*\0";
    wchar_t path[MAX_PATH];

    if (!FileDlg(g_hwnd, 0, tr(TR_IMP_TITLE), FILTER, NULL, path, MAX_PATH)) return;
    ImportFileAt(path);
}

/* 导入指定文件：带标记头的配置 ini（全量恢复，写回尾部后退出生效）
 * 或 OPML（合并订阅）。菜单导入与窗口拖放共用 */
static void ImportFileAt(const wchar_t *path)
{
    DWORD len = 0;
    char *buf;
    const wchar_t *ext;

    buf = ReadFileAll(path, &len);
    if (!buf) {
        MessageBoxTh(g_hwnd, tr(TR_IMP_FAIL), L"LiteTune", MB_OK | MB_ICONERROR);
        return;
    }

    /* 电台播放列表：按扩展名识别，与播客 OPML / 配置 ini 分流 */
    ext = wcsrchr(path, L'.');
    if (ext && (_wcsicmp(ext, L".m3u") == 0 || _wcsicmp(ext, L".m3u8") == 0)) {
        int added = ImportM3uText(buf);
        free(buf);
        if (added > 0) {
            wchar_t msg[96];
            swprintf(msg, 96, tr(TR_IMP_M3U_OK_FMT), added);
            MessageBoxTh(g_hwnd, msg, tr(TR_IMP_TITLE), MB_OK | MB_ICONINFORMATION);
            if (g_activeTab == 1) FillRadioList();   /* 已在电台页：直接重建 */
            else SwitchTab(1);
        } else {
            MessageBoxTh(g_hwnd, tr(TR_IMP_M3U_NONE), tr(TR_IMP_TITLE),
                        MB_OK | MB_ICONINFORMATION);
        }
        return;
    }

    if (MemHasCfgMarker(buf)) {
        /* 配置 ini：确认后按当前模式落地（外挂写 feeds.ini / 内嵌写 exe 尾部）；
         * g_skipSave 保证退出时不被旧内存状态覆盖。
         * cachedir 原样导入；目录不存在时由 EnsureCacheDirWritable 回退默认目录 */
        if (MessageBoxTh(g_hwnd, tr(TR_IMP_INI_Q), tr(TR_IMP_TITLE),
                        MB_YESNO | MB_ICONQUESTION) == IDYES) {
            int ok = 0;
            if (g_cfgExternal) {
                wchar_t iniPath[MAX_PATH];
                CfgExternalPath(iniPath, MAX_PATH);
                ok = WriteTextFile(iniPath, buf, len);
            } else if (CfgTailWriteVerified(buf, len)) {
                ok = 1;
            }
            free(buf);
            if (ok) {
                g_skipSave = 1;
                MessageBoxTh(g_hwnd, tr(TR_IMP_INI_DONE), tr(TR_IMP_TITLE),
                            MB_OK | MB_ICONINFORMATION);
                SendMessageW(g_hwnd, WM_CLOSE, 0, 0);   /* 正常走清理并退出 */
                return;
            }
            MessageBoxTh(g_hwnd, tr(TR_IMP_WRITE_FAIL), L"LiteTune",
                        MB_OK | MB_ICONERROR);
        }
    } else if (strstr(buf, "xmlUrl")) {
        int before = g_feedUrlCount;
        int added = ImportOpmlText(buf);
        free(buf);
        if (added > 0) {
            wchar_t msg[96];
            ImportBindNewToTab(before);
            swprintf(msg, 96, tr(TR_IMP_OPML_OK_FMT), added);
            MessageBoxTh(g_hwnd, msg, tr(TR_IMP_TITLE), MB_OK | MB_ICONINFORMATION);
            ReloadFeeds(0);   /* 新订阅无缓存联网拉取，老订阅走缓存秒开 */
        } else {
            MessageBoxTh(g_hwnd, tr(TR_IMP_OPML_NONE), tr(TR_IMP_TITLE),
                        MB_OK | MB_ICONINFORMATION);
        }
        return;
    } else {
        MessageBoxTh(g_hwnd, tr(TR_IMP_UNKNOWN), L"LiteTune", MB_OK | MB_ICONWARNING);
    }
    free(buf);
}

/* 切换配置存储模式：0=内嵌 exe 尾部，1=外挂同目录 feeds.ini。
 * 仅由用户在此手动切换；启动时的模式一律由磁盘现状决定（见 LoadConfig） */
static void CfgSwitchMode(int external)
{
    wchar_t iniPath[MAX_PATH];
    DWORD len = 0;
    char *cfg;

    if (external == g_cfgExternal) return;
    CfgExternalPath(iniPath, MAX_PATH);

    if (external) {
        /* 切外挂：先把当前配置写入 feeds.ini，再剥离 exe 尾部内嵌配置（防尾随分发） */
        cfg = BuildConfigText(&len);
        if (!cfg) return;
        if (!WriteTextFile(iniPath, cfg, len)) {
            free(cfg);
            MessageBoxTh(g_hwnd, tr(TR_CFGMODE_FAIL), L"LiteTune", MB_OK | MB_ICONERROR);
            return;
        }
        free(cfg);
        CfgStripTail();   /* 尽力剥离，失败不影响外挂生效 */
        g_cfgExternal = 1;
        SetStatusTemp(tr(TR_CFGMODE_EXT_DONE));
    } else {
        /* 切内嵌：存在 feeds.ini 时先征得同意（切换即删除），再写尾部 */
        if (GetFileAttributesW(iniPath) != INVALID_FILE_ATTRIBUTES
            && MessageBoxTh(g_hwnd, tr(TR_CFGMODE_DELINI_Q), tr(TR_CFGMODE_CAP),
                            MB_YESNO | MB_ICONQUESTION) != IDYES)
            return;
        cfg = BuildConfigText(&len);
        if (!cfg) return;
        if (!CfgTailWriteVerified(cfg, len)) {
            free(cfg);
            MessageBoxTh(g_hwnd, tr(TR_CFGMODE_FAIL), L"LiteTune", MB_OK | MB_ICONERROR);
            return;
        }
        free(cfg);
        DeleteFileW(iniPath);
        g_cfgExternal = 0;
        SetStatusTemp(tr(TR_CFGMODE_EMB_DONE));
    }
}

/* ================= 下拉菜单（全自绘，亮/暗共用一套） ================= */
/* 所有菜单项（含子菜单）都用 MF_OWNERDRAW，由 MenuMeasureItem / MenuDrawItem
 * 统一绘制，配色随主题（ThPanel/ThText/ThSel/ThDim）。这样文字颜色、勾选符号、
 * 子菜单箭头完全可控，不会出现系统在深色底上叠黑字、彩色 ✓ emoji、
 * 或无法染色的 ▶ 三角，也省掉「亮色走系统原生」的第二套分支。 */
typedef struct MenuItemDataS {
    wchar_t *text;      /* 纯文本（自绘项不使用系统存储的文本） */
    int isPopup;        /* MF_POPUP：右侧画 chevron */
    int isChecked;      /* 创建时的 MF_CHECKED：左侧画 √ */
} MenuItemData;

/* 列宽对齐系统浅色菜单：左侧勾选栏 + 文字与箭头之间的大留白 + 右内边距。
 * 数值按原生菜单实测（同字体下总宽多 22px），改小会比亮色菜单明显偏窄 */
#define MENU_CHECK_COL_W  32
#define MENU_ARROW_COL_W  40
#define MENU_RIGHT_PAD     6

/* 菜单字体：跟随界面字号（设置里的字号级别也放大菜单），
 * 没有 g_font 时退回系统菜单字体 */
static HFONT MenuFont(void)
{
    if (g_font) return g_font;
    if (!g_menuFont) {
        NONCLIENTMETRICSW ncm;
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0))
            g_menuFont = CreateFontIndirectW(&ncm.lfMenuFont);
        if (!g_menuFont) g_menuFont = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    }
    return g_menuFont;
}

/* 追加普通项/子菜单项：统一转成自绘项 */
static void MenuAdd(HMENU m, UINT flags, UINT_PTR id, const wchar_t *text)
{
    MenuItemData *md;
    md = calloc(1, sizeof(*md));
    if (!md) {
        AppendMenuW(m, flags | MF_STRING, id, text);   /* 极端情况退回原生项 */
        return;
    }
    md->text = _wcsdup(text ? text : L"");
    md->isPopup = (flags & MF_POPUP) != 0;
    md->isChecked = (flags & MF_CHECKED) != 0;
    AppendMenuW(m, flags | MF_OWNERDRAW, id, (const wchar_t*)md);
}

static void MenuAddPopup(HMENU m, HMENU sub, const wchar_t *text, UINT flags)
{
    MenuAdd(m, MF_POPUP | (flags & (MF_CHECKED | MF_GRAYED)), (UINT_PTR)sub, text);
}

static void MenuAddSep(HMENU m)
{
    AppendMenuW(m, MF_SEPARATOR | MF_OWNERDRAW, 0, NULL);
}

/* 递归释放自绘项数据 */
static void ThemeMenuCleanup(HMENU m)
{
    int i, n;
    n = GetMenuItemCount(m);
    for (i = 0; i < n; i++) {
        MENUITEMINFOW mi;
        ZeroMemory(&mi, sizeof(mi));
        mi.cbSize = sizeof(mi);
        mi.fMask = MIIM_DATA | MIIM_SUBMENU;
        if (!GetMenuItemInfoW(m, i, TRUE, &mi)) continue;
        if (mi.dwItemData) {
            MenuItemData *md = (MenuItemData*)(ULONG_PTR)mi.dwItemData;
            free(md->text);
            free(md);
        }
        if (mi.hSubMenu) ThemeMenuCleanup(mi.hSubMenu);
    }
}

/* 菜单背景：填满菜单窗口和项之间的间隙，MIM_APPLYTOSUBMENUS 同时作用于子菜单 */
static HBRUSH ApplyMenuTheme(HMENU m)
{
    HBRUSH bg;
    MENUINFO mi;
    bg = CreateSolidBrush(ThPanel());
    ZeroMemory(&mi, sizeof(mi));
    mi.cbSize = sizeof(mi);
    mi.fMask = MIM_BACKGROUND | MIM_APPLYTOSUBMENUS;
    mi.hbrBack = bg;
    SetMenuInfo(m, &mi);
    return bg;
}

/* 主题化弹出菜单：置前 + 主题 + 清理，返回选中命令（0=取消） */
static int PopupMenu(HMENU m, HWND hwnd, POINT pt)
{
    HBRUSH bg = ApplyMenuTheme(m);
    int cmd;
    SetForegroundWindow(hwnd);
    cmd = TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                         pt.x, pt.y, 0, hwnd, NULL);
    ThemeMenuCleanup(m);
    if (bg) DeleteObject(bg);
    return cmd;
}

/* 倍速下拉：9 档直选（0.5–3.0x），当前值打勾；手机遥控设进来的非标准倍率
 * 按数值插进档位表，保证任何情况下都能看到并勾选当前值 */
static void ShowSpeedMenu(void)
{
    static const int base[] = { 50, 75, 100, 125, 150, 175, 200, 250, 300 };
    int vals[10], n = 0, i, j, custom = 1;
    HMENU m;
    RECT wr;
    POINT pt;
    wchar_t t[16];
    int cmd;

    if (!g_btnSpeed || !g_hwnd) return;
    for (i = 0; i < (int)(sizeof(base) / sizeof(base[0])); i++) {
        vals[n++] = base[i];
        if (base[i] == g_speed) custom = 0;
    }
    if (custom) {
        vals[n++] = g_speed;
        for (i = 1; i < n; i++) {          /* 插入排序，档位表始终升序 */
            int v = vals[i];
            for (j = i - 1; j >= 0 && vals[j] > v; j--) vals[j + 1] = vals[j];
            vals[j + 1] = v;
        }
    }
    m = CreatePopupMenu();
    if (!m) return;
    for (i = 0; i < n; i++) {
        SpeedTextV(vals[i], t, 16);
        MenuAdd(m, vals[i] == g_speed ? MF_CHECKED : 0, 900 + vals[i], t);
    }
    GetWindowRect(g_btnSpeed, &wr);
    pt.x = wr.left;
    pt.y = wr.bottom;
    cmd = PopupMenu(m, g_hwnd, pt);
    DestroyMenu(m);
    if (cmd >= 900) SetSpeed(cmd - 900);
}

/* 自绘菜单项尺寸：行高与浅色系统菜单一致（更紧凑），列宽留足勾选/箭头 */
static void MenuMeasureItem(HWND owner, MEASUREITEMSTRUCT *mi)
{
    HDC hdc;
    HFONT old;
    MenuItemData *md;
    TEXTMETRICW tm;
    SIZE sz;

    if (!mi->itemData) {          /* 分隔线 */
        mi->itemHeight = 8;
        mi->itemWidth  = 0;
        return;
    }
    md = (MenuItemData*)(ULONG_PTR)mi->itemData;
    hdc = GetDC(owner);
    old = (HFONT)SelectObject(hdc, MenuFont());
    GetTextMetricsW(hdc, &tm);
    GetTextExtentPoint32W(hdc, md->text, (int)wcslen(md->text), &sz);
    mi->itemHeight = tm.tmHeight + 6;
    mi->itemWidth  = sz.cx + MENU_CHECK_COL_W + MENU_ARROW_COL_W + MENU_RIGHT_PAD;
    SelectObject(hdc, old);
    ReleaseDC(owner, hdc);
}

/* 勾选符号：1px 细线 √，尺寸与系统浅色菜单的 Marlett 勾一致（不粗不大） */
static void MenuDrawCheck(HDC hdc, int cx, int cy, COLORREF clr)
{
    int i;
    /* LineTo 不画终点，斜线还会被像素归一化拉歪；逐点画保证两臂对齐 */
    for (i = 0; i <= 3; i++)
        SetPixel(hdc, cx - 4 + i, cy + i, clr);
    for (i = 0; i <= 4; i++)
        SetPixel(hdc, cx + i, cy + 2 - i, clr);
}

/* 子菜单箭头：单像素 chevron，两臂逐点镜像（同简介折叠按钮）。
 * LineTo 的斜线像素归一化会让上下臂不等长，所以改用 SetPixel */
static void MenuDrawChevron(HDC hdc, int x, int cy, COLORREF clr)
{
    int vx = x + 4, i;
    for (i = 0; i <= 4; i++) {
        SetPixel(hdc, vx - i, cy - i, clr);
        SetPixel(hdc, vx - i, cy + i, clr);
    }
}

static void MenuDrawItem(const DRAWITEMSTRUCT *di)
{
    RECT rc = di->rcItem;
    MenuItemData *md = di->itemData ? (MenuItemData*)(ULONG_PTR)di->itemData : NULL;
    int isSel  = (di->itemState & (ODS_SELECTED | ODS_HOTLIGHT)) != 0;
    int isGray = (di->itemState & ODS_GRAYED) != 0;
    int isChk  = (md && md->isChecked) || (di->itemState & ODS_CHECKED) != 0;
    int cy = (rc.top + rc.bottom) / 2;
    COLORREF fg = isGray ? ThDim() : ThText();

    FillRectColor(di->hDC, &rc, isSel ? ThSel() : ThPanel());
    if (!md) {   /* 分隔线 */
        HPEN p = CreatePen(PS_SOLID, 1, ThDim());
        HGDIOBJ old = SelectObject(di->hDC, p);
        MoveToEx(di->hDC, rc.left + MENU_RIGHT_PAD, cy, NULL);
        LineTo(di->hDC, rc.right - MENU_RIGHT_PAD, cy);
        SelectObject(di->hDC, old);
        DeleteObject(p);
        return;
    }
    if (isChk) MenuDrawCheck(di->hDC, rc.left + MENU_CHECK_COL_W / 2, cy, fg);
    if (md->isPopup) MenuDrawChevron(di->hDC, rc.right - MENU_RIGHT_PAD - 9, cy, fg);
    SetBkMode(di->hDC, TRANSPARENT);
    SetTextColor(di->hDC, fg);
    {
        RECT trc = { rc.left + MENU_CHECK_COL_W, rc.top,
                     rc.right - MENU_ARROW_COL_W, rc.bottom };
        HFONT old = (HFONT)SelectObject(di->hDC, MenuFont());
        DrawTextW(di->hDC, md->text, -1, &trc,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(di->hDC, old);
    }
    if (md->isPopup) {
        /* 系统会在 WM_DRAWITEM 返回后再补画一个原生 ▶ 箭头（颜色不可控）：
         * 画完后把右缘区域从裁剪区排除，系统箭头就被裁掉，只留我们的 chevron */
        ExcludeClipRect(di->hDC, rc.right - MENU_ARROW_COL_W, rc.top,
                        rc.right + 32, rc.bottom);
    }
}

/* 自动刷新定时器（ID 6）：周期触发，0=关；改间隔时重新武装即可 */
static void ArmAutoRefreshTimer(void)
{
    KillTimer(g_hwnd, 6);
    if (g_autoRefreshMin > 0 || PodRefreshAnyPositive()) {
        SetTimer(g_hwnd, 6, 60000, NULL);        /* 60 秒心跳，到点各自判断 */
        g_lastAutoRefreshMin = (int)(time(NULL) / 60);
    } else {
        g_lastAutoRefreshMin = 0;
    }
}

/* 手机播放/遥控：开关 HTTP 服务；开启时自动打开本机页面 */
static void TogglePhoneServer(void)
{
    if (g_httpThread) {
        PhoneServerStop();
        SetStatusTemp(tr(TR_PHONE_OFF));
    } else {
        int r = PhoneServerStart();
        if (r) {
            wchar_t url[64];
            /* 自动在本机浏览器打开，地址列表（WiFi/以太网）在网页里显示 */
            swprintf(url, 64, L"http://localhost:%u/", g_httpPort);
            ShellExecuteW(g_hwnd, L"open", url, NULL, NULL, SW_SHOWNORMAL);
            SetStatusTemp(tr(TR_PHONE_ON));
            /* 服务开了但防火墙没放行：本机页面正常，手机会一直转圈 */
            if (r == 2)
                MessageBoxTh(g_hwnd, tr(TR_PHONE_FW), tr(TR_PHONE_TITLE),
                            MB_OK | MB_ICONWARNING);
        } else {
            MessageBoxTh(g_hwnd, tr(TR_PHONE_FAIL), tr(TR_PHONE_TITLE), MB_OK | MB_ICONERROR);
        }
    }
}

/* 设置里改重连参数：当前会话立即生效；预缓冲只在下次开台时应用 */
static void ApplyPlaybackSettings(void)
{
    PbPlayer *p = (PbPlayer*)g_pbPlayer;
    if (p) PbSetReconnect(p, g_reconnectDelayMs, g_reconnectMax);
}

static void OnSettingsButton(void)
{
    HMENU menu = CreatePopupMenu();
    HMENU sub  = CreatePopupMenu();
    HMENU lang = CreatePopupMenu();
    HMENU exp  = CreatePopupMenu();
    HMENU cm   = CreatePopupMenu();
    POINT pt;
    int cmd;
    wchar_t curDir[MAX_PATH];
    wchar_t fontItem[32];

    static const int mins[] = { 15, 30, 45, 60, 90, 120 };
    static const int nMins = sizeof(mins) / sizeof(mins[0]);
    int i;

    MenuAdd(menu, 0, 1, tr(TR_M_OPEN_CACHE));
    MenuAdd(menu, 0, 2, tr(TR_M_CHANGE_CACHE));
    /* 自动清理已取消，只保留手动清理；清理入口下移到菜单底部（破坏性操作单独成区） */
    {
        /* 自动刷新：关 / 30 / 60 / 120 / 360 分钟，单选勾选 */
        static const int arms[] = { 30, 60, 120, 360 };
        HMENU ar = CreatePopupMenu();
        int ai;
        MenuAdd(ar, g_autoRefreshMin == 0 ? MF_CHECKED : 0, 40, tr(TR_CC_OFF));
        for (ai = 0; ai < 4; ai++) {
            wchar_t t[32];
            swprintf(t, 32, tr(TR_AR_MIN_FMT), arms[ai]);
            MenuAdd(ar, g_autoRefreshMin == arms[ai] ? MF_CHECKED : 0, 41 + ai, t);
        }
        MenuAddSep(ar);
        MenuAdd(ar, 0, 46, tr(TR_M_REFRESH_NOW));
        MenuAddPopup(menu, ar, tr(TR_M_AUTOREFRESH), 0);
    }
    MenuAdd(menu, g_traySound ? MF_CHECKED : 0, 45, tr(TR_M_TRAY_SOUND));
    MenuAdd(menu, 0, 50, tr(TR_M_PLAYBACK));   /* 打开播放设置弹窗 */
    MenuAddSep(menu);
    MenuAdd(menu, 0, 22, tr(TR_M_IMPORT));
    /* 导出顺序：配置文件 → OPML → 电台（三项都是“名称 (扩展名)”同一风格） */
    MenuAdd(exp, 0, 24, tr(TR_M_EXP_INI));
    MenuAdd(exp, 0, 23, tr(TR_M_EXP_OPML));
    MenuAdd(exp, 0, 35, tr(TR_M_EXP_M3U));
    MenuAddPopup(menu, exp, tr(TR_M_EXPORT), 0);
    MenuAddSep(menu);
    MenuAdd(menu, g_darkMode ? MF_CHECKED : 0, 4, tr(TR_M_NIGHT));
    MenuAdd(lang, g_lang == 0 ? MF_CHECKED : 0, 20, tr(TR_LANG_ZH));
    MenuAdd(lang, g_lang == 1 ? MF_CHECKED : 0, 21, tr(TR_LANG_EN));
    MenuAddPopup(menu, lang, tr(TR_M_LANGUAGE), 0);
    MenuAdd(cm, g_cfgExternal ? 0 : MF_CHECKED, 25, tr(TR_M_CFG_EMB));
    MenuAdd(cm, g_cfgExternal ? MF_CHECKED : 0, 26, tr(TR_M_CFG_EXT));
    MenuAddPopup(menu, cm, tr(TR_M_CFGMODE), 0);
    for (i = 0; i < nMins; i++) {
        wchar_t t[32];
        swprintf(t, 32, tr(TR_SHUT_IN_MINS_FMT), mins[i]);
        MenuAdd(sub, 0, 100 + mins[i], t);
    }
    MenuAddSep(sub);
    MenuAdd(sub, 0, 8, tr(TR_M_CUSTOM));
    MenuAddSep(sub);
    MenuAdd(sub, g_shutdownAt ? MF_CHECKED : (MF_GRAYED | MF_CHECKED), 5, tr(TR_M_SHUT_CANCEL));
    /* 定时关机生效时，父项左侧也显示 √（与其它多选项一致） */
    MenuAddPopup(menu, sub, tr(TR_M_SHUTDOWN), g_shutdownAt ? MF_CHECKED : 0);
    swprintf(fontItem, 32, tr(TR_M_FONT_FMT),
        g_fontLevel == 0 ? tr(TR_FONT_S) : g_fontLevel == 1 ? tr(TR_FONT_M) : tr(TR_FONT_L));
    MenuAdd(menu, 0, 6, fontItem);
    MenuAddSep(menu);
    /* 清理缓存与程序痕迹：会删文件和防火墙规则，与普通设置隔开放在最下方 */
    MenuAdd(menu, 0, 34, tr(TR_M_CLEAN_ORPHAN));
    MenuAdd(menu, 0, 51, tr(TR_M_LISTENBRAINZ));   /* ListenBrainz 放在关于前面 */
    MenuAdd(menu, 0, 7, tr(TR_M_ABOUT));

    GetCursorPos(&pt);
    {
        HBRUSH bg = ApplyMenuTheme(menu);
        cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY,
            pt.x, pt.y, 0, g_hwnd, NULL);
        ThemeMenuCleanup(menu);
        if (bg) DeleteObject(bg);
    }
    DestroyMenu(menu);   /* 级联销毁子菜单 */
    if (cmd == 0) return;

    /* 外观/语言/定时类命令先处理，不涉及缓存目录 */
    if (cmd == 22) { DoImport(); return; }
    if (cmd == 46) { ReloadFeeds(1); return; }   /* 立即刷新全部订阅 */
    if (cmd == 34) {                             /* 清理缓存（可选范围/类型） */
        ShowCleanCacheDialog(0, CL_ALL);
        return;
    }
    if (cmd == 23) { DoExportOpml(); return; }
    if (cmd == 24) { DoExportIni(); return; }
    if (cmd == 35) { DoExportM3u(); return; }
    if (cmd == 25) { CfgSwitchMode(0); return; }
    if (cmd == 26) { CfgSwitchMode(1); return; }
    if (cmd >= 40 && cmd <= 44) {   /* 自动刷新：关/30/60/120/360 分钟 */
        wchar_t t[64], d[32];
        static const int vals[] = { 0, 30, 60, 120, 360 };
        g_autoRefreshMin = vals[cmd - 40];
        ArmAutoRefreshTimer();
        if (g_autoRefreshMin > 0) swprintf(d, 32, tr(TR_AR_MIN_FMT), g_autoRefreshMin);
        else wcscpy_s(d, 32, tr(TR_CC_OFF));
        swprintf(t, 64, tr(TR_AR_SET_FMT), d);
        SetStatusTemp(t);
        return;
    }
    if (cmd == 45) {
        g_traySound = !g_traySound;
        SetStatusTemp(g_traySound ? tr(TR_SOUND_ON) : tr(TR_SOUND_OFF));
        return;
    }
    if (cmd == 50) {                /* 播放缓冲与重连弹窗 */
        ShowPlaybackSettings();
        return;
    }
    if (cmd == 51) {                /* ListenBrainz 上传设置 */
        ShowListenBrainz();
        return;
    }
    if (cmd == 4) {
        g_darkMode = !g_darkMode;
        ApplyTheme();
        SetStatusTemp(g_darkMode ? tr(TR_NIGHT_ON) : tr(TR_NIGHT_OFF));
        return;
    }
    if (cmd == 20 || cmd == 21) {
        int nl = (cmd == 21) ? 1 : 0;
        if (nl != g_lang) { g_lang = nl; ApplyLanguage(); }
        return;
    }
    if (cmd == 7) {
        MessageBoxTh(g_hwnd, tr(TR_ABOUT_TEXT), tr(TR_M_ABOUT),
                    MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (cmd == 5) { SetShutdownTimer(0); return; }
    if (cmd == 8) { AskCustomShutdown(); return; }
    if (cmd >= 100) { SetShutdownTimer(cmd - 100); return; }
    if (cmd == 6) {
        ChangeFontLevel((g_fontLevel + 1) % 3);
        SetStatusTemp(tr(TR_FONT_SWITCHED));
        return;
    }

    CacheDir(curDir, MAX_PATH);   /* 保留末尾反斜杠：计数/移动都需要它 */

    if (cmd == 1) {
        wchar_t openDir[MAX_PATH];
        wcsncpy(openDir, curDir, MAX_PATH);
        openDir[MAX_PATH - 1] = 0;
        openDir[wcslen(openDir) - 1] = 0;   /* 浏览时去掉末尾反斜杠 */
        ShellExecuteW(g_hwnd, L"open", openDir, NULL, NULL, SW_SHOWNORMAL);
    } else if (cmd == 2) {
        wchar_t newPath[MAX_PATH] = L"";
        if (BrowseCacheDir(g_hwnd, newPath, MAX_PATH)) {
            int oldHasFiles = CountCacheFiles(curDir);   /* curDir 带反斜杠 */
            wchar_t newDir[MAX_PATH];
            swprintf(newDir, MAX_PATH, L"%s\\", newPath);
            /* 先问要不要移动；用户确认移动后才检查同名冲突（有冲突则只切换不移动） */
            if (_wcsicmp(curDir, newDir) != 0 && oldHasFiles > 0) {
                int activeDl = ActiveDownloadCount();
                wchar_t msg[256];
                if (activeDl > 0)
                    swprintf(msg, 256, tr(TR_MOVE_Q_NEW_DL_FMT),
                             oldHasFiles, activeDl);
                else
                    swprintf(msg, 256, tr(TR_MOVE_Q_NEW_FMT), oldHasFiles);
                if (MessageBoxTh(g_hwnd, msg, tr(TR_MOVE_CACHE), MB_YESNO | MB_ICONQUESTION) == IDYES) {
                    if (CacheDirHasConflict(curDir, newDir)) {
                        MessageBoxTh(g_hwnd, tr(TR_DIR_CONFLICT), tr(TR_M_CHANGE_CACHE),
                                     MB_OK | MB_ICONWARNING);
                    } else {
                        MoveCacheFiles(curDir, newDir);
                    }
                }
            }
            wcsncpy(g_cacheDir, newPath, MAX_PATH - 1);
            g_cacheDir[MAX_PATH - 1] = 0;
            EnsureCacheDir();
            SetStatusTemp(tr(TR_CACHE_CHANGED));
        }
    }

    /* 目录变了：刷新“已缓存”虚拟行；正在看离线列表则重建内容并保持选中 */
    if (cmd == 2) {
        RefreshCachedEntry();
        if (g_viewCached) {
            int sel = (int)SendMessageW(g_listPod, LB_GETCURSEL, 0, 0);
            FreeCachePodcast();
            LoadCachePodcast();
            FillEpisodeList();
            if (sel < 0) sel = (g_podCacheRow >= 0) ? g_podCacheRow : 0;
            LbSelectOne(g_listPod, sel);
        }
    }
}

/* ---- 托盘悬停迷你控制浮窗 ---- */
/* 单窗口自绘：5 个按钮（上一曲/播放暂停/下一曲/随机/退出），
 * 悬停即高亮；点击直接执行，不再转发 WM_COMMAND 给子按钮 */
#define FLY_BTN_N 5

/* 客户区坐标 → 按钮下标，-1=空白 */
static int FlyBtnAt(int x, int y)
{
    int span = FLY_BTN_N * FLY_BTN + (FLY_BTN_N - 1) * FLY_GAP;
    int id;
    if (x < FLY_PAD || x >= FLY_PAD + span ||
        y < FLY_PAD || y >= FLY_PAD + FLY_BTN)
        return -1;
    id = (x - FLY_PAD) / (FLY_BTN + FLY_GAP);
    return (id >= FLY_BTN_N) ? -1 : id;
}

/* 点击执行；退出用 WM_CLOSE 走正常收尾（保存配置、销毁托盘图标）。
 * 其余动作执行后浮窗保持显示（移开才消失），但播放状态可能变了，
 * 需要重绘刷新播放/暂停图标 */
static void FlyAction(int id)
{
    if (id == 0) PlayAdjacent(-1);
    else if (id == 1) PauseResume();
    else if (id == 2) PlayAdjacent(+1);
    else if (id == 3) {
        int pod = (g_playPod >= 0) ? g_playPod : g_curPod;
        int n;
        if (pod < 0) return;
        n = (pod == g_podCount) ? g_cachePod.epCount : g_pods[pod].epCount;
        if (n > 0) RequestPlayEpisode(pod, rand() % n);
    } else if (id == 4) {
        if (g_flyTip) ShowWindow(g_flyTip, SW_HIDE);
        if (g_fly) ShowWindow(g_fly, SW_HIDE);
        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
        return;
    }
    if (g_fly) InvalidateRect(g_fly, NULL, TRUE);
}

/* 浮窗按钮 tooltip 文案（复用任务栏缩略图按钮的名字） */
static const wchar_t *FlyTipText(int id)
{
    if (id == 0) return tr(TR_TB_PREV);
    if (id == 1) return (g_playState == 1) ? tr(TR_TB_PAUSE) : tr(TR_TB_PLAY);
    if (id == 2) return tr(TR_TB_NEXT);
    if (id == 3) return tr(TR_TB_SHUFFLE);
    return tr(TR_TB_EXIT);
}

static void FlyTipShow(HWND hwnd, int id)
{
    TOOLINFOW ti;
    POINT sp;
    if (!g_flyTip) return;
    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(ti);
    ti.hwnd = hwnd;
    ti.uId = 1;
    if (id < 0) {
        SendMessageW(g_flyTip, TTM_TRACKACTIVATE, FALSE, (LPARAM)&ti);
        return;
    }
    ti.lpszText = (LPWSTR)FlyTipText(id);
    SendMessageW(g_flyTip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
    GetCursorPos(&sp);
    SendMessageW(g_flyTip, TTM_TRACKPOSITION, 0,
        MAKELPARAM(sp.x + 12, sp.y + 22));
    SendMessageW(g_flyTip, TTM_TRACKACTIVATE, TRUE, (LPARAM)&ti);
}

static LRESULT CALLBACK FlyoutProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        int i;
        GetClientRect(hwnd, &rc);
        FillRectColor(hdc, &rc, ThFlyBg());
        for (i = 0; i < FLY_BTN_N; i++) {
            RECT br;
            int kind;
            br.left  = FLY_PAD + i * (FLY_BTN + FLY_GAP);
            br.top   = FLY_PAD;
            br.right = br.left + FLY_BTN;
            br.bottom = br.top + FLY_BTN;
            if (i == g_flyHover) FillRectColor(hdc, &br, ThFlyHover());
            kind = (i == 0) ? ICO_PREV
                 : (i == 1) ? ((g_playState == 1) ? ICO_PAUSE : ICO_PLAY)
                 : (i == 2) ? ICO_NEXT
                 : (i == 3) ? ICO_SHUFFLE : ICO_CROSS;
            DrawGlyph(hdc, &br, kind,
                (i == 4) ? RGB(255, 120, 120) : ThFlyIcon(), 0, 0);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        /* 悬停高亮：按固定网格算出按钮下标 */
        int id = FlyBtnAt(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (id != g_flyHover) {
            g_flyHover = id;
            InvalidateRect(hwnd, NULL, TRUE);
            FlyTipShow(hwnd, id);   /* tooltip 跟随悬停按钮 */
        }
        {
            TRACKMOUSEEVENT tme;
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            tme.dwHoverTime = 0;
            TrackMouseEvent(&tme);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        if (g_flyHover != -1) {
            g_flyHover = -1;
            InvalidateRect(hwnd, NULL, TRUE);
        }
        FlyTipShow(hwnd, -1);
        return 0;
    case WM_LBUTTONUP: {
        int id = FlyBtnAt(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (id >= 0) FlyAction(id);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void CreateFlyout(HINSTANCE hInst)
{
    HRGN rgn;
    /* NOACTIVATE：悬停弹出，不能抢走当前窗口焦点 */
    g_fly = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        FLY_CLASS, NULL, WS_POPUP,
        0, 0, FLY_W, FLY_H, NULL, NULL, hInst, NULL);
    if (!g_fly) return;
    /* 圆角窗口：客户端整体裁成圆角矩形，WM_PAINT 直接填满 */
    rgn = CreateRoundRectRgn(0, 0, FLY_W + 1, FLY_H + 1, 10, 10);
    SetWindowRgn(g_fly, rgn, TRUE);   /* 成功后 region 归系统所有，不再删除 */
    /* tracking tooltip：跟随光标显示按钮名（同标题栏 CapTip 方案） */
    g_flyTip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
        WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0,
        g_fly, NULL, hInst, NULL);
    if (g_flyTip) {
        TOOLINFOW ti;
        ZeroMemory(&ti, sizeof(ti));
        ti.cbSize = sizeof(ti);
        ti.uFlags = TTF_TRACK | TTF_ABSOLUTE;
        ti.hwnd = g_fly;
        ti.uId = 1;
        ti.lpszText = L"";
        SendMessageW(g_flyTip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
        SendMessageW(g_flyTip, TTM_SETMAXTIPWIDTH, 0, 160);
        ThemeTipSubclass(g_flyTip);
    }
}

/* 托盘图标屏幕矩形；拿不到时用光标位置估计 */
static void TrayIconRect(HWND hwnd, RECT *rc)
{
    NOTIFYICONIDENTIFIER niid;
    POINT pt;
    ZeroMemory(&niid, sizeof(niid));
    niid.cbSize = sizeof(niid);
    niid.hWnd = hwnd;
    niid.uID = 1;
    if (Shell_NotifyIconGetRect(&niid, rc) == S_OK) return;
    GetCursorPos(&pt);
    SetRect(rc, pt.x - 8, pt.y - 8, pt.x + 8, pt.y + 8);
}

/* 在托盘图标正上方弹出浮窗（底边贴图标顶边，夹到屏幕工作区内） */
static void ShowFlyout(void)
{
    RECT ir, wr;
    HMONITOR mon;
    MONITORINFO mi;
    if (!g_fly) return;
    g_flyHover = -1;
    TrayIconRect(g_hwnd, &ir);
    wr.left = (ir.left + ir.right) / 2 - FLY_W / 2;
    wr.top = ir.top - FLY_H - 6;    /* 图标上方 6px：不挡图标本身和邻居 */
    wr.right = wr.left + FLY_W;
    wr.bottom = wr.top + FLY_H;
    mi.cbSize = sizeof(mi);
    mon = MonitorFromRect(&ir, MONITOR_DEFAULTTONEAREST);
    if (GetMonitorInfoW(mon, &mi)) {
        if (wr.left < mi.rcWork.left) {
            wr.right += mi.rcWork.left - wr.left; wr.left = mi.rcWork.left;
        }
        if (wr.right > mi.rcWork.right) {
            wr.left -= wr.right - mi.rcWork.right; wr.right = mi.rcWork.right;
        }
        if (wr.top < mi.rcWork.top) {
            wr.bottom += mi.rcWork.top - wr.top; wr.top = mi.rcWork.top;
        }
        if (wr.bottom > mi.rcWork.bottom) {
            wr.top -= wr.bottom - mi.rcWork.bottom; wr.bottom = mi.rcWork.bottom;
        }
    }
    SetWindowPos(g_fly, HWND_TOPMOST, wr.left, wr.top, 0, 0,
        SWP_NOSIZE | SWP_SHOWWINDOW);
}

/* ---- 任务栏缩略图工具栏（ITaskbarList3） ---- */
/* 任务栏/开始菜单是否为浅色（SystemUsesLightTheme=1）。缩略图工具栏按钮由
 * 任务栏绘制底色，浅色下必须用深色图标，否则白图标几乎看不见。 */
static int TaskbarIsLight(void)
{
    DWORD v = 0, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"SystemUsesLightTheme", RRF_RT_REG_DWORD, NULL, &v, &sz) == ERROR_SUCCESS)
        return v != 0;
    return 0;   /* 读不到（如 Win7）按深色处理 */
}

/* 创建 16x16 真彩带 alpha 的图标：背景全透明，图形不透明白色。
 * GDI 不写 alpha 通道，画完后扫描像素，把有色像素的 A 补成 255。 */
static HICON CreateTbIcon(int kind)
{
    HDC sc = GetDC(NULL), cdc, mdc;
    HBITMAP cb, mb, ob1, ob2;
    HICON ico;
    BITMAPINFO bi;
    unsigned char *bits;
    RECT rc = { 0, 0, 16, 16 };
    ICONINFO ii;
    int i;

    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = 16;
    bi.bmiHeader.biHeight = -16;          /* 自上而下 */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    cb = CreateDIBSection(sc, &bi, DIB_RGB_COLORS, (void**)&bits, NULL, 0);
    cdc = CreateCompatibleDC(sc);
    ob1 = (HBITMAP)SelectObject(cdc, cb);
    {
        COLORREF col = TaskbarIsLight() ? RGB(28,28,28) : RGB(255,255,255);
        DrawGlyph(cdc, &rc, kind, col, 0, 0);
    }
    /* 补 alpha：BGRA 中任一通道非 0 即图形像素 */
    for (i = 0; i < 16 * 16; i++) {
        if (bits[i*4] | bits[i*4+1] | bits[i*4+2])
            bits[i*4+3] = 255;
    }
    SelectObject(cdc, ob1);

    /* AND 遮罩全 0：整块都用彩色位图（含 alpha 混合） */
    mb = CreateBitmap(16, 16, 1, 1, NULL);
    mdc = CreateCompatibleDC(sc);
    ob2 = (HBITMAP)SelectObject(mdc, mb);
    FillRect(mdc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
    SelectObject(mdc, ob2);

    ii.fIcon = TRUE; ii.xHotspot = 0; ii.yHotspot = 0;
    ii.hbmMask = mb; ii.hbmColor = cb;
    ico = CreateIconIndirect(&ii);
    DeleteObject(mb); DeleteObject(cb);
    DeleteDC(cdc); DeleteDC(mdc);
    ReleaseDC(NULL, sc);
    return ico;
}

/* 响应 WM_TASKBARBUTTONCREATED：创建并挂接缩略图按钮。
 * Explorer 重启会重播此消息，先释放旧图标/COM 对象防泄漏 */
static void InitThumbbar(void)
{
    THUMBBUTTON tb[4];
    HRESULT hr;
    int i;
    if (!g_wmTaskbarBtnCreated) return;

    if (g_taskbar) { g_taskbar->lpVtbl->Release(g_taskbar); g_taskbar = NULL; }
    for (i = 0; i < 5; i++)
        if (g_tbIco[i]) { DestroyIcon(g_tbIco[i]); g_tbIco[i] = NULL; }

    hr = CoCreateInstance(&CLSID_TaskbarList, NULL, CLSCTX_INPROC_SERVER,
                          &IID_ITaskbarList3, (void**)&g_taskbar);
    if (FAILED(hr) || !g_taskbar) return;
    hr = g_taskbar->lpVtbl->HrInit(g_taskbar);
    if (FAILED(hr)) { g_taskbar->lpVtbl->Release(g_taskbar); g_taskbar = NULL; return; }

    g_tbIco[0] = CreateTbIcon(TB_PREV);
    g_tbIco[1] = CreateTbIcon(TB_PLAY);
    g_tbIco[2] = CreateTbIcon(TB_PAUSE);
    g_tbIco[3] = CreateTbIcon(TB_NEXT);
    g_tbIco[4] = CreateTbIcon(TB_SHUFFLE);

    ZeroMemory(tb, sizeof(tb));
    tb[0].dwMask = THB_ICON | THB_TOOLTIP | THB_FLAGS;
    tb[0].iId = 0; tb[0].hIcon = g_tbIco[0];
    wcscpy_s(tb[0].szTip, 260, tr(TR_TB_PREV));
    tb[0].dwFlags = THBF_ENABLED;

    tb[1].dwMask = THB_ICON | THB_TOOLTIP | THB_FLAGS;
    tb[1].iId = 1; tb[1].hIcon = g_tbIco[1];
    wcscpy_s(tb[1].szTip, 260, tr(TR_TB_PAUSE));
    tb[1].dwFlags = THBF_ENABLED;

    tb[2].dwMask = THB_ICON | THB_TOOLTIP | THB_FLAGS;
    tb[2].iId = 2; tb[2].hIcon = g_tbIco[3];
    wcscpy_s(tb[2].szTip, 260, tr(TR_TB_NEXT));
    tb[2].dwFlags = THBF_ENABLED;

    tb[3].dwMask = THB_ICON | THB_TOOLTIP | THB_FLAGS;
    tb[3].iId = 3; tb[3].hIcon = g_tbIco[4];
    wcscpy_s(tb[3].szTip, 260, tr(TR_TB_SHUFFLE));
    tb[3].dwFlags = THBF_ENABLED;

    g_taskbar->lpVtbl->ThumbBarAddButtons(g_taskbar, g_hwnd, 4, tb);
}

/* 播放/暂停状态切换时更新缩略图按钮图标 */
static void UpdateThumbbarPlayPause(void)
{
    THUMBBUTTON tb;
    if (!g_taskbar) return;
    ZeroMemory(&tb, sizeof(tb));
    tb.dwMask = THB_ICON | THB_TOOLTIP;
    tb.iId = 1;
    tb.hIcon = g_tbIco[g_playState == 1 ? 2 : 1];   /* 播放中显示暂停图标 */
    wcscpy_s(tb.szTip, 260, g_playState == 1 ? tr(TR_TB_PAUSE) : tr(TR_TB_PLAY));
    g_taskbar->lpVtbl->ThumbBarUpdateButtons(g_taskbar, g_hwnd, 1, &tb);
    if (g_fly) InvalidateRect(g_fly, NULL, TRUE);   /* 浮窗播放/暂停图标同步 */
}

/* ================= 工具提示 ================= */
/* 给按钮加一条固定文本的系统 tooltip。
 * TTF_SUBCLASS 让 tooltip 自己子类化控件窗口拦截鼠标消息；
 * 本程序的 PanelProc 是更早安装的外层子类，二者通过
 * SetWindowSubclass/CallWindowProc 链式共存，互不影响。 */
static void AddButtonTip(HWND btn, const wchar_t *text)
{
    TOOLINFOW ti;
    if (!g_hwndTip || !btn) return;
    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = GetParent(btn);
    ti.uId = (UINT_PTR)btn;
    ti.lpszText = (LPWSTR)text;
    SendMessageW(g_hwndTip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
}

static const wchar_t* PlayModeTipText(void)
{
    return g_playMode == 1 ? tr(TR_PM_SHUFFLE) :
           g_playMode == 2 ? tr(TR_PM_REPEAT) :
           g_playMode == 3 ? tr(TR_PM_ONCE) : tr(TR_PM_ORDER);
}

/* 切换播放模式并刷新按钮图标 + 按钮 tooltip（不改动状态行） */
static void CyclePlayMode(void)
{
    g_playMode = (g_playMode + 1) % 4;
    InvalidateRect(g_btnPlayMode, NULL, TRUE);
    UpdateTipText(g_btnPlayMode, PlayModeTipText());
}

/* 播客自定义提示窗过程：左侧封面，右侧标题+作者 */
static LRESULT CALLBACK PodTipProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(h, &ps);
        RECT rc;
        int coverW = 96;
        GetClientRect(h, &rc);
        /* 深色主题：自绘背景/边框/文字，不再用系统 COLOR_INFOBK */
        {
            HBRUSH bg = CreateSolidBrush(ThPanel());
            HPEN bp = CreatePen(PS_SOLID, 1, ThDim());
            FillRect(hdc, &rc, bg);
            SelectObject(hdc, bp);
            SelectObject(hdc, GetStockObject(NULL_BRUSH));
            Rectangle(hdc, rc.left, rc.top, rc.right, rc.bottom);
            DeleteObject(bg); DeleteObject(bp);
        }
        if (g_tipIsRadio && g_tipPodIdx >= 0 && g_tipPodIdx < g_radioCount) {
            /* 电台：无封面，只列台名 / 地址 / 当前曲目（窗口高度已按行数收紧） */
            RadioStation *r = &g_radios[g_tipPodIdx];
            int pad = 8;
            RECT r1 = { pad, pad, rc.right - pad, pad + 20 };
            RECT r2 = { pad, pad + 20, rc.right - pad, pad + 40 };
            RECT r3 = { pad, pad + 40, rc.right - pad, pad + 60 };
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, ThText());
            SelectObject(hdc, g_fontBold);
            DrawTextW(hdc, r->name, -1, &r1,
                DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            SetTextColor(hdc, ThDim());
            SelectObject(hdc, g_fontSmall);
            DrawTextW(hdc, r->url, -1, &r2,
                DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            if (g_tipPodIdx == g_radioPlayIdx && g_icyCurTitle[0]) {
                wchar_t now[600];
                swprintf(now, 600, L"%s %s", tr(TR_NOW_PLAYING), g_icyCurTitle);
                SetTextColor(hdc, ThAccent());
                DrawTextW(hdc, now, -1, &r3,
                    DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }
        } else if (g_tipPodIdx >= 0 && g_tipPodIdx < g_podCount) {
            Podcast *p = &g_pods[g_tipPodIdx];
            int pad = 10;
            int coverH = coverW;
            int textX  = pad + coverW + 14;
            int maxR   = rc.right - pad;
            RECT rci = { pad, pad, pad + coverW, pad + coverH };
            RECT rct = { textX, pad + 4, maxR, pad + 32 };
            RECT rca = { textX, pad + 34, maxR, pad + 60 };
            RECT rcd = { textX, pad + 62, maxR, rc.bottom - pad };
            /* 封面：保持比例绘制 */
            if (p->hImage) {
                BITMAP bm;
                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP old = (HBITMAP)SelectObject(mem, p->hImage);
                GetObject(p->hImage, sizeof(bm), &bm);
                if (bm.bmWidth > 0 && bm.bmHeight > 0) {
                    double r1 = (double)coverW / bm.bmWidth;
                    double r2 = (double)coverW / bm.bmHeight;
                    double r = r1 < r2 ? r1 : r2;
                    int dw = (int)(bm.bmWidth * r + 0.5);
                    int dh = (int)(bm.bmHeight * r + 0.5);
                    int dx = rci.left + (coverW - dw) / 2;
                    int dy = rci.top + (coverW - dh) / 2;
                    FillRectColor(hdc, &rci, ThPodCoverBg());
                    SetStretchBltMode(hdc, HALFTONE);
                    StretchBlt(hdc, dx, dy, dw, dh, mem, 0, 0, bm.bmWidth, bm.bmHeight, SRCCOPY);
                }
                SelectObject(mem, old);
                DeleteDC(mem);
            } else {
                FillRectColor(hdc, &rci, ThPodCoverBg());
            }
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, ThText());
            SelectObject(hdc, g_fontBold);
            DrawTextW(hdc, p->title ? p->title : tr(TR_UNTITLED), -1, &rct,
                DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
            SetTextColor(hdc, ThDim());
            SelectObject(hdc, g_fontSmall);
            DrawTextW(hdc, p->author ? p->author : L"", -1, &rca,
                DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
            SetTextColor(hdc, ThDim());
            if (p->desc)
                DrawTextW(hdc, p->desc, -1, &rcd,
                    DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* 根据鼠标在播客列表中的位置，更新并显示自定义播客提示 */
static void UpdatePodTipFromPoint(POINT pt)
{
    int idx, row, cnt;
    RECT irc;
    POINT screen;
    int isRadio = (g_activeTab == 1);
    cnt = isRadio ? g_radioViewCount : g_podViewCount;
    row = (int)SendMessageW(g_listPod, LB_ITEMFROMPOINT, 0, MAKELPARAM(pt.x, pt.y));
    if (row < 0 || row >= cnt) { ShowWindow(g_hwndPodTip, SW_HIDE); return; }
    idx = isRadio ? RadioIdxOfRow(row) : PodIdxOfRow(row);
    if (idx < 0 || (isRadio && idx >= g_radioCount)) { ShowWindow(g_hwndPodTip, SW_HIDE); return; }
    if (idx != g_tipPodIdx || isRadio != g_tipIsRadio) {
        g_tipPodIdx = idx;
        g_tipIsRadio = isRadio;
        InvalidateRect(g_hwndPodTip, NULL, TRUE);
    }
    /* 定位到条目右下方，避免遮挡文字 */
    SendMessageW(g_listPod, LB_GETITEMRECT, row, (LPARAM)&irc);
    screen.x = irc.right; screen.y = irc.top;
    ClientToScreen(g_listPod, &screen);
    if (isRadio) {
        /* 电台提示只有文本：按内容量尺寸，不再沿用播客封面大卡（360x120） */
        RadioStation *r = &g_radios[idx];
        HDC dc = GetDC(g_hwndPodTip);
        int w = 120, lines = 2;
        SIZE sz;
        if (dc) {
            SelectObject(dc, g_fontBold);
            GetTextExtentPoint32W(dc, r->name, (int)wcslen(r->name), &sz);
            if (sz.cx > w) w = sz.cx;
            SelectObject(dc, g_fontSmall);
            GetTextExtentPoint32W(dc, r->url, (int)wcslen(r->url), &sz);
            if (sz.cx > w) w = sz.cx;
            if (idx == g_radioPlayIdx && g_icyCurTitle[0]) {
                SIZE s2;
                GetTextExtentPoint32W(dc, g_icyCurTitle, (int)wcslen(g_icyCurTitle), &s2);
                if (s2.cx + 60 > w) w = s2.cx + 60;
                lines = 3;
            }
            ReleaseDC(g_hwndPodTip, dc);
        }
        w += 16;
        if (w > 460) w = 460;
        SetWindowPos(g_hwndPodTip, HWND_TOPMOST, screen.x + 6, screen.y,
                     w, 16 + lines * 20, SWP_NOACTIVATE);
    } else {
        /* 播客提示卡固定尺寸（96 封面 + 右侧文字，360×120 留足空间）；
         * 必须每次都 SetSize，否则上一次电台提示会把窗口缩成文本小尺寸 */
        SetWindowPos(g_hwndPodTip, HWND_TOPMOST, screen.x + 6, screen.y,
                     360, 120, SWP_NOACTIVATE);
    }
    ShowWindow(g_hwndPodTip, SW_SHOWNA);
}

/* ================= 窗口过程 ================= */
/* ================= 自绘标题栏（非客户区） ================= */
/* 去掉系统标题栏，自己在 NC 区画一条：最小化到任务栏 / 最小化到托盘 /
 * 最大化-还原 / 关闭。保留 WS_THICKFRAME：边缘缩放、拖动、贴边吸附、
 * 双击最大化都仍是系统原生行为，只是按钮由我们画。 */
#define TITLE_H     30   /* 自绘标题栏高度 */
#define FRAME_W      4   /* 可拖拽边框厚度 */
#define CAP_BTN_W   44   /* 单个标题栏按钮宽度 */

enum { CAP_MIN, CAP_TRAY, CAP_MAX, CAP_CLOSE, CAP_BTN_N };
static int g_capHover  = -1;   /* 悬停的按钮索引，-1=无 */
static int g_capActive = 1;    /* 窗口是否激活（标题文字变灰） */

/* 标题栏几何（窗口坐标系；最大化时边框挂在屏幕外也能算对） */
static void CaptionMetrics(HWND hwnd, RECT *band)
{
    RECT wr, cr;
    POINT tl = { 0, 0 };
    int cx, cy;
    GetWindowRect(hwnd, &wr);
    GetClientRect(hwnd, &cr);
    ClientToScreen(hwnd, &tl);
    cx = tl.x - wr.left;
    cy = tl.y - wr.top;
    band->left = cx;
    band->right = cx + cr.right;
    band->top = cy - TITLE_H;
    band->bottom = cy;
}

/* 屏幕坐标点在哪个标题栏按钮上；-1=不是按钮 */
static int CaptionButtonAt(HWND hwnd, POINT sp)
{
    RECT band, wr;
    int i;
    CaptionMetrics(hwnd, &band);
    GetWindowRect(hwnd, &wr);
    if (sp.y < band.top + wr.top || sp.y >= band.bottom + wr.top) return -1;
    for (i = 0; i < CAP_BTN_N; i++) {
        int x0 = band.right - CAP_BTN_W * (CAP_BTN_N - i) + wr.left;
        if (sp.x >= x0 && sp.x < x0 + CAP_BTN_W) return i;
    }
    return -1;
}

/* 标题栏按钮文案（悬停 tooltip 用） */
static const wchar_t *CapTipText(int idx)
{
    switch (idx) {
    case CAP_MIN:   return tr(TR_CAP_MIN);
    case CAP_TRAY:  return tr(TR_CAP_TRAY);
    case CAP_MAX:   return IsZoomed(g_hwnd) ? tr(TR_CAP_RESTORE) : tr(TR_CAP_MAX);
    case CAP_CLOSE: return tr(TR_CAP_CLOSE);
    }
    return L"";
}

/* 在按钮正下方显示追踪 tooltip */
static void CapTipShow(HWND hwnd, int idx)
{
    TOOLINFOW ti;
    RECT band, wr;
    if (!g_hwndCapTip || idx < 0) return;
    CaptionMetrics(hwnd, &band);
    GetWindowRect(hwnd, &wr);
    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_TRACK | TTF_ABSOLUTE;
    ti.hwnd = hwnd;
    ti.uId = 1;
    ti.lpszText = (LPWSTR)CapTipText(idx);
    SendMessageW(g_hwndCapTip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
    SendMessageW(g_hwndCapTip, TTM_TRACKPOSITION, 0,
        MAKELPARAM(wr.left + band.right - CAP_BTN_W * (CAP_BTN_N - idx) + CAP_BTN_W / 2,
                   wr.top + band.bottom + 6));
    SendMessageW(g_hwndCapTip, TTM_TRACKACTIVATE, TRUE, (LPARAM)&ti);
}

static void CapTipHide(void)
{
    TOOLINFOW ti;
    if (!g_hwndCapTip) return;
    ZeroMemory(&ti, sizeof(ti));
    ti.cbSize = sizeof(ti);
    ti.hwnd = g_hwnd;
    ti.uId = 1;
    SendMessageW(g_hwndCapTip, TTM_TRACKACTIVATE, FALSE, (LPARAM)&ti);
}

/* 只重画标题栏/边框，不碰客户区 */
static void RepaintCaption(HWND hwnd)
{
    RedrawWindow(hwnd, NULL, NULL, RDW_FRAME | RDW_INVALIDATE);
}

static void PaintCaption(HWND hwnd)
{
    HDC hdc;
    RECT band, wr, r;
    HBRUSH hb;
    int i, ww, wh;
    COLORREF cBar  = ThCapBar();
    COLORREF cLine = ThCapLine();
    COLORREF cTxt  = g_capActive ? ThText() : ThCapTextIdle();

    if (IsIconic(hwnd)) return;
    hdc = GetWindowDC(hwnd);
    if (!hdc) return;
    GetWindowRect(hwnd, &wr);
    ww = wr.right - wr.left;
    wh = wr.bottom - wr.top;
    CaptionMetrics(hwnd, &band);

    /* 标题栏带 + 三边窄边框；只涂非客户区，避免擦掉客户区内容 */
    hb = CreateSolidBrush(cBar);
    FillRect(hdc, &band, hb);
    SetRect(&r, 0, band.top, FRAME_W, wh);            FillRect(hdc, &r, hb);
    SetRect(&r, ww - FRAME_W, band.top, ww, wh);      FillRect(hdc, &r, hb);
    SetRect(&r, 0, wh - FRAME_W, ww, wh);             FillRect(hdc, &r, hb);
    DeleteObject(hb);

    /* 1px 外框，明确窗口边界 */
    {
        HPEN p = CreatePen(PS_SOLID, 1, cLine);
        HGDIOBJ op = SelectObject(hdc, p);
        HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Rectangle(hdc, 0, 0, ww, wh);
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(p);
    }

    /* 左侧程序图标（与 Windows 原生标题栏一致） */
    if (g_trayIco) {
        int iy = band.top + (band.bottom - band.top - 16) / 2;
        DrawIconEx(hdc, band.left + 8, iy, g_trayIco, 16, 16, 0, NULL, DI_NORMAL);
    }

    /* 标题文字（沿用 SetWindowText 的内容：播放剧集/关机倒计时） */
    {
        wchar_t t[200];
        RECT tr;
        HGDIOBJ oldF;
        GetWindowTextW(hwnd, t, 200);
        tr.left = band.left + 8 + 16 + 8;
        tr.right = band.right - CAP_BTN_W * CAP_BTN_N - 8;
        tr.top = band.top;
        tr.bottom = band.bottom;
        if (tr.right > tr.left) {
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, cTxt);
            oldF = SelectObject(hdc, g_font ? g_font : GetStockObject(DEFAULT_GUI_FONT));
            DrawTextW(hdc, t, -1, &tr,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            SelectObject(hdc, oldF);
        }
    }

    /* 四个按钮（DrawGlyph 自管理 GDI，这里只处理悬停填色） */
    {
        for (i = 0; i < CAP_BTN_N; i++) {
            RECT br;
            COLORREF curCol;
            br.left = band.right - CAP_BTN_W * (CAP_BTN_N - i);
            br.right = br.left + CAP_BTN_W;
            br.top = band.top;
            br.bottom = band.bottom;
            if (g_capHover == i) {
                COLORREF hl = (i == CAP_CLOSE) ? ThCapCloseHot() : ThCapBtnIdle();
                HBRUSH hh = CreateSolidBrush(hl);
                FillRect(hdc, &br, hh);
                DeleteObject(hh);
            }
            /* 关闭按钮悬停时只有它自己用白图标，其余按钮保持原色
             * （否则浅色模式下白图标落在浅色标题栏上会看不见） */
            curCol = (i == CAP_CLOSE && g_capHover == CAP_CLOSE)
                ? RGB(255,255,255) : cTxt;
            DrawGlyph(hdc, &br, CAP_MIN_IC + i, curCol, 0, IsZoomed(hwnd));
        }
    }
    ReleaseDC(hwnd, hdc);
}

/* ================= 拖放（OLE IDropTarget） ================= */
/* 旧的 DragAcceptFiles 只发一个 WM_DROPFILES：没有进入/移动/离开事件，
 * 做不出“拖到哪一集”的悬停反馈。这里实现 IDropTarget，拿真实的
 * DragEnter/DragOver/DragLeave；注册失败时回退 WM_DROPFILES。 */

/* 落点屏幕坐标 → 剧集行号；不在剧集列表内返回 -1 */
static int DragRowAt(POINTL ptl)
{
    POINT p;
    RECT lr;
    LVHITTESTINFO hit;
    p.x = ptl.x;
    p.y = ptl.y;
    GetWindowRect(g_listEp, &lr);
    if (!PtInRect(&lr, p)) return -1;
    ScreenToClient(g_listEp, &p);
    ZeroMemory(&hit, sizeof(hit));
    hit.pt = p;
    if (SendMessageW(g_listEp, LVM_HITTEST, 0, (LPARAM)&hit) < 0) return -1;
    if (hit.flags & LVHT_NOWHERE) return -1;
    return hit.iItem;
}

/* 处理一次拖放：opml/ini 导入；vtt/srt 绑到 row 对应剧集
 *（row<0 时按落点、再退到当前选中行）。不负责 DragFinish/ReleaseStgMedium */
static void HandleDroppedFiles(HDROP hd, int row, POINT ptScreen)
{
    UINT n = DragQueryFileW(hd, 0xFFFFFFFF, NULL, 0);
    UINT i;
    int podIdx = g_viewCached ? g_podCount : g_curPod;
    int epIdx = row >= 0 ? EpIdxOfRow(row) : -1;
    wchar_t path[MAX_PATH];

    if (epIdx < 0) {
        RECT lr;
        POINT cp = ptScreen;
        GetWindowRect(g_listEp, &lr);
        if (PtInRect(&lr, ptScreen)) {
            LVHITTESTINFO hit;
            ScreenToClient(g_listEp, &cp);
            ZeroMemory(&hit, sizeof(hit));
            hit.pt = cp;
            if (SendMessageW(g_listEp, LVM_HITTEST, 0, (LPARAM)&hit) >= 0 &&
                !(hit.flags & LVHT_NOWHERE))
                epIdx = EpIdxOfRow(hit.iItem);
        }
    }
    if (epIdx < 0)
        epIdx = EpIdxOfRow((int)SendMessageW(g_listEp, LVM_GETNEXTITEM,
                                            (WPARAM)-1, LVNI_SELECTED));

    for (i = 0; i < n; i++) {
        const wchar_t *ext;
        if (!DragQueryFileW(hd, i, path, MAX_PATH)) continue;
        ext = wcsrchr(path, L'.');
        if (ext && (_wcsicmp(ext, L".opml") == 0 || _wcsicmp(ext, L".ini") == 0 ||
                    _wcsicmp(ext, L".m3u") == 0 || _wcsicmp(ext, L".m3u8") == 0)) {
            ImportFileAt(path);
            if (!IsWindow(g_hwnd)) return;   /* 导入配置会重启退出 */
        } else if (ext && (_wcsicmp(ext, L".vtt") == 0 ||
                           _wcsicmp(ext, L".srt") == 0)) {
            if (epIdx >= 0) BindLocalSub(podIdx, epIdx, path);
            else SetStatusTemp(tr(TR_DROP_NO_EP));
        }
    }
}

/* 悬停状态：0=空闲 1=悬停在剧集行 2=在列表外 3=导入配置/OPML */
static int g_dragMode;
static int g_dragSub;    /* 1=拖的是字幕（vtt/srt），0=配置 */

/* 悬停更新：只在状态变化时动，避免每次 DragOver 都重排/重绘 */
static void DropHoverUpdate(POINTL ptl)
{
    int row;
    int ep;
    Podcast *p;

    if (!g_dragSub) {
        if (g_dragMode == 3) return;
        g_dragMode = 3;
        g_dragRow = -1;
        SetStatusSticky(tr(TR_DROP_HINT_IMPORT));
        return;
    }
    row = DragRowAt(ptl);
    if (row >= 0) {
        if (g_dragMode == 1 && row == g_dragRow) return;
        g_dragMode = 1;
        g_dragRow = row;
        ep = EpIdxOfRow(row);
        p = ActivePodcast();
        HighlightEpisodeRow(ep);   /* 真·选中：蓝底 + 右侧简介跟随 */
        if (p && ep >= 0 && ep < p->epCount) {
            wchar_t hint[512];
            swprintf(hint, 512, tr(TR_DROP_HINT_FMT),
                     p->eps[ep].title ? p->eps[ep].title : L"");
            SetStatusSticky(hint);
        }
    } else {
        if (g_dragMode == 2) return;
        g_dragMode = 2;
        g_dragRow = -1;
        SetStatusSticky(tr(TR_DROP_HINT_SEL));
    }
}

/* 清除悬停态并恢复状态栏（不清 g_dragSub：DragLeave/DragEnter 的先后
 * 顺序由 OLE 决定，若在 DragLeave 里清掉类型，紧随其后的 DragOver 会误判） */
static void DropHoverClear(void)
{
    g_dragRow = -1;
    g_dragMode = 0;
    if (g_statusTempOn) RestoreBaseStatus();
}

/* ---- IDropTarget 实现 ---- */
typedef struct { IDropTargetVtbl *lpVtbl; LONG ref; } LtDrop;

static HRESULT STDMETHODCALLTYPE LtDrop_QueryInterface(IDropTarget *self,
                                                       REFIID riid, void **ppv)
{
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDropTarget)) {
        *ppv = self;
        self->lpVtbl->AddRef(self);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE LtDrop_AddRef(IDropTarget *self)
{
    return (ULONG)InterlockedIncrement(&((LtDrop*)self)->ref);
}

static ULONG STDMETHODCALLTYPE LtDrop_Release(IDropTarget *self)
{
    LONG r = InterlockedDecrement(&((LtDrop*)self)->ref);
    if (r == 0) {
        if (g_pDrop == self) g_pDrop = NULL;
        free(self);
    }
    return (ULONG)r;
}

/* 拖入的数据里有没有我们认识的扩展名：0=无 1=字幕 2=配置 */
static int DropKindOf(IDataObject *obj)
{
    FORMATETC fe;
    STGMEDIUM stm;
    HDROP hd;
    UINT n, i;
    int kind = 0;
    wchar_t path[MAX_PATH];

    fe.cfFormat = CF_HDROP;
    fe.ptd = NULL;
    fe.dwAspect = DVASPECT_CONTENT;
    fe.lindex = -1;
    fe.tymed = TYMED_HGLOBAL;
    if (obj->lpVtbl->GetData(obj, &fe, &stm) != S_OK) return 0;
    hd = (HDROP)GlobalLock(stm.hGlobal);
    if (hd) {
        n = DragQueryFileW(hd, 0xFFFFFFFF, NULL, 0);
        for (i = 0; i < n && !kind; i++) {
            const wchar_t *ext;
            if (!DragQueryFileW(hd, i, path, MAX_PATH)) continue;
            ext = wcsrchr(path, L'.');
            if (!ext) continue;
            if (_wcsicmp(ext, L".vtt") == 0 || _wcsicmp(ext, L".srt") == 0)
                kind = 1;
            else if (_wcsicmp(ext, L".opml") == 0 || _wcsicmp(ext, L".ini") == 0 ||
                     _wcsicmp(ext, L".m3u") == 0 || _wcsicmp(ext, L".m3u8") == 0)
                kind = 2;
        }
        GlobalUnlock(stm.hGlobal);
    }
    ReleaseStgMedium(&stm);
    return kind;
}

static HRESULT STDMETHODCALLTYPE LtDrop_DragEnter(IDropTarget *self,
        IDataObject *obj, DWORD keys, POINTL pt, DWORD *effect)
{
    int kind = DropKindOf(obj);
    (void)self; (void)keys;
    if (!kind) {
        if (effect) *effect = DROPEFFECT_NONE;
        return S_OK;
    }
    if (effect) *effect = DROPEFFECT_COPY;
    g_dragSub = (kind == 1);
    g_dragMode = 0;
    g_dragRow = -1;
    DropHoverUpdate(pt);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE LtDrop_DragOver(IDropTarget *self,
        DWORD keys, POINTL pt, DWORD *effect)
{
    (void)self; (void)keys;
    if (effect) *effect = DROPEFFECT_COPY;
    DropHoverUpdate(pt);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE LtDrop_DragLeave(IDropTarget *self)
{
    (void)self;
    DropHoverClear();
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE LtDrop_Drop(IDropTarget *self, IDataObject *obj,
        DWORD keys, POINTL pt, DWORD *effect)
{
    FORMATETC fe;
    STGMEDIUM stm;
    int row = g_dragRow;
    POINT scr;
    (void)self; (void)keys;

    scr.x = pt.x;
    scr.y = pt.y;
    if (effect) *effect = DROPEFFECT_COPY;
    /* 先复位悬停态（会恢复状态栏），再真正落盘：
     * 否则会把 BindLocalSub 刚设的“字幕已保存”立刻清掉 */
    DropHoverClear();

    fe.cfFormat = CF_HDROP;
    fe.ptd = NULL;
    fe.dwAspect = DVASPECT_CONTENT;
    fe.lindex = -1;
    fe.tymed = TYMED_HGLOBAL;
    if (obj->lpVtbl->GetData(obj, &fe, &stm) == S_OK) {
        HDROP hd = (HDROP)GlobalLock(stm.hGlobal);
        if (hd) {
            HandleDroppedFiles(hd, row, scr);
            GlobalUnlock(stm.hGlobal);
        }
        ReleaseStgMedium(&stm);
    }
    g_dragSub = 0;
    return S_OK;
}

static IDropTargetVtbl g_dropVtbl = {
    LtDrop_QueryInterface,
    LtDrop_AddRef,
    LtDrop_Release,
    LtDrop_DragEnter,
    LtDrop_DragOver,
    LtDrop_DragLeave,
    LtDrop_Drop
};

/* 把主窗口和几个子控件都注册成拖放目标：拖到列表/简介上才收得到事件。
 * 返回 1 表示主窗口注册成功（此时不再需要 DragAcceptFiles） */
static HWND g_dropWnds[4];
static int g_dropWndCount;

static void DropTargetUninstall(void);

static int DropTargetInstall(HWND hwnd)
{
    LtDrop *dt = (LtDrop*)calloc(1, sizeof(LtDrop));
    HWND wnds[4];
    int i;
    if (!dt) return 0;
    dt->lpVtbl = &g_dropVtbl;
    dt->ref = 1;
    g_pDrop = (IDropTarget*)dt;

    wnds[0] = hwnd;
    wnds[1] = g_listEp;
    wnds[2] = g_listPod;
    wnds[3] = g_editDesc;
    g_dropWndCount = 0;
    for (i = 0; i < 4; i++) {
        if (!wnds[i] || !IsWindow(wnds[i])) continue;
        if (FAILED(RegisterDragDrop(wnds[i], (IDropTarget*)dt))) continue;
        g_dropWnds[g_dropWndCount++] = wnds[i];
    }
    if (g_dropWndCount == 0 || g_dropWnds[0] != hwnd) {
        DropTargetUninstall();
        return 0;
    }
    return 1;
}

static void DropTargetUninstall(void)
{
    int i;
    for (i = 0; i < g_dropWndCount; i++)
        RevokeDragDrop(g_dropWnds[i]);
    g_dropWndCount = 0;
    if (g_pDrop) {
        IDropTarget *p = g_pDrop;
        g_pDrop = NULL;
        p->lpVtbl->Release(p);
    }
}

/* 面板类控件（列表/只读简介/过滤框）统一底色与文字色，返回背景刷 */
static LRESULT PanelTextColors(HDC hdc)
{
    SetBkColor(hdc, ThPanel());
    SetTextColor(hdc, ThText());
    return (LRESULT)g_whiteBrush;
}

/* ================= 自建引擎事件分发（UI 线程） ================= */
static void PbHandleEvent(PbPlayer *p, int ev, long long a, long long b)
{
    (void)b;
    switch (ev) {
    case PB_EV_OPENED: {
        long long d = PbGetDurMs(p);
        /* 重连会再次发 OPENED：别把用户按下的暂停翻回“播放中” */
        g_playState = PbIsPaused(p) ? 2 : 1;
        InvalidateRect(g_btnPlay, NULL, TRUE);
        UpdateThumbbarPlayPause();
        if (d > 0) {
            g_dur100ns = d * 10000LL;
            g_durSec = (int)(g_dur100ns / 10000000);
        }
        /* 本地文件：一开播就把“当前位置 / 总长”摆出来，别等引擎出第一帧
         * （边下边播的总长来自 Xing/码率估算，OPENED 里 d=0） */
        if (g_radioPlayIdx < 0 && g_durSec > 0)
            ShowTimeLabel(g_posSec, g_durSec);
        /* 续播记忆：开播后跳到上次退出的位置（一次性）；电台直播不 seek。
         * 边下边播也一样：目标位没缓冲时引擎会用 Range 从该处继续拉流 */
        if (g_radioPlayIdx < 0 && g_resumeSeek100ns > 0) {
            long long t = g_resumeSeek100ns;
            g_resumeSeek100ns = 0;
            if (g_dur100ns > 0 && t >= g_dur100ns) t = 0;   /* 已到片尾就从头 */
            if (t > 0) {
                PbSeekMs(p, t / 10000);
                g_posSec = (int)(t / 10000000);
                g_durSec = g_dur100ns > 0 ? (int)(g_dur100ns / 10000000) : 0;
                ShowTimeLabel(g_posSec, g_durSec);
                if (g_dur100ns > 0)
                    SendMessageW(g_sldSeek, TBM_SETPOS, TRUE,
                                 (LPARAM)(t * 1000 / g_dur100ns));
            }
        }
        /* 退出时是暂停：定位完成即暂停，恢复到暂停状态（不自动出声） */
        if (g_resumePaused) {
            g_resumePaused = 0;
            PauseResume();
        }
        /* 字幕/章节跟随正在播放的这一集（自动连播换集时也重新加载；
         * 已缓存视图的条目同样会按哈希找回原剧集） */
        if (g_radioPlayIdx < 0 && g_playPod >= 0 && g_playPod <= g_podCount) {
            LoadSubForCurTab();
            SubRefreshUI();
        }
        if (g_listPod) InvalidateRect(g_listPod, NULL, TRUE);
        if (g_listEp) InvalidateRect(g_listEp, NULL, TRUE);
        UpdateWindowTitle();
        break;
    }
    case PB_EV_FORMAT:
        if (g_radioPlayIdx >= 0) {
            struct IcyHeaders hd;
            PbIcyInfo ii;
            int rate = 0, ch = 0, kbps = 0;
            wchar_t codec[16] = L"";
            ZeroMemory(&hd, sizeof(hd));
            ZeroMemory(&ii, sizeof(ii));
            PbGetIcyInfo(p, &ii);
            PbGetFormat(p, &rate, &ch, &kbps, codec, 16);
            /* 播放条/简介优先用实测值 */
            ZeroMemory(&g_radioAf, sizeof(g_radioAf));
            g_radioAf.sr = rate;
            g_radioAf.ch = ch;
            g_radioAf.br = kbps;
            wcsncpy_s(g_radioAf.codec, 16, codec, _TRUNCATE);
            g_radioAfValid = (rate || ch || kbps || codec[0]) ? 1 : 0;

            wcsncpy_s(hd.name, 128, ii.name, _TRUNCATE);
            wcsncpy_s(hd.desc, 256, ii.desc, _TRUNCATE);
            wcsncpy_s(hd.genre, 64, ii.genre, _TRUNCATE);
            wcsncpy_s(hd.home, 256, ii.home, _TRUNCATE);
            wcsncpy_s(hd.ctype, 64, codec, _TRUNCATE);
            if (kbps > 0) swprintf(hd.br, 16, L"%d", kbps);
            if (rate > 0) swprintf(hd.sr, 16, L"%d", rate);
            if (ch > 0) swprintf(hd.ch, 16, L"%d", ch);
            ShowRadioDetailHeaders(&hd);
        }
        break;
    case PB_EV_PLAYING:
        g_playState = 1;
        InvalidateRect(g_btnPlay, NULL, TRUE);
        UpdateThumbbarPlayPause();
        UpdateWindowTitle();
        break;
    case PB_EV_PAUSED:
        g_playState = 2;
        InvalidateRect(g_btnPlay, NULL, TRUE);
        UpdateThumbbarPlayPause();
        InvalidateRect(g_listPod, NULL, TRUE);
        InvalidateRect(g_listEp, NULL, TRUE);
        break;
    case PB_EV_ENDED: {
        PbPlayer *old = (PbPlayer*)g_pbPlayer;
        g_pbPlayer = NULL;
        g_pbHasPlayer = 0;
        g_playState = 0;
        if (old) PbDestroy(old);
        if (g_sc) { ScAbort(g_sc); ScFreeLater(g_sc); g_sc = NULL; }   /* 播完释放缓冲 */
        if (g_radioPlayIdx >= 0) {
            /* 电台直播流断开：只复位 UI */
            wchar_t rmsg[320];
            int wasRec = RadioRecStop();
            g_radioPlayIdx = -1;
            g_bufMs = 0;
            g_radioHdrValid = 0;
            g_radioActiveCfg = 0;
            if (g_sldSeek) InvalidateRect(g_sldSeek, NULL, FALSE);
            if (g_listPod) InvalidateRect(g_listPod, NULL, TRUE);
            if (g_btnPlay) InvalidateRect(g_btnPlay, NULL, TRUE);
            SetStatus(tr(TR_STOPPED));
            if (g_subInDesc == 2) SubRefreshUI();   /* 章节 tab 退出实时曲目显示 */
            if (wasRec) {
                swprintf(rmsg, 320, tr(TR_RADIO_REC_SAVED_FMT), g_recPath);
                SetStatusTemp(rmsg);
            }
            break;
        }
        if (g_playMode == 2) {
            /* 单曲循环：重新播放当前集 */
            if (g_playPod >= 0 && g_playEp >= 0)
                RequestPlayEpisode(g_playPod, g_playEp);
        } else if (g_playMode == 3) {
            PlayerStop();
            SetStatus(tr(TR_FINISHED));
        } else if (g_playPod >= 0 && g_playEp >= 0) {
            int epN = (g_playPod == g_podCount)
                ? g_cachePod.epCount : g_pods[g_playPod].epCount;
            if (epN > 1) PlayAdjacent(+1);   /* 顺序/随机：自动下一曲 */
            else { PlayerStop(); SetStatus(tr(TR_FINISHED)); }
        } else {
            PlayerStop();
            SetStatus(tr(TR_FINISHED));
        }
        InvalidateRect(g_listPod, NULL, TRUE);
        InvalidateRect(g_listEp, NULL, TRUE);
        break;
    }
    case PB_EV_ERROR: {
        PbPlayer *old = (PbPlayer*)g_pbPlayer;
        const wchar_t *msg = tr(TR_PLAY_ERROR);
        int pod = g_playPod, ep = g_playEp;
        int retry = 0;
        g_pbPlayer = NULL;
        g_pbHasPlayer = 0;
        if (old) PbDestroy(old);
        /* 边下边播半路解码失败：同一集回退整段下载再播一次（旧版行为）。
         * 同一地址只自动试一次，坏文件不会反复循环。 */
        if (a != PB_ERR_DEVICE && g_radioPlayIdx < 0 && g_sc && pod >= 0 && pod < g_podCount &&
            ep >= 0 && ep < g_pods[pod].epCount && g_playUrl) {
            if (wcscmp(g_progFailUrl, g_playUrl) != 0) retry = 1;
            wcsncpy(g_progFailUrl, g_playUrl, 2047);
            g_progFailUrl[2047] = 0;
        }
        if (retry) {
            if (g_sc) { ScAbort(g_sc); ScFreeLater(g_sc); g_sc = NULL; }
            free(g_playUrl);
            g_playUrl = _wcsdup(g_pods[pod].eps[ep].url);
            g_playPod = pod;
            g_playEp = ep;
            SetStatus(tr(TR_PREPARING));
            StartEpisodeDownload(pod, ep);
            break;
        }
        if (a == PB_ERR_DEVICE) msg = tr(TR_NO_AUDIO_DEV);
        else if (a == PB_ERR_OPEN) msg = tr(TR_CANT_OPEN);
        else if (a == PB_ERR_FORMAT) msg = tr(TR_FMT_UNSUPPORTED);
        SetStatus(msg);
        if (g_sc) { ScAbort(g_sc); ScFreeLater(g_sc); g_sc = NULL; }   /* 失败释放缓冲 */
        /* 播/停状态一律复位：否则失败后按钮还停在“暂停”，像在播却无声 */
        g_playState = 0;
        InvalidateRect(g_btnPlay, NULL, TRUE);
        UpdateThumbbarPlayPause();
        if (g_radioPlayIdx >= 0) {
            wchar_t rmsg[320];
            int wasRec = RadioRecStop();
            g_radioPlayIdx = -1;
            g_bufMs = 0;
            g_radioHdrValid = 0;
            if (g_sldSeek) InvalidateRect(g_sldSeek, NULL, FALSE);
            if (g_listPod) InvalidateRect(g_listPod, NULL, TRUE);
            if (wasRec) {
                swprintf(rmsg, 320, tr(TR_RADIO_REC_SAVED_FMT), g_recPath);
                SetStatusTemp(rmsg);
            }
        }
        break;
    }
    case PB_EV_META: {
        wchar_t raw[256];
        if (g_radioPlayIdx < 0) break;
        if (!PbGetIcyTitle(p, raw, 256) || !raw[0]) break;
        if (wcscmp(g_icyCurTitle, raw) != 0) {
            wcsncpy(g_icyCurTitle, raw, 511);
            g_icyCurTitle[511] = 0;
            SetStatus(raw);
            RadioAppendCurrentTrack(NULL, raw);
            if (g_activeTab == 1) ShowRadioDetail(g_radioPlayIdx);
            /* 章节 tab / 桌面字幕窗跟着换曲刷新（内容就是新的艺术家与曲目） */
            if (g_subInDesc == 2 || (g_subBarKind == 2 && g_subEnabled)) SubRefreshUI();
        }
        break;
    }
    default:   /* BUFFERING / RECONNECT：引擎内部消化，不打扰状态栏 */
        break;
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    /* 任务栏缩略图工具栏：Explorer 广播此消息后初始化 */
    if (msg == g_wmTaskbarBtnCreated) {
        InitThumbbar();
        return 0;
    }
    switch (msg) {
    /* --- 自绘标题栏 --- */
    case WM_NCHITTEST: {
        RECT wr, band;
        int x, y, ww, wh;
        POINT sp = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        GetWindowRect(hwnd, &wr);
        ww = wr.right - wr.left;
        wh = wr.bottom - wr.top;
        x = sp.x - wr.left;
        y = sp.y - wr.top;
        if (!IsZoomed(hwnd) &&
            (x < FRAME_W || y < FRAME_W || x >= ww - FRAME_W || y >= wh - FRAME_W)) {
            /* 四角/四边缩放 */
            if (y < FRAME_W)
                return (x < FRAME_W) ? HTTOPLEFT
                     : (x >= ww - FRAME_W) ? HTTOPRIGHT : HTTOP;
            if (y >= wh - FRAME_W)
                return (x < FRAME_W) ? HTBOTTOMLEFT
                     : (x >= ww - FRAME_W) ? HTBOTTOMRIGHT : HTBOTTOM;
            return (x < FRAME_W) ? HTLEFT : HTRIGHT;
        }
        CaptionMetrics(hwnd, &band);
        if (y >= band.top && y < band.bottom) {
            /* 按钮区域交回客户区点击逻辑，空白处交给系统拖动 */
            return CaptionButtonAt(hwnd, sp) >= 0 ? HTCLIENT : HTCAPTION;
        }
        return HTCLIENT;
    }
    case WM_NCPAINT:
        PaintCaption(hwnd);
        return 0;
    case WM_NCACTIVATE:
        g_capActive = (wParam != FALSE);
        PaintCaption(hwnd);
        return TRUE;
    case WM_NCMOUSEMOVE:
        if (g_capHover >= 0) { g_capHover = -1; RepaintCaption(hwnd); }
        CapTipHide();
        break;
    case WM_MOUSELEAVE:
        if (g_capHover >= 0) { g_capHover = -1; RepaintCaption(hwnd); }
        CapTipHide();
        /* 鼠标离开主窗口：只清悬停；滚动偏移对齐到 chip 边界，避免留下半个字 */
        if (g_chipHover >= 0) {
            g_chipHover = -1;
            ChipBandUpdate();
        }
        ChipTipHide();
        if (g_chipDownIdx < 0 && !g_chipMenuOpen) ChipSnapScroll();
        break;
    case WM_SETTEXT: {
        LRESULT lr = DefWindowProcW(hwnd, msg, wParam, lParam);
        PaintCaption(hwnd);   /* 标题内容变了（播放剧集/关机倒计时） */
        return lr;
    }

    case WM_SETTINGCHANGE:
        /* 系统在浅色/深色之间切换后重画缩略图工具栏图标，避免颜色对不上 */
        if (lParam && !wcscmp((const wchar_t *)lParam, L"ImmersiveColorSet"))
            InitThumbbar();
        break;
    case WM_THEMECHANGED:
        InitThumbbar();
        break;
    case WM_CREATE: {
        HINSTANCE hInst = ((LPCREATESTRUCTW)lParam)->hInstance;
        /* 不带 WS_VSCROLL：系统滚动条彻底不用，滚动条全部自绘 */
        DWORD lbStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP
                      | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_HASSTRINGS;

        g_font = CreateUiFont(8 + g_fontLevel, FW_NORMAL);
        g_fontBold = CreateUiFont(8 + g_fontLevel, FW_BOLD);
        g_fontSmall = CreateUiFont(7 + g_fontLevel, FW_NORMAL);
        g_whiteBrush = CreateSolidBrush(ThPanel());

        /* 第一行状态文本由 WM_PAINT 自绘跑马灯，这里不建 STATIC */
        g_sldSeek = CreateWindowExW(0, TRACKBAR_CLASSW, NULL,
            WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_NOTICKS,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_SLD_SEEK, NULL, NULL);
        SendMessageW(g_sldSeek, TBM_SETRANGE, TRUE, MAKELONG(0, 1000));
        g_stTime = CreateWindowExW(0, L"STATIC", L"00:00 / 00:00",
            WS_CHILD | WS_VISIBLE | SS_RIGHT,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_ST_TIME, NULL, NULL);

        /* 全部方形图标按钮 */
        {
            const int ids[11] = {
                IDC_BTN_PREV, IDC_BTN_PLAY, IDC_BTN_NEXT, IDC_BTN_STOP, IDC_BTN_MUTE,
                IDC_BTN_ADD, IDC_BTN_PLAYMODE,
                IDC_BTN_DIR, IDC_BTN_SPEED, IDC_BTN_CACHE, IDC_BTN_PHONE };
            HWND *p[11] = {
                &g_btnPrev, &g_btnPlay, &g_btnNext, &g_btnStop, &g_btnMute,
                &g_btnAdd, &g_btnPlayMode,
                &g_btnDir, &g_btnSpeed, &g_btnCache, &g_btnPhone };
            int bi;
            for (bi = 0; bi < 11; bi++)
                *p[bi] = CreateWindowExW(0, L"BUTTON", NULL,
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                    0,0,0,0, hwnd, (HMENU)(INT_PTR)ids[bi], NULL, NULL);
        }

        /* “只显示已收藏”星形开关（自绘） */
        g_btnFavOnly = CreateWindowExW(0, L"BUTTON", NULL,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_BTN_FAVONLY, NULL, NULL);

        g_sldVol = CreateWindowExW(0, TRACKBAR_CLASSW, NULL,
            WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_NOTICKS,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_SLD_VOL, NULL, NULL);
        SendMessageW(g_sldVol, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
        SendMessageW(g_sldVol, TBM_SETPOS, TRUE, g_volume);
        {
            wchar_t vt[8];
            swprintf(vt, 8, L"%d", g_volume);
            g_stVol = CreateWindowExW(0, L"STATIC", vt,
                WS_CHILD | WS_VISIBLE | SS_LEFT,
                0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_ST_VOL, NULL, NULL);
        }
        g_stFormat = CreateWindowExW(0, L"STATIC", L"",
            WS_CHILD | WS_VISIBLE | SS_RIGHT,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_ST_FORMAT, NULL, NULL);

        g_listPod = CreateWindowExW(0, L"LISTBOX", NULL,
            lbStyle | LBS_OWNERDRAWFIXED | LBS_EXTENDEDSEL,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_LIST_POD, NULL, NULL);
        /* Tab 按钮：播客 / 电台（与工具栏同一行，自绘同右侧简介/章节 tab） */
        g_btnTabPod = CreateWindowExW(0, L"BUTTON", tr(TR_PODCAST_TAB),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_BTN_TABPOD, NULL, NULL);
        g_btnTabRadio = CreateWindowExW(0, L"BUTTON", tr(TR_RADIO_TAB),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_BTN_TABRADIO, NULL, NULL);
        SubclassForFontWheel(g_btnTabPod);
        SubclassForFontWheel(g_btnTabRadio);
        /* 行高 54px 由 WM_MEASUREITEM 统一设置 */

        /* 剧集：ListView 报表视图（标题/日期/时长，横向可滚动，列头可排序） */
        g_listEp = CreateWindowExW(0, WC_LISTVIEWW, NULL,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPCHILDREN |
            LVS_REPORT | LVS_SHOWSELALWAYS,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_LIST_EP, NULL, NULL);
        {
            const wchar_t *colTitles[3] = { tr(TR_COL_TITLE), tr(TR_COL_DATE), tr(TR_COL_DUR) };
            int i;
            for (i = 0; i < 3; i++) {
                LVCOLUMNW col;
                ZeroMemory(&col, sizeof(col));
                col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
                col.cx = g_colW[i];
                col.iSubItem = i;
                col.pszText = (wchar_t*)colTitles[i];
                SendMessageW(g_listEp, LVM_INSERTCOLUMNW, i, (LPARAM)&col);
            }
            ListView_SetExtendedListViewStyle(g_listEp,
                LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            SendMessageW(g_listEp, LVM_SETBKCOLOR, 0, (LPARAM)ThPanel());
            SendMessageW(g_listEp, LVM_SETTEXTBKCOLOR, 0, (LPARAM)ThPanel());
        }

        g_editDesc = CreateWindowExW(0, L"EDIT", NULL,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | WS_VSCROLL |
            ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_EDIT_DESC, NULL, NULL);

        /* 简介区顶部按钮：简介/章节/字幕 三个切换 tab + 方形字幕开关 + 共用列表 */
        g_btnSubView = CreateWindowExW(0, L"BUTTON", tr(TR_SUB_VIEW_DESC),
            WS_CHILD | WS_CLIPSIBLINGS | BS_OWNERDRAW,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_BTN_SUBVIEW, NULL, NULL);
        g_btnSubChap = CreateWindowExW(0, L"BUTTON", tr(TR_SUB_VIEW_CHAPTERS),
            WS_CHILD | WS_CLIPSIBLINGS | BS_OWNERDRAW,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_BTN_CHAPTERS, NULL, NULL);
        g_btnSubTab = CreateWindowExW(0, L"BUTTON", tr(TR_SUB_VIEW_LIST),
            WS_CHILD | WS_CLIPSIBLINGS | BS_OWNERDRAW,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_BTN_SUBTAB, NULL, NULL);
        g_btnSubOn = CreateWindowExW(0, L"BUTTON", tr(TR_SUB_ON),
            WS_CHILD | WS_CLIPSIBLINGS | BS_OWNERDRAW,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_BTN_SUBON, NULL, NULL);
        g_listSub = CreateWindowExW(0, L"LISTBOX", NULL,
            WS_CHILD | WS_CLIPSIBLINGS | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT |
            LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_SHOWSELALWAYS,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_LIST_SUB, NULL, NULL);
        SendMessageW(g_listSub, WM_SETFONT, (WPARAM)g_font, TRUE);

        /* 剧集标题过滤框：即时过滤，空串=不过滤 */
        g_editFilter = CreateWindowExW(0, L"EDIT", NULL,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS | ES_AUTOHSCROLL,
            0,0,0,0, hwnd, (HMENU)(INT_PTR)IDC_EDIT_FILTER, NULL, NULL);

        /* 自绘滚动条（唯一滚动条；剧集列表另有水平条） */
        g_vsPod  = CreateDarkScrollBar(hwnd, g_listPod,  0, 0, IDC_SB_POD);
        g_vsEp   = CreateDarkScrollBar(hwnd, g_listEp,   1, 0, IDC_SB_EP);
        g_hsEp   = CreateDarkScrollBar(hwnd, g_listEp,   1, 1, IDC_SB_EP_H);
        g_vsDesc = CreateDarkScrollBar(hwnd, g_editDesc, 2, 0, IDC_SB_DESC);
        g_vsSub  = CreateDarkScrollBar(hwnd, g_listSub,  0, 0, IDC_SB_SUB);
        g_hsSub  = CreateDarkScrollBar(hwnd, g_listSub,  0, 1, IDC_SB_SUB_H);

        /* 简介折叠按钮：悬停才显示，位置由 LayoutControls 每次布局写入 */
        g_btnDescTab = CreateWindowExW(0, DESC_TAB_CLASS, L"",
            WS_CHILD | WS_CLIPSIBLINGS,
            0, 0, 0, 0, hwnd, (HMENU)(INT_PTR)IDC_TAB_DESC, NULL, NULL);

        /* “定位正在播放”按钮：g_listEp 的子窗口（配合 WS_CLIPCHILDREN，
         * 滚动 blit 时不会被印到列表上），初始隐藏，显隐由 150ms 定时器轮询 */
        g_btnLocate = CreateWindowExW(0, LOC_BTN_CLASS, L"",
            WS_CHILD | WS_CLIPSIBLINGS,
            0, 0, 28, 28, g_listEp, NULL, NULL, NULL);

        ApplyFontsToControls();

        /* 滑块子类化：修复滚轮方向 */
        g_oldSeekProc = (WNDPROC)SetWindowLongPtrW(g_sldSeek, GWLP_WNDPROC, (LONG_PTR)SliderProc);
        g_oldVolProc  = (WNDPROC)SetWindowLongPtrW(g_sldVol,  GWLP_WNDPROC, (LONG_PTR)SliderProc);
        /* 内容面板与按钮子类化：Ctrl+滚轮调字号 */
        SubclassForFontWheel(g_listPod);
        SubclassForFontWheel(g_listEp);
        /* 在 PanelProc 之上再叠一层拖拽多选（USERDATA 已被 PanelProc 占用，
         * 所以用独立的 g_oldListEpProc 变量保存） */
        g_oldListEpProc = (WNDPROC)SetWindowLongPtrW(g_listEp, GWLP_WNDPROC,
            (LONG_PTR)ListEpDragProc);
        SubclassForFontWheel(g_editDesc);
        SubclassForFontWheel(g_btnPrev);
        SubclassForFontWheel(g_btnPlay);
        SubclassForFontWheel(g_btnNext);
        SubclassForFontWheel(g_btnStop);
        SubclassForFontWheel(g_btnMute);
        SubclassForFontWheel(g_btnAdd);
        SubclassForFontWheel(g_btnPlayMode);
        SubclassForFontWheel(g_btnDir);
        SubclassForFontWheel(g_btnCache);
        SubclassForFontWheel(g_btnPhone);
        SubclassForFontWheel(g_btnSpeed);
        SubclassForFontWheel(g_editFilter);
        SubclassForFontWheel(g_btnFavOnly);
        SubclassForFontWheel(g_btnSubView);
        SubclassForFontWheel(g_btnSubChap);
        SubclassForFontWheel(g_btnSubTab);
        SubclassForFontWheel(g_btnSubOn);
        SubclassForFontWheel(g_listSub);

        SetTimer(hwnd, 1, 100, NULL);   /* 进度与字幕跟随：避免 500ms 的可见滞后 */
        SetTimer(hwnd, 5, 150, NULL);   /* 简介折叠按钮的悬停探测 */

        /* 媒体键（全局热键）：播放/暂停、停止、上一曲、下一曲。
         * 失败不影响主功能（可能被其他程序占用） */
        RegisterHotKey(hwnd, 1, 0, VK_MEDIA_PLAY_PAUSE);
        RegisterHotKey(hwnd, 2, 0, VK_MEDIA_STOP);
        RegisterHotKey(hwnd, 3, 0, VK_MEDIA_NEXT_TRACK);
        RegisterHotKey(hwnd, 4, 0, VK_MEDIA_PREV_TRACK);

        /* 托盘图标：点最小化时收进来，左键弹控制浮窗，右键弹菜单 */
        {
            NOTIFYICONDATAW nid;
            ZeroMemory(&nid, sizeof(nid));
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd;
            nid.uID = 1;
            nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
            nid.uCallbackMessage = WM_TRAYICON;
            nid.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                LR_DEFAULTCOLOR);
            g_trayIco = nid.hIcon;
            wcscpy_s(nid.szTip, 128, L"LiteTune");
            g_trayAdded = Shell_NotifyIconW(NIM_ADD, &nid);
        }

        /* 托盘迷你控制浮窗（左键单击托盘图标弹出） */
        CreateFlyout(hInst);

        /* 系统工具提示：按钮 */
        g_hwndTip = CreateWindowExW(0, TOOLTIPS_CLASSW, NULL,
            WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
            CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
            hwnd, NULL, GetModuleHandleW(NULL), NULL);
        if (g_hwndTip) {
            SetWindowPos(g_hwndTip, HWND_TOPMOST, 0,0,0,0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            ThemeTipSubclass(g_hwndTip);
            if (g_font) SendMessageW(g_hwndTip, WM_SETFONT, (WPARAM)g_font, TRUE);
            SendMessageW(g_hwndTip, TTM_SETMAXTIPWIDTH, 0, -1);   /* 按界面字体算宽、不折行，避免裁字 */
            AddButtonTip(g_btnPrev,   tr(TR_TIP_PREV));
            AddButtonTip(g_btnPlay,   tr(TR_TIP_PLAYPAUSE));
            AddButtonTip(g_btnNext,   tr(TR_TIP_NEXT));
            AddButtonTip(g_btnStop,   tr(TR_TIP_STOP));
            AddButtonTip(g_btnMute,   tr(TR_TIP_MUTE));
            AddButtonTip(g_btnAdd,    tr(TR_TIP_ADD));
            AddButtonTip(g_btnPlayMode, PlayModeTipText());
            AddButtonTip(g_btnDir,    tr(TR_TIP_SETTINGS));
            AddButtonTip(g_btnSpeed,  SpeedTipText());
            AddButtonTip(g_btnCache,   tr(TR_TIP_CACHE));
            AddButtonTip(g_editFilter, tr(TR_TIP_FILTER));
            AddButtonTip(g_btnFavOnly, tr(TR_FAV_ONLY_TIP));
            AddButtonTip(g_btnPhone,  tr(TR_TIP_PHONE));
            AddButtonTip(g_btnSubOn,  tr(TR_TIP_SUBON));
        }
        /* 标题栏按钮 tooltip：追踪式，内容随悬停按钮变化 */
        {
            TOOLINFOW ti;
            g_hwndCapTip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
                WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                0, 0, 0, 0, hwnd, NULL, GetModuleHandleW(NULL), NULL);
            if (g_hwndCapTip) {
                ThemeTipSubclass(g_hwndCapTip);
                if (g_font) SendMessageW(g_hwndCapTip, WM_SETFONT, (WPARAM)g_font, TRUE);
                SendMessageW(g_hwndCapTip, TTM_SETMAXTIPWIDTH, 0, -1);
                ZeroMemory(&ti, sizeof(ti));
                ti.cbSize = sizeof(ti);
                ti.uFlags = TTF_TRACK | TTF_ABSOLUTE;
                ti.hwnd = hwnd;
                ti.uId = 1;
                ti.lpszText = L"";
                SendMessageW(g_hwndCapTip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
            }
        }
        /* 分类 chip tooltip：追踪式，内容随悬停 chip 变化（名称 + 播客数） */
        {
            TOOLINFOW ti;
            g_hwndChipTip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
                WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                0, 0, 0, 0, hwnd, NULL, GetModuleHandleW(NULL), NULL);
            if (g_hwndChipTip) {
                ThemeTipSubclass(g_hwndChipTip);
                if (g_font) SendMessageW(g_hwndChipTip, WM_SETFONT, (WPARAM)g_font, TRUE);
                SendMessageW(g_hwndChipTip, TTM_SETMAXTIPWIDTH, 0, -1);
                ZeroMemory(&ti, sizeof(ti));
                ti.cbSize = sizeof(ti);
                ti.uFlags = TTF_TRACK | TTF_ABSOLUTE;
                ti.hwnd = hwnd;
                ti.uId = 1;
                ti.lpszText = L"";
                SendMessageW(g_hwndChipTip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
            }
        }
        /* 剧集列表 tracking tooltip：不依赖标题截断，悬停即显示 */
        {
            TOOLINFOW ti;
            g_hwndEpTip = CreateWindowExW(0, TOOLTIPS_CLASSW, NULL,
                WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                0, 0, 0, 0, hwnd, NULL, GetModuleHandleW(NULL), NULL);
            if (g_hwndEpTip) {
                SendMessageW(g_hwndEpTip, TTM_SETMAXTIPWIDTH, 0, 400);
                ZeroMemory(&ti, sizeof(ti));
                ti.cbSize = sizeof(ti);
                ti.uFlags = TTF_TRACK;
                ti.hwnd = g_listEp;
                ti.uId = (UINT_PTR)g_listEp;
                ti.lpszText = L"";
                SendMessageW(g_hwndEpTip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
                ThemeTipSubclass(g_hwndEpTip);
            }
        }

        /* 字幕列表 tracking tooltip：悬停显示该条字幕全文 */
        {
            TOOLINFOW ti;
            g_hwndSubTip = CreateWindowExW(0, TOOLTIPS_CLASSW, NULL,
                WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
                0, 0, 0, 0, hwnd, NULL, GetModuleHandleW(NULL), NULL);
            if (g_hwndSubTip) {
                SendMessageW(g_hwndSubTip, TTM_SETMAXTIPWIDTH, 0, 520);
                ZeroMemory(&ti, sizeof(ti));
                ti.cbSize = sizeof(ti);
                ti.uFlags = TTF_TRACK;
                ti.hwnd = g_listSub;
                ti.uId = (UINT_PTR)g_listSub;
                ti.lpszText = L"";
                SendMessageW(g_hwndSubTip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
                ThemeTipSubclass(g_hwndSubTip);
            }
        }

        /* 自定义播客提示窗（封面 + 标题 + 作者） */
        {
            RegChildClass(L"LpPodTip", PodTipProc, (HBRUSH)(COLOR_INFOBK + 1));
            g_hwndPodTip = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
                L"LpPodTip", NULL, WS_POPUP, 0,0, 360, 120, hwnd, NULL, GetModuleHandleW(NULL), NULL);
        }
        return 0;
    }

    case WM_MEASUREITEM: {
        MEASUREITEMSTRUCT *mi = (MEASUREITEMSTRUCT*)lParam;
        if (mi->CtlType == ODT_MENU) {
            MenuMeasureItem(hwnd, mi);
            return TRUE;
        }
        if (mi->CtlID == IDC_LIST_POD) {
            mi->itemHeight = (g_activeTab == 1) ? 26 : 54;
            return TRUE;
        }
        if (mi->CtlID == IDC_LIST_SUB) {
            /* 字幕行高跟随界面字号（换字号后 SubRefreshUI 还会再设一次） */
            HDC dc = GetDC(hwnd);
            int ih = 18;
            if (dc) {
                HGDIOBJ of = SelectObject(dc, g_font);
                TEXTMETRICW tm;
                if (GetTextMetricsW(dc, &tm) && tm.tmHeight > 0)
                    ih = tm.tmHeight + 6;
                SelectObject(dc, of);
                ReleaseDC(hwnd, dc);
            }
            mi->itemHeight = ih;
            return TRUE;
        }
        break;
    }

    case WM_DRAWITEM: {
        DRAWITEMSTRUCT *di = (DRAWITEMSTRUCT*)lParam;
        if (di->CtlType == ODT_MENU) {
            MenuDrawItem(di);
            return TRUE;
        }
        if (di->CtlType == ODT_BUTTON) {
            /* 切换 tab：简介 / 章节 / 字幕 / 播客 / 电台（自绘以适配暗色） */
            if (di->CtlID == IDC_BTN_SUBVIEW || di->CtlID == IDC_BTN_SUBTAB ||
                di->CtlID == IDC_BTN_CHAPTERS ||
                di->CtlID == IDC_BTN_TABPOD || di->CtlID == IDC_BTN_TABRADIO) {
                RECT rc = di->rcItem;
                wchar_t txt[32];
                HFONT oldf;
                int on = (di->CtlID == IDC_BTN_SUBVIEW) ? (g_subInDesc == 0)
                       : (di->CtlID == IDC_BTN_SUBTAB)  ? (g_subInDesc == 1)
                       : (di->CtlID == IDC_BTN_CHAPTERS) ? (g_subInDesc == 2)
                       : (di->CtlID == IDC_BTN_TABPOD) ? (g_activeTab == 0)
                       : (g_activeTab == 1);
                int active = on || (di->itemState & ODS_SELECTED);
                DrawFlatBtnBase(di, active, 0);   /* 选中态只靠底色 + 一圈描边 */
                GetWindowTextW(di->hwndItem, txt, 32);
                SetBkMode(di->hDC, TRANSPARENT);
                SetTextColor(di->hDC, ThText());
                oldf = (HFONT)SelectObject(di->hDC, g_font);
                DrawTextW(di->hDC, txt, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(di->hDC, oldf);
                return TRUE;
            }
            /* 方形字幕开关：画一个字幕条图标，开=主色实心，关=灰边+斜线 */
            if (di->CtlID == IDC_BTN_SUBON) {
                RECT rc = di->rcItem;
                int on = g_subEnabled;
                int cx = (rc.left + rc.right) / 2, cy = (rc.top + rc.bottom) / 2;
                RECT ir = { cx - 8, cy - 4, cx + 8, cy + 4 };
                HPEN pen, oldPen;
                HBRUSH br, oldBr;
                DrawFlatBtnBase(di, on, 0);
                if (on) {
                    br = CreateSolidBrush(ThAccent());
                    oldBr = SelectObject(di->hDC, br);
                    oldPen = SelectObject(di->hDC, GetStockObject(NULL_PEN));
                    Rectangle(di->hDC, ir.left, ir.top, ir.right, ir.bottom);
                    SelectObject(di->hDC, oldPen);
                    SelectObject(di->hDC, oldBr);
                    DeleteObject(br);
                } else {
                    pen = CreatePen(PS_SOLID, 1, ThDim());
                    oldPen = SelectObject(di->hDC, pen);
                    oldBr = SelectObject(di->hDC, GetStockObject(NULL_BRUSH));
                    Rectangle(di->hDC, ir.left, ir.top, ir.right, ir.bottom);
                    MoveToEx(di->hDC, ir.left, ir.top, NULL);
                    LineTo(di->hDC, ir.right, ir.bottom);
                    SelectObject(di->hDC, oldBr);
                    SelectObject(di->hDC, oldPen);
                    DeleteObject(pen);
                }
                return TRUE;
            }
            /* 倍速按钮：文字按钮 + 右侧 5×3 下拉箭头（提示点开是档位列表） */
            if (di->CtlID == IDC_BTN_SPEED) {
                RECT rc = di->rcItem;
                RECT trc;
                HFONT oldf;
                wchar_t txt[16];
                DrawFlatBtnBase(di, 0, 0);
                SpeedText(txt, 16);
                SetBkMode(di->hDC, TRANSPARENT);
                SetTextColor(di->hDC, ThText());   /* 普通文字色：蓝色在暗底上看不清 */
                oldf = (HFONT)SelectObject(di->hDC, g_fontSmall);
                trc = rc;
                trc.left += 2;
                trc.right -= 9;           /* 右侧留出箭头位置，文字不压箭头 */
                DrawTextW(di->hDC, txt, -1, &trc,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(di->hDC, oldf);
                {
                    POINT v[3];
                    HBRUSH ab;
                    HGDIOBJ ob, op;
                    int cx2 = rc.right - 8, cy2 = (rc.top + rc.bottom) / 2;
                    v[0].x = cx2 - 3; v[0].y = cy2 - 2;
                    v[1].x = cx2 + 2; v[1].y = cy2 - 2;
                    v[2].x = cx2;     v[2].y = cy2 + 1;
                    ab = CreateSolidBrush(ThText());
                    ob = SelectObject(di->hDC, ab);
                    op = SelectObject(di->hDC, GetStockObject(NULL_PEN));
                    Polygon(di->hDC, v, 3);
                    SelectObject(di->hDC, op);
                    SelectObject(di->hDC, ob);
                    DeleteObject(ab);
                }
                return TRUE;
            }
            /* 星形收藏开关：关=灰色镂空星+凸起边，开=黄色实心星+凹陷边
             * （与缓存/手机按钮同款——图标填充色保持黄色不变，仅下载用主色蓝） */
            if (di->CtlID == IDC_BTN_FAVONLY) {
                static const COLORREF STAR_ON = RGB(255, 190, 60);
                RECT rc = di->rcItem;
                int cx = (rc.left + rc.right) / 2, cy = (rc.top + rc.bottom) / 2;
                int i;
                POINT star[10];
                HPEN pen;
                HGDIOBJ oldPen, oldBrush;
                DrawFlatBtnBase(di, g_favOnly, 1);
                for (i = 0; i < 10; i++) {
                    double a = (-90.0 + i * 36.0) * 3.14159265358979 / 180.0;
                    int r = (i & 1) ? 4 : 9;
                    star[i].x = cx + (int)(r * cos(a));
                    star[i].y = cy + (int)(r * sin(a));
                }
                pen = CreatePen(PS_SOLID, 1, g_favOnly ? STAR_ON : ThDim());
                oldPen = SelectObject(di->hDC, pen);
                if (g_favOnly) {
                    HBRUSH br = CreateSolidBrush(STAR_ON);
                    oldBrush = SelectObject(di->hDC, br);
                    Polygon(di->hDC, star, 10);
                    SelectObject(di->hDC, oldBrush);
                    DeleteObject(br);
                } else {
                    oldBrush = SelectObject(di->hDC, GetStockObject(NULL_BRUSH));
                    Polygon(di->hDC, star, 10);
                    SelectObject(di->hDC, oldBrush);
                }
                SelectObject(di->hDC, oldPen);
                DeleteObject(pen);
                return TRUE;
            }
            int on, kind = IconKindOf(di->CtlID, &on);
            if (kind >= 0) { DrawIconButton(di, kind, on); return TRUE; }
            break;
        }
        /* 字幕列表（owner-draw）：整行自绘，横向偏移由自绘条控制 */
        if (di->CtlID == IDC_LIST_SUB && di->itemID != (UINT)-1) {
            int idx = (int)di->itemID;
            /* 无数据时列表里只有一行占位提示（idx==0 且不在条目范围内），也要画出来 */
            wchar_t *txt = (idx >= 0 && idx < g_subCueCount)
                         ? SubFlatten(g_subCues[idx].text)
                         : (idx == 0) ? _wcsdup(tr(g_subInDesc == 2 ? TR_PH_CHAPTERS : TR_PH_SUBS))
                                      : NULL;
            RECT rc = di->rcItem, tr;
            HGDIOBJ oldf;
            FillRectColor(di->hDC, &rc,
                (di->itemState & ODS_SELECTED) ? ThSel() : ThPanel());
            if (txt) {
                tr = rc;
                tr.left += 6 - g_subXOff;
                tr.right = tr.left + g_subTextW + 10;
                SetBkMode(di->hDC, TRANSPARENT);
                SetTextColor(di->hDC, ThText());
                oldf = SelectObject(di->hDC, g_font);
                DrawTextW(di->hDC, txt, -1, &tr,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(di->hDC, oldf);
                free(txt);
            }
            return TRUE;
        }
        if (di->CtlID != IDC_LIST_POD || di->itemID == (UINT)-1) break;
        if (g_activeTab == 1) {
            /* 电台 tab：无封面，只画标题；正在播放加主色竖条与主色文字；
             * 允许上传 ListenBrainz 的台在右侧画一个小蓝点 */
            int idx = RadioIdxOfRow((int)di->itemID);
            int isSel = (di->itemState & ODS_SELECTED) != 0;
            int isPlaying = (idx == g_radioPlayIdx);
            int isRec = (idx == g_radioPlayIdx && g_recActive);
            int isUp = (idx >= 0 && idx < g_radioCount) &&
                       LbWlHas(g_lbWlRadio, g_lbWlRadioN, RadioUrlHash(g_radios[idx].url));
            RECT rc = di->rcItem;
            wchar_t vbuf[128];
            const wchar_t *t;
            if (g_radioHintRow >= 0 && (int)di->itemID == g_radioHintRow) {
                /* 空分类提示行：不是电台行，只画一行灰字 */
                HGDIOBJ ofh;
                FillRectColor(di->hDC, &rc, ThPanel());
                SetBkMode(di->hDC, TRANSPARENT);
                SetTextColor(di->hDC, ThDim());
                ofh = SelectObject(di->hDC, g_fontSmall);
                rc.left += 10;
                DrawTextW(di->hDC, tr(TR_RTAB_EMPTY_HINT), -1, &rc,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                SelectObject(di->hDC, ofh);
                break;
            }
            if (idx >= 0 && idx < g_radioCount) t = g_radios[idx].name;
            else if (idx == g_radioCount) {   /* 录音虚拟项 */
                swprintf(vbuf, 128, tr(TR_REC_LIST_FMT), g_recCount);
                t = vbuf;
            } else t = NULL;
            HFONT oldf;
            FillRectColor(di->hDC, &rc, isSel ? ThSel() : ThPanel());
            if (isPlaying) {
                RECT bar = { rc.left + 2, rc.top + 5, rc.left + 5, rc.bottom - 5 };
                FillRectColor(di->hDC, &bar, ThGreen());
            }
            if (isUp) {
                int cy = (rc.top + rc.bottom) / 2;
                RECT dot = { rc.right - 11, cy - 3, rc.right - 5, cy + 3 };
                HBRUSH db = CreateSolidBrush(ThAccent());
                HGDIOBJ ob = SelectObject(di->hDC, db);
                HGDIOBJ op = SelectObject(di->hDC, GetStockObject(NULL_PEN));
                Ellipse(di->hDC, dot.left, dot.top, dot.right, dot.bottom);
                SelectObject(di->hDC, ob);
                SelectObject(di->hDC, op);
                DeleteObject(db);
            }
            if (isRec) {
                /* 录制中：蓝点保持最右，REC 停在蓝点左侧 */
                int dotPad = isUp ? 15 : 6;
                RECT rr = rc;
                HFONT ofr;
                rr.right = rc.right - dotPad;
                rr.left = rr.right - 34;
                SetBkMode(di->hDC, TRANSPARENT);
                SetTextColor(di->hDC, RGB(214, 48, 40));
                ofr = (HFONT)SelectObject(di->hDC, g_fontSmall);
                DrawTextW(di->hDC, L"REC", 3, &rr,
                          DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                SelectObject(di->hDC, ofr);
            }
            SetBkMode(di->hDC, TRANSPARENT);
            SetTextColor(di->hDC, isPlaying ? ThGreen() : ThText());
            rc.left += 10;
            rc.right -= (isUp ? 15 : 6) + (isRec ? 36 : 0);
            oldf = (HFONT)SelectObject(di->hDC, g_font);
            DrawTextW(di->hDC, t ? t : L"?", -1, &rc,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            SelectObject(di->hDC, oldf);
            break;
        }
        {
            int row = (int)di->itemID;
            int isCache = (row == g_podCacheRow && g_podCacheRow >= 0);
            int pod = isCache ? g_podCount : PodIdxOfRow(row);
            Podcast *p;
            int isSel = (di->itemState & ODS_SELECTED) != 0;
            int isPlaying;
            if (row == g_podHintRow && g_podHintRow >= 0) {
                /* 空分类提示行：不是播客行，只画一行灰字 */
                RECT rh = di->rcItem;
                HGDIOBJ ofh;
                FillRectColor(di->hDC, &rh, ThPanel());
                SetBkMode(di->hDC, TRANSPARENT);
                SetTextColor(di->hDC, ThDim());
                ofh = SelectObject(di->hDC, g_fontSmall);
                rh.left += 10;
                DrawTextW(di->hDC, tr(TR_TAB_EMPTY_HINT), -1, &rh,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                SelectObject(di->hDC, ofh);
                return TRUE;
            }
            if (pod < 0) return TRUE;
            p = isCache ? &g_cachePod : &g_pods[pod];
            isPlaying = (g_playPod == pod && g_playState != 0);   /* 暂停也保持绿色 */
            RECT rc = di->rcItem;
            int textLeft;
            int countW = 22;   /* 右侧剧集数区域宽度，按实测文字宽预留 */

            FillRectColor(di->hDC, &rc, isSel ? ThSel() : ThPanel());

            /* 封面区：48x48，左留 2px、上留 3px。
             * 删除模式 → 大红叉按钮
             * "已缓存"虚拟行画一个下载缓存图标 */
            if (isCache) {
                /* "已缓存"虚拟行：柔和底色 + 下载箭头图标 */
                RECT ib = { rc.left + 2, rc.top + 3, rc.left + 50, rc.top + 51 };
                COLORREF bg = ThCacheRowBg();
                COLORREF fg = ThCacheRowFg();
                HPEN gp = CreatePen(PS_SOLID, 1, fg);
                HBRUSH ab = CreateSolidBrush(fg);
                HGDIOBJ oldPen, oldBrush;
                FillRectColor(di->hDC, &ib, bg);
                oldPen = SelectObject(di->hDC, gp);
                oldBrush = SelectObject(di->hDC, GetStockObject(NULL_BRUSH));
                RoundRect(di->hDC, ib.left+2, ib.top+2, ib.right-2, ib.bottom-2, 10, 10);
                /* 向下箭头（表示缓存到本地） */
                SelectObject(di->hDC, ab);
                SelectObject(di->hDC, GetStockObject(NULL_PEN));
                {
                    POINT tri[3] = {
                        {rc.left+18, rc.top+24}, {rc.left+34, rc.top+24},
                        {rc.left+26, rc.top+36} };
                    Polygon(di->hDC, tri, 3);
                }
                /* 箭头上方的竖线（下载中） */
                {
                    RECT tb = { rc.left+24, rc.top+14, rc.left+28, rc.top+25 };
                    Rectangle(di->hDC, tb.left, tb.top, tb.right, tb.bottom);
                }
                /* 底部托盘横线 */
                {
                    RECT bt = { rc.left+16, rc.top+38, rc.left+36, rc.top+41 };
                    Rectangle(di->hDC, bt.left, bt.top, bt.right, bt.bottom);
                }
                SelectObject(di->hDC, oldPen);
                SelectObject(di->hDC, oldBrush);
                DeleteObject(ab);
                DeleteObject(gp);
                textLeft = rc.left + 56;
            } else if (!isCache && p->loadFailed) {
                /* 加载失败占位：琥珀色警告三角（无灰色底框，直接画在面板上） */
                COLORREF warn = ThWarn();
                HPEN wp = CreatePen(PS_SOLID, 2, warn);
                HBRUSH wb = CreateSolidBrush(warn);
                HGDIOBJ oldPen, oldBrush;
                oldPen = SelectObject(di->hDC, wp);
                oldBrush = SelectObject(di->hDC, GetStockObject(NULL_BRUSH));
                {
                    POINT tri[3] = {
                        {rc.left+26, rc.top+8},
                        {rc.left+44, rc.top+44},
                        {rc.left+8,  rc.top+44} };
                    Polygon(di->hDC, tri, 3);
                }
                /* 感叹号：竖条 + 圆点 */
                SelectObject(di->hDC, wb);
                SelectObject(di->hDC, GetStockObject(NULL_PEN));
                {
                    RECT tb = { rc.left+24, rc.top+20, rc.left+28, rc.top+33 };
                    Rectangle(di->hDC, tb.left, tb.top, tb.right, tb.bottom);
                }
                {
                    RECT td = { rc.left+23, rc.top+36, rc.left+29, rc.top+42 };
                    Ellipse(di->hDC, td.left, td.top, td.right, td.bottom);
                }
                SelectObject(di->hDC, oldPen);
                SelectObject(di->hDC, oldBrush);
                DeleteObject(wb);
                DeleteObject(wp);
                textLeft = rc.left + 56;
            } else if (p->hImage) {
                /* 保持比例绘制，避免非正方形封面被压扁（tooltip 卡已用同逻辑） */
                BITMAP bm;
                HDC mem = CreateCompatibleDC(di->hDC);
                HBITMAP old = (HBITMAP)SelectObject(mem, p->hImage);
                GetObject(p->hImage, sizeof(bm), &bm);
                if (bm.bmWidth > 0 && bm.bmHeight > 0) {
                    double r1 = (double)48 / bm.bmWidth;
                    double r2 = (double)48 / bm.bmHeight;
                    double r = r1 < r2 ? r1 : r2;
                    int dw = (int)(bm.bmWidth * r + 0.5);
                    int dh = (int)(bm.bmHeight * r + 0.5);
                    int dx = rc.left + 2 + (48 - dw) / 2;
                    int dy = rc.top + 3 + (48 - dh) / 2;
                    FillRectColor(di->hDC,
                                  &(RECT){rc.left + 2, rc.top + 3,
                                          rc.left + 2 + 48, rc.top + 3 + 48},
                                  ThPodCoverBg());
                    SetStretchBltMode(di->hDC, HALFTONE);
                    StretchBlt(di->hDC, dx, dy, dw, dh,
                               mem, 0, 0, bm.bmWidth, bm.bmHeight, SRCCOPY);
                }
                SelectObject(mem, old);
                DeleteDC(mem);
                textLeft = rc.left + 56;
            } else {
                textLeft = rc.left + 6;
            }

            SetBkMode(di->hDC, TRANSPARENT);

            /* 剧集数宽度按实测文字宽预留：字号变大后数字更宽，
             * 固定 22px 会把 "1150" 左端的数字裁掉 */
            {
                wchar_t cb[16];
                SIZE cs;
                HGDIOBJ of;
                swprintf(cb, 16, L"%d", isCache ? g_cacheFileCount : p->epCount);
                of = SelectObject(di->hDC, g_fontSmall);
                if (GetTextExtentPoint32W(di->hDC, cb, (int)wcslen(cb), &cs) &&
                    cs.cx > 0)
                    countW = cs.cx + 2;
                SelectObject(di->hDC, of);
            }

            /* 标题：加粗，播放中绿色；加载失败占位用固定文案+置灰 */
            {
                wchar_t title[64];
                const wchar_t *tp;
                RECT rct = rc;
                rct.left = textLeft;
                rct.right = rc.right - countW - 10;
                rct.top += 3;
                rct.bottom = rct.top + 22;
                if (isCache) {
                    swprintf(title, 64, tr(TR_CACHED_FMT), g_cacheFileCount);
                    tp = title;
                } else if (p->loadFailed) {
                    tp = tr(TR_FEED_FAIL_TITLE);
                } else tp = p->title;
                /* 加载失败=橙（要处理）；刷新失败退回缓存=灰（内容可能过期） */
                SetTextColor(di->hDC,
                    p->loadFailed ? RGB(230,175,50)
                                  : (isPlaying ? ThGreen()
                                               : (p->refreshFailed ? ThDim() : ThText())));
                SelectObject(di->hDC, g_fontBold);
                DrawTextW(di->hDC, tp, -1, &rct,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            }

            /* 副标题：copyright（空则 author），小字号灰色，标题下方；
             * 虚拟行固定提示离线播放；失败占位显示原因说明 */
            {
                const wchar_t *sub = isCache
                    ? tr(TR_OFFLINE_LOCAL)
                    : (p->loadFailed ? tr(TR_FEED_FAIL_SUB)
                       : (p->refreshFailed ? tr(TR_STALE_SUB)
                          : (p->copyright ? p->copyright : p->author)));
                if (sub && *sub) {
                    RECT rcs = rc;
                    rcs.left = textLeft;
                    rcs.right = rc.right - countW - 10;
                    rcs.top += 26;
                    rcs.bottom = rcs.top + 24;
                    SetTextColor(di->hDC, ThDim());
                    SelectObject(di->hDC, g_fontSmall);
                    DrawTextW(di->hDC, sub, -1, &rcs,
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                }
            }

            /* 右侧：剧集数（小一号字体）；虚拟行显示缓存文件数 */
            {
                wchar_t cnt[16];
                RECT rc2 = di->rcItem;
                int n = isCache ? g_cacheFileCount : p->epCount;
                swprintf(cnt, 16, L"%d", n);
                SetTextColor(di->hDC, isSel ? ThText() : ThDim());
                SelectObject(di->hDC, g_fontSmall);
                rc2.left = rc2.right - countW - 4;
                rc2.right -= 4;
                DrawTextW(di->hDC, cnt, -1, &rc2,
                    DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
            }

            /* 新剧集角标：右上角红色圆角小标（与垂直居中的剧集数错开） */
            if (!isCache && !p->loadFailed && p->newCount > 0) {
                wchar_t nb[16];
                RECT rb = { rc.right - 26, rc.top + 4, rc.right - 4, rc.top + 20 };
                HBRUSH bb = CreateSolidBrush(RGB(214, 48, 49));
                HGDIOBJ ob = SelectObject(di->hDC, bb);
                HGDIOBJ op = SelectObject(di->hDC, GetStockObject(NULL_PEN));
                RoundRect(di->hDC, rb.left, rb.top, rb.right, rb.bottom, 8, 8);
                SelectObject(di->hDC, ob);
                SelectObject(di->hDC, op);
                DeleteObject(bb);
                if (p->newCount > 99) wcscpy_s(nb, 16, L"99+");
                else swprintf(nb, 16, L"%d", p->newCount);
                SetTextColor(di->hDC, RGB(255, 255, 255));
                SelectObject(di->hDC, g_fontSmall);
                DrawTextW(di->hDC, nb, -1, &rb,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }

            /* 允许上传：右下角（剧集数下方）小蓝点 */
            if (p->feedUrl && LbWlHas(g_lbWlPod, g_lbWlPodN, LastEpHash(p->feedUrl))) {
                int cx = di->rcItem.right - 15;
                int cy = rc.top + 41;
                RECT dot = { cx - 3, cy - 3, cx + 3, cy + 3 };
                HBRUSH db = CreateSolidBrush(ThAccent());
                HGDIOBJ ob = SelectObject(di->hDC, db);
                HGDIOBJ op = SelectObject(di->hDC, GetStockObject(NULL_PEN));
                Ellipse(di->hDC, dot.left, dot.top, dot.right, dot.bottom);
                SelectObject(di->hDC, ob);
                SelectObject(di->hDC, op);
                DeleteObject(db);
            }

            /* 焦点虚线框 */
            if (di->itemState & ODS_FOCUS) DrawFocusRect(di->hDC, &di->rcItem);
        }
        return TRUE;
    }

    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) return 0;   /* 最小化到任务栏（收进托盘走标题栏托盘按钮） */
        /* 这里不再写 g_winW/g_winH——SaveConfig 统一用 GetWindowRect 抓外框矩形 */
        ApplyLayout(hwnd, IsWindowVisible(hwnd));
        UpdateMarquee();   /* 可用宽度变化，重算跑马灯 */
        PaintCaption(hwnd);   /* 标题栏几何随窗口变化 */
        return 0;

    case WM_MOUSEWHEEL:
        /* Ctrl+滚轮=调全局字号，其余交给各控件自身处理 */
        if (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL)
            ChangeFontLevel(g_fontLevel + (GET_WHEEL_DELTA_WPARAM(wParam) > 0 ? 1 : -1));
        break;

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            DWORD pos = GetMessagePos();
            POINT pt = { GET_X_LPARAM(pos), GET_Y_LPARAM(pos) };
            ScreenToClient(hwnd, &pt);
            if (g_dragSplit >= 0 || SplitterHitTest(hwnd, pt.x, pt.y) >= 0) {
                SetCursor(LoadCursorW(NULL, IDC_SIZEWE));
                return TRUE;
            }
        }
        break;

    case WM_LBUTTONDOWN: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        int s;
        /* 标题栏按钮是 HTCLIENT，坐标映射到客户区时 y 为负；动作留到抬键 */
        if (pt.y < 0) return 0;
        /* chip 条（播客/电台页都有）：按下先记着，抬起时再区分“点选/新建/改名”与“拖动排序” */
        if (g_rcChip.bottom > g_rcChip.top &&
            pt.y >= g_rcChip.top && pt.y < g_rcChip.bottom) {
            int ci = ChipHit(g_activeTab, pt.x);
            if (ci >= 0) {
                g_chipDownIdx = ci;
                g_chipDownX = pt.x;
                g_chipDragActive = 0;
                g_chipDropSlot = -1;
                ChipTipHide();
                SetCapture(hwnd);
                return 0;
            }
        }
        s = SplitterHitTest(hwnd, pt.x, pt.y);
        if (s >= 0) {
            g_dragSplit = s;
            SetCapture(hwnd);
            return 0;
        }
        SetFocus(hwnd);   /* 点击空白处焦点回主窗口：方向键快捷键生效 */
        break;
    }

    case WM_MOUSEMOVE:
        /* 标题栏按钮悬停高亮（HTCLIENT 映射过来时 y 为负） */
        if (GET_Y_LPARAM(lParam) < 0) {
            POINT sp;
            int bi;
            GetCursorPos(&sp);
            bi = CaptionButtonAt(hwnd, sp);
            if (bi != g_capHover) {
                TRACKMOUSEEVENT tme;
                g_capHover = bi;
                RepaintCaption(hwnd);
                if (bi >= 0) CapTipShow(hwnd, bi);
                else CapTipHide();
                ZeroMemory(&tme, sizeof(tme));
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                TrackMouseEvent(&tme);
            }
            return 0;
        }
        if (g_capHover >= 0) { g_capHover = -1; RepaintCaption(hwnd); CapTipHide(); }
        if (g_dragSplit >= 0) {
            RECT rc;
            int totalW, w1px, w2px, w3px;
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            GetClientRect(hwnd, &rc);
            totalW = rc.right - 2*MARGIN - 2*GAP_W;
            PanelWidthsPx(totalW, &w1px, &w2px, &w3px);
            (void)w3px;
            if (g_dragSplit == 0) {
                w1px = pt.x - MARGIN - GAP_W/2;
                if (w1px < SPLIT_MINPX) w1px = SPLIT_MINPX;
                /* 简介隐藏时剧集面板吃满剩余宽度，上限按总宽算；
                 * 正常模式下要给简介面板留出最小宽度 */
                if (w1px > (g_descHidden ? totalW - SPLIT_MINPX
                                         : totalW - w2px - SPLIT_MINPX))
                    w1px = g_descHidden ? totalW - SPLIT_MINPX
                                        : totalW - w2px - SPLIT_MINPX;
                g_w1perm = w1px * 1000 / totalW;
            } else {
                w2px = pt.x - MARGIN - w1px - 3*GAP_W/2;
                if (w2px < SPLIT_MINPX) w2px = SPLIT_MINPX;
                if (w2px > totalW - w1px - SPLIT_MINPX)
                    w2px = totalW - w1px - SPLIT_MINPX;
                g_w2perm = w2px * 1000 / totalW;
            }
            ApplyLayout(hwnd, 1);
            return 0;
        }
        /* chip 条：横向位置映射滚动 + 拖动排序（播客/电台页同款） */
        if (g_rcChip.bottom > g_rcChip.top) {
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            int inBand = (pt.y >= g_rcChip.top && pt.y < g_rcChip.bottom);
            int curCnt = *TabCntPtr(g_activeTab);
            if (g_chipDownIdx >= 0) {
                /* 越过阈值才算拖动；之后交给 50ms 定时器滚边缘 + 更新落点竖线，
                 * 鼠标停在边缘不动也能继续滚 */
                if (!g_chipDragActive && abs(pt.x - g_chipDownX) > 6 &&
                    g_chipDownIdx >= 1 && g_chipDownIdx <= curCnt) {
                    g_chipDragActive = 1;
                    g_chipDropSlot = ChipSlotAt(g_activeTab, pt.x);
                    SetTimer(hwnd, CHIP_DRAG_TIMER, 50, NULL);
                    ChipDragTick();
                } else if (g_chipDragActive) {
                    ChipDragTick();
                }
                return 0;
            }
            if (inBand && !g_podDragStarted) {
                int avail = g_rcChip.right - g_rcChip.left, dirty = 0;
                if (g_chipMaxScroll > 0 && avail > 0) {
                    int rel = pt.x - g_rcChip.left, ns;
                    if (rel < 0) rel = 0;
                    if (rel > avail) rel = avail;
                    ns = rel * g_chipMaxScroll / avail;
                    if (ns != g_chipScroll) {
                        g_chipScroll = ns;
                        dirty = 1;
                    }
                }
                {
                    int hc = ChipHit(g_activeTab, pt.x);
                    if (hc != g_chipHover) {
                        g_chipHover = hc;
                        dirty = 1;
                    }
                    if (hc >= 0 && hc <= curCnt) ChipTipShow(hwnd, hc);
                    else ChipTipHide();
                }
                {
                    TRACKMOUSEEVENT tme;
                    ZeroMemory(&tme, sizeof(tme));
                    tme.cbSize = sizeof(tme);
                    tme.dwFlags = TME_LEAVE;
                    tme.hwndTrack = hwnd;
                    TrackMouseEvent(&tme);
                }
                if (dirty) ChipBandUpdate();   /* 整条一次上屏，避免半帧闪烁 */
                return 0;
            }
            if (g_chipHover >= 0) {
                g_chipHover = -1;
                ChipBandUpdate();
                ChipSnapScroll();
            }
            ChipTipHide();
        }
        break;

    case WM_RBUTTONUP: {
        /* chip 右键：改名 / 清空 / 删除分类（播客与电台同一套菜单） */
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (g_rcChip.bottom > g_rcChip.top &&
            pt.y >= g_rcChip.top && pt.y < g_rcChip.bottom) {
            int pg = g_activeTab, curCnt = *TabCntPtr(pg);
            int ci = ChipHit(pg, pt.x);
            if (ci >= 1 && ci <= curCnt) {
                HMENU m = CreatePopupMenu();
                POINT sp = pt;
                int cmd;
                ChipTipHide();
                MenuAdd(m, 0, 300, tr(TR_TAB_RENAME_TITLE));
                MenuAdd(m, 0, 301, tr(TR_TAB_CLEAR));
                MenuAdd(m, 0, 302, tr(TR_TAB_DELETE));
                ClientToScreen(hwnd, &sp);
                g_chipMenuOpen = 1;      /* 菜单期间禁止对齐滚动，否则 chip 条会错位 */
                cmd = PopupMenu(m, hwnd, sp);
                g_chipMenuOpen = 0;
                DestroyMenu(m);
                if (cmd == 300) ChipRenameAsk(pg, ci);
                else if (cmd == 301) ChipClear(pg, ci);
                else if (cmd == 302) ChipDelete(pg, ci);
                return 0;
            }
            /* 空白处/“+”上右键：新建分类 */
            {
                HMENU m = CreatePopupMenu();
                POINT sp = pt;
                int cmd;
                MenuAdd(m, 0, 303, tr(TR_TAB_NEW_TITLE));
                ClientToScreen(hwnd, &sp);
                cmd = PopupMenu(m, hwnd, sp);
                DestroyMenu(m);
                if (cmd == 303) ChipNew(pg);
                return 0;
            }
        }
        break;
    }

    case WM_LBUTTONUP:
        if (GET_Y_LPARAM(lParam) < 0) {
            POINT sp;
            int bi;
            GetCursorPos(&sp);
            bi = CaptionButtonAt(hwnd, sp);
            CapTipHide();
            if (bi == CAP_MIN) {
                ShowWindow(hwnd, SW_MINIMIZE);          /* 到任务栏 */
            } else if (bi == CAP_TRAY) {
                if (g_fly) ShowWindow(g_fly, SW_HIDE);  /* 到托盘 */
                ShowWindow(hwnd, SW_HIDE);
            } else if (bi == CAP_MAX) {
                ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
                PaintCaption(hwnd);
            } else if (bi == CAP_CLOSE) {
                SendMessageW(hwnd, WM_CLOSE, 0, 0);
            }
            return 0;
        }
        if (g_chipDownIdx >= 0) {
            int ci = g_chipDownIdx;
            int pg = g_activeTab, curCnt = *TabCntPtr(pg), *cur = TabCurPtr(pg);
            ReleaseCapture();
            g_chipDownIdx = -1;
            if (g_chipDragActive) {
                /* 槽位 → 最终下标：插在自己右边时下标要减一 */
                int slot = g_chipDropSlot;
                int from = ci, to;
                g_chipDragActive = 0;
                g_chipDropSlot = -1;
                KillTimer(hwnd, CHIP_DRAG_TIMER);
                if (slot >= 1 && from >= 1) {
                    to = (slot > from) ? slot - 1 : slot;
                    if (to < 1) to = 1;
                    if (to > curCnt) to = curCnt;
                    if (to != from) ChipMoveTo(pg, from, to);
                }
                ChipBandUpdate();
            } else if (ci == curCnt + 1) {
                ChipNew(pg);                    /* “+” 新建分类 */
            } else {
                DWORD now = GetTickCount();
                if (g_chipClickIdx == ci && now - g_chipClickTick <= GetDoubleClickTime()) {
                    g_chipClickIdx = -1;
                    if (ci >= 1) ChipRenameAsk(pg, ci);   /* 双击改名 */
                } else {
                    g_chipClickIdx = ci;
                    g_chipClickTick = now;
                    if (ci != *cur && ci >= 0 && ci <= curCnt) {
                        *cur = ci;
                        ChipRefresh(pg, 0);
                    }
                }
            }
            return 0;
        }
        if (g_dragSplit >= 0) {
            g_dragSplit = -1;
            ReleaseCapture();
            /* 列宽退出时统一保存 */
            return 0;
        }
        break;

    case WM_ERASEBKGND:
        return 1;   /* 底色在 WM_PAINT 里铺，避免擦除单独成帧造成闪烁 */

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT r;
        GetClientRect(hwnd, &r);
        FillRect(hdc, &r, g_bgBrush ? g_bgBrush : GetSysColorBrush(COLOR_BTNFACE));
        r.left = MARGIN; r.top = MARGIN;
        r.right -= MARGIN; r.bottom = MARGIN + TOP_H;
        /* 顶部播放区：与下方三个区域同款凹陷边框 */
        DrawEdge(hdc, &r, EDGE_SUNKEN, BF_RECT);

        /* 下方三面板边框：与顶部同款（布局几何由 LayoutControls 写入 g_rcPanel） */
        {
            int pi;
            for (pi = 0; pi < 3; pi++) {
                RECT b = g_rcPanel[pi];
                if (b.right <= b.left || b.bottom <= b.top) continue;
                DrawEdge(hdc, &b, EDGE_SUNKEN, BF_RECT);
            }
        }
        /* 播客分类 chip 条：与剧集表头同高的一条带，画在面板边框内侧 */
        DrawChipStrip(hdc);
        /* 音量电平：改由音量滑块自己紧贴蓝条绘制（见 DrawSliderTrack），
         * 父窗口不再画，避免中间被滑块子窗口盖住留出一段空档 */

        /* 过滤输入框外圈 1px：让输入框与右侧两个开关在视觉上成组 */
        if (g_editFilter && g_rcFilterFrame.right > g_rcFilterFrame.left) {
            HBRUSH fb = CreateSolidBrush(ThBtnBorder());
            HBRUSH pb = CreateSolidBrush(ThPanel());
            RECT fr = g_rcFilterFrame;
            /* 先用面板色填满外框内部：编辑框缩到文字行高后，上下露出的这块与框内底色一致，
             * 既没有白条，也不会出现深浅两截 */
            FillRect(hdc, &fr, pb);
            FrameRect(hdc, &fr, fb);
            DeleteObject(pb);
            DeleteObject(fb);
        }

        /* 第一行状态文本：超长时跑马灯循环，用双缓冲避免闪烁 */
        {
            RECT sr;
            int sw, sh;
            HDC mem;
            HBITMAP bmp, oldBmp;
            HFONT oldF;
            StatusRowRect(&sr);
            sw = sr.right - sr.left;
            sh = sr.bottom - sr.top;
            mem = CreateCompatibleDC(hdc);
            bmp = CreateCompatibleBitmap(hdc, sw, sh);
            oldBmp = (HBITMAP)SelectObject(mem, bmp);
            FillRect(mem, &(RECT){0, 0, sw, sh}, g_bgBrush ? g_bgBrush : GetSysColorBrush(COLOR_BTNFACE));
            SetBkMode(mem, TRANSPARENT);
            SetTextColor(mem, ThText());
            oldF = (HFONT)SelectObject(mem, g_font);
            if (!g_mqActive) {
                RECT tr = { 0, 0, sw, sh };
                DrawTextW(mem, g_statusText, -1, &tr,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            } else {
                /* 首尾相接的两份文本，间隔 28px */
                int x0 = -g_mqOffset, i;
                for (i = 0; i < 2; i++) {
                    RECT tr = { x0 + i * (g_mqTextW + 28), 0,
                                x0 + i * (g_mqTextW + 28) + g_mqTextW + 2, sh };
                    DrawTextW(mem, g_statusText, -1, &tr,
                        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                }
            }
            SelectObject(mem, oldF);
            BitBlt(hdc, sr.left, sr.top, sw, sh, mem, 0, 0, SRCCOPY);
            SelectObject(mem, oldBmp);
            DeleteObject(bmp);
            DeleteDC(mem);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    /* 列表/过滤框：面板底色 + 主题文字色 */
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLOREDIT:
        if ((HWND)lParam == g_listPod || (HWND)lParam == g_listSub ||
            (HWND)lParam == g_editFilter)
            return PanelTextColors((HDC)wParam);
        break;

    case WM_CTLCOLORSTATIC:
        /* 只读简介框：面板底色 */
        if ((HWND)lParam == g_editDesc)
            return PanelTextColors((HDC)wParam);
        /* 其它静态文字（时间/音量/格式串）：透明背景 + 主题文字色 */
        {
            HDC hdc = (HDC)wParam;
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, ThText());
            return (LRESULT)(g_bgBrush
                ? g_bgBrush : GetSysColorBrush(COLOR_BTNFACE));
        }

    case WM_GETMINMAXINFO: {
        /* 客户区最小 480x360，外框 = 客户区 + 自绘标题栏 + 四周窄边框 */
        MINMAXINFO *mm = (MINMAXINFO*)lParam;
        mm->ptMinTrackSize.x = 480 + 2*FRAME_W;
        mm->ptMinTrackSize.y = 360 + TITLE_H + FRAME_W;
        return 0;
    }

    case WM_NCCALCSIZE: {
        /* 整窗客户区，只在顶部留出 TITLE_H 的自绘标题栏带、四周留 FRAME_W 的缩放宽边 */
        if (wParam == TRUE) {
            NCCALCSIZE_PARAMS *ncp = (NCCALCSIZE_PARAMS*)lParam;
            RECT *rc = &ncp->rgrc[0];
            if (IsZoomed(hwnd)) {
                /* 最大化：贴工作区，避免盖住任务栏；标题栏带仍留在顶部 */
                MONITORINFO mi;
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
                    rc->left   = mi.rcWork.left;
                    rc->top    = mi.rcWork.top;
                    rc->right  = mi.rcWork.right;
                    rc->bottom = mi.rcWork.bottom;
                }
                rc->top += TITLE_H;
            } else {
                rc->left   += FRAME_W;
                rc->top    += TITLE_H;
                rc->right  -= FRAME_W;
                rc->bottom -= FRAME_W;
            }
            return 0;
        }
        break;
    }

    case WM_CONTEXTMENU: {
        HWND src = (HWND)wParam;
        POINT pt;
        pt.x = GET_X_LPARAM(lParam);
        pt.y = GET_Y_LPARAM(lParam);

        if (src == g_listPod && g_activeTab == 1) {
            /* 电台列表右键：与播客完全分开的菜单与数据路径 */
            POINT cl = pt;
            int item, cmd, isSel, selCount, ridx;
            DWORD v;
            HMENU m;
            ScreenToClient(g_listPod, &cl);
            v = (DWORD)SendMessageW(g_listPod, LB_ITEMFROMPOINT, 0,
                                    MAKELPARAM(cl.x, cl.y));
            if (HIWORD(v)) {
                m = CreatePopupMenu();
                MenuAdd(m, 0, 200, tr(TR_CTX_ADD_RADIO));
                cmd = PopupMenu(m, hwnd, pt);
                DestroyMenu(m);
                if (cmd == 200) AskSearchRadio();
                break;
            }
            item = (int)LOWORD(v);
            /* 行号 ⇒ 电台下标：分类过滤后两者不再相等 */
            ridx = RadioIdxOfRow(item);
            if (ridx == g_radioCount && g_recCount > 0) {
                /* “已录制的电台”虚拟行：菜单与播客“已缓存”行对齐 */
                LbSelectOne(g_listPod, item);
                g_radioSel = ridx;
                FillRadioRecordings();
                ShowRecSummary();
                m = CreatePopupMenu();
                MenuAdd(m, 0, 210, tr(TR_CTX_CLEAN_REC));
                MenuAdd(m, 0, 211, tr(TR_CTX_OPEN_FOLDER));
                cmd = PopupMenu(m, hwnd, pt);
                DestroyMenu(m);
                if (cmd == 210) {
                    /* 与播客「已缓存」对齐：打开清理界面并只勾选电台录音 */
                    ShowCleanCacheDialog(2, CL_REC);
                } else if (cmd == 211) {
                    OpenCacheSubFolder(L"radio_rec");
                }
                break;
            }
            if (ridx < 0 || ridx >= g_radioCount) break;
            isSel = (int)SendMessageW(g_listPod, LB_GETSEL, item, 0) > 0;
            if (!isSel) {
                LbSelectOne(g_listPod, item);
                g_radioSel = ridx;
                FillRadioHistory(ridx);
                ShowRadioDetail(ridx);
            }
            selCount = (int)SendMessageW(g_listPod, LB_GETSELCOUNT, 0, 0);
            m = CreatePopupMenu();
            if (selCount > 1 && isSel) {
                wchar_t t[64];
                int nUp = 0, nDown = 0, k, *ids;
                ids = (int*)malloc(selCount * sizeof(int));
                if (ids) {
                    SendMessageW(g_listPod, LB_GETSELITEMS, selCount, (LPARAM)ids);
                    for (k = 0; k < selCount; k++) {
                        int q = RadioIdxOfRow(ids[k]);
                        if (q >= 0 && q < g_radioCount) {
                            if (LbWlHas(g_lbWlRadio, g_lbWlRadioN,
                                        RadioUrlHash(g_radios[q].url))) nUp++;
                            else nDown++;
                        }
                    }
                    free(ids);
                }
                if (nDown > 0) { swprintf(t, 64, tr(TR_LB_WL_ALLOW_N_FMT), nDown); MenuAdd(m, 0, 204, t); }
                if (nUp > 0)   { swprintf(t, 64, tr(TR_LB_WL_DISALLOW_N_FMT), nUp); MenuAdd(m, 0, 205, t); }
                /* 分类：把选中的台批量归入某个分类（再点已在的分类 = 移出） */
                if (g_rtabCount > 0) {
                    HMENU tm = CreatePopupMenu();
                    int ti;
                    for (ti = 0; ti < g_rtabCount; ti++)
                        MenuAdd(tm, 0, 241 + ti, g_rtabs[ti].name);
                    MenuAddPopup(m, tm, tr(TR_TAB_MOVE_TO), 0);
                }
                MenuAddSep(m);
                swprintf(t, 64, tr(TR_CTX_DEL_RADIO_N_FMT), selCount);
                MenuAdd(m, 0, 202, t);
            } else {
                /* 正在播的台：菜单显示“暂停”（暂停中则显示“播放/继续”） */
                int isCur = (ridx == g_radioPlayIdx && g_playState != 0);
                MenuAdd(m, 0, 201, (isCur && g_playState == 1)
                                    ? tr(TR_TB_PAUSE) : tr(TR_CTX_RADIO_PLAY));
                MenuAdd(m, 0, 207, tr(TR_CTX_COPY_RADIO_URL));
                MenuAdd(m, 0, 203, tr(TR_CTX_RADIO_RENAME));
                if (isCur)   /* 只有正在播的台能录 */
                    MenuAdd(m, g_recActive ? MF_CHECKED : 0, 206,
                            g_recActive ? tr(TR_RADIO_REC_STOP) : tr(TR_RADIO_REC_START));
                /* 分类：当前所在分类打勾，再点一次回到“全部” */
                if (g_rtabCount > 0) {
                    HMENU tm = CreatePopupMenu();
                    int ti, curTi = TabIndexByHash(1, RadioTabOfIdx(ridx));
                    for (ti = 0; ti < g_rtabCount; ti++)
                        MenuAdd(tm, curTi == ti + 1 ? MF_CHECKED : 0, 241 + ti,
                                g_rtabs[ti].name);
                    MenuAddPopup(m, tm, tr(TR_TAB_MOVE_TO), 0);
                }
                MenuAddSep(m);
                /* 横线以下：上传与删除这类会改动数据的操作 */
                MenuAdd(m,
                    LbWlHas(g_lbWlRadio, g_lbWlRadioN, RadioUrlHash(g_radios[ridx].url))
                        ? MF_CHECKED : 0,
                    204, tr(TR_LB_WL_ON));
                MenuAdd(m, 0, 202, tr(TR_CTX_DEL_RADIO));
            }
            cmd = PopupMenu(m, hwnd, pt);
            DestroyMenu(m);
            if (cmd == 201) {
                if (ridx == g_radioPlayIdx && g_playState == 1) {
                    PbSetPaused((PbPlayer*)g_pbPlayer, 1);
                    g_playState = 2;
                } else if (ridx == g_radioPlayIdx && g_playState == 2) {
                    PbSetPaused((PbPlayer*)g_pbPlayer, 0);
                    g_playState = 1;
                }
                else PlayRadioStation(ridx);
            }
            else if (cmd == 202) {
                if (selCount > 1 && isSel) DeleteSelectedRadios();
                else { RemoveRadio(ridx); FillRadioList(); }
            } else if (cmd == 203) AskRenameRadio(ridx);
            else if (cmd == 207) {
                if (CopyToClipboardW(g_radios[ridx].url)) SetStatusTemp(tr(TR_CLIP_OK));
                else SetStatusTemp(tr(TR_CLIP_FAIL));
            }
            else if (cmd == 206) {
                if (g_recActive) {
                    RadioRecStop();
                    if (g_activeTab == 1) FillRadioList();   /* 新录音出现在虚拟项里 */
                    if (g_recPath[0])
                        MessageBoxTh(hwnd, g_recPath, tr(TR_RADIO_REC_SAVED),
                                     MB_ICONINFORMATION);
                } else if (!RadioRecStart(ridx)) {
                    MessageBoxTh(hwnd, tr(TR_RADIO_REC_FAIL), L"LiteTune", MB_ICONWARNING);
                }
            }
            else if (cmd >= 241 && cmd < 241 + g_rtabCount) {
                /* 归类：241+i=第 i 个分类；选中的台都已在该分类里 = 移出 */
                unsigned int th = g_rtabs[cmd - 241].hash;
                int ids[MAX_RADIOS];
                int n = 0, moved = 0, allIn = 1, k;
                if (selCount > 1 && isSel) {
                    n = selCount < MAX_RADIOS ? selCount : MAX_RADIOS;
                    SendMessageW(g_listPod, LB_GETSELITEMS, n, (LPARAM)ids);
                } else {
                    ids[0] = item;
                    n = 1;
                }
                for (k = 0; k < n; k++) {
                    int q = RadioIdxOfRow(ids[k]);
                    if (q < 0 || q >= g_radioCount) continue;
                    if (RadioTabOfIdx(q) != th) allIn = 0;
                }
                if (th && n > 0 && allIn) th = 0;
                moved = TabAssignRows(1, ids, n, th);
                if (moved > 0) {
                    FillRadioList();
                    if (th) {
                        wchar_t msg[128];
                        swprintf(msg, 128, tr(TR_RTAB_MOVED_FMT), moved,
                                 g_rtabs[cmd - 241].name);
                        SetStatusTemp(msg);
                    } else SetStatusTemp(tr(TR_TAB_UNMOVED));
                }
            }
            else if (cmd == 204 || cmd == 205) {
                int on = (cmd == 204), k;
                if (selCount > 1 && isSel) {
                    int *idx = (int*)malloc(selCount * sizeof(int));
                    if (idx) {
                        SendMessageW(g_listPod, LB_GETSELITEMS, selCount, (LPARAM)idx);
                        for (k = 0; k < selCount; k++) {
                            int q = RadioIdxOfRow(idx[k]);
                            if (q >= 0 && q < g_radioCount)
                                LbWlSet(&g_lbWlRadio, &g_lbWlRadioN, &g_lbWlRadioCap,
                                        RadioUrlHash(g_radios[q].url), on);
                        }
                        free(idx);
                    }
                } else {
                    unsigned int h = RadioUrlHash(g_radios[ridx].url);
                    LbWlSet(&g_lbWlRadio, &g_lbWlRadioN, &g_lbWlRadioCap, h,
                            !LbWlHas(g_lbWlRadio, g_lbWlRadioN, h));   /* 单选：切换 */
                }
                InvalidateRect(g_listPod, NULL, TRUE);   /* 立刻刷新右侧小蓝点 */
            }
            break;
        }
        if (src == g_listPod) {
            /* 播客列表右键：先选中该行，让用户看清正在操作谁；空白处弹添加订阅菜单 */
            POINT cl = pt;
            int item, cmd;
            DWORD v;
            HMENU m;
            ScreenToClient(g_listPod, &cl);
            v = (DWORD)SendMessageW(g_listPod, LB_ITEMFROMPOINT, 0,
                                    MAKELPARAM(cl.x, cl.y));
            if (HIWORD(v)) {
                /* 点在空白处：弹极简菜单 */
                m = CreatePopupMenu();
                MenuAdd(m, 0, 100, tr(TR_CTX_ADD_POD));
                cmd = PopupMenu(m, hwnd, pt);
                DestroyMenu(m);
                if (cmd == 100) AskAddFeed();
                break;
            }
            item = (int)LOWORD(v);
            {
                /* 行号 → 播客下标；空分类提示行与“已缓存”行单独处理 */
                int pod = (item == g_podCacheRow) ? g_podCount : PodIdxOfRow(item);
                int isCacheRow = (item == g_podCacheRow && g_podCacheRow >= 0);
                if ((!isCacheRow && pod < 0) || pod > g_podCount) break;
            {
                /* Ctrl 多选后右键：保留选区，菜单里给批量删除 */
                int isSel = (int)SendMessageW(g_listPod, LB_GETSEL, item, 0) > 0;
                int selCount = (int)SendMessageW(g_listPod, LB_GETSELCOUNT, 0, 0);
                if (!isSel) {
                    LbSelectOne(g_listPod, item);
                    SelectPodcast(pod);
                } else {
                    selCount = (int)SendMessageW(g_listPod, LB_GETSELCOUNT, 0, 0);
                }
                m = CreatePopupMenu();
                if (selCount > 1 && isSel && !isCacheRow) {
                    /* 多选：菜单直接就是批量命令，不再混入单条操作 */
                    wchar_t t[64];
                    int nUp = 0, nDown = 0, k, *ids;
                    ids = (int*)malloc(selCount * sizeof(int));
                    if (ids) {
                        SendMessageW(g_listPod, LB_GETSELITEMS, selCount, (LPARAM)ids);
                        for (k = 0; k < selCount; k++)
                            if (PodIdxOfRow(ids[k]) >= 0) {
                                int q = PodIdxOfRow(ids[k]);
                                if (g_pods[q].feedUrl) {
                                    if (LbWlHas(g_lbWlPod, g_lbWlPodN,
                                                LastEpHash(g_pods[q].feedUrl))) nUp++;
                                    else nDown++;
                                }
                            }
                        free(ids);
                    }
                    swprintf(t, 64, tr(TR_CTX_REFRESH_N_FMT), selCount);
                    MenuAdd(m, 0, 8, t);
                    /* 分类：把选中的播客批量归入某个分类（再点已在的分类 = 移出） */
                    if (g_tabCount > 0) {
                        HMENU tm = CreatePopupMenu();
                        int ti;
                        for (ti = 0; ti < g_tabCount; ti++)
                            MenuAdd(tm, 0, 231 + ti, g_tabs[ti].name);
                        MenuAddPopup(m, tm, tr(TR_TAB_MOVE_TO), 0);
                    }
                    MenuAddSep(m);
                    /* 横线以下：上传与删除这类会改动数据的操作 */
                    if (nDown > 0) { swprintf(t, 64, tr(TR_LB_WL_ALLOW_N_FMT), nDown); MenuAdd(m, 0, 204, t); }
                    if (nUp > 0)   { swprintf(t, 64, tr(TR_LB_WL_DISALLOW_N_FMT), nUp); MenuAdd(m, 0, 205, t); }
                    swprintf(t, 64, tr(TR_CTX_DEL_POD_N_FMT), selCount);
                    MenuAdd(m, 0, 7, t);
                    swprintf(t, 64, tr(TR_CTX_DEL_PODCACHE_N_FMT), selCount);
                    MenuAdd(m, 0, 3, t);
                } else if (!isCacheRow) {
                    MenuAdd(m, 0, 1, tr(TR_CTX_REFRESH));
                    MenuAdd(m, 0, 6, tr(TR_CTX_COPY_FEED_URL));
                    {
                        /* 每播客刷新间隔：跟随全局 / 关 / 固定分钟 */
                        HMENU ri = CreatePopupMenu();
                        int cur = g_pods[pod].refreshMin;
                        static const int rs[] = { 30, 60, 120, 360 };
                        int ai;
                        MenuAdd(ri, cur < 0 ? MF_CHECKED : 0, 20, tr(TR_RI_FOLLOW));
                        MenuAdd(ri, cur == 0 ? MF_CHECKED : 0, 21, tr(TR_CC_OFF));
                        for (ai = 0; ai < 4; ai++) {
                            wchar_t t[32];
                            swprintf(t, 32, tr(TR_AR_MIN_FMT), rs[ai]);
                            MenuAdd(ri, cur == rs[ai] ? MF_CHECKED : 0, 22 + ai, t);
                        }
                        MenuAddPopup(m, ri, tr(TR_M_REFRESH_INT), 0);
                    }
                    /* 分类：归入某个分类 / 移回“全部” */
                    if (g_tabCount > 0) {
                        HMENU tm = CreatePopupMenu();
                        int ti, curTi = TabIndexByHash(0, PodTabOfIdx(pod));
                        for (ti = 0; ti < g_tabCount; ti++)
                            MenuAdd(tm, curTi == ti + 1 ? MF_CHECKED : 0, 231 + ti,
                                    g_tabs[ti].name);
                        MenuAddPopup(m, tm, tr(TR_TAB_MOVE_TO), 0);
                    }
                    MenuAddSep(m);
                    /* 横线以下：上传与删除这类会改动数据的操作 */
                    MenuAdd(m,
                        (g_pods[pod].feedUrl && LbWlHas(g_lbWlPod, g_lbWlPodN,
                            LastEpHash(g_pods[pod].feedUrl))) ? MF_CHECKED : 0,
                        204, tr(TR_LB_WL_ON));
                    MenuAdd(m, 0, 2, tr(TR_CTX_DELETE_POD));
                    MenuAdd(m, 0, 3, tr(TR_CTX_DEL_POD_CACHE));
                } else {
                    int cacheN = g_cachePod.epCount;
                    MenuAdd(m, cacheN ? 0 : MF_GRAYED, 4, tr(TR_CTX_DEL_ALL_CACHE));
                    MenuAdd(m, 0, 5, tr(TR_CTX_OPEN_FOLDER));
                }
            }
            cmd = PopupMenu(m, hwnd, pt);
            DestroyMenu(m);
            if (!isCacheRow) {
                if (cmd == 7) DeleteSelectedPodcasts();
                else if (cmd == 8) RefreshSelectedPodcasts();
                else if (cmd == 1) RefreshSinglePodcast(pod);
                else if (cmd == 2) RemovePodcast(pod);
                else if (cmd == 3) {
                    /* 多选时这一项就是批量删除 */
                    if ((int)SendMessageW(g_listPod, LB_GETSELCOUNT, 0, 0) > 1)
                        DeleteSelectedPodcastCaches();
                    else
                        DeletePodcastCache(pod);
                }
                else if (cmd >= 20 && cmd <= 25) {
                    /* 每播客刷新间隔：-1 跟随全局 / 0 关 / >0 分钟 */
                    static const int vals[] = { -1, 0, 30, 60, 120, 360 };
                    int nm = vals[cmd - 20];
                    g_pods[pod].refreshMin = nm;
                    g_pods[pod].lastRefreshMin = (int)(time(NULL) / 60);
                    if (g_pods[pod].feedUrl)
                        PodRefreshSet(LastEpHash(g_pods[pod].feedUrl), nm);
                    ArmAutoRefreshTimer();
                } else if (cmd == 6) {
                    wchar_t *fu = U8ToW(g_pods[pod].feedUrl);
                    if (fu) {
                        if (CopyToClipboardW(fu)) SetStatusTemp(tr(TR_CLIP_OK));
                        else SetStatusTemp(tr(TR_CLIP_FAIL));
                        free(fu);
                    }
                } else if (cmd >= 231 && cmd < 231 + g_tabCount) {
                    /* 归类：231+i=第 i 个分类。
                     * 再点一次“它已经在这个分类里”的那一项 = 移出该分类 */
                    unsigned int th = g_tabs[cmd - 231].hash;
                    int ids[MAX_PODCASTS];
                    int n = 0, k, moved = 0, allIn = 1;
                    int cnt2 = (int)SendMessageW(g_listPod, LB_GETSELCOUNT, 0, 0);
                    if (cnt2 > 1) {
                        n = cnt2 < MAX_PODCASTS ? cnt2 : MAX_PODCASTS;
                        SendMessageW(g_listPod, LB_GETSELITEMS, n, (LPARAM)ids);
                    } else {
                        ids[0] = (int)SendMessageW(g_listPod, LB_GETCURSEL, 0, 0);
                        n = 1;
                    }
                    for (k = 0; k < n; k++) {
                        int q = PodIdxOfRow(ids[k]);
                        if (q < 0) continue;
                        if (PodTabOfIdx(q) != th) allIn = 0;
                    }
                    if (th && n > 0 && allIn) th = 0;   /* 再点当前分类 = 移出 */
                    moved = TabAssignRows(0, ids, n, th);
                    if (moved > 0) {
                        RefillPodsKeepSel();
                        InvalidateRect(g_listPod, NULL, TRUE);
                        if (th) {
                            wchar_t msg[128];
                            swprintf(msg, 128, tr(TR_TAB_MOVED_FMT), moved,
                                     g_tabs[cmd - 231].name);
                            SetStatusTemp(msg);
                        } else SetStatusTemp(tr(TR_TAB_UNMOVED));
                    }
                } else if (cmd == 204 || cmd == 205) {
                    int on = (cmd == 204), k;
                    int cnt2 = (int)SendMessageW(g_listPod, LB_GETSELCOUNT, 0, 0);
                    if (cnt2 > 1) {
                        int *idx = (int*)malloc(cnt2 * sizeof(int));
                        if (idx) {
                            SendMessageW(g_listPod, LB_GETSELITEMS, cnt2, (LPARAM)idx);
                            for (k = 0; k < cnt2; k++) {
                                int q = PodIdxOfRow(idx[k]);
                                if (q >= 0 && g_pods[q].feedUrl)
                                    LbWlSet(&g_lbWlPod, &g_lbWlPodN, &g_lbWlPodCap,
                                            LastEpHash(g_pods[q].feedUrl), on);
                            }
                            free(idx);
                        }
                    } else if (g_pods[pod].feedUrl) {
                        unsigned int h = LastEpHash(g_pods[pod].feedUrl);
                        LbWlSet(&g_lbWlPod, &g_lbWlPodN, &g_lbWlPodCap, h,
                                !LbWlHas(g_lbWlPod, g_lbWlPodN, h));   /* 单选：切换 */
                    }
                    InvalidateRect(g_listPod, NULL, TRUE);   /* 立刻刷新右下角小蓝点 */
                }
            } else {
                if (cmd == 4) ShowCleanCacheDialog(2, CL_AUDIO | CL_SUB | CL_CHAP);
                else if (cmd == 5) OpenCacheSubFolder(L"podcasts");
            }
            }
        } else if (src == g_listEp) {
            if (g_activeTab == 1) {
                /* 电台页的剧集区：录音列表给右键菜单（播放/删录音/定位），
                 * 曲目历史没有文件操作，不给菜单 */
                LVHITTESTINFO rh;
                LVITEMW gi;
                HMENU m;
                int cmd, row, ri;
                if (g_radioSel != g_radioCount || g_recCount <= 0) break;
                ZeroMemory(&rh, sizeof(rh));
                rh.pt = pt;
                ScreenToClient(g_listEp, &rh.pt);
                row = (int)SendMessageW(g_listEp, LVM_HITTEST, 0, (LPARAM)&rh);
                if (row < 0) break;
                ZeroMemory(&gi, sizeof(gi));
                gi.mask = LVIF_PARAM;
                gi.iItem = row;
                if (!SendMessageW(g_listEp, LVM_GETITEMW, 0, (LPARAM)&gi)) break;
                ri = (int)gi.lParam;
                if (ri < 0 || ri >= g_recCount) break;
                {
                    int playing = g_playState != 0 && g_nowPath[0] &&
                                  wcscmp(g_nowPath, g_recs[ri].path) == 0;
                    m = CreatePopupMenu();
                    MenuAdd(m, 0, 220,
                            (playing && g_playState == 1) ? tr(TR_TB_PAUSE) : tr(TR_TB_PLAY));
                    MenuAddSep(m);
                    MenuAdd(m, 0, 223, tr(TR_CTX_COPY_CACHE_LINK));
                    MenuAddSep(m);
                    MenuAdd(m, 0, 221, tr(TR_CTX_DEL_EP_CACHE));
                    MenuAdd(m, 0, 222, tr(TR_CTX_REVEAL));
                    cmd = PopupMenu(m, hwnd, pt);
                    DestroyMenu(m);
                    if (cmd == 220) {
                        if (playing && g_playState) PauseResume();
                        else PlayRecording(ri);
                    } else if (cmd == 221) {
                        wchar_t t[600];
                        swprintf(t, 600, tr(TR_REC_DEL_ASK_FMT), g_recs[ri].name);
                        if (MessageBoxTh(hwnd, t, L"LiteTune",
                                         MB_YESNO | MB_ICONWARNING) == IDYES) {
                            int ok = DeleteRecordingFile(ri);
                            g_recSel = -1;
                            if (g_recCount <= 1)   /* 删掉最后一条：回到台列表 */
                                g_radioSel = (g_radioCount > 0) ? 0 : -1;
                            FillRadioList();
                            if (ok) {
                                wchar_t s2[96];
                                swprintf(s2, 96, tr(TR_REC_DEL_DONE_FMT), 1);
                                SetStatusTemp(s2);
                            }
                        }
                    } else if (cmd == 222) {
                        RevealInExplorer(g_recs[ri].path);
                    } else if (cmd == 223) {
                        CopyToClipboardW(g_recs[ri].path);
                    }
                }
                break;
            }
            /* 剧集列表右键：单选按行操作；多选提供批量收藏/取消收藏/批量下载/批量删缓存 */
            LVHITTESTINFO hti;
            HMENU m;
            int cmd, row, ep, cached = 0, selCount, nFav = 0, nUnfav = 0,
                nUncached = 0, nCached = 0;
            Episode *e = NULL;
            Podcast *vp = (g_curPod == g_podCount) ? &g_cachePod :
                (g_curPod >= 0 && g_curPod < g_podCount ? &g_pods[g_curPod] : NULL);
            unsigned int fh = 0;   /* 所属播客收藏哈希（菜单/命令同一作用域） */
            ZeroMemory(&hti, sizeof(hti));
            hti.pt = pt;
            ScreenToClient(g_listEp, &hti.pt);
            row = (int)SendMessageW(g_listEp, LVM_HITTEST, 0, (LPARAM)&hti);
            ep = EpIdxOfRow(row);   /* 列表行号 → 剧集下标 */
            if (ep < 0 || g_curPod < 0 || g_curPod > g_podCount) break;
            if (g_curPod == g_podCount) {
                if (ep >= g_cachePod.epCount) break;
                e = &g_cachePod.eps[ep];
            } else {
                if (ep >= g_pods[g_curPod].epCount) break;
                e = &g_pods[g_curPod].eps[ep];
                if (vp->feedUrl) fh = LastEpHash(vp->feedUrl);
            }
            if (!e || !e->url) break;
            cached = e->localFile || EpisodeIsCached(e);
            m = CreatePopupMenu();
            selCount = (int)SendMessageW(g_listEp, LVM_GETSELECTEDCOUNT, 0, 0);
            if (selCount > 1 && row >= 0 &&
                (SendMessageW(g_listEp, LVM_GETITEMSTATE, row, LVIS_SELECTED) & LVIS_SELECTED)) {
                /* 多选：按选中项里实际存在的类别给出批量项（收藏/取消收藏可同时出现） */
                int r = -1, added = 0;
                while ((r = (int)SendMessageW(g_listEp, LVM_GETNEXTITEM,
                                              (WPARAM)r, LVNI_SELECTED)) >= 0) {
                    int i = EpIdxOfRow(r);
                    if (i < 0 || i >= vp->epCount) continue;
                    if (fh && FavHas(fh, vp->eps[i].url)) nFav++;
                    else nUnfav++;
                    if (vp->eps[i].localFile || EpisodeIsCached(&vp->eps[i])) nCached++;
                    else nUncached++;
                }
                if (!g_viewCached) {
                    wchar_t t[64];
                    if (nUnfav > 0) {
                        swprintf(t, 64, tr(TR_CTX_FAV_N_FMT), nUnfav);
                        MenuAdd(m, 0, 7, t); added = 1;
                    }
                    if (nFav > 0) {
                        swprintf(t, 64, tr(TR_CTX_UNFAV_N_FMT), nFav);
                        MenuAdd(m, 0, 8, t); added = 1;
                    }
                    /* 下载和删除缓存同属"文件操作"组，放分隔线下面 */
                    if (nUncached > 0) {
                        if (added) MenuAddSep(m);
                        swprintf(t, 64, tr(TR_CTX_DL_N_FMT), nUncached);
                        MenuAdd(m, 0, 6, t); added = 2;
                    }
                }
                /* 删除选中缓存：已缓存视图里同样可用（那里的条目全是本地文件） */
                if (nCached > 0) {
                    wchar_t t[64];
                    if (added == 1) MenuAddSep(m);   /* 上面只有收藏组时才补分隔线 */
                    swprintf(t, 64, tr(TR_CTX_DELCACHE_N_FMT), nCached);
                    MenuAdd(m, 0, 10, t);
                }
            } else {
                /* 单选：播放 | 收藏/复制 | 删除/下载/定位 */
                MenuAdd(m, 0, 9,
                    tr(EpisodeRowPlaying(ep) && g_playState == 1 ? TR_TB_PAUSE : TR_TB_PLAY));
                MenuAddSep(m);
                if (vp && vp->feedUrl && !g_viewCached)
                    MenuAdd(m, 0, 4, FavHas(fh, e->url) ? tr(TR_CTX_UNFAV) : tr(TR_CTX_FAV));
                MenuAdd(m, 0, 3, tr(TR_CTX_COPY_EP_URL));
                if (!e->localFile) MenuAdd(m, 0, 12, tr(TR_CTX_IMPORT_SUB));
                MenuAddSep(m);
                if (cached) MenuAdd(m, 0, 2, tr(TR_CTX_DEL_EP_CACHE));
                else        MenuAdd(m, 0, 1, tr(TR_CTX_DOWNLOAD));
                if (cached) MenuAdd(m, 0, 5, tr(TR_CTX_REVEAL));
            }
            cmd = PopupMenu(m, hwnd, pt);
            DestroyMenu(m);
            if (cmd == 9) {
                if (EpisodeRowPlaying(ep) && g_playState) PauseResume();
                else PlayEpisodeFromList(row);
            }
            else if (cmd == 1) DownloadSingleEpisode(g_curPod, ep);
            else if (cmd == 2) DeleteEpisodeCache(g_curPod, ep);
            else if (cmd == 5) {
                wchar_t path[MAX_PATH];
                /* 缓存视图里 url 本身就是本地文件路径 */
                if (e->localFile) wcscpy(path, e->url);
                else CachePathFor(e->url, path, MAX_PATH);
                RevealInExplorer(path);
            }
            else if (cmd == 3) {
                if (CopyToClipboardW(e->url)) SetStatusTemp(tr(TR_CLIP_OK));
                else SetStatusTemp(tr(TR_CLIP_FAIL));
            }
            else if (cmd == 12) ImportSubtitle(g_curPod, ep);
            else if (cmd == 6) StartBatchCache();
            else if (cmd == 10 && vp) {
                /* 批量删除缓存：先快照选中行再逐集删，最后统一刷新一次 */
                int list[256], n = 0, done = 0, r = -1, k;
                wchar_t t[64];
                while ((r = (int)SendMessageW(g_listEp, LVM_GETNEXTITEM,
                                              (WPARAM)r, LVNI_SELECTED)) >= 0) {
                    int i = EpIdxOfRow(r);
                    if (i >= 0 && i < vp->epCount && vp->eps[i].url &&
                        n < (int)(sizeof(list) / sizeof(list[0])))
                        list[n++] = i;
                }
                for (k = 0; k < n; k++) {
                    Episode *de = &vp->eps[list[k]];
                    wchar_t path[MAX_PATH];
                    if (g_playPod == g_curPod && g_playEp == list[k])
                        PlayerStop();   /* 正在放的那集先停，否则文件被占用删不掉 */
                    if (de->localFile) {
                        if (DeleteFileW(de->url)) done++;
                    } else {
                        CachePathFor(de->url, path, MAX_PATH);
                        if (DeleteFileW(path)) done++;
                        DropEpTranscript(de);
                    }
                }
                RefreshCachedEntry();
                if (g_viewCached) SelectPodcast(g_podCount);   /* 重建离线列表 */
                else InvalidateRect(g_listEp, NULL, TRUE);
                swprintf(t, 64, tr(TR_DELCACHE_DONE_FMT), done);
                SetStatusTemp(t);
            }
            else if ((cmd == 7 || cmd == 8) && fh && vp) {
                /* 批量收藏/取消收藏：先快照选中行，再逐项写入收藏表 */
                int list[256], n = 0, k, done = 0, r = -1;
                wchar_t t[64];
                while ((r = (int)SendMessageW(g_listEp, LVM_GETNEXTITEM,
                                              (WPARAM)r, LVNI_SELECTED)) >= 0) {
                    int i = EpIdxOfRow(r);
                    if (i >= 0 && i < vp->epCount && vp->eps[i].url &&
                        n < (int)(sizeof(list) / sizeof(list[0])))
                        list[n++] = i;
                }
                for (k = 0; k < n; k++) {
                    int i = list[k];
                    if (cmd == 7) {
                        if (!FavHas(fh, vp->eps[i].url)) {
                            FavSet(fh, vp->eps[i].url, 1);
                            done++;
                        }
                    } else if (FavHas(fh, vp->eps[i].url)) {
                        FavSet(fh, vp->eps[i].url, 0);
                        done++;
                    }
                }
                swprintf(t, 64, tr(cmd == 7 ? TR_FAV_BATCH_ON_FMT : TR_FAV_BATCH_OFF_FMT), done);
                SetStatusTemp(t);
                FillEpisodeList();
                SyncScrollBar(g_vsEp);
            }
            else if (cmd == 4 && vp) {
                if (FavHas(fh, e->url)) { FavSet(fh, e->url, 0); SetStatusTemp(tr(TR_FAV_OFF)); }
                else { FavSet(fh, e->url, 1); SetStatusTemp(tr(TR_FAV_ON)); }
                if (g_favOnly) FillEpisodeList();   /* 取消收藏后该行需消失 */
                else {
                    int r2 = RowOfEpIdx(ep);
                    if (r2 >= 0) {
                        LVITEMW li;
                        ZeroMemory(&li, sizeof(li));
                        li.mask = LVIF_TEXT;
                        li.iItem = r2; li.iSubItem = 0;
                        li.pszText = (wchar_t*)EpListTitle(vp, ep);
                        SendMessageW(g_listEp, LVM_SETITEMW, 0, (LPARAM)&li);
                    }
                }
            }
        }
        return 0;
    }

    case WM_COMMAND:
        /* Tab button clicks */
        if (HIWORD(wParam) == BN_CLICKED) {
            HWND src = (HWND)lParam;
            if (src == g_btnTabPod)   { SwitchTab(0); UpdateTipText(g_btnAdd, tr(TR_TIP_ADD)); return 0; }
            if (src == g_btnTabRadio) { SwitchTab(1); UpdateTipText(g_btnAdd, tr(TR_CTX_ADD_RADIO)); return 0; }
        }
        /* 任务栏缩略图工具栏按钮（THBN_CLICKED） */
        if (HIWORD(wParam) == THBN_CLICKED) {
            int tid = LOWORD(wParam);
            if (tid == 0) PlayAdjacent(-1);                    /* 上一曲 */
            else if (tid == 1) PauseResume();                  /* 播放/暂停 */
            else if (tid == 2) PlayAdjacent(+1);               /* 下一曲 */
            else if (tid == 3) {                               /* 随机下一曲 */
                int pod = (g_playPod >= 0) ? g_playPod : g_curPod;
                int n;
                if (pod < 0) return 0;
                n = (pod == g_podCount) ? g_cachePod.epCount : g_pods[pod].epCount;
                if (n > 0) {
                    int target = rand() % n;
                    RequestPlayEpisode(pod, target);
                }
            }
            return 0;
        }
        if (LOWORD(wParam) == IDC_EDIT_FILTER && HIWORD(wParam) == EN_CHANGE) {
            GetWindowTextW(g_editFilter, g_epFilter, 128);
            if (g_activeTab == 1) FillRadioHistory(g_radioSel);   /* 电台曲目也实时过滤 */
            else FillEpisodeList();
            SyncScrollBar(g_vsEp);
            return 0;
        }
        if (HIWORD(wParam) == LBN_SELCHANGE) {
            if (LOWORD(wParam) == IDC_LIST_POD) {
                int sel;
                if (g_lbQuiet) return 0;    /* 程序式选行：忽略 */
                sel = (int)SendMessageW(g_listPod, LB_GETCURSEL, 0, 0);
                /* 多选列表点空白只会移动焦点、不发真实选中：焦点行未选中就忽略，
                 * 否则点列表尾部空白会跳到最后一个电台/播客 */
                if (sel < 0 ||
                    SendMessageW(g_listPod, LB_GETSEL, sel, 0) <= 0) return 0;
                if (g_activeTab == 1) {
                    int ridx = RadioIdxOfRow(sel);
                    if (ridx < 0) return 0;          /* 空分类提示行 */
                    if (ridx == g_radioCount) {
                        /* 录音虚拟项 */
                        g_radioSel = ridx;
                        FillRadioRecordings();
                        ShowRecSummary();
                    } else {
                        g_radioSel = ridx;
                        FillRadioHistory(ridx);
                        ShowRadioDetail(ridx);
                    }
                } else if (sel == g_podCacheRow && g_podCacheRow >= 0) {
                    /* “已缓存”虚拟行：进离线视图 */
                    SelectPodcast(g_podCount);
                } else {
                    int pod = PodIdxOfRow(sel);
                    if (pod < 0) return 0;          /* 空分类提示行 */
                    /* 用户点选 = 已看：清掉该播客的新剧集角标
                     *（程序式 LB_SETCURSEL 不触发 LBN_SELCHANGE，角标保留） */
                    if (g_pods[pod].newCount > 0 && g_pods[pod].feedUrl) {
                        SeenSet(LastEpHash(g_pods[pod].feedUrl),
                                PodMaxDateKey(&g_pods[pod]));
                        g_pods[pod].newCount = 0;
                        InvalidateRect(g_listPod, NULL, TRUE);
                        UpdateTrayBadge();
                    }
                    SelectPodcast(pod);
                }
            } else if (LOWORD(wParam) == IDC_LIST_SUB) {
                /* 点击字幕行跳转；程序式选行（g_subNoSeek）时跳过 */
                if (!g_subNoSeek) {
                    int sel = (int)SendMessageW(g_listSub, LB_GETCURSEL, 0, 0);
                    SubListSeek(sel);
                }
            }
        } else if (HIWORD(wParam) == LBN_DBLCLK) {
            /* 双击播客：播橙色（上次听到）剧集，无记录则从第 1 集开始 */
            if (LOWORD(wParam) == IDC_LIST_POD) {
                int sel = (int)SendMessageW(g_listPod, LB_GETCURSEL, 0, 0);
                /* 空白处双击同样只动焦点，不应播放焦点行 */
                if (sel < 0 ||
                    SendMessageW(g_listPod, LB_GETSEL, sel, 0) <= 0) return 0;
                if (g_activeTab == 1) {
                    int ridx = RadioIdxOfRow(sel);
                    if (ridx >= 0 && ridx < g_radioCount) PlayRadioStation(ridx);
                } else {
                    int pod = PodIdxOfRow(sel);
                    if (pod >= 0) PlayPodcastDefault(pod);
                }
            }
        } else if (HIWORD(wParam) == BN_CLICKED) {
            int id = LOWORD(wParam);
            if (id == IDC_BTN_PLAY) PauseResume();
            else if (id == IDC_BTN_PREV) PlayAdjacent(-1);
            else if (id == IDC_BTN_NEXT) PlayAdjacent(+1);
            else if (id == IDC_BTN_STOP) {
                if (g_downloading) CancelCurrentDownload();   /* 播放下载：中止 */
                CancelBatchCache();                            /* 批量队列：全部取消 */
                PlayerStop();
                SetStatus(tr(TR_STOPPED));
                if (g_subInDesc == 2) SubRefreshUI();
            }
            else if (id == IDC_BTN_MUTE) ToggleMute();
            else if (id == IDC_BTN_ADD) {
                if (g_activeTab == 1) AskSearchRadio();   /* 电台页：搜索/加电台 */
                else AskAddFeed();                     /* 播客页：加订阅 */
            }
            else if (id == IDC_BTN_PLAYMODE) CyclePlayMode();
            else if (id == IDC_BTN_DIR) OnSettingsButton();
            else if (id == IDC_BTN_SPEED) ShowSpeedMenu();
            else if (id == IDC_BTN_CACHE) {
                g_cacheOnly = !g_cacheOnly;   /* 只看已缓存；批量下载在右键菜单 */
                InvalidateRect(g_btnCache, NULL, TRUE);
                FillEpisodeList();
                SyncScrollBar(g_vsEp);
            }
            else if (id == IDC_BTN_PHONE) TogglePhoneServer();
            else if (id == IDC_BTN_FAVONLY) {
                g_favOnly = !g_favOnly;
                InvalidateRect(g_btnFavOnly, NULL, TRUE);
                FillEpisodeList();
                SyncScrollBar(g_vsEp);
            }
            else if (id == IDC_BTN_SUBVIEW || id == IDC_BTN_SUBTAB ||
                     id == IDC_BTN_CHAPTERS) {
                /* 简介 / 章节 / 字幕 三个 tab 切换 */
                int want = (id == IDC_BTN_SUBVIEW) ? 0 : (id == IDC_BTN_SUBTAB ? 1 : 2);
                if (want) g_subBarKind = want;   /* 桌面字幕跟随最近点击的 subs/chapters；简介 tab 不改变 */
                if (g_subInDesc != want) {
                    g_subInDesc = want;
                    LayoutControls(g_hwnd);
                    LoadSubForCurTab();   /* 切到字幕/章节 tab 时加载该集数据 */
                    SubRefreshUI();
                }
            }
            else if (id == IDC_BTN_SUBON) {
                /* 字幕开关：控制外挂窗显隐 */
                g_subEnabled = !g_subEnabled;
                SubRefreshUI();
            }
        }
        return 0;

    case WM_NOTIFY: {
        NMHDR *nm = (NMHDR*)lParam;

        /* 滑块始终自绘：亮/暗主题统一圆角造型 */
        if ((nm->idFrom == IDC_SLD_SEEK || nm->idFrom == IDC_SLD_VOL) &&
            nm->code == NM_CUSTOMDRAW) {
            LPNMCUSTOMDRAW cd = (LPNMCUSTOMDRAW)lParam;
            if (cd->dwDrawStage == CDDS_PREPAINT &&
                DrawSliderTrack(cd))
                return CDRF_SKIPDEFAULT;
            return CDRF_DODEFAULT;
        }

        if (nm->code == HDN_ITEMCLICKW) {   /* Unicode 窗口只会收到 W 版通知 */
            LPNMHEADERW hdr = (LPNMHEADERW)lParam;
            HWND hv = (HWND)SendMessageW(g_listEp, LVM_GETHEADER, 0, 0);
            if (nm->hwndFrom == hv && hdr->iItem >= 0 && hdr->iItem <= 2) {
                if (g_activeTab == 0) {
                    ChangeSort(hdr->iItem);
                } else if (hdr->iItem <= 1) {
                    /* 电台曲目：0=曲目（按名称）、1=时间；同列再点切换升降序（写入 ini） */
                    int key = (hdr->iItem == 0) ? 1 : 0;
                    if (g_radioHistSort == key) g_radioHistDir = -g_radioHistDir;
                    else { g_radioHistSort = key; g_radioHistDir = 1; }
                    FillRadioHistory(g_radioSel);
                    SaveConfig();
                }
            }
        } else if (nm->idFrom == IDC_LIST_EP && g_activeTab == 1) {
            /* 电台曲目列表：选中时把完整时间 + 曲目名显示到右侧简介 */
            if (nm->code == LVN_ITEMCHANGED) {
                LPNMLISTVIEW lv = (LPNMLISTVIEW)lParam;
                if ((lv->uNewState & LVIS_SELECTED) && lv->iItem >= 0) {
                    LVITEMW li;
                    ZeroMemory(&li, sizeof(li));
                    li.mask = LVIF_PARAM;
                    li.iItem = lv->iItem;
                    if (SendMessageW(g_listEp, LVM_GETITEMW, 0, (LPARAM)&li)) {
                        int histIdx = (int)(INT_PTR)li.lParam;
                        if (g_radioSel >= 0 && g_radioSel < g_radioCount &&
                            histIdx >= 0 && histIdx < g_radios[g_radioSel].histCount) {
                            const wchar_t *line = g_radios[g_radioSel].hist[histIdx];
                            const wchar_t *tab = wcschr(line, L'\t');
                            long long sec = _wtoi64(line);
                            g_radioSelTrackValid = 1;
                            FormatRadioHistFullTime(sec, g_radioSelTrackTime, 64);
                            if (tab) { wcsncpy(g_radioSelTrack, tab + 1, 599); g_radioSelTrack[599] = 0; }
                            else     { wcsncpy(g_radioSelTrack, line, 599);     g_radioSelTrack[599] = 0; }
                            ShowRadioDetail(g_radioSel);
                        }
                    }
                }
            } else if (nm->code == NM_DBLCLK) {
                /* 录音虚拟项：双击录音行直接播放 */
                if (g_radioSel == g_radioCount) {
                    int row = (int)SendMessageW(g_listEp, LVM_GETNEXTITEM,
                                                (WPARAM)-1, LVNI_SELECTED);
                    LVITEMW li;
                    ZeroMemory(&li, sizeof(li));
                    li.mask = LVIF_PARAM;
                    li.iItem = row;
                    if (row >= 0 &&
                        SendMessageW(g_listEp, LVM_GETITEMW, 0, (LPARAM)&li))
                        PlayRecording((int)(INT_PTR)li.lParam);
                }
            }
        } else if (nm->idFrom == IDC_LIST_EP && g_activeTab == 0) {
            if (nm->code == LVN_ITEMCHANGED) {
                LPNMLISTVIEW lv = (LPNMLISTVIEW)lParam;
                if ((lv->uNewState & LVIS_SELECTED) && lv->iItem >= 0)
                    SelectEpisode(EpIdxOfRow(lv->iItem));
            } else if (nm->code == NM_DBLCLK) {
                int sel = (int)SendMessageW(g_listEp, LVM_GETNEXTITEM,
                                            (WPARAM)-1, LVNI_SELECTED);
                if (sel >= 0) PlayEpisodeFromList(sel);
            } else if (nm->code == NM_CUSTOMDRAW) {
                /* 正在播放 → 绿；已缓存（非播放）→ 黄 */
                LPNMLVCUSTOMDRAW cd = (LPNMLVCUSTOMDRAW)lParam;
                if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) {
                    return CDRF_NOTIFYITEMDRAW;   /* 必须，否则收不到 ITEMPREPAINT */
                } else if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                    int row = (int)cd->nmcd.dwItemSpec;   /* 列表行号 */
                    int ep  = EpIdxOfRow(row);            /* 剧集下标 */
                    Podcast *p = ActivePodcast();
                    /* 正在播放目标（下载准备中/播放中/暂停中均算）标绿。
                     * 用独立的 g_playEp，用户点选其他行不会让绿色乱跑；
                     * g_playPod 在 PlayerStop 或播放失败时清空。 */
                    int playing = EpisodeRowPlaying(ep);
                    int cached = 0;
                    int queued = 0;
                    int lastmark = 0;
                    int sel = (ListView_GetItemState(g_listEp, row, LVIS_SELECTED)
                               & LVIS_SELECTED) != 0;
                    if (p && ep >= 0 && ep < p->epCount) {
                        cached = p->eps[ep].localFile || EpisodeIsCached(&p->eps[ep]);
                        /* 批量下载队列中尚未完成的剧集标蓝，下完即转黄 */
                        if (!cached && !playing) queued = EpisodeBatchQueued(ep);
                    }
                    /* “上次听到哪”标记：该集 == 此播客记录的最近播放集（橙）。
                     * 播放中绿色优先；缓存黄次之（标记是更强的“听过”信号） */
                    if (p && ep >= 0 && ep < p->epCount && !playing &&
                        g_curPod >= 0 && g_curPod < g_podCount &&
                        g_pods[g_curPod].feedUrl) {
                        LastEp *le = LastEpFind(
                            LastEpHash(g_pods[g_curPod].feedUrl));
                        if (le && le->sec > 0 && le->epUrl && p->eps[ep].url &&
                            wcscmp(p->eps[ep].url, le->epUrl) == 0)
                            lastmark = 1;
                    }
                    if (playing) {
                        FillRectColor(cd->nmcd.hdc, &cd->nmcd.rc, ThGreenBg());
                        cd->clrText = ThGreen();
                    } else {
                        if (sel)
                            FillRectColor(cd->nmcd.hdc, &cd->nmcd.rc, ThSel());
                        cd->clrText = queued
                            ? ThBlue()
                            : lastmark ? ThLastListen()
                            : cached ? ThYellow()
                            : (sel ? ThSelText() : ThText());
                    }
                    return queued ? (CDRF_NEWFONT | CDRF_NOTIFYPOSTPAINT)
                                  : CDRF_NEWFONT;
                } else if (cd->nmcd.dwDrawStage == CDDS_ITEMPOSTPAINT) {
                    /* 批量下载中的行：时长列临时让位给百分比标签 */
                    int row = (int)cd->nmcd.dwItemSpec;
                    int ep  = EpIdxOfRow(row);
                    int pct = EpisodeBatchPercent(ep);
                    RECT r;
                    wchar_t s[16];
                    if (pct < 0 || pct >= 100) return CDRF_DODEFAULT;
                    r.left = LVIR_BOUNDS;
                    r.top  = 2;   /* LVM_GETSUBITEMRECT：top=子项下标（时长列） */
                    if (!SendMessageW(g_listEp, LVM_GETSUBITEMRECT,
                                      (WPARAM)row, (LPARAM)&r))
                        return CDRF_DODEFAULT;
                    FillRectColor(cd->nmcd.hdc, &r,
                                  EpisodeRowPlaying(ep) ? ThGreenBg()
                                  : (ListView_GetItemState(g_listEp, row, LVIS_SELECTED)
                                     & LVIS_SELECTED) ? ThSel()
                                  : ThPanel());
                    swprintf(s, 16, L"%d%%", pct);
                    r.right -= 8;
                    SetBkMode(cd->nmcd.hdc, TRANSPARENT);
                    SelectObject(cd->nmcd.hdc, g_font);
                    SetTextColor(cd->nmcd.hdc, ThBlue());
                    DrawTextW(cd->nmcd.hdc, s, -1, &r,
                              DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    return CDRF_DODEFAULT;
                }
            }
        }
        return 0;
    }

    case WM_HSCROLL:
        if ((HWND)lParam == g_sldVol) {
            SetVolumeValue((int)SendMessageW(g_sldVol, TBM_GETPOS, 0, 0));
            /* 音量退出时统一保存 */
        } else if ((HWND)lParam == g_sldSeek) {
            int code = LOWORD(wParam);
            if (code == TB_THUMBTRACK || code == TB_THUMBPOSITION) {
                g_seeking = 1;
                if (g_dur100ns > 0) {
                    int pm = (int)SendMessageW(g_sldSeek, TBM_GETPOS, 0, 0);
                    ShowTimeLabel((int)(g_dur100ns / 10000000 * pm / 1000),
                                  (int)(g_dur100ns / 10000000));
                }
            } else if (code == TB_ENDTRACK) {
                /* 鼠标拖动由 SliderProc 自己收尾（松手才 seek），这里只剩
                 * 键盘/滚轮等路径：直接按当前位置定位一次 */
                PlayerSeekToFrac((int)SendMessageW(g_sldSeek, TBM_GETPOS, 0, 0));
                g_seeking = 0;
            }
        }
        return 0;

    case WM_TIMER:
        ScReapDead();   /* 回收已停止的边下边播会话（等旧泵线程退出后再释放） */
        if (wParam == 2) {
            /* 跑马灯：每次左移 2px，整条滚完后从头再来 */
            if (g_mqActive) {
                RECT sr;
                g_mqOffset += 2;
                if (g_mqOffset > g_mqTextW + 28) g_mqOffset = 0;
                StatusRowRect(&sr);
                InvalidateRect(hwnd, &sr, FALSE);
            }
            return 0;
        }
        if (wParam == 3) {
            /* 定时关机倒计时：每秒刷新标题栏，到点执行关机 */
            if (g_shutdownAt > 0) {
                if ((long long)time(NULL) >= g_shutdownAt) {
                    if (g_shutIssued) {
                        /* 宽限期结束，系统即将关机：收掉自己的倒计时 */
                        g_shutIssued = 0;
                        g_shutdownAt = 0;
                        KillTimer(hwnd, 3);
                        UpdateWindowTitle();
                    } else {
                        DoSystemShutdown();
                    }
                } else {
                    UpdateWindowTitle();
                }
            }
            return 0;
        }
        if (wParam == 4) {
            /* 临时状态提示到期：恢复“正在播放：…”等持久内容 */
            RestoreBaseStatus();
            return 0;
        }
        if (wParam == 5) {
            DescTabHoverTick(hwnd);
            UpdateLocateButton();
            return 0;
        }
        if (wParam == PRIME_TIMER) {
            PrimeTick();   /* 边下边播：首块数据就绪即开播，不阻塞 UI */
            return 0;
        }
        if (wParam == CHIP_DRAG_TIMER) {
            ChipDragTick();   /* 拖 chip 到边缘时继续滚 */
            return 0;
        }
        if (wParam == 6) {
            /* 自动刷新心跳：播放/下载/批量/加载中跳过，下个周期自然重试 */
            int nowMin, i;
            if (g_playState != 0 || g_downloading || g_batchActive || g_feedsLoading)
                return 0;
            nowMin = (int)(time(NULL) / 60);
            if (g_autoRefreshMin > 0) {
                if (g_lastAutoRefreshMin == 0) g_lastAutoRefreshMin = nowMin;
                else if (nowMin - g_lastAutoRefreshMin >= g_autoRefreshMin) {
                    g_lastAutoRefreshMin = nowMin;
                    ReloadFeeds(1);
                    return 0;
                }
            }
            for (i = 0; i < g_podCount; i++) {
                Podcast *p = &g_pods[i];
                if (p->refreshMin <= 0 || !p->feedUrl) continue;
                if (p->lastRefreshMin == 0) { p->lastRefreshMin = nowMin; continue; }
                if (nowMin - p->lastRefreshMin >= p->refreshMin) {
                    p->lastRefreshMin = nowMin;
                    EnqueueRefreshUrl(p->feedUrl);   /* 静默入队，不打断播放 */
                }
            }
            return 0;
        }
        if (wParam == 7) {
            /* 悬停浮窗：光标同时离开图标与浮窗后收起。
             * 两块矩形各外扩 10px：浮窗与图标间有 6px 空隙，慢速移动时
             * 不至于在缝隙里被判为离开而提前消失 */
            POINT p;
            RECT ir, fr;
            GetCursorPos(&p);
            TrayIconRect(hwnd, &ir);
            if (g_fly && IsWindowVisible(g_fly)) GetWindowRect(g_fly, &fr);
            else SetRectEmpty(&fr);
            InflateRect(&ir, 10, 10);
            InflateRect(&fr, 10, 10);
            if (!PtInRect(&ir, p) && !PtInRect(&fr, p)) {
                if (g_fly) ShowWindow(g_fly, SW_HIDE);
                FlyTipShow(g_fly, -1);
                KillTimer(hwnd, 7);
            }
            return 0;
        }
        /* 滚动条跟随内容/滚动实时刷新（自绘条是唯一滚动条） */
        SyncScrollBar(g_vsPod);
        SyncScrollBar(g_vsEp);
        SyncScrollBar(g_hsEp);
        /* 简介区关闭时不要再同步它的滚条：SyncScrollBar 会按内容重新
         * ShowWindow，把已隐藏的条弹回旧位置，看起来像一条残留 */
        SyncDescScrollBar();
        /* 音量条电平：取走音频线程写的峰值，回落时每 100ms 衰减 1/4，
         * 只在显示值变化时重绘，静音/暂停后自然归零 */
        {
            int pk = (int)InterlockedExchange(&g_pcmPeak, 0);
            if (pk > g_meterLevel) g_meterLevel = pk;
            else g_meterLevel = g_meterLevel * 3 / 4;
            if (g_meterLevel < 2) g_meterLevel = 0;
            if (g_meterLevel != g_meterShown) {
                g_meterShown = g_meterLevel;
                if (g_sldVol) InvalidateRect(g_sldVol, NULL, FALSE);
            }
        }
        if (g_playState == 1 && !g_seeking && g_pbHasPlayer) {
            long long pos = PlayerGet100ns(0);
            long long dur = PlayerGet100ns(1);
            if (dur > 0) g_dur100ns = dur;
            /* 电台：刷新缓冲余量；进度条此时是缓冲槽，不是时间线 */
            if (g_radioPlayIdx >= 0) {
                int bms = PbGetBufferedMs((PbPlayer*)g_pbPlayer);
                if (bms != g_bufMs) {
                    g_bufMs = bms;
                    InvalidateRect(g_sldSeek, NULL, FALSE);
                }
            }
            LbTick();   /* ListenBrainz：累计真实播放时长，达标后上传 */
            if (g_sc && g_dur100ns <= 0) {
                int dm = ScProbeDuration(g_sc);
                if (dm > 0) {
                    g_dur100ns = (long long)dm * 10000LL;
                    g_durSec = dm / 1000;
                    if (g_pbPlayer) PbSetDurMs((PbPlayer*)g_pbPlayer, dm);
                }
            }
            if (pos >= 0) {
                g_posSec = (int)(pos / 10000000);              /* 供手机 /status 读 */
                g_durSec = g_dur100ns > 0 ? (int)(g_dur100ns / 10000000) : 0;
                /* 每播客“上次听到哪”：随播放实时刷新内存，退出/崩溃都不丢太多 */
                if (g_playPod >= 0 && g_playPod < g_podCount &&
                    g_pods[g_playPod].feedUrl && g_playUrl)
                    LastEpSet(LastEpHash(g_pods[g_playPod].feedUrl), g_playUrl,
                              pos / 10000000);
                ShowTimeLabel(g_posSec, g_durSec);
                if (g_dur100ns > 0) {
                    SendMessageW(g_sldSeek, TBM_SETPOS, TRUE,
                        (LPARAM)(pos * 1000 / g_dur100ns));
                }
                /* 字幕联动：按当前秒数定位高亮条目 */
                if (g_subCueCount > 0)
                    SubTick((double)pos / 10000000.0);
            }
        }
        /* 电台暂停：引擎仍在攒缓冲到容量上限，缓冲槽与余量秒数继续刷新 */
        if (g_playState == 2 && g_radioPlayIdx >= 0 && g_pbHasPlayer) {
            int bms = PbGetBufferedMs((PbPlayer*)g_pbPlayer);
            if (bms != g_bufMs) {
                g_bufMs = bms;
                InvalidateRect(g_sldSeek, NULL, FALSE);
                ShowTimeLabel(g_posSec, 0);
            }
        }
        return 0;

    case WM_APP_LB_RESULT: {   /* ListenBrainz 上传失败，把 HTTP 状态码亮出来 */
        wchar_t t[96];
        swprintf(t, 96, tr(TR_LB_FAIL_FMT), (int)wParam);
        SetStatusTemp(t);
        return 0;
    }

    /* 手机遥控：±15 秒快退/快进 */
    case WM_APP_REMOTE_SEEK: {
        long long cur, t;
        if (!g_pbHasPlayer || g_dur100ns <= 0) return 0;
        cur = PlayerGet100ns(0);
        if (cur < 0) return 0;
        t = cur + (wParam ? 15LL : -15LL) * 10000000LL;
        if (t < 0) t = 0;
        if (t > g_dur100ns) t = g_dur100ns;
        PbSeekMs((PbPlayer*)g_pbPlayer, t / 10000);
        return 0;
    }
    /* 手机遥控：定时关机（wParam=分钟数，0=取消） */
    case WM_APP_REMOTE_SHUT:
        SetShutdownTimer((int)wParam);
        return 0;

    /* 手机遥控：进度条拖动定位（wParam=千分比 0..1000） */
    case WM_APP_REMOTE_POS:
        PlayerSeekToFrac((int)wParam);
        return 0;

    /* 手机遥控：音量（wParam=0..100），与音量滑块同一套行为 */
    case WM_APP_REMOTE_VOL:
        SetVolumeValue((int)wParam);
        return 0;

    /* 手机遥控：点选剧集播放（wParam=pod，lParam=ep；pod==g_podCount 为缓存视图） */
    case WM_APP_REMOTE_PLAYEP:
        if ((int)wParam == g_podCount || ((int)wParam >= 0 && (int)wParam < g_podCount))
            RequestPlayEpisode((int)wParam, (int)lParam);
        return 0;

    /* 手机遥控：选台播放（wParam=电台下标） */
    case WM_APP_REMOTE_PLAYRADIO:
        if ((int)wParam >= 0 && (int)wParam < g_radioCount)
            PlayRadioStation((int)wParam);
        return 0;

    /* 手机遥控：播放模式循环切换（复用按钮同款逻辑，含 tooltip 同步） */
    case WM_APP_REMOTE_MODE:
        CyclePlayMode();
        return 0;

    /* 手机遥控：倍速（wParam=百分之一，50..300） */
    case WM_APP_REMOTE_SPEED:
        SetSpeed((int)wParam);
        return 0;

    /* 批量缓存：当前这一集的下载百分比（批量线程 HttpFetch 直接 Post 上来）。
     * head 在取件时已 +1，即当前正在下载的序号；取消/完成后到达的滞留消息直接丢弃 */
    case WM_APP_BATCH_PROGRESS: {
        BatchCache *bc = g_batch;
        if (bc && g_batchActive) {
            wchar_t st[128];
            int head, cnt, len, changed = 0, pct = (int)wParam;
            EnterCriticalSection(&bc->cs);
            head = bc->head; cnt = bc->count;
            if (bc->pct && bc->cur >= 0 && bc->cur < bc->count) {
                changed = (bc->pct[bc->cur] != pct);
                bc->pct[bc->cur] = pct;   /* 列表行百分比 */
            }
            LeaveCriticalSection(&bc->cs);
            len = swprintf(st, 128, tr(TR_BATCH_PROGRESS_FMT), head, cnt);
            swprintf(st + len, 128 - len, L" %d%%", pct);
            SetBatchProgress(st);
            if (changed) InvalidateRect(g_listEp, NULL, FALSE);
        }
        return 0;
    }

    /* 批量缓存：每集下完通知 UI。队列自然耗尽时线程转休眠（结构保留供追加），
     * 此时像旧版 FINISH 一样恢复 base 并显示完成统计 */
    case WM_APP_BATCH_DONE: {
        BatchCache *bc = g_batch;
        if (bc) {
            wchar_t st[128];
            int head, cnt, okc, cap, doneN;
            EnterCriticalSection(&bc->cs);
            head = bc->head; cnt = bc->count;
            doneN = bc->doneCount; okc = bc->okCount; cap = bc->truncated;
            LeaveCriticalSection(&bc->cs);
            InvalidateRect(g_listEp, NULL, TRUE);   /* 完成项变黄/队列项保持蓝 */
            /* doneCount 而不是 head：head 在取件时就 +1，最后一集还在下载时
             * head 已等于 count，会让进度提前显示“全部完成” */
            if (g_batchActive && doneN >= cnt) {
                g_batchActive = 0;
                CacheRenameKnownAll();   /* 整批下完：旧哈希名统一换成可读名 */
                SetStatus(g_batchSavedBase);
                if (cap) swprintf(st, 128, tr(TR_BATCH_DONE_CAP), okc, cnt);
                else     swprintf(st, 128, tr(TR_BATCH_DONE_FMT), okc, cnt);
                SetStatusTemp(st);
            } else if (g_batchActive) {
                swprintf(st, 128, tr(TR_BATCH_PROGRESS_FMT), head, cnt);
                SetBatchProgress(st);
            }
        }
        return 0;
    }

    /* 批量缓存被取消：工作线程退出后发来此消息，同步回收并提示。
     * 自然下完不会到这里（线程转休眠，完成统计在 BATCH_DONE 里处理） */
    case WM_APP_BATCH_FINISH: {
        (void)wParam; (void)lParam;
        BatchReleaseAfterFinish();
        CacheRenameKnownAll();   /* 已下完的部分也换成可读名 */
        g_batchActive = 0;
        SetStatus(g_batchSavedBase);
        SetStatusTemp(tr(TR_BATCH_CANCELLED));
        InvalidateRect(g_listEp, NULL, TRUE);
        return 0;
    }

    case WM_APP_FEED_PROGRESS: {
        /* 加载线程只在该条订阅真需要联网时才发进度，这里直接显示；
         * 全缓存命中的启动不会收到进度，状态栏保持“就绪” */
        wchar_t st[128];
        if (wParam == 0) { SetStatus(tr(TR_LOADING_FEEDS)); return 0; }
        swprintf(st, 128, tr(TR_LOADING_PROG), (int)wParam, (int)lParam);
        SetStatus(st);
        return 0;
    }

    case WM_APP_FEED_ADDED: {
        Podcast *pod = (Podcast*)lParam;
        int incremental = (int)wParam;   /* 0=全量刷新 1=单条添加 2=原位替换 */
        char *oldUrl = NULL;             /* 自动发现前的原始网页地址（匹配老条目用） */
        if (pod && pod->srcUrl && pod->feedUrl) {
            /* 网页自动发现：订阅地址升级为真实 feed 地址（ini 退出时统一落盘）；
             * “已看”水位与“上次听到”按旧地址的哈希迁过来，无水位则视为全部已看 */
            unsigned int oh = LastEpHash(pod->srcUrl), nh = LastEpHash(pod->feedUrl);
            SeenEp *se = SeenFind(oh);
            LastEp *le = LastEpFind(oh);
            int k;
            for (k = 0; k < g_feedUrlCount; k++) {
                if (strcmp(g_feedUrls[k], pod->srcUrl) == 0) {
                    char *nu = _strdup(pod->feedUrl);
                    if (nu) { free(g_feedUrls[k]); g_feedUrls[k] = nu; }
                    break;
                }
            }
            SeenSet(nh, se ? se->seenKey : PodMaxDateKey(pod));
            SeenDrop(oh);
            if (le) { LastEpSet(nh, le->epUrl, le->sec); LastEpDrop(oh); }
            oldUrl = pod->srcUrl;        /* 接管：原位替换匹配完再 free */
            pod->srcUrl = NULL;
        }
        if (pod && incremental == 2) {
            /* 右键"刷新播客"：按 feedUrl 原位替换，列表顺序不变 */
            const char *want = oldUrl ? oldUrl : pod->feedUrl;
            int idx = -1, x;
            for (x = 0; x < g_podCount; x++)
                if (g_pods[x].feedUrl && want &&
                    strcmp(g_pods[x].feedUrl, want) == 0) { idx = x; break; }
            if (idx >= 0) {
                Podcast old = g_pods[idx];
                g_pods[idx] = *pod;      /* 接管新数据（含封面句柄） */
                FreePodcast(&old);       /* 释放旧数据 */
                free(pod);
                pod = NULL;
                UpdateNewCount(&g_pods[idx]);   /* 刷新后重算新剧集角标 */
                PodInitRefresh(&g_pods[idx]);
                UpdateTrayBadge();
                if (g_playPod == idx && g_playEp >= g_pods[idx].epCount)
                    g_playEp = -1;
                if (g_curPod == idx) SelectPodcast(idx);
                else InvalidateRect(g_listPod, NULL, TRUE);
                if (g_playPod == idx && g_playEp >= 0)
                    HighlightEpisodeRow(g_playEp);
            } else {
                incremental = 1;   /* 旧条目已被删除：按普通新增处理 */
            }
        }
        if (pod) {
            if (g_podCount < MAX_PODCASTS) {
                int newIdx = g_podCount;
                g_pods[g_podCount] = *pod;
                /* 单条新增（加订阅/OPML 导入）：全部视为已看，不炸角标 */
                if (incremental == 1 && pod->feedUrl)
                    SeenSet(LastEpHash(pod->feedUrl), PodMaxDateKey(pod));
                UpdateNewCount(&g_pods[newIdx]);
                PodInitRefresh(&g_pods[newIdx]);
                /* 插入到"已缓存"虚拟行之前（无虚拟行时等同末尾追加）。
                 * owner-draw 列表真正显示在 WM_DRAWITEM 里画，这里 lParam 仅作占位。
                 * 电台页的列表框装的是电台，绝不能把订阅行插进去（否则画出一排 "?"），
                 * 切回播客页时 FillPodcastsFromMemory 会按 g_pods 重建。 */
                if (g_activeTab == 0 && g_curTab == 0) {
                    SendMessageW(g_listPod, LB_INSERTSTRING, newIdx,
                        (LPARAM)(pod->loadFailed ? tr(TR_FEED_FAIL_TITLE) : (pod->title ? pod->title : L"")));
                    if (g_podCacheRow >= newIdx) g_podCacheRow++;   /* 虚拟行被顶下去 */
                }
                g_podCount++;
                if (g_activeTab == 0 && g_curTab == 0) PodViewSyncIdentity();
                if (g_activeTab == 0 && g_curTab > 0) {
                    /* 正在某个分类里加订阅：顺手归入该分类，否则它在当前视图里“消失” */
                    if (incremental == 1 && g_pods[newIdx].feedUrl)
                        TabBindSet(0, LastEpHash(g_pods[newIdx].feedUrl),
                                   g_tabs[g_curTab - 1].hash);
                    RefillPodsKeepSel();
                }
                if (g_activeTab == 0 && incremental) {
                    if (g_viewCached) {
                        /* 正在看离线列表：保持虚拟行选中，只让新播客排在前面 */
                        if (g_podCacheRow >= 0) LbSelectOne(g_listPod, g_podCacheRow);
                    } else {
                        /* 单条添加：自动选中新条目，让用户立即看到剧集 */
                        int row = RowOfPod(newIdx);
                        if (row >= 0) {
                            LbSelectOne(g_listPod, row);
                            SelectPodcast(newIdx);
                        }
                    }
                } else if (g_activeTab == 0 && g_viewCached) {
                    /* 启动时预置了“已缓存”选中：插入真实播客后选中跟随虚拟行 */
                    if (g_podCacheRow >= 0) LbSelectOne(g_listPod, g_podCacheRow);
                }
                UpdateTrayBadge();
            } else {
                FreePodcast(pod);   /* 超过上限：丢弃并释放 */
            }
            free(pod);
        }
        free(oldUrl);
        return 0;
    }

    case WM_APP_FEEDS_DONE:
        g_feedsLoading = 0;
        /* 首次整表加载完：套用上次选中的分类（配置可能比这个时机更早，
         * 放在这里保证分类与订阅都已就位） */
        if (!g_lastTabApplied) {
            g_lastTabApplied = 1;
            PodTabResolveLast();
            if (g_activeTab == 0) {
                FillPodcastsFromMemory();
                ChipEnsureVisible();
            }
        }
        RefreshCachedEntry();   /* 末尾补“已缓存”行（有本地音频时） */
        MetaCacheRenameAll();   /* 旧 feed_/hdr 哈希名换成可读名 */
        CacheRenameKnownAll();  /* 旧版边下边播留下的 <hash>.mp3 一并换成可读名 */
        /* 电台页正在放台：不要用订阅加载的状态覆盖“正在收听” */
        if (g_activeTab == 0) {
            if (g_podViewCount > 0) {
                int cursel = (int)SendMessageW(g_listPod, LB_GETCURSEL, 0, 0);
                SetStatus(tr(TR_READY));
                /* 单条添加时新条目已在 FEED_ADDED 中选中；全量刷新默认第一条。
                 * 启动时为离线预置了“已缓存”选中，订阅加载成功后切到第一条 */
                if (cursel == LB_ERR || (g_fullReload && g_viewCached)) {
                    LbSelectOne(g_listPod, 0);
                    SelectPodcast(g_podView[0]);
                }
            } else if (g_cacheRowHere && g_podCacheRow >= 0) {
                SetStatus(tr(TR_OFFLINE_HINT));
                /* 直接选中“已缓存”行，离线音频一目了然 */
                LbSelectOne(g_listPod, g_podCacheRow);
                SelectPodcast(g_podCount);
            } else {
                SetStatus(tr(TR_NO_FEEDS_HINT));
                /* 空订阅时右侧简介区也要给提示：否则首启看到的是一块空白，
                 * 只有切一次页签（SwitchTab 里的同一分支）才会补上 */
                SetWindowTextW(g_editDesc, tr(TR_NO_FEEDS_DESC));
            }
        }
        TryResumePlayback();   /* 启动续播：有记忆位置时自动恢复上次播放 */
        LastEpPurgeOrphans();  /* 清掉对不上现有订阅的“上次听到”记录 */
        SeenPurgeOrphans();    /* 同上：清“已看”水位的孤儿记录 */
        FavPurgeOrphans();     /* 清理已删除订阅的收藏记录 */
        PodRefreshPurgeOrphans();  /* 清理已删除订阅的刷新间隔记录 */
        /* 联网全量刷新（手动/自动）完成且窗口在托盘：有新剧集时弹气泡 */
        if (g_fullReload && lParam == 1 && !IsWindowVisible(g_hwnd)) {
            int i, total = 0;
            for (i = 0; i < g_podCount; i++) total += g_pods[i].newCount;
            if (total > 0) TrayBalloonNewEpisodes(total);
        }
        g_fullReload = 0;
        PumpRefreshQueue();    /* 单播客刷新队列：接续下一条 */
        UpdateTrayBadge();
        ArmAutoRefreshTimer(); /* 加载完成后按“是否有每播客间隔”重新武装 */
        return 0;

    case WM_APP_EP_READY: {
        EpReady *r = (EpReady*)lParam;
        if (r) {
            int k, epIdx = -1;
            /* 已被切歌/停止作废的任务：直接丢弃，不动当前状态 */
            if (r->gen != g_dlGen) {
                free(r->url);
                free(r);
                return 0;
            }
            g_curDlJob = NULL;
            g_downloading = 0;
            if (r->ok && r->url && g_playUrl && wcscmp(r->url, g_playUrl) == 0 &&
                r->pod >= 0 && r->pod < g_podCount) {
                /* 按 URL 在（可能已重排的）数组里找回当前位置 */
                for (k = 0; k < g_pods[r->pod].epCount; k++)
                    if (wcscmp(g_pods[r->pod].eps[k].url, r->url) == 0) { epIdx = k; break; }
            }
            if (epIdx >= 0 && r->cache[0]) {
                wchar_t info[128], st[512];
                long long pd = 0;
                Episode *e = &g_pods[r->pod].eps[epIdx];
                ProbeAudio(r->cache, info, 128, &pd);
                if (g_radioPlayIdx < 0) {   /* 电台播放中：别用播客格式/时长覆盖播放条 */
                    g_dur100ns = pd;
                    SetWindowTextW(g_stFormat, info);
                }
                /* 探测到时长：补进剧集列表 */
                if (pd > 0 && e->durationSec <= 0) {
                    e->durationSec = (int)(pd / 10000000);
                    int row = RowOfEpIdx(epIdx);
                    if (row >= 0) {   /* 被过滤隐藏的行不补 */
                        wchar_t dur[16];
                        LVITEMW li;
                        FmtTime(e->durationSec, dur, 16);
                        ZeroMemory(&li, sizeof(li));
                        li.iItem = row;
                        li.iSubItem = 2;
                        li.pszText = dur;
                        SendMessageW(g_listEp, LVM_SETITEMW, 0, (LPARAM)&li);
                    }
                }
                swprintf(st, 512, tr(TR_PLAYING_FMT), e->title);
                SetStatus(st);
                PlayerPlayFile(r->cache, e->title);
            } else {
                /* 下载失败或条目已消失：撤销绿色播放标记 */
                g_playPod = -1;
                g_playEp = -1;
                if (r->diskError) {
                    wchar_t dir[MAX_PATH], msg[MAX_PATH + 128];
                    CacheDir(dir, MAX_PATH);
                    swprintf(msg, MAX_PATH + 128,
                        L"缓存目录不可写，已自动回退到默认目录：\r\n%s\r\n\r\n可在设置里重新选择缓存目录。", dir);
                    SetStatus(L"缓存目录不可写，已回退默认");
                    MessageBoxTh(g_hwnd, msg, L"LiteTune", MB_OK | MB_ICONWARNING);
                } else {
                    SetStatus(r->ok ? tr(TR_AUDIO_GONE) : tr(TR_DL_FAILED));
                }
            }
            free(r->url);
            free(r);
        }
        RefreshCachedEntry();   /* 首次下载完成时让“已缓存”行出现/更新计数 */
        InvalidateRect(g_listEp, NULL, TRUE);   /* 下载完成 → 缓存标记变黄 */
        return 0;
    }

    case WM_APP_SUB_READY:
        OnSubReady((SubRaw*)lParam);
        return 0;

    case WM_APP_DL_PROGRESS: {
        wchar_t buf[64];
        if ((long)lParam != g_dlGen) return 0;   /* 旧任务进度，丢弃 */
        swprintf(buf, 64, tr(TR_DL_PROGRESS_FMT), (int)wParam);
        SetStatus(buf);
        return 0;
    }

    case WM_APP_CACHE_NOT_WRITABLE: {
        /* 批量下载线程发现缓存目录不可写（已回退但仍不行），
         * 发一次警告让用户知道 */
        wchar_t dir[MAX_PATH], msg[MAX_PATH + 128];
        CacheDir(dir, MAX_PATH);
        swprintf(msg, MAX_PATH + 128,
            L"缓存目录不可写：\r\n%s\r\n\r\n已自动回退到默认目录。\r\n可在设置里重新选择缓存目录。", dir);
        SetStatus(L"缓存目录不可写，已回退默认");
        MessageBoxTh(g_hwnd, msg, L"LiteTune", MB_OK | MB_ICONWARNING);
        return 0;
    }

    case WM_APP_PB_EVENT: {
        /* 引擎事件：只接受当前实例 + 当前代号，旧实例滞留消息直接丢弃 */
        PbEvMsg *m = (PbEvMsg*)lParam;
        if (m) {
            if (m->p == g_pbPlayer &&
                m->gen == InterlockedCompareExchange(&g_pbGen, 0, 0))
                PbHandleEvent(m->p, m->ev, m->a, m->b);
            free(m);
        }
        return 0;
    }

    case WM_APP_RADIO_NAMED: {
        /* 添加电台后的后台解析结果：按地址找回条目（下标可能因拖动/删除变化） */
        struct RadioNamed *rn = (struct RadioNamed *)lParam;
        if (!rn) return 0;
        if (rn->name[0]) {
            int i = RadioFindByUrl(rn->url);
            if (i >= 0 && g_radios[i].autoName) {
                wcsncpy(g_radios[i].name, rn->name, 127);
                g_radios[i].name[127] = 0;
                g_radios[i].autoName = 0;
                if (g_activeTab == 1) {
                    int row = RowOfRadio(i), selRow = RowOfRadio(g_radioSel);
                    if (row >= 0) {
                        SendMessageW(g_listPod, LB_DELETESTRING, (WPARAM)row, 0);
                        SendMessageW(g_listPod, LB_INSERTSTRING, (WPARAM)row, (LPARAM)g_radios[i].name);
                        if (selRow >= 0) LbSelectOne(g_listPod, selRow);
                        InvalidateRect(g_listPod, NULL, TRUE);
                    }
                    if (g_radioSel == i) ShowRadioDetail(i);
                }
            }
        }
        free(rn);
        return 0;
    }

    /* 媒体键（全局热键） */
    case WM_HOTKEY:
        if (wParam == 1) PauseResume();
        else if (wParam == 2) { PlayerStop(); SetStatus(tr(TR_STOPPED)); }
        else if (wParam == 3) PlayAdjacent(+1);
        else if (wParam == 4) PlayAdjacent(-1);
        return 0;

    /* 媒体键主通道：键盘/耳机线控大多发 APPCOMMAND 广播（RegisterHotKey
     * 只能收到直接发 VK_MEDIA_* 的键盘，所以两条通道并存互补） */
    case WM_APPCOMMAND: {
        unsigned mcmd = (unsigned)GET_APPCOMMAND_LPARAM(lParam);
        if (mcmd == APPCOMMAND_MEDIA_PLAY_PAUSE) { PauseResume(); return TRUE; }
        if (mcmd == APPCOMMAND_MEDIA_STOP) { PlayerStop(); SetStatus(tr(TR_STOPPED)); return TRUE; }
        if (mcmd == APPCOMMAND_MEDIA_NEXTTRACK) { PlayAdjacent(+1); return TRUE; }
        if (mcmd == APPCOMMAND_MEDIA_PREVIOUSTRACK) { PlayAdjacent(-1); return TRUE; }
        break;
    }

    /* 托盘图标消息：wParam=图标ID，lParam=鼠标事件。
     * 悬停：图标上方弹迷你控制浮窗；单击：主窗口显示/收进托盘；右键：播放/暂停 */
    case WM_TRAYICON:
        if (LOWORD(lParam) == WM_MOUSEMOVE) {
            /* 不管主窗口是否可见，鼠标移到托盘图标都弹浮窗 */
            if (!g_fly || !IsWindowVisible(g_fly)) {
                ShowFlyout();
                SetTimer(hwnd, 7, 150, NULL);   /* 轮询光标是否已离开 */
            }
            return 0;
        }
        if (LOWORD(lParam) == WM_LBUTTONUP) {
            DWORD now = GetTickCount();
            if (now - g_trayClickTick < 400) return 0;   /* 双击的第二击忽略 */
            g_trayClickTick = now;
            if (g_fly) ShowWindow(g_fly, SW_HIDE);
            KillTimer(hwnd, 7);
            if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
                ShowWindow(hwnd, SW_HIDE);               /* 再次单击：收进托盘 */
            } else {
                ShowWindow(hwnd, SW_RESTORE);
                SetForegroundWindow(hwnd);
            }
        } else if (LOWORD(lParam) == WM_LBUTTONDBLCLK) {
            /* 单击已切换过，双击不再重复切换，避免窗口闪一下又收起 */
        } else if (LOWORD(lParam) == WM_RBUTTONUP) {
            /* 右键直接播放/暂停；退出在浮窗最右侧的按钮上 */
            PauseResume();
        }
        return 0;

    /* 拖放回退路径：IDropTarget 注册失败时才会收到（没有悬停事件） */
    case WM_DROPFILES: {
        HDROP hd = (HDROP)wParam;
        POINT sp;
        GetCursorPos(&sp);
        DropHoverClear();
        HandleDroppedFiles(hd, -1, sp);
        DragFinish(hd);
        g_dragSub = 0;
        return 0;
    }

    /* 关闭按钮：直接退出（收进托盘走最小化按钮；托盘浮窗右侧也有退出按钮） */
    case WM_CLOSE:
        /* 还在录制就先落盘并明确告知保存位置 */
        if (RadioRecStop() && g_recPath[0])
            MessageBoxTh(hwnd, g_recPath, tr(TR_RADIO_REC_SAVED), MB_ICONINFORMATION);
        DestroyWindow(hwnd);
        return 0;

    /* 系统关机/注销：允许结束，并在结束前保存配置 */
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_ENDSESSION:
        if (wParam) { RadioRecStop(); SaveConfig(); SaveRadioHistAll(); }
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, 1);
        KillTimer(hwnd, 2);
        KillTimer(hwnd, 3);
        KillTimer(hwnd, 4);
        KillTimer(hwnd, 6);   /* 自动刷新 */
        KillTimer(hwnd, 7);   /* 托盘悬停浮窗轮询 */
        DropTargetUninstall();
        UnregisterHotKey(hwnd, 1);
        UnregisterHotKey(hwnd, 2);
        UnregisterHotKey(hwnd, 3);
        UnregisterHotKey(hwnd, 4);
        /* 托盘图标 */
        if (g_trayAdded) {
            NOTIFYICONDATAW nid;
            ZeroMemory(&nid, sizeof(nid));
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd;
            nid.uID = 1;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            g_trayAdded = 0;
        }
        if (g_trayIco) { DestroyIcon(g_trayIco); g_trayIco = NULL; }
        if (g_trayBadgeIco) { DestroyIcon(g_trayBadgeIco); g_trayBadgeIco = NULL; }
        /* 迷你控制浮窗 */
        if (g_fly) { DestroyWindow(g_fly); g_fly = NULL; }
        PhoneServerStop();   /* 手机服务随程序退出关闭 */
        /* 批量工作线程会读 urls 并 PostMessage：先取消并同步等它退出回收；
         * 播放下载线程无法等待（句柄已关闭，随进程终止），仅关闭其 HTTP */
        CancelBatchCache();
        BatchReleaseAfterFinish();
        CancelCurrentDownload();
        DeleteCriticalSection(&g_nowCs);
        /* g_dlCs 不显式删除：播放下载线程可能仍在其等待循环中，
         * 进程终止即回收，删除反而有进入已释放 CS 的崩溃风险 */
        if (!g_factoryReset) {
            SaveConfig();   /* 退出时统一写盘：排序/列宽/音量/字号/窗口尺寸/订阅顺序 */
            SaveRadioHistAll();   /* radio hist 全量写回（电台删除等场景要同步） */
        }
        {
            PbPlayer *old = (PbPlayer*)g_pbPlayer;
            g_pbPlayer = NULL;
            if (old) PbDestroy(old);   /* 引擎内部线程自行退出，进程随即终止 */
        }
        if (g_taskbar) { g_taskbar->lpVtbl->Release(g_taskbar); g_taskbar = NULL; }
        {
            int i;
            for (i = 0; i < 5; i++)
                if (g_tbIco[i]) { DestroyIcon(g_tbIco[i]); g_tbIco[i] = NULL; }
        }

        FreePodcasts();
        FreeCachePodcast();
        free(g_playUrl);
        if (g_whiteBrush) DeleteObject(g_whiteBrush);
        if (g_bgBrush) DeleteObject(g_bgBrush);
        if (g_font) DeleteObject(g_font);
        if (g_fontBold) DeleteObject(g_fontBold);
        if (g_fontSmall) DeleteObject(g_fontSmall);
        if (g_mfInited == 2) MFShutdown();
        OleUninitialize();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* 方向键快捷键是否生效：主窗口自身，或焦点在按钮/静态框等
 * 无方向键用途的控件上；列表/编辑框/滑块/滚动条保留自己的方向键 */
static BOOL FocusTakesKeys(HWND f, HWND mainWnd)
{
    wchar_t cn[40];
    if (!f) return FALSE;
    if (f == mainWnd) return TRUE;
    if (!IsChild(mainWnd, f)) return FALSE;
    cn[0] = 0;
    GetClassNameW(f, cn, 40);
    if (wcscmp(cn, L"ListBox") == 0 || wcscmp(cn, L"Edit") == 0 ||
        wcscmp(cn, L"SysListView32") == 0 ||
        wcscmp(cn, TRACKBAR_CLASSW) == 0 || wcscmp(cn, DSB_CLASS) == 0)
        return FALSE;
    return TRUE;
}

/* ================= 入口 ================= */
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, PWSTR lpCmdLine, int nCmdShow)
{
    const wchar_t *CLASS_NAME = L"LiteTuneWnd";
    WNDCLASSEXW wc;
    HWND hwnd;
    MSG msg;
    INITCOMMONCONTROLSEX icc;

    (void)hPrev; (void)lpCmdLine;

    /* DPI 不感知：交给系统做整窗位图缩放（125%/150% 下窗口整体等比放大）。
     * 本程序布局全部是 96 DPI 下的硬编码像素，而系统字体会随 DPI 光栅化放大，
     * 若声明感知（系统级/PMv2），高缩放机器上字变大、布局不变 → 文字溢出截断。
     * 位图缩放让不同缩放比例的机器显示内容完全一致（代价：高缩放屏略模糊）。
     * Win10+ 动态调用，Win7 上静默失败；与 manifest 的 dpiAware=false 保持一致，
     * 同时覆盖用户在文件属性里可能残留的高 DPI 兼容性设置。 */
    {
        typedef BOOL (WINAPI *SetDpiAwareCtxFn)(int);
        HMODULE us = GetModuleHandleW(L"user32.dll");
        if (us) {
            SetDpiAwareCtxFn p = NULL;
            *(void**)&p = (void*)GetProcAddress(us, "SetProcessDpiAwarenessContext");
            if (p) p(0xFFFFFFFF);   /* DPI_AWARENESS_CONTEXT_UNAWARE */
        }
    }

    /* 单实例：重复启动时把已运行的窗口带到前台后退出，避免双开互相干扰（配置内嵌 exe 尾部） */
    {
        HANDLE mu = CreateMutexW(NULL, FALSE, L"Local\\LiteTune_SingleInstance");
        if (mu && GetLastError() == ERROR_ALREADY_EXISTS) {
            HWND prev = FindWindowW(CLASS_NAME, NULL);
            if (prev) {
                ShowWindow(prev, SW_RESTORE);
                SetForegroundWindow(prev);
            }
            CloseHandle(mu);
            return 0;
        }
        /* 首个实例持有句柄直到进程退出，以维持单实例标志 */
    }

    /* OleInitialize 内含 CoInitializeEx(STA)：MFPlay 需要 COM，
     * 拖放注册（RegisterDragDrop）也需要 OLE 初始化。
     * Media Foundation 延迟到首次播放（EnsureMF），空闲启动不加载播放栈 */
    OleInitialize(NULL);
    InitializeCriticalSection(&g_nowCs);
    InitializeCriticalSection(&g_dlCs);
    {
        GdiplusStartupInput gsi;
        gsi.GdiplusVersion = 1;
        gsi.DebugEventCallback = NULL;
        gsi.SuppressBackgroundThread = FALSE;
        gsi.SuppressExternalCodecs = FALSE;
        GdiplusStartup(&g_gdipToken, &gsi, NULL);
    }

    icc.dwSize = sizeof(icc);
    icc.dwICC  = ICC_BAR_CLASSES | ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES;
    InitCommonControlsEx(&icc);
    srand((unsigned)GetTickCount());

    /* 建窗前读取配置：排序/列宽/音量/窗口尺寸 */
    LoadConfig();
    LoadRadioHistFile();   /* radio hist 从 cache\radio_hist.txt 恢复（非 ini） */
    if (g_skipStartup) return 0;   /* 首启弹窗被关闭：不建窗直接退出 */
    /* 自检：配置的缓存目录不存在或不可写 → 直接改为默认目录并提示一次
     * （此时主窗未建，用系统 MessageBoxW） */
    if (!EnsureCacheDirWritable()) {
        wchar_t dir[MAX_PATH], msg[MAX_PATH + 160];
        CacheDir(dir, MAX_PATH);
        if (g_lang)
            swprintf(msg, MAX_PATH + 160,
                L"The cache folder is missing or not writable. It has been reset to "
                L"the default folder:\r\n%s\r\n\r\nYou can pick another folder in Settings.", dir);
        else
            swprintf(msg, MAX_PATH + 160,
                L"缓存目录不存在或不可写，已恢复为默认目录：\r\n%s\r\n\r\n"
                L"可在设置里重新选择缓存目录。", dir);
        MessageBoxW(NULL, msg, L"LiteTune", MB_OK | MB_ICONWARNING);
    }
    ScCleanStale();   /* 上次异常退出残留的未完成缓冲：缓冲只在本次运行有效 */
    CacheMigrateSubs();   /* 旧版放在缓存根目录的字幕/章节挪进 podcasts\ */
    CacheFixNoExt();      /* 补回上一版批量下载漏掉的 .mp3 扩展名 */

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.lpszClassName = CLASS_NAME;
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    /* 程序图标：资源 1（app.ico 编译进 exe），任务栏/Alt-Tab/标题栏共用 */
    wc.hIcon         = LoadIconW(hInst, MAKEINTRESOURCEW(1));
    wc.hIconSm       = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                            GetSystemMetrics(SM_CXSMICON),
                            GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    if (g_darkMode) {
        g_bgBrush = CreateSolidBrush(ThWinBg());
        wc.hbrBackground = g_bgBrush;
    } else {
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    }
    if (!RegisterClassExW(&wc)) return 1;

    /* 注册自绘滚动条窗口类 */
    RegChildClass(DSB_CLASS, DarkScrollBarProc, NULL);

    /* 注册托盘迷你控制浮窗类 */
    RegChildClass(FLY_CLASS, FlyoutProc, CreateSolidBrush(ThFlyBg()));   /* 暗底与按钮一致 */

    /* 注册简介折叠按钮窗口类 */
    RegChildClass(DESC_TAB_CLASS, DescTabProc, NULL);

    /* 注册“定位正在播放”按钮窗口类 */
    RegChildClass(LOC_BTN_CLASS, LocBtnProc, NULL);

    /* 注册外挂字幕窗类（始终置顶、可拖动缩放，类似桌面歌词） */
    RegChildClass(SUBBAR_CLASS, SubBarProc, NULL);

    /* 注册任务栏缩略图工具栏消息（Windows 7+） */
    g_wmTaskbarBtnCreated = RegisterWindowMessageW(L"TaskbarButtonCreated");

    /* 直接用保存的外框矩形（含标题栏边框）创建窗口，不走 AdjustWindowRectEx
     * 避免不同会话边框像素差异导致每次启动窗口变大。首次无保存时 CW_USEDEFAULT */
    /* 去掉 WS_CAPTION：标题栏改由 WM_NCCALCSIZE/WM_NCPAINT 自绘；
     * WS_THICKFRAME/WS_MAXIMIZEBOX/WS_SYSMENU 保留，拖动/缩放/吸附照旧 */
    hwnd = CreateWindowExW(0, CLASS_NAME, L"LiteTune",
        (WS_OVERLAPPEDWINDOW & ~WS_CAPTION) | WS_CLIPCHILDREN,
        g_winX, g_winY,
        g_winW, g_winH,
        NULL, NULL, hInst, NULL);
    if (!hwnd) return 1;
    g_hwnd = hwnd;
    /* 拖放：优先 OLE IDropTarget（有悬停事件，能做“拖到哪一集”提示）；
     * 注册失败才回退到 DragAcceptFiles 的 WM_DROPFILES（无悬停提示） */
    if (!DropTargetInstall(hwnd))
        DragAcceptFiles(hwnd, TRUE);

    ApplyTheme();    /* 显示前应用主题（含暗色标题栏）：首帧即终态，不闪 */
    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);
    SetStatus(tr(TR_READY));   /* 初始状态文本跟随语言（静态初值固定为中文） */
    ReloadFeeds(0);   /* 启动：订阅缓存优先，已下载过就无需重新联网 */
    SubUpdateBar();   /* 字幕开关 ini 恢复为开时，立即创建/显示桌面字幕窗（可能暂时空着） */
    ArmAutoRefreshTimer();   /* 周期性自动刷新（0=关），播完空闲时才真正执行 */
    /* 离线启动时订阅可能加载很慢/失败：先立即挂上“已缓存”行，不等订阅 */
    RefreshCachedEntry();
    if (g_podCount == 0 && g_cacheRowHere && g_podCacheRow >= 0) {
        LbSelectOne(g_listPod, g_podCacheRow);
        SelectPodcast(g_podCount);
    }
    /* 恢复页签与续播：续播对象只看“最后在播的是谁”，不看退出时停在哪一页。
     * resumekind 缺省（旧配置）时退回用 radioactive / resumeurl 推断。 */
    {
        int wantRadio = (g_resumeKind == 2) ||
                        (g_resumeKind == 0 && g_radioActiveCfg);
        int wantPod = (g_resumeKind == 1) ||
                      (g_resumeKind == 0 && !g_radioActiveCfg &&
                       g_resumeUrl && g_resumeUrl[0]);
        if (wantRadio) {
            int ri = g_radioCurUrl[0] ? RadioFindByUrl(g_radioCurUrl) : -1;
            SwitchTab(1);
            UpdateTipText(g_btnAdd, tr(TR_CTX_ADD_RADIO));
            if (ri >= 0) PlayRadioStation(ri);
            else { g_radioActiveCfg = 0; g_resumeKind = 0; }   /* 电台已删：允许播客续播 */
        } else if (g_startTab == 1 && !wantPod) {
            /* 最后没在播放，只是停在电台页：恢复页面，不自动播放 */
            SwitchTab(1);
            UpdateTipText(g_btnAdd, tr(TR_CTX_ADD_RADIO));
        }
    }

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        /* ESC 退出（叉叉也是同一条退出路径，都会触发 WM_DESTROY 保存）。
         * 仅在焦点属于主窗口时生效：添加订阅弹窗打开时 ESC 只关弹窗 */
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE &&
            (msg.hwnd == hwnd || IsChild(hwnd, msg.hwnd))) {
            DestroyWindow(hwnd);
            continue;
        }
        /* 空格键暂停/恢复（仅当主窗口或其子控件有焦点时；过滤框内空格按字符输入） */
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_SPACE) {
            HWND focus = GetFocus();
            if (focus != g_editFilter && (focus == hwnd || IsChild(hwnd, focus))) {
                SendMessageW(hwnd, WM_COMMAND,
                    MAKEWPARAM(IDC_BTN_PLAY, BN_CLICKED), (LPARAM)g_btnPlay);
                continue;
            }
        }
        /* Delete：播客/电台列表里批量删除 Ctrl 多选的条目 */
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_DELETE &&
            GetFocus() == g_listPod) {
            if (g_activeTab == 1) DeleteSelectedRadios();
            else DeleteSelectedPodcasts();
            continue;
        }
        /* 方向键快捷键（焦点在主窗口或无方向键用途的控件上时生效；
         * 列表/编辑框/滑块/滚动条保留自己的方向键）：
         * ←/→ 后退/前进 15 秒，↑/↓ 上一曲/下一曲 */
        if (msg.message == WM_KEYDOWN) {
            if (FocusTakesKeys(GetFocus(), hwnd)) {
                if (msg.wParam == VK_LEFT) {
                    PostMessageW(hwnd, WM_APP_REMOTE_SEEK, 0, 0); continue;
                } else if (msg.wParam == VK_RIGHT) {
                    PostMessageW(hwnd, WM_APP_REMOTE_SEEK, 1, 0); continue;
                } else if (msg.wParam == VK_UP) {
                    PlayAdjacent(-1); continue;
                } else if (msg.wParam == VK_DOWN) {
                    PlayAdjacent(+1); continue;
                }
            }
        }
        /* tooltip 采用 TTF_SUBCLASS 自行拦截鼠标消息，无需在此转发 */
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (g_gdipToken) GdiplusShutdown(g_gdipToken);
    return (int)msg.wParam;
}

/* ================= 2.0 自建播放引擎（实现） ================= */
/*
 * LiteTune 2.0 自建播放引擎（实现）
 *
 * 线程模型：
 *   一条“泵线程”负责打开源、解复用/解码、WSOLA 变速，把 PCM 写入环形
 *   缓冲；miniaudio 音频线程从环形缓冲取数据并输出。UI 线程只改原子标志、
 *   发事件，不参与任何阻塞操作。
 *
 * 事件/状态由 PbEmit 从泵线程回调给上层；上层应只做 PostMessage。
 * PbDestroy 立即静音并异步回收：泵线程持有一份引用，退出时自行释放。
 */
#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <wchar.h>

/* ================= 可调参数 ================= */
#define PB_PREBUF_RADIO_MS 2000   /* 电台预缓冲 */
#define PB_PREBUF_FILE_MS  120    /* 本地文件预缓冲 */
#define PB_RING_RADIO_MS   5000   /* 电台环形缓冲容量 */
#define PB_RING_FILE_MS    400    /* 本地文件只需短缓冲，控制操作延迟 */
#define PB_MP3_SEEK_POINTS 2048   /* 本地 MP3 跳转索引，避免逐帧扫描 */
#define PB_MP3_CHUNK       2048   /* 每次解码请求的帧数 */
#define PB_FRAME_CAP       8192   /* 单个 ADTS 帧上限 */
#define PB_SRC_RAW         65536  /* HTTP/文件原始读缓冲 */
#define HLS_URL_MAX        1024   /* HLS 播放列表/分片地址上限 */
#define HLS_SEG_MAX        64     /* 单个播放列表里的分片上限 */
#define HLS_TEXT_MAX       (512 * 1024)

/* ================= 内部类型 ================= */
enum { PB_CODEC_MP3 = 0, PB_CODEC_AAC, PB_CODEC_OGG, PB_CODEC_FLAC, PB_CODEC_WAV,
       PB_CODEC_MP4, PB_CODEC_HLS, PB_CODEC_OTHER };
enum { SESS_END = 0, SESS_RETRY = 1, SESS_FATAL = 2 };

struct PbPlayer {
    PbEventCb cb;
    void     *user;
    PbPcmFn   pcmSink;
    void     *pcmUser;
    PbRawFn   rawSink;
    void     *rawUser;
    PbRawFn   rawRelay;   /* 手机出声直播中继（与录制 rawSink 独立，可同时用） */
    void     *rawUser2;

    /* 生命周期 */
    LONG      refs;
    HANDLE    th;
    volatile LONG stop;
    volatile LONG closed;
    PVOID     abortReq;          /* HINTERNET：UI 关闭以打断阻塞读 */

    /* 配置/命令 */
    volatile LONG paused;
    volatile LONG rate;          /* 百分之一 */
    volatile LONG curRate;       /* 泵线程已生效的倍速 */
    volatile LONG vol;
    volatile LONG mute;
    volatile LONG seekReq;
    volatile LONG seekMs;
    volatile LONG seekGen;        /* 定位代次：解码线程据此放弃过期的定位结果 */
    volatile LONG canSeek;       /* 本地且解码器支持随机定位 */
    int       isRadio;
    wchar_t  *url;
    wchar_t   hlsLast[HLS_URL_MAX];  /* HLS：已播分片地址，重连时从它之后接着播 */
    void     *sc;                 /* StreamCache*：边下边播会话（本地“增长文件”） */
    int       prebufMs;
    int       ringMs;              /* 电台环形容量毫秒，0 = 默认 */
    int       reconnectDelayMs;
    int       maxTries;

    /* 输出环形缓冲（立体声 s16） */
    CRITICAL_SECTION cs;
    short    *ring;
    int       ringCap;           /* 帧 */
    int       ringFill;
    int       ringRead, ringWrite;
    HANDLE    hData, hSpace;

    ma_device dev;
    int       devInited;
    int       devRate;
    volatile LONG prebufFrames;
    volatile LONG ready;
    volatile LONG eof;
    volatile LONG lastBufPct;

    /* 进度 */
    volatile LONG64 playedFrames;
    volatile LONG64 seekBaseFrames;
    volatile LONG posMs;
    volatile LONG durMs;

    /* 格式/元数据 */
    volatile LONG srcRate;
    volatile LONG srcCh;
    volatile LONG kbps;
    wchar_t   codec[16];
    CRITICAL_SECTION csMeta;
    wchar_t   icyTitle[256];
    wchar_t   icyName[128];
    wchar_t   icyDesc[256];
    wchar_t   icyGenre[64];
    wchar_t   icyHome[256];
};

typedef struct {
    PbPlayer *owner;
    int       isHttp;
    int       isFile;
    HANDLE    hFile;
    HINTERNET hSes, hCon, hReq;
    long long fileSize;
    long long contentBase;       /* 本地文件：解码数据在文件中的起点 */
    long long audioPos;          /* 已交付给解码器的字节数（seek 基准） */
    long long fileOff;           /* 当前文件读写指针（增长文件等待用） */
    void     *growSC;            /* StreamCache*：非空=边下边播，读不到就等 */

    /* 原始读缓冲 */
    unsigned char raw[PB_SRC_RAW];
    int rawPos, rawLen;

    /* 预读回推（格式探测） */
    unsigned char pre[64];
    int prePos, preLen;

    /* ICY 元数据 */
    DWORD metaInt;
    int   sinceMeta;
    int   metaWait;              /* 1 = 下一个字节是元数据块长度 */
    int   metaNeed;
    int   metaFill;
    unsigned char meta[4081];
} PbSrc;

/* WSOLA：固定分析帧 WS_N、合成跳 WS_O，50% 重叠 */
#define WS_N 1024
#define WS_O 512
#define WS_S 128
typedef struct {
    short    *in;
    int       inCap, inLen;
    long long bufAbs, posAbs;
    short     tail[WS_O * 2];
    int       tailValid;
    short     acc[WS_N * 2];
} Wsola;

static double        g_hann[WS_N];
static volatile LONG g_hannState;

/* ================= 前置声明 ================= */
static void PbEmit(PbPlayer *p, int ev, long long a, long long b);
static int  RingWrite(PbPlayer *p, const short *frames, int n);
static void ClearRing(PbPlayer *p);
static int  DeviceEnsure(PbPlayer *p, int rate);
static void UpdateBuffer(PbPlayer *p);
static void PbUnref(PbPlayer *p);

/* ================= 工具 ================= */
static int StartsWithNoCase(const wchar_t *s, const wchar_t *prefix)
{
    while (*prefix) {
        wchar_t a = *s++, b = *prefix++;
        if (a >= L'A' && a <= L'Z') a += 32;
        if (b >= L'A' && b <= L'Z') b += 32;
        if (a != b) return 0;
    }
    return 1;
}

static double PbCos(double x) { return cos(x); }

static void HannInit(void)
{
    int i;
    if (InterlockedCompareExchange(&g_hannState, 1, 0) == 0) {
        for (i = 0; i < WS_N; i++)
            g_hann[i] = 0.5 - 0.5 * PbCos(2.0 * 3.14159265358979323846 * i / WS_N);
        InterlockedExchange(&g_hannState, 2);
    } else {
        while (g_hannState != 2) Sleep(1);
    }
}

static void PbEmit(PbPlayer *p, int ev, long long a, long long b)
{
    if (p->cb && !p->closed) p->cb(p->user, ev, a, b);
}

static int SleepAbort(PbPlayer *p, int ms)
{
    while (ms > 0 && !p->stop) {
        int k = ms > 100 ? 100 : ms;
        Sleep(k);
        ms -= k;
    }
    return !p->stop;
}

static void ToStereo(const short *in, int frames, int ch, short *out)
{
    int i;
    if (frames <= 0) return;
    if (ch == 2) { memcpy(out, in, (size_t)frames * 2 * sizeof(short)); return; }
    if (ch == 1) {
        for (i = 0; i < frames; i++) { out[i * 2] = in[i]; out[i * 2 + 1] = in[i]; }
        return;
    }
    if (ch <= 0) { memset(out, 0, (size_t)frames * 2 * sizeof(short)); return; }
    for (i = 0; i < frames; i++) {
        out[i * 2]     = in[i * ch];
        out[i * 2 + 1] = in[i * ch + 1];
    }
}

/* ================= 环形缓冲 ================= */
static void ClearRing(PbPlayer *p)
{
    EnterCriticalSection(&p->cs);
    p->ringFill = 0;
    p->ringRead = 0;
    p->ringWrite = 0;
    LeaveCriticalSection(&p->cs);
    if (p->hSpace) SetEvent(p->hSpace);
}

static int RingWrite(PbPlayer *p, const short *frames, int n)
{
    int done = 0;
    while (done < n) {
        int chunk = 0;
        if (p->stop || !p->ring || p->ringCap <= 0) return 0;
        /* seek 会清空本次输出；先退出写入，暂停时也不能卡在满缓冲里 */
        if (p->seekReq) return 1;
        EnterCriticalSection(&p->cs);
        chunk = n - done;
        if (chunk > p->ringCap - p->ringFill) chunk = p->ringCap - p->ringFill;
        if (chunk > 0) {
            int first = p->ringCap - p->ringWrite;
            if (first > chunk) first = chunk;
            memcpy(p->ring + (size_t)p->ringWrite * 2, frames + (size_t)done * 2,
                   (size_t)first * 2 * sizeof(short));
            if (chunk > first)
                memcpy(p->ring, frames + (size_t)(done + first) * 2,
                       (size_t)(chunk - first) * 2 * sizeof(short));
            p->ringWrite = (p->ringWrite + chunk) % p->ringCap;
            p->ringFill += chunk;
        }
        LeaveCriticalSection(&p->cs);
        if (chunk > 0) { done += chunk; SetEvent(p->hData); }
        else WaitForSingleObject(p->hSpace, 50);
    }
    return 1;
}

/* ================= 音频输出 ================= */
static void PbDataCb(ma_device *dev, void *out, const void *in, ma_uint32 n)
{
    PbPlayer *p = (PbPlayer*)dev->pUserData;
    short *o = (short*)out;
    int chunk = 0;
    int i;
    (void)in;

    memset(o, 0, (size_t)n * 2 * sizeof(short));
    if (p->stop || p->closed) return;
    if (!p->ready || p->paused) return;

    EnterCriticalSection(&p->cs);
    chunk = p->ringFill;
    if (chunk > (int)n) chunk = (int)n;
    if (chunk > 0) {
        int first = p->ringCap - p->ringRead;
        if (first > chunk) first = chunk;
        memcpy(o, p->ring + (size_t)p->ringRead * 2, (size_t)first * 2 * sizeof(short));
        if (chunk > first)
            memcpy(o + (size_t)first * 2, p->ring, (size_t)(chunk - first) * 2 * sizeof(short));
        p->ringRead = (p->ringRead + chunk) % p->ringCap;
        p->ringFill -= chunk;
    }
    LeaveCriticalSection(&p->cs);

    if (chunk > 0) {
        LONG64 played;
        long long content;
        SetEvent(p->hSpace);
        if (p->pcmSink) p->pcmSink(p->pcmUser, o, chunk, 2, (int)p->srcRate);

        {
            int vol = p->mute ? 0 : (int)p->vol;
            if (vol != 100) {
                int total = chunk * 2;
                for (i = 0; i < total; i++) o[i] = (short)((int)o[i] * vol / 100);
            }
        }

        played = InterlockedExchangeAdd64(&p->playedFrames, (LONG64)chunk) + chunk;
        content = p->seekBaseFrames + played * p->curRate / 100;
        if (p->srcRate > 0)
            InterlockedExchange(&p->posMs, (LONG)(content * 1000 / p->srcRate));
    }

    if (chunk < (int)n && !p->eof && p->ready) {
        /* 缓冲耗尽：回到预缓冲，避免反复爆音 */
        InterlockedExchange(&p->ready, 0);
        InterlockedExchange(&p->lastBufPct, -1);
    }
}

static int DeviceEnsure(PbPlayer *p, int rate)
{
    ma_device_config cfg;

    if (rate < 8000 || rate > 192000) rate = 44100;
    if (p->devInited && p->devRate == rate) return 1;

    if (p->devInited) {
        ma_device_uninit(&p->dev);
        p->devInited = 0;
        ClearRing(p);
    }

    {
        int cap = rate * (p->isRadio
                          ? (p->ringMs > 0 ? p->ringMs : PB_RING_RADIO_MS)
                          : PB_RING_FILE_MS) / 1000;
        if (cap != p->ringCap) {
            short *nr = (short*)realloc(p->ring, (size_t)cap * 2 * sizeof(short));
            if (!nr) return 0;
            p->ring = nr;
            p->ringCap = cap;
            ClearRing(p);
        }
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg = ma_device_config_init(ma_device_type_playback);
    cfg.sampleRate = (ma_uint32)rate;
    cfg.playback.format = ma_format_s16;
    cfg.playback.channels = 2;
    cfg.periodSizeInMilliseconds = 40;
    cfg.dataCallback = PbDataCb;
    cfg.pUserData = p;

    if (ma_device_init(NULL, &cfg, &p->dev) != MA_SUCCESS) return 0;
    p->devInited = 1;
    p->devRate = rate;
    p->prebufFrames = (LONG)((long long)rate * p->prebufMs / 1000);
    if (p->prebufFrames < 1) p->prebufFrames = 1;
    if (p->prebufFrames > p->ringCap) p->prebufFrames = p->ringCap;
    InterlockedExchange(&p->lastBufPct, -1);
    if (ma_device_start(&p->dev) != MA_SUCCESS) {
        ma_device_uninit(&p->dev);
        p->devInited = 0;
        return 0;
    }
    return 1;
}

static void UpdateBuffer(PbPlayer *p)
{
    int fill, pre, pct;
    if (p->ready || p->eof || p->ringCap <= 0) return;
    fill = p->ringFill;
    pre = p->prebufFrames > 0 ? (int)p->prebufFrames : 1;
    pct = fill * 100 / pre;
    if (pct > 100) pct = 100;
    if (pct != p->lastBufPct) {
        InterlockedExchange(&p->lastBufPct, pct);
        PbEmit(p, PB_EV_BUFFERING, pct, 0);
    }
    if (fill >= pre) {
        InterlockedExchange(&p->ready, 1);
        /* 用户已在缓冲期间按了暂停：只把“可播”记下来，不广播 PLAYING，
         * 否则 UI 会把按钮翻回“暂停中”，看着像在播其实没声 */
        if (!p->paused) PbEmit(p, PB_EV_PLAYING, 0, 0);
    }
}

/* ================= WSOLA ================= */
static void WsolaReset(Wsola *w, long long startFrame)
{
    w->inLen = 0;
    w->bufAbs = startFrame;
    w->posAbs = startFrame;
    w->tailValid = 0;
    memset(w->acc, 0, sizeof(w->acc));
}

static void WsolaFree(Wsola *w)
{
    free(w->in);
    w->in = NULL;
    w->inCap = w->inLen = 0;
}

static int WsolaReserve(Wsola *w, int need)
{
    int cap;
    short *nr;
    if (need <= w->inCap) return 1;
    cap = w->inCap > 0 ? w->inCap : 8192;
    while (cap < need) cap *= 2;
    nr = (short*)realloc(w->in, (size_t)cap * 2 * sizeof(short));
    if (!nr) return 0;
    w->in = nr;
    w->inCap = cap;
    return 1;
}

static void WsolaCompact(Wsola *w)
{
    long long keepFrom = w->posAbs - WS_S;
    if (keepFrom > w->bufAbs) {
        long long drop = keepFrom - w->bufAbs;
        if (drop > w->inLen) drop = w->inLen;
        if (drop > 0) {
            int d = (int)drop;
            memmove(w->in, w->in + (size_t)d * 2,
                    (size_t)(w->inLen - d) * 2 * sizeof(short));
            w->inLen -= d;
            w->bufAbs += d;
        }
    }
}

static int WsolaBestOffset(Wsola *w)
{
    double best = -2.0;
    int bestD = 0;
    int d, i;
    for (d = -WS_S; d <= WS_S; d += 2) {
        long long a0 = w->posAbs + d;
        const short *cand;
        long long sum = 0;
        double e1 = 0.0, e2 = 0.0, score;
        if (a0 < w->bufAbs || a0 + WS_O > w->bufAbs + w->inLen) continue;
        cand = w->in + (size_t)(a0 - w->bufAbs) * 2;
        for (i = 0; i < WS_O; i++) {
            int x = w->tail[i * 2] + w->tail[i * 2 + 1];
            int y = cand[i * 2] + cand[i * 2 + 1];
            sum += (long long)x * y;
            e1 += (double)x * x;
            e2 += (double)y * y;
        }
        if (e1 < 1.0 || e2 < 1.0) continue;
        score = (double)sum / sqrt(e1 * e2);
        if (score > best) { best = score; bestD = d; }
    }
    return bestD;
}

static int WsolaProcess(PbPlayer *p, Wsola *w)
{
    int rate = (int)p->rate;
    int ha, i;
    if (rate < 50) rate = 50;
    if (rate > 300) rate = 300;
    ha = WS_O * rate / 100;
    if (ha < 1) ha = 1;
    if (g_hannState != 2) HannInit();

    for (;;) {
        int d = 0, off;
        const short *seg;
        if (p->stop) return 0;
        if (p->seekReq) return 1;   /* 旧位置的 WSOLA 状态随 seek 一起重置 */
        if (w->bufAbs + w->inLen < w->posAbs + WS_N + WS_S) break;
        if (w->tailValid && rate != 100) d = WsolaBestOffset(w);
        off = (int)(w->posAbs + d - w->bufAbs);
        if (off < 0) off = 0;
        if (off + WS_N > w->inLen) break;
        seg = w->in + (size_t)off * 2;

        for (i = 0; i < WS_N; i++) {
            double g = g_hann[i];
            int l = w->acc[i * 2]     + (int)(seg[i * 2] * g);
            int r = w->acc[i * 2 + 1] + (int)(seg[i * 2 + 1] * g);
            if (l > 32767) l = 32767; else if (l < -32768) l = -32768;
            if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
            w->acc[i * 2] = (short)l;
            w->acc[i * 2 + 1] = (short)r;
        }
        if (!RingWrite(p, w->acc, WS_O)) return 0;
        if (p->seekReq) return 1;
        /* 必须在写入过程中推进预缓冲状态：否则缓冲满而设备尚未开闸会互相等待 */
        UpdateBuffer(p);
        memmove(w->acc, w->acc + WS_O * 2, (size_t)WS_O * 2 * sizeof(short));
        memset(w->acc + WS_O * 2, 0, (size_t)WS_O * 2 * sizeof(short));
        memcpy(w->tail, seg + WS_O * 2, (size_t)WS_O * 2 * sizeof(short));
        w->tailValid = 1;
        w->posAbs += ha;
    }
    return 1;
}

static int WsolaPush(PbPlayer *p, Wsola *w, const short *pcm, int frames)
{
    if (frames <= 0) return 1;
    WsolaCompact(w);
    if (!WsolaReserve(w, w->inLen + frames)) return 0;
    memcpy(w->in + (size_t)w->inLen * 2, pcm, (size_t)frames * 2 * sizeof(short));
    w->inLen += frames;
    return WsolaProcess(p, w);
}

/* ================= ICY 元数据 ================= */
static void IcyDecodeText(const char *s, int n, wchar_t *dst, int cap)
{
    int wn, i, out = 0;
    if (!s || n <= 0 || !dst || cap <= 1) { if (dst && cap > 0) dst[0] = 0; return; }
    wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, n, dst, cap - 1);
    if (wn <= 0) {
        for (i = 0; i < n && out < cap - 1; i++)
            dst[out++] = (wchar_t)(unsigned char)s[i];
    } else {
        out = wn;
    }
    {
        int w = 0;
        for (i = 0; i < out; i++) {
            wchar_t c = dst[i];
            if (c == 0xFFFD || c < 0x20) continue;
            if (c == L'\t') c = L' ';
            if (c == L' ' && (w == 0 || dst[w - 1] == L' ')) continue;
            dst[w++] = c;
        }
        while (w > 0 && dst[w - 1] == L' ') w--;
        dst[w] = 0;
    }
}

static void IcyHandleMeta(PbSrc *s)
{
    PbPlayer *p = s->owner;
    const char *m = (const char*)s->meta;
    const char *v = NULL, *e;
    wchar_t title[256];
    int i, changed = 0;

    if (s->metaFill <= 0) return;
    s->meta[s->metaFill] = 0;
    for (i = 0; i + 12 <= s->metaFill; i++) {
        if (_strnicmp(m + i, "StreamTitle=", 12) == 0) { v = m + i + 12; break; }
    }
    if (!v) return;
    if (*v == '\'' || *v == '"') v++;
    e = v;
    while (*e && *e != '\'' && *e != '"') e++;
    IcyDecodeText(v, (int)(e - v), title, 256);
    if (!title[0]) return;

    EnterCriticalSection(&p->csMeta);
    if (wcscmp(title, p->icyTitle) != 0) {
        wcsncpy(p->icyTitle, title, 255);
        p->icyTitle[255] = 0;
        changed = 1;
    }
    LeaveCriticalSection(&p->csMeta);
    if (changed) PbEmit(p, PB_EV_META, 0, 0);
}

/* ================= HTTP / 文件数据源 ================= */
static int SrcFillRaw(PbSrc *s)
{
    DWORD got = 0;
    if (s->isHttp) {
        if (!s->hReq) return -1;
        if (!WinHttpReadData(s->hReq, s->raw, (DWORD)sizeof(s->raw), &got)) {
            return -1;
        }
    } else {
        if (s->growSC) {
            /* 边下边播：读到没下载的位置就等下载线程补，UI 不卡 */
            int avail = ScReadAt((StreamCache*)s->growSC, s->fileOff, s->raw,
                                 (int)sizeof(s->raw),
                                 s->owner ? &s->owner->stop : NULL);
            if (avail < 0) return -1;
            if (avail == 0) { s->rawPos = 0; s->rawLen = 0; return 0; }
            got = (DWORD)avail;
        } else if (!ReadFile(s->hFile, s->raw, (DWORD)sizeof(s->raw), &got, NULL)) {
            return -1;
        }
        s->fileOff += (long long)got;
    }
    s->rawPos = 0;
    s->rawLen = (int)got;
    return (int)got;
}

/* 返回 >0 字节数，0=EOF，<0=错误/中止 */
static int SrcReadInner(PbSrc *s, void *buf, int n)
{
    unsigned char *out = (unsigned char*)buf;
    int produced = 0;
    PbPlayer *p = s->owner;

    while (produced < n) {
        if (p && p->stop) return produced > 0 ? produced : -2;

        if (s->prePos < s->preLen) {
            int k = s->preLen - s->prePos;
            if (k > n - produced) k = n - produced;
            memcpy(out + produced, s->pre + s->prePos, (size_t)k);
            s->prePos += k;
            produced += k;
            s->audioPos += k;
            continue;
        }

        if (s->rawPos >= s->rawLen) {
            int r = SrcFillRaw(s);
            if (r < 0) return produced > 0 ? produced : -1;
            if (r == 0) return produced;
            continue;
        }

        if (s->metaInt == 0) {
            int k = s->rawLen - s->rawPos;
            if (k > n - produced) k = n - produced;
            memcpy(out + produced, s->raw + s->rawPos, (size_t)k);
            s->rawPos += k;
            produced += k;
            s->audioPos += k;
            continue;
        }

        if (s->metaNeed > 0) {
            int k = s->metaNeed;
            if (k > s->rawLen - s->rawPos) k = s->rawLen - s->rawPos;
            memcpy(s->meta + s->metaFill, s->raw + s->rawPos, (size_t)k);
            s->metaFill += k;
            s->metaNeed -= k;
            s->rawPos += k;
            if (s->metaNeed == 0) IcyHandleMeta(s);
            continue;
        }

        if (s->metaWait) {
            s->metaNeed = s->raw[s->rawPos++] * 16;
            s->metaFill = 0;
            s->metaWait = 0;
            continue;
        }

        {
            int k = s->metaInt - s->sinceMeta;
            if (k > s->rawLen - s->rawPos) k = s->rawLen - s->rawPos;
            if (k > n - produced) k = n - produced;
            memcpy(out + produced, s->raw + s->rawPos, (size_t)k);
            s->rawPos += k;
            s->sinceMeta += k;
            produced += k;
            s->audioPos += k;
            if (s->sinceMeta >= (int)s->metaInt) { s->sinceMeta = 0; s->metaWait = 1; }
        }
    }
    return produced;
}

static int SrcRead(PbSrc *s, void *buf, int n)
{
    int r = SrcReadInner(s, buf, n);
    if (r > 0 && s->owner) {
        if (s->owner->rawSink)  s->owner->rawSink(s->owner->rawUser, buf, r);
        if (s->owner->rawRelay) s->owner->rawRelay(s->owner->rawUser2, buf, r);
    }
    return r;
}

static int SrcReadFull(PbSrc *s, void *buf, int n)
{
    int total = 0;
    while (total < n) {
        int r = SrcRead(s, (char*)buf + total, n - total);
        if (r < 0) return total > 0 ? total : r;
        if (r == 0) break;
        total += r;
        if (s->owner->stop) break;
    }
    return total;
}

static int SrcSkip(PbSrc *s, long long n)
{
    char tmp[1024];
    while (n > 0) {
        int k = n > (long long)sizeof(tmp) ? (int)sizeof(tmp) : (int)n;
        int r = SrcRead(s, tmp, k);
        if (r <= 0) return 0;
        n -= r;
    }
    return 1;
}

static int SrcPeek(PbSrc *s, unsigned char *out, int n)
{
    int got = 0;
    while (got < n) {
        int r = SrcRead(s, out + got, n - got);
        if (r <= 0) break;
        got += r;
    }
    if (got > (int)sizeof(s->pre)) got = (int)sizeof(s->pre);
    memcpy(s->pre, out, (size_t)got);
    s->prePos = 0;
    s->preLen = got;
    return got;
}

/* 数据源当前的逻辑读位置（不含尚未交付的 raw/pre 预读） */
static long long SrcTell(PbSrc *s)
{
    return s->fileOff - (long long)(s->rawLen - s->rawPos)
                     - (long long)(s->preLen - s->prePos);
}

/* 绝对定位数据源（MP4 解复用与样本定位用）：清掉预读/ICY 状态后把读指针移到 abs。
 * 边下边播会等缓冲补到该位置；本地文件直接改文件指针；直播流不支持，返回 0。 */
static int SrcSeekAbs(PbSrc *s, long long abs)
{
    if (!s || abs < 0) return 0;
    s->rawPos = s->rawLen = 0;
    s->prePos = s->preLen = 0;
    s->sinceMeta = 0;
    s->metaNeed = 0;
    s->metaWait = 0;
    s->audioPos = 0;
    if (s->growSC) {
        if (!ScEnsureFrom((StreamCache*)s->growSC, abs,
                          s->owner ? &s->owner->stop : NULL))
            return 0;
        s->fileOff = abs;
        return 1;
    }
    if (s->hFile) {
        LARGE_INTEGER li;
        li.QuadPart = abs;
        if (!SetFilePointerEx(s->hFile, li, NULL, FILE_BEGIN)) return 0;
        s->fileOff = abs;
        return 1;
    }
    return 0;
}

static int HttpQuery(HINTERNET h, const wchar_t *name, wchar_t *out, DWORD capChars)
{
    wchar_t nm[32];
    DWORD sz = capChars * sizeof(wchar_t);
    wcsncpy(nm, name, 31);
    nm[31] = 0;
    out[0] = 0;
    return WinHttpQueryHeaders(h, WINHTTP_QUERY_CUSTOM, nm, out, &sz, NULL) ? 1 : 0;
}

static int SrcOpenHttp(PbSrc *s, const wchar_t *url)
{
    URL_COMPONENTS uc;
    wchar_t host[256];
    wchar_t path[2048];
    DWORD code = 0, sz = sizeof(code);
    DWORD zero = 0;
    wchar_t val[256];
    int plen, xlen;

    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return 0;
    if (uc.dwHostNameLength == 0 || uc.dwHostNameLength >= 256) return 0;

    plen = (int)uc.dwUrlPathLength;
    xlen = (int)uc.dwExtraInfoLength;
    if (plen + xlen >= 2047) return 0;
    wcsncpy(host, uc.lpszHostName, uc.dwHostNameLength);
    host[uc.dwHostNameLength] = 0;
    if (plen > 0) memcpy(path, uc.lpszUrlPath, (size_t)plen * sizeof(wchar_t));
    if (xlen > 0) memcpy(path + plen, uc.lpszExtraInfo, (size_t)xlen * sizeof(wchar_t));
    path[plen + xlen] = 0;
    if (plen == 0) { path[0] = L'/'; path[1] = 0; }

    s->hSes = WinHttpOpen(L"LiteTune/2.0.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s->hSes) goto fail;
    WinHttpSetTimeouts(s->hSes, 8000, 8000, 8000, 8000);

    s->hCon = WinHttpConnect(s->hSes, host, (INTERNET_PORT)uc.nPort, 0);
    if (!s->hCon) goto fail;

    s->hReq = WinHttpOpenRequest(s->hCon, L"GET", path, NULL, WINHTTP_NO_REFERER,
                                 WINHTTP_DEFAULT_ACCEPT_TYPES,
                                 uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!s->hReq) goto fail;
    WinHttpSetOption(s->hReq, WINHTTP_OPTION_DECOMPRESSION, &zero, sizeof(zero));

    if (!WinHttpSendRequest(s->hReq, L"Icy-MetaData: 1\r\n", (DWORD)-1,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) goto fail;
    if (!WinHttpReceiveResponse(s->hReq, NULL)) goto fail;

    if (WinHttpQueryHeaders(s->hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            NULL, &code, &sz, NULL)) {
        if (code < 200 || code >= 300) goto fail;
    }

    if (HttpQuery(s->hReq, L"icy-metaint", val, 256)) {
        long v = wcstol(val, NULL, 10);
        if (v > 0) s->metaInt = (DWORD)v;
    }
    s->isHttp = 1;
    s->isFile = 0;

    if (HttpQuery(s->hReq, L"icy-name", val, 256)) {
        EnterCriticalSection(&s->owner->csMeta);
        wcsncpy(s->owner->icyName, val, 127);
        s->owner->icyName[127] = 0;
        LeaveCriticalSection(&s->owner->csMeta);
    }
    if (HttpQuery(s->hReq, L"icy-description", val, 256)) {
        EnterCriticalSection(&s->owner->csMeta);
        wcsncpy(s->owner->icyDesc, val, 255);
        s->owner->icyDesc[255] = 0;
        LeaveCriticalSection(&s->owner->csMeta);
    }
    if (HttpQuery(s->hReq, L"icy-genre", val, 256)) {
        EnterCriticalSection(&s->owner->csMeta);
        wcsncpy(s->owner->icyGenre, val, 63);
        s->owner->icyGenre[63] = 0;
        LeaveCriticalSection(&s->owner->csMeta);
    }
    if (HttpQuery(s->hReq, L"icy-url", val, 256)) {
        EnterCriticalSection(&s->owner->csMeta);
        wcsncpy(s->owner->icyHome, val, 255);
        s->owner->icyHome[255] = 0;
        LeaveCriticalSection(&s->owner->csMeta);
    }
    if (HttpQuery(s->hReq, L"icy-br", val, 256)) {
        long br = wcstol(val, NULL, 10);
        if (br > 0) InterlockedExchange(&s->owner->kbps, (LONG)br);
    }
    return 1;

fail:
    if (s->hReq) { WinHttpCloseHandle(s->hReq); s->hReq = NULL; }
    if (s->hCon) { WinHttpCloseHandle(s->hCon); s->hCon = NULL; }
    if (s->hSes) { WinHttpCloseHandle(s->hSes); s->hSes = NULL; }
    return 0;
}

static int SrcOpenFile(PbSrc *s, const wchar_t *path)
{
    LARGE_INTEGER li;
    s->hFile = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (s->hFile == INVALID_HANDLE_VALUE) { s->hFile = NULL; return 0; }
    s->fileOff = 0;
    if (GetFileSizeEx(s->hFile, &li)) s->fileSize = li.QuadPart;
    s->isHttp = 0;
    s->isFile = 1;
    return 1;
}

/* 边下边播：数据在内存里，没有文件句柄 */
static int SrcOpenStream(PbSrc *s, StreamCache *sc)
{
    EnterCriticalSection(&sc->cs);
    s->fileSize = sc->total;
    LeaveCriticalSection(&sc->cs);
    s->growSC = sc;
    s->fileOff = 0;
    s->isHttp = 0;
    s->isFile = 1;
    return 1;
}

static int SrcOpen(PbSrc *s, const wchar_t *url)
{
    if (s->owner && s->owner->sc) return SrcOpenStream(s, (StreamCache*)s->owner->sc);
    if (!url || !url[0]) return 0;
    if (StartsWithNoCase(url, L"http://") || StartsWithNoCase(url, L"https://"))
        return SrcOpenHttp(s, url);
    return SrcOpenFile(s, url);
}

static void SrcClose(PbSrc *s)
{
    PbPlayer *p = s->owner;
    if (s->hReq) {
        HINTERNET req = s->hReq;
        PVOID cur;
        s->hReq = NULL;
        cur = InterlockedCompareExchangePointer(&p->abortReq, NULL, (PVOID)req);
        if (cur == (PVOID)req) WinHttpCloseHandle(req);
    }
    if (s->hCon) { WinHttpCloseHandle(s->hCon); s->hCon = NULL; }
    if (s->hSes) { WinHttpCloseHandle(s->hSes); s->hSes = NULL; }
    if (s->hFile) { CloseHandle(s->hFile); s->hFile = NULL; }
}

/* 计算本地文件“解码数据起点”，供 seek 使用 */
static void SrcMarkContentStart(PbSrc *s)
{
    LARGE_INTEGER zero, pos;
    s->audioPos = 0;
    if (s->isHttp) return;
    if (!s->hFile) {
        /* 内存边下边播：物理偏移直接由读取计数推算 */
        s->contentBase = s->fileOff - (s->rawLen - s->rawPos)
                                      - (s->preLen - s->prePos);
        if (s->contentBase < 0) s->contentBase = 0;
        return;
    }
    zero.QuadPart = 0;
    if (SetFilePointerEx(s->hFile, zero, &pos, FILE_CURRENT)) {
        /* 文件指针在原始读缓冲末尾；逻辑音频起点还要扣除尚未交付的
         * raw 和探测回推 pre，否则 decoder 回起点会跳过最多 64 KB。 */
        s->contentBase = pos.QuadPart - (s->rawLen - s->rawPos)
                                      - (s->preLen - s->prePos);
        s->fileOff = pos.QuadPart;
    } else {
        s->contentBase = 0;
    }
}

static int SkipId3(PbSrc *s)
{
    for (;;) {
        unsigned char h[10];
        long sz;
        long long tagStart, next;
        if (SrcPeek(s, h, 10) < 10) return 0;
        if (!(h[0] == 'I' && h[1] == 'D' && h[2] == '3')) return 1;
        sz = ((long)(h[6] & 0x7F) << 21) | ((long)(h[7] & 0x7F) << 14) |
             ((long)(h[8] & 0x7F) << 7) | (long)(h[9] & 0x7F);
        tagStart = s->fileOff - (s->rawLen - s->rawPos) - (s->preLen - s->prePos);
        next = tagStart + 10 + (long long)sz;
        /* 边下边播遇到大封面（百 KB 级）时，顺序读完标签会明显拖慢起播；
         * 直接从标签后的音频起点用 Range 续拉，跳过这段不必要的下载 */
        if (s->growSC && sz > 131072) {
            StreamCache *sc = (StreamCache*)s->growSC;
            long long avail;
            EnterCriticalSection(&sc->cs);
            avail = ScContigEndLocked(sc, tagStart);
            LeaveCriticalSection(&sc->cs);
            if (next > avail) {
                if (!ScEnsureFrom(sc, next, s->owner ? &s->owner->stop : NULL))
                    return 0;
                s->prePos = s->preLen = 0;
                s->rawPos = s->rawLen = 0;
                s->fileOff = next;
                s->audioPos = 0;
                s->sinceMeta = 0;
                s->metaNeed = 0;
                s->metaWait = 0;
                continue;
            }
        }
        if (!SrcSkip(s, 10 + (long long)sz)) return 0;
    }
}

static int DetectCodec(PbSrc *s)
{
    unsigned char h[10];
    int n;
    if (!SkipId3(s)) return -1;
    n = SrcPeek(s, h, 10);
    if (n < 2) return -1;
    /* HLS：电台常给的 m3u8 播放列表（正文就是文本） */
    if (n >= 7 && memcmp(h, "#EXTM3U", 7) == 0) return PB_CODEC_HLS;
    if (h[0] == 0xFF && (h[1] & 0xF6) == 0xF0) return PB_CODEC_AAC;
    if (h[0] == 'O' && h[1] == 'g' && h[2] == 'g' && h[3] == 'S') return PB_CODEC_OGG;
    if (h[0] == 0xFF && (h[1] & 0xE0) == 0xE0) return PB_CODEC_MP3;
    if (n >= 4 && memcmp(h, "fLaC", 4) == 0) return PB_CODEC_FLAC;
    if (n >= 4 && memcmp(h, "RIFF", 4) == 0) return PB_CODEC_WAV;
    /* MP4/M4A 只看容器名，不信扩展名（有 xxx.mp3.m4a 这种骗人的名字） */
    if (n >= 8 && (!memcmp(h + 4, "ftyp", 4) || !memcmp(h + 4, "moov", 4) ||
                   !memcmp(h + 4, "mdat", 4) || !memcmp(h + 4, "free", 4)))
        return PB_CODEC_MP4;
    return PB_CODEC_OTHER;
}

/* ================= miniaudio 解码回调 ================= */
static ma_result DecRead(ma_decoder *d, void *out, size_t bytes, size_t *got)
{
    PbSrc *s = (PbSrc*)d->pUserData;
    int r = SrcReadFull(s, out, (int)bytes);
    if (r < 0) { *got = 0; return MA_ERROR; }
    *got = (size_t)r;
    return r == 0 ? MA_AT_END : MA_SUCCESS;
}

static ma_result DecSeek(ma_decoder *d, ma_int64 offset, ma_seek_origin origin)
{
    PbSrc *s = (PbSrc*)d->pUserData;
    long long pos;
    LARGE_INTEGER li;
    if (s->growSC) {
        /* 内存缓冲：逻辑位置直接换算成缓冲偏移，没下载的部分由读取端等待 */
        if (origin == ma_seek_origin_start) pos = (long long)offset;
        else if (origin == ma_seek_origin_current) pos = s->audioPos + (long long)offset;
        else pos = (s->fileSize > 0 ? s->fileSize : 0) - s->contentBase + (long long)offset;
        if (pos < 0) return MA_ERROR;
        s->fileOff = s->contentBase + pos;
        s->rawPos = s->rawLen = 0;
        s->prePos = s->preLen = 0;
        s->audioPos = pos;
        s->sinceMeta = 0;
        s->metaNeed = 0;
        s->metaWait = 0;
        return MA_SUCCESS;
    }
    if (!s->isFile || !s->hFile) {
        /* 直播流不能真正回跳：格式探测只要求“回到起点/当前位置”成功，
         * 跳过 ID3 的前向 seek 用读取丢弃实现；其余一律不支持。 */
        if (!s->isHttp) return MA_ERROR;
        if (offset == 0 && (origin == ma_seek_origin_start || origin == ma_seek_origin_current))
            return MA_SUCCESS;
        if (origin == ma_seek_origin_current && offset > 0) {
            unsigned char tmp[512];
            long long left = (long long)offset;
            while (left > 0) {
                int k = left > (long long)sizeof(tmp) ? (int)sizeof(tmp) : (int)left;
                int r = SrcReadFull(s, tmp, k);
                if (r <= 0) return MA_ERROR;
                left -= r;
            }
            return MA_SUCCESS;
        }
        return MA_ERROR;
    }
    if (origin == ma_seek_origin_start) pos = (long long)offset;
    else if (origin == ma_seek_origin_current) pos = s->audioPos + (long long)offset;
    else pos = (s->fileSize - s->contentBase) + (long long)offset;
    if (pos < 0) return MA_ERROR;
    li.QuadPart = (LONGLONG)(s->contentBase + pos);
    if (!SetFilePointerEx(s->hFile, li, NULL, FILE_BEGIN)) return MA_ERROR;
    s->fileOff = s->contentBase + pos;
    s->rawPos = s->rawLen = 0;
    s->prePos = s->preLen = 0;
    s->audioPos = pos;
    s->sinceMeta = 0;
    s->metaNeed = 0;
    s->metaWait = 0;
    return MA_SUCCESS;
}

/* ================= ADTS 切帧 ================= */
typedef struct { unsigned char buf[PB_FRAME_CAP * 2]; int len; } AacBuf;

/* 返回帧字节数；0=EOF；-1=错误；-2=中止 */
static int AacFrame(PbSrc *s, AacBuf *a, unsigned char *out, int cap)
{
    for (;;) {
        int i, len;
        if (s->owner->stop) return -2;
        if (a->len < 7) {
            int r = SrcRead(s, a->buf + a->len, (int)sizeof(a->buf) - a->len);
            if (r < 0) return -1;
            if (r == 0) return 0;
            a->len += r;
            continue;
        }
        i = 0;
        while (i + 1 < a->len && !(a->buf[i] == 0xFF && (a->buf[i + 1] & 0xF6) == 0xF0)) i++;
        if (i + 1 >= a->len) { a->len = 0; continue; }
        if (i > 0) {
            memmove(a->buf, a->buf + i, (size_t)(a->len - i));
            a->len -= i;
            continue;
        }
        if (a->len < 7) continue;
        len = ((a->buf[3] & 3) << 11) | (a->buf[4] << 3) | ((a->buf[5] & 0xE0) >> 5);
        if (len < 7 || len > cap) {
            memmove(a->buf, a->buf + 1, (size_t)(a->len - 1));
            a->len--;
            continue;
        }
        while (a->len < len) {
            int r = SrcRead(s, a->buf + a->len, (int)sizeof(a->buf) - a->len);
            if (r < 0) return -1;
            if (r == 0) return 0;
            a->len += r;
        }
        memcpy(out, a->buf, (size_t)len);
        memmove(a->buf, a->buf + len, (size_t)(a->len - len));
        a->len -= len;
        return len;
    }
}

/* 新建 FAAD2 解码器（16 位输出，隐式 SBR 不降采样） */
static NeAACDecHandle AacOpenDec(void)
{
    NeAACDecHandle h = NeAACDecOpen();
    NeAACDecConfigurationPtr cfg;
    if (!h) return NULL;
    cfg = NeAACDecGetCurrentConfiguration(h);
    if (cfg) {
        cfg->outputFormat = FAAD_FMT_16BIT;
        cfg->dontUpSampleImplicitSBR = 0;
        NeAACDecSetConfiguration(h, cfg);
    }
    return h;
}

/* ================= 一次性播放会话 ================= */
static void SetFormatInfo(PbPlayer *p, int rate, int ch, int kbps, const wchar_t *codec)
{
    InterlockedExchange(&p->srcRate, rate);
    InterlockedExchange(&p->srcCh, ch);
    InterlockedExchange(&p->kbps, kbps);
    EnterCriticalSection(&p->csMeta);
    if (codec) {
        wcsncpy(p->codec, codec, 15);
        p->codec[15] = 0;
    }
    LeaveCriticalSection(&p->csMeta);
    PbEmit(p, PB_EV_FORMAT, rate, ch);
}

/* 边下边播定位：把数据源与解码器重建到绝对字节 byte 处。
 * 缓冲没覆盖时先用 Range 重新拉流；成功返回 1（s/dec 已替换），失败返回 0
 * （原解码器保持可用，调用方可退回普通按帧定位）。 */
static int StreamSeekRebuild(PbPlayer *p, PbSrc *s, ma_decoder *dec, long long byte)
{
    StreamCache *sc = (StreamCache*)p->sc;
    PbSrc s2;
    ma_decoder nd;
    ma_decoder_config nc;
    long long a, id3;

    if (!sc || !ScEnsureFrom(sc, byte, &p->stop)) return 0;
    /* 目标落在片头 ID3 标签内（按字节估算偏前）：当作从头开始，
     * 由 DetectCodec 跳过标签后再对齐，避免在图片数据里误认帧头 */
    id3 = ScId3End(sc, &p->stop);
    a = (byte < id3) ? 0 : ScAlignMp3(sc, byte, &p->stop);
    memset(&s2, 0, sizeof(s2));
    s2.owner = p;
    if (!SrcOpenStream(&s2, sc)) return 0;
    s2.fileOff = a;
    if (DetectCodec(&s2) < 0) { SrcClose(&s2); return 0; }
    SrcMarkContentStart(&s2);
    nc = ma_decoder_config_init(ma_format_s16, 0, 0);
    nc.encodingFormat = ma_encoding_format_mp3;
    if (ma_decoder_init(DecRead, DecSeek, &s2, &nc, &nd) != MA_SUCCESS) {
        SrcClose(&s2);
        return 0;
    }
    SrcClose(s);
    ma_decoder_uninit(dec);
    *s = s2;
    nd.pUserData = s;   /* 解码器回调改指向常驻的来源结构 */
    *dec = nd;
    return 1;
}

/* ================= 最小 MP4 / M4A 解复用 =================
 * 喜马拉雅等源的 .m4a 是 MP4 容器（ftyp/mdat/moov）+ AAC 裸帧，而 FAAD2 只吃
 * ADTS 或 ASC + raw AAC，所以这里自取一条音轨的样本表：
 *   moov/trak(soun)/mdia/minf/stbl -> stsd(esds→AudioSpecificConfig)、stsz/stts/stsc/stco
 * 播放时按 chunk 顺序读 mdat（mdat 只按 box 大小跳过，不下载），逐样本解码。
 * 定位按 stts 精确换算成样本下标，再换成该 chunk 的绝对文件偏移。 */
typedef struct {
    int rate, ch, kbps;
    long long durMs;
    unsigned char asc[64];        /* AudioSpecificConfig */
    int ascLen;
    unsigned int fixedSize;       /* stsz 固定样本字节数（0 表示用 sizes[]） */
    unsigned int *sizes;
    int sampleCount;
    long long *chOff;             /* 每个 chunk 的绝对文件偏移 */
    int *chFirst;                 /* 每个 chunk 的首样本下标 */
    int *chCnt;
    int chunkCount;
    unsigned int *tsCnt;          /* stts：该段的样本数 */
    unsigned int *tsDelta;        /* stts：每样本时长（timescale 单位） */
    int tsN;
    long long timescale;
} Mp4Info;

static unsigned int Mp4Be32(const unsigned char *p)
{
    return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
           ((unsigned int)p[2] << 8) | (unsigned int)p[3];
}

static void Mp4Free(Mp4Info *m)
{
    free(m->sizes);
    free(m->chOff);
    free(m->chFirst);
    free(m->chCnt);
    free(m->tsCnt);
    free(m->tsDelta);
    memset(m, 0, sizeof(*m));
}

/* 从绝对偏移读（不动解复用外层的读位置语义，但会移动源指针）。
 * 解析期间用户可能拖动进度条，ScEnsureFrom 会被新的 seek 代次打断，
 * 这里做少量重试，别把一次用户定位当成“文件坏了” */
static int Mp4ReadAt(PbSrc *s, long long off, void *dst, int n)
{
    int tries, got = 0;
    for (tries = 0; tries < 3; tries++) {
        if (SrcTell(s) != off && !SrcSeekAbs(s, off)) {
            if (s->owner && s->owner->stop) return -1;
            Sleep(20);
            continue;
        }
        got = SrcReadFull(s, dst, n);
        if (got == n) return n;
        if (s->owner && s->owner->stop) break;
        Sleep(20);
    }
    return got;
}

/* 在 [p,end) 里找子 box，命中返回 payload 起点，*plen = payload 长度 */
static const unsigned char *Mp4Child(const unsigned char *p, const unsigned char *end,
                                     const char *type, long long *plen)
{
    while (p && p + 8 <= end) {
        long long sz = (long long)Mp4Be32(p);
        int hdr = 8;
        if (sz == 1) {
            if (p + 16 > end) return NULL;
            sz = ((long long)Mp4Be32(p + 8) << 32) | (long long)Mp4Be32(p + 12);
            hdr = 16;
        } else if (sz == 0) {
            sz = end - p;
        }
        if (sz < hdr || p + sz > end) return NULL;
        if (!memcmp(p + 4, type, 4)) {
            if (plen) *plen = sz - hdr;
            return p + hdr;
        }
        p += sz;
    }
    return NULL;
}

/* 描述符长度：每字节 7 位，最高位=1 表示还有后续 */
static int Mp4DescLen(const unsigned char **pp, const unsigned char *end)
{
    int len = 0, i;
    const unsigned char *p = *pp;
    for (i = 0; i < 4 && p < end; i++) {
        unsigned char b = *p++;
        len = (len << 7) | (b & 0x7F);
        if (!(b & 0x80)) break;
    }
    *pp = p;
    return len;
}

/* esds -> AudioSpecificConfig（tag 0x05）与平均码率 */
static void Mp4ParseEsds(const unsigned char *p, long long len, Mp4Info *m)
{
    const unsigned char *end, *bodyEnd;
    int guard;
    if (len < 5) return;
    end = p + len;
    p += 4;                      /* version + flags */
    for (guard = 0; guard < 8 && p < end; guard++) {
        int tag = *p++;
        int dlen = Mp4DescLen(&p, end);
        if (dlen < 0 || p + dlen > end) return;
        bodyEnd = p + dlen;
        if (tag == 0x03) {       /* ES_Descriptor：跳过 ES_ID / flags 与可选字段 */
            const unsigned char *fl;
            if (dlen < 3) return;
            fl = p + 2;
            p += 3;
            if (*fl & 0x80) p += 2;
            if (*fl & 0x40) p += 1 + (p < bodyEnd ? *p : 0);
            if (*fl & 0x20) p += 2;
            end = bodyEnd;
            continue;
        }
        if (tag == 0x04) {       /* DecoderConfigDescriptor */
            if (dlen < 13) return;
            m->kbps = (int)(Mp4Be32(p + 9) / 1000);   /* avgBitrate */
            p += 13;
            end = bodyEnd;
            continue;
        }
        if (tag == 0x05) {       /* DecoderSpecificInfo */
            if (dlen < 2 || dlen > (int)sizeof(m->asc)) return;
            memcpy(m->asc, p, (size_t)dlen);
            m->ascLen = dlen;
            return;
        }
        p = bodyEnd;
    }
}

/* 解析一条 trak；是音频轨就填 m 并返回 1 */
static int Mp4ParseTrak(const unsigned char *trak, long long tlen, Mp4Info *m)
{
    const unsigned char *end, *e, *q, *mdia, *stbl, *stsd, *stsz, *stts, *stsc, *stco;
    long long l, l2, l3;
    int co64 = 0, scN = 0, samples = 0, i, c;

    end = trak + tlen;
    mdia = Mp4Child(trak, end, "mdia", &l);
    if (!mdia) return 0;
    e = mdia + l;
    q = Mp4Child(mdia, e, "hdlr", &l2);
    if (!q || l2 < 12 || Mp4Be32(q + 8) != 0x736F756E) return 0;   /* 'soun' */

    /* mdhd：timescale 与总时长 */
    q = Mp4Child(mdia, e, "mdhd", &l2);
    if (q && l2 >= 20) {
        long long durTs;
        if (q[0] == 1 && l2 >= 32) {
            m->timescale = Mp4Be32(q + 20);
            durTs = ((long long)Mp4Be32(q + 24) << 32) | (long long)Mp4Be32(q + 28);
        } else {
            m->timescale = Mp4Be32(q + 12);
            durTs = (long long)Mp4Be32(q + 16);
        }
        if (m->timescale > 0 && durTs > 0) m->durMs = durTs * 1000 / m->timescale;
    }

    q = Mp4Child(mdia, e, "minf", &l2);
    if (!q) return 0;
    stbl = Mp4Child(q, q + l2, "stbl", &l3);
    if (!stbl) return 0;
    e = stbl + l3;

    /* stsd：mp4a 采样条目，esds 里带 AudioSpecificConfig */
    stsd = Mp4Child(stbl, e, "stsd", &l2);
    if (!stsd || l2 < 16) return 0;
    {
        const unsigned char *ent = stsd + 8;
        long long esz = (long long)Mp4Be32(ent);
        if (esz < 36 || ent + esz > stsd + l2) return 0;
        if (memcmp(ent + 4, "mp4a", 4) != 0) return 0;
        m->ch = (int)(((unsigned int)ent[24] << 8) | (unsigned int)ent[25]);
        m->rate = (int)(Mp4Be32(ent + 32) >> 16);      /* 16.16 定点 */
        {
            /* 采样条目 version 1 比 version 0 多 16 字节扩展字段 */
            const unsigned char *cp = ent + 36 + ((ent[16] || ent[17]) ? 16 : 0);
            const unsigned char *ce = ent + esz;
            while (cp + 8 <= ce) {
                long long csz = (long long)Mp4Be32(cp);
                if (csz < 8 || cp + csz > ce) break;
                if (!memcmp(cp + 4, "esds", 4)) {
                    Mp4ParseEsds(cp + 8, csz - 8, m);
                    break;
                }
                cp += csz;
            }
        }
        if (m->ascLen < 2) return 0;
    }

    /* stsz：每个样本的字节数 */
    stsz = Mp4Child(stbl, e, "stsz", &l2);
    if (!stsz || l2 < 12) return 0;
    m->fixedSize = Mp4Be32(stsz + 4);
    m->sampleCount = (int)Mp4Be32(stsz + 8);
    if (m->sampleCount <= 0 || m->sampleCount > 5000000) return 0;
    if (m->fixedSize == 0) {
        if (l2 < 12 + (long long)m->sampleCount * 4) return 0;
        m->sizes = (unsigned int*)malloc((size_t)m->sampleCount * sizeof(unsigned int));
        if (!m->sizes) return 0;
        for (i = 0; i < m->sampleCount; i++) m->sizes[i] = Mp4Be32(stsz + 12 + i * 4);
    }

    /* stts：时长表（定位按它精确换算） */
    stts = Mp4Child(stbl, e, "stts", &l2);
    if (stts && l2 >= 8) {
        int n = (int)Mp4Be32(stts + 4);
        if (n > 0 && n <= 1000000 && l2 >= 8 + (long long)n * 8) {
            m->tsCnt = (unsigned int*)malloc((size_t)n * sizeof(unsigned int));
            m->tsDelta = (unsigned int*)malloc((size_t)n * sizeof(unsigned int));
            if (m->tsCnt && m->tsDelta) {
                for (i = 0; i < n; i++) {
                    m->tsCnt[i] = Mp4Be32(stts + 8 + i * 8);
                    m->tsDelta[i] = Mp4Be32(stts + 12 + i * 8);
                }
                m->tsN = n;
                if (m->durMs <= 0 && m->timescale > 0) {
                    long long ticks = 0;
                    for (i = 0; i < n; i++) ticks += (long long)m->tsCnt[i] * m->tsDelta[i];
                    m->durMs = ticks * 1000 / m->timescale;
                }
            }
        }
    }

    /* stsc：chunk 与样本的换算表 */
    stsc = Mp4Child(stbl, e, "stsc", &l2);
    if (stsc && l2 >= 8) {
        scN = (int)Mp4Be32(stsc + 4);
        if (scN <= 0 || scN > 1000000 || l2 < 8 + (long long)scN * 12) scN = 0;
    }

    /* stco / co64：chunk 绝对偏移 */
    stco = Mp4Child(stbl, e, "stco", &l2);
    if (!stco) { stco = Mp4Child(stbl, e, "co64", &l2); co64 = 1; }
    if (!stco || l2 < 8 || scN == 0) return 0;
    {
        int n = (int)Mp4Be32(stco + 4);
        long long need = 8 + (long long)n * (co64 ? 8 : 4);
        if (n <= 0 || n > 5000000 || l2 < need) return 0;
        m->chOff = (long long*)malloc((size_t)n * sizeof(long long));
        m->chFirst = (int*)malloc((size_t)n * sizeof(int));
        m->chCnt = (int*)malloc((size_t)n * sizeof(int));
        if (!m->chOff || !m->chFirst || !m->chCnt) return 0;
        m->chunkCount = n;
        for (i = 0; i < n; i++)
            m->chOff[i] = co64
                ? (((long long)Mp4Be32(stco + 8 + i * 8) << 32) | (long long)Mp4Be32(stco + 12 + i * 8))
                : (long long)Mp4Be32(stco + 8 + i * 4);
        for (c = 0; c < n; c++) {
            int cnt;
            /* 找最后一个 first_chunk <= c+1 的 stsc 项（first_chunk 从 1 起） */
            {
                int si = 0;
                while (si + 1 < scN && (int)Mp4Be32(stsc + 8 + (si + 1) * 12) <= c + 1) si++;
                cnt = (int)Mp4Be32(stsc + 8 + si * 12 + 4);
            }
            if (cnt < 0) cnt = 0;
            if (samples + cnt > m->sampleCount) cnt = m->sampleCount - samples;
            if (cnt < 0) cnt = 0;
            m->chFirst[c] = samples;
            m->chCnt[c] = cnt;
            samples += cnt;
        }
        if (samples < m->sampleCount) m->sampleCount = samples;
    }
    return 1;
}

static int Mp4Parse(PbSrc *s, Mp4Info *m, long long total)
{
    unsigned char h[16];
    unsigned char *moov;
    const unsigned char *end, *p;
    long long pos = 0, moovBody = 0, moovLen = 0, tl;

    if (total <= 0) return 0;
    /* 顶层 box 逐个跳：mdat 只按 box 大小跳过，不下载中间内容 */
    while (pos + 8 <= total) {
        long long sz;
        int hdr = 8;
        if (Mp4ReadAt(s, pos, h, 8) < 8) return 0;
        sz = (long long)Mp4Be32(h);
        if (sz == 1) {
            if (pos + 16 > total || Mp4ReadAt(s, pos + 8, h + 8, 8) < 8) return 0;
            sz = ((long long)Mp4Be32(h + 8) << 32) | (long long)Mp4Be32(h + 12);
            hdr = 16;
        } else if (sz == 0) {
            sz = total - pos;
        }
        if (sz < hdr || pos + sz > total) return 0;
        if (!memcmp(h + 4, "moov", 4)) {
            moovBody = pos + hdr;
            moovLen = sz - hdr;
            break;
        }
        pos += sz;
    }
    if (moovLen <= 0 || moovLen > 33554432LL) return 0;
    moov = (unsigned char*)malloc((size_t)moovLen);
    if (!moov) return 0;
    if (Mp4ReadAt(s, moovBody, moov, (int)moovLen) < (int)moovLen) {
        free(moov);
        return 0;
    }
    end = moov + moovLen;
    p = moov;
    while (p + 8 <= end) {
        const unsigned char *body = Mp4Child(p, end, "trak", &tl);
        if (!body) break;
        if (Mp4ParseTrak(body, tl, m)) break;
        Mp4Free(m);        /* 半途解析失败的残留清掉，再试下一条轨 */
        p = body + tl;     /* 不是音频轨：跳过这条继续找 */
    }
    free(moov);
    if (m->sampleCount <= 0 || m->chunkCount <= 0) { Mp4Free(m); return 0; }
    return 1;
}

/* 目标毫秒 → 样本下标（按 stts 精确累加） */
static int Mp4IdxForMs(Mp4Info *m, long long ms)
{
    long long acc = 0, want;
    int i, idx = 0;
    if (ms <= 0 || m->timescale <= 0) return 0;
    want = ms * m->timescale / 1000;
    for (i = 0; i < m->tsN; i++) {
        long long span = (long long)m->tsCnt[i] * (long long)m->tsDelta[i];
        if (want < acc + span) {
            long long d = m->tsDelta[i];
            long long k = d > 0 ? (want - acc) / d : 0;
            if (k > (long long)m->tsCnt[i]) k = m->tsCnt[i];
            return idx + (int)k;
        }
        acc += span;
        idx += (int)m->tsCnt[i];
    }
    return m->sampleCount > 0 ? m->sampleCount - 1 : 0;
}

/* 样本下标 → 所属 chunk（chFirst 单调递增，二分） */
static int Mp4ChunkOfSample(Mp4Info *m, int idx)
{
    int lo = 0, hi = m->chunkCount - 1;
    if (idx <= 0 || hi <= 0) return 0;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (m->chFirst[mid] <= idx) lo = mid;
        else hi = mid - 1;
    }
    return lo;
}

/* 按 AudioSpecificConfig 建解码器（raw AAC），顺便校正采样率/声道 */
static NeAACDecHandle Mp4OpenAac(Mp4Info *m)
{
    NeAACDecHandle a;
    NeAACDecConfigurationPtr cfg;
    unsigned long sr = 0;
    unsigned char chs = 0;

    if (m->ascLen < 2) return NULL;
    a = NeAACDecOpen();
    if (!a) return NULL;
    cfg = NeAACDecGetCurrentConfiguration(a);
    if (cfg) {
        cfg->outputFormat = FAAD_FMT_16BIT;
        cfg->dontUpSampleImplicitSBR = 0;
        NeAACDecSetConfiguration(a, cfg);
    }
    if (NeAACDecInit2(a, m->asc, (unsigned long)m->ascLen, &sr, &chs) != 0) {
        NeAACDecClose(a);
        return NULL;
    }
    if (sr) m->rate = (int)sr;
    if (chs) m->ch = (int)chs;
    return a;
}

/* 读下一个样本到 frame：返回字节数；1=跳过了一个坏样本；0=已到结尾；-1=定位/读取失败 */
static int Mp4NextSample(Mp4Info *m, PbSrc *s, unsigned char *frame, int *idx, int *chunk)
{
    int len;
    if (*idx >= m->sampleCount) return 0;
    while (*chunk + 1 < m->chunkCount && *idx >= m->chFirst[*chunk + 1]) (*chunk)++;
    if (*idx == m->chFirst[*chunk] && SrcTell(s) != m->chOff[*chunk]) {
        if (!SrcSeekAbs(s, m->chOff[*chunk])) return -1;
    }
    len = (int)(m->fixedSize ? m->fixedSize : m->sizes[*idx]);
    (*idx)++;
    if (len <= 0 || len > PB_FRAME_CAP) {
        if (len > 0 && !SrcSkip(s, len)) return -1;
        return 1;
    }
    if (SrcReadFull(s, frame, len) < len) return 0;
    return len;
}

/* MP4/M4A 播放：按 chunk 顺序读 mdat 里的样本，FAAD2 raw AAC 解码 */
static int PumpMp4(PbPlayer *p, PbSrc *s, Wsola *ws, short *stereo,
                   unsigned char *frame, long long total)
{
    Mp4Info m;
    NeAACDecHandle aac = NULL;
    int sess = SESS_FATAL;
    int idx = 0, chunk = 0, errs = 0, rateNow;

    memset(&m, 0, sizeof(m));
    if (!Mp4Parse(s, &m, total)) {
        if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_FORMAT, 0);
        goto done;
    }
    aac = Mp4OpenAac(&m);
    if (!aac) {
        if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_FORMAT, 0);
        goto done;
    }

    /* 先解出第一帧再建音频设备：HE-AAC 的 SBR 会让输出采样率翻倍，
     * 而 OPENED 之后 UI 可能立刻发续播定位，进度换算必须用最终采样率 */
    {
        int gotOne = 0, tries;
        for (tries = 0; tries < 50 && !gotOne; tries++) {
            NeAACDecFrameInfo fi;
            void *outp;
            int len = Mp4NextSample(&m, s, frame, &idx, &chunk);
            int fr, chs, rate;
            if (p->stop) goto done;
            if (len <= 0) break;
            if (len == 1) continue;
            memset(&fi, 0, sizeof(fi));
            outp = NeAACDecDecode(aac, &fi, frame, (unsigned long)len);
            if (fi.error || !outp || !fi.samples || !fi.channels) continue;
            fr = (int)(fi.samples / fi.channels);
            chs = (int)fi.channels;
            rate = fi.samplerate ? (int)fi.samplerate : m.rate;
            if (!DeviceEnsure(p, rate)) {
                PbEmit(p, PB_EV_ERROR, PB_ERR_DEVICE, 0);
                goto done;
            }
            SetFormatInfo(p, rate, chs, m.kbps, fi.sbr ? L"HE-AAC" : L"AAC");
            rateNow = rate;
            ToStereo((const short*)outp, fr, chs, stereo);
            if (!WsolaPush(p, ws, stereo, fr)) goto done;
            UpdateBuffer(p);
            gotOne = 1;
        }
        if (!gotOne) {
            if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_FORMAT, 0);
            goto done;
        }
    }
    if (m.durMs > 0)
        InterlockedExchange(&p->durMs, (LONG)(m.durMs > 0x7FFFFFFFLL ? 0x7FFFFFFFLL : m.durMs));
    p->curRate = InterlockedCompareExchange(&p->rate, 0, 0);
    PbEmit(p, PB_EV_OPENED, (long long)p->durMs, 0);

    for (;;) {
        int len;
        NeAACDecFrameInfo fi;
        void *outp;
        int fr, ch;

        if (p->stop) { sess = SESS_FATAL; break; }

        /* 倍速变化：把已播内容折算进 seek 基准，进度不跳变（同 MP3 分支） */
        {
            LONG r = InterlockedCompareExchange(&p->rate, 0, 0);
            if (r != p->curRate) {
                LONG64 played = InterlockedCompareExchange64(&p->playedFrames, 0, 0);
                p->seekBaseFrames = p->seekBaseFrames + played * p->curRate / 100;
                InterlockedExchange64(&p->playedFrames, 0);
                p->curRate = r;
            }
        }

        /* 定位：毫秒 → 样本 → chunk 绝对偏移，重建解码器 */
        if (InterlockedExchange(&p->seekReq, 0)) {
            LONG gen = InterlockedCompareExchange(&p->seekGen, 0, 0);
            long long ms = (long long)InterlockedCompareExchange(&p->seekMs, 0, 0);
            int tgt = Mp4IdxForMs(&m, ms);
            int ck = Mp4ChunkOfSample(&m, tgt);
            int ok = 1;

            if (tgt >= m.sampleCount) tgt = m.sampleCount > 0 ? m.sampleCount - 1 : 0;
            if (!SrcSeekAbs(s, m.chOff[ck])) ok = 0;
            if (ok) {
                long long skip = 0;
                int k = m.chFirst[ck];
                for (; k < tgt; k++) skip += m.fixedSize ? m.fixedSize : m.sizes[k];
                if (skip > 0) ok = SrcSkip(s, skip);
            }
            if (InterlockedCompareExchange(&p->seekGen, 0, 0) != gen) continue;
            if (!ok) {
                if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
                break;
            }
            NeAACDecClose(aac);
            aac = Mp4OpenAac(&m);
            if (!aac) {
                if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
                break;
            }
            rateNow = m.rate;
            idx = tgt;
            chunk = ck;
            errs = 0;
            ClearRing(p);
            WsolaReset(ws, ms * (long long)rateNow / 1000);
            p->seekBaseFrames = ms * (long long)rateNow / 1000;
            InterlockedExchange64(&p->playedFrames, 0);
            InterlockedExchange(&p->posMs, (LONG)ms);
            InterlockedExchange(&p->eof, 0);
            InterlockedExchange(&p->ready, 0);
            InterlockedExchange(&p->lastBufPct, -1);
            if (p->sc) {
                StreamCache *sc = (StreamCache*)p->sc;
                long long at = m.chOff[ck];
                p->prebufFrames = ScCoversAbs(sc, at)
                    ? (LONG)((long long)rateNow * 60 / 1000)
                    : (LONG)((long long)rateNow * p->prebufMs / 1000);
                if (p->prebufFrames < 1) p->prebufFrames = 1;
                if (p->prebufFrames > p->ringCap) p->prebufFrames = p->ringCap;
                ScAnchorPlayback(sc, at);
            }
        }

        if (p->paused && !p->isRadio) { Sleep(20); continue; }

        len = Mp4NextSample(&m, s, frame, &idx, &chunk);
        if (len == 0) { sess = SESS_END; break; }
        if (len < 0) {
            if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
            break;
        }
        if (len == 1) continue;

        memset(&fi, 0, sizeof(fi));
        outp = NeAACDecDecode(aac, &fi, frame, (unsigned long)len);
        if (fi.error || !outp || !fi.samples || !fi.channels) {
            if (++errs > 60) {
                if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
                sess = SESS_FATAL;
                break;
            }
            continue;
        }
        errs = 0;
        fr = (int)(fi.samples / fi.channels);
        ch = (int)fi.channels;
        if (fi.samplerate && (int)fi.samplerate != rateNow) {
            if (!DeviceEnsure(p, (int)fi.samplerate)) {
                PbEmit(p, PB_EV_ERROR, PB_ERR_DEVICE, 0);
                sess = SESS_FATAL;
                break;
            }
            rateNow = (int)fi.samplerate;
            SetFormatInfo(p, rateNow, ch, (int)p->kbps, fi.sbr ? L"HE-AAC" : L"AAC");
        }
        ToStereo((const short*)outp, fr, ch, stereo);
        if (!WsolaPush(p, ws, stereo, fr)) { sess = SESS_FATAL; break; }
        UpdateBuffer(p);
    }

done:
    if (aac) NeAACDecClose(aac);
    Mp4Free(&m);
    return sess;
}

/* ================= 最小 HLS（m3u8）支持 =================
 * 电台常见的 HLS 是「媒体播放列表 + MPEG-TS 分片」，TS 里装 ADTS AAC。
 * 这里只做能出声的最小集：master 列表取第一个码流；分片整段拉进内存，
 * 自解 TS（PAT→PMT→音频 PID→PES 重组）后按 ADTS 切帧交给 FAAD2。
 * 直播列表播完就重拉，从上次播过的分片之后接着放；AES-128 加密与 fMP4
 * 分片不支持（报“格式不支持”而不是无声卡住）。 */
typedef struct { unsigned char *buf; int len, cap; } EsBuf;   /* 重组成形的 ES 字节 */
typedef struct { wchar_t url[HLS_URL_MAX]; } HlsSeg;
typedef struct { HlsSeg seg[HLS_SEG_MAX]; int n; int live; } HlsList;
typedef struct {
    int pmtPid;                  /* PAT 里指到的 PMT PID */
    int audioPid;
    int havePmt;                 /* 已从 PMT 找到 ADTS AAC 音轨 */
    unsigned char carry[188];    /* 跨分片的残包 */
    int carryLen;
} TsCtx;

/* 把相对地址按 base 补成绝对地址；失败返回 0 */
static int UrlResolve(const wchar_t *base, const wchar_t *rel, wchar_t *out, int cap)
{
    URL_COMPONENTS uc;
    wchar_t *o = out;
    int left = cap, k, plen, last = -1, i;

    if (!rel || !rel[0] || !base || !base[0] || cap <= 0) return 0;
    if (!_wcsnicmp(rel, L"http://", 7) || !_wcsnicmp(rel, L"https://", 8)) {
        k = (int)wcslen(rel);
        if (k >= cap) return 0;
        memcpy(out, rel, (size_t)(k + 1) * sizeof(wchar_t));
        return 1;
    }
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = uc.dwHostNameLength = uc.dwUrlPathLength = (DWORD)-1;
    if (!WinHttpCrackUrl(base, 0, 0, &uc)) return 0;

    k = (int)uc.dwSchemeLength;
    if (k <= 0 || k >= left - 1) return 0;
    memcpy(o, uc.lpszScheme, (size_t)k * sizeof(wchar_t));
    o += k; left -= k;

    if (rel[0] == L'/' && rel[1] == L'/') {   /* 协议相对：//host/path */
        *o++ = L':'; left--;
    } else {
        if (left < 4) return 0;
        *o++ = L':'; *o++ = L'/'; *o++ = L'/'; left -= 3;
        k = (int)uc.dwHostNameLength;
        if (k <= 0 || k >= left) return 0;
        memcpy(o, uc.lpszHostName, (size_t)k * sizeof(wchar_t));
        o += k; left -= k;
        if (rel[0] != L'/') {                 /* 普通相对路径：补上 base 的目录 */
            plen = (int)uc.dwUrlPathLength;
            for (i = 0; i < plen; i++)
                if (uc.lpszUrlPath[i] == L'/') last = i;
            k = last + 1;
            if (k >= left) return 0;
            if (k > 0) {
                memcpy(o, uc.lpszUrlPath, (size_t)k * sizeof(wchar_t));
                o += k; left -= k;
            }
        }
    }
    k = (int)wcslen(rel);
    if (k >= left) return 0;
    memcpy(o, rel, (size_t)(k + 1) * sizeof(wchar_t));
    return 1;
}

/* 解析播放列表文本。返回 1 成功；2 = master（seg[0] 是码流地址）；-1 失败；
 * -2 加密或格式不支持 */
static int HlsParse(const char *txt, const wchar_t *base, HlsList *out)
{
    const char *q = txt;
    int variant = 0;

    out->n = 0;
    out->live = 1;
    while (*q) {
        char line[2048];
        const char *e = q;
        int len;

        while (*e && *e != '\n') e++;
        len = (int)(e - q);
        if (len > (int)sizeof(line) - 1) len = (int)sizeof(line) - 1;
        memcpy(line, q, (size_t)len);
        line[len] = 0;
        while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == ' ' ||
                           line[len - 1] == '\t'))
            line[--len] = 0;
        q = *e ? e + 1 : e;

        if (!line[0]) continue;
        if (line[0] == '#') {
            if (strstr(line, "#EXT-X-ENDLIST")) out->live = 0;
            else if (strstr(line, "#EXT-X-KEY") && !strstr(line, "METHOD=NONE")) return -2;
            else if (strncmp(line, "#EXT-X-STREAM-INF", 17) == 0) variant = 1;
            continue;
        }
        if (out->n >= HLS_SEG_MAX) break;
        {
            wchar_t *rel = U8ToW(line);
            int ok = rel && UrlResolve(base, rel, out->seg[out->n].url, HLS_URL_MAX);
            free(rel);
            if (!ok) return -1;
            out->n++;
        }
        if (variant) return 2;
    }
    return out->n > 0 ? 1 : -1;
}

/* 读出已打开连接里的整个播放列表正文（几百字节到几 KB） */
static char* HlsReadText(PbSrc *s, DWORD *outLen)
{
    int cap = 8192, len = 0;
    char *buf = (char*)malloc((size_t)cap);
    if (!buf) return NULL;
    for (;;) {
        int r;
        if (len + 4096 >= cap) {
            char *nb;
            if (cap >= HLS_TEXT_MAX) break;
            nb = (char*)realloc(buf, (size_t)cap * 2);
            if (!nb) { free(buf); return NULL; }
            buf = nb; cap *= 2;
        }
        r = SrcRead(s, buf + len, cap - len - 1);
        if (r < 0) { free(buf); return NULL; }
        if (r == 0) break;
        len += r;
    }
    buf[len] = 0;
    *outLen = (DWORD)len;
    return buf;
}

/* ES 追加：返回 1 成功，0 内存不足 */
static int EsAppend(EsBuf *e, const unsigned char *d, int n)
{
    if (n <= 0) return 1;
    if (e->len + n > e->cap) {
        int cap = e->cap ? e->cap : (256 * 1024);
        unsigned char *nb;
        while (cap < e->len + n) cap *= 2;
        nb = (unsigned char*)realloc(e->buf, (size_t)cap);
        if (!nb) return 0;
        e->buf = nb;
        e->cap = cap;
    }
    memcpy(e->buf + e->len, d, (size_t)n);
    e->len += n;
    return 1;
}

/* 从内存 ES 切一个 ADTS 帧；返回帧字节数，0 = 数据不够，-1 = 无同步 */
static int EsAdtsFrame(EsBuf *e, unsigned char *out, int cap)
{
    for (;;) {
        int i = 0, len;
        while (i + 1 < e->len && !(e->buf[i] == 0xFF && (e->buf[i + 1] & 0xF6) == 0xF0)) i++;
        if (i + 1 >= e->len) {
            /* 末尾可能是下一帧头的前半截：留下最后一个 0xFF */
            if (e->len > 0 && e->buf[e->len - 1] == 0xFF) {
                e->buf[0] = 0xFF;
                e->len = 1;
            } else {
                e->len = 0;
            }
            return 0;
        }
        if (i > 0) {
            memmove(e->buf, e->buf + i, (size_t)(e->len - i));
            e->len -= i;
        }
        if (e->len < 7) return 0;
        len = ((e->buf[3] & 3) << 11) | (e->buf[4] << 3) | ((e->buf[5] & 0xE0) >> 5);
        if (len < 7 || len > cap) {
            memmove(e->buf, e->buf + 1, (size_t)(e->len - 1));
            e->len--;
            continue;
        }
        if (e->len < len) return 0;
        memcpy(out, e->buf, (size_t)len);
        memmove(e->buf, e->buf + len, (size_t)(e->len - len));
        e->len -= len;
        return len;
    }
}

/* 单个 TS 包：PAT 找 PMT，PMT 找 ADTS AAC 的 PID，音轨 PES 负载进 ES。
 * 返回 1 正常，0 内存不足 */
static int TsPacket(TsCtx *t, const unsigned char *pkt, EsBuf *es, int *unsup)
{
    int pid = ((pkt[1] & 0x1F) << 8) | pkt[2];
    int pusi = (pkt[1] & 0x40) != 0;
    int afc = (pkt[3] >> 4) & 3;
    int off = 4, plen;
    const unsigned char *pl;

    if (afc & 2) {                 /* 自适应字段：长度字节 + 内容 */
        if (off >= 188) return 1;
        off += 1 + pkt[4];
    }
    if (!(afc & 1) || off >= 188) return 1;
    pl = pkt + off;
    plen = 188 - off;

    if (pid == 0 && pusi) {                       /* PAT */
        int ptr = pl[0], avail = plen - 1 - ptr, slen, p, end;
        const unsigned char *sec;
        if (avail < 12) return 1;
        sec = pl + 1 + ptr;
        if (sec[0] != 0x00) return 1;              /* table_id: PAS */
        slen = ((sec[1] & 0x0F) << 8) | sec[2];
        end = 3 + slen - 4;                        /* 去掉 CRC */
        if (end > avail) end = avail;
        for (p = 8; p + 4 <= end; p += 4) {
            int prog = (sec[p] << 8) | sec[p + 1];
            if (prog != 0) {
                t->pmtPid = ((sec[p + 2] & 0x1F) << 8) | sec[p + 3];
                break;
            }
        }
        return 1;
    }
    if (t->pmtPid > 0 && pid == t->pmtPid && pusi) {   /* PMT */
        int ptr = pl[0], avail = plen - 1 - ptr, slen, p, end, piLen, found = 0;
        const unsigned char *sec;
        if (avail < 12) return 1;
        sec = pl + 1 + ptr;
        if (sec[0] != 0x02) return 1;              /* table_id: TS_program_map */
        slen = ((sec[1] & 0x0F) << 8) | sec[2];
        end = 3 + slen - 4;
        if (end > avail) end = avail;
        piLen = ((sec[10] & 0x0F) << 8) | sec[11];
        p = 12 + piLen;
        while (p + 5 <= end) {
            int type = sec[p];
            int epid = ((sec[p + 1] & 0x1F) << 8) | sec[p + 2];
            int esLen = ((sec[p + 3] & 0x0F) << 8) | sec[p + 4];
            if (type == 0x0F) {                    /* ISO/IEC 13818-7 ADTS AAC */
                t->audioPid = epid;
                found = 1;
                break;
            }
            if (type == 0x03 || type == 0x04 || type == 0x11 || type == 0x81)
                *unsup = type;                     /* MP1/MP2 / LATM / AC-3：本引擎不解 */
            p += 5 + esLen;
        }
        if (found) t->havePmt = 1;
        return 1;
    }
    if (t->havePmt && pid == t->audioPid) {        /* 音轨 PES */
        if (pusi) {
            int hlen;
            if (plen < 9 || pl[0] || pl[1] || pl[2] != 1) return 1;
            hlen = pl[8];
            if (9 + hlen > plen) return 1;
            return EsAppend(es, pl + 9 + hlen, plen - 9 - hlen);
        }
        return EsAppend(es, pl, plen);
    }
    return 1;
}

/* 送一个 TS 分片；返回 1 正常，-1 内存不足 */
static int TsFeed(TsCtx *t, const unsigned char *d, int n, EsBuf *es, int *unsup)
{
    int off = 0;
    unsigned char pkt[188];

    if (t->carryLen > 0) {                        /* 接上上个分片尾部 */
        int need = 188 - t->carryLen;
        if (n < need) {
            memcpy(t->carry + t->carryLen, d, (size_t)n);
            t->carryLen += n;
            return 1;
        }
        memcpy(t->carry + t->carryLen, d, (size_t)need);
        if (t->carry[0] == 0x47 && !TsPacket(t, t->carry, es, unsup)) return -1;
        t->carryLen = 0;
        off = need;
    }
    while (off + 188 <= n) {
        if (d[off] != 0x47) { off++; continue; }  /* 丢同步：逐字节找回 */
        memcpy(pkt, d + off, 188);
        if (!TsPacket(t, pkt, es, unsup)) return -1;
        off += 188;
    }
    t->carryLen = n - off;
    if (t->carryLen > 0) memcpy(t->carry, d + off, (size_t)t->carryLen);
    return 1;
}

/* HLS 播放：逐分片拉取解码。列表播完（直播）就重拉播放列表续播 */
static int PumpHls(PbPlayer *p, PbSrc *s, Wsola *ws, short *stereo,
                   unsigned char *frame)
{
    NeAACDecHandle aac;
    HlsList *lst;
    TsCtx ts;
    EsBuf es;
    wchar_t base[HLS_URL_MAX];
    int sess = SESS_RETRY;
    int opened = 0, inited = 0, errs = 0, rateNow = 0, firstText = 1;
    int pendOff = 0, pendLen = 0;

    memset(&ts, 0, sizeof(ts));
    memset(&es, 0, sizeof(es));
    lst = (HlsList*)malloc(sizeof(*lst));
    aac = AacOpenDec();
    if (!lst || !aac) {
        if (aac) NeAACDecClose(aac);
        free(lst);
        return SESS_FATAL;
    }
    wcsncpy(base, p->url, HLS_URL_MAX - 1);
    base[HLS_URL_MAX - 1] = 0;

    for (;;) {
        char *txt;
        DWORD txtLen = 0;
        int parsed, i, start, played = 0;

        if (p->stop) { sess = SESS_FATAL; goto done; }

        /* 1) 播放列表：首轮复用已打开的连接，之后（直播刷新/重连）重新拉 */
        if (firstText) {
            txt = HlsReadText(s, &txtLen);
            firstText = 0;
            /* 列表已读完：立刻放掉这条连接。后面都走 HttpFetchEx，
             * 它会改写 abortReq 槽位，晚关就会漏掉这个句柄 */
            SrcClose(s);
        } else {
            txt = HttpFetchEx(base, &txtLen, 0, &p->abortReq, NULL, NULL, NULL);
        }
        if (!txt) {
            if (p->stop) { sess = SESS_FATAL; goto done; }
            if (!p->isRadio) {
                PbEmit(p, PB_EV_ERROR, PB_ERR_OPEN, 0);
                sess = SESS_FATAL;
                goto done;
            }
            sess = SESS_RETRY;
            goto done;
        }
        parsed = HlsParse(txt, base, lst);
        free(txt);
        if (parsed == 2) {              /* master 列表：换到第一个码流再拉一次 */
            wchar_t var[HLS_URL_MAX];
            wcsncpy(var, lst->seg[0].url, HLS_URL_MAX - 1);
            var[HLS_URL_MAX - 1] = 0;
            wcsncpy(base, var, HLS_URL_MAX - 1);
            txt = HttpFetchEx(base, &txtLen, 0, &p->abortReq, NULL, NULL, NULL);
            if (!txt) {
                if (p->stop) { sess = SESS_FATAL; goto done; }
                if (!p->isRadio) {
                    PbEmit(p, PB_EV_ERROR, PB_ERR_OPEN, 0);
                    sess = SESS_FATAL;
                    goto done;
                }
                sess = SESS_RETRY;
                goto done;
            }
            parsed = HlsParse(txt, base, lst);
            free(txt);
        }
        if (parsed < 0) {
            if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_FORMAT, 0);
            sess = SESS_FATAL;
            goto done;
        }

        /* 2) 起点：接在上次播过的分片之后；首次或它已滑出窗口则从近边缘起播
         *    （落后 1–2 个分片，既不断音也不至于比直播慢太多） */
        start = lst->n > 2 ? lst->n - 2 : 0;
        if (p->hlsLast[0]) {
            int found = -1;
            for (i = 0; i < lst->n; i++) {
                if (wcscmp(lst->seg[i].url, p->hlsLast) == 0) { found = i + 1; break; }
            }
            if (found >= 0) start = found;
        }

        /* 3) 逐个分片：拉进内存 → 解 TS 成 ES → 切 ADTS 帧解码 */
        for (i = start; i < lst->n; i++) {
            unsigned char *data;
            DWORD dlen = 0;
            int unsup = 0;

            if (p->stop) { sess = SESS_FATAL; goto done; }
            data = (unsigned char*)HttpFetchEx(lst->seg[i].url, &dlen, 0,
                                               &p->abortReq, NULL, NULL, NULL);
            if (!data) {
                if (p->stop) { sess = SESS_FATAL; goto done; }
                if (opened) continue;   /* 单个分片坏了就先跳过，下轮列表里还有 */
                if (!p->isRadio) {
                    PbEmit(p, PB_EV_ERROR, PB_ERR_OPEN, 0);
                    sess = SESS_FATAL;
                    goto done;
                }
                sess = SESS_RETRY;
                goto done;
            }
            if (TsFeed(&ts, data, (int)dlen, &es, &unsup) < 0) {
                free(data);
                if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_FORMAT, 0);
                sess = SESS_FATAL;
                goto done;
            }
            free(data);
            if (unsup) {
                if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_FORMAT, 0);
                sess = SESS_FATAL;
                goto done;
            }
            played = 1;
            wcsncpy(p->hlsLast, lst->seg[i].url, HLS_URL_MAX - 1);
            p->hlsLast[HLS_URL_MAX - 1] = 0;

            for (;;) {                  /* 把 ES 里现成的帧全部解出来 */
                int fl, fromEs = 0;
                unsigned char *useBuf;
                NeAACDecFrameInfo fi;
                void *outp;
                int fr, ch, rate;

                if (p->stop) { sess = SESS_FATAL; goto done; }
                if (pendLen > 0) {      /* 上一帧 Init 吃剩下的尾巴 */
                    useBuf = frame + pendOff;
                    fl = pendLen;
                    pendLen = 0;
                } else {
                    fl = EsAdtsFrame(&es, frame, PB_FRAME_CAP);
                    if (fl <= 0) break;
                    useBuf = frame;
                    fromEs = 1;
                }
                if (fromEs) {           /* 录制/手机中继拿 ADTS 裸帧，与电台裸流一致 */
                    if (p->rawSink)  p->rawSink(p->rawUser, useBuf, fl);
                    if (p->rawRelay) p->rawRelay(p->rawUser2, useBuf, fl);
                }
                if (!inited) {
                    unsigned long sr = 0;
                    unsigned char chs = 0;
                    long consumed = NeAACDecInit(aac, useBuf, (unsigned long)fl, &sr, &chs);
                    if (consumed < 0) {
                        if (++errs > 200) {
                            if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
                            sess = SESS_FATAL;
                            goto done;
                        }
                        continue;
                    }
                    inited = 1;
                    if ((int)consumed < fl) {
                        pendOff = (int)consumed;
                        pendLen = fl - (int)consumed;
                    }
                    continue;
                }
                memset(&fi, 0, sizeof(fi));
                outp = NeAACDecDecode(aac, &fi, useBuf, (unsigned long)fl);
                if (fi.error || !outp || !fi.samples || !fi.channels) {
                    if (++errs > 200) {
                        if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
                        sess = SESS_FATAL;
                        goto done;
                    }
                    continue;
                }
                errs = 0;
                fr = (int)(fi.samples / fi.channels);
                ch = (int)fi.channels;
                rate = fi.samplerate ? (int)fi.samplerate : rateNow;
                if (rate <= 0) rate = 44100;
                if (!opened || rate != rateNow) {
                    if (!DeviceEnsure(p, rate)) {
                        PbEmit(p, PB_EV_ERROR, PB_ERR_DEVICE, 0);
                        sess = SESS_FATAL;
                        goto done;
                    }
                    rateNow = rate;
                    SetFormatInfo(p, rate, ch, 0, fi.sbr ? L"HE-AAC" : L"AAC");
                }
                ToStereo((const short*)outp, fr, ch, stereo);
                if (!WsolaPush(p, ws, stereo, fr)) { sess = SESS_FATAL; goto done; }
                UpdateBuffer(p);
                if (!opened) {
                    opened = 1;
                    p->curRate = InterlockedCompareExchange(&p->rate, 0, 0);
                    InterlockedExchange(&p->durMs, 0);
                    PbEmit(p, PB_EV_OPENED, 0, 0);
                }
            }
        }

        if (!lst->live) { sess = SESS_END; goto done; }  /* 点播型 HLS：播完结束 */
        if (!played && !SleepAbort(p, 800)) { sess = SESS_FATAL; goto done; }
    }

done:
    NeAACDecClose(aac);
    free(es.buf);
    free(lst);
    return sess;
}

static int PumpSession(PbPlayer *p)
{
    PbSrc s;
    Wsola ws;
    short *pcmIn = NULL;
    short *stereo = NULL;
    unsigned char *frame = NULL;
    ma_decoder dec;
    int decInited = 0;
    NeAACDecHandle aac = NULL;
    AacBuf *ab = NULL;
    int codec;
    int sess = SESS_FATAL;
    long long durFrames = 0;
    int kbps = 0;

    memset(&s, 0, sizeof(s));
    memset(&ws, 0, sizeof(ws));
    memset(&dec, 0, sizeof(dec));
    s.owner = p;

    if (!SrcOpen(&s, p->url)) {
        if (p->isRadio && !p->stop) { SrcClose(&s); return SESS_RETRY; }
        if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_OPEN, 0);
        SrcClose(&s);
        return SESS_FATAL;
    }
    InterlockedExchangePointer(&p->abortReq, (PVOID)s.hReq);

    codec = DetectCodec(&s);
    if (codec < 0) {
        SrcClose(&s);
        if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
        return SESS_FATAL;
    }
    SrcMarkContentStart(&s);
    InterlockedExchange(&p->canSeek,
        (!p->isRadio && codec != PB_CODEC_AAC && codec != PB_CODEC_HLS) ? 1 : 0);

    pcmIn = (short*)malloc(4096 * 8 * sizeof(short));
    stereo = (short*)malloc(4096 * 2 * sizeof(short));
    frame = (unsigned char*)malloc(PB_FRAME_CAP);
    if (!pcmIn || !stereo || !frame) { SrcClose(&s); free(pcmIn); free(stereo); free(frame); return SESS_FATAL; }

    p->curRate = InterlockedCompareExchange(&p->rate, 0, 0);

    if (codec == PB_CODEC_MP4) {
        long long total = p->sc ? ScTotalBytes((StreamCache*)p->sc) : s.fileSize;
        int wait;
        /* 长度未知（刚开播，Content-Length 还没到）：等一小会儿，MP4 必须知道总长才能解 box */
        for (wait = 0; total <= 0 && wait < 200 && !p->stop; wait++) {
            Sleep(50);
            if (p->sc) total = ScTotalBytes((StreamCache*)p->sc);
        }
        if (total > 0) {
            sess = PumpMp4(p, &s, &ws, stereo, frame, total);
        } else if (!p->stop) {
            PbEmit(p, PB_EV_ERROR, PB_ERR_OPEN, 0);
        }
    } else if (codec == PB_CODEC_HLS) {
        sess = PumpHls(p, &s, &ws, stereo, frame);
    } else if (codec == PB_CODEC_AAC) {
        unsigned long sr = 0;
        unsigned char chs = 0;
        long consumed;
        int fl, i;
        int aacRate = 0, aacSamples = 0, aacFBytes = 0;
        long long aacDurMs = 0;
        int aacLocal = 0;

        ab = (AacBuf*)calloc(1, sizeof(*ab));
        aac = AacOpenDec();
        if (!ab || !aac) goto cleanup;

        /* 先读到第一帧，完成初始化并拿到真实采样率 */
        fl = AacFrame(&s, ab, frame, PB_FRAME_CAP);
        if (fl <= 0) {
            if (p->isRadio && !p->stop) { sess = SESS_RETRY; goto cleanup; }
            if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
            goto cleanup;
        }
        consumed = NeAACDecInit(aac, frame, (unsigned long)fl, &sr, &chs);
        if (consumed < 0) {
            if (p->isRadio && !p->stop) { sess = SESS_RETRY; goto cleanup; }
            if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
            goto cleanup;
        }

        /* 首帧解码成功后才建音频设备（SBR 会让采样率翻倍）。
         * 开头几帧可能是脏数据，最多尝试 50 帧。 */
        {
            int gotOne = 0;
            int firstLen = (consumed >= 0 && consumed < fl) ? fl - (int)consumed : 0;

            for (i = 0; i < 50 && !gotOne; i++) {
                NeAACDecFrameInfo fi;
                void *outp;
                unsigned char *buf;
                unsigned long blen;
                int fr, rate, ch, fbytes;

                if (p->stop) break;
                if (i == 0) {
                    buf = frame + consumed;
                    blen = (unsigned long)firstLen;
                    fbytes = fl;
                } else {
                    int fl2 = AacFrame(&s, ab, frame, PB_FRAME_CAP);
                    if (fl2 <= 0) break;
                    buf = frame;
                    blen = (unsigned long)fl2;
                    fbytes = fl2;
                }
                if (blen == 0) continue;
                memset(&fi, 0, sizeof(fi));
                outp = NeAACDecDecode(aac, &fi, buf, blen);
                if (fi.error || !outp || !fi.samples || !fi.channels) continue;

                fr = (int)(fi.samples / fi.channels);
                rate = (int)(fi.samplerate ? fi.samplerate : sr);
                ch = (int)fi.channels;
                if (!gotOne) {
                    aacRate = rate;
                    aacSamples = fr;
                    aacFBytes = fbytes;
                }
                ToStereo((const short*)outp, fr, ch, stereo);
                if (!DeviceEnsure(p, rate)) {
                    PbEmit(p, PB_EV_ERROR, PB_ERR_DEVICE, 0);
                    break;
                }
                SetFormatInfo(p, rate, ch, (int)p->kbps,
                              fi.sbr ? L"HE-AAC" : L"AAC");
                if (!WsolaPush(p, &ws, stereo, fr)) break;
                UpdateBuffer(p);
                gotOne = 1;
            }
            if (!gotOne) {
                if (!p->stop) {
                    if (p->isRadio) sess = SESS_RETRY;
                    else PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
                }
                goto cleanup;
            }
            /* 本地 ADTS（电台录音）：按首帧码率线性估算总时长，进度条才能拖 */
            if (!p->isRadio && !p->sc && s.isFile && s.hFile &&
                aacRate > 0 && aacSamples > 0 && aacFBytes > 0) {
                long long bytes = s.fileSize - s.contentBase;
                if (bytes > 0) {
                    long long ms = bytes * (long long)aacSamples * 1000 /
                                   ((long long)aacFBytes * aacRate);
                    if (ms > 0 && ms < 0x7FFFFFFF) {
                        aacDurMs = ms;
                        aacLocal = 1;
                        InterlockedExchange(&p->durMs, (LONG)ms);
                        InterlockedExchange(&p->canSeek, 1);
                    }
                }
            }
            PbEmit(p, PB_EV_OPENED, aacDurMs, 0);
        }

        {
            int errCount = 0;
            for (;;) {
                NeAACDecFrameInfo fi;
                void *outp;
                int fr, ch;
                int fl2;

                if (p->stop) { sess = SESS_FATAL; break; }

                /* 倍速变化：把已播内容折算进 seek 基准，进度不跳变 */
                {
                    LONG r = InterlockedCompareExchange(&p->rate, 0, 0);
                    if (r != p->curRate) {
                        LONG64 played = InterlockedCompareExchange64(&p->playedFrames, 0, 0);
                        p->seekBaseFrames = p->seekBaseFrames + played * p->curRate / 100;
                        InterlockedExchange64(&p->playedFrames, 0);
                        p->curRate = r;
                    }
                }

                /* 本地 ADTS 定位：按总字节 × 进度估算字节位置，找帧头后重建解码器 */
                if (InterlockedExchange(&p->seekReq, 0)) {
                    LONG gen = InterlockedCompareExchange(&p->seekGen, 0, 0);
                    long long ms = (long long)InterlockedCompareExchange(&p->seekMs, 0, 0);
                    long long total = s.fileSize - s.contentBase;
                    long long byte = 0;
                    int ok = 1;
                    if (aacLocal && aacDurMs > 0 && total > 0) {
                        byte = total * ms / aacDurMs;
                        if (byte < 0) byte = 0;
                        if (byte >= total) byte = total - 1;
                        if (!SrcSeekAbs(&s, s.contentBase + byte)) ok = 0;
                        if (ok) {
                            int fl3;
                            ab->len = 0;
                            NeAACDecClose(aac);
                            aac = AacOpenDec();
                            fl3 = aac ? AacFrame(&s, ab, frame, PB_FRAME_CAP) : -1;
                            if (fl3 > 0) {
                                unsigned long sr2 = 0;
                                unsigned char chs2 = 0;
                                ok = NeAACDecInit(aac, frame, (unsigned long)fl3, &sr2, &chs2) >= 0;
                            } else {
                                ok = 0;
                            }
                        }
                        if (InterlockedCompareExchange(&p->seekGen, 0, 0) != gen)
                            continue;          /* 期间又来了新目标，重来 */
                        if (!ok) {
                            if (p->stop) { sess = SESS_FATAL; break; }
                            if (byte + 8192 >= total) {   /* 拖到末尾：按播完处理 */
                                sess = SESS_END;
                                break;
                            }
                            PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
                            sess = SESS_FATAL;
                            break;
                        }
                        ClearRing(p);
                        WsolaReset(&ws, ms * (long long)p->srcRate / 1000);
                        p->seekBaseFrames = ms * (long long)p->srcRate / 1000;
                        InterlockedExchange64(&p->playedFrames, 0);
                        InterlockedExchange(&p->posMs, (LONG)ms);
                        InterlockedExchange(&p->eof, 0);
                        InterlockedExchange(&p->ready, 0);
                        InterlockedExchange(&p->lastBufPct, -1);
                        errCount = 0;
                    }
                    continue;                  /* 跳过的这一帧丢掉，不影响出声 */
                }
                if (p->paused && !p->isRadio) { Sleep(20); continue; }

                fl2 = AacFrame(&s, ab, frame, PB_FRAME_CAP);
                if (fl2 == -2) { sess = SESS_FATAL; break; }
                if (fl2 < 0) { sess = p->isRadio ? SESS_RETRY : SESS_FATAL; break; }
                if (fl2 == 0) { sess = p->isRadio ? SESS_RETRY : SESS_END; break; }

                memset(&fi, 0, sizeof(fi));
                outp = NeAACDecDecode(aac, &fi, frame, (unsigned long)fl2);
                if (fi.error || !outp || !fi.samples || !fi.channels) {
                    if (++errCount > 60) {
                        if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
                        sess = SESS_FATAL;
                        break;
                    }
                    continue;
                }
                errCount = 0;
                fr = (int)(fi.samples / fi.channels);
                ch = (int)fi.channels;
                if (fi.samplerate && (int)fi.samplerate != (int)p->srcRate) {
                    if (!DeviceEnsure(p, (int)fi.samplerate)) {
                        PbEmit(p, PB_EV_ERROR, PB_ERR_DEVICE, 0);
                        sess = SESS_FATAL;
                        break;
                    }
                    SetFormatInfo(p, (int)fi.samplerate, ch, (int)p->kbps,
                                  fi.sbr ? L"HE-AAC" : L"AAC");
                }
                ToStereo((const short*)outp, fr, ch, stereo);
                if (!WsolaPush(p, &ws, stereo, fr)) { sess = SESS_FATAL; break; }
                UpdateBuffer(p);
            }
        }
    } else {
        ma_decoder_config dcfg;
        ma_format fmt;
        ma_uint32 ch = 2, rate = 0;
        const wchar_t *cname = L"MP3";

        dcfg = ma_decoder_config_init(ma_format_s16, 0, 0);
        if (codec == PB_CODEC_MP3) {
            dcfg.encodingFormat = ma_encoding_format_mp3;
            /* dr_mp3 建 seek 点会扫全文件；边下边播时不能扫，否则要等整段下完 */
            if (!p->isRadio && !p->sc) dcfg.seekPointCount = PB_MP3_SEEK_POINTS;
        } else if (codec == PB_CODEC_OGG) {
            dcfg.encodingFormat = ma_encoding_format_vorbis;
        }
        {
            /* 始终给 onSeek：miniaudio 在探测失败路径上会无条件调用它，
             * 传 NULL 会直接崩溃（其已知缺陷），直播用上面的兼容实现。 */
            ma_result ir = ma_decoder_init(DecRead, DecSeek, &s, &dcfg, &dec);
            if (ir != MA_SUCCESS) {
                if (p->isRadio && !p->stop) { sess = SESS_RETRY; goto cleanup; }
                if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
                goto cleanup;
            }
        }
        decInited = 1;
        if (ma_decoder_get_data_format(&dec, &fmt, &ch, &rate, NULL, 0) != MA_SUCCESS || rate == 0) {
            if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
            goto cleanup;
        }
        if (codec == PB_CODEC_FLAC) cname = L"FLAC";
        else if (codec == PB_CODEC_WAV) cname = L"WAV";
        else if (codec == PB_CODEC_OGG) cname = L"OGG";

        if (!p->isRadio && !p->sc) {
            ma_uint64 lenFrames = 0;
            if (ma_decoder_get_length_in_pcm_frames(&dec, &lenFrames) == MA_SUCCESS &&
                lenFrames > 0) {
                durFrames = (long long)lenFrames;
                {
                    long long ms = durFrames * 1000 / (long long)rate;
                    if (ms > 0 && ms < 0x7FFFFFFF) InterlockedExchange(&p->durMs, (LONG)ms);
                    if (s.fileSize > 0 && ms > 0)
                        kbps = (int)((double)s.fileSize * 8.0 / ((double)ms / 1000.0) / 1000.0);
                }
            }
        }
        if (!DeviceEnsure(p, (int)rate)) {
            PbEmit(p, PB_EV_ERROR, PB_ERR_DEVICE, 0);
            goto cleanup;
        }
        SetFormatInfo(p, (int)rate, (int)ch, kbps > 0 ? kbps : (int)p->kbps, cname);
        PbEmit(p, PB_EV_OPENED, (long long)p->durMs, 0);

        for (;;) {
            ma_uint64 got = 0;
            ma_result mr;

            if (p->stop) { sess = SESS_FATAL; break; }

            /* 倍速变化：把已播内容折算进 seek 基准，进度不跳变 */
            {
                LONG r = InterlockedCompareExchange(&p->rate, 0, 0);
                if (r != p->curRate) {
                    LONG64 played = InterlockedCompareExchange64(&p->playedFrames, 0, 0);
                    p->seekBaseFrames = p->seekBaseFrames + played * p->curRate / 100;
                    InterlockedExchange64(&p->playedFrames, 0);
                    p->curRate = r;
                }
            }

            /* seek 请求 */
            if (InterlockedExchange(&p->seekReq, 0)) {
                LONG gen = InterlockedCompareExchange(&p->seekGen, 0, 0);
                long long ms = (LONG)InterlockedCompareExchange(&p->seekMs, 0, 0);
                long long tf = ms * (long long)p->srcRate / 1000;
                ma_uint64 total = 0;
                int done = 0;
                long long byte = -1;   /* 估算出的目标字节位置，<0 表示不适用 */

                if (p->sc) {
                    StreamCache *sc = (StreamCache*)p->sc;
                    long long bytes = ScTotalBytes(sc);
                    long long dur = p->durMs;
                    /* 边下边播：按“总字节 × 进度”估算目标字节，从该处用 Range
                     * 重新拉流并对齐帧头重建解码器。既能跳到还未缓冲的位置，
                     * 也不用让 dr_mp3 从头线性解码（那会静默很久）。
                     * 映射按 CBR 线性估算，VBR 会有一点偏差。 */
                    /* 开播时 durMs 先用的是 RSS 给的时长，常和文件实际对不上
                     * （源站裁剪/加广告后元数据没更新）。差了就是几倍的关系：
                     * 字节落点偏 → 声音实际位置偏，而基准仍按目标 ms 记，
                     * 于是边下边播时字幕比声音跑得快（拖到已缓冲处又正常）。
                     * 有文件内的 Xing/Info 就以文件为准，顺手修正总时长。 */
                    if (dur > 0) {
                        int dm = ScProbeDuration(sc);
                        if (dm > 0 && (dur > dm + 2000 || dur < dm - 2000)) {
                            dur = dm;
                            PbSetDurMs(p, dm);
                        }
                    }
                    if (codec == PB_CODEC_MP3 && dur > 0 && bytes > 0) {
                        /* 片头的 ID3v2（常带封面）不是音频：线性映射必须只按
                         * 音频字节算，否则落点整体偏前 id3×8/码率 秒（约几秒），
                         * 声音比基准早，字幕就抢跑。 */
                        long long id3 = ScId3End(sc, &p->stop);
                        if (id3 < 0 || id3 > bytes / 2) id3 = 0;
                        byte = (long long)(bytes - id3) * ms / dur + id3;
                        if (byte < 0) byte = 0;
                        if (byte >= bytes) byte = bytes - 1;
                        done = StreamSeekRebuild(p, &s, &dec, byte);
                    }
                    /* 兜底：总帧数只能靠扫全文件得到，用已知时长换算 */
                    if (!done && dur > 0)
                        total = (ma_uint64)(dur * p->srcRate / 1000);
                } else {
                    ma_decoder_get_length_in_pcm_frames(&dec, &total);
                }
                /* 等待期间又来了新定位：本次结果作废，回到循环去处理新目标。
                 * 不丢弃的话，声音会先跳到旧目标、预缓冲也继续挂在旧位置上 */
                if (InterlockedCompareExchange(&p->seekGen, 0, 0) != gen)
                    continue;
                if (!done) {
                    if (total > 0 && (ma_uint64)tf > total) tf = (long long)total;
                    done = (ma_decoder_seek_to_pcm_frame(&dec, (ma_uint64)tf) == MA_SUCCESS);
                    if (InterlockedCompareExchange(&p->seekGen, 0, 0) != gen)
                        continue;
                }
                if (done) {
                    ClearRing(p);
                    /* 锚点跟着播放位置走：拖回已缓冲处时，预缓冲从这段的末尾继续；
                     * 不再让旧目标（或它旁边已跑远的下载）继续往后拉 */
                    if (byte >= 0) ScAnchorPlayback((StreamCache*)p->sc, byte);
                    WsolaReset(&ws, tf);
                    p->seekBaseFrames = tf;
                    InterlockedExchange64(&p->playedFrames, 0);
                    InterlockedExchange(&p->posMs, (LONG)ms);
                    InterlockedExchange(&p->eof, 0);
                    InterlockedExchange(&p->ready, 0);
                    InterlockedExchange(&p->lastBufPct, -1);
                    if (byte >= 0) {
                        /* 目标已在缓冲里：门槛降到 60ms，拖回看过的地方立即出声；
                         * 需要联网补的位置仍用原门槛，避免起播抖动 */
                        p->prebufFrames = ScCoversAbs((StreamCache*)p->sc, byte)
                            ? (LONG)((long long)p->srcRate * 60 / 1000)
                            : (LONG)((long long)p->srcRate * p->prebufMs / 1000);
                        if (p->prebufFrames < 1) p->prebufFrames = 1;
                        if (p->prebufFrames > p->ringCap) p->prebufFrames = p->ringCap;
                    }
                }
            }

            /* 电台暂停也继续缓存：RingWrite 满了会自己等，恢复即可出声；
             * 本地文件暂停即停解码，保持短缓冲与操作响应 */
            if (p->paused && !p->isRadio) { Sleep(20); continue; }

            mr = ma_decoder_read_pcm_frames(&dec, pcmIn, PB_MP3_CHUNK, &got);
            if (got > 0) {
                ToStereo(pcmIn, (int)got, (int)ch, stereo);
                if (!WsolaPush(p, &ws, stereo, (int)got)) { sess = SESS_FATAL; break; }
                UpdateBuffer(p);
            }
            if (mr == MA_AT_END || got == 0) {
                sess = p->isRadio ? SESS_RETRY : SESS_END;
                break;
            }
            if (mr != MA_SUCCESS) {
                sess = p->isRadio ? SESS_RETRY : SESS_FATAL;
                if (!p->isRadio && !p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_DECODE, 0);
                break;
            }
        }
    }

cleanup:
    WsolaFree(&ws);
    if (aac) NeAACDecClose(aac);
    free(ab);
    if (decInited) ma_decoder_uninit(&dec);
    SrcClose(&s);
    free(pcmIn);
    free(stereo);
    free(frame);
    return sess;
}

static void DrainAndEnd(PbPlayer *p)
{
    InterlockedExchange(&p->eof, 1);
    if (p->ringFill > 0 && !p->ready) {
        InterlockedExchange(&p->ready, 1);
        PbEmit(p, PB_EV_PLAYING, 0, 0);
    }
    while (!p->stop && p->ringFill > 0) Sleep(20);
    if (!p->stop) PbEmit(p, PB_EV_ENDED, 0, 0);
}

static DWORD WINAPI PumpThread(LPVOID param)
{
    PbPlayer *p = (PbPlayer*)param;
    int attempt = 0;

    for (;;) {
        int r = PumpSession(p);
        if (r == SESS_END) { DrainAndEnd(p); break; }
        if (r != SESS_RETRY || p->stop) break;
        attempt++;
        if (p->maxTries < 0 || (p->maxTries > 0 && attempt > p->maxTries)) {
            if (!p->stop) PbEmit(p, PB_EV_ERROR, PB_ERR_OPEN, 0);
            break;
        }
        PbEmit(p, PB_EV_RECONNECT, attempt, 0);
        if (!SleepAbort(p, p->reconnectDelayMs)) break;
        /* 只有已经出声才丢旧缓冲（避免跳音）；还在预缓冲时保留已填数据，
         * 进度条不清零，续上新连接继续往后填 */
        if (p->ready) {
            ClearRing(p);
            InterlockedExchange(&p->ready, 0);
            InterlockedExchange(&p->lastBufPct, -1);
        }
        InterlockedExchange(&p->eof, 0);
    }

    InterlockedExchange(&p->closed, 1);
    if (p->devInited) { ma_device_uninit(&p->dev); p->devInited = 0; }
    {
        HANDLE th = (HANDLE)InterlockedExchangePointer(&p->th, NULL);
        if (th) CloseHandle(th);
    }
    PbUnref(p);
    return 0;
}

/* ================= 生命周期 ================= */
static void PbUnref(PbPlayer *p)
{
    if (InterlockedDecrement(&p->refs) != 0) return;
    if (p->hData) CloseHandle(p->hData);
    if (p->hSpace) CloseHandle(p->hSpace);
    {
        HANDLE th = (HANDLE)InterlockedExchangePointer(&p->th, NULL);
        if (th) CloseHandle(th);
    }
    DeleteCriticalSection(&p->cs);
    DeleteCriticalSection(&p->csMeta);
    free(p->ring);
    free(p->url);
    free(p);
}

PbPlayer *PbCreate(PbEventCb cb, void *user)
{
    PbPlayer *p = (PbPlayer*)calloc(1, sizeof(PbPlayer));
    if (!p) return NULL;
    p->cb = cb;
    p->user = user ? user : p;   /* 默认把 player 自身交给回调，便于识别旧实例事件 */
    p->refs = 1;
    p->vol = 100;
    p->rate = 100;
    p->curRate = 100;
    p->lastBufPct = -1;
    p->reconnectDelayMs = 2000;
    p->maxTries = 0;
    InitializeCriticalSection(&p->cs);
    InitializeCriticalSection(&p->csMeta);
    p->hData = CreateEventW(NULL, FALSE, FALSE, NULL);
    p->hSpace = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!p->hData || !p->hSpace) {
        if (p->hData) CloseHandle(p->hData);
        if (p->hSpace) CloseHandle(p->hSpace);
        DeleteCriticalSection(&p->cs);
        DeleteCriticalSection(&p->csMeta);
        free(p);
        return NULL;
    }
    return p;
}

void PbDestroy(PbPlayer *p)
{
    PVOID req;
    if (!p) return;
    InterlockedExchange(&p->closed, 1);
    InterlockedExchange(&p->stop, 1);
    req = InterlockedExchangePointer(&p->abortReq, NULL);
    if (req) WinHttpCloseHandle((HINTERNET)req);
    if (p->hData) SetEvent(p->hData);
    if (p->hSpace) SetEvent(p->hSpace);
    PbUnref(p);
}

int PbOpen(PbPlayer *p, const wchar_t *url, int isRadio)
{
    if (!p || !url || !url[0]) return -1;
    if (p->th) return -1;
    p->url = _wcsdup(url);
    if (!p->url) return -1;
    p->isRadio = isRadio ? 1 : 0;
    if (p->prebufMs <= 0)
        p->prebufMs = p->isRadio ? PB_PREBUF_RADIO_MS : PB_PREBUF_FILE_MS;
    InterlockedIncrement(&p->refs);
    p->th = CreateThread(NULL, 0, PumpThread, p, 0, NULL);
    if (!p->th) {
        InterlockedDecrement(&p->refs);
        return -1;
    }
    return 0;
}

/* ================= 控制 ================= */
void PbSetPaused(PbPlayer *p, int paused)
{
    LONG v;
    if (!p) return;
    v = paused ? 1 : 0;
    if (InterlockedExchange(&p->paused, v) != v)
        PbEmit(p, v ? PB_EV_PAUSED : PB_EV_PLAYING, 0, 0);
}

void PbSetStreamCache(PbPlayer *p, void *sc)
{
    if (p) p->sc = sc;
}

int PbIsPaused(PbPlayer *p)
{
    return p ? (int)p->paused : 0;
}

void PbSeekMs(PbPlayer *p, long long ms)
{
    if (!p || ms < 0 || !p->canSeek) return;
    if (ms > 0x7FFFFFFFLL) ms = 0x7FFFFFFFLL;
    /* 立即停掉旧缓冲，UI/字幕也先跟随目标位置；解码线程随后精确落实。 */
    InterlockedExchange(&p->ready, 0);
    InterlockedExchange(&p->lastBufPct, -1);
    InterlockedExchange(&p->seekMs, (LONG)ms);
    InterlockedExchange(&p->posMs, (LONG)ms);
    InterlockedExchange(&p->seekReq, 1);
    InterlockedIncrement(&p->seekGen);   /* 让解码线程放弃正在处理的旧目标 */
    if (p->sc) {
        /* 打断解码线程里可能还卡着的“等旧目标数据”：唤醒 60ms 轮询并
         * 改代次，ScEnsureFrom 会立刻返回，随后按新目标重来 */
        StreamCache *sc = (StreamCache*)p->sc;
        InterlockedIncrement(&sc->seekEpoch);
        if (sc->ev) SetEvent(sc->ev);
    }
    ClearRing(p);
}

void PbSetRate(PbPlayer *p, int percent)
{
    LONG old;
    if (!p) return;
    if (percent < 50) percent = 50;
    if (percent > 300) percent = 300;
    old = InterlockedExchange(&p->rate, (LONG)percent);
    /* 本地文件不能继续播放已经按旧速度生成的缓冲：回到当前内容位置，
     * 用新速度重建短预缓冲，不跳过内容，也不等旧缓冲自然耗尽。 */
    if (old != percent && p->canSeek)
        PbSeekMs(p, PbGetPosMs(p));
}

void PbSetVolume(PbPlayer *p, int percent)
{
    if (!p) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    InterlockedExchange(&p->vol, (LONG)percent);
}

void PbSetMute(PbPlayer *p, int mute)
{
    if (!p) return;
    InterlockedExchange(&p->mute, mute ? 1 : 0);
}

void PbSetPcmSink(PbPlayer *p, PbPcmFn fn, void *user)
{
    if (!p) return;
    p->pcmSink = fn;
    p->pcmUser = user;
}

void PbSetRawSink(PbPlayer *p, PbRawFn fn, void *user)
{
    if (!p) return;
    p->rawSink = fn;
    p->rawUser = user;
}

void PbSetRawRelay(PbPlayer *p, PbRawFn fn, void *user)
{
    if (!p) return;
    p->rawRelay = fn;
    p->rawUser2 = user;
}

void PbSetBufferMs(PbPlayer *p, int ms)
{
    if (!p) return;
    if (ms > 0 && ms < 30000) p->prebufMs = ms;
}

/* 电台环形容量：DeviceEnsure 建缓冲时读取，需在开播前设置 */
void PbSetRingMs(PbPlayer *p, int ms)
{
    if (!p) return;
    if (ms < 1000) ms = 1000;
    if (ms > 30000) ms = 30000;
    p->ringMs = ms;
}

void PbSetReconnect(PbPlayer *p, int delayMs, int maxTries)
{
    if (!p) return;
    if (delayMs < 0) delayMs = 0;
    if (delayMs > 60000) delayMs = 60000;
    if (maxTries < -1) maxTries = -1;   /* -1 = 不重连 */
    p->reconnectDelayMs = delayMs;
    p->maxTries = maxTries;
}

/* ================= 查询 ================= */
long long PbGetPosMs(PbPlayer *p)
{
    return p ? (long long)p->posMs : 0;
}

long long PbGetDurMs(PbPlayer *p)
{
    return p ? (long long)p->durMs : 0;
}

void PbSetDurMs(PbPlayer *p, long long ms)
{
    if (!p || ms <= 0) return;
    if (ms > 0x7FFFFFFFLL) ms = 0x7FFFFFFFLL;
    InterlockedExchange(&p->durMs, (LONG)ms);
}

int PbGetBuffering(PbPlayer *p)
{
    LONG v;
    if (!p) return 0;
    if (p->ready) return 100;
    v = p->lastBufPct;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    return (int)v;
}

/* 环形缓冲里还有多少毫秒可播（按时钟）。倍速下按实际消耗速度计时。 */
int PbGetBufferedMs(PbPlayer *p)
{
    int frames, rate;
    if (!p) return 0;
    rate = (int)p->srcRate;
    if (rate <= 0) return 0;
    EnterCriticalSection(&p->cs);
    frames = p->ringFill;
    LeaveCriticalSection(&p->cs);
    if (frames < 0) frames = 0;
    return (int)((long long)frames * 1000 / rate);
}

void PbGetFormat(PbPlayer *p, int *rate, int *ch, int *kbps,
                 wchar_t *codec, int codecCap)
{
    if (!p) return;
    if (rate) *rate = (int)p->srcRate;
    if (ch) *ch = (int)p->srcCh;
    if (kbps) *kbps = (int)p->kbps;
    if (codec && codecCap > 0) {
        EnterCriticalSection(&p->csMeta);
        wcsncpy(codec, p->codec, (size_t)codecCap - 1);
        codec[codecCap - 1] = 0;
        LeaveCriticalSection(&p->csMeta);
    }
}

int PbGetIcyTitle(PbPlayer *p, wchar_t *out, int cap)
{
    if (!p || !out || cap <= 0) return 0;
    EnterCriticalSection(&p->csMeta);
    wcsncpy(out, p->icyTitle, (size_t)cap - 1);
    out[cap - 1] = 0;
    LeaveCriticalSection(&p->csMeta);
    return out[0] ? 1 : 0;
}

int PbGetIcyName(PbPlayer *p, wchar_t *out, int cap)
{
    if (!p || !out || cap <= 0) return 0;
    EnterCriticalSection(&p->csMeta);
    wcsncpy(out, p->icyName, (size_t)cap - 1);
    out[cap - 1] = 0;
    LeaveCriticalSection(&p->csMeta);
    return out[0] ? 1 : 0;
}

void PbGetIcyInfo(PbPlayer *p, PbIcyInfo *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!p) return;
    EnterCriticalSection(&p->csMeta);
    wcsncpy(out->name, p->icyName, 127);
    wcsncpy(out->desc, p->icyDesc, 255);
    wcsncpy(out->genre, p->icyGenre, 63);
    wcsncpy(out->home, p->icyHome, 255);
    LeaveCriticalSection(&p->csMeta);
}

