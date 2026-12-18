subdir('util')
subdir('airconv')

if not dxmt_crossbuild
subdir('nativemetal')
else
subdir('winemetal')
endif

subdir('dxmt')
subdir('dxgi')
subdir('d3d11')
subdir('d3d10')

if get_option('enable_d3d12')
  # The d3d12 target needs the full D3D12 interface surface (ID3D12Device10,
  # ID3D12GraphicsCommandList7, D3D12_RESOURCE_DESC1, ...). Cross builds take
  # those from Wine's widl-generated headers; the vendored
  # include/native/directx submodule that native builds use stops at
  # ID3D12Device1 / ID3D12GraphicsCommandList2, so the target is skipped rather
  # than failing the build.
  if dxmt_crossbuild
    subdir('d3d12')
  else
    warning(
      'enable_d3d12: skipping d3d12 in native builds, the vendored mingw-directx-headers are too old. Configure a cross build (build-win64.txt) with -Dwine_install_path=... to build it.',
    )
  endif
endif

if get_option('enable_nvapi')
subdir('nvapi')
endif

if get_option('enable_nvngx')
subdir('nvngx')
endif