#ifndef PANS_INCLUDE_PANS_SCHEDULER_H
#define PANS_INCLUDE_PANS_SCHEDULER_H

#include <atomic>
#include <condition_variable>
#include <concepts>
#include <functional>
#include <iosfwd>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <pans/export.h>
#include <pans/fiber.h>
#include <pans/types.h>

namespace pans        
{
class PANS_API Scheduler
{
public:
    using ptr = std::shared_ptr<Scheduler>;
    using ThreadId = u64;

    static constexpr ThreadId ANY_THREAD = 0;

    explicit Scheduler(std::size_t threads = 1, bool use_caller = true, const std::string& name = "");

    virtual ~Scheduler();

    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;
    Scheduler(Scheduler&& ) = delete;
    Scheduler& operator=(Scheduler&& ) = delete;

    [[nodiscard]] const std::string& getName() const noexcept { return m_name; }

    [[nodiscard]] static Scheduler* GetThis() noexcept;// 是静态的不属于某个对象，那这个返回的是一个全局的对象吧

    [[nodiscard]] static Fiber* GetMainFiber() noexcept;

    void start();
    void stop();
    //实现逻辑就两步：1.是否需要调度；2.调度
    template <typename FiberOrCallback>
    void addTask(FiberOrCallback&& task, ThreadId thread_id = ANY_THREAD)
    {
        bool need_tickle = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            need_tickle = scheduleNoLock(std::forward<FiberOrCallback>(task), thread_id);
        }
        if (need_tickle)
        {
            tickle();
        }
    }

    template <typename InputIterator>// 这个就是实现重载的传入一组task的处理，就是多加了个循环嘛
    void addTask(InputIterator begin, InputIterator end)
    {
        bool need_tickle = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            while (begin != end)
            {// 这里为啥就不做移动语义了呢
                need_tickle = scheduleNoLock(*begin, ANY_THREAD) || need_tickle;
                ++begin;
            }
        }
        if (need_tickle)
        {
            tickle();
        } 
    }

    void switchTo(ThreadId thread_id = ANY_THREAD);

    std::ostream& dump(std::ostream& output) const;

protected:
    virtual void tickle();

    void run();

    [[nodiscard]] virtual bool canStop();

    virtual void idle();

    void setThis() noexcept;

    [[nodiscard]] bool hasIdleThreads() const noexcept
    {
        return m_idleThreadCount.load(std::memory_order_acquire) != 0;
    }

private:
    using Callback = std::function<void()>;
    using Work = std::variant<std::monostate, Fiber::ptr, Callback>;

    struct Task
    {
        Work work;
        ThreadId threadId{ANY_THREAD};

        Task() = default;

        Task(Fiber::ptr fiber, ThreadId thread_id)
            : work(std::move(fiber))
            , threadId(thread_id)
        {}

        Task(Callback callback, ThreadId thread_id)
            : work(std::move(callback))
            , threadId(thread_id)
        {}

        [[nodiscard]] Fiber::ptr* fiber() noexcept { return std::get_if<Fiber::ptr>(&work); }
        [[nodiscard]] Callback* callback() noexcept { return std::get_if<Callback>(&work); }
    
        [[nodiscard]] bool valid() const noexcept
        {
            if (const auto* value = std::get_if<Fiber::ptr>(&work))
            {
                return static_cast<bool>(*value);
            }
            if (const auto* value = std::get_if<Callback>(&work))
            {
                return static_cast<bool>(*value);
            }
            return false;
        }
    };// struct Task

    struct FetchResult
    {
        Task task;
        bool tickleOthers{false};
        bool retryPending{false};
    };// struct FetchResult
    
    [[nodiscard]] static Task MakeTask(Fiber::ptr fiber, ThreadId thread_id)
    {// 你还只给fiber一个接口，callback也不给一个？好吧，在下面，还挺复杂
        return Task(std::move(fiber), thread_id);
    }

    template <typename Callable>
    requires std::invocable<std::decay_t<Callable>&> && std::constructible_from<Callback, Callable>
    [[nodiscard]] static Task MakeTask(Callable&& callback, ThreadId thread_id)
    {// 调用的是 std::function 的移动赋值，额.............
        return Task(Callback(std::forward<Callable>(callback)), thread_id);
    }

    template <typename FiberOrCallback>
    bool scheduleNoLock(FiberOrCallback&& task, ThreadId thread_id)
    {
        Task t = MakeTask(std::forward<FiberOrCallback>(task), thread_id);
        if (!t.valid())
        {
            return false;
        }// scheduler 拥有的 任务列表 为空 或者 有 idle 线程就需要调度
        const bool need_tickle = m_tasks.empty() || hasIdleThreads();
        m_tasks.emplace_back(std::move(t));
        return need_tickle;
    }

    [[nodiscard]] FetchResult fetchTask(ThreadId current_thread);

    [[nodiscard]] bool hasRunnableTaskNoLock(ThreadId current_thread) const;

    [[nodiscard]] bool canStopNoLock() const noexcept;

    void taskFinished() noexcept;

    void reportFiberFailure(const Fiber::ptr& fiber) const noexcept;

private:
    mutable std::mutex m_mutex;
    std::condition_variable m_condition;
    std::vector<std::thread> m_threads;
    std::list<Task> m_tasks;
    Fiber::ptr m_rootFiber;
    std::string m_name;
    bool m_useCaller{false};
    bool m_started{false};
    std::size_t m_registeredWorkers{0};

protected:
    std::vector<ThreadId> m_threadIds;
    std::size_t m_threadCount{0};
    std::atomic<std::size_t> m_activeThreadCount{0};
    std::atomic<std::size_t> m_idleThreadCount{0};
    std::atomic<bool> m_stopping{true};
    std::atomic<bool> m_autoStop{false};
    ThreadId m_rootThreadId{ANY_THREAD};
}; // class Scheduler

class PANS_API SchedulerSwitcher final
{
public:
    explicit SchedulerSwitcher(Scheduler* target = nullptr);
    ~SchedulerSwitcher() noexcept;

    SchedulerSwitcher(const SchedulerSwitcher&) = delete;
    SchedulerSwitcher& operator=(const SchedulerSwitcher&) = delete;
    SchedulerSwitcher(SchedulerSwitcher&&) = delete;
    SchedulerSwitcher& operator=(SchedulerSwitcher&&) = delete;

private:
    Scheduler* m_caller{nullptr};
};// class SchedulerSwitcher

} // namespace pans       

#endif // PANS_INCLUDE_PANS_SCHEDULER_H