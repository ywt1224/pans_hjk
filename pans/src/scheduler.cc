#include <algorithm>
#include <chrono>
#include <exception>
#include <ostream>
#include <string>
#include <utility>

#include <pans/logger/log.h>
#include <pans/utils/thread_utils.h>
#include <pans/scheduler.h>
#include <pans/hook.h>

namespace pans {
namespace {

const LoggerPtr g_logger = PANS_LOG_NAME("system");
// 但是这个其实构造线程做为工作协程是由外部去resume的，通过这个调度器只能控制它拥有的worker
thread_local Scheduler* t_scheduler = nullptr;
thread_local Fiber* t_schedulerFiber = nullptr;

class HookStateGuard final
{// 构造时保存之前是否设置Hook，然后设置Hook；析构时恢复保存的初始状态
public:
    HookStateGuard() noexcept
        : m_previous(IsHookEnable())
    {
        SetHookEnable(true);
    }
    ~HookStateGuard() noexcept
    {
        SetHookEnable(m_previous);
    }
private:
    bool m_previous;
};// class HookStateGuard


[[nodiscard]] std::string 
WorkerName(const std::string& scheduler_name, std::size_t index)
{// 这就是一个辅助产生worker线程名字的函数，由调度器+索引组成
    const std::string base = scheduler_name.empty() ? "scheduler" : scheduler_name;
    return base + "_" + std::to_string(index);
}

} // namespace

// 其实如果使用构造线程作为worker，就初始化线程局部变量，然后设置线程名字，以及子线程池的线程数量
// 启动了use_caller的函数，其实也就是给线程局部变量对应的全局 Scheduler 和 Fiber
Scheduler::Scheduler(std::size_t threads, bool use_caller, const std::string& name)
    : m_name(name)// 线程名字也是这个调度器的名字
    , m_useCaller(use_caller) // 然后传入的线程数，就看要不要把构造线程当做工作协程，来自减
{
    if (threads <= 0)
    {
        throw std::invalid_argument("scheduler requires at least one thread");
    }
    if (m_useCaller)
    {
        if (t_scheduler != nullptr)
        {// 这个就是在同一个线程当中多次使用 use_caller 形式构造调度器的情况出现
            throw std::logic_error("the current thread already owns a caller scheduler");
        }
        --threads;
        m_rootThreadId = GetThreadId();// 
        m_threadIds.push_back(m_rootThreadId);
        m_rootFiber = std::make_shared<Fiber>([this]() {run();});
        t_scheduler = this;
        t_schedulerFiber = m_rootFiber.get();
        if (!m_name.empty())
        {
            SetThreadName(m_name);// 设置当前线程的名字
        }
    }
    m_threadCount = threads;
}

// 当其析构时，m_rootFiber 共享指针由RAII机制会释放，所以只需要置空就可以
Scheduler::~Scheduler()
{
    try
    {
        stop();
    }
    catch(...)
    {
        std::terminate();
    }
    if (t_scheduler == this)
    {// 只允许在构造处 置空，对象的释放交给RAII
        t_scheduler = nullptr;
        t_schedulerFiber = nullptr;
    }
}

// 这两都是静态函数，放在类中就只是一个命名空间的写法
Scheduler* Scheduler::GetThis() noexcept
{
    return t_scheduler;
}

Fiber* Scheduler::GetMainFiber() noexcept
{
    return t_schedulerFiber;
}

void Scheduler::start()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_started)
    {// 重复调用直接返回
        return;
    }
    if (m_rootFiber)// 根据rootFiber的状态做对应的操作
    {// 被停机（协程走到term状态）或者抛异常都可以通过start重新启动
        const Fiber::State state = m_rootFiber->getState();
        if (state == Fiber::State::TERM || state == Fiber::State::EXCEPT)
        {// 这个分支其实是做的非第一次start的准备
            m_rootFiber->reset([this]() { run(); });
        }
        else if (state != Fiber::State::INIT)
        {
            throw std::logic_error("caller scheduler root fiber is still active");
        }
    }
    // 表示状态的这些变量的设置，还有线程池的reserve
    m_autoStop.store(false, std::memory_order_release);
    m_stopping.store(false, std::memory_order_release);
    m_registeredWorkers = 0;// 这个就只是为了保证所有子线程的协程启动后，构造线程才从start返回
    m_started = true;
    m_threads.clear();
    m_threads.reserve(m_threadCount);

    try
    {
        for (std::size_t index = 0; index < m_threadCount; index++)
        {// 你看线程池里的run就是线程的主题循环，顶多还有一个idle协程，构造线程的run是通过协程跑的，这个是合理的
            m_threads.emplace_back([this,index](){
                SetThreadName(WorkerName(m_name, index));
                run();
            });
        }        
    }
    catch(...)
    {
        m_tasks.clear();
        m_autoStop.store(true, std::memory_order_release);
        m_stopping.store(true, std::memory_order_release);
        std::vector<std::thread> threads;
        threads.swap(m_threads);
        m_started = false;
        lock.unlock();
        m_condition.notify_all();

        for(std::thread& thread : threads)
        {
            if (thread.joinable())
            {
                thread.join();
            }
        }

        throw;// 啥也不抛？
    }
    m_condition.wait(lock,[this]() { return m_registeredWorkers == m_threadCount; });
}

// 就是遍历任务列表，取到任务就返回，并清理失效的任务(终止或异常的fiber)；然后就是查看线程亲和性的任务，是否需要唤醒其它工作线程
Scheduler::FetchResult Scheduler::fetchTask(ThreadId current_thread)
{
    FetchResult result;
    std::lock_guard<std::mutex> lock(m_mutex);

    for(auto it = m_tasks.begin(); it != m_tasks.end();)
    {
        if (!it->valid())// 貌似这个有效性判断就是判断是否是callback或者fiber类型
        {
            it = m_tasks.erase(it);
            continue;
        }
        if (it->threadId != ANY_THREAD && it->threadId != current_thread)
        {// 拥有线程亲和性的情况，就在结果中标记，返回后唤醒其它工作线程去寻找
            result.tickleOthers = true;
            ++it;
            continue;
        }//对fiber任务的前置处理，清理失效以及根据fiber状态唤醒啥的
        if (Fiber::ptr* scheduled_fiber = it->fiber())//为什么用的是双指针呢，是因为get_if
        {
            Fiber::State state = (*scheduled_fiber)->getState();
            if (state == Fiber::State::TERM || state == Fiber::State::EXCEPT)
            {
                it = m_tasks.erase(it);
                continue;
            }
            if (state == Fiber::State::EXEC)
            {// 这是线程遍历到正在其它线程上执行的fiber时的分支，就置一下标记，可能就要执行完了
                result.retryPending = true;
                ++it;
                continue;
            }
            if (state == Fiber::State::WAITING)
            {// 就只是尝试修改状态为ready，然后标记，后续可以尝试获取
                if (!(*scheduled_fiber)->wake())
                {// 如果修改成功，那就可以拿走这个任务，修改不成功，就继续遍历后续任务
                    result.retryPending = true;// 发现暂时无法运行的任务，线程让出去，等一会再看，而不是一定可以由其它线程运行，所以区别tickleOthers
                    ++it;
                    continue;
                }// 修改成功，就会通过下面的判断取走任务，返回
                state = (*scheduled_fiber)->getState();
            }
            if (state != Fiber::State::INIT && state != Fiber::State::READY)
            {
                ++it;
                continue;
            }
        }
        result.task = std::move(*it);
        m_tasks.erase(it);// 因为这是在具体工作线程里执行的，取到任务，就代表当前线程要开始工作了
        m_activeThreadCount.fetch_add(1,std::memory_order_acq_rel);
        break;
    }
    return result;
}

void Scheduler::setThis() noexcept
{// run函数中用到，给worker线程用的
    t_scheduler = this;
}

void Scheduler::tickle()
{// 唤醒其它休眠在idle的cv上的线程，一般是配合 FetchResult 的那个使用
    m_condition.notify_all();
}

// run这个就是根据fetch的情况做出对应的操作
// 如果是暂时处理不了任务，而不是任务队列当中没有有效任务，就进入idle，等待任务进来在重新run
// 如果是真的一个有效任务都没有，也就是fetch时候，一直在it++，而没有retryPending标记，就进入idle表示真正的空闲
void Scheduler::run()
{// 在构造线程和工作子线程里这个暂存保护的情况还不一样，不知道是为了干啥？后面也实在没用到
    HookStateGuard hook_state_guard;
    Scheduler* const previous_scheduler = t_scheduler;
    Fiber* const previous_scheduler_fiber = t_schedulerFiber;

    setThis();// 把this(这个this实际是构造线程的Scheduler)赋值给线程局部 Scheduler，这里的作用是啥？

    t_schedulerFiber = Fiber::Current();// 这里的作用是啥fiber里的那个全局赋值给这个
    const ThreadId thread_id = GetThreadId();
    if(thread_id != m_rootThreadId)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_threadIds.push_back(thread_id);
        ++m_registeredWorkers;// 这就是start函数里等待的条件，准备好一个就通知一次吗，会不会太奢侈了
        m_condition.notify_all();
    }

    auto idle_fiber = std::make_shared<Fiber>([this]() { idle(); });
    Fiber::ptr callback_fiber;// 这个就是给后续callback也转成fiber用的，且有一个复用的小技巧
    while (true)
    {
        FetchResult fetched = fetchTask(thread_id);
        if (fetched.tickleOthers)
        {// 不管有无fetch到有效任务，优先考虑tickle
            tickle();
        }
        if (!fetched.task.valid())// 无有效任务，就走判断是否停机，或者yield，或者idle的判断
        {// 这个idle还是 yield的说明，注释给的很清楚了，或者笔记上也有
            if (canStop())
            {
                break;
            }
            if (fetched.retryPending)
            {
                std::this_thread::yield();
                continue;
            }
            
            m_idleThreadCount.fetch_add(1, std::memory_order_acq_rel);

            try
            {
                Fiber::State idle_state = idle_fiber->getState();
                if (idle_state == Fiber::State::WAITING)
                {// 这个的逻辑就是进入过一次idle，然后重新回来了，这样的话，还是要重新切换到idle，就是下面resume的判断
                    (void)idle_fiber->wake();
                    idle_state = idle_fiber->getState();
                }
                if(idle_state == Fiber::State::INIT || idle_state == Fiber::State::READY)
                {
                    idle_fiber->resume();
                }
            }
            catch(const std::exception& exception)
            {
                LOG_ERROR << "scheduler=" << m_name << " idle fiber failed: " << exception.what();
            }// 这下面的逻辑 就是错误的情况，就退出run，没啥好看的，因为大概率不会
            m_idleThreadCount.fetch_sub(1, std::memory_order_acq_rel);
            if(idle_fiber->getState() == Fiber::State::EXCEPT)
            {
                reportFiberFailure(idle_fiber);
                break;
            }
            if(idle_fiber->getState() == Fiber::State::TERM)
            {
                break;
            }
            continue;
        }// if (!fetched.task.valid())
        // 下面就是真正消费任务的部分了
        // callback 的任务也都通过 fiber 消费
        Fiber::ptr running_fiber;
        const bool callback_task = fetched.task.callback() != nullptr;
        if(Fiber::ptr* fiber = fetched.task.fiber())
        {
            running_fiber = std::move(*fiber);
        }
        else if(Callback* callback = fetched.task.callback())
        {// 如果是callback任务，就要构造fiber，注意这里有一个复用上次构造的callback_fiber 的分支，就是下面的
            if(callback_fiber && (callback_fiber->getState() == Fiber::State::TERM || callback_fiber->getState() == Fiber::State::EXCEPT))
            {// 这就是复用的逻辑了，并且设计上就认为只有Term和Except两种状态，认为callback是短而小的
                callback_fiber->reset(std::move(*callback));
            }// 就是只有上一轮真正执行完或者抛了异常的回调任务，才可以在下一个回调任务来时复用
            else
            {
                callback_fiber = std::make_shared<Fiber>(std::move(*callback));
            }
            running_fiber = callback_fiber;// 最终都落到 running_fiber
        }
        Fiber::State suspend_state = Fiber::State::EXCEPT;
        bool resumed = false;
        try
        {
            suspend_state = running_fiber->resume();
            resumed = true;// 如果抛了异常，这个就不会赋值
        }
        catch(const std::exception& exception)
        {
            LOG_ERROR << "scheduler=" << m_name << " could not resume fiber="
                      << running_fiber->getId() << ": " << exception.what();
        }
        catch(...)
        {
            LOG_ERROR << "scheduler=" << m_name << " could not resume fiber="
                      << running_fiber->getId() << ": unknown error";
        }
        const Fiber::State state = resumed ? suspend_state : running_fiber->getState();
        if(state == Fiber::State::READY)
        {// 这个的情况就是任务主动让出，等待下一次执行，就入任务队列
            addTask(running_fiber);
            if(callback_task)// 这个的作用就是为了复用 callback_task
            {
                callback_fiber.reset();// 这个是调用的智能指针的reset，导致引用计数减一
            }
        }
        else if(state == Fiber::State::WAITING)
        {// 这个就是任务阻塞在某个环节，调度器自己不入队列，交给外部自行处理
            if(callback_task)
            {
                callback_fiber.reset();
            }
        }
        else if(state == Fiber::State::EXCEPT)
        {
            reportFiberFailure(running_fiber);
        }
        taskFinished();
    }

    t_scheduler = previous_scheduler;
    t_schedulerFiber = previous_scheduler_fiber;  
}

void Scheduler::taskFinished() noexcept
{// 活跃线程的开始实在fetch到有效的任务
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_activeThreadCount.fetch_sub(1, std::memory_order_acq_rel);
    }
    m_condition.notify_all();// 这个就是对应有READY的任务重新入队列的情况
}

bool Scheduler::hasRunnableTaskNoLock(ThreadId current_thread) const
{
    for(const Task& task : m_tasks)
    {// 遍历任务队列出现有效任务且满足线程亲和要求
        if(task.valid() && (task.threadId == ANY_THREAD || task.threadId == current_thread))
        {
            return true;
        }
    }
    return false;
}

void Scheduler::idle()
{// 不满足停机要求才能进入idle
    const ThreadId thread_id = GetThreadId();
    while (!canStop())
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_condition.wait(lock, [this, thread_id]() {
            return hasRunnableTaskNoLock(thread_id) || canStopNoLock();
        });
        lock.unlock();
        if(!canStop())
        {// 这就是让idle协程状态为WAITING
            Fiber::YieldToHold(Fiber::WaitReason::External);
        }
    }
}

void Scheduler::stop()
{// 就是线程join只能在构造它的父线程调用，
    if(GetThis() == this && (!m_useCaller || GetThreadId() != m_rootThreadId))
    {
        throw std::logic_error("Scheduler::stop cannot join its current worker thread");
    }
    if(m_useCaller && GetThreadId() != m_rootThreadId)
    {
        throw std::logic_error("a caller scheduler must be stopped by its construction thread");
    }

    std::size_t wake_count = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_autoStop.store(true, std::memory_order_release);
        m_stopping.store(true, std::memory_order_release);
        if(!m_started && m_threads.empty() && m_tasks.empty())
        {
            return;// 从未启动直接返回
        }
        wake_count = m_threadCount + (m_rootFiber ? 1U : 0U);
    }
    m_condition.notify_all();
    for(std::size_t index = 0; index < wake_count; ++index)
    {// 这里是唤醒所有等待者，让worker把已入队的任务跑完
        tickle();
    }
    if(m_rootFiber && !canStop())
    {// 根据根协程的状态，resume根协程
        Fiber::State state = m_rootFiber->getState();
        if(state == Fiber::State::WAITING)
        {
            (void)m_rootFiber->wake();
            state = m_rootFiber->getState();
        }
        if(state == Fiber::State::INIT || state == Fiber::State::READY)
        {
            m_rootFiber->resume();
        }
        if(m_rootFiber->getState() == Fiber::State::EXCEPT)
        {
            reportFiberFailure(m_rootFiber);
        }
    }// 根协程跑起来会推动重新检查 canStop() 然后从 run 返回 根协程结束
    std::vector<std::thread> threads;// join 等待 worker 把队列任务跑完 所以这里会阻塞
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        threads.swap(m_threads);
    }
    for(std::thread& thread : threads)
    {
        if(thread.joinable())
        {
            thread.join();
        }
    }
    {// 状态重置
        std::lock_guard<std::mutex> lock(m_mutex);
        m_started = false;
        m_registeredWorkers = 0;
        if(m_useCaller)
        {
            m_threadIds.erase(std::remove_if(m_threadIds.begin(), m_threadIds.end(), [this](ThreadId id) {
                return id != m_rootThreadId;
            }), m_threadIds.end());
        }
        else
        {
            m_threadIds.clear();
        }
    }
}

// 停机条件是 任务队列空，无活跃工作线程
bool Scheduler::canStopNoLock() const noexcept
{
    return m_autoStop.load(std::memory_order_acquire)
        && m_stopping.load(std::memory_order_acquire)
        && m_tasks.empty()
        && m_activeThreadCount.load(std::memory_order_acquire) == 0;
}

void Scheduler::reportFiberFailure(const Fiber::ptr& fiber) const noexcept
{
    try
    {
        fiber->rethrowIfFailed();
    }
    catch(const std::exception& exception)
    {
        LOG_ERROR << "scheduler=" << m_name << " fiber=" << fiber->getId() << " failed: " << exception.what();
    }
    catch(...)
    {
        LOG_ERROR << "scheduler=" << m_name << " fiber=" << fiber->getId() << " failed with an unknown exception";
    }
}

bool Scheduler::canStop()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return canStopNoLock();
}

void Scheduler::switchTo(ThreadId thread_id)
{
    Scheduler* const source = GetThis();
    if(source == this && (thread_id == ANY_THREAD || thread_id == GetThreadId()))
    {
        return;
    }
    Fiber::ptr current = Fiber::GetThis();// 当前还是在源调度器的worker当中，所以返回的是源worker中的任务，也就是期望投递的
    if(!current)
    {
        throw std::logic_error("Scheduler::switchTo must be called inside a Fiber");
    }
    addTask(current, thread_id);// 这个调用的是目标Fiber的投递任务
    Fiber::YieldToHold(Fiber::WaitReason::External);// 挂起当前线程真正运行的Fiber，对应的就是
}

std::ostream& Scheduler::dump(std::ostream& output) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    output << "[Scheduler name=" << m_name
           << " workers=" << m_threadCount
           << " active=" << m_activeThreadCount.load(std::memory_order_acquire)
           << " idle=" << m_idleThreadCount.load(std::memory_order_acquire)
           << " stopping=" << m_stopping.load(std::memory_order_acquire)
           << "]\n    ";
    for(std::size_t index = 0; index < m_threadIds.size(); ++index)
    {
        if(index != 0)
        {
            output << ", ";
        }
        output << m_threadIds[index];
    }
    return output;
}

SchedulerSwitcher::SchedulerSwitcher(Scheduler* target)
    : m_caller(Scheduler::GetThis())
{
    if(target != nullptr)
    {
        target->switchTo();
    }
}

SchedulerSwitcher::~SchedulerSwitcher() noexcept
{
    if(m_caller == nullptr)
    {
        return;
    }
    try
    {
        m_caller->switchTo();
    }
    catch(const std::exception& exception)
    {
        LOG_ERROR << "SchedulerSwitcher could not return to the caller: " << exception.what();
    }
    catch(...)
    {
        LOG_ERROR << "SchedulerSwitcher could not return to the caller: unknown error";
    }
}

}// namespace pans