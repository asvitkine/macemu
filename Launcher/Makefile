# Makefile for MacEmu Unified VM Launcher (macOS & Linux, SDL3 or SDL2)
#
# Usage:
#   make                                           # Uses pkg-config sdl3
#   make USE_SDL2=1                                # Uses pkg-config sdl2
#   make SDL3_FRAMEWORK_DIR=/path/to/macos-arm64_x86_64   # Uses SDL3.framework on macOS

CXX ?= clang++
B2_SRC = ../BasiliskII/src
IMGUI_DIR = $(B2_SRC)/third_party/imgui

CXXFLAGS += -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter -DMACEMU_LAUNCHER_STANDALONE \
	-I. -I$(B2_SRC)/include -I$(B2_SRC)/SDL \
	-I$(IMGUI_DIR) -I$(IMGUI_DIR)/backends -I$(IMGUI_DIR)/misc/cpp

SRCS = \
	main.cpp \
	launcher_app.cpp \
	vm_process.cpp \
	$(B2_SRC)/vm_bundle.cpp \
	$(B2_SRC)/SDL/imgui_prefs_ui.cpp \
	$(IMGUI_DIR)/imgui.cpp \
	$(IMGUI_DIR)/imgui_draw.cpp \
	$(IMGUI_DIR)/imgui_tables.cpp \
	$(IMGUI_DIR)/imgui_widgets.cpp \
	$(IMGUI_DIR)/misc/cpp/imgui_stdlib.cpp

ifeq ($(USE_SDL2),1)
	OBJ_DIR = obj_sdl2
	CXXFLAGS += -DMACEMU_USE_SDL2 $(shell pkg-config --cflags sdl2)
	LDFLAGS += $(shell pkg-config --libs sdl2) -pthread
	SRCS += \
		$(B2_SRC)/SDL/imgui_backend_sdl2.cpp \
		$(B2_SRC)/SDL/imgui_file_dialog_sdl2.cpp \
		$(IMGUI_DIR)/backends/imgui_impl_sdl2.cpp \
		$(IMGUI_DIR)/backends/imgui_impl_sdlrenderer2.cpp
else
	OBJ_DIR = obj_sdl3
	ifdef SDL3_FRAMEWORK_DIR
		CXXFLAGS += -F$(SDL3_FRAMEWORK_DIR)
		LDFLAGS += -F$(SDL3_FRAMEWORK_DIR) -framework SDL3 -Wl,-rpath,$(SDL3_FRAMEWORK_DIR)
	else
		CXXFLAGS += $(shell pkg-config --cflags sdl3)
		LDFLAGS += $(shell pkg-config --libs sdl3)
	endif
	SRCS += \
		$(B2_SRC)/SDL/imgui_backend_sdl3.cpp \
		$(B2_SRC)/SDL/imgui_file_dialog.cpp \
		$(IMGUI_DIR)/backends/imgui_impl_sdl3.cpp \
		$(IMGUI_DIR)/backends/imgui_impl_sdlrenderer3.cpp
endif

OBJS = $(addprefix $(OBJ_DIR)/,$(addsuffix .o,$(basename $(notdir $(SRCS)))))
DEPS = $(OBJS:.o=.d)
VPATH = .:$(B2_SRC):$(B2_SRC)/SDL:$(IMGUI_DIR):$(IMGUI_DIR)/misc/cpp:$(IMGUI_DIR)/backends

TARGET = MacEmuLauncher

.PHONY: all clean

all: $(TARGET)

$(OBJ_DIR):
	mkdir -p $(OBJ_DIR)

$(OBJ_DIR)/%.o: %.cpp | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@

-include $(DEPS)

$(TARGET): $(OBJS)
	rm -f $@
	$(CXX) $(OBJS) -o $@ $(LDFLAGS)

clean:
	rm -rf obj obj_sdl2 obj_sdl3 $(TARGET)
