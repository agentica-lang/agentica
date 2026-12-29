#!/bin/sh
set -eu
src="$(cd "$(dirname "$0")/.." && pwd)"
obj="$(cd "${1:?usage: check-layers-test.sh OBJECT_DIR COMPILER [FLAGS...]}" && pwd)"
shift
cd "$src/.."
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
fresh() {
  rm -rf "$tmp/vm" "$tmp/obj"
  mkdir -p "$tmp/vm/tools" "$tmp/vm/jit" "$tmp/obj/jit"
  cp "$src"/*.c "$src"/*.h "$tmp/vm/"
  cp "$src"/jit/*.c "$src"/jit/*.h "$src"/jit/*.cc "$tmp/vm/jit/"
  cp "$src/tools/check-layers.sh" "$tmp/vm/tools/"
  cp "$obj"/*.o "$tmp/obj/"
  cp "$obj"/jit/*.o "$tmp/obj/jit/"
}
build() { f="$1"; shift; "$@" -c "$tmp/vm/$f" -o "$tmp/obj/${f%.c}.o"; }
plant() { fresh; printf '%s\n' "$2" >> "$tmp/vm/$1"; }
check() { sh "$tmp/vm/tools/check-layers.sh" "$tmp/obj" 2>&1; }
fails() {
  if out="$(check)"; then printf 'check-layers.sh passed with %s\n' "$1" >&2; exit 1; fi
  printf '%s\n' "$out" | rg -q "$2" || { printf 'check-layers.sh failed with %s, but not as expected:\n%s\n' "$1" "$out" >&2; exit 1; }
}

fresh
check >/dev/null || { printf 'check-layers.sh fails on an unchanged copy\n' >&2; check >&2; exit 1; }

plant extra.c ''
fails "a .c file in no layer" 'extra\.c is in no layer'
plant random.c '#include "services.h"'
fails "a core file that includes services.h" 'a core file includes a service'
plant random.c '#include "file_io.h"'
fails "a core file that includes file_io.h" 'a core file includes a service'
plant file_io.c '#include "services.h"'
fails "a file adapter that includes services.h" 'an adapter includes the port'
plant file_windows.c '#include "core.h"'
fails "a Windows adapter that includes core.h" 'a service or adapter includes core\.h'
plant process_windows.c '#include "core.h"'
fails "a process adapter that includes core.h" 'a service or adapter includes core\.h'
plant random.c '#include "process_os.h"'
fails "a core file that includes process_os.h" 'a core file includes a service'
plant random.c '#include "duplex_os.h"'
fails "a core file that includes duplex_os.h" 'a core file includes a service'
plant duplex_windows.c '#include "core.h"'
fails "a channel adapter that includes core.h" 'a service or adapter includes core\.h'
plant strings.c '#include "core.h"'
fails "a service that includes core.h" 'a service or adapter includes core\.h'
plant http_body.c '#include "port.h"'
fails "an adapter that includes port.h" 'an adapter includes the port'
plant sys_posix.c '#include "value.h"'
fails "a sys file that includes value.h" 'sys_posix\.c must include only: sys\.h'
plant runq.c '#include <uv.h>'
fails "uv.h in runq.c" 'include of uv\\.h outside'
plant input.c '#include <uv.h>'
fails "uv.h in input.c" 'include of uv\\.h outside'
plant jit/jit.c '#include <uv.h>'
fails "uv.h in jit/jit.c" 'include of uv\\.h outside'
plant text.c '#include "list_impl.h"'
fails "list_impl.h in text.c" 'only list\.c, interp\.c and tests/list_test\.c may include list_impl\.h'
fresh
mkdir "$tmp/vm/tests"
printf '#include "../list_impl.h"\n' > "$tmp/vm/tests/list_test.c"
check >/dev/null || { printf 'check-layers.sh rejects list_impl.h in tests/list_test.c\n' >&2; check >&2; exit 1; }
printf '#include "../list_impl.h"\n' > "$tmp/vm/tests/map_test.c"
fails "list_impl.h in tests/map_test.c" 'only list\.c, interp\.c and tests/list_test\.c may include list_impl\.h'
rm "$tmp/vm/tests/map_test.c"
printf '#include "../list_impl.h"\n' > "$tmp/vm/tests/interp.c"
fails "list_impl.h in tests/interp.c" 'only list\.c, interp\.c and tests/list_test\.c may include list_impl\.h'
plant jit/jit.c '#include "../services.h"'
fails "a JIT file that includes services.h" 'jit/jit\.c must include only: jit\.h'
plant jit/jit.h '#include "../services.h"'
fails "jit.h that includes services.h" 'a core file includes a service|jit/jit\.h must include only'
plant jit/asmjit_emit.cc '#include "jit.h"'
fails "the C++ file that includes jit.h" 'jit/asmjit_emit\.cc must include only: asmjit_emit\.h'
plant extra.cc ''
fails "another C++ file" 'extra\.cc is C\+\+'
plant text.c 'size_t agc_utf8_encode(uint32_t cp, char out[4]);'
fails "a prototype in a .c file" 'an agc_ prototype'
plant services.h '#include "core.h"'
fails "services.h that includes core.h" 'services\.h must include only: port\.h'
plant net.h '#include "core.h"'
fails "net.h that includes core.h" 'net\.h must include only: services\.h tls\.h'

plant text.c 'typedef size_t plant_fn(uint32_t, char *);'
printf '%s\n' 'plant_fn agc_utf8_encode;' 'size_t agc_plant(char *out) { return agc_utf8_encode(65, out); }' >> "$tmp/vm/text.c"
build text.c "$@"
fails "a core file that calls a service function" 'core text\.c uses service or adapter symbols: .*agc_utf8_encode'

plant http_body.c 'agc_value agc_plant(void) { return agc_error_value("plant"); }'
build http_body.c "$@"
fails "an adapter that calls a core function" 'adapter http_body\.c uses: .*agc_error_value'
plant sys_posix.c 'void *agc_alloc(size_t size);'
printf '%s\n' 'void *agc_sys_plant(void) { return agc_alloc(1); }' >> "$tmp/vm/sys_posix.c"
build sys_posix.c "$@"
fails "a sys file that calls a VM function" 'sys file sys_posix\.c uses VM symbols: .*agc_alloc'
printf 'check-layers.sh: the planted violations fail as expected\n'
