render_thread_test = executable('remix-render-thread-test', 'render_thread.cpp',
  include_directories : test_includes, dependencies : threads_dep)
test('Render thread handoff, draining and errors', render_thread_test, timeout : 30)
render_thread_stress_test = executable('remix-render-thread-stress-test', 'render_thread_stress.cpp',
  link_with : shell_platform, include_directories : test_includes, dependencies : threads_dep)
test('Render thread: start, submit, wait and stop many times', render_thread_stress_test, timeout : 300)
watchdog_test = executable('remix-watchdog-test', 'watchdog.cpp',
  link_with : shell_platform, include_directories : test_includes, dependencies : threads_dep)
test('Performance log: what hangs when no picture comes', watchdog_test,
  args : [meson.current_build_dir() / 'watchdog'], timeout : 60)
gpu_timings_test = executable('remix-gpu-timings-test', 'gpu_timings.cpp',
  include_directories : test_includes)
test('GPU pass timings: own times, order and counter wrap', gpu_timings_test, timeout : 30)
perf_stats_test = executable('remix-perf-stats-test', 'perf_stats.cpp',
  include_directories : test_includes)
test('Performance figures: percentiles, time lost, card at work and idle', perf_stats_test, timeout : 30)
perf_log_test = executable('remix-perf-log-test', 'perf_log.cpp',
  link_with : shell_platform, include_directories : test_includes, dependencies : threads_dep)
test('Performance log: the limit, slow frames, lines and file', perf_log_test,
  args : [meson.current_build_dir() / 'performance-log'], timeout : 30)
perf_spikes_test = executable('remix-perf-spikes-test', 'perf_spikes.cpp',
  link_with : shell_platform, include_directories : test_includes, dependencies : threads_dep)
test('Performance log: the cause of a slow frame', perf_spikes_test, timeout : 30)
perf_parts_test = executable('remix-perf-parts-test', 'perf_parts.cpp',
  link_with : shell_platform, include_directories : test_includes, dependencies : threads_dep)
test('Performance log: what a frame is made of, sums, nesting and the slow ones', perf_parts_test, timeout : 30)
frame_latency_test = executable('remix-frame-latency-test', 'frame_latency.cpp',
  include_directories : test_includes, dependencies : threads_dep)
test('Frame latency: stages, history, late GPU times and clock conversion', frame_latency_test, timeout : 30)
if not metal_backend
  gpu_markers_test = executable('remix-gpu-markers-test', 'gpu_markers.cpp',
    include_directories : test_includes, dependencies : vulkan_dep)
  test('How far the card came in a frame that hangs', gpu_markers_test, timeout : 30)
  gpu_parts_test = executable('remix-gpu-parts-test', 'gpu_parts.cpp',
    include_directories : test_includes, dependencies : vulkan_dep.partial_dependency(compile_args : true, includes : true))
  test('GPU pass timers: the parts between passes', gpu_parts_test, timeout : 30)
endif
if get_option('gpu_tests') and not metal_backend
  input_events_test = executable('remix-input-events-test', 'input_events.cpp',
    link_with : shell_platform, include_directories : test_includes,
    dependencies : [sdl3_dep, vulkan_dep, threads_dep])
  test('SDL raw events during UI capture', input_events_test, timeout : 30)
endif
