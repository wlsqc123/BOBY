# DB 통합 테스트 (ServerDbTest.exe + TCPServer.exe)
#  1) 메모리 DB 를 쿼리마다 300ms 걸리게 띄우고: 로그인이 DB 를 기다리지 않는지, 기록이 저장 / 반영되는지
#  2) 러너에 SQL Server LocalDB 와 ODBC 드라이버가 있으면 실제 DB 로: 저장 -> 서버를 다시 띄워도 기록이 남는지
#     (없으면 건너뛰고 notice 로 알린다)
$ErrorActionPreference = 'Continue'
$failed = 0
$script = './.github/scripts/run-server-test.ps1'

& $script -Test ServerDbTest.exe -Port 47910 -Title 'DB test (slow memory DB)' -ServerDir server `
    -ServerArgs '--db memory --db-latency-ms 300' -TestArgs '--prefix mem --slow-db-ms 300'
if ($LASTEXITCODE -ne 0) { $failed++ }

$driver = Get-OdbcDriver -Platform '64-bit' -ErrorAction SilentlyContinue |
          Where-Object { $_.Name -match '^ODBC Driver 1[78] for SQL Server$' } |
          Sort-Object Name -Descending | Select-Object -First 1
$localdb = Get-Command sqllocaldb -ErrorAction SilentlyContinue
if ($driver -and $localdb) {
    & sqllocaldb create MSSQLLocalDB 2>&1 | Out-Null
    & sqllocaldb start MSSQLLocalDB 2>&1 | Out-Null
    $conn = "Driver={$($driver.Name)};Server=(localdb)\MSSQLLocalDB;Database=master;Trusted_Connection=yes;TrustServerCertificate=yes;"
    Write-Output "::notice title=DB test (SQL Server LocalDB)::using $($driver.Name)"
    $dbArgs = "--db `"odbc:$conn`""
    & $script -Test ServerDbTest.exe -Port 47911 -Title 'DB test (SQL Server, first run)' -ServerDir server `
        -ServerArgs $dbArgs -TestArgs '--prefix sql'
    if ($LASTEXITCODE -ne 0) { $failed++ }
    # 서버를 새로 띄워서 (메모리에 남은 것이 없게) 기록이 DB 에 남았는지 본다
    & $script -Test ServerDbTest.exe -Port 47912 -Title 'DB test (SQL Server, after restart)' -ServerDir server `
        -ServerArgs $dbArgs -TestArgs '--prefix sql --expect-existing'
    if ($LASTEXITCODE -ne 0) { $failed++ }
    # 정상 종료: 게임 중에 서버가 스스로 끝나도(--shutdown-after, Ctrl+C 와 같은 경로) 그 게임이 DB 에 저장되는지.
    # 서버를 다시 띄워서 같은 이름의 게임 수가 1 늘었는지 본다
    & $script -Test ServerShutdownTest.exe -Port 47913 -Title 'Shutdown test (SQL Server, game running)' -ServerDir server `
        -ServerArgs "$dbArgs --shutdown-after 10" -TestArgs '--prefix sdsql --state shutdown-sql.txt' -ExpectServerExit
    if ($LASTEXITCODE -ne 0) { $failed++ }
    & $script -Test ServerShutdownTest.exe -Port 47914 -Title 'Shutdown test (SQL Server, after restart)' -ServerDir server `
        -ServerArgs $dbArgs -TestArgs '--prefix sdsql --state shutdown-sql.txt --check'
    if ($LASTEXITCODE -ne 0) { $failed++ }
    # 뒤의 부하 / 스트레스 테스트와 CPU 를 나눠 쓰지 않게 LocalDB 를 내린다
    & sqllocaldb stop MSSQLLocalDB -k 2>&1 | Out-Null
}
else {
    Write-Output "::notice title=DB test (SQL Server LocalDB)::skipped: driver=$($driver.Name) sqllocaldb=$([bool]$localdb)"
}
exit $failed
