param(
    [Parameter(Mandatory=$true)][string]$ProjectRoot,
    [string]$Rom='',
    [string]$Build='build',
    [string]$Sdl='C:\msys64\mingw64',
    [switch]$SkipRegenerate,
    [ValidateSet('O1','O2','O3')][string]$Optimization='O2',
    [switch]$PortableDisplay,
    [switch]$ReferenceVDP,
    [switch]$ReferenceExecution,
    [ValidateRange(1,8)][int]$Jobs=$(if ($env:CMAKE_BUILD_PARALLEL_LEVEL) { [Math]::Min(8, [int]$env:CMAKE_BUILD_PARALLEL_LEVEL) } else { 2 })
)
$ErrorActionPreference='Stop'
$ProjectRoot=[IO.Path]::GetFullPath($ProjectRoot)
$buildPath=if([IO.Path]::IsPathRooted($Build)) { [IO.Path]::GetFullPath($Build) } else { Join-Path $ProjectRoot $Build }
$tools=Join-Path $Sdl 'bin'
$frameworkRoot=[IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
function Invoke-Native([string]$Executable,[string[]]$Arguments) {
    $previousPreference=$ErrorActionPreference
    try { $ErrorActionPreference='Continue'; & $Executable @Arguments; $nativeExit=$LASTEXITCODE }
    finally { $ErrorActionPreference=$previousPreference }
    if($nativeExit -ne 0) { throw "$Executable failed ($nativeExit)" }
}
. (Join-Path $frameworkRoot 'external/shared-cores/recomp-platform-core/windows/Build.ps1')
$cmake=Resolve-RecompExecutable -Name 'cmake.exe' -BinDir $tools
$compilerArgs = @(Get-RecompCompilerArgs -BinDir $tools -COnly -Build $buildPath)
$options=@('-DCMAKE_BUILD_TYPE=Release') + $compilerArgs + @(
    "-DCMAKE_PREFIX_PATH=$Sdl","-DSMSGG_ROOT=$frameworkRoot",('-DSMSGG_REGENERATE='+$(if($SkipRegenerate){'OFF'}else{'ON'})),
    "-DSMSGG_OPTIMIZATION=$Optimization",('-DSMSGG_ENABLE_GPU='+$(if($PortableDisplay){'OFF'}else{'ON'})),
    ('-DSMSGG_REFERENCE_VDP='+$(if($ReferenceVDP){'ON'}else{'OFF'})),
    ('-DSMSGG_NATIVE_EXECUTION='+$(if($ReferenceExecution){'OFF'}else{'ON'})))
if($Rom) { $options+="-DSMSGG_ROM=$((Resolve-Path -LiteralPath $Rom).Path)" }
$plan = Get-RecompBuildPlan -Source $ProjectRoot -Build $buildPath -Generator Ninja -ConfigureArgs $options -Jobs $Jobs
Invoke-Native $cmake $plan.Configure
Invoke-Native $cmake $plan.Build
Write-Host "Build ready in $buildPath"
