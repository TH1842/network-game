cmake_minimum_required(VERSION 3.20)
project(game_starter LANGUAGES C)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Build inside the Linux student container or WSL.")
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
# 기록 저장 스레드 (pthread)
find_package(Threads REQUIRED)

# src/의 C 파일을 모두 빌드한다. main.c만 실행 파일의 진입점으로 분리한다.
file(GLOB SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c")
list(REMOVE_ITEM SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/main.c")
add_library(starter STATIC ${SOURCES})
target_include_directories(starter PUBLIC src)
target_compile_features(starter PUBLIC c_std_11)
target_compile_definitions(starter PUBLIC _POSIX_C_SOURCE=200809L)
target_compile_options(starter PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(starter PUBLIC PkgConfig::SDL2 Threads::Threads m)

add_executable(tcp_room_game src/main.c)
target_compile_options(tcp_room_game PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(tcp_room_game PRIVATE starter)

include(CTest)
if(BUILD_TESTING)
    add_executable(starter_smoke tests/smoke.c)
    target_link_libraries(starter_smoke PRIVATE starter)
    add_test(NAME starter_smoke COMMAND starter_smoke)
    add_test(NAME starter_help COMMAND tcp_room_game --help)
    add_test(NAME starter_cli COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli.sh $<TARGET_FILE:tcp_room_game>)
endif()
