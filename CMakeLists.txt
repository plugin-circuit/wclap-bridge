cmake_minimum_required(VERSION 3.28)

project(wclap-bridge LANGUAGES C CXX)

if (PROJECT_IS_TOP_LEVEL)
	set(CMAKE_CXX_STANDARD 17)
	set(CMAKE_CXX_STANDARD_REQUIRED ON)
	set(CMAKE_POSITION_INDEPENDENT_CODE ON)
	if (CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
		set(CMAKE_CXX_STANDARD 20) # MSVC is strict about designated initialisers
		set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	if (NOT GENERATOR_IS_MULTI_CONFIG AND NOT CMAKE_BUILD_TYPE)
		message(WARNING "Using single-config generator, but CMAKE_BUILD_TYPE isn't set")
	endif()
endif()

add_library(wclap-bridge STATIC)
target_sources(wclap-bridge PRIVATE
	source/wclap-bridge.cpp
	source/wclap-instance-wasmtime/wclap-instance-wasmtime.cpp
)
target_include_directories(wclap-bridge PUBLIC ${CMAKE_CURRENT_LIST_DIR}/include)
target_include_directories(wclap-bridge PUBLIC ${CMAKE_CURRENT_LIST_DIR}/modules/clap/include)

add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/modules/wclap-cpp)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/source/webview wclap-webview)
target_link_libraries(wclap-bridge PRIVATE wclap-cpp wclap-webview)

if(NOT TARGET wasmtime) # a parent project may provide its own Wasmtime build (e.g. for iOS)
	include(wasmtime-fetched.cmake)
endif()

# Wasmtime compile target, e.g. "pulley64" (the portable interpreter, for platforms without executable memory: iOS).
# Empty: the native Cranelift backend.
set(WCLAP_WASMTIME_TARGET "" CACHE STRING "Wasmtime compile target (empty: native)")
if(WCLAP_WASMTIME_TARGET)
	target_compile_definitions(wclap-bridge PRIVATE WCLAP_WASMTIME_TARGET="${WCLAP_WASMTIME_TARGET}")
endif()

target_include_directories(wclap-bridge PRIVATE wasmtime)
target_link_libraries(wclap-bridge PRIVATE wasmtime)

if(WCLAP_BRIDGE_BUILD_TESTS)
	enable_testing()
	add_executable(paths-test tests/paths/paths-test.cpp)
	target_include_directories(paths-test PRIVATE source plugin/source)
	target_link_libraries(paths-test PRIVATE wclap-bridge wasmtime)
	add_test(NAME paths COMMAND paths-test)
endif()
