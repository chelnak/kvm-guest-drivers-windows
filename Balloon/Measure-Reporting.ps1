param(
    [Parameter(Mandatory)][string]$Session,
    [Parameter(Mandatory)][int]$SailorPid,
    [string]$Sandcastle = 'C:\Program Files\Docker\Sandcastle\Host\sandcastle.exe',
    [int[]]$Orders = @(-1,9,0,4),
    [int]$Seconds = 60
)

$ErrorActionPreference = 'Stop'
function Invoke-GuestCommand([string]$Code) {
    & $Sandcastle exec $Session -- powershell.exe -NoProfile -Command ('$ErrorActionPreference="Stop"; ' + $Code)
    if ($LASTEXITCODE) { throw "Sandcastle exec failed ($LASTEXITCODE)" }
}

function Set-ReportOrder([int]$Order) {
    $command = @'
$key = 'HKLM:\SYSTEM\CurrentControlSet\Services\BALLOON\Parameters'
if (!(Test-Path $key)) { New-Item $key | Out-Null }
Set-ItemProperty $key PageReportingEnabled -Type DWord -Value ([int]($order -ge 0))
if ($order -ge 0) {
    Remove-ItemProperty $key LastCompletedPages -ErrorAction SilentlyContinue
    Set-ItemProperty $key PageReportingOrder -Type DWord -Value $order
}
$d = @(Get-CimInstance Win32_PnPEntity -Filter "Service='BALLOON'")
if ($d.Count -ne 1) { throw "Expected one balloon device" }
pnputil /restart-device $d[0].DeviceID | Out-Null
if ($LASTEXITCODE -or !(sc.exe query BALLOON | Select-String 'RUNNING')) { throw "Device restart failed" }
(Get-ItemProperty $key).LastCompletedPages
'@
    Invoke-GuestCommand ('$order=' + $Order + '; ' + $command)
}

function Get-ReleasedBytes {
    $runtime = Join-Path $HOME ".sandcastle/sessions/$Session/runtime"
    $runner = Get-Content "$runtime/runner.json" -Raw | ConvertFrom-Json
    if ($runner.identity.pid -ne $SailorPid) { throw 'Session PID mismatch' }
    $socket = [Net.Sockets.Socket]::new('Unix', 'Stream', 'Unspecified')
    try {
        $socket.ReceiveTimeout = 5000
        $socket.Connect([Net.Sockets.UnixDomainSocketEndPoint]::new("$runtime/control.sock"))
        $stream = [Net.Sockets.NetworkStream]::new($socket)
        $request = "GET /v1/metrics HTTP/1.1`r`nHost: localhost`r`nConnection: close`r`n`r`n"
        $stream.Write([Text.Encoding]::ASCII.GetBytes($request))
        $reader = [IO.StreamReader]::new($stream)
        $response = $reader.ReadToEnd()
        if ($response -notmatch '(?m)^sailor_balloon_released_bytes_total (\d+)') {
            throw 'No balloon release counter'
        }
        return [long]$Matches[1]
    } finally {
        if ($reader) { $reader.Dispose() }
        $socket.Dispose()
    }
}

function Measure-Memory {
    $p = Get-Process -Id $SailorPid
    if ($p.ProcessName -ne 'sailor') { throw 'Unexpected process' }
    $ws = (Get-CimInstance Win32_PerfRawData_PerfProc_Process -Filter "IDProcess=$SailorPid").WorkingSetPrivate
    if (!$ws) { throw 'Private working set unavailable' }
    'private WS {0:N1} MiB, commit {1:N1} MiB' -f ($ws/1MB), ($p.PrivateMemorySize64/1MB)
}

Get-ReleasedBytes | Out-Null
Set-ReportOrder -1 | Out-Null
foreach ($order in $Orders) {
    if ($order -lt -1 -or $order -gt 10) { throw 'Invalid order' }
    Invoke-GuestCommand '$a=New-Object byte[] (1024MB); for($i=0;$i -lt $a.Length;$i+=4096){$a[$i]=123}; [GC]::KeepAlive($a)'
    "Order $order after release: $(Measure-Memory)"
    try {
        $start = Get-ReleasedBytes
        Set-ReportOrder $order | Out-Null
        Start-Sleep -Seconds $Seconds
        "Order $order after $Seconds seconds: $(Measure-Memory)"
        "Gross Sailor release: {0:N2} MiB" -f (((Get-ReleasedBytes) - $start)/1MB)
    } finally {
        $pages = Set-ReportOrder -1
        if ($order -ge 0 -and $null -eq $pages) { throw 'Missing completion counter' }
        if ($order -ge 0) { "Acknowledged 4 KiB pages (may repeat): $pages" }
    }
}
