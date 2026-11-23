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
    
};// struct IOManager::Impl


}// namespace pans