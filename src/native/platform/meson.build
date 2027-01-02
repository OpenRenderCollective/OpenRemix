shell_platform = static_library('remix_platform',
  'window.cpp', 'events.cpp', 'input.cpp', 'frame_latency.cpp',
  'log_file.cpp', 'perf_collector.cpp', 'perf_host.cpp', 'perf_log.cpp', 'perf_parts.cpp',
  'perf_spikes.cpp', 'perf_threads.cpp', 'thread_stacks.cpp', 'watchdog.cpp',
  dependencies : metal_backend ? [sdl3_dep, threads_dep] : [sdl3_dep, vulkan_dep, threads_dep],
  include_directories : [remix_public_include, native_include],
  cpp_args : shell_args + ['-DOPENREMIX_VERSION="' + meson.project_version() + '"'], gnu_symbol_visibility : 'hidden', pic : true)
