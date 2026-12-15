#!/usr/bin/env bash
# Verify the shipped binary against the dSYM from the separate debug archive.
set -euo pipefail

output_base="$(cd -P bazel-out/../../.. && pwd)"
tools="${output_base}/external/+setup_mongo_apple_cross_toolchain_extension+mongo_apple_cross_toolchain_files/tools"
tmp_dir="$(mktemp -d)"
trap 'rm -rf "$tmp_dir"' EXIT

tar -xOf bazel-bin/dist-stripped.tgz --wildcards '*/bin/mongod' >"${tmp_dir}/mongod"
# dsymutil names the DWARF payload after the unstripped linker output.
tar -xOf bazel-bin/dist-debug.tgz --wildcards '*/bin/mongod.dSYM/Contents/Resources/DWARF/mongod_with_debug' >"${tmp_dir}/mongod.dwarf"

binary_uuid="$("${tools}/llvm-dwarfdump" --uuid "${tmp_dir}/mongod" | awk '$1 == "UUID:" && $3 == "(x86_64)" {print $2}')"
debug_uuid="$("${tools}/llvm-dwarfdump" --uuid "${tmp_dir}/mongod.dwarf" | awk '$1 == "UUID:" && $3 == "(x86_64)" {print $2}')"
if [[ -z "$binary_uuid" || "$binary_uuid" != "$debug_uuid" ]]; then
    echo "Expected matching x86_64 UUIDs for archived mongod and dSYM: binary=${binary_uuid:-missing}, dSYM=${debug_uuid:-missing}" >&2
    exit 1
fi

main_address="$("${tools}/llvm-nm" --defined-only "${tmp_dir}/mongod" | awk '$NF == "_main" {print $1}')"
if [[ ! "$main_address" =~ ^[[:xdigit:]]+$ ]]; then
    echo "Could not find the address of _main in archived mongod." >&2
    exit 1
fi
source_location="$("${tools}/llvm-symbolizer" --obj="${tmp_dir}/mongod.dwarf" "0x${main_address}")"
if ! grep -Eq '(^|/)src/mongo/db/mongod\.cpp:[1-9][0-9]*:' <<<"$source_location"; then
    echo "The archived dSYM did not resolve mongod's main to a source line: $source_location" >&2
    exit 1
fi
printf 'Archived x86_64 mongod and dSYM match (%s); main resolves to:\n%s\n' "$binary_uuid" "$source_location"
