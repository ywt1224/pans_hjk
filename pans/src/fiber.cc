#include <atomic>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <boost/context/detail/exception.hpp>
#include <boost/context/fiber.hpp>
#include <boost/context/fixedsize_stack.hpp>
#include <boost/context/protected_fixedsize_stack.hpp>
#include <boost/context/stack_traits.hpp>

#include <pans/fiber.h>

namespace pans {
namespace// 这里就是实现分配协程ID，然后协程数量统计，安全修改线程局部变量的接口，还有判断栈大小是否有效
{

std::atomic<u64> g_nextFiberId {0}; // 给每一个协程分配的ID
std::atomic<u64> g_fiberCount  {0}; // 统计协程数量

thread_local Fiber* g_currentFiber = nullptr;// 它的修改交给 CurrentFiberGuard

class CurrentFiberGuard final
{// 这玩意貌似就是为了提供一个安全的修改 g_currentFiber 的接口，然后能保存上一个赋值给 g_currentFiber 的 Fiber
public:// 新传入的是当前Fiber，m_previous 可不就是当前的嘛
    explicit CurrentFiberGuard(Fiber* current) noexcept
        : m_previous(g_currentFiber)
    {g_currentFiber = current;}//这就只是做一个赋值
    
    ~CurrentFiberGuard() noexcept
    {
        g_currentFiber = m_previous;
    }

    CurrentFiberGuard(const CurrentFiberGuard&) = delete;
    CurrentFiberGuard& operator=(const CurrentFiberGuard&) = delete;

private:
    Fiber* m_previous;
};// class CurrentFiberGuard

void ValidateStackSize(std::size_t stack_size)
{// 限制传入的栈大小，在 boost::context 里的规定里面
    const std::size_t minimum = boost::context::stack_traits::minimum_size();
    if (stack_size < minimum)
    {
        throw std::invalid_argument("fiber stack size is smaller than Boost.Context minimum");
    }

    if (!boost::context::stack_traits::is_unbounded() && stack_size > boost::context::stack_traits::maximum_size())
    {
        throw std::invalid_argument("fiber stack size exceeds Boost.Context maximum");
    }
}

}// namespace

struct Fiber::Impl
{// 使用默认析构
    Impl(u64 fiber_id, Options fiber_options)
        : id(fiber_id)
        , options(fiber_options)
    {}

    u64 id;
    Options options;
    Callback callback;
    std::atomic<State> state{State::INIT};// 这个是表示当前协程的状态
    std::atomic<State> suspendState{State::INIT};// 这个是表示啥？挂起时的状态
    std::atomic<WaitReason> waitReason{WaitReason::None};
    std::atomic<bool> parked{true};
    mutable std::mutex exceptionMutex;
    std::exception_ptr exception;
    boost::context::fiber caller;// 这里是调用者的fiber，也就是使用
    boost::context::fiber context;
};// struct Fiber::Impl

Fiber::Fiber(Callback callback)
    : Fiber(std::move(callback), Options{})
{}

Fiber::Fiber(Callback callback, Options options)// fetch_add返回的是自增之前的旧值
    : m_impl(std::make_unique<Impl>(g_nextFiberId.fetch_add(1, std::memory_order_relaxed) + 1, options))
{
    ValidateStackSize(options.stackSize);
    initializeContext(std::move(callback));
    g_fiberCount.fetch_add(1, std::memory_order_relaxed);
}

Fiber::~Fiber() noexcept
{// Fiber 只有以一个 m_impl unique_ptr 成员,所以有RAII机制，同时 impl 的成员都有RAII机制
    if(g_currentFiber == this)
    {//
        std::terminate();
    }
    g_fiberCount.fetch_sub(1, std::memory_order_relaxed);
}

void Fiber::initializeContext(Callback callback)
{
    if (!callback)
    {
        throw std::invalid_argument("fiber callback must not be empty");
    }
    // 这个函数就是 ctx::fiber 的构造需要的函数
    auto entry = [this](boost::context::fiber&& caller) -> boost::context::fiber
    {// 捕获的调用者的上下文就传给 caller
        m_impl->caller = std::move(caller);// 保存传入的调用者的上下文，就只是起到一个暂存的作用，除了最后返回没其他作用
        run();// 最后的返回值含义就是当前fiber终止后，控制权移交到这个fiber
        return std::move(m_impl->caller);// 是签名要求，an fiber to which the execution control is transferred after termination of the current fiber.
    };

    boost::context::fiber new_context;
    if (m_impl->options.guardPage)
    {// 这个 new_context 就是拥有的 需要跳转的fiber 了，等待后续通过 std::move(m_impl->context).resume() 开始执行
        new_context = boost::context::fiber(std::allocator_arg, 
                                    boost::context::protected_fixedsize_stack(m_impl->options.stackSize),
                                    std::move(entry));
    }
    else
    {
        new_context = boost::context::fiber(std::allocator_arg, 
                                    boost::context::fixedsize_stack(m_impl->options.stackSize),
                                    std::move(entry));
    }

    {
        std::lock_guard lock(m_impl->exceptionMutex);
        m_impl->exception = nullptr;//为啥加锁呢
    }

    m_impl->callback = std::move(callback);//这个就是给run函数用的了，之前捕获了this指针嘛
    m_impl->caller = {};// 
    m_impl->context = std::move(new_context);// 下面这些语句就是初始状态机了
    m_impl->waitReason.store(WaitReason::None, std::memory_order_relaxed);
    m_impl->parked.store(true, std::memory_order_relaxed);
    m_impl->suspendState.store(State::INIT, std::memory_order_relaxed);
    m_impl->state.store(State::INIT, std::memory_order_release);
}

Fiber::State Fiber::resume()
{
    State state = m_impl->state.load(std::memory_order_acquire);
    if (state == State::INIT)// 从构造后第一次恢复
    {// 构造后的第一次 resume 就变为READY状态
        if (!m_impl->state.compare_exchange_strong(state, State::READY, std::memory_order_acq_rel, std::memory_order_acquire))
        {
            throw std::logic_error("fiber state changed concurrently while becoming ready");
        }
        state = State::READY;
    }
    
    if (state != State::READY)// 确实，这个逻辑只有第一次和本身就是READY的fiber才能进入
    {// 其实构造之后的第一次 resume 也是会变为 READY 状态
        throw std::logic_error("only INIT or READY fiber can be resumed");
    }
    
    if (!m_impl->state.compare_exchange_strong(state, State::EXEC, std::memory_order_acq_rel, std::memory_order_acquire))
    {
        throw std::logic_error("fiber was resumed concurrently");
    }
    
    while (!m_impl->parked.load(std::memory_order_acquire))
    {// 首次调用时不会等待，这个作用大概就是防止其它线程，对同一个m_impl->context的读写吧，你只能等待其中一个离开resume
        m_impl->parked.wait(false, std::memory_order_acquire);
    }
    
    if (!m_impl->context)
    {
        m_impl->suspendState.store(State::EXCEPT, std::memory_order_relaxed);
        m_impl->state.store(State::EXCEPT, std::memory_order_release);
        throw std::logic_error("fiber has no resumable Boost.Context state");
    }

    m_impl->parked.store(false, std::memory_order_relaxed);// 第一次调用之后，就变false，就只有这一处会发生变化
    try
    {
        CurrentFiberGuard current_guard(this);// 修改线程局部变量的 Fiber 为 this，执行完就析构了，恢复原状态，牛逼啊
        m_impl->context = std::move(m_impl->context).resume();// 真正调用执行，就是在构造里包装的那个entry
    }
    catch (...)
    {
        if(m_impl->state.load(std::memory_order_acquire) == State::EXEC)
        {
            {
                std::lock_guard lock(m_impl->exceptionMutex);
                m_impl->exception = std::current_exception();
            }
            m_impl->suspendState.store(State::EXCEPT, std::memory_order_relaxed);
            m_impl->state.store(State::EXCEPT, std::memory_order_release);
        }
        m_impl->parked.store(true, std::memory_order_release);
        m_impl->parked.notify_all();
        throw;
    }
    const State suspend_state = m_impl->suspendState.load(std::memory_order_acquire);
    m_impl->parked.store(true, std::memory_order_release);
    m_impl->parked.notify_all();
    return suspend_state;// 如果顺利执行完协程的话，返回的就是term，代表协程结束
}

void Fiber::yield(State target, WaitReason reason)
{
    m_impl->waitReason.store(reason, std::memory_order_relaxed);
    State expected = State::EXEC;
    if(!m_impl->state.compare_exchange_strong(expected, target, std::memory_order_acq_rel, std::memory_order_acquire))
    {
        m_impl->waitReason.store(WaitReason::None, std::memory_order_relaxed);
        throw std::logic_error("only running fiber can yield");
    }
    m_impl->suspendState.store(target, std::memory_order_release);
    if(!m_impl->caller)
    {
        m_impl->state.store(State::EXCEPT, std::memory_order_release);
        throw std::logic_error("fiber has no caller context to yield to");
    }
    m_impl->caller = std::move(m_impl->caller).resume();
}

void Fiber::reset(Callback callback)
{
    const State state = m_impl->state.load(std::memory_order_acquire);
    if(state != State::TERM && state != State::EXCEPT)
    {
        throw std::logic_error("fiber can only be reset after TERM or EXCEPT");
    }
    if(g_currentFiber == this)
    {
        throw std::logic_error("running fiber cannot reset itself");
    }
    initializeContext(std::move(callback));
}

bool Fiber::wake() noexcept
{
    if(m_impl->state.load(std::memory_order_acquire) != State::WAITING)
    {
        return false;
    }
    m_impl->waitReason.store(WaitReason::None, std::memory_order_relaxed);
    State expected = State::WAITING;
    if(!m_impl->state.compare_exchange_strong(expected, State::READY, std::memory_order_release, std::memory_order_relaxed))
    {
        return false;
    }
    return true;
}

u64 Fiber::getId() const noexcept
{
    return m_impl->id;
}

Fiber::State Fiber::getState() const noexcept
{
    return m_impl->state.load(std::memory_order_acquire);
}

Fiber::WaitReason Fiber::getWaitReason() const noexcept
{
    return m_impl->waitReason.load(std::memory_order_acquire);
}

std::size_t Fiber::getStackSize() const noexcept
{
    return m_impl->options.stackSize;
}

bool Fiber::hasGuardPage() const noexcept
{
    return m_impl->options.guardPage;
}

std::exception_ptr Fiber::getException() const noexcept
{
    std::lock_guard lock(m_impl->exceptionMutex);
    return m_impl->exception;
}

void Fiber::rethrowIfFailed() const
{
    if(const std::exception_ptr exception = getException())
    {
        std::rethrow_exception(exception);
    }
}

Fiber* Fiber::Current() noexcept
{
    return g_currentFiber;
}

Fiber::ptr Fiber::GetThis()
{
    Fiber* current = Current();
    if(current == nullptr)
    {
        return nullptr;
    }
    ptr owner = current->weak_from_this().lock();
    if(!owner)
    {
        throw std::logic_error("current fiber is not owned by std::shared_ptr");
    }
    return owner;
}

u64 Fiber::GetFiberId() noexcept
{
    return g_currentFiber == nullptr ? 0 : g_currentFiber->getId();
}

u64 Fiber::TotalFibers() noexcept
{
    return g_fiberCount.load(std::memory_order_relaxed);
}

void Fiber::YieldToReady()
{
    if(g_currentFiber == nullptr)
    {
        throw std::logic_error("YieldToReady must be called inside a fiber");
    }
    g_currentFiber->yield(State::READY, WaitReason::None);
}

void Fiber::YieldToHold(WaitReason reason)
{
    if(g_currentFiber == nullptr)
    {
        throw std::logic_error("YieldToHold must be called inside a fiber");
    }
    if(reason == WaitReason::None)
    {
        throw std::invalid_argument("waiting fiber requires a wait reason");
    }
    g_currentFiber->yield(State::WAITING, reason);
}

void Fiber::run()
{
    try
    {
        m_impl->callback();// 调用真正的需要执行的函数体
        m_impl->callback = nullptr;
        m_impl->waitReason.store(WaitReason::None, std::memory_order_relaxed);
        m_impl->suspendState.store(State::TERM, std::memory_order_relaxed);// 终止状态，因为当前这个协程已经执行完了
        m_impl->state.store(State::TERM, std::memory_order_release);
    }
    catch (const boost::context::detail::forced_unwind&)
    {
        throw;
    }
    catch (...)
    {
        {
            std::lock_guard lock(m_impl->exceptionMutex);
            m_impl->exception = std::current_exception();
        }
        m_impl->callback = nullptr;
        m_impl->waitReason.store(WaitReason::None, std::memory_order_relaxed);
        m_impl->suspendState.store(State::EXCEPT, std::memory_order_relaxed);
        m_impl->state.store(State::EXCEPT, std::memory_order_release);
    }
}

std::string_view Fiber::StateName(State state) noexcept
{
    switch (state)
    {
#define XX(name) case State::name: return #name;
        XX(INIT)
        XX(READY)
        XX(EXEC)
        XX(WAITING)
        XX(TERM)
        XX(EXCEPT)
#undef XX
    }
    return "UNKNOWN";
}

std::string_view Fiber::WaitReasonName(WaitReason reason) noexcept
{
    switch (reason)
    {
    case WaitReason::None:
        return "NONE";
    case WaitReason::IO:
        return "IO";
    case WaitReason::Timer:
        return "TIMER";
    case WaitReason::Semaphore:
        return "SEMAPHORE";
    case WaitReason::External:
        return "EXTERNAL";
    }
    return "UNKNOWN";
}

} // namespace pans