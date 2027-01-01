# NVIDIA PhysX SDK 5.9.1 and Flow 2.2 (third_party/physx/PhysX, upstream.json).
# Flow (fire and smoke) builds here from its sources as one static library. Its HLSL compute
# shaders are compiled to SPIR-V headers at build time by scripts/shaders/flow.py, on the
# build machine, for every target.
fs = import('fs')
flow_dep = declare_dependency()
flow_root = 'PhysX/flow'
flow_found = fs.exists(flow_root / 'source/nvflow/NvFlow.cpp')
if get_option('flow').enabled() and not flow_found
  error('-Dflow=enabled needs the PhysX submodule: git submodule update --init third_party/physx/PhysX')
endif
flow_enabled = flow_found and not get_option('flow').disabled() and not metal_backend
if get_option('flow').auto() and not flow_found
  message('Flow disabled: third_party/physx/PhysX is not checked out.')
endif
if flow_enabled
  flow_generated = meson.current_build_dir() / 'flow-generated'
  flow_shaders = custom_target('flow-shaders',
    output : 'flow-shaders.h',
    command : [find_program('python3'), meson.project_source_root() / 'scripts/shaders/flow.py',
               '--output', flow_generated, '--stamp', '@OUTPUT@', '--cache', get_option('shader_tools')],
    depend_files : files('../../scripts/shaders/flow.py', '../../scripts/shaders/toolchain.lock.json',
                         'upstream.json'), # changes with the submodule
    env : {'PYTHONDONTWRITEBYTECODE' : '1'}, console : true)
  flow_include = include_directories(flow_root / 'include/nvflow', flow_root / 'include/nvflowext', is_system : true)
  flow_private = include_directories(flow_root / 'shared', flow_root / 'include/nvflow/shaders',
    flow_root / 'include/nvflowext/shaders', flow_root / 'external/vulkan', is_system : true)
  flow_args = ['-I' + flow_generated, '-I' + flow_generated / 'nvflow', '-I' + flow_generated / 'nvflowext']
  # Flow's entry points must not be exported from remix.dll (NvFlowTypes.h marks them dllexport).
  if cpp.get_argument_syntax() == 'msvc'
    flow_args += ['/FI' + flow_generated / 'NvFlowTypes.h']
  else
    flow_args += ['-include', flow_generated / 'NvFlowTypes.h']
  endif
  flow_args += cpp.get_supported_arguments('-msse4.1')
  flow_sources = []
  foreach name : ['NvFlowPreprocessor', 'NvFlowString']
    flow_sources += flow_root / 'shared' / name + '.cpp'
  endforeach
  foreach name : ['Advection', 'NvFlow', 'OpGraph', 'OpRuntime', 'Pressure', 'Sparse', 'SparseNanoVdbExport',
                  'Summary', 'Vorticity']
    flow_sources += flow_root / 'source/nvflow' / name + '.cpp'
  endforeach
  foreach name : ['BrickExport', 'DebugVolume', 'EllipsoidRaster', 'EmitterBox', 'EmitterMesh', 'EmitterNanoVdb', 'EmitterPoint',
                  'EmitterSphere', 'EmitterTexture', 'Grid', 'GridOpt', 'GridParams', 'NvFlowExt', 'RadixSort',
                  'RayMarch', 'Shadow', 'ThreadPool']
    flow_sources += flow_root / 'source/nvflowext' / name + '.cpp'
  endforeach
  foreach name : ['BufferVulkan', 'ComputePipelineVulkan', 'ContextVulkan', 'DeviceUtilsVulkan', 'DeviceVulkan',
                  'NvFlowDeviceVulkan', 'TextureVulkan']
    flow_sources += flow_root / 'source/nvflowext/vulkan' / name + '.cpp'
  endforeach
  # NvFlowGetDeviceInterface also offers the CPU backend: OpenRemix uses the Vulkan one.
  foreach name : ['BufferCPU', 'ComputePipelineCPU', 'ContextCPU', 'DeviceCPU', 'NvFlowDeviceCPU', 'TextureCPU']
    flow_sources += flow_root / 'source/nvflowext/cpu' / name + '.cpp'
  endforeach
  flow_sources += flow_root / 'source/nvflowext/opt/ContextOpt.cpp'
  flow_system_deps = [threads_dep]
  if system == 'windows'
    flow_system_deps += [cpp.find_library('user32'), cpp.find_library('gdi32')]
  else
    flow_system_deps += [cpp.find_library('dl', required : false)]
  endif
  flow_library = static_library('flow', flow_sources + [flow_shaders],
    include_directories : [flow_include, flow_private],
    cpp_args : flow_args, dependencies : flow_system_deps,
    gnu_symbol_visibility : 'hidden', pic : true,
    override_options : ['cpp_std=c++17', 'warning_level=0', 'werror=false'])
  flow_dep = declare_dependency(link_with : flow_library, include_directories : flow_include,
    dependencies : flow_system_deps, compile_args : ['-DREMIX_HAS_FLOW=1'])
  licenses = get_option('datadir') / 'remix/licenses'
  install_data('PhysX/LICENSE.md', rename : 'PhysX.md', install_dir : licenses)
  install_data('README.remix.md', rename : 'PhysX-provenance.md', install_dir : licenses)
endif
