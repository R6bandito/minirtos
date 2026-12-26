param(
    [ValidateSet("host", "cm4", "all")]
    [string]$Target = "host",
    [string]$Step = ""
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path

function Invoke-HostBuildAndTest([string]$OnlyStep) {
    $HostBuildDir = Join-Path $Root "build/host"
    Write-Host "[CMAKE] Configuring host_test in $HostBuildDir ..."
    & cmake -S $Root -B $HostBuildDir -G Ninja -DCMAKE_C_COMPILER=gcc -DMR_PORT=host_test
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "[BUILD] Building host_test targets ..."
    & cmake --build $HostBuildDir
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    if ($OnlyStep -eq "1") {
        $Exe = Join-Path $HostBuildDir "test_s1_layout_list.exe"
        Write-Host "[RUN] $Exe"
        & $Exe | Out-Host
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } elseif ($OnlyStep -eq "2a") {
        $Exe = Join-Path $HostBuildDir "test_s2a_core_locks.exe"
        Write-Host "[RUN] $Exe"
        & $Exe | Out-Host
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } elseif ($OnlyStep -eq "2b") {
        $Exe = Join-Path $HostBuildDir "test_s2b_sched_idle.exe"
        Write-Host "[RUN] $Exe"
        & $Exe | Out-Host
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } elseif ($OnlyStep -eq "2c") {
        $Exe = Join-Path $HostBuildDir "test_s2c_task_init_del.exe"
        Write-Host "[RUN] $Exe"
        & $Exe | Out-Host
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } else {
        Write-Host "[TEST] Running CTest suite ..."
        & ctest --test-dir $HostBuildDir --output-on-failure | Out-Host
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }
}

function Invoke-Cm4Build() {
    $Cm4BuildDir = Join-Path $Root "build/cm4"
    $Toolchain = Join-Path $Root "cmake/arm-none-eabi-gcc.cmake"
    Write-Host "[CMAKE] Configuring cortex_m4 cross-build in $Cm4BuildDir ..."
    & cmake -S $Root -B $Cm4BuildDir -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$Toolchain"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "[BUILD] Building cortex_m4 libminirtos.a ..."
    & cmake --build $Cm4BuildDir
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

if ($Target -eq "host") {
    Invoke-HostBuildAndTest $Step
} elseif ($Target -eq "cm4") {
    Invoke-Cm4Build
} else {
    Invoke-HostBuildAndTest $Step
    Invoke-Cm4Build
}
