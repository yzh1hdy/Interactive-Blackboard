// RemoteBoard.cpp : 系统移动热点、限定热点网卡的 HTTP 服务与 RFC6455 WebSocket
#include "RemoteBoard.h"

#include <WinSock2.h>
#include <WS2tcpip.h>
#include <iphlpapi.h>
#include <windows.foundation.h>
#include <windows.networking.connectivity.h>
#include <windows.networking.networkoperators.h>
#include <wrl.h>
#include <netfw.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cwctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "runtimeobject.lib")
#pragma comment(lib, "oleaut32.lib")

using Microsoft::WRL::ComPtr;
using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::Networking::Connectivity;
using namespace ABI::Windows::Networking::NetworkOperators;

namespace RemoteBoard
{
namespace
{
    constexpr UINT16 kFirstPort = 8080;
    constexpr UINT16 kLastPort = 8089;
    // 协同展台允许直接上传原始照片；单帧上限 32 MiB，网页端会在发送前再限制文件大小。
    constexpr size_t kMaxWebSocketMessage = 32 * 1024 * 1024;
    constexpr wchar_t kFirewallRuleName[] = L"iBoard 热点协同";

    struct WsaSession
    {
        WsaSession() { WSAStartup(MAKEWORD(2, 2), &data); }
        ~WsaSession() { WSACleanup(); }
        WSADATA data{};
    } g_wsa;

    std::wstring ModuleDir()
    {
        std::vector<wchar_t> path(32768);
        DWORD n = GetModuleFileNameW(nullptr, path.data(), (DWORD)path.size());
        std::wstring p(path.data(), n);
        size_t slash = p.find_last_of(L"\\/");
        return slash == std::wstring::npos ? L"." : p.substr(0, slash);
    }

    std::string LoadRemotePage()
    {
        std::ifstream f(ModuleDir() + L"\\resources\\remote.html", std::ios::binary);
        if (!f) return {};
        return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }

    std::wstring UrlDecode(const std::string& s)
    {
        std::string bytes;
        bytes.reserve(s.size());
        auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '%' && i + 2 < s.size() && hex(s[i + 1]) >= 0 && hex(s[i + 2]) >= 0) {
                bytes.push_back((char)(hex(s[i + 1]) * 16 + hex(s[i + 2]))); i += 2;
            } else bytes.push_back(s[i]);
        }
        if (bytes.empty()) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), (int)bytes.size(), nullptr, 0);
        std::wstring out((size_t)n, L'\0');
        if (n) MultiByteToWideChar(CP_UTF8, 0, bytes.data(), (int)bytes.size(), out.data(), n);
        return out;
    }

    std::string Lower(std::string s);
    std::wstring Lower(std::wstring s);

    std::string ContentType(const std::wstring& path)
    {
        size_t dot = path.find_last_of(L'.');
        std::wstring ext = dot == std::wstring::npos ? L"" : Lower(path.substr(dot));
        if (ext == L".html") return "text/html; charset=utf-8";
        if (ext == L".css") return "text/css; charset=utf-8";
        if (ext == L".js") return "application/javascript; charset=utf-8";
        if (ext == L".png") return "image/png";
        if (ext == L".jpg" || ext == L".jpeg") return "image/jpeg";
        if (ext == L".bmp") return "image/bmp";
        if (ext == L".svg") return "image/svg+xml";
        if (ext == L".woff") return "font/woff";
        if (ext == L".woff2") return "font/woff2";
        return "application/octet-stream";
    }

    std::string LoadRemoteAsset(const std::string& target, std::string& mime)
    {
        std::string clean = target.substr(0, target.find_first_of("?#"));
        if (clean.empty() || clean == "/" || clean == "/remote.html") {
            mime = "text/html; charset=utf-8";
            return LoadRemotePage();
        }
        std::wstring relative = UrlDecode(clean);
        if (relative.empty() || relative.front() != L'/' || relative.find(L"..") != std::wstring::npos ||
            relative.find(L'\\') != std::wstring::npos || relative.find(L':') != std::wstring::npos ||
            relative.find(L'\0') != std::wstring::npos) return {};
        std::wstring path;
        if (relative.compare(0, 7, L"/album/") == 0) {
            // 只暴露主机相册中的单个图片文件，不允许继续进入子目录。
            std::wstring name = relative.substr(7);
            if (name.empty() || name.find(L'/') != std::wstring::npos) return {};
            path = ModuleDir() + L"\\album\\" + name;
        } else {
            path = ModuleDir() + L"\\resources\\remote" + relative;
        }
        mime = ContentType(path);
        std::ifstream f(path, std::ios::binary);
        if (!f) return {};
        return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }

    bool SendAll(SOCKET s, const void* data, int length);

    // 相册原图可能达到数十 MB：不能像普通网页资源那样整包读进 string 再复制成响应字符串。
    // 这里按固定块流式发送，内存占用恒定，同时避免多个终端同时打开相册时反复申请大块内存。
    bool SendAlbumAsset(SOCKET s, const std::wstring& path)
    {
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f) return false;
        std::streamoff remaining = f.tellg();
        if (remaining <= 0) return false;
        f.seekg(0, std::ios::beg);
        std::ostringstream header;
        header << "HTTP/1.1 200 OK\r\nContent-Type: " << ContentType(path) << "\r\n"
               << "Cache-Control: public, max-age=3600\r\nX-Content-Type-Options: nosniff\r\n"
               << "Content-Length: " << remaining << "\r\nConnection: close\r\n\r\n";
        const std::string h = header.str();
        if (!SendAll(s, h.data(), (int)h.size())) return false;
        char buf[64 * 1024];
        while (remaining > 0) {
            const int chunk = (int)(std::min)(remaining, (std::streamoff)sizeof(buf));
            f.read(buf, chunk);
            if (f.gcount() != chunk) return false;
            if (!SendAll(s, buf, chunk)) return false;
            remaining -= chunk;
        }
        return true;
    }

    // 与 LoadRemoteAsset 一致的相册路径校验，供流式发送前复用。
    std::wstring AlbumAssetPath(const std::string& target)
    {
        std::string clean = target.substr(0, target.find_first_of("?#"));
        std::wstring relative = UrlDecode(clean);
        if (relative.compare(0, 7, L"/album/") != 0) return {};
        if (relative.find(L"..") != std::wstring::npos ||
            relative.find(L'\\') != std::wstring::npos ||
            relative.find(L':') != std::wstring::npos ||
            relative.find(L'\0') != std::wstring::npos) return {};
        std::wstring name = relative.substr(7);
        if (name.empty() || name.find(L'/') != std::wstring::npos) return {};
        // 只允许相册实际使用的图片扩展名，避免暴露落盘过程中的 .part 临时文件。
        std::wstring lower = name;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](wchar_t c) { return (wchar_t)std::towlower(c); });
        size_t dot = lower.rfind(L'.');
        if (dot == std::wstring::npos) return {};
        std::wstring ext = lower.substr(dot);
        if (ext != L".jpg" && ext != L".jpeg" && ext != L".png" && ext != L".bmp") return {};
        return ModuleDir() + L"\\album\\" + name;
    }

    std::string Lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
        return s;
    }

    std::wstring Lower(std::wstring s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return (wchar_t)std::towlower(c); });
        return s;
    }

    std::string Trim(std::string s)
    {
        size_t a = 0, b = s.size();
        while (a < b && std::isspace((unsigned char)s[a])) ++a;
        while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
        return s.substr(a, b - a);
    }

    bool SendAll(SOCKET s, const void* data, int length)
    {
        const char* p = static_cast<const char*>(data);
        // SO_SNDTIMEO 生效时，热点网络瞬时拥塞会让 send 返回 WSAETIMEDOUT。
        // 这类错误不代表连接已断，直接放弃会把该终端的 WebSocket 误杀，
        // 正在上传的图片帧随之丢失（表现为「部分图片上传不了」），故做有限重试。
        int retries = 20;
        while (length > 0) {
            int n = send(s, p, length, 0);
            if (n > 0) { p += n; length -= n; retries = 20; continue; }
            if (n == 0) return false;
            const int err = WSAGetLastError();
            if ((err == WSAETIMEDOUT || err == WSAEWOULDBLOCK) && retries-- > 0) continue;
            return false;
        }
        return true;
    }

    bool RecvAll(SOCKET s, BYTE* data, int length)
    {
        while (length > 0) {
            int n = recv(s, reinterpret_cast<char*>(data), length, 0);
            if (n <= 0) return false;
            data += n;
            length -= n;
        }
        return true;
    }

    // 小型 SHA-1，仅用于 WebSocket 握手，避免引入额外库。
    std::array<BYTE, 20> Sha1(const std::string& input)
    {
        std::vector<BYTE> msg(input.begin(), input.end());
        uint64_t bits = (uint64_t)msg.size() * 8;
        msg.push_back(0x80);
        while ((msg.size() & 63) != 56) msg.push_back(0);
        for (int i = 7; i >= 0; --i) msg.push_back((BYTE)(bits >> (i * 8)));
        uint32_t h0 = 0x67452301, h1 = 0xefcdab89, h2 = 0x98badcfe,
                 h3 = 0x10325476, h4 = 0xc3d2e1f0;
        auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
        for (size_t off = 0; off < msg.size(); off += 64) {
            uint32_t w[80]{};
            for (int i = 0; i < 16; ++i) {
                const BYTE* p = msg.data() + off + i * 4;
                w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
            }
            for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
            uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
            for (int i = 0; i < 80; ++i) {
                uint32_t f, k;
                if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5a827999; }
                else if (i < 40) { f = b ^ c ^ d; k = 0x6ed9eba1; }
                else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdc; }
                else { f = b ^ c ^ d; k = 0xca62c1d6; }
                uint32_t t = rol(a, 5) + f + e + k + w[i];
                e = d; d = c; c = rol(b, 30); b = a; a = t;
            }
            h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
        }
        std::array<BYTE, 20> out{};
        uint32_t hs[5] = { h0, h1, h2, h3, h4 };
        for (int i = 0; i < 5; ++i)
            for (int j = 0; j < 4; ++j) out[i * 4 + j] = (BYTE)(hs[i] >> (24 - 8 * j));
        return out;
    }

    std::string Base64(const BYTE* data, size_t n)
    {
        static constexpr char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve((n + 2) / 3 * 4);
        for (size_t i = 0; i < n; i += 3) {
            uint32_t v = (uint32_t)data[i] << 16;
            if (i + 1 < n) v |= (uint32_t)data[i + 1] << 8;
            if (i + 2 < n) v |= data[i + 2];
            out.push_back(table[(v >> 18) & 63]);
            out.push_back(table[(v >> 12) & 63]);
            out.push_back(i + 1 < n ? table[(v >> 6) & 63] : '=');
            out.push_back(i + 2 < n ? table[v & 63] : '=');
        }
        return out;
    }

    std::string HeaderValue(const std::string& request, const std::string& wanted)
    {
        std::istringstream in(request);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            if (Lower(Trim(line.substr(0, colon))) == wanted)
                return Trim(line.substr(colon + 1));
        }
        return {};
    }

    std::wstring FindHotspotIPv4()
    {
        ULONG size = 16384;
        std::vector<BYTE> storage(size);
        IP_ADAPTER_ADDRESSES* addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data());
        ULONG err = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                         GAA_FLAG_SKIP_DNS_SERVER, nullptr, addresses, &size);
        if (err == ERROR_BUFFER_OVERFLOW) {
            storage.resize(size);
            addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data());
            err = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                       GAA_FLAG_SKIP_DNS_SERVER, nullptr, addresses, &size);
        }
        if (err != NO_ERROR) return {};

        int bestScore = 0;
        std::wstring best;
        for (auto* a = addresses; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            std::wstring desc = Lower(a->Description ? a->Description : L"");
            std::wstring name = Lower(a->FriendlyName ? a->FriendlyName : L"");
            bool wifiDirect = desc.find(L"wi-fi direct") != std::wstring::npos ||
                              desc.find(L"wifi direct") != std::wstring::npos;
            bool localHotspot = name.find(L"local area connection*") != std::wstring::npos ||
                                name.find(L"本地连接*") != std::wstring::npos;
            for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
                if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
                wchar_t ip[64]{};
                auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
                if (!InetNtopW(AF_INET, &sin->sin_addr, ip, 64)) continue;
                int score = 0;
                if (wcscmp(ip, L"192.168.137.1") == 0) score = 100; // Windows ICS 默认热点地址
                else if (wifiDirect) score = 80;
                else if (localHotspot) score = 60;
                if (score > bestScore) { bestScore = score; best = ip; }
            }
        }
        return best;
    }

    template<class Factory>
    ComPtr<Factory> GetFactory(const wchar_t* runtimeClass)
    {
        ComPtr<Factory> result;
        HSTRING_HEADER header{};
        HSTRING name = nullptr;
        if (FAILED(WindowsCreateStringReference(runtimeClass, (UINT32)wcslen(runtimeClass), &header, &name))) return result;
        RoGetActivationFactory(name, IID_PPV_ARGS(result.GetAddressOf()));
        return result;
    }

    template<class Result>
    bool WaitTetheringOperation(ComPtr<__FIAsyncOperation_1_Windows__CNetworking__CNetworkOperators__CNetworkOperatorTetheringOperationResult> op,
                                ComPtr<Result>& result, std::wstring& error)
    {
        if (!op) { error = L"系统未返回热点操作"; return false; }
        HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!done) { error = L"无法创建热点等待事件"; return false; }
        using Completed = __FIAsyncOperationCompletedHandler_1_Windows__CNetworking__CNetworkOperators__CNetworkOperatorTetheringOperationResult;
        auto callback = Microsoft::WRL::Callback<Completed>([done](auto*, AsyncStatus) -> HRESULT {
            SetEvent(done);
            return S_OK;
        });
        HRESULT hr = callback ? op->put_Completed(callback.Get()) : E_OUTOFMEMORY;
        if (FAILED(hr)) {
            CloseHandle(done);
            error = L"热点操作注册失败，HRESULT=" + std::to_wstring(hr);
            return false;
        }
        DWORD wait = WaitForSingleObject(done, 30000);
        op->put_Completed(nullptr);
        CloseHandle(done);
        if (wait != WAIT_OBJECT_0) { error = L"开启热点超时"; return false; }
        hr = op->GetResults(result.GetAddressOf());
        if (FAILED(hr) || !result) { error = L"热点操作失败，HRESULT=" + std::to_wstring(hr); return false; }
        TetheringOperationStatus status{};
        result->get_Status(&status);
        if (status != TetheringOperationStatus_Success && status != TetheringOperationStatus_AlreadyOn) {
            if (status == TetheringOperationStatus_WiFiDeviceOff) error = L"Wi-Fi 已关闭，请先打开无线网卡";
            else if (status == TetheringOperationStatus_EntitlementCheckFailure) error = L"当前网络不允许共享热点";
            else error = L"系统拒绝开启热点，状态=" + std::to_wstring((int)status);
            return false;
        }
        return true;
    }
}

struct Server::Impl
{
    struct Client
    {
        UINT32 id = 0;
        std::atomic<SOCKET> socket{ INVALID_SOCKET };
        std::mutex sendMutex;
        std::atomic<bool> connected{ false };
        std::atomic<bool> done{ false };
    };

    HWND hwnd = nullptr;
    UINT message = 0;
    std::atomic<bool> active{ false };
    std::atomic<bool> ready{ false };
    std::atomic<bool> stopping{ false };
    std::atomic<UINT32> nextId{ 1 };
    std::thread worker;
    struct ClientThread
    {
        std::thread thread;
        std::shared_ptr<Client> client;
    };
    std::vector<ClientThread> clientThreads;
    std::mutex clientsMutex;
    std::vector<std::shared_ptr<Client>> clients;
    std::atomic<SOCKET> listener{ INVALID_SOCKET };
    ComPtr<INetworkOperatorTetheringManager> tethering;
    bool startedHotspot = false;
    bool firewallAdded = false;
    UINT16 boundPort = 0;
    std::wstring hotspotIp;
    std::wstring url;
    std::wstring hotspotSsid;
    std::wstring hotspotPassphrase;

    int ClientCount()
    {
        std::lock_guard<std::mutex> lock(clientsMutex);
        int n = 0;
        for (const auto& c : clients) if (c->connected) ++n;
        return n;
    }

    void NotifyState(const std::wstring& status = {}, UINT32 disconnectedId = 0)
    {
        if (!hwnd || stopping) return;
        auto* n = new Notice;
        n->kind = NoticeKind::State;
        n->clientId = disconnectedId;
        n->status = status;
        n->url = url;
        n->ssid = hotspotSsid;
        n->passphrase = hotspotPassphrase;
        n->active = active;
        n->ready = ready;
        n->clientCount = ClientCount();
        if (!PostMessage(hwnd, message, 0, reinterpret_cast<LPARAM>(n))) delete n;
    }

    void NotifyMessage(UINT32 id, const std::string& text, bool binary = false)
    {
        if (!hwnd || stopping) return;
        auto* n = new Notice;
        n->kind = NoticeKind::Message;
        n->clientId = id;
        n->message = text;
        n->binary = binary;
        n->active = active;
        n->ready = ready;
        if (!PostMessage(hwnd, message, 0, reinterpret_cast<LPARAM>(n))) delete n;
    }

    bool SendFrame(const std::shared_ptr<Client>& c, BYTE opcode, const std::string& payload)
    {
        if (!c || c->socket == INVALID_SOCKET) return false;
        std::vector<BYTE> frame;
        frame.reserve(payload.size() + 10);
        frame.push_back((BYTE)(0x80 | opcode));
        size_t n = payload.size();
        if (n < 126) frame.push_back((BYTE)n);
        else if (n <= 65535) {
            frame.push_back(126);
            frame.push_back((BYTE)(n >> 8)); frame.push_back((BYTE)n);
        } else {
            frame.push_back(127);
            uint64_t len = n;
            for (int i = 7; i >= 0; --i) frame.push_back((BYTE)(len >> (i * 8)));
        }
        frame.insert(frame.end(), payload.begin(), payload.end());
        std::lock_guard<std::mutex> lock(c->sendMutex);
        if (!SendAll(c->socket, frame.data(), (int)frame.size())) {
            // 不主动 shutdown：接收循环会在对端真正关闭时自然退出，
            // 避免一次偶发发送超时中断正在传输的上传分片。
            return false;
        }
        return true;
    }

    void SendTo(UINT32 id, const std::string& text, BYTE opcode = 1)
    {
        std::shared_ptr<Client> target;
        {
            std::lock_guard<std::mutex> lock(clientsMutex);
            for (const auto& c : clients) if (c->id == id && c->connected) { target = c; break; }
        }
        SendFrame(target, opcode, text);
    }

    void Broadcast(const std::string& text)
    {
        std::vector<std::shared_ptr<Client>> copy;
        {
            std::lock_guard<std::mutex> lock(clientsMutex);
            for (const auto& c : clients) if (c->connected) copy.push_back(c);
        }
        for (const auto& c : copy) SendFrame(c, 1, text);
    }

    void ClientLoop(std::shared_ptr<Client> c)
    {
        std::string request;
        char buf[2048];
        while (request.size() < 16384 && request.find("\r\n\r\n") == std::string::npos) {
            int n = recv(c->socket, buf, (int)sizeof(buf), 0);
            if (n <= 0) break;
            request.append(buf, buf + n);
        }
        bool ok = false;
        if (request.size() >= 4 && request.compare(0, 4, "GET ") == 0) {
            std::string key = HeaderValue(request, "sec-websocket-key");
            if (!key.empty() && Lower(HeaderValue(request, "connection")).find("upgrade") != std::string::npos) {
                auto digest = Sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
                std::string response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                                       "Connection: Upgrade\r\nSec-WebSocket-Accept: " +
                                       Base64(digest.data(), digest.size()) + "\r\n\r\n";
                ok = SendAll(c->socket, response.data(), (int)response.size());
                if (ok) {
                    c->connected = true;
                    DWORD noTimeout = 0;
                    setsockopt(c->socket, SOL_SOCKET, SO_RCVTIMEO, (const char*)&noTimeout, sizeof(noTimeout));
                    // 实时广播不能被慢客户端长期拖住，但 20ms 在热点网络下过于激进：
                    // 广播/回执偶发超时就会误判断连并切断正在上传的 WebSocket。
                    DWORD sendTimeout = 100;
                    setsockopt(c->socket, SOL_SOCKET, SO_SNDTIMEO, (const char*)&sendTimeout, sizeof(sendTimeout));
                    NotifyState();
                }
            } else {
                size_t firstSpace = request.find(' ');
                size_t secondSpace = firstSpace == std::string::npos ? firstSpace : request.find(' ', firstSpace + 1);
                std::string target = secondSpace == std::string::npos ? "/" : request.substr(firstSpace + 1, secondSpace - firstSpace - 1);
                // HTTP 短连接单独放宽发送超时；WebSocket 帧仍用短超时保证实时广播不被慢客户端拖住。
                DWORD httpSendTimeout = 15000;
                setsockopt(c->socket, SOL_SOCKET, SO_SNDTIMEO, (const char*)&httpSendTimeout, sizeof(httpSendTimeout));
                const std::wstring albumPath = AlbumAssetPath(target);
                if (!albumPath.empty()) {
                    if (!SendAlbumAsset(c->socket, albumPath)) {
                        const char body[] = "Not found";
                        std::ostringstream response;
                        response << "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain; charset=utf-8\r\n"
                                 << "Content-Length: " << (sizeof(body) - 1) << "\r\nConnection: close\r\n\r\n" << body;
                        const std::string out = response.str();
                        SendAll(c->socket, out.data(), (int)out.size());
                    }
                } else {
                    std::string mime;
                    std::string page = LoadRemoteAsset(target, mime);
                    std::ostringstream response;
                    if (page.empty()) {
                        const char body[] = "Not found";
                        response << "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain; charset=utf-8\r\n"
                                 << "Content-Length: " << (sizeof(body) - 1) << "\r\nConnection: close\r\n\r\n" << body;
                    } else {
                        response << "HTTP/1.1 200 OK\r\nContent-Type: " << mime << "\r\n"
                                 << "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                                 << "Content-Length: " << page.size() << "\r\nConnection: close\r\n\r\n" << page;
                    }
                    std::string out = response.str();
                    SendAll(c->socket, out.data(), (int)out.size());
                }
            }
        }

        std::string fragmented;
        BYTE fragmentedOpcode = 0;
        while (ok && !stopping) {
            BYTE h[2];
            if (!RecvAll(c->socket, h, 2)) break;
            bool masked = (h[1] & 0x80) != 0;
            uint64_t length = h[1] & 0x7f;
            if (length == 126) {
                BYTE ext[2]; if (!RecvAll(c->socket, ext, 2)) break;
                length = ((uint64_t)ext[0] << 8) | ext[1];
            } else if (length == 127) {
                BYTE ext[8]; if (!RecvAll(c->socket, ext, 8)) break;
                length = 0; for (BYTE b : ext) length = (length << 8) | b;
            }
            if (length > kMaxWebSocketMessage || !masked) break;
            BYTE mask[4];
            if (!RecvAll(c->socket, mask, 4)) break;
            std::string payload((size_t)length, '\0');
            if (length && !RecvAll(c->socket, reinterpret_cast<BYTE*>(payload.data()), (int)length)) break;
            for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= mask[i & 3];
            BYTE opcode = h[0] & 0x0f;
            if (opcode == 8) break;
            if (opcode == 9) { if (!SendFrame(c, 10, payload)) break; continue; }
            bool fin = (h[0] & 0x80) != 0;
            if (opcode == 0) {
                if (!fragmentedOpcode || fragmented.size() + payload.size() > kMaxWebSocketMessage) break;
                // 浏览器会把大消息自动切片；逐片追加若不预留容量会反复整段复制。
                const size_t needed = fragmented.size() + payload.size();
                if (needed > fragmented.capacity())
                    fragmented.reserve((std::max)(needed, fragmented.capacity() * 2));
                fragmented += payload;
                if (fin) {
                    if (fragmentedOpcode == 1 || fragmentedOpcode == 2)
                        NotifyMessage(c->id, fragmented, fragmentedOpcode == 2);
                    fragmented.clear(); fragmentedOpcode = 0;
                }
            } else if (opcode == 1 || opcode == 2) {
                if (fragmentedOpcode) break;
                if (fin) NotifyMessage(c->id, payload, opcode == 2);
                else { fragmentedOpcode = opcode; fragmented = std::move(payload); }
            }
        }

        c->connected = false;
        if (c->socket != INVALID_SOCKET) {
            shutdown(c->socket, SD_BOTH);
            closesocket(c->socket);
            c->socket = INVALID_SOCKET;
        }
        {
            std::lock_guard<std::mutex> lock(clientsMutex);
            clients.erase(std::remove_if(clients.begin(), clients.end(),
                [&](const auto& item) { return item->id == c->id; }), clients.end());
        }
        c->done = true;
        NotifyState(L"", c->id);
    }

    void AllowFirewall()
    {
        ComPtr<INetFwPolicy2> policy;
        if (FAILED(CoCreateInstance(CLSID_NetFwPolicy2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(policy.GetAddressOf())))) return;
        ComPtr<INetFwRules> rules;
        if (FAILED(policy->get_Rules(rules.GetAddressOf()))) return;
        rules->Remove(const_cast<BSTR>(kFirewallRuleName)); // 清理上次异常退出留下的同名规则
        ComPtr<INetFwRule> rule;
        if (FAILED(CoCreateInstance(CLSID_NetFwRule, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(rule.GetAddressOf())))) return;
        BSTR name = SysAllocString(kFirewallRuleName);
        BSTR desc = SysAllocString(L"仅允许设备热点客户端访问 iBoard 协同白板");
        wchar_t exe[MAX_PATH]{}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        BSTR app = SysAllocString(exe);
        wchar_t ports[16]{}; swprintf_s(ports, L"%u", boundPort);
        BSTR localPorts = SysAllocString(ports);
        std::wstring subnet = hotspotIp;
        size_t lastDot = subnet.find_last_of(L'.');
        subnet = lastDot == std::wstring::npos ? L"192.168.137.0" : subnet.substr(0, lastDot + 1) + L"0";
        subnet += L"/255.255.255.0";
        BSTR remote = SysAllocString(subnet.c_str());
        rule->put_Name(name); rule->put_Description(desc); rule->put_ApplicationName(app);
        rule->put_Protocol(NET_FW_IP_PROTOCOL_TCP); rule->put_LocalPorts(localPorts);
        rule->put_Direction(NET_FW_RULE_DIR_IN); rule->put_Action(NET_FW_ACTION_ALLOW);
        rule->put_Enabled(VARIANT_TRUE); rule->put_Profiles(NET_FW_PROFILE2_ALL);
        rule->put_RemoteAddresses(remote);
        firewallAdded = SUCCEEDED(rules->Add(rule.Get()));
        SysFreeString(name); SysFreeString(desc); SysFreeString(app); SysFreeString(localPorts); SysFreeString(remote);
    }

    void RemoveFirewall()
    {
        if (!firewallAdded) return;
        ComPtr<INetFwPolicy2> policy;
        if (SUCCEEDED(CoCreateInstance(CLSID_NetFwPolicy2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(policy.GetAddressOf())))) {
            ComPtr<INetFwRules> rules;
            if (SUCCEEDED(policy->get_Rules(rules.GetAddressOf()))) rules->Remove(const_cast<BSTR>(kFirewallRuleName));
        }
        firewallAdded = false;
    }

    bool StartHotspot(std::wstring& error)
    {
        auto network = GetFactory<INetworkInformationStatics>(RuntimeClass_Windows_Networking_Connectivity_NetworkInformation);
        if (!network) { error = L"当前系统不支持网络配置接口"; return false; }
        ComPtr<IConnectionProfile> profile;
        network->GetInternetConnectionProfile(profile.GetAddressOf());
        if (!profile) { error = L"未检测到可共享的网络连接"; return false; }
        auto statics = GetFactory<INetworkOperatorTetheringManagerStatics2>(RuntimeClass_Windows_Networking_NetworkOperators_NetworkOperatorTetheringManager);
        if (!statics) { error = L"当前系统不支持移动热点"; return false; }
        if (FAILED(statics->CreateFromConnectionProfile(profile.Get(), tethering.GetAddressOf())) || !tethering) {
            error = L"无法创建移动热点管理器";
            return false;
        }
        auto readConfig = [&]() {
            ComPtr<ABI::Windows::Networking::NetworkOperators::INetworkOperatorTetheringAccessPointConfiguration> config;
            if (SUCCEEDED(tethering->GetCurrentAccessPointConfiguration(&config)) && config) {
                HSTRING hSsid = nullptr, hPass = nullptr;
                if (SUCCEEDED(config->get_Ssid(&hSsid)) && hSsid) {
                    hotspotSsid = WindowsGetStringRawBuffer(hSsid, nullptr);
                    WindowsDeleteString(hSsid);
                }
                if (SUCCEEDED(config->get_Passphrase(&hPass)) && hPass) {
                    hotspotPassphrase = WindowsGetStringRawBuffer(hPass, nullptr);
                    WindowsDeleteString(hPass);
                }
            }
        };
        readConfig();
        TetheringOperationalState state{};
        tethering->get_TetheringOperationalState(&state);
        if (state == TetheringOperationalState_On) { startedHotspot = false; return true; }
        ComPtr<__FIAsyncOperation_1_Windows__CNetworking__CNetworkOperators__CNetworkOperatorTetheringOperationResult> op;
        if (FAILED(tethering->StartTetheringAsync(op.GetAddressOf()))) { error = L"无法调用系统热点功能"; return false; }
        ComPtr<INetworkOperatorTetheringOperationResult> result;
        if (!WaitTetheringOperation(op, result, error)) return false;
        readConfig();
        startedHotspot = true;
        return true;
    }

    void StopHotspot()
    {
        if (!startedHotspot || !tethering) return;
        ComPtr<__FIAsyncOperation_1_Windows__CNetworking__CNetworkOperators__CNetworkOperatorTetheringOperationResult> op;
        if (SUCCEEDED(tethering->StopTetheringAsync(op.GetAddressOf()))) {
            ComPtr<INetworkOperatorTetheringOperationResult> result;
            std::wstring ignored;
            WaitTetheringOperation(op, result, ignored);
        }
        startedHotspot = false;
    }

    bool ListenOnHotspot(const std::wstring& ip, std::wstring& error)
    {
        hotspotIp = ip;
        for (UINT16 port = kFirstPort; port <= kLastPort; ++port) {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET) continue;
            BOOL exclusive = TRUE;
            setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&exclusive, sizeof(exclusive));
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(port);
            InetPtonW(AF_INET, ip.c_str(), &addr.sin_addr);
            if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && listen(s, SOMAXCONN) == 0) {
                listener = s;
                boundPort = port;
                url = L"http://" + ip + L":" + std::to_wstring(port) + L"/";
                return true;
            }
            closesocket(s);
        }
        error = L"热点地址的 8080-8089 端口均不可用";
        return false;
    }

    void Run()
    {
        HRESULT ro = RoInitialize(RO_INIT_MULTITHREADED);
        bool roInit = SUCCEEDED(ro);
        std::wstring error;
        if (!roInit) error = L"系统组件初始化失败";
        if (error.empty() && !StartHotspot(error)) {}
        std::wstring ip;
        if (error.empty()) {
            // 热点刚启动时虚拟网卡地址可能尚未就绪。
            for (int i = 0; i < 40 && !stopping; ++i) {
                ip = FindHotspotIPv4();
                if (!ip.empty()) break;
                Sleep(250);
            }
            if (ip.empty()) error = L"未找到热点虚拟网卡地址，请检查无线网卡是否支持热点";
        }
        if (error.empty() && LoadRemotePage().empty()) error = L"缺少 resources\\remote.html 网页资源";
        if (error.empty() && !stopping && !ListenOnHotspot(ip, error)) {}

        if (!error.empty()) {
            ready = false; active = false;
            NotifyState(error);
        } else if (!stopping) {
            ready = true;
            AllowFirewall();
            NotifyState(L"热点已开启，其他设备连接后访问：");
            while (!stopping) {
                for (auto it = clientThreads.begin(); it != clientThreads.end();) {
                    if (it->client->done) { it->thread.join(); it = clientThreads.erase(it); }
                    else ++it;
                }
                SOCKET listenSocket = listener.load();
                if (listenSocket == INVALID_SOCKET) break;
                SOCKET s = accept(listenSocket, nullptr, nullptr);
                if (s == INVALID_SOCKET) break;
                bool full = false;
                {
                    std::lock_guard<std::mutex> lock(clientsMutex);
                    full = clients.size() >= 16;
                }
                if (full) { closesocket(s); continue; }
                BOOL noDelay = TRUE;
                setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));
                DWORD timeout = 200;
                setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
                setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout));
                auto c = std::make_shared<Client>();
                c->id = nextId++;
                c->socket = s;
                {
                    std::lock_guard<std::mutex> lock(clientsMutex);
                    clients.push_back(c);
                }
                clientThreads.push_back({ std::thread(&Impl::ClientLoop, this, c), c });
            }
        }

        SOCKET remainingListener = listener.exchange(INVALID_SOCKET);
        if (remainingListener != INVALID_SOCKET) closesocket(remainingListener);
        {
            std::lock_guard<std::mutex> lock(clientsMutex);
            for (auto& c : clients) if (c->socket != INVALID_SOCKET) shutdown(c->socket, SD_BOTH);
        }
        for (auto& t : clientThreads) if (t.thread.joinable()) t.thread.join();
        clientThreads.clear();
        {
            std::lock_guard<std::mutex> lock(clientsMutex);
            for (auto& c : clients) if (c->socket != INVALID_SOCKET) { closesocket(c->socket); c->socket = INVALID_SOCKET; }
            clients.clear();
        }
        ready = false;
        RemoveFirewall();
        StopHotspot();
        tethering.Reset();
        if (roInit) RoUninitialize();
    }

    void Start(HWND window, UINT msg)
    {
        if (active) return;
        if (worker.joinable()) worker.join();
        hwnd = window; message = msg;
        stopping = false; ready = false; active = true;
        url.clear();
        worker = std::thread(&Impl::Run, this);
    }

    void Stop()
    {
        stopping = true;
        active = false; ready = false;
        SOCKET oldListener = listener.exchange(INVALID_SOCKET);
        if (oldListener != INVALID_SOCKET) {
            shutdown(oldListener, SD_BOTH);
            closesocket(oldListener);
        }
        {
            std::lock_guard<std::mutex> lock(clientsMutex);
            for (auto& c : clients) if (c->socket != INVALID_SOCKET) shutdown(c->socket, SD_BOTH);
        }
        if (worker.joinable()) worker.join();
        hwnd = nullptr;
    }
};

Server::Server() : m_impl(std::make_unique<Impl>()) {}
Server::~Server() { Stop(); }
void Server::Start(HWND hwnd, UINT msg) { m_impl->Start(hwnd, msg); }
void Server::Stop() { m_impl->Stop(); }
bool Server::IsActive() const { return m_impl->active; }
bool Server::IsReady() const { return m_impl->ready; }
void Server::Send(UINT32 id, const std::string& json) { m_impl->SendTo(id, json); }
void Server::SendBinary(UINT32 id, const std::string& bytes) { m_impl->SendTo(id, bytes, 2); }
void Server::Broadcast(const std::string& json) { m_impl->Broadcast(json); }

} // namespace RemoteBoard
