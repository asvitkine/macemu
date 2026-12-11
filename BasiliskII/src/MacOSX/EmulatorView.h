/*
 *	EmulatorView.h - Custom NSView for Basilisk II window input & output
 *
 *	$Id$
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

#import <AppKit/NSView.h>


@interface EmulatorView : NSView
{
	CGImageRef			cgImgRep;
	void				*bitmap;
	float				numBytes;

	short				x, y;

	BOOL				drawView,	// Set when the bitmap is all set up
									// and ready to display
						fullScreen;	// Is this Emulator using the whole screen?

	NSRect				displayBox;	// Cached dimensions of the screen

	int					screen_height; // Height of the screen with the key window
}

- (void) benchmark;
- (NSData *) TIFFrep;				// Used for snapshot function

// Enable display of, and drawing into, the view
- (void) readyToDraw: (CGImageRef) image
			  bitmap: (void *) theBitmap
		  imageWidth: (short) width
		 imageHeight: (short) height;

- (void) disableDrawing;
- (void) startedFullScreen: (CGDirectDisplayID) theDisplay;

- (void) blacken;
- (void) clear;

- (short) width;
- (short) height;

- (BOOL) isFullScreen;
- (BOOL) mouseInView: (NSEvent *) event;
- (BOOL) mouseInView;
- (void) fullscreenMouseMove;
- (BOOL) processMouseMove: (NSEvent *) event;

void cgDrawInto(NSRect rect, CGImageRef bitmap);

@end
