#!/usr/bin/env bash
set -euo pipefail

if [[ $# -ne 1 ]]; then
    echo "Usage: $0 <source-directory>" >&2
    exit 1
fi

source_dir="$1"
if [[ -e "$source_dir" ]]; then
    echo "uAMQP source directory already exists: $source_dir" >&2
    exit 1
fi

# The receiver-credit patch is maintained against this upstream revision.
revision=91efcbd9c4483bdd4608470f539af96c18c74a11
staging_dir="$(mktemp -d "${source_dir}.XXXXXX")"
trap 'rm -rf -- "$staging_dir"' EXIT
checkout="$staging_dir/source"
mkdir -- "$checkout"

git -C "$checkout" init --quiet
git -C "$checkout" remote add origin https://github.com/Azure/azure-uamqp-c.git
git -C "$checkout" fetch --no-tags --depth 1 origin "$revision"
git -C "$checkout" checkout --detach "$revision"
git -C "$checkout" submodule update --init --recursive --depth 1
mv -T -- "$checkout" "$source_dir"
