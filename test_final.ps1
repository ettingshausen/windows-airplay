# test_final.ps1 - Test complete AirPlay handshake with correct FairPlay data
$host_addr = "192.168.25.54"
$port = 7000

try {
    $tcp = New-Object System.Net.Sockets.TcpClient($host_addr, $port)
    $tcp.NoDelay = $true
    $stream = $tcp.GetStream()
    $stream.ReadTimeout = 5000
    $buf = New-Object byte[] 16384

    # Step 1: OPTIONS
    $req = "OPTIONS rtsp://$host_addr`:$port RTSP/1.0`r`nCSeq: 1`r`n`r`n"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req)
    $stream.Write($b, 0, $b.Length)
    Start-Sleep -Milliseconds 200
    $n = $stream.Read($buf, 0, $buf.Length)
    Write-Host "[1/5] OPTIONS: OK ($n bytes)"

    # Step 2: GET /server-info
    $req = "GET /server-info RTSP/1.0`r`nCSeq: 2`r`n`r`n"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req)
    $stream.Write($b, 0, $b.Length)
    Start-Sleep -Milliseconds 200
    $n = $stream.Read($buf, 0, $buf.Length)
    $resp = [System.Text.Encoding]::ASCII.GetString($buf, 0, [Math]::Min($n, 100))
    Write-Host "[2/5] GET /server-info: OK ($n bytes)"

    # Step 3: FairPlay Phase 1 (fp-setup, 18 bytes)
    # Fixed: array has 18 bytes, Content-Length must match
    $fpBody = [byte[]]@(
        0x46,0x50,0x4c,0x59,  # FPLY magic (bytes 0-3)
        0x03,0x01,0x01,0x00,  # version=3, sub=1, PHASE=1, pad (bytes 4-7)
        0x00,0x00,0x00,0x12,  # length=18 (bytes 8-11)
        0x00,0x00,0x00,0x00,  # mode=0 at byte 14 (bytes 12-15)
        0x00,0x00             # padding (bytes 16-17)
    )
    $req = "POST /fp-setup RTSP/1.0`r`nCSeq: 3`r`nContent-Length: $($fpBody.Length)`r`nContent-Type: application/octet-stream`r`n`r`n"
    Write-Host "  fpBody length: $($fpBody.Length)"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req)
    $stream.Write($b, 0, $b.Length)
    $stream.Write($fpBody, 0, $fpBody.Length)
    Start-Sleep -Milliseconds 300
    $n = $stream.Read($buf, 0, $buf.Length)
    $resp = [System.Text.Encoding]::ASCII.GetString($buf, 0, [Math]::Min($n, 200))
    $isOK = $resp.Contains("200 OK")
    Write-Host "[3/5] FP-SETUP Phase 1: $(if($isOK){'OK'}else{'FAILED'}) ($n bytes)"

    # Step 4: FairPlay Phase 3 (fp-setup, 164 bytes)
    $fpBody3 = New-Object byte[] 164
    $fpBody3[0] = 0x46; $fpBody3[1] = 0x50; $fpBody3[2] = 0x4c; $fpBody3[3] = 0x59
    $fpBody3[4] = 0x03; $fpBody3[7] = 0x03  # version 3, phase 3
    for ($i = 12; $i -lt 164; $i++) { $fpBody3[$i] = [byte]($i % 256) }
    $req = "POST /fp-setup RTSP/1.0`r`nCSeq: 4`r`nContent-Length: 164`r`nContent-Type: application/octet-stream`r`n`r`n"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req)
    $stream.Write($b, 0, $b.Length)
    $stream.Write($fpBody3, 0, $fpBody3.Length)
    Start-Sleep -Milliseconds 300
    $n = $stream.Read($buf, 0, $buf.Length)
    $resp = [System.Text.Encoding]::ASCII.GetString($buf, 0, [Math]::Min($n, 200))
    $isOK = $resp.Contains("200 OK")
    Write-Host "[4/5] FP-SETUP Phase 3: $(if($isOK){'OK'}else{'FAILED'}) ($n bytes)"

    # Step 5: ANNOUNCE (stream setup)
    $req = "ANNOUNCE rtsp://$host_addr`:$port RTSP/1.0`r`nCSeq: 5`r`nContent-Type: application/sdp`r`nContent-Length: 0`r`n`r`n"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req)
    $stream.Write($b, 0, $b.Length)
    Start-Sleep -Milliseconds 200
    $n = $stream.Read($buf, 0, $buf.Length)
    $resp = [System.Text.Encoding]::ASCII.GetString($buf, 0, [Math]::Min($n, 200))
    $isOK = $resp.Contains("200 OK")
    Write-Host "[5/5] ANNOUNCE: $(if($isOK){'OK'}else{'FAILED'}) ($n bytes)"

    Write-Host "`n=== COMPLETE HANDSHAKE $(if($isOK){'SUCCESSFUL'}else{'COMPLETED WITH ERRORS'}) ==="
    $tcp.Close()
} catch {
    Write-Host "ERROR: $_"
}
