cmake_minimum_required(VERSION 3.10)
if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
project(tap C)

# Homebrew GCC uses its own fixed macOS headers; CMake's SDK sysroot mixes in
# incompatible CommandLineTools headers and breaks standard includes.
if(APPLE AND CMAKE_C_COMPILER_ID STREQUAL "GNU")
    set(CMAKE_OSX_SYSROOT "" CACHE PATH "macOS SDK sysroot" FORCE)
endif()

# 源码是 UTF-8（含中文）。MSVC 默认按系统代码页（如 936）读取源文件，会把中文字符的
# 尾字节与紧随其后的转义反斜杠并成一个双字节字符，既破坏字符串字面量又吞掉 \n。
# /utf-8 等价于 /source-charset:utf-8 /execution-charset:utf-8。
if(MSVC)
    add_compile_options(/utf-8)
endif()

# MinGW-w64 的 _WIN32_WINNT 默认值随版本变化；显式定到 Vista+，保证
# GetTickCount64 / CreateSymbolicLinkA 等声明可见（src/run.c、runtime.c 用到）。
if(MINGW)
    add_definitions(-D_WIN32_WINNT=0x0601)
endif()

# 设置编译器
# set(CMAKE_C_COMPILER "clang")
# set(CMAKE_CXX_COMPILER "clang++")
message(STATUS "C_COMPILER: ${CMAKE_C_COMPILER}")
# message(STATUS "CXX_COMPILER: ${CMAKE_CXX_COMPILER}")

# 设置项目选项
option(BUILD_TESTS "Build tests" ON)
option(BUILD_EXAMPLES "Build examples" ON)
option(BUILD_SHARED_LIBS "Build shared libraries" OFF)
# 静态链接 LLVM：不依赖 libLLVM.so / libLLVM.dylib，改用组件静态库。
# 注意 macOS 上做不到「全静态」——libSystem 只有动态库，Apple 不支持静态链接系统库。
# 这个开关只保证 tap 不再依赖 LLVM 的动态库，二进制会明显变大。
option(TAP_STATIC_LLVM "Link LLVM statically (component archives) instead of libLLVM" OFF)

# Build both Runtime forms: native executables use the archive and lli loads the shared library.
add_library(tap_runtime STATIC runtime/src/runtime.c runtime/src/process.c)
target_include_directories(tap_runtime PUBLIC runtime/include PRIVATE runtime/src)
set_target_properties(tap_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(MSVC)
    set_property(TARGET tap_runtime PROPERTY MSVC_RUNTIME_LIBRARY
        "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_library(tap_runtime_shared SHARED runtime/src/runtime.c runtime/src/process.c)
target_include_directories(tap_runtime_shared PUBLIC runtime/include PRIVATE runtime/src)
target_compile_definitions(tap_runtime_shared PRIVATE TAP_RUNTIME_SHARED=1)
set_target_properties(tap_runtime_shared PROPERTIES
    OUTPUT_NAME tap_runtime
    ARCHIVE_OUTPUT_NAME tap_runtime_shared
)

# Windows 的 winsock 符号（WSAStartup / socket / closesocket 等）在 ws2_32 里。
# 静态库把依赖传给最终链接方（编译器 run 模式调用的 clang-cl 也会显式带上 ws2_32.lib），
# 共享库（lli 加载）自己链进去。
if(WIN32)
    target_link_libraries(tap_runtime PUBLIC ws2_32)
    target_link_libraries(tap_runtime_shared PRIVATE ws2_32)
endif()

# 设置C++标准
# set(CMAKE_CXX_STANDARD 17)
# set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 添加可执行文件
add_executable(get_version src/scripts/get_version.c)

add_executable(tap
    src/main.c
    src/helpers.c
    src/ast.c
    src/types.c
    src/parser.c
    src/module.c
	src/names.c
    src/generics.c
    src/sema.c
    src/borrow.c
    src/tagged.c
    src/prelude.c
    src/lexer.c
    src/token.c
    src/codegen.c
    src/codegen_debug.c
    src/codegen_expr.c
    src/codegen_infer.c
    src/codegen_ownership.c
    src/codegen_validate.c
    src/format.c
    src/string_methods.c
    src/run.c
    src/run_link.c
    src/run_support.c
    src/version.c
    src/lsp_dump.c
)
set_target_properties(tap PROPERTIES LINKER_LANGUAGE C)
add_dependencies(tap tap_runtime tap_runtime_shared)

set(TAP_LLVM_C_ROOT "" CACHE PATH
    "Root of a native Windows LLVM package containing LLVM-C.lib and LLVM-C.dll")

if(MSVC AND TAP_LLVM_C_ROOT)
    set(LLVM_INCLUDE_DIRS "${TAP_LLVM_C_ROOT}/include")
    set(LLVM_LIBRARY_DIRS "${TAP_LLVM_C_ROOT}/lib")
    set(LLVM_C_IMPORT_LIBRARY "${TAP_LLVM_C_ROOT}/lib/LLVM-C.lib")
    set(LLVM_C_RUNTIME "${TAP_LLVM_C_ROOT}/bin/LLVM-C.dll")

    foreach(required_file
            "${LLVM_INCLUDE_DIRS}/llvm-c/Core.h"
            "${LLVM_INCLUDE_DIRS}/llvm/Config/llvm-config.h"
            "${LLVM_INCLUDE_DIRS}/llvm/Config/Targets.def"
            "${LLVM_INCLUDE_DIRS}/llvm/Config/AsmPrinters.def"
            "${LLVM_INCLUDE_DIRS}/llvm/Config/AsmParsers.def"
            "${LLVM_INCLUDE_DIRS}/llvm/Config/Disassemblers.def"
            "${LLVM_C_IMPORT_LIBRARY}"
            "${LLVM_C_RUNTIME}")
        if(NOT EXISTS "${required_file}")
            message(FATAL_ERROR "Native LLVM C API file not found: ${required_file}")
        endif()
    endforeach()

    add_library(tap_llvm_c SHARED IMPORTED)
    set_target_properties(tap_llvm_c PROPERTIES
        IMPORTED_IMPLIB "${LLVM_C_IMPORT_LIBRARY}"
        IMPORTED_LOCATION "${LLVM_C_RUNTIME}"
        INTERFACE_INCLUDE_DIRECTORIES "${LLVM_INCLUDE_DIRS}"
    )
    set(llvm_libs tap_llvm_c)
    set(LLVM_DEFINITIONS "")
    message(STATUS "Using native LLVM C API from: ${TAP_LLVM_C_ROOT}")
else()
    # 查找LLVM 限制版本大于21
    find_package(LLVM REQUIRED CONFIG)
    if(LLVM_PACKAGE_VERSION VERSION_LESS "21")
        message(FATAL_ERROR "LLVM version must be greater than 21")
    endif()
    message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
    message(STATUS "Using LLVMConfig.cmake in: ${LLVM_DIR}")

    # The official Windows developer archive exposes the C API through LLVM-C.
    # Unix packages in CI provide the traditional monolithic LLVM library.
    if(MSVC AND TARGET LLVM-C)
        set(llvm_libs LLVM-C)
    elseif(TAP_STATIC_LLVM)
        # 用组件静态库代替 libLLVM。
        #
        # 不能用 llvm_map_components_to_libnames(... all)：`all` 依赖全局属性
        # LLVM_COMPONENT_LIBS，那是 LLVM 自己构建时才有，外部项目里展开成空 ——
        # 结果一个库都不链，链接期全部符号 undefined（实测就是这个症状）。
        #
        # llvm-config --link-static 给出准确的组件列表**和依赖顺序**，静态链接
        # 对顺序敏感，这一点很重要。tap 调了 LLVMInitializeAllTargets()，需要
        # 所有后端，所以传 `all`。
        set(LLVM_LINK_LLVM_DYLIB OFF)
        find_program(TAP_LLVM_CONFIG NAMES llvm-config
                     HINTS "${LLVM_TOOLS_BINARY_DIR}" "${LLVM_LIBRARY_DIRS}/../bin")
        if(NOT TAP_LLVM_CONFIG)
            message(FATAL_ERROR
                "TAP_STATIC_LLVM=ON requires llvm-config (not found)")
        endif()
        execute_process(
            COMMAND "${TAP_LLVM_CONFIG}" --link-static --libs --system-libs all
            OUTPUT_VARIABLE llvm_libs
            OUTPUT_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE llvm_config_result)
        if(NOT llvm_config_result EQUAL 0 OR NOT llvm_libs)
            message(FATAL_ERROR
                "llvm-config --link-static --libs all failed; the LLVM install "
                "probably has no component archives")
        endif()
        separate_arguments(llvm_libs UNIX_COMMAND "${llvm_libs}")
        # LLVM 的组件静态库是 C++ 写的，而 tap 是纯 C 项目（链接驱动是 cc），
        # 不会自动带上 C++ 运行库 —— 缺了就是满屏 std::__1:: 符号 undefined。
        if(APPLE)
            list(APPEND llvm_libs c++)
        else()
            list(APPEND llvm_libs stdc++)
        endif()
        # --system-libs 带出的 z3 / zstd：
        #   z3    —— Homebrew 只提供 dylib，且 tap 不用 SMT 求解器，去掉。
        #   zstd  —— 有 libzstd.a，静态链进去，避免 Homebrew 的动态依赖。
        # 目标是让最终二进制只依赖系统库（libSystem / libz / libxml2 / libc++）。
        list(FILTER llvm_libs EXCLUDE REGEX "z3|zstd")
        if(EXISTS "/opt/homebrew/opt/zstd/lib/libzstd.a")
            list(APPEND llvm_libs "/opt/homebrew/opt/zstd/lib/libzstd.a")
        else()
            list(APPEND llvm_libs zstd)
        endif()
        # libz / libxml2 / libc++ 去不掉（见 docs/linking.md）：
        # macOS 不提供它们的静态库，LLVM 的组件静态库也确实引用。
        # 但三者都在 /usr/lib，是系统自带，不构成部署负担。
        # llvm-config 输出的是 -lLLVMxxx 形式，需要显式的库搜索路径。
        target_link_directories(tap PRIVATE ${LLVM_LIBRARY_DIRS})
        # --system-libs 里的 zstd / libxml2 由 Homebrew 装在 <prefix>/lib，
        # 不在 LLVM 自己的 lib 目录下，得单独补上，否则报 library 'zstd' not found。
        if(APPLE AND EXISTS "/opt/homebrew/lib")
            target_link_directories(tap PRIVATE "/opt/homebrew/lib")
        endif()
        message(STATUS "TAP_STATIC_LLVM=ON: linking LLVM component archives")
    else()
        set(llvm_libs LLVM)
    endif()
endif()

message(STATUS "LLVM Include Dir: ${LLVM_INCLUDE_DIRS}")
message(STATUS "LLVM Library Dir: ${LLVM_LIBRARY_DIRS}")
message(STATUS "LLVM Definitions: ${LLVM_DEFINITIONS}")

include_directories(${LLVM_INCLUDE_DIRS})
add_definitions(${LLVM_DEFINITIONS})

# 生成版本文件
add_custom_command(
    OUTPUT ${CMAKE_SOURCE_DIR}/src/version.h
    COMMAND $<TARGET_FILE:get_version>
            ${CMAKE_SOURCE_DIR}/src/version.h.ini
            ${CMAKE_SOURCE_DIR}/src/version.h
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    DEPENDS get_version ${CMAKE_SOURCE_DIR}/src/version.h.ini
    COMMENT "Generating version.h file using get_version"
)
add_custom_target(generate_version DEPENDS ${CMAKE_SOURCE_DIR}/src/version.h)

# 确保版本文件在构建前生成
add_dependencies(tap generate_version)

# 链接LLVM库
if(WIN32)
    target_link_libraries(tap ${llvm_libs})
    if(MSVC)
        target_compile_definitions(tap PRIVATE strdup=_strdup)
    endif()
else()
    target_link_libraries(tap ${llvm_libs} m)
endif()

if(MSVC AND TAP_LLVM_C_ROOT)
    add_custom_command(TARGET tap POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${LLVM_C_RUNTIME}" "$<TARGET_FILE_DIR:tap>"
    )
endif()

if(BUILD_TESTS)
    enable_testing()
    add_test(
        NAME language-tests
        COMMAND sh ${CMAKE_SOURCE_DIR}/tests/run-tests.sh $<TARGET_FILE:tap>
    )
    set_tests_properties(language-tests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    # 命令行本身的行为（check 不产出文件、包模式不建目录、互斥选项）测不到上面那套里。
    add_test(
        NAME cli-smoke-tests
        COMMAND sh ${CMAKE_SOURCE_DIR}/scripts/smoke-cli.sh $<TARGET_FILE:tap>
    )
    set_tests_properties(cli-smoke-tests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
endif()

# 安装目标
install(TARGETS tap DESTINATION bin)
install(TARGETS tap_runtime ARCHIVE DESTINATION lib)
install(TARGETS tap_runtime_shared
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)
install(DIRECTORY runtime/include/ DESTINATION include/tap)
install(DIRECTORY std/ DESTINATION share/tap/std FILES_MATCHING PATTERN "*.tp")
