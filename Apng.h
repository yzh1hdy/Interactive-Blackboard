// Apng.h : 轻量 APNG 解析与逐帧合成（CPU 侧，设备无关）
// 仅支持常见的 RGBA8 PNG 帧；帧条通过 WIC 解码后按 fcTL 的位置/混合/处置规则
// 合成到整幅画布，播放端只需取当前画布 BGRA 上传 D2D。
#pragma once
#include <vector>
#include <deque>
#include <string>
#include <cstdint>
#include <mutex>
#include <thread>
#include <atomic>
#include <condition_variable>

struct IWICImagingFactory;

class Apng
{
public:
    Apng() = default;
    ~Apng() { StopAsync(); }

    Apng(const Apng&) = delete;
    Apng& operator=(const Apng&) = delete;

    // 读取并解析 APNG 文件；wic 用于逐帧条带解码。失败返回 false。
    bool Load(const std::wstring& path, IWICImagingFactory* wic);
    bool Ready() const { return m_ready; }

    int  Width() const  { return m_w; }
    int  Height() const { return m_h; }
    int  FrameCount() const { return (int)m_frames.size(); }
    int  PlayIndex() const { return m_playIndex; } // 当前已实际提交的帧；尚未取得首帧时为 -1
    double TotalMs() const { return m_totalMs; }

    // 后台预解码：独立线程逐帧解码/合成/缩放到目标画布尺寸，并完成
    // 预乘 Alpha 与整体透明度烘焙；渲染线程从此零解码、零缩放、零预乘开销。
    // baseAlpha：烘焙进像素的整体透明度（0..1）。
    bool PrepareAsync(IWICImagingFactory* wic, int targetW, int targetH, float baseAlpha);
    // 停止后台预解码（可重复调用，析构自动调用）
    void StopAsync();
    // 播放结束后释放 CPU 侧大缓冲（整文件字节 / 整幅画布 / 已解码帧）；下次 Load 会重新读盘
    void ReleaseCaches();
    // 渲染线程：取当前播放位置对应的已就绪帧。本帧内容变化返回 true，
    // 此时 outData/outW/outH 指向新帧（BGRA 已预乘、已烘焙透明度）；
    // 后台解码落后时保持上一帧、返回 false，绝不阻塞渲染线程。
    bool FetchFrame(double elapsedMs, const unsigned char*& outData, int& outW, int& outH);

    // 复位到透明画布、尚未播放任何帧
    void Reset();

    // 按已播放时长（毫秒）推进到对应帧；画布内容变化返回 true。
    // 超过总时长后停在最后一帧，由调用方负责结束/渐隐。
    // 注：同步解码路径（开销大），仅供无后台预解码的场景使用
    bool Advance(double elapsedMs, IWICImagingFactory* wic);

    const std::vector<unsigned char>& Canvas() const { return m_canvas; }

private:
    struct Frame
    {
        int w = 0, h = 0;
        int x = 0, y = 0;
        double delayMs = 33.33;
        int dispose = 0; // 0 不处置 1 清背景 2 恢复
        int blend   = 0; // 0 源覆盖 1 源上混合
        std::vector<std::pair<size_t, size_t>> ranges; // 在 m_bytes 中的压缩数据区间
    };
    struct DecodedFrame
    {
        int index = 0;
        std::vector<unsigned char> px; // 目标尺寸 BGRA（已预乘、已烘焙透明度）
    };

    bool DecodeStrip(const Frame& f, std::vector<unsigned char>& out,
                     int& outW, int& outH, IWICImagingFactory* wic);
    void Composite(const Frame& f, const std::vector<unsigned char>& strip, int sw, int sh);
    void ApplyPreviousDispose();
    void SnapshotRestore(const Frame& f);
    void WorkerMain(IWICImagingFactory* wic);

    std::vector<unsigned char> m_bytes;
    std::vector<Frame> m_frames;
    int  m_w = 0, m_h = 0;
    double m_totalMs = 0.0;
    bool m_ready = false;

    std::vector<unsigned char> m_canvas; // 整幅画布，直透明 BGRA
    int  m_curFrame = -1;

    // 上一帧处置=2（恢复）需要保存的区域快照
    Frame m_restoreFrame;
    std::vector<unsigned char> m_restoreRegion;
    bool m_hasRestore = false;

    // ---- 后台预解码 ----
    std::thread m_worker;
    std::mutex m_mtx;
    std::condition_variable m_cvSpace; // 队列有界，生产者等待消费
    std::deque<DecodedFrame> m_queue;
    std::deque<std::vector<unsigned char>> m_pixelPool; // 已消费帧的目标像素缓冲，循环复用避免逐帧分配
    std::atomic<bool> m_cancel{ false };
    int m_outW = 0, m_outH = 0;
    float m_baseAlpha = 1.f;
    // 消费端当前帧（仅渲染线程访问）
    int m_playIndex = -1;
    DecodedFrame m_current;
};
