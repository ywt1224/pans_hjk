#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <dbghelp.h>

#else
#include <cxxabi.h>
#include <elfutils/libdwfl.h>
#include <execinfo.h>
#include <unistd.h>
#endif

#include <pans/utils/system_utils.h>

namespace pans {

std::chrono::steady_clock::duration GetElapsedTime() noexcept
{
    static const auto START_TIME = std::chrono::steady_clock::now();
    return std::chrono::steady_clock::now() - START_TIME;
}

u64 GetFiberId() noexcept
{
    return 0;
}

/**
 * 这里把具体的实现逻辑放在了匿名空间里，
 * 只能在本文件中可见，也就是只能给后面在 namespace pans
 * 当中使用，这样外部就看不到具体实现，只能由本文件提供给外部的GetBacktrace去使用
 * 感觉就像是类的私有那个关键字一样
 * 
 * 应该就是为了避免污染全局的 pans 命名空间吧
 * 
 * 这两个平台的获取调用堆栈的实现可以总结一下吧
 * 反正流程都是固定死的，也没变化
 * 
 */
namespace {//为什么要放在匿名空间里呢？

#if defined(_WIN32)// windows平台下获取调用堆栈的逻辑

std::mutex& GetDbgHelpMutex()
{
    static std::mutex mutex;
    return mutex;
}

class DbgHelpContext final
{//这个的作用是什么？貌似就是为了给 m_process 这个 HANDLE 进行一个统一管理
public:
    DbgHelpContext()
        : m_process(GetCurrentProcess())
    {// 所以主要就还是为了给 m_process 这个 HANDLE 进行初始化
        SymSetOptions(SymGetOptions() | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
        m_initialized = SymInitialize(m_process, nullptr, TRUE) == TRUE;
    }

    ~DbgHelpContext()
    {
        if(m_initialized)
        {
            SymCleanup(m_process);
        }
    }

    DbgHelpContext(const DbgHelpContext&) = delete;
    DbgHelpContext& operator=(const DbgHelpContext&) = delete;

    [[nodiscard]] HANDLE process() const noexcept
    {
        return m_process;
    }

    [[nodiscard]] bool initialized() const noexcept
    {
        return m_initialized;
    }

private:
    HANDLE m_process; // 搞了一个HANDLE，这个是干嘛的们可以接受什么？
    bool m_initialized{false}; // 这个标志着初始化了啥？    
};

DbgHelpContext& GetDbgHelpContext()
{// 单例模式，这也正常 m_process 就是代表这个进程的嘛，肯定是只能有一个
    static DbgHelpContext context;
    return context;
}

/**
 * 从函数参数，就大致可以看出来，
 * 输出参数是 stream 这个 ostringstream；
 * 然后就是根据DbgHelpContext 和 void* frame去处理了
 * 
 */
void WriteWindowsFrame(std::ostringstream& stream, const DbgHelpContext& context, void* frame, bool is_return_address)
{   //先做一个类型转换这是为了啥，为什么内部还有先转成uintptr_t 才能转呢？
    auto address = static_cast<DWORD64>(reinterpret_cast<std::uintptr_t>(frame));
    if(is_return_address && address > 0)
    {//但是怎么需要两个参数同时满足呢，如果第一个条件不成立，那我就不自减，这个逻辑貌似不太对
        --address;//这个貌似是因为 frame 指针总是指向下一个
    }

    bool symbol_found = false; 
    if(context.initialized())
    {//这里的逻辑貌似就是 通过 symbol_found 这个变量标识是否转成功吧
        SYMBOL_INFO_PACKAGE symbol_package{};
        symbol_package.si.SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol_package.si.MaxNameLen = MAX_SYM_NAME;
        
        DWORD64 displacement = 0;//这个函数应该就是通过地址转成函数调用名字
        if(SymFromAddr(context.process(), address, &displacement, &symbol_package.si) == TRUE)
        {//那这个逻辑是会把所有的地址都转化吗，还是说由调用这个WriteWindowsFrame的一方去循环遍历呢？
            stream << symbol_package.si.Name;
            if(displacement != 0)
            {
                stream << "+0x" << std::hex << displacement << std::dec;
            }
            symbol_found = true;
        }
    }
    if(!symbol_found)
    {// 没找到就输出地址保底吗？
        stream << "0x" << std::hex << address << std::dec;
    }

    if(context.initialized())
    {
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD displacement = 0;
        if(SymGetLineFromAddr64(context.process(), address, &displacement, &line) == TRUE && line.FileName != nullptr)
        {
            stream << " at " << line.FileName << ':' << line.LineNumber;
        }
    }
}

#else// 这个就是 Linux 平台下的实现逻辑了
// 自定义两个删除器，为啥呢是为了利用智能指针的RAII机制吧
struct FreeDeleter final
{
    void operator()(void* ptr) const noexcept
    {
        std::free(ptr);
    }
};

struct DwflDeleter final
{
    void operator()(Dwfl* dwfl) const noexcept
    {
        dwfl_end(dwfl);
    }
};

const Dwfl_Callbacks DWFL_CALLBACKS{
    dwfl_linux_proc_find_elf,
    dwfl_standard_find_debuginfo,
    nullptr,
    nullptr,
};

class SourceLocationParser final
{//为什么这里要把这个解析函数和对应成员变量集合成一个类呢？
public:// 这也是某种设计模式或者原则吗
    SourceLocationParser()
        : m_dwfl(dwfl_begin(&DWFL_CALLBACKS))
    {// 貌似就是初始化 Dwfl 这个东西
        if(!m_dwfl || dwfl_linux_proc_report(m_dwfl.get(), getpid()) || dwfl_report_end(m_dwfl.get(), nullptr, nullptr))
        {
            m_dwfl.reset();
        }
    }

    [[nodiscard]] std::string parse(void* frame, bool is_return_address) const
    {
        if(!m_dwfl)
        {
            return {};
        } //这个和之前一样的也要把 调用栈地址进行转换
        auto address = static_cast<Dwarf_Addr>(reinterpret_cast<std::uintptr_t>(frame)); 
        if(is_return_address && address > 0)
        {// is_return_address 这个符号是标记 传入的参数是不是下一个地址的意思吗
            --address;
        }

        Dwfl_Line* line = dwfl_getsrc(m_dwfl.get(), address);
        if(line == nullptr)
        {
            return {};
        }

        int line_number = 0;//直接就得到文件名和行号，那应该就是一次只能处理一个调用栈地址了
        const char* file_name = dwfl_lineinfo(line, nullptr, &line_number, nullptr, nullptr, nullptr);
        if(file_name == nullptr || line_number <= 0)
        {
            return {};
        }
        return std::string(file_name) + ':' + std::to_string(line_number);
    
    }
private:
    std::unique_ptr<Dwfl, DwflDeleter> m_dwfl;   
};

// 模块名(符号名+偏移)[地址]  //直接就是返回符号名的解析函数
std::string DemangleBacktraceSymbol(const char* symbol)
{// 这个应该是为了解析传入字符串，然后到对应想要的字段
    const std::string_view text(symbol == nullptr ? "" : symbol);
    const auto name_begin = text.find('(');
    if(name_begin == std::string_view::npos)
    {
        return std::string(text);
    }
    // 没找到+号，那就说明没有偏移，直接找右括号
    const auto mangled_begin = name_begin + 1;
    auto name_end = text.find('+', mangled_begin);
    if(name_end == std::string_view::npos)
    {
        name_end = text.find(')', mangled_begin);
    }//事实上这里还要加那种逻辑判断，只有左括号没有右括号那种的非法字符串

    if(name_end == std::string_view::npos || name_end == mangled_begin)
    {// 只有模块名，没有括号里的内容，就直接返回
        return std::string(text);
    }
    //这个解析出来的是符号名，那就是直接返回了
    const std::string mangled_name(text.substr(mangled_begin, name_end - mangled_begin));
    int status = 0;
    std::unique_ptr<char, FreeDeleter> demangled_name(abi::__cxa_demangle(mangled_name.c_str(), nullptr, nullptr, &status));
    if(status == 0 && demangled_name)
    {
        return demangled_name.get();
    }
    // C 函数名不需要 demangle
    return mangled_name;
}

#endif

}//namespace 
/**
 * 实现具体的函数调用堆栈的框架
 * 不同平台具体获取操作的实现，已经在上面给出来
 * 所以这里就是给需要的前置，
 * 然后循环去处理函数调用栈地址的转换
 * 
 */
std::string GetBacktrace(int size, int skip, const std::string& prefix)
{
    if(size <= 0)
    {
        return {};
    }

#if defined(_WIN32)
    const int capture_size = std::min(size, static_cast<int>(std::numeric_limits<USHORT>::max()));
    std::vector<void*> frames(static_cast<std::size_t>(capture_size));
    const int frame_count = static_cast<int>(CaptureStackBackTrace(0, static_cast<DWORD>(frames.size()), frames.data(), nullptr));
    if(frame_count <= 0)//获取调用堆栈地址 vector
    {
        return {};
    }

    //你看果然是循环调用
    std::ostringstream stream;
    const int first_frame = std::clamp(skip, 0, frame_count);
    std::lock_guard<std::mutex> lock(GetDbgHelpMutex());
    const DbgHelpContext& context = GetDbgHelpContext();
    for(int i = first_frame; i < frame_count; ++i)
    {
        stream << prefix << "#" << i - first_frame << " ";
        WriteWindowsFrame(stream, context, frames[i], i > 0);
        stream << '\n';
    }
    return stream.str();
#else
    //这里的处理逻辑就是，先获取调用函数栈地址vector，
    //然后解析符号名，再加上文件和行号？符号名是啥，为什么在这里要放进去捏
    std::vector<void*> frames(static_cast<std::size_t>(size));
    const int frame_count = ::backtrace(frames.data(), size);
    if(frame_count <= 0)
    {
        return {};
    }
    
    std::unique_ptr<char*, FreeDeleter> symbols(::backtrace_symbols(frames.data(), frame_count));
    if(!symbols)
    {
        return {};
    }

    std::ostringstream stream;
    const SourceLocationParser source_location_parser;
    const int first_frame = std::clamp(skip, 0, frame_count);
    for(int i = first_frame; i < frame_count; ++i)
    {
        stream << prefix << "#" << i - first_frame << " " << DemangleBacktraceSymbol(symbols.get()[i]);
        const std::string source_location = source_location_parser.parse(frames[i], i > 0);
        if(!source_location.empty())
        {
            stream << " at " << source_location;
        }
        stream << '\n';
    }
    return stream.str();
#endif
}

}// namespace pans


