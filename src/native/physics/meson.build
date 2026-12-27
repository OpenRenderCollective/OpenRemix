# Physics effects (scene/physics.h): NVIDIA Flow's simulation and its volume.
# Built only with Flow (third_party/physx, -Dflow); the runtime then defines
# REMIX_HAS_FLOW and owns a FlowSimulation.
physics_libraries = []
if flow_enabled
  physics_includes = [remix_public_include, native_include,
                      include_directories('../../../third_party/physx/PhysX/flow/include/nvflowext', is_system : true)]
  # The volume's CPU side (bricks to boxes): no Flow, so tests link it alone.
  # Optimized in debug builds too: its loops over every cell at -O0 cost
  # milliseconds a frame.
  flow_volume_library = static_library('remix_flow_volume', 'flow_volume.cpp', 'flow_scene.cpp', 'flow_movers.cpp',
    include_directories : physics_includes, override_options : ['optimization=2'],
    cpp_args : cpp.get_supported_arguments('-Wno-missing-field-initializers'),
    gnu_symbol_visibility : 'hidden', pic : true)
  physics_library = static_library('remix_physics', 'flow_simulation.cpp',
    include_directories : physics_includes, dependencies : flow_dep, link_with : flow_volume_library,
    cpp_args : cpp.get_supported_arguments('-Wno-missing-field-initializers'),
    gnu_symbol_visibility : 'hidden', pic : true)
  physics_libraries = [physics_library, flow_volume_library]
endif
