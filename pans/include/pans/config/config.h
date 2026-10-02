#ifndef PANS_INCLUDE_PANS_CONFIG_CONFIG_H
#define PANS_INCLUDE_PANS_CONFIG_CONFIG_H

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include <yaml-cpp/yaml.h>

#include <pans/config/config_var.h>
#include <pans/config/convert.h>
#include <pans/export.h>
#include <pans/type_name.h>

namespace pans {

class PANS_API Config final
{//就是一个全是静态方法的类，用来统一管理这些方法，还有隐藏一些私有方法
public://用父类指针存储所有的子类
    using ConfigVarMap = std::unordered_map<std::string,ConfigVarBase::ptr>;
    using VisitFn = std::function<void(const ConfigVarBase::ptr&)>;//就是一个类似反问权限的东西

    Config() = delete;
    //这个的是实现感觉就是通用的，通过创建函数，父类接收，然后强转为子类返回
    template <typename T>//对外提供的接口，有传入默认值的这些重载
    static std::shared_ptr<ConfigVar<T>> Lookup(std::string_view name,const T& default_value,std::string_view description = {})
    {//内部还是使用 LookupOrCreate 去实现，这个就很好，既有了模板的泛型，又不会在头文件暴露太多细节实现
        ConfigVarBase::ptr base = LookupOrCreate(name,TypeName<T>(),
            [&default_value,description](std::string normalized_name) -> ConfigVarBase::ptr
            {//这里只是传了一个Lambda表达式，具体怎么用，传什么样的参数，交给LookupOrCreate内部去做
                return std::make_shared<ConfigVar<T>>(std::move(normalized_name), default_value, std::string(description));
            });
        if(!base)
        {
            return nullptr;
        }// 是只能调用dynamic_pointer_cast这个进行强转吗
        auto typed = std::dynamic_pointer_cast<ConfigVar<T>>(base);
        if (!typed)
        {
            detail::ReportConfigError("Config::Lookup", base->getName(), TypeName<T>(), "已注册的配置项使用了不同的转换器类型");
        }
        return typed;
    }

    //这两个接口的实现，就是直接去map里查找了，没有Create的过程，然后就是返回值不同
    [[nodiscard]] static ConfigVarBase::ptr LookupBase(std::string_view name);

    template <typename T>
    static std::shared_ptr<ConfigVar<T>> Lookup(std::string_view name)
    {
        return std::dynamic_pointer_cast<ConfigVar<T>>(LookupBase(name));
    }

    static void LoadFromYaml(const YAML::Node& root);
    static void LoadFromConfDir(std::string_view path, bool force = false);
    static void Visit(const VisitFn& callback);

    static void ClearAllListeners();

    [[nodiscard]] static bool IsValidName(std::string_view name) noexcept;

    [[nodiscard]] static std::string NormalizeName(std::string_view name);

    [[nodiscard]] static std::size_t Size();
private:
    using CreateFn = std::function<ConfigVarBase::ptr(std::string)>;
    static ConfigVarBase::ptr LookupOrCreate(std::string_view name, std::string_view type_name, const CreateFn& create);
    static ConfigVarBase::ptr CheckType(ConfigVarBase::ptr var, std::string_view type_name);
};

}// namespace pans

#endif //PANS_INCLUDE_PANS_CONFIG_CONFIG_H