// Apng.cpp : APNG 解析 + WIC 逐帧条带解码 + 画布合成
#define INITGUID
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "Apng.h"
#include <wincodec.h>
#include <wrl/client.h>

#pragma comment(lib, "windowscodecs.lib")
#include <fstream>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace
{
uint32_t BE32(const unsigned char* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}
uint16_t BE16(const unsigned char* p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

uint32_t CrcTable[256];
bool CrcTableReady = false;

void InitCrcTable()
{
    for (uint32_t n = 0; n < 256; ++n) {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        CrcTable[n] = c;
    }
    CrcTableReady = true;
}

uint32_t Crc32(const unsigned char* data, size_t len)
{
    if (!CrcTableReady) InitCrcTable();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i)
        c = CrcTable[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

void AppendChunk(std::vector<unsigned char>& out, const char type[4],
                 const std::vector<unsigned char>& payload)
{
    unsigned char len[4] = {
        (unsigned char)((payload.size() >> 24) & 0xFF),
        (unsigned char)((payload.size() >> 16) & 0xFF),
        (unsigned char)((payload.size() >> 8)  & 0xFF),
        (unsigned char)( payload.size()        & 0xFF)
    };
    out.insert(out.end(), len, len + 4);
    size_t typePos = out.size();
    out.insert(out.end(), type, type + 4);
    size_t dataPos = out.size();
    out.insert(out.end(), payload.begin(), payload.end());

    unsigned char crc[4];
    uint32_t c = Crc32(out.data() + typePos, 4 + payload.size());
    crc[0] = (unsigned char)((c >> 24) & 0xFF);
    crc[1] = (unsigned char)((c >> 16) & 0xFF);
    crc[2] = (unsigned char)((c >> 8)  & 0xFF);
    crc[3] = (unsigned char)( c        & 0xFF);
    (void)dataPos;
    out.insert(out.end(), crc, crc + 4);
}
}

bool Apng::Load(const std::wstring& path, IWICImagingFactory* wic)
{
    m_ready = false;
    m_frames.clear();
    m_canvas.clear();
    m_bytes.clear();
    m_totalMs = 0.0;
    m_curFrame = -1;
    m_hasRestore = false;

    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    file.seekg(0, std::ios::end);
    std::streamoff size = file.tellg();
    if (size <= 8) return false;
    file.seekg(0, std::ios::beg);
    m_bytes.resize((size_t)size);
    if (!file.read(reinterpret_cast<char*>(m_bytes.data()), size)) return false;

    const unsigned char sig[8] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
    if (memcmp(m_bytes.data(), sig, 8) != 0) return false;

    size_t pos = 8;
    while (pos + 8 <= m_bytes.size()) {
        uint32_t len = BE32(m_bytes.data() + pos);
        if (pos + 8 + len + 4 > m_bytes.size()) break;
        const char* type = reinterpret_cast<const char*>(m_bytes.data() + pos + 4);
        size_t data = pos + 8;

        if (memcmp(type, "IHDR", 4) == 0) {
            m_w = (int)BE32(m_bytes.data() + data);
            m_h = (int)BE32(m_bytes.data() + data + 4);
        } else if (memcmp(type, "fcTL", 4) == 0) {
            Frame f;
            f.w      = (int)BE32(m_bytes.data() + data + 4);
            f.h      = (int)BE32(m_bytes.data() + data + 8);
            f.x      = (int)BE32(m_bytes.data() + data + 12);
            f.y      = (int)BE32(m_bytes.data() + data + 16);
            uint16_t num = BE16(m_bytes.data() + data + 20);
            uint16_t den = BE16(m_bytes.data() + data + 22);
            f.dispose = m_bytes[data + 24];
            f.blend   = m_bytes[data + 25];
            if (den == 0) f.delayMs = num * 10.0;
            else          f.delayMs = (double)num * 1000.0 / (double)den;
            if (f.delayMs <= 0.0) f.delayMs = 33.33;
            m_frames.push_back(std::move(f));
            m_totalMs += m_frames.back().delayMs;
        } else if (memcmp(type, "IDAT", 4) == 0) {
            if (m_frames.empty()) m_frames.push_back(Frame{});
            m_frames.back().ranges.emplace_back(data, len);
        } else if (memcmp(type, "fdAT", 4) == 0) {
            if (len >= 4) {
                if (m_frames.empty()) m_frames.push_back(Frame{});
                m_frames.back().ranges.emplace_back(data + 4, len - 4);
            }
        } else if (memcmp(type, "IEND", 4) == 0) {
            break;
        }
        pos = data + len + 4;
    }

    if (m_w <= 0 || m_h <= 0 || m_frames.empty()) return false;

    // 首帧未给几何时回填整幅画布尺寸
    for (auto& f : m_frames) {
        if (f.w <= 0) f.w = m_w;
        if (f.h <= 0) f.h = m_h;
    }

    Reset();
    m_ready = wic != nullptr;
    return m_ready;
}

void Apng::Reset()
{
    m_canvas.assign((size_t)m_w * m_h * 4, 0);
    m_curFrame = -1;
    m_hasRestore = false;
    m_restoreRegion.clear();
}

bool Apng::Advance(double elapsedMs, IWICImagingFactory* wic)
{
    if (!m_ready || m_frames.empty()) return false;

    double acc = 0.0;
    int target = 0;
    for (int i = 0; i < (int)m_frames.size(); ++i) {
        if (elapsedMs < acc + m_frames[i].delayMs) { target = i; break; }
        acc += m_frames[i].delayMs;
        target = i;
    }

    if (target == m_curFrame) return false;

    // 时间回退（重新播放）时整体复位
    if (target < m_curFrame) Reset();

    while (m_curFrame < target) {
        int next = m_curFrame + 1;
        const Frame& f = m_frames[next];

        ApplyPreviousDispose();
        SnapshotRestore(f);

        std::vector<unsigned char> strip;
        int sw = 0, sh = 0;
        if (DecodeStrip(f, strip, sw, sh, wic))
            Composite(f, strip, sw, sh);

        m_curFrame = next;
    }
    return true;
}

void Apng::ApplyPreviousDispose()
{
    if (!m_hasRestore) return;
    const Frame& p = m_restoreFrame;
    int rx = (std::max)(0, p.x);
    int ry = (std::max)(0, p.y);
    int rx2 = (std::min)(m_w, p.x + p.w);
    int ry2 = (std::min)(m_h, p.y + p.h);
    if (rx2 <= rx || ry2 <= ry) { m_hasRestore = false; return; }

    if (p.dispose == 1) {
        for (int y = ry; y < ry2; ++y)
            for (int x = rx; x < rx2; ++x) {
                unsigned char* px = &m_canvas[((size_t)y * m_w + x) * 4];
                px[0] = px[1] = px[2] = px[3] = 0;
            }
    } else if (p.dispose == 2 && !m_restoreRegion.empty()) {
        size_t i = 0;
        for (int y = ry; y < ry2; ++y)
            for (int x = rx; x < rx2; ++x, ++i) {
                unsigned char* px = &m_canvas[((size_t)y * m_w + x) * 4];
                px[0] = m_restoreRegion[i * 4 + 0];
                px[1] = m_restoreRegion[i * 4 + 1];
                px[2] = m_restoreRegion[i * 4 + 2];
                px[3] = m_restoreRegion[i * 4 + 3];
            }
    }
    m_hasRestore = false;
}

void Apng::SnapshotRestore(const Frame& f)
{
    if (f.dispose != 2) { m_hasRestore = false; return; }
    int rx = (std::max)(0, f.x);
    int ry = (std::max)(0, f.y);
    int rx2 = (std::min)(m_w, f.x + f.w);
    int ry2 = (std::min)(m_h, f.y + f.h);
    if (rx2 <= rx || ry2 <= ry) { m_hasRestore = false; return; }

    m_restoreFrame = f;
    m_restoreRegion.clear();
    for (int y = ry; y < ry2; ++y)
        for (int x = rx; x < rx2; ++x) {
            const unsigned char* px = &m_canvas[((size_t)y * m_w + x) * 4];
            m_restoreRegion.insert(m_restoreRegion.end(), px, px + 4);
        }
    m_hasRestore = true;
}

void Apng::Composite(const Frame& f, const std::vector<unsigned char>& strip, int sw, int sh)
{
    if (sw <= 0 || sh <= 0 || strip.size() < (size_t)sw * sh * 4) return;

    int rx = (std::max)(0, f.x);
    int ry = (std::max)(0, f.y);
    int rx2 = (std::min)(m_w, f.x + sw);
    int ry2 = (std::min)(m_h, f.y + sh);

    for (int y = ry; y < ry2; ++y) {
        for (int x = rx; x < rx2; ++x) {
            int sx = x - f.x;
            int sy = y - f.y;
            const unsigned char* sp = &strip[((size_t)sy * sw + sx) * 4];
            unsigned char* dp = &m_canvas[((size_t)y * m_w + x) * 4];

            if (f.blend == 0) {
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = sp[3];
            } else {
                int aS = sp[3], aD = dp[3];
                if (aS == 0) continue;
                if (aS == 255) {
                    dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255;
                } else {
                    float sa = aS / 255.f, da = aD / 255.f;
                    float oa = sa + da * (1.f - sa);
                    if (oa <= 0.f) {
                        dp[0] = dp[1] = dp[2] = dp[3] = 0;
                    } else {
                        dp[0] = (unsigned char)std::lround((sp[0] * sa + dp[0] * da * (1.f - sa)) / oa);
                        dp[1] = (unsigned char)std::lround((sp[1] * sa + dp[1] * da * (1.f - sa)) / oa);
                        dp[2] = (unsigned char)std::lround((sp[2] * sa + dp[2] * da * (1.f - sa)) / oa);
                        dp[3] = (unsigned char)std::lround(oa * 255.f);
                    }
                }
            }
        }
    }
}

bool Apng::DecodeStrip(const Frame& f, std::vector<unsigned char>& out,
                       int& outW, int& outH, IWICImagingFactory* wic)
{
    if (!wic) return false;

    // 重组一张独立 PNG：IHDR(条带尺寸) + 原帧 IDAT 数据块 + IEND
    std::vector<unsigned char> ihdr(13);
    ihdr[0] = (unsigned char)((f.w >> 24) & 0xFF);
    ihdr[1] = (unsigned char)((f.w >> 16) & 0xFF);
    ihdr[2] = (unsigned char)((f.w >> 8)  & 0xFF);
    ihdr[3] = (unsigned char)( f.w        & 0xFF);
    ihdr[4] = (unsigned char)((f.h >> 24) & 0xFF);
    ihdr[5] = (unsigned char)((f.h >> 16) & 0xFF);
    ihdr[6] = (unsigned char)((f.h >> 8)  & 0xFF);
    ihdr[7] = (unsigned char)( f.h        & 0xFF);
    ihdr[8] = 8;  // bit depth
    ihdr[9] = 6;  // RGBA
    ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;

    std::vector<unsigned char> png;
    const unsigned char sig[8] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
    size_t reserveBytes = 8 + 25 + 12; // 签名 + IHDR + IEND
    for (const auto& range : f.ranges) reserveBytes += range.second + 12;
    png.reserve(reserveBytes);
    png.insert(png.end(), sig, sig + 8);
    AppendChunk(png, "IHDR", ihdr);

    // PNG 允许连续多个 IDAT，无需先把各块压缩数据拼成一份再复制。
    // 原 IDAT 的类型/数据/CRC 可原样复用；fdAT 仅剥离 4 字节序号并重建该块。
    for (auto [off, len] : f.ranges) {
        if (off + len > m_bytes.size()) return false;
        const unsigned char lenBytes[4] = {
            (unsigned char)((len >> 24) & 0xFF), (unsigned char)((len >> 16) & 0xFF),
            (unsigned char)((len >> 8) & 0xFF), (unsigned char)(len & 0xFF)
        };
        png.insert(png.end(), lenBytes, lenBytes + 4);
        size_t typePos = png.size();
        png.insert(png.end(), { 'I', 'D', 'A', 'T' });
        png.insert(png.end(), m_bytes.begin() + off, m_bytes.begin() + off + len);

        // Load 中原始 IDAT 保留块首地址，fdAT 则记录剥离序号后的数据地址。
        bool originalIdat = off >= 12 && memcmp(m_bytes.data() + off - 4, "IDAT", 4) == 0;
        if (originalIdat) {
            png.insert(png.end(), m_bytes.begin() + off + len,
                       m_bytes.begin() + off + len + 4);
        } else {
            uint32_t crc = Crc32(png.data() + typePos, 4 + len);
            const unsigned char crcBytes[4] = {
                (unsigned char)((crc >> 24) & 0xFF), (unsigned char)((crc >> 16) & 0xFF),
                (unsigned char)((crc >> 8) & 0xFF), (unsigned char)(crc & 0xFF)
            };
            png.insert(png.end(), crcBytes, crcBytes + 4);
        }
    }
    AppendChunk(png, "IEND", {});

    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromMemory(png.data(), (DWORD)png.size()))) return false;

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr,
                                            WICDecodeMetadataCacheOnLoad, &decoder)))
        return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom)))
        return false;

    UINT w = 0, h = 0;
    conv->GetSize(&w, &h);
    if (w == 0 || h == 0) return false;
    outW = (int)w;
    outH = (int)h;
    out.resize((size_t)w * h * 4);
    WICRect rc{ 0, 0, (INT)w, (INT)h };
    if (FAILED(conv->CopyPixels(&rc, (UINT)w * 4, (UINT)out.size(), out.data())))
        return false;
    return true;
}

// ---------------- 后台预解码 ----------------
// 播放端曾按帧同步执行「PNG 重组解码(1080p) → 全画布合成 → 逐像素预乘 → 上传 GPU」，
// 60fps 的 1920×1080 APNG 单帧就要十几毫秒，全部压在渲染线程上必然掉帧。
// 现改为加载后启动一个工作线程：顺序解码合成全部帧、一次性缩放到显示尺寸、
// 烘焙透明度并预乘 Alpha，经有界队列递给渲染线程；渲染线程每帧只做一次取队列。
// 解码跟不上时播放自动减速（保持上一帧），不再拖累整体渲染帧率。

bool Apng::PrepareAsync(IWICImagingFactory* wic, int targetW, int targetH, float baseAlpha)
{
    StopAsync();
    if (!m_ready || m_frames.empty() || !wic || targetW <= 0 || targetH <= 0) return false;
    m_outW = targetW;
    m_outH = targetH;
    m_baseAlpha = baseAlpha;
    m_cancel.store(false);
    m_playIndex = -1;
    m_current = DecodedFrame{};
    m_worker = std::thread(&Apng::WorkerMain, this, wic);
    return true;
}

void Apng::StopAsync()
{
    m_cancel.store(true);
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_cvSpace.notify_all();
    }
    if (m_worker.joinable()) m_worker.join();
    std::lock_guard<std::mutex> lk(m_mtx);
    m_queue.clear();
}

void Apng::ReleaseCaches()
{
    StopAsync();
    std::lock_guard<std::mutex> lk(m_mtx);
    m_bytes.clear();       m_bytes.shrink_to_fit();
    m_canvas.clear();      m_canvas.shrink_to_fit();
    m_restoreRegion.clear(); m_restoreRegion.shrink_to_fit();
    m_current.px.clear();  m_current.px.shrink_to_fit();
    m_queue.clear();
    m_pixelPool.clear();
    m_ready = false;       // 下次需要时由 Load 重新解析
}

void Apng::WorkerMain(IWICImagingFactory* wic)
{
    // 全尺寸透明画布可能达到数十 MB，清零也放到工作线程，避免点击展开时阻塞 UI。
    Reset();
    std::vector<unsigned char> strip;
    // 整体透明度预先量化一次，像素循环只走整数运算，避免每像素浮点乘除。
    const int baseAlpha255 = (int)std::lround(std::clamp(m_baseAlpha, 0.f, 1.f) * 255.f);
    const bool noScale = (baseAlpha255 >= 255);
    for (int i = 0; i < (int)m_frames.size(); ++i) {
        if (m_cancel.load()) return;
        const Frame& f = m_frames[i];

        ApplyPreviousDispose();
        SnapshotRestore(f);

        int sw = 0, sh = 0;
        if (DecodeStrip(f, strip, sw, sh, wic))
            Composite(f, strip, sw, sh);
        m_curFrame = i;

        // 整幅画布在后台缩放到目标尺寸。
        DecodedFrame out;
        out.index = i;
        // 渲染线程消费完一帧后归还其像素容量；稳定播放时不再反复分配数百 KB/MB。
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            if (!m_pixelPool.empty()) {
                out.px = std::move(m_pixelPool.front());
                m_pixelPool.pop_front();
            }
        }
        out.px.resize((size_t)m_outW * m_outH * 4);
        ComPtr<IWICBitmap> srcBmp;
        HRESULT hr = wic->CreateBitmapFromMemory((UINT)m_w, (UINT)m_h,
                            GUID_WICPixelFormat32bppBGRA, (UINT)m_w * 4,
                            (UINT)m_canvas.size(), m_canvas.data(), &srcBmp);
        if (FAILED(hr) || !srcBmp) return;
        ComPtr<IWICBitmapScaler> scaler;
        hr = wic->CreateBitmapScaler(&scaler);
        if (FAILED(hr)) return;
        // 输出只有屏幕显示尺寸，线性滤波足够且比 Fant 少大量像素计算；
        // 低性能设备优先保证逐帧供给速度，所有缩放仍在后台线程完成。
        hr = scaler->Initialize(srcBmp.Get(), (UINT)m_outW, (UINT)m_outH,
                                WICBitmapInterpolationModeLinear);
        if (FAILED(hr)) return;
        WICRect rc{ 0, 0, (INT)m_outW, (INT)m_outH };
        hr = scaler->CopyPixels(&rc, (UINT)m_outW * 4, (UINT)out.px.size(), out.px.data());
        if (FAILED(hr)) return;

        // 预乘 Alpha 并烘焙整体透明度；全透明像素直接清零，避免无效乘法。
        for (size_t p = 0; p < out.px.size(); p += 4) {
            int a = out.px[p + 3];
            if (a == 0) {
                out.px[p + 0] = out.px[p + 1] = out.px[p + 2] = out.px[p + 3] = 0;
                continue;
            }
            if (!noScale) a = (a * baseAlpha255 + 127) / 255;
            if (a == 255) continue;
            out.px[p + 3] = (unsigned char)a;
            out.px[p + 0] = (unsigned char)((out.px[p + 0] * a + 127) / 255);
            out.px[p + 1] = (unsigned char)((out.px[p + 1] * a + 127) / 255);
            out.px[p + 2] = (unsigned char)((out.px[p + 2] * a + 127) / 255);
        }

        // 入队（有界 6 帧：足够平滑解码抖动，又不堆积内存）
        std::unique_lock<std::mutex> lk(m_mtx);
        m_cvSpace.wait(lk, [&] { return m_queue.size() < 6 || m_cancel.load(); });
        if (m_cancel.load()) return;
        m_queue.push_back(std::move(out));
    }
}

bool Apng::FetchFrame(double elapsedMs, const unsigned char*& outData, int& outW, int& outH)
{
    if (!m_ready || m_frames.empty()) return false;

    // 播放进度对应的目标帧序号
    double acc = 0.0;
    int target = 0;
    for (int i = 0; i < (int)m_frames.size(); ++i) {
        if (elapsedMs < acc + m_frames[i].delayMs) { target = i; break; }
        acc += m_frames[i].delayMs;
        target = i;
    }

    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        // 消费所有序号不超过目标帧的已就绪帧；解码落后时保持当前帧（跳帧显示）
        while (!m_queue.empty() && m_queue.front().index <= target) {
            if (!m_current.px.empty()) m_pixelPool.push_back(std::move(m_current.px));
            m_current = std::move(m_queue.front());
            m_queue.pop_front();
            changed = true;
        }
    }
    if (changed) m_cvSpace.notify_all();
    if (!changed || m_current.px.empty()) return false;
    m_playIndex = m_current.index;
    outData = m_current.px.data();
    outW = m_outW;
    outH = m_outH;
    return true;
}
