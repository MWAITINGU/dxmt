lib_d3d12 = cpp.find_library('d3d12')
lib_d3dcompiler = cpp.find_library('d3dcompiler_47')

executable('dx12_smoke', ['dx12_smoke.cpp'],
  dependencies: [ lib_d3d12, lib_d3dcompiler ]
)

executable('dx12_render', ['dx12_render_test.cpp'],
  dependencies: [ lib_d3d12, lib_d3dcompiler ]
)

executable('dx12_caps2', ['dx12_caps2_test.cpp'],
  dependencies: [ lib_d3d12, lib_d3dcompiler ]
)

lib_dxgi = cpp.find_library('dxgi')

executable('dx12_tiles', ['dx12_tiles_test.cpp'],
  dependencies: [ lib_d3d12, lib_dxgi ]
)

executable('dx12_queues', ['dx12_queues_test.cpp'],
  dependencies: [ lib_d3d12, lib_d3dcompiler, lib_dxgi ]
)

executable('dx12_tess', ['dx12_tess_test.cpp'],
  dependencies: [ lib_d3d12, lib_d3dcompiler ]
)

executable('dx12_alu', ['dx12_alu_bench.cpp'],
  dependencies: [ lib_d3d12, lib_d3dcompiler ]
)
