#include <pans/address.h>
#include <pans/logger/log.h>

namespace {

const pans::LoggerPtr g_logger = PANS_LOG_NAME("system");

}

void test_address()
{
    std::vector<pans::Address::ptr> addrs;
    bool v = pans::Address::Lookup(addrs, "www.baidu.com");
    if(!v)
    {
        LOG_ERROR << "Lookup failed";
        return;
    }
    for(size_t i = 0; i < addrs.size(); ++i)
    {
        LOG_INFO << i << " - " << addrs[i]->toString();
    }
}

void test_iface()
{
    std::multimap<std::string, std::pair<pans::Address::ptr, uint32_t>> results;
    bool v = pans::Address::GetInterfaceAddresses(results);
    if(!v)
    {
        LOG_ERROR << "GetInterfaceAddresses failed";
        return;
    }
    for(auto& i : results)
    {
        LOG_INFO << i.first << " - " << i.second.first->toString() << " - " << i.second.second;
    }
}

void test_ipv4()
{
    auto addr = pans::IPv4Address::Create("127.0.0.1");
    if(addr)
    {
        LOG_INFO << addr->toString();
    }
}

int main()
{
    test_address();
    LOG_INFO << "----------------------------------------------------------";
    test_iface();
    LOG_INFO << "----------------------------------------------------------";
    test_ipv4();
    return 0;
}
