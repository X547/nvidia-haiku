shared_library('nvidia_gsp',
	'IntrSafePool.cpp',
	'Driver.cpp',
	'NvidiaModule.cpp',
	'BaseDevice.cpp',
	'ControlDevice.cpp',
	'Device.cpp',
	'os-haiku.cpp',
	'WorkQueue.cpp',
	'stubs.c',
	include_directories: kernel_include_directories,
	link_whole: [
		lib_nvhaiku_common,
	],
	dependencies: [
		dep_nvrm,
		dep_nv_kernel,
	],
	name_prefix: '',
	name_suffix: '',
	gnu_symbol_visibility: 'hidden',
	install: true,
	install_dir: 'add-ons/kernel/drivers/bin',
)

install_symlink('nvidia_gsp', pointing_to: '../../bin/nvidia_gsp', install_dir: 'add-ons/kernel/drivers/dev/graphics')
