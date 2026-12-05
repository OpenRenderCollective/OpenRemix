pathtrace_library = static_library('remix_pathtrace',
  'blue_noise.cpp', 'diagnostics.cpp',
  'light_guiding.cpp', 'sky_guiding.cpp', 'restir.cpp', 'regir.cpp', 'xr_eyes.cpp', 'sparse.cpp', 'sheet_tiles.cpp', 'volume.cpp', 'orca.cpp', 'local_lights.cpp', 'camera_culling.cpp', 'pbr_reuse.cpp', 'ray_profile.cpp', 'sharc.cpp', 'gbuffer.cpp', 'temporal.cpp', 'blas.cpp', 'geometry.cpp', 'memory.cpp', 'renderer.cpp', 'rendering.cpp', 'tlas.cpp', 'tlas_policy.cpp', 'shader_code.cpp',
  pathtrace_shaders[0], pathtrace_shaders[2],
  link_with : [scene_library, raster_library, denoise_library, upscale_library] + sky_libraries,
  dependencies : [vulkan_dep, nrd_dep, xz_dep, numos_dep], include_directories : [remix_public_include, native_include, image_include],
  cpp_args : cpp.get_supported_arguments('-Wno-missing-field-initializers'),
  cpp_pch : '../pch/native_pch.h',
  gnu_symbol_visibility : 'hidden', pic : true)
