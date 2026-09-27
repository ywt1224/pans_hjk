#ifndef PANS_INCLUDE_PANS_CONFIG_CONVERT_H
#define PANS_INCLUDE_PANS_CONFIG_CONVERT_H

#include <charconv>
#include <concepts>
#include <cstddef>
#include <list>
#include <map>
#include <set>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <yaml-cpp/yaml.h>

#include <pans/type_name.h>
#include <pans/utils/string_utils.h>

namespace pans{

namespace detail{
// 用来格式化这个转换错误的异常信息，参数就是传入的可变信息
[[noreturn]] PANS_API void ThrowConvertError(std::string_view type_name, std::string_view reason, std::string_view value = {});
// 就是把yaml配置文件的用来表示 Bool 的一些（比如：yes/no，true/false）；这些统一换成Bool变量
[[nodiscard]] PANS_API bool ParseBool(std::string_view text, bool& out) noexcept;
// 就是返回Yaml中不可再分的常量为字符串返回
[[nodiscard]] PANS_API const std::string& ScalarText(const YAML::Node& node, std::string_view type_name);

// 这个函数是把字符串表示的数字，转成实际1类型对应的数值
template <typename T>// 这个typename就是一点作用没有，就是给抛出异常时用的
requires std::is_arithmetic_v<T> && (!std::is_same_v<std::remove_cv_t<T>, bool>)
[[nodiscard]] T ParseArithmetic(std::string_view text, std::string_view type_name)
{//主要就是利用 from_chars_result 和 from_chars；然后 from_chars 通过最后一个参数识别是 整数还是浮点数解析
    std::string_view body = StringUtils::Trim(text);
    if(body.empty())// 去除左右空白后，判断是否为空，为空就直接抛出异常
    {// 因为下面的转换函数补忽略前导空格，所以需要去除空白
        ThrowConvertError(type_name, "空标量无法解析为数值");
    }

    if(body.front() == '+')
    {// 因为使用的转换函数只识别负号不识别正号
        body.remove_prefix(1);//这个是允许的，因为只是移动对应的观察范围
    }

    T value{};//这个用来接收转换后的数值
    std::from_chars_result result{};
    if constexpr (std::is_integral_v<T>)// 这个 constexpr 在这里加不加有什么影响吗？
    {// 默认只使用十进制和十六进制两种
        int base = 10;
        if(body.size() > 2 && body[0] == '0' && (body[1] == 'x' || body[1] == 'X'))
        {
            base = 16;
            body.remove_prefix(2);
        }
        result = std::from_chars(body.data(), body.data() + body.size(), value, base);
    }
    else
    {// 这里实际上如果不指定最后一个参数是识别不了用整数还是浮点解析的，但是上面一个判断已经取走了所有整数解析
        result = std::from_chars(body.data(), body.data() + body.size(), value);
    }
    if(result.ec != std::errc{} || result.ptr != body.data() + body.size())
    {//实际上这里还可以对 result.ec 做更精细的错误划分，比如超过 int 数值这些
        ThrowConvertError(type_name, "无法解析为数值", text);
    }
    return value;
}

template <typename T>// 这个函数作用就是把数值转成具体的 YamlNode
requires std::is_arithmetic_v<T> && (!std::is_same_v<std::remove_cv_t<T>, bool>)
[[nodiscard]] YAML::Node ArithmeticToNode(const T& value)
{//这里要用到的转换，就是上面相反的了，就是数值转成char类型指针
    //这个是 YAML::NODE 构造函数的要求吗？
    char buffer[64]{};
    const std::to_chars_result result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    if(result.ec != std::errc{})
    {
        ThrowConvertError(TypeName<T>(), "数值类型无法格式化为字符串");
    }// 这个 YAML::Node 直接调用这个构造就方便一点，直接就是构造 scalar 的情况；当然也可以先设定scalar的类型，然后再设置值，不过就没这么方便
    return YAML::Node(std::string(buffer, static_cast<std::size_t>(result.ptr - buffer)));
}

template <typename T>
concept YamlDecodable = requires(const YAML::Node& node, T& out)
{// 这两个concept是干啥
    { YAML::convert<T>::decode(node, out) } -> std::convertible_to<bool>;
};

template <typename T>
concept YamlEncodable = requires(const T& value)
{
    { YAML::convert<T>::encode(value) } -> std::convertible_to<YAML::Node>;
};

}//namespace pans::detail

// 这个模板类就是给外部进行类型和 YAML::Node 双向转换的
// 模板参数需要外部指定，比如 ConfigConvert<int>::FromNode(node) 这样的用法 
template <typename T>
class ConfigConvert
{
public:
    [[nodiscard]] static T FromNode(const YAML::Node& node)
    {
        constexpr std::string_view type_name = TypeName<T>();
        if constexpr (std::is_same_v<T,bool>)
        {
            bool value = false;
            const std::string& text = detail::ScalarText(node,type_name);
            if(!detail::ParseBool(text,value);)// 一切都是从这个函数为中心出发引申出来的
            {
                detail::ThrowConvertError(type_name,"无法解析为布尔值", text);
            }
            return value;
        }
        else if constexpr (std::is_same_v<T,std::string>)
        {
            return detail::ScalarText(node,type_name);
        }
        else if constexpr (std::is_arithmetic_v<T>)
        {
            return detail::ParseArithmetic<T>(detail::ScalarText(node,type_name),type_name);
        }
        else if constexpr (std::is_enum_v<T>)
        {//解析枚举类型返回的是 Underlying 需要转换为 T
            using Underlying = std::underlying_type_t<T>;
            return static_cast<T>(detail::ParseArithmetic<Underlying>(detail::ScalarText(node,type_name),type_name));
        }
        else
        {// 这就是一个保底分支，上面分支处理不了就到这里来
            static_assert(detail::YamlDecodable<T>, "该类型需要特化 pans::ConfigConvert<T> 或 YAML::convert<T>");
            T value{};
            if(!node.IsDefined() || !YAML::convert<T>::decode(node, value))
            {
                detail::ThrowConvertError(type_name, "YAML::convert 解码失败");
            }
            return value;
        }
    }

    //这个就是对称的向YAML::Node 转换了;数值类型的转换是支持的，其它的就是直接调用YAML::Node的构造函数
    // 底层还是调用的 std::string 的 YAML::Node 类型的构造函数
    [[nodiscard]] static YAML::Node ToNode(const T& value)
    {
        if constexpr (std::is_arithmetic_v<T> && !std::is_same_v<std::remove_cv_t<T>,bool>)
        {// 数值但是非enum枚举类型
            return detail::ArithmeticToNode(value);
        }
        else if constexpr (std::is_enum_v<T>)
        {
            return detail::ArithmeticToNode(static_cast<std::underlying_type_t<T>>(value));
        }
        else
        {
            static_assert(detail::YamlEncodable<T>, "该类型需要特化 pans::ConfigConvert<T> 或提供 YAML::convert<T>::encode");
            return YAML::Node(value);
        }
    }
};

namespace detail{
//这两块requires又是在干啥
template <typename C>
concept BackEmplaceable = requires(C& container,typename C::value_type&& value)
{
    container.emplace_back(std::move(value));
};

template <typename C>
concept Reservable = requires(C& container, std::size_t count)
{
    container.reserve(count);
};

// 这个就是实现序列容器与YAML::NodeType::Sequence 类型的 YAML::Node 之间的转换了
template <typename Container>
class SequenceConvert
{
public:
    using value_type = typename Container::value_type;
    [[nodiscard]] static Container FromNode(const YAML::Node& node)
    {// 从序列类型的 YAML::Node 转成序列容器类型
        if(!node.IsSequence())
        {
            ThrowConvertError(TypeName<Container>(), "期望 YAML 序列节点");
        }

        Container container;//后面的步骤就是遍历序列的YAML::Node;然后转成对应类型插入即可
        if constexpr (Reservable<Container>)
        {
            container.reserve(node.size());
        }
        for(const YAML::Node& item : node)
        {
            if constexpr (BackEmplaceable<Container>)
            {
                container.emplace_back(ConfigConvert<value_type>::FromNode(item));
            }
            else
            {
                container.emplace(ConfigConvert<value_type>::FromNode(item));
            }
        }
        return container;
    } 

    // 传进来一个序列容器，转成序列类型的 YAML::Node 
    [[nodiscard]] static YAML::Node ToNode(const Container& container)
    {
        YAML::Node node(YAML::NodeType::Sequence);
        for(const value_type& item : container)
        {
            node.push_back(ConfigConvert<value_type>::ToNode(item));
        }
        return node;
    }
};

//这个就是对应的map容器类的转换，其实是一样的啦
template <typename Map>
class StringMapConvert
{
public:
    using mapped_type = typename Map::mapped_type;

    [[nodiscard]] static Map FromNode(const YAML::Node& node)
    {
        if(!node.IsMap())
        {
            ThrowConvertError(TypeName<Map>(), "期望 YAML 映射节点");
        }
        Map container;
        if constexpr (Reservable<Map>)
        {
            container.reserve(node.size());
        }
        for(const auto& entry : node)
        {
            if(!entry.first.IsScalar())
            {
                ThrowConvertError(TypeName<Map>(), "映射的键必须是标量");
            }
            container.emplace(entry.first.Scalar(), ConfigConvert<mapped_type>::FromNode(entry.second));
        }
        return container;
    }

    [[nodiscard]] static YAML::Node ToNode(const Map& container)
    {
        YAML::Node node(YAML::NodeType::Map);
        for(const auto& [key, value] : container)
        {
            node[key] = ConfigConvert<mapped_type>::ToNode(value);
        }
        return node;
    }
};

}// namespace detail

//对外暴露的是容器类型的偏特化，这个偏特化的写法还挺有意思，就是直接继承，然后会直接使用父类的同名实现对吗
template <typename T, typename A>
class ConfigConvert<std::vector<T, A>> : public detail::SequenceConvert<std::vector<T, A>>
{};

template <typename T, typename A>
class ConfigConvert<std::list<T, A>> : public detail::SequenceConvert<std::list<T, A>>
{};

template <typename T, typename C, typename A>
class ConfigConvert<std::set<T, C, A>> : public detail::SequenceConvert<std::set<T, C, A>>
{};

template <typename T, typename H, typename E, typename A>
class ConfigConvert<std::unordered_set<T, H, E, A>> : public detail::SequenceConvert<std::unordered_set<T, H, E, A>>
{};

template <typename T, typename C, typename A>
class ConfigConvert<std::map<std::string, T, C, A>> : public detail::StringMapConvert<std::map<std::string, T, C, A>>
{};

template <typename T, typename H, typename E, typename A>
class ConfigConvert<std::unordered_map<std::string, T, H, E, A>> : public detail::StringMapConvert<std::unordered_map<std::string, T, H, E, A>>
{};

}//namespace pans

#endif //PANS_INCLUDE_PANS_CONFIG_CONVERT_H

