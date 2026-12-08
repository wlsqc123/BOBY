# MSBuild / CMake 빌드 로그에서 오류와 경고를 찾아 GitHub annotation 으로 남긴다.
# (Actions 로그를 열지 않아도 PR / 커밋 화면과 check-runs API 에서 결과를 볼 수 있게)
param(
    [Parameter(Mandatory = $true)][string]$Name,
    [Parameter(Mandatory = $true)][string]$Log,
    [int]$ExitCode = 0
)

$workspace = ($env:GITHUB_WORKSPACE -replace '/', '\').TrimEnd('\') + '\'
# 예: D:\a\BOBY\BOBY\Common\Protocol.h(12,5): error C2065: 'x': undeclared identifier [D:\...\TCPServer.vcxproj]
$pattern = '^\s*(?<file>[^\s].*?)\((?<line>\d+)(,\d+)?\)\s*:\s*(?<kind>error|warning)\s+(?<code>[A-Z]+\d+)\s*:\s*(?<msg>.*?)(\s+\[[^\]]+\])?\s*$'
# 예: LINK : fatal error LNK1104: cannot open file 'x.lib'
$noFile = '^\s*(?<src>[^:]+?)\s*:\s*(fatal\s+)?(?<kind>error|warning)\s+(?<code>[A-Z]+\d+)\s*:\s*(?<msg>.*?)(\s+\[[^\]]+\])?\s*$'

# 이번 작업에서 만들거나 고친 파일의 경고만 따로 보여준다 (기존 코드의 경고는 개수만)
$watched = @('Common\', 'Server\TestClient2D\', 'Server\NEW_IOCP\LobbyManager\LobbyMgr.cpp', 'Server\NEW_IOCP\stdafx.h',
    'ServerMgr.', 'SceneGame.cpp', 'SceneLoby.cpp', 'SceneEnding.cpp')

$errors = [System.Collections.Generic.List[string]]::new()
$warnings = [System.Collections.Generic.List[string]]::new()
$errorCount = 0
$warningCount = 0
$seen = @{}

foreach ($line in Get-Content -Path $Log -ErrorAction SilentlyContinue) {
    $m = [regex]::Match($line, $pattern)
    if ($m.Success) {
        $file = $m.Groups['file'].Value.Trim()
        if ($file.StartsWith($workspace, [StringComparison]::OrdinalIgnoreCase)) { $file = $file.Substring($workspace.Length) }
        $key = "$file|$($m.Groups['line'].Value)|$($m.Groups['code'].Value)"
        if ($seen.ContainsKey($key)) { continue }
        $seen[$key] = $true
        $rel = $file -replace '\\', '/'
        $text = "file=$rel,line=$($m.Groups['line'].Value),title=$Name $($m.Groups['code'].Value)::$($m.Groups['msg'].Value)"
        if ($m.Groups['kind'].Value -eq 'error') {
            $errorCount++
            if ($errors.Count -lt 10) { $errors.Add($text) }
        }
        else {
            $warningCount++
            $isWatched = $false
            foreach ($w in $watched) { if ($file -like "*$w*") { $isWatched = $true } }
            if ($isWatched -and $warnings.Count -lt 10) { $warnings.Add($text) }
        }
        continue
    }
    $m = [regex]::Match($line, $noFile)
    if ($m.Success -and $m.Groups['kind'].Value -eq 'error') {
        $key = "nofile|$($m.Groups['code'].Value)|$($m.Groups['msg'].Value)"
        if ($seen.ContainsKey($key)) { continue }
        $seen[$key] = $true
        $errorCount++
        if ($errors.Count -lt 10) { $errors.Add("title=$Name $($m.Groups['code'].Value)::$($m.Groups['src'].Value): $($m.Groups['msg'].Value)") }
    }
}

foreach ($e in $errors) { Write-Output "::error $e" }
foreach ($w in $warnings) { Write-Output "::warning $w" }

$status = if ($ExitCode -eq 0) { 'succeeded' } else { "FAILED (exit $ExitCode)" }
Write-Output "::notice title=$Name build::$status - $errorCount error(s), $warningCount warning(s)"

if ($env:GITHUB_STEP_SUMMARY) {
    "| $Name | $status | $errorCount | $warningCount |" | Out-File -FilePath $env:GITHUB_STEP_SUMMARY -Append -Encoding utf8
}
