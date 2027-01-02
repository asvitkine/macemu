/*
 *  prefs.cpp - Preferences handling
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

#include <string>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <vector>

#include "sysdeps.h"
#include "ascii_ctype.h"
#include "sys.h"
#include "prefs.h"


// Prefs items are stored in a linked list of these nodes
struct prefs_node {
	prefs_node *next;
	const char *name;
	prefs_type type;
	void *data;
};

// List of prefs nodes
static prefs_node *the_prefs = NULL;

// Prototypes
static const prefs_desc *find_prefs_desc(const char *name);


/*
 *  Initialize preferences
 */

void PrefsInit(const char *vmdir, int &argc, char **&argv)
{
	// Set defaults
	AddPrefsDefaults();
	AddPlatformPrefsDefaults();

	// Load preferences from settings file
	LoadPrefs(vmdir);

	// Override prefs with command line options
	for (int i=1; i<argc; i++) {

		// Options are of the form '--keyword'
		const char *option = argv[i];
		if (!option || strlen(option) < 3 || option[0] != '-' || option[1] != '-')
			continue;
		const char *keyword = option + 2;

		// Find descriptor for keyword
		const prefs_desc *d = find_prefs_desc(keyword);
		if (d == NULL)
			continue;
		argv[i] = NULL;

		// Get value
		i++;
		if (i >= argc) {
			fprintf(stderr, "Option '%s' must be followed by a value\n", option);
			continue;
		}
		const char *value = argv[i];
		argv[i] = NULL;

		// Add/replace prefs item
		switch (d->type) {
			case TYPE_STRING:
				if (d->multiple)
					PrefsAddString(keyword, value);
				else
					PrefsReplaceString(keyword, value);
				break;

			case TYPE_BOOLEAN: {
				if (!strcmp(value, "true") || !strcmp(value, "on") || !strcmp(value, "yes"))
					PrefsReplaceBool(keyword, true);
				else if (!strcmp(value, "false") || !strcmp(value, "off") || !strcmp(value, "no"))
					PrefsReplaceBool(keyword, false);
				else
					fprintf(stderr, "Value for option '%s' must be 'true' or 'false'\n", option);
				break;
			}

			case TYPE_INT32:
				PrefsReplaceInt32(keyword, atoi(value));
				break;

			default:
				break;
		}
	}

	// Remove processed arguments
	for (int i=1; i<argc; i++) {
		int k;
		for (k=i; k<argc; k++)
			if (argv[k] != NULL)
				break;
		if (k > i) {
			k -= i;
			for (int j=i+k; j<argc; j++)
				argv[j-k] = argv[j];
			argc -= k;
		}
	}
}


/*
 *  Deinitialize preferences
 */

void PrefsExit(void)
{
	// Free prefs list
	prefs_node *p = the_prefs, *next;
	while (p) {
		next = p->next;
		free((void *)p->name);
		free(p->data);
		delete p;
		p = next;
	}
	the_prefs = NULL;
}


/*
 *  Print preferences options help
 */

static void print_options(const prefs_desc *list)
{
	while (list->type != TYPE_END) {
		if (list->help) {
			const char *typestr, *defstr;
			char numstr[32];
			switch (list->type) {
				case TYPE_STRING:
					typestr = "STRING";
					defstr = PrefsFindString(list->name);
					if (defstr == NULL)
						defstr = "none";
					break;
				case TYPE_BOOLEAN:
					typestr = "BOOL";
					if (PrefsFindBool(list->name))
						defstr = "true";
					else
						defstr = "false";
					break;
				case TYPE_INT32:
					typestr = "NUMBER";
					snprintf(numstr, sizeof(numstr), "%d", PrefsFindInt32(list->name));
					defstr = numstr;
					break;
				default:
					typestr = "<unknown>";
					defstr = "none";
					break;
			}
			printf("  --%s %s\n    %s [default=%s]\n", list->name, typestr, list->help, defstr);
		}
		list++;
	}
}

void PrefsPrintUsage(void)
{
	printf("\nGeneral options:\n");
	print_options(common_prefs_items);
	printf("\nPlatform-specific options:\n");
	print_options(platform_prefs_items);
	printf("\nBoolean options are specified as '--OPTION true|on|yes' or\n'--OPTION false|off|no'.\n");
}


/*
 *  Find preferences descriptor by keyword
 */

static const prefs_desc *find_prefs_desc(const char *name, const prefs_desc *list)
{
	while (list->type != TYPE_ANY) {
		if (strcmp(list->name, name) == 0)
			return list;
		list++;
	}
	return NULL;
}

static const prefs_desc *find_prefs_desc(const char *name)
{
	const prefs_desc *d = find_prefs_desc(name, common_prefs_items);
	if (d == NULL)
		d = find_prefs_desc(name, platform_prefs_items);
	return d;
}


/*
 *  Set prefs items
 */

static void add_data(const char *name, prefs_type type, void *data, int size)
{
	void *d = malloc(size);
	if (d == NULL)
		return;
	memcpy(d, data, size);
	prefs_node *p = new prefs_node;
	p->next = 0;
	p->name = strdup(name);
	p->type = type;
	p->data = d;
	if (the_prefs) {
		prefs_node *prev = the_prefs;
		while (prev->next)
			prev = prev->next;
		prev->next = p;
	} else
		the_prefs = p;
}

void PrefsAddString(const char *name, const char *s)
{
	add_data(name, TYPE_STRING, (void *)s, strlen(s) + 1);
}

void PrefsAddBool(const char *name, bool b)
{
	add_data(name, TYPE_BOOLEAN, &b, sizeof(bool));
}

void PrefsAddInt32(const char *name, int32 val)
{
	add_data(name, TYPE_INT32, &val, sizeof(int32));
}


/*
 *  Replace prefs items
 */

static prefs_node *find_node(const char *name, prefs_type type, int index = 0)
{
	prefs_node *p = the_prefs;
	int i = 0;
	while (p) {
		if ((type == TYPE_ANY || p->type == type) && !strcmp(p->name, name)) {
			if (i == index)
				return p;
			else
				i++;
		}
		p = p->next;
	}
	return NULL;
}

void PrefsReplaceString(const char *name, const char *s, int index)
{
	prefs_node *p = find_node(name, TYPE_STRING, index);
	if (p) {
		free(p->data);
		p->data = strdup(s);
	} else
		add_data(name, TYPE_STRING, (void *)s, strlen(s) + 1);
}

void PrefsReplaceBool(const char *name, bool b)
{
	prefs_node *p = find_node(name, TYPE_BOOLEAN);
	if (p)
		*(bool *)(p->data) = b;
	else
		add_data(name, TYPE_BOOLEAN, &b, sizeof(bool));
}

void PrefsReplaceInt32(const char *name, int32 val)
{
	prefs_node *p = find_node(name, TYPE_INT32);
	if (p)
		*(int32 *)(p->data) = val;
	else
		add_data(name, TYPE_INT32, &val, sizeof(int32));
}


/*
 *  Get prefs items
 */

const char *PrefsFindString(const char *name, int index)
{
	prefs_node *p = find_node(name, TYPE_STRING, index);
	if (p)
		return (char *)(p->data);
	else
		return NULL;
}

extern "C" const char *PrefsFindStringC(const char *name, int index)
{
	return PrefsFindString(name, index);
}

bool PrefsFindBool(const char *name)
{
	prefs_node *p = find_node(name, TYPE_BOOLEAN, 0);
	if (p)
		return *(bool *)(p->data);
	else
		return false;
}

int32 PrefsFindInt32(const char *name)
{
	prefs_node *p = find_node(name, TYPE_INT32, 0);
	if (p)
		return *(int32 *)(p->data);
	else
		return 0;
}

void PrefsForEachString(void (*callback)(const char *name, const char *value, void *user), void *user)
{
	if (!callback) {
		return;
	}
	for (prefs_node *p = the_prefs; p != NULL; p = p->next) {
		if (p->type == TYPE_STRING && p->name && p->data) {
			callback(p->name, static_cast<const char *>(p->data), user);
		}
	}
}


/*
 *  Remove prefs items
 */

void PrefsRemoveItem(const char *name, int index)
{
	prefs_node *p = find_node(name, TYPE_ANY, index);
	if (p) {
		free((void *)p->name);
		free(p->data);
		prefs_node *q = the_prefs;
		if (q == p) {
			the_prefs = p->next;
			delete p;
			return;
		}
		while (q) {
			if (q->next == p) {
				q->next = p->next;
				delete p;
				return;
			}
			q = q->next;
		}
	}
}


/*
 *  Load prefs from stream (utility function for LoadPrefs() implementation)
 */

static bool read_line(FILE *f, std::string &out)
{
	const size_t max_line_len = 65536;
	out.clear();
	int c;
	bool got_any = false;
	bool overflow = false;
	while ((c = getc(f)) != EOF) {
		got_any = true;
		if (c == '\n') {
			break;
		}
		if (out.size() <= max_line_len) {
			out.push_back(static_cast<char>(c));
		} else {
			overflow = true;
		}
	}
	if (ferror(f)) {
		out.clear();
		return false;
	}
	while (!out.empty() && out[out.size() - 1] == '\r') {
		out.resize(out.size() - 1);
	}
	if (overflow || out.size() > max_line_len) {
		if (!out.empty() && out[0] != '#' && out[0] != ';') {
			printf("WARNING: settings line longer than %lu characters ignored\n", static_cast<unsigned long>(max_line_len));
		}
		out.clear();
	}
	size_t nul = out.find('\0');
	if (nul != std::string::npos) {
		out.resize(nul);
	}
	return got_any;
}

void LoadPrefsFromStream(FILE *f)
{
	std::string line;
	while (read_line(f, line)) {
		// Skip empty lines and comments ("#" or ";")
		if (line.empty() || line[0] == '#' || line[0] == ';') {
			continue;
		}

		// Extract keyword and value
		size_t pos = 0;
		while (pos < line.size() && !IsAsciiSpace(line[pos])) {
			pos++;
		}
		std::string keyword_str = line.substr(0, pos);
		while (pos < line.size() && IsAsciiSpace(line[pos])) {
			pos++;
		}
		const char *keyword = keyword_str.c_str();
		const char *value = line.c_str() + pos;
		int32 i = atol(value);

		// Look for keyword first in prefs item list
		const prefs_desc *desc = find_prefs_desc(keyword);
		if (desc == NULL) {
			printf("WARNING: Unknown preferences keyword '%s'\n", keyword);
			continue;
		}

		// Add item to prefs
		switch (desc->type) {
			case TYPE_STRING:
				if (desc->multiple)
					PrefsAddString(keyword, value);
				else
					PrefsReplaceString(keyword, value);
				break;
			case TYPE_BOOLEAN:
				PrefsReplaceBool(keyword, !strcmp(value, "true"));
				break;
			case TYPE_INT32:
				PrefsReplaceInt32(keyword, i);
				break;
			default:
				break;
		}
	}
}


/*
 *  Save settings to stream (utility function for SavePrefs() implementation)
 */

static bool is_volume_pref_key(const char *name)
{
	return !strcmp(name, "disk") || !strcmp(name, "floppy") || !strcmp(name, "cdrom") ||
	       !strcmp(name, "scsidisk") || !strcmp(name, "scsicdrom");
}

static void write_volume_prefs(FILE *f)
{
	for (prefs_node *p = the_prefs; p != NULL; p = p->next) {
		if (p->type == TYPE_STRING && p->name && p->data && is_volume_pref_key(p->name)) {
			fprintf(f, "%s %s\n", p->name, static_cast<const char *>(p->data));
		}
	}
}

static void write_prefs(FILE *f, const prefs_desc *list, bool *wrote_volumes = NULL)
{
	while (list->type != TYPE_ANY) {
		if (wrote_volumes && is_volume_pref_key(list->name)) {
			if (!*wrote_volumes) {
				*wrote_volumes = true;
				write_volume_prefs(f);
			}
			list++;
			continue;
		}
		switch (list->type) {
			case TYPE_STRING: {
				int index = 0;
				const char *str;
				while ((str = PrefsFindString(list->name, index++)) != NULL)
					fprintf(f, "%s %s\n", list->name, str);
				break;
			}
			case TYPE_BOOLEAN:
				fprintf(f, "%s %s\n", list->name, PrefsFindBool(list->name) ? "true" : "false");
				break;
			case TYPE_INT32:
				fprintf(f, "%s %d\n", list->name, PrefsFindInt32(list->name));
				break;
			default:
				break;
		}
		list++;
	}
}

void SavePrefsToStream(FILE *f)
{
	bool wrote_volumes = false;
	write_prefs(f, common_prefs_items, &wrote_volumes);
	write_prefs(f, platform_prefs_items, &wrote_volumes);
}


// Write the current value of one prefs item into the prefs file at path and
// leave the rest of the file as it is (SavePrefs() would also write what the
// emulator itself changed at run time, like detected devices)
template <typename OpenFn>
static bool update_prefs_file_item(OpenFn open_file, const char *name)
{
	const prefs_desc *d = find_prefs_desc(name);
	if (d == NULL) {
		return false;
	}
	prefs_desc item[2] = {*d, {NULL, TYPE_ANY, false, NULL}};

	// Read the file, dropping old lines for `name` and remembering where it went
	size_t len = strlen(name);
	std::vector<std::string> lines;
	size_t insert_pos = std::string::npos;
	FILE *f = open_file(false);
	if (f) {
		std::string line;
		while (read_line(f, line)) {
			bool match = line.compare(0, len, name) == 0 && (line.size() == len || IsAsciiSpace(line[len]));
			if (!match) {
				lines.push_back(std::move(line));
			} else if (insert_pos == std::string::npos) {
				insert_pos = lines.size();
			}
		}
		bool err = ferror(f) != 0;
		fclose(f);
		if (err) {
			return false;
		}
	}
	if (insert_pos == std::string::npos) {
		insert_pos = lines.size();
	}

	if ((f = open_file(true)) == NULL) {
		return false;
	}
	for (size_t i = 0; i < lines.size(); i++) {
		if (i == insert_pos) {
			write_prefs(f, item);
		}
		fprintf(f, "%s\n", lines[i].c_str());
	}
	if (insert_pos == lines.size()) {
		write_prefs(f, item);
	}
	bool ok = !ferror(f);
	if (fclose(f) != 0) {
		ok = false;
	}
	return ok;
}

bool UpdatePrefsFileItem(const char *path, const char *name)
{
	if (path == NULL || path[0] == 0) {
		return false;
	}
	return update_prefs_file_item([path](bool write) {
		return fopen(path, write ? "w" : "r");
	}, name);
}

#ifdef _WIN32
bool UpdatePrefsFileItem(const wchar_t *path, const char *name)
{
	if (path == NULL || path[0] == 0) {
		return false;
	}
	return update_prefs_file_item([path](bool write) {
		return _wfopen(path, write ? L"w" : L"r");
	}, name);
}
#endif
