# Fetches the pinned dependencies into lib/ and configures the build.
#   pwsh ./setup.ps1 [-Deploy "<your mod manager's folder for this mod>"]
# With -Deploy, every build is also copied there (e.g. an MO2 mod folder); without it the build is
# only staged in dist\.
# Requires git, xmake 3.x and Visual Studio 2022 (C++ desktop workload, MSVC v143+).

param(
    [string]$Deploy = ""
)

$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

# CommonLibSF fork used by SFSE Menu Framework (supports Starfield 1.16.244).
$deps = @(
    @{ Path = "lib/commonlibsf"; Url = "https://github.com/QTR-Modding/commonlibsf.git"; Commit = "75f27251e90a180ad405d2bda6eaabf6f7c126f8" },
    # SFSE Menu Framework client SDK (MIT), v1.2.0
    @{ Path = "lib/sfse-mcp"; Url = "https://github.com/QTR-Modding/SFSE-MCP.git"; Commit = "ea48af1bcb6e1c35714195e978f3fdbd96e760d5" }
)

foreach ($d in $deps) {
    if (-not (Test-Path $d.Path)) {
        git clone $d.Url $d.Path
    }
    git -C $d.Path fetch --quiet origin
    git -C $d.Path checkout --quiet $d.Commit
    git -C $d.Path submodule update --init --recursive
    Write-Host ("{0} @ {1}" -f $d.Path, $d.Commit.Substring(0, 10))
}

xmake f -m releasedbg -y --deploy="$Deploy"
Write-Host ""
if ($Deploy) {
    Write-Host "Configured. Run 'xmake' to build; output is staged in dist\ and copied to:"
    Write-Host "  $Deploy"
} else {
    Write-Host "Configured. Run 'xmake' to build; output is staged in dist\"
}
