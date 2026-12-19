#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="$ROOT/third_party/refs"
# The ports the research notes of 2026-12-06 and of 2026-12-07 were written
# from, at the commits that were read. They are cloned to be read: nothing of
# them is committed (third_party/refs/ is ignored) or built. The last one
# carries the firmware of a tablet under no licence: it stays out of any
# published tree.
# directory|URL|commit|depth (0: the whole history)|branch of a depth-limited clone
REFS="
dipa-studio_ios-sweet|https://github.com/dipa-studio/ios-sweet.git|45263bee51df4a0f55cdf9c649af886399488ddb|0|
tansanrao_xnu-on-pi|https://github.com/tansanrao/xnu-on-pi.git|684b06fcabba2983931ee3766a2f47bf776b8327|0|
tansanrao__xnu-xnu-on-pi|https://github.com/tansanrao/xnu.git|0c7ff3823a5e7bc45a6a703fb9484691bfa7b1da|26|xnu-on-pi
oosexgang__hakios-xnu-kernel|https://github.com/oosexgang/hakios-xnu-kernel.git|e72c3edd61e1fde30a1588fabdfb6c00b97b861e|1|
UniXNU__UniXNU|https://github.com/UniXNU/UniXNU.git|f383c9fad229bee0e9b2161fd05c6eaf78bc858e|1|
lopro104_UniXNU-bcm2711-common|https://github.com/lopro104/UniXNU-bcm2711-common.git|a2b10aac8dced97b5c77c681baa4e6399ef33712|0|
Inokinoki_xnu-bcm2711-hackintosh|https://github.com/Inokinoki/xnu-bcm2711-hackintosh.git|5f9dede44d0ad1db5113491a3fa12c9f0df72396|0|
yzddmr6_onepluspad-2pro-macos|https://github.com/yzddmr6/onepluspad-2pro-macos.git|f0fa2ca3539e64935cc28ab31d69220e24905727|1|main
"

mkdir -p "$DEST"
while IFS='|' read -r dir url commit depth branch; do
	[ -z "$dir" ] && continue
	out="$DEST/$dir"
	if [ ! -d "$out/.git" ]; then
		if [ "$depth" = 0 ]; then
			git clone --quiet --no-checkout "$url" "$out"
		else
			git clone --quiet --no-checkout --depth "$depth" --single-branch --branch "$branch" "$url" "$out"
		fi
	fi
	if ! git -C "$out" cat-file -e "${commit}^{commit}" 2>/dev/null; then
		if [ "$depth" = 0 ]; then
			git -C "$out" fetch --quiet origin "$commit"
		else
			git -C "$out" fetch --quiet --depth "$depth" origin "$commit"
		fi
	fi
	git -C "$out" checkout --quiet --detach "$commit"
	echo "==> $dir at ${commit:0:9}"
done <<<"$REFS"
