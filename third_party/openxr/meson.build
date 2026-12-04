# OpenXR SDK 1.1.65 (the git submodule OpenXR-SDK, pinned in upstream.json):
# the headers of OpenXR stereo output (src/native/runtime/xr_session.cpp).
# Nothing is linked: the runtime loads the system's or the host's
# openxr_loader at startup, only when XR is enabled.
fs = import('fs')
if not fs.exists('OpenXR-SDK/include/openxr/openxr.h')
  error('OpenXR output needs the OpenXR SDK submodule: git submodule update --init third_party/openxr/OpenXR-SDK')
endif
openxr_dep = declare_dependency(include_directories : include_directories('OpenXR-SDK/include', is_system : true))
install_data('OpenXR-SDK/LICENSE', rename : 'OpenXR.txt', install_dir : get_option('datadir') / 'remix/licenses')
