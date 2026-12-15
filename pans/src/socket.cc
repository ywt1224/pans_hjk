#include <pans/socket.h>
#include <pans/iomanager.h>     // ⚠️ 假设存在，用于 cancel*
#include <pans/fd_manager.h>    // ⚠️ 假设存在，用于 FdMgr/FdCtx
#include <pans/logger/log.h>        // ⚠️ 假设 pans::Logger 和日志宏存在
#include <pans/hook.h>          // ⚠️ 假设存在，::accept/::recv/::send 被 hook 替换

#include <cstring>
#include <cerrno>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <sys/uio.h>
#include <sstream>

namespace pans {

// ⚠️ 以下日志宏按你 pans 里的命名自行替换：可能是 PANS_LOG_ERROR / LOG_ERROR
static pans::LoggerPtr g_logger = PANS_LOG_NAME("system");

Socket::ptr Socket::CreateTCP(const Address::ptr& address) {
    return std::make_shared<Socket>(address->getFamily(), TCP, 0);
}

Socket::ptr Socket::CreateTCPSocket() {
    return std::make_shared<Socket>(IPv4, TCP, 0);
}

Socket::Socket(int family, int type, int protocol) noexcept
    : m_sock(-1)
    , m_family(family)
    , m_type(type)
    , m_protocol(protocol)
    , m_connected(false) {
}

Socket::~Socket() noexcept {
    (void)close();
}

s64 Socket::getSendTimeout() const {
    // ⚠️ 假设 FdMgr 和 FdCtx 接口与 sylar 一致
    FdCtx::ptr ctx = FdManager::Instance().get(m_sock.load());
    if (ctx) return ctx->getTimeout(SO_SNDTIMEO);
    return -1;
}

void Socket::setSendTimeout(s64 milliseconds) {
    struct timeval tv{ int(milliseconds / 1000), int(milliseconds % 1000 * 1000) };
    (void)setOption(SOL_SOCKET, SO_SNDTIMEO, tv);
}

s64 Socket::getRecvTimeout() const {
    FdCtx::ptr ctx = FdManager::Instance().get(m_sock.load());
    if (ctx) return ctx->getTimeout(SO_RCVTIMEO);
    return -1;
}

void Socket::setRecvTimeout(s64 milliseconds) {
    struct timeval tv{ int(milliseconds / 1000), int(milliseconds % 1000 * 1000) };
    (void)setOption(SOL_SOCKET, SO_RCVTIMEO, tv);
}

bool Socket::getOption(int level, int option, void* value, socklen_t* length) const {
    int rt = getsockopt(m_sock.load(), level, option, value, length);
    if (rt) {
        PANS_LOG_DEBUG(g_logger) << "getOption sock=" << m_sock.load()
            << " level=" << level << " option=" << option
            << " errno=" << errno << " errstr=" << strerror(errno);
        return false;
    }
    return true;
}

bool Socket::setOption(int level, int option, const void* value, socklen_t length) {
    if (setsockopt(m_sock.load(), level, option, value, length)) {
        PANS_LOG_DEBUG(g_logger) << "setOption sock=" << m_sock.load()
            << " level=" << level << " option=" << option
            << " errno=" << errno << " errstr=" << strerror(errno);
        return false;
    }
    return true;
}

bool Socket::validAddress(const Address::ptr& address) const noexcept {
    if (!address) return false;
    if (address->getFamily() != m_family) {
        // 只在非 noexcept 场景下打印日志；这里 noexcept 就静默返回 false
        return false;
    }
    return true;
}

bool Socket::newSock() {
    m_sock = ::socket(m_family, m_type, m_protocol);
    if (m_sock.load() != -1) {
        initSock();
        return true;
    }
    PANS_LOG_ERROR(g_logger) << "socket(" << m_family << ", " << m_type
        << ", " << m_protocol << ") errno=" << errno
        << " errstr=" << strerror(errno);
    return false;
}

void Socket::initSock() {
    int val = 1;
    (void)setOption(SOL_SOCKET, SO_REUSEADDR, val);
    if (m_type == SOCK_STREAM) {
        (void)setOption(IPPROTO_TCP, TCP_NODELAY, val);
    }
}

bool Socket::init(int fd) {
    FdCtx::ptr ctx = FdManager::Instance().get(fd);
    if (ctx && ctx->isSocket() && !ctx->isClose()) {
        m_sock = fd;
        m_connected = true;
        initSock();
        (void)getLocalAddress();
        (void)getRemoteAddress();
        return true;
    }
    return false;
}

bool Socket::acceptInto(Socket& target) {
    int newsock = ::accept(m_sock.load(), nullptr, nullptr);
    if (newsock == -1) {
        PANS_LOG_ERROR(g_logger) << "accept(" << m_sock.load()
            << ") errno=" << errno << " errstr=" << strerror(errno);
        return false;
    }
    if (!target.init(newsock)) {
        ::close(newsock);   // 修复原版 sylar 的 fd 泄漏点
        return false;
    }
    return true;
}

Socket::ptr Socket::accept() {
    auto sock = std::make_shared<Socket>(m_family, m_type, m_protocol);
    if (!acceptInto(*sock)) return nullptr;
    return sock;
}

bool Socket::bind(const Address::ptr& address) {
    if (!isValid()) {
        if (!newSock()) return false;
    }
    if (!validAddress(address)) {
        PANS_LOG_ERROR(g_logger) << "bind sock.family(" << m_family
            << ") addr.family(" << (address ? address->getFamily() : -1)
            << ") not equal";
        return false;
    }
    if (::bind(m_sock.load(), address->getAddr(), address->getAddrLen())) {
        PANS_LOG_ERROR(g_logger) << "bind error errno=" << errno
            << " errstr=" << strerror(errno);
        return false;
    }
    getLocalAddress();
    return true;
}

bool Socket::listen(int backlog) {
    if (!isValid()) {
        PANS_LOG_ERROR(g_logger) << "listen error sock=-1";
        return false;
    }
    if (::listen(m_sock.load(), backlog)) {
        PANS_LOG_ERROR(g_logger) << "listen error errno=" << errno
            << " errstr=" << strerror(errno);
        return false;
    }
    return true;
}

bool Socket::close() noexcept {
    if (!m_connected.load() && m_sock.load() == -1) return true;
    m_connected = false;
    int s = m_sock.exchange(-1);
    if (s != -1) {
        ::close(s);
    }
    return true;    // 统一返回 true，避免原版返回值的怪异语义
}

bool Socket::shutdown(int direction) {
    if (m_sock.load() == -1) return false;
    return ::shutdown(m_sock.load(), direction) == 0;
}

ssize_t Socket::send(const void* buffer, size_t length, int flags) {
    if (isConnected()) return ::send(m_sock.load(), buffer, length, flags);
    return -1;
}

ssize_t Socket::send(const iovec* buffers, size_t count, int flags) {
    if (!isConnected()) return -1;
    msghdr msg{};
    msg.msg_iov = const_cast<iovec*>(buffers);
    msg.msg_iovlen = count;
    return ::sendmsg(m_sock.load(), &msg, flags);
}

ssize_t Socket::recv(void* buffer, size_t length, int flags) {
    if (isConnected()) return ::recv(m_sock.load(), buffer, length, flags);
    return -1;
}

ssize_t Socket::recv(iovec* buffers, size_t count, int flags) {
    if (!isConnected()) return -1;
    msghdr msg{};
    msg.msg_iov = buffers;
    msg.msg_iovlen = count;
    return ::recvmsg(m_sock.load(), &msg, flags);
}

Address::ptr Socket::getLocalAddress() {
    if (m_localAddress) return m_localAddress;
    Address::ptr result;
    switch (m_family) {
        case AF_INET:  result = std::make_shared<IPv4Address>(); break;
        case AF_INET6: result = std::make_shared<IPv6Address>(); break;
        case AF_UNIX:  result = std::make_shared<UnixAddress>(); break;
        default:       result = std::make_shared<UnknownAddress>(m_family); break;
    }
    socklen_t addrlen = result->getAddrLen();
    if (getsockname(m_sock.load(), result->getAddr(), &addrlen)) {
        return std::make_shared<UnknownAddress>(m_family);
    }
    m_localAddress = result;
    return m_localAddress;
}

Address::ptr Socket::getRemoteAddress() {
    if (m_remoteAddress) return m_remoteAddress;
    Address::ptr result;
    switch (m_family) {
        case AF_INET:  result = std::make_shared<IPv4Address>(); break;
        case AF_INET6: result = std::make_shared<IPv6Address>(); break;
        case AF_UNIX:  result = std::make_shared<UnixAddress>(); break;
        default:       result = std::make_shared<UnknownAddress>(m_family); break;
    }
    socklen_t addrlen = result->getAddrLen();
    if (getpeername(m_sock.load(), result->getAddr(), &addrlen)) {
        return std::make_shared<UnknownAddress>(m_family);
    }
    m_remoteAddress = result;
    return m_remoteAddress;
}

int Socket::getError() const {
    int error = 0;
    socklen_t len = sizeof(error);
    if (!getOption(SOL_SOCKET, SO_ERROR, &error, &len)) error = errno;
    return error;
}

std::ostream& Socket::dump(std::ostream& os) const {
    os << "[Socket sock=" << m_sock.load()
       << " is_connected=" << m_connected.load()
       << " family=" << m_family
       << " type=" << m_type
       << " protocol=" << m_protocol;
    if (m_localAddress)  os << " local=" << m_localAddress->toString();
    if (m_remoteAddress) os << " remote=" << m_remoteAddress->toString();
    os << "]";
    return os;
}

std::string Socket::toString() const {
    std::stringstream ss;
    dump(ss);
    return ss.str();
}

bool Socket::cancelRead() {
    return IOManager::GetThis()->cancelEvent(m_sock.load(), IOManager::Event::READ);
}
bool Socket::cancelWrite() {
    return IOManager::GetThis()->cancelEvent(m_sock.load(), IOManager::Event::WRITE);
}
bool Socket::cancelAccept() {
    return IOManager::GetThis()->cancelEvent(m_sock.load(), IOManager::Event::READ);
}
bool Socket::cancelAll() {
    return IOManager::GetThis()->cancelAll(m_sock.load());
}

std::ostream& operator<<(std::ostream& os, const Socket& sock) {
    return sock.dump(os);
}

} // namespace pans