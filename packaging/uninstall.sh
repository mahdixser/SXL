#!/bin/sh
# SXL uninstaller: removes the binaries and the PATH lines install.sh added.
set -eu
PREFIX="${1:-$HOME/.local/bin}"
rm -f "$PREFIX/sxl" "$PREFIX/sxlrt"
for RC in "$HOME/.bashrc" "$HOME/.profile"; do
  [ -f "$RC" ] || continue
  if grep -q "SXL_BIN_PATH" "$RC"; then
    sed -i '/SXL_BIN_PATH/d' "$RC"
  fi
done
echo "uninstall.sh: removed sxl/sxlrt from $PREFIX and the PATH lines"
