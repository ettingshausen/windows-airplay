# test_raw.ps1 - Test raw TCP connection handling
$host_addr = "192.168.25.54"
$port = 7000

try {
    $tcp = New-Object System.Net.Sockets.TcpClient($host_addr, $port)
    $tcp.NoDelay = $true
    $tcp.ReceiveBufferSize = 65536
    $tcp.SendBufferSize = 65536
    $stream = $tcp.GetStream()
    $stream.ReadTimeout = 10000
    $buf = New-Object byte[] 8192

    # Send OPTIONS with explicit bytes
    $req = "OPTIONS rtsp://192.168.25.54:7000 RTSP/1.0`r`nCSeq: 1`r`nUser-Agent: AirPlay/1.0`r`nApple-Purpose: event`r`n`r`n"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req)
    Write-Host "Writing $($b.Length) bytes..."
    $stream.Write($b, 0, $b.Length)
    Write-Host "Write OK"

    # Read response
    $totalRead = 0
    do {
        Start-Sleep -Milliseconds 100
        $n = $stream.Read($buf, $totalRead, $buf.Length - $totalRead)
        $totalRead += $n
        Write-Host "Read $n bytes (total: $totalRead)"
    } while ($stream.DataAvailable)

    Write-Host "=== Full Response ==="
    Write-Host ([System.Text.Encoding]::ASCII.GetString($buf, 0, $totalRead))

    # Now try to send another request immediately
    Write-Host "`nSending second request immediately..."
    $req2 = "GET /server-info RTSP/1.0`r`nCSeq: 2`r`nUser-Agent: AirPlay/1.0`r`n`r`n"
    $b2 = [System.Text.Encoding]::ASCII.GetBytes($req2)
    try {
        $stream.Write($b2, 0, $b2.Length)
        Write-Host "Write 2 OK"
        Start-Sleep -Milliseconds 500

        $n = $stream.Read($buf, 0, $buf.Length)
        Write-Host "Read 2: $n bytes"
        Write-Host ([System.Text.Encoding]::ASCII.GetString($buf, 0, $n))
        Write-Host "`n=== KEEPALIVE WORKS ==="
    } catch {
        Write-Host "Second request failed: $_"
        # Check connection state
        Write-Host "Connected: $($tcp.Connected)"
        Write-Host "Available: $($tcp.Available)"
    }

    $tcp.Close()
} catch {
    Write-Host "ERROR: $_"
}
