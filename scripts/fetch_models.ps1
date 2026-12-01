# ------------------------------------------------------------------
# fetch_models.ps1 - pull ONNX Runtime + the two ONNX models
#
#   powershell -ExecutionPolicy Bypass -File scripts\fetch_models.ps1
#
# Everything lands outside the source tree so the repo stays text-only:
#   third_party\onnxruntime\lib\onnxruntime.lib
#   third_party\onnxruntime\bin\onnxruntime.dll
#   models\face_detection_yunet_2023mar.onnx
#   models\face_landmark_468.onnx
#
# Idempotent: existing files with the expected size are left alone.
# Sources are chosen for licence cleanliness (all MIT / Apache-2.0):
#   onnxruntime  : NuGet Microsoft.ML.OnnxRuntime (MIT)
#   YuNet        : opencv_zoo (MIT)
#   FaceMesh 468 : MediaPipe FaceMesh export (Apache-2.0 derivative)
# ------------------------------------------------------------------
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$root = Split-Path -Parent $PSScriptRoot
$models = Join-Path $root 'models'
$ortDir = Join-Path $root 'third_party\onnxruntime'
$ortLib = Join-Path $ortDir 'lib\onnxruntime.lib'
$ortDll = Join-Path $ortDir 'bin\onnxruntime.dll'

New-Item -ItemType Directory -Force -Path $models, (Join-Path $ortDir 'lib'), (Join-Path $ortDir 'bin') | Out-Null

function Get-File([string]$url, [string]$dest, [int]$minBytes, [string]$label) {
    if ((Test-Path $dest) -and ((Get-Item $dest).Length -ge $minBytes)) {
        Write-Host ("[skip] {0} ({1:N0} bytes)" -f $label, (Get-Item $dest).Length)
        return
    }
    Write-Host ("[get ] {0} <- {1}" -f $label, $url)
    $tmp = "$dest.part"
    Invoke-WebRequest -Uri $url -OutFile $tmp -UseBasicParsing -TimeoutSec 300
    $len = (Get-Item $tmp).Length
    if ($len -lt $minBytes) {
        Remove-Item $tmp -Force
        throw "$label is only $len bytes (expected >= $minBytes) - wrong URL or an LFS pointer"
    }
    Move-Item -Force $tmp $dest
    Write-Host ("[ok  ] {0} {1:N0} bytes" -f $label, $len)
}

# --- 1. ONNX Runtime (NuGet package, MIT) -------------------------
$ortVersion = '1.20.1'
if (-not ((Test-Path $ortLib) -and (Test-Path $ortDll))) {
    $pkg = Join-Path $env:TEMP "microsoft.ml.onnxruntime.$ortVersion.nupkg"
    Get-File "https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/$ortVersion/microsoft.ml.onnxruntime.$ortVersion.nupkg" `
        $pkg 5000000 'Microsoft.ML.OnnxRuntime nupkg'
    $unpack = Join-Path $env:TEMP "ort_$ortVersion"
    if (Test-Path $unpack) { Remove-Item $unpack -Recurse -Force }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zipCopy = "$pkg.zip"
    Copy-Item -Force $pkg $zipCopy
    [System.IO.Compression.ZipFile]::ExtractToDirectory($zipCopy, $unpack)
    $native = Join-Path $unpack 'runtimes\win-x64\native'
    if (-not (Test-Path $native)) { throw "unexpected nupkg layout: $native missing" }
    Copy-Item (Join-Path $native 'onnxruntime.dll') $ortDll -Force
    $libSrc = Get-Item (Join-Path $native 'onnxruntime.lib')
    if ($libSrc) {
        Copy-Item $libSrc.FullName $ortLib -Force
    } else {
        # Some packages ship only the DLL; build an import lib from it.
        Write-Host '[gen ] onnxruntime.lib from the DLL'
        $vs = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC'
        $libExe = Get-ChildItem -Path $vs -Recurse -Filter 'lib.exe' -ErrorAction SilentlyContinue |
                  Where-Object { $_.FullName -match 'x64' } | Select-Object -First 1
        if (-not $libExe) { throw 'lib.exe not found; cannot synthesise onnxruntime.lib' }
        $def = Join-Path $env:TEMP 'onnxruntime.def'
        "LIBRARY onnxruntime`nEXPORTS`n    OrtGetApiBase" | Set-Content -Encoding ASCII $def
        & $libExe.FullName /def:$def /machine:x64 /out:$ortLib | Out-Null
        if (-not (Test-Path $ortLib)) { throw 'failed to synthesise onnxruntime.lib' }
    }
    $incSrc = Join-Path $unpack 'build\native\include'
    if (Test-Path $incSrc) {
        New-Item -ItemType Directory -Force -Path (Join-Path $ortDir 'include') | Out-Null
        Copy-Item (Join-Path $incSrc '*') (Join-Path $ortDir 'include') -Force
    }
    Write-Host ('[ok  ] onnxruntime.dll {0:N0} bytes' -f (Get-Item $ortDll).Length)
} else {
    Write-Host '[skip] onnxruntime (dll + lib present)'
}

# --- 2. YuNet face detector (opencv_zoo, MIT) ---------------------
Get-File 'https://media.githubusercontent.com/media/opencv/opencv_zoo/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx' `
    (Join-Path $models 'face_detection_yunet_2023mar.onnx') 200000 'YuNet 2023mar'

# --- 3. MediaPipe FaceMesh 468 (Apache-2.0 derivative) ------------
Get-File 'https://huggingface.co/astaileyyoung/FaceMeshONNX/resolve/main/mesh.onnx' `
    (Join-Path $models 'face_landmark_468.onnx') 3000000 'FaceMesh 468'

# --- 4. MediaPipe Selfie Segmentation Landscape (Apache-2.0) ------
Get-File 'https://huggingface.co/onnx-community/mediapipe_selfie_segmentation_landscape/resolve/main/onnx/model.onnx' `
    (Join-Path $models 'selfie_segmentation_landscape.onnx') 400000 'Selfie Segmentation Landscape'

Write-Host ''
Write-Host 'Done:'
Get-ChildItem $models | ForEach-Object { Write-Host ("  models\{0}  {1:N0} bytes" -f $_.Name, $_.Length) }
Write-Host ("  third_party\onnxruntime\bin\onnxruntime.dll  {0:N0} bytes" -f (Get-Item $ortDll).Length)