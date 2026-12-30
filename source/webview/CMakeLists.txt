# The native view for a hosted plugin's page (page-view.h)
add_library(wclap-webview STATIC page-core.cpp page-core.h page-view.h)
target_include_directories(wclap-webview PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(wclap-webview PRIVATE cxx_std_20 PUBLIC cxx_std_17)
set_target_properties(wclap-webview PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
	enable_language(OBJCXX)
	target_sources(wclap-webview PRIVATE page-view-mac.mm)
	set_source_files_properties(page-view-mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
	target_link_libraries(wclap-webview PUBLIC "-framework Cocoa" "-framework WebKit")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Windows")
	# Microsoft's WebView2 SDK (BSD-3-Clause, LICENSE.txt in the package): its header and static loader
	include(FetchContent)
	FetchContent_Declare(webview2-sdk
		URL https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/1.0.4443.33/microsoft.web.webview2.1.0.4443.33.nupkg
		URL_HASH SHA256=a570cb0767db31c525040c4f889aa32cedbd71ff92d5fc2e0e98b85f9530d44b
		DOWNLOAD_NAME webview2-sdk.zip
	)
	FetchContent_MakeAvailable(webview2-sdk)
	set(webview2 ${webview2-sdk_SOURCE_DIR}/build/native)
	target_sources(wclap-webview PRIVATE page-view-windows.cpp)
	target_include_directories(wclap-webview SYSTEM PRIVATE ${webview2}/include)
	target_compile_definitions(wclap-webview PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
	if(MSVC)
		target_link_libraries(wclap-webview PUBLIC ${webview2}/x64/WebView2LoaderStatic.lib)
	else() # the static one needs Microsoft's runtime: WebView2Loader.dll has to be next to the program
		target_link_libraries(wclap-webview PUBLIC ${webview2}/x64/WebView2Loader.dll.lib)
	endif()
	target_link_libraries(wclap-webview PUBLIC ole32 shell32 shlwapi user32 gdi32 advapi32 version)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	find_package(PkgConfig REQUIRED)
	pkg_check_modules(WCLAP_WEBKIT REQUIRED IMPORTED_TARGET gtk+-3.0 webkit2gtk-4.1>=2.40 x11)
	target_sources(wclap-webview PRIVATE page-view-linux.cpp)
	target_link_libraries(wclap-webview PUBLIC PkgConfig::WCLAP_WEBKIT)
else()
	message(FATAL_ERROR "No web view for ${CMAKE_SYSTEM_NAME}")
endif()
