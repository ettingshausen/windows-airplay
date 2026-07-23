# test_fp.ps1 - Test FairPlay handshake
$host_addr = "192.168.25.54"
$port = 7000

try {
    $tcp = New-Object System.Net.Sockets.TcpClient($host_addr, $port)
    $stream = $tcp.GetStream()

    # Step 1: OPTIONS
    $req1 = "OPTIONS rtsp://$host_addr`:$port RTSP/1.0`r`nCSeq: 1`r`nUser-Agent: MediaControl/1.0`r`n`r`n"
    $bytes = [System.Text.Encoding]::ASCII.GetBytes($req1)
    $stream.Write($bytes, 0, $bytes.Length)
    $stream.Flush()
    Start-Sleep -Milliseconds 200
    $buf = New-Object byte[] 4096
    $n = $stream.Read($buf, 0, 4096)
    Write-Host "=== OPTIONS ==="
    Write-Host ([System.Text.Encoding]::ASCII.GetString($buf, 0, $n))

    # Step 2: FairPlay Phase 1 (fp-setup, 16 bytes)
    # FPLY header (8 bytes) + 8 bytes padding = 16 bytes
    # Version 3, Phase 1, Mode 0
    $fpReq1 = [byte[]]@(0x46,0x50,0x4c,0x59, 0x03,0x01,0x01,0x00, 0x00,0x00,0x00,0x10, 0x00,0x00,0x00,0x00)
    $header = "POST /fp-setup RTSP/1.0`r`nCSeq: 2`r`nContent-Length: $($fpReq1.Length)`r`nContent-Type: application/octet-stream`r`n`r`n"
    $headerBytes = [System.Text.Encoding]::ASCII.GetBytes($header)
    $stream.Write($headerBytes, 0, $headerBytes.Length)
    $stream.Write($fpReq1, 0, $fpReq1.Length)
    $stream.Flush()
    Start-Sleep -Milliseconds 300
    $n = $stream.Read($buf, 0, 4096)
    $resp = [System.Text.Encoding]::ASCII.GetString($buf, 0, [Math]::Min($n, 500))
    Write-Host "=== fp-setup Phase 1 ==="
    Write-Host $resp
    # Show binary response size
    $contentStart = $resp.IndexOf("`r`n`r`n")
    if ($contentStart -ge 0) {
        $bodyLen = $n - ($contentStart + 4)
        Write-Host "Binary body: $bodyLen bytes"
    }

    $tcp.Close()
    Write-Host "=== FairPlay test complete ==="
} catch {
    Write-Host "ERROR: $_"
}
