#!/bin/bash
set -e

arch="$(getarch)"
baseDir="$PWD"
buildBaseDir="$PWD/build.$arch"
installDir="$PWD/install.$arch"
packagesDir="/boot/data/packages"
openGpuKernelModulesDir="$packagesDir/nvidia/open-gpu-kernel-modules-570.86.16"

function buildProject {
	projectName="$1"
	shift
	buildDir="$buildBaseDir/$projectName"

	cd "$baseDir/source/$projectName"

	meson setup "$buildDir" \
		-Dpkg_config_path="$installDir/develop/lib/pkgconfig" \
		-Dprefix="$installDir" "$@"

	ninja -C "$buildDir"
	ninja -C "$buildDir" install
}

buildProject nvrm_sdk
buildProject nvrm_cpp_sdk
buildProject nvidia_gsp
# The accelerant needs nvrm-helpers-cpp from NvRmDemos.
buildProject NvRmDemos
buildProject accelerant
buildProject NvKmsDemos
buildProject tools/NvidiaMonitor
buildProject NvDecPlugin

case "$arch" in
	riscv64)
		# No Rust (NVK) and no Vulkan stack yet.
		exit 0
		;;
esac

buildProject mesa-nvk \
	-Dpkg_config_path="$packagesDir/SPIRV-LLVM-Translator/build.$arch/install/lib/pkgconfig:$packagesDir/Vulkan/SPIRV-Tools/build.$arch/install/lib/pkgconfig" \
	-Dnvk-nvrm-source-path="$openGpuKernelModulesDir" \
	-Dgallium-drivers= \
	-Dvulkan-drivers=nouveau \
	-Dplatforms= \
	-Dgallium-rusticl=false \
	-Degl=disabled \
	-Dglvnd=disabled \
	-Dglx=disabled \
	-Ddisplay-info=disabled
buildProject mesa-zink \
	-Dpkg_config_path="$packagesDir/libglvnd/build.$arch/install/develop/lib/pkgconfig:$packagesDir/Vulkan/SPIRV-Tools/build.$arch/install/lib/pkgconfig" \
	-Dplatforms=haiku \
	-Dgallium-rusticl=false \
	-Dgallium-drivers=zink \
	-Dglx=disabled \
	-Dglvnd=enabled \
	-Degl=enabled \
	-Dvulkan-drivers= \
	-Dllvm=disabled \
	-Dshader-cache=enabled
