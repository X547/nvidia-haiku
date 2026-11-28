// NvRmUploadBench
//
// Measures the ways a screen-sized framebuffer update can reach video memory,
// as the indirect framebuffer of the accelerant does it:
//
//   * ce-up        copy engine, system memory -> video memory, 2D rectangle
//   * ce-up-split  the same rectangle as 8 horizontal strips, non-pipelined
//   * ce-up-pipe   the same strips, pipelined (may overlap each other)
//   * ce-vram      copy engine, video memory -> video memory, 2D rectangle
//   * cpu-bar      CPU memcpy, system memory -> video memory through BAR1
//   * cpu-sys      CPU memcpy, system memory -> system memory (reference)
//
// System memory is a cached B_FULL_LOCK area imported as OS-descriptor memory,
// like the accelerant's write buffer. Copy engine times are from GPU PTIMER
// timestamps (engine time) and from the CPU (submit until the semaphore is seen,
// spinning), which is what a blocking present pays.
//
// Usage: NvRmUploadBench [--boost] [width height]   (default 2560 1600)
//
// --boost asks RM for the highest P-state (NV2080_CTRL_CMD_PERF_BOOST, as the
// NvDecPlugin does) for the duration of the run; otherwise an idle GPU stays in
// its lowest P-state.

#include <fcntl.h>
#include <unistd.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#include <algorithm>
#include <functional>
#include <system_error>

#include <OS.h>

extern "C" {
#include "nvtypes.h"
#include "nv-haiku.h"
#include "class/cl2080_notification.h" // NV2080_NOTIFIERS_FIFO_EVENT_MTHD
#include "class/clc5b5.h"              // TURING_DMA_COPY_A
#include "class/clc6b5.h"              // AMPERE_DMA_COPY_A
#include "class/clc7b5.h"              // AMPERE_DMA_COPY_B
#include "class/clc8b5.h"              // HOPPER_DMA_COPY_A
#include "class/clc9b5.h"              // BLACKWELL_DMA_COPY_A
#include "class/clcab5.h"              // BLACKWELL_DMA_COPY_B
#include "ctrl/ctrl0080/ctrl0080gpu.h" // NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2
#include "ctrl/ctrl2080/ctrl2080perf.h" // NV2080_CTRL_CMD_PERF_BOOST
}

#include <ErrorUtils.h>
#include <FileDesc.h>
#include <NvRmApi.h>
#include <NvRmDevice.h>

#include "NvGpuMemory.h"
#include "NvChannel.h"
#include "NvCommandBuffer.h"
#include "NvSemSurf.h"


static const NvU32 kCeSubch = 4;
static const int kIterations = 20;
static const NvU32 kStrips = 8;

enum {
	kSlotStart = 0,
	kSlotEnd   = 1,
	kSlotCount = 2,
};


static NvU32 PickCopyClass(NvRmDevice &rmDev)
{
	static const NvU32 kCandidates[] = {
		BLACKWELL_DMA_COPY_B,
		BLACKWELL_DMA_COPY_A,
		HOPPER_DMA_COPY_A,
		AMPERE_DMA_COPY_B,
		AMPERE_DMA_COPY_A,
		TURING_DMA_COPY_A,
	};

	NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS params {};
	rmDev.Device().Control(NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2, &params, sizeof(params));
	for (NvU32 cand : kCandidates) {
		for (NvU32 i = 0; i < params.numClasses; i++) {
			if (params.classList[i] == cand) {
				return cand;
			}
		}
	}
	throw std::system_error(ENOTSUP, std::generic_category(), "no supported DMA copy class");
}


static size_t AlignUp(size_t value, size_t alignment)
{
	return (value + alignment - 1) / alignment * alignment;
}


static double MBps(double bytes, double seconds)
{
	return seconds > 0 ? bytes / seconds / (1024.0 * 1024.0) : 0.0;
}


class LockedArea {
	area_id fArea = -1;
	void *fAddress = nullptr;

public:
	LockedArea(const char *name, size_t size)
	{
		fArea = create_area(name, &fAddress, B_ANY_ADDRESS, size, B_FULL_LOCK, B_READ_AREA | B_WRITE_AREA);
		if (fArea < B_OK) {
			throw std::system_error(fArea, std::generic_category(), "create_area");
		}
	}
	~LockedArea() {delete_area(fArea);}
	void *Address() const {return fAddress;}
};


struct Bench {
	NvChannel &channel;
	NvCommandBuffer &cmdBuf;
	NvU32 copyClass;
	NvSemSurf &semSurf;
	NvU64 sequence = 0;

	// Runs `record` (which emits copy methods) `kIterations` times; returns the
	// average GPU engine time and CPU wall time per run, in seconds.
	void Run(const std::function<void()> &record, double &gpuSeconds, double &cpuSeconds)
	{
		NvU64 gpuTotal = 0;
		bigtime_t cpuTotal = 0;
		for (int it = 0; it < kIterations + 1; it++) {
			const NvU64 seq = ++sequence;
			semSurf.RecordSubmission(kSlotStart, seq);
			semSurf.RecordSubmission(kSlotEnd, seq);
			WriteSetObject(cmdBuf, kCeSubch, copyClass);
			semSurf.WriteRelease(cmdBuf, kSlotStart, seq, true, true);
			record();
			semSurf.WriteRelease(cmdBuf, kSlotEnd, seq, true, true);
			const bigtime_t start = system_time();
			cmdBuf.SubmitTo(channel);
			while (semSurf.ReadValue(kSlotEnd) < seq) {
				if (system_time() - start > 5000000) {
					channel.CheckError();
					throw std::system_error(ETIMEDOUT, std::generic_category(), "copy did not finish");
				}
			}
			const bigtime_t cpu = system_time() - start;
			const NvU64 gpu = *semSurf.Timestamp(kSlotEnd) - *semSurf.Timestamp(kSlotStart);
			if (it > 0) {
				// The first run warms up.
				gpuTotal += gpu;
				cpuTotal += cpu;
			}
		}
		gpuSeconds = gpuTotal * 1e-9 / kIterations;
		cpuSeconds = cpuTotal * 1e-6 / kIterations;
	}
};


static void Report(const char *name, double bytes, double gpuSeconds, double cpuSeconds)
{
	if (gpuSeconds > 0) {
		printf("  %-12s %8.1f us engine (%7.1f MB/s), %8.1f us wall (%7.1f MB/s)\n",
			name, gpuSeconds * 1e6, MBps(bytes, gpuSeconds), cpuSeconds * 1e6, MBps(bytes, cpuSeconds));
	} else {
		printf("  %-12s %8s                        %8.1f us wall (%7.1f MB/s)\n",
			name, "", cpuSeconds * 1e6, MBps(bytes, cpuSeconds));
	}
}


static double CpuCopy(void *dst, const void *src, uint32 pitch, uint32 rowBytes, uint32 lines)
{
	bigtime_t total = 0;
	for (int it = 0; it < kIterations + 1; it++) {
		const bigtime_t start = system_time();
		for (uint32 y = 0; y < lines; y++) {
			memcpy((uint8*)dst + size_t(y) * pitch, (const uint8*)src + size_t(y) * pitch, rowBytes);
		}
		__sync_synchronize();
		const bigtime_t time = system_time() - start;
		if (it > 0) {
			total += time;
		}
	}
	return total * 1e-6 / kIterations;
}


int main(int argc, char **argv)
{
	try {
		bool boost = false;
		int arg = 1;
		if (arg < argc && strcmp(argv[arg], "--boost") == 0) {
			boost = true;
			arg++;
		}
		uint32 width = 2560;
		uint32 height = 1600;
		if (argc - arg == 2) {
			width = strtoul(argv[arg], nullptr, 0);
			height = strtoul(argv[arg + 1], nullptr, 0);
		}
		const uint32 pitch = AlignUp(4 * width, 256);
		const size_t size = AlignUp(size_t(pitch) * height, B_PAGE_SIZE);

		FileDesc devFd(open("/dev/" NVIDIA_DEVICE_NAME "0", O_RDWR | O_CLOEXEC));
		CheckErrno(devFd.Get());

		NvRmApi rm;
		NvRmDevice rmDev(rm, 0);
		NvChannel channel(rmDev);
		NvCommandBuffer cmdBuf(channel);
		const NvU32 copyClass = PickCopyClass(rmDev);
		NvRmObject ceObj = channel.Channel().Alloc(copyClass, nullptr, 0);
		NvSemSurf semSurf(rmDev, channel.VaSpace(), kSlotCount);

		LockedArea sysArea("upload bench source", size);
		LockedArea sysDstArea("upload bench destination", size);
		NvGpuMemory sys;
		sys.WrapUserSystem(rmDev, channel.VaSpace(), sysArea.Address(), size, B_PAGE_SIZE, false);
		NvGpuMemory vramA, vramB;
		vramA.AllocLocal(rmDev, channel.VaSpace(), size, B_PAGE_SIZE, true);
		vramB.AllocLocal(rmDev, channel.VaSpace(), size, B_PAGE_SIZE);
		memset(sysArea.Address(), 0x5a, size);

		if (boost) {
			// Resman accepts only the boost to the highest P-state on GSP
			// firmware. The run takes well under a minute.
			NV2080_CTRL_PERF_BOOST_PARAMS params {
				.flags = NV2080_CTRL_PERF_BOOST_FLAGS_CMD_BOOST_TO_MAX,
				.duration = 120,
			};
			rmDev.Subdevice().Control(NV2080_CTRL_CMD_PERF_BOOST, &params, sizeof(params));
			// Let the clocks come up.
			snooze(500000);
		}

		printf("copy class %#" PRIx32 ", %" PRIu32 "x%" PRIu32 ", pitch %" PRIu32 ", %d runs each, %s\n",
			copyClass, width, height, pitch, kIterations, boost ? "boosted to the highest P-state" : "no boost");

		Bench bench {channel, cmdBuf, copyClass, semSurf};

		const uint32 sizes[][2] = {
			{width, height},
			{width, height * 3 / 16},
			{width / 4, height / 4},
			{64, 64},
		};
		for (const auto &rect : sizes) {
			const uint32 w = rect[0];
			const uint32 h = rect[1];
			const uint32 rowBytes = w * 4;
			const double bytes = double(rowBytes) * h;
			printf("\n%" PRIu32 "x%" PRIu32 " (%.2f MB):\n", w, h, bytes / (1024.0 * 1024.0));

			double gpu, cpu;
			bench.Run([&] {
				WriteCopyRect(cmdBuf, kCeSubch, sys.GpuAddr(), pitch, vramA.GpuAddr(), pitch, rowBytes, h, true, false);
			}, gpu, cpu);
			Report("ce-up", bytes, gpu, cpu);

			auto strips = [&](NvU64 src, NvU64 dst, bool pipelined) {
				const uint32 stripLines = (h + kStrips - 1) / kStrips;
				for (uint32 y = 0; y < h; y += stripLines) {
					const uint32 lines = std::min(stripLines, h - y);
					WriteCopyRect(cmdBuf, kCeSubch,
						src + NvU64(y) * pitch, pitch, dst + NvU64(y) * pitch, pitch,
						rowBytes, lines, y + lines >= h, pipelined);
				}
			};
			if (h >= kStrips) {
				bench.Run([&] {strips(sys.GpuAddr(), vramA.GpuAddr(), false);}, gpu, cpu);
				Report("ce-up-split", bytes, gpu, cpu);
				bench.Run([&] {strips(sys.GpuAddr(), vramA.GpuAddr(), true);}, gpu, cpu);
				Report("ce-up-pipe", bytes, gpu, cpu);
			}

			bench.Run([&] {
				WriteCopyRect(cmdBuf, kCeSubch, vramA.GpuAddr(), pitch, vramB.GpuAddr(), pitch, rowBytes, h, true, false);
			}, gpu, cpu);
			Report("ce-vram", bytes, gpu, cpu);

			Report("cpu-bar", bytes, 0, CpuCopy(vramA.CpuAddr(), sysArea.Address(), pitch, rowBytes, h));
			Report("cpu-sys", bytes, 0, CpuCopy(sysDstArea.Address(), sysArea.Address(), pitch, rowBytes, h));
		}

		if (boost) {
			NV2080_CTRL_PERF_BOOST_PARAMS params {
				.flags = NV2080_CTRL_PERF_BOOST_FLAGS_CMD_CLEAR,
				.duration = 0,
			};
			rmDev.Subdevice().Control(NV2080_CTRL_CMD_PERF_BOOST, &params, sizeof(params));
		}
		return 0;
	} catch (const std::system_error &ex) {
		fprintf(stderr, "[!] NvRmUploadBench: %s\n", ex.what());
		return 1;
	}
}
