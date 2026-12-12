#include <Accelerant.h>

#include <vector>

#include <FindDirectory.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>

#include <ErrorUtils.h>
#include <NvRmApi.h>
#include <NvRmDevice.h>
#include <NvKmsApi.h>
#include <NvKmsDevice.h>
#include <NvKmsSurface.h>

#include "NvUtils.h"
#include "NvKmsBitmap.h"

extern "C" {
#include "ctrl/ctrl2080/ctrl2080gpu.h" // NV2080_CTRL_CMD_GPU_GET_NAME_STRING
}

#include "common/edid.h"


static inline status_t ToErrorCode(const std::system_error &ex)
{
	if (ex.code().category() == std::generic_category()) {
		return ex.code().value();
	}
	return B_ERROR;
}


static uint32 CalcRefreshRate(const display_timing &haikuModeTimings)
{
	uint64 multiplier = (B_TIMING_INTERLACED & haikuModeTimings.flags) != 0 ? 2000000LL : 1000000LL;
	return (uint32)(multiplier * haikuModeTimings.pixel_clock / ((uint64)haikuModeTimings.h_total * haikuModeTimings.v_total));
}

static display_timing ToHaikuModeTimings(const NvModeTimings &nvKmsModeTimings) {
	display_timing haikuModeTimings {
		.pixel_clock  = nvKmsModeTimings.pixelClockHz / 1000,
		.h_display    = nvKmsModeTimings.hVisible,
		.h_sync_start = nvKmsModeTimings.hSyncStart,
		.h_sync_end   = nvKmsModeTimings.hSyncEnd,
		.h_total      = nvKmsModeTimings.hTotal,
		.v_display    = nvKmsModeTimings.vVisible,
		.v_sync_start = nvKmsModeTimings.vSyncStart,
		.v_sync_end   = nvKmsModeTimings.vSyncEnd,
		.v_total      = nvKmsModeTimings.vTotal,
		.flags        =
			(nvKmsModeTimings.interlaced ? B_TIMING_INTERLACED : 0) |
			(nvKmsModeTimings.hSyncPos ? B_POSITIVE_HSYNC : 0) |
			(nvKmsModeTimings.vSyncPos ? B_POSITIVE_VSYNC : 0),
	};
	return haikuModeTimings;
}

// The one-line trace of every call into the accelerant goes to the kernel debug output, which is slow, and app_server makes dozens of
// such calls (EDID, device info, pixel clock limits, ProposeMode for every mode) each time the workspace changes, while it has let go
// of the screen it is setting the mode of (RenkuOS crashed in that time). The traces are written only when the file
// ~/config/settings/nvidia_gsp_trace exists (looked for once, when the first call is traced).
static bool TraceCalls()
{
	static int on = -1;
	if (on < 0) {
		char dir[B_PATH_NAME_LENGTH], path[B_PATH_NAME_LENGTH];
		struct stat st;
		on = 0;
		if (find_directory(B_USER_SETTINGS_DIRECTORY, -1, false, dir, sizeof(dir)) == B_OK) {
			snprintf(path, sizeof(path), "%s/nvidia_gsp_trace", dir);
			on = stat(path, &st) == 0 ? 1 : 0;
		}
	}
	return on == 1;
}
#define TRACE_CALL(text) do { if (TraceCalls()) debug_printf(text); } while (0)


static NvModeTimings ToNvKmsModeTimings(const display_timing &haikuModeTimings) {
	NvModeTimings nvKmsModeTimings {
		.RRx1k        = CalcRefreshRate(haikuModeTimings),
		.pixelClockHz = haikuModeTimings.pixel_clock * 1000,
		.hVisible     = haikuModeTimings.h_display,
		.hSyncStart   = haikuModeTimings.h_sync_start,
		.hSyncEnd     = haikuModeTimings.h_sync_end,
		.hTotal       = haikuModeTimings.h_total,
		.vVisible     = haikuModeTimings.v_display,
		.vSyncStart   = haikuModeTimings.v_sync_start,
		.vSyncEnd     = haikuModeTimings.v_sync_end,
		.vTotal       = haikuModeTimings.v_total,
		.interlaced   = (B_TIMING_INTERLACED & haikuModeTimings.flags) != 0,
		.hSyncPos     = (B_POSITIVE_HSYNC & haikuModeTimings.flags) != 0,
		.hSyncNeg     = (B_POSITIVE_HSYNC & haikuModeTimings.flags) == 0,
		.vSyncPos     = (B_POSITIVE_VSYNC & haikuModeTimings.flags) != 0,
		.vSyncNeg     = (B_POSITIVE_VSYNC & haikuModeTimings.flags) == 0,
	};
	return nvKmsModeTimings;
}

static display_mode ToHaikuMode(const NvKmsMode &nvKmsMode) {
	display_mode haikuMode {
		.timing = ToHaikuModeTimings(nvKmsMode.timings),
		.space = B_RGB32,
		.virtual_width  = nvKmsMode.timings.hVisible,
		.virtual_height = nvKmsMode.timings.vVisible,
		// fFramebuffer (see GetFrameBufferConfig() below) is a plain,
		// linear, CPU-mapped buffer -- the same one handed to app_server
		// via the standard frame_buffer_config hook and read back by
		// BScreen::ReadBitmap(). That's exactly what B_PARALLEL_ACCESS
		// advertises; without it, BDirectWindow::SupportsWindowMode()
		// unconditionally returns false for every mode this driver
		// reports (see src/kits/game/DirectWindow.cpp in Haiku's own
		// tree), regardless of whether direct access would actually work.
		.flags = B_PARALLEL_ACCESS,
	};
	return haikuMode;
}

static NvKmsMode ToNvKmsMode(const display_mode &haikuMode) {
	NvKmsMode nvKmsMode {
		.timings = ToNvKmsModeTimings(haikuMode.timing),
	};
	return nvKmsMode;
}


class NvAccelerant {
private:
	static NvAccelerant *sInstance;

	FileDesc fDevFd;
	NvRmApi fRm;
	NvRmDevice fRmDev;
	NvKmsApi fKms;
	NvKmsDevice fKmsDev;
	NvKmsDispHandle fDisp;
	NVDpyId fDpyId;
	NvU32 fHead;

	std::vector<NvKmsMode> fModeList;
	NvKmsMode fCurrentMode {};
	NvKmsDpyAttributeDpmsValue fDpmsState = NV_KMS_DPY_ATTRIBUTE_DPMS_ON;
	NvKmsBitmap fOldFramebuffer, fFramebuffer;

	// VBlank Semaphore Control: while enabled, nvkms writes the current vblank count into fVblankData on every vblank. A thread
	// watches it and releases fRetraceSem (the accelerant's retrace semaphore, what BScreen::WaitForRetrace() waits on).
	NvKmsBitmap fVblankData;
	NvKmsVblankSemControlHandle fVblankSemControl {};
	bool fVblankSemControlEnabled = false;
	sem_id fRetraceSem = -1;
	thread_id fRetraceThread = -1;
	volatile bool fRetraceStop = false;
	char fVblankPendingPath[B_PATH_NAME_LENGTH] = {};   // the crash guard's marker file, while it exists
	void RemoveVblankPendingMarker();
	void EnableVblankSemControl();
	void DisableVblankSemControl();
	void StartRetrace();
	void StopRetrace();
	void RetraceLoop();
	static status_t RetraceThreadEntry(void *arg);

	NvKmsBitmap fCursor, fNewCursor;
	struct {
		int32 x;
		int32 y;
	} fCursorPos, fCursorHotSpot {};
	bool fCursorVisible = false;

	NvAccelerant(int devFd);

	NVDpyId FindConnectedDisplay(NVDpyIdList validDpys);
	bool ValidateMode(const NvKmsMode &mode);

	void UpdateCursor(bool updateImage, bool updatePos);

public:
	static NvAccelerant *Instance() {return sInstance;}

	~NvAccelerant();

	sem_id RetraceSemaphore() const {return fRetraceSem;}

	static void Init(int fd);
	static void Clone(void* data);
	void Uninit();

	ssize_t CloneInfoSize();
	void GetCloneInfo(void* data);
	void GetDeviceInfo(accelerant_device_info* adi);
	uint32 ModeCount();
	void GetModeList(display_mode* modes);
	status_t ProposeMode(display_mode *target, display_mode *low, display_mode *high);
	void SetDisplayMode(display_mode* modeToSet);
	void GetDisplayMode(display_mode* currentMode);
	void GetFrameBufferConfig(frame_buffer_config* frameBuffer);
	void GetPixelClockLimits(display_mode* dm, uint32* low /* in kHz */, uint32* high);

	uint32 DpmsCapabilities();
	uint32 DpmsMode();
	void SetDpmsMode(uint32 dpms_flags);
	void GetPreferredDisplayMode(display_mode* preferredMode);
	void GetMonitorInfo(monitor_info* info);
	void GetEdidInfo(void* info, uint32 size, uint32* _version);

	void MoveCursor(uint16 x, uint16 y);
	void ShowCursor(bool isVisible);
	void SetCursorShape(uint16 width, uint16 height, uint16 hotX, uint16 hotY, const uint8* andMask, const uint8* xorMask);
	void SetCursorBitmap(uint16 width, uint16 height, uint16 hotX, uint16 hotY, color_space colorSpace, uint16 bytesPerRow, const uint8* bitmapData);
};


NvAccelerant *NvAccelerant::sInstance {};


NvAccelerant::NvAccelerant(int devFd):
	fDevFd(dup(devFd)),
	fRmDev(fRm, 0), // TODO: do not hardcode rmDeviceId
	fKmsDev(fKms, 0)
{
	if (!(fKmsDev.Info().numDisps > 0)) {
		RaiseErrno(ENODEV);
	}
	fDisp = fKmsDev.Info().dispHandles[0];

	NVDpyIdList validDpys;
	{
		NvKmsQueryDispParams params {};
		params.request.deviceHandle = fKmsDev.Get();
		params.request.dispHandle = fDisp;
		CheckErrno(fKms.Control(NVKMS_IOCTL_QUERY_DISP, &params, sizeof(params)));

		validDpys = params.reply.validDpys;
	}
	const int32 totalAttempts = 10;
	for (int32 i = 0; i < totalAttempts; i++) {
		fDpyId = FindConnectedDisplay(validDpys);
		if (!nvDpyIdIsInvalid(fDpyId)) {
			break;
		}
		debug_printf("nvidia_gsp: [%" B_PRId32 "/%" B_PRId32 "]: no connected displays\n", i, totalAttempts);
		snooze(100000);
	}
	if (nvDpyIdIsInvalid(fDpyId)) {
		RaiseErrno(ENODEV);
	}

	fHead = 0;

	{
		NvKmsGrabOwnershipParams params {};
		params.request.deviceHandle = fKmsDev.Get();
		CheckErrno(fKms.Control(NVKMS_IOCTL_GRAB_OWNERSHIP, &params, sizeof(params)));
	}

	for (NvU32 i = 0;; i++) {
		NvKmsValidateModeIndexParams params {
			.request = {
				.deviceHandle = fKmsDev.Get(),
				.dispHandle = fDisp,
				.dpyId = fDpyId,
				.modeIndex = i,
			},
		};
		CheckErrno(fKms.Control(NVKMS_IOCTL_VALIDATE_MODE_INDEX, &params, sizeof(params)));
		if (params.reply.end) {
			break;
		}
		if (!ValidateMode(params.reply.mode)) {
			continue;
		}
		fModeList.push_back(params.reply.mode);
	}
}

NVDpyId NvAccelerant::FindConnectedDisplay(NVDpyIdList validDpys)
{
	NVDpyId curDpyId = nvNextDpyIdInDpyIdListUnsorted(nvInvalidDpyId(), validDpys);
	while (!nvDpyIdIsInvalid(curDpyId)) {
		NvKmsQueryDpyDynamicDataParams params {};
		params.request.deviceHandle = fKmsDev.Get();
		params.request.dispHandle = fDisp;
		params.request.dpyId = curDpyId;
		CheckErrno(fKms.Control(NVKMS_IOCTL_QUERY_DPY_DYNAMIC_DATA, &params, sizeof(params)));
		if (params.reply.connected || params.reply.edid.valid) {
			break;
		}
		curDpyId = nvNextDpyIdInDpyIdListUnsorted(curDpyId, validDpys);
	}
	return curDpyId;
}

bool NvAccelerant::ValidateMode(const NvKmsMode &mode)
{
	NvKmsValidateModeParams params {};
	params.request.deviceHandle = fKmsDev.Get();
	params.request.dispHandle = fDisp;
	params.request.dpyId = fDpyId;
	params.request.mode = mode;
	CheckErrno(fKms.Control(NVKMS_IOCTL_VALIDATE_MODE, &params, sizeof(params)));
	return params.reply.valid;
}

NvAccelerant::~NvAccelerant()
{
	StopRetrace();
}

void NvAccelerant::EnableVblankSemControl()
{
	if (fVblankSemControlEnabled) {
		return;
	}
	if (!fVblankData.IsSet()) {
		// 64x16 pixels of 4 bytes with a pitch of 256: 4096 bytes, far more than sizeof(NvKmsVblankSemControlData)
		fVblankData = NvKmsBitmap(fRmDev, fKmsDev, 64, 16, B_RGBA32);
	}
	memset(fVblankData.Bits(), 0, fVblankData.BitsLength());

	NvKmsEnableVblankSemControlParams params {};
	params.request.deviceHandle = fKmsDev.Get();
	params.request.dispHandle = fDisp;
	params.request.headMask = 1U << fHead;
	params.request.surfaceHandle = fVblankData.Surface().Get();
	params.request.surfaceOffset = 0;
	CheckErrno(fKms.Control(NVKMS_IOCTL_ENABLE_VBLANK_SEM_CONTROL, &params, sizeof(params)));
	fVblankSemControl = params.reply.vblankSemControlHandle;
	fVblankSemControlEnabled = true;
}

void NvAccelerant::DisableVblankSemControl()
{
	if (!fVblankSemControlEnabled) {
		return;
	}
	fVblankSemControlEnabled = false;

	NvKmsDisableVblankSemControlParams params {};
	params.request.deviceHandle = fKmsDev.Get();
	params.request.dispHandle = fDisp;
	params.request.vblankSemControlHandle = fVblankSemControl;
	try {
		CheckErrno(fKms.Control(NVKMS_IOCTL_DISABLE_VBLANK_SEM_CONTROL, &params, sizeof(params)));
	} catch (const std::system_error &ex) {
		debug_printf("[!] nvidia_gsp: disabling vblank sem control: %s\n", ex.what());
	}
}

void NvAccelerant::RemoveVblankPendingMarker()
{
	if (fVblankPendingPath[0] != '\0') {
		unlink(fVblankPendingPath);
		sync();
		fVblankPendingPath[0] = '\0';
	}
}

status_t NvAccelerant::RetraceThreadEntry(void *arg)
{
	((NvAccelerant*)arg)->RetraceLoop();
	return B_OK;
}

void NvAccelerant::RetraceLoop()
{
	const volatile NvKmsVblankSemControlData *data = (const volatile NvKmsVblankSemControlData*)fVblankData.Bits();
	NvU64 last = data->head[fHead].vblankCount;
	NvU64 first = last;
	bigtime_t firstTime = system_time();
	bool reported = false;

	// The counter is polled, but not all the time: after a vblank the thread sleeps for most of a frame (the length of the
	// last one) and only polls closely near the next. Polling every 250 us all the time kept a CPU thread busy.
	bigtime_t lastChange = system_time();
	bigtime_t period = 16667;
	bigtime_t pollGap = 500;

	while (!fRetraceStop) {
		NvU64 count = data->head[fHead].vblankCount;
		if (count != last) {
			const bigtime_t now = system_time();
			const bigtime_t gap = (now - lastChange) / (bigtime_t)(count - last);
			// (a frame between 2 ms and 50 ms: anything else is a pause in the display, not a refresh rate)
			if (gap >= 2000 && gap <= 50000)
				period = gap;
			lastChange = now;
			last = count;
			int32 waiting = 0;
			if (get_sem_count(fRetraceSem, &waiting) == B_OK && waiting < 1) {
				release_sem_etc(fRetraceSem, 1, B_DO_NOT_RESCHEDULE);
			}
			if (fVblankPendingPath[0] != '\0' && last - first >= 1200) {
				// about 20 seconds of normal retrace: the guard has done its job
				RemoveVblankPendingMarker();
				debug_printf("nvidia_gsp: retrace has been running normally for a while, guard file removed\n");
			}
			if (!reported && last - first >= 240) {
				// once: what refresh rate the vblank count shows (the kernel log is the only place to see it)
				bigtime_t elapsed = system_time() - firstTime;
				debug_printf("nvidia_gsp: retrace: %" B_PRIu64 " vblanks in %" B_PRId64 " us (%.2f Hz)\n",
					(uint64)(last - first), (int64)elapsed, (last - first) * 1000000.0 / elapsed);
				reported = true;
			}
		}
		const bigtime_t sinceChange = system_time() - lastChange;
		if (sinceChange < period * 3 / 4) {
			// far from the next vblank: sleep until it is close
			snooze(period * 3 / 4 - sinceChange);
		} else if (sinceChange > period * 4) {
			// no vblank for a while (the display is off): look rarely
			snooze(5000);
		} else {
			snooze(pollGap);
		}
	}
}

void NvAccelerant::StartRetrace()
{
	// Retrace (vblank) is on by default, with a crash guard: a marker file is written (and the disk synced) before vblank is
	// enabled and removed after the retrace thread has run normally for a while. If the marker is still there at the next start,
	// the last attempt did not finish (a kernel panic, say), so vblank stays off from then on (nvidia_gsp_no_vblank is created;
	// delete it to try again) instead of repeating the failure on every boot. Creating nvidia_gsp_no_vblank by hand turns it off.
	{
		char dir[B_PATH_NAME_LENGTH], noPath[B_PATH_NAME_LENGTH];
		struct stat st;
		if (find_directory(B_USER_SETTINGS_DIRECTORY, -1, false, dir, sizeof(dir)) != B_OK) {
			debug_printf("nvidia_gsp: retrace off (no settings directory)\n");
			return;
		}
		snprintf(noPath, sizeof(noPath), "%s/nvidia_gsp_no_vblank", dir);
		snprintf(fVblankPendingPath, sizeof(fVblankPendingPath), "%s/nvidia_gsp_vblank_pending", dir);
		if (stat(noPath, &st) == 0) {
			debug_printf("nvidia_gsp: retrace off (%s exists)\n", noPath);
			fVblankPendingPath[0] = '\0';
			return;
		}
		if (stat(fVblankPendingPath, &st) == 0) {
			debug_printf("nvidia_gsp: the last start with vblank did not finish: retrace stays off (delete %s to try again)\n",
				noPath);
			int fd = open(noPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
			if (fd >= 0) {
				const char note[] = "vblank was turned off because the last start with it did not finish; delete this file to try again\n";
				write(fd, note, sizeof(note) - 1);
				close(fd);
			}
			unlink(fVblankPendingPath);
			sync();
			fVblankPendingPath[0] = '\0';
			return;
		}
		int fd = open(fVblankPendingPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd < 0) {
			debug_printf("nvidia_gsp: retrace off (cannot write the guard file)\n");
			fVblankPendingPath[0] = '\0';
			return;
		}
		close(fd);
		sync();
	}

	try {
		EnableVblankSemControl();
	} catch (const std::system_error &ex) {
		debug_printf("[!] nvidia_gsp: no vblank (retrace semaphore not offered): %s\n", ex.what());
		RemoveVblankPendingMarker();
		return;
	}
	fRetraceSem = create_sem(0, "nvidia_gsp retrace");
	if (fRetraceSem < 0) {
		DisableVblankSemControl();
		RemoveVblankPendingMarker();
		return;
	}
	fRetraceStop = false;
	fRetraceThread = spawn_thread(RetraceThreadEntry, "nvidia_gsp retrace", B_REAL_TIME_DISPLAY_PRIORITY, this);
	if (fRetraceThread < 0) {
		delete_sem(fRetraceSem);
		fRetraceSem = -1;
		DisableVblankSemControl();
		RemoveVblankPendingMarker();
		return;
	}
	resume_thread(fRetraceThread);
	debug_printf("nvidia_gsp: retrace semaphore %" B_PRId32 " enabled\n", fRetraceSem);
}

void NvAccelerant::StopRetrace()
{
	if (fRetraceThread >= 0) {
		fRetraceStop = true;
		status_t result;
		wait_for_thread(fRetraceThread, &result);
		fRetraceThread = -1;
	}
	if (fRetraceSem >= 0) {
		delete_sem(fRetraceSem);
		fRetraceSem = -1;
	}
	DisableVblankSemControl();
}

void NvAccelerant::Init(int fd)
{
	TRACE_CALL("NvAccelerant::Init\n");

	sInstance = new NvAccelerant(fd);
	// only the accelerant that app_server initialises serves retrace; clones (Clone()) do not
	sInstance->StartRetrace();
}

static const char kCloneInfo[] = "/dev/graphics/nvidia0"; // FIXME

ssize_t NvAccelerant::CloneInfoSize()
{
	TRACE_CALL("NvAccelerant::CloneInfoSize\n");

	return strlen(kCloneInfo) + 1;
}

void NvAccelerant::GetCloneInfo(void* data)
{
	TRACE_CALL("NvAccelerant::GetCloneInfo\n");

	strcpy((char*)data, kCloneInfo);
}

void NvAccelerant::Clone(void* data)
{
	TRACE_CALL("NvAccelerant::Clone\n");

	FileDesc devFd(open((char*)data, O_RDWR | O_CLOEXEC));
	CheckErrno(devFd.Get());

	sInstance = new NvAccelerant(devFd.Get());
}

void NvAccelerant::Uninit()
{
	TRACE_CALL("NvAccelerant::Uninit\n");

	delete sInstance;
	sInstance = nullptr;
}

void NvAccelerant::GetDeviceInfo(accelerant_device_info* adi)
{
	TRACE_CALL("NvAccelerant::GetDeviceInfo\n");

	NV2080_CTRL_GPU_GET_NAME_STRING_PARAMS getNameParams = {
		.gpuNameStringFlags = NV2080_CTRL_GPU_GET_NAME_STRING_FLAGS_TYPE_ASCII,
	};
	fRmDev.Subdevice().Control(NV2080_CTRL_CMD_GPU_GET_NAME_STRING, &getNameParams, sizeof(getNameParams));

	NV2080_CTRL_GPU_GET_SHORT_NAME_STRING_PARAMS getShortNameParams {};
	fRmDev.Subdevice().Control(NV2080_CTRL_CMD_GPU_GET_SHORT_NAME_STRING, &getShortNameParams, sizeof(getShortNameParams));

	adi->version = B_ACCELERANT_VERSION;
	strlcpy(adi->name, (char*)getNameParams.gpuNameString.ascii, sizeof(adi->name));
	strlcpy(adi->chipset, (char*)getShortNameParams.gpuShortNameString, sizeof(adi->chipset));
	strcpy(adi->serial_no, "?");
	adi->memory = 0x20000000; // FIXME
	adi->dac_speed = 0;
}


uint32 NvAccelerant::ModeCount()
{
	TRACE_CALL("NvAccelerant::ModeCount\n");

	return fModeList.size();
}

void NvAccelerant::GetModeList(display_mode* mode)
{
	TRACE_CALL("NvAccelerant::GetModeList\n");

	int32 i = 0;
	for (const auto &nvKmsMode: fModeList) {
		mode[i++] = ToHaikuMode(nvKmsMode);
	}
}

static bool ModeTimingsEqual(const display_timing &a, const display_timing &b)
{
	return
		a.pixel_clock  == b.pixel_clock &&
		a.h_display    == b.h_display &&
		a.h_sync_start == b.h_sync_start &&
		a.h_sync_end   == b.h_sync_end &&
		a.h_total      == b.h_total &&
		a.v_display    == b.v_display &&
		a.v_sync_start == b.v_sync_start &&
		a.v_sync_end   == b.v_sync_end &&
		a.v_total      == b.v_total &&
		a.flags        == b.flags;
}

bool IsDisplayModeWithinBounds(display_mode &mode, const display_mode &low, const display_mode &high)
{
	if (mode.timing.h_display < low.timing.h_display
		|| mode.timing.h_display > high.timing.h_display
		|| mode.timing.h_sync_start < low.timing.h_sync_start
		|| mode.timing.h_sync_start > high.timing.h_sync_start
		|| mode.timing.h_sync_end < low.timing.h_sync_end
		|| mode.timing.h_sync_end > high.timing.h_sync_end
		|| mode.timing.h_total < low.timing.h_total
		|| mode.timing.h_total > high.timing.h_total)
		return false;

	if (mode.timing.v_display < low.timing.v_display
		|| mode.timing.v_display > high.timing.v_display
		|| mode.timing.v_sync_start < low.timing.v_sync_start
		|| mode.timing.v_sync_start > high.timing.v_sync_start
		|| mode.timing.v_sync_end < low.timing.v_sync_end
		|| mode.timing.v_sync_end > high.timing.v_sync_end
		|| mode.timing.v_total < low.timing.v_total
		|| mode.timing.v_total > high.timing.v_total)
		return false;

	if (mode.timing.pixel_clock > high.timing.pixel_clock
		|| mode.timing.pixel_clock < low.timing.pixel_clock)
		return false;

	if (mode.virtual_width > high.virtual_width
		|| mode.virtual_width < low.virtual_width)
		return false;

	if (mode.virtual_height > high.virtual_height
		|| mode.virtual_height < low.virtual_height)
		return false;

	return true;
}

status_t NvAccelerant::ProposeMode(display_mode *target, display_mode *low, display_mode *high)
{
	TRACE_CALL("NvAccelerant::ProposeMode\n");

	for (int32 i = 0; i < fModeList.size(); i++) {
		const auto &nvKmsMode = fModeList[i];
		const auto mode = ToHaikuMode(nvKmsMode);
		if (ModeTimingsEqual(target->timing, mode.timing)) {
			return IsDisplayModeWithinBounds(*target, *low, *high) ? B_OK : B_BAD_VALUE;
		}
	}

	uint32 reqRefreshRate = CalcRefreshRate(target->timing);
	int32 bestCandidateIdx = -1;
	for (int32 i = 0; i < fModeList.size(); i++) {
		const auto &nvKmsMode = fModeList[i];
		const auto timings = ToHaikuModeTimings(nvKmsMode.timings);
		if (
			timings.h_display == target->timing.h_display &&
			timings.v_display == target->timing.v_display &&
			(timings.flags & B_TIMING_INTERLACED) == (target->timing.flags & B_TIMING_INTERLACED)
		) {
			if (bestCandidateIdx < 0 || std::abs((int64)nvKmsMode.timings.RRx1k - (int64)reqRefreshRate) < std::abs((int64)fModeList[bestCandidateIdx].timings.RRx1k - (int64)reqRefreshRate)) {
				bestCandidateIdx = i;
			}
		}
	}
	if (bestCandidateIdx < 0) {
		return B_ERROR;
	}

	target->timing = ToHaikuModeTimings(fModeList[bestCandidateIdx].timings);

	return IsDisplayModeWithinBounds(*target, *low, *high) ? B_OK : B_BAD_VALUE;
}

void NvAccelerant::SetDisplayMode(display_mode* modeToSet)
{
	TRACE_CALL("NvAccelerant::SetDisplayMode\n");

	if (
		modeToSet->virtual_width != modeToSet->timing.h_display ||
		modeToSet->virtual_height != modeToSet->timing.v_display ||
		modeToSet->h_display_start != 0 ||
		modeToSet->v_display_start != 0
	) {
		RaiseErrno(EINVAL);
	}

	// app_server sets the mode again on every workspace switch, also when it is the one that is set already. Doing the whole
	// modeset again (the head is shut down and brought up, a new frame buffer is made and the old one dropped) takes long
	// enough for app_server's compositor to be at work with the screen it has just let go of (it crashed in
	// Compositor::_Present), and blanks the screen for no reason. The same mode on the same frame buffer is left as it is.
	if (fFramebuffer.IsSet() && fCurrentMode.timings.hVisible != 0) {
		// (the mode that was set is compared with the one asked for as it would be set: the same conversion on both sides)
		const NvModeTimings &set = fCurrentMode.timings;
		const NvModeTimings wanted = ToNvKmsMode(*modeToSet).timings;
		if (set.pixelClockHz == wanted.pixelClockHz
			&& set.hVisible == wanted.hVisible && set.hSyncStart == wanted.hSyncStart
			&& set.hSyncEnd == wanted.hSyncEnd && set.hTotal == wanted.hTotal
			&& set.vVisible == wanted.vVisible && set.vSyncStart == wanted.vSyncStart
			&& set.vSyncEnd == wanted.vSyncEnd && set.vTotal == wanted.vTotal
			&& set.interlaced == wanted.interlaced
			&& set.hSyncPos == wanted.hSyncPos && set.vSyncPos == wanted.vSyncPos
			&& modeToSet->virtual_width == fFramebuffer.Width()
			&& modeToSet->virtual_height == fFramebuffer.Height()
			&& (color_space)modeToSet->space == fFramebuffer.ColorSpace()) {
			TRACE_CALL("NvAccelerant::SetDisplayMode: this mode is set already\n");
			return;
		}
	}

	{
		char infoString[NVKMS_MODE_VALIDATION_MAX_INFO_STRING_LENGTH] {};
		NvKmsValidateModeParams params {};
		params.request.deviceHandle = fKmsDev.Get();
		params.request.dispHandle = fDisp;
		params.request.dpyId = fDpyId;
		params.request.modeValidation.overrides = NVKMS_MODE_VALIDATION_NO_RRX1K_CHECK;
		params.request.mode = ToNvKmsMode(*modeToSet);
		params.request.infoStringSize = NVKMS_MODE_VALIDATION_MAX_INFO_STRING_LENGTH;
		params.request.pInfoString = nvKmsPointerToNvU64(infoString);
		CheckErrno(fKms.Control(NVKMS_IOCTL_VALIDATE_MODE, &params, sizeof(params)));
		if (!params.reply.valid) {
			debug_printf("[!] mode validation failed\n");
			debug_printf("%s", infoString);
			RaiseErrno(EINVAL);
		}
	}

	NvKmsBitmap newFramebuffer(fRmDev, fKmsDev, modeToSet->virtual_width, modeToSet->virtual_height, (color_space)modeToSet->space);

	// the head is shut down and brought up again: the vblank sem control has to be enabled again afterwards
	DisableVblankSemControl();

	{
		NvKmsSetModeParams params {};
		params.request.deviceHandle = fKmsDev.Get();
		params.request.commit = true;
		params.request.requestedDispsBitMask |= 1U << 0;
		params.request.disp[0].requestedHeadsBitMask |= 1U << 0;
		params.request.disp[0].head[0].dpyIdList = nvAddDpyIdToEmptyDpyIdList(fDpyId);
		params.request.disp[0].head[0].mode = ToNvKmsMode(*modeToSet);
		params.request.disp[0].head[0].modeValidationParams.overrides = NVKMS_MODE_VALIDATION_NO_RRX1K_CHECK;
		params.request.disp[0].head[0].viewPortOut = {.x = 0, .y = 0, .width = modeToSet->timing.h_display, .height = modeToSet->timing.v_display};
		params.request.disp[0].head[0].viewPortSizeIn = {.width = modeToSet->timing.h_display, .height = modeToSet->timing.v_display};
		params.request.disp[0].head[0].flip.layer[NVKMS_MAIN_LAYER].surface.handle[0] = newFramebuffer.Surface().Get();
		params.request.disp[0].head[0].flip.layer[NVKMS_MAIN_LAYER].surface.specified = true;
		params.request.disp[0].head[0].flip.layer[NVKMS_MAIN_LAYER].sizeIn.val = {.width = newFramebuffer.Width(), .height = newFramebuffer.Height()};
		params.request.disp[0].head[0].flip.layer[NVKMS_MAIN_LAYER].sizeIn.specified = true;
		params.request.disp[0].head[0].flip.layer[NVKMS_MAIN_LAYER].sizeOut.val = {.width = newFramebuffer.Width(), .height = newFramebuffer.Height()};
		params.request.disp[0].head[0].flip.layer[NVKMS_MAIN_LAYER].sizeOut.specified = true;

		try {
			CheckErrno(fKms.Control(NVKMS_IOCTL_SET_MODE, &params, sizeof(params)));
		} catch (const std::system_error&) {
			debug_printf("[!] NvAccelerant: SetMode failed\n");
			debug_printf("  status: %d\n", params.reply.status);
			debug_printf("  disp[0].status: %d\n", params.reply.disp[0].status);
			debug_printf("  disp[0].head[0].status: %d\n", params.reply.disp[0].head[0].status);
			throw;
		}
	}
	fCurrentMode = ToNvKmsMode(*modeToSet);

	fOldFramebuffer = std::move(fFramebuffer);
	fFramebuffer = std::move(newFramebuffer);

	if (fRetraceSem >= 0) {
		try {
			EnableVblankSemControl();
		} catch (const std::system_error &ex) {
			debug_printf("[!] nvidia_gsp: vblank not available after the mode change: %s\n", ex.what());
		}
	}
}

void NvAccelerant::GetDisplayMode(display_mode* currentMode)
{
	TRACE_CALL("NvAccelerant::GetDisplayMode\n");

	if (fCurrentMode.timings.hVisible == 0) {
		RaiseErrno(ENOENT);
	}
	*currentMode = ToHaikuMode(fCurrentMode);
}

void NvAccelerant::GetFrameBufferConfig(frame_buffer_config* frameBuffer)
{
	TRACE_CALL("NvAccelerant::GetFrameBufferConfig\n");

	if (!fFramebuffer.IsSet()) {
		RaiseErrno(ENOENT);
	}
	frameBuffer->frame_buffer = fFramebuffer.Bits();
	frameBuffer->frame_buffer_dma = nullptr;
	frameBuffer->bytes_per_row = fFramebuffer.BytesPerRow();
}

void NvAccelerant::GetPixelClockLimits(display_mode* dm, uint32* low, uint32* high)
{
	TRACE_CALL("NvAccelerant::GetPixelClockLimits\n");

	*low = UINT32_MAX;
	*high = 0;

	for (int32 i = 0; i < fModeList.size(); i++) {
		const auto &nvKmsMode = fModeList[i];
		const auto timing = ToHaikuModeTimings(nvKmsMode.timings);
		if (
			timing.h_display == dm->timing.h_display &&
			timing.v_display == dm->timing.v_display &&
			(timing.flags & B_TIMING_INTERLACED) == (dm->timing.v_display & B_TIMING_INTERLACED)
		) {
			*low = std::min(*low, timing.pixel_clock);
			*high = std::max(*high, timing.pixel_clock);
		}
	}
	if (*low > *high) {
		RaiseErrno(B_ERROR);
	}
}

uint32 NvAccelerant::DpmsCapabilities()
{
	TRACE_CALL("NvAccelerant::DpmsCapabilities\n");

	return B_DPMS_ON | B_DPMS_OFF;
}

uint32 NvAccelerant::DpmsMode()
{
	TRACE_CALL("NvAccelerant::DpmsMode\n");

	switch (fDpmsState) {
		case NV_KMS_DPY_ATTRIBUTE_DPMS_ON:
			return B_DPMS_ON;
		case NV_KMS_DPY_ATTRIBUTE_DPMS_OFF:
			return B_DPMS_OFF;
		default:
			return B_DPMS_OFF;
	}
}

void NvAccelerant::SetDpmsMode(uint32 dpms_flags)
{
	TRACE_CALL("NvAccelerant::SetDpmsMode\n");

	NvS64 value;
	switch (dpms_flags) {
		case B_DPMS_ON:
			value = NV_KMS_DPY_ATTRIBUTE_DPMS_ON;
			break;
		case B_DPMS_OFF:
			value = NV_KMS_DPY_ATTRIBUTE_DPMS_OFF;
			break;
		default:
			RaiseErrno(EINVAL);
	}

	{
		NvKmsSetDpyAttributeParams params {};
		params.request.deviceHandle = fKmsDev.Get();
		params.request.dispHandle = fDisp;
		params.request.dpyId = fDpyId;
		params.request.attribute = NV_KMS_DPY_ATTRIBUTE_DPMS;
		params.request.value = value;
		CheckErrno(fKms.Control(NVKMS_IOCTL_SET_DPY_ATTRIBUTE, &params, sizeof(params)));
	}
	fDpmsState = (NvKmsDpyAttributeDpmsValue)value;
}

void NvAccelerant::GetPreferredDisplayMode(display_mode* preferredMode)
{
	TRACE_CALL("NvAccelerant::GetPreferredDisplayMode\n");

	for (NvU32 i = 0;; i++) {
		NvKmsValidateModeIndexParams params {};
		params.request.deviceHandle = fKmsDev.Get();
		params.request.dispHandle = fDisp;
		params.request.dpyId = fDpyId;
		params.request.modeIndex = i;
		CheckErrno(fKms.Control(NVKMS_IOCTL_VALIDATE_MODE_INDEX, &params, sizeof(params)));
		if (params.reply.end)
			break;

		if (params.reply.preferredMode) {
			*preferredMode = ToHaikuMode(params.reply.mode);
			return;
		}
	}

	RaiseErrno(ENOENT);
}

void NvAccelerant::GetMonitorInfo(monitor_info* info)
{
	TRACE_CALL("NvAccelerant::GetMonitorInfo\n");

	RaiseErrno(ENOSYS);
}

void NvAccelerant::GetEdidInfo(void* info, uint32 size, uint32* _version)
{
	TRACE_CALL("NvAccelerant::GetEdidInfo\n");

	if (size < sizeof(struct edid1_info)) {
		RaiseErrno(B_BUFFER_OVERFLOW);
	}

	{
		NvKmsQueryDpyDynamicDataParams params {};
		params.request.deviceHandle = fKmsDev.Get();
		params.request.dispHandle = fDisp;
		params.request.dpyId = fDpyId;
		CheckErrno(fKms.Control(NVKMS_IOCTL_QUERY_DPY_DYNAMIC_DATA, &params, sizeof(params)));
		if (!params.reply.edid.valid) {
			RaiseErrno(B_ERROR);
		}
		edid_decode((edid1_info*)info, (const edid1_raw*)params.reply.edid.buffer);
		*_version = EDID_VERSION_1;
	}
}


void NvAccelerant::MoveCursor(uint16 x, uint16 y)
{
	fCursorPos.x = x;
	fCursorPos.y = y;
	UpdateCursor(false, true);
}

void NvAccelerant::ShowCursor(bool isVisible)
{
	if (fCursorVisible == isVisible) {
		return;
	}
	fCursorVisible = !fCursorVisible;
	UpdateCursor(true, false);
}

void NvAccelerant::UpdateCursor(bool updateImage, bool updatePos)
{
	if (updateImage) {
		NvKmsSetCursorImageParams params {
			.request = {
				.deviceHandle = fKmsDev.Get(),
				.dispHandle = fDisp,
				.head = fHead,
				.common = {
					.surfaceHandle = {
						fCursorVisible ? (fNewCursor.IsSet() ? fNewCursor.Surface().Get() : fCursor.Surface().Get()) : 0,
					},
					.cursorCompParams = {
						.blendingMode = {
							NVKMS_COMPOSITION_BLENDING_MODE_PREMULT_ALPHA,
							NVKMS_COMPOSITION_BLENDING_MODE_PREMULT_ALPHA,
						}
					},
				},
			},
		};
		CheckErrno(fKms.Control(NVKMS_IOCTL_SET_CURSOR_IMAGE, &params, sizeof(params)));
		if (fNewCursor.IsSet()) {
			fCursor = std::move(fNewCursor);
		}
	}

	if (updatePos) {
		NvKmsMoveCursorParams params {
			.request = {
				.deviceHandle = fKmsDev.Get(),
				.dispHandle = fDisp,
				.head = fHead,
				.common = {
					.x = (NvS16)(fCursorPos.x - fCursorHotSpot.x),
					.y = (NvS16)(fCursorPos.y - fCursorHotSpot.y),
				},
			},
		};
		CheckErrno(fKms.Control(NVKMS_IOCTL_MOVE_CURSOR, &params, sizeof(params)));
	}
}

void NvAccelerant::SetCursorShape(uint16 width, uint16 height, uint16 hotX, uint16 hotY, const uint8* andMask, const uint8* xorMask)
{
	RaiseErrno(ENOSYS);
}

void NvAccelerant::SetCursorBitmap(uint16 width, uint16 height, uint16 hotX, uint16 hotY, color_space colorSpace, uint16 bytesPerRow, const uint8* bitmapData)
{
	int32 cursorWidth;
	int32 cursorHeight;
	if (width > 256 || height > 256) {
		RaiseErrno(EINVAL);
	} else if (width > 128 || height > 128) {
		cursorWidth = 256;
		cursorHeight = 256;
	} else if (width > 64 || height > 64) {
		cursorWidth = 128;
		cursorHeight = 128;
	} else if (width > 32 || height > 32) {
		cursorWidth = 64;
		cursorHeight = 64;
	} else {
		cursorWidth = 32;
		cursorHeight = 32;
	}

	NvKmsBitmap newCursor(fRmDev, fKmsDev, cursorWidth, cursorHeight, colorSpace);
	memset(newCursor.Bits(), 0, newCursor.BitsLength());
	auto dstLine = (uint8*)newCursor.Bits();
	auto srcLine = bitmapData;
	for (int32 y = 0; y < height; y++) {
		memcpy(dstLine, srcLine, 4*width /* FIXME */);
		dstLine += newCursor.BytesPerRow();
		srcLine += bytesPerRow;
	}

	fNewCursor = std::move(newCursor);
	fCursorHotSpot.x = hotX;
	fCursorHotSpot.y = hotY;

	if (fCursorVisible) {
		UpdateCursor(true, true);
	}
}


_EXPORT void *get_accelerant_hook(uint32 feature, void *data)
{
	switch (feature) {
		case B_INIT_ACCELERANT: {
			init_accelerant fn = [](int fd) {
				try {
					NvAccelerant::Init(fd);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}
		case B_ACCELERANT_CLONE_INFO_SIZE: {
			accelerant_clone_info_size fn = []() {
				return NvAccelerant::Instance()->CloneInfoSize();
			};
			return (void*)fn;
		}
		case B_GET_ACCELERANT_CLONE_INFO: {
			get_accelerant_clone_info fn = [](void* data) {
				return NvAccelerant::Instance()->GetCloneInfo(data);
			};
			return (void*)fn;
		}
		case B_CLONE_ACCELERANT: {
			clone_accelerant fn = [](void *data) {
				try {
					NvAccelerant::Clone(data);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}
		case B_UNINIT_ACCELERANT: {
			uninit_accelerant fn = []() {
				try {
					NvAccelerant::Instance()->Uninit();
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
				}
			};
			return (void*)fn;
		}
		case B_GET_ACCELERANT_DEVICE_INFO: {
			get_accelerant_device_info fn = [](accelerant_device_info* adi) {
				try {
					NvAccelerant::Instance()->GetDeviceInfo(adi);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}

		case B_ACCELERANT_MODE_COUNT: {
			accelerant_mode_count fn = []() -> uint32 {
				try {
					return NvAccelerant::Instance()->ModeCount();
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return 0;
				}
			};
			return (void*)fn;
		}
		case B_GET_MODE_LIST: {
			get_mode_list fn = [](display_mode* modes) {
				try {
					NvAccelerant::Instance()->GetModeList(modes);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}
		case B_PROPOSE_DISPLAY_MODE: {
			propose_display_mode fn = [](display_mode *target, display_mode *low, display_mode *high) {
				try {
					return NvAccelerant::Instance()->ProposeMode(target, low, high);
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}
		case B_SET_DISPLAY_MODE: {
			set_display_mode fn = [](display_mode* modeToSet) {
				try {
					NvAccelerant::Instance()->SetDisplayMode(modeToSet);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}
		case B_GET_DISPLAY_MODE: {
			get_display_mode fn = [](display_mode* currentMode) {
				try {
					NvAccelerant::Instance()->GetDisplayMode(currentMode);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}
		case B_GET_FRAME_BUFFER_CONFIG: {
			get_frame_buffer_config fn = [](frame_buffer_config* frameBuffer) {
				try {
					NvAccelerant::Instance()->GetFrameBufferConfig(frameBuffer);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}
		case B_GET_PIXEL_CLOCK_LIMITS: {
			get_pixel_clock_limits fn = [](display_mode* dm, uint32* low, uint32* high) {
				try {
					NvAccelerant::Instance()->GetPixelClockLimits(dm, low, high);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}

		case B_DPMS_CAPABILITIES: {
			dpms_capabilities fn = []() -> uint32 {
				try {
					return NvAccelerant::Instance()->DpmsCapabilities();
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return 0;
				}
			};
			return (void*)fn;
		}
		case B_DPMS_MODE: {
			dpms_mode fn = []() -> uint32 {
				try {
					return NvAccelerant::Instance()->DpmsMode();
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return B_DPMS_ON;
				}
			};
			return (void*)fn;
		}
		case B_SET_DPMS_MODE: {
			set_dpms_mode fn = [](uint32 dpms_flags) {
				try {
					NvAccelerant::Instance()->SetDpmsMode(dpms_flags);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}
		case B_GET_PREFERRED_DISPLAY_MODE: {
			get_preferred_display_mode fn = [](display_mode* preferredMode) {
				try {
					NvAccelerant::Instance()->GetPreferredDisplayMode(preferredMode);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}
#if 0
		case B_GET_MONITOR_INFO: {
			get_monitor_info fn = [](monitor_info* info) {
				try {
					NvAccelerant::Instance()->GetMonitorInfo(info);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}
#endif
		case B_ACCELERANT_RETRACE_SEMAPHORE: {
			accelerant_retrace_semaphore fn = []() -> sem_id {
				NvAccelerant *acc = NvAccelerant::Instance();
				return acc != nullptr ? acc->RetraceSemaphore() : -1;
			};
			return (void*)fn;
		}
		case B_GET_EDID_INFO: {
			get_edid_info fn = [](void* info, uint32 size, uint32* _version) {
				try {
					NvAccelerant::Instance()->GetEdidInfo(info, size, _version);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}

#if 0
		case B_MOVE_CURSOR: {
			move_cursor fn = [](uint16 x, uint16 y) {
				try {
					NvAccelerant::Instance()->MoveCursor(x, y);
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
				}
			};
			return (void*)fn;
		}
#if 0
		case B_SET_CURSOR_SHAPE: {
			set_cursor_shape fn = [](uint16 width, uint16 height, uint16 hotX, uint16 hotY, const uint8* andMask, const uint8* xorMask) {
				try {
					NvAccelerant::Instance()->SetCursorShape(width, height, hotX, hotY, andMask, xorMask);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}
#endif
		case B_SHOW_CURSOR: {
			show_cursor fn = [](bool isVisible) {
				try {
					NvAccelerant::Instance()->ShowCursor(isVisible);
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
				}
			};
			return (void*)fn;
		}
		case B_SET_CURSOR_BITMAP: {
			set_cursor_bitmap fn = [](uint16 width, uint16 height, uint16 hotX, uint16 hotY, color_space colorSpace, uint16 bytesPerRow, const uint8* bitmapData) {
				try {
					NvAccelerant::Instance()->SetCursorBitmap(width, height, hotX, hotY, colorSpace, bytesPerRow, bitmapData);
					return B_OK;
				} catch (const std::system_error &ex) {
					debug_printf("[!] nvidia_gsp: %s\n", ex.what());
					return ToErrorCode(ex);
				}
			};
			return (void*)fn;
		}
#endif

		default:
			return nullptr;
	}
}
