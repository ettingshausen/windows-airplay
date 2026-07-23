# test_complete.ps1 - Test complete AirPlay handshake
$host_addr = "192.168.25.54"
$port = 7000

try {
    $tcp = New-Object System.Net.Sockets.TcpClient($host_addr, $port)
    $tcp.NoDelay = $true
    $stream = $tcp.GetStream()
    $stream.ReadTimeout = 5000
    $buf = New-Object byte[] 16384

    function SendRequest($req, $body, $label) {
        $b = [System.Text.Encoding]::ASCII.GetBytes($req)
        $stream.Write($b, 0, $b.Length)
        if ($body -and $body.Length -gt 0) {
            $stream.Write($body, 0, $body.Length)
        }
        Start-Sleep -Milliseconds 300
        $n = $stream.Read($buf, 0, $buf.Length)
        Write-Host "=== $label ($n bytes) ==="
        # Print headers
        $respStr = [System.Text.Encoding]::ASCII.GetString($buf, 0, $n)
        $headerEnd = $respStr.IndexOf("`r`n`r`n")
        if ($headerEnd -ge 0) {
            Write-Host $respStr.Substring(0, [Math]::Min($headerEnd + 4, 500))
            $bodyLen = $n - $headerEnd - 4
            if ($bodyLen -gt 0) { Write-Host "Body: $bodyLen bytes" }
        } else {
            Write-Host $respStr.Substring(0, [Math]::Min($n, 500))
        }
        return $n
    }

    # Step 1: OPTIONS
    SendRequest "OPTIONS rtsp://$host_addr`:$port RTSP/1.0`r`nCSeq: 1`r`n`r`n" $null "OPTIONS"

    # Step 2: GET /server-info
    SendRequest "GET /server-info RTSP/1.0`r`nCSeq: 2`r`n`r`n" $null "GET /server-info"

    # Step 3: FairPlay Phase 1 (fp-setup, 16 bytes body)
    $fpBody = [byte[]]@(0x46,0x50,0x4c,0x59, 0x03,0x01,0x01,0x00, 0x00,0x00,0x00,0x10, 0x00,0x00,0x00,0x00)
    SendRequest "POST /fp-setup RTSP/1.0`r`nCSeq: 3`r`nContent-Length: $($fpBody.Length)`r`nContent-Type: application/octet-stream`r`n`r`n" $fpBody "FP-SETUP Phase 1"

    # Step 4: FairPlay Phase 3 (fp-setup, 164 bytes body)
    $fpBody3 = New-Object byte[] 164
    $fpBody3[0] = 0x46; $fpBody3[1] = 0x50; $fpBody3[2] = 0x4c; $fpBody3[3] = 0x59  # FPLY
    $fpBody3[4] = 0x03; $fpBody3[7] = 0x03  # version 3, phase 3
    # Fill rest with dummy data
    for ($i = 12; $i -lt 164; $i++) { $fpBody3[$i] = [byte]($i % 256) }
    SendRequest "POST /fp-setup RTSP/1.0`r`nCSeq: 4`r`nContent-Length: 164`r`nContent-Type: application/octet-stream`r`n`r`n" $fpBody3 "FP-SETUP Phase 3"

    Write-Host "`n=== ALL HANDSHAKE STEPS COMPLETE ==="
    $tcp.Close()
} catch {
    Write-Host "ERROR: $_"
}
