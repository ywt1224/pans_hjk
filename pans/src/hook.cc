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
        int ret = iom->addEvent(fd, event, [tinfo](){
            if(tinfo->claim(tinfo->iom->isShuttingDown() ? ECANCELED : WaitState::READY))
            {
                tinfo->schedule();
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
                    if (!tinfo->claim(ETIMEDOUT))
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
            SleepResult::READY;// 这个才是正常延后处理IO的常规返回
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

}// extern "C"