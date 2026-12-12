/*
 *  rave_engine.cpp - RAVE engine registration and callbacks
 *
 *  (C) 2026 Sierra Burkhart (sierra760)
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  Implements the three core RAVE engine callbacks:
 *    - NativeEngineGetMethod: returns TVECTs for all 18 engine method tags
 *    - NativeEngineGestalt: responds to all 18 gestalt selectors
 *    - NativeEngineCheckDevice: accepts both memory and GDevice device types
 *
 *  Also implements RaveRegisterEngine() which locates QARegisterEngine
 *  via FindLibSymbol and calls it with our EngineGetMethod TVECT.
 */

#include "sysdeps.h"
#ifdef ENABLE_GFXACCEL
#include "cpu_emulation.h"
#include "macos_util.h"
#include "thunks.h"
#include "rave_engine.h"
#include "rave_renderer.h"
#include "dsp_pixmap_offsets.h"
#include "display_mode_controller.h"
#include "gfx_log.h"

#include <cstring>
#include <cmath>
#include <vector>

static const uint32_t kRaveAdvertisedVendorID = 1u;          // kQAVendor_ATI
static const uint32_t kRaveAdvertisedEngineID = kRaveATIRage128RendererID;
static const uint32_t kRaveAdvertisedRevision = 0x00010000u; // 1.0
static const uint32_t kRaveAdvertisedTextureMemoryBytes = 64u * 1024u * 1024u;
static const uint32_t kRaveAdvertisedVRAMBytes = 32u * 1024u * 1024u;
static inline bool RaveEngineEnableHandledByNative(uint32_t vendorID, uint32_t engineID)
{
	(void)engineID;
	return vendorID == 0xffffffffu || vendorID == kRaveAdvertisedVendorID;
}

// Free list for recycling TQADrawContext Mac addresses.
// SheepMem::ReserveProc is a permanent bump allocator -- without recycling,
// apps that create/destroy contexts every frame (e.g. RAVE Bench) exhaust
// the 512KB SheepMem region and corrupt PPC memory, causing hangs.
static std::vector<uint32> rave_ctx_free_list;

void RaveRecycleDrawContextAddr(uint32_t addr)
{
	if (addr == 0 || !SheepMem::Contains(addr)) {
		return;
	}
	for (uint32 existing : rave_ctx_free_list) {
		if (existing == addr) {
			return;
		}
	}
	rave_ctx_free_list.push_back(addr);
}

// TQAEngineMethodTag values (0-17)
// These are the tags passed to EngineGetMethod by the RAVE manager.
// Order MUST match the DDK's TQAEngineMethodTag enum in RAVESystem.h exactly.
//
// IMPORTANT: GetMethod and MethodNameToIndex are NOT in this enum.
// GetMethod is the callback passed to QARegisterEngine (our dedicated sub-opcode 118 TVECT).
// MethodNameToIndex is also not queried via EngineGetMethod.
enum {
	kQADrawPrivateNew = 0,
	kQADrawPrivateDelete,        // 1
	kQAEngineCheckDevice,        // 2  (DDK: kQAEngineCheckDevice = 2)
	kQAEngineGestalt,            // 3  (DDK: kQAEngineGestalt = 3)
	kQATextureNew,               // 4
	kQATextureDetach,            // 5
	kQATextureDelete,            // 6
	kQABitmapNew,                // 7
	kQABitmapDetach,             // 8
	kQABitmapDelete,             // 9
	kQAColorTableNew,            // 10
	kQAColorTableDelete,         // 11
	kQATextureBindColorTable,    // 12
	kQABitmapBindColorTable,     // 13
	kQAAccessTexture,            // 14
	kQAAccessTextureEnd,         // 15
	kQAAccessBitmap,             // 16
	kQAAccessBitmapEnd,          // 17
	kQAEngineMethodTagCount = 18
};

// TQAGestaltSelector values (0-17)
enum {
	kQAGestalt_OptionalFeatures = 0,
	kQAGestalt_FastFeatures,
	kQAGestalt_VendorID,
	kQAGestalt_EngineID,
	kQAGestalt_Revision,
	kQAGestalt_ASCIINameLength,
	kQAGestalt_ASCIIName,
	kQAGestalt_TextureMemory,
	kQAGestalt_FastTextureMemory,
	kQAGestalt_DrawContextPixelTypesAllowed,
	kQAGestalt_DrawContextPixelTypesPreferred,
	kQAGestalt_TexturePixelTypesAllowed,
	kQAGestalt_TexturePixelTypesPreferred,
	kQAGestalt_BitmapPixelTypesAllowed,
	kQAGestalt_BitmapPixelTypesPreferred,
	kQAGestalt_OptionalFeatures2,
	kQAGestalt_MultiTextureMax,
	kQAGestalt_NumSelectors
};

static void RaveLogDeviceSummary(const char *label, uint32 device)
{
#if !ACCEL_LOGGING_ENABLED
	(void)label;
	(void)device;
	return;
#else
	if (device == 0) {
		RAVE_LOG("%s: device=NULL", label);
		return;
	}

	uint32 deviceType = ReadMacInt32(device + kRaveDeviceOff_Type);
	if (deviceType == kRaveDeviceTypeMemory) {
		uint32 rowBytes  = ReadMacInt32(device + kRaveDeviceOff_MemoryRowBytes);
		uint32 pixelType = ReadMacInt32(device + kRaveDeviceOff_MemoryPixelType);
		uint32 width     = ReadMacInt32(device + kRaveDeviceOff_MemoryWidth);
		uint32 height    = ReadMacInt32(device + kRaveDeviceOff_MemoryHeight);
		uint32 baseAddr  = ReadMacInt32(device + kRaveDeviceOff_MemoryBaseAddr);
		RAVE_LOG("%s: device=0x%08x type=%s rowBytes=%u pixelType=%u "
				 "size=%ux%u baseAddr=0x%08x",
				 label, device, RaveDeviceTypeName(deviceType),
				 rowBytes, pixelType, width, height, baseAddr);
	} else if (deviceType == kRaveDeviceTypeGDevice) {
		uint32 gdevice = ReadMacInt32(device + kRaveDeviceOff_GDeviceHandle);
		RAVE_LOG("%s: device=0x%08x type=%s gDevice=0x%08x",
				 label, device, RaveDeviceTypeName(deviceType), gdevice);
		if (gdevice != 0) {
			uint32 gdevicePtr = ReadMacInt32(gdevice);
			uint32 pixMapH = gdevicePtr != 0
				? ReadMacInt32(gdevicePtr + GDEVICE_OFF_PMAP)
				: 0;
			uint32 pixMapPtr = pixMapH != 0 ? ReadMacInt32(pixMapH) : 0;
			if (pixMapPtr != 0) {
				uint32 baseAddr = ReadMacInt32(
					pixMapPtr + DSP_MAINDEVICE_PIXMAP_OFF_BASEADDR);
				uint16 rbRaw = (uint16)ReadMacInt16(
					pixMapPtr + DSP_MAINDEVICE_PIXMAP_OFF_ROWBYTES);
				int16 top = (int16)ReadMacInt16(
					pixMapPtr + DSP_MAINDEVICE_PIXMAP_OFF_BOUNDS_TOP);
				int16 left = (int16)ReadMacInt16(
					pixMapPtr + DSP_MAINDEVICE_PIXMAP_OFF_BOUNDS_LEFT);
				int16 bottom = (int16)ReadMacInt16(
					pixMapPtr + DSP_MAINDEVICE_PIXMAP_OFF_BOUNDS_BOT);
				int16 right = (int16)ReadMacInt16(
					pixMapPtr + DSP_MAINDEVICE_PIXMAP_OFF_BOUNDS_RIGHT);
				uint16 pixelType = (uint16)ReadMacInt16(
					pixMapPtr + DSP_MAINDEVICE_PIXMAP_OFF_PIXELTYPE);
				uint16 pixelSize = (uint16)ReadMacInt16(
					pixMapPtr + DSP_MAINDEVICE_PIXMAP_OFF_PIXELSIZE);
				uint16 cmpCount = (uint16)ReadMacInt16(
					pixMapPtr + DSP_MAINDEVICE_PIXMAP_OFF_CMPCOUNT);
				uint16 cmpSize = (uint16)ReadMacInt16(
					pixMapPtr + DSP_MAINDEVICE_PIXMAP_OFF_CMPSIZE);
				RAVE_LOG("%s: GDevice ptr=0x%08x pixMapH=0x%08x "
						 "pixMap=0x%08x baseAddr=0x%08x rbRaw=0x%04x "
						 "rb=%u bounds=%d,%d,%d,%d pixelType=0x%04x "
						 "pixelSize=%u cmpCount=%u cmpSize=%u",
						 label, gdevicePtr, pixMapH, pixMapPtr, baseAddr,
						 rbRaw, (unsigned)(rbRaw & 0x3FFFu),
						 (int)top, (int)left, (int)bottom, (int)right,
						 pixelType, pixelSize, cmpCount, cmpSize);
			} else {
				RAVE_LOG("%s: GDevice ptr=0x%08x pixMapH=0x%08x "
						 "pixMap=NULL", label, gdevicePtr, pixMapH);
			}
		}
	} else {
		RAVE_LOG("%s: device=0x%08x type=%s(%u)",
				 label, device, RaveDeviceTypeName(deviceType), deviceType);
	}
#endif
}

// kQAOptional_* feature flags (RAVE 1.6)
// Bit assignments MUST match DDK RAVE.h exactly.
enum {
	kQAOptional_DeepZ               = (1 << 0),
	kQAOptional_Texture             = (1 << 1),
	kQAOptional_TextureHQ           = (1 << 2),
	kQAOptional_TextureColor        = (1 << 3),
	kQAOptional_Blend               = (1 << 4),
	kQAOptional_BlendAlpha          = (1 << 5),
	kQAOptional_Antialias           = (1 << 6),
	kQAOptional_ZSorted             = (1 << 7),
	kQAOptional_PerspectiveZ        = (1 << 8),
	kQAOptional_OpenGL              = (1 << 9),   // Extended GL features
	kQAOptional_NoClear             = (1 << 10),  // Engine doesn't clear before draw
	kQAOptional_CSG                 = (1 << 11),  // Constructive solid geometry
	kQAOptional_BoundToDevice       = (1 << 12),  // Tightly bound to GDevice
	kQAOptional_CL4                 = (1 << 13),
	kQAOptional_CL8                 = (1 << 14),
	kQAOptional_BufferComposite     = (1 << 15),  // Composite with initial buffer
	kQAOptional_NoDither            = (1 << 16),  // Can draw with no dithering
	kQAOptional_FogAlpha            = (1 << 17),
	kQAOptional_FogDepth            = (1 << 18),
	kQAOptional_MultiTextures       = (1 << 19),
	kQAOptional_MipmapBias          = (1 << 20),
	kQAOptional_ChannelMask         = (1 << 21),
	kQAOptional_ZBufferMask         = (1 << 22),
	kQAOptional_AlphaTest           = (1 << 23),
	kQAOptional_AccessTexture       = (1 << 24),
	kQAOptional_AccessBitmap        = (1 << 25),
	kQAOptional_AccessDrawBuffer    = (1 << 26),
	kQAOptional_AccessZBuffer       = (1 << 27),
	kQAOptional_ClearDrawBuffer     = (1 << 28),
	kQAOptional_ClearZBuffer        = (1 << 29),
	kQAOptional_OffscreenDrawContexts = (1 << 30)
};

// kQAOptional2_* feature flags (RAVE 1.6)
// Bit assignments MUST match DDK RAVE 1.6 Specification exactly.
enum {
	kQAOptional2_TextureDrawContexts = (1 << 1),
	kQAOptional2_BitmapDrawContexts  = (1 << 2),
	kQAOptional2_Busy                = (1 << 3),
	kQAOptional2_SwapBuffers         = (1 << 4),
	kQAOptional2_Chromakey           = (1 << 5),
	kQAOptional2_NonRelocatable      = (1 << 6),
	kQAOptional2_NoCopy              = (1 << 7),
	kQAOptional2_PriorityBits        = (1 << 8),
	kQAOptional2_FlipOrigin          = (1 << 9),
	kQAOptional2_BitmapScale         = (1 << 10),
	kQAOptional2_DrawContextScale    = (1 << 11),
	kQAOptional2_DrawContextNonRelocatable = (1 << 12)
};

// OptionalFeatures bitmask matching DDK RAVE.h bit assignments.
// kQAOptional_PerspectiveZ is omitted because depth is submitted as raw z.
static const uint32 kAllOptionalFeatures =
	kQAOptional_DeepZ | kQAOptional_Texture | kQAOptional_TextureHQ |
	kQAOptional_TextureColor | kQAOptional_Blend | kQAOptional_BlendAlpha |
	kQAOptional_Antialias | kQAOptional_ZSorted |
	kQAOptional_CL4 | kQAOptional_CL8 |
#if defined(GFXACCEL_USE_OPENGL)
	// The GL overlay is composited into the emulated display at RenderEnd.
	// Descent II 6500 OEM requires this RAVE 1.6 capability (bit 15) when
	// selecting an engine.  Do not advertise PerspectiveZ here: the game does
	// not require it, and the renderer does not implement RAVE's inverse-W
	// depth convention.
	kQAOptional_BufferComposite |
#endif
	kQAOptional_FogAlpha | kQAOptional_FogDepth | kQAOptional_MultiTextures |
	kQAOptional_MipmapBias | kQAOptional_ChannelMask | kQAOptional_ZBufferMask |
	kQAOptional_AlphaTest | kQAOptional_AccessTexture | kQAOptional_AccessBitmap |
	kQAOptional_AccessDrawBuffer | kQAOptional_AccessZBuffer |
	kQAOptional_ClearDrawBuffer | kQAOptional_ClearZBuffer | // OffscreenDrawContexts removed (not implemented)
	kQAOptional_OpenGL;  // GL tags 100-153 are stored/retrieved via Set/GetInt - games rely on this for scissor, blend, wrap

// OptionalFeatures2 bitmask -- only advertise what we support.
// Bit assignments now match DDK RAVE 1.6 Specification exactly.
static const uint32 kAllOptionalFeatures2 =
	kQAOptional2_TextureDrawContexts | kQAOptional2_BitmapDrawContexts |
	kQAOptional2_Busy | kQAOptional2_SwapBuffers |
	kQAOptional2_PriorityBits |  // kQAOptional2_PriorityBits advertised correctly; priority extraction fixed. Test: RAVEABITests.testKQAFast_bitPositions_matchSpec
	kQAOptional2_BitmapScale;

// kQAFast_* bit positions verified against RAVE.h. Test: RAVEABITests.testKQAFast_bitPositions_matchSpec
// These are NOT aliases. Per RAVE.h, kQAFast_xxx has its own bit namespace.
enum {
	kQAFast_None            = 0,
	kQAFast_Line            = (1 << 0),
	kQAFast_Gouraud         = (1 << 1),
	kQAFast_Texture         = (1 << 2),
	kQAFast_TextureHQ       = (1 << 3),
	kQAFast_Blend           = (1 << 4),
	kQAFast_Antialiasing    = (1 << 5),
	kQAFast_ZSorted         = (1 << 6),
	kQAFast_CL4             = (1 << 7),
	kQAFast_CL8             = (1 << 8),
	kQAFast_FogAlpha        = (1 << 9),
	kQAFast_FogDepth        = (1 << 10),
	kQAFast_MultiTextures   = (1 << 11),
	kQAFast_BitmapScale     = (1 << 12),
	kQAFast_DrawContextScale = (1 << 13)
};

// The GPU backend accelerates all advertised features, so all kQAFast bits are set.
static const uint32 kAllFastFeatures =
	kQAFast_Line | kQAFast_Gouraud | kQAFast_Texture | kQAFast_TextureHQ |
	kQAFast_Blend | kQAFast_Antialiasing | kQAFast_ZSorted |
	kQAFast_CL4 | kQAFast_CL8 |
	kQAFast_FogAlpha | kQAFast_FogDepth | kQAFast_MultiTextures |
	kQAFast_BitmapScale;

// Resource handle table -- 1-based handles (same pattern as draw context table)
static RaveResourceEntry rave_resource_table[RAVE_MAX_RESOURCES] = {};

// Resource objects are opaque to the guest. Store their table handle in the
// object word so lookup is a validated direct array access, not a scan of up
// to 4096 entries on every texture bind/delete.
static const uint32_t kRaveResourceToken = 0x52000000u;

// Per-hook patch info for unpatch-call-repatch chaining
struct RaveHookPatchInfo {
	uint32_t orig_tvect;
	uint32_t orig_code;
	uint32_t saved_instr[4];
	uint32_t hook_instr[4];
	bool     active;
};
static RaveHookPatchInfo rave_hook_patches[RAVE_NUM_HOOKED_APIS] = {};
static bool RaveInstallHooks(void);

static void WritePatchedInstructions(uint32_t addr, const uint32_t instr[4])
{
	for (int j = 0; j < 4; j++) {
		WriteMacInt32(addr + j * 4, instr[j]);
	}
#if EMULATED_PPC
	FlushCodeCache(addr, addr + 16);
#endif
}

//  RaveChainToOriginal - safely chain to original function via unpatch-call-repatch
static uint32_t RaveChainToOriginal(int hook_index, int nargs, uint32_t const *args, uint32_t fallback)
{
	RaveHookPatchInfo &info = rave_hook_patches[hook_index];
	if (!info.active || info.orig_tvect == 0) {
		return fallback;
	}

	WritePatchedInstructions(info.orig_code, info.saved_instr);

	uint32_t result;
	switch (nargs) {
	case 1:
		result = call_macos1(info.orig_tvect, args[0]);
		break;
	case 2:
		result = call_macos2(info.orig_tvect, args[0], args[1]);
		break;
	case 3:
		result = call_macos3(info.orig_tvect, args[0], args[1], args[2]);
		break;
	case 4:
		result = call_macos4(info.orig_tvect, args[0], args[1], args[2], args[3]);
		break;
	case 5:
		result = call_macos5(info.orig_tvect, args[0], args[1], args[2], args[3], args[4]);
		break;
	case 6:
		result = call_macos6(info.orig_tvect, args[0], args[1], args[2], args[3], args[4], args[5]);
		break;
	default:
		RAVE_LOG("CHAIN: unsupported nargs=%d", nargs);
		result = kQANoErr;
		break;
	}

	WritePatchedInstructions(info.orig_code, info.hook_instr);
	return result;
}

static std::vector<uint32_t> g_rave_mac_addr_free_list;

uint32_t RaveResourceAlloc(RaveResourceType type)
{
	for (int i = 0; i < RAVE_MAX_RESOURCES; i++) {
		if (rave_resource_table[i].type == kRaveResourceFree) {
			// Zero entire entry before populating
			memset(&rave_resource_table[i], 0, sizeof(RaveResourceEntry));
			rave_resource_table[i].type = type;
			// Reuse a recycled 4-byte SheepMem slot or allocate a new one
			uint32_t mac_addr = 0;
			if (!g_rave_mac_addr_free_list.empty()) {
				mac_addr = g_rave_mac_addr_free_list.back();
				g_rave_mac_addr_free_list.pop_back();
			} else {
				mac_addr = SheepMem::ReserveProc(4);
			}
			if (mac_addr == 0) {
				rave_resource_table[i].type = kRaveResourceFree;
				RAVE_LOG("SheepMem exhausted in RaveResourceAlloc");
				return 0;
			}
			rave_resource_table[i].mac_addr = mac_addr;
			const uint32_t handle = (uint32_t)(i + 1);
			WriteMacInt32(mac_addr, kRaveResourceToken |
						  ((uint32_t)type << 16) | handle);
			return (uint32_t)(i + 1);  // 1-based handle
		}
	}
	RAVE_LOG("resource table full (%d slots)", RAVE_MAX_RESOURCES);
	return 0;
}

// RaveResourceFree releases:
// (1) GPU texture via RaveReleaseTexture
// (2) CPU pixel buffer via Mac_sysfree
// (3) Original indexed pixel data via delete[]
// (4) CLUT data via delete[]
// (5) memset zeroes entry to kRaveResourceFree
static bool RaveResourceFreeInternal(uint32_t handle, bool freeGuestMem)
{
	if (handle == 0 || handle > RAVE_MAX_RESOURCES) {
		return false;
	}
	RaveResourceEntry *entry = &rave_resource_table[handle - 1];
	if (entry->type == kRaveResourceFree) {
		return false;
	}

	if (entry->gpu_texture != NULL) {
		RaveReleaseTexture(entry->gpu_texture);
	}
	if (freeGuestMem && entry->cpu_pixel_mac_addr != 0) {
		Mac_sysfree(entry->cpu_pixel_mac_addr);
	}
	delete[] entry->original_pixels;
	delete[] entry->clut_data;
	if (entry->mac_addr != 0) {
		WriteMacInt32(entry->mac_addr, 0);
		g_rave_mac_addr_free_list.push_back(entry->mac_addr);
	}
	memset(entry, 0, sizeof(RaveResourceEntry));
	return true;
}

bool RaveResourceFree(uint32_t handle)
{
	return RaveResourceFreeInternal(handle, true);
}

RaveResourceEntry *RaveResourceGet(uint32_t handle)
{
	if (handle == 0 || handle > RAVE_MAX_RESOURCES) {
		return NULL;
	}
	RaveResourceEntry *entry = &rave_resource_table[handle - 1];
	if (entry->type == kRaveResourceFree) {
		return NULL;
	}
	return entry;
}

uint32_t RaveResourceFindByAddr(uint32_t mac_addr)
{
	if (!SheepMem::Contains(mac_addr) || (mac_addr & 3u) != 0) {
		return 0;
	}
	const uint32_t token = ReadMacInt32(mac_addr);
	const uint32_t handle = token & 0xffffu;
	const uint32_t type = (token >> 16) & 0xffu;
	if ((token & 0xff000000u) != kRaveResourceToken || handle == 0 ||
		handle > RAVE_MAX_RESOURCES || type == kRaveResourceFree) {
		return 0;
	}
	const RaveResourceEntry &entry = rave_resource_table[handle - 1];
	return entry.mac_addr == mac_addr && (uint32_t)entry.type == type
		? handle : 0;
}

//  Pixel format conversion functions
//
//  Convert from Mac big-endian pixel data to BGRA8.
//  All functions read from Mac address space via ReadMacInt* and write
//  to a native heap buffer.

// Convert ARGB32 / RGB32 (big-endian Mac) -> BGRA8.
static void ConvertXRGB32(uint32 srcAddr, uint8_t *dst, uint32_t width, uint32_t height,
						  uint32_t rowBytes, bool hasAlpha)
{
	for (uint32_t y = 0; y < height; y++) {
		uint32 rowAddr = srcAddr + y * rowBytes;
		for (uint32_t x = 0; x < width; x++) {
			uint32_t v = ReadMacInt32(rowAddr + x * 4);
			uint32_t idx = (y * width + x) * 4;
			dst[idx + 0] = v & 0xFF;
			dst[idx + 1] = (v >> 8) & 0xFF;
			dst[idx + 2] = (v >> 16) & 0xFF;
			dst[idx + 3] = hasAlpha ? ((v >> 24) & 0xFF) : 0xFF;
		}
	}
}

// ReadMacInt16 returns host-endian. 1-bit A(15), 5-bit R(14:10) G(9:5) B(4:0).
// 5->8 expansion via (x<<3)|(x>>2) correct. 1-bit alpha: 0->0x00, 1->0xFF. BGRA8 output correct.
static void BleedARGB16TransparentEdges(uint8_t *dst, uint32_t width,
										uint32_t height)
{
	if (!dst || width == 0 || height == 0) {
		return;
	}

	// RGB below a zero alpha bit is invisible with point sampling, but enters
	// bilinear samples along a cutout edge. MechWarrior 2's ARGB1555 sprites
	// retain unrelated RGB in most transparent texels, producing a light
	// fringe. Replace only transparent texels adjacent to opaque coverage with
	// the average visible edge color. Alpha is unchanged, and only original
	// opaque neighbors participate, so this cannot grow the visible mask.
	for (uint32_t y = 0; y < height; y++) {
		for (uint32_t x = 0; x < width; x++) {
			const uint32_t index = (y * width + x) * 4;
			if (dst[index + 3] != 0) {
				continue;
			}

			uint32_t sum_b = 0, sum_g = 0, sum_r = 0, count = 0;
			const uint32_t y0 = y > 0 ? y - 1 : y;
			const uint32_t y1 = y + 1 < height ? y + 1 : y;
			const uint32_t x0 = x > 0 ? x - 1 : x;
			const uint32_t x1 = x + 1 < width ? x + 1 : x;
			for (uint32_t ny = y0; ny <= y1; ny++) {
				for (uint32_t nx = x0; nx <= x1; nx++) {
					const uint32_t neighbor = (ny * width + nx) * 4;
					if (dst[neighbor + 3] == 0) {
						continue;
					}
					sum_b += dst[neighbor + 0];
					sum_g += dst[neighbor + 1];
					sum_r += dst[neighbor + 2];
					count++;
				}
			}
			if (count != 0) {
				dst[index + 0] = (uint8_t)(sum_b / count);
				dst[index + 1] = (uint8_t)(sum_g / count);
				dst[index + 2] = (uint8_t)(sum_r / count);
			}
		}
	}
}

static void ConvertXRGB16(uint32 srcAddr, uint8_t *dst, uint32_t width, uint32_t height,
						  uint32_t rowBytes, bool hasAlpha)
{
	for (uint32_t y = 0; y < height; y++) {
		uint32 rowAddr = srcAddr + y * rowBytes;
		for (uint32_t x = 0; x < width; x++) {
			uint16_t val = (uint16_t)ReadMacInt16(rowAddr + x * 2);
			uint8_t r = (val >> 10) & 0x1F;
			uint8_t g = (val >> 5) & 0x1F;
			uint8_t b = val & 0x1F;
			uint32_t idx = (y * width + x) * 4;
			dst[idx + 0] = (b << 3) | (b >> 2);
			dst[idx + 1] = (g << 3) | (g >> 2);
			dst[idx + 2] = (r << 3) | (r >> 2);
			dst[idx + 3] = (!hasAlpha || (val & 0x8000)) ? 0xFF : 0x00;
		}
	}
	if (hasAlpha) {
		BleedARGB16TransparentEdges(dst, width, height);
	}
}

// R(7:5)=3 bits, G(4:2)=3 bits, B(1:0)=2 bits.
// 3->8 expansion: (r3<<5)|(r3<<2)|(r3>>1). 2->8 expansion: (b2<<6)|(b2<<4)|(b2<<2)|b2. Alpha 0xFF. Correct.
// ConvertRGB8_332: 8bpp, R=7:5, G=4:2, B=1:0
static void ConvertRGB8_332(uint32 srcAddr, uint8_t *dst, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	for (uint32_t y = 0; y < height; y++) {
		uint32 rowAddr = srcAddr + y * rowBytes;
		for (uint32_t x = 0; x < width; x++) {
			uint8_t val = ReadMacInt8(rowAddr + x);
			uint8_t r3 = (val >> 5) & 0x07;
			uint8_t g3 = (val >> 2) & 0x07;
			uint8_t b2 = val & 0x03;
			// Expand to 8-bit: replicate high bits into low bits
			uint8_t r8 = (r3 << 5) | (r3 << 2) | (r3 >> 1);
			uint8_t g8 = (g3 << 5) | (g3 << 2) | (g3 >> 1);
			uint8_t b8 = (b2 << 6) | (b2 << 4) | (b2 << 2) | b2;
			uint32_t idx = (y * width + x) * 4;
			dst[idx + 0] = b8;
			dst[idx + 1] = g8;
			dst[idx + 2] = r8;
			dst[idx + 3] = 0xFF;  // No alpha channel
		}
	}
}

// ReadMacInt16 -> A(15:12) R(11:8) G(7:4) B(3:0), 4->8 expansion via (n<<4)|n. Correct.
// ConvertARGB16_4444: 16bpp, A=15:12, R=11:8, G=7:4, B=3:0
static void ConvertARGB16_4444(uint32 srcAddr, uint8_t *dst, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	for (uint32_t y = 0; y < height; y++) {
		uint32 rowAddr = srcAddr + y * rowBytes;
		for (uint32_t x = 0; x < width; x++) {
			uint16_t val = (uint16_t)ReadMacInt16(rowAddr + x * 2);
			uint8_t a4 = (val >> 12) & 0x0F;
			uint8_t r4 = (val >> 8) & 0x0F;
			uint8_t g4 = (val >> 4) & 0x0F;
			uint8_t b4 = val & 0x0F;
			// Expand 4-bit to 8-bit: replicate nibble
			uint32_t idx = (y * width + x) * 4;
			dst[idx + 0] = (b4 << 4) | b4;
			dst[idx + 1] = (g4 << 4) | g4;
			dst[idx + 2] = (r4 << 4) | r4;
			dst[idx + 3] = (a4 << 4) | a4;
		}
	}
}

// Convert I8 (8bpp) or AI16_88 (16bpp, A=15:8 I=7:0) -> BGRA8.
static void ConvertIntensity(uint32 srcAddr, uint8_t *dst, uint32_t width, uint32_t height,
							 uint32_t rowBytes, bool hasAlpha)
{
	for (uint32_t y = 0; y < height; y++) {
		uint32 rowAddr = srcAddr + y * rowBytes;
		for (uint32_t x = 0; x < width; x++) {
			uint8_t i, a;
			if (hasAlpha) {
				uint16_t val = (uint16_t)ReadMacInt16(rowAddr + x * 2);
				a = (val >> 8) & 0xFF;
				i = val & 0xFF;
			} else {
				i = ReadMacInt8(rowAddr + x);
				a = 0xFF;
			}
			uint32_t idx = (y * width + x) * 4;
			dst[idx + 0] = i;
			dst[idx + 1] = i;
			dst[idx + 2] = i;
			dst[idx + 3] = a;
		}
	}
}

static void ConvertAlpha1(uint32 srcAddr, uint8_t *dst, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	for (uint32_t row = 0; row < height; row++) {
		uint32 rowaddress = srcAddr + row * rowBytes;
		uint8_t *destinationrow = dst + row * width * 4;
		uint8_t alphabits = 0;
		for (uint32_t column = 0; column < width; column++) {
			if ((column & 7) == 0) {
				alphabits = ReadMacInt8(rowaddress + (column >> 3));
			}
			destinationrow[column * 4 + 0] = 0xFF;
			destinationrow[column * 4 + 1] = 0xFF;
			destinationrow[column * 4 + 2] = 0xFF;
			destinationrow[column * 4 + 3] = (uint8_t)(0 - (alphabits >> 7));
			alphabits = (uint8_t)(alphabits << 1);
		}
	}
}

// Generate mip levels by box-downsampling the level-0 BGRA8 image and upload each.
// Replaces reading the app's per-mip TQAImages: UT (and likely others) don't supply a
// full, valid mip chain at the level count we compute, so those reads returned
// garbage/black -> black high-mips -> distant/minified surfaces sample black -> the
// "black world geometry" bug (RAVE diag green-probe confirmed far fragments rasterize
// but output black). A 2x2 average from the known-good level 0 yields correct RGB *and*
// alpha at every level (also fixes UT's 1-bit ARGB16 mips dropping the alpha bit, which
// was the see-through artifact). Deterministic box-filter mip generation on CPU.
void RaveUploadGeneratedMips(void *gpuTexture, const uint8_t *level0,
							 uint32_t w, uint32_t h, uint32_t mipLevels)
{
	if (!gpuTexture || mipLevels <= 1 || !level0) {
		return;
	}

	uint32_t sw = w, sh = h;
	const uint8_t *src = level0;       // level 0 is caller-owned; never freed here
	uint8_t *prevOwned = NULL;      // owned downsampled buffers for levels >= 1

	// One pass break for the whole chain, not one per level (D-R-4).

	for (uint32_t level = 1; level < mipLevels; level++) {
		uint32_t dw = (sw > 1) ? sw / 2 : 1;
		uint32_t dh = (sh > 1) ? sh / 2 : 1;
		uint8_t *dst = new uint8_t[(size_t)dw * dh * 4];

		for (uint32_t y = 0; y < dh; y++) {
			uint32_t y0 = y * 2;
			uint32_t y1 = (y0 + 1 < sh) ? y0 + 1 : y0;
			for (uint32_t x = 0; x < dw; x++) {
				uint32_t x0 = x * 2;
				uint32_t x1 = (x0 + 1 < sw) ? x0 + 1 : x0;
				const uint8_t *p00 = &src[(y0 * sw + x0) * 4];
				const uint8_t *p01 = &src[(y0 * sw + x1) * 4];
				const uint8_t *p10 = &src[(y1 * sw + x0) * 4];
				const uint8_t *p11 = &src[(y1 * sw + x1) * 4];
				uint8_t *d = &dst[(y * dw + x) * 4];
				for (int c = 0; c < 4; c++) {
					d[c] = (uint8_t)(((uint32_t)p00[c] + p01[c] + p10[c] + p11[c]) >> 2);
				}
			}
		}

		RaveUploadMipLevel(gpuTexture, level, dw, dh, dst, dw * 4);

		if (prevOwned) {
			delete[] prevOwned;
		}
		prevOwned = dst;
		src = dst;
		sw = dw;
		sh = dh;
	}

	RaveTextureUploadBatchEnd();

	if (prevOwned) {
		delete[] prevOwned;
	}
}


// Expand CL8 / CL4 / ACL16_88 indexed pixels from a native buffer through a CLUT.
static void RaveExpandIndexedPixels(uint32_t pixelType, const uint8_t *src, uint8_t *dst,
									uint32_t w, uint32_t h, uint32_t rowBytes,
									const uint32_t *clut, uint32_t clutCount)
{
	if (!src || !clut || clutCount == 0) {
		return;
	}
	for (uint32_t y = 0; y < h; y++) {
		const uint32_t rowOff = y * rowBytes;
		for (uint32_t x = 0; x < w; x++) {
			uint8_t idx = 0;
			uint8_t alphaOverride = 0;
			bool hasAlphaOverride = false;
			if (pixelType == kQAPixel_CL8) {
				idx = src[rowOff + x];
			} else if (pixelType == kQAPixel_ACL16_88) {
				alphaOverride = src[rowOff + x * 2];
				idx = src[rowOff + x * 2 + 1];
				hasAlphaOverride = true;
			} else { // kQAPixel_CL4
				uint8_t byte = src[rowOff + x / 2];
				idx = (x & 1) ? (byte & 0x0F) : ((byte >> 4) & 0x0F);
			}
			if (idx >= clutCount) {
				idx = 0;
			}
			uint32_t bgra = clut[idx];
			uint32_t dstIdx = (y * w + x) * 4;
			memcpy(&dst[dstIdx], &bgra, 4);
			if (hasAlphaOverride) {
				dst[dstIdx + 3] = alphaOverride;
			}
		}
	}
}

static inline uint8_t clamp_u8(int v)
{
	return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// BT.601 YUYV-to-BGRA converter (YUVS: unsigned UV, YUVU: signed UV).
static void ConvertYUV(uint32 srcAddr, uint8_t *dst,
					   uint32_t width, uint32_t height, uint32_t rowBytes, bool signedUV)
{
	if (width > 0 && rowBytes < ((width + 1u) & ~1u) * 2u) {
		memset(dst, 0, (size_t)width * height * 4);
		return;
	}
	for (uint32_t y = 0; y < height; y++) {
		uint32 rowAddr = srcAddr + y * rowBytes;
		for (uint32_t x = 0; x < width; x += 2) {
			uint8_t Y0 = ReadMacInt8(rowAddr + x * 2 + 0);
			uint8_t U  = ReadMacInt8(rowAddr + x * 2 + 1);
			uint8_t Y1 = ReadMacInt8(rowAddr + x * 2 + 2);
			uint8_t V  = ReadMacInt8(rowAddr + x * 2 + 3);

			int cr = signedUV ? (int)(int8_t)V : (int)V - 128;
			int cb = signedUV ? (int)(int8_t)U : (int)U - 128;
			for (int p = 0; p < 2; p++) {
				if (x + p >= width) {
					break;
				}
				int Yp = (p == 0) ? Y0 : Y1;
				int r = Yp + (int)(1.402f * cr);
				int g = Yp - (int)(0.344f * cb) - (int)(0.714f * cr);
				int b = Yp + (int)(1.772f * cb);
				uint32_t idx = (y * width + x + p) * 4;
				dst[idx + 0] = clamp_u8(b);
				dst[idx + 1] = clamp_u8(g);
				dst[idx + 2] = clamp_u8(r);
				dst[idx + 3] = 0xFF;
			}
		}
	}
}


//  ConvertPixels - dispatch to the appropriate pixel conversion function
//  Returns true if conversion was performed (direct format), false if indexed (needs CLUT).
bool ConvertPixels(uint32_t pixelType, uint32 srcAddr, uint8_t *dst,
						  uint32_t width, uint32_t height, uint32_t rowBytes)
{
	bool converted = true;
	switch (pixelType) {
		case kQAPixel_ARGB32:
		case kQATIPixel_ARGB8:
			ConvertXRGB32(srcAddr, dst, width, height, rowBytes, true);
			break;
		case kQAPixel_RGB32:
			ConvertXRGB32(srcAddr, dst, width, height, rowBytes, false);
			break;
		case kQAPixel_ARGB16:
			ConvertXRGB16(srcAddr, dst, width, height, rowBytes, true);
			break;
		case kQAPixel_RGB16:
			ConvertXRGB16(srcAddr, dst, width, height, rowBytes, false);
			break;
		case kQAPixel_RGB8_332:
			ConvertRGB8_332(srcAddr, dst, width, height, rowBytes);
			break;
		case kQAPixel_ARGB16_4444:
		case kQATIPixel_RGB4444:
		case kQATIPixel_ARGB4444:
			ConvertARGB16_4444(srcAddr, dst, width, height, rowBytes);
			break;
		case kQAPixel_I8:
			ConvertIntensity(srcAddr, dst, width, height, rowBytes, false);
			break;
		case kQAPixel_AI16_88:
			ConvertIntensity(srcAddr, dst, width, height, rowBytes, true);
			break;
		case kQAPixel_Alpha1:
			ConvertAlpha1(srcAddr, dst, width, height, rowBytes);
			break;
		case kQAPixel_YUVS:
			ConvertYUV(srcAddr, dst, width, height, rowBytes, false);
			break;
		case kQAPixel_YUVU:
			ConvertYUV(srcAddr, dst, width, height, rowBytes, true);
			break;
		case kQAPixel_RGB16_565:
		case kQAPixel_RGB24:
		default:
			converted = false;
			break;
	}

	return converted;
}


//  Shared texture creation helper
//
//  Used by both the hook path (NativeHookTextureNew) and the engine dispatch
//  path (NativeEngineTextureNew) to avoid code duplication.
static uint32_t RaveMinRowBytesForPixelType(uint32_t pixelType, uint32_t w)
{
	switch (pixelType) {
		case kQAPixel_CL4:         return (w + 1u) / 2u;
		case kQAPixel_Alpha1:      return (w + 7u) / 8u;
		case kQAPixel_CL8:         return w;
		case kQAPixel_RGB16:
		case kQAPixel_ARGB16:
		case kQAPixel_RGB16_565:
		case kQAPixel_ARGB16_4444:
		case kQAPixel_ACL16_88:
		case kQAPixel_AI16_88:
		case kQATIPixel_RGB4444:
		case kQATIPixel_ARGB4444:  return w * 2u;
		case kQAPixel_YUVS:
		case kQAPixel_YUVU:        return ((w + 1u) & ~1u) * 2u;
		case kQAPixel_RGB32:
		case kQAPixel_ARGB32:
		case kQATIPixel_ARGB8:     return w * 4u;
		default:                   return w;
	}
}

bool RaveGuestRangeValid(uint32_t addr, uint64_t size)
{
	return addr >= RAMBase && addr < RAMBase + RAMSize &&
	       size <= (uint64_t)(RAMBase + RAMSize - addr);
}

bool RaveReallocGuestBuffer(uint32_t *mac_addr, uint8_t **host_ptr,
							uint32_t *capacity, uint32_t needed)
{
	if (!mac_addr || !host_ptr || !capacity || needed == 0) {
		return false;
	}
	if (*mac_addr != 0 && *host_ptr != NULL && *capacity >= needed) {
		return true;
	}
	uint32_t new_mac = Mac_sysalloc(needed);
	uint8_t *new_host = new_mac ? Mac2HostAddr(new_mac) : NULL;
	if (!new_mac || !new_host) {
		if (new_mac) {
			Mac_sysfree(new_mac);
		}
		return false;
	}
	if (*mac_addr != 0) {
		Mac_sysfree(*mac_addr);
	}
	*mac_addr = new_mac;
	*host_ptr = new_host;
	*capacity = needed;
	return true;
}

static inline bool RaveIsIndexedPixelType(uint32_t pixelType)
{
	return pixelType == kQAPixel_CL8 || pixelType == kQAPixel_CL4 ||
		   pixelType == kQAPixel_ACL16_88;
}

struct RaveValidatedImage {
	uint32_t width;
	uint32_t height;
	uint32_t rowBytes;
	uint32_t pixmap;
	uint64_t imgBytes;
};

static bool RaveReadValidatedImage(uint32_t imageAddr, uint32_t pixelType,
								   RaveValidatedImage *out)
{
	if (!RaveGuestRangeValid(imageAddr, 16u)) {
		return false;
	}
	out->width    = ReadMacInt32(imageAddr + 0);
	out->height   = ReadMacInt32(imageAddr + 4);
	out->rowBytes = ReadMacInt32(imageAddr + 8);
	out->pixmap   = ReadMacInt32(imageAddr + 12);
	const uint32_t minRowBytes = RaveMinRowBytesForPixelType(pixelType, out->width);
	if (out->width == 0 || out->height == 0 || out->width > 16384 || out->height > 16384 ||
		out->rowBytes < minRowBytes || out->rowBytes > 65536 || out->pixmap == 0) {
		return false;
	}
	out->imgBytes = (uint64_t)out->rowBytes * (uint64_t)out->height;
	return RaveGuestRangeValid(out->pixmap, out->imgBytes);
}

static void RaveUploadBGRAPixels(RaveResourceEntry *entry, const uint8_t *bgra, bool createIfNull)
{
	uint32_t w = entry->width, h = entry->height;
	if (entry->gpu_texture) {
		RaveUploadMipLevel(entry->gpu_texture, 0, w, h, bgra, w * 4);
		if (entry->mip_levels > 1) {
			RaveUploadGeneratedMips(entry->gpu_texture, bgra, w, h, entry->mip_levels);
		} else {
			RaveTextureUploadBatchEnd();
		}
	} else if (createIfNull) {
		entry->gpu_texture = RaveCreateTexture(w, h, entry->mip_levels, bgra, w * 4);
		if (entry->gpu_texture && entry->mip_levels > 1) {
			RaveUploadGeneratedMips(entry->gpu_texture, bgra, w, h, entry->mip_levels);
		}
	}
}

static bool RaveConvertAndUploadDirectPixels(RaveResourceEntry *entry, uint32_t pixelType,
											 uint32_t srcAddr, uint32_t rowBytes,
											 bool isTexture, bool createIfNull,
											 bool uploadOnConvertFail)
{
	const uint32_t w = entry->width, h = entry->height;
	uint8_t *expanded = new uint8_t[(size_t)w * (size_t)h * 4u]();
	const bool converted = ConvertPixels(pixelType, srcAddr, expanded, w, h, rowBytes);
	if (converted && isTexture && (pixelType == kQAPixel_ARGB32 || pixelType == kQATIPixel_ARGB8)) {
		RaveBGRAWhitenAlphaOnlyMask(expanded, w * h);
	}
	if (converted || uploadOnConvertFail) {
		RaveUploadBGRAPixels(entry, expanded, createIfNull);
	}
	delete[] expanded;
	return converted;
}

static bool RaveCreateImageResource(uint32_t flags, uint32_t pixelType, uint32 imageAddr,
									bool isTexture, RaveResourceEntry *entry)
{
	RaveValidatedImage img = {};
	if (!RaveReadValidatedImage(imageAddr, pixelType, &img)) {
		RAVE_LOG("%sNew: invalid imageAddr=0x%08x (%ux%u rb=%u pixmap=0x%08x)",
				 isTexture ? "Texture" : "Bitmap", imageAddr,
				 img.width, img.height, img.rowBytes, img.pixmap);
		return false;
	}

	uint32_t mipLevels = 1;
	if (isTexture && (flags & 2)) {  // kQATexture_Mipmap
		uint32_t maxDim = (img.width > img.height) ? img.width : img.height;
		mipLevels = (uint32_t)floor(log2((double)maxDim)) + 1;
	}

	entry->pixel_type = pixelType;
	entry->width      = img.width;
	entry->height     = img.height;
	entry->mip_levels = mipLevels;
	entry->row_bytes  = img.rowBytes;
	entry->gpu_texture = NULL;

	if (RaveIsIndexedPixelType(pixelType)) {
		const uint32_t totalSize = (uint32_t)img.imgBytes;
		entry->original_pixels = new uint8_t[totalSize];
		entry->original_size = totalSize;
		Mac2Host_memcpy(entry->original_pixels, img.pixmap, totalSize);
	} else {
		entry->pixmap_mac_addr = img.pixmap;
		RaveConvertAndUploadDirectPixels(entry, pixelType, img.pixmap, img.rowBytes,
										 isTexture, true, !isTexture);
	}

	// Allocate CPU pixel buffer in Mac address space for AccessTexture/AccessBitmap.
	uint32_t cpuBufSize = (uint32_t)img.imgBytes;
	uint32_t cpuMacAddr = Mac_sysalloc(cpuBufSize);
	if (cpuMacAddr != 0) {
		entry->cpu_pixel_mac_addr = cpuMacAddr;
		entry->cpu_pixel_data = Mac2HostAddr(cpuMacAddr);
		entry->cpu_pixel_data_size = cpuBufSize;
		Host2Mac_memcpy(cpuMacAddr, Mac2HostAddr(img.pixmap), cpuBufSize);
	} else {
		RAVE_LOG("%sNew WARN: Mac_sysalloc(%d) failed for cpu_pixel_data",
				 isTexture ? "Texture" : "Bitmap", cpuBufSize);
	}
	return true;
}

void RaveRealizeDeferredTexture(RaveResourceEntry *entry)
{
	if (!entry || entry->gpu_texture || entry->pixmap_mac_addr == 0) {
		return;
	}

	const bool isTexture = (entry->type == kRaveResourceTexture);
	RaveConvertAndUploadDirectPixels(entry, entry->pixel_type, entry->pixmap_mac_addr,
									 entry->row_bytes, isTexture, true, true);

	if (entry->cpu_pixel_data && entry->cpu_pixel_mac_addr &&
		entry->pixmap_mac_addr != entry->cpu_pixel_mac_addr) {
		Host2Mac_memcpy(entry->cpu_pixel_mac_addr, Mac2HostAddr(entry->pixmap_mac_addr),
						entry->cpu_pixel_data_size);
	}
}


//  Shared color table creation helper
static bool RaveCreateColorTableData(uint32_t tableType, uint32 pixelDataAddr,
									  int32_t transparentIndex, RaveResourceEntry *entry)
{
	uint32_t count = (tableType == 0) ? 256 : 16;  // CL8_RGB32 vs CL4_RGB32
	if (!RaveGuestRangeValid(pixelDataAddr, (uint64_t)count * 4u)) {
		RAVE_LOG("ColorTableNew: pixelDataAddr 0x%08x out of guest RAM", pixelDataAddr);
		return false;
	}
	uint32_t *clut = new uint32_t[count];

	for (uint32_t i = 0; i < count; i++) {
		uint32_t rgb = ReadMacInt32(pixelDataAddr + i * 4);
		uint8_t r = (rgb >> 16) & 0xFF;
		uint8_t g = (rgb >> 8) & 0xFF;
		uint8_t b = rgb & 0xFF;
		uint8_t a = 0xFF;
		// Store as BGRA bytes in memory order for GL_BGRA/GL_UNSIGNED_BYTE
#ifdef WORDS_BIGENDIAN
		clut[i] = ((uint32_t)b << 24) | ((uint32_t)g << 16) | ((uint32_t)r << 8) | a;
#else
		clut[i] = b | (g << 8) | (r << 16) | (a << 24);
#endif
	}

	// Handle transparent index flag
	// RAVE spec (QD3D manual p.1587): transparentIndexFlag is a BOOLEAN.
	// When TRUE (non-zero), entry at INDEX 0 is made fully transparent.
	if (transparentIndex != 0) {
		// Make index 0 fully transparent
#ifdef WORDS_BIGENDIAN
		clut[0] &= 0xFFFFFF00u;
#else
		clut[0] &= 0x00FFFFFFu;
#endif
	}

	entry->clut_data = clut;
	entry->clut_count = count;

	RAVE_LOG("ColorTableNew tableType=%d count=%d transparentFlag=%d (idx0 %s)",
		   tableType, count, transparentIndex,
		   (transparentIndex != 0) ? "transparent" : "opaque");
	return true;
}


static void RaveExpandAndUploadIndexedPixels(RaveResourceEntry *entry, const uint8_t *srcPixels,
											 RaveResourceEntry *clutEntry, bool createIfNull)
{
	const uint32_t w = entry->width;
	const uint32_t h = entry->height;
	uint8_t *expanded = new uint8_t[(size_t)w * (size_t)h * 4u]();
	RaveExpandIndexedPixels(entry->pixel_type, srcPixels, expanded,
							w, h, entry->row_bytes, clutEntry->clut_data, clutEntry->clut_count);
	RaveUploadBGRAPixels(entry, expanded, createIfNull);
	delete[] expanded;
}

//  Re-expand indexed texture with bound CLUT
//
//  Called from TextureBindColorTable/BitmapBindColorTable when a CLUT
//  is bound to an indexed texture. Creates (or recreates) the GPU texture
//  by expanding original_pixels through the CLUT.
static void RaveReExpandWithCLUT(RaveResourceEntry *texEntry, RaveResourceEntry *clutEntry)
{
	if (!texEntry->original_pixels || !clutEntry->clut_data) {
		return;
	}

	// Release existing GPU texture if any
	if (texEntry->gpu_texture != NULL) {
		RaveReleaseTexture(texEntry->gpu_texture);
		texEntry->gpu_texture = NULL;
	}

	RaveExpandAndUploadIndexedPixels(texEntry, texEntry->original_pixels, clutEntry, true);

	RAVE_LOG("Re-expanded %s %dx%d with CLUT (%d entries) -> tex=%p",
		   (texEntry->type == kRaveResourceTexture) ? "texture" : "bitmap",
		   texEntry->width, texEntry->height, clutEntry->clut_count, texEntry->gpu_texture);
}


//  Engine method dispatch functions
//
//  These are called directly by the RAVE manager for our engine
//  (as opposed to the hook path which intercepts the public API).

int32_t NativeEngineImageNew(uint32_t flags, uint32_t pixelType,
							 uint32_t imageAddr, uint32_t outPtr, bool isTexture)
{
	RAVE_LOG("%sNew flags=0x%x pixelType=%d images=0x%x",
			 isTexture ? "Texture" : "Bitmap", flags, pixelType, imageAddr);
	if (outPtr == 0) {
		return kQAParamErr;
	}
	uint32_t handle = RaveResourceAlloc(isTexture ? kRaveResourceTexture : kRaveResourceBitmap);
	if (handle == 0) {
		WriteMacInt32(outPtr, 0);
		return kQANotSupported;
	}
	RaveResourceEntry *entry = RaveResourceGet(handle);
	if (!RaveCreateImageResource(isTexture ? flags : 0, pixelType, imageAddr, isTexture, entry)) {
		RaveResourceFree(handle);
		WriteMacInt32(outPtr, 0);
		return kQAParamErr;
	}
	WriteMacInt32(outPtr, entry->mac_addr);
	return kQANoErr;
}

void NativeEngineResourceDelete(uint32_t addr)
{
	uint32_t handle = RaveResourceFindByAddr(addr);
	if (handle != 0) {
		RaveResourceFree(handle);
	}
}

int32_t NativeEngineBindColorTable(uint32_t resAddr, uint32_t colorTableAddr)
{
	uint32_t resHandle = RaveResourceFindByAddr(resAddr);
	uint32_t clutHandle = RaveResourceFindByAddr(colorTableAddr);
	if (resHandle == 0 || clutHandle == 0) {
		return kQANotSupported;
	}
	RaveResourceEntry *resEntry = RaveResourceGet(resHandle);
	RaveResourceEntry *clutEntry = RaveResourceGet(clutHandle);
	if (!resEntry || !clutEntry) {
		return kQANotSupported;
	}
	resEntry->bound_clut = clutHandle;
	if (resEntry->original_pixels) {
		RaveReExpandWithCLUT(resEntry, clutEntry);
	}
	return kQANoErr;
}

int32_t NativeEngineColorTableNew(uint32_t tableType, uint32_t pixelDataAddr,
								   uint32_t transparentIndexOrFlag, uint32_t newTablePtr)
{
	if (newTablePtr == 0) {
		return kQAParamErr;
	}
	uint32_t handle = RaveResourceAlloc(kRaveResourceColorTable);
	if (handle == 0) {
		WriteMacInt32(newTablePtr, 0);
		return kQANotSupported;
	}
	RaveResourceEntry *entry = RaveResourceGet(handle);
	if (!RaveCreateColorTableData(tableType, pixelDataAddr, (int32_t)transparentIndexOrFlag, entry)) {
		RaveResourceFree(handle);
		WriteMacInt32(newTablePtr, 0);
		return kQAParamErr;
	}
	WriteMacInt32(newTablePtr, entry->mac_addr);
	return kQANoErr;
}

int32_t NativeEngineAccessResource(uint32_t resAddr, RaveResourceType expectedType,
								   uint32_t bufferStructAddr)
{
	if (bufferStructAddr == 0) {
		return kQAParamErr;
	}
	uint32_t handle = RaveResourceFindByAddr(resAddr);
	if (handle == 0) {
		return kQANotSupported;
	}
	RaveResourceEntry *entry = RaveResourceGet(handle);
	if (!entry || entry->type != expectedType) {
		return kQANotSupported;
	}
	if (!entry->cpu_pixel_data || entry->cpu_pixel_mac_addr == 0) {
		return kQANotSupported;
	}

	WriteMacInt32(bufferStructAddr + 0,  entry->row_bytes);
	WriteMacInt32(bufferStructAddr + 4,  entry->pixel_type);
	WriteMacInt32(bufferStructAddr + 8,  entry->width);
	WriteMacInt32(bufferStructAddr + 12, entry->height);
	WriteMacInt32(bufferStructAddr + 16, entry->cpu_pixel_mac_addr);
	return kQANoErr;
}

int32_t NativeEngineAccessResourceEnd(uint32_t resAddr, RaveResourceType expectedType)
{
	uint32_t handle = RaveResourceFindByAddr(resAddr);
	if (handle == 0) {
		return kQANotSupported;
	}
	RaveResourceEntry *entry = RaveResourceGet(handle);
	if (!entry || entry->type != expectedType) {
		return kQANotSupported;
	}
	if (!entry->cpu_pixel_data) {
		return kQANotSupported;
	}

	const bool isIndexed = RaveIsIndexedPixelType(entry->pixel_type);
	if (isIndexed) {
		if (entry->original_pixels) {
			const uint32_t copy_bytes = (entry->cpu_pixel_data_size < entry->original_size)
				? entry->cpu_pixel_data_size : entry->original_size;
			memcpy(entry->original_pixels, entry->cpu_pixel_data, copy_bytes);
		}
		if (entry->bound_clut != 0 && entry->gpu_texture) {
			RaveResourceEntry *clutEntry = RaveResourceGet(entry->bound_clut);
			if (clutEntry && clutEntry->clut_data) {
				RaveExpandAndUploadIndexedPixels(entry, entry->cpu_pixel_data, clutEntry, false);
			}
		}
	} else if (entry->gpu_texture) {
		RaveConvertAndUploadDirectPixels(entry, entry->pixel_type, entry->cpu_pixel_mac_addr,
										 entry->row_bytes, expectedType == kRaveResourceTexture,
										 false, false);
	} else if (entry->cpu_pixel_mac_addr != 0) {
		entry->pixmap_mac_addr = entry->cpu_pixel_mac_addr;
	}
	return kQANoErr;
}


// Engine ASCII name
static const char kEngineASCIIName[] = "SheepShaver RAVE";
static const uint32 kEngineASCIINameLength = (uint32)sizeof(kEngineASCIIName);

static const uint32 kSupportedImagePixelTypes =
	(1u << kQAPixel_ARGB32) | (1u << kQAPixel_RGB32) |
	(1u << kQAPixel_ARGB16) | (1u << kQAPixel_RGB16) |
	(1u << kQAPixel_CL8) | (1u << kQAPixel_CL4) |
	(1u << kQAPixel_RGB8_332) | (1u << kQAPixel_ARGB16_4444) |
	(1u << kQAPixel_ACL16_88) | (1u << kQAPixel_I8) | (1u << kQAPixel_AI16_88);

#if ACCEL_LOGGING_ENABLED
// Gestalt selector names for logging
static const char *gestalt_selector_names[] = {
	"OptionalFeatures",                    // 0
	"FastFeatures",                        // 1
	"VendorID",                            // 2
	"EngineID",                            // 3
	"Revision",                            // 4
	"ASCIINameLength",                     // 5
	"ASCIIName",                           // 6
	"TextureMemory",                       // 7
	"FastTextureMemory",                   // 8
	"DrawContextPixelTypesAllowed",        // 9
	"DrawContextPixelTypesPreferred",      // 10
	"TexturePixelTypesAllowed",            // 11
	"TexturePixelTypesPreferred",          // 12
	"BitmapPixelTypesAllowed",             // 13
	"BitmapPixelTypesPreferred",           // 14
	"OptionalFeatures2",                   // 15
	"MultiTextureMax",                     // 16
	"NumSelectors"                         // 17
};
#endif


//  NativeEngineGetMethod - TQAEngineGetMethod callback
int32 NativeEngineGetMethod(uint32 methodTag, uint32 methodPtr)
{
	if (!RaveGuestRangeValid(methodPtr, 4u)) {
		return kQAParamErr;
	}
	if (methodTag >= kQAEngineMethodTagCount) {
		RAVE_LOG("EngineGetMethod: unknown tag %d -> kQANotSupported", methodTag);
		return kQANotSupported;
	}

	uint32 tvect_addr = rave_method_tvects[kRaveEngineDrawPrivateNew + methodTag];
	if (tvect_addr == 0) {
		RAVE_LOG("EngineGetMethod: tag %d has no TVECT -> kQANotSupported", methodTag);
		return kQANotSupported;
	}

	WriteMacInt32(methodPtr, tvect_addr);

	RAVE_LOG("EngineGetMethod: tag %d -> TVECT 0x%08x", methodTag, tvect_addr);
	return kQANoErr;
}


//  NativeEngineGestalt - TQAEngineGestalt callback
int32 NativeEngineGestalt(uint32 selector, uint32 responsePtr)
{
	const uint64_t requiredBytes = (selector == kQAGestalt_ASCIIName)
		? (uint64_t)kEngineASCIINameLength : 4u;
	if (!RaveGuestRangeValid(responsePtr, requiredBytes)) {
		return kQAParamErr;
	}

	switch (selector) {
	case kQAGestalt_OptionalFeatures:
		WriteMacInt32(responsePtr, kAllOptionalFeatures);
		RAVE_VLOG("EngineGestalt: %s -> 0x%08x", gestalt_selector_names[selector], kAllOptionalFeatures);
		break;

	case kQAGestalt_FastFeatures:
		WriteMacInt32(responsePtr, kAllFastFeatures);
		RAVE_VLOG("EngineGestalt: %s -> 0x%08x", gestalt_selector_names[selector], kAllFastFeatures);
		break;

	case kQAGestalt_VendorID:
		WriteMacInt32(responsePtr, kRaveAdvertisedVendorID);
		RAVE_VLOG("EngineGestalt: %s -> %u (kQAVendor_ATI)", gestalt_selector_names[selector],
				 kRaveAdvertisedVendorID);
		break;

	case kQAGestalt_EngineID:
		WriteMacInt32(responsePtr, kRaveAdvertisedEngineID);
		RAVE_VLOG("EngineGestalt: %s -> 0x%08x (ATI Rage 128)", gestalt_selector_names[selector],
				 kRaveAdvertisedEngineID);
		break;

	case kQAGestalt_Revision:
		WriteMacInt32(responsePtr, kRaveAdvertisedRevision);
		RAVE_VLOG("EngineGestalt: %s -> 0x%08x (1.0)", gestalt_selector_names[selector],
				 kRaveAdvertisedRevision);
		break;

	case kQAGestalt_ASCIINameLength:
		WriteMacInt32(responsePtr, kEngineASCIINameLength);
		RAVE_VLOG("EngineGestalt: %s -> %d", gestalt_selector_names[selector], kEngineASCIINameLength);
		break;

	case kQAGestalt_ASCIIName:
		Host2Mac_memcpy(responsePtr, (uint8 *)kEngineASCIIName, kEngineASCIINameLength);
		RAVE_VLOG("EngineGestalt: %s -> \"%s\"", gestalt_selector_names[selector], kEngineASCIIName);
		break;

	case kQAGestalt_TextureMemory:
	case kQAGestalt_FastTextureMemory:
		WriteMacInt32(responsePtr, kRaveAdvertisedTextureMemoryBytes);
		RAVE_VLOG("EngineGestalt: %s -> 64MB", gestalt_selector_names[selector]);
		break;

	case kQAGestalt_DrawContextPixelTypesAllowed:
		// Diablo II uses this mask to build its RAVE depth list.  The renderer
		// already supports indexed textures/color tables and converts an 8-bit
		// destination through its CPU draw-buffer path, so omitting CL8 falsely
		// hides the otherwise valid 256-color DSp modes.
		WriteMacInt32(responsePtr, (1 << kQAPixel_ARGB32) | (1 << kQAPixel_RGB32) |
					  (1 << kQAPixel_RGB16) | (1 << kQAPixel_CL8));
		RAVE_VLOG("EngineGestalt: %s -> ARGB32|RGB32|RGB16|CL8", gestalt_selector_names[selector]);
		break;

	case kQAGestalt_DrawContextPixelTypesPreferred:
		WriteMacInt32(responsePtr, (1 << kQAPixel_RGB32));
		RAVE_VLOG("EngineGestalt: %s -> RGB32", gestalt_selector_names[selector]);
		break;

	case kQAGestalt_TexturePixelTypesAllowed:
		WriteMacInt32(responsePtr, kSupportedImagePixelTypes);
		RAVE_VLOG("EngineGestalt: %s -> 0x%08x", gestalt_selector_names[selector], kSupportedImagePixelTypes);
		break;

	case kQAGestalt_TexturePixelTypesPreferred:
		WriteMacInt32(responsePtr, (1 << kQAPixel_ARGB32));
		RAVE_VLOG("EngineGestalt: %s -> ARGB32", gestalt_selector_names[selector]);
		break;

	case kQAGestalt_BitmapPixelTypesAllowed:
		WriteMacInt32(responsePtr, kSupportedImagePixelTypes);
		RAVE_VLOG("EngineGestalt: %s -> 0x%08x", gestalt_selector_names[selector], kSupportedImagePixelTypes);
		break;

	case kQAGestalt_BitmapPixelTypesPreferred:
		WriteMacInt32(responsePtr, (1 << kQAPixel_ARGB32));
		RAVE_VLOG("EngineGestalt: %s -> ARGB32", gestalt_selector_names[selector]);
		break;

	case kQAGestalt_OptionalFeatures2:
		WriteMacInt32(responsePtr, kAllOptionalFeatures2);
		RAVE_VLOG("EngineGestalt: %s -> 0x%08x", gestalt_selector_names[selector], kAllOptionalFeatures2);
		break;

	case kQAGestalt_MultiTextureMax:
		WriteMacInt32(responsePtr, 2);
		RAVE_VLOG("EngineGestalt: %s -> 2", gestalt_selector_names[selector]);
		break;

	case kQAGestalt_NumSelectors:
		// kQAGestalt_NumSelectors = 17 per RAVE.h -- this IS the count of valid selectors (0-16)
		WriteMacInt32(responsePtr, 17);
		RAVE_VLOG("EngineGestalt: %s -> 17", gestalt_selector_names[selector]);
		break;

	default:
		// ATI gestalt selectors (1000+)
		if (selector == 1000) {  // kQATIGestalt_CurrentContext
			WriteMacInt32(responsePtr, rave_current_draw_context_addr);
			RAVE_VLOG("EngineGestalt: kQATIGestalt_CurrentContext -> 0x%08x",
					 rave_current_draw_context_addr);
			break;
		}
		if (selector == 1001) {  // kQATIGestalt_VRAMBytes (on-board VRAM)
			WriteMacInt32(responsePtr, kRaveAdvertisedVRAMBytes);
			RAVE_VLOG("EngineGestalt: kQATIGestalt_VRAMBytes -> %u",
					 kRaveAdvertisedVRAMBytes);
			break;
		}
		RAVE_VLOG("EngineGestalt: unknown selector %d -> kQANotSupported", selector);
		return kQANotSupported;
	}

	return kQANoErr;
}


//  NativeEngineCheckDevice - TQAEngineCheckDevice callback
//
//  Called by RAVE manager via the sub-opcode 102 TVECT (DDK tag 2).
//  Arguments (from PPC registers, passed explicitly by dispatch):
//    devicePtr = pointer to TQADevice struct (Mac address)
//
//  TQADevice struct: first field is deviceType (uint32)
//    kQADeviceMemory (0) = software rendering to memory
//    kQADeviceGDevice (1) = rendering to a GDevice (screen)
//
//  Returns kQANoErr for both device types per locked decision.
int32 NativeEngineCheckDevice(uint32 devicePtr)
{
	if (devicePtr == 0) {
		return kQAParamErr;
	}
#if ACCEL_LOGGING_ENABLED
	uint32 deviceType = ReadMacInt32(devicePtr);
	RaveLogDeviceSummary("EngineCheckDevice", devicePtr);
	RAVE_LOG("EngineCheckDevice: %s(%u) -> kQANoErr",
			 RaveDeviceTypeName(deviceType), deviceType);
#endif
	// Accept all device types for maximum compatibility
	return kQANoErr;
}


uint32_t RaveDispatchHook(uint32_t method_id, uint32_t r3, uint32_t r4,
						  uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8)
{
	const uint32 args[6] = { r3, r4, r5, r6, r7, r8 };
	const int idx = (int)(method_id - kRaveHookGetFirstEngine);
	if (idx < 0 || idx >= RAVE_NUM_HOOKED_APIS) {
		return (uint32)(int32)kQANotSupported;
	}

	int nargs = 2;
	uint32 fallback = (uint32)(int32)kQANotSupported;
	switch (method_id) {
	case kRaveHookGetFirstEngine:
		RaveLogDeviceSummary("HOOK: QADeviceGetFirstEngine", r3);
		RAVE_LOG("HOOK: QADeviceGetFirstEngine(device=0x%08x) -> sentinel 0x%08x",
				 r3, rave_sentinel_engine);
		return rave_sentinel_engine;
	case kRaveHookGetNextEngine:
		if (r4 == rave_sentinel_engine) {
			return 0;
		}
		nargs = 2; fallback = 0; break;
	case kRaveHookEngineGestalt:
		if (r3 == rave_sentinel_engine) {
			return (uint32)NativeEngineGestalt(r4, r5);
		}
		nargs = 3; break;
	case kRaveHookEngineCheckDevice:
		if (r3 == rave_sentinel_engine) {
			return (uint32)NativeEngineCheckDevice(r4);
		}
		nargs = 2; break;
	case kRaveHookEngineEnable:
		if (RaveEngineEnableHandledByNative(r3, r4)) {
			return kQANoErr;
		}
		nargs = 2; break;
	case kRaveHookEngineDisable:
		if (RaveEngineEnableHandledByNative(r3, r4)) {
			const DMCModeSnapshot *snap = dmc_current_snapshot();
			if (snap && snap->active_owner == (uint32_t)kDMCOwnerRAVE) {
				(void)dmc_set_active_owner(kDMCOwnerQuickDraw);
			}
			return kQANoErr;
		}
		nargs = 2; break;
	case kRaveHookDrawContextNew:
		if (r6 == rave_sentinel_engine) {
			if (r8 == 0) {
				return (uint32)(int32)kQAParamErr;
			}
			uint32 ctx;
			if (!rave_ctx_free_list.empty()) {
				ctx = rave_ctx_free_list.back();
				rave_ctx_free_list.pop_back();
			} else {
				ctx = SheepMem::ReserveProc(4 + 4 + kRaveDrawMethodCount * 4);
				if (ctx == 0) {
					WriteMacInt32(r8, 0);
					return (uint32)(int32)kQAError;
				}
			}
			int32 err = NativeDrawPrivateNew(ctx, r3, r4, r5, r7);
			if (err != kQANoErr) {
				rave_ctx_free_list.push_back(ctx);
				WriteMacInt32(r8, 0);
				return (uint32)err;
			}
			WriteMacInt32(r8, ctx);
			return kQANoErr;
		}
		nargs = 6; break;
	case kRaveHookDrawContextDelete: {
		if (r3 == 0) {
			return 0;
		}
		uint32 handle = ReadMacInt32(r3 + 0);
		RaveDrawPrivate *ctx = RaveGetContext(handle);
		if (ctx && ctx->drawContextAddr == r3) {
			NativeDrawPrivateDelete(handle);
			return kQANoErr;
		}
		if (SheepMem::Contains(r3)) {
			return kQANoErr;
		}
		nargs = 1; fallback = kQANoErr; break;
	}
	case kRaveHookTextureDelete:
	case kRaveHookBitmapDelete:
	case kRaveHookColorTableDelete: {
		uint32_t resHandle = RaveResourceFindByAddr(r4);
		if (resHandle != 0) {
			RaveResourceFree(resHandle);
			return kQANoErr;
		}
		if (r3 == rave_sentinel_engine) {
			return kQANoErr;
		}
		nargs = 2; fallback = kQANoErr; break;
	}
	case kRaveHookTextureNew:
		if (r3 == rave_sentinel_engine) {
			return (uint32)NativeEngineImageNew(r4, r5, r6, r7, true);
		}
		nargs = 5; break;
	case kRaveHookBitmapNew:
		if (r3 == rave_sentinel_engine) {
			return (uint32)NativeEngineImageNew(r4, r5, r6, r7, false);
		}
		nargs = 5; break;
	case kRaveHookColorTableNew:
		if (r3 == rave_sentinel_engine) {
			return (uint32)NativeEngineColorTableNew(r4, r5, r6, r7);
		}
		nargs = 5; break;
	case kRaveHookTextureBindColorTable:
	case kRaveHookBitmapBindColorTable:
		if (r3 == rave_sentinel_engine) {
			return (uint32)NativeEngineBindColorTable(r4, r5);
		}
		nargs = 3; break;
	case kRaveHookTextureDetach:
	case kRaveHookBitmapDetach:
		if (r3 == rave_sentinel_engine) {
			return kQANoErr;
		}
		nargs = 2; break;
	case kRaveHookAccessTexture:
		if (r3 == rave_sentinel_engine) {
			return (uint32)NativeEngineAccessResource(r4, kRaveResourceTexture, r7);
		}
		nargs = 5; break;
	case kRaveHookAccessTextureEnd:
		if (r3 == rave_sentinel_engine) {
			return (uint32)NativeEngineAccessResourceEnd(r4, kRaveResourceTexture);
		}
		nargs = 3; break;
	case kRaveHookAccessBitmap:
		if (r3 == rave_sentinel_engine) {
			return (uint32)NativeEngineAccessResource(r4, kRaveResourceBitmap, r6);
		}
		nargs = 4; break;
	case kRaveHookAccessBitmapEnd:
		if (r3 == rave_sentinel_engine) {
			return (uint32)NativeEngineAccessResourceEnd(r4, kRaveResourceBitmap);
		}
		nargs = 3; break;
	default:
		return (uint32)(int32)kQANotSupported;
	}
	return RaveChainToOriginal(idx, nargs, args, fallback);
}


//  Allocate a PPC Gestalt callback that returns a fixed value.
//
//  Creates a TVECT in SheepMem with PPC code implementing:
//    pascal OSErr SelectorFunction(OSType selector, long *response)
//  that writes `value` to *response and returns noErr.
static uint32 AllocateGestaltCallback(uint32 value)
{
	// 28 bytes: 8-byte TVECT header + 5 PPC instructions (20 bytes)
	uint32 base = SheepMem::ReserveProc(28);
	uint32 code = base + 8;

	// TVECT header
	WriteMacInt32(base, code);      // code_ptr
	WriteMacInt32(base + 4, 0);     // TOC (unused)

	// PPC ABI: r3 = selector, r4 = response pointer
	const uint32 r3 = 3, r4 = 4, r5 = 5;

	// lis r5, value_hi
	WriteMacInt32(code + 0, 0x3C000000 | (r5 << 21) | ((value >> 16) & 0xFFFF));
	// ori r5, r5, value_lo
	WriteMacInt32(code + 4, 0x60000000 | (r5 << 21) | (r5 << 16) | (value & 0xFFFF));
	// stw r5, 0(r4) -- *response = value
	WriteMacInt32(code + 8, 0x90000000 | (r5 << 21) | (r4 << 16));
	// li r3, 0 -- return noErr
	WriteMacInt32(code + 12, 0x38000000 | (r3 << 21));
	// blr
	WriteMacInt32(code + 16, 0x4E800020);

	// Wrap the TVECT in a Mixed Mode RoutineDescriptor (SelectorFunctionUPP)
	// so Gestalt Manager's CallUniversalProc invokes it as PowerPC code.
	const uint32 kUppSelectorFunctionProcInfo = 0x000003E0; // pascal OSErr(OSType, long *)
	uint32 desc = SheepMem::ReserveProc((uint32)sizeof(RoutineDescriptor));
	Mac_memset(desc, 0, sizeof(RoutineDescriptor));
	WriteMacInt16(desc + (uint32)offsetof(RoutineDescriptor, goMixedModeTrap), 0xAAFE);
	WriteMacInt8 (desc + (uint32)offsetof(RoutineDescriptor, version), 7);
	WriteMacInt32(desc + (uint32)offsetof(RoutineDescriptor, routineRecords) +
				  (uint32)offsetof(RoutineRecord, procInfo), kUppSelectorFunctionProcInfo);
	WriteMacInt8 (desc + (uint32)offsetof(RoutineDescriptor, routineRecords) +
				  (uint32)offsetof(RoutineRecord, ISA), 1);
	WriteMacInt16(desc + (uint32)offsetof(RoutineDescriptor, routineRecords) +
				  (uint32)offsetof(RoutineRecord, routineFlags), 4);
	WriteMacInt32(desc + (uint32)offsetof(RoutineDescriptor, routineRecords) +
				  (uint32)offsetof(RoutineRecord, procDescriptor), base);

	return desc;
}


//  RaveRegisterEngine - Register our RAVE engine with the RAVE manager
//
//  Called from VideoInstallAccel() after the video driver is set up.
//  Uses FindLibSymbol to locate QARegisterEngine in DrawSprktLib,
//  then calls it with our EngineGetMethod TVECT.
//
//  Handles failure gracefully: if QARegisterEngine is not found
//  (library not loaded or not present), logs and returns silently.
// Registration state (file-scope so RaveIsRegistered can access it)
static bool rave_registered = false;
static bool rave_reg_in_progress = false;
static bool rave_hooks_installed = false;

static const char *const kRaveLibNames[] = {
	"\031QuickDraw\xAA 3D Accelerator",  // CFM fragment name
	"\022QuickDraw\xAA 3D RAVE",          // file name
	"\022QuickDraw3DRAVELib",              // stub library name
	NULL
};

// DMC mode-exit callback: drop cached overlay so RAVE doesn't pin a stale
// allocation across a display mode switch.
static int32_t RaveOnModeExit(const struct DMCModeSnapshot * /* outgoing */, void * /* ctx */)
{
	rave_release_overlay_for_detach();
	return 0;
}

static bool rave_resource_handlers_registered = false;

static void RaveRegisterResourceHandlers(void)
{
	if (rave_resource_handlers_registered) {
		return;
	}
	struct DMCSubscriber sub = { "rave", RaveOnModeExit, NULL, NULL };
	int32_t err = dmc_subscribe(&sub);
	if (err == kDMCNoErr || err == kDMCErrSubscriberAlreadyRegistered) {
		rave_resource_handlers_registered = true;
	}
}

void RaveRegisterEngine(void)
{
	// Separate guards: rave_registered latches after full success (allowing accRun
	// retries if CFM hasn't loaded RAVE yet), while rave_reg_in_progress blocks
	// re-entrancy from FindLibSymbol -> CFM -> VideoInstallAccel.
	if (rave_registered) {
		return;
	}
	if (rave_reg_in_progress) {
		RAVE_LOG("RaveRegisterEngine() skipped (re-entrant call)");
		return;
	}
	rave_reg_in_progress = true;

	RAVE_LOG("RaveRegisterEngine() called");

	// ---- Step 0: Subscribe to DMC mode-exit events ----
	RaveRegisterResourceHandlers();

	// Step 1: Cache all FindLibSymbol lookups before any CallMacOS, since CFM
	// fragment loading during FindLibSymbol can clobber an active CallMacOS frame.

	// Locate QARegisterEngine in the RAVE manager library
	// Pascal string format: first byte = length
	// "QARegisterEngine" = 16 chars -> \020
	uint32 qa_register = 0;
	for (int i = 0; kRaveLibNames[i] != NULL; i++) {
		RAVE_LOG("  trying library '%s' (len %d)",
			   kRaveLibNames[i] + 1, (unsigned char)kRaveLibNames[i][0]);
		qa_register = FindLibSymbol(kRaveLibNames[i], "\020QARegisterEngine");
		if (qa_register != 0) {
			RAVE_LOG("QARegisterEngine found via '%s' at TVECT 0x%08x",
					 kRaveLibNames[i] + 1, qa_register);
			break;
		}
		RAVE_LOG("  -> not found");
	}

	if (qa_register == 0) {
		rave_reg_in_progress = false;
		RAVE_LOG("QARegisterEngine not found; the RAVE manager is not registered "
				 "with CFM yet");
		return;
	}

	// Cache InterfaceLib NewGestalt for post-registration Gestalt selector setup
	uint32 new_gestalt_tvect = FindLibSymbol("\014InterfaceLib", "\012NewGestalt");
	RAVE_LOG("cached InterfaceLib: NewGestalt=0x%08x", new_gestalt_tvect);

	// ---- Step 2: Registration (CallMacOS calls, no more FindLibSymbol) ----

	// Get the dedicated EngineGetMethod TVECT address to pass to QARegisterEngine
	uint32 engine_get_method_tvect = rave_method_tvects[kRaveEngineGetMethod];

	if (engine_get_method_tvect == 0) {
		RAVE_LOG("EngineGetMethod TVECT not allocated, skipping registration");
		rave_reg_in_progress = false;
		return;
	}

	RAVE_LOG("Registering engine with EngineGetMethod TVECT 0x%08x", engine_get_method_tvect);

	// Call QARegisterEngine(engineGetMethod)
	// QARegisterEngine takes a TQAEngineGetMethod function pointer
	// and returns TQAError (0 = success)
	typedef int32 (*qa_register_t)(uint32);
	int32 err = (int32)CallMacOS1(qa_register_t, qa_register, engine_get_method_tvect);

	if (err != kQANoErr) {
		RAVE_LOG("engine registration failed with error %d", err);
		rave_reg_in_progress = false;
		return;
	}

	RAVE_LOG("engine registered successfully");

	// ---- Step 3: Gestalt registration (uses cached NewGestalt TVECT) ----

	if (new_gestalt_tvect) {
		typedef int16 (*new_gestalt_t)(uint32, uint32);
		static uint32 s_gestalt_rave_cb = 0;
		static uint32 s_gestalt_qd3x_cb = 0;

		// Register 'rave' (gestaltRaveVersion) with value 0x00010600 (RAVE 1.6)
		if (s_gestalt_rave_cb == 0) {
			s_gestalt_rave_cb = AllocateGestaltCallback(0x00010600);
		}
		{
			int16 gerr = (int16)CallMacOS2(new_gestalt_t, new_gestalt_tvect,
				FOURCC('r', 'a', 'v', 'e'), s_gestalt_rave_cb);
			(void)gerr;
			RAVE_LOG("NewGestalt('rave', 0x00010600) -> %d", gerr);
		}

		// Register 'qd3x' (QD3D hardware extensions) with value 0x00000001
		if (s_gestalt_qd3x_cb == 0) {
			s_gestalt_qd3x_cb = AllocateGestaltCallback(0x00000001);
		}
		{
			int16 gerr = (int16)CallMacOS2(new_gestalt_t, new_gestalt_tvect,
				FOURCC('q', 'd', '3', 'x'), s_gestalt_qd3x_cb);
			(void)gerr;
			RAVE_LOG("NewGestalt('qd3x', 0x00000001) -> %d", gerr);
		}
	} else {
		RAVE_LOG("NewGestalt not found, skipping Gestalt registration");
	}

	// Step 4: Hook RAVE enumeration/resource APIs (QARegisterEngine lacks CFM's
	// ZgLoadingSharedLibrary context here, so our sentinel engine isn't added to
	// the manager's internal list without these hooks).
	if (!RaveInstallHooks()) {
		rave_reg_in_progress = false;
		return;
	}

	// Mark permanently registered only after all registration steps succeed.
	rave_registered = true;
	rave_reg_in_progress = false;

	RAVE_LOG("init complete -- waiting for QD3D IR calls");
}


// Patch RAVE manager API entry points to route our sentinel engine to native
// handlers and chain other engines back to the original implementations.
static bool RaveInstallHooks(void)
{
	if (rave_hooks_installed) {
		return true;
	}
	RAVE_LOG("installing enumeration hooks");

	// Look up all APIs from the RAVE library. RAVE 1.6-only exports are optional
	// so RAVE 1.5 (Mac OS 8.1/8.5) still gets core enumeration/resource hooks.
	struct {
		const char *sym;   // Pascal string
		int hook_id;       // Hook sub-opcode
		const char *name;  // For logging
		bool optional;     // True for RAVE 1.6-only APIs
	} apis[] = {
		{ "\026QADeviceGetFirstEngine",  kRaveHookGetFirstEngine,        "QADeviceGetFirstEngine",  false },
		{ "\025QADeviceGetNextEngine",   kRaveHookGetNextEngine,         "QADeviceGetNextEngine",   false },
		{ "\017QAEngineGestalt",         kRaveHookEngineGestalt,         "QAEngineGestalt",         false },
		{ "\023QAEngineCheckDevice",     kRaveHookEngineCheckDevice,     "QAEngineCheckDevice",     false },
		{ "\020QADrawContextNew",        kRaveHookDrawContextNew,        "QADrawContextNew",        false },
		{ "\014QATextureNew",            kRaveHookTextureNew,            "QATextureNew",            false },
		{ "\013QABitmapNew",             kRaveHookBitmapNew,             "QABitmapNew",             false },
		{ "\017QAColorTableNew",         kRaveHookColorTableNew,         "QAColorTableNew",         false },
		{ "\023QADrawContextDelete",     kRaveHookDrawContextDelete,     "QADrawContextDelete",     false },
		{ "\017QATextureDelete",         kRaveHookTextureDelete,         "QATextureDelete",         false },
		{ "\016QABitmapDelete",          kRaveHookBitmapDelete,          "QABitmapDelete",          false },
		{ "\022QAColorTableDelete",      kRaveHookColorTableDelete,      "QAColorTableDelete",      false },
		{ "\027QATextureBindColorTable", kRaveHookTextureBindColorTable, "QATextureBindColorTable", false },
		{ "\026QABitmapBindColorTable",  kRaveHookBitmapBindColorTable,  "QABitmapBindColorTable",  false },
		{ "\017QATextureDetach",         kRaveHookTextureDetach,         "QATextureDetach",         false },
		{ "\016QABitmapDetach",          kRaveHookBitmapDetach,          "QABitmapDetach",          false },
		{ "\017QAAccessTexture",         kRaveHookAccessTexture,         "QAAccessTexture",         true  },
		{ "\022QAAccessTextureEnd",      kRaveHookAccessTextureEnd,      "QAAccessTextureEnd",      true  },
		{ "\016QAAccessBitmap",          kRaveHookAccessBitmap,          "QAAccessBitmap",          true  },
		{ "\021QAAccessBitmapEnd",       kRaveHookAccessBitmapEnd,       "QAAccessBitmapEnd",       true  },
		{ "\016QAEngineEnable",          kRaveHookEngineEnable,          "QAEngineEnable",          true  },
		{ "\017QAEngineDisable",         kRaveHookEngineDisable,         "QAEngineDisable",         true  },
	};
	const int num_apis = RAVE_NUM_HOOKED_APIS;
	uint32 orig_tvects[RAVE_NUM_HOOKED_APIS] = {};

	// Try each library name
	bool all_found = false;
	for (int lib = 0; kRaveLibNames[lib] != NULL; lib++) {
		memset(orig_tvects, 0, sizeof(orig_tvects));
		bool found_required = true;
		for (int i = 0; i < num_apis; i++) {
			uint32 tvect = FindLibSymbol(kRaveLibNames[lib], apis[i].sym);
			if (tvect == 0) {
				if (!apis[i].optional) {
					found_required = false;
					break;
				}
				continue;
			}
			orig_tvects[i] = tvect;
		}
		if (found_required) {
			all_found = true;
			break;
		}
	}

	if (!all_found) {
		RAVE_LOG("FAILED to find core enumeration APIs, hooks NOT installed");
		return false;
	}

	const uint32 r11 = 11;

	for (int i = 0; i < num_apis; i++) {
		uint32 orig_tvect = orig_tvects[i];
		uint32 hook_tvect = rave_method_tvects[apis[i].hook_id];

		if (orig_tvect == 0) {
			continue;
		}
		if (hook_tvect == 0) {
			RAVE_LOG("  hook TVECT for %s not allocated!", apis[i].name);
			continue;
		}

		// Read the original code pointer from the TVECT
		uint32 orig_code = ReadMacInt32(orig_tvect);

		// Read the hook thunk's code pointer (from hook TVECT)
		uint32 hook_code = ReadMacInt32(hook_tvect);

		// Step 1: Save the first 4 instructions (16 bytes) from the original code
		uint32 saved_instr[4];
		for (int j = 0; j < 4; j++) {
			saved_instr[j] = ReadMacInt32(orig_code + j * 4);
		}

		RAVE_LOG("  %s: orig_code=0x%08x, first 4 instrs: %08x %08x %08x %08x",
			   apis[i].name, orig_code,
			   saved_instr[0], saved_instr[1], saved_instr[2], saved_instr[3]);

		// Step 2: Build the hook patch instructions (4 instructions)
		uint32 hook_hi = (hook_code >> 16) & 0xFFFF;
		uint32 hook_lo = hook_code & 0xFFFF;

		uint32 hook_instr[4];
		// lis r11, hook_code_hi
		hook_instr[0] = 0x3C000000 | (r11 << 21) | hook_hi;
		// ori r11, r11, hook_code_lo
		hook_instr[1] = 0x60000000 | (r11 << 21) | (r11 << 16) | hook_lo;
		// mtctr r11
		hook_instr[2] = 0x7C0903A6 | (r11 << 21);
		// bctr
		hook_instr[3] = 0x4E800420;

		// Step 3: Store patch info for unpatch-call-repatch chaining
		rave_hook_patches[i].orig_tvect = orig_tvect;
		rave_hook_patches[i].orig_code  = orig_code;
		for (int j = 0; j < 4; j++) {
			rave_hook_patches[i].saved_instr[j] = saved_instr[j];
			rave_hook_patches[i].hook_instr[j]  = hook_instr[j];
		}
		rave_hook_patches[i].active = true;

		// Step 4: Apply the hook patch (overwrite first 4 instructions)
		WritePatchedInstructions(orig_code, hook_instr);

		// Verify the patch took effect
		uint32 verify = ReadMacInt32(orig_code);
		(void)verify;
		RAVE_LOG("  patched %s: orig_code 0x%08x now starts with 0x%08x (expect 0x%08x)",
			   apis[i].name, orig_code, verify, hook_instr[0]);
		RAVE_LOG("  patch info stored at hook_patches[%d], orig_tvect=0x%08x",
			   i, orig_tvect);

		// NOTE: rave_orig_* pointers are NOT overwritten -- they still point to the
		// original TVECTs. RaveChainToOriginal uses rave_hook_patches[].orig_tvect
		// for chaining, and temporarily restores the original code before calling.
	}

	RAVE_LOG("enumeration hooks installed, sentinel engine at 0x%08x",
		   rave_sentinel_engine);
	rave_hooks_installed = true;
	return true;
}


// Restore original 16 bytes at each patched RAVE API entry point and mark
// patches inactive so a post-reboot RaveInstallHooks re-patches the fresh copy.
static void RaveUninstallHooks(void)
{
	for (int i = 0; i < RAVE_NUM_HOOKED_APIS; i++) {
		RaveHookPatchInfo &info = rave_hook_patches[i];
		if (!info.active) {
			continue;
		}
		WritePatchedInstructions(info.orig_code, info.saved_instr);
		info.active = false;
	}
	rave_hooks_installed = false;
}


// Unwind guest-facing RAVE registration/resources on soft reboot so accRun
// re-registers into the freshly loaded RAVE manager (DMC subscriber persists).
void RaveResetForReboot(void)
{
	if (rave_hooks_installed) {
		RaveUninstallHooks();
	}
	RaveResetContextsForReboot();
	for (int i = 0; i < RAVE_MAX_RESOURCES; i++) {
		RaveResourceFreeInternal((uint32_t)(i + 1), false);
	}
	const DMCModeSnapshot *snap = dmc_current_snapshot();
	if (snap && snap->active_owner == kDMCOwnerRAVE) {
		dmc_set_active_owner(kDMCOwnerQuickDraw);
	}
	rave_registered      = false;
	rave_reg_in_progress = false;
}


//  ATI RaveExtFuncs: textureUpdate
//
//  Re-uploads texture contents for an already-allocated texture.
//  Maps ATI-specific pixel types (1000-1003) to standard equivalents,
//  then uses existing ConvertPixels + queued RaveUploadMipLevel infrastructure.

int32_t NativeATITextureUpdate(uint32_t flags, uint32_t pixelType, uint32_t imagesAddr, uint32_t textureAddr)
{
	(void)flags;
	uint32_t handle = RaveResourceFindByAddr(textureAddr);
	RaveResourceEntry *entry = RaveResourceGet(handle);
	if (!entry || entry->type != kRaveResourceTexture) {
		RAVE_LOG("ATITextureUpdate: texture not found at 0x%08x", textureAddr);
		return kQAError;
	}
	if (pixelType == kQATIPixel_YUV422) {
		RAVE_LOG("ATITextureUpdate: YUV422 pixel type not supported, skipping update");
		return kQANoErr;
	}

	RaveValidatedImage img = {};
	if (!RaveReadValidatedImage(imagesAddr, pixelType, &img) ||
		img.width != entry->width || img.height != entry->height) {
		RAVE_LOG("ATITextureUpdate: invalid image params %ux%u (tex %ux%u) rb=%u buf=0x%08x",
				 img.width, img.height, entry->width, entry->height, img.rowBytes, img.pixmap);
		return kQAError;
	}

	if (!RaveConvertAndUploadDirectPixels(entry, pixelType, img.pixmap, img.rowBytes,
										  true, true, false)) {
		RAVE_LOG("ATITextureUpdate: unsupported pixel type %u", pixelType);
		return kQAError;
	}
	const uint32_t neededBytes = (uint32_t)img.imgBytes;
	if (entry->cpu_pixel_mac_addr != 0) {
		RaveReallocGuestBuffer(&entry->cpu_pixel_mac_addr, &entry->cpu_pixel_data,
							   &entry->cpu_pixel_data_size, neededBytes);
	}
	if (entry->cpu_pixel_data && entry->cpu_pixel_mac_addr &&
		neededBytes <= entry->cpu_pixel_data_size) {
		Host2Mac_memcpy(entry->cpu_pixel_mac_addr, Mac2HostAddr(img.pixmap), neededBytes);
		entry->pixel_type = pixelType;
		entry->row_bytes = img.rowBytes;
		if (!entry->gpu_texture) {
			entry->pixmap_mac_addr = entry->cpu_pixel_mac_addr;
		}
	}

	RAVE_LOG("ATITextureUpdate: updated texture 0x%08x (%ux%u, pixelType=%u)",
			 textureAddr, img.width, img.height, pixelType);
	return kQANoErr;
}


//  ATI RaveExtFuncs: bindCodeBook (VQ decompression not implemented)
int32_t NativeATIBindCodeBook(uint32_t textureAddr, uint32_t codebookPtr)
{
	// VQ codebook decompression is not implemented. Return kQANotSupported so
	// callers know VQ textures won't render correctly with this engine.
	RAVE_LOG("ATIBindCodeBook: texture 0x%08x codebook 0x%08x -> kQANotSupported (VQ not implemented)",
			 textureAddr, codebookPtr);
	return kQANotSupported;
}
#endif // ENABLE_GFXACCEL
