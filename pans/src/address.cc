#include <sstream>
#include <netdb.h>
#include <ifaddrs.h>
#include <limits>

#include <pans/address.h>
#include <pans/logger/log.h>
#include <pans/types.h>

namespace pans {

namespace {

LoggerPtr g_logger = PANS_LOG_NAME("system");

template <typename T>// 在小端机器上执行字节转换，并不关注原来是什么字节序列
T byteswapOnLittleEndian(T value) noexcept// on就是在小端上的意思吧
{
    if constexpr (sizeof(T) == sizeof(u16))
    {
        return static_cast<T>(htons(static_cast<u16>(value)));
    }
    else
    {
        return static_cast<T>(htonl(static_cast<u32>(value)));
    }
}

template <typename T>
T CreateMask(u32 bits) noexcept// 参数代表需要清楚多少高位
{// 根据参数 bits，生成一个"清除高 bits 位、保留低 width − bits 位"的掩码
    constexpr auto width = sizeof(T) * 8;
    if(bits == 0)
    {
        return std::numeric_limits<T>::max();
    }
    if(bits >= width)
    {
        return 0;
    }
    return static_cast<T>(std::numeric_limits<T>::max() >> bits);
}

template <typename T>
u32 CountBits(T value) noexcept
{// 就是计算value这个数值，二进制中 1 的个数（popcount），不是位数
    u32 result = 0;
    while (value)
    {// 这个算法还挺巧妙
        value &= value - 1;// 每次消掉最低位的 1"，逐次计数。
        ++result;
    }
    return result;
}

}// namespace

Address::ptr Address::LookupAny(const std::string& host, int family, int type, int protocol)
{
    std::vector<Address::ptr> result;
    if (Lookup(result, host, family, type, protocol))
    {
        return result[0];
    }
    return nullptr;
}

IPAddress::ptr Address::LookupAnyIPAddress(const std::string& host, int family, int type, int protocol)
{// 就是和上述LookupAny的实现是一样的，只不过多加了一步强转成子类的实现
    std::vector<Address::ptr> result;
    if (Lookup(result, host, family, type, protocol))
    {
        for (auto& i : result)
        {
            IPAddress::ptr v = std::dynamic_pointer_cast<IPAddress>(i);
            if (v)
            {
                return v;
            }
        }
    }
    return nullptr;
}

bool Address::Lookup(std::vector<Address::ptr>& result, const std::string& host, int family, int type, int protocol)
{// 总结来说就是希望调用 getaddrinfo 接口去获取 addrinfo*的链表当中，然后关键的就是从host解析出 地址(node) 和 端口(service); 其它的都是固定套路
    // 1.前置准备工作，固定流程，貌似就是
    addrinfo hints{}, *results{}, *next{};
    hints.ai_flags = 0;
    hints.ai_family = family;
    hints.ai_socktype = type;
    hints.ai_protocol = protocol;
    hints.ai_addrlen = 0;
    hints.ai_canonname = NULL;
    hints.ai_addr = NULL;
    hints.ai_next = NULL;

    std::string node;
    const char* service = NULL;// 找到端口开始的那个指针位置
    
    // 2.解析node和service的逻辑，貌似就是先处理IPV6，没得到就处理IPV4，再没得到就是UNIX(这时全部地址就是node)
    if (!host.empty() && host[0] == '[')
    {// 你看这不就是解析IPv6地址的实现嘛
        const char* endipv6 = (const char*)memchr(host.c_str() + 1, ']', host.size() - 1);
        if (endipv6)
        {
            if (*(endipv6 + 1) == ':')
            {
                service = endipv6 + 2;
            }
            node = host.substr(1, endipv6 - host.c_str() - 1);// 从索引1开始，第二个参数是相对长度，这就得到了地址
        }
    }
    // 所以如果是IPv6地址，上述解析就不会为空，如果不是，那就尝试解析IPv4
    if (node.empty())
    {// 解析IPv4地址
        service = (const char*)memchr(host.c_str(), ':', host.size());
        if(service)
        {// 也有可能是 '::1' 的这种地址，就全赋值给node
            if(!memchr(service + 1, ':', host.c_str() + host.size() - service - 1))
            {
                node = host.substr(0, service - host.c_str());
                ++service;
            }
            else
            {
                service = nullptr;
            }
        }
    }
    if (node.empty())
    {// 默认兜底，这就是UNix地址，或者是 '::1' 这种情况
        node = host;    
    }
    
    // 3.通过getaddrinfo获取结果，然后遍历addrinfo链表，依次Create
    int error = getaddrinfo(node.c_str(), service, &hints, &results);
    if (error)
    {
        LOG_ERROR << "Address::Lookup getaddress(" << host <<", " << family << ", "
            << type << ") err=" << error << " errstr=" << gai_strerror(error);
        return false;
    }// 这里有一个小技巧，上面不是得到了addrinfo链表，要通过freeaddrinfo释放每个节点的内存, 这里就用了独占指针可指定析构的技巧，这个可以学习一下
    const std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> guard(results, freeaddrinfo);
    next = results;
    while (next)
    {
        result.push_back(Create(next->ai_addr, (socklen_t)next->ai_addrlen));
        next = next->ai_next;
    }
    return !result.empty();    
}

bool Address::GetInterfaceAddresses(std::multimap<std::string, std::pair<Address::ptr, u32>>& result, int family)
{
    ifaddrs* next = nullptr, *results = nullptr;
    if(getifaddrs(&results) != 0)// 这就是关键获取网卡信息的实现，得到ifaddrs链表
    {
        LOG_ERROR << "Address::GetInterfaceAddresses getifaddrs error, errno = " << errno << " errstr = " << strerror(errno);
        return false;
    }
    try// 这里的逻辑就是根据ifaddrs*所属的协议族，创建不同的类，然后加入到输出容器当中
    {
        for(next = results; next; next = next->ifa_next)
        {
            if(next->ifa_addr == nullptr || next->ifa_netmask == nullptr || next->ifa_name == nullptr)
            {// 对每个元素做前置检查
                continue;
            }
            Address::ptr addr;
            u32 prefix_len = INVALID32;
            if(family != AF_UNSPEC && family != next->ifa_addr->sa_family)
            {
                continue;
            }// 下面的逻辑就是根据所属的协议族，调用Create接口(会透传到子类)，然后得到掩码位数
            switch(next->ifa_addr->sa_family)
            {
            case AF_INET:
            {
                addr = Create(next->ifa_addr, sizeof(sockaddr_in));
                u32 netmask = ((sockaddr_in*)next->ifa_netmask)->sin_addr.s_addr;
                prefix_len = CountBits(netmask);
            }
            break;
            case AF_INET6:
            {
                addr = Create(next->ifa_addr, sizeof(sockaddr_in6));
                in6_addr& netmask = ((sockaddr_in6*)next->ifa_netmask)->sin6_addr;
                prefix_len = 0;
                for(int i = 0; i < 16; ++i)
                {
                    prefix_len += CountBits(netmask.s6_addr[i]);
                }
            }
            break;
            default:
            break;
            }
            if(addr)
            {// 插入到输出容器：键是网卡名字，值是std::pair<Address, 子网掩码位数>
                result.insert(std::make_pair(next->ifa_name, std::make_pair(addr, prefix_len)));
            }
        }
    }
    catch(...)
    {
        LOG_ERROR << "Address::GetInterfaceAddresses exception";
        freeifaddrs(results);
        return false;
    }
    freeifaddrs(results);
    return !result.empty();
}
// 获取iface指定网卡名的地址信息
bool Address::GetInterfaceAddresses(std::vector<std::pair<Address::ptr, u32>>& result, const std::string& iface, int family)
{
    if(iface.empty() || iface == "*")
    {// 既然是指定网卡名，那肯定有非空前置检查
        if(family == AF_INET6)
        {
            result.push_back(std::make_pair(std::make_shared<IPv6Address>(), 0U));
        }
        else if(family == AF_INET || family == AF_UNSPEC)
        {
            result.push_back(std::make_pair(std::make_shared<IPv4Address>(), 0U));
        }
        return !result.empty();
    }// 本质上就是先获取全部的网卡信息，然后再删选对应的网卡名
    std::multimap<std::string, std::pair<Address::ptr, u32>> results;
    if (!GetInterfaceAddresses(results, family))
    {
        return false;
    }// 下面就是筛选了，这个筛选的方法好像还有点不同
    auto its = results.equal_range(iface);// 所以这个函数返回的是符合key标准的迭代器首尾构成的pair
    for (;its.first != its.second; ++its.first)
    {// 所以可以把its当做首尾两个指针，代表这个区间，逐渐增加，就代表遍历这个区间中的所有元素
        result.push_back(its.first->second);
    }
    return !result.empty();
}

int Address::getFamily() const noexcept
{// 这个是纯虚接口，需要看具体子类的实现
    return getAddr()->sa_family;
}

std::string Address::toString() const
{// 这个就偷懒了，就是复用insert会产出字符可读形的地址，然后转成字符串返回就是了
    std::stringstream ss;
    insert(ss);
    return ss.str();
}

Address::ptr Address::Create(const sockaddr* addr, socklen_t addrlen)
{
    if (addr == nullptr || addrlen < sizeof(sa_family_t))
    {// 前置判断，最起码要有一个 sa_family_t 作为成员，因为这里会透传调用，就是根据sa_family_t得到的
        return nullptr;
    }
    sa_family_t family{};// 实际上就是
    // family = addr->sa_family; 那我直接这样不行吗？
    memcpy(&family, addr, sizeof(family));// 第二个参数作为源，第一个参数作为目标
    switch (family)
    {
    case AF_INET:
    {
        if (addrlen < sizeof(sockaddr_in))
        {
            return nullptr;
        }
        sockaddr_in native{};
        memcpy(&native, addr, sizeof(native));
        return std::make_shared<IPv4Address>(native);
    }
    case AF_INET6:
    {
        if(addrlen < sizeof(sockaddr_in6))
        {
            return nullptr;
        }
        sockaddr_in6 native{};
        memcpy(&native, addr, sizeof(native));
        return std::make_shared<IPv6Address>(native);
    }
    case AF_UNIX:
    {// 最起码得要有个文件名的长度
        if(addrlen < offsetof(sockaddr_un, sun_path) || addrlen > sizeof(sockaddr_un))
        {
            return nullptr;
        }
        auto result = std::make_shared<UnixAddress>();
        memcpy(result->getAddr(), addr, addrlen);
        result->setAddrLen(addrlen);
        return result;
    }
    default:
    {
        if(addrlen < sizeof(sockaddr))
        {
            return nullptr;
        }
        sockaddr native{}; 
        memcpy(&native, addr, sizeof(native));
        return std::make_shared<UnknownAddress>(native);
    }
    }
}

bool Address::operator<(const Address& rhs) const noexcept
{
    socklen_t minlen = std::min(getAddrLen(), rhs.getAddrLen());
    int result = memcmp(getAddr(), rhs.getAddr(), minlen);
    if (result < 0)
    {
        return true;
    }
    else if (result > 0)
    {
        return false;
    }
    else if (getAddrLen() < rhs.getAddrLen())
    {// 若这n个字节相同，则还需考虑长度
        return true;
    }
    return false;
}

bool Address::operator==(const Address& rhs) const noexcept
{
    return getAddrLen() == rhs.getAddrLen() && memcmp(getAddr(), rhs.getAddr(), getAddrLen()) == 0;
}

bool Address::operator!=(const Address& rhs) const noexcept
{
    return !(*this == rhs);
}

IPAddress::ptr IPAddress::Create(const char* address, u16 port)
{// 这个就是已知 IP地址 和端口之后的处理，这就是
    if(address == nullptr)
    {
        return nullptr;
    }
    addrinfo hints{}, *results{};
    hints.ai_flags = AI_NUMERICHOST;
    hints.ai_family = AF_UNSPEC;
    int error = getaddrinfo(address, NULL, &hints, &results);   
    if(error)
    {
        LOG_ERROR << "Address::Create(" << address << ", " << port << ") error=" << error
            << " errstr=" << gai_strerror(error);
        return nullptr;
    }// 它的创建逻辑其实就是转调用Address::Create(), 然后直接构造对应具体类的Create
    try
    {
        IPAddress::ptr result = std::dynamic_pointer_cast<IPAddress>(Address::Create(results->ai_addr, (socklen_t)results->ai_addrlen));
        if(result)
        {
            result->setPort(port);
        }
        freeaddrinfo(results);
        return result;
    }
    catch(...)
    {
        freeaddrinfo(results);
        return nullptr;
    }
    return nullptr;
}
// 把"人看的 IP 字符串 + 主机序端口"翻译成"内核 socket API 要的网络序 sockaddr_in"。
IPv4Address::ptr IPv4Address::Create(const char* address, u16 port)
{// 就是完成共享指针的构造，然后赋值对应的成员，端口和地址都使用大端的字节序
    if(address == nullptr)
    {
        return nullptr;
    }
    auto ret = std::make_shared<IPv4Address>();// 这下面就是处理地址和端口，并且都要是通过大端存储
    ret->m_addr.sin_port = byteswapOnLittleEndian(port);
    int result = inet_pton(AF_INET, address, &ret->m_addr.sin_addr);
    if(result <= 0)
    {
        LOG_ERROR << "IPv4Address::Create(" << address << ", " << port << ") ret = " << result << " error=" << errno
            << " errstr=" << strerror(errno);
        return nullptr;
    }
    return ret;
}

IPv4Address::IPv4Address(const sockaddr_in& address) noexcept
{
    m_addr = address;
}

IPv4Address::IPv4Address(u32 address, u16 port) noexcept
{
    memset(&m_addr, 0, sizeof(m_addr));
    m_addr.sin_family = AF_INET;
    m_addr.sin_port = byteswapOnLittleEndian(port);
    m_addr.sin_addr.s_addr = byteswapOnLittleEndian(address);
}

sockaddr* IPv4Address::getAddr() noexcept
{
    return (sockaddr*)&m_addr;
}

const sockaddr* IPv4Address::getAddr() const noexcept
{
    return (sockaddr*)&m_addr;
}

socklen_t IPv4Address::getAddrLen() const noexcept
{
    return sizeof(m_addr);
}

std::ostream& IPv4Address::insert(std::ostream& os) const
{
    return os << toIPString() << ":" << getPort();
}
// 因为存储的时候是用的大端字节序，这里就要转换一下
std::string IPv4Address::toIPString() const
{
    char text[INET_ADDRSTRLEN]{};
    if(inet_ntop(AF_INET, &m_addr.sin_addr, text, sizeof(text)) == nullptr)
    {
        throw std::runtime_error("IPv4 formatting failed");
    }
    return text;
}
// 注意看创建掩码时，是得到网络位上全为0的二进制数
IPAddress::ptr IPv4Address::broadcastAddress(u32 prefix_len) const
{// 所以这个参数代表的实际上是网络位的位数
    if (prefix_len > 32)
    {
        return nullptr;
    }
    sockaddr_in baddr(m_addr);// 难怪子网掩码是右移prefix_len位，原来就是为了和这里 或 操作配合上
    baddr.sin_addr.s_addr |= byteswapOnLittleEndian(CreateMask<u32>(prefix_len));
    return std::make_shared<IPv4Address>(baddr);
}
// 因为掩码是得到的网络位上全为0的二进制数，
// 这里要取网络位，所以就是先取反，再 &=, 注意都是大端序
IPAddress::ptr IPv4Address::networkAddress(u32 prefix_len) const
{
    if(prefix_len > 32)
    {
        return nullptr;
    }
    sockaddr_in baddr(m_addr);
    baddr.sin_addr.s_addr &= byteswapOnLittleEndian(static_cast<u32>(~CreateMask<u32>(prefix_len)));
    return std::make_shared<IPv4Address>(baddr);
}

IPAddress::ptr IPv4Address::subnetMask(u32 prefix_len) const
{
    if(prefix_len > 32)
    {
        return nullptr;
    }
    sockaddr_in subnet{};
    subnet.sin_family = AF_INET;
    subnet.sin_addr.s_addr = ~byteswapOnLittleEndian(CreateMask<u32>(prefix_len));
    return std::make_shared<IPv4Address>(subnet);
}
// 这两个接口是配合IPv4Address::IPv4Address(const sockaddr_in& address)这个构造函数使用的吧
u16 IPv4Address::getPort() const noexcept
{// 因为其它的都已经做好了转成大端的存储准备
    return byteswapOnLittleEndian(m_addr.sin_port);
}

void IPv4Address::setPort(u16 port) noexcept
{
    m_addr.sin_port = byteswapOnLittleEndian(port);
}

IPv6Address::ptr IPv6Address::Create(const char* address, u16 port)
{
    if(address == nullptr)
    {
        return nullptr;
    }
    auto ret = std::make_shared<IPv6Address>();
    ret->m_addr.sin6_port = byteswapOnLittleEndian(port);
    int result = inet_pton(AF_INET6, address, &ret->m_addr.sin6_addr);
    if(result <= 0)
    {
        LOG_ERROR << "IPv6Address::Create(" << address << ", " << port << ") ret = " << result << " error=" << errno
            << " errstr=" << strerror(errno);
        return nullptr;
    }
    return ret;
}

IPv6Address::IPv6Address() noexcept
{
    memset(&m_addr, 0, sizeof(m_addr));
    m_addr.sin6_family = AF_INET6;
}

IPv6Address::IPv6Address(const sockaddr_in6& address) noexcept
{
    m_addr = address;
}

IPv6Address::IPv6Address(const u8 address[16], u16 port) noexcept
{
    memset(&m_addr, 0, sizeof(m_addr));
    m_addr.sin6_family = AF_INET6;
    m_addr.sin6_port = byteswapOnLittleEndian(port);
    memcpy(&m_addr.sin6_addr.s6_addr, address, 16);
}

sockaddr* IPv6Address::getAddr() noexcept
{
    return (sockaddr*)&m_addr;
}

const sockaddr* IPv6Address::getAddr() const noexcept
{
    return (sockaddr*)&m_addr;
}

socklen_t IPv6Address::getAddrLen() const noexcept
{
    return sizeof(m_addr);
}

std::ostream& IPv6Address::insert(std::ostream& os) const
{
    return os << "[" << toIPString() << "]:" << getPort();
}

std::string IPv6Address::toIPString() const
{
    char text[INET6_ADDRSTRLEN]{};
    if(inet_ntop(AF_INET6, &m_addr.sin6_addr, text, sizeof(text)) == nullptr)
    {
        throw std::runtime_error("IPv6 formatting failed");
    }
    return text;
}

/**
 * 
 * 下面这三个返回地址的函数，其实逻辑都是一样的
 * 首先要看sockaddr_in6::in6_addr 它是16字节的
 * 所以对地址进行位操作获取广播地址，子网网络地址，掩码位数对应的地址
 * 就要逐16字节的去处理，所以你会看到三个函数都有一个共同的
 * 循环函数体，其中又会得到每个字节需要处理的位数，从而得到
 * 这个字节对应掩码(这里都是左移，所以需要修改对应的操作|= &=)
 * 
 */

IPAddress::ptr IPv6Address::broadcastAddress(u32 prefix_len) const
{
    if(prefix_len > 128)
    {
        return nullptr;
    }
    sockaddr_in6 result(m_addr);
    for(unsigned i = 0; i < 16; ++i)
    {// 保留的操作有 或0 以及 与1 但是要注意对主机位置0，所以是 取反 后再进行 或操作
        const unsigned start = i * 8;
        const unsigned kept = prefix_len <= start ? 0 : std::min(8U, prefix_len - start);
        const auto mask = static_cast<u8>(kept == 0 ? 0 : 0xFFU << (8 - kept));
        result.sin6_addr.s6_addr[i] |= static_cast<u8>(~mask);
    }
    return std::make_shared<IPv6Address>(result);
}

IPAddress::ptr IPv6Address::networkAddress(u32 prefix_len) const
{// 获取对应位数的地址，剩余位归0
    if(prefix_len > 128)
    {
        return nullptr;
    }
    sockaddr_in6 result(m_addr);
    for(unsigned i = 0; i < 16; ++i)
    {
        const unsigned start = i * 8;
        const unsigned kept = prefix_len <= start ? 0 : std::min(8U, prefix_len - start);
        const auto mask = static_cast<u8>(kept == 0 ? 0 : 0xFFU << (8 - kept));
        result.sin6_addr.s6_addr[i] &= mask;
    }
    return std::make_shared<IPv6Address>(result);
}

IPAddress::ptr IPv6Address::subnetMask(u32 prefix_len) const
{
    if(prefix_len > 128)
    {
        return nullptr;
    }
    sockaddr_in6 result{}; 
    result.sin6_family = AF_INET6;
    for(unsigned i = 0; i < 16; ++i)
    {
        const unsigned start = i * 8;
        const unsigned kept = prefix_len <= start ? 0 : std::min(8u, prefix_len - start);
        const auto mask = static_cast<u8>(kept == 0 ? 0 : 0xffu << (8 - kept));
        result.sin6_addr.s6_addr[i] = mask;
    }
    return std::make_shared<IPv6Address>(result);
}

u16 IPv6Address::getPort() const noexcept
{
    return byteswapOnLittleEndian(m_addr.sin6_port);
}

void IPv6Address::setPort(u16 port) noexcept
{
    m_addr.sin6_port = byteswapOnLittleEndian(port);
}


static const size_t MAX_PATH_LEN = sizeof(((sockaddr_un*)0)->sun_path) - 1;

UnixAddress::UnixAddress() noexcept
{
    memset(&m_addr, 0, sizeof(m_addr));
    m_addr.sun_family = AF_UNIX;
    m_length = offsetof(sockaddr_un, sun_path) + MAX_PATH_LEN;
}

UnixAddress::UnixAddress(const std::string& path)
{
    memset(&m_addr, 0, sizeof(m_addr));
    m_addr.sun_family = AF_UNIX;
    m_length = path.size() + 1;
    if(!path.empty() && path[0] == '\0')
    {
        --m_length;
    }
    if(m_length > sizeof(m_addr.sun_path))
    {
        throw std::logic_error("path too long");
    }
    memcpy(m_addr.sun_path, path.c_str(), m_length);
    m_length += offsetof(sockaddr_un, sun_path);
}

void UnixAddress::setAddrLen(u32 len)
{
    if(len < offsetof(sockaddr_un, sun_path) || len > sizeof(m_addr))
    {
        throw std::out_of_range("Unix address length");
    }
    m_length = len;
}

sockaddr* UnixAddress::getAddr() noexcept
{
    return (sockaddr*)&m_addr;
}

const sockaddr* UnixAddress::getAddr() const noexcept
{
    return (sockaddr*)&m_addr;
}

socklen_t UnixAddress::getAddrLen() const noexcept
{
    return m_length;
}

std::string UnixAddress::getPath() const
{
    const size_t count = m_length - offsetof(sockaddr_un, sun_path);
    if(count == 0)
    {
        return {};
    }
    if(m_addr.sun_path[0] == '\0')
    {
        return "\\0" + std::string(m_addr.sun_path + 1, count - 1);
    }
    const auto* end = static_cast<const char*>(memchr(m_addr.sun_path, 0, count));
    return std::string(m_addr.sun_path, end == nullptr ? count : static_cast<size_t>(end - m_addr.sun_path));
}

std::ostream& UnixAddress::insert(std::ostream& os) const
{
    return os << getPath();
}

UnknownAddress::UnknownAddress(int family) noexcept
{// memset函数：连续拷贝第二个参数的低八位作为一字节（总共是第三个参数的字节总数），拷贝到第一个参数代表的指针开始处
    memset(&m_addr, 0, sizeof(m_addr));// 把第一个参数 后续的(第三个参数)字节 都设置成 第二个参数的低八位的值
    m_addr.sa_family = family;
}

UnknownAddress::UnknownAddress(const sockaddr& address) noexcept
{
    m_addr = address;
}

sockaddr* UnknownAddress::getAddr() noexcept
{
    return (sockaddr*)&m_addr;
}

const sockaddr* UnknownAddress::getAddr() const noexcept
{
    return (sockaddr*)&m_addr;
}

socklen_t UnknownAddress::getAddrLen() const noexcept
{
    return sizeof(m_addr);
}

std::ostream& UnknownAddress::insert(std::ostream& os) const
{// 主要就是把成员的IP地址和端口，使用流式运算符到std::ostream当中
    os << "[UnknownAddress family = " << m_addr.sa_family << "]";
    return os;
}

std::ostream& operator<<(std::ostream& os, const Address& addr)
{
    return addr.insert(os);
}

}// namespace pans