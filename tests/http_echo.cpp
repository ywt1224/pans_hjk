#include <pans/address.h>
#include <pans/iomanager.h>
#include <pans/logger/log.h>
#include <pans/socket.h>
#include <pans/tcp_server.h>

#include <string>
#include <string_view>
#include <memory>

// ===================== HTTP 解析器 =====================
struct HttpRequest {
    std::string_view method;
    std::string_view path;
    std::string_view body;
    size_t contentLength = 0;
    bool   keepAlive = true;
    bool   complete  = false;

    // 返回已消费字节数；不完整时返回 0
    size_t parse(const char* data, size_t len) {
        std::string_view sv(data, len);

        size_t headerEnd = sv.find("\r\n\r\n");
        if (headerEnd == std::string_view::npos) return 0;

        // 请求行
        size_t firstLineEnd = sv.find("\r\n");
        if (firstLineEnd == std::string_view::npos) return 0;
        std::string_view reqLine = sv.substr(0, firstLineEnd);

        size_t mEnd = reqLine.find(' ');
        if (mEnd == std::string_view::npos) return 0;
        method = reqLine.substr(0, mEnd);

        size_t pStart = mEnd + 1;
        size_t pEnd   = reqLine.find(' ', pStart);
        if (pEnd == std::string_view::npos) return 0;
        path = reqLine.substr(pStart, pEnd - pStart);

        // Content-Length
        contentLength = 0;
        size_t clPos = sv.find("Content-Length:");
        if (clPos == std::string_view::npos) clPos = sv.find("content-length:");
        if (clPos != std::string_view::npos && clPos < headerEnd) {
            size_t vStart = clPos + 15;
            while (vStart < headerEnd && sv[vStart] == ' ') ++vStart;
            size_t vEnd = sv.find("\r\n", vStart);
            if (vEnd != std::string_view::npos) {
                for (char c : sv.substr(vStart, vEnd - vStart)) {
                    if (c >= '0' && c <= '9') contentLength = contentLength * 10 + (c - '0');
                    else break;
                }
            }
        }

        // Connection: keep-alive / close
        keepAlive = true;
        size_t connPos = sv.find("Connection:");
        if (connPos == std::string_view::npos) connPos = sv.find("connection:");
        if (connPos != std::string_view::npos && connPos < headerEnd) {
            size_t vStart = connPos + 11;
            size_t vEnd   = sv.find("\r\n", vStart);
            if (vEnd != std::string_view::npos &&
                sv.substr(vStart, vEnd - vStart).find("close") != std::string_view::npos) {
                keepAlive = false;
            }
        }

        size_t totalLen = headerEnd + 4 + contentLength;
        if (len < totalLen) return 0;

        body = contentLength > 0 ? sv.substr(headerEnd + 4, contentLength)
                                 : std::string_view();
        complete = true;
        return totalLen;
    }
};

static std::string buildHttpResponse(std::string_view body, bool keepAlive) {
    std::string response;
    response.reserve(256 + body.size());
    response += "HTTP/1.1 200 OK\r\n";
    response += "Content-Type: text/plain\r\n";
    response += "Content-Length: ";
    response += std::to_string(body.size());
    response += "\r\n";
    response += keepAlive ? "Connection: keep-alive\r\n"
                          : "Connection: close\r\n";
    response += "\r\n";
    response += body;
    return response;
}

// ===================== 派生 TcpServer：重写 handleClient =====================
class HttpEchoServer : public pans::TcpServer {
public:
    using TcpServer::TcpServer;

protected:
    void handleClient(pans::Socket::ptr client) override {
        char buf[8192];
        std::string accum;
        accum.reserve(16384);

        while (true) {
            int n = client->recv(buf, sizeof(buf));
            if (n <= 0) break;   // 对端关闭 / 超时 / 错误
            accum.append(buf, n);

            while (!accum.empty()) {
                HttpRequest req;
                size_t consumed = req.parse(accum.data(), accum.size());
                if (consumed == 0) break;   // 请求不完整，等下次 recv

                std::string_view body = req.body.empty()
                    ? std::string_view("Hello from pans!")
                    : req.body;
                std::string resp = buildHttpResponse(body, req.keepAlive);

                // 循环发送，保证整段发出去
                size_t sent = 0;
                while (sent < resp.size()) {
                    int w = client->send(resp.data() + sent, resp.size() - sent);
                    if (w <= 0) return;
                    sent += w;
                }

                accum.erase(0, consumed);

                if (!req.keepAlive) {
                    client->close();
                    return;
                }
            }
        }
    }
};

// ===================== 入口 =====================
int main() {
    // ⚠️ 假设 Address::LookupAnyIPv4 或 IPv4Address(ip, port) 存在
    // 如果用户实现了其他创建方式，按自己的改
    auto addr = pans::Address::LookupAny("0.0.0.0:6666");
    if (!addr) {
        PANS_LOG_ERROR(PANS_LOG_ROOT()) << "invalid address 0.0.0.0:6666";
        return 1;
    }

    // ⚠️ 假设 IOManager 构造函数签名是 (threads, use_caller, name)
    // 若不同，按你的实现调整
    auto io_worker     = std::make_shared<pans::IOManager>(4, false, "io");
    auto accept_worker = std::make_shared<pans::IOManager>(1, false, "accept");

    auto server = std::make_shared<HttpEchoServer>(
        io_worker.get(), io_worker.get(), accept_worker.get());
    server->setName("http_echo");
    server->setRecvTimeout(0);   // 压测：关掉 recv 超时

    if (!server->bind(addr)) {
        PANS_LOG_ERROR(PANS_LOG_ROOT()) << "bind failed";
        return 1;
    }
    if (!server->start()) {
        PANS_LOG_ERROR(PANS_LOG_ROOT()) << "start failed";
        return 1;
    }

    io_worker->start();
    accept_worker->start();

    PANS_LOG_INFO(PANS_LOG_ROOT()) << "HTTP Echo listening on " << addr->toString();
    pause();
    return 0;
}