/*
 *  vm_bundle.h - Cross-platform VM bundle (.sheepvm / .b2vm) utilities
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

#ifndef VM_BUNDLE_H
#define VM_BUNDLE_H

#include <string>

// Returns true if 'path' ends with a recognized VM bundle extension (.sheepvm, .b2vm).
bool HasVmBundleExtension(const char *path);

// Returns true if 'path' is an existing directory that is a VM bundle:
// either has a recognized bundle extension (.sheepvm, .b2vm) or contains a "prefs" file.
bool IsVmBundleDir(const char *path);

// Resolve a potentially relative path against vmdir.
std::string ResolvePathInBundle(const std::string &vmdir, const std::string &path);

// Canonicalize a VM bundle directory path to an absolute normalized path (safe before chdir).
std::string CanonicalizeVmDir(const char *path);

// Canonicalize 'path', change the process working directory to it (exiting on failure),
// and return a persistent C string pointing to the active VM bundle directory.
const char *EnterVmBundleDir(const char *path);

// Return the active VM bundle directory set by EnterVmBundleDir(), or nullptr if none.
const char *GetActiveVmBundleDir();

// Check if argv[i] is "--vmdir <dir>" or a positional VM bundle directory.
// Consumes matched argv entries (sets them to NULL and advances i for --vmdir),
// canonicalizes the path against the current working directory into *vmdir_out
// without calling chdir(), and returns true. Call EnterVmBundleDir(*vmdir_out)
// once argument parsing completes.
bool TryConsumeVmDirArg(int argc, char **argv, int &i, const char **vmdir_out);

#endif // VM_BUNDLE_H
