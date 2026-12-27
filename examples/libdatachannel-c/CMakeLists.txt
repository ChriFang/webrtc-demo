cmake_minimum_required(VERSION 3.16)
project(libdatachannel_examples C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# --- libdatachannel -------------------------------------------------------
# 源码安装 / 发行版包安装都会导出 CMake 包配置：
#   find_package(LibDataChannel CONFIG REQUIRED)
#   target_link_libraries(... LibDataChannel::LibDataChannel)
find_package(LibDataChannel CONFIG REQUIRED)

# --- 公共依赖 -------------------------------------------------------------
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(JSONC REQUIRED IMPORTED_TARGET json-c)

# ---------------------------------------------------------------------------
# 示例 1：pc_server —— 只传 DataChannel（内置 WebSocket 信令 + PeerConnection）
# ---------------------------------------------------------------------------
add_executable(pc_server pc_server.c ice_config.c)
target_link_libraries(pc_server PRIVATE
    LibDataChannel::LibDataChannel
    PkgConfig::JSONC
)

# ---------------------------------------------------------------------------
# 示例 2：pc_media —— V4L2/ALSA 采集 + libvpx(VP8)/libopus 编码 + WebRTC 传输
#
# 依赖：sudo apt install libvpx-dev libopus-dev libasound2-dev
# 没有这些依赖、只想跑数据通道示例时：cmake -DBUILD_MEDIA_DEMO=OFF ..
# ---------------------------------------------------------------------------
option(BUILD_MEDIA_DEMO "构建 pc_media 音视频示例（需要 libvpx/opus/alsa）" ON)

if(BUILD_MEDIA_DEMO)
    pkg_check_modules(VPX REQUIRED IMPORTED_TARGET vpx)
    pkg_check_modules(OPUS REQUIRED IMPORTED_TARGET opus)
    pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)

    add_executable(pc_media pc_media.c ice_config.c)
    target_link_libraries(pc_media PRIVATE
        LibDataChannel::LibDataChannel
        PkgConfig::JSONC
        PkgConfig::VPX
        PkgConfig::OPUS
        PkgConfig::ALSA
        Threads::Threads
    )
endif()

# 如果 find_package(LibDataChannel CONFIG) 失败（某些发行版只装 .so 不装
# CMake 配置文件），可以改成 pkg-config 方式：
#
#   pkg_check_modules(DATACHANNEL REQUIRED IMPORTED_TARGET libdatachannel)
#   target_link_libraries(pc_server PRIVATE PkgConfig::DATACHANNEL PkgConfig::JSONC)
#
# 或者手动指定：
#   target_include_directories(pc_server PRIVATE /usr/local/include)
#   target_link_libraries(pc_server PRIVATE /usr/local/lib/libdatachannel.so json-c)
