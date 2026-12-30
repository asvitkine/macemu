/*
 *  imgui_backend.h - Window/renderer backend abstraction for Dear ImGui UI
 *
 *  Keeps all ImGui UI panels decoupled from SDL3 so an SDL2 backend can
 *  also be plugged in later without modifying UI code.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#ifndef IMGUI_BACKEND_H
#define IMGUI_BACKEND_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct ImGuiBackendConfig {
	const char *title = "Preferences";
	int width = 900;
	int height = 640;
	int min_width = 720;
	int min_height = 500;
	const char *ini_filename = nullptr; // nullptr disables imgui.ini persistence
};

enum class ImGuiTheme {
	Dark,
	Light
};

class ImGuiBackend {
public:
	ImGuiBackend();
	~ImGuiBackend();

	ImGuiBackend(const ImGuiBackend &) = delete;
	ImGuiBackend &operator=(const ImGuiBackend &) = delete;

	bool Init(const ImGuiBackendConfig &cfg);
	void Shutdown();

	// Polls OS/window events; returns false if the window close or quit event was received.
	bool PollEvents();

	void BeginFrame();
	void EndFrame();

	// Returns any file/directory paths dropped onto the window since the last call.
	std::vector<std::string> TakeDroppedPaths();

	// Returns any file/directory paths opened via OS app-level open events
	// (e.g. macOS application:openFile:) since the last call.
	std::vector<std::string> TakeOpenedPaths();

	// Probes for OS app-level open-file events delivered at cold launch
	// (e.g. macOS application:openFile: on SDL2/SDL3) before any window exists.
	static std::vector<std::string> ProbeStartupOpenedPaths();

	// Opaque native window handle (SDL_Window* for SDL3 backend).
	void *GetNativeWindowHandle() const;

	void SetWindowTitle(const char *title);
	void RaiseWindow();
	void ApplyTheme(ImGuiTheme theme);
	ImGuiTheme GetTheme() const { return current_theme_; }
	bool IsSystemDarkTheme() const;

	// Creates/destroys an ImGui-compatible RGBA texture (returns 0 on failure).
	uintptr_t CreateTextureRGBA(int width, int height, const unsigned char *rgba);
	void DestroyTexture(uintptr_t tex_id);

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
	ImGuiTheme current_theme_ = ImGuiTheme::Dark;
};

#endif // IMGUI_BACKEND_H
