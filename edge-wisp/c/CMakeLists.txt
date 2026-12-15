cmake_minimum_required(VERSION 3.16)
project(edgenetd C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(HOLYWISP_INCLUDE_DIR "/home/dev/src/holyWisp/include" CACHE PATH "Path to holyWisp include directory")

set(EDGENETD_SOURCES
	src/blake2b.c
	src/json.c
	src/ipfilter.c
	src/dns.c
	src/socks5.c
	src/warp.c
	src/edge_router.c
	src/shady_relay.c
	src/mullvad_pool.c
	src/hw_module.c
)

add_library(edgenetd STATIC ${EDGENETD_SOURCES})
target_include_directories(edgenetd PUBLIC include "${HOLYWISP_INCLUDE_DIR}")
target_compile_options(edgenetd PRIVATE -Wall -Wextra -Werror -Wpedantic -fPIC)
target_link_libraries(edgenetd PUBLIC pthread)

add_library(edgenetd_module SHARED ${EDGENETD_SOURCES})
set_target_properties(edgenetd_module PROPERTIES PREFIX "" OUTPUT_NAME "edgenetd")
target_include_directories(edgenetd_module PUBLIC include "${HOLYWISP_INCLUDE_DIR}")
target_compile_options(edgenetd_module PRIVATE -Wall -Wextra -Werror -Wpedantic)
target_link_libraries(edgenetd_module PUBLIC pthread)

add_executable(edge-netd src/main.c)
target_compile_options(edge-netd PRIVATE -Wall -Wextra -Werror -Wpedantic)
target_link_libraries(edge-netd PRIVATE edgenetd)

enable_testing()
add_executable(test_edgenetd tests/test_edgenetd.c)
target_compile_options(test_edgenetd PRIVATE -Wall -Wextra -Werror -Wpedantic)
target_link_libraries(test_edgenetd PRIVATE edgenetd)
add_test(NAME test_edgenetd COMMAND test_edgenetd)
