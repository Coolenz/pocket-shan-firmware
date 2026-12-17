param([string]$Ogg, [string]$LiveTrace)
$ErrorActionPreference = 'Stop'
if ($Ogg -and (Test-Path -LiteralPath $Ogg)) { $Ogg = (Resolve-Path -LiteralPath $Ogg).Path }
if ($LiveTrace -and (Test-Path -LiteralPath $LiveTrace)) { $LiveTrace = (Resolve-Path -LiteralPath $LiveTrace).Path }
Push-Location $PSScriptRoot
try {
    $src = 'app/src/main/java/cn/pocket/shan'
    New-Item -ItemType Directory -Force .tools/test | Out-Null
    $testFiles = Get-ChildItem -LiteralPath tests -Recurse -Filter '*.java' -File | Select-Object -ExpandProperty FullName
    javac -encoding UTF-8 -d .tools/test "$src/Protocol.java" "$src/Notes.java" "$src/Recorder.java" "$src/LiveAudio.java" "$src/Controls.java" "$src/DeviceSettings.java" $testFiles
    if ($LASTEXITCODE) { throw "javac failed" }
    if ($Ogg) { java -cp .tools/test cn.pocket.shan.ProtocolTest "$Ogg" }
    else { java -cp .tools/test cn.pocket.shan.ProtocolTest }
    if ($LASTEXITCODE) { throw "Protocol tests failed" }
    java -cp .tools/test cn.pocket.shan.ControlsTest
    if ($LASTEXITCODE) { throw "Controls tests failed" }
    java -cp .tools/test cn.pocket.shan.TransferTest
    if ($LASTEXITCODE) { throw "Transfer tests failed" }
    if ($LiveTrace) {
        if (!$Ogg) { throw "Specify -Ogg to verify the live audio trace" }
        java -cp .tools/test cn.pocket.shan.LiveAudioTest "$Ogg" "$LiveTrace"
    } else { java -cp .tools/test cn.pocket.shan.LiveAudioTest }
    if ($LASTEXITCODE) { throw "Live audio tests failed" }
} finally {
    Pop-Location
}
