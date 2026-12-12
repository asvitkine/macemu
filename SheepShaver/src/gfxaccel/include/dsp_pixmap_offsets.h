/*
 *  dsp_pixmap_offsets.h - canonical PixMap field offsets + Mac OS lowmem globals
 *
 *  (C) 2026 Sierra Burkhart (sierra760)
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  DSP_PIXMAP_OFF_* values are the compact PixMap subset used by DSp's
 *  alt-buffer shim. DSP_MAINDEVICE_PIXMAP_OFF_* values are the real QuickDraw
 *  PixMap offsets used to read the live Display Manager-owned MainDevice and
 *  emit real DSp CGrafPorts.
 */
#ifndef DSP_PIXMAP_OFFSETS_H
#define DSP_PIXMAP_OFFSETS_H

// Real QuickDraw PixMap offsets for MainDevice.gdPMap.
#define DSP_MAINDEVICE_PIXMAP_OFF_BASEADDR     0
#define DSP_MAINDEVICE_PIXMAP_OFF_ROWBYTES     4
#define DSP_MAINDEVICE_PIXMAP_OFF_BOUNDS_TOP   6
#define DSP_MAINDEVICE_PIXMAP_OFF_BOUNDS_LEFT  8
#define DSP_MAINDEVICE_PIXMAP_OFF_BOUNDS_BOT  10
#define DSP_MAINDEVICE_PIXMAP_OFF_BOUNDS_RIGHT 12
#define DSP_MAINDEVICE_PIXMAP_OFF_PIXELTYPE   30
#define DSP_MAINDEVICE_PIXMAP_OFF_PIXELSIZE   32
#define DSP_MAINDEVICE_PIXMAP_OFF_CMPCOUNT    34
#define DSP_MAINDEVICE_PIXMAP_OFF_CMPSIZE     36

// GDevice.gdPMap offset (PixMapHandle; 0x14 is int16 gdFlags).
#define GDEVICE_OFF_PMAP    0x16

#endif /* include guard */
