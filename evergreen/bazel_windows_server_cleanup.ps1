param(
    [Parameter(Mandatory = $true)][int] $ServerPid,
    [Parameter(Mandatory = $true)][long] $ServerStartTime
)

$ErrorActionPreference = 'Stop'
$server = Get-Process -Id $ServerPid
try {
    # Keep the handle open through taskkill and the wait. Windows cannot reuse
    # the PID while the process object is still referenced by this handle.
    $null = $server.Handle
    # Bazel records the Win32 creation FILETIME in server/server.starttime.
    if ($server.StartTime.ToFileTimeUtc() -ne $ServerStartTime -or $server.ProcessName -ne 'java') {
        throw "PID $ServerPid is not the recorded Bazel server."
    }

    Write-Host "Stopping Windows Bazel server $ServerPid and its child processes."
    & "$env:SystemRoot\System32\taskkill.exe" /F /T /PID $ServerPid /FI 'IMAGENAME eq java.exe'
    if ($LASTEXITCODE -ne 0 -or -not $server.WaitForExit(5000)) {
        throw "Could not confirm Windows Bazel server $ServerPid stopped."
    }
} finally {
    $server.Dispose()
}
