# test_rtsp.ps1 - Test WinAirplay RTSP server
$host_addr = "192.168.25.54"
$port = 7000

function SendRTSP($method, $uri, $cseq, $extraHeaders = @()) {
    try {
        $tcp = New-Object System.Net.Sockets.TcpClient($host_addr, $port)
        $stream = $tcp.GetStream()
        $request = "$method $uri RTSP/1.0`r`nCSeq: $cseq`r`nUser-Agent: MediaControl/1.0`r`n"
        foreach ($h in $extraHeaders) { $request += "$h`r`n" }
        $request += "`r`n"

        $bytes = [System.Text.Encoding]::ASCII.GetBytes($request)
        $stream.Write($bytes, 0, $bytes.Length)
        $stream.Flush()

        Start-Sleep -Milliseconds 300
        $stream.ReadTimeout = 3000
        $buf = New-Object byte[] 8192
        $n = $stream.Read($buf, 0, 8192)
        $response = [System.Text.Encoding]::ASCII.GetString($buf, 0, $n)
        Write-Host "=== $method $uri ==="
        Write-Host $response
        $tcp.Close()
    } catch {
        Write-Host "=== $method $uri === ERROR: $_"
    }
}

SendRTSP "OPTIONS" "rtsp://$host_addr`:$port" 1
SendRTSP "GET" "/server-info" 2
