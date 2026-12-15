#include <pans/tcp_server.h>
#include <pans/logger/log.h>
#include <functional>

namespace pans {

// ⚠️ 日志宏按你 pans 里的命名替换
static LoggerPtr g_logger = PANS_LOG_NAME("system");

TcpServer::TcpServer(IOManager* worker, IOManager* io_worker, IOManager* accept_worker)
    : m_worker(worker)
    , m_ioWorker(io_worker)
    , m_acceptWorker(accept_worker)
    , m_recvTimeout(60 * 1000 * 2)   // 2 分钟，压测时会手动设为 0
    , m_name("pans/tcp_server") {
}

TcpServer::~TcpServer() {
    for (auto& sock : m_socks) sock->close();
    m_socks.clear();
}

bool TcpServer::bind(const Address::ptr& addr) {
    Socket::ptr sock = Socket::CreateTCP(addr);
    if (!sock->bind(addr)) {
        PANS_LOG_ERROR(g_logger) << "bind fail errno=" << errno
            << " addr=" << addr->toString();
        return false;
    }
    if (!sock->listen()) {
        PANS_LOG_ERROR(g_logger) << "listen fail errno=" << errno
            << " addr=" << addr->toString();
        return false;
    }
    m_socks.push_back(sock);
    PANS_LOG_INFO(g_logger) << "server bind success: " << *sock;
    return true;
}

void TcpServer::startAccept(Socket::ptr sock) {
    while (!m_isStop.load()) {// 每一次恢复执行这个fiber，都会把全连接队列的取空
        Socket::ptr client = sock->accept();// 在这里把accept的fd挂载到全局的FdManager之上
        if (client) {
            if (m_recvTimeout > 0) {
                client->setRecvTimeout(m_recvTimeout);
            } else {
                client->setRecvTimeout(0);// 0 表示不超时
            }
            m_ioWorker->addTask(std::bind(&TcpServer::handleClient,
                                           shared_from_this(), client));
        } else {
            PANS_LOG_ERROR(g_logger) << "accept errno=" << errno
                << " errstr=" << strerror(errno);
        }
    }
}

bool TcpServer::start() {
    if (!m_isStop.load()) return true;
    m_isStop = false;
    for (auto& sock : m_socks) {
        m_acceptWorker->addTask(std::bind(&TcpServer::startAccept,
                                           shared_from_this(), sock));
    }
    return true;
}

void TcpServer::stop() {
    m_isStop = true;
    auto self = shared_from_this();
    m_acceptWorker->addTask([this, self]() {
        for (auto& sock : m_socks) {
            (void)sock->cancelAll();
            (void)sock->close();
        }
        m_socks.clear();
    });
}

void TcpServer::handleClient(Socket::ptr client) {
    // 基类默认实现：只打日志，子类应重写
    PANS_LOG_INFO(g_logger) << "handleClient: " << *client;
}

std::string TcpServer::toString(const std::string& prefix) {
    std::stringstream ss;
    ss << prefix << "[type=" << m_type
       << " name=" << m_name
       << " accept=" << (m_acceptWorker ? m_acceptWorker->getName() : "")
       << " recv_timeout=" << m_recvTimeout << "]\n";
    std::string pfx = prefix.empty() ? "    " : prefix;
    for (auto& sock : m_socks) {
        ss << pfx << pfx << *sock << "\n";
    }
    return ss.str();
}

} // namespace pans