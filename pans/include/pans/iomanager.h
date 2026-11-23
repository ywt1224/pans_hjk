#ifndef PANS_INCLUDE_PANS_IOMANAGER_H
#define PANS_INCLUDE_PANS_IOMANAGER_H

#include <pans/scheduler.h>
#include <pans/timer.h>

namespace pans {
// 所以它这里的语义是 类本身是一个Scheduler，同时也提供注册定时任务的接口
class PANS_API IOManager : public Scheduler, public TimerManager
{// 他这里有多个父类，所以 构造的时候，也还要回忆 父类的构造函数
public:
    using ptr = std::shared_ptr<IOManager>;
    
    enum class Event : u32
    {// 这个用于类内部自己定义事件类型，这些是和epoll_event的类型是相同的吗
        NONE = 0x0,
        READ = 0x1,
        WRITE = 0x4,
    };// IOManager::Event::WRITE, 就是类似这样的事件类型枚举

    explicit IOManager(std::size_t threads = 1, bool use_caller = true, const std::string& name = "");
    ~IOManager() override;// 这里标识为了重载，嗯........这个的价值是什么呢
    IOManager(const IOManager&) = delete;
    IOManager& operator=(const IOManager&) = delete;
    IOManager(IOManager&&) = delete;
    IOManager& operator=(IOManager&&) = delete;   

    int addEvent(int fd, Event event, std::function<void()> callback = {});
    bool delEvent(int fd, Event event);
    bool cancelEvent(int fd, Event event);
    bool cancelAll(int fd);

    static bool CancelFdAcrossManagers(int fd);
    [[nodiscard]] static bool CancelEventAcrossManagers(int fd, Event event);
    // 这个也是重载，好像是Scheduler的吧
    [[nodiscard]] static IOManager* GetThis() noexcept;

    [[nodiscard]] u64 registerCancellationAction(std::function<void()> action);
    void unregisterCancellationAction(u64 key) noexcept;
    [[nodiscard]] bool isShuttingDown() const noexcept;
protected:// 这里大部分就是重载的scheduler的实现
    void tickle() override;
    [[nodiscard]] bool canStop() override;
    void idle() override;
    void onTimerInsertedAtFront() override;
    [[nodiscard]] bool canStop(u64& timeout);
private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};// class IOManager

}// namespace pans

#endif // PANS_INCLUDE_PANS_IOMANAGER_H