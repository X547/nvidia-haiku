project('nvidia_gsp', 'cpp', 'c',
	default_options: ['cpp_std=c++2a']
)

dep_nv_kernel = dependency('nv-kernel')
dep_nv_modeset_kernel = dependency('nv-modeset-kernel')
dep_nvrm = dependency('nvrm')
dep_nvkms = dependency('nvkms')

add_global_arguments(
	'-Wno-missing-field-initializers',
	language: ['c', 'cpp']
)

add_global_arguments(
	'-D_KERNEL_MODE',
	'-D_DEFAULT_SOURCE',
	'-DNV_PLATFORM_MAX_IOCTL_SIZE=16384',
	'-fno-exceptions',
	language: ['c', 'cpp']
)

arch = host_machine.cpu_family()
if arch == 'x86_64'
	add_global_arguments('-mno-red-zone', language: ['c', 'cpp'])
	arch_kernel_headers = ['kernel/arch/x86', 'kernel/arch/x86/64']
	arch_system_headers = ['system/arch/x86_64']
elif arch == 'riscv64'
	arch_kernel_headers = ['kernel/arch/riscv64']
	arch_system_headers = ['system/arch/riscv64']
else
	error('unsupported architecture: ' + arch)
endif

private_headers = '/boot/system/develop/headers/private'
kernel_include_dirs = [
	private_headers,
	private_headers / 'shared',
	private_headers / 'kernel',
]
foreach dir : arch_kernel_headers
	kernel_include_dirs += private_headers / dir
endforeach
kernel_include_dirs += private_headers / 'system'
foreach dir : arch_system_headers
	kernel_include_dirs += private_headers / dir
endforeach
kernel_include_dirs += private_headers / 'kernel/boot/platform/efi'
# '.' so that the drivers in the subdirectories find the shared headers.
kernel_include_directories = include_directories('.', kernel_include_dirs)

cpp = meson.get_compiler('cpp')

crtbegin = run_command(cpp.cmd_array(), '-print-file-name=crtbegin.o', check: true).stdout().strip()
crtend = run_command(cpp.cmd_array(), '-print-file-name=crtend.o', check: true).stdout().strip()

add_global_link_arguments(
	'/boot/system/develop/lib/_KERNEL_',
	crtbegin,
	crtend,
	'/boot/system/develop/lib/haiku_version_glue.o',
	'-nostdlib',
	'-Wl,-z,max-page-size=0x1000',
	language: ['c', 'cpp']
)


lib_nvhaiku_common = static_library('nvhaiku_common',
	'CppUtils.cpp',
	'DeviceNamesArray.cpp',
)


subdir('nvidia')
subdir('nvidia-modeset')
