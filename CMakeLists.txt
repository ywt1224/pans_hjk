cmake_minimum_required(VERSION 3.25)#设置cmake要求最小版本

#这几个能看出来是设置对应的编译器位置，事实上去对应的/usr/bin 目录也能看到对应确实有这两个
#TODO 但是后面的那个 CACHE FILEPATH 是干啥的呢
#其它的set是不是也能这么设置
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")#Linux上强制指定编译器
    set(CMAKE_C_COMPILER "/usr/bin/gcc" CACHE FILEPATH "C compiler" FORCE)
    set(CMAKE_CXX_COMPILER "/usr/bin/g++" CACHE FILEPATH "C++ compiler" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON) #这个是干嘛的呢

#这个include里面的是啥，首先没有补全提示，应该就不是CMAKE内置的吧
project(pans VERSION 0.1.0 LANGUAGES CXX C)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

#这个应该就是设置词条对应的指代含义？以及默认选项？
option(PANS_BUILD_EXAMPLES "Build examples" ON)
option(PANS_BUILD_TESTS    "Build tests"    ON)
option(PANS_BUILD_TOOLS    "Build tools"    ON)

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Choose the type of build." FORCE)
endif()
set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
message(STATUS "Build Type: ${CMAKE_BUILD_TYPE}")

cmake_host_system_information(RESULT CPU_NUMS QUERY NUMBER_OF_LOGICAL_CORES)
message(STATUS "CPU NUMS on current server is: ${CPU_NUMS}")
math(EXPR JOBS "${CPU_NUMS} + ${CPU_NUMS} / 2")
set(CMAKE_BUILD_PARALLEL_LEVEL ${JOBS} CACHE STRING "并行编译线程数")
message(STATUS "Compiler default work jobs: ${CMAKE_BUILD_PARALLEL_LEVEL}")

include(cmake/pansOptions.cmake)
include(cmake/pansDependencies.cmake)#加入子模块的编译以及输出文件相对路径的解决办法
include(cmake/functions.cmake)

# 触发cmake/boost-context下的编译方式
add_subdirectory(cmake/boost-context)

#触发pans目录下的 CMakeLists.txt 的编译方式
add_subdirectory(pans)
if(PANS_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
if(PANS_BUILD_TOOLS)
    add_subdirectory(tools)
endif()

#生成安装包配置文件，这一整块就是让别的项目能用 find_package(pans CONFIG) 找到 pans。
set(PANS_INSTALL_CMAKEDIR "${CMAKE_INSTALL_LIBDIR}/cmake/pans")

configure_package_config_file(
    cmake/pansConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/pansConfig.cmake"
    INSTALL_DESTINATION "${PANS_INSTALL_CMAKEDIR}"
)

write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/pansConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion
)

install(
    FILES
        "${CMAKE_CURRENT_BINARY_DIR}/pansConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/pansConfigVersion.cmake"
    DESTINATION "${PANS_INSTALL_CMAKEDIR}"
)

install(
    EXPORT pansTargets
    FILE pansTargets.cmake
    NAMESPACE pans::
    DESTINATION "${PANS_INSTALL_CMAKEDIR}"
)