#pragma once

#include <condition_variable>
#include <mutex>

#include <Accelerant.h>
#include <OS.h>
#include <Region.h>

#include <NvRmDevice.h>
#include <NvKmsDevice.h>
#include <NvKmsSurface.h>

#include <nvrm-helpers/NvGpuMemory.h>

#include "NvKmsBitmap.h"
#include "ScanoutUtils.h"


// Indirect framebuffer access (B_GET_READ_FRAME_BUFFER_CONFIG and friends):
// app_server does not touch the scanout buffers. It draws into a write buffer in
// cached system memory and asks for rectangles of it to be presented, and asks
// for rectangles of the screen to be copied into a read buffer, also in system
// memory, before reading them.
//
// Three scanout buffers in video memory: the one shown, the one a flip is queued
// to, and the one presents go to. Present() copies the presented rectangles from
// the write buffer into a buffer that is neither shown nor queued, after catching
// that buffer up on earlier presents from the most recently presented buffer
// (within video memory), and returns once the copies are done: the
// buffer then holds what app_server presented, and app_server may draw into the
// write buffer again. If no flip is queued, it flips to the buffer right away.
// Otherwise the buffer stays staged, later presents go to it as well, and a
// worker thread flips to it once the queued flip is shown. Presents thus never
// wait for vertical blanking.
//
// Read() copies rectangles of the most recently presented buffer into the read
// buffer.
//
// The buffers are always B_RGB32.
class IndirectFramebuffer {
public:
	struct Options {
		// Statistics in the syslog every second, and on destruction a comparison
		// of the shown buffer with the write buffer.
		bool debug = false;
	};

private:
	static constexpr uint32 kBufferCount = 3;
	static constexpr uint32 kNoBuffer = kBufferCount;

	struct Stats {
		bigtime_t start {};
		uint32 presents {};
		uint32 stagedPresents {};
		uint32 flips {};
		uint32 workerFlips {};
		uint32 reads {};
		uint32 rects {};
		uint32 copies {};
		uint64 uploadPixels {};
		uint64 catchUpPixels {};
		uint64 readPixels {};
		bigtime_t copyTime {};
		bigtime_t readTime {};
	};

	NvKmsDevice &fKmsDev;
	const NvU32 fHead;
	const Options fOptions;
	const uint32 fWidth;
	const uint32 fHeight;
	const uint32 fBytesPerRow;
	const size_t fSize;

	std::mutex fLock;
	std::condition_variable fCondition;

	LockedArea fWriteBuffer;
	LockedArea fReadBuffer;

	CopyEngine fCopy;
	NvGpuMemory fWriteGpu;
	NvGpuMemory fReadGpu;
	FlipNotifiers fNotifiers;

	NvKmsBitmap fBuffers[kBufferCount];
	GpuMapping fBufferGpu[kBufferCount];

	// Buffer shown, or about to be shown by the mode set.
	uint32 fShown = 0;
	// Buffer a flip is queued to, or kNoBuffer.
	uint32 fQueued = kNoBuffer;
	// The most recently presented buffer. When it is neither shown nor queued, it
	// is staged: the worker flips to it once the queued flip is shown.
	uint32 fLatest = 0;

	// What buffer i misses of the write buffer as of the last present.
	BRegion fMissing[kBufferCount];

	thread_id fWorker = -1;
	bool fQuit = false;

	Stats fStats;

	static BRegion ToRegion(const fill_rect_params *rects, uint32 rectCount, const clipping_rect &bounds);
	clipping_rect Bounds() const {return {0, 0, int32(fWidth) - 1, int32(fHeight) - 1};}

	uint64 AddCopies(const BRegion &region, NvU64 src, NvU64 dst);
	uint64 CopyRegion(const BRegion &region, NvU64 src, NvU64 dst);
	void Flip(uint32 buffer);
	uint32 PickPresentBuffer() const;

	static status_t WorkerEntry(void *arg);
	void Worker();

	void Verify();
	void LogStats();

public:
	// Allocates the buffers and shows nothing yet: the caller sets the mode with
	// FrontSurface() and a completion notifier from FillFrontNotifier(), then calls
	// Start().
	IndirectFramebuffer(
		NvRmDevice &rmDev,
		NvKmsDevice &kmsDev,
		NvU32 head,
		uint32 width,
		uint32 height,
		const Options &options
	);
	~IndirectFramebuffer();

	IndirectFramebuffer(const IndirectFramebuffer &other) = delete;
	IndirectFramebuffer &operator=(const IndirectFramebuffer &other) = delete;

	uint32 BytesPerRow() const {return fBytesPerRow;}
	void GetWriteConfig(frame_buffer_config &config) const;
	void GetReadConfig(frame_buffer_config &config) const;

	const NvKmsSurface &FrontSurface() const {return fBuffers[fShown].Surface();}
	void FillFrontNotifier(NvKmsCompletionNotifierDescription &notifier) const {fNotifiers.Fill(notifier, fShown);}

	// Starts the worker. `modeSet` tells that a mode set with FrontSurface() and
	// FillFrontNotifier() was just committed, and is waited for like a flip.
	void Start(bool modeSet);
	// Shows what was presented, waits for queued flips and stops the worker,
	// before the buffers stop being shown.
	void Stop();

	void Present(const fill_rect_params *rects, uint32 rectCount);
	void Read(const fill_rect_params *rects, uint32 rectCount);
};
