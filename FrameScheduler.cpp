// FrameScheduler.cpp : QPC 时钟与帧调度
#include "FrameScheduler.h"
#include <algorithm>

namespace FrameClock
{
    static LARGE_INTEGER g_freq{ 0, 0 };
    static LARGE_INTEGER g_start{ 0, 0 };

    void Init()
    {
        if (g_freq.QuadPart == 0) {
            QueryPerformanceFrequency(&g_freq);
            QueryPerformanceCounter(&g_start);
        }
    }

    double NowMs()
    {
        if (g_freq.QuadPart == 0) Init();
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return (double)(now.QuadPart - g_start.QuadPart) * 1000.0 / (double)g_freq.QuadPart;
    }

    double NowSec()
    {
        if (g_freq.QuadPart == 0) Init();
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return (double)(now.QuadPart - g_start.QuadPart) / (double)g_freq.QuadPart;
    }
}

bool FrameScheduler::ThrottleDue() const
{
    if (m_lastPresentQpc.QuadPart == 0) return true;
    LARGE_INTEGER freq, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    double elapsedMs = (double)(now.QuadPart - m_lastPresentQpc.QuadPart) * 1000.0 / (double)freq.QuadPart;
    return elapsedMs >= m_frameMs;
}

double FrameScheduler::RemainingMs() const
{
    if (m_lastPresentQpc.QuadPart == 0) return 0.0;
    LARGE_INTEGER freq, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    double elapsedMs = (double)(now.QuadPart - m_lastPresentQpc.QuadPart) * 1000.0 / (double)freq.QuadPart;
    return std::max(0.0, m_frameMs - elapsedMs);
}

void FrameScheduler::MarkPresented()
{
    QueryPerformanceCounter(&m_lastPresentQpc);
}
