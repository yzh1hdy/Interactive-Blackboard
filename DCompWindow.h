// DCompWindow.h : 基于 UIAccess 的超级置顶与 Z-order 统一管理
#pragma once

#include "framework.h"
#include <vector>

// UIAccess 超级置顶说明：
// 1. app.manifest 声明 uiAccess="true"（level 仍为 asInvoker，不强制要求管理员运行）；
// 2. exe 必须由受信任的代码签名证书签名，且位于 Program Files / System32 等安全目录，
//    系统才会在进程令牌中授予 TokenUIAccess（绕过 UIPI 对不同完整性级别窗口 Z 序的限制）；
// 3. 在获得 UIAccess 的基础上，通过 WinEventHook（前台切换 / 外部窗口 Z 序重排）+ 2 秒兜底定时器
//    触发 Repair()，按序对自身窗口 SetWindowPos(HWND_TOPMOST)，稳定压过其他第三方 TOPMOST 窗口。
// 4. 边界：安全桌面（UAC 提权弹窗 / 锁屏界面）与独占全屏（DXGI Exclusive）不属于普通桌面 Z 序，
//    任何桌面窗口均无法覆盖其上；普通窗口（含管理员权限进程的 TOPMOST 窗口）均可压制。

class ZOrderManager
{
public:
    // 注册需要保持顶层的窗口，数组顺序即层级从低到高（最后注册的最上层）。
    // 主窗口与展开按钮统一注册，修复时按序 SetWindowPos，避免主窗盖住按钮。
    void Register(HWND hwnd) { m_hwnds.push_back(hwnd); }
    void Unregister(HWND hwnd);

    bool Install(HWND owner, UINT repairMessage);
    void Uninstall();

    // 在 UI 线程执行一次置顶修复（幂等）：跳过已销毁/隐藏的自身窗口，
    // 始终带 SWP_NOACTIVATE，不抢焦点。
    void Repair();

    // 当前进程是否真正拿到了 UIAccess 令牌（签名 + 安全目录同时满足才为 true）。
    static bool HasUiAccessToken();
    // 当前 exe 是否位于 UIAccess 要求的安全目录。
    static bool IsInSecureLocation();

private:
    static void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd,
                                      LONG idObject, LONG idChild,
                                      DWORD idEventThread, DWORD msEventTime);
    void PlaceAtTopOfTopmost(HWND hwnd);

    std::vector<HWND> m_hwnds;
    HWND m_owner = nullptr;
    UINT m_repairMsg = 0;
    HWINEVENTHOOK m_hook = nullptr;
    HWINEVENTHOOK m_hookReorder = nullptr;
    volatile LONG m_repairPending = 0;
};
