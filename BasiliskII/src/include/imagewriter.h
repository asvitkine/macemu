/*
 *  imagewriter.h - Virtual Apple ImageWriter II serial printer
 *
 *  Copyright (C) 2026 Basilisk II / SheepShaver contributors
 *  Licensed under the GNU General Public License v2 or later.
 */

#ifndef IMAGEWRITER_H
#define IMAGEWRITER_H

class SERDPort;

// Returns true if the serial pref value selects the virtual ImageWriter II
// printer ("imagewriter", case-insensitive).
extern bool IsImageWriterSerialSpec(const char *spec);

// Creates a SERDPort implementing a virtual Apple ImageWriter II that
// rasterizes incoming print jobs and opens the host Print dialog.
extern SERDPort *CreateImageWriterSERDPort();

#endif
