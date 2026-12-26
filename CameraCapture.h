// CameraCapture.h : Media Foundation 摄像头采集（展台/视频背景）
// 后台线程读取摄像头帧，转换为 BGRA 缓存在共享缓冲；渲染线程按帧取用最新画面。
#pragma once
#include <windows.h>
#include <string>
#include <vector>

class CameraCapture
{
public:
    CameraCapture();
    ~CameraCapture();
    CameraCapture(const CameraCapture&) = delete;
    CameraCapture& operator=(const CameraCapture&) = delete;

    // 打开指定序号的摄像头；失败时通过 Status() 取错误说明。重复调用先停止旧设备。
    bool Start(int deviceIndex = 0);
    void Stop();
    bool IsActive() const;

    // 取最新一帧 BGRA（每像素 4 字节，B/G/R/A，alpha=255）；无有效帧返回 false。
    // 返回 true 后指针在 ReleaseFrame() 前有效，调用方不得跨锁保留；seq 为帧序号，
    // 内容未变化时序号不变，渲染端可跳过重传。
    bool LockFrame(const unsigned char*& bgra, int& w, int& h, uint64_t& seq);
    void ReleaseFrame();

    // 仅读取最新帧序号（不取出帧内容）；无有效帧返回 false。渲染端据此判断是否有新帧，
    // 避免采集帧率低于显示刷新率时仍按显示刷新率持续全屏合成。
    bool PeekFrameSeq(uint64_t& seq);

    const std::wstring& Status() const;

    // 设备枚举（当前无设备时返回 0）
    static int DeviceCount();
    static std::wstring DeviceName(int idx);

private:
    struct Impl;
    Impl* m_impl;
};
