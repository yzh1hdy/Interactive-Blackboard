// Ui.h : 工具栏/菜单布局、命中测试与 Direct2D/DirectWrite 绘制（复刻原 01styles.css 外观）
#pragma once

#include "Board.h"
#include <array>

struct Rect
{
    int x = 0, y = 0, w = 0, h = 0;
    bool Contains(int px, int py) const
    {
        return px >= x && px < x + w && py >= y && py < y + h;
    }
};

inline D2D1_RECT_F ToRectF(const Rect& r)
{
    return D2D1::RectF((float)r.x, (float)r.y, (float)(r.x + r.w), (float)(r.y + r.h));
}

enum class UiAction
{
    None = 0,
    ToolMouse, ToolPen, ToolEraser, Undo, More, Lottery,
    PenColor, PenSize, ToggleBox, ToggleMulti,
    EraserTrack,
    MoreShape, MoreFunction, MoreTimer, MoreTransparent, MoreVideo, MoreAbout,
    ShapeCircle, ShapeLine, ShapeDashed, ShapeCoord, ShapeQuadrant, ShapeBack,
    AboutUpdateLog, AboutRemote, AboutRemoteToggle, AboutRemoteBack, AboutRemoteCopy,
    AboutReset, AboutRestart, AboutOk,
    VideoToggle, VideoRotate, VideoNextCamera, VideoCapture, VideoAlbum,
    // 视频模式相机工具条 / 相册 / 退出确认（对齐参考 01app-album.js）
    CamExitVideo,      // 相机工具条-退出视频模式（弹出确认）
    ExitVideoOk,       // 确认退出视频
    ExitVideoCancel,   // 取消退出
    AlbumViewPhoto,    // 查看相册照片（param = 下标）
    AlbumClear,        // 清空相册（先弹出确认）
    AlbumClearOk,      // 确认清空相册
    AlbumClearCancel,  // 取消清空相册
    AlbumReturn,       // 返回相机
    // 计时器全屏覆盖层
    TimerExit,         // 退出计时器（主按钮左侧）
    TimerMain,         // 主按钮：打开设置弹窗 / 结束计时 / 停止闪动
    TimerModalStart,   // 弹窗：开始计时
    TimerModalCancel,  // 弹窗：取消
    TimerMinUp, TimerMinDown,
    TimerSecUp, TimerSecDown,
    TimerPickerOpen,   // 打开快捷选值面板（param: 0=分钟 1=秒）
    TimerPickerPick,   // 选中数值（param: 数值）
    TimerPickerClose,  // 关闭快捷选值面板
    ToolHide, PagePrev, PageNext,
    ToolbarExpand,     // 收起态下屏幕下方中间的“展开工具栏”按钮
    // 翻页工具栏（透明模式扩展：检测到 PowerPoint/WPS 放映时显示）
    PageTurnExit,      // 退出放映（PPT 走 COM View.Exit，其余发 Alt+F4）
    PageTurnPrev,      // 上一页（方向键分步推进动画）
    PageTurnNext,      // 下一页
};

struct HitResult
{
    UiAction action = UiAction::None;
    int param = 0;
};

struct UiLayout
{
    Rect client;

    Rect toolbar;
    Rect btnMouse, btnPen, btnEraser, btnUndo, btnMore, btnLottery;
    Rect highlight;

    bool penMenuVisible = false;
    bool eraserMenuVisible = false;
    bool moreMenuVisible = false;

    Rect penMenuR;
    std::array<Rect, 12> colorSwatches;
    std::array<Rect, 4> sizeBtns;
    Rect toggleBox;
    Rect toggleMulti;

    Rect eraserMenuR;
    Rect eraserTrack;

    Rect moreMenuR;
    std::array<Rect, 6> moreMain;
    std::array<Rect, 6> moreShape;

    // 关于弹窗
    bool aboutVisible = false;
    Rect aboutR;
    std::array<Rect, 5> aboutBtns;

    // 视频背景菜单
    bool videoMenuVisible = false;
    Rect videoMenuR;
    Rect videoToggle;
    Rect videoRotate;
    Rect videoCamera;
    Rect videoCapture, videoAlbum;

    // 抽学号全屏覆盖层
    bool lotteryVisible = false;
    Rect lotteryR;

    Rect btnHide;       // 左侧“隐藏”按钮
    Rect navPrev;       // 右下角翻页：上一页
    Rect navNext;       // 右下角翻页：下一页
    Rect navIndicator;  // 页码指示

    // 工具栏收起态：底部中间“展开工具栏”按钮（CSS .expand-toolbar-btn）
    bool expandToolbarVisible = false;
    Rect btnExpandToolbar{};

    // 翻页工具栏（左下/右下，透明模式扩展；CSS .page-turn-toolbar）
    bool pageTurnLeftVisible = false;
    bool pageTurnRightVisible = false;
    Rect pageTurnLeft{};                // 左下工具栏整体
    Rect pageTurnRight{};               // 右下工具栏整体
    std::array<Rect, 3> ptBtnL{};       // 左侧：退出 / 向左 / 向右
    std::array<Rect, 3> ptBtnR{};       // 右侧：向左 / 向右 / 退出

    // 希沃“仅抽学号”模式：放大后的抽学号按钮（64×64，其余元素隐藏）
    Rect seewoLotteryBtn{};

    // 视频模式附加：相机工具条（退出/拍照/相册）、相册面板、退出确认弹窗
    bool camToolbarVisible = false;
    Rect camToolbar{};
    Rect camBtn[3]{};                 // 退出 / 拍照 / 相册
    bool exitConfirmVisible = false;
    Rect exitConfirmR{};              // 全屏图片区域
    Rect exitConfirmClose{};          // 图片右上角关闭按钮
    Rect exitConfirmOk{};
    Rect exitConfirmCancel{};
    bool albumPanelVisible = false;
    Rect albumPanel{};
    Rect albumHeader{};
    Rect albumCloseBtn{};
    Rect albumClearBtn{};
    Rect albumReturnBtn{};
    std::vector<Rect> albumItems{};   // 各照片条目整格
    std::vector<Rect> albumThumbs{};  // 条目内缩略图区域（与 albumItems 同序）

    // 计时器全屏覆盖层
    bool timerVisible = false;
    Rect timerR;
    Rect timerExitBtn;                // 退出按钮（主按钮左侧）
    Rect timerMainBtn;                // 主按钮
    bool timerModalVisible = false;
    Rect timerModalR;
    Rect timerMinBox, timerSecBox;    // 分钟 / 秒数值框
    Rect timerMinUp, timerMinDown;
    Rect timerSecUp, timerSecDown;
    Rect timerModalStart, timerModalCancel;
    // 快捷选值面板
    bool timerPickerVisible = false;
    Rect timerPickerR;
    std::vector<Rect> timerPickerBtns;
    std::vector<int> timerPickerValues;
};

// 根据窗口尺寸与当前状态计算全部控件矩形
void ComputeLayout(UiLayout& lay, const RECT& client, const BoardState& st);

// 命中测试：返回动作与参数（色板/粗细序号）；透明模式下隐藏按钮与翻页导航不响应
HitResult HitTest(const UiLayout& lay, const BoardState& st, int px, int py);

// 热点协同弹窗经过整体缩放后的实际可见区域；其他关于面板仍使用 aboutR。
bool UiRemoteDialogContains(const UiLayout& lay, const BoardState& st, int px, int py);

// 绘制 UI（Direct2D）：在笔迹/背景之后调用
// icons 顺序：鼠标、笔、橡皮、撤回、更多、抽学号
void PaintUI(ID2D1DeviceContext* ctx, GraphicsResources* res,
             const UiLayout& lay, const BoardState& st,
             ID2D1Bitmap* const icons[6], ID2D1Bitmap* const iconsDark[6],
             ID2D1Bitmap* const navIcons[2], ID2D1Bitmap* aboutLogo,
             ID2D1Bitmap* const ptIcons[3], ID2D1Bitmap* const ptIconsDark[3]);

// 切换“更多”菜单的图形子菜单状态
void UiSetShapeSubmenu(bool v);
bool UiMenuAnimationActive();
// 任一菜单正在播放关闭动画（此时菜单仍可见，不得开启点击穿透）
bool UiAnyMenuClosing();
// 菜单浮入动画当前的垂直偏移（px，正值为面板相对最终位置下移）；0 表示动画已结束
float UiMenuAnimOffset(int index);
// 菜单当前透明度（0..1），用于打开/关闭时的渐变
float UiMenuAnimAlpha(int index);
// 菜单打开瞬间钉住浮入动画起始时刻，保证首帧从 opacity 0 / 下移 34px 起播，
// 避免首帧先按最终态绘制、随后才从起始位补播动画造成“闪一下最终效果”。
void UiNotifyMenuOpen(int index);

// 首帧真正开始绘制菜单前调用：把动画起点对齐到本帧绘制时刻，避免打开菜单后的
// 首次模糊/阴影/字形缓存准备耗时被计入动画进度，导致首帧直接跳到末段甚至最终位置
void UiSyncMenuAnimFrameClock();
// 清理菜单动画状态（用于启动预热结束后复位，避免预热残留伪关闭动画）
void UiResetMenuAnimations(const bool openState[5]);

// PPT 模式主工具栏/翻页栏与底部展开按钮的联动滑动渐隐动画
void UiStartToolbarAnimation(bool collapsing);
void UiCancelToolbarAnimation();
bool UiToolbarAnimationActive();

// 供 iBoard.cpp 中视频相册等附加 UI 复用的基础绘制件
void UiFillRound(ID2D1DeviceContext* ctx, GraphicsResources* res, const Rect& r, float radius, ColorU c);
void UiStrokeRound(ID2D1DeviceContext* ctx, GraphicsResources* res, const Rect& r, float radius,
                   ColorU c, float w = 1.f);
void UiGlassPanel(ID2D1DeviceContext* ctx, GraphicsResources* res, const Rect& r, float radius,
                  ColorU base, bool dark, float alphaMul = 1.f);
void UiDrawSoftShadow(ID2D1DeviceContext* ctx, GraphicsResources* res, const Rect& rc,
                      float radius, float alphaMul = 1.f);
// 视频模式相机工具条：icons 顺序 退出/拍照/相册；darkIcons 为浅色栏反色版本
void DrawCameraToolbar(ID2D1DeviceContext* ctx, GraphicsResources* res,
                       const UiLayout& lay, const BoardState& st,
                       ID2D1Bitmap* const camIcons[3], ID2D1Bitmap* const darkIcons[3]);
// 视频模式确认弹窗：全屏 popwin.png，支持打开/关闭的缩放与渐变动画
void DrawExitVideoConfirm(ID2D1DeviceContext* ctx, GraphicsResources* res,
                          const UiLayout& lay, const BoardState& st,
                          ID2D1Bitmap* popupImage, float alpha, float scale);
