if flow_enabled
  flow_volume_test = executable('remix-flow-volume-test', 'flow_volume.cpp',
    include_directories : test_includes, link_with : [flow_volume_library, scene_library])
  test('Flow volume boxes, coarsening, glows, light, scene and NanoVDB refusal', flow_volume_test)
endif
