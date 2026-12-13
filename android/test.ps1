param([string]$Ogg)
$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    $src = 'app/src/main/java/cn/pocket/shan'
    New-Item -ItemType Directory -Force .tools/test | Out-Null
    $testFiles = Get-ChildItem -LiteralPath tests -Recurse -Filter '*.java' -File | Select-Object -ExpandProperty FullName
    javac -encoding UTF-8 -d .tools/test "$src/Protocol.java" "$src/Notes.java" "$src/Recorder.java" $testFiles
    if ($LASTEXITCODE) { throw "javac failed" }
    if ($Ogg) { java -cp .tools/test cn.pocket.shan.ProtocolTest "$Ogg" }
    else { java -cp .tools/test cn.pocket.shan.ProtocolTest }
    if ($LASTEXITCODE) { throw "Protocol tests failed" }
    java -cp .tools/test cn.pocket.shan.TransferTest
    if ($LASTEXITCODE) { throw "Transfer tests failed" }
} finally {
    Pop-Location
}
