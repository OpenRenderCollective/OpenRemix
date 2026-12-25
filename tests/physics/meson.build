if flow_enabled
  flow_volume_test = executable('remix-flow-volume-test', 'flow_volume.cpp',
    include_directories : test_includes, link_with : [flow_volume_library, scene_library])
  test('Flow volume bricks, boxes, glows and scene', flow_volume_test)
endif
