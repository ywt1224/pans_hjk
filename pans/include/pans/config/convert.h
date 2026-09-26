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
{
    { YAML::convert<T>::decode(node, out) } -> std::convertible_to<bool>;
};

template <typename T>
concept YamlEncodable = requires(const T& value)
{
    { YAML::convert<T>::encode(value) } -> std::convertible_to<YAML::Node>;
};

}//namespace pans::detail

}//namespace pans

#endif //PANS_INCLUDE_PANS_CONFIG_CONVERT_H

