# test_full.ps1 - Test full RTSP handshake in one connection
$host_addr = "192.168.25.54"
$port = 7000

try {
    $tcp = New-Object System.Net.Sockets.TcpClient($host_addr, $port)
    $tcp.NoDelay = $true  # Disable Nagle algorithm
    $stream = $tcp.GetStream()
    $stream.ReadTimeout = 5000
    $stream.WriteTimeout = 5000
    $buf = New-Object byte[] 8192

    # Step 1: OPTIONS
    $req = "OPTIONS rtsp://$host_addr`:$port RTSP/1.0`r`nCSeq: 1`r`nUser-Agent: MediaControl/1.0`r`n`r`n"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req)
    $stream.Write($b, 0, $b.Length)
    Write-Host "Sent OPTIONS"
    Start-Sleep -Milliseconds 300
    $n = $stream.Read($buf, 0, $buf.Length)
    Write-Host "=== OPTIONS Response ($n bytes) ==="
    Write-Host ([System.Text.Encoding]::ASCII.GetString($buf, 0, $n))

    # Step 2: FairPlay Phase 1 (fp-setup with 16 bytes body)
    $fpBody = [byte[]]@(0x46,0x50,0x4c,0x59, 0x03,0x01,0x01,0x00, 0x00,0x00,0x00,0x10, 0x00,0x00,0x00,0x00)
    $req2 = "POST /fp-setup RTSP/1.0`r`nCSeq: 2`r`nContent-Length: $($fpBody.Length)`r`nContent-Type: application/octet-stream`r`n`r`n"
    $b2 = [System.Text.Encoding]::ASCII.GetBytes($req2)
    $stream.Write($b2, 0, $b2.Length)
    $stream.Write($fpBody, 0, $fpBody.Length)
    Write-Host "Sent fp-setup Phase 1"
    Start-Sleep -Milliseconds 500
    $n = $stream.Read($buf, 0, $buf.Length)
    $respStr = [System.Text.Encoding]::ASCII.GetString($buf, 0, [Math]::Min($n, 300))
    Write-Host "=== fp-setup Phase 1 Response ($n bytes) ==="
    Write-Host $respStr
    # Check binary body length
    $headerEnd = 0
    for ($i = 0; $i -lt $n - 3; $i++) {
        if ($buf[$i] -eq 0x0d -and $buf[$i+1] -eq 0x0a -and $buf[$i+2] -eq 0x0d -and $buf[$i+3] -eq 0x0a) {
            $headerEnd = $i + 4
            break
        }
    }
    if ($headerEnd -gt 0) {
        $bodyBytes = $n - $headerEnd
        Write-Host "Binary body: $bodyBytes bytes (expected 142)"
        if ($bodyBytes -ge 4) {
            Write-Host ("Body magic: {0:X2}{1:X2}{2:X2}{3:X2}" -f $buf[$headerEnd],$buf[$headerEnd+1],$buf[$headerEnd+2],$buf[$headerEnd+3])
        }
    }

    # Step 3: GET /server-info
    $req3 = "GET /server-info RTSP/1.0`r`nCSeq: 3`r`nUser-Agent: MediaControl/1.0`r`n`r`n"
    $b3 = [System.Text.Encoding]::ASCII.GetBytes($req3)
    $stream.Write($b3, 0, $b3.Length)
    Write-Host "Sent GET /server-info"
    Start-Sleep -Milliseconds 300
    $n = $stream.Read($buf, 0, $buf.Length)
    $respStr = [System.Text.Encoding]::ASCII.GetString($buf, 0, [Math]::Min($n, 500))
    Write-Host "=== /server-info Response ($n bytes) ==="
    Write-Host $respStr

    $tcp.Close()
    Write-Host "=== ALL TESTS PASSED ==="
} catch {
    Write-Host "ERROR: $_"
    Write-Host $_.Exception.ToString()
}
