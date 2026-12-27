#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APPREPO_DIR="${ZTOS_APPREPO:-/tmp/ztos-apprepo}"
STRICT=0

for arg in "$@"; do
  case "$arg" in
    --strict)
      STRICT=1
      ;;
    -h|--help)
      echo "Usage: $0 [--strict]"
      echo "  Default: exits 0 when technical schema is valid (lists pending user-owned items)."
      echo "  --strict: also exits non-zero if any user-owned placeholder/asset is missing."
      exit 0
      ;;
    *)
      echo "Unknown option: $arg" >&2
      exit 2
      ;;
  esac
done

python3 - "$SCRIPT_DIR" "$APPREPO_DIR" "$STRICT" <<'PYEOF'
import json
import re
import sys
import tomllib
from pathlib import Path

store_dir = Path(sys.argv[1])
apprepo_dir = Path(sys.argv[2])
strict = sys.argv[3] == "1"

zrnapp_path = store_dir / "zrnapp.toml"
zexec_path = store_dir / "zexec.json"
ledger_path = store_dir / "ledger" / "io.github.yahiaxr.zedcord.toml"

ZERO_SHA = "0" * 40
USER_DESC_PLACEHOLDER = "TODO: USER_DESCRIPTION"
ICON_MAX_BYTES = 64 * 1024

FALLBACK_ID_RE = re.compile(r"^(zrn-[a-z0-9]+(-[a-z0-9]+)*|[a-z][a-z0-9]*(\.[a-z0-9][a-z0-9-]*){2,})$")
FALLBACK_VERSION_RE = re.compile(r"^(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)(-[0-9A-Za-z.-]+)?$")
FALLBACK_PERMISSIONS = {
    "network", "audio", "camera", "location", "notifications", "bluetooth",
    "phone", "contacts", "messages", "background",
    "files.music", "files.pictures", "files.documents", "files.downloads",
}
FALLBACK_ARCHES = ("aarch64", "x86_64", "any")
FALLBACK_RUNTIMES = ("native", "python3")
FALLBACK_REQUIRED = ("zexec", "id", "name", "version", "arch", "runtime", "entry", "zrnui")
FALLBACK_REPO_RE = re.compile(r"^https://github\.com/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
FALLBACK_SHA_RE = re.compile(r"^[0-9a-f]{40}$")
FALLBACK_MOD_RE = re.compile(r"^discord:\d{17,20}$")
FALLBACK_TIME_RE = re.compile(r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$")

# Load upstream ztOS-apprepo validators when available
zexec_mod = None
store_mod = None
if (apprepo_dir / "client" / "zrnlib" / "zexec.py").is_file():
    sys.path.insert(0, str(apprepo_dir / "client"))
    from zrnlib import zexec as zexec_mod  # type: ignore
if (apprepo_dir / "tools" / "store.py").is_file():
    sys.path.insert(0, str(apprepo_dir / "tools"))
    import store as store_mod  # type: ignore

ID_RE = zexec_mod.ID_RE if zexec_mod else FALLBACK_ID_RE
VERSION_RE = zexec_mod.VERSION_RE if zexec_mod else FALLBACK_VERSION_RE
PERMISSIONS = set(zexec_mod.PERMISSIONS.keys()) if zexec_mod else FALLBACK_PERMISSIONS

schema_errors = []
warnings = []
pending_user = []

# ------------------------------------------------------------------ zrnapp.toml
zrnapp_data = None
if not zrnapp_path.is_file():
    schema_errors.append(f"zrnapp.toml: missing at {zrnapp_path}")
else:
    try:
        zrnapp_data = tomllib.loads(zrnapp_path.read_text(encoding="utf-8"))
    except tomllib.TOMLDecodeError as exc:
        schema_errors.append(f"zrnapp.toml: invalid TOML: {exc}")

if zrnapp_data is not None:
    app = zrnapp_data.get("app")
    build = zrnapp_data.get("build")
    if not isinstance(app, dict):
        schema_errors.append("zrnapp.toml: missing [app] table")
    else:
        for key in ("id", "name", "version", "summary", "author", "licence", "icon"):
            if not app.get(key):
                schema_errors.append(f"zrnapp.toml: [app].{key} is required")
        app_id = app.get("id", "")
        if not (isinstance(app_id, str) and ID_RE.match(app_id) and len(app_id) <= 96):
            schema_errors.append(f"zrnapp.toml: invalid [app].id {app_id!r}")
        version = app.get("version", "")
        if not (isinstance(version, str) and VERSION_RE.match(version)):
            schema_errors.append(f"zrnapp.toml: invalid [app].version {version!r}")
        perms = app.get("permissions", [])
        if not isinstance(perms, list):
            schema_errors.append("zrnapp.toml: [app].permissions must be a list")
        else:
            for p in perms:
                if p not in PERMISSIONS:
                    schema_errors.append(f"zrnapp.toml: unknown permission {p!r}")
        icon = app.get("icon", "")
        if not (isinstance(icon, str) and icon.endswith((".svg", ".png")) and not icon.startswith("/")):
            schema_errors.append(f"zrnapp.toml: invalid [app].icon {icon!r}")
        for field in ("summary", "description"):
            if app.get(field) == USER_DESC_PLACEHOLDER:
                pending_user.append(f"zrnapp.toml [app].{field} is still {USER_DESC_PLACEHOLDER!r}")
    if not isinstance(build, dict):
        schema_errors.append("zrnapp.toml: missing [build] table")
    else:
        if build.get("sdk") != 2:
            schema_errors.append(f"zrnapp.toml: [build].sdk must be 2, got {build.get('sdk')!r}")
        if not build.get("target"):
            schema_errors.append("zrnapp.toml: [build].target is required")
        if not build.get("lang"):
            schema_errors.append("zrnapp.toml: [build].lang is required")

# ------------------------------------------------------------------ zexec.json
zexec_data = None
if not zexec_path.is_file():
    schema_errors.append(f"zexec.json: missing at {zexec_path}")
else:
    try:
        zexec_data = json.loads(zexec_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        schema_errors.append(f"zexec.json: invalid JSON: {exc}")

if zexec_data is not None:
    if zexec_mod:
        problems = zexec_mod.validate_manifest(zexec_data)
        for p in problems:
            schema_errors.append(f"zexec.json (zexec.validate_manifest): {p}")
        if store_mod and zrnapp_data is not None:
            src = zexec_data.get("source") or {}
            expected = store_mod.v2_manifest(
                zrnapp_data,
                zexec_data.get("arch", "aarch64"),
                src.get("repo"),
                src.get("commit"),
            )
            if zexec_data != expected:
                diff_keys = sorted(
                    k for k in set(zexec_data) | set(expected)
                    if zexec_data.get(k) != expected.get(k)
                )
                schema_errors.append(f"zexec.json: differs from store.v2_manifest() on keys: {diff_keys}")
    else:
        warnings.append(f"zexec.json: {apprepo_dir} absent; using fallback manifest validator")
        if not isinstance(zexec_data, dict):
            schema_errors.append("zexec.json: manifest is not a JSON object")
        else:
            for k in FALLBACK_REQUIRED:
                if k not in zexec_data:
                    schema_errors.append(f"zexec.json: '{k}' is missing")
            if zexec_data.get("zexec") != 2:
                schema_errors.append(f"zexec.json: expected zexec=2, got {zexec_data.get('zexec')!r}")
            if not (isinstance(zexec_data.get("id", ""), str) and ID_RE.match(zexec_data.get("id", ""))):
                schema_errors.append(f"zexec.json: invalid id {zexec_data.get('id')!r}")
            if not (isinstance(zexec_data.get("version", ""), str) and VERSION_RE.match(zexec_data.get("version", ""))):
                schema_errors.append(f"zexec.json: invalid version {zexec_data.get('version')!r}")
            if zexec_data.get("arch") not in FALLBACK_ARCHES:
                schema_errors.append(f"zexec.json: invalid arch {zexec_data.get('arch')!r}")
            if zexec_data.get("runtime") not in FALLBACK_RUNTIMES or zexec_data.get("runtime") != "native":
                schema_errors.append(f"zexec.json: invalid runtime {zexec_data.get('runtime')!r}")
            if not re.match(r"^2\.\d+$", str(zexec_data.get("zrnui", ""))):
                schema_errors.append(f"zexec.json: zrnui must be 2.x, got {zexec_data.get('zrnui')!r}")
            for p in zexec_data.get("permissions", []):
                if p not in PERMISSIONS:
                    schema_errors.append(f"zexec.json: unknown permission {p!r}")

    if isinstance(zexec_data, dict):
        for field in ("summary", "description"):
            if zexec_data.get(field) == USER_DESC_PLACEHOLDER:
                pending_user.append(f"zexec.json .{field} is still {USER_DESC_PLACEHOLDER!r}")
        src = zexec_data.get("source")
        if isinstance(src, dict) and src.get("commit") == ZERO_SHA:
            pending_user.append(f"zexec.json .source.commit is placeholder {ZERO_SHA}")

# ------------------------------------------------------------------ ledger
ledger_data = None
if not ledger_path.is_file():
    schema_errors.append(f"ledger: missing at {ledger_path}")
else:
    try:
        ledger_data = tomllib.loads(ledger_path.read_text(encoding="utf-8"))
    except tomllib.TOMLDecodeError as exc:
        schema_errors.append(f"ledger: invalid TOML: {exc}")

if ledger_data is not None:
    if store_mod:
        errs, warns = store_mod.check_ledger(ledger_path, ledger_data, staging=True)
        for e in errs:
            schema_errors.append(f"ledger (store.check_ledger): {e}")
        for w in warns:
            warnings.append(f"ledger (store.check_ledger): {w}")
    else:
        warnings.append(f"ledger: {apprepo_dir} absent; using fallback ledger validator")
        stem = ledger_path.stem
        if ledger_data.get("id") != stem:
            schema_errors.append(f"ledger: id {ledger_data.get('id')!r} must equal file stem {stem!r}")
        if not ID_RE.match(str(ledger_data.get("id", ""))):
            schema_errors.append(f"ledger: invalid id {ledger_data.get('id')!r}")
        if not FALLBACK_REPO_RE.match(str(ledger_data.get("source", ""))):
            schema_errors.append(f"ledger: invalid source {ledger_data.get('source')!r}")
        rels = ledger_data.get("release", [])
        if not isinstance(rels, list) or not rels:
            schema_errors.append("ledger: missing [[release]]")
        for idx, rel in enumerate(rels, 1):
            if not VERSION_RE.match(str(rel.get("version", ""))):
                schema_errors.append(f"ledger: release {idx} invalid version {rel.get('version')!r}")
            if not FALLBACK_SHA_RE.match(str(rel.get("commit", ""))):
                schema_errors.append(f"ledger: release {idx} invalid commit {rel.get('commit')!r}")
            who = str(rel.get("approved_by", ""))
            if who == "discord:0":
                warnings.append(f"ledger: release {idx} staging approval (discord:0)")
            elif not FALLBACK_MOD_RE.match(who):
                schema_errors.append(f"ledger: release {idx} invalid approved_by {who!r}")
            if not FALLBACK_TIME_RE.match(str(rel.get("approved_at", ""))):
                schema_errors.append(f"ledger: release {idx} invalid approved_at {rel.get('approved_at')!r}")

    for idx, rel in enumerate(ledger_data.get("release", []), 1):
        if rel.get("commit") == ZERO_SHA:
            pending_user.append(f"ledger [[release]] #{idx} commit is placeholder {ZERO_SHA}")

# ------------------------------------------------------------------ icon check
icon_candidates = [store_dir / "icon.svg", store_dir / "icon.png"]
found_icons = [p for p in icon_candidates if p.is_file()]
if not found_icons:
    pending_user.append(
        "icon missing: add ztos-store/icon.svg or ztos-store/icon.png (<= 64 KiB / 65536 bytes for index.json icon_b64)"
    )
else:
    for icon_file in found_icons:
        size = icon_file.stat().st_size
        if size > ICON_MAX_BYTES:
            pending_user.append(
                f"icon too large: {icon_file.name} is {size} bytes (max {ICON_MAX_BYTES} bytes for index.json icon_b64)"
            )

# ------------------------------------------------------------------ report
print("=== ztOS Store Package Verification ===")
if zexec_mod and store_mod:
    print(f"Validators: upstream ({apprepo_dir})")
else:
    print("Validators: fallback built-in")

print(f"Schema checks: {'PASS' if not schema_errors else 'FAIL'} ({len(schema_errors)} error(s))")
for err in schema_errors:
    print(f"  ERROR: {err}")

for warn in warnings:
    print(f"  WARN:  {warn}")

print(f"User-owned readiness items pending: {len(pending_user)}")
for item in pending_user:
    print(f"  PENDING: {item}")

if schema_errors:
    sys.exit(1)
if strict and pending_user:
    print("Strict mode: exiting non-zero because user-owned items are pending.")
    sys.exit(1)
print("OK")
PYEOF
