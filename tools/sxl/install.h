/*
 * SXL installer - put the `sxl` command on this machine's PATH, like python.
 *
 * `sxl install` copies the running binary to a per-user (or system, when
 * writable) PATH directory, detects any existing SXL installation first,
 * compares versions and offers to update/replace/keep, then makes sure the
 * target directory is on the PATH (shell rc files on Linux, the user PATH
 * registry entry + WM_SETTINGCHANGE broadcast on Windows).
 *
 * `sxl uninstall` reverses it.
 *
 * Every user-facing string is English.
 */
#ifndef SXL_INSTALL_H
#define SXL_INSTALL_H

/* sxl install [--status] [--replace|--update] [--keep] [--dir <path>] [--yes] */
int sxl_cmd_install(int argc, char **argv);

/* sxl uninstall [--yes] [--dir <path>] */
int sxl_cmd_uninstall(int argc, char **argv);

#endif
