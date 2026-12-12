/*
 *  rave_dispatch.cpp - RAVE multiplexed dispatch from sub-opcode to method handlers
 *
 *  (C) 2026 Sierra Burkhart (sierra760)
 *
 *  Reads the sub-opcode from the scratch word written by the PPC thunk
 *  and dispatches to the appropriate RAVE draw, engine, hook, or ATI
 *  method handler.
 */

#include "sysdeps.h"
#ifdef ENABLE_GFXACCEL
#include "cpu_emulation.h"
#include "rave_engine.h"
#include "rave_renderer.h"
#include "gfx_log.h"

#if ACCEL_LOGGING_ENABLED
bool rave_logging_enabled = accel_log_subsystem_on("rave");
#endif

static uint32 RaveDispatch(uint32 method_id, uint32 r3, uint32 r4, uint32 r5,
						   uint32 r6, uint32 r7, uint32 r8)
{
	if (method_id < kRaveDrawMethodCount) {
		// Draw method dispatch (0-34)
		switch (method_id) {
		case kRaveDrawSetFloat:
			return (uint32)RaveSetNumericStateWord(r3, r4, r5, true);
		case kRaveDrawSetInt:
			return (uint32)RaveSetNumericStateWord(r3, r4, r5, false);
		case kRaveDrawSetPtr:
			return (uint32)NativeSetPtr(r3, r4, r5);
		case kRaveDrawGetFloat:
		case kRaveDrawGetInt:
			return RaveGetStateWord(r3, r4, false);
		case kRaveDrawGetPtr:
			return RaveGetStateWord(r3, r4, true);
		case kRaveDrawRenderStart:
			return (uint32)NativeRenderStart(r3, r4, r5);
		case kRaveDrawRenderEnd:
			return (uint32)NativeRenderEnd(r3, r4);
		case kRaveDrawRenderAbort:
			return (uint32)NativeRenderAbort(r3);
		case kRaveDrawFlush:
			return (uint32)NativeFlush(r3);
		case kRaveDrawSync:
			return (uint32)NativeSync(r3);
		case kRaveDrawDrawPoint:
			return (uint32)NativeDrawPoint(r3, r4);
		case kRaveDrawDrawLine:
			return (uint32)NativeDrawLine(r3, r4, r5);
		case kRaveDrawDrawTriGouraud:
			return (uint32)NativeDrawTri(r3, r4, r5, r6, r7, false);
		case kRaveDrawDrawTriTexture:
			return (uint32)NativeDrawTri(r3, r4, r5, r6, r7, true);
		case kRaveDrawDrawVGouraud:
			return (uint32)NativeDrawVertexArray(r3, r4, r5, r6, r7, false);
		case kRaveDrawDrawVTexture:
			return (uint32)NativeDrawVertexArray(r3, r4, r5, r6, r7, true);
		case kRaveDrawDrawBitmap:
			return (uint32)NativeDrawBitmap(r3, r4, r5);
		case kRaveDrawSubmitVerticesGouraud:
			return (uint32)NativeSubmitVertices(r3, r4, r5, false);
		case kRaveDrawSubmitVerticesTexture:
			return (uint32)NativeSubmitVertices(r3, r4, r5, true);
		case kRaveDrawDrawTriMeshGouraud:
			return (uint32)NativeDrawTriMesh(r3, r4, r5, false);
		case kRaveDrawDrawTriMeshTexture:
			return (uint32)NativeDrawTriMesh(r3, r4, r5, true);
		case kRaveDrawSetNoticeMethod:
			return (uint32)NativeSetNoticeMethod(r3, r4, r5, r6);
		case kRaveDrawGetNoticeMethod:
			return (uint32)NativeGetNoticeMethod(r3, r4, r5, r6);
		case kRaveDrawSubmitMultiTextureVertex:  // 24
			return (uint32)NativeSubmitMultiTextureParams(r3, r4, r5);
		// RAVE 1.6 buffer access and mid-frame clear
		case kRaveDrawAccessDrawBuffer:     // 25
			// SDK: AccessDrawBuffer(ctx, TQAPixelBuffer*)
			return (uint32)NativeAccessDrawBuffer(r3, r4);
		case kRaveDrawAccessDrawBufferEnd:  // 26
			return (uint32)NativeAccessDrawBufferEnd(r3, r4);
		case kRaveDrawAccessZBuffer:        // 27
			// SDK: AccessZBuffer(ctx, TQAZBuffer*)
			return (uint32)NativeAccessZBuffer(r3, r4);
		case kRaveDrawAccessZBufferEnd:     // 28
			return (uint32)NativeAccessZBufferEnd(r3, r4);
		case kRaveDrawClearDrawBuffer:      // 29
			return (uint32)NativeClearDrawBuffer(r3, r4, r5);
		case kRaveDrawClearZBuffer:         // 30
			return (uint32)NativeClearZBuffer(r3, r4, r5);
		case kRaveDrawTextureFromContext:   // 31
			return (uint32)NativeResourceNewFromDrawContext(r3, r4, r5, true);
		case kRaveDrawBitmapFromContext:    // 32
			return (uint32)NativeResourceNewFromDrawContext(r3, r4, r5, false);
		case kRaveDrawBusy:                // 33
			return 0;
		case kRaveDrawSwapBuffers:         // 34
			return (uint32)NativeRenderEnd(r3, r4);

		default:
			return kQANoErr;
		}
	} else if (method_id >= kRaveEngineDrawPrivateNew && method_id <= kRaveEngineGetMethod) {
		// Engine method dispatch (100-118)
		switch (method_id) {
		case kRaveEngineDrawPrivateNew:
			// Sub-opcode 100 (DDK tag 0): DrawPrivateNew(drawContext, device, rect, clip, flags)
			return (uint32)NativeDrawPrivateNew(r3, r4, r5, r6, r7);

		case kRaveEngineGetMethod:
			// Sub-opcode 118: EngineGetMethod(methodTag, methodPtr)
			return (uint32)NativeEngineGetMethod(r3, r4);

		case kRaveEngineDrawPrivateDelete:
			// Sub-opcode 101: DrawPrivateDelete(drawPrivate handle)
			return (uint32)NativeDrawPrivateDelete(r3);

		case kRaveEngineCheckDevice:
			// Sub-opcode 102 (DDK tag 2): CheckDevice(devicePtr)
			return (uint32)NativeEngineCheckDevice(r3);

		case kRaveEngineGestalt:
			// Sub-opcode 103 (DDK tag 3): Gestalt(selector, responsePtr)
			return (uint32)NativeEngineGestalt(r3, r4);

		case kRaveEngineTextureNew:      // 104
			return (uint32)NativeEngineImageNew(r3, r4, r5, r6, true);
		case kRaveEngineBitmapNew:       // 107
			return (uint32)NativeEngineImageNew(r3, r4, r5, r6, false);
		case kRaveEngineTextureDetach:   // 105
		case kRaveEngineBitmapDetach:    // 108
			return kQANoErr;
		case kRaveEngineTextureDelete:   // 106
		case kRaveEngineBitmapDelete:    // 109
		case kRaveEngineColorTableDelete: // 111
			NativeEngineResourceDelete(r3);
			return kQANoErr;
		case kRaveEngineColorTableNew:   // 110
			return (uint32)NativeEngineColorTableNew(r3, r4, r5, r6);
		case kRaveEngineTextureBindColorTable: // 112
		case kRaveEngineBitmapBindColorTable:  // 113
			return (uint32)NativeEngineBindColorTable(r3, r4);

		case kRaveEngineAccessTexture:        // 114
			// SDK: AccessTexture(texture, mipmapLevel, flags, TQAPixelBuffer*)
			return (uint32)NativeEngineAccessResource(r3, kRaveResourceTexture, r6);
		case kRaveEngineAccessTextureEnd:     // 115
			return (uint32)NativeEngineAccessResourceEnd(r3, kRaveResourceTexture);
		case kRaveEngineAccessBitmap:         // 116
			// SDK: AccessBitmap(bitmap, flags, TQAPixelBuffer*)
			return (uint32)NativeEngineAccessResource(r3, kRaveResourceBitmap, r5);
		case kRaveEngineAccessBitmapEnd:      // 117
			return (uint32)NativeEngineAccessResourceEnd(r3, kRaveResourceBitmap);

		default:
			return kQANoErr;
		}
	} else if (method_id >= kRaveHookGetFirstEngine &&
			 method_id < kRaveHookGetFirstEngine + kRaveHookCount) {
		return RaveDispatchHook(method_id, r3, r4, r5, r6, r7, r8);
	} else if (method_id >= kRaveATIClearDrawBuffer &&
			 method_id < kRaveATIClearDrawBuffer + kRaveATIMethodCount) {
		// ATI RaveExtFuncs dispatch (300-305)
		switch (method_id) {
		case kRaveATIClearDrawBuffer:   // 300
			return (uint32)NativeClearDrawBuffer(r3, r4, 0);
		case kRaveATIClearZBuffer:      // 301
			return (uint32)NativeClearZBuffer(r3, r4, 0);
		case kRaveATITextureUpdate:     // 302
			return (uint32)NativeATITextureUpdate(r3, r4, r5, r6);
		case kRaveATIBindCodeBook:      // 303
			return (uint32)NativeATIBindCodeBook(r3, r4);
		case kRaveATIGetDrawBuffer:     // 304
			return (uint32)NativeATIGetDrawBuffer(r3, r4);
		case kRaveATIStub:              // 305
			RAVE_LOG("call through unidentified ATI RaveExtFuncs slot");
			return (uint32)(int32)kQANotSupported;
		default:
			return kQANoErr;
		}
	} else {
		// Unknown sub-opcode
		RAVE_LOG("unknown sub-opcode %d", method_id);
		return (uint32)(int32)kQANotSupported;
	}
}

uint32_t RaveDispatchNative(uint32_t gpr_args[6], double *fpr1)
{
	uint32_t subop = ReadMacInt32(rave_scratch_addr);
	uint32_t r5 = gpr_args[2];
	if (subop == kRaveDrawSetFloat && fpr1) {
		float fval = (float)(*fpr1);
		memcpy(&r5, &fval, sizeof(uint32_t));
	}
	uint32_t ret = RaveDispatch(subop, gpr_args[0], gpr_args[1], r5,
								gpr_args[3], gpr_args[4], gpr_args[5]);
	if (subop == kRaveDrawGetFloat && fpr1) {
		float fval;
		memcpy(&fval, &ret, sizeof(float));
		*fpr1 = (double)fval;
	}
	return ret;
}
#endif // ENABLE_GFXACCEL
