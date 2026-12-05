/*
 *  imgui_file_dialog.h - Thread-safe async native file/folder dialog wrapper (SDL3)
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

#ifndef IMGUI_FILE_DIALOG_H
#define IMGUI_FILE_DIALOG_H

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct NativeFileFilter {
	std::string name;
	std::string pattern; // Semicolon-separated extensions without dots, e.g. "dsk;img;hfv;iso"
};

class NativeFileDialog {
public:
	using Callback = std::function<void(const std::string &path)>;

	NativeFileDialog();
	~NativeFileDialog();

	NativeFileDialog(const NativeFileDialog &) = delete;
	NativeFileDialog &operator=(const NativeFileDialog &) = delete;

	void OpenFile(void *native_window,
	              const std::string &default_location,
	              const std::vector<NativeFileFilter> &filters,
	              Callback on_selected);

	void OpenFolder(void *native_window,
	                const std::string &default_location,
	                Callback on_selected);

	void SaveFile(void *native_window,
	              const std::string &default_location,
	              const std::vector<NativeFileFilter> &filters,
	              Callback on_selected);

	// Must be called once per frame on the main UI thread.
	void PumpCallbacks();

private:
	struct DialogRequest;
	struct PendingResult {
		Callback callback;
		std::string path;
	};

	struct SharedState {
		std::mutex mutex;
		std::vector<PendingResult> completed;
		bool alive = true;
	};

	DialogRequest *MakeRequest(Callback on_selected,
	                           const std::vector<NativeFileFilter> &filters = {});

	std::shared_ptr<SharedState> state_;
};

#endif // IMGUI_FILE_DIALOG_H
