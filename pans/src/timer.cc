#include <algorithm>
#include <iterator>
#include <limits>
#include <mutex>
#include <set>
#include <set>
#include <shared_mutex>
#include <stdexcept>

#include <pans/macros.h>
#include <pans/timer.h>

namespace pans{

namespace {

[[nodiscard]] Timer::Duration CheckedDuration(u64 milliseconds)
{// 这个就是校验传入的时间间隔没有超过最大限制
    using Rep = Timer::Duration::rep;// 这个rep是个啥
    constexpr auto MAX = static_cast<u64>(std::numeric_limits<Rep>::max());
    if (milliseconds > MAX)
    {
        throw std::overflow_error("timer interval exceeds milliseconds range");
    }
    return Timer::Duration(static_cast<Rep>(milliseconds));
}

}// namespace

struct Timer::Comparator
{// 这个就是用来作为容器的排序方式的，在创建容器的时候传入
    bool operator()(const Timer::ptr& lhs, const Timer::ptr& rhs) const noexcept
    {
        if (lhs == rhs)
        {
            return false;
        }
        if (!lhs)
        {
            return true;
        }
        if (!rhs)
        {
            return false;
        }
        if (lhs->m_next != rhs->m_next)
        {
            return lhs->m_next < rhs->m_next;
        }
        return lhs.get() < rhs.get();// 这里就是直接按照地址顺序去返回
    }
};// struct Timer::Comparator

struct TimerManager::Impl
{
    mutable std::shared_mutex mutex;
    std::set<Timer::ptr, Timer::Comparator> timers;
};

Timer::Timer(Duration interval, Callback callback, bool recurring, TimerManager* manager)
    : m_interval(interval)
    , m_next(Clock::now() + interval)
    , m_callback(std::move(callback))
    , m_manager(manager)
    , m_recurring(recurring)
{}
// 实际上下面实现的这些就是转而调用Manager的接口
// 这是符合预期的嘛，因为就是设计通过Manager来控制生命周期
bool Timer::cancel()
{
    auto* manager = m_manager.load();
    return manager != nullptr && manager->cancel(shared_from_this()); 
}

bool Timer::refresh()
{
    auto* manager = m_manager.load();
    return manager != nullptr && manager->refresh(shared_from_this()); 
}

bool Timer::reset(Duration interval, bool from_now)
{
    auto* manager = m_manager.load();
    return manager != nullptr && manager->reset(shared_from_this(), interval, from_now);
}

bool Timer::reset(u64 milliseconds, bool from_now)
{
    return reset(CheckedDuration(milliseconds), from_now);
}

TimerManager::TimerManager()
    : m_impl(std::make_unique<Impl>())
{}

TimerManager::~TimerManager()
{
    cancelAllTimers();
}

Timer::ptr TimerManager::addTimer(Duration interval, Callback callback, bool recurring)
{
    ASSERT_RETVAL2(callback && (interval > Duration::zero() || (interval == Duration::zero() && !recurring)), nullptr, "invalid params when adding timer");
    Timer::ptr timer(new Timer(interval, std::move(callback), recurring, this));
    bool inserted_at_front = false;
    {
        std::unique_lock lock(m_impl->mutex);// 返回的是一个迭代器
        const auto inserted_it = m_impl->timers.insert(timer).first;// 仅仅只是一个成员，不是成员函数，对外可访问的
        inserted_at_front = inserted_it == m_impl->timers.begin();
    }
    if (inserted_at_front)
    {
        onTimerInsertedAtFront();// 这个就是看后续的继承子类的具体业务实现了
    }
    return timer;
}

Timer::ptr TimerManager::addTimer(u64 milliseconds, Callback callback, bool recurring)
{
    return addTimer(CheckedDuration(milliseconds), std::move(callback), recurring);
}

Timer::ptr TimerManager::addConditionTimer(Duration interval, Callback callback, std::weak_ptr<void> condition, bool recurring)
{// 就是添加一个任务，任务体是 在执行之前检验一下 condition 是否还有效的callback包装
    ASSERT_RETVAL2(callback, nullptr, "condition timer callback must not be empty");
    return addTimer(interval, [condition = std::move(condition), callback = std::move(callback)]() mutable {
            if (condition.lock())
            {
                callback();
            }
        },recurring);// 由Timer的callback成员接管了这个临时的Lambda对象
}

Timer::ptr TimerManager::addConditionTimer(u64 milliseconds, Callback callback, std::weak_ptr<void> condition, bool recurring)
{
    return addConditionTimer(CheckedDuration(milliseconds), std::move(callback), std::move(condition), recurring);
}

std::optional<TimerManager::Duration> TimerManager::getNextTimeout() const
{
    std::shared_lock lock(m_impl->mutex);
    if (m_impl->timers.empty())
    {
        return std::nullopt;
    }
    const Clock::time_point now = Clock::now();// 这往下的就是核心逻辑，其它都是防御性
    const Clock::time_point next = (*(m_impl->timers.begin()))->m_next;
    if (next <= now)
    {
        return Duration::zero();
    }
    return std::chrono::ceil<Duration>(next - now);
}

u64 TimerManager::getNextTimer() const //这个实际上就是上一个函数的返回u64版本，因为重载的原因，函数名得不一致
{
    const std::optional<Duration> timeout = getNextTimeout();
    if (!timeout)
    {
        return INVALID64;
    }
    return static_cast<u64>(timeout->count());// 实际上就是 int64 转为 u64
}
// 实现想法就是，找到第一个过期时间大于当前时间的（这样之后的都没过期，之前的都过期）
void TimerManager::listExpiredCb(std::vector<Callback>& callbacks)
{
    std::vector<Callback> expired_callbacks;
    const Clock::time_point now = Clock::now();
    {// 两步：1.拿出所有过期Timer并erase；2.取出所有callback（根据是否循环），选择是否要重新insert
        std::unique_lock lock(m_impl->mutex);
        auto end = m_impl->timers.begin();
        while (end != m_impl->timers.end() && (*end)->m_next <= now )
        {
            ++end;
        }// 所以这里出循环，要么就是找到了第一个大于now的，要么就是到了最后一个元素的后一位置
        if (end == m_impl->timers.begin())
        {
            return;// 边界条件
        }
        // 如果不整这么个RAII，就直接在set上处理，会有内存的全部释放吗，这就要看erase的机制了
        std::vector<Timer::ptr> expired(m_impl->timers.begin(), end);// RAII机制，这里会释放其它未移动的成员
        m_impl->timers.erase(m_impl->timers.begin(), end);
        expired_callbacks.reserve(expired.size());
        for(const Timer::ptr& timer : expired)
        {// 这里就是根据已经过期的Timer，再依据是否循环，决定是移动还是重新入Manager
            if (timer->m_recurring)
            {
                expired_callbacks.push_back(timer->m_callback);
                timer->m_next = now + timer->m_interval;
                m_impl->timers.insert(timer);
            }
            else
            {// 非循环，那就直接移动callback过来，再置空所属manager，（这里是利用的RAII机制，统一清理timer结构体其它的内容）
                expired_callbacks.push_back(std::move(timer->m_callback));
                timer->m_manager = nullptr;
            }
        }
    }
    callbacks.reserve(callbacks.size() + expired_callbacks.size());
    std::move(expired_callbacks.begin(), expired_callbacks.end(), std::back_inserter(callbacks));
}// 最后的这个插入，你要不想这么写，你就循环insert吧

bool TimerManager::hasTimer() const
{
    std::shared_lock lock(m_impl->mutex);
    return !m_impl->timers.empty();
}

void TimerManager::cancelAllTimers()
{// 反正要清理的就是callback 和manager的置空，其它的都是一些常规类型
    std::vector<Callback> discarded_callbacks;
    {// 这里划一个局部作用域的作用是什么，还没搞清楚
        std::unique_lock lock(m_impl->mutex);
        discarded_callbacks.reserve(m_impl->timers.size());
        for (const Timer::ptr& timer : m_impl->timers)
        {
            timer->m_manager = nullptr;
            if (timer->m_callback)
            {
                discarded_callbacks.push_back(std::move(timer->m_callback));
            }
        }
        m_impl->timers.clear();// 直接使用这个clear不能达到清理的效果吗，还要手动callback这是为啥
    }
}

bool TimerManager::cancel(const Timer::ptr& timer)
{// 根据传入的Timer取消在manager中的管理（所以要验证是属于当前manager）；
    [[maybe_unused]] Callback discarded_callback;//那这里也说明了erase不会调用元素的构造函数，只是容器里不再有
    {// 两步：1.从set中摘除Timer；2.通过这个参数清理manager和callback
        std::unique_lock lock(m_impl->mutex);
        if (!timer || timer->m_manager != this || !timer->m_callback)
        {
            return false;
        }
        const auto it = m_impl->timers.find(timer);
        if (it == m_impl->timers.end())
        {
            return false;
        }
        m_impl->timers.erase(it);// 从容器中摘除
        timer->m_manager = nullptr;// 置空 以及 后续的RAII机制清理callback
        discarded_callback = std::move(timer->m_callback);
    }
    return true;
}

bool TimerManager::refresh(const Timer::ptr& timer)
{
    std::unique_lock lock(m_impl->mutex);
    if (!timer || timer->m_manager != this || !timer->m_callback)
    {
        return false;
    }
    const auto it = m_impl->timers.find(timer);
    if (it == m_impl->timers.end())
    {
        return false;
    }
    m_impl->timers.erase(it);
    timer->m_next = Clock::now() + timer->m_interval;
    m_impl->timers.insert(timer);
    return true;
}
// reset就是duration也被设置了，但是callback没变
bool TimerManager::reset(const Timer::ptr& timer, Duration interval, bool from_now)
{
    ASSERT_RETVAL(timer && (interval > Duration::zero() || (!timer->m_recurring && interval == Duration::zero())), false);
    bool inserted_at_front = false;
    {
        std::unique_lock lock(m_impl->mutex);
        if (!timer || timer->m_manager != this || !timer->m_callback)
        {
            return false;
        }
        const auto it = m_impl->timers.find(timer);
        if (it == m_impl->timers.end())
        {
            return false;
        }
        const Clock::time_point start = from_now ? Clock::now() : timer->m_next - timer->m_interval;
        m_impl->timers.erase(it);
        timer->m_interval = interval;
        timer->m_next = start + interval;
        const auto inserted_it = m_impl->timers.insert(timer).first;
        inserted_at_front = inserted_it == m_impl->timers.begin();
    }
    if (inserted_at_front)
    {
        onTimerInsertedAtFront();
    }
    return true;
}

bool TimerManager::reset(const Timer::ptr& timer, u64 milliseconds, bool from_now)
{
    return reset(timer, CheckedDuration(milliseconds), from_now);
}

}// namespace pans