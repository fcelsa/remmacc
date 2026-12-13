# remmacc build script (MSYS2 MinGW-w64 gcc).
#   .\build.ps1            release build -> build\remmacc.exe
#   .\build.ps1 -Debug     debug build with symbols, no optimisation
#   .\build.ps1 -Test      also build and run the self-tests (tests\selftest.c), the GPU decode test (tests\vdec_test.c),
#                          the audio test (tests\audio_test.c), the recording test (tests\rec_test.c) and the file-transfer test (tests\fx_test.c, with mac\server\files.c)
#   .\build.ps1 -Icon      regenerate res\remmacc.ico (tools\mkicon.c) before building
param([switch]$Debug, [switch]$Test, [switch]$Icon)
$ErrorActionPreference = "Continue"   # gcc writes warnings to stderr; exit codes are checked
Set-Location $PSScriptRoot

$gccDir = "C:\msys64\mingw64\bin"
if (-not (Get-Command gcc -ErrorAction SilentlyContinue)) { $env:PATH = "$gccDir;$env:PATH" }

New-Item -ItemType Directory -Force build | Out-Null

$src = @("src\main.c", "src\rfb.c", "src\rfb_auth.c", "src\rfb_decode.c", "src\rfb_apple.c", "src\rfb_flow.c", "src\rfb_attn.c", "src\mvs.c",
         "src\inflate.c", "src\crypto.c", "src\net.c", "src\keymap.c", "src\render_d3d11.c", "src\fsbar.c",
         "src\canvas.c", "src\connscreen.c", "src\menu.c", "src\notice.c", "src\clip.c", "src\clipsync.c", "src\img.c", "src\log.c",
         "src\srv_link.c", "src\srv_session.c", "src\noise_cng.c", "src\vdec_mf.c", "src\audio.c", "src\fxeng.c", "src\filexfer.c", "src\shot.c", "src\rec.c",
         "shared\noise.c", "shared\rmcp.c")

$warn = @("-Wall", "-Wextra", "-Wshadow", "-Wformat=2", "-Wformat-security", "-Wnull-dereference",
          "-Wno-unused-parameter", "-Wno-missing-field-initializers", "-Wno-cast-function-type")
$harden = @("-fstack-protector-strong", "-D_FORTIFY_SOURCE=2", "-fno-strict-aliasing", "-D__USE_MINGW_ANSI_STDIO=1", "-fwrapv")
$opt = if ($Debug) { @("-O0", "-g") } else { @("-O2", "-march=x86-64-v2", "-flto=auto", "-DNDEBUG") }
$link = @("-municode", "-mwindows", "-static", "-Wl,--dynamicbase", "-Wl,--nxcompat",
          "-Wl,--high-entropy-va", "-Wl,--tsaware")
if (-not $Debug) { $link += "-s" }
$libs = @("-ld3d11", "-ldxgi", "-ldxguid", "-lws2_32", "-lbcrypt", "-lcomctl32", "-lgdi32",
          "-luser32", "-lshell32", "-ladvapi32", "-lcrypt32", "-lole32", "-luuid", "-lwindowscodecs", "-lmfplat", "-lmfreadwrite", "-lmfuuid", "-luxtheme", "-lssp")

if ($Icon) {
    & gcc -std=c11 -O1 -municode tools\mkicon.c src\canvas.c -Isrc -o build\mkicon.exe -lgdi32 -luser32
    if ($LASTEXITCODE -ne 0) { throw "mkicon build failed" }
    & .\build\mkicon.exe res\remmacc.ico
    if ($LASTEXITCODE -ne 0) { throw "icon generation failed" }
}

windres -O coff -i res\remmacc.rc -o build\remmacc.res
if ($LASTEXITCODE -ne 0) { throw "windres failed" }

$args = @("-std=c11", "-Ishared") + $warn + $harden + $opt + $src + @("build\remmacc.res", "-o", "build\remmacc.exe") + $link + $libs
& gcc @args
if ($LASTEXITCODE -ne 0) { throw "gcc failed" }
Write-Host "OK -> build\remmacc.exe ($((Get-Item build\remmacc.exe).Length) bytes)"

if ($Test) {
    # zlib vectors: regenerated with perl when it is on the PATH (Git for Windows has one), otherwise
    # the ones from an earlier run are used; without either the inflate tests cannot run.
    $perl = Get-Command perl -ErrorAction SilentlyContinue
    if (-not $perl -and (Test-Path "C:\Program Files\Git\usr\bin\perl.exe")) { $perl = "C:\Program Files\Git\usr\bin\perl.exe" }
    if ($perl) {
        & $perl tests\gen_vectors.pl build\vectors
        if ($LASTEXITCODE -ne 0) { throw "vector generation failed (needs perl + Compress::Raw::Zlib, e.g. Git for Windows)" }
    } elseif (Test-Path build\vectors) {
        Write-Host "perl not found: using the zlib vectors already in build\vectors"
    } else {
        throw "perl not found and no build\vectors yet: install Git for Windows (its perl has Compress::Raw::Zlib)"
    }
    $targs = @("-std=c11", "-O1", "-g") + $warn + $harden + @("tests\selftest.c", "src\mvs.c", "src\inflate.c", "src\crypto.c",
               "src\net.c", "src\clip.c", "src\log.c", "src\noise_cng.c", "shared\noise.c", "shared\noise_test.c", "shared\rmcp.c", "-Isrc", "-Ishared", "-o", "build\selftest.exe", "-municode", "-lbcrypt", "-lws2_32", "-lssp")
    & gcc @targs
    if ($LASTEXITCODE -ne 0) { throw "selftest build failed" }
    & .\build\selftest.exe
    if ($LASTEXITCODE -ne 0) { throw "selftest FAILED" }

    # GPU / Media Foundation decode round trip (tests\vdec_test.c): needs a D3D11 GPU with video support.
    $vargs = @("-std=c11", "-O1") + $warn + @("tests\vdec_test.c", "src\vdec_mf.c", "src\log.c", "-Isrc", "-Ishared",
               "-o", "build\vdec_test.exe", "-municode", "-ld3d11", "-ldxguid", "-lmfplat", "-lmfuuid", "-lole32", "-luuid")
    & gcc @vargs
    if ($LASTEXITCODE -ne 0) { throw "vdec_test build failed" }
    & .\build\vdec_test.exe
    if ($LASTEXITCODE -ne 0) { throw "vdec_test FAILED" }

    # AAC decode round trip with the Windows encoder, and the WASAPI playback path (tests\audio_test.c).
    $aargs = @("-std=c11", "-O1") + $warn + @("tests\audio_test.c", "src\audio.c", "src\log.c", "-Isrc", "-Ishared",
               "-o", "build\audio_test.exe", "-municode", "-lmfplat", "-lmfuuid", "-lole32", "-luuid")
    & gcc @aargs
    if ($LASTEXITCODE -ne 0) { throw "audio_test build failed" }
    & .\build\audio_test.exe
    if ($LASTEXITCODE -ne 0) { throw "audio_test FAILED" }

    # Recording round trip: 4 s of synthetic frames and the PC's sound into an MP4, read back (tests\rec_test.c).
    $rargs = @("-std=c11", "-O1") + $warn + @("tests\rec_test.c", "src\rec.c", "src\shot.c", "src\img.c", "src\log.c",
               "-Isrc", "-Ishared", "-o", "build\rec_test.exe", "-municode", "-lmfplat", "-lmfreadwrite", "-lmfuuid",
               "-lole32", "-luuid", "-lshell32", "-lwindowscodecs", "-lgdi32", "-luser32", "-lwinmm")
    & gcc @rargs
    if ($LASTEXITCODE -ne 0) { throw "rec_test build failed" }
    & .\build\rec_test.exe
    if ($LASTEXITCODE -ne 0) { throw "rec_test FAILED" }

    # File transfer: the client's engine against the Mac server's own files.c in a sandbox folder (tests\fx_test.c).
    $fargs = @("-std=c11", "-O1", "-g", "-DFILES_SANDBOX") + $warn + @("tests\fx_test.c", "src\fxeng.c", "mac\server\files.c",
               "shared\rmcp.c", "shared\noise.c", "src\noise_cng.c", "-Isrc", "-Ishared", "-Imac\server", "-o", "build\fx_test.exe",
               "-municode", "-lbcrypt", "-lshell32")
    & gcc @fargs
    if ($LASTEXITCODE -ne 0) { throw "fx_test build failed" }
    & .\build\fx_test.exe
    if ($LASTEXITCODE -ne 0) { throw "fx_test FAILED" }
}
