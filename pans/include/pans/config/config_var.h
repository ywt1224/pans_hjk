#ifndef PANS_INCLUDE_PANS_CONFIG_CONFIG_VAR_H
#define PANS_INCLUDE_PANS_CONFIG_CONFIG_VAR_H

#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>

#include <pans/config/convert.h>
#include <pans/types.h>

namespace pans{

using ListenerId = u64;

namespace detail{
// 这个函数只是实现日志打印，抛异常也交给，调用函数处，自行添加
PANS_API void ReportConfigError(std::string_view operation,std::string_view name,std::string_view type_name,std::string_view reason);
//线程安全的获取监听器名称
[[nodiscard]] PANS_API ListenerId NextListenerId() noexcept;
//名称规范化转小写
[[nodiscard]] PANS_API std::string NormalizeConfigName(std::string name);
//判断名称是否有效，其实就是是否在规定的字符集合里面
[[nodiscard]] PANS_API bool IsValidConfigName(std::string_view name) noexcept;

}//namespace detail

class PANS_API ConfigVarBase
{
public:
    using ptr = std::shared_ptr<ConfigVarBase>;

    explicit ConfigVarBase(std::string name,std::string description = {});
    virtual ~ConfigVarBase();

    //禁止拷贝和移动构造和赋值
    ConfigVarBase(const ConfigVarBase&) = delete;
    ConfigVarBase& operator=(const ConfigVarBase&) = delete;
    ConfigVarBase(ConfigVarBase&&) = delete;
    ConfigVarBase& operator=(ConfigVarBase&&) = delete;

    [[nodiscard]] const std::string& getName() const noexcept { return m_name; }
    [[nodiscard]] const std::string& getDescription() const noexcept { return m_description; }
    //和 YAML::Node 之间的相互转换，
    [[nodiscard]] virtual YAML::Node toNode() const = 0;
    virtual bool fromNode(const YAML::Node& node) = 0;
    // 其实还是拿 YAML::Node 作为的中间点
    [[nodiscard]] std::string toString() const;
    bool fromString(std::string_view value);

    [[nodiscard]] virtual std::string_view getTypeName() const noexcept = 0;

    virtual void removeListener(ListenerId id) = 0;
    virtual void clearListeners() = 0;
    [[nodiscard]] virtual std::size_t listenerCount() const = 0;
protected://子类可继承
    std::string m_name;
    std::string m_description;
};

//具体的 ConfigVar 子类实现，也是模板，因为类型多变嘛
template <typename T,typename Convert = ConfigConvert<T>>
class ConfigVar final : public ConfigVarBase
{
public:
    using ptr = std::shared_ptr<ConfigVar>;
    // 这就是抽象出来的监听器里的行为，当值发生改变时，需要执行的动作
    using OnChange = std::function<void(const T& old_value,const T& new_value)>;

    ConfigVar(std::string name,T default_value,std::string description = {})
        : ConfigVarBase(std::move(name),std::move(description))
        , m_value(std::make_shared<const T>(std::move(default_value)))
    {}

    ~ConfigVar() override
    {
        clearListeners();
    }

    [[nodiscard]] T getValue() const {return *m_value.load(std::memory_order_acquire);}
    [[nodiscard]] std::shared_ptr<const T> getSnapshot() const noexcept
    {
        return m_value.load(std::memory_order_acquire);
    }
    //返回值的含义就是本次调用是否真正改变了配置值
    bool setValue(T value)//fromNode就是通过这个来实现的
    {   //如果传入的这个模板参数值，没有实现对应的移动构造呢，这个是不是就有问题
        auto new_value = std::make_shared<const T>(std::move(value));
        std::shared_ptr<const T> old_value;
        {
            std::lock_guard<std::mutex> lock(m_writeMutex);
            old_value = m_value.load(std::memory_order_relaxed);
            if constexpr (std::equality_comparable<T>)
            {//我暂时还不知道这个，这个判断的返回是什么意思
                if(*old_value == *new_value)
                {//懒更新？但是这个返回值不会有误解吗，所以这里返回值的作用到底是什么含义呢
                    return false;//就是表示值未更新，提前返回，不需要通知监听器
                }
            }//原子变量的这个load和store操作是啥意思，智能指针不是指向一个不可变对象吗，这是把整个智能指针换了吗
            m_value.store(new_value,std::memory_order_release);
        }
        notify(*old_value,*new_value);
        return true;
    }

    [[nodiscard]] YAML::Node toNode() const override {return Convert::ToNode(*getSnapshot());}

    bool fromNode(const YAML::Node& node) override
    {
        try
        {
            setValue(Convert::FromNode(node));
            return true;
        }
        catch (const std::exception& e)
        {
            detail::ReportConfigError("ConfigVar::fromNode", m_name, getTypeName(), e.what());
        }
        catch (...)
        {
            detail::ReportConfigError("ConfigVar::fromNode", m_name, getTypeName(), "未知异常");
        }
        return false;
    }
    //这里只返回一个视图，这个得去看看内部，好像是有分配内存的吧，但是何时释放呢，单例？忘了
    [[nodiscard]] std::string_view getTypeName() const noexcept override {return TypeName<T>();}

    ListenerId addListener(OnChange callback)
    {
        if(!callback)
        {
            return 0;
        }

        const ListenerId id = detail::NextListenerId();
        auto shared_callback = std::make_shared<const OnChange>(std::move(callback));
        {
            std::lock_guard<std::mutex> lock(m_listenersMutex);
            m_listeners.emplace_back(id,std::move(shared_callback));
        }
        return id;
    }

    void removeListener(ListenerId id) override
    {
        std::lock_guard<std::mutex> lock(m_listenersMutex);
        for (auto it = m_listeners.begin(); it != m_listeners.end(); it++)
        {
            if(it->m_id == id)
            {
                m_listeners.erase(it);
                return;
            }
        }
    }

    void clearListeners() override
    {
        std::lock_guard<std::mutex> lock(m_listenersMutex);
        m_listeners.clear();
    }

    [[nodiscard]] std::size_t listenerCount() const override
    {
        std::lock_guard<std::mutex> lock(m_listenersMutex);
        return m_listeners.size();
    }

private:
    struct ListenerEntry
    {
        ListenerId m_id{0};
        std::shared_ptr<const OnChange> m_callback;
    };

    void notify(const T& old_value, const T& new_value) const
    {
        std::vector<ListenerEntry> snapshot;
        {//先获取所有监听者的快照，然后再遍历，避免长时间获取锁，并且设计上就只想通知调用前有的监听者
            std::lock_guard<std::mutex> lock(m_listenersMutex);
            snapshot = m_listeners;
        }
        for (const ListenerEntry& entry : snapshot)
        {
            try
            {
                (*entry.m_callback)(old_value,new_value);
            }
            catch (const std::exception& e)
            {
                detail::ReportConfigError("ConfigVar::listener", m_name, getTypeName(), e.what());
            }
            catch (...)
            {
                detail::ReportConfigError("ConfigVar::listener", m_name, getTypeName(), "未知异常");
            }  
        }
    }

private:
    std::atomic<std::shared_ptr<const T>> m_value;
    std::mutex m_writeMutex;
    mutable std::mutex m_listenersMutex;
    std::vector<ListenerEntry> m_listeners;
};


}//namespace pans

#endif//PANS_INCLUDE_PANS_CONFIG_CONFIG_VAR_H