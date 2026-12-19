# Sourced by the aarch64-linux-gnu-* wrappers: locates the LLVM tools.
# NDK_HOME wins; otherwise the newest NDK that carries lld is used.
ndk_bin() {
	local root d v newest=""
	if [ -n "${NDK_HOME:-}" ]; then
		d="$NDK_HOME/toolchains/llvm/prebuilt/darwin-x86_64/bin"
		[ -x "$d/clang" ] || { echo "NDK_HOME=$NDK_HOME has no darwin-x86_64 clang" >&2; return 1; }
		echo "$d"
		return 0
	fi
	root="${ANDROID_HOME:-$HOME/Library/Android/sdk}/ndk"
	for v in $(ls -1 "$root" 2>/dev/null | sort -t. -k1,1n -k2,2n -k3,3n); do
		d="$root/$v/toolchains/llvm/prebuilt/darwin-x86_64/bin"
		[ -x "$d/ld.lld" ] && newest="$d"
	done
	[ -n "$newest" ] || { echo "no Android NDK with an LLVM toolchain under $root (set NDK_HOME)" >&2; return 1; }
	echo "$newest"
}
