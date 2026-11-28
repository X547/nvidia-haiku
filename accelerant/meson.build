project('nvidia_gsp', 'cpp', 'c',
	default_options: ['cpp_std=c++20']
)

cpp = meson.get_compiler('cpp')

dep_nvrm_client_cpp = dependency('nvrm-client-cpp')
dep_nvkms_client_cpp = dependency('nvkms-client-cpp')
# Channel, copy engine and semaphore helpers of NvRmDemos, and the NVKMS
# completion notifier helpers (nvkms-sync.c), for the indirect framebuffer.
dep_nvrm_helpers_cpp = dependency('nvrm-helpers-cpp')
dep_nvkms_common = dependency('nvkms-common')

dep_be = cpp.find_library('be')

subdir('common')

shared_module('nvidia_gsp',
	'Accelerant.cpp',
	'NvUtils.cpp',
	'NvKmsBitmap.cpp',
	'IndirectFramebuffer.cpp',
	'ScanoutUtils.cpp',
	dependencies: [
		dep_be,
		dep_nvrm_client_cpp,
		dep_nvkms_client_cpp,
		dep_nvrm_helpers_cpp,
		dep_nvkms_common,
		dep_accelerant_common,
	],
	name_prefix: '',
	name_suffix: 'accelerant',
	gnu_symbol_visibility: 'hidden',
	install: true,
	install_dir: 'add-ons/accelerants',
)

executable('AccelerantTest',
	'AccelerantTest.cpp',
	gnu_symbol_visibility: 'hidden',
	install: false,
)

executable('ModesetTest',
	'ModesetTest.cpp',
	dependencies: [
		cpp.find_library('be'),
		dep_nvkms_client_cpp,
	],
	gnu_symbol_visibility: 'hidden',
	install: false,
)

executable('ModesetTool',
	'ModesetTool.cpp',
	dependencies: [
		dep_be,
	],
	gnu_symbol_visibility: 'hidden',
	install: true,
	install_dir: 'apps/Nebula',
)

install_symlink('ModesetTool', pointing_to: '../../../../../apps/Nebula/ModesetTool', install_dir: 'data/deskbar/menu/Applications/Nebula')
