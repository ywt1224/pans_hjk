#include <sys/socket.h>
#include <arpa/inet.h>

#include <pans/fd_manager.h>
#include <pans/hook.h>
#include <pans/iomanager.h>
#include <pans/macros.h>
#include <pans/logger/log.h>

namespace {

const pans::LoggerPtr g_logger = PANS_LOG_NAME("system");

}// namespace

/**
 * 它这个逻辑就是stop驱动构造线程resume根协程，
 * 从而在run中消费任务，执行第一个任务Fiber的时候，先取到sleep 1，
 * 然后sleep-hook就，并构造定时任务，切换回run协程
 * 取第二个任务Fiber，执行sleep3，
 * 并构造定时任务，切换回run协程
 * 这时任务列表空了，就进入IOManager::idle
 * 这里就会去查找过期的Timer，就会去执行了，
 * 这里可以在listExpiredCb中加打印看到，确实是进入了的
 * 这个逻辑还挺好
 * 
 */
void test_sleep()
{// 
    LOG_INFO << "--------------------";
    pans::IOManager iom(1, true, "main");// 启用use_caller模式，由stop驱动构造线程消费任务
    iom.addTask([](){// 那刚开始进去的时候就是rootFiber的
        pans::Fiber::ptr fb1 = pans::Fiber::GetThis();
        LOG_INFO << "sleep 1 start fb = " << fb1->getId();
        sleep(2);
        pans::Fiber::ptr fb2 = pans::Fiber::GetThis();
        LOG_INFO << "sleep 2 start fb = " << fb2->getId();
    });

    iom.addTask([](){
        pans::Fiber::ptr fb1 = pans::Fiber::GetThis();
        LOG_INFO << "sleep 3 start fb = " << fb1->getId();
        sleep(3);// 这里切换回
        pans::Fiber::ptr fb2 = pans::Fiber::GetThis();
        LOG_INFO << "sleep 4 start fb = " << fb2->getId();
    });
    iom.stop();// 到这里才开始使用本线程去执行rootFiber
}

void test_sock()
{
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_RETNONE(sock >= 0);
    bool is_sock_nonblock = fcntl_f(sock, F_GETFL) & O_NONBLOCK;
    if(is_sock_nonblock)
    {
        LOG_INFO << "current socket is nonblock";
    }
    auto ctx = pans::FdManager::Instance().get(sock);
    bool is_user_nonblock = ctx->getUserNonBlock();
    if(!is_user_nonblock)
    {
        LOG_INFO << "user intend is block";
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(80);
    inet_pton(AF_INET, "180.101.49.44", &addr.sin_addr.s_addr);
    LOG_INFO << "begin connect";
    int ret = connect(sock, (const sockaddr*)&addr, sizeof(addr));
    LOG_INFO << "connect ret = " << ret;
    if(ret)
    {
        LOG_ERROR << " errno = " << errno;
        return;
    }
    const char data[] = "GET / HTTP/1.0\r\n\r\n";
    ret = send(sock, data, sizeof(data), 0);
    LOG_INFO << "send ret = " << ret;
    if(ret <= 0)
    {
        LOG_ERROR << " errno = " << errno;
        return;
    }
    std::string buff;
    buff.resize(9182);
    ret = recv(sock, &buff[0], buff.size(), 0);
    LOG_INFO << "recv ret = " << ret;
    if(ret <= 0)
    {
        LOG_ERROR << " errno = " << errno;
        return;
    }
    buff.resize(ret);
    LOG_INFO << buff;
}

int main()
{
    test_sleep();
    pans::IOManager iom(1, true, "main");
    iom.addTask(test_sock);
    iom.stop();
    return 0;
}