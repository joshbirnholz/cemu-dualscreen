#include "Common/precompiled.h"
#include "Cafe/OS/common/OSCommon.h"
#include "camera.h"
#include "dualscreen/DualscreenSession.h"
#include "dualscreen/CameraInput.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/OS/RPL/rpl_structs.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "Cafe/HW/Espresso/PPCCallback.h"

namespace camera
{
	void ResetCameraStates();

	struct CAMInitInfo_t
	{
		/* +0x00 */ uint32be ukn00;
		/* +0x04 */ uint32be width;
		/* +0x08 */ uint32be height;
		
		/* +0x0C */ uint32be workMemorySize;
		/* +0x10 */ MEMPTR<void> workMemory;

		/* +0x14 */ uint32be handlerFuncPtr;

		/* +0x18 */ uint32be ukn18;
		/* +0x1C */ uint32be fps;

		/* +0x20 */ uint32be ukn20;
	};

	struct CAMTargetSurface 
	{
		/* +0x00 */ uint32be surfaceSize;
		/* +0x04 */ MEMPTR<void> surfacePtr;
		/* +0x08 */ uint32be height;
		/* +0x0C */ uint32be width;
		/* +0x10 */ uint32be pitch;
		/* +0x14 */ uint32be alignment;
		/* +0x18 */ uint32be tileMode;
		/* +0x1C */ uint32be pixelFormat;
	};

	// What the game asks for, logged once per camera session: it tells a game that never submits a surface, or one
	// in a layout we don't fill, apart from a GamePad that sends no picture.
	bool g_surfaceLogged = false;

	void FillCameraSurface(const CAMTargetSurface& surface)
	{
		const bool logSurface = !g_surfaceLogged;
		g_surfaceLogged = true;
		if (logSurface)
			cemuLog_log(LogType::Force, "Dualscreen: game camera surface {}x{} pitch {} size {} tile mode {} format {}",
				(uint32)surface.width, (uint32)surface.height, (uint32)surface.pitch, (uint32)surface.surfaceSize,
				(uint32)surface.tileMode, (uint32)surface.pixelFormat);
		if(surface.tileMode || surface.pixelFormat || !surface.surfacePtr) return;
		const uint32_t width=surface.width ? static_cast<uint32_t>(surface.width) : 640;
		const uint32_t height=surface.height ? static_cast<uint32_t>(surface.height) : 480;
		const uint32_t pitch=surface.pitch ? static_cast<uint32_t>(surface.pitch) : 768;
		const uint64_t bytes=static_cast<uint64_t>(pitch)*height*3/2;
		if(static_cast<uint64_t>(surface.surfacePtr.GetMPTR())+bytes>UINT64_C(0x100000000)) return;
		static std::vector<uint8_t> picture;
		uint32_t sw=0,sh=0;
		if(!DualscreenSession::instance().ReadCamera(picture,sw,sh)) { picture.clear(); sw=sh=0; }
		const bool filled=dualscreen_copy_camera(picture,sw,sh,static_cast<uint8_t*>(surface.surfacePtr.GetPtr()),surface.surfaceSize,width,height,pitch);
		if (logSurface && !filled)
			cemuLog_log(LogType::Force, "Dualscreen: game camera surface was not filled (unexpected size)");
	}

	struct CAMCallbackParam 
	{
		// CAMEventData.decode: surfaceBuffer, camera handle, failed (see wut camera.h).
		// type 1 - ???


		/* +0x0 */ uint32be type; // 0 -> Frame decoded
		/* +0x4 */ uint32be surface;
		/* +0x8 */ uint32be handle;
		/* +0xC */ uint32be failed;
	};

	static_assert(sizeof(CAMCallbackParam)==0x10 && offsetof(CAMCallbackParam,handle)==0x08 && offsetof(CAMCallbackParam,failed)==0x0c);

	#define CAM_ERROR_SUCCESS			0
	#define CAM_ERROR_INVALID_HANDLE		-8

	std::vector<struct CameraInstance*> g_table_cameraHandles;
	std::vector<struct CameraInstance*> g_activeCameraInstances;
	std::recursive_mutex g_mutex_camera;
	std::atomic_int g_cameraCounter{ 0 };
	SysAllocator<coreinit::OSAlarm_t, 1> g_alarm_camera;
	SysAllocator<CAMCallbackParam, 1> g_cameraHandlerParam;

	CameraInstance* GetCameraInstanceByHandle(sint32 camHandle)
	{
		std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
		if (camHandle <= 0)
			return nullptr;
		camHandle -= 1;
		if (camHandle >= g_table_cameraHandles.size())
			return nullptr;
		return g_table_cameraHandles[camHandle];
	}

	struct CameraInstance 
	{
		CameraInstance(uint32 frameWidth, uint32 frameHeight, MPTR handlerFunc) : width(frameWidth), height(frameHeight), handlerFunc(handlerFunc) { AcquireHandle(); };
		~CameraInstance() { if (isOpen) { CloseCam(); } ReleaseHandle(); };

		sint32 handle{ 0 };
		uint32 width;
		uint32 height;
		bool isOpen{false};
		bool attachSent{false};
		std::queue<CAMTargetSurface> queue_targetSurfaces;
		MPTR handlerFunc;

		bool OpenCam()
		{
			std::unique_lock<std::recursive_mutex> lock(g_mutex_camera);
			if (isOpen)
				return false;
			isOpen = true;
			g_activeCameraInstances.push_back(this);
			DualscreenSession::instance().SetCameraWanted(true);
			return true;
		}

		bool CloseCam()
		{
			std::unique_lock<std::recursive_mutex> lock(g_mutex_camera);
			if (!isOpen)
				return false;
			isOpen = false;
			vectorRemoveByValue(g_activeCameraInstances, this);
			DualscreenSession::instance().SetCameraWanted(!g_activeCameraInstances.empty());
			return true;
		}

		void QueueTargetSurface(CAMTargetSurface* targetSurface)
		{
			std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
			cemu_assert_debug(queue_targetSurfaces.size() < 100); // check for sane queue length
			queue_targetSurfaces.push(*targetSurface);
		}

	private:
		void AcquireHandle()
		{
			std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
			for (uint32 i = 0; i < g_table_cameraHandles.size(); i++)
			{
				if (g_table_cameraHandles[i] == nullptr)
				{
					g_table_cameraHandles[i] = this;
					this->handle = i + 1;
					return;
				}
			}
			this->handle = (sint32)(g_table_cameraHandles.size() + 1);
			g_table_cameraHandles.push_back(this);
		}

		void ReleaseHandle()
		{
			for (uint32 i = 0; i < g_table_cameraHandles.size(); i++)
			{
				if (g_table_cameraHandles[i] == this)
				{
					g_table_cameraHandles[i] = nullptr;
					return;
				}
			}
			cemu_assert_debug(false);
		}
	};

	struct CAMStreamInfo
	{
		/* +0x00 */ uint32be type;
		/* +0x04 */ uint32be height;
		/* +0x08 */ uint32be width;
	};

	// What the real library asks for (decaf's figure): ten bytes a pixel plus its own blocks. Cemu answered 1 KB,
	// which a game that checks the work memory against the picture's size may take as a camera it cannot use.
	sint32 CAMGetMemReq(CAMStreamInfo* streamInfo)
	{
		if (!streamInfo)
		{
			cemuLog_log(LogType::Force, "Dualscreen: game asks the camera's memory size without a picture size");
			return -1;
		}
		const sint32 size = (sint32)((uint32)streamInfo->width * (uint32)streamInfo->height * 10 + 2 * 0x14 + 0x5400);
		cemuLog_log(LogType::Force, "Dualscreen: game asks the camera's memory size for {}x{} (type {}): {} bytes",
			(uint32)streamInfo->width, (uint32)streamInfo->height, (uint32)streamInfo->type, size);
		return size;
	}

	sint32 CAMCheckMemSegmentation(void* base, uint32 size)
	{
		cemuLog_log(LogType::Force, "Dualscreen: game checks the camera's memory ({} bytes)", size);
		return CAM_ERROR_SUCCESS; // always return success
	}

	bool g_closeLogged = false;

	// The real library tells the game through its event handler that the GamePad's camera is there (event 1,
	// CAMERA_DRC_DETACH, with connected TRUE; detaching sends it with FALSE). Nintendo Land links neither
	// CAMGetState nor anything else to ask, keeps closing the camera every frame in the Plaza and, in Mario Chase,
	// stops closing it but never opens it: it waits to hear the GamePad's camera is attached.
	void SendCameraAttached()
	{
		std::vector<std::pair<sint32, MPTR>> pending;
		{
			std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
			for (CameraInstance* camInstance : g_table_cameraHandles)
			{
				if (!camInstance || camInstance->attachSent || camInstance->handlerFunc == MPTR_NULL)
					continue;
				camInstance->attachSent = true;
				pending.emplace_back(camInstance->handle, camInstance->handlerFunc);
			}
		}
		for (auto& [handle, handlerFunc] : pending)
		{
			cemuLog_log(LogType::Force, "Dualscreen: telling the game the GamePad camera on handle {} is attached", handle);
			g_cameraHandlerParam->type = 1;
			g_cameraHandlerParam->surface = 1; // (CAMEventData.detach.connected)
			g_cameraHandlerParam->handle = handle;
			g_cameraHandlerParam->failed = 0;
			PPCCoreCallback(handlerFunc, g_cameraHandlerParam.GetPtr());
		}
	}

	void ppcCAMUpdate60(PPCInterpreter_t* hCPU)
	{
		SendCameraAttached();
		// update all open camera instances
		size_t numCamInstances = g_activeCameraInstances.size();
		//for (auto& itr : g_activeCameraInstances)
		for(size_t i=0; i<numCamInstances; i++)
		{
			std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
			if (i >= g_activeCameraInstances.size())
				break;
			CameraInstance* camInstance = g_activeCameraInstances[i];
			// todo - handle 30 / 60 FPS
			if (camInstance->queue_targetSurfaces.empty())
				continue;
			auto& targetSurface = camInstance->queue_targetSurfaces.front();
			FillCameraSurface(targetSurface);
			g_cameraHandlerParam->type = 0;
			g_cameraHandlerParam->surface = targetSurface.surfacePtr.GetMPTR();
			g_cameraHandlerParam->handle = camInstance->handle;
			g_cameraHandlerParam->failed = 0;
			cemu_assert_debug(camInstance->handlerFunc != MPTR_NULL);
			camInstance->queue_targetSurfaces.pop();
			_lock.unlock();
			PPCCoreCallback(camInstance->handlerFunc, g_cameraHandlerParam.GetPtr());
		}
		osLib_returnFromFunction(hCPU, 0);
	}


	sint32 CAMInit(uint32 cameraId, CAMInitInfo_t* camInitInfo, uint32be* error)
	{
		cemuLog_log(LogType::Force, "Dualscreen: game set up camera {} ({}x{}, {} fps mode, {} bytes of memory, GamePad forced {})", cameraId,
			(uint32)camInitInfo->height, (uint32)camInitInfo->width, (uint32)camInitInfo->fps, (uint32)camInitInfo->workMemorySize,
			(uint32)camInitInfo->ukn18); // (wut: +0x04 height, +0x08 width, +0x18 forceDrc)
		CameraInstance* camInstance = new CameraInstance(camInitInfo->width, camInitInfo->height, camInitInfo->handlerFuncPtr);
		*error = 0; // Hunter's Trophy 2 will fail to boot if we don't set this
		std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
		if (g_cameraCounter == 0)
		{
			ResetCameraStates();
			coreinit::OSCreateAlarm(g_alarm_camera.GetPtr());
			coreinit::OSSetPeriodicAlarm(g_alarm_camera.GetPtr(), coreinit::OSGetTime(), (uint64)ESPRESSO_TIMER_CLOCK / 60ull, RPLLoader_MakePPCCallable(ppcCAMUpdate60));
		}
		g_cameraCounter++;

		cemuLog_log(LogType::Force, "Dualscreen: camera handle {} is ready", camInstance->handle);
		return camInstance->handle;
	}

	sint32 CAMExit(sint32 camHandle)
	{
		cemuLog_log(LogType::Force, "Dualscreen: game shuts camera handle {} down", camHandle);
		CameraInstance* camInstance = GetCameraInstanceByHandle(camHandle);
		if (!camInstance)
			return CAM_ERROR_INVALID_HANDLE;
		CAMClose(camHandle);
		delete camInstance;

		std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
		g_cameraCounter--;
		if (g_cameraCounter == 0)
			coreinit::OSCancelAlarm(g_alarm_camera.GetPtr());
		return CAM_ERROR_SUCCESS;
	}

	sint32 CAMOpen(sint32 camHandle)
	{
		CameraInstance* camInstance = GetCameraInstanceByHandle(camHandle);
		cemuLog_log(LogType::Force, "Dualscreen: game opens camera handle {}{}", camHandle, camInstance ? "" : " (unknown handle)");
		if (!camInstance)
			return CAM_ERROR_INVALID_HANDLE;
		camInstance->OpenCam();
		g_surfaceLogged = false;
		g_closeLogged = false;
		return CAM_ERROR_SUCCESS;
	}

	// Dualscreen diagnostics, once a run: the game's own code around its camera calls, so what Nintendo Land
	// waits for before it opens the camera can be read from an ordinary log. Logged: the callers of the first
	// CAMClose (from the stack) and every place in the game's code that calls CAMOpen, each as the function's
	// words in hex from its prologue.
	bool g_codeDumped = false;

	uint32 FinalBranchWord(uint32 target)
	{
		uint32 word = memory_readU32(target);
		if ((word >> 26) == 18 && (word & 3) == 0) // b (one hop: a trampoline)
		{
			sint32 offset = (sint32)(word & 0x03FFFFFC);
			if (offset & 0x02000000)
				offset -= 0x04000000;
			const uint32 next = target + offset;
			if (next < 0x01000000 || next >= 0x10000000)
				return 0;
			word = memory_readU32(next);
		}
		return word;
	}

	bool InGameText(uint32 address)
	{
		RPLModule** modules = RPLLoader_GetModuleList();
		for (sint32 i = 0; i < RPLLoader_GetModuleCount(); i++)
		{
			const uint32 base = modules[i]->regionMappingBase_text.GetMPTR();
			if (address >= base && address < base + modules[i]->regionSize_text)
				return true;
		}
		return false;
	}

	void DumpGameFunction(const char* what, uint32 site)
	{
		if (!InGameText(site))
		{
			cemuLog_log(LogType::Force, "Dualscreen code: {} at 0x{:08x} is outside the game's code", what, site);
			return;
		}
		uint32 start = site & ~3u;
		for (uint32 back = 0; back < 0x2000 && InGameText(start - 4); back += 4)
		{
			if ((memory_readU32(start) & 0xFFFF0000) == 0x94210000) // stwu r1,-n(r1): the prologue
				break;
			start -= 4;
		}
		uint32 end = std::min<uint32>(site + 0x600, start + 0x2000);
		cemuLog_log(LogType::Force, "Dualscreen code: {} at 0x{:08x}, function from 0x{:08x}", what, site, start);
		for (uint32 address = start; address < end && InGameText(address); address += 32)
		{
			std::string line = fmt::format("Dualscreen code 0x{:08x}:", address);
			for (uint32 i = 0; i < 32; i += 4)
				line += fmt::format(" {:08x}", memory_readU32(address + i));
			cemuLog_log(LogType::Force, "{}", line);
		}
	}

	void DumpCameraCode(PPCInterpreter_t* hCPU)
	{
		if (g_codeDumped)
			return;
		g_codeDumped = true;
		// the callers of this CAMClose, from the stack's back chain
		DumpGameFunction("CAMClose called from", hCPU->spr.LR - 4);
		uint32 sp = hCPU->gpr[1];
		for (int depth = 1; depth <= 3 && sp; depth++)
		{
			const uint32 previous = memory_readU32(sp);
			if (!previous || previous <= sp || previous - sp > 0x100000)
				break;
			const uint32 lr = memory_readU32(previous + 4);
			cemuLog_log(LogType::Force, "Dualscreen code: caller {} returns to 0x{:08x}", depth, lr);
			if (depth <= 2)
				DumpGameFunction(depth == 1 ? "its caller" : "that one's caller", lr - 4);
			sp = previous;
		}
		// every bl in the game's code that ends at CAMOpen, CAMClose or CAMSubmitTargetSurface
		const sint32 openIndex = osLib_getFunctionIndex("camera", "CAMOpen");
		const sint32 closeIndex = osLib_getFunctionIndex("camera", "CAMClose");
		const sint32 submitIndex = osLib_getFunctionIndex("camera", "CAMSubmitTargetSurface");
		cemuLog_log(LogType::Force, "Dualscreen code: CAMOpen is HLE {}, CAMClose {}, CAMSubmitTargetSurface {}", openIndex, closeIndex, submitIndex);
		int found = 0;
		RPLModule** modules = RPLLoader_GetModuleList();
		for (sint32 m = 0; m < RPLLoader_GetModuleCount(); m++)
		{
			const uint32 base = modules[m]->regionMappingBase_text.GetMPTR();
			const uint32 size = modules[m]->regionSize_text;
			cemuLog_log(LogType::Force, "Dualscreen code: module {} text 0x{:08x} size 0x{:x}", modules[m]->moduleName, base, size);
			for (uint32 address = base; address + 4 <= base + size; address += 4)
			{
				const uint32 word = memory_readU32(address);
				if ((word >> 26) != 18 || (word & 3) != 1) // bl
					continue;
				sint32 offset = (sint32)(word & 0x03FFFFFC);
				if (offset & 0x02000000)
					offset -= 0x04000000;
				const uint32 target = address + offset;
				if (target >= 0x10000000 || target < 0x01000000)
					continue;
				const uint32 reached = FinalBranchWord(target);
				if ((reached >> 26) != 1)
					continue;
				const sint32 index = (sint32)(reached & 0xFFFF);
				const char* name = index == openIndex ? "CAMOpen" : index == closeIndex ? "CAMClose" : index == submitIndex ? "CAMSubmitTargetSurface" : nullptr;
				if (!name)
					continue;
				cemuLog_log(LogType::Force, "Dualscreen code: {} is called at 0x{:08x}", name, address);
				if (index == openIndex && found++ < 4)
					DumpGameFunction("CAMOpen called", address);
			}
		}
	}

	sint32 CAMClose(sint32 camHandle)
	{
		DumpCameraCode(PPCInterpreter_getCurrentInstance());
		CameraInstance* camInstance = GetCameraInstanceByHandle(camHandle);
		if (!g_closeLogged) // (Nintendo Land closes it every frame while it doesn't want it)
			cemuLog_log(LogType::Force, "Dualscreen: game closes camera handle {}{}", camHandle, camInstance ? "" : " (unknown handle)");
		g_closeLogged = true;
		if (!camInstance)
			return CAM_ERROR_INVALID_HANDLE;
		camInstance->CloseCam();
		return CAM_ERROR_SUCCESS;
	}

	// CAMGetState / CAMSetState / CAMGetStateInfo (names and state numbers as libcafe's camera.h). Cemu did not
	// export these, so a game that checks the GamePad's camera is attached (CAM_STATE_DRC_CONNECTION_STATE) read
	// nothing back, took the camera as missing and never opened it (Nintendo Land's Mario Chase: an empty circle).
	enum : uint32
	{
		CAM_STATE_DEVICE_POWER_MODE = 0,
		CAM_STATE_AUTO_EXPOSURE_MODE = 1,
		CAM_STATE_POWER_LINE_FREQUENCY = 6,
		CAM_STATE_DRC_CONNECTION_STATE = 15,
		CAM_STATE_GENERATE_KEY_FRAME = 16,
		CAM_STATE_COUNT = 17,
	};
	#define CAM_ERROR_INVALID_ARG -1

	struct CAMStateInfo
	{
		uint32be max;
		uint32be min;
		uint32be res;
	};

	std::array<sint32, CAM_STATE_COUNT> g_camStates{};
	uint32 g_camStatesLogged = 0;

	void ResetCameraStates()
	{
		g_camStates.fill(128); // (the picture controls: mid-range)
		g_camStates[CAM_STATE_DEVICE_POWER_MODE] = 1;
		g_camStates[CAM_STATE_AUTO_EXPOSURE_MODE] = 1;
		g_camStates[CAM_STATE_POWER_LINE_FREQUENCY] = 2;
		g_camStates[CAM_STATE_DRC_CONNECTION_STATE] = 1;
		g_camStates[CAM_STATE_GENERATE_KEY_FRAME] = 0;
		g_camStatesLogged = 0;
	}

	void LogCameraState(const char* call, uint32 state, sint32 value)
	{
		if (state >= CAM_STATE_COUNT || (g_camStatesLogged & (1u << state)))
			return;
		g_camStatesLogged |= 1u << state;
		cemuLog_log(LogType::Force, "Dualscreen: game camera {} state {} = {}", call, state, value);
	}

	sint32 CAMGetState(sint32 camHandle, uint32 state, uint32be* value)
	{
		std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
		if (!GetCameraInstanceByHandle(camHandle))
			return CAM_ERROR_INVALID_HANDLE;
		if (state >= CAM_STATE_COUNT || !value)
			return CAM_ERROR_INVALID_ARG;
		*value = (uint32)g_camStates[state];
		LogCameraState("reads", state, g_camStates[state]);
		return CAM_ERROR_SUCCESS;
	}

	sint32 CAMSetState(sint32 camHandle, uint32 state, uint32be* value)
	{
		std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
		if (!GetCameraInstanceByHandle(camHandle))
			return CAM_ERROR_INVALID_HANDLE;
		if (state >= CAM_STATE_COUNT || !value)
			return CAM_ERROR_INVALID_ARG;
		LogCameraState("sets", state, (sint32)(uint32)*value);
		if (state == CAM_STATE_GENERATE_KEY_FRAME || state == CAM_STATE_DRC_CONNECTION_STATE)
			return CAM_ERROR_SUCCESS; // (not settings: a keyframe request, and the GamePad's own state)
		g_camStates[state] = (sint32)(uint32)*value;
		return CAM_ERROR_SUCCESS;
	}

	sint32 CAMGetStateInfo(sint32 camHandle, uint32 state, CAMStateInfo* info)
	{
		std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
		if (!GetCameraInstanceByHandle(camHandle))
			return CAM_ERROR_INVALID_HANDLE;
		if (state >= CAM_STATE_COUNT || !info)
			return CAM_ERROR_INVALID_ARG;
		info->min = 0;
		info->max = state == CAM_STATE_DRC_CONNECTION_STATE || state == CAM_STATE_DEVICE_POWER_MODE ||
			state == CAM_STATE_AUTO_EXPOSURE_MODE || state == CAM_STATE_GENERATE_KEY_FRAME ? 1 :
			state == CAM_STATE_POWER_LINE_FREQUENCY ? 2 : 255;
		info->res = 1;
		return CAM_ERROR_SUCCESS;
	}

	sint32 CAMSubmitTargetSurface(sint32 camHandle, CAMTargetSurface* targetSurface)
	{
		CameraInstance* camInstance = GetCameraInstanceByHandle(camHandle);
		if (!camInstance)
			return CAM_ERROR_INVALID_HANDLE;
		
		camInstance->QueueTargetSurface(targetSurface);

		return CAM_ERROR_SUCCESS;
	}

	void reset()
	{
		std::unique_lock<std::recursive_mutex> lock(g_mutex_camera);
		if(g_cameraCounter) coreinit::OSCancelAlarm(g_alarm_camera.GetPtr());
		for(auto* instance:g_table_cameraHandles) if(instance) delete instance;
		g_table_cameraHandles.clear(); g_activeCameraInstances.clear();
		g_cameraCounter=0; DualscreenSession::instance().SetCameraWanted(false);
		ResetCameraStates();
	}

	class : public COSModule
	{
		public:
		std::string_view GetName() override
		{
			return "camera";
		}

		void RPLMapped() override
		{
			cafeExportRegister("camera", CAMGetMemReq, LogType::Placeholder);
			cafeExportRegister("camera", CAMCheckMemSegmentation, LogType::Placeholder);
			cafeExportRegister("camera", CAMInit, LogType::Placeholder);
			cafeExportRegister("camera", CAMExit, LogType::Placeholder);
			cafeExportRegister("camera", CAMOpen, LogType::Placeholder);
			cafeExportRegister("camera", CAMClose, LogType::Placeholder);
			cafeExportRegister("camera", CAMSubmitTargetSurface, LogType::Placeholder);
			cafeExportRegister("camera", CAMGetState, LogType::Placeholder);
			cafeExportRegister("camera", CAMSetState, LogType::Placeholder);
			cafeExportRegister("camera", CAMGetStateInfo, LogType::Placeholder);
		};

		void rpl_entry(uint32 moduleHandle, coreinit::RplEntryReason reason) override
		{
			cemuLog_log(LogType::Force, "Dualscreen: camera library {}", reason == coreinit::RplEntryReason::Loaded ? "loaded" : "unloaded");
			if (reason == coreinit::RplEntryReason::Loaded)
			{
				reset();
			}
			else if (reason == coreinit::RplEntryReason::Unloaded)
			{
				reset();
			}
		}
	}s_COScameraModule;

	COSModule* GetModule()
	{
		return &s_COScameraModule;
	}
}

