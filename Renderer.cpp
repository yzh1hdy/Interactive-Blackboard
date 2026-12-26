// Renderer.cpp : D3D11/DXGI/D2D/DWrite/DComp 设备与呈现实现
#include "Renderer.h"
#include "Diagnostics.h"
#include <algorithm>
#include <cstring>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "windowscodecs.lib")

bool Renderer::Initialize()
{
    if (m_deviceReady) return true;
    // WIC 工厂不属于 D3D 设备链，单独创建（设备重建时不需要重建）
    if (!m_wicFactory) {
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&m_wicFactory));
        if (!CheckHr(hr, L"CoCreateInstance WIC")) return false;
    }
    if (!m_writeFactory) {
        HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                         reinterpret_cast<IUnknown**>(m_writeFactory.GetAddressOf()));
        if (!CheckHr(hr, L"DWriteCreateFactory")) return false;
    }
    return CreateDeviceChain();
}

bool Renderer::CreateDeviceChain()
{
    // 硬件 D3D11 设备（BGRA/D2D 互操作）
    // 明确启用 BGRA 与视频设备支持；某些旧驱动不接受 VIDEO_SUPPORT，
    // 因此按“调试层 -> 视频支持 -> WARP”逐级降级，优先保留硬件 D3D11。
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#ifdef _DEBUG
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   nullptr, 0, D3D11_SDK_VERSION,
                                   &m_d3dDevice, &fl, &m_d3dContext);
#ifdef _DEBUG
    if (FAILED(hr)) {
        flags &= ~D3D11_CREATE_DEVICE_DEBUG;
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                               nullptr, 0, D3D11_SDK_VERSION,
                               &m_d3dDevice, &fl, &m_d3dContext);
    }
#endif
    if (FAILED(hr)) {
        flags &= ~D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                               nullptr, 0, D3D11_SDK_VERSION,
                               &m_d3dDevice, &fl, &m_d3dContext);
    }
    if (FAILED(hr)) {
        // 硬件失败：WARP 软件兜底，宁可慢也不黑屏
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               nullptr, 0, D3D11_SDK_VERSION,
                               &m_d3dDevice, &fl, &m_d3dContext);
        if (FAILED(hr)) { CheckHr(hr, L"D3D11CreateDevice"); return false; }
        Diag::Log(L"[renderer] using WARP software device");
    }

    hr = m_d3dDevice->QueryInterface(IID_PPV_ARGS(&m_dxgiDevice));
    if (!CheckHr(hr, L"QueryInterface IDXGIDevice")) return false;

    ComPtr<IDXGIAdapter> adapter;
    hr = m_dxgiDevice->GetAdapter(&adapter);
    if (!CheckHr(hr, L"IDXGIDevice::GetAdapter")) return false;
    hr = adapter->GetParent(IID_PPV_ARGS(&m_dxgiFactory));
    if (!CheckHr(hr, L"IDXGIAdapter::GetParent")) return false;

    D2D1_FACTORY_OPTIONS opts{};
#ifdef _DEBUG
    opts.debugLevel = D2D1_DEBUG_LEVEL_INFORMATION;
#endif
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
                           &opts, reinterpret_cast<void**>(m_d2dFactory.GetAddressOf()));
    if (!CheckHr(hr, L"D2D1CreateFactory")) return false;

    hr = m_d2dFactory->CreateDevice(m_dxgiDevice.Get(), &m_d2dDevice);
    if (!CheckHr(hr, L"ID2D1Factory1::CreateDevice")) return false;
    hr = m_d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &m_d2dContext);
    if (!CheckHr(hr, L"ID2D1Device::CreateDeviceContext")) return false;

    // 布局坐标即物理像素（进程 Per-Monitor V2 感知）：1 DIP = 1 px，
    // 逻辑布局到物理像素的换算统一在这里完成，绘制代码不做二次取整。
    m_d2dContext->SetDpi(96.0f, 96.0f);
    m_d2dContext->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    m_d2dContext->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    hr = DCompositionCreateDevice2(m_dxgiDevice.Get(), IID_PPV_ARGS(&m_dcompDevice));
    if (!CheckHr(hr, L"DCompositionCreateDevice2")) return false;

    m_deviceReady = true;
    Diag::Log(L"[renderer] device chain created (feature level 0x%x)", (unsigned)fl);
    return true;
}

void Renderer::ReleaseSurfaceGpu(RenderSurface& s)
{
    if (m_d2dContext) m_d2dContext->SetTarget(nullptr);
    s.targetBitmap.Reset();
    s.dcompVisual.Reset();
    s.dcompTarget.Reset();
    s.swapChain.Reset();
    s.frameLatencyWaitable = nullptr;
    s.width = s.height = 0;
}

void Renderer::ReleaseDeviceChain()
{
    // 先释放依赖设备的窗口表面，再释放设备链
    if (m_d2dContext) m_d2dContext->SetTarget(nullptr);
    for (auto* s : m_surfaces) ReleaseSurfaceGpu(*s);
    m_dcompDevice.Reset();
    m_d2dContext.Reset();
    m_d2dDevice.Reset();
    m_d2dFactory.Reset();
    m_dxgiFactory.Reset();
    m_dxgiDevice.Reset();
    m_d3dContext.Reset();
    m_d3dDevice.Reset();
    m_deviceReady = false;
    m_inDraw = false;
    m_mainTarget.Reset();
    m_mainSaved = false;
    m_readbackTexture.Reset();
    m_readbackW = m_readbackH = 0;
    m_readbackPending = false;
}

bool Renderer::RecreateDevice()
{
    Diag::Log(L"[renderer] recreating device...");
    // CPU 侧模型（笔迹/页面/撤销栈/菜单状态）不在此处，天然保留；
    // 这里只销毁 GPU 资源并按原窗口几何重建表面。
    struct SavedSurface { RenderSurface* s; HWND hwnd; int w, h; };
    std::vector<SavedSurface> saved;
    saved.reserve(m_surfaces.size());
    for (auto* s : m_surfaces) saved.push_back({ s, s->hwnd, s->width, s->height });

    ReleaseDeviceChain();
    if (!CreateDeviceChain()) {
        Diag::OnDeviceRecreated(false);
        return false;
    }
    for (auto& sv : saved) {
        if (!CreateSwapChainForSurface(*sv.s)) {
            Diag::OnDeviceRecreated(false);
            return false;
        }
    }
    Diag::OnDeviceRecreated(true);
    // 通知上层重建内容缓存（笔迹层纹理等 GPU 缓存只是可重建副本）
    if (m_onRecreated) m_onRecreated();
    return true;
}

bool Renderer::EnsureDevice()
{
    if (m_deviceReady) return true;
    return RecreateDevice();
}

bool Renderer::CreateSwapChainForSurface(RenderSurface& s)
{
    if (!m_deviceReady || !s.hwnd || s.width <= 0 || s.height <= 0) return false;

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = (UINT)s.width;
    desc.Height = (UINT)s.height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Stereo = FALSE;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    // 预乘 Alpha：透明白板区域由 swap chain 内容提供正确混合
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                 DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

    ComPtr<IDXGISwapChain1> sc1;
    HRESULT hr = m_dxgiFactory->CreateSwapChainForComposition(m_dxgiDevice.Get(), &desc,
                                                              nullptr, &sc1);
    if (FAILED(hr)) {
        // 旧系统/不支持 tearing 的合成路径自动回退，交互帧仍走 Present(0)
        desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        hr = m_dxgiFactory->CreateSwapChainForComposition(m_dxgiDevice.Get(), &desc,
                                                          nullptr, &sc1);
    }
    s.allowTearing = (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
    if (!CheckHr(hr, L"CreateSwapChainForComposition")) return false;
    hr = sc1->QueryInterface(IID_PPV_ARGS(&s.swapChain));
    if (!CheckHr(hr, L"QueryInterface IDXGISwapChain2")) return false;

    // GPU 队列有界：最大帧延迟 1，配合 waitable object 阻塞式等待。
    // 取 2 时低性能设备单帧耗时长，队列可积压 2 帧，笔迹上屏延迟可达 0.5s；
    // 取 1 时 CPU 在队列满时阻塞等位，流水线中至多 1 帧，上屏延迟封顶一帧渲染时间
    hr = s.swapChain->SetMaximumFrameLatency(1);
    if (!CheckHr(hr, L"SetMaximumFrameLatency")) return false;
    s.frameLatencyWaitable = s.swapChain->GetFrameLatencyWaitableObject();

    ComPtr<IDXGISurface> dxgiSurface;
    hr = s.swapChain->GetBuffer(0, IID_PPV_ARGS(&dxgiSurface));
    if (!CheckHr(hr, L"IDXGISwapChain::GetBuffer")) return false;

    D2D1_BITMAP_PROPERTIES1 props{};
    props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    props.dpiX = 96.0f;
    props.dpiY = 96.0f;
    props.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
    hr = m_d2dContext->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &props, &s.targetBitmap);
    if (!CheckHr(hr, L"CreateBitmapFromDxgiSurface")) return false;

    // DComp 视觉树：target 绑定 HWND，visual 持有 swap chain
    hr = m_dcompDevice->CreateTargetForHwnd(s.hwnd, TRUE, &s.dcompTarget);
    if (!CheckHr(hr, L"CreateTargetForHwnd")) return false;
    ComPtr<IDCompositionVisual> vis;
    hr = m_dcompDevice->CreateVisual(&vis);
    if (!CheckHr(hr, L"CreateVisual")) return false;
    // SetOpacity 仅在 IDCompositionVisual3（Win10+）上暴露，QI 取得该接口
    hr = vis.As(&s.dcompVisual);
    if (!CheckHr(hr, L"QueryInterface IDCompositionVisual3")) return false;
    hr = s.dcompVisual->SetContent(s.swapChain.Get());
    if (!CheckHr(hr, L"Visual::SetContent")) return false;
    hr = s.dcompTarget->SetRoot(s.dcompVisual.Get());
    if (!CheckHr(hr, L"Target::SetRoot")) return false;
    hr = m_dcompDevice->Commit();
    if (!CheckHr(hr, L"DComp Commit")) return false;

    if (std::find(m_surfaces.begin(), m_surfaces.end(), &s) == m_surfaces.end())
        m_surfaces.push_back(&s);
    return true;
}

bool Renderer::CreateSurface(HWND hwnd, int w, int h, RenderSurface& out)
{
    DestroySurface(out);
    out.hwnd = hwnd;
    out.width = w;
    out.height = h;
    if (!EnsureDevice()) return false;
    return CreateSwapChainForSurface(out);
}

bool Renderer::ResizeSurface(RenderSurface& s, int w, int h)
{
    if (w <= 0 || h <= 0) return false;
    if (s.width == w && s.height == h && s.swapChain) return true;
    if (!EnsureDevice()) return false;
    if (s.swapChain) {
        if (m_d2dContext) m_d2dContext->SetTarget(nullptr);
        s.targetBitmap.Reset();
        s.width = w; s.height = h;
        UINT resizeFlags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        if (s.allowTearing) resizeFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        HRESULT hr = s.swapChain->ResizeBuffers(0, (UINT)w, (UINT)h,
                                                DXGI_FORMAT_B8G8R8A8_UNORM,
                                                resizeFlags);
        if (Diag::IsDeviceRemoved(hr)) {
            Diag::OnDeviceLost(hr);
            m_deviceReady = false;
            return EnsureDevice();
        }
        if (!CheckHr(hr, L"ResizeBuffers")) return false;

        ComPtr<IDXGISurface> dxgiSurface;
        hr = s.swapChain->GetBuffer(0, IID_PPV_ARGS(&dxgiSurface));
        if (!CheckHr(hr, L"Resize GetBuffer")) return false;
        D2D1_BITMAP_PROPERTIES1 props{};
        props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
        props.dpiX = props.dpiY = 96.0f;
        props.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
        hr = m_d2dContext->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &props, &s.targetBitmap);
        if (!CheckHr(hr, L"Resize CreateBitmapFromDxgiSurface")) return false;
        if (s.dcompVisual) {
            s.dcompVisual->SetContent(s.swapChain.Get());
            m_dcompDevice->Commit();
        }
        return true;
    }
    // 尚无交换链（首次或重建中）：整链重建
    s.width = w; s.height = h;
    return CreateSwapChainForSurface(s);
}

void Renderer::DestroySurface(RenderSurface& s)
{
    auto it = std::find(m_surfaces.begin(), m_surfaces.end(), &s);
    if (it != m_surfaces.end()) m_surfaces.erase(it);
    ReleaseSurfaceGpu(s);
    s.hwnd = nullptr;
}

bool Renderer::BeginDraw(RenderSurface& s)
{
    if (!EnsureDevice() || !s.targetBitmap) { m_inDraw = false; return false; }
    if (m_inDraw) m_d2dContext->EndDraw(); // 结束上一周期（合法的多次 BeginDraw/EndDraw）
    m_d2dContext->SetTarget(s.targetBitmap.Get());
    m_mainTarget.Reset();
    m_mainSaved = false;
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->BeginDraw(); // BeginDraw 无返回值；错误延迟到 EndDraw 上报
    m_inDraw = true;
    return true;
}

void Renderer::BeginLayerDraw(ID2D1Bitmap1* layer)
{
    if (!layer || !EnsureDevice() || !m_d2dContext) { m_inDraw = false; return; }
    if (m_inDraw) {
        // 帧内离屏缓存复用：保存进入离屏前的主表面目标，结束后可恢复继续主帧绘制
        if (!m_mainSaved) {
            m_d2dContext->GetTarget(&m_mainTarget);
            m_mainSaved = true;
        }
        m_d2dContext->EndDraw(); // 先结束主表面周期，再切到离屏目标
    }
    m_inDraw = false;
    m_d2dContext->SetTarget(layer);
    m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
    m_d2dContext->BeginDraw(); // BeginDraw 无返回值；错误延迟到 EndDraw 上报
    m_inDraw = true;
}

bool Renderer::EndLayerDraw()
{
    if (!m_inDraw || !m_d2dContext) { m_inDraw = false; return false; }
    HRESULT hr = m_d2dContext->EndDraw();
    m_inDraw = false;
    if (Diag::IsDeviceRemoved(hr)) {
        Diag::OnDeviceLost(hr);
        m_deviceReady = false;
        return false;
    }
    CheckHr(hr, L"EndLayerDraw");
    return SUCCEEDED(hr);
}

void Renderer::RestoreLayerTarget()
{
    if (!m_d2dContext) return;
    if (m_mainSaved && m_mainTarget) {
        m_d2dContext->SetTarget(m_mainTarget.Get());
        m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        m_d2dContext->BeginDraw();
        m_inDraw = true;
    }
}

void Renderer::ClearTarget()
{
    if (m_inDraw && m_d2dContext) m_d2dContext->EndDraw();
    m_inDraw = false;
    if (m_d2dContext) m_d2dContext->SetTarget(nullptr);
    m_mainTarget.Reset();
    m_mainSaved = false;
}

HRESULT Renderer::EndDrawOnly()
{
    if (!m_inDraw || !m_d2dContext) return S_FALSE;
    HRESULT hr = m_d2dContext->EndDraw();
    m_inDraw = false;
    m_mainTarget.Reset();
    m_mainSaved = false;
    if (Diag::IsDeviceRemoved(hr)) {
        Diag::OnDeviceLost(hr);
        m_deviceReady = false;
        EnsureDevice();
    }
    return hr;
}

HRESULT Renderer::EndDrawAndPresent(RenderSurface& s, float opacity, float offsetX, float offsetY)
{
    HRESULT hr = m_d2dContext->EndDraw();
    m_inDraw = false;
    m_mainTarget.Reset();
    m_mainSaved = false;
    if (Diag::IsDeviceRemoved(hr)) {
        Diag::OnDeviceLost(hr);
        m_deviceReady = false;
        EnsureDevice();
        Diag::OnPresent(hr);
        return hr;
    }
    return PresentVisual(s, opacity, offsetX, offsetY);
}

HRESULT Renderer::EndDrawAndPresentDirty(RenderSurface& s, const RECT* dirtyRects, int count,
                                         float opacity, float offsetX, float offsetY)
{
    HRESULT hr = m_d2dContext->EndDraw();
    m_inDraw = false;
    m_mainTarget.Reset();
    m_mainSaved = false;
    if (Diag::IsDeviceRemoved(hr)) {
        Diag::OnDeviceLost(hr);
        m_deviceReady = false;
        EnsureDevice();
        Diag::OnPresent(hr);
        return hr;
    }
    if (!s.swapChain || !s.dcompVisual) return E_INVALIDARG;
    s.dcompVisual->SetOpacity(opacity);
    s.dcompVisual->SetOffsetX(offsetX);
    s.dcompVisual->SetOffsetY(offsetY);
    // 脏矩形提交：DirtyRectsCount>0 时 Present1 只上送列出的区域，区域外保留后台
    // 缓冲既有内容；脏矩形不需要额外标志。Present1 先入交换链，再提交 DComp 视觉属性
    DXGI_PRESENT_PARAMETERS params{};
    params.DirtyRectsCount = (count > 0 && dirtyRects) ? count : 0;
    params.pDirtyRects = const_cast<RECT*>(dirtyRects);
    params.pScrollRect = nullptr;
    params.pScrollOffset = nullptr;
    hr = s.swapChain->Present1(0, 0, &params);
    m_dcompDevice->Commit();
    ++m_presentSerial;
    if (Diag::IsDeviceRemoved(hr)) {
        Diag::OnDeviceLost(hr);
        m_deviceReady = false;
        EnsureDevice();
    }
    Diag::OnPresent(hr);
    return hr;
}

HRESULT Renderer::EndDrawAndPresentImmediate(RenderSurface& s, const RECT* dirtyRects, int count,
                                             float opacity)
{
    HRESULT hr = m_d2dContext->EndDraw();
    m_inDraw = false;
    m_mainTarget.Reset();
    m_mainSaved = false;
    if (Diag::IsDeviceRemoved(hr)) {
        Diag::OnDeviceLost(hr);
        m_deviceReady = false;
        EnsureDevice();
        Diag::OnPresent(hr);
        return hr;
    }
    if (!s.swapChain || !s.dcompVisual) return E_INVALIDARG;
    s.dcompVisual->SetOpacity(opacity);
    // syncInterval=0：帧画完即交给合成器，不排入 VSync 队列多等一拍；
    // 有脏矩形时仅上送变化区域，区域外沿用后台缓冲既有内容
    DXGI_PRESENT_PARAMETERS params{};
    params.DirtyRectsCount = (count > 0 && dirtyRects) ? count : 0;
    params.pDirtyRects = const_cast<RECT*>(dirtyRects);
    params.pScrollRect = nullptr;
    params.pScrollOffset = nullptr;
    UINT tearingFlags = s.allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0;
    // 不使用 DXGI_PRESENT_DO_NOT_WAIT：多指高频输入下该标志会返回
    // DXGI_ERROR_WAS_STILL_DRAWING 并直接丢弃整帧。最大帧延迟已为 1，
    // 让 Present 在队列满时短暂等待，既限制积压也保证最新笔迹不会无声丢失。
    UINT presentFlags = tearingFlags;
    hr = s.swapChain->Present1(0, presentFlags, &params);
    if (FAILED(hr) && tearingFlags) {
        // 某些 DComp 驱动即使允许创建带 tearing 标志的交换链，也不接受
        // tearing Present；回退普通立即呈现，不让设备重建打断书写
        hr = s.swapChain->Present1(0, 0, &params);
        s.allowTearing = false;
    }
    m_dcompDevice->Commit();
    ++m_presentSerial;
    if (Diag::IsDeviceRemoved(hr)) {
        Diag::OnDeviceLost(hr);
        m_deviceReady = false;
        EnsureDevice();
    }
    Diag::OnPresent(hr);
    return hr;
}

HRESULT Renderer::PresentVisual(RenderSurface& s, float opacity, float offsetX, float offsetY){
    if (!s.swapChain || !s.dcompVisual) return E_INVALIDARG;
    // visual 透明度与偏移在一次 DComp 事务中提交，位置和透明度不会不同步
    s.dcompVisual->SetOpacity(opacity);
    s.dcompVisual->SetOffsetX(offsetX);
    s.dcompVisual->SetOffsetY(offsetY);
    // 先把新帧排入交换链，再提交 DComp 视觉属性：内容与透明度/偏移在下一次 DWM
    // 合成时一并生效；sync interval 0 不进 vsync 队列多等一拍
    HRESULT hr = s.swapChain->Present(0, 0);
    m_dcompDevice->Commit();
    ++m_presentSerial;

    if (Diag::IsDeviceRemoved(hr)) {
        Diag::OnDeviceLost(hr);
        m_deviceReady = false;
        // 尝试即时重建，由下一帧继续；本次帧内容丢弃
        EnsureDevice();
    }
    Diag::OnPresent(hr);
    return hr;
}

bool Renderer::ReadBackSurface(RenderSurface& s, std::vector<BYTE>& out, int& w, int& h, bool captureNew)
{
    out.clear();
    w = h = 0;
    if (!m_deviceReady || !m_d3dDevice || !m_d3dContext || !s.swapChain) return false;
    // 绘制周期内的后台缓冲内容不完整，只有呈现之后才回读
    if (m_inDraw) return false;

    // 回读分两步：本 tick 取回上一 tick 已提交的拷贝（不等待 GPU），再为下一 tick
    // 发起新的拷贝。这样既拿到完整帧，又不会因为 Map 阻塞把主线程的书写帧拖慢。
    bool haveFrame = false;
    if (m_readbackPending && m_readbackTexture) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr = m_d3dContext->Map(m_readbackTexture.Get(), 0, D3D11_MAP_READ,
                                       D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING || hr == E_PENDING) {
            return false; // 数据还没落地，这一轮先不出帧
        }
        if (SUCCEEDED(hr)) {
            const int RW = m_readbackW, RH = m_readbackH;
            out.resize((size_t)RW * (size_t)RH * 4);
            const BYTE* src = static_cast<const BYTE*>(mapped.pData);
            for (int y = 0; y < RH; ++y)
                memcpy(out.data() + (size_t)y * (size_t)RW * 4,
                       src + (size_t)y * mapped.RowPitch, (size_t)RW * 4);
            m_d3dContext->Unmap(m_readbackTexture.Get(), 0);
            w = RW;
            h = RH;
            haveFrame = true;
        }
        m_readbackPending = false;
    }
    if (!captureNew) return haveFrame;

    ComPtr<ID3D11Texture2D> back;
    if (SUCCEEDED(s.swapChain->GetBuffer(0, IID_PPV_ARGS(&back))) && back) {
        D3D11_TEXTURE2D_DESC desc{};
        back->GetDesc(&desc);
        if (desc.Width && desc.Height) {
            if (!m_readbackTexture || m_readbackW != (int)desc.Width || m_readbackH != (int)desc.Height) {
                D3D11_TEXTURE2D_DESC sd = desc;
                sd.Usage = D3D11_USAGE_STAGING;
                sd.BindFlags = 0;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                sd.MiscFlags = 0;
                sd.MipLevels = 1;
                sd.ArraySize = 1;
                sd.SampleDesc.Count = 1;
                sd.SampleDesc.Quality = 0;
                m_readbackTexture.Reset();
                if (SUCCEEDED(m_d3dDevice->CreateTexture2D(&sd, nullptr, &m_readbackTexture))) {
                    m_readbackW = (int)desc.Width;
                    m_readbackH = (int)desc.Height;
                } else {
                    m_readbackW = m_readbackH = 0;
                }
            }
            if (m_readbackTexture) {
                m_d3dContext->CopyResource(m_readbackTexture.Get(), back.Get());
                m_readbackPending = true;
            }
        }
    }
    return haveFrame;
}

ComPtr<ID2D1Bitmap1> Renderer::CreateLayerBitmap(int w, int h)
{
    ComPtr<ID2D1Bitmap1> bmp;
    if (!EnsureDevice() || w <= 0 || h <= 0) return bmp;
    D2D1_BITMAP_PROPERTIES1 props{};
    props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    props.dpiX = props.dpiY = 96.0f;
    props.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
    D2D1_SIZE_U sz{ (UINT32)w, (UINT32)h };
    HRESULT hr = m_d2dContext->CreateBitmap(sz, nullptr, 0, &props, &bmp);
    CheckHr(hr, L"CreateLayerBitmap");
    return bmp;
}

void Renderer::Shutdown()
{
    // 表面可能由上层在窗口销毁时先行 DestroySurface；这里统一兜底
    for (auto* s : m_surfaces) ReleaseSurfaceGpu(*s);
    m_surfaces.clear();
    ReleaseDeviceChain();
    m_wicFactory.Reset();
    m_writeFactory.Reset();
}
