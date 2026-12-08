# NVIDIA's libdeflate fork with GDeflate (Remix asset packages; see README.md).
# The runtime builds only the decoder; the encoder is for tests that write packages.
gdeflate_include = include_directories('.')
gdeflate_cpu = host_machine.cpu_family() in ['aarch64', 'arm'] ? 'lib/arm/cpu_features.c' : 'lib/x86/cpu_features.c'
gdeflate_decoder = static_library('gdeflate_decoder',
  ['lib/gdeflate_decompress.c', 'lib/crc32.c', 'lib/utils.c', gdeflate_cpu],
  include_directories : gdeflate_include,
  gnu_symbol_visibility : 'hidden', pic : true, override_options : ['warning_level=0', 'werror=false'])
gdeflate_dep = declare_dependency(link_with : gdeflate_decoder, include_directories : gdeflate_include)
gdeflate_encoder = static_library('gdeflate_encoder', ['lib/gdeflate_compress.c', 'lib/deflate_compress.c'],
  include_directories : gdeflate_include,
  gnu_symbol_visibility : 'hidden', pic : true, override_options : ['warning_level=0', 'werror=false'])
gdeflate_encoder_dep = declare_dependency(link_with : gdeflate_encoder, dependencies : gdeflate_dep)
install_data('COPYING', rename : 'libdeflate.txt', install_dir : get_option('datadir') / 'remix/licenses')
