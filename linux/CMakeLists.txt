cmake_minimum_required(VERSION 3.20)
project(winferry_linux C)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)

set(WF_PROTOCOL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../protocol")

add_library(winferry-core STATIC
    core/wf_json.c
    core/wf_util.c
    core/wf_qga.c
    core/wf_shm.c
    core/wf_config.c
)
target_include_directories(winferry-core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
    "${WF_PROTOCOL_DIR}"
)
target_compile_options(winferry-core PRIVATE -Wall -Wextra)
target_link_libraries(winferry-core PUBLIC PkgConfig::GTK4 m)

add_executable(winferry-client
    client/main.c
    client/window.c
    client/popup.c
    client/poll.c
    client/resize.c
)
target_include_directories(winferry-client PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/client"
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
    "${WF_PROTOCOL_DIR}"
)
target_compile_options(winferry-client PRIVATE -Wall -Wextra)
target_link_libraries(winferry-client PRIVATE winferry-core PkgConfig::GTK4 m)

add_executable(winferry-control
    control/main.c
    control/apps.c
    control/usb.c
)
target_include_directories(winferry-control PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/control"
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
    "${WF_PROTOCOL_DIR}"
)
target_compile_options(winferry-control PRIVATE -Wall -Wextra)
target_link_libraries(winferry-control PRIVATE winferry-core PkgConfig::GTK4 m)

install(TARGETS winferry-client winferry-control RUNTIME DESTINATION bin)
