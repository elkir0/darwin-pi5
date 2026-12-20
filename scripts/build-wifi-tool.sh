#!/usr/bin/env bash
# build-wifi-tool.sh: builds tools/wifi/dtv-wifi.c, the command of the Wi-Fi driver, into
# build/tools/dtv-wifi (arm64, ad hoc signature).
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build/tools
clang -arch arm64 -std=gnu11 -O2 -Wall -Wextra -Werror -Ikexts/DtvGraphics \
	-framework IOKit -framework CoreFoundation tools/wifi/dtv-wifi.c -o build/tools/dtv-wifi
codesign --force --sign - build/tools/dtv-wifi
echo "built build/tools/dtv-wifi"
