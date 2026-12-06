#include <fcntl.h>
#include <mutex>
#include <sys/socket.h>
#include <sys/stat.h>

#include <pans/hook.h>
#include <pans/fd_manager.h>

namespace pans {

FdCtx::FdCtx(int fd)
    : m_fd(fd)// fd 的赋值，在这里已经完成，初始化函数里完成的任务大部分是检查
{// 然后实际那些fd的非阻塞啥的，这里都没有设置，都是由外部设置，然后传入到这里来的
    initialize();
}

void FdCtx::initialize() noexcept
{
    struct stat status{};
    if (m_initialized || m_fd < 0 || ::fstat(m_fd, &status) != 0)
    {// 这里的条件判断有一个短路行为，
        m_initialized = false;
        return;
    }
    m_initialized = true;
    m_socket = S_ISSOCK(status.st_mode);// 标记是否是网络socket
    if (!m_socket)
    {
        return;
    }
    const int flags = fcntl_f(m_fd, F_GETFL, 0);// 这个标记的具体含义是什么捏
    if (flags < 0)
    {
        m_initialized = false;
        m_socket = false;
        return;
    }// 这里就是获取用户创建fd时，是否设置了非阻塞，然后设置这个用户非阻塞的标记
    const bool nonblocking = (flags & O_NONBLOCK) != 0;
    m_userNonBlock.store(nonblocking, std::memory_order_relaxed);
    if (!nonblocking && fcntl_f(m_fd, F_SETFL, flags | O_NONBLOCK) != 0)
    {// 就算用户没有设置成非阻塞，这里都默认设置成非阻塞
        m_initialized = false;
        m_socket = false;
        return;
    }
    m_systemNonBlock = true;// 你看这个变量就是默认设置非阻塞的含义咯
}

void FdCtx::setTimeout(int type, u64 milliseconds) noexcept
{
    if (type == SO_RCVTIMEO)
    {
        m_recvTimeout.store(milliseconds, std::memory_order_release);
    }
    else if(type == SO_SNDTIMEO)
    {
        m_sendTimeout.store(milliseconds, std::memory_order_release);
    }
}

u64 FdCtx::getTimeout(int type) const noexcept
{
    if (type == SO_RCVTIMEO)
    {
        return m_recvTimeout.load(std::memory_order_acquire);
    }
    else if(type == SO_SNDTIMEO)
    {
        return m_sendTimeout.load(std::memory_order_acquire);
    }
    return INVALID64;
}

FdCtx::ptr FdManager::get(int fd, bool auto_create)
{
    if (fd < 0)
    {
        return nullptr;
    }
    {
        std::shared_lock lock(m_mutex);// 加共享读锁
        const auto it = m_contexts.find(fd);
        if (it != m_contexts.end())
        {// 读锁下查找，找到直接返回
            return it->second;
        }
        if (!auto_create)
        {// 未找到，且无需创建则返回 nullptr；
            return nullptr;
        }
    }// 未找到，且需要创建，这里再通过独占写锁，再查找一次，避免上述释放锁过程，新建FdCtx
    std::unique_lock lock(m_mutex);
    if (const auto it = m_contexts.find(fd); it != m_contexts.end())
    {
        return it->second;
    }
    auto created = std::make_shared<FdCtx>(fd);
    m_contexts.emplace(fd, created);
    return created;
}

void FdManager::del(int fd)
{
    std::unique_lock lock(m_mutex);
    m_contexts.erase(fd);
}

void FdManager::close(int fd)
{
    FdCtx::ptr context;
    {
        std::unique_lock lock(m_mutex);
        const auto it = m_contexts.find(fd);
        if (it == m_contexts.end())
        {
            return;
        }
        context = it->second;
        context->markClosed();// 这里就只是标记了一下，没有执行close(fd)
        m_contexts.erase(it);// 那从这里设计来看，应该就是close(fd)的调用，也交给外部去做
    }// 毕竟创建的时候，这个fd也是外部传入进来的
}

std::vector<FdCtx::ptr> FdManager::getAll() const
{
    std::shared_lock lock(m_mutex);
    std::vector<FdCtx::ptr> result;
    result.reserve(m_contexts.size());
    for (const auto& [_, context] : m_contexts)
    {
        result.push_back(context);
    }
    return result;
}

}// namespace pans