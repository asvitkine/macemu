/*
 *  user_strings_windows.h - Windows-specific localizable strings
 *
 *  Basilisk II (C) 1997-2008 Christian Bauer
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

#ifndef USER_STRINGS_WINDOWS_H
#define USER_STRINGS_WINDOWS_H

#ifdef __cplusplus
#if __cplusplus >= 201103L || _MSC_VER >= 1600
#include <memory>

 // Convert text to wide string, given the string number
extern std::unique_ptr<wchar_t[]> GetStringW(int num);
#endif
#endif

enum {
	STR_NO_XVISUAL_ERR = 10000,
	STR_VOSF_INIT_ERR,
	STR_SIG_INSTALL_ERR,
	STR_TICK_THREAD_ERR,
	STR_SLIRP_NO_DNS_FOUND_WARN,
	STR_NO_AUDIO_WARN,
	STR_KEYCODE_FILE_WARN,
	STR_KEYCODE_VENDOR_WARN,
	STR_NO_WIN32_NT_4,

	STR_IGNORESEGV_CTRL,
};

#endif
