cmake_minimum_required(VERSION 3.16)
project(ofm VERSION 3.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# The daily scan's engine (apps/ofm_strategy.cpp) with every injectable strategy (strategies/*.cpp) and compute
# back end (backends/*.cpp): a new file in either folder is built in and chosen by name, nothing else changes.
file(GLOB OFM_STRATEGIES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/strategies/*.cpp)
file(GLOB OFM_BACKENDS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/backends/*.cpp)
find_package(Threads REQUIRED)
add_executable(ofm_strategy apps/ofm_strategy.cpp ${OFM_STRATEGIES} ${OFM_BACKENDS})
target_include_directories(ofm_strategy PRIVATE include)
target_link_libraries(ofm_strategy PRIVATE Threads::Threads)
if(NOT MSVC)
  target_compile_options(ofm_strategy PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Werror)
endif()
# The engine's kernels for the CPUs that run it: on x86-64, x86-64-v3 (AVX2, FMA; every GitHub runner) by default
# (OFM_ARCH= for the baseline). No fused multiply-add contraction and no reordered sums: the same numbers as the
# serial back end and the WebAssembly Lab, bit for bit.
set(OFM_ARCH "x86-64-v3" CACHE STRING "the engine's -march on x86-64 (empty: the compiler's default)")
if(NOT MSVC AND NOT EMSCRIPTEN)
  target_compile_options(ofm_strategy PRIVATE -ffp-contract=off)
  if(OFM_ARCH AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
    target_compile_options(ofm_strategy PRIVATE -march=${OFM_ARCH})
  endif()
endif()

# The adaptive nested Monte Carlo (include/strategy/adaptive_nested.hpp) checked against exact Black-Scholes answers
# (docs/adaptive-nested-mc.md): ofm_anmc --check; its differential network proxy (differential_proxy.hpp) on a basket,
# ofm_anmc --basket 10 --check; the network's fused kernels (diffnet_gpu.hpp, diffnet_wgsl.hpp), ofm_anmc --kernels --check.
add_executable(ofm_anmc apps/ofm_anmc.cpp)
target_include_directories(ofm_anmc PRIVATE include)
target_link_libraries(ofm_anmc PRIVATE Threads::Threads)
if(NOT MSVC)
  target_compile_options(ofm_anmc PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Werror)
endif()

# The loaders and the scan (apps/ofm_eod, apps/ofm_scan): the store svr-net/eod through libgit2, EODData's API and
# the report's mail through libcurl, JSON through nlohmann-json (Ubuntu: libgit2-dev libcurl4-openssl-dev
# nlohmann-json3-dev zlib1g-dev). Not built where they are missing (the WebAssembly Lab needs only the engine).
find_package(PkgConfig QUIET)
find_package(nlohmann_json QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(LIBGIT2 IMPORTED_TARGET libgit2)
  pkg_check_modules(LIBCURL IMPORTED_TARGET libcurl)
  pkg_check_modules(ZLIB IMPORTED_TARGET zlib)
endif()
if(LIBGIT2_FOUND AND LIBCURL_FOUND AND ZLIB_FOUND AND nlohmann_json_FOUND)
  add_executable(ofm_eod apps/ofm_eod.cpp)
  target_include_directories(ofm_eod PRIVATE include)
  target_link_libraries(ofm_eod PRIVATE PkgConfig::LIBGIT2 PkgConfig::LIBCURL PkgConfig::ZLIB nlohmann_json::nlohmann_json)
  if(EXISTS ${CMAKE_SOURCE_DIR}/apps/ofm_scan.cpp)
    add_executable(ofm_scan apps/ofm_scan.cpp)
    target_include_directories(ofm_scan PRIVATE include)
    target_link_libraries(ofm_scan PRIVATE PkgConfig::LIBCURL nlohmann_json::nlohmann_json Threads::Threads)
  endif()
  foreach(t ofm_eod ofm_scan)
    if(TARGET ${t} AND NOT MSVC)
      target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Werror)
    endif()
  endforeach()
else()
  message(STATUS "ofm_eod and ofm_scan not built: libgit2, libcurl, zlib and nlohmann-json are needed")
endif()

# The C++ bridge (include/bridge/: the hold book, the day's steps, ...), ported from the Java bridge (tools/ibkr/java)
# with its checks against the same stand-in IBKR (tests/bridge/); C++20 for its time zones. Built where nlohmann-json is.
if(nlohmann_json_FOUND)
  foreach(check holds_check steps_check)
    add_executable(bridge_${check} tests/bridge/${check}.cpp)
    target_include_directories(bridge_${check} PRIVATE include tests)
    target_link_libraries(bridge_${check} PRIVATE nlohmann_json::nlohmann_json)
    set_target_properties(bridge_${check} PROPERTIES CXX_STANDARD 20)
    if(NOT MSVC)
      target_compile_options(bridge_${check} PRIVATE -Wall -Wextra -Wshadow -Werror)
    endif()
  endforeach()
endif()

# The C++ bridge's IBKR connection (src/bridge/ib.cpp) on IBKR's own C++ client: built where its sources are given
# (TWSAPI_DIR: the installer's cppclient/client), with protobuf 3.12 (PROTOBUF_DIR: its include and lib) and Intel's
# decimal library (BID_LIB: libbid.a), as docker/ibkr/Dockerfile.ibkr's cppbridge stage does.
set(TWSAPI_DIR "" CACHE PATH "IBKR's C++ client sources (cppclient/client)")
set(PROTOBUF_DIR "" CACHE PATH "protobuf 3.12: include/ and lib/libprotobuf.a")
set(BID_LIB "" CACHE FILEPATH "Intel's decimal library (libbid.a)")
if(TWSAPI_DIR AND PROTOBUF_DIR AND BID_LIB AND nlohmann_json_FOUND)
  file(GLOB TWSAPI_SOURCES ${TWSAPI_DIR}/*.cpp ${TWSAPI_DIR}/protobufUnix/*.cc)
  add_library(twsapi STATIC ${TWSAPI_SOURCES})
  target_include_directories(twsapi SYSTEM PUBLIC ${TWSAPI_DIR} ${TWSAPI_DIR}/protobufUnix ${PROTOBUF_DIR}/include)
  target_compile_options(twsapi PRIVATE -w)
  target_link_libraries(twsapi PUBLIC ${PROTOBUF_DIR}/lib/libprotobuf.a ${BID_LIB} Threads::Threads)
  add_library(bridge_ib STATIC src/bridge/ib.cpp)
  target_include_directories(bridge_ib PUBLIC include)
  target_link_libraries(bridge_ib PUBLIC twsapi nlohmann_json::nlohmann_json)
  set_target_properties(bridge_ib PROPERTIES CXX_STANDARD 20)
  target_compile_options(bridge_ib PRIVATE -Wall -Wextra -Wshadow -Werror -Wno-deprecated-declarations)
  add_executable(bridge_ib_check tests/bridge/ib_check.cpp)
  target_link_libraries(bridge_ib_check PRIVATE bridge_ib)
  set_target_properties(bridge_ib_check PROPERTIES CXX_STANDARD 20)
  target_compile_options(bridge_ib_check PRIVATE -Wall -Wextra -Wshadow -Werror)
endif()
