#include <dlfcn.h>// 给hook_init用的
#include <mutex>
#include <poll.h>

#include <pans/hook.h>
#include <pans/fiber.h>
#include <pans/iomanager.h>
#include <pans/config/config.h>
#include <pans/fd_manager.h>

// 这个的用处暂时也就是用在下面的hook_init，一个模板用处吧
// 你看，这里就只是代表，想用XX()去处理这些函数，但是XX()的具体作用是什么
// 就是在下面的hook_init中决定的
#define HOOK_FUN(XX) \
    XX(sleep)       \
    XX(usleep)      \
    XX(nanosleep)   \
    XX(socket)      \
    XX(socketpair)  \
    XX(connect)     \
    XX(accept)      \
    XX(read)        \
    XX(readv)       \
    XX(recv)        \
    XX(recvfrom)    \
    XX(recvmsg)     \
    XX(recvmmsg)    \
    XX(write)       \
    XX(writev)      \
    XX(send)        \
    XX(sendto)      \
    XX(sendmsg)     \
    XX(close)       \
    XX(fcntl)       \
    XX(ioctl)       \
    XX(getsockopt)  \
    XX(setsockopt)

namespace pans {

namespace {// 定义在匿名空间当中，只在本文件中用到

thread_local bool t_hook_enable = false;
std::atomic<u64> s_connect_timeout{5000};

__attribute__((constructor(101))) void hook_init() noexcept
{// 总体而言，这个就是由dlsym(RTLD_NEXT, #name)找到所有name对应的函数地址，然后强转赋值给name ## _f 完成初始化 
    static std::once_flag once;
    try
    {
        std::call_once(once, [](){// 下面两行就是在表示XX()的作用了，然后最后一行就是分别对这些name的函数进行XX()处理
#define XX(name) \
            name ## _f = reinterpret_cast<name ## _fun>(dlsym(RTLD_NEXT, #name));\
            if(name ## _f == nullptr) std::abort();
            HOOK_FUN(XX)
#undef XX
        });
    }
    catch(...)
    {
        std::abort();
    }
}

bool HookRuntimeAvailable() noexcept
{
    return IsHookEnable() && IOManager::GetThis() != nullptr
                && Fiber::Current() != nullptr;
}

FdCtx::ptr GetFdContext(int fd, bool auto_create = false) noexcept
{// 就是从 单例类的FdManager中去获取对应fd的FdContext
    try
    {
        return FdManager::Instance().get(fd, auto_create);
    }
    catch(...)
    {
        return nullptr;
    }
}

struct WaitState
{
    static constexpr int PENDING = 0;
    static constexpr int READY = 1;
    IOManager* iom{nullptr};// 所属的IOManager，add进的目标
    Fiber::ptr fiber;// 这个最终会在schedule中被addTask移动走，所以是一次性的
    std::atomic<int> outcome{PENDING};
    std::atomic<bool> armed{false};// 只有在这个情况true下才会被schedule
    std::atomic<bool> scheduled{false};// 被调度时的标志，应该是一次性的

    bool claim(int value) noexcept
    {// 查看outcome状态变量是否为PENDING值，是则设置新值；否则返回false
        int expected = PENDING;// 这个原子变量的成员函数作用我又忘记了
        return outcome.compare_exchange_strong(expected,value);
    }

    void schedule() noexcept
    {// 检查前置状态要求，并设置scheduled状态变量，然后把fiber成员加入到任务队列
        if (!armed.load() || scheduled.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        try
        {
            if (fiber->getState() == Fiber::State::WAITING)
            {
                (void)fiber->wake();
            }
            iom->addTask(fiber);
        }
        catch(...)
        {}
    }
    // 对schedule的检查和包装吧，语义就是如果之前未修改outcome初始值，就暂时不执行入任务队列
    void arm() noexcept// 这几个状态变量的语义还是没太搞懂
    {// 设置arm状态变量，然后还得要求outcome变量不为初始值
        armed.store(true);
        if (outcome.load() != PENDING)
        {
            schedule();
        }
    }
};// struct WaitState

class WaitRegistration final
{// 就是
public:
    WaitRegistration(IOManager& iom, const std::shared_ptr<WaitState>& tinfo)
        : m_iom(iom)// 所以这个实际上就是在给IOManager注册取消回调
        , m_id(iom.registerCancellationAction([tinfo](){
            if (tinfo->claim(ECANCELED))// 这里是值捕获的tinfo，增加引用计数，所以WaitState的生命周期会一直到
            {// IOManager::m_waitCancellations这个容器的生命周期
                tinfo->schedule();// 所以可能外部的使用是，外面先调用WaitState::arm() 然后行为就只是设置一个状态变量的值
            }
        }))// 这个registerCancellationAction返回的是自增的注册的取消回调的数量
    {}
    
    ~WaitRegistration()
    {// 就只是从取消回调的容器里erase出m_id作为键的元素
        m_iom.unregisterCancellationAction(m_id);
    }

    explicit operator bool() const noexcept
    {
        return m_id != 0;
    }
private:
    IOManager& m_iom;
    u64 m_id;
}; // class WaitRegistration
// 所以从 fiber 的赋值来看，这个函数的语义就是挂起当前线程所执行的Fiber，并通过addEvent来监听事件发生，再把这个挂起的Fiber送入到任务队列当中
// 同时还注册到了取消回调当中
int WaitForEvent(int fd, IOManager::Event event, u64 timeout_ms, 
        const FdCtx::ptr& ctx = {}, u64 epoch = 0, 
        const std::atomic<bool>* stop_flag = nullptr) noexcept
{// 这个就是对前面的WaitState的使用了，可以好好看看和我这里判断的是否一致
    try
    {
        IOManager* iom = IOManager::GetThis();
        Fiber::ptr fiber = Fiber::GetThis();// 这个就是当前线程所正在执行的Fiber
        if (!iom || !fiber || fiber->getState() != Fiber::State::EXEC)
        {// 这就是前置检查，要求必须得是协程
            errno = ENOTSUP;
            return -1;
        }
        auto tinfo = std::make_shared<WaitState>();
        tinfo->iom = iom;
        tinfo->fiber = std::move(fiber);
        WaitRegistration registration(*iom, tinfo);// 这里还注册到了取消回调当中
        if (!registration)
        {
            errno = ECANCELED;
            return -1;
        }
        int ret = iom->addEvent(fd, event, [tinfo](){// 在这里挂载到epoll之上，并注册事件对应的处理，也就是这里的Lambda
            if(tinfo->claim(tinfo->iom->isShuttingDown() ? ECANCELED : WaitState::READY))
            {
                tinfo->schedule();// 它其实就是把本线程对应的fiber重新入任务队列
            }
        });
        if (ret != 0)
        {
            if(errno == 0)
            {
                errno = EIO;
            }
            return -1;
        }
        Timer::ptr timer;
        if (timeout_ms != INVALID64)
        {
            try
            {
                timer = iom->addTimer(timeout_ms, [tinfo, fd, event](){
                    if (!tinfo->claim(ETIMEDOUT))// 只有第一次claim才会成功，后续都不会成功
                    {
                        return;
                    }
                    (void)tinfo->iom->cancelEvent(fd, event);
                    tinfo->schedule();
                });
            }
            catch(...)
            {
                (void)iom->delEvent(fd, event);  
                if(iom->isShuttingDown())
                {
                    errno = ECANCELED;
                    return -1;
                } 
                throw;
            }
        }
        if (((ctx && ctx->getCancelEpoch(event == IOManager::Event::READ) != epoch)
            || (stop_flag && stop_flag->load(std::memory_order_acquire)))
            && tinfo->claim(ECANCELED))
        {// 这个就是这里的改进了，避免外部取消后，重新挂载，导致的新fd关联，触发的旧回调
            (void)iom->cancelEvent(fd, event);
        }
        tinfo->arm();// 你看果然吧，正如我那里思考的吧，果然就是这样使用的
        Fiber::YieldToHold(Fiber::WaitReason::IO);
        if (timer)
        {
            (void)timer->cancel();
        }
        int retcode = tinfo->outcome.load(std::memory_order_acquire);
        if(retcode == WaitState::READY)
        {
            return 0;// 除了从epoll_wait中返回的事件处理，其它什么超时返回都视为错误
        }
        errno = retcode == WaitState::PENDING ? ECANCELED : retcode;
    }
    catch(const std::bad_alloc&)
    {
        errno = ENOMEM;
    }
    catch(...)
    {
        errno = EIO;
    }
    return -1;
}

template <typename OriginFun, typename... Args>
static ssize_t DoIO(int fd, OriginFun fun, IOManager::Event event, 
                    int timeout_so, Args&&... args) noexcept
{
    if (!HookRuntimeAvailable())
    {
        return fun(fd, std::forward<Args>(args)...);
    }
    
    try
    {
        FdCtx::ptr ctx = FdManager::Instance().get(fd, true);
        if (!ctx || !ctx->isSocket() || ctx->getUserNonBlock())
        {// 这个就相当于是，只要用户自己本身对fd对应的socket设置了非阻塞，那就直接执行返回，因为用户有自己的设置需求
            return fun(fd, std::forward<Args>(args)...);
        }
        IOManager* iom = IOManager::GetThis();// 返回这个指定类型的超时时间
        const u64 timeout_ms = ctx->getTimeout(timeout_so);
        const bool reading = event == IOManager::Event::READ;//下面这两句，就是为了防止那个fd关闭后复用导致的新事件触发的旧回调
        const u64 epoch = ctx->getCancelEpoch(reading);
retry:
        if (iom->isShuttingDown())
        {
            errno = ECANCELED;
            return -1;
        }
        if (ctx->isClose())
        {
            errno = EBADF;
            return -1;
        }
        if (ctx->getCancelEpoch(reading) != epoch)
        {// 这个cancelEpoch就用在了这里，外部调用FdCtx::cancelWait时，就会导致自增
            errno = ECANCELED;// 从而这里就会检查一致，不一致，那就报错返回
            return -1;
        }
        ssize_t n = 0;
        do// 尝试执行一次IO
        {
            n = fun(fd, std::forward<Args>(args)...);
        }// 这就是防止操作，被信号中断的错误，反正需要完整的执行一次操作
        while(n == -1 && errno == EINTR);

        if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {// 这种情况就是对非阻塞未完成时，就把这个加入到事件监听，事件触发时，再进行未完成的操作
            if (WaitForEvent(fd, event, timeout_ms, ctx, epoch) != 0)
            {// 这个就是把本线程正在执行的fiber加入到事件监听当中
                return -1;
            }
            goto retry;
        }// 事件再次触发被切换回这个协程时，就走后续goto retry执行流，然后正常完成IO，就return n
        return n;
    }
    catch(const std::bad_alloc&)
    {
        errno = ENOMEM;
    }
    catch(...)
    {
        errno = EIO;
    }
    return -1;
}

enum class SleepResult : s8
{
    READY = 0,
    CANCELED = 1,
    FAILED = 2
};// enum class SleepResult
    
SleepResult WaitForTimer(Timer::Duration duration) noexcept
{// 这个就是对WaitForEvent的简写版，就只有定时任务监听，旧简单很多，其它逻辑都是一样的
    try
    {
        IOManager* iom = IOManager::GetThis();// 这是为了给后面的WaitState使用的
        Fiber::ptr fiber = Fiber::GetThis();
        if (!iom || !fiber || fiber->getState() != Fiber::State::EXEC)
        {
            return SleepResult::FAILED;
        }
        auto tinfo = std::make_shared<WaitState>();
        tinfo->iom = iom;
        tinfo->fiber = std::move(fiber);
        WaitRegistration registration(*iom, tinfo);// 这就是注册一次取消回调嘛
        if (!registration)
        {
            errno = ECANCELED;
            return SleepResult::CANCELED;
        }
        Timer::ptr timer = iom->addTimer(duration, [tinfo](){
            if (tinfo->claim(tinfo->iom->isShuttingDown() ? ECANCELED : WaitState::READY))
            {
                tinfo->schedule();
            }
        });
        tinfo->arm();
        Fiber::YieldToHold(Fiber::WaitReason::Timer);
        (void)timer->cancel();
        int ret = tinfo->outcome.load(std::memory_order_acquire);
        if (ret == WaitState::READY)
        {
            return SleepResult::READY;// 这个才是正常延后处理IO的常规返回
        }
        errno = ret == WaitState::PENDING ? ECANCELED : ret;
    }
    catch(...)
    {
        errno = IOManager::GetThis()->isShuttingDown() ? ECANCELED : EIO;
    }
    return SleepResult::CANCELED;
}

}// namespace

bool IsHookEnable() noexcept
{
    return t_hook_enable;
}

void SetHookEnable(bool flag) noexcept
{
    t_hook_enable = flag;
}

}// namespace pans

extern "C"{

#define XX(name) name ## _fun name ## _f = nullptr;
    HOOK_FUN(XX) //就是在这里执行定义和初始化，然后在hook_int那边执行赋值
#undef XX

unsigned int sleep(unsigned int seconds)// 比如切换回run主循环体
{// 这个重构实现的sleep-hook，就不是休眠当前线程，而是休眠当前协程，切换回调用协程，去处理其它逻辑
    if (!pans::HookRuntimeAvailable())
    {
        return sleep_f(seconds);
    }
    const auto started = std::chrono::steady_clock::now();
    pans::SleepResult ret = pans::WaitForTimer(std::chrono::milliseconds(static_cast<u64>(seconds) * 1000U));
    if(ret == pans::SleepResult::READY)
    {
        return 0;
    }
    if (ret == pans::SleepResult::CANCELED)
    {// 如果是返回的被取消的语义，就返回距目标休眠时间还剩多少时间
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
        return static_cast<u64>(elapsed) >= seconds ? 0 : seconds - static_cast<unsigned int>(elapsed);
    }
    return sleep_f(seconds);
}

int usleep(useconds_t usec)
{// 就是时间参数是以微妙为单位
    if (!pans::HookRuntimeAvailable())
    {
        return usleep_f(usec);
    }
    const auto timeout = std::chrono::milliseconds((static_cast<u64>(usec) + 999U) / 1000U);
    pans::SleepResult ret = pans::WaitForTimer(timeout);
    if (ret == pans::SleepResult::READY)
    {
        return 0;
    }
    else if(ret == pans::SleepResult::CANCELED)
    {
        return -1;
    }
    return usleep_f(usec);
}
// POSIX要求的是，返回时，剩余时间回填进入rem参数，一个秒级单位，一个纳秒级单位
int nanosleep(const struct timespec* req, struct timespec* rem)
{// 第一个参数存的是需要睡眠的时间，另一个参数是输出参数代表还剩多少时长没睡
    if(!pans::HookRuntimeAvailable() || req == nullptr || req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L)
    {
        return nanosleep_f(req, rem);
    }// 先把两个参数转成毫秒单位的时间
    const u64 timeout_ms = static_cast<u64>(req->tv_sec) * 1000U + (static_cast<u64>(req->tv_nsec) + 999999U) / 1000000U;
    const auto started = std::chrono::steady_clock::now();
    pans::SleepResult ret = pans::WaitForTimer(std::chrono::milliseconds(timeout_ms));
    if(ret == pans::SleepResult::READY)
    {// 这个应该就是原生nanosleep的返回作用吧
        if(rem != nullptr)
        {
            rem->tv_sec = 0;
            rem->tv_nsec = 0;
        }
        return 0;
    }
    if (ret == pans::SleepResult::CANCELED)
    {
        if (rem != nullptr)
        {
            const auto elapsed = std::chrono::steady_clock::now() - started;
            const auto requested = std::chrono::seconds(req->tv_sec) + std::chrono::nanoseconds(req->tv_nsec);
            const auto left = requested > elapsed ? (requested - elapsed) : decltype(requested)::zero();
            rem->tv_sec = std::chrono::duration_cast<std::chrono::seconds>(left).count();
            rem->tv_nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(left - std::chrono::seconds(rem->tv_sec)).count();
        }
        return -1;
    }
    return nanosleep_f(req, rem);
}
// 在FdCtx::ptr构造指向对象FdCtx时，就会设置fd为非阻塞，所以实现起来也很简单就是直接创建fd(默认非阻塞)，然后通过单例FdManager返回对应的指针即可
int socket(int domain, int type, int protocol) noexcept
{// 这个改造的语义，就是返回一个保存在FdCtx容器中的FdCtx::ptr
    if (!pans::HookRuntimeAvailable())
    {
        return socket_f(domain, type, protocol);
    }
    int fd = socket_f(domain, type, protocol);
    if (fd == -1)
    {
        return fd;
    }
    (void)pans::GetFdContext(fd, true);
    return fd;// 在上面构造FdCtx::ptr就会构造FdCtx，就会设置fd非阻塞，这时的状态就会是userNonBlock = false;
}

int socketpair(int domain, int type, int protocol, int sv[2]) noexcept
{// 这个和上面hook-socket是一样的，就只是这里把pair的两个socket都获得FdCtx::ptr
    if (!pans::HookRuntimeAvailable())
    {
        return socketpair_f(domain, type, protocol, sv);
    }
    int ret = socketpair_f(domain, type, protocol, sv);
    if (ret == 0)// 那你这里怎么不检查错误返回了
    {
        (void)pans::GetFdContext(sv[0], true);
        (void)pans::GetFdContext(sv[1], true);
    }
    return ret;
}

int connect(int sockfd, const struct sockaddr* addr, socklen_t addrlen)
{// 这个主要就是从配置模块读取超时时间，然后实现是调用connect_with_timeout
    static std::once_flag once;
    try
    {
        std::call_once(once, [](){
            auto config = pans::Config::Lookup<int>("tcp.connect.timeout", 5000, "TCP connect timeout(ms)");
            if (!config)
            {
                return;
            }
            int timeout = config->getValue();
            pans::s_connect_timeout.store(timeout < 0 ? INVALID64 :
                                          static_cast<u64>(timeout), std::memory_order_release);
            config->addListener([](const int&, const int& new_val){
                pans::s_connect_timeout.store(new_val < 0 ? INVALID64 : static_cast<u64>(new_val),std::memory_order_release);
            });
        });
    }
    catch(...)
    {}
    return connect_with_timeout(sockfd, addr, addrlen, pans::s_connect_timeout.load(std::memory_order_acquire));
}

int accept(int s, struct sockaddr* addr, socklen_t* addrlen)
{// 这个就完全交给DoIO去做，然后这里hook-改造之下还要加入到FdManager中管理
    int fd = pans::DoIO(s, accept_f, pans::IOManager::Event::READ, SO_RCVTIMEO, addr, addrlen);
    if (fd >= 0 && pans::HookRuntimeAvailable())
    {
        (void)pans::GetFdContext(fd, true);
    }
    return fd;
}

ssize_t read(int fd, void* buf, size_t count)
{
    return pans::DoIO(fd, read_f, pans::IOManager::Event::READ, SO_RCVTIMEO, buf, count);
}

ssize_t readv(int fd, const struct iovec* iov, int iovcnt)
{
    return pans::DoIO(fd, readv_f, pans::IOManager::Event::READ, SO_RCVTIMEO, iov, iovcnt);
}

ssize_t recv(int sockfd, void* buf, size_t len, int flags)
{
    return pans::DoIO(sockfd, recv_f, pans::IOManager::Event::READ, SO_RCVTIMEO, buf, len, flags);
}

ssize_t recvfrom(int sockfd, void* buf, size_t len, int flags, struct sockaddr* src_addr, socklen_t* addrlen)
{
    return pans::DoIO(sockfd, recvfrom_f, pans::IOManager::Event::READ, SO_RCVTIMEO, buf, len, flags, src_addr, addrlen);
}

ssize_t recvmsg(int sockfd, struct msghdr* msg, int flags)
{
    return pans::DoIO(sockfd, recvmsg_f, pans::IOManager::Event::READ, SO_RCVTIMEO, msg, flags);
}

int recvmmsg(int sockfd, struct mmsghdr* msgvec, unsigned int vlen, int flags, struct timespec* timeout)
{
    return pans::DoIO(sockfd, recvmmsg_f, pans::IOManager::Event::READ, SO_RCVTIMEO, msgvec, vlen, flags, timeout);
}

ssize_t write(int fd, const void* buf, size_t count)
{
    return pans::DoIO(fd, write_f, pans::IOManager::Event::WRITE, SO_SNDTIMEO, buf, count);
}

ssize_t writev(int fd, const struct iovec* iov, int iovcnt)
{
    return pans::DoIO(fd, writev_f, pans::IOManager::Event::WRITE, SO_SNDTIMEO, iov, iovcnt);
}

ssize_t send(int s, const void* msg, size_t len, int flags)
{
    return pans::DoIO(s, send_f, pans::IOManager::Event::WRITE, SO_SNDTIMEO, msg, len, flags);
}

ssize_t sendto(int s, const void* msg, size_t len, int flags, const struct sockaddr* to, socklen_t tolen)
{
    return pans::DoIO(s, sendto_f, pans::IOManager::Event::WRITE, SO_SNDTIMEO, msg, len, flags, to, tolen);
}

ssize_t sendmsg(int s, const struct msghdr* msg, int flags)
{
    return pans::DoIO(s, sendmsg_f, pans::IOManager::Event::WRITE, SO_SNDTIMEO, msg, flags);
}

int close(int fd)
{// 就是清理所有与fd有关的容器咯，一个就是它本身也就是FdManager
    try// 还有一个就是IOManager的FdContext
    {
        pans::FdCtx::ptr ctx = pans::FdManager::Instance().get(fd);
        if (ctx)
        {
            ctx->markClosed();
            (void)pans::IOManager::CancelFdAcrossManagers(fd);
        }
        pans::FdManager::Instance().close(fd);
    }
    catch(...)
    {}
    return close_f(fd);
}

int fcntl(int fd, int cmd, ...)
{// 其实主要就是cmd为：F_SETFL 和 F_GETFL 两种情况，然后额外加入的就是我们这里不管用户是什么都是非阻塞
    va_list va;// 然后 F_GETFL 返回的时候，就要考虑 去掉 我们额外加上的非阻塞的状态，才能返回
    va_start(va, cmd);
    switch(cmd)
    {
    case F_SETFL:
    {
        int arg = va_arg(va, int);
        va_end(va);
        pans::FdCtx::ptr ctx = pans::GetFdContext(fd, pans::HookRuntimeAvailable());
        if(!ctx || ctx->isClose() || !ctx->isSocket())
        {
            return fcntl_f(fd, cmd, arg);
        }// 下面要做的就是不管什么，都设置成非阻塞，然后userNonBlock记录用户的设置
        const bool user_nonblock = (arg & O_NONBLOCK) != 0;
        arg |= O_NONBLOCK;
        int ret = fcntl_f(fd, cmd, arg);
        if(ret == 0)
        {
            ctx->setUserNonBlock(user_nonblock);
        }
        return ret;
    }  
    case F_GETFL:
    {// get的话，就是要注意因为我们是强制设置的非阻塞，所以得去除掉这个影响
        va_end(va);
        int arg = fcntl_f(fd, cmd);
        pans::FdCtx::ptr ctx = pans::GetFdContext(fd);
        if(arg < 0 || !ctx || ctx->isClose() || !ctx->isSocket())
        {
            return arg;
        }
        if(ctx->getUserNonBlock())
        {
            return arg | O_NONBLOCK;
        }
        return arg & ~O_NONBLOCK;
    }
    case F_DUPFD:
#ifdef F_DUPFD_CLOEXEC
    case F_DUPFD_CLOEXEC:
#endif
    case F_SETFD:
    case F_SETOWN:
    case F_SETSIG:
    case F_SETLEASE:
    case F_NOTIFY:
#ifdef F_SETPIPE_SZ
    case F_SETPIPE_SZ:
#endif
#ifdef F_ADD_SEALS
    case F_ADD_SEALS:
#endif
    {
        int arg = va_arg(va, int);
        va_end(va);
        return fcntl_f(fd, cmd, arg);
    }
    case F_GETFD:
    case F_GETOWN:
    case F_GETSIG:
    case F_GETLEASE:
#ifdef F_GETPIPE_SZ
    case F_GETPIPE_SZ:
#endif
#ifdef F_GET_SEALS
    case F_GET_SEALS:
#endif
    {
        va_end(va);
        return fcntl_f(fd, cmd);
    }
    case F_SETLK:
    case F_SETLKW:
    case F_GETLK:
#ifdef F_OFD_SETLK
    case F_OFD_SETLK:
    case F_OFD_SETLKW:
    case F_OFD_GETLK:
#endif
    {
        struct flock* arg = va_arg(va, struct flock*);
        va_end(va);
        return fcntl_f(fd, cmd, arg);
    }
#ifdef F_GETOWN_EX
    case F_GETOWN_EX:
    case F_SETOWN_EX:
    {
        struct f_owner_ex* arg = va_arg(va, struct f_owner_ex*);
        va_end(va);
        return fcntl_f(fd, cmd, arg);
    }
#endif
    default:
        va_end(va);
        return fcntl_f(fd, cmd);
    }
}

int ioctl(int fd, unsigned long request, ...)
{// hook改造只针对非阻塞设置（不管可变参数代表什么，都设置非阻塞，然后记录用户的原始意图），其它都是原生调用
    va_list va;
    va_start(va, request);
    void* arg = va_arg(va, void*);
    va_end(va);
    if (request == FIONBIO)
    {// 就只对非阻塞模式的设置起作用，其它都是调用原生ioctl
        int* requested = static_cast<int*>(arg);// 获取可变参数，记录用户是否设置非阻塞的原始意图
        pans::FdCtx::ptr ctx = pans::GetFdContext(fd, pans::HookRuntimeAvailable());
        if (requested != nullptr && ctx && !ctx->isClose() && ctx->isSocket()) 
        {
            const int nonblock = 1;
            int ret = ioctl_f(fd, request, &nonblock);
            if (ret == 0)
            {
                ctx->setUserNonBlock(*requested != 0);// 记录用户的原始意图
            }
            return ret;
        }
    }
    return ioctl_f(fd, request, arg);
}

int getsockopt(int sockfd, int level, int optname, void* optval, socklen_t* optlen) noexcept
{
    return getsockopt_f(sockfd, level, optname, optval, optlen);
}

int setsockopt(int sockfd, int level, int optname, const void* optval, socklen_t optlen) noexcept
{// 就是这个设置只是针对发送和接收的超时时间的，不能设置其它
    int ret = setsockopt_f(sockfd, level, optname, optval, optlen);
    if(ret != 0 || level != SOL_SOCKET || (optname != SO_RCVTIMEO && optname != SO_SNDTIMEO)
        || optval == nullptr || optlen < sizeof(timeval))
    {// 所以这里的有效性判断也就是判断和超时时间相关的设置
        return ret;
    }
    pans::FdCtx::ptr ctx = pans::GetFdContext(sockfd, pans::HookRuntimeAvailable());
    if (ctx)
    {
        const timeval* v = static_cast<const timeval*>(optval);
        const u64 seconds = static_cast<u64>(v->tv_sec);
        const u64 micros = static_cast<u64>(v->tv_usec);
        u64 timeout_ms = INVALID64;
        if(seconds != 0 || micros != 0)
        {
            timeout_ms = seconds > (std::numeric_limits<u64>::max() - 999U) / 1000U
                ? std::numeric_limits<u64>::max() - 1U
                : seconds * 1000U + (micros + 999U) / 1000U;
        }// 你看这就是在设置对应optname类型的超时时间
        ctx->setTimeout(optname, timeout_ms);
    }
    return ret;
}

int connect_with_timeout(int fd, const struct sockaddr* addr, socklen_t addrlen, u64 timeout_ms)
{// 把对应fd，连接到 sockaddr 对应的地址上，然后就可以进行后续的发送数据，接收数据了
    if (!pans::HookRuntimeAvailable())
    {
        return connect_f(fd, addr, addrlen);
    }
    
    try
    {
        pans::FdCtx::ptr ctx = pans::FdManager::Instance().get(fd, true);
        if (!ctx || ctx->isClose())
        {
            errno = EBADF;
            return -1;
        }
        if (!ctx->isSocket() || ctx->getUserNonBlock())
        {// 这里就是不走hook改造accept的逻辑
            return connect_f(fd, addr, addrlen);
        }
        // 下面就是hook-改造的逻辑：非阻塞connect一次，根据返回值判断：成功就直接返回，没connect上，就加入事件监听
        const auto epoch = ctx->getCancelEpoch(false);
        int n = connect_f(fd, addr, addrlen);
        if(n == 0)
        {
            return 0;
        }
        else if(n != -1 || errno != EINPROGRESS)
        {
            return -1;
        }
        int ret = pans::WaitForEvent(fd, pans::IOManager::Event::WRITE, timeout_ms, ctx, epoch);
        if (ret != 0)
        {
            return -1;
        }
        if (ctx->getCancelEpoch(false) != epoch)
        {
            errno = ECANCELED;
            return -1;
        }// 就是尝试读取错误信息呗，没有就返回，其实有些地方还是怪怪的
        int error = 0;
        socklen_t len = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len))
        {
            return -1;
        }
        if (error != 0)
        {
            errno = error;
            return -1;
        }
        return 0;
    }
    catch(const std::bad_alloc&)
    {
        errno = ENOMEM;
    }
    catch(...)
    {
        errno = EIO;
    }
    return -1;
}

}// extern "C"

#undef HOOK_FUN