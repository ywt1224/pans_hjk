#ifndef PANS_INCLUDE_PANS_FIBER_H
#define PANS_INCLUDE_PANS_FIBER_H

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <string_view>

#include <pans/export.h>
#include <pans/types.h>

namespace pans 
{

/**
 * 
 * 我们的目标是使用 pimpl 的声明和实现分离的方式 
 * 对 boost::context::fiber 之上再做一层封装
 * 加上一些状态之类的东西，完成某个执行，就对这些状态赋值
 * 同样的在执行某些任务之前也需要对这些状态进行改变
 * 
 */
class PANS_API Fiber final : public std::enable_shared_from_this<Fiber>
{
public:
    using ptr = std::shared_ptr<Fiber>;
    using Callback = std::function<void()>;

    enum class State : u8
    {
        INIT,
        READY,
        EXEC,
        WAITING,
        TERM,
        EXCEPT,        
    };// enum class State

    enum class WaitReason : u8
    {
        None,
        IO,
        Timer,
        Semaphore,
        External,
    };

    static constexpr std::size_t DEFAULT_STACK_SIZE = 128U * 1024U;
    
    struct Options
    {// 这个就是和 boost::context 底层实现的机制有关的配置：栈大小以及是否启用保护页
        std::size_t stackSize = DEFAULT_STACK_SIZE;
        bool guardPage = true;
    };

    explicit Fiber(Callback callback);//实际上是调用下面的这个重载, 这个callback反正还要再包一层才能真正用到 ctx::fiber 的构造里面
    Fiber(Callback callback, Options options);//在这里的构造里调用 initializeContext 完成初始化
    ~Fiber() noexcept;

    Fiber(const Fiber&) = delete;
    Fiber& operator=(const Fiber&) = delete;
    Fiber(Fiber&&) = delete;
    Fiber& operator=(Fiber&&) = delete;

    State resume();// 就是增加状态的变化，然后调用底层ctx::fiber.resume
    
    void reset(Callback callback);

    [[nodiscard]] bool wake() noexcept;
    [[nodiscard]] u64 getId() const noexcept;
    [[nodiscard]] State getState() const noexcept;
    [[nodiscard]] WaitReason getWaitReason() const noexcept;
    [[nodiscard]] std::size_t getStackSize() const noexcept;
    [[nodiscard]] bool hasGuardPage() const noexcept;
    [[nodiscard]] std::exception_ptr getException() const noexcept;

    void rethrowIfFailed() const;

    [[nodiscard]] static Fiber* Current() noexcept;
    [[nodiscard]] static ptr GetThis();
    [[nodiscard]] static u64 GetFiberId() noexcept;
    [[nodiscard]] static u64 TotalFibers() noexcept;

    static void YieldToReady();
    static void YieldToHold(WaitReason reason = WaitReason::External);

    [[nodiscard]] static std::string_view StateName(State state) noexcept;
    [[nodiscard]] static std::string_view WaitReasonName(WaitReason reason) noexcept;

private:
    void initializeContext(Callback callback);// 要能看懂这个函数就要去看boost::context::fiber的构造要求
    void run();// 这个用在了 初始化ctx::fiber里需要的那个函数，应该是要和callback配合起来的
    void yield(State target, WaitReason reason);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};// class Fiber

} // namespace pans

#endif // PANS_INCLUDE_PANS_FIBER_H