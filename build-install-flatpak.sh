#!/usr/bin/env bash
#
# build-install-flatpak.sh  (direct/destructive plug-in)
#
# Build and install the single-binary, destructive Palette Quantize plug-in
# against a Flatpak install of GIMP (org.gimp.GIMP). Unlike the sibling
# GEGL-op project there is NO gegl-0.4 .so to install — just the plug-in
# binary.
#
# Usage:
#   ./build-install-flatpak.sh            # deps + build + install + verify
#   ./build-install-flatpak.sh deps|build|install|verify|clean|all
#
set -euo pipefail

APP_ID=org.gimp.GIMP
PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$PROJECT_DIR/build"
PKGCONF_PATH=/app/lib/pkgconfig:/app/lib/x86_64-linux-gnu/pkgconfig
BIN=gimp-palette-quantize-direct

log()  { printf '\033[1;34m==>\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33mwarning:\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[1;31merror:\033[0m %s\n' "$*" >&2; exit 1; }

require_gimp() {
  flatpak info "$APP_ID" >/dev/null 2>&1 \
    || die "Flatpak app $APP_ID is not installed. Install: flatpak install flathub $APP_ID"
}

sdk_branch() {
  flatpak info "$APP_ID" 2>/dev/null \
    | sed -n 's@.*Sdk:[[:space:]]*org\.gnome\.Sdk/[^/]*/\([0-9]\+\).*@\1@p' | head -1
}
gimp_config_version() {
  flatpak info "$APP_ID" 2>/dev/null \
    | sed -n 's@.*Version:[[:space:]]*\([0-9]\+\.[0-9]\+\).*@\1@p' | head -1
}

cmd_deps() {
  require_gimp
  local branch; branch="$(sdk_branch)"
  [ -n "$branch" ] || die "Could not determine GIMP's SDK branch."
  if flatpak info "org.gnome.Sdk//$branch" >/dev/null 2>&1; then
    log "GNOME SDK $branch already installed."
  else
    log "Installing GNOME SDK $branch ..."
    flatpak remote-add --if-not-exists --user flathub \
      https://dl.flathub.org/repo/flathub.flatpakrepo
    flatpak install -y --user flathub "org.gnome.Sdk//$branch"
  fi
}

in_build_env() {
  flatpak run --devel --filesystem=host --share=network \
    --command=bash "$APP_ID" -c "export PKG_CONFIG_PATH=$PKGCONF_PATH; $*"
}

cmd_build() {
  require_gimp
  if [ ! -f "$BUILD_DIR/build.ninja" ]; then
    log "Configuring build (meson setup)..."
    in_build_env "cd '$PROJECT_DIR' && meson setup build"
  fi
  log "Compiling (meson compile)..."
  in_build_env "cd '$PROJECT_DIR' && meson compile -C build"
  [ -f "$BUILD_DIR/src/$BIN" ] || die "Build did not produce $BIN"
}

cmd_install() {
  require_gimp
  local ver; ver="$(gimp_config_version)"
  [ -n "$ver" ] || die "Could not determine GIMP config version."
  local bin="$BUILD_DIR/src/$BIN"
  [ -f "$bin" ] || die "Missing $bin. Run: $0 build"
  local dst="$HOME/.config/GIMP/$ver/plug-ins/$BIN"
  log "Installing plug-in -> $dst"
  mkdir -p "$dst"
  cp "$bin" "$dst/"
  chmod +x "$dst/$BIN"
  log "Done. Restart GIMP if it is running."
}

cmd_verify() {
  require_gimp
  local ver; ver="$(gimp_config_version)"
  local prc="$HOME/.config/GIMP/$ver/pluginrc"
  log "Triggering GIMP plug-in query (headless)..."
  timeout 180 flatpak run "$APP_ID" -i -d -f \
    --batch-interpreter=plug-in-script-fu-eval -b '(gimp-quit 0)' >/dev/null 2>&1 || true
  if grep -aq 'plug-in-palette-quantize-direct' "$prc" 2>/dev/null; then
    log "  OK: plug-in-palette-quantize-direct registered in pluginrc."
    log "  Menu: Filters > Color > Quantize to Palette (direct)..."
  else
    warn "  plug-in not found in $prc (it may still load; check GIMP's Filters menu)."
  fi
}

cmd_clean() { log "Removing $BUILD_DIR"; rm -rf "$BUILD_DIR"; }
cmd_all()   { cmd_deps; cmd_build; cmd_install; cmd_verify; }

case "${1:-all}" in
  deps)    cmd_deps ;;
  build)   cmd_build ;;
  install) cmd_install ;;
  verify)  cmd_verify ;;
  clean)   cmd_clean ;;
  all)     cmd_all ;;
  *)       die "Unknown command: $1 (use: deps|build|install|verify|clean|all)" ;;
esac
