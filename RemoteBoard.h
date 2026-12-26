// RemoteBoard.h : Windows 移动热点 + 仅限热点网卡的 HTTP/WebSocket 协同服务
#pragma once

#include "framework.h"
#include <atomic>
#include <memory>
#include <string>

namespace RemoteBoard
{
    enum class NoticeKind { State, Message };

    // 由服务线程投递到主窗口。接收方负责 delete。
    struct Notice
    {
        NoticeKind kind = NoticeKind::State;
        UINT32 clientId = 0;
        std::string message;       // WebSocket 文本（UTF-8）或二进制图片上传数据
        bool binary = false;       // true 时 message 为二进制图片上传帧
        std::wstring status;
        std::wstring url;
        std::wstring ssid;
        std::wstring passphrase;
        bool active = false;
        bool ready = false;
        int clientCount = 0;
    };

    class Server
    {
    public:
        Server();
        ~Server();
        Server(const Server&) = delete;
        Server& operator=(const Server&) = delete;

        // 先开启系统移动热点，再仅绑定热点虚拟网卡；不会监听普通局域网地址。
        void Start(HWND notifyWindow, UINT notifyMessage);
        // 停止网页服务；仅当热点由本次调用开启时才关闭热点。
        void Stop();
        bool IsActive() const;
        bool IsReady() const;

        void Send(UINT32 clientId, const std::string& utf8Json);
        void SendBinary(UINT32 clientId, const std::string& bytes);
        void Broadcast(const std::string& utf8Json);

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
