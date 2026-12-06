#!/usr/bin/env bash
# Hash only packages selected against the current authenticated indexes. The
# image installs against those same indexes, not a second apt-get update.
set -euo pipefail
mode=$1
shift
if [[ $mode == install ]]; then
    exec apt-get install -y --no-install-recommends "$@"
fi
[[ $mode == record ]]
uris=$(mktemp)
trap 'rm -f -- "$uris"' EXIT
apt-get install -y --no-install-recommends --print-uris "$@" \
    | awk '
        function uri_decode(s,    hex,out,hi,lo) {
            hex="0123456789abcdef"
            while (match(s,/%[0-9a-fA-F][0-9a-fA-F]/)) {
                hi=index(hex,tolower(substr(s,RSTART+1,1)))-1
                lo=index(hex,tolower(substr(s,RSTART+2,1)))-1
                out=out substr(s,1,RSTART-1) sprintf("%c",16*hi+lo)
                s=substr(s,RSTART+3)
            }
            return out s
        }
        /^\047/ {url=$1; sub(/\047$/, "", url); sub(/^.*\//, "", url); print uri_decode(url), $3}
    ' \
    | sort -u > "$uris"
/usr/lib/apt/apt-helper cat-file /var/lib/apt/lists/*_Packages* \
    | awk -v RS='' -F '\n' '
        BEGIN {RS="\n"; index_file=ARGV[1]; while ((getline < index_file) > 0) selected[$0]; ARGV[1]=""; RS=""}
        {
            package=arch=version=file=size=sha=""
            for (i=1; i<=NF; ++i) {
                if ($i ~ /^Package: /) package=substr($i,10)
                if ($i ~ /^Architecture: /) arch=substr($i,15)
                if ($i ~ /^Version: /) version=substr($i,10)
                if ($i ~ /^Filename: /) {file=substr($i,11); sub(/^.*\//,"",file)}
                if ($i ~ /^Size: /) size=substr($i,7)
                if ($i ~ /^SHA256: /) sha=substr($i,9)
            }
            key=file " " size
            if (key in selected && length(sha)==64) {
                print package "\t" arch "\t" version "\t" sha
                found[key]=1
            }
        }
        END {for (key in selected) if (!(key in found)) {print "Unidentified apt archive: " key > "/dev/stderr"; failed=1} exit failed}
    ' "$uris" - | sort -u
