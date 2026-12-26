// Board.h : 白板笔迹模型、状态与核心绘图/撤销/橡皮切割算法
// 移植自原 HTML/JS 版（01app-data.js / 01app-canvas.js / 01app-shapes.js）
// 绘制层已从 GDI+ 迁移到 Direct2D；笔迹数据模型保留在 CPU 侧（BoardState），
// GPU 纹理只是可重建缓存。
#pragma once

#include "framework.h"
#include "GraphicsResources.h" // ColorU / D2D 资源
#include <d2d1_1.h>
#include <vector>
#include <memory>
#include <string>
#include <unordered_map>

// 屏幕逻辑点（本阶段无视图缩放/平移，逻辑坐标即屏幕坐标）
struct Pt
{
    float x = 0.f;
    float y = 0.f;
};

enum class ToolType { Mouse, Pen, Eraser };
enum class ShapeType { None, Circle, Line, Dashed, CoordSys, Quadrant };
enum class StrokeKind { Pen, Circle, Line, Dashed, CoordSys, Quadrant };

struct Stroke
{
    StrokeKind kind = StrokeKind::Pen;
    ColorU color = ColorU(255, 255, 255, 255);
    float width = 2.5f;

    std::vector<Pt> pts;          // 自由笔
    float cx = 0, cy = 0, r = 0;  // 圆形
    float x1 = 0, y1 = 0, x2 = 0, y2 = 0; // 直线/虚线
    float sx = 0, sy = 0, ssize = 0;      // 坐标系
    float qw = 0, qh = 0;                  // 非负象限
};

struct UndoEntry
{
    enum Type { Add, Erase, Clear } type = Add;
    std::shared_ptr<Stroke> stroke; // Add

    struct EraseEntry
    {
        std::shared_ptr<Stroke> orig;
        std::vector<std::shared_ptr<Stroke>> frags;
        int origIndex = 0;
    };
    std::vector<EraseEntry> entries; // Erase
    std::vector<std::shared_ptr<Stroke>> snapshot; // Clear
};

struct BoardState
{
    ToolType tool = ToolType::Pen;
    ShapeType shapeMode = ShapeType::None;

    ColorU currentColor = ColorU(255, 255, 255, 255);
    float currentSize = 2.5f;
    float eraserRadius = 25.0f;
    float normalEraserRadius = 25.0f;
    float megaEraserRadius = 80.0f;
    float megaEraserThreshold = 300.0f;
    bool isMegaEraser = false;

    std::vector<std::shared_ptr<Stroke>> strokes;
    std::vector<UndoEntry> undoStack;

    // 普通绘图模式多页：每页一份笔迹向量；currentPage 为当前页下标
    std::vector<std::vector<std::shared_ptr<Stroke>>> pages;
    int currentPage = 0;

    // 进行中的笔画
    bool drawing = false;
    std::shared_ptr<Stroke> currentStroke;
    Pt lastPt{ 0, 0 };
    std::vector<Pt> erasePath;

    // 形状预览
    Pt shapeStart{ 0, 0 };
    Pt shapeCurr{ 0, 0 };

    // 菜单开合
    bool penMenuOpen = false;
    bool eraserMenuOpen = false;
    bool moreMenuOpen = false;
    bool shapeSubmenu = false;

    // 关于弹窗 / 视频背景菜单
    bool aboutOpen = false;
    bool aboutRemoteOpen = false; // 关于面板的热点协同二级页面
    // 关于面板中的热点协同状态（服务本体由 RemoteBoard::Server 管理）
    bool remoteActive = false;
    bool remoteReady = false;
    int remoteClients = 0;
    std::wstring remoteStatus;
    std::wstring remoteUrl;
    std::wstring remoteSsid;
    std::wstring remotePassphrase;
    bool videoMenuOpen = false;
    bool videoActive = false; // 展台模式：实时摄像头画面铺在批注下层
    bool videoAlbumOnly = false; // 热点协同展台：只使用相册，绝不启动摄像头
    int videoRotation = 0;    // 0/1/2/3，每次顺时针 90°
    int videoWidth = 0, videoHeight = 0;
    int cameraIndex = 0;       // 当前选中的摄像头序号（多摄像头切换）
    std::wstring videoStatus; // 摄像头状态提示（关闭/请求权限/已开启/错误）

    // 视频模式附加工具栏/相册/退出确认（对齐参考 01app-album.js）
    bool exitVideoConfirmOpen = false; // 退出视频模式确认弹窗
    bool albumClearConfirmOpen = false; // 清空相册确认弹窗
    bool albumOpen = false;            // 相册面板开合（右侧滑入）
    int albumViewIndex = -1;           // 正在查看的照片下标；-1 = 实时摄像头画面
    int albumCount = 0;                // 照片总数（布局用，数据在 iBoard.cpp）
    float albumScroll = 0.f;           // 相册列表纵向滚动偏移（px）

    // 视频视图缩放/平移（展台模式鼠标工具：拖平移、滚轮/双指缩放，对齐 videoView）
    float videoScale = 1.f; // 1..5
    float videoTX = 0.f;
    float videoTY = 0.f;

    // 抽学号
    bool lotteryOpen = false;
    std::wstring lotteryStudent;
    std::wstring lotteryTimeText;

    // 计时器全屏覆盖层（对齐 timer.html：时钟 / 设置弹窗 / 倒计时 / 结束闪烁）
    bool timerOpen = false;        // 计时器覆盖层是否打开
    bool timerModalOpen = false;   // 计时设置弹窗是否打开
    bool timerRunning = false;     // 倒计时进行中
    bool timerFinished = false;    // 结束响铃/闪烁中
    int timerMin = 1;              // 设置：分钟（0..150）
    int timerSec = 0;              // 设置：秒（0..60）
    bool timerPickerOpen = false;  // 快捷选值面板是否打开
    int timerPickerTarget = 0;     // 0=分钟 1=秒

    // 画笔菜单开关（本阶段仅保存状态）
    bool boxSelect = false;
    bool multiFinger = true;

    // 橡皮清空滑块
    bool sliderDragging = false;
    bool sliderTriggered = false;
    float sliderProgress = 0.f;

    // 滑动清空渐隐动画：clearing 期间 clearFade 由 1 衰减到 0，再真正清空
    bool clearing = false;
    float clearFade = 1.f;

    // 透明叠加模式
    bool transparentMode = false;

    // PPT 外部放映批注模式（移植自 01app-ppt.js state.pptPages）：
    // 透明模式下检测到 PowerPoint 放映时进入；每张幻灯片对应独立笔迹页，
    // COM 页码轮询驱动翻页时自动保存/载入对应页笔迹。
    bool pptActive = false;
    std::unordered_map<int, std::vector<std::shared_ptr<Stroke>>> pptPages;
    int pptCurrent = 1; // 当前幻灯片页码（1 起）
    int pptTotal = 0;   // 总页数（COM 可取到时有效）

    // 翻页工具栏（左下/右下）当前是否显示（透明模式 + 检测到演示目标）
    bool pageTurnVisible = false;

    // 工具栏收起态（对齐参考 body.toolbar-collapsed）：主工具栏与翻页钮隐藏，
    // 屏幕下方中间显示“展开工具栏”按钮；PPT 批注模式收起时强制点击穿透，仅该按钮豁免。
    bool toolbarCollapsed = false;

    // 希沃“仅抽学号”模式（移植自 01app-pageturn.js seewoLottery）：
    // 检测到 easinote 窗口后隐藏除抽学号按钮外的全部元素，其余区域点击穿透。
    bool seewoLottery = false;

    // 视图平移（画布拖动）与鼠标框选
    float panX = 0.f, panY = 0.f;
    bool panning = false;
    Pt panGrab{ 0, 0 };
    float panGrabX = 0.f, panGrabY = 0.f;

    bool selecting = false;
    Pt selStart{ 0, 0 };
    Pt selCurr{ 0, 0 };
    std::vector<int> selected; // 当前页被选中笔迹下标
    // 选区拖拽：0=无 1=移动 2=角点缩放（对齐参考实现：角手柄缩放/内部移动/空白新框选）
    int selDragMode = 0;
    Pt selGrab{ 0, 0 };
    // 缩放锚点（对角）与方向符号；uniform=等比（右下角）
    Pt selAnchor{ 0, 0 };
    float selSignX = 1.f, selSignY = 1.f;
    bool selUniform = false;
};

// 配色（与 penConfig.colors 一致）
struct ColorDef
{
    const wchar_t* name;
    ColorU color;
};
extern const std::vector<ColorDef> kColors;
extern const std::vector<float> kSizes;      // 1, 2.5, 5, 10
extern const std::vector<float> kSizeDots;   // 4, 8, 12, 16

// ---------- 工具函数 ----------
ColorU ParseHex(const std::wstring& hex);
float DistPt(Pt a, Pt b);
float DistPointToSegment(Pt q, Pt A, Pt B);

// ---------- 渲染（Direct2D）----------
// 绘制到指定的 D2D 上下文；res 提供缓存笔刷/几何。抗锯齿由 context 统一
// （D2D1_ANTIALIAS_MODE_PER_PRIMITIVE），矢量几何栅格化交由 GPU。
void DrawStroke(ID2D1DeviceContext* ctx, GraphicsResources* res, const Stroke& s,
                float alphaMul = 1.f, float widthScale = 1.f, bool fillEndCap = true);
void DrawSmoothPath(ID2D1DeviceContext* ctx, GraphicsResources* res, const std::vector<Pt>& pts,
                    const ColorU& color, float width, float alphaMul = 1.f, bool fillEndCap = true);
// 增量落笔：把一批新点画进已有位图上下文
void DrawPenIncrement(ID2D1DeviceContext* ctx, GraphicsResources* res,
                      const Stroke& s, Pt from, const std::vector<Pt>& pts);
// 增量追加：画到第 k 个点（0 起）对应的那一段。k=1 为首段直线，
// k>=2 为与全量平滑路径同一几何的中点二次贝塞尔段。
void DrawPenSegmentAt(ID2D1DeviceContext* ctx, GraphicsResources* res,
                      const Stroke& s, size_t k, float widthScale = 1.f);
// 光栅擦除（destination-out 等效，基于 PRIMITIVE_BLEND_COPY）
void ErasePoints(ID2D1DeviceContext* ctx, GraphicsResources* res,
                 const std::vector<Pt>& points, float radius);

// ---------- 橡皮命中与切割 ----------
bool StrokeIntersectsPath(const Stroke& s, const std::vector<Pt>& path, float radius);
std::vector<std::shared_ptr<Stroke>> SplitStrokeByEraser(
    const Stroke& stroke, const std::vector<Pt>& erasePath, float radius);

// 实时擦除：只切割改写 state.strokes，不记录撤销（撤销条目由拖拽结束时统一提交）
std::vector<UndoEntry::EraseEntry> EraseStrokesLive(
    BoardState& st, const std::vector<Pt>& path, float radiusOverride = -1.f);

// 提交一次擦除：命中切割 + 记录撤销，直接改写 state.strokes
void CommitEraseForPath(BoardState& st, const std::vector<Pt>& path, float radiusOverride = -1.f);

// ---------- 撤销 ----------
void PushUndo(BoardState& st, const UndoEntry& op);
void Undo(BoardState& st);
void ClearAll(BoardState& st); // 记录 clear 撤销快照后清空

// ---------- 吸附 ----------
struct SnapResult { float x = 0, y = 0; bool didSnap = false; };
SnapResult SnapToPoint(BoardState& st, float x, float y);
// 直线角度吸附：偏差 <3° 水平，>87° 垂直
void AngleSnap(const Pt& start, Pt& end);
