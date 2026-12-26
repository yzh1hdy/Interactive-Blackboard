// CameraCapture.cpp : Media Foundation 摄像头采集实现
#include "CameraCapture.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wrl/client.h>

#include <mutex>
#include <thread>
#include <vector>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

using Microsoft::WRL::ComPtr;

struct CameraCapture::Impl
{
    std::mutex frameMutex;
    std::vector<unsigned char> frame;
    int frameW = 0;
    int frameH = 0;

    std::wstring status;
    std::atomic<bool> active{ false };
    std::atomic<bool> stop{ false };
    std::thread worker;
    uint64_t frameSeq = 0;

    ComPtr<IMFSourceReader> reader;
    ComPtr<IMFMediaSource> mediaSource;
    ComPtr<IMFActivate> activate;
    bool mfStarted = false;
};

namespace
{
    inline int ClampByte(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

    // 枚举视频采集设备；调用方负责释放返回的 activate 数组
    HRESULT EnumerateCaptures(IMFActivate*** outActs, UINT32* outCount)
    {
        *outActs = nullptr;
        *outCount = 0;
        ComPtr<IMFAttributes> attrs;
        HRESULT hr = MFCreateAttributes(&attrs, 1);
        if (FAILED(hr)) return hr;
        attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                       MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        return MFEnumDeviceSources(attrs.Get(), outActs, outCount);
    }
}

CameraCapture::CameraCapture() : m_impl(new Impl) {}

CameraCapture::~CameraCapture()
{
    Stop();
    delete m_impl;
}

bool CameraCapture::IsActive() const { return m_impl->active.load(); }

const std::wstring& CameraCapture::Status() const { return m_impl->status; }

int CameraCapture::DeviceCount()
{
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    bool started = false;
    if (MFStartup(MF_VERSION, MFSTARTUP_LITE) == S_OK) started = true;
    HRESULT hr = EnumerateCaptures(&acts, &n);
    if (acts) {
        for (UINT32 i = 0; i < n; ++i) if (acts[i]) acts[i]->Release();
        CoTaskMemFree(acts);
    }
    if (started) MFShutdown();
    return SUCCEEDED(hr) ? (int)n : 0;
}

std::wstring CameraCapture::DeviceName(int idx)
{
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    bool started = false;
    if (MFStartup(MF_VERSION, MFSTARTUP_LITE) == S_OK) started = true;
    std::wstring name;
    if (SUCCEEDED(EnumerateCaptures(&acts, &n)) && acts && idx >= 0 && idx < (int)n) {
        LPWSTR label = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(acts[idx]->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &label, &len))) {
            name = label ? label : L"";
            CoTaskMemFree(label);
        }
    }
    if (acts) {
        for (UINT32 i = 0; i < n; ++i) if (acts[i]) acts[i]->Release();
        CoTaskMemFree(acts);
    }
    if (started) MFShutdown();
    return name;
}

bool CameraCapture::Start(int deviceIndex)
{
    Stop();

    // 设备枚举同样依赖 MF 运行时，必须先初始化再枚举
    if (!m_impl->mfStarted) {
        if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
            m_impl->status = L"媒体基础初始化失败";
            return false;
        }
        m_impl->mfStarted = true;
    }

    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    HRESULT hr = EnumerateCaptures(&acts, &n);
    if (FAILED(hr) || n == 0) {
        m_impl->status = L"未检测到摄像头";
        return false;
    }
    if (deviceIndex < 0 || deviceIndex >= (int)n) deviceIndex = 0;
    m_impl->activate = acts[deviceIndex];
    for (UINT32 i = 0; i < n; ++i) {
        if (i != (UINT32)deviceIndex && acts[i]) acts[i]->Release();
    }
    CoTaskMemFree(acts);

    m_impl->stop.store(false);
    m_impl->active.store(true);
    m_impl->status = L"- 正在请求摄像头权限 -";
    m_impl->worker = std::thread([this]() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);

        ComPtr<IMFSourceReader> reader;
        ComPtr<IMFMediaSource> source;
        HRESULT hr = m_impl->activate->ActivateObject(IID_PPV_ARGS(source.GetAddressOf()));
        if (FAILED(hr)) {
            m_impl->status = L"无法打开摄像头";
            m_impl->active.store(false);
            CoUninitialize();
            return;
        }
        hr = MFCreateSourceReaderFromMediaSource(source.Get(), nullptr, &reader);
        if (FAILED(hr)) {
            m_impl->status = L"无法打开摄像头";
            m_impl->active.store(false);
            CoUninitialize();
            return;
        }
        m_impl->mediaSource = source;
        m_impl->reader = reader;

        reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

        // 枚举源端支持的媒体类型，按面积挑出最大分辨率；优先原生可直接解码的格式。
        // MJPG 也纳入候选：SourceReader 协商到 RGB32 时内部解码，拿到摄像头最高分辨率。
        ComPtr<IMFMediaType> bestNative;
        GUID bestSubtype = GUID_NULL;
        UINT32 bestW = 0, bestH = 0;
        UINT32 bestNum = 0, bestDen = 0;
        uint64_t bestScore = 0;
        for (UINT32 i = 0; ; ++i) {
            ComPtr<IMFMediaType> mt;
            HRESULT ghr = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, &mt);
            if (ghr == MF_E_NO_MORE_TYPES) break;
            if (FAILED(ghr) || !mt) continue;
            GUID sub = GUID_NULL;
            UINT32 w = 0, h = 0;
            mt->GetGUID(MF_MT_SUBTYPE, &sub);
            MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &w, &h);
            if (w == 0 || h == 0) continue;
            bool direct = sub == MFVideoFormat_RGB32 || sub == MFVideoFormat_ARGB32 ||
                          sub == MFVideoFormat_RGB24  || sub == MFVideoFormat_NV12 ||
                          sub == MFVideoFormat_YUY2;
            uint64_t area = (uint64_t)w * h;
            // 原生未压缩优先；同面积下优先高帧率
            uint64_t score = direct ? area * 2 : area;
            UINT32 fn = 0, fd = 1;
            MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &fn, &fd);
            if (fd == 0) fd = 1;
            if (score > bestScore) {
                bestScore = score;
                bestNative = mt;
                bestSubtype = sub;
                bestW = w;
                bestH = h;
                bestNum = fn;
                bestDen = fd;
            }
        }

        if (bestW == 0) {
            m_impl->status = L"摄像头无可用画面格式";
            m_impl->active.store(false);
            CoUninitialize();
            return;
        }

        // 首选让 SourceReader 转换到 RGB32（带颜色/压缩解码），并要求最大分辨率与最高帧率；
        // 协商失败则回退到源端原生类型。
        bool negotiatedRgb = false;
        if (bestW > 0 && bestH > 0) {
            ComPtr<IMFMediaType> outType;
            if (SUCCEEDED(MFCreateMediaType(&outType))) {
                outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
                MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, bestW, bestH);
                if (bestNum && bestDen)
                    MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, bestNum, bestDen);
                if (SUCCEEDED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                                          nullptr, outType.Get())))
                    negotiatedRgb = true;
            }
        }
        if (!negotiatedRgb && bestNative) {
            reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                        nullptr, bestNative.Get());
        }
        (void)bestSubtype;

        while (!m_impl->stop.load()) {
            DWORD streamIdx = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
                                    &streamIdx, &flags, &ts, &sample);
            if (FAILED(hr)) {
                m_impl->status = L"读取摄像头画面失败";
                break;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
            if (!sample) continue;

            ComPtr<IMFMediaType> curType;
            GUID subtype = GUID_NULL;
            UINT32 cw = 0, ch = 0;
            if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curType))) {
                curType->GetGUID(MF_MT_SUBTYPE, &subtype);
                MFGetAttributeSize(curType.Get(), MF_MT_FRAME_SIZE, &cw, &ch);
            }
            if (cw == 0 || ch == 0) continue;

            ComPtr<IMFMediaBuffer> buffer;
            if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) continue;

            BYTE* data = nullptr;
            DWORD maxLen = 0, curLen = 0;
            if (FAILED(buffer->Lock(&data, &maxLen, &curLen)) || !data) continue;

            std::vector<unsigned char> bgra((size_t)cw * ch * 4);

            // 行步长（可能按 16 字节对齐），以媒体类型声明为准；缺失时按字节宽推算
            LONG stride = 0;
            curType->GetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32*)&stride);

            if (subtype == MFVideoFormat_RGB32 || subtype == MFVideoFormat_ARGB32) {
                if (stride <= 0) stride = (LONG)cw * 4;
                // 先整体置 alpha=255（RGB 随后按行 memcpy 覆盖），去掉逐像素写 alpha 的循环
                memset(bgra.data(), 255, bgra.size());
                for (UINT32 y = 0; y < ch; ++y) {
                    const BYTE* src = data + (size_t)y * std::abs(stride);
                    unsigned char* dst = bgra.data() + (size_t)y * cw * 4;
                    memcpy(dst, src, cw * 4);
                }
            } else if (subtype == MFVideoFormat_RGB24) {
                if (stride <= 0) stride = (LONG)cw * 3;
                for (UINT32 y = 0; y < ch; ++y) {
                    const BYTE* src = data + (size_t)y * std::abs(stride);
                    unsigned char* dst = bgra.data() + (size_t)y * cw * 4;
                    for (UINT32 x = 0; x < cw; ++x) {
                        dst[x * 4 + 0] = src[x * 3 + 0];
                        dst[x * 4 + 1] = src[x * 3 + 1];
                        dst[x * 4 + 2] = src[x * 3 + 2];
                        dst[x * 4 + 3] = 255;
                    }
                }
            } else if (subtype == MFVideoFormat_YUY2) {
                if (stride <= 0) stride = (LONG)cw * 2;
                for (UINT32 y = 0; y < ch; ++y) {
                    const BYTE* src = data + (size_t)y * std::abs(stride);
                    unsigned char* dst = bgra.data() + (size_t)y * cw * 4;
                    for (UINT32 x = 0; x < cw; x += 2) {
                        int Y0 = src[x * 2 + 0], U = src[x * 2 + 1];
                        int Y1 = src[x * 2 + 2], V = src[x * 2 + 3];
                        for (int k = 0; k < 2 && x + k < cw; ++k) {
                            int Y = k == 0 ? Y0 : Y1;
                            int C = Y - 16, D = U - 128, E = V - 128;
                            int R = ClampByte((298 * C + 409 * E + 128) >> 8);
                            int G = ClampByte((298 * C - 100 * D - 208 * E + 128) >> 8);
                            int B = ClampByte((298 * C + 516 * D + 128) >> 8);
                            unsigned char* px = dst + (x + k) * 4;
                            px[0] = (unsigned char)B;
                            px[1] = (unsigned char)G;
                            px[2] = (unsigned char)R;
                            px[3] = 255;
                        }
                    }
                }
            } else if (subtype == MFVideoFormat_MJPG) {
                // MJPEG 压缩帧暂不解码：跳过，等待 SourceReader 协商出原始格式
                buffer->Unlock();
                continue;
            } else {
                // 默认按 NV12 处理：Y 平面 + 交错 UV 平面，步长以类型声明为准
                LONG yStride = stride > 0 ? stride : (LONG)cw;
                const BYTE* yPlane = data;
                const BYTE* uvPlane = data + (size_t)yStride * ch;
                for (UINT32 y = 0; y < ch; ++y) {
                    unsigned char* dst = bgra.data() + (size_t)y * cw * 4;
                    for (UINT32 x = 0; x < cw; ++x) {
                        int Y = yPlane[(size_t)y * yStride + x];
                        int U = uvPlane[((size_t)(y / 2) * yStride) + (x & ~1) + 0];
                        int V = uvPlane[((size_t)(y / 2) * yStride) + (x & ~1) + 1];
                        int C = Y - 16, D = U - 128, E = V - 128;
                        int R = ClampByte((298 * C + 409 * E + 128) >> 8);
                        int G = ClampByte((298 * C - 100 * D - 208 * E + 128) >> 8);
                        int B = ClampByte((298 * C + 516 * D + 128) >> 8);
                        dst[x * 4 + 0] = (unsigned char)B;
                        dst[x * 4 + 1] = (unsigned char)G;
                        dst[x * 4 + 2] = (unsigned char)R;
                        dst[x * 4 + 3] = 255;
                    }
                }
            }

            buffer->Unlock();

            {
                std::lock_guard<std::mutex> lk(m_impl->frameMutex);
                m_impl->frame.swap(bgra);
                m_impl->frameW = (int)cw;
                m_impl->frameH = (int)ch;
                ++m_impl->frameSeq;
            }
        }

        CoUninitialize();
        m_impl->active.store(false);
    });

    return true;
}

void CameraCapture::Stop()
{
    if (!m_impl) return;
    m_impl->stop.store(true);
    if (m_impl->reader) m_impl->reader->Flush(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    if (m_impl->worker.joinable()) m_impl->worker.join();

    m_impl->reader.Reset();
    m_impl->mediaSource.Reset();
    m_impl->activate.Reset();
    {
        std::lock_guard<std::mutex> lk(m_impl->frameMutex);
        m_impl->frame.clear();
        m_impl->frameW = 0;
        m_impl->frameH = 0;
    }
    m_impl->active.store(false);

    if (m_impl->mfStarted) {
        MFShutdown();
        m_impl->mfStarted = false;
    }
}

bool CameraCapture::LockFrame(const unsigned char*& bgra, int& w, int& h, uint64_t& seq)
{
    bgra = nullptr;
    w = h = 0;
    seq = 0;
    if (!m_impl->active.load()) return false;
    m_impl->frameMutex.lock();
    if (m_impl->frame.empty()) {
        m_impl->frameMutex.unlock();
        return false;
    }
    bgra = m_impl->frame.data();
    w = m_impl->frameW;
    h = m_impl->frameH;
    seq = m_impl->frameSeq;
    return true;
}

void CameraCapture::ReleaseFrame()
{
    m_impl->frameMutex.unlock();
}

bool CameraCapture::PeekFrameSeq(uint64_t& seq)
{
    seq = 0;
    if (!m_impl->active.load()) return false;
    std::lock_guard<std::mutex> lk(m_impl->frameMutex);
    if (m_impl->frame.empty()) return false;
    seq = m_impl->frameSeq;
    return true;
}
