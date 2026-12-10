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

template <typename T>// 小端转大端
T byteswapOnLittleEndian(T value) noexcept// on就是在小端上的意思吧
{// 网络是大端，计算机存储是小端，所以这里其实就是小端转大端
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
{// 就是计算value这个数值，对应的二进制存储，一共有多少位
    u32 result = 0;
    while (value)
    {// 这个算法还挺巧妙
        value &= value - 1;
        ++result;
    }
    return result;
}

}// namespace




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