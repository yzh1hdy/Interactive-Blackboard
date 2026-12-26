// Ui.cpp : 工具栏/菜单布局、命中测试与 Direct2D/DirectWrite 绘制
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include "Ui.h"
#include "FrameScheduler.h" // FrameClock：统一 QPC 动画时间源
#include "CameraCapture.h"
#include "QrCode.h"
#include <windows.h>
#include <cmath>
#include <algorithm>
#include <iterator>
#include <cwchar>

// ---- 与 CSS 对应的尺寸常量 ----
constexpr int BTN_W = 48;
constexpr int BTN_H = 50;
constexpr int TB_GAP = 24;
constexpr int TB_PAD_X = 21;
constexpr int TB_PAD_Y = 8;
constexpr int TB_RADIUS = 34;
constexpr int ICON_SIZE = 25;

// 热点协同弹窗按参考稿尺寸绘制，实际显示时整体等比缩小。
constexpr float kRemoteDialogScale = 0.70f;

// 命中区域相对视觉矩形四周外扩 pad 像素（仅判定区放大，外观保持不变）
static bool ContainsPad(const Rect& r, int px, int py, int pad)
{
    return px >= r.x - pad && px < r.x + r.w + pad &&
           py >= r.y - pad && py < r.y + r.h + pad;
}
// 翻页按钮视觉为 28×28，命中区四周各外扩 10px，方便触控点按
constexpr int NAV_HIT_PAD = 10;

// 更多菜单是否处于图形子菜单
static bool g_shapeSubmenu = false;
static double g_menuAnimStart[5] = {};
static bool g_menuFirstFrame[5] = {};
static bool g_menuWasOpen[5] = {};
static double g_menuCloseStart[5] = {};
static bool g_menuClosing[5] = {};
// 关闭动画起始偏移：浮入中途关闭时从当前位置续接下滑，避免瞬间归零造成“向上跳”
static float g_menuCloseFrom[5] = {};
static constexpr float kMenuCloseMs = 160.f;
void UiSetShapeSubmenu(bool v) { g_shapeSubmenu = v; }

// 动画时间统一走 QPC 单调时钟：掉帧后按真实时间追赶，不产生动画漂移
static double UiNowMs() { return FrameClock::NowMs(); }

static D2D1_MATRIX_3X2_F BeginMenuFloatIn(ID2D1DeviceContext* ctx, int index)
{
    D2D1_MATRIX_3X2_F old;
    ctx->GetTransform(&old);
    ctx->SetTransform(D2D1::Matrix3x2F::Translation(0.f, UiMenuAnimOffset(index)) * old);
    return old;
}

static void EndMenuFloatIn(ID2D1DeviceContext* ctx, D2D1_MATRIX_3X2_F old)
{
    ctx->SetTransform(old);
}

// 1D cubic-bezier 求值（对齐 CSS transition-timing-function）：
// 牛顿迭代反解 x(u)=t，再取 y(u)。用于菜单浮入 cubic-bezier(.2,.8,.2,1)、
// 浮出 cubic-bezier(.42,0,1,1)，曲线与浏览器一致，运动更顺滑。
static float CubicBezier(float t, float x1, float y1, float x2, float y2)
{
    if (t <= 0.f) return 0.f;
    if (t >= 1.f) return 1.f;
    auto bx = [&](float u) {
        float mu = 1.f - u;
        return 3.f * mu * mu * u * x1 + 3.f * mu * u * u * x2 + u * u * u;
    };
    auto bxd = [&](float u) {
        float mu = 1.f - u;
        return 3.f * mu * mu * x1 + 6.f * mu * u * (x2 - x1) + 3.f * u * u * (1.f - x2);
    };
    auto by = [&](float u) {
        float mu = 1.f - u;
        return 3.f * mu * mu * u * y1 + 3.f * mu * u * u * y2 + u * u * u;
    };
    float u = t;
    for (int i = 0; i < 8; ++i) {
        float d = bxd(u);
        if (std::abs(d) < 1e-6f) break;
        u -= (bx(u) - t) / d;
        u = std::max(0.f, std::min(1.f, u));
    }
    return by(u);
}

bool UiMenuAnimationActive()
{
    double now = UiNowMs();
    for (int i = 0; i < 5; ++i) {
        if (g_menuAnimStart[i] && now - g_menuAnimStart[i] < 420) return true;
        if (g_menuClosing[i] && now - g_menuCloseStart[i] < kMenuCloseMs) return true;
    }
    return false;
}

// 任一菜单正在播放关闭动画：此期间菜单仍在屏幕上，透明模式不得开启点击穿透
bool UiAnyMenuClosing()
{
    double now = UiNowMs();
    for (int i = 0; i < 5; ++i) {
        if (g_menuClosing[i] && now - g_menuCloseStart[i] < kMenuCloseMs) return true;
    }
    return false;
}

// 与 BeginMenuFloatIn 同一 easing：浮入期间面板相对最终位置下移 34px，按
// cubic-bezier(.2,.8,.2,1) 回到 0；关闭期间按 cubic-bezier(.42,0,1,1) 下滑 34px。
// 纯读取函数：不得在此修改动画状态，否则同一帧内先调用者会把关闭态提前终结，
// 菜单在结束瞬间以不透明状态跳回原位置（向上闪）
float UiMenuAnimOffset(int index)
{
    if (index < 0 || index >= 5) return 0.f;
    double now = UiNowMs();
    // 关闭动画：面板留在原地，只做快速渐变消失，不再下滑位移
    if (g_menuClosing[index]) {
        return 0.f;
    }
    if (g_menuAnimStart[index]) {
        float elapsed = (float)(now - g_menuAnimStart[index]);
        if (elapsed < 420.f) {
            float t = (std::min)(1.f, (std::max)(0.f, elapsed / 420.f));
            float eased = CubicBezier(t, .2f, .8f, .2f, 1.f);
            return 34.f * (1.f - eased);
        }
    }
    return 0.f;
}

// 菜单透明度：与位移同曲线、同时长整体渐变（对齐 CSS keyframes 的 opacity 0->1 / 1->0）。
// 同为纯读取：关闭超时后保持 0（不可见），由 ComputeLayout 统一结束关闭态
float UiMenuAnimAlpha(int index)
{
    if (index < 0 || index >= 5) return 1.f;
    double now = UiNowMs();
    if (g_menuClosing[index]) {
        float elapsed = (float)(now - g_menuCloseStart[index]);
        float t = (std::min)(1.f, (std::max)(0.f, elapsed / kMenuCloseMs));
        return 1.f - CubicBezier(t, .42f, 0.f, 1.f, 1.f);
    }
    if (g_menuAnimStart[index]) {
        float elapsed = (float)(now - g_menuAnimStart[index]);
        if (elapsed < 420.f) {
            float t = (std::min)(1.f, (std::max)(0.f, elapsed / 420.f));
            return CubicBezier(t, .2f, .8f, .2f, 1.f);
        }
    }
    return 1.f;
}

void UiNotifyMenuOpen(int index)
{
    if (index < 0 || index >= 5) return;
    g_menuAnimStart[index] = UiNowMs();
    g_menuFirstFrame[index] = true;
    g_menuClosing[index] = false;
    g_menuWasOpen[index] = true;
}

void UiSyncMenuAnimFrameClock()
{
    double now = UiNowMs();
    for (int i = 0; i < 5; ++i) {
        if (!g_menuFirstFrame[i]) continue;
        if (g_menuAnimStart[i]) g_menuAnimStart[i] = now;
        g_menuFirstFrame[i] = false;
    }
}

void UiResetMenuAnimations(const bool openState[5])
{
    for (int i = 0; i < 5; ++i) {
        g_menuAnimStart[i] = 0;
        g_menuFirstFrame[i] = false;
        g_menuCloseStart[i] = 0;
        g_menuClosing[i] = false;
        g_menuWasOpen[i] = openState ? openState[i] : false;
    }
}

// PPT 工具栏收起/展开共用一条时间线：主工具栏向下淡出，展开按钮从底部浮入；
// 反向展开时两组控件交叉渐变，避免原实现直接切换造成闪烁。
static constexpr double kToolbarAnimMs = 240.0;
static double g_toolbarAnimStart = 0.0;
static bool g_toolbarAnimRunning = false;
static bool g_toolbarAnimCollapsing = false;

void UiStartToolbarAnimation(bool collapsing)
{
    g_toolbarAnimStart = UiNowMs();
    g_toolbarAnimRunning = true;
    g_toolbarAnimCollapsing = collapsing;
}

void UiCancelToolbarAnimation()
{
    g_toolbarAnimRunning = false;
    g_toolbarAnimStart = 0.0;
}

bool UiToolbarAnimationActive()
{
    return g_toolbarAnimRunning && UiNowMs() - g_toolbarAnimStart < kToolbarAnimMs;
}

static float ToolbarAnimEase()
{
    if (!g_toolbarAnimRunning) return 1.f;
    float t = (float)std::clamp((UiNowMs() - g_toolbarAnimStart) / kToolbarAnimMs, 0.0, 1.0);
    return CubicBezier(t, .2f, .8f, .2f, 1.f);
}

// 普通模式玻璃底：页面底色 #0f261e 提亮后的偏绿玻璃
static const ColorU kGlassWhite8(42, 138, 182, 148);
static const ColorU kMenuFill(42, 138, 182, 148);
// 透明模式菜单：灰白底（同工具栏 #f2f2f2 / 边框 #e5e5e5），正文深灰，强调色用滑块蓝
static const ColorU kMenuFillDark(255, 242, 242, 242);
static const ColorU kMenuBorderDark(255, 229, 229, 229);
// 按钮底：同色系偏亮绿调玻璃
static const ColorU kBtnFill(36, 148, 192, 158);
static const ColorU kPink(255, 255, 192, 203);
static const ColorU kWhite(255, 255, 255, 255);
// 透明模式选中滑块：#719eff / 边框 #4d81ef
static const ColorU kHighlightBlue(255, 113, 158, 255);
static const ColorU kHighlightBlueBorder(255, 77, 129, 239);
// 透明模式工具栏：#f2f2f2 / 边框 #e5e5e5
static const ColorU kTransBarFill(255, 242, 242, 242);
static const ColorU kTransBarBorder(255, 229, 229, 229);
// 视频模式黄灰体系（与相册一致）
static const ColorU kVideoBarFill(255, 222, 222, 222);       // #dedede
static const ColorU kVideoBarBorder(255, 179, 179, 179);    // #b3b3b3
static const ColorU kVideoText(255, 106, 106, 106);         // #6a6a6a
static const ColorU kVideoYellow(255, 253, 245, 85);        // #fdf555
static const ColorU kVideoYellowBorder(255, 214, 190, 0);   // #d6be00，稍深黄色边框
static const ColorU kVideoSoftFill(255, 232, 232, 232);     // #e8e8e8
static const ColorU kVideoSelLeft(255, 106, 106, 106);      // #6a6a6a
static const ColorU kVideoSelRight(255, 164, 164, 164);     // #a4a4a4
static const ColorU kVideoSelBorderLeft(255, 150, 150, 150); // #969696
static const ColorU kVideoSelBorderRight(255, 186, 186, 186);// #bababa

// ---------- 几何辅助（Direct2D 圆角几何，逐 primitive 抗锯齿） ----------

static void FillRound(ID2D1DeviceContext* ctx, GraphicsResources* res,
                      const Rect& r, float radius, const ColorU& c)
{
    if (auto* geo = res->RoundedRect(ToRectF(r), radius))
        if (auto* brush = res->SolidBrush(c))
            ctx->FillGeometry(geo, brush);
}

static void StrokeRound(ID2D1DeviceContext* ctx, GraphicsResources* res,
                        const Rect& r, float radius, const ColorU& c, float width = 1.f)
{
    if (auto* geo = res->RoundedRect(ToRectF(r), radius))
        if (auto* brush = res->SolidBrush(c))
            ctx->DrawGeometry(geo, brush, width, res->StrokeStyle(false));
}

// 视频模式选中胶囊：从左到右的灰色渐变填充/描边，颜色与相册选中框一致。
static void FillGradientRound(ID2D1DeviceContext* ctx, GraphicsResources* res,
                               const Rect& r, float radius,
                               const ColorU& left, const ColorU& right, bool border)
{
    if (r.w <= 0 || r.h <= 0) return;
    D2D1_GRADIENT_STOP stops[2]{};
    stops[0].position = 0.f;
    stops[0].color = ToD2D(left);
    stops[1].position = 1.f;
    stops[1].color = ToD2D(right);
    ComPtr<ID2D1GradientStopCollection> collection;
    if (FAILED(ctx->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2,
                                                 D2D1_EXTEND_MODE_CLAMP, &collection)))
        return;
    ComPtr<ID2D1LinearGradientBrush> brush;
    auto props = D2D1::LinearGradientBrushProperties(
        D2D1::Point2F((float)r.x, (float)r.y),
        D2D1::Point2F((float)(r.x + r.w), (float)r.y));
    if (FAILED(ctx->CreateLinearGradientBrush(props, collection.Get(), &brush))) return;
    if (auto* geo = res->RoundedRect(ToRectF(r), radius)) {
        if (border) ctx->DrawGeometry(geo, brush.Get(), 1.8f);
        else ctx->FillGeometry(geo, brush.Get());
    }
}

// 仅上部圆角、下部直角的填充（对齐 CSS border-radius: 11px 11px 0 0）
static void FillTopRound(ID2D1DeviceContext* ctx, GraphicsResources* res,
                         const Rect& r, float radius, const ColorU& c)
{
    if (r.w <= 0 || r.h <= 0) return;
    auto* factory = res->D2DFactory();
    if (!factory) return;
    ComPtr<ID2D1PathGeometry> geo;
    if (factory->CreatePathGeometry(geo.GetAddressOf()) != S_OK) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (geo->Open(sink.GetAddressOf()) != S_OK) return;
    float x = (float)r.x, y = (float)r.y, w = (float)r.w, h = (float)r.h;
    float rad = radius;
    if (rad > w / 2.f) rad = w / 2.f;
    if (rad > h / 2.f) rad = h / 2.f;
    sink->BeginFigure(D2D1::Point2F(x, y + h), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(x, y + rad));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(x + rad, y),
        D2D1::SizeF(rad, rad), 0.f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->AddLine(D2D1::Point2F(x + w - rad, y));
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(x + w, y + rad),
        D2D1::SizeF(rad, rad), 0.f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->AddLine(D2D1::Point2F(x + w, y + h));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    if (auto* brush = res->SolidBrush(c))
        ctx->FillGeometry(geo.Get(), brush);
}

// 边缘高光：对齐 CSS inset 0 ±1px 2px rgba(255,255,255,.3) + 水平 mask。
// 一条连续的水平渐变笔刷沿内缩 1px 的圆角轮廓描边（宽 2px），两端渐隐、中段提亮，
// 避免多段半透明描边叠加产生的亮度不均与双边。
static void DrawEdgeHighlights(ID2D1DeviceContext* ctx, GraphicsResources* res,
                               const Rect& r, float radius, float alphaMul)
{
    if (r.w <= 6 || r.h <= 6) return;
    float w = (float)r.w;
    auto* brush = res->EdgeHighlightBrush(w, alphaMul);
    if (!brush) return;
    Rect inset{ r.x + 1, r.y + 1, r.w - 2, r.h - 2 };
    auto* geo = res->RoundedRect(ToRectF(inset), (std::max)(0.f, radius - 1.f));
    if (!geo) return;
    // 渐变以面板左边缘为原点
    brush->SetTransform(D2D1::Matrix3x2F::Translation((float)r.x, 0.f));
    ctx->DrawGeometry(geo, brush, 2.0f, res->StrokeStyle(false));
    brush->SetTransform(D2D1::Matrix3x2F::Identity());
}

// 多层玻璃面板：复刻 CSS ::before（半透白底 + 上下内提亮）与 ::after（上下边缘高光 + 水平渐隐）。
static void DrawGlassPanel(ID2D1DeviceContext* ctx, GraphicsResources* res,
                           const Rect& r, float radius, const ColorU& base,
                           bool dark = false, float alphaMul = 1.f)
{
    alphaMul = std::max(0.f, std::min(1.f, alphaMul));
    // 外投影：0 14px 36px rgba(0,0,0,.32)，D2D Shadow effect（GPU 高斯模糊，按几何缓存）
    res->DrawSoftShadow(ctx, ToRectF(r), radius, 8.f, 15.f,
                        ColorU((unsigned char)((dark ? 102 : 82)), 0, 0, 0), alphaMul);

    // 面板底色与模糊背景层一样按动画进度淡入，避免首帧以全不透明实色直接闪出；
    // 模糊层同步位移+同透明度淡入后，不会再透出更亮底色造成停顿后的亮暗跳变。
    if (base.a > 0) FillRound(ctx, res, r, radius, MulAlphaU(base, alphaMul));
    // 上下对称 1px 边缘高光（CSS inset 0 ±1px 2px rgba(255,255,255,.3) + 水平 mask）
    DrawEdgeHighlights(ctx, res, r, radius, alphaMul);
}

static void DrawText(ID2D1DeviceContext* ctx, GraphicsResources* res, const wchar_t* text,
                     const Rect& r, float size, ColorU color,
                     DWRITE_TEXT_ALIGNMENT h = DWRITE_TEXT_ALIGNMENT_CENTER,
                     DWRITE_PARAGRAPH_ALIGNMENT v = DWRITE_PARAGRAPH_ALIGNMENT_CENTER)
{
    res->DrawText(ctx, text, ToRectF(r), size, color, h, v);
}

// ---------- 布局 ----------

void ComputeLayout(UiLayout& lay, const RECT& client, const BoardState& st)
{
    lay.client = { client.left, client.top, client.right - client.left, client.bottom - client.top };
    int W = lay.client.w, H = lay.client.h;
    bool menuOpenNow[5] = {st.penMenuOpen, st.eraserMenuOpen, st.moreMenuOpen,
                           st.videoMenuOpen, st.aboutOpen};
    double now = UiNowMs();
    for (int i = 0; i < 5; ++i) {
        if (menuOpenNow[i] && !g_menuWasOpen[i]) {
            g_menuAnimStart[i] = now;
            g_menuClosing[i] = false;
        }
        if (!menuOpenNow[i] && g_menuWasOpen[i]) {
            // 记录关闭瞬间的实际偏移（浮入未播完时当前仍处于下移状态），
            // 关闭动画从该位置续接下滑到 +34，避免从 0 重新起跳造成上跳
            float from = 0.f;
            if (g_menuAnimStart[i]) {
                float el = (float)(now - g_menuAnimStart[i]);
                if (el < 420.f) {
                    float t = (std::min)(1.f, (std::max)(0.f, el / 420.f));
                    float eased = CubicBezier(t, .2f, .8f, .2f, 1.f);
                    from = 34.f * (1.f - eased);
                }
            }
            g_menuCloseFrom[i] = from;
            g_menuCloseStart[i] = now;
            g_menuClosing[i] = true;
            g_menuAnimStart[i] = 0;
        }
        if (!menuOpenNow[i]) g_menuAnimStart[i] = 0;
        if (g_menuClosing[i] && now - g_menuCloseStart[i] >= kMenuCloseMs)
            g_menuClosing[i] = false;
        g_menuWasOpen[i] = menuOpenNow[i];
    }

    int tbW0 = TB_PAD_X * 2 + 6 * BTN_W + 5 * TB_GAP;
    int tbH = TB_PAD_Y * 2 + BTN_H;
    int baseX = (W - tbW0) / 2;
    // 工具栏背景左右各外扩 1px；内部按钮/滑块位置保持原布局不变
    lay.toolbar = { baseX - 1, H - 14 - tbH, tbW0 + 2, tbH };

    int bx = baseX + TB_PAD_X;
    int by = lay.toolbar.y + TB_PAD_Y;
    lay.btnMouse  = { bx, by, BTN_W, BTN_H }; bx += BTN_W + TB_GAP;
    lay.btnPen    = { bx, by, BTN_W, BTN_H }; bx += BTN_W + TB_GAP;
    lay.btnEraser = { bx, by, BTN_W, BTN_H }; bx += BTN_W + TB_GAP;
    lay.btnUndo   = { bx, by, BTN_W, BTN_H }; bx += BTN_W + TB_GAP;
    lay.btnMore   = { bx, by, BTN_W, BTN_H }; bx += BTN_W + TB_GAP;
    lay.btnLottery= { bx, by, BTN_W, BTN_H };

    // 高亮胶囊：仅跟随 鼠标/笔/橡皮
    Rect active;
    if (st.tool == ToolType::Mouse) active = lay.btnMouse;
    else if (st.tool == ToolType::Eraser) active = lay.btnEraser;
    else active = lay.btnPen;
    // 高亮胶囊 80×54：比按钮略高，底边与按钮底齐平（避免视觉偏下）
    lay.highlight = { active.x - 16, active.y - 2, 80, 54 };

    // 左侧“隐藏”按钮（CSS: bottom 42px, left -20px, 80×30, radius 30；左侧 20px 出屏）
    lay.btnHide = { -20, H - 42 - 26, 80, 26 };

    // 右下角翻页导航：上一页 / 页码 / 下一页（bottom-3 right-3, gap 1）
    int navY = H - 12 - 28;
    lay.navNext = { W - 12 - 28, navY, 28, 28 };
    lay.navIndicator = { lay.navNext.x - 4 - 48, navY, 48, 28 };
    lay.navPrev = { lay.navIndicator.x - 4 - 28, navY, 28, 28 };

    auto anchorX = [&](int center, int mw) -> int {
        int x = center - mw / 2;
        if (x < 12) x = 12;
        if (x + mw > W - 12) x = W - 12 - mw;
        return x;
    };

    // ---- 画笔菜单（锚定到笔按钮上方；CSS min-width 220 / padding 20） ----
    lay.penMenuVisible = st.penMenuOpen || g_menuClosing[0];
    if (lay.penMenuVisible) {
        int mw = 220, pad = 20;
        int y = lay.toolbar.y;
        // 分区高度（对齐 .pen-menu-header / .color-section / .size-section / .grid-section）
        int headerH = 28;      // 16px 文字 + 12px 下内边距
        int headerMargin = 16; // header margin-bottom
        int colorH = 3 * 36 + 2 * 8;
        int sizeH = 10 + 36;   // 上内边距 10 + 预设行高 36
        int gridH = 10 + 40 + 8 + 40;
        int mh = pad + headerH + headerMargin + colorH + 10 + sizeH + 10 + gridH + pad;
        int center = lay.btnPen.x + lay.btnPen.w / 2;
        Rect m{ anchorX(center, mw), y - mh - 6, mw, mh };
        lay.penMenuR = m;

        // 色板 4 列，整体水平居中
        int gridW = 4 * 36 + 3 * 8;
        int gx = m.x + pad + ((mw - pad * 2) - gridW) / 2;
        int paletteY = m.y + pad + headerH + headerMargin;
        for (int i = 0; i < 12; ++i) {
            int col = i % 4, row = i / 4;
            lay.colorSwatches[i] = { gx + col * (36 + 8), paletteY + row * (36 + 8), 36, 36 };
        }
        // 粗细预设：段间距 10 + 上内边距 10
        int sizeY = paletteY + colorH + 10 + 10;
        int sizeGridW = 4 * 36 + 3 * 10;
        int sx = m.x + pad + ((mw - pad * 2) - sizeGridW) / 2;
        for (int i = 0; i < 4; ++i)
            lay.sizeBtns[i] = { sx + i * (36 + 10), sizeY, 36, 36 };
        // 开关行：段间距 10 + 上内边距 10
        int tY = sizeY + 36 + 10 + 10;
        lay.toggleBox = { m.x + pad, tY, mw - pad * 2, 40 };
        lay.toggleMulti = { m.x + pad, tY + 40 + 8, mw - pad * 2, 40 };
    }

    // ---- 橡皮菜单（锚定到橡皮按钮上方；CSS min-width 240，略加宽到 250） ----
    lay.eraserMenuVisible = st.eraserMenuOpen || g_menuClosing[1];
    if (lay.eraserMenuVisible) {
        int mw = 250, pad = 20;
        int mh = pad + 48 + pad;
        int center = lay.btnEraser.x + lay.btnEraser.w / 2;
        Rect m{ anchorX(center, mw), lay.toolbar.y - mh - 6, mw, mh };
        lay.eraserMenuR = m;
        lay.eraserTrack = { m.x + (mw - 220) / 2, m.y + pad, 220, 48 };
    }

    // ---- 更多菜单（锚定到更多按钮上方；CSS min-width 200 / padding 16） ----
    lay.moreMenuVisible = st.moreMenuOpen || g_menuClosing[2];
    if (lay.moreMenuVisible) {
        int mw = 200, pad = 16;
        int headerH = 30;       // 16px 文字(行高约20) + 10px 下内边距
        int btnW = (mw - pad * 2 - 10) / 2;
        int btnH = 64;
        int gridH = 3 * btnH + 2 * 10;
        int mh = pad + headerH + 12 + gridH + pad;
        int center = lay.btnMore.x + lay.btnMore.w / 2;
        Rect m{ anchorX(center, mw), lay.toolbar.y - mh - 6, mw, mh };
        lay.moreMenuR = m;
        int gx = m.x + pad, gy = m.y + pad + headerH + 12;
        for (int i = 0; i < 6; ++i) {
            int col = i % 2, row = i / 2;
            lay.moreMain[i] = { gx + col * (btnW + 10), gy + row * (btnH + 10), btnW, btnH };
            lay.moreShape[i] = lay.moreMain[i];
        }
    }

    // ---- 视频背景设置菜单（锚定到更多按钮上方，替代更多菜单；略窄于其他菜单） ----
    lay.videoMenuVisible = st.videoMenuOpen || g_menuClosing[3];
    if (lay.videoMenuVisible) {
        int mw = 212, pad = 16;
        int headerH = 34, toggleH = 52, statusH = 58, cameraH = 40, rotateH = 40;
        int mh = pad + headerH + 12 + toggleH + 10 + statusH + 10 + cameraH + 8 + rotateH + pad;
        int center = lay.btnMore.x + lay.btnMore.w / 2;
        Rect m{ anchorX(center, mw), lay.toolbar.y - mh - 6, mw, mh };
        lay.videoMenuR = m;
        lay.videoToggle = { m.x + pad, m.y + pad + headerH + 12, mw - pad * 2, toggleH };
        int camY = m.y + pad + headerH + 12 + toggleH + 10 + statusH + 10;
        lay.videoCamera = { m.x + pad, camY, mw - pad * 2, cameraH };
        lay.videoRotate = { m.x + pad, m.y + mh - pad - rotateH, mw - pad * 2, rotateH };
    }

    // ---- 翻页工具栏（左下/右下，CSS .page-turn-toolbar：bottom 14，左/右各 20） ----
    // 仅透明模式且宿主已检测到演示目标时显示（对齐 pageTurnMode 下发 enabled）
    bool toolbarAnimating = st.pptActive && UiToolbarAnimationActive();
    lay.pageTurnLeftVisible = st.pageTurnVisible && st.transparentMode &&
                              (!st.toolbarCollapsed || toolbarAnimating);
    lay.pageTurnRightVisible = lay.pageTurnLeftVisible;

    // ---- 工具栏收起态：底部居中“展开工具栏”按钮（CSS .expand-toolbar-btn） ----
    // 展开动画期间保留旧按钮做交叉渐隐；收起动画期间继续绘制旧工具栏。
    lay.expandToolbarVisible = st.toolbarCollapsed || toolbarAnimating;
    if (lay.expandToolbarVisible) {
        int ew = 104, eh = 20;
        lay.btnExpandToolbar = { (W - ew) / 2, H - eh, ew, eh }; // PPT 模式贴屏幕底部
    } else {
        lay.btnExpandToolbar = { 0, 0, 0, 0 };
    }
    {
        constexpr int PT_PAD_X = 12, PT_GAP = 10;
        int ptW = PT_PAD_X * 2 + 3 * BTN_W + 2 * PT_GAP;
        int ptY = H - 14 - tbH;
        lay.pageTurnLeft = { 20, ptY, ptW, tbH };
        lay.pageTurnRight = { W - 20 - ptW, ptY, ptW, tbH };
        int lx = lay.pageTurnLeft.x + PT_PAD_X;
        for (int i = 0; i < 3; ++i) {
            lay.ptBtnL[i] = { lx, ptY + TB_PAD_Y, BTN_W, BTN_H };
            lx += BTN_W + PT_GAP;
        }
        int rx = lay.pageTurnRight.x + PT_PAD_X;
        for (int i = 0; i < 3; ++i) {
            lay.ptBtnR[i] = { rx, ptY + TB_PAD_Y, BTN_W, BTN_H };
            rx += BTN_W + PT_GAP;
        }
    }

    // ---- 希沃“仅抽学号”模式：抽学号按钮放大为 64×64（CSS body.seewo-lottery #btn-lottery） ----
    // 其余按钮全部隐藏后，工具栏内仅剩该按钮并水平居中；豁免区/绘制都按同一矩形定位，
    // 保证可见按钮区与点击豁免区完全对齐。底部留 14px 工具栏外边距 + 8px 内边距。
    {
        constexpr int SW = 64, SH = 64;
        int cx = W / 2;
        // 可见按钮距屏幕底部 21px（与 CSS 工具栏底边距 + 内边距实测对齐），豁免区同矩形
        int cy = H - 21 - SH;
        lay.seewoLotteryBtn = { cx - SW / 2, cy, SW, SH };
    }

    // ---- 关于弹窗（居中白底模态，复刻 .about-dialog） ----
    lay.aboutVisible = st.aboutOpen || g_menuClosing[4];
    if (lay.aboutVisible) {
        if (st.aboutRemoteOpen) {
            // hotspot_collaboration_popup_updated.html：.modal 的桌面端尺寸
            int w = (std::min)(1576, (std::max)(900, (int)std::lround(W * 0.912)));
            int h = (std::min)(680, (std::max)(570, (int)std::lround(H * 0.788)));
            int x = (W - w) / 2, y = (H - h) / 2;
            lay.aboutR = { x, y, w, h };
            const int leftX = x + 82;
            const int leftW = w - 597; // 栅格左列扣除 50px padding-right
            lay.aboutBtns[0] = { leftX, y + 573, 220, 72 };
            lay.aboutBtns[1] = { leftX + 246, y + 573, 350, 72 };
            lay.aboutBtns[2] = { leftX + leftW - 79, y + 484, 62, 62 };
            lay.aboutBtns[4] = { x + w - 95, y + 35, 52, 52 };
        } else {
            int w = W, h = 230;
            int x = 0, y = (H - h) / 2;
            lay.aboutR = { x, y, w, h };
            const int bw = 124, gap = 8, by = y + h - 58;
            int bx = x + 44;
            for (int i = 0; i < 5; ++i) {
                lay.aboutBtns[i] = { bx, by, bw, 34 };
                bx += bw + gap;
            }
        }
    }

    // ---- 抽学号全屏覆盖层 ----
    lay.lotteryVisible = st.lotteryOpen;
    lay.lotteryR = { 0, 0, W, H };

    // ---- 计时器全屏覆盖层 ----
    lay.timerVisible = st.timerOpen;
    lay.timerModalVisible = st.timerOpen && st.timerModalOpen;
    if (lay.timerVisible) {
        lay.timerR = { 0, 0, W, H };
        // 底部按钮行：退出按钮在主按钮左侧
        const int btnH = 56, mainW = 176, exitW = 132, gap = 18;
        int rowW = exitW + gap + mainW;
        int rowX = (W - rowW) / 2;
        int rowY = (int)(H * 0.72f);
        lay.timerExitBtn = { rowX, rowY, exitW, btnH };
        lay.timerMainBtn = { rowX + exitW + gap, rowY, mainW, btnH };

        if (lay.timerModalVisible) {
            int mw = 460, mh = 300;
            int mx = (W - mw) / 2, my = (H - mh) / 2;
            lay.timerModalR = { mx, my, mw, mh };
            // 数值行：[▲▼] 分钟 : 秒 [▲▼]
            const int boxW = 90, boxH = 70, colW = 36, colGap = 8;
            int boxY = my + 108;
            int groupMinW = colW + colGap + boxW;
            int groupSecW = boxW + colGap + colW;
            int sepW = 40;
            int rowTotal = groupMinW + sepW + groupSecW;
            int rx = mx + (mw - rowTotal) / 2;
            lay.timerMinBox = { rx + colW + colGap, boxY, boxW, boxH };
            lay.timerMinUp = { rx, boxY, colW, (boxH - colGap) / 2 };
            lay.timerMinDown = { rx, boxY + (boxH + colGap) / 2, colW, (boxH - colGap) / 2 };
            int secX = rx + groupMinW + sepW;
            lay.timerSecBox = { secX, boxY, boxW, boxH };
            lay.timerSecUp = { secX + boxW + colGap, boxY, colW, (boxH - colGap) / 2 };
            lay.timerSecDown = { secX + boxW + colGap, boxY + (boxH + colGap) / 2, colW, (boxH - colGap) / 2 };
            // 底部按钮：取消（左）/ 开始（右）
            int bw = 150, bh = 44, bgap = 20;
            int bx = mx + (mw - 2 * bw - bgap) / 2;
            int by = my + mh - 30 - bh;
            lay.timerModalCancel = { bx, by, bw, bh };
            lay.timerModalStart = { bx + bw + bgap, by, bw, bh };
        }

        // 快捷选值面板（层级高于设置弹窗）
        lay.timerPickerVisible = st.timerOpen && st.timerPickerOpen;
        lay.timerPickerBtns.clear();
        lay.timerPickerValues.clear();
        if (lay.timerPickerVisible) {
            static const int kMinOpts[] = {
                1,2,3,4,5,6,7,8,9,10,12,15,18,20,30,40,60,90,120,150
            };
            std::vector<int> opts;
            if (st.timerPickerTarget == 0) {
                opts.assign(std::begin(kMinOpts), std::end(kMinOpts));
            } else {
                for (int i = 0; i <= 60; ++i) opts.push_back(i);
            }
            const int cols = 7, pad = 24, gap = 10, btnH = 52, titleH = 34, titleGap = 16;
            int panelW = 440;
            int rows = ((int)opts.size() + cols - 1) / cols;
            int panelH = pad * 2 + titleH + titleGap + rows * btnH + (rows - 1) * gap;
            int px = (W - panelW) / 2, py = (H - panelH) / 2;
            lay.timerPickerR = { px, py, panelW, panelH };
            int btnW = (panelW - pad * 2 - (cols - 1) * gap) / cols;
            int gy = py + pad + titleH + titleGap;
            for (size_t i = 0; i < opts.size(); ++i) {
                int col = (int)i % cols, row = (int)i / cols;
                lay.timerPickerBtns.push_back(
                    { px + pad + col * (btnW + gap), gy + row * (btnH + gap), btnW, btnH });
                lay.timerPickerValues.push_back(opts[i]);
            }
        }
    }

    // ---- 视频模式：相机工具条（退出/拍照/相册，紧贴主工具栏左侧，同高同样式） ----
    lay.camToolbarVisible = st.videoActive;
    if (lay.camToolbarVisible) {
        constexpr int CAM_PAD_X = 12, CAM_GAP = 10;
        int padY = TB_PAD_Y;
        int w = CAM_PAD_X * 2 + 3 * BTN_W + 2 * CAM_GAP;
        int h = tbH;
        int x = lay.toolbar.x - 10 - w;
        if (x < 12) x = 12;
        int y = lay.toolbar.y;
        lay.camToolbar = { x, y, w, h };
        int bx2 = x + CAM_PAD_X;
        for (int i = 0; i < 3; ++i) {
            lay.camBtn[i] = { bx2, y + padY, BTN_W, BTN_H };
            bx2 += BTN_W + CAM_GAP;
        }
    }

    // ---- 视频模式确认弹窗（1920×1080 图片居中缩小，坐标按图片实际区域等比映射） ----
    lay.exitConfirmVisible = st.exitVideoConfirmOpen || st.albumClearConfirmOpen;
    if (lay.exitConfirmVisible) {
        const float fitScale = std::min(W / 1920.f, H / 1080.f) * 0.78f;
        int pw = (int)std::lround(1920.f * fitScale);
        int ph = (int)std::lround(1080.f * fitScale);
        lay.exitConfirmR = { (W - pw) / 2, (H - ph) / 2, pw, ph };
        auto popupRect = [&lay](int x, int y, int right, int bottom) {
            const Rect& m = lay.exitConfirmR;
            float sx = m.w / 1920.f, sy = m.h / 1080.f;
            return Rect{ (int)std::lround(m.x + x * sx), (int)std::lround(m.y + y * sy),
                         (int)std::lround((right - x) * sx), (int)std::lround((bottom - y) * sy) };
        };
        lay.exitConfirmClose = popupRect(1315, 359, 1408, 409);
        lay.exitConfirmCancel = popupRect(939, 643, 1150, 693);
        lay.exitConfirmOk = popupRect(1162, 643, 1380, 693);
    }

    // ---- 相册面板（严格对齐参考图：灰底、黄色强调、时间上置、选中态渐变框） ----
    lay.albumPanelVisible = st.videoActive && st.albumOpen;
    lay.albumItems.clear();
    lay.albumThumbs.clear();
    if (lay.albumPanelVisible) {
        int pw = (std::min)(330, W * 85 / 100);
        int px = W - pw;
        lay.albumPanel = { px, 0, pw, H };
        const int headerH = 70;
        const int bottomH = 64;
        lay.albumHeader = { px, 0, pw, headerH };
        lay.albumCloseBtn = { px + pw - 48, 14, 36, 40 };
        int listY = headerH;
        int listH = H - headerH - bottomH;
        (void)listH;
        int pad = 42;
        int btnW = (pw - pad * 2) / 2;
        lay.albumClearBtn = { px + 38, H - bottomH + 10, btnW, 44 };
        lay.albumReturnBtn = { px + pw - 38 - btnW, H - bottomH + 10, btnW, 44 };

        // 选中容器右侧贴屏幕边缘并取消右圆角；内部预览图恢复带右边距的圆角样式。
        int normalW = pw - 20;
        int normalThumbW = normalW - 12;
        int normalThumbH = normalThumbW * 9 / 16;
        int activeThumbW = pw - 43;
        int activeThumbH = activeThumbW * 9 / 16;
        int itemH = (std::max)(32 + normalThumbH + 20, 16 + activeThumbH + 34);
        int stride = itemH + 10; // 与 ClampAlbumScroll 的步长公式保持一致
        float y = (float)(listY + 8) - st.albumScroll;
        lay.albumItems.reserve((size_t)st.albumCount);
        lay.albumThumbs.reserve((size_t)st.albumCount);
        for (int i = 0; i < st.albumCount; ++i) {
            bool active = st.albumViewIndex == i;
            Rect item = active ? Rect{ px - 20, (int)std::lround(y), pw + 20, itemH }
                               : Rect{ px + 10, (int)std::lround(y), normalW, itemH };
            Rect thumb = active ? Rect{ item.x + 44, item.y + 16, activeThumbW, activeThumbH }
                                : Rect{ item.x + 6, item.y + 32, normalThumbW, normalThumbH };
            lay.albumItems.push_back(item);
            lay.albumThumbs.push_back(thumb);
            y += stride;
        }
    }
}

// ---------- 命中测试 ----------

HitResult HitTest(const UiLayout& lay, const BoardState& st, int px, int py)
{
    HitResult h;
    bool controlsHidden = st.transparentMode || st.videoActive;

    // 抽学号覆盖层置顶，吞掉全部点击（由窗口过程判断关闭）
    if (lay.lotteryVisible && lay.lotteryR.Contains(px, py)) return h;

    // 计时器覆盖层置顶，吞掉全部点击
    if (lay.timerVisible) {
        // 快捷选值面板层级最高
        if (lay.timerPickerVisible) {
            for (size_t i = 0; i < lay.timerPickerBtns.size(); ++i) {
                if (lay.timerPickerBtns[i].Contains(px, py)) {
                    h.action = UiAction::TimerPickerPick;
                    h.param = lay.timerPickerValues[i];
                    return h;
                }
            }
            if (!lay.timerPickerR.Contains(px, py)) h.action = UiAction::TimerPickerClose;
            return h;
        }
        if (lay.timerModalVisible) {
            if (lay.timerModalStart.Contains(px, py)) { h.action = UiAction::TimerModalStart; return h; }
            if (lay.timerModalCancel.Contains(px, py)) { h.action = UiAction::TimerModalCancel; return h; }
            if (lay.timerMinUp.Contains(px, py)) { h.action = UiAction::TimerMinUp; return h; }
            if (lay.timerMinDown.Contains(px, py)) { h.action = UiAction::TimerMinDown; return h; }
            if (lay.timerSecUp.Contains(px, py)) { h.action = UiAction::TimerSecUp; return h; }
            if (lay.timerSecDown.Contains(px, py)) { h.action = UiAction::TimerSecDown; return h; }
            if (lay.timerMinBox.Contains(px, py)) { h.action = UiAction::TimerPickerOpen; h.param = 0; return h; }
            if (lay.timerSecBox.Contains(px, py)) { h.action = UiAction::TimerPickerOpen; h.param = 1; return h; }
            if (!lay.timerModalR.Contains(px, py)) h.action = UiAction::TimerModalCancel; // 点遮罩关闭
            return h;
        }
        if (lay.timerExitBtn.Contains(px, py)) { h.action = UiAction::TimerExit; return h; }
        if (lay.timerMainBtn.Contains(px, py)) { h.action = UiAction::TimerMain; return h; }
        return h;
    }

    // 希沃“仅抽学号”模式：除抽学号按钮外全部隐藏且不响应（CSS body.seewo-lottery）
    if (st.seewoLottery) {
        if (lay.seewoLotteryBtn.Contains(px, py)) { h.action = UiAction::Lottery; return h; }
        return h;
    }

    // 工具栏收起态：仅底部中间“展开工具栏”按钮响应，其余区域不拦截（交由穿透）
    if (st.toolbarCollapsed) {
        if (lay.expandToolbarVisible && lay.btnExpandToolbar.Contains(px, py))
            h.action = UiAction::ToolbarExpand;
        return h;
    }

    // 翻页工具栏（左下/右下）：退出 / 向左 / 向右
    if (lay.pageTurnLeftVisible) {
        if (lay.ptBtnL[0].Contains(px, py) || lay.ptBtnR[2].Contains(px, py)) {
            h.action = UiAction::PageTurnExit; return h;
        }
        if (lay.ptBtnL[1].Contains(px, py) || lay.ptBtnR[0].Contains(px, py)) {
            h.action = UiAction::PageTurnPrev; return h;
        }
        if (lay.ptBtnL[2].Contains(px, py) || lay.ptBtnR[1].Contains(px, py)) {
            h.action = UiAction::PageTurnNext; return h;
        }
        if (lay.pageTurnLeft.Contains(px, py) || lay.pageTurnRight.Contains(px, py)) return h;
    }

    // 视频模式确认弹窗：模态，优先吞掉全部点击
    if (lay.exitConfirmVisible) {
        bool clearAlbum = st.albumClearConfirmOpen;
        UiAction ok = clearAlbum ? UiAction::AlbumClearOk : UiAction::ExitVideoOk;
        UiAction cancel = clearAlbum ? UiAction::AlbumClearCancel : UiAction::ExitVideoCancel;
        if (lay.exitConfirmOk.Contains(px, py)) { h.action = ok; return h; }
        if (lay.exitConfirmCancel.Contains(px, py) || lay.exitConfirmClose.Contains(px, py)) {
            h.action = cancel; return h;
        }
        return h;
    }

    // 相册面板：选中框向左凸出 20px，同样纳入命中区域
    if (lay.albumPanelVisible && px >= lay.albumPanel.x - 20 &&
        px < lay.albumPanel.x + lay.albumPanel.w && lay.albumPanel.Contains(lay.albumPanel.x, py)) {
        if (lay.albumCloseBtn.Contains(px, py)) { h.action = UiAction::VideoAlbum; return h; }
        if (lay.albumClearBtn.Contains(px, py)) { h.action = UiAction::AlbumClear; return h; }
        if (lay.albumReturnBtn.Contains(px, py)) { h.action = UiAction::AlbumReturn; return h; }
        for (int i = 0; i < (int)lay.albumItems.size(); ++i)
            if (lay.albumItems[i].Contains(px, py)) { h.action = UiAction::AlbumViewPhoto; h.param = i; return h; }
        return h;
    }

    // 相机工具条（视频模式）
    if (lay.camToolbarVisible) {
        if (lay.camBtn[0].Contains(px, py)) { h.action = UiAction::CamExitVideo; return h; }
        if (lay.camBtn[1].Contains(px, py)) { h.action = UiAction::VideoCapture; return h; }
        if (lay.camBtn[2].Contains(px, py)) { h.action = UiAction::VideoAlbum; return h; }
        if (lay.camToolbar.Contains(px, py)) return h;
    }

    if (lay.penMenuVisible) {
        for (int i = 0; i < 12; ++i)
            if (lay.colorSwatches[i].Contains(px, py)) { h.action = UiAction::PenColor; h.param = i; return h; }
        for (int i = 0; i < 4; ++i)
            if (lay.sizeBtns[i].Contains(px, py)) { h.action = UiAction::PenSize; h.param = i; return h; }
        if (lay.toggleBox.Contains(px, py)) { h.action = UiAction::ToggleBox; return h; }
        if (lay.toggleMulti.Contains(px, py)) { h.action = UiAction::ToggleMulti; return h; }
        if (lay.penMenuR.Contains(px, py)) return h; // 菜单空白处吞掉点击
    }

    if (lay.eraserMenuVisible) {
        if (lay.eraserTrack.Contains(px, py)) { h.action = UiAction::EraserTrack; return h; }
        if (lay.eraserMenuR.Contains(px, py)) return h;
    }

    if (lay.moreMenuVisible) {
        const auto& grid = g_shapeSubmenu ? lay.moreShape : lay.moreMain;
        UiAction shapeActs[6] = { UiAction::ShapeCircle, UiAction::ShapeLine, UiAction::ShapeDashed,
                                  UiAction::ShapeCoord, UiAction::ShapeBack, UiAction::ShapeQuadrant };
        UiAction mainActs[6] = { UiAction::MoreShape, UiAction::MoreFunction, UiAction::MoreTimer,
                                 UiAction::MoreTransparent, UiAction::MoreVideo, UiAction::MoreAbout };
        for (int i = 0; i < 6; ++i) {
            if (grid[i].Contains(px, py)) {
                h.action = g_shapeSubmenu ? shapeActs[i] : mainActs[i];
                return h;
            }
        }
        if (lay.moreMenuR.Contains(px, py)) return h;
    }

    if (lay.videoMenuVisible) {
        if (lay.videoToggle.Contains(px, py)) { h.action = UiAction::VideoToggle; return h; }
        if (lay.videoCamera.Contains(px, py)) { h.action = UiAction::VideoNextCamera; return h; }
        if (lay.videoRotate.Contains(px, py)) { h.action = UiAction::VideoRotate; return h; }
        if (lay.videoMenuR.Contains(px, py)) return h;
    }

    if (lay.aboutVisible) {
        float remoteHitX = (float)px, remoteHitY = (float)py;
        if (st.aboutRemoteOpen) {
            // 绘制时整体缩放，命中测试需把屏幕坐标反算回设计坐标。
            const Rect& rm = lay.aboutR;
            const float cx = rm.x + rm.w / 2.f, cy = rm.y + rm.h / 2.f;
            remoteHitX = cx + ((float)px - cx) / kRemoteDialogScale;
            remoteHitY = cy + ((float)py - cy) / kRemoteDialogScale;
            int hx = (int)std::lround(remoteHitX), hy = (int)std::lround(remoteHitY);
            if (lay.aboutBtns[0].Contains(hx, hy)) { h.action = UiAction::AboutRemoteBack; return h; }
            if (lay.aboutBtns[1].Contains(hx, hy)) { h.action = UiAction::AboutRemoteToggle; return h; }
            if (lay.aboutBtns[2].Contains(hx, hy)) { h.action = UiAction::AboutRemoteCopy; return h; }
            if (lay.aboutBtns[4].Contains(hx, hy)) { h.action = UiAction::AboutOk; return h; }
        } else {
            UiAction aboutActs[5] = { UiAction::AboutUpdateLog, UiAction::AboutRemote,
                                     UiAction::AboutReset, UiAction::AboutRestart, UiAction::AboutOk };
            for (int i = 0; i < 5; ++i) {
                if (lay.aboutBtns[i].Contains(px, py)) { h.action = aboutActs[i]; return h; }
            }
        }
        if (lay.aboutR.Contains((int)std::lround(remoteHitX), (int)std::lround(remoteHitY))) return h;
    }

    if (!controlsHidden) {
        if (lay.btnHide.Contains(px, py)) { h.action = UiAction::ToolHide; return h; }
        if (ContainsPad(lay.navPrev, px, py, NAV_HIT_PAD)) { h.action = UiAction::PagePrev; return h; }
        if (ContainsPad(lay.navNext, px, py, NAV_HIT_PAD)) { h.action = UiAction::PageNext; return h; }
    }

    if (lay.btnMouse.Contains(px, py)) h.action = UiAction::ToolMouse;
    else if (lay.btnPen.Contains(px, py)) h.action = UiAction::ToolPen;
    else if (lay.btnEraser.Contains(px, py)) h.action = UiAction::ToolEraser;
    else if (lay.btnUndo.Contains(px, py)) h.action = UiAction::Undo;
    else if (lay.btnMore.Contains(px, py)) h.action = UiAction::More;
    else if (lay.btnLottery.Contains(px, py)) h.action = UiAction::Lottery;
    return h;
}

// ---------- 图标/字形绘制 ----------

static void DrawIcon(ID2D1DeviceContext* ctx, ID2D1Bitmap* bmp, const Rect& btn)
{
    if (!bmp) return;
    float ix = btn.x + (btn.w - ICON_SIZE) / 2.f;
    float iy = btn.y + (btn.h - ICON_SIZE) / 2.f;
    // 图标为加载时一次性预缩放的 1:1 位图，直接贴图，无逐帧重采样
    ctx->DrawBitmap(bmp, D2D1::RectF(ix, iy, ix + ICON_SIZE, iy + ICON_SIZE),
                    1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
}

// 24×24 矢量字形（白色描边），坐标对齐 01.html 中 more-menu 的 SVG viewBox(0 0 24 24)
static void DrawGlyph(ID2D1DeviceContext* ctx, GraphicsResources* res, UiAction act,
                      int cx, int cy, ColorU color = kWhite)
{
    auto* brush = res->SolidBrush(color);
    if (!brush) return;
    auto* style = res->StrokeStyle(false);
    // SVG 坐标 -> 客户坐标
    auto X = [&](float sx) { return (float)cx - 12.f + sx; };
    auto Y = [&](float sy) { return (float)cy - 12.f + sy; };
    auto line = [&](float x1, float y1, float x2, float y2) {
        ctx->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), brush, 2.f, style);
    };
    auto ellipse = [&](float x, float y, float w, float h) {
        ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x + w / 2, y + h / 2), w / 2, h / 2),
                         brush, 2.f, style);
    };

    switch (act) {
    case UiAction::MoreShape:
        // circle cx12 cy12 r7 + line (4,20)-(20,4)
        ellipse(X(5), Y(5), 14.f, 14.f);
        line(X(4), Y(20), X(20), Y(4));
        break;
    case UiAction::ShapeCircle:
        ellipse(X(3), Y(3), 18.f, 18.f);
        break;
    case UiAction::ShapeLine:
        line(X(5), Y(19), X(19), Y(5));
        break;
    case UiAction::ShapeDashed:
        ctx->DrawLine(D2D1::Point2F(X(5), Y(19)), D2D1::Point2F(X(19), Y(5)),
                      brush, 2.f, res->StrokeStyle(true));
        break;
    case UiAction::ShapeCoord:
        line(X(12), Y(3), X(12), Y(21));
        line(X(3), Y(12), X(21), Y(12));
        break;
    case UiAction::ShapeQuadrant:
        // 竖轴 + 上端箭头 + 横轴 + 右端箭头
        line(X(7), Y(21), X(7), Y(6));
        line(X(3.5f), Y(9.5f), X(7), Y(6));
        line(X(7), Y(6), X(10.5f), Y(9.5f));
        line(X(7), Y(21), X(20), Y(21));
        line(X(16.5f), Y(18), X(20), Y(21));
        line(X(20), Y(21), X(16.5f), Y(21));
        break;
    case UiAction::ShapeBack:
        // polyline (15,18)(9,12)(15,6)
        line(X(15), Y(18), X(9), Y(12));
        line(X(9), Y(12), X(15), Y(6));
        break;
    case UiAction::MoreFunction:
        DrawText(ctx, res, L"f(x)", { cx - 15, cy - 10, 30, 20 }, 15.f, color);
        break;
    case UiAction::MoreTimer:
        // circle r9 + M12 7v5l3 2
        ellipse(X(3), Y(3), 18.f, 18.f);
        line(X(12), Y(7), X(12), Y(12));
        line(X(12), Y(12), X(15), Y(14));
        break;
    case UiAction::MoreTransparent: {
        // 太阳：中心 r4 + 8 条光芒
        ellipse(X(8), Y(8), 8.f, 8.f);
        line(X(12), Y(3), X(12), Y(4));
        line(X(12), Y(20), X(12), Y(21));
        line(X(4), Y(12), X(3), Y(12));
        line(X(20), Y(12), X(21), Y(12));
        line(X(17.364f), Y(5.636f), X(16.657f), Y(6.343f));
        line(X(6.343f), Y(17.657f), X(5.636f), Y(18.364f));
        line(X(6.343f), Y(6.343f), X(5.636f), Y(5.636f));
        line(X(17.364f), Y(18.364f), X(16.657f), Y(17.657f));
        break;
    }
    case UiAction::MoreVideo: {
        // rect x1 y5 w15 h14 rx2 + polygon (23,7)(16,12)(23,17)
        ctx->DrawRectangle(D2D1::RectF(X(1), Y(5), X(16), Y(19)), brush, 2.f, style);
        ComPtr<ID2D1PathGeometry> tri;
        if (SUCCEEDED(res->D2DFactory()->CreatePathGeometry(&tri))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(tri->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(X(23), Y(7)), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(D2D1::Point2F(X(16), Y(12)));
                sink->AddLine(D2D1::Point2F(X(23), Y(17)));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                ctx->DrawGeometry(tri.Get(), brush, 2.f, style);
            }
        }
        break;
    }
    case UiAction::MoreAbout: {
        // circle r10 + M12 11v5 + 圆点 (12,7.5)
        ellipse(X(2), Y(2), 20.f, 20.f);
        line(X(12), Y(11), X(12), Y(16));
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(X(12), Y(7.5f)), 1.f, 1.f), brush);
        break;
    }
    default: break;
    }
}

static const wchar_t* kMainLabels[6] = { L"图形", L"函数", L"计时器", L"透明模式", L"视频背景", L"关于" };
// 原版图形子菜单顺序：圆形 / 直线 / 虚线 / 坐标系 / 返回 / 非负象限
static const wchar_t* kShapeLabels[6] = { L"圆形", L"直线", L"虚线", L"坐标系", L"返回", L"非负象限" };

// ---------- 绘制 ----------

static void DrawSwitch(ID2D1DeviceContext* ctx, GraphicsResources* res, const Rect& r,
                       bool on, const ColorU& accent, float alpha = 1.f,
                       const ColorU& knob = kWhite)
{
    FillRound(ctx, res, r, 12, MulAlphaU(on ? accent : ColorU(30, 0, 0, 0), alpha));
    Rect knobRect{ on ? r.x + r.w - 22 : r.x + 2, r.y + 2, 20, 20 };
    if (auto* kb = res->SolidBrush(MulAlphaU(knob, alpha)))
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobRect.x + 10.f, knobRect.y + 10.f), 10.f, 10.f), kb);
}

// 选中滑块（普通模式）：与工具栏同一玻璃底，无外投影、无描边（CSS .tool-highlight）
static void DrawHighlightGlass(ID2D1DeviceContext* ctx, GraphicsResources* res,
                               const Rect& r, float radius)
{
    FillRound(ctx, res, r, radius, ColorU(24, 255, 255, 255));
    // 与面板一致的上下对称边缘高光（CSS inset 0 ±1px 2px）
    DrawEdgeHighlights(ctx, res, r, radius, 0.6f);
}

static void DrawToolbar(ID2D1DeviceContext* ctx, GraphicsResources* res,
                        const UiLayout& lay, const BoardState& st,
                        ID2D1Bitmap* const icons[6], ID2D1Bitmap* const iconsDark[6])
{
    // 视频模式使用相册同款黄灰体系；透明 PPT 模式保留蓝白浅色工具栏。
    bool video = st.videoActive;
    bool light = st.transparentMode || video;
    if (video) {
        res->DrawSoftShadow(ctx, ToRectF(lay.toolbar), (float)TB_RADIUS, 8.f, 15.f,
                            ColorU(64, 0, 0, 0), 1.0f);
        FillRound(ctx, res, lay.toolbar, TB_RADIUS, kVideoBarFill);
        StrokeRound(ctx, res, lay.toolbar, TB_RADIUS, kVideoBarBorder, 2.f);
    } else if (light) {
        res->DrawSoftShadow(ctx, ToRectF(lay.toolbar), (float)TB_RADIUS, 8.f, 15.f,
                            ColorU(64, 0, 0, 0), 1.0f);
        FillRound(ctx, res, lay.toolbar, TB_RADIUS, kTransBarFill);
        StrokeRound(ctx, res, lay.toolbar, TB_RADIUS, kTransBarBorder, 2.f);
    } else {
        DrawGlassPanel(ctx, res, lay.toolbar, TB_RADIUS, kGlassWhite8);
    }

    // 高亮胶囊：视频模式使用相册黄；透明模式使用蓝色胶囊。
    if (video) {
        FillRound(ctx, res, lay.highlight, TB_RADIUS, kVideoYellow);
        StrokeRound(ctx, res, lay.highlight, TB_RADIUS, kVideoYellowBorder, 1.6f);
    } else if (light) {
        FillRound(ctx, res, lay.highlight, TB_RADIUS, kHighlightBlue);
        StrokeRound(ctx, res, lay.highlight, TB_RADIUS, kHighlightBlueBorder, 1.8f);
    } else {
        DrawHighlightGlass(ctx, res, lay.highlight, TB_RADIUS);
    }

    int activeIdx = st.tool == ToolType::Mouse ? 0 : st.tool == ToolType::Eraser ? 2 : 1;
    Rect btns[6] = { lay.btnMouse, lay.btnPen, lay.btnEraser, lay.btnUndo, lay.btnMore, lay.btnLottery };
    for (int i = 0; i < 6; ++i) {
        ID2D1Bitmap* bmp = icons[i];
        // 视频模式黄底滑块上所有图标统一使用深色反色副本，包括当前选中工具；
        // 透明 PPT 模式仅未选中图标反色，选中图标保留原色。
        if (video) {
            if (iconsDark && iconsDark[i]) bmp = iconsDark[i];
        } else if (light && iconsDark && iconsDark[i] && i != activeIdx) {
            bmp = iconsDark[i];
        }
        DrawIcon(ctx, bmp, btns[i]);
    }
}

static ColorU MenuFill(const BoardState& st)
{
    if (st.videoActive) return kVideoBarFill;
    return st.transparentMode ? kMenuFillDark : kMenuFill;
}

static void DrawMenuPanel(ID2D1DeviceContext* ctx, GraphicsResources* res,
                          const Rect& r, float radius, const BoardState& st, float alpha)
{
    if (st.videoActive) {
        FillRound(ctx, res, r, radius, MulAlphaU(kVideoBarFill, alpha));
        StrokeRound(ctx, res, r, radius, MulAlphaU(kVideoBarBorder, alpha), 1.f);
        return;
    }
    DrawGlassPanel(ctx, res, r, radius, MenuFill(st), false, alpha);
}

// 面板正文色：普通玻璃模式白色；透明模式蓝色；视频模式相册灰 #6a6a6a
static ColorU MenuText(const BoardState& st)
{
    if (st.videoActive) return kVideoText;
    return st.transparentMode ? kHighlightBlueBorder : kWhite;
}

// 分隔线：普通模式半透明白；透明模式浅灰；视频模式 #b3b3b3
static ColorU MenuDivider(const BoardState& st)
{
    if (st.videoActive) return kVideoBarBorder;
    return st.transparentMode ? ColorU(31, 0, 0, 0)
                              : ColorU(38, 255, 255, 255);
}

// 强调色：普通模式粉色；透明模式蓝色；视频模式相册黄 #fdf555
static ColorU MenuAccent(const BoardState& st)
{
    if (st.videoActive) return kVideoYellow;
    return st.transparentMode ? kHighlightBlue : kPink;
}
static ColorU MenuAccentBorder(const BoardState& st)
{
    if (st.videoActive) return kVideoText;
    return st.transparentMode ? kHighlightBlueBorder : kPink;
}

// 菜单内次级按钮底：普通模式半透明白；透明模式浅灰黑；视频模式 #e8e8e8
static ColorU MenuBtnFill(const BoardState& st)
{
    if (st.videoActive) return kVideoSoftFill;
    return st.transparentMode ? ColorU(28, 0, 0, 0) : kBtnFill;
}

static void DrawPenMenu(ID2D1DeviceContext* ctx, GraphicsResources* res,
                        const UiLayout& lay, const BoardState& st)
{
    auto oldTransform = BeginMenuFloatIn(ctx, 0);
    Rect m = lay.penMenuR;
    float ma = UiMenuAnimAlpha(0);
    DrawMenuPanel(ctx, res, m, TB_RADIUS, st, ma);

    const int pad = 20;
    ColorU menuText = MulAlphaU(MenuText(st), ma);
    ColorU divider = MulAlphaU(MenuDivider(st), ma);
    ColorU accent = MulAlphaU(MenuAccent(st), ma);
    ColorU accentBorder = MulAlphaU(MenuAccentBorder(st), ma);
    ColorU btnFill = MulAlphaU(MenuBtnFill(st), ma);
    // 标题（.pen-menu-header）：居中 16px，底部 1px 分隔线
    DrawText(ctx, res, L"画笔设置", { m.x, m.y + pad, m.w, 28 }, 16.f, menuText);
    if (auto* hb = res->SolidBrush(divider))
        ctx->DrawLine(D2D1::Point2F((float)(m.x + pad), (float)(m.y + pad + 28)),
                      D2D1::Point2F((float)(m.x + m.w - pad), (float)(m.y + pad + 28)), hb, 1.f);

    // 色板（.color-swatch：border-radius 6px）
    for (int i = 0; i < 12; ++i) {
        Rect r = lay.colorSwatches[i];
        bool active = kColors[i].color.Packed() == st.currentColor.Packed();
        if (active) {
            // 选中外发光（强调色 50% 透明度），圆角
            FillRound(ctx, res, { r.x - 2, r.y - 2, r.w + 4, r.h + 4 }, 8,
                      ColorU((unsigned char)(128 * ma), accent.r, accent.g, accent.b));
        }
        FillRound(ctx, res, r, 6, MulAlphaU(kColors[i].color, ma));
        if (active) {
            StrokeRound(ctx, res, r, 6, MulAlphaU(accentBorder, ma), 2.f);
            DrawText(ctx, res, L"✓", r, 16.f, MulAlphaU(accentBorder, ma));
        }
    }

    // 粗细预设（.size-section：顶部 1px 分隔线）
    if (auto* sb = res->SolidBrush(divider)) {
        ctx->DrawLine(D2D1::Point2F((float)(m.x + pad), (float)(lay.sizeBtns[0].y - 10)),
                      D2D1::Point2F((float)(m.x + m.w - pad), (float)(lay.sizeBtns[0].y - 10)), sb, 1.f);
        ctx->DrawLine(D2D1::Point2F((float)(m.x + pad), (float)(lay.toggleBox.y - 10)),
                      D2D1::Point2F((float)(m.x + m.w - pad), (float)(lay.toggleBox.y - 10)), sb, 1.f);
    }
    for (int i = 0; i < 4; ++i) {
        Rect r = lay.sizeBtns[i];
        bool active = std::abs(kSizes[i] - st.currentSize) < 0.1f;
        if (active) {
            FillRound(ctx, res, { r.x - 2, r.y - 2, r.w + 4, r.h + 4 }, 10,
                      ColorU((unsigned char)(102 * ma), accent.r, accent.g, accent.b));
        }
        FillRound(ctx, res, r, 8, active ? ColorU((unsigned char)(77 * ma), accent.r, accent.g, accent.b) : btnFill);
        if (active) StrokeRound(ctx, res, r, 8, MulAlphaU(accentBorder, ma), 2.f);
        float d = kSizeDots[i];
        if (auto* dot = res->SolidBrush(active ? MulAlphaU(kWhite, ma) : menuText))
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.x + r.w / 2.f, r.y + r.h / 2.f), d / 2, d / 2), dot);
    }

    // 开关区（.grid-section：顶部 1px 分隔线；开关行药丸底）
    auto drawToggle = [&](const Rect& row, const wchar_t* label, bool on) {
        FillRound(ctx, res, row, 12, btnFill);
        DrawText(ctx, res, label, { row.x + 12, row.y, row.w - 24 - 44, row.h },
                 13.f, menuText, DWRITE_TEXT_ALIGNMENT_LEADING);
        DrawSwitch(ctx, res, { row.x + row.w - 12 - 44, row.y + (row.h - 24) / 2, 44, 24 },
                   on, accent, ma, st.videoActive ? kVideoText : kWhite);
    };
    drawToggle(lay.toggleBox, L"鼠标框选", st.boxSelect);
    drawToggle(lay.toggleMulti, L"多指书写", st.multiFinger);

    EndMenuFloatIn(ctx, oldTransform);
}

static void DrawEraserMenu(ID2D1DeviceContext* ctx, GraphicsResources* res,
                           const UiLayout& lay, const BoardState& st)
{
    auto oldTransform = BeginMenuFloatIn(ctx, 1);
    Rect m = lay.eraserMenuR;
    float ma = UiMenuAnimAlpha(1);
    DrawMenuPanel(ctx, res, m, TB_RADIUS, st, ma);
    Rect t = lay.eraserTrack;
    ColorU menuText = MulAlphaU(MenuText(st), ma);
    ColorU accentBorder = MulAlphaU(MenuAccentBorder(st), ma);
    bool light = st.transparentMode || st.videoActive;

    // 轨道：视频模式用相册预览灰，透明模式用浅灰黑底，玻璃模式用更亮的半透明白底
    FillRound(ctx, res, { t.x, t.y + 2, t.w, t.h }, 24, ColorU((unsigned char)(8 * ma), 0, 0, 0));
    ColorU trackFill = st.videoActive ? kVideoSoftFill
                        : light ? ColorU(16, 0, 0, 0) : ColorU(30, 255, 255, 255);
    FillRound(ctx, res, t, 24, MulAlphaU(trackFill, ma));

    // 滑块位置（拖动进度由 shell 写入 state.sliderProgress）
    float maxX = (float)(t.w - 40 - 8);
    Rect k{ t.x + 4 + (int)(st.sliderProgress * maxX), t.y + 4, 40, 40 };
    if (auto* sh = res->SolidBrush(ColorU((unsigned char)(12 * ma), 0, 0, 0)))
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(k.x + k.w / 2.f, k.y + 2 + k.h / 2.f),
                                       k.w / 2.f, k.h / 2.f), sh);
    // 旋钮：更淡的白色；箭头用与翻页按钮一致的矢量 chevron
    ColorU knobColor = st.videoActive ? kVideoText : ColorU(150, 255, 255, 255);
    if (auto* kb = res->SolidBrush(MulAlphaU(knobColor, ma)))
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(k.x + k.w / 2.f, k.y + k.h / 2.f),
                                       k.w / 2.f, k.h / 2.f), kb);
    ColorU arrowC = light ? accentBorder : menuText;
    if (auto* ab = res->SolidBrush(arrowC)) {
        auto* style = res->StrokeStyle(false);
        float ax = k.x + k.w / 2.f, ay = k.y + k.h / 2.f;
        ctx->DrawLine(D2D1::Point2F(ax - 4.f, ay - 5.f), D2D1::Point2F(ax + 4.f, ay), ab, 2.f, style);
        ctx->DrawLine(D2D1::Point2F(ax + 4.f, ay), D2D1::Point2F(ax - 4.f, ay + 5.f), ab, 2.f, style);
    }

    // 标签：16px、字距 2px、左留 40px 避开旋钮
    DrawText(ctx, res, L"滑动以清空", { t.x + 40, t.y, t.w - 40, t.h }, 16.f, menuText);

    EndMenuFloatIn(ctx, oldTransform);
}

static void DrawMoreMenu(ID2D1DeviceContext* ctx, GraphicsResources* res,
                         const UiLayout& lay, const BoardState& st)
{
    auto oldTransform = BeginMenuFloatIn(ctx, 2);
    Rect m = lay.moreMenuR;
    float ma = UiMenuAnimAlpha(2);
    DrawMenuPanel(ctx, res, m, TB_RADIUS, st, ma);
    ColorU menuText = MulAlphaU(MenuText(st), ma);
    ColorU divider = MulAlphaU(MenuDivider(st), ma);
    ColorU btnFill = MulAlphaU(MenuBtnFill(st), ma);
    DrawText(ctx, res, g_shapeSubmenu ? L"图形" : L"更多功能", { m.x, m.y + 16, m.w, 20 }, 16.f, menuText);
    if (auto* hb = res->SolidBrush(divider))
        ctx->DrawLine(D2D1::Point2F((float)(m.x + 16), (float)(m.y + 16 + 20 + 10)),
                      D2D1::Point2F((float)(m.x + m.w - 16), (float)(m.y + 16 + 20 + 10)), hb, 1.f);

    const auto& grid = g_shapeSubmenu ? lay.moreShape : lay.moreMain;
    const wchar_t* labels[6];
    if (g_shapeSubmenu) {
        for (int i = 0; i < 6; ++i) labels[i] = kShapeLabels[i];
    } else {
        for (int i = 0; i < 6; ++i) labels[i] = kMainLabels[i];
        labels[3] = st.transparentMode ? L"退出透明" : L"透明模式";
    }
    UiAction acts[6] = { UiAction::MoreShape, UiAction::MoreFunction, UiAction::MoreTimer,
                         UiAction::MoreTransparent, UiAction::MoreVideo, UiAction::MoreAbout };
    UiAction shapeActs[6] = { UiAction::ShapeCircle, UiAction::ShapeLine, UiAction::ShapeDashed,
                              UiAction::ShapeCoord, UiAction::ShapeBack, UiAction::ShapeQuadrant };

    for (int i = 0; i < 6; ++i) {
        Rect r = grid[i];
        FillRound(ctx, res, r, 15, btnFill);
        int cx = r.x + r.w / 2, cy = r.y + r.h / 2 - 8;
        DrawGlyph(ctx, res, g_shapeSubmenu ? shapeActs[i] : acts[i], cx, cy, menuText);
        DrawText(ctx, res, labels[i], { r.x, r.y + r.h - 22, r.w, 18 }, 12.f, menuText);
    }

    EndMenuFloatIn(ctx, oldTransform);
}

// 左侧“隐藏”按钮
static void DrawHideButton(ID2D1DeviceContext* ctx, GraphicsResources* res, const UiLayout& lay)
{
    Rect r = lay.btnHide;
    // 提高整体透明度：更淡的半透白底与细边框
    FillRound(ctx, res, r, 30, ColorU(12, 255, 255, 255));
    StrokeRound(ctx, res, r, 30, ColorU(26, 255, 255, 255), 1.5f);

    // 左向箭头：再缩小一档（±3.0），整体右移
    if (auto* pen = res->SolidBrush(ColorU(230, 255, 255, 255))) {
        auto* style = res->StrokeStyle(false);
        float px = r.x + 29.f, cy = r.y + r.h / 2.f;
        ctx->DrawLine(D2D1::Point2F(px + 3.0f, cy - 3.0f), D2D1::Point2F(px, cy), pen, 2.f, style);
        ctx->DrawLine(D2D1::Point2F(px, cy), D2D1::Point2F(px + 3.0f, cy + 3.0f), pen, 2.f, style);
    }
    // 文字在按钮全高内垂直居中（DWrite 段落居中按行盒计算，不再人为下压）
    DrawText(ctx, res, L"隐藏", { r.x + 35, r.y, r.w - 35, r.h }, 13.f,
             ColorU(230, 255, 255, 255));
}

// 右下角翻页导航
static void DrawNav(ID2D1DeviceContext* ctx, GraphicsResources* res,
                    const UiLayout& lay, const BoardState& st,
                    ID2D1Bitmap* const navIcons[2])
{
    bool prevDisabled = st.currentPage <= 0;

    auto drawNavBtn = [&](const Rect& r, ID2D1Bitmap* icon, bool disabled) {
        // 普通模式翻页按钮：不绘制外部圆角框，仅保留箭头图标
        if (icon) {
            float ix = r.x + (r.w - 14) / 2.f, iy = r.y + (r.h - 14) / 2.f;
            float ka = disabled ? 0.15f : 0.6f;
            ctx->DrawBitmap(icon, D2D1::RectF(ix, iy, ix + 14, iy + 14), ka,
                            D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        }
    };
    drawNavBtn(lay.navPrev, navIcons[0], prevDisabled);
    drawNavBtn(lay.navNext, navIcons[1], false);

    wchar_t label[16];
    int total = std::max(1, (int)st.pages.size());
    swprintf(label, 16, L"%d/%d", st.currentPage + 1, total);
    DrawText(ctx, res, label, lay.navIndicator, 12.f, ColorU(153, 255, 255, 255));
}

// ---------- 视频背景设置菜单 ----------

static void DrawVideoMenu(ID2D1DeviceContext* ctx, GraphicsResources* res,
                          const UiLayout& lay, const BoardState& st)
{
    auto oldTransform = BeginMenuFloatIn(ctx, 3);
    Rect m = lay.videoMenuR;
    float ma = UiMenuAnimAlpha(3);
    DrawMenuPanel(ctx, res, m, TB_RADIUS, st, ma);
    ColorU menuText = MulAlphaU(MenuText(st), ma);
    ColorU divider = MulAlphaU(MenuDivider(st), ma);
    ColorU btnFill = MulAlphaU(MenuBtnFill(st), ma);
    ColorU accent = MulAlphaU(MenuAccent(st), ma);
    bool light = st.transparentMode || st.videoActive;
    bool video = st.videoActive;

    DrawText(ctx, res, L"视频背景设置", { m.x, m.y + 12, m.w, 24 }, 14.f, menuText);
    if (auto* lb = res->SolidBrush(divider))
        ctx->DrawLine(D2D1::Point2F((float)(m.x + 16), (float)(m.y + 40)),
                      D2D1::Point2F((float)(m.x + m.w - 16), (float)(m.y + 40)), lb, 1.f);

    // 展台模式开关行
    Rect t = lay.videoToggle;
    FillRound(ctx, res, t, 8, btnFill);
    int gc = t.y + t.h / 2;
    DrawGlyph(ctx, res, UiAction::MoreVideo, t.x + 28, gc, menuText);
    DrawText(ctx, res, L"展台模式", { t.x + 48, t.y, 120, t.h }, 13.f,
             menuText, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawSwitch(ctx, res, { t.x + t.w - 44 - 12, t.y + 14, 44, 24 }, st.videoActive, accent, ma,
               video ? kVideoText : kWhite);

    // 状态行
    Rect s{ m.x + 16, t.y + t.h + 10, m.w - 32, 58 };
    ColorU statusFill = video ? kVideoSoftFill
                              : light ? ColorU(28, 0, 0, 0) : ColorU(51, 0, 0, 0);
    FillRound(ctx, res, s, 6, MulAlphaU(statusFill, ma));
    std::wstring statusText = st.videoStatus.empty() ? L"摄像头已关闭" : st.videoStatus;
    Rect stBox{ s.x + 10, s.y + 6, s.w - 20, s.h - 12 };
    DrawText(ctx, res, statusText.c_str(), stBox, 12.f,
             light ? menuText : MulAlphaU(ColorU(178, 255, 255, 255), ma),
             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

    // 摄像头选择行（多摄像头时点击在设备间循环切换）
    Rect c = lay.videoCamera;
    FillRound(ctx, res, c, 8, btnFill);
    DrawText(ctx, res, L"摄像头", { c.x + 12, c.y, 90, c.h }, 13.f,
             menuText, DWRITE_TEXT_ALIGNMENT_LEADING);
    {
        int devCount = CameraCapture::DeviceCount();
        std::wstring devName;
        if (st.cameraIndex >= 0 && st.cameraIndex < devCount)
            devName = CameraCapture::DeviceName(st.cameraIndex);
        if (devName.empty())
            devName = L"摄像头 " + std::to_wstring(st.cameraIndex + 1);
        if (devCount > 1) devName += L"  ▸";
        Rect devBox{ c.x + 96, c.y, c.w - 108, c.h };
        DrawText(ctx, res, devName.c_str(), devBox, 12.f,
                 light ? menuText : MulAlphaU(ColorU(178, 255, 255, 255), ma),
                 DWRITE_TEXT_ALIGNMENT_TRAILING);
    }

    // 旋转视频按钮
    Rect r = lay.videoRotate;
    FillRound(ctx, res, r, 8, btnFill);
    ColorU rotateBorder = video ? kVideoBarBorder
                                 : light ? ColorU(51, 0, 0, 0) : ColorU(51, 255, 255, 255);
    StrokeRound(ctx, res, r, 8, MulAlphaU(rotateBorder, ma), 1.f);
    DrawText(ctx, res, L"↻", { r.x + r.w / 2 - 60, r.y, 24, r.h }, 16.f, menuText);
    DrawText(ctx, res, L"旋转视频", { r.x, r.y, r.w, r.h }, 13.f, menuText);

    EndMenuFloatIn(ctx, oldTransform);
}

// ---------- 关于弹窗 ----------

// 热点协同参考稿使用的三段线性渐变。
bool UiRemoteDialogContains(const UiLayout& lay, const BoardState& st, int px, int py)
{
    if (!st.aboutRemoteOpen) return lay.aboutR.Contains(px, py);
    const Rect& m = lay.aboutR;
    const float cx = m.x + m.w / 2.f, cy = m.y + m.h / 2.f;
    const float hx = cx + ((float)px - cx) / kRemoteDialogScale;
    const float hy = cy + ((float)py - cy) / kRemoteDialogScale;
    return m.Contains((int)std::lround(hx), (int)std::lround(hy));
}

static void FillRemoteGradient3(ID2D1DeviceContext* ctx, GraphicsResources* res,
                                const Rect& r, float radius,
                                const ColorU& c0, const ColorU& c1, const ColorU& c2,
                                D2D1_POINT_2F p0, D2D1_POINT_2F p1, float middle = .6f)
{
    D2D1_GRADIENT_STOP stops[3]{};
    stops[0] = { 0.f, ToD2D(c0) };
    stops[1] = { middle, ToD2D(c1) };
    stops[2] = { 1.f, ToD2D(c2) };
    ComPtr<ID2D1GradientStopCollection> collection;
    if (FAILED(ctx->CreateGradientStopCollection(stops, 3, D2D1_GAMMA_2_2,
                                                 D2D1_EXTEND_MODE_CLAMP, &collection))) return;
    ComPtr<ID2D1LinearGradientBrush> brush;
    if (FAILED(ctx->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1),
                                               collection.Get(), &brush))) return;
    if (auto* geo = res->RoundedRect(ToRectF(r), radius)) ctx->FillGeometry(geo, brush.Get());
}

enum class RemoteIcon { Monitor, Wifi, Lock, Link, Copy, Back, Power, Phone };

// 按参考 HTML 的 32×32 SVG 坐标绘制线性图标，统一 2.25px 圆头描边。
static void DrawRemoteIcon(ID2D1DeviceContext* ctx, GraphicsResources* res,
                           RemoteIcon icon, const Rect& r, ColorU color)
{
    auto* brush = res->SolidBrush(color);
    if (!brush) return;
    const float sx = r.w / 32.f, sy = r.h / 32.f;
    const float sw = 2.25f * (std::min)(sx, sy);
    auto P = [&](float x, float y) { return D2D1::Point2F(r.x + x * sx, r.y + y * sy); };
    auto line = [&](float x1, float y1, float x2, float y2) {
        ctx->DrawLine(P(x1, y1), P(x2, y2), brush, sw, res->StrokeStyle(false));
    };
    auto roundRect = [&](float x, float y, float w, float h, float radius) {
        D2D1_ROUNDED_RECT rr{ D2D1::RectF(r.x + x * sx, r.y + y * sy,
                                         r.x + (x + w) * sx, r.y + (y + h) * sy),
                              radius * sx, radius * sy };
        ctx->DrawRoundedRectangle(rr, brush, sw, res->StrokeStyle(false));
    };
    auto path = [&](auto&& build) {
        ComPtr<ID2D1PathGeometry> geo;
        if (FAILED(res->D2DFactory()->CreatePathGeometry(&geo))) return;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geo->Open(&sink))) return;
        build(sink.Get());
        sink->Close();
        ctx->DrawGeometry(geo.Get(), brush, sw, res->StrokeStyle(false));
    };

    switch (icon) {
    case RemoteIcon::Monitor:
        roundRect(3.5f, 5.f, 25.f, 18.f, 2.8f);
        line(10, 27, 22, 27); line(16, 23, 16, 27);
        break;
    case RemoteIcon::Wifi:
        path([&](ID2D1GeometrySink* s) {
            s->BeginFigure(P(4, 12.5f), D2D1_FIGURE_BEGIN_HOLLOW);
            s->AddArc(D2D1::ArcSegment(P(28, 12.5f), D2D1::SizeF(18 * sx, 18 * sy), 0.f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL)); s->EndFigure(D2D1_FIGURE_END_OPEN);
            s->BeginFigure(P(8.5f, 17), D2D1_FIGURE_BEGIN_HOLLOW);
            s->AddArc(D2D1::ArcSegment(P(23.5f, 17), D2D1::SizeF(11.5f * sx, 11.5f * sy), 0.f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL)); s->EndFigure(D2D1_FIGURE_END_OPEN);
            s->BeginFigure(P(13, 21.5f), D2D1_FIGURE_BEGIN_HOLLOW);
            s->AddArc(D2D1::ArcSegment(P(19, 21.5f), D2D1::SizeF(5 * sx, 5 * sy), 0.f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL)); s->EndFigure(D2D1_FIGURE_END_OPEN);
        });
        line(15, 26, 17, 26);
        break;
    case RemoteIcon::Lock:
        roundRect(5.5f, 14, 21, 14, 3);
        path([&](ID2D1GeometrySink* s) {
            s->BeginFigure(P(10, 14), D2D1_FIGURE_BEGIN_HOLLOW);
            s->AddLine(P(10, 9));
            s->AddArc(D2D1::ArcSegment(P(22, 9), D2D1::SizeF(6 * sx, 6 * sy), 0.f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            s->AddLine(P(22, 14)); s->EndFigure(D2D1_FIGURE_END_OPEN);
        });
        line(16, 19, 16, 23);
        ctx->FillEllipse(D2D1::Ellipse(P(16, 18.5f), sx, sy), brush);
        break;
    case RemoteIcon::Link:
        line(12.2f, 19.8f, 19.8f, 12.2f);
        path([&](ID2D1GeometrySink* s) {
            s->BeginFigure(P(10.4f, 21.6f), D2D1_FIGURE_BEGIN_HOLLOW);
            s->AddLine(P(8.3f, 23.7f));
            s->AddBezier(D2D1::BezierSegment(P(5.5f, 26.5f), P(2.6f, 26.5f), P(1.1f, 16.5f)));
            s->AddBezier(D2D1::BezierSegment(P(2.6f, 13.7f), P(4.4f, 10.4f), P(7.2f, 10.4f)));
            s->AddBezier(D2D1::BezierSegment(P(10.0f, 7.6f), P(11.6f, 9.2f), P(14.4f, 10.4f)));
            s->EndFigure(D2D1_FIGURE_END_OPEN);
            s->BeginFigure(P(21.6f, 10.4f), D2D1_FIGURE_BEGIN_HOLLOW);
            s->AddLine(P(23.7f, 8.3f));
            s->AddBezier(D2D1::BezierSegment(P(26.5f, 5.5f), P(29.4f, 5.5f), P(30.9f, 15.5f)));
            s->AddBezier(D2D1::BezierSegment(P(29.4f, 18.3f), P(27.6f, 21.6f), P(24.8f, 21.6f)));
            s->AddBezier(D2D1::BezierSegment(P(22.0f, 24.4f), P(20.4f, 22.8f), P(17.6f, 21.6f)));
            s->EndFigure(D2D1_FIGURE_END_OPEN);
        });
        break;
    case RemoteIcon::Copy:
        roundRect(11, 9, 16, 19, 2.5f);
        path([&](ID2D1GeometrySink* s) {
            s->BeginFigure(P(7, 23), D2D1_FIGURE_BEGIN_HOLLOW);
            s->AddLine(P(7, 5.5f));
            s->AddArc(D2D1::ArcSegment(P(9.5f, 3), D2D1::SizeF(2.5f * sx, 2.5f * sy), 0.f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            s->AddLine(P(23, 3)); s->EndFigure(D2D1_FIGURE_END_OPEN);
        });
        break;
    case RemoteIcon::Back:
        path([&](ID2D1GeometrySink* s) {
            s->BeginFigure(P(14, 7), D2D1_FIGURE_BEGIN_HOLLOW);
            s->AddLine(P(5, 16)); s->AddLine(P(14, 25)); s->EndFigure(D2D1_FIGURE_END_OPEN);
        });
        line(5.5f, 16, 27, 16);
        break;
    case RemoteIcon::Power:
        line(16, 3.5f, 16, 15.7f);
        path([&](ID2D1GeometrySink* s) {
            s->BeginFigure(P(8.2f, 7.8f), D2D1_FIGURE_BEGIN_HOLLOW);
            s->AddBezier(D2D1::BezierSegment(P(4.8f, 11.8f), P(4.9f, 20.8f), P(9.8f, 24.9f)));
            s->AddBezier(D2D1::BezierSegment(P(13.2f, 27.8f), P(18.8f, 27.8f), P(22.2f, 24.9f)));
            s->AddBezier(D2D1::BezierSegment(P(27.1f, 20.8f), P(27.2f, 11.8f), P(23.8f, 7.8f)));
            s->EndFigure(D2D1_FIGURE_END_OPEN);
        });
        break;
    case RemoteIcon::Phone:
        roundRect(6, 2.5f, 20, 31, 3.2f);
        line(12, 6.5f, 20, 6.5f); line(14, 29, 18, 29);
        break;
    }
}

static void DrawRemoteBrand(ID2D1DeviceContext* ctx, GraphicsResources* res,
                            const Rect& r, float alpha)
{
    D2D1_GRADIENT_STOP stops[2]{};
    stops[0] = { 0.f, ToD2D(MulAlphaU(ColorU(255, 255, 145, 196), alpha)) };
    stops[1] = { 1.f, ToD2D(MulAlphaU(ColorU(255, 233, 61, 145), alpha)) };
    ComPtr<ID2D1GradientStopCollection> collection;
    if (FAILED(ctx->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2,
                                                 D2D1_EXTEND_MODE_CLAMP, &collection))) return;
    ComPtr<ID2D1LinearGradientBrush> brush;
    if (FAILED(ctx->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(
        D2D1::Point2F((float)r.x, (float)r.y),
        D2D1::Point2F((float)(r.x + r.w), (float)(r.y + r.h))), collection.Get(), &brush))) return;
    auto P = [&](float x, float y) { return D2D1::Point2F(r.x + x * r.w / 72.f, r.y + y * r.h / 72.f); };
    float u = r.w / 72.f;
    ctx->FillEllipse(D2D1::Ellipse(P(27, 21), 12 * u, 12 * u), brush.Get());
    ctx->FillEllipse(D2D1::Ellipse(P(48, 24), 10 * u, 10 * u), brush.Get());
    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(res->D2DFactory()->CreatePathGeometry(&geo))) return;
    ComPtr<ID2D1GeometrySink> s;
    if (FAILED(geo->Open(&s))) return;
    s->BeginFigure(P(7, 55), D2D1_FIGURE_BEGIN_FILLED);
    s->AddBezier(D2D1::BezierSegment(P(7, 42), P(15, 33), P(27, 33)));
    s->AddBezier(D2D1::BezierSegment(P(40, 33), P(48, 42), P(48, 55)));
    s->AddBezier(D2D1::BezierSegment(P(48, 59), P(45, 62), P(41, 62)));
    s->AddLine(P(14, 62));
    s->AddBezier(D2D1::BezierSegment(P(10, 62), P(7, 59), P(7, 55)));
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->BeginFigure(P(46, 38), D2D1_FIGURE_BEGIN_FILLED);
    s->AddBezier(D2D1::BezierSegment(P(56, 38), P(63, 45), P(63, 56)));
    s->AddBezier(D2D1::BezierSegment(P(63, 60), P(61, 62), P(57, 62)));
    s->AddLine(P(49, 62));
    s->AddBezier(D2D1::BezierSegment(P(52, 58), P(53, 54), P(52, 49)));
    s->AddBezier(D2D1::BezierSegment(P(51, 44), P(49, 41), P(46, 38)));
    s->EndFigure(D2D1_FIGURE_END_CLOSED); s->Close();
    ctx->FillGeometry(geo.Get(), brush.Get());
}

static bool DrawRemoteQr(ID2D1DeviceContext* ctx, GraphicsResources* res,
                         const Rect& frame, const std::wstring& url)
{
    static std::wstring cachedUrl;
    static QrCode::Image cached;
    if (url.empty()) return false;
    if (url != cachedUrl) {
        int len = WideCharToMultiByte(CP_UTF8, 0, url.c_str(), (int)url.size(), nullptr, 0, nullptr, nullptr);
        std::string utf8((size_t)len, '\0');
        if (len) WideCharToMultiByte(CP_UTF8, 0, url.c_str(), (int)url.size(), utf8.data(), len, nullptr, nullptr);
        cached = QrCode::Generate(utf8);
        cachedUrl = url;
    }
    if (cached.size <= 0) return false;

    if (auto* white = res->SolidBrush(ColorU(214, 255, 255, 255))) {
        D2D1_ROUNDED_RECT rr = { ToRectF(frame), 27.f, 27.f };
        ctx->FillRoundedRectangle(rr, white);
    }
    const float qrSize = 250.f;
    const float qx = frame.x + (frame.w - qrSize) / 2.f;
    const float qy = frame.y + (frame.h - qrSize) / 2.f;
    auto* black = res->SolidBrush(ColorU(255, 23, 24, 39));
    if (!black) return false;
    const float margin = 18.f;
    const float cell = (qrSize - margin * 2) / cached.size;
    for (int y = 0; y < cached.size; ++y) for (int x = 0; x < cached.size; ++x) {
        if (!cached.Black(x, y)) continue;
        float px = qx + margin + x * cell, py = qy + margin + y * cell;
        ctx->FillRectangle(D2D1::RectF(px, py, px + cell + 0.08f, py + cell + 0.08f), black);
    }

    ColorU pink = ColorU(255, 243, 108, 174);
    if (auto* brBrush = res->SolidBrush(pink)) {
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(res->D2DFactory()->CreatePathGeometry(&geo))) {
            ComPtr<ID2D1GeometrySink> s;
            if (SUCCEEDED(geo->Open(&s))) {
                const float x = (float)frame.x, y = (float)frame.y;
                const float right = x + frame.w, bottom = y + frame.h;
                const float o = 2.5f, len = 31.f, rad = 14.5f;
                s->BeginFigure(D2D1::Point2F(x + len, y + o), D2D1_FIGURE_BEGIN_HOLLOW);
                s->AddLine(D2D1::Point2F(x + 17, y + o));
                s->AddArc(D2D1::ArcSegment(D2D1::Point2F(x + o, y + 17), D2D1::SizeF(rad, rad), 0.f,
                    D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                s->AddLine(D2D1::Point2F(x + o, y + len)); s->EndFigure(D2D1_FIGURE_END_OPEN);
                s->BeginFigure(D2D1::Point2F(right - len, y + o), D2D1_FIGURE_BEGIN_HOLLOW);
                s->AddLine(D2D1::Point2F(right - 17, y + o));
                s->AddArc(D2D1::ArcSegment(D2D1::Point2F(right - o, y + 17), D2D1::SizeF(rad, rad), 0.f,
                    D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                s->AddLine(D2D1::Point2F(right - o, y + len)); s->EndFigure(D2D1_FIGURE_END_OPEN);
                s->BeginFigure(D2D1::Point2F(x + len, bottom - o), D2D1_FIGURE_BEGIN_HOLLOW);
                s->AddLine(D2D1::Point2F(x + 17, bottom - o));
                s->AddArc(D2D1::ArcSegment(D2D1::Point2F(x + o, bottom - 17), D2D1::SizeF(rad, rad), 0.f,
                    D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                s->AddLine(D2D1::Point2F(x + o, bottom - len)); s->EndFigure(D2D1_FIGURE_END_OPEN);
                s->BeginFigure(D2D1::Point2F(right - len, bottom - o), D2D1_FIGURE_BEGIN_HOLLOW);
                s->AddLine(D2D1::Point2F(right - 17, bottom - o));
                s->AddArc(D2D1::ArcSegment(D2D1::Point2F(right - o, bottom - 17), D2D1::SizeF(rad, rad), 0.f,
                    D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                s->AddLine(D2D1::Point2F(right - o, bottom - len)); s->EndFigure(D2D1_FIGURE_END_OPEN);
                s->Close();
                ctx->DrawGeometry(geo.Get(), brBrush, 5.f, res->StrokeStyle(false));
            }
        }
    }
    return true;
}

static void DrawRemoteAbout(ID2D1DeviceContext* ctx, GraphicsResources* res,
                            const UiLayout& lay, const BoardState& st)
{
    auto oldTransform = BeginMenuFloatIn(ctx, 4);
    Rect m = lay.aboutR;
    float ma = UiMenuAnimAlpha(4);
    auto C = [&](ColorU c) { return MulAlphaU(c, ma); };
    ColorU ink = C(ColorU(255, 32, 33, 59));
    ColorU muted = C(ColorU(255, 119, 121, 149));

    if (auto* shade = res->SolidBrush(C(ColorU(105, 3, 14, 11))))
        ctx->FillRectangle(ToRectF(lay.client), shade);

    // 参考稿按桌面大屏尺寸绘制；实际弹窗整体等比缩小，坐标与命中区保持同一套设计值。
    D2D1_MATRIX_3X2_F remoteBaseTransform;
    ctx->GetTransform(&remoteBaseTransform);
    ctx->SetTransform(D2D1::Matrix3x2F::Scale(
        kRemoteDialogScale, kRemoteDialogScale,
        D2D1::Point2F((float)m.x + m.w / 2.f, (float)m.y + m.h / 2.f)) * remoteBaseTransform);

    res->DrawSoftShadow(ctx, ToRectF(m), 45.f, 28.f, 80.f, ColorU(71, 8, 14, 35), ma);
    FillRemoteGradient3(ctx, res, m, 45.f,
                        C(ColorU(247, 255, 255, 255)), C(ColorU(245, 248, 248, 255)),
                        C(ColorU(247, 245, 246, 255)),
                        D2D1::Point2F((float)m.x, (float)m.y),
                        D2D1::Point2F((float)(m.x + m.w), (float)(m.y + m.h * .25f)));
    StrokeRound(ctx, res, m, 45.f, C(ColorU(204, 255, 255, 255)), 1.f);

    // .modal::before / ::after：裁进圆角弹窗的浅粉紫装饰。
    if (auto* clip = res->RoundedRect(ToRectF(m), 45.f)) {
        ctx->PushLayer(D2D1::LayerParameters(ToRectF(m), clip), nullptr);
        if (auto* b = res->SolidBrush(C(ColorU(80, 255, 187, 229)))) {
            ComPtr<ID2D1PathGeometry> geo;
            if (SUCCEEDED(res->D2DFactory()->CreatePathGeometry(&geo))) {
                ComPtr<ID2D1GeometrySink> s;
                if (SUCCEEDED(geo->Open(&s))) {
                    s->BeginFigure(D2D1::Point2F((float)m.x - 60, (float)m.y - 112), D2D1_FIGURE_BEGIN_FILLED);
                    s->AddLine(D2D1::Point2F((float)m.x + 360, (float)m.y - 112));
                    s->AddLine(D2D1::Point2F((float)m.x + 142, (float)m.y + 208));
                    s->AddLine(D2D1::Point2F((float)m.x - 60, (float)m.y + 125));
                    s->EndFigure(D2D1_FIGURE_END_CLOSED); s->Close();
                    ctx->FillGeometry(geo.Get(), b);
                }
            }
        }
        if (auto* b = res->SolidBrush(C(ColorU(75, 203, 208, 255))))
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F((float)m.x + m.w - 90, (float)m.y + m.h + 15),
                                           365.f, 160.f), b);
        ctx->PopLayer();
    }

    const int rightW = 390;
    const int rightX = m.x + m.w - 74 - rightW;
    const int leftX = m.x + 82;
    const int leftW = rightX - 1 - leftX - 50;
    const ColorU detailColor = C(ColorU(255, 85, 88, 120));
    const ColorU iconColor = C(ColorU(255, 102, 104, 143));

    FillRemoteGradient3(ctx, res, { rightX - 1, m.y + 34, 1, m.h - 82 }, 0.f,
                        C(ColorU(0, 146, 140, 199)), C(ColorU(66, 146, 140, 199)),
                        C(ColorU(0, 146, 140, 199)),
                        D2D1::Point2F((float)rightX, (float)m.y + 34),
                        D2D1::Point2F((float)rightX, (float)m.y + m.h - 48));

    // 头部：80px 图标盒、2px 粉色分隔线、30px 内边距。
    DrawRemoteBrand(ctx, res, { leftX + 6, m.y + 67, 68, 68 }, ma);
    const int brandX = leftX + 110;
    const int textX = brandX + 32;
    if (auto* b = res->SolidBrush(C(ColorU(178, 239, 104, 168))))
        ctx->FillRectangle(D2D1::RectF((float)brandX, (float)m.y + 58,
                                      (float)brandX + 2, (float)m.y + 185), b);
    res->DrawTextSpaced(ctx, L"INTERACTIVE BLACKBOARD  ·  COLLABORATION",
                        ToRectF({ textX, m.y + 58, leftW - 142, 27 }), 20.f,
                        C(ColorU(255, 133, 134, 159)), .065f,
                        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    DrawText(ctx, res, L"热点协同", { textX, m.y + 91, leftW - 142, 56 }, 48.f, ink,
             DWRITE_TEXT_ALIGNMENT_LEADING);
    res->DrawTextSpaced(ctx, L"连接本机热点，即可在多块屏幕间实时书写。",
                        ToRectF({ textX, m.y + 158, leftW - 142, 30 }), 23.f, muted, .2f / 23.f,
                        DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

    Rect card{ leftX, m.y + 214, leftW, 190 };
    res->DrawSoftShadow(ctx, ToRectF(card), 34.f, 16.f, 34.f, ColorU(28, 104, 98, 166), ma);
    FillRemoteGradient3(ctx, res, card, 34.f,
                        C(ColorU(224, 255, 255, 255)), C(ColorU(209, 246, 244, 255)),
                        C(ColorU(199, 235, 234, 255)),
                        D2D1::Point2F((float)card.x, (float)card.y),
                        D2D1::Point2F((float)(card.x + card.w), (float)(card.y + 30)), .52f);
    StrokeRound(ctx, res, card, 34.f, C(ColorU(250, 255, 255, 255)), 1.f);

    ColorU dot = st.remoteReady ? ColorU(255, 45, 213, 155) : ColorU(255, 231, 142, 169);
    D2D1_POINT_2F dotCenter = D2D1::Point2F((float)card.x + 44.5f, (float)card.y + 47);
    if (auto* b = res->SolidBrush(C(ColorU(20, 31, 203, 143))))
        ctx->FillEllipse(D2D1::Ellipse(dotCenter, 17.5f, 17.5f), b);
    if (auto* b = res->SolidBrush(C(dot)))
        ctx->FillEllipse(D2D1::Ellipse(dotCenter, 10.5f, 10.5f), b);
    DrawText(ctx, res, st.remoteReady ? L"协同服务运行中" : L"协同服务未就绪",
             { card.x + 82, card.y + 25, 310, 44 }, 27.f, ink, DWRITE_TEXT_ALIGNMENT_LEADING);

    Rect pill{ card.x + card.w - 34 - 122, card.y + 25, 122, 44 };
    res->DrawSoftShadow(ctx, ToRectF(pill), 30.f, 5.f, 14.f, ColorU(26, 102, 98, 178), ma);
    FillGradientRound(ctx, res, pill, 30.f, C(ColorU(245, 231, 231, 255)),
                      C(ColorU(184, 213, 216, 255)), false);
    StrokeRound(ctx, res, pill, 30.f, C(ColorU(242, 255, 255, 255)), 1.f);
    if (auto* b = res->SolidBrush(C(ColorU(255, 98, 100, 237)))) {
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(res->D2DFactory()->CreatePathGeometry(&geo))) {
            ComPtr<ID2D1GeometrySink> s;
            if (SUCCEEDED(geo->Open(&s))) {
                float x = (float)pill.x + 19, y = (float)pill.y + 11, u = 22.f / 24.f;
                auto P = [&](float px, float py) { return D2D1::Point2F(x + px * u, y + py * u); };
                s->BeginFigure(P(13.4f, 2.8f), D2D1_FIGURE_BEGIN_FILLED);
                s->AddLine(P(5.7f, 13)); s->AddLine(P(10.8f, 13)); s->AddLine(P(10.3f, 21.2f));
                s->AddLine(P(18.3f, 10)); s->AddLine(P(13.1f, 10)); s->AddLine(P(13.4f, 2.8f));
                s->EndFigure(D2D1_FIGURE_END_CLOSED); s->Close(); ctx->FillGeometry(geo.Get(), b);
            }
        }
    }
    DrawText(ctx, res, L"60Hz", { pill.x + 50, pill.y, 51, pill.h }, 20.f,
             C(ColorU(255, 83, 84, 184)), DWRITE_TEXT_ALIGNMENT_LEADING);

    // .details：29px 图标 + 16px 间距，空间不足时按 25px/17px 行列间距换行。
    std::wstring devices = L"已连接 " + std::to_wstring(st.remoteClients) + L" 台设备";
    std::wstring ssid = st.remoteSsid.empty() ? L"热点名称：--" : (L"热点名称：" + st.remoteSsid);
    std::wstring password = st.remotePassphrase.empty() ? L"密码：--" : (L"密码：" + st.remotePassphrase);
    const std::wstring detailText[3] = { devices, ssid, password };
    const RemoteIcon detailIcon[3] = { RemoteIcon::Monitor, RemoteIcon::Wifi, RemoteIcon::Lock };
    float textWidth[3]{};
    for (int i = 0; i < 3; ++i) {
        float h = 0;
        if (!res->MeasureTextSpaced(detailText[i].c_str(), 22.f, 0.f, &textWidth[i], &h))
            textWidth[i] = (float)detailText[i].size() * 22.f;
    }
    const int detailX = card.x + 34, detailMaxW = card.w - 68;
    int dx = detailX, dy = card.y + 92, used = 0;
    auto wrapDetail = [&](float width) {
        if (used > 0 && used + 25 + width > detailMaxW) {
            dx = detailX; dy += 46; used = 0;
        } else if (used > 0) {
            dx += 25; used += 25;
        }
    };
    for (int i = 0; i < 3; ++i) {
        if (i == 1) {
            wrapDetail(2);
            if (auto* b = res->SolidBrush(C(ColorU(97, 137, 131, 190))))
                ctx->FillRectangle(D2D1::RectF((float)dx, (float)dy, (float)dx + 2, (float)dy + 34), b);
            dx += 2; used += 2;
        }
        int itemW = 45 + (int)std::ceil(textWidth[i]);
        wrapDetail((float)itemW);
        DrawRemoteIcon(ctx, res, detailIcon[i], { dx, dy + 2, 29, 29 }, iconColor);
        DrawText(ctx, res, detailText[i].c_str(), { dx + 45, dy - 2, itemW - 45 + 2, 34 }, 22.f,
                 detailColor, DWRITE_TEXT_ALIGNMENT_LEADING);
        dx += itemW; used += itemW;
    }

    DrawRemoteIcon(ctx, res, RemoteIcon::Link, { leftX + 29, m.y + 435, 27, 27 }, iconColor);
    DrawText(ctx, res, L"访问地址", { leftX + 72, m.y + 435, 200, 27 }, 19.f, muted,
             DWRITE_TEXT_ALIGNMENT_LEADING);
    Rect addr{ leftX, m.y + 471, leftW, 88 };
    res->DrawSoftShadow(ctx, ToRectF(addr), 45.f, 9.f, 22.f, ColorU(19, 104, 98, 166), ma);
    FillGradientRound(ctx, res, addr, 45.f, C(ColorU(250, 247, 246, 255)),
                      C(ColorU(209, 231, 231, 255)), false);
    StrokeRound(ctx, res, addr, 45.f, C(ColorU(250, 255, 255, 255)), 1.f);
    std::wstring url = st.remoteUrl.empty() ? L"热点开启后自动生成" : st.remoteUrl;
    DrawText(ctx, res, url.c_str(), { addr.x + 31, addr.y, addr.w - 120, addr.h }, 26.f,
             C(ColorU(255, 41, 42, 75)), DWRITE_TEXT_ALIGNMENT_LEADING);
    Rect copy = lay.aboutBtns[2];
    res->DrawSoftShadow(ctx, ToRectF(copy), 31.f, 5.f, 13.f, ColorU(23, 92, 87, 160), ma);
    FillGradientRound(ctx, res, copy, 31.f, C(ColorU(255, 255, 255, 255)),
                      C(ColorU(230, 247, 246, 255)), false);
    StrokeRound(ctx, res, copy, 31.f, C(ColorU(250, 255, 255, 255)), 1.f);
    DrawRemoteIcon(ctx, res, RemoteIcon::Copy, { copy.x + 16, copy.y + 16, 30, 30 },
                   C(ColorU(255, 69, 70, 110)));

    Rect back = lay.aboutBtns[0], primary = lay.aboutBtns[1];
    res->DrawSoftShadow(ctx, ToRectF(back), 40.f, 8.f, 18.f, ColorU(26, 106, 101, 172), ma);
    FillGradientRound(ctx, res, back, 40.f, C(ColorU(235, 255, 255, 255)),
                      C(ColorU(209, 235, 234, 255)), false);
    StrokeRound(ctx, res, back, 40.f, C(ColorU(250, 255, 255, 255)), 1.f);
    float backTextW = 46.f, backTextH = 0;
    res->MeasureTextSpaced(L"返回", 23.f, 0.f, &backTextW, &backTextH);
    int backStart = back.x + (back.w - (int)backTextW - 46) / 2;
    DrawRemoteIcon(ctx, res, RemoteIcon::Back, { backStart, back.y + 21, 29, 29 }, iconColor);
    DrawText(ctx, res, L"返回", { backStart + 46, back.y, (int)backTextW + 4, back.h }, 23.f,
             iconColor, DWRITE_TEXT_ALIGNMENT_LEADING);

    res->DrawSoftShadow(ctx, ToRectF(primary), 40.f, 13.f, 25.f, ColorU(71, 235, 57, 139), ma);
    FillRemoteGradient3(ctx, res, primary, 40.f, C(ColorU(255, 255, 131, 187)),
                        C(ColorU(255, 244, 75, 155)), C(ColorU(255, 233, 52, 139)),
                        D2D1::Point2F((float)primary.x, (float)primary.y),
                        D2D1::Point2F((float)(primary.x + primary.w), (float)(primary.y + 15)), .52f);
    StrokeRound(ctx, res, primary, 40.f, C(ColorU(140, 255, 255, 255)), 1.f);
    const wchar_t* primaryText = st.remoteActive ? L"关闭协同" : L"开启热点协同";
    float primaryTextW = 92.f, primaryTextH = 0;
    res->MeasureTextSpaced(primaryText, 23.f, 0.f, &primaryTextW, &primaryTextH);
    int primaryStart = primary.x + (primary.w - (int)primaryTextW - 46) / 2;
    DrawRemoteIcon(ctx, res, RemoteIcon::Power, { primaryStart, primary.y + 21, 29, 29 },
                   C(ColorU(255, 255, 255, 255)));
    DrawText(ctx, res, primaryText, { primaryStart + 46, primary.y, (int)primaryTextW + 4, primary.h },
             23.f, C(ColorU(255, 255, 255, 255)), DWRITE_TEXT_ALIGNMENT_LEADING);

    Rect qr{ rightX + 35, m.y + 106, 320, 320 };
    res->DrawSoftShadow(ctx, ToRectF(qr), 27.f, 10.f, 28.f, ColorU(18, 91, 85, 155), ma);
    DrawRemoteQr(ctx, res, qr, st.remoteUrl);
    float captionTextW = 190.f, captionTextH = 0;
    res->MeasureTextSpaced(L"扫码访问协同白板", 23.f, 0.f, &captionTextW, &captionTextH);
    int captionX = rightX + (rightW - (int)captionTextW - 46) / 2;
    DrawRemoteIcon(ctx, res, RemoteIcon::Phone, { captionX, qr.y + 357, 28, 32 }, iconColor);
    DrawText(ctx, res, L"扫码访问协同白板", { captionX + 46, qr.y + 357, (int)captionTextW + 4, 32 },
             23.f, C(ColorU(255, 104, 106, 145)), DWRITE_TEXT_ALIGNMENT_LEADING);

    Rect close = lay.aboutBtns[4];
    DrawText(ctx, res, L"×", close, 39.f, C(ColorU(255, 146, 146, 172)), DWRITE_TEXT_ALIGNMENT_CENTER);
    EndMenuFloatIn(ctx, oldTransform);
}

static void DrawAbout(ID2D1DeviceContext* ctx, GraphicsResources* res,
                      const UiLayout& lay, const BoardState& st, ID2D1Bitmap* logo)
{
    if (st.aboutRemoteOpen) {
        DrawRemoteAbout(ctx, res, lay, st);
        return;
    }
    auto oldTransform = BeginMenuFloatIn(ctx, 4);
    Rect m = lay.aboutR;
    float ma = UiMenuAnimAlpha(4);
    ColorU dark = MulAlphaU(ColorU(255, 51, 51, 51), ma);
    ColorU linkCyan = MulAlphaU(ColorU(255, 255, 178, 201), ma);
    ColorU gray = MulAlphaU(ColorU(255, 136, 136, 136), ma);
    ColorU cyan = MulAlphaU(ColorU(255, 255, 178, 201), ma);

    if (auto* white = res->SolidBrush(MulAlphaU(ColorU(255, 255, 255, 255), ma)))
        ctx->FillRectangle(ToRectF(m), white);
    if (auto* topBar = res->SolidBrush(cyan))
        ctx->FillRectangle(D2D1::RectF((float)m.x, (float)m.y, (float)(m.x + m.w), (float)(m.y + 20)), topBar);

    int lx = m.x + 44;
    int textW = m.w - 44 - 48;
    DrawText(ctx, res, L"Interactive Blackboard v4.0 Beta", { lx, m.y + 36, textW, 42 },
             32.f, cyan, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawText(ctx, res, L"网页版白板工具：", { lx, m.y + 92, 130, 24 }, 16.f, dark,
             DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawText(ctx, res, L"https://i-blackboard.netlify.app/", { lx + 130, m.y + 92, 250, 24 },
             16.f, linkCyan, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawText(ctx, res, L"Ciallo～(∠・ω< )喵～", { lx + 380, m.y + 92, textW - 380, 24 },
             15.f, gray, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawText(ctx, res, L"此项在GitHub上开源：", { lx, m.y + 124, 170, 24 }, 16.f, dark,
             DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawText(ctx, res, L"https://github.com/yzh1hdy/Floating-blackboard",
             { lx + 170, m.y + 124, textW - 170, 24 }, 16.f, linkCyan,
             DWRITE_TEXT_ALIGNMENT_LEADING);

    const wchar_t* labels[5] = { L"更新日志", L"热点协同", L"重置黑板", L"重启程序", L"确认" };
    if (auto* topBar = res->SolidBrush(cyan)) {
        for (int i = 0; i < 5; ++i) {
            Rect b = lay.aboutBtns[i];
            ctx->FillRectangle(D2D1::RectF((float)b.x, (float)(b.y + 3),
                                           (float)(b.x + 4), (float)(b.y + b.h - 3)), topBar);
            DrawText(ctx, res, labels[i], { b.x + 14, b.y, b.w - 14, b.h }, 18.f, dark,
                     DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    }
    if (logo) {
        D2D1_SIZE_F lsz = logo->GetSize();
        int logoTop = m.y + 20, logoH = m.h - 20;
        float ar = lsz.width / lsz.height;
        int logoW = (int)(logoH * ar), maxW = (int)(m.w * 0.46f);
        if (logoW > maxW) { logoW = maxW; logoH = (int)(logoW / ar); }
        ctx->DrawBitmap(logo, D2D1::RectF((float)(m.x + m.w - logoW), (float)logoTop,
                                          (float)(m.x + m.w), (float)(logoTop + logoH)),
                        ma, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }
    EndMenuFloatIn(ctx, oldTransform);
}

// 翻页工具栏（对齐 body.transparent-mode .page-turn-toolbar：浅色底 + 边框 + 投影）
static void DrawPageTurnToolbars(ID2D1DeviceContext* ctx, GraphicsResources* res,
                                 const UiLayout& lay,
                                 ID2D1Bitmap* const ptIcons[3], ID2D1Bitmap* const ptIconsDark[3])
{
    if (!lay.pageTurnLeftVisible) return;
    auto drawBar = [&](const Rect& bar, const std::array<Rect, 3>& btns,
                       int i0, int i1, int i2) {
        res->DrawSoftShadow(ctx, ToRectF(bar), (float)TB_RADIUS, 8.f, 15.f,
                            ColorU(64, 0, 0, 0), 1.0f);
        FillRound(ctx, res, bar, TB_RADIUS, kTransBarFill);
        StrokeRound(ctx, res, bar, TB_RADIUS, kTransBarBorder, 2.f);
        int idx[3] = { i0, i1, i2 };
        for (int k = 0; k < 3; ++k) {
            // 浅色工具栏上使用反色（深色）图标，与相机工具条一致
            int iconIdx = idx[k];
            ID2D1Bitmap* bmp = (ptIconsDark && ptIconsDark[iconIdx])
                                   ? ptIconsDark[iconIdx]
                                   : (ptIcons ? ptIcons[iconIdx] : nullptr);
            DrawIcon(ctx, bmp, btns[k]);
        }
    };
    // 左侧：退出 / 向左 / 向右；右侧：向左 / 向右 / 退出（对齐 01.html pageTurnLeft/Right）
    drawBar(lay.pageTurnLeft, lay.ptBtnL, 0, 1, 2);
    drawBar(lay.pageTurnRight, lay.ptBtnR, 1, 2, 0);
}

// 希沃“仅抽学号”模式：仅绘制放大的抽学号按钮（CSS body.seewo-lottery #btn-lottery）
static void DrawSeewoLotteryButton(ID2D1DeviceContext* ctx, GraphicsResources* res,
                                   const UiLayout& lay, ID2D1Bitmap* icon)
{
    Rect r = lay.seewoLotteryBtn;
    res->DrawSoftShadow(ctx, ToRectF(r), 20.f, 8.f, 15.f, ColorU(77, 0, 0, 0), 1.f);
    FillRound(ctx, res, r, 20, ColorU(31, 255, 255, 255));   // rgba(255,255,255,0.12)
    StrokeRound(ctx, res, r, 20, ColorU(64, 255, 255, 255), 1.5f); // rgba(255,255,255,0.25)
    if (icon) {
        float ix = r.x + (r.w - 34) / 2.f, iy = r.y + (r.h - 34) / 2.f; // img 34×34
        ctx->DrawBitmap(icon, D2D1::RectF(ix, iy, ix + 34, iy + 34), 1.0f,
                        D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }
}

// 收起态底部中间“展开工具栏”按钮（CSS .expand-toolbar-btn：上箭头 + 文字）
static void DrawExpandToolbarButton(ID2D1DeviceContext* ctx, GraphicsResources* res,
                                     const UiLayout& lay)
{
    Rect r = lay.btnExpandToolbar;
    if (r.w <= 0 || r.h <= 0) return;
    // PPT 批注浅色外观：#f2f2f2 底、#333 图标与文字（对齐 body.ppt-active .expand-toolbar-btn）
    FillTopRound(ctx, res, r, 11.f, ColorU(255, 242, 242, 242));
    if (auto* pen = res->SolidBrush(ColorU(204, 51, 51, 51))) {
        auto* style = res->StrokeStyle(false);
        float cx = r.x + 18.f, cy = r.y + r.h / 2.f;
        ctx->DrawLine(D2D1::Point2F(cx - 4.f, cy + 2.f), D2D1::Point2F(cx, cy - 2.f),
                      pen, 2.f, style);
        ctx->DrawLine(D2D1::Point2F(cx, cy - 2.f), D2D1::Point2F(cx + 4.f, cy + 2.f),
                      pen, 2.f, style);
    }
    DrawText(ctx, res, L"展开工具栏", { r.x + 28, r.y, r.w - 28, r.h }, 11.f,
             ColorU(204, 51, 51, 51));
}

void PaintUI(ID2D1DeviceContext* ctx, GraphicsResources* res,
             const UiLayout& lay, const BoardState& st,
             ID2D1Bitmap* const icons[6], ID2D1Bitmap* const iconsDark[6],
             ID2D1Bitmap* const navIcons[2], ID2D1Bitmap* aboutLogo,
             ID2D1Bitmap* const ptIcons[3], ID2D1Bitmap* const ptIconsDark[3])
{
    // 主帧离屏模糊/阴影缓存均已准备完毕，真正开始画 UI 前对齐首次浮入的起始时刻
    UiSyncMenuAnimFrameClock();

    // 希沃“仅抽学号”模式：除抽学号按钮外全部隐藏（CSS body.seewo-lottery）
    if (st.seewoLottery) {
        DrawSeewoLotteryButton(ctx, res, lay, icons ? icons[5] : nullptr);
        return;
    }
    bool toolbarAnimating = st.pptActive && UiToolbarAnimationActive();
    // 工具栏完全收起后只保留底部展开按钮；过渡期间由下方联动动画同时绘制两组控件。
    if (st.toolbarCollapsed && !toolbarAnimating) {
        DrawExpandToolbarButton(ctx, res, lay);
        return;
    }

    if (toolbarAnimating) {
        float eased = ToolbarAnimEase();
        float mainAlpha = g_toolbarAnimCollapsing ? 1.f - eased : eased;
        float mainOffset = g_toolbarAnimCollapsing ? 28.f * eased : 28.f * (1.f - eased);
        float expandAlpha = g_toolbarAnimCollapsing ? eased : 1.f - eased;
        float expandOffset = g_toolbarAnimCollapsing ? 18.f * (1.f - eased) : 18.f * eased;

        D2D1_MATRIX_3X2_F old;
        ctx->GetTransform(&old);
        D2D1_LAYER_PARAMETERS1 lp{};
        lp.contentBounds = D2D1::InfiniteRect();
        lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
        lp.maskTransform = D2D1::Matrix3x2F::Identity();
        lp.opacity = mainAlpha;
        ctx->PushLayer(lp, nullptr);
        ctx->SetTransform(D2D1::Matrix3x2F::Translation(0.f, mainOffset) * old);
        DrawToolbar(ctx, res, lay, st, icons, iconsDark);
        DrawPageTurnToolbars(ctx, res, lay, ptIcons, ptIconsDark);
        ctx->SetTransform(old);
        ctx->PopLayer();

        lp.opacity = expandAlpha;
        ctx->PushLayer(lp, nullptr);
        ctx->SetTransform(D2D1::Matrix3x2F::Translation(0.f, expandOffset) * old);
        DrawExpandToolbarButton(ctx, res, lay);
        ctx->SetTransform(old);
        ctx->PopLayer();
        return;
    }

    if (lay.penMenuVisible) DrawPenMenu(ctx, res, lay, st);
    if (lay.eraserMenuVisible) DrawEraserMenu(ctx, res, lay, st);
    if (lay.moreMenuVisible) DrawMoreMenu(ctx, res, lay, st);
    if (lay.videoMenuVisible) DrawVideoMenu(ctx, res, lay, st);
    if (lay.aboutVisible) DrawAbout(ctx, res, lay, st, aboutLogo);
    // 工具栏最后绘制：层级高于所有菜单/弹窗（对齐 CSS .toolbar z-index 2147483647）
    DrawToolbar(ctx, res, lay, st, icons, iconsDark);
    // 透明/视频模式下隐藏按钮与翻页导航不显示（CSS body.transparent-mode / body.video-active #btn-hide / #pageNav）
    if (!(st.transparentMode || st.videoActive)) {
        DrawHideButton(ctx, res, lay);
        DrawNav(ctx, res, lay, st, navIcons);
    }
    // 翻页工具栏：层级同主工具栏（CSS z-index 2147483647），在透明模式浅色外观下绘制
    DrawPageTurnToolbars(ctx, res, lay, ptIcons, ptIconsDark);
}

// ---------- 对外基础绘制件（视频相册等附加 UI 复用） ----------

void UiFillRound(ID2D1DeviceContext* ctx, GraphicsResources* res, const Rect& r, float radius, ColorU c)
{
    FillRound(ctx, res, r, radius, c);
}

void UiStrokeRound(ID2D1DeviceContext* ctx, GraphicsResources* res, const Rect& r, float radius,
                   ColorU c, float w)
{
    StrokeRound(ctx, res, r, radius, c, w);
}

void UiGlassPanel(ID2D1DeviceContext* ctx, GraphicsResources* res, const Rect& r, float radius,
                  ColorU base, bool dark, float alphaMul)
{
    DrawGlassPanel(ctx, res, r, radius, base, dark, alphaMul);
}

void UiDrawSoftShadow(ID2D1DeviceContext* ctx, GraphicsResources* res, const Rect& rc,
                      float radius, float alphaMul)
{
    res->DrawSoftShadow(ctx, ToRectF(rc), radius, 8.f, 15.f, ColorU(82, 0, 0, 0), alphaMul);
}

// ---------- 视频模式：相机工具条（对齐 body.video-active #cameraToolbar） ----------

void DrawCameraToolbar(ID2D1DeviceContext* ctx, GraphicsResources* res,
                       const UiLayout& lay, const BoardState& st,
                       ID2D1Bitmap* const camIcons[3], ID2D1Bitmap* const darkIcons[3])
{
    if (!lay.camToolbarVisible) return;
    // 视频模式相机工具条：相册同款 #dedede 底 + #b3b3b3 边框。
    res->DrawSoftShadow(ctx, ToRectF(lay.camToolbar), (float)TB_RADIUS, 8.f, 15.f,
                        ColorU(64, 0, 0, 0), 1.0f);
    FillRound(ctx, res, lay.camToolbar, TB_RADIUS, kVideoBarFill);
    StrokeRound(ctx, res, lay.camToolbar, TB_RADIUS, kVideoBarBorder, 2.f);

    for (int i = 0; i < 3; ++i) {
        // 相机工具条不设选中/触发高亮，统一使用深色图标（对齐浅色工具条上的图标）
        ID2D1Bitmap* bmp = (darkIcons && darkIcons[i]) ? darkIcons[i]
                                                        : (camIcons ? camIcons[i] : nullptr);
        DrawIcon(ctx, bmp, lay.camBtn[i]);
    }
}

// ---------- 视频模式确认弹窗（resources/popwin.png 居中缩小显示） ----------

void DrawExitVideoConfirm(ID2D1DeviceContext* ctx, GraphicsResources* res,
                          const UiLayout& lay, const BoardState& st,
                          ID2D1Bitmap* popupImage, float alpha, float scale)
{
    if (!lay.exitConfirmVisible || alpha <= 0.f) return;
    const Rect& m = lay.exitConfirmR;
    D2D1_MATRIX_3X2_F oldTransform;
    ctx->GetTransform(&oldTransform);
    // 以弹窗图片中心为锚点做整体缩放；透明度同时作用于图片和文字。
    D2D1_POINT_2F center{ (float)(m.x + m.w / 2), (float)(m.y + m.h / 2) };
    ctx->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale, center) * oldTransform);
    if (popupImage) {
        ctx->DrawBitmap(popupImage, ToRectF(m), alpha,
                        D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }
    auto popupRect = [&m](int x, int y, int right, int bottom) {
        float sx = m.w / 1920.f, sy = m.h / 1080.f;
        return Rect{ (int)std::lround(m.x + x * sx), (int)std::lround(m.y + y * sy),
                     (int)std::lround((right - x) * sx), (int)std::lround((bottom - y) * sy) };
    };
    Rect textArea = popupRect(797, 410, 1324, 610);
    const float fontScale = m.w / 1920.f;
    ColorU textColor = kVideoText;
    textColor.a = (BYTE)std::clamp(alpha * 255.f, 0.f, 255.f);
    if (st.albumClearConfirmOpen) {
        DrawText(ctx, res, L"确认清空相册？", { textArea.x, textArea.y + textArea.h / 5,
                 textArea.w, textArea.h * 2 / 5 }, 30.f * fontScale, textColor);
        DrawText(ctx, res, L"全部照片将被永久删除，此操作无法撤销。",
                 { textArea.x, textArea.y + textArea.h * 3 / 5, textArea.w, textArea.h / 4 },
                 19.f * fontScale, textColor);
    } else {
        DrawText(ctx, res, L"确认退出视频模式？", { textArea.x, textArea.y + textArea.h / 5,
                 textArea.w, textArea.h * 2 / 5 }, 30.f * fontScale, textColor);
        DrawText(ctx, res, L"退出后摄像头将关闭，当前画面将被清空。",
                 { textArea.x, textArea.y + textArea.h * 3 / 5, textArea.w, textArea.h / 4 },
                 19.f * fontScale, textColor);
    }
    ctx->SetTransform(oldTransform);
}
