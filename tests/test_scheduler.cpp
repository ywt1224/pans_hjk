#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <iostream>

#include <pans/scheduler.h>
#include <pans/utils/thread_utils.h>

namespace {

using namespace std::chrono_literals; // 这个命令空间就提供了一个可以像自然语言一样处理时间的方式

std::atomic<int> g_functionCounter{0};

void FunctionTask()
{// 这个就是模拟一次执行任务吧，(最简单的就是给上面的原子变量自增一)
    g_functionCounter.fetch_add(1, std::memory_order_relaxed);
}

void Check(bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

template <typename Future>
void WaitReady(Future& future, const char* message)
{// 检查五秒内是否通过future做好了需要传递的信息
    if (future.wait_for(5s) != std::future_status::ready)
    {
        throw std::runtime_error(message);
    }
}

void TestFunc1()
{
    std::atomic<int> callback_count{0};
    std::atomic<int> fiber_steps{0};
    std::promise<void> fiber_done;// 这个 promise future 就是线程间通信的一种方式吧，但是得事先知道需要传递的这个类型是什么
    std::future<void> fiber_done_future = fiber_done.get_future();
    // 不开use_caller模式，其实就是只设置了一下线程数的成员变量
    pans::Scheduler scheduler(3, false, "main");
    scheduler.start();// 启动所有worker线程，进入run函数体，worker线程就会执行idle协程的逻辑
    scheduler.addTask(&FunctionTask);// 添加任务 唤醒worker线程，争抢任务执行

    for (int index = 0; index < 64; index++)
    {
        scheduler.addTask([&callback_count](){
            Check(pans::Scheduler::GetThis() != nullptr,"");// 这个的来源就是run函数的开头，就一定会有把t_scheduler设置为这里构造的Scheduler
            callback_count.fetch_add(1, std::memory_order_relaxed);
            // std::cout << std::this_thread::get_id() << std::endl;// 必须得加上这一行，不然后面的那个线程id就可能不会变
        });
    }
    // std::cout << "-----------------" << std::endl;
    scheduler.addTask([&]() {// 感觉这个可以打一下线程id，直观一点, 这样确实会打印不同的线程ID，证明确实是重新入队了的
        for (int step = 0; step < 3; step++)
        {
            fiber_steps.fetch_add(1, std::memory_order_relaxed);
            if (step != 2)
            {
                pans::Fiber::YieldToReady();
                // std::cout << "final: " << std::this_thread::get_id() << std::endl;
            }// 任务转成Ready状态，会切回run的主逻辑，并重新投递到任务队列当中，让其它的线程执行
        }
        fiber_done.set_value();// 最后这个任务会入队三次，然后结束设置promise，外界通过future获取结果，就是下面的第一个处理
        // std::cout << std::this_thread::get_id() << std::endl;
    });
    WaitReady(fiber_done_future,"READY fiber was not rescheduled");// 投递完任务会阻塞在这里
    scheduler.stop();
    Check(callback_count.load(std::memory_order_relaxed) == 64,"scheduler lost callbacks");
    Check(fiber_steps.load(std::memory_order_relaxed) == 3,"READY fiber ran the wrong number of times");
    Check(g_functionCounter.load(std::memory_order_relaxed) == 1,"legacy function-pointer task did not execute");
}

void TestFunc2()
{
    std::promise<pans::Fiber::ptr> suspended;
    auto suspended_future = suspended.get_future();
    std::promise<void> resumed;
    auto resumed_future = resumed.get_future();

    pans::Scheduler scheduler(2, false, "main");
    scheduler.start();
    scheduler.addTask([&]() {// 如果这里任务直接传协程呢，不太行，因为是移动语义，外部的这个会失效，还是得把这个Fiber送出去才可以
        suspended.set_value(pans::Fiber::GetThis());// worker切换到任务协程时，这个g_currentFiber肯定是不为空的
        pans::Fiber::YieldToHold(pans::Fiber::WaitReason::External);
        resumed.set_value();// 因为run里面设计的就是 任务自己WAITING，调度器就不管了，所以这里是外部通过promise得到协程，然后外部再投递到任务队列
    });
    WaitReady(suspended_future, "fiber did not publish its waiting handle");// worker线程执行到任务的第一行，这里就结束wait了，但是可能还没来得及YieldToHold
    pans::Fiber::ptr fiber = suspended_future.get();// 可能任务还没转成WAITING，所以这里要等一会
    const auto waiting_deadline = std::chrono::steady_clock::now() + 5s; 
    while (fiber->getState() != pans::Fiber::State::WAITING && std::chrono::steady_clock::now() < waiting_deadline)
    {
        std::this_thread::sleep_for(100us);
    }
    Check(fiber->getState() == pans::Fiber::State::WAITING, "fiber did not enter WAITING");
    scheduler.addTask(fiber);// 外部重新把任务入队列
    WaitReady(resumed_future, "explicitly scheduled WAITING fiber did not resume");
    scheduler.stop();// 通过什么的future，这个通知任务执行完毕
    Check(fiber->getState() == pans::Fiber::State::TERM, "resumed fiber did not terminate");
}

void TestFunc3()
{
    pans::Scheduler scheduler(2, false, "main");
    scheduler.start();
    std::promise<pans::Scheduler::ThreadId> selected_thread;
    auto selected_thread_future = selected_thread.get_future();// 这里就只是获取一下抢到这个任务的线程id，然后让后续任务，指定这个ID
    scheduler.addTask([&selected_thread]() { selected_thread.set_value(pans::GetThreadId()); });
    WaitReady(selected_thread_future, "could not discover a scheduler worker thread");

    const pans::Scheduler::ThreadId thread_id = selected_thread_future.get();
    constexpr int TASK_COUNT = 32;
    std::atomic<int> completed{0};
    std::promise<void> all_done;
    auto all_done_future = all_done.get_future();

    for (int index = 0; index < TASK_COUNT; index++)
    {// 重复32次投递指定同一ID的任务
        scheduler.addTask([&]() {// 指定ID的任务，任务体就是 判断是否是指定的线程ID
            Check(pans::GetThreadId() == thread_id,"thread-affine task ran on the wrong worker");
            if (completed.fetch_add(1, std::memory_order_acq_rel) + 1 == TASK_COUNT)
            {
                all_done.set_value();// 这个就是
            }
        },
        thread_id);
    }// 五秒内，任务要执行完
    WaitReady(all_done_future, "thread-affine tasks timed out");
    scheduler.stop();
    std::promise<void> restarted;
    auto restarted_future = restarted.get_future();
    scheduler.start();
    scheduler.addTask([&restarted]() { restarted.set_value(); });
    WaitReady(restarted_future,"restarted scheduler did not execute tasks");
    scheduler.stop();
}

void TestFunc4()
{
    pans::Scheduler first(1, false, "first");
    pans::Scheduler second(1, false, "second");
    std::promise<void> finished;
    auto finished_future = finished.get_future();
    std::atomic<u64> first_thread{0};
    std::atomic<u64> second_thread{0};
    std::atomic<u64> returned_thread{0};
    first.start();
    second.start();// 这个任务对于first而言，就是一个返回WAITING的任务，然后会把没执行完的上下文作为任务投递到second调度器的worker里
    first.addTask([&]() {// first 的worker线程开始run，就会对t_scheduler赋值
        first_thread.store(pans::GetThreadId(), std::memory_order_relaxed);
        {// 因为刚开始这里还是在first的worker里面嘛，所以switcher设置caller的时候，就可以通过t_scheduler直接设置
            pans::SchedulerSwitcher switcher(&second);// 因为run里resume任务协程时，会设置g_currentFiber，所以可以直接把这个作为任务，投递到目标调度器的任务队列上，然后挂起这个worker的任务协程，切换回worker的run主循环
            Check(pans::Scheduler::GetThis() == & second, "SchedulerSwitcher did not enter target scheduler");
            second_thread.store(pans::GetThreadId(), std::memory_order_relaxed);
        }// second的worker执行的是上面的后两行，这里切换器析构，把未执行的任务Fiber通过second的worker线程的g_currentFiber投递回first的任务队列
        Check(pans::Scheduler::GetThis() == &first, "SchedulerSwitcher did not return to source scheduler");
        returned_thread.store(pans::GetThreadId(), std::memory_order_relaxed);
        finished.set_value();// 这上面三行就都是在first的worker里面执行的了
    });
    WaitReady(finished_future, "SchedulerSwitcher migration timed out");
    first.stop();
    second.stop();
    std::cout << first_thread << ' ' << second_thread << ' ' << returned_thread << std::endl;  
    Check(first_thread.load(std::memory_order_relaxed) != second_thread.load(std::memory_order_relaxed), "fiber did not migrate to the second scheduler");
    Check(first_thread.load(std::memory_order_relaxed) == returned_thread.load(std::memory_order_relaxed), "fiber did not return to the first scheduler thread");
}

void TestFunc5()
{
    pans::Scheduler scheduler(1, true, "caller");
    std::atomic<int> executions{0};
    std::vector<std::function<void()>> callbacks;
    callbacks.emplace_back([&]() {executions.fetch_add(1, std::memory_order_relaxed);});
    callbacks.emplace_back([]() {throw std::runtime_error("expected scheduler test failure");});
    callbacks.emplace_back([&]() {executions.fetch_add(1, std::memory_order_relaxed);});
    Check(pans::Scheduler::GetThis() == &scheduler, "caller scheduler was not installed on its construction thread");// use_caller 模式里面会设置 当前线程的那两个全局线程
    Check(pans::Scheduler::GetMainFiber() != nullptr,"caller scheduler did not expose its root fiber");
    scheduler.start();// 这里还是只开启了，但是实际上不会有任何动作，因为不需要创建worker线程
    scheduler.addTask(callbacks.begin(), callbacks.end());
    // std::cout << "start" << std::endl;
    scheduler.stop();// 到这里才会驱动构造线程的Fiber去消费任务
    Check(executions.load(std::memory_order_relaxed) == 2,"exception stopped caller scheduler task draining");
}

}// namespace

int main()
{
    TestFunc1();
    TestFunc2();
    TestFunc3();
    TestFunc4();
    TestFunc5();
    return EXIT_SUCCESS;
}