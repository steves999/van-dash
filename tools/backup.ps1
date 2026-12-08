# Full 16 MB flash backup in 1 MB chunks with retries, then joined into one file.
# Usage: powershell -File tools\backup.ps1 -Port COM12 -Out backup\x3-full.bin
param(
  [Parameter(Mandatory)] [string]$Port,
  [Parameter(Mandatory)] [string]$Out,
  [int]$ChunkMB = 1,
  [int]$Retries = 5,
  [switch]$NoStub   # use the ROM loader; slower, but works where the stub fails
)
$ErrorActionPreference = 'Stop'
$total = 16MB
$chunk = $ChunkMB * 1MB
$dir = Join-Path (Split-Path -Parent $Out) 'chunks'
New-Item -ItemType Directory -Force $dir | Out-Null

for ($off = 0; $off -lt $total; $off += $chunk) {
  $f = Join-Path $dir ('{0:x8}.bin' -f $off)
  if ((Test-Path $f) -and (Get-Item $f).Length -eq $chunk) { Write-Host ('skip   0x{0:x8} (done)' -f $off); continue }
  $ok = $false
  for ($i = 1; $i -le $Retries -and -not $ok; $i++) {
    Write-Host ('read   0x{0:x8}  attempt {1}' -f $off, $i)
    $a = @('-m','esptool','--chip','esp32c3','--port',$Port,'--baud','921600')
    if ($NoStub) { $a += '--no-stub' }
    $p = Start-Process -FilePath python -NoNewWindow -Wait -PassThru -ArgumentList ($a + @(
      'read-flash',('0x{0:x}' -f $off),('0x{0:x}' -f $chunk),$f))
    $ok = ($p.ExitCode -eq 0) -and (Test-Path $f) -and ((Get-Item $f).Length -eq $chunk)
    if (-not $ok) { Start-Sleep -Seconds 2 }
  }
  if (-not $ok) { throw ('chunk 0x{0:x8} failed after {1} attempts' -f $off, $Retries) }
}

$fs = [IO.File]::Create((Resolve-Path -LiteralPath (Split-Path -Parent $Out)).Path + '\' + (Split-Path -Leaf $Out))
try {
  for ($off = 0; $off -lt $total; $off += $chunk) {
    $b = [IO.File]::ReadAllBytes((Join-Path $dir ('{0:x8}.bin' -f $off)))
    $fs.Write($b, 0, $b.Length)
  }
} finally { $fs.Close() }
$len = (Get-Item $Out).Length
if ($len -ne $total) { throw "joined file is $len bytes, expected $total" }
Write-Host "OK: $Out ($len bytes)"
