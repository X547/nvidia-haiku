#include "IndirectFramebuffer.h"

#include <string.h>

#include <algorithm>
#include <system_error>

#include <ErrorUtils.h>
#include <NvKmsApi.h>

#include <nvrm-helpers/NvChannel.h>


static constexpr uint32 kBytesPerPixel = 4;

// Small copies are done long before their completion interrupt arrives.
static constexpr bigtime_t kCopySpinTime = 200;

// Rectangles are copied in strips of at most this many lines, which run
// concurrently.
static constexpr int32 kStripLines = 256;

static constexpr int kFlipPollTimeoutMs = 1;


IndirectFramebuffer::IndirectFramebuffer(
	NvRmDevice &rmDev,
	NvKmsDevice &kmsDev,
	NvU32 head,
	uint32 width,
	uint32 height,
	const Options &options
):
	fKmsDev(kmsDev),
	fHead(head),
	fOptions(options),
	fWidth(width),
	fHeight(height),
	fBytesPerRow(ScanoutBytesPerRow(width)),
	fSize(AlignUp(size_t(fBytesPerRow) * height, B_PAGE_SIZE)),
	fWriteBuffer("indirect framebuffer write", fSize),
	fReadBuffer("indirect framebuffer read", fSize),
	fCopy(rmDev),
	fNotifiers(rmDev, kmsDev)
{
	if (width == 0 || height == 0 || width > 0x10000 || height > 0x10000) {
		RaiseErrno(EINVAL);
	}

	fWriteGpu.WrapUserSystem(rmDev, fCopy.VaSpace(), fWriteBuffer.Address(), fSize, B_PAGE_SIZE, false);
	fReadGpu.WrapUserSystem(rmDev, fCopy.VaSpace(), fReadBuffer.Address(), fSize, B_PAGE_SIZE, true);

	for (uint32 i = 0; i < kBufferCount; i++) {
		fBuffers[i] = NvKmsBitmap(rmDev, kmsDev, width, height, B_RGB32);
		if (uint32(fBuffers[i].BytesPerRow()) != fBytesPerRow) {
			RaiseErrno(EINVAL);
		}
		fBufferGpu[i].Map(rmDev, fCopy.VaSpace(), fBuffers[i].Memory().Get(), fSize);
		fNotifiers.Reset(i);
		fMissing[i].Set(Bounds());
	}

	// The buffer shown first starts as a copy of the (cleared) write buffer.
	CopyRegion(fMissing[fShown], fWriteGpu.GpuAddr(), fBufferGpu[fShown].GpuAddr());
	fMissing[fShown].MakeEmpty();

	fStats = {};
	fStats.start = system_time();

	debug_printf("nvidia_gsp: indirect framebuffer %" B_PRIu32 "x%" B_PRIu32 ", %" B_PRIu32 " buffers, copy class %#" B_PRIx32 "\n",
		fWidth, fHeight, kBufferCount, fCopy.CopyClass());
}


IndirectFramebuffer::~IndirectFramebuffer()
{
	Stop();
	if (fOptions.debug) {
		Verify();
	}
}


void IndirectFramebuffer::GetWriteConfig(frame_buffer_config &config) const
{
	config.frame_buffer = fWriteBuffer.Address();
	config.frame_buffer_dma = nullptr;
	config.bytes_per_row = fBytesPerRow;
}


void IndirectFramebuffer::GetReadConfig(frame_buffer_config &config) const
{
	config.frame_buffer = fReadBuffer.Address();
	config.frame_buffer_dma = nullptr;
	config.bytes_per_row = fBytesPerRow;
}


void IndirectFramebuffer::Start(bool modeSet)
{
	std::lock_guard lock(fLock);
	if (fWorker >= B_OK) {
		return;
	}
	if (modeSet) {
		fQueued = fShown;
	}
	fQuit = false;
	fWorker = spawn_thread(WorkerEntry, "indirect framebuffer flips", B_REAL_TIME_DISPLAY_PRIORITY, this);
	if (fWorker < B_OK) {
		const status_t res = fWorker;
		fWorker = -1;
		throw std::system_error(res, std::generic_category(), "spawn_thread");
	}
	resume_thread(fWorker);
}


void IndirectFramebuffer::Stop()
{
	thread_id worker;
	{
		std::lock_guard lock(fLock);
		worker = fWorker;
		if (worker < B_OK) {
			return;
		}
		fQuit = true;
		fCondition.notify_all();
	}
	status_t res;
	wait_for_thread(worker, &res);
	std::lock_guard lock(fLock);
	fWorker = -1;
}


status_t IndirectFramebuffer::WorkerEntry(void *arg)
{
	static_cast<IndirectFramebuffer*>(arg)->Worker();
	return B_OK;
}


// Waits for queued flips to be shown and flips to the staged buffer. On quit it
// still finishes them, so that the last present is shown.
void IndirectFramebuffer::Worker()
{
	std::unique_lock lock(fLock);
	for (;;) {
		fCondition.wait(lock, [this] {return fQueued != kNoBuffer || fQuit;});
		if (fQueued == kNoBuffer) {
			break;
		}

		const uint32 queued = fQueued;
		lock.unlock();
		bool shown = false;
		try {
			// FLIP_OCCURRED can arrive late; looking at the notifier every
			// millisecond keeps the staged buffer from missing the next vertical
			// blank.
			shown = fNotifiers.Wait(fKmsDev.Kms(), queued, kFlipPollTimeoutMs);
		} catch (const std::exception &ex) {
			debug_printf("nvidia_gsp: indirect framebuffer: waiting for a flip failed: %s\n", ex.what());
		}
		lock.lock();
		if (!shown) {
			debug_printf("nvidia_gsp: indirect framebuffer: flip to buffer %" B_PRIu32 " not shown\n", queued);
		}

		fShown = queued;
		fQueued = kNoBuffer;
		if (fLatest != fShown) {
			try {
				Flip(fLatest);
				fStats.workerFlips++;
			} catch (const std::exception &ex) {
				debug_printf("nvidia_gsp: indirect framebuffer: flip failed: %s\n", ex.what());
			}
		}
	}
}


BRegion IndirectFramebuffer::ToRegion(const fill_rect_params *rects, uint32 rectCount, const clipping_rect &bounds)
{
	BRegion region;
	for (uint32 i = 0; i < rectCount; i++) {
		const clipping_rect rect {
			std::max<int32>(rects[i].left, bounds.left),
			std::max<int32>(rects[i].top, bounds.top),
			std::min<int32>(rects[i].right, bounds.right),
			std::min<int32>(rects[i].bottom, bounds.bottom),
		};
		if (rect.left <= rect.right && rect.top <= rect.bottom) {
			region.Include(rect);
		}
	}
	return region;
}


// Records copies of `region` between two surfaces of the screen size and pitch,
// after fCopy.Begin(). Returns the number of pixels.
//
// The copies are pipelined, so they may run concurrently: the rectangles of a
// region do not overlap, the copies of one submission write disjoint regions
// (Present() excludes the presented rectangles from the catch-up), and the
// previous submission is complete. Each flushes its writes, as the copy engine
// may finish them out of order; the semaphore release that ends the submission
// waits for all of them. At the GPU's idle clocks one large rectangle copies
// several times slower than the same rectangle as overlapping strips, so tall
// rectangles are split.
uint64 IndirectFramebuffer::AddCopies(const BRegion &region, NvU64 src, NvU64 dst)
{
	NvCommandBuffer &cmdBuf = fCopy.CmdBuf();
	const int32 count = region.CountRects();
	uint64 pixels = 0;
	for (int32 i = 0; i < count; i++) {
		const clipping_rect rect = region.RectAtInt(i);
		const NvU32 width = rect.right - rect.left + 1;
		for (int32 top = rect.top; top <= rect.bottom; top += kStripLines) {
			const NvU32 lines = std::min<int32>(kStripLines, rect.bottom - top + 1);
			const NvU64 offset = NvU64(top) * fBytesPerRow + NvU64(rect.left) * kBytesPerPixel;
			WriteCopyRect(cmdBuf, CopyEngine::kSubchannel,
				src + offset, fBytesPerRow,
				dst + offset, fBytesPerRow,
				width * kBytesPerPixel, lines,
				true, true);
			fStats.copies++;
		}
		pixels += NvU64(width) * (rect.bottom - rect.top + 1);
	}
	fStats.rects += count;
	return pixels;
}


// Copies `region` between two surfaces of the screen size and pitch and waits
// until the copy engine is done. Returns the number of pixels.
uint64 IndirectFramebuffer::CopyRegion(const BRegion &region, NvU64 src, NvU64 dst)
{
	if (region.CountRects() == 0) {
		return 0;
	}
	fCopy.Begin();
	const uint64 pixels = AddCopies(region, src, dst);
	fCopy.SubmitAndWait(kCopySpinTime);
	return pixels;
}


// With fLock held and no flip queued.
void IndirectFramebuffer::Flip(uint32 buffer)
{
	FlipMainLayer(fKmsDev, fHead, fBuffers[buffer].Surface(), fNotifiers, buffer);
	fQueued = buffer;
	fStats.flips++;
	fCondition.notify_all();
}


// A buffer that is neither shown nor queued: the staged one, if any.
uint32 IndirectFramebuffer::PickPresentBuffer() const
{
	if (fLatest != fShown && fLatest != fQueued) {
		return fLatest;
	}
	for (uint32 i = 0; i < kBufferCount; i++) {
		if (i != fShown && i != fQueued) {
			return i;
		}
	}
	// Not reached with three buffers.
	return kNoBuffer;
}


void IndirectFramebuffer::Present(const fill_rect_params *rects, uint32 rectCount)
{
	std::lock_guard lock(fLock);

	const BRegion dirty = ToRegion(rects, rectCount, Bounds());
	if (dirty.CountRects() == 0) {
		return;
	}

	const uint32 target = PickPresentBuffer();

	// What the target misses from earlier presents is caught up from the latest
	// buffer, which holds all of them, in video memory. Only the presented
	// rectangles come from the write buffer, across PCIe. One submission; the
	// catch-up excludes the presented rectangles, so the copies may run
	// concurrently.
	BRegion catchUp = fMissing[target];
	catchUp.Exclude(&dirty);
	const bigtime_t copyStart = system_time();
	fCopy.Begin();
	if (catchUp.CountRects() != 0) {
		if (target != fLatest && fMissing[fLatest].CountRects() == 0) {
			fStats.catchUpPixels += AddCopies(catchUp, fBufferGpu[fLatest].GpuAddr(), fBufferGpu[target].GpuAddr());
		} else {
			// Not expected: the latest buffer never misses anything.
			fStats.uploadPixels += AddCopies(catchUp, fWriteGpu.GpuAddr(), fBufferGpu[target].GpuAddr());
		}
	}
	fStats.uploadPixels += AddCopies(dirty, fWriteGpu.GpuAddr(), fBufferGpu[target].GpuAddr());
	fCopy.SubmitAndWait(kCopySpinTime);
	fStats.copyTime += system_time() - copyStart;
	fMissing[target].MakeEmpty();
	for (uint32 i = 0; i < kBufferCount; i++) {
		if (i != target) {
			fMissing[i].Include(&dirty);
		}
	}
	fLatest = target;
	fStats.presents++;

	if (fQueued == kNoBuffer) {
		Flip(target);
	} else {
		// The worker flips to it once the queued flip is shown.
		fStats.stagedPresents++;
	}

	if (fOptions.debug && system_time() - fStats.start >= 1000000) {
		LogStats();
	}
}


void IndirectFramebuffer::Read(const fill_rect_params *rects, uint32 rectCount)
{
	std::lock_guard lock(fLock);

	const BRegion region = ToRegion(rects, rectCount, Bounds());
	// The latest buffer holds what app_server presented last, whether it is
	// shown yet or not.
	const bigtime_t start = system_time();
	fStats.readPixels += CopyRegion(region, fBufferGpu[fLatest].GpuAddr(), fReadGpu.GpuAddr());
	fStats.readTime += system_time() - start;
	fStats.reads++;
}


// Compares the shown buffer with the write buffer, through the BAR mapping of the
// buffer (slow).
void IndirectFramebuffer::Verify()
{
	const auto written = static_cast<const uint8*>(fWriteBuffer.Address());
	const auto shown = static_cast<const uint8*>(fBuffers[fShown].Bits());
	if (shown == nullptr) {
		return;
	}
	uint32 badLines = 0;
	int64 firstBad = -1;
	for (uint32 y = 0; y < fHeight; y++) {
		const size_t offset = size_t(y) * fBytesPerRow;
		if (memcmp(written + offset, shown + offset, fWidth * kBytesPerPixel) != 0) {
			if (firstBad < 0) {
				firstBad = y;
			}
			badLines++;
		}
	}
	if (badLines == 0) {
		debug_printf("nvidia_gsp: indirect framebuffer verify: OK, %" B_PRIu32 " lines match\n", fHeight);
	} else {
		debug_printf("nvidia_gsp: indirect framebuffer verify: %" B_PRIu32 " of %" B_PRIu32 " lines differ, first %" B_PRId64 "\n",
			badLines, fHeight, firstBad);
	}
}


void IndirectFramebuffer::LogStats()
{
	const bigtime_t elapsed = system_time() - fStats.start;
	debug_printf(
		"nvidia_gsp: indirect framebuffer: %.1f s, %" B_PRIu32 " presents (%" B_PRIu32 " staged), %" B_PRIu32 " flips (%" B_PRIu32 " by the worker), %" B_PRIu32 " reads,"
		" %" B_PRIu32 " rects in %" B_PRIu32 " copies; pixels: %" B_PRIu64 " uploaded, %" B_PRIu64 " caught up in VRAM, %" B_PRIu64 " read;"
		" per present copy %.1f us; per read %.1f us\n",
		elapsed / 1e6,
		fStats.presents,
		fStats.stagedPresents,
		fStats.flips,
		fStats.workerFlips,
		fStats.reads,
		fStats.rects,
		fStats.copies,
		fStats.uploadPixels,
		fStats.catchUpPixels,
		fStats.readPixels,
		fStats.presents != 0 ? double(fStats.copyTime) / fStats.presents : 0.0,
		fStats.reads != 0 ? double(fStats.readTime) / fStats.reads : 0.0
	);
	fStats = {};
	fStats.start = system_time();
}
