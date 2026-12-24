#!/usr/bin/env bash
# build-bt-tool.sh: builds tools/bt/dtv-btprobe.c, the probe of the Bluetooth driver, into
# build/tools/dtv-btprobe (arm64, ad hoc signature).
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build/tools
clang -arch arm64 -std=gnu11 -O2 -Wall -Wextra -Werror \
	-framework IOKit -framework CoreFoundation tools/bt/dtv-btprobe.c -o build/tools/dtv-btprobe
codesign --force --sign - build/tools/dtv-btprobe
echo "built build/tools/dtv-btprobe"
