// DCompWindow.cpp : 基于 UIAccess 的置顶关系统一管理实现
#include "DCompWindow.h"
#include <algorithm>
#include <string>
#include <cwchar>

#pragma comment(lib, "advapi32.lib")

namespace
{
    bool StartsWithPath(const std::wstring& path, std::wstring dir)
    {
        while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
        if (dir.empty()) return false;
        dir.push_back(L'\\');
        return path.size() >= dir.size() &&
               _wcsnicmp(path.c_str(), dir.c_str(), dir.size()) == 0;
    }

    // 系统任务栏与 MyDockFinder 顶层组件（顶部菜单栏 24px、Dock 栏、图标层等）。
    bool IsShellOrDockWindow(HWND w)
    {
        wchar_t cls[64] = {};
        if (!GetClassNameW(w, cls, _countof(cls))) return false;
        if (_wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
            _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0)
            return true;
        return _wcsnicmp(cls, L"MyDock", 6) == 0 ||
               _wcsnicmp(cls, L"MyFinder", 8) == 0;
    }

    // 仅靠 SetWindowPos(HWND_TOPMOST) 在无 UIAccess 令牌时常被系统放到任务栏等既有
    // TOPMOST 窗口之下，看起来就像主窗仍被工作区/任务栏裁剪。这里显式把主窗插到
    // Z 序最高的任务栏 / MyDockFinder 可见窗口正上方（hWndInsertAfter 语义为
    // “位于锚点窗口下方”，因此取 GW_HWNDPREV 作为锚点）。
    void RaiseAboveShellAndDock(HWND hwnd)
    {
        if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return;
        RECT rc{};
        if (!GetWindowRect(hwnd, &rc)) return;

        HWND highestCompetitor = nullptr;
        for (HWND w = GetWindow(GetDesktopWindow(), GW_CHILD); w; w = GetWindow(w, GW_HWNDNEXT)) {
            if (w == hwnd || !IsWindowVisible(w) || IsIconic(w)) continue;
            if (!IsShellOrDockWindow(w)) continue;
            RECT wr{};
            if (!GetWindowRect(w, &wr) || wr.right <= wr.left || wr.bottom <= wr.top) continue;
            RECT overlap{};
            if (IntersectRect(&overlap, &rc, &wr)) {
                highestCompetitor = w; // 自顶向下遍历，首个命中即 Z 序最高者
                break;
            }
        }
        if (!highestCompetitor) return;

        HWND anchor = GetWindow(highestCompetitor, GW_HWNDPREV);
        if (anchor == hwnd) return; // 已紧贴最高竞品上方
        if (anchor) {
            SetWindowPos(hwnd, anchor, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        } else {
            // 竞品已位于整个 Z 序最顶端：直接用 HWND_TOP 压到其上方
            SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
}

bool ZOrderManager::HasUiAccessToken()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD uiAccess = 0;
    DWORD returned = 0;
    BOOL ok = GetTokenInformation(token, TokenUIAccess, &uiAccess, sizeof(uiAccess), &returned);
    CloseHandle(token);
    return ok && uiAccess != 0;
}

bool ZOrderManager::IsInSecureLocation()
{
    wchar_t modulePath[MAX_PATH * 4] = {};
    DWORD len = GetModuleFileNameW(nullptr, modulePath, _countof(modulePath));
    if (!len) return false;
    std::wstring path(modulePath, len);

    const wchar_t* envNames[] = { L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramW6432" };
    for (const wchar_t* name : envNames) {
        wchar_t dir[MAX_PATH] = {};
        DWORD n = GetEnvironmentVariableW(name, dir, _countof(dir));
        if (n && n < _countof(dir) && StartsWithPath(path, dir)) return true;
    }

    wchar_t sysDir[MAX_PATH] = {};
    UINT sn = GetSystemDirectoryW(sysDir, _countof(sysDir));
    if (sn && sn < _countof(sysDir) && StartsWithPath(path, sysDir)) return true;
    return false;
}

void ZOrderManager::Unregister(HWND hwnd)
{
    auto it = std::find(m_hwnds.begin(), m_hwnds.end(), hwnd);
    if (it != m_hwnds.end()) m_hwnds.erase(it);
}

bool ZOrderManager::Install(HWND owner, UINT repairMessage)
{
    Uninstall();
    m_owner = owner;
    m_repairMsg = repairMessage;

    // WINEVENT_OUTOFCONTEXT：回调不注入其他进程；WINEVENT_SKIPOWNPROCESS：忽略本进程自身 Z 序变化，
    // 避免 Repair() 触发的事件再次触发 Repair() 造成自激循环。
    constexpr DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    m_hook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                             nullptr, WinEventProc, 0, 0, flags);
    m_hookReorder = SetWinEventHook(EVENT_OBJECT_REORDER, EVENT_OBJECT_REORDER,
                                    nullptr, WinEventProc, 0, 0, flags);

    bool uiAccess = HasUiAccessToken();
    bool securePath = IsInSecureLocation();
    std::wstring msg = L"[iBoard] ZOrderManager Install: TokenUIAccess=";
    msg += uiAccess ? L"1" : L"0";
    msg += L", SecureLocation=";
    msg += securePath ? L"1" : L"0";
    if (!uiAccess) {
        msg += L"（请运行 Setup-UIAccess.ps1 并启动 C:\\Program Files\\iBoard\\iBoard.exe）";
    }
    msg += L"\n";
    OutputDebugStringW(msg.c_str());
    return (m_hook != nullptr) || (m_hookReorder != nullptr);
}

void ZOrderManager::Uninstall()
{
    if (m_hook) {
        UnhookWinEvent(m_hook);
        m_hook = nullptr;
    }
    if (m_hookReorder) {
        UnhookWinEvent(m_hookReorder);
        m_hookReorder = nullptr;
    }
    InterlockedExchange(&m_repairPending, 0);
    m_owner = nullptr;
}

void CALLBACK ZOrderManager::WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd,
                                          LONG idObject, LONG idChild,
                                          DWORD, DWORD)
{
    // 回调必须极轻：只投递一次合并后的修复请求，不在此执行 SetWindowPos / 渲染。
    extern ZOrderManager* g_zorderInstance;
    if (event != EVENT_SYSTEM_FOREGROUND && event != EVENT_OBJECT_REORDER) return;
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;
    if (!hwnd || !IsWindow(hwnd)) return;
    ZOrderManager* self = g_zorderInstance;
    if (!self || !self->m_owner) return;

    if (InterlockedCompareExchange(&self->m_repairPending, 1, 0) == 0) {
        if (!PostMessage(self->m_owner, self->m_repairMsg, 0, 0))
            InterlockedExchange(&self->m_repairPending, 0);
    }
}

void ZOrderManager::PlaceAtTopOfTopmost(HWND hwnd)
{
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (!(ex & WS_EX_TOPMOST)) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | WS_EX_TOPMOST);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    // UIAccess 令牌使此调用对其他高完整性级别 / 其他 TOPMOST 窗口同样生效；
    // 每次设为 HWND_TOPMOST 会把窗口推到当前 TOPMOST 组的顶端，按顺序调用即可保持组内顺序。
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void ZOrderManager::Repair()
{
    InterlockedExchange(&m_repairPending, 0);
    if (m_hwnds.empty()) return;

    // 收集本进程其余可见 TOPMOST 覆盖窗（穿透输入覆盖窗、退出密码键盘等），
    // 防止主窗重新置顶后把这些覆盖窗压到下面。
    std::vector<HWND> extraTopmost;
    DWORD pid = GetCurrentProcessId();
    HWND desktop = GetDesktopWindow();
    for (HWND w = GetWindow(desktop, GW_CHILD); w; w = GetWindow(w, GW_HWNDNEXT)) {
        DWORD wpid = 0;
        GetWindowThreadProcessId(w, &wpid);
        if (wpid != pid || !IsWindowVisible(w)) continue;
        if (std::find(m_hwnds.begin(), m_hwnds.end(), w) != m_hwnds.end()) continue;
        if (GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_TOPMOST)
            extraTopmost.push_back(w);
    }

    // 顺序：主窗（m_hwnds[0]）→ 其他本进程 TOPMOST 覆盖窗 → 展开按钮等后续注册窗口。
    if (!m_hwnds.empty()) {
        PlaceAtTopOfTopmost(m_hwnds[0]);
        RaiseAboveShellAndDock(m_hwnds[0]);
    }
    for (HWND w : extraTopmost) PlaceAtTopOfTopmost(w);
    for (size_t i = 1; i < m_hwnds.size(); ++i) PlaceAtTopOfTopmost(m_hwnds[i]);
}
