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
    {g_currentFiber = current;}//这就只是做一个
    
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

Fiber::Fiber(Callback callback, Options options)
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
        m_impl->caller = std::move(caller);// 保存传入的调用者的上下文
        run();// 这个感觉是要
        return std::move(m_impl->caller);// 这个的作用到底是签名要求，还是用来释放new_context的就看run的逻辑了
    };

    boost::context::fiber new_context;
    if (m_impl->options.guardPage)
    {// 这个 new_context 就是拥有的 需要跳转的fiber 了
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

    m_impl->callback = std::move(callback);//这个就是给run函数用的了
    m_impl->caller = {};// 协程已经运行完，直接重置，
    m_impl->context = std::move(new_context);
    m_impl->waitReason.store(WaitReason::None, std::memory_order_relaxed);
    m_impl->parked.store(true, std::memory_order_relaxed);
    m_impl->suspendState.store(State::INIT, std::memory_order_relaxed);
    m_impl->state.store(State::INIT, std::memory_order_release);
}

}// namespace pans