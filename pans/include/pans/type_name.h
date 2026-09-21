#ifndef PANS_INCLUDE_PANS_TYPE_NAME_H
#define PANS_INCLUDE_PANS_TYPE_NAME_H

#include <cstddef>
#include <source_location>
#include <string_view>

namespace pans::detail {

template <typename T>// 这个consteval 关键字是干啥的，还有这个函数作用是什么，为什么就加个模板，其它啥也没用
[[nodiscard]] consteval  std::string_view  
TypeNameProbe() noexcept
{//返回当前函数的实现定义名称，其中会包含模板实参信息。所以后续就是从当前函数的实现定义名称提取对应的类型出来，所以对不同编译器有不同处理
#if defined(_MSC_VER)
    return __FUNCSIG__;
#else
    return std::source_location::current().function_name();
#endif  
}

[[nodiscard]] constexpr std::string_view //这个函数就是具体从模板函数的完整签名中，得到实参的类型
ExtractMsvcTypeName(std::string_view signature) noexcept
{//constexpr这个关键字作用也忘了
    constexpr std::string_view marker = "TypeNameProbe<";
    constexpr std::string_view suffix = ">(void)";
    // 在签名里面，查找 marker 的出现位置，方便提取？；rfind的作用是啥，怎么实现呢？就是直接从右边的同等长度子串开始遍历对比吧
    const std::size_t marker_pos = signature.rfind(marker);
    if(marker_pos == std::string_view::npos)
    {
        return signature;
    }
    //这个就是提取marker和suffix中间的字段
    const std::size_t begin = marker_pos + marker.size();
    const std::size_t end = signature.rfind(suffix);
    if(end == std::string_view::npos || end <= begin)
    {
        return signature;
    }
    return signature.substr(begin, end - begin);
}

template <typename T>
[[nodiscard]] consteval std::string_view 
ExtractTypeName() noexcept
{// 这个consteval 是要求里面的所有变量都是 constexpr 的吗
    constexpr std::string_view signature = TypeNameProbe<T>();

    // 这个就是不同编译器的实例后的类型，提取的实现就是根据这个来的
    // GCC: consteval std::string_view pans::detail::TypeNameProbe() [with T = int;...]
    // Clang: std::string_view pans::detail::TypeNameProbe() [T = int]
    // MSCV: pans::detail::TypeNameProbe<int>(void) noexcept
#if defined(_MSC_VER) && !defined(__clang__)// MSVC非clang编译器
    constexpr std::string_view type_name = ExtractMsvcTypeName(signature);
    static_assert(type_name != signature, "无法识别当前 MSVC 的函数签名格式");
    return type_name;
#else //这个思路应该挺清晰的，就是 GCC 和 Clang 都是查找 T= 后的字段
    constexpr std::string_view marker = "T = ";
    constexpr std::size_t marker_pos = signature.find(marker);

    if constexpr (marker_pos == std::string_view::npos)
    {
        return signature;
    }
    else
    {
        constexpr std::size_t begin = marker_pos + marker.size();
        constexpr std::size_t semicolon = signature.find(';', begin);
        constexpr std::size_t bracket = signature.find(']');
        constexpr std::size_t end = semicolon != std::string_view::npos ? semicolon : bracket;
        if constexpr (end == std::string_view::npos || end <= begin)
        {
            return signature.substr(begin);
        }
        else
        {
            return signature.substr(begin, end - begin);
        }
    }
#endif
}

template<typename T>
inline constexpr std::string_view TYPE_NAME = ExtractTypeName<T>();

}// pans::detail

namespace pans{

template<typename T>
[[nodiscard]] consteval std::string_view TypeName() noexcept
{//为什么TypeName不直接调用ExtractTypeName，是为了缓存，不用每次都去调用，同样的类型T，可以复用 TYPE_NAME<T> 
    return detail::TYPE_NAME<T>;
}

} // namespace pans

#endif // PANS_INCLUDE_PANS_TYPE_NAME_H