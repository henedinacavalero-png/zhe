# Restart one PnP device (camera) with administrator rights.
# Used once to recover a UVC camera left in a bad state after native-type
# probing; writes a small log so the caller can poll the result.
param(
    [string]$InstanceId = 'USB\VID_30C9&PID_00D3&MI_00\7&2EEF5A98&0&0000',
    [string]$Log = 'C:\beauty_vcam_v1\logs\restart_camera.log'
)

$ErrorActionPreference = 'Continue'
"start  $(Get-Date -Format o)" | Out-File -LiteralPath $Log -Encoding UTF8
"device $InstanceId" | Out-File -LiteralPath $Log -Append -Encoding UTF8

$out = & pnputil.exe /restart-device "$InstanceId" 2>&1 | Out-String
$out | Out-File -LiteralPath $Log -Append -Encoding UTF8
"pnputil exit=$LASTEXITCODE" | Out-File -LiteralPath $Log -Append -Encoding UTF8

Start-Sleep -Seconds 2
$dev = Get-PnpDevice -InstanceId $InstanceId -ErrorAction SilentlyContinue
if ($dev) {
    "status=$($dev.Status)" | Out-File -LiteralPath $Log -Append -Encoding UTF8
} else {
    "status=<device not found>" | Out-File -LiteralPath $Log -Append -Encoding UTF8
}
"done   $(Get-Date -Format o)" | Out-File -LiteralPath $Log -Append -Encoding UTF8
