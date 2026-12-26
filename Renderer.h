// Renderer.h : D3D11/DXGI flip-model/D2D1.1/DWrite/DComp 统一渲染设备管理
#pragma once

#include "framework.h"
#include <d3d11.h>
#include <dxgi1_5.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <functional>
#include <vector>

using Microsoft::WRL::ComPtr;

// 一个窗口的呈现表面：flip-model 合成交换链 + D2D 目标位图 + DComp target/visual。
// 所有设备资源由 Renderer 统一管理，禁止散落全局裸指针。
struct RenderSurface
{
    HWND hwnd = nullptr;
    ComPtr<IDXGISwapChain2> swapChain;
    ComPtr<ID2D1Bitmap1> targetBitmap;
    ComPtr<IDCompositionTarget> dcompTarget;
    ComPtr<IDCompositionVisual3> dcompVisual;
    HANDLE frameLatencyWaitable = nullptr; // IDXGISwapChain2::GetFrameLatencyWaitableObject，非拥有句柄
    bool allowTearing = false;             // 创建时是否启用了窗口模式 tearing
    int width = 0, height = 0;
};

class Renderer
{
public:
    Renderer() = default;
    ~Renderer() { Shutdown(); }
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // 创建 D3D11 硬件设备、DXGI、D2D/DWrite/WIC 工厂与 DComp 设备
    bool Initialize();
    void Shutdown();

    // 设备丢失/重置后：保存 CPU 模型不变，销毁并重建全部 GPU 资源（含各窗口表面），
    // 随后调用一次设备重建回调，由上层重建内容缓存（笔迹层/模糊缓存等）。
    // 返回 false 表示重建失败，上层应回退或记录日志。
    bool EnsureDevice();
    void SetDeviceRecreatedCallback(std::function<void()> cb) { m_onRecreated = std::move(cb); }

    // ---- 窗口表面 ----
    bool CreateSurface(HWND hwnd, int w, int h, RenderSurface& out);
    bool ResizeSurface(RenderSurface& s, int w, int h);
    void DestroySurface(RenderSurface& s);

    // ---- 绘制 ----
    // 将共享 context 指到交换链目标；返回 false 表示设备不可用（已尝试重建）
    bool BeginDraw(RenderSurface& s);
    // 结束绘制，提交 DComp（visual 透明度/偏移在同一事务中更新），按合成刷新节奏 Present(1, 0)
    HRESULT EndDrawAndPresent(RenderSurface& s, float opacity = 1.0f,
                              float offsetX = 0.0f, float offsetY = 0.0f);
    // 脏矩形呈现：仅把列出的矩形区域提交到交换链，区域外沿用上一帧后台缓冲内容，
    // 用于纯绘图这类只改动笔迹局部像素的帧，缩小每帧合成/提交范围以保证跟手性。
    HRESULT EndDrawAndPresentDirty(RenderSurface& s, const RECT* dirtyRects, int count,
                                   float opacity = 1.0f,
                                   float offsetX = 0.0f, float offsetY = 0.0f);
    // 立即上屏：Present(0,0) 绕过垂直同步，供笔迹交互帧使用。
    // 允许轻微撕裂换取最低延迟；全屏合成/动画帧仍走正常节奏。
    HRESULT EndDrawAndPresentImmediate(RenderSurface& s, const RECT* dirtyRects, int count,
                                       float opacity = 1.0f);
    // 不重绘、仅更新 visual 透明度/偏移并 Present（用于 DComp 变换驱动的纯动画帧）
    HRESULT PresentVisual(RenderSurface& s, float opacity = 1.0f,
                          float offsetX = 0.0f, float offsetY = 0.0f);
    // 结束当前 BeginDraw 周期但不 Present（随后由 PresentVisual 上送）；
    // 用于动画帧每帧重绘静态内容、避免 flip-model 后台缓冲未重绘导致闪烁
    HRESULT EndDrawOnly();

    // 图层（缓存纹理）辅助：创建可作为渲染目标的位图；绘制前后切换目标
    ComPtr<ID2D1Bitmap1> CreateLayerBitmap(int w, int h);
    void BeginLayerDraw(ID2D1Bitmap1* layer);
    bool EndLayerDraw(); // 恢复主目标由调用方随后 BeginDraw/SetTarget 处理
    // 离屏绘制结束后恢复帧开始前保存的主表面目标并重新 BeginDraw（供帧内离屏缓存复用）
    void RestoreLayerTarget();
    void ClearTarget();

    // ---- 远程控制推流：GPU 回读 ----
    // 把交换链当前后台缓冲复制到 CPU（紧排 BGRA，尺寸为交换链尺寸）。
    // captureNew=true 时在读完上一份拷贝后立即为下一次回读提交新拷贝。
    // 返回 false 表示本轮没有可用数据（拷贝还没落地），调用方跳过这一帧即可。
    bool ReadBackSurface(RenderSurface& s, std::vector<BYTE>& out, int& w, int& h, bool captureNew);
    // 是否还有已提交但尚未取走的回读结果（用于决定要不要再跑一轮推流）
    bool HasPendingReadback() const { return m_readbackPending; }
    // 已呈现帧计数：远程推流据此判断"画面没有更新"，跳过回读与编码
    UINT64 PresentSerial() const { return m_presentSerial; }

    // ---- 访问器 ----
    ID2D1DeviceContext* Ctx() const { return m_d2dContext.Get(); }
    ID3D11DeviceContext* D3DContext() const { return m_d3dContext.Get(); }
    ID2D1Factory1* D2DFactory() const { return m_d2dFactory.Get(); }
    ID2D1Device* D2DDevice() const { return m_d2dDevice.Get(); }
    IDWriteFactory* WriteFactory() const { return m_writeFactory.Get(); }
    IWICImagingFactory* WicFactory() const { return m_wicFactory.Get(); }
    IDCompositionDevice* DCompDevice() const { return m_dcompDevice.Get(); }
    IDXGIFactory2* DxgiFactory() const { return m_dxgiFactory.Get(); }
    ID3D11Device* D3DDevice() const { return m_d3dDevice.Get(); }
    bool DeviceOk() const { return m_deviceReady; }

private:
    bool CreateDeviceChain();
    void ReleaseDeviceChain();
    bool RecreateDevice();
    bool CreateSwapChainForSurface(RenderSurface& s);
    void ReleaseSurfaceGpu(RenderSurface& s);

    ComPtr<ID3D11Device> m_d3dDevice;
    ComPtr<ID3D11DeviceContext> m_d3dContext;
    ComPtr<IDXGIDevice> m_dxgiDevice;
    ComPtr<IDXGIFactory2> m_dxgiFactory;
    ComPtr<ID2D1Factory1> m_d2dFactory;
    ComPtr<ID2D1Device> m_d2dDevice;
    ComPtr<ID2D1DeviceContext> m_d2dContext;
    ComPtr<IDWriteFactory> m_writeFactory;
    ComPtr<IWICImagingFactory> m_wicFactory;
    ComPtr<IDCompositionDevice> m_dcompDevice;

    std::vector<RenderSurface*> m_surfaces; // 设备重建时一并重建的表面
    std::function<void()> m_onRecreated;
    bool m_deviceReady = false;
    bool m_inDraw = false; // 共享 context 当前是否处于 BeginDraw 周期
    ComPtr<ID2D1Image> m_mainTarget; // 进入离屏层前保存的主表面目标（帧内缓存复用后恢复）
    bool m_mainSaved = false;
    // 远程推流回读缓存
    ComPtr<ID3D11Texture2D> m_readbackTexture;
    int m_readbackW = 0, m_readbackH = 0;
    bool m_readbackPending = false;
    UINT64 m_presentSerial = 0;
};
