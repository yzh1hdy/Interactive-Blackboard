// Diagnostics.cpp : 轻量诊断日志与统计
#include "Diagnostics.h"
#include <cstdio>
#include <cstdarg>
#include <dxgi.h>

namespace Diag
{
    static FILE* g_log = nullptr;
    static unsigned long long g_present = 0;
    static unsigned long long g_presentErr = 0;

    void Init()
    {
        // 不创建日志文件：诊断信息仅输出到调试器（OutputDebugString），不落地 iBoard.log。
        g_log = nullptr;
    }

    void Shutdown()
    {
        if (g_log) {
            Log(L"[diag] log closed (present=%llu err=%llu)", g_present, g_presentErr);
            fclose(g_log);
            g_log = nullptr;
        }
    }

    void Log(const wchar_t* fmt, ...)
    {
        wchar_t buf[1024];
        va_list ap;
        va_start(ap, fmt);
        _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
        va_end(ap);
        OutputDebugStringW(buf);
        OutputDebugStringW(L"\n");
        if (g_log) {
            SYSTEMTIME st; GetLocalTime(&st);
            fwprintf(g_log, L"[%02d:%02d:%02d.%03d] %s\n",
                     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);
            fflush(g_log);
        }
    }

    void LogHr(const wchar_t* what, HRESULT hr)
    {
        Log(L"[hr] %s failed: 0x%08X", what, (unsigned)hr);
    }

    void OnDeviceLost(HRESULT hr)
    {
        Log(L"[device] lost/removed: 0x%08X", (unsigned)hr);
    }

    void OnDeviceRecreated(bool ok)
    {
        Log(L"[device] recreate %s", ok ? L"ok" : L"FAILED");
    }

    void OnPresent(HRESULT hr)
    {
        ++g_present;
        if (FAILED(hr)) {
            ++g_presentErr;
            if (g_presentErr <= 20 || (g_presentErr % 100) == 0)
                LogHr(L"Present", hr);
        }
    }

    unsigned long long PresentCount() { return g_present; }
    unsigned long long PresentErrorCount() { return g_presentErr; }

    bool IsDeviceRemoved(HRESULT hr)
    {
        return hr == DXGI_ERROR_DEVICE_REMOVED ||
               hr == DXGI_ERROR_DEVICE_RESET ||
               hr == DXGI_ERROR_DEVICE_HUNG ||
               hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
    }
}
