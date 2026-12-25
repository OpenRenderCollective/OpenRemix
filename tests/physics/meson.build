if flow_enabled
  flow_volume_test = executable('remix-flow-volume-test', 'flow_volume.cpp',
    include_directories : test_includes, link_with : [flow_volume_library, scene_library])
  test('Flow volume boxes, coarsening, glows, light, scene and NanoVDB refusal', flow_volume_test)
endif
if physx_enabled
  splash_launch_test = executable('remix-splash-launch-test', 'splash_launch.cpp',
    include_directories : test_includes, link_with : [physx_library], dependencies : physx_dep)
  test('Splash launch: shapes, spacing, budget and seed', splash_launch_test)
endif
