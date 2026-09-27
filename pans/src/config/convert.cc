#include <array>
#include <cstddef>
#include <string>
#include <string_view>

#include <pans/config/convert.h>

namespace pans::detail {

namespace{

[[nodiscard]] constexpr char ToLowerAscii(char ch) noexcept
{//只有大写的时候才进行转换，小写就直接返回，所以考虑周全一点还要有非字母判断这类
    return (ch >= 'A' && ch <='Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

constexpr std::array<std::string_view, 6> TRUE_WORDS{"true", "yes", "on", "y", "1", "t"};
constexpr std::array<std::string_view, 6> FALSE_WORDS{"false", "no", "off", "n", "0", "f"};

// 忽略大小写，两个字符从是否相等
[[nodiscard]] bool EqualsIgnoreCase(std::string_view lhs, std::string_view rhs) noexcept
{
    if (lhs.size() != rhs.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < lhs.size(); ++i)
    {
        if (ToLowerAscii(lhs[i]) != ToLowerAscii(rhs[i]))
        {
            return false;
        }
    }
    return true;
}

}// namespace

// 注意返回值，是指本次转换是否成功，至于真正代表的bool值是由输入参数out代表
bool ParseBool(std::string_view text, bool& out) noexcept
{
    const std::string_view body = StringUtils::Trim(text);
    for(const std::string_view word : TRUE_WORDS)
    {
        if (EqualsIgnoreCase(body,word))
        {
            out = true;
            return true;
        }
    }

    for(const std::string_view word : FALSE_WORDS)
    {
        if (EqualsIgnoreCase(body,word))
        {
            out = false;
            return true;
        }
    }
    return false;
}

// 这个函数的作用就是把 YAML::Node 最底层不可再分的信息，转成字符串返回
// 这里为什么返回值就是一个string的引用呢，应该就是和node.Scalar();有关吧
const std::string& ScalarText(const YAML::Node& node, std::string_view type_name)
{
    if(!node.IsDefined())
    {
        ThrowConvertError(type_name, "节点不存在");
    }
    if(!node.IsScalar())
    {
        ThrowConvertError(type_name, "期望 YAML 标量节点");
    }
    return node.Scalar();
}

}// namespace pans::detail 