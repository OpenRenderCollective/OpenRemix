text_test = executable('remix-text-input-test', 'text_input.cpp', dependencies : imgui_dep)
test('SDL text editing and capture', text_test)
profile_ui_test = executable('remix-profile-ui-test', 'profiles.cpp',
  '../../src/native/runtime/settings.cpp', '../../src/native/runtime/profiles.cpp',
  '../../src/native/ui/profile_actions.cpp', '../../src/native/ui/profiles.cpp', '../../src/native/ui/style.cpp',
  '../../src/native/ui/widgets.cpp', '../../src/native/ui/panel.cpp',
  '../../src/native/ui/mods.cpp',
  '../../src/native/api/imgui_compat.cpp',
  include_directories : [remix_public_include, native_include], dependencies : [imgui_dep, filesystem_dep],
  cpp_args : cpp.get_supported_arguments('-Wno-unused-parameter')) # as the runtime's shell_args
test('Profile dialogs and input capture', profile_ui_test, args : ['@CONFIG_DIR@'])
slider_ui_test = executable('remix-slider-ui-test', 'sliders.cpp',
  '../../src/native/runtime/settings.cpp', '../../src/native/runtime/profiles.cpp',
  '../../src/native/ui/profile_actions.cpp', '../../src/native/ui/profiles.cpp', '../../src/native/ui/style.cpp',
  '../../src/native/ui/widgets.cpp', '../../src/native/ui/panel.cpp',
  '../../src/native/ui/mods.cpp',
  '../../src/native/api/imgui_compat.cpp',
  include_directories : [remix_public_include, native_include], dependencies : [imgui_dep, filesystem_dep],
  cpp_args : cpp.get_supported_arguments('-Wno-unused-parameter'))
test('Panel sliders follow a drag', slider_ui_test, args : ['@CONFIG_DIR@'])
free_camera_ui_test = executable('remix-free-camera-ui-test', 'free_camera.cpp',
  '../../src/native/runtime/settings.cpp', '../../src/native/runtime/profiles.cpp',
  '../../src/native/ui/camera_files.cpp', '../../src/native/ui/camera_gamepad.cpp',
  '../../src/native/ui/camera_path_editor.cpp', '../../src/native/ui/free_camera.cpp',
  '../../src/native/ui/free_camera_input.cpp', '../../src/native/ui/free_camera_window.cpp',
  '../../src/native/ui/style.cpp', '../../src/native/ui/widgets.cpp',
  include_directories : [remix_public_include, native_include], dependencies : [imgui_dep, filesystem_dep],
  cpp_args : cpp.get_supported_arguments('-Wno-unused-parameter'))
test('Free camera controls and window', free_camera_ui_test, args : ['@CONFIG_DIR@'])
