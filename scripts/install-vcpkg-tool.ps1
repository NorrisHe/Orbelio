param(
    [Parameter(Mandatory)][string]$VcpkgRoot,
    [Parameter(Mandatory)][string]$Cache
)

$ErrorActionPreference = 'Stop'
$releaseRepository = 'microsoft/vcpkg-tool'
$metadata = ConvertFrom-StringData (Get-Content -Raw -LiteralPath (Join-Path $VcpkgRoot 'scripts/vcpkg-tool-metadata.txt'))
$tag = $metadata.VCPKG_TOOL_RELEASE_TAG
if ($tag -notmatch '^\d{4}-\d{2}-\d{2}$') { throw 'Invalid pinned vcpkg tool tag' }
$name = if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64') { 'vcpkg-arm64.exe' } else { 'vcpkg.exe' }
$cached = Join-Path $Cache "$tag-$name"

function Test-Digest([string]$File, [string]$Digest) {
    return (Test-Path -LiteralPath $File -PathType Leaf) -and
        ((Get-FileHash -LiteralPath $File -Algorithm SHA256).Hash -eq $Digest)
}

# The upstream bootstrap uses a direct release URL, whose cached redirects can expire on hosted runners.
$temporary = New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ([Guid]::NewGuid()))
try {
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        try {
            $releaseJson = gh api "repos/$releaseRepository/releases/tags/$tag"
            if ($LASTEXITCODE -ne 0) { throw "Cannot query the pinned vcpkg tool release $tag" }
            $asset = ($releaseJson | ConvertFrom-Json).assets | Where-Object name -EQ $name
            if ($asset.digest -notmatch '^sha256:([a-f0-9]{64})$') { throw "Missing SHA-256 for $tag/$name" }
            $digest = $Matches[1]
            if (-not (Test-Digest $cached $digest)) {
                gh release download $tag --repo $releaseRepository --pattern $name --dir $temporary.FullName --clobber
                $download = Join-Path $temporary.FullName $name
                if ($LASTEXITCODE -ne 0 -or -not (Test-Digest $download $digest)) {
                    throw "vcpkg tool download or checksum verification failed for $tag/$name"
                }
                New-Item -ItemType Directory -Force -Path $Cache | Out-Null
                Copy-Item -LiteralPath $download -Destination $cached -Force
            }
            Copy-Item -LiteralPath $cached -Destination (Join-Path $VcpkgRoot 'vcpkg.exe') -Force
            return
        } catch {
            if ($attempt -eq 3) { throw }
            Write-Warning $_.Exception.Message
            Start-Sleep -Seconds (2 * $attempt)
        }
    }
} finally {
    Remove-Item -LiteralPath (Join-Path $temporary.FullName $name) -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $temporary.FullName
}
