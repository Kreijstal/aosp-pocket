#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Exercise the encrypted namespace and the loader's public path mappings.
set -euo pipefail
cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'find "$work" -depth -delete' EXIT
javac --release 11 -d "$work" runtime/storage/src/dev/kreijstal/aosppocket/storage/*.java \
    runtime/tests/{CeNamespaceTest,CeNamespace32Test,CeExternalMediaViewTest}.java
for test in CeNamespaceTest CeNamespace32Test CeExternalMediaViewTest; do
    java -cp "$work" "dev.kreijstal.aosppocket.storage.$test"
done
for test in ce_external_route external_visible_path external_symlink_path external_virtual_alias; do
    cc -O2 -Wall -Wextra -Werror -Wno-unused-function "runtime/tests/${test}_host.c" -o "$work/$test"
    "$work/$test"
done
