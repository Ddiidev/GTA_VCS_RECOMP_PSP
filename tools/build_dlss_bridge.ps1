param(
    [Parameter(Mandatory)][string]$SdkDirectory,
    [string]$VulkanInclude,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [ValidateSet('Vulkan','DirectX12')][string]$Backend = 'Vulkan'
)

$ErrorActionPreference = 'Stop'
$dx12 = $Backend -eq 'DirectX12'
if (!$dx12 -and !$VulkanInclude) { throw 'VulkanInclude is required for the Vulkan bridge.' }
$source = if ($dx12) { Join-Path $PSScriptRoot '../graphics/dx12_dlss_ngx.cpp' }
          else { Join-Path $PSScriptRoot '../graphics/vulkan_dlss_ngx.cpp' }
$finder = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$vs = & $finder -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw 'MSVC Build Tools x64 are required for the NGX bridge.' }
$toolset = Get-ChildItem -LiteralPath (Join-Path $vs 'VC/Tools/MSVC') -Directory |
    Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
$kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits/10'
$kit = Get-ChildItem -LiteralPath (Join-Path $kits 'Include') -Directory |
    Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName 'um/windows.h') } |
    Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
if (!$toolset -or !$kit) { throw 'MSVC and a Windows SDK are required for the NGX bridge.' }

$compiler = Join-Path $toolset.FullName 'bin/Hostx64/x64'
$kitLib = Join-Path $kits ('Lib/' + $kit.Name)
$env:PATH = "$compiler;$env:PATH"
$env:INCLUDE = (@((Join-Path $toolset.FullName 'include')) + @('ucrt','shared','um') |
    ForEach-Object { if ([IO.Path]::IsPathRooted($_)) { $_ } else { Join-Path $kit.FullName $_ } }) -join ';'
$env:LIB = @((Join-Path $toolset.FullName 'lib/x64'), (Join-Path $kitLib 'ucrt/x64'),
            (Join-Path $kitLib 'um/x64')) -join ';'

$sdkInclude = Join-Path $SdkDirectory 'include'
$ngx = if ($dx12) { Join-Path $SdkDirectory 'lib/Windows_x86_64/x64/nvsdk_ngx_s.lib' }
       else { Join-Path $SdkDirectory 'lib/Windows_x86_64/khr/x64/nvsdk_ngx_khr_s.lib' }
$ngDll = Join-Path $SdkDirectory 'lib/Windows_x86_64/rel/nvngx_dlss.dll'
$ngFgDll = Join-Path $SdkDirectory 'lib/Windows_x86_64/rel/nvngx_dlssg.dll'
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$name = if ($dx12) { 'VcsDx12DlssBridge' } else { 'VcsDlssBridge' }
$bridge = Join-Path $OutputDirectory "$name.dll"
$object = Join-Path $OutputDirectory "$name.obj"
$import = Join-Path $OutputDirectory "$name.lib"
$includes = @("/I$sdkInclude")
$libs = @('advapi32.lib', 'user32.lib')
if ($dx12) { $libs += 'dxgi.lib' } else { $includes += "/I$VulkanInclude" }
& (Join-Path $compiler 'cl.exe') /nologo /std:c++20 /O2 /EHsc /MT /LD @includes "/Fo$object" "/Fe$bridge" $source $ngx @libs /link "/IMPLIB:$import"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Copy-Item -LiteralPath $ngDll -Destination $OutputDirectory -Force
if ($dx12 -and (Test-Path -LiteralPath $ngFgDll)) {
    Copy-Item -LiteralPath $ngFgDll -Destination $OutputDirectory -Force
}
