# 크래시 덤프 확인: 서버를 --crash-test 로 띄워 일부러 죽게 하고, 덤프 파일과 로그가 남는지 본다.
# 덤프는 실행 파일 옆(package 폴더)에 생기므로 확인한 뒤 지운다 (배포 zip 에 들어가지 않게).
param([string]$ServerDir = 'server', [int]$Port = 47930)
$dir = Resolve-Path "package/BOBY-windows-x64/$ServerDir"
Get-ChildItem $dir -Filter 'crash_*.dmp' -ErrorAction SilentlyContinue | Remove-Item -Force
$log = "crash-test-$ServerDir.log"
$srv = Start-Process -FilePath "$dir/TCPServer.exe" -ArgumentList "$Port --crash-test 2" -WorkingDirectory $dir -PassThru `
       -RedirectStandardOutput $log -RedirectStandardError "crash-test-$ServerDir-err.log"
$exited = $srv.WaitForExit(30000)
if (-not $exited) { Stop-Process -Id $srv.Id -Force }
$dump = Get-ChildItem $dir -Filter 'crash_*.dmp' -ErrorAction SilentlyContinue | Select-Object -First 1
$crashLine = (Get-Content $log -ErrorAction SilentlyContinue | Where-Object { $_ -match 'CRASH' } | Select-Object -Last 1)
$ok = $exited -and $dump -and $dump.Length -gt 0 -and $crashLine
$size = if ($dump) { [math]::Round($dump.Length / 1KB) } else { 0 }
if ($ok) { Write-Output "::notice title=Crash dump ($ServerDir)::server exited after the crash, $($dump.Name) written ($size KB). Log: $crashLine" }
else { Write-Output "::error title=Crash dump ($ServerDir)::exited=$exited dump=$($dump.Name) size=$size KB log='$crashLine'" }
if ($dump) { Copy-Item $dump.FullName "crash-test-$ServerDir.dmp" }
Get-ChildItem $dir -Filter 'crash_*.dmp' -ErrorAction SilentlyContinue | Remove-Item -Force
if ($ok) { exit 0 } else { exit 1 }
