
$ErrorActionPreference = 'Stop'

$projectRoot = Split-Path -Parent $PSScriptRoot
Set-Location $projectRoot

$btreeTestPath = Join-Path $env:TEMP 'minisql_btree_test.exe'
$demoOutputPath = Join-Path $env:TEMP 'minisql_demo.out'
$databasePath = Join-Path $projectRoot 'demo.db'
$journalPath = Join-Path $projectRoot 'demo.db-journal'

try {
    & gcc -O2 -Wall -o $btreeTestPath tests/btree_test.c src/btree.c src/pager.c
    if ($LASTEXITCODE -ne 0) {
        throw "gcc failed with exit code $LASTEXITCODE."
    }

    & $btreeTestPath
    if ($LASTEXITCODE -ne 0) {
        throw "The B+Tree test failed with exit code $LASTEXITCODE."
    }

    foreach ($path in @($databasePath, $journalPath)) {
        if (Test-Path -LiteralPath $path) {
            Remove-Item -LiteralPath $path -Force
        }
    }

    $demoOutput = Get-Content -Raw -Path tests/demo.sql | & (Join-Path $projectRoot 'minisql.exe') $databasePath
    if ($LASTEXITCODE -ne 0) {
        throw "The SQL demo failed with exit code $LASTEXITCODE."
    }

    $demoText = $demoOutput -join [Environment]::NewLine
    Set-Content -Path $demoOutputPath -Value $demoText -Encoding UTF8
    if ($demoText -notmatch [regex]::Escape('Transaction rolled back.')) {
        throw "The SQL demo output did not contain 'Transaction rolled back.'. See $demoOutputPath."
    }

    $reopenedOutput = 'SELECT * FROM students WHERE id = 2573;' | & (Join-Path $projectRoot 'minisql.exe') $databasePath
    if ($LASTEXITCODE -ne 0 -or $reopenedOutput -cnotcontains '2573 | Kept | YY') {
        throw 'The committed row did not persist after reopening the database.'
    }

    Write-Output "PASS: SQL demo ran (see $demoOutputPath)"

    foreach ($fixture in @('query_features', 'grouped_queries', 'nullable_rows', 'subqueries')) {
        $queryOutput = Get-Content -Raw -Path "tests/$fixture.sql" | & (Join-Path $projectRoot 'minisql.exe') $databasePath
        if ($LASTEXITCODE -ne 0) {
            throw "$fixture failed with exit code $LASTEXITCODE."
        }
        $expected = (Get-Content -Path "tests/$fixture.out") -join "`n"
        $actual = $queryOutput -join "`n"
        if ($actual -cne $expected) {
            throw "Output differed from tests/$fixture.out."
        }
        Write-Output "PASS: $fixture"
    }
    $reopenedOutput = "INSERT INTO replacement DEFAULT VALUES; SELECT COUNT(*) FROM replacement WHERE num = 12 AND source = 'seed' AND weight IS NULL AND textval IS NULL;" | & (Join-Path $projectRoot 'minisql.exe') $databasePath
    if ($LASTEXITCODE -ne 0 -or $reopenedOutput -cnotcontains '2') {
        throw 'The stored default or NULL value did not survive reopening.'
    }
}
finally {
    foreach ($path in @($databasePath, $journalPath)) {
        if (Test-Path -LiteralPath $path) {
            Remove-Item -LiteralPath $path -Force
        }
    }
}
