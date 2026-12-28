# NVIDIA Flow (fire and smoke), from the JaneX fork in submodules/janex, as one static library.
# Without the submodule, or on Windows on Arm, the runtime builds without it and rtx.flow.enable has no effect.

flow_dep = declare_dependency()
flow_root = '../../submodules/janex/flow'

if not dxvk_is_woa and not dxvk_is_woa_ec and fs.exists(flow_root / 'prebuilt/vulkan-shaders.tar.xz')
  flow_generated = join_paths(current_build_dir_norm, 'src/flow/flow_generated')

  flow_shaders = custom_target('flow_shaders',
    output : 'flow_shaders.h',
    input : files(flow_root / 'prebuilt/vulkan-shaders.tar.xz', flow_root / 'include/nvflow/NvFlowTypes.h'),
    depend_files : files('../../scripts-common/unpack_flow_shaders.py'),
    command : [ python_interpreter, join_paths(global_src_root_norm, 'scripts-common/unpack_flow_shaders.py'),
                join_paths(global_src_root_norm, 'submodules/janex/flow'), flow_generated, '@OUTPUT@' ])

  flow_src = files([
    flow_root / 'shared/NvFlowPreprocessor.cpp',
    flow_root / 'shared/NvFlowString.cpp',
    flow_root / 'source/nvflow/Advection.cpp',
    flow_root / 'source/nvflow/NvFlow.cpp',
    flow_root / 'source/nvflow/OpGraph.cpp',
    flow_root / 'source/nvflow/OpRuntime.cpp',
    flow_root / 'source/nvflow/Pressure.cpp',
    flow_root / 'source/nvflow/Sparse.cpp',
    flow_root / 'source/nvflow/SparseNanoVdbExport.cpp',
    flow_root / 'source/nvflow/Summary.cpp',
    flow_root / 'source/nvflow/Vorticity.cpp',
    flow_root / 'source/nvflowext/BrickExport.cpp',
    flow_root / 'source/nvflowext/DebugVolume.cpp',
    flow_root / 'source/nvflowext/EllipsoidRaster.cpp',
    flow_root / 'source/nvflowext/EmitterBox.cpp',
    flow_root / 'source/nvflowext/EmitterMesh.cpp',
    flow_root / 'source/nvflowext/EmitterNanoVdb.cpp',
    flow_root / 'source/nvflowext/EmitterPoint.cpp',
    flow_root / 'source/nvflowext/EmitterSphere.cpp',
    flow_root / 'source/nvflowext/EmitterTexture.cpp',
    flow_root / 'source/nvflowext/Grid.cpp',
    flow_root / 'source/nvflowext/GridOpt.cpp',
    flow_root / 'source/nvflowext/GridParams.cpp',
    flow_root / 'source/nvflowext/NvFlowExt.cpp',
    flow_root / 'source/nvflowext/RadixSort.cpp',
    flow_root / 'source/nvflowext/RayMarch.cpp',
    flow_root / 'source/nvflowext/Shadow.cpp',
    flow_root / 'source/nvflowext/ThreadPool.cpp',
    flow_root / 'source/nvflowext/cpu/BufferCPU.cpp',
    flow_root / 'source/nvflowext/cpu/ComputePipelineCPU.cpp',
    flow_root / 'source/nvflowext/cpu/ContextCPU.cpp',
    flow_root / 'source/nvflowext/cpu/DeviceCPU.cpp',
    flow_root / 'source/nvflowext/cpu/NvFlowDeviceCPU.cpp',
    flow_root / 'source/nvflowext/cpu/TextureCPU.cpp',
    flow_root / 'source/nvflowext/opt/ContextOpt.cpp',
    flow_root / 'source/nvflowext/vulkan/BufferVulkan.cpp',
    flow_root / 'source/nvflowext/vulkan/ComputePipelineVulkan.cpp',
    flow_root / 'source/nvflowext/vulkan/ContextVulkan.cpp',
    flow_root / 'source/nvflowext/vulkan/DeviceUtilsVulkan.cpp',
    flow_root / 'source/nvflowext/vulkan/DeviceVulkan.cpp',
    flow_root / 'source/nvflowext/vulkan/NvFlowDeviceVulkan.cpp',
    flow_root / 'source/nvflowext/vulkan/TextureVulkan.cpp',
  ])

  # Flow's sources include their own copy of the Vulkan headers, so its folders are the library's alone.
  flow_args = [ '-I' + flow_generated, '-I' + flow_generated / 'nvflow', '-I' + flow_generated / 'nvflowext' ]
  if dxvk_is_msvc
    flow_args += [ '/FI' + flow_generated / 'NvFlowTypes.h', '/D_CRT_SECURE_NO_WARNINGS' ]
  else
    flow_args += [ '-include', flow_generated / 'NvFlowTypes.h' ]
  endif

  flow_lib = static_library('flow', flow_src + [ flow_shaders ],
    include_directories : [
      include_directories(flow_root / 'include/nvflow', flow_root / 'include/nvflowext', flow_root / 'shared',
                          flow_root / 'include/nvflow/shaders', flow_root / 'include/nvflowext/shaders', flow_root / 'external/vulkan'),
    ],
    cpp_args : flow_args,
    override_options : [ 'cpp_std=' + dxvk_cpp_std, 'warning_level=0', 'werror=false' ])

  flow_dep = declare_dependency(
    link_with : flow_lib,
    include_directories : include_directories(flow_root / 'include/nvflow', flow_root / 'include/nvflowext', is_system : true),
    dependencies : [ dxvk_compiler.find_library('user32'), dxvk_compiler.find_library('gdi32') ],
    compile_args : [ cpp_define_prefix + 'REMIX_HAS_FLOW=1' ])
else
  message('NVIDIA Flow is left out: submodules/janex is not checked out, or the target is Windows on Arm.')
endif
