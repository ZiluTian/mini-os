# publish-pages.ps1 - regenerate docs/ (the GitHub Pages site) from book/.
#
# book/ is the source of truth (its internal links point at .md files, the
# way they read on GitHub). Jekyll renders each chapter as a .html page, so
# this script copies the book into docs/ and rewrites the internal links to
# the .html names. docs/ plus the site scaffolding (pages/) is what the
# Pages build deploys from (branch: main, folder: /docs).
#
# Usage after editing chapters:
#   scripts\publish-pages.ps1
#   git add docs pages
#   git commit -m "pages: regenerate site"
#   git push
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$book = Join-Path $root 'book'
$tpl  = Join-Path $root 'pages'
$out  = Join-Path $root 'docs'

if (-not (Test-Path $book)) { throw "book/ not found at $book" }

if (Test-Path $out) { Remove-Item $out -Recurse -Force }
New-Item -ItemType Directory -Path $out -Force | Out-Null

# site scaffolding: _config.yml + _layouts/book.html
Copy-Item (Join-Path $tpl '*') $out -Recurse

# rewrite internal markdown links:  ](chNN-....md) / ](appendix-....md)  ->  .html
# (.NET replacement strings use $1, not \1)
function Convert-BookLinks([string]$text) {
    [regex]::Replace($text, '\]\(((?:ch\d{2}-|appendix-)[a-z0-9-]+?)\.md\)', ']($1.html)')
}

$n = 0
Get-ChildItem $book -Filter '*.md' | ForEach-Object {
    if ($_.Name -eq 'README.md') { return }
    $text = [System.IO.File]::ReadAllText($_.FullName)
    [System.IO.File]::WriteAllText((Join-Path $out $_.Name), (Convert-BookLinks $text))
    $n++
}
# the book's README is the landing page
$readme = [System.IO.File]::ReadAllText((Join-Path $book 'README.md'))
[System.IO.File]::WriteAllText((Join-Path $out 'index.md'), (Convert-BookLinks $readme))

# sanity: every internal page link in the published copy must resolve.
# A markdown link is [text](target) with ]( directly adjacent; .html targets
# must have a matching .md source in docs/ (Jekyll renders X.md -> X.html),
# and no .md target may survive the rewrite.
$bad = @()
Get-ChildItem $out -Filter '*.md' | ForEach-Object {
    $text = [System.IO.File]::ReadAllText($_.FullName)
    $targets = [regex]::Matches($text, '\[[^\[\]\n]+\]\(([^)\s]+)\)') | ForEach-Object { $_.Groups[1].Value }
    foreach ($t in $targets) {
        if ($t -match '^[a-z0-9-]+\.html$') {
            if (-not (Test-Path (Join-Path $out ($t -replace '\.html$', '.md')))) {
                $bad += "$($_.Name): $t (no source $($t -replace '\.html$', '.md'))"
            }
        }
        elseif ($t -match '^[a-z0-9-]+\.md$') {
            $bad += "$($_.Name): $t (unrewritten .md link)"
        }
    }
}
if ($bad) {
    $bad | ForEach-Object { Write-Warning "bad link: $_" }
    throw "broken internal links in docs/"
}

Write-Host "docs/ regenerated: $n chapters + index.md (source: book/)."
