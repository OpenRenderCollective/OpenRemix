postfx_library = static_library('remix_postfx', 'renderer.cpp', 'motion_blur.cpp', 'convolution.cpp',
  'remixfx_manifest.cpp', 'remixfx_module.cpp', 'remixfx_frame.cpp', 'remixfx.cpp', postfx_shaders,
  link_with : [pipeline_library, scene_library], dependencies : vulkan_dep,
  include_directories : [native_include, remix_public_include, image_include],
  cpp_args : cpp.get_supported_arguments('-Wno-missing-field-initializers'),
  gnu_symbol_visibility : 'hidden', pic : true)
