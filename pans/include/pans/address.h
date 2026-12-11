#ifndef PANS_INCLUDE_PANS_ADDRESS_H
#define PANS_INCLUDE_PANS_ADDRESS_H

#include <memory>
#include <string>
#include <sys/types.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <iostream>
#include <vector>
#include <map>

#include <pans/types.h>

namespace pans {

class IPAddress;// 这个代表所有网络协议族地址的基类
class Address
{// 这个就是所有地址的基类，它的主要作用就是一个纯虚接口，并抽取所有地址类的公共接口
public:
    using ptr = std::shared_ptr<Address>;

    [[nodiscard]] static Address::ptr Create(const sockaddr* addr, socklen_t addrlen);
    // 第一个参数是输出参数，代表查询到的地址结果，第二个参数是域名（查找对象）；第三个参数就是具体的协议族IPV4或PIV6或UNIX；第四个参数应该就是TCP，UDP这种吧，最后那个协议参数我还真不知道是什么
    [[nodiscard]] static bool Lookup(std::vector<Address::ptr>& result, const std::string& host, int family = AF_INET, int type = 0, int protocol = 0);
    [[nodiscard]] static Address::ptr LookupAny(const std::string& host, int family = AF_INET, int type = 0, int protocol = 0);
    [[nodiscard]] static std::shared_ptr<IPAddress> LookupAnyIPAddress(const std::string& host, int family = AF_INET, int type = 0, int protocol = 0);
    // 这两接口就是返回本机的网卡地址，一个返回的是网卡名，然后值是地址；另一个就是返回指定网卡名的那些地址
    [[nodiscard]] static bool GetInterfaceAddresses(std::multimap<std::string, std::pair<Address::ptr, u32>>& result, int family = AF_INET);
    [[nodiscard]] static bool GetInterfaceAddresses(std::vector<std::pair<Address::ptr, u32>>& result, const std::string& iface, int family = AF_INET);

    virtual ~Address() noexcept = default;

    [[nodiscard]] int getFamily() const noexcept;
    [[nodiscard]] virtual const sockaddr* getAddr() const noexcept = 0;
    [[nodiscard]] virtual sockaddr* getAddr() noexcept = 0;
    [[nodiscard]] virtual socklen_t getAddrLen() const noexcept = 0;

    virtual std::ostream& insert(std::ostream& os) const = 0;

    [[nodiscard]] std::string toString() const;

    [[nodiscard]] bool operator<(const Address& rhs) const noexcept;
    [[nodiscard]] bool operator==(const Address& rhs) const noexcept;
    [[nodiscard]] bool operator!=(const Address& rhs) const noexcept;
};// class Address

class IPAddress : public Address
{// 基本上就是一个纯虚接口，然后这个Create就是纯工厂吧，是给 Address::Create() 用的
public:
    using ptr = std::shared_ptr<IPAddress>;

    [[nodiscard]] static IPAddress::ptr Create(const char* address, u16 port = 0);
    [[nodiscard]] virtual std::string toIPString() const = 0;
    [[nodiscard]] virtual IPAddress::ptr broadcastAddress(u32 prefix_len) const = 0;
    [[nodiscard]] virtual IPAddress::ptr networkAddress(u32 prefix_len) const = 0;
    [[nodiscard]] virtual IPAddress::ptr subnetMask(u32 prefix_len) const = 0;
    [[nodiscard]] virtual u16 getPort() const noexcept = 0;
    virtual void setPort(u16 v) noexcept = 0;
};// class IPAddress    

class IPv4Address : public IPAddress
{
public:
    using ptr = std::shared_ptr<IPv4Address>;

    [[nodiscard]] static IPv4Address::ptr Create(const char* address, u16 port = 0);

    IPv4Address(const sockaddr_in& address) noexcept;
    IPv4Address(u32 address = INADDR_ANY, u16 port = 0) noexcept;

    [[nodiscard]] const sockaddr* getAddr() const noexcept override;
    [[nodiscard]] sockaddr* getAddr() noexcept override;
    [[nodiscard]] socklen_t getAddrLen() const noexcept override;

    std::ostream& insert(std::ostream& os) const override;
    [[nodiscard]] std::string toIPString() const override;

    [[nodiscard]] IPAddress::ptr broadcastAddress(u32 prefix_len) const override;
    [[nodiscard]] IPAddress::ptr networkAddress(u32 prefix_len) const override;
    [[nodiscard]] IPAddress::ptr subnetMask(u32 prefix_len) const override;
    [[nodiscard]] u16 getPort() const noexcept override;
    void setPort(u16 v) noexcept override;
private:
    sockaddr_in m_addr;// 一个16位的端口号，一个32位的IP地址，都是用数值存储
};

class IPv6Address : public IPAddress
{
public:
    using ptr = std::shared_ptr<IPv6Address>;

    [[nodiscard]] static IPv6Address::ptr Create(const char* address, u16 port = 0);

    IPv6Address() noexcept;
    IPv6Address(const sockaddr_in6& address) noexcept;
    IPv6Address(const u8 address[16], u16 port = 0) noexcept;

    [[nodiscard]] const sockaddr* getAddr() const noexcept override;
    [[nodiscard]] sockaddr* getAddr() noexcept override;
    [[nodiscard]] socklen_t getAddrLen() const noexcept override;
    
    std::ostream& insert(std::ostream& os) const override;
    [[nodiscard]] std::string toIPString() const override;
    
    [[nodiscard]] IPAddress::ptr broadcastAddress(u32 prefix_len) const override;
    [[nodiscard]] IPAddress::ptr networkAddress(u32 prefix_len) const override;
    [[nodiscard]] IPAddress::ptr subnetMask(u32 prefix_len) const override;
    [[nodiscard]] u16 getPort() const noexcept override;
    void setPort(u16 v) noexcept override;
private:
    sockaddr_in6 m_addr;
}; // class IPv6Address

class UnixAddress : public Address
{
public:
    using ptr = std::shared_ptr<UnixAddress>;

    UnixAddress() noexcept;
    UnixAddress(const std::string& path);

    [[nodiscard]] const sockaddr* getAddr() const noexcept override;
    [[nodiscard]] sockaddr* getAddr() noexcept override;
    [[nodiscard]] socklen_t getAddrLen() const noexcept override;

    std::ostream& insert(std::ostream& os) const override;

    void setAddrLen(u32 v);
    [[nodiscard]] std::string getPath() const;
private:
    sockaddr_un m_addr;
    socklen_t m_length;
};// class UnixAddress

class UnknownAddress : public Address
{
public: 
    using ptr = std::shared_ptr<UnknownAddress>;

    UnknownAddress(int family) noexcept;
    UnknownAddress(const sockaddr& addr) noexcept;

    [[nodiscard]] const sockaddr* getAddr() const noexcept override;
    [[nodiscard]] sockaddr* getAddr() noexcept override;
    [[nodiscard]] socklen_t getAddrLen() const noexcept override;
    
    std::ostream& insert(std::ostream& os) const override;
private:
    sockaddr m_addr;
};// class UnknownAddress

std::ostream& operator<<(std::ostream& os, const Address& addr);

}// namespace pans

#endif // PANS_INCLUDE_PANS_ADDRESS_H