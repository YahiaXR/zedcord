#!/bin/sh
set -eu

VERSION="v1.0.0"
REPO="YahiaXR/zedcord"
LOCAL_TARBALL=""
FROM_SOURCE=0
DO_UNINSTALL=0
DO_PURGE=0

usage() {
	cat <<'EOF'
Usage: install.sh [OPTIONS]

Install or uninstall ZEDCORD (native Metro Discord client).

Options:
  --version <tag>     Release tag to install (default: v1.0.0)
  --repo <owner/repo> GitHub repository (default: YahiaXR/zedcord)
  --local <tarball>   Install from a local .tar.gz archive
  --from-source       Build from source instead of downloading a binary archive
  --uninstall         Remove ZEDCORD binaries and desktop entry (keeps user data)
  --purge             Remove user data as well (implies --uninstall)
  -h, --help          Show this help message and exit

Environment:
  ZEDCORD_INSTALL_TARGET  Set to "ztos" or "linux" to override OS auto-detection.
EOF
}

die() {
	printf 'error: %s\n' "$*" >&2
	exit 1
}

info() {
	printf '==> %s\n' "$*"
}

warn() {
	printf 'warning: %s\n' "$*" >&2
}

while [ "$#" -gt 0 ]; do
	case "$1" in
		--uninstall)
			DO_UNINSTALL=1
			shift
			;;
		--purge)
			DO_UNINSTALL=1
			DO_PURGE=1
			shift
			;;
		--version)
			[ "$#" -ge 2 ] || die "--version requires a tag argument"
			VERSION="$2"
			shift 2
			;;
		--version=*)
			VERSION="${1#--version=}"
			shift
			;;
		--local)
			[ "$#" -ge 2 ] || die "--local requires a tarball path"
			LOCAL_TARBALL="$2"
			shift 2
			;;
		--local=*)
			LOCAL_TARBALL="${1#--local=}"
			shift
			;;
		--from-source)
			FROM_SOURCE=1
			shift
			;;
		--repo)
			[ "$#" -ge 2 ] || die "--repo requires an owner/repo argument"
			REPO="$2"
			shift 2
			;;
		--repo=*)
			REPO="${1#--repo=}"
			shift
			;;
		-h|--help)
			usage
			exit 0
			;;
		*)
			die "unknown option: $1 (try --help)"
			;;
	esac
done

detect_arch() {
	raw_arch="$(uname -m)"
	case "$raw_arch" in
		x86_64)
			ARCH="x86_64"
			;;
		aarch64|arm64)
			ARCH="aarch64"
			;;
		*)
			die "unsupported architecture: $raw_arch (supported: x86_64, aarch64)"
			;;
	esac
}

detect_target() {
	if [ -n "${ZEDCORD_INSTALL_TARGET:-}" ]; then
		case "$ZEDCORD_INSTALL_TARGET" in
			ztos|linux)
				TARGET="$ZEDCORD_INSTALL_TARGET"
				;;
			*)
				die "invalid ZEDCORD_INSTALL_TARGET: $ZEDCORD_INSTALL_TARGET (expected ztos or linux)"
				;;
		esac
		return
	fi

	if [ -e /etc/ztos-release ] || [ -e /etc/ztos/target ] || [ -x /usr/local/bin/ztmetro ]; then
		TARGET="ztos"
	else
		TARGET="linux"
	fi
}

download() {
	dl_url="$1"
	dl_dest="$2"
	if command -v curl >/dev/null 2>&1; then
		curl -fSL --retry 3 -o "$dl_dest" "$dl_url"
	elif command -v wget >/dev/null 2>&1; then
		wget -q -O "$dl_dest" "$dl_url"
	else
		die "neither curl nor wget is installed"
	fi
}

verify_sha256() {
	v_file="$1"
	v_archive_name="$2"
	v_sums_file="$3"

	[ -f "$v_sums_file" ] || return 0

	if ! command -v sha256sum >/dev/null 2>&1; then
		warn "sha256sum not found; skipping checksum verification"
		return 0
	fi

	expected_hash="$(awk -v target="$v_archive_name" '
		NF >= 2 {
			fname = $2
			sub(/^\*/, "", fname)
			if (fname == target) {
				print $1
				exit
			}
		}
	' "$v_sums_file")"

	if [ -z "$expected_hash" ]; then
		warn "no entry for $v_archive_name in $v_sums_file; skipping verification"
		return 0
	fi

	actual_hash="$(sha256sum "$v_file" | awk '{print $1}')"
	if [ "$actual_hash" != "$expected_hash" ]; then
		die "SHA-256 mismatch for $v_archive_name (expected $expected_hash, got $actual_hash)"
	fi
	info "SHA-256 verified for $v_archive_name"
}

as_root() {
	if [ "$(id -u)" -eq 0 ]; then
		"$@"
	elif command -v sudo >/dev/null 2>&1; then
		sudo "$@"
	else
		die "root privileges required for: $*"
	fi
}

DATA_HOME="${XDG_DATA_HOME:-$HOME/.local/share}"
CONFIG_HOME="${XDG_CONFIG_HOME:-$HOME/.config}"
CACHE_HOME="${XDG_CACHE_HOME:-$HOME/.cache}"
APP_DIR="${DATA_HOME}/zedcord-app"
USER_BIN_DIR="${HOME}/.local/bin"
USER_BIN="${USER_BIN_DIR}/zedcord"
USER_DESKTOP="${DATA_HOME}/applications/zedcord.desktop"
ZTOS_BIN="/usr/local/bin/zedcord"
ZTOS_DESKTOP="/usr/local/share/applications/zedcord.desktop"

refresh_desktop_db() {
	db_dir="$1"
	if command -v update-desktop-database >/dev/null 2>&1 && [ -d "$db_dir" ]; then
		update-desktop-database "$db_dir" >/dev/null 2>&1 || true
	fi
}

write_desktop_ztos() {
	tmp_desktop="$1"
	cat >"$tmp_desktop" <<'EOF'
[Desktop Entry]
Name=ZEDCORD
Comment=Native Metro Discord client
Exec=/usr/local/bin/zedcord
Icon=zedcord
Terminal=false
Type=Application
StartupWMClass=ztos.zedcord
Categories=Network;InstantMessaging;
EOF
}

write_desktop_linux() {
	mkdir -p "${DATA_HOME}/applications"
	cat >"$USER_DESKTOP" <<EOF
[Desktop Entry]
Name=ZEDCORD
Comment=Native Metro Discord client
Exec=${USER_BIN}
Icon=zedcord
Terminal=false
Type=Application
StartupWMClass=zedcord
Categories=Network;InstantMessaging;
EOF
}

print_path_hint() {
	case ":${PATH}:" in
		*":${USER_BIN_DIR}:"*)
			;;
		*)
			printf 'export PATH="$HOME/.local/bin:$PATH"\n'
			;;
	esac
}

install_optional_icon() {
	src_root="$1"
	dest_share="$2"
	use_root="$3"

	if [ -d "${src_root}/share/icons" ]; then
		found_icon="$(find "${src_root}/share/icons" -type f \( -name '*.png' -o -name '*.svg' -o -name '*.webp' -o -name '*.jpg' \) | head -n 1 || true)"
		if [ -n "$found_icon" ]; then
			if [ "$use_root" -eq 1 ]; then
				as_root mkdir -p "${dest_share}/icons"
				as_root cp -r "${src_root}/share/icons/." "${dest_share}/icons/"
			else
				mkdir -p "${dest_share}/icons"
				cp -r "${src_root}/share/icons/." "${dest_share}/icons/"
			fi
			return 0
		fi
	fi

	for candidate in zedcord.png zedcord.svg; do
		if [ -f "${src_root}/${candidate}" ]; then
			icon_dir="${dest_share}/icons/hicolor/256x256/apps"
			if [ "$candidate" = "zedcord.svg" ]; then
				icon_dir="${dest_share}/icons/hicolor/scalable/apps"
			fi
			if [ "$use_root" -eq 1 ]; then
				as_root install -Dm644 "${src_root}/${candidate}" "${icon_dir}/${candidate}"
			else
				install -Dm644 "${src_root}/${candidate}" "${icon_dir}/${candidate}"
			fi
			return 0
		fi
	done
}

install_ztos_deps() {
	command -v pacman >/dev/null 2>&1 || die "pacman not found; cannot verify ztOS runtime libraries"
	missing=""
	for pkg in wayland libxkbcommon libglvnd mesa cairo pango freetype2 harfbuzz fontconfig libpng libjpeg-turbo curl json-c sqlite openssl zlib qrencode dbus libwebp pipewire opus libogg ffmpeg; do
		if ! pacman -Q "$pkg" >/dev/null 2>&1; then
			missing="${missing} ${pkg}"
		fi
	done
	if [ -n "$missing" ]; then
		info "Installing missing ztOS runtime packages:${missing}"
		# shellcheck disable=SC2086
		as_root pacman -S --needed --noconfirm $missing
	else
		info "All required ztOS runtime packages are already installed"
	fi
}

find_payload_root() {
	extract_dir="$1"
	if [ -f "${extract_dir}/bin/zedcord" ]; then
		printf '%s\n' "$extract_dir"
		return 0
	fi
	if [ -f "${extract_dir}/zedcord" ]; then
		printf '%s\n' "$extract_dir"
		return 0
	fi
	for sub in "${extract_dir}"/*; do
		[ -d "$sub" ] || continue
		if [ -f "${sub}/bin/zedcord" ] || [ -f "${sub}/zedcord" ]; then
			printf '%s\n' "$sub"
			return 0
		fi
	done
	return 1
}

do_uninstall() {
	if [ "$TARGET" = "ztos" ]; then
		info "Removing ZEDCORD from ztOS paths"
		if [ -e "$ZTOS_BIN" ] || [ -L "$ZTOS_BIN" ]; then
			as_root rm -f "$ZTOS_BIN"
		fi
		if [ -e "$ZTOS_DESKTOP" ] || [ -L "$ZTOS_DESKTOP" ]; then
			as_root rm -f "$ZTOS_DESKTOP"
		fi
		if [ -e "/usr/local/share/icons/hicolor/scalable/apps/zedcord.svg" ] || [ -L "/usr/local/share/icons/hicolor/scalable/apps/zedcord.svg" ]; then
			as_root rm -f "/usr/local/share/icons/hicolor/scalable/apps/zedcord.svg"
		fi
		refresh_desktop_db "/usr/local/share/applications"
		if [ "$DO_PURGE" -eq 1 ]; then
			info "Purging user data"
			rm -rf "${HOME}/.config/zedcord" "${HOME}/.cache/zedcord" "${HOME}/.local/share/zedcord"
		else
			info "User data preserved in ~/.config/zedcord, ~/.cache/zedcord, ~/.local/share/zedcord"
		fi
	else
		info "Removing ZEDCORD from user-local Linux paths"
		rm -rf "$APP_DIR"
		rm -f "$USER_BIN" "$USER_DESKTOP" "${DATA_HOME}/icons/hicolor/scalable/apps/zedcord.svg"
		refresh_desktop_db "${DATA_HOME}/applications"
		if [ "$DO_PURGE" -eq 1 ]; then
			info "Purging user data"
			rm -rf "${CONFIG_HOME}/zedcord" "${CACHE_HOME}/zedcord" "${DATA_HOME}/zedcord"
		else
			info "User data preserved in ${CONFIG_HOME}/zedcord, ${CACHE_HOME}/zedcord, ${DATA_HOME}/zedcord"
		fi
	fi
	info "Uninstall complete"
}

note_source_deps() {
	if command -v pacman >/dev/null 2>&1; then
		info "Detected pacman. Required build deps: base-devel pkgconf wayland wayland-protocols libxkbcommon libglvnd mesa cairo pango freetype2 harfbuzz fontconfig libpng libjpeg-turbo curl json-c sqlite openssl zlib qrencode dbus libwebp pipewire opus libogg ffmpeg python"
	elif command -v apt-get >/dev/null 2>&1; then
		info "Detected apt-get. Required build deps: build-essential pkg-config wayland-protocols libwayland-dev libxkbcommon-dev libegl-dev libgles-dev libcairo2-dev libpango1.0-dev libfreetype-dev libharfbuzz-dev libfontconfig-dev libpng-dev libjpeg-dev libcurl4-openssl-dev libjson-c-dev libsqlite3-dev libssl-dev zlib1g-dev libqrencode-dev libdbus-1-dev libwebp-dev libpipewire-0.3-dev libopus-dev libogg-dev libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev python3"
	elif command -v dnf >/dev/null 2>&1; then
		info "Detected dnf. Required build deps: gcc gcc-c++ make pkgconf-pkg-config wayland-devel wayland-protocols-devel libxkbcommon-devel mesa-libEGL-devel mesa-libGLES-devel cairo-devel pango-devel freetype-devel harfbuzz-devel fontconfig-devel libpng-devel libjpeg-turbo-devel libcurl-devel json-c-devel sqlite-devel openssl-devel zlib-devel qrencode-devel dbus-devel libwebp-devel pipewire-devel opus-devel libogg-devel ffmpeg-devel python3"
	elif command -v apk >/dev/null 2>&1; then
		info "Detected apk. Required build deps: build-base pkgconf wayland-dev wayland-protocols libxkbcommon-dev mesa-dev cairo-dev pango-dev freetype-dev harfbuzz-dev fontconfig-dev libpng-dev libjpeg-turbo-dev curl-dev json-c-dev sqlite-dev openssl-dev zlib-dev qrencode-dev dbus-dev libwebp-dev pipewire-dev opus-dev libogg-dev ffmpeg-dev python3"
	elif command -v zypper >/dev/null 2>&1; then
		info "Detected zypper. Required build deps: gcc gcc-c++ make pkg-config wayland-devel wayland-protocols-devel libxkbcommon-devel Mesa-libEGL-devel Mesa-libGLESv2-devel cairo-devel pango-devel freetype2-devel harfbuzz-devel fontconfig-devel libpng16-devel libjpeg8-devel libcurl-devel libjson-c-devel sqlite3-devel libopenssl-devel zlib-devel qrencode-devel dbus-1-devel libwebp-devel pipewire-devel libopus-devel libogg-devel ffmpeg-devel python3"
	else
		warn "Could not detect package manager; ensure C/C++ toolchain, wayland-protocols, and runtime -dev packages are installed"
	fi
}

install_from_source() {
	tmp_dir="$1"
	note_source_deps

	if [ -f "./Makefile" ]; then
		build_dir="$(pwd)"
		info "Building from current directory: $build_dir"
	else
		command -v git >/dev/null 2>&1 || die "git is required for --from-source outside a repository checkout"
		build_dir="${tmp_dir}/src"
		info "Cloning https://github.com/${REPO}.git (${VERSION})"
		if ! git clone --depth 1 --branch "$VERSION" "https://github.com/${REPO}.git" "$build_dir" >/dev/null 2>&1; then
			warn "Tag/branch ${VERSION} not found; cloning default branch"
			git clone --depth 1 "https://github.com/${REPO}.git" "$build_dir"
		fi
	fi

	(cd "$build_dir" && make ARCH="$ARCH")

	built_bin=""
	if [ -x "${build_dir}/zedcord" ]; then
		built_bin="${build_dir}/zedcord"
	elif [ -x "${build_dir}/ztdiscord" ]; then
		built_bin="${build_dir}/ztdiscord"
	else
		die "build succeeded but no zedcord binary was found in $build_dir"
	fi

	if [ "$TARGET" = "ztos" ]; then
		install_ztos_deps
		as_root install -Dm755 "$built_bin" "$ZTOS_BIN"
		tmp_desktop="${tmp_dir}/zedcord.desktop"
		write_desktop_ztos "$tmp_desktop"
		as_root install -Dm644 "$tmp_desktop" "$ZTOS_DESKTOP"
		refresh_desktop_db "/usr/local/share/applications"
		info "Installed $ZTOS_BIN"
	else
		stage_new="${APP_DIR}.new.$$"
		stage_old="${APP_DIR}.old.$$"
		rm -rf "$stage_new" "$stage_old"
		mkdir -p "${stage_new}/bin" "${DATA_HOME}" "$USER_BIN_DIR"
		install -m755 "$built_bin" "${stage_new}/bin/zedcord"
		if [ -d "$APP_DIR" ]; then
			mv "$APP_DIR" "$stage_old"
		fi
		mv "$stage_new" "$APP_DIR"
		rm -rf "$stage_old"
		ln -sfn "${APP_DIR}/bin/zedcord" "$USER_BIN"
		write_desktop_linux
		refresh_desktop_db "${DATA_HOME}/applications"
		info "Installed ${USER_BIN}"
		print_path_hint
	fi
}

install_from_archive() {
	tmp_dir="$1"
	if [ "$TARGET" = "ztos" ]; then
		[ "$ARCH" = "aarch64" ] || die "ztOS binary releases are only available for aarch64 (detected $ARCH)"
		archive_name="zedcord-${VERSION}-ztos-aarch64.tar.gz"
	else
		archive_name="zedcord-${VERSION}-linux-${ARCH}.tar.gz"
	fi

	sums_file="${tmp_dir}/SHA256SUMS.txt"
	if [ -n "$LOCAL_TARBALL" ]; then
		[ -f "$LOCAL_TARBALL" ] || die "local archive not found: $LOCAL_TARBALL"
		tarball="$LOCAL_TARBALL"
		archive_name="$(basename "$LOCAL_TARBALL")"
		local_dir="$(dirname "$LOCAL_TARBALL")"
		if [ -f "${local_dir}/SHA256SUMS.txt" ]; then
			cp "${local_dir}/SHA256SUMS.txt" "$sums_file"
		fi
	else
		tarball="${tmp_dir}/${archive_name}"
		base_url="https://github.com/${REPO}/releases/download/${VERSION}"
		info "Downloading ${base_url}/${archive_name}"
		download "${base_url}/${archive_name}" "$tarball"
		if download "${base_url}/SHA256SUMS.txt" "$sums_file" 2>/dev/null; then
			:
		else
			rm -f "$sums_file"
			warn "SHA256SUMS.txt unavailable for ${VERSION}; skipping checksum verification"
		fi
	fi

	verify_sha256 "$tarball" "$archive_name" "$sums_file"

	extract_dir="${tmp_dir}/extract"
	mkdir -p "$extract_dir"
	tar -xzf "$tarball" -C "$extract_dir"

	payload_root="$(find_payload_root "$extract_dir")" || die "could not locate zedcord binary inside $archive_name"
	if [ -f "${payload_root}/bin/zedcord" ]; then
		payload_bin="${payload_root}/bin/zedcord"
	else
		payload_bin="${payload_root}/zedcord"
	fi

	if [ "$TARGET" = "ztos" ]; then
		install_ztos_deps
		as_root install -Dm755 "$payload_bin" "$ZTOS_BIN"
		tmp_desktop="${tmp_dir}/zedcord.desktop"
		write_desktop_ztos "$tmp_desktop"
		as_root install -Dm644 "$tmp_desktop" "$ZTOS_DESKTOP"
		install_optional_icon "$payload_root" "/usr/local/share" 1
		refresh_desktop_db "/usr/local/share/applications"
		info "Installed $ZTOS_BIN"
	else
		stage_new="${APP_DIR}.new.$$"
		stage_old="${APP_DIR}.old.$$"
		rm -rf "$stage_new" "$stage_old"
		mkdir -p "$DATA_HOME" "$USER_BIN_DIR"
		if [ -f "${payload_root}/bin/zedcord" ]; then
			mkdir -p "$stage_new"
			cp -a "${payload_root}/." "$stage_new/"
			chmod 755 "${stage_new}/bin/zedcord"
		else
			mkdir -p "${stage_new}/bin"
			cp -a "${payload_root}/." "$stage_new/"
			mv "${stage_new}/zedcord" "${stage_new}/bin/zedcord"
			chmod 755 "${stage_new}/bin/zedcord"
		fi
		if [ -d "$APP_DIR" ]; then
			mv "$APP_DIR" "$stage_old"
		fi
		mv "$stage_new" "$APP_DIR"
		rm -rf "$stage_old"
		ln -sfn "${APP_DIR}/bin/zedcord" "$USER_BIN"
		write_desktop_linux
		install_optional_icon "$APP_DIR" "$DATA_HOME" 0
		refresh_desktop_db "${DATA_HOME}/applications"
		info "Installed ${USER_BIN}"
		print_path_hint
	fi
}

detect_target
if [ "$DO_UNINSTALL" -eq 1 ]; then
	do_uninstall
	exit 0
fi

detect_arch
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/zedcord-install.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT INT TERM

info "Target: ${TARGET} (${ARCH}), version: ${VERSION}"
if [ "$FROM_SOURCE" -eq 1 ]; then
	install_from_source "$TMP_DIR"
else
	install_from_archive "$TMP_DIR"
fi
