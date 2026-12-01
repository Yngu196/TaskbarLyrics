# CMake 3.21 是下限：CMakePresets.json 使用 schema "version": 3，
# 该 schema 自 CMake 3.21 起才受支持（3.20 只支持到 version 2）。
# 保持与 CMakePresets.json / README / check_build_env.ps1 同一数值。
cmake_minimum_required(VERSION 3.21)

project(MoeKoeTaskbarLyrics
    VERSION 1.0.10
    DESCRIPTION "MoeKoeMusic Windows Taskbar Lyrics Plugin"
    LANGUAGES CXX)

# ⚠️ 注意：不使用 vcpkg 的 CMAKE_TOOLCHAIN_FILE
# 使用 vcpkg 工具链会导致 MSVC 工具集不匹配（14.44 vs 14.42）的链接错误
# 因此直接指定 vcpkg 安装目录下的头文件和库文件路径

# ---- 目标架构检测（支持 x64 / ARM64 双架构构建） ----
# 架构差异只在构建阶段体现，C++ 源码层保持架构无关。
# 识别优先级：
#   1. VS 多配置生成器 -> CMAKE_GENERATOR_PLATFORM（x64 / ARM64）
#   2. 其他生成器（如 Ninja）-> CMAKE_SYSTEM_PROCESSOR（主机架构推断）
if(DEFINED CMAKE_GENERATOR_PLATFORM AND NOT CMAKE_GENERATOR_PLATFORM STREQUAL "")
    set(TARGET_ARCH "${CMAKE_GENERATOR_PLATFORM}")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
    set(TARGET_ARCH "ARM64")
else()
    set(TARGET_ARCH "x64")
endif()

# 归一化架构名，并推导 vcpkg triplet 与 MSVC 运行时架构目录名
string(TOLOWER "${TARGET_ARCH}" _arch_lower)
if(_arch_lower MATCHES "arm64|aarch64")
    set(TARGET_ARCH "arm64")
    set(VCPKG_TRIPLET "arm64-windows")
    set(MSVC_RUNTIME_ARCH "arm64")
elseif(_arch_lower MATCHES "x64|amd64")
    set(TARGET_ARCH "x64")
    set(VCPKG_TRIPLET "x64-windows")
    set(MSVC_RUNTIME_ARCH "x64")
else()
    message(FATAL_ERROR
        "Unsupported target architecture: ${TARGET_ARCH}\n"
        "MoeKoeTaskbarLyrics supports only x64 and ARM64.")
endif()

message(STATUS "Target architecture: ${TARGET_ARCH} (vcpkg triplet: ${VCPKG_TRIPLET})")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 启用 Windows 10/11 SDK
if(MSVC)
    add_compile_options(/W4 /permissive- /utf-8 /EHsc)
    # /await /winrt 已移至主目标 target_compile_options，避免 FetchContent 引入的
    # Catch2 等子项目继承已废弃的 /await 标志（MSVC 14.51+ 会报 C2338 static_assert）
    add_compile_definitions(_WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX UNICODE _UNICODE)
    set(CMAKE_WIN32_EXECUTABLE ON)
endif()

# 查找依赖
find_package(Threads REQUIRED)

# ---- 手动配置 vcpkg 安装的第三方库（绕过 vcpkg 工具链） ----
# 统一解析契约（与 build.cmd / bootstrap.ps1 / check_build_env.ps1 同序）：
#   1. 显式覆盖：VCPKG_INSTALLED_DIR 环境变量或 cmake -DVCPKG_INSTALLED_DIR=<path>
#   2. .vcpkgroot：bootstrap.ps1 写下的 vcpkg 根，必须优先于机器级环境变量，
#      否则 bootstrap 装进 A、构建却从环境变量指向的 B 取库。
#   3. VCPKG_INSTALLATION_ROOT / VCPKG_ROOT（兼容旧环境，逐个尝试完整树）
#   4. D:/vcpkg、C:/vcpkg（最后兜底）
# 所有分支解析的都是同一个量：<root>/installed/<VCPKG_TRIPLET>。
if(NOT DEFINED VCPKG_INSTALLED_DIR OR VCPKG_INSTALLED_DIR STREQUAL "")
    # 1. 显式覆盖：与其余链一样要求目标树完整，避免空目录把 configure 钉死。
    if(DEFINED ENV{VCPKG_INSTALLED_DIR} AND NOT "$ENV{VCPKG_INSTALLED_DIR}" STREQUAL "")
        set(_VCPKG_OVERRIDE "$ENV{VCPKG_INSTALLED_DIR}")
        if(EXISTS "${_VCPKG_OVERRIDE}/include" AND EXISTS "${_VCPKG_OVERRIDE}/lib")
            set(VCPKG_INSTALLED_DIR "${_VCPKG_OVERRIDE}")
        endif()
    endif()

    # 2. bootstrap.ps1 写下的 pin：命令行走 build.cmd，IDE 走这里，共用同一份记录。
    if(NOT DEFINED VCPKG_INSTALLED_DIR AND EXISTS "${CMAKE_SOURCE_DIR}/.vcpkgroot")
        file(STRINGS "${CMAKE_SOURCE_DIR}/.vcpkgroot" _VCPKG_PINNED_ROOT LIMIT_COUNT 1)
        string(STRIP "${_VCPKG_PINNED_ROOT}" _VCPKG_PINNED_ROOT)
        if(EXISTS "${_VCPKG_PINNED_ROOT}/installed/${VCPKG_TRIPLET}/include" AND EXISTS "${_VCPKG_PINNED_ROOT}/installed/${VCPKG_TRIPLET}/lib")
            set(VCPKG_INSTALLED_DIR "${_VCPKG_PINNED_ROOT}/installed/${VCPKG_TRIPLET}")
        endif()
    endif()

    # 3. 兼容旧环境：逐个候选尝试，不能因某个变量已定义但树不完整就跳过后面的候选。
    if(NOT DEFINED VCPKG_INSTALLED_DIR)
        foreach(_VCPKG_BASE "$ENV{VCPKG_INSTALLATION_ROOT}" "$ENV{VCPKG_ROOT}")
            if(_VCPKG_BASE STREQUAL "")
                continue()
            endif()
            if(EXISTS "${_VCPKG_BASE}/installed/${VCPKG_TRIPLET}/include" AND EXISTS "${_VCPKG_BASE}/installed/${VCPKG_TRIPLET}/lib")
                set(VCPKG_INSTALLED_DIR "${_VCPKG_BASE}/installed/${VCPKG_TRIPLET}")
                break()
            endif()
        endforeach()
    endif()

    # 4. 硬编码路径作为最后 fallback（非标准环境需自行配置环境变量）
    if(NOT DEFINED VCPKG_INSTALLED_DIR)
        foreach(_CANDIDATE
                "D:/vcpkg/installed/${VCPKG_TRIPLET}"
                "C:/vcpkg/installed/${VCPKG_TRIPLET}")
            if(EXISTS "${_CANDIDATE}/include" AND EXISTS "${_CANDIDATE}/lib")
                set(VCPKG_INSTALLED_DIR "${_CANDIDATE}")
                break()
            endif()
        endforeach()
    endif()
endif()

# ---- ARM64/x64 triplet 严格绑定校验（核心红线） ----
# 所有第三方 native 库（zlib / mbedtls / kissfft / ixwebsocket）必须来自与目标架构一致的同一 triplet（x64-windows / arm64-windows）。
# 禁止跨 triplet（含 -142 等历史变体）fallback 混用，否则 ARM64 构建可能在链接期混入 x64 库，产生难以诊断的架构错误。
# 校验规则：VCPKG_INSTALLED_DIR 的最后一个路径组件必须等于目标 VCPKG_TRIPLET。
if(NOT DEFINED VCPKG_INSTALLED_DIR OR VCPKG_INSTALLED_DIR STREQUAL "" OR NOT EXISTS "${VCPKG_INSTALLED_DIR}")
    message(FATAL_ERROR
        "VCPKG_INSTALLED_DIR does not exist: ${VCPKG_INSTALLED_DIR}\n"
        "Please install the '${VCPKG_TRIPLET}' triplet or set it via one of:\n"
        "  cmake -DVCPKG_INSTALLED_DIR=<path>\n"
        "  set VCPKG_INSTALLED_DIR=<path>        (environment variable)\n"
        "  set VCPKG_INSTALLATION_ROOT=<root>    (environment variable)\n"
        "  set VCPKG_ROOT=<root>                 (environment variable)")
endif()

cmake_path(GET VCPKG_INSTALLED_DIR FILENAME _vcpkg_dir_triplet)
if(NOT _vcpkg_dir_triplet STREQUAL VCPKG_TRIPLET)
    message(FATAL_ERROR
        "VCPKG_INSTALLED_DIR (${VCPKG_INSTALLED_DIR}) resolves to triplet "
        "'${_vcpkg_dir_triplet}', but target triplet is '${VCPKG_TRIPLET}'.\n"
        "All third-party native libraries must come from the same target triplet "
        "(${VCPKG_TRIPLET}); cross-triplet fallback (including -142 variants) is "
        "forbidden to guarantee ARM64/x64 correctness.")
endif()

message(STATUS "Using VCPKG_INSTALLED_DIR: ${VCPKG_INSTALLED_DIR}")

# 1. ZLIB
find_library(ZLIB_LIBRARY_RELEASE NAMES z zlib PATHS "${VCPKG_INSTALLED_DIR}/lib" NO_DEFAULT_PATH)
find_path(ZLIB_INCLUDE_DIR zlib.h PATHS "${VCPKG_INSTALLED_DIR}/include" NO_DEFAULT_PATH)
if(ZLIB_LIBRARY_RELEASE AND ZLIB_INCLUDE_DIR)
    add_library(ZLIB::ZLIB STATIC IMPORTED)
    set_target_properties(ZLIB::ZLIB PROPERTIES
        IMPORTED_LOCATION "${ZLIB_LIBRARY_RELEASE}"
        INTERFACE_INCLUDE_DIRECTORIES "${ZLIB_INCLUDE_DIR}")
    message(STATUS "Found ZLIB: ${ZLIB_LIBRARY_RELEASE}")
else()
    message(FATAL_ERROR "ZLIB not found in vcpkg installed directory")
endif()

# 2. mbedtls / mbedx509 / mbedcrypto
find_library(MBEDTLS_LIBRARY mbedtls PATHS "${VCPKG_INSTALLED_DIR}/lib" NO_DEFAULT_PATH)
find_library(MBEDX509_LIBRARY mbedx509 PATHS "${VCPKG_INSTALLED_DIR}/lib" NO_DEFAULT_PATH)
find_library(MBEDCRYPTO_LIBRARY mbedcrypto PATHS "${VCPKG_INSTALLED_DIR}/lib" NO_DEFAULT_PATH)
foreach(lib MBEDTLS MBEDX509 MBEDCRYPTO)
    if(NOT ${lib}_LIBRARY)
        message(FATAL_ERROR "${lib} not found in vcpkg installed directory")
    endif()
endforeach()
message(STATUS "Found mbedtls: ${MBEDTLS_LIBRARY}")
message(STATUS "Found mbedx509: ${MBEDX509_LIBRARY}")
message(STATUS "Found mbedcrypto: ${MBEDCRYPTO_LIBRARY}")

# 3. ixwebsocket —— 使用 add_subdirectory 从源码编译（确保编译器版本一致）
# 从环境变量推导 vcpkg buildtrees 路径
set(_IXWS_VCPKG_ROOTS)
if(DEFINED ENV{VCPKG_ROOT})
    list(APPEND _IXWS_VCPKG_ROOTS "$ENV{VCPKG_ROOT}")
endif()
if(DEFINED ENV{VCPKG_INSTALLATION_ROOT})
    list(APPEND _IXWS_VCPKG_ROOTS "$ENV{VCPKG_INSTALLATION_ROOT}")
endif()
if(DEFINED VCPKG_INSTALLED_DIR)
    cmake_path(GET VCPKG_INSTALLED_DIR PARENT_PATH _ixws_installed_parent)
    cmake_path(GET _ixws_installed_parent PARENT_PATH _ixws_root_derived)
    if(_ixws_root_derived)
        list(APPEND _IXWS_VCPKG_ROOTS "${_ixws_root_derived}")
    endif()
endif()
list(REMOVE_DUPLICATES _IXWS_VCPKG_ROOTS)
set(_IXWS_BUILDTREE_PATHS)
foreach(_root IN LISTS _IXWS_VCPKG_ROOTS)
    list(APPEND _IXWS_BUILDTREE_PATHS "${_root}/buildtrees/ixwebsocket")
endforeach()

set(IXWEBSOCKET_SOURCE_DIR "" CACHE PATH "ixwebsocket source directory (optional, for source build)")
if(NOT IXWEBSOCKET_SOURCE_DIR)
    # 注意：third_party/ixwebsocket 的目录布局为 ixwebsocket/IXWebSocket.h（无 src/ 前缀），
    # vcpkg buildtrees 的布局为 src/ixwebsocket/IXWebSocket.h。
    # 直接用 EXISTS 检查路径，避免 find_path 对含子目录的 NAMES 处理不一致。
    set(_IXWS_THIRDPARTY "${CMAKE_SOURCE_DIR}/third_party/ixwebsocket")
    if(EXISTS "${_IXWS_THIRDPARTY}/ixwebsocket/IXWebSocket.h" AND EXISTS "${_IXWS_THIRDPARTY}/CMakeLists.txt")
        set(IXWEBSOCKET_SOURCE_DIR "${_IXWS_THIRDPARTY}" CACHE PATH "ixwebsocket source directory" FORCE)
    else()
        foreach(_root IN LISTS _IXWS_VCPKG_ROOTS)
            set(_candidate "${_root}/buildtrees/ixwebsocket/src")
            if(EXISTS "${_candidate}/ixwebsocket/IXWebSocket.h" AND EXISTS "${_candidate}/CMakeLists.txt")
                set(IXWEBSOCKET_SOURCE_DIR "${_candidate}" CACHE PATH "ixwebsocket source directory" FORCE)
                break()
            endif()
            # buildtrees 下可能直接是 src 子目录外的布局
            set(_candidate "${_root}/buildtrees/ixwebsocket")
            if(EXISTS "${_candidate}/ixwebsocket/IXWebSocket.h" AND EXISTS "${_candidate}/CMakeLists.txt")
                set(IXWEBSOCKET_SOURCE_DIR "${_candidate}" CACHE PATH "ixwebsocket source directory" FORCE)
                break()
            endif()
        endforeach()
    endif()
endif()
if(EXISTS "${IXWEBSOCKET_SOURCE_DIR}/CMakeLists.txt")
    message(STATUS "Building ixwebsocket from source: ${IXWEBSOCKET_SOURCE_DIR}")
    set(IXWEBSOCKET_USE_TLS ON CACHE INTERNAL "")
    set(IXWEBSOCKET_USE_MBED_TLS ON CACHE INTERNAL "")
    set(IXWEBSOCKET_USE_ZLIB ON CACHE INTERNAL "")
    set(IXWEBSOCKET_STATIC ON CACHE INTERNAL "")
    add_subdirectory("${IXWEBSOCKET_SOURCE_DIR}" "third_party/ixwebsocket_build")
else()
    # Fallback: use pre-built lib
    # 严格绑定：ixwebsocket 预编译库只允许来自与目标架构一致的同一 triplet（即 VCPKG_INSTALLED_DIR）
    # 禁止跨 triplet（含 -142 等历史变体）fallback，避免 ARM64 构建混入 x64 库导致 Bad Image / 链接错误
    set(_IXWS_INSTALLED_CANDIDATES "${VCPKG_INSTALLED_DIR}")
    list(REMOVE_DUPLICATES _IXWS_INSTALLED_CANDIDATES)

    if(NOT DEFINED IXWEBSOCKET_BUILD_DIR)
        if(DEFINED ENV{IXWEBSOCKET_BUILD_DIR})
            set(IXWEBSOCKET_BUILD_DIR "$ENV{IXWEBSOCKET_BUILD_DIR}")
        else()
            set(IXWEBSOCKET_BUILD_DIR "${VCPKG_INSTALLED_DIR}")
        endif()
    endif()

    set(IXWEBSOCKET_RELEASE_LIB "${IXWEBSOCKET_BUILD_DIR}/Release/ixwebsocket.lib")
    set(IXWEBSOCKET_DEBUG_LIB "${IXWEBSOCKET_BUILD_DIR}/Debug/ixwebsocket.lib")

    if(EXISTS "${IXWEBSOCKET_RELEASE_LIB}")
        message(STATUS "Using manually built ixwebsocket: ${IXWEBSOCKET_RELEASE_LIB}")
    else()
        find_library(IXWEBSOCKET_LIBRARY ixwebsocket
            PATHS ${_IXWS_INSTALLED_CANDIDATES}
            PATH_SUFFIXES lib
            NO_DEFAULT_PATH)
        set(IXWEBSOCKET_RELEASE_LIB "${IXWEBSOCKET_LIBRARY}")
    endif()

    if(EXISTS "${IXWEBSOCKET_DEBUG_LIB}")
        message(STATUS "Using manually built ixwebsocket Debug: ${IXWEBSOCKET_DEBUG_LIB}")
    else()
        message(STATUS "ixwebsocket Debug library not found - using Release for both configurations")
        set(IXWEBSOCKET_DEBUG_LIB "${IXWEBSOCKET_RELEASE_LIB}")
    endif()

    find_path(IXWEBSOCKET_INCLUDE_DIR ixwebsocket/IXWebSocket.h
        PATHS ${_IXWS_INSTALLED_CANDIDATES}
        PATH_SUFFIXES include
        NO_DEFAULT_PATH)
    if(NOT IXWEBSOCKET_INCLUDE_DIR)
        message(FATAL_ERROR "ixwebsocket include dir not found")
    endif()
    message(STATUS "Found ixwebsocket include: ${IXWEBSOCKET_INCLUDE_DIR}")
    message(STATUS "Found ixwebsocket lib: ${IXWEBSOCKET_RELEASE_LIB}")

    add_library(ixwebsocket::ixwebsocket STATIC IMPORTED)
    set_target_properties(ixwebsocket::ixwebsocket PROPERTIES
        IMPORTED_LOCATION_RELEASE "${IXWEBSOCKET_RELEASE_LIB}"
        IMPORTED_LOCATION_DEBUG "${IXWEBSOCKET_DEBUG_LIB}"
        IMPORTED_LOCATION "${IXWEBSOCKET_RELEASE_LIB}"
        INTERFACE_INCLUDE_DIRECTORIES "${IXWEBSOCKET_INCLUDE_DIR}"
        INTERFACE_COMPILE_DEFINITIONS "IXWEBSOCKET_USE_TLS;IXWEBSOCKET_USE_MBED_TLS;IXWEBSOCKET_USE_ZLIB"
        INTERFACE_LINK_LIBRARIES
            "${MBEDTLS_LIBRARY};${MBEDX509_LIBRARY};${MBEDCRYPTO_LIBRARY};ZLIB::ZLIB;wsock32;ws2_32;shlwapi;Crypt32"
    )
endif()

# 5. kissfft（实数 FFT 库，用于频谱分析）
find_library(KISSFFT_LIBRARY kissfft-float PATHS "${VCPKG_INSTALLED_DIR}/lib" NO_DEFAULT_PATH)
find_path(KISSFFT_INCLUDE_DIR kiss_fft.h PATHS "${VCPKG_INSTALLED_DIR}/include/kissfft" NO_DEFAULT_PATH)
if(KISSFFT_LIBRARY AND KISSFFT_INCLUDE_DIR)
    add_library(kissfft::kissfft STATIC IMPORTED)
    set_target_properties(kissfft::kissfft PROPERTIES
        IMPORTED_LOCATION "${KISSFFT_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${KISSFFT_INCLUDE_DIR}")
    message(STATUS "Found kissfft: ${KISSFFT_LIBRARY}")
else()
    message(FATAL_ERROR "kissfft not found in vcpkg installed directory")
endif()

# 6. nlohmann_json（header-only，用 find_path 直接找头文件）
find_path(NLOHMANN_JSON_INCLUDE_DIR nlohmann/json.hpp
    PATHS "${VCPKG_INSTALLED_DIR}/include" NO_DEFAULT_PATH)
if(NOT NLOHMANN_JSON_INCLUDE_DIR)
    message(FATAL_ERROR "nlohmann_json not found in vcpkg installed directory")
endif()
add_library(nlohmann_json::nlohmann_json INTERFACE IMPORTED)
set_target_properties(nlohmann_json::nlohmann_json PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${NLOHMANN_JSON_INCLUDE_DIR}")
message(STATUS "Found nlohmann_json: ${NLOHMANN_JSON_INCLUDE_DIR}")

# 7. cpp-httplib（header-only，vcpkg port 提供，避免 vendored 单头文件进入本仓库）
find_path(HTTPLIB_INCLUDE_DIR httplib.h
    PATHS "${VCPKG_INSTALLED_DIR}/include" NO_DEFAULT_PATH)
if(NOT HTTPLIB_INCLUDE_DIR)
    message(FATAL_ERROR "httplib not found in vcpkg installed directory (run: vcpkg install cpp-httplib[core])")
endif()
add_library(httplib::httplib INTERFACE IMPORTED)
set_target_properties(httplib::httplib PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${HTTPLIB_INCLUDE_DIR}")
message(STATUS "Found httplib: ${HTTPLIB_INCLUDE_DIR}")

# ──── 源文件（按模块分组） ────

# core/: 应用核心 — 入口、上下文、消息循环、崩溃处理、常量
set(SOURCES
    src/core/main.cpp
    src/core/app_context.cpp
    src/core/crash_handler.cpp
    src/core/message_window.cpp
    src/core/single_instance.cpp
)
set(HEADERS
    src/core/app_context.h
    src/core/crash_handler.h
    src/core/message_window.h
    src/core/constants.h
    src/core/single_instance.h
)

# config/: 配置管理
list(APPEND SOURCES
    src/config/config.cpp
)
list(APPEND HEADERS
    src/config/config.h
)

# util/: 工具 — 日志、环境检查、诊断导出
list(APPEND SOURCES
    src/util/logger.cpp
    src/util/environment_check.cpp
    src/util/compat_mode.cpp
    src/util/diagnostic_exporter.cpp
)
list(APPEND HEADERS
    src/util/logger.h
    src/util/environment_check.h
    src/util/compat_mode.h
    src/util/diagnostic_exporter.h
    src/util/string_utils.h
    src/util/math_utils.h
)

# net/: 网络通信 — WebSocket、HTTP、Native Messaging、API
list(APPEND SOURCES
    src/net/websocket_client.cpp
    src/net/http_server.cpp
    src/net/native_messaging.cpp
)
list(APPEND HEADERS
    src/net/websocket_client.h
    src/net/http_server.h
    src/net/native_messaging.h
)

# lyrics/: 歌词处理 — 数据模型、LRC/KRC 解析
list(APPEND SOURCES
    src/lyrics/lyrics_parser.cpp
    src/lyrics/krc_parser.cpp
)
list(APPEND HEADERS
    src/lyrics/lyrics_data.h
    src/lyrics/lyrics_parser.h
    src/lyrics/krc_parser.h
)

# render/: 渲染引擎 — D2D/DWrite 管线、特效、频谱采集
list(APPEND SOURCES
    src/render/renderer.cpp
    src/render/composition_surface.cpp
    src/render/lyric_renderer.cpp
    src/render/card_renderer.cpp
    src/render/media_card_renderer.cpp
    src/render/marquee_engine.cpp
    src/render/spring_animation.cpp
    src/render/spectrum_capture.cpp
)
list(APPEND HEADERS
    src/render/renderer.h
    src/render/composition_surface.h
    src/render/renderer_utils.h
    src/render/media_card_layout.h
    src/render/spectrum_capture.h
)

# taskbar/: 任务栏窗口 — 嵌入、定位、全屏检测、Shell 伴侣、多任务栏选择
list(APPEND SOURCES
    src/taskbar/taskbar_window.cpp
    src/taskbar/window_attachment.cpp
    src/taskbar/media_card_window.cpp
    src/taskbar/taskbar_embedder.cpp
    src/taskbar/taskbar_geometry.cpp
    src/taskbar/fullscreen_detector.cpp
    src/taskbar/shell_companion.cpp
    src/taskbar/taskbar_selector.cpp
)
list(APPEND HEADERS
    src/taskbar/taskbar_window.h
    src/taskbar/window_attachment.h
    src/taskbar/media_card_window.h
    src/taskbar/taskbar_embedder.h
    src/taskbar/taskbar_geometry.h
    src/taskbar/fullscreen_detector.h
    src/taskbar/shell_companion.h
    src/taskbar/taskbar_selector.h
)

# ui/: 用户界面 — D2D 设置窗口、托盘图标、颜色选择器
list(APPEND SOURCES
    src/ui/d2d_settings_window.cpp
    src/ui/tray_icon.cpp
    src/ui/tray_commands.cpp
    src/ui/color_picker.cpp
    src/ui/font_picker.cpp
    src/ui/ui_element.cpp
    src/ui/ui_elements.cpp
    src/ui/nav_view.cpp
    src/ui/settings_page.cpp
)
list(APPEND HEADERS
    src/ui/d2d_settings_window.h
    src/ui/color_picker.h
    src/ui/font_picker.h
    src/ui/color_utils.h
    src/ui/ui_element.h
    src/ui/ui_elements.h
    src/ui/nav_view.h
    src/ui/settings_page.h
    src/ui/settings_draw_utils.h
    src/ui/tray_icon.h
    src/ui/tray_commands.h
)

# 资源文件
list(APPEND SOURCES
    src/app_icon.rc
)

# 可执行目标
add_executable(${PROJECT_NAME} WIN32 ${SOURCES} ${HEADERS})

target_include_directories(${PROJECT_NAME} PRIVATE
    src
    ${CMAKE_SOURCE_DIR}/third_party
    ${NLOHMANN_JSON_INCLUDE_DIR}
    ${KISSFFT_INCLUDE_DIR}
    ${HTTPLIB_INCLUDE_DIR}
)

target_compile_options(${PROJECT_NAME} PRIVATE /await /winrt)  # C++/WinRT 支持 (SMTC API)，仅主项目生效
target_compile_definitions(${PROJECT_NAME} PRIVATE KISSFFT_STATIC)

target_link_libraries(${PROJECT_NAME} PRIVATE
    ixwebsocket::ixwebsocket
    nlohmann_json::nlohmann_json
    kissfft::kissfft
    Threads::Threads
    d2d1
    dwrite
    d3d11
    dxgi
    dcomp
    windowscodecs
    gdi32
    shell32
    user32
    comctl32
    advapi32
    ole32
    oleaut32
    comdlg32
    shlwapi
    userenv
    bcrypt
    winhttp          # iTunes Strategy HTTP 请求
    windowsapp        # C++/WinRT 运行时 (SMTC)
    dwmapi            # DWM 圆角窗口 (D2D 设置界面)
    UIAutomationCore   # UI Automation: 获取任务栏子窗口几何信息
)

# 输出到项目根目录下的 moeKoe-taskbar-lyrics/<arch> 子文件夹（单包双架构布局）
# 使用 _DEBUG/_RELEASE 两变量指向同一目录，避免 MSVC 多配置生成器追加 /Debug 子目录
# 布局：moeKoe-taskbar-lyrics/{x64,arm64}/MoeKoeTaskbarLyrics.exe
#       根目录入口 MoeKoeTaskbarLyrics.exe 为架构感知启动器（见下）
set_target_properties(${PROJECT_NAME} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}/moeKoe-taskbar-lyrics/${TARGET_ARCH}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/moeKoe-taskbar-lyrics/${TARGET_ARCH}"
)

# 资源
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/icons/icon.ico)
    target_sources(${PROJECT_NAME} PRIVATE icons/icon.ico)
endif()

# 安装规则
install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin)
install(DIRECTORY icons/ DESTINATION share/MoeKoeTaskbarLyrics OPTIONAL)

# 后构建事件:复制资源到输出目录
# 运行时布局保持 <exeDir>/icons/（tray_icon.cpp 按该路径加载 icon.ico），源文件取自仓库 icons/
if(MSVC)
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/icons)
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                ${CMAKE_CURRENT_SOURCE_DIR}/icons
                $<TARGET_FILE_DIR:${PROJECT_NAME}>/icons
            COMMENT "Copying icons to output icons directory")
    endif()

    # 复制运行时 DLL 到输出目录
    # 1) z.dll（zlib 运行时依赖）
    find_file(ZLIB_RUNTIME_DLL z.dll PATHS "${VCPKG_INSTALLED_DIR}/bin" NO_DEFAULT_PATH)
    if(ZLIB_RUNTIME_DLL)
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${ZLIB_RUNTIME_DLL}"
                $<TARGET_FILE_DIR:${PROJECT_NAME}>/z.dll
            COMMENT "Copying z.dll to output directory")
    endif()

    # 2) kissfft-float.dll（kissfft 运行时依赖）
    # vcpkg classic mode 构建为 DLL，需要复制到输出目录
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<IF:$<CONFIG:Debug>,${VCPKG_INSTALLED_DIR}/debug/bin/kissfft-float.dll,${VCPKG_INSTALLED_DIR}/bin/kissfft-float.dll>
            $<TARGET_FILE_DIR:${PROJECT_NAME}>/kissfft-float.dll
        COMMENT "Copying kissfft-float.dll to output directory")

    # 3) VC++ Redist CRT DLL（msvcp140 / vcruntime140 / vcruntime140_1）
    #    发布包中必须附带，避免用户机器缺失 VC Redist 导致启动失败
    #    从编译器路径向上推导到 VC 根目录（对 x64 / ARM64 目标通用）：
    #      x64   cl.exe: .../VC/Tools/MSVC/<ver>/bin/Hostx64/x64/cl.exe
    #      arm64 cl.exe: .../VC/Tools/MSVC/<ver>/bin/Hostx64/arm64/cl.exe
    #      Redist:  .../VC/Redist/MSVC/<ver>/<arch>/Microsoft.VC143.CRT/*.dll
    cmake_path(GET CMAKE_CXX_COMPILER PARENT_PATH _crt_path)          # .../bin/Hostx64/<arch>
    cmake_path(GET _crt_path PARENT_PATH _crt_path)                   # .../bin/Hostx64
    cmake_path(GET _crt_path PARENT_PATH _crt_path)                   # .../bin
    cmake_path(GET _crt_path PARENT_PATH _msvc_ver_path)              # .../Tools/MSVC/<ver>
    cmake_path(GET _msvc_ver_path FILENAME _msvc_ver)
    cmake_path(GET _msvc_ver_path PARENT_PATH _crt_path)              # .../Tools/MSVC
    cmake_path(GET _crt_path PARENT_PATH _crt_path)                   # .../Tools
    cmake_path(GET _crt_path PARENT_PATH _vc_root)                    # .../VC

    set(_CRT_SRC_DIR "${_vc_root}/Redist/MSVC/${_msvc_ver}/${MSVC_RUNTIME_ARCH}/Microsoft.VC143.CRT")

    if(NOT EXISTS "${_CRT_SRC_DIR}")
        # 备选：某些 VS 版本的 CRT 放在 onecore 子目录下
        set(_CRT_SRC_DIR "${_vc_root}/Redist/MSVC/${_msvc_ver}/onecore/${MSVC_RUNTIME_ARCH}/Microsoft.VC143.CRT")
    endif()

    if(NOT EXISTS "${_CRT_SRC_DIR}")
        message(WARNING "Cannot locate VC++ CRT DLL directory. "
                        "Expected: ${_vc_root}/Redist/MSVC/${_msvc_ver}/${MSVC_RUNTIME_ARCH}/Microsoft.VC143.CRT. "
                        "Please manually copy msvcp140.dll, vcruntime140.dll, vcruntime140_1.dll to output.")
    else()
        message(STATUS "Copying VC++ CRT DLLs from: ${_CRT_SRC_DIR}")
        # 原生 ARM64 不链接 vcruntime140_1.dll；VS 的 arm64 Redist 目录里该文件
        # 实为 x64 二进制，混入会触发 scripts/verify_package.py 架构校验失败。
        # 与 build.yml / release.yml 的 CRT 复制步骤保持同一规则。
        set(_CRT_DLLS msvcp140.dll vcruntime140.dll)
        if(NOT MSVC_RUNTIME_ARCH STREQUAL "arm64")
            list(APPEND _CRT_DLLS vcruntime140_1.dll)
        endif()
        foreach(_CRT_DLL IN LISTS _CRT_DLLS)
            if(EXISTS "${_CRT_SRC_DIR}/${_CRT_DLL}")
                add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "${_CRT_SRC_DIR}/${_CRT_DLL}"
                        $<TARGET_FILE_DIR:${PROJECT_NAME}>/${_CRT_DLL}
                    COMMENT "Copying ${_CRT_DLL} to output directory")
            endif()
        endforeach()
    endif()

endif()

# ──── 双架构启动器（仅 x64 构建） ────
# 固定编译为 x64：x64 程序可在 ARM64 Windows 上经 x64 仿真运行，
# 而 ARM64 程序无法在 x64 上运行，因此启动器必须是 x64。
# 启动器检测系统【原生】架构后，拉起对应架构子目录的真实程序：
#   moeKoe-taskbar-lyrics/x64/MoeKoeTaskbarLyrics.exe   (x64 系统)
#   moeKoe-taskbar-lyrics/arm64/MoeKoeTaskbarLyrics.exe (ARM64 系统)
# 产物输出到插件根目录，作为 MoeKoeMusic native host 的唯一入口。
if(TARGET_ARCH STREQUAL "x64")
    add_executable(MoeKoeTaskbarLyricsLauncher WIN32 src/launcher/launcher.cpp)

    target_compile_definitions(MoeKoeTaskbarLyricsLauncher PRIVATE
        _WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX UNICODE _UNICODE
    )
    target_compile_options(MoeKoeTaskbarLyricsLauncher PRIVATE
        /W4 /permissive- /utf-8 /EHsc
    )

    set_target_properties(MoeKoeTaskbarLyricsLauncher PROPERTIES
        # 输出到插件根目录（与主程序按架构分目录的输出区分开）
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}/moeKoe-taskbar-lyrics"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/moeKoe-taskbar-lyrics"
        # 文件名必须与 manifest.json 的 native host 入口一致
        OUTPUT_NAME "MoeKoeTaskbarLyrics"
        # 静态链接 CRT：插件根目录不附带任何 DLL，启动器必须完全自包含
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
endif()

# ──── 单元测试 ────
# 默认关闭：避免每次 configure 都联网探测 Catch2（双仓库各约 15s）。
# CI 不传该开关（默认 OFF，只构建主程序）；本地显式开启跑测试见 README。
option(BUILD_TESTING "Build unit tests" OFF)

if(BUILD_TESTING)
    enable_testing()

    # 使用 FetchContent 获取 Catch2 v3（header + 轻量编译）
    include(FetchContent)
    find_package(Git QUIET)  # 用于预检 Catch2 仓库可达性

    # Catch2 源码获取策略（按优先级）：
    #   1. 用户通过 -DCATCH2_SOURCE_DIR=<path> 显式指定本地源码目录
    #   2. 复用其他 build 目录已下载的源码（避免重复下载）
    #   3. 从 GitHub/gitee 克隆（网络受限环境下可能失败 → 优雅降级跳过测试）
    set(CATCH2_SOURCE_DIR "" CACHE PATH "Catch2 source directory (optional, to avoid git download)")

    # 检查本地已有的 Catch2 源码（复用 build/_deps 或 third_party 下的下载）
    if(NOT CATCH2_SOURCE_DIR)
        foreach(_candidate
                "${CMAKE_SOURCE_DIR}/build/_deps/catch2-src"
                "${CMAKE_SOURCE_DIR}/third_party/catch2")
            if(EXISTS "${_candidate}/CMakeLists.txt" AND EXISTS "${_candidate}/src/catch2/catch_all.hpp")
                set(CATCH2_SOURCE_DIR "${_candidate}")
                message(STATUS "Reusing local Catch2 source: ${CATCH2_SOURCE_DIR}")
                break()
            endif()
        endforeach()
    endif()

    # 最小化 Catch2 编译：只构建需要的组件
    set(CATCH_BUILD_TESTING OFF CACHE INTERNAL "")
    set(CATCH_BUILD_EXAMPLES OFF CACHE INTERNAL "")
    set(CATCH_BUILD_EXTRA_TESTS OFF CACHE INTERNAL "")
    set(CATCH_INSTALL_DOCS OFF CACHE INTERNAL "")
    set(CATCH_INSTALL_EXTRAS OFF CACHE INTERNAL "")

    set(_catch2_ready FALSE)

    if(CATCH2_SOURCE_DIR AND EXISTS "${CATCH2_SOURCE_DIR}/CMakeLists.txt")
        # 使用本地源码目录（无需网络下载）
        FetchContent_Declare(Catch2 SOURCE_DIR "${CATCH2_SOURCE_DIR}")
        FetchContent_MakeAvailable(Catch2)
        set(_catch2_ready TRUE)
    else()
        # 从 Git 克隆；GitHub 不通时尝试 gitee 镜像
        if(GIT_FOUND)
            foreach(_repo
                    "https://github.com/catchorg/Catch2.git"
                    "https://gitee.com/mirrors/Catch2.git")
                message(STATUS "Trying to fetch Catch2 from: ${_repo}")
                # FetchContent_Declare 不会立即下载，MakeAvailable 才触发
                FetchContent_Declare(Catch2
                    GIT_REPOSITORY "${_repo}"
                    GIT_TAG        v3.7.1
                    GIT_SHALLOW    TRUE)
                # 用 execute_process 预检 git 可达性，避免 MakeAvailable 中断配置
                execute_process(
                    COMMAND ${GIT_EXECUTABLE} ls-remote --heads "${_repo}" v3.7.1
                    RESULT_VARIABLE _git_probe_result
                    OUTPUT_QUIET ERROR_QUIET TIMEOUT 15)
                if(_git_probe_result EQUAL 0)
                    FetchContent_MakeAvailable(Catch2)
                    set(_catch2_ready TRUE)
                    break()
                else()
                    message(STATUS "Catch2 repo unreachable: ${_repo}")
                endif()
            endforeach()
        else()
            message(STATUS "Git not found - cannot fetch Catch2 from remote")
        endif()

        if(NOT _catch2_ready)
            set(BUILD_TESTING OFF CACHE BOOL "Build unit tests" FORCE)
            message(WARNING
                "Catch2 download failed (network unavailable or git not found). Skipping unit tests.\n"
                "To enable tests:\n"
                "  1. Pre-download Catch2 v3.7.1 and set -DCATCH2_SOURCE_DIR=<path>\n"
                "  2. Or place it at third_party/catch2/\n"
                "  3. Or ensure network access to GitHub/gitee")
        endif()
    endif()
endif()

if(BUILD_TESTING AND _catch2_ready)
    # 禁用 Catch2 的 Windows SEH 崩溃转译：新系统上每个用例结束都会触发
    # "Unexpected SEH unhandled exception filter on disengage" 噪音刷屏。
    # 关闭后测试若真崩溃，进程以非零码退出，CTest 仍判定失败，不损失保护。
    target_compile_definitions(Catch2 PRIVATE CATCH_CONFIG_NO_WINDOWS_SEH)

    # 测试目标：lyrics_parser 核心逻辑
    add_executable(test_lyrics_parser
        tests/test_lyrics_parser.cpp
        src/lyrics/lyrics_parser.cpp
    )

    target_include_directories(test_lyrics_parser PRIVATE
        src
        ${CMAKE_SOURCE_DIR}/third_party
    )

    if(MSVC)
        target_compile_options(test_lyrics_parser PRIVATE
            /W4 /permissive- /utf-8 /EHsc
        )
        target_compile_definitions(test_lyrics_parser PRIVATE
            _WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX UNICODE _UNICODE
        )
        # 测试可执行文件必须是 Console 应用（而非 WinMain 入口）
        set_target_properties(test_lyrics_parser PROPERTIES
            WIN32_EXECUTABLE OFF
        )
    endif()

    target_link_libraries(test_lyrics_parser PRIVATE
        Catch2::Catch2
        Threads::Threads
    )

    # 注册 CTest
    include(CTest)
    add_test(NAME LyricsParser COMMAND $<TARGET_FILE:test_lyrics_parser> -s)

    # 测试目标：krc_parser KRC 歌词解析逻辑
    add_executable(test_krc_parser
        tests/test_krc_parser.cpp
        src/lyrics/krc_parser.cpp
        src/util/logger.cpp
    )

    target_include_directories(test_krc_parser PRIVATE
        src
        ${CMAKE_SOURCE_DIR}/third_party
        ${NLOHMANN_JSON_INCLUDE_DIR}
    )

    if(MSVC)
        target_compile_options(test_krc_parser PRIVATE
            /W4 /permissive- /utf-8 /EHsc
        )
        target_compile_definitions(test_krc_parser PRIVATE
            _WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX UNICODE _UNICODE
        )
        set_target_properties(test_krc_parser PROPERTIES
            WIN32_EXECUTABLE OFF
        )
    endif()

    target_link_libraries(test_krc_parser PRIVATE
        Catch2::Catch2
        Threads::Threads
    )

    add_test(NAME KrcParser COMMAND $<TARGET_FILE:test_krc_parser> -s)

    # 测试目标：频谱纯数学逻辑（不依赖 WASAPI/D2D，适合 CI）
    add_executable(test_spectrum_math
        tests/test_spectrum_math.cpp
    )
    target_include_directories(test_spectrum_math PRIVATE
        src
        ${CMAKE_SOURCE_DIR}/third_party
    )
    if(MSVC)
        target_compile_options(test_spectrum_math PRIVATE
            /W4 /permissive- /utf-8 /EHsc
        )
        target_compile_definitions(test_spectrum_math PRIVATE
            _WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX UNICODE _UNICODE
        )
        set_target_properties(test_spectrum_math PROPERTIES WIN32_EXECUTABLE OFF)
    endif()
    target_link_libraries(test_spectrum_math PRIVATE Catch2::Catch2 Threads::Threads)
    add_test(NAME SpectrumMath COMMAND $<TARGET_FILE:test_spectrum_math> -s)

    # 测试目标：HTTP 服务线程生命周期（不依赖真实配置/注册表）
    add_executable(test_http_lifecycle
        tests/test_http_lifecycle.cpp
        src/net/http_server.cpp
        src/util/logger.cpp
    )
    target_include_directories(test_http_lifecycle PRIVATE
        src
        ${CMAKE_SOURCE_DIR}/third_party
        ${NLOHMANN_JSON_INCLUDE_DIR}
        ${HTTPLIB_INCLUDE_DIR}
    )
    if(MSVC)
        target_compile_options(test_http_lifecycle PRIVATE
            /W4 /permissive- /utf-8 /EHsc
        )
        target_compile_definitions(test_http_lifecycle PRIVATE
            _WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX UNICODE _UNICODE
        )
        set_target_properties(test_http_lifecycle PROPERTIES WIN32_EXECUTABLE OFF)
    endif()
    target_link_libraries(test_http_lifecycle PRIVATE
        Catch2::Catch2 Threads::Threads ws2_32
    )
    add_test(NAME HttpLifecycle COMMAND $<TARGET_FILE:test_http_lifecycle> -s)
    # 生命周期测试涉及线程 join 与 socket，死锁时会无限挂起。把超时写进测试
    # 属性而不是只依赖调用方命令行的 --timeout，任何本地 ctest 调用都受保护。
    set_tests_properties(HttpLifecycle PROPERTIES TIMEOUT 30)

    # 测试目标：单实例获取与宿主重载接管（仅 Win32 内核对象，无 UI/网络依赖）
    add_executable(test_single_instance
        tests/test_single_instance.cpp
        src/core/single_instance.cpp
    )
    target_include_directories(test_single_instance PRIVATE src)
    if(MSVC)
        target_compile_options(test_single_instance PRIVATE
            /W4 /permissive- /utf-8 /EHsc
        )
        target_compile_definitions(test_single_instance PRIVATE
            _WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX UNICODE _UNICODE
        )
        set_target_properties(test_single_instance PROPERTIES WIN32_EXECUTABLE OFF)
    endif()
    target_link_libraries(test_single_instance PRIVATE
        Catch2::Catch2 Threads::Threads
    )
    add_test(NAME SingleInstance COMMAND $<TARGET_FILE:test_single_instance> -s)
    set_tests_properties(SingleInstance PROPERTIES TIMEOUT 30)

    # 复制 VC++ Redist CRT DLL 到测试可执行文件输出目录
    # 测试 exe 用 /MD 动态链接运行时，需要 msvcp140.dll / vcruntime140.dll /
    # vcruntime140_1.dll。主程序通过 POST_BUILD 已复制，但测试目标默认不会，
    # 缺失时 Windows 会从 PATH 加载旧版本 msvcp140.dll，导致 std::mutex 等
    # STL 同步原语在运行时崩溃（STATUS_ACCESS_VIOLATION）。
    if(MSVC AND EXISTS "${_CRT_SRC_DIR}")
        foreach(_TEST_TARGET test_lyrics_parser test_krc_parser test_spectrum_math test_http_lifecycle test_single_instance)
            foreach(_CRT_DLL msvcp140.dll vcruntime140.dll vcruntime140_1.dll)
                if(EXISTS "${_CRT_SRC_DIR}/${_CRT_DLL}")
                    add_custom_command(TARGET ${_TEST_TARGET} POST_BUILD
                        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                            "${_CRT_SRC_DIR}/${_CRT_DLL}"
                            $<TARGET_FILE_DIR:${_TEST_TARGET}>/${_CRT_DLL}
                        COMMENT "Copying ${_CRT_DLL} to ${_TEST_TARGET} output dir")
                endif()
            endforeach()
        endforeach()
    endif()
endif()
