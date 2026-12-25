# Physics effects (scene/physics.h): NVIDIA Flow's simulation and its volume,
# and PhysX's splashes. Built only with Flow (third_party/physx, -Dflow) and
# PhysX (-Dphysx_root); the runtime then defines REMIX_HAS_FLOW and
# REMIX_HAS_PHYSX and owns a FlowSimulation and a PhysXWorld.
physics_libraries = []
if flow_enabled
  physics_includes = [remix_public_include, native_include,
                      include_directories('../../../third_party/physx/PhysX/flow/include/nvflow/nanovdb', is_system : true)]
  # The volume's CPU side (NanoVDB decode, boxes): no Flow, so tests link it alone.
  # Optimized in debug builds too: decoding PNanoVDB per voxel at -O0 costs
  # milliseconds a frame.
  flow_volume_library = static_library('remix_flow_volume', 'flow_volume.cpp', 'flow_scene.cpp',
    include_directories : physics_includes, override_options : ['optimization=2'],
    cpp_args : cpp.get_supported_arguments('-Wno-missing-field-initializers'),
    gnu_symbol_visibility : 'hidden', pic : true)
  physics_library = static_library('remix_physics', 'flow_simulation.cpp',
    include_directories : physics_includes, dependencies : flow_dep, link_with : flow_volume_library,
    cpp_args : cpp.get_supported_arguments('-Wno-missing-field-initializers'),
    gnu_symbol_visibility : 'hidden', pic : true)
  physics_libraries = [physics_library, flow_volume_library]
endif
if physx_enabled
  # The scene's triangles (flow_scene.cpp) come with Flow's volume library; without Flow,
  # compiled here.
  physx_sources = ['physx_world.cpp'] + (flow_enabled ? [] : ['flow_scene.cpp'])
  physx_library = static_library('remix_physx', physx_sources,
    include_directories : [remix_public_include, native_include], dependencies : physx_dep,
    link_with : flow_enabled ? [flow_volume_library] : [],
    cpp_args : cpp.get_supported_arguments('-Wno-missing-field-initializers'),
    gnu_symbol_visibility : 'hidden', pic : true)
  physics_libraries += [physx_library]
endif
