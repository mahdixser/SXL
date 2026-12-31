SXL 1.47.0-beta (SX Lang) — Setup
=============================

Contents
  sxl        the compiler / CLI (also runs .sx files directly)
  sxlrt      the AOT runtime template (required by `sxl build`)
  install.sh standalone installer   (sh install.sh [prefix])
  uninstall.sh standalone uninstaller

Install
  tar xzf sxl-1.47.0-beta-setup.tar.gz && cd sxl-1.47.0-beta-setup
  sh install.sh                  # installs to ~/.local/bin
  sh install.sh /custom/prefix   # or anywhere

Verify
  sxl version                    # -> SXL 1.47.0-beta
  sxl run examples/hello.sx

Build a native executable (AOT)
  sxl build -o app src.sx && ./app
  # rebuilds of unchanged sources are served from the AOT build cache
  # (~/.cache/sxl/aot, override with SXL_CACHE_DIR, skip with --no-cache)

The full `sxl install` / `sxl uninstall` CLI installer is also built in.
