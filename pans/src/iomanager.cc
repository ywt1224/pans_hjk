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

[[nodiscard]] std::unordered_set<IOManager*>& GetIOManagerRegistry()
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
// 更新epoll_fd之上挂载的关注事件类型，然后也要更新对应FdContext的events
    [[nodiscard]] bool updateInterest(FdContext& context, u32 new_events)
    {//注意这个是要在epoll_fd通过epoll_ctl进行操作，所以需要先确定对epoll得操作类型
        const int operation = context.events == 0U ? EPOLL_CTL_ADD : (new_events == 0U ? EPOLL_CTL_DEL : EPOLL_CTL_MOD);
        epoll_event event{};
        event.events = EPOLLET | EPOLLEXCLUSIVE;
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
        context.context(event).reset();// reset 就只是一个emplace,实际所有权已经到result之上了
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
        if (token == WAKE_TOKEN)// 所以这里区分不同事件就是通过 event.data.u64 来的，然后 m_contexts 的键也是这个token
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
                write_context = takeEvent(*context, Event::WRITE);
                ++triggered;
            }  
        }
        m_pendingEventCount.fetch_sub(triggered, std::memory_order_acq_rel);
        dispatch(std::move(read_context));
        dispatch(std::move(write_context));
    }

    void cancelEvents() noexcept// 从语义上来看就是CTL_DEL所有的事件，然后dispatch所有还剩下的执行任务
    {// 关闭fd啥的，这里就没做，交给用户外部去做的
        std::vector<EventContext> canceled;
        std::size_t removed = 0;
        std::unique_lock contexts_lock(m_contextsMutex);
        for (auto& [_, context_owner] : m_contexts)
        {// context_owner 就是一个 std::unique_ptr<FdContext>
            FdContext& context = *context_owner;
            std::lock_guard context_lock(context.mutex);
            if (context.events == 0U)
            {// 这个就是每次从epoll_fd上，CTL_DEL都会有重置的操作，而且FdContext中的EventContext都是一次性的，都会被移动走
                continue;// 这种情况就是已经达到了CTL_DEL的目的
            }
            epoll_event ignored{};// 到这里就完成了取消这个语义的所有动作，就是把对应fd从epoll_fd上摘除
            (void)::epoll_ctl(m_epollFd, EPOLL_CTL_DEL, context.fd, &ignored);
            if (context.events & static_cast<u32>(Event::READ))
            {// 下面的后续处理，就是dispatch所有FdContext中还有的任务
                canceled.push_back(takeEvent(context, Event::READ));
                ++removed;
            }
            if (context.events & static_cast<u32>(Event::WRITE))
            {
                canceled.push_back(takeEvent(context,Event::WRITE));
                ++removed;
            }
            context.events = 0U;// 你看每次取消的语义，就是取走所有的EventContext，并分发执行，然后重置关注的事件类型
            context.advanceGeneration();
        }
        contexts_lock.unlock();
        if (removed != 0)
        {
            m_pendingEventCount.fetch_sub(removed, std::memory_order_acq_rel);
        }
        for (auto& event : canceled)
        {
            dispatch(std::move(event));
        }
    }
    
// 成员
    std::atomic<bool> m_shuttingDown{false};
    std::mutex m_mutex;
    std::unordered_map<u64, std::function<void()>> m_waitCancellations;
    u64 m_nextWaitRegistration{0};
    int m_epollFd{-1};
    int m_wakeFd{-1};
    std::atomic<std::size_t> m_pendingEventCount{0};
    mutable std::shared_mutex m_contextsMutex;// 管理的FdContext map，以及对应的锁
    std::unordered_map<int, std::unique_ptr<FdContext>> m_contexts;
};// struct IOManager::Impl

IOManager::IOManager(std::size_t threads, bool use_caller, const std::string& name)
    : Scheduler(threads, use_caller, name)
    , m_impl(std::make_unique<Impl>())
{// 就是epoll_fd, 然后wake_fd, 然后Scheduler::start, （这里注意this指针的传递，那这样this指针会早于构造函数的执行咯）
    m_impl->m_epollFd = ::epoll_create1(EPOLL_CLOEXEC);
    if (m_impl->m_epollFd < 0)
    {
        throw std::system_error(errno, std::generic_category(), "epoll_create1");
    }
    m_impl->m_wakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC | EFD_SEMAPHORE);
    if (m_impl->m_wakeFd < 0)
    {
        const int error = errno;
        ::close(m_impl->m_epollFd);
        m_impl->m_epollFd = -1;
        throw std::system_error(error, std::generic_category(), "eventfd");
    }// 挂载wake_fd到epoll_fd之上
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = WAKE_TOKEN;
    if (::epoll_ctl(m_impl->m_epollFd, EPOLL_CTL_ADD, m_impl->m_wakeFd, &event) != 0)
    {
        const int error = errno;
        ::close(m_impl->m_wakeFd);
        ::close(m_impl->m_epollFd);        
        m_impl->m_wakeFd = -1;
        m_impl->m_epollFd = -1;
        throw std::system_error(error, std::generic_category(), "epoll_ctl eventfd");
    }
    try
    {
        start();
        std::lock_guard registry_lock(GetIOManagerMutex());
        GetIOManagerRegistry().insert(this);
    }
    catch(...)
    {
        try
        {
            Scheduler::stop();
        }
        catch (...)
        {}
        ::close(m_impl->m_wakeFd);
        ::close(m_impl->m_epollFd);
        m_impl->m_wakeFd = -1;
        m_impl->m_epollFd = -1;
        throw;
    }
}
// 那这种形式的参数的话，就确定了一次只能添加一个感兴趣的事件
int IOManager::addEvent(int fd, Event event, std::function<void()> callback)// 那感觉这个callback，外部也是传右值
{// 这就是包装FdContext，然后注册到epoll_fd上面吧
    ASSERT_RETVAL(fd >= 0 && (event == Event::READ || event == Event::WRITE), -1);
    std::lock_guard lock(m_impl->m_mutex);// 感兴趣的事件不能为空，且只能是读 或 写 ，就是一次只能add一个感兴趣的事件
    if (m_impl->m_shuttingDown.load(std::memory_order_acquire))
    {
        errno = ECANCELED;
        return -1;
    }// 下面就开始构造这个 FdContext，先构造关心事件对应的EventContext
    Impl::EventContext new_context;// 如果没开use_caller模式，在IOManager构造之后，这个好像还真是nullptr
    new_context.scheduler = Scheduler::GetThis();
    if (callback)
    {
        new_context.action.emplace<Impl::EventContext::Callback>(std::move(callback));
        if (new_context.scheduler == nullptr)
        {
            new_context.scheduler = this;// 哦，原理这里就给EventContext所属的IOManager赋值上了
        }
    }
    else // 如果添加事件的时候，没给对应的callback，就把当前正在执行的Fiber作为EventContext::action, 这个倒是不知道用处在哪里
    {
        Fiber::ptr fiber = Fiber::GetThis();// 它这个返回值，就是每次Fiber::resume都会设置的，所以是正在运行的协程
        ASSERT_RETVAL(new_context.scheduler && fiber && fiber->getState() == Fiber::State::EXEC, -1);
        new_context.action.emplace<Fiber::ptr>(std::move(fiber));
    }
    Impl::FdContext* context = m_impl->getOrCreateContext(fd);
    std::lock_guard ctx_lock(context->mutex);
    if (context->events & static_cast<u32>(event))
    {// 如果本次add的感兴趣事件和原有的重复，那就直接返回
        LOG_ERROR << "addEvent fd=" << fd << " event=" << static_cast<u32>(context->events);
        ASSERT_RETVAL(false, -1);
    }// 那就把原有的和本次add的取并集，重新CTL到epoll_fd之上，要不是ADD，要不就是MOD
    const u32 new_events = context->events | static_cast<u32>(event);
    if (!m_impl->updateInterest(*context, new_events))
    {// 这个就是挂载到epoll_fd之上，并且每次摘取下来，都会让FdContext::events = 0U，所以就把这种情况视为ADD也没问题
        ASSERT_RETVAL(false, -2);
    }// 并且这样处理完之后 FdContext::events == new_events
    context->context(event) = std::move(new_context);
    m_impl->m_pendingEventCount.fetch_add(1, std::memory_order_acq_rel);
    return 0;
}

bool IOManager::delEvent(int fd, Event event)// 直接移除，不执行
{// 实现上就是从对应FdContext 移除感兴趣的EventContext，然后通过updateInterest（更改epoll_fd以及FdContext关注的类型）
    Impl::FdContext* context = m_impl->findContext(fd);
    if (context == nullptr)
    {
        return false;
    }
    [[maybe_unused]] Impl::EventContext discarded;
    {
        std::lock_guard lock(context->mutex);
        const u32 event_mask = static_cast<u32>(event);
        if (!(context->events & event_mask))// 如果原有的和想要取消的无交集 或 原有的为0U 则 错误返回
        {
            return false;
        }
        if (!m_impl->updateInterest(*context, context->events & ~event_mask))
        {
            return false;
        }
        discarded = m_impl->takeEvent(*context, event);
    }// 延长生命周期到锁外，然后这里其实内部一直都是移动语义，返回值也会优先尝试移动
    m_impl->m_pendingEventCount.fetch_sub(1, std::memory_order_acq_rel);
    return true;
}

bool IOManager::cancelEvent(int fd, Event event)
{// 就是取消对应fd的FdContext对应类型的EventContext的注册，然后更新epoll_fd上关心的事件类型，然后dispatch分发执行这个Event
    Impl::FdContext* context = m_impl->findContext(fd);
    if (context == nullptr)
    {
        return false;
    }
    Impl::EventContext canceled;
    {// 这一串就是老套路了，得到u32类型的事件类型，然后查找是否有，然后在epoll_fd上更新，然后takeEvent对应的EventContext，并dispatch执行
        std::lock_guard lock(context->mutex);
        const u32 event_mask = static_cast<u32>(event);
        if (!(context->events & event_mask))
        {
            return false;
        }
        if (!m_impl->updateInterest(*context, context->events & ~event_mask))
        {
            return false;
        }
        canceled = m_impl->takeEvent(*context, event);
    }
    m_impl->m_pendingEventCount.fetch_sub(1, std::memory_order_acq_rel);
    m_impl->dispatch(std::move(canceled));
    return true;
}

bool IOManager::cancelAll(int fd)
{// 就是分别调用读写类型的cancelEvent,去清理对应FdContext的读写EventContext
    Impl::FdContext* context = m_impl->findContext(fd);
    if(context == nullptr)
    {
        return false;
    }
    Impl::EventContext read_context;
    Impl::EventContext write_context;
    std::size_t canceled = 0;
    {// 两步走：因为读写事件都取消，所以直接CTL_DEL；然后就是takeEvent读写事件
        std::lock_guard lock(context->mutex);
        if (context->events == 0U)
        {
            return false;
        }
        const u32 old_events = context->events;
        if (!m_impl->updateInterest(*context, 0U))// 直接CTL_DEL
        {
            return false;
        }
        if(old_events & static_cast<u32>(Event::READ))
        {
            read_context = m_impl->takeEvent(*context, Event::READ);
            ++canceled;
        }
        if(old_events & static_cast<u32>(Event::WRITE))
        {
            write_context = m_impl->takeEvent(*context, Event::WRITE);
            ++canceled;
        }
    }
    m_impl->m_pendingEventCount.fetch_sub(canceled, std::memory_order_acq_rel);
    m_impl->dispatch(std::move(read_context));
    m_impl->dispatch(std::move(write_context));
    return true;
}

bool IOManager::CancelFdAcrossManagers(int fd)
{
    bool canceled = false;
    std::lock_guard lock(GetIOManagerMutex());
    for(IOManager* manager : GetIOManagerRegistry())
    {// 有一个成功就算成功？
        canceled = manager->cancelAll(fd) || canceled;
    }
    return canceled;
}

bool IOManager::CancelEventAcrossManagers(int fd, Event event)
{
    bool canceled = false;
    std::lock_guard lock(GetIOManagerMutex());
    for(auto* manager : GetIOManagerRegistry())
    {
        canceled = manager->cancelEvent(fd, event) || canceled;
    }
    return canceled;
}

IOManager* IOManager::GetThis() noexcept
{// 父类指针转化成子类返回
    return dynamic_cast<IOManager*>(Scheduler::GetThis());
}

u64 IOManager::registerCancellationAction(std::function<void()> action)
{// 这个用在哪里呢，就是这个 m_impl->m_waitCancellations
    ASSERT_RETVAL2(action, INVALID64, "wait cancellation action must not be empty");
    std::lock_guard lock(m_impl->m_mutex);
    if(m_impl->m_shuttingDown.load(std::memory_order_acquire))
    {
        return 0;
    }
    const u64 key = ++m_impl->m_nextWaitRegistration;
    m_impl->m_waitCancellations.emplace(key, std::move(action));
    return key;
}

void IOManager::unregisterCancellationAction(u64 key) noexcept
{// 这个就是标准的从容器中删除对应元素，且在所内获取，锁外析构的标准写法
    [[maybe_unused]] std::function<void()> discarded;
    {
        std::lock_guard lock(m_impl->m_mutex);
        const auto it = m_impl->m_waitCancellations.find(key);
        if (it == m_impl->m_waitCancellations.end())
        {
            return;
        }
        discarded = std::move(it->second);
        m_impl->m_waitCancellations.erase(it);
    }
}

bool IOManager::isShuttingDown() const noexcept
{
    return m_impl->m_shuttingDown.load(std::memory_order_acquire);
}

void IOManager::tickle()
{// 就是往wake_fd里面写数据，唤醒epoll_wait
    constexpr u64 ONE = 1;
    ssize_t result = 0;
    do
    {
        result = ::write(m_impl->m_wakeFd, &ONE, sizeof(ONE));
    } while (result < 0 && errno == EINTR);// 如果未写入成功，且是中断错误，那就继续写

    if(result < 0 && errno != EAGAIN)
    {// 写入错误且不是阻塞错误，那就报错
        LogEpollError("eventfd write", m_impl->m_wakeFd);
    }
}

bool IOManager::canStop(u64& timeout)
{// 这个就是容器里第一个定时任务的过期事件，如果已经过期了，那就是返回的INVALID64的值
    timeout = getNextTimer();// 如果第一个定时任务已经过期，这个值就是INVALID64
    return timeout == INVALID64
        && m_impl->m_pendingEventCount.load(std::memory_order_acquire) == 0
        && Scheduler::canStop();
}

bool IOManager::canStop()
{
    u64 timeout = INVALID64;
    return canStop(timeout);
}

/**
 * 所以这里的逻辑是：所有worker一开始进入run循环，然后切换到idle协程
 * 阻塞在epoll_wait之上，等待fd就绪
 * 一旦有fd就绪，就唤醒所有worker，开始抢就绪队列的锁
 * 谁抢到了，就从epoll_wait返回，然后这个worker执行后续的提交
 * 定时任务和fd就绪对应的事件处理任务 到 任务队列
 * 然后这个抢到的worker切换回run循环，去取任务执行了
 * 其它worker发现就绪队列为空，就继续等待，
 * =====精髓来了，就是addTask时会tickle，也就是唤醒wake_fd=====
 * 其它worker就从这里从epoll_wait返回，走后续逻辑，切换回run主循环去处理任务
 * 
 */
void IOManager::idle()
{
    std::array<epoll_event, MAX_EPOLL_EVENTS> events{};
    while(true)// 这个外层循环是给协程切换用到，就是下次从run切换回idle协程，继续进行相同的处理
    {
        int ready_count = 0;
        do
        {// 这就是根据定时器任务的最早过期事件来调整epoll_wait的等待时间
            u64 next_timeout = INVALID64;
            if(canStop(next_timeout))
            {
                return;
            }// 所以我这里有一个问题就是，Scheduler的worker线程一开始都会阻塞在这里，那这个epoll_wait是所有worker共享的，有事件触发，就会都被epoll唤醒吗
            const int timeout = next_timeout == INVALID64 ? MAX_EPOLL_TIMEOUT_MS : static_cast<int>(std::min<u64>(next_timeout, MAX_EPOLL_TIMEOUT_MS));
            ready_count = ::epoll_wait(m_impl->m_epollFd, events.data(), static_cast<int>(events.size()), timeout);
        }// 返回0代表规定时间内注册的事件无发生
        while(ready_count < 0 && errno == EINTR);// epoll_wait出错且错误为中断，才循环
        // 所以这里出epoll_wait可能是挂载的fd有事件发生，也有可能是定时任务到期，所以后续这两类都要加到任务队列当中
        // 这里就是加入到任务队列当中，包括定时任务以及事件触发的处理
        std::vector<TimerManager::Callback> callbacks;
        listExpiredCb(callbacks);
        if(!callbacks.empty())
        {
            addTask(std::make_move_iterator(callbacks.begin()), std::make_move_iterator(callbacks.end()));
        }
        for(int index = 0; index < ready_count; ++index)
        {
            m_impl->processReadyEvent(events[static_cast<std::size_t>(index)]);
        }// 任务队列中有任务了，这里就切换回run主循环，取任务，消费
        Fiber::YieldToHold(Fiber::WaitReason::External);
    }
}

void IOManager::onTimerInsertedAtFront()
{
    tickle();
}

IOManager::~IOManager()
{
    std::unordered_map<u64, std::function<void()>> cancellations;
    {
        std::lock_guard lock(m_impl->m_mutex);
        m_impl->m_shuttingDown.store(true, std::memory_order_release);
        cancellations.swap(m_impl->m_waitCancellations);
    }
    {
        std::lock_guard registry_lock(GetIOManagerMutex());
        GetIOManagerRegistry().erase(this);
    }

    for(auto& [_, cb] : cancellations)
    {
        cb();
    }
    cancelAllTimers();
    m_impl->cancelEvents();
    try
    {
        Scheduler::stop();
    }
    catch (...)
    {
        std::terminate();
    }
    if(m_impl->m_wakeFd >= 0)
    {
        ::close(m_impl->m_wakeFd);
    }
    if(m_impl->m_epollFd >= 0)
    {
        ::close(m_impl->m_epollFd);
    }
}

}// namespace pans