// Diagnostics.h : HRESULT 检查、设备丢失与渲染统计日志
#pragma once

#include "framework.h"
#include <string>

namespace Diag
{
    // 初始化诊断（不落地日志文件，仅 OutputDebugString 输出到调试器）
    void Init();
    void Shutdown();

    void Log(const wchar_t* fmt, ...);
    void LogHr(const wchar_t* what, HRESULT hr);

    // 设备丢失 / 重建事件计数
    void OnDeviceLost(HRESULT hr);
    void OnDeviceRecreated(bool ok);

    // Present 统计：累计提交帧数、丢弃/重建次数
    void OnPresent(HRESULT hr);
    unsigned long long PresentCount();
    unsigned long long PresentErrorCount();

    // 判断是否为设备丢失/重置类错误
    bool IsDeviceRemoved(HRESULT hr);
}

// 失败时记录日志并返回 false；调用方据此决定是否回退/重建
inline bool CheckHr(HRESULT hr, const wchar_t* what)
{
    if (SUCCEEDED(hr)) return true;
    Diag::LogHr(what, hr);
    return false;
}
