#include <cstring>
#include <shared_mutex>
#include <unordered_set>
#include <sys/epoll.h>
#include <sys/eventfd.h>

#include <pans/logger/log.h>
#include <pans/iomanager.h>
#include <pans/macros.h>

namespace pans {
namespace{

const LoggerPtr g_logger = PANS_LOG_NAME("system");
constexpr int MAX_EPOLL_TIMEOUT_MS = 3000;
constexpr std::size_t MAX_EPOLL_EVENTS = 256;
constexpr u64 WAKE_TOKEN = MAX_U64;

[[nodisacrd]] std::unordered_set<IOManager*>& GetIOManagerRegistry()
{// C++11之后线程安全，就是这样一个全局静态变量
    static auto* manager = new std::unordered_set<IOManager*>;
    return *manager;
}

[[nodiscard]] std::mutex& GetIOManagerMutex()
{
    static auto* s_mutex = new std::mutex;
    return *s_mutex;
}

void LogEpollError(const char* operation, int fd) noexcept
{
    const int error = errno;
    LOG_ERROR << operation << " fd=" << fd << " failed: errno=" 
              << error << " (" << std::strerror(error) << ")";
}

}// namespace 

struct IOManager::Impl
{
    struct EventContext// 对事件的封装吧，就两个成员，一个具体事件，一个所属的IOManager
    {// 就是对fd触发对应类型事件后的处理，可以是fiber，也可以是callback
        using Callback = std::function<void()>;
        using Action = std::variant<std::monostate, Fiber::ptr, Callback>;
        Scheduler* scheduler{nullptr};
        Action action;

        [[nodiscard]] bool valid() const noexcept
        {// 判断事件是否有效，这就很简单啊，毕竟只有两个成员，就是看这两个成员是否有效
            if (scheduler == nullptr)
            {
                return false;
            }
            if (const auto* fiber = std::get_if<Fiber::ptr>(&action))
            {
                return static_cast<bool>(*fiber);
            }
            if (const auto* callback = std::get_if<Callback>(&action))
            {
               return static_cast<bool>(*callback); 
            }  
            return false;
        }

        void reset() noexcept
        {
            scheduler = nullptr;
            action.emplace<std::monostate>();
        }
    };// struct EventContext
    // 这两静态断言是干嘛的？
    static_assert(std::is_nothrow_move_constructible_v<EventContext>);
    static_assert(std::is_nothrow_move_assignable_v<EventContext>);

    struct FdContext
    {// 这就是对外提供的FdContext，外部就是使用这个来注册关注fd的读写事件，所以有两个EventContext
        explicit FdContext(int descriptor)
            : fd(descriptor)
        {}

        [[nodiscard]] EventContext& context(Event event)
        {// 就是根据外部传入的事件类型，返回这里拥有的 EventContext
            if (event == Event::READ)
            {
                return read;
            }
            if (event == Event::WRITE)
            {
                return write;
            }
            throw std::invalid_argument("invalid IO event");
        }

        void advanceGeneration() noexcept
        {
            ++generation;
            if (generation == 0U)// 这个就是无符号整型的回环，加到最大，就从1开始
            {// 那不就有一点点问题了咩，不就重复了咩
                generation = 1U;
            }
        }

        std::mutex mutex;
        EventContext read;
        EventContext write;
        s32 fd{-1};
        u32 events{0U};// 这两个成员的作用还得去看看
        u32 generation{1};
    };// struct FdContext

    [[nodiscard]] FdContext* findContext(int fd) const
    {// 根据fd，在m_contexts的map当中，查找对应的键值对，然后返回指针
        std::shared_lock lock(m_contextsMutex);
        const auto it = m_contexts.find(fd);
        return it == m_contexts.end() ? nullptr : it->second.get();
    }

    [[nodiscard]] FdContext* getOrCreateContext(int fd)
    {//存在则取走，否则通过try_emplace创建，然后再返回
        {
            std::shared_lock lock(m_contextsMutex);
            const auto it = m_contexts.find(fd);
            if (it != m_contexts.end())
            {
                return it->second.get();
            }
        }// fd肯定不在map当中作为键，否则就在上面得分支return了
        std::unique_lock lock(m_contextsMutex);
        auto [it, inserted] = m_contexts.try_emplace(fd);
        if (inserted)// 那这里为什么不直接使用常用做法，就是直接m_contexts[fd] = std::make_unique<FdContext>(fd);呢？
        {
            it->second = std::make_unique<FdContext>(fd);
        }
        return it->second.get();
    }

    [[nodiscard]] bool updateInterest(FdContext& context, u32 new_events)
    {//注意这个是要在epoll_fd通过epoll_ctl进行操作，所以需要先确定对epoll得操作类型
        const int operation = context.events == 0U ? EPOLL_CTL_ADD : (new_events == 0U ? EPOLL_CTL_DEL : EPOLL_CTL_MOD);
        epoll_event event{};
        event.events = EPOLLET;
        if (new_events & static_cast<u32>(Event::READ))
        {// 这些个逻辑分支，到底是怎么判断的呢，就是外部传入的这个参数，都是按位操作吗
            event.events |= EPOLLIN;
        }
        if (new_events & static_cast<u32>(Event::WRITE))
        {
            event.events |= EPOLLOUT;
        }
        event.data.u64 = (static_cast<u64>(context.generation) << 32U) | static_cast<u32>(context.fd); 
        if(::epoll_ctl(m_epollFd, operation, context.fd, &event))
        {// 这里是返回错误码才会进行处理
            if (new_events == 0U && (errno == EBADF || errno == ENOENT))
            {// 这个就不算错误，因为错误码是fd无效，同时执行的是EPOLL_CTL_DEL
                context.advanceGeneration();
                context.events = 0U;
                return true;
            }
            LogEpollError("epoll_ctl", context.fd);
            return false;
        }
        if (new_events == 0U)
        {// 那这个的意思就是只有在EPOLL_CTL_DEL时才会对版本号自增一
            context.advanceGeneration();
        }
        context.events = new_events;
        return true;
    }

    [[nodiscard]] EventContext takeEvent(FdContext& context, Event event)
    {// FdContext::context 返回的是引用，所以外部的修改，会影响到对应结构体的成员
        EventContext result = std::move(context.context(event));
        context.context(event).reset();// reset 就只是一个emplace，这不会内存泄漏吗？
        return result;
    }

    void dispatch(EventContext event) noexcept
    {//核心就是把EventContext的Action通过addTask添加到任务队列当中，后面就交给Scheduler的run去消费
        if (!event.valid())
        {
            return;
        }
        
        try
        {
            if (auto* callback = std::get_if<EventContext::Callback>(&event.action))
            {
                event.scheduler->addTask(std::move(*callback));
            }
            else if (auto* fiber = std::get_if<Fiber::ptr>(&event.action))
            {
                if ((*fiber)->getState() == Fiber::State::WAITING)
                {
                    (void)(*fiber)->wake();// 就只是把状态置为了READY，后面影响Scheduler取任务时判断，是否可以执行了
                }
                event.scheduler->addTask(std::move(*fiber));
            }
        }
        catch(const std::exception& exception)
        {
            LOG_ERROR << "could not dispatch IO event: " << exception.what();
        }
        catch(...)
        {
            LOG_ERROR << "could not dispatch IO event: unknown error";
        }
    }

    static_assert(static_cast<u32>(Event::READ) == static_cast<u32>(EPOLLIN));
    static_assert(static_cast<u32>(Event::WRITE) == static_cast<u32>(EPOLLOUT));
    void processReadyEvent(const epoll_event& event)
    {// 感觉这个函数就是用在从epoll_wait返回之后的对对应epoll_event的处理，就是和dispatch配合起来去对触发事件的fd进行响应
        const u64 token = event.data.u64;
        if (token == WAKE_TOKEN)
        {// 这里就是如果是wake_fd，则尝试从wake_fd中读出数据，然后就直接返回，因为本来也就是一个唤醒的作用
            u64 value = 0;
            while (::read(m_wakeFd, &value, sizeof(value)) < 0 && errno == EINTR)
            {}
            return;
        }// 下面就是开始根据从wait返回的epoll_event找到对应的处理函数，并调用了
        FdContext* context = findContext(static_cast<int>(static_cast<u32>(token)));
        if (context == nullptr)
        {
            return;
        }
        EventContext read_context;
        EventContext write_context;
        std::size_t triggered = 0;
        {// 下面就是从触发的epoll_event的token找到对应的事件进行调用，实际就只是看触发了读还是写，然后就dispatch对应的EventContext
            std::lock_guard lock(context->mutex);
            if (context->generation != static_cast<u32>(token >> 32U) || context->events == 0U)
            {// 如果版本号不对，或者不关注任何事件，那就直接丢弃对这个epoll_event的处理，直接返回
                return;
            }// 下面就是根据实际触发的事件类型，重新注册到epoll_fd之上，然后拿走对应类型的EventContext去dispatch处理
            u32 ready_bits = event.events;
            if (ready_bits & (EPOLLERR | EPOLLHUP))
            {// 然后就是这一块的逻辑，得去清理一下，就是这些位操作，到底是做了什么动作
                ready_bits |= EPOLLET | ((EPOLLIN | EPOLLOUT) & context->events);// 到这里context->events不可能为0，所以一定会给ERR包装上关心的事件
            }
            u32 ready = ready_bits & (EPOLLIN | EPOLLOUT) & context->events;// 得到读写类型和注册类型的交集
            if (ready == 0U)// 内核返回的事件类型都不是我们在context中注册关心的
            {// 这个情况就直接返回
                return;
            }
            const u32 registered = context->events;// 实际注册关心的
            const u32 remaining = registered & ~ready;// 实际注册关心的类型，但是本次没有发生
            u32 dispatch_events = ready;// 重新把关心但本次没有发生的，重新ctl上去，这是ET模式的关键，ET是边缘触发，所以处理一次，就要重新注册，这样才不会漏触发
            if (!updateInterest(*context, remaining))// 如果注册关心的事件这次都发生了，那就del，下次再addEvent加入，避免ET模式下没读完数据，下次就不触发了
            {
                dispatch_events = registered;
                context->events = 0U;
                context->advanceGeneration();
            }
            if (dispatch_events & static_cast<u32>(Event::READ))
            {
                read_context = takeEvent(*context, Event::READ);
                ++triggered;
            }
            if (dispatch_events & static_cast<u32>(Event::WRITE))
            {
                read_context = takeEvent(*context, Event::WRITE);
                ++triggered;
            }  
        }
        m_pendingEventCount.fetch_add(triggered, std::memory_order_acq_rel);
        dispatch(std::move(read_context));
        dispatch(std::move(write_context));
    }
    
// 成员
    std::atomic<bool> m_shuttingDown{fasle};
    std::mutex m_mutex;
    std::unordered_map<u64, std::function<void()>> m_waitCancellations;
    u64 m_nextWaitRegistration{0};
    int m_epollFd{-1};
    int m_wakeFd{-1};
    std::atomic<std::size_t> m_pendingEventCount{0};
    mutable std::shared_mutex m_contextsMutex;// 管理的FdContext map，以及对应的锁
    std::unordered_map<int, std::unique_ptr<FdContext>> m_contexts;
};// struct IOManager::Impl



}// namespace pans