scene_test = executable('remix-scene-test', 'resources.cpp',
  include_directories : test_includes, link_with : scene_library)
configure_file(input : 'fixtures/colors.png', output : 'raster-colors.png', copy : true)
test('Scene resources and image decoding', scene_test, args : [meson.current_build_dir() / 'resources'])
retained_test = executable('remix-retained-test', 'retained.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Retained instance registration, replay and lifetimes', retained_test)
bake_scene_test = executable('remix-bake-scene-test', 'bake_scene.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Bake scene membership, content identity and snapshot ownership', bake_scene_test)
publish_test = executable('remix-publish-test', 'publish.cpp',
  include_directories : test_includes, link_with : scene_library, dependencies : threads_dep)
test('Published frames and resource lifetime', publish_test, timeout : 60)
volume_shafts_test = executable('remix-volume-shafts-test', 'volume_shafts.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Light shafts drawn, published and chosen', volume_shafts_test)
refresh_test = executable('remix-mesh-refresh-test', 'refresh.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Mesh refresh lineage, retained replay and correspondence', refresh_test)
temporal_test = executable('remix-temporal-test', 'temporal.cpp',
  include_directories : test_includes, link_with : scene_library, cpp_args : test_cpp_args)
test('Temporal submitted-frame ownership and correspondence', temporal_test)
light_bvh_test = executable('remix-light-bvh-test', 'light_bvh.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Analytic lights and importance hierarchy', light_bvh_test)
opaque_texels_test = executable('remix-opaque-texels-test', 'opaque_texels.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Texels that are not opaque by rectangle', opaque_texels_test)
light_gather_test = executable('remix-light-gather-test', 'light_gather.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Light gather kept from frame to frame', light_gather_test)
ies_test = executable('remix-ies-test', 'ies.cpp',
  include_directories : test_includes, link_with : scene_library)
test('IES profiles and light cookies', ies_test)
emission_test = executable('remix-emission-test', 'emission.cpp',
  include_directories : test_includes, link_with : scene_library, cpp_args : test_cpp_args)
test('Emission reduction and area light ownership', emission_test)
trace_frame_test = executable('remix-trace-frame-test', 'trace_frame.cpp',
  include_directories : test_includes, link_with : scene_library, cpp_args : test_cpp_args)
test('CPU tracing preparation and snapshot ownership', trace_frame_test)
pbr_test = executable('remix-pbr-resource-test', 'pbr.cpp',
  include_directories : test_includes, link_with : scene_library)
test('PBR material validation and texture lifetime', pbr_test)
optics_test = executable('remix-optics-test', 'optics.cpp',
  include_directories : test_includes)
test('Measured optical media, world units and boundary reflectance', optics_test)
portals_test = executable('remix-ray-portals-test', 'portals.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Ray portal frames from standalone portal draws', portals_test)
materials_ext_test = executable('remix-material-extensions-test', 'materials_ext.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Instance material and dynamic textures', materials_ext_test)
material_overrides_test = executable('remix-material-overrides-test', 'material_overrides.cpp',
  include_directories : test_includes, link_with : scene_library, cpp_args : test_cpp_args)
test('Material PBR overrides, persistence and viewport picking', material_overrides_test)
opacity_test = executable('remix-opacity-test', 'opacity.cpp',
  include_directories : test_includes, link_with : scene_library, cpp_args : test_cpp_args)
test('Opaque traversal atlas coverage and snapshot ownership', opacity_test)
micromap_test = executable('remix-micromap-test', 'micromap.cpp',
  include_directories : test_includes, link_with : scene_library, cpp_args : test_cpp_args)
test('Opacity micromap order, nesting and soundness', micromap_test)
compressed_test = executable('remix-compressed-texture-test', 'compressed.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Compressed BC textures, coverage and aliasing', compressed_test)
usd_lights_test = executable('remix-usd-lights-test', 'usd_lights.cpp', include_directories : test_includes, link_with : scene_library)
test('USD light conversion and BC4 BC6H assets', usd_lights_test)

bake_charts_test = executable('remix-bake-charts-test', 'bake_charts.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Surface chart capture, content identity and ownership', bake_charts_test)
particles_test = executable('remix-particles-test', 'particles.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Particle emitters: validation, presets, slices and spawns', particles_test)
stereo_test = executable('remix-stereo-test', 'stereo.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Stereo center camera, eyes and head look', stereo_test)
packages_test = executable('remix-packages-test', 'packages.cpp',
  include_directories : test_includes, link_with : scene_library, dependencies : gdeflate_encoder_dep)
test('Remix asset packages and GDeflate blobs', packages_test, args : [meson.current_build_dir() / 'packages'], timeout : 120)
dds_formats_test = executable('remix-dds-formats-test', 'dds_formats.cpp',
  include_directories : test_includes, link_with : scene_library)
test('DDS formats read from files', dds_formats_test)
relief_cones_test = executable('remix-relief-cones-test', 'relief_cones.cpp',
  include_directories : test_includes, link_with : scene_library)
test('SCCR cone maps against brute-force cones', relief_cones_test, timeout : 120)
relief_maps_test = executable('remix-relief-maps-test', 'relief_maps.cpp',
  include_directories : test_includes, link_with : scene_library)
test('SCCR fields, background cones and their disk cache', relief_maps_test, timeout : 120)
relief_shell_test = executable('remix-relief-shell-test', 'relief_shell.cpp',
  include_directories : test_includes, link_with : scene_library)
test('SCCR shell data: neighbours, welded directions and fold limits', relief_shell_test, timeout : 120)
physics_test = executable('remix-physics-test', 'physics.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Physics effects: validation, lifetimes, budgets and emission', physics_test)
water_bodies_test = executable('remix-water-bodies-test', 'water.cpp',
  include_directories : test_includes, link_with : scene_library)
test('Water: found, covered and meshed', water_bodies_test)
blood_test = executable('remix-blood-test', 'blood.cpp',
  include_directories : test_includes, link_with : scene_library, dependencies : dependency('threads'))
test('Blood: splashes, their tiles, and making way', blood_test)
