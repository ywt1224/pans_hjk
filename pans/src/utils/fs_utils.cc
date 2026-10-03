#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <pans/macros.h>
#include <pans/utils/string_utils.h>
#include <pans/utils/fs_utils.h>

namespace pans {

void FSUtils::ListAllFile(std::vector<std::string>& files, std::string_view path, std::string_view suffix)
{//核心就是通过比遍历 std::filesystem::recursive_directory_iterator(root, options)
    //然后取得想要的后缀，就加入到输出参数的vector里面，其它都是在为这个做准备
    if(path.empty())
    {
        return;
    }//这个函数的作用就只是，用于后续排序，只排序这次遍历，新加入的文件
    const std::size_t first_new_file = files.size();
    try
    {
        const std::filesystem::path root(path);
        if (!std::filesystem::is_directory(root))
        {
            return;
        }
        //指定搜索文件的条件，跳过没有权限访问的
        const auto options = std::filesystem::directory_options::skip_permission_denied;
        for(const std::filesystem::directory_entry& entry : std::filesystem::recursive_directory_iterator(root,options))
        {//搜索当前目录下的递归的所有文件，并按后缀筛选
            std::error_code error;
            if (!entry.is_regular_file(error) || error)
            {
                continue;
            }

            std::string file_name = entry.path().lexically_normal().string();
            if (suffix.empty() || file_name.ends_with(suffix))
            {
                files.push_back(std::move(file_name));
            }
        }   
    }
    catch (const std::filesystem::filesystem_error&)
    {}

    std::sort(files.begin() + static_cast<std::ptrdiff_t>(first_new_file),files.end());
}

}// namespace pans