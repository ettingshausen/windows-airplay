# test_keepalive.ps1 - Test if server handles multiple requests
$host_addr = "192.168.25.54"
$port = 7000

try {
    $tcp = New-Object System.Net.Sockets.TcpClient($host_addr, $port)
    $tcp.NoDelay = $true
    $stream = $tcp.GetStream()
    $stream.ReadTimeout = 5000
    $buf = New-Object byte[] 4096

    # First OPTIONS
    $req1 = "OPTIONS rtsp://$host_addr`:$port RTSP/1.0`r`nCSeq: 1`r`n`r`n"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req1)
    $stream.Write($b, 0, $b.Length)
    Start-Sleep -Milliseconds 200
    $n = $stream.Read($buf, 0, $buf.Length)
    Write-Host "Response 1: $n bytes"

    # Second OPTIONS (same request, different CSeq)
    Write-Host "Sending second request..."
    $req2 = "OPTIONS rtsp://$host_addr`:$port RTSP/1.0`r`nCSeq: 2`r`n`r`n"
    $b2 = [System.Text.Encoding]::ASCII.GetBytes($req2)
    try {
        $stream.Write($b2, 0, $b2.Length)
        Write-Host "Second request sent OK"
        Start-Sleep -Milliseconds 500
        $n = $stream.Read($buf, 0, $buf.Length)
        Write-Host "Response 2: $n bytes"
    } catch {
        Write-Host "Second request FAILED: $_"
    }

    $tcp.Close()
} catch {
    Write-Host "ERROR: $_"
}
