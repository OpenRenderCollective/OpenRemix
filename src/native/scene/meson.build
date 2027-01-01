scene_library = static_library('remix_scene',
  'emission.cpp', 'trace_frame.cpp', 'opacity.cpp', 'micromap.cpp', 'bake_scene.cpp', 'reflection_volumes.cpp', 'bake_diagnostics.cpp', 'bake_charts.cpp', 'bake_binding.cpp', 'blood.cpp',
  'caustic_body.cpp', 'content_hash.cpp', 'relief_cones.cpp', 'relief_maps.cpp', 'relief_shell.cpp', 'images.cpp', 'packages.cpp', 'instances.cpp', 'lights.cpp', 'light_bvh.cpp', 'light_gather.cpp', 'ies.cpp', 'light_visibility.cpp', 'material_overrides.cpp', 'materials.cpp', 'math.cpp', 'meshes.cpp', 'particles.cpp', 'physics.cpp', 'publish.cpp', 'resources.cpp', 'retained.cpp', 'static_scene.cpp', 'stereo.cpp', 'textures.cpp', 'temporal.cpp', 'ui.cpp', 'validation.cpp', 'water.cpp',

  dependencies : [filesystem_dep, gdeflate_dep], include_directories : [remix_public_include, native_include, image_include],
  cpp_args : cpp.get_supported_arguments('-Wno-missing-field-initializers'),
  cpp_pch : '../pch/native_pch.h',
  gnu_symbol_visibility : 'hidden', pic : true)
