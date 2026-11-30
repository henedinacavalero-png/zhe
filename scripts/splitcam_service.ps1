# Stop/start the SplitCam helper service for A/B testing (needs admin).
# The service keeps a virtual-camera pipeline alive and appears to batch the
# shared physical camera's frames; stopping it tells us whether it is behind
# the 15-frames-per-500ms delivery pattern.
param(
    [ValidateSet('stop', 'start', 'status')]
    [string]$Action = 'status',
    [string]$Log = 'C:\beauty_vcam_v1\logs\splitcam_service.log'
)

$svc = 'VCamSplitCamRename'
"action=$Action  $(Get-Date -Format o)" | Out-File -LiteralPath $Log -Encoding UTF8

$before = Get-Service -Name $svc -ErrorAction SilentlyContinue
"before: " + $(if ($before) { $before.Status } else { '<not found>' }) |
    Out-File -LiteralPath $Log -Append -Encoding UTF8

if ($Action -ne 'status') {
    try {
        if ($Action -eq 'stop') {
            Stop-Service -Name $svc -Force -ErrorAction Stop
        } else {
            Start-Service -Name $svc -ErrorAction Stop
        }
        "cmd: ok" | Out-File -LiteralPath $Log -Append -Encoding UTF8
    } catch {
        "cmd: FAILED " + $_.Exception.Message | Out-File -LiteralPath $Log -Append -Encoding UTF8
    }
}

Start-Sleep -Seconds 2
$after = Get-Service -Name $svc -ErrorAction SilentlyContinue
"after:  " + $(if ($after) { $after.Status } else { '<not found>' }) |
    Out-File -LiteralPath $Log -Append -Encoding UTF8

$proc = Get-Process -Name VCamSplitCamRename -ErrorAction SilentlyContinue
"process: " + $(if ($proc) { 'running' } else { 'not running' }) |
    Out-File -LiteralPath $Log -Append -Encoding UTF8
