// scsi_sim.h - Emulated SCSI bus for the Mac OS SCSI Manager 4.3 (SIM)
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef SCSI_SIM_H
#define SCSI_SIM_H

// Open the "scsidisk"/"scsicdrom" images and apply "bootscsi" to XPRAM (before PatchROM())
extern void ScsiSimInit(void);
extern void ScsiSimExit(void);

// True if the ROM's SCSI Manager 4.3 is to be started with our SIM
// (New World or TNT ROM and at least one "scsidisk" or "scsicdrom" image)
extern bool ScsiSimActive(void);

// EMUL_OP handlers
extern void ScsiSimRegister(void);		// after InitSCSIMgr: SCSIRegisterBus
extern uint32 ScsiSimAction(uint32 pb);	// SIMaction(pb, statics); returns MakeCallback or 0
extern void ScsiSimBootOrder(void);		// startup search: the boot device's drives to the front

// The old SCSI Manager calls (_SCSIDispatch, emulated in scsi.cpp) go to the
// same devices (scsi_target.cpp): the old call interface of the SCSI Manager
// 4.3 only reaches SIMs for real SCSI chips. What the emulation doesn't
// handle goes on to the SCSI Manager 4.3's _SCSIDispatch (0 if not active)
extern uint32 ScsiSimOldDispatch(uint16 selector);

#endif
