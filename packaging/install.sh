#!/bin/sh

set -eu
PREFIX="${1:-$HOME/.local/bin}"
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE"
[ -f "$SRC/sxl" ] || SRC="$HERE/../.."
test -f "$SRC/sxl" && test -f "$SRC/sxlrt" || {
    echo "install.sh: cannot find sxl/sxlrt next to this script" >&2; exit 1; }
mkdir -p "$PREFIX"
install -m 0755 "$SRC/sxl"   "$PREFIX/sxl"
install -m 0755 "$SRC/sxlrt" "$PREFIX/sxlrt"
case ":$PATH:" in
  *":$PREFIX:"*) ;;
  *)
    for RC in "$HOME/.bashrc" "$HOME/.profile"; do
      [ -f "$RC" ] || continue
      grep -q "SXL_BIN_PATH" "$RC" 2>/dev/null && continue
      { echo '# SXL_BIN_PATH: added by sxl install.sh'
        echo "case \":\$PATH:\" in *\":$PREFIX:\"*) ;; *) export PATH=\"$PREFIX:\$PATH\" ;; esac"
      } >> "$RC"
    done ;;
esac
"$PREFIX/sxl" version
echo "install.sh: installed to $PREFIX (PATH lines appended to ~/.bashrc / ~/.profile if missing)"
echo "install.sh: run 'sxl --help' in a new terminal to begin"
