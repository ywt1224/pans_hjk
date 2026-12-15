#ifndef PANS_INCLUDE_PANS_SOCKET_H
#define PANS_INCLUDE_PANS_SOCKET_H

#include <atomic>
#include <chrono>                 // ⚠️ 你原头文件里用 std::chrono 但没显式 include
#include <span>
#include <sys/socket.h>           // ⚠️ SOMAXCONN 需要
#include <netinet/tcp.h>          // ⚠️ TCP_NODELAY 需要
#include <sys/uio.h>

#include <pans/address.h>
#include <pans/types.h>

namespace pans {

class Socket : public std::enable_shared_from_this<Socket>
{
public:
    using ptr = std::shared_ptr<Socket>;
    using weak_ptr = std::weak_ptr<Socket>;

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&&) = delete;
    Socket& operator=(Socket&&) = delete;

    enum Type { TCP = SOCK_STREAM, UDP = SOCK_DGRAM };
    enum Family { IPv4 = AF_INET, IPv6 = AF_INET6, UNIX = AF_UNIX };

    [[nodiscard]] static ptr CreateTCP(const Address::ptr& address);
    [[nodiscard]] static ptr CreateTCPSocket();

    Socket(int family, int type, int protocol = 0) noexcept;
    virtual ~Socket() noexcept;

    [[nodiscard]] s64 getSendTimeout() const;
    [[nodiscard]] s64 getRecvTimeout() const;
    void setSendTimeout(s64 milliseconds);
    void setRecvTimeout(s64 milliseconds);
    void setSendTimeout(std::chrono::milliseconds d) { setSendTimeout(d.count()); }
    void setRecvTimeout(std::chrono::milliseconds d) { setRecvTimeout(d.count()); }

    [[nodiscard]] bool getOption(int level, int option, void* value, socklen_t* length) const;
    [[nodiscard]] bool setOption(int level, int option, const void* value, socklen_t length);

    template <typename T>
    requires std::is_trivially_copyable_v<T>
    [[nodiscard]] bool getOption(int level, int option, T& value) const {
        socklen_t len = sizeof(T);
        return getOption(level, option, &value, &len);
    }
    template <typename T>
    requires std::is_trivially_copyable_v<T>
    [[nodiscard]] bool setOption(int level, int option, const T& value) {
        return setOption(level, option, &value, sizeof(T));
    }

    [[nodiscard]] virtual ptr accept();
    [[nodiscard]] virtual bool bind(const Address::ptr& address);
    [[nodiscard]] virtual bool listen(int backlog = SOMAXCONN);
    [[nodiscard]] virtual bool close() noexcept;
    [[nodiscard]] bool shutdown(int direction = SHUT_RDWR);

    [[nodiscard]] virtual ssize_t send(const void* buffer, size_t length, int flags = 0);
    [[nodiscard]] virtual ssize_t send(const iovec* buffers, size_t count, int flags = 0);
    [[nodiscard]] virtual ssize_t recv(void* buffer, size_t length, int flags = 0);
    [[nodiscard]] virtual ssize_t recv(iovec* buffers, size_t count, int flags = 0);

    template <typename Char, size_t Extent>
    requires std::is_same_v<std::remove_const_t<Char>, char>
    [[nodiscard]] ssize_t send(std::span<Char, Extent> data, int flags = 0) {
        return send(data.data(), data.size(), flags);
    }
    template <size_t Extent>
    [[nodiscard]] ssize_t recv(std::span<char, Extent> data, int flags = 0) {
        return recv(data.data(), data.size(), flags);
    }

    [[nodiscard]] virtual Address::ptr getLocalAddress();
    [[nodiscard]] Address::ptr getRemoteAddress();

    [[nodiscard]] int getFamily() const noexcept { return m_family; }
    [[nodiscard]] int getType() const noexcept { return m_type; }
    [[nodiscard]] int getProtocol() const noexcept { return m_protocol; }
    [[nodiscard]] bool isConnected() const noexcept { return m_connected.load(); }
    [[nodiscard]] bool isValid() const noexcept { return m_sock.load() >= 0; }
    [[nodiscard]] int getSocket() const noexcept { return m_sock.load(); }
    [[nodiscard]] int getError() const;

    virtual std::ostream& dump(std::ostream& os) const;
    [[nodiscard]] virtual std::string toString() const;

    [[nodiscard]] bool cancelRead();
    [[nodiscard]] bool cancelWrite();
    [[nodiscard]] bool cancelAccept();
    [[nodiscard]] bool cancelAll();

protected:
    [[nodiscard]] bool acceptInto(Socket& target);
    [[nodiscard]] virtual bool init(int fd);
    [[nodiscard]] bool newSock();
    void initSock();
    [[nodiscard]] bool validAddress(const Address::ptr& address) const noexcept;

protected:
    std::atomic<int>  m_sock{-1};
    int               m_family;
    int               m_type;
    int               m_protocol;
    std::atomic<bool> m_connected{false};
    Address::ptr      m_localAddress;
    Address::ptr      m_remoteAddress;
};

std::ostream& operator<<(std::ostream& stream, const Socket& socket);

} // namespace pans

#endif