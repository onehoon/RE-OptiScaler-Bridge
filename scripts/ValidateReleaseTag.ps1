$ErrorActionPreference = 'Stop'
if ($env:RELEASE_REF -cne 'refs/heads/main') { throw 'Manual releases must run on main' }
$tag = $env:RELEASE_TAG
if ($tag -cnotmatch '\Av(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\z') {
    throw 'Tag must have the form v1.0.0'
}
$refs = git ls-remote --tags origin "refs/tags/$tag"
if ($LASTEXITCODE -ne 0) { throw 'Could not check existing tags' }
if ($refs) { throw "Tag already exists: $tag" }
# A missing release must be a 404; other failures must stop publication.
$errorText = gh api "repos/{owner}/{repo}/releases/tags/$tag" 2>&1
if ($LASTEXITCODE -eq 0) { throw "Release already exists: $tag" }
if (($errorText -join ' ') -notmatch 'HTTP 404') { throw "Could not check release: $errorText" }
Write-Host "Validated new release tag $tag"
exit 0
