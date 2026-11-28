#include "ScanoutUtils.h"

#include <poll.h>

#include <system_error>

extern "C" {
#include "nvos.h"
#include "nvkms-sync.h"
#include "class/cl2080_notification.h" // NV2080_NOTIFIERS_FIFO_EVENT_MTHD
#include "class/cl50a0.h"              // NV50_MEMORY_VIRTUAL
#include "class/clc5b5.h"              // TURING_DMA_COPY_A
#include "class/clc6b5.h"              // AMPERE_DMA_COPY_A
#include "class/clc7b5.h"              // AMPERE_DMA_COPY_B
#include "class/clc8b5.h"              // HOPPER_DMA_COPY_A
#include "class/clc9b5.h"              // BLACKWELL_DMA_COPY_A
#include "class/clcab5.h"              // BLACKWELL_DMA_COPY_B
#include "ctrl/ctrl0080/ctrl0080gpu.h" // NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2
}

#include <ErrorUtils.h>
#include <NvKmsApi.h>

#include "NvUtils.h"


static constexpr NvKmsNIsoFormat kNotifierFormat = NVKMS_NISO_FORMAT_FOUR_WORD_NVDISPLAY;
static constexpr NvU64 kNotifierMemorySize = 4096;
static constexpr int kPollTimeoutMs = 100;


static NvU32 PickCopyClass(NvRmDevice &rmDev)
{
	static constexpr NvU32 kCandidates[] = {
		BLACKWELL_DMA_COPY_B,
		BLACKWELL_DMA_COPY_A,
		HOPPER_DMA_COPY_A,
		AMPERE_DMA_COPY_B,
		AMPERE_DMA_COPY_A,
		TURING_DMA_COPY_A,
	};

	NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS params {};
	rmDev.Device().Control(NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2, &params, sizeof(params));
	for (const NvU32 candidate : kCandidates) {
		for (NvU32 i = 0; i < params.numClasses; i++) {
			if (params.classList[i] == candidate) {
				return candidate;
			}
		}
	}
	throw std::system_error(ENOTSUP, std::generic_category(), "no supported DMA copy class");
}


//#pragma mark - GpuMapping

void GpuMapping::Map(NvRmDevice &dev, NvHandle hVaSpace, NvHandle hPhys, NvU64 size)
{
	NvRmApi &rm = *dev.Device().Rm();
	NV_MEMORY_ALLOCATION_PARAMS virtParams {
		.owner = rm.Client().Get(),
		.type = NVOS32_TYPE_IMAGE,
		.flags = NVOS32_ALLOC_FLAGS_VIRTUAL,
		.attr = DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _DEFAULT),
		.size = size,
		.hVASpace = hVaSpace,
	};
	const NvHandle hVirt = rm.Alloc(NV50_MEMORY_VIRTUAL, dev.Device().Get(), &virtParams, sizeof(virtParams));
	NvU64 gpuAddr = 0;
	try {
		rm.MapMemoryDma(dev.Device().Get(), hVirt, hPhys, 0, size, 0, gpuAddr);
	} catch (...) {
		rm.Free(hVirt);
		throw;
	}
	fDev = &dev;
	fPhysHandle = hPhys;
	fVirtHandle = hVirt;
	fGpuAddr = gpuAddr;
}


GpuMapping::~GpuMapping()
{
	if (fDev == nullptr) {
		return;
	}
	NvRmApi &rm = *fDev->Device().Rm();
	rm.UnmapMemoryDma(fDev->Device().Get(), fVirtHandle, fPhysHandle, 0, fGpuAddr);
	rm.Free(fVirtHandle);
}


//#pragma mark - LockedArea

LockedArea::LockedArea(const char *name, size_t size)
{
	fArea = create_area(name, &fAddress, B_ANY_ADDRESS, size, B_FULL_LOCK, B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (fArea < B_OK) {
		throw std::system_error(fArea, std::generic_category(), "create_area");
	}
}


LockedArea::~LockedArea()
{
	delete_area(fArea);
}


//#pragma mark - CopyEngine

CopyEngine::CopyEngine(NvRmDevice &rmDev):
	fChannel(rmDev),
	fCmdBuf(fChannel),
	fCopyClass(PickCopyClass(rmDev)),
	fCopyObject(fChannel.Channel().Alloc(fCopyClass, nullptr, 0)),
	fSemSurf(rmDev, fChannel.VaSpace(), 1),
	fCopyEvent(*rmDev.Device().Rm())
{
	fSemSurf.BindChannel(fChannel.Handle(), {NV2080_NOTIFIERS_FIFO_EVENT_MTHD});
}


void CopyEngine::Begin()
{
	WriteSetObject(fCmdBuf, kSubchannel, fCopyClass);
}


void CopyEngine::SubmitAndWait(bigtime_t spinTime)
{
	const NvU64 sequence = ++fSequence;
	fSemSurf.RecordSubmission(0, sequence);
	fSemSurf.RegisterWaiter(0, sequence, 0, NvU64(fCopyEvent.Fd()));
	fSemSurf.WriteRelease(fCmdBuf, 0, sequence, true);
	WriteNonStallInterrupt(fCmdBuf);
	fCmdBuf.SubmitTo(fChannel);

	if (spinTime > 0) {
		const bigtime_t spinEnd = system_time() + spinTime;
		while (fSemSurf.ReadValue(0) < sequence) {
			if (system_time() >= spinEnd) {
				break;
			}
		}
	}

	while (fSemSurf.ReadValue(0) < sequence) {
		fChannel.CheckError();
		struct pollfd pollFd {
			.fd = fCopyEvent.Fd(),
			.events = POLLIN | POLLPRI,
		};
		CheckErrno(poll(&pollFd, 1, kPollTimeoutMs));
	}
}


//#pragma mark - FlipNotifiers

FlipNotifiers::FlipNotifiers(NvRmDevice &rmDev, NvKmsDevice &kmsDev)
{
	NvU8 compressible = 0;
	nvKmsKapiAllocateSystemMemory(rmDev, kmsDev, fMemory, NvKmsSurfaceMemoryLayoutPitch, kNotifierMemorySize, NVKMS_KAPI_ALLOCATION_TYPE_NOTIFIER, &compressible);
	fMapping = rmDev.MapMemory(fMemory.Get(), true, 0, kNotifierMemorySize, 0);
	{
		FileDesc memoryFd = rmDev.ExportObjectToFd(rmDev.Device().Get(), fMemory.Get());
		NvKmsRegisterSurfaceParams params {};
		params.request.deviceHandle = kmsDev.Get();
		params.request.useFd = true;
		params.request.planes[0].u.fd = memoryFd.Get();
		params.request.planes[0].pitch = kNotifierMemorySize;
		params.request.planes[0].rmObjectSizeInBytes = kNotifierMemorySize;
		params.request.widthInPixels = kNotifierMemorySize;
		params.request.heightInPixels = 1;
		params.request.layout = NvKmsSurfaceMemoryLayoutPitch;
		params.request.format = NvKmsSurfaceMemoryFormatI8;
		params.request.isoType = NVKMS_MEMORY_NISO;
		kmsDev.Kms().Control(NVKMS_IOCTL_REGISTER_SURFACE, &params, sizeof(params));
		fSurface = NvKmsSurface(kmsDev, params.reply.surfaceHandle);
	}
	{
		NvKmsDeclareEventInterestParams params {};
		params.request.interestMask = 1U << NVKMS_EVENT_TYPE_FLIP_OCCURRED;
		kmsDev.Kms().Control(NVKMS_IOCTL_DECLARE_EVENT_INTEREST, &params, sizeof(params));
	}
}


void FlipNotifiers::Reset(uint32 slot)
{
	nvKmsResetNotifier(kNotifierFormat, false, slot, fMapping.Address());
}


void FlipNotifiers::Fill(NvKmsCompletionNotifierDescription &notifier, uint32 slot) const
{
	notifier.surface.surfaceHandle = fSurface.Get();
	notifier.surface.format = kNotifierFormat;
	notifier.surface.offsetInWords = slot * (nvKmsSizeOfNotifier(kNotifierFormat, false) / sizeof(NvU32));
	notifier.awaken = true;
}


bool FlipNotifiers::IsShown(uint32 slot) const
{
	nvKmsParsedNotifier parsed {};
	nvKmsParseNotifier(kNotifierFormat, false, slot, fMapping.Address(), &parsed);
	return parsed.status != NVKMS_NOTIFIER_STATUS_NOT_BEGUN;
}


bool FlipNotifiers::Wait(NvKmsApi &kms, uint32 slot, int pollTimeoutMs) const
{
	const bigtime_t start = system_time();
	for (;;) {
		if (IsShown(slot)) {
			return true;
		}
		if (system_time() - start > kFlipTimeout) {
			return false;
		}

		NvKmsGetNextEventParams params {};
		kms.Control(NVKMS_IOCTL_GET_NEXT_EVENT, &params, sizeof(params));
		if (params.reply.valid) {
			continue;
		}
		struct pollfd pollFd {
			.fd = kms.Fd(),
			.events = POLLIN | POLLPRI,
		};
		CheckErrno(poll(&pollFd, 1, pollTimeoutMs));
	}
}


//#pragma mark -

void FlipMainLayer(NvKmsDevice &kmsDev, NvU32 head, const NvKmsSurface &surface, FlipNotifiers &notifiers, uint32 slot)
{
	notifiers.Reset(slot);

	NvKmsFlipRequestOneHead flipHead {};
	flipHead.head = head;
	auto &layer = flipHead.flip.layer[NVKMS_MAIN_LAYER];
	layer.surface.handle[0] = surface.Get();
	layer.surface.specified = true;
	notifiers.Fill(layer.completionNotifier.val, slot);
	layer.completionNotifier.specified = true;

	NvKmsFlipParams params {};
	params.request.deviceHandle = kmsDev.Get();
	params.request.pFlipHead = nvKmsPointerToNvU64(&flipHead);
	params.request.numFlipHeads = 1;
	params.request.commit = true;
	kmsDev.Kms().Control(NVKMS_IOCTL_FLIP, &params, sizeof(params));
}
