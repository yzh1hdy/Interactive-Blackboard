// iBoard.cpp : Win32 白板主程序：Direct2D/D3D11/DXGI/DirectComposition 呈现、帧延迟对象驱动的帧调度、双窗口显隐、输入路由    
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define INITGUID
#include "framework.h"
#include "iBoard.h"
#include "Board.h"
#include "Ui.h"
#include "Renderer.h"
#include "FrameScheduler.h"
#include "DCompWindow.h"
#include "Diagnostics.h"
#include "CameraCapture.h"
#include "Apng.h"
#include "RemoteBoard.h"
#include <d2d1effects.h>
#include <gdiplus.h>   // 退出密码键盘（独立分层窗口，与主渲染设备隔离）
#include <windowsx.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <timeapi.h>
#include <tlhelp32.h>   // 进程快照（PPT/希沃检测）
#include <oleauto.h>    // COM 晚期绑定 IDispatch（PowerPoint 自动化）
#include <objbase.h>    // CoTaskMemFree（MFTEnumEx 枚举结果释放）
#include <ocidl.h>     // IPropertyBag2 / PROPBAG2（WIC 编码参数）
#include <mmsystem.h>   // MCI 计时器提示音（mp3 循环播放）
#include <hidsdi.h>     // HidD_GetPreparsedData（Raw Input 触控 HID 解析）
#include <hidpi.h>      // HidP_* 用法值解析
#include <cwctype>      // towlower（进程名/应用名小写归一化）
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wrl/client.h>
#include <memory>
#include <string>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cfloat>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <list>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <sstream>
#include <fstream>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfuuid.lib")

#define WM_TRAYICON        (WM_USER + 1)
#define WM_PPT_KEY_POLL    (WM_USER + 2)  // 键盘钩子观察到放映翻页键后，回主线程轮询页码
#define WM_ZORDER_REPAIR   (WM_APP + 2)
#define WM_REMOTE_NOTICE   (WM_APP + 3)
#define WM_IB_OPEN_VIDEO   (WM_APP + 4)  // 本进程内异步打开视频展台模式
#define IDM_RESTART        1001
#define IDM_TRAY_EXIT      1002

// 动画源 ID（FrameScheduler 位标志）
enum AnimId : unsigned {
    ANIM_HIGHLIGHT = 0,  // 工具栏选中滑块
    ANIM_MENU      = 1,  // 菜单浮入/浮出
    ANIM_FADE      = 2,  // 主窗/展开按钮淡入淡出与滑动
    ANIM_CLEAR     = 3,  // 滑动清空渐隐渐模糊
    ANIM_LOTTERY   = 4,  // 抽学号渐入/渐隐
    ANIM_SPLASH    = 5,  // 开场 APNG 动图播放与末秒渐隐
    ANIM_TOOLBAR   = 6,  // PPT 工具栏展开/收起联动动画
    ANIM_ALBUM     = 7,  // 视频模式相册面板滑入动画
    ANIM_VIDEO_MODAL = 8, // 清空相册/退出视频弹窗缩放渐变动画
};

static constexpr UINT IDT_DEFER_LOAD    = 6;  // 首帧后延迟加载大图标（一次性）
static constexpr UINT IDT_LOTTERY_AUTO  = 2;  // 抽学号 1 秒自动关闭（一次性）
static constexpr UINT IDT_BTN_TOPMOST   = 7;  // UIAccess 超级置顶每 2s 兜底刷新一次
static constexpr UINT IDT_TRAY_RETRY    = 8;  // 托盘图标创建失败后的延迟重试
static constexpr UINT IDT_PAGE_TURN_CHECK = 9;  // 翻页模式进程检测（每 1s）
static constexpr UINT IDT_PPT_EXIT_COLLAPSE = 10; // 退出放映后延时自动收起（一次性）
static constexpr UINT IDT_PPT_SLIDE_RETRY = 11;  // 翻页后页码多轮复探
static constexpr UINT IDT_FOCUS_CHECK     = 12;  // 穿透期周期性把焦点交还下层窗口
static constexpr UINT IDT_PPT_EXIT_CHECK  = 13;  // 点退出后短延时复探放映是否已结束（一次性）
static constexpr UINT IDT_TIMER_TICK      = 14;  // 计时器倒计时/结束闪烁节拍
static constexpr UINT IDT_VIDEO_POLL     = 15;  // 视频模式探测新摄像头帧（不占用常驻动画帧循环）
static constexpr UINT IDT_REMOTE_SYNC    = 16;  // 热点协同：活动笔画 60Hz 增量同步
static constexpr UINT IDT_REMOTE_CONTROL = 17;  // 远程控制：主机画面推流（约 60Hz）
static constexpr UINT IDT_WINDOW_FADE    = 18;  // 主窗/按钮淡入淡出兜底节拍（16ms）
static constexpr UINT VIDEO_POLL_MS      = 1;   // 不人为封顶采集帧率；仅在新帧到达时请求合成

// ---------- 渲染设备与帧调度 ----------
static Renderer          g_renderer;
static GraphicsResources g_res(&g_renderer);
static FrameScheduler    g_scheduler;
static ZOrderManager     g_zorder;
static UINT              g_msgOpenVideo = 0; // RegisterWindowMessage：跨实例异步打开展台（避免 WM_COPYDATA 被 UIPI 拦截）
static constexpr wchar_t kOpenVideoMsgName[] = L"iBoard.OpenVideoBooth.9A4E2";
ZOrderManager* g_zorderInstance = &g_zorder; // WinEventHook 回调定位实例

static RenderSurface g_boardSurface; // 主窗口：flip-model 交换链 + DComp visual
static RenderSurface g_btnSurface;   // 展开按钮：独立 DComp visual 层

// GPU 分层缓存：已提交笔迹层 / 进行中笔画层（CPU 模型在 BoardState，此处为可重建缓存）
static ComPtr<ID2D1Bitmap1> g_strokesLayer;
static ComPtr<ID2D1Bitmap1> g_liveLayer;
static unsigned g_bufferVersion = 0;
static unsigned g_liveVersion = 0;

// 展台模式：摄像头采集器 + 最新帧上传到的 D2D 位图
static CameraCapture g_camera;
static ComPtr<ID2D1Bitmap1> g_videoBmp;
static int g_videoBmpW = 0, g_videoBmpH = 0;
static uint64_t g_videoSeq = 0;
static int g_videoBmpRot = -1;

// 屏幕视图缓存。局部书写帧不再为每个触点重放全部历史矢量笔迹，
// 静态照片也只在照片/视图变化时做一次高质量缩放
struct ViewCacheKey {
    int w = 0, h = 0;
    bool videoActive = false;
    int albumViewIndex = -1;
    int videoWidth = 0, videoHeight = 0, videoRotation = 0;
    int albumPanelW = 0;
    float videoScale = 1.f, videoTX = 0.f, videoTY = 0.f;
    float panX = 0.f, panY = 0.f;
    bool operator==(const ViewCacheKey& o) const {
        return w == o.w && h == o.h && videoActive == o.videoActive &&
               albumViewIndex == o.albumViewIndex && videoWidth == o.videoWidth &&
               videoHeight == o.videoHeight && videoRotation == o.videoRotation &&
               albumPanelW == o.albumPanelW && videoScale == o.videoScale && videoTX == o.videoTX && videoTY == o.videoTY &&
               panX == o.panX && panY == o.panY;
    }
};
struct CommittedViewCache {
    ComPtr<ID2D1Bitmap1> bmp;
    ViewCacheKey key;
    unsigned version = 0;
    bool valid = false;
};
static CommittedViewCache g_committedViewCache;
static ComPtr<ID2D1Bitmap1> g_liveFrameCache;
static int g_liveFrameCacheW = 0, g_liveFrameCacheH = 0;
static ComPtr<ID2D1Bitmap1> g_photoViewCache;
static ViewCacheKey g_photoViewKey;
static const ID2D1Bitmap1* g_photoViewSource = nullptr;
static bool g_photoViewValid = false;
static bool g_liveFullRefreshPending = false;

// 视频模式附加 UI（对齐参考 01app-album.js）：相机工具条图标、相册、退出确认 
static ComPtr<ID2D1Bitmap1> g_camIcons[3];       // 退出 / 拍照 / 相册
static ComPtr<ID2D1Bitmap1> g_camIconsDark[3];  // 浅色工具栏上的反色版本
static const wchar_t* kCamIconFiles[3] = { L"退出.png", L"拍照.png", L"相册.png" };
static ComPtr<ID2D1Bitmap1> g_videoPopupBmp; // resources/popwin.png
static double g_videoModalAnimStart = 0.0;
static bool g_videoModalClosing = false;
static int g_videoModalKind = 0;       // 0=无，1=退出视频，2=清空相册
static float g_videoModalAlpha = 0.f;
static float g_videoModalScale = 0.92f;
static float g_videoModalCloseFromAlpha = 1.f;
static float g_videoModalCloseFromScale = 1.f;
static constexpr double kVideoModalAnimMs = 220.0;

// 相册照片（持久化在 exe\album）；缩略图按需懒加载，24 张 LRU 缓存
struct AlbumPhoto { std::wstring path; std::wstring label; };
static std::vector<AlbumPhoto> g_photos;
static std::unordered_map<std::wstring, ComPtr<ID2D1Bitmap1>> g_thumbs;
static std::list<std::wstring> g_thumbLru;
static std::unordered_set<std::wstring> g_thumbFailed;
static ComPtr<ID2D1Bitmap1> g_photoBmp;          // 正在全屏查看的照片
static double g_albumAnimStart = 0.0;            // 面板滑入动画起始时刻（0=无动画）
static bool g_albumAnimActive = false;
// 相册列表触屏/鼠标拖动滚动：按下记录起点与初始偏移，抬起时位移很小才视为点按
static bool g_albumDrag = false;
static POINT g_albumDragPt{ 0, 0 };
static float g_albumDragScroll = 0.f;
static int g_albumDragIndex = -1;

// 视频视图平移/缩放交互状态（鼠标工具拖动 + 双指捏合）
static bool g_videoPanning = false;
static POINT g_videoPanGrab{ 0, 0 };
static float g_videoPanGrabTX = 0.f, g_videoPanGrabTY = 0.f;
struct VideoTouchState { POINT p; };
static std::unordered_map<UINT32, VideoTouchState> g_videoTouchPts;
static double g_videoPinchBase = 0.0;            // 双指起始距离
static float g_videoPinchBaseScale = 1.f;       // 捏合起始时的视图缩放
static float g_videoPinchLastMidX = 0.f, g_videoPinchLastMidY = 0.f; // 上一帧双指中点
static double g_videoPinchFilteredDist = 0.0;   // 距离低通滤波，屏蔽触点 1px 级手抖
static float g_videoPinchFilteredMidX = 0.f, g_videoPinchFilteredMidY = 0.f;
static double g_videoPinchLastMs = 0.0;

// 开场动图：APNG 在后台线程完成逐帧解码/缩放/预乘/透明度烘焙，渲染线程只取帧上传
static Apng g_splash;
static ComPtr<ID2D1Bitmap1> g_splashBmp;
static bool g_splashActive = false;
static double g_splashStart = 0.0;
static int g_splashW = 0, g_splashH = 0;
// 开场动图整体透明度：偏低让白板/笔迹透出，避免被不透底的开场 PNG 一直盖住无法绘图
static constexpr float kSplashBaseAlpha = 0.10f;
// 开场动图显示缩放：缩小展示，降低视觉遮挡与上传/采样开销
static constexpr float kSplashScale = 0.5f;

// 离屏图层比窗口四周各留 kLayerMargin 的虚拟边距：世界坐标可落在窗口范围之外，
// 拖动画布后仍能在可见区域任意坐标落笔画图，不会被图层位图边界裁掉。
// 边距过大时两张离屏图层（BGRA）常驻内存翻倍；512px 已足够覆盖日常画布拖动与越界笔迹
static constexpr int kLayerMargin = 512;
static int g_layerOX = kLayerMargin;   // 世界原点在图层位图中的 x 偏移
static int g_layerOY = kLayerMargin;   // 世界原点在图层位图中的 y 偏移
static int g_layerVW = 0;              // 图层位图宽（世界 + 左右边距）
static int g_layerVH = 0;              // 图层位图高（世界 + 上下边距）

// 纯绘图局部更新：本帧增量笔迹在离屏图层坐标下的脏矩形；有效时帧节拍可走脏矩形呈现，
// 只重画/提交笔迹经过的区域，区域外沿用上一帧后台缓冲内容。
// g_liveDirtyRect 为全量并集（工具栏相交检测/单矩形路径）；
// g_liveDirtyRects 为各活动笔画各自的独立脏矩形（多脏矩形呈现路径）。
static bool g_liveDirtyValid = false;
static RECT g_liveDirtyRect{ 0, 0, 0, 0 };
static std::vector<RECT> g_liveDirtyRects;
// 上一交互帧新产生的屏幕坐标脏区。双后台缓冲交替呈现时，当前缓冲落后一帧，
// 必须把上一帧与本帧变化一起重绘，否则旧预测圆头/旧末段会隔帧残留。
static std::vector<RECT> g_prevLivePresentRects;
static bool g_prevLivePresentValid = false;

// 滑动清空动画：动画开始时生成一次半分辨率快照，后续仅更新 blur radius；
// 整体透明度由 PushLayer 的 opacity 控制（D2D 无独立 Opacity effect）
static ComPtr<ID2D1Bitmap1> g_clearSnapshot;
static ComPtr<ID2D1Effect>  g_clearBlurFx;

// ---------- 业务状态 ----------
static BoardState g_state;
static RemoteBoard::Server g_remote;
static bool g_remoteSyncDirty = false;
static bool g_remoteLiveDirty = false;
static UINT32 g_nextRemotePointer = 0xF0000000;
static std::unordered_map<std::string, UINT32> g_remoteSessions;
static std::unordered_map<UINT32, UINT32> g_remoteOwners;
static std::unordered_map<std::string, size_t> g_remoteLiveSent;
static UINT64 g_remoteLastFullMs = 0;
static UINT64 g_remoteLastLiveMs = 0;
static std::unordered_set<UINT32> g_remoteControlClients;
static UINT64 g_remoteLastControlFrameMs = 0;

// ---------- 虚拟指针（远程控制输入） ----------
// 早期实现用 InjectTouchInput 把网页触点注入系统触控队列，但在部分系统/驱动组合下
// 注入会被系统吞掉：网页端点得再准，主机端也毫无反应。这里改为进程内虚拟指针：
// 网页触点直接映射成一个 Pointer id，走与真实触屏完全相同的 PointerDown/Move/Up
// 通道，绕开系统输入队列，既保证响应也天然支持多指。
static constexpr UINT32 kVirtualPointerBase = 0xF8000000; // 与协同书写的远程会话区间错开
static std::unordered_map<UINT32, POINT> g_virtualPointers; // pointerId -> 客户区坐标
static UINT32 g_nextVirtualPointer = kVirtualPointerBase + 1;

static bool IsVirtualPointer(UINT32 id) { return id >= kVirtualPointerBase; }

static UINT32 AllocateVirtualPointer()
{
    for (UINT32 attempts = 0; attempts < 4096; ++attempts) {
        UINT32 candidate = g_nextVirtualPointer++;
        if (g_nextVirtualPointer < kVirtualPointerBase) g_nextVirtualPointer = kVirtualPointerBase + 1;
        if (!g_virtualPointers.count(candidate)) return candidate;
    }
    return 0;
}

struct RemoteTouchBinding {
    UINT32 clientId = 0;
    UINT32 pointerId = 0;
};
static std::unordered_map<std::string, RemoteTouchBinding> g_remoteTouchIds;

static UiLayout   g_layout;

// 图片资源（D2D 位图，设备相关；设备重建后由 RebuildGpuContent 重载）
static ComPtr<ID2D1Bitmap1> g_icons[6];
static ComPtr<ID2D1Bitmap1> g_iconsDark[6];
static ComPtr<ID2D1Bitmap1> g_navIcons[2];
// PPT 批注模式下替换“更多”按钮的“收起工具栏”图标（含浅色栏反色变体）
static ComPtr<ID2D1Bitmap1> g_collapseIcon;
static ComPtr<ID2D1Bitmap1> g_collapseIconDark;
static ComPtr<ID2D1Bitmap1> g_expandBmp;
static ComPtr<ID2D1Bitmap1> g_aboutLogo;
static ComPtr<ID2D1Bitmap1> g_barBmp;
static ComPtr<ID2D1Bitmap1> g_lotteryImage;
static ComPtr<ID2D1Bitmap1> g_lotteryScaled;
static int g_lotteryScaledW = 0, g_lotteryScaledH = 0;
static double g_lotteryFadeStart = 0;
static bool g_lotteryClosing = false;

// 计时器全屏覆盖层：运行时时钟/剩余时间、辉光离屏缓存、结束闪烁起点
static double g_timerEndMs = 0.0;
static double g_timerFlashStart = 0.0;
static std::wstring g_timerText;
static ComPtr<ID2D1Bitmap1> g_timerGlowSrc;
static ComPtr<ID2D1Bitmap1> g_timerGlowBmp;
static std::wstring g_timerGlowKey;
static int g_timerGlowW = 0, g_timerGlowH = 0;
static std::wstring g_timerAlertPath;

// 计时器配色：纯黑底 + #719EFF 文字（先于渲染函数定义，供主帧预生成辉光引用）
static const ColorU kTimerAccent(255, 113, 158, 255);      // #719EFF
static const ColorU kTimerAccentDim(140, 113, 158, 255);   // 同色低透明描边
static const ColorU kTimerPanel(255, 20, 20, 20);
static const ColorU kTimerInput(255, 28, 28, 28);

// 退出密码验证键盘：独立置顶分层窗口（GDI+ 渲染，与主渲染设备隔离）
static bool g_keyboardOpen = false;
static std::wstring g_keyboardInput;
static Gdiplus::Bitmap* g_keyboardBmp = nullptr;
static HWND g_hKeyboard = nullptr;
static HHOOK g_kbLLHook = nullptr;  // 低级键盘钩子：观察放映键翻页后即时轮询页码
static HDC g_kbDibDC = nullptr;
static HBITMAP g_kbDibBmp = nullptr;
static void* g_kbDibBits = nullptr;
static constexpr const wchar_t* kExitCode = L"0721";
static ULONG_PTR g_gdiplusToken = 0;
static Gdiplus::PrivateFontCollection* g_gdipFonts = nullptr;

static POINT g_mouse{ 0, 0 };

static HWND g_hBoard = nullptr;
static HWND g_hBtn = nullptr;
// 穿透开启时，覆盖在各工具栏/按钮上方的独立点击接收窗（主窗此时整体 WS_EX_TRANSPARENT）。
// 每个豁免区对应一个独立覆盖窗（对齐参考 CreateToolbarInputOverlays：主工具栏 + 左下/右下
// 翻页工具栏 + 希沃抽学号按钮），互不合并成大包围盒，避免两区之间的空隙被误拦截。
struct OverlayEntry { HWND hwnd = nullptr; Rect r{ 0, 0, 0, 0 }; };
static std::vector<OverlayEntry> g_overlays;
// 穿透开启前最近持有前台焦点的外部窗口，作为交还焦点的首选目标（对齐参考 _previousForegroundWindow）
static HWND g_prevExternalFg = nullptr;
static HINSTANCE g_hInstance = nullptr;
static HANDLE g_hMutex = nullptr;
static bool g_expanded = true;
static bool g_boardVisible = false;
static bool g_shuttingDown = false;

// 托盘图标
static NOTIFYICONDATAW g_tray = {};
static HICON g_trayIcon = nullptr;
static HMENU g_trayMenu = nullptr;

// 显示器刷新率（有理数，支持 59.94/119.88 等非整数刷新率）
static double g_refreshNum = 60.0, g_refreshDen = 1.0;

// 显示器刷新率是提交上限：无帧需求时完全空闲，有输入时也不越过该上限。
static HANDLE g_hThrottle = nullptr;

// Win32 Pointer 多点触控：每个触点拥有独立笔画/擦除路径，避免共享 lastPt 串线
struct PointerStrokeSession {
    bool erasing = false;
    bool megaEraser = false;
    float eraserRadius = 25.f; // 屏幕半径；视频缩放在实际擦除时再折算
    std::shared_ptr<Stroke> stroke;
    std::vector<Pt> erasePath;
    // 每个本地触点独立累积擦除撤销，多个橡皮/大橡皮互不覆盖记录
    std::vector<UndoEntry::EraseEntry> eraseEntries;
    Pt last{0, 0};
    size_t drawnCount = 0; // 已光栅化进 live 层的点数（增量绘制用）
    bool rawFed = false;   // 已绑定原始 HID 触点：采样点由 Raw Input 路径直接喂入
    UINT32 rawCid = 0;     // 绑定的 HID Contact ID
    // 热点远程橡皮会话独立记录撤销，避免多台设备共享本地擦除撤销栈
    std::vector<UndoEntry::EraseEntry> remoteEraseEntries;
    float remoteRadius = 25.f;
    bool remote = false;
};
static std::unordered_map<UINT32, PointerStrokeSession> g_pointerSessions;
static void RefreshMegaEraserState()
{
    g_state.isMegaEraser = false;
    for (const auto& kv : g_pointerSessions) {
        if (kv.second.megaEraser) { g_state.isMegaEraser = true; break; }
    }
}
// 普通模式画布手势只绑定一个触点；其余同时按下的手指不改变锚点或结束手势。
static UINT32 g_canvasGesturePointer = 0;
// 视频模式（摄像头、本地照片及全部工具场景）和全局多指书写均只画真实采样，
// 不计算或显示预测尾部，避免多触点预测历史与旧尾部脏区增加帧开销。
static bool UseInkPrediction()
{
    size_t physicalSessions = 0;
    for (const auto& kv : g_pointerSessions)
        if (kv.first < 0xF0000000) ++physicalSessions;
    return !g_state.videoActive && !g_state.multiFinger && physicalSessions <= 1;
}
// 当前鼠标主笔画已绘制进 live 层的点数（增量绘制用）
static size_t g_currentLiveDrawn = 0;

// 鼠标实时尾部：模型点使用 WM_MOUSEMOVE 坐标；预测锚点在输入事件中同步取一次物理光标，
// 渲染阶段不再重复采样，避免消息/渲染排队后尾部停在上一帧。
struct LiveStrokeState {
    Pt currentCursor{ 0, 0 };     // 最新输入/物理笔尖位置（逻辑坐标）
    Pt prevCursor{ 0, 0 };        // 上一帧笔尖位置（脏矩形需覆盖旧尾部残留）
    Pt lastRenderCursor{ 0, 0 };  // 上一次用于速度估计的物理位置
    Pt velocity{ 0, 0 };          // 平滑后的速度（逻辑 px/s）
    Pt predicted{ 0, 0 };         // 曲线拟合预测的下一采样位置
    Pt prevPredicted{ 0, 0 };     // 上一帧预测位置，下一帧必须重绘覆盖
    double lastRenderSec = 0.0;   // 上一次物理位置采样时刻
    std::vector<Pt> fitPts;       // 最近真实光标采样，预测点绝不写入历史
    std::vector<double> fitTimes;
    bool hasCursor = false;
    bool hasPrevPredicted = false;
};
static LiveStrokeState g_liveState;

// One Euro Filter：低速用低截止频率抑制触点抖动，速度升高后自动减小平滑，
// 避免固定强度卡尔曼在快画时拖尾。滤波结果只用于预测，真实 HID 坐标直接入模。
struct OneEuroAxis {
    double x = 0, dx = 0, lastRaw = 0;
    bool init = false;
    static constexpr double MIN_CUTOFF = 1.2; // Hz：静止/慢画平滑强度，调小更稳但更拖
    static constexpr double BETA = 0.018;     // 速度增益：调大快画更跟手、噪声也更明显
    static constexpr double D_CUTOFF = 1.0;   // Hz：速度估计平滑，通常固定为 1
    static double Alpha(double cutoff, double dt)
    {
        double tau = 1.0 / (2.0 * 3.14159265358979323846 * cutoff);
        return 1.0 / (1.0 + tau / dt);
    }
    double Update(double z, double dt)
    {
        if (!init) { x = lastRaw = z; dx = 0; init = true; return x; }
        dt = std::clamp(dt, 0.0002, 0.05);
        double rawDx = (z - lastRaw) / dt;
        lastRaw = z;
        double ad = Alpha(D_CUTOFF, dt);
        dx = ad * rawDx + (1.0 - ad) * dx;
        double cutoff = MIN_CUTOFF + BETA * std::abs(dx);
        double a = Alpha(cutoff, dt);
        x = a * z + (1.0 - a) * x;
        return x;
    }
    double Predict(double aheadSec) const { return x + dx * aheadSec; }
};
struct TouchFilter {
    OneEuroAxis ax, ay;
    double lastT = -1.0;
    Pt Update(Pt z, double tSec)
    {
        double dt = (lastT < 0.0) ? 0.008 : (tSec - lastT);
        lastT = tSec;
        return { (float)ax.Update(z.x, dt), (float)ay.Update(z.y, dt) };
    }
    Pt Predict(double aheadSec) const
    {
        return { (float)ax.Predict(aheadSec), (float)ay.Predict(aheadSec) };
    }
    void Reset() { ax = OneEuroAxis{}; ay = OneEuroAxis{}; lastT = -1.0; }
};
// 每个原始触点（Contact ID）的滤波与绑定状态
struct RawTouchState {
    TouchFilter filter;
    bool bound = false;          // 已绑定到某个 pointer 会话
    UINT32 boundPtr = 0;         // 绑定的 WM_POINTER pointerId
    Pt pred{ 0, 0 };             // 唯一允许显示的临时预测点
    Pt prevPred{ 0, 0 };         // 上一帧预测位置，用于清除旧预测末端
    std::vector<Pt> fitPts;      // One Euro 滤波采样，仅用于估计报告间隔
    std::vector<double> fitTimes;
    std::vector<Pt> rawPts;      // 原始真实采样，用于触屏速度/方向预测
    std::vector<double> rawTimes;
    bool hasPred = false;
    bool hasPrevPred = false;
};
static std::unordered_map<UINT32, RawTouchState> g_rawTouch;

// 只把真实采样加入拟合历史。预测点始终独立于模型，下一次真实采样到来后
// 自动替换旧预测，不会让误差逐帧累积。
static void AddCurveSample(std::vector<Pt>& pts, std::vector<double>& times,
                           Pt p, double t)
{
    if (!times.empty() && t - times.back() < 0.0002) return;
    pts.push_back(p);
    times.push_back(t);
    if (pts.size() > 4) { pts.erase(pts.begin()); times.erase(times.begin()); }
}

// 短弧切线预测：只用最近两折的速度与转角估算下一段方向，避免二次多项式在圆圈
// 这类持续转弯场景把曲率误差外推到切线外侧。不足三点时退化为线性速度预测。
static Pt RotateVector(Pt v, double angle)
{
    double c = std::cos(angle), s = std::sin(angle);
    return { (float)(v.x * c - v.y * s), (float)(v.x * s + v.y * c) };
}

static double RecentTurnAngle(const Pt& p0, const Pt& p1, const Pt& p2)
{
    Pt v1{ p1.x - p0.x, p1.y - p0.y };
    Pt v2{ p2.x - p1.x, p2.y - p1.y };
    double l1 = std::sqrt(v1.x * v1.x + v1.y * v1.y);
    double l2 = std::sqrt(v2.x * v2.x + v2.y * v2.y);
    if (l1 < 1e-4 || l2 < 1e-4) return 0.0;
    double cross = v1.x * v2.y - v1.y * v2.x;
    double dot = v1.x * v2.x + v1.y * v2.y;
    double angle = std::atan2(cross, dot);
    // 单采样转角限制在约 31° 内，急转噪声不会把预测方向甩出半圈。
    return std::clamp(angle, -0.55, 0.55);
}

static Pt ArcPredictPoint(const std::vector<Pt>& pts,
                          const std::vector<double>& times,
                          double aheadSec, double stepScale, Pt base,
                          float maxCurveExtra, float minStepPx)
{
    const size_t n = pts.size();
    if (n != times.size() || n == 0) return base;
    const Pt& p2 = pts[n - 1];
    if (n < 2) return base;
    const Pt& p1 = pts[n - 2];
    double dt = times[n - 1] - times[n - 2];
    if (dt <= 0.0005 || dt >= 0.2) return base;
    Pt velocity{ (p2.x - p1.x) / (float)dt, (p2.y - p1.y) / (float)dt };
    if (n >= 3) {
        const Pt& p0 = pts[n - 3];
        double dt0 = times[n - 2] - times[n - 3];
        if (dt0 > 0.0005 && dt0 < 0.2) {
            Pt prevVel{ (p1.x - p0.x) / (float)dt0, (p1.y - p0.y) / (float)dt0 };
            velocity.x = (velocity.x + prevVel.x) * 0.5f;
            velocity.y = (velocity.y + prevVel.y) * 0.5f;
        }
    }
    if (!std::isfinite(velocity.x) || !std::isfinite(velocity.y)) return base;
    float recentStep = DistPt(p1, p2);
    if (recentStep < minStepPx) return base;
    Pt linear{ base.x + velocity.x * (float)aheadSec,
               base.y + velocity.y * (float)aheadSec };
    if (n >= 3 && maxCurveExtra > 0.f) {
        const Pt& p0 = pts[n - 3];
        double turn = RecentTurnAngle(p0, p1, p2) * stepScale;
        turn = std::clamp(turn, -1.0, 1.0);
        Pt curved = RotateVector(velocity, turn);
        Pt arc{ base.x + curved.x * (float)aheadSec,
                base.y + curved.y * (float)aheadSec };
        if (!std::isfinite(arc.x) || !std::isfinite(arc.y)) return linear;
        float dx = arc.x - linear.x, dy = arc.y - linear.y;
        float extra = std::sqrt(dx * dx + dy * dy);
        if (extra > maxCurveExtra) {
            float k = maxCurveExtra / extra;
            arc = { linear.x + dx * k, linear.y + dy * k };
        }
        return arc;
    }
    return linear;
}

static double AverageSampleInterval(const std::vector<double>& times)
{
    double interval = 1.0 / 120.0;
    if (times.size() < 2) return interval;
    double sum = 0.0; int count = 0;
    size_t first = times.size() > 4 ? times.size() - 4 : 0;
    for (size_t i = first + 1; i < times.size(); ++i) {
        double dt = times[i] - times[i - 1];
        if (dt > 0.0002 && dt < 0.05) { sum += dt; ++count; }
    }
    return count ? sum / count : interval;
}

// 鼠标：按一个合成帧的时间补偿现有输入/提交差；最大前冲仍由 maxLead 限制。
static Pt AdaptiveCurvePrediction(const std::vector<Pt>& pts,
                                  const std::vector<double>& times,
                                  Pt base, float maxLead)
{
    if (pts.empty() || pts.size() != times.size()) return base;
    double interval = AverageSampleInterval(times);
    double frameSec = g_scheduler.FrameIntervalMs() / 1000.0;
    double ahead = std::clamp(std::max(interval, frameSec * 0.85), 0.004, frameSec);
    Pt pred = ArcPredictPoint(pts, times, ahead, 1.0, base, 6.f, 2.5f);
    float lead = DistPt(base, pred);
    if (lead > maxLead) {
        float k = maxLead / lead;
        pred = { base.x + (pred.x - base.x) * k, base.y + (pred.y - base.y) * k };
    }
    return pred;
}

// 触屏：只输出一个临时预测点；按真实原始点的最近位移做短切线外推，不做二次弯曲。
// 最近两点间距过小时不预测，避免慢写出现前冲。
static Pt AdaptiveTouchPrediction(const std::vector<Pt>& pts,
                                  const std::vector<double>& times,
                                  Pt base)
{
    if (pts.empty() || pts.size() != times.size()) return base;
    double interval = AverageSampleInterval(times);
    Pt pred = ArcPredictPoint(pts, times, interval, 1.0, base, 0.f, 2.5f);
    if (DistPt(base, pred) > 5.f) {
        float k = 5.f / DistPt(base, pred);
        pred = { base.x + (pred.x - base.x) * k, base.y + (pred.y - base.y) * k };
    }
    return pred;
}
// 待光栅化的擦除点段：move 事件只入模不绘制，帧节拍按半径分批执行。
// 大橡皮和普通橡皮可以并存，不能再用一个全局半径处理整批点。
struct PendingEraseBatch {
    std::vector<Pt> points;
    float radius = 25.f;
};
static std::vector<PendingEraseBatch> g_pendingErase;
static void QueueErasePoints(const std::vector<Pt>& points, float radius)
{
    if (points.empty()) return;
    for (auto& batch : g_pendingErase) {
        if (std::abs(batch.radius - radius) < 0.01f) {
            batch.points.insert(batch.points.end(), points.begin(), points.end());
            return;
        }
    }
    g_pendingErase.push_back({ points, radius });
}
// 一次鼠标橡皮拖拽过程中累积的实时擦除条目，松手时合并为一条撤销记录
static std::vector<UndoEntry::EraseEntry> g_liveEraseEntries;

// 窗口淡入淡出（主窗 opacity 由 DComp visual 驱动；滑动仍用窗口位置，廉价且无需重绘）
static float g_boardOpacity = 1.0f;
// 最近一次已成功 Present + DComp Commit 的主窗视觉透明度；输入命中跟随真实已提交透明度而非仅跟随目标变量
static float g_presentedBoardOpacity = 1.0f;
static float g_btnAlpha = 0.0f;    // 0..255
static float g_btnOffsetX = 0.0f;  // 展开按钮 DComp visual 横向偏移（左进左出）
enum class WindowFade { None, BoardIn, BoardOut, ButtonIn, ButtonOut };
static WindowFade g_windowFade = WindowFade::None;
static double g_fadeStart = 0;
static double g_boardAnimStart = 0;
static bool g_boardParallelIn = false;
static bool g_btnNeedsPresent = false;
static int g_boardBaseX = 0;   // 主窗最终位置（当前显示器完整屏幕左上角）
static int g_boardBaseY = 0;
static int g_btnBaseY = 0;
static int g_btnAnimW = 100;
static double g_clearStart = 0;

// 选中滑块动画：确定性时间驱动，位置由起点、终点与时刻唯一决定，丢帧不漂移
static float g_hlCur = 1.f, g_hlTarget = 1.f, g_hlFrom = 1.f;
static bool g_hlInitialized = false;
static double g_hlAnimStart = 0;
static bool g_hlAnimActive = false;
static bool g_toolbarDragging = false;
static bool g_toolbarDragMoved = false;
static int g_toolbarDragTarget = -1;
static POINT g_toolbarDragStart{ 0, 0 };
static HitResult g_pressHit;
static bool g_pressHasHit = false;

// 触屏/手写笔经 WM_POINTER 处理后，系统仍会补发一套兼容的传统鼠标消息
// （WM_LBUTTONDOWN/UP、WM_MOUSEMOVE）。透明穿透模式下工具栏由覆盖窗接住并转发回主窗，
// 这套补发消息会让工具栏动作被二次派发：例如从其他工具切到笔，首击先选中笔，
// 补发的第二次点击又把笔设置菜单直接打开。这里记录最近一次触控/笔指针消息的时刻，
// 短窗口内到达的传统鼠标消息一律视为补发消息予以忽略。
static double g_lastTouchPenPointerMs = -1e9;
static constexpr double kLegacyMouseSuppressMs = 500.0;

static void MarkTouchPenPointer(UINT32 id)
{
    // 虚拟指针（远程控制）不会产生系统补发的兼容鼠标消息，不必抑制鼠标输入；
    // GetPointerType 对虚拟 id 直接失败，这里自然什么也不做。
    POINTER_INPUT_TYPE ptype = PT_MOUSE;
    if (GetPointerType(id, &ptype) && (ptype == PT_TOUCH || ptype == PT_PEN))
        g_lastTouchPenPointerMs = FrameClock::NowMs();
}

static bool IsSynthesizedLegacyMouse()
{
    return FrameClock::NowMs() - g_lastTouchPenPointerMs < kLegacyMouseSuppressMs;
}

static const wchar_t* kIconFiles[6] = {
    L"鼠标.png", L"笔.png", L"橡皮.png", L"撤回.png", L"更多.png", L"抽学号.png"
};
static const wchar_t* kNavFiles[2] = { L"向左.png", L"向右.png" };

// 翻页工具栏图标：ESC / 向左 / 向右（对齐 01.html pageTurnLeft/Right 的按钮顺序用图）
static const wchar_t* kPtIconFiles[3] = { L"ESC.png", L"向左.png", L"向右.png" };
static ComPtr<ID2D1Bitmap1> g_ptIcons[3];
static ComPtr<ID2D1Bitmap1> g_ptIconsDark[3];

// ---------- 翻页模式扩展（移植自 FloatTimerForm.cs 翻页/PPT COM 区域） ----------
// 翻页目标程序类型：None=无；PowerPoint=微软 PPT 或 WPS 演示在放映；EasiNote=希沃白板窗口
enum class PageTurnApp { None, PowerPoint, EasiNote };
static PageTurnApp g_lastDetectedApp = PageTurnApp::None;
static bool g_pageTurnActive = false;       // 翻页工具栏当前是否显示
static bool g_autoOpenedForPpt = false;     // 收起态检测到放映/希沃后已自动展开过一轮
// PowerPoint COM（晚期绑定）：放映状态、页码与放映窗口定位
static ComPtr<IDispatch> g_pptComApp;       // 缓存的 PowerPoint.Application 实例
static bool g_pptShowActive = false;        // COM 确认放映窗口存在
static int g_pptSlideIndex = 0;             // 当前页码（1 起）
static int g_pptSlideTotal = 0;             // 总页数
static HWND g_pptShowHwnd = nullptr;        // 放映窗口句柄（按键精准送达用）
static DWORD g_pptShowPid = 0;              // 放映进程 PID
// 进程检测直接命中的目标窗口（COM 不可用的 WPS/希沃兜底定位用）
static HWND g_detectedTargetHwnd = nullptr;
static DWORD g_detectedTargetPid = 0;
// 翻页后页码确认复探：动画分步播放时同一张幻灯片页码不变，故只作复探计数、不作节流锁
static bool g_pptPagePending = false;
static int g_pptPendingDir = 0;
static int g_pptPendingRemain = 0;
static constexpr int kPptPageMaxRetries = 8;
// 前端翻页去重节流：触屏 touchstart 与合成 click 会把同一次点击变成两次翻页请求
static double g_lastPtActionMs = 0.0;
static char g_lastPtAction[16] = {};
static constexpr double kPtActionDebounceMs = 200.0;
// 点击翻页按钮后的焦点保留宽限：此时间内白板不抢焦点，前台/焦点始终留在 PPT 目标窗口
static double g_ptFocusGraceUntil = 0.0;
static constexpr double kPtFocusGraceMs = 1000.0;

// ---------- 前向声明 ----------
ATOM RegisterBoardClass(HINSTANCE hInstance);
ATOM RegisterBtnClass(HINSTANCE hInstance);
ATOM RegisterOverlayClass(HINSTANCE hInstance);
ATOM RegisterKeyboardClass(HINSTANCE hInstance);
LRESULT CALLBACK BoardProc(HWND, UINT, WPARAM, LPARAM);
LRESULT CALLBACK BtnProc(HWND, UINT, WPARAM, LPARAM);
LRESULT CALLBACK OverlayProc(HWND, UINT, WPARAM, LPARAM);
static LRESULT CALLBACK KbLLProc(int, WPARAM, LPARAM);
LRESULT CALLBACK KeyboardProc(HWND, UINT, WPARAM, LPARAM);
static void DrawShapePreview(ID2D1DeviceContext* ctx);
static void DrawEraserCursor(ID2D1DeviceContext* ctx);
static void DrawSelection(ID2D1DeviceContext* ctx);
static void RestartApp();
static void RemoveTray();
static std::wstring ExeDir(HINSTANCE hInst);
static void CloseLottery();
static void BeginLotteryClose(HWND hWnd);
static void RunLottery(HWND hWnd);
static void DrawLotteryOverlay(ID2D1DeviceContext* ctx, int W, int H);
static void OpenTimer(HWND hWnd);
static void CloseTimer();
static void DrawTimerOverlay(ID2D1DeviceContext* ctx, int W, int H);
static float TimerTextSize(int W, int H);
static void EnsureTimerGlow(const std::wstring& text, float size, const ColorU& color, float spacingEm);
static void TimerMainAction(HWND hWnd);
static void TimerAdjust(bool isMin, int delta);
static void StartTimer();
static void StopTimer();
static void FinishTimer();
static void StopFlash();
static void TimerTick();
static void OpenPicker(int target);
static void ClosePicker();
static void PickValue(int value);
static void OpenKeyboard();
static void CloseKeyboard();
static void RenderKeyboard();
static bool HandleKeyboardClick(int x, int y);
static void RenderBtnContent();
static void DrawBtnContent();
static void RenderFrame(bool = false);
static void RenderFrameNow();
static std::vector<RECT> MergeDirtyRects(const std::vector<RECT>& in);
static void AppendPointerHistory(UINT32 id, HWND hWnd, const std::shared_ptr<Stroke>& s);
static void RenderTick();
static void RequestLiveFrameNow();
static void ToggleRemoteService(HWND hWnd);
static void HandleRemoteNotice(RemoteBoard::Notice* notice);
static void RemoteSyncSoon();
static void RemoteSyncNow();
static void CommitRemoteSessions();
static void ShutdownRemoteService();
static bool g_inRenderTick = false;
static bool g_liveFramePending = false; // 渲染重入期间收到输入，退出后立即补最新帧
static bool g_liveImmediatePending = false; // 一批输入消息排空后，需要立即补一次轻量笔迹帧
static void EnterLayerWorld();
static void BeginShutdown();
static void RebuildGpuContent();
static void EnsureAboutLogo();
static void EnsureKeyboardBmp();
static void WarmUpMenus();
static void RefreshLayout();
static void BeginHighlightAnim(float target);
static void VideoBaseRect(float W, float H, float& x, float& y, float& w, float& h);
static void ZoomVideoAt(float sx, float sy, float factor);
static void ResetVideoView();
static void StopVideoMode(bool resetModal = true);
static void RefreshAlbumPhotos();
static void SendRemotePhotoList(UINT32 clientId = 0);
static void OpenAlbumPanel();
static void CloseAlbumPanel();
static void ReturnToCamera(bool closePanel);
static void ClearAlbumPhotos();
static void DrawAlbumPanel(ID2D1DeviceContext* ctx);
static void DrawPhotoBackground(ID2D1DeviceContext* ctx, int W, int H);
static void ClearBoardContent(bool recordUndo = false);
static void SetExpanded(bool exp);
static void CloseMenus();
static void SetTool(ToolType t);
static void AssertFocusState();
static HWND ResolvePptTargetWindow();

// ---------- 工具 ----------

static bool PointOnUI(int x, int y)
{
    // 计时器覆盖层为全屏模态：打开期间吞掉全部点击
    if (g_state.timerOpen) return true;
    // 退出视频确认弹窗为模态：打开期间吞掉全屏点击
    if (g_layout.exitConfirmVisible) return true;
    // 希沃“仅抽学号”模式：仅放大后的抽学号按钮接收点击，其余区域全部穿透
    if (g_state.seewoLottery) return g_layout.seewoLotteryBtn.Contains(x, y);
    // 工具栏收起态：仅底部中间展开按钮接收点击
    if (g_state.toolbarCollapsed)
        return g_layout.expandToolbarVisible && g_layout.btnExpandToolbar.Contains(x, y);
    if (g_layout.toolbar.Contains(x, y)) return true;
    // 翻页工具栏（左下/右下）同为可点击区域
    if (g_layout.pageTurnLeftVisible &&
        (g_layout.pageTurnLeft.Contains(x, y) || g_layout.pageTurnRight.Contains(x, y)))
        return true;
    if (!g_state.transparentMode) {
        if (g_layout.btnHide.Contains(x, y)) return true;
        if (g_layout.navPrev.Contains(x, y)) return true;
        if (g_layout.navNext.Contains(x, y)) return true;
    }
    if (g_layout.penMenuVisible   && g_layout.penMenuR.Contains(x, y))   return true;
    if (g_layout.eraserMenuVisible && g_layout.eraserMenuR.Contains(x, y)) return true;
    if (g_layout.moreMenuVisible   && g_layout.moreMenuR.Contains(x, y))   return true;
    if (g_layout.videoMenuVisible  && g_layout.videoMenuR.Contains(x, y))  return true;
    if (g_layout.aboutVisible && UiRemoteDialogContains(g_layout, g_state, x, y)) return true;
    if (g_layout.lotteryVisible   && g_layout.lotteryR.Contains(x, y))  return true;
    if (g_layout.camToolbarVisible && g_layout.camToolbar.Contains(x, y)) return true;
    if (g_layout.albumPanelVisible &&
        x >= g_layout.albumPanel.x - 20 && x < g_layout.albumPanel.x + g_layout.albumPanel.w &&
        y >= g_layout.albumPanel.y && y < g_layout.albumPanel.y + g_layout.albumPanel.h) return true;
    return false;
}

// 穿透：透明模式 + 鼠标工具时，工具栏以外区域点击穿透到底层程序（对齐 HTML enableMousePassthrough）；
// 笔/橡皮用于在白板上书写，必须拦截；菜单/弹窗/抽学号覆盖层打开期间也一律不穿透
static bool PassthroughActive()
{
    if (!g_state.transparentMode) return false;
    if (g_state.timerOpen) return false;
    // 希沃“仅抽学号”模式：除按钮豁免区外强制全区域穿透（对齐 reportSeewoLotteryPassthrough）
    if (g_state.seewoLottery) return true;
    // 工具栏收起态（PPT 批注）：强制穿透，豁免区仅底部中间展开按钮（对齐 collapsedForcedPassthrough）
    if (g_state.toolbarCollapsed) return true;
    if (g_state.tool != ToolType::Mouse) return false;
    if (g_state.penMenuOpen || g_state.eraserMenuOpen || g_state.moreMenuOpen) return false;
    if (g_state.videoMenuOpen || g_state.aboutOpen || g_state.lotteryOpen) return false;
    if (g_state.albumOpen || g_state.exitVideoConfirmOpen || g_state.albumClearConfirmOpen) return false;
    if (UiAnyMenuClosing()) return false;
    return true;
}

// 判断窗口是否属于本程序自身（含主窗/展开按钮/覆盖代理窗/键盘窗及其派生）
static bool IsOwnWindow(HWND h)
{
    if (!h) return false;
    if (h == g_hBoard || h == g_hBtn || h == g_hKeyboard) return true;
    for (const auto& e : g_overlays) if (h == e.hwnd) return true;
    // 同一进程的其它派生窗口也归为自身，避免把焦点交回本程序
    DWORD selfPid = 0, hPid = 0;
    GetWindowThreadProcessId(g_hBoard, &selfPid);
    GetWindowThreadProcessId(h, &hPid);
    return selfPid != 0 && hPid == selfPid;
}

// 沿 Z 序从主窗向下找第一个可见、非本程序的窗口（对齐参考 FindWindowBelowWebLayer）。
// 不用 WindowFromPoint：透明/分层窗与子控件会让命中结果偏到"再下层"或子句柄上。
static HWND FindWindowBelowBoard()
{
    HWND h = g_hBoard;
    while (h) {
        h = GetWindow(h, GW_HWNDNEXT);
        if (!h) break;
        if (IsOwnWindow(h)) continue;
        if (!IsWindowVisible(h) || IsIconic(h)) continue;
        return h;
    }
    return nullptr;
}

// 只转移焦点/前台，不改目标置顶属性；跨进程先挂接输入队列（对齐参考 GiveFocusToWindow）
static void GiveFocusToWindow(HWND hWnd)
{
    if (!hWnd || !IsWindow(hWnd) || IsOwnWindow(hWnd)) return;
    HWND fg = GetForegroundWindow();
    DWORD fgThread = GetWindowThreadProcessId(fg, nullptr);
    DWORD appThread = GetWindowThreadProcessId(hWnd, nullptr);
    BOOL attached = FALSE;
    if (fgThread && appThread && fgThread != appThread)
        attached = AttachThreadInput(fgThread, appThread, TRUE);
    BringWindowToTop(hWnd);
    SetForegroundWindow(hWnd);
    SetActiveWindow(hWnd);
    SetFocus(hWnd);
    if (attached) AttachThreadInput(fgThread, appThread, FALSE);
}

// 穿透期焦点状态机（对齐参考 AssertFocusState，100ms 周期）：
// 穿透开启后无论前台是谁（包括白板自身），焦点都必须留在下层程序；若误抢到白板自身窗口，
// 立即交还给最近的外部前台窗口，否则 Z 序正下方第一个可见外部窗口。
static void AssertFocusState()
{
    if (!PassthroughActive()) return;
    // 翻页按钮点击后的宽限期：优先把焦点钉在 PPT 目标窗口上，白板自身不要成为前台/焦点
    if (FrameClock::NowMs() < g_ptFocusGraceUntil) {
        HWND graceTarget = ResolvePptTargetWindow();
        if (graceTarget && !IsOwnWindow(graceTarget)) {
            GiveFocusToWindow(graceTarget);
            return;
        }
    }
    HWND fg = GetForegroundWindow();
    if (fg && !IsOwnWindow(fg)) { g_prevExternalFg = fg; return; }
    HWND target = nullptr;
    // PPT/放映批注模式：优先把焦点交还给当前放映目标窗口；g_prevExternalFg 可能记录的是
    // 放映开始前打开的旧窗口，直接复用会把焦点送到与 PPT 无关的下层程序。
    HWND pptTarget = ResolvePptTargetWindow();
    if (pptTarget && IsWindow(pptTarget) && IsWindowVisible(pptTarget) &&
        !IsIconic(pptTarget) && !IsOwnWindow(pptTarget))
        target = pptTarget;
    if (!target && g_prevExternalFg && IsWindow(g_prevExternalFg) && IsWindowVisible(g_prevExternalFg) &&
        !IsIconic(g_prevExternalFg) && !IsOwnWindow(g_prevExternalFg))
        target = g_prevExternalFg;
    if (!target) target = FindWindowBelowBoard();
    GiveFocusToWindow(target);
}

// 收集当前需要拦截点击的豁免区（客户区坐标）。对齐参考 getToolbarRects：
// 主工具栏 + 左下/右下翻页工具栏；希沃“仅抽学号”模式只保留抽学号按钮。
static std::vector<Rect> CollectExemptRects()
{
    std::vector<Rect> out;
    if (g_state.seewoLottery) {
        if (g_layout.seewoLotteryBtn.w > 0 && g_layout.seewoLotteryBtn.h > 0)
            out.push_back(g_layout.seewoLotteryBtn);
        return out;
    }
    // 收起态：豁免区只有底部中间“展开工具栏”按钮，其余区域全部穿透
    if (g_state.toolbarCollapsed) {
        if (g_layout.expandToolbarVisible && g_layout.btnExpandToolbar.w > 0)
            out.push_back(g_layout.btnExpandToolbar);
        return out;
    }
    if (g_layout.toolbar.w > 0 && g_layout.toolbar.h > 0) out.push_back(g_layout.toolbar);
    if (g_layout.pageTurnLeftVisible) {
        if (g_layout.pageTurnLeft.w > 0) out.push_back(g_layout.pageTurnLeft);
        if (g_layout.pageTurnRight.w > 0) out.push_back(g_layout.pageTurnRight);
    }
    return out;
}

static bool RectsEqual(const Rect& a, const Rect& b)
{
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

static void DestroyAllOverlays()
{
    for (auto& e : g_overlays) if (e.hwnd) DestroyWindow(e.hwnd);
    g_overlays.clear();
}

// 穿透状态变化后刷新：穿透时主窗整体挂 WS_EX_TRANSPARENT 完全放行点击；每个豁免区由
// 一个独立的置顶覆盖窗单独接住并转发回主窗（对齐参考 CreateToolbarInputOverlays）。
// 非穿透时移除透明样式，并用整窗客户区矩形区域强制拦截。
static void RefreshHitTest()
{
    if (!g_hBoard) return;
    bool on = PassthroughActive();
    // 视觉尚未有效显示期间（未展开/不可见/淡出中/已提交给 DComp 的透明度仍接近 0）一律穿透：
    // 依据的是实际 Present 成功的 g_presentedBoardOpacity，而不是动画目标变量 g_boardOpacity。
    bool visualBlocked = !g_expanded || !g_boardVisible ||
                         g_windowFade == WindowFade::BoardOut ||
                         g_presentedBoardOpacity < 0.05f;
    bool hitThrough = on || visualBlocked;
    // 窗口裁剪区域三态：1=主窗关闭（空区域，OS 命中测试直接排除）2=主窗打开非穿透（完整区域）3=打开且穿透（豁免区 Overlay）
    bool closedForHit = (!g_expanded || g_windowFade == WindowFade::BoardOut);
    int wantRgnMode = closedForHit ? 1 : (!on ? 2 : 3);
    std::vector<Rect> rects = (on && !closedForHit) ? CollectExemptRects() : std::vector<Rect>();

    // 状态与豁免区几何未变化时直接返回：RefreshLayout（含菜单动画每帧）都会调用本函数，
    // 重复设置窗口样式/区域/层级会让窗口管理器在动画中途抖动
    static bool s_init = false, s_on = false;
    static int s_clientW = -1, s_clientH = -1, s_rgnMode = -1;
    static std::vector<Rect> s_rects;
    RECT cr; GetClientRect(g_hBoard, &cr);
    const int clientW = cr.right - cr.left, clientH = cr.bottom - cr.top;
    bool same = s_init && s_on == hitThrough && s_rgnMode == wantRgnMode &&
                s_clientW == clientW && s_clientH == clientH &&
                s_rects.size() == rects.size() && g_overlays.size() == rects.size();
    if (same) {
        for (size_t i = 0; i < rects.size(); ++i) {
            if (!g_overlays[i].hwnd || !IsWindow(g_overlays[i].hwnd)) { same = false; break; }
            if (!RectsEqual(s_rects[i], rects[i])) { same = false; break; }
        }
    }
    if (same) return;
    s_init = true; s_on = hitThrough; s_rgnMode = wantRgnMode;
    s_clientW = clientW; s_clientH = clientH; s_rects = rects;

    // 真·点击穿透必须 WS_EX_LAYERED | WS_EX_TRANSPARENT 同时置位：
    // WS_EX_TRANSPARENT 单独只是绘制样式，不影响命中；WM_NCHITTEST 返回 HTTRANSPARENT
    // 也只在同一线程的窗口间传递，对其他进程的窗口无效。两者叠加后由系统在命中测试时
    // 直接跳过本窗口，穿透到任意进程的下层窗口。DComp 呈现的窗口置 WS_EX_LAYERED 后
    // 不调用 SetLayeredWindowAttributes/UpdateLayeredWindow，画面仍由 DComp visual 提供。
    LONG_PTR ex = GetWindowLongPtr(g_hBoard, GWL_EXSTYLE);
    LONG_PTR want = hitThrough ? (ex | WS_EX_TRANSPARENT | WS_EX_LAYERED)
                               : (ex & ~(WS_EX_TRANSPARENT | WS_EX_LAYERED));
    if (want != ex) {
        SetWindowLongPtr(g_hBoard, GWL_EXSTYLE, want);
        SetWindowPos(g_hBoard, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }

    // 记录最近持有前台焦点的外部窗口（非穿透时持续刷新；穿透开启时作为交还目标）
    {
        HWND fg = GetForegroundWindow();
        if (fg && !IsOwnWindow(fg)) g_prevExternalFg = fg;
    }

    if (wantRgnMode == 1) {
        // 主窗关闭/收起中：设置“空区域句柄”（注意绝不能传 nullptr，nullptr 句柄表示移除裁剪、恢复整窗命中）。
        // Windows 在 WindowFromPoint 和 Pointer 触摸目标选择阶段就会跳过区域为空的窗口，
        // 不依赖 WS_EX_TRANSPARENT 或 HTTRANSPARENT，跨进程触摸同样不会再命中本窗口。
        DestroyAllOverlays();
        HRGN emptyRgn = CreateRectRgn(0, 0, 0, 0);
        SetWindowRgn(g_hBoard, emptyRgn, FALSE);
        // 双重兜底：非动画过渡时确保主窗处于 SW_HIDE，系统可见性层面同样不可能成为触摸目标
        if (!g_expanded && g_windowFade == WindowFade::None && IsWindowVisible(g_hBoard))
            ShowWindow(g_hBoard, SW_HIDE);
        // 关闭态交还键盘/前台焦点：触摸本身不会像鼠标点击那样可靠地把焦点交给下层程序，
        // 若焦点一直留在已隐藏的白板 HWND 上，下层程序收不到激活，表现就像“点不到下层”。
        if (g_windowFade == WindowFade::None || g_windowFade == WindowFade::ButtonIn) {
            HWND fg = GetForegroundWindow();
            if ((fg && IsOwnWindow(fg)) || GetFocus() != nullptr) {
                HWND target = nullptr;
                if (g_prevExternalFg && IsWindow(g_prevExternalFg) && IsWindowVisible(g_prevExternalFg) &&
                    !IsIconic(g_prevExternalFg) && !IsOwnWindow(g_prevExternalFg))
                    target = g_prevExternalFg;
                if (!target) target = FindWindowBelowBoard();
                if (target && !IsOwnWindow(target)) GiveFocusToWindow(target);
            }
        }
        return;
    }
    if (wantRgnMode == 2) {
        // 主窗打开且非穿透：完整客户区矩形，恢复 DComp 画面正常合成并接收书写输入
        DestroyAllOverlays();
        HRGN fullRgn = CreateRectRgn(cr.left, cr.top, cr.right, cr.bottom);
        SetWindowRgn(g_hBoard, fullRgn, FALSE);
        return;
    }

    SetWindowRgn(g_hBoard, nullptr, FALSE);
    // 焦点交还：PPT/放映模式优先交还当前放映目标窗口；其次穿透前最近的外部前台窗口；
    // 否则沿 Z 序找白板正下方第一个可见外部窗口。不用 WindowFromPoint——分层/透明窗与
    // 子控件会把命中结果偏到再下层。
    HWND target = nullptr;
    HWND pptTarget = ResolvePptTargetWindow();
    if (pptTarget && IsWindow(pptTarget) && IsWindowVisible(pptTarget) &&
        !IsIconic(pptTarget) && !IsOwnWindow(pptTarget))
        target = pptTarget;
    if (!target && g_prevExternalFg && IsWindow(g_prevExternalFg) && IsWindowVisible(g_prevExternalFg) &&
        !IsIconic(g_prevExternalFg) && !IsOwnWindow(g_prevExternalFg))
        target = g_prevExternalFg;
    if (!target) target = FindWindowBelowBoard();
    GiveFocusToWindow(target);

    // 豁免区客户区坐标换算到屏幕坐标：用 ClientToScreen，避免开窗淡入上滑动画期间
    // 主窗尚未复位（顶部偏移 40px）时，GetWindowRect 取到的临时偏移被固化进覆盖窗位置，
    // 导致豁免区整体偏下、被屏幕底边裁切。
    for (size_t i = 0; i < rects.size(); ++i) {
        Rect r = rects[i];
        POINT pt{ r.x, r.y };
        ClientToScreen(g_hBoard, &pt);
        int sx = pt.x, sy = pt.y;
        HWND hwnd = i < g_overlays.size() ? g_overlays[i].hwnd : nullptr;
        if (!hwnd) {
            hwnd = CreateWindowExW(
                WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                WS_EX_NOREDIRECTIONBITMAP,
                L"iBoardOverlay", L"", WS_POPUP,
                sx, sy, r.w, r.h, nullptr, nullptr, g_hInstance, nullptr);
            SetLayeredWindowAttributes(hwnd, 0, 2, LWA_ALPHA);
            g_overlays.push_back({ hwnd, r });
        } else {
            MoveWindow(hwnd, sx, sy, r.w, r.h, TRUE);
            g_overlays[i].r = r;
        }
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    for (size_t i = rects.size(); i < g_overlays.size(); ++i)
        if (g_overlays[i].hwnd) DestroyWindow(g_overlays[i].hwnd);
    g_overlays.resize(rects.size());
}

// 禁用触摸/笔的视觉反馈（接触圈、点击、双击、长按、右键、拖动）
static void DisableTouchFeedback(HWND hWnd)
{
    if (!hWnd) return;
    FEEDBACK_TYPE types[] = {
        FEEDBACK_TOUCH_CONTACTVISUALIZATION, FEEDBACK_PEN_TAP,
        FEEDBACK_TOUCH_TAP, FEEDBACK_TOUCH_DOUBLETAP,
        FEEDBACK_TOUCH_PRESSANDHOLD, FEEDBACK_TOUCH_RIGHTTAP
    };
    BOOL off = FALSE;
    for (FEEDBACK_TYPE t : types)
        SetWindowFeedbackSetting(hWnd, t, 0, (UINT32)sizeof(off), &off);
}

// ---------- 显示器刷新率 ----------

// 读取窗口当前所在显示器的当前活动模式（不遍历全部可用模式取最大值）。
// 非整数刷新率用有理数表示（59.94Hz = 60000/1001）。
static void UpdateDisplayMode()
{
    HWND ref = g_hBoard ? g_hBoard : g_hBtn;
    HMONITOR mon = MonitorFromWindow(ref, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    double num = 60.0, den = 1.0;
    if (GetMonitorInfoW(mon, &mi)) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsExW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm, 0) &&
            dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 1000) {
            num = (double)dm.dmDisplayFrequency;
            // 常见 NTSC 非整数刷新率的精确有理数修正
            if (dm.dmDisplayFrequency == 59)       { num = 60000.0;  den = 1001.0; }
            else if (dm.dmDisplayFrequency == 119) { num = 120000.0; den = 1001.0; }
            else if (dm.dmDisplayFrequency == 143) { num = 144000.0; den = 1001.0; }
            else if (dm.dmDisplayFrequency == 89)  { num = 90000.0;  den = 1001.0; }
            else if (dm.dmDisplayFrequency == 71)  { num = 72000.0;  den = 1001.0; }
        }
    }
    if (num != g_refreshNum || den != g_refreshDen) {
        g_refreshNum = num; g_refreshDen = den;
        g_scheduler.SetFrameInterval(num, den);
        Diag::Log(L"[display] refresh = %.3f Hz", num / den);
    }
}

// ---------- 缓冲 / 渲染 ----------

// 已提交模型变化发全量快照；活动笔画只发新增点，避免60Hz重复序列化历史笔迹。
static void RemoteSyncSoon();
static void RemoteLiveSoon();

// 仅构建与当前可见世界区域相交的笔迹。无限画布拖动时，屏幕外内容不参与
// 路径创建/三角化；拖入视口后再即时加载，避免历史笔迹越多拖动越慢。
static bool StrokeVisibleIn(const Stroke& s, float l, float t, float r, float b)
{
    float sl = FLT_MAX, st = FLT_MAX, sr = -FLT_MAX, sb = -FLT_MAX;
    auto add = [&](float x, float y) {
        sl = std::min(sl, x); st = std::min(st, y);
        sr = std::max(sr, x); sb = std::max(sb, y);
    };
    switch (s.kind) {
    case StrokeKind::Circle:
        add(s.cx - s.r, s.cy - s.r); add(s.cx + s.r, s.cy + s.r); break;
    case StrokeKind::Line:
    case StrokeKind::Dashed:
        add(s.x1, s.y1); add(s.x2, s.y2); break;
    case StrokeKind::CoordSys:
        add(s.sx, s.sy); add(s.sx + s.ssize, s.sy + s.ssize); break;
    case StrokeKind::Quadrant:
        add(s.sx, s.sy - s.qh); add(s.sx + s.qw, s.sy); break;
    default:
        for (const auto& p : s.pts) add(p.x, p.y);
        break;
    }
    float pad = s.width * 0.5f + 4.f;
    return sl <= r + pad && sr >= l - pad && st <= b + pad && sb >= t - pad;
}

// 已提交笔迹层：只有新增/撤销/擦除/翻页/尺寸变化时重建，禁止每帧重绘全部历史笔迹
static void RenderAll()
{
    if (!g_strokesLayer) return;
    g_renderer.BeginLayerDraw(g_strokesLayer.Get());
    ID2D1DeviceContext* ctx = g_renderer.Ctx();
    ctx->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
    EnterLayerWorld();
    const float wl = -(float)g_layerOX, wt = -(float)g_layerOY;
    for (const auto& s : g_state.strokes)
        if (StrokeVisibleIn(*s, wl, wt, wl + g_layerVW, wt + g_layerVH))
            DrawStroke(ctx, &g_res, *s, g_state.clearFade, 1.f, !g_state.videoActive);
    g_renderer.EndLayerDraw();
    ++g_bufferVersion;
    RemoteSyncSoon();
}

// 全量重绘进行中笔画覆盖层：落笔首帧 / 撤销 / 缩放 / 清屏等场景使用。
// 同时记录各笔画已绘制点数，供后续帧增量追加。
static void RenderLiveStrokes()
{
    if (!g_liveLayer) return;
    g_renderer.BeginLayerDraw(g_liveLayer.Get());
    ID2D1DeviceContext* ctx = g_renderer.Ctx();
    ctx->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
    EnterLayerWorld();
    float ws = g_state.videoActive ? 1.f / (std::max)(0.2f, g_state.videoScale) : 1.f;
    if (g_state.currentStroke) DrawStroke(ctx, &g_res, *g_state.currentStroke, 1.f, ws, !g_state.videoActive);
    for (const auto& kv : g_pointerSessions)
        if (kv.second.stroke) DrawStroke(ctx, &g_res, *kv.second.stroke, 1.f, ws, !g_state.videoActive);
    g_renderer.EndLayerDraw();
    g_currentLiveDrawn = g_state.currentStroke ? g_state.currentStroke->pts.size() : 0;
    for (auto& kv : g_pointerSessions)
        if (kv.second.stroke) kv.second.drawnCount = kv.second.stroke->pts.size();
    g_liveDirtyValid = false;
    g_liveDirtyRects.clear();
    g_prevLivePresentRects.clear();
    g_prevLivePresentValid = false;
    ++g_liveVersion;
    RemoteLiveSoon();
}

// 只把各活动笔画自 drawnCount 起的新增段追加到持久 live 层，并统计对应脏区。
// 正常书写帧绝不重放完整笔画；只有落笔、撤销、切页、清屏、视图/设备重建才全量重建。
static void AppendLiveStrokes()
{
    g_liveDirtyValid = false;
    g_liveDirtyRect = { 0, 0, 0, 0 };
    g_liveDirtyRects.clear();

    bool hasNewPoints = g_state.currentStroke &&
                        g_state.currentStroke->pts.size() > g_currentLiveDrawn;
    for (const auto& kv : g_pointerSessions) {
        if (kv.second.stroke && kv.second.stroke->pts.size() > kv.second.drawnCount)
            hasNewPoints = true;
    }
    bool layerDrawing = false;
    if (hasNewPoints && g_liveLayer && !g_state.videoActive) {
        g_renderer.BeginLayerDraw(g_liveLayer.Get());
        EnterLayerWorld();
        layerDrawing = true;
    }

    // 把点 p（含 margin 余量）并入矩形 r；v 标记矩形是否已有有效内容
    auto growR = [](RECT& r, bool& v, Pt p, float m) {
        LONG l = (LONG)std::floor(p.x - m), t = (LONG)std::floor(p.y - m);
        LONG rr = (LONG)std::ceil(p.x + m), bb = (LONG)std::ceil(p.y + m);
        if (!v) { r = { l, t, rr, bb }; v = true; }
        else {
            r.left   = std::min(r.left, l);
            r.top    = std::min(r.top, t);
            r.right  = std::max(r.right, rr);
            r.bottom = std::max(r.bottom, bb);
        }
    };
    auto append = [&](const std::shared_ptr<Stroke>& s, size_t& drawn) {
        if (!s || s->pts.size() <= drawn) return;
        float margin = s->width / 2.f + 2.f; // 线宽半幅 + 抗锯齿余量
        RECT r{ 0, 0, 0, 0 }; bool v = false;

        if (layerDrawing) {
            ID2D1DeviceContext* c = g_renderer.Ctx();
            float ws = g_state.videoActive ? 1.f / (std::max)(0.2f, g_state.videoScale) : 1.f;
            if (drawn == 0) {
                // 新会话尚未进入缓存时只补当前这一支，不触碰其它活动笔画。
                DrawStroke(c, &g_res, *s, 1.f, ws, !g_state.videoActive);
            } else {
                for (size_t k = std::max<size_t>(drawn, 1); k < s->pts.size(); ++k)
                    DrawPenSegmentAt(c, &g_res, *s, k, ws);
            }
        }
        for (size_t k = std::max<size_t>(drawn, 1); k < s->pts.size(); ++k) {
            size_t a = k >= 2 ? k - 2 : k - 1;
            for (size_t j = a; j <= k; ++j) growR(r, v, s->pts[j], margin);
        }
        if (!s->pts.empty()) growR(r, v, s->pts.back(), margin);
        if (v) {
            g_liveDirtyRects.push_back(r);
            if (!g_liveDirtyValid) { g_liveDirtyRect = r; g_liveDirtyValid = true; }
            else {
                g_liveDirtyRect.left   = std::min(g_liveDirtyRect.left, r.left);
                g_liveDirtyRect.top    = std::min(g_liveDirtyRect.top, r.top);
                g_liveDirtyRect.right  = std::max(g_liveDirtyRect.right, r.right);
                g_liveDirtyRect.bottom = std::max(g_liveDirtyRect.bottom, r.bottom);
            }
        }
        drawn = s->pts.size();
    };
    append(g_state.currentStroke, g_currentLiveDrawn);
    for (auto& kv : g_pointerSessions) append(kv.second.stroke, kv.second.drawnCount);
    if (layerDrawing) {
        g_renderer.Ctx()->SetTransform(D2D1::Matrix3x2F::Identity());
        g_renderer.EndLayerDraw();
    }
    ++g_liveVersion;
    if (hasNewPoints) RemoteLiveSoon();
}

static void ClearLiveStrokes()
{
    if (!g_liveLayer) return;
    g_renderer.BeginLayerDraw(g_liveLayer.Get());
    g_renderer.Ctx()->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
    g_renderer.EndLayerDraw();
    g_currentLiveDrawn = 0;
    for (auto& kv : g_pointerSessions) kv.second.drawnCount = 0;
    g_liveDirtyValid = false;
    g_liveDirtyRects.clear();
    g_prevLivePresentRects.clear();
    g_prevLivePresentValid = false;
}

// ---------- 矢量笔迹直绘（不经过离屏光栅缓存，缩放/平移时矢量保持清晰、粗细恒定） ----------

// 计算当前视图变换：普通模式为画布平移；视频模式为视频视图缩放 + 平移。
// 返回线宽折算系数（视频模式下逻辑线宽 = 屏幕线宽 / scale，对齐参考 lineWidth=size/scale）。
static D2D1_MATRIX_3X2_F StrokeViewTransform(float& widthScale)
{
    widthScale = 1.f;
    RECT rc; GetClientRect(g_hBoard, &rc);
    float W = (float)(rc.right - rc.left), H = (float)(rc.bottom - rc.top);
    if (g_state.videoActive) {
        float vbx, vby, vbw, vbh;
        VideoBaseRect(W, H, vbx, vby, vbw, vbh);
        float s = g_state.videoScale;
        float Tx = vbx + g_state.videoTX, Ty = vby + g_state.videoTY;
        widthScale = 1.f / std::max(0.2f, s);
        // 顺序必须是 Scale * Translation：D2D 行向量约定下左侧变换先应用，
        // 得到 screen = s*logical + T，与视频层绘制矩形（Rx, Ry, vbw*s, vbh*s）
        // 及 ToLogicalPt 的逆变换一致；写成 Translation * Scale 会把平移量也放大 s 倍，
        // 缩放后笔迹层与视频层错位。
        return D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(Tx, Ty);
    }
    return D2D1::Matrix3x2F::Translation(g_state.panX, g_state.panY);
}

static ViewCacheKey CurrentViewCacheKey(int W, int H)
{
    ViewCacheKey key;
    key.w = W; key.h = H;
    key.videoActive = g_state.videoActive;
    key.albumViewIndex = g_state.albumViewIndex;
    key.videoWidth = g_state.videoWidth; key.videoHeight = g_state.videoHeight;
    key.videoRotation = g_state.videoRotation;
    key.albumPanelW = g_layout.albumPanelVisible ? g_layout.albumPanel.w : 0;
    key.videoScale = g_state.videoScale;
    key.videoTX = g_state.videoTX; key.videoTY = g_state.videoTY;
    key.panX = g_state.panX; key.panY = g_state.panY;
    return key;
}

// 平移只改变整张屏幕缓存的位置，不改变其中的栅格内容。
// 比较时排除平移分量，避免视频拖动因每像素坐标变化而重建全部高清图层。
static bool SameRasterView(const ViewCacheKey& a, const ViewCacheKey& b)
{
    bool same = a.w == b.w && a.h == b.h && a.videoActive == b.videoActive &&
                a.albumViewIndex == b.albumViewIndex && a.videoWidth == b.videoWidth &&
                a.videoHeight == b.videoHeight && a.videoRotation == b.videoRotation &&
                a.albumPanelW == b.albumPanelW && a.videoScale == b.videoScale;
    // 普通无限画布按当前视口重新载入可见笔迹，不能把旧屏幕位图简单平移，
    // 否则首次进入原视口之外的新区域会显示为空白。
    if (same && !a.videoActive) same = a.panX == b.panX && a.panY == b.panY;
    return same;
}

static float ViewCacheDeltaX(const ViewCacheKey& cached, const ViewCacheKey& current)
{
    return current.videoActive ? current.videoTX - cached.videoTX : current.panX - cached.panX;
}

static float ViewCacheDeltaY(const ViewCacheKey& cached, const ViewCacheKey& current)
{
    return current.videoActive ? current.videoTY - cached.videoTY : current.panY - cached.panY;
}

// 已提交笔迹在笔迹提交或缩放等栅格内容变化时才重建。书写/平移过程只贴这张位图，
// 避免每根手指、每个脏区都重新创建并三角化全部历史路径。
static bool EnsureCommittedViewCache(int W, int H)
{
    ViewCacheKey key = CurrentViewCacheKey(W, H);
    auto& cache = g_committedViewCache;
    if (cache.valid && cache.version == g_bufferVersion && SameRasterView(cache.key, key) && cache.bmp)
        return true;
    if (!cache.bmp || cache.key.w != W || cache.key.h != H) {
        cache.bmp = g_renderer.CreateLayerBitmap(W, H);
        cache.valid = false;
    }
    if (!cache.bmp) return false;

    g_renderer.BeginLayerDraw(cache.bmp.Get());
    ID2D1DeviceContext* c = g_renderer.Ctx();
    c->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
    float ws;
    c->SetTransform(StrokeViewTransform(ws));
    const float wl = g_state.videoActive ? -FLT_MAX : -g_state.panX;
    const float wt = g_state.videoActive ? -FLT_MAX : -g_state.panY;
    const float wr = g_state.videoActive ? FLT_MAX : wl + W;
    const float wb = g_state.videoActive ? FLT_MAX : wt + H;
    for (const auto& s : g_state.strokes)
        if (StrokeVisibleIn(*s, wl, wt, wr, wb))
            DrawStroke(c, &g_res, *s, 1.f, ws, !g_state.videoActive);
    c->SetTransform(D2D1::Matrix3x2F::Identity());
    bool ok = g_renderer.EndLayerDraw();
    // 调用方若已在主表面绘制周期内，离屏缓存结束后恢复原目标。
    g_renderer.RestoreLayerTarget();
    cache.valid = ok;
    if (ok) { cache.key = key; cache.version = g_bufferVersion; }
    return ok;
}

static bool CommittedViewCacheValid(int W, int H)
{
    return g_committedViewCache.valid && g_committedViewCache.bmp &&
           g_committedViewCache.version == g_bufferVersion &&
           SameRasterView(g_committedViewCache.key, CurrentViewCacheKey(W, H));
}

static void DrawCommittedStrokes(ID2D1DeviceContext* ctx, float alphaMul)
{
    if (!ctx) return;
    RECT rc; GetClientRect(g_hBoard, &rc);
    int W = rc.right - rc.left, H = rc.bottom - rc.top;
    if (alphaMul >= 0.999f && CommittedViewCacheValid(W, H)) {
        ViewCacheKey key = CurrentViewCacheKey(W, H);
        float dx = ViewCacheDeltaX(g_committedViewCache.key, key);
        float dy = ViewCacheDeltaY(g_committedViewCache.key, key);
        ctx->SetTransform(D2D1::Matrix3x2F::Identity());
        ctx->DrawBitmap(g_committedViewCache.bmp.Get(),
                        D2D1::RectF(dx, dy, dx + (float)W, dy + (float)H),
                        1.f, D2D1_INTERPOLATION_MODE_LINEAR);
        return;
    }
    float ws;
    ctx->SetTransform(StrokeViewTransform(ws));
    for (const auto& s : g_state.strokes)
        DrawStroke(ctx, &g_res, *s, alphaMul, ws, !g_state.videoActive);
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
}

static void DrawLiveStrokesVector(ID2D1DeviceContext* ctx)
{
    if (!ctx) return;
    float ws;
    ctx->SetTransform(StrokeViewTransform(ws));

    // 普通白板：复用持久增量位图。视频/照片视图存在缩放，逻辑位图再上采样会发虚；
    // 该场景改为按当前视图变换直接矢量绘制活动笔迹，保证放大后边缘和线宽清晰。
    const bool useCachedLayer = !g_state.videoActive && g_liveLayer;
    if (useCachedLayer) {
        // live 层保存真实采样的持久增量结果，视图变换只改变合成矩阵，不重建路径。
        ctx->DrawBitmap(g_liveLayer.Get(),
                        D2D1::RectF((float)-g_layerOX, (float)-g_layerOY,
                                    (float)(g_layerVW - g_layerOX),
                                    (float)(g_layerVH - g_layerOY)),
                        1.f, D2D1_INTERPOLATION_MODE_LINEAR);
    }

    auto drawLive = [&](const Stroke& s, const std::vector<Pt>& predicted, bool remoteStroke = false) {
        if (!useCachedLayer || remoteStroke) {
            if (!predicted.empty() && !s.pts.empty()) {
                std::vector<Pt> points = s.pts;
                points.insert(points.end(), predicted.begin(), predicted.end());
                DrawSmoothPath(ctx, &g_res, points, s.color, s.width * ws, 1.f, !g_state.videoActive);
            } else {
                DrawStroke(ctx, &g_res, s, 1.f, ws, !g_state.videoActive);
            }
            return;
        }
        // 预测不写入持久缓存，只补末尾两真实点到预测点的小段；下一帧重铺该脏区即可替换。
        if (UseInkPrediction() && !predicted.empty() && !s.pts.empty() &&
            DistPt(s.pts.back(), predicted.back()) > 0.3f) {
            std::vector<Pt> tail;
            size_t first = s.pts.size() > 2 ? s.pts.size() - 2 : 0;
            tail.insert(tail.end(), s.pts.begin() + first, s.pts.end());
            tail.insert(tail.end(), predicted.begin(), predicted.end());
            DrawSmoothPath(ctx, &g_res, tail, s.color, s.width * ws, 1.f);
        }
    };

    std::vector<Pt> mousePred;
    if (UseInkPrediction() && g_state.currentStroke && g_liveState.hasCursor &&
        g_state.tool == ToolType::Pen && g_state.currentStroke->kind == StrokeKind::Pen)
        mousePred.push_back(g_liveState.predicted);
    if (g_state.currentStroke) drawLive(*g_state.currentStroke, mousePred);

    for (const auto& kv : g_pointerSessions) {
        if (!kv.second.stroke) continue;
        std::vector<Pt> touchPred;
        if (UseInkPrediction() && kv.second.rawFed) {
            auto rt = g_rawTouch.find(kv.second.rawCid);
            if (rt != g_rawTouch.end() && rt->second.hasPred)
                touchPred.push_back(rt->second.pred);
        }
        drawLive(*kv.second.stroke, touchPred, kv.second.remote);
    }
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
}

// 进入离屏图层的世界坐标变换：世界点 (x,y) 落到图层位图 (x+OX, y+OY)。
// 合成时图层按 (ox-OX, oy-OY) 贴回屏幕，两者相互抵消得到 screen=logical+pan；
// 若此处用负偏移，所有笔迹会被画到位图负坐标区裁掉（表现为笔迹完全不可见）。
static void EnterLayerWorld()
{
    g_renderer.Ctx()->SetTransform(
        D2D1::Matrix3x2F::Translation((float)g_layerOX, (float)g_layerOY));
}

// 视频/照片背景的基础包含矩形（未施加视图缩放/平移）；查看照片时固定 16:9 容器
static void VideoBaseRect(float W, float H, float& x, float& y, float& w, float& h)
{
    float aspect;
    if (g_state.albumViewIndex >= 0) {
        aspect = 16.f / 9.f;
    } else {
        int vw = g_state.videoWidth, vh = g_state.videoHeight;
        aspect = vh > 0 ? (float)vw / vh : 16.f / 9.f;
    }
    int rot = ((g_state.videoRotation % 4) + 4) % 4;
    // 相册面板打开时，视频/照片主体只在面板左侧区域内居中，避免画面延伸到灰色面板下方。
    float viewW = W;
    if (g_layout.albumPanelVisible) viewW -= (float)g_layout.albumPanel.w;
    // 对齐参考 computeVideoVisibleRect：rot1/3 先把宽高比取倒数再 contain，
    // 不能先按原始比例 contain 再交换宽高——那样得到的矩形会超出窗口（竖幅被撑成超高），
    // 旋转后画面被裁出视口，表现为只有默认方向可见。
    if (rot == 1 || rot == 3) aspect = 1.f / aspect;
    float dw, dh;
    if (viewW / H > aspect) { dh = H; dw = dh * aspect; } else { dw = viewW; dh = dw / aspect; }
    w = dw; h = dh;
    x = (viewW - w) / 2.f; y = (H - h) / 2.f;
}

// 摄像头原始帧直接上传；旋转、contain 与视图缩放全部由 GPU 矩阵完成。
static void DrawVideoBackground(ID2D1DeviceContext* ctx, int W, int H)
{
    if (!g_state.videoActive) return;
    if (g_state.albumViewIndex >= 0) { DrawPhotoBackground(ctx, W, H); return; }
    if (!g_camera.IsActive()) {
        if (g_state.videoAlbumOnly) {
            g_state.videoStatus = L"协同展台：请选择相册照片，或等待网页端上传图片";
            return;
        }
        g_state.videoStatus = g_camera.Status().empty() ? L"无法访问摄像头" : g_camera.Status();
        g_state.videoActive = false;
        return;
    }

    const unsigned char* bgra = nullptr;
    int vw = 0, vh = 0;
    uint64_t seq = 0;
    if (!g_camera.LockFrame(bgra, vw, vh, seq)) {
        g_state.videoStatus = g_camera.Status().empty() ? L"正在开启摄像头..." : g_camera.Status();
        return;
    }

    auto drawUploaded = [&]() {
        if (!g_videoBmp) return;
        float vbx, vby, vbw, vbh;
        VideoBaseRect((float)W, (float)H, vbx, vby, vbw, vbh);
        float s = g_state.videoScale;
        float rw = vbw * s, rh = vbh * s;
        float cx = vbx + g_state.videoTX + rw * 0.5f;
        float cy = vby + g_state.videoTY + rh * 0.5f;
        int rot = ((g_state.videoRotation % 4) + 4) % 4;
        bool swapped = (rot == 1 || rot == 3);
        float dw = swapped ? rh : rw;
        float dh = swapped ? rw : rh;
        ctx->SetTransform(D2D1::Matrix3x2F::Rotation(
            rot * 90.f, D2D1::Point2F(cx, cy)));
        ctx->DrawBitmap(g_videoBmp.Get(),
                        D2D1::RectF(cx - dw * 0.5f, cy - dh * 0.5f,
                                    cx + dw * 0.5f, cy + dh * 0.5f),
                        1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
        ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    };

    // 同一采集序号只复用已上传纹理；即便 UI/笔迹触发额外合成，也不重复 memcpy 或上传。
    if (g_videoBmp && g_videoBmpW == vw && g_videoBmpH == vh && seq == g_videoSeq) {
        g_camera.ReleaseFrame();
        drawUploaded();
        return;
    }

    if (!g_videoBmp || g_videoBmpW != vw || g_videoBmpH != vh) {
        g_videoBmp.Reset();
        D2D1_BITMAP_PROPERTIES1 props{};
        props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
        props.bitmapOptions = D2D1_BITMAP_OPTIONS_NONE;
        HRESULT hr = ctx->CreateBitmap(D2D1_SIZE_U{ (UINT32)vw, (UINT32)vh },
                                       bgra, (UINT32)vw * 4, props, &g_videoBmp);
        if (FAILED(hr)) {
            g_camera.ReleaseFrame();
            g_videoBmp.Reset();
            g_videoBmpW = g_videoBmpH = 0;
            return;
        }
        g_videoBmpW = vw;
        g_videoBmpH = vh;
    } else {
        g_videoBmp->CopyFromMemory(nullptr, bgra, (UINT32)vw * 4);
    }
    g_videoSeq = seq;
    g_videoBmpRot = ((g_state.videoRotation % 4) + 4) % 4;
    g_camera.ReleaseFrame();

    if (g_state.videoWidth != vw || g_state.videoHeight != vh) {
        if (g_state.videoWidth == 0 && g_state.videoHeight == 0)
            g_state.videoRotation = (vw > vh) ? 1 : 0;
        g_state.videoWidth = vw;
        g_state.videoHeight = vh;
        std::wstring name = CameraCapture::DeviceName(g_state.cameraIndex);
        g_state.videoStatus = L"摄像头已开启\n（" + std::to_wstring(vw) + L"×" +
                              std::to_wstring(vh) + L"）";
        if (!name.empty()) g_state.videoStatus += L"\n" + name;
    }
    drawUploaded();
}

// 将当前摄像头帧保存到 Pictures\\iBoard，作为原生相册的持久化存储。
static std::wstring VideoAlbumDirectory()
{
    // 照片固定存放在 exe 同目录下的 album 文件夹
    std::wstring dir = ExeDir(g_hInstance) + L"\\album";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

static bool SaveVideoSnapshot()
{
    if (!g_state.videoActive || !g_renderer.WicFactory()) return false;
    const unsigned char* pixels = nullptr;
    int w = 0, h = 0;
    uint64_t seq = 0;
    if (!g_camera.LockFrame(pixels, w, h, seq)) return false;
    auto unlock = [&]() { g_camera.ReleaseFrame(); };

    // 与视频画面一致的方向烘焙进保存的 JPEG（对齐参考 captureVideoFrame 旋转输出）
    int rot = ((g_state.videoRotation % 4) + 4) % 4;
    int ow = w, oh = h;
    std::vector<unsigned char> rotated;
    const unsigned char* src = pixels;
    if (rot != 0) {
        if (rot == 1 || rot == 3) { ow = h; oh = w; }
        rotated.resize((size_t)ow * oh * 4);
        for (int y = 0; y < oh; ++y) {
            for (int x = 0; x < ow; ++x) {
                int sx, sy;
                if (rot == 1)      { sx = y;           sy = h - 1 - x; }
                else if (rot == 2) { sx = w - 1 - x;   sy = h - 1 - y; }
                else               { sx = w - 1 - y;   sy = x; }
                const unsigned char* sp = pixels + (sy * w + sx) * 4;
                unsigned char* dp = &rotated[(y * ow + x) * 4];
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = sp[3];
            }
        }
        src = rotated.data();
        w = ow; h = oh;
    }

    SYSTEMTIME st{}; GetLocalTime(&st);
    wchar_t name[96] = {};
    swprintf_s(name, L"photo_%04u%02u%02u_%02u%02u%02u_%03u.jpg",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::wstring path = VideoAlbumDirectory() + L"\\" + name;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IWICBitmap> sourceBitmap;
    ComPtr<IWICFormatConverter> converter;
    HRESULT hr = g_renderer.WicFactory()->CreateBitmapFromMemory((UINT)w, (UINT)h,
        GUID_WICPixelFormat32bppBGRA, (UINT)w * 4, (UINT)(w * h * 4),
        const_cast<BYTE*>(src), &sourceBitmap);
    if (SUCCEEDED(hr)) hr = g_renderer.WicFactory()->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr)) hr = converter->Initialize(sourceBitmap.Get(), GUID_WICPixelFormat24bppBGR,
        WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (SUCCEEDED(hr)) hr = g_renderer.WicFactory()->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = g_renderer.WicFactory()->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize((UINT)w, (UINT)h);
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
    if (SUCCEEDED(hr) && !IsEqualGUID(format, GUID_WICPixelFormat24bppBGR)) hr = E_FAIL;
    if (SUCCEEDED(hr)) hr = frame->WriteSource(converter.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    unlock();
    if (FAILED(hr)) { DeleteFileW(path.c_str()); return false; }
    g_state.videoStatus = L"- 照片已保存 -：" + std::wstring(name);
    return true;
}

// ---------- 视频模式相册/视图缩放平移 ----------

static void ResetVideoView()
{
    g_state.videoScale = 1.f;
    g_state.videoTX = 0.f;
    g_state.videoTY = 0.f;
    g_videoPanning = false;
    g_videoTouchPts.clear();
    g_videoPinchBase = 0.0;
    g_videoPinchFilteredDist = 0.0;
    g_videoPinchLastMs = 0.0;
}

// 以光标为锚点缩放视频视图（对齐参考 zoomAt；缩放区间 1..5）
static void ZoomVideoAt(float sx, float sy, float factor)
{
    float s = g_state.videoScale;
    float ns = std::clamp(s * factor, 1.f, 8.f);
    if (ns == s) return;
    RECT rc; GetClientRect(g_hBoard, &rc);
    float W = (float)(rc.right - rc.left), H = (float)(rc.bottom - rc.top);
    float vbx, vby, vbw, vbh;
    VideoBaseRect(W, H, vbx, vby, vbw, vbh);
    float lx = (sx - vbx - g_state.videoTX) / s;
    float ly = (sy - vby - g_state.videoTY) / s;
    g_state.videoTX = sx - vbx - ns * lx;
    g_state.videoTY = sy - vby - ns * ly;
    g_state.videoScale = ns;
    // 持久 live 层按逻辑坐标缓存线宽补偿；缩放变化属于允许的全量重建场景。
    RenderLiveStrokes();
}

static std::wstring AlbumLabelFromName(const std::wstring& name)
{
    // photo_20261127_153012_123.jpg -> 2026-11-27 15:30:12
    if (name.size() >= 21 && name[6] >= L'0' && name[6] <= L'9') {
        wchar_t out[24] = { 0 };
        swprintf_s(out, L"//%c%c%c%c.%c%c.%c%c-%c%c:%c%c:%c%c",
            name[6], name[7], name[8], name[9], name[10], name[11], name[12], name[13],
            name[15], name[16], name[17], name[18], name[19], name[20]);
        return out;
    }
    return name;
}

static float AlbumItemStrideForWindow(int windowW)
{
    int pw = std::min(330, windowW * 85 / 100);
    int normalThumbH = (pw - 32) * 9 / 16;
    int activeThumbH = (pw - 43) * 9 / 16;
    int itemH = std::max(32 + normalThumbH + 20, 16 + activeThumbH + 34);
    return (float)(itemH + 10);
}

static void ClampAlbumScroll()
{
    RECT rc; GetClientRect(g_hBoard, &rc);
    const float stride = AlbumItemStrideForWindow(rc.right - rc.left);
    int listH = (rc.bottom - rc.top) - 70 - 64;
    float maxScroll = std::max(0.f, g_state.albumCount * stride - listH + 8.f);
    g_state.albumScroll = std::clamp(g_state.albumScroll, 0.f, maxScroll);
}

static bool IsAlbumImageFile(const std::wstring& name)
{
    static const std::wstring exts[] = { L".jpg", L".jpeg", L".png", L".bmp" };
    size_t dot = name.rfind(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = name.substr(dot);
    for (auto& e : exts) {
        if (ext.size() == e.size()) {
            bool same = true;
            for (size_t i = 0; i < ext.size(); ++i)
                if (std::towlower(ext[i]) != e[i]) { same = false; break; }
            if (same) return true;
        }
    }
    return false;
}

static bool AlbumDateFromName(const std::wstring& name, FILETIME& result)
{
    // 仅清理本程序生成的 photo_yyyyMMdd_HHmmss_mmm 文件，避免误删其他命名图片。
    if (name.size() < 15 || name.compare(0, 6, L"photo_") != 0 || name[14] != L'_') return false;
    for (int i = 6; i <= 13; ++i)
        if (name[i] < L'0' || name[i] > L'9') return false;
    auto number = [&name](int pos, int count) {
        int value = 0;
        for (int i = 0; i < count; ++i) value = value * 10 + (name[pos + i] - L'0');
        return value;
    };
    SYSTEMTIME date{};
    date.wYear = (WORD)number(6, 4);
    date.wMonth = (WORD)number(10, 2);
    date.wDay = (WORD)number(12, 2);
    FILETIME fileTime{};
    SYSTEMTIME roundTrip{};
    if (!SystemTimeToFileTime(&date, &fileTime) || !FileTimeToSystemTime(&fileTime, &roundTrip) || roundTrip.wYear != date.wYear ||
        roundTrip.wMonth != date.wMonth || roundTrip.wDay != date.wDay) return false;
    result = fileTime;
    return true;
}

static void DeleteExpiredAlbumPhotos()
{
    const std::wstring dir = VideoAlbumDirectory();
    SYSTEMTIME today{};
    GetLocalTime(&today);
    today.wHour = today.wMinute = today.wSecond = today.wMilliseconds = 0;
    FILETIME todayFileTime{};
    if (!SystemTimeToFileTime(&today, &todayFileTime)) return;
    ULARGE_INTEGER cutoff{};
    cutoff.LowPart = todayFileTime.dwLowDateTime;
    cutoff.HighPart = todayFileTime.dwHighDateTime;
    constexpr unsigned long long kTicksPerDay = 864000000000ULL;
    if (cutoff.QuadPart < 3ULL * kTicksPerDay) return;
    cutoff.QuadPart -= 3ULL * kTicksPerDay; // 保留今天及前两天，删除自然日满3天的照片

    std::vector<std::wstring> expired;
    for (const std::wstring& pattern : { L"*.jpg", L"*.jpeg", L"*.png", L"*.bmp" }) {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            FILETIME photoDate{};
            ULARGE_INTEGER photoTicks{};
            if (AlbumDateFromName(fd.cFileName, photoDate)) {
                photoTicks.LowPart = photoDate.dwLowDateTime;
                photoTicks.HighPart = photoDate.dwHighDateTime;
                if (photoTicks.QuadPart < cutoff.QuadPart)
                    expired.push_back(dir + L"\\" + fd.cFileName);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (expired.empty()) return;
    // 当前照片未过期时保留其全屏位图；只清掉可能引用过期文件的缩略图缓存。
    bool viewingExpired = false;
    if (g_state.albumViewIndex >= 0 && g_state.albumViewIndex < (int)g_photos.size()) {
        const std::wstring& current = g_photos[g_state.albumViewIndex].path;
        viewingExpired = std::find(expired.begin(), expired.end(), current) != expired.end();
    }
    if (viewingExpired) {
        g_photoBmp.Reset();
        g_photoViewValid = false;
    }
    g_thumbs.clear();
    g_thumbLru.clear();
    g_thumbFailed.clear();
    for (const auto& path : expired) DeleteFileW(path.c_str());
}

static void RefreshAlbumPhotos()
{
    const int previousCount = g_state.albumCount;
    const std::wstring selectedPath = g_state.albumViewIndex >= 0 &&
        g_state.albumViewIndex < (int)g_photos.size() ? g_photos[g_state.albumViewIndex].path : L"";
    g_photos.clear();
    g_thumbFailed.clear();
    std::wstring dir = VideoAlbumDirectory();
    std::vector<std::wstring> names;
    for (const std::wstring& pattern : { L"*.jpg", L"*.jpeg", L"*.png", L"*.bmp" }) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                IsAlbumImageFile(fd.cFileName))
                names.push_back(fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    for (const auto& n : names)
        g_photos.push_back({ dir + L"\\" + n, AlbumLabelFromName(n) });
    g_state.albumCount = (int)g_photos.size();
    // 参考 01app-album.js：每次照片列表出现新增内容，都自动定位到最新照片所在的底部。
    if (g_state.albumCount > previousCount) {
        RECT albumRc; GetClientRect(g_hBoard, &albumRc);
        g_state.albumScroll = g_state.albumCount * AlbumItemStrideForWindow(albumRc.right - albumRc.left);
    }
    if (!selectedPath.empty()) {
        g_state.albumViewIndex = -1;
        for (int i = 0; i < (int)g_photos.size(); ++i) {
            if (g_photos[i].path == selectedPath) {
                g_state.albumViewIndex = i;
                if (!g_photoBmp) g_photoBmp = g_res.LoadBitmapFromFile(selectedPath);
                break;
            }
        }
        if (g_state.albumViewIndex < 0) {
            // 正在查看的照片已过期删除：回到实时相机，但保留当前批注。
            g_photoBmp.Reset();
            g_photoViewValid = false;
            if (g_state.videoActive && !g_state.videoAlbumOnly && !g_camera.IsActive() && g_camera.Start(g_state.cameraIndex)) {
                g_state.videoStatus = L"正在开启摄像头...";
                SetTimer(g_hBoard, IDT_VIDEO_POLL, VIDEO_POLL_MS, nullptr);
            }
        }
    } else if (g_state.albumViewIndex >= g_state.albumCount) {
        g_state.albumViewIndex = -1;
        g_photoBmp.Reset();
        g_photoViewValid = false;
    }
    ClampAlbumScroll();
}

static ID2D1Bitmap1* AlbumThumb(int i)
{
    if (i < 0 || i >= (int)g_photos.size()) return nullptr;
    const std::wstring& path = g_photos[i].path;
    if (g_thumbFailed.count(path)) return nullptr;

    auto it = g_thumbs.find(path);
    if (it != g_thumbs.end()) {
        g_thumbLru.remove(path);
        g_thumbLru.push_front(path);
        return it->second.Get();
    }

    ComPtr<ID2D1Bitmap1> raw = g_res.LoadBitmapFromFile(path);
    if (!raw) { g_thumbFailed.insert(path); return nullptr; }
    // 缩略图盒子实际不足 280px：解码后只保留 contain 到 280×280 的小图，
    // 避免全尺寸照片（数 MB BGRA）常驻相册缓存。
    ComPtr<ID2D1Bitmap1> thumb = g_res.ScaleBitmapContain(raw.Get(), 280, 280);
    if (!thumb) thumb = raw;

    while (g_thumbs.size() >= 24 && !g_thumbLru.empty()) {
        const std::wstring& old = g_thumbLru.back();
        g_thumbs.erase(old);
        g_thumbLru.pop_back();
    }
    g_thumbs[path] = thumb;
    g_thumbLru.push_front(path);
    return thumb.Get();
}

static void OpenAlbumPanel()
{
    DeleteExpiredAlbumPhotos();
    RefreshAlbumPhotos();
    RECT albumRc; GetClientRect(g_hBoard, &albumRc);
    g_state.albumScroll = g_state.albumCount * AlbumItemStrideForWindow(albumRc.right - albumRc.left);
    ClampAlbumScroll();
    g_state.albumOpen = true;
    g_albumAnimStart = FrameClock::NowMs();
    g_albumAnimActive = true;
    g_scheduler.SetAnimationActive(ANIM_ALBUM, true);
    SendRemotePhotoList();
}

static void CloseAlbumPanel()
{
    g_state.albumOpen = false;
    g_state.albumScroll = 0;
}

// 退出照片查看、回到实时摄像头画面；清空批注并复位视图。
// 查看照片期间摄像头处于停止状态（见 AlbumViewPhoto），这里重新开启采集并恢复帧驱动刷新。
static void ReturnToCamera(bool closePanel)
{
    g_state.albumViewIndex = -1;
    g_photoBmp.Reset();
    ClearBoardContent();
    ResetVideoView();
    if (closePanel) CloseAlbumPanel();
    if (g_state.videoActive && !g_state.videoAlbumOnly && !g_camera.IsActive()) {
        if (g_camera.Start(g_state.cameraIndex)) {
            g_state.videoStatus = L"正在开启摄像头...";
            SetTimer(g_hBoard, IDT_VIDEO_POLL, VIDEO_POLL_MS, nullptr);
        } else {
            g_state.videoStatus = g_camera.Status().empty()
                                      ? L"无法访问摄像头" : g_camera.Status();
        }
    }
}

static void ClearAlbumPhotos()
{
    // 先释放已解码位图，避免 WIC 流仍占用文件导致删除失败
    g_photoBmp.Reset();
    g_thumbs.clear();
    g_thumbLru.clear();
    g_thumbFailed.clear();
    for (const auto& ph : g_photos) DeleteFileW(ph.path.c_str());
    g_photos.clear();
    RefreshAlbumPhotos();
    SendRemotePhotoList();
    g_state.albumScroll = 0.f;
    // 清空后无论是否正在查看照片，都自动返回实时相机并收起相册面板。
    ReturnToCamera(true);
}

static void ShowVideoModal(int kind)
{
    g_videoModalKind = kind;
    g_videoModalClosing = false;
    g_videoModalAlpha = 0.f;
    g_videoModalScale = 0.92f;
    g_videoModalAnimStart = FrameClock::NowMs();
    g_state.exitVideoConfirmOpen = kind == 1;
    g_state.albumClearConfirmOpen = kind == 2;
    g_scheduler.SetAnimationActive(ANIM_VIDEO_MODAL, true);
}

static void CloseVideoModal()
{
    if (!g_videoModalKind || g_videoModalClosing) return;
    g_videoModalClosing = true;
    g_videoModalCloseFromAlpha = g_videoModalAlpha;
    g_videoModalCloseFromScale = g_videoModalScale;
    g_videoModalAnimStart = FrameClock::NowMs();
    g_scheduler.SetAnimationActive(ANIM_VIDEO_MODAL, true);
}

static void ResetVideoModal()
{
    g_state.exitVideoConfirmOpen = false;
    g_state.albumClearConfirmOpen = false;
    g_videoModalKind = 0;
    g_videoModalClosing = false;
    g_videoModalAlpha = 0.f;
    g_videoModalScale = 0.92f;
    g_scheduler.SetAnimationActive(ANIM_VIDEO_MODAL, false);
}

// 关闭展台模式的公共收尾：停采集、释放帧、复位相册/确认弹窗/视图
static void StopVideoMode(bool resetModal)
{
    g_camera.Stop();
    g_state.videoActive = false;
    g_state.videoRotation = 0;
    g_state.videoWidth = g_state.videoHeight = 0;
    g_state.videoStatus = L"摄像头已关闭";
    KillTimer(g_hBoard, IDT_VIDEO_POLL);
    g_videoBmp.Reset();
    g_videoBmpW = g_videoBmpH = 0;
    g_videoSeq = 0;
    g_videoBmpRot = -1;
    if (resetModal) ResetVideoModal();
    if (g_state.albumViewIndex >= 0) ReturnToCamera(false);
    CloseAlbumPanel();
    ResetVideoView();
    g_state.videoAlbumOnly = false;
    g_state.currentColor = ParseHex(L"#ffffff");
    g_state.currentSize = kSizes[1];
    // 退出展台后恢复普通书写，所有退出入口共用这一收尾。
    SetTool(ToolType::Pen);
}

// 全屏查看某张照片（16:9 容器内 contain，随视频视图缩放平移）。
// 高质量缩放只发生在照片或视图变化时；书写帧始终复用 1:1 屏幕缓存。
static bool EnsurePhotoViewCache(int W, int H)
{
    if (!g_photoBmp || W <= 0 || H <= 0) { g_photoViewValid = false; return false; }
    ViewCacheKey key = CurrentViewCacheKey(W, H);
    // 照片缓存是屏幕尺寸，不能仅靠平移旧位图复用：放大后原视口外的像素并未进入缓存。
    // 平移量也属于照片缓存键，任意方向移动都重新绘制当前可见区域，避免出现空白。
    if (g_photoViewValid && g_photoViewCache && g_photoViewSource == g_photoBmp.Get() &&
        g_photoViewKey == key)
        return true;
    if (!g_photoViewCache || g_photoViewKey.w != W || g_photoViewKey.h != H) {
        g_photoViewCache = g_renderer.CreateLayerBitmap(W, H);
        g_photoViewValid = false;
    }
    if (!g_photoViewCache) return false;

    g_renderer.BeginLayerDraw(g_photoViewCache.Get());
    ID2D1DeviceContext* c = g_renderer.Ctx();
    c->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
    D2D1_SIZE_F bsz = g_photoBmp->GetSize();
    float aspect = bsz.width / bsz.height;
    float vbx, vby, vbw, vbh;
    VideoBaseRect((float)W, (float)H, vbx, vby, vbw, vbh);
    float pw, ph;
    if (vbw / vbh > aspect) { ph = vbh; pw = ph * aspect; }
    else { pw = vbw; ph = pw / aspect; }
    float s = g_state.videoScale;
    float tx = vbx + g_state.videoTX, ty = vby + g_state.videoTY;
    float dx = tx + (vbw - pw) / 2.f * s, dy = ty + (vbh - ph) / 2.f * s;
    c->DrawBitmap(g_photoBmp.Get(), D2D1::RectF(dx, dy, dx + pw * s, dy + ph * s),
                  1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    bool ok = g_renderer.EndLayerDraw();
    g_renderer.RestoreLayerTarget();
    g_photoViewValid = ok;
    if (ok) {
        g_photoViewKey = key;
        g_photoViewSource = g_photoBmp.Get();
    }
    return ok;
}

static void DrawPhotoBackground(ID2D1DeviceContext* ctx, int W, int H)
{
    if (!g_photoBmp) return;
    ViewCacheKey key = CurrentViewCacheKey(W, H);
    // 照片缓存是屏幕尺寸，不能仅靠平移旧位图复用：放大后原视口外的像素并未进入缓存。
    // 平移量也属于照片缓存键，任意方向移动都重新绘制当前可见区域，避免出现空白。
    if (g_photoViewValid && g_photoViewCache && g_photoViewSource == g_photoBmp.Get() &&
        g_photoViewKey == key) {
        float dx = ViewCacheDeltaX(g_photoViewKey, key);
        float dy = ViewCacheDeltaY(g_photoViewKey, key);
        ctx->DrawBitmap(g_photoViewCache.Get(), D2D1::RectF(dx, dy, dx + (float)W, dy + (float)H),
                        1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
        return;
    }
    // 缓存创建失败时仍保留原始绘制路径，避免照片消失。
    D2D1_SIZE_F bsz = g_photoBmp->GetSize();
    if (bsz.width <= 0 || bsz.height <= 0) return;
    float aspect = bsz.width / bsz.height;
    float vbx, vby, vbw, vbh;
    VideoBaseRect((float)W, (float)H, vbx, vby, vbw, vbh);
    float pw, ph;
    if (vbw / vbh > aspect) { ph = vbh; pw = ph * aspect; }
    else { pw = vbw; ph = pw / aspect; }
    float s = g_state.videoScale;
    float tx = vbx + g_state.videoTX, ty = vby + g_state.videoTY;
    float dx = tx + (vbw - pw) / 2.f * s, dy = ty + (vbh - ph) / 2.f * s;
    ctx->DrawBitmap(g_photoBmp.Get(),
                    D2D1::RectF(dx, dy, dx + pw * s, dy + ph * s),
                    1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
}

// ---------- 相册面板（参考图纯色灰底 + 黄色强调 + 选中渐变框） ----------

static ComPtr<ID2D1Geometry> AlbumThumbMask(const Rect& r, float radius, bool rightSquare);

static void DrawAlbumGradient(ID2D1DeviceContext* ctx, const Rect& r, float radius,
                              bool border, bool rightSquare = false)
{
    D2D1_GRADIENT_STOP stops[2]{};
    stops[0].position = 0.f;
    stops[0].color = ToD2D(border ? ColorU(255, 150, 150, 150) : ColorU(255, 106, 106, 106));
    stops[1].position = 1.f;
    stops[1].color = ToD2D(border ? ColorU(255, 186, 186, 186) : ColorU(255, 164, 164, 164));
    ComPtr<ID2D1GradientStopCollection> collection;
    if (FAILED(ctx->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2,
                                                 D2D1_EXTEND_MODE_CLAMP, &collection)))
        return;
    ComPtr<ID2D1LinearGradientBrush> brush;
    auto props = D2D1::LinearGradientBrushProperties(
        D2D1::Point2F((float)r.x, (float)r.y),
        D2D1::Point2F((float)(r.x + r.w), (float)r.y));
    if (FAILED(ctx->CreateLinearGradientBrush(props, collection.Get(), &brush))) return;
    ComPtr<ID2D1Geometry> geo = AlbumThumbMask(r, radius, rightSquare);
    if (geo) {
        if (border) ctx->DrawGeometry(geo.Get(), brush.Get(), 2.f);
        else ctx->FillGeometry(geo.Get(), brush.Get());
    }
}

static void DrawAlbumFooterIcons(ID2D1DeviceContext* ctx)
{
    const ColorU yellow(255, 253, 245, 85);
    auto* brush = g_res.SolidBrush(yellow);
    if (!brush) return;
    auto* round = g_res.StrokeStyle(false);
    const float stroke = 2.2f;

    // 清空相册：线性垃圾桶图标，圆角线帽/拐角，避免实心图形显得笨重。
    const Rect& c = g_layout.albumClearBtn;
    float tx = (float)c.x + 14.f, ty = (float)c.y + 22.f;
    ctx->DrawLine(D2D1::Point2F(tx - 8.f, ty - 6.f), D2D1::Point2F(tx + 8.f, ty - 6.f),
                  brush, stroke, round);
    ctx->DrawLine(D2D1::Point2F(tx - 4.f, ty - 6.f), D2D1::Point2F(tx - 4.f, ty - 9.f),
                  brush, stroke, round);
    ctx->DrawLine(D2D1::Point2F(tx + 4.f, ty - 6.f), D2D1::Point2F(tx + 4.f, ty - 9.f),
                  brush, stroke, round);
    ctx->DrawLine(D2D1::Point2F(tx - 4.f, ty - 9.f), D2D1::Point2F(tx + 4.f, ty - 9.f),
                  brush, stroke, round);
    ctx->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(tx - 7.f, ty - 4.f, tx + 7.f, ty + 9.f), 2.f, 2.f),
        brush, stroke, round);
    ctx->DrawLine(D2D1::Point2F(tx - 2.5f, ty - 1.f), D2D1::Point2F(tx - 2.5f, ty + 6.f),
                  brush, 1.8f, round);
    ctx->DrawLine(D2D1::Point2F(tx + 2.5f, ty - 1.f), D2D1::Point2F(tx + 2.5f, ty + 6.f),
                  brush, 1.8f, round);

    // 返回相机：简洁向左箭头，圆角线帽与垃圾桶图标保持一致。
    const Rect& b = g_layout.albumReturnBtn;
    float ax = (float)b.x + 14.f, ay = (float)b.y + 22.f;
    ctx->DrawLine(D2D1::Point2F(ax + 8.f, ay), D2D1::Point2F(ax - 7.f, ay),
                  brush, 2.4f, round);
    ctx->DrawLine(D2D1::Point2F(ax - 7.f, ay), D2D1::Point2F(ax - 1.5f, ay - 5.5f),
                  brush, 2.4f, round);
    ctx->DrawLine(D2D1::Point2F(ax - 7.f, ay), D2D1::Point2F(ax - 1.5f, ay + 5.5f),
                  brush, 2.4f, round);
}

static ComPtr<ID2D1Geometry> AlbumThumbMask(const Rect& r, float radius, bool rightSquare)
{
    if (!rightSquare)
        return ComPtr<ID2D1Geometry>(g_res.RoundedRect(ToRectF(r), radius));

    auto* factory = g_res.D2DFactory();
    if (!factory) return nullptr;
    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(factory->CreatePathGeometry(&geo))) return nullptr;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink))) return nullptr;

    float x = (float)r.x, y = (float)r.y, w = (float)r.w, h = (float)r.h;
    float rad = std::min(radius, std::min(w, h) * 0.5f);
    sink->BeginFigure(D2D1::Point2F(x + rad, y), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(x + w, y));
    sink->AddLine(D2D1::Point2F(x + w, y + h));
    sink->AddLine(D2D1::Point2F(x + rad, y + h));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(x, y + h - rad),
                                 D2D1::SizeF(rad, rad), 0.f,
                                 D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->AddLine(D2D1::Point2F(x, y + rad));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(x + rad, y),
                                 D2D1::SizeF(rad, rad), 0.f,
                                 D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    return geo;
}

static void DrawAlbumPanel(ID2D1DeviceContext* ctx)
{
    if (!g_layout.albumPanelVisible) return;
    const Rect& p = g_layout.albumPanel;
    const ColorU panelBg(255, 222, 222, 222);       // #dedede
    const ColorU text(255, 106, 106, 106);          // #6a6a6a
    const ColorU yellow(255, 253, 245, 85);         // #fdf555
    const ColorU thumbBg(255, 232, 232, 232);       // #e8e8e8
    const ColorU divider(255, 179, 179, 179);       // #b3b3b3

    if (auto* bg = g_res.SolidBrush(panelBg)) ctx->FillRectangle(ToRectF(p), bg);

    // 标题：左侧黄色竖条 + 左对齐标题 + 关闭叉号。
    UiFillRound(ctx, &g_res, Rect{ p.x + 12, 18, 6, 30 }, 3.f, yellow);
    g_res.DrawText(ctx, L"相册", D2D1::RectF((float)p.x + 30, 0.f,
                                             (float)p.x + 110, 68.f),
                   22.f, text, DWRITE_TEXT_ALIGNMENT_LEADING);
    if (auto* close = g_res.SolidBrush(text)) {
        const Rect& x = g_layout.albumCloseBtn;
        float cx = x.x + x.w / 2.f, cy = x.y + x.h / 2.f;
        ctx->DrawLine(D2D1::Point2F(cx - 7.f, cy - 7.f), D2D1::Point2F(cx + 7.f, cy + 7.f), close, 3.f, g_res.StrokeStyle(false));
        ctx->DrawLine(D2D1::Point2F(cx + 7.f, cy - 7.f), D2D1::Point2F(cx - 7.f, cy + 7.f), close, 3.f, g_res.StrokeStyle(false));
    }
    if (auto* line = g_res.SolidBrush(divider))
        ctx->DrawLine(D2D1::Point2F((float)p.x + 10, 69.f),
                      D2D1::Point2F((float)(p.x + p.w), 69.f), line, 1.f);

    // 选中框允许向左凸出面板；裁剪区左侧多留 4px，避免 2px 描边外侧被裁掉。
    Rect list{ p.x - 24, g_layout.albumHeader.h, p.w + 24, p.h - g_layout.albumHeader.h - 64 };
    ctx->PushAxisAlignedClip(ToRectF(list), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (int i = 0; i < (int)g_layout.albumItems.size(); ++i) {
        const Rect& item = g_layout.albumItems[i];
        const Rect& thumb = g_layout.albumThumbs[i];
        if (item.y + item.h < list.y || item.y > list.y + list.h) continue;
        bool active = g_state.albumViewIndex == i;
        if (active) {
            DrawAlbumGradient(ctx, item, 16.f, false, true);
            DrawAlbumGradient(ctx, item, 16.f, true, true);
            UiFillRound(ctx, &g_res, Rect{ item.x + 14, item.y + 18, 12, item.h - 36 }, 6.f, yellow);
        }
        bool thumbLayer = false;
        ComPtr<ID2D1Geometry> mask = AlbumThumbMask(thumb, 10.f, false);
        if (mask) {
            D2D1_LAYER_PARAMETERS lp{};
            lp.contentBounds = D2D1::InfiniteRect();
            lp.geometricMask = mask.Get();
            lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
            lp.maskTransform = D2D1::Matrix3x2F::Identity();
            lp.opacity = 1.f;
            ctx->PushLayer(lp, nullptr);
            thumbLayer = true;
        }
        UiFillRound(ctx, &g_res, thumb, 10.f, thumbBg);

        ID2D1Bitmap1* bmp = AlbumThumb(i);
        if (bmp) {
            D2D1_SIZE_F bsz = bmp->GetSize();
            if (bsz.width > 0 && bsz.height > 0) {
                float sc = std::min(thumb.w / bsz.width, thumb.h / bsz.height);
                float dw = bsz.width * sc, dh = bsz.height * sc;
                float dx = thumb.x + (thumb.w - dw) / 2.f;
                float dy = thumb.y + (thumb.h - dh) / 2.f;
                ctx->DrawBitmap(bmp, D2D1::RectF(dx, dy, dx + dw, dy + dh), 1.0f,
                                D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            }
        }
        if (thumbLayer) ctx->PopLayer();
        if (i < (int)g_photos.size()) {
            D2D1_RECT_F label = active
                ? D2D1::RectF((float)item.x + 48, (float)item.y + item.h - 33,
                              (float)item.x + item.w - 8, (float)item.y + item.h - 9)
                : D2D1::RectF((float)item.x + 4, (float)item.y + 1,
                              (float)item.x + item.w - 4, (float)item.y + 30);
            g_res.DrawText(ctx, g_photos[i].label.c_str(), label, 15.f,
                           active ? yellow : text, DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        if (auto* line = g_res.SolidBrush(divider))
            ctx->DrawLine(D2D1::Point2F((float)p.x + 10, (float)item.y + item.h + 5),
                          D2D1::Point2F((float)(p.x + p.w), (float)item.y + item.h + 5), line, 1.f);
    }
    ctx->PopAxisAlignedClip();

    if (g_state.albumCount == 0)
        g_res.DrawText(ctx, L"暂时没有照片", ToRectF(list), 15.f, text);

    if (auto* line = g_res.SolidBrush(divider))
        ctx->DrawLine(D2D1::Point2F((float)p.x + 10, (float)p.h - 64),
                      D2D1::Point2F((float)(p.x + p.w), (float)p.h - 64), line, 1.f);
    DrawAlbumFooterIcons(ctx);
    const Rect& c = g_layout.albumClearBtn;
    const Rect& b = g_layout.albumReturnBtn;
    g_res.DrawText(ctx, L"清空相册", D2D1::RectF((float)c.x + 30, (float)c.y,
                                                 (float)c.x + c.w + 28, (float)c.y + c.h),
                   15.f, text, DWRITE_TEXT_ALIGNMENT_LEADING);
    g_res.DrawText(ctx, L"返回相机", D2D1::RectF((float)b.x + 32, (float)b.y,
                                                 (float)b.x + b.w + 28, (float)b.y + b.h),
                   15.f, text, DWRITE_TEXT_ALIGNMENT_LEADING);
}

// ---------- 开场 APNG 动图 ----------

static std::wstring SplashImagePath()
{
    return ExeDir(g_hInstance) + L"\\resources\\ib.png";
}

// 后台预解码帧已完成预乘与透明度烘焙，这里只做一次 GPU 上传（直传目标尺寸）
static void UploadSplashFrame(const unsigned char* data, int cw, int ch)
{
    if (!data || cw <= 0 || ch <= 0) return;

    if (!g_splashBmp || g_splashW != cw || g_splashH != ch) {
        g_splashBmp.Reset();
        g_splashW = cw;
        g_splashH = ch;
        D2D1_BITMAP_PROPERTIES1 props{};
        props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
        props.bitmapOptions = D2D1_BITMAP_OPTIONS_NONE;
        HRESULT hr = g_renderer.Ctx()->CreateBitmap(D2D1_SIZE_U{ (UINT32)cw, (UINT32)ch },
                                                   data, (UINT32)cw * 4, props, &g_splashBmp);
        if (FAILED(hr)) {
            g_splashBmp.Reset();
            g_splashW = g_splashH = 0;
        }
    } else {
        g_splashBmp->CopyFromMemory(nullptr, data, (UINT32)cw * 4);
    }
}

static void StartSplash()
{
    if (g_shuttingDown) return;
    if (!g_splash.Ready()) {
        if (!g_splash.Load(SplashImagePath(), g_renderer.WicFactory())) return;
    }
    // 与 DrawSplash 相同的 contain 目标尺寸：预解码直接缩放到显示尺寸，
    // 渲染线程不再做整幅 1080p 合成/预乘/逐像素拷贝
    RECT rc{}; if (g_hBoard) GetClientRect(g_hBoard, &rc);
    int W = rc.right - rc.left, H = rc.bottom - rc.top;
    if (W <= 0) W = 1280; if (H <= 0) H = 720;
    float aspect = (float)g_splash.Width() / (float)g_splash.Height();
    float dw, dh;
    if ((float)W / H > aspect) { dh = H * kSplashScale; dw = dh * aspect; }
    else { dw = W * kSplashScale; dh = dw / aspect; }
    if (!g_splash.PrepareAsync(g_renderer.WicFactory(), (int)dw, (int)dh, kSplashBaseAlpha)) return;
    g_splashActive = true;
    g_splashStart = FrameClock::NowMs();
    g_splashBmp.Reset();
    g_splashW = g_splashH = 0;
    g_scheduler.SetAnimationActive(ANIM_SPLASH, true);
    g_scheduler.RequestFrame(Dirty_Anim);
}

static void StopSplash()
{
    g_splashActive = false;
    g_splash.StopAsync();
    // 释放开场动图在 CPU 侧常驻的整文件字节/整幅画布/已解码帧，避免结束后仍占内存
    g_splash.ReleaseCaches();
    g_scheduler.SetAnimationActive(ANIM_SPLASH, false);
    g_splashBmp.Reset();
    g_splashW = g_splashH = 0;
    // 收尾后强制全帧重绘：清掉残留开场层，保证下方笔迹/背景立刻正常显示
    g_scheduler.RequestFrame(Dirty_All);
}

static void AdvanceSplash()
{
    if (!g_splashActive) return;
    double el = FrameClock::NowMs() - g_splashStart;
    double total = g_splash.TotalMs();
    // 仅在后台预解码队列给出新帧时上传；解码落后则保持上一帧，不阻塞渲染线程
    const unsigned char* data = nullptr; int w = 0, h = 0;
    if (g_splash.FetchFrame(el, data, w, h)) UploadSplashFrame(data, w, h);
    g_scheduler.RequestFrame(Dirty_Anim);
    // 时间结束且最后一帧已实际上屏后才收尾；解码较慢时不会提前截掉末尾 100 帧渐隐。
    if (total > 0.0 && el >= total &&
        g_splash.PlayIndex() >= g_splash.FrameCount() - 1) StopSplash();
}

static void DrawSplash(ID2D1DeviceContext* ctx, int W, int H)
{
    if (!g_splashActive || !g_splashBmp) return;
    float alpha = 1.f;
    // 按实际显示的帧号渐隐，而非按墙钟时间：低性能设备解码较慢时，末尾 100 帧仍完整参与渐隐。
    const int frameCount = g_splash.FrameCount();
    const int playIndex = g_splash.PlayIndex();
    const int fadeFrames = (std::min)(100, frameCount);
    const int fadeStart = frameCount - fadeFrames;
    if (playIndex >= fadeStart && fadeFrames > 1) {
        alpha = (float)(frameCount - 1 - playIndex) / (float)(fadeFrames - 1);
        alpha = std::clamp(alpha, 0.f, 1.f);
    }
    if (alpha <= 0.f) return;

    float iw = (float)g_splashW, ih = (float)g_splashH;
    if (iw <= 0 || ih <= 0) return;
    // 后台预解码已缩放到显示尺寸，这里按位图原尺寸居中绘制，不再二次缩放
    float dw = iw, dh = ih;
    float x = ((float)W - dw) / 2.f, y = ((float)H - dh) / 2.f;
    ctx->DrawBitmap(g_splashBmp.Get(),
                    D2D1::RectF(x, y, x + dw, y + dh),
                    alpha, D2D1_INTERPOLATION_MODE_LINEAR);
}

static void ResizeBuffer(int W, int H)
{
    if (W <= 0 || H <= 0) return;
    g_layerVW = W + 2 * kLayerMargin;
    g_layerVH = H + 2 * kLayerMargin;
    g_layerOX = kLayerMargin;
    g_layerOY = kLayerMargin;
    g_strokesLayer = g_renderer.CreateLayerBitmap(g_layerVW, g_layerVH);
    g_liveLayer = g_renderer.CreateLayerBitmap(g_layerVW, g_layerVH);
    g_clearSnapshot.Reset();
    g_clearBlurFx.Reset();
    g_renderer.ResizeSurface(g_boardSurface, W, H);
    RenderAll();
    RenderLiveStrokes();
}

// 无限画布不扩张巨型位图：接近离屏图层边缘时，把世界原点平移到当前视口，
// 只重建附近内容。书写和已提交笔迹共用同一原点，拖到任意距离都不会被 512px 边距裁掉。
static void RecenterInfiniteCanvasIfNeeded()
{
    if (g_state.videoActive || g_state.transparentMode) return;
    int targetOX = kLayerMargin + (int)std::lround(g_state.panX);
    int targetOY = kLayerMargin + (int)std::lround(g_state.panY);
    if (std::abs(targetOX - g_layerOX) < kLayerMargin / 2 &&
        std::abs(targetOY - g_layerOY) < kLayerMargin / 2) return;
    g_layerOX = targetOX;
    g_layerOY = targetOY;
    RenderAll();
    RenderLiveStrokes();
    g_committedViewCache.valid = false;
}

// 区域背景模糊缓存：同一矩形/平移/半径/内容版本直接复用 GPU 模糊结果
struct BlurCacheSlot {
    Rect r{ 0, 0, 0, 0 };
    int ox = 0, oy = 0, radius = 0;
    unsigned bv = 0, lv = 0;
    unsigned vv = 0; // 视频帧序号版本：视频激活期并入缓存匹配键
    // 面板区域在模糊小图中的子矩形（小图像素坐标）：小图采样时四向外扩了 3σ 余量，
    // 贴回时只取面板对应的内区，边缘的软边框暗晕被裁掉
    float px = 0, py = 0, pw = 0, ph = 0;
    double ms = 0;                 // 上次实际重算的时刻
    ComPtr<ID2D1Bitmap1> bmp;      // 模糊后的小图
    // 采样小图（模糊输入）按尺寸复用，实时重算时不再每帧分配位图
    ComPtr<ID2D1Bitmap1> srcBmp;
    int sbw = 0, sbh = 0;
    bool valid = false;
};
static BlurCacheSlot g_blurCache[3];

// 工具栏/菜单区域的 backdrop 模糊：对笔迹合成内容按 1/3 降采样后做 GPU 高斯模糊
// （对齐 CSS backdrop-filter: blur(8px) saturate(180%)），结果按内容版本缓存。
// 采样区域四向外扩 3σ，模糊后只取面板对应的内区——否则高斯软边框会把透明黑拉进
// 面板边缘形成暗晕；菜单位移动画期间允许按“同尺寸+邻近位置”平移复用缓存，
// 避免逐帧重建模糊造成的卡顿与缺块闪烁。
//
// 拆成两阶段：EnsureBlurCached 在主表面 BeginDraw 周期之外完成离屏采样/模糊；
// DrawBlurRegion 只把命中的缓存贴回。避免在一帧主绘制中途反复 EndDraw/BeginDraw
// 主表面（设备目标/变换被重置），那正是打开菜单时工具栏整体闪一下的来源。
static bool NormalizeBlurRect(const Rect& rIn, Rect& rOut)
{
    RECT crc; GetClientRect(g_hBoard, &crc);
    int fw = crc.right - crc.left, fh = crc.bottom - crc.top;
    Rect r = rIn;
    r.x = std::max(0, r.x);
    r.y = std::max(0, r.y);
    r.w = std::min(fw - r.x, r.w);
    r.h = std::min(fh - r.y, r.h);
    if (r.w <= 2 || r.h <= 2) return false;
    rOut = r;
    return true;
}

static BlurCacheSlot* FindBlurSlot(const Rect& r, int radius, int ox, int oy)
{
    unsigned videoVer = g_state.videoActive ? (unsigned)(g_videoSeq & 0xFFFFu) : 0;
    // 视频帧每帧都在变：把视频帧版本并入匹配键，但 120ms 内允许复用旧模糊，
    // 避免为跟随摄像头画面而每帧重算整块高斯模糊（GPU 命令堆积造成卡顿闪烁）
    for (auto& s : g_blurCache) {
        if (!s.valid) continue;
        if (s.r.x != r.x || s.r.y != r.y || s.r.w != r.w || s.r.h != r.h) continue;
        if (s.ox != ox || s.oy != oy || s.radius != radius) continue;
        if (s.bv != g_bufferVersion || s.lv != g_liveVersion) continue;
        if (s.vv == videoVer) return &s;
        if (g_state.videoActive &&
            FrameClock::NowMs() - s.ms < 120.0) return &s;
    }
    return nullptr;
}

static void EnsureBlurCached(const Rect& rIn, int radius)
{
    Rect r;
    if (!g_hBoard || !NormalizeBlurRect(rIn, r)) return;

    const int kDown = 3;
    float sigmaFull = (float)std::max(2, radius / 4);
    int margin = (int)std::ceil(sigmaFull * 3.f);
    float sigmaSmall = sigmaFull / (float)kDown;
    int ox = (int)std::lround(g_state.panX), oy = (int)std::lround(g_state.panY);

    RECT crc; GetClientRect(g_hBoard, &crc);
    int fw = crc.right - crc.left, fh = crc.bottom - crc.top;
    // 采样覆盖工具栏/菜单矩形四周外扩 3σ 的屏幕区域（屏幕坐标，不再做画布内裁剪）
    int ax0 = std::max(0, r.x - margin);
    int ay0 = std::max(0, r.y - margin);
    int ax1 = std::min(fw, r.x + r.w + margin);
    int ay1 = std::min(fh, r.y + r.h + margin);
    if (ax1 - ax0 <= 2 || ay1 - ay0 <= 2) return;
    int sw = (ax1 - ax0 + kDown - 1) / kDown;
    int sh = (ay1 - ay0 + kDown - 1) / kDown;

    if (FindBlurSlot(r, radius, ox, oy)) return;

    // 未命中：实时重算。选中写入槽位——同尺寸槽优先（其采样小图可直接复用），
    // 否则空槽 / 最久未重算的槽
    BlurCacheSlot* dstSlot = nullptr;
    for (auto& s : g_blurCache)
        if (s.valid && s.r.w == r.w && s.r.h == r.h) { dstSlot = &s; break; }
    if (!dstSlot) for (auto& s : g_blurCache) if (!s.valid) { dstSlot = &s; break; }
    if (!dstSlot) {
        dstSlot = &g_blurCache[0];
        for (auto& s : g_blurCache) if (s.ms < dstSlot->ms) dstSlot = &s;
    }

    if (!dstSlot->srcBmp || dstSlot->sbw != sw || dstSlot->sbh != sh) {
        dstSlot->srcBmp = g_renderer.CreateLayerBitmap(sw, sh);
        dstSlot->sbw = sw; dstSlot->sbh = sh;
    }
    if (!dstSlot->srcBmp) return;
    g_renderer.BeginLayerDraw(dstSlot->srcBmp.Get());
    ID2D1DeviceContext* c = g_renderer.Ctx();
    c->Clear(D2D1::ColorF(15 / 255.f, 38 / 255.f, 30 / 255.f, 1.f));

    // 笔迹直接按当前视图变换（平移）绘入采样小图，不再从已提交笔迹层位图截取：
    // 旧实现依赖图层位图，平移后落在原始画布区外的笔迹被位图裁掉，工具栏下方出现无模糊区。
    D2D1_MATRIX_3X2_F oldT;
    c->GetTransform(&oldT);
    c->SetTransform(
        D2D1::Matrix3x2F::Scale(1.f / kDown, 1.f / kDown) *
        D2D1::Matrix3x2F::Translation((float)(ox - ax0) / kDown,
                                      (float)(oy - ay0) / kDown));
    for (const auto& st : g_state.strokes)
        DrawStroke(c, &g_res, *st, 1.f);
    if (g_state.currentStroke) DrawStroke(c, &g_res, *g_state.currentStroke, 1.f);
    for (const auto& kv : g_pointerSessions)
        if (kv.second.stroke) DrawStroke(c, &g_res, *kv.second.stroke, 1.f);
    c->SetTransform(oldT);
    g_renderer.EndLayerDraw();
    g_renderer.ClearTarget();

    ComPtr<ID2D1Bitmap1> blurredBmp;
    blurredBmp = g_res.ApplyGaussianBlur(dstSlot->srcBmp.Get(), sigmaSmall, 1.0f);
    if (!blurredBmp) return; // 缓存保持上一版；本帧跳过该区域贴回即可，不再打断主绘制周期

    float px = (float)(r.x - ax0) / kDown;
    float py = (float)(r.y - ay0) / kDown;
    float pw = (float)r.w / kDown;
    float ph = (float)r.h / kDown;

    dstSlot->bmp = blurredBmp;
    dstSlot->r = r; dstSlot->ox = ox; dstSlot->oy = oy; dstSlot->radius = radius;
    dstSlot->bv = g_bufferVersion; dstSlot->lv = g_liveVersion;
    dstSlot->vv = g_state.videoActive ? (unsigned)(g_videoSeq & 0xFFFFu) : 0;
    dstSlot->ms = FrameClock::NowMs();
    dstSlot->px = px; dstSlot->py = py; dstSlot->pw = pw; dstSlot->ph = ph;
    dstSlot->valid = true;
}

static void DrawBlurRegion(ID2D1DeviceContext* ctx, const Rect& rIn, int radius,
                           float alpha = 1.f, float yOffset = 0.f)
{
    if (!ctx || alpha <= 0.001f) return;
    Rect r;
    if (!NormalizeBlurRect(rIn, r)) return;
    int ox = (int)std::lround(g_state.panX), oy = (int)std::lround(g_state.panY);
    BlurCacheSlot* slot = FindBlurSlot(r, radius, ox, oy);
    if (!slot || !slot->bmp) return;

    float crf = (float)std::min(radius, std::min(r.w, r.h) / 2);
    // 裁剪和贴回位置一起加浮入偏移，采样源仍对应最终位置的模糊内容：
    // 背景模糊底框与菜单面板始终重合，不会提前钉在最终位置形成“底框先闪”。
    D2D1_RECT_F dstRc = D2D1::RectF((float)r.x, (float)r.y + yOffset,
                                    (float)(r.x + r.w), (float)(r.y + r.h) + yOffset);
    ID2D1RoundedRectangleGeometry* clip = g_res.RoundedRect(dstRc, crf);
    D2D1_RECT_F src = D2D1::RectF(slot->px, slot->py, slot->px + slot->pw, slot->py + slot->ph);
    D2D1_LAYER_PARAMETERS1 lp = D2D1::LayerParameters1(
        D2D1::InfiniteRect(), clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    lp.opacity = std::max(0.f, std::min(1.f, alpha));
    ctx->PushLayer(lp, nullptr);
    ctx->DrawBitmap(slot->bmp.Get(), dstRc, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, &src);
    ctx->PopLayer();
}

// 滑动清空动画：动画开始时生成一次半分辨率快照 + 一次 GPU 模糊效果，
// 后续每帧只更新 blur radius / opacity 参数，结束后释放临时纹理并清空模型
static void EnsureClearSnapshot(int W, int H)
{
    if (g_clearSnapshot || !g_strokesLayer) return;
    int sw = (std::max)(1, W / 2), sh = (std::max)(1, H / 2);
    g_clearSnapshot = g_renderer.CreateLayerBitmap(sw, sh);
    if (!g_clearSnapshot) return;
    g_renderer.BeginLayerDraw(g_clearSnapshot.Get());
    g_renderer.Ctx()->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
    // 只截取世界窗口区域（图层位图内偏移虚拟原点），避免放大整张虚拟画布
    D2D1_RECT_F srcWin = D2D1::RectF((float)g_layerOX, (float)g_layerOY,
                                     (float)g_layerOX + W, (float)g_layerOY + H);
    g_renderer.Ctx()->DrawBitmap(g_strokesLayer.Get(),
                                 D2D1::RectF(0.f, 0.f, (float)sw, (float)sh),
                                 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, &srcWin);
    g_renderer.EndLayerDraw();
    g_renderer.ClearTarget();
    // 模糊 effect 只建一次；整体透明度由 PushLayer 在绘制时控制
    if (SUCCEEDED(g_renderer.Ctx()->CreateEffect(CLSID_D2D1GaussianBlur, &g_clearBlurFx))) {
        g_clearBlurFx->SetInput(0, g_clearSnapshot.Get());
    }
}

static void ReleaseClearSnapshot()
{
    g_clearBlurFx.Reset();
    g_clearSnapshot.Reset();
}

// 笔迹脏矩形（逻辑坐标）叠加平移后是否与工具栏区域相交：
// 工具栏滑块动画只影响工具栏区域，二者不相交时笔迹帧仍可走脏矩形局部更新
static bool LiveDirtyRectIntersectsToolbar()
{
    if (!g_liveDirtyValid) return false;
    RECT dr = g_liveDirtyRect;
    int ox = (int)std::lround(g_state.panX), oy = (int)std::lround(g_state.panY);
    dr.left += ox; dr.right += ox; dr.top += oy; dr.bottom += oy;
    RECT tb{ g_layout.toolbar.x, g_layout.toolbar.y,
             g_layout.toolbar.x + g_layout.toolbar.w,
             g_layout.toolbar.y + g_layout.toolbar.h };
    RECT inter;
    return IntersectRect(&inter, &dr, &tb) != 0;
}

// 当前是否只有工具栏选中滑块动画在活动（不影响笔迹脏矩形判定的唯一动画源）
static bool HighlightOnlyAnim()
{
    if (!g_scheduler.AnimationActive(ANIM_HIGHLIGHT)) return false;
    return !g_scheduler.AnimationActive(ANIM_MENU) &&
           !g_scheduler.AnimationActive(ANIM_FADE) &&
           !g_scheduler.AnimationActive(ANIM_CLEAR) &&
           !g_scheduler.AnimationActive(ANIM_LOTTERY) &&
           !g_scheduler.AnimationActive(ANIM_SPLASH) &&
           !g_scheduler.AnimationActive(ANIM_TOOLBAR) &&
           !g_scheduler.AnimationActive(ANIM_ALBUM);
}

// 只允许不改变书写区内容的动画：工具栏高亮。
// 摄像头新帧由独立低频定时器探测，不再作为常驻动画源。
static bool InkOnlyAnim()
{
    return !g_scheduler.AnimationActive(ANIM_MENU) &&
           !g_scheduler.AnimationActive(ANIM_FADE) &&
           !g_scheduler.AnimationActive(ANIM_CLEAR) &&
           !g_scheduler.AnimationActive(ANIM_LOTTERY) &&
           !g_scheduler.AnimationActive(ANIM_SPLASH) &&
           !g_scheduler.AnimationActive(ANIM_TOOLBAR) &&
           !g_scheduler.AnimationActive(ANIM_ALBUM);
}

// 是否可走纯绘图脏矩形局部更新：自由笔迹、无菜单/选区/形状预览/平移/动画覆盖。
// 摄像头旧帧与静态照片都可从缓存重铺脏区；只有摄像头序号变化时才强制全帧更新。
static bool CanPartialLiveFrame()
{
    if (g_state.tool != ToolType::Pen) return false;
    if (!g_state.currentStroke && g_pointerSessions.empty()) return false;
    // 多指/多笔不再退回全屏：各笔画独立脏矩形由 RenderFrameDirtyMulti 分开提交
    if (g_state.shapeMode != ShapeType::None) return false;
    if (g_state.selecting || !g_state.selected.empty()) return false;
    if (g_state.panning) return false;
    if (g_state.clearing || g_state.lotteryOpen || g_state.aboutOpen) return false;
    if (g_state.timerOpen) return false;
    if (g_state.penMenuOpen || g_state.eraserMenuOpen || g_state.moreMenuOpen ||
        g_state.videoMenuOpen) return false;
    if (g_state.isMegaEraser) return false;
    if (g_state.videoActive && g_state.albumViewIndex < 0) {
        if (!g_camera.IsActive() || !g_videoBmp || g_videoSeq == 0) return false;
        uint64_t seq = 0;
        if (!g_camera.PeekFrameSeq(seq) || seq != g_videoSeq) return false;
    }
    if (g_scheduler.AnyAnimationActive()) {
        if (!InkOnlyAnim()) return false;
        if (g_scheduler.AnimationActive(ANIM_HIGHLIGHT) && LiveDirtyRectIntersectsToolbar())
            return false;
    }
    return true;
}

// 把鼠标/触屏预测尾部、上一帧预测位置和最近真实控制点并入脏矩形。
// 局部帧只重绘这些区域；否则旧预测圆头或尾部线段会残留在屏幕上。
static void ExpandLivePredictionDirtyRects()
{
    if (!UseInkPrediction()) return;
    if (g_liveState.hasCursor && g_state.currentStroke &&
        !g_state.currentStroke->pts.empty()) {
        float m = g_state.currentStroke->width / 2.f + 2.f;
        RECT gr{ 0, 0, 0, 0 }; bool gv = false;
        auto growGhost = [&](Pt p) {
            LONG l = (LONG)std::floor(p.x - m), t = (LONG)std::floor(p.y - m);
            LONG rr = (LONG)std::ceil(p.x + m), bb = (LONG)std::ceil(p.y + m);
            if (!gv) { gr = { l, t, rr, bb }; gv = true; }
            else {
                gr.left   = std::min(gr.left, l);
                gr.top    = std::min(gr.top, t);
                gr.right  = std::max(gr.right, rr);
                gr.bottom = std::max(gr.bottom, bb);
            }
        };
        growGhost(g_liveState.currentCursor);
        growGhost(g_liveState.prevCursor);
        growGhost(g_liveState.predicted);
        if (g_liveState.hasPrevPredicted)
            growGhost(g_liveState.prevPredicted);
        const auto& pts = g_state.currentStroke->pts;
        size_t first = pts.size() > 3 ? pts.size() - 3 : 0;
        for (size_t i = first; i < pts.size(); ++i) growGhost(pts[i]);
        if (gv) {
            g_liveDirtyRects.push_back(gr);
            if (!g_liveDirtyValid) { g_liveDirtyRect = gr; g_liveDirtyValid = true; }
            else {
                g_liveDirtyRect.left   = std::min(g_liveDirtyRect.left, gr.left);
                g_liveDirtyRect.top    = std::min(g_liveDirtyRect.top, gr.top);
                g_liveDirtyRect.right  = std::max(g_liveDirtyRect.right, gr.right);
                g_liveDirtyRect.bottom = std::max(g_liveDirtyRect.bottom, gr.bottom);
            }
        }
    }
    for (const auto& kv : g_pointerSessions) {
        if (!kv.second.stroke || !kv.second.rawFed) continue;
        auto rt = g_rawTouch.find(kv.second.rawCid);
        if (rt == g_rawTouch.end() || !rt->second.hasPred) continue;
        float m = kv.second.stroke->width / 2.f + 2.f;
        RECT tr{ 0, 0, 0, 0 }; bool tv = false;
        auto growTouch = [&](Pt p) {
            LONG l = (LONG)std::floor(p.x - m), t = (LONG)std::floor(p.y - m);
            LONG rr = (LONG)std::ceil(p.x + m), bb = (LONG)std::ceil(p.y + m);
            if (!tv) { tr = { l, t, rr, bb }; tv = true; }
            else {
                tr.left   = std::min(tr.left, l);
                tr.top    = std::min(tr.top, t);
                tr.right  = std::max(tr.right, rr);
                tr.bottom = std::max(tr.bottom, bb);
            }
        };
        growTouch(rt->second.pred);
        if (rt->second.hasPrevPred)
            growTouch(rt->second.prevPred);
        const auto& pts = kv.second.stroke->pts;
        size_t first = pts.size() > 3 ? pts.size() - 3 : 0;
        for (size_t i = first; i < pts.size(); ++i) growTouch(pts[i]);
        if (tv) {
            g_liveDirtyRects.push_back(tr);
            if (!g_liveDirtyValid) { g_liveDirtyRect = tr; g_liveDirtyValid = true; }
            else {
                g_liveDirtyRect.left   = std::min(g_liveDirtyRect.left, tr.left);
                g_liveDirtyRect.top    = std::min(g_liveDirtyRect.top, tr.top);
                g_liveDirtyRect.right  = std::max(g_liveDirtyRect.right, tr.right);
                g_liveDirtyRect.bottom = std::max(g_liveDirtyRect.bottom, tr.bottom);
            }
        }
    }
}

// 静态照片或摄像头旧帧在裁剪区内重铺。摄像头新帧不会进入局部路径，
// 因此这里不会把不同视频帧拼到同一个后台缓冲中。
static void RestoreVideoBackgroundIfAny(ID2D1DeviceContext* ctx, int W, int H)
{
    if (g_state.videoActive) DrawVideoBackground(ctx, W, H);
}

// 本帧活动笔迹只构建一次完整平滑路径。之后各个触点脏区都贴同一张透明位图，
// 避免“触点数 × 全部活动笔迹点数”的路径创建和三角化开销。
static bool BuildLiveFrameCache(int W, int H)
{
    if (!g_liveFrameCache || g_liveFrameCacheW != W || g_liveFrameCacheH != H) {
        g_liveFrameCache = g_renderer.CreateLayerBitmap(W, H);
        g_liveFrameCacheW = W; g_liveFrameCacheH = H;
    }
    if (!g_liveFrameCache) return false;
    g_renderer.BeginLayerDraw(g_liveFrameCache.Get());
    ID2D1DeviceContext* c = g_renderer.Ctx();
    c->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
    DrawLiveStrokesVector(c);
    return g_renderer.EndLayerDraw();
}

// 多脏矩形局部合成：背景和两层笔迹都只在实际脏区内修改；每区仅贴缓存位图，
// 不再重放历史/活动矢量路径。一次 Present 提交全部矩形。
static HRESULT RenderLiveClips(const std::vector<RECT>& clips)
{
    if (!g_hBoard || !g_boardSurface.swapChain || g_shuttingDown) return E_FAIL;
    if (clips.empty()) { RenderFrameNow(); return S_OK; }
    RECT cr; GetClientRect(g_hBoard, &cr);
    int W = cr.right - cr.left, H = cr.bottom - cr.top;
    if (W <= 0 || H <= 0) return E_FAIL;

    // 所有离屏工作必须在主表面 BeginDraw/裁剪栈之前完成。
    EnsureCommittedViewCache(W, H);
    if (g_state.videoActive && g_state.albumViewIndex >= 0) EnsurePhotoViewCache(W, H);
    bool liveCached = BuildLiveFrameCache(W, H);

    if (!g_renderer.BeginDraw(g_boardSurface)) return E_FAIL;
    ID2D1DeviceContext* ctx = g_renderer.Ctx();
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());

    const bool transparentBg = g_state.transparentMode;
    ID2D1Brush* bg = g_res.SolidBrush(ColorU(255, 15, 38, 30));
    ID2D1Brush* clearBrush = g_res.SolidBrush(ColorU(0, 0, 0, 0));

    for (const RECT& c : clips) {
        D2D1_RECT_F clipF = D2D1::RectF((float)c.left, (float)c.top,
                                        (float)c.right, (float)c.bottom);
        ctx->PushAxisAlignedClip(clipF, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        if (transparentBg) {
            // 不能用 ctx->Clear：Clear 会忽略裁剪框，把整个后台缓冲清成透明，
            // 脏区之外的既有画面就丢了（屏幕上靠 DWM 脏矩形更新看不出来，但远程
            // 推流回读后台缓冲时会拿到大片空白）。这里在裁剪框内用 COPY 混合写透明。
            ctx->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
            ctx->FillRectangle(clipF, clearBrush);
            ctx->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
        } else {
            ctx->FillRectangle(clipF, bg);
        }
        RestoreVideoBackgroundIfAny(ctx, W, H);
        DrawCommittedStrokes(ctx, g_state.clearFade);
        if (liveCached) {
            ctx->SetTransform(D2D1::Matrix3x2F::Identity());
            ctx->DrawBitmap(g_liveFrameCache.Get(),
                            D2D1::RectF(0.f, 0.f, (float)W, (float)H),
                            1.f, D2D1_INTERPOLATION_MODE_LINEAR);
        } else {
            DrawLiveStrokesVector(ctx);
        }
        ctx->PopAxisAlignedClip();
    }

    HRESULT hr = g_renderer.EndDrawAndPresentImmediate(g_boardSurface, clips.data(),
                                                       (int)clips.size(), g_boardOpacity);
    if (SUCCEEDED(hr)) g_presentedBoardOpacity = g_boardOpacity;
    return hr;
}

// 消息泵排空当前一批输入后，同步完成脏区统计、局部合成和 Present；
// 若当前正处于渲染重入，只标记 pending，由当前帧结束后立即补齐。
// 将逻辑坐标脏区换算为屏幕坐标。视频/照片模式必须包含 16:9 容器偏移、
// 用户平移与缩放；只加 pan 会把局部帧画到错误位置，看起来像松手后才出现。
static RECT LiveDirtyToScreen(const RECT& r)
{
    float ws;
    const auto m = StrokeViewTransform(ws);
    auto transform = [&](float x, float y) {
        return D2D1::Point2F(
            x * m._11 + y * m._21 + m._31,
            x * m._12 + y * m._22 + m._32);
    };
    D2D1_POINT_2F p[4] = {
        transform((float)r.left,  (float)r.top),
        transform((float)r.right, (float)r.top),
        transform((float)r.left,  (float)r.bottom),
        transform((float)r.right, (float)r.bottom)
    };
    float l = p[0].x, t = p[0].y, rr = p[0].x, b = p[0].y;
    for (int i = 1; i < 4; ++i) {
        l = std::min(l, p[i].x); t = std::min(t, p[i].y);
        rr = std::max(rr, p[i].x); b = std::max(b, p[i].y);
    }
    return { (LONG)std::floor(l) - 1, (LONG)std::floor(t) - 1,
             (LONG)std::ceil(rr) + 1, (LONG)std::ceil(b) + 1 };
}

static void RenderLiveFrameImmediate()
{
    g_liveImmediatePending = false;
    if (!g_hBoard || !g_boardSurface.swapChain || g_shuttingDown || !g_boardVisible) return;
    if (g_inRenderTick) { g_liveFramePending = true; return; }

    // 渲染前补全自上次提交以来积压的 Pointer 历史采样，避免一条消息只拿到末端点。
    for (auto& kv : g_pointerSessions) {
        if (kv.second.stroke && !kv.second.rawFed)
            AppendPointerHistory(kv.first, g_hBoard, kv.second.stroke);
    }

    AppendLiveStrokes();
    ExpandLivePredictionDirtyRects();
    if (!g_liveDirtyValid) return;

    // 视频背景、菜单/动画等场景不能只铺局部深色背景；这类情况仍同步全屏合成，
    // 避免局部脏区把动态背景或 UI 擦掉。
    if (!CanPartialLiveFrame()) {
        RenderFrameNow();
        g_liveDirtyValid = false;
        g_liveDirtyRects.clear();
        g_liveFullRefreshPending = false;
        if (!g_liveImmediatePending) g_scheduler.ClearDirty(Dirty_Live);
        g_scheduler.MarkPresented();
        return;
    }

    std::vector<RECT> currentRects = g_liveDirtyRects;
    if (currentRects.empty()) currentRects.push_back(g_liveDirtyRect);
    for (RECT& r : currentRects) r = LiveDirtyToScreen(r);
    std::vector<RECT> rects = currentRects;
    if (g_prevLivePresentValid)
        rects.insert(rects.end(), g_prevLivePresentRects.begin(), g_prevLivePresentRects.end());
    rects = MergeDirtyRects(rects);

    RECT cr; GetClientRect(g_hBoard, &cr);
    std::vector<RECT> clips;
    for (const RECT& rc : rects) {
        RECT c = rc;
        c.left   = std::max(cr.left, c.left);
        c.top    = std::max(cr.top, c.top);
        c.right  = std::min(cr.right, c.right);
        c.bottom = std::min(cr.bottom, c.bottom);
        if (c.right > c.left && c.bottom > c.top) clips.push_back(c);
    }
    if (clips.empty()) { if (!g_liveImmediatePending) g_scheduler.ClearDirty(Dirty_Live); return; }

    HRESULT hr = RenderLiveClips(clips);
    if (FAILED(hr)) {
        // 呈现未接受时保留 Dirty_Live，下一帧走全屏恢复，不能清掉尚未上屏的增量。
        g_liveFullRefreshPending = true;
        g_liveDirtyValid = false;
        g_liveDirtyRects.clear();
        return;
    }

    g_prevLivePresentRects = std::move(currentRects);
    g_prevLivePresentValid = true;
    g_liveDirtyValid = false;
    g_liveDirtyRects.clear();
    g_liveFullRefreshPending = false;
    if (!g_liveImmediatePending) g_scheduler.ClearDirty(Dirty_Live);
    g_scheduler.MarkPresented();
}

// 输入事件只更新模型并登记待渲染；由消息泵排空当前一批输入后统一提交一次，
// 避免逐条消息渲染时队列里还有更新的坐标，导致笔迹尾部停在上一帧位置。
static void MarkLiveImmediatePending()
{
    g_scheduler.RequestFrame(Dirty_Live);
    if (g_inRenderTick) g_liveFramePending = true;
    g_liveImmediatePending = true;
}

static void FlushLiveImmediateIfPending()
{
    // 高频输入只合并脏区，不绕过帧率上限；未到提交时刻时保留待处理标记。
    if (g_liveImmediatePending && !g_inRenderTick && !g_shuttingDown &&
        g_scheduler.ThrottleDue())
        RenderLiveFrameImmediate();
}

// 脏矩形局部合成：只在脏矩形内重铺背景 + 两层笔迹，UI/模糊/光标静态不重绘；
// 呈现时只提交该矩形，区域外沿用上一帧后台缓冲内容。
static void RenderFrameDirty(const RECT& rc)
{
    if (!g_hBoard || !g_boardSurface.swapChain || g_shuttingDown) return;
    RECT cr; GetClientRect(g_hBoard, &cr);
    RECT clip = rc;
    clip.left   = std::max(cr.left, clip.left);
    clip.top    = std::max(cr.top, clip.top);
    clip.right  = std::min(cr.right, clip.right);
    clip.bottom = std::min(cr.bottom, clip.bottom);
    if (clip.right <= clip.left || clip.bottom <= clip.top) { RenderFrameNow(); return; }

    RenderLiveClips(std::vector<RECT>{ clip });
}

// 合并相互重叠/相邻的脏矩形：重叠矩形分别提交会让同一区域重绘两次，
// 简单两两迭代合并到无交集为止（脏矩形数量通常 ≤ 手指+光标，规模很小）
static std::vector<RECT> MergeDirtyRects(const std::vector<RECT>& in)
{
    std::vector<RECT> out = in;
    bool merged = true;
    while (merged) {
        merged = false;
        for (size_t i = 0; i < out.size() && !merged; ++i) {
            for (size_t j = i + 1; j < out.size(); ++j) {
                RECT inter;
                if (IntersectRect(&inter, &out[i], &out[j])) {
                    RECT& a = out[i]; RECT& b = out[j];
                    a.left   = std::min(a.left, b.left);
                    a.top    = std::min(a.top, b.top);
                    a.right  = std::max(a.right, b.right);
                    a.bottom = std::max(a.bottom, b.bottom);
                    out.erase(out.begin() + j);
                    merged = true;
                    break;
                }
            }
        }
    }
    return out;
}

// 多脏矩形局部合成：每个矩形独立裁剪重铺背景 + 两层笔迹，一次 Present1 全部提交；
// 多指书写等场景下各脏区互不重叠时，提交范围远小于全屏并集矩形
static void RenderFrameDirtyMulti(const std::vector<RECT>& rects)
{
    if (!g_hBoard || !g_boardSurface.swapChain || g_shuttingDown) return;
    if (rects.empty()) { RenderFrameNow(); return; }

    // 裁剪到客户区，丢弃空矩形
    RECT cr; GetClientRect(g_hBoard, &cr);
    std::vector<RECT> clips;
    clips.reserve(rects.size());
    for (const RECT& rc : rects) {
        RECT c = rc;
        c.left   = std::max(cr.left, c.left);
        c.top    = std::max(cr.top, c.top);
        c.right  = std::min(cr.right, c.right);
        c.bottom = std::min(cr.bottom, c.bottom);
        if (c.right > c.left && c.bottom > c.top) clips.push_back(c);
    }
    if (clips.empty()) { RenderFrameNow(); return; }

    RenderLiveClips(clips);
}

static void RenderFrameNow()
{
    if (!g_hBoard || !g_boardSurface.swapChain || g_shuttingDown) return;
    RECT rc; GetClientRect(g_hBoard, &rc);
    int W = rc.right - rc.left, H = rc.bottom - rc.top;
    if (W <= 0 || H <= 0) return;

    // 模糊缓存先在主表面绘制周期之外完成重算（离屏采样/高斯模糊），
    // 主帧内只做贴回，避免中途反复 EndDraw/BeginDraw 主表面造成工具栏闪烁。
    // 展台模式下不做背景模糊（摄像头画面直接铺底，菜单/工具条用实色玻璃）。
    if (!g_state.transparentMode && !g_state.videoActive) {
        EnsureBlurCached(g_layout.toolbar, 34);
        if (g_layout.penMenuVisible)    EnsureBlurCached(g_layout.penMenuR, 34);
        if (g_layout.eraserMenuVisible) EnsureBlurCached(g_layout.eraserMenuR, 34);
        if (g_layout.moreMenuVisible)   EnsureBlurCached(g_layout.moreMenuR, 34);
        if (g_layout.videoMenuVisible) EnsureBlurCached(g_layout.videoMenuR, 34);
    }

    // 计时器辉光离屏位图同样在主表面绘制周期之外预生成（模糊收尾会 ClearTarget）
    if (g_state.timerOpen)
        EnsureTimerGlow(g_timerText, TimerTextSize(W, H), kTimerAccent, 0.06f);

    // 离屏缓存统一在主绘制周期外准备，避免 EndDraw 时裁剪栈/图层尚未闭合。
    if (!g_state.clearing) EnsureCommittedViewCache(W, H);
    if (g_state.videoActive && g_state.albumViewIndex >= 0) EnsurePhotoViewCache(W, H);

    if (!g_renderer.BeginDraw(g_boardSurface)) return;
    ID2D1DeviceContext* ctx = g_renderer.Ctx();
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());

    // 背景：普通模式实色；透明模式 alpha=0（命中由窗口区域/样式控制，与呈现后端无关）
    if (g_state.transparentMode)
        ctx->Clear(D2D1::ColorF(15 / 255.f, 38 / 255.f, 30 / 255.f, 0.f));
    else
        ctx->Clear(D2D1::ColorF(15 / 255.f, 38 / 255.f, 30 / 255.f, 1.f));

    // 展台模式：摄像头实时画面（或正在查看的相册照片）铺在批注下层
    DrawVideoBackground(ctx, W, H);

    // 摄像头开启期间（尚未出帧）：屏幕正中间显示加载中/状态提示
    if (g_state.videoActive && g_state.albumViewIndex < 0 &&
        (!g_videoBmp || g_videoSeq == 0)) {
        const wchar_t* tip = g_state.videoStatus.empty()
                                 ? L"加载中…" : g_state.videoStatus.c_str();
        D2D1_RECT_F tipRc = D2D1::RectF(0.f, (float)H * 0.35f,
                                         (float)W, (float)H * 0.65f);
        g_res.DrawText(ctx, tip, tipRc, 22.f, ColorU(220, 255, 255, 255));
    }

    if (g_state.clearing && g_state.clearFade < 1.f && g_clearBlurFx) {
        // 滑动清空动画：快照只生成一次，每帧仅更新 GPU 模糊半径；整体透明度由 layer 控制
        float prog = 1.f - g_state.clearFade;
        g_clearBlurFx->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 0.5f + prog * 3.f);
        D2D1_LAYER_PARAMETERS1 lp{};
        lp.contentBounds = D2D1::InfiniteRect();
        lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
        lp.maskTransform = D2D1::Matrix3x2F::Identity();
        lp.opacity = g_state.clearFade;
        ctx->PushLayer(lp, nullptr);
        // 快照为半分辨率，绘制时放大 2 倍回全屏
        ctx->SetTransform(D2D1::Matrix3x2F::Scale(2.f, 2.f, D2D1::Point2F(0.f, 0.f)));
        ctx->DrawImage(g_clearBlurFx.Get(), D2D1::Point2F(0.f, 0.f));
        ctx->SetTransform(D2D1::Matrix3x2F::Identity());
        ctx->PopLayer();
    } else {
        DrawCommittedStrokes(ctx, g_state.clearFade);
    }
    DrawLiveStrokesVector(ctx);

    // 工具栏/菜单区域做背景模糊（对齐 CSS backdrop-filter: blur(8px) saturate(180%)）；
    // 透明模式与展台模式下面板为实色，不做模糊
    UiSyncMenuAnimFrameClock();
    if (!g_state.transparentMode && !g_state.videoActive) {
        DrawBlurRegion(ctx, g_layout.toolbar, 34);
        if (g_layout.penMenuVisible)
            DrawBlurRegion(ctx, g_layout.penMenuR, 34, UiMenuAnimAlpha(0), UiMenuAnimOffset(0));
        if (g_layout.eraserMenuVisible)
            DrawBlurRegion(ctx, g_layout.eraserMenuR, 34, UiMenuAnimAlpha(1), UiMenuAnimOffset(1));
        if (g_layout.moreMenuVisible)
            DrawBlurRegion(ctx, g_layout.moreMenuR, 34, UiMenuAnimAlpha(2), UiMenuAnimOffset(2));
        if (g_layout.videoMenuVisible)
            DrawBlurRegion(ctx, g_layout.videoMenuR, 34, UiMenuAnimAlpha(3), UiMenuAnimOffset(3));
    }

    // 关于 Logo 仅在弹窗打开期间驻留；关闭后下一帧即释放位图
    if (g_state.aboutOpen) EnsureAboutLogo(); else g_aboutLogo.Reset();

    // UI 矢量/图标/文字：Direct2D 逐 primitive 抗锯齿 + DirectWrite 灰阶文字抗锯齿
    ID2D1Bitmap* icons[6] = { g_icons[0].Get(), g_icons[1].Get(), g_icons[2].Get(),
                              g_icons[3].Get(), g_icons[4].Get(), g_icons[5].Get() };
    ID2D1Bitmap* iconsDark[6] = { g_iconsDark[0].Get(), g_iconsDark[1].Get(), g_iconsDark[2].Get(),
                                  g_iconsDark[3].Get(), g_iconsDark[4].Get(), g_iconsDark[5].Get() };
    // PPT 批注模式：工具栏“更多”按钮替换为“收起工具栏”图标（对齐参考 swapMoreButtonToCollapse）
    if (g_state.pptActive) {
        icons[4] = g_collapseIcon.Get();
        iconsDark[4] = g_collapseIconDark.Get();
    }
    ID2D1Bitmap* navIcons[2] = { g_navIcons[0].Get(), g_navIcons[1].Get() };
    ID2D1Bitmap* ptIcons[3] = { g_ptIcons[0].Get(), g_ptIcons[1].Get(), g_ptIcons[2].Get() };
    ID2D1Bitmap* ptIconsDark[3] = { g_ptIconsDark[0].Get(), g_ptIconsDark[1].Get(), g_ptIconsDark[2].Get() };
    PaintUI(ctx, &g_res, g_layout, g_state, icons, iconsDark, navIcons, g_aboutLogo.Get(),
            ptIcons, ptIconsDark);
    DrawShapePreview(ctx);
    DrawSelection(ctx);
    DrawEraserCursor(ctx);

    // 视频模式附加 UI：相机工具条 / 相册面板 / 退出确认弹窗（层级依次抬高）
    ID2D1Bitmap* camRaw[3] = { g_camIcons[0].Get(), g_camIcons[1].Get(), g_camIcons[2].Get() };
    ID2D1Bitmap* camDark[3] = { g_camIconsDark[0].Get(), g_camIconsDark[1].Get(), g_camIconsDark[2].Get() };
    DrawCameraToolbar(ctx, &g_res, g_layout, g_state, camRaw, camDark);
    DrawAlbumPanel(ctx);
    DrawExitVideoConfirm(ctx, &g_res, g_layout, g_state, g_videoPopupBmp.Get(),
                         g_videoModalAlpha, g_videoModalScale);

    if (g_state.timerOpen) DrawTimerOverlay(ctx, W, H);
    if (g_state.lotteryOpen) DrawLotteryOverlay(ctx, W, H);
    DrawSplash(ctx, W, H);

    if (SUCCEEDED(g_renderer.EndDrawAndPresent(g_boardSurface, g_boardOpacity))) {
        g_presentedBoardOpacity = g_boardOpacity;
        RefreshHitTest(); // 已提交的视觉透明度跨过阈值后立即同步命中样式（内部有缓存，无变化零开销）
    }
}

// 帧请求合并：同一消息泵周期内的多个请求只产生一帧；
// 只有有可见动画或内容变化才会真正提交，空闲时帧提交降为 0
static void RenderFrame(bool)
{
    g_scheduler.RequestFrame(Dirty_All);
}

// ---------- 显隐 / 置顶 ----------

// 隐藏前先把整帧清成全透明并提交，避免上一帧画面残留在屏幕上
static void ClearBoardFrame()
{
    if (!g_boardSurface.swapChain || g_shuttingDown) return;
    if (!g_renderer.BeginDraw(g_boardSurface)) return;
    g_renderer.Ctx()->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
    if (SUCCEEDED(g_renderer.EndDrawAndPresent(g_boardSurface, 0.0f)))
        g_presentedBoardOpacity = 0.0f;
}

// 开窗前先提交一帧全透明画面：ShowWindow 瞬间已是透明内容，避免露出上一帧残留
static void SubmitTransparentFrame()
{
    if (!g_boardSurface.swapChain || g_shuttingDown) return;
    if (!g_renderer.BeginDraw(g_boardSurface)) return;
    g_renderer.Ctx()->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
    if (SUCCEEDED(g_renderer.EndDrawAndPresent(g_boardSurface, g_boardOpacity))) {
        g_presentedBoardOpacity = g_boardOpacity;
        RefreshHitTest(); // 全透明起点帧提交后，确保主窗此刻绝不拦截任何触摸/鼠标
    }
}

// 取当前显示器的完整屏幕矩形（rcMonitor），不扣除任务栏等系统占用区域。
// 主窗为 WS_POPUP 无边框置顶窗口，完整覆盖整块屏幕，不受工作区边界限制。
static RECT GetBoardFullScreenRect(HWND ref = nullptr)
{
    HMONITOR mon = ref ? MonitorFromWindow(ref, MONITOR_DEFAULTTOPRIMARY) : nullptr;
    if (!mon) mon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi) &&
        mi.rcMonitor.right > mi.rcMonitor.left && mi.rcMonitor.bottom > mi.rcMonitor.top) {
        return mi.rcMonitor;
    }
    return RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
}

// 打开主窗或分辨率/显示器变化时，把主窗边界对齐到完整屏幕（含任务栏区域）。
static void FitBoardToFullScreen()
{
    if (!g_hBoard) return;
    RECT wa = GetBoardFullScreenRect(g_hBoard);
    g_boardBaseX = wa.left;
    g_boardBaseY = wa.top;
    RECT cur{};
    GetWindowRect(g_hBoard, &cur);
    const int curW = cur.right - cur.left, curH = cur.bottom - cur.top;
    const int wantW = wa.right - wa.left, wantH = wa.bottom - wa.top;
    if (cur.left != wa.left || cur.top != wa.top || curW != wantW || curH != wantH) {
        SetWindowPos(g_hBoard, nullptr, wa.left, wa.top, wantW, wantH,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    // 立即压到任务栏 / MyDockFinder 之上，无需等 2s 兜底定时器
    g_zorder.Repair();
}

static void ApplyBoardProcessPriority(bool expanded)
{
    // 主窗口打开：最高优先级 REALTIME_PRIORITY_CLASS（对应基础优先级 24 / 实时级）；
    // 收起状态：恢复正常优先级 NORMAL_PRIORITY_CLASS（基础优先级 8），避免后台持续高优先级抢占。
    DWORD cls = expanded ? REALTIME_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS;
    if (!SetPriorityClass(GetCurrentProcess(), cls) && expanded) {
        SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    }
}

static void BeginWindowFade(WindowFade fade)
{
    g_windowFade = fade;
    g_fadeStart = FrameClock::NowMs();
    g_scheduler.SetAnimationActive(ANIM_FADE, true);
    g_scheduler.RequestFrame(Dirty_Anim);
    // 独立定时器兜底推进：UIAccess 超级置顶下触屏消息/兼容消息流较特殊，
    // 不能只依赖节流等待对象节拍，否则动画可能停在半透明/全透明中途（窗口可见但画面透明）。
    if (g_hBoard && IsWindow(g_hBoard))
        SetTimer(g_hBoard, IDT_WINDOW_FADE, 16, nullptr);
    if (fade == WindowFade::BoardIn) {
        FitBoardToFullScreen();
        g_boardOpacity = 0.f;
        SetWindowPos(g_hBoard, HWND_TOPMOST, g_boardBaseX, g_boardBaseY + 40, 0, 0,
            SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        SubmitTransparentFrame();
        g_boardVisible = true;
    } else if (fade == WindowFade::BoardOut) {
        g_boardOpacity = 1.f;
    } else if (fade == WindowFade::ButtonIn) {
        g_btnAlpha = 0.f;
        // 窗口固定在最终位置，内容由 DComp visual 从屏幕左侧外部移入
        ShowWindow(g_hBtn, SW_SHOW);
        SetWindowPos(g_hBtn, HWND_TOPMOST, 0, g_btnBaseY, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        g_btnOffsetX = -(float)g_btnAnimW;
        g_btnNeedsPresent = true;
    } else if (fade == WindowFade::ButtonOut) {
        g_btnAlpha = 255.f;
    }
}

static void CancelBoardPointerInputForCollapse();

static void SetExpanded(bool exp)
{
    ApplyBoardProcessPriority(exp);
    if (exp == g_expanded) {
        // 同向重复触发：动画进行中直接忽略（触屏易在按下/兼容消息路径重复进入，
        // 重入会再次把 g_boardOpacity 清 0 并重启计时，造成画面透明但窗口仍可见可点）。
        if (g_windowFade != WindowFade::None) return;
        // 状态与窗口可见性异常不一致时自愈，绝不保持“不可见但拦截触摸”的状态
        if (exp) {
            FitBoardToFullScreen();
            g_boardOpacity = 1.f;
            g_boardVisible = true;
            RefreshHitTest(); // 先把空区域恢复为完整区域再 ShowWindow
            SetWindowPos(g_hBoard, HWND_TOPMOST, g_boardBaseX, g_boardBaseY, 0, 0,
                         SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
            RefreshHitTest();
            RenderFrame(true);
        } else {
            CancelBoardPointerInputForCollapse();
            g_boardVisible = false;
            g_boardOpacity = 0.f;
            RefreshHitTest(); // closedForHit -> 立即设为空窗口区域
            if (g_hBoard && IsWindowVisible(g_hBoard)) ShowWindow(g_hBoard, SW_HIDE);
        }
        return;
    }
    g_expanded = exp;
    if (exp) {
        UiCancelToolbarAnimation();
        g_scheduler.SetAnimationActive(ANIM_TOOLBAR, false);
        g_state.toolbarCollapsed = false; // 重新展开白板时还原工具栏收起态
        // 每次打开白板主窗口默认切到笔工具（全局生效：手动展开 / 检测到目标自动展开）
        SetTool(ToolType::Pen);
        FitBoardToFullScreen(); // 先对齐完整屏幕尺寸（内部触发 WM_SIZE → RefreshLayout），再算布局
        RefreshLayout();
        g_boardOpacity = 0.f;
        RefreshHitTest(); // 关键：SWP_SHOWWINDOW 和淡入提交前先恢复完整 HRGN，否则空区域会把 DComp 淡入画面也裁掉
        SetWindowPos(g_hBoard, HWND_TOPMOST, g_boardBaseX, g_boardBaseY + 40, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        SubmitTransparentFrame();
        g_boardVisible = true;
        RefreshHitTest();
        g_boardParallelIn = true;
        g_boardAnimStart = FrameClock::NowMs();
        BeginWindowFade(WindowFade::ButtonOut);
        RefreshHitTest(); // 此时 g_windowFade 已是 ButtonOut（非 BoardOut），确保裁剪区域已恢复为完整区域
        StartSplash();
    } else {
        // 收起立即终止未结束的指针会话并释放捕获，随后把主窗区域设为空区域，触摸即刻回到下层窗口
        CancelBoardPointerInputForCollapse();
        RefreshHitTest();
        StopSplash();
        BeginWindowFade(WindowFade::BoardOut);
    }
}

// 窗口淡入/滑动动画推进：300ms ease-out cubic，由 QPC 绝对时间求值
static void AdvanceWindowFade()
{
    const float duration = 300.f;
    float t = (float)(FrameClock::NowMs() - g_fadeStart) / duration;
    t = (std::min)(1.f, (std::max)(0.f, t));
    float eased = 1.f - (1.f - t) * (1.f - t) * (1.f - t);
    if (g_windowFade == WindowFade::BoardIn) {
        g_boardOpacity = eased;
        int slide = (int)std::lround(40.f * (1.f - eased));
        if (g_hBoard) SetWindowPos(g_hBoard, nullptr, g_boardBaseX, g_boardBaseY + slide, 0, 0,
                                   SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
        RenderFrame(false);
    } else if (g_windowFade == WindowFade::BoardOut) {
        g_boardOpacity = 1.f - eased;
        RenderFrame(false);
    } else if (g_windowFade == WindowFade::ButtonIn) {
        g_btnAlpha = 255.f * eased;
        g_btnOffsetX = -(float)g_btnAnimW * (1.f - eased);
        g_btnNeedsPresent = true;
    } else if (g_windowFade == WindowFade::ButtonOut) {
        g_btnAlpha = 255.f * (1.f - eased);
        g_btnOffsetX = -(float)g_btnAnimW * eased;
        g_btnNeedsPresent = true;
        // 并行推进主窗口淡入上滑
        if (g_boardParallelIn) {
            float bt = (float)(FrameClock::NowMs() - g_boardAnimStart) / duration;
            bt = (std::min)(1.f, (std::max)(0.f, bt));
            float be = 1.f - (1.f - bt) * (1.f - bt) * (1.f - bt);
            g_boardOpacity = be;
            int slide = (int)std::lround(40.f * (1.f - be));
            if (g_hBoard) SetWindowPos(g_hBoard, nullptr, g_boardBaseX, g_boardBaseY + slide, 0, 0,
                                       SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
            RenderFrame(false);
        }
    }
    if (t < 1.f) return;
    WindowFade completed = g_windowFade;
    g_windowFade = WindowFade::None;
    g_scheduler.SetAnimationActive(ANIM_FADE, false);
    if (completed == WindowFade::BoardIn) {
        g_boardOpacity = 1.f;
        if (g_hBoard) SetWindowPos(g_hBoard, nullptr, g_boardBaseX, g_boardBaseY, 0, 0,
                                   SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
        DestroyAllOverlays();
        RefreshHitTest();
        RenderFrame(true);
    } else if (completed == WindowFade::BoardOut) {
        // 先隐藏，再在不可见状态下清理交换链；保持 opacity=0，绝不能先恢复 1，
        // 否则透明帧尚未被 DWM 采用时可能短暂换回上一张后台缓冲，形成关闭闪帧
        g_boardOpacity = 0.f;
        g_boardVisible = false;
        ShowWindow(g_hBoard, SW_HIDE);
        ClearBoardFrame();
        BeginWindowFade(WindowFade::ButtonIn);
    } else if (completed == WindowFade::ButtonIn) {
        g_btnAlpha = 255.f;
        g_btnOffsetX = 0.f;
        g_btnNeedsPresent = true;
    } else if (completed == WindowFade::ButtonOut) {
        g_btnAlpha = 0.f;
        g_btnNeedsPresent = true;
        ShowWindow(g_hBtn, SW_HIDE);
        // 主窗口并行淡入已结束，复位到最终状态
        g_boardParallelIn = false;
        g_boardOpacity = 1.f;
        if (g_hBoard) SetWindowPos(g_hBoard, nullptr, g_boardBaseX, g_boardBaseY, 0, 0,
                                   SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
        DestroyAllOverlays();
        RefreshHitTest();
        RenderFrame(true);
    }
}


// ---------- 菜单 / 工具 ----------

static void CloseMenus()
{
    // 没有任何菜单/子菜单处于打开状态时直接返回：开菜单流程会先调一次 CloseMenus，
    // 若此处无条件 RefreshLayout + 全帧刷新，会在开窗前多提交一帧已关闭状态的全窗
    // 画面，工具栏/背景随之重绘一次，观感上就是菜单弹出前工具栏闪一下。
    bool anyOpen = g_state.penMenuOpen || g_state.eraserMenuOpen || g_state.moreMenuOpen ||
                   g_state.videoMenuOpen;
    if (!anyOpen) return;
    g_state.penMenuOpen = false;
    g_state.eraserMenuOpen = false;
    g_state.moreMenuOpen = false;
    g_state.videoMenuOpen = false;
    UiSetShapeSubmenu(false);
    RefreshHitTest();
    // 触发菜单关闭下滑动画：重算布局以记录关闭时刻，并保持动画期间持续提交帧
    RefreshLayout();
    RenderFrame(true);
}

// 清除当前框选状态（选区框、选中下标、拖拽锚点）；切到其他工具/翻页/清屏时调用
static void ClearSelection()
{
    g_state.selected.clear();
    g_state.selecting = false;
    g_state.selDragMode = 0;
    g_state.selStart = g_state.selCurr = g_state.selAnchor = g_state.selGrab = Pt{};
}

static void SetTool(ToolType t)
{
    CloseMenus();
    g_state.tool = t;
    g_state.shapeMode = ShapeType::None;
    // 切到其他工具后不再保留框选框（对齐参考：换工具即退出框选态）
    ClearSelection();
    RefreshHitTest();
    RenderFrame(true);
    int target = t == ToolType::Mouse ? 0 : t == ToolType::Eraser ? 2 : 1;
    BeginHighlightAnim((float)target);
}

// ---------- 普通绘图多页 ----------

static void SaveCurrentPage()
{
    if (g_state.pages.empty()) g_state.pages.push_back({});
    if (g_state.currentPage < 0 || g_state.currentPage >= (int)g_state.pages.size())
        g_state.currentPage = 0;
    g_state.pages[g_state.currentPage] = g_state.strokes;
}

static void LoadPage(int idx)
{
    if (idx < 0 || idx >= (int)g_state.pages.size()) return;
    g_state.currentPage = idx;
    g_state.strokes = g_state.pages[idx];
    g_state.undoStack.clear();
    g_state.currentStroke.reset();
    g_state.erasePath.clear();
    g_liveEraseEntries.clear();
    g_state.drawing = false;
    // 翻页重置选区与视图平移
    g_state.selected.clear();
    g_state.selecting = false;
    g_state.panning = false;
    g_state.panX = g_state.panY = 0.f;
    // 与 ClearBoardContent 相同的非清空复位：pan 归零后必须同步复位离屏图层原点，
    // 否则沿用上一页平移后的 g_layerOX/g_layerOY，新原点视口外的实时笔迹会被位图裁掉。
    g_layerOX = g_layerOY = kLayerMargin;
    g_committedViewCache.valid = false;
    g_pendingErase.clear();
    g_state.selDragMode = 0;
    RenderAll();
    ClearLiveStrokes();
    RenderFrame(true);
}

static void NextPage()
{
    CommitRemoteSessions();
    SaveCurrentPage();
    if (g_state.currentPage + 1 >= (int)g_state.pages.size())
        g_state.pages.push_back({});
    LoadPage(g_state.currentPage + 1);
}

static void PrevPage()
{
    CommitRemoteSessions();
    if (g_state.currentPage <= 0) return;
    SaveCurrentPage();
    LoadPage(g_state.currentPage - 1);
}

// ---------- PPT 外部放映批注（移植自 01app-ppt.js + FloatTimerForm.cs COM 轮询） ----------

// 逐页批注：保存当前幻灯片对应的独立笔迹
static void PptSaveCurrent()
{
    if (!g_state.pptActive) return;
    g_state.pptPages[g_state.pptCurrent] = g_state.strokes;
}

// 切换到指定幻灯片对应的批注页
static void PptLoadPage(int idx)
{
    CommitRemoteSessions();
    if (idx < 1) idx = 1;
    g_state.pptCurrent = idx;
    auto it = g_state.pptPages.find(idx);
    g_state.strokes = (it != g_state.pptPages.end()) ? it->second
                                                     : std::vector<std::shared_ptr<Stroke>>();
    g_state.undoStack.clear();
    g_state.currentStroke.reset();
    g_state.erasePath.clear();
    g_liveEraseEntries.clear();
    g_state.drawing = false;
    g_state.selected.clear();
    g_state.selecting = false;
    g_state.panning = false;
    g_state.panX = g_state.panY = 0.f;
    g_layerOX = g_layerOY = kLayerMargin;
    g_committedViewCache.valid = false;
    g_pendingErase.clear();
    RenderAll();
    ClearLiveStrokes();
    RenderFrame(true);
}

// 进入 PPT 批注模式：保存普通白板当前页（退出时原样恢复），重置逐页批注状态，
// 笔色自动切红便于在浅色幻灯片上书写（对齐 enterExtPpt）
static void EnterExtPpt(int total)
{
    if (g_state.pptActive) return;
    SaveCurrentPage();
    g_state.pptActive = true;
    g_state.pptPages.clear();
    g_state.pptCurrent = 1;
    g_state.pptTotal = total;
    g_state.strokes.clear();
    g_state.undoStack.clear();
    g_state.currentStroke.reset();
    g_state.erasePath.clear();
    g_liveEraseEntries.clear();
    g_state.drawing = false;
    g_state.selected.clear();
    g_state.selecting = false;
    g_state.panning = false;
    g_state.panX = g_state.panY = 0.f;
    g_state.currentColor = ParseHex(L"#ff1000");
    RenderAll();
    ClearLiveStrokes();
    RenderFrame(true);
    // COM 页码已就绪时直接定位到当前放映页对应的批注页
    if (g_pptSlideIndex >= 1) PptLoadPage(g_pptSlideIndex);
    // 进入 PPT 批注默认使用鼠标工具，便于直接操作下层放映；退出时仍保留用户后续选择。
    SetTool(ToolType::Mouse);
    // 进入批注模式后穿透挂起：豁免区覆盖窗需重建为整窗拦截
    RefreshHitTest();
}

// 退出 PPT 批注模式：恢复普通白板当前页笔迹；保留退出前选中的工具（对齐 exitExtPpt）
static void ExitExtPpt()
{
    if (!g_state.pptActive) return;
    PptSaveCurrent();
    g_state.pptActive = false;
    UiCancelToolbarAnimation();
    g_scheduler.SetAnimationActive(ANIM_TOOLBAR, false);
    g_state.toolbarCollapsed = false; // 退出批注模式时还原收起态，避免展开按钮残留
    g_state.pptPages.clear();
    g_state.pptCurrent = 0;
    g_state.pptTotal = 0;
    if (g_state.pages.empty()) g_state.pages.push_back({});
    if (g_state.currentPage < 0 || g_state.currentPage >= (int)g_state.pages.size())
        g_state.currentPage = 0;
    g_state.strokes = g_state.pages[g_state.currentPage];
    g_state.undoStack.clear();
    g_state.currentStroke.reset();
    g_state.erasePath.clear();
    g_liveEraseEntries.clear();
    g_state.drawing = false;
    RenderAll();
    ClearLiveStrokes();
    RenderFrame(true);
    // 退出批注模式后恢复穿透判定（鼠标工具/希沃等），重建覆盖窗
    RefreshHitTest();
}

// ---------- 希沃“仅抽学号”模式（移植自 01app-pageturn.js seewoLottery） ----------

static void SetSeewoLottery(bool enabled)
{
    if (enabled == g_state.seewoLottery) return;
    g_state.seewoLottery = enabled;
    if (enabled) {
        // 关闭可能打开的菜单/弹窗，避免残留遮挡；确保透明背景让下层希沃画面透出
        CloseMenus();
        g_state.aboutOpen = false;
        if (!g_state.transparentMode) {
            g_state.transparentMode = true;
            g_state.currentColor = ParseHex(L"#ff1000");
        }
        // 进入模式后除抽学号按钮外全部点击穿透，残留笔迹既会遮挡下层希沃画面、
        // 又无法再用橡皮擦除，因此在进入瞬间自动清空画布（笔迹/撤销栈/选区/平移/
        // 进行中笔画一并复位，与展台模式一致不记录撤销快照）。
        // 若此刻正在播放滑动清空渐隐动画，先终止并复位滑块状态，避免动画在本模式下
        // 收尾时再次执行 ClearAll/SetTool 等副作用。
        if (g_state.clearing) {
            g_scheduler.SetAnimationActive(ANIM_CLEAR, false);
            g_state.clearing = false;
            g_state.clearFade = 1.f;
            g_state.sliderDragging = false;
            g_state.sliderTriggered = false;
            g_state.sliderProgress = 0.f;
            ReleaseClearSnapshot();
        }
        ClearBoardContent();
        // 置脏广播最新快照，让已连接的网页端同步清空画布
        RemoteSyncSoon();
    }
    RefreshLayout();
    // 希沃模式豁免区只剩抽学号按钮：先彻底销毁旧覆盖窗再重建，避免复用窗口残留旧几何
    // （高度/位置沿用工具栏或翻页豁免区，导致豁免区与可见按钮错位）。
    DestroyAllOverlays();
    RefreshHitTest();
    RenderFrame(true);
}

// ---------- 进程检测（对齐 DetectPageTurnApp） ----------

struct ProcSnapshotEntry { DWORD pid = 0, ppid = 0; std::wstring name; };

// 一次性采集当前所有进程（含父进程 ID），避免循环内反复枚举（对齐 BuildChildProcessMap）
static std::vector<ProcSnapshotEntry> SnapshotProcesses()
{
    std::vector<ProcSnapshotEntry> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            ProcSnapshotEntry e{ pe.th32ProcessID, pe.th32ParentProcessID, pe.szExeFile };
            // 去掉扩展名并统一小写：ProcessName 返回的是磁盘 exe 原样大小写，直接 == 比较会漏判
            size_t dot = e.name.rfind(L'.');
            if (dot != std::wstring::npos) e.name.resize(dot);
            for (auto& ch : e.name) ch = (wchar_t)towlower(ch);
            out.push_back(std::move(e));
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}

struct WindowScanParam {
    DWORD pid = 0;
    bool anyVisible = false;   // 存在可见顶层窗口（对齐 MainWindowHandle != 0）
    bool fullscreen = false;   // 存在全屏可见窗口
    HWND foundHwnd = nullptr;  // 命中的可见/全屏窗口，供翻页按键精准定位
};

// 判断窗口是否真正“全屏”：铺满其所在屏幕，且无标题栏（排除最大化带标题栏的编辑窗口）
static bool IsWindowFullscreen(HWND h)
{
    RECT r{};
    if (!GetWindowRect(h, &r)) return false;
    HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONULL);
    if (!mon) return false;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;
    int w = r.right - r.left, hgt = r.bottom - r.top;
    const RECT& sb = mi.rcMonitor;
    if (std::abs(w - (sb.right - sb.left)) > 2 || std::abs(hgt - (sb.bottom - sb.top)) > 2)
        return false;
    if (r.left > sb.left || r.top > sb.top) return false;
    LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
    return (style & WS_CAPTION) == 0;
}

static BOOL CALLBACK ScanWindowsProc(HWND hWnd, LPARAM lParam)
{
    auto* p = reinterpret_cast<WindowScanParam*>(lParam);
    DWORD wndPid = 0;
    GetWindowThreadProcessId(hWnd, &wndPid);
    if (wndPid != p->pid) return TRUE;
    if (!IsWindowVisible(hWnd)) return TRUE;
    p->anyVisible = true;
    if (!p->foundHwnd) p->foundHwnd = hWnd;
    if (IsWindowFullscreen(hWnd)) {
        p->fullscreen = true;
        p->foundHwnd = hWnd;
        return FALSE; // 找到全屏窗口即停止枚举
    }
    return TRUE;
}

static bool PidHasVisibleWindow(DWORD pid)
{
    WindowScanParam p{};
    p.pid = pid;
    EnumWindows(ScanWindowsProc, reinterpret_cast<LPARAM>(&p));
    return p.anyVisible;
}

static bool PidHasFullscreenWindow(DWORD pid)
{
    WindowScanParam p{};
    p.pid = pid;
    EnumWindows(ScanWindowsProc, reinterpret_cast<LPARAM>(&p));
    return p.fullscreen;
}

// 按 PID 取一个可见顶层窗口（优先全屏），供翻页按键兜底定位
static HWND PidFindWindow(DWORD pid)
{
    if (!pid) return nullptr;
    WindowScanParam p{};
    p.pid = pid;
    EnumWindows(ScanWindowsProc, reinterpret_cast<LPARAM>(&p));
    return p.foundHwnd;
}

// 检测 powerpnt.exe / easinote.exe 是否在运行（翻页模式）。
// 1) 进程名忽略大小写比较（POWERPNT / EasiNote 等原样大小写会漏判）。
// 2) 希沃白板（easinote）要求存在实际窗口才视为正在使用，避免仅后台进程误触发。
// 3) 希沃窗口打开时优先返回 EasiNote（即使 PPT 同时运行），供宿主进入“仅抽学号”模式。
// 4) PowerPoint / WPS 演示：仅当自身或其直接子进程存在全屏窗口才视为放映中。
static PageTurnApp DetectPageTurnApp()
{
    auto procs = SnapshotProcesses();
    g_detectedTargetHwnd = nullptr;
    g_detectedTargetPid = 0;
    for (const auto& p : procs) {
        if (p.name == L"easinote") {
            if (PidHasVisibleWindow(p.pid)) {
                g_detectedTargetPid = p.pid;
                g_detectedTargetHwnd = PidFindWindow(p.pid);
                return PageTurnApp::EasiNote;
            }
        }
    }
    for (const auto& p : procs) {
        if (p.name != L"powerpnt" && p.name != L"wpp") continue;
        DWORD hitPid = 0;
        HWND hitHwnd = nullptr;
        WindowScanParam sp{}; sp.pid = p.pid;
        EnumWindows(ScanWindowsProc, reinterpret_cast<LPARAM>(&sp));
        if (sp.fullscreen) { hitPid = p.pid; hitHwnd = sp.foundHwnd; }
        if (!hitPid) {
            // 子进程全屏窗口：放映窗口可能挂在子进程上（对齐 ProcessOrChildrenHasFullscreenWindow）
            for (const auto& c : procs) {
                if (c.ppid != p.pid) continue;
                WindowScanParam sc{}; sc.pid = c.pid;
                EnumWindows(ScanWindowsProc, reinterpret_cast<LPARAM>(&sc));
                if (sc.fullscreen) { hitPid = c.pid; hitHwnd = sc.foundHwnd; break; }
            }
        }
        if (hitPid) {
            g_detectedTargetPid = hitPid;
            g_detectedTargetHwnd = hitHwnd;
            return PageTurnApp::PowerPoint;
        }
    }
    return PageTurnApp::None;
}

// ---------- PowerPoint COM 自动化（晚期绑定，不引用 PIA；仅接入已运行实例，不主动新建窗口） ----------

static bool ComGet(IDispatch* d, const wchar_t* name, VARIANT& out)
{
    if (!d) return false;
    OLECHAR* n = const_cast<OLECHAR*>(name);
    DISPID dispid = 0;
    if (FAILED(d->GetIDsOfNames(IID{}, &n, 1, LOCALE_USER_DEFAULT, &dispid))) return false;
    DISPPARAMS dp{};
    VariantInit(&out);
    return SUCCEEDED(d->Invoke(dispid, IID{}, LOCALE_USER_DEFAULT,
                               DISPATCH_PROPERTYGET, &dp, &out, nullptr, nullptr));
}

// 带一个参数的属性调用（Item(1)）
static bool ComGet1(IDispatch* d, const wchar_t* name, VARIANT arg, VARIANT& out)
{
    if (!d) return false;
    OLECHAR* n = const_cast<OLECHAR*>(name);
    DISPID dispid = 0;
    if (FAILED(d->GetIDsOfNames(IID{}, &n, 1, LOCALE_USER_DEFAULT, &dispid))) return false;
    DISPPARAMS dp{};
    dp.rgvarg = &arg;
    dp.cArgs = 1;
    VariantInit(&out);
    return SUCCEEDED(d->Invoke(dispid, IID{}, LOCALE_USER_DEFAULT,
                               DISPATCH_PROPERTYGET | DISPATCH_METHOD, &dp, &out, nullptr, nullptr));
}

// 默认成员索引取值（[1]，兼容部分 Office 版本只暴露默认集合索引器的情况）
static bool ComGetDefault1(IDispatch* d, VARIANT arg, VARIANT& out)
{
    if (!d) return false;
    DISPPARAMS dp{};
    dp.rgvarg = &arg;
    dp.cArgs = 1;
    VariantInit(&out);
    return SUCCEEDED(d->Invoke(DISPID_VALUE, IID{}, LOCALE_USER_DEFAULT,
                               DISPATCH_PROPERTYGET, &dp, &out, nullptr, nullptr));
}

static bool ComCall(IDispatch* d, const wchar_t* name)
{
    if (!d) return false;
    OLECHAR* n = const_cast<OLECHAR*>(name);
    DISPID dispid = 0;
    if (FAILED(d->GetIDsOfNames(IID{}, &n, 1, LOCALE_USER_DEFAULT, &dispid))) return false;
    DISPPARAMS dp{};
    return SUCCEEDED(d->Invoke(dispid, IID{}, LOCALE_USER_DEFAULT,
                               DISPATCH_METHOD, &dp, nullptr, nullptr, nullptr));
}

static ComPtr<IDispatch> VariantToDisp(const VARIANT& v)
{
    ComPtr<IDispatch> d;
    if (v.vt == VT_DISPATCH && v.pdispVal) {
        d.Attach(v.pdispVal);
        const_cast<VARIANT&>(v).pdispVal = nullptr;
    } else if (v.vt == VT_UNKNOWN && v.punkVal) {
        IDispatch* raw = nullptr;
        if (SUCCEEDED(v.punkVal->QueryInterface(IID_IDispatch, reinterpret_cast<void**>(&raw))) && raw)
            d.Attach(raw);
    }
    return d;
}

static ComPtr<IDispatch> ComGetDisp(IDispatch* d, const wchar_t* name)
{
    VARIANT v;
    if (!ComGet(d, name, v)) return nullptr;
    ComPtr<IDispatch> r = VariantToDisp(v);
    VariantClear(&v);
    return r;
}

static ComPtr<IDispatch> ComGetItem(IDispatch* coll, int index)
{
    VARIANT arg{};
    arg.vt = VT_I4;
    arg.lVal = index;
    VARIANT v;
    // 显式调用 Item(1) 优先，避免晚期绑定把集合索引器 [1] 误解析为不存在的默认属性
    if (ComGet1(coll, L"Item", arg, v) || ComGetDefault1(coll, arg, v)) {
        ComPtr<IDispatch> r = VariantToDisp(v);
        VariantClear(&v);
        return r;
    }
    VariantClear(&v);
    return nullptr;
}

static long ComGetLong(IDispatch* d, const wchar_t* name, long def = 0)
{
    VARIANT v;
    if (!ComGet(d, name, v)) return def;
    VARIANT c{};
    long r = def;
    if (SUCCEEDED(VariantChangeType(&c, &v, 0, VT_I8))) r = (long)c.llVal;
    VariantClear(&v);
    return r;
}

static HWND PptAppMainHwnd(IDispatch* app)
{
    long long h = 0;
    {
        VARIANT v;
        if (ComGet(app, L"MainWindowHandle", v)) {
            VARIANT c{};
            if (SUCCEEDED(VariantChangeType(&c, &v, 0, VT_I8))) h = c.llVal;
            VariantClear(&v);
        }
    }
    if (!h) {
        ComPtr<IDispatch> wins = ComGetDisp(app, L"SlideShowWindows");
        if (wins && ComGetLong(wins.Get(), L"Count") >= 1) {
            ComPtr<IDispatch> win = ComGetItem(wins.Get(), 1);
            if (win) {
                VARIANT v;
                if (ComGet(win.Get(), L"Hwnd", v)) {
                    VARIANT c{};
                    if (SUCCEEDED(VariantChangeType(&c, &v, 0, VT_I8))) h = c.llVal;
                    VariantClear(&v);
                }
            }
        }
    }
    return (HWND)(LONG_PTR)h;
}

// 判断给定 COM 应用对象是否属于真正的 PowerPoint 进程（powerpnt.exe）。
// WPS 与 PowerPoint 共存时，WPS 可能在 ROT 注册兼容外壳，也暴露 SlideShowWindows 集合，
// 若不加校验会被错配到 WPS，导致 View.Next/Previous 等调用失效。
static bool IsRealPowerPointApp(IDispatch* app)
{
    if (!app) return false;
    HWND h = PptAppMainHwnd(app);
    if (h) {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid) {
            HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (hp) {
                wchar_t path[MAX_PATH] = {};
                DWORD sz = MAX_PATH;
                bool ok = QueryFullProcessImageNameW(hp, 0, path, &sz) != 0;
                CloseHandle(hp);
                if (ok) {
                    std::wstring low(path);
                    for (auto& ch : low) ch = (wchar_t)towlower(ch);
                    return low.find(L"powerpnt.exe") != std::wstring::npos;
                }
            }
        }
    }
    // 句柄不可用时：读取应用名兜底（PowerPoint 通常返回 "Microsoft PowerPoint" / "PowerPoint"）
    VARIANT v;
    if (ComGet(app, L"Name", v)) {
        bool found = false;
        if (v.vt == VT_BSTR && v.bstrVal) {
            std::wstring low(v.bstrVal);
            for (auto& ch : low) ch = (wchar_t)towlower(ch);
            found = low.find(L"powerpoint") != std::wstring::npos;
        }
        VariantClear(&v);
        if (found) return true;
    }
    return false;
}

// 记录放映窗口句柄与进程 PID，供模拟按键兜底精准定位（WPS/PowerPoint 共存时避免发错实例）
static void RecordPptShowWindow(IDispatch* app)
{
    HWND h = PptAppMainHwnd(app);
    if (h) {
        g_pptShowHwnd = h;
        GetWindowThreadProcessId(h, &g_pptShowPid);
    }
}

// 兜底：枚举 ROT 全部运行对象，筛选出属于 powerpnt 进程且带放映窗口的实例
static ComPtr<IDispatch> FindPptAppFromRot()
{
    ComPtr<IRunningObjectTable> rot;
    if (FAILED(GetRunningObjectTable(0, &rot)) || !rot) return nullptr;
    ComPtr<IEnumMoniker> en;
    if (FAILED(rot->EnumRunning(&en)) || !en) return nullptr;
    ComPtr<IDispatch> result;
    IMoniker* pmk = nullptr;
    ULONG fetched = 0;
    while (!result && en->Next(1, &pmk, &fetched) == S_OK && fetched >= 1 && pmk) {
        ComPtr<IUnknown> unk;
        if (SUCCEEDED(rot->GetObject(pmk, &unk)) && unk) {
            ComPtr<IDispatch> d;
            unk.As(&d);
            if (d) {
                ComPtr<IDispatch> wins = ComGetDisp(d.Get(), L"SlideShowWindows");
                long c = wins ? ComGetLong(wins.Get(), L"Count") : 0;
                // 必须同时具备 SlideShowWindows 集合且当前存在放映窗口；
                // 仅集合存在但 count=0 说明是编辑态（或被 WPS 等兼容外壳占用），不能作为放映实例
                if (c >= 1 && IsRealPowerPointApp(d.Get())) {
                    RecordPptShowWindow(d.Get());
                    result = d;
                }
            }
        }
        pmk->Release();
        pmk = nullptr;
        fetched = 0;
    }
    return result;
}

static ComPtr<IDispatch> TryGetPptComApp()
{
    if (g_pptComApp) {
        ComPtr<IDispatch> wins = ComGetDisp(g_pptComApp.Get(), L"SlideShowWindows");
        if (wins && IsRealPowerPointApp(g_pptComApp.Get())) return g_pptComApp;
        // 缓存到的是 WPS 兼容外壳（或已失效）：释放后重新从 ROT 连接真正的 PowerPoint
        g_pptComApp.Reset();
    }
    // 快速路径：按 ProgID 从 ROT 取运行实例；共存时该实例可能是 WPS 外壳，必须再做进程校验
    CLSID clsid{};
    if (SUCCEEDED(CLSIDFromProgID(L"PowerPoint.Application", &clsid))) {
        ComPtr<IUnknown> unk;
        if (SUCCEEDED(GetActiveObject(clsid, nullptr, &unk)) && unk) {
            ComPtr<IDispatch> d;
            unk.As(&d);
            if (d && IsRealPowerPointApp(d.Get())) {
                g_pptComApp = d;
                return g_pptComApp;
            }
        }
    }
    g_pptComApp = FindPptAppFromRot();
    return g_pptComApp;
}

// 取当前放映窗口的 View；无放映窗口时返回空
static ComPtr<IDispatch> GetShowView()
{
    ComPtr<IDispatch> app = TryGetPptComApp();
    if (!app) return nullptr;
    ComPtr<IDispatch> wins = ComGetDisp(app.Get(), L"SlideShowWindows");
    if (!wins || ComGetLong(wins.Get(), L"Count") < 1) return nullptr;
    ComPtr<IDispatch> win = ComGetItem(wins.Get(), 1);
    if (!win) return nullptr;
    return ComGetDisp(win.Get(), L"View");
}

// 通过 COM 执行放映动作；COM 不可用或调用失败时返回 false，由调用方回退按键模拟
static bool TryPptComAction(const wchar_t* method)
{
    ComPtr<IDispatch> view = GetShowView();
    if (!view) return false;
    return ComCall(view.Get(), method);
}

// ---------- 翻页后页码确认复探（对齐 RequestPptSlideRefresh / RetryPptPageConfirmation） ----------

static void PollPowerPointShow();

static void ReleasePptPageLock()
{
    g_pptPagePending = false;
    g_pptPendingRemain = 0;
    if (g_hBoard) KillTimer(g_hBoard, IDT_PPT_SLIDE_RETRY);
}

// 只标记“待确认页码”用于多轮复探，不作为翻页串行节流锁：
// 动画分步播放时同一张幻灯片页码不变，持锁会把后续翻页点击吞掉导致要点很多下才翻页。
static void RequestPptSlideRefresh(int dir)
{
    g_pptPagePending = true;
    g_pptPendingDir = dir;
    g_pptPendingRemain = kPptPageMaxRetries;
    PollPowerPointShow();
    if (g_hBoard) {
        KillTimer(g_hBoard, IDT_PPT_SLIDE_RETRY);
        SetTimer(g_hBoard, IDT_PPT_SLIDE_RETRY, 150, nullptr);
    }
}

// 定时器复探：页码已变化则由 PollPowerPointShow 释放锁；否则继续复探到上限后兜底释放
static void RetryPptPageConfirmation()
{
    PollPowerPointShow();
    if (!g_pptPagePending) {
        if (g_hBoard) KillTimer(g_hBoard, IDT_PPT_SLIDE_RETRY);
        return;
    }
    if (--g_pptPendingRemain <= 0) ReleasePptPageLock();
}

// ---------- 放映页码轮询（对齐 PollPowerPointShow） ----------

static void SchedulePptExitCollapse();
static void CancelPptExitCollapse();
static void CollapseAfterPptExit();

static void PollPowerPointShow()
{
    ComPtr<IDispatch> view = GetShowView();
    if (!view) {
        if (g_pptShowActive) {
            g_pptShowActive = false;
            g_pptSlideIndex = 0;
            g_pptSlideTotal = 0;
            g_pptShowHwnd = nullptr;
            g_pptShowPid = 0;
            ReleasePptPageLock();
            // 退出放映后立即退出透明并收起白板（不再延时 1s）
            CollapseAfterPptExit();
        }
        return;
    }

    int index = 0, total = 0;
    // 记录放映窗口句柄：SlideShowView.Parent 即所属 SlideShowWindow，取其 Hwnd
    {
        ComPtr<IDispatch> parent = ComGetDisp(view.Get(), L"Parent");
        HWND h = nullptr;
        if (parent) {
            VARIANT v;
            if (ComGet(parent.Get(), L"Hwnd", v)) {
                VARIANT c{};
                if (SUCCEEDED(VariantChangeType(&c, &v, 0, VT_I8))) h = (HWND)(LONG_PTR)c.llVal;
                VariantClear(&v);
            }
        }
        if (h) {
            g_pptShowHwnd = h;
            GetWindowThreadProcessId(h, &g_pptShowPid);
        }
    }
    // 优先用放映位置 CurrentShowPosition（直接反映当前放映到第几张）；
    // 不可用时回退到 view.Slide.SlideIndex
    {
        VARIANT v;
        if (ComGet(view.Get(), L"CurrentShowPosition", v)) {
            VARIANT c{};
            if (SUCCEEDED(VariantChangeType(&c, &v, 0, VT_I4))) index = c.lVal;
            VariantClear(&v);
        } else {
            ComPtr<IDispatch> slide = ComGetDisp(view.Get(), L"Slide");
            if (slide) {
                VARIANT sv;
                if (ComGet(slide.Get(), L"SlideIndex", sv)) {
                    VARIANT c{};
                    if (SUCCEEDED(VariantChangeType(&c, &sv, 0, VT_I4))) index = c.lVal;
                    VariantClear(&sv);
                }
            }
        }
    }
    {
        ComPtr<IDispatch> pres = ComGetDisp(view.Get(), L"Presentation");
        if (pres) {
            ComPtr<IDispatch> slides = ComGetDisp(pres.Get(), L"Slides");
            if (slides) total = (int)ComGetLong(slides.Get(), L"Count");
        }
    }

    CancelPptExitCollapse();

    if (!g_pptShowActive) {
        g_pptShowActive = true;
        g_pptSlideIndex = index;
        g_pptSlideTotal = total;
        ReleasePptPageLock();
        // 批注页定位到当前放映页
        if (g_state.pptActive && index >= 1 && index != g_state.pptCurrent) {
            PptSaveCurrent();
            PptLoadPage(index);
        }
        return;
    }

    if (index != g_pptSlideIndex || total != g_pptSlideTotal) {
        g_pptSlideIndex = index;
        g_pptSlideTotal = total;
        if (g_state.pptActive && index >= 1 && index != g_state.pptCurrent) {
            // 页码变化：保存当前页笔迹并载入对应页（对齐 pptSlide 消息处理）
            PptSaveCurrent();
            PptLoadPage(index);
            // 收起工具栏状态下翻到新一页：自动展开工具栏，便于直接在新页上批注
            if (g_state.toolbarCollapsed) {
                UiStartToolbarAnimation(false);
                g_scheduler.SetAnimationActive(ANIM_TOOLBAR, true);
                g_state.toolbarCollapsed = false;
                RefreshLayout();
                RefreshHitTest();
            }
            RenderFrame(true);
        }
        ReleasePptPageLock();
    }
}

// ---------- 翻页目标窗口定位与按键模拟（对齐 ResolvePptTargetWindow / SimulateKey） ----------

static HWND FindPageTurnTargetWindow();

// 按 PID 枚举窗口：优先全屏放映窗口，记录首个可见窗口兜底
struct ResolvePidWindowsParam { DWORD pid; HWND found; };
static BOOL CALLBACK ResolvePidWindowEnumProc(HWND hWnd, LPARAM lParam)
{
    auto* pp = reinterpret_cast<ResolvePidWindowsParam*>(lParam);
    DWORD wndPid = 0;
    GetWindowThreadProcessId(hWnd, &wndPid);
    if (wndPid != pp->pid || !IsWindowVisible(hWnd) || IsOwnWindow(hWnd)) return TRUE;
    if (!pp->found) pp->found = hWnd;
    if (IsWindowFullscreen(hWnd)) { pp->found = hWnd; return FALSE; }
    return TRUE;
}

static HWND ResolvePptTargetWindow()
{
    if (g_pptShowHwnd && IsWindow(g_pptShowHwnd) && IsWindowVisible(g_pptShowHwnd) &&
        !IsOwnWindow(g_pptShowHwnd))
        return g_pptShowHwnd;

    // 进程检测直接命中的放映/希沃窗口（COM 不可用的 WPS 等场景兜底）
    if (g_detectedTargetHwnd && IsWindow(g_detectedTargetHwnd) &&
        IsWindowVisible(g_detectedTargetHwnd) && !IsOwnWindow(g_detectedTargetHwnd))
        return g_detectedTargetHwnd;

    if (g_pptShowPid) {
        ResolvePidWindowsParam p{ g_pptShowPid, nullptr };
        EnumWindows(ResolvePidWindowEnumProc, reinterpret_cast<LPARAM>(&p));
        if (p.found) return p.found;
    }
    if (g_detectedTargetPid) {
        ResolvePidWindowsParam p{ g_detectedTargetPid, nullptr };
        EnumWindows(ResolvePidWindowEnumProc, reinterpret_cast<LPARAM>(&p));
        if (p.found) return p.found;
    }

    return FindPageTurnTargetWindow();
}

// 确定翻页按键应发送的目标窗口：优先当前前台的外部窗口；
// 若前台是本程序自身窗口，则退回最近记录的下层窗口或白板正下方窗口。
static HWND FindPageTurnTargetWindow()
{
    HWND fg = GetForegroundWindow();
    if (fg && !IsOwnWindow(fg)) return fg;
    // 不再回退到 g_prevExternalFg：自动展开白板时它记录的是放映前打开的旧窗口，
    // 会导致翻页按键被送到与 PPT 无关的下层窗口。Z 序正下方第一个可见外部窗口兜底。
    return FindWindowBelowBoard();
}

// 模拟一次按键（可按需携带 Alt 修饰键），发送到当前前台窗口（对齐 SimulateKey）
static void SimulateVk(BYTE modifier, BYTE vk)
{
    if (modifier) keybd_event(modifier, 0, 0, 0);
    keybd_event(vk, 0, 0, 0);
    keybd_event(vk, 0, KEYEVENTF_KEYUP, 0);
    if (modifier) keybd_event(modifier, 0, KEYEVENTF_KEYUP, 0);
}

// 把翻页方向键精准送到已记录的放映窗口：先交还焦点到目标窗口，再用键盘事件发送。
// 目标句柄不可用时返回 false，由调用方回退 COM。与物理翻页笔行为一致：
// 方向键在 PowerPoint 放映中先推进下一个动画步骤，再切下一张幻灯片。
static bool SendPagingKeyToTarget(BYTE vk)
{
    HWND target = ResolvePptTargetWindow();
    if (!target) return false;
    GiveFocusToWindow(target);
    SimulateVk(0, vk);
    return true;
}

// 处理翻页按钮/键盘动作：真正的微软 PowerPoint 放映把方向键精准送到放映窗口
// （先推进下一个动画步骤、再切下一张；COM View.Next 直接跳页会跳过未播动画）；
// 退出走 COM View.Exit()。WPS 演示 / 希沃白板等其余目标保留按键模拟到下层窗口。
static void HandlePageTurnAction(const char* action)
{
    if (g_pptShowActive) {
        const wchar_t* comAction = nullptr;
        BYTE key = 0;
        int dir = 0;
        if (!strcmp(action, "right") || !strcmp(action, "down") || !strcmp(action, "pagedown")) {
            comAction = L"Next"; key = VK_RIGHT; dir = 1;
        } else if (!strcmp(action, "left") || !strcmp(action, "up") || !strcmp(action, "pageup")) {
            comAction = L"Previous"; key = VK_LEFT; dir = -1;
        } else if (!strcmp(action, "exit")) {
            // 退出优先 COM View.Exit()（仅结束放映，不关闭 PowerPoint 窗口）
            TryPptComAction(L"Exit");
            ReleasePptPageLock();
            // 退出后立即检测一次放映是否已结束（不等 1s 轮询定时器）；
            // COM Exit 可能异步完成，200ms 后再复探一次确认。
            PollPowerPointShow();
            if (g_pptShowActive && g_hBoard) {
                KillTimer(g_hBoard, IDT_PPT_EXIT_CHECK);
                SetTimer(g_hBoard, IDT_PPT_EXIT_CHECK, 300, nullptr);
            }
            return;
        }
        if (comAction) {
            bool sent = SendPagingKeyToTarget(key);
            if (!sent) TryPptComAction(comAction);
            ReleasePptPageLock();
            RequestPptSlideRefresh(dir);
            return;
        }
    }

    // 非真正 PowerPoint（WPS 演示 / 希沃白板等）：按键模拟到下层窗口
    HWND target = ResolvePptTargetWindow();
    if (!target) return;
    GiveFocusToWindow(target);
    if (!strcmp(action, "exit")) SimulateVk(VK_LMENU, VK_F4);
    else if (!strcmp(action, "left")) SimulateVk(0, VK_LEFT);
    else if (!strcmp(action, "right")) SimulateVk(0, VK_RIGHT);
    else if (!strcmp(action, "up")) SimulateVk(0, VK_UP);
    else if (!strcmp(action, "down")) SimulateVk(0, VK_DOWN);
    else if (!strcmp(action, "pageup")) SimulateVk(0, VK_PRIOR);
    else if (!strcmp(action, "pagedown")) SimulateVk(0, VK_NEXT);
    // 按键翻页后同样触发一次页码检测（进程/COM 状态可能在延迟后才识别为真正 PPT）
    PollPowerPointShow();
}

// 按钮动作入口：合并 touchstart 与随后合成 click 造成的同方向重复触发；退出不节流（对齐 pageTurnAction）
static void PageTurnAction(const char* action)
{
    if (strcmp(action, "exit") != 0) {
        double now = FrameClock::NowMs();
        if (!strcmp(action, g_lastPtAction) && now - g_lastPtActionMs < kPtActionDebounceMs)
            return;
        strcpy_s(g_lastPtAction, action);
        g_lastPtActionMs = now;
    }
    HandlePageTurnAction(action);
    // 记录焦点保留宽限起点：1s 内焦点留给 PPT，白板不抢前台
    g_ptFocusGraceUntil = FrameClock::NowMs() + kPtFocusGraceMs;
}

// 键盘转发：真正的 PowerPoint 放映把方向键精准送到放映窗口（分步推进动画）；
// 其余目标（WPS 演示 / 希沃白板等）模拟按键到下层窗口（对齐 ForwardKeyToLowerWindow）
static void ForwardKeyToLowerWindow(UINT vk)
{
    if (g_pptShowActive) {
        BYTE key = 0;
        const wchar_t* comAction = nullptr;
        int dir = 0;
        switch (vk) {
        case VK_RIGHT: case VK_DOWN: case VK_NEXT: case VK_SPACE: case VK_RETURN:
            comAction = L"Next"; key = VK_RIGHT; dir = 1; break;
        case VK_LEFT: case VK_UP: case VK_PRIOR:
            comAction = L"Previous"; key = VK_LEFT; dir = -1; break;
        }
        if (comAction) {
            bool sent = SendPagingKeyToTarget(key);
            if (!sent) TryPptComAction(comAction);
            ReleasePptPageLock();
            RequestPptSlideRefresh(dir);
            return;
        }
    }
    HWND target = ResolvePptTargetWindow();
    if (target) {
        GiveFocusToWindow(target);
        SimulateVk(0, (BYTE)vk);
    }
    // 键盘翻页后同样触发一次页码检测（与按钮路径一致）
    PollPowerPointShow();
}

// 键盘钩子：放映期间物理键盘翻页（焦点在 PPT 窗口、白板收不到 WM_KEYDOWN）也能即时触发页码检测。
// 钩子内只做判断并回投消息，不直接轮询（LL 钩子要求快速返回，避免被系统判超时摘掉）。
static bool IsPagingVk(UINT vk)
{
    switch (vk) {
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
    case VK_PRIOR: case VK_NEXT: case VK_HOME: case VK_END:
    case VK_SPACE: case VK_RETURN:
        return true;
    }
    return false;
}

static LRESULT CALLBACK KbLLProc(int code, WPARAM wParam, LPARAM lParam)
{
    if (code == HC_ACTION && wParam == WM_KEYDOWN && g_pageTurnActive) {
        auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);
        if (k && IsPagingVk(k->vkCode) && g_hBoard)
            PostMessageW(g_hBoard, WM_PPT_KEY_POLL, k->vkCode, 0);
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

// ---------- “退出放映后延时收起”定时器（对齐 SchedulePptExitCollapse / CollapseAfterPptExit） ----------

static void SchedulePptExitCollapse()
{
    if (!g_hBoard) return;
    KillTimer(g_hBoard, IDT_PPT_EXIT_COLLAPSE);
    SetTimer(g_hBoard, IDT_PPT_EXIT_COLLAPSE, 1000, nullptr);
}

static void CancelPptExitCollapse()
{
    if (!g_hBoard) return;
    KillTimer(g_hBoard, IDT_PPT_EXIT_COLLAPSE);
}

// PPT 退出放映延时 1s 后执行：退出透明模式并收起白板（无过渡动画需求，复用显隐流程）
static void CollapseAfterPptExit();

// ---------- 检测主循环（对齐 UpdatePageTurnMode，每 1s 定时器触发） ----------

static void EnsureTransparentForTarget()
{
    // 已展开且处于目标：自动开启透明叠加批注（对齐 EnsureTransparentForPpt）
    if (!g_expanded || g_state.transparentMode) return;
    g_state.transparentMode = true;
    g_state.currentColor = ParseHex(L"#ff1000");
    RefreshLayout();
    RenderFrame(true);
}

// 复位翻页/PPT 批注全部状态；用于非透明模式（不再检测）或目标消失（对齐 ResetPageTurnAndPptState）
static void ResetPageTurnAndPptState()
{
    CancelPptExitCollapse();
    UiCancelToolbarAnimation();
    g_scheduler.SetAnimationActive(ANIM_TOOLBAR, false);
    g_state.toolbarCollapsed = false;
    g_lastDetectedApp = PageTurnApp::None;
    if (g_pptShowActive) {
        g_pptShowActive = false;
        g_pptSlideIndex = 0;
        g_pptSlideTotal = 0;
        g_pptShowHwnd = nullptr;
        g_pptShowPid = 0;
        ReleasePptPageLock();
    }
    if (g_state.pptActive) ExitExtPpt();
    if (g_state.seewoLottery) SetSeewoLottery(false);
    if (g_pageTurnActive) {
        g_pageTurnActive = false;
        g_state.pageTurnVisible = false;
        RefreshLayout();
        RenderFrame(true);
    }
    g_autoOpenedForPpt = false;
}

static void UpdatePageTurnMode()
{
    // 白板已展开但处于非透明普通白板时，不检测 PowerPoint/希沃：进程扫描与 COM 轮询
    // 全部跳过，并复位可能残留的翻页/批注状态（对齐参考：收起态保留检测以便自动展开）
    if (g_expanded && !g_state.transparentMode) {
        ResetPageTurnAndPptState();
        return;
    }

    bool wasPptTarget = g_lastDetectedApp == PageTurnApp::PowerPoint || g_pptShowActive;

    PageTurnApp app = DetectPageTurnApp();
    g_lastDetectedApp = app;

    // COM 轮询 PowerPoint 放映状态与页码
    PollPowerPointShow();

    // PPT 批注目标：进程检测到 PowerPoint/WPS 放映，或 COM 确认放映窗口存在
    bool pptTarget = app == PageTurnApp::PowerPoint || g_pptShowActive;
    bool seewo = app == PageTurnApp::EasiNote;

    if (pptTarget || seewo) {
        // 放映 / 希沃白板仍在使用：取消尚未执行的“退出后自动收起”定时器
        CancelPptExitCollapse();
    } else if (g_expanded && (wasPptTarget || g_autoOpenedForPpt || g_state.seewoLottery)) {
        // 目标消失：立即收起白板（不再延时）
        CollapseAfterPptExit();
    }

    // 白板收起（隐藏）状态下检测到放映或希沃窗口：自动展开白板（直接显示，不经动画层）
    if ((pptTarget || seewo) && !g_expanded && !g_autoOpenedForPpt) {
        g_autoOpenedForPpt = true;
        SetExpanded(true);
    }
    if (!pptTarget && !seewo) g_autoOpenedForPpt = false;

    // 已展开且处于目标：自动开启透明叠加批注
    if ((pptTarget || seewo) && g_expanded) EnsureTransparentForTarget();

    // PPT 批注模式（启用且非希沃）：进入/退出逐页批注态
    bool pptAnnotate = pptTarget && !seewo;
    if (pptAnnotate && !g_state.pptActive) EnterExtPpt(g_pptSlideTotal);
    else if (!pptAnnotate && g_state.pptActive) ExitExtPpt();

    // 独立下发希沃“仅抽学号”模式：隐藏其余全部元素，只保留抽学号按钮并按区穿透
    SetSeewoLottery(seewo);

    // 翻页工具栏：透明模式且有目标程序，或 COM 已确认放映窗口时显示；希沃态不显示
    bool desired = ((app != PageTurnApp::None) || g_pptShowActive) && !seewo;
    if (desired != g_pageTurnActive) {
        g_pageTurnActive = desired;
        g_state.pageTurnVisible = desired;
        RefreshLayout();
        RenderFrame(true);
    }
}

static void CollapseAfterPptExit()
{
    if (!g_hBoard) return;
    KillTimer(g_hBoard, IDT_PPT_EXIT_COLLAPSE);
    // 延时期间放映重新开始（定时器已被取消）；这里再兜底确认放映确实已结束
    if (g_pptShowActive) return;
    // 兜底：希沃白板仍在使用时不收起窗口（避免检测抖动导致刚开窗又被关掉）
    if (g_lastDetectedApp == PageTurnApp::EasiNote) return;

    // 先复位翻页/批注/希沃状态并退出透明模式（笔色复位白）
    if (g_state.transparentMode) {
        g_state.transparentMode = false;
        g_state.currentColor = ParseHex(L"#ffffff");
    }
    ResetPageTurnAndPptState();
    // 收起白板；保持 _autoOpenedForPpt=true 语义由 UpdatePageTurnMode 确认目标消失后复位
    if (g_expanded) SetExpanded(false);
}

static void InsertCoordSystem(HWND hWnd)
{
    RECT rc; GetClientRect(hWnd, &rc);
    float W = (float)(rc.right - rc.left), H = (float)(rc.bottom - rc.top);
    auto s = std::make_shared<Stroke>();
    s->kind = StrokeKind::CoordSys;
    s->color = g_state.currentColor;
    s->width = g_state.currentSize;
    s->ssize = H * 0.5f;
    s->sx = (W - s->ssize) / 2;
    s->sy = (H - s->ssize) / 2;
    g_state.strokes.push_back(s);
    UndoEntry op; op.type = UndoEntry::Add; op.stroke = s;
    PushUndo(g_state, op);
    RenderAll();
}

static void InsertQuadrant(HWND hWnd)
{
    RECT rc; GetClientRect(hWnd, &rc);
    float W = (float)(rc.right - rc.left), H = (float)(rc.bottom - rc.top);
    auto s = std::make_shared<Stroke>();
    s->kind = StrokeKind::Quadrant;
    s->color = g_state.currentColor;
    s->width = g_state.currentSize;
    s->sx = W / 2 - 300;
    s->sy = H / 2 + 200;
    s->qw = 600;
    s->qh = 400;
    g_state.strokes.push_back(s);
    UndoEntry op; op.type = UndoEntry::Add; op.stroke = s;
    PushUndo(g_state, op);
    RenderAll();
}

// 重置黑板：清空所有页，页总数回到 1；笔迹、撤销栈、选区/平移/进行中笔画一并复位
// 展台模式进入/旋转时清空当前批注（对齐参考 clearCanvasImmediate），不记录撤销快照
static void ClearBoardContent(bool recordUndo)
{
    CommitRemoteSessions();
    if (recordUndo) {
        // 用户主动滑动清空：保留清空前快照，拖动画布后的直接清空路径同样可撤销。
        ClearAll(g_state);
    } else {
        // 模式切换、重置等内部清空沿用原语义，不污染撤销栈。
        g_state.strokes.clear();
        g_state.undoStack.clear();
    }
    g_state.currentStroke.reset();
    g_state.erasePath.clear();
    g_pendingErase.clear();
    g_liveEraseEntries.clear();
    g_state.selected.clear();
    g_state.selecting = false;
    g_state.selDragMode = 0;
    g_state.panning = false;
    g_state.panX = g_state.panY = 0.f;
    g_layerOX = g_layerOY = kLayerMargin;
    g_pointerSessions.clear();
    g_state.isMegaEraser = false;
    g_committedViewCache.valid = false;
    RenderAll();
    ClearLiveStrokes();
}

static void ResetAllBoard()
{
    CommitRemoteSessions();
    g_state.pages.clear();
    g_state.pages.push_back({});
    g_state.currentPage = 0;
    g_state.strokes.clear();
    g_state.undoStack.clear();
    g_state.currentStroke.reset();
    g_state.erasePath.clear();
    g_pendingErase.clear();
    g_liveEraseEntries.clear();
    g_state.selected.clear();
    g_state.selecting = false;
    g_state.selDragMode = 0;
    g_state.panning = false;
    g_state.drawing = false;
    g_state.panX = g_state.panY = 0.f;
    g_state.clearing = false;
    g_state.clearFade = 1.f;
    g_state.sliderDragging = false;
    g_state.sliderTriggered = false;
    g_state.sliderProgress = 0.f;
    g_pointerSessions.clear();
    g_state.isMegaEraser = false;
    ReleaseClearSnapshot();
    RenderAll();
    ClearLiveStrokes();
}

// 函数绘图器：系统默认浏览器打开 Desmos 中文版，同时收起白板主窗口（保留左下角按钮与托盘）
static void OpenDesmosAndHideBoard(HWND hWnd)
{
    CloseMenus();
    g_state.aboutOpen = false;
    ShellExecuteW(nullptr, L"open",
                  L"https://www.desmos.com/calculator?lang=zh-CN",
                  nullptr, nullptr, SW_SHOWNORMAL);
    SetExpanded(false);
}

static void DispatchAction(HWND hWnd, const HitResult& hit)
{
    switch (hit.action) {
    case UiAction::ToolMouse:
        SetTool(ToolType::Mouse);
        break;
    case UiAction::ToolPen:
        if (g_state.tool != ToolType::Pen) { SetTool(ToolType::Pen); }
        else if (g_state.penMenuOpen) { CloseMenus(); }
        else { CloseMenus(); g_state.penMenuOpen = true; UiNotifyMenuOpen(0); RefreshHitTest(); }
        break;
    case UiAction::ToolEraser:
        if (g_state.tool != ToolType::Eraser) { SetTool(ToolType::Eraser); }
        else if (g_state.eraserMenuOpen) { CloseMenus(); }
        else { CloseMenus(); g_state.eraserMenuOpen = true; UiNotifyMenuOpen(1); RefreshHitTest(); }
        break;
    case UiAction::Undo:
        Undo(g_state);
        RenderAll();
        ClearLiveStrokes();
        break;
    case UiAction::More:
        // PPT 批注模式下该按钮已替换为“收起工具栏”：收起主工具栏，底部中间露出展开按钮，
        // 并强制点击穿透（对齐参考 collapseToolbar / collapsedForcedPassthrough）
        if (g_state.pptActive) {
            CloseMenus();
            UiStartToolbarAnimation(true);
            g_scheduler.SetAnimationActive(ANIM_TOOLBAR, true);
            g_state.toolbarCollapsed = true;
            RefreshLayout();
            RefreshHitTest();
            RenderFrame(true);
            return;
        }
        if (g_state.moreMenuOpen) CloseMenus();
        else { CloseMenus(); g_state.moreMenuOpen = true; UiSetShapeSubmenu(false); UiNotifyMenuOpen(2); RefreshHitTest(); }
        break;

    case UiAction::ToolbarExpand:
        // 展开工具栏：主栏上浮淡入，底部按钮同步下沉淡出。
        UiStartToolbarAnimation(false);
        g_scheduler.SetAnimationActive(ANIM_TOOLBAR, true);
        g_state.toolbarCollapsed = false;
        RefreshLayout();
        RefreshHitTest();
        RenderFrame(true);
        break;
    case UiAction::Lottery:
        RunLottery(hWnd);
        break;
    case UiAction::ToolHide:
        SetExpanded(false);
        return;
    case UiAction::PagePrev:
        PrevPage();
        break;
    case UiAction::PageNext:
        NextPage();
        break;

    case UiAction::PenColor:
        g_state.currentColor = kColors[hit.param].color;
        break;
    case UiAction::PenSize:
        g_state.currentSize = kSizes[hit.param];
        break;
    case UiAction::ToggleBox:
        g_state.boxSelect = !g_state.boxSelect;
        break;
    case UiAction::ToggleMulti:
        g_state.multiFinger = !g_state.multiFinger;
        break;

    case UiAction::EraserTrack:
        g_state.sliderDragging = true;
        g_state.sliderTriggered = false;
        g_state.sliderProgress = 0.f;
        SetCapture(hWnd);
        break;

    case UiAction::MoreShape:
        UiSetShapeSubmenu(true);
        break;
    case UiAction::MoreFunction:
        OpenDesmosAndHideBoard(hWnd);
        return;
    case UiAction::MoreTimer:
        OpenTimer(hWnd);
        return;
    case UiAction::MoreVideo:
        // 进入视频菜单前先退出透明模式（关闭穿透，避免浮层被穿透点不到）
        g_state.transparentMode = false;
        CloseMenus();
        g_state.videoMenuOpen = true;
        UiNotifyMenuOpen(3);
        break;
    case UiAction::MoreAbout:
        CloseMenus();
        EnsureAboutLogo();
        g_state.aboutOpen = true;
        g_state.aboutRemoteOpen = false;
        UiNotifyMenuOpen(4);
        break;

    case UiAction::AboutUpdateLog: {
        CloseMenus();
        g_state.aboutOpen = false;
        g_state.aboutRemoteOpen = false;
        std::wstring logPath = ExeDir(g_hInstance) + L"\\resources\\updatelog.html";
        if (GetFileAttributesW(logPath.c_str()) == INVALID_FILE_ATTRIBUTES)
            logPath = ExeDir(g_hInstance) + L"\\updatelog.html";
        ShellExecuteW(nullptr, L"open", logPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        RenderFrame(true);
        return;
    }
    case UiAction::AboutReset:
        CommitRemoteSessions();
        ResetAllBoard();
        SetTool(ToolType::Pen);
        g_state.aboutOpen = false;
        g_state.aboutRemoteOpen = false;
        break;
    case UiAction::AboutRemote:
        g_state.aboutRemoteOpen = true;
        RefreshLayout();
        RenderFrame(true);
        return;
    case UiAction::AboutRemoteToggle:
        ToggleRemoteService(hWnd);
        return;
    case UiAction::AboutRemoteBack:
        g_state.aboutRemoteOpen = false;
        RefreshLayout();
        RenderFrame(true);
        return;
    case UiAction::AboutRemoteCopy: {
        if (!g_state.remoteUrl.empty() && OpenClipboard(hWnd)) {
            EmptyClipboard();
            size_t bytes = (g_state.remoteUrl.size() + 1) * sizeof(wchar_t);
            HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (hMem) {
                memcpy(GlobalLock(hMem), g_state.remoteUrl.c_str(), bytes);
                GlobalUnlock(hMem);
                SetClipboardData(CF_UNICODETEXT, hMem);
            }
            CloseClipboard();
        }
        break;
    }
    case UiAction::AboutRestart:
        RestartApp();
        return;
    case UiAction::AboutOk:
        g_state.aboutOpen = false;
        g_state.aboutRemoteOpen = false;
        break;

    case UiAction::TimerExit:
        CloseTimer();
        RefreshLayout();
        RenderFrame(true);
        break;
    case UiAction::TimerMain:
        TimerMainAction(hWnd);
        break;
    case UiAction::TimerModalStart:
        StartTimer();
        break;
    case UiAction::TimerModalCancel:
        g_state.timerModalOpen = false;
        g_state.timerPickerOpen = false;
        RefreshLayout();
        RenderFrame(true);
        break;
    case UiAction::TimerMinUp:   TimerAdjust(true, 1);  break;
    case UiAction::TimerMinDown: TimerAdjust(true, -1); break;
    case UiAction::TimerSecUp:   TimerAdjust(false, 1);  break;
    case UiAction::TimerSecDown: TimerAdjust(false, -1); break;
    case UiAction::TimerPickerOpen:  OpenPicker(hit.param); break;
    case UiAction::TimerPickerPick:  PickValue(hit.param);  break;
    case UiAction::TimerPickerClose: ClosePicker();           break;

    case UiAction::VideoToggle:
        if (!g_state.videoActive) {
            // 互斥：开启展台前先退出透明模式（关闭穿透）
            g_state.transparentMode = false;
            g_state.videoAlbumOnly = false;
            g_state.videoStatus = L"正在请求摄像头权限...";
            if (g_camera.Start(g_state.cameraIndex)) {
                g_state.videoActive = true;
                g_state.videoRotation = 0;
                g_state.videoWidth = g_state.videoHeight = 0;
                // 摄像头成功开启后自动收起视频设置菜单
                g_state.videoMenuOpen = false;
                ResetVideoView();
                g_state.albumOpen = false;
                g_state.albumViewIndex = -1;
                ResetVideoModal();
                SetTimer(g_hBoard, IDT_VIDEO_POLL, VIDEO_POLL_MS, nullptr);
                ClearBoardContent();
                g_state.currentColor = ParseHex(L"#ff1000");
                g_state.currentSize = kSizes[1];
                SetTool(ToolType::Mouse);
            } else {
                g_state.videoStatus = g_camera.Status().empty()
                                          ? L"无法访问摄像头" : g_camera.Status();
            }
        } else {
            StopVideoMode();
        }
        RefreshLayout();
        RenderFrame(true);
        RemoteSyncSoon();
        break;
    case UiAction::VideoNextCamera: {
        int devCount = CameraCapture::DeviceCount();
        if (devCount > 1) {
            g_state.cameraIndex = (g_state.cameraIndex + 1) % devCount;
            if (g_state.videoActive) {
                KillTimer(g_hBoard, IDT_VIDEO_POLL);
                g_camera.Stop();
                g_videoBmp.Reset();
                g_videoBmpW = g_videoBmpH = 0;
                g_videoSeq = 0;
                g_state.videoActive = false;
                g_state.videoRotation = 0;
                g_state.videoWidth = g_state.videoHeight = 0;
                g_state.videoStatus = L"正在切换摄像头...";
                if (g_camera.Start(g_state.cameraIndex)) {
                    g_state.videoActive = true;
                    SetTimer(g_hBoard, IDT_VIDEO_POLL, VIDEO_POLL_MS, nullptr);
                    ClearBoardContent();
                    g_state.currentColor = ParseHex(L"#ff1000");
                    g_state.currentSize = kSizes[1];
                } else {
                    KillTimer(g_hBoard, IDT_VIDEO_POLL);
                    g_state.videoStatus = g_camera.Status().empty()
                                              ? L"无法访问摄像头" : g_camera.Status();
                }
            }
        }
        RefreshLayout();
        RenderFrame(true);
        break;
    }
    case UiAction::VideoCapture:
        if (g_state.videoActive) {
            // 正在查看照片时先回到实时画面，再拍摄新照片（对齐参考 capturePhoto）
            if (g_state.albumViewIndex >= 0) ReturnToCamera(true);
            if (SaveVideoSnapshot()) {
                // 拍摄成功后自动展开相册面板（对齐参考）
                OpenAlbumPanel();
            } else {
                g_state.videoStatus = L"拍照失败：摄像头帧暂不可用";
            }
            RefreshLayout(); RenderFrame(true); RemoteSyncSoon();
        }
        break;
    case UiAction::VideoAlbum:
        if (g_state.videoActive) {
            if (g_state.albumOpen) CloseAlbumPanel(); else OpenAlbumPanel();
            RefreshLayout(); RenderFrame(true); RemoteSyncSoon();
        }
        break;
    case UiAction::VideoRotate:
        if (g_state.videoActive) {
            // 查看照片时先回到摄像头再旋转（对齐参考 applyVideoRotation）
            if (g_state.albumViewIndex >= 0) ReturnToCamera(false);
            g_state.videoRotation = (g_state.videoRotation + 1) % 4;
            ResetVideoView();
            ClearBoardContent();
            RenderFrame(true);
            RemoteSyncSoon();
        }
        break;

    // 相机工具条：退出视频模式（先弹确认）
    case UiAction::CamExitVideo:
        ShowVideoModal(1);
        RefreshLayout();
        RenderFrame(true);
        break;
    case UiAction::ExitVideoOk:
        StopVideoMode(false);
        CloseVideoModal();
        RefreshLayout();
        RenderFrame(true);
        RemoteSyncSoon();
        break;
    case UiAction::ExitVideoCancel:
        CloseVideoModal();
        RefreshLayout();
        RenderFrame(true);
        break;
    case UiAction::AlbumViewPhoto: {
        int idx = hit.param;
        if (idx >= 0 && idx < (int)g_photos.size()) {
            g_state.albumViewIndex = idx;
            g_photoBmp = g_res.LoadBitmapFromFile(g_photos[idx].path);
            // 查看本地照片而非实时画面：停止摄像头采集（省电/隐私/性能），
            // 并停掉视频帧驱动的常驻重绘——静态照片只需按需重绘。
            g_camera.Stop();
            KillTimer(g_hBoard, IDT_VIDEO_POLL);
            ClearBoardContent();
            ResetVideoView();
        }
        RefreshLayout(); RenderFrame(true); RemoteSyncSoon();
        break;
    }
    case UiAction::AlbumClear:
        ShowVideoModal(2);
        RefreshLayout(); RenderFrame(true);
        break;
    case UiAction::AlbumClearOk:
        ClearAlbumPhotos();
        CloseVideoModal();
        RefreshLayout(); RenderFrame(true); RemoteSyncSoon();
        break;
    case UiAction::AlbumClearCancel:
        CloseVideoModal();
        RefreshLayout(); RenderFrame(true);
        break;
    case UiAction::AlbumReturn:
        ReturnToCamera(true);
        RefreshLayout(); RenderFrame(true); RemoteSyncSoon();
        break;

    case UiAction::MoreTransparent:
        g_state.transparentMode = !g_state.transparentMode;
        // 透明模式与展台模式互斥：进入透明前先关闭摄像头背景
        if (g_state.transparentMode && g_state.videoActive) { StopVideoMode(); RemoteSyncSoon(); }
        g_state.currentColor = g_state.transparentMode
            ? ParseHex(L"#ff1000") : ParseHex(L"#ffffff");
        // 手动退出透明模式：复位翻页 / PPT 批注 / 希沃仅抽学号状态（对齐 ResetPageTurnAndPptState）
        if (!g_state.transparentMode) ResetPageTurnAndPptState();
        CloseMenus();
        RefreshHitTest();
        break;

    // 翻页工具栏（对齐 pageTurnAction 防抖与转发）
    case UiAction::PageTurnPrev:    PageTurnAction("left"); break;
    case UiAction::PageTurnNext:    PageTurnAction("right"); break;
    case UiAction::PageTurnExit:    PageTurnAction("exit"); break;

    case UiAction::ShapeCircle:
        SetTool(ToolType::Pen);
        g_state.shapeMode = ShapeType::Circle;
        break;
    case UiAction::ShapeLine:
        SetTool(ToolType::Pen);
        g_state.shapeMode = ShapeType::Line;
        break;
    case UiAction::ShapeDashed:
        SetTool(ToolType::Pen);
        g_state.shapeMode = ShapeType::Dashed;
        break;
    case UiAction::ShapeCoord:
        SetTool(ToolType::Pen);
        InsertCoordSystem(hWnd);
        break;
    case UiAction::ShapeQuadrant:
        SetTool(ToolType::Pen);
        InsertQuadrant(hWnd);
        break;
    case UiAction::ShapeBack:
        UiSetShapeSubmenu(false);
        break;
    default:
        break;
    }
    RefreshLayout();
    RenderFrame(true);
    RemoteSyncSoon();
}

// 统一的“进入视频展台”入口：首次 --video、重复运行 --video 与 WM_COPYDATA 共用。
// 幂等：已在展台模式时只确保主窗展开显示，不再触发 VideoToggle 把已开启的展台关掉。
static void OpenVideoBoothMode(HWND hWnd)
{
    if (!hWnd || g_shuttingDown) return;
    if (!g_expanded) SetExpanded(true);
    // 不播放开场 APNG，避免覆盖在摄像头实时画面上造成“未打开”的错觉
    StopSplash();
    g_state.transparentMode = false;
    g_state.aboutOpen = false;
    g_state.aboutRemoteOpen = false;
    CloseMenus();

    if (!g_state.videoActive) {
        DispatchAction(hWnd, { UiAction::VideoToggle, 0 });
    } else if (g_state.albumViewIndex >= 0) {
        ReturnToCamera(true);
        ResetVideoModal();
        RefreshLayout();
        RenderFrame(true);
    } else {
        ResetVideoModal();
        SetWindowPos(hWnd, HWND_TOPMOST, g_boardBaseX, g_boardBaseY, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        g_boardVisible = true;
        RefreshLayout();
        RenderFrame(true);
    }
    RefreshHitTest();
    RenderFrame(true);
    g_zorder.Repair();
}

// ---------- 画布输入 ----------

// 两点间按步长插值加密，保证快速拖动时橡皮覆盖为连续条带
static std::vector<Pt> DenseSeg(Pt a, Pt b, float step)
{
    std::vector<Pt> out;
    float dx = b.x - a.x, dy = b.y - a.y;
    float d = std::sqrt(dx * dx + dy * dy);
    if (d <= step) { out.push_back(b); return out; }
    int n = (int)std::ceil(d / step);
    for (int i = 1; i <= n; ++i)
        out.push_back({ a.x + dx * i / n, a.y + dy * i / n });
    return out;
}

// 光栅擦除到已提交笔迹层（destination-out 等效，GPU 执行）
static void EraseToBuffer(const std::vector<Pt>& pts, float radius)
{
    if (!g_strokesLayer || pts.empty()) return;
    g_renderer.BeginLayerDraw(g_strokesLayer.Get());
    EnterLayerWorld();
    ErasePoints(g_renderer.Ctx(), &g_res, pts, radius);
    g_renderer.EndLayerDraw();
    ++g_bufferVersion;
}

static bool IsToolbarAction(UiAction a)
{
    return a == UiAction::ToolMouse || a == UiAction::ToolPen ||
           a == UiAction::ToolEraser || a == UiAction::Undo ||
           a == UiAction::More || a == UiAction::Lottery;
}

static int ActionToIndex(UiAction a)
{
    switch (a) {
    case UiAction::ToolMouse: return 0;
    case UiAction::ToolPen:   return 1;
    case UiAction::ToolEraser:return 2;
    case UiAction::Undo:      return 3;
    case UiAction::More:      return 4;
    case UiAction::Lottery:   return 5;
    default:                  return -1;
    }
}

static void BeginToolbarDrag(POINT p, const HitResult& hit)
{
    g_toolbarDragging = true;
    g_toolbarDragMoved = false;
    g_toolbarDragTarget = -1;
    g_toolbarDragStart = p;
    g_pressHit = hit;
    g_pressHasHit = true;
    int pressIdx = ActionToIndex(hit.action);
    if (pressIdx >= 0 && pressIdx <= 2) {
        g_hlTarget = (float)pressIdx;
    }
    SetCapture(g_hBoard);
}

static void UpdateToolbarDrag(POINT p)
{
    // 防抖阈值 20px：触屏/鼠标手抖的小幅漂移仍按“普通点击”处理
    const int kDragSlop2 = 20 * 20;
    int mdx = p.x - g_toolbarDragStart.x, mdy = p.y - g_toolbarDragStart.y;
    if (!g_toolbarDragMoved && mdx * mdx + mdy * mdy < kDragSlop2) {
        RenderFrame(false);
        return;
    }
    g_toolbarDragMoved = true;
    Rect buttons[6] = {g_layout.btnMouse, g_layout.btnPen, g_layout.btnEraser,
                       g_layout.btnUndo, g_layout.btnMore, g_layout.btnLottery};
    int best = -1;
    for (int i = 0; i < 6; ++i) {
        if (buttons[i].Contains(p.x, p.y)) { best = i; break; }
    }
    g_toolbarDragTarget = best;
    if (best >= 0 && best <= 2) {
        g_hlTarget = (float)best;
    }
    RenderFrame(true);
}

static void EndToolbarDrag(HWND hWnd, POINT p)
{
    if (!g_toolbarDragging) return;
    g_toolbarDragging = false;
    if (GetCapture() == hWnd) ReleaseCapture();

    HitResult rel = HitTest(g_layout, g_state, p.x, p.y);
    HitResult dispatch = g_pressHit;
    int relIdx = ActionToIndex(rel.action);
    int pressIdx = ActionToIndex(g_pressHit.action);
    if (relIdx >= 0 && relIdx <= 2 && relIdx != pressIdx) dispatch = rel;

    if (dispatch.action != UiAction::None) DispatchAction(hWnd, dispatch);
    g_toolbarDragTarget = -1;
    g_pressHasHit = false;
    RenderFrame(true);
}

// 笔迹包围盒，用于框选命中判断
struct BoundsF { float l = 0, t = 0, r = 0, b = 0; };
static BoundsF StrokeBounds(const Stroke& s)
{
    BoundsF o{ 1e9f, 1e9f, -1e9f, -1e9f };
    auto upd = [&](float x, float y) {
        o.l = (std::min)(o.l, x); o.t = (std::min)(o.t, y);
        o.r = (std::max)(o.r, x); o.b = (std::max)(o.b, y);
    };
    switch (s.kind) {
    case StrokeKind::Pen:
        for (const auto& p : s.pts) upd(p.x, p.y);
        break;
    case StrokeKind::Circle:
        o = { s.cx - s.r, s.cy - s.r, s.cx + s.r, s.cy + s.r };
        break;
    case StrokeKind::Line:
    case StrokeKind::Dashed:
        upd(s.x1, s.y1); upd(s.x2, s.y2);
        break;
    case StrokeKind::CoordSys:
        upd(s.sx - s.ssize, s.sy - s.ssize); upd(s.sx + s.ssize, s.sy + s.ssize);
        break;
    case StrokeKind::Quadrant:
        upd(s.sx - s.qw, s.sy - s.qh); upd(s.sx + s.qw, s.sy + s.qh);
        break;
    }
    return o;
}
static bool RectsOverlap(const BoundsF& a, const BoundsF& b)
{
    return a.l < b.r && a.r > b.l && a.t < b.b && a.b > b.t;
}
// 屏幕坐标 → 逻辑坐标（笔画/形状/选区均以逻辑坐标存储，渲染时统一叠加平移/视图变换）
static Pt ToLogicalPt(POINT p)
{
    if (g_state.videoActive) {
        RECT rc; GetClientRect(g_hBoard, &rc);
        float W = (float)(rc.right - rc.left), H = (float)(rc.bottom - rc.top);
        float vbx, vby, vbw, vbh;
        VideoBaseRect(W, H, vbx, vby, vbw, vbh);
        float s = g_state.videoScale;
        return { (p.x - vbx - g_state.videoTX) / s,
                 (p.y - vby - g_state.videoTY) / s };
    }
    return { p.x - g_state.panX, p.y - g_state.panY };
}
static Pt ToLogicalPt(float x, float y)
{
    if (g_state.videoActive) {
        RECT rc; GetClientRect(g_hBoard, &rc);
        float W = (float)(rc.right - rc.left), H = (float)(rc.bottom - rc.top);
        float vbx, vby, vbw, vbh;
        VideoBaseRect(W, H, vbx, vby, vbw, vbh);
        float s = g_state.videoScale;
        return { (x - vbx - g_state.videoTX) / s, (y - vby - g_state.videoTY) / s };
    }
    return { x - g_state.panX, y - g_state.panY };
}
// 擦除命中半径（逻辑坐标）：视频缩放状态下按视图比例折算，保持屏幕上的橡皮粗细不变。
// 每个触点传入自己的基础半径，避免大橡皮覆盖其他手指的普通书写/擦除状态。
static float EffEraseRadius(float baseRadius)
{
    if (g_state.videoActive)
        return baseRadius / std::max(0.2f, g_state.videoScale);
    return baseRadius;
}
static float EffEraseRadius()
{
    return EffEraseRadius(g_state.eraserRadius);
}
// 笔迹线宽按屏幕像素存储；视频缩放时由矢量绘制路径除以当前 scale（对齐参考 lineWidth=size/scale）
static float EffPenWidth()
{
    return g_state.currentSize;
}
static void UpdateSelection()
{
    g_state.selected.clear();
    BoundsF rc{
        (std::min)(g_state.selStart.x, g_state.selCurr.x),
        (std::min)(g_state.selStart.y, g_state.selCurr.y),
        (std::max)(g_state.selStart.x, g_state.selCurr.x),
        (std::max)(g_state.selStart.y, g_state.selCurr.y)
    };
    for (size_t i = 0; i < g_state.strokes.size(); ++i) {
        if (RectsOverlap(StrokeBounds(*g_state.strokes[i]), rc))
            g_state.selected.push_back((int)i);
    }
}

// 当前选中笔迹的总包围盒；无选中返回空盒
static BoundsF SelectionBounds()
{
    BoundsF u{ 1e9f, 1e9f, -1e9f, -1e9f };
    for (int idx : g_state.selected) {
        if (idx < 0 || idx >= (int)g_state.strokes.size()) continue;
        BoundsF b = StrokeBounds(*g_state.strokes[idx]);
        u.l = (std::min)(u.l, b.l); u.t = (std::min)(u.t, b.t);
        u.r = (std::max)(u.r, b.r); u.b = (std::max)(u.b, b.b);
    }
    return u;
}

static bool BoundsContains(const BoundsF& b, float x, float y)
{
    return x >= b.l && x <= b.r && y >= b.t && y <= b.b;
}

// 选区四角手柄命中（逻辑坐标）：手柄位于包围盒四角外侧 pad 处，命中半径 10px
static constexpr float kSelHandlePad = 6.f;
static Pt SelectionCorner(const BoundsF& b, int i)
{
    switch (i) {
    case 0: return { b.l - kSelHandlePad, b.t - kSelHandlePad };
    case 1: return { b.r + kSelHandlePad, b.t - kSelHandlePad };
    case 2: return { b.l - kSelHandlePad, b.b + kSelHandlePad };
    default: return { b.r + kSelHandlePad, b.b + kSelHandlePad };
    }
}
static int HitSelectionHandle(float lx, float ly)
{
    if (g_state.selected.empty()) return -1;
    BoundsF b = SelectionBounds();
    for (int i = 0; i < 4; ++i) {
        Pt c = SelectionCorner(b, i);
        if (std::fabs(lx - c.x) <= 10.f && std::fabs(ly - c.y) <= 10.f) return i;
    }
    return -1;
}

// 平移选中笔迹（按各自几何字段偏移），随后重建已提交缓冲
static void TranslateSelected(float dx, float dy)
{
    for (int idx : g_state.selected) {
        if (idx < 0 || idx >= (int)g_state.strokes.size()) continue;
        Stroke& s = *g_state.strokes[idx];
        switch (s.kind) {
        case StrokeKind::Pen:
            for (auto& p : s.pts) { p.x += dx; p.y += dy; }
            break;
        case StrokeKind::Circle:
            s.cx += dx; s.cy += dy;
            break;
        case StrokeKind::Line:
        case StrokeKind::Dashed:
            s.x1 += dx; s.y1 += dy; s.x2 += dx; s.y2 += dy;
            break;
        case StrokeKind::CoordSys:
            s.sx += dx; s.sy += dy;
            break;
        case StrokeKind::Quadrant:
            s.sx += dx; s.sy += dy;
            break;
        }
    }
    RenderAll();
}

// 以锚点为中心缩放选中笔迹（对齐参考实现 scaleStrokeAbout；宽度不缩放，仅几何变换）
static void ScaleSelected(float ax, float ay, float sx, float sy)
{
    auto sc = [](float v, float a, float s) { return a + (v - a) * s; };
    float rAvg = (std::fabs(sx) + std::fabs(sy)) * 0.5f;
    for (int idx : g_state.selected) {
        if (idx < 0 || idx >= (int)g_state.strokes.size()) continue;
        Stroke& s = *g_state.strokes[idx];
        switch (s.kind) {
        case StrokeKind::Pen:
            for (auto& p : s.pts) { p.x = sc(p.x, ax, sx); p.y = sc(p.y, ay, sy); }
            break;
        case StrokeKind::Circle:
            s.cx = sc(s.cx, ax, sx); s.cy = sc(s.cy, ay, sy);
            s.r *= rAvg;
            break;
        case StrokeKind::Line:
        case StrokeKind::Dashed:
            s.x1 = sc(s.x1, ax, sx); s.y1 = sc(s.y1, ay, sy);
            s.x2 = sc(s.x2, ax, sx); s.y2 = sc(s.y2, ay, sy);
            break;
        case StrokeKind::CoordSys:
            s.sx = sc(s.sx, ax, sx); s.sy = sc(s.sy, ay, sy);
            s.ssize *= rAvg;
            break;
        case StrokeKind::Quadrant:
            s.sx = sc(s.sx, ax, sx); s.sy = sc(s.sy, ay, sy);
            s.qw *= std::fabs(sx); s.qh *= std::fabs(sy);
            break;
        }
    }
    RenderAll();
}

static void OnCanvasDown(HWND hWnd, POINT p)
{
    g_mouse = p;
    if (!g_strokesLayer) return;

    // 鼠标工具：未开启框选时拖拽平移画布；开启框选时角手柄缩放/选区内移动/空白新框选
    if (g_state.tool == ToolType::Mouse) {
        CloseMenus();
        SetCapture(hWnd);
        // 视频模式：鼠标拖拽平移视频视图（对齐参考拖拽平移），不走白板画布平移
        if (g_state.videoActive) {
            g_videoPanning = true;
            g_videoPanGrab = p;
            g_videoPanGrabTX = g_state.videoTX;
            g_videoPanGrabTY = g_state.videoTY;
            RenderFrame(true);
            return;
        }
        if (g_state.boxSelect) {
            Pt lp = ToLogicalPt(p);
            if (!g_state.selected.empty()) {
                int h = HitSelectionHandle(lp.x, lp.y);
                if (h >= 0) {
                    BoundsF b = SelectionBounds();
                    g_state.selDragMode = 2;
                    g_state.selGrab = lp;
                    g_state.selAnchor = SelectionCorner(b, 3 - h);
                    g_state.selSignX = (h == 0 || h == 2) ? -1.f : 1.f;
                    g_state.selSignY = (h == 0 || h == 1) ? -1.f : 1.f;
                    g_state.selUniform = (h == 3);
                } else if (BoundsContains(SelectionBounds(), lp.x, lp.y)) {
                    g_state.selDragMode = 1;
                    g_state.selGrab = lp;
                } else {
                    g_state.selecting = true;
                    g_state.selStart = g_state.selCurr = lp;
                    g_state.selected.clear();
                }
            } else {
                g_state.selecting = true;
                g_state.selStart = g_state.selCurr = lp;
            }
        } else {
            g_state.panning = true;
            g_state.panGrab = { (float)p.x, (float)p.y };
            g_state.panGrabX = g_state.panX;
            g_state.panGrabY = g_state.panY;
        }
        RenderFrame(true);
        return;
    }

    CloseMenus();
    g_state.drawing = true;
    SetCapture(hWnd);
    g_state.lastPt = ToLogicalPt(p);

    if (g_state.shapeMode != ShapeType::None) {
        g_state.shapeStart = g_state.lastPt;
        g_state.shapeCurr = g_state.lastPt;
        return;
    }

    if (g_state.tool == ToolType::Pen) {
        auto s = std::make_shared<Stroke>();
        s->kind = StrokeKind::Pen;
        s->color = g_state.currentColor;
        s->width = EffPenWidth();
        s->pts.push_back(g_state.lastPt);
        g_state.currentStroke = s;
        // 幽灵笔初始化：落笔瞬间实时光标即笔尖位置
        g_liveState.currentCursor = g_state.lastPt;
        g_liveState.prevCursor = g_state.lastPt;
        g_liveState.predicted = g_state.lastPt;
        g_liveState.lastRenderCursor = g_state.lastPt;
        g_liveState.velocity = { 0.f, 0.f };
        g_liveState.lastRenderSec = 0.0;
        g_liveState.fitPts = { g_state.lastPt };
        g_liveState.fitTimes = { FrameClock::NowSec() };
        g_liveState.hasPrevPredicted = false;
        g_liveState.hasCursor = true;
        // 首个采样点立即以圆点呈现；不依赖下一次鼠标移动才出现笔迹
        RenderLiveStrokes();
    } else {
        g_liveEraseEntries.clear();
        g_state.erasePath = { g_state.lastPt };
        EraseToBuffer(g_state.erasePath, EffEraseRadius());
    }
    RenderFrame(true);
}

static void OnCanvasMove(HWND hWnd, POINT p)
{
    g_mouse = p;

    if (g_toolbarDragging) {
        UpdateToolbarDrag(p);
        return;
    }

    if (g_state.sliderDragging) {
        Rect t = g_layout.eraserTrack;
        float prog = (float)(p.x - t.x) / (float)t.w;
        prog = std::max(0.f, std::min(1.f, prog));
        g_state.sliderProgress = prog;
        if (prog >= 0.7f && !g_state.sliderTriggered && !g_state.clearing) {
            g_state.sliderTriggered = true;
            // 仅普通模式且画布处于默认位置、或 PPT 批注模式下走渐隐动画；
            // 透明模式 / 视频展台 / 普通模式平移过画布后直接清空，不播放动画。
            bool defaultPos = std::abs(g_state.panX) < 0.5f && std::abs(g_state.panY) < 0.5f;
            bool useAnim = g_state.pptActive ||
                           (!g_state.transparentMode && !g_state.videoActive && defaultPos);
            if (useAnim) {
                // 先进入渐隐动画，笔迹透明度衰减到 0 后再真正清空
                g_state.clearing = true;
                g_state.clearFade = 1.f;
                g_clearStart = FrameClock::NowMs();
                RECT rc; GetClientRect(hWnd, &rc);
                EnsureClearSnapshot(rc.right - rc.left, rc.bottom - rc.top);
                g_scheduler.SetAnimationActive(ANIM_CLEAR, true);
            } else {
                ClearBoardContent(true);
                // 非动画清空路径同样自动切回笔工具（对齐动画结束后的恢复逻辑）
                SetTool(ToolType::Pen);
            }
            // 划到触发值后即关闭菜单
            CloseMenus();
        }
        RenderFrame(false);
        return;
    }

    // 鼠标工具：平移画布 / 拖拽框选矩形 / 移动或缩放选中笔迹（选区操作在逻辑坐标系进行）
    if (g_state.tool == ToolType::Mouse) {
        if (g_videoPanning) {
            g_state.videoTX = g_videoPanGrabTX + (float)(p.x - g_videoPanGrab.x);
            g_state.videoTY = g_videoPanGrabTY + (float)(p.y - g_videoPanGrab.y);
            RenderFrame(false);
            return;
        }
        if (g_state.selDragMode == 1) {
            Pt lp = ToLogicalPt(p);
            float dx = lp.x - g_state.selGrab.x;
            float dy = lp.y - g_state.selGrab.y;
            if (dx != 0.f || dy != 0.f) {
                TranslateSelected(dx, dy);
                g_state.selGrab = lp;
            }
            RenderFrame(false);
        } else if (g_state.selDragMode == 2) {
            Pt lp = ToLogicalPt(p);
            float dx = lp.x - g_state.selGrab.x;
            float dy = lp.y - g_state.selGrab.y;
            if (dx != 0.f || dy != 0.f) {
                g_state.selGrab = lp;
                BoundsF b = SelectionBounds();
                float bw = (std::max)(1.f, b.r - b.l), bh = (std::max)(1.f, b.b - b.t);
                float sx, sy;
                if (g_state.selUniform) {
                    float k = (std::max)(0.05f,
                        std::sqrt((bw + dx) * (bw + dx) + (bh + dy) * (bh + dy)) /
                        std::sqrt(bw * bw + bh * bh));
                    sx = sy = k;
                } else {
                    sx = (std::max)(0.05f, (bw + g_state.selSignX * dx) / bw);
                    sy = (std::max)(0.05f, (bh + g_state.selSignY * dy) / bh);
                }
                ScaleSelected(g_state.selAnchor.x, g_state.selAnchor.y, sx, sy);
            }
            RenderFrame(false);
        } else if (g_state.panning) {
            g_state.panX = g_state.panGrabX + (p.x - g_state.panGrab.x);
            g_state.panY = g_state.panGrabY + (p.y - g_state.panGrab.y);
            RecenterInfiniteCanvasIfNeeded();
            RemoteSyncSoon();
            RenderFrame(false);
        } else if (g_state.selecting) {
            g_state.selCurr = ToLogicalPt(p);
            RenderFrame(false);
        }
        return;
    }

    // 非绘制状态：仅橡皮光标需要局部刷新，不全窗重绘
    if (!g_state.drawing) {
        if (g_state.tool == ToolType::Eraser) RenderFrame(false);
        return;
    }

    // 笔迹可划过工具栏/菜单区域；UI 在帧合成时后绘制，层级高于笔迹
    Pt cur = ToLogicalPt(p);

    if (g_state.shapeMode != ShapeType::None) {
        g_state.shapeCurr = cur;
        RenderFrame(false);
        return;
    }

    if (!g_strokesLayer) { RenderFrame(false); return; }

    if (g_state.tool == ToolType::Pen && g_state.currentStroke) {
        if (g_state.currentStroke->pts.empty() ||
            DistPt(g_state.currentStroke->pts.back(), cur) > 0.5f)
            g_state.currentStroke->pts.push_back(cur);
        g_state.lastPt = cur;
        double sampleT = FrameClock::NowSec();
        g_liveState.prevCursor = g_liveState.currentCursor;
        g_liveState.currentCursor = cur;
        g_liveState.hasCursor = UseInkPrediction();
        if (UseInkPrediction()) {
            // 仅允许预测的场景才采样物理光标并维护拟合历史。
            POINT cursorPt;
            Pt anchor = cur;
            if (GetCursorPos(&cursorPt) && ScreenToClient(g_hBoard, &cursorPt))
                anchor = ToLogicalPt(cursorPt);
            AddCurveSample(g_liveState.fitPts, g_liveState.fitTimes, anchor, sampleT);
            g_liveState.prevPredicted = g_liveState.predicted;
            g_liveState.hasPrevPredicted = g_liveState.hasCursor;
            g_liveState.currentCursor = anchor;
            g_liveState.predicted = AdaptiveCurvePrediction(
                g_liveState.fitPts, g_liveState.fitTimes, anchor, 20.f);
            g_liveState.lastRenderCursor = anchor;
            g_liveState.lastRenderSec = sampleT;
        } else {
            g_liveState.hasPrevPredicted = false;
            g_liveState.predicted = cur;
            g_liveState.fitPts.clear();
            g_liveState.fitTimes.clear();
        }
        // 入模后只登记待渲染；消息泵排空本批输入后再提交最新帧。
        MarkLiveImmediatePending();
        return;
    } else {
        const float eraseRadius = EffEraseRadius();
        float step = std::max(2.f, eraseRadius * 0.4f);
        std::vector<Pt> seg = DenseSeg(g_state.lastPt, cur, step);
        g_state.erasePath.insert(g_state.erasePath.end(), seg.begin(), seg.end());
        QueueErasePoints(seg, eraseRadius);
        auto ents = EraseStrokesLive(g_state, seg, eraseRadius);
        g_liveEraseEntries.insert(g_liveEraseEntries.end(), ents.begin(), ents.end());
        g_state.lastPt = cur;
        g_scheduler.RequestFrame(Dirty_Strokes);
        return;
    }
}

static void FinishShape(HWND hWnd, POINT p)
{
    Pt lp = ToLogicalPt(p);
    SnapResult srS = SnapToPoint(g_state, g_state.shapeStart.x, g_state.shapeStart.y);
    SnapResult srE = SnapToPoint(g_state, lp.x, lp.y);
    Pt start{ srS.x, srS.y };
    Pt end{ srE.x, srE.y };

    auto s = std::make_shared<Stroke>();
    s->color = g_state.currentColor;
    s->width = EffPenWidth();

    switch (g_state.shapeMode) {
    case ShapeType::Circle:
        s->kind = StrokeKind::Circle;
        s->cx = start.x; s->cy = start.y;
        s->r = DistPt(start, end);
        break;
    case ShapeType::Line:
        AngleSnap(start, end);
        s->kind = StrokeKind::Line;
        s->x1 = start.x; s->y1 = start.y; s->x2 = end.x; s->y2 = end.y;
        break;
    case ShapeType::Dashed:
        AngleSnap(start, end);
        s->kind = StrokeKind::Dashed;
        s->x1 = start.x; s->y1 = start.y; s->x2 = end.x; s->y2 = end.y;
        break;
    default:
        return;
    }

    g_state.strokes.push_back(s);
    UndoEntry op; op.type = UndoEntry::Add; op.stroke = s;
    PushUndo(g_state, op);
    g_state.shapeMode = ShapeType::None;
}

static void OnCanvasUp(HWND hWnd, POINT p)
{
    if (g_state.sliderDragging) {
        g_state.sliderDragging = false;
        g_state.sliderProgress = 0.f;
        ReleaseCapture();
        RefreshLayout();
        RenderFrame(true);
        return;
    }
    if (g_state.tool == ToolType::Mouse) {
        if (g_videoPanning) {
            g_videoPanning = false;
            if (GetCapture() == hWnd) ReleaseCapture();
            RenderFrame(true);
            return;
        }
        if (g_state.selDragMode) {
            g_state.selDragMode = 0;
        } else if (g_state.panning) {
            g_state.panning = false;
        } else if (g_state.selecting) {
            g_state.selecting = false;
            UpdateSelection();
            g_state.selStart = g_state.selCurr = { (float)p.x, (float)p.y };
        }
        if (GetCapture() == hWnd) ReleaseCapture();
        RenderFrame(true);
        return;
    }
    if (!g_state.drawing) return;

    g_state.drawing = false;
    g_liveState.hasCursor = false; // 笔画结束：幽灵笔尾部一并失效

    if (g_state.shapeMode != ShapeType::None) {
        FinishShape(hWnd, p);
    } else if (g_state.tool == ToolType::Pen && g_state.currentStroke) {
        g_state.strokes.push_back(g_state.currentStroke);
        UndoEntry op; op.type = UndoEntry::Add; op.stroke = g_state.currentStroke;
        PushUndo(g_state, op);
    } else {
        // 笔迹已在拖动过程中实时切割；松手时把整段拖拽合并为一条撤销记录
        g_pendingErase.clear();
        if (!g_liveEraseEntries.empty()) {
            UndoEntry op;
            op.type = UndoEntry::Erase;
            op.entries = std::move(g_liveEraseEntries);
            PushUndo(g_state, op);
        }
    }

    g_state.currentStroke.reset();
    g_state.erasePath.clear();
    g_liveEraseEntries.clear();
    if (GetCapture() == hWnd) ReleaseCapture();
    RenderAll();
    ClearLiveStrokes();
    RefreshLayout();
    RenderFrame(true);
    RemoteSyncSoon();
}

// ---------- 形状预览 / 橡皮光标 ----------

static void DrawShapePreview(ID2D1DeviceContext* ctx)
{
    if (!g_state.drawing || g_state.shapeMode == ShapeType::None) return;

    SnapResult srS = SnapToPoint(g_state, g_state.shapeStart.x, g_state.shapeStart.y);
    SnapResult srE = SnapToPoint(g_state, g_state.shapeCurr.x, g_state.shapeCurr.y);
    Pt start{ srS.x, srS.y };
    Pt end{ srE.x, srE.y };

    Stroke preview;
    preview.color = g_state.currentColor;
    preview.width = g_state.currentSize;

    switch (g_state.shapeMode) {
    case ShapeType::Circle:
        preview.kind = StrokeKind::Circle;
        preview.cx = start.x; preview.cy = start.y;
        preview.r = DistPt(start, end);
        break;
    case ShapeType::Line:
        AngleSnap(start, end);
        preview.kind = StrokeKind::Line;
        preview.x1 = start.x; preview.y1 = start.y; preview.x2 = end.x; preview.y2 = end.y;
        break;
    case ShapeType::Dashed:
        AngleSnap(start, end);
        preview.kind = StrokeKind::Dashed;
        preview.x1 = start.x; preview.y1 = start.y; preview.x2 = end.x; preview.y2 = end.y;
        break;
    default:
        return;
    }
    // 预览笔画为逻辑坐标，绘制时叠加当前平移
    D2D1_MATRIX_3X2_F old;
    ctx->GetTransform(&old);
    ctx->SetTransform(D2D1::Matrix3x2F::Translation(g_state.panX, g_state.panY) * old);
    DrawStroke(ctx, &g_res, preview);
    ctx->SetTransform(old);
}

static void DrawEraserCursor(ID2D1DeviceContext* ctx)
{
    if (g_state.tool != ToolType::Eraser && !g_state.isMegaEraser) return;
    if (!g_state.drawing && g_pointerSessions.empty()) return;

    auto drawAt = [&](float x, float y, float r) {
        if (PointOnUI((int)std::lround(x), (int)std::lround(y))) return;
        if (auto* fill = g_res.SolidBrush(ColorU(102, 255, 192, 203)))
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), r, r), fill);
        if (auto* pen = g_res.SolidBrush(ColorU(255, 255, 192, 203)))
            ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), r, r),
                             pen, 2.f, g_res.StrokeStyle(false));
    };

    // 传统鼠标只有一份画布状态；触屏则为每个擦除触点分别绘制预览圈。
    if (g_state.drawing && g_state.tool == ToolType::Eraser)
        drawAt((float)g_mouse.x, (float)g_mouse.y, g_state.eraserRadius);

    float widthScale = 1.f;
    const auto view = StrokeViewTransform(widthScale);
    for (const auto& kv : g_pointerSessions) {
        const auto& session = kv.second;
        if (!session.erasing) continue;
        Pt p = session.last;
        float x = p.x * view._11 + p.y * view._21 + view._31;
        float y = p.x * view._12 + p.y * view._22 + view._32;
        // session.eraserRadius 是屏幕半径，视频缩放只改变中心坐标，不改变预览大小。
        drawAt(x, y, session.eraserRadius);
    }
}

// 鼠标框选覆盖层：拖拽中的选择矩形 + 已选中笔迹的包围盒与四角缩放手柄（对齐 HTML 选区样式）
static void DrawSelection(ID2D1DeviceContext* ctx)
{
    D2D1_MATRIX_3X2_F old;
    ctx->GetTransform(&old);
    ctx->SetTransform(D2D1::Matrix3x2F::Translation(g_state.panX, g_state.panY) * old);
    if (g_state.selecting) {
        BoundsF rc{
            (std::min)(g_state.selStart.x, g_state.selCurr.x),
            (std::min)(g_state.selStart.y, g_state.selCurr.y),
            (std::max)(g_state.selStart.x, g_state.selCurr.x),
            (std::max)(g_state.selStart.y, g_state.selCurr.y)
        };
        if (rc.r - rc.l >= 2 && rc.b - rc.t >= 2) {
            if (auto* fill = g_res.SolidBrush(ColorU(31, 96, 165, 250)))
                ctx->FillRectangle(D2D1::RectF(rc.l, rc.t, rc.r, rc.b), fill);
            if (auto* pen = g_res.SolidBrush(ColorU(230, 96, 165, 250)))
                ctx->DrawRectangle(D2D1::RectF(rc.l, rc.t, rc.r, rc.b),
                                   pen, 1.f, g_res.StrokeStyle(true));
        }
        ctx->SetTransform(old);
        return;
    }
    if (g_state.selected.empty()) { ctx->SetTransform(old); return; }
    BoundsF u = SelectionBounds();
    if (u.r - u.l < 2 || u.b - u.t < 2) { ctx->SetTransform(old); return; }
    if (auto* pen = g_res.SolidBrush(ColorU(230, 96, 165, 250)))
        ctx->DrawRectangle(D2D1::RectF(u.l, u.t, u.r, u.b), pen, 1.f, g_res.StrokeStyle(true));
    auto* hFill = g_res.SolidBrush(ColorU(255, 255, 255, 255));
    auto* hPen = g_res.SolidBrush(ColorU(255, 96, 165, 250));
    for (int i = 0; i < 4; ++i) {
        Pt c = SelectionCorner(u, i);
        D2D1_RECT_F hr = D2D1::RectF(c.x - 4.f, c.y - 4.f, c.x + 4.f, c.y + 4.f);
        if (hFill) ctx->FillRectangle(hr, hFill);
        if (hPen) ctx->DrawRectangle(hr, hPen, 1.5f, g_res.StrokeStyle(false));
    }
    ctx->SetTransform(old);
}

// ---------- 图标加载 ----------

static std::wstring ExeDir(HINSTANCE hInst)
{
    wchar_t exeDir[MAX_PATH] = { 0 };
    GetModuleFileNameW(hInst, exeDir, MAX_PATH);
    wchar_t* slash = wcsrchr(exeDir, L'\\');
    if (slash) *slash = 0;
    return exeDir;
}

// 启动时只加载展开按钮图标，保证左下角按钮第一时间显示；其余图标延后到首帧之后解码
static void LoadExpandIcon()
{
    g_expandBmp = g_res.LoadBitmapFromFile(ExeDir(g_hInstance) + L"\\resources\\expand.png");
}

static void LoadRestIcons()
{
    std::wstring dir = ExeDir(g_hInstance);
    for (int i = 0; i < 6; ++i) {
        std::wstring path = dir + L"\\resources\\icon\\" + kIconFiles[i];
        ComPtr<ID2D1Bitmap1> raw = g_res.LoadBitmapFromFile(path);
        g_icons[i] = g_res.ScaleBitmap(raw.Get(), 25, 25);
        g_iconsDark[i] = g_res.CreateDarkVariant(g_icons[i].Get());
    }
    for (int i = 0; i < 2; ++i) {
        std::wstring path = dir + L"\\resources\\icon\\" + kNavFiles[i];
        ComPtr<ID2D1Bitmap1> raw = g_res.LoadBitmapFromFile(path);
        g_navIcons[i] = g_res.ScaleBitmap(raw.Get(), 14, 14);
    }
    // PPT 批注模式“收起工具栏”图标（25×25，浅色工具栏用深色变体，同主工具栏图标）
    {
        ComPtr<ID2D1Bitmap1> rawCollapse =
            g_res.LoadBitmapFromFile(dir + L"\\resources\\icon\\收起工具栏.png");
        g_collapseIcon = g_res.ScaleBitmap(rawCollapse.Get(), 25, 25);
        g_collapseIconDark = g_res.CreateDarkVariant(g_collapseIcon.Get());
    }
    // 关于弹窗 Logo 改为按需加载（见 EnsureAboutLogo），关闭弹窗后即释放，不常驻内存
    // 翻页工具栏图标（ESC / 向左 / 向右），25×25，浅色工具栏用深色变体（同相机工具条）
    for (int i = 0; i < 3; ++i) {
        std::wstring path = dir + L"\\resources\\icon\\" + kPtIconFiles[i];
        ComPtr<ID2D1Bitmap1> raw = g_res.LoadBitmapFromFile(path);
        g_ptIcons[i] = g_res.ScaleBitmap(raw.Get(), 25, 25);
        g_ptIconsDark[i] = g_res.CreateDarkVariant(g_ptIcons[i].Get());
    }
    // 视频模式相机工具条图标（退出 / 拍照 / 相册）
    for (int i = 0; i < 3; ++i) {
        std::wstring path = dir + L"\\resources\\icon\\" + kCamIconFiles[i];
        ComPtr<ID2D1Bitmap1> raw = g_res.LoadBitmapFromFile(path);
        g_camIcons[i] = g_res.ScaleBitmap(raw.Get(), 25, 25);
        g_camIconsDark[i] = g_res.CreateDarkVariant(g_camIcons[i].Get());
    }
    ComPtr<ID2D1Bitmap1> rawBar = g_res.LoadBitmapFromFile(dir + L"\\resources\\bar.png");
    if (rawBar) {
        int h = (int)(300.f * rawBar->GetSize().height / rawBar->GetSize().width);
        g_barBmp = g_res.ScaleBitmap(rawBar.Get(), 300, std::max(1, h));
    }
    g_videoPopupBmp = g_res.LoadBitmapFromFile(dir + L"\\resources\\popwin.png");
    // 键盘底图与关于 Logo 均改为按需加载（见 EnsureKeyboardBmp / EnsureAboutLogo），不常驻内存
}

// 关于弹窗 Logo：打开弹窗时按需解码，关闭后由主帧惰性释放
static void EnsureAboutLogo()
{
    if (g_aboutLogo) return;
    std::wstring dir = ExeDir(g_hInstance);
    g_aboutLogo = g_res.LoadBitmapFromFile(dir + L"\\resources\\icon\\ba.png");
}

// 密码键盘底图（GDI+，独立分层窗口）：首次打开时解码，关闭后释放
static void EnsureKeyboardBmp()
{
    if (g_keyboardBmp) return;
    std::wstring dir = ExeDir(g_hInstance);
    g_keyboardBmp = Gdiplus::Bitmap::FromFile((dir + L"\\resources\\keyboard.png").c_str());
}

// 设备重建：GPU 纹理全部失效，按 CPU 侧模型/磁盘资源重建全部缓存
static void RebuildGpuContent()
{
    g_res.ReleaseDeviceResources();
    g_videoBmp.Reset();
    g_videoBmpW = g_videoBmpH = 0;
    g_committedViewCache.bmp.Reset();
    g_committedViewCache.valid = false;
    g_liveFrameCache.Reset();
    g_liveFrameCacheW = g_liveFrameCacheH = 0;
    g_photoViewCache.Reset();
    g_photoViewSource = nullptr;
    g_photoViewValid = false;
    g_splashBmp.Reset();
    g_splashW = g_splashH = 0;
    RECT rc{ 0, 0, 0, 0 };
    if (g_hBoard) GetClientRect(g_hBoard, &rc);
    int W = rc.right - rc.left, H = rc.bottom - rc.top;
    if (W > 0 && H > 0) {
        g_layerVW = W + 2 * kLayerMargin;
        g_layerVH = H + 2 * kLayerMargin;
        g_layerOX = kLayerMargin;
        g_layerOY = kLayerMargin;
        g_strokesLayer = g_renderer.CreateLayerBitmap(g_layerVW, g_layerVH);
        g_liveLayer = g_renderer.CreateLayerBitmap(g_layerVW, g_layerVH);
    }
    ReleaseClearSnapshot();
    g_thumbs.clear();
    g_thumbLru.clear();
    g_thumbFailed.clear();
    g_photoBmp.Reset();
    g_aboutLogo.Reset();
    for (auto& s : g_blurCache) { s.valid = false; s.bmp.Reset(); s.srcBmp.Reset(); }
    LoadExpandIcon();
    LoadRestIcons();
    g_lotteryImage.Reset();
    g_lotteryScaled.Reset();
    g_timerGlowSrc.Reset();
    g_timerGlowBmp.Reset();
    g_timerGlowKey.clear();
    RenderAll();
    RenderLiveStrokes();
    RenderBtnContent();
    RenderFrame(true);
}

// 启动预热：离屏把各工具菜单都打开合成一帧，一次性预热菜单圆角几何、DirectWrite
// 字形/格式、笔刷、阴影位图与各面板背景模糊缓存；主窗此时隐藏，画面不上屏可见。
// 避免首次打开某个菜单时才懒分配 GPU 资源/光栅化字形，造成首帧缺块或闪烁。
static void WarmUpMenus()
{
    if (!g_hBoard || !g_boardSurface.swapChain || g_shuttingDown) return;
    bool savedPen = g_state.penMenuOpen, savedEr = g_state.eraserMenuOpen;
    bool savedMore = g_state.moreMenuOpen, savedVideo = g_state.videoMenuOpen;
    g_state.penMenuOpen = true;
    g_state.eraserMenuOpen = true;
    g_state.moreMenuOpen = true;
    g_state.videoMenuOpen = true;
    RefreshLayout();
    RenderFrameNow();
    g_state.penMenuOpen = savedPen;
    g_state.eraserMenuOpen = savedEr;
    g_state.moreMenuOpen = savedMore;
    g_state.videoMenuOpen = savedVideo;
    RefreshLayout();
    // ComputeLayout 会把预热的临时开关误判成一次真实开/关，留下伪关闭动画与 ANIM_MENU 活跃标记；
    // 预热结束后显式清干净，避免用户第一次打开菜单时继承预热的动画状态。
    const bool restoredOpen[5] = { g_state.penMenuOpen, g_state.eraserMenuOpen,
                                   g_state.moreMenuOpen, g_state.videoMenuOpen,
                                   g_state.aboutOpen };
    UiResetMenuAnimations(restoredOpen);
    g_scheduler.SetAnimationActive(ANIM_MENU, false);
    ClearBoardFrame();
}

// ---------- 抽学号（移植自 01app-lottery.js / 01app-data.js） ----------

static const wchar_t* kLotteryMap[100] = {
    L"01", L"02", L"03", L"04", L"05", L"35", L"07", L"08", L"09", L"10",
    L"11", L"12", L"13", L"14", L"15", L"16", L"17", L"18", L"19", L"20",
    L"21", L"22", L"23", L"24", L"25", L"26", L"27", L"28", L"29", L"30",
    L"31", L"30", L"27", L"34", L"35", L"36", L"34", L"01", L"02", L"03",
    L"04", L"05", L"33", L"07", L"08", L"09", L"10", L"11", L"12", L"13",
    L"14", L"15", L"16", L"17", L"18", L"19", L"20", L"21", L"22", L"23",
    L"24", L"25", L"26", L"27", L"28", L"29", L"30", L"31", L"32", L"28",
    L"34", L"35", L"36", L"32", L"01", L"02", L"03", L"04", L"05", L"31",
    L"07", L"08", L"09", L"10", L"11", L"12", L"13", L"14", L"15", L"16",
    L"17", L"18", L"19", L"20", L"21", L"22", L"23", L"24", L"25", L"26"
};

static void SyncRemoteLottery()
{
    if (!g_remote.IsReady()) return;
    auto ascii = [](const std::wstring& value) {
        std::string out;
        out.reserve(value.size());
        for (wchar_t c : value) if (c > 0 && c < 128) out += (char)c;
        return out;
    };
    std::string json = "{\"type\":\"lottery\",\"open\":";
    json += g_state.lotteryOpen ? "true" : "false";
    if (g_state.lotteryOpen) {
        json += ",\"student\":\"" + ascii(g_state.lotteryStudent) + "\"";
        json += ",\"time\":\"" + ascii(g_state.lotteryTimeText) + "\"";
    }
    json += "}";
    g_remote.Broadcast(json);
}

static void FinalizeLottery()
{
    g_state.lotteryOpen = false;
    g_state.lotteryStudent.clear();
    g_state.lotteryTimeText.clear();
    g_lotteryClosing = false;
    if (g_hBoard) KillTimer(g_hBoard, IDT_LOTTERY_AUTO);
    g_lotteryImage.Reset();
    g_lotteryScaled.Reset();
    SyncRemoteLottery();
}

// 退出等场景立即清理，不走渐隐
static void CloseLottery() { FinalizeLottery(); }

// 正常关闭：先渐隐 180ms，结束后再真正释放图片
static void BeginLotteryClose(HWND hWnd)
{
    if (!g_state.lotteryOpen || g_lotteryClosing) return;
    g_lotteryClosing = true;
    g_lotteryFadeStart = FrameClock::NowMs();
    if (hWnd) KillTimer(hWnd, IDT_LOTTERY_AUTO);
    g_scheduler.SetAnimationActive(ANIM_LOTTERY, true);
    g_scheduler.RequestFrame(Dirty_Anim);
}

// 结果图按 max-height 70vh 预缩放一次并缓存；动画每帧 1:1 贴图，避免逐帧重采样卡顿
static void EnsureLotteryScaled(int W, int H)
{
    if (!g_lotteryImage) {
        g_lotteryScaled.Reset();
        g_lotteryScaledW = g_lotteryScaledH = 0;
        return;
    }
    D2D1_SIZE_F sz = g_lotteryImage->GetSize();
    float ar = sz.width / sz.height;
    int ih = (int)(H * 0.7f);
    int iw = (int)(ih * ar);
    if (iw > W) { iw = W; ih = (int)(iw / ar); }
    if (!g_lotteryScaled || g_lotteryScaledW != iw || g_lotteryScaledH != ih) {
        g_lotteryScaled = g_res.ScaleBitmap(g_lotteryImage.Get(), iw, ih);
        g_lotteryScaledW = iw;
        g_lotteryScaledH = ih;
    }
    // 缩放副本就绪后释放全尺寸原图，避免两张位图同时常驻
    if (g_lotteryScaled) g_lotteryImage.Reset();
}

static void RunLottery(HWND hWnd)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    int key = (st.wSecond % 10) * 10 + st.wMilliseconds / 100;
    if (key < 0 || key > 99) key = 0;
    g_state.lotteryStudent = kLotteryMap[key];

    wchar_t bin[8] = { 0 };
    for (int i = 0; i < 7; ++i)
        bin[i] = ((key >> (6 - i)) & 1) ? L'1' : L'0';
    g_state.lotteryTimeText = std::wstring(L"Time:") + bin;

    g_lotteryImage.Reset();
    g_lotteryScaled.Reset();
    std::wstring dir = ExeDir(g_hInstance);
    std::wstring path = dir + L"\\resources\\num\\" + g_state.lotteryStudent + L".png";
    g_lotteryImage = g_res.LoadBitmapFromFile(path);

    g_state.lotteryOpen = true;
    g_lotteryClosing = false;
    g_lotteryFadeStart = FrameClock::NowMs();

    RECT rc; GetClientRect(hWnd, &rc);
    EnsureLotteryScaled(rc.right - rc.left, rc.bottom - rc.top);

    SetTimer(hWnd, IDT_LOTTERY_AUTO, 1000, nullptr); // 1 秒后自动关闭
    g_scheduler.SetAnimationActive(ANIM_LOTTERY, true);
    RefreshLayout();
    RenderFrame(true);
    SyncRemoteLottery();
}

static void DrawLotteryOverlay(ID2D1DeviceContext* ctx, int W, int H)
{
    // 渐入/渐出：180ms smoothstep 透明度（QPC 绝对时间求值）
    const float kLotteryMs = 180.f;
    float el = (float)(FrameClock::NowMs() - g_lotteryFadeStart) / kLotteryMs;
    el = std::min(1.f, std::max(0.f, el));
    float a = g_lotteryClosing ? (1.f - el) : el;
    a = a * a * (3.f - 2.f * a);
    int ai = (int)std::lround(255.f * a);

    // 半透明白罩层（.number-result rgba(255,255,255,0.1)）
    if (auto* veil = g_res.SolidBrush(ColorU((unsigned char)(26 * a), 255, 255, 255)))
        ctx->FillRectangle(D2D1::RectF(0.f, 0.f, (float)W, (float)H), veil);

    // 顶栏背景 bar.png，宽 300，距顶 40px
    int barW = 300, barH = 0;
    if (g_barBmp) {
        D2D1_SIZE_F bsz = g_barBmp->GetSize();
        barH = (int)((float)barW * bsz.height / bsz.width);
        ctx->DrawBitmap(g_barBmp.Get(),
                        D2D1::RectF((W - barW) / 2.f, 40.f, (W + barW) / 2.f, 40.f + barH),
                        a, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }
    if (!g_state.lotteryTimeText.empty()) {
        g_res.DrawText(ctx, g_state.lotteryTimeText.c_str(),
                       D2D1::RectF((W - barW) / 2.f, 40.f, (W + barW) / 2.f, 40.f + barH),
                       22.f, ColorU((unsigned char)ai, 255, 255, 255));
    }

    // 结果图片：max-height 70vh，垂直居中；缩放结果缓存，逐帧仅 1:1 贴图
    if (g_lotteryScaled) {
        int iw = g_lotteryScaledW, ih = g_lotteryScaledH;
        ctx->DrawBitmap(g_lotteryScaled.Get(),
                            D2D1::RectF((W - iw) / 2.f, (H - ih) / 2.f,
                                        (W + iw) / 2.f, (H + ih) / 2.f),
                            a, D2D1_INTERPOLATION_MODE_LINEAR);
    } else if (!g_state.lotteryStudent.empty()) {
        // 图片缺失时降级为大号文字
        g_res.DrawText(ctx, g_state.lotteryStudent.c_str(),
                       D2D1::RectF(0.f, (H - 200) / 2.f, (float)W, (H + 200) / 2.f),
                       120.f, ColorU((unsigned char)ai, 255, 255, 255));
    }
}

// ---------- 计时器全屏覆盖层（移植自 timer.html；纯黑底 + #719EFF 发光文字） ----------

static void TimerAlertStop()
{
    PlaySoundW(nullptr, nullptr, 0);
}

static void TimerAlertPlay()
{
    if (g_timerAlertPath.empty()) {
        g_timerAlertPath = ExeDir(g_hInstance) + L"\\resources\\timer-alert.wav";
        if (GetFileAttributesW(g_timerAlertPath.c_str()) == INVALID_FILE_ATTRIBUTES)
            g_timerAlertPath.clear();
    }
    if (g_timerAlertPath.empty()) return;
    PlaySoundW(g_timerAlertPath.c_str(), nullptr,
               SND_FILENAME | SND_ASYNC | SND_LOOP);
}

static void UpdateTimerClockText()
{
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t buf[16];
    swprintf_s(buf, L"%02d:%02d", t.wHour, t.wMinute);
    g_timerText = buf;
}

static void BuildTimerCountdownText()
{
    double remain = g_timerEndMs - FrameClock::NowMs();
    if (remain < 0) remain = 0;
    int totalSec = (int)std::ceil(remain / 1000.0);
    int h = totalSec / 3600, m = (totalSec % 3600) / 60, s = totalSec % 60;
    wchar_t buf[24];
    if (h > 0) swprintf_s(buf, L"%02d:%02d:%02d", h, m, s);
    else       swprintf_s(buf, L"%02d:%02d", m, s);
    g_timerText = buf;
}

static void OpenTimer(HWND hWnd)
{
    CloseMenus();
    g_state.aboutOpen = false;
    g_state.timerOpen = true;
    g_state.timerModalOpen = false;
    g_state.timerRunning = false;
    g_state.timerFinished = false;
    g_state.timerMin = 1;
    g_state.timerSec = 0;
    g_state.timerPickerOpen = false;
    g_state.timerPickerTarget = 0;
    UpdateTimerClockText();
    SetTimer(g_hBoard, IDT_TIMER_TICK, 1000, nullptr); // 空闲时钟节拍
    RefreshLayout();
    RenderFrame(true);
}

static void CloseTimer()
{
    TimerAlertStop();
    if (g_hBoard) KillTimer(g_hBoard, IDT_TIMER_TICK);
    g_state.timerOpen = false;
    g_state.timerModalOpen = false;
    g_state.timerRunning = false;
    g_state.timerFinished = false;
    g_state.timerPickerOpen = false;
    g_timerGlowSrc.Reset();
    g_timerGlowBmp.Reset();
    g_timerGlowKey.clear();
}

static void StartTimer()
{
    int totalMs = (g_state.timerMin * 60 + g_state.timerSec) * 1000;
    if (totalMs <= 0) return; // 0 时长：忽略（弹窗内可再调节）
    g_state.timerModalOpen = false;
    g_state.timerPickerOpen = false;
    g_state.timerRunning = true;
    g_state.timerFinished = false;
    g_timerEndMs = FrameClock::NowMs() + totalMs;
    BuildTimerCountdownText();
    SetTimer(g_hBoard, IDT_TIMER_TICK, 200, nullptr);
    RefreshLayout();
    RenderFrame(true);
}

static void StopTimer()
{
    g_state.timerRunning = false;
    g_state.timerFinished = false;
    TimerAlertStop();
    UpdateTimerClockText();
    SetTimer(g_hBoard, IDT_TIMER_TICK, 1000, nullptr); // 回到空闲时钟节拍
    RefreshLayout();
    RenderFrame(true);
}

static void FinishTimer()
{
    if (g_hBoard) KillTimer(g_hBoard, IDT_TIMER_TICK);
    g_state.timerRunning = false;
    g_state.timerFinished = true;
    g_timerFlashStart = FrameClock::NowMs();
    g_timerText = L"00:00";
    TimerAlertPlay();
    SetTimer(g_hBoard, IDT_TIMER_TICK, 200, nullptr); // 驱动结束闪烁刷新
    RefreshLayout();
    RenderFrame(true);
}

static void StopFlash()
{
    TimerAlertStop();
    g_state.timerFinished = false;
    UpdateTimerClockText();
    SetTimer(g_hBoard, IDT_TIMER_TICK, 1000, nullptr); // 回到空闲时钟节拍
    RefreshLayout();
    RenderFrame(true);
}

static void TimerMainAction(HWND /*hWnd*/)
{
    if (g_state.timerFinished) { StopFlash(); return; }
    if (g_state.timerRunning)  { StopTimer(); return; }
    g_state.timerModalOpen = true;
    RefreshLayout();
    RenderFrame(true);
}

static void TimerAdjust(bool isMin, int delta)
{
    if (isMin) g_state.timerMin = std::clamp(g_state.timerMin + delta, 0, 150);
    else       g_state.timerSec = std::clamp(g_state.timerSec + delta, 0, 60);
    RefreshLayout();
    RenderFrame(true);
}

static void OpenPicker(int target)
{
    g_state.timerPickerTarget = target;
    g_state.timerPickerOpen = true;
    RefreshLayout();
    RenderFrame(true);
}

static void ClosePicker()
{
    g_state.timerPickerOpen = false;
    RefreshLayout();
    RenderFrame(true);
}

static void PickValue(int value)
{
    if (g_state.timerPickerTarget == 0)
        g_state.timerMin = std::clamp(value, 0, 150);
    else
        g_state.timerSec = std::clamp(value, 0, 60);
    g_state.timerPickerOpen = false;
    RefreshLayout();
    RenderFrame(true);
}

static void TimerTick()
{
    if (g_state.timerRunning) {
        if (g_timerEndMs - FrameClock::NowMs() <= 0) { FinishTimer(); return; }
        BuildTimerCountdownText();
        RenderFrame(false);
    } else if (g_state.timerFinished) {
        RenderFrame(false); // 闪烁由绘制层按绝对时间求值，节拍仅维持刷新
    } else {
        // 空闲时钟：每分钟刷新一次显示
        UpdateTimerClockText();
        RenderFrame(false);
    }
}

static float TimerTextSize(int W, int H)
{
    float size = std::min((float)W / 6.5f, (float)H * 0.28f);
    return std::clamp(size, 64.f, 220.f);
}

// 辉光离屏缓存：文字先绘入透明层再高斯模糊，作为同色微弱辉光垫在清晰文字下方。
// 注意：必须在主表面 BeginDraw 周期之外调用（模糊收尾会 ClearTarget），由 RenderFrameNow 预生成。
static void EnsureTimerGlow(const std::wstring& text, float size, const ColorU& color, float spacingEm)
{
    std::wstring key = text + L"|" + std::to_wstring((int)size) + L"|" +
                       std::to_wstring(color.r) + L"|" + std::to_wstring(color.g) + L"|" +
                       std::to_wstring(color.b);
    if (g_timerGlowBmp && g_timerGlowKey == key) return;
    g_timerGlowSrc.Reset();
    g_timerGlowBmp.Reset();
    g_timerGlowKey.clear();

    float tw = 0, th = 0;
    if (!g_res.MeasureTextSpaced(text.c_str(), size, spacingEm, &tw, &th)) return;
    int pad = (int)std::ceil(size * 0.25f);
    int w = (int)std::ceil(tw) + pad * 2;
    int h = (int)std::ceil(th) + pad * 2;
    if (w <= 0 || h <= 0) return;
    g_timerGlowSrc = g_renderer.CreateLayerBitmap(w, h);
    if (!g_timerGlowSrc) return;
    g_renderer.BeginLayerDraw(g_timerGlowSrc.Get());
    ID2D1DeviceContext* c = g_renderer.Ctx();
    c->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
    D2D1_RECT_F rc = D2D1::RectF((float)pad, (float)pad, (float)(w - pad), (float)(h - pad));
    g_res.DrawTextSpaced(c, text.c_str(), rc, size, color, spacingEm);
    g_renderer.EndLayerDraw();
    g_renderer.ClearTarget();
    g_timerGlowBmp = g_res.ApplyGaussianBlur(g_timerGlowSrc.Get(), size * 0.08f, 1.0f);
    g_timerGlowW = w;
    g_timerGlowH = h;
    g_timerGlowKey = key;
}

static void DrawTimerButton(ID2D1DeviceContext* ctx, const Rect& r, const wchar_t* label,
                            bool /*primary*/)
{
    // 退出按钮与主按钮使用相同背景色
    UiFillRound(ctx, &g_res, r, 28.f, ColorU(38, 113, 158, 255));
    UiStrokeRound(ctx, &g_res, r, 28.f, kTimerAccentDim, 1.5f);
    g_res.DrawTextSpaced(ctx, label, ToRectF(r), 20.f, kTimerAccent, 0.05f);
}

static void DrawTimerInputBox(ID2D1DeviceContext* ctx, const Rect& r, const wchar_t* text)
{
    UiFillRound(ctx, &g_res, r, 16.f, kTimerInput);
    UiStrokeRound(ctx, &g_res, r, 16.f, kTimerAccentDim, 1.5f);
    g_res.DrawTextSpaced(ctx, text, ToRectF(r), 34.f, kTimerAccent, 0.05f);
}

static void DrawTimerArrow(ID2D1DeviceContext* ctx, const Rect& r, const wchar_t* glyph)
{
    UiFillRound(ctx, &g_res, r, 10.f, ColorU(20, 113, 158, 255));
    UiStrokeRound(ctx, &g_res, r, 10.f, kTimerAccentDim, 1.f);
    g_res.DrawText(ctx, glyph, ToRectF(r), 16.f, kTimerAccent);
}

static void DrawTimerModal(ID2D1DeviceContext* ctx)
{
    Rect m = g_layout.timerModalR;
    // 半透明黑遮罩
    if (auto* veil = g_res.SolidBrush(ColorU(180, 0, 0, 0)))
        ctx->FillRectangle(ToRectF(g_layout.timerR), veil);

    UiFillRound(ctx, &g_res, m, 24.f, kTimerPanel);
    UiStrokeRound(ctx, &g_res, m, 24.f, kTimerAccentDim, 1.5f);

    // 标题：面板顶部水平居中
    g_res.DrawText(ctx, L"设置计时",
                   D2D1::RectF((float)m.x, (float)(m.y + 28),
                               (float)(m.x + m.w), (float)(m.y + 28 + 34)),
                   24.f, kTimerAccent);

    wchar_t minBuf[8], secBuf[8];
    swprintf_s(minBuf, L"%02d", g_state.timerMin);
    swprintf_s(secBuf, L"%02d", g_state.timerSec);
    DrawTimerInputBox(ctx, g_layout.timerMinBox, minBuf);
    DrawTimerInputBox(ctx, g_layout.timerSecBox, secBuf);

    // 分钟 / 秒标签：各自水平居中于对应数值框正上方
    Rect minLab{ g_layout.timerMinBox.x, g_layout.timerMinBox.y - 24,
                 g_layout.timerMinBox.w, 18 };
    Rect secLab{ g_layout.timerSecBox.x, g_layout.timerSecBox.y - 24,
                 g_layout.timerSecBox.w, 18 };
    g_res.DrawText(ctx, L"分钟", ToRectF(minLab), 13.f, kTimerAccentDim);
    g_res.DrawText(ctx, L"秒", ToRectF(secLab), 13.f, kTimerAccentDim);

    // 冒号分隔
    Rect sep{ g_layout.timerMinBox.x + g_layout.timerMinBox.w, g_layout.timerMinBox.y,
              g_layout.timerSecBox.x - (g_layout.timerMinBox.x + g_layout.timerMinBox.w),
              g_layout.timerMinBox.h };
    g_res.DrawText(ctx, L":", ToRectF(sep), 34.f, kTimerAccentDim);

    DrawTimerArrow(ctx, g_layout.timerMinUp, L"▲");
    DrawTimerArrow(ctx, g_layout.timerMinDown, L"▼");
    DrawTimerArrow(ctx, g_layout.timerSecUp, L"▲");
    DrawTimerArrow(ctx, g_layout.timerSecDown, L"▼");

    DrawTimerButton(ctx, g_layout.timerModalCancel, L"取消", false);
    DrawTimerButton(ctx, g_layout.timerModalStart, L"开始", true);
}

static void DrawTimerPicker(ID2D1DeviceContext* ctx)
{
    Rect p = g_layout.timerPickerR;
    // 遮罩
    if (auto* veil = g_res.SolidBrush(ColorU(200, 0, 0, 0)))
        ctx->FillRectangle(ToRectF(g_layout.timerR), veil);

    UiFillRound(ctx, &g_res, p, 20.f, kTimerPanel);
    UiStrokeRound(ctx, &g_res, p, 20.f, kTimerAccentDim, 1.5f);

    std::wstring title = g_state.timerPickerTarget == 0 ? L"选择分钟" : L"选择秒(0-60)";
    g_res.DrawText(ctx, title.c_str(),
                   D2D1::RectF((float)p.x, (float)(p.y + 24),
                               (float)(p.x + p.w), (float)(p.y + 24 + 34)),
                   20.f, kTimerAccent);

    for (size_t i = 0; i < g_layout.timerPickerBtns.size(); ++i) {
        Rect b = g_layout.timerPickerBtns[i];
        UiFillRound(ctx, &g_res, b, 12.f, ColorU(20, 113, 158, 255));
        UiStrokeRound(ctx, &g_res, b, 12.f, kTimerAccentDim, 1.f);
        wchar_t buf[8];
        swprintf_s(buf, L"%d", g_layout.timerPickerValues[i]);
        g_res.DrawText(ctx, buf, ToRectF(b), 20.f, kTimerAccent);
    }
}


static void DrawTimerOverlay(ID2D1DeviceContext* ctx, int W, int H)
{
    // 纯黑背景（移除镂空/背景图/描边）
    if (auto* bg = g_res.SolidBrush(ColorU(255, 0, 0, 0)))
        ctx->FillRectangle(D2D1::RectF(0.f, 0.f, (float)W, (float)H), bg);

    float size = TimerTextSize(W, H);
    const float spacingEm = 0.06f;

    // 结束闪烁：文字以 1Hz 明暗交替（背景保持纯黑）
    float textAlpha = 1.f;
    if (g_state.timerFinished) {
        double t = (FrameClock::NowMs() - g_timerFlashStart) / 1000.0;
        textAlpha = (std::fmod(t, 1.0) < 0.5) ? 1.f : 0.25f;
    }

    D2D1_RECT_F textRc = D2D1::RectF(0.f, (float)H * 0.24f, (float)W, (float)H * 0.66f);

    if (g_timerGlowBmp) {
        float gw = (float)g_timerGlowW, gh = (float)g_timerGlowH;
        float gx = textRc.left + (textRc.right - textRc.left - gw) / 2.f;
        float gy = textRc.top + (textRc.bottom - textRc.top - gh) / 2.f;
        // 辉光轻微增强但仍保持含蓄
        ctx->DrawBitmap(g_timerGlowBmp.Get(),
                        D2D1::RectF(gx, gy, gx + gw, gy + gh), 0.45f * textAlpha,
                        D2D1_INTERPOLATION_MODE_LINEAR);
    }
    g_res.DrawTextSpaced(ctx, g_timerText.c_str(), textRc, size,
                         MulAlphaU(kTimerAccent, textAlpha), spacingEm);

    const wchar_t* mainLabel = L"计时器";
    if (g_state.timerFinished) mainLabel = L"停止闪动";
    else if (g_state.timerRunning) mainLabel = L"结束计时";

    // 退出按钮在主按钮左侧
    DrawTimerButton(ctx, g_layout.timerExitBtn, L"退出", false);
    DrawTimerButton(ctx, g_layout.timerMainBtn, mainLabel, true);

    if (g_layout.timerModalVisible) DrawTimerModal(ctx);
    if (g_layout.timerPickerVisible) DrawTimerPicker(ctx);
}

// ---------- 退出密码验证键盘（独立分层窗口，GDI+ 渲染，与主渲染设备隔离） ----------

struct KeyRegion { wchar_t key; int x1, y1, x2, y2; };
static const KeyRegion kKeyRegions[] = {
    { L'1',  61, 214, 216, 266 }, { L'2', 221, 124, 380, 266 }, { L'3', 385, 214, 539, 266 },
    { L'4',  61, 271, 216, 323 }, { L'5', 221, 271, 380, 323 }, { L'6', 385, 271, 540, 323 },
    { L'7',  61, 328, 216, 380 }, { L'8', 221, 328, 380, 380 }, { L'9', 385, 328, 540, 380 },
    { L'0',  61, 385, 216, 438 },
};
static const Rect kKeyClose{ 430, 40, 130, 40 };
static const Rect kKeyDisplay{ 69, 86, 531 - 69, 169 - 86 };

// GDI+ 私有字体集合（仅键盘窗口文字使用）
static Gdiplus::PrivateFontCollection* EnsureGdipFonts()
{
    if (g_gdipFonts) return g_gdipFonts;
    g_gdipFonts = new Gdiplus::PrivateFontCollection();
    wchar_t localAppData[MAX_PATH] = { 0 };
    GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
    std::wstring candidates[3];
    candidates[0] = std::wstring(localAppData) + L"\\Microsoft\\Windows\\Fonts\\HarmonyOS_Sans_SC_Bold.ttf";
    candidates[1] = std::wstring(localAppData) + L"\\Microsoft\\Windows\\Fonts\\HarmonyOS_Sans_SC_Bold_0.ttf";
    candidates[2] = L"C:\\Windows\\Fonts\\HarmonyOS_Sans_SC_Bold.ttf";
    for (const auto& p : candidates) {
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES &&
            g_gdipFonts->AddFontFile(p.c_str()) == Gdiplus::Ok)
            break;
    }
    return g_gdipFonts;
}

static void NotifyWrongCode()
{
    if (!g_tray.hWnd) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hBoard;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    lstrcpynW(nid.szInfoTitle, L"提示", ARRAYSIZE(nid.szInfoTitle));
    lstrcpynW(nid.szInfo, L"密码错误，已取消退出", ARRAYSIZE(nid.szInfo));
    nid.dwInfoFlags = NIIF_WARNING;
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

static void OpenKeyboard()
{
    g_keyboardOpen = true;
    g_keyboardInput.clear();
    EnsureKeyboardBmp();
    if (!g_hKeyboard && g_hInstance) {
        RECT wa; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        g_hKeyboard = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"iBoardKeyboard", L"", WS_POPUP,
            wa.right - 600, wa.bottom - 529, 600, 529,
            nullptr, nullptr, g_hInstance, nullptr);
    }
    if (g_hKeyboard) {
        RenderKeyboard();
        ShowWindow(g_hKeyboard, SW_SHOW);
        SetWindowPos(g_hKeyboard, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

static void CloseKeyboard()
{
    g_keyboardOpen = false;
    g_keyboardInput.clear();
    // 关闭键盘后释放 GDI+ 底图，下次打开再按需解码
    delete g_keyboardBmp; g_keyboardBmp = nullptr;
    if (g_hKeyboard) ShowWindow(g_hKeyboard, SW_HIDE);
}

// 返回 true 表示点击被键盘消费；坐标为键盘窗口本地坐标（600×529）
static bool HandleKeyboardClick(int x, int y)
{
    if (!g_keyboardOpen) return false;
    if (kKeyClose.Contains(x, y)) { CloseKeyboard(); return true; }

    for (const auto& k : kKeyRegions) {
        if (x >= k.x1 && x <= k.x2 && y >= k.y1 && y <= k.y2) {
            if (g_keyboardInput.size() < 4) g_keyboardInput.push_back(k.key);
            RenderKeyboard();
            return true;
        }
    }
    // 确认按钮：221,385-540,438
    if (x >= 221 && x <= 540 && y >= 385 && y <= 438) {
        if (g_keyboardInput == kExitCode) {
            BeginShutdown();
        } else {
            CloseKeyboard();
            NotifyWrongCode();
        }
        return true;
    }
    return true; // 面板内点击一律消费，不穿透到下层
}

// 键盘窗口自身渲染：600×529 DIB 上绘制键盘图与已输入文字，UpdateLayeredWindow 上屏
static void RenderKeyboard()
{
    if (!g_hKeyboard) return;
    const int W = 600, H = 529;
    if (!g_kbDibDC) {
        g_kbDibDC = CreateCompatibleDC(NULL);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        g_kbDibBmp = CreateDIBSection(g_kbDibDC, &bi, DIB_RGB_COLORS, &g_kbDibBits, nullptr, 0);
        SelectObject(g_kbDibDC, g_kbDibBmp);
    }
    Gdiplus::Bitmap frame(W, H, W * 4, PixelFormat32bppPARGB, (BYTE*)g_kbDibBits);
    Gdiplus::Graphics g(&frame);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    g.Clear(Gdiplus::Color(0, 0, 0, 0));
    if (g_keyboardBmp) {
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.DrawImage(g_keyboardBmp, Gdiplus::Rect(0, 0, W, H),
                    0, 0, g_keyboardBmp->GetWidth(), g_keyboardBmp->GetHeight(),
                    Gdiplus::UnitPixel);
    }
    if (!g_keyboardInput.empty()) {
        static Gdiplus::FontFamily* kf = nullptr;
        static bool kfChecked = false;
        if (!kfChecked) {
            kfChecked = true;
            kf = new Gdiplus::FontFamily(L"HarmonyOS Sans SC Bold", EnsureGdipFonts());
            if (!kf->IsAvailable()) { delete kf; kf = new Gdiplus::FontFamily(L"HarmonyOS Sans SC", EnsureGdipFonts()); }
        }
        Gdiplus::FontFamily fallbackFam(L"Microsoft YaHei");
        const Gdiplus::FontFamily* fam = kf->IsAvailable() ? kf : &fallbackFam;
        Gdiplus::Font font(fam, 30.f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::SolidBrush txt(Gdiplus::Color(255, 56, 57, 60));
        Gdiplus::StringFormat fmt;
        fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
        fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        g.DrawString(g_keyboardInput.c_str(), -1, &font,
                     Gdiplus::RectF((float)kKeyDisplay.x, (float)kKeyDisplay.y,
                                    (float)kKeyDisplay.w, (float)kKeyDisplay.h),
                     &fmt, &txt);
    }
    g.Flush(Gdiplus::FlushIntentionSync);
    SIZE size{ W, H };
    POINT org{ 0, 0 }, src{ 0, 0 };
    BLENDFUNCTION blend{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(g_hKeyboard, nullptr, nullptr, &size, g_kbDibDC, &src, 0, &blend, ULW_ALPHA);
}

LRESULT CALLBACK KeyboardProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_LBUTTONDOWN: {
        POINT p{ LOWORD(lParam), HIWORD(lParam) };
        HandleKeyboardClick(p.x, p.y);
        return 0;
    }
    case WM_DESTROY:
        return 0;
    default:
        return DefWindowProc(hWnd, message, wParam, lParam);
    }
}

// ---------- 托盘图标 ----------

static void LoadTrayIcon()
{
    std::wstring dir = ExeDir(g_hInstance);
    std::wstring path = dir + L"\\resources\\tray-icon.ico";
    g_trayIcon = (HICON)LoadImageW(nullptr, path.c_str(), IMAGE_ICON, 16, 16,
                                   LR_LOADFROMFILE | LR_DEFAULTCOLOR);
    if (!g_trayIcon) g_trayIcon = LoadIcon(g_hInstance, MAKEINTRESOURCEW(IDI_ICON1));
    if (!g_trayIcon) g_trayIcon = LoadIconW(nullptr, IDI_APPLICATION);
}

static int g_trayRetries = 0;
static void AddTray(HWND hWnd)
{
    if (!g_trayMenu) {
        g_trayMenu = CreatePopupMenu();
        AppendMenuW(g_trayMenu, MF_STRING, IDM_RESTART, L"重启程序");
        AppendMenuW(g_trayMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(g_trayMenu, MF_STRING, IDM_TRAY_EXIT, L"退出白板");
    }

    ZeroMemory(&g_tray, sizeof(g_tray));
    g_tray.cbSize = sizeof(g_tray);
    g_tray.hWnd = hWnd;
    g_tray.uID = 1;
    g_tray.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    g_tray.uCallbackMessage = WM_TRAYICON;
    g_tray.hIcon = g_trayIcon;
    lstrcpynW(g_tray.szTip, L"iBoard 白板", ARRAYSIZE(g_tray.szTip));
    // 先清掉可能残留的同 ID 托盘项，再新增；任务栏尚未就绪时 NIM_ADD 会失败，
    // 延迟重试若干次，避免启动后托盘图标经常缺失。
    Shell_NotifyIconW(NIM_DELETE, &g_tray);
    BOOL ok = Shell_NotifyIconW(NIM_ADD, &g_tray);
    if (ok) {
        g_trayRetries = 0;
        KillTimer(hWnd, IDT_TRAY_RETRY);
    } else if (g_trayRetries < 5) {
        ++g_trayRetries;
        SetTimer(hWnd, IDT_TRAY_RETRY, 600, nullptr);
    }
}

static void RemoveTray()
{
    Shell_NotifyIconW(NIM_DELETE, &g_tray);
    if (g_trayMenu) { DestroyMenu(g_trayMenu); g_trayMenu = nullptr; }
    if (g_trayIcon) { DestroyIcon(g_trayIcon); g_trayIcon = nullptr; }
}

static void RestartApp()
{
    wchar_t exePath[MAX_PATH] = { 0 };
    GetModuleFileNameW(g_hInstance, exePath, MAX_PATH);
    RemoveTray();
    // 先释放单实例互斥量，避免新进程被重复运行检测挡掉
    if (g_hMutex) { CloseHandle(g_hMutex); g_hMutex = nullptr; }
    ShellExecuteW(nullptr, L"open", exePath, nullptr, nullptr, SW_SHOWNORMAL);
    BeginShutdown();
}

// ---------- 统一退出 ----------

// 幂等关闭流程：立即拒绝新输入与动画，停止全部定时器/帧等待，移除托盘，
// 销毁窗口（其 WM_DESTROY 不重复触发），GPU/COM 资源在消息循环结束后统一释放。
static void BeginShutdown()
{
    if (g_shuttingDown) return;
    g_shuttingDown = true;

    // 先摘离低级键盘钩子，避免退出过程中再有回调访问已释放资源
    if (g_kbLLHook) { UnhookWindowsHookEx(g_kbLLHook); g_kbLLHook = nullptr; }

    // 1. 立即拒绝新的输入和动画请求
    g_scheduler.Reset();
    StopSplash();
    // 停止摄像头采集线程，避免后台线程继续访问渲染资源
    g_camera.Stop();
    // 2. 停止所有 timer（不再有回调访问窗口/渲染器）
    if (g_hBoard) {
        KillTimer(g_hBoard, IDT_DEFER_LOAD);
        KillTimer(g_hBoard, IDT_LOTTERY_AUTO);
        KillTimer(g_hBoard, IDT_BTN_TOPMOST);
        KillTimer(g_hBoard, IDT_TRAY_RETRY);
        KillTimer(g_hBoard, IDT_PAGE_TURN_CHECK);
        KillTimer(g_hBoard, IDT_PPT_EXIT_COLLAPSE);
        KillTimer(g_hBoard, IDT_PPT_SLIDE_RETRY);
        KillTimer(g_hBoard, IDT_FOCUS_CHECK);
        KillTimer(g_hBoard, IDT_PPT_EXIT_CHECK);
        KillTimer(g_hBoard, IDT_TIMER_TICK);
        KillTimer(g_hBoard, IDT_VIDEO_POLL);
    }
    // 3. 帧等待对象随表面销毁，无需另行注销
    g_zorder.Uninstall();
    // 4. 移除托盘图标
    RemoveTray();
    CloseLottery();
    CloseTimer();
    // 5. 关闭键盘、展开按钮、覆盖窗和主窗口（顺序销毁，不重复 DestroyWindow）
    if (g_hKeyboard) { DestroyWindow(g_hKeyboard); g_hKeyboard = nullptr; }
    DestroyAllOverlays();
    if (g_hBtn)      { DestroyWindow(g_hBtn);      g_hBtn = nullptr; }
    if (g_hBoard)    { DestroyWindow(g_hBoard);    g_hBoard = nullptr; }
    // 6-9. DComp/D2D/D3D/COM 等资源在消息循环结束后的统一清理阶段释放
    // 10. 结束消息循环
    PostQuitMessage(0);
}

// ---------- Pointer 多指输入 ----------

static POINT PointerClientPoint(HWND hWnd, UINT32 id, POINTER_INFO* outInfo = nullptr)
{
    if (IsVirtualPointer(id)) {
        auto it = g_virtualPointers.find(id);
        if (it == g_virtualPointers.end()) return POINT{};
        if (outInfo) {
            *outInfo = POINTER_INFO{};
            outInfo->pointerType = PT_TOUCH;
            outInfo->pointerId = id;
            outInfo->ptPixelLocation = it->second;
            outInfo->pointerFlags = POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        }
        return it->second;
    }
    POINTER_INFO pi{};
    POINT p{};
    if (GetPointerInfo(id, &pi)) {
        p = pi.ptPixelLocation;
        ScreenToClient(hWnd, &p);
        if (outInfo) *outInfo = pi;
    }
    return p;
}

// 补入本次消息之前已合并在指针历史中的中间采样（历史按最新→最旧排序），
// 避免一帧合并多个采样时只取最新点、中间段被跳过，导致笔迹跟不上触点。
// ---------- 原始触控 HID 直读 ----------
// 注册 Touch Screen (0x0D/0x04) 与 Pen (0x0D/0x02) 原始输入后，WM_INPUT 直接携带
// HID 报告到达，跳过 WM_TOUCH 手势识别、长按判定与系统内置平滑重滤波。
// 采样点经卡尔曼滤波后直接喂入活动笔画会话；无会话的触点（UI 点击等）仍由
// WM_POINTER 路径处理，两套路径按会话绑定关系自动去重。

struct RawDeviceCaps {
    PHIDP_PREPARSED_DATA pp = nullptr; // malloc 持有，退出时统一释放
    LONG xMin = 0, xMax = 0, yMin = 0, yMax = 0;
    bool hasContactId = false;
    bool valid = false;
};
static std::unordered_map<HANDLE, RawDeviceCaps> g_rawCaps;

static const RawDeviceCaps* GetRawCaps(HANDLE dev)
{
    auto it = g_rawCaps.find(dev);
    if (it != g_rawCaps.end()) return it->second.valid ? &it->second : nullptr;
    RawDeviceCaps rc{};
    UINT size = 0;
    GetRawInputDeviceInfoW(dev, RIDI_PREPARSEDDATA, nullptr, &size);
    if (size) {
        rc.pp = (PHIDP_PREPARSED_DATA)malloc(size);
        if (rc.pp && GetRawInputDeviceInfoW(dev, RIDI_PREPARSEDDATA, rc.pp, &size) == size) {
            HIDP_CAPS caps{};
            if (HidP_GetCaps(rc.pp, &caps) == HIDP_STATUS_SUCCESS) {
                USHORT n = caps.NumberInputValueCaps;
                std::vector<HIDP_VALUE_CAPS> vc(n);
                if (HidP_GetValueCaps(HidP_Input, vc.data(), &n, rc.pp) == HIDP_STATUS_SUCCESS) {
                    for (USHORT i = 0; i < n; ++i) {
                        // X/Y 在 Generic Desktop 页（0x01），Contact ID 在 Digitizer 页（0x0D）
                        if (vc[i].UsagePage == 0x01 && vc[i].NotRange.Usage == 0x30) {
                            rc.xMin = vc[i].LogicalMin; rc.xMax = vc[i].LogicalMax;
                        } else if (vc[i].UsagePage == 0x01 && vc[i].NotRange.Usage == 0x31) {
                            rc.yMin = vc[i].LogicalMin; rc.yMax = vc[i].LogicalMax;
                        } else if (vc[i].UsagePage == 0x0D && vc[i].NotRange.Usage == 0x51) {
                            rc.hasContactId = true;
                        }
                    }
                }
                rc.valid = (rc.xMax > rc.xMin) && (rc.yMax > rc.yMin);
            }
        }
        if (!rc.valid && rc.pp) { free(rc.pp); rc.pp = nullptr; }
    }
    auto res = g_rawCaps.emplace(dev, rc);
    return res.first->second.valid ? &res.first->second : nullptr;
}

// 原始点直接喂入绑定笔画；One Euro 结果只进入预测历史，不阻塞真实笔迹上屏。
// 笔画提交仍交给 WM_POINTERUP，确保 Tip Up 缺包时也能可靠收尾。
static void FeedRawPoint(UINT32 cid, Pt logical, bool tipDown)
{
    RawTouchState& rt = g_rawTouch[cid];
    if (!tipDown) {
        rt.filter.Reset();
        rt.fitPts.clear();
        rt.fitTimes.clear();
        rt.rawPts.clear();
        rt.rawTimes.clear();
        rt.bound = false;
        rt.hasPred = false;
        rt.hasPrevPred = false;
        g_rawTouch.erase(cid);
        return;
    }
    double sampleT = FrameClock::NowSec();
    const bool usePrediction = UseInkPrediction();
    if (usePrediction) {
        Pt filtered = rt.filter.Update(logical, sampleT);
        AddCurveSample(rt.fitPts, rt.fitTimes, filtered, sampleT);
        AddCurveSample(rt.rawPts, rt.rawTimes, logical, sampleT);
    } else {
        rt.hasPred = false;
        rt.hasPrevPred = false;
        rt.fitPts.clear();
        rt.fitTimes.clear();
        rt.rawPts.clear();
        rt.rawTimes.clear();
    }
    if (!rt.bound) {
        // 会话尚未建立时先保留滤波历史，下一份报告再绑定，绝不创建空会话。
        float best = 40.f;
        UINT32 bestId = 0;
        for (const auto& kv : g_pointerSessions) {
            if (kv.second.rawFed) continue;
            if (!kv.second.stroke && !kv.second.erasing) continue;
            float d = DistPt(kv.second.last, logical);
            if (d < best) { best = d; bestId = kv.first; }
        }
        if (!bestId) {
            rt.bound = false;
            rt.hasPred = false;
            return;
        }
        auto& s = g_pointerSessions[bestId];
        // WM_POINTERDOWN 的首点已在活动层中；后续只追加 Raw HID 的真实新段。
        s.rawFed = true;
        s.rawCid = cid;
        rt.bound = true;
        rt.boundPtr = bestId;
    }
    auto it = g_pointerSessions.find(rt.boundPtr);
    if (it == g_pointerSessions.end()) { rt.bound = false; rt.hasPred = false; return; }
    auto& session = it->second;
    if (session.stroke) {
        // 合并亚像素/极近距离采样，避免慢写时高频点把贝塞尔尾部和抗锯齿撑碎。
        if (session.stroke->pts.empty() || DistPt(session.stroke->pts.back(), logical) > 0.5f) {
            session.stroke->pts.push_back(logical);
            session.last = logical;
        }
        if (usePrediction) {
            rt.prevPred = rt.pred;
            rt.hasPrevPred = rt.hasPred;
            rt.pred = AdaptiveTouchPrediction(rt.rawPts, rt.rawTimes, logical);
            rt.hasPred = true;
        }
        MarkLiveImmediatePending();
    } else if (session.erasing) {
        const float eraseRadius = EffEraseRadius(session.eraserRadius);
        auto seg = DenseSeg(session.last, logical, (std::max)(2.f, eraseRadius * 0.4f));
        session.erasePath.insert(session.erasePath.end(), seg.begin(), seg.end());
        QueueErasePoints(seg, eraseRadius);
        auto ents = EraseStrokesLive(g_state, seg, eraseRadius);
        session.eraseEntries.insert(session.eraseEntries.end(), ents.begin(), ents.end());
        session.last = logical;
        g_scheduler.RequestFrame(Dirty_Strokes);
        RemoteSyncSoon();
    }
}

static void HandleRawTouchInput(HRAWINPUT hRaw)
{
    UINT size = 0;
    GetRawInputData(hRaw, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER));
    if (!size) return;
    std::vector<BYTE> buf(size);
    if (GetRawInputData(hRaw, RID_INPUT, buf.data(), &size, sizeof(RAWINPUTHEADER)) != size)
        return;
    RAWINPUT* raw = (RAWINPUT*)buf.data();
    if (raw->header.dwType != RIM_TYPEHID) return;
    const RawDeviceCaps* rc = GetRawCaps(raw->header.hDevice);
    if (!rc) return;

    int SW = GetSystemMetrics(SM_CXSCREEN), SH = GetSystemMetrics(SM_CYSCREEN);
    char* report = (char*)raw->data.hid.bRawData;
    for (DWORD i = 0; i < raw->data.hid.dwCount; ++i, report += raw->data.hid.dwSizeHid) {
        ULONG len = raw->data.hid.dwSizeHid;
        ULONG x = 0, y = 0, cid = 0;
        if (HidP_GetUsageValue(HidP_Input, 0x01, 0, 0x30, &x, rc->pp, report, len) != HIDP_STATUS_SUCCESS)
            continue;
        if (HidP_GetUsageValue(HidP_Input, 0x01, 0, 0x31, &y, rc->pp, report, len) != HIDP_STATUS_SUCCESS)
            continue;
        if (rc->hasContactId)
            HidP_GetUsageValue(HidP_Input, 0x0D, 0, 0x51, &cid, rc->pp, report, len);
        // Tip Switch (0x0D/0x42) 在按钮列表中出现即为触点按下
        USAGE usages[16]; ULONG ulen = 16;
        bool tip = false;
        if (HidP_GetUsages(HidP_Input, 0x0D, 0, usages, &ulen, rc->pp, report, len) == HIDP_STATUS_SUCCESS)
            for (ULONG u = 0; u < ulen; ++u)
                if (usages[u] == 0x42) { tip = true; break; }
        // 逻辑坐标 → 主屏像素 → 客户区 → 画布逻辑坐标
        float sx = (float)((long)x - rc->xMin) / (float)(rc->xMax - rc->xMin);
        float sy = (float)((long)y - rc->yMin) / (float)(rc->yMax - rc->yMin);
        POINT sp{ (LONG)std::lround(sx * SW), (LONG)std::lround(sy * SH) };
        ScreenToClient(g_hBoard, &sp);
        FeedRawPoint(cid, ToLogicalPt(sp), tip);
    }
}

static void AppendPointerHistory(UINT32 id, HWND hWnd, const std::shared_ptr<Stroke>& s)
{
    if (!s) return;
    UINT32 count = 0;
    if (!GetPointerInfoHistory(id, &count, nullptr) || count <= 1) return;
    std::vector<POINTER_INFO> hist(count);
    if (!GetPointerInfoHistory(id, &count, hist.data())) return;
    for (int i = (int)count - 1; i >= 1; --i) {
        POINT hp = hist[i].ptPixelLocation;
        ScreenToClient(hWnd, &hp);
        Pt lp = ToLogicalPt(hp);
        if (s->pts.empty() || DistPt(s->pts.back(), lp) > 0.5f)
            s->pts.push_back(lp);
        else
            s->pts.back() = lp;
    }
}

static void PointerDown(HWND hWnd, UINT32 id)
{
    MarkTouchPenPointer(id);
    POINT p = PointerClientPoint(hWnd, id);
    // 已有画布手势时，其余手指的按下、移动和抬起都不参与。
    if (g_canvasGesturePointer != 0) return;
    if (g_state.sliderDragging) return;
    HitResult uiHit = HitTest(g_layout, g_state, p.x, p.y);
    if (IsToolbarAction(uiHit.action)) {
        BeginToolbarDrag(p, uiHit);
        if (GetCapture() == hWnd) ReleaseCapture();
        SetCapture(hWnd);
        return;
    }
    if (uiHit.action != UiAction::None) {
        // 相册面板：列表区域按下进入拖动滚动；清空/返回按钮仍即时触发
        if (g_layout.albumPanelVisible &&
            p.x >= g_layout.albumPanel.x - 20 && p.x < g_layout.albumPanel.x + g_layout.albumPanel.w &&
            p.y >= g_layout.albumPanel.y && p.y < g_layout.albumPanel.y + g_layout.albumPanel.h &&
            uiHit.action != UiAction::AlbumClear && uiHit.action != UiAction::AlbumReturn &&
            uiHit.action != UiAction::VideoAlbum) {
            g_albumDrag = true;
            g_albumDragPt = p;
            g_albumDragScroll = g_state.albumScroll;
            g_albumDragIndex = (uiHit.action == UiAction::AlbumViewPhoto) ? uiHit.param : -1;
            SetCapture(hWnd);
            return;
        }
        DispatchAction(hWnd, uiHit);
        if (uiHit.action == UiAction::EraserTrack) SetCapture(hWnd);
        return;
    }

    // 计时器覆盖层：非按钮区域一律吞掉，不进入白板书写/平移
    if (g_state.timerOpen) return;

    // 视频模式双指捏合：仅在鼠标（平移）/图形工具下作为视图缩放平移手势；
    // 笔/橡皮等书写工具下多指应各自成笔，不进入捏合缩放。
    bool gestureTool = (g_state.tool == ToolType::Mouse || g_state.shapeMode != ShapeType::None);
    if (g_state.videoActive && gestureTool) {
        g_videoTouchPts[id] = { p };
        if (g_videoTouchPts.size() == 2) {
            auto it0 = g_videoTouchPts.begin();
            auto it1 = std::next(it0);
            double dx = it0->second.p.x - it1->second.p.x;
            double dy = it0->second.p.y - it1->second.p.y;
            g_videoPinchBase = std::sqrt(dx * dx + dy * dy);
            g_videoPinchBaseScale = g_state.videoScale;
            g_videoPinchLastMidX = (float)(it0->second.p.x + it1->second.p.x) / 2.f;
            g_videoPinchLastMidY = (float)(it0->second.p.y + it1->second.p.y) / 2.f;
            g_videoPinchFilteredDist = g_videoPinchBase;
            g_videoPinchFilteredMidX = g_videoPinchLastMidX;
            g_videoPinchFilteredMidY = g_videoPinchLastMidY;
            g_videoPinchLastMs = FrameClock::NowMs();
            CommitRemoteSessions();
            g_pointerSessions.clear();
            RefreshMegaEraserState();
            g_state.drawing = false;
            g_state.currentStroke.reset();
        }
    }
    // 普通模式鼠标工具只让第一根手指拖动画布/选区，后续触点不改写拖动锚点。
    if (!g_state.videoActive && g_state.tool == ToolType::Mouse) {
        if (!PointOnUI(p.x, p.y)) {
            g_canvasGesturePointer = id;
            OnCanvasDown(hWnd, p);
        }
        return;
    }
    // 视频模式与图形绘制继续沿用原交互流程。
    if (g_state.tool == ToolType::Mouse || g_state.shapeMode != ShapeType::None) {
        if (!PointOnUI(p.x, p.y)) OnCanvasDown(hWnd, p);
        return;
    }
    if (PointOnUI(p.x, p.y)) return;

    // 先读取接触面积，再决定普通多指/画布手势；大橡皮不再清空或覆盖其他触点会话。
    POINTER_INPUT_TYPE pointerType = PT_MOUSE;
    const bool virtualPointer = IsVirtualPointer(id);
    bool isTouch = virtualPointer ||
                   (GetPointerType(id, &pointerType) && pointerType == PT_TOUCH);
    bool hasPhysicalSession = false;
    bool hasMegaSession = false;
    for (const auto& kv : g_pointerSessions) {
        if (kv.first < 0xF0000000) hasPhysicalSession = true;
        if (kv.second.megaEraser) hasMegaSession = true;
    }

    // 接触面积 >300px² 且宽高至少 20px 判定为手掌；无接触面积时保留原多点兜底。
    // 已有大橡皮后，后续普通触点不再被“多点兜底”误升级，可在其他位置正常书写。
    POINTER_TOUCH_INFO touch{};
    BOOL hasTouch = !virtualPointer && GetPointerTouchInfo(id, &touch);
    RECT contact = hasTouch ? touch.rcContact : RECT{};
    int cw = (std::max)(0, (int)(contact.right - contact.left));
    int ch = (std::max)(0, (int)(contact.bottom - contact.top));
    bool hasContact = cw > 0 && ch > 0;
    float contactArea = hasContact ? 3.1415926f * (cw * 0.5f) * (ch * 0.5f) : 0.f;
    bool palmByArea = hasContact && cw >= 20 && ch >= 20 &&
                      contactArea > g_state.megaEraserThreshold;
    bool palmByCount = !hasContact && hasPhysicalSession && !virtualPointer && !hasMegaSession;
    bool palmCandidate = palmByArea || palmByCount;

    // 普通模式未开启多指书写时，第二根普通手指仍可拖动画布；手掌及已有大橡皮
    // 期间的并发书写不走这个互斥分支。
    if (!g_state.videoActive && g_state.tool == ToolType::Pen &&
        g_state.shapeMode == ShapeType::None && !g_state.multiFinger &&
        isTouch && hasPhysicalSession && !hasMegaSession && !palmCandidate) {
        CommitRemoteSessions();
        g_pointerSessions.clear();
        RefreshMegaEraserState();
        g_rawTouch.clear();
        g_pendingErase.clear();
        g_liveEraseEntries.clear();
        g_state.currentStroke.reset();
        g_state.drawing = false;
        g_liveState.hasCursor = false;
        g_state.panning = true;
        g_state.panGrab = { (float)p.x, (float)p.y };
        g_state.panGrabX = g_state.panX;
        g_state.panGrabY = g_state.panY;
        g_canvasGesturePointer = id;
        CloseMenus();
        SetCapture(hWnd);
        RenderLiveStrokes();
        RenderFrame(true);
        return;
    }

    bool allowMulti = g_state.multiFinger || hasMegaSession || palmCandidate ||
                      (g_state.videoActive && g_state.tool != ToolType::Mouse);
    if (!allowMulti && hasPhysicalSession) return;

    Pt downLogical = ToLogicalPt(p);
    if (palmCandidate) {
        // 同一只手掌可能被设备报告成多个相邻触点：中心距不足两个大橡皮半径时，
        // 忽略这个重复触点；距离足够远的另一只手掌则可创建独立大橡皮。
        bool tooClose = false;
        for (const auto& kv : g_pointerSessions) {
            if (!kv.second.megaEraser) continue;
            float minDistance = 2.f * EffEraseRadius(
                (std::max)(g_state.megaEraserRadius, kv.second.eraserRadius));
            if (DistPt(downLogical, kv.second.last) < minDistance) { tooClose = true; break; }
        }
        if (tooClose) return;
    }

    CloseMenus();

    PointerStrokeSession session;
    session.last = downLogical;
    session.megaEraser = palmCandidate;
    session.eraserRadius = session.megaEraser ? g_state.megaEraserRadius : g_state.eraserRadius;
    g_mouse = p;
    session.erasing = (g_state.tool == ToolType::Eraser) || session.megaEraser;
    if (!session.erasing && g_state.shapeMode == ShapeType::None) {
        session.stroke = std::make_shared<Stroke>();
        session.stroke->kind = StrokeKind::Pen;
        session.stroke->color = g_state.currentColor;
        session.stroke->width = EffPenWidth();
        session.stroke->pts.push_back(session.last);
    } else if (session.erasing) {
        session.erasePath.push_back(session.last);
        EraseToBuffer(session.erasePath, EffEraseRadius(session.eraserRadius));
    }
    g_pointerSessions.emplace(id, std::move(session));
    RefreshMegaEraserState();
    // 新触点先进入会话表，再一次性重建活动层，确保落笔首点立即可见。
    RenderLiveStrokes();
    SetCapture(hWnd);
    RenderFrame(true);
}

static void PointerMove(HWND hWnd, UINT32 id)
{
    MarkTouchPenPointer(id);
    if (g_canvasGesturePointer != 0 && id != g_canvasGesturePointer) return;
    if (g_toolbarDragging) {
        UpdateToolbarDrag(PointerClientPoint(hWnd, id));
        return;
    }
    if (g_state.sliderDragging) {
        POINT sp = PointerClientPoint(hWnd, id);
        OnCanvasMove(hWnd, sp);
        return;
    }
    if (g_albumDrag) {
        POINT p = PointerClientPoint(hWnd, id);
        g_state.albumScroll = g_albumDragScroll + (float)(g_albumDragPt.y - p.y);
        ClampAlbumScroll();
        RefreshLayout();
        RenderFrame(false);
        return;
    }
    POINT p = PointerClientPoint(hWnd, id);

    if (id == g_canvasGesturePointer) {
        if (g_state.tool == ToolType::Mouse) {
            OnCanvasMove(hWnd, p);
        } else if (g_state.panning) {
            g_state.panX = g_state.panGrabX + (p.x - g_state.panGrab.x);
            g_state.panY = g_state.panGrabY + (p.y - g_state.panGrab.y);
            RecenterInfiniteCanvasIfNeeded();
            RemoteSyncSoon();
            RenderFrame(false);
        }
        return;
    }

    // 视频模式双指捏合：中点平移 + 以中点为锚点缩放（对齐参考 videoPan）；仅平移/图形工具生效
    bool gestureToolMove = (g_state.tool == ToolType::Mouse || g_state.shapeMode != ShapeType::None);
    if (g_state.videoActive && gestureToolMove) {
        g_videoTouchPts[id] = { p };
        if (g_videoTouchPts.size() == 2 && g_videoPinchBase > 1.0) {
            auto it0 = g_videoTouchPts.begin();
            auto it1 = std::next(it0);
            POINT a = it0->second.p, b = it1->second.p;
            double dx = a.x - b.x, dy = a.y - b.y;
            double dist = std::sqrt(dx * dx + dy * dy);
            float midX = (float)(a.x + b.x) / 2.f;
            float midY = (float)(a.y + b.y) / 2.f;
            const double now = FrameClock::NowMs();
            const float dt = (float)std::clamp(now - g_videoPinchLastMs, 1.0, 100.0);
            g_videoPinchLastMs = now;
            // 时间常数低通：快速手势仍能跟上，单像素来回抖动则被吞掉。
            const float alpha = 1.f - std::exp(-dt / 42.f);
            if (std::abs(dist - g_videoPinchFilteredDist) >= 1.5)
                g_videoPinchFilteredDist += (dist - g_videoPinchFilteredDist) * alpha;
            if (std::abs(midX - g_videoPinchFilteredMidX) >= 0.75f)
                g_videoPinchFilteredMidX += (midX - g_videoPinchFilteredMidX) * alpha;
            if (std::abs(midY - g_videoPinchFilteredMidY) >= 0.75f)
                g_videoPinchFilteredMidY += (midY - g_videoPinchFilteredMidY) * alpha;

            g_state.videoTX += g_videoPinchFilteredMidX - g_videoPinchLastMidX;
            g_state.videoTY += g_videoPinchFilteredMidY - g_videoPinchLastMidY;
            g_videoPinchLastMidX = g_videoPinchFilteredMidX;
            g_videoPinchLastMidY = g_videoPinchFilteredMidY;
            double target = g_videoPinchBaseScale * g_videoPinchFilteredDist / g_videoPinchBase;
            // 缩放变化小于千分之一不重建位图，避免静止双指引发连续闪缩。
            if (std::abs(target - g_state.videoScale) >= 0.001 * std::max(1.0, (double)g_state.videoScale)) {
                float ratio = (float)(target / std::max(0.2, (double)g_state.videoScale));
                ZoomVideoAt(g_videoPinchFilteredMidX, g_videoPinchFilteredMidY, ratio);
            }
            RenderFrame(false);
            return;
        }
    }

    auto it = g_pointerSessions.find(id);
    if (it == g_pointerSessions.end()) {
        // 鼠标工具/图形绘制无指针会话，移动继续走鼠标画布流程
        if (g_state.tool == ToolType::Mouse || g_state.shapeMode != ShapeType::None)
            OnCanvasMove(hWnd, p);
        return;
    }
    g_mouse = p;
    Pt cur = ToLogicalPt(p);
    auto& session = it->second;
    if (session.stroke) {
        if (session.rawFed) {
            // 已绑定原始 HID：WM_POINTER 同源点既不入模，也不覆盖 last；
            // 否则系统坐标与 Raw 坐标交替会成为下一帧预测基准，制造抖动。
            return;
        }
        AppendPointerHistory(id, hWnd, session.stroke);
        if (session.stroke->pts.empty() ||
            DistPt(session.stroke->pts.back(), cur) > 0.5f)
            session.stroke->pts.push_back(cur);
        session.last = cur;
        // 系统 Pointer 路径同样只登记待渲染，批量输入排空后立即提交
        MarkLiveImmediatePending();
        return;
    } else if (session.erasing) {
        if (session.rawFed) { session.last = cur; return; }
        const float eraseRadius = EffEraseRadius(session.eraserRadius);
        auto seg = DenseSeg(session.last, cur, (std::max)(2.f, eraseRadius * 0.4f));
        session.erasePath.insert(session.erasePath.end(), seg.begin(), seg.end());
        QueueErasePoints(seg, eraseRadius);
        auto ents = EraseStrokesLive(g_state, seg, eraseRadius);
        session.eraseEntries.insert(session.eraseEntries.end(), ents.begin(), ents.end());
        session.last = cur;
        g_scheduler.RequestFrame(Dirty_Strokes);
        RemoteSyncSoon();
        return;
    }
    session.last = cur;
    RenderFrame(false);
}

static void ReplayPointerPreviews()
{
    RenderLiveStrokes();
}

static void PointerUp(HWND hWnd, UINT32 id)
{
    MarkTouchPenPointer(id);
    if (g_canvasGesturePointer != 0 && id != g_canvasGesturePointer) return;
    if (id == g_canvasGesturePointer) {
        POINT p = PointerClientPoint(hWnd, id);
        g_canvasGesturePointer = 0;
        if (g_state.tool == ToolType::Mouse) {
            OnCanvasUp(hWnd, p);
        } else {
            g_state.panning = false;
            if (GetCapture() == hWnd) ReleaseCapture();
            RenderFrame(true);
        }
        return;
    }
    if (g_toolbarDragging) {
        EndToolbarDrag(hWnd, PointerClientPoint(hWnd, id));
        ReleaseCapture();
        return;
    }
    if (g_state.sliderDragging) {
        POINT sp = PointerClientPoint(hWnd, id);
        OnCanvasUp(hWnd, sp);
        ReleaseCapture();
        return;
    }
    if (g_albumDrag) {
        POINT p = PointerClientPoint(hWnd, id);
        bool moved = std::abs(p.y - g_albumDragPt.y) > 6 || std::abs(p.x - g_albumDragPt.x) > 6;
        g_albumDrag = false;
        ReleaseCapture();
        if (!moved && g_albumDragIndex >= 0)
            DispatchAction(hWnd, { UiAction::AlbumViewPhoto, g_albumDragIndex });
        g_albumDragIndex = -1;
        return;
    }
    if (g_state.videoActive) {
        g_videoTouchPts.erase(id);
        if (g_videoTouchPts.size() < 2) g_videoPinchBase = 0.0;
    }
    auto it = g_pointerSessions.find(id);
    if (it == g_pointerSessions.end()) {
        if (g_state.tool == ToolType::Mouse || g_state.shapeMode != ShapeType::None)
            OnCanvasUp(hWnd, PointerClientPoint(hWnd, id));
        ReleaseCapture();
        return;
    }
    auto session = std::move(it->second);
    g_pointerSessions.erase(it);
    if (session.rawFed) {
        // 松手即清理滤波与绑定状态；某些设备 Tip Up 报告不带 X/Y，
        // 不能依赖原始抬起包再复位，否则同一 Contact ID 下次落笔会沿用旧速度
        auto rt = g_rawTouch.find(session.rawCid);
        if (rt != g_rawTouch.end()) {
            g_rawTouch.erase(rt);
        }
    }
    ReleaseCapture();
    if (session.stroke) {
        g_state.strokes.push_back(session.stroke);
        UndoEntry op; op.type = UndoEntry::Add; op.stroke = session.stroke;
        PushUndo(g_state, op);
    } else if (session.erasing) {
        g_pendingErase.clear();
        if (!session.eraseEntries.empty()) {
            UndoEntry op;
            op.type = UndoEntry::Erase;
            op.entries = std::move(session.eraseEntries);
            PushUndo(g_state, op);
        }
    }
    RefreshMegaEraserState();
    RenderAll();
    ReplayPointerPreviews();
    RenderFrame(true);
    RemoteSyncSoon();
}

// 收起白板时安全取消所有未结束的 Pointer 会话、释放鼠标捕获并清理瞬态输入状态。
// 不提交半截笔画、不触发按钮抬起动作，但绝不留下仍占用捕获或会话表的触点。
static void CancelBoardPointerInputForCollapse()
{
    if (GetCapture()) ReleaseCapture(); // 释放当前线程全部鼠标捕获（含主窗/覆盖窗/工具栏拖拽）
    g_pointerSessions.clear();
    g_rawTouch.clear();
    g_pendingErase.clear();
    g_videoTouchPts.clear();
    g_toolbarDragging = false;
    g_state.sliderDragging = false;
    g_albumDrag = false;
    g_albumDragIndex = -1;
    g_canvasGesturePointer = 0;
    g_state.drawing = false;
    g_state.currentStroke.reset();
    g_state.panning = false;
    g_state.selecting = false;
    RefreshMegaEraserState();
    g_committedViewCache.valid = false;
}

// ---------- 热点协同：协议、主机状态快照与远程输入 ----------

static void RemoteNumber(std::string& out, double v)
{
    char b[40];
    snprintf(b, sizeof(b), "%.5f", v);
    out += b;
}

static std::string RemoteEscape(const std::string& s)
{
    std::string out;
    for (unsigned char c : s) {
        if (c == '\\' || c == '"') { out += '\\'; out += (char)c; }
        else if (c >= 0x20) out += (char)c;
    }
    return out;
}

static std::string RemoteUtf8(const std::wstring& value)
{
    if (value.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), (int)value.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), (int)value.size(), out.data(), n, nullptr, nullptr);
    return out;
}

static std::string RemoteUrlEncode(const std::string& value)
{
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

static std::wstring RemoteAlbumFileName(const std::wstring& path)
{
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

static std::string BuildRemotePhotoList()
{
    std::string out = "{\"type\":\"photoList\",\"photos\":[";
    for (size_t i = 0; i < g_photos.size(); ++i) {
        if (i) out += ',';
        const std::string name = RemoteUtf8(RemoteAlbumFileName(g_photos[i].path));
        const std::string url = "/album/" + RemoteUrlEncode(name);
        out += "{\"name\":\"" + RemoteEscape(name) + "\",\"label\":\"" +
               RemoteEscape(RemoteUtf8(g_photos[i].label)) + "\",\"url\":\"" + url +
               "\",\"fullUrl\":\"" + url + "\"}";
    }
    out += "]}";
    return out;
}

static void SendRemotePhotoList(UINT32 clientId)
{
    if (!g_remote.IsReady()) return;
    const std::string json = BuildRemotePhotoList();
    if (clientId) g_remote.Send(clientId, json);
    else g_remote.Broadcast(json);
}

static std::string RemoteColor(ColorU c)
{
    char b[16];
    snprintf(b, sizeof(b), "#%02x%02x%02x", c.r, c.g, c.b);
    return b;
}

static Pt RemoteLogicalToScreen(Pt p)
{
    if (g_state.videoActive) {
        RECT rc; GetClientRect(g_hBoard, &rc);
        float W = (float)(rc.right - rc.left), H = (float)(rc.bottom - rc.top);
        float x, y, w, h;
        VideoBaseRect(W, H, x, y, w, h);
        float s = g_state.videoScale;
        return { p.x * s + x + g_state.videoTX, p.y * s + y + g_state.videoTY };
    }
    return { p.x + g_state.panX, p.y + g_state.panY };
}

static void RemoteAppendStroke(std::string& out, const Stroke& s, float W, float H,
                               const std::string& id = {}, size_t pointOffset = 0)
{
    out += '{';
    bool first = true;
    auto key = [&](const char* k) {
        if (!first) out += ',';
        first = false;
        out += '"'; out += k; out += "\":";
    };
    if (!id.empty()) { key("id"); out += '"' + RemoteEscape(id) + '"'; }
    key("kind");
    const char* kind = "pen";
    switch (s.kind) {
    case StrokeKind::Circle: kind = "circle"; break;
    case StrokeKind::Line: kind = "line"; break;
    case StrokeKind::Dashed: kind = "dashed"; break;
    case StrokeKind::CoordSys: kind = "coord"; break;
    case StrokeKind::Quadrant: kind = "quadrant"; break;
    default: break;
    }
    out += '"'; out += kind; out += '"';
    key("color"); out += '"' + RemoteColor(s.color) + '"';
    key("a"); RemoteNumber(out, s.color.a / 255.0);
    key("width"); RemoteNumber(out, s.width);
    auto scalar = [&](const char* k, double v) { key(k); RemoteNumber(out, v); };
    if (s.kind == StrokeKind::Pen) {
        if (pointOffset > 0) { key("offset"); out += std::to_string(pointOffset); }
        key("pts"); out += '[';
        for (size_t i = pointOffset; i < s.pts.size(); ++i) {
            if (i != pointOffset) out += ',';
            Pt p = RemoteLogicalToScreen(s.pts[i]);
            out += '{'; out += "\"x\":"; RemoteNumber(out, p.x / W);
            out += ",\"y\":"; RemoteNumber(out, p.y / H); out += '}';
        }
        out += ']';
    } else if (s.kind == StrokeKind::Circle) {
        Pt c = RemoteLogicalToScreen({ s.cx, s.cy });
        scalar("cx", c.x / W); scalar("cy", c.y / H);
        float rs = g_state.videoActive ? g_state.videoScale : 1.f;
        scalar("r", s.r * rs / W);
    } else if (s.kind == StrokeKind::Line || s.kind == StrokeKind::Dashed) {
        Pt a = RemoteLogicalToScreen({ s.x1, s.y1 }), b = RemoteLogicalToScreen({ s.x2, s.y2 });
        scalar("x1", a.x / W); scalar("y1", a.y / H); scalar("x2", b.x / W); scalar("y2", b.y / H);
    } else if (s.kind == StrokeKind::CoordSys) {
        Pt p = RemoteLogicalToScreen({ s.sx, s.sy });
        float rs = g_state.videoActive ? g_state.videoScale : 1.f;
        scalar("sx", p.x / W); scalar("sy", p.y / H); scalar("ssize", s.ssize * rs / W);
    } else if (s.kind == StrokeKind::Quadrant) {
        Pt p = RemoteLogicalToScreen({ s.sx, s.sy });
        float rs = g_state.videoActive ? g_state.videoScale : 1.f;
        scalar("sx", p.x / W); scalar("sy", p.y / H);
        scalar("qw", s.qw * rs / W); scalar("qh", s.qh * rs / H);
    }
    out += '}';
}

static std::string BuildRemoteSnapshot()
{
    RECT rc{ 0, 0, 1920, 1080 };
    if (g_hBoard) GetClientRect(g_hBoard, &rc);
    float W = (float)(std::max)(1L, rc.right - rc.left), H = (float)(std::max)(1L, rc.bottom - rc.top);
    int page = g_state.pptActive ? g_state.pptCurrent - 1 : g_state.currentPage;
    int pages = g_state.pptActive ? (std::max)(1, g_state.pptTotal) : (std::max)(1, (int)g_state.pages.size());
    std::string out = "{\"type\":\"snapshot\",\"w\":";
    RemoteNumber(out, W); out += ",\"h\":"; RemoteNumber(out, H);
    out += ",\"page\":" + std::to_string((std::max)(0, page));
    out += ",\"pages\":" + std::to_string(pages);
    out += ",\"panX\":"; RemoteNumber(out, g_state.panX / W);
    out += ",\"panY\":"; RemoteNumber(out, g_state.panY / H);
    auto utf8Json = [](const std::wstring& value) {
        std::string v;
        int n = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), (int)value.size(), nullptr, 0, nullptr, nullptr);
        if (n > 0) {
            v.resize(n);
            WideCharToMultiByte(CP_UTF8, 0, value.c_str(), (int)value.size(), v.data(), n, nullptr, nullptr);
        }
        return v;
    };
    out += ",\"ssid\":\"" + RemoteEscape(utf8Json(g_state.remoteSsid)) + "\"";
    out += ",\"password\":\"" + RemoteEscape(utf8Json(g_state.remotePassphrase)) + "\"";
    out += ",\"videoActive\":"; out += g_state.videoActive ? "true" : "false";
    out += ",\"albumOnly\":"; out += g_state.videoAlbumOnly ? "true" : "false";
    out += ",\"photoName\":\"";
    if (g_state.albumViewIndex >= 0 && g_state.albumViewIndex < (int)g_photos.size())
        out += RemoteEscape(RemoteUtf8(RemoteAlbumFileName(g_photos[g_state.albumViewIndex].path)));
    out += "\"";
    out += ",\"viewScale\":"; RemoteNumber(out, g_state.videoScale);
    out += ",\"viewTX\":"; RemoteNumber(out, g_state.videoTX / W);
    out += ",\"viewTY\":"; RemoteNumber(out, g_state.videoTY / H);
    out += ",\"albumPanelW\":" + std::to_string(g_layout.albumPanelVisible ? g_layout.albumPanel.w : 0);
    out += ",\"strokes\":[";
    for (size_t i = 0; i < g_state.strokes.size(); ++i) {
        if (i) out += ',';
        RemoteAppendStroke(out, *g_state.strokes[i], W, H);
    }
    out += "],\"active\":[";
    bool first = true;
    if (g_state.currentStroke) {
        RemoteAppendStroke(out, *g_state.currentStroke, W, H, "host");
        first = false;
    }
    for (const auto& kv : g_pointerSessions) {
        if (!kv.second.stroke) continue;
        if (!first) out += ',';
        std::string id = "host-" + std::to_string(kv.first);
        for (const auto& remote : g_remoteSessions)
            if (remote.second == kv.first) { id = remote.first; break; }
        RemoteAppendStroke(out, *kv.second.stroke, W, H, id);
        first = false;
    }
    out += "],\"mode\":\"";
    out += (g_state.currentStroke || !g_pointerSessions.empty()) ? "live" : "final";
    out += "\"}";
    return out;
}

static std::string BuildRemoteLiveFrame()
{
    RECT rc{ 0, 0, 1920, 1080 };
    if (g_hBoard) GetClientRect(g_hBoard, &rc);
    float W = (float)(std::max)(1L, rc.right - rc.left), H = (float)(std::max)(1L, rc.bottom - rc.top);
    std::string out = "{\"type\":\"live\",\"active\":[";
    bool first = true;
    auto append = [&](const std::string& id, const Stroke& s) {
        size_t sent = 0;
        auto it = g_remoteLiveSent.find(id);
        if (it != g_remoteLiveSent.end()) sent = it->second;
        if (sent > s.pts.size()) sent = 0; // 会话id复用或快照重建后重新发送完整活动笔画
        // 活动轨迹采用完整点列替换，不包含任何历史笔迹。避免网页端在快照/增量
        // 交叉时将新片段的起点直接连到当前终点；仅当前活动笔画参与序列化。
        sent = 0;
        if (!first) out += ',';
        first = false;
        RemoteAppendStroke(out, s, W, H, id, sent);
        g_remoteLiveSent[id] = s.pts.size();
    };
    std::vector<std::string> present;
    if (g_state.currentStroke) {
        append("host", *g_state.currentStroke);
        present.push_back("host");
    }
    for (const auto& kv : g_pointerSessions) {
        if (!kv.second.stroke) continue;
        std::string id = "host-" + std::to_string(kv.first);
        for (const auto& remote : g_remoteSessions)
            if (remote.second == kv.first) { id = remote.first; break; }
        append(id, *kv.second.stroke);
        present.push_back(id);
    }
    for (auto it = g_remoteLiveSent.begin(); it != g_remoteLiveSent.end();) {
        if (std::find(present.begin(), present.end(), it->first) == present.end())
            it = g_remoteLiveSent.erase(it);
        else ++it;
    }
    out += "]}";
    return first ? std::string() : out;
}

static void RemoteSyncSoon()
{
    if (g_remote.IsActive()) g_remoteSyncDirty = true;
}

static void RemoteLiveSoon()
{
    if (g_remote.IsActive()) g_remoteLiveDirty = true;
}

static void RemoteSyncLiveNow()
{
    if (!g_remote.IsReady()) return;
    std::string frame = BuildRemoteLiveFrame();
    if (!frame.empty()) g_remote.Broadcast(frame);
    g_remoteLiveDirty = false;
    g_remoteLastLiveMs = GetTickCount64();
}

static void RemoteSyncNow()
{
    if (!g_remote.IsReady()) return;
    bool hasActive = g_state.currentStroke || !g_pointerSessions.empty();
    g_remote.Broadcast(BuildRemoteSnapshot());
    g_remoteLiveSent.clear();
    g_remoteSyncDirty = false;
    // 活动快照重置了发送游标，下一帧必须补发完整活动轨迹；不打乱60Hz节拍。
    g_remoteLiveDirty = hasActive;
    g_remoteLastFullMs = GetTickCount64();
}

static size_t RemoteValue(const std::string& json, const std::string& key)
{
    const std::string quoted = "\"" + key + "\"";
    size_t p = 0;
    while ((p = json.find(quoted, p)) != std::string::npos) {
        // 只接受对象字段名，不能接受字符串值。例如 {"type":"points",...,"points":[...]}
        // 中第一次出现的 "points" 是类型值，若从这里继续找冒号会错误定位到 id 字段。
        size_t before = p;
        while (before > 0 && isspace((unsigned char)json[before - 1])) --before;
        size_t after = p + quoted.size();
        while (after < json.size() && isspace((unsigned char)json[after])) ++after;
        bool keyPosition = before > 0 && (json[before - 1] == '{' || json[before - 1] == ',') &&
                           after < json.size() && json[after] == ':';
        if (keyPosition) {
            ++after;
            while (after < json.size() && isspace((unsigned char)json[after])) ++after;
            return after;
        }
        p += quoted.size();
    }
    return std::string::npos;
}

static bool RemoteString(const std::string& json, const std::string& key, std::string& value)
{
    size_t p = RemoteValue(json, key);
    if (p == std::string::npos || p >= json.size() || json[p] != '"') return false;
    value.clear();
    for (++p; p < json.size(); ++p) {
        char c = json[p];
        if (c == '"') return true;
        if (c == '\\' && p + 1 < json.size()) c = json[++p];
        value += c;
    }
    return false;
}

static bool RemoteNumberValue(const std::string& json, const std::string& key, double& value)
{
    size_t p = RemoteValue(json, key);
    if (p == std::string::npos) return false;
    const char* begin = json.c_str() + p;
    char* end = nullptr;
    value = strtod(begin, &end);
    return end != begin && std::isfinite(value);
}

static std::vector<Pt> RemotePoints(const std::string& json)
{
    std::vector<Pt> points;
    size_t p = RemoteValue(json, "points");
    if (p == std::string::npos || p >= json.size() || json[p] != '[') return points;
    int depth = 0;
    bool haveX = false;
    double x = 0;
    while (p < json.size()) {
        char c = json[p];
        if (c == '[') { ++depth; ++p; continue; }
        if (c == ']') { --depth; ++p; if (depth <= 0) break; continue; }
        if (depth >= 2 && (c == '-' || c == '+' || c == '.' || isdigit((unsigned char)c))) {
            const char* begin = json.c_str() + p;
            char* end = nullptr;
            double v = strtod(begin, &end);
            if (end == begin || !std::isfinite(v)) break;
            p = (size_t)(end - json.c_str());
            if (!haveX) { x = v; haveX = true; }
            else {
                // 防止异常消息把整台主机内存写爆；坐标允许画布外书写。
                if (points.size() < 4096 && std::abs(x) < 100.0 && std::abs(v) < 100.0)
                    points.push_back({ (float)x, (float)v });
                haveX = false;
            }
            continue;
        }
        ++p;
    }
    return points;
}

static void CommitRemoteSessions()
{
    if (g_remoteSessions.empty()) return;
    std::vector<UINT32> ids;
    ids.reserve(g_remoteSessions.size());
    for (const auto& kv : g_remoteSessions) ids.push_back(kv.second);
    g_remoteSessions.clear();
    for (UINT32 id : ids) {
        g_remoteOwners.erase(id);
        auto it = g_pointerSessions.find(id);
        if (it == g_pointerSessions.end()) continue;
        auto session = std::move(it->second);
        g_pointerSessions.erase(it);
        if (session.stroke) {
            g_state.strokes.push_back(session.stroke);
            UndoEntry op; op.type = UndoEntry::Add; op.stroke = session.stroke;
            PushUndo(g_state, op);
        } else if (session.erasing && !session.remoteEraseEntries.empty()) {
            UndoEntry op; op.type = UndoEntry::Erase; op.entries = std::move(session.remoteEraseEntries);
            PushUndo(g_state, op);
        }
    }
    RenderAll();
    RenderLiveStrokes();
    RemoteSyncSoon();
}

static void CommitRemoteClient(UINT32 clientId)
{
    std::vector<UINT32> ids;
    for (const auto& kv : g_remoteOwners) if (kv.second == clientId) ids.push_back(kv.first);
    if (ids.empty()) return;
    for (UINT32 pointer : ids) {
        for (auto it = g_remoteSessions.begin(); it != g_remoteSessions.end(); ++it)
            if (it->second == pointer) { g_remoteSessions.erase(it); break; }
        g_remoteOwners.erase(pointer);
        auto it = g_pointerSessions.find(pointer);
        if (it == g_pointerSessions.end()) continue;
        auto session = std::move(it->second);
        g_pointerSessions.erase(it);
        if (session.stroke) {
            g_state.strokes.push_back(session.stroke);
            UndoEntry op; op.type = UndoEntry::Add; op.stroke = session.stroke;
            PushUndo(g_state, op);
        } else if (session.erasing && !session.remoteEraseEntries.empty()) {
            UndoEntry op; op.type = UndoEntry::Erase; op.entries = std::move(session.remoteEraseEntries);
            PushUndo(g_state, op);
        }
    }
    RenderAll(); RenderLiveStrokes(); RenderFrame(true); RemoteSyncNow();
}

// ---------- 远程控制画面：GPU 回读 + 变化区块 JPEG 传输 ----------
// 旧实现每帧对整窗 PrintWindow(SRCCOPY) 抓屏，再用 GDI+ 编码整帧 JPEG：抓屏要走
// DWM 合成回路、GDI+ 编码又慢，两者叠加把帧率压到 13-14 FPS，而且每帧都要传完整
// 画面、手机端每帧都要解码整张 1080p 图。这里两条路径都换掉：
//   1. 抓屏改为直接回读 D3D11 交换链后台缓冲（CopyResource + Map），几毫秒拿到像素；
//   2. 传输改为 64px 瓦片比对，只对变化区域的包围盒做 WIC JPEG 编码并附带坐标，
//      网页端把小块贴到本地画布上。静止时只发 1 字节心跳，动笔时只传一条笔迹范围。
static constexpr int kRemoteTileSize = 64;
static constexpr ULONG kRemotePatchQuality = 78;
static constexpr ULONG kRemoteFullQuality = 72;
static constexpr UINT64 kRemoteFullRefreshMs = 2000; // 定期全量刷新，纠正网页端累积误差

static std::vector<BYTE> g_remotePrevFrame; // 上一帧紧排 BGRA，用于瓦片比对
static int g_remotePrevW = 0, g_remotePrevH = 0;
static UINT64 g_remoteFullRefreshAt = 0;
static UINT64 g_remoteLastCaptureSerial = 0;
static bool g_remoteForceFull = false;

static bool CaptureRemoteControlPixelsFallback(std::vector<BYTE>& out, int& width, int& height)
{
    RECT rc{};
    GetClientRect(g_hBoard, &rc);
    width = rc.right - rc.left;
    height = rc.bottom - rc.top;
    if (width <= 0 || height <= 0) return false;

    HDC windowDc = GetDC(g_hBoard);
    HDC memoryDc = CreateCompatibleDC(windowDc);
    if (!windowDc || !memoryDc) {
        if (memoryDc) DeleteDC(memoryDc);
        if (windowDc) ReleaseDC(g_hBoard, windowDc);
        return false;
    }
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HBITMAP dib = CreateDIBSection(memoryDc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    HGDIOBJ old = dib ? SelectObject(memoryDc, dib) : nullptr;
    bool captured = dib && PrintWindow(g_hBoard, memoryDc, PW_RENDERFULLCONTENT);
    if (dib && !captured)
        captured = BitBlt(memoryDc, 0, 0, width, height, windowDc, 0, 0, SRCCOPY | CAPTUREBLT) != FALSE;
    if (captured && pixels) {
        out.resize((size_t)width * (size_t)height * 4);
        memcpy(out.data(), pixels, out.size());
        // DIB 的 32bpp 位没有 alpha 语义，统一标成不透明
        for (size_t i = 3; i < out.size(); i += 4) out[i] = 255;
    }
    if (old) SelectObject(memoryDc, old);
    if (dib) DeleteObject(dib);
    DeleteDC(memoryDc);
    ReleaseDC(g_hBoard, windowDc);
    return captured;
}

static bool CaptureRemoteControlPixels(std::vector<BYTE>& out, int& width, int& height, bool captureNew)
{
    out.clear();
    width = height = 0;
    if (!g_hBoard || !IsWindowVisible(g_hBoard) || IsIconic(g_hBoard)) return false;

    // 正常路径：直接回读交换链后台缓冲。异步回读在数据尚未落地时返回 false
    // （这一轮不出帧，下一轮再取），不能因此退回 GDI 抓屏——那样每两轮就会插入
    // 一次几十毫秒的慢路径，帧率又被拖回去。
    if (g_boardSurface.swapChain && g_renderer.DeviceOk()) {
        if (!g_renderer.ReadBackSurface(g_boardSurface, out, width, height, captureNew)) return false;
    } else if (!CaptureRemoteControlPixelsFallback(out, width, height)) {
        return false;
    }

    // 交换链为预乘 Alpha：透明模式下的空白区域合成到白板底色，
    // 网页端不会看到一块块黑斑，也不至于让白色笔迹消失。
    if (g_state.transparentMode) {
        const int bgB = 30, bgG = 38, bgR = 15;
        for (size_t i = 0; i + 3 < out.size(); i += 4) {
            const int a = out[i + 3];
            if (a == 255) continue;
            const int inv = 255 - a;
            int vB = out[i + 0] + bgB * inv / 255;
            int vG = out[i + 1] + bgG * inv / 255;
            int vR = out[i + 2] + bgR * inv / 255;
            out[i + 0] = (BYTE)std::min(255, vB);
            out[i + 1] = (BYTE)std::min(255, vG);
            out[i + 2] = (BYTE)std::min(255, vR);
            out[i + 3] = 255;
        }
    }
    return true;
}

// 瓦片比对：返回是否有变化，并把所有变化瓦片的外接矩形写入 area
static bool ComputeRemoteChangedRect(const std::vector<BYTE>& cur, int w, int h, RECT& area)
{
    area = { 0, 0, 0, 0 };
    if (w <= 0 || h <= 0) return false;
    if (g_remotePrevW != w || g_remotePrevH != h || g_remotePrevFrame.size() != cur.size())
        return false; // 尺寸变了：由调用方走整帧路径

    RECT r{ w, h, 0, 0 };
    bool any = false;
    const size_t stride = (size_t)w * 4;
    for (int ty = 0; ty < h; ty += kRemoteTileSize) {
        const int th = (std::min)(kRemoteTileSize, h - ty);
        for (int tx = 0; tx < w; tx += kRemoteTileSize) {
            const int tw = (std::min)(kRemoteTileSize, w - tx);
            const size_t rowBytes = (size_t)tw * 4;
            bool changed = false;
            for (int y = 0; y < th; ++y) {
                const BYTE* a = cur.data() + (size_t)(ty + y) * stride + (size_t)tx * 4;
                const BYTE* b = g_remotePrevFrame.data() + (size_t)(ty + y) * stride + (size_t)tx * 4;
                if (memcmp(a, b, rowBytes) != 0) { changed = true; break; }
            }
            if (!changed) continue;
            any = true;
            r.left   = (std::min)(r.left, (LONG)tx);
            r.top    = (std::min)(r.top, (LONG)ty);
            r.right  = (std::max)(r.right, (LONG)(tx + tw));
            r.bottom = (std::max)(r.bottom, (LONG)(ty + th));
        }
    }
    if (any) area = r;
    return any;
}

// WIC 编码指定区域为 JPEG：只处理裁剪框内的像素，小区域耗时在 1ms 量级
static bool EncodeRemoteControlJpeg(const std::vector<BYTE>& bgra, int w, int h,
                                    const RECT& area, ULONG quality, std::string& out)
{
    out.clear();
    IWICImagingFactory* wic = g_renderer.WicFactory();
    if (!wic || w <= 0 || h <= 0) return false;
    if (bgra.size() < (size_t)w * (size_t)h * 4) return false;

    WICRect wr{};
    wr.X = (INT)std::clamp(area.left, 0L, (LONG)w);
    wr.Y = (INT)std::clamp(area.top, 0L, (LONG)h);
    wr.Width = (INT)std::clamp(area.right - area.left, 0L, (LONG)w - wr.X);
    wr.Height = (INT)std::clamp(area.bottom - area.top, 0L, (LONG)h - wr.Y);
    if (wr.Width <= 0 || wr.Height <= 0) return false;

    ComPtr<IWICBitmap> source;
    HRESULT hr = wic->CreateBitmapFromMemory((UINT)w, (UINT)h, GUID_WICPixelFormat32bppBGRA,
                                             (UINT)w * 4, (UINT)((size_t)w * (size_t)h * 4),
                                             const_cast<BYTE*>(bgra.data()), &source);
    ComPtr<IWICBitmapClipper> clipper;
    if (SUCCEEDED(hr)) hr = wic->CreateBitmapClipper(&clipper);
    if (SUCCEEDED(hr)) hr = clipper->Initialize(source.Get(), &wr);
    ComPtr<IWICFormatConverter> converter;
    if (SUCCEEDED(hr)) hr = wic->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr)) {
        hr = converter->Initialize(clipper.Get(), GUID_WICPixelFormat24bppBGR,
                                   WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom);
    }

    ComPtr<IStream> stream;
    ComPtr<IWICStream> wicStream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (SUCCEEDED(hr)) hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (SUCCEEDED(hr)) hr = wic->CreateStream(&wicStream);
    if (SUCCEEDED(hr)) hr = wicStream->InitializeFromIStream(stream.Get());
    if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(wicStream.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) {
        ComPtr<IPropertyBag2> bag;
        hr = encoder->CreateNewFrame(&frame, &bag);
        if (SUCCEEDED(hr) && bag) {
            PROPBAG2 option{};
            option.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT value;
            VariantInit(&value);
            value.vt = VT_R4;
            value.fltVal = (float)quality / 100.f;
            bag->Write(1, &option, &value);
        }
    }
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize((UINT)wr.Width, (UINT)wr.Height);
    WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat24bppBGR;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&pixelFormat);
    if (SUCCEEDED(hr) && !IsEqualGUID(pixelFormat, GUID_WICPixelFormat24bppBGR)) hr = E_FAIL;
    if (SUCCEEDED(hr)) hr = frame->WriteSource(converter.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();

    if (SUCCEEDED(hr)) {
        LARGE_INTEGER zero{};
        ULARGE_INTEGER length{};
        if (SUCCEEDED(stream->Seek(zero, STREAM_SEEK_END, &length)) && length.QuadPart > 0) {
            HGLOBAL memory = nullptr;
            if (SUCCEEDED(GetHGlobalFromStream(stream.Get(), &memory)) && memory) {
                const char* data = static_cast<const char*>(GlobalLock(memory));
                if (data) {
                    out.assign(data, (size_t)length.QuadPart);
                    GlobalUnlock(memory);
                }
            }
        }
    }
    return !out.empty();
}

// 二进制帧头（小端）：type(1) + x,y,w,h(各2) + 整帧宽高(各2)
// type 0 = 心跳（无后续数据）；1 = 整帧；2 = 局部区块
static void AppendRemoteFrameHeader(std::string& out, BYTE type, int x, int y,
                                    int w, int h, int frameW, int frameH)
{
    auto push16 = [&out](int v) {
        out.push_back((char)(v & 0xFF));
        out.push_back((char)((v >> 8) & 0xFF));
    };
    out.push_back((char)type);
    push16(x); push16(y); push16(w); push16(h); push16(frameW); push16(frameH);
}

// ===== 远程视频：H.264 硬编码（NVENC/QSV/AMF 优先）+ fMP4 分片 over WS，浏览器 MSE 硬解 =====
// 链路：D3D11 交换链回读 BGRA → BGRA→NV12 → Media Foundation H.264 编码器 MFT
// （枚举时优先硬件 MFT，回落系统软编）→ Annex-B NAL → 长度前缀 avcC → fMP4 分片 →
// 现有 WebSocket 二进制帧 → 浏览器 MediaSource + <video> 走设备硬件解码。
// 说明：本工程不引入 libwebrtc，传输通道仍是 WS 二进制，不是 RTP/SRTP；
// 采集、硬编码、浏览器硬解三段与目标架构一致。

constexpr UINT32 kRemoteVideoFps = 20;
constexpr UINT32 kRemoteVideoBitrate = 2'500'000;

struct RemoteVideoState {
    ComPtr<IMFTransform> encoder;
    int width = 0, height = 0;
    bool ready = false;
    bool useHw = false;
    DWORD inputSize = 0;
    uint32_t seqNum = 0;
    uint64_t decodeTime = 0;
    std::string initSegment;
    bool initBuilt = false;
    std::vector<BYTE> sps, pps;
    bool haveSpsPps = false;
};
static RemoteVideoState g_remoteVideo;
static std::unordered_set<UINT32> g_remoteVideoInitSent;

// 推流工作线程：把 H.264/JPEG 编码与 WebSocket 发送移出主线程，避免编码阻塞白板
// 交互。主线程只负责 D3D 回读并投递最新一帧快照；编码器、瓦片比对基准、发送都在
// worker 内完成。客户端列表由主线程快照进任务，worker 不再访问 g_remoteControlClients。
struct RemoteVideoJob {
    std::vector<BYTE> bgra;
    int w = 0, h = 0;
    bool forceFull = false;
    std::vector<UINT32> clients;
    bool valid = false;
};
static std::mutex g_remoteVideoMutex;
static std::condition_variable g_remoteVideoCv;
static std::thread g_remoteVideoWorker;
static std::atomic<bool> g_remoteVideoWorkerRun{ false };
static RemoteVideoJob g_remoteVideoJob;
static bool g_remoteVideoJobPending = false;

static void PutBe16(std::string& s, uint16_t v) { s.push_back((char)((v >> 8) & 0xFF)); s.push_back((char)(v & 0xFF)); }
static void PutBe32(std::string& s, uint32_t v) {
    s.push_back((char)((v >> 24) & 0xFF)); s.push_back((char)((v >> 16) & 0xFF));
    s.push_back((char)((v >> 8) & 0xFF));  s.push_back((char)(v & 0xFF));
}
static void PutBe64(std::string& s, uint64_t v) {
    PutBe32(s, (uint32_t)(v >> 32)); PutBe32(s, (uint32_t)(v & 0xFFFFFFFFu));
}
static void Mp4Box(std::string& out, const char* fourcc, const std::string& payload) {
    PutBe32(out, (uint32_t)payload.size() + 8);
    out.append(fourcc, 4);
    out += payload;
}

static void BgraToNv12(const std::vector<BYTE>& bgra, int sw, int sh, int w, int h,
                       std::vector<BYTE>& nv12)
{
    const size_t ySize = (size_t)w * h;
    nv12.assign(ySize + (size_t)w * h / 2, 0);
    BYTE* yPlane = nv12.data();
    BYTE* uvPlane = yPlane + ySize;
    for (int j = 0; j < h; ++j) {
        for (int i = 0; i < w; ++i) {
            const BYTE* p = bgra.data() + ((size_t)j * sw + i) * 4;
            const int B = p[0], G = p[1], R = p[2];
            yPlane[j * w + i] = (BYTE)((77 * R + 150 * G + 29 * B) >> 8);
        }
    }
    for (int j = 0; j < h / 2; ++j) {
        for (int i = 0; i < w / 2; ++i) {
            int R = 0, G = 0, B = 0;
            for (int dy = 0; dy < 2; ++dy) {
                for (int dx = 0; dx < 2; ++dx) {
                    const BYTE* p = bgra.data() + ((size_t)(j * 2 + dy) * sw + i * 2 + dx) * 4;
                    B += p[0]; G += p[1]; R += p[2];
                }
            }
            R /= 4; G /= 4; B /= 4;
            int U = ((-43 * R - 84 * G + 127 * B) >> 8) + 128;
            int V = ((127 * R - 105 * G - 22 * B) >> 8) + 128;
            uvPlane[(j * (w / 2) + i) * 2 + 0] = (BYTE)std::clamp(U, 0, 255);
            uvPlane[(j * (w / 2) + i) * 2 + 1] = (BYTE)std::clamp(V, 0, 255);
        }
    }
}

// 枚举指定标志下的 H.264 编码器，激活并配置好第一个可用的 MFT。
// 硬件 MFT 若激活/协商失败，继续尝试下一个，避免一个不可用的硬件编码器卡死兜底。
static bool RemoteTryActivateEncoder(DWORD flags, int W, int H,
                                      ComPtr<IMFTransform>& outEncoder)
{
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    MFT_REGISTER_TYPE_INFO inType{ MFMediaType_Video, MFVideoFormat_NV12 };
    MFT_REGISTER_TYPE_INFO outType{ MFMediaType_Video, MFVideoFormat_H264 };
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags, &inType, &outType, &acts, &n);
    if (hr != S_OK || n == 0) {
        if (acts) CoTaskMemFree(acts);
        return false;
    }
    bool ok = false;
    for (UINT32 i = 0; i < n; ++i) {
        ComPtr<IMFTransform> enc;
        if (FAILED(acts[i]->ActivateObject(IID_PPV_ARGS(&enc)))) continue;

        ComPtr<IMFMediaType> inMt, outMt;
        // 顺序很关键：MS H.264 编码器必须先定下输出类型，再协商输入类型；反过来先设
        // 输入类型会因“输出类型未设置”而被拒绝，导致整条链路退回慢 JPEG。
        if (FAILED(MFCreateMediaType(&outMt))) continue;
        outMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outMt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        MFSetAttributeSize(outMt.Get(), MF_MT_FRAME_SIZE, W, H);
        MFSetAttributeRatio(outMt.Get(), MF_MT_FRAME_RATE, kRemoteVideoFps, 1);
        outMt->SetUINT32(MF_MT_AVG_BITRATE, kRemoteVideoBitrate);
        outMt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (FAILED(enc->SetOutputType(0, outMt.Get(), 0))) continue;

        if (FAILED(MFCreateMediaType(&inMt))) continue;
        inMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inMt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(inMt.Get(), MF_MT_FRAME_SIZE, W, H);
        MFSetAttributeRatio(inMt.Get(), MF_MT_FRAME_RATE, kRemoteVideoFps, 1);
        MFSetAttributeRatio(inMt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        inMt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (FAILED(enc->SetInputType(0, inMt.Get(), 0))) continue;

        outEncoder = enc;
        ok = true;
        break;
    }
    for (UINT32 i = 0; i < n; ++i) acts[i]->Release();
    CoTaskMemFree(acts);
    return ok;
}

static bool RemoteVideoEnsureEncoder(int w, int h)
{
    int W = std::max(2, w & ~1), H = std::max(2, h & ~1);
    if (g_remoteVideo.ready && g_remoteVideo.width == W && g_remoteVideo.height == H) return true;
    g_remoteVideo = RemoteVideoState{};
    g_remoteVideoInitSent.clear();
    if (w <= 0 || h <= 0) return false;

    ComPtr<IMFTransform> encoder;
    bool useHw = RemoteTryActivateEncoder(MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, W, H, encoder);
    if (!useHw)
        RemoteTryActivateEncoder(MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, W, H, encoder);
    // 第三档兜底：不过滤标志，把硬件/软编之外挂在普通分类下的编码器（如部分集显
    // 驱动的 QSV MFT）也纳入尝试，避免枚举不到可用编码器而整条链路退回慢 JPEG。
    if (!encoder)
        RemoteTryActivateEncoder(MFT_ENUM_FLAG_SORTANDFILTER, W, H, encoder);
    if (!encoder) return false;

    MFT_INPUT_STREAM_INFO inInfo{};
    if (SUCCEEDED(encoder->GetInputStreamInfo(0, &inInfo))) g_remoteVideo.inputSize = inInfo.cbSize;

    g_remoteVideo.encoder = encoder;
    g_remoteVideo.width = W;
    g_remoteVideo.height = H;
    g_remoteVideo.ready = true;
    g_remoteVideo.useHw = useHw;
    return true;
}

static bool RemoteVideoEncodeFrame(const std::vector<BYTE>& bgra, int sw, int sh,
                                   std::string& fragment, bool& keyframe)
{
    if (!RemoteVideoEnsureEncoder(sw, sh)) return false;
    const int W = g_remoteVideo.width, H = g_remoteVideo.height;

    std::vector<BYTE> nv12;
    BgraToNv12(bgra, sw, sh, W, H, nv12);

    ComPtr<IMFMediaBuffer> buffer;
    const DWORD cap = g_remoteVideo.inputSize ? g_remoteVideo.inputSize : (DWORD)nv12.size();
    if (FAILED(MFCreateMemoryBuffer(cap, &buffer))) return false;
    BYTE* dst = nullptr; DWORD maxLen = 0, curLen = 0;
    if (FAILED(buffer->Lock(&dst, &maxLen, &curLen))) return false;
    memcpy(dst, nv12.data(), nv12.size());
    buffer->Unlock();
    buffer->SetCurrentLength((DWORD)nv12.size());

    ComPtr<IMFSample> sample;
    if (FAILED(MFCreateSample(&sample))) return false;
    sample->AddBuffer(buffer.Get());
    sample->SetSampleTime(g_remoteVideo.decodeTime * (10000000 / kRemoteVideoFps));
    sample->SetSampleDuration(10000000 / kRemoteVideoFps);

    if (FAILED(g_remoteVideo.encoder->ProcessInput(0, sample.Get(), 0))) return false;

    std::string annexb;
    for (;;) {
        MFT_OUTPUT_DATA_BUFFER ob{};
        DWORD status = 0;
        HRESULT hr = g_remoteVideo.encoder->ProcessOutput(0, 1, &ob, &status);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) break;
        if (FAILED(hr)) break;
        if (ob.pSample) {
            ComPtr<IMFMediaBuffer> sb;
            if (SUCCEEDED(ob.pSample->ConvertToContiguousBuffer(&sb))) {
                BYTE* p = nullptr; DWORD ml = 0, cl = 0;
                if (SUCCEEDED(sb->Lock(&p, &ml, &cl))) {
                    annexb.append((const char*)p, cl);
                    sb->Unlock();
                }
            }
            ob.pSample->Release();
        }
        if (ob.pEvents) ob.pEvents->Release();
    }
    if (annexb.empty()) return false;

    // 解析 Annex-B 起始码，切出 NAL 单元
    struct Nal { const BYTE* b; size_t n; };
    std::vector<Nal> nals;
    const size_t total = annexb.size();
    auto startLen = [&](size_t p) -> int {
        if (p + 2 < total && annexb[p] == 0 && annexb[p + 1] == 0 && annexb[p + 2] == 1) return 3;
        if (p + 3 < total && annexb[p] == 0 && annexb[p + 1] == 0 && annexb[p + 2] == 0 && annexb[p + 3] == 1) return 4;
        return 0;
    };
    size_t pos = 0;
    while (pos < total) {
        int sl = startLen(pos);
        if (!sl) { ++pos; continue; }
        size_t next = pos + sl;
        size_t nextSc = next;
        bool found = false;
        for (size_t k = next; k + 2 < total; ++k) {
            if (startLen(k)) { nextSc = k; found = true; break; }
        }
        size_t end = found ? nextSc : total;
        if (end > next) nals.push_back({ (const BYTE*)annexb.data() + next, end - next });
        pos = nextSc;
    }

    for (const Nal& nal : nals) {
        if (!nal.n) continue;
        const int type = nal.b[0] & 0x1F;
        if (type == 7 && g_remoteVideo.sps.empty())  g_remoteVideo.sps.assign(nal.b, nal.b + nal.n);
        if (type == 8 && g_remoteVideo.pps.empty())  g_remoteVideo.pps.assign(nal.b, nal.b + nal.n);
    }
    g_remoteVideo.haveSpsPps = !g_remoteVideo.sps.empty() && !g_remoteVideo.pps.empty();

    keyframe = false;
    for (const Nal& nal : nals) {
        if (nal.n && (nal.b[0] & 0x1F) == 5) { keyframe = true; break; }
    }

    // avcC 长度前缀 mdat
    std::string mdat;
    for (const Nal& nal : nals) {
        PutBe32(mdat, (uint32_t)nal.n);
        mdat.append((const char*)nal.b, nal.n);
    }

    // moof：mfhd + traf(tfhd/tfdt/trun)
    std::string tfhd;
    PutBe32(tfhd, 0); PutBe32(tfhd, 0x020008);          // default-base-is-moof | default-duration
    PutBe32(tfhd, 1);                                    // track id
    PutBe32(tfhd, 10000000 / kRemoteVideoFps);          // default sample duration
    std::string tfdt;
    PutBe32(tfdt, 0x01000000); PutBe64(tfdt, g_remoteVideo.decodeTime);
    std::string trun;
    PutBe32(trun, 0x000101);                             // data-offset | sample-size present
    PutBe32(trun, 1);                                    // sample count
    PutBe32(trun, 0);                                    // data offset（稍后回填）
    PutBe32(trun, (uint32_t)mdat.size());
    std::string traf;
    Mp4Box(traf, "tfhd", tfhd);
    Mp4Box(traf, "tfdt", tfdt);
    Mp4Box(traf, "trun", trun);
    std::string mfhd;
    PutBe32(mfhd, 0); PutBe32(mfhd, ++g_remoteVideo.seqNum);
    std::string moofPayload;
    Mp4Box(moofPayload, "mfhd", mfhd);
    Mp4Box(moofPayload, "traf", traf);

    // 先造一版 moof 取长度，回填 trun 的 data offset
    std::string moof;
    Mp4Box(moof, "moof", moofPayload);
    const uint32_t dataOffset = (uint32_t)moof.size() + 8;
    // 回填 trun 内的 data offset（trun 布局：flags4, count4, offset4, size4）
    // 直接重建 trun，避免在 moof 二进制里定位
    trun.clear();
    PutBe32(trun, 0x000101); PutBe32(trun, 1); PutBe32(trun, dataOffset); PutBe32(trun, (uint32_t)mdat.size());
    traf.clear();
    Mp4Box(traf, "tfhd", tfhd); Mp4Box(traf, "tfdt", tfdt); Mp4Box(traf, "trun", trun);
    moofPayload.clear();
    Mp4Box(moofPayload, "mfhd", mfhd); Mp4Box(moofPayload, "traf", traf);
    moof.clear();
    Mp4Box(moof, "moof", moofPayload);

    std::string mdatBox;
    PutBe32(mdatBox, (uint32_t)mdat.size() + 8);
    mdatBox.append("mdat", 4);
    mdatBox += mdat;

    fragment = moof + mdatBox;
    ++g_remoteVideo.decodeTime;
    return true;
}

static void RemoteVideoBuildInitSegment()
{
    if (g_remoteVideo.initBuilt || !g_remoteVideo.haveSpsPps) return;
    const int W = g_remoteVideo.width, H = g_remoteVideo.height;

    // avcC
    std::string avcC;
    avcC.push_back(1);
    avcC.push_back(g_remoteVideo.sps[1]);
    avcC.push_back(g_remoteVideo.sps[2]);
    avcC.push_back(g_remoteVideo.sps[3]);
    avcC.push_back((char)0xFF);                           // lengthSizeMinusOne = 3
    avcC.push_back((char)0xE1);                           // numSPS = 1
    PutBe16(avcC, (uint16_t)g_remoteVideo.sps.size());
    avcC.append((const char*)g_remoteVideo.sps.data(), g_remoteVideo.sps.size());
    avcC.push_back(1);                                   // numPPS = 1
    PutBe16(avcC, (uint16_t)g_remoteVideo.pps.size());
    avcC.append((const char*)g_remoteVideo.pps.data(), g_remoteVideo.pps.size());

    // avc1 可视采样条目
    std::string avc1;
    avc1.append(6, '\0');                                // reserved
    PutBe16(avc1, 1);                                    // data_ref_index
    avc1.append(2, '\0');                                // pre_defined
    avc1.append(2, '\0');                                 // reserved
    avc1.append(12, '\0');                               // pre_defined[3]
    PutBe16(avc1, (uint16_t)W); PutBe16(avc1, (uint16_t)H);
    PutBe32(avc1, 0x00480000); PutBe32(avc1, 0x00480000); // 96dpi
    avc1.append(4, '\0');
    PutBe16(avc1, 1);                                    // frame_count
    avc1.append(32, '\0');                               // compressorname
    PutBe16(avc1, 24);                                   // depth
    PutBe16(avc1, (uint16_t)-1);                         // pre_defined
    Mp4Box(avc1, "avcC", avcC);

    std::string stsd;
    PutBe32(stsd, 0); PutBe32(stsd, 1);
    Mp4Box(stsd, "avc1", avc1);

    std::string stts; PutBe32(stts, 0); PutBe32(stts, 1); PutBe32(stts, 0); PutBe32(stts, 0);
    std::string stsc; PutBe32(stsc, 0); PutBe32(stsc, 1); PutBe32(stsc, 1); PutBe32(stsc, 0); PutBe32(stsc, 1);
    std::string stsz; PutBe32(stsz, 0); PutBe32(stsz, 0); PutBe32(stsz, 0);
    std::string stco; PutBe32(stco, 0); PutBe32(stco, 0);

    std::string stbl;
    Mp4Box(stbl, "stsd", stsd); Mp4Box(stbl, "stts", stts); Mp4Box(stbl, "stsc", stsc);
    Mp4Box(stbl, "stsz", stsz); Mp4Box(stbl, "stco", stco);

    std::string dref; PutBe32(dref, 0); PutBe32(dref, 1);
    { std::string url; PutBe32(url, 0); PutBe32(url, 0); Mp4Box(dref, "url ", url); }
    std::string dinf; Mp4Box(dinf, "dref", dref);

    std::string vmhd; PutBe32(vmhd, 0); PutBe32(vmhd, 1); vmhd.append(2, '\0'); vmhd.append(6, '\0');
    std::string minf;
    Mp4Box(minf, "vmhd", vmhd); Mp4Box(minf, "dinf", dinf); Mp4Box(minf, "stbl", stbl);

    std::string hdlr;
    PutBe32(hdlr, 0); PutBe32(hdlr, 0); hdlr.append("vide", 4);
    hdlr.append(12, '\0'); hdlr.push_back('\0');
    std::string mdhd;
    PutBe32(mdhd, 0); PutBe32(mdhd, 0); PutBe32(mdhd, 0);
    PutBe32(mdhd, 1000); PutBe32(mdhd, 0); PutBe16(mdhd, 0x55C4); PutBe16(mdhd, 0);
    std::string mdia;
    Mp4Box(mdia, "mdhd", mdhd); Mp4Box(mdia, "hdlr", hdlr); Mp4Box(mdia, "minf", minf);

    std::string tkhd;
    PutBe32(tkhd, 0); PutBe32(tkhd, 0); PutBe32(tkhd, 0);
    PutBe32(tkhd, 1); PutBe32(tkhd, 0); PutBe32(tkhd, 0);
    tkhd.append(8, '\0');
    PutBe16(tkhd, 0); PutBe16(tkhd, 0); PutBe16(tkhd, 0); PutBe16(tkhd, 0);
    { static const BYTE identity[36] = {
        0,0x10,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0x10,0,0, 0,0,0,0,
        0,0,0,0, 0,0,0,0, 0x40,0,0,0 };
        tkhd.append((const char*)identity, 36);
    }
    PutBe32(tkhd, (uint32_t)W << 16); PutBe32(tkhd, (uint32_t)H << 16);
    std::string trak;
    Mp4Box(trak, "tkhd", tkhd); Mp4Box(trak, "mdia", mdia);

    std::string mvhd;
    PutBe32(mvhd, 0); PutBe32(mvhd, 0); PutBe32(mvhd, 0);
    PutBe32(mvhd, 1000); PutBe32(mvhd, 0);
    PutBe32(mvhd, 0x00010000); PutBe16(mvhd, 0x0100);
    mvhd.append(10, '\0');
    { static const BYTE identity[36] = {
        0,0x10,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0x10,0,0, 0,0,0,0,
        0,0,0,0, 0,0,0,0, 0x40,0,0,0 };
        mvhd.append((const char*)identity, 36);
    }
    mvhd.append(24, '\0'); PutBe32(mvhd, 2);

    std::string moov;
    Mp4Box(moov, "mvhd", mvhd); Mp4Box(moov, "trak", trak);

    std::string ftyp;
    PutBe32(ftyp, 16); ftyp.append("ftyp", 4);
    ftyp.append("mp42", 4); PutBe32(ftyp, 0); ftyp.append("mp42", 4); ftyp.append("isom", 4);

    g_remoteVideo.initSegment = ftyp + moov;
    g_remoteVideo.initBuilt = true;
}

static void SendRemoteVideoInitTo(UINT32 clientId)
{
    if (g_remoteVideoInitSent.count(clientId)) return;
    if (g_remoteVideo.initSegment.empty()) return;
    std::string head;
    AppendRemoteFrameHeader(head, 1, 0, 0, g_remoteVideo.width, g_remoteVideo.height,
                            g_remoteVideo.width, g_remoteVideo.height);
    head += g_remoteVideo.initSegment;
    g_remote.SendBinary(clientId, head);
    g_remoteVideoInitSent.insert(clientId);

    // 把 SPS 推导出的 codecs 字符串走文本通道告诉网页端（MSE 注册 SourceBuffer 用）
    if (g_remoteVideo.sps.size() >= 4) {
        char codecs[32];
        snprintf(codecs, sizeof(codecs), "avc1.%02X%02X%02X",
                 g_remoteVideo.sps[1], g_remoteVideo.sps[2], g_remoteVideo.sps[3]);
        std::string msg = "{\"type\":\"videoCodec\",\"codecs\":\"";
        msg += codecs;
        msg += "\"}";
        g_remote.Send(clientId, msg);
    }
}

// ---- 推流工作线程：编码 + 发送在后台完成，主线程只投递最新一帧快照 ----

// worker 内：把一帧 H.264 分片/初始化段投递给任务快照中的客户端。
static void RemoteDeliverH264(const RemoteVideoJob& job, const std::string& fragment)
{
    for (UINT32 clientId : job.clients) {
        SendRemoteVideoInitTo(clientId);
        std::string head;
        AppendRemoteFrameHeader(head, 2, 0, 0, job.w, job.h, job.w, job.h);
        head += fragment;
        g_remote.SendBinary(clientId, head);
    }
}

// worker 内：JPEG 瓦片兜底编码并投递。瓦片比对基准由 worker 独占。
static void RemoteDeliverJpeg(RemoteVideoJob& job)
{
    const int w = job.w, h = job.h;
    const std::vector<BYTE>& frame = job.bgra;
    const UINT64 now = GetTickCount64();
    const bool sizeChanged = (w != g_remotePrevW || h != g_remotePrevH ||
                              g_remotePrevFrame.size() != frame.size());
    const bool periodic = (now - g_remoteFullRefreshAt) >= kRemoteFullRefreshMs;
    bool full = job.forceFull || g_remoteForceFull || sizeChanged || periodic || g_remotePrevFrame.empty();

    RECT area{ 0, 0, w, h };
    if (!full && !ComputeRemoteChangedRect(frame, w, h, area)) {
        g_remotePrevFrame = frame;
        return;
    }

    std::string jpeg;
    const ULONG quality = full ? kRemoteFullQuality : kRemotePatchQuality;
    if (!EncodeRemoteControlJpeg(frame, w, h, area, quality, jpeg)) {
        g_remoteForceFull = true;
        return;
    }

    std::string payload;
    payload.reserve(13 + jpeg.size());
    // 类型 3=整帧 JPEG，4=局部区块 JPEG；1/2 保留给 H.264 初始化段/分片
    AppendRemoteFrameHeader(payload, full ? (BYTE)3 : (BYTE)4,
                            area.left, area.top, area.right - area.left, area.bottom - area.top, w, h);
    payload += jpeg;

    g_remotePrevFrame = frame;
    g_remotePrevW = w;
    g_remotePrevH = h;
    if (full) {
        g_remoteFullRefreshAt = now;
        g_remoteForceFull = false;
    }
    g_remoteLastControlFrameMs = now;

    for (UINT32 clientId : job.clients) g_remote.SendBinary(clientId, payload);
}

// worker 内：先尝试 H.264 硬编码，失败回落 JPEG 瓦片。
static void RemoteProduceAndSend(RemoteVideoJob& job)
{
    if (RemoteVideoEnsureEncoder(job.w, job.h)) {
        std::string fragment;
        bool keyframe = false;
        const bool encoded = RemoteVideoEncodeFrame(job.bgra, job.w, job.h, fragment, keyframe);
        if (encoded && g_remoteVideo.haveSpsPps) {
            RemoteVideoBuildInitSegment();
            RemoteDeliverH264(job, fragment);
            return;
        }
        // 编码器已建立但本轮尚未吐出数据（编码器延迟/缓冲）：暖机后（已拿到 SPS/PPS）
        // 直接跳过这一帧，避免每帧回退到全帧 JPEG 编码把吞吐拖慢；冷启动还没拿到
        // SPS/PPS 时仍走到下面的 JPEG 兜底保持画面。
        if (!encoded && g_remoteVideo.haveSpsPps) return;
    }
    RemoteDeliverJpeg(job);
}

static void RemoteVideoWorkerMain()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    RemoteVideoJob job;
    while (true) {
        {
            std::unique_lock<std::mutex> lk(g_remoteVideoMutex);
            g_remoteVideoCv.wait(lk, [&] { return !g_remoteVideoWorkerRun || g_remoteVideoJobPending; });
            if (!g_remoteVideoWorkerRun) break;
            job = std::move(g_remoteVideoJob);
            g_remoteVideoJobPending = false;
        }
        if (!job.valid || job.bgra.empty()) continue;
        RemoteProduceAndSend(job);
    }
    CoUninitialize();
}

static void RemoteVideoWorkerStart()
{
    if (g_remoteVideoWorkerRun.exchange(true)) return;
    g_remoteVideoWorker = std::thread(&RemoteVideoWorkerMain);
}

static void RemoteVideoWorkerStop()
{
    {
        std::lock_guard<std::mutex> lk(g_remoteVideoMutex);
        g_remoteVideoWorkerRun = false;
        g_remoteVideoJobPending = false;
    }
    g_remoteVideoCv.notify_one();
    if (g_remoteVideoWorker.joinable()) g_remoteVideoWorker.join();
    // 线程已退出：释放其持有的编码器/MFT，避免跨线程复用失效的 COM 对象
    g_remoteVideo = RemoteVideoState{};
    g_remoteVideoInitSent.clear();
}

static void RemoteVideoPublish(std::vector<BYTE> bgra, int w, int h, bool forceFull,
                               UINT32 onlyClient)
{
    RemoteVideoWorkerStart();
    std::vector<UINT32> clients;
    if (onlyClient) clients.push_back(onlyClient);
    else clients.assign(g_remoteControlClients.begin(), g_remoteControlClients.end());
    {
        std::lock_guard<std::mutex> lk(g_remoteVideoMutex);
        g_remoteVideoJob.bgra = std::move(bgra);
        g_remoteVideoJob.w = w;
        g_remoteVideoJob.h = h;
        g_remoteVideoJob.forceFull = forceFull;
        g_remoteVideoJob.clients = std::move(clients);
        g_remoteVideoJob.valid = true;
        g_remoteVideoJobPending = true;
    }
    g_remoteVideoCv.notify_one();
}

static void SendRemoteControlPayload(UINT32 onlyClient, const std::string& payload)
{
    if (payload.empty()) return;
    if (onlyClient) {
        if (g_remoteControlClients.count(onlyClient)) g_remote.SendBinary(onlyClient, payload);
        return;
    }
    for (UINT32 clientId : g_remoteControlClients) g_remote.SendBinary(clientId, payload);
}

static void SendRemoteControlHeartbeat(UINT32 onlyClient)
{
    static const std::string kHeartbeat(1, '\0');
    SendRemoteControlPayload(onlyClient, kHeartbeat);
}

static void SendRemoteControlFrames(UINT32 onlyClient = 0, bool forceFull = false)
{
    if (!g_remote.IsReady() || g_remoteControlClients.empty()) return;
    if (onlyClient && !g_remoteControlClients.count(onlyClient)) return;

    const UINT64 presentSerial = g_renderer.PresentSerial();
    const bool newFrame = presentSerial != g_remoteLastCaptureSerial;
    // 还留着一份已提交但没取走的回读结果时也要跑一轮，否则最后一帧会一直卡在
    // 待取状态，网页端画面永远比主机慢一帧，直到两秒后的整帧刷新才纠正。
    const bool pendingReadback = g_renderer.HasPendingReadback();
    // 主机画面没有新的呈现：只发心跳维持帧率统计，不做回读、比对和编码
    if (!newFrame && !pendingReadback && !forceFull && !g_remoteForceFull) {
        SendRemoteControlHeartbeat(onlyClient);
        return;
    }

    std::vector<BYTE> frame;
    int w = 0, h = 0;
    if (!CaptureRemoteControlPixels(frame, w, h, newFrame)) {
        SendRemoteControlHeartbeat(onlyClient);
        return;
    }
    g_remoteLastCaptureSerial = presentSerial;

    // 编码与发送交给后台 worker；主线程不被 H.264/JPEG 编码与 WS 发送阻塞。
    RemoteVideoPublish(std::move(frame), w, h, forceFull, onlyClient);
}

// ---------- 远程控制输入：虚拟指针 ----------
// 不再使用 InjectTouchInput：注入的触控在部分系统/驱动组合下会被系统丢弃，
// 表现为网页端点得再准、主机端也毫无反应。虚拟指针走进程内 PointerDown/Move/Up，
// 与真实触屏复用同一套命中测试、书写会话和多指逻辑，响应也更直接。
static void RemoteControlTouch(UINT32 clientId, const std::string& remoteId,
                               const std::string& phase, double nx, double ny)
{
    if (!g_hBoard || !g_remoteControlClients.count(clientId)) return;
    if (remoteId.empty() || remoteId.size() > 40) return;
    if (phase != "down" && phase != "move" && phase != "up" && phase != "cancel") return;

    RECT rc{};
    GetClientRect(g_hBoard, &rc);
    const int W = rc.right - rc.left, H = rc.bottom - rc.top;
    if (W <= 0 || H <= 0) return;
    POINT point{};
    point.x = (LONG)std::lround(std::clamp(nx, 0.0, 1.0) * (double)(W - 1));
    point.y = (LONG)std::lround(std::clamp(ny, 0.0, 1.0) * (double)(H - 1));

    const std::string key = std::to_string(clientId) + ":" + remoteId;
    auto binding = g_remoteTouchIds.find(key);

    if (phase == "down") {
        // 同一网页触点重复按下、或并发触点数超限时忽略
        if (binding != g_remoteTouchIds.end() || g_virtualPointers.size() >= 32) return;
        const UINT32 pointerId = AllocateVirtualPointer();
        if (!pointerId) return;
        g_virtualPointers[pointerId] = point;
        g_remoteTouchIds[key] = RemoteTouchBinding{ clientId, pointerId };
        PointerDown(g_hBoard, pointerId);
        return;
    }
    if (binding == g_remoteTouchIds.end()) return;
    const UINT32 pointerId = binding->second.pointerId;
    auto virtualPointer = g_virtualPointers.find(pointerId);
    if (virtualPointer == g_virtualPointers.end()) {
        g_remoteTouchIds.erase(binding);
        return;
    }
    virtualPointer->second = point;
    if (phase == "move") {
        PointerMove(g_hBoard, pointerId);
        return;
    }
    // up / cancel：先按最后位置收尾，再释放虚拟指针
    PointerUp(g_hBoard, pointerId);
    g_virtualPointers.erase(virtualPointer);
    g_remoteTouchIds.erase(binding);
}

static void EndRemoteTouchesForClient(UINT32 clientId)
{
    if (clientId == 0) g_remoteVideoInitSent.clear();
    else g_remoteVideoInitSent.erase(clientId);

    std::vector<std::pair<std::string, UINT32>> ending;
    ending.reserve(g_remoteTouchIds.size());
    for (const auto& kv : g_remoteTouchIds) {
        if (clientId == 0 || kv.second.clientId == clientId)
            ending.push_back({ kv.first, kv.second.pointerId });
    }
    if (ending.empty()) return;
    if (!g_hBoard) {
        g_remoteTouchIds.clear();
        g_virtualPointers.clear();
        return;
    }
    for (const auto& entry : ending) {
        PointerUp(g_hBoard, entry.second);
        g_virtualPointers.erase(entry.second);
        g_remoteTouchIds.erase(entry.first);
    }
}

// ---------- 热点协同展台：纯相册展台、照片查看、视图同步与图片上传 ----------

static void RemoteStageSyncNow()
{
    SendRemotePhotoList();
    RefreshLayout();
    RenderFrame(true);
    RemoteSyncNow();
}

// 网页端点击「展台模式」：主机启动视频展台，但绝不启动摄像头，只使用相册照片。
static void RemoteEnterAlbumOnlyStage()
{
    // 先置位再收尾：StopVideoMode -> ReturnToCamera 会检查该标志，避免它顺手启动摄像头。
    g_state.videoAlbumOnly = true;
    if (g_state.videoActive) StopVideoMode();
    g_state.transparentMode = false;
    g_state.videoAlbumOnly = true;
    g_state.videoActive = true;
    g_state.videoRotation = 0;
    g_state.videoWidth = g_state.videoHeight = 0;
    g_state.videoMenuOpen = false;
    g_state.videoStatus = L"协同展台：请选择相册照片，或等待网页端上传图片";
    g_camera.Stop();
    KillTimer(g_hBoard, IDT_VIDEO_POLL);
    g_videoBmp.Reset();
    g_videoBmpW = g_videoBmpH = 0;
    g_videoSeq = 0;
    g_videoBmpRot = -1;
    ResetVideoView();
    g_state.albumViewIndex = -1;
    g_state.albumOpen = false;
    ResetVideoModal();
    ClearBoardContent();
    g_state.currentColor = ParseHex(L"#ff1000");
    g_state.currentSize = kSizes[1];
    SetTool(ToolType::Mouse);
    DeleteExpiredAlbumPhotos();
    RefreshAlbumPhotos();
    RemoteStageSyncNow();
}

static void RemoteExitAlbumOnlyStage()
{
    if (g_state.videoActive) StopVideoMode();
    RefreshLayout();
    RenderFrame(true);
    RemoteSyncNow();
}

// 网页端打开相册中的某张照片，主机同步进入照片查看与批注状态。
static void RemoteViewAlbumPhoto(const std::string& name)
{
    if (name.empty()) {
        if (g_state.albumViewIndex >= 0) {
            ReturnToCamera(false);
            RemoteStageSyncNow();
        }
        return;
    }
    int wn = MultiByteToWideChar(CP_UTF8, 0, name.c_str(), (int)name.size(), nullptr, 0);
    if (wn <= 0 || wn > 260) return;
    std::wstring wname((size_t)wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, name.c_str(), (int)name.size(), wname.data(), wn);
    if (wname.find_first_of(L"\\/") != std::wstring::npos) return;
    RefreshAlbumPhotos();
    int idx = -1;
    for (int i = 0; i < (int)g_photos.size(); ++i) {
        if (RemoteAlbumFileName(g_photos[i].path) == wname) { idx = i; break; }
    }
    if (idx < 0) { SendRemotePhotoList(); return; }
    g_state.albumViewIndex = idx;
    g_photoBmp = g_res.LoadBitmapFromFile(g_photos[idx].path);
    g_camera.Stop();
    KillTimer(g_hBoard, IDT_VIDEO_POLL);
    ClearBoardContent();
    ResetVideoView();
    RemoteStageSyncNow();
}

// 网页端上传的本机照片：WebSocket 二进制帧，格式为
// "IBUP\n" + UTF-8 文件名 + "\n" + 原始图片字节。落盘到主机相册目录后广播给所有终端。
static void HandleRemoteUpload(UINT32 clientId, const std::string& payload)
{
    static const std::string magic = "IBUP\n";
    // 无论成功失败都回执，网页端据此确认/重试，避免上传静默丢失。
    auto ack = [&](const std::string& fileName, bool ok, const char* reason) {
        std::string out = "{\"type\":\"photoAck\",\"name\":\"" + RemoteEscape(fileName) +
                          "\",\"ok\":" + (ok ? "true" : "false") +
                          ",\"reason\":\"" + reason + "\"}";
        g_remote.Send(clientId, out);
    };
    if (payload.size() < magic.size() || payload.compare(0, magic.size(), magic) != 0) return;
    size_t nl = payload.find('\n', magic.size());
    if (nl == std::string::npos) return;
    std::string name = payload.substr(magic.size(), nl - magic.size());
    const char* bytes = payload.data() + nl + 1;
    size_t size = payload.size() - nl - 1;
    if (name.empty() || name.size() > 180 || size == 0 || size > 30 * 1024 * 1024) {
        ack(name, false, "invalid-size"); return;
    }
    if (name.find_first_of("/\\") != std::string::npos ||
        name.find('\0') != std::string::npos || name == "." || name == "..") {
        ack(name, false, "invalid-name"); return;
    }
    int wn = MultiByteToWideChar(CP_UTF8, 0, name.c_str(), (int)name.size(), nullptr, 0);
    if (wn <= 0 || wn > 260) { ack(name, false, "invalid-name"); return; }
    std::wstring wname((size_t)wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, name.c_str(), (int)name.size(), wname.data(), wn);
    if (!IsAlbumImageFile(wname)) { ack(name, false, "invalid-ext"); return; }
    // 只按最小的必要魔数校验，避免某些合法 JPEG/PNG 因非标准前导块被误拒。
    auto lowerExt = [](std::wstring s) {
        for (auto& c : s) c = (wchar_t)std::towlower(c);
        return s;
    };
    std::wstring ext = lowerExt(wname.substr(wname.rfind(L'.')));
    const bool isJpegData = size >= 2 && (unsigned char)bytes[0] == 0xFF && (unsigned char)bytes[1] == 0xD8;
    const bool isPngData = size >= 4 && (unsigned char)bytes[0] == 0x89 &&
                           (unsigned char)bytes[1] == 0x50 && (unsigned char)bytes[2] == 0x4E &&
                           (unsigned char)bytes[3] == 0x47;
    const bool isBmpData = size >= 2 && bytes[0] == 'B' && bytes[1] == 'M';
    if (!isJpegData && !isPngData && !isBmpData) { ack(name, false, "invalid-image"); return; }
    // 后缀与真实内容不一致（部分手机相册导出的图片很常见）时按魔数纠正，
    // 不再把合法图片误判为格式错误；回执仍使用网页端原始文件名以便匹配。
    const wchar_t* wanted = isJpegData ? L".jpg" : (isPngData ? L".png" : L".bmp");
    if (ext != wanted && !(isJpegData && ext == L".jpeg")) {
        wname = wname.substr(0, wname.rfind(L'.')) + wanted;
    }
    std::wstring path = VideoAlbumDirectory() + L"\\" + wname;
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        ack(name, true, "exists"); // 重传命中同名文件，视为成功，不重复刷新
        return;
    }
    // 先写 .part 再原子改名，避免相册刷新读到只写了一半的图片。
    std::wstring part = path + L".part";
    {
        std::ofstream f(part, std::ios::binary | std::ios::trunc);
        if (!f) { ack(name, false, "open-failed"); return; }
        f.write(bytes, (std::streamsize)size);
        f.flush();
        if (!f) { f.close(); DeleteFileW(part.c_str()); ack(name, false, "write-failed"); return; }
    }
    {
        std::ifstream check(part, std::ios::binary | std::ios::ate);
        if (!check || (std::streamoff)check.tellg() != (std::streamoff)size) {
            check.close(); DeleteFileW(part.c_str()); ack(name, false, "write-failed"); return;
        }
    }
    if (!MoveFileW(part.c_str(), path.c_str())) {
        DeleteFileW(part.c_str());
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
            ack(name, false, "move-failed"); return;
        }
    }
    ack(name, true, "ok");
    g_state.videoStatus = L"已接收网页端上传的图片：" + wname;
    RefreshAlbumPhotos();
    RemoteStageSyncNow();
}

// 分块上传：网页端把一张图片拆成若干小二进制帧发送，主机按客户端重组后
// 复用上面的统一落盘与回执逻辑。单帧不再依赖浏览器自动切片，任一片的网络
// 抖动也不会让整张大图报废。帧格式："IBUPC\n<name>\n<seq>\n<total>\n<chunk>"。
struct RemoteUploadAssembly
{
    std::string name;
    size_t total = 0;
    size_t received = 0;
    std::vector<std::string> chunks;
    ULONGLONG started = 0;
};
static std::unordered_map<UINT32, RemoteUploadAssembly> g_remoteUploadAssemblies;

static void HandleRemoteUploadChunk(UINT32 clientId, const std::string& payload)
{
    static const std::string magic = "IBUPC\n";
    if (payload.size() < magic.size() || payload.compare(0, magic.size(), magic) != 0) return;
    const size_t n1 = payload.find('\n', magic.size());
    if (n1 == std::string::npos) return;
    const size_t n2 = payload.find('\n', n1 + 1);
    if (n2 == std::string::npos) return;
    const size_t n3 = payload.find('\n', n2 + 1);
    if (n3 == std::string::npos) return;
    const std::string name = payload.substr(magic.size(), n1 - magic.size());
    const std::string seqText = payload.substr(n1 + 1, n2 - n1 - 1);
    const std::string totalText = payload.substr(n2 + 1, n3 - n2 - 1);
    if (name.empty() || name.size() > 180 ||
        name.find_first_of("/\\") != std::string::npos || name.find('\0') != std::string::npos) return;
    char* endSeq = nullptr, * endTotal = nullptr;
    const unsigned long seq = std::strtoul(seqText.c_str(), &endSeq, 10);
    const unsigned long total = std::strtoul(totalText.c_str(), &endTotal, 10);
    if (!endSeq || *endSeq || !endTotal || *endTotal ||
        total == 0 || total > 512 || seq >= total) return;
    const size_t chunkSize = payload.size() - n3 - 1;
    if (chunkSize > 512 * 1024) return;
    const char* chunk = payload.data() + n3 + 1;

    const ULONGLONG now = GetTickCount64();
    for (auto it = g_remoteUploadAssemblies.begin(); it != g_remoteUploadAssemblies.end();) {
        if (now - it->second.started > 120000) it = g_remoteUploadAssemblies.erase(it);
        else ++it;
    }
    auto& a = g_remoteUploadAssemblies[clientId];
    if (a.name != name || a.total != total || now - a.started > 120000) {
        a = RemoteUploadAssembly();
        a.name = name;
        a.total = total;
        a.chunks.resize(total);
        a.started = now;
    }
    if (a.chunks[seq].empty()) {
        a.chunks[seq].assign(chunk, chunkSize);
        ++a.received;
    }
    if (a.received < a.total) return;
    std::string full = "IBUP\n" + name + "\n";
    size_t bytes = 0;
    for (const auto& c : a.chunks) bytes += c.size();
    full.reserve(full.size() + bytes);
    for (const auto& c : a.chunks) full += c;
    g_remoteUploadAssemblies.erase(clientId);
    HandleRemoteUpload(clientId, full);
}

static void HandleRemoteMessage(UINT32 clientId, const std::string& json)
{
    std::string type;
    if (!RemoteString(json, "type", type)) return;
    if (type == "hello") {
        g_remote.Send(clientId, BuildRemoteSnapshot());
        SendRemotePhotoList(clientId);
        return;
    }
    if (type == "photoList") { SendRemotePhotoList(clientId); return; }
    if (type == "videoMode") {
        std::string on;
        if (!RemoteString(json, "on", on)) return;
        if (on == "true") RemoteEnterAlbumOnlyStage();
        else if (on == "false") RemoteExitAlbumOnlyStage();
        return;
    }
    if (type == "photoSelect") {
        std::string name;
        if (!RemoteString(json, "name", name)) return;
        RemoteViewAlbumPhoto(name);
        return;
    }
    if (type == "albumClear") {
        ClearAlbumPhotos();
        RemoteStageSyncNow();
        return;
    }
    if (type == "videoView") {
        if (!g_state.videoActive) return;
        double scale = 1, tx = 0, ty = 0;
        if (!RemoteNumberValue(json, "scale", scale)) return;
        RemoteNumberValue(json, "tx", tx); RemoteNumberValue(json, "ty", ty);
        RECT rc{}; GetClientRect(g_hBoard, &rc);
        float W = (float)(std::max)(1L, rc.right - rc.left);
        float H = (float)(std::max)(1L, rc.bottom - rc.top);
        g_state.videoScale = (float)std::clamp(scale, 1.0, 8.0);
        g_state.videoTX = (float)std::clamp(tx * W, -20.0 * W, 20.0 * W);
        g_state.videoTY = (float)std::clamp(ty * H, -20.0 * H, 20.0 * H);
        RenderLiveStrokes();
        RenderFrame(true);
        RemoteSyncNow();
        return;
    }
    if (type == "controlMode") {
        std::string mode;
        if (!RemoteString(json, "mode", mode)) return;
        if (mode == "remote") {
            const bool first = !g_remoteControlClients.count(clientId);
            g_remoteControlClients.insert(clientId);
            SetTimer(g_hBoard, IDT_REMOTE_CONTROL, 16, nullptr);
            if (first) {
                // 新客户端进入远程控制：先清掉本机缓存的比对基准，立即发一张整帧
                g_remotePrevFrame.clear();
                g_remotePrevW = g_remotePrevH = 0;
                g_remoteLastCaptureSerial = 0;
            }
        } else {
            EndRemoteTouchesForClient(clientId);
            g_remoteControlClients.erase(clientId);
            if (g_remoteControlClients.empty() && g_hBoard) {
                KillTimer(g_hBoard, IDT_REMOTE_CONTROL);
                // 先停推流线程并 join，确保 worker 不再访问比对基准后再释放整屏缓存
                RemoteVideoWorkerStop();
                g_remotePrevFrame.clear();
                g_remotePrevW = g_remotePrevH = 0;
            }
        }
        RECT rc{};
        if (g_hBoard) GetClientRect(g_hBoard, &rc);
        std::string ack = "{\"type\":\"controlMode\",\"mode\":\"" + mode +
                          "\",\"w\":" + std::to_string(rc.right - rc.left) +
                          ",\"h\":" + std::to_string(rc.bottom - rc.top) + "}";
        g_remote.Send(clientId, ack);
        if (mode == "remote") SendRemoteControlFrames(clientId, true);
        return;
    }
    if (type == "controlRefresh") {
        // 网页端丢了局部帧（解码失败/卡顿跳帧）：重发一张整帧重新对齐
        if (g_remoteControlClients.count(clientId)) {
            g_remoteForceFull = true;
            SendRemoteControlFrames(clientId, true);
        }
        return;
    }
    if (type == "remoteTouch") {
        std::string id, phase;
        double x = 0, y = 0;
        if (RemoteString(json, "id", id) && RemoteString(json, "phase", phase) &&
            RemoteNumberValue(json, "x", x) && RemoteNumberValue(json, "y", y)) {
            RemoteControlTouch(clientId, id, phase, x, y);
        }
        return;
    }
    if (type == "ping") {
        double t = 0;
        RemoteNumberValue(json, "t", t);
        g_remote.Send(clientId, "{\"type\":\"pong\",\"t\":" + std::to_string(t) + "}");
        return;
    }
    if (type == "lottery") { RunLottery(g_hBoard); return; }
    if (type == "lotteryClose") { BeginLotteryClose(g_hBoard); return; }
    if (type == "pan") {
        double px = 0, py = 0;
        if (RemoteNumberValue(json, "x", px) && RemoteNumberValue(json, "y", py)) {
            RECT rc; GetClientRect(g_hBoard, &rc);
            float W = (float)(std::max)(1L, rc.right - rc.left);
            float H = (float)(std::max)(1L, rc.bottom - rc.top);
            g_state.panX = (float)(-px * W);
            g_state.panY = (float)(-py * H);
            RemoteSyncSoon();
            RenderFrameNow();
        }
        return;
    }
    // 不再转发网页原始 begin/points/end。所有客户端统一接收主机处理后的
    // 权威快照，避免原始消息、增量帧和旧快照互相覆盖。

    if (type == "shape") {
        std::string kind, color;
        RemoteString(json, "kind", kind); RemoteString(json, "color", color);
        double width = 2.5;
        RemoteNumberValue(json, "width", width);
        RECT rc; GetClientRect(g_hBoard, &rc);
        float W = (float)(rc.right - rc.left), H = (float)(rc.bottom - rc.top);
        float viewScale = g_state.videoActive ? g_state.videoScale : 1.f;
        auto point = [&](const char* xKey, const char* yKey, Pt& p) {
            double x = 0, y = 0;
            if (!RemoteNumberValue(json, xKey, x) || !RemoteNumberValue(json, yKey, y) ||
                std::abs(x) > 100.0 || std::abs(y) > 100.0) return false;
            p = ToLogicalPt((float)(x * W), (float)(y * H));
            return true;
        };
        auto s = std::make_shared<Stroke>();
        s->width = (float)std::clamp(width, 0.5, 100.0);
        std::wstring wc = color.empty() ? L"#ffffff" : std::wstring(color.begin(), color.end());
        s->color = ParseHex(wc);
        bool valid = true;
        if (kind == "circle") {
            s->kind = StrokeKind::Circle;
            double r = 0;
            Pt c{};
            valid = point("cx", "cy", c) && RemoteNumberValue(json, "r", r);
            s->cx = c.x; s->cy = c.y;
            s->r = (float)std::clamp(r * W / viewScale, 0.0, 1000000.0);
        } else if (kind == "line" || kind == "dashed") {
            s->kind = kind == "line" ? StrokeKind::Line : StrokeKind::Dashed;
            Pt a{}, b{};
            valid = point("x1", "y1", a) && point("x2", "y2", b);
            s->x1 = a.x; s->y1 = a.y; s->x2 = b.x; s->y2 = b.y;
        } else if (kind == "coord" || kind == "quadrant") {
            Pt p{}; valid = point("sx", "sy", p);
            s->sx = p.x; s->sy = p.y;
            if (kind == "coord") {
                s->kind = StrokeKind::CoordSys;
                double size = 0; valid = valid && RemoteNumberValue(json, "ssize", size);
                s->ssize = (float)std::clamp(size * W / viewScale, 1.0, 1000000.0);
            } else {
                s->kind = StrokeKind::Quadrant;
                double qw = 0, qh = 0;
                valid = valid && RemoteNumberValue(json, "qw", qw) && RemoteNumberValue(json, "qh", qh);
                s->qw = (float)std::clamp(qw * W / viewScale, 0.0, 1000000.0);
                s->qh = (float)std::clamp(qh * H / viewScale, 0.0, 1000000.0);
            }
        } else valid = false;
        if (valid) {
            g_state.strokes.push_back(s);
            UndoEntry op; op.type = UndoEntry::Add; op.stroke = s;
            PushUndo(g_state, op);
            RenderAll(); RenderLiveStrokes(); RenderFrame(true); RemoteSyncNow();
        }
        return;
    }

    if (type == "undo") {
        CommitRemoteSessions();
        Undo(g_state);
        RenderAll(); ClearLiveStrokes(); RenderFrame(true); RemoteSyncNow();
        return;
    }
    if (type == "clear") {
        CommitRemoteSessions();
        ClearAll(g_state);
        RenderAll(); ClearLiveStrokes(); RenderFrame(true); RemoteSyncNow();
        return;
    }
    if (type == "page") {
        CommitRemoteSessions();
        double dir = 0; RemoteNumberValue(json, "dir", dir);
        if (!g_state.pptActive) { if (dir < 0) PrevPage(); else if (dir > 0) NextPage(); }
        ClearLiveStrokes(); RenderFrame(true); RemoteSyncNow();
        return;
    }

    std::string id;
    if (!RemoteString(json, "id", id) || id.empty() || id.size() > 80) return;
    if (type == "begin") {
        if (g_remoteSessions.count(id) || g_remoteSessions.size() >= 32) return;
        double nx = 0, ny = 0, width = 2.5, radius = 25;
        if (!RemoteNumberValue(json, "x", nx) || !RemoteNumberValue(json, "y", ny)) return;
        RemoteNumberValue(json, "width", width); RemoteNumberValue(json, "radius", radius);
        if (std::abs(nx) > 100.0 || std::abs(ny) > 100.0) return;
        RECT rc; GetClientRect(g_hBoard, &rc);
        float W = (float)(std::max)(1L, rc.right - rc.left);
        float H = (float)(std::max)(1L, rc.bottom - rc.top);
        Pt p = ToLogicalPt((float)(nx * W), (float)(ny * H));
        UINT32 pointer = ++g_nextRemotePointer;
        if (g_nextRemotePointer >= 0xFFFFFFF0) g_nextRemotePointer = 0xF0000000;
        g_remoteSessions[id] = pointer;
        g_remoteOwners[pointer] = clientId;
        auto& session = g_pointerSessions[pointer];
        session.remote = true;
        session.last = p;
        session.remoteRadius = (float)std::clamp(radius, 2.0, 300.0);
        std::string tool, color;
        RemoteString(json, "tool", tool); RemoteString(json, "color", color);
        if (tool == "eraser") {
            session.erasing = true;
            session.erasePath = { p };
            auto entries = EraseStrokesLive(g_state, session.erasePath, session.remoteRadius);
            session.remoteEraseEntries.insert(session.remoteEraseEntries.end(), entries.begin(), entries.end());
        } else {
            auto s = std::make_shared<Stroke>();
            s->kind = StrokeKind::Pen;
            s->width = (float)std::clamp(width, 0.5, 100.0);
            std::wstring wc = color.empty() ? L"#ffffff" : std::wstring(color.begin(), color.end());
            s->color = ParseHex(wc);
            s->pts.push_back(p);
            session.stroke = s;
        }
        g_remote.Send(clientId, "{\"type\":\"beginAck\",\"id\":\"" + id + "\"}");
        if (session.erasing) {
            RenderAll();
            RemoteSyncSoon();
        }
        RenderLiveStrokes();
        RenderFrameNow();
        RemoteLiveSoon();
        return;
    }

    auto remote = g_remoteSessions.find(id);
    if (remote == g_remoteSessions.end()) return;
    auto owner = g_remoteOwners.find(remote->second);
    if (owner == g_remoteOwners.end() || owner->second != clientId) return;
    auto sessionIt = g_pointerSessions.find(remote->second);
    if (sessionIt == g_pointerSessions.end()) return;
    auto& session = sessionIt->second;
    if (type == "points") {
        auto pts = RemotePoints(json);
        if (pts.empty()) return;
        RECT rc; GetClientRect(g_hBoard, &rc);
        float W = (float)(rc.right - rc.left), H = (float)(rc.bottom - rc.top);
        for (Pt np : pts) {
            Pt cur = ToLogicalPt(np.x * W, np.y * H);
            if (session.stroke) {
                if (session.stroke->pts.empty() || DistPt(session.stroke->pts.back(), cur) > 0.35f)
                    session.stroke->pts.push_back(cur);
            } else if (session.erasing) {
                auto seg = DenseSeg(session.last, cur, (std::max)(2.f, session.remoteRadius * 0.4f));
                session.erasePath.insert(session.erasePath.end(), seg.begin(), seg.end());
                auto entries = EraseStrokesLive(g_state, seg, session.remoteRadius);
                session.remoteEraseEntries.insert(session.remoteEraseEntries.end(), entries.begin(), entries.end());
                g_scheduler.RequestFrame(Dirty_Strokes);
            }
            session.last = cur;
        }
        if (session.stroke) {
            // 浏览器已按60Hz合批：直接追加新段并呈现，不再等待下一轮帧调度。
            // 与早期实现的区别是这里只画新增段，绝不清空/重建整条活动笔迹。
            AppendLiveStrokes();
            RenderFrameNow();
        } else if (session.erasing) {
            // 擦除直接修改已提交笔迹，实时重绘并驱动周期性快照同步到所有网页端。
            RenderAll();
            RenderFrameNow();
            RemoteSyncSoon();
        }
        return;
    }
    if (type == "end") {
        // end 携带完整点列兜底。实时 points 已经追加了轨迹，不能再把完整点列
        // 从起点开始接到当前终点后面，否则会多出一条终点回到起点的直线。
        // 画笔直接由完整点列重建最终轨迹；橡皮仍按路径继续处理擦除。
        auto finalPoints = RemotePoints(json);
        RECT rc; GetClientRect(g_hBoard, &rc);
        float W = (float)(rc.right - rc.left), H = (float)(rc.bottom - rc.top);
        if (session.stroke) {
            if (!finalPoints.empty()) {
                std::vector<Pt> rebuilt;
                rebuilt.reserve(finalPoints.size());
                for (Pt np : finalPoints) {
                    Pt cur = ToLogicalPt(np.x * W, np.y * H);
                    if (rebuilt.empty() || DistPt(rebuilt.back(), cur) > 0.35f)
                        rebuilt.push_back(cur);
                }
                session.stroke->pts = std::move(rebuilt);
                session.last = session.stroke->pts.back();
            }
        } else if (session.erasing) {
            for (Pt np : finalPoints) {
                Pt cur = ToLogicalPt(np.x * W, np.y * H);
                auto seg = DenseSeg(session.last, cur, (std::max)(2.f, session.remoteRadius * 0.4f));
                session.erasePath.insert(session.erasePath.end(), seg.begin(), seg.end());
                auto entries = EraseStrokesLive(g_state, seg, session.remoteRadius);
                session.remoteEraseEntries.insert(session.remoteEraseEntries.end(), entries.begin(), entries.end());
                session.last = cur;
            }
        }
        bool cancel = json.find("\"cancel\":true") != std::string::npos;
        auto moved = std::move(sessionIt->second);
        UINT32 finishedPointer = sessionIt->first;
        g_pointerSessions.erase(sessionIt);
        g_remoteSessions.erase(remote);
        g_remoteOwners.erase(finishedPointer);
        if (moved.stroke && !cancel) {
            g_state.strokes.push_back(moved.stroke);
            UndoEntry op; op.type = UndoEntry::Add; op.stroke = moved.stroke;
            PushUndo(g_state, op);
            std::string commit = "{\"type\":\"commit\",\"id\":\"" + RemoteEscape(id) + "\"}";
            g_remote.Send(clientId, commit);
        } else if (moved.erasing && !moved.remoteEraseEntries.empty()) {
            UndoEntry op; op.type = UndoEntry::Erase; op.entries = std::move(moved.remoteEraseEntries);
            PushUndo(g_state, op);
        }
        RenderAll(); RenderLiveStrokes(); RenderFrameNow(); RemoteSyncNow();
    }
}

static void HandleRemoteNotice(RemoteBoard::Notice* notice)
{
    if (!notice) return;
    if (notice->kind == RemoteBoard::NoticeKind::Message) {
        if (g_remote.IsActive()) {
            if (notice->binary) {
                const std::string& m = notice->message;
                if (m.size() >= 6 && m.compare(0, 6, "IBUPC\n") == 0)
                    HandleRemoteUploadChunk(notice->clientId, m);
                else HandleRemoteUpload(notice->clientId, m);
            } else HandleRemoteMessage(notice->clientId, notice->message);
        }
        return;
    }
    if (!g_remote.IsActive() && notice->active) return;
    if (notice->clientId) {
        EndRemoteTouchesForClient(notice->clientId);
        CommitRemoteClient(notice->clientId);
        g_remoteControlClients.erase(notice->clientId);
        if (g_remoteControlClients.empty() && g_hBoard) KillTimer(g_hBoard, IDT_REMOTE_CONTROL);
        // 网页端全部断开后不再停留在协同展台：否则主机空着展台等一个不会回来的终端。
        // 仍有其它网页端连接时保持展台，避免误伤多终端课堂。
        if (notice->clientCount == 0 && g_state.videoActive && g_state.videoAlbumOnly) {
            RemoteExitAlbumOnlyStage();
        }
    }
    bool becameReady = notice->ready && !g_state.remoteReady;
    g_state.remoteActive = notice->active;
    g_state.remoteReady = notice->ready;
    g_state.remoteClients = notice->clientCount;
    if (!notice->status.empty()) g_state.remoteStatus = notice->status;
    g_state.remoteUrl = notice->url;
    g_state.remoteSsid = notice->ssid;
    g_state.remotePassphrase = notice->passphrase;
    if (!notice->ssid.empty() || !notice->passphrase.empty()) {
        g_state.remoteStatus = notice->status;
        if (!g_state.remoteStatus.empty()) g_state.remoteStatus += L"\n";
        g_state.remoteStatus += L"热点名称：" + notice->ssid;
        g_state.remoteStatus += L"\n密码：" + notice->passphrase;
    }
    if (!notice->active) {
        EndRemoteTouchesForClient(0);
        if (g_hBoard) {
            KillTimer(g_hBoard, IDT_REMOTE_SYNC);
            KillTimer(g_hBoard, IDT_REMOTE_CONTROL);
        }
        RemoteVideoWorkerStop();
        g_remoteControlClients.clear();
        g_remotePrevFrame.clear();
        g_remotePrevW = g_remotePrevH = 0;
        g_remoteSyncDirty = false;
        g_remoteLiveDirty = false;
    }
    if (becameReady) RemoteSyncSoon();
    if (g_state.aboutOpen) { RefreshLayout(); RenderFrame(true); }
}

static void ToggleRemoteService(HWND hWnd)
{
    if (g_remote.IsActive()) {
        EndRemoteTouchesForClient(0);
        CommitRemoteSessions();
        g_remote.Stop();
        KillTimer(hWnd, IDT_REMOTE_SYNC);
        KillTimer(hWnd, IDT_REMOTE_CONTROL);
        RemoteVideoWorkerStop();
        g_remoteControlClients.clear();
        g_remoteSyncDirty = false;
        g_remoteLiveDirty = false;
        g_state.remoteActive = g_state.remoteReady = false;
        g_state.remoteClients = 0;
        g_state.remoteStatus = L"已关闭";
        g_state.remoteUrl.clear();
        g_state.remoteSsid.clear();
        g_state.remotePassphrase.clear();
        RenderLiveStrokes();
    } else {
        g_state.remoteActive = true;
        g_state.remoteReady = false;
        g_state.remoteClients = 0;
        g_state.remoteStatus = L"正在开启设备热点（名称和密码沿用系统设置）…";
        g_state.remoteUrl.clear();
        g_state.remoteSsid.clear();
        g_state.remotePassphrase.clear();
        g_remoteSyncDirty = true;
        SetTimer(hWnd, IDT_REMOTE_SYNC, 16, nullptr);
        g_remote.Start(hWnd, WM_REMOTE_NOTICE);
    }
    RefreshLayout();
    RenderFrame(true);
}

static void ShutdownRemoteService()
{
    EndRemoteTouchesForClient(0);
    CommitRemoteSessions();
    g_remote.Stop();
    if (g_hBoard) {
        KillTimer(g_hBoard, IDT_REMOTE_SYNC);
        KillTimer(g_hBoard, IDT_REMOTE_CONTROL);
    }
    RemoteVideoWorkerStop();
    g_remoteControlClients.clear();
    g_state.remoteActive = g_state.remoteReady = false;
    g_remoteSyncDirty = false;
    g_remoteLiveDirty = false;
    g_remoteLiveSent.clear();
}

// ---------- 滑块动画与布局 ----------

// 由当前动画下标计算滑块矩形（静止几何，不含运动拉伸），避免首帧闪到最终位置
static Rect ComputeHighlightFromAnim()
{
    Rect tools[3] = { g_layout.btnMouse, g_layout.btnPen, g_layout.btnEraser };
    int from = std::clamp((int)std::floor(g_hlCur), 0, 2);
    int to = std::min(from + 1, 2);
    float t = g_hlCur - std::floor(g_hlCur);
    Rect& r1 = tools[from];
    Rect& r2 = tools[to];
    const float baseW = 80.f, baseH = 54.f;
    float L = r1.x + (r2.x - r1.x) * t + (r1.w - baseW) / 2.f;
    float T = r1.y + (r2.y - r1.y) * t - 2.f;
    return { (int)std::lround(L), (int)std::lround(T), (int)baseW, (int)baseH };
}

// 启动高亮滑动动画：从当前位置起一段固定时长 ease-out 动画到目标下标。
// 动画状态由统一调度器登记，按帧延迟对象节拍推进，跟随显示器刷新节奏。
static void BeginHighlightAnim(float target)
{
    if (!g_hBoard || !g_hlInitialized) return;
    g_hlFrom = g_hlCur;
    g_hlTarget = target;
    g_hlAnimStart = FrameClock::NowMs();
    g_hlAnimActive = true;
    g_scheduler.SetAnimationActive(ANIM_HIGHLIGHT, true);
    RenderFrame(true);
}

// 推进一帧高亮动画（由帧节拍调用）：按当前时刻计算下标与胶囊几何
static void AdvanceHighlightFrame()
{
    if (!g_hlAnimActive) return;
    const double now = FrameClock::NowMs();
    constexpr float kDurationMs = 200.f;
    float elapsed = (float)(now - g_hlAnimStart);
    float u = std::clamp(elapsed / kDurationMs, 0.f, 1.f);
    float eased = 1.f - (1.f - u) * (1.f - u) * (1.f - u);

    g_hlCur = g_hlFrom + (g_hlTarget - g_hlFrom) * eased;

    float pulse = std::fabs(g_hlTarget - g_hlFrom);
    float wave = std::sin(3.14159265f * u) * (1.f - u * 0.35f);
    float stretch = 1.f + 0.12f * pulse * wave;
    float squash  = 1.f - 0.075f * pulse * wave;

    if (u >= 1.f) {
        g_hlCur = g_hlTarget;
        g_hlAnimActive = false;
        stretch = squash = 1.f;
    }

    Rect base = ComputeHighlightFromAnim();
    float cx = base.x + base.w * 0.5f;
    float cy = base.y + base.h * 0.5f;
    float w = base.w * stretch;
    float h = base.h * squash;
    g_layout.highlight = {
        (int)std::lround(cx - w * 0.5f),
        (int)std::lround(cy - h * 0.5f),
        (int)std::lround(w),
        (int)std::lround(h)
    };
}

static void RefreshLayout()
{
    if (!g_hBoard) return;
    RECT rc; GetClientRect(g_hBoard, &rc);
    ComputeLayout(g_layout, rc, g_state);
    // 菜单浮入/浮出期间登记动画源；结束立即注销，不保留常驻刷新定时器
    if (UiMenuAnimationActive()) g_scheduler.SetAnimationActive(ANIM_MENU, true);
    int target = g_state.tool == ToolType::Mouse ? 0 : g_state.tool == ToolType::Eraser ? 2 : 1;
    target = std::clamp(target, 0, 2);
    if (!g_hlInitialized) {
        g_hlCur = g_hlTarget = g_hlFrom = (float)target;
        g_hlInitialized = true;
        g_hlAnimActive = false;
    } else if ((int)std::lround(g_hlTarget) != target) {
        BeginHighlightAnim((float)target);
    }
    g_hlCur = std::clamp(g_hlCur, 0.f, 2.f);
    g_hlTarget = std::clamp(g_hlTarget, 0.f, 2.f);
    if (g_hlInitialized && !g_hlAnimActive) g_layout.highlight = ComputeHighlightFromAnim();
    RefreshHitTest();
}

// ---------- 动画统一推进（由帧节拍驱动） ----------

static void AdvanceAnimations()
{
    // 工具栏选中滑块
    if (g_hlAnimActive) {
        AdvanceHighlightFrame();
        g_scheduler.RequestFrame(Dirty_Anim);
        if (!g_hlAnimActive) g_scheduler.SetAnimationActive(ANIM_HIGHLIGHT, false);
    }
    // 菜单浮入/浮出
    if (g_scheduler.AnimationActive(ANIM_MENU)) {
        RefreshLayout();
        g_scheduler.RequestFrame(Dirty_Anim);
        if (!UiMenuAnimationActive()) g_scheduler.SetAnimationActive(ANIM_MENU, false);
    }
    // 主窗/按钮淡入淡出与滑动
    if (g_windowFade != WindowFade::None) {
        AdvanceWindowFade();
    }
    // 滑动清空：260ms ease-in 渐隐+渐模糊，快照只生成一次，GPU effect 参数驱动
    if (g_state.clearing) {
        float el = (float)(FrameClock::NowMs() - g_clearStart) / 260.f;
        el = std::min(1.f, std::max(0.f, el));
        float ease = el * el;
        g_state.clearFade = 1.f - ease;
        g_scheduler.RequestFrame(Dirty_Anim);
        if (el >= 1.f) {
            g_scheduler.SetAnimationActive(ANIM_CLEAR, false);
            ClearAll(g_state);
            g_layerOX = g_layerOY = kLayerMargin;
            g_committedViewCache.valid = false;
            g_state.clearing = false;
            g_state.clearFade = 1.f;
            g_state.sliderDragging = false;
            g_state.sliderTriggered = false;
            g_state.sliderProgress = 0.f;
            ReleaseClearSnapshot();
            CloseMenus();
            SetTool(ToolType::Pen);
            RenderAll();
            RefreshLayout();
            RenderFrame(true);
        }
    }
    // 开场 APNG 动图播放与末秒渐隐
    if (g_scheduler.AnimationActive(ANIM_SPLASH)) {
        AdvanceSplash();
    }
    // PPT 工具栏展开/收起：每帧重算布局，确保旧栏与新按钮按同一时间线交叉渐变
    if (g_scheduler.AnimationActive(ANIM_TOOLBAR)) {
        RefreshLayout();
        g_scheduler.RequestFrame(Dirty_Anim);
        if (!UiToolbarAnimationActive()) {
            UiCancelToolbarAnimation();
            g_scheduler.SetAnimationActive(ANIM_TOOLBAR, false);
            RefreshLayout();
            RefreshHitTest();
        }
    }
    // 相册面板滑入动画（220ms）
    if (g_scheduler.AnimationActive(ANIM_ALBUM)) {
        float el = (float)(FrameClock::NowMs() - g_albumAnimStart) / 220.f;
        el = std::min(1.f, std::max(0.f, el));
        g_scheduler.RequestFrame(Dirty_Anim);
        if (el >= 1.f) {
            g_scheduler.SetAnimationActive(ANIM_ALBUM, false);
            g_albumAnimActive = false;
        }
    }
    // 视频模式确认弹窗：220ms 缩放 + 透明度渐变；确认动作在点击瞬间已同步执行。
    if (g_scheduler.AnimationActive(ANIM_VIDEO_MODAL)) {
        float t = (float)std::clamp((FrameClock::NowMs() - g_videoModalAnimStart) /
                                    kVideoModalAnimMs, 0.0, 1.0);
        float ease = t * (2.f - t);
        if (g_videoModalClosing) {
            g_videoModalAlpha = g_videoModalCloseFromAlpha * (1.f - ease);
            g_videoModalScale = g_videoModalCloseFromScale +
                                (0.92f - g_videoModalCloseFromScale) * ease;
        } else {
            g_videoModalAlpha = ease;
            g_videoModalScale = 0.92f + 0.08f * ease;
        }
        g_scheduler.RequestFrame(Dirty_Anim);
        if (t >= 1.f) {
            if (g_videoModalClosing) {
                ResetVideoModal();
                RefreshLayout();
                RefreshHitTest();
                RenderFrame(true);
            } else {
                g_scheduler.SetAnimationActive(ANIM_VIDEO_MODAL, false);
            }
        }
    }
    // 抽学号渐入/渐隐
    if (g_scheduler.AnimationActive(ANIM_LOTTERY)) {        float el = (float)(FrameClock::NowMs() - g_lotteryFadeStart) / 180.f;
        el = std::min(1.f, std::max(0.f, el));
        g_scheduler.RequestFrame(Dirty_Anim);
        if (el >= 1.f) {
            g_scheduler.SetAnimationActive(ANIM_LOTTERY, false);
            if (g_lotteryClosing) {
                FinalizeLottery();
                RefreshLayout();
                RenderFrame(true);
            }
        }
    }
}

// 帧队列闸门只负责限制最高提交速率。没有内容变化时不会主动生成帧，
// 输入和动画也不要求必须跑满显示器刷新率。
static bool FrameGateOpen()
{
    return g_scheduler.ThrottleDue();
}

// 帧节拍：推进全部动画 → 合成并提交主窗帧 → 提交按钮 visual 动画帧
static void RenderTick()
{
    if (g_shuttingDown || g_inRenderTick || !g_scheduler.ThrottleDue()) return;
    g_inRenderTick = true;
    g_liveFramePending = false;
    AdvanceAnimations();
    if (g_boardVisible && g_boardSurface.swapChain) {
        if (g_scheduler.NeedsFrame()) {
            unsigned dirty = g_scheduler.ConsumeDirty();
            // 视频静态帧跳过合成：摄像头序号未变、且没有其他笔迹/UI 脏标记或动画在推进时，
            // 不重绘背景/笔迹/UI 也不 Present，避免采集帧率低于刷新率时仍按 60fps 全屏合成。
            bool videoStaticSkip = false;
            if (g_state.videoActive && g_state.albumViewIndex < 0) {
                uint64_t seq = 0;
                g_camera.PeekFrameSeq(seq);
                bool otherAnim = g_scheduler.AnyAnimationActive();
                videoStaticSkip = g_videoSeq != 0 &&
                                  (dirty & ~Dirty_Anim) == 0 && !otherAnim &&
                                  seq == g_videoSeq;
            }
            if (!videoStaticSkip) {
            // 高频 GPU 操作合并：擦除光栅化与 live 层重绘每帧至多执行一次，
            // 避免输入事件驱动的逐事件 flush 把命令堆进 GPU 队列、抬高渲染延迟
            if ((dirty & Dirty_Strokes) && !g_pendingErase.empty()) {
                for (const auto& batch : g_pendingErase)
                    EraseToBuffer(batch.points, batch.radius);
                g_pendingErase.clear();
            }
            // 鼠标与 Raw HID 均已在输入事件中更新真实点和预测点；这里只消费最新状态。
            // 不在渲染阶段重采样或覆盖 prevPredicted，避免旧预测脏区丢失。
            if (!g_state.drawing || !g_state.currentStroke ||
                g_state.tool != ToolType::Pen || g_state.shapeMode != ShapeType::None)
                g_liveState.hasCursor = false;
            if (dirty & Dirty_Live) AppendLiveStrokes();
            ExpandLivePredictionDirtyRects();
            // 纯绘图且只有 live 增量：只合成/提交笔迹脏矩形；其余情形全屏合成。
            // 例外：仅工具栏滑块动画活动时，笔迹帧仍允许脏矩形（脏区与工具栏
            // 不相交由 CanPartialLiveFrame 判定），避免退化为全屏重绘抬高延迟。
            bool inkOnly = InkOnlyAnim();
            bool liveOnly = (dirty == Dirty_Live) ||
                (inkOnly && (dirty & ~(Dirty_Live | Dirty_Anim)) == 0);
            bool partial = liveOnly && g_liveDirtyValid && CanPartialLiveFrame() &&
                           !g_liveFullRefreshPending;
            if (partial) {
                // 各笔画脏区按当前普通/视频视图变换到屏幕坐标；双后台缓冲交替时，
                // 合并上一帧已提交脏区，避免当前缓冲缺少上一帧末段/预测点。
                std::vector<RECT> currentRects = g_liveDirtyRects;
                if (currentRects.empty()) currentRects.push_back(g_liveDirtyRect);
                for (RECT& r : currentRects) r = LiveDirtyToScreen(r);
                std::vector<RECT> rects = currentRects;
                if (g_prevLivePresentValid)
                    rects.insert(rects.end(), g_prevLivePresentRects.begin(),
                                 g_prevLivePresentRects.end());
                rects = MergeDirtyRects(rects);
                if (rects.size() == 1) RenderFrameDirty(rects[0]);
                else RenderFrameDirtyMulti(rects);
                // 只保存“本帧新脏区”，不能把上一帧并集再次滚动累积，否则长笔画
                // 会逐步扩张成接近全屏的脏区，反而重新引入渲染延迟。
                g_prevLivePresentRects = std::move(currentRects);
                g_prevLivePresentValid = true;
            } else {
                RenderFrameNow();
            }
            } // !videoStaticSkip
            if (!videoStaticSkip) g_liveFullRefreshPending = false;
            g_liveDirtyValid = false;
            g_scheduler.MarkPresented();
        }
    } else {
        // 主窗隐藏：丢弃主窗帧请求（按钮动画走独立 visual present）
        g_scheduler.ConsumeDirty();
    }
    if (g_btnNeedsPresent && g_btnSurface.swapChain && !g_shuttingDown) {
        g_btnNeedsPresent = false;
        // flip-model 双缓冲：动画帧必须每帧重绘后台缓冲，否则交替到未绘制的缓冲会闪
        DrawBtnContent();
        g_renderer.PresentVisual(g_btnSurface, g_btnAlpha / 255.f, g_btnOffsetX, 0.f);
        g_scheduler.MarkPresented();
    }
    g_inRenderTick = false;
    // Present/DComp 等调用若触发嵌套输入，最新点只标记 pending，不递归渲染；
    // 当前帧退出后补一次，保证重入保护不会吃掉最后一个坐标。
    if (g_liveFramePending && !g_shuttingDown) {
        g_liveFramePending = false;
        RenderTick();
    }
    if (g_liveImmediatePending && !g_shuttingDown)
        FlushLiveImmediateIfPending();
}
// 笔迹采样到达后直接合成并提交，不再先返回消息泵、排空整批消息再等下一轮。
// 若正处于渲染重入，仅保留脏标记，由当前帧结束后立即补齐。
static void RequestLiveFrameNow()
{
    g_scheduler.RequestFrame(Dirty_Live);
    if (g_inRenderTick) {
        g_liveFramePending = true;
        return;
    }
    if (g_boardVisible && !g_shuttingDown) RenderTick();
}

// ---------- 白板窗口过程 ----------

LRESULT CALLBACK BoardProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    // RegisterWindowMessage 返回值不是常量，放在 switch 前判断
    if (g_msgOpenVideo && message == g_msgOpenVideo) {
        OpenVideoBoothMode(hWnd);
        return 0;
    }

    switch (message) {
    case WM_CREATE:
        // 显式放行跨进程消息：UIAccess 签名或不同完整性级别运行时，系统默认 UIPI 会静默丢弃
        // 发往本窗口的 WM_COPYDATA / 自定义消息，导致第二次带 --video 启动无响应。
        if (g_msgOpenVideo)
            ChangeWindowMessageFilterEx(hWnd, g_msgOpenVideo, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(hWnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
        DisableTouchFeedback(hWnd);
        // 严禁调用 RegisterPointerInputTarget：微软文档中该 API 是“全局 Pointer 重定向目标”，
        // 且仅对拥有 UIAccess 权限的进程成功（普通权限直接返回 ERROR_ACCESS_DENIED）。
        // 一旦调用成功，桌面所有 PT_TOUCH / PT_PEN 输入会被系统绕过命中测试强制投递给本窗口，
        // 导致空窗口区域、SW_HIDE、WS_EX_TRANSPARENT 全部对触摸失效（鼠标不受影响），
        // 同时还会抢走前台焦点。这里显式确保未注册，本窗口所需的 WM_POINTER* 无需它即可正常收到。
        UnregisterPointerInputTarget(hWnd, PT_TOUCH);
        UnregisterPointerInputTarget(hWnd, PT_PEN);
        // 直读触控/手写笔 HID 原始报告：跳过 WM_TOUCH 手势栈与系统平滑，
        // WM_INPUT 到达即解析喂入笔画（INPUTSINK 保证后台也能收到报告）
        {
            RAWINPUTDEVICE rid[2]{};
            rid[0].usUsagePage = 0x0D; rid[0].usUsage = 0x04; // Touch Screen
            rid[0].dwFlags = RIDEV_INPUTSINK; rid[0].hwndTarget = hWnd;
            rid[1].usUsagePage = 0x0D; rid[1].usUsage = 0x02; // Pen
            rid[1].dwFlags = RIDEV_INPUTSINK; rid[1].hwndTarget = hWnd;
            RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE));
        }
        return 0;

    case WM_INPUT:
        HandleRawTouchInput((HRAWINPUT)lParam);
        return 0;

    case WM_REMOTE_NOTICE: {
        std::unique_ptr<RemoteBoard::Notice> notice(reinterpret_cast<RemoteBoard::Notice*>(lParam));
        if (!g_shuttingDown) HandleRemoteNotice(notice.get());
        return 0;
    }

    case WM_GETMINMAXINFO: {
        // 默认 DefWindowProc 会用 rcWork（扣除任务栏/第三方栏）限制最大化边界，这里强制按完整屏幕矩形给出
        MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        if (mmi) {
            RECT fs = GetBoardFullScreenRect(hWnd);
            const int w = fs.right - fs.left, h = fs.bottom - fs.top;
            mmi->ptMaxPosition.x = fs.left;
            mmi->ptMaxPosition.y = fs.top;
            mmi->ptMaxSize.x = w;
            mmi->ptMaxSize.y = h;
            mmi->ptMaxTrackSize.x = w;
            mmi->ptMaxTrackSize.y = h;
        }
        return 0;
    }

    case WM_SIZE:
        if (g_boardSurface.swapChain && wParam != SIZE_MINIMIZED) {
            ResizeBuffer(LOWORD(lParam), HIWORD(lParam));
            RefreshLayout();
            RefreshHitTest();
            RenderFrame(true);
            RemoteSyncSoon();
        }
        return 0;

    case WM_DPICHANGED:
        UpdateDisplayMode();
        FitBoardToFullScreen();
        if (g_boardSurface.swapChain) {
            RECT rc; GetClientRect(hWnd, &rc);
            ResizeBuffer(rc.right - rc.left, rc.bottom - rc.top);
            RefreshLayout();
            RefreshHitTest();
            RenderFrame(true);
        }
        return 0;

    case WM_SETTINGCHANGE:
        // 系统设置或任务栏状态变化时复核完整屏幕边界（始终铺满 rcMonitor）
        if (wParam == SPI_SETWORKAREA || wParam == 0) {
            FitBoardToFullScreen();
            if (g_boardSurface.swapChain) {
                RECT rc; GetClientRect(hWnd, &rc);
                ResizeBuffer(rc.right - rc.left, rc.bottom - rc.top);
                RefreshLayout();
                RefreshHitTest();
                RenderFrame(true);
            }
            return 0;
        }
        break;

    case WM_DISPLAYCHANGE:
        // 分辨率/刷新率变化：重新读取完整屏幕边界与当前显示器活动模式并全帧刷新
        UpdateDisplayMode();
        FitBoardToFullScreen();
        if (g_boardSurface.swapChain) {
            RECT rc; GetClientRect(hWnd, &rc);
            ResizeBuffer(rc.right - rc.left, rc.bottom - rc.top);
            RefreshLayout();
            RefreshHitTest();
            RenderFrame(true);
        }
        return 0;

    case WM_WINDOWPOSCHANGED: {
        // 窗口跨屏移动后重新检测所在显示器（节流到 500ms 一次）
        static double s_lastDetect = 0;
        double now = FrameClock::NowMs();
        if (now - s_lastDetect > 500) {
            s_lastDetect = now;
            UpdateDisplayMode();
        }
        return DefWindowProc(hWnd, message, wParam, lParam);
    }

    case WM_ZORDER_REPAIR:
        g_zorder.Repair();
        return 0;

    case WM_COPYDATA: {
        const COPYDATASTRUCT* cds = (const COPYDATASTRUCT*)lParam;
        if (cds && cds->dwData == 0x49425644 && cds->lpData &&
            cds->cbData >= sizeof(L"--video") &&
            wcsstr((const wchar_t*)cds->lpData, L"--video")) {
            // 仅投递异步消息并立即回包：不在跨进程 SendMessage 回调里同步做展开/开摄像头，
            // 避免阻塞发送方超时或引发消息泵重入。
            PostMessageW(hWnd, WM_IB_OPEN_VIDEO, 0, 0);
            return TRUE;
        }
        return FALSE;
    }

    case WM_IB_OPEN_VIDEO:
        OpenVideoBoothMode(hWnd);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        // 内容由 DirectComposition 呈现，无需 GDI 重绘
        PAINTSTRUCT ps;
        BeginPaint(hWnd, &ps);
        EndPaint(hWnd, &ps);
        return 0;
    }

    case WM_NCHITTEST: {
        if (!g_expanded || !g_boardVisible || g_windowFade == WindowFade::BoardOut ||
            g_presentedBoardOpacity < 0.05f)
            return HTTRANSPARENT;
        POINT p{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(hWnd, &p);
        if (PassthroughActive() && !PointOnUI(p.x, p.y)) return HTTRANSPARENT;
        return HTCLIENT;
    }

    case WM_POINTERDOWN:
        if (!g_expanded || !g_boardVisible || g_windowFade == WindowFade::BoardOut) return 0;
        PointerDown(hWnd, GET_POINTERID_WPARAM(wParam));
        return 0;
    case WM_POINTERUPDATE:
        if (!g_expanded || !g_boardVisible || g_windowFade == WindowFade::BoardOut) return 0;
        PointerMove(hWnd, GET_POINTERID_WPARAM(wParam));
        return 0;
    case WM_POINTERUP:
        // 收起态收到的迟到 PointerUp 只做清理（捕获已在收起时释放，会话已取消），不触发书写/点击收尾
        if (!g_expanded || !g_boardVisible || g_windowFade == WindowFade::BoardOut) {
            MarkTouchPenPointer(GET_POINTERID_WPARAM(wParam));
            if (GetCapture()) ReleaseCapture();
            return 0;
        }
        PointerUp(hWnd, GET_POINTERID_WPARAM(wParam));
        return 0;

    case WM_LBUTTONDOWN: {
        // 触控/笔指针消息之后补发的兼容鼠标消息直接丢弃，避免工具栏动作被二次派发
        if (IsSynthesizedLegacyMouse()) return 0;
        if (!g_expanded || !g_boardVisible || g_windowFade == WindowFade::BoardOut) return 0;
        POINT p{ LOWORD(lParam), HIWORD(lParam) };
        if (g_state.lotteryOpen) {
            BeginLotteryClose(hWnd);
            RefreshLayout();
            RenderFrame(true);
            return 0;
        }
        if (g_state.aboutOpen && !UiRemoteDialogContains(g_layout, g_state, p.x, p.y)) {
            g_state.aboutOpen = false;
            g_state.aboutRemoteOpen = false;
            RefreshLayout();
            RenderFrame(true);
            return 0;
        }
        if (g_state.videoMenuOpen && !g_layout.videoMenuR.Contains(p.x, p.y)) {
            g_state.videoMenuOpen = false;
            RefreshLayout();
            RenderFrame(true);
            return 0;
        }
        HitResult hit = HitTest(g_layout, g_state, p.x, p.y);
        if (IsToolbarAction(hit.action)) BeginToolbarDrag(p, hit);
        else if (hit.action != UiAction::None) DispatchAction(hWnd, hit);
        else if (!PointOnUI(p.x, p.y)) OnCanvasDown(hWnd, p);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        POINT sp{ LOWORD(lParam), HIWORD(lParam) };
        ScreenToClient(hWnd, &sp);
        if (g_layout.albumPanelVisible && g_layout.albumPanel.Contains(sp.x, sp.y)) {
            g_state.albumScroll -= (float)delta * 0.15f;
            ClampAlbumScroll();
            RefreshLayout();
            RenderFrame(false);
        } else if (g_state.videoActive) {
            float factor = delta > 0 ? 1.1f : 1.f / 1.1f;
            ZoomVideoAt((float)sp.x, (float)sp.y, factor);
            RenderFrame(false);
            RemoteSyncSoon();
        }
        return 0;
    }

    case WM_MOUSEMOVE:
        if (IsSynthesizedLegacyMouse()) return 0;
        OnCanvasMove(hWnd, { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) });
        return 0;

    case WM_LBUTTONUP: {
        if (IsSynthesizedLegacyMouse()) return 0;
        if (!g_expanded || !g_boardVisible || g_windowFade == WindowFade::BoardOut) {
            if (GetCapture()) ReleaseCapture();
            return 0;
        }
        POINT p{ LOWORD(lParam), HIWORD(lParam) };
        if (g_toolbarDragging) EndToolbarDrag(hWnd, p);
        else OnCanvasUp(hWnd, p);
        return 0;
    }

    case WM_TIMER:
        if (wParam == IDT_WINDOW_FADE) {
            if (g_windowFade != WindowFade::None) {
                AdvanceWindowFade();
            }
            // 关键：窗口淡入淡出必须每拍直接 RenderFrameNow() 合成并 Present（内部会提交 g_boardOpacity 到 DComp visual），
            // 不能走 RenderTick 的 ThrottleDue 节流队列——触屏下即时书写帧会不断刷新 m_lastPresentQpc，
            // 若节流被持续挡住，最后一张真正上屏的帧会一直停留在 SubmitTransparentFrame 的全透明帧，
            // 造成“窗口可见且全屏拦截触摸，但画面完全透明”。完成/结束那一拍也要把 opacity=1 立即上屏后再停表。
            if (!g_inRenderTick && IsWindowVisible(hWnd) && g_boardSurface.swapChain && !g_shuttingDown) {
                RenderFrameNow(); // 内部提交成功后会按实际 g_presentedBoardOpacity 自动同步 RefreshHitTest
                g_scheduler.ConsumeDirty();
            }
            RefreshHitTest();
            if (g_windowFade == WindowFade::None) KillTimer(hWnd, IDT_WINDOW_FADE);
            return 0;
        }
        if (wParam == IDT_DEFER_LOAD) {
            KillTimer(hWnd, IDT_DEFER_LOAD);
            LoadRestIcons();
            RenderBtnContent();
            WarmUpMenus();
            RenderFrame(true);
            return 0;
        }
        if (wParam == IDT_LOTTERY_AUTO) {
            BeginLotteryClose(hWnd);
            RefreshLayout();
            RenderFrame(true);
            return 0;
        }
        if (wParam == IDT_TIMER_TICK) {
            TimerTick();
            return 0;
        }
        if (wParam == IDT_VIDEO_POLL) {
            // 只低频探测采集序号；无新帧时保持消息循环空闲，不触发动画节拍或 Present。
            if (g_state.videoActive && g_state.albumViewIndex < 0 && g_camera.IsActive()) {
                uint64_t seq = 0;
                if (g_camera.PeekFrameSeq(seq) && (seq != g_videoSeq || g_videoSeq == 0))
                    g_scheduler.RequestFrame(Dirty_Anim);
            }
            return 0;
        }
        if (wParam == IDT_REMOTE_CONTROL) {
            // 定时器按 ~60Hz 触发；SendRemoteControlFrames 内部会跳过没有新呈现的轮次，
            // 静止时开销只有一次呈现序号比较加 1 字节心跳，无需再按时间片节流。
            if (g_remote.IsReady() && !g_remoteControlClients.empty())
                SendRemoteControlFrames();
            return 0;
        }
        if (wParam == IDT_REMOTE_SYNC) {
            if (g_remote.IsActive()) {
                const UINT64 now = GetTickCount64();
                bool hasActive = g_state.currentStroke || !g_pointerSessions.empty();
                bool snapshotNow = g_remoteSyncDirty || g_state.panning || g_videoPanning || hasActive;
                // 60Hz增量帧优先且使用独立计时；活动快照降为4Hz纠偏，结构快照仍立即发送。
                if (g_remoteLiveDirty && now - g_remoteLastLiveMs >= 16) {
                    RemoteSyncLiveNow();
                }
                UINT64 fullInterval = hasActive ? 250 : 16;
                if (snapshotNow && now - g_remoteLastFullMs >= fullInterval) {
                    RemoteSyncNow();
                }
            }
            return 0;
        }
        if (wParam == IDT_TRAY_RETRY) {
            AddTray(hWnd);
            return 0;
        }
        // 翻页模式进程检测：每 1s 扫描 powerpnt / wpp / easinote，并轮询 PPT COM 页码
        if (wParam == IDT_PAGE_TURN_CHECK) {
            UpdatePageTurnMode();
            return 0;
        }
        // PPT 退出放映后延时 1s 自动退出透明并收起白板（一次性）
        if (wParam == IDT_PPT_EXIT_COLLAPSE) {
            CollapseAfterPptExit();
            return 0;
        }
        // 点退出后短延时复探放映是否已结束
        if (wParam == IDT_PPT_EXIT_CHECK) {
            KillTimer(hWnd, IDT_PPT_EXIT_CHECK);
            PollPowerPointShow();
            return 0;
        }
        // 翻页后页码多轮复探（动画分步播放时页码不变，仅复探不作节流锁）
        if (wParam == IDT_PPT_SLIDE_RETRY) {
            RetryPptPageConfirmation();
            return 0;
        }
        // 穿透期周期性焦点交还（对齐参考 AssertFocusState，100ms）
        if (wParam == IDT_FOCUS_CHECK) {
            AssertFocusState();
            return 0;
        }
        if (wParam == IDT_BTN_TOPMOST) {
            // UIAccess 超级置顶兜底刷新：统一修复主窗、展开按钮及本进程其他 TOPMOST 覆盖窗，不抢焦点
            g_zorder.Repair();
            return 0;
        }
        return 0;

    case WM_TRAYICON:
        if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) {
            POINT pt; GetCursorPos(&pt);
            SetForegroundWindow(hWnd);
            TrackPopupMenu(g_trayMenu, TPM_BOTTOMALIGN | TPM_RIGHTALIGN,
                           pt.x, pt.y, 0, hWnd, nullptr);
        }
        return 0;

    case WM_COMMAND:
        if (LOWORD(wParam) == IDM_RESTART) RestartApp();
        else if (LOWORD(wParam) == IDM_TRAY_EXIT) OpenKeyboard();
        return 0;

    case WM_PPT_KEY_POLL:
        // 钩子观察到物理翻页键：立即轮询一次放映页码（不等 1s 定时器）
        PollPowerPointShow();
        return 0;

    case WM_KEYDOWN: {
        // 翻页工具栏显示期间（透明模式 + 检测到演示目标）：转发放映快捷键到目标窗口
        // （对齐 ForwardKeyToLowerWindow；工具栏可见性即 PreFilterMessage 的 _pageTurnActive）
        if (g_pageTurnActive) {
            UINT vk = (UINT)wParam;
            switch (vk) {
            case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
            case VK_PRIOR: case VK_NEXT: case VK_HOME: case VK_END:
            case VK_SPACE: case VK_RETURN:
                ForwardKeyToLowerWindow(vk);
                return 0;
            }
        }
        // 已移除按 ESC 退出程序的功能
        return 0;
    }

    case WM_DESTROY:
        // 幂等兜底：解除本窗口可能存在的全局 Pointer 重定向注册，释放桌面触摸/笔路由
        UnregisterPointerInputTarget(hWnd, PT_TOUCH);
        UnregisterPointerInputTarget(hWnd, PT_PEN);
        // 主窗销毁：统一走幂等关闭流程（BeginShutdown 内部已防重入；
        // 若由系统外部触发销毁，先摘离 g_hBoard，避免对同一 HWND 重复 DestroyWindow）
        if (!g_shuttingDown) {
            g_hBoard = nullptr;
            BeginShutdown();
        }
        return 0;

    default:
        return DefWindowProc(hWnd, message, wParam, lParam);
    }
}

// ---------- 展开按钮窗口 ----------

// 按钮静态内容：Direct2D 绘制到独立 DComp visual 的交换链（仅内容变化时重绘；
// 动画位移/透明度由 DComp transform/opacity 驱动，不做每帧 CPU 位图拷贝）
static void DrawBtnContent()
{
    if (!g_btnSurface.swapChain || !g_expandBmp || g_shuttingDown) return;
    if (!g_renderer.BeginDraw(g_btnSurface)) return;
    ID2D1DeviceContext* ctx = g_renderer.Ctx();
    ctx->SetTransform(D2D1::Matrix3x2F::Identity());
    ctx->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));
    RECT rc; GetClientRect(g_hBtn, &rc);
    float W = (float)(rc.right - rc.left), H = (float)(rc.bottom - rc.top);
    ctx->DrawBitmap(g_expandBmp.Get(), D2D1::RectF(0.f, 0.f, W, H),
                    1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    g_renderer.EndDrawOnly();
}

static void RenderBtnContent()
{
    DrawBtnContent();
    g_renderer.PresentVisual(g_btnSurface, g_btnAlpha / 255.f, g_btnOffsetX, 0.f);
}

LRESULT CALLBACK BtnProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_CREATE:
        DisableTouchFeedback(hWnd);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hWnd, &ps);
        EndPaint(hWnd, &ps);
        return 0;
    }
    case WM_POINTERDOWN: {
        // 触屏/手写笔直接走指针路径展开一次（UIAccess 下不依赖兼容 WM_LBUTTONDOWN 合成），
        // 并刷新触屏时间戳，抑制随后系统补发的兼容鼠标消息
        MarkTouchPenPointer(GET_POINTERID_WPARAM(wParam));
        SetExpanded(true);
        return 0;
    }
    case WM_POINTERUP:
#ifdef WM_POINTERCANCEL
    case WM_POINTERCANCEL:
#endif
        // 在按钮上抬起也刷新触屏时间戳，避免松手时补发的鼠标点击穿透到刚展开的主窗上
        MarkTouchPenPointer(GET_POINTERID_WPARAM(wParam));
        return 0;
    case WM_LBUTTONDOWN:
        if (IsSynthesizedLegacyMouse()) return 0;
        SetExpanded(true);
        return 0;
    case WM_DESTROY:
        return 0;
    default:
        return DefWindowProc(hWnd, message, wParam, lParam);
    }
}

// 按覆盖窗句柄查对应的豁免区（客户区矩形偏移）
static const OverlayEntry* FindOverlay(HWND hWnd)
{
    for (const auto& e : g_overlays) if (e.hwnd == hWnd) return &e;
    return nullptr;
}

// 穿透覆盖窗：把点击/移动/抬起换算回白板客户区坐标，交给白板窗口过程统一处理。
// 按下时捕获鼠标（对齐参考 overlay.Capture = true），避免 MouseUp 在覆盖窗外释放而丢失。
LRESULT CALLBACK OverlayProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    const OverlayEntry* entry = FindOverlay(hWnd);
    switch (message) {
    case WM_LBUTTONDOWN:
        if (!g_expanded || !g_boardVisible) return 0; // 白板关闭时覆盖窗不捕获鼠标、不转发
        SetCapture(hWnd); // 按下即捕获，保证抬起事件一定回到本覆盖窗（对齐参考 overlay.Capture）
        // 继续向下落入转发分支
    case WM_MOUSEMOVE:
    case WM_LBUTTONUP: {
        if (message == WM_LBUTTONUP || !g_expanded || !g_boardVisible) {
            if (GetCapture() == hWnd) ReleaseCapture();
        }
        if (!g_expanded || !g_boardVisible) return 0; // 关闭态只释放捕获，不再转发给主窗
        POINT p{ LOWORD(lParam), HIWORD(lParam) };
        if (entry) { p.x += entry->r.x; p.y += entry->r.y; }
        return BoardProc(g_hBoard, message, wParam, MAKELPARAM(p.x, p.y));
    }
    // 触控/笔在工具栏上的触点同样转发回主窗；Pointer 坐标由 GetPointerInfo 取屏幕点再换算到主窗客户区
    case WM_POINTERDOWN:
    case WM_POINTERUPDATE:
    case WM_POINTERUP:
        if (!g_expanded || !g_boardVisible) {
            if (GetCapture() == hWnd) ReleaseCapture();
            return 0; // 主窗关闭时停止转发 Overlay 的触摸消息
        }
        return BoardProc(g_hBoard, message, wParam, lParam);
    case WM_DESTROY:
        return 0;
    default:
        return DefWindowProc(hWnd, message, wParam, lParam);
    }
}

ATOM RegisterBoardClass(HINSTANCE hInstance)
{
    WNDCLASSEXW wcex;
    wcex.cbSize = sizeof(WNDCLASSEX);
    wcex.style = CS_HREDRAW | CS_VREDRAW;
    wcex.lpfnWndProc = BoardProc;
    wcex.cbClsExtra = 0;
    wcex.cbWndExtra = 0;
    wcex.hInstance = hInstance;
    wcex.hIcon = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_ICON1));
    wcex.hCursor = LoadCursor(nullptr, IDC_CROSS);
    wcex.hbrBackground = nullptr;
    wcex.lpszMenuName = nullptr;
    wcex.lpszClassName = L"iBoardMainWnd";
    wcex.hIconSm = nullptr;
    return RegisterClassExW(&wcex);
}

ATOM RegisterBtnClass(HINSTANCE hInstance)
{
    WNDCLASSEXW wcex;
    wcex.cbSize = sizeof(WNDCLASSEX);
    wcex.style = 0;
    wcex.lpfnWndProc = BtnProc;
    wcex.cbClsExtra = 0;
    wcex.cbWndExtra = 0;
    wcex.hInstance = hInstance;
    wcex.hIcon = nullptr;
    wcex.hCursor = LoadCursor(nullptr, IDC_HAND);
    wcex.hbrBackground = nullptr;
    wcex.lpszMenuName = nullptr;
    wcex.lpszClassName = L"iBoardExpandBtn";
    wcex.hIconSm = nullptr;
    return RegisterClassExW(&wcex);
}

ATOM RegisterOverlayClass(HINSTANCE hInstance)
{
    WNDCLASSEXW wcex;
    wcex.cbSize = sizeof(WNDCLASSEX);
    wcex.style = 0;
    wcex.lpfnWndProc = OverlayProc;
    wcex.cbClsExtra = 0;
    wcex.cbWndExtra = 0;
    wcex.hInstance = hInstance;
    wcex.hIcon = nullptr;
    wcex.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wcex.hbrBackground = nullptr;
    wcex.lpszMenuName = nullptr;
    wcex.lpszClassName = L"iBoardOverlay";
    wcex.hIconSm = nullptr;
    return RegisterClassExW(&wcex);
}

ATOM RegisterKeyboardClass(HINSTANCE hInstance)
{
    WNDCLASSEXW wcex;
    wcex.cbSize = sizeof(WNDCLASSEX);
    wcex.style = 0;
    wcex.lpfnWndProc = KeyboardProc;
    wcex.cbClsExtra = 0;
    wcex.cbWndExtra = 0;
    wcex.hInstance = hInstance;
    wcex.hIcon = nullptr;
    wcex.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wcex.hbrBackground = nullptr;
    wcex.lpszMenuName = nullptr;
    wcex.lpszClassName = L"iBoardKeyboard";
    wcex.hIconSm = nullptr;
    return RegisterClassExW(&wcex);
}

int APIENTRY wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int nCmdShow)
{
    // 声明为 DPI 感知：避免高 DPI 屏幕下窗口位图被系统拉伸，导致文字/图标发虚锯齿
    {
        typedef HANDLE(WINAPI * PFN_SetProcessDpiAwarenessContext)(DWORD_PTR);
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        auto pSet = (PFN_SetProcessDpiAwarenessContext)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (pSet) pSet((DWORD_PTR)-4); // PER_MONITOR_AWARENESS_CONTEXT_V2
        else SetProcessDPIAware();
    }

    g_msgOpenVideo = RegisterWindowMessageW(kOpenVideoMsgName);

    // 启动参数：--video 首次启动直接进入视频模式；已有实例时在下方转发给现有窗口
    bool launchVideo = false;
    int launchArgc = 0;
    LPWSTR* launchArgv = CommandLineToArgvW(GetCommandLineW(), &launchArgc);
    for (int i = 1; launchArgv && i < launchArgc; ++i)
        if (_wcsicmp(launchArgv[i], L"--video") == 0 || _wcsicmp(launchArgv[i], L"/video") == 0)
            launchVideo = true;
    if (launchArgv) LocalFree(launchArgv);

    // 单实例检测：已在运行则直接退出/转发视频模式参数
    g_hMutex = CreateMutexW(nullptr, FALSE, L"Local\\iBoardSingleInstanceMutex");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (g_hMutex) CloseHandle(g_hMutex);
        if (launchVideo) {
            HWND existing = nullptr;
            // 首实例窗口可能尚未创建完成，短暂重试查找（最多 2s）
            for (int attempt = 0; attempt < 20 && !existing; ++attempt) {
                existing = FindWindowW(L"iBoardMainWnd", L"iBoard");
                if (!existing) Sleep(100);
            }
            if (existing) {
                // 首选 WM_COPYDATA：新旧版本首实例都能识别（自定义消息在老版本里会被忽略，
                // 而 PostMessage 仍会返回 TRUE，导致误判断已送达且不走回退）。
                COPYDATASTRUCT cds{};
                const wchar_t payload[] = L"--video";
                cds.dwData = 0x49425644; // IBVD
                cds.cbData = sizeof(payload);
                cds.lpData = (PVOID)payload;
                LRESULT ok = SendMessageTimeoutW(existing, WM_COPYDATA, 0, (LPARAM)&cds,
                                                 SMTO_ABORTIFHUNG | SMTO_BLOCK, 5000, nullptr);
                // 若被 UIPI 拦截或超时，再回退自定义注册消息（新版本首实例已显式放行）
                if (!ok && g_msgOpenVideo)
                    PostMessageW(existing, g_msgOpenVideo, 0, 0);
            }
        }
        return 0;
    }

    Diag::Init();
    // COM 统一初始化（WIC/D2D/DComp 使用同一 apartment）
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    CheckHr(hrCom, L"CoInitializeEx");

    FrameClock::Init();
    g_hInstance = hInstance;

    // GDI+ 仅用于退出密码键盘的独立分层窗口（与主渲染设备隔离）
    Gdiplus::GdiplusStartupInput gdsi;
    Gdiplus::GdiplusStartup(&g_gdiplusToken, &gdsi, nullptr);

    // 渲染设备：D3D11/DXGI/D2D/DWrite/WIC/DComp
    if (!g_renderer.Initialize()) {
        Diag::Log(L"[fatal] GPU 初始化失败且无法创建回退设备，程序退出");
        MessageBoxW(nullptr, L"iBoard 初始化图形设备失败。", L"iBoard", MB_ICONERROR | MB_OK);
        if (g_hMutex) CloseHandle(g_hMutex);
        CoUninitialize();
        Diag::Shutdown();
        return 1;
    }
    g_renderer.SetDeviceRecreatedCallback(RebuildGpuContent);

    // DirectWrite 私有字体（HarmonyOS Sans SC），失败自动回落系统字体
    {
        wchar_t localAppData[MAX_PATH] = { 0 };
        GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
        std::wstring candidates[3];
        candidates[0] = std::wstring(localAppData) + L"\\Microsoft\\Windows\\Fonts\\HarmonyOS_Sans_SC_Bold.ttf";
        candidates[1] = std::wstring(localAppData) + L"\\Microsoft\\Windows\\Fonts\\HarmonyOS_Sans_SC_Bold_0.ttf";
        candidates[2] = L"C:\\Windows\\Fonts\\HarmonyOS_Sans_SC_Bold.ttf";
        g_res.InitFonts(candidates);
    }

    // 读取主显示器当前活动模式刷新率（窗口创建后按所在显示器更新）
    UpdateDisplayMode();

    RegisterBoardClass(hInstance);
    RegisterBtnClass(hInstance);
    RegisterOverlayClass(hInstance);
    RegisterKeyboardClass(hInstance);
    LoadExpandIcon();

    // 普通绘图模式初始一页
    g_state.pages.push_back({});

    const RECT boardWa = GetBoardFullScreenRect(nullptr);
    const int boardX = boardWa.left, boardY = boardWa.top;
    const int boardW = boardWa.right - boardWa.left;
    const int boardH = boardWa.bottom - boardWa.top;
    g_boardBaseX = boardX;
    g_boardBaseY = boardY;

    // 主窗口：无边框、置顶、工具窗口风格；对齐旧版主窗——不挂 NOACTIVATE，
    // 白板可接收键盘/焦点；透明度由预乘 Alpha 的 swap chain 内容提供，
    // 不再依赖 WS_EX_LAYERED + UpdateLayeredWindow 作为主呈现路径。
    // 尺寸铺满整块显示器完整屏幕（rcMonitor，含任务栏区域），不受工作区限制。
    DWORD boardEx = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    g_hBoard = CreateWindowExW(boardEx, L"iBoardMainWnd", L"iBoard",
                               WS_POPUP, boardX, boardY, boardW, boardH,
                               nullptr, nullptr, hInstance, nullptr);

    // 创建主呈现表面（swap chain + DComp target/visual + 帧延迟等待对象）
    g_renderer.CreateSurface(g_hBoard, boardW, boardH, g_boardSurface);
    // 窗口尺寸/DPI/显示器变化时同步更新 swap chain 尺寸（WM_SIZE/WM_DPICHANGED 处理）
    ResizeBuffer(boardW, boardH);
    RefreshLayout();

    // 显示器刷新率只作为最高提交速率；swap chain 的最大帧延迟仍提供 GPU 背压。
    // 自动复位（不带 MANUAL_RESET）：手动复位会让信号一直保持，导致消息泵失去节流空转
    g_hThrottle = CreateWaitableTimerExW(nullptr, nullptr,
                    CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                    TIMER_ALL_ACCESS);

    LoadTrayIcon();
    AddTray(g_hBoard);
    timeBeginPeriod(1);

    // 展开按钮：独立、无激活、无任务栏图标的置顶 popup HWND，内容在 DComp visual 中
    int btnW = 100, btnH = 40;
    if (g_expandBmp) {
        D2D1_SIZE_F esz = g_expandBmp->GetSize();
        btnW = (int)esz.width; btnH = (int)esz.height;
    }
    RECT wa; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int btnX = 0;
    int btnY = wa.bottom - btnH - 78; // 在上一版基础上再上移 8px
    g_btnBaseY = btnY;
    g_btnAnimW = btnW;
    DWORD btnEx = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    g_hBtn = CreateWindowExW(btnEx, L"iBoardExpandBtn", L"",
                              WS_POPUP, btnX, btnY, btnW, btnH,
                              nullptr, nullptr, hInstance, nullptr);
    g_renderer.CreateSurface(g_hBtn, btnW, btnH, g_btnSurface);
    RenderBtnContent();

    // 置顶策略：UIAccess 超级置顶，前台切换/外部 Z 序重排事件即时修复 + 2s 定时兜底，始终压过其他 TOPMOST 窗口。
    g_zorder.Register(g_hBoard);
    g_zorder.Register(g_hBtn);
    g_zorder.Install(g_hBoard, WM_ZORDER_REPAIR);
    SetTimer(g_hBoard, IDT_BTN_TOPMOST, 2000, nullptr);
    // 翻页模式进程检测定时器：每 1s 扫描 powerpnt / wpp / easinote 并轮询 PPT COM 页码
    SetTimer(g_hBoard, IDT_PAGE_TURN_CHECK, 1000, nullptr);
    SetTimer(g_hBoard, IDT_FOCUS_CHECK, 100, nullptr);
    // 低级键盘钩子：观察放映期间物理翻页键，即时回主线程轮询页码
    g_kbLLHook = SetWindowsHookExW(WH_KEYBOARD_LL, KbLLProc, g_hInstance, 0);

    // 启动默认收起：直接隐藏白板、只淡入左下角展开按钮，进程保持正常优先级
    g_expanded = false;
    ApplyBoardProcessPriority(false);
    ShowWindow(g_hBoard, SW_HIDE);
    g_boardVisible = false;
    CancelBoardPointerInputForCollapse();
    RefreshHitTest(); // 启动收起态立即应用空窗口区域并交还焦点，杜绝默认收起时全屏拦截触摸
    ClearBoardFrame();
    BeginWindowFade(WindowFade::ButtonIn);
    if (launchVideo) {
        OpenVideoBoothMode(g_hBoard);
    }

    // 其余图标/大图延后到按钮显示之后再解码，避免启动阶段阻塞
    SetTimer(g_hBoard, IDT_DEFER_LOAD, 80, nullptr);

    // ---------- 消息泵：按需渲染，显示器刷新率封顶 ----------
    // 有帧需求时睡到下一次允许提交的时刻；无帧需求时退回 GetMessage 完全空闲。
    // 高频输入只更新模型和脏标记，不绕过调度器逐条提交。
    MSG msg{};
    bool quit = false;
    while (!quit) {
        HANDLE handles[1];
        DWORD nh = 0;
        bool needFrame = g_scheduler.NeedsFrame() && !g_shuttingDown;
        if (needFrame && g_hThrottle) {
            double remainingMs = g_scheduler.RemainingMs();
            LARGE_INTEGER rel;
            if (remainingMs > 0.0)
                rel.QuadPart = -(LONGLONG)(remainingMs * 10000.0);
            else
                rel.QuadPart = -1; // 已到期，立即触发
            SetWaitableTimerEx(g_hThrottle, &rel, 0, nullptr, nullptr, nullptr, 0);
            handles[nh++] = g_hThrottle;
        }

        if (nh > 0) {
            DWORD r = MsgWaitForMultipleObjectsEx(nh, handles, INFINITE, QS_ALLINPUT,
                                                  MWMO_INPUTAVAILABLE);
            if (r == WAIT_FAILED) break;
            if (r >= WAIT_OBJECT_0 && r < WAIT_OBJECT_0 + nh) {
                // 帧节拍到来时先排空输入，再按最新状态合成一帧。
                while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    if (msg.message == WM_QUIT) { quit = true; break; }
                    TranslateMessage(&msg);
                    DispatchMessage(&msg);
                }
                if (!quit && FrameGateOpen()) {
                    FlushLiveImmediateIfPending();
                    RenderTick();
                }
                continue;
            }
            // WAIT_OBJECT_0 + nh：有输入消息，批处理后继续
            while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) { quit = true; break; }
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            }
            if (!quit && FrameGateOpen()) {
                FlushLiveImmediateIfPending();
                if (g_scheduler.NeedsFrame()) RenderTick();
            }
            continue;
        }

        if (!GetMessage(&msg, nullptr, 0, 0)) break;
        TranslateMessage(&msg);
        DispatchMessage(&msg);
        if (!quit && FrameGateOpen()) {
            FlushLiveImmediateIfPending();
            if (g_scheduler.NeedsFrame()) RenderTick();
        }
    }

    // ---------- 统一清理（BeginShutdown 已销毁窗口；此处释放图形/COM/系统资源） ----------
    ShutdownRemoteService();
    g_camera.Stop();
    g_videoBmp.Reset();
    g_videoBmpW = g_videoBmpH = 0;
    g_committedViewCache.bmp.Reset();
    g_committedViewCache.valid = false;
    g_liveFrameCache.Reset();
    g_liveFrameCacheW = g_liveFrameCacheH = 0;
    g_photoViewCache.Reset();
    g_photoViewSource = nullptr;
    g_photoViewValid = false;
    g_splashBmp.Reset();
    g_splashW = g_splashH = 0;
    g_strokesLayer.Reset();
    g_liveLayer.Reset();
    ReleaseClearSnapshot();
    for (auto& s : g_blurCache) s.bmp.Reset();
    for (int i = 0; i < 6; ++i) { g_icons[i].Reset(); g_iconsDark[i].Reset(); }
    for (int i = 0; i < 2; ++i) g_navIcons[i].Reset();
    g_collapseIcon.Reset();
    g_collapseIconDark.Reset();
    g_expandBmp.Reset();
    g_aboutLogo.Reset();
    g_barBmp.Reset();
    g_lotteryImage.Reset();
    g_lotteryScaled.Reset();
    g_timerGlowSrc.Reset();
    g_timerGlowBmp.Reset();
    for (int i = 0; i < 3; ++i) { g_camIcons[i].Reset(); g_camIconsDark[i].Reset(); }
    for (int i = 0; i < 3; ++i) { g_ptIcons[i].Reset(); g_ptIconsDark[i].Reset(); }
    // PowerPoint COM 实例需在 CoUninitialize 之前释放
    g_pptComApp.Reset();
    // Raw Input 预解析数据（malloc 持有）
    for (auto& kv : g_rawCaps) free(kv.second.pp);
    g_rawCaps.clear();
    g_rawTouch.clear();
    g_renderer.Shutdown();

    if (g_hThrottle) { CloseHandle(g_hThrottle); g_hThrottle = nullptr; }
    if (g_kbDibBmp) { DeleteObject(g_kbDibBmp); g_kbDibBmp = nullptr; }
    if (g_kbDibDC)  { DeleteDC(g_kbDibDC); g_kbDibDC = nullptr; }
    delete g_keyboardBmp; g_keyboardBmp = nullptr;
    delete g_gdipFonts; g_gdipFonts = nullptr;
    Gdiplus::GdiplusShutdown(g_gdiplusToken);

    RemoveTray();
    timeEndPeriod(1); // 与启动时 timeBeginPeriod(1) 配对
    if (g_hMutex) { CloseHandle(g_hMutex); g_hMutex = nullptr; }
    CoUninitialize();
    Diag::Shutdown();
    return (int)msg.wParam;
}
