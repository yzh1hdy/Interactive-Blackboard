// GraphicsResources.h : D2D 几何/笔刷/阴影/模糊/文字/DWrite 私有字体等资源缓存
#pragma once

#include "Renderer.h"
#include <unordered_map>
#include <list>
#include <string>

// 进程内使用的颜色类型（ARGB 字节序），与渲染后端无关的纯数据类型
struct ColorU
{
    unsigned char a = 255, r = 255, g = 255, b = 255;
    constexpr ColorU() = default;
    constexpr ColorU(unsigned char a_, unsigned char r_, unsigned char g_, unsigned char b_)
        : a(a_), r(r_), g(g_), b(b_) {}
    unsigned Packed() const { return ((unsigned)a << 24) | ((unsigned)r << 16) | ((unsigned)g << 8) | b; }
};

inline D2D1_COLOR_F ToD2D(const ColorU& c)
{
    return D2D1::ColorF(c.r / 255.f, c.g / 255.f, c.b / 255.f, c.a / 255.f);
}
inline ColorU MulAlphaU(const ColorU& c, float mul)
{
    if (mul < 0.f) mul = 0.f;
    if (mul > 1.f) mul = 1.f;
    return ColorU((unsigned char)(c.a * mul + 0.5f), c.r, c.g, c.b);
}

class GraphicsResources
{
public:
    explicit GraphicsResources(Renderer* r) : m_renderer(r) {}

    Renderer* GetRenderer() const { return m_renderer; }
    ID2D1Factory1* D2DFactory() const { return m_renderer ? m_renderer->D2DFactory() : nullptr; }

    // 设备重建后调用：丢弃全部 D2D 设备相关缓存（文字格式/DWrite 工厂不受设备影响，保留）
    void ReleaseDeviceResources();

    // ---- 图片（WIC 加载，预乘 Alpha）----
    ComPtr<ID2D1Bitmap1> LoadBitmapFromFile(const std::wstring& path);
    // 一次性高质量缩放到目标尺寸，返回独立位图（避免逐帧重采样）
    ComPtr<ID2D1Bitmap1> ScaleBitmap(ID2D1Bitmap* src, int w, int h);
    // 等比缩放到盒子内（contain），居中留透明边；返回盒子尺寸位图
    ComPtr<ID2D1Bitmap1> ScaleBitmapContain(ID2D1Bitmap* src, int boxW, int boxH);
    // 反色半透明副本：RGB 归零、Alpha 减半（透明模式浅色工具栏图标）
    ComPtr<ID2D1Bitmap1> CreateDarkVariant(ID2D1Bitmap* src);

    // ---- 笔刷 ----
    ID2D1SolidColorBrush* SolidBrush(const ColorU& c);

    // ---- 描边样式（设备无关，进程内缓存）----
    // roundCap：圆头/圆角连接；dashed：虚线
    ID2D1StrokeStyle* StrokeStyle(bool dashed = false);

    // ---- 几何 ----
    // 圆角矩形几何（半径自动钳制到边长一半以内）；小 LRU 缓存
    ID2D1RoundedRectangleGeometry* RoundedRect(const D2D1_RECT_F& rc, float radius);

    // ---- 边缘高光 ----
    // 一条连续水平渐变笔刷（两端渐隐、中段提亮），替代多段叠加描边
    ID2D1LinearGradientBrush* EdgeHighlightBrush(float width, float alphaScale);

    // ---- 阴影 ----
    // 外阴影：D2D Shadow effect（高斯模糊 + 偏移），按面板几何缓存位图
    void DrawSoftShadow(ID2D1DeviceContext* ctx, const D2D1_RECT_F& rc, float radius,
                        float dropY, float blurRadius, const ColorU& color, float alphaMul = 1.0f);

    // ---- 高斯模糊 ----
    // 对源位图应用高斯模糊（可选饱和度提升），返回新位图；调用方负责缓存复用
    ComPtr<ID2D1Bitmap1> ApplyGaussianBlur(ID2D1Bitmap* src, float radius, float saturation = 1.0f);

    // ---- 文字（DirectWrite）----
    // 注册私有字体（HarmonyOS Sans SC）；失败时回落系统字体。进程启动时调用一次。
    bool InitFonts(std::wstring fontFileCandidate[3]);
    IDWriteTextFormat* TextFormat(float size, DWRITE_TEXT_ALIGNMENT h = DWRITE_TEXT_ALIGNMENT_CENTER,
                                  DWRITE_PARAGRAPH_ALIGNMENT v = DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    void DrawText(ID2D1DeviceContext* ctx, const wchar_t* text, const D2D1_RECT_F& rc,
                  float size, const ColorU& color,
                  DWRITE_TEXT_ALIGNMENT h = DWRITE_TEXT_ALIGNMENT_CENTER,
                  DWRITE_PARAGRAPH_ALIGNMENT v = DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                  float opacity = 1.0f);
    // 等字距文字（spacingEm 为字号倍数的字符间距，对齐 CSS letter-spacing）
    void DrawTextSpaced(ID2D1DeviceContext* ctx, const wchar_t* text, const D2D1_RECT_F& rc,
                        float size, const ColorU& color, float spacingEm,
                        DWRITE_TEXT_ALIGNMENT h = DWRITE_TEXT_ALIGNMENT_CENTER,
                        DWRITE_PARAGRAPH_ALIGNMENT v = DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    // 测量等字距文字的像素尺寸（含字距），返回 false 表示失败
    bool MeasureTextSpaced(const wchar_t* text, float size, float spacingEm,
                           float* outW, float* outH);

private:
    struct RoundKey
    {
        float x, y, w, h, r;
        bool operator==(const RoundKey& o) const
        {
            return x == o.x && y == o.y && w == o.w && h == o.h && r == o.r;
        }
    };
    struct RoundKeyHash
    {
        size_t operator()(const RoundKey& k) const
        {
            size_t h = std::hash<float>()(k.x);
            h = h * 1315423911u ^ std::hash<float>()(k.y);
            h = h * 1315423911u ^ std::hash<float>()(k.w);
            h = h * 1315423911u ^ std::hash<float>()(k.h);
            h = h * 1315423911u ^ std::hash<float>()(k.r);
            return h;
        }
    };
    struct ShadowEntry
    {
        int w = 0, h = 0, radius = 0, drop = 0;
        unsigned char alpha = 0;
        ComPtr<ID2D1Bitmap1> bmp; // 含外边距的阴影位图
        int pad = 0;
    };

    Renderer* m_renderer = nullptr;
    std::unordered_map<unsigned, ComPtr<ID2D1SolidColorBrush>> m_brushes;
    ComPtr<ID2D1StrokeStyle> m_styleSolid;
    ComPtr<ID2D1StrokeStyle> m_styleDashed;
    std::unordered_map<RoundKey, ComPtr<ID2D1RoundedRectangleGeometry>, RoundKeyHash> m_roundRects;
    std::list<ShadowEntry> m_shadows;
    std::unordered_map<int, ComPtr<ID2D1LinearGradientBrush>> m_highlightBrushes;
    std::unordered_map<int, ComPtr<IDWriteTextFormat>> m_textFormats;
    ComPtr<IDWriteFontCollection> m_fontCollection;
    // 高斯模糊/饱和 effect 管线：设备相关资源，缓存在此仅更新输入与参数，
    // 避免 backdrop 模糊每次重算都重建 effect 对象（设备重建时随缓存一并释放）
    ComPtr<ID2D1Effect> m_blurFx;
    ComPtr<ID2D1Effect> m_satFx;
    bool m_fontsReady = false;

    static constexpr size_t kMaxShadowCache = 24;
    static constexpr size_t kMaxRoundRectCache = 64;
};
