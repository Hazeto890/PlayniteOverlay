# Request arrives as JSON on stdin; reply is one JSON line on stdout.
$ErrorActionPreference = 'Stop'
$req = [Console]::In.ReadToEnd() | ConvertFrom-Json
$status = ''
try {
    $proc = Get-Process LosslessScaling -ErrorAction SilentlyContinue

    # Exe location: path.txt, then the running process, then the default Steam folder.
    $exe = "${env:ProgramFiles(x86)}\Steam\steamapps\common\Lossless Scaling\LosslessScaling.exe"
    if ($proc -and $proc[0].Path) { $exe = $proc[0].Path; Set-Content "$PSScriptRoot\last.txt" $exe }
    elseif (Test-Path "$PSScriptRoot\last.txt") { $exe = Get-Content "$PSScriptRoot\last.txt" -TotalCount 1 }
    if (Test-Path "$PSScriptRoot\path.txt") { $exe = Get-Content "$PSScriptRoot\path.txt" -TotalCount 1 }

    $stop = ($req.id -eq 'restart') -or ($req.id -eq 'enabled' -and -not $req.value)
    $start = ($req.id -eq 'restart') -or ($req.id -eq 'enabled' -and $req.value)
    $scale = $req.id -eq 'scale'
    if ($scale -and -not $proc) { $start = $true }
    if ($stop -and $proc) { $proc | Stop-Process -Force; $proc | Wait-Process -Timeout 3 }
    if ($start) {
        # ShellExecute, so the app does not hold the overlay's pipe open.
        Start-Process $exe -WorkingDirectory (Split-Path $exe) -WindowStyle Minimized
        # Give it time to register its hotkey before we press it.
        Start-Sleep -Milliseconds $(if ($scale) { 2500 } else { 500 })
    }
    $running = [bool](Get-Process LosslessScaling -ErrorAction SilentlyContinue)
    $status = if ($running) { 'running' } else { 'stopped' }
}
catch {
    $running = [bool](Get-Process LosslessScaling -ErrorAction SilentlyContinue)
    $status = 'failed (check path.txt)'
}
$reply = @{ enabled = $running; status = $status }
if ($req.id -eq 'scale' -and $running) {
    # hotkey.txt overrides the Lossless Scaling default.
    $reply.sendKeys = 'ctrl+alt+s'
    if (Test-Path "$PSScriptRoot\hotkey.txt") { $reply.sendKeys = "$(Get-Content "$PSScriptRoot\hotkey.txt" -TotalCount 1)" }
}
$reply | ConvertTo-Json -Compress
