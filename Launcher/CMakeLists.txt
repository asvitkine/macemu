cmake_minimum_required(VERSION 3.18)
project(MacEmuLauncher LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(MACEMU_USE_SDL2 "Build MacEmuLauncher against SDL2 instead of SDL3" OFF)

set(MACEMU_B2_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../BasiliskII/src")
set(IMGUI_DIR "${MACEMU_B2_SRC}/third_party/imgui")

set(LAUNCHER_SRCS
	main.cpp
	launcher_app.cpp
	vm_process.cpp
	"${MACEMU_B2_SRC}/vm_bundle.cpp"
	"${MACEMU_B2_SRC}/SDL/imgui_prefs_ui.cpp"
	"${IMGUI_DIR}/imgui.cpp"
	"${IMGUI_DIR}/imgui_draw.cpp"
	"${IMGUI_DIR}/imgui_tables.cpp"
	"${IMGUI_DIR}/imgui_widgets.cpp"
	"${IMGUI_DIR}/misc/cpp/imgui_stdlib.cpp"
)

if(MACEMU_USE_SDL2)
	find_package(SDL2 REQUIRED)
	list(APPEND LAUNCHER_SRCS
		"${MACEMU_B2_SRC}/SDL/imgui_backend_sdl2.cpp"
		"${MACEMU_B2_SRC}/SDL/imgui_file_dialog_sdl2.cpp"
		"${IMGUI_DIR}/backends/imgui_impl_sdl2.cpp"
		"${IMGUI_DIR}/backends/imgui_impl_sdlrenderer2.cpp"
	)
else()
	find_package(SDL3 REQUIRED)
	list(APPEND LAUNCHER_SRCS
		"${MACEMU_B2_SRC}/SDL/imgui_backend_sdl3.cpp"
		"${MACEMU_B2_SRC}/SDL/imgui_file_dialog.cpp"
		"${IMGUI_DIR}/backends/imgui_impl_sdl3.cpp"
		"${IMGUI_DIR}/backends/imgui_impl_sdlrenderer3.cpp"
	)
endif()

add_executable(MacEmuLauncher ${LAUNCHER_SRCS})

target_compile_definitions(MacEmuLauncher PRIVATE MACEMU_LAUNCHER_STANDALONE)
if(MACEMU_USE_SDL2)
	target_compile_definitions(MacEmuLauncher PRIVATE MACEMU_USE_SDL2)
endif()

target_include_directories(MacEmuLauncher PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}"
	"${MACEMU_B2_SRC}/include"
	"${MACEMU_B2_SRC}/SDL"
	"${IMGUI_DIR}"
	"${IMGUI_DIR}/backends"
	"${IMGUI_DIR}/misc/cpp"
)

if(MACEMU_USE_SDL2)
	find_package(Threads REQUIRED)
	if(TARGET SDL2::SDL2)
		target_link_libraries(MacEmuLauncher PRIVATE SDL2::SDL2)
		if(TARGET SDL2::SDL2main)
			target_link_libraries(MacEmuLauncher PRIVATE SDL2::SDL2main)
		endif()
	else()
		target_include_directories(MacEmuLauncher PRIVATE ${SDL2_INCLUDE_DIRS})
		target_link_libraries(MacEmuLauncher PRIVATE ${SDL2_LIBRARIES})
	endif()
	target_link_libraries(MacEmuLauncher PRIVATE Threads::Threads)
	if(WIN32)
		target_link_libraries(MacEmuLauncher PRIVATE comdlg32 ole32 shell32 uuid)
	endif()
else()
	target_link_libraries(MacEmuLauncher PRIVATE SDL3::SDL3)
	if(WIN32)
		target_link_libraries(MacEmuLauncher PRIVATE shell32)
	endif()
endif()

if(WIN32)
	set_target_properties(MacEmuLauncher PROPERTIES WIN32_EXECUTABLE TRUE)
elseif(APPLE)
	set_target_properties(MacEmuLauncher PROPERTIES
		MACOSX_BUNDLE TRUE
		MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist"
	)
endif()
