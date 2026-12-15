#ifndef PANS_INCLUDE_PANS_TCP_SERVER_H
#define PANS_INCLUDE_PANS_TCP_SERVER_H

#include <memory>
#include <string>
#include <vector>
#include <functional>

#include <pans/address.h>
#include <pans/iomanager.h>
#include <pans/socket.h>

namespace pans {

class TcpServer : public std::enable_shared_from_this<TcpServer>
{
public:
    using ptr = std::shared_ptr<TcpServer>;

    // ⚠️ 假设 IOManager::GetThis() 存在；若不存在请把默认值去掉，构造时强制传入
    TcpServer(IOManager* worker       = IOManager::GetThis(),
              IOManager* io_worker    = IOManager::GetThis(),
              IOManager* accept_worker = IOManager::GetThis());
    virtual ~TcpServer();

    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;
    TcpServer(TcpServer&&) = delete;
    TcpServer& operator=(TcpServer&&) = delete;

    virtual bool bind(const Address::ptr& addr);
    virtual bool start();
    virtual void stop();

    [[nodiscard]] uint64_t getRecvTimeout() const { return m_recvTimeout; }
    void setRecvTimeout(uint64_t v) { m_recvTimeout = v; }
    [[nodiscard]] const std::string& getName() const { return m_name; }
    virtual void setName(const std::string& v) { m_name = v; }
    [[nodiscard]] bool isStop() const { return m_isStop.load(); }

    [[nodiscard]] std::vector<Socket::ptr> getSocks() const { return m_socks; }
    virtual std::string toString(const std::string& prefix = "");

protected:
    // 子类重写这个
    virtual void handleClient(Socket::ptr client);
    virtual void startAccept(Socket::ptr sock);

protected:
    std::vector<Socket::ptr> m_socks;
    IOManager* m_worker;             // 保留，虽 .cc 里未使用
    IOManager* m_ioWorker;
    IOManager* m_acceptWorker;
    uint64_t   m_recvTimeout;
    std::string m_name;
    std::string m_type = "tcp";
    std::atomic<bool> m_isStop{true};
};

} // namespace pans

#endif