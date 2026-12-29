// scsi_target.h - SCSI disks and CD-ROM drives backed by image files
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef SCSI_TARGET_H
#define SCSI_TARGET_H

#include <vector>

const int SCSI_MAX_TARGETS = 7;		// IDs 0..6, the initiator is 7

// A piece of the Mac memory a command transfers data to or from
struct ScsiSegment {
	uint32 addr, len;
};

// Open/close the "scsidisk" and "scsicdrom" images
extern void ScsiTargetInit(void);
extern void ScsiTargetExit(void);

extern int ScsiTargetCount(void);
extern bool ScsiTargetPresent(int id);
extern bool ScsiTargetIsCDROM(int id);

// The device to start up from ("bootscsi"), -1 if none
extern int ScsiTargetBootID(void);
extern void ScsiTargetSaveBootID(int new_id);

// Execute a command; returns the SCSI status (CHECK CONDITION: sense data
// pending, see ScsiTargetSense()) and the number of bytes transferred
extern uint8 ScsiTargetCommand(int id, const uint8 *cdb, int cdb_len, const std::vector<ScsiSegment> &segs, bool data_in, uint32 &transferred);

// Get and clear the pending sense data (18 bytes, fixed format)
extern void ScsiTargetSense(int id, uint8 *sense);

// Old SCSI Manager calls (scsi.cpp): the command with the S/G list of the
// TIB's transfers (host addresses); false if there's no such device
extern bool ScsiTargetOldCommand(int id, int lun, const uint8 *cdb, int cdb_len, bool reading,
                                 int sg_size, uint8 **sg_ptr, uint32 *sg_len, uint16 *stat);

#endif
