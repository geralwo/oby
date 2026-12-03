# vendor

Third-party code, vendored verbatim — do not edit. Re-fetch and re-pin when
upgrading.

## json.h

* Source: <https://github.com/sheredom/json.h> (branch `master`)
* Fetched: 2026-10-13
* sha256: `299b71946e8b1e8201565d4fb7eb9fd8b1f770cdb45854a814ca9ce56f04e073`
* License: The Unlicense (public domain), stated in the file's header.

A JSON parser that allocates once for the whole document, with precise
failure positions (`json_parse_ex` reports the error kind, byte offset, line
and column) and a serializer back to a fresh allocation
(`json_write_minified` / `json_write_pretty`). Builds warning-free under the
project's `-std=c17 -Wall -Wextra -Werror -pedantic`.

Used by `src/lsp/server.c` to decode language-server protocol messages. The
script-facing JSON library (`src/prelude/Json.oby`) parses and serializes in
Oby and does not use this vendor dependency.

## libffi (linked build dependency)

The standard native host links libffi statically; source is supplied by the
build environment rather than vendored here. The implementation was verified
with libffi 3.4.4 on Linux x86-64. The default build requires its development
headers and static archive (`libffi-dev` on Debian/Ubuntu); cross/custom builds
can set `LIBFFI_CFLAGS` and `LIBFFI_LIBS`.

Upstream: https://github.com/libffi/libffi . The MIT license notice is preserved
in [libffi-LICENSE.txt](libffi-LICENSE.txt) (v3.4.4). Include that notice with
binary distributions containing statically linked libffi. Header generation is
an author-only Python/libclang tool; libclang is not linked into either Oby
executable and is not required by package consumers.
