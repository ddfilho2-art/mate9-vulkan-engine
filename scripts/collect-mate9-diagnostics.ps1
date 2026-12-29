[CmdletBinding()]
param(
    [Parameter(Mandatory = $false)]
    [string]$Serial,

    [Parameter(Mandatory = $false)]
    [string]$OutputDirectory
)

$ErrorActionPreference = "Stop"

try {
    $adbCommand = Get-Command "adb" -ErrorAction Stop
    $adbPath = $adbCommand.Source
    if ([string]::IsNullOrWhiteSpace($adbPath)) {
        $adbPath = "adb"
    }
}
catch {
    throw "ADB nao encontrado. Instale Android Platform Tools e adicione adb.exe ao PATH."
}

$deviceLines = & $adbPath devices 2>&1
$adbExitCode = $LASTEXITCODE
if ($adbExitCode -ne 0) {
    throw ("Falha ao executar 'adb devices': " + ($deviceLines -join [Environment]::NewLine))
}

$onlineSerials = @()
foreach ($line in @($deviceLines | Select-Object -Skip 1)) {
    if ("$line" -match '^([^\s]+)\s+device$') {
        $onlineSerials += $Matches[1]
    }
}

if ([string]::IsNullOrWhiteSpace($Serial)) {
    if ($onlineSerials.Count -eq 0) {
        $details = $deviceLines -join [Environment]::NewLine
        throw ("Nenhum dispositivo ADB autorizado foi encontrado. Verifique a depuracao USB e a autorizacao RSA." + [Environment]::NewLine + $details)
    }
    if ($onlineSerials.Count -gt 1) {
        throw ("Mais de um dispositivo ADB esta conectado. Informe -Serial. Dispositivos: " + ($onlineSerials -join ", "))
    }
    $Serial = $onlineSerials[0]
}
elseif ($onlineSerials -notcontains $Serial) {
    $details = $deviceLines -join [Environment]::NewLine
    throw ("O serial informado nao esta online/autorizado no ADB: $Serial" + [Environment]::NewLine + $details)
}

if ([string]::IsNullOrWhiteSpace($OutputDirectory)) {
    $repoRoot = Split-Path -Parent $PSScriptRoot
    $OutputDirectory = Join-Path $repoRoot "diagnostics\output"
}

if (-not (Test-Path -LiteralPath $OutputDirectory)) {
    New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
}

$timestamp = Get-Date -Format "yyyyMMdd-HHmmss"
$reportPath = Join-Path $OutputDirectory "mate9-diagnostics-$timestamp.txt"

function Add-ReportLine {
    param([AllowEmptyString()][string]$Line = "")
    Add-Content -LiteralPath $script:ReportPath -Value $Line -Encoding UTF8
}

function Add-AdbSection {
    param(
        [Parameter(Mandatory = $true)][string]$Title,
        [Parameter(Mandatory = $true)][string]$Command
    )

    Add-ReportLine ""
    Add-ReportLine ("=" * 78)
    Add-ReportLine $Title
    Add-ReportLine ("Command: adb shell " + $Command)
    Add-ReportLine ("-" * 78)

    try {
        $output = & $script:AdbPath -s $script:Serial shell $Command 2>&1
        $exitCode = $LASTEXITCODE
        if ($null -ne $output) {
            foreach ($line in @($output)) {
                Add-ReportLine ([string]$line)
            }
        }
        if ($exitCode -ne 0) {
            Add-ReportLine ("[command exit code: $exitCode]")
        }
    }
    catch {
        Add-ReportLine ("[command error: " + $_.Exception.Message + "]")
    }
}

$script:ReportPath = $reportPath
$script:AdbPath = $adbPath
$script:Serial = $Serial

@(
    "Mate 9 Vulkan Engine - read-only device diagnostics",
    "Timestamp: $(Get-Date -Format o)",
    "ADB target: one authorized device (serial withheld from report)",
    "Note: no device settings, files, permissions or partitions are changed.",
    "Note: permission checks below run as the ADB shell UID, not an APK UID."
) | ForEach-Object { Add-ReportLine $_ }

Add-AdbSection -Title "ANDROID DEVICE PROPERTIES (selected, non-account fields)" -Command "printf 'manufacturer='; getprop ro.product.manufacturer; printf 'brand='; getprop ro.product.brand; printf 'model='; getprop ro.product.model; printf 'device='; getprop ro.product.device; printf 'product='; getprop ro.product.name; printf 'board='; getprop ro.product.board; printf 'platform='; getprop ro.board.platform; printf 'hardware='; getprop ro.hardware; printf 'android_release='; getprop ro.build.version.release; printf 'android_sdk='; getprop ro.build.version.sdk; printf 'security_patch='; getprop ro.build.version.security_patch; printf 'build_display='; getprop ro.build.display.id; printf 'build_fingerprint='; getprop ro.build.fingerprint; printf 'primary_abi='; getprop ro.product.cpu.abi; printf 'abi_list='; getprop ro.product.cpu.abilist; printf 'gles_version='; getprop ro.opengles.version"

Add-AdbSection -Title "KERNEL" -Command "uname -a; echo '-- /proc/version --'; cat /proc/version"

Add-AdbSection -Title "CPU (serial and unrelated fields excluded)" -Command "grep -E '^(processor|Processor|model name|BogoMIPS|Features|CPU architecture|CPU implementer|CPU variant|CPU part|CPU revision)' /proc/cpuinfo"

Add-AdbSection -Title "MEMORY SUMMARY" -Command "head -n 16 /proc/meminfo"

Add-AdbSection -Title "ANDROID GRAPHICS FEATURES" -Command "pm list features | grep -iE 'vulkan|opengles|graphics'"

Add-AdbSection -Title "SURFACEFLINGER GPU / EGL / OPENGL STRINGS" -Command "dumpsys SurfaceFlinger | grep -iE 'GLES:|GL_VENDOR|GL_RENDERER|GL_VERSION|Mali|Vulkan|EGL' | head -n 60"

Add-AdbSection -Title "KBASE MODULE AND DEVICE NODE" -Command "echo '-- matching modules --'; cat /proc/modules | grep -iE 'mali|kbase|ump'; echo '-- device nodes --'; ls -l /dev/mali0 /dev/mali /dev/ump 2>&1; echo '-- SELinux label --'; ls -Z /dev/mali0 2>&1; echo '-- module version files --'; if [ -r /sys/module/mali_kbase/version ]; then cat /sys/module/mali_kbase/version; fi; if [ -r /sys/module/mali/version ]; then cat /sys/module/mali/version; fi"

Add-AdbSection -Title "KBASE NODE ACCESS AS ADB SHELL UID (NO WRITES)" -Command "id; if [ -e /dev/mali0 ]; then echo 'NODE_EXISTS=yes'; else echo 'NODE_EXISTS=no'; fi; if [ -r /dev/mali0 ]; then echo 'SHELL_READ_PERMISSION=yes'; else echo 'SHELL_READ_PERMISSION=no'; fi; if [ -w /dev/mali0 ]; then echo 'SHELL_WRITE_PERMISSION=yes'; else echo 'SHELL_WRITE_PERMISSION=no'; fi"

Add-AdbSection -Title "GPU / VULKAN SYSTEM LIBRARY PATHS" -Command "ls -l /vendor/lib64/egl/libGLES_mali.so /vendor/lib64/hw/vulkan.* /system/lib64/hw/vulkan.* /vendor/lib/egl/libGLES_mali.so /vendor/lib/hw/vulkan.* /system/lib/hw/vulkan.* 2>&1"

Add-AdbSection -Title "SELINUX MODE" -Command "getenforce"

Add-ReportLine ""
Add-ReportLine "END OF REPORT"
Add-ReportLine "The ADB-shell access result is not an app-UID access result."

Write-Host ""
Write-Host "Relatorio criado:"
Write-Host $reportPath
Write-Host ""
Write-Host "Anexe este TXT na conversa para a proxima etapa."
