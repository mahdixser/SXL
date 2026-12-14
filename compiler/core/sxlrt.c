/* ---- v1.12.0: the AOT template executable's main ----
 * `sxl build` copies this binary and appends the program payload. At
 * startup we check for the payload; when present this IS the user's
 * compiled program, otherwise we are the plain (unused) template. */
#include "../ir/aot_reloc.h"

int main(void) {
    return sxl_aot_try_run_appended();
}
