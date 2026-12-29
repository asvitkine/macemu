// usb_uim.h - Paravirtual USB Interface Module (UIM) for Mac OS
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef USB_UIM_H
#define USB_UIM_H

#include <vector>

// Name Registry compatible string matched by the paravirtual USB UIM
static const char USB_UIM_MATCH_NAME[] = "SheepShaver,usb-uim";

// Second result word (r4) of the last 64-bit UIM call
extern uint32 USBUIMResult2;

// Build the PEF 'ndrv' code fragment for the paravirtual USB UIM
extern std::vector<uint8> USBBuildUIMStub(void);

extern uint32 USBUIMCall(uint32 slot, uint32 toc, uint32 ret, uint32 a1, uint32 a2, uint32 a3, uint32 a4, uint32 a5, uint32 a6, uint32 a7, uint32 a8);
extern void USBInterrupt(void);
extern void USBExit(void);

#endif
