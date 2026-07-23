# test_all.ps1 - Test COMPLETE AirPlay handshake
$host_addr = "192.168.25.54"
$port = 7000
$pass = 0; $fail = 0

try {
    $tcp = New-Object System.Net.Sockets.TcpClient($host_addr, $port)
    $tcp.NoDelay = $true
    $stream = $tcp.GetStream()
    $stream.ReadTimeout = 5000
    $buf = New-Object byte[] 16384

    # Step 1: OPTIONS
    $req = "OPTIONS rtsp://$host_addr`:$port RTSP/1.0`r`nCSeq: 1`r`n`r`n"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req)
    $stream.Write($b, 0, $b.Length); Start-Sleep -Milliseconds 200
    $n = $stream.Read($buf, 0, $buf.Length)
    $ok = ([System.Text.Encoding]::ASCII.GetString($buf, 0, $n)).Contains("200 OK")
    Write-Host "[1/5] OPTIONS: $(if($ok){'PASS'}else{'FAIL'}) ($n bytes)"; if($ok){$pass++}else{$fail++}

    # Step 2: GET /server-info
    $req = "GET /server-info RTSP/1.0`r`nCSeq: 2`r`n`r`n"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req)
    $stream.Write($b, 0, $b.Length); Start-Sleep -Milliseconds 200
    $n = $stream.Read($buf, 0, $buf.Length)
    $ok = ([System.Text.Encoding]::ASCII.GetString($buf, 0, $n)).Contains("200 OK")
    Write-Host "[2/5] GET /server-info: $(if($ok){'PASS'}else{'FAIL'}) ($n bytes)"; if($ok){$pass++}else{$fail++}

    # Step 3: FairPlay Phase 1
    $fpBody = [byte[]]@(0x46,0x50,0x4c,0x59, 0x03,0x01,0x00,0x01, 0x00,0x00,0x00,0x10, 0x00,0x00,0x00,0x00)
    $req = "POST /fp-setup RTSP/1.0`r`nCSeq: 3`r`nContent-Length: $($fpBody.Length)`r`nContent-Type: application/octet-stream`r`n`r`n"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req)
    $stream.Write($b, 0, $b.Length); $stream.Write($fpBody, 0, $fpBody.Length)
    Start-Sleep -Milliseconds 300; $n = $stream.Read($buf, 0, $buf.Length)
    $resp = [System.Text.Encoding]::ASCII.GetString($buf, 0, [Math]::Min($n, 200))
    $ok = $resp.Contains("200 OK")
    Write-Host "[3/5] FP-SETUP Phase 1: $(if($ok){'PASS'}else{'FAIL'}) ($n bytes, body=$($n - $resp.IndexOf("`r`n`r`n") - 4) expected 142)"; if($ok){$pass++}else{$fail++}

    # Step 4: FairPlay Phase 3
    $fpBody3 = New-Object byte[] 164
    $fpBody3[0]=0x46; $fpBody3[1]=0x50; $fpBody3[2]=0x4c; $fpBody3[3]=0x59
    $fpBody3[4]=0x03; $fpBody3[7]=0x03
    for ($i=12; $i -lt 164; $i++) { $fpBody3[$i] = [byte]($i % 256) }
    $req = "POST /fp-setup RTSP/1.0`r`nCSeq: 4`r`nContent-Length: 164`r`nContent-Type: application/octet-stream`r`n`r`n"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req)
    $stream.Write($b, 0, $b.Length); $stream.Write($fpBody3, 0, $fpBody3.Length)
    Start-Sleep -Milliseconds 300; $n = $stream.Read($buf, 0, $buf.Length)
    $resp = [System.Text.Encoding]::ASCII.GetString($buf, 0, [Math]::Min($n, 200))
    $ok = $resp.Contains("200 OK")
    Write-Host "[4/5] FP-SETUP Phase 3: $(if($ok){'PASS'}else{'FAIL'}) ($n bytes)"; if($ok){$pass++}else{$fail++}

    # Step 5: ANNOUNCE
    $req = "ANNOUNCE rtsp://$host_addr`:$port RTSP/1.0`r`nCSeq: 5`r`nContent-Type: application/sdp`r`nContent-Length: 0`r`n`r`n"
    $b = [System.Text.Encoding]::ASCII.GetBytes($req)
    $stream.Write($b, 0, $b.Length); Start-Sleep -Milliseconds 200
    $n = $stream.Read($buf, 0, $buf.Length)
    $ok = ([System.Text.Encoding]::ASCII.GetString($buf, 0, $n)).Contains("200 OK")
    Write-Host "[5/5] ANNOUNCE: $(if($ok){'PASS'}else{'FAIL'}) ($n bytes)"; if($ok){$pass++}else{$fail++}

    $tcp.Close()
    Write-Host "`n=== RESULT: $pass PASSED, $fail FAILED ==="
} catch {
    Write-Host "ERROR: $_"
}
