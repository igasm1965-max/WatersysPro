$ErrorActionPreference = "Continue"
$raw = cmd /c "eas build:view e5774fb5-68cd-4e08-9856-7fec8c335bbf --json 2>nul" | Out-String
$jsonStart = $raw.IndexOf("{")
$json = $raw.Substring($jsonStart) | ConvertFrom-Json
$url = $json.logFiles[0]
Write-Host "URL: $($url.Substring(0, [Math]::Min(80, $url.Length)))..."
$tmp = Join-Path $env:TEMP "eas_build_68.bin"
Invoke-WebRequest -Uri $url -OutFile $tmp -UseBasicParsing
Write-Host "Size: $((Get-Item $tmp).Length)"
$bytes = [IO.File]::ReadAllBytes($tmp)
Write-Host ("Magic: " + (($bytes[0..3] | ForEach-Object { $_.ToString("X2") }) -join " "))
$textPath = Join-Path $env:TEMP "eas_build_68.txt"
if ($bytes[0] -eq 0x1F -and $bytes[1] -eq 0x8B) {
    $inStream = [IO.File]::OpenRead($tmp)
    $gz = New-Object IO.Compression.GZipStream($inStream, [IO.Compression.CompressionMode]::Decompress)
    $outStream = [IO.File]::Create($textPath)
    $gz.CopyTo($outStream)
    $gz.Dispose(); $outStream.Dispose(); $inStream.Dispose()
} else {
    [IO.File]::WriteAllBytes($textPath, $bytes)
}
Write-Host "===== TAIL ====="
Get-Content $textPath -Tail 6
