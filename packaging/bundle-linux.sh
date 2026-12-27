#!/usr/bin/env bash
set -euo pipefail

BINARY="./zedcord"
VERSION="v1.0.0"
ARCH="$(uname -m)"
OUT="./dist"

usage() {
	cat <<'EOF'
Usage: bundle-linux.sh [OPTIONS]

Bundle a Linux ZEDCORD binary and non-system runtime shared libraries into a portable tarball.

Options:
  --binary <path>   Path to compiled binary (default: ./zedcord)
  --version <ver>   Release version string (default: v1.0.0)
  --arch <arch>     Target architecture label (default: uname -m)
  --out <dir>       Output directory (default: ./dist)
  -h, --help        Show this help message and exit
EOF
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		--binary)
			BINARY="$2"
			shift 2
			;;
		--version)
			VERSION="$2"
			shift 2
			;;
		--arch)
			ARCH="$2"
			shift 2
			;;
		--out)
			OUT="$2"
			shift 2
			;;
		-h|--help)
			usage
			exit 0
			;;
		*)
			echo "error: unknown option: $1" >&2
			exit 1
			;;
	esac
done

case "$ARCH" in
	arm64) ARCH="aarch64" ;;
esac

if [[ ! -f "$BINARY" ]]; then
	echo "error: binary not found: $BINARY" >&2
	exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DESKTOP_SRC="${SCRIPT_DIR}/zedcord.desktop"
if [[ ! -f "$DESKTOP_SRC" ]]; then
	echo "error: desktop file not found: $DESKTOP_SRC" >&2
	exit 1
fi

ARCHIVE_NAME="zedcord-${VERSION}-linux-${ARCH}.tar.gz"
BUNDLE_DIR_NAME="zedcord-${VERSION}-linux-${ARCH}"
WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/zedcord-bundle.XXXXXX")"
trap 'rm -rf "$WORK_DIR"' EXIT INT TERM

STAGE="${WORK_DIR}/${BUNDLE_DIR_NAME}"
mkdir -p "${STAGE}/bin" "${STAGE}/lib" "${STAGE}/share/applications" "${OUT}"

cp -L "$BINARY" "${STAGE}/bin/zedcord"
chmod 0755 "${STAGE}/bin/zedcord"
cp "$DESKTOP_SRC" "${STAGE}/share/applications/zedcord.desktop"
chmod 0644 "${STAGE}/share/applications/zedcord.desktop"
if [[ -f "${SCRIPT_DIR}/zedcord.svg" ]]; then
	mkdir -p "${STAGE}/share/icons/hicolor/scalable/apps"
	cp "${SCRIPT_DIR}/zedcord.svg" "${STAGE}/share/icons/hicolor/scalable/apps/zedcord.svg"
	chmod 0644 "${STAGE}/share/icons/hicolor/scalable/apps/zedcord.svg"
fi

is_excluded() {
	local name="$1"
	case "$name" in
		linux-vdso*|\
		ld-linux*|\
		libc.so*|\
		libm.so*|\
		libpthread.so*|\
		libdl.so*|\
		librt.so*|\
		libresolv.so*|\
		libnss_*|\
		libwayland-*|\
		libEGL*|\
		libGLESv2*|\
		libGL*|\
		libGLX*|\
		libGLdispatch*|\
		libdrm*|\
		libgbm*|\
		libxkbcommon*|\
		libstdc++.so*|\
		libgcc_s.so*|\
		libpipewire-*|\
		libsystemd.so*|\
		libdbus-1.so*|\
		libX11*|\
		libxcb*|\
		libXau*|\
		libXdmcp*|\
		libXext*|\
		libXrender*)
			return 0
			;;
	esac
	return 1
}

declare -A COPIED=()
declare -a QUEUE=()

copy_lib_file() {
	local src="$1"
	local base="${2:-$(basename "$src")}"

	[[ -e "$src" ]] || return 0
	if is_excluded "$base"; then
		return 0
	fi
	if [[ -n "${COPIED[$base]:-}" ]]; then
		return 0
	fi

	local dest="${STAGE}/lib/${base}"
	cp -L "$src" "$dest"
	chmod 0755 "$dest"
	COPIED["$base"]=1
	QUEUE+=("$dest")
}

collect_ldd_deps() {
	local elf="$1"
	local line lib_path lib_name
	while IFS= read -r line; do
		if [[ "$line" =~ '=>'[[:space:]]+(/[^[:space:]]+) ]]; then
			lib_path="${BASH_REMATCH[1]}"
			lib_name="$(basename "$lib_path")"
			if [[ -e "$lib_path" ]] && ! is_excluded "$lib_name"; then
				copy_lib_file "$lib_path" "$lib_name"
			fi
		fi
	done < <(ldd "$elf" 2>/dev/null || true)
}

find_ffmpeg_lib() {
	local pkg="$1"
	local libdir="" candidate=""
	if command -v pkg-config >/dev/null 2>&1; then
		libdir="$(pkg-config --variable=libdir "$pkg" 2>/dev/null || true)"
		if [[ -n "$libdir" && -d "$libdir" ]]; then
			for candidate in "${libdir}/${pkg}.so."*; do
				if [[ -e "$candidate" ]]; then
					printf '%s\n' "$candidate"
					return 0
				fi
			done
		fi
	fi
	if command -v ldconfig >/dev/null 2>&1; then
		candidate="$(ldconfig -p 2>/dev/null | awk -v p="${pkg}.so." 'index($1, p) == 1 {print $NF; exit}')"
		if [[ -n "$candidate" && -e "$candidate" ]]; then
			printf '%s\n' "$candidate"
			return 0
		fi
	fi
	return 1
}

copy_ffmpeg_lib() {
	local pkg="$1"
	local found real_path real_base soname="" major_name
	found="$(find_ffmpeg_lib "$pkg" || true)"
	if [[ -z "$found" ]]; then
		echo "warning: FFmpeg library ${pkg} not found; skipping" >&2
		return 0
	fi
	real_path="$(readlink -f "$found")"
	real_base="$(basename "$real_path")"
	copy_lib_file "$real_path" "$real_base"

	if command -v readelf >/dev/null 2>&1; then
		soname="$(readelf -d "$real_path" 2>/dev/null | sed -n 's/.*(SONAME).*\[ *\([^]]*\)\].*/\1/p' | head -n 1 || true)"
		if [[ -n "$soname" && "$soname" != "$real_base" ]]; then
			ln -sfn "$real_base" "${STAGE}/lib/${soname}"
			COPIED["$soname"]=1
		fi
	fi
	major_name="$(basename "$found")"
	if [[ "$major_name" != "$real_base" && ! -e "${STAGE}/lib/${major_name}" ]]; then
		ln -sfn "$real_base" "${STAGE}/lib/${major_name}"
		COPIED["$major_name"]=1
	fi
	if [[ ! -e "${STAGE}/lib/${pkg}.so" ]]; then
		ln -sfn "${soname:-$real_base}" "${STAGE}/lib/${pkg}.so"
		COPIED["${pkg}.so"]=1
	fi
}

echo "==> Collecting shared libraries for ${BINARY}"
collect_ldd_deps "${STAGE}/bin/zedcord"

for ffpkg in libavcodec libavformat libavutil libswscale libswresample; do
	copy_ffmpeg_lib "$ffpkg"
done

idx=0
while [[ $idx -lt ${#QUEUE[@]} ]]; do
	collect_ldd_deps "${QUEUE[$idx]}"
	idx=$((idx + 1))
done

has_origin_rpath=0
if command -v patchelf >/dev/null 2>&1; then
	echo "==> Patching RPATH with patchelf"
	patchelf --set-rpath '$ORIGIN/../lib' "${STAGE}/bin/zedcord"
	for so in "${STAGE}/lib"/*; do
		[[ -f "$so" && ! -L "$so" ]] || continue
		patchelf --set-rpath '$ORIGIN' "$so"
	done
	has_origin_rpath=1
elif command -v readelf >/dev/null 2>&1; then
	if readelf -d "${STAGE}/bin/zedcord" 2>/dev/null | grep -q '\$ORIGIN/\.\./lib'; then
		has_origin_rpath=1
	else
		echo "warning: patchelf not found and \$ORIGIN/../lib is absent from RPATH/RUNPATH; wrapper will set LD_LIBRARY_PATH" >&2
	fi
else
	echo "warning: neither patchelf nor readelf found; wrapper will set LD_LIBRARY_PATH" >&2
fi

if [[ "$has_origin_rpath" -eq 1 ]]; then
	cat >"${STAGE}/zedcord" <<'EOF'
#!/bin/sh
DIR="$(cd "$(dirname "$0")" && pwd)"
exec "${DIR}/bin/zedcord" "$@"
EOF
else
	cat >"${STAGE}/zedcord" <<'EOF'
#!/bin/sh
DIR="$(cd "$(dirname "$0")" && pwd)"
export LD_LIBRARY_PATH="${DIR}/lib${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
exec "${DIR}/bin/zedcord" "$@"
EOF
fi
chmod 0755 "${STAGE}/zedcord"

OUT_PATH="${OUT%/}/${ARCHIVE_NAME}"
tar -C "$WORK_DIR" -czf "$OUT_PATH" "$BUNDLE_DIR_NAME"

echo "==> Created ${OUT_PATH}"
if command -v sha256sum >/dev/null 2>&1; then
	sha256sum "$OUT_PATH"
fi
