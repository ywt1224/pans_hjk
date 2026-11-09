#ifndef PANS_INCLUDE_PANS_TIMER_H
#define PANS_INCLUDE_PANS_TIMER_H

#include <chrono>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <pans/export.h>
#include <pans/types.h>

namespace pans {

class TimerManager;
class PANS_API Timer final : public std::enable_shared_from_this<Timer>
{// 这个其实就是对任务的定时封装，执行的时间间隔，下一次执行的时间点，以及所属Manager
public:
    using ptr = std::shared_ptr<Timer>;// 下面这三个就只是为了书写方便吧，避免写太长的命名空间
    using Callback = std::function<void()>;
    using Clock = std::chrono::steady_clock;
    using Duration = std::chrono::milliseconds;

    bool cancel();
    bool refresh();
    bool reset(Duration interval, bool from_now);
    bool reset(u64 milliseconds,  bool from_now);
private:
    friend class TimerManager;
    struct Comparator; // 这个是用来给 Timer 容器排序的
    Timer(Duration interval, Callback callback, bool recurring, TimerManager* manager);
private:
    Duration m_interval{Duration::zero()};
    Clock::time_point m_next{};
    Callback m_callback;
    std::atomic<TimerManager*> m_manager{nullptr};
    bool m_recurring{false};
};// class Timer

/**
 * 
 * 是按照Timer的到期时间点升序排列的，而不是执行任务的间隔
 * （到期时间点的含义就是 这个时间需要执行这个Timer代表的任务了）
 * 
 * 这里Timer容器会按照Timer的到期时间点升序排列
 * 也就是说如果某一个Timer的时间点大于当前时间（就说明这个Timer还没到期）
 * 那么之后的Timer也就不会到期
 * 
 */
class PANS_API TimerManager
{
public:
    using Clock = Timer::Clock;
    using Duration = Timer::Duration;
    using Callback = Timer::Callback;

    TimerManager();
    virtual ~TimerManager();

    TimerManager(const TimerManager&) = delete;
    TimerManager& operator=(const TimerManager&) = delete;
    TimerManager(TimerManager&&) = delete;
    TimerManager& operator=(TimerManager&&) = delete;
    // 哦，所以这里的add，会返回一个Timer，可能就是通过这里来的吧
    Timer::ptr addTimer(Duration interval, Callback callback, bool recurring = false);
    Timer::ptr addTimer(u64 milliseconds, Callback callback, bool recurring = false);
    // 那其实这个什么条件就只是一个对象，它存在就是条件真，否则就是条件假，也不是什么表达式之类的布尔值求值
    Timer::ptr addConditionTimer(Duration interval, Callback callback, std::weak_ptr<void> condition,bool recurring = false);// 
    Timer::ptr addConditionTimer(u64 milliseconds, Callback callback, std::weak_ptr<void> condition,bool recurring = false);
    // 容器中第一个Timer过期还有多久（如果已经到期，就返回零）
    [[nodiscard]] std::optional<Duration> getNextTimeout() const;
    [[nodiscard]] u64 getNextTimer() const;

    void listExpiredCb(std::vector<Callback>& callbacks);
    [[nodiscard]] bool hasTimer() const;
    void cancelAllTimers();

    bool cancel(const Timer::ptr& timer);
    bool refresh(const Timer::ptr& timer);
    bool reset(const Timer::ptr& timer, Duration interval, bool from_now);
    bool reset(const Timer::ptr& timer, u64 milliseconds, bool from_now);
protected:
    virtual void onTimerInsertedAtFront() = 0;
private:
    friend class Timer;
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};// class TimerManager

}// namespace pans

#endif // PANS_INCLUDE_PANS_TIMER_H