// GraphicsResources.cpp : D2D 资源缓存与特效实现
#define INITGUID
#include "GraphicsResources.h"
#include "Diagnostics.h"
#include <d2d1effects.h>
#include <dwrite_1.h>
#include <wincodec.h>
#include <cmath>
#include <algorithm>

#pragma comment(lib, "windowscodecs.lib")

void GraphicsResources::ReleaseDeviceResources()
{
    // 仅释放依赖 D2D 设备的资源；DWrite 文字格式与字体集合是设备无关的，保留
    m_brushes.clear();
    m_roundRects.clear();
    m_shadows.clear();
    m_highlightBrushes.clear();
    m_blurFx.Reset();
    m_satFx.Reset();
}

// ---------- 图片 ----------

ComPtr<ID2D1Bitmap1> GraphicsResources::LoadBitmapFromFile(const std::wstring& path)
{
    ComPtr<ID2D1Bitmap1> out;
    auto* r = m_renderer;
    if (!r || !r->EnsureDevice()) return out;
    IWICImagingFactory* wic = r->WicFactory();
    if (!wic) return out;

    ComPtr<IWICBitmapDecoder> decoder;
    HRESULT hr = wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr)) { Diag::LogHr(L"WIC CreateDecoderFromFilename", hr); return out; }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return out;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv))) return out;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom))) return out;

    D2D1_BITMAP_PROPERTIES1 props{};
    props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    props.dpiX = props.dpiY = 96.0f;
    props.bitmapOptions = D2D1_BITMAP_OPTIONS_NONE;
    hr = r->Ctx()->CreateBitmapFromWicBitmap(conv.Get(), &props, &out);
    CheckHr(hr, L"CreateBitmapFromWicBitmap");
    return out;
}

ComPtr<ID2D1Bitmap1> GraphicsResources::ScaleBitmap(ID2D1Bitmap* src, int w, int h)
{
    ComPtr<ID2D1Bitmap1> out;
    auto* r = m_renderer;
    if (!src || !r || !r->EnsureDevice() || w <= 0 || h <= 0) return out;
    out = r->CreateLayerBitmap(w, h);
    if (!out) return out;
    r->BeginLayerDraw(out.Get());
    auto* ctx = r->Ctx();
    ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
    ctx->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    D2D1_RECT_F dst = D2D1::RectF(0.f, 0.f, (float)w, (float)h);
    ctx->DrawBitmap(src, &dst, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    r->EndLayerDraw();
    r->RestoreLayerTarget();
    return out;
}

ComPtr<ID2D1Bitmap1> GraphicsResources::ScaleBitmapContain(ID2D1Bitmap* src, int boxW, int boxH)
{
    ComPtr<ID2D1Bitmap1> out;
    auto* r = m_renderer;
    if (!src || !r || !r->EnsureDevice() || boxW <= 0 || boxH <= 0) return out;
    D2D1_SIZE_U sz = src->GetPixelSize();
    if (sz.width == 0 || sz.height == 0) return out;
    float scale = std::min((float)boxW / sz.width, (float)boxH / sz.height);
    int dw = std::max(1, (int)std::lround(sz.width * scale));
    int dh = std::max(1, (int)std::lround(sz.height * scale));
    out = r->CreateLayerBitmap(boxW, boxH);
    if (!out) return out;
    r->BeginLayerDraw(out.Get());
    auto* ctx = r->Ctx();
    ctx->Clear(D2D1::ColorF(0, 0, 0, 0));
    ctx->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    float dx = ((float)boxW - dw) / 2.f, dy = ((float)boxH - dh) / 2.f;
    ctx->DrawBitmap(src, D2D1::RectF(dx, dy, dx + dw, dy + dh), 1.0f,
                    D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    r->EndLayerDraw();
    r->RestoreLayerTarget();
    return out;
}

ComPtr<ID2D1Bitmap1> GraphicsResources::CreateDarkVariant(ID2D1Bitmap* src)
{
    ComPtr<ID2D1Bitmap1> out;
    auto* r = m_renderer;
    if (!src || !r || !r->EnsureDevice()) return out;
    D2D1_SIZE_U sz = src->GetPixelSize();
    out = r->CreateLayerBitmap((int)sz.width, (int)sz.height);
    if (!out) return out;

    ComPtr<ID2D1Effect> fx;
    if (FAILED(r->Ctx()->CreateEffect(CLSID_D2D1ColorMatrix, &fx))) return out;
    fx->SetInput(0, src);
    // RGB 归零、Alpha 减半
    // D2D1_MATRIX_5X4_F 为 5 行 4 列（m.m[0..4][0..3]）：行 0..3 对应输入 RGBA，
    // 行 4 为偏移量。原先 m.m[4][4] 越界写出矩阵边界，触发 RTC #2 栈损坏检查。
    D2D1_MATRIX_5X4_F m{};
    m.m[3][3] = 0.5f; // 输出 Alpha = 输入 Alpha * 0.5，RGB 保持 0（矩阵零初始化）
    fx->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, m);

    r->BeginLayerDraw(out.Get());
    r->Ctx()->Clear(D2D1::ColorF(0, 0, 0, 0));
    r->Ctx()->DrawImage(fx.Get());
    r->EndLayerDraw();
    r->RestoreLayerTarget();
    return out;
}

// ---------- 笔刷 / 几何 ----------

ID2D1SolidColorBrush* GraphicsResources::SolidBrush(const ColorU& c)
{
    auto* r = m_renderer;
    if (!r || !r->EnsureDevice()) return nullptr;
    unsigned key = c.Packed();
    auto it = m_brushes.find(key);
    if (it != m_brushes.end()) return it->second.Get();
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(r->Ctx()->CreateSolidColorBrush(ToD2D(c), &brush))) return nullptr;
    auto* p = brush.Get();
    m_brushes.emplace(key, std::move(brush));
    return p;
}

ID2D1StrokeStyle* GraphicsResources::StrokeStyle(bool dashed)
{
    auto* r = m_renderer;
    if (!r || !r->D2DFactory()) return nullptr;
    ComPtr<ID2D1StrokeStyle>& slot = dashed ? m_styleDashed : m_styleSolid;
    if (!slot) {
        D2D1_STROKE_STYLE_PROPERTIES props{};
        props.startCap = D2D1_CAP_STYLE_ROUND;
        props.endCap = D2D1_CAP_STYLE_ROUND;
        props.dashCap = D2D1_CAP_STYLE_FLAT;
        props.lineJoin = D2D1_LINE_JOIN_ROUND;
        props.miterLimit = 10.f;
        if (dashed) {
            props.dashStyle = D2D1_DASH_STYLE_CUSTOM;
            static const float dashes[] = { 3.f, 2.f };
            r->D2DFactory()->CreateStrokeStyle(&props, dashes, 2, &slot);
        } else {
            props.dashStyle = D2D1_DASH_STYLE_SOLID;
            r->D2DFactory()->CreateStrokeStyle(&props, nullptr, 0, &slot);
        }
    }
    return slot.Get();
}

ID2D1RoundedRectangleGeometry* GraphicsResources::RoundedRect(const D2D1_RECT_F& rc, float radius)
{
    auto* r = m_renderer;
    if (!r || !r->EnsureDevice()) return nullptr;
    float maxR = std::min(rc.right - rc.left, rc.bottom - rc.top) * 0.5f;
    if (radius > maxR) radius = maxR;
    if (radius < 0.f) radius = 0.f;
    RoundKey key{ rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, radius };
    auto it = m_roundRects.find(key);
    if (it != m_roundRects.end()) return it->second.Get();

    ComPtr<ID2D1RoundedRectangleGeometry> geo;
    D2D1_ROUNDED_RECT rr{ rc, radius, radius };
    if (FAILED(r->D2DFactory()->CreateRoundedRectangleGeometry(&rr, &geo))) return nullptr;
    if (m_roundRects.size() >= kMaxRoundRectCache) m_roundRects.clear();
    auto* p = geo.Get();
    m_roundRects.emplace(key, std::move(geo));
    return p;
}

ID2D1LinearGradientBrush* GraphicsResources::EdgeHighlightBrush(float width, float alphaScale)
{
    auto* r = m_renderer;
    if (!r || !r->EnsureDevice()) return nullptr;
    if (width < 1.f) width = 1.f;
    // 缓存键：宽度按 16px 分桶 + 透明度按 1/16 分桶
    int key = ((int)(width / 16.f + 0.5f)) * 256 + (int)(alphaScale * 16.f + 0.5f);
    auto it = m_highlightBrushes.find(key);
    if (it != m_highlightBrushes.end()) {
        // 同桶内各面板实际宽度可能不同：缓存复用后按当前面板宽度校正渐变端点，
        // 否则右边缘落在不到 1.0 的位置，高光无法正常淡出（更多菜单右侧亮边）。
        auto* b = it->second.Get();
        b->SetStartPoint(D2D1::Point2F(0.f, 0.f));
        b->SetEndPoint(D2D1::Point2F(width, 0.f));
        return b;
    }

    // 与 CSS ::after 水平 mask 一致的 15 段连续渐变
    static const float kPos[15] = { 0.f, .02f, .04f, .06f, .08f, .20f, .35f, .50f,
                                    .65f, .80f, .92f, .94f, .96f, .98f, 1.f };
    static const float kAl[15] = { 0.f, .30f, .72f, .95f, 1.f, 1.f, .95f, .95f,
                                   .95f, 1.f, 1.f, .95f, .72f, .30f, 0.f };
    D2D1_GRADIENT_STOP stops[15];
    for (int i = 0; i < 15; ++i) {
        stops[i].position = kPos[i];
        float a = 0.3f * kAl[i] * alphaScale; // rgba(255,255,255,.3) 基准
        stops[i].color = D2D1::ColorF(1.f, 1.f, 1.f, a);
    }
    ComPtr<ID2D1GradientStopCollection> coll;
    if (FAILED(r->Ctx()->CreateGradientStopCollection(stops, 15, &coll))) return nullptr;

    ComPtr<ID2D1LinearGradientBrush> brush;
    D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES props{};
    props.startPoint = D2D1::Point2F(0.f, 0.f);
    props.endPoint = D2D1::Point2F(width, 0.f);
    if (FAILED(r->Ctx()->CreateLinearGradientBrush(props, coll.Get(), &brush))) return nullptr;
    auto* p = brush.Get();
    m_highlightBrushes.emplace(key, std::move(brush));
    return p;
}

// ---------- 阴影 ----------

void GraphicsResources::DrawSoftShadow(ID2D1DeviceContext* ctx, const D2D1_RECT_F& rc,
                                       float radius, float dropY, float blurRadius,
                                       const ColorU& color, float alphaMul)
{
    auto* r = m_renderer;
    if (!r || !r->EnsureDevice() || !ctx) return;
    D2D1_MATRIX_3X2_F originalTransform;
    ctx->GetTransform(&originalTransform);
    if (rc.right - rc.left <= 2.f || rc.bottom - rc.top <= 2.f) return;

    int w = (int)std::lround(rc.right - rc.left);
    int h = (int)std::lround(rc.bottom - rc.top);
    int iradius = (int)std::lround(radius);
    int idrop = (int)std::lround(dropY);
    int blur = (int)std::lround(blurRadius);
    unsigned char alpha = (unsigned char)std::lround(color.a * alphaMul);
    if (alpha == 0) return;
    // 透明度量化到 1/32 步进：淡入淡出动画期间 alpha 逐帧变化，若逐值建缓存会
    // 每帧重建阴影位图（剪影+高斯），量化后一段动画只产生少量缓存档，视觉差异可忽略。
    // 步进取 32 而非更小：进一步压低菜单开合动画期间的阴影位图重建次数（GPU 分配抖动，
    // 表现为打开菜单时工具栏一闪），配合更大的缓存槽位基本消除重建
    alpha = (unsigned char)std::min(255, ((int)alpha + 16) / 32 * 32);
    int pad = blur * 3 + idrop + 4;

    ShadowEntry* entry = nullptr;
    for (auto& e : m_shadows) {
        if (e.w == w && e.h == h && e.radius == iradius && e.drop == idrop &&
            e.alpha == alpha && e.pad == pad) { entry = &e; break; }
    }
    if (!entry) {
        if (m_shadows.size() >= kMaxShadowCache) m_shadows.pop_back();
        m_shadows.emplace_front();
        entry = &m_shadows.front();
        entry->w = w; entry->h = h; entry->radius = iradius;
        entry->drop = idrop; entry->alpha = alpha; entry->pad = pad;

        // 渲染面板黑色剪影 -> Shadow effect（高斯模糊 + 向下偏移）
        entry->bmp = r->CreateLayerBitmap(w + pad * 2, h + pad * 2);
        if (!entry->bmp) { m_shadows.pop_front(); return; }
        ComPtr<ID2D1Effect> fx;
        if (FAILED(r->Ctx()->CreateEffect(CLSID_D2D1Shadow, &fx))) { m_shadows.pop_front(); return; }
        fx->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, (float)blur);
        fx->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::ColorF(color.r / 255.f, color.g / 255.f,
                                                         color.b / 255.f, alpha / 255.f));
        ComPtr<ID2D1RoundedRectangleGeometry> sil;
        D2D1_ROUNDED_RECT rr{ D2D1::RectF((float)pad, (float)pad, (float)(pad + w), (float)(pad + h)),
                              radius, radius };
        if (FAILED(r->D2DFactory()->CreateRoundedRectangleGeometry(&rr, &sil))) { m_shadows.pop_front(); return; }
        ComPtr<ID2D1SolidColorBrush> black;
        r->Ctx()->CreateSolidColorBrush(D2D1::ColorF(0.f, 0.f, 0.f, 1.f), &black);

        ComPtr<ID2D1Bitmap1> silBmp = r->CreateLayerBitmap(w + pad * 2, h + pad * 2);
        if (!silBmp) { m_shadows.pop_front(); return; }
        r->BeginLayerDraw(silBmp.Get());
        r->Ctx()->Clear(D2D1::ColorF(0, 0, 0, 0));
        r->Ctx()->FillGeometry(sil.Get(), black.Get());
        r->EndLayerDraw();
        fx->SetInput(0, silBmp.Get());

        r->BeginLayerDraw(entry->bmp.Get());
        r->Ctx()->Clear(D2D1::ColorF(0, 0, 0, 0));
        D2D1_POINT_2F offset{ 0.f, (float)idrop };
        r->Ctx()->DrawImage(fx.Get(), &offset);
        r->EndLayerDraw();
        // 阴影缓存在主帧绘制周期内生成：离屏结束后恢复主表面目标，后续工具栏/菜单图元继续画到主帧
        r->RestoreLayerTarget();
        // 离屏阴影生成会重置主目标变换；恢复调用方的平移/缩放，避免首次缓存未命中时
        // 后续弹窗内容突然按原始大尺寸绘制。
        ctx->SetTransform(originalTransform);
    }

    // 阴影位图贴回：左上角对齐 (rc.left - pad, rc.top - pad)
    D2D1_RECT_F dst = D2D1::RectF(rc.left - entry->pad, rc.top - entry->pad,
                                  rc.left - entry->pad + entry->bmp->GetSize().width,
                                  rc.top - entry->pad + entry->bmp->GetSize().height);
    ctx->DrawBitmap(entry->bmp.Get(), &dst, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
}

// ---------- 高斯模糊 ----------

ComPtr<ID2D1Bitmap1> GraphicsResources::ApplyGaussianBlur(ID2D1Bitmap* src, float radius, float saturation)
{
    ComPtr<ID2D1Bitmap1> out;
    auto* r = m_renderer;
    if (!src || !r || !r->EnsureDevice()) return out;
    D2D1_SIZE_U sz = src->GetPixelSize();
    out = r->CreateLayerBitmap((int)sz.width, (int)sz.height);
    if (!out) return out;

    // effect 管线缓存复用：每次仅更新输入与参数（backdrop 模糊需要逐帧实时重算，
    // 重建 effect 对象的开销会成为主线程负担）
    if (!m_blurFx) {
        if (FAILED(r->Ctx()->CreateEffect(CLSID_D2D1GaussianBlur, &m_blurFx))) return out;
        m_blurFx->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION,
                           D2D1_GAUSSIANBLUR_OPTIMIZATION_QUALITY);
    }
    m_blurFx->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, radius);
    m_blurFx->SetInput(0, src);

    r->BeginLayerDraw(out.Get());
    r->Ctx()->Clear(D2D1::ColorF(0, 0, 0, 0));
    if (saturation > 1.001f) {
        // 饱和提升（对齐 CSS saturate()）：只对色彩分量、不动明度与 Alpha
        if (!m_satFx &&
            FAILED(r->Ctx()->CreateEffect(CLSID_D2D1ColorMatrix, &m_satFx))) {
            r->Ctx()->DrawImage(m_blurFx.Get());
        } else {
            m_satFx->SetInputEffect(0, m_blurFx.Get());
            D2D1_MATRIX_5X4_F m{};
            // CSS saturate() 的亮度系数为 Rec.709（0.2126/0.7152/0.0722）
            const float wr = 0.2126f, wg = 0.7152f, wb = 0.0722f;
            float s = saturation;
            float inv = 1.f - s;
            m.m[0][0] = s + inv * wr; m.m[0][1] = inv * wg;     m.m[0][2] = inv * wb;
            m.m[1][0] = inv * wr;     m.m[1][1] = s + inv * wg; m.m[1][2] = inv * wb;
            m.m[2][0] = inv * wr;     m.m[2][1] = inv * wg;     m.m[2][2] = s + inv * wb;
            m.m[3][3] = 1.f; // Alpha 分量保持不变
            m_satFx->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, m);
            r->Ctx()->DrawImage(m_satFx.Get());
        }
    } else {
        r->Ctx()->DrawImage(m_blurFx.Get());
    }
    r->EndLayerDraw();
    r->RestoreLayerTarget();
    return out;
}

// ---------- DirectWrite 私有字体 ----------

namespace
{
    // 最小自定义字体集合加载器：从单个 TTF 文件构建 DWrite 字体集合
    class SingleFileFontLoader : public IDWriteFontFileEnumerator, public IDWriteFontCollectionLoader
    {
    public:
        SingleFileFontLoader() = default;

        // IUnknown
        ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&m_ref); }
        ULONG STDMETHODCALLTYPE Release() override
        {
            ULONG n = InterlockedDecrement(&m_ref);
            if (n == 0) delete this;
            return n;
        }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
        {
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteFontFileEnumerator)) {
                *ppv = static_cast<IDWriteFontFileEnumerator*>(this);
            } else if (riid == __uuidof(IDWriteFontCollectionLoader)) {
                *ppv = static_cast<IDWriteFontCollectionLoader*>(this);
            } else {
                *ppv = nullptr;
                return E_NOINTERFACE;
            }
            AddRef();
            return S_OK;
        }

        // IDWriteFontCollectionLoader
        HRESULT STDMETHODCALLTYPE CreateEnumeratorFromKey(IDWriteFactory* factory,
                                                          const void* collectionKey,
                                                          UINT32 keySize,
                                                          IDWriteFontFileEnumerator** enumerator) override
        {
            if (!factory || !collectionKey || !enumerator) return E_INVALIDARG;
            auto* e = new (std::nothrow) SingleFileFontLoader();
            if (!e) return E_OUTOFMEMORY;
            e->m_factory = factory;
            e->m_path.assign((const wchar_t*)collectionKey, keySize / sizeof(wchar_t));
            if (!e->m_path.empty() && e->m_path.back() == L'\0') e->m_path.pop_back();
            e->AddRef();
            *enumerator = e;
            return S_OK;
        }

        // IDWriteFontFileEnumerator
        HRESULT STDMETHODCALLTYPE MoveNext(BOOL* hasCurrentFile) override
        {
            if (!hasCurrentFile) return E_INVALIDARG;
            *hasCurrentFile = (m_index++ == 0) ? TRUE : FALSE;
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE GetCurrentFontFile(IDWriteFontFile** fontFile) override
        {
            if (!fontFile || !m_factory) return E_INVALIDARG;
            return m_factory->CreateFontFileReference(m_path.c_str(), nullptr, fontFile);
        }

    private:
        ~SingleFileFontLoader() = default;
        ULONG m_ref = 1;
        ComPtr<IDWriteFactory> m_factory;
        std::wstring m_path;
        int m_index = 0;
    };
}

bool GraphicsResources::InitFonts(std::wstring fontFileCandidate[3])
{
    if (m_fontsReady) return true;
    auto* r = m_renderer;
    if (!r || !r->WriteFactory()) return false;

    std::wstring path;
    for (int i = 0; i < 3; ++i) {
        if (!fontFileCandidate[i].empty() &&
            GetFileAttributesW(fontFileCandidate[i].c_str()) != INVALID_FILE_ATTRIBUTES) {
            path = fontFileCandidate[i];
            break;
        }
    }
    if (!path.empty()) {
        auto* loader = new (std::nothrow) SingleFileFontLoader();
        if (loader) {
            IDWriteFactory* f = r->WriteFactory();
            f->RegisterFontCollectionLoader(loader);
            std::wstring key = path;
            HRESULT hr = f->CreateCustomFontCollection(loader, key.c_str(),
                                                       (UINT32)(key.size() * sizeof(wchar_t)),
                                                       m_fontCollection.GetAddressOf());
            f->UnregisterFontCollectionLoader(loader);
            loader->Release();
            if (FAILED(hr)) m_fontCollection.Reset();
            else Diag::Log(L"[fonts] private font collection ready");
        }
    }
    if (!m_fontCollection)
        Diag::Log(L"[fonts] private font unavailable, falling back to system fonts");
    m_fontsReady = true;
    return true;
}

IDWriteTextFormat* GraphicsResources::TextFormat(float size, DWRITE_TEXT_ALIGNMENT h,
                                                 DWRITE_PARAGRAPH_ALIGNMENT v)
{
    auto* r = m_renderer;
    if (!r || !r->WriteFactory()) return nullptr;
    int key = ((int)(size * 2.f + 0.5f)) * 16 + (int)h * 4 + (int)v;
    auto it = m_textFormats.find(key);
    if (it != m_textFormats.end()) return it->second.Get();

    ComPtr<IDWriteTextFormat> fmt;
    // 私有集合加载成功用 HarmonyOS Sans SC，否则直接用系统族名（微软雅黑回退由 DWrite 处理）
    const wchar_t* family = m_fontCollection ? L"HarmonyOS Sans SC" : L"Microsoft YaHei";
    HRESULT hr = r->WriteFactory()->CreateTextFormat(
        family, m_fontCollection.Get(), DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, size, L"zh-cn", &fmt);
    if (FAILED(hr) && m_fontCollection) {
        // 私有集合族名不匹配：退回系统字体
        hr = r->WriteFactory()->CreateTextFormat(
            L"Microsoft YaHei", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, size, L"zh-cn", &fmt);
    }
    if (FAILED(hr)) { CheckHr(hr, L"CreateTextFormat"); return nullptr; }
    fmt->SetTextAlignment(h);
    fmt->SetParagraphAlignment(v);
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    auto* p = fmt.Get();
    m_textFormats.emplace(key, std::move(fmt));
    return p;
}

void GraphicsResources::DrawText(ID2D1DeviceContext* ctx, const wchar_t* text,
                                 const D2D1_RECT_F& rc, float size, const ColorU& color,
                                 DWRITE_TEXT_ALIGNMENT h, DWRITE_PARAGRAPH_ALIGNMENT v,
                                 float opacity)
{
    if (!ctx || !text || !*text) return;
    IDWriteTextFormat* fmt = TextFormat(size, h, v);
    ID2D1SolidColorBrush* brush = SolidBrush(MulAlphaU(color, opacity));
    if (!fmt || !brush) return;
    D2D1_DRAW_TEXT_OPTIONS opts = D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT;
    ctx->DrawText(text, (UINT32)wcslen(text), fmt, rc, brush, opts, DWRITE_MEASURING_MODE_NATURAL);
}

void GraphicsResources::DrawTextSpaced(ID2D1DeviceContext* ctx, const wchar_t* text,
                                       const D2D1_RECT_F& rc, float size, const ColorU& color,
                                       float spacingEm, DWRITE_TEXT_ALIGNMENT h,
                                       DWRITE_PARAGRAPH_ALIGNMENT v)
{
    if (!ctx || !text || !*text) return;
    IDWriteTextFormat* fmt = TextFormat(size, h, v);
    auto* wf = m_renderer ? m_renderer->WriteFactory() : nullptr;
    if (!fmt || !wf) {
        DrawText(ctx, text, rc, size, color, h, v);
        return;
    }
    ComPtr<IDWriteTextLayout> layout;
    HRESULT hr = wf->CreateTextLayout(text, (UINT32)wcslen(text), fmt,
                                      rc.right - rc.left, rc.bottom - rc.top, &layout);
    if (FAILED(hr) || !layout) {
        DrawText(ctx, text, rc, size, color, h, v);
        return;
    }
    // 字符间距在本 SDK 上位于 IDWriteTextLayout1 接口
    ComPtr<IDWriteTextLayout1> layout1;
    if (SUCCEEDED(layout.As(&layout1))) {
        DWRITE_TEXT_RANGE range{ 0, (UINT32)wcslen(text) };
        float spacing = spacingEm * size;
        layout1->SetCharacterSpacing(spacing, spacing, 0.f, range);
    }
    layout->SetTextAlignment(h);
    layout->SetParagraphAlignment(v);
    ID2D1SolidColorBrush* brush = SolidBrush(color);
    if (!brush) return;
    ctx->DrawTextLayout(D2D1::Point2F(rc.left, rc.top), layout.Get(), brush,
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

bool GraphicsResources::MeasureTextSpaced(const wchar_t* text, float size, float spacingEm,
                                          float* outW, float* outH)
{
    auto* r = m_renderer;
    if (!r || !r->WriteFactory() || !text || !*text) return false;
    IDWriteTextFormat* fmt = TextFormat(size);
    if (!fmt) return false;
    ComPtr<IDWriteTextLayout> layout;
    HRESULT hr = r->WriteFactory()->CreateTextLayout(text, (UINT32)wcslen(text), fmt,
                                                     100000.f, 100000.f, &layout);
    if (FAILED(hr) || !layout) return false;
    ComPtr<IDWriteTextLayout1> layout1;
    if (SUCCEEDED(layout.As(&layout1))) {
        DWRITE_TEXT_RANGE range{ 0, (UINT32)wcslen(text) };
        layout1->SetCharacterSpacing(spacingEm * size, spacingEm * size, 0.f, range);
    }
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    if (outW) *outW = m.width;
    if (outH) *outH = m.height;
    return true;
}
