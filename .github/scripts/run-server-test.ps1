# 묶은 TCPServer.exe 를 새로 띄우고, 봇 테스트 프로그램을 실행한 뒤 결과를 annotation 으로 남긴다.
# 테스트 프로그램의 "SMOKE: PASS ..." 줄은 notice 하나로 모으고, "SMOKE: FAIL ..." 줄은 각각 error 로 남긴다.
param(
    [Parameter(Mandatory = $true)][string]$Test,   # 테스트 실행 파일 이름 (예: ServerSmokeTest.exe)
    [Parameter(Mandatory = $true)][int]$Port,      # 러너에서 9000 번은 다른 프로그램이 쓸 수 있어서 따로 지정
    [Parameter(Mandatory = $true)][string]${Title},
    [string]$ServerDir = 'server',                # package 안의 서버 폴더 (server: Release, server-debug: Debug)
    [string]$ServerArgs = '',                     # 서버에 더 넘길 인자 (예: --stats stats.csv --quiet)
    [string]$TestArgs = '',                       # 테스트 프로그램에 더 넘길 인자
    [string]$Report = '',                         # 테스트가 만든 마크다운 표: 실행 요약(Summary)과 annotation 에 남긴다
    [switch]$ExpectServerExit                     # 서버가 스스로 정상 종료해야 하는 테스트 (종료 코드 0, "[shutdown] done")
)

$serverDir = Resolve-Path "package/BOBY-windows-x64/$ServerDir"
$log = "server-$Port.log"
$srv = Start-Process -FilePath "$serverDir/TCPServer.exe" -ArgumentList "$Port $ServerArgs" -WorkingDirectory $serverDir -PassThru `
       -RedirectStandardOutput $log -RedirectStandardError "server-$Port-err.log"
$null = $srv.Handle # 나중에 ExitCode 를 읽으려면 핸들을 미리 잡아 둬야 한다
Start-Sleep -Seconds 3

$exe = Get-ChildItem build-testclient -Recurse -Filter $Test | Select-Object -First 1
$extra = if ($TestArgs) { $TestArgs -split ' ' } else { @() }
& $exe.FullName --map Common/Map/boby_map.json --port $Port @extra 2>&1 | Tee-Object "$Test.log"
$code = $LASTEXITCODE
$serverExitOk = $true
if ($ExpectServerExit) {
    $exited = $srv.WaitForExit(30000)
    $alive = -not $exited
    $done = Select-String -Path $log -Pattern '\[shutdown\] done' -Quiet
    $serverExitOk = $exited -and $srv.ExitCode -eq 0 -and $done
    if ($serverExitOk) { Write-Output "::notice title=${Title}::server shut down by itself, exit code 0" }
    else { Write-Output "::error title=${Title}::server did not shut down cleanly (exited $exited, code $(if ($exited) { $srv.ExitCode }), log line $done)" }
}
else { $alive = -not $srv.HasExited }
if ($alive) { Stop-Process -Id $srv.Id -Force }
Start-Sleep -Seconds 1

$lines = Get-Content "$Test.log" | Where-Object { $_ -match '^SMOKE: ' } | ForEach-Object { $_.Substring(7) }
$passes = ($lines | Where-Object { $_ -like 'PASS*' -or $_ -like 'ALL*' }) -join '%0A'
if ($passes) { Write-Output "::notice title=${Title} passed::$passes" }
foreach ($f in ($lines | Where-Object { $_ -like 'FAIL*' })) { Write-Output "::error title=${Title}::$f" }

# 서버 로그: 방 / 접속 관련 줄과 마지막 줄들
$serverLines = Get-Content $log -ErrorAction SilentlyContinue
$roomLines = ($serverLines | Where-Object { $_ -match 'room |disconnected|left the game|empty' } | Select-Object -Last 25) -join '%0A'
if ($roomLines) { Write-Output "::notice title=${Title} server rooms::$roomLines" }
$statLines = ($serverLines | Where-Object { $_ -match '^\[stats\]' } | Select-Object -Last 20) -join '%0A'
if ($statLines) { Write-Output "::notice title=${Title} server stats::$statLines" }
if ($Report -and (Test-Path $Report)) {
    Get-Content $Report | Out-File $env:GITHUB_STEP_SUMMARY -Append -Encoding utf8
    $table = (Get-Content $Report | Where-Object { $_ -match '^\|' }) -join '%0A'
    Write-Output "::notice title=${Title} table::$table"
}
$resultLine = Get-Content "$Test.log" | Where-Object { $_ -match '^RESULT ' } | Select-Object -Last 1
if ($resultLine) { Write-Output "::notice title=${Title} result::$resultLine" }
$serverTail = ($serverLines | Select-Object -Last 15) -join '%0A'
if (-not $alive -and -not $ExpectServerExit) { Write-Output "::error title=Server exited during ${Title}::$serverTail" }
Write-Output "::notice title=${Title} server log (tail)::$serverTail"
Write-Output "::notice title=${Title}::exit $code, server alive at the end: $alive"
if ($ExpectServerExit) { if (-not $serverExitOk) { exit 1 } }
elseif (-not $alive) { exit 1 }
exit $code
