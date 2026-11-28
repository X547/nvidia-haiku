#pragma once

#include <OS.h>

#include <NvRmDevice.h>
#include <NvKmsDevice.h>
#include <NvKmsSurface.h>

#include <nvrm-helpers/NvChannel.h>
#include <nvrm-helpers/NvCommandBuffer.h>
#include <nvrm-helpers/NvOsEvent.h>
#include <nvrm-helpers/NvSemSurf.h>

extern "C" {
#include "nvkms-api.h"
}


// Building blocks for drawing into system memory and copying to scanout buffers:
// CPU memory the GPU can access, GPU mappings of scanout buffers, a DMA copy
// engine channel and completion notifiers for flips.


static inline size_t AlignUp(size_t value, size_t alignment)
{
	return (value + alignment - 1) / alignment * alignment;
}


// As NvKmsBitmap.
static inline uint32 ScanoutBytesPerRow(uint32 width)
{
	return AlignUp(4 * width, 256);
}


// A GPU virtual address of an RM memory object owned by someone else.
class GpuMapping {
private:
	NvRmDevice *fDev = nullptr;
	NvHandle fPhysHandle {};
	NvHandle fVirtHandle {};
	NvU64 fGpuAddr {};

public:
	GpuMapping() = default;
	~GpuMapping();

	GpuMapping(const GpuMapping &other) = delete;
	GpuMapping &operator=(const GpuMapping &other) = delete;

	// `hPhys` must outlive the mapping.
	void Map(NvRmDevice &dev, NvHandle hVaSpace, NvHandle hPhys, NvU64 size);
	NvU64 GpuAddr() const {return fGpuAddr;}
};


// A cached, wired (B_FULL_LOCK) area: the GPU imports its pages as OS-descriptor
// memory.
class LockedArea {
private:
	area_id fArea = -1;
	void *fAddress = nullptr;

public:
	LockedArea(const char *name, size_t size);
	~LockedArea();

	LockedArea(const LockedArea &other) = delete;
	LockedArea &operator=(const LockedArea &other) = delete;

	area_id Id() const {return fArea;}
	void *Address() const {return fAddress;}
};


// A channel with a DMA copy engine object. Copies are recorded between Begin()
// and SubmitAndWait(), which returns once the copy engine is done.
class CopyEngine {
private:
	NvChannel fChannel;
	NvCommandBuffer fCmdBuf;
	NvU32 fCopyClass {};
	NvRmObject fCopyObject;
	NvSemSurf fSemSurf;
	NvOsEvent fCopyEvent;
	NvU64 fSequence {};

public:
	// Copy engine methods on subchannel 4, as mesa's SUBC_NV90B5.
	static constexpr NvU32 kSubchannel = 4;

	explicit CopyEngine(NvRmDevice &rmDev);

	CopyEngine(const CopyEngine &other) = delete;
	CopyEngine &operator=(const CopyEngine &other) = delete;

	NvHandle VaSpace() const {return fChannel.VaSpace();}
	NvU32 CopyClass() const {return fCopyClass;}
	NvCommandBuffer &CmdBuf() {return fCmdBuf;}

	void Begin();
	// Spins on the semaphore for up to `spinTime` before sleeping until the
	// completion interrupt: small copies finish long before the interrupt
	// arrives.
	void SubmitAndWait(bigtime_t spinTime = 0);
};


// Completion notifiers in system memory, one per slot: the display engine writes
// them when a flip is shown, and their "awaken" makes NVKMS send FLIP_OCCURRED.
class FlipNotifiers {
private:
	NvRmObject fMemory;
	NvRmMemoryMapping fMapping;
	NvKmsSurface fSurface;

public:
	// A flip that is not shown within this time is given up on (and logged).
	static constexpr bigtime_t kFlipTimeout = 1000000;

	// Also declares interest in FLIP_OCCURRED events of `kmsDev`.
	FlipNotifiers(NvRmDevice &rmDev, NvKmsDevice &kmsDev);

	FlipNotifiers(const FlipNotifiers &other) = delete;
	FlipNotifiers &operator=(const FlipNotifiers &other) = delete;

	void Reset(uint32 slot);
	void Fill(NvKmsCompletionNotifierDescription &notifier, uint32 slot) const;
	bool IsShown(uint32 slot) const;

	// Waits until the flip with notifier `slot` is shown or kFlipTimeout passes.
	// FLIP_OCCURRED events only wake the wait; the notifier is also looked at
	// every `pollTimeoutMs`. Returns whether it was shown.
	bool Wait(NvKmsApi &kms, uint32 slot, int pollTimeoutMs = 100) const;
};


// Flips the main layer of `head` to `surface`, with notifier `slot` of
// `notifiers`, which is reset first.
void FlipMainLayer(NvKmsDevice &kmsDev, NvU32 head, const NvKmsSurface &surface, FlipNotifiers &notifiers, uint32 slot);
