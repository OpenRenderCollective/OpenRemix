usd_test = executable('remix-usd-test', 'loading.cpp',
  include_directories : test_includes, cpp_args : usd_args,
  dependencies : usd_deps + [threads_dep], link_with : [usd_library, scene_library])
test('USD composition, host coordinates and reload', usd_test, args : [meson.current_source_dir() / 'fixtures'], timeout : 120)
usd_mods_probe = executable('remix-usd-mods-probe', 'mods_probe.cpp',
  include_directories : test_includes, cpp_args : usd_args,
  dependencies : usd_deps + [threads_dep], link_with : [usd_library, scene_library])
usd_probe = executable('remix-usd-probe', 'probe.cpp',
  include_directories : test_includes, cpp_args : usd_args,
  dependencies : usd_deps + [threads_dep], link_with : [usd_library, scene_library])
replacements_test = executable('remix-usd-replacements-test', 'replacements.cpp', 'pbr_materials.cpp',
  '../../src/native/forward/material.cpp', '../../src/native/forward/bake/data.cpp',
  '../../src/native/forward/lighting.cpp',
  include_directories : test_includes, cpp_args : usd_args,
  dependencies : usd_deps + [threads_dep], link_with : [usd_library, scene_library])
test('USD captured hash replay and replacement reload', replacements_test, args : [meson.current_source_dir() / 'fixtures'], timeout : 120)
usd_api_test = executable('remix-usd-api-test', 'api.cpp', include_directories : test_includes, link_with : remix)
test('USD CPU-only versioned API', usd_api_test, args : [meson.current_source_dir() / 'fixtures/capture.usda'])

if get_option('gpu_tests') and system == 'linux'
  usd_gpu_api_test = executable('remix-usd-gpu-api-test', 'api_gpu.cpp', include_directories : test_includes, dependencies : threads_dep, link_with : remix)
  test('USD frame-boundary reload API', usd_gpu_api_test, args : [meson.current_source_dir() / 'fixtures/capture.usda'], timeout : 30)
endif
capture_test = executable('remix-usd-capture-test', 'capture.cpp',
  include_directories : test_includes, cpp_args : usd_args,
  dependencies : usd_deps + [threads_dep], link_with : [usd_library, scene_library])
test('USD scene capture round trip', capture_test, timeout : 120)

test('USD generated PBR materials and immutable bake reload', replacements_test, args : ['--pbr'], timeout : 30)
material_overrides_usd_test = executable('remix-usd-material-overrides-test', 'material_overrides_usd.cpp',
  include_directories : test_includes, cpp_args : usd_args,
  dependencies : usd_deps + [threads_dep], link_with : [usd_library, scene_library])
test('USD mod material overrides round trip', material_overrides_usd_test, timeout : 60)
mod_stamps_test = executable('remix-usd-mod-stamps-test', 'mod_stamps.cpp', include_directories : test_includes)
test('USD mod files changed under a load', mod_stamps_test)
submission_test = executable('remix-usd-submission-test', 'submission.cpp',
  include_directories : test_includes, cpp_args : usd_args,
  dependencies : usd_deps + [threads_dep], link_with : [usd_library, scene_library])
test('USD replacements published, kept and taken apart', submission_test)
mod_cache_test = executable('remix-usd-mod-cache-test', 'mod_cache.cpp',
  include_directories : test_includes, cpp_args : usd_args,
  dependencies : usd_deps + [threads_dep], link_with : [usd_library, scene_library])
test('USD mod cache round trip', mod_cache_test, args : [meson.current_build_dir() / 'mod-cache'], timeout : 60)
draw_distance_test = executable('remix-usd-draw-distance-test', 'draw_distance.cpp',
  include_directories : test_includes, cpp_args : usd_args,
  dependencies : usd_deps + [threads_dep], link_with : [usd_library, scene_library])
test('USD PointInstancer copies and their distance', draw_distance_test)
kept_test = executable('remix-usd-kept-test', 'kept.cpp',
  include_directories : test_includes, cpp_args : usd_args,
  dependencies : usd_deps + [threads_dep], link_with : [usd_library, scene_library])
test('USD replacements of scene instances held while still', kept_test, args : [meson.current_build_dir() / 'kept-mods'], timeout : 120)
