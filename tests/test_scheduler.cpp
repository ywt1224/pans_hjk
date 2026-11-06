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
        });
    }
    
    scheduler.addTask([&]() {// 感觉这个可以打一下线程id，直观一点
        for (int step = 0; step < 3; step++)
        {
            fiber_steps.fetch_add(1, std::memory_order_relaxed);
            if (step != 2)
            {
                pans::Fiber::YieldToReady();
                std::cout << std::this_thread::get_id();
            }// 任务转成Ready状态，会切回run的主逻辑，并重新投递到任务队列当中，让其它的线程执行
        }
        fiber_done.set_value();// 最后这个任务会入队三次，然后结束设置promise，外界通过future获取结果，就是下面的第一个处理
        std::cout << std::this_thread::get_id();
    });
    WaitReady(fiber_done_future,"READY fiber was not rescheduled");// 投递完任务会阻塞在这里
    scheduler.stop();
    Check(callback_count.load(std::memory_order_relaxed) == 64,"scheduler lost callbacks");
    Check(fiber_steps.load(std::memory_order_relaxed) == 3,"READY fiber ran the wrong number of times");
    Check(g_functionCounter.load(std::memory_order_relaxed) == 1,"legacy function-pointer task did not execute");
}

int main()
{
    TestFunc1();
    return EXIT_SUCCESS;
}

}// namespace 