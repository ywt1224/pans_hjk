#include <future>
#include <fcntl.h>

#include <pans/iomanager.h>

namespace {

using namespace std::chrono_literals;

void Check(bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

template <typename Future>
void WaitReady(Future& future, const char* message)
{
    if (future.wait_for(5s) != std::future_status::ready)
    {
        throw std::runtime_error(message);
    }
}

class Pipe final
{
public:
    Pipe()
    {
        if (::pipe2(m_fds, O_NONBLOCK | O_CLOEXEC) != 0)
        {
            throw std::runtime_error("pipe2 failed");
        }
    }

    ~Pipe()
    {
        ::close(m_fds[0]);
        ::close(m_fds[1]);
    }

    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;

    [[nodiscard]] int readFd() const noexcept {return m_fds[0];}
    [[nodiscard]] int writeFd() const noexcept {return m_fds[1];}

    void writeByte() const
    {
        const char byte = 'x';
        Check(::write(m_fds[1], &byte, sizeof(byte)) == 1, "pipe write failed");
    }

    void readByte() const
    {
        char byte = 0;
        Check(::read(m_fds[0], &byte, sizeof(byte)) == 1, "pipe read failed");
    }

private:
    int m_fds[2]{-1, -1};
};// class Pipe

void TestFunc1()
{
    pans::IOManager iom(2, false, "main");
    Pipe pipe;
    std::promise<void> callback_done;
    auto callback_future = callback_done.get_future();
    Check(iom.addEvent(pipe.readFd(), pans::IOManager::Event::READ, [&]() {
        pipe.readByte();// 这个就是监听pipe的读端，然后这个事件触发的任务就是读取，设置future
        callback_done.set_value();// 感觉这里可以打印一下线程id，来看看到底是不是子线程完成的任务
    }) == 0, "could not register callback event1");
    pipe.writeByte();// 往写端写数据，这样就触发读端fd的读事件
    WaitReady(callback_future, "read callback event timed out");
    
    // 下面是测试是否能正常del对应的FdContext，就不会执行了，cancel才会执行
    std::atomic<int> deleted_callback{0};
    Check(iom.addEvent(pipe.readFd(), pans::IOManager::Event::READ, [&]() {
        deleted_callback.fetch_add(1);
    }) == 0, "could not register callback event2");// 这里就是取走 对应读事件的触发任务；然后析构此任务，也没有分发执行
    Check(iom.delEvent(pipe.readFd(), pans::IOManager::Event::READ), "event deletion failed");
    Check(!iom.delEvent(pipe.readFd(), pans::IOManager::Event::READ), "event was deleted twice");
    std::this_thread::sleep_for(5ms);
    Check(deleted_callback.load() == 0, "deleted event callback executed");
    iom.stop();
}

/**
 * 
 * 这也能加一些打印，来保证确实是由stop驱动的消费任务
 * 这就能测试两个，一个是idle正常会把超时任务也addTask，还一个就是stop时的驱动创建线程切换到run协程处理任务
 * 还有一个对应的功能就是addTimer时，如果是插入到第一个过期位置的话
 * 会有 onTimerInsertedAtFront 触发，而这个就是通过wake_fd去唤醒epoll_wait
 * 而这里的话，因为启用了use_caller,且没有worker线程在epoll_wait之上
 * 这样定时任务就还在 timer容器里，等待stop时，再去addTask
 * 然后消费
 * 
 * 所以第二个测试，就是不启用use_caller模式
 * 且有worker执行idle协程中，等待在epoll_wait之上
 * 所以就可以通过wake_fd唤醒某个的worker，去把Timer加入到任务队列
 * 然后切换回run去取任务，消费
 * 
 */
void TestFunc2()// 测试在use_caller模式下，stop是否切换到caller的run去处理，这里的逻辑就是本线程进入到idle
{// 从epoll_wait超时返回，然后添加超时任务到任务队列，然后切换回run主逻辑，然后消费任务
    pans::IOManager caller_manager(1, true, "caller1");
    std::atomic<bool> caller_timer_fired{false};
    caller_manager.addTimer(2ms, [&]() { caller_timer_fired.store(true); });
    caller_manager.stop();// stop驱动切换到根协程，然后idle添加定时任务，再切回run去消费定时任务
    Check(caller_timer_fired.load(), "caller-mode stop did not drain its timer");

    pans::IOManager restarted(2, false, "io_restart");
    restarted.stop();
    restarted.start();// 注意在有worker执行idle协程，等待在epoll_wait上时
    std::promise<void> restarted_timer;// addTimer是会唤醒worker去把Timer入任务队列
    auto restarted_future = restarted_timer.get_future();// 然后切换回run循环取任务，消费任务
    restarted.addTimer(2ms, [&]() { restarted_timer.set_value(); });
    WaitReady(restarted_future, "restarted IOManager did not execute its timer");
    restarted.stop();
}

/**
 * 
 * 这里的逻辑是这样的，首先worker线程切换到idle协程执行，等待在epoll_wait
 * 然后构造线程，添加任务，然后等待在registered_future上
 * 然后addTask中因为有idle线程，就进行tickle，也就是通过wake_fd
 * 触发事件，让其中一个worker得到事件，从epoll_wait返回
 * 这就触发，把这个任务送到任务队列，然后切换回run主循环，取任务，消费任务
 * 
 * 这就进入到任务消费环节
 * 
 * 进入到任务消费，这时拿到任务的worker的线程局部的Fiber全局变量
 * 就代表这个任务Fiber，然后addEvent添加了一个空callback的事件
 * 就是用这个任务执行Fiber的线程全局的Fiber去替代callback，这样，readFd对应的事件就
 * 挂载到了epoll_fd上面，然后worker执行任务到设置register，并从任务执行Fiber切换回
 * run 主循环，然后构造线程通过写端触发读端的读事件，这样就又唤醒了epoll_wait
 * 由拿到任务的worker去执行后续的任务，所以这里是有一个先后顺序的
 * 
 * 任务的前半，再到构造线程的写端写数据，
 * 再到任务后半，再到构造线程收尾，这里可以家一些打印，判断一下
 */
void TestFunc3()
{
    pans::IOManager iom(2, false, "main");
    Pipe pipe;
    std::promise<void> registered;
    auto registered_future = registered.get_future();
    std::promise<void> resumed;
    auto resumed_future = resumed.get_future();
    iom.addTask([&]() {// worker会捕获this，执行run时，会设置t_scheduler,所以这里可以判断成功
        Check(pans::IOManager::GetThis() == &iom, "task lost its IOManager context");
        Check(iom.addEvent(pipe.readFd(), pans::IOManager::Event::READ) == 0, "could not register Fiber event");
        registered.set_value();// 这里会在worker线程当中注册一个FdContext，任务函数是worker线程正在执行的Fiber，也就是这个消费任务本身
        pans::Fiber::YieldToHold(pans::Fiber::WaitReason::IO);
        pipe.readByte();
        resumed.set_value();
    });
    WaitReady(registered_future, "Fiber did not register its IO event");
    pipe.writeByte();
    WaitReady(resumed_future, "IO event did not resume its Fiber");
    iom.stop();
}

void TestFunc4()//测试循环Timer是否正常，这个就有点像超时重试了
{// 测试cancelEvent是否能让任务执行；重复cancel是否会从关注类型为空直接返回false
    pans::IOManager iom(2, false, "main");
    Pipe pipe;
    std::promise<void> canceled;
    auto canceled_future = canceled.get_future();
    Check(iom.addEvent(pipe.readFd(), pans::IOManager::Event::READ, [&]() {
        canceled.set_value();// cancelEvent 是会取走对应的EventContext，然后如任务队列执行的
    }) == 0, "could not register cancelable event");
    Check(iom.cancelEvent(pipe.readFd(), pans::IOManager::Event::READ), "cancelEvent failed");
    WaitReady(canceled_future, "cancelEvent did not dispatch its callback");

    std::promise<void> canceled_all;
    auto canceled_all_future = canceled_all.get_future();
    Check(iom.addEvent(pipe.readFd(), pans::IOManager::Event::READ, [&]() {
        canceled_all.set_value();
    }) == 0, "could not register event for cancelAll");
    Check(iom.cancelAll(pipe.readFd()), "cancelAll failed");
    WaitReady(canceled_all_future, "cancelAll did not dispatch its callback");
    Check(!iom.cancelAll(pipe.readFd()), "cancelAll succeeded without registered events");

    std::promise<void> one_shot_done;// 这个最终会触发tickle，通过wake_fd唤醒worker
    auto one_shot_future = one_shot_done.get_future();
    iom.addTimer(5ms, [&]() { one_shot_done.set_value(); });
    WaitReady(one_shot_future, "epoll did not wake for a one-shot timer");
    std::atomic<int> recurring_count{0};
    std::promise<void> recurring_done;
    auto recurring_future = recurring_done.get_future();
    pans::Timer::ptr timer = iom.addTimer(2ms, [&]() {
            if (recurring_count.fetch_add(1) + 1 == 3)
            {
                Check(timer->cancel(), "IOManager recurring timer could not cancel itself");
                recurring_done.set_value();
            }
        },
        true);
    WaitReady(recurring_future, "recurring IOManager timer did not complete");
    Check(recurring_count.load() == 3, "recurring timer executed the wrong number of times");
    iom.stop();
}

}// namespace

int main()
{
    TestFunc1();
    TestFunc2();
    TestFunc3();
    TestFunc4();

    return EXIT_SUCCESS;
}