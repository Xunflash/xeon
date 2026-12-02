vulkan_dep = dependency('vulkan', required: false)
glslc = find_program('glslc', required: false)

if not vulkan_dep.found()
  warning('vulkan dependency not found; skipping xeon-fx plugin')
elif not glslc.found()
  warning('glslc not found; skipping xeon-fx plugin')
else
  fx_shaders = [
    ['quad_vert', 'shaders/quad.vert'],
    ['blur_down_frag', 'shaders/blur_down.frag'],
    ['blur_up_frag', 'shaders/blur_up.frag'],
    ['surface_rounded_frag', 'shaders/surface_rounded.frag'],
    ['liquid_glass_frag', 'shaders/liquid_glass.frag'],
    ['shadow_frag', 'shaders/shadow.frag'],
  ]

  fx_shader_headers = []
  foreach s : fx_shaders
    fx_shader_headers += custom_target(
      s[0] + '_spv_h',
      input: s[1],
      output: s[0] + '.spv.h',
      command: [
        glslc,
        '-O',
        '--target-env=vulkan1.1',
        '-mfmt=c',
        '@INPUT@',
        '-o', '@OUTPUT@',
      ],
    )
  endforeach

  fx_sources = files(
    'fx_config.c',
    'fx_anim.c',
    'fx_vk.c',
    'fx_switcher.c',
    'fx_main.c',
  ) + fx_shader_headers

  shared_module(
    'xeon-fx',
    fx_sources,
    include_directories: [labwc_inc, include_directories('.')],
    dependencies: [
      server_protos,
      wayland_server,
      wlroots,
      vulkan_dep,
      cairo,
      pangocairo,
      xml2,
      pixman,
      drm,
      math,
      glib,
    ],
    install: true,
    install_dir: plugin_dir,
    c_args: [
      '-Wno-shadow',
    ],
  )
endif
