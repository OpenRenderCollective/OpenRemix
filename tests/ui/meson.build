text_test = executable('remix-text-input-test', 'text_input.cpp', dependencies : imgui_dep)
test('SDL text editing and capture', text_test)
profile_ui_test = executable('remix-profile-ui-test', 'profiles.cpp',
  '../../src/native/runtime/settings.cpp', '../../src/native/runtime/profiles.cpp',
  '../../src/native/ui/profile_actions.cpp', '../../src/native/ui/profiles.cpp', '../../src/native/ui/style.cpp',
  '../../src/native/ui/themes.cpp',
  '../../src/native/ui/widgets.cpp', '../../src/native/ui/panel.cpp',
  '../../src/native/ui/mods.cpp',
  '../../src/native/api/imgui_compat.cpp',
  include_directories : [remix_public_include, native_include], dependencies : [imgui_dep, filesystem_dep],
  cpp_args : cpp.get_supported_arguments('-Wno-unused-parameter')) # as the runtime's shell_args
test('Profile dialogs and input capture', profile_ui_test, args : ['@CONFIG_DIR@'])
slider_ui_test = executable('remix-slider-ui-test', 'sliders.cpp',
  '../../src/native/runtime/settings.cpp', '../../src/native/runtime/profiles.cpp',
  '../../src/native/ui/profile_actions.cpp', '../../src/native/ui/profiles.cpp', '../../src/native/ui/style.cpp',
  '../../src/native/ui/themes.cpp',
  '../../src/native/ui/widgets.cpp', '../../src/native/ui/panel.cpp',
  '../../src/native/ui/mods.cpp',
  '../../src/native/api/imgui_compat.cpp',
  include_directories : [remix_public_include, native_include], dependencies : [imgui_dep, filesystem_dep],
  cpp_args : cpp.get_supported_arguments('-Wno-unused-parameter'))
test('Panel sliders follow a drag', slider_ui_test, args : ['@CONFIG_DIR@'])
theme_test = executable('remix-ui-theme-test', 'themes.cpp',
  '../../src/native/runtime/settings.cpp', '../../src/native/runtime/profiles.cpp',
  '../../src/native/ui/style.cpp', '../../src/native/ui/themes.cpp',
  include_directories : [remix_public_include, native_include], dependencies : [imgui_dep, filesystem_dep],
  cpp_args : cpp.get_supported_arguments('-Wno-unused-parameter'))
test('Panel themes are complete, readable and saved', theme_test, args : ['@CONFIG_DIR@'])
# Pictures to look at, drawn without a window or a GPU.
theme_pictures = executable('remix-ui-theme-pictures', 'theme_pictures.cpp',
  '../../src/native/runtime/settings.cpp', '../../src/native/runtime/profiles.cpp',
  '../../src/native/ui/profile_actions.cpp', '../../src/native/ui/profiles.cpp', '../../src/native/ui/style.cpp',
  '../../src/native/ui/themes.cpp', '../../src/native/ui/widgets.cpp', '../../src/native/ui/panel.cpp',
  '../../src/native/ui/mods.cpp', '../../src/native/ui/font.cpp', '../../src/native/api/imgui_compat.cpp',
  include_directories : [remix_public_include, native_include, image_include],
  dependencies : [imgui_dep, filesystem_dep], cpp_args : cpp.get_supported_arguments('-Wno-unused-parameter'))
test('Panel themes drawn to pictures', theme_pictures, args : [meson.current_build_dir() / 'theme-pictures'],
  timeout : 120)
