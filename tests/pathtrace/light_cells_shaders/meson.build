light_cells_test_shaders = custom_target('light_cells_test-shaders',
  output : 'embedded.h', command : shader_generate + ['light_cells_test'],
  depfile : 'embedded.d', depend_files : shader_generator_files, env : shader_env)
